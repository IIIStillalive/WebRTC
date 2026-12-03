#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <utility>

namespace rtc {

// Bounded, thread-safe, closable queue (mutex + condition_variable).
//
// Contract:
//  - push()/pop() block, but a single close() wakes both sides.
//  - try_push()/try_push_for() never block indefinitely (network thread safety).
//  - push_drop_oldest() prefers recency over completeness (render frames).
//  - Elements are only moved; no copies are made inside the queue.
template <typename T>
class BoundedQueue {
public:
    explicit BoundedQueue(std::size_t capacity) : capacity_(capacity == 0 ? 1 : capacity) {}

    BoundedQueue(const BoundedQueue&) = delete;
    BoundedQueue& operator=(const BoundedQueue&) = delete;

    // Blocks until there is room. Returns false when the queue is closed.
    bool push(T&& item) {
        std::unique_lock<std::mutex> lock(mutex_);
        not_full_.wait(lock, [this] { return closed_ || items_.size() < capacity_; });
        if (closed_) {
            return false;
        }
        items_.push_back(std::move(item));
        not_empty_.notify_one();
        return true;
    }

    // Bounded wait (used by producers that must stay responsive to close()).
    template <typename Rep, typename Period>
    bool try_push_for(T&& item, const std::chrono::duration<Rep, Period>& timeout) {
        std::unique_lock<std::mutex> lock(mutex_);
        if (!not_full_.wait_for(lock, timeout,
                                [this] { return closed_ || items_.size() < capacity_; })) {
            return false;  // timed out (queue full)
        }
        if (closed_) {
            return false;
        }
        items_.push_back(std::move(item));
        not_empty_.notify_one();
        return true;
    }

    bool try_push(T&& item) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_ || items_.size() >= capacity_) {
            return false;
        }
        items_.push_back(std::move(item));
        not_empty_.notify_one();
        return true;
    }

    // Always succeeds unless closed: when full, the oldest element is discarded.
    bool push_drop_oldest(T&& item) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) {
            return false;
        }
        if (items_.size() >= capacity_) {
            items_.pop_front();
            dropped_.fetch_add(1, std::memory_order_relaxed);
        }
        items_.push_back(std::move(item));
        not_empty_.notify_one();
        return true;
    }

    // Blocks until an element is available. Returns false when closed and empty.
    bool pop(T& out) {
        std::unique_lock<std::mutex> lock(mutex_);
        not_empty_.wait(lock, [this] { return closed_ || !items_.empty(); });
        if (items_.empty()) {
            return false;
        }
        out = std::move(items_.front());
        items_.pop_front();
        not_full_.notify_one();
        return true;
    }

    // Non-blocking; used by the render thread which must never wait.
    bool try_pop(T& out) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (items_.empty()) {
            return false;
        }
        out = std::move(items_.front());
        items_.pop_front();
        not_full_.notify_one();
        return true;
    }

    // Non-blocking; returns the newest element and discards everything older.
    // Used when display is behind: showing the oldest queued frame would only
    // add latency, so the renderer jumps to the most recent one. `skipped`
    // receives the number of discarded elements (also added to dropped_count).
    bool try_pop_latest(T& out, std::size_t* skipped = nullptr) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (skipped != nullptr) {
            *skipped = 0;
        }
        if (items_.empty()) {
            return false;
        }
        const std::size_t stale = items_.size() - 1;
        if (skipped != nullptr) {
            *skipped = stale;
        }
        dropped_.fetch_add(stale, std::memory_order_relaxed);
        out = std::move(items_.back());
        items_.clear();
        not_full_.notify_all();
        return true;
    }

    void discard_pending() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            dropped_.fetch_add(items_.size(), std::memory_order_relaxed);
            items_.clear();
        }
        not_full_.notify_all();
    }

    void close() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            closed_ = true;
        }
        not_empty_.notify_all();
        not_full_.notify_all();
    }

    bool closed() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return closed_;
    }

    std::size_t size() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return items_.size();
    }

    std::size_t capacity() const { return capacity_; }

    std::uint64_t dropped_count() const { return dropped_.load(std::memory_order_relaxed); }

private:
    mutable std::mutex mutex_;
    std::condition_variable not_empty_;
    std::condition_variable not_full_;
    std::deque<T> items_;
    const std::size_t capacity_;
    bool closed_ = false;
    std::atomic<std::uint64_t> dropped_{0};
};

}  // namespace rtc
