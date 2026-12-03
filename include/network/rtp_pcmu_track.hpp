#pragma once

#include "network/jitter_buffer.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace rtc::network {

inline constexpr std::uint8_t kPcmuPayloadType = 0;
inline constexpr int kPcmuSampleRate = 8000;
inline constexpr std::size_t kMaxPcmuSamples = kPcmuSampleRate / 10;  // 100 ms

struct PcmuBlock {
    std::uint32_t rtp_timestamp;
    std::vector<std::int16_t> samples;
};

struct PcmuStats {
    std::uint64_t invalid_payloads = 0;
    std::uint64_t decoded_blocks = 0;
    std::uint64_t decoded_samples = 0;
    std::uint64_t timestamp_gap_samples = 0;
    std::uint64_t timestamp_discontinuities = 0;
};

// A configured RTP/AVP PCMU/8000 mono track. Its sequence and timestamp
// spaces are independent of the video stream sharing the UDP socket.
class RtpPcmuTrack {
public:
    enum class Route { Video, Audio, Ignore };
    RtpPcmuTrack(std::uint32_t ssrc, std::size_t jitter_capacity, std::int64_t jitter_delay_us)
        : ssrc_(ssrc), jitter_(jitter_capacity, jitter_delay_us) {}

    Route route(const RtpHeader& header) const noexcept;
    // Called only for packets classified as Audio.
    void push(const RtpHeader& header, std::span<const std::uint8_t> payload,
              std::int64_t arrival_us);
    std::optional<PcmuBlock> pop_due(std::int64_t now_us);
    void reset_stream();
    const PcmuStats& stats() const noexcept { return stats_; }
    const JitterStats& jitter_stats() const noexcept { return jitter_.stats(); }

private:
    const std::uint32_t ssrc_;
    JitterBuffer jitter_;
    std::optional<std::uint32_t> next_timestamp_;
    PcmuStats stats_;
};

}  // namespace rtc::network
