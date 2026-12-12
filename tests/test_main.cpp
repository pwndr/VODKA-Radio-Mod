#include "audio_decoder.hpp"
#include "config.hpp"
#include "custom_radio_station.hpp"
#include "hotkey_state.hpp"
#include "metadata.hpp"
#include "playlist.hpp"
#include "ring_buffer.hpp"
#include "xapu_radio_hook.hpp"

#include <windows.h>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

namespace {

int g_failed = 0;

void check(bool cond, const std::string& msg) {
    if (!cond) {
        std::cerr << "[FAIL] " << msg << "\n";
        ++g_failed;
    } else {
        std::cout << "[PASS] " << msg << "\n";
    }
}

void write_be32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>(v & 0xFF));
}

void write_le32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
}

void write_le16(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
}

void write_synchsafe32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>((v >> 21) & 0x7F));
    out.push_back(static_cast<uint8_t>((v >> 14) & 0x7F));
    out.push_back(static_cast<uint8_t>((v >> 7) & 0x7F));
    out.push_back(static_cast<uint8_t>(v & 0x7F));
}

// Writes a valid 44.1 kHz stereo 16-bit PCM WAV file (440 Hz sine wave) for real decoder tests.
bool write_test_wav(const std::filesystem::path& p, uint32_t sample_rate, uint32_t frames) {
    std::vector<uint8_t> wav;
    const uint32_t data_bytes = frames * 2 * sizeof(int16_t);
    const uint32_t riff_size = 36 + data_bytes;

    wav.insert(wav.end(), {'R', 'I', 'F', 'F'});
    write_le32(wav, riff_size);
    wav.insert(wav.end(), {'W', 'A', 'V', 'E'});
    wav.insert(wav.end(), {'f', 'm', 't', ' '});
    write_le32(wav, 16);
    write_le16(wav, 1); // PCM
    write_le16(wav, 2); // stereo
    write_le32(wav, sample_rate);
    write_le32(wav, sample_rate * 4);
    write_le16(wav, 4);
    write_le16(wav, 16);
    wav.insert(wav.end(), {'d', 'a', 't', 'a'});
    write_le32(wav, data_bytes);

    for (uint32_t i = 0; i < frames; ++i) {
        const double t = static_cast<double>(i) / static_cast<double>(sample_rate);
        const int16_t s = static_cast<int16_t>(std::sin(2.0 * 3.141592653589793 * 440.0 * t) * 16000.0);
        write_le16(wav, static_cast<uint16_t>(s));
        write_le16(wav, static_cast<uint16_t>(s));
    }
    std::ofstream ofs(p, std::ios::binary);
    if (!ofs) return false;
    ofs.write(reinterpret_cast<const char*>(wav.data()), static_cast<std::streamsize>(wav.size()));
    return static_cast<bool>(ofs);
}

void test_config() {
    const std::filesystem::path base = "C:\\temp\\radio_base";
    const std::string ini =
        "[radio]\n"
        "music_dir=custom_music\n"
        "volume=0.55\n"
        "shuffle=1\n"
        "hud_position=top_right\n"
        "hud_duration_ms=4200\n"
        "[hotkeys]\n"
        "key_toggle_play=Ctrl+Shift+F11\n"
        "key_next_track=Alt+Right\n";
    auto cfg = vradio::parse_config_text(ini, base);
    check(cfg.music_dir == (base / "custom_music"), "config: relative music_dir resolved");
    check(std::fabs(cfg.volume - 0.55f) < 0.001f, "config: volume parsed");
    check(cfg.shuffle == true, "config: shuffle parsed");
    check(cfg.hud_position == vradio::HudPosition::TopRight, "config: hud_position parsed");
    check(cfg.hud_duration_ms == 4200, "config: hud_duration_ms parsed");
    check(cfg.key_toggle_play.ctrl && !cfg.key_toggle_play.alt && cfg.key_toggle_play.shift &&
              cfg.key_toggle_play.vk == 0x7A,
          "config: Ctrl+Shift+F11 hotkey parsed");
    check(!cfg.key_next_track.ctrl && cfg.key_next_track.alt && cfg.key_next_track.vk == 0x27,
          "config: Alt+Right hotkey parsed");
}

void test_hotkey_state_machine() {
    auto cfg = vradio::default_config("C:\\temp");
    vradio::HotkeyStateMachine sm(cfg, 200);

    vradio::KeyStateSnapshot snap{};
    snap.ctrl = true;
    snap.alt = true;
    snap.keys['P'] = true;

    auto a1 = sm.poll(snap, 1000);
    check(a1.size() == 1 && a1[0] == vradio::RadioAction::TogglePlay,
          "hotkey: rising edge fires TogglePlay");

    // Held down should NOT re-fire
    auto a2 = sm.poll(snap, 1050);
    check(a2.empty(), "hotkey: held key does not repeat");

    // Release and press again within debounce window -> suppressed
    snap.keys['P'] = false;
    sm.poll(snap, 1080);
    snap.keys['P'] = true;
    auto a3 = sm.poll(snap, 1120);
    check(a3.empty(), "hotkey: debounce suppresses rapid re-trigger");

    // Release and press after debounce window -> fires again
    snap.keys['P'] = false;
    sm.poll(snap, 1150);
    snap.keys['P'] = true;
    auto a4 = sm.poll(snap, 1250);
    check(a4.size() == 1 && a4[0] == vradio::RadioAction::TogglePlay,
          "hotkey: fires cleanly after debounce");
}

void test_ring_buffer_and_ramp() {
    vradio::SpscAudioRing<1024> ring;
    constexpr size_t kTotalFrames = 20000;
    bool mismatch = false;

    std::thread producer([&]() {
        std::vector<float> buf(256 * 2);
        size_t sent = 0;
        while (sent < kTotalFrames) {
            size_t n = std::min<size_t>(256, kTotalFrames - sent);
            for (size_t i = 0; i < n; ++i) {
                float v = static_cast<float>((sent + i) % 1000) / 1000.0f;
                buf[i * 2] = v;
                buf[i * 2 + 1] = -v;
            }
            size_t pushed = ring.push(buf.data(), n);
            sent += pushed;
            if (pushed == 0) std::this_thread::yield();
        }
    });

    std::thread consumer([&]() {
        std::vector<float> out(128 * 2);
        size_t got = 0;
        while (got < kTotalFrames) {
            size_t n = std::min<size_t>(128, kTotalFrames - got);
            size_t popped = ring.pop(out.data(), n);
            for (size_t i = 0; i < popped; ++i) {
                float exp = static_cast<float>((got + i) % 1000) / 1000.0f;
                if (std::fabs(out[i * 2] - exp) > 1e-5f || std::fabs(out[i * 2 + 1] + exp) > 1e-5f) {
                    mismatch = true;
                }
            }
            got += popped;
            if (popped == 0) std::this_thread::yield();
        }
    });

    producer.join();
    consumer.join();
    check(!mismatch, "ring_buffer: SPSC concurrent push/pop integrity (20k frames)");

    vradio::GainRamp ramp(48000, 10.0f); // 480 samples
    ramp.set_target(1.0f);
    std::vector<float> ones(960 * 2, 1.0f);
    ramp.apply_stereo_inplace(ones.data(), 960);
    check(ones[0] < 0.05f && std::fabs(ones.back() - 1.0f) < 1e-4f,
          "ring_buffer: GainRamp smoothly fades 0 -> 1 without clicks");
}

void test_metadata_parsers() {
    // 1. Synthetic ID3v2.3 with TIT2 (UTF-8/Latin1), TPE1, and APIC PNG cover bytes
    std::vector<uint8_t> frames;
    auto append_id3_frame = [&](const char id[4], const std::vector<uint8_t>& payload) {
        frames.insert(frames.end(), id, id + 4);
        write_be32(frames, static_cast<uint32_t>(payload.size()));
        frames.push_back(0);
        frames.push_back(0);
        frames.insert(frames.end(), payload.begin(), payload.end());
    };
    {
        std::vector<uint8_t> p = {0x03}; // UTF-8
        const std::string t = "Vice City Sunset";
        p.insert(p.end(), t.begin(), t.end());
        append_id3_frame("TIT2", p);
    }
    {
        std::vector<uint8_t> p = {0x03};
        const std::string a = "Neon Drive";
        p.insert(p.end(), a.begin(), a.end());
        append_id3_frame("TPE1", p);
    }
    {
        std::vector<uint8_t> p = {0x00}; // ISO-8859-1 desc
        const std::string mime = "image/png";
        p.insert(p.end(), mime.begin(), mime.end());
        p.push_back(0x00); // NUL
        p.push_back(0x03); // Front cover
        p.push_back(0x00); // Empty desc NUL
        const uint8_t fake_png[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
        p.insert(p.end(), fake_png, fake_png + 8);
        append_id3_frame("APIC", p);
    }
    std::vector<uint8_t> id3 = {'I', 'D', '3', 3, 0, 0};
    write_synchsafe32(id3, static_cast<uint32_t>(frames.size()));
    id3.insert(id3.end(), frames.begin(), frames.end());

    vradio::TrackMetadata meta_id3;
    check(vradio::parse_id3v2_metadata(id3, meta_id3) &&
              meta_id3.title == "Vice City Sunset" &&
              meta_id3.artist == "Neon Drive" &&
              meta_id3.cover_bytes.size() == 8 &&
              meta_id3.cover_mime == "image/png",
          "metadata: ID3v2.3 TIT2 + TPE1 + APIC cover parsed");

    // 2. Synthetic FLAC with VORBIS_COMMENT + PICTURE
    std::vector<uint8_t> flac = {'f', 'L', 'a', 'C'};
    std::vector<uint8_t> vc;
    write_le32(vc, 4);
    vc.insert(vc.end(), {'t', 'e', 's', 't'});
    write_le32(vc, 2);
    const std::string kv1 = "TITLE=Ocean Beach";
    const std::string kv2 = "ARTIST=Leonida FM";
    write_le32(vc, static_cast<uint32_t>(kv1.size()));
    vc.insert(vc.end(), kv1.begin(), kv1.end());
    write_le32(vc, static_cast<uint32_t>(kv2.size()));
    vc.insert(vc.end(), kv2.begin(), kv2.end());

    flac.push_back(0x04); // type 4, not last
    flac.push_back(static_cast<uint8_t>((vc.size() >> 16) & 0xFF));
    flac.push_back(static_cast<uint8_t>((vc.size() >> 8) & 0xFF));
    flac.push_back(static_cast<uint8_t>(vc.size() & 0xFF));
    flac.insert(flac.end(), vc.begin(), vc.end());

    std::vector<uint8_t> pic;
    write_be32(pic, 3); // front cover
    const std::string jmime = "image/jpeg";
    write_be32(pic, static_cast<uint32_t>(jmime.size()));
    pic.insert(pic.end(), jmime.begin(), jmime.end());
    write_be32(pic, 0); // desc len
    write_be32(pic, 64);
    write_be32(pic, 64);
    write_be32(pic, 24);
    write_be32(pic, 0);
    write_be32(pic, 4);
    pic.insert(pic.end(), {0xFF, 0xD8, 0xFF, 0xE0});

    flac.push_back(0x86); // type 6 + last flag
    flac.push_back(static_cast<uint8_t>((pic.size() >> 16) & 0xFF));
    flac.push_back(static_cast<uint8_t>((pic.size() >> 8) & 0xFF));
    flac.push_back(static_cast<uint8_t>(pic.size() & 0xFF));
    flac.insert(flac.end(), pic.begin(), pic.end());

    vradio::TrackMetadata meta_flac;
    check(vradio::parse_flac_metadata(flac, meta_flac) &&
              meta_flac.title == "Ocean Beach" &&
              meta_flac.artist == "Leonida FM" &&
              meta_flac.cover_bytes.size() == 4 &&
              meta_flac.cover_mime == "image/jpeg",
          "metadata: FLAC VORBIS_COMMENT + PICTURE cover parsed");

    // 3. Truncated / malformed garbage must never crash
    std::vector<uint8_t> junk = {'I', 'D', '3', 3, 0, 0, 0x7F, 0x7F, 0x7F, 0x7F, 'T', 'I'};
    vradio::TrackMetadata meta_junk;
    check(!vradio::parse_id3v2_metadata(junk, meta_junk),
          "metadata: malformed truncated ID3 safely rejected");
}

void test_playlist_and_decoder() {
    const auto tmp = std::filesystem::temp_directory_path() / "vodka_radio_mod_unit_test";
    std::error_code ec;
    std::filesystem::remove_all(tmp, ec);
    std::filesystem::create_directories(tmp / "Vice Synth", ec);
    std::filesystem::create_directories(tmp / "Rap FR", ec);

    // Create valid 44.1 kHz WAV files and folder cover
    const auto wav1 = tmp / "Vice Synth" / "01 - Kavinsky - Nightcall.wav";
    const auto wav2 = tmp / "Vice Synth" / "02 - Midnight - Sunset.wav";
    const auto wav3 = tmp / "Rap FR" / "Test Track.wav";
    const auto bad_mp3 = tmp / "Rap FR" / "corrupt.mp3";
    check(write_test_wav(wav1, 44100, 4410), "fixture: wrote 44.1kHz stereo WAV #1");
    check(write_test_wav(wav2, 48000, 4800), "fixture: wrote 48kHz stereo WAV #2");
    check(write_test_wav(wav3, 48000, 2400), "fixture: wrote 48kHz stereo WAV #3");
    {
        std::ofstream c(tmp / "Vice Synth" / "cover.png", std::ios::binary);
        const uint8_t hdr[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
        c.write(reinterpret_cast<const char*>(hdr), 8);
    }
    {
        std::ofstream bad(bad_mp3, std::ios::binary);
        bad << "THIS IS NOT A VALID MP3 FILE";
    }

    vradio::RadioLibrary lib;
    const size_t total = lib.scan(tmp, false);
    check(lib.station_count() == 2 && total == 4, "playlist: scanned 2 folder stations (4 tracks)");
    check(lib.current_station()->name == "Rap FR", "playlist: sorted station order");
    lib.next_station();
    check(lib.current_station()->name == "Vice Synth", "playlist: next_station switches to Vice Synth");
    check(lib.current_track()->meta.artist == "Kavinsky" &&
              lib.current_track()->meta.title == "Nightcall" &&
              lib.current_track()->meta.cover_bytes.size() == 8,
          "playlist: filename fallback + folder cover.png inherited");
    lib.next_track();
    check(lib.current_track()->meta.title == "Sunset", "playlist: next_track advances");
    lib.next_track();
    check(lib.current_track()->meta.title == "Nightcall", "playlist: next_track wraps around");
    lib.prev_track();
    check(lib.current_track()->meta.title == "Sunset", "playlist: prev_track wraps backward");

    // Continuous random shuffle test: re-shuffles on wrap and never plays the same track back-to-back
    const auto shuf_dir = tmp / "ShuffleTest";
    std::filesystem::create_directories(shuf_dir);
    for (int i = 0; i < 4; ++i) {
        write_test_wav(shuf_dir / ("Track" + std::to_string(i) + ".wav"), 48000, 480);
    }
    vradio::RadioLibrary shuf_lib;
    check(shuf_lib.scan(shuf_dir, true, 12345u, "VODKA") == 4 &&
              shuf_lib.current_station()->name == "VODKA",
          "playlist: shuffle scan names root station VODKA");
    bool back_to_back_repeat = false;
    bool order_changed_across_cycles = false;
    std::vector<std::filesystem::path> first_cycle;
    for (int i = 0; i < 4; ++i) {
        first_cycle.push_back(shuf_lib.current_track()->path);
        const auto prev = shuf_lib.current_track()->path;
        shuf_lib.next_track();
        if (shuf_lib.current_track()->path == prev) back_to_back_repeat = true;
    }
    for (int cycle = 0; cycle < 8; ++cycle) {
        std::vector<std::filesystem::path> cur_cycle;
        for (int i = 0; i < 4; ++i) {
            cur_cycle.push_back(shuf_lib.current_track()->path);
            const auto prev = shuf_lib.current_track()->path;
            shuf_lib.next_track();
            if (shuf_lib.current_track()->path == prev) back_to_back_repeat = true;
        }
        if (cur_cycle != first_cycle) order_changed_across_cycles = true;
    }
    check(!back_to_back_repeat && order_changed_across_cycles,
          "playlist: continuous shuffle re-shuffles each cycle without back-to-back repeats");

    // Real Windows Media Foundation decode + 44.1 kHz -> 48 kHz resample check
    vradio::LocalAudioDecoder dec;
    std::string err;
    check(dec.open(wav1, 48000, err), "decoder: Media Foundation opened 44.1kHz WAV");
    size_t total_out_frames = 0;
    float max_abs = 0.0f;
    bool eof = false;
    std::vector<float> pcm;
    while (dec.read_stereo_frames(pcm, eof)) {
        total_out_frames += pcm.size() / 2;
        for (float s : pcm) max_abs = std::max(max_abs, std::fabs(s));
    }
    // 0.1 s at 44.1kHz resampled to 48kHz should produce ~4800 stereo frames with non-zero sine signal
    check(eof && total_out_frames >= 4700 && total_out_frames <= 4900 && max_abs > 0.3f,
          "decoder: resampled 44.1kHz -> 48kHz PCM accurately (" +
              std::to_string(total_out_frames) + " frames)");
    dec.close();

    // Corrupt file must fail cleanly without crashing
    std::string bad_err;
    bool bad_opened = dec.open(bad_mp3, 48000, bad_err);
    bool bad_decoded_frames = false;
    if (bad_opened) {
        bool beof = false;
        std::vector<float> bpcm;
        if (dec.read_stereo_frames(bpcm, beof) && !bpcm.empty()) {
            bad_decoded_frames = true;
        }
        dec.close();
    }
    check(!bad_opened || !bad_decoded_frames, "decoder: corrupt .mp3 safely rejected");

    std::filesystem::remove_all(tmp, ec);
}

void test_xapu_3d_radio_processor() {
    vradio::SpscAudioRing<32768> ring;
    vradio::XApuRadioProcessor proc(ring);
    proc.set_volume(1.0f);
    proc.set_target_station_index(2); // Target ONLY station #2 (e.g. AFROBANK FM)

    // Fill ring with 3 distinct stereo blocks of 960 frames
    std::vector<float> blk1(960 * 2);
    std::vector<float> blk2(960 * 2);
    for (size_t i = 0; i < 960; ++i) {
        blk1[i * 2] = 0.5f;
        blk1[i * 2 + 1] = -0.5f;
        blk2[i * 2] = 0.25f;
        blk2[i * 2 + 1] = -0.25f;
    }
    ring.push(blk1.data(), 960);
    ring.push(blk2.data(), 960);
    ring.push(blk2.data(), 960);

    // Activate stream 1 (MONO SFX), stream 5 (INTRO MUSIC), stream 9 (OTHER STATION #0), streams 10 & 11 (TARGET STATION #2)
    auto activate_stream = [&](uint32_t id, uint32_t ch) {
        vradio::XApuActivate a{};
        a.id.kind = 1;
        a.id.stream = id;
        a.channels = ch;
        proc.on_enqueue(&a.id);
    };
    activate_stream(1, 1);
    activate_stream(5, 2);
    activate_stream(9, 2);
    activate_stream(10, 2);
    activate_stream(11, 2);

    proc.set_enabled(true);

    // 1. Intro / loading screen (active_station == OFF): stereo intro music MUST stay 100% untouched!
    proc.update_game_radio_state(vradio::XApuRadioProcessor::kStationOff, 19);
    std::vector<float> intro_buf(960 * 2, 0.333f);
    vradio::XApuResult res_intro{};
    res_intro.id.kind = 3;
    res_intro.id.stream = 5;
    res_intro.error = 0;
    res_intro.frames = 960;
    res_intro.output_length = 960 * 8;
    res_intro.output = reinterpret_cast<uint8_t*>(intro_buf.data());
    check(!proc.on_dequeue_result(&res_intro, 900) && std::fabs(intro_buf[100] - 0.333f) < 1e-6f,
          "xapu_3d: intro/loading screen stereo music untouched (radio OFF)");

    // 2. MONO SFX/dialogue stream MUST stay 100% untouched
    std::vector<float> mono_buf(960, 0.777f);
    vradio::XApuResult res_mono{};
    res_mono.id.kind = 3;
    res_mono.id.stream = 1;
    res_mono.error = 0;
    res_mono.frames = 960;
    res_mono.output_length = 960 * 4;
    res_mono.output = reinterpret_cast<uint8_t*>(mono_buf.data());
    check(!proc.on_dequeue_result(&res_mono, 950) && std::fabs(mono_buf[100] - 0.777f) < 1e-6f,
          "xapu_3d: mono SFX/dialogue stream passed through untouched");

    // 3. Another GTA VI radio station (#0 != target #2) MUST stay 100% original GTA VI!
    proc.update_game_radio_state(0, 19);
    std::vector<float> other_buf(960 * 2, 0.444f);
    vradio::XApuResult res_other = res_intro;
    res_other.id.stream = 9;
    res_other.output = reinterpret_cast<uint8_t*>(other_buf.data());
    check(!proc.on_dequeue_result(&res_other, 980) && std::fabs(other_buf[100] - 0.444f) < 1e-6f,
          "xapu_3d: non-target radio station (#0) untouched");

    // 4. Switch wheel to TARGET station (#2): car radio stream 10 replaced, while intro/score stream 5 STILL untouched!
    proc.update_game_radio_state(2, 19);
    std::vector<float> car_buf(960 * 2, 0.999f);
    vradio::XApuResult res_car = res_intro;
    res_car.id.stream = 10;
    res_car.output = reinterpret_cast<uint8_t*>(car_buf.data());
    check(proc.on_dequeue_result(&res_car, 1000) &&
              std::fabs(car_buf[959 * 2] - 0.5f) < 0.01f &&
              std::fabs(car_buf[959 * 2 + 1] + 0.5f) < 0.01f,
          "xapu_3d: target station (#2) car radio replaced with local PCM");
    check(!proc.on_dequeue_result(&res_intro, 1002),
          "xapu_3d: pre-existing score/intro stream stays untouched even while target station plays");
    check(ring.available_read() == 1920, "xapu_3d: primary stream consumed exactly 1 block (960 frames)");

    // 5. Secondary emitter (stream 11) synced at 1.0x speed without double-pop
    std::vector<float> house_buf(960 * 2, 0.999f);
    vradio::XApuResult res_house = res_car;
    res_house.id.stream = 11;
    res_house.output = reinterpret_cast<uint8_t*>(house_buf.data());
    check(proc.on_dequeue_result(&res_house, 1005) &&
              std::fabs(house_buf[959 * 2] - 0.5f) < 0.01f &&
              ring.available_read() == 1920,
          "xapu_3d: secondary house emitter synced at 1.0x speed without double-pop");

    // 6. Player steps OUT of car (active_station == OFF): already-tagged car stream 10 keeps playing in 3D!
    proc.update_game_radio_state(vradio::XApuRadioProcessor::kStationOff, 19);
    check(proc.on_dequeue_result(&res_car, 1020),
          "xapu_3d: tagged car radio stream continues in 3D after stepping out of vehicle");

    // 7. Player switches wheel to station #1 (!= target #2): car stream 10 untags immediately!
    proc.update_game_radio_state(1, 19);
    std::fill(car_buf.begin(), car_buf.end(), 0.888f);
    check(!proc.on_dequeue_result(&res_car, 1040) && std::fabs(car_buf[500] - 0.888f) < 1e-6f,
          "xapu_3d: switching wheel away from target station immediately restores original GTA VI radio");

    // 7b. Player switches BACK to target station #2 while GTA VI reuses the EXACT SAME stream_id (10)
    //     without DEACTIVATE/ACTIVATE: stream 10 MUST re-promote to role 1, while intro stream 5 stays role 2!
    //     (Ring still has 1 queued blk2=0.25f from step 6 before the newly pushed blk1=0.5f.)
    ring.push(blk1.data(), 960);
    proc.update_game_radio_state(2, 19);
    std::fill(car_buf.begin(), car_buf.end(), 0.999f);
    check(proc.on_dequeue_result(&res_car, 1060) && std::fabs(car_buf[959 * 2] - 0.25f) < 0.01f,
          "xapu_3d: switching BACK to target station re-enables injection on reused stream_id");
    check(!proc.on_dequeue_result(&res_intro, 1062),
          "xapu_3d: intro/score stream remains untouched even after station switch round-trip");

    // 8. Regression test: scanning process memory containing a PAGE_GUARD page must NEVER raise 0x80000001
    void* guard_page = VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    check(guard_page != nullptr, "xapu_3d: allocated test guard page");
    if (guard_page) {
        DWORD oldp = 0;
        VirtualProtect(guard_page, 4096, PAGE_READWRITE | PAGE_GUARD, &oldp);
        vradio::XApuIatHookManager mgr(ring);
        std::string status;
        const bool attached = mgr.try_attach(status);
        check(!attached, "xapu_3d: try_attach safely skips PAGE_GUARD without 0x80000001");
        VirtualFree(guard_page, 0, MEM_RELEASE);
    }
}

using FnDummyTarget = int32_t(__fastcall*)(int32_t a, int32_t b);
FnDummyTarget g_dummy_trampoline = nullptr;
int32_t g_detour_hits = 0;

int32_t __fastcall dummy_detour(int32_t a, int32_t b) {
    ++g_detour_hits;
    if (a == 777) return 9999;
    return g_dummy_trampoline ? g_dummy_trampoline(a, b) : -1;
}

void test_custom_radio_station_primitives() {
    // 1. JOAAT hash verification against GTA VI audio.rpf & data.rpf measured hashes
    check(vradio::joaat_lower("radio_wktt") == 0x8aa15692u, "custom_station: joaat(radio_wktt)");
    check(vradio::joaat_lower("RADIO_WKTT_SHORT") == 0x6d6992a6u, "custom_station: joaat(radio_wktt_short)");
    check(vradio::joaat_lower("radio_afrobank_fm") == 0xf3992334u, "custom_station: joaat(radio_afrobank_fm)");
    check(vradio::joaat_lower("radio_afrobank_fm_short") == 0x337d0d6fu,
          "custom_station: joaat(radio_afrobank_fm_short)");
    check(vradio::joaat_lower("radio_vodka") == vradio::kVodkaStationNameHash,
          "custom_station: joaat(radio_vodka) matches constant");

    // 2. RadioStationSettings exact size calculation (matching 0x140f3d620)
    // Synthetic settings matching AfroBank FM structure:
    //   0x40 header + count1=2 (2*12=24) -> p2=0x58
    //   p2: count2=3 (4 + 3*8 = 28) -> p3=0x74
    //   p3: count3=1 (4 + 1*12 = 16) -> total=0x84
    std::vector<uint8_t> settings(0x84, 0);
    settings[0] = 0x10; // classId
    uint32_t locked_hidden_flags = 0x00aaaa14u; // locked (0x04) + hidden (0x10)
    std::memcpy(settings.data() + 0x01, &locked_hidden_flags, 4);
    uint32_t orig_hash = 0xf3992334u;
    int32_t orig_wpos = 1000;
    std::memcpy(settings.data() + 0x08, &orig_hash, 4);
    std::memcpy(settings.data() + 0x0C, &orig_wpos, 4);
    uint32_t c1 = 2, c2 = 3, c3 = 1;
    std::memcpy(settings.data() + 0x3C, &c1, 4);
    std::memcpy(settings.data() + 0x58, &c2, 4);
    std::memcpy(settings.data() + 0x74, &c3, 4);
    settings[0x80] = 0xAB; // sentinel byte inside array3

    check(vradio::compute_radio_station_settings_size(settings.data(), settings.size()) == 0x84,
          "custom_station: compute_radio_station_settings_size matches exact 3-array layout (0x84)");
    check(!vradio::is_station_settings_visible_on_wheel(settings.data(), settings.size()),
          "custom_station: locked+hidden station detected as non-visible");

    // Truncated buffer rejected cleanly
    check(vradio::compute_radio_station_settings_size(settings.data(), 0x70) == 0,
          "custom_station: truncated settings buffer safely rejected");

    // Clone and patch clears locked/hidden flags, writes NameHash + WheelPosition, preserves trailing arrays
    std::vector<uint8_t> cloned;
    check(vradio::clone_and_patch_station_settings(settings.data(),
                                                   settings.size(),
                                                   vradio::kVodkaStationNameHash,
                                                   vradio::kVodkaStationWheelPosition,
                                                   cloned),
          "custom_station: clone_and_patch_station_settings succeeds");
    uint32_t patched_hash = 0;
    int32_t patched_wpos = 0;
    std::memcpy(&patched_hash, cloned.data() + 0x08, 4);
    std::memcpy(&patched_wpos, cloned.data() + 0x0C, 4);
    check(cloned.size() == 0x84 &&
              vradio::is_station_settings_visible_on_wheel(cloned.data(), cloned.size()) &&
              patched_hash == vradio::kVodkaStationNameHash &&
              patched_wpos == vradio::kVodkaStationWheelPosition &&
              cloned[0x80] == 0xAB,
          "custom_station: cloned settings visible, hash=radio_vodka, wpos=500, trailing data intact");

    // 3. Config round-trip for create_custom_station + custom_station_name
    const auto cfg_text =
        "create_custom_station=1\ncustom_station_name=VODKA FM\ntarget_station_index=3\n";
    auto cfg = vradio::parse_config_text(cfg_text, std::filesystem::path("C:\\test"));
    check(cfg.create_custom_station && cfg.custom_station_name == "VODKA FM",
          "custom_station: config parses create_custom_station & custom_station_name");

    // 4. Live in-process x64 InlineHook14 trampoline verification:
    //    Emit a 16-byte position-independent x64 function:
    //    14 bytes of NOPs + `lea eax, [rcx + rdx]; ret` (8D 04 11 C3)
    void* code_page = VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    check(code_page != nullptr, "custom_station: allocated executable test function page");
    if (code_page) {
        auto* p = static_cast<uint8_t*>(code_page);
        std::array<uint8_t, 14> prologue{};
        prologue.fill(0x90);
        std::memcpy(p, prologue.data(), 14);
        p[14] = 0x8D; p[15] = 0x04; p[16] = 0x11; // lea eax, [rcx + rdx]
        p[17] = 0xC3;                             // ret
        FlushInstructionCache(GetCurrentProcess(), p, 32);

        auto fn = reinterpret_cast<FnDummyTarget>(p);
        check(fn(10, 32) == 42, "custom_station: target function returns 42 before hook");

        // Wrong expected prologue must fail cleanly without patching
        std::array<uint8_t, 14> bad_pro = prologue;
        bad_pro[0] = 0xCC;
        vradio::InlineHook14 hook;
        check(!hook.install(reinterpret_cast<uintptr_t>(p),
                            reinterpret_cast<void*>(&dummy_detour),
                            14,
                            bad_pro.data()),
              "custom_station: InlineHook14 rejects prologue mismatch");

        // Exact prologue installs, intercepts a==777, passes through normal calls via trampoline, and restores on uninstall
        g_detour_hits = 0;
        check(hook.install(reinterpret_cast<uintptr_t>(p),
                           reinterpret_cast<void*>(&dummy_detour),
                           14,
                           prologue.data()),
              "custom_station: InlineHook14 installs on verified 14-byte prologue");
        g_dummy_trampoline = reinterpret_cast<FnDummyTarget>(hook.trampoline());
        check(fn(777, 1) == 9999 && fn(10, 32) == 42 && g_detour_hits == 2,
              "custom_station: InlineHook14 intercepts custom key and forwards others via trampoline");

        hook.uninstall();
        g_dummy_trampoline = nullptr;
        g_detour_hits = 0;
        check(fn(777, 1) == 778 && g_detour_hits == 0,
              "custom_station: InlineHook14 cleanly restores original bytes on uninstall");

        VirtualFree(code_page, 0, MEM_RELEASE);
    }

    // 5. UI Radio Station Metadata extension (g_RadioAudioEntity + 0x08 / +0x10 / +0x12)
    std::vector<vradio::RadioStationUIMetadata> stock_ui = {
        {0xf3992334u, 0xf3992334u, 0x951a62e2u, 0xa9f0c7e3u, 0, 0},
        {0xf2082835u, 0xf2082835u, 0xf981d091u, 0xe9165d5eu, 0, 0},
        {0x5869fb39u, 0x5869fb39u, 0x153db6a1u, 0xa5832a72u, 0, 0},
        {0x8aa15692u, 0x8aa15692u, 0x36033d58u, 0x1f5a153cu, 0, 0},
    };
    std::vector<vradio::RadioStationUIMetadata> extended_ui;
    check(vradio::build_extended_ui_station_table(stock_ui.data(),
                                                  static_cast<uint16_t>(stock_ui.size()),
                                                  vradio::kVodkaStationNameHash,
                                                  vradio::kVodkaStationNameHash,
                                                  extended_ui),
          "custom_station: build_extended_ui_station_table appends VODKA UI entry");
    check(extended_ui.size() == 5 &&
              extended_ui[4].station_hash == vradio::kVodkaStationNameHash &&
              extended_ui[4].label_hash == vradio::kVodkaStationNameHash &&
              extended_ui[4].icon_a_hash == stock_ui[2].icon_a_hash &&
              extended_ui[4].icon_b_hash == stock_ui[2].icon_b_hash,
          "custom_station: extended UI entry has hash=radio_vodka and borrows non-adjacent stock icon");

    // Idempotency: calling again when VODKA is already present must return false
    std::vector<vradio::RadioStationUIMetadata> dup_ui;
    check(!vradio::build_extended_ui_station_table(extended_ui.data(),
                                                   static_cast<uint16_t>(extended_ui.size()),
                                                   vradio::kVodkaStationNameHash,
                                                   vradio::kVodkaStationNameHash,
                                                   dup_ui),
          "custom_station: build_extended_ui_station_table rejects duplicate VODKA entry");
    check(!vradio::build_extended_ui_station_table(nullptr, 0, vradio::kVodkaStationNameHash,
                                                   vradio::kVodkaStationNameHash, dup_ui),
          "custom_station: build_extended_ui_station_table rejects null/empty input");

    // 6. Dynamic track title & artist CText hashes for native GTA VI radio wheel display
    const uint32_t t1 = vradio::make_vodka_track_title_hash(1);
    const uint32_t t2 = vradio::make_vodka_track_title_hash(2);
    const uint32_t a1 = vradio::make_vodka_track_artist_hash(1);
    const uint32_t a2 = vradio::make_vodka_track_artist_hash(2);
    check(vradio::is_vodka_track_title_hash(t1) && vradio::is_vodka_track_title_hash(t2) && t1 != t2,
          "custom_station: dynamic track title hashes match range and rotate per track");
    check(vradio::is_vodka_track_artist_hash(a1) && vradio::is_vodka_track_artist_hash(a2) && a1 != a2,
          "custom_station: dynamic track artist hashes match range and rotate per track");
    check(!vradio::is_vodka_track_title_hash(a1) && !vradio::is_vodka_track_artist_hash(t1) &&
              !vradio::is_vodka_track_title_hash(vradio::kVodkaStationNameHash) &&
              !vradio::is_vodka_track_artist_hash(vradio::kVodkaStationNameHash),
          "custom_station: track title/artist/station hashes never collide");
}

} // namespace

int main() {
    std::cout << "=== VODKA Radio Mod — Phase 2 Offline Unit Tests ===\n";
    test_config();
    test_hotkey_state_machine();
    test_ring_buffer_and_ramp();
    test_metadata_parsers();
    test_playlist_and_decoder();
    test_xapu_3d_radio_processor();
    test_custom_radio_station_primitives();

    if (g_failed == 0) {
        std::cout << "=== ALL TESTS PASSED ===\n";
        return 0;
    }
    std::cerr << "=== FAILED: " << g_failed << " tests ===\n";
    return 1;
}
