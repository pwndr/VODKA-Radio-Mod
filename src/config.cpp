#include "config.hpp"
#include "utf8_path.hpp"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <sstream>

namespace vradio {

namespace {

std::string trim(const std::string& s) {
    size_t b = 0;
    while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    size_t e = s.size();
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

std::string to_lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string to_upper(std::string s) {
    for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

bool parse_bool(const std::string& v, bool fallback) {
    const std::string low = to_lower(trim(v));
    if (low == "1" || low == "true" || low == "on" || low == "yes") return true;
    if (low == "0" || low == "false" || low == "off" || low == "no") return false;
    return fallback;
}

uint32_t token_to_vk(const std::string& tok_raw) {
    const std::string t = to_upper(trim(tok_raw));
    if (t.size() == 1) {
        const unsigned char ch = static_cast<unsigned char>(t[0]);
        if ((ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')) {
            return ch;
        }
    }
    if (t == "LEFT") return 0x25;
    if (t == "UP") return 0x26;
    if (t == "RIGHT") return 0x27;
    if (t == "DOWN") return 0x28;
    if (t == "SPACE") return 0x20;
    if (t == "TAB") return 0x09;
    if (t == "HOME") return 0x24;
    if (t == "END") return 0x23;
    if (t == "PGUP" || t == "PAGEUP") return 0x21;
    if (t == "PGDN" || t == "PAGEDOWN") return 0x22;
    if (t == "INSERT") return 0x2D;
    if (t == "DELETE") return 0x2E;
    if (t.size() >= 2 && t[0] == 'F') {
        try {
            int n = std::stoi(t.substr(1));
            if (n >= 1 && n <= 24) return static_cast<uint32_t>(0x6F + n);
        } catch (...) {
        }
    }
    if (t.rfind("NUMPAD", 0) == 0 && t.size() == 7 && t[6] >= '0' && t[6] <= '9') {
        return static_cast<uint32_t>(0x60 + (t[6] - '0'));
    }
    if (t.rfind("0X", 0) == 0) {
        try {
            unsigned long v = std::stoul(t.substr(2), nullptr, 16);
            if (v > 0 && v < 256) return static_cast<uint32_t>(v);
        } catch (...) {
        }
    }
    return 0;
}

std::string vk_to_token(uint32_t vk) {
    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) {
        return std::string(1, static_cast<char>(vk));
    }
    switch (vk) {
        case 0x25: return "Left";
        case 0x26: return "Up";
        case 0x27: return "Right";
        case 0x28: return "Down";
        case 0x20: return "Space";
        case 0x09: return "Tab";
        case 0x24: return "Home";
        case 0x23: return "End";
        case 0x21: return "PageUp";
        case 0x22: return "PageDown";
        case 0x2D: return "Insert";
        case 0x2E: return "Delete";
        default: break;
    }
    if (vk >= 0x70 && vk <= 0x87) {
        return "F" + std::to_string(vk - 0x6F);
    }
    if (vk >= 0x60 && vk <= 0x69) {
        return "Numpad" + std::to_string(vk - 0x60);
    }
    std::ostringstream oss;
    oss << "0x" << std::hex << vk;
    return oss.str();
}

} // namespace

bool parse_hotkey_string(const std::string& raw, HotkeyBinding& out) {
    HotkeyBinding parsed{false, false, false, 0};
    std::stringstream ss(raw);
    std::string part;
    while (std::getline(ss, part, '+')) {
        const std::string t = to_upper(trim(part));
        if (t.empty()) continue;
        if (t == "CTRL" || t == "CONTROL") {
            parsed.ctrl = true;
        } else if (t == "ALT") {
            parsed.alt = true;
        } else if (t == "SHIFT") {
            parsed.shift = true;
        } else {
            const uint32_t vk = token_to_vk(t);
            if (vk == 0) return false;
            parsed.vk = vk;
        }
    }
    if (parsed.vk == 0) return false;
    out = parsed;
    return true;
}

std::string format_hotkey_string(const HotkeyBinding& b) {
    std::string out;
    if (b.ctrl) out += "Ctrl+";
    if (b.alt) out += "Alt+";
    if (b.shift) out += "Shift+";
    out += vk_to_token(b.vk);
    return out;
}

RadioConfig default_config(const std::filesystem::path& base_dir) {
    RadioConfig cfg;
    cfg.music_dir = base_dir / "music";
    return cfg;
}

RadioConfig parse_config_text(const std::string& text, const std::filesystem::path& base_dir) {
    RadioConfig cfg = default_config(base_dir);
    std::istringstream iss(text);
    std::string line;
    while (std::getline(iss, line)) {
        const std::string trimmed = trim(line);
        if (trimmed.empty() || trimmed[0] == ';' || trimmed[0] == '#' || trimmed[0] == '[') {
            continue;
        }
        const size_t eq = trimmed.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = to_lower(trim(trimmed.substr(0, eq)));
        const std::string val = trim(trimmed.substr(eq + 1));

        if (key == "music_dir" && !val.empty()) {
            std::filesystem::path p = utf8_to_path(val);
            cfg.music_dir = p.is_absolute() ? p : (base_dir / p);
        } else if (key == "audio_mode") {
            const std::string low = to_lower(val);
            if (low == "realistic" || low == "3d" || low == "ingame") {
                cfg.audio_mode = AudioOutputMode::Realistic3D;
            } else if (low == "wasapi" || low == "standalone") {
                cfg.audio_mode = AudioOutputMode::WasapiOnly;
            } else {
                cfg.audio_mode = AudioOutputMode::Auto;
            }
        } else if (key == "create_custom_station") {
            cfg.create_custom_station = parse_bool(val, cfg.create_custom_station);
        } else if (key == "custom_station_name" && !val.empty()) {
            cfg.custom_station_name = val.substr(0, 48);
        } else if (key == "target_station_index") {
            try {
                int v = std::stoi(val);
                cfg.target_station_index = (v >= 0 && v < 256) ? v : -1;
            } catch (...) {
            }
        } else if (key == "volume") {
            try {
                cfg.volume = std::clamp(std::stof(val), 0.0f, 1.0f);
            } catch (...) {
            }
        } else if (key == "shuffle") {
            cfg.shuffle = parse_bool(val, cfg.shuffle);
        } else if (key == "auto_start") {
            cfg.auto_start = parse_bool(val, cfg.auto_start);
        } else if (key == "hud_enabled") {
            cfg.hud_enabled = parse_bool(val, cfg.hud_enabled);
        } else if (key == "hud_duration_ms") {
            try {
                unsigned long ms = std::stoul(val);
                cfg.hud_duration_ms = static_cast<uint32_t>(std::clamp<unsigned long>(ms, 500, 15000));
            } catch (...) {
            }
        } else if (key == "hud_position") {
            const std::string low = to_lower(val);
            if (low == "top_right") cfg.hud_position = HudPosition::TopRight;
            else if (low == "top_left") cfg.hud_position = HudPosition::TopLeft;
            else cfg.hud_position = HudPosition::TopCenter;
        } else if (key == "duck_game_on_play") {
            cfg.duck_game_on_play = parse_bool(val, cfg.duck_game_on_play);
        } else if (key == "game_duck_volume") {
            try {
                cfg.game_duck_volume = std::clamp(std::stof(val), 0.0f, 1.0f);
            } catch (...) {
            }
        } else if (key == "key_toggle_play") {
            parse_hotkey_string(val, cfg.key_toggle_play);
        } else if (key == "key_next_track") {
            parse_hotkey_string(val, cfg.key_next_track);
        } else if (key == "key_prev_track") {
            parse_hotkey_string(val, cfg.key_prev_track);
        } else if (key == "key_next_station") {
            parse_hotkey_string(val, cfg.key_next_station);
        } else if (key == "key_volume_up") {
            parse_hotkey_string(val, cfg.key_volume_up);
        } else if (key == "key_volume_down") {
            parse_hotkey_string(val, cfg.key_volume_down);
        } else if (key == "key_toggle_game_mute") {
            parse_hotkey_string(val, cfg.key_toggle_game_mute);
        } else if (key == "key_show_hud") {
            parse_hotkey_string(val, cfg.key_show_hud);
        } else if (key == "key_bind_station") {
            parse_hotkey_string(val, cfg.key_bind_station);
        }
    }
    return cfg;
}

std::string serialize_config(const RadioConfig& cfg) {
    std::ostringstream oss;
    oss << "; VODKA Radio Mod configuration (local audio files only)\n"
        << "; Drop MP3/FLAC/OGG/OPUS/WAV files in music_dir, or create subfolders\n"
        << "; for multiple radio stations (optional cover.png or cover.jpg per folder).\n\n"
        << "[radio]\n"
        << "music_dir=" << path_to_utf8(cfg.music_dir) << "\n"
        << "; audio_mode: auto (3D car/house radio in GTA VI + WASAPI preview), realistic (3D game radio only), wasapi (standalone)\n"
        << "audio_mode="
        << (cfg.audio_mode == AudioOutputMode::Realistic3D
                ? "realistic"
                : (cfg.audio_mode == AudioOutputMode::WasapiOnly ? "wasapi" : "auto"))
        << "\n"
        << "; create_custom_station: 1 = create dedicated 'VODKA' station in GTA VI radio wheel (all original stations stay intact)\n"
        << "create_custom_station=" << (cfg.create_custom_station ? "1" : "0") << "\n"
        << "custom_station_name=" << cfg.custom_station_name << "\n"
        << "; target_station_index (used only if create_custom_station=0): -1 = auto-bind, or 0..255\n"
        << "target_station_index=" << cfg.target_station_index << "\n"
        << "volume=" << cfg.volume << "\n"
        << "shuffle=" << (cfg.shuffle ? "1" : "0") << "\n"
        << "auto_start=" << (cfg.auto_start ? "1" : "0") << "\n"
        << "hud_enabled=" << (cfg.hud_enabled ? "1" : "0") << "\n"
        << "hud_duration_ms=" << cfg.hud_duration_ms << "\n"
        << "hud_position="
        << (cfg.hud_position == HudPosition::TopRight
                ? "top_right"
                : (cfg.hud_position == HudPosition::TopLeft ? "top_left" : "top_center"))
        << "\n"
        << "duck_game_on_play=" << (cfg.duck_game_on_play ? "1" : "0") << "\n"
        << "game_duck_volume=" << cfg.game_duck_volume << "\n\n"
        << "[hotkeys]\n"
        << "; Defaults avoid VODKA hotkeys (F5-F10, [, ], Alt+Enter, Backspace)\n"
        << "key_toggle_play=" << format_hotkey_string(cfg.key_toggle_play) << "\n"
        << "key_next_track=" << format_hotkey_string(cfg.key_next_track) << "\n"
        << "key_prev_track=" << format_hotkey_string(cfg.key_prev_track) << "\n"
        << "key_next_station=" << format_hotkey_string(cfg.key_next_station) << "\n"
        << "key_volume_up=" << format_hotkey_string(cfg.key_volume_up) << "\n"
        << "key_volume_down=" << format_hotkey_string(cfg.key_volume_down) << "\n"
        << "key_toggle_game_mute=" << format_hotkey_string(cfg.key_toggle_game_mute) << "\n"
        << "key_show_hud=" << format_hotkey_string(cfg.key_show_hud) << "\n"
        << "key_bind_station=" << format_hotkey_string(cfg.key_bind_station) << "\n";
    return oss.str();
}

RadioConfig load_or_create_config(const std::filesystem::path& ini_path,
                                  const std::filesystem::path& base_dir) {
    std::error_code ec;
    if (std::filesystem::is_regular_file(ini_path, ec)) {
        std::ifstream ifs(ini_path, std::ios::binary);
        if (ifs) {
            std::ostringstream ss;
            ss << ifs.rdbuf();
            return parse_config_text(ss.str(), base_dir);
        }
    }
    RadioConfig cfg = default_config(base_dir);
    std::filesystem::create_directories(ini_path.parent_path(), ec);
    std::ofstream ofs(ini_path, std::ios::binary);
    if (ofs) {
        ofs << serialize_config(cfg);
    }
    return cfg;
}

} // namespace vradio
