# VODKA Radio Mod (`v1.0.0`)
portwatch-verify-irvzbogmesvp
A native C++20 custom local radio station mod for **GTA VI Xbox Scarlett (`1.0.2.1`)** running on **VODKA `0.6.3`** (Windows x64).

It registers a dedicated **VODKA** radio station directly inside GTA VI's native radio wheel, plays your own local audio files through the game's 3D `XApu` audio pipeline (preserving vehicle acoustics, open-door attenuation, and interior spatialization without modifying any `.rpf` archives), displays the live track title and artist in the native wheel, and renders a zero-D3D12-hook Liquid Glass cover-art toast.

---

## Features

- **Dedicated Native Radio Station (`VODKA`)**: Clones a valid `RadioStationSettings` template, appends an `audRadioStation` entry during `RegisterRadioList`, extends GTA VI's UI station metadata table (`g_RadioAudioEntity + 0x08`), and resolves the station label via `CTextDatabase::FindEntry`. All 22 stock GTA VI radio stations, intro music, mission scores, dialogue, and SFX remain untouched.
- **Native Wheel Song Title & Artist**: Hooks `GetCurrentTrackTitleHash` (`%dS`) and `GetCurrentTrackArtistHash` (`%dA`) strictly while the player is tuned to `VODKA`, replacing the template track labels with the live local MP3/FLAC/OGG title and artist.
- **True 3D RAGE Spatial Audio**: Hooks the `xapu.dll` IAT slots on `game_scarlett_master.exe` to inject resampled 48 kHz stereo PCM into the active `VODKA` radio stream only.
- **Continuous Random Shuffle**: Shuffles local tracks across every cycle with automatic re-shuffle and no back-to-back repeats (`shuffle=1` by default).
- **Liquid Glass Now-Playing HUD**: Transparent click-through layered window (`WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_NOACTIVATE`) with frosted glass styling, subtle cover-art diffusion tint, and cached 32-bit DIB spring animation. Zero D3D12 hooks (compatible with Borderless Fullscreen, DLSS, FSR, and Frame Generation).
- **100% Local & Offline**: Reads only user-owned local files (`.mp3`, `.flac`, `.ogg`, `.opus`, `.wav`, `.m4a`, `.aac`). Zero network DLL imports.

---

## Compatibility

| Component | Target |
| :--- | :--- |
| OS | Windows 10 / 11 (x64) |
| Launcher | VODKA `0.6.3` |
| Game Binary | `game_scarlett_master.exe` v`1.0.2.1` (PE fingerprint verified before hooking) |
| Audio Formats | `.mp3`, `.flac`, `.ogg`, `.opus`, `.wav`, `.m4a`, `.aac` (decoded via Windows Media Foundation) |

---

## Installation

1. Make sure `vodka.exe` is completely closed.
2. Download `vodka-radio-mod-v1.0.0.zip` from Releases and verify its SHA-256 checksum (see below).
3. Extract the archive into your VODKA root directory so the layout matches:
   ```text
   <Vodka>\
     mods\
       vodka_radio_mod.dll
       vodka_radio_mod.ini
       music\
         PUT_YOUR_AUDIO_FILES_HERE.txt
   ```
4. Place your local audio files inside `<Vodka>\mods\music\`.
   - Embedded ID3v2 / FLAC / Ogg metadata and cover art are parsed automatically.
   - Optional: drop a `cover.jpg` or `cover.png` in the folder, or organize tracks into subfolders for multiple stations.
5. Launch VODKA normally. Do **not** press `Ctrl+Alt+P` during loading (`auto_start=1` arms playback automatically).
6. Enter any vehicle, open the radio wheel, and select **VODKA** (slot 0, right before AfroBank FM).

---

## Hotkeys

All keybindings can be customized in `mods\vodka_radio_mod.ini` (defaults avoid VODKA hotkeys `F5`-`F10`, `[`, `]`, `Alt+Enter`, `Backspace`):

| Default Hotkey | Action |
| :--- | :--- |
| `Ctrl + Alt + Right` | Next track |
| `Ctrl + Alt + Left` | Previous track |
| `Ctrl + Alt + P` | Pause / Resume playback |
| `Ctrl + Alt + S` | Switch to next subfolder station |
| `Ctrl + Alt + Up` / `Down` | Volume +5% / -5% |
| `Ctrl + Alt + H` | Show Liquid Glass cover HUD |
| `Ctrl + Alt + M` | Mute / Unmute other game audio sessions |
| `Ctrl + Alt + B` | Bind to current station (only when `create_custom_station=0`) |

---

## Configuration (`mods\vodka_radio_mod.ini`)

```ini
[radio]
music_dir=music
audio_mode=realistic
create_custom_station=1
custom_station_name=VODKA
target_station_index=-1
volume=0.75
shuffle=1
auto_start=1
hud_enabled=1
hud_duration_ms=3500
hud_position=top_center
duck_game_on_play=0
game_duck_volume=0.15
```

- `audio_mode`: `realistic` (3D in-game radio only), `auto` (3D in-game radio + desktop preview fallback), or `wasapi` (standalone desktop output).
- `custom_station_name`: Display name shown in the native GTA VI radio wheel and HUD.
- `hud_position`: `top_center`, `top_right`, or `top_left`.

---

## Building from Source

Requires CMake 3.24+, Ninja, and `llvm-mingw` (Clang UCRT x86_64):

```powershell
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release
.\build\vodka_radio_tests.exe
```

Targets produced:
- `build\vodka_radio_mod.dll` — Game mod DLL (statically linked runtime, zero extra dependencies)
- `build\vodka_radio_tests.exe` — Offline unit test suite (67 tests, no game required)
- `build\vodka_radio_preview.exe` — Standalone offline desktop preview for testing audio, metadata, and the Liquid Glass HUD without launching the game

---

## Uninstall

Remove `mods\vodka_radio_mod.dll`, `mods\vodka_radio_mod.ini`, and `mods\vodka_radio_mod.log`. No game files or `.rpf` archives are modified.

---

## Release Checksums (SHA-256)

```text
8ECFE87C5E326C6AA689EB57B93D0879A2EA1F449860E821770EFF893F32C3AE  vodka-radio-mod-v1.0.0.zip
4E98155FB6FF0695DE343669851BBFE4FE8D55DA7B7EF82A8126C5739003B55F  mods/vodka_radio_mod.dll
EAF8BE3FBE5B6AFF8846156F9B9E0187B1B36978624374030011F1228171FF5F  mods/vodka_radio_mod.ini
```

Verify on Windows (PowerShell):

```powershell
Get-FileHash -Algorithm SHA256 .\vodka-radio-mod-v1.0.0.zip
```
