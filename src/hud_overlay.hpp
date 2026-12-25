#pragma once

#include "common.hpp"
#include <atomic>
#include <mutex>
#include <string>
#include <thread>

namespace lr {

struct HudSnapshot {
    bool enabled = true;
    bool wheel_open = false;          // Radio wheel currently open on one of our custom stations
    bool custom_active = false;       // Player is currently tuned to a custom station
    bool radio_off = false;           // Highlighted on wheel while car radio is currently OFF
    bool paused = false;
    bool using_gamepad = false;
    float volume = 1.0f;              // Effective station volume (0.0 .. 2.0+)
    float hud_x = 0.50f;              // Horizontal center (fraction of game width)
    float hud_y = 0.285f;             // Top edge right under the radio wheel song lines (fraction of height)
    std::string station_name;

    // Live track playback progress (shown above volume bar when radio wheel is open)
    bool has_track = false;
    double elapsed_sec = 0.0;
    double duration_sec = 0.0;

    // Displayed key labels (derived from local_radio.ini bindings)
    std::string key_vol_down = "-";
    std::string key_vol_up   = "+";
    std::string key_prev     = "HOME";
    std::string key_next     = "END";
    std::string key_pause    = "PAUSE";

    // Bumped whenever user changes volume/pause so a brief compact toast appears even if wheel is closed
    uint64_t toast_seq = 0;
};

// Lightweight click-through per-pixel-alpha HUD overlay styled to match GTA VI's native radio wheel UI.
// Stays hidden (0% CPU / 0% GPU) whenever the radio wheel is closed and no volume toast is active.
class HudOverlay {
public:
    HudOverlay() = default;
    ~HudOverlay();
    HudOverlay(const HudOverlay&) = delete;
    HudOverlay& operator=(const HudOverlay&) = delete;

    void start();
    void stop();
    void update(const HudSnapshot& snap);

private:
    void ui_thread_main();

    std::mutex mu_;
    HudSnapshot snap_;
    std::atomic<bool> running_{false};
    HANDLE wake_event_ = nullptr;
    std::thread thread_;
};

} // namespace lr
