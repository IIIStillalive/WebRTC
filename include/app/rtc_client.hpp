#pragma once

#include "common/av_raii.hpp"
#include "common/av_sync.hpp"
#include "common/bounded_queue.hpp"
#include "common/encoded_packet.hpp"
#include "common/playback_clock.hpp"
#include "common/video_types.hpp"
#include "network/rtcp_sender_report.hpp"
#include "renderer/gl_renderer.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

struct GLFWwindow;

namespace rtc::network {
class UdpReceiver;
class WebRtcReceiver;
}

namespace rtc::codec {
class VideoDecoderBackend;
}

namespace rtc {

// Phase 2/3 orchestration: owns the media source, the two queues, the decoder
// thread, the render thread (main thread) and the OpenGL objects.
//
// Threads:
//   source_thread_  : Phase 2: reads packets from a media file and paces them on
//                     the media clock. Phase 3: receives UDP/RTP H.264, reorders
//                     packets in the jitter buffer, depacketizes complete access
//                     units and pushes them into PacketQueue. Both variants are
//                     producers for the same pipeline.
//   decoder_thread_ : pops PacketQueue, decodes, pushes frames into FrameQueue
//                     (drop-oldest when full).
//   main thread     : renders FrameQueue frames non-blockingly, display scheduled
//                     by media timestamps.
class RtcClient {
public:
    using RequestKeyframeCallback = std::function<void(std::uint32_t ssrc)>;
    using DecoderFactory = std::function<std::unique_ptr<codec::VideoDecoderBackend>()>;

    // Explicit audio track metadata. RTP clocks are per track.
    struct AudioTrack {
        std::uint32_t ssrc;
        std::uint8_t payload_type;
        std::uint32_t clock_rate_hz;
    };

    // Optional render-thread override for sender time. Return nullopt until
    // an anchor is available. Sender and receiver clocks must be synchronized.
    using SenderClock = std::function<std::optional<std::chrono::system_clock::time_point>(
        std::uint32_t ssrc, std::uint32_t rtp_timestamp)>;

    struct Config {
        std::size_t packet_queue_capacity = 24;
        std::size_t frame_queue_capacity = 3;
        int window_width = 1280;
        int window_height = 720;
        int display_frame_limit = 0;  // 0 = until window closes
        std::string screenshot_path;  // optional PPM captured before shutdown
        bool verify_textures = true;  // one-time GPU readback check after first upload
        // Test hooks: npaced=false pushes packets without the media clock so the
        // bounded queues saturate (queue-full / drop policy verification).
        bool pace_source = true;
        int pause_after_frame = 0;  // >0: pause at this displayed frame (self-test)
        int pause_ms = 0;           // pause length for the self-test above
        // Phase 3: >0 switches the source from the file to a bound UDP port.
        int rtp_port = 0;
        std::size_t jitter_capacity = 64;  // packets held for reordering
        int jitter_delay_ms = 30;          // playout delay of the jitter buffer
        // RTP test/diagnostic: close the window after this many ms without any
        // datagram (0 = disabled; a real client normally waits for a resume).
        int idle_exit_ms = 0;
        std::string rtcp_feedback_host;
        int rtcp_feedback_port = 0;  // Disabled by default.
        std::uint32_t rtcp_feedback_ssrc = 0x50AC7321;
        int rtcp_sr_port = 0;  // Standalone RTCP control port, 0 = disabled.
        bool measure_latency = false;
        std::string title = "RTC Video Client - Phase 5";
        // Callbacks run on their respective workers and must not throw.
        // Request callback runs on the RTP worker and must return promptly.
        RequestKeyframeCallback request_keyframe;
        DecoderFactory decoder_factory;
        std::optional<AudioTrack> audio_track;
        bool mute_audio = false;
        int av_sync_delay_ms = 0;  // Audio prebuffer with SR-based A/V sync, 0 = off.
        SenderClock sender_clock;
    };

    RtcClient();
    RtcClient(const RtcClient&) = delete;
    RtcClient& operator=(const RtcClient&) = delete;
    ~RtcClient();

    // Must be called before open_media()/open_window().
    void set_config(const Config& config) { config_ = config; }

    bool open_media(const std::string& path, std::string* error);
    // Phase 3: receive H.264 over RTP on the given UDP port instead of a file.
    // Codec parameters are H.264-only; SPS/PPS must arrive in-band (they do in
    // the bundled test stream and in the in-repo sender).
    bool open_rtp(int port, std::string* error);
#ifdef RTC_BROWSER_VIDEO
    // The connected receiver must outlive the client and its worker.
    bool open_webrtc(network::WebRtcReceiver& receiver, std::string* error);
#endif
    bool open_window(const std::string& shader_dir, std::string* error);

    // Starts the threads, runs the render loop until the window closes (or the
    // configured frame limit is reached), then shuts everything down.
    int run();

    // Toggles pause of the shared media clock (also bound to SPACE in the UI).
    void toggle_pause();

    int video_width() const noexcept { return video_width_; }
    int video_height() const noexcept { return video_height_; }
    double frame_rate() const noexcept { return frame_rate_; }
    double stream_duration_s() const noexcept { return duration_s_; }
    bool rtp_mode() const noexcept { return rtp_mode_; }

private:
    void source_loop(std::stop_token token);
    void rtp_loop(std::stop_token token);
    bool prepare_rtp_playback(std::string* error);
    void decoder_loop(std::stop_token token);
    void wait_until_due(std::int64_t media_us, std::stop_token token);
    void set_error(const std::string& message);
    std::string error_string() const;
    void capture_screenshot(const std::string& path) const;
    void record_rtp_latency(const VideoFrame& frame);
    std::optional<VideoSyncDecision> av_sync_decision(const VideoFrame& frame,
                                                     std::int64_t now_us, bool newer_frame);
    void print_summary() const;

    Config config_;
    std::string media_path_;
    std::string shader_dir_;

    AvFormatContextPtr format_;
    AvCodecParametersPtr codec_parameters_;
    AVRational time_base_{0, 1};
    int video_stream_index_ = -1;
    int video_width_ = 0;
    int video_height_ = 0;
    double frame_rate_ = 0.0;
    double duration_s_ = 0.0;

    std::unique_ptr<BoundedQueue<EncodedPacket>> packet_queue_;
    std::unique_ptr<BoundedQueue<VideoFrame>> frame_queue_;

    PlaybackClock clock_;
    GLRenderer renderer_;
    GLFWwindow* window_ = nullptr;
    bool glfw_initialized_ = false;
    bool paused_ = false;
    bool verification_done_ = false;
    bool self_pause_done_ = false;

    std::jthread source_thread_;
    std::jthread decoder_thread_;

    std::atomic<std::uint64_t> packets_read_{0};
    std::atomic<std::uint64_t> frames_decoded_{0};
    std::atomic<std::uint64_t> frames_displayed_{0};
    std::atomic<std::uint64_t> display_wait_events_{0};
    std::atomic<std::uint64_t> decoder_dropped_packets_{0};
    std::atomic<std::uint64_t> decode_total_us_{0};
    std::atomic<std::uint64_t> decode_samples_{0};

    // Phase 4 render-side statistics (render thread only).
    std::uint64_t display_reanchors_ = 0;      // future PTS jump (backlog/restart)
    std::uint64_t display_late_resyncs_ = 0;   // schedule fell > threshold behind
    std::uint64_t display_stale_drops_ = 0;
    std::uint64_t display_late_frames_ = 0;    // presented >50 ms after their due time
    std::int64_t display_late_max_us_ = 0;

    // High-water marks of the bounded queues (producer-side, single writer).
    std::atomic<std::size_t> packet_queue_max_{0};
    std::atomic<std::size_t> frame_queue_max_{0};

    // Phase 3 RTP statistics, written by the network thread and read after join.
    bool rtp_mode_ = false;
    int rtp_port_ = 0;
    std::unique_ptr<network::UdpReceiver> rtp_receiver_;  // bound in open_rtp()
#ifdef RTC_BROWSER_VIDEO
    network::WebRtcReceiver* webrtc_receiver_ = nullptr;
#endif
    std::unique_ptr<network::UdpReceiver> rtcp_receiver_;
    // The network worker owns SR ingestion; the render thread reads the mapping.
    std::mutex sender_clock_mutex_;
    network::RtpSenderClock sender_clock_{90000};
    std::optional<std::uint32_t> sender_clock_ssrc_;
    std::uint64_t sender_clock_generation_ = 0;
    std::int64_t last_sr_arrival_us_ = 0;
    std::optional<AudioPlayhead> audio_playhead_;  // Protected by sender_clock_mutex_.
    std::uint64_t av_sync_frames_ = 0;
    std::uint64_t av_sync_drops_ = 0;
    std::int64_t av_sync_skew_sum_us_ = 0;
    std::int64_t av_sync_max_skew_us_ = 0;
    std::int64_t last_latency_attempt_us_ = 0;  // Render thread only.
    std::uint64_t latency_samples_ = 0;
    double latency_sum_ms_ = 0.0;
    std::uint64_t rtp_received_ = 0;
    std::uint64_t rtp_delivered_ = 0;
    std::uint64_t rtp_lost_ = 0;
    std::uint64_t rtp_duplicates_ = 0;
    std::uint64_t rtp_reordered_ = 0;
    std::uint64_t rtp_access_units_ = 0;
    std::uint64_t rtp_dropped_access_units_ = 0;
    std::uint64_t rtp_malformed_ = 0;
    std::uint64_t rtp_malformed_datagrams_ = 0;  // subset: RTP header parse failures
    std::uint64_t rtp_overflow_dropped_ = 0;     // jitter buffer capacity overflow
    std::uint64_t rtp_queue_drops_ = 0;
    std::uint64_t rtp_keyframe_waits_ = 0;
    std::atomic<std::int64_t> last_rtp_activity_us_{0};
    std::atomic<std::uint64_t> stream_generation_{0};

    std::atomic<std::int64_t> first_display_pts_us_{0};
    std::atomic<std::int64_t> last_display_pts_us_{0};
    std::atomic<std::int64_t> first_display_wall_us_{0};
    std::atomic<std::int64_t> last_display_wall_us_{0};
    // Wall time of the initial media-clock anchor. Unlike clock_.start_wall_us(),
    // this is not moved by render-side re-anchoring, so startup latency stays
    // meaningful after a timestamp discontinuity.
    std::atomic<std::int64_t> stream_anchor_wall_us_{0};
    double wall_seconds_ = 0.0;
    mutable std::mutex error_mutex_;
    std::string decode_error_;  // guarded by error_mutex_ (written by both workers)
    std::uint64_t rtp_foreign_packets_ = 0;  // rejected SSRC/payload-type mismatches
};

}  // namespace rtc
