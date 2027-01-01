#pragma once

#include "track_matcher.hpp"

#include <atomic>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <vector>

namespace lr {

struct DirectEndpoints {
    std::string deezer_api = "https://api.deezer.com";
    std::string itunes_lookup = "https://itunes.apple.com/lookup";
    std::string odesli_api = "https://api.song.link/v1-alpha.1/links";
    std::string ytm_innertube = "https://music.youtube.com/youtubei/v1/search";
    std::string ytm_browse = "https://music.youtube.com/youtubei/v1/browse";
    std::string yt_oembed = "https://www.youtube.com/oembed";
    std::string spotify_embed_base = "https://open.spotify.com/embed";
    std::string apple_music_web_base = "https://music.apple.com";
    std::string tidal_embed_base = "https://embed.tidal.com";
};

struct ResolvedResource {
    std::string title;
    std::string cover_url;
    std::vector<ResolvedTrack> tracks;
};

// Strictly validate an 11-character YouTube video ID ([A-Za-z0-9_-]{11}).
bool is_valid_youtube_video_id(const std::string& id);

// Extract a valid 11-character YouTube video ID from watch?v=, youtu.be/, shorts/, embed/, or live/ URLs.
// Returns empty string if none found.
std::string extract_youtube_video_id(const std::string& url);

// True if `url` is a YouTube or YouTube Music URL containing a `list=` playlist parameter
// (or `/playlist` path).
bool is_youtube_playlist_url(const std::string& url);

// Resolve a public Spotify, Apple Music, Deezer, Tidal, Qobuz, or YouTube/YT Music link into track
// metadata with zero backend server, zero API keys, and zero cookies.
bool resolve_link_direct(const std::string& url,
                         int max_tracks,
                         ResolvedResource& out,
                         std::string* out_err = nullptr,
                         const DirectEndpoints& ep = {});

// Resolve a Plex server link (plex://playlist|album|track|artist/<id>, direct server URL,
// or Plex Web URL) into tracks with direct audio stream URLs (no yt-dlp required).
bool resolve_plex_direct(const std::string& url,
                         const std::string& configured_plex_url,
                         const std::string& configured_plex_token,
                         int max_tracks,
                         ResolvedResource& out,
                         std::string* out_err = nullptr,
                         std::string* out_effective_token = nullptr);

// Match a ResolvedTrack to an exact 11-character YouTube video ID via:
//  1) Existing valid `track.youtube_video_id` (score 100.0)
//  2) Odesli exact platform lookup on `track.source_url` (score 100.0)
//  3) YouTube Music InnerTube WEB_REMIX search + rank_track_candidates() (>= kTrackMatchThreshold)
// Returns empty string if no confident match is found.
std::string match_youtube_video_id(const ResolvedTrack& track,
                                   const DirectEndpoints& ep = {},
                                   double* out_score = nullptr,
                                   std::string* out_err = nullptr);

// Locate yt-dlp.exe by checking:
//  1) `configured_path` (if non-empty)
//  2) `<mod_dir>/tools/yt-dlp/yt-dlp.exe` (one-folder build — zero PyInstaller temp unpacking)
//  3) `<mod_dir>/tools/yt-dlp.exe` (legacy one-file build)
//  4) `<mod_dir>/yt-dlp.exe`
//  5) `yt-dlp.exe` on system PATH via SearchPathW
// Returns empty path if not found.
std::filesystem::path find_ytdlp_executable(const std::string& configured_path,
                                            const std::filesystem::path& mod_dir);

// Locate deno.exe JS runtime for yt-dlp (--js-runtimes deno:<path>) so YouTube's JS
// playback/anti-throttling challenges are solved cleanly without 403 errors.
std::filesystem::path find_deno_executable(const std::filesystem::path& ytdlp_exe);

struct YtmSearchResult {
    bool is_album = false;
    std::string id;        // 11-char videoId (song) or MPREb_... browseId (album)
    std::string title;
    std::string artist;
    std::string album;
    std::string cover_url;
    int duration_seconds = 0;
};

// Search YouTube Music directly via InnerTube WEB_REMIX (songs or albums, zero API keys).
bool search_youtube_music(const std::string& query,
                          bool search_albums,
                          int limit,
                          std::vector<YtmSearchResult>& out,
                          std::string* out_err = nullptr,
                          const DirectEndpoints& ep = {});

// Expand a YouTube Music album browseId (e.g. MPREb_...) into its full playable track list.
bool resolve_ytm_album(const std::string& browse_id,
                       int max_tracks,
                       ResolvedResource& out,
                       std::string* out_err = nullptr,
                       const DirectEndpoints& ep = {});

struct ResolvedAudioStream {
    std::string video_id;
    std::string url;
    std::string ext;
    std::string user_agent;
};

// Resolve direct HTTPS audio stream URLs for a batch of validated 11-character YouTube video IDs
// in ONE single yt-dlp process (zero per-track spawns; downloaded via native C++ WinHTTP).
std::unordered_map<std::string, ResolvedAudioStream>
resolve_youtube_audio_urls_batch(const std::filesystem::path& ytdlp_exe,
                                 const std::vector<std::string>& video_ids,
                                 const std::atomic<bool>& running,
                                 std::string* out_err = nullptr);

// Fast-start progressive preview: calls YouTube InnerTube IOS /player directly in C++ WinHTTP
// (~250-500 ms, zero yt-dlp/Deno spawn) and downloads up to the first 1 MiB (~60s of 128 kbps AAC)
// of itag 140 into `out_preview_path` (defragmented in-place to a playable .m4a).
// Sets `out_is_complete = true` if the entire track fit inside the 1 MiB fast fetch.
bool download_youtube_preview_fast(const std::string& video_id,
                                   const std::filesystem::path& out_preview_path,
                                   const std::atomic<bool>& running,
                                   bool& out_is_complete,
                                   std::string* out_err = nullptr);

// Download audio for a strictly validated 11-character YouTube video ID using yt-dlp.exe
// launched directly via CreateProcessW (CREATE_NO_WINDOW, never cmd /c).
// Writes to `<output_stem_path>.<ext>`, sets `out_downloaded_file` to the verified non-empty file.
bool download_youtube_audio_ytdlp(const std::filesystem::path& ytdlp_exe,
                                  const std::string& video_id,
                                  const std::filesystem::path& output_stem_path,
                                  const std::atomic<bool>& running,
                                  std::filesystem::path& out_downloaded_file,
                                  std::string* out_err = nullptr,
                                  bool high_priority = false);

// Resolve a YouTube / YouTube Music playlist URL via `yt-dlp --flat-playlist --dump-single-json`.
bool resolve_yt_playlist_ytdlp(const std::filesystem::path& ytdlp_exe,
                               const std::string& playlist_url,
                               int max_tracks,
                               const std::atomic<bool>& running,
                               ResolvedResource& out,
                               std::string* out_err = nullptr);

} // namespace lr
