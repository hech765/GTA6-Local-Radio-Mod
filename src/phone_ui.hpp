#pragma once

#include "phone_music.hpp"

#include <atomic>
#include <cstdint>
#include <thread>

namespace lr {

// Native 3D In-Game Mobile "Music" App UI (Path A — renders directly onto GTA VI's
// 3D phone glass via a double-buffered 512x1024 wallpaper texture override).
// - Zero floating Win32 overlay windows, zero D3D12/DLSS/Frame-Gen hooks.
// - Sleeps at ~0% CPU/GPU when closed; event-driven texture updates when open.
// - Keyboard + Xbox controller (XInput) navigation and safe typing capture.
class PhoneUi {
public:
    PhoneUi() = default;
    ~PhoneUi();
    PhoneUi(const PhoneUi&) = delete;
    PhoneUi& operator=(const PhoneUi&) = delete;

    void start(PhoneMusic* music, int toggle_vk);
    void stop();

    // Updated periodically from StationManager::control_loop().
    void set_game_state(bool game_phone_open, bool pause_menu_open);

    // True while the Music app screen is active on the 3D in-game phone glass.
    bool is_app_open() const { return app_open_.load(std::memory_order_acquire); }

    // Open, toggle, or close the phone Music app (launched from native in-game phone tile or F8).
    void open_app(bool from_native_phone = true);
    void toggle_app();
    void close_app();

private:
    void ui_thread_main();

    PhoneMusic* music_ = nullptr;
    int toggle_vk_ = VK_F8;

    std::atomic<bool> running_{false};
    std::atomic<bool> game_phone_open_{false};
    std::atomic<bool> pause_menu_open_{false};
    std::atomic<bool> app_open_{false};
    std::atomic<bool> opened_from_phone_{false};
    std::atomic<bool> dirty_{true};

    HANDLE wake_ev_ = nullptr;
    std::thread thread_;
};

} // namespace lr
