#pragma once

#include <cstdint>
#include <filesystem>
#include <string>

namespace vradio {

enum class HudPosition : uint8_t {
    TopCenter = 0,
    TopRight = 1,
    TopLeft = 2,
};

enum class AudioOutputMode : uint8_t {
    // Auto: injects into GTA VI's 3D RAGE radio engine (cars, doors, houses, emitters) when inside VODKA,
    // and plays via standalone WASAPI when running offline desktop preview.
    Auto = 0,
    // Realistic3D: ONLY injects into GTA VI's 3D radio engine (never plays standalone WASAPI).
    Realistic3D = 1,
    // WasapiOnly: plays via standalone WASAPI shared-mode stream (no XApu IAT hook).
    WasapiOnly = 2,
};

struct HotkeyBinding {
    bool ctrl = true;
    bool alt = true;
    bool shift = false;
    uint32_t vk = 0;
};

struct RadioConfig {
    std::filesystem::path music_dir;
    AudioOutputMode audio_mode = AudioOutputMode::Auto;
    // Create a dedicated custom station ("VODKA") in GTA VI's native radio wheel (slot 0)
    // instead of replacing an existing station. Set to 0 to fall back to 1-station replacement.
    bool create_custom_station = true;
    std::string custom_station_name = "VODKA";
    // Used when create_custom_station=0:
    // -1 = auto-bind to the first GTA VI radio station you turn ON in a vehicle (then saved).
    // >= 0 = replace ONLY that single GTA VI radio station index (0..N-1); intro/missions/other stations untouched.
    int32_t target_station_index = -1;
    float volume = 0.75f;
    bool shuffle = true;
    bool auto_start = true;
    bool hud_enabled = true;
    uint32_t hud_duration_ms = 3500;
    HudPosition hud_position = HudPosition::TopCenter;
    bool duck_game_on_play = false;
    float game_duck_volume = 0.15f;

    // Default hotkeys avoid VODKA built-ins (F5-F10, [, ], Alt+Enter, Backspace).
    HotkeyBinding key_toggle_play{true, true, false, 'P'};      // Ctrl+Alt+P
    HotkeyBinding key_next_track{true, true, false, 0x27};      // Ctrl+Alt+Right
    HotkeyBinding key_prev_track{true, true, false, 0x25};      // Ctrl+Alt+Left
    HotkeyBinding key_next_station{true, true, false, 'S'};     // Ctrl+Alt+S
    HotkeyBinding key_volume_up{true, true, false, 0x26};       // Ctrl+Alt+Up
    HotkeyBinding key_volume_down{true, true, false, 0x28};     // Ctrl+Alt+Down
    HotkeyBinding key_toggle_game_mute{true, true, false, 'M'}; // Ctrl+Alt+M
    HotkeyBinding key_show_hud{true, true, false, 'H'};         // Ctrl+Alt+H
    HotkeyBinding key_bind_station{true, true, false, 'B'};     // Ctrl+Alt+B: assign current GTA VI radio station
};

RadioConfig default_config(const std::filesystem::path& base_dir);
RadioConfig parse_config_text(const std::string& text, const std::filesystem::path& base_dir);
std::string serialize_config(const RadioConfig& cfg);
RadioConfig load_or_create_config(const std::filesystem::path& ini_path,
                                  const std::filesystem::path& base_dir);

bool parse_hotkey_string(const std::string& raw, HotkeyBinding& out);
std::string format_hotkey_string(const HotkeyBinding& b);

} // namespace vradio
