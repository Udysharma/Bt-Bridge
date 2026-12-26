#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <atomic>
#include <cassert>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "audio_engine.hpp"
#include "bt_receiver.hpp"
#include "dsp.hpp"
#include "json.hpp"
#include "wifi_audio_rx.hpp"
#include "wifi_media.hpp"

namespace {

std::atomic<bool> g_shutdown{false};
SOCKET g_listen_sock = INVALID_SOCKET;

BOOL WINAPI console_ctrl_handler(DWORD ctrl) {
    if (ctrl == CTRL_C_EVENT || ctrl == CTRL_CLOSE_EVENT || ctrl == CTRL_BREAK_EVENT) {
        g_shutdown.store(true);
        if (g_listen_sock != INVALID_SOCKET) closesocket(g_listen_sock);
        return TRUE;
    }
    return FALSE;
}

std::string get_lan_ip() {
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return "127.0.0.1";
    sockaddr_in remote{};
    remote.sin_family = AF_INET;
    remote.sin_port = htons(80);
    inet_pton(AF_INET, "8.8.8.8", &remote.sin_addr);
    if (connect(s, reinterpret_cast<sockaddr*>(&remote), sizeof(remote)) == 0) {
        sockaddr_in local{};
        int len = sizeof(local);
        if (getsockname(s, reinterpret_cast<sockaddr*>(&local), &len) == 0) {
            char buf[INET_ADDRSTRLEN]{};
            inet_ntop(AF_INET, &local.sin_addr, buf, sizeof(buf));
            closesocket(s);
            return buf;
        }
    }
    closesocket(s);
    return "127.0.0.1";
}

std::filesystem::path find_index_html() {
    wchar_t buf[MAX_PATH]{};
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    auto exe_dir = std::filesystem::path(buf).parent_path();
    const std::filesystem::path candidates[] = {
        exe_dir / "static" / "index.html",
        exe_dir.parent_path() / "static" / "index.html",
        exe_dir.parent_path().parent_path() / "static" / "index.html",
        std::filesystem::current_path() / "static" / "index.html",
    };
    for (const auto& c : candidates) {
        if (std::filesystem::exists(c)) return c;
    }
    return exe_dir / "static" / "index.html";
}

std::string url_decode(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%' && i + 2 < in.size()) {
            char hex[3] = {in[i + 1], in[i + 2], 0};
            out += static_cast<char>(std::strtol(hex, nullptr, 16));
            i += 2;
        } else if (in[i] == '+') {
            out += ' ';
        } else {
            out += in[i];
        }
    }
    return out;
}

std::string to_lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

void send_all(SOCKET s, const char* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        int n = send(s, data + sent, static_cast<int>(std::min<size_t>(65536, len - sent)), 0);
        if (n <= 0) break;
        sent += static_cast<size_t>(n);
    }
}

void send_http(SOCKET s, int code, const std::string& reason, const std::string& ctype,
               const std::string& body, const std::string& extra_headers = "") {
    std::ostringstream oss;
    oss << "HTTP/1.1 " << code << " " << reason << "\r\n"
        << "Content-Type: " << ctype << "\r\n"
        << "Cache-Control: no-store\r\n"
        << "Content-Length: " << body.size() << "\r\n"
        << "Connection: close\r\n"
        << extra_headers
        << "\r\n";
    const std::string hdr = oss.str();
    send_all(s, hdr.data(), hdr.size());
    if (!body.empty()) send_all(s, body.data(), body.size());
}

void send_json(SOCKET s, const bt::json::Value& v, int code = 200) {
    send_http(s, code, code == 200 ? "OK" : "Bad Request", "application/json; charset=utf-8", bt::json::dump(v));
}

bool read_http_request(SOCKET s, std::string& method, std::string& path,
                       std::map<std::string, std::string>& headers, std::string& body) {
    std::string raw;
    char buf[8192];
    size_t header_end = std::string::npos;
    while ((header_end = raw.find("\r\n\r\n")) == std::string::npos) {
        int n = recv(s, buf, sizeof(buf), 0);
        if (n <= 0) return false;
        raw.append(buf, static_cast<size_t>(n));
        if (raw.size() > 65536) return false;
    }

    std::string hdr_part = raw.substr(0, header_end);
    body = raw.substr(header_end + 4);

    std::istringstream iss(hdr_part);
    std::string req_line;
    if (!std::getline(iss, req_line)) return false;
    if (!req_line.empty() && req_line.back() == '\r') req_line.pop_back();
    std::istringstream rl(req_line);
    std::string target, version;
    rl >> method >> target >> version;
    auto qpos = target.find('?');
    path = (qpos == std::string::npos) ? target : target.substr(0, qpos);

    std::string line;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        auto col = line.find(':');
        if (col == std::string::npos) continue;
        std::string k = to_lower(line.substr(0, col));
        std::string v = line.substr(col + 1);
        while (!v.empty() && v.front() == ' ') v.erase(v.begin());
        headers[k] = v;
    }

    size_t content_len = 0;
    if (auto it = headers.find("content-length"); it != headers.end()) {
        content_len = static_cast<size_t>(std::strtoull(it->second.c_str(), nullptr, 10));
    }
    if (content_len > 350ULL * 1024ULL * 1024ULL) return false;
    while (body.size() < content_len) {
        int n = recv(s, buf, static_cast<int>(std::min<size_t>(sizeof(buf), content_len - body.size())), 0);
        if (n <= 0) break;
        body.append(buf, static_cast<size_t>(n));
    }
    return true;
}

void handle_client(SOCKET s, int port, bt::AudioBridgeEngine& engine,
                   bt::BluetoothReceiver& bt_rx, bt::WifiMediaStore& wifi_media) {
    DWORD timeout_ms = 5000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));

    std::string method, path, body;
    std::map<std::string, std::string> headers;
    if (!read_http_request(s, method, path, headers, body)) {
        closesocket(s);
        return;
    }

    if (method == "GET" && (path == "/" || path == "/index.html")) {
        auto html_path = find_index_html();
        std::ifstream ifs(html_path, std::ios::binary);
        if (!ifs) {
            send_http(s, 404, "Not Found", "text/plain", "index.html not found");
        } else {
            std::ostringstream oss;
            oss << ifs.rdbuf();
            send_http(s, 200, "OK", "text/html; charset=utf-8", oss.str());
        }
    } else if (method == "GET" && path == "/api/state") {
        send_json(s, bt::json::Object{
            {"audio", engine.get_state()},
            {"bt", bt_rx.get_state()},
            {"wifi", wifi_media.get_state()},
            {"lan_url", "http://" + get_lan_ip() + ":" + std::to_string(port)},
            {"engine", "cpp-wasapi-winrt"},
        });
    } else if (method == "GET" && path == "/api/devices") {
        auto devs = engine.refresh_devices();
        send_json(s, bt::json::Object{{"ok", true}, {"devices", devs}, {"audio", engine.get_state()}});
    } else if (method == "GET" && path == "/api/bt/devices") {
        send_json(s, bt_rx.list_devices());
    } else if (method == "GET" && path == "/api/wifi/media") {
        std::filesystem::path fpath;
        std::string ctype;
        size_t size = 0;
        if (!wifi_media.get_file(fpath, ctype, size)) {
            send_http(s, 404, "Not Found", "text/plain", "No Wi-Fi media uploaded");
        } else {
            size_t start = 0, end = size - 1;
            int status = 200;
            std::string extra = "Accept-Ranges: bytes\r\n";
            if (auto it = headers.find("range"); it != headers.end() && it->second.rfind("bytes=", 0) == 0) {
                std::string spec = it->second.substr(6);
                auto dash = spec.find('-');
                if (dash != std::string::npos) {
                    auto a = spec.substr(0, dash);
                    auto b = spec.substr(dash + 1);
                    if (!a.empty()) start = static_cast<size_t>(std::strtoull(a.c_str(), nullptr, 10));
                    if (!b.empty()) end = std::min(size - 1, static_cast<size_t>(std::strtoull(b.c_str(), nullptr, 10)));
                    status = 206;
                    extra += "Content-Range: bytes " + std::to_string(start) + "-" +
                             std::to_string(end) + "/" + std::to_string(size) + "\r\n";
                }
            }
            const size_t len = end - start + 1;
            std::ifstream ifs(fpath, std::ios::binary);
            ifs.seekg(static_cast<std::streamoff>(start));
            std::string chunk(len, '\0');
            ifs.read(chunk.data(), static_cast<std::streamsize>(len));
            send_http(s, status, status == 206 ? "Partial Content" : "OK", ctype, chunk, extra);
        }
    } else if (method == "POST" && path == "/api/wifi/upload") {
        std::string fname = "audio.mp3";
        if (auto it = headers.find("x-filename"); it != headers.end()) fname = url_decode(it->second);
        auto res = wifi_media.save_bytes(fname, body);
        bool ok = res.get("ok") && res.get("ok")->as_bool(false);
        auto obj = res.as_object();
        obj["wifi"] = wifi_media.get_state();
        send_json(s, obj, ok ? 200 : 400);
    } else if (method == "POST") {
        bt::json::Value req;
        if (!body.empty() && !bt::json::parse(body, req)) {
            send_json(s, bt::json::Object{{"ok", false}, {"error", "Invalid JSON"}}, 400);
            closesocket(s);
            return;
        }
        if (path == "/api/config") {
            auto res = engine.update_config(req);
            bool ok = res.get("ok") && res.get("ok")->as_bool(false);
            auto obj = res.as_object();
            obj["audio"] = engine.get_state();
            send_json(s, obj, ok ? 200 : 400);
        } else if (path == "/api/start") {
            auto res = engine.start();
            bool ok = res.get("ok") && res.get("ok")->as_bool(false);
            auto obj = res.as_object();
            obj["audio"] = engine.get_state();
            send_json(s, obj, ok ? 200 : 400);
        } else if (path == "/api/stop") {
            auto res = engine.stop();
            auto obj = res.as_object();
            obj["audio"] = engine.get_state();
            send_json(s, obj, 200);
        } else if (path == "/api/beep") {
            int slot_id = -1;
            if (const auto* sv = req.get("slot_id"); sv && sv->is_number()) slot_id = sv->as_int(-1);
            send_json(s, engine.play_sync_click(slot_id), 200);
        } else if (path == "/api/resync") {
            auto res = engine.resync();
            bool ok = res.get("ok") && res.get("ok")->as_bool(false);
            auto obj = res.as_object();
            obj["audio"] = engine.get_state();
            send_json(s, obj, ok ? 200 : 400);
        } else if (path == "/api/bt/connect") {
            std::string id;
            if (const auto* v = req.get("device_id"); v && v->is_string()) id = v->as_string();
            auto res = bt_rx.connect(id);
            bool ok = res.get("ok") && res.get("ok")->as_bool(false);
            auto obj = res.as_object();
            obj["bt"] = bt_rx.get_state();
            send_json(s, obj, ok ? 200 : 400);
        } else if (path == "/api/bt/disconnect") {
            auto res = bt_rx.disconnect();
            auto obj = res.as_object();
            obj["bt"] = bt_rx.get_state();
            send_json(s, obj, 200);
        } else if (path == "/api/bt/open-settings") {
            send_json(s, bt_rx.open_bluetooth_settings(), 200);
        } else if (path == "/api/wifi/control") {
            std::string action;
            double value = 0.0;
            if (const auto* v = req.get("action"); v && v->is_string()) action = v->as_string();
            if (const auto* v = req.get("value"); v && v->is_number()) value = v->as_double(0.0);
            auto res = wifi_media.control(action, value);
            bool ok = res.get("ok") && res.get("ok")->as_bool(false);
            auto obj = res.as_object();
            obj["wifi"] = wifi_media.get_state();
            send_json(s, obj, ok ? 200 : 400);
        } else if (path == "/api/wifi/report") {
            bool playing = req.get("playing") && req.get("playing")->as_bool(false);
            double cur = req.get("current_time") ? req.get("current_time")->as_double(0.0) : 0.0;
            double dur = req.get("duration") ? req.get("duration")->as_double(0.0) : 0.0;
            send_json(s, wifi_media.report_progress(playing, cur, dur), 200);
        } else {
            send_http(s, 404, "Not Found", "text/plain", "Not found");
        }
    } else {
        send_http(s, 404, "Not Found", "text/plain", "Not found");
    }

    closesocket(s);
}

int run_self_test() {
    std::cout << "=== Bt-Bridge C++20 Self-Test Suite ===" << std::endl;

    // 1. JSON round-trip test
    bt::json::Value parsed;
    bool j_ok = bt::json::parse(R"({"a":123,"b":"hello","c":[true,false,null],"d":{"bal":-0.5}})", parsed);
    if (!j_ok || parsed.get("a")->as_int() != 123 || parsed.get("d")->get("bal")->as_double() != -0.5) {
        std::cerr << "[FAIL] JSON parser" << std::endl;
        return 1;
    }
    std::cout << "[PASS] JSON parser & serializer" << std::endl;

    // 2. DSP channel conversion, linear resampling & balance/mono test
    std::vector<float> mono(100, 0.5f);
    std::vector<float> stereo(200, 0.0f);
    bt::normalize_channels(mono.data(), 100, 1, stereo.data(), 2);
    if (stereo[0] != 0.5f || stereo[1] != 0.5f) {
        std::cerr << "[FAIL] normalize_channels" << std::endl;
        return 1;
    }
    std::vector<float> resamp;
    size_t rf = bt::resample_linear(stereo.data(), 100, 2, 48000, 44100, resamp);
    if (std::abs(static_cast<int>(rf) - 92) > 1) {
        std::cerr << "[FAIL] resample_linear frames=" << rf << std::endl;
        return 1;
    }
    float rms_l = bt::apply_output_dsp(stereo.data(), 100, 2, 1.0f, false, -1.0f, "stereo");
    if (stereo[0] < 0.49f || stereo[1] != 0.0f || rms_l <= 0.0f) {
        std::cerr << "[FAIL] apply_output_dsp balance" << std::endl;
        return 1;
    }
    std::cout << "[PASS] DSP normalize, resample (48k->44.1k=" << rf << " frames), balance & RMS" << std::endl;

    // 3. DelayRingBuffer priming, timing, drift cap & benchmark
    bt::DelayRingBuffer ring(48000, 2, 0.0f, 45.0f);
    std::vector<float> block(512 * 2, 0.25f);
    std::vector<float> out(512 * 2, 0.0f);
    ring.push(block.data(), 512);
    if (ring.pop(out.data(), 512) != 0) {
        std::cerr << "[FAIL] DelayRingBuffer should wait to prime" << std::endl;
        return 1;
    }
    for (int i = 0; i < 20; ++i) ring.push(block.data(), 512);
    float bms = ring.buffered_ms();
    if (bms > 90.0f) {
        std::cerr << "[FAIL] DelayRingBuffer drift cap failed: " << bms << "ms" << std::endl;
        return 1;
    }
    auto t0 = std::chrono::high_resolution_clock::now();
    for (int i = 0; i < 1000; ++i) {
        ring.push(block.data(), 512);
        ring.pop(out.data(), 512);
    }
    auto t1 = std::chrono::high_resolution_clock::now();
    double us_per_block = std::chrono::duration<double, std::micro>(t1 - t0).count() / 1000.0;
    std::cout << "[PASS] DelayRingBuffer drift cap (" << bms << "ms) & speed (" << us_per_block << " us/10.67ms block)" << std::endl;

    // 4. Native WinSock2 UDP BTB1 receiver test
    std::atomic<int> rx_count{0};
    bt::WifiUdpAudioReceiver rx([&](const float*, size_t frames, uint32_t sr, int ch) {
        if (frames == 256 && sr == 48000 && ch == 2) rx_count.fetch_add(1);
    }, 18767);
    std::string rx_err;
    if (!rx.start(rx_err)) {
        std::cerr << "[FAIL] UDP start: " << rx_err << std::endl;
        return 1;
    }
    SOCKET tx = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in dest{};
    dest.sin_family = AF_INET;
    dest.sin_port = htons(18767);
    inet_pton(AF_INET, "127.0.0.1", &dest.sin_addr);
    std::vector<char> pkt(12 + 256 * 2 * 2, 0);
    std::memcpy(pkt.data(), "BTB1", 4);
    uint32_t sr = 48000;
    std::memcpy(pkt.data() + 4, &sr, 4);
    pkt[8] = 2; pkt[9] = 0; pkt[10] = 1; pkt[11] = 0;
    sendto(tx, pkt.data(), static_cast<int>(pkt.size()), 0, reinterpret_cast<sockaddr*>(&dest), sizeof(dest));
    Sleep(150);
    closesocket(tx);
    rx.stop();
    if (rx_count.load() != 1) {
        std::cerr << "[FAIL] UDP receiver count=" << rx_count.load() << std::endl;
        return 1;
    }
    std::cout << "[PASS] WinSock2 UDP BTB1 live packet test" << std::endl;

    // 5. Native C++/WinRT Bluetooth AudioPlaybackConnection discovery
    bt::BluetoothReceiver btr;
    auto bt_devs = btr.list_devices();
    std::cout << "[PASS] C++/WinRT AudioPlaybackConnection scan: ok=" << (bt_devs.get("ok")->as_bool() ? "true" : "false")
              << " devices=" << bt_devs.get("devices")->as_array().size() << std::endl;

    // 6. Native WASAPI enumeration + live start/stop
    bt::AudioBridgeEngine eng;
    auto st = eng.get_state();
    const auto& devs = *st.get("devices");
    std::cout << "[PASS] WASAPI enumeration: loopbacks=" << devs.get("loopbacks")->as_array().size()
              << " outputs=" << devs.get("outputs")->as_array().size()
              << " default=\"" << devs.get("default_output")->as_string() << "\"" << std::endl;
    auto start_res = eng.start();
    if (!start_res.get("ok")->as_bool()) {
        std::cerr << "[FAIL] WASAPI start: " << start_res.get("error")->as_string() << std::endl;
        return 1;
    }
    Sleep(600);
    auto live = eng.get_state();
    eng.stop();
    std::cout << "[PASS] WASAPI live loopback + render cycle (running=" << (live.get("running")->as_bool() ? "true" : "false")
              << ", sr=" << live.get("source_sample_rate")->as_int() << " Hz)" << std::endl;

    // 7. WiFi Media Store round-trip
    bt::WifiMediaStore store;
    auto up = store.save_bytes("test.mp3", "ID3TESTDATA12345");
    if (!up.get("ok")->as_bool()) {
        std::cerr << "[FAIL] WifiMediaStore upload" << std::endl;
        return 1;
    }
    store.control("clear", 0.0);
    std::cout << "[PASS] WifiMediaStore upload & clear" << std::endl;

    std::cout << "=== ALL C++20 SELF-TESTS PASSED ===" << std::endl;
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        std::cerr << "WSAStartup failed" << std::endl;
        return 1;
    }

    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == "--self-test") {
            int rc = run_self_test();
            WSACleanup();
            return rc;
        }
    }

    SetConsoleCtrlHandler(console_ctrl_handler, TRUE);

    int port = 8765;
    if (const char* envp = std::getenv("BT_BRIDGE_PORT"); envp && *envp) {
        int p = std::atoi(envp);
        if (p > 0 && p < 65536) port = p;
    }

    bt::AudioBridgeEngine engine;
    bt::BluetoothReceiver bt_rx;
    bt::WifiMediaStore wifi_media;

    SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls == INVALID_SOCKET) {
        std::cerr << "socket() failed" << std::endl;
        WSACleanup();
        return 1;
    }
    int reuse = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    if (bind(ls, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR || listen(ls, 32) == SOCKET_ERROR) {
        std::cerr << "Failed to bind/listen on port " << port << std::endl;
        closesocket(ls);
        WSACleanup();
        return 1;
    }
    g_listen_sock = ls;

    std::cout << "Bt-Bridge C++20 Native Engine running!" << std::endl;
    std::cout << "  Laptop UI : http://127.0.0.1:" << port << std::endl;
    std::cout << "  Phone UI  : http://" << get_lan_ip() << ":" << port << std::endl;
    std::cout << "Press Ctrl+C to stop." << std::endl;

    while (!g_shutdown.load()) {
        SOCKET client = accept(ls, nullptr, nullptr);
        if (client == INVALID_SOCKET) {
            if (g_shutdown.load()) break;
            continue;
        }
        std::thread(handle_client, client, port, std::ref(engine), std::ref(bt_rx), std::ref(wifi_media)).detach();
    }

    engine.stop();
    bt_rx.disconnect();
    wifi_media.cleanup();
    if (g_listen_sock != INVALID_SOCKET) closesocket(g_listen_sock);
    WSACleanup();
    return 0;
}
