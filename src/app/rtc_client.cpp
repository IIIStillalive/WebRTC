#include "app/rtc_client.hpp"

#include <glad/glad.h>

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>

#include "network/rtp_pcmu_track.hpp"
#include "network/udp_receiver.hpp"
#ifdef RTC_BROWSER_VIDEO
#include "network/webrtc_receiver.hpp"
#endif

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <limits>
#include <utility>
#include <vector>

namespace rtc {

namespace {

void sleep_briefly() {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
}

// Phase 4 render policy. A frame scheduled more than this amount in the past is
// treated as stale: when newer frames are queued, the renderer jumps to them.
constexpr std::int64_t kRenderStallThresholdUs = 150'000;
// An RTP timestamp jump larger than this means the media timeline moved (burst
// backlog drained, sender restart, IDR resync). The render clock is re-anchored
// so the next frame is presented now instead of after the stale schedule.
constexpr std::int64_t kDiscontinuityThresholdUs = 250'000;

// Diagnostic: writes the current back buffer as binary PPM (P6).
bool write_back_buffer_ppm(GLFWwindow* window, const std::string& path) {
    int width = 0;
    int height = 0;
    glfwGetFramebufferSize(window, &width, &height);
    if (width <= 0 || height <= 0) {
        return false;
    }

    std::vector<unsigned char> pixels(static_cast<std::size_t>(width) * height * 3);
    glReadBuffer(GL_BACK);
    glReadPixels(0, 0, width, height, GL_RGB, GL_UNSIGNED_BYTE, pixels.data());

    std::ofstream file(path, std::ios::binary);
    if (!file.is_open()) {
        return false;
    }
    file << "P6\n" << width << ' ' << height << "\n255\n";
    for (int y = height - 1; y >= 0; --y) {
        file.write(reinterpret_cast<const char*>(
                       pixels.data() + static_cast<std::size_t>(y) * width * 3),
                   static_cast<std::streamsize>(width) * 3);
    }
    return file.good();
}

}  // namespace

RtcClient::RtcClient() = default;

void RtcClient::set_error(const std::string& message) {
    std::lock_guard<std::mutex> lock(error_mutex_);
    if (decode_error_.empty()) {
        decode_error_ = message;
    }
}

std::string RtcClient::error_string() const {
    std::lock_guard<std::mutex> lock(error_mutex_);
    return decode_error_;
}

RtcClient::~RtcClient() {
    // Threads must be gone before queues and FFmpeg objects are destroyed.
    if (source_thread_.joinable()) {
        source_thread_.request_stop();
        source_thread_.join();
    }
    if (decoder_thread_.joinable()) {
        decoder_thread_.request_stop();
        decoder_thread_.join();
    }
    if (window_ != nullptr) {
        glfwMakeContextCurrent(window_);
        renderer_.shutdown();
        glfwDestroyWindow(window_);
        window_ = nullptr;
    }
    if (glfw_initialized_) {
        glfwTerminate();
        glfw_initialized_ = false;
    }
}

bool RtcClient::open_media(const std::string& path, std::string* error) {
    media_path_ = path;

    AVFormatContext* raw_format = nullptr;
    if (avformat_open_input(&raw_format, path.c_str(), nullptr, nullptr) < 0) {
        *error = "cannot open media file: " + path;
        return false;
    }
    format_.reset(raw_format);

    if (avformat_find_stream_info(format_.get(), nullptr) < 0) {
        *error = "avformat_find_stream_info failed";
        return false;
    }

    video_stream_index_ =
        av_find_best_stream(format_.get(), AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (video_stream_index_ < 0) {
        *error = "no video stream found";
        return false;
    }

    AVStream* stream = format_->streams[video_stream_index_];
    time_base_ = stream->time_base;
    video_width_ = stream->codecpar->width;
    video_height_ = stream->codecpar->height;

    const AVRational guessed_rate = av_guess_frame_rate(format_.get(), stream, nullptr);
    frame_rate_ = guessed_rate.num > 0 ? av_q2d(guessed_rate) : 0.0;
    duration_s_ = format_->duration != AV_NOPTS_VALUE ? format_->duration / (double)AV_TIME_BASE
                                                      : 0.0;

    // Copy codec parameters: the decoder thread must not race with the demuxer.
    codec_parameters_.reset(avcodec_parameters_alloc());
    if (!codec_parameters_) {
        *error = "avcodec_parameters_alloc failed";
        return false;
    }
    if (avcodec_parameters_copy(codec_parameters_.get(), stream->codecpar) < 0) {
        *error = "avcodec_parameters_copy failed";
        return false;
    }

    packet_queue_ = std::make_unique<BoundedQueue<EncodedPacket>>(config_.packet_queue_capacity);
    frame_queue_ = std::make_unique<BoundedQueue<VideoFrame>>(config_.frame_queue_capacity);
    return true;
}

bool RtcClient::open_rtp(int port, std::string* error) {
    if (error == nullptr) {
        return false;
    }
    if (port <= 0 || port > 65535) {
        *error = "RTP port out of range: " + std::to_string(port);
        return false;
    }
    if (config_.audio_track &&
        (config_.audio_track->payload_type != network::kPcmuPayloadType ||
         config_.audio_track->clock_rate_hz != network::kPcmuSampleRate)) {
        *error = "audio track requires PCMU/8000 (RTP payload type 0)";
        return false;
    }
    if (config_.av_sync_delay_ms != 0 &&
        (config_.av_sync_delay_ms < 1 || config_.av_sync_delay_ms > 1500 ||
         !config_.audio_track || config_.rtcp_sr_port == 0)) {
        *error = "A/V sync requires audio, Sender Reports and 1..1500 ms of audio prebuffer";
        return false;
    }

    // Bind before the window opens: a busy port or an address conflict must
    // fail startup instead of leaving a worker that exits with no video.
    rtp_receiver_ = std::make_unique<network::UdpReceiver>();
    if (!rtp_receiver_->open(port, error)) {
        rtp_receiver_.reset();
        return false;
    }
    if (config_.rtcp_sr_port != 0) {
        rtcp_receiver_ = std::make_unique<network::UdpReceiver>();
        if (config_.rtcp_sr_port == port || !rtcp_receiver_->open(config_.rtcp_sr_port, error)) {
            *error = config_.rtcp_sr_port == port ? "RTCP SR port must differ from RTP port"
                                                  : "RTCP SR bind: " + *error;
            rtcp_receiver_.reset();
            rtp_receiver_.reset();
            return false;
        }
    }

    if (!prepare_rtp_playback(error)) {
        rtcp_receiver_.reset();
        rtp_receiver_.reset();
        return false;
    }
    rtp_port_ = port;
    return true;
}

#ifdef RTC_BROWSER_VIDEO
bool RtcClient::open_webrtc(network::WebRtcReceiver& receiver, std::string* error) {
    if (!error || !prepare_rtp_playback(error)) {
        return false;
    }
    webrtc_receiver_ = &receiver;
    config_.request_keyframe = [&receiver](std::uint32_t) { receiver.request_keyframe(); };
    return true;
}
#endif

bool RtcClient::prepare_rtp_playback(std::string* error) {
    // H.264 without extradata: the decoder configures itself from the in-band
    // SPS/PPS the sender prepends to the first IDR access unit.
    codec_parameters_.reset(avcodec_parameters_alloc());
    if (!codec_parameters_) {
        *error = "avcodec_parameters_alloc failed";
        return false;
    }
    codec_parameters_->codec_type = AVMEDIA_TYPE_VIDEO;
    codec_parameters_->codec_id = AV_CODEC_ID_H264;
    time_base_ = AVRational{1, 90000};

    packet_queue_ = std::make_unique<BoundedQueue<EncodedPacket>>(config_.packet_queue_capacity);
    frame_queue_ = std::make_unique<BoundedQueue<VideoFrame>>(config_.frame_queue_capacity);
    rtp_mode_ = true;
    return true;
}

bool RtcClient::open_window(const std::string& shader_dir, std::string* error) {
    shader_dir_ = shader_dir;

    glfwSetErrorCallback([](int code, const char* description) {
        std::fprintf(stderr, "[glfw] error %d: %s\n", code, description);
    });

    if (glfwInit() != GLFW_TRUE) {
        *error = "glfwInit failed";
        return false;
    }
    glfw_initialized_ = true;

    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 3);
    glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);

    window_ = glfwCreateWindow(config_.window_width, config_.window_height, config_.title.c_str(),
                               nullptr, nullptr);
    if (window_ == nullptr) {
        *error = "glfwCreateWindow failed";
        return false;
    }

    glfwMakeContextCurrent(window_);
    glfwSwapInterval(1);

    if (gladLoadGLLoader(reinterpret_cast<GLADloadproc>(glfwGetProcAddress)) == 0) {
        *error = "gladLoadGLLoader failed";
        return false;
    }
    std::printf("[gl] %s\n", glGetString(GL_VERSION));

    if (!renderer_.initialize(shader_dir + "/video.vert", shader_dir + "/video.frag", error)) {
        return false;
    }
    renderer_.set_color_space(bt709_limited());
    renderer_.set_upload_verification(config_.verify_textures);

    glfwSetWindowUserPointer(window_, this);
    glfwSetFramebufferSizeCallback(window_, [](GLFWwindow* window, int width, int height) {
        glViewport(0, 0, width, height);
        auto* client = static_cast<RtcClient*>(glfwGetWindowUserPointer(window));
        if (client != nullptr) {
            client->renderer_.set_viewport_size(width, height);
        }
    });
    glfwSetKeyCallback(window_, [](GLFWwindow* window, int key, int /*scancode*/, int action,
                                   int /*mods*/) {
        if (action != GLFW_PRESS) {
            return;
        }
        if (key == GLFW_KEY_ESCAPE) {
            glfwSetWindowShouldClose(window, GLFW_TRUE);
        } else if (key == GLFW_KEY_SPACE) {
            if (auto* client = static_cast<RtcClient*>(glfwGetWindowUserPointer(window))) {
                client->toggle_pause();
            }
        }
    });

    int framebuffer_width = 0;
    int framebuffer_height = 0;
    glfwGetFramebufferSize(window_, &framebuffer_width, &framebuffer_height);
    glViewport(0, 0, framebuffer_width, framebuffer_height);
    renderer_.set_viewport_size(framebuffer_width, framebuffer_height);
    return true;
}

void RtcClient::toggle_pause() {
    if (clock_.paused()) {
        clock_.resume();
        paused_ = false;
        std::printf("[app] resumed\n");
    } else {
        clock_.pause();
        paused_ = true;
        std::printf("[app] paused (SPACE to resume)\n");
    }
}

void RtcClient::wait_until_due(std::int64_t media_us, std::stop_token token) {
    while (!token.stop_requested()) {
        if (clock_.paused()) {
            sleep_briefly();
            continue;
        }
        const std::int64_t due = clock_.due_wall_us(media_us);
        const std::int64_t now = PlaybackClock::now_us();
        if (now >= due) {
            return;
        }
        const std::int64_t sleep_us = std::min<std::int64_t>(due - now, 5000);
        std::this_thread::sleep_for(std::chrono::microseconds(std::max<std::int64_t>(sleep_us, 1)));
    }
}

void RtcClient::capture_screenshot(const std::string& path) const {
    if (write_back_buffer_ppm(window_, path)) {
        std::printf("[render] screenshot written: %s\n", path.c_str());
    } else {
        std::fprintf(stderr, "[render] screenshot failed: %s\n", path.c_str());
    }
}

void RtcClient::record_rtp_latency(const VideoFrame& frame) {
    if (!config_.measure_latency || frame.pts() < 0 ||
        frame.pts() > std::numeric_limits<std::uint32_t>::max()) {
        return;
    }
    const auto now_us = PlaybackClock::now_us();
    if (last_latency_attempt_us_ != 0 && now_us - last_latency_attempt_us_ < 1'000'000) {
        return;
    }
    last_latency_attempt_us_ = now_us;
    const auto rtp_timestamp = static_cast<std::uint32_t>(frame.pts());
    const auto displayed_at = std::chrono::system_clock::now();
    std::optional<std::uint32_t> ssrc;
    std::optional<std::chrono::system_clock::time_point> sender_time;
    {
        std::lock_guard lock(sender_clock_mutex_);
        if (frame.stream_generation() != sender_clock_generation_) {
            return;
        }
        ssrc = sender_clock_ssrc_;
        if (!config_.sender_clock && last_sr_arrival_us_ != 0 &&
            now_us - last_sr_arrival_us_ <= 3'000'000) {
            sender_time = sender_clock_.map(rtp_timestamp);
        }
    }
    if (ssrc && config_.sender_clock) {
        try {
            sender_time = config_.sender_clock(*ssrc, rtp_timestamp);
        } catch (const std::exception& exception) {
            std::fprintf(stderr, "[latency] sender clock callback failed: %s\n", exception.what());
            return;
        } catch (...) {
            std::fprintf(stderr, "[latency] sender clock callback failed\n");
            return;
        }
    }
    if (!sender_time || frame.stream_generation() != stream_generation_.load(std::memory_order_acquire)) {
        return;
    }
    const auto display_epoch = std::chrono::floor<std::chrono::microseconds>(displayed_at).time_since_epoch();
    const auto latency_us = display_epoch -
                            std::chrono::floor<std::chrono::microseconds>(*sender_time).time_since_epoch();
    const double latency_ms = latency_us.count() / 1000.0;
    latency_sum_ms_ += latency_ms;
    ++latency_samples_;
    std::printf("[latency] sender_to_display_ms=%.3f rtp_ts=%u display_unix_us=%lld "
                "(assumes synchronized clocks)\n",
                latency_ms, static_cast<unsigned>(rtp_timestamp),
                static_cast<long long>(display_epoch.count()));
}

std::optional<VideoSyncDecision> RtcClient::av_sync_decision(
    const VideoFrame& frame, std::int64_t now_us, bool newer_frame) {
    if (config_.av_sync_delay_ms == 0 || frame.pts() < 0 ||
        frame.pts() > std::numeric_limits<std::uint32_t>::max()) {
        return std::nullopt;
    }
    std::lock_guard lock(sender_clock_mutex_);
    if (!audio_playhead_ || frame.stream_generation() != sender_clock_generation_ ||
        last_sr_arrival_us_ == 0 || now_us - last_sr_arrival_us_ > 3'000'000) {
        return std::nullopt;
    }
    const auto sender_time = sender_clock_.map(static_cast<std::uint32_t>(frame.pts()));
    if (!sender_time) {
        return std::nullopt;
    }
    const auto sender_us = std::chrono::duration_cast<std::chrono::microseconds>(
        sender_time->time_since_epoch()).count();
    return schedule_video(sender_us, audio_playhead_, std::max(now_us, audio_playhead_->observed_at_us),
                          newer_frame);
}

void RtcClient::print_summary() const {
    if (rtp_mode_) {
        std::printf("[stats] rtp received=%llu delivered=%llu lost=%llu duplicates=%llu "
                    "reordered=%llu aus=%llu dropped_aus=%llu malformed=%llu "
                    "(rtp_parse=%llu depacketizer=%llu) keyframe_waits=%llu "
                    "queue_drops=%llu overflow_dropped=%llu foreign=%llu\n",
                    static_cast<unsigned long long>(rtp_received_),
                    static_cast<unsigned long long>(rtp_delivered_),
                    static_cast<unsigned long long>(rtp_lost_),
                    static_cast<unsigned long long>(rtp_duplicates_),
                    static_cast<unsigned long long>(rtp_reordered_),
                    static_cast<unsigned long long>(rtp_access_units_),
                    static_cast<unsigned long long>(rtp_dropped_access_units_),
                    static_cast<unsigned long long>(rtp_malformed_),
                    static_cast<unsigned long long>(rtp_malformed_datagrams_),
                    static_cast<unsigned long long>(rtp_malformed_ - rtp_malformed_datagrams_),
                    static_cast<unsigned long long>(rtp_keyframe_waits_),
                    static_cast<unsigned long long>(rtp_queue_drops_),
                    static_cast<unsigned long long>(rtp_overflow_dropped_),
                    static_cast<unsigned long long>(rtp_foreign_packets_));
    }
    if (config_.measure_latency) {
        if (latency_samples_ == 0) {
            std::printf("[stats] latency_samples=0 (sender time unavailable)\n");
        } else {
            std::printf("[stats] latency_samples=%llu avg_sender_to_display_ms=%.3f\n",
                        static_cast<unsigned long long>(latency_samples_),
                        latency_sum_ms_ / latency_samples_);
        }
    }
    if (config_.av_sync_delay_ms != 0) {
        std::printf("[avsync] frames=%llu dropped=%llu mean_abs_ms=%.3f max_abs_ms=%.3f\n",
                    static_cast<unsigned long long>(av_sync_frames_),
                    static_cast<unsigned long long>(av_sync_drops_),
                    av_sync_frames_ > 0 ? av_sync_skew_sum_us_ / (1000.0 * av_sync_frames_) : 0.0,
                    av_sync_max_skew_us_ / 1000.0);
    }
    std::printf(
        "[stats] packets=%llu frames_decoded=%llu frames_displayed=%llu "
        "frame_queue_dropped=%llu packet_queue_depth=%zu frame_queue_depth=%zu "
        "packet_queue_max=%zu frame_queue_max=%zu\n",
        static_cast<unsigned long long>(packets_read_.load()),
        static_cast<unsigned long long>(frames_decoded_.load()),
        static_cast<unsigned long long>(frames_displayed_.load()),
        static_cast<unsigned long long>(frame_queue_ ? frame_queue_->dropped_count() : 0),
        packet_queue_ ? packet_queue_->size() : 0,
        frame_queue_ ? frame_queue_->size() : 0,
        packet_queue_max_.load(std::memory_order_relaxed),
        frame_queue_max_.load(std::memory_order_relaxed));
    std::printf("[stats] wall=%.3fs process_fps=%.2f\n", wall_seconds_,
                wall_seconds_ > 0.0
                    ? frames_displayed_.load() / wall_seconds_
                    : 0.0);
    {
        const std::uint64_t samples = decode_samples_.load(std::memory_order_relaxed);
        const double avg_decode_ms =
            samples > 0
                ? static_cast<double>(decode_total_us_.load(std::memory_order_relaxed)) /
                      (1000.0 * static_cast<double>(samples))
                : 0.0;
        std::printf("[stats] decode_samples=%llu dropped_aus=%llu avg_decode=%.2fms\n",
                    static_cast<unsigned long long>(samples),
                    static_cast<unsigned long long>(
                        decoder_dropped_packets_.load(std::memory_order_relaxed)),
                    avg_decode_ms);
    }
    if (rtp_mode_) {
        std::printf("[stats] render_reanchors=%llu render_late_resyncs=%llu "
                    "render_stale_skipped=%llu render_late_frames=%llu render_late_max=%.3fs\n",
                    static_cast<unsigned long long>(display_reanchors_),
                    static_cast<unsigned long long>(display_late_resyncs_),
                    static_cast<unsigned long long>(display_stale_drops_),
                    static_cast<unsigned long long>(display_late_frames_),
                    static_cast<double>(display_late_max_us_) / 1'000'000.0);
    }
    if (frames_displayed_.load() > 0) {
        const std::int64_t first_pts = first_display_pts_us_.load();
        const std::int64_t last_pts = last_display_pts_us_.load();
        const double media_span_s = static_cast<double>(last_pts - first_pts) / 1'000'000.0;
        // Startup latency: first frame shown -> initial media-clock anchor. The
        // anchor is the pre-reanchor value so the metric stays valid after a
        // timestamp discontinuity. Playback drift: wall time between the first
        // and last displayed frame minus their media span.
        const std::int64_t stream_anchor_wall = stream_anchor_wall_us_.load();
        const double startup_s =
            stream_anchor_wall > 0
                ? static_cast<double>(first_display_wall_us_.load() - stream_anchor_wall) /
                      1'000'000.0
                : -1.0;
        const double playback_wall_s =
            static_cast<double>(last_display_wall_us_.load() - first_display_wall_us_.load()) /
            1'000'000.0;
        const double video_fps =
            playback_wall_s > 0.0
                ? static_cast<double>(frames_displayed_.load()) / playback_wall_s
                : 0.0;
        std::printf("[stats] media_span=%.3fs playback_wall=%.3fs playback_drift=%+.3fs "
                    "startup=%.3fs video_fps=%.2f\n",
                    media_span_s, playback_wall_s, playback_wall_s - media_span_s, startup_s,
                    video_fps);
    }
    const std::string error = error_string();
    if (!error.empty()) {
        std::fprintf(stderr, "[stats] last decode error: %s\n", error.c_str());
    }
}

int RtcClient::run() {
    if (window_ == nullptr || !packet_queue_ || !frame_queue_) {
        std::fprintf(stderr, "[app] run() called before open_media/open_window\n");
        return 1;
    }

    source_thread_ = std::jthread([this](std::stop_token token) {
        if (rtp_mode_) {
            rtp_loop(token);
        } else {
            source_loop(token);
        }
    });
    decoder_thread_ = std::jthread([this](std::stop_token token) { decoder_loop(token); });
    const auto run_start = std::chrono::steady_clock::now();
#ifdef RTC_BROWSER_VIDEO
    const auto browser_start_us = webrtc_receiver_ ? PlaybackClock::now_us() : 0;
#else
    constexpr std::int64_t browser_start_us = 0;
#endif

    VideoFrame pending;
    std::uint64_t anchored_generation = 0;
    std::uint64_t displayed_generation = 0;
    bool av_locked = false;
    std::int64_t last_sync_log_us = 0;
    std::uint64_t displayed = 0;
    std::uint64_t window_displayed = 0;
    bool first_frame_reported = false;
    auto render_window_start = std::chrono::steady_clock::now();

    while (glfwWindowShouldClose(window_) == GLFW_FALSE) {
        glfwPollEvents();

        const auto render_now = std::chrono::steady_clock::now();
        const auto render_elapsed = render_now - render_window_start;
        if (render_elapsed >= std::chrono::seconds(1)) {
            const double seconds = std::chrono::duration<double>(render_elapsed).count();
            std::printf("[render] fps=%.1f displayed=%llu queue=%zu\n",
                        static_cast<double>(window_displayed) / seconds,
                        static_cast<unsigned long long>(displayed), frame_queue_->size());
            render_window_start = render_now;
            window_displayed = 0;
        }

        // Optional test termination: the sender disappeared or stopped without
        // closing anything (a window close remains the default way to stop).
        if (rtp_mode_ && config_.idle_exit_ms > 0 &&
            (browser_start_us != 0 || frames_displayed_.load(std::memory_order_relaxed) > 0)) {
            const std::int64_t last_activity =
                std::max(browser_start_us, last_rtp_activity_us_.load(std::memory_order_relaxed));
            if (last_activity > 0 &&
                PlaybackClock::now_us() - last_activity >
                    static_cast<std::int64_t>(config_.idle_exit_ms) * 1000) {
                std::printf("[app] no RTP packets for %d ms; stopping\n",
                            config_.idle_exit_ms);
                glfwSetWindowShouldClose(window_, GLFW_TRUE);
            }
        }

        if (!pending.valid()) {
            VideoFrame frame;
            if (frame_queue_->try_pop(frame)) {
                pending = std::move(frame);
            } else if (frame_queue_->closed()) {
                break;  // decoder finished and the queue is drained
            }
        }

        if (pending.valid()) {
#ifdef RTC_BROWSER_VIDEO
            if (webrtc_receiver_ && clock_.paused() && frame_queue_->closed()) {
                break;
            }
#endif
            if (pending.stream_generation() != stream_generation_.load(std::memory_order_acquire)) {
                pending = VideoFrame{};
                continue;
            }
            if (clock_.paused()) {
                glfwWaitEventsTimeout(0.02);
                continue;
            }

            // RTP timestamps follow the sender's capture clock. A large jump
            // (burst backlog, sender restart, post-loss IDR) invalidates the
            // current media->wall mapping; re-anchor so presentation resumes now.
            if (pending.stream_generation() != anchored_generation) {
                clock_.reanchor(pending.pts_us());
                anchored_generation = pending.stream_generation();
                ++display_reanchors_;
            } else if (rtp_mode_ && displayed > 0 &&
                       pending.stream_generation() == displayed_generation) {
                const std::int64_t gap =
                    pending.pts_us() - last_display_pts_us_.load(std::memory_order_relaxed);
                if (gap > kDiscontinuityThresholdUs || gap < -kDiscontinuityThresholdUs) {
                    clock_.reanchor(pending.pts_us());
                    ++display_reanchors_;
                    std::printf("[render] timestamp discontinuity %+.3fs at pts_us=%lld; "
                                "clock re-anchored\n",
                                static_cast<double>(gap) / 1'000'000.0,
                                static_cast<long long>(pending.pts_us()));
                }
            }

            const std::int64_t now = PlaybackClock::now_us();
            const auto sync = av_sync_decision(
                pending, now, config_.av_sync_delay_ms > 0 && frame_queue_->size() > 0);
            if (sync.has_value() != av_locked) {
                av_locked = sync.has_value();
                std::printf("[avsync] %s steady_us=%lld\n", av_locked ? "locked" : "video clock fallback",
                            static_cast<long long>(now));
                if (!av_locked) {
                    clock_.reanchor(pending.pts_us());
                }
            }
            if (sync && sync->action == VideoSyncAction::Drop) {
                VideoFrame latest;
                std::size_t skipped = 0;
                if (frame_queue_->try_pop_latest(latest, &skipped)) {
                    av_sync_drops_ += skipped + 1;
                    pending = std::move(latest);
                    continue;
                }
            }
            const std::int64_t due = sync
                ? now + (sync->action == VideoSyncAction::Wait ? sync->skew_us : 0)
                : clock_.due_wall_us(pending.pts_us());

            if (now >= due) {
                const std::int64_t lateness_us = now - due;
                if (lateness_us > display_late_max_us_) {
                    display_late_max_us_ = lateness_us;
                }
                if (lateness_us > 50'000) {
                    ++display_late_frames_;
                }
                // The media schedule is far behind wall time (sender pause,
                // long render stall, accumulated backlog). Jump to the newest
                // queued frame and re-anchor so presentation resumes now.
                if (!sync && rtp_mode_ && now - due > kDiscontinuityThresholdUs) {
                    const double late_s =
                        static_cast<double>(now - due) / 1'000'000.0;
                    VideoFrame latest;
                    std::size_t skipped = 0;
                    if (frame_queue_->try_pop_latest(latest, &skipped)) {
                        display_stale_drops_ += skipped + 1;
                        pending = std::move(latest);
                        if (pending.stream_generation() != anchored_generation) {
                            continue;
                        }
                    }
                    clock_.reanchor(pending.pts_us());
                    ++display_late_resyncs_;
                    std::printf("[render] renderer late by %.3fs at pts_us=%lld; "
                                "clock re-anchored\n",
                                late_s, static_cast<long long>(pending.pts_us()));
                    // Presentation continues immediately below.
                } else if (!sync && rtp_mode_ && displayed > 0 &&
                           now - due > kRenderStallThresholdUs) {
                    // Mild lag: showing the oldest queued frame would only add
                    // latency. Jump to the newest frame instead.
                    VideoFrame latest;
                    std::size_t skipped = 0;
                    if (frame_queue_->try_pop_latest(latest, &skipped)) {
                        display_stale_drops_ += skipped + 1;
                        std::printf("[render] behind by %.3fs; skipped %zu stale frame(s)\n",
                                    static_cast<double>(now - due) / 1'000'000.0, skipped + 1);
                        pending = std::move(latest);
                        continue;
                    }
                }
                if (pending.stream_generation() != stream_generation_.load(std::memory_order_acquire)) {
                    pending = VideoFrame{};
                    continue;
                }
                if (!pending.is_yuv420p()) {
                    std::fprintf(stderr, "[render] decoded frame is not YUV420P\n");
                    pending = VideoFrame{};
                    continue;
                }
                if (!first_frame_reported) {
                    first_frame_reported = true;
                    std::printf("[render] first frame displayed (pts_us=%lld)\n",
                                static_cast<long long>(pending.pts_us()));
                }

                // Verify only the first upload: a GPU readback per frame would
                // stall a 30-60 fps stream.
                const bool verify_this_frame = config_.verify_textures && !verification_done_;
                renderer_.set_upload_verification(verify_this_frame);
                renderer_.upload_frame(pending.yuv420p_view());
                if (verify_this_frame) {
                    verification_done_ = true;
                    renderer_.set_upload_verification(false);
                    if (renderer_.last_upload_verified()) {
                        std::printf("[render] texture verification passed\n");
                    } else {
                        std::fprintf(stderr, "[render] texture verification failed: %s\n",
                                     renderer_.last_upload_error().c_str());
                    }
                }

                if (pending.width() != video_width_ || pending.height() != video_height_) {
                    if (video_width_ != 0) {
                        std::printf("[render] video size changed to %dx%d\n", pending.width(),
                                    pending.height());
                    }
                }
                video_width_ = pending.width();
                video_height_ = pending.height();
                if (displayed == 0) {
                    first_display_pts_us_.store(pending.pts_us(), std::memory_order_relaxed);
                }
                last_display_pts_us_.store(pending.pts_us(), std::memory_order_relaxed);
                const std::int64_t display_wall = PlaybackClock::now_us();
                if (displayed == 0) {
                    first_display_wall_us_.store(display_wall, std::memory_order_relaxed);
                }
                last_display_wall_us_.store(display_wall, std::memory_order_relaxed);
                renderer_.draw();
                glfwSwapBuffers(window_);
                if (sync) {
                    const auto shown_at = PlaybackClock::now_us();
                    const auto skew_us = sync->skew_us - (shown_at - now);
                    const auto magnitude = std::abs(skew_us);
                    ++av_sync_frames_;
                    av_sync_skew_sum_us_ += magnitude;
                    av_sync_max_skew_us_ = std::max(av_sync_max_skew_us_, magnitude);
                    if (shown_at - last_sync_log_us >= 1'000'000) {
                        std::printf("[avsync] skew_ms=%+.3f video_rtp=%lld\n", skew_us / 1000.0,
                                    static_cast<long long>(pending.pts()));
                        last_sync_log_us = shown_at;
                    }
                }
                if (rtp_mode_) {
                    record_rtp_latency(pending);
                }
                if (pending.stream_generation() != displayed_generation) {
                    displayed_generation = pending.stream_generation();
                    std::printf("[render] stream generation=%llu first frame displayed\n",
                                static_cast<unsigned long long>(displayed_generation));
                }
                pending = VideoFrame{};
                ++displayed;
                ++window_displayed;
                frames_displayed_.store(displayed, std::memory_order_relaxed);

                // Scripted pause: exercises the same PlaybackClock path as SPACE.
                if (config_.pause_after_frame > 0 && !self_pause_done_ &&
                    displayed == static_cast<std::uint64_t>(config_.pause_after_frame)) {
                    self_pause_done_ = true;
                    std::printf("[app] self-test pause at frame %llu for %d ms\n",
                                static_cast<unsigned long long>(displayed), config_.pause_ms);
                    clock_.pause();
                    const auto resume_at = std::chrono::steady_clock::now() +
                                           std::chrono::milliseconds(config_.pause_ms);
                    while (std::chrono::steady_clock::now() < resume_at) {
                        glfwWaitEventsTimeout(0.02);  // keep the window responsive while paused
                    }
                    clock_.resume();
                    std::printf("[app] self-test pause released\n");
                }

                if (config_.display_frame_limit > 0 &&
                    displayed >= static_cast<std::uint64_t>(config_.display_frame_limit)) {
                    break;
                }
            } else {
                const double seconds = static_cast<double>(due - now) / 1'000'000.0;
                glfwWaitEventsTimeout(std::min(seconds, 0.02));
                display_wait_events_.fetch_add(1, std::memory_order_relaxed);
            }
        } else {
            glfwWaitEventsTimeout(0.005);
        }
    }

    // Screenshot must be captured while the context is current and before shutdown.
    std::printf("[app] render loop finished (displayed=%llu)\n",
                static_cast<unsigned long long>(displayed));
    if (!config_.screenshot_path.empty()) {
        renderer_.draw();
        capture_screenshot(config_.screenshot_path);
    }

    source_thread_.request_stop();
    decoder_thread_.request_stop();
    packet_queue_->close();
    frame_queue_->close();
    source_thread_.join();
    decoder_thread_.join();
    std::printf("[app] worker threads joined\n");

    wall_seconds_ = std::chrono::duration<double>(std::chrono::steady_clock::now() - run_start).count();

    renderer_.shutdown();
    print_summary();

    const std::string worker_error = error_string();
    if (!worker_error.empty()) {
        std::fprintf(stderr, "[app] worker error: %s\n", worker_error.c_str());
    }
    const bool displayed_any = frames_displayed_.load(std::memory_order_relaxed) > 0;

    glfwMakeContextCurrent(window_);
    glfwDestroyWindow(window_);
    window_ = nullptr;
    glfwTerminate();
    glfw_initialized_ = false;
    // A worker failure or a run that never showed a frame must not look like
    // success to an automated caller.
    return (!worker_error.empty() || !displayed_any) ? 2 : 0;
}

}  // namespace rtc
