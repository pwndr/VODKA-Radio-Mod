#pragma once

#include "game_offsets.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace vradio {

// Jenkins One-At-A-Time hash (lowercase), matching GTA VI's atStringHash (0x144fc2180).
constexpr uint32_t joaat_lower(std::string_view s) noexcept {
    uint32_t h = 0;
    for (char ch : s) {
        unsigned char c = static_cast<unsigned char>(ch);
        if (c >= 'A' && c <= 'Z') c = static_cast<unsigned char>(c - 'A' + 'a');
        h += c;
        h += (h << 10);
        h ^= (h >> 6);
    }
    h += (h << 3);
    h ^= (h >> 11);
    h += (h << 15);
    return h;
}

inline constexpr uint32_t kVodkaStationNameHash = joaat_lower("radio_vodka");
inline constexpr uint32_t kVodkaStationShortHash = joaat_lower("radio_vodka_short");
inline constexpr int32_t kVodkaStationWheelPosition = 500; // Before AfroBank FM (1000)

// Reserved dynamic CText hash ranges for the active MP3 song title & artist under VODKA.
// Rotating the low 8 bits on each track change ensures GTA VI's wheel UI refreshes cached labels.
inline constexpr uint32_t kVodkaTrackTitleHashBase = 0x7A4F1000u;
inline constexpr uint32_t kVodkaTrackArtistHashBase = 0x7A4F2000u;
inline constexpr uint32_t kVodkaTrackHashMask = 0xFFFFFF00u;

constexpr uint32_t make_vodka_track_title_hash(uint32_t seq) noexcept {
    return kVodkaTrackTitleHashBase | (seq & 0xFFu);
}
constexpr uint32_t make_vodka_track_artist_hash(uint32_t seq) noexcept {
    return kVodkaTrackArtistHashBase | (seq & 0xFFu);
}
constexpr bool is_vodka_track_title_hash(uint32_t h) noexcept {
    return (h & kVodkaTrackHashMask) == kVodkaTrackTitleHashBase;
}
constexpr bool is_vodka_track_artist_hash(uint32_t h) noexcept {
    return (h & kVodkaTrackHashMask) == kVodkaTrackArtistHashBase;
}

static_assert(joaat_lower("radio_wktt") == 0x8aa15692u, "joaat mismatch for radio_wktt");
static_assert(joaat_lower("radio_afrobank_fm") == 0xf3992334u, "joaat mismatch for radio_afrobank_fm");
static_assert(kVodkaStationNameHash == 0xd9b528bdu, "joaat mismatch for radio_vodka");

// Pure function matching game_scarlett_master.exe 0x140f3d620 (RadioStationSettings::ParseVariableFields).
// Computes the exact total byte size of a RadioStationSettings object (header + 3 variable-length arrays).
// Returns 0 if invalid, truncated, or implausibly large (> max_bytes).
size_t compute_radio_station_settings_size(const uint8_t* data, size_t max_bytes) noexcept;

// Pure check matching 0x141dff2a2 / 0x14245daca: returns true if a RadioStationSettings is visible on the wheel.
bool is_station_settings_visible_on_wheel(const uint8_t* settings, size_t size) noexcept;

// Pure helper: clones a valid template RadioStationSettings, clears locked/hidden flag bits,
// sets NameHash (+0x08) and WheelPosition (+0x0C), and preserves Genre/TrackLists (+0x10..end).
bool clone_and_patch_station_settings(const uint8_t* src,
                                      size_t max_bytes,
                                      uint32_t new_name_hash,
                                      int32_t new_wheel_pos,
                                      std::vector<uint8_t>& out);

// Exact 24-byte layout of GTA VI's UI radio station metadata entry (PSO 0x12abb913 inside root 0x3370f46b,
// verified via 0x141dff2e2, 0x144c07e20, 0x142462970, and data.rpf @ 0x1ada2000).
struct RadioStationUIMetadata {
    uint32_t station_hash = 0;  // +0x00: matches RadioStationSettings::NameHash
    uint32_t label_hash = 0;    // +0x04: CText key passed to CTextDatabase::FindEntry
    uint32_t icon_a_hash = 0;   // +0x08: icon texture/dict hash A
    uint32_t icon_b_hash = 0;   // +0x0C: icon texture/dict hash B
    uint32_t extra_hash = 0;    // +0x10: optional hash (0 for all stock stations)
    uint32_t reserved = 0;      // +0x14: padding (0)
};
static_assert(sizeof(RadioStationUIMetadata) == 0x18, "RadioStationUIMetadata size mismatch");

// Pure helper: builds an extended copy of `m_UIStations` appending `new_station_hash` (with `new_label_hash`
// and a valid loaded icon borrowed from a non-adjacent stock station). Returns false if invalid or already present.
bool build_extended_ui_station_table(const RadioStationUIMetadata* existing,
                                     uint16_t count,
                                     uint32_t new_station_hash,
                                     uint32_t new_label_hash,
                                     std::vector<RadioStationUIMetadata>& out);

// RAII x64 14-byte absolute inline trampoline hook (`FF 25 00 00 00 00 <abs64>`).
// Requires `patch_len >= 14` bytes of position-independent instructions (zero RIP-relative operands).
class InlineHook14 {
public:
    InlineHook14() = default;
    ~InlineHook14();

    InlineHook14(const InlineHook14&) = delete;
    InlineHook14& operator=(const InlineHook14&) = delete;

    // Verifies `expected_prologue` matches `target` before patching.
    // `expected_prologue` may be nullptr to skip verification (tests only).
    bool install(uintptr_t target,
                 void* detour,
                 size_t patch_len,
                 const uint8_t* expected_prologue = nullptr);
    void uninstall() noexcept;

    bool is_installed() const noexcept { return installed_.load(std::memory_order_acquire); }
    void* trampoline() const noexcept { return trampoline_; }

private:
    uintptr_t target_ = 0;
    size_t patch_len_ = 0;
    std::vector<uint8_t> saved_bytes_;
    void* trampoline_ = nullptr;
    std::atomic<bool> installed_{false};
};

// Manages creating a dedicated "VODKA" radio station inside GTA VI's native radio wheel:
// 1. Hooks CTextDatabase::FindEntry (0x143758400) so `radio_vodka` and `radio_vodka_short`
//    resolve natively to the configured station name ("VODKA") via GTA VI's SimpleTextEntry vtable.
// 2. Hooks RegisterRadioList (0x141984310) to append the cloned+patched VODKA audRadioStation
//    during audRadioAudioEntity::Init (before qsort and audRadioStation::Init).
// 3. Supports a safe post-Init fallback called on the game's audio thread if attached after Init.
class CustomRadioStationManager {
public:
    CustomRadioStationManager() = default;
    ~CustomRadioStationManager();

    CustomRadioStationManager(const CustomRadioStationManager&) = delete;
    CustomRadioStationManager& operator=(const CustomRadioStationManager&) = delete;

    void set_station_name(const std::string& name);
    void set_current_track_info(const std::string& title, const std::string& artist);

    // Installs CText + RegisterRadioList + Track Title/Artist hooks against game_scarlett_master.exe 1.0.2.1.
    bool attach(uintptr_t title_base, std::string& status_out);
    void detach() noexcept;

    // Called from audio thread if RegisterRadioList already ran before DLL attached.
    // Safe to call repeatedly; no-ops once registered.
    bool ensure_registered_post_init(void* radio_entity) noexcept;

    void* custom_station_ptr() const noexcept { return vodka_station_.load(std::memory_order_acquire); }
    bool is_station_registered() const noexcept { return vodka_station_.load(std::memory_order_acquire) != nullptr; }
    bool is_ctext_hooked() const noexcept { return ctext_hook_.is_installed(); }
    bool is_register_hooked() const noexcept { return register_hook_.is_installed(); }
    bool is_track_meta_hooked() const noexcept { return track_title_hook_.is_installed() && track_artist_hook_.is_installed(); }
    uint64_t ctext_hits() const noexcept { return ctext_hits_.load(std::memory_order_relaxed); }
    uint64_t track_meta_hits() const noexcept { return track_meta_hits_.load(std::memory_order_relaxed); }
    bool is_ui_metadata_registered() const noexcept { return ui_meta_registered_.load(std::memory_order_acquire); }
    uint16_t ui_metadata_count() const noexcept { return ui_meta_count_.load(std::memory_order_acquire); }

private:
    bool create_and_append_station(void* radio_entity, bool call_init_and_dirty) noexcept;
    bool append_ui_station_metadata(void* radio_entity) noexcept;
    bool is_player_on_vodka_station_now() const noexcept;

    static void __fastcall hooked_register_radio_list(void* radio_entity, void* station_list);
    static void* __fastcall hooked_ctext_find_entry(int32_t count, void* slots, uint32_t label_hash);
    static uint32_t __fastcall hooked_get_track_title_hash(const void* veh_ref);
    static uint32_t __fastcall hooked_get_track_artist_hash(const void* veh_ref);

    InlineHook14 ctext_hook_;
    InlineHook14 register_hook_;
    InlineHook14 track_title_hook_;
    InlineHook14 track_artist_hook_;
    std::atomic<uintptr_t> title_base_{0};
    std::atomic<void*> vodka_station_{nullptr};
    std::atomic<uint64_t> ctext_hits_{0};
    std::atomic<uint64_t> track_meta_hits_{0};
    std::atomic<uint32_t> track_seq_{0};
    std::atomic<bool> has_track_meta_{false};
    std::atomic<bool> ui_meta_registered_{false};
    std::atomic<uint16_t> ui_meta_count_{0};
    std::atomic<bool> post_init_attempted_{false};

    // Persistent UTF-8 station display string (kept valid for process lifetime)
    std::string station_name_ = "VODKA";
};

} // namespace vradio
