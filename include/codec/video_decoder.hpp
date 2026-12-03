#pragma once

#include "common/av_raii.hpp"
#include "common/encoded_packet.hpp"
#include "common/video_types.hpp"

#include <functional>
#include <optional>
#include <string>

namespace rtc::codec {

// Streaming H.264 decoder. Thread-affine: open/decode/flush/close must all run on
// the same (decoder) thread. It never touches sockets, queues or GL; decoded
// frames are handed over through a sink callback.
class VideoDecoderBackend {
public:
    // Called once per decoded frame; the frame is fully owned by the callee.
    using FrameSink = std::function<void(VideoFrame&&)>;

    enum class DecodeStatus {
        Ok,
        Dropped,  // Invalid input; decoding can continue.
        Fatal,
    };

    virtual ~VideoDecoderBackend() = default;
    // Reopening starts a fresh stream and discards buffered output.
    virtual bool open(const AVCodecParameters& parameters, AVRational time_base,
                      std::string* error) = 0;
    virtual DecodeStatus decode_checked(const EncodedPacket& packet, const FrameSink& sink,
                                        std::string* error) = 0;
    virtual bool flush(const FrameSink& sink, std::string* error) = 0;
    virtual int last_width() const noexcept = 0;
    virtual int last_height() const noexcept = 0;
    virtual bool resolution_changed() const noexcept = 0;
};

class VideoDecoder final : public VideoDecoderBackend {
public:
    enum class Mode { Software, D3D11VA };
    explicit VideoDecoder(Mode mode = Mode::Software, int adapter_index = -1)
        : mode_(mode), adapter_index_(adapter_index) {}
    VideoDecoder(const VideoDecoder&) = delete;
    VideoDecoder& operator=(const VideoDecoder&) = delete;
    ~VideoDecoder() override;

    bool open(const AVCodecParameters& parameters, AVRational time_base, std::string* error) override;
    void close() noexcept;
    bool is_open() const noexcept { return context_ != nullptr; }

    // Decodes one access unit. Zero or more frames may come out; the sink is
    // invoked on the calling thread for each of them.
    bool decode(const EncodedPacket& packet, const FrameSink& sink, std::string* error) {
        return decode_checked(packet, sink, error) == DecodeStatus::Ok;
    }

    // Detailed variant used by the decoder thread to distinguish a bad AU from
    // a fatal decoder failure. Dropped packets must not tear down the pipeline.
    DecodeStatus decode_checked(const EncodedPacket& packet, const FrameSink& sink,
                                std::string* error) override;

    // Drains buffered frames at end-of-stream.
    bool flush(const FrameSink& sink, std::string* error) override;

    // Diagnostics from the last receive loop.
    int last_width() const noexcept override { return last_width_; }
    int last_height() const noexcept override { return last_height_; }
    bool resolution_changed() const noexcept override { return resolution_changed_; }

private:
    bool receive_frames(const FrameSink& sink, std::string* error);
    VideoFrame make_output_frame(AVFrame* source, std::string* error);

    AvCodecContextPtr context_;
    AvFramePtr receive_frame_;
    AvFramePtr transfer_frame_;
    AvPacketPtr send_packet_;
    SwsContextPtr sws_;
    AVRational time_base_{0, 1};
    const Mode mode_;
    const int adapter_index_;
    std::optional<bool> last_output_hardware_;

    int sws_width_ = 0;
    int sws_height_ = 0;
    int sws_format_ = -1;

    int last_width_ = 0;
    int last_height_ = 0;
    bool resolution_changed_ = false;
};

}  // namespace rtc::codec
