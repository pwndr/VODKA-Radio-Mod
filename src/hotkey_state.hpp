#pragma once

#include "config.hpp"

#include <array>
#include <cstdint>
#include <vector>

namespace vradio {

enum class RadioAction : uint8_t {
    TogglePlay = 0,
    NextTrack,
    PrevTrack,
    NextStation,
    VolumeUp,
    VolumeDown,
    ToggleGameMute,
    ShowHud,
    BindCurrentStation,
    Count
};

struct KeyStateSnapshot {
    bool ctrl = false;
    bool alt = false;
    bool shift = false;
    std::array<bool, 256> keys{};

    bool is_down(uint32_t vk) const noexcept {
        return vk < keys.size() && keys[vk];
    }
};

// Pure, edge-triggered hotkey state machine with debounce (fully testable offline).
class HotkeyStateMachine {
public:
    explicit HotkeyStateMachine(const RadioConfig& cfg, uint64_t debounce_ms = 180) noexcept
        : debounce_ms_(debounce_ms) {
        update_bindings(cfg);
    }

    void update_bindings(const RadioConfig& cfg) noexcept {
        bindings_[static_cast<size_t>(RadioAction::TogglePlay)] = cfg.key_toggle_play;
        bindings_[static_cast<size_t>(RadioAction::NextTrack)] = cfg.key_next_track;
        bindings_[static_cast<size_t>(RadioAction::PrevTrack)] = cfg.key_prev_track;
        bindings_[static_cast<size_t>(RadioAction::NextStation)] = cfg.key_next_station;
        bindings_[static_cast<size_t>(RadioAction::VolumeUp)] = cfg.key_volume_up;
        bindings_[static_cast<size_t>(RadioAction::VolumeDown)] = cfg.key_volume_down;
        bindings_[static_cast<size_t>(RadioAction::ToggleGameMute)] = cfg.key_toggle_game_mute;
        bindings_[static_cast<size_t>(RadioAction::ShowHud)] = cfg.key_show_hud;
        bindings_[static_cast<size_t>(RadioAction::BindCurrentStation)] = cfg.key_bind_station;
    }

    std::vector<RadioAction> poll(const KeyStateSnapshot& snap, uint64_t now_ms) {
        std::vector<RadioAction> fired;
        constexpr size_t kCount = static_cast<size_t>(RadioAction::Count);
        for (size_t i = 0; i < kCount; ++i) {
            const auto& b = bindings_[i];
            const bool active = b.vk != 0 &&
                                (snap.ctrl == b.ctrl) &&
                                (snap.alt == b.alt) &&
                                (snap.shift == b.shift) &&
                                snap.is_down(b.vk);
            const bool rising = active && !was_active_[i];
            was_active_[i] = active;
            if (rising) {
                const bool repeat_ok = (last_fire_ms_[i] == 0) ||
                                       (now_ms >= last_fire_ms_[i] + debounce_ms_);
                if (repeat_ok) {
                    last_fire_ms_[i] = now_ms;
                    fired.push_back(static_cast<RadioAction>(i));
                }
            }
        }
        return fired;
    }

private:
    static constexpr size_t kActionCount = static_cast<size_t>(RadioAction::Count);
    uint64_t debounce_ms_ = 180;
    std::array<HotkeyBinding, kActionCount> bindings_{};
    std::array<bool, kActionCount> was_active_{};
    std::array<uint64_t, kActionCount> last_fire_ms_{};
};

} // namespace vradio
