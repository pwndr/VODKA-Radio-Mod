#include "radio_engine.hpp"
#include "utf8_path.hpp"

#include <windows.h>

#include <filesystem>
#include <iostream>
#include <string>

int main(int argc, char** argv) {
    std::filesystem::path base_dir = std::filesystem::current_path();
    if (argc >= 2 && argv[1] && argv[1][0] != '\0') {
        base_dir = vradio::utf8_to_path(argv[1]);
    } else {
        wchar_t exe_buf[MAX_PATH * 4]{};
        DWORD n = GetModuleFileNameW(nullptr, exe_buf, static_cast<DWORD>(std::size(exe_buf)));
        if (n > 0 && n < std::size(exe_buf)) {
            base_dir = std::filesystem::path(exe_buf).parent_path();
        }
    }

    std::cout << "=== VODKA Radio Mod — Offline Desktop Preview (No Game Needed) ===\n";
    std::cout << "Base folder: " << vradio::path_to_utf8(base_dir) << "\n";

    vradio::RadioEngine engine(base_dir);
    engine.start();

    const auto& cfg = engine.config();
    std::cout << "Music folder: " << vradio::path_to_utf8(cfg.music_dir) << "\n";
    std::cout << "Stations found: " << engine.library().station_count() << "\n";
    std::cout << "Hotkeys:\n"
              << "  " << vradio::format_hotkey_string(cfg.key_toggle_play) << "  -> Play / Pause\n"
              << "  " << vradio::format_hotkey_string(cfg.key_next_track) << "  -> Next Track\n"
              << "  " << vradio::format_hotkey_string(cfg.key_prev_track) << "  -> Prev Track\n"
              << "  " << vradio::format_hotkey_string(cfg.key_next_station) << "  -> Next Station\n"
              << "  " << vradio::format_hotkey_string(cfg.key_volume_up) << " / "
              << vradio::format_hotkey_string(cfg.key_volume_down) << "  -> Volume +/-\n"
              << "  " << vradio::format_hotkey_string(cfg.key_show_hud) << "  -> Show Cover HUD\n"
              << "Press ENTER in this console to quit.\n";

    // Trigger HUD once on startup so user immediately sees the card.
    engine.handle_action(vradio::RadioAction::ShowHud);

    std::string dummy;
    std::getline(std::cin, dummy);
    engine.stop();
    return 0;
}
