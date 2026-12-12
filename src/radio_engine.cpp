#include "radio_engine.hpp"
#include "utf8_path.hpp"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <sstream>

namespace vradio {

namespace {

KeyStateSnapshot capture_key_snapshot() {
    KeyStateSnapshot s{};
    s.ctrl = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
    s.alt = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
    s.shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
    for (int vk = 1; vk < 256; ++vk) {
        if (vk == VK_CONTROL || vk == VK_LCONTROL || vk == VK_RCONTROL ||
            vk == VK_MENU || vk == VK_LMENU || vk == VK_RMENU ||
            vk == VK_SHIFT || vk == VK_LSHIFT || vk == VK_RSHIFT) {
            continue;
        }
        s.keys[static_cast<size_t>(vk)] = (GetAsyncKeyState(vk) & 0x8000) != 0;
    }
    return s;
}

} // namespace

RadioEngine::RadioEngine(const std::filesystem::path& base_dir)
    : base_dir_(base_dir),
      log_path_(base_dir / "vodka_radio_mod.log"),
      output_(ring_),
      xapu_hook_(ring_) {}

RadioEngine::~RadioEngine() {
    stop();
}

void RadioEngine::log_line(const std::string& msg) {
    std::lock_guard<std::mutex> lk(log_mu_);
    std::ofstream ofs(log_path_, std::ios::app | std::ios::binary);
    if (!ofs) return;
    SYSTEMTIME st{};
    GetLocalTime(&st);
    ofs << "[" << std::setw(2) << std::setfill('0') << st.wHour << ":"
        << std::setw(2) << st.wMinute << ":"
        << std::setw(2) << st.wSecond << "."
        << std::setw(3) << st.wMilliseconds << "] " << msg << "\n";
}

bool RadioEngine::start() {
    if (decode_thread_.joinable()) return true;
    stop_req_.store(false, std::memory_order_release);

    const auto ini_path = base_dir_ / "vodka_radio_mod.ini";
    cfg_ = load_or_create_config(ini_path, base_dir_);
    volume_ = cfg_.volume;

    std::error_code ec;
    if (!std::filesystem::exists(cfg_.music_dir, ec)) {
        std::filesystem::create_directories(cfg_.music_dir, ec);
        std::ofstream readme(cfg_.music_dir / "README_METS_TES_MP3_ICI.txt", std::ios::binary);
        if (readme) {
            readme << "Place tes fichiers audio locaux (.mp3, .flac, .ogg, .opus, .wav) ici,\n"
                   << "ou cree un sous-dossier par station radio (ex: Vice Night, Rap FR).\n"
                   << "Tu peux ajouter cover.png ou cover.jpg dans chaque dossier de station,\n"
                   << "ou utiliser les pochettes integrees dans tes fichiers MP3/FLAC/OGG.\n";
        }
    }

    const size_t total_tracks = library_.scan(cfg_.music_dir, cfg_.shuffle, 0, cfg_.custom_station_name);
    {
        std::ostringstream oss;
        oss << "VODKA Radio Mod started. music_dir=" << path_to_utf8(cfg_.music_dir)
            << " stations=" << library_.station_count()
            << " tracks=" << total_tracks
            << " toggle=" << format_hotkey_string(cfg_.key_toggle_play)
            << " next=" << format_hotkey_string(cfg_.key_next_track)
            << " station=" << format_hotkey_string(cfg_.key_next_station);
        log_line(oss.str());
    }

    output_.set_volume(volume_);
    output_.set_playing(false);
    xapu_hook_.set_custom_station_options(cfg_.create_custom_station, cfg_.custom_station_name);
    if (const TrackEntry* tr = library_.current_track()) {
        xapu_hook_.set_current_track_info(tr->meta.title, tr->meta.artist);
    }
    xapu_hook_.processor().set_volume(volume_);
    if (!cfg_.create_custom_station) {
        xapu_hook_.processor().set_target_station_index(cfg_.target_station_index);
    }
    xapu_hook_.processor().set_enabled(false);

    // Start standalone WASAPI unless strictly Realistic3D-only mode
    if (cfg_.audio_mode != AudioOutputMode::Realistic3D) {
        output_.start();
    }
    hud_.start(cfg_.hud_enabled, cfg_.hud_position, cfg_.hud_duration_ms);

    decode_thread_ = std::thread([this]() { decode_thread_main(); });
    hotkey_thread_ = std::thread([this]() { hotkey_thread_main(); });

    if (cfg_.auto_start && !library_.empty()) {
        // In Auto/Realistic3D mode inside vodka.exe, arm 3D injection right away without playing
        // standalone WASAPI on top of the game's boot/loading screens!
        if (cfg_.audio_mode == AudioOutputMode::WasapiOnly) {
            handle_action(RadioAction::TogglePlay);
        } else {
            playing_.store(true, std::memory_order_release);
            decode_cv_.notify_all();
            log_line("Auto-start armed: waiting for GTA VI 3D radio stream (or Ctrl+Alt+P to toggle).");
        }
    }
    return true;
}

void RadioEngine::stop() {
    stop_req_.store(true, std::memory_order_release);
    playing_.store(false, std::memory_order_release);
    output_.set_playing(false);
    xapu_hook_.processor().set_enabled(false);
    decode_cv_.notify_all();

    if (game_muted_.exchange(false, std::memory_order_acq_rel)) {
        WasapiRadioOutput::set_other_process_sessions_volume(false, 1.0f);
    }

    if (hotkey_thread_.joinable()) hotkey_thread_.join();
    if (decode_thread_.joinable()) decode_thread_.join();
    xapu_hook_.detach();
    hud_.stop();
    output_.stop();
    log_line("VODKA Radio Mod stopped cleanly. underruns=" + std::to_string(ring_.underrun_count()) +
             " xapu_injected=" + std::to_string(xapu_hook_.processor().injected_blocks()) +
             " xapu_mono_pass=" + std::to_string(xapu_hook_.processor().mono_passthrough_blocks()));
}

void RadioEngine::notify_hud_locked() {
    if (!cfg_.hud_enabled) return;
    RadioHudPayload p;
    p.volume = volume_;
    p.playing = playing_.load(std::memory_order_acquire);
    p.realistic_3d_active = xapu_hook_.is_attached();
    p.game_muted = game_muted_.load(std::memory_order_acquire);
    p.station_count = library_.station_count();
    p.station_index = library_.current_station_index();

    if (const RadioStation* st = library_.current_station()) {
        p.station_name = st->name;
        p.track_count = st->tracks.size();
        p.track_index = library_.current_track_index();
    }
    if (const TrackEntry* tr = library_.current_track()) {
        p.track_title = tr->meta.title;
        p.track_artist = tr->meta.artist;
        p.cover_bytes = tr->meta.cover_bytes;
        xapu_hook_.set_current_track_info(tr->meta.title, tr->meta.artist);
    } else {
        p.station_name = "VODKA RADIO";
        p.track_title = "Aucun fichier audio";
        p.track_artist = "Ajoute des MP3/FLAC/OGG dans music\\";
    }
    hud_.show_toast(std::move(p));
}

void RadioEngine::handle_action(RadioAction action) {
    std::lock_guard<std::mutex> lk(state_mu_);

    switch (action) {
        case RadioAction::TogglePlay: {
            if (library_.empty()) {
                // Rescan in case user dropped files while running
                library_.scan(cfg_.music_dir, cfg_.shuffle, 0, cfg_.custom_station_name);
            }
            const bool next_state = !playing_.load(std::memory_order_acquire) && !library_.empty();
            playing_.store(next_state, std::memory_order_release);
            const bool use_3d = xapu_hook_.is_attached() && (cfg_.audio_mode != AudioOutputMode::WasapiOnly);
            xapu_hook_.processor().set_enabled(next_state && use_3d);
            output_.set_playing(next_state && !use_3d && (cfg_.audio_mode != AudioOutputMode::Realistic3D));
            if (cfg_.duck_game_on_play && !use_3d) {
                WasapiRadioOutput::set_other_process_sessions_volume(
                    false, next_state ? cfg_.game_duck_volume : 1.0f);
            }
            decode_cv_.notify_all();
            notify_hud_locked();
            log_line(std::string("Action: ") + (next_state ? "Play" : "Pause") +
                     (use_3d ? " [3D In-Game Radio]" : " [Standalone WASAPI]"));
            break;
        }
        case RadioAction::NextTrack: {
            if (!library_.empty()) {
                library_.next_track();
                track_generation_.fetch_add(1, std::memory_order_acq_rel);
                if (!playing_.load(std::memory_order_acquire)) {
                    playing_.store(true, std::memory_order_release);
                    const bool use_3d = xapu_hook_.is_attached() && (cfg_.audio_mode != AudioOutputMode::WasapiOnly);
                    xapu_hook_.processor().set_enabled(use_3d);
                    output_.set_playing(!use_3d && (cfg_.audio_mode != AudioOutputMode::Realistic3D));
                }
                decode_cv_.notify_all();
            }
            notify_hud_locked();
            break;
        }
        case RadioAction::PrevTrack: {
            if (!library_.empty()) {
                library_.prev_track();
                track_generation_.fetch_add(1, std::memory_order_acq_rel);
                if (!playing_.load(std::memory_order_acquire)) {
                    playing_.store(true, std::memory_order_release);
                    const bool use_3d = xapu_hook_.is_attached() && (cfg_.audio_mode != AudioOutputMode::WasapiOnly);
                    xapu_hook_.processor().set_enabled(use_3d);
                    output_.set_playing(!use_3d && (cfg_.audio_mode != AudioOutputMode::Realistic3D));
                }
                decode_cv_.notify_all();
            }
            notify_hud_locked();
            break;
        }
        case RadioAction::NextStation: {
            if (!library_.empty()) {
                library_.next_station();
                track_generation_.fetch_add(1, std::memory_order_acq_rel);
                if (!playing_.load(std::memory_order_acquire)) {
                    playing_.store(true, std::memory_order_release);
                    const bool use_3d = xapu_hook_.is_attached() && (cfg_.audio_mode != AudioOutputMode::WasapiOnly);
                    xapu_hook_.processor().set_enabled(use_3d);
                    output_.set_playing(!use_3d && (cfg_.audio_mode != AudioOutputMode::Realistic3D));
                }
                decode_cv_.notify_all();
            }
            notify_hud_locked();
            break;
        }
        case RadioAction::VolumeUp: {
            volume_ = std::clamp(volume_ + 0.05f, 0.0f, 1.0f);
            output_.set_volume(volume_);
            xapu_hook_.processor().set_volume(volume_);
            notify_hud_locked();
            break;
        }
        case RadioAction::VolumeDown: {
            volume_ = std::clamp(volume_ - 0.05f, 0.0f, 1.0f);
            output_.set_volume(volume_);
            xapu_hook_.processor().set_volume(volume_);
            notify_hud_locked();
            break;
        }
        case RadioAction::ToggleGameMute: {
            const bool next_mute = !game_muted_.load(std::memory_order_acquire);
            game_muted_.store(next_mute, std::memory_order_release);
            const uint32_t n = WasapiRadioOutput::set_other_process_sessions_volume(next_mute, 1.0f);
            log_line("Action: GameSessionMute=" + std::string(next_mute ? "ON" : "OFF") +
                     " sessions_updated=" + std::to_string(n));
            notify_hud_locked();
            break;
        }
        case RadioAction::ShowHud: {
            notify_hud_locked();
            break;
        }
        case RadioAction::BindCurrentStation: {
            const int32_t bound = xapu_hook_.processor().bind_to_current_station();
            if (bound >= 0) {
                cfg_.target_station_index = bound;
                std::ofstream ofs(base_dir_ / "vodka_radio_mod.ini", std::ios::binary);
                if (ofs) ofs << serialize_config(cfg_);
                log_line("Action: Bound custom radio to GTA VI station index " + std::to_string(bound));
                notify_hud_locked();
            } else {
                log_line("Action: BindCurrentStation ignored (no GTA VI radio station currently active).");
            }
            break;
        }
        default:
            break;
    }
}

void RadioEngine::decode_thread_main() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

    LocalAudioDecoder decoder;
    std::vector<float> chunk;
    uint32_t consecutive_errors = 0;

    while (!stop_req_.load(std::memory_order_acquire)) {
        // Wait while paused or empty
        {
            std::unique_lock<std::mutex> lk(state_mu_);
            decode_cv_.wait(lk, [this]() {
                return stop_req_.load(std::memory_order_acquire) ||
                       (playing_.load(std::memory_order_acquire) && !library_.empty());
            });
        }
        if (stop_req_.load(std::memory_order_acquire)) break;

        std::filesystem::path track_path;
        std::string track_title;
        std::string track_artist;
        uint64_t my_gen = 0;
        {
            std::lock_guard<std::mutex> lk(state_mu_);
            my_gen = track_generation_.load(std::memory_order_acquire);
            const TrackEntry* tr = library_.current_track();
            if (!tr) continue;
            track_path = tr->path;
            track_title = tr->meta.title;
            track_artist = tr->meta.artist;
        }
        xapu_hook_.set_current_track_info(track_title, track_artist);

        // In 3D RAGE injection mode, XApu Opus streams always run at 48,000 Hz.
        const uint32_t mix_rate =
            (xapu_hook_.is_attached() || cfg_.audio_mode == AudioOutputMode::Realistic3D)
                ? 48000u
                : output_.mix_sample_rate();
        std::string err;
        if (!decoder.open(track_path, mix_rate, err)) {
            log_line("Decode error on '" + path_to_utf8(track_path) + "': " + err);
            ++consecutive_errors;
            std::lock_guard<std::mutex> lk(state_mu_);
            const RadioStation* st = library_.current_station();
            const size_t max_tries = st ? std::max<size_t>(1, st->tracks.size()) : 1;
            if (consecutive_errors >= max_tries) {
                log_line("All tracks in station failed to decode; pausing playback.");
                playing_.store(false, std::memory_order_release);
                output_.set_playing(false);
                consecutive_errors = 0;
            } else {
                library_.next_track();
                track_generation_.fetch_add(1, std::memory_order_acq_rel);
            }
            continue;
        }

        consecutive_errors = 0;
        ring_.clear();
        log_line("Playing: " + track_title + " (" + std::to_string(decoder.source_sample_rate()) +
                 "Hz -> " + std::to_string(mix_rate) + "Hz)");

        bool eof = false;
        while (!stop_req_.load(std::memory_order_acquire)) {
            if (track_generation_.load(std::memory_order_acquire) != my_gen) {
                break; // Track/station changed by user
            }
            if (!playing_.load(std::memory_order_acquire)) {
                Sleep(25);
                continue;
            }
            if (!decoder.read_stereo_frames(chunk, eof)) {
                break;
            }
            size_t offset_frames = 0;
            const size_t total_frames = chunk.size() / 2;
            while (offset_frames < total_frames &&
                   !stop_req_.load(std::memory_order_acquire) &&
                   track_generation_.load(std::memory_order_acquire) == my_gen) {
                if (!playing_.load(std::memory_order_acquire)) {
                    Sleep(25);
                    continue;
                }
                const size_t pushed = ring_.push(chunk.data() + offset_frames * 2,
                                                 total_frames - offset_frames);
                offset_frames += pushed;
                if (offset_frames < total_frames) {
                    Sleep(10); // Ring full; wait without busy-spinning
                }
            }
        }

        decoder.close();

        // Advance automatically to next track on natural EOF
        if (eof &&
            !stop_req_.load(std::memory_order_acquire) &&
            playing_.load(std::memory_order_acquire) &&
            track_generation_.load(std::memory_order_acquire) == my_gen) {
            std::lock_guard<std::mutex> lk(state_mu_);
            library_.next_track();
            track_generation_.fetch_add(1, std::memory_order_acq_rel);
            notify_hud_locked();
        }
    }
}

void RadioEngine::hotkey_thread_main() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    HotkeyStateMachine sm(cfg_, 200);
    uint64_t last_attach_probe_ms = 0;
    bool announced_first_3d_block = false;
    bool announced_custom_station = false;
    int32_t last_logged_station = -99;
    int32_t last_saved_target = cfg_.target_station_index;

    while (!stop_req_.load(std::memory_order_acquire)) {
        const uint64_t now_ms = GetTickCount64();

        // VODKA loads mods BEFORE mapping game_scarlett_master.exe; probe fast (10 ms) so we catch
        // RegisterRadioList during audRadioAudioEntity::Init before GTA VI builds the radio wheel!
        if (cfg_.audio_mode != AudioOutputMode::WasapiOnly &&
            !xapu_hook_.is_attached() &&
            now_ms >= last_attach_probe_ms + 10) {
            last_attach_probe_ms = now_ms;
            std::string attach_msg;
            if (xapu_hook_.try_attach(attach_msg)) {
                log_line(attach_msg);
                // If auto_start or user already armed playback, enable 3D in-game radio injection now.
                if (playing_.load(std::memory_order_acquire)) {
                    output_.set_playing(false);
                    xapu_hook_.processor().set_enabled(true);
                }
            }
        }

        // Persist auto-bound target station (fallback mode) and log custom station + wheel switches cleanly
        if (xapu_hook_.is_attached()) {
            if (!announced_custom_station && xapu_hook_.is_custom_station_registered()) {
                announced_custom_station = true;
                std::ostringstream oss;
                oss << "Dedicated station '" << cfg_.custom_station_name
                    << "' registered in GTA VI radio wheel at ptr=0x" << std::hex
                    << reinterpret_cast<uintptr_t>(xapu_hook_.custom_station_ptr())
                    << " (index=" << std::dec << xapu_hook_.processor().target_station_index()
                    << ", ui_meta=" << (xapu_hook_.is_custom_station_ui_registered() ? "ok" : "missing")
                    << " count=" << xapu_hook_.custom_station_ui_count()
                    << ", ctext_hits=" << xapu_hook_.custom_station_ctext_hits() << ")";
                log_line(oss.str());
            }
            const int32_t obs = xapu_hook_.processor().last_observed_station();
            const int32_t cnt = xapu_hook_.processor().observed_station_count();
            const int32_t tgt = xapu_hook_.processor().target_station_index();
            if (obs != last_logged_station) {
                last_logged_station = obs;
                log_line("GTA VI radio wheel: active_station=" + std::to_string(obs) +
                         "/" + std::to_string(cnt) + " target_station=" + std::to_string(tgt) +
                         " playing=" + std::to_string(playing_.load(std::memory_order_acquire) ? 1 : 0) +
                         " ctext_hits=" + std::to_string(xapu_hook_.custom_station_ctext_hits()) +
                         " track_meta_hits=" + std::to_string(xapu_hook_.custom_station_track_meta_hits()));
                if (obs >= 0 && obs == tgt) {
                    std::lock_guard<std::mutex> lk(state_mu_);
                    notify_hud_locked();
                }
            }
            if (!cfg_.create_custom_station && tgt >= 0 && tgt != last_saved_target) {
                last_saved_target = tgt;
                std::lock_guard<std::mutex> lk(state_mu_);
                cfg_.target_station_index = tgt;
                std::ofstream ofs(base_dir_ / "vodka_radio_mod.ini", std::ios::binary);
                if (ofs) ofs << serialize_config(cfg_);
                log_line("Auto-bound custom MP3 radio permanently to GTA VI station index " +
                         std::to_string(tgt) + " (press Ctrl+Alt+B on any station to change).");
            }
        }

        // Pop the cover-art HUD automatically the moment GTA VI's 3D radio starts playing our first block.
        if (!announced_first_3d_block && xapu_hook_.processor().injected_blocks() > 0) {
            announced_first_3d_block = true;
            log_line("3D Radio stream active: injecting local PCM into dedicated '" +
                     cfg_.custom_station_name + "' station.");
            std::lock_guard<std::mutex> lk(state_mu_);
            notify_hud_locked();
        }

        const auto snap = capture_key_snapshot();
        const auto actions = sm.poll(snap, now_ms);
        for (RadioAction act : actions) {
            handle_action(act);
        }
        Sleep(xapu_hook_.is_attached() ? 25 : 5); // Fast 5 ms boot attach, then 40 Hz lightweight poll
    }
}

} // namespace vradio
