#include "codec/video_decoder.hpp"

#include <cstring>
#include <utility>

namespace rtc::codec {

namespace {

std::int64_t ticks_to_us(std::int64_t ticks, AVRational time_base) {
    if (ticks == AV_NOPTS_VALUE || time_base.num == 0) {
        return 0;
    }
    return static_cast<std::int64_t>(static_cast<double>(ticks) * av_q2d(time_base) * 1'000'000.0);
}

}  // namespace

VideoDecoder::~VideoDecoder() {
    close();
}

bool VideoDecoder::open(const AVCodecParameters& parameters, AVRational time_base, std::string* error) {
    close();

    const AVCodec* codec = avcodec_find_decoder(parameters.codec_id);
    if (codec == nullptr) {
        *error = "no decoder for codec id " + std::to_string(static_cast<int>(parameters.codec_id));
        return false;
    }

    context_.reset(avcodec_alloc_context3(codec));
    if (!context_) {
        *error = "avcodec_alloc_context3 failed";
        return false;
    }
    if (avcodec_parameters_to_context(context_.get(), &parameters) < 0) {
        *error = "avcodec_parameters_to_context failed";
        return false;
    }

    // 0 = let FFmpeg choose (frame/slice threading). Phase 4 tunes this for latency.
    context_->thread_count = 0;

    if (avcodec_open2(context_.get(), codec, nullptr) < 0) {
        *error = "avcodec_open2 failed";
        return false;
    }

    receive_frame_ = make_av_frame();
    send_packet_ = make_av_packet();
    time_base_ = time_base;
    last_width_ = 0;
    last_height_ = 0;
    resolution_changed_ = false;
    return true;
}

void VideoDecoder::close() noexcept {
    sws_.reset();
    sws_width_ = 0;
    sws_height_ = 0;
    sws_format_ = -1;
    send_packet_.reset();
    receive_frame_.reset();
    context_.reset();
}

VideoFrame VideoDecoder::make_output_frame(AVFrame* source, std::string* error) {
    const std::int64_t pts_us = ticks_to_us(source->pts, time_base_);

    if (source->format == AV_PIX_FMT_YUV420P) {
        AvFramePtr moved = make_av_frame();
        av_frame_move_ref(moved.get(), source);
        return VideoFrame(std::move(moved), pts_us);
    }

    if (source->width != sws_width_ || source->height != sws_height_ ||
        source->format != sws_format_) {
        sws_.reset(sws_getContext(source->width, source->height,
                                  static_cast<AVPixelFormat>(source->format),
                                  source->width, source->height, AV_PIX_FMT_YUV420P,
                                  SWS_BICUBIC, nullptr, nullptr, nullptr));
        if (!sws_) {
            *error = "sws_getContext failed";
            return {};
        }
        sws_width_ = source->width;
        sws_height_ = source->height;
        sws_format_ = source->format;
    }

    AvFramePtr converted = make_av_frame();
    converted->format = AV_PIX_FMT_YUV420P;
    converted->width = source->width;
    converted->height = source->height;
    converted->pts = source->pts;
    if (av_frame_get_buffer(converted.get(), 0) < 0) {
        *error = "av_frame_get_buffer failed";
        return {};
    }
    sws_scale(sws_.get(), source->data, source->linesize, 0, source->height, converted->data,
              converted->linesize);

    return VideoFrame(std::move(converted), pts_us);
}

bool VideoDecoder::receive_frames(const FrameSink& sink, std::string* error) {
    resolution_changed_ = false;

    for (;;) {
        const int result = avcodec_receive_frame(context_.get(), receive_frame_.get());
        if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) {
            return true;
        }
        if (result < 0) {
            *error = "avcodec_receive_frame failed (" + std::to_string(result) + ")";
            return false;
        }

        if (last_width_ != receive_frame_->width || last_height_ != receive_frame_->height) {
            resolution_changed_ = last_width_ != 0;  // first frame is not a "change"
            last_width_ = receive_frame_->width;
            last_height_ = receive_frame_->height;
        }

        VideoFrame frame = make_output_frame(receive_frame_.get(), error);
        if (!frame.valid()) {
            av_frame_unref(receive_frame_.get());
            return false;
        }
        sink(std::move(frame));
    }
}

VideoDecoder::DecodeStatus VideoDecoder::decode_checked(const EncodedPacket& packet,
                                                        const FrameSink& sink,
                                                        std::string* error) {
    if (!is_open()) {
        *error = "decoder not open";
        return DecodeStatus::Fatal;
    }

    av_packet_unref(send_packet_.get());
    if (av_new_packet(send_packet_.get(), static_cast<int>(packet.data.size())) < 0) {
        *error = "av_new_packet failed";
        return DecodeStatus::Fatal;
    }
    std::memcpy(send_packet_->data, packet.data.data(), packet.data.size());
    send_packet_->pts = packet.pts;
    send_packet_->dts = packet.dts;
    send_packet_->duration = packet.duration;
    send_packet_->flags = packet.keyframe ? AV_PKT_FLAG_KEY : 0;

    const int result = avcodec_send_packet(context_.get(), send_packet_.get());
    av_packet_unref(send_packet_.get());

    if (result == AVERROR(EAGAIN)) {
        // Should not happen when frames are drained after every send; dropping
        // this AU keeps the pipeline alive instead of terminating the thread.
        *error = "decoder input is full; AU dropped";
        return DecodeStatus::Dropped;
    }
    if (result == AVERROR_INVALIDDATA) {
        *error = "invalid H.264 AU dropped (" + std::to_string(result) + ")";
        return DecodeStatus::Dropped;
    }
    if (result < 0) {
        *error = "avcodec_send_packet failed (" + std::to_string(result) + ")";
        return DecodeStatus::Fatal;
    }

    if (!receive_frames(sink, error)) {
        return DecodeStatus::Fatal;
    }
    return DecodeStatus::Ok;
}

bool VideoDecoder::flush(const FrameSink& sink, std::string* error) {
    if (!is_open()) {
        return true;
    }
    const int result = avcodec_send_packet(context_.get(), nullptr);
    if (result < 0 && result != AVERROR_EOF) {
        *error = "decoder flush failed (" + std::to_string(result) + ")";
        return false;
    }
    return receive_frames(sink, error);
}

}  // namespace rtc::codec
