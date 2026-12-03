#include "codec/static_frame_decoder.hpp"

#include <utility>

namespace rtc::codec {

namespace {

// Converts any decoded frame to YUV420P. Returns the original frame unchanged
// when it already is YUV420P (no pixel copy).
VideoFrame ensure_yuv420p(AvFramePtr frame, std::string* error) {
    if (frame->format == AV_PIX_FMT_YUV420P) {
        return VideoFrame(std::move(frame));
    }

    SwsContext* raw_sws = sws_getContext(frame->width, frame->height,
                                         static_cast<AVPixelFormat>(frame->format),
                                         frame->width, frame->height,
                                         AV_PIX_FMT_YUV420P,
                                         SWS_BICUBIC, nullptr, nullptr, nullptr);
    if (raw_sws == nullptr) {
        *error = "sws_getContext failed";
        return {};
    }
    SwsContextPtr sws(raw_sws);

    AvFramePtr converted = make_av_frame();
    converted->format = AV_PIX_FMT_YUV420P;
    converted->width = frame->width;
    converted->height = frame->height;

    if (av_frame_get_buffer(converted.get(), 0) < 0) {
        *error = "av_frame_get_buffer failed";
        return {};
    }

    sws_scale(sws.get(),
              frame->data, frame->linesize, 0, frame->height,
              converted->data, converted->linesize);

    return VideoFrame(std::move(converted));
}

}  // namespace

StaticDecodeResult decode_first_frame(const std::string& file_path) {
    StaticDecodeResult result;

    AVFormatContext* raw_format = nullptr;
    if (avformat_open_input(&raw_format, file_path.c_str(), nullptr, nullptr) < 0) {
        result.error = "cannot open input file: " + file_path;
        return result;
    }
    AvFormatContextPtr format(raw_format);

    if (avformat_find_stream_info(format.get(), nullptr) < 0) {
        result.error = "avformat_find_stream_info failed";
        return result;
    }

    const int stream_index = av_find_best_stream(format.get(), AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (stream_index < 0) {
        result.error = "no video stream found";
        return result;
    }
    result.stream_index = stream_index;

    const AVStream* stream = format->streams[stream_index];
    const AVCodec* decoder = avcodec_find_decoder(stream->codecpar->codec_id);
    if (decoder == nullptr) {
        result.error = "no decoder for codec id";
        return result;
    }

    AvCodecContextPtr context(avcodec_alloc_context3(decoder));
    if (context == nullptr) {
        result.error = "avcodec_alloc_context3 failed";
        return result;
    }
    if (avcodec_parameters_to_context(context.get(), stream->codecpar) < 0) {
        result.error = "avcodec_parameters_to_context failed";
        return result;
    }
    context->thread_count = 1;

    if (avcodec_open2(context.get(), decoder, nullptr) < 0) {
        result.error = "avcodec_open2 failed";
        return result;
    }

    AvPacketPtr packet = make_av_packet();
    AvFramePtr frame = make_av_frame();

    while (av_read_frame(format.get(), packet.get()) >= 0) {
        if (packet->stream_index != stream_index) {
            av_packet_unref(packet.get());
            continue;
        }

        const int send_result = avcodec_send_packet(context.get(), packet.get());
        av_packet_unref(packet.get());
        if (send_result < 0 && send_result != AVERROR(EAGAIN)) {
            result.error = "avcodec_send_packet failed";
            return result;
        }

        // A single packet may produce zero or more frames; drain until EAGAIN.
        const int receive_result = avcodec_receive_frame(context.get(), frame.get());
        if (receive_result == 0) {
            result.frame = ensure_yuv420p(std::move(frame), &result.error);
            return result;  // first frame is all Phase 1 needs
        }
        if (receive_result != AVERROR(EAGAIN)) {
            result.error = "avcodec_receive_frame failed";
            return result;
        }
    }

    // Input exhausted: flush the decoder to drain buffered frames.
    avcodec_send_packet(context.get(), nullptr);
    int drain_result = avcodec_receive_frame(context.get(), frame.get());
    if (drain_result == 0) {
        result.frame = ensure_yuv420p(std::move(frame), &result.error);
        if (!result.frame.valid()) {
            return result;
        }
        return result;
    }

    result.error = "no video frame decoded";
    return result;
}

}  // namespace rtc::codec
