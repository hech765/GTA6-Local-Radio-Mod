#pragma once

#include "common.hpp"
#include "ring_buffer.hpp"
#include <array>
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace lr::engine {

enum class WheelOrder {
    Alphabetical = 0, // Insert custom stations alphabetically alongside vanilla stations
    First,            // Place all custom stations at the start of the radio wheel
    Last,             // Place all custom stations at the end of the radio wheel
    Default,          // Legacy VCRR-adjacent placement
};

struct StationInit {
    std::string id;                    // folder slug (unique)
    std::string display_name;          // shown on the wheel
    std::vector<uint8_t> icon_rgba;    // 256x256 RGBA8 (kIconBytes)
    bool has_manual_order = false;     // optional station.ini `order =` override (1-based wheel slot)
    int manual_order = 0;
};

// Check whether the game has initialized its radio manager, template station, UI table, and icon slots.
bool is_game_ready(uintptr_t image);

// Install all multi-station hooks (clones, wheel UI row scan, text/song labels, icons, WavePlayer audio).
// Must be called once after is_game_ready(image) returns true.
bool install_all(uintptr_t image,
                 const std::vector<StationInit>& stations,
                 StereoRingBuffer<>* ring,
                 WheelOrder wheel_order = WheelOrder::Alphabetical);

// Call periodically (~2-5 Hz) from the control thread to publish custom station icons once the game loads its own.
void keep_icons(uintptr_t image);

// Update the Now Playing title/artist displayed on the radio wheel for station `idx`.
void set_station_song(int idx, const std::string& title, const std::string& artist);

// Queue a 256x256 RGBA8 album cover for station `idx` on the radio wheel.
// Pass an empty vector to restore the station's own icon (icon.png or vinyl badge).
void set_station_cover(int idx, uint64_t pixel_hash, std::vector<uint8_t> rgba_256);

// Set which custom station index (-1 = none) should receive live audio from the ring buffer, plus user output gain.
void set_active_audio_station(int idx, float volume_gain);

// Returns which custom station index is currently active/tuned by the player (-1 if none),
// or actively being rendered by any radio emitter in the world.
int detect_active_station(uintptr_t image, bool* out_in_car_playing = nullptr);

// Returns which custom station index is currently selected/highlighted on the player's radio (-1 if none),
// even before playback starts (e.g. while browsing the radio wheel).
int detect_tuned_station(uintptr_t image);

// Read-only HUD, vehicle & wearable state checks (safe on any thread).
bool is_radio_wheel_open(uintptr_t image);
bool is_pause_menu_open(uintptr_t image);
bool is_phone_open(uintptr_t image);
bool is_player_in_vehicle(uintptr_t image);
bool are_headphones_equipped(uintptr_t image);
// True when either the car radio or on-foot headphone radio is actively playing a station
// OTHER than `ignore_station_idx` (including any vanilla station like Afrobank FM).
bool is_other_radio_playing(uintptr_t image, int ignore_station_idx);
// Request tuning & turning ON GTA VI's native on-foot headphone radio to custom station `idx`
// (executed safely on GTA VI's game thread on the next tick).
void request_tune_headphone_radio(int station_idx);

// Returns true once whenever the player selects/launches the native "Music" app icon
// inside GTA VI's in-game phone home screen.
bool consume_phone_music_launch();
// True if the native phone grid hooks installed cleanly.
bool is_native_phone_app_ready();

constexpr int kPhoneScreenW = 512;
constexpr int kPhoneScreenH = 1024;
constexpr size_t kPhoneScreenBytes = static_cast<size_t>(kPhoneScreenW) * kPhoneScreenH * 4;

// True if native 3D phone screen (wallpaper texture override) hooks are ready.
bool is_phone_screen_ready();

// Show or update the live 512x1024 RGBA8 Music app screen directly on GTA VI's 3D phone glass.
// Calling with `active = true` hides the home grid/reminders/bottom pill and swaps the wallpaper
// to a double-buffered native texture containing `rgba_512x1024`.
// Calling with `active = false` restores the original wallpaper, home grid, reminders, and pill.
bool set_phone_music_screen(bool active, const uint8_t* rgba_512x1024 = nullptr, size_t byte_len = 0);

// Returns true once whenever the player presses the in-game phone Back input (0xDE4D21CB)
// while the 3D phone Music screen is active (event is consumed so the phone stays open).
bool consume_phone_music_back();

// Cleanly restore vtable & function hooks on DLL unload.
void teardown_all();

// Exposed for unit testing of row scan, safe wheel view retargeting, and wheel ordering.
void test_row_scan_entry(uintptr_t rows, uint16_t count, uint32_t hash, uintptr_t out);
uintptr_t test_steer_view(uintptr_t view, uintptr_t expected_left, uintptr_t new_record);

struct TestWheelItem {
    uintptr_t ptr = 0;
    std::string name;
    bool is_custom = false;
    bool has_manual_order = false;
    int manual_order = 0;
};
std::vector<uintptr_t> test_order_wheel_items(const std::vector<TestWheelItem>& vanilla_in_order,
                                              const std::vector<TestWheelItem>& custom_items,
                                              WheelOrder mode);

} // namespace lr::engine
