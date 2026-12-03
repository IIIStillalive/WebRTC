#include "app/rtc_client.hpp"

#include "audio/pcm_output.hpp"
#include "codec/video_decoder.hpp"
#include "network/h264_depacketizer.hpp"
#include "network/jitter_buffer.hpp"
#include "network/rtcp_feedback.hpp"
#include "network/rtp_packet.hpp"
#include "network/rtp_pcmu_track.hpp"
#include "network/rtp_source.hpp"
#include "network/udp_receiver.hpp"
#ifdef RTC_BROWSER_VIDEO
#include "network/webrtc_receiver.hpp"
#endif

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <exception>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace rtc {

namespace {

std::int64_t ticks_to_us(std::int64_t ticks, AVRational time_base) {
    if (ticks == AV_NOPTS_VALUE || time_base.num == 0) {
        return 0;
    }
    return static_cast<std::int64_t>(static_cast<double>(ticks) * av_q2d(time_base) * 1'000'000.0);
}

void sleep_briefly() {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
}

}  // namespace

void RtcClient::source_loop(std::stop_token token) {
    AvPacketPtr packet = make_av_packet();
    bool anchor_recorded = false;

    while (!token.stop_requested()) {
        if (clock_.paused()) {
            sleep_briefly();
            continue;
        }

        const int read_result = av_read_frame(format_.get(), packet.get());
        if (read_result < 0) {
            break;  // end of file
        }

        if (packet->stream_index != video_stream_index_) {
            av_packet_unref(packet.get());
            continue;
        }

        const std::int64_t dts_us =
            ticks_to_us(packet->dts != AV_NOPTS_VALUE ? packet->dts : packet->pts, time_base_);

        // The first packet anchors the media clock (used by producer and renderer).
        // In unpaced (stress-test) mode packets are pushed as fast as possible.
        if (config_.pace_source) {
            clock_.start(dts_us);
            if (!anchor_recorded) {
                anchor_recorded = true;
                stream_anchor_wall_us_.store(clock_.start_wall_us(),
                                            std::memory_order_relaxed);
            }
            wait_until_due(dts_us, token);
        }

        EncodedPacket encoded;
        encoded.data.assign(packet->data, packet->data + packet->size);
        encoded.pts = packet->pts;
        encoded.dts = packet->dts;
        encoded.duration = packet->duration;
        encoded.keyframe = (packet->flags & AV_PKT_FLAG_KEY) != 0;
        av_packet_unref(packet.get());

        packets_read_.fetch_add(1, std::memory_order_relaxed);

        // Never block indefinitely on a full queue: stay responsive to stop().
        while (!token.stop_requested() && !clock_.paused()) {
            if (packet_queue_->try_push_for(std::move(encoded), std::chrono::milliseconds(20))) {
                const std::size_t depth = packet_queue_->size();
                if (depth > packet_queue_max_.load(std::memory_order_relaxed)) {
                    packet_queue_max_.store(depth, std::memory_order_relaxed);
                }
                break;
            }
            if (packet_queue_->closed()) {
                break;
            }
            // Timed out because the decoder is behind: retry with the same object.
            // try_push_for only moves on success, so `encoded` is still intact.
        }
    }

    packet_queue_->close();
}

void RtcClient::rtp_loop(std::stop_token token) {
#ifdef RTC_BROWSER_VIDEO
    auto* const browser = webrtc_receiver_;
#endif
    auto* const receiver = rtp_receiver_.get();
    if ((!receiver || !receiver->is_open())
#ifdef RTC_BROWSER_VIDEO
        && !browser
#endif
    ) {
        const std::string message = "RTP receiver is not bound";
        std::fprintf(stderr, "[rtp] %s\n", message.c_str());
        set_error(message);
        packet_queue_->close();
        frame_queue_->close();
        return;
    }
    std::string error;
    if (receiver) {
        std::printf("[rtp] listening on udp://0.0.0.0:%d (jitter=%zu packets, delay=%d ms)\n",
                    rtp_port_, config_.jitter_capacity, config_.jitter_delay_ms);
    }

    network::JitterBuffer jitter(config_.jitter_capacity,
                                 static_cast<std::int64_t>(config_.jitter_delay_ms) * 1000);
    std::optional<network::RtpPcmuTrack> audio_track;
    std::optional<network::PcmuBlock> pending_audio;
    audio::PcmOutput audio_output;
    std::uint64_t audio_backpressure = 0;
    std::uint64_t audio_route_drops = 0;
    std::uint64_t audio_pause_packets = 0;
    const bool sync_audio = config_.av_sync_delay_ms > 0;
    bool audio_paused = false;
    network::RtpSenderClock audio_sr_clock(network::kPcmuSampleRate);
    std::int64_t audio_sr_arrival_us = 0;
    std::optional<std::uint32_t> latest_audio_timestamp;
    std::optional<std::uint32_t> last_audio_cursor;
    std::int64_t audio_cursor_poll_us = 0;
    if (config_.audio_track) {
        const int delay_ms = std::max(config_.jitter_delay_ms, config_.av_sync_delay_ms);
        const auto capacity = sync_audio
            ? std::max(config_.jitter_capacity, static_cast<std::size_t>((delay_ms + 9) / 10 + 8))
            : config_.jitter_capacity;
        audio_track.emplace(config_.audio_track->ssrc, capacity,
                            static_cast<std::int64_t>(delay_ms) * 1000);
        if (!audio_output.open(error)) {
            set_error(error);
            std::fprintf(stderr, "[audio] %s\n", error.c_str());
            packet_queue_->close();
            frame_queue_->close();
            return;
        }
        std::printf("[audio] WaveOut open, PCMU/8000 mono (ssrc=%u, muted=%d)\n",
                    static_cast<unsigned>(config_.audio_track->ssrc), config_.mute_audio ? 1 : 0);
    }
    network::H264Depacketizer depacketizer;
    network::RtpSource source;
    network::KeyframeFeedbackLimiter feedback_limiter;
    std::optional<std::uint32_t> awaiting_idr_ssrc;
    std::optional<std::uint32_t> active_ssrc;
    std::uint32_t active_rtp_timestamp = 0;
    std::vector<std::uint8_t> control_datagram;
    bool receive_reports = rtcp_receiver_ != nullptr;
    if (receive_reports) {
        std::printf("[rtcp] listening for Sender Reports on UDP %d\n", config_.rtcp_sr_port);
    }
    network::BufferedPacket held;
    std::int64_t held_arrival_us = 0;
    std::uint64_t generation = 0;
    std::vector<std::uint8_t> datagram;
    std::uint64_t malformed = 0;
    std::uint64_t queue_drops = 0;
    std::uint64_t foreign = 0;  // Packets rejected by source selection or restart probation.
    bool clock_anchored = false;
    bool socket_failed = false;
    auto rate_window_start = std::chrono::steady_clock::now();
    std::uint64_t rate_last_received = 0;

    while (!token.stop_requested() && !packet_queue_->closed() && !socket_failed) {
#ifdef RTC_BROWSER_VIDEO
        if (browser && browser->disconnected()) {
            std::printf("[webrtc] peer disconnected\n");
            break;
        }
#endif
        const bool paused = sync_audio && clock_.paused();
        if (paused != audio_paused) {
            audio_paused = paused;
            if (paused) {
                if (!audio_output.reset(error)) {
                    set_error(error);
                    std::fprintf(stderr, "[audio] %s\n", error.c_str());
                    break;
                }
                audio_track->reset_stream();
                pending_audio.reset();
                last_audio_cursor.reset();
                std::lock_guard lock(sender_clock_mutex_);
                audio_playhead_.reset();
            }
            std::printf("[avsync] audio %s steady_us=%lld\n", paused ? "paused" : "resumed",
                        static_cast<long long>(PlaybackClock::now_us()));
        }
        // Receive a batch. The first call waits 5 ms so a stop request is
        // observed promptly; further calls only drain what is already queued.
        for (int i = 0; i < 64; ++i) {
            const int timeout_ms = i == 0 ? 5 : 0;
            const std::uint8_t* datagram_data = nullptr;
            std::size_t datagram_size = 0;
            auto result = network::ReceiveResult::Timeout;
#ifdef RTC_BROWSER_VIDEO
            if (browser) {
                const auto packet = browser->receive(std::chrono::milliseconds(timeout_ms));
                if (!packet.empty()) {
                    result = network::ReceiveResult::Data;
                    datagram_data = packet.data();
                    datagram_size = packet.size();
                }
            } else
#endif
            {
                result = receiver->receive(&datagram, &datagram_size, timeout_ms, &error);
                datagram_data = datagram.data();
            }
            if (result == network::ReceiveResult::Timeout) {
                break;
            }
            if (result == network::ReceiveResult::Error) {
                std::fprintf(stderr, "[rtp] %s\n", error.c_str());
                set_error(error);  // a socket failure is a worker failure (exit 2)
                socket_failed = true;
                break;
            }
            const auto arrival_us = PlaybackClock::now_us();
            if (receiver) {
                last_rtp_activity_us_.store(arrival_us, std::memory_order_relaxed);
            }
            network::RtpHeader header;
            std::string parse_error;
            if (!network::parse_rtp(datagram_data, datagram_size, &header, &parse_error)) {
                ++malformed;
                if (malformed <= 3) {
                    std::fprintf(stderr, "[rtp] malformed datagram: %zu bytes, error=\"%s\"\n",
                                 datagram_size, parse_error.c_str());
                }
                continue;
            }
#ifdef RTC_BROWSER_VIDEO
            if (browser) {
                if (!browser->accepts(header.payload_type, header.ssrc)) {
                    ++foreign;
                    continue;
                }
                last_rtp_activity_us_.store(arrival_us, std::memory_order_relaxed);
            }
#endif
            const std::span payload(datagram_data + header.header_size, header.payload_size);
            if (audio_track) {
                using Route = network::RtpPcmuTrack::Route;
                const auto route = audio_track->route(header);
                if (route == Route::Audio) {
                    latest_audio_timestamp = header.timestamp;
                    if (audio_paused) {
                        ++audio_pause_packets;
                    } else {
                        audio_track->push(header, payload, arrival_us);
                    }
                    continue;
                }
                if (route == Route::Ignore) {
                    ++audio_route_drops;
                    continue;
                }
            } else if (header.payload_type == network::kPcmuPayloadType) {
                // Reserved static audio payload type, even with audio disabled.
                continue;
            }
            using Action = network::RtpSource::Action;
            const auto action = source.observe(header, payload, arrival_us);
            if (action == Action::Drop) {
                ++foreign;
                continue;
            }
            if (action == Action::Hold) {
                held.header = header;
                held.payload.assign(payload.begin(), payload.end());
                held_arrival_us = arrival_us;
                continue;
            }
            if (action == Action::Restart) {
                const auto jitter_discarded = jitter.size();
                stream_generation_.store(++generation, std::memory_order_release);
                packet_queue_->discard_pending();
                frame_queue_->discard_pending();
                jitter.reset_stream();
                depacketizer.reset(false);
                awaiting_idr_ssrc.reset();
                jitter.push(held.header, held.payload.data(), held.payload.size(), held_arrival_us);
                std::printf("[rtp] sender restart: generation=%llu ssrc=%08x first_seq=%u "
                            "jitter_discarded=%zu\n",
                            static_cast<unsigned long long>(generation),
                            static_cast<unsigned>(header.ssrc),
                            static_cast<unsigned>(held.header.sequence), jitter_discarded);
            }
            if (!active_ssrc || action == Action::Restart) {
                active_ssrc = header.ssrc;
                std::lock_guard lock(sender_clock_mutex_);
                sender_clock_ssrc_ = active_ssrc;
                sender_clock_generation_ = generation;
                sender_clock_.reset();
                last_sr_arrival_us_ = 0;
            }
            active_rtp_timestamp = header.timestamp;
            jitter.push(header, payload.data(), payload.size(), arrival_us);
        }
        if (socket_failed) {
            break;
        }

        for (int i = 0; receive_reports && i < 8; ++i) {
            std::size_t size = 0;
            const auto result = rtcp_receiver_->receive(&control_datagram, &size, 0, &error);
            if (result == network::ReceiveResult::Error) {
                std::fprintf(stderr, "[rtcp] SR receive disabled: %s\n", error.c_str());
                receive_reports = false;
                break;
            }
            if (result == network::ReceiveResult::Timeout) {
                break;
            }
            const auto control = std::span(control_datagram).first(size);
            if (sync_audio && latest_audio_timestamp) {
                const auto audio_report = network::parse_sender_report(control, config_.audio_track->ssrc);
                if (audio_report) {
                    const auto delta = static_cast<std::int32_t>(
                        audio_report->rtp_timestamp - *latest_audio_timestamp);
                    if (delta >= -network::kPcmuSampleRate && delta <= network::kPcmuSampleRate &&
                        audio_sr_clock.update(*audio_report, std::chrono::system_clock::now())) {
                        audio_sr_arrival_us = PlaybackClock::now_us();
                        std::printf("[rtcp] accepted audio SR ssrc=%08x rtp_ts=%u\n",
                                    static_cast<unsigned>(audio_report->ssrc),
                                    static_cast<unsigned>(audio_report->rtp_timestamp));
                    }
                }
            }
            if (!active_ssrc) {
                continue;
            }
            const auto report = network::parse_sender_report(control, *active_ssrc);
            if (!report) {
                continue;
            }
            // Delayed reports, including those from a previous incarnation of
            // this SSRC, must be close to the current RTP timeline.
            const auto delta = static_cast<std::int32_t>(
                report->rtp_timestamp - active_rtp_timestamp);
            if (delta < -90000 || delta > 90000) {
                continue;
            }
            {
                std::lock_guard lock(sender_clock_mutex_);
                if (!sender_clock_.update(*report, std::chrono::system_clock::now())) {
                    continue;
                }
                last_sr_arrival_us_ = PlaybackClock::now_us();
            }
            std::printf("[rtcp] accepted SR ssrc=%08x rtp_ts=%u ntp=%016llx packets=%u octets=%u\n",
                        static_cast<unsigned>(report->ssrc),
                        static_cast<unsigned>(report->rtp_timestamp),
                        static_cast<unsigned long long>(report->ntp_timestamp),
                        static_cast<unsigned>(report->packet_count),
                        static_cast<unsigned>(report->octet_count));
        }

        const std::int64_t now_us = PlaybackClock::now_us();
        for (int i = 0; audio_track && i < 8; ++i) {
            if (!pending_audio) {
                pending_audio = audio_track->pop_due(now_us);
                if (!pending_audio) {
                    break;
                }
            }
            const auto result = audio_output.write(pending_audio->samples, pending_audio->rtp_timestamp,
                                                   config_.mute_audio, error);
            if (result == audio::PcmOutput::Result::Error) {
                set_error(error);
                std::fprintf(stderr, "[audio] %s\n", error.c_str());
                socket_failed = true;
                break;
            }
            if (result == audio::PcmOutput::Result::Full) {
                ++audio_backpressure;
                break;  // Retry this block before draining more audio.
            }
            pending_audio.reset();
        }
        if (socket_failed) {
            break;
        }
        if (sync_audio && !audio_paused && now_us - audio_cursor_poll_us >= 10'000) {
            audio_cursor_poll_us = now_us;
            const auto cursor = audio_output.playback_timestamp();
            const bool fresh = audio_sr_arrival_us != 0 && now_us - audio_sr_arrival_us <= 3'000'000;
            if (!cursor || !fresh) {
                last_audio_cursor.reset();
                std::lock_guard lock(sender_clock_mutex_);
                audio_playhead_.reset();
            } else if (cursor != last_audio_cursor) {
                last_audio_cursor = cursor;
                const auto sender_time = audio_sr_clock.map(*cursor);
                if (sender_time) {
                    const auto sender_us = std::chrono::duration_cast<std::chrono::microseconds>(
                        sender_time->time_since_epoch()).count();
                    std::lock_guard lock(sender_clock_mutex_);
                    audio_playhead_ = AudioPlayhead{sender_us, PlaybackClock::now_us()};
                }
            }
        }
        network::BufferedPacket buffered;
        while (jitter.pop_due(now_us, &buffered)) {
            const bool waiting_before = depacketizer.waiting_for_keyframe();
            network::H264AccessUnit access_unit;
            const bool delivered = depacketizer.push(buffered.header, buffered.payload.data(),
                                                     buffered.payload.size(), &access_unit);
            if (!waiting_before && depacketizer.waiting_for_keyframe()) {
                std::printf("[rtp] loss detected at seq %u; waiting for IDR\n",
                            static_cast<unsigned>(buffered.header.sequence));
                if (config_.rtcp_feedback_port != 0) {
                    awaiting_idr_ssrc = buffered.header.ssrc;
                }
                if (config_.request_keyframe) {
                    try {
                        config_.request_keyframe(buffered.header.ssrc);
                    } catch (const std::exception& exception) {
                        set_error(std::string("keyframe request failed: ") + exception.what());
                        socket_failed = true;
                        break;
                    } catch (...) {
                        set_error("keyframe request failed");
                        socket_failed = true;
                        break;
                    }
                }
            }
            if (!delivered) {
                continue;
            }
            if (!clock_anchored) {
                clock_.start(
                    ticks_to_us(static_cast<std::int64_t>(access_unit.rtp_timestamp), time_base_));
                stream_anchor_wall_us_.store(clock_.start_wall_us(),
                                            std::memory_order_relaxed);
                clock_anchored = true;
            }

            EncodedPacket encoded;
            encoded.data = std::move(access_unit.data);
            encoded.pts = static_cast<std::int64_t>(access_unit.rtp_timestamp);
            encoded.dts = encoded.pts;
            encoded.keyframe = access_unit.keyframe;
            encoded.stream_generation = generation;

            // The network thread must stay responsive: bounded retry, then drop
            // the AU rather than blocking receive indefinitely.
            bool pushed = false;
            for (int attempt = 0; attempt < 8 && !token.stop_requested(); ++attempt) {
                if (packet_queue_->try_push_for(std::move(encoded), std::chrono::milliseconds(5))) {
                    pushed = true;
                    break;
                }
                if (packet_queue_->closed()) {
                    break;
                }
            }
            if (pushed) {
                if (access_unit.keyframe && waiting_before) {
                    awaiting_idr_ssrc.reset();
                    std::printf("[rtp] IDR received at seq %u; resuming\n",
                                static_cast<unsigned>(buffered.header.sequence));
                }
                packets_read_.fetch_add(1, std::memory_order_relaxed);
                const std::size_t depth = packet_queue_->size();
                if (depth > packet_queue_max_.load(std::memory_order_relaxed)) {
                    packet_queue_max_.store(depth, std::memory_order_relaxed);
                }
            } else {
                ++queue_drops;
                if (access_unit.keyframe && awaiting_idr_ssrc) {
                    depacketizer.reset(false);
                }
            }
        }

        if (receiver && awaiting_idr_ssrc && !token.stop_requested() && !socket_failed &&
            feedback_limiter.allow(PlaybackClock::now_us())) {
            const auto feedback = network::encode_keyframe_feedback(
                {network::FeedbackKind::Pli, config_.rtcp_feedback_ssrc, *awaiting_idr_ssrc});
            if (receiver->send_to(config_.rtcp_feedback_host, config_.rtcp_feedback_port,
                                 feedback, error)) {
                std::printf("[rtcp] sent PLI media_ssrc=%08x\n",
                            static_cast<unsigned>(*awaiting_idr_ssrc));
            } else {
                std::fprintf(stderr, "[rtcp] PLI send failed: %s\n", error.c_str());
            }
        }

        // Per-second receive diagnostics: exposes socket overflow (burst loss)
        // and packet-queue backpressure while the stream is live.
        const auto rate_now = std::chrono::steady_clock::now();
        const auto rate_elapsed = rate_now - rate_window_start;
        if (rate_elapsed >= std::chrono::seconds(1)) {
            const network::JitterStats jitter_stats = jitter.stats();
            const double rate_seconds =
                std::chrono::duration<double>(rate_elapsed).count();
            std::printf("[rtp] rate=%.0f pkt/s received=%llu delivered=%llu lost=%llu "
                        "overflow=%llu aus=%llu jitter_depth=%zu packet_queue=%zu\n",
                        static_cast<double>(jitter_stats.received - rate_last_received) /
                            rate_seconds,
                        static_cast<unsigned long long>(jitter_stats.received),
                        static_cast<unsigned long long>(jitter_stats.delivered),
                        static_cast<unsigned long long>(jitter_stats.lost),
                        static_cast<unsigned long long>(jitter_stats.overflow_dropped),
                        static_cast<unsigned long long>(depacketizer.stats().access_units),
                        jitter.size(), packet_queue_->size());
            rate_window_start = rate_now;
            rate_last_received = jitter_stats.received;
        }
    }

    if (audio_track) {
        if (!audio_output.close(error)) {
            set_error(error);
            std::fprintf(stderr, "[audio] %s\n", error.c_str());
        } else {
            std::printf("[audio] WaveOut closed\n");
        }
        const auto& network_stats = audio_track->jitter_stats();
        const auto& decode = audio_track->stats();
        const auto& output = audio_output.stats();
        std::printf("[audio] packets=%llu decoded_blocks=%llu decoded_samples=%llu "
                    "lost=%llu duplicates=%llu reordered=%llu overflow=%llu "
                    "timestamp_discontinuities=%llu gap_samples=%llu invalid_payloads=%llu "
                    "route_drops=%llu backpressure=%llu pause_packets=%llu "
                    "completed_blocks=%llu completed_samples=%llu "
                    "cancelled_blocks=%llu played_pcm_peak=%d\n",
                    static_cast<unsigned long long>(network_stats.received),
                    static_cast<unsigned long long>(decode.decoded_blocks),
                    static_cast<unsigned long long>(decode.decoded_samples),
                    static_cast<unsigned long long>(network_stats.lost),
                    static_cast<unsigned long long>(network_stats.duplicates),
                    static_cast<unsigned long long>(network_stats.reordered),
                    static_cast<unsigned long long>(network_stats.overflow_dropped),
                    static_cast<unsigned long long>(decode.timestamp_discontinuities),
                    static_cast<unsigned long long>(decode.timestamp_gap_samples),
                    static_cast<unsigned long long>(decode.invalid_payloads),
                    static_cast<unsigned long long>(audio_route_drops),
                    static_cast<unsigned long long>(audio_backpressure),
                    static_cast<unsigned long long>(audio_pause_packets),
                    static_cast<unsigned long long>(output.completed_blocks),
                    static_cast<unsigned long long>(output.completed_samples),
                    static_cast<unsigned long long>(output.cancelled_blocks), output.completed_peak);
    }
    rtp_received_ = jitter.stats().received;
    rtp_delivered_ = jitter.stats().delivered;
    rtp_lost_ = jitter.stats().lost;
    rtp_duplicates_ = jitter.stats().duplicates;
    rtp_reordered_ = jitter.stats().reordered;
    rtp_access_units_ = depacketizer.stats().access_units;
    rtp_dropped_access_units_ = depacketizer.stats().dropped_access_units;
    rtp_malformed_ = malformed + depacketizer.stats().malformed_packets;
    rtp_malformed_datagrams_ = malformed;
    rtp_overflow_dropped_ = jitter.stats().overflow_dropped;
    rtp_foreign_packets_ = foreign;
    rtp_queue_drops_ = queue_drops;
    rtp_keyframe_waits_ = depacketizer.stats().keyframe_waits;

    std::printf("[rtp] received=%llu delivered=%llu lost=%llu duplicates=%llu reordered=%llu "
                "aus=%llu dropped_aus=%llu malformed=%llu (rtp_parse=%llu depacketizer=%llu) "
                "keyframe_waits=%llu queue_drops=%llu overflow_dropped=%llu foreign=%llu\n",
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

    packet_queue_->close();
}

void RtcClient::decoder_loop(std::stop_token token) {
    std::unique_ptr<codec::VideoDecoderBackend> decoder;
    std::string error;
    try {
        decoder = config_.decoder_factory ? config_.decoder_factory()
                                          : std::make_unique<codec::VideoDecoder>();
        if (!decoder) {
            error = "decoder factory returned no decoder";
        }
    } catch (const std::exception& exception) {
        error = std::string("decoder factory failed: ") + exception.what();
    } catch (...) {
        error = "decoder factory failed";
    }
    if (!decoder || !decoder->open(*codec_parameters_, time_base_, &error)) {
        set_error(error);
        std::fprintf(stderr, "[decoder] open failed: %s\n", error.c_str());
        packet_queue_->close();
        frame_queue_->close();
        return;
    }

    std::uint64_t generation = 0;
    const auto sink = [this, &generation](VideoFrame&& frame) {
        if (generation != stream_generation_.load(std::memory_order_acquire)) {
            return;
        }
        frame.set_stream_generation(generation);
        frames_decoded_.fetch_add(1, std::memory_order_relaxed);
        if (frames_decoded_.load(std::memory_order_relaxed) == 1) {
            std::printf("[decoder] first frame decoded %dx%d\n", frame.width(), frame.height());
        }
        frame_queue_->push_drop_oldest(std::move(frame));
        const std::size_t depth = frame_queue_->size();
        if (depth > frame_queue_max_.load(std::memory_order_relaxed)) {
            frame_queue_max_.store(depth, std::memory_order_relaxed);
        }
    };

    EncodedPacket packet;
    auto stats_window_start = std::chrono::steady_clock::now();
    std::uint64_t window_samples = 0;
    std::uint64_t window_decode_us = 0;
    std::uint64_t window_frames = frames_decoded_.load(std::memory_order_relaxed);

    while (!token.stop_requested() && packet_queue_->pop(packet)) {
        if (packet.stream_generation != stream_generation_.load(std::memory_order_acquire)) {
            continue;
        }
        if (packet.stream_generation != generation) {
            if (!decoder->open(*codec_parameters_, time_base_, &error)) {
                if (packet.stream_generation != stream_generation_.load(std::memory_order_acquire)) {
                    continue;
                }
                set_error(error);
                std::fprintf(stderr, "[decoder] reopen failed: %s\n", error.c_str());
                packet_queue_->close();
                frame_queue_->close();
                return;
            }
            generation = packet.stream_generation;
        }
        const auto decode_start = std::chrono::steady_clock::now();
        const auto status = decoder->decode_checked(packet, sink, &error);
        const std::uint64_t decode_us = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - decode_start)
                .count());
        decode_total_us_.fetch_add(decode_us, std::memory_order_relaxed);
        decode_samples_.fetch_add(1, std::memory_order_relaxed);
        ++window_samples;
        window_decode_us += decode_us;

        if (generation != stream_generation_.load(std::memory_order_acquire)) {
            continue;
        }

        if (status == codec::VideoDecoderBackend::DecodeStatus::Dropped) {
            // A corrupt or rejected AU must not kill the pipeline: count it and
            // keep going. Under a burst this can repeat, so rate-limit the log.
            const std::uint64_t total =
                decoder_dropped_packets_.fetch_add(1, std::memory_order_relaxed) + 1;
            if (total <= 5 || total % 100 == 0) {
                std::fprintf(stderr, "[decoder] dropped AU (%llu total): %s\n",
                             static_cast<unsigned long long>(total), error.c_str());
            }
        } else if (status == codec::VideoDecoderBackend::DecodeStatus::Fatal) {
            set_error(error);
            std::fprintf(stderr, "[decoder] %s\n", error.c_str());
            break;
        }

        if (decoder->resolution_changed()) {
            std::printf("[decoder] resolution changed to %dx%d\n", decoder->last_width(),
                        decoder->last_height());
        }

        // Per-second decoder throughput (output frames, not input AUs).
        const auto stats_now = std::chrono::steady_clock::now();
        const auto stats_elapsed = stats_now - stats_window_start;
        if (stats_elapsed >= std::chrono::seconds(1)) {
            const double seconds = std::chrono::duration<double>(stats_elapsed).count();
            const std::uint64_t frames_now =
                frames_decoded_.load(std::memory_order_relaxed);
            const double fps = static_cast<double>(frames_now - window_frames) / seconds;
            const double avg_ms =
                window_samples > 0 ? window_decode_us / (1000.0 * window_samples) : 0.0;
            std::printf("[decode] fps=%.1f avg=%.2fms queue=%zu dropped_aus=%llu\n", fps,
                        avg_ms, packet_queue_->size(),
                        static_cast<unsigned long long>(
                            decoder_dropped_packets_.load(std::memory_order_relaxed)));
            stats_window_start = stats_now;
            window_samples = 0;
            window_decode_us = 0;
            window_frames = frames_now;
        }
    }

    if (!token.stop_requested()) {
        std::string flush_error;
        if (!decoder->flush(sink, &flush_error)) {
            std::fprintf(stderr, "[decoder] flush failed: %s\n", flush_error.c_str());
        }
    }

    frame_queue_->close();
}

}  // namespace rtc
