#pragma once

#include <chrono>
#include <filesystem>
#include <memory>
#include <string>

namespace rtc::network {

class WebRtcReceiver {
public:
    WebRtcReceiver();
    ~WebRtcReceiver();
    WebRtcReceiver(const WebRtcReceiver&) = delete;
    WebRtcReceiver& operator=(const WebRtcReceiver&) = delete;

    // Creates a fresh signaling directory and waits for a complete SDP answer.
    // Call once per receiver, before starting the playback worker.
    bool connect(const std::filesystem::path& directory, std::chrono::milliseconds timeout,
                 std::string& error);
    void close();

private:
    struct Session;
    std::unique_ptr<Session> session_;
};

}  // namespace rtc::network
