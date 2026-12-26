#include "wifi_audio_rx.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>

#include <chrono>
#include <cstring>
#include <vector>

namespace bt {
namespace {

double now_sec() {
    using clock = std::chrono::steady_clock;
    return std::chrono::duration<double>(clock::now().time_since_epoch()).count();
}

#pragma pack(push, 1)
struct PacketHeader {
    char magic[4];
    uint32_t sample_rate;
    uint8_t channels;
    uint8_t reserved;
    uint16_t seq;
};
#pragma pack(pop)

static_assert(sizeof(PacketHeader) == WifiUdpAudioReceiver::kHeaderSize, "Header must be 12 bytes");

} // namespace

WifiUdpAudioReceiver::WifiUdpAudioReceiver(AudioCallback cb, uint16_t port)
    : port_(port), on_audio_(std::move(cb)) {}

WifiUdpAudioReceiver::~WifiUdpAudioReceiver() {
    stop();
}

bool WifiUdpAudioReceiver::start(std::string& error_out) {
    stop();
    std::lock_guard<std::mutex> lock(mu_);
    error_.clear();

    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) {
        error_ = "socket() failed: " + std::to_string(WSAGetLastError());
        error_out = error_;
        return false;
    }

    int reuse = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
    int rcvbuf = 262144;
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&rcvbuf), sizeof(rcvbuf));
    DWORD timeout_ms = 350;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(port_);
    if (bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
        error_ = "bind() failed on UDP " + std::to_string(port_) + ": " + std::to_string(WSAGetLastError());
        error_out = error_;
        closesocket(s);
        return false;
    }

    sock_ = static_cast<uintptr_t>(s);
    running_.store(true);
    thread_ = std::thread(&WifiUdpAudioReceiver::loop, this);
    return true;
}

void WifiUdpAudioReceiver::stop() {
    running_.store(false);
    SOCKET s = INVALID_SOCKET;
    {
        std::lock_guard<std::mutex> lock(mu_);
        s = static_cast<SOCKET>(sock_);
        sock_ = static_cast<uintptr_t>(INVALID_SOCKET);
    }
    if (s != INVALID_SOCKET) closesocket(s);
    if (thread_.joinable()) thread_.join();
}

void WifiUdpAudioReceiver::loop() {
    std::vector<char> buf(4096);
    std::vector<float> pcm;
    while (running_.load(std::memory_order_relaxed)) {
        SOCKET s = INVALID_SOCKET;
        {
            std::lock_guard<std::mutex> lock(mu_);
            s = static_cast<SOCKET>(sock_);
        }
        if (s == INVALID_SOCKET) break;

        sockaddr_in from{};
        int from_len = sizeof(from);
        int n = recvfrom(s, buf.data(), static_cast<int>(buf.size()), 0,
                         reinterpret_cast<sockaddr*>(&from), &from_len);
        if (n <= static_cast<int>(kHeaderSize)) continue;

        PacketHeader hdr{};
        std::memcpy(&hdr, buf.data(), sizeof(hdr));
        if (std::memcmp(hdr.magic, "BTB1", 4) != 0) continue;
        if (hdr.channels != 1 && hdr.channels != 2) continue;
        if (hdr.sample_rate < 8000 || hdr.sample_rate > 96000) continue;

        const size_t pcm_bytes = static_cast<size_t>(n) - kHeaderSize;
        const size_t frame_bytes = static_cast<size_t>(hdr.channels) * sizeof(int16_t);
        const size_t frames = pcm_bytes / frame_bytes;
        if (frames == 0) continue;

        const auto* i16 = reinterpret_cast<const int16_t*>(buf.data() + kHeaderSize);
        const size_t samples = frames * static_cast<size_t>(hdr.channels);
        pcm.resize(samples);
        for (size_t i = 0; i < samples; ++i) {
            pcm[i] = static_cast<float>(i16[i]) / 32768.0f;
        }

        char ipbuf[INET_ADDRSTRLEN]{};
        inet_ntop(AF_INET, &from.sin_addr, ipbuf, sizeof(ipbuf));
        {
            std::lock_guard<std::mutex> lock(mu_);
            ++packets_;
            last_rx_sec_ = now_sec();
            sender_ip_ = ipbuf;
            sample_rate_ = hdr.sample_rate;
            channels_ = hdr.channels;
        }
        if (on_audio_) on_audio_(pcm.data(), frames, hdr.sample_rate, hdr.channels);
    }
}

json::Value WifiUdpAudioReceiver::get_state() const {
    std::lock_guard<std::mutex> lock(mu_);
    const bool receiving = running_.load() && (now_sec() - last_rx_sec_) < 1.2;
    return json::Object{
        {"listening", running_.load()},
        {"receiving", receiving},
        {"port", static_cast<int>(port_)},
        {"sender_ip", receiving ? sender_ip_ : std::string{}},
        {"sample_rate", receiving ? sample_rate_ : 0u},
        {"channels", receiving ? channels_ : 0},
        {"packets", static_cast<double>(packets_)},
        {"error", error_.empty() ? json::Value(nullptr) : json::Value(error_)},
    };
}

} // namespace bt
