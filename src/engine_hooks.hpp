#pragma once

#include "common.hpp"
#include "ring_buffer.hpp"
#include <array>
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace lr::engine {

struct StationInit {
    std::string id;                    // folder slug (unique)
    std::string display_name;          // shown on the wheel
    std::vector<uint8_t> icon_rgba;    // 256x256 RGBA8 (kIconBytes)
};

// Check whether the game has initialized its radio manager, template station, UI table, and icon slots.
bool is_game_ready(uintptr_t image);

// Install all multi-station hooks (clones, wheel UI row scan, text/song labels, icons, WavePlayer audio).
// Must be called once after is_game_ready(image) returns true.
bool install_all(uintptr_t image, const std::vector<StationInit>& stations, StereoRingBuffer<>* ring);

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

// Read-only HUD state checks (safe on any thread).
bool is_radio_wheel_open(uintptr_t image);
bool is_pause_menu_open(uintptr_t image);

// Cleanly restore vtable & function hooks on DLL unload.
void teardown_all();

// Exposed for unit testing of row scan and safe wheel view retargeting.
void test_row_scan_entry(uintptr_t rows, uint16_t count, uint32_t hash, uintptr_t out);
uintptr_t test_steer_view(uintptr_t view, uintptr_t expected_left, uintptr_t new_record);

} // namespace lr::engine
