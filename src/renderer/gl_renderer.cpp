#include "renderer/gl_renderer.hpp"

#include <algorithm>
#include <cstring>

namespace rtc {

namespace {

constexpr float kUnitQuad[] = {
    // x, y, u, v  (v = 0 is the first row of the uploaded image)
    -1.0F, -1.0F, 0.0F, 1.0F,
     1.0F, -1.0F, 1.0F, 1.0F,
     1.0F,  1.0F, 1.0F, 0.0F,
    -1.0F,  1.0F, 0.0F, 0.0F,
};

constexpr unsigned int kUnitQuadIndices[] = {0, 1, 2, 2, 3, 0};

}  // namespace

GLRenderer::~GLRenderer() {
    // Requires a current GL context; RtcClient/render thread guarantees this by
    // calling shutdown() before the context is destroyed.
    shutdown();
}

bool GLRenderer::initialize(const std::string& vertex_shader_path,
                            const std::string& fragment_shader_path,
                            std::string* error) {
    if (initialized_) {
        return true;
    }

    if (!shader_.load_from_files(vertex_shader_path, fragment_shader_path, error)) {
        return false;
    }

    glGenVertexArrays(1, &vao_);
    glGenBuffers(1, &vbo_);
    glGenBuffers(1, &ebo_);

    glBindVertexArray(vao_);

    glBindBuffer(GL_ARRAY_BUFFER, vbo_);
    glBufferData(GL_ARRAY_BUFFER, sizeof(kUnitQuad), kUnitQuad, GL_STATIC_DRAW);

    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ebo_);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(kUnitQuadIndices), kUnitQuadIndices, GL_STATIC_DRAW);

    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), static_cast<const void*>(nullptr));
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float),
                          reinterpret_cast<const void*>(2 * sizeof(float)));

    glBindVertexArray(0);

    // YUV planes are single-byte channels; alignment must not be assumed to be 4.
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

    initialized_ = true;
    return true;
}

void GLRenderer::shutdown() noexcept {
    if (textures_[0] != 0 || textures_[1] != 0 || textures_[2] != 0) {
        release_textures();
    }
    if (ebo_ != 0) {
        glDeleteBuffers(1, &ebo_);
        ebo_ = 0;
    }
    if (vbo_ != 0) {
        glDeleteBuffers(1, &vbo_);
        vbo_ = 0;
    }
    if (vao_ != 0) {
        glDeleteVertexArrays(1, &vao_);
        vao_ = 0;
    }
    shader_.destroy();
    initialized_ = false;
    has_frame_ = false;
}

void GLRenderer::set_color_space(const ColorSpaceDesc& desc) {
    color_space_ = desc;
}

void GLRenderer::set_viewport_size(int width, int height) noexcept {
    viewport_width_ = std::max(width, 1);
    viewport_height_ = std::max(height, 1);
}

void GLRenderer::create_textures(int width, int height) {
    release_textures();

    glGenTextures(1, &textures_[0]);
    glGenTextures(1, &textures_[1]);
    glGenTextures(1, &textures_[2]);

    const int chroma_width = (width + 1) / 2;
    const int chroma_height = (height + 1) / 2;

    const struct {
        GLuint texture;
        int w;
        int h;
    } planes[] = {
        {textures_[0], width, height},
        {textures_[1], chroma_width, chroma_height},
        {textures_[2], chroma_width, chroma_height},
    };

    for (const auto& plane : planes) {
        glBindTexture(GL_TEXTURE_2D, plane.texture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, plane.w, plane.h, 0, GL_RED, GL_UNSIGNED_BYTE, nullptr);
    }

    glBindTexture(GL_TEXTURE_2D, 0);

    texture_width_ = width;
    texture_height_ = height;
}

void GLRenderer::release_textures() noexcept {
    const std::array<GLuint, 3> textures = textures_;
    glDeleteTextures(3, textures.data());
    textures_ = {{0, 0, 0}};
    texture_width_ = 0;
    texture_height_ = 0;
}

void GLRenderer::upload_plane(GLuint texture, const PlaneView& plane, int plane_width, int plane_height) {
    if (plane.data == nullptr || plane_width <= 0 || plane_height <= 0) {
        return;
    }
    if (plane.linesize < static_cast<std::size_t>(plane_width)) {
        return;  // malformed plane; skip rather than read out of bounds
    }

    glBindTexture(GL_TEXTURE_2D, texture);

    const unsigned char* source = plane.data;
    if (plane.linesize == static_cast<std::size_t>(plane_width)) {
        // Tightly packed: upload directly, no copy.
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, plane_width, plane_height, GL_RED, GL_UNSIGNED_BYTE,
                        plane.data);
    } else {
        // Padded stride handling: row copy into a contiguous scratch buffer.
        row_scratch_.resize(static_cast<std::size_t>(plane_width) * static_cast<std::size_t>(plane_height));
        for (int y = 0; y < plane_height; ++y) {
            std::memcpy(row_scratch_.data() + static_cast<std::size_t>(y) * plane_width,
                        plane.data + static_cast<std::size_t>(y) * plane.linesize,
                        static_cast<std::size_t>(plane_width));
        }
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, plane_width, plane_height, GL_RED, GL_UNSIGNED_BYTE,
                        row_scratch_.data());
        source = row_scratch_.data();
    }

    if (verify_uploads_) {
        const std::size_t count = static_cast<std::size_t>(plane_width) * static_cast<std::size_t>(plane_height);
        std::vector<unsigned char> readback(count);
        glGetTexImage(GL_TEXTURE_2D, 0, GL_RED, GL_UNSIGNED_BYTE, readback.data());
        for (std::size_t i = 0; i < count; ++i) {
            if (readback[i] != source[i]) {
                last_upload_verified_ = false;
                last_upload_error_ = "texture " + std::to_string(texture) + " mismatch at byte " +
                                     std::to_string(i) + ": uploaded " + std::to_string(source[i]) +
                                     ", read " + std::to_string(readback[i]);
                break;
            }
        }
    }

    const GLenum gl_error = glGetError();
    if (gl_error != GL_NO_ERROR) {
        last_upload_verified_ = false;
        last_upload_error_ = "GL error 0x" + std::to_string(gl_error) + " during texture upload";
    }
}

void GLRenderer::upload_frame(const Yuv420pView& view) {
    if (!initialized_ || !view.valid()) {
        return;
    }

    last_upload_verified_ = true;
    last_upload_error_.clear();

    if (view.width != texture_width_ || view.height != texture_height_) {
        create_textures(view.width, view.height);
    }

    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

    upload_plane(textures_[0], view.planes[0], view.width, view.height);
    upload_plane(textures_[1], view.planes[1], view.chroma_width(), view.chroma_height());
    upload_plane(textures_[2], view.planes[2], view.chroma_width(), view.chroma_height());

    glBindTexture(GL_TEXTURE_2D, 0);

    video_width_ = view.width;
    video_height_ = view.height;
    has_frame_ = true;
}

void GLRenderer::draw() {
    glClearColor(0.05F, 0.05F, 0.06F, 1.0F);
    glClear(GL_COLOR_BUFFER_BIT);

    if (!initialized_ || !has_frame_ || video_width_ <= 0 || video_height_ <= 0) {
        return;
    }

    const float video_aspect = static_cast<float>(video_width_) / static_cast<float>(video_height_);
    const float view_aspect = static_cast<float>(viewport_width_) / static_cast<float>(viewport_height_);

    float scale_x = 1.0F;
    float scale_y = 1.0F;
    if (video_aspect > view_aspect) {
        scale_y = view_aspect / video_aspect;
    } else {
        scale_x = video_aspect / view_aspect;
    }

    shader_.use();
    shader_.set_vec2("uScale", scale_x, scale_y);
    shader_.set_mat3("uYuvToRgb", color_space_.matrix.data());
    shader_.set_vec3("uYuvOffset", color_space_.offset[0], color_space_.offset[1], color_space_.offset[2]);
    shader_.set_vec3("uYuvScale", color_space_.scale[0], color_space_.scale[1], color_space_.scale[2]);

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, textures_[0]);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, textures_[1]);
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D, textures_[2]);

    shader_.set_int("uTexY", 0);
    shader_.set_int("uTexU", 1);
    shader_.set_int("uTexV", 2);

    glBindVertexArray(vao_);
    glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_INT, nullptr);
    glBindVertexArray(0);

    glActiveTexture(GL_TEXTURE0);
}

}  // namespace rtc
