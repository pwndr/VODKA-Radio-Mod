#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace vradio {

// Lock-free Single-Producer Single-Consumer stereo f32 ring buffer.
// CapacityFrames MUST be a power of two.
template <size_t CapacityFrames = 32768>
class SpscAudioRing {
    static_assert((CapacityFrames & (CapacityFrames - 1)) == 0,
                  "CapacityFrames must be a power of two");
    static constexpr size_t kMask = CapacityFrames - 1;

public:
    SpscAudioRing() = default;

    static constexpr size_t capacity_frames() noexcept { return CapacityFrames; }

    size_t available_read() const noexcept {
        const size_t w = write_idx_.load(std::memory_order_acquire);
        const size_t r = read_idx_.load(std::memory_order_relaxed);
        return w - r;
    }

    size_t available_write() const noexcept {
        const size_t w = write_idx_.load(std::memory_order_relaxed);
        const size_t r = read_idx_.load(std::memory_order_acquire);
        return CapacityFrames - (w - r);
    }

    // Producer-only: pushes up to `frames` interleaved stereo floats (2 * frames).
    size_t push(const float* interleaved_stereo, size_t frames) noexcept {
        if (!interleaved_stereo || frames == 0) return 0;
        const size_t w = write_idx_.load(std::memory_order_relaxed);
        const size_t r = read_idx_.load(std::memory_order_acquire);
        const size_t free_frames = CapacityFrames - (w - r);
        const size_t n = std::min(frames, free_frames);
        for (size_t i = 0; i < n; ++i) {
            const size_t slot = (w + i) & kMask;
            float l = interleaved_stereo[i * 2];
            float rch = interleaved_stereo[i * 2 + 1];
            if (!std::isfinite(l)) l = 0.0f;
            if (!std::isfinite(rch)) rch = 0.0f;
            buf_[slot * 2] = std::clamp(l, -2.0f, 2.0f);
            buf_[slot * 2 + 1] = std::clamp(rch, -2.0f, 2.0f);
        }
        write_idx_.store(w + n, std::memory_order_release);
        return n;
    }

    // Consumer-only: pops up to `frames` interleaved stereo floats.
    size_t pop(float* out_interleaved_stereo, size_t frames) noexcept {
        if (!out_interleaved_stereo || frames == 0) return 0;
        const size_t w = write_idx_.load(std::memory_order_acquire);
        const size_t r = read_idx_.load(std::memory_order_relaxed);
        const size_t avail = w - r;
        const size_t n = std::min(frames, avail);
        for (size_t i = 0; i < n; ++i) {
            const size_t slot = (r + i) & kMask;
            out_interleaved_stereo[i * 2] = buf_[slot * 2];
            out_interleaved_stereo[i * 2 + 1] = buf_[slot * 2 + 1];
        }
        read_idx_.store(r + n, std::memory_order_release);
        if (n < frames) {
            underruns_.fetch_add(1, std::memory_order_relaxed);
        }
        return n;
    }

    // Consumer-side flush (or when producer is stopped).
    void clear() noexcept {
        const size_t w = write_idx_.load(std::memory_order_acquire);
        read_idx_.store(w, std::memory_order_release);
    }

    uint64_t underrun_count() const noexcept {
        return underruns_.load(std::memory_order_relaxed);
    }

    void reset_underruns() noexcept {
        underruns_.store(0, std::memory_order_relaxed);
    }

private:
    alignas(64) std::atomic<size_t> write_idx_{0};
    alignas(64) std::atomic<size_t> read_idx_{0};
    alignas(64) std::atomic<uint64_t> underruns_{0};
    std::array<float, CapacityFrames * 2> buf_{};
};

// Linear smooth gain ramp to eliminate audio clicks on play/pause/skip/volume changes.
class GainRamp {
public:
    explicit GainRamp(uint32_t sample_rate = 48000, float ramp_ms = 15.0f) noexcept {
        set_sample_rate(sample_rate, ramp_ms);
    }

    void set_sample_rate(uint32_t sample_rate, float ramp_ms = 15.0f) noexcept {
        const float samples = std::max(1.0f, (static_cast<float>(sample_rate) * ramp_ms) / 1000.0f);
        step_ = 1.0f / samples;
    }

    void set_target(float target) noexcept {
        target_ = std::clamp(std::isfinite(target) ? target : 0.0f, 0.0f, 1.5f);
    }

    float current() const noexcept { return current_; }
    float target() const noexcept { return target_; }

    void apply_stereo_inplace(float* interleaved_stereo, size_t frames) noexcept {
        if (!interleaved_stereo) return;
        for (size_t i = 0; i < frames; ++i) {
            if (current_ < target_) {
                current_ = std::min(target_, current_ + step_);
            } else if (current_ > target_) {
                current_ = std::max(target_, current_ - step_);
            }
            interleaved_stereo[i * 2] *= current_;
            interleaved_stereo[i * 2 + 1] *= current_;
        }
    }

private:
    float current_ = 0.0f;
    float target_ = 0.0f;
    float step_ = 1.0f / 720.0f;
};

} // namespace vradio
