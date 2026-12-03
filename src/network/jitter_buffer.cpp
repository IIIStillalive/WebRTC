#include "network/jitter_buffer.hpp"

#include <algorithm>
#include <utility>

namespace rtc::network {

JitterBuffer::JitterBuffer(std::size_t capacity, std::int64_t delay_us)
    : capacity_(capacity == 0 ? 1 : capacity), delay_us_(delay_us < 0 ? 0 : delay_us) {}

std::uint64_t JitterBuffer::extend_sequence(std::uint16_t sequence) const {
    if (!have_reference_) {
        return sequence;
    }
    const std::uint16_t reference = static_cast<std::uint16_t>(newest_extended_ & 0xFFFFu);
    // int16_t difference gives wrap-safe direction: 65535 -> 0 yields +1.
    const std::int16_t difference = static_cast<std::int16_t>(
        static_cast<std::uint16_t>(sequence - reference));
    const std::int64_t candidate = static_cast<std::int64_t>(newest_extended_) + difference;
    if (candidate < 0) {
        return 0;  // older than the 64-bit window; treat as ancient duplicate
    }
    return static_cast<std::uint64_t>(candidate);
}

void JitterBuffer::enforce_capacity() {
    while (packets_.size() >= capacity_) {
        auto oldest = packets_.begin();
        BufferedPacket packet;
        packet.header = oldest->second.header;
        packet.payload = std::move(oldest->second.payload);
        packet.extended_sequence = oldest->first;
        packets_.erase(oldest);

        if (overflow_.size() >= capacity_) {
            overflow_.pop_front();
            stats_.overflow_dropped++;
        }
        // Keep the overflow queue ordered by extended sequence: pop_lowest()
        // compares its front with the map's minimum, and insertion may be out
        // of order when a late packet is pushed after an older one overflowed.
        auto position = overflow_.begin();
        while (position != overflow_.end() &&
               position->extended_sequence < packet.extended_sequence) {
            ++position;
        }
        overflow_.insert(position, std::move(packet));
    }
}

void JitterBuffer::push(const RtpHeader& header, const std::uint8_t* payload,
                        std::size_t size, std::int64_t arrival_us) {
    stats_.received++;
    if (payload == nullptr && size != 0) {
        stats_.overflow_dropped++;
        return;
    }

    std::uint64_t extended = 0;
    if (!have_reference_) {
        extended = header.sequence;
        have_reference_ = true;
        newest_extended_ = extended;
        next_expected_ = extended;
        have_next_ = true;
    } else {
        extended = extend_sequence(header.sequence);
        if (extended >= newest_extended_) {
            newest_extended_ = extended;
        } else {
            stats_.reordered++;
        }
    }

    if ((have_delivered_ && extended <= last_delivered_) ||
        packets_.find(extended) != packets_.end() ||
        std::any_of(overflow_.begin(), overflow_.end(), [extended](const auto& packet) {
            return packet.extended_sequence == extended;
        })) {
        stats_.duplicates++;
        return;
    }
    if (!playout_started_ && extended < next_expected_) {
        next_expected_ = extended;  // reordering before the first delivery
    }

    enforce_capacity();

    Entry entry;
    entry.header = header;
    if (size != 0) {
        entry.payload.assign(payload, payload + size);
    }
    entry.arrival_us = arrival_us;
    packets_.emplace(extended, std::move(entry));
}

bool JitterBuffer::pop_due(std::int64_t now_us, BufferedPacket* out) {
    return pop_lowest(false, now_us, out);
}

bool JitterBuffer::pop_now(BufferedPacket* out) {
    return pop_lowest(true, 0, out);
}

bool JitterBuffer::pop_lowest(bool ignore_delay, std::int64_t now_us, BufferedPacket* out) {
    if (out == nullptr) {
        return false;
    }

    for (;;) {
        const bool has_overflow = !overflow_.empty();
        const bool has_packets = !packets_.empty();
        if (!has_overflow && !has_packets) {
            return false;
        }

        const bool take_overflow =
            has_overflow && (!has_packets || overflow_.front().extended_sequence <=
                                                    packets_.begin()->first);

        if (take_overflow) {
            if (have_delivered_ && overflow_.front().extended_sequence <= last_delivered_) {
                stats_.duplicates++;
                overflow_.pop_front();
                continue;
            }
            // Overflow packets are already being forced out of the capacity-
            // bounded map. Deliver them immediately once they are the lowest
            // sequence: holding them for their playout deadline only refills
            // the overflow queue and turns late packets into drops.
            *out = std::move(overflow_.front());
            overflow_.pop_front();
        } else {
            auto oldest = packets_.begin();
            if (have_delivered_ && oldest->first <= last_delivered_) {
                stats_.duplicates++;
                packets_.erase(oldest);
                continue;
            }
            if (!ignore_delay && now_us < oldest->second.arrival_us + delay_us_) {
                return false;
            }
            out->header = oldest->second.header;
            out->payload = std::move(oldest->second.payload);
            out->extended_sequence = oldest->first;
            packets_.erase(oldest);
        }

        if (out->extended_sequence > next_expected_) {
            stats_.lost += out->extended_sequence - next_expected_;
        }
        next_expected_ = out->extended_sequence + 1;
        last_delivered_ = out->extended_sequence;
        have_delivered_ = true;
        playout_started_ = true;
        stats_.delivered++;
        return true;
    }
}

}  // namespace rtc::network
