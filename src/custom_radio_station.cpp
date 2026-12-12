#include "custom_radio_station.hpp"

#include <windows.h>

#include <algorithm>
#include <cstring>
#include <sstream>

namespace vradio {

namespace {

// Exact layout of GTA VI's SimpleTextEntry (verified via 0x145946c40 & 0x143756770):
//   +0x00: vtable pointer (title_base + 0x06501a20, vtable[+0x8] = 0x143756770)
//   +0x08: const char* text (NUL-terminated UTF-8)
struct alignas(16) RageSimpleTextEntry {
    void* vtable;
    const char* text;
};

static_assert(sizeof(RageSimpleTextEntry) == 16, "RageSimpleTextEntry size mismatch");

// Persistent buffers that outlive detach() so GTA VI can never dereference freed pointers on shutdown.
alignas(16) RageSimpleTextEntry g_vodka_text_entry{nullptr, "VODKA"};
char g_vodka_station_name_buf[64] = "VODKA";

// Double-buffered live MP3 title & artist entries (lock-free publication to GTA VI's UI thread).
alignas(16) RageSimpleTextEntry g_vodka_title_entries[2] = {{nullptr, "VODKA"}, {nullptr, "VODKA"}};
alignas(16) RageSimpleTextEntry g_vodka_artist_entries[2] = {{nullptr, ""}, {nullptr, ""}};
char g_vodka_title_bufs[2][128] = {"VODKA", "VODKA"};
char g_vodka_artist_bufs[2][128] = {"", ""};
std::atomic<uint32_t> g_vodka_track_buf_idx{0};

alignas(16) uint8_t g_vodka_settings_buf[4096]{};
std::atomic<size_t> g_vodka_settings_size{0};

std::atomic<CustomRadioStationManager*> g_custom_mgr{nullptr};

using FnRegisterRadioList = void(__fastcall*)(void* radio_entity, void* station_list);
using FnCTextFindEntry = void*(__fastcall*)(int32_t count, void* slots, uint32_t label_hash);
using FnGetTrackTextHash = uint32_t(__fastcall*)(const void* veh_ref);
using FnGetPlayerRadioStation = void*(__fastcall*)(void* radio_entity);
using FnRageAlloc = void*(__fastcall*)(size_t size);
using FnRadioStationCtor = void*(__fastcall*)(void* station_mem, const void* settings);
using FnRadioStationInit = void(__fastcall*)(void* station_ptr);

std::atomic<FnRegisterRadioList> g_orig_register_radio_list{nullptr};
std::atomic<FnCTextFindEntry> g_orig_ctext_find_entry{nullptr};
std::atomic<FnGetTrackTextHash> g_orig_get_track_title_hash{nullptr};
std::atomic<FnGetTrackTextHash> g_orig_get_track_artist_hash{nullptr};

bool is_safe_readable(uintptr_t addr, size_t size) noexcept {
    if (addr < 0x10000ULL || size == 0) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<const void*>(addr), &mbi, sizeof(mbi)) == 0) return false;
    if (mbi.State != MEM_COMMIT) return false;
    if ((mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) return false;
    const DWORD p = mbi.Protect & 0xFF;
    const bool ok = (p == PAGE_READONLY || p == PAGE_READWRITE || p == PAGE_EXECUTE_READ ||
                     p == PAGE_EXECUTE_READWRITE || p == PAGE_WRITECOPY || p == PAGE_EXECUTE_WRITECOPY);
    if (!ok) return false;
    const uintptr_t region_end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    return (addr + size) <= region_end;
}

bool safe_read_bytes(uintptr_t addr, void* out, size_t size) noexcept {
    if (!is_safe_readable(addr, size)) return false;
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<LPCVOID>(addr), out, size, &got) != 0 &&
           got == size;
}

void write_abs_jmp14(uint8_t* dst, uintptr_t target) noexcept {
    // jmp qword ptr [rip + 0] ; dq target
    dst[0] = 0xFF;
    dst[1] = 0x25;
    dst[2] = 0x00;
    dst[3] = 0x00;
    dst[4] = 0x00;
    dst[5] = 0x00;
    std::memcpy(dst + 6, &target, sizeof(target));
}

} // namespace

size_t compute_radio_station_settings_size(const uint8_t* data, size_t max_bytes) noexcept {
    // Mirrors 0x140f3d620 (RadioStationSettings::ParseVariableFields) exactly.
    if (!data || max_bytes < 0x44) return 0;
    if (data[0] != 0x10) return 0; // classId must be 0x10 (RadioStationSettings)

    uint32_t count1 = 0;
    std::memcpy(&count1, data + 0x3C, sizeof(count1));
    if (count1 > 512) return 0;

    const size_t p2_off = (count1 > 0) ? (0x40u + static_cast<size_t>(count1) * 12u) : 0x40u;
    if (p2_off + 4u > max_bytes) return 0;

    uint32_t count2 = 0;
    std::memcpy(&count2, data + p2_off, sizeof(count2));
    if (count2 > 512) return 0;

    const size_t p2_data = (p2_off + 7u) & ~size_t(3u);
    const size_t p3_off = (count2 > 0) ? (p2_data + static_cast<size_t>(count2) * 8u) : (p2_off + 4u);
    if (p3_off + 4u > max_bytes) return 0;

    uint32_t count3 = 0;
    std::memcpy(&count3, data + p3_off, sizeof(count3));
    if (count3 > 512) return 0;

    const size_t p3_data = (p3_off + 7u) & ~size_t(3u);
    const size_t end_off = (count3 > 0) ? (p3_data + static_cast<size_t>(count3) * 12u) : (p3_off + 4u);
    if (end_off < 0x44u || end_off > max_bytes) return 0;
    return end_off;
}

bool is_station_settings_visible_on_wheel(const uint8_t* settings, size_t size) noexcept {
    if (!settings || size < 0x10 || settings[0] != 0x10) return false;
    uint32_t flags = 0;
    std::memcpy(&flags, settings + 0x01, sizeof(flags));
    const bool locked = (flags & 0x0Cu) == 0x04u;
    const bool hidden = (flags & 0x30u) == 0x10u;
    return !locked && !hidden;
}

bool clone_and_patch_station_settings(const uint8_t* src,
                                      size_t max_bytes,
                                      uint32_t new_name_hash,
                                      int32_t new_wheel_pos,
                                      std::vector<uint8_t>& out) {
    const size_t sz = compute_radio_station_settings_size(src, max_bytes);
    if (sz == 0) return false;

    out.assign(src, src + sz);

    // Ensure unlocked and visible on the radio wheel:
    //   locked iff (flags & 0x0C) == 0x04
    //   hidden iff (flags & 0x30) == 0x10
    uint32_t flags = 0;
    std::memcpy(&flags, out.data() + 0x01, sizeof(flags));
    if ((flags & 0x0Cu) == 0x04u) flags &= ~0x0Cu;
    if ((flags & 0x30u) == 0x10u) flags &= ~0x30u;
    std::memcpy(out.data() + 0x01, &flags, sizeof(flags));

    std::memcpy(out.data() + 0x08, &new_name_hash, sizeof(new_name_hash));
    std::memcpy(out.data() + 0x0C, &new_wheel_pos, sizeof(new_wheel_pos));
    return true;
}

bool build_extended_ui_station_table(const RadioStationUIMetadata* existing,
                                     uint16_t count,
                                     uint32_t new_station_hash,
                                     uint32_t new_label_hash,
                                     std::vector<RadioStationUIMetadata>& out) {
    if (!existing || count == 0 || count > 200 || new_station_hash == 0 || new_label_hash == 0) {
        return false;
    }
    for (uint16_t i = 0; i < count; ++i) {
        if (existing[i].station_hash == new_station_hash) {
            return false; // Already registered
        }
    }

    // Borrow a guaranteed-loaded icon pair from a station opposite slot 0 so VODKA has a distinct
    // tile right next to AfroBank FM (slot 1) and Worldwide FM (last slot).
    uint16_t icon_src_idx = (count >= 4) ? static_cast<uint16_t>(count / 2) : 0;
    if (existing[icon_src_idx].icon_a_hash == 0 && existing[icon_src_idx].icon_b_hash == 0) {
        icon_src_idx = 0;
    }

    out.assign(existing, existing + count);
    RadioStationUIMetadata entry{};
    entry.station_hash = new_station_hash;
    entry.label_hash = new_label_hash;
    entry.icon_a_hash = existing[icon_src_idx].icon_a_hash;
    entry.icon_b_hash = existing[icon_src_idx].icon_b_hash;
    entry.extra_hash = 0;
    entry.reserved = 0;
    out.push_back(entry);
    return true;
}

InlineHook14::~InlineHook14() {
    uninstall();
}

bool InlineHook14::install(uintptr_t target,
                           void* detour,
                           size_t patch_len,
                           const uint8_t* expected_prologue) {
    if (installed_.load(std::memory_order_acquire)) return true;
    if (target == 0 || !detour || patch_len < 14 || patch_len > 32) return false;

    std::vector<uint8_t> current(patch_len);
    if (!safe_read_bytes(target, current.data(), patch_len)) return false;
    if (expected_prologue && std::memcmp(current.data(), expected_prologue, patch_len) != 0) {
        return false;
    }

    // Allocate executable trampoline: [original patch_len bytes] + [14-byte abs jmp back]
    const size_t stub_size = patch_len + 14;
    void* stub = VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!stub) return false;

    auto* stub_bytes = static_cast<uint8_t*>(stub);
    std::memcpy(stub_bytes, current.data(), patch_len);
    write_abs_jmp14(stub_bytes + patch_len, target + patch_len);

    DWORD old_stub_prot = 0;
    if (!VirtualProtect(stub, 64, PAGE_EXECUTE_READ, &old_stub_prot)) {
        VirtualFree(stub, 0, MEM_RELEASE);
        return false;
    }
    FlushInstructionCache(GetCurrentProcess(), stub, stub_size);

    DWORD old_prot = 0;
    if (!VirtualProtect(reinterpret_cast<void*>(target), patch_len, PAGE_EXECUTE_READWRITE, &old_prot)) {
        VirtualFree(stub, 0, MEM_RELEASE);
        return false;
    }

    auto* target_bytes = reinterpret_cast<uint8_t*>(target);
    write_abs_jmp14(target_bytes, reinterpret_cast<uintptr_t>(detour));
    for (size_t i = 14; i < patch_len; ++i) {
        target_bytes[i] = 0x90; // NOP padding for clean disassembly
    }

    DWORD dummy = 0;
    VirtualProtect(reinterpret_cast<void*>(target), patch_len, old_prot, &dummy);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(target), patch_len);

    target_ = target;
    patch_len_ = patch_len;
    saved_bytes_ = std::move(current);
    trampoline_ = stub;
    installed_.store(true, std::memory_order_release);
    return true;
}

void InlineHook14::uninstall() noexcept {
    if (!installed_.exchange(false, std::memory_order_acq_rel)) return;

    if (target_ != 0 && !saved_bytes_.empty()) {
        DWORD old_prot = 0;
        if (VirtualProtect(reinterpret_cast<void*>(target_), patch_len_, PAGE_EXECUTE_READWRITE, &old_prot)) {
            std::memcpy(reinterpret_cast<void*>(target_), saved_bytes_.data(), patch_len_);
            DWORD dummy = 0;
            VirtualProtect(reinterpret_cast<void*>(target_), patch_len_, old_prot, &dummy);
            FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(target_), patch_len_);
        }
    }
    // Intentionally keep `trampoline_` executable if threads could still be unwinding through it
    // unless process is shutting down; only free when not active in live game hooks.
    target_ = 0;
    patch_len_ = 0;
}

CustomRadioStationManager::~CustomRadioStationManager() {
    detach();
}

void CustomRadioStationManager::set_station_name(const std::string& name) {
    std::string clean = name.empty() ? "VODKA" : name;
    if (clean.size() >= sizeof(g_vodka_station_name_buf)) {
        clean.resize(sizeof(g_vodka_station_name_buf) - 1);
    }
    station_name_ = clean;
    std::memcpy(g_vodka_station_name_buf, clean.c_str(), clean.size() + 1);
    g_vodka_text_entry.text = g_vodka_station_name_buf;
}

void CustomRadioStationManager::set_current_track_info(const std::string& title, const std::string& artist) {
    std::string clean_title = title.empty() ? station_name_ : title;
    std::string clean_artist = artist;
    if (clean_title.size() >= sizeof(g_vodka_title_bufs[0])) {
        clean_title.resize(sizeof(g_vodka_title_bufs[0]) - 1);
    }
    if (clean_artist.size() >= sizeof(g_vodka_artist_bufs[0])) {
        clean_artist.resize(sizeof(g_vodka_artist_bufs[0]) - 1);
    }

    const uint32_t next_idx = 1u - (g_vodka_track_buf_idx.load(std::memory_order_relaxed) & 1u);
    std::memcpy(g_vodka_title_bufs[next_idx], clean_title.c_str(), clean_title.size() + 1);
    std::memcpy(g_vodka_artist_bufs[next_idx], clean_artist.c_str(), clean_artist.size() + 1);
    g_vodka_title_entries[next_idx].text = g_vodka_title_bufs[next_idx];
    g_vodka_artist_entries[next_idx].text = g_vodka_artist_bufs[next_idx];

    g_vodka_track_buf_idx.store(next_idx, std::memory_order_release);
    track_seq_.fetch_add(1, std::memory_order_acq_rel);
    has_track_meta_.store(true, std::memory_order_release);
}

bool CustomRadioStationManager::attach(uintptr_t title_base, std::string& status_out) {
    if (title_base == 0) {
        status_out = "CustomStation: null title_base";
        return false;
    }

    // Verify SimpleTextEntry vtable[+0x8] == SimpleTextEntry::GetText (0x143756770)
    const uintptr_t vtable_addr = title_base + kBuild1021.rva_simple_text_entry_vtable;
    uintptr_t gettext_fn = 0;
    if (!safe_read_bytes(vtable_addr + 0x8, &gettext_fn, sizeof(gettext_fn)) ||
        gettext_fn != title_base + kBuild1021.rva_simple_text_entry_gettext) {
        status_out = "CustomStation: SimpleTextEntry vtable mismatch (skipped)";
        return false;
    }

    g_vodka_text_entry.vtable = reinterpret_cast<void*>(vtable_addr);
    g_vodka_text_entry.text = g_vodka_station_name_buf;
    for (int i = 0; i < 2; ++i) {
        g_vodka_title_entries[i].vtable = reinterpret_cast<void*>(vtable_addr);
        g_vodka_title_entries[i].text = g_vodka_title_bufs[i];
        g_vodka_artist_entries[i].vtable = reinterpret_cast<void*>(vtable_addr);
        g_vodka_artist_entries[i].text = g_vodka_artist_bufs[i];
    }
    title_base_.store(title_base, std::memory_order_release);
    g_custom_mgr.store(this, std::memory_order_release);

    // 1. Install CTextDatabase::FindEntry hook (14-byte clean prologue)
    const uintptr_t ctext_addr = title_base + kBuild1021.rva_ctext_find_entry;
    if (!ctext_hook_.install(ctext_addr,
                             reinterpret_cast<void*>(&CustomRadioStationManager::hooked_ctext_find_entry),
                             kBuild1021.ctext_find_entry_prologue.size(),
                             kBuild1021.ctext_find_entry_prologue.data())) {
        g_custom_mgr.store(nullptr, std::memory_order_release);
        status_out = "CustomStation: CTextDatabase::FindEntry prologue check/hook failed";
        return false;
    }
    g_orig_ctext_find_entry.store(reinterpret_cast<FnCTextFindEntry>(ctext_hook_.trampoline()),
                                  std::memory_order_release);

    // 2. Install RegisterRadioList hook (16-byte clean prologue)
    const uintptr_t reg_addr = title_base + kBuild1021.rva_register_radio_list;
    if (!register_hook_.install(reg_addr,
                                reinterpret_cast<void*>(&CustomRadioStationManager::hooked_register_radio_list),
                                kBuild1021.register_radio_list_prologue.size(),
                                kBuild1021.register_radio_list_prologue.data())) {
        ctext_hook_.uninstall();
        g_orig_ctext_find_entry.store(nullptr, std::memory_order_release);
        g_custom_mgr.store(nullptr, std::memory_order_release);
        status_out = "CustomStation: RegisterRadioList prologue check/hook failed (rolled back)";
        return false;
    }
    g_orig_register_radio_list.store(reinterpret_cast<FnRegisterRadioList>(register_hook_.trampoline()),
                                     std::memory_order_release);

    // 3. Install native wheel Track Title ("%dS") and Artist ("%dA") hooks (17-byte clean prologues).
    //    If either prologue fails, keep station + CText hooks active and roll back only the track hooks.
    const uintptr_t title_fn_addr = title_base + kBuild1021.rva_get_track_title_hash;
    const uintptr_t artist_fn_addr = title_base + kBuild1021.rva_get_track_artist_hash;
    bool track_hooks_ok = false;
    if (track_title_hook_.install(title_fn_addr,
                                  reinterpret_cast<void*>(&CustomRadioStationManager::hooked_get_track_title_hash),
                                  kBuild1021.get_track_hash_prologue.size(),
                                  kBuild1021.get_track_hash_prologue.data())) {
        g_orig_get_track_title_hash.store(
            reinterpret_cast<FnGetTrackTextHash>(track_title_hook_.trampoline()),
            std::memory_order_release);
        if (track_artist_hook_.install(artist_fn_addr,
                                       reinterpret_cast<void*>(&CustomRadioStationManager::hooked_get_track_artist_hash),
                                       kBuild1021.get_track_hash_prologue.size(),
                                       kBuild1021.get_track_hash_prologue.data())) {
            g_orig_get_track_artist_hash.store(
                reinterpret_cast<FnGetTrackTextHash>(track_artist_hook_.trampoline()),
                std::memory_order_release);
            track_hooks_ok = true;
        } else {
            track_title_hook_.uninstall();
            g_orig_get_track_title_hash.store(nullptr, std::memory_order_release);
        }
    }

    std::ostringstream oss;
    oss << "CustomStation '" << g_vodka_station_name_buf << "' hooks installed (CText=0x"
        << std::hex << ctext_addr << ", RegisterRadioList=0x" << reg_addr
        << ", TrackMeta=" << (track_hooks_ok ? "ok" : "skipped")
        << ", hash=0x" << kVodkaStationNameHash << ")";
    status_out = oss.str();
    return true;
}

void CustomRadioStationManager::detach() noexcept {
    track_artist_hook_.uninstall();
    track_title_hook_.uninstall();
    register_hook_.uninstall();
    ctext_hook_.uninstall();
    g_orig_get_track_artist_hash.store(nullptr, std::memory_order_release);
    g_orig_get_track_title_hash.store(nullptr, std::memory_order_release);
    g_orig_register_radio_list.store(nullptr, std::memory_order_release);
    g_orig_ctext_find_entry.store(nullptr, std::memory_order_release);
    g_custom_mgr.store(nullptr, std::memory_order_release);
}

bool CustomRadioStationManager::create_and_append_station(void* radio_entity,
                                                          bool call_init_and_dirty) noexcept {
    if (!radio_entity) return false;
    if (vodka_station_.load(std::memory_order_acquire) != nullptr) return true;

    const uintptr_t base = title_base_.load(std::memory_order_acquire);
    if (base == 0) return false;

    auto* ent = static_cast<uint8_t*>(radio_entity);
    int32_t count = *reinterpret_cast<int32_t*>(ent + kBuild1021.radio_entity_station_count_off);
    if (count <= 0 || count >= 255) return false;

    auto** stations = reinterpret_cast<void**>(ent + kBuild1021.radio_entity_stations_off);

    // Check if already present and find a valid visible template station (preferring one with tracklists)
    const uint8_t* template_settings = nullptr;
    for (int32_t i = 0; i < count; ++i) {
        void* st = stations[i];
        if (!st) continue;
        const auto* st_bytes = static_cast<const uint8_t*>(st);
        const auto* settings =
            *reinterpret_cast<const uint8_t* const*>(st_bytes + kBuild1021.radio_station_settings_off);
        if (!settings || !is_safe_readable(reinterpret_cast<uintptr_t>(settings), 0x44)) continue;

        uint32_t name_hash = 0;
        std::memcpy(&name_hash, settings + 0x08, sizeof(name_hash));
        if (name_hash == kVodkaStationNameHash) {
            vodka_station_.store(st, std::memory_order_release);
            return true;
        }

        if (!template_settings && is_station_settings_visible_on_wheel(settings, 0x44)) {
            uint32_t num_tl = 0;
            std::memcpy(&num_tl, settings + 0x3C, sizeof(num_tl));
            if (num_tl > 0 && num_tl <= 64) {
                template_settings = settings;
            }
        }
    }

    if (!template_settings) return false;

    // Safely read up to sizeof(g_vodka_settings_buf) bytes from template_settings
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(template_settings, &mbi, sizeof(mbi)) == 0) return false;
    const uintptr_t src_addr = reinterpret_cast<uintptr_t>(template_settings);
    const uintptr_t reg_end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    const size_t avail = std::min<size_t>(sizeof(g_vodka_settings_buf),
                                          (reg_end > src_addr) ? (reg_end - src_addr) : 0);

    std::vector<uint8_t> cloned;
    if (!clone_and_patch_station_settings(template_settings,
                                          avail,
                                          kVodkaStationNameHash,
                                          kVodkaStationWheelPosition,
                                          cloned)) {
        return false;
    }
    if (cloned.size() > sizeof(g_vodka_settings_buf)) return false;

    std::memcpy(g_vodka_settings_buf, cloned.data(), cloned.size());
    g_vodka_settings_size.store(cloned.size(), std::memory_order_release);

    // Allocate & construct real RAGE audRadioStation (0x660 bytes) via game's own allocator and ctor
    auto fn_alloc = reinterpret_cast<FnRageAlloc>(base + kBuild1021.rva_rage_alloc);
    auto fn_ctor = reinterpret_cast<FnRadioStationCtor>(base + kBuild1021.rva_radio_station_ctor);

    void* st_mem = fn_alloc(kBuild1021.radio_station_size);
    if (!st_mem) return false;

    fn_ctor(st_mem, g_vodka_settings_buf);

    if (call_init_and_dirty) {
        auto fn_init = reinterpret_cast<FnRadioStationInit>(base + kBuild1021.rva_radio_station_init);
        fn_init(st_mem);
    }

    // Append to g_RadioAudioEntity->m_Stations[count++]
    stations[count] = st_mem;
    *reinterpret_cast<int32_t*>(ent + kBuild1021.radio_entity_station_count_off) = count + 1;

    // Register UI wheel metadata entry in g_RadioAudioEntity->m_UIStations (+0x08/+0x10/+0x12)
    // so GET_RADIO_STATION_UI_METADATA (0x144c07e20 -> 0x142462970) returns our label_hash + valid icon
    // instead of the 0xa4cb4487 missing-station fallback!
    append_ui_station_metadata(radio_entity);

    if (call_init_and_dirty) {
        // Trigger audRadioAudioEntity::Update (0x14245db0c) to re-sort and recount m_NumWheelStations!
        *reinterpret_cast<uint8_t*>(ent + kBuild1021.radio_entity_dirty_flag_off) = 1;
    }

    vodka_station_.store(st_mem, std::memory_order_release);
    return true;
}

bool CustomRadioStationManager::append_ui_station_metadata(void* radio_entity) noexcept {
    if (!radio_entity) return false;
    if (ui_meta_registered_.load(std::memory_order_acquire)) return true;

    const uintptr_t base = title_base_.load(std::memory_order_acquire);
    if (base == 0) return false;

    auto* ent = static_cast<uint8_t*>(radio_entity);
    auto* old_arr = *reinterpret_cast<RadioStationUIMetadata**>(ent + kBuild1021.radio_entity_ui_stations_ptr_off);
    const uint16_t old_count = *reinterpret_cast<uint16_t*>(ent + kBuild1021.radio_entity_ui_stations_count_off);
    const uint16_t old_cap = *reinterpret_cast<uint16_t*>(ent + kBuild1021.radio_entity_ui_stations_cap_off);

    if (!old_arr || old_count == 0 || old_count > 200 || old_cap < old_count) return false;
    if (!is_safe_readable(reinterpret_cast<uintptr_t>(old_arr),
                          static_cast<size_t>(old_count) * sizeof(RadioStationUIMetadata))) {
        return false;
    }

    std::vector<RadioStationUIMetadata> extended;
    if (!build_extended_ui_station_table(old_arr,
                                         old_count,
                                         kVodkaStationNameHash,
                                         kVodkaStationNameHash,
                                         extended)) {
        return false;
    }

    auto fn_alloc = reinterpret_cast<FnRageAlloc>(base + kBuild1021.rva_rage_alloc);
    const size_t new_bytes = extended.size() * sizeof(RadioStationUIMetadata);
    auto* new_arr = static_cast<RadioStationUIMetadata*>(fn_alloc(new_bytes));
    if (!new_arr) return false;

    std::memcpy(new_arr, extended.data(), new_bytes);
    const auto new_count = static_cast<uint16_t>(extended.size());

    // Publish pointer before raising count so concurrent readers never index past the old buffer.
    // Intentionally keep old_arr alive (576 bytes) to avoid any RAGE parser-heap allocator mismatch.
    *reinterpret_cast<RadioStationUIMetadata**>(ent + kBuild1021.radio_entity_ui_stations_ptr_off) = new_arr;
    *reinterpret_cast<uint16_t*>(ent + kBuild1021.radio_entity_ui_stations_cap_off) = new_count;
    *reinterpret_cast<uint16_t*>(ent + kBuild1021.radio_entity_ui_stations_count_off) = new_count;

    ui_meta_count_.store(new_count, std::memory_order_release);
    ui_meta_registered_.store(true, std::memory_order_release);
    return true;
}

bool CustomRadioStationManager::ensure_registered_post_init(void* radio_entity) noexcept {
    if (!radio_entity) return false;
    if (vodka_station_.load(std::memory_order_acquire) != nullptr) {
        if (!ui_meta_registered_.load(std::memory_order_acquire)) {
            append_ui_station_metadata(radio_entity);
        }
        return true;
    }

    // Wait until audRadioAudioEntity::Init has finished populating m_NumWheelStations (> 0)
    const auto* ent = static_cast<const uint8_t*>(radio_entity);
    const int32_t total = *reinterpret_cast<const int32_t*>(ent + kBuild1021.radio_entity_station_count_off);
    const int32_t wheel = *reinterpret_cast<const int32_t*>(ent + kBuild1021.radio_entity_wheel_count_off);
    if (total <= 0 || total >= 255 || wheel <= 0) return false;

    if (post_init_attempted_.exchange(true, std::memory_order_acq_rel)) return false;
    return create_and_append_station(radio_entity, true);
}

void __fastcall CustomRadioStationManager::hooked_register_radio_list(void* radio_entity,
                                                                      void* station_list) {
    auto orig = g_orig_register_radio_list.load(std::memory_order_acquire);
    if (orig) {
        orig(radio_entity, station_list);
    }
    if (auto* mgr = g_custom_mgr.load(std::memory_order_acquire)) {
        // Inside audRadioAudioEntity::Init: qsort and audRadioStation::Init run right after us!
        mgr->create_and_append_station(radio_entity, false);
    }
}

void* __fastcall CustomRadioStationManager::hooked_ctext_find_entry(int32_t count,
                                                                    void* slots,
                                                                    uint32_t label_hash) {
    if (label_hash == kVodkaStationNameHash || label_hash == kVodkaStationShortHash) {
        if (g_vodka_text_entry.vtable != nullptr) {
            if (auto* mgr = g_custom_mgr.load(std::memory_order_acquire)) {
                mgr->ctext_hits_.fetch_add(1, std::memory_order_relaxed);
            }
            return &g_vodka_text_entry;
        }
    } else if (is_vodka_track_title_hash(label_hash)) {
        const uint32_t idx = g_vodka_track_buf_idx.load(std::memory_order_acquire) & 1u;
        if (g_vodka_title_entries[idx].vtable != nullptr) {
            if (auto* mgr = g_custom_mgr.load(std::memory_order_acquire)) {
                mgr->ctext_hits_.fetch_add(1, std::memory_order_relaxed);
            }
            return &g_vodka_title_entries[idx];
        }
    } else if (is_vodka_track_artist_hash(label_hash)) {
        const uint32_t idx = g_vodka_track_buf_idx.load(std::memory_order_acquire) & 1u;
        if (g_vodka_artist_entries[idx].vtable != nullptr) {
            if (auto* mgr = g_custom_mgr.load(std::memory_order_acquire)) {
                mgr->ctext_hits_.fetch_add(1, std::memory_order_relaxed);
            }
            return &g_vodka_artist_entries[idx];
        }
    }
    auto orig = g_orig_ctext_find_entry.load(std::memory_order_acquire);
    return orig ? orig(count, slots, label_hash) : nullptr;
}

bool CustomRadioStationManager::is_player_on_vodka_station_now() const noexcept {
    void* vodka_ptr = vodka_station_.load(std::memory_order_acquire);
    const uintptr_t base = title_base_.load(std::memory_order_acquire);
    if (!vodka_ptr || base == 0) return false;
    void* radio_ent = *reinterpret_cast<void* const*>(base + kBuild1021.rva_radio_audio_entity_ptr);
    if (!radio_ent) return false;
    auto fn_get_station =
        reinterpret_cast<FnGetPlayerRadioStation>(base + kBuild1021.rva_get_player_radio_station);
    return fn_get_station(radio_ent) == vodka_ptr;
}

uint32_t __fastcall CustomRadioStationManager::hooked_get_track_title_hash(const void* veh_ref) {
    if (auto* mgr = g_custom_mgr.load(std::memory_order_acquire)) {
        if (mgr->has_track_meta_.load(std::memory_order_acquire) &&
            mgr->is_player_on_vodka_station_now()) {
            mgr->track_meta_hits_.fetch_add(1, std::memory_order_relaxed);
            return make_vodka_track_title_hash(mgr->track_seq_.load(std::memory_order_acquire));
        }
    }
    auto orig = g_orig_get_track_title_hash.load(std::memory_order_acquire);
    return orig ? orig(veh_ref) : 0u;
}

uint32_t __fastcall CustomRadioStationManager::hooked_get_track_artist_hash(const void* veh_ref) {
    if (auto* mgr = g_custom_mgr.load(std::memory_order_acquire)) {
        if (mgr->has_track_meta_.load(std::memory_order_acquire) &&
            mgr->is_player_on_vodka_station_now()) {
            mgr->track_meta_hits_.fetch_add(1, std::memory_order_relaxed);
            return make_vodka_track_artist_hash(mgr->track_seq_.load(std::memory_order_acquire));
        }
    }
    auto orig = g_orig_get_track_artist_hash.load(std::memory_order_acquire);
    return orig ? orig(veh_ref) : 0u;
}

} // namespace vradio
