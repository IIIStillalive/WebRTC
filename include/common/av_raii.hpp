#pragma once

// FFmpeg 9.x headers have no extern "C" guards; every inclusion from C++ must be
// wrapped explicitly, otherwise the linker looks for C++-mangled symbol names.
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswscale/swscale.h>
#include <libavutil/imgutils.h>
}

#include <memory>

namespace rtc {

// Deleter style: the owning pointer is freed through the FFmpeg API so that
// reference counts and internal buffers are released correctly.

struct AvFormatContextDeleter {
    void operator()(AVFormatContext* ctx) const noexcept {
        if (ctx != nullptr) {
            avformat_close_input(&ctx);
        }
    }
};

struct AvCodecContextDeleter {
    void operator()(AVCodecContext* ctx) const noexcept {
        avcodec_free_context(&ctx);
    }
};

struct AvFrameDeleter {
    void operator()(AVFrame* frame) const noexcept {
        av_frame_free(&frame);
    }
};

struct AvPacketDeleter {
    void operator()(AVPacket* packet) const noexcept {
        av_packet_free(&packet);
    }
};

struct SwsContextDeleter {
    void operator()(SwsContext* ctx) const noexcept {
        sws_freeContext(ctx);
    }
};

struct AvCodecParametersDeleter {
    void operator()(AVCodecParameters* parameters) const noexcept {
        avcodec_parameters_free(&parameters);
    }
};

using AvFormatContextPtr = std::unique_ptr<AVFormatContext, AvFormatContextDeleter>;
using AvCodecContextPtr = std::unique_ptr<AVCodecContext, AvCodecContextDeleter>;
using AvFramePtr = std::unique_ptr<AVFrame, AvFrameDeleter>;
using AvPacketPtr = std::unique_ptr<AVPacket, AvPacketDeleter>;
using SwsContextPtr = std::unique_ptr<SwsContext, SwsContextDeleter>;
using AvCodecParametersPtr = std::unique_ptr<AVCodecParameters, AvCodecParametersDeleter>;

// Allocates an AVFrame through the FFmpeg API. Throws std::bad_alloc when FFmpeg
// cannot allocate (allocation failures are otherwise invisible to unique_ptr).
inline AvFramePtr make_av_frame() {
    AVFrame* frame = av_frame_alloc();
    if (frame == nullptr) {
        throw std::bad_alloc();
    }
    return AvFramePtr(frame);
}

inline AvPacketPtr make_av_packet() {
    AVPacket* packet = av_packet_alloc();
    if (packet == nullptr) {
        throw std::bad_alloc();
    }
    return AvPacketPtr(packet);
}

}  // namespace rtc
