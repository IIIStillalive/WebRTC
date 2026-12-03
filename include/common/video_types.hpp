#pragma once

#include "common/av_raii.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace rtc {

// Non-owning description of one YUV plane. Valid only while the owning
// VideoFrame (or AVFrame) is alive.
struct PlaneView {
    const uint8_t* data = nullptr;
    std::size_t linesize = 0;  // bytes between two rows, may exceed the row width
};

// Non-owning view over a decoded YUV420P frame (used for GL texture upload).
struct Yuv420pView {
    int width = 0;
    int height = 0;
    std::array<PlaneView, 3> planes{};

    int chroma_width() const noexcept { return (width + 1) / 2; }
    int chroma_height() const noexcept { return (height + 1) / 2; }

    bool valid() const noexcept {
        if (width <= 0 || height <= 0) {
            return false;
        }
        for (std::size_t i = 0; i < planes.size(); ++i) {
            if (planes[i].data == nullptr) {
                return false;
            }
        }
        return true;
    }
};

// YUV -> RGB conversion parameters handed to the fragment shader as uniforms.
// Values follow the convention: yuv = (sample_0_255 - offset) * scale,
// rgb = matrix * yuv, with matrix stored row-major.
struct ColorSpaceDesc {
    std::array<float, 3> offset{0.0F, 0.0F, 0.0F};
    std::array<float, 3> scale{1.0F, 1.0F, 1.0F};
    std::array<float, 9> matrix{1.0F, 0.0F, 0.0F,
                                0.0F, 1.0F, 0.0F,
                                0.0F, 0.0F, 1.0F};
};

inline ColorSpaceDesc bt709_limited() {
    return ColorSpaceDesc{
        .offset = {16.0F, 128.0F, 128.0F},
        .scale = {255.0F / 219.0F, 255.0F / 224.0F, 255.0F / 224.0F},
        .matrix = {1.0F, 0.0F, 1.5748F,
                   1.0F, -0.1873F, -0.4681F,
                   1.0F, 1.8556F, 0.0F},
    };
}

inline ColorSpaceDesc bt709_full() {
    return ColorSpaceDesc{
        .offset = {0.0F, 0.0F, 0.0F},
        .scale = {1.0F, 1.0F, 1.0F},
        .matrix = {1.0F, 0.0F, 1.5748F,
                   1.0F, -0.1873F, -0.4681F,
                   1.0F, 1.8556F, 0.0F},
    };
}

inline ColorSpaceDesc bt601_limited() {
    return ColorSpaceDesc{
        .offset = {16.0F, 128.0F, 128.0F},
        .scale = {255.0F / 219.0F, 255.0F / 224.0F, 255.0F / 224.0F},
        .matrix = {1.0F, 0.0F, 1.4020F,
                   1.0F, -0.3441F, -0.7141F,
                   1.0F, 1.7720F, 0.0F},
    };
}

// Owning wrapper around a decoded AVFrame. One VideoFrame owns exactly one
// reference; moving it transfers ownership without copying pixel data.
class VideoFrame {
public:
    VideoFrame() = default;
    explicit VideoFrame(AvFramePtr frame) : frame_(std::move(frame)) {}
    VideoFrame(AvFramePtr frame, std::int64_t pts_us)
        : frame_(std::move(frame)), pts_us_(pts_us) {}

    bool valid() const noexcept { return frame_ != nullptr; }

    // Presentation time in microseconds on the media timeline (kNoTimestamp when
    // the decoder could not derive one).
    std::int64_t pts_us() const noexcept { return pts_us_; }
    std::uint64_t stream_generation() const noexcept { return stream_generation_; }
    void set_stream_generation(std::uint64_t generation) noexcept {
        stream_generation_ = generation;
    }

    const AVFrame* get() const noexcept { return frame_.get(); }
    AVFrame* get() noexcept { return frame_.get(); }

    int width() const noexcept { return frame_ ? frame_->width : 0; }
    int height() const noexcept { return frame_ ? frame_->height : 0; }
    int64_t pts() const noexcept { return frame_ ? frame_->pts : AV_NOPTS_VALUE; }

    bool is_yuv420p() const noexcept {
        return frame_ != nullptr && frame_->format == AV_PIX_FMT_YUV420P;
    }

    // Returns an empty (invalid) view when the frame is not YUV420P.
    Yuv420pView yuv420p_view() const noexcept {
        Yuv420pView view;
        if (!is_yuv420p()) {
            return view;
        }
        view.width = frame_->width;
        view.height = frame_->height;
        for (std::size_t i = 0; i < view.planes.size(); ++i) {
            view.planes[i].data = frame_->data[i];
            view.planes[i].linesize = static_cast<std::size_t>(
                frame_->linesize[i] > 0 ? frame_->linesize[i] : 0);
        }
        return view;
    }

private:
    AvFramePtr frame_;
    std::int64_t pts_us_ = 0;
    std::uint64_t stream_generation_ = 0;
};

}  // namespace rtc
