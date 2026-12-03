#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>

namespace rtc {

// Media-timeline -> wall-clock mapping shared by the producer and the renderer.
//
// The first timestamp fed to start() anchors the clock. Pauses accumulate into
// a shift so that both threads resume on the same timeline after a pause.
class PlaybackClock {
public:
    using Clock = std::chrono::steady_clock;

    static std::int64_t now_us() {
        return std::chrono::duration_cast<std::chrono::microseconds>(
                   Clock::now().time_since_epoch())
            .count();
    }

    void start(std::int64_t media_us) {
        if (started_.load(std::memory_order_acquire)) {
            return;
        }
        epoch_media_us_.store(media_us, std::memory_order_relaxed);
        epoch_wall_us_.store(now_us(), std::memory_order_relaxed);
        started_.store(true, std::memory_order_release);
    }

    bool started() const { return started_.load(std::memory_order_acquire); }

    // Moves the anchor to media_us at the current wall time. Used by the render
    // thread in RTP mode after a timestamp discontinuity (a backlog was dropped
    // and the next frame would otherwise be scheduled far in the future).
    // Must not race with a producer calling due_wall_us(); in RTP mode only the
    // render thread reads the clock.
    void reanchor(std::int64_t media_us) {
        epoch_media_us_.store(media_us, std::memory_order_relaxed);
        epoch_wall_us_.store(now_us(), std::memory_order_relaxed);
        shift_us_.store(0, std::memory_order_relaxed);
        started_.store(true, std::memory_order_release);
    }

    // Wall time of the clock anchor (0 until start() is called).
    std::int64_t start_wall_us() const { return epoch_wall_us_.load(std::memory_order_acquire); }

    // Wall-clock instant at which a media timestamp should be shown.
    std::int64_t due_wall_us(std::int64_t media_us) const {
        return epoch_wall_us_.load(std::memory_order_relaxed) +
               (media_us - epoch_media_us_.load(std::memory_order_relaxed)) +
               shift_us_.load(std::memory_order_relaxed);
    }

    void pause() {
        if (paused_.load(std::memory_order_acquire)) {
            return;
        }
        pause_start_us_.store(now_us(), std::memory_order_relaxed);
        paused_.store(true, std::memory_order_release);
    }

    void resume() {
        if (!paused_.load(std::memory_order_acquire)) {
            return;
        }
        const std::int64_t paused_for = now_us() - pause_start_us_.load(std::memory_order_relaxed);
        shift_us_.fetch_add(std::max<std::int64_t>(paused_for, 0), std::memory_order_relaxed);
        paused_.store(false, std::memory_order_release);
    }

    bool paused() const { return paused_.load(std::memory_order_acquire); }

private:
    std::atomic<bool> started_{false};
    std::atomic<std::int64_t> epoch_media_us_{0};
    std::atomic<std::int64_t> epoch_wall_us_{0};
    std::atomic<std::int64_t> shift_us_{0};
    std::atomic<bool> paused_{false};
    std::atomic<std::int64_t> pause_start_us_{0};
};

}  // namespace rtc
