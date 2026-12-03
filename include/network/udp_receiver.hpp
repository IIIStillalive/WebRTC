#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace rtc::network {

enum class ReceiveResult {
    Data,
    Timeout,
    Error,
};

// Bound UDP socket with a timeout-based receive (select + recvfrom). It never
// blocks indefinitely, so its owner can observe a stop request every few
// milliseconds. The socket is closed by the destructor (RAII).
class UdpReceiver {
public:
    UdpReceiver();
    ~UdpReceiver();
    UdpReceiver(const UdpReceiver&) = delete;
    UdpReceiver& operator=(const UdpReceiver&) = delete;

    // Binds to 0.0.0.0:<port>. Replaces any previous binding on this object.
    bool open(int port, std::string* error);
    void close() noexcept;
    bool is_open() const noexcept;

    // Waits up to timeout_ms for one datagram (0 = poll). *buffer is grown once
    // to the maximum datagram size and reused across calls; *received_size is
    // the number of valid bytes (buffer->size() stays at the capacity). On
    // Error, *error describes the failure.
    ReceiveResult receive(std::vector<std::uint8_t>* buffer, std::size_t* received_size,
                          int timeout_ms, std::string* error);
    // An ephemeral control socket keeps asynchronous send errors off the RTP socket.
    bool send_to(const std::string& ipv4, int port, std::span<const std::uint8_t> bytes,
                 std::string& error) const;

private:
    std::intptr_t socket_ = -1;
    bool wsa_started_ = false;
};

}  // namespace rtc::network
