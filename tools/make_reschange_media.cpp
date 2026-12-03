// Generates a short MPEG-TS clip whose video changes resolution mid-stream
// (640x360 for 2 s, then 1280x720 for 2 s). Used to verify that the decoder and
// renderer handle a mid-stream resolution change without an external ffmpeg.exe.
//
// Usage: make_reschange_media [output.ts] [--h264]
//
// Default: libx264 if available, otherwise MPEG-2 or MPEG-4. --h264 requires
// H.264 and permits the Windows Media Foundation encoder as a fallback.

#include "common/av_raii.hpp"

extern "C" {
#include <libavutil/opt.h>
}

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

using namespace rtc;

namespace {

constexpr AVRational kFrameRate{30, 1};
constexpr int kSegmentFrames = 60;  // 2 seconds per resolution

void print_error(const char* what, int code) {
    std::fprintf(stderr, "[gen] %s failed (%d)\n", what, code);
}

// Synthetic pattern: a grey ramp plus a moving vertical bar; the chroma shifts
// between segments so the resolution change is obvious in screenshots.
void fill_frame(AVFrame* frame, int index, bool second_segment) {
    const int bar_left = (index % kFrameRate.num * 4) * frame->width / 120;
    const int bar_width = frame->width / 10;

    for (int y = 0; y < frame->height; ++y) {
        std::uint8_t* row = frame->data[0] + static_cast<std::size_t>(y) * frame->linesize[0];
        for (int x = 0; x < frame->width; ++x) {
            row[x] = static_cast<std::uint8_t>(16 + (x * 200) / frame->width);
            if (x >= bar_left && x < bar_left + bar_width) {
                row[x] = 235;
            }
        }
    }

    const int chroma_width = (frame->width + 1) / 2;
    const int chroma_height = (frame->height + 1) / 2;
    const std::uint8_t u = second_segment ? 60 : 200;
    const std::uint8_t v = second_segment ? 200 : 60;
    for (int y = 0; y < chroma_height; ++y) {
        auto* chroma = frame->data[1] + static_cast<std::size_t>(y) * frame->linesize[1];
        if (frame->format == AV_PIX_FMT_NV12) {
            for (int x = 0; x < chroma_width; ++x) {
                chroma[2 * x] = u;
                chroma[2 * x + 1] = v;
            }
        } else {
            std::memset(chroma, u, static_cast<std::size_t>(chroma_width));
            std::memset(frame->data[2] + static_cast<std::size_t>(y) * frame->linesize[2], v,
                        static_cast<std::size_t>(chroma_width));
        }
    }
}

AvCodecContextPtr make_encoder(const AVCodec* codec, int width, int height) {
    AvCodecContextPtr context(avcodec_alloc_context3(codec));
    if (!context) {
        return nullptr;
    }
    context->width = width;
    context->height = height;
    context->pix_fmt = std::strcmp(codec->name, "h264_mf") == 0 ? AV_PIX_FMT_NV12 : AV_PIX_FMT_YUV420P;
    context->time_base = {1, 30};
    context->framerate = kFrameRate;
    context->gop_size = 30;
    context->max_b_frames = 0;  // pts == dts keeps the mux timeline simple
    context->bit_rate = 2'000'000;

    if (std::strcmp(codec->name, "libx264") == 0 && context->priv_data != nullptr) {
        av_opt_set(context->priv_data, "preset", "veryfast", 0);
    }
    if (avcodec_open2(context.get(), codec, nullptr) < 0) {
        return nullptr;
    }
    return context;
}

bool drain_packets(AVCodecContext* context, AVStream* stream, AVFormatContext* format,
                   AVPacket* packet) {
    for (;;) {
        const int result = avcodec_receive_packet(context, packet);
        if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) {
            return true;
        }
        if (result < 0) {
            print_error("avcodec_receive_packet", result);
            return false;
        }
        av_packet_rescale_ts(packet, context->time_base, stream->time_base);
        packet->stream_index = stream->index;
        const int write_result = av_interleaved_write_frame(format, packet);
        av_packet_unref(packet);
        if (write_result < 0) {
            print_error("av_interleaved_write_frame", write_result);
            return false;
        }
    }
}

bool encode_segment(AVCodecContext* context, AVStream* stream, AVFormatContext* format,
                    int first_pts, bool second_segment) {
    AVFrame* raw_frame = av_frame_alloc();
    AVPacket* raw_packet = av_packet_alloc();
    if (raw_frame == nullptr || raw_packet == nullptr) {
        av_frame_free(&raw_frame);
        av_packet_free(&raw_packet);
        return false;
    }
    AvFramePtr frame(raw_frame);
    AvPacketPtr packet(raw_packet);

    frame->format = context->pix_fmt;
    frame->width = context->width;
    frame->height = context->height;
    if (av_frame_get_buffer(frame.get(), 0) < 0) {
        print_error("av_frame_get_buffer", -1);
        return false;
    }

    bool ok = true;
    for (int i = 0; i < kSegmentFrames && ok; ++i) {
        if (av_frame_make_writable(frame.get()) < 0) {
            print_error("av_frame_make_writable", -1);
            return false;
        }
        fill_frame(frame.get(), i, second_segment);
        frame->pts = first_pts + i;

        const int send_result = avcodec_send_frame(context, frame.get());
        if (send_result < 0) {
            print_error("avcodec_send_frame", send_result);
            ok = false;
            break;
        }
        ok = drain_packets(context, stream, format, packet.get());
    }

    if (ok) {
        const int flush_result = avcodec_send_frame(context, nullptr);
        if (flush_result < 0 && flush_result != AVERROR_EOF) {
            print_error("avcodec_send_frame(flush)", flush_result);
            ok = false;
        } else {
            ok = drain_packets(context, stream, format, packet.get());
        }
    }
    return ok;
}

}  // namespace

int main(int argc, char** argv) {
    const bool require_h264 = argc > 1 && std::strcmp(argv[argc - 1], "--h264") == 0;
    const int path_count = argc - 1 - (require_h264 ? 1 : 0);
    if (path_count > 1 || (path_count == 1 && std::strncmp(argv[1], "--", 2) == 0)) {
        std::fprintf(stderr, "usage: make_reschange_media [output.ts] [--h264]\n");
        return 1;
    }
    const std::string output_path = path_count == 1 ? argv[1] : "reschange.ts";

    // Prefer libx264; otherwise a software encoder that accepts yuv420p. Note:
    // avcodec_find_encoder(AV_CODEC_ID_H264) can return a hardware encoder
    // (h264_d3d12va) that only accepts D3D12 frames, so name lookup is used.
    const AVCodec* codec = avcodec_find_encoder_by_name("libx264");
    if (codec == nullptr && require_h264) {
        codec = avcodec_find_encoder_by_name("h264_mf");
    }
    if (codec == nullptr && !require_h264) {
        codec = avcodec_find_encoder_by_name("mpeg2video");
    }
    if (codec == nullptr && !require_h264) {
        codec = avcodec_find_encoder_by_name("mpeg4");
    }
    if (codec == nullptr) {
        std::fprintf(stderr, "[gen] %s\n", require_h264
            ? "no H.264 encoder (libx264 or h264_mf)" : "no usable H.264/MPEG-2/MPEG-4 encoder");
        return 1;
    }
    std::printf("[gen] encoder: %s\n", codec->name);

    AVFormatContext* raw_format = nullptr;
    if (avformat_alloc_output_context2(&raw_format, nullptr, "mpegts", output_path.c_str()) < 0 ||
        raw_format == nullptr) {
        std::fprintf(stderr, "[gen] cannot create mpegts output context\n");
        return 1;
    }
    AvFormatContextPtr format(raw_format);

    AVStream* stream = avformat_new_stream(format.get(), nullptr);
    if (stream == nullptr) {
        std::fprintf(stderr, "[gen] avformat_new_stream failed\n");
        return 1;
    }

    AvCodecContextPtr first_encoder = make_encoder(codec, 640, 360);
    if (!first_encoder) {
        std::fprintf(stderr, "[gen] cannot open 640x360 encoder\n");
        return 1;
    }
    if (avcodec_parameters_from_context(stream->codecpar, first_encoder.get()) < 0) {
        std::fprintf(stderr, "[gen] avcodec_parameters_from_context failed\n");
        return 1;
    }
    stream->time_base = first_encoder->time_base;
    stream->avg_frame_rate = kFrameRate;

    if (!(format->oformat->flags & AVFMT_NOFILE)) {
        const int open_result = avio_open(&format->pb, output_path.c_str(), AVIO_FLAG_WRITE);
        if (open_result < 0) {
            print_error("avio_open", open_result);
            return 1;
        }
    }
    const int header_result = avformat_write_header(format.get(), nullptr);
    if (header_result < 0) {
        print_error("avformat_write_header", header_result);
        return 1;
    }

    bool ok = encode_segment(first_encoder.get(), stream, format.get(), 0, false);
    first_encoder.reset();  // segment finished; the stream's codecpar is already set

    if (ok) {
        AvCodecContextPtr second_encoder = make_encoder(codec, 1280, 720);
        if (!second_encoder) {
            std::fprintf(stderr, "[gen] cannot open 1280x720 encoder\n");
            ok = false;
        } else {
            ok = encode_segment(second_encoder.get(), stream, format.get(), kSegmentFrames, true);
        }
    }

    av_write_trailer(format.get());
    if (format->pb != nullptr) {
        avio_closep(&format->pb);
    }

    if (!ok) {
        std::fprintf(stderr, "[gen] encoding failed\n");
        return 1;
    }
    std::printf("[gen] wrote %s (%d frames: 640x360 -> 1280x720 at %.2f fps)\n", output_path.c_str(),
                kSegmentFrames * 2, static_cast<double>(kFrameRate.num) / kFrameRate.den);
    return 0;
}
