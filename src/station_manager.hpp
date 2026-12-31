#pragma once

#include "audio_decoder.hpp"
#include "common.hpp"
#include "engine_hooks.hpp"
#include "hud_overlay.hpp"
#include "input.hpp"
#include "phone_music.hpp"
#include "phone_ui.hpp"
#include "ring_buffer.hpp"
#include "sabrina_sync.hpp"
#include "tags.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace lr {

struct GlobalConfig {
    std::filesystem::path stations_dir;
    bool shuffle = true;
    bool radio_clock = true;
    bool remember_position = true;
    bool album_art = true;
    bool show_hud = true;
    float hud_x = 0.50f;
    float hud_y = 0.285f;
    engine::WheelOrder wheel_order = engine::WheelOrder::Alphabetical;
    bool normalize_lufs = true;
    float target_lufs = -14.0f;
    float master_volume = 1.0f;
    int phone_music_vk = VK_F8;
    ControlKeys keys;
    SyncConfig streaming;
};

struct TrackItem {
    std::filesystem::path path;
    TrackTags tags;
    bool tags_loaded = false;
    double duration_sec = 0.0;
};

struct StationData {
    std::string id;
    std::string name;
    std::filesystem::path dir;
    bool shuffle = true;
    bool radio_clock = true;
    float volume = 1.0f;
    bool has_stream_links = false;
    bool is_phone_station = false;
    std::string sync_status_title;
    std::string sync_status_subtitle;

    std::vector<TrackItem> tracks;
    std::vector<size_t> order;
    size_t order_pos = 0;
    double elapsed_sec = 0.0;
    std::chrono::steady_clock::time_point last_clock_update{};
    bool paused = false;
};

class StationManager {
public:
    explicit StationManager(const std::filesystem::path& base_dir);
    ~StationManager();

    // Load config, scan station folders, and build initial station list for engine::install_all.
    std::vector<engine::StationInit> initialize();

    // Start background control + decoder threads (after engine hooks are installed).
    void start(uintptr_t game_image);

    // Stop all threads and save state/loudness cache.
    void stop();

    // Synchronously pre-sync all stations with links.txt (used by installer before launching GTA VI).
    // Returns number of newly downloaded tracks (>= 0), or -1 on error.
    int presync_now();

    StereoRingBuffer<>* ring() { return &ring_; }
    engine::WheelOrder wheel_order() const { return cfg_.wheel_order; }

private:
    void ensure_default_files();
    void load_config();
    void scan_station_tracks(StationData& st, bool preserve_current);
    void rebuild_play_order(StationData& st, bool keep_current);
    void ensure_track_tags(StationData& st, size_t track_idx);
    void advance_radio_clock(StationData& st, std::chrono::steady_clock::time_point now);
    void load_state();
    void save_state();

    void control_loop();
    void decoder_loop();
    void prefetch_loop();

    void switch_to_station(int idx);
    void handle_control_action(ControlAction act, int tuned_idx, bool& out_bump_toast);
    void publish_now_playing(int idx);
    void on_track_ready(int station_idx, const std::filesystem::path& path);
    void on_sync_status(int station_idx, const std::string& title, const std::string& subtitle);
    void on_phone_music_changed();
    void sync_phone_station_locked(bool force_reload);
    void request_prefetch_next(int station_idx);

    struct PrefetchJob {
        std::filesystem::path path;
        std::filesystem::path station_dir;
        bool has_replaygain = false;
        float replaygain_db = 0.0f;
        uint64_t seq = 0;
    };
    struct PrefetchedCover {
        std::filesystem::path path;
        uint64_t hash = 0;
        std::vector<uint8_t> rgba;
        bool valid = false;
    };

    std::filesystem::path base_dir_;
    GlobalConfig cfg_;
    LoudnessCache loudness_;
    StereoRingBuffer<> ring_;
    HudOverlay hud_;
    SabrinaSync sabrina_sync_;
    PhoneMusic phone_music_;
    PhoneUi phone_ui_;
    int phone_station_idx_ = -1;
    std::string last_phone_vid_;
    bool was_in_veh_ = false;
    uint64_t last_phone_play_seq_ = 0;

    std::mutex mu_;
    std::condition_variable cv_;
    std::vector<StationData> stations_;

    std::mutex prefetch_mu_;
    std::condition_variable prefetch_cv_;
    PrefetchJob prefetch_job_;
    PrefetchedCover prefetched_cover_;
    uint64_t prefetch_seq_ = 0;

    uintptr_t game_image_ = 0;
    std::atomic<bool> running_{false};
    int active_idx_ = -1;
    uint64_t command_gen_ = 0; // incremented on skip / station switch / seek
    bool need_seek_ = false;
    double seek_target_sec_ = 0.0;

    std::thread control_thread_;
    std::thread decoder_thread_;
    std::thread prefetch_thread_;
};

} // namespace lr
