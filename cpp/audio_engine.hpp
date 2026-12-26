#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "dsp.hpp"
#include "json.hpp"
#include "wifi_audio_rx.hpp"

namespace bt {

struct DeviceEntry {
    int index = 0;
    std::string id;
    std::string name;
    std::string base_name;
    int channels = 2;
    uint32_t sample_rate = 48000;
    bool is_default = false;
};

struct OutputSlotConfig {
    int id = 0;
    bool enabled = false;
    std::string device_name;
    float volume = 1.0f;
    float delay_ms = 0.0f;
    bool muted = false;
    float balance = 0.0f;
    std::string channel_mode = "stereo";
};

class AudioBridgeEngine {
public:
    AudioBridgeEngine();
    ~AudioBridgeEngine();

    json::Value refresh_devices();
    json::Value start();
    json::Value stop();
    json::Value update_config(const json::Value& payload);
    json::Value resync();
    json::Value play_sync_click(int slot_id = -1);
    json::Value get_state() const;

private:
    struct OutputWorker {
        OutputSlotConfig slot;
        std::string device_id;
        uint32_t sample_rate = 48000;
        int channels = 2;
        std::unique_ptr<DelayRingBuffer> buffer;
        std::atomic<float> volume{1.0f};
        std::atomic<bool> muted{false};
        std::atomic<float> balance{0.0f};
        std::atomic<float> level{0.0f};
        std::atomic<bool> active{false};
        std::atomic<bool> stop_flag{false};
        std::mutex mode_mu;
        std::string channel_mode = "stereo";
        std::thread thread;
        std::vector<float> tmp_norm;
        std::vector<float> tmp_resamp;
        std::mutex push_mu;
    };

    void load_config();
    void save_config() const;
    void enumerate_devices_locked();
    void push_to_workers(const float* pcm, size_t frames, uint32_t src_rate, int src_ch);
    void capture_loop(std::string endpoint_id, bool is_loopback);
    void render_loop(std::shared_ptr<OutputWorker> w);
    const DeviceEntry* find_entry_locked(const std::vector<DeviceEntry>& list, const std::string& name) const;
    std::string strip_loopback_suffix(const std::string& s) const;

    mutable std::mutex mu_;
    std::string source_kind_ = "loopback";
    std::string source_name_;
    std::vector<OutputSlotConfig> slots_;
    std::vector<DeviceEntry> loopbacks_;
    std::vector<DeviceEntry> inputs_;
    std::vector<DeviceEntry> outputs_;
    std::string default_output_name_;

    std::atomic<bool> running_{false};
    std::atomic<bool> capture_stop_{false};
    mutable std::atomic<float> src_level_{0.0f};
    std::atomic<uint32_t> src_rate_{48000};
    std::atomic<double> last_audio_sec_{0.0};
    std::string error_;
    std::thread capture_thread_;
    std::vector<std::shared_ptr<OutputWorker>> workers_;
    WifiUdpAudioReceiver wifi_rx_;
};

} // namespace bt
