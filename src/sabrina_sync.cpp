#include "sabrina_sync.hpp"
#include "audio_decoder.hpp"
#include "http_client.hpp"
#include "json_min.hpp"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <fstream>
#include <random>
#include <unordered_set>

namespace lr {
namespace {

bool is_safe_url_chars(const std::string& s) {
    if (s.empty() || s.size() > 2048) return false;
    for (unsigned char c : s) {
        if (c <= 0x20 || c >= 0x7F) return false;
    }
    return true;
}

bool parse_spotify_uri(const std::string& raw, std::string* out_https_url = nullptr) {
    std::string lower = to_lower_ascii(raw);
    if (lower.rfind("spotify:", 0) != 0) return false;

    size_t p1 = raw.find(':', 8);
    if (p1 == std::string::npos) return false;
    std::string kind = to_lower_ascii(raw.substr(8, p1 - 8));
    std::string id = raw.substr(p1 + 1);
    // Strip optional trailing query/colon suffix if present
    size_t extra = id.find_first_of(":?#");
    if (extra != std::string::npos) id = id.substr(0, extra);

    if (kind != "track" && kind != "album" && kind != "playlist" && kind != "artist") return false;
    if (id.empty() || id.size() > 64) return false;
    for (unsigned char c : id) {
        if (!std::isalnum(c)) return false;
    }
    if (out_https_url) {
        *out_https_url = "https://open.spotify.com/" + kind + "/" + id;
    }
    return true;
}

bool parse_plex_uri(const std::string& raw) {
    std::string lower = to_lower_ascii(raw);
    if (lower.rfind("plex://", 0) != 0) return false;
    size_t q = raw.find('?', 7);
    std::string rest = (q == std::string::npos) ? raw.substr(7) : raw.substr(7, q - 7);
    size_t slash = rest.find('/');
    if (slash == std::string::npos || slash == 0 || slash + 1 >= rest.size()) return false;
    std::string kind = to_lower_ascii(rest.substr(0, slash));
    std::string id = rest.substr(slash + 1);
    while (!id.empty() && id.back() == '/') id.pop_back();
    if (kind != "playlist" && kind != "playlists" &&
        kind != "album" && kind != "albums" &&
        kind != "track" && kind != "tracks" &&
        kind != "artist" && kind != "artists") {
        return false;
    }
    if (id.empty() || id.size() > 32) return false;
    for (unsigned char c : id) {
        if (!std::isdigit(c)) return false;
    }
    return true;
}

bool extract_http_host_and_path(const std::string& url,
                                std::string& out_host,
                                std::string& out_path,
                                std::string* out_port = nullptr) {
    if (out_port) out_port->clear();
    if (!is_safe_url_chars(url)) return false;
    std::string lower = to_lower_ascii(url);
    size_t scheme_len = 0;
    if (lower.rfind("https://", 0) == 0) scheme_len = 8;
    else if (lower.rfind("http://", 0) == 0) scheme_len = 7;
    else return false;

    size_t auth_end = url.find_first_of("/?#", scheme_len);
    std::string authority = (auth_end == std::string::npos)
        ? url.substr(scheme_len)
        : url.substr(scheme_len, auth_end - scheme_len);
    if (authority.empty() || authority.find('@') != std::string::npos) return false;

    // Strip optional :port
    size_t colon = authority.rfind(':');
    if (colon != std::string::npos) {
        std::string port_str = authority.substr(colon + 1);
        if (port_str.empty()) return false;
        for (unsigned char c : port_str) {
            if (!std::isdigit(c)) return false;
        }
        if (out_port) *out_port = port_str;
        authority = authority.substr(0, colon);
    }
    if (authority.empty()) return false;

    out_host = to_lower_ascii(authority);
    if (auth_end == std::string::npos) {
        out_path.clear();
    } else if (url[auth_end] == '/') {
        size_t path_end = url.find_first_of("?#", auth_end);
        out_path = (path_end == std::string::npos)
            ? url.substr(auth_end)
            : url.substr(auth_end, path_end - auth_end);
    } else {
        out_path.clear();
    }
    return true;
}

bool has_non_root_path(const std::string& path) {
    if (path.size() <= 1 || path[0] != '/') return false;
    for (size_t i = 1; i < path.size(); ++i) {
        if (path[i] != '/') return true;
    }
    return false;
}

bool is_safe_path_segment(const std::string& s) {
    if (s.empty() || s.size() > 128) return false;
    for (unsigned char c : s) {
        if (!(std::isalnum(c) || c == '_' || c == '-' || c == '.')) return false;
    }
    return s != "." && s != ".." && s.find("..") == std::string::npos;
}

std::string sanitize_tsv_field(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c == '\t' || c == '\r' || c == '\n') out.push_back(' ');
        else out.push_back(c);
    }
    return out;
}

std::string normalize_base_url(std::string url) {
    url = trim(std::move(url));
    while (!url.empty() && url.back() == '/') {
        url.pop_back();
    }
    return url;
}

std::string normalize_sync_mode(const std::string& raw) {
    std::string m = to_lower_ascii(trim(raw));
    if (m == "direct" || m == "sabrina" || m == "auto") return m;
    return "auto";
}

bool track_sidecar_cover_exists(const std::filesystem::path& audio_path) {
    static constexpr const wchar_t* kExts[] = { L".jpg", L".jpeg", L".png" };
    std::error_code ec;
    for (const wchar_t* ext : kExts) {
        auto p = audio_path;
        p.replace_extension(ext);
        if (std::filesystem::is_regular_file(p, ec)) return true;
    }
    return false;
}

bool cached_audio_stem_exists(const std::filesystem::path& stem_path) {
    static constexpr const wchar_t* kExts[] = {
        L".m4a", L".mp3", L".opus", L".ogg", L".flac", L".wav", L".aac"
    };
    std::error_code ec;
    for (const wchar_t* ext : kExts) {
        auto p = stem_path;
        p += ext;
        if (std::filesystem::exists(p, ec)) return true;
    }
    return false;
}

std::string sanitize_audio_ext(const std::string& raw_fmt, const std::string& fallback_fmt) {
    auto pick = [](const std::string& in) -> std::string {
        std::string f = to_lower_ascii(trim(in));
        if (!f.empty() && f[0] == '.') f.erase(0, 1);
        if (f == "mp3_320" || f == "mp3_256" || f == "mp3_192") return "mp3";
        if (f == "aac_256") return "m4a";
        if (f == "mp3" || f == "flac" || f == "m4a" || f == "aac" ||
            f == "ogg" || f == "opus" || f == "wav" || f == "wma") {
            return f;
        }
        return {};
    };
    std::string ext = pick(raw_fmt);
    if (!ext.empty()) return ext;
    ext = pick(fallback_fmt);
    if (!ext.empty()) return ext;
    return "mp3";
}

bool is_windows_reserved_name(const std::string& name) {
    std::string base = name;
    size_t dot = base.find('.');
    if (dot != std::string::npos) base = base.substr(0, dot);
    std::string upper;
    upper.reserve(base.size());
    for (unsigned char c : base) {
        upper.push_back(static_cast<char>(std::toupper(c)));
    }
    if (upper == "CON" || upper == "PRN" || upper == "AUX" || upper == "NUL") return true;
    if (upper.size() == 4 && (upper.rfind("COM", 0) == 0 || upper.rfind("LPT", 0) == 0)) {
        if (upper[3] >= '1' && upper[3] <= '9') return true;
    }
    return false;
}

void interruptible_sleep_ms(int total_ms, const std::atomic<bool>& running_flag) {
    constexpr int kStepMs = 25;
    int slept = 0;
    while (slept < total_ms && running_flag.load(std::memory_order_relaxed)) {
        int chunk = std::min(kStepMs, total_ms - slept);
        std::this_thread::sleep_for(std::chrono::milliseconds(chunk));
        slept += chunk;
    }
}

bool station_has_icon_file(const std::filesystem::path& station_dir) {
    static constexpr const wchar_t* kNames[] = {
        L"icon.png", L"icon.jpg", L"icon.jpeg", L"logo.png", L"logo.jpg"
    };
    std::error_code ec;
    for (const wchar_t* fname : kNames) {
        if (std::filesystem::is_regular_file(station_dir / fname, ec)) return true;
    }
    return false;
}

std::string hex8(uint32_t v) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%08x", v);
    return buf;
}

} // namespace

// ---- Public helpers ----

const char* platform_name(LinkPlatform p) {
    switch (p) {
        case LinkPlatform::Spotify:      return "spotify";
        case LinkPlatform::AppleMusic:   return "apple_music";
        case LinkPlatform::YouTubeMusic: return "youtube_music";
        case LinkPlatform::YouTube:      return "youtube";
        case LinkPlatform::Tidal:        return "tidal";
        case LinkPlatform::Deezer:       return "deezer";
        case LinkPlatform::Qobuz:        return "qobuz";
        case LinkPlatform::Plex:         return "plex";
        default:                         return "unknown";
    }
}

LinkPlatform classify_stream_url(const std::string& raw_url) {
    std::string url = trim(raw_url);
    if (url.empty()) return LinkPlatform::Unknown;

    if (parse_spotify_uri(url)) {
        return LinkPlatform::Spotify;
    }
    if (parse_plex_uri(url)) {
        return LinkPlatform::Plex;
    }

    std::string host, path, port;
    if (!extract_http_host_and_path(url, host, path, &port)) return LinkPlatform::Unknown;
    if (!has_non_root_path(path)) return LinkPlatform::Unknown;

    if (host == "open.spotify.com" || host == "play.spotify.com" || host == "spotify.link" || host == "spotify.app.link") {
        return LinkPlatform::Spotify;
    }
    if (host == "music.apple.com") {
        return LinkPlatform::AppleMusic;
    }
    if (host == "music.youtube.com") {
        return LinkPlatform::YouTubeMusic;
    }
    if (host == "youtube.com" || host == "www.youtube.com" || host == "m.youtube.com" || host == "youtu.be") {
        return LinkPlatform::YouTube;
    }
    if (host == "tidal.com" || host == "www.tidal.com" ||
        host == "listen.tidal.com" || host == "embed.tidal.com") {
        return LinkPlatform::Tidal;
    }
    if (host == "deezer.com" || host == "www.deezer.com" ||
        host == "deezer.page.link" || host == "link.deezer.com") {
        return LinkPlatform::Deezer;
    }
    if (host == "open.qobuz.com" || host == "play.qobuz.com" ||
        host == "qobuz.com" || host == "www.qobuz.com") {
        return LinkPlatform::Qobuz;
    }
    if (host == "app.plex.tv") {
        return LinkPlatform::Plex;
    }
    std::string lower_path = to_lower_ascii(path);
    if (port == "32400" ||
        lower_path.find("/playlists/") != std::string::npos ||
        lower_path.find("/library/metadata/") != std::string::npos) {
        return LinkPlatform::Plex;
    }
    return LinkPlatform::Unknown;
}

std::vector<StreamLink> parse_links_file(const std::filesystem::path& links_path) {
    std::vector<StreamLink> out;
    std::ifstream f(links_path);
    if (!f) return out;

    std::unordered_set<std::string> seen;
    std::string line;
    bool first_line = true;
    while (std::getline(f, line)) {
        if (first_line) {
            first_line = false;
            if (line.size() >= 3 &&
                static_cast<unsigned char>(line[0]) == 0xEF &&
                static_cast<unsigned char>(line[1]) == 0xBB &&
                static_cast<unsigned char>(line[2]) == 0xBF) {
                line.erase(0, 3);
            }
        }
        line = trim(std::move(line));
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;

        LinkPlatform plat = classify_stream_url(line);
        if (plat == LinkPlatform::Unknown) continue;

        std::string normalized = line;
        if (plat == LinkPlatform::Spotify) {
            std::string converted;
            if (parse_spotify_uri(line, &converted)) {
                normalized = std::move(converted);
            }
        }

        if (seen.insert(normalized).second) {
            out.push_back(StreamLink{std::move(normalized), plat});
        }
    }
    return out;
}

bool station_has_stream_links(const std::filesystem::path& station_dir) {
    std::error_code ec;
    auto links_path = station_dir / L"links.txt";
    if (!std::filesystem::is_regular_file(links_path, ec)) return false;
    return !parse_links_file(links_path).empty();
}

std::string resolve_quality_id(const std::string& format, int quality_kbps) {
    std::string f = to_lower_ascii(trim(format));
    if (f == "mp3_320" || f == "mp3_256" || f == "mp3_192" ||
        f == "aac_256" || f == "flac" || f == "original") {
        return f;
    }
    if (f == "m4a" || f == "aac") return "aac_256";
    if (f == "opus" || f == "ogg" || f == "wav") return "original";
    // Default / "mp3"
    if (quality_kbps > 0 && quality_kbps <= 192) return "mp3_192";
    if (quality_kbps > 0 && quality_kbps <= 256) return "mp3_256";
    return "mp3_320";
}

std::string sanitize_filename(const std::string& raw, size_t max_len) {
    std::string s;
    s.reserve(raw.size());
    bool prev_space = false;

    for (unsigned char c : raw) {
        if (c < 0x20 || c == 0x7F ||
            c == '<' || c == '>' || c == ':' || c == '"' ||
            c == '/' || c == '\\' || c == '|' || c == '?' || c == '*') {
            if (!s.empty() && s.back() != '_') {
                s.push_back('_');
            }
            prev_space = false;
        } else if (c == ' ') {
            if (!prev_space && !s.empty()) {
                s.push_back(' ');
                prev_space = true;
            }
        } else {
            s.push_back(static_cast<char>(c));
            prev_space = false;
        }
    }

    auto trim_edges = [](std::string& str) {
        while (!str.empty() && (str.front() == ' ' || str.front() == '.')) {
            str.erase(str.begin());
        }
        while (!str.empty() && (str.back() == ' ' || str.back() == '.')) {
            str.pop_back();
        }
    };
    trim_edges(s);

    if (max_len > 0 && s.size() > max_len) {
        size_t cut = max_len;
        // Never slice inside a UTF-8 continuation sequence (10xxxxxx)
        while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) {
            --cut;
        }
        s.resize(cut);
        trim_edges(s);
    }

    if (s.empty()) return "track";
    if (is_windows_reserved_name(s)) {
        s.insert(s.begin(), '_');
    }
    return s;
}

bool is_valid_session_id(const std::string& id) {
    if (id.size() < 8 || id.size() > 64) return false;
    for (unsigned char c : id) {
        if (!(std::isalnum(c) || c == '_' || c == '-')) return false;
    }
    return true;
}

std::string generate_session_id() {
    std::random_device rd;
    uint64_t r1 = (static_cast<uint64_t>(rd()) << 32) ^ static_cast<uint64_t>(rd());
    uint64_t r2 = static_cast<uint64_t>(
        std::chrono::high_resolution_clock::now().time_since_epoch().count());
    r1 ^= r2 * 0x9e3779b97f4a7c15ULL;
    char buf[32];
    std::snprintf(buf, sizeof(buf), "lr_%016llx", static_cast<unsigned long long>(r1));
    return std::string(buf);
}

// ---- SyncedTrackStore ----

void SyncedTrackStore::load(const std::filesystem::path& tsv_path) {
    tsv_path_ = tsv_path;
    entries_.clear();
    std::ifstream f(tsv_path);
    if (!f) return;

    std::string line;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        size_t tab = line.find('\t');
        if (tab == std::string::npos || tab == 0 || tab + 1 >= line.size()) continue;
        std::string key = line.substr(0, tab);
        std::string rel = line.substr(tab + 1);
        if (!key.empty() && !rel.empty()) {
            entries_[std::move(key)] = std::move(rel);
        }
    }
}

bool SyncedTrackStore::is_synced(const std::string& key, const std::filesystem::path& station_dir) const {
    auto it = entries_.find(key);
    if (it == entries_.end()) return false;
    std::filesystem::path full = station_dir / std::filesystem::path(utf8_to_wide(it->second));
    std::error_code ec;
    if (!std::filesystem::is_regular_file(full, ec)) return false;
    auto sz = std::filesystem::file_size(full, ec);
    return !ec && sz > 0;
}

bool SyncedTrackStore::record(const std::string& key, const std::filesystem::path& rel_path) {
    std::string clean_key = sanitize_tsv_field(key);
    std::string clean_rel = sanitize_tsv_field(wide_to_utf8(rel_path.generic_wstring()));
    if (clean_key.empty() || clean_rel.empty()) return false;
    entries_[clean_key] = clean_rel;
    return save_locked();
}

bool SyncedTrackStore::save_locked() const {
    if (tsv_path_.empty()) return false;
    std::error_code ec;
    if (!tsv_path_.parent_path().empty()) {
        std::filesystem::create_directories(tsv_path_.parent_path(), ec);
    }

    std::filesystem::path tmp_path = tsv_path_;
    tmp_path += L".tmp";

    {
        std::ofstream f(tmp_path, std::ios::binary | std::ios::trunc);
        if (!f) return false;
        std::vector<std::string> keys;
        keys.reserve(entries_.size());
        for (const auto& kv : entries_) keys.push_back(kv.first);
        std::sort(keys.begin(), keys.end());
        for (const auto& k : keys) {
            f << k << '\t' << entries_.at(k) << '\n';
        }
        if (!f) return false;
    }

    std::filesystem::rename(tmp_path, tsv_path_, ec);
    if (ec) {
        std::filesystem::remove(tsv_path_, ec);
        ec.clear();
        std::filesystem::rename(tmp_path, tsv_path_, ec);
        if (ec) {
            std::filesystem::remove(tmp_path, ec);
            return false;
        }
    }
    return true;
}

// ---- SabrinaSync ----

SabrinaSync::~SabrinaSync() {
    stop();
}

SyncWheelError format_sync_error_for_wheel(const std::string& raw_err,
                                           bool missing_ytdlp,
                                           bool download_failed) {
    if (missing_ytdlp) {
        return { "yt-dlp.exe missing", "Run Install-Local-Radio.cmd" };
    }
    std::string low = to_lower_ascii(raw_err);
    if (low.find("plex") != std::string::npos || low.find("token") != std::string::npos) {
        return { "Plex server unreachable", "Check plex_url & plex_token" };
    }
    if (low.find("backend") != std::string::npos || low.find("sabrina") != std::string::npos) {
        return { "Sabrina backend offline", "Start backend or set mode=auto" };
    }
    if (low.find("private") != std::string::npos ||
        low.find("http 404") != std::string::npos ||
        low.find("http 403") != std::string::npos ||
        low.find("http 401") != std::string::npos ||
        low.find("__next_data__") != std::string::npos ||
        low.find("missing entity") != std::string::npos ||
        low.find("tidalmediasessionmetadata") != std::string::npos ||
        low.find("no playable") != std::string::npos) {
        return { "Playlist private or invalid", "Make playlist Public & check links.txt" };
    }
    if (download_failed) {
        return { "Audio download failed", "Update yt-dlp & check local_radio.log" };
    }
    return { "Link sync failed", "Check links.txt & local_radio.log" };
}

void SabrinaSync::configure(const SyncConfig& cfg,
                            TrackReadyCallback on_track_ready,
                            SyncStatusCallback on_status) {
    std::lock_guard<std::mutex> lk(mu_);
    cfg_ = cfg;
    cfg_.mode = normalize_sync_mode(cfg_.mode);
    cfg_.backend_url = normalize_base_url(cfg_.backend_url);
    cfg_.ytdlp_path = trim(cfg_.ytdlp_path);
    cfg_.plex_url = normalize_base_url(cfg_.plex_url);
    cfg_.plex_token = trim(cfg_.plex_token);
    cfg_.batch_size = std::clamp(cfg_.batch_size > 0 ? cfg_.batch_size : 3, 1, 8);
    cfg_.poll_interval_ms = std::clamp(cfg_.poll_interval_ms > 0 ? cfg_.poll_interval_ms : 500, 10, 10000);
    cfg_.job_timeout_ms = std::clamp(cfg_.job_timeout_ms > 0 ? cfg_.job_timeout_ms : 180000, 5000, 600000);
    session_id_ = is_valid_session_id(cfg_.session_id) ? cfg_.session_id : generate_session_id();
    on_track_ready_ = std::move(on_track_ready);
    on_status_ = std::move(on_status);
    logged_missing_ytdlp_.store(false, std::memory_order_relaxed);
}

void SabrinaSync::set_stations(std::vector<SyncStation> stations) {
    std::lock_guard<std::mutex> lk(mu_);
    stations_ = std::move(stations);
}

std::string SabrinaSync::effective_session_id() const {
    std::lock_guard<std::mutex> lk(mu_);
    return session_id_;
}

bool SabrinaSync::any_station_has_links_locked() const {
    for (const auto& st : stations_) {
        if (station_has_stream_links(st.dir)) return true;
    }
    return false;
}

bool SabrinaSync::start() {
    std::thread old_worker;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!cfg_.enabled) return false;
        if (running_.load(std::memory_order_relaxed)) return true;
        if (!any_station_has_links_locked()) return false;
        old_worker = std::move(worker_);
    }
    if (old_worker.joinable()) old_worker.join();

    std::lock_guard<std::mutex> lk(mu_);
    if (!cfg_.enabled || running_.load(std::memory_order_relaxed)) return running_.load(std::memory_order_relaxed);
    if (session_id_.empty()) {
        session_id_ = is_valid_session_id(cfg_.session_id) ? cfg_.session_id : generate_session_id();
    }
    running_.store(true, std::memory_order_relaxed);
    ++sync_gen_;
    worker_ = std::thread([this]() { worker_loop(); });
    Logger::write("sabrina: background sync worker started (mode=%s, backend=%s, format=%s/%d, session=%s)",
                  cfg_.mode.c_str(), cfg_.backend_url.c_str(), cfg_.format.c_str(), cfg_.quality_kbps, session_id_.c_str());
    return true;
}

void SabrinaSync::request_resync() {
    bool should_start = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!cfg_.enabled) return;
        if (running_.load(std::memory_order_relaxed)) {
            ++sync_gen_;
            cv_.notify_all();
            return;
        }
        should_start = any_station_has_links_locked();
    }
    if (should_start) {
        start();
    }
}

void SabrinaSync::stop() {
    running_.store(false, std::memory_order_relaxed);
    std::thread t;
    {
        std::lock_guard<std::mutex> lk(mu_);
        cv_.notify_all();
        t = std::move(worker_);
    }
    if (t.joinable()) {
        t.join();
    }
}

void SabrinaSync::worker_loop() {
    // Run background streaming sync at lowest CPU priority so it never competes with GTA VI / runner threads
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_IDLE);

    uint64_t last_gen = 0;
    while (running_.load(std::memory_order_relaxed)) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            last_gen = sync_gen_;
        }

        sync_once(running_);

        std::unique_lock<std::mutex> lk(mu_);
        cv_.wait(lk, [&]() {
            return !running_.load(std::memory_order_relaxed) || sync_gen_ != last_gen;
        });
    }
}

bool SabrinaSync::check_backend_health(const std::string& base_url,
                                       const std::string& session_id,
                                       int timeout_ms,
                                       bool log_failure) const {
    std::string headers = "X-Chords-Session: " + session_id + "\r\n";
    auto resp = http::request("GET", base_url + "/api/health", {}, headers, timeout_ms);
    if (!resp.ok()) {
        if (log_failure) {
            Logger::write("sabrina: backend health check failed at %s (%s, HTTP %d) — offline cached tracks remain playable",
                          base_url.c_str(), resp.error.c_str(), resp.status_code);
        }
        return false;
    }
    json::Value v;
    if (json::parse(resp.body, v) && v.is_object()) {
        std::string status = v.get_str("status");
        if (!status.empty() && to_lower_ascii(status) != "ok") {
            if (log_failure) {
                Logger::write("sabrina: backend reported unhealthy status '%s'", status.c_str());
            }
            return false;
        }
    }
    return true;
}

void SabrinaSync::maybe_download_station_cover(const SyncStation& st,
                                               const std::string& cover_url,
                                               const std::atomic<bool>& running_flag,
                                               const std::string& extra_headers) const {
    if (cover_url.empty() || !running_flag.load(std::memory_order_relaxed)) return;
    if (station_has_icon_file(st.dir)) return;

    std::string lower = to_lower_ascii(cover_url);
    if (lower.rfind("http://", 0) != 0 && lower.rfind("https://", 0) != 0) return;

    auto dest = st.dir / L"icon.jpg";
    std::string err;
    if (http::download_to_file(cover_url, dest, extra_headers, running_flag, 15000, &err)) {
        Logger::write("sabrina[%s]: downloaded station artwork to icon.jpg", st.name.c_str());
    }
}

void SabrinaSync::maybe_download_track_cover(const std::filesystem::path& audio_path,
                                             const std::string& cover_url,
                                             const std::atomic<bool>& running_flag,
                                             const std::string& extra_headers) const {
    if (audio_path.empty() || cover_url.empty() || !running_flag.load(std::memory_order_relaxed)) return;
    if (track_sidecar_cover_exists(audio_path)) return;

    std::string lower = to_lower_ascii(cover_url);
    if (lower.rfind("http://", 0) != 0 && lower.rfind("https://", 0) != 0) return;

    auto dest = audio_path;
    dest.replace_extension(L".jpg");
    std::string err;
    http::download_to_file(cover_url, dest, extra_headers, running_flag, 10000, &err);
}

int SabrinaSync::sync_plex_link(const SyncStation& st,
                                const StreamLink& link,
                                const SyncConfig& cfg,
                                SyncedTrackStore& store,
                                std::unordered_set<std::string>& seen_keys,
                                const TrackReadyCallback& cb,
                                const std::atomic<bool>& running_flag,
                                bool* out_had_cached,
                                std::string* out_err) const {
    const int max_tracks_int = (cfg.max_tracks_per_link > 0) ? cfg.max_tracks_per_link : 10000;
    const size_t max_tracks = static_cast<size_t>(max_tracks_int);

    Logger::write("plex[%s]: resolving %s", st.name.c_str(), link.url.c_str());

    ResolvedResource res;
    std::string res_err;
    std::string effective_token;
    if (!resolve_plex_direct(link.url, cfg.plex_url, cfg.plex_token, max_tracks_int, res, &res_err, &effective_token) ||
        res.tracks.empty()) {
        if (out_err) *out_err = res_err.empty() ? "plex: no tracks found" : ("plex: " + res_err);
        Logger::write("plex[%s]: failed to resolve %s (%s)",
                      st.name.c_str(), link.url.c_str(),
                      res_err.empty() ? "no tracks found" : res_err.c_str());
        return 0;
    }

    std::string plex_headers;
    if (!effective_token.empty()) {
        plex_headers = "X-Plex-Token: " + effective_token + "\r\n";
    }

    std::string station_cover = res.cover_url;
    if (station_cover.empty() && !res.tracks[0].cover_url.empty()) {
        station_cover = res.tracks[0].cover_url;
    }
    if (!station_cover.empty()) {
        maybe_download_station_cover(st, station_cover, running_flag, plex_headers);
    }

    int downloaded = 0;
    size_t inspect_limit = std::min(res.tracks.size(), max_tracks);
    for (size_t i = 0; i < inspect_limit && running_flag.load(std::memory_order_relaxed); ++i) {
        const auto& tr = res.tracks[i];
        if (tr.direct_audio_url.empty()) continue;

        std::string tid = !tr.id.empty() ? tr.id : tr.direct_audio_url;
        std::string sync_key = sanitize_tsv_field("plex:" + tid);
        if (store.is_synced(sync_key, st.dir)) {
            if (out_had_cached) *out_had_cached = true;
            continue;
        }
        if (!seen_keys.insert(sync_key).second) continue;

        std::string title = tr.title.empty() ? tid : tr.title;
        std::string label = tr.artist.empty() ? title : (tr.artist + " - " + title);
        std::string stem = sanitize_filename(label, 120);
        std::string ext = sanitize_audio_ext(tr.direct_audio_ext, "mp3");

        std::filesystem::path cache_dir = st.dir / L"stream_cache";
        std::error_code ec;
        std::filesystem::create_directories(cache_dir, ec);

        std::filesystem::path dest_path = cache_dir / utf8_to_wide(stem + "." + ext);
        if (std::filesystem::exists(dest_path, ec)) {
            dest_path = cache_dir / utf8_to_wide(stem + "_" + hex8(joaat(sync_key)) + "." + ext);
        }

        std::string dl_err;
        if (!http::download_to_file(tr.direct_audio_url, dest_path, plex_headers, running_flag, 120000, &dl_err)) {
            Logger::write("plex[%s]: download failed for '%s': %s",
                          st.name.c_str(), label.c_str(), dl_err.c_str());
            continue;
        }

        const std::string& track_cover = !tr.cover_url.empty() ? tr.cover_url : res.cover_url;
        if (!track_cover.empty()) {
            maybe_download_track_cover(dest_path, track_cover, running_flag, plex_headers);
        }

        std::filesystem::path rel = std::filesystem::path(L"stream_cache") / dest_path.filename();
        store.record(sync_key, rel);
        ++downloaded;
        Logger::write("plex[%s]: ready '%s'",
                      st.name.c_str(), wide_to_utf8(dest_path.filename().wstring()).c_str());
        if (cb) {
            cb(st.station_idx, dest_path);
        }
    }
    return downloaded;
}

int SabrinaSync::sync_once(const std::atomic<bool>& running_flag) {
    SyncConfig cfg;
    std::string session_id;
    TrackReadyCallback cb;
    SyncStatusCallback status_cb;
    std::vector<SyncStation> stations;
    {
        std::lock_guard<std::mutex> lk(mu_);
        cfg = cfg_;
        session_id = session_id_.empty() ? generate_session_id() : session_id_;
        cb = on_track_ready_;
        status_cb = on_status_;
        stations = stations_;
    }

    if (!cfg.enabled || stations.empty() || !running_flag.load(std::memory_order_relaxed)) {
        return 0;
    }

    // Zero network overhead check: ensure at least one station has valid links before touching winhttp.dll or yt-dlp
    std::vector<SyncStation> active_stations;
    for (const auto& st : stations) {
        if (station_has_stream_links(st.dir)) {
            active_stations.push_back(st);
        }
    }
    if (active_stations.empty()) {
        return 0;
    }

    const std::string mode = normalize_sync_mode(cfg.mode);
    const std::string base_url = normalize_base_url(cfg.backend_url);
    bool use_direct = false;

    if (mode == "direct") {
        use_direct = true;
    } else if (mode == "sabrina") {
        if (base_url.empty()) {
            Logger::write("sabrina: mode=sabrina requires a non-empty backend_url");
            if (status_cb) {
                auto err = format_sync_error_for_wheel("sabrina backend offline", false, false);
                for (const auto& st : active_stations) status_cb(st.station_idx, err.title, err.subtitle);
            }
            return 0;
        }
        if (!check_backend_health(base_url, session_id, 5000, true)) {
            if (status_cb) {
                auto err = format_sync_error_for_wheel("sabrina backend offline", false, false);
                for (const auto& st : active_stations) status_cb(st.station_idx, err.title, err.subtitle);
            }
            return 0;
        }
        use_direct = false;
    } else {
        // "auto": use Sabrina Listens backend if reachable quickly (~1.5s), else fall back to Direct Zero-Server mode
        if (!base_url.empty() && check_backend_health(base_url, session_id, 1500, false)) {
            use_direct = false;
        } else {
            use_direct = true;
            Logger::write("stream: using Direct Zero-Server mode (Sabrina backend not active at %s)",
                          base_url.empty() ? "<none>" : base_url.c_str());
        }
    }

    int total_downloaded = 0;
    if (use_direct) {
        auto ytdlp_exe = find_ytdlp_executable(cfg.ytdlp_path, cfg.mod_dir);
        if (!ytdlp_exe.empty()) {
            logged_missing_ytdlp_.store(false, std::memory_order_relaxed);
        }
        for (const auto& st : active_stations) {
            if (!running_flag.load(std::memory_order_relaxed)) break;
            total_downloaded += sync_station_direct(st, cfg, ytdlp_exe, cb, status_cb, running_flag);
        }
        return total_downloaded;
    }

    for (const auto& st : active_stations) {
        if (!running_flag.load(std::memory_order_relaxed)) break;
        total_downloaded += sync_station(st, cfg, base_url, session_id, cb, status_cb, running_flag);
    }
    return total_downloaded;
}

int SabrinaSync::sync_station_direct(const SyncStation& st,
                                     const SyncConfig& cfg,
                                     const std::filesystem::path& ytdlp_exe,
                                     const TrackReadyCallback& cb,
                                     const SyncStatusCallback& status_cb,
                                     const std::atomic<bool>& running_flag) const {
    auto links = parse_links_file(st.dir / L"links.txt");
    if (links.empty()) return 0;

    SyncedTrackStore store;
    store.load(st.dir / L".sabrina_synced.tsv");

    const int max_tracks_int = (cfg.max_tracks_per_link > 0) ? cfg.max_tracks_per_link : 10000;
    const size_t max_tracks = static_cast<size_t>(max_tracks_int);

    std::unordered_set<std::string> seen_keys;
    int downloaded = 0;
    bool any_missing_ytdlp = false;
    bool any_download_failed = false;
    bool any_already_cached = false;
    std::string last_err;

    for (const auto& link : links) {
        if (!running_flag.load(std::memory_order_relaxed)) break;

        if (link.platform == LinkPlatform::Plex) {
            std::string plex_err;
            downloaded += sync_plex_link(st, link, cfg, store, seen_keys, cb, running_flag,
                                         &any_already_cached, &plex_err);
            if (!plex_err.empty()) last_err = std::move(plex_err);
            continue;
        }

        if (ytdlp_exe.empty()) {
            any_missing_ytdlp = true;
            if (!logged_missing_ytdlp_.exchange(true, std::memory_order_relaxed)) {
                Logger::write("stream: Direct Mode requires yt-dlp.exe for %s links (not found in tools\\yt-dlp.exe, mod folder, or PATH) — run Install-Local-Radio.cmd to install it automatically; Plex and offline cached tracks remain playable",
                              platform_name(link.platform));
            }
            continue;
        }

        Logger::write("direct[%s]: resolving %s link %s",
                      st.name.c_str(), platform_name(link.platform), link.url.c_str());

        ResolvedResource res;
        std::string res_err;
        bool resolved = false;

        if ((link.platform == LinkPlatform::YouTube || link.platform == LinkPlatform::YouTubeMusic) &&
            is_youtube_playlist_url(link.url)) {
            resolved = resolve_yt_playlist_ytdlp(ytdlp_exe, link.url, max_tracks_int, running_flag, res, &res_err);
            if (!resolved && !extract_youtube_video_id(link.url).empty()) {
                res = ResolvedResource{};
                res_err.clear();
                resolved = resolve_link_direct(link.url, max_tracks_int, res, &res_err, cfg.direct_endpoints);
            }
        } else {
            resolved = resolve_link_direct(link.url, max_tracks_int, res, &res_err, cfg.direct_endpoints);
        }

        if (!resolved || res.tracks.empty()) {
            last_err = res_err.empty() ? "no tracks found" : res_err;
            Logger::write("direct[%s]: failed to resolve %s (%s)",
                          st.name.c_str(), link.url.c_str(),
                          last_err.c_str());
            continue;
        }

        std::string station_cover = res.cover_url;
        if (station_cover.empty() && !res.tracks[0].cover_url.empty()) {
            station_cover = res.tracks[0].cover_url;
        }
        if (!station_cover.empty()) {
            maybe_download_station_cover(st, station_cover, running_flag);
        }

        size_t inspect_limit = std::min(res.tracks.size(), max_tracks);
        struct DirectCandidate {
            const ResolvedTrack* tr = nullptr;
            std::string sync_key;
        };
        std::vector<DirectCandidate> pending_tracks;
        pending_tracks.reserve(inspect_limit);

        for (size_t i = 0; i < inspect_limit; ++i) {
            const auto& tr = res.tracks[i];
            std::string prov = !tr.provider.empty() ? tr.provider : platform_name(link.platform);
            std::string tid = !tr.id.empty() ? tr.id
                            : (!tr.youtube_video_id.empty() ? tr.youtube_video_id
                            : (!tr.source_url.empty() ? tr.source_url
                            : (tr.artist + " - " + tr.title)));
            if (tid.empty()) continue;

            std::string sync_key = sanitize_tsv_field(to_lower_ascii(prov) + ":" + tid);
            if (store.is_synced(sync_key, st.dir)) {
                any_already_cached = true;
                continue;
            }
            if (!seen_keys.insert(sync_key).second) continue;
            pending_tracks.push_back(DirectCandidate{&tr, std::move(sync_key)});
        }

        // Stream-first + Batched WinHTTP downloads:
        // First 2 tracks resolve & download immediately so music starts playing within seconds;
        // remaining tracks resolve in batches of 10 with ONE yt-dlp call per batch, then download
        // natively in C++ via WinHTTP (<0.2% CPU, zero per-track spawns or Defender storms).
        size_t cursor = 0;
        while (cursor < pending_tracks.size() && running_flag.load(std::memory_order_relaxed)) {
            const size_t chunk_sz = (cursor == 0) ? 2u : 10u;
            const size_t chunk_end = std::min(cursor + chunk_sz, pending_tracks.size());

            struct MatchedItem {
                const ResolvedTrack* tr = nullptr;
                std::string sync_key;
                std::string video_id;
                double match_score = 0.0;
            };
            std::vector<MatchedItem> matched;
            std::vector<std::string> batch_ids;
            matched.reserve(chunk_end - cursor);
            batch_ids.reserve(chunk_end - cursor);

            for (size_t i = cursor; i < chunk_end && running_flag.load(std::memory_order_relaxed); ++i) {
                const auto& cand = pending_tracks[i];
                const auto& tr = *cand.tr;
                double match_score = 0.0;
                std::string match_err;
                std::string video_id = match_youtube_video_id(tr, cfg.direct_endpoints, &match_score, &match_err);
                if (!running_flag.load(std::memory_order_relaxed)) break;
                if (video_id.empty()) {
                    Logger::write("direct[%s]: skipping '%s - %s' (no confident match: %s)",
                                  st.name.c_str(), tr.artist.c_str(), tr.title.c_str(),
                                  match_err.empty() ? "below threshold" : match_err.c_str());
                    continue;
                }
                batch_ids.push_back(video_id);
                matched.push_back(MatchedItem{cand.tr, cand.sync_key, std::move(video_id), match_score});
            }
            cursor = chunk_end;
            if (matched.empty() || !running_flag.load(std::memory_order_relaxed)) continue;

            std::string batch_err;
            auto stream_map = resolve_youtube_audio_urls_batch(ytdlp_exe, batch_ids, running_flag, &batch_err);
            if (!running_flag.load(std::memory_order_relaxed)) break;

            for (size_t m = 0; m < matched.size() && running_flag.load(std::memory_order_relaxed); ++m) {
                const auto& item = matched[m];
                const auto& tr = *item.tr;
                std::string title = tr.title.empty() ? item.video_id : tr.title;
                std::string label = tr.artist.empty() ? title : (tr.artist + " - " + title);
                std::string stem = sanitize_filename(label, 120);

                std::filesystem::path cache_dir = st.dir / L"stream_cache";
                std::error_code ec;
                std::filesystem::create_directories(cache_dir, ec);

                std::filesystem::path stem_path = cache_dir / utf8_to_wide(stem);
                if (cached_audio_stem_exists(stem_path)) {
                    stem_path = cache_dir / utf8_to_wide(stem + "_" + hex8(joaat(item.sync_key)));
                }

                std::filesystem::path downloaded_path;
                std::string dl_err;
                bool via_winhttp = false;

                auto sit = stream_map.find(item.video_id);
                if (sit != stream_map.end() && !sit->second.url.empty()) {
                    std::string ext = sanitize_audio_ext(sit->second.ext, "m4a");
                    std::filesystem::path dest_path = stem_path;
                    dest_path += utf8_to_wide("." + ext);
                    std::string ua = sit->second.user_agent.empty()
                        ? "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/124.0.0.0 Safari/537.36"
                        : sit->second.user_agent;
                    std::string dl_headers = "User-Agent: " + ua + "\r\n";
                    // YouTube throttles whole-file GETs to ~32 KB/s; an open byte range gets full speed.
                    dl_headers += "Range: bytes=0-\r\n";

                    if (http::download_to_file(sit->second.url, dest_path, dl_headers, running_flag, 120000, &dl_err)) {
                        // Losslessly defragment DASH fMP4 (ftypdash) so Windows Media Foundation
                        // can decode & seek it natively without re-spawning yt-dlp.
                        defragment_mp4_if_needed(dest_path);
                        downloaded_path = std::move(dest_path);
                        via_winhttp = true;
                    } else {
                        std::filesystem::remove(dest_path, ec);
                    }
                }

                // Automatic fallback to direct yt-dlp download if batch URL was unavailable/expired
                if (downloaded_path.empty() && running_flag.load(std::memory_order_relaxed)) {
                    dl_err.clear();
                    if (!download_youtube_audio_ytdlp(ytdlp_exe, item.video_id, stem_path, running_flag, downloaded_path, &dl_err)) {
                        any_download_failed = true;
                        last_err = dl_err;
                        Logger::write("direct[%s]: download failed for '%s' (%s): %s",
                                      st.name.c_str(), label.c_str(), item.video_id.c_str(), dl_err.c_str());
                        continue;
                    }
                }
                if (downloaded_path.empty()) continue;

                // Best-effort per-track album art sidecar (<stem>.jpg) before firing on_track_ready
                const std::string& track_cover = !tr.cover_url.empty() ? tr.cover_url : res.cover_url;
                if (!track_cover.empty()) {
                    maybe_download_track_cover(downloaded_path, track_cover, running_flag);
                }

                std::filesystem::path rel = std::filesystem::path(L"stream_cache") / downloaded_path.filename();
                store.record(item.sync_key, rel);
                ++downloaded;
                Logger::write("direct[%s]: ready '%s' (yt=%s, score=%.0f, %s)",
                              st.name.c_str(),
                              wide_to_utf8(downloaded_path.filename().wstring()).c_str(),
                              item.video_id.c_str(),
                              item.match_score,
                              via_winhttp ? "winhttp" : "yt-dlp");
                if (cb) {
                    cb(st.station_idx, downloaded_path);
                }

                // Pure WinHTTP downloads don't spawn child processes; only pace fallback yt-dlp spawns
                if (!via_winhttp && downloaded >= 2 && cfg.direct_pace_ms > 0 &&
                    running_flag.load(std::memory_order_relaxed)) {
                    interruptible_sleep_ms(cfg.direct_pace_ms, running_flag);
                }
            }
        }
    }

    if (running_flag.load(std::memory_order_relaxed) && downloaded == 0 && !any_already_cached && status_cb) {
        auto err = format_sync_error_for_wheel(last_err, any_missing_ytdlp, any_download_failed);
        status_cb(st.station_idx, err.title, err.subtitle);
    }

    return downloaded;
}

int SabrinaSync::sync_station(const SyncStation& st,
                              const SyncConfig& cfg,
                              const std::string& base_url,
                              const std::string& session_id,
                              const TrackReadyCallback& cb,
                              const SyncStatusCallback& status_cb,
                              const std::atomic<bool>& running_flag) const {
    auto links = parse_links_file(st.dir / L"links.txt");
    if (links.empty()) return 0;

    SyncedTrackStore store;
    store.load(st.dir / L".sabrina_synced.tsv");

    const std::string quality_id = resolve_quality_id(cfg.format, cfg.quality_kbps);
    const std::string session_headers = "X-Chords-Session: " + session_id + "\r\n";
    const std::string json_headers = "Content-Type: application/json\r\n" + session_headers;
    const size_t max_tracks = (cfg.max_tracks_per_link > 0)
        ? static_cast<size_t>(cfg.max_tracks_per_link)
        : 10000u;
    const size_t batch_size = static_cast<size_t>(std::clamp(cfg.batch_size, 1, 8));

    std::unordered_set<std::string> seen_keys;
    int downloaded = 0;
    bool any_already_cached = false;
    bool any_download_failed = false;
    std::string last_err;

    struct PendingTrack {
        std::string track_id;
        std::string title;
        std::string artist;
        std::string sync_key;
    };

    for (const auto& link : links) {
        if (!running_flag.load(std::memory_order_relaxed)) break;

        if (link.platform == LinkPlatform::Plex) {
            std::string plex_err;
            downloaded += sync_plex_link(st, link, cfg, store, seen_keys, cb, running_flag,
                                         &any_already_cached, &plex_err);
            if (!plex_err.empty()) last_err = std::move(plex_err);
            continue;
        }

        Logger::write("sabrina[%s]: resolving %s link %s",
                      st.name.c_str(), platform_name(link.platform), link.url.c_str());

        std::string resolve_body = "{\"url\":" + json::escape_string(link.url) + "}";
        auto resolve_resp = http::request("POST", base_url + "/api/resolve", resolve_body, json_headers, 30000);
        if (!resolve_resp.ok()) {
            last_err = resolve_resp.error.empty()
                ? ("HTTP " + std::to_string(resolve_resp.status_code))
                : resolve_resp.error;
            Logger::write("sabrina[%s]: /api/resolve failed for %s (HTTP %d, %s)",
                          st.name.c_str(), link.url.c_str(), resolve_resp.status_code, resolve_resp.error.c_str());
            continue;
        }

        json::Value res_json;
        if (!json::parse(resolve_resp.body, res_json) || !res_json.is_object()) {
            Logger::write("sabrina[%s]: invalid JSON from /api/resolve for %s",
                          st.name.c_str(), link.url.c_str());
            continue;
        }

        std::string resource_id = res_json.get_str("resource_id");
        std::string res_provider = res_json.get_str("provider");
        std::string cover_url = res_json.get_str("cover_url");

        if (!cover_url.empty()) {
            maybe_download_station_cover(st, cover_url, running_flag);
        }

        const json::Value* tracks_val = res_json.get("tracks");
        if (resource_id.empty() || !tracks_val || !tracks_val->is_array()) {
            Logger::write("sabrina[%s]: /api/resolve returned no tracks for %s",
                          st.name.c_str(), link.url.c_str());
            continue;
        }

        std::vector<PendingTrack> pending;
        size_t inspect_limit = std::min(tracks_val->arr.size(), max_tracks);
        for (size_t i = 0; i < inspect_limit; ++i) {
            const auto& tv = tracks_val->arr[i];
            if (!tv.is_object()) continue;
            if (!tv.get_bool("is_available", true)) continue;

            std::string tid = tv.get_str("id");
            if (tid.empty()) continue;

            std::string title = tv.get_str("title", tid);
            std::string artist = tv.get_str("artist");
            std::string prov = tv.get_str("provider", res_provider);
            if (prov.empty()) prov = platform_name(link.platform);

            std::string sync_key = sanitize_tsv_field(to_lower_ascii(prov) + ":" + tid);
            if (store.is_synced(sync_key, st.dir)) {
                any_already_cached = true;
                continue;
            }
            if (!seen_keys.insert(sync_key).second) {
                continue;
            }
            pending.push_back(PendingTrack{std::move(tid), std::move(title), std::move(artist), std::move(sync_key)});
        }

        if (pending.empty()) {
            Logger::write("sabrina[%s]: all tracks already cached for %s", st.name.c_str(), link.url.c_str());
            continue;
        }

        Logger::write("sabrina[%s]: syncing %zu new track(s) in batches of %zu (quality=%s)",
                      st.name.c_str(), pending.size(), batch_size, quality_id.c_str());

        // Stream-first batching: enqueue small batches so the first track finishes and starts playing within seconds
        for (size_t offset = 0; offset < pending.size() && running_flag.load(std::memory_order_relaxed); offset += batch_size) {
            size_t count = std::min(batch_size, pending.size() - offset);

            std::unordered_map<std::string, const PendingTrack*> by_tid;
            std::string dl_body = "{\"resource_id\":" + json::escape_string(resource_id) + ",\"track_ids\":[";
            for (size_t j = 0; j < count; ++j) {
                if (j > 0) dl_body.push_back(',');
                dl_body += json::escape_string(pending[offset + j].track_id);
                by_tid[pending[offset + j].track_id] = &pending[offset + j];
            }
            dl_body += "],\"quality_id\":" + json::escape_string(quality_id) + "}";

            auto enqueue_resp = http::request("POST", base_url + "/api/downloads", dl_body, json_headers, 30000);
            if (!enqueue_resp.ok()) {
                Logger::write("sabrina[%s]: POST /api/downloads failed (HTTP %d, %s)",
                              st.name.c_str(), enqueue_resp.status_code, enqueue_resp.error.c_str());
                continue;
            }

            json::Value jobs_json;
            if (!json::parse(enqueue_resp.body, jobs_json) || !jobs_json.is_array()) {
                Logger::write("sabrina[%s]: invalid JSON array from POST /api/downloads", st.name.c_str());
                continue;
            }

            struct ActiveJob {
                std::string job_id;
                std::string track_id;
                std::string sync_key;
                std::string title;
                std::string artist;
                std::string status;
                std::string format;
                std::string error_msg;
                bool done = false;
            };

            std::vector<ActiveJob> active;
            active.reserve(jobs_json.arr.size());
            for (const auto& jv : jobs_json.arr) {
                if (!jv.is_object()) continue;
                ActiveJob aj;
                aj.job_id = jv.get_str("job_id");
                aj.track_id = jv.get_str("track_id");
                if (!is_safe_path_segment(aj.job_id)) continue;

                auto it = by_tid.find(aj.track_id);
                if (it != by_tid.end()) {
                    aj.sync_key = it->second->sync_key;
                    aj.title = jv.get_str("title", it->second->title);
                    aj.artist = jv.get_str("artist", it->second->artist);
                } else {
                    aj.sync_key = sanitize_tsv_field(to_lower_ascii(res_provider.empty() ? platform_name(link.platform) : res_provider) + ":" + aj.track_id);
                    aj.title = jv.get_str("title", aj.track_id);
                    aj.artist = jv.get_str("artist");
                }
                aj.status = to_lower_ascii(jv.get_str("status", "pending"));
                aj.format = jv.get_str("format");
                aj.error_msg = jv.get_str("error_message");
                active.push_back(std::move(aj));
            }

            if (active.empty()) continue;

            auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(cfg.job_timeout_ms);
            bool first_iteration = true;

            while (running_flag.load(std::memory_order_relaxed)) {
                size_t remaining = 0;

                for (auto& aj : active) {
                    if (aj.done) continue;
                    if (!running_flag.load(std::memory_order_relaxed)) break;

                    // On first iteration, if POST /api/downloads already returned completed/failed, handle immediately;
                    // otherwise poll GET /api/downloads/{job_id}.
                    if (!(first_iteration && (aj.status == "completed" || aj.status == "failed" || aj.status == "cancelled"))) {
                        auto poll_resp = http::request(
                            "GET", base_url + "/api/downloads/" + aj.job_id, {}, session_headers, 15000);
                        if (poll_resp.ok()) {
                            json::Value pv;
                            if (json::parse(poll_resp.body, pv) && pv.is_object()) {
                                aj.status = to_lower_ascii(pv.get_str("status", aj.status));
                                std::string fmt = pv.get_str("format");
                                if (!fmt.empty()) aj.format = std::move(fmt);
                                std::string err = pv.get_str("error_message");
                                if (!err.empty()) aj.error_msg = std::move(err);
                                if (aj.title.empty()) aj.title = pv.get_str("title");
                                if (aj.artist.empty()) aj.artist = pv.get_str("artist");
                            }
                        } else if (poll_resp.status_code == 404 || poll_resp.status_code == 403) {
                            Logger::write("sabrina[%s]: job %s rejected (HTTP %d)",
                                          st.name.c_str(), aj.job_id.c_str(), poll_resp.status_code);
                            aj.done = true;
                            continue;
                        }
                    }

                    if (aj.status == "completed") {
                        std::string ext = sanitize_audio_ext(aj.format, cfg.format);
                        std::string label = aj.artist.empty() ? aj.title : (aj.artist + " - " + aj.title);
                        std::string stem = sanitize_filename(label, 120);

                        std::filesystem::path cache_dir = st.dir / L"stream_cache";
                        std::filesystem::path dest_path = cache_dir / utf8_to_wide(stem + "." + ext);
                        std::error_code ec;
                        if (std::filesystem::exists(dest_path, ec)) {
                            dest_path = cache_dir / utf8_to_wide(stem + "_" + hex8(joaat(aj.sync_key)) + "." + ext);
                        }

                        std::string dl_err;
                        if (http::download_to_file(base_url + "/api/stream/" + aj.job_id,
                                                   dest_path, session_headers, running_flag, 60000, &dl_err)) {
                            std::filesystem::path rel = std::filesystem::path(L"stream_cache") / dest_path.filename();
                            store.record(aj.sync_key, rel);
                            ++downloaded;
                            Logger::write("sabrina[%s]: ready '%s'",
                                          st.name.c_str(), wide_to_utf8(dest_path.filename().wstring()).c_str());
                            if (cb) {
                                cb(st.station_idx, dest_path);
                            }
                        } else {
                            any_download_failed = true;
                            last_err = dl_err;
                            Logger::write("sabrina[%s]: stream download failed for job %s (%s)",
                                          st.name.c_str(), aj.job_id.c_str(), dl_err.c_str());
                        }
                        aj.done = true;
                    } else if (aj.status == "failed" || aj.status == "cancelled") {
                        any_download_failed = true;
                        last_err = aj.error_msg;
                        Logger::write("sabrina[%s]: job %s %s (%s)",
                                      st.name.c_str(), aj.job_id.c_str(), aj.status.c_str(), aj.error_msg.c_str());
                        aj.done = true;
                    } else {
                        ++remaining;
                    }
                }

                first_iteration = false;
                if (remaining == 0) break;
                if (std::chrono::steady_clock::now() >= deadline) {
                    any_download_failed = true;
                    Logger::write("sabrina[%s]: batch timed out with %zu unfinished job(s)",
                                  st.name.c_str(), remaining);
                    break;
                }
                interruptible_sleep_ms(cfg.poll_interval_ms, running_flag);
            }
        }
    }

    if (running_flag.load(std::memory_order_relaxed) && downloaded == 0 && !any_already_cached && status_cb) {
        auto err = format_sync_error_for_wheel(last_err, false, any_download_failed);
        status_cb(st.station_idx, err.title, err.subtitle);
    }

    return downloaded;
}

} // namespace lr
