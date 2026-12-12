#pragma once

#include "custom_radio_station.hpp"
#include "game_offsets.hpp"
#include "ring_buffer.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>

namespace vradio {

// Exact ABI structs verified against larp-upstream/crates/larp-hle/src/modules/apu.rs:78-127.
#pragma pack(push, 1)
struct XApuCommandId {
    uint32_t kind;     // 1=ACTIVATE, 2=DEACTIVATE, 3=PROCESS, 4=NOTIFY, 5=RESET
    uint32_t stream;   // 0..255
    uint32_t sequence;
    uint32_t options;
    uint64_t context;
};

struct XApuActivate {
    XApuCommandId id;
    uint32_t channels;
    uint32_t init_length;
    const void* init;
    float start_pitch;
    uint32_t processing_length;
    void* processing;
};

struct XApuResult {
    XApuCommandId id;
    uint32_t state;
    uint64_t state_data;
    uint64_t usec;
    int32_t error;
    uint32_t frames;
    uint32_t output_length;
    uint8_t* output;
    float pitch;
    uint32_t input_length;
    const uint8_t* input;
};
#pragma pack(pop)

static_assert(sizeof(XApuCommandId) == 0x18, "XApuCommandId layout mismatch");
static_assert(sizeof(XApuResult) == 0x50, "XApuResult layout mismatch");

// Pure, offline-testable XApu PCM injector processor:
// - Passes ALL mono streams (channels == 1: SFX, NPC speech, gunshots, engines) through untouched.
// - Isolates ONLY ONE chosen GTA VI radio station (`target_station_index`), leaving loading/intro
//   music, mission score, and all other 18 radio stations 100% untouched.
// - Keeps tagged car/house emitters playing in 3D when stepping out of the car until deactivated.
class XApuRadioProcessor {
public:
    static constexpr int32_t kStationOff = -1;
    static constexpr int32_t kAutoBindStation = -1;

    explicit XApuRadioProcessor(SpscAudioRing<32768>& ring) noexcept;

    void set_enabled(bool enabled) noexcept { enabled_.store(enabled, std::memory_order_release); }
    void set_volume(float vol) noexcept;
    void set_target_station_index(int32_t idx) noexcept;
    void set_auto_bind_enabled(bool enabled) noexcept { auto_bind_enabled_.store(enabled, std::memory_order_release); }
    bool is_enabled() const noexcept { return enabled_.load(std::memory_order_acquire); }
    int32_t target_station_index() const noexcept { return target_station_index_.load(std::memory_order_acquire); }
    int32_t last_observed_station() const noexcept { return last_observed_station_.load(std::memory_order_acquire); }
    int32_t observed_station_count() const noexcept { return observed_station_count_.load(std::memory_order_acquire); }

    // Binds the custom radio to whatever GTA VI station is currently active. Returns bound index or -1.
    int32_t bind_to_current_station() noexcept;

    // Updates current player radio wheel state (`active_station`: 0..count-1, or kStationOff).
    void update_game_radio_state(int32_t active_station, int32_t total_stations) noexcept;

    void on_enqueue(const XApuCommandId* cmd) noexcept;
    // Returns true if PCM was replaced in `res->output`.
    bool on_dequeue_result(XApuResult* res, uint64_t now_ms) noexcept;

    // True if GTA VI has actively consumed custom stereo radio frames within the last `window_ms`.
    bool is_game_radio_active(uint64_t now_ms, uint64_t window_ms = 350) const noexcept;

    uint64_t injected_blocks() const noexcept { return injected_blocks_.load(std::memory_order_relaxed); }
    uint64_t mono_passthrough_blocks() const noexcept { return mono_blocks_.load(std::memory_order_relaxed); }
    uint64_t skipped_non_target_stereo_blocks() const noexcept { return skipped_stereo_blocks_.load(std::memory_order_relaxed); }
    uint32_t active_primary_stream() const noexcept { return primary_stream_.load(std::memory_order_relaxed); }

private:
    static constexpr size_t kMaxStreams = 512;
    static constexpr size_t kMaxBlockFrames = 2048;

    SpscAudioRing<32768>& ring_;
    std::atomic<bool> enabled_{false};
    std::atomic<bool> auto_bind_enabled_{true};
    std::atomic<uint32_t> volume_bits_{0x3F400000u}; // 0.75f
    std::atomic<int32_t> target_station_index_{kAutoBindStation};
    std::atomic<int32_t> last_observed_station_{kStationOff};
    std::atomic<int32_t> observed_station_count_{0};
    std::atomic<uint64_t> last_stereo_activity_ms_{0};
    std::atomic<uint64_t> last_primary_pop_ms_{0};
    std::atomic<uint32_t> primary_stream_{0xFFFFFFFFu};
    std::atomic<uint64_t> injected_blocks_{0};
    std::atomic<uint64_t> mono_blocks_{0};
    std::atomic<uint64_t> skipped_stereo_blocks_{0};

    std::array<std::atomic<uint8_t>, kMaxStreams> stream_channels_{};
    // 0 = unclassified, 1 = our custom radio station, 2 = intro/score (never replace), 3 = other GTA VI radio station
    std::array<std::atomic<uint8_t>, kMaxStreams> stream_role_{};

    // Cached most recent 20 ms stereo block for multi-emitter sync (e.g. car + house radio)
    std::array<float, kMaxBlockFrames * 2> last_block_{};
    size_t last_block_frames_ = 0;
    GainRamp ramp_{48000, 15.0f};
};

// Manages discovering the mapped game_scarlett_master.exe image in vodka.exe,
// validating its PE fingerprint + XApu thunks, and installing/restoring the 2 IAT hooks atomically.
class XApuIatHookManager {
public:
    explicit XApuIatHookManager(SpscAudioRing<32768>& ring) noexcept;
    ~XApuIatHookManager();

    XApuIatHookManager(const XApuIatHookManager&) = delete;
    XApuIatHookManager& operator=(const XApuIatHookManager&) = delete;

    // Configure whether to register a dedicated custom station ("VODKA") in GTA VI's radio wheel.
    void set_custom_station_options(bool enabled, const std::string& station_name);
    // Updates the live MP3 song title & artist displayed in GTA VI's native radio wheel under VODKA.
    void set_current_track_info(const std::string& title, const std::string& artist);

    // Scans process memory once for mapped game_scarlett_master.exe (1.0.2.1) and installs IAT hooks
    // once vodka.exe has bound its xapu.dll IAT slots. Returns true when installed.
    bool try_attach(std::string& status_out);
    void detach() noexcept;

    bool is_attached() const noexcept { return attached_.load(std::memory_order_acquire); }
    uintptr_t title_base() const noexcept { return title_base_.load(std::memory_order_acquire); }
    bool is_custom_station_registered() const noexcept { return custom_station_.is_station_registered(); }
    void* custom_station_ptr() const noexcept { return custom_station_.custom_station_ptr(); }
    uint64_t custom_station_ctext_hits() const noexcept { return custom_station_.ctext_hits(); }
    uint64_t custom_station_track_meta_hits() const noexcept { return custom_station_.track_meta_hits(); }
    bool is_custom_station_ui_registered() const noexcept { return custom_station_.is_ui_metadata_registered(); }
    uint16_t custom_station_ui_count() const noexcept { return custom_station_.ui_metadata_count(); }

    XApuRadioProcessor& processor() noexcept { return processor_; }
    const XApuRadioProcessor& processor() const noexcept { return processor_; }

private:
    XApuRadioProcessor processor_;
    CustomRadioStationManager custom_station_;
    bool create_custom_station_ = true;
    std::atomic<bool> attached_{false};
    std::atomic<uintptr_t> title_base_{0};
};

} // namespace vradio
