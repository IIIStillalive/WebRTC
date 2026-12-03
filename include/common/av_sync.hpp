#pragma once

#include <cstdint>
#include <optional>

namespace rtc {

struct AudioPlayhead {
    std::int64_t sender_time_us;
    std::int64_t observed_at_us;  // receiver steady clock
};

enum class VideoSyncAction { Wait, Display, Drop };

struct VideoSyncDecision {
    VideoSyncAction action;
    std::int64_t skew_us;  // Positive means video is ahead of audio.
};

// Both media times use the shared sender wall-clock domain. An unavailable or
// discontinuous clock leaves scheduling to the existing video playback clock.
inline std::optional<VideoSyncDecision> schedule_video(
    std::int64_t video_sender_us, std::optional<AudioPlayhead> audio, std::int64_t now_us,
    bool newer_frame_available) {
    if (!audio) {
        return std::nullopt;
    }
    const auto age_us = now_us - audio->observed_at_us;
    if (age_us < 0 || age_us > 100'000) {
        return std::nullopt;
    }
    const auto skew_us = video_sender_us - audio->sender_time_us - age_us;
    if (skew_us < -2'000'000 || skew_us > 2'000'000) {
        return std::nullopt;
    }
    if (skew_us > 5'000) {
        return VideoSyncDecision{VideoSyncAction::Wait, skew_us};
    }
    if (skew_us < -60'000 && newer_frame_available) {
        return VideoSyncDecision{VideoSyncAction::Drop, skew_us};
    }
    return VideoSyncDecision{VideoSyncAction::Display, skew_us};
}

}  // namespace rtc
