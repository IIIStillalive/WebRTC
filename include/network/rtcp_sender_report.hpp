#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <optional>
#include <span>

namespace rtc::network {

struct RtcpSenderReport {
    std::uint32_t ssrc;
    std::uint64_t ntp_timestamp;
    std::uint32_t rtp_timestamp;
    std::uint32_t packet_count;
    std::uint32_t octet_count;
};

// Writes an SR with zero reception report blocks.
std::array<std::uint8_t, 28> encode_sender_report(const RtcpSenderReport& report);

// Finds the first SR for the given source in an RTCP datagram. Compound
// packets are walked by their declared lengths; malformed framing is rejected.
std::optional<RtcpSenderReport> parse_sender_report(std::span<const std::uint8_t> datagram,
                                                   std::uint32_t ssrc);

std::uint64_t to_ntp_timestamp(std::chrono::system_clock::time_point time);

class RtpSenderClock {
public:
    explicit RtpSenderClock(std::uint32_t clock_rate) : clock_rate_(clock_rate) {}

    // Uses the era closest to the receiver time. Rejects absent, stale or
    // implausible wall-clock reports. Reset when the media source changes.
    bool update(const RtcpSenderReport& report, std::chrono::system_clock::time_point receiver_time);
    void reset() noexcept { anchor_.reset(); }
    std::optional<std::chrono::system_clock::time_point> map(std::uint32_t rtp_timestamp) const;

private:
    struct Anchor {
        std::chrono::system_clock::time_point sender_time;
        std::uint32_t rtp_timestamp;
    };

    const std::uint32_t clock_rate_;
    std::optional<Anchor> anchor_;
};

}  // namespace rtc::network
