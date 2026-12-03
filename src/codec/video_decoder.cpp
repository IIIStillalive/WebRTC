#include "codec/video_decoder.hpp"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>
#endif

extern "C" {
#include <libavutil/hwcontext.h>
#include <libavutil/pixdesc.h>
#ifdef _WIN32
#include <libavutil/hwcontext_d3d11va.h>
#endif
}

#include <cstdio>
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

AvCodecContextPtr make_context(const AVCodec* codec, const AVCodecParameters& parameters,
                               std::string* error) {
    AvCodecContextPtr context(avcodec_alloc_context3(codec));
    if (!context) {
        *error = "avcodec_alloc_context3 failed";
        return {};
    }
    if (avcodec_parameters_to_context(context.get(), &parameters) < 0) {
        *error = "avcodec_parameters_to_context failed";
        return {};
    }
    context->thread_count = 0;
    return context;
}

#ifdef _WIN32
AVPixelFormat choose_d3d11_format(AVCodecContext*, const AVPixelFormat* formats) {
    AVPixelFormat software = AV_PIX_FMT_NONE;
    for (const AVPixelFormat* format = formats; *format != AV_PIX_FMT_NONE; ++format) {
        if (*format == AV_PIX_FMT_D3D11) {
            return *format;
        }
        const auto* desc = av_pix_fmt_desc_get(*format);
        if (software == AV_PIX_FMT_NONE && desc && (desc->flags & AV_PIX_FMT_FLAG_HWACCEL) == 0) {
            software = *format;
        }
    }
    return software;
}
#endif

bool configure_d3d11(AVCodecContext& context, const AVCodec* codec, int adapter_index,
                     std::string& reason) {
#ifdef _WIN32
    if (context.codec_id != AV_CODEC_ID_H264) {
        reason = "D3D11VA mode supports H.264";
        return false;
    }
    bool supported = false;
    for (int i = 0; const auto* hw = avcodec_get_hw_config(codec, i); ++i) {
        if (hw->device_type == AV_HWDEVICE_TYPE_D3D11VA && hw->pix_fmt == AV_PIX_FMT_D3D11 &&
            (hw->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX) != 0) {
            supported = true;
            break;
        }
    }
    if (!supported) {
        reason = "the H.264 decoder has no D3D11VA device configuration";
        return false;
    }
    DXGI_ADAPTER_DESC1 selected{};
    if (adapter_index >= 0) {
        Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
        Microsoft::WRL::ComPtr<IDXGIAdapter1> requested;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(factory.GetAddressOf()))) ||
            FAILED(factory->EnumAdapters1(static_cast<UINT>(adapter_index), requested.GetAddressOf())) ||
            FAILED(requested->GetDesc1(&selected))) {
            reason = "DXGI adapter index " + std::to_string(adapter_index) + " is unavailable";
            return false;
        }
    }
    const std::string adapter_name = adapter_index >= 0 ? std::to_string(adapter_index) : "";
    AVBufferRef* device = nullptr;
    const int result = av_hwdevice_ctx_create(&device, AV_HWDEVICE_TYPE_D3D11VA,
                                              adapter_name.empty() ? nullptr : adapter_name.c_str(),
                                              nullptr, 0);
    if (result < 0) {
        reason = "D3D11 device creation failed (" + std::to_string(result) + ")";
        return false;
    }
    auto* hw = reinterpret_cast<AVHWDeviceContext*>(device->data);
    auto* d3d11 = static_cast<AVD3D11VADeviceContext*>(hw->hwctx);
    Microsoft::WRL::ComPtr<IDXGIDevice> dxgi;
    Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
    Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter1;
    DXGI_ADAPTER_DESC1 desc{};
    if (FAILED(d3d11->device->QueryInterface(IID_PPV_ARGS(dxgi.GetAddressOf()))) ||
        FAILED(dxgi->GetAdapter(adapter.GetAddressOf())) ||
        FAILED(adapter.As(&adapter1)) || FAILED(adapter1->GetDesc1(&desc)) ||
        (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0) {
        av_buffer_unref(&device);
        reason = "DXGI did not identify a physical D3D11 adapter";
        return false;
    }
    if (adapter_index >= 0 && (desc.AdapterLuid.HighPart != selected.AdapterLuid.HighPart ||
                              desc.AdapterLuid.LowPart != selected.AdapterLuid.LowPart)) {
        av_buffer_unref(&device);
        reason = "D3D11 did not open the requested DXGI adapter";
        return false;
    }
    std::printf("[decoder] D3D11VA adapter vendor=%04x device=%04x\n",
                static_cast<unsigned>(desc.VendorId), static_cast<unsigned>(desc.DeviceId));
    context.hw_device_ctx = device;
    context.get_format = choose_d3d11_format;
    return true;
#else
    static_cast<void>(context);
    static_cast<void>(codec);
    static_cast<void>(adapter_index);
    reason = "D3D11VA requires Windows";
    return false;
#endif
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

    context_ = make_context(codec, parameters, error);
    if (!context_) {
        return false;
    }
    bool hardware = false;
    if (mode_ == Mode::D3D11VA) {
        std::string reason;
        hardware = configure_d3d11(*context_, codec, adapter_index_, reason);
        if (!hardware) {
            std::printf("[decoder] D3D11VA unavailable; falling back to software (%s)\n",
                        reason.c_str());
        }
    }
    int result = avcodec_open2(context_.get(), codec, nullptr);
    if (result < 0 && hardware) {
        std::printf("[decoder] D3D11VA open failed; falling back to software (%d)\n", result);
        context_ = make_context(codec, parameters, error);
        if (!context_) {
            return false;
        }
        result = avcodec_open2(context_.get(), codec, nullptr);
    }
    if (result < 0) {
        *error = "avcodec_open2 failed";
        context_.reset();
        return false;
    }

    receive_frame_ = make_av_frame();
    send_packet_ = make_av_packet();
    time_base_ = time_base;
    last_width_ = 0;
    last_height_ = 0;
    resolution_changed_ = false;
    last_output_hardware_.reset();
    return true;
}

void VideoDecoder::close() noexcept {
    sws_.reset();
    sws_width_ = 0;
    sws_height_ = 0;
    sws_format_ = -1;
    send_packet_.reset();
    transfer_frame_.reset();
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
    const int rows = sws_scale(sws_.get(), source->data, source->linesize, 0, source->height,
                               converted->data, converted->linesize);
    if (rows != source->height) {
        *error = "sws_scale did not produce a complete frame (" + std::to_string(rows) + ")";
        return {};
    }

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

        AVFrame* source = receive_frame_.get();
        const bool hardware = source->format == AV_PIX_FMT_D3D11;
        if (hardware) {
            if (!transfer_frame_) {
                transfer_frame_ = make_av_frame();
            }
            int transfer_result = av_hwframe_transfer_data(transfer_frame_.get(), source, 0);
            if (transfer_result >= 0) {
                transfer_result = av_frame_copy_props(transfer_frame_.get(), source);
            }
            if (transfer_result < 0) {
                *error = "D3D11VA frame download failed (" + std::to_string(transfer_result) + ")";
                av_frame_unref(receive_frame_.get());
                av_frame_unref(transfer_frame_.get());
                return false;
            }
            source = transfer_frame_.get();
        }
        const bool size_changed = last_width_ != source->width || last_height_ != source->height;
        if (size_changed) {
            resolution_changed_ = last_width_ != 0;  // first frame is not a "change"
            last_width_ = source->width;
            last_height_ = source->height;
        }

        VideoFrame frame = make_output_frame(source, error);
        av_frame_unref(receive_frame_.get());
        if (hardware) {
            av_frame_unref(transfer_frame_.get());
        }
        if (!frame.valid()) {
            return false;
        }
        if (mode_ == Mode::D3D11VA && (size_changed || last_output_hardware_ != hardware)) {
            std::printf("[decoder] output backend=%s size=%dx%d\n",
                        hardware ? "d3d11va" : "software", frame.width(), frame.height());
            last_output_hardware_ = hardware;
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
