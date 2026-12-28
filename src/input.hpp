#pragma once

#include "common.hpp"
#include <cstdint>
#include <string>

namespace lr {

enum class ControlAction {
    None,
    NextTrack,
    PrevTrack,
    PlayPause,
    VolUp,
    VolDown,
    Rescan
};

struct ControlKeys {
    int next_vk = VK_END;
    int prev_vk = VK_HOME;
    int pause_vk = VK_PAUSE;
    int vol_up_vk = VK_OEM_PLUS;
    int vol_down_vk = VK_OEM_MINUS;
    int rescan_vk = VK_F9;
    bool controller_wheel_skip = true;
};

class InputPoller {
public:
    explicit InputPoller(const ControlKeys& keys);
    // Poll keyboard & XInput controller (only fires when current process owns the foreground window).
    // Supports hold-to-repeat on Volume Up/Down for smooth slider adjustment.
    ControlAction poll();

    // True if the most recent input activity came from an Xbox/XInput controller.
    bool using_gamepad() const { return using_gamepad_; }

    // True only while a volume up/down key or gamepad button is physically held down.
    bool is_holding_volume() const { return holding_volume_; }

private:
    ControlKeys keys_;
    bool prev_next_ = false;
    bool prev_prev_ = false;
    bool prev_pause_ = false;
    bool prev_rescan_ = false;
    bool prev_pad_next_ = false;
    bool prev_pad_prev_ = false;
    bool prev_pad_pause_ = false;

    // Hold-to-repeat timers for smooth volume adjustment
    ULONGLONG vup_next_ms_ = 0;
    ULONGLONG vdown_next_ms_ = 0;
    ULONGLONG pad_vup_next_ms_ = 0;
    ULONGLONG pad_vdown_next_ms_ = 0;

    bool using_gamepad_ = false;
    bool holding_volume_ = false;
    WORD last_pad_buttons_ = 0;
    int active_pad_slot_ = -1;
    ULONGLONG next_pad_probe_ms_ = 0;
};

int parse_vk_name(const std::string& name, int fallback_vk);
std::string vk_to_label(int vk);

} // namespace lr
