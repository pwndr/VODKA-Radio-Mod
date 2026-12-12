#pragma once

#include "audio_decoder.hpp"
#include "config.hpp"
#include "hotkey_state.hpp"
#include "playlist.hpp"
#include "radio_hud.hpp"
#include "ring_buffer.hpp"
#include "wasapi_output.hpp"
#include "xapu_radio_hook.hpp"

#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>

namespace vradio {

class RadioEngine {
public:
    explicit RadioEngine(const std::filesystem::path& base_dir);
    ~RadioEngine();

    RadioEngine(const RadioEngine&) = delete;
    RadioEngine& operator=(const RadioEngine&) = delete;

    bool start();
    void stop();

    void handle_action(RadioAction action);

    const RadioConfig& config() const noexcept { return cfg_; }
    const RadioLibrary& library() const noexcept { return library_; }
    bool is_playing() const noexcept { return playing_.load(std::memory_order_acquire); }
    bool is_realistic_3d_attached() const noexcept { return xapu_hook_.is_attached(); }
    uint64_t audio_underruns() const noexcept { return ring_.underrun_count(); }

private:
    void decode_thread_main();
    void hotkey_thread_main();
    void notify_hud_locked();
    void log_line(const std::string& msg);

    std::filesystem::path base_dir_;
    std::filesystem::path log_path_;
    RadioConfig cfg_;
    RadioLibrary library_;

    SpscAudioRing<32768> ring_;
    WasapiRadioOutput output_;
    XApuIatHookManager xapu_hook_;
    RadioHudOverlay hud_;

    std::mutex state_mu_;
    std::condition_variable decode_cv_;
    std::mutex log_mu_;

    std::atomic<bool> stop_req_{false};
    std::atomic<bool> playing_{false};
    std::atomic<bool> game_muted_{false};
    std::atomic<uint64_t> track_generation_{1};
    float volume_ = 0.75f;

    std::thread decode_thread_;
    std::thread hotkey_thread_;
};

} // namespace vradio
