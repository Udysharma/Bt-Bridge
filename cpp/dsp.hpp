#pragma once

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace bt {

inline void normalize_channels(
    const float* in,
    size_t frames,
    int src_ch,
    float* out,
    int dst_ch
) {
    if (frames == 0 || src_ch <= 0 || dst_ch <= 0) return;
    if (src_ch == dst_ch) {
        std::copy(in, in + frames * static_cast<size_t>(src_ch), out);
        return;
    }
    for (size_t i = 0; i < frames; ++i) {
        const float* src = in + i * static_cast<size_t>(src_ch);
        float* dst = out + i * static_cast<size_t>(dst_ch);
        if (src_ch == 1 && dst_ch == 2) {
            dst[0] = src[0];
            dst[1] = src[0];
        } else if (src_ch >= 2 && dst_ch == 1) {
            dst[0] = 0.5f * (src[0] + src[1]);
        } else {
            for (int c = 0; c < dst_ch; ++c) {
                dst[c] = (c < src_ch) ? src[c] : 0.0f;
            }
        }
    }
}

inline size_t resample_linear(
    const float* in,
    size_t in_frames,
    int channels,
    uint32_t src_rate,
    uint32_t dst_rate,
    std::vector<float>& out
) {
    if (in_frames == 0 || channels <= 0) {
        out.clear();
        return 0;
    }
    if (src_rate == dst_rate || src_rate == 0 || dst_rate == 0) {
        out.assign(in, in + in_frames * static_cast<size_t>(channels));
        return in_frames;
    }
    const size_t out_frames = std::max<size_t>(
        1,
        static_cast<size_t>(std::llround(static_cast<double>(in_frames) * dst_rate / src_rate))
    );
    out.resize(out_frames * static_cast<size_t>(channels));
    if (in_frames == 1) {
        for (size_t i = 0; i < out_frames; ++i) {
            for (int c = 0; c < channels; ++c) {
                out[i * static_cast<size_t>(channels) + c] = in[c];
            }
        }
        return out_frames;
    }
    const double step = static_cast<double>(in_frames) / static_cast<double>(out_frames);
    for (size_t i = 0; i < out_frames; ++i) {
        const double pos = static_cast<double>(i) * step;
        const size_t idx = std::min(static_cast<size_t>(pos), in_frames - 1);
        const size_t next = std::min(idx + 1, in_frames - 1);
        const float frac = static_cast<float>(pos - static_cast<double>(idx));
        for (int c = 0; c < channels; ++c) {
            const float a = in[idx * static_cast<size_t>(channels) + c];
            const float b = in[next * static_cast<size_t>(channels) + c];
            out[i * static_cast<size_t>(channels) + c] = a + (b - a) * frac;
        }
    }
    return out_frames;
}

class DelayRingBuffer {
public:
    DelayRingBuffer(uint32_t sample_rate, int channels, float delay_ms = 0.0f, float jitter_ms = 45.0f)
        : sample_rate_(std::max<uint32_t>(8000, sample_rate)),
          channels_(std::clamp(channels, 1, 2)),
          delay_ms_(std::clamp(delay_ms, 0.0f, 1000.0f)),
          jitter_ms_(std::max(25.0f, jitter_ms)),
          capacity_frames_(static_cast<size_t>(sample_rate_) * 2), // 2 seconds preallocated (zero hot-path allocs)
          data_(capacity_frames_ * static_cast<size_t>(channels_), 0.0f),
          fade_len_(std::max<size_t>(16, static_cast<size_t>(sample_rate_ * 0.004f))) {}

    void set_delay_ms(float ms) {
        delay_ms_.store(std::clamp(ms, 0.0f, 1000.0f), std::memory_order_relaxed);
    }

    float delay_ms() const {
        return delay_ms_.load(std::memory_order_relaxed);
    }

    void clear() {
        std::lock_guard<std::mutex> lock(mu_);
        read_pos_ = 0;
        write_pos_ = 0;
        buffered_ = 0;
        primed_ = false;
    }

    float buffered_ms() const {
        std::lock_guard<std::mutex> lock(mu_);
        return (static_cast<float>(buffered_) / static_cast<float>(sample_rate_)) * 1000.0f;
    }

    void push(const float* pcm, size_t frames) {
        if (!pcm || frames == 0) return;
        std::lock_guard<std::mutex> lock(mu_);
        if (frames >= capacity_frames_) {
            pcm += (frames - capacity_frames_ + 1) * static_cast<size_t>(channels_);
            frames = capacity_frames_ - 1;
        }
        // Make room if circular buffer would wrap over unread audio.
        if (buffered_ + frames > capacity_frames_) {
            drop_locked((buffered_ + frames) - capacity_frames_);
        }
        for (size_t i = 0; i < frames; ++i) {
            const size_t dst = write_pos_ * static_cast<size_t>(channels_);
            const size_t src = i * static_cast<size_t>(channels_);
            for (int c = 0; c < channels_; ++c) {
                data_[dst + c] = pcm[src + c];
            }
            if (++write_pos_ == capacity_frames_) write_pos_ = 0;
        }
        buffered_ += frames;

        // Drift cap: keeps two Bluetooth earbuds tightly locked even if hardware clocks skew.
        const size_t target = target_frames_locked();
        const size_t max_frames = target + static_cast<size_t>(sample_rate_ * 0.040f);
        if (buffered_ > max_frames) {
            drop_locked(buffered_ - target);
        }
    }

    size_t pop(float* out, size_t n_frames) {
        const size_t total = n_frames * static_cast<size_t>(channels_);
        std::fill(out, out + total, 0.0f);

        std::lock_guard<std::mutex> lock(mu_);
        const size_t target = target_frames_locked();
        if (!primed_) {
            if (buffered_ < target) return 0;
            primed_ = true;
        }

        // Smoothly pull down if delay slider was lowered.
        if (buffered_ > target + static_cast<size_t>(sample_rate_ * 0.030f)) {
            const size_t trim = std::min(buffered_ - target, std::max<size_t>(64, n_frames));
            drop_locked(trim);
        }

        if (buffered_ == 0) {
            primed_ = false;
            return 0;
        }

        const size_t take = std::min(n_frames, buffered_);
        for (size_t i = 0; i < take; ++i) {
            const size_t src = read_pos_ * static_cast<size_t>(channels_);
            const size_t dst = i * static_cast<size_t>(channels_);
            for (int c = 0; c < channels_; ++c) {
                out[dst + c] = data_[src + c];
            }
            if (++read_pos_ == capacity_frames_) read_pos_ = 0;
        }
        buffered_ -= take;

        if (take < n_frames) {
            const size_t fade = std::min(take, fade_len_);
            for (size_t i = 0; i < fade; ++i) {
                const float g = static_cast<float>(fade - 1 - i) / static_cast<float>(fade);
                const size_t dst = (take - fade + i) * static_cast<size_t>(channels_);
                for (int c = 0; c < channels_; ++c) out[dst + c] *= g;
            }
            primed_ = false;
        }
        return take;
    }

private:
    size_t target_frames_locked() const {
        const float ms = delay_ms_.load(std::memory_order_relaxed) + jitter_ms_;
        const size_t frames = static_cast<size_t>(static_cast<double>(sample_rate_) * ms / 1000.0);
        return std::min(frames, capacity_frames_ - 1);
    }

    void drop_locked(size_t count) {
        const size_t actual = std::min(count, buffered_);
        read_pos_ = (read_pos_ + actual) % capacity_frames_;
        buffered_ -= actual;
    }

    uint32_t sample_rate_;
    int channels_;
    std::atomic<float> delay_ms_;
    float jitter_ms_;
    size_t capacity_frames_;
    std::vector<float> data_;
    size_t fade_len_;
    mutable std::mutex mu_;
    size_t read_pos_ = 0;
    size_t write_pos_ = 0;
    size_t buffered_ = 0;
    bool primed_ = false;
};

inline float apply_output_dsp(
    float* pcm,
    size_t frames,
    int channels,
    float volume,
    bool muted,
    float balance,
    const std::string& channel_mode
) {
    const size_t total = frames * static_cast<size_t>(channels);
    if (muted || volume <= 0.0001f || total == 0) {
        std::fill(pcm, pcm + total, 0.0f);
        return 0.0f;
    }
    const float bal = std::clamp(balance, -1.0f, 1.0f);
    const float gain_l = (bal <= 0.0f) ? 1.0f : std::max(0.0f, 1.0f - bal);
    const float gain_r = (bal >= 0.0f) ? 1.0f : std::max(0.0f, 1.0f + bal);

    double sum_sq = 0.0;
    if (channels == 2) {
        for (size_t i = 0; i < frames; ++i) {
            float l = pcm[i * 2];
            float r = pcm[i * 2 + 1];
            if (channel_mode == "mono") {
                const float m = 0.5f * (l + r);
                l = m;
                r = m;
            } else if (channel_mode == "left") {
                r = 0.0f;
            } else if (channel_mode == "right") {
                l = 0.0f;
            }
            l = std::clamp(l * gain_l * volume, -1.0f, 1.0f);
            r = std::clamp(r * gain_r * volume, -1.0f, 1.0f);
            pcm[i * 2] = l;
            pcm[i * 2 + 1] = r;
            sum_sq += static_cast<double>(l * l + r * r);
        }
    } else {
        for (size_t i = 0; i < total; ++i) {
            const float s = std::clamp(pcm[i] * volume, -1.0f, 1.0f);
            pcm[i] = s;
            sum_sq += static_cast<double>(s * s);
        }
    }
    return static_cast<float>(std::sqrt(sum_sq / static_cast<double>(total)));
}

inline std::vector<float> build_double_click(uint32_t sample_rate, int channels, float pitch_shift = 1.0f) {
    const float dur = 0.45f;
    const size_t n = static_cast<size_t>(sample_rate * dur);
    std::vector<float> out(n * static_cast<size_t>(channels), 0.0f);
    constexpr float kTwoPi = 6.28318530718f;
    const float bursts[2][2] = {{0.02f, 1000.0f * pitch_shift}, {0.20f, 1500.0f * pitch_shift}};
    for (size_t i = 0; i < n; ++i) {
        const float t = static_cast<float>(i) / static_cast<float>(sample_rate);
        float s = 0.0f;
        for (const auto& b : bursts) {
            const float start = b[0];
            const float freq = b[1];
            if (t >= start && t < start + 0.045f) {
                const float dt = t - start;
                const float env = std::exp(-dt * 95.0f) * std::min(1.0f, dt * 800.0f);
                s += 0.65f * std::sin(kTwoPi * freq * dt) * env;
            }
        }
        s = std::clamp(s, -1.0f, 1.0f);
        for (int c = 0; c < channels; ++c) out[i * static_cast<size_t>(channels) + c] = s;
    }
    return out;
}

} // namespace bt
