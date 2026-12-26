#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

#include "json.hpp"

namespace bt {

class WifiUdpAudioReceiver {
public:
    static constexpr uint16_t kDefaultPort = 8766;
    static constexpr size_t kHeaderSize = 12;

    using AudioCallback = std::function<void(const float* pcm, size_t frames, uint32_t sample_rate, int channels)>;

    explicit WifiUdpAudioReceiver(AudioCallback cb, uint16_t port = kDefaultPort);
    ~WifiUdpAudioReceiver();

    bool start(std::string& error_out);
    void stop();
    json::Value get_state() const;

private:
    void loop();

    uint16_t port_;
    AudioCallback on_audio_;
    mutable std::mutex mu_;
    uintptr_t sock_ = static_cast<uintptr_t>(~0ULL);
    std::atomic<bool> running_{false};
    std::thread thread_;
    uint64_t packets_ = 0;
    double last_rx_sec_ = 0.0;
    std::string sender_ip_;
    uint32_t sample_rate_ = 48000;
    int channels_ = 2;
    std::string error_;
};

} // namespace bt
