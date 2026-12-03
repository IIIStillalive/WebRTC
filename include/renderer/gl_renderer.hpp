#pragma once

#include "common/video_types.hpp"
#include "renderer/shader.hpp"

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace rtc {

// Draws a YUV420P frame on a 2D quad with letterboxing; converts YUV->RGB in the
// fragment shader. All methods must be called from the thread owning the current
// OpenGL context (the render thread).
class GLRenderer {
public:
    GLRenderer() = default;
    GLRenderer(const GLRenderer&) = delete;
    GLRenderer& operator=(const GLRenderer&) = delete;
    ~GLRenderer();

    bool initialize(const std::string& vertex_shader_path,
                    const std::string& fragment_shader_path,
                    std::string* error);

    void shutdown() noexcept;

    // Conversion parameters (BT.709 limited by default). Applied on the next draw.
    void set_color_space(const ColorSpaceDesc& desc);

    // Window framebuffer size in pixels; used for aspect-ratio correction.
    void set_viewport_size(int width, int height) noexcept;

    // Uploads one YUV420P frame. Reallocates textures when the resolution changes.
    void upload_frame(const Yuv420pView& view);

    // Draws the most recently uploaded frame (or just clears when none).
    void draw();

    // Enables an expensive diagnostic: every plane upload is read back from the
    // GPU and compared byte-for-byte with the CPU data. Off by default.
    void set_upload_verification(bool enabled) noexcept { verify_uploads_ = enabled; }
    bool last_upload_verified() const noexcept { return last_upload_verified_; }
    const std::string& last_upload_error() const noexcept { return last_upload_error_; }

private:
    void create_textures(int width, int height);
    void release_textures() noexcept;
    void upload_plane(GLuint texture, const PlaneView& plane, int plane_width, int plane_height);

    Shader shader_;
    GLuint vao_ = 0;
    GLuint vbo_ = 0;
    GLuint ebo_ = 0;
    std::array<GLuint, 3> textures_{{0, 0, 0}};

    std::vector<std::uint8_t> row_scratch_;

    int texture_width_ = 0;
    int texture_height_ = 0;
    int video_width_ = 0;
    int video_height_ = 0;
    int viewport_width_ = 1;
    int viewport_height_ = 1;

    ColorSpaceDesc color_space_ = bt709_limited();
    bool initialized_ = false;
    bool has_frame_ = false;

    bool verify_uploads_ = false;
    bool last_upload_verified_ = true;
    std::string last_upload_error_;

public:
    int video_width() const noexcept { return video_width_; }
    int video_height() const noexcept { return video_height_; }
    bool has_frame() const noexcept { return has_frame_; }
};

}  // namespace rtc
