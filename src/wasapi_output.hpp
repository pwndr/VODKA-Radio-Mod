#pragma once

#include "ring_buffer.hpp"

#include <atomic>
#include <cstdint>
#include <string>
#include <thread>

namespace vradio {

// Independent WASAPI Shared-Mode stereo output stream with its own AudioSessionGuid.
// Runs on a NORMAL-priority event-driven thread (never TIME_CRITICAL, never touches title threads).
class WasapiRadioOutput {
public:
    explicit WasapiRadioOutput(SpscAudioRing<32768>& ring);
    ~WasapiRadioOutput();

    WasapiRadioOutput(const WasapiRadioOutput&) = delete;
    WasapiRadioOutput& operator=(const WasapiRadioOutput&) = delete;

    bool start();
    void stop();

    void set_playing(bool playing) noexcept { playing_.store(playing, std::memory_order_release); }
    void set_volume(float vol) noexcept;
    bool is_playing() const noexcept { return playing_.load(std::memory_order_acquire); }
    uint32_t mix_sample_rate() const noexcept { return mix_rate_.load(std::memory_order_acquire); }
    uint64_t render_callbacks() const noexcept { return callbacks_.load(std::memory_order_relaxed); }

    // Mutes or ducks all OTHER audio sessions belonging to the current process (e.g. vodka.exe),
    // leaving this mod's dedicated AudioSessionGuid session untouched.
    // Returns number of matching sessions updated.
    static uint32_t set_other_process_sessions_volume(bool mute, float volume = 1.0f);

private:
    void thread_main();

    SpscAudioRing<32768>& ring_;
    std::atomic<bool> stop_req_{false};
    std::atomic<bool> playing_{false};
    std::atomic<uint32_t> volume_bits_{0x3F400000u}; // 0.75f
    std::atomic<uint32_t> mix_rate_{48000};
    std::atomic<uint64_t> callbacks_{0};
    std::thread worker_;
};

} // namespace vradio
