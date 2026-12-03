// H.264 RTP test sender for Phase 3 (no external ffmpeg.exe is available in this
// environment). It demuxes an AVCC-based MP4 (e.g. assets/test.mp4), rebuilds
// Annex B NAL units, packetizes them as RFC 6184 Single NAL / STAP-A / FU-A and
// sends them over UDP with 90 kHz RTP timestamps.
//
// Usage:
//   rtp_sender [media] [host] [port] [flags]
//
// Flags:
//   --mtu=N              maximum datagram size (default 1200)
//   --seq-start=N        first RTP sequence number (e.g. 65530 to test wrap)
//   --ssrc=N             unsigned decimal RTP stream identifier
//   --unpaced            send as fast as possible (default: media-time pacing)
//   --drop-every=N       do not send every Nth generated packet (loss test)
//   --dup-every=N        send every Nth packet twice (duplicate test)
//   --reorder-every=N    swap every Nth generated packet with the following one
//   --pause-at-frame=N   stop sending for --pause-ms after frame N (resume test)
//   --pause-ms=N         sender pause length in milliseconds
//   --rtcp-listen=PORT   send synthetic video and listen for keyframe feedback
//   --rtcp-sr-port=PORT  send periodic SR+SDES to this port on the RTP destination host
//   --sync-start-ms=N    shared Unix start time for the synthetic A/V marker test
//   --drop-at-frame=N    omit one synthetic access unit (1-based)
//
// The equivalent FFmpeg command on a machine that has ffmpeg.exe:
//   ffmpeg -re -i test.mp4 -an -c:v copy -f rtp rtp://127.0.0.1:5004

#include "common/av_raii.hpp"
#include "network/rtcp_feedback.hpp"
#include "network/rtcp_sender_report.hpp"
#include "network/udp_receiver.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace {

struct Options {
    std::string media = "test.mp4";
    std::string host = "127.0.0.1";
    int port = 5004;
    int mtu = 1200;
    std::uint16_t sequence_start = 0;
    std::uint32_t ssrc = 0x5A17BEEFu;
    bool paced = true;
    int drop_every = 0;
    int duplicate_every = 0;
    int reorder_every = 0;
    int pause_at_frame = 0;
    int pause_ms = 0;
    int rtcp_port = 0;
    int rtcp_sr_port = 0;
    std::int64_t sync_start_ms = 0;
    int drop_at_frame = 0;
};

struct NalUnit {
    std::vector<std::uint8_t> bytes;

    std::uint8_t type() const {
        return bytes.empty() ? 0 : static_cast<std::uint8_t>(bytes[0] & 0x1F);
    }
};

std::uint16_t read_u16_be(const std::uint8_t* data) {
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(data[0]) << 8) |
                                      static_cast<std::uint16_t>(data[1]));
}

void write_u16_be(std::uint8_t* data, std::uint16_t value) {
    data[0] = static_cast<std::uint8_t>(value >> 8);
    data[1] = static_cast<std::uint8_t>(value & 0xFF);
}

void write_u32_be(std::uint8_t* data, std::uint32_t value) {
    data[0] = static_cast<std::uint8_t>(value >> 24);
    data[1] = static_cast<std::uint8_t>((value >> 16) & 0xFF);
    data[2] = static_cast<std::uint8_t>((value >> 8) & 0xFF);
    data[3] = static_cast<std::uint8_t>(value & 0xFF);
}

bool parse_options(int argc, char** argv, Options* options, std::string* error) {
    int positional = 0;
    for (int i = 1; i < argc; ++i) {
        const std::string argument = argv[i];
        if (argument.rfind("--", 0) == 0) {
            if (argument == "--unpaced") {
                options->paced = false;
            } else if (argument.rfind("--mtu=", 0) == 0) {
                options->mtu = std::atoi(argument.c_str() + std::strlen("--mtu="));
            } else if (argument.rfind("--seq-start=", 0) == 0) {
                options->sequence_start = static_cast<std::uint16_t>(
                    std::strtoul(argument.c_str() + std::strlen("--seq-start="), nullptr, 10));
            } else if (argument.rfind("--ssrc=", 0) == 0) {
                const auto value = std::string_view(argument).substr(7);
                const auto end = value.data() + value.size();
                const auto parsed = std::from_chars(value.data(), end, options->ssrc);
                if (parsed.ec != std::errc{} || parsed.ptr != end) {
                    *error = "invalid SSRC";
                    return false;
                }
            } else if (argument.rfind("--drop-every=", 0) == 0) {
                options->drop_every = std::atoi(argument.c_str() + std::strlen("--drop-every="));
            } else if (argument.rfind("--dup-every=", 0) == 0) {
                options->duplicate_every = std::atoi(argument.c_str() + std::strlen("--dup-every="));
            } else if (argument.rfind("--reorder-every=", 0) == 0) {
                options->reorder_every = std::atoi(argument.c_str() + std::strlen("--reorder-every="));
            } else if (argument.rfind("--rtcp-sr-port=", 0) == 0) {
                const auto value = std::string_view(argument).substr(std::strlen("--rtcp-sr-port="));
                const auto end = value.data() + value.size();
                const auto parsed = std::from_chars(value.data(), end, options->rtcp_sr_port);
                if (parsed.ec != std::errc{} || parsed.ptr != end ||
                    options->rtcp_sr_port < 1 || options->rtcp_sr_port > 65535) {
                    *error = "invalid RTCP SR destination port";
                    return false;
                }
            } else if (argument.rfind("--sync-start-ms=", 0) == 0) {
                const auto value = std::string_view(argument).substr(std::strlen("--sync-start-ms="));
                const auto end = value.data() + value.size();
                const auto parsed = std::from_chars(value.data(), end, options->sync_start_ms);
                const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::system_clock::now().time_since_epoch()).count();
                if (parsed.ec != std::errc{} || parsed.ptr != end ||
                    options->sync_start_ms < now || options->sync_start_ms - now > 60'000) {
                    *error = "sync start must be a Unix millisecond time in the next minute";
                    return false;
                }
            } else if (argument.rfind("--rtcp-listen=", 0) == 0 ||
                       argument.rfind("--drop-at-frame=", 0) == 0) {
                const bool listen = argument.rfind("--rtcp-listen=", 0) == 0;
                const auto value = std::string_view(argument).substr(listen ? 14 : 16);
                const auto end = value.data() + value.size();
                int& field = listen ? options->rtcp_port : options->drop_at_frame;
                const auto parsed = std::from_chars(value.data(), end, field);
                if (parsed.ec != std::errc{} || parsed.ptr != end || field < 1 ||
                    field > (listen ? 65535 : 149)) {
                    *error = "invalid feedback demo port or frame number";
                    return false;
                }
            } else if (argument.rfind("--pause-at-frame=", 0) == 0) {
                options->pause_at_frame = std::atoi(argument.c_str() + std::strlen("--pause-at-frame="));
            } else if (argument.rfind("--pause-ms=", 0) == 0) {
                options->pause_ms = std::atoi(argument.c_str() + std::strlen("--pause-ms="));
            } else {
                *error = "unknown flag: " + argument;
                return false;
            }
            continue;
        }
        switch (positional) {
            case 0: options->media = argument; break;
            case 1: options->host = argument; break;
            case 2: options->port = std::atoi(argument.c_str()); break;
            default: break;
        }
        ++positional;
    }
    if (options->port <= 0 || options->port > 65535) {
        *error = "invalid port";
        return false;
    }
    if (options->mtu < 64 || options->mtu > 65507) {
        *error = "invalid MTU";
        return false;
    }
    if (options->pause_at_frame < 0 || options->pause_ms < 0) {
        *error = "pause values must be non-negative";
        return false;
    }
    if (options->drop_at_frame != 0 && options->rtcp_port == 0) {
        *error = "--drop-at-frame requires --rtcp-listen";
        return false;
    }
    if (options->rtcp_sr_port != 0 &&
        (!options->paced || options->rtcp_sr_port == options->port)) {
        *error = "RTCP SR requires paced input and a port distinct from RTP";
        return false;
    }
    if (options->sync_start_ms != 0 && (options->rtcp_port == 0 || options->rtcp_sr_port == 0)) {
        *error = "--sync-start-ms requires synthetic video and an RTCP SR destination";
        return false;
    }
    return true;
}

// --- UDP socket -------------------------------------------------------------

class UdpSocket {
public:
    UdpSocket() = default;
    ~UdpSocket() { close(); }
    UdpSocket(const UdpSocket&) = delete;
    UdpSocket& operator=(const UdpSocket&) = delete;

    bool open(const std::string& host, int port, std::string* error) {
        close();
#ifdef _WIN32
        WSADATA data{};
        if (WSAStartup(MAKEWORD(2, 2), &data) != 0) {
            *error = "WSAStartup failed";
            return false;
        }
        wsa_started_ = true;
        const SOCKET handle = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (handle == INVALID_SOCKET) {
            *error = "socket() failed (WSA error " + std::to_string(WSAGetLastError()) + ")";
            return false;
        }
        handle_ = static_cast<std::intptr_t>(handle);
#else
        const int handle = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (handle < 0) {
            *error = "socket() failed (errno " + std::to_string(errno) + ")";
            return false;
        }
        handle_ = handle;
#endif
        destination_ = sockaddr_in{};
        destination_.sin_family = AF_INET;
        destination_.sin_port = htons(static_cast<unsigned short>(port));
        if (inet_pton(AF_INET, host.c_str(), &destination_.sin_addr) != 1) {
            *error = "invalid IPv4 address: " + host;
            return false;
        }
        return true;
    }

    bool send(const std::vector<std::uint8_t>& payload, std::string* error) {
#ifdef _WIN32
        const int result = sendto(static_cast<SOCKET>(handle_),
                                  reinterpret_cast<const char*>(payload.data()),
                                  static_cast<int>(payload.size()), 0,
                                  reinterpret_cast<const sockaddr*>(&destination_),
                                  sizeof(destination_));
        if (result == SOCKET_ERROR) {
            *error = "sendto failed (WSA error " + std::to_string(WSAGetLastError()) + ")";
            return false;
        }
#else
        const ssize_t result = sendto(static_cast<int>(handle_), payload.data(), payload.size(), 0,
                                      reinterpret_cast<const sockaddr*>(&destination_),
                                      sizeof(destination_));
        if (result < 0) {
            *error = "sendto failed (errno " + std::to_string(errno) + ")";
            return false;
        }
#endif
        return true;
    }

    void close() {
        if (handle_ == -1) {
            return;
        }
#ifdef _WIN32
        closesocket(static_cast<SOCKET>(handle_));
#else
        ::close(static_cast<int>(handle_));
#endif
        handle_ = -1;
    }

private:
    std::intptr_t handle_ = -1;
#ifdef _WIN32
    bool wsa_started_ = false;
#endif
    sockaddr_in destination_{};
};

// --- H.264 helpers ----------------------------------------------------------

int avcc_length_size(const AVCodecParameters* parameters) {
    if (parameters->extradata != nullptr && parameters->extradata_size >= 7 &&
        parameters->extradata[0] == 1) {
        return 1 + (parameters->extradata[4] & 0x03);
    }
    return 4;
}

// Extracts SPS/PPS from the AVCC configuration record.
bool collect_parameter_sets(const AVCodecParameters* parameters, std::vector<NalUnit>* sets,
                            std::string* error) {
    if (parameters->extradata == nullptr || parameters->extradata_size < 7 ||
        parameters->extradata[0] != 1) {
        *error = "stream has no AVCC extradata (SPS/PPS cannot be extracted)";
        return false;
    }
    const std::uint8_t* data = parameters->extradata;
    std::size_t size = static_cast<std::size_t>(parameters->extradata_size);
    std::size_t offset = 5;

    const int num_sps = data[offset++] & 0x1F;
    for (int i = 0; i < num_sps; ++i) {
        if (offset + 2 > size) {
            *error = "truncated SPS entry";
            return false;
        }
        const std::uint16_t length = read_u16_be(data + offset);
        offset += 2;
        if (length == 0 || offset + length > size) {
            *error = "invalid SPS length";
            return false;
        }
        sets->push_back(NalUnit{{data + offset, data + offset + length}});
        offset += length;
    }

    if (offset >= size) {
        *error = "truncated PPS count";
        return false;
    }
    const int num_pps = data[offset++];
    for (int i = 0; i < num_pps; ++i) {
        if (offset + 2 > size) {
            *error = "truncated PPS entry";
            return false;
        }
        const std::uint16_t length = read_u16_be(data + offset);
        offset += 2;
        if (length == 0 || offset + length > size) {
            *error = "invalid PPS length";
            return false;
        }
        sets->push_back(NalUnit{{data + offset, data + offset + length}});
        offset += length;
    }
    return true;
}

// Splits one AVCC sample (length-prefixed NAL units) into NAL units.
bool split_avcc_sample(const std::uint8_t* data, std::size_t size, int length_size,
                       std::vector<NalUnit>* nals, std::string* error) {
    std::size_t offset = 0;
    while (offset < size) {
        if (offset + static_cast<std::size_t>(length_size) > size) {
            *error = "truncated NAL length";
            return false;
        }
        std::size_t nal_size = 0;
        for (int i = 0; i < length_size; ++i) {
            nal_size = (nal_size << 8) | data[offset + i];
        }
        offset += static_cast<std::size_t>(length_size);
        if (nal_size == 0 || nal_size > size - offset) {
            *error = "invalid NAL size";
            return false;
        }
        nals->push_back(NalUnit{{data + offset, data + offset + nal_size}});
        offset += nal_size;
    }
    return true;
}

// Builds RTP payloads for one access unit. Leading non-VCL NAL units (SPS/PPS)
// are aggregated with STAP-A when they fit, large NALs are fragmented with FU-A.
void packetize_access_unit(const std::vector<NalUnit>& nals, int mtu,
                           std::vector<std::vector<std::uint8_t>>* payloads) {
    payloads->clear();
    const std::size_t single_nal_limit = static_cast<std::size_t>(mtu) - 12;

    std::size_t prefix = 0;
    std::size_t prefix_bytes = 1;
    while (prefix < nals.size() && nals[prefix].type() >= 6 && nals[prefix].type() <= 9) {
        prefix_bytes += 2 + nals[prefix].bytes.size();
        ++prefix;
    }

    if (prefix >= 2 && prefix_bytes <= single_nal_limit) {
        std::vector<std::uint8_t> stap;
        stap.reserve(prefix_bytes);
        stap.push_back(0x78);  // F=0, NRI=3, type 24 (STAP-A)
        for (std::size_t i = 0; i < prefix; ++i) {
            const std::uint16_t length = static_cast<std::uint16_t>(nals[i].bytes.size());
            stap.push_back(static_cast<std::uint8_t>(length >> 8));
            stap.push_back(static_cast<std::uint8_t>(length & 0xFF));
            stap.insert(stap.end(), nals[i].bytes.begin(), nals[i].bytes.end());
        }
        payloads->push_back(std::move(stap));
    } else {
        prefix = 0;  // send the parameter sets individually
    }

    for (std::size_t i = prefix; i < nals.size(); ++i) {
        const std::vector<std::uint8_t>& nal = nals[i].bytes;
        if (nal.empty()) {
            continue;
        }
        if (12 + nal.size() <= static_cast<std::size_t>(mtu)) {
            payloads->push_back(nal);
            continue;
        }
        const std::uint8_t indicator = static_cast<std::uint8_t>((nal[0] & 0xE0) | 28);
        const std::uint8_t fragment_type = nal[0] & 0x1F;
        const std::size_t max_fragment = static_cast<std::size_t>(mtu) - 14;
        std::size_t offset = 1;
        while (offset < nal.size()) {
            const std::size_t chunk = std::min(max_fragment, nal.size() - offset);
            const bool start = offset == 1;
            const bool end = offset + chunk == nal.size();
            std::vector<std::uint8_t> fragment;
            fragment.reserve(2 + chunk);
            fragment.push_back(indicator);
            fragment.push_back(static_cast<std::uint8_t>(fragment_type |
                                                         (start ? 0x80 : 0x00) |
                                                         (end ? 0x40 : 0x00)));
            fragment.insert(fragment.end(), nal.begin() + static_cast<std::ptrdiff_t>(offset),
                            nal.begin() + static_cast<std::ptrdiff_t>(offset + chunk));
            payloads->push_back(std::move(fragment));
            offset += chunk;
        }
    }
}

// --- Sending loop -----------------------------------------------------------

class Sender {
public:
    Sender(const Options& options, std::uint32_t ssrc)
        : options_(options), sequence_(options.sequence_start), ssrc_(ssrc) {}

    bool open_socket(std::string* error) {
        return socket_.open(options_.host, options_.port, error) &&
               (options_.rtcp_sr_port == 0 ||
                sr_socket_.open(options_.host, options_.rtcp_sr_port, error));
    }

    // Paces on 90 kHz RTP timestamps relative to the first delivered frame.
    void pace(std::uint32_t timestamp90) {
        if (!options_.paced) {
            return;
        }
        if (!pacing_started_) {
            pacing_started_ = true;
            first_timestamp90_ = timestamp90;
            start_wall_us_ = now_us();
            if (options_.sync_start_ms != 0) {
                const auto unix_us = std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::system_clock::now().time_since_epoch()).count();
                start_wall_us_ += options_.sync_start_ms * 1000 - unix_us;
            }
        }
        const std::int64_t media_us =
            static_cast<std::int64_t>(static_cast<std::uint32_t>(timestamp90 - first_timestamp90_)) *
            1000 / 90;
        const std::int64_t due = start_wall_us_ + media_us;
        while (true) {
            const std::int64_t now = now_us();
            if (now >= due) {
                return;
            }
            const auto sleep_us = std::min<std::int64_t>(due - now, 5000);
            std::this_thread::sleep_for(std::chrono::microseconds(std::max<std::int64_t>(sleep_us, 1)));
        }
    }

    // Keeps pacing continuous across a deliberate sender pause: the following
    // frames are scheduled as if the pause had not happened, so the receiver
    // sees one timestamp gap instead of a catch-up burst.
    void extend_pacing(std::int64_t pause_us) {
        if (pacing_started_) {
            start_wall_us_ += pause_us;
        }
    }

    bool send_report_if_due(std::string* error) {
        if (options_.rtcp_sr_port == 0 || !pacing_started_ || sent_ == 0) {
            return true;
        }
        const auto wall = std::chrono::system_clock::now();
        const auto now = now_us();
        if (last_sr_us_ != 0 && now - last_sr_us_ < 1'000'000) {
            return true;
        }
        using namespace rtc::network;
        const auto timestamp = first_timestamp90_ +
                               static_cast<std::uint32_t>((now - start_wall_us_) * 90 / 1000);
        const auto report = encode_sender_report({ssrc_, to_ntp_timestamp(wall), timestamp,
                                                  static_cast<std::uint32_t>(sent_),
                                                  static_cast<std::uint32_t>(bytes_ - 12 * sent_)});
        // One SDES chunk with one CNAME, followed by END and alignment zeros.
        const std::string cname = options_.sync_start_ms != 0
            ? "av-sync-demo" : "rtp-sender-" + std::to_string(ssrc_);
        const auto sdes_size = (11 + cname.size() + 3) / 4 * 4;
        std::vector<std::uint8_t> compound(report.begin(), report.end());
        compound.resize(report.size() + sdes_size);
        auto* sdes = compound.data() + report.size();
        sdes[0] = 0x81;
        sdes[1] = 202;
        sdes[3] = static_cast<std::uint8_t>(sdes_size / 4 - 1);
        write_u32_be(sdes + 4, ssrc_);
        sdes[8] = 1;
        sdes[9] = static_cast<std::uint8_t>(cname.size());
        std::copy(cname.begin(), cname.end(), sdes + 10);
        if (!sr_socket_.send(compound, error)) {
            return false;
        }
        last_sr_us_ = now;
        std::printf("[rtcp] sent SR ssrc=%08x rtp_ts=%u packets=%llu\n",
                    static_cast<unsigned>(ssrc_), static_cast<unsigned>(timestamp),
                    static_cast<unsigned long long>(sent_));
        return true;
    }

    // Emits one RTP payload; marker flag is set by the caller for AU boundaries.
    bool emit(std::vector<std::uint8_t> payload, bool marker, std::uint32_t timestamp90,
              std::string* error, bool drop = false) {
        if (payload.empty()) {
            return true;
        }
        std::vector<std::uint8_t> packet(12 + payload.size());
        packet[0] = 0x80;  // version 2, no padding/extension/CSRC
        packet[1] = static_cast<std::uint8_t>((marker ? 0x80 : 0x00) | kPayloadType);
        write_u16_be(packet.data() + 2, sequence_++);
        write_u32_be(packet.data() + 4, timestamp90);
        write_u32_be(packet.data() + 8, ssrc_);
        std::memcpy(packet.data() + 12, payload.data(), payload.size());

        ++generated_;
        if (drop || (options_.drop_every > 0 &&
                     generated_ % static_cast<std::uint64_t>(options_.drop_every) == 0)) {
            ++dropped_;
            return true;
        }
        const bool reorder_slot =
            options_.reorder_every > 0 &&
            generated_ % static_cast<std::uint64_t>(options_.reorder_every) == 0;
        if (pending_.has_value()) {
            // Complete the swap: the newer packet goes first, the delayed older
            // packet follows with a lower sequence number.
            if (!send_bytes(packet, error)) {
                return false;
            }
            if (!send_bytes(*pending_, error)) {
                return false;
            }
            pending_.reset();
            ++reordered_;
        } else if (reorder_slot) {
            // Hold this packet for the swap. If duplicate injection is due for
            // it, send the copy now: it arrives out of order (before the
            // delayed original), which is exactly what the receiver must absorb.
            if (options_.duplicate_every > 0 &&
                generated_ % static_cast<std::uint64_t>(options_.duplicate_every) == 0) {
                if (!send_bytes(packet, error)) {
                    return false;
                }
                ++duplicated_;
            }
            pending_ = std::move(packet);
            return true;  // wait for the next packet to complete the swap
        } else if (!send_bytes(packet, error)) {
            return false;
        }

        if (options_.duplicate_every > 0 &&
            generated_ % static_cast<std::uint64_t>(options_.duplicate_every) == 0) {
            if (!send_bytes(packet, error)) {
                return false;
            }
            ++duplicated_;
        }
        return true;
    }

    bool flush(std::string* error) {
        if (pending_.has_value()) {
            const bool ok = send_bytes(*pending_, error);
            pending_.reset();
            return ok;
        }
        return true;
    }

    void print_stats() const {
        std::printf("[sender] generated=%llu sent=%llu dropped=%llu duplicated=%llu reordered=%llu "
                    "bytes=%llu\n",
                    static_cast<unsigned long long>(generated_),
                    static_cast<unsigned long long>(sent_),
                    static_cast<unsigned long long>(dropped_),
                    static_cast<unsigned long long>(duplicated_),
                    static_cast<unsigned long long>(reordered_),
                    static_cast<unsigned long long>(bytes_));
    }

    void count_frame() { ++frames_; }
    std::uint64_t frames() const { return frames_; }

private:
    static constexpr std::uint8_t kPayloadType = 96;

    static std::int64_t now_us() {
        return std::chrono::duration_cast<std::chrono::microseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }

    bool send_bytes(const std::vector<std::uint8_t>& bytes, std::string* error) {
        if (!socket_.send(bytes, error)) {
            return false;
        }
        ++sent_;
        bytes_ += bytes.size();
        return true;
    }

    const Options& options_;
    UdpSocket socket_;
    UdpSocket sr_socket_;
    std::uint16_t sequence_;
    std::uint32_t ssrc_;
    std::optional<std::vector<std::uint8_t>> pending_;
    std::uint64_t generated_ = 0;
    std::uint64_t sent_ = 0;
    std::uint64_t dropped_ = 0;
    std::uint64_t duplicated_ = 0;
    std::uint64_t reordered_ = 0;
    std::uint64_t bytes_ = 0;
    std::uint64_t frames_ = 0;
    bool pacing_started_ = false;
    std::int64_t start_wall_us_ = 0;
    std::uint32_t first_timestamp90_ = 0;
    std::int64_t last_sr_us_ = 0;
};

std::vector<NalUnit> split_annex_b(const AVPacket& packet) {
    constexpr std::array<std::uint8_t, 3> prefix{0, 0, 1};
    const auto* end = packet.data + packet.size;
    auto* marker = std::search(static_cast<const std::uint8_t*>(packet.data), end,
                               prefix.begin(), prefix.end());
    std::vector<NalUnit> units;
    while (marker != end) {
        const auto* begin = marker + prefix.size();
        marker = std::search(begin, end, prefix.begin(), prefix.end());
        const auto* nal_end = marker;
        while (nal_end > begin && nal_end[-1] == 0) {
            --nal_end;
        }
        if (begin != nal_end) {
            units.push_back({std::vector<std::uint8_t>(begin, nal_end)});
        }
    }
    return units;
}

rtc::AvCodecContextPtr open_feedback_encoder() {
    const auto* codec = avcodec_find_encoder_by_name("h264_mf");
    if (!codec) {
        return {};
    }
    rtc::AvCodecContextPtr encoder(avcodec_alloc_context3(codec));
    if (!encoder) {
        return {};
    }
    encoder->width = 320;
    encoder->height = 180;
    encoder->pix_fmt = AV_PIX_FMT_NV12;
    encoder->time_base = {1, 30};
    encoder->framerate = {30, 1};
    encoder->gop_size = 300;
    encoder->max_b_frames = 0;
    encoder->bit_rate = 300'000;
    if (avcodec_open2(encoder.get(), codec, nullptr) < 0) {
        return {};
    }
    return encoder;
}

bool run_feedback_demo(const Options& options, std::string& error) {
    using namespace rtc::network;
    UdpReceiver control;
    Sender sender(options, options.ssrc);
    if (!control.open(options.rtcp_port, &error) || !sender.open_socket(&error)) {
        return false;
    }
    auto encoder = open_feedback_encoder();
    auto frame = rtc::make_av_frame();
    auto packet = rtc::make_av_packet();
    if (!encoder || !frame || !packet) {
        error = "feedback demo requires a working FFmpeg h264_mf encoder";
        return false;
    }
    frame->width = encoder->width;
    frame->height = encoder->height;
    frame->format = encoder->pix_fmt;
    if (av_frame_get_buffer(frame.get(), 0) < 0) {
        error = "could not allocate synthetic video frame";
        return false;
    }
    std::printf("[sender] synthetic H.264, listening for RTCP on UDP %d\n", options.rtcp_port);
    KeyframeFeedbackLimiter limiter;
    std::optional<KeyframeFeedback> last_fir;
    std::vector<std::uint8_t> control_buffer;
    bool requested_idr = false;
    const auto drain = [&] {
        for (;;) {
            const int status = avcodec_receive_packet(encoder.get(), packet.get());
            if (status == AVERROR(EAGAIN) || status == AVERROR_EOF) {
                return true;
            }
            if (status < 0 || packet->size <= 0 || packet->pts < 0) {
                error = "could not read timestamped H.264 encoder output";
                return false;
            }
            const auto units = split_annex_b(*packet);
            if (units.empty()) {
                error = "encoder returned no Annex B NAL units";
                return false;
            }
            const bool drop = packet->pts + 1 == options.drop_at_frame;
            const auto timestamp = static_cast<std::uint32_t>(packet->pts) * 3000u;
            const bool idr = std::any_of(units.begin(), units.end(),
                                         [](const NalUnit& unit) { return unit.type() == 5; });
            std::vector<std::vector<std::uint8_t>> payloads;
            packetize_access_unit(units, options.mtu, &payloads);
            for (std::size_t i = 0; i < payloads.size(); ++i) {
                if (!sender.emit(std::move(payloads[i]), i + 1 == payloads.size(),
                                 timestamp, &error, drop)) {
                    return false;
                }
            }
            if (!sender.send_report_if_due(&error)) {
                return false;
            }
            if (options.sync_start_ms != 0 && packet->pts % 30 == 0) {
                std::printf("[sync-marker] video flash rtp_ts=%u\n", static_cast<unsigned>(timestamp));
            }
            if (drop) {
                std::printf("[sender] injected loss at frame %d\n", options.drop_at_frame);
            } else if (requested_idr && idr) {
                std::printf("[sender] sent newly encoded IDR after RTCP feedback (timestamp=%u)\n",
                            static_cast<unsigned>(timestamp));
                requested_idr = false;
            }
            av_packet_unref(packet.get());
        }
    };

    for (int i = 0; i < 150; ++i) {
        sender.pace(static_cast<std::uint32_t>(i) * 3000u);
        for (int poll = 0; poll < 8; ++poll) {
            std::size_t size = 0;
            const auto result = control.receive(&control_buffer, &size, 0, &error);
            if (result == ReceiveResult::Error) {
                return false;
            }
            if (result == ReceiveResult::Timeout) {
                break;
            }
            const auto feedback = parse_keyframe_feedback(std::span(control_buffer).first(size));
            if (!feedback || feedback->media_ssrc != options.ssrc) {
                continue;
            }
            const bool fir = feedback->kind == FeedbackKind::Fir;
            if (fir && last_fir && last_fir->sender_ssrc == feedback->sender_ssrc &&
                last_fir->fir_sequence == feedback->fir_sequence) {
                continue;
            }
            const auto now = std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            if (requested_idr || !limiter.allow(now)) {
                continue;
            }
            if (fir) {
                last_fir = feedback;
            }
            std::printf("[rtcp] received %s media_ssrc=%08x\n",
                        fir ? "FIR" : "PLI", static_cast<unsigned>(feedback->media_ssrc));
            // The first picture of a fresh encoder is an IDR, independent of
            // codec-specific forced-I-picture options.
            encoder.reset();
            encoder = open_feedback_encoder();
            if (!encoder) {
                error = "could not refresh H.264 encoder";
                return false;
            }
            requested_idr = true;
            break;
        }
        if (av_frame_make_writable(frame.get()) < 0) {
            error = "could not write synthetic video frame";
            return false;
        }
        for (int y = 0; y < frame->height; ++y) {
            const int luma = options.sync_start_ms != 0
                ? (i % 30 < 3 ? 224 : 32)
                : 32 + (y + 2 * i) % 180;
            std::fill_n(frame->data[0] + y * frame->linesize[0], frame->width,
                        static_cast<std::uint8_t>(luma));
        }
        for (int y = 0; y < frame->height / 2; ++y) {
            std::fill_n(frame->data[1] + y * frame->linesize[1], frame->width, std::uint8_t{128});
        }
        frame->pts = i;
        if (avcodec_send_frame(encoder.get(), frame.get()) < 0) {
            error = "could not send synthetic frame to the encoder";
            return false;
        }
        if (!drain()) {
            return false;
        }
    }
    if (avcodec_send_frame(encoder.get(), nullptr) < 0) {
        error = "could not flush the synthetic encoder";
        return false;
    }
    if (!drain() || !sender.flush(&error)) {
        return false;
    }
    sender.print_stats();
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    Options options;
    std::string error;
    if (!parse_options(argc, argv, &options, &error)) {
        std::fprintf(stderr, "[sender] %s\n", error.c_str());
        return 1;
    }
    if (options.rtcp_port != 0) {
        if (!run_feedback_demo(options, error)) {
            std::fprintf(stderr, "[sender] %s\n", error.c_str());
            return 1;
        }
        return 0;
    }

    AVFormatContext* raw_format = nullptr;
    if (avformat_open_input(&raw_format, options.media.c_str(), nullptr, nullptr) < 0) {
        std::fprintf(stderr, "[sender] cannot open %s\n", options.media.c_str());
        return 1;
    }
    rtc::AvFormatContextPtr format(raw_format);
    if (avformat_find_stream_info(format.get(), nullptr) < 0) {
        std::fprintf(stderr, "[sender] avformat_find_stream_info failed\n");
        return 1;
    }

    const int video_index = av_find_best_stream(format.get(), AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (video_index < 0) {
        std::fprintf(stderr, "[sender] no video stream\n");
        return 1;
    }
    AVStream* stream = format->streams[video_index];
    if (stream->codecpar->codec_id != AV_CODEC_ID_H264) {
        std::fprintf(stderr, "[sender] video stream is %s, not H.264\n",
                     avcodec_get_name(stream->codecpar->codec_id));
        return 1;
    }

    std::vector<NalUnit> parameter_sets;
    if (!collect_parameter_sets(stream->codecpar, &parameter_sets, &error)) {
        std::fprintf(stderr, "[sender] %s\n", error.c_str());
        return 1;
    }
    const int length_size = avcc_length_size(stream->codecpar);

    std::printf("[sender] %s: %s %dx%d, %d SPS/PPS NALs, AVCC length=%d, -> %s:%d mtu=%d %s\n",
                options.media.c_str(), avcodec_get_name(stream->codecpar->codec_id),
                stream->codecpar->width, stream->codecpar->height,
                static_cast<int>(parameter_sets.size()), length_size, options.host.c_str(),
                options.port, options.mtu, options.paced ? "paced" : "unpaced");

    Sender sender(options, options.ssrc);
    if (!sender.open_socket(&error)) {
        std::fprintf(stderr, "[sender] %s\n", error.c_str());
        return 1;
    }

    const AVRational rtp_time_base{1, 90000};
    const AVRational frame_rate = stream->avg_frame_rate.num > 0 ? stream->avg_frame_rate
                                                                 : AVRational{30, 1};
    const std::uint32_t frame_ticks = static_cast<std::uint32_t>(
        90000.0 * frame_rate.den / frame_rate.num);

    rtc::AvPacketPtr packet = rtc::make_av_packet();
    std::uint32_t fallback_timestamp = 0;
    std::uint64_t keyframes = 0;
    bool ok = true;

    while (av_read_frame(format.get(), packet.get()) >= 0) {
        if (packet->stream_index != video_index) {
            av_packet_unref(packet.get());
            continue;
        }

        std::vector<NalUnit> nals;
        if (!split_avcc_sample(packet->data, static_cast<std::size_t>(packet->size), length_size,
                               &nals, &error)) {
            std::fprintf(stderr, "[sender] skipping malformed sample: %s\n", error.c_str());
            av_packet_unref(packet.get());
            continue;
        }

        std::uint32_t timestamp90 = 0;
        if (packet->pts != AV_NOPTS_VALUE) {
            timestamp90 = static_cast<std::uint32_t>(
                av_rescale_q(packet->pts, stream->time_base, rtp_time_base));
        } else if (packet->dts != AV_NOPTS_VALUE) {
            timestamp90 = static_cast<std::uint32_t>(
                av_rescale_q(packet->dts, stream->time_base, rtp_time_base));
        } else {
            timestamp90 = fallback_timestamp;
            fallback_timestamp += frame_ticks;
        }

        const bool keyframe = (packet->flags & AV_PKT_FLAG_KEY) != 0;
        if (keyframe) {
            ++keyframes;
        }
        const bool sample_has_parameter_sets =
            std::any_of(nals.begin(), nals.end(), [](const NalUnit& nal) {
                return nal.type() == 7 || nal.type() == 8;
            });
        if (keyframe && !sample_has_parameter_sets && !parameter_sets.empty()) {
            nals.insert(nals.begin(), parameter_sets.begin(), parameter_sets.end());
        }

        std::vector<std::vector<std::uint8_t>> payloads;
        packetize_access_unit(nals, options.mtu, &payloads);
        av_packet_unref(packet.get());

        if (payloads.empty()) {
            continue;
        }
        sender.pace(timestamp90);
        for (std::size_t i = 0; i < payloads.size(); ++i) {
            const bool marker = i + 1 == payloads.size();
            if (!sender.emit(std::move(payloads[i]), marker, timestamp90, &error)) {
                std::fprintf(stderr, "[sender] %s\n", error.c_str());
                ok = false;
                break;
            }
        }
        sender.count_frame();
        if (ok && !sender.send_report_if_due(&error)) {
            std::fprintf(stderr, "[sender] %s\n", error.c_str());
            ok = false;
        }
        if (options.pause_at_frame > 0 && options.pause_ms > 0 &&
            sender.frames() == static_cast<std::uint64_t>(options.pause_at_frame)) {
            std::printf("[sender] pausing %d ms after frame %llu\n", options.pause_ms,
                        static_cast<unsigned long long>(sender.frames()));
            std::fflush(stdout);
            std::this_thread::sleep_for(std::chrono::milliseconds(options.pause_ms));
            sender.extend_pacing(static_cast<std::int64_t>(options.pause_ms) * 1000);
            std::printf("[sender] resumed\n");
            std::fflush(stdout);
        }
        if (!ok) {
            break;
        }
    }

    if (ok) {
        ok = sender.flush(&error);
        if (!ok) {
            std::fprintf(stderr, "[sender] %s\n", error.c_str());
        }
    }

    sender.print_stats();
    std::printf("[sender] frames=%llu keyframes=%llu\n",
                static_cast<unsigned long long>(sender.frames()),
                static_cast<unsigned long long>(keyframes));
    return ok ? 0 : 1;
}
