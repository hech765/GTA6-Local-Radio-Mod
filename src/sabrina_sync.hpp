#pragma once

#include "common.hpp"
#include "direct_resolver.hpp"

#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace lr {

enum class LinkPlatform {
    Unknown = 0,
    Spotify,
    AppleMusic,
    YouTubeMusic,
    YouTube,
    Tidal,
    Deezer,
    Qobuz,
    Plex,
};

struct StreamLink {
    std::string url;
    LinkPlatform platform = LinkPlatform::Unknown;
};

struct SyncConfig {
    bool enabled = true;
    std::string mode = "auto"; // "auto", "direct", or "sabrina"
    std::string backend_url = "http://127.0.0.1:8000";
    // Supported Sabrina Listens formats/qualities:
    //   format: "mp3" (with quality_kbps 320/256/192), "flac", "m4a"/"aac" (-> aac_256), or "original"
    //   (or pass an explicit quality_id directly: "mp3_320", "mp3_256", "mp3_192", "aac_256", "flac", "original")
    std::string format = "mp3";
    int quality_kbps = 320;
    int max_tracks_per_link = 50;
    std::string session_id; // X-Chords-Session (8..64 chars of [A-Za-z0-9_-]); auto-generated if empty/invalid
    std::string ytdlp_path; // Optional explicit path to yt-dlp.exe (auto-detected in mod_dir/tools, mod_dir, or PATH)
    std::string plex_url;   // Optional Plex Media Server base URL (e.g. http://192.168.1.50:32400)
    std::string plex_token; // Optional X-Plex-Token for Plex links
    std::filesystem::path mod_dir;
    DirectEndpoints direct_endpoints;
    int batch_size = 3;
    int poll_interval_ms = 500;
    int job_timeout_ms = 180000;
    int direct_pace_ms = 3000; // cooldown between background yt-dlp downloads after first 2 tracks
};

struct SyncStation {
    int station_idx = -1;
    std::filesystem::path dir;
    std::string name;
};

using TrackReadyCallback = std::function<void(int station_idx, const std::filesystem::path& file_path)>;
using SyncStatusCallback = std::function<void(int station_idx, const std::string& title, const std::string& subtitle)>;

struct SyncWheelError {
    std::string title;
    std::string subtitle;
};

// Map an internal sync error string into a concise, actionable wheel title + subtitle.
SyncWheelError format_sync_error_for_wheel(const std::string& raw_err,
                                           bool missing_ytdlp,
                                           bool download_failed);

// ---- Platform & link helpers ----

const char* platform_name(LinkPlatform p);

// Classify a music URL into Spotify, Apple Music, YouTube Music, YouTube, Tidal, Deezer, or Unknown.
// Accepts http(s) URLs for open.spotify.com, play.spotify.com, spotify.link, music.apple.com,
// music.youtube.com, youtube.com, www.youtube.com, m.youtube.com, youtu.be,
// tidal.com, www.tidal.com, listen.tidal.com, deezer.com, www.deezer.com,
// deezer.page.link, link.deezer.com, as well as spotify:<type>:<id> URIs.
LinkPlatform classify_stream_url(const std::string& url);

// Parse a station's links.txt (one URL per line; ignores blank lines, '#' / ';' comments,
// and unsupported URLs; preserves order and deduplicates).
std::vector<StreamLink> parse_links_file(const std::filesystem::path& links_path);

// Fast check used by StationManager::initialize() to detect streaming-enabled station folders.
bool station_has_stream_links(const std::filesystem::path& station_dir);

// Map (format, quality_kbps) to a valid Sabrina Listens QualityId literal:
//   "mp3_320" | "mp3_256" | "mp3_192" | "aac_256" | "flac" | "original"
std::string resolve_quality_id(const std::string& format, int quality_kbps);

// Sanitize a track title/artist into a safe Windows filename stem (UTF-8 safe).
std::string sanitize_filename(const std::string& raw, size_t max_len = 120);

// Validate/generate an X-Chords-Session header value (8..64 chars of [A-Za-z0-9_-]).
bool is_valid_session_id(const std::string& id);
std::string generate_session_id();

// ---- Persistent synced track index (.sabrina_synced.tsv) ----

class SyncedTrackStore {
public:
    void load(const std::filesystem::path& tsv_path);

    // True iff `key` is recorded AND the referenced cached audio file exists and is non-empty.
    bool is_synced(const std::string& key, const std::filesystem::path& station_dir) const;

    // Record key -> relative path (under station_dir) and atomically persist to .sabrina_synced.tsv.
    bool record(const std::string& key, const std::filesystem::path& rel_path);

    size_t size() const { return entries_.size(); }
    const std::unordered_map<std::string, std::string>& entries() const { return entries_; }

private:
    bool save_locked() const;

    std::filesystem::path tsv_path_;
    std::unordered_map<std::string, std::string> entries_;
};

// ---- Background streaming music sync via hech765/sabrina-listens ----

class SabrinaSync {
public:
    SabrinaSync() = default;
    ~SabrinaSync();
    SabrinaSync(const SabrinaSync&) = delete;
    SabrinaSync& operator=(const SabrinaSync&) = delete;

    // Set sync configuration and track-ready / optional status callback (safe to call before start()).
    // Note: callbacks are ALWAYS invoked without holding any internal SabrinaSync mutex.
    void configure(const SyncConfig& cfg,
                   TrackReadyCallback on_track_ready,
                   SyncStatusCallback on_status = {});

    // Register station folders to monitor for links.txt.
    void set_stations(std::vector<SyncStation> stations);

    // Start background sync thread ONLY if enabled and at least one station has a non-empty links.txt.
    // Returns true if the background thread was started, false if idle (zero network overhead).
    bool start();

    // Trigger a live resync (e.g. on F9). Spawns the worker if enabled and links.txt now exists.
    void request_resync();

    // Gracefully stop background sync and abort any in-flight HTTP downloads.
    void stop();

    bool is_running() const { return running_.load(std::memory_order_relaxed); }

    // Effective X-Chords-Session ID (after auto-generation if configured session_id was empty/invalid).
    std::string effective_session_id() const;

    // Execute one full sync pass synchronously across all registered stations (used by worker_loop and tests).
    // Returns total number of newly downloaded tracks in this pass.
    int sync_once(const std::atomic<bool>& running_flag);

private:
    void worker_loop();
    int sync_station(const SyncStation& st,
                     const SyncConfig& cfg,
                     const std::string& base_url,
                     const std::string& session_id,
                     const TrackReadyCallback& cb,
                     const SyncStatusCallback& status_cb,
                     const std::atomic<bool>& running_flag) const;
    int sync_station_direct(const SyncStation& st,
                            const SyncConfig& cfg,
                            const std::filesystem::path& ytdlp_exe,
                            const TrackReadyCallback& cb,
                            const SyncStatusCallback& status_cb,
                            const std::atomic<bool>& running_flag) const;
    int sync_plex_link(const SyncStation& st,
                       const StreamLink& link,
                       const SyncConfig& cfg,
                       SyncedTrackStore& store,
                       std::unordered_set<std::string>& seen_keys,
                       const TrackReadyCallback& cb,
                       const std::atomic<bool>& running_flag,
                       bool* out_had_cached = nullptr,
                       std::string* out_err = nullptr) const;
    bool check_backend_health(const std::string& base_url,
                              const std::string& session_id,
                              int timeout_ms = 1500,
                              bool log_failure = true) const;
    void maybe_download_station_cover(const SyncStation& st,
                                      const std::string& cover_url,
                                      const std::atomic<bool>& running_flag,
                                      const std::string& extra_headers = {}) const;
    void maybe_download_track_cover(const std::filesystem::path& audio_path,
                                    const std::string& cover_url,
                                    const std::atomic<bool>& running_flag,
                                    const std::string& extra_headers = {}) const;
    bool any_station_has_links_locked() const;

    mutable std::mutex mu_;
    std::condition_variable cv_;
    SyncConfig cfg_;
    std::string session_id_;
    TrackReadyCallback on_track_ready_;
    SyncStatusCallback on_status_;
    std::vector<SyncStation> stations_;

    std::atomic<bool> running_{false};
    mutable std::atomic<bool> logged_missing_ytdlp_{false};
    uint64_t sync_gen_ = 0;
    std::thread worker_;
};

} // namespace lr
