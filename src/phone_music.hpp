#pragma once

#include "audio_decoder.hpp"
#include "common.hpp"
#include "direct_resolver.hpp"

#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace lr {

struct PhoneTrack {
    std::string video_id;
    std::string title;
    std::string artist;
    std::string cover_url;
    int duration_seconds = 0;
};

struct PhonePlaylist {
    std::string name;
    std::vector<PhoneTrack> tracks;
};

struct PhoneNowPlaying {
    bool has_track = false;
    bool playing = false;
    bool paused = false;
    bool loading = false;
    bool is_preview = false;
    bool car_handoff = false;
    bool in_vehicle = false;
    bool headphones_equipped = false;
    bool no_headphones_blocked = false;
    float volume = 1.0f;
    double elapsed_sec = 0.0;
    double duration_sec = 0.0;
    size_t queue_pos = 0;
    size_t queue_size = 0;
    PhoneTrack track;
    std::filesystem::path cached_path;
    std::string status_note;
};

struct PhoneUiSnapshot {
    PhoneNowPlaying now;
    bool search_busy = false;
    bool search_albums_mode = false;
    std::string search_err;
    std::vector<YtmSearchResult> search_results;

    bool album_busy = false;
    std::string album_title;
    std::string album_artist;
    std::string album_cover;
    std::vector<PhoneTrack> album_tracks;

    std::vector<PhonePlaylist> playlists;
    size_t active_playlist_idx = 0;
    std::vector<PhoneTrack> queue;
    uint64_t revision = 0;
};

using PhoneCarNotifyCallback = std::function<void()>;

// Lightweight in-game Mobile "Music" backend:
// - Live YouTube Music Song & Album search (InnerTube WEB_REMIX, zero API keys)
// - Saved phone playlists (<mod_dir>/phone_music/playlists.tsv)
// - On-demand priority track caching (WinHTTP + yt-dlp + Deno, 1 GiB LRU cache)
// - Zero-overhead on-foot audio playback via dynamically loaded winmm waveOut
// - Seamless handoff to/from the "Music from Phone..." car radio station
class PhoneMusic {
public:
    PhoneMusic() = default;
    ~PhoneMusic();
    PhoneMusic(const PhoneMusic&) = delete;
    PhoneMusic& operator=(const PhoneMusic&) = delete;

    void initialize(const std::filesystem::path& mod_dir,
                    const std::string& configured_ytdlp_path,
                    LoudnessCache* loudness,
                    bool normalize_lufs,
                    float target_lufs,
                    PhoneCarNotifyCallback on_car_notify);
    void start();
    void stop();

    // ---- Search & Albums ----
    void request_search(const std::string& query, bool albums_mode);
    void request_album_detail(const std::string& browse_id,
                              const std::string& title,
                              const std::string& artist,
                              const std::string& cover_url);
    void clear_album_detail();

    // ---- Saved Playlists ----
    size_t create_playlist(const std::string& name);
    void set_active_playlist(size_t idx);
    bool add_track_to_playlist(size_t playlist_idx, const PhoneTrack& track);
    size_t add_tracks_to_playlist(size_t playlist_idx, const std::vector<PhoneTrack>& tracks);
    size_t save_album_as_playlist(const std::string& album_name, const std::vector<PhoneTrack>& tracks);
    void remove_track_from_playlist(size_t playlist_idx, size_t track_idx);
    void delete_playlist(size_t playlist_idx);

    // ---- Playback Controls (shared between Phone App and Car Radio) ----
    void play_track_now(const PhoneTrack& track);
    bool enqueue_track(const PhoneTrack& track);
    void remove_queue_index(size_t pos);
    void play_playlist(size_t playlist_idx, size_t start_pos = 0);
    void play_tracks(const std::vector<PhoneTrack>& tracks, size_t start_pos = 0);
    void play_queue_index(size_t pos);
    void next_track();
    void prev_track();
    void toggle_pause();
    void set_paused(bool paused);
    void adjust_volume(float delta);
    void set_volume(float vol);

    // ---- Headphones, Vehicle & Radio Handoff ----
    void set_headphones_equipped(bool equipped);
    void set_in_vehicle(bool in_vehicle);
    void set_external_radio_active(bool active);
    // Called by StationManager when the player tunes to/away from "Music from Phone...".
    void set_car_handoff(bool active, bool other_radio_took_over = false);
    // Called by StationManager while car/headphone radio is playing the phone's current track.
    void update_car_progress(double elapsed_sec, double duration_sec);
    void notify_car_track_finished();

    // Snapshot for UI rendering or StationManager handoff.
    PhoneNowPlaying now_playing() const;
    PhoneUiSnapshot ui_snapshot() const;
    uint64_t revision() const { return revision_.load(std::memory_order_acquire); }
    uint64_t user_play_seq() const { return user_play_seq_.load(std::memory_order_acquire); }

    std::filesystem::path cache_dir() const { return cache_dir_; }

private:
    void load_playlists();
    void save_playlists_locked();
    void request_download_locked(const PhoneTrack& tr);
    void evict_cache_lru();
    std::filesystem::path cached_audio_path(const std::string& video_id) const;
    std::filesystem::path preview_audio_path(const std::string& video_id) const;
    std::filesystem::path playable_audio_path(const std::string& video_id, bool* out_is_preview = nullptr) const;

    void search_loop();
    void download_loop();
    void audio_loop();

    std::filesystem::path mod_dir_;
    std::filesystem::path data_dir_;
    std::filesystem::path cache_dir_;
    std::filesystem::path playlists_path_;
    std::string configured_ytdlp_;
    LoudnessCache* loudness_ = nullptr;
    bool normalize_lufs_ = true;
    float target_lufs_ = -14.0f;
    PhoneCarNotifyCallback on_car_notify_;

    mutable std::mutex mu_;
    std::condition_variable search_cv_;
    std::condition_variable dl_cv_;
    std::condition_variable audio_cv_;

    std::vector<PhonePlaylist> playlists_;
    size_t active_playlist_idx_ = 0;

    std::vector<PhoneTrack> queue_;
    size_t queue_pos_ = 0;
    bool playing_ = false;
    bool paused_ = false;
    bool car_handoff_ = false;
    bool in_vehicle_ = false;
    bool headphones_equipped_ = false;
    bool external_radio_active_ = false;
    float volume_ = 1.0f;
    double elapsed_sec_ = 0.0;
    double duration_sec_ = 0.0;
    uint64_t play_gen_ = 0;
    std::string loading_id_;
    std::string status_note_;

    // Search request state
    uint64_t search_req_seq_ = 0;
    std::string search_req_query_;
    bool search_req_albums_ = false;
    bool search_busy_ = false;
    std::string search_err_;
    std::vector<YtmSearchResult> search_results_;

    // Album browse request state
    uint64_t album_req_seq_ = 0;
    std::string album_req_id_;
    std::string album_title_;
    std::string album_artist_;
    std::string album_cover_;
    bool album_busy_ = false;
    std::vector<PhoneTrack> album_tracks_;

    // Download queue (front = highest priority)
    struct DlJob {
        PhoneTrack track;
        bool high_priority = true;
    };
    std::vector<DlJob> dl_queue_;
    std::unordered_map<std::string, std::string> dl_failed_;

    std::atomic<bool> running_{false};
    std::atomic<bool> dl_active_ok_{true};
    std::atomic<uint64_t> revision_{1};
    std::atomic<uint64_t> user_play_seq_{0};
    std::thread search_thread_;
    std::thread dl_thread_;
    std::thread audio_thread_;
};

} // namespace lr
