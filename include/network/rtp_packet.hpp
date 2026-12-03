#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace rtc::network {

// Parsed RTP header (RFC 3550). The payload stays inside the received datagram;
// header_size is the offset of the first payload byte in the same buffer.
struct RtpHeader {
    std::uint8_t payload_type = 0;
    bool marker = false;
    std::uint16_t sequence = 0;
    std::uint32_t timestamp = 0;
    std::uint32_t ssrc = 0;
    std::size_t header_size = 0;   // fixed header + CSRC list + extension header
    std::size_t payload_size = 0;  // header and padding removed
};

// Parses and validates one RTP datagram. Returns false and fills *error when the
// datagram is shorter than the header, not RTP version 2, or declares more
// CSRC/extension/padding bytes than it contains.
bool parse_rtp(const std::uint8_t* data, std::size_t size, RtpHeader* header, std::string* error);

}  // namespace rtc::network
