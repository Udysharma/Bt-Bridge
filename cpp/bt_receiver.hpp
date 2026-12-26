#pragma once

#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "json.hpp"

namespace bt {

struct BtDeviceInfo {
    std::string id;
    std::string name;
};

class BluetoothReceiver {
public:
    BluetoothReceiver();
    ~BluetoothReceiver();

    json::Value list_devices();
    json::Value connect(const std::string& device_id);
    json::Value disconnect();
    json::Value open_bluetooth_settings();
    json::Value get_state() const;

private:
    void worker(std::string device_id);

    mutable std::mutex mu_;
    std::atomic<bool> stop_flag_{false};
    std::thread worker_;
    std::string state_ = "idle";
    std::string device_name_;
    std::string device_id_;
    std::string message_ = "Pair your phone with this laptop, then connect to stream phone audio here.";
    std::vector<BtDeviceInfo> devices_;
};

} // namespace bt
