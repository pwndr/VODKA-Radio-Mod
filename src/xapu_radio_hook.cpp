#include "xapu_radio_hook.hpp"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <sstream>

namespace vradio {

namespace {

constexpr uint32_t kApuKindActivate = 1;
constexpr uint32_t kApuKindDeactivate = 2;
constexpr uint32_t kApuKindProcess = 3;

uint32_t float_to_bits(float v) noexcept {
    uint32_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    return bits;
}

float bits_to_float(uint32_t bits) noexcept {
    float v = 0.0f;
    std::memcpy(&v, &bits, sizeof(v));
    return v;
}

using FnXApuEnqueueCommand = int32_t(__stdcall*)(void* handle, const XApuCommandId* cmd, uint32_t* total);
using FnXApuDequeueResult = int32_t(__stdcall*)(void* handle, XApuResult* out);
using FnGetPlayerRadioStation = void*(__fastcall*)(void* radio_entity);
using FnGetStationIndex = int32_t(__fastcall*)(void* radio_entity, void* station_ptr);

std::atomic<XApuRadioProcessor*> g_active_processor{nullptr};
std::atomic<CustomRadioStationManager*> g_active_custom_station{nullptr};
std::atomic<FnXApuEnqueueCommand> g_orig_enqueue{nullptr};
std::atomic<FnXApuDequeueResult> g_orig_dequeue{nullptr};
std::atomic<uintptr_t> g_hooked_title_base{0};
std::atomic<bool> g_radio_query_verified{false};
std::atomic<uint64_t> g_last_radio_query_ms{0};

void poll_game_radio_state_on_audio_thread(XApuRadioProcessor* proc, uint64_t now_ms) noexcept {
    if (!proc || !g_radio_query_verified.load(std::memory_order_acquire)) return;
    const uint64_t prev = g_last_radio_query_ms.load(std::memory_order_relaxed);
    if (now_ms < prev + 20) return;
    g_last_radio_query_ms.store(now_ms, std::memory_order_relaxed);

    const uintptr_t base = g_hooked_title_base.load(std::memory_order_acquire);
    if (base == 0) return;

    void* radio_ent = *reinterpret_cast<void* const*>(base + kBuild1021.rva_radio_audio_entity_ptr);
    if (!radio_ent) {
        proc->update_game_radio_state(XApuRadioProcessor::kStationOff, 0);
        return;
    }

    // If dedicated custom "VODKA" station mode is enabled, ensure it is registered (post-Init fallback)
    // and lock target_station_index strictly to VODKA's live sorted index.
    auto fn_get_index = reinterpret_cast<FnGetStationIndex>(base + kBuild1021.rva_get_station_index);
    if (auto* custom = g_active_custom_station.load(std::memory_order_acquire)) {
        custom->ensure_registered_post_init(radio_ent);
        if (void* vodka_ptr = custom->custom_station_ptr()) {
            const int32_t vodka_idx = fn_get_index(radio_ent, vodka_ptr);
            if (vodka_idx >= 0 && vodka_idx < 256 && vodka_idx != proc->target_station_index()) {
                proc->set_target_station_index(vodka_idx);
            }
        }
    }

    const int32_t count =
        *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(radio_ent) +
                                          kBuild1021.radio_entity_station_count_off);
    // g_RadioAudioEntity + 0x40..+0x840 holds up to 256 RadioStation* slots (measured live: 141 + 1 custom).
    if (count <= 0 || count > 256) {
        proc->update_game_radio_state(XApuRadioProcessor::kStationOff, 0);
        return;
    }

    auto fn_get_station = reinterpret_cast<FnGetPlayerRadioStation>(
        base + kBuild1021.rva_get_player_radio_station);
    void* active_ptr = fn_get_station(radio_ent);
    if (!active_ptr) {
        proc->update_game_radio_state(XApuRadioProcessor::kStationOff, count);
        return;
    }

    const int32_t idx = fn_get_index(radio_ent, active_ptr);
    if (idx >= 0 && idx < count) {
        proc->update_game_radio_state(idx, count);
    } else {
        proc->update_game_radio_state(XApuRadioProcessor::kStationOff, count);
    }
}

int32_t __stdcall hooked_xapu_enqueue(void* handle, const XApuCommandId* cmd, uint32_t* total) {
    if (auto* proc = g_active_processor.load(std::memory_order_acquire)) {
        proc->on_enqueue(cmd);
    }
    auto orig = g_orig_enqueue.load(std::memory_order_acquire);
    return orig ? orig(handle, cmd, total) : static_cast<int32_t>(0x80004005u);
}

int32_t __stdcall hooked_xapu_dequeue(void* handle, XApuResult* out) {
    auto orig = g_orig_dequeue.load(std::memory_order_acquire);
    if (!orig) return static_cast<int32_t>(0x80004005u);
    const int32_t hr = orig(handle, out);
    if (hr >= 0 && out) {
        if (auto* proc = g_active_processor.load(std::memory_order_acquire)) {
            const uint64_t now_ms = GetTickCount64();
            poll_game_radio_state_on_audio_thread(proc, now_ms);
            proc->on_dequeue_result(out, now_ms);
        }
    }
    return hr;
}

bool is_readable_range(uintptr_t addr, size_t size) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<const void*>(addr), &mbi, sizeof(mbi)) == 0) {
        return false;
    }
    if (mbi.State != MEM_COMMIT) return false;
    // CRITICAL: NEVER touch PAGE_GUARD (0x100 -> 0x80000001) or PAGE_NOACCESS pages!
    if ((mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) return false;
    const DWORD p = mbi.Protect & 0xFF;
    const bool ok = (p == PAGE_READONLY || p == PAGE_READWRITE || p == PAGE_EXECUTE_READ ||
                     p == PAGE_EXECUTE_READWRITE || p == PAGE_WRITECOPY || p == PAGE_EXECUTE_WRITECOPY);
    if (!ok) return false;
    const uintptr_t region_end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    return (addr + size) <= region_end;
}

bool safe_read_memory(uintptr_t addr, void* out, size_t size) {
    if (!is_readable_range(addr, size)) return false;
    SIZE_T read = 0;
    return ReadProcessMemory(GetCurrentProcess(),
                             reinterpret_cast<LPCVOID>(addr),
                             out,
                             size,
                             &read) != 0 &&
           read == size;
}

bool validate_title_image(uintptr_t base, const GameBuildProfile& prof) {
    uint8_t hdr[0x400]{};
    if (!safe_read_memory(base, hdr, sizeof(hdr))) return false;
    if (hdr[0] != 'M' || hdr[1] != 'Z') return false;
    const uint32_t pe_off = *reinterpret_cast<const uint32_t*>(hdr + 0x3C);
    if (pe_off != prof.pe_offset || pe_off + 0x100 > sizeof(hdr)) return false;

    const uint8_t* nt = hdr + pe_off;
    if (std::memcmp(nt, "PE\0\0", 4) != 0) return false;
    const uint16_t nsec = *reinterpret_cast<const uint16_t*>(nt + 6);
    const uint32_t ts = *reinterpret_cast<const uint32_t*>(nt + 8);
    const uint32_t ep = *reinterpret_cast<const uint32_t*>(nt + 24 + 16);
    const uint32_t img_sz = *reinterpret_cast<const uint32_t*>(nt + 24 + 56);
    const uint32_t csum = *reinterpret_cast<const uint32_t*>(nt + 24 + 64);

    // Note: larp-loader's prepare.rs zeroes AddressOfEntryPoint and CheckSum before LoadLibraryExW.
    const bool ep_ok = (ep == 0 || ep == prof.entry_point_rva);
    const bool csum_ok = (csum == 0 || csum == prof.checksum);
    if (nsec != prof.num_sections || ts != prof.time_date_stamp ||
        !ep_ok || img_sz != prof.size_of_image || !csum_ok) {
        return false;
    }

    // Confirm untouched XApu jump thunks inside .text
    uint8_t dq_bytes[6]{};
    uint8_t eq_bytes[6]{};
    if (!safe_read_memory(base + prof.thunk_xapu_dequeue_rva, dq_bytes, sizeof(dq_bytes)) ||
        !safe_read_memory(base + prof.thunk_xapu_enqueue_rva, eq_bytes, sizeof(eq_bytes))) {
        return false;
    }
    if (std::memcmp(dq_bytes, prof.thunk_xapu_dequeue_bytes.data(), 6) != 0 ||
        std::memcmp(eq_bytes, prof.thunk_xapu_enqueue_bytes.data(), 6) != 0) {
        return false;
    }

    // Confirm IAT slots are readable and already bound by vodka.exe (point to valid executable code)
    uintptr_t dq_target = 0;
    uintptr_t eq_target = 0;
    if (!safe_read_memory(base + prof.iat_xapu_dequeue_result_rva, &dq_target, sizeof(dq_target)) ||
        !safe_read_memory(base + prof.iat_xapu_enqueue_command_rva, &eq_target, sizeof(eq_target))) {
        return false;
    }
    // Unbound IAT entries hold low RVAs (< 0x10000000); bound HLE functions live in host exe VA space.
    if (dq_target < 0x10000000ULL || eq_target < 0x10000000ULL) {
        return false;
    }
    uint8_t probe[16]{};
    return safe_read_memory(dq_target, probe, sizeof(probe)) &&
           safe_read_memory(eq_target, probe, sizeof(probe));
}

bool patch_iat_slot(uintptr_t slot_addr, void* new_fn, void*& old_fn_out) {
    DWORD old_prot = 0;
    if (!VirtualProtect(reinterpret_cast<void*>(slot_addr), sizeof(void*), PAGE_READWRITE, &old_prot)) {
        return false;
    }
    auto* slot = reinterpret_cast<void* volatile*>(slot_addr);
    old_fn_out = InterlockedExchangePointer(slot, new_fn);
    DWORD dummy = 0;
    VirtualProtect(reinterpret_cast<void*>(slot_addr), sizeof(void*), old_prot, &dummy);
    return true;
}

} // namespace

XApuRadioProcessor::XApuRadioProcessor(SpscAudioRing<32768>& ring) noexcept : ring_(ring) {
    for (auto& ch : stream_channels_) {
        ch.store(0, std::memory_order_relaxed);
    }
    for (auto& r : stream_role_) {
        r.store(0, std::memory_order_relaxed);
    }
}

void XApuRadioProcessor::set_volume(float vol) noexcept {
    const float clamped = std::clamp(std::isfinite(vol) ? vol : 0.75f, 0.0f, 1.5f);
    volume_bits_.store(float_to_bits(clamped), std::memory_order_release);
}

void XApuRadioProcessor::set_target_station_index(int32_t idx) noexcept {
    target_station_index_.store((idx >= 0 && idx < 256) ? idx : kAutoBindStation,
                                std::memory_order_release);
    // Reset stream tags so the newly selected target station takes effect cleanly.
    for (auto& r : stream_role_) {
        r.store(0, std::memory_order_release);
    }
    primary_stream_.store(0xFFFFFFFFu, std::memory_order_release);
}

int32_t XApuRadioProcessor::bind_to_current_station() noexcept {
    const int32_t cur = last_observed_station_.load(std::memory_order_acquire);
    if (cur < 0) return kStationOff;
    set_target_station_index(cur);
    return cur;
}

void XApuRadioProcessor::update_game_radio_state(int32_t active_station, int32_t total_stations) noexcept {
    observed_station_count_.store(total_stations, std::memory_order_release);
    const int32_t prev = last_observed_station_.exchange(active_station, std::memory_order_acq_rel);

    if (active_station >= 0 && auto_bind_enabled_.load(std::memory_order_acquire)) {
        int32_t expected = kAutoBindStation;
        // Fallback mode (create_custom_station=0): lock onto the first station turned ON in a car.
        target_station_index_.compare_exchange_strong(expected, active_station, std::memory_order_acq_rel);
    }

    const int32_t target = target_station_index_.load(std::memory_order_acquire);
    if (active_station != prev && active_station >= 0 && target >= 0) {
        if (active_station != target) {
            // Switched AWAY from our station -> demote tagged radio streams (1 -> 3) so other stations play 100% original audio.
            for (auto& r : stream_role_) {
                uint8_t exp = 1;
                r.compare_exchange_strong(exp, 3, std::memory_order_acq_rel);
            }
            primary_stream_.store(0xFFFFFFFFu, std::memory_order_release);
        } else {
            // Switched TO our station -> allow reused radio streams (role 3 -> 0) to re-classify as target (1),
            // while keeping intro/loading/score streams (role 2) permanently untouched!
            for (auto& r : stream_role_) {
                uint8_t exp = 3;
                r.compare_exchange_strong(exp, 0, std::memory_order_acq_rel);
            }
        }
    }
}

void XApuRadioProcessor::on_enqueue(const XApuCommandId* cmd) noexcept {
    if (!cmd) return;
    const uint32_t kind = cmd->kind;
    const uint32_t stream = cmd->stream;
    if (stream >= kMaxStreams) return;

    if (kind == kApuKindActivate) {
        const auto* act = reinterpret_cast<const XApuActivate*>(cmd);
        const uint32_t ch = act->channels;
        if (ch == 1 || ch == 2) {
            stream_channels_[stream].store(static_cast<uint8_t>(ch), std::memory_order_release);
        }
        // Reset role on new stream activation: intro/score streams activated while radio is OFF
        // will be classified as non-target (2) on their first dequeue.
        stream_role_[stream].store(0, std::memory_order_release);
    } else if (kind == kApuKindDeactivate) {
        stream_channels_[stream].store(0, std::memory_order_release);
        stream_role_[stream].store(0, std::memory_order_release);
        uint32_t expected = stream;
        primary_stream_.compare_exchange_strong(expected, 0xFFFFFFFFu, std::memory_order_acq_rel);
    }
}

bool XApuRadioProcessor::on_dequeue_result(XApuResult* res, uint64_t now_ms) noexcept {
    if (!res) return false;
    if (res->id.kind != kApuKindProcess || res->error < 0) return false;
    const uint32_t stream = res->id.stream;
    const uint32_t frames = res->frames;
    const uint32_t out_len = res->output_length;
    uint8_t* out_ptr = res->output;

    if (!out_ptr || frames == 0 || frames > kMaxBlockFrames || stream >= kMaxStreams) {
        return false;
    }

    // Verified in game_scarlett_master.exe:
    //   audWavePlayer (0x140078560): ALWAYS channels == 1 (mono SFX, NPC speech, vehicles, gunshots).
    //   audStreamPlayer (0x14007fc70): stereo streamed audio (intro, score, and radio stations).
    const uint8_t known_ch = stream_channels_[stream].load(std::memory_order_acquire);
    const bool is_stereo = (out_len == frames * 8) && (known_ch == 0 || known_ch == 2);
    if (!is_stereo) {
        mono_blocks_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    // Strict 1-station / dedicated-VODKA isolation:
    //   role 0 = unclassified
    //   role 1 = our custom VODKA station (replace with user MP3)
    //   role 2 = intro / loading / mission score (started while radio OFF -> NEVER replace)
    //   role 3 = another GTA VI radio station (leave original; reusable if switched to VODKA)
    const int32_t active_station = last_observed_station_.load(std::memory_order_acquire);
    const int32_t target_station = target_station_index_.load(std::memory_order_acquire);
    uint8_t role = stream_role_[stream].load(std::memory_order_acquire);

    if (active_station == kStationOff) {
        if (role == 0) {
            // Stereo stream started during loading screen / intro / on-foot mission score -> NEVER replace!
            stream_role_[stream].store(2, std::memory_order_release);
            role = 2;
        }
        // If role == 1, player stepped out of car leaving our station running -> keep 3D car playback alive!
    } else {
        if (target_station >= 0 && active_station == target_station) {
            if (role == 0 || role == 3) {
                stream_role_[stream].store(1, std::memory_order_release);
                role = 1;
            }
        } else {
            // Player is tuned to a DIFFERENT GTA VI radio station (not our station) -> never replace!
            if (role != 2) {
                stream_role_[stream].store(3, std::memory_order_release);
                role = 3;
            }
        }
    }

    if (role != 1) {
        skipped_stereo_blocks_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    last_stereo_activity_ms_.store(now_ms, std::memory_order_release);

    const bool want_inject = enabled_.load(std::memory_order_acquire);
    const float target_vol = want_inject ? bits_to_float(volume_bits_.load(std::memory_order_acquire)) : 0.0f;
    ramp_.set_target(target_vol);

    if (!want_inject && ramp_.current() <= 0.0001f) {
        return false; // Completely off -> leave original GTA VI radio audio untouched
    }

    // Determine whether this stereo stream advances the shared radio clock or mirrors it
    // (keeps car + house radio emitters playing in sync at 1.0x speed).
    uint32_t prim = primary_stream_.load(std::memory_order_acquire);
    const uint64_t last_pop = last_primary_pop_ms_.load(std::memory_order_acquire);
    if (prim == 0xFFFFFFFFu || (prim != stream && now_ms > last_pop + 100)) {
        primary_stream_.store(stream, std::memory_order_release);
        prim = stream;
    }

    float* fdst = reinterpret_cast<float*>(out_ptr);

    if (prim == stream) {
        std::array<float, kMaxBlockFrames * 2> tmp{};
        const size_t popped = ring_.pop(tmp.data(), frames);
        if (popped < frames) {
            std::fill(tmp.begin() + static_cast<std::ptrdiff_t>(popped * 2),
                      tmp.begin() + static_cast<std::ptrdiff_t>(frames * 2),
                      0.0f);
        }
        ramp_.apply_stereo_inplace(tmp.data(), frames);
        std::memcpy(last_block_.data(), tmp.data(), static_cast<size_t>(frames) * 2 * sizeof(float));
        last_block_frames_ = frames;
        last_primary_pop_ms_.store(now_ms, std::memory_order_release);
        std::memcpy(fdst, tmp.data(), static_cast<size_t>(frames) * 2 * sizeof(float));
    } else {
        // Secondary simultaneous stereo radio emitter: mirror latest synchronized block
        const size_t copy_frames = std::min<size_t>(frames, last_block_frames_);
        if (copy_frames > 0) {
            std::memcpy(fdst, last_block_.data(), copy_frames * 2 * sizeof(float));
        }
        if (copy_frames < frames) {
            std::memset(fdst + copy_frames * 2, 0, (frames - copy_frames) * 2 * sizeof(float));
        }
    }

    injected_blocks_.fetch_add(1, std::memory_order_relaxed);
    return true;
}

bool XApuRadioProcessor::is_game_radio_active(uint64_t now_ms, uint64_t window_ms) const noexcept {
    const uint64_t last = last_stereo_activity_ms_.load(std::memory_order_acquire);
    return last != 0 && now_ms <= last + window_ms;
}

XApuIatHookManager::XApuIatHookManager(SpscAudioRing<32768>& ring) noexcept : processor_(ring) {}

XApuIatHookManager::~XApuIatHookManager() {
    detach();
}

void XApuIatHookManager::set_custom_station_options(bool enabled, const std::string& station_name) {
    create_custom_station_ = enabled;
    custom_station_.set_station_name(station_name);
    processor_.set_auto_bind_enabled(!enabled);
}

void XApuIatHookManager::set_current_track_info(const std::string& title, const std::string& artist) {
    custom_station_.set_current_track_info(title, artist);
}

bool XApuIatHookManager::try_attach(std::string& status_out) {
    if (attached_.load(std::memory_order_acquire)) return true;

    uintptr_t found_base = 0;

    // Fast path: larp-loader maps game_scarlett_master.exe 1.0.2.1 as "larp-image-<blake3[0..16]>.dll".
    if (HMODULE mod = GetModuleHandleW(L"larp-image-b99f876b74d4a77f.dll")) {
        const uintptr_t candidate = reinterpret_cast<uintptr_t>(mod);
        if (validate_title_image(candidate, kBuild1021)) {
            found_base = candidate;
        }
    }

    // Fallback: safe allocation-base scan in case a fork renames the prepared image.
    if (found_base == 0) {
        SYSTEM_INFO si{};
        GetSystemInfo(&si);
        uintptr_t addr = reinterpret_cast<uintptr_t>(si.lpMinimumApplicationAddress);
        const uintptr_t max_addr = reinterpret_cast<uintptr_t>(si.lpMaximumApplicationAddress);

        MEMORY_BASIC_INFORMATION mbi{};
        while (addr < max_addr && VirtualQuery(reinterpret_cast<const void*>(addr), &mbi, sizeof(mbi)) != 0) {
            const uintptr_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
            const uintptr_t next = base + mbi.RegionSize;
            if (next <= addr) break;

            if (mbi.State == MEM_COMMIT &&
                mbi.BaseAddress == mbi.AllocationBase &&
                (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) == 0 &&
                (mbi.Type == MEM_IMAGE || mbi.Type == MEM_PRIVATE || mbi.Type == MEM_MAPPED)) {
                if (validate_title_image(base, kBuild1021)) {
                    found_base = base;
                    break;
                }
            }
            addr = next;
        }
    }

    if (found_base == 0) {
        status_out = "game_scarlett_master.exe 1.0.2.1 not yet mapped or XApu IAT not yet bound";
        return false;
    }

    // Verify GetPlayerRadioStation prologue before enabling per-station isolation
    uint8_t pro_bytes[9]{};
    const bool radio_ok =
        safe_read_memory(found_base + kBuild1021.rva_get_player_radio_station, pro_bytes, sizeof(pro_bytes)) &&
        std::memcmp(pro_bytes, kBuild1021.get_player_radio_prologue.data(), sizeof(pro_bytes)) == 0;
    g_hooked_title_base.store(found_base, std::memory_order_release);
    g_radio_query_verified.store(radio_ok, std::memory_order_release);

    // Publish processor pointer before swapping IAT slots
    g_active_processor.store(&processor_, std::memory_order_release);

    std::string custom_status;
    if (create_custom_station_ && radio_ok) {
        if (custom_station_.attach(found_base, custom_status)) {
            g_active_custom_station.store(&custom_station_, std::memory_order_release);
        } else {
            // Fall back cleanly to 1-station auto-bind if custom hooks could not verify
            processor_.set_auto_bind_enabled(true);
        }
    }

    const uintptr_t eq_slot = found_base + kBuild1021.iat_xapu_enqueue_command_rva;
    const uintptr_t dq_slot = found_base + kBuild1021.iat_xapu_dequeue_result_rva;

    void* orig_eq = nullptr;
    if (!patch_iat_slot(eq_slot, reinterpret_cast<void*>(&hooked_xapu_enqueue), orig_eq)) {
        g_active_processor.store(nullptr, std::memory_order_release);
        status_out = "VirtualProtect failed on XApuEnqueueCommand IAT slot";
        return false;
    }
    g_orig_enqueue.store(reinterpret_cast<FnXApuEnqueueCommand>(orig_eq), std::memory_order_release);

    void* orig_dq = nullptr;
    if (!patch_iat_slot(dq_slot, reinterpret_cast<void*>(&hooked_xapu_dequeue), orig_dq)) {
        // Roll back first slot cleanly
        void* ignored = nullptr;
        patch_iat_slot(eq_slot, orig_eq, ignored);
        g_orig_enqueue.store(nullptr, std::memory_order_release);
        g_active_processor.store(nullptr, std::memory_order_release);
        status_out = "VirtualProtect failed on XApuDequeueResult IAT slot (rolled back)";
        return false;
    }
    g_orig_dequeue.store(reinterpret_cast<FnXApuDequeueResult>(orig_dq), std::memory_order_release);

    title_base_.store(found_base, std::memory_order_release);
    attached_.store(true, std::memory_order_release);

    std::ostringstream oss;
    oss << "Attached XApu IAT hooks to game_scarlett_master.exe 1.0.2.1 at 0x"
        << std::hex << found_base
        << " (Enqueue=0x" << eq_slot << ", Dequeue=0x" << dq_slot << ")";
    if (!custom_status.empty()) {
        oss << " | " << custom_status;
    }
    status_out = oss.str();
    return true;
}

void XApuIatHookManager::detach() noexcept {
    if (!attached_.exchange(false, std::memory_order_acq_rel)) return;

    g_active_custom_station.store(nullptr, std::memory_order_release);
    custom_station_.detach();

    const uintptr_t base = title_base_.load(std::memory_order_acquire);
    auto orig_eq = g_orig_enqueue.load(std::memory_order_acquire);
    auto orig_dq = g_orig_dequeue.load(std::memory_order_acquire);

    if (base != 0) {
        void* ignored = nullptr;
        if (orig_dq) {
            patch_iat_slot(base + kBuild1021.iat_xapu_dequeue_result_rva,
                           reinterpret_cast<void*>(orig_dq),
                           ignored);
        }
        if (orig_eq) {
            patch_iat_slot(base + kBuild1021.iat_xapu_enqueue_command_rva,
                           reinterpret_cast<void*>(orig_eq),
                           ignored);
        }
    }

    g_radio_query_verified.store(false, std::memory_order_release);
    g_hooked_title_base.store(0, std::memory_order_release);
    g_active_processor.store(nullptr, std::memory_order_release);
    title_base_.store(0, std::memory_order_release);
}

} // namespace vradio
