#pragma once

#include "common.hpp"
#include <cstdint>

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
    ControlAction poll();

private:
    ControlKeys keys_;
    bool prev_next_ = false;
    bool prev_prev_ = false;
    bool prev_pause_ = false;
    bool prev_vup_ = false;
    bool prev_vdown_ = false;
    bool prev_rescan_ = false;
    bool prev_pad_next_ = false;
    bool prev_pad_prev_ = false;
};

int parse_vk_name(const std::string& name, int fallback_vk);

} // namespace lr
