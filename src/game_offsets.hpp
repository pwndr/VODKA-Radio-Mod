#pragma once

#include <array>
#include <cstdint>

namespace vradio {

// Build-dependent RVAs and PE fingerprint for GTA VI Xbox Scarlett build 1.0.2.1
// Provenance:
//   Binary: game_scarlett_master.exe
//   BLAKE3: b99f876b74d4a77f03af5f878223b27bd647b5c35a79d5decd9f716504239e93
//   Verified via PE header inspection and llvm-objdump disassembly on 2026-12-12.
struct GameBuildProfile {
    const char* name = "GTA VI Xbox Scarlett 1.0.2.1";
    const char* blake3 = "b99f876b74d4a77f03af5f878223b27bd647b5c35a79d5decd9f716504239e93";

    // PE header validation fields (all must match mapped image before hooking)
    uint32_t pe_offset = 0x78;
    uint16_t num_sections = 10;
    uint32_t time_date_stamp = 0x6af783d4;
    uint32_t entry_point_rva = 0x056a1ec8;
    uint32_t size_of_image = 0x0b06d000;
    uint32_t checksum = 0x072aa97f;

    // xapu.dll IAT slots (RVAs relative to mapped game_scarlett_master.exe base)
    uint32_t iat_xapu_dequeue_result_rva = 0x06794148;
    uint32_t iat_xapu_enqueue_command_rva = 0x06794158;

    // Untouched import jump thunks in .text (used to verify exact build even when VODKA hooks OUTPUT_STEP)
    uint32_t thunk_xapu_dequeue_rva = 0x05f40120;
    std::array<uint8_t, 6> thunk_xapu_dequeue_bytes = {0xFF, 0x25, 0x22, 0x40, 0x85, 0x00};
    uint32_t thunk_xapu_enqueue_rva = 0x05f40140;
    std::array<uint8_t, 6> thunk_xapu_enqueue_bytes = {0xFF, 0x25, 0x12, 0x40, 0x85, 0x00};

    // Documented RAGE audio RVAs (verified via llvm-objdump on game_scarlett_master.exe 1.0.2.1)
    uint32_t rva_mixgroup_manager = 0x0a924088;
    uint32_t rva_radio_submix_id = 0x0aa36936;
    uint32_t rva_radio_audio_entity_ptr = 0x0ab5cdf8;      // audRadioAudioEntity* global
    uint32_t rva_get_player_radio_station = 0x00127200;    // RadioStation* (*)(audRadioAudioEntity*)
    uint32_t rva_get_station_index = 0x017f1ff0;           // int32_t (*)(audRadioAudioEntity*, RadioStation*)
    uint32_t radio_entity_ui_stations_ptr_off = 0x08;      // RadioStationUIMetadata* m_UIStations.m_Elements (0x144c07e20)
    uint32_t radio_entity_ui_stations_count_off = 0x10;    // uint16_t m_UIStations.m_Count (loaded from data.rpf PSIN 0x3370f46b)
    uint32_t radio_entity_ui_stations_cap_off = 0x12;      // uint16_t m_UIStations.m_Capacity
    uint32_t radio_entity_stations_off = 0x40;             // audRadioStation* m_Stations[256]
    uint32_t radio_entity_station_count_off = 0x840;       // int32_t m_TotalStations (live: 141)
    uint32_t radio_entity_wheel_count_off = 0x964;         // int32_t m_NumWheelStations (visible stations)
    uint32_t radio_entity_dirty_flag_off = 0x978;          // uint8_t m_StationsDirty (triggers qsort + recount)
    uint32_t radio_station_size = 0x660;                   // sizeof(audRadioStation)
    uint32_t radio_station_settings_off = 0x360;           // RadioStationSettings* audRadioStation::m_Settings

    // Custom VODKA station registration & CText display name hooks (verified via llvm-objdump 2026-12-12)
    uint32_t rva_register_radio_list = 0x01984310;         // void (*)(audRadioAudioEntity*, RadioStationList*)
    uint32_t rva_radio_station_ctor = 0x01984410;          // void* (*)(audRadioStation*, const RadioStationSettings*)
    uint32_t rva_radio_station_init = 0x0242ecb0;          // void (*)(audRadioStation*)
    uint32_t rva_rage_alloc = 0x04f97130;                  // void* (*)(size_t size) -> 16-byte aligned RAGE alloc
    uint32_t rva_ctext_find_entry = 0x03758400;            // void* (*)(int32_t count, void* slots, uint32_t hash)
    uint32_t rva_simple_text_entry_vtable = 0x06501a20;    // SimpleTextEntry vtable ({dtor, GetText, ...})
    uint32_t rva_simple_text_entry_gettext = 0x03756770;   // SimpleTextEntry::GetText (vtable[+0x8])
    uint32_t rva_get_track_title_hash = 0x04c0bbd0;        // uint32_t (*)(const void* veh_ref) -> "%dS" CText hash
    uint32_t rva_get_track_artist_hash = 0x04c0bd00;       // uint32_t (*)(const void* veh_ref) -> "%dA" CText hash

    std::array<uint8_t, 9> get_player_radio_prologue = {
        0x48, 0x83, 0xEC, 0x28, 0xE8, 0x57, 0xD3, 0xEA, 0x04
    };
    // 16-byte position-independent prologue of RegisterRadioList (0x141984310)
    std::array<uint8_t, 16> register_radio_list_prologue = {
        0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54,
        0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x58
    };
    // 14-byte position-independent prologue of CTextDatabase::FindEntry (0x143758400)
    std::array<uint8_t, 14> ctext_find_entry_prologue = {
        0x41, 0x57, 0x41, 0x56, 0x41, 0x54, 0x56, 0x57,
        0x55, 0x53, 0x48, 0x83, 0xEC, 0x30
    };
    // 17-byte position-independent prologue shared by GetCurrentTrackTitleHash (0x144c0bbd0)
    // and GetCurrentTrackArtistHash (0x144c0bd00).
    std::array<uint8_t, 17> get_track_hash_prologue = {
        0x56, 0x48, 0x83, 0xEC, 0x50, 0x48, 0x8B, 0x01,
        0x48, 0x8B, 0x49, 0x08, 0x48, 0x89, 0x44, 0x24, 0x28
    };
};

inline constexpr GameBuildProfile kBuild1021{};

} // namespace vradio
