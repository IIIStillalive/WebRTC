#include "network/udp_receiver.hpp"

#include <cerrno>
#include <cstddef>
#include <string>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace rtc::network {

namespace {

constexpr std::size_t kMaxDatagramSize = 65536;

#ifdef _WIN32
using NativeSocket = SOCKET;

NativeSocket to_native(std::intptr_t handle) {
    return static_cast<NativeSocket>(handle);
}

std::string last_error(const char* what) {
    return std::string(what) + " failed (WSA error " + std::to_string(WSAGetLastError()) + ")";
}
#else
using NativeSocket = int;

NativeSocket to_native(std::intptr_t handle) {
    return static_cast<NativeSocket>(handle);
}

std::string last_error(const char* what) {
    return std::string(what) + " failed (errno " + std::to_string(errno) + ")";
}
#endif

}  // namespace

UdpReceiver::UdpReceiver() {
#ifdef _WIN32
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2, 2), &data) == 0) {
        wsa_started_ = true;
    }
#endif
}

UdpReceiver::~UdpReceiver() {
    close();
#ifdef _WIN32
    if (wsa_started_) {
        WSACleanup();
        wsa_started_ = false;
    }
#endif
}

bool UdpReceiver::is_open() const noexcept {
    return socket_ != -1;
}

bool UdpReceiver::send_to(const std::string& ipv4, int port, std::span<const std::uint8_t> bytes,
                          std::string& error) const {
    sockaddr_in target{};
    target.sin_family = AF_INET;
    if (!is_open() || port < 1 || port > 65535 || bytes.empty() || bytes.size() > 65507 ||
        inet_pton(AF_INET, ipv4.c_str(), &target.sin_addr) != 1) {
        error = "invalid UDP control destination or payload";
        return false;
    }
    target.sin_port = htons(static_cast<unsigned short>(port));
    const NativeSocket handle = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
#ifdef _WIN32
    if (handle == INVALID_SOCKET) {
        error = last_error("control socket");
        return false;
    }
    const DWORD timeout = 20;
    const int configured = setsockopt(handle, SOL_SOCKET, SO_SNDTIMEO,
                                      reinterpret_cast<const char*>(&timeout), sizeof(timeout));
    const int sent = configured == 0 ?
        sendto(handle, reinterpret_cast<const char*>(bytes.data()), static_cast<int>(bytes.size()),
               0, reinterpret_cast<const sockaddr*>(&target), sizeof(target)) : -1;
#else
    if (handle < 0) {
        error = last_error("control socket");
        return false;
    }
    const timeval timeout{0, 20000};
    const int configured = setsockopt(handle, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    const auto sent = configured == 0 ?
        sendto(handle, bytes.data(), bytes.size(), 0,
               reinterpret_cast<const sockaddr*>(&target), sizeof(target)) : -1;
#endif
    if (sent < 0) {
        error = last_error(configured == 0 ? "control sendto" : "control socket timeout");
    }
#ifdef _WIN32
    closesocket(handle);
#else
    ::close(handle);
#endif
    return sent >= 0;
}

bool UdpReceiver::open(int port, std::string* error) {
    if (error == nullptr) {
        return false;
    }
    if (port <= 0 || port > 65535) {
        *error = "UDP port out of range: " + std::to_string(port);
        return false;
    }
    close();

#ifdef _WIN32
    if (!wsa_started_) {
        WSADATA data{};
        if (WSAStartup(MAKEWORD(2, 2), &data) != 0) {
            *error = "WSAStartup failed";
            return false;
        }
        wsa_started_ = true;
    }
#endif

    const NativeSocket handle = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
#ifdef _WIN32
    if (handle == INVALID_SOCKET) {
        *error = last_error("socket");
        return false;
    }
#else
    if (handle < 0) {
        *error = last_error("socket");
        return false;
    }
#endif

#ifdef _WIN32
    // Exclusive bind. SO_REUSEADDR on Windows silently lets a second process
    // (for example a stale client from an earlier test) share the port; datagrams
    // then go to only one of the sockets and the other sees received=0. Refuse
    // the bind instead so the conflict is visible immediately.
    BOOL exclusive = TRUE;
    setsockopt(handle, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
               reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));
#else
    int reuse = 1;
    setsockopt(handle, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse),
               sizeof(reuse));
#endif

    // Video frames arrive as bursts of ~30-40 datagrams. The Windows default
    // receive buffer (~64 KB) overflows during one 1080p frame, so request a
    // larger one; failure is non-fatal (the OS may cap the value).
    int receive_buffer = 4 * 1024 * 1024;
    setsockopt(handle, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&receive_buffer),
               sizeof(receive_buffer));

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    address.sin_port = htons(static_cast<unsigned short>(port));

    if (bind(handle, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
        *error = last_error("bind");
#ifdef _WIN32
        closesocket(handle);
#else
        ::close(handle);
#endif
        return false;
    }

    socket_ = static_cast<std::intptr_t>(handle);
    return true;
}

void UdpReceiver::close() noexcept {
    if (socket_ == -1) {
        return;
    }
#ifdef _WIN32
    closesocket(to_native(socket_));
#else
    ::close(to_native(socket_));
#endif
    socket_ = -1;
}

ReceiveResult UdpReceiver::receive(std::vector<std::uint8_t>* buffer, std::size_t* received_size,
                                   int timeout_ms, std::string* error) {
    if (buffer == nullptr || received_size == nullptr || error == nullptr) {
        return ReceiveResult::Error;
    }
    if (!is_open()) {
        *error = "UDP receiver is not open";
        return ReceiveResult::Error;
    }

    const NativeSocket handle = to_native(socket_);
    // Always select, including for timeout_ms == 0: a zero timeval turns select
    // into a poll. Calling recvfrom directly with timeout 0 would block forever
    // on a blocking socket, which kept shutdown from observing the stop request.
    const int wait_ms = timeout_ms > 0 ? timeout_ms : 0;
    fd_set readable;
    FD_ZERO(&readable);
    FD_SET(handle, &readable);
    timeval timeout{};
    timeout.tv_sec = wait_ms / 1000;
    timeout.tv_usec = (wait_ms % 1000) * 1000;
    const int ready = select(static_cast<int>(handle) + 1, &readable, nullptr, nullptr, &timeout);
    if (ready == 0) {
        return ReceiveResult::Timeout;
    }
    if (ready < 0) {
        *error = last_error("select");
        return ReceiveResult::Error;
    }

    // Grow once and keep the size across calls. Shrinking the vector after
    // every packet would make the next resize value-initialize (zero) all 64
    // KiB again -- a burst receiver should not pay that per datagram.
    if (buffer->size() != kMaxDatagramSize) {
        buffer->resize(kMaxDatagramSize);
    }
#ifdef _WIN32
    const int received = recvfrom(handle, reinterpret_cast<char*>(buffer->data()),
                                  static_cast<int>(buffer->size()), 0, nullptr, nullptr);
#else
    const ssize_t received = recvfrom(handle, buffer->data(), buffer->size(), 0, nullptr, nullptr);
#endif
    if (received < 0) {
        *error = last_error("recvfrom");
        return ReceiveResult::Error;
    }
    *received_size = static_cast<std::size_t>(received);
    return ReceiveResult::Data;
}

}  // namespace rtc::network
