#include "network/rtp_packet.hpp"

namespace rtc::network {

namespace {

constexpr std::size_t kFixedHeaderSize = 12;
constexpr std::size_t kCsrcEntrySize = 4;
constexpr std::size_t kExtensionHeaderSize = 4;

std::uint16_t read_u16(const std::uint8_t* data) {
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(data[0]) << 8) |
                                      static_cast<std::uint16_t>(data[1]));
}

std::uint32_t read_u32(const std::uint8_t* data) {
    return (static_cast<std::uint32_t>(data[0]) << 24) |
           (static_cast<std::uint32_t>(data[1]) << 16) |
           (static_cast<std::uint32_t>(data[2]) << 8) | static_cast<std::uint32_t>(data[3]);
}

}  // namespace

bool parse_rtp(const std::uint8_t* data, std::size_t size, RtpHeader* header, std::string* error) {
    if (data == nullptr || header == nullptr || error == nullptr) {
        if (error != nullptr) {
            *error = "parse_rtp: null argument";
        }
        return false;
    }
    if (size < kFixedHeaderSize) {
        *error = "RTP datagram shorter than the fixed header";
        return false;
    }

    const std::uint8_t version = static_cast<std::uint8_t>(data[0] >> 6);
    if (version != 2) {
        *error = "not an RTP version 2 datagram";
        return false;
    }

    const bool has_padding = (data[0] & 0x20) != 0;
    const bool has_extension = (data[0] & 0x10) != 0;
    const std::size_t csrc_count = data[0] & 0x0F;

    std::size_t header_size = kFixedHeaderSize + csrc_count * kCsrcEntrySize;
    if (header_size > size) {
        *error = "RTP CSRC list exceeds the datagram";
        return false;
    }

    if (has_extension) {
        if (size - header_size < kExtensionHeaderSize) {
            *error = "RTP extension header is truncated";
            return false;
        }
        const std::size_t extension_words = read_u16(data + header_size + 2);
        const std::size_t extension_bytes = kExtensionHeaderSize + extension_words * 4;
        if (extension_bytes > size - header_size) {
            *error = "RTP extension exceeds the datagram";
            return false;
        }
        header_size += extension_bytes;
    }

    std::size_t payload_size = size - header_size;
    if (has_padding) {
        if (payload_size == 0) {
            *error = "RTP padding bit set on an empty payload";
            return false;
        }
        const std::uint8_t padding = data[size - 1];
        if (padding == 0 || padding > payload_size) {
            *error = "RTP padding size is invalid";
            return false;
        }
        payload_size -= padding;
    }

    header->payload_type = static_cast<std::uint8_t>(data[1] & 0x7F);
    header->marker = (data[1] & 0x80) != 0;
    header->sequence = read_u16(data + 2);
    header->timestamp = read_u32(data + 4);
    header->ssrc = read_u32(data + 8);
    header->header_size = header_size;
    header->payload_size = payload_size;
    return true;
}

}  // namespace rtc::network
