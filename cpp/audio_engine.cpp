#include "audio_engine.hpp"

#include <windows.h>
#include <initguid.h>
#include <audioclient.h>
#include <avrt.h>
#include <mmdeviceapi.h>
#include <mmreg.h>
#include <propsys.h>
#include <functiondiscoverykeys_devpkey.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace bt {
namespace {

double now_sec() {
    using clock = std::chrono::steady_clock;
    return std::chrono::duration<double>(clock::now().time_since_epoch()).count();
}

std::string wide_to_utf8(const wchar_t* ws) {
    if (!ws || !*ws) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
    if (len <= 1) return {};
    std::string out(static_cast<size_t>(len - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws, -1, out.data(), len, nullptr, nullptr);
    return out;
}

std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    if (len <= 1) return {};
    std::wstring out(static_cast<size_t>(len - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, out.data(), len);
    return out;
}

std::filesystem::path config_path() {
    wchar_t buf[MAX_PATH]{};
    DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (n > 0) {
        return std::filesystem::path(buf).parent_path() / "config.json";
    }
    return std::filesystem::current_path() / "config.json";
}

struct ComScope {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ~ComScope() {
        if (hr == S_OK || hr == S_FALSE) CoUninitialize();
    }
};

struct MmcssScope {
    HANDLE h = nullptr;
    explicit MmcssScope(const wchar_t* task_name) {
        DWORD task_idx = 0;
        h = AvSetMmThreadCharacteristicsW(task_name, &task_idx);
        if (h) AvSetMmThreadPriority(h, AVRT_PRIORITY_HIGH);
    }
    ~MmcssScope() {
        if (h) AvRevertMmThreadCharacteristics(h);
    }
};

std::string device_friendly_name(IMMDevice* dev) {
    IPropertyStore* store = nullptr;
    if (FAILED(dev->OpenPropertyStore(STGM_READ, &store)) || !store) return {};
    PROPVARIANT pv;
    PropVariantInit(&pv);
    std::string result;
    if (SUCCEEDED(store->GetValue(PKEY_Device_FriendlyName, &pv)) && pv.vt == VT_LPWSTR && pv.pwszVal) {
        result = wide_to_utf8(pv.pwszVal);
    }
    PropVariantClear(&pv);
    store->Release();
    return result;
}

std::string device_id_utf8(IMMDevice* dev) {
    LPWSTR wid = nullptr;
    if (FAILED(dev->GetId(&wid)) || !wid) return {};
    std::string id = wide_to_utf8(wid);
    CoTaskMemFree(wid);
    return id;
}

enum class SampleFmt { Float32, Pcm16, Pcm24, Pcm32, Unknown };

SampleFmt detect_sample_format(const WAVEFORMATEX* wf) {
    if (!wf) return SampleFmt::Unknown;
    if (wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT && wf->wBitsPerSample == 32) return SampleFmt::Float32;
    if (wf->wFormatTag == WAVE_FORMAT_PCM) {
        if (wf->wBitsPerSample == 16) return SampleFmt::Pcm16;
        if (wf->wBitsPerSample == 24) return SampleFmt::Pcm24;
        if (wf->wBitsPerSample == 32) return SampleFmt::Pcm32;
    }
    if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wf->cbSize >= 22) {
        const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wf);
        if (IsEqualGUID(ext->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) && wf->wBitsPerSample == 32)
            return SampleFmt::Float32;
        if (IsEqualGUID(ext->SubFormat, KSDATAFORMAT_SUBTYPE_PCM)) {
            if (wf->wBitsPerSample == 16) return SampleFmt::Pcm16;
            if (wf->wBitsPerSample == 24) return SampleFmt::Pcm24;
            if (wf->wBitsPerSample == 32) return SampleFmt::Pcm32;
        }
    }
    return SampleFmt::Unknown;
}

void decode_to_float(const BYTE* src, size_t samples, SampleFmt fmt, std::vector<float>& dst) {
    dst.resize(samples);
    switch (fmt) {
        case SampleFmt::Float32:
            std::memcpy(dst.data(), src, samples * sizeof(float));
            break;
        case SampleFmt::Pcm16: {
            const auto* p = reinterpret_cast<const int16_t*>(src);
            for (size_t i = 0; i < samples; ++i) dst[i] = static_cast<float>(p[i]) / 32768.0f;
            break;
        }
        case SampleFmt::Pcm24: {
            for (size_t i = 0; i < samples; ++i) {
                int32_t v = (static_cast<int32_t>(src[i * 3]) << 8) |
                            (static_cast<int32_t>(src[i * 3 + 1]) << 16) |
                            (static_cast<int32_t>(src[i * 3 + 2]) << 24);
                dst[i] = static_cast<float>(v) / 2147483648.0f;
            }
            break;
        }
        case SampleFmt::Pcm32: {
            const auto* p = reinterpret_cast<const int32_t*>(src);
            for (size_t i = 0; i < samples; ++i) dst[i] = static_cast<float>(p[i]) / 2147483648.0f;
            break;
        }
        default:
            std::fill(dst.begin(), dst.end(), 0.0f);
            break;
    }
}

void encode_from_float(const float* src, size_t samples, SampleFmt fmt, BYTE* dst) {
    switch (fmt) {
        case SampleFmt::Float32:
            std::memcpy(dst, src, samples * sizeof(float));
            break;
        case SampleFmt::Pcm16: {
            auto* p = reinterpret_cast<int16_t*>(dst);
            for (size_t i = 0; i < samples; ++i) {
                p[i] = static_cast<int16_t>(std::clamp(src[i], -1.0f, 1.0f) * 32767.0f);
            }
            break;
        }
        case SampleFmt::Pcm32: {
            auto* p = reinterpret_cast<int32_t*>(dst);
            for (size_t i = 0; i < samples; ++i) {
                p[i] = static_cast<int32_t>(std::clamp(src[i], -1.0f, 1.0f) * 2147483647.0f);
            }
            break;
        }
        default:
            std::memset(dst, 0, samples * sizeof(int16_t));
            break;
    }
}

bool get_endpoint_mix_info(IMMDevice* dev, uint32_t& sr_out, int& ch_out) {
    IAudioClient* client = nullptr;
    if (FAILED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&client))) || !client) {
        return false;
    }
    WAVEFORMATEX* wf = nullptr;
    bool ok = false;
    if (SUCCEEDED(client->GetMixFormat(&wf)) && wf) {
        sr_out = wf->nSamplesPerSec;
        ch_out = wf->nChannels;
        ok = true;
        CoTaskMemFree(wf);
    }
    client->Release();
    return ok;
}

IMMDevice* open_device_by_id(const std::string& id_utf8) {
    IMMDeviceEnumerator* enumerator = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&enumerator)))) {
        return nullptr;
    }
    IMMDevice* dev = nullptr;
    const std::wstring wid = utf8_to_wide(id_utf8);
    enumerator->GetDevice(wid.c_str(), &dev);
    enumerator->Release();
    return dev;
}

} // namespace

AudioBridgeEngine::AudioBridgeEngine()
    : wifi_rx_([this](const float* pcm, size_t frames, uint32_t sr, int ch) {
          if (!running_.load(std::memory_order_relaxed)) return;
          if (source_kind_ != "wifi") return;
          src_rate_.store(sr, std::memory_order_relaxed);
          double sum = 0.0;
          const size_t total = frames * static_cast<size_t>(ch);
          for (size_t i = 0; i < total; ++i) sum += static_cast<double>(pcm[i] * pcm[i]);
          const float rms = total ? static_cast<float>(std::sqrt(sum / static_cast<double>(total))) : 0.0f;
          const float prev = src_level_.load(std::memory_order_relaxed);
          src_level_.store(std::max(rms, prev * 0.78f), std::memory_order_relaxed);
          last_audio_sec_.store(now_sec(), std::memory_order_relaxed);
          push_to_workers(pcm, frames, sr, ch);
      }) {
    slots_ = {
        OutputSlotConfig{0, true, "", 1.0f, 0.0f, false, 0.0f, "stereo"},
        OutputSlotConfig{1, false, "", 1.0f, 0.0f, false, 0.0f, "stereo"},
    };
    load_config();
    refresh_devices();
}

AudioBridgeEngine::~AudioBridgeEngine() {
    stop();
}

std::string AudioBridgeEngine::strip_loopback_suffix(const std::string& s) const {
    static const std::string suffix = " [Loopback]";
    if (s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0) {
        return s.substr(0, s.size() - suffix.size());
    }
    return s;
}

void AudioBridgeEngine::load_config() {
    const auto p = config_path();
    std::ifstream ifs(p);
    if (!ifs) return;
    std::stringstream ss;
    ss << ifs.rdbuf();
    json::Value root;
    if (!json::parse(ss.str(), root) || !root.is_object()) return;

    if (const auto* sk = root.get("source_kind"); sk && sk->is_string()) {
        const auto& s = sk->as_string();
        if (s == "loopback" || s == "input" || s == "wifi") source_kind_ = s;
    }
    if (const auto* sn = root.get("source_name"); sn && sn->is_string()) {
        source_name_ = sn->as_string();
    }
    if (const auto* outs = root.get("outputs"); outs && outs->is_array()) {
        for (const auto& item : outs->as_array()) {
            const auto* idv = item.get("id");
            if (!idv) continue;
            int id = idv->as_int(-1);
            if (id < 0 || id >= static_cast<int>(slots_.size())) continue;
            auto& slot = slots_[static_cast<size_t>(id)];
            if (const auto* v = item.get("enabled")) slot.enabled = v->as_bool(slot.enabled);
            if (const auto* v = item.get("device_name"); v && v->is_string()) slot.device_name = v->as_string();
            if (const auto* v = item.get("volume")) slot.volume = std::clamp(static_cast<float>(v->as_double(1.0)), 0.0f, 1.5f);
            if (const auto* v = item.get("delay_ms")) slot.delay_ms = std::clamp(static_cast<float>(v->as_double(0.0)), 0.0f, 1000.0f);
            if (const auto* v = item.get("muted")) slot.muted = v->as_bool(false);
            if (const auto* v = item.get("balance")) slot.balance = std::clamp(static_cast<float>(v->as_double(0.0)), -1.0f, 1.0f);
            if (const auto* v = item.get("channel_mode"); v && v->is_string()) {
                const auto& m = v->as_string();
                if (m == "stereo" || m == "mono" || m == "left" || m == "right") slot.channel_mode = m;
            }
        }
    }
}

void AudioBridgeEngine::save_config() const {
    json::Array outs;
    for (const auto& s : slots_) {
        outs.push_back(json::Object{
            {"id", s.id},
            {"enabled", s.enabled},
            {"device_name", s.device_name},
            {"volume", static_cast<double>(s.volume)},
            {"delay_ms", static_cast<double>(s.delay_ms)},
            {"muted", s.muted},
            {"balance", static_cast<double>(s.balance)},
            {"channel_mode", s.channel_mode},
        });
    }
    json::Object root{
        {"source_kind", source_kind_},
        {"source_name", source_name_},
        {"outputs", std::move(outs)},
    };
    std::ofstream ofs(config_path());
    if (ofs) ofs << json::dump(root);
}

void AudioBridgeEngine::enumerate_devices_locked() {
    ComScope com;
    loopbacks_.clear();
    inputs_.clear();
    outputs_.clear();
    default_output_name_.clear();

    IMMDeviceEnumerator* enumerator = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&enumerator))) || !enumerator) {
        return;
    }

    std::string default_out_id;
    IMMDevice* def_dev = nullptr;
    if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eMultimedia, &def_dev)) && def_dev) {
        default_out_id = device_id_utf8(def_dev);
        default_output_name_ = device_friendly_name(def_dev);
        def_dev->Release();
    }

    auto collect = [&](EDataFlow flow, std::vector<DeviceEntry>& dst, bool also_loopback) {
        IMMDeviceCollection* col = nullptr;
        if (FAILED(enumerator->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &col)) || !col) return;
        UINT count = 0;
        col->GetCount(&count);
        for (UINT i = 0; i < count; ++i) {
            IMMDevice* dev = nullptr;
            if (FAILED(col->Item(i, &dev)) || !dev) continue;
            DeviceEntry e;
            e.index = static_cast<int>(i);
            e.id = device_id_utf8(dev);
            e.name = device_friendly_name(dev);
            e.base_name = e.name;
            e.is_default = (flow == eRender && e.id == default_out_id);
            get_endpoint_mix_info(dev, e.sample_rate, e.channels);
            e.channels = std::clamp(e.channels, 1, 2);
            dst.push_back(e);
            if (also_loopback) {
                DeviceEntry lb = e;
                lb.name = e.name + " [Loopback]";
                loopbacks_.push_back(std::move(lb));
            }
            dev->Release();
        }
        col->Release();
    };

    collect(eRender, outputs_, true);
    collect(eCapture, inputs_, false);
    enumerator->Release();

    auto sort_fn = [](const DeviceEntry& a, const DeviceEntry& b) {
        if (a.is_default != b.is_default) return a.is_default > b.is_default;
        return a.name < b.name;
    };
    std::sort(loopbacks_.begin(), loopbacks_.end(), sort_fn);
    std::sort(outputs_.begin(), outputs_.end(), sort_fn);
    std::sort(inputs_.begin(), inputs_.end(), sort_fn);
}

const DeviceEntry* AudioBridgeEngine::find_entry_locked(const std::vector<DeviceEntry>& list, const std::string& name) const {
    for (const auto& e : list) {
        if (e.name == name) return &e;
    }
    return nullptr;
}

json::Value AudioBridgeEngine::refresh_devices() {
    std::lock_guard<std::mutex> lock(mu_);
    if (running_.load()) {
        // Stop cleanly before refreshing active endpoints.
        capture_stop_.store(true);
        wifi_rx_.stop();
        running_.store(false);
        for (auto& w : workers_) w->stop_flag.store(true);
        if (capture_thread_.joinable()) capture_thread_.join();
        for (auto& w : workers_) {
            if (w->thread.joinable()) w->thread.join();
        }
        workers_.clear();
    }
    enumerate_devices_locked();

    if (source_kind_ == "loopback" && !find_entry_locked(loopbacks_, source_name_) && !loopbacks_.empty()) {
        source_name_ = loopbacks_.front().name;
    } else if (source_kind_ == "input" && !find_entry_locked(inputs_, source_name_)) {
        if (!inputs_.empty()) source_name_ = inputs_.front().name;
        else if (!loopbacks_.empty()) { source_kind_ = "loopback"; source_name_ = loopbacks_.front().name; }
    }

    const std::string src_base = strip_loopback_suffix(source_name_);
    for (auto& s : slots_) {
        if (!find_entry_locked(outputs_, s.device_name)) {
            std::vector<std::string> candidates;
            for (const auto& o : outputs_) {
                if (o.name != src_base) candidates.push_back(o.name);
            }
            if (s.id == 0 && !candidates.empty()) s.device_name = candidates[0];
            else if (s.id == 1 && candidates.size() > 1) s.device_name = candidates[1];
            else s.device_name.clear();
        }
    }
    save_config();

    json::Array lb_arr, in_arr, out_arr;
    auto to_json = [](const DeviceEntry& e) {
        return json::Object{
            {"index", e.index},
            {"name", e.name},
            {"base_name", e.base_name},
            {"channels", e.channels},
            {"sample_rate", e.sample_rate},
            {"is_default", e.is_default},
        };
    };
    for (const auto& e : loopbacks_) lb_arr.push_back(to_json(e));
    for (const auto& e : inputs_) in_arr.push_back(to_json(e));
    for (const auto& e : outputs_) out_arr.push_back(to_json(e));

    return json::Object{
        {"loopbacks", std::move(lb_arr)},
        {"inputs", std::move(in_arr)},
        {"outputs", std::move(out_arr)},
        {"default_output", default_output_name_},
    };
}

void AudioBridgeEngine::push_to_workers(const float* pcm, size_t frames, uint32_t src_rate, int src_ch) {
    std::vector<std::shared_ptr<OutputWorker>> snapshot;
    {
        std::lock_guard<std::mutex> lock(mu_);
        snapshot = workers_;
    }
    for (auto& w : snapshot) {
        if (w->stop_flag.load(std::memory_order_relaxed)) continue;
        std::lock_guard<std::mutex> plock(w->push_mu);
        w->tmp_norm.resize(frames * static_cast<size_t>(w->channels));
        normalize_channels(pcm, frames, src_ch, w->tmp_norm.data(), w->channels);
        const size_t out_frames = resample_linear(
            w->tmp_norm.data(), frames, w->channels, src_rate, w->sample_rate, w->tmp_resamp
        );
        w->buffer->push(w->tmp_resamp.data(), out_frames);
    }
}

void AudioBridgeEngine::capture_loop(std::string endpoint_id, bool is_loopback) {
    ComScope com;
    MmcssScope mmcss(L"Pro Audio");

    IMMDevice* dev = open_device_by_id(endpoint_id);
    if (!dev) return;

    IAudioClient* client = nullptr;
    if (FAILED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&client))) || !client) {
        dev->Release();
        return;
    }

    WAVEFORMATEX* wf = nullptr;
    if (FAILED(client->GetMixFormat(&wf)) || !wf) {
        client->Release();
        dev->Release();
        return;
    }

    const uint32_t src_rate = wf->nSamplesPerSec;
    const int src_ch = static_cast<int>(wf->nChannels);
    const SampleFmt fmt = detect_sample_format(wf);
    src_rate_.store(src_rate, std::memory_order_relaxed);

    const DWORD flags = is_loopback ? AUDCLNT_STREAMFLAGS_LOOPBACK : 0;
    const REFERENCE_TIME duration = 200000; // 20 ms
    if (FAILED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, duration, 0, wf, nullptr))) {
        CoTaskMemFree(wf);
        client->Release();
        dev->Release();
        return;
    }

    IAudioCaptureClient* cap = nullptr;
    if (FAILED(client->GetService(__uuidof(IAudioCaptureClient), reinterpret_cast<void**>(&cap))) || !cap) {
        CoTaskMemFree(wf);
        client->Release();
        dev->Release();
        return;
    }

    std::vector<float> float_buf;
    std::vector<float> stereo_buf;
    client->Start();

    while (!capture_stop_.load(std::memory_order_relaxed)) {
        UINT32 packet_len = 0;
        if (FAILED(cap->GetNextPacketSize(&packet_len))) break;
        if (packet_len == 0) {
            Sleep(2);
            continue;
        }
        while (packet_len > 0 && !capture_stop_.load(std::memory_order_relaxed)) {
            BYTE* data = nullptr;
            UINT32 frames = 0;
            DWORD buf_flags = 0;
            if (FAILED(cap->GetBuffer(&data, &frames, &buf_flags, nullptr, nullptr))) break;
            if (frames > 0) {
                const size_t total_samples = static_cast<size_t>(frames) * static_cast<size_t>(src_ch);
                if (buf_flags & AUDCLNT_BUFFERFLAGS_SILENT) {
                    float_buf.assign(total_samples, 0.0f);
                } else {
                    decode_to_float(data, total_samples, fmt, float_buf);
                }
                const int out_ch = std::clamp(src_ch, 1, 2);
                stereo_buf.resize(static_cast<size_t>(frames) * static_cast<size_t>(out_ch));
                normalize_channels(float_buf.data(), frames, src_ch, stereo_buf.data(), out_ch);

                double sum = 0.0;
                for (float s : stereo_buf) sum += static_cast<double>(s * s);
                const float rms = stereo_buf.empty() ? 0.0f : static_cast<float>(std::sqrt(sum / static_cast<double>(stereo_buf.size())));
                const float prev = src_level_.load(std::memory_order_relaxed);
                src_level_.store(std::max(rms, prev * 0.78f), std::memory_order_relaxed);
                last_audio_sec_.store(now_sec(), std::memory_order_relaxed);

                push_to_workers(stereo_buf.data(), frames, src_rate, out_ch);
            }
            cap->ReleaseBuffer(frames);
            if (FAILED(cap->GetNextPacketSize(&packet_len))) {
                packet_len = 0;
                break;
            }
        }
    }

    client->Stop();
    cap->Release();
    CoTaskMemFree(wf);
    client->Release();
    dev->Release();
}

void AudioBridgeEngine::render_loop(std::shared_ptr<OutputWorker> w) {
    ComScope com;
    MmcssScope mmcss(L"Pro Audio");

    IMMDevice* dev = open_device_by_id(w->device_id);
    if (!dev) return;

    IAudioClient* client = nullptr;
    if (FAILED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&client))) || !client) {
        dev->Release();
        return;
    }

    WAVEFORMATEX* wf = nullptr;
    if (FAILED(client->GetMixFormat(&wf)) || !wf) {
        client->Release();
        dev->Release();
        return;
    }

    const int dev_ch = static_cast<int>(wf->nChannels);
    const SampleFmt fmt = detect_sample_format(wf);
    const REFERENCE_TIME duration = 300000; // 30 ms shared buffer
    if (FAILED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, duration, 0, wf, nullptr))) {
        CoTaskMemFree(wf);
        client->Release();
        dev->Release();
        return;
    }

    UINT32 buf_frames = 0;
    client->GetBufferSize(&buf_frames);

    IAudioRenderClient* ren = nullptr;
    if (FAILED(client->GetService(__uuidof(IAudioRenderClient), reinterpret_cast<void**>(&ren))) || !ren) {
        CoTaskMemFree(wf);
        client->Release();
        dev->Release();
        return;
    }

    std::vector<float> pull_buf;
    std::vector<float> dev_buf;
    w->active.store(true, std::memory_order_relaxed);
    client->Start();

    while (!w->stop_flag.load(std::memory_order_relaxed)) {
        UINT32 padding = 0;
        if (FAILED(client->GetCurrentPadding(&padding))) break;
        const UINT32 avail = (padding < buf_frames) ? (buf_frames - padding) : 0;
        if (avail == 0) {
            Sleep(2);
            continue;
        }
        BYTE* dst = nullptr;
        if (FAILED(ren->GetBuffer(avail, &dst))) break;

        pull_buf.resize(static_cast<size_t>(avail) * static_cast<size_t>(w->channels));
        w->buffer->pop(pull_buf.data(), avail);

        std::string mode;
        {
            std::lock_guard<std::mutex> mlock(w->mode_mu);
            mode = w->channel_mode;
        }
        const float rms = apply_output_dsp(
            pull_buf.data(),
            avail,
            w->channels,
            w->volume.load(std::memory_order_relaxed),
            w->muted.load(std::memory_order_relaxed),
            w->balance.load(std::memory_order_relaxed),
            mode
        );
        const float prev = w->level.load(std::memory_order_relaxed);
        w->level.store(std::max(rms, prev * 0.78f), std::memory_order_relaxed);

        if (dev_ch == w->channels) {
            encode_from_float(pull_buf.data(), pull_buf.size(), fmt, dst);
        } else {
            dev_buf.resize(static_cast<size_t>(avail) * static_cast<size_t>(dev_ch));
            normalize_channels(pull_buf.data(), avail, w->channels, dev_buf.data(), dev_ch);
            encode_from_float(dev_buf.data(), dev_buf.size(), fmt, dst);
        }
        ren->ReleaseBuffer(avail, 0);
    }

    w->active.store(false, std::memory_order_relaxed);
    client->Stop();
    ren->Release();
    CoTaskMemFree(wf);
    client->Release();
    dev->Release();
}

json::Value AudioBridgeEngine::start() {
    stop();
    std::lock_guard<std::mutex> lock(mu_);
    error_.clear();

    std::vector<OutputSlotConfig> enabled;
    for (const auto& s : slots_) {
        if (s.enabled && !s.device_name.empty()) enabled.push_back(s);
    }
    if (enabled.empty()) {
        error_ = "Enable at least one output earbud before starting the bridge.";
        return json::Object{{"ok", false}, {"error", error_}};
    }

    std::string src_id;
    bool is_loopback = (source_kind_ == "loopback");
    if (source_kind_ != "wifi") {
        const auto* src_entry = is_loopback
            ? find_entry_locked(loopbacks_, source_name_)
            : find_entry_locked(inputs_, source_name_);
        if (!src_entry) {
            error_ = "Source device not found: " + source_name_ + ". Click Refresh Devices.";
            return json::Object{{"ok", false}, {"error", error_}};
        }
        src_id = src_entry->id;
        src_rate_.store(src_entry->sample_rate, std::memory_order_relaxed);
    }

    workers_.clear();
    for (const auto& s : enabled) {
        const auto* out_entry = find_entry_locked(outputs_, s.device_name);
        if (!out_entry) {
            error_ = "Output device not found: " + s.device_name + ". Turn it on & Refresh Devices.";
            workers_.clear();
            return json::Object{{"ok", false}, {"error", error_}};
        }
        auto w = std::make_shared<OutputWorker>();
        w->slot = s;
        w->device_id = out_entry->id;
        w->sample_rate = out_entry->sample_rate;
        w->channels = std::clamp(out_entry->channels, 1, 2);
        w->volume.store(s.volume);
        w->muted.store(s.muted);
        w->balance.store(s.balance);
        w->channel_mode = s.channel_mode;
        w->buffer = std::make_unique<DelayRingBuffer>(w->sample_rate, w->channels, s.delay_ms);
        workers_.push_back(std::move(w));
    }

    running_.store(true);
    capture_stop_.store(false);
    for (auto& w : workers_) {
        w->thread = std::thread(&AudioBridgeEngine::render_loop, this, w);
    }

    if (source_kind_ == "wifi") {
        std::string rx_err;
        if (!wifi_rx_.start(rx_err)) {
            error_ = "Could not start Wi-Fi UDP audio receiver on port 8766: " + rx_err;
            running_.store(false);
            for (auto& w : workers_) {
                w->stop_flag.store(true);
                if (w->thread.joinable()) w->thread.join();
            }
            workers_.clear();
            return json::Object{{"ok", false}, {"error", error_}};
        }
    } else {
        capture_thread_ = std::thread(&AudioBridgeEngine::capture_loop, this, src_id, is_loopback);
    }

    save_config();
    return json::Object{{"ok", true}};
}

json::Value AudioBridgeEngine::stop() {
    std::vector<std::shared_ptr<OutputWorker>> to_join;
    std::thread cap_to_join;
    {
        std::lock_guard<std::mutex> lock(mu_);
        running_.store(false);
        capture_stop_.store(true);
        wifi_rx_.stop();
        to_join = std::move(workers_);
        workers_.clear();
        for (auto& w : to_join) w->stop_flag.store(true);
        cap_to_join = std::move(capture_thread_);
    }
    if (cap_to_join.joinable()) cap_to_join.join();
    for (auto& w : to_join) {
        if (w->thread.joinable()) w->thread.join();
    }
    src_level_.store(0.0f);
    return json::Object{{"ok", true}};
}

json::Value AudioBridgeEngine::update_config(const json::Value& payload) {
    bool restart_needed = false;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (const auto* sk = payload.get("source_kind"); sk && sk->is_string()) {
            const auto& k = sk->as_string();
            if ((k == "loopback" || k == "input" || k == "wifi") && k != source_kind_) {
                source_kind_ = k;
                restart_needed = true;
            }
        }
        if (const auto* sn = payload.get("source_name"); sn && sn->is_string()) {
            if (sn->as_string() != source_name_) {
                source_name_ = sn->as_string();
                restart_needed = true;
            }
        }
        if (const auto* outs = payload.get("outputs"); outs && outs->is_array()) {
            for (const auto& item : outs->as_array()) {
                const auto* idv = item.get("id");
                if (!idv) continue;
                int id = idv->as_int(-1);
                if (id < 0 || id >= static_cast<int>(slots_.size())) continue;
                auto& s = slots_[static_cast<size_t>(id)];
                if (const auto* v = item.get("enabled"); v && v->as_bool(s.enabled) != s.enabled) {
                    s.enabled = v->as_bool(s.enabled);
                    restart_needed = true;
                }
                if (const auto* v = item.get("device_name"); v && v->is_string() && v->as_string() != s.device_name) {
                    s.device_name = v->as_string();
                    restart_needed = true;
                }
                if (const auto* v = item.get("volume")) s.volume = std::clamp(static_cast<float>(v->as_double(1.0)), 0.0f, 1.5f);
                if (const auto* v = item.get("delay_ms")) s.delay_ms = std::clamp(static_cast<float>(v->as_double(0.0)), 0.0f, 1000.0f);
                if (const auto* v = item.get("muted")) s.muted = v->as_bool(false);
                if (const auto* v = item.get("balance")) s.balance = std::clamp(static_cast<float>(v->as_double(0.0)), -1.0f, 1.0f);
                if (const auto* v = item.get("channel_mode"); v && v->is_string()) {
                    const auto& m = v->as_string();
                    if (m == "stereo" || m == "mono" || m == "left" || m == "right") s.channel_mode = m;
                }

                for (auto& w : workers_) {
                    if (w->slot.id == id) {
                        w->volume.store(s.volume, std::memory_order_relaxed);
                        w->muted.store(s.muted, std::memory_order_relaxed);
                        w->balance.store(s.balance, std::memory_order_relaxed);
                        w->buffer->set_delay_ms(s.delay_ms);
                        std::lock_guard<std::mutex> mlock(w->mode_mu);
                        w->channel_mode = s.channel_mode;
                    }
                }
            }
        }
        save_config();
    }
    if (restart_needed && running_.load()) return start();
    return json::Object{{"ok", true}};
}

json::Value AudioBridgeEngine::resync() {
    std::lock_guard<std::mutex> lock(mu_);
    if (!running_.load()) {
        return json::Object{{"ok", false}, {"error", "Start the bridge first to resync."}};
    }
    for (auto& w : workers_) w->buffer->clear();
    return json::Object{{"ok", true}};
}

json::Value AudioBridgeEngine::play_sync_click(int slot_id) {
    std::vector<std::shared_ptr<OutputWorker>> snapshot;
    std::string src_base;
    std::string src_id;
    std::string src_kind;
    {
        std::lock_guard<std::mutex> lock(mu_);
        snapshot = workers_;
        src_kind = source_kind_;
        src_base = strip_loopback_suffix(source_name_);
        if (src_kind == "loopback") {
            if (const auto* e = find_entry_locked(outputs_, src_base)) src_id = e->id;
        }
    }

    std::thread([snapshot, src_id, src_kind, slot_id]() {
        if (slot_id >= 0) {
            for (const auto& w : snapshot) {
                if (w->slot.id == slot_id) {
                    const float pitch = (slot_id == 0) ? 0.85f : 1.25f;
                    auto pcm = build_double_click(w->sample_rate, w->channels, pitch);
                    std::lock_guard<std::mutex> plock(w->push_mu);
                    w->buffer->push(pcm.data(), pcm.size() / static_cast<size_t>(w->channels));
                    return;
                }
            }
            return;
        }

        if (src_kind == "loopback" && !src_id.empty()) {
            ComScope com;
            IMMDevice* dev = open_device_by_id(src_id);
            if (dev) {
                IAudioClient* client = nullptr;
                WAVEFORMATEX* wf = nullptr;
                if (SUCCEEDED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&client))) &&
                    SUCCEEDED(client->GetMixFormat(&wf)) && wf &&
                    SUCCEEDED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 500000, 0, wf, nullptr))) {
                    IAudioRenderClient* ren = nullptr;
                    if (SUCCEEDED(client->GetService(__uuidof(IAudioRenderClient), reinterpret_cast<void**>(&ren))) && ren) {
                        const uint32_t sr = wf->nSamplesPerSec;
                        const int ch = static_cast<int>(wf->nChannels);
                        const SampleFmt fmt = detect_sample_format(wf);
                        UINT32 buf_frames = 0;
                        client->GetBufferSize(&buf_frames);
                        auto pcm = build_double_click(sr, ch, 1.0f);
                        const size_t total_frames = pcm.size() / static_cast<size_t>(ch);
                        size_t offset = 0;
                        client->Start();
                        while (offset < total_frames) {
                            UINT32 pad = 0;
                            if (FAILED(client->GetCurrentPadding(&pad))) break;
                            UINT32 avail = (pad < buf_frames) ? (buf_frames - pad) : 0;
                            if (avail == 0) { Sleep(5); continue; }
                            UINT32 chunk = static_cast<UINT32>(std::min<size_t>(avail, total_frames - offset));
                            BYTE* dst = nullptr;
                            if (FAILED(ren->GetBuffer(chunk, &dst))) break;
                            encode_from_float(pcm.data() + offset * static_cast<size_t>(ch),
                                              static_cast<size_t>(chunk) * static_cast<size_t>(ch), fmt, dst);
                            ren->ReleaseBuffer(chunk, 0);
                            offset += chunk;
                        }
                        Sleep(60);
                        client->Stop();
                        ren->Release();
                    }
                    CoTaskMemFree(wf);
                }
                if (client) client->Release();
                dev->Release();
                return;
            }
        }

        for (const auto& w : snapshot) {
            auto pcm = build_double_click(w->sample_rate, w->channels, 1.0f);
            std::lock_guard<std::mutex> plock(w->push_mu);
            w->buffer->push(pcm.data(), pcm.size() / static_cast<size_t>(w->channels));
        }
    }).detach();

    return json::Object{{"ok", true}};
}

json::Value AudioBridgeEngine::get_state() const {
    std::lock_guard<std::mutex> lock(mu_);
    if (running_.load() && (now_sec() - last_audio_sec_.load()) > 0.15) {
        src_level_.store(src_level_.load() * 0.72f);
    }

    const std::string src_base = (source_kind_ == "loopback") ? strip_loopback_suffix(source_name_) : "";
    json::Array outs_state;
    for (const auto& s : slots_) {
        std::shared_ptr<OutputWorker> w;
        for (const auto& cand : workers_) {
            if (cand->slot.id == s.id) { w = cand; break; }
        }
        outs_state.push_back(json::Object{
            {"id", s.id},
            {"enabled", s.enabled},
            {"device_name", s.device_name},
            {"volume", static_cast<double>(s.volume)},
            {"delay_ms", static_cast<double>(s.delay_ms)},
            {"muted", s.muted},
            {"balance", static_cast<double>(s.balance)},
            {"channel_mode", s.channel_mode},
            {"level", w ? static_cast<double>(std::min(1.0f, w->level.load() * 2.2f)) : 0.0},
            {"buffered_ms", w ? static_cast<double>(w->buffer->buffered_ms()) : 0.0},
            {"sample_rate", w ? w->sample_rate : 0u},
            {"active", w ? (w->active.load() && running_.load()) : false},
            {"same_as_source", !src_base.empty() && s.device_name == src_base},
        });
    }

    auto to_json = [](const DeviceEntry& e) {
        return json::Object{
            {"index", e.index},
            {"name", e.name},
            {"base_name", e.base_name},
            {"channels", e.channels},
            {"sample_rate", e.sample_rate},
            {"is_default", e.is_default},
        };
    };
    json::Array lb_arr, in_arr, out_arr;
    for (const auto& e : loopbacks_) lb_arr.push_back(to_json(e));
    for (const auto& e : inputs_) in_arr.push_back(to_json(e));
    for (const auto& e : outputs_) out_arr.push_back(to_json(e));

    return json::Object{
        {"running", running_.load()},
        {"error", error_.empty() ? json::Value(nullptr) : json::Value(error_)},
        {"source_name", source_name_},
        {"source_kind", source_kind_},
        {"source_level", static_cast<double>(std::min(1.0f, src_level_.load() * 2.2f))},
        {"source_sample_rate", running_.load() ? src_rate_.load() : 0u},
        {"wifi_rx", wifi_rx_.get_state()},
        {"outputs", std::move(outs_state)},
        {"devices", json::Object{
            {"loopbacks", std::move(lb_arr)},
            {"inputs", std::move(in_arr)},
            {"outputs", std::move(out_arr)},
            {"default_output", default_output_name_},
        }},
    };
}

} // namespace bt
