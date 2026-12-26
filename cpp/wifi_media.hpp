#pragma once

#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

#include "json.hpp"

namespace bt {

class WifiMediaStore {
public:
    WifiMediaStore() {
        temp_dir_ = std::filesystem::temp_directory_path() / "bt_bridge_cpp_wifi";
        std::error_code ec;
        std::filesystem::create_directories(temp_dir_, ec);
    }

    ~WifiMediaStore() { cleanup(); }

    json::Value save_bytes(const std::string& filename, const std::string& bytes) {
        if (bytes.empty()) {
            return json::Object{{"ok", false}, {"error", "Empty upload."}};
        }
        std::string safe = sanitize_filename(filename);
        std::filesystem::path old_path;
        uint64_t id = 0;
        {
            std::lock_guard<std::mutex> lock(mu_);
            id = ++media_id_;
            old_path = file_path_;
            file_path_ = temp_dir_ / ("track_" + std::to_string(id) + "_" + safe);
        }

        std::ofstream ofs(file_path_, std::ios::binary);
        if (!ofs) {
            return json::Object{{"ok", false}, {"error", "Could not write uploaded file."}};
        }
        ofs.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        ofs.close();

        {
            std::lock_guard<std::mutex> lock(mu_);
            title_ = safe;
            content_type_ = guess_content_type(safe);
            size_ = bytes.size();
            ++command_id_;
            command_ = "play";
            command_value_ = 0.0;
            current_time_ = 0.0;
            duration_ = 0.0;
            playing_ = true;
        }
        if (!old_path.empty()) {
            std::error_code ec;
            std::filesystem::remove(old_path, ec);
        }
        return json::Object{{"ok", true}, {"media_id", id}, {"title", safe}, {"size", bytes.size()}};
    }

    json::Value control(const std::string& action, double value) {
        std::lock_guard<std::mutex> lock(mu_);
        if (action == "clear") {
            if (!file_path_.empty()) {
                std::error_code ec;
                std::filesystem::remove(file_path_, ec);
            }
            file_path_.clear();
            title_.clear();
            size_ = 0;
            playing_ = false;
            current_time_ = 0.0;
            duration_ = 0.0;
            ++command_id_;
            command_ = "clear";
            return json::Object{{"ok", true}};
        }
        if (file_path_.empty()) {
            return json::Object{{"ok", false}, {"error", "Send an audio file from your phone first."}};
        }
        if (action != "play" && action != "pause" && action != "restart" && action != "seek") {
            return json::Object{{"ok", false}, {"error", "Unknown action."}};
        }
        ++command_id_;
        command_ = action;
        command_value_ = value < 0.0 ? 0.0 : value;
        if (action == "play") playing_ = true;
        else if (action == "pause") playing_ = false;
        else if (action == "restart") { current_time_ = 0.0; playing_ = true; }
        else if (action == "seek") current_time_ = command_value_;
        return json::Object{{"ok", true}};
    }

    json::Value report_progress(bool playing, double current_time, double duration) {
        std::lock_guard<std::mutex> lock(mu_);
        playing_ = playing;
        current_time_ = current_time < 0.0 ? 0.0 : current_time;
        duration_ = duration < 0.0 ? 0.0 : duration;
        return json::Object{{"ok", true}};
    }

    bool get_file(std::filesystem::path& path_out, std::string& ctype_out, size_t& size_out) const {
        std::lock_guard<std::mutex> lock(mu_);
        if (file_path_.empty() || !std::filesystem::exists(file_path_)) return false;
        path_out = file_path_;
        ctype_out = content_type_;
        size_out = size_;
        return true;
    }

    json::Value get_state() const {
        std::lock_guard<std::mutex> lock(mu_);
        const bool has = !file_path_.empty() && std::filesystem::exists(file_path_);
        return json::Object{
            {"has_media", has},
            {"media_id", media_id_},
            {"title", title_},
            {"size", size_},
            {"content_type", content_type_},
            {"playing", playing_},
            {"current_time", current_time_},
            {"duration", duration_},
            {"command_id", command_id_},
            {"command", command_},
            {"command_value", command_value_},
        };
    }

    void cleanup() {
        std::lock_guard<std::mutex> lock(mu_);
        std::error_code ec;
        if (!file_path_.empty()) std::filesystem::remove(file_path_, ec);
        file_path_.clear();
    }

private:
    static std::string sanitize_filename(const std::string& raw) {
        auto base = std::filesystem::path(raw).filename().string();
        if (base.empty()) base = "audio.mp3";
        for (char& c : base) {
            if (!std::isalnum(static_cast<unsigned char>(c)) && c != '.' && c != '_' && c != '-' && c != ' ') c = '_';
        }
        return base;
    }

    static std::string guess_content_type(const std::string& name) {
        auto ext = std::filesystem::path(name).extension().string();
        for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (ext == ".mp3") return "audio/mpeg";
        if (ext == ".m4a") return "audio/mp4";
        if (ext == ".wav") return "audio/wav";
        if (ext == ".ogg" || ext == ".opus") return "audio/ogg";
        if (ext == ".flac") return "audio/flac";
        if (ext == ".aac") return "audio/aac";
        if (ext == ".mp4") return "video/mp4";
        if (ext == ".webm") return "audio/webm";
        return "application/octet-stream";
    }

    mutable std::mutex mu_;
    std::filesystem::path temp_dir_;
    std::filesystem::path file_path_;
    std::string title_;
    std::string content_type_ = "audio/mpeg";
    size_t size_ = 0;
    uint64_t media_id_ = 0;
    uint64_t command_id_ = 0;
    std::string command_;
    double command_value_ = 0.0;
    bool playing_ = false;
    double current_time_ = 0.0;
    double duration_ = 0.0;
};

} // namespace bt
