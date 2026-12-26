#include "bt_receiver.hpp"

#include <windows.h>
#include <shellapi.h>

#include <winrt/Windows.Devices.Enumeration.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Media.Audio.h>

#include <chrono>

namespace bt {

BluetoothReceiver::BluetoothReceiver() = default;

BluetoothReceiver::~BluetoothReceiver() {
    disconnect();
}

json::Value BluetoothReceiver::list_devices() {
    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
    } catch (...) {
        // Already initialized on this thread.
    }

    try {
        auto selector = winrt::Windows::Media::Audio::AudioPlaybackConnection::GetDeviceSelector();
        auto devs = winrt::Windows::Devices::Enumeration::DeviceInformation::FindAllAsync(selector).get();

        std::vector<BtDeviceInfo> found;
        json::Array arr;
        for (const auto& d : devs) {
            BtDeviceInfo info;
            info.id = winrt::to_string(d.Id());
            info.name = winrt::to_string(d.Name());
            arr.push_back(json::Object{{"id", info.id}, {"name", info.name}});
            found.push_back(std::move(info));
        }
        {
            std::lock_guard<std::mutex> lock(mu_);
            devices_ = std::move(found);
        }
        return json::Object{{"ok", true}, {"devices", std::move(arr)}};
    } catch (const winrt::hresult_error& ex) {
        return json::Object{{"ok", false}, {"devices", json::Array{}}, {"error", winrt::to_string(ex.message())}};
    } catch (const std::exception& ex) {
        return json::Object{{"ok", false}, {"devices", json::Array{}}, {"error", std::string(ex.what())}};
    }
}

json::Value BluetoothReceiver::connect(const std::string& device_id) {
    disconnect();
    if (device_id.empty()) {
        return json::Object{{"ok", false}, {"error", "Select a paired phone first."}};
    }
    {
        std::lock_guard<std::mutex> lock(mu_);
        stop_flag_.store(false);
        state_ = "connecting";
        device_id_ = device_id;
        message_ = "Opening native WinRT Bluetooth audio receiver...";
    }
    worker_ = std::thread(&BluetoothReceiver::worker, this, device_id);
    return json::Object{{"ok", true}};
}

void BluetoothReceiver::worker(std::string device_id) {
    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
    } catch (...) {}

    try {
        using namespace winrt::Windows::Media::Audio;
        using namespace winrt::Windows::Devices::Enumeration;

        std::string target_name = "Selected device";
        {
            std::lock_guard<std::mutex> lock(mu_);
            for (const auto& d : devices_) {
                if (d.id == device_id) { target_name = d.name; break; }
            }
            device_name_ = target_name;
            message_ = "Connecting to " + target_name + "...";
        }

        auto conn = AudioPlaybackConnection::TryCreateFromId(winrt::to_hstring(device_id));
        if (!conn) {
            std::lock_guard<std::mutex> lock(mu_);
            state_ = "error";
            message_ = "Could not create AudioPlaybackConnection for " + target_name + ".";
            return;
        }

        conn.Start();
        auto res = conn.OpenAsync().get();
        if (res.Status() != AudioPlaybackConnectionOpenResultStatus::Success) {
            std::lock_guard<std::mutex> lock(mu_);
            state_ = "error";
            message_ = "Failed to open Bluetooth audio connection.";
            conn.Close();
            return;
        }

        {
            std::lock_guard<std::mutex> lock(mu_);
            state_ = "connected";
            message_ = "Receiving Bluetooth audio from " + target_name + " (native C++/WinRT).";
        }

        // WinRT briefly reports Closed right after OpenAsync succeeds before transitioning to Opened.
        bool seen_opened = false;
        const auto opened_at = std::chrono::steady_clock::now();
        while (!stop_flag_.load(std::memory_order_relaxed)) {
            auto st = conn.State();
            if (st == AudioPlaybackConnectionState::Opened) {
                seen_opened = true;
            } else if (st == AudioPlaybackConnectionState::Closed) {
                const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - opened_at).count();
                if (seen_opened || elapsed > 5.0) {
                    std::lock_guard<std::mutex> lock(mu_);
                    state_ = "disconnected";
                    message_ = target_name + " disconnected.";
                    break;
                }
            }
            Sleep(250);
        }

        conn.Close();
    } catch (const winrt::hresult_error& ex) {
        std::lock_guard<std::mutex> lock(mu_);
        state_ = "error";
        message_ = winrt::to_string(ex.message());
    } catch (const std::exception& ex) {
        std::lock_guard<std::mutex> lock(mu_);
        state_ = "error";
        message_ = ex.what();
    }

    std::lock_guard<std::mutex> lock(mu_);
    if (stop_flag_.load()) {
        state_ = "idle";
        device_name_.clear();
        device_id_.clear();
        message_ = "Bluetooth receiver stopped.";
    }
}

json::Value BluetoothReceiver::disconnect() {
    stop_flag_.store(true);
    if (worker_.joinable()) worker_.join();
    std::lock_guard<std::mutex> lock(mu_);
    state_ = "idle";
    device_name_.clear();
    device_id_.clear();
    message_ = "Bluetooth receiver stopped.";
    return json::Object{{"ok", true}};
}

json::Value BluetoothReceiver::open_bluetooth_settings() {
    ShellExecuteW(nullptr, L"open", L"ms-settings:bluetooth", nullptr, nullptr, SW_SHOWNORMAL);
    return json::Object{{"ok", true}};
}

json::Value BluetoothReceiver::get_state() const {
    std::lock_guard<std::mutex> lock(mu_);
    json::Array arr;
    for (const auto& d : devices_) {
        arr.push_back(json::Object{{"id", d.id}, {"name", d.name}});
    }
    return json::Object{
        {"state", state_},
        {"device_name", device_name_},
        {"device_id", device_id_},
        {"message", message_},
        {"devices", std::move(arr)},
    };
}

} // namespace bt
