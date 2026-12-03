#pragma once

#include "network/rtp_packet.hpp"

#include <optional>
#include <span>

namespace rtc::network {

// The caller retains the datagram for Hold. Restart confirms that packet and
// the current one, in that order, as the beginning of a fresh stream.
class RtpSource {
public:
    enum class Action { Accept, Drop, Hold, Restart };
    Action observe(const RtpHeader& header, std::span<const std::uint8_t> payload,
                   std::int64_t arrival_us);

private:
    struct Observation {
        RtpHeader header;
        std::int64_t arrival_us;
    };

    std::optional<Observation> active_;
    std::optional<Observation> candidate_;
    std::optional<std::int64_t> restarted_at_us_;
};

}  // namespace rtc::network
