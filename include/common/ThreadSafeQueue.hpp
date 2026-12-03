#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <new>
#include <optional> 
#include <thread>
#include <type_traits>
#include <utility>

#if defined(_MSC_VER)
#include <intrin.h> // for _mm_pause
#elif defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#endif

namespace queue {

template<typename T, std::size_t Capacity>
class LFQueue {
    static_assert(Capacity >= 2, "Capacity must be at least 2");
    static_assert((Capacity & (Capacity - 1)) == 0, "Capacity must be a power of 2");
    static_assert(Capacity <= static_cast<std::size_t>(std::numeric_limits<std::intptr_t>::max() / 2),
                  "Capacity is too large");
    static_assert(std::is_nothrow_move_constructible_v<T>, "T must be nothrow move constructible");
    static_assert(std::is_nothrow_destructible_v<T>, "T must be nothrow destructible");

public:
    using size_type = std::size_t;

private:
    struct Cell {
        std::atomic<size_type> sequence{0};
        alignas(alignof(T)) std::byte storage[sizeof(T)];

        T* get() noexcept {
            return std::launder(reinterpret_cast<T*>(storage));
        }

        template<typename... Args>
        void construct(Args&&... args) noexcept {
            ::new (static_cast<void*>(storage)) T(std::forward<Args>(args)...);
        }

        void destroy() noexcept {
            std::destroy_at(get());
        }
    };

    static constexpr size_type BUFFER_MASK = Capacity - 1;
    static constexpr size_type CLOSED_BIT = size_type{1} << (std::numeric_limits<size_type>::digits - 1);
    static constexpr size_type ACTIVE_MASK = CLOSED_BIT - 1;

    // 改用堆内存，避免大容量时直接栈溢出
    std::unique_ptr<Cell[]> buffer_;

    alignas(64) std::atomic<size_type> enqueue_pos_{0};
    alignas(64) std::atomic<size_type> dequeue_pos_{0};
    alignas(64) std::atomic<size_type> producer_state_{0};

    bool enter_producer() noexcept {
        size_type state = producer_state_.load(std::memory_order_acquire);
        for (;;) {
            if (state & CLOSED_BIT) {
                return false;
            }
            if ((state & ACTIVE_MASK) == ACTIVE_MASK) {
                return false;
            }
            if (producer_state_.compare_exchange_weak(
                    state, state + 1,
                    std::memory_order_acquire,
                    std::memory_order_relaxed)) {
                return true;
            }
        }
    }

    void leave_producer() noexcept {
        producer_state_.fetch_sub(1, std::memory_order_release);
    }

public:
    LFQueue() : buffer_(std::make_unique<Cell[]>(Capacity)) {
        for (size_type i = 0; i < Capacity; ++i) {
            buffer_[i].sequence.store(i, std::memory_order_relaxed);
        }
    }

    LFQueue(const LFQueue&) = delete;
    LFQueue& operator=(const LFQueue&) = delete;
    LFQueue(LFQueue&&) = delete;
    LFQueue& operator=(LFQueue&&) = delete;

    ~LFQueue() {
        stop();
        while (dequeue().has_value()) {
            // 抽空析构所有残留元素
        }
    }

    template<typename U>
    bool enqueue(U&& object) noexcept {
        return emplace(std::forward<U>(object));
    }

    template<typename... Args>
    bool emplace(Args&&... args) noexcept {
        if (!enter_producer()) {
            return false;
        }

        struct ProducerGuard {
            LFQueue* q;
            ~ProducerGuard() { q->leave_producer(); }
        } guard{this};

        size_type pos = enqueue_pos_.load(std::memory_order_relaxed);
        Cell* cell;

        for (;;) {
            cell = &buffer_[pos & BUFFER_MASK];
            size_type seq = cell->sequence.load(std::memory_order_acquire);
            auto diff = static_cast<std::intptr_t>(seq) - static_cast<std::intptr_t>(pos);

            if (diff == 0) {
                if (enqueue_pos_.compare_exchange_weak(
                        pos, pos + 1,
                        std::memory_order_relaxed,
                        std::memory_order_relaxed)) {
                    break;
                }
            } else if (diff < 0) {
                return false; // 队列满
            } else {
                pos = enqueue_pos_.load(std::memory_order_relaxed);
            }
        }

        cell->construct(std::forward<Args>(args)...);
        cell->sequence.store(pos + 1, std::memory_order_release);
        return true;
    }

    std::optional<T> dequeue() noexcept {
        size_type pos = dequeue_pos_.load(std::memory_order_relaxed);
        Cell* cell;

        for (;;) {
            cell = &buffer_[pos & BUFFER_MASK];
            size_type seq = cell->sequence.load(std::memory_order_acquire);
            auto diff = static_cast<std::intptr_t>(seq) - static_cast<std::intptr_t>(pos + 1);

            if (diff == 0) {
                if (dequeue_pos_.compare_exchange_weak(
                        pos, pos + 1,
                        std::memory_order_relaxed,
                        std::memory_order_relaxed)) {
                    break;
                }
            } else if (diff < 0) {
                return std::nullopt; // 队列空
            } else {
                pos = dequeue_pos_.load(std::memory_order_relaxed);
            }
        }

        std::optional<T> result(std::in_place, std::move(*cell->get()));
        cell->destroy();
        cell->sequence.store(pos + Capacity, std::memory_order_release);
        return result;
    }

    void stop() noexcept {
        producer_state_.fetch_or(CLOSED_BIT, std::memory_order_acq_rel);
        while (producer_state_.load(std::memory_order_acquire) & ACTIVE_MASK) {
            std::this_thread::yield();
        }
    }

    bool is_stopped() const noexcept {
        return (producer_state_.load(std::memory_order_acquire) & CLOSED_BIT) != 0;
    }
};

} // namespace Lfq