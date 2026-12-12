#pragma once

#include "config.hpp"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace vradio {

struct RadioHudPayload {
    std::string station_name;
    size_t station_index = 0;
    size_t station_count = 0;
    std::string track_title;
    std::string track_artist;
    size_t track_index = 0;
    size_t track_count = 0;
    float volume = 0.75f;
    bool playing = false;
    bool realistic_3d_active = false;
    bool game_muted = false;
    std::vector<uint8_t> cover_bytes; // Encoded PNG/JPEG bytes (optional)
};

// Zero-D3D12-hook iOS-glass transparent click-through "now playing" toast (cover tinted glass card,
// continuous corners, soft shadow, Segoe UI Variable text, spring slide-in from the top).
// Uses WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_NOACTIVATE + GDI+ UpdateLayeredWindow.
// The card is rendered once per toast and then only moved and faded; the thread sleeps while the card rests
// and while hidden. Compatible with Borderless Fullscreen + DLSS/FSR Frame Generation.
class RadioHudOverlay {
public:
    RadioHudOverlay();
    ~RadioHudOverlay();

    RadioHudOverlay(const RadioHudOverlay&) = delete;
    RadioHudOverlay& operator=(const RadioHudOverlay&) = delete;

    bool start(bool enabled, HudPosition pos, uint32_t duration_ms);
    void stop();
    void show_toast(RadioHudPayload payload);

private:
    void thread_main();

    std::atomic<bool> enabled_{true};
    std::atomic<bool> stop_req_{false};
    HudPosition position_ = HudPosition::TopCenter;
    uint32_t duration_ms_ = 3500;

    std::mutex mu_;
    RadioHudPayload pending_;
    bool has_pending_ = false;
    void* hwnd_ = nullptr; // HWND stored opaquely
    std::thread worker_;
};

} // namespace vradio
