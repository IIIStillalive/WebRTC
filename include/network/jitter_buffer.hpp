#pragma once

#include "network/rtp_packet.hpp"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <vector>

namespace rtc::network {

// One packet ready for depacketization, with its wrap-extended sequence number.
struct BufferedPacket {
    RtpHeader header;
    std::vector<std::uint8_t> payload;
    // Can be negative when an earlier packet crosses back over the first wrap.
    std::int64_t extended_sequence = 0;
};

struct JitterStats {
    std::uint64_t received = 0;
    std::uint64_t delivered = 0;
    std::uint64_t duplicates = 0;   // already delivered, or already buffered
    std::uint64_t reordered = 0;    // arrived with a lower sequence than the newest seen
    std::uint64_t lost = 0;         // sequence numbers skipped at playout (gaps)
    std::uint64_t overflow_dropped = 0;  // capacity exceeded even after forced delivery
};

// Bounded reordering buffer with a fixed playout delay.
//
// Packets are ordered by signed 64-bit sequence number, including packets
// from before the initial wrap that arrive before playout. A packet becomes deliverable
// delay_us after its arrival; if the next expected sequence is missing by then,
// the gap is counted as lost and playout continues with the oldest available
// packet. The buffer never grows past capacity: the oldest packet is moved to a
// small delivery queue instead of being dropped, keeping backpressure bounded.
class JitterBuffer {
public:
    JitterBuffer(std::size_t capacity, std::int64_t delay_us);

    // Copies the payload and inserts it in sequence order. Duplicates and late
    // packets (older than the last delivered one) are counted and discarded.
    // arrival_us is on the same steady clock as the value passed to pop_due().
    void push(const RtpHeader& header, const std::uint8_t* payload, std::size_t size,
              std::int64_t arrival_us);

    // Pops one packet whose playout deadline has passed. Returns false when no
    // packet is due yet (or the buffer is empty).
    bool pop_due(std::int64_t now_us, BufferedPacket* out);

    // Pops everything regardless of the playout deadline (shutdown drain).
    bool pop_now(BufferedPacket* out);

    // Discard buffered packets and sequence state while keeping session counters.
    void reset_stream();

    bool empty() const noexcept { return packets_.empty() && overflow_.empty(); }
    std::size_t size() const noexcept { return packets_.size() + overflow_.size(); }
    const JitterStats& stats() const noexcept { return stats_; }

private:
    struct Entry {
        RtpHeader header;
        std::vector<std::uint8_t> payload;
        std::int64_t arrival_us = 0;
    };

    std::int64_t extend_sequence(std::uint16_t sequence) const;
    bool pop_lowest(bool ignore_delay, std::int64_t now_us, BufferedPacket* out);
    void enforce_capacity();

    const std::size_t capacity_;
    const std::int64_t delay_us_;

    std::map<std::int64_t, Entry> packets_;
    std::deque<BufferedPacket> overflow_;

    bool have_reference_ = false;
    std::int64_t newest_extended_ = 0;
    bool have_next_ = false;
    std::int64_t next_expected_ = 0;
    bool have_delivered_ = false;
    std::int64_t last_delivered_ = 0;
    bool playout_started_ = false;

    JitterStats stats_;
};

}  // namespace rtc::network
