#include "station_manager.hpp"
#include "icon_loader.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cwctype>
#include <fstream>
#include <random>

namespace lr {
namespace {

bool parse_bool(const IniMap& ini, const std::string& key, bool def) {
    auto it = ini.find(key);
    if (it == ini.end()) return def;
    std::string v = to_lower_ascii(it->second);
    if (v == "1" || v == "true" || v == "yes" || v == "on") return true;
    if (v == "0" || v == "false" || v == "no" || v == "off") return false;
    return def;
}

int parse_int(const IniMap& ini, const std::string& key, int def, int lo, int hi) {
    auto it = ini.find(key);
    if (it == ini.end()) return def;
    char* end = nullptr;
    long v = std::strtol(it->second.c_str(), &end, 10);
    if (end == it->second.c_str()) return def;
    return std::clamp(static_cast<int>(v), lo, hi);
}

float parse_float(const IniMap& ini, const std::string& key, float def, float lo, float hi) {
    auto it = ini.find(key);
    if (it == ini.end()) return def;
    char* end = nullptr;
    float v = std::strtof(it->second.c_str(), &end);
    if (end == it->second.c_str() || !std::isfinite(v)) return def;
    return std::clamp(v, lo, hi);
}

std::string parse_str(const IniMap& ini, const std::string& key, const std::string& def) {
    auto it = ini.find(key);
    return (it != ini.end() && !it->second.empty()) ? it->second : def;
}

bool paths_equal_ci(const std::filesystem::path& a, const std::filesystem::path& b) {
    std::wstring wa = a.lexically_normal().wstring();
    std::wstring wb = b.lexically_normal().wstring();
    if (wa.size() != wb.size()) return false;
    for (size_t i = 0; i < wa.size(); ++i) {
        if (std::towlower(wa[i]) != std::towlower(wb[i])) return false;
    }
    return true;
}

void persist_session_id(const std::filesystem::path& ini_path,
                        const std::string& session_id,
                        bool create_section_if_missing) {
    std::ifstream in(ini_path);
    if (!in) return;

    std::vector<std::string> lines;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(std::move(line));
    }
    in.close();

    bool in_streaming = false;
    bool found_streaming = false;
    bool replaced = false;
    size_t streaming_end_idx = lines.size();

    for (size_t i = 0; i < lines.size(); ++i) {
        std::string view = lines[i];
        if (i == 0 && view.size() >= 3 &&
            static_cast<unsigned char>(view[0]) == 0xEF &&
            static_cast<unsigned char>(view[1]) == 0xBB &&
            static_cast<unsigned char>(view[2]) == 0xBF) {
            view.erase(0, 3);
        }
        std::string t = trim(view);
        if (t.empty() || t[0] == '#' || t[0] == ';') continue;
        if (t.front() == '[' && t.back() == ']') {
            if (in_streaming) {
                streaming_end_idx = i;
                in_streaming = false;
            }
            std::string sec = to_lower_ascii(trim(t.substr(1, t.size() - 2)));
            if (sec == "streaming") {
                in_streaming = true;
                found_streaming = true;
            }
            continue;
        }
        if (in_streaming) {
            size_t eq = t.find('=');
            if (eq != std::string::npos) {
                std::string k = to_lower_ascii(trim(t.substr(0, eq)));
                if (k == "session_id") {
                    lines[i] = "session_id = " + session_id;
                    replaced = true;
                    break;
                }
            }
        }
    }

    if (!replaced) {
        if (found_streaming) {
            while (streaming_end_idx > 0 && trim(lines[streaming_end_idx - 1]).empty()) {
                --streaming_end_idx;
            }
            lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(streaming_end_idx),
                         "session_id = " + session_id);
        } else if (create_section_if_missing) {
            if (!lines.empty() && !trim(lines.back()).empty()) lines.emplace_back();
            lines.emplace_back("[streaming]");
            lines.emplace_back("session_id = " + session_id);
        } else {
            return;
        }
    }

    auto tmp_path = ini_path;
    tmp_path += L".tmp";
    {
        std::ofstream out(tmp_path, std::ios::trunc);
        if (!out) return;
        for (const auto& l : lines) {
            out << l << "\n";
        }
        if (!out.good()) {
            out.close();
            std::error_code ec;
            std::filesystem::remove(tmp_path, ec);
            return;
        }
    }

    if (!MoveFileExW(tmp_path.c_str(), ini_path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        std::error_code ec;
        std::filesystem::remove(tmp_path, ec);
    }
}

} // namespace

StationManager::StationManager(const std::filesystem::path& base_dir) : base_dir_(base_dir) {}

StationManager::~StationManager() {
    stop();
}

void StationManager::ensure_default_files() {
    auto ini_path = base_dir_ / "local_radio.ini";
    std::error_code ec;
    if (!std::filesystem::exists(ini_path, ec)) {
        std::ofstream f(ini_path);
        if (f) {
            f << "# GTA VI Local Multi-Station Radio Configuration\n"
              << "# Each subfolder inside 'stations' becomes its own radio station on the wheel.\n"
              << "# Optional per-station files inside each subfolder:\n"
              << "#   icon.png (or logo.png) -> custom 256x256 wheel icon\n"
              << "#   station.ini            -> override name=, shuffle=, volume=, radio_clock=, pause_with_radio=, order=\n"
              << "#   links.txt              -> optional Spotify/Apple/YouTube/Deezer/Tidal/Qobuz/Plex URLs\n\n"
              << "[general]\n"
              << "stations_dir = stations\n"
              << "shuffle = true\n"
              << "radio_clock = true\n"
              << "remember_position = true\n"
              << "album_art = true\n"
              << "show_hud = true\n"
              << "hud_x = 0.50\n"
              << "hud_y = 0.285\n"
              << "# Radio wheel placement for custom stations: alphabetical, first, last, or default\n"
              << "wheel_order = alphabetical\n\n"
              << "[audio]\n"
              << "volume = 1.0\n"
              << "normalize_lufs = true\n"
              << "target_lufs = -14.0\n\n"
              << "[controls]\n"
              << "next_key = End\n"
              << "prev_key = Home\n"
              << "pause_key = Pause\n"
              << "vol_up_key = =\n"
              << "vol_down_key = -\n"
              << "rescan_key = F9\n"
              << "controller_wheel_skip = true\n\n"
              << "[streaming]\n"
              << "# Sync Spotify, Apple Music, YouTube Music, YouTube, Deezer, Tidal, Qobuz, and Plex links\n"
              << "# Put one track, album, or playlist URL per line in stations\\<StationName>\\links.txt\n"
              << "enabled = true\n"
              << "# Sync mode:\n"
              << "#   auto    = use Sabrina Listens backend if running, else built-in Direct Zero-Server mode (default)\n"
              << "#   direct  = always use built-in Direct Zero-Server mode (uses tools\\yt-dlp.exe, no server needed)\n"
              << "#   sabrina = only use Sabrina Listens backend at backend_url\n"
              << "mode = auto\n"
              << "# Optional path to yt-dlp.exe (leave blank to auto-detect tools\\yt-dlp.exe, yt-dlp.exe, or PATH)\n"
              << "ytdlp_path = \n"
              << "# Optional Plex Media Server URL & token (for plex:// or app.plex.tv links; pulls original files directly)\n"
              << "plex_url = \n"
              << "plex_token = \n"
              << "backend_url = http://127.0.0.1:8000\n"
              << "# Supported formats (Sabrina backend): mp3, flac, m4a, aac, original\n"
              << "format = mp3\n"
              << "# Bitrate for mp3 (Sabrina backend): 320, 256, or 192\n"
              << "quality = 320\n"
              << "max_tracks_per_link = 50\n"
              << "# Optional X-Chords-Session (8-64 chars of A-Za-z0-9_-); auto-generated if empty\n"
              << "session_id = \n";
        }
    }

    auto default_stations = base_dir_ / "stations";
    if (!std::filesystem::exists(default_stations, ec)) {
        auto sample = default_stations / "My Radio";
        std::filesystem::create_directories(sample, ec);
        std::ofstream readme(sample / "PUT_MUSIC_HERE.txt");
        if (readme) {
            readme << "Drop your local audio files (.mp3, .flac, .wav, .ogg, .m4a, .aac, .opus, .wma) here.\n"
                   << "Or create a 'links.txt' with Spotify / Apple Music / YouTube / Deezer / Tidal / Qobuz / Plex URLs (one per line).\n"
                   << "Create additional subfolders under 'stations\\' for more stations on the radio wheel!\n"
                   << "Optional: place a square 'icon.png' and/or 'station.ini' in each station folder.\n";
        }
    }
}

void StationManager::load_config() {
    auto ini = parse_ini(base_dir_ / "local_radio.ini");
    std::string dir_str = parse_str(ini, "general.stations_dir", "stations");
    std::filesystem::path p = std::filesystem::path(utf8_to_wide(dir_str));
    cfg_.stations_dir = p.is_absolute() ? p : (base_dir_ / p);
    cfg_.shuffle = parse_bool(ini, "general.shuffle", true);
    cfg_.radio_clock = parse_bool(ini, "general.radio_clock", true);
    if (ini.find("general.pause_with_radio") != ini.end()) {
        cfg_.radio_clock = !parse_bool(ini, "general.pause_with_radio", !cfg_.radio_clock);
    }
    cfg_.remember_position = parse_bool(ini, "general.remember_position", true);
    cfg_.album_art = parse_bool(ini, "general.album_art", true);
    cfg_.show_hud = parse_bool(ini, "general.show_hud", true);
    cfg_.hud_x = parse_float(ini, "general.hud_x", 0.50f, 0.10f, 0.90f);
    cfg_.hud_y = parse_float(ini, "general.hud_y", 0.285f, 0.05f, 0.90f);
    {
        std::string wo = to_lower_ascii(parse_str(ini, "general.wheel_order", "alphabetical"));
        if (wo == "first" || wo == "start" || wo == "front") {
            cfg_.wheel_order = engine::WheelOrder::First;
        } else if (wo == "last" || wo == "end") {
            cfg_.wheel_order = engine::WheelOrder::Last;
        } else if (wo == "default" || wo == "legacy" || wo == "vcrr") {
            cfg_.wheel_order = engine::WheelOrder::Default;
        } else {
            cfg_.wheel_order = engine::WheelOrder::Alphabetical;
        }
    }
    cfg_.master_volume = parse_float(ini, "audio.volume", 1.0f, 0.0f, 3.0f);
    cfg_.normalize_lufs = parse_bool(ini, "audio.normalize_lufs", true);
    cfg_.target_lufs = parse_float(ini, "audio.target_lufs", -14.0f, -24.0f, -8.0f);

    cfg_.keys.next_vk = parse_vk_name(parse_str(ini, "controls.next_key", "End"), VK_END);
    cfg_.keys.prev_vk = parse_vk_name(parse_str(ini, "controls.prev_key", "Home"), VK_HOME);
    cfg_.keys.pause_vk = parse_vk_name(parse_str(ini, "controls.pause_key", "Pause"), VK_PAUSE);
    cfg_.keys.vol_up_vk = parse_vk_name(parse_str(ini, "controls.vol_up_key", "="), VK_OEM_PLUS);
    cfg_.keys.vol_down_vk = parse_vk_name(parse_str(ini, "controls.vol_down_key", "-"), VK_OEM_MINUS);
    cfg_.keys.rescan_vk = parse_vk_name(parse_str(ini, "controls.rescan_key", "F9"), VK_F9);
    cfg_.keys.controller_wheel_skip = parse_bool(ini, "controls.controller_wheel_skip", true);

    cfg_.streaming.enabled = parse_bool(ini, "streaming.enabled", true);
    cfg_.streaming.mode = to_lower_ascii(parse_str(ini, "streaming.mode", "auto"));
    cfg_.streaming.ytdlp_path = parse_str(ini, "streaming.ytdlp_path", "");
    cfg_.streaming.plex_url = parse_str(ini, "streaming.plex_url", "");
    cfg_.streaming.plex_token = parse_str(ini, "streaming.plex_token", "");
    cfg_.streaming.mod_dir = base_dir_;
    cfg_.streaming.backend_url = parse_str(ini, "streaming.backend_url", "http://127.0.0.1:8000");
    cfg_.streaming.format = parse_str(ini, "streaming.format", "mp3");
    cfg_.streaming.quality_kbps = parse_int(ini, "streaming.quality", 320, 64, 1411);
    cfg_.streaming.max_tracks_per_link = parse_int(ini, "streaming.max_tracks_per_link", 50, 1, 500);
    cfg_.streaming.session_id = parse_str(ini, "streaming.session_id", "");
}

void StationManager::scan_station_tracks(StationData& st, bool preserve_current) {
    std::filesystem::path prev_path;
    if (preserve_current && !st.order.empty() && st.order_pos < st.order.size()) {
        prev_path = st.tracks[st.order[st.order_pos]].path;
    }

    std::vector<std::filesystem::path> found;
    std::error_code ec;
    for (auto it = std::filesystem::recursive_directory_iterator(
             st.dir, std::filesystem::directory_options::skip_permission_denied, ec);
         it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
        if (ec) { ec.clear(); continue; }
        if (!it->is_regular_file(ec)) continue;
        if (is_supported_audio_ext(it->path())) {
            found.push_back(it->path().lexically_normal());
        }
    }
    std::sort(found.begin(), found.end());

    st.tracks.clear();
    st.tracks.reserve(found.size());
    for (auto& fp : found) {
        TrackItem item;
        item.path = std::move(fp);
        st.tracks.push_back(std::move(item));
    }

    rebuild_play_order(st, false);
    if (!prev_path.empty()) {
        for (size_t i = 0; i < st.order.size(); ++i) {
            if (paths_equal_ci(st.tracks[st.order[i]].path, prev_path)) {
                st.order_pos = i;
                break;
            }
        }
    }
}

void StationManager::rebuild_play_order(StationData& st, bool keep_current) {
    size_t cur_track = (!st.order.empty() && st.order_pos < st.order.size()) ? st.order[st.order_pos] : 0;
    st.order.resize(st.tracks.size());
    for (size_t i = 0; i < st.tracks.size(); ++i) st.order[i] = i;

    if (st.shuffle && st.order.size() > 1) {
        std::random_device rd;
        std::mt19937 rng(rd() ^ joaat(st.id));
        std::shuffle(st.order.begin(), st.order.end(), rng);
    }

    st.order_pos = 0;
    if (keep_current && cur_track < st.tracks.size()) {
        for (size_t i = 0; i < st.order.size(); ++i) {
            if (st.order[i] == cur_track) { st.order_pos = i; break; }
        }
    }
}

void StationManager::ensure_track_tags(StationData& st, size_t track_idx) {
    if (track_idx >= st.tracks.size()) return;
    auto& t = st.tracks[track_idx];
    if (!t.tags_loaded) {
        t.tags = read_track_tags(t.path, st.name);
        t.tags_loaded = true;
    }
}

void StationManager::advance_radio_clock(StationData& st, std::chrono::steady_clock::time_point now) {
    if (!st.radio_clock || st.paused || st.order.empty()) {
        st.last_clock_update = now;
        return;
    }
    if (st.last_clock_update.time_since_epoch().count() == 0) {
        st.last_clock_update = now;
        return;
    }
    double dt = std::chrono::duration<double>(now - st.last_clock_update).count();
    st.last_clock_update = now;
    if (dt <= 0.0) return;

    st.elapsed_sec += dt;
    // Advance virtually across tracks using known duration (or 210s fallback until opened)
    int guard = 0;
    while (guard++ < 256) {
        size_t ti = st.order[st.order_pos];
        double dur = st.tracks[ti].duration_sec;
        if (dur <= 1.0) dur = 210.0;
        if (st.elapsed_sec < dur) break;
        st.elapsed_sec -= dur;
        st.order_pos = (st.order_pos + 1) % st.order.size();
    }
}

void StationManager::load_state() {
    if (!cfg_.remember_position) return;
    auto ini = parse_ini(base_dir_ / "state.ini");
    for (auto& st : stations_) {
        std::string prefix = to_lower_ascii(st.id) + ".";
        std::string saved_file = parse_str(ini, prefix + "track", "");
        float saved_sec = parse_float(ini, prefix + "sec", 0.0f, 0.0f, 86400.0f);
        if (saved_file.empty()) continue;
        for (size_t i = 0; i < st.order.size(); ++i) {
            if (wide_to_utf8(st.tracks[st.order[i]].path.filename().wstring()) == saved_file) {
                st.order_pos = i;
                st.elapsed_sec = saved_sec;
                break;
            }
        }
    }
}

void StationManager::save_state() {
    if (!cfg_.remember_position) return;
    std::ofstream f(base_dir_ / "state.ini", std::ios::trunc);
    if (!f) return;
    for (const auto& st : stations_) {
        if (st.order.empty()) continue;
        const auto& tr = st.tracks[st.order[st.order_pos]];
        f << "[" << st.id << "]\n"
          << "track=" << wide_to_utf8(tr.path.filename().wstring()) << "\n"
          << "sec=" << st.elapsed_sec << "\n\n";
    }
}

std::vector<engine::StationInit> StationManager::initialize() {
    ensure_default_files();
    load_config();
    loudness_.load(base_dir_ / "loudness_cache.tsv");

    stations_.clear();
    std::vector<std::filesystem::path> dirs;
    std::error_code ec;
    if (std::filesystem::is_directory(cfg_.stations_dir, ec)) {
        for (const auto& entry : std::filesystem::directory_iterator(cfg_.stations_dir, ec)) {
            if (entry.is_directory(ec)) dirs.push_back(entry.path());
        }
    }
    std::sort(dirs.begin(), dirs.end());

    // If user put audio files (or links.txt) directly in stations\ with no subfolders, treat stations\ itself as one station
    bool has_loose = false;
    if (dirs.empty() && std::filesystem::is_directory(cfg_.stations_dir, ec)) {
        for (const auto& entry : std::filesystem::directory_iterator(cfg_.stations_dir, ec)) {
            if (entry.is_regular_file(ec) && is_supported_audio_ext(entry.path())) {
                has_loose = true;
                break;
            }
        }
        if (!has_loose && cfg_.streaming.enabled && station_has_stream_links(cfg_.stations_dir)) {
            has_loose = true;
        }
        if (has_loose) dirs.push_back(cfg_.stations_dir);
    }

    auto now = std::chrono::steady_clock::now();
    std::vector<engine::StationInit> init_list;
    bool any_stream_station = false;

    for (const auto& d : dirs) {
        if (static_cast<int>(stations_.size()) >= kMaxStations) break;
        StationData st;
        st.dir = d;
        st.id = wide_to_utf8(d.filename().wstring());
        st.name = st.id;
        st.shuffle = cfg_.shuffle;
        st.volume = 1.0f;
        st.last_clock_update = now;

        auto st_ini = parse_ini(d / "station.ini");
        st.name = parse_str(st_ini, "name", st.name);
        st.shuffle = parse_bool(st_ini, "shuffle", st.shuffle);
        st.volume = parse_float(st_ini, "volume", 1.0f, 0.0f, 3.0f);

        st.has_stream_links = cfg_.streaming.enabled && station_has_stream_links(st.dir);
        st.radio_clock = st.has_stream_links ? false : cfg_.radio_clock;
        if (st_ini.find("radio_clock") != st_ini.end()) {
            st.radio_clock = parse_bool(st_ini, "radio_clock", st.radio_clock);
        }
        if (st_ini.find("pause_with_radio") != st_ini.end()) {
            st.radio_clock = !parse_bool(st_ini, "pause_with_radio", !st.radio_clock);
        }
        scan_station_tracks(st, false);
        if (st.tracks.empty() && !st.has_stream_links) {
            Logger::write("station: skipping empty folder '%s'", st.id.c_str());
            continue;
        }
        if (st.has_stream_links) any_stream_station = true;

        int idx = static_cast<int>(stations_.size());
        engine::StationInit init;
        init.id = st.id;
        init.display_name = st.name;
        init.icon_rgba = load_or_generate_station_icon(st.dir, st.name, idx);
        if (st_ini.find("order") != st_ini.end()) {
            init.has_manual_order = true;
            init.manual_order = parse_int(st_ini, "order", 1, -1000, 1000);
        }

        Logger::write("station[%d]: '%s' (%zu tracks%s, shuffle=%d, radio_clock=%d, vol=%.2f)",
                      idx, st.name.c_str(), st.tracks.size(),
                      st.has_stream_links ? ", streaming" : "",
                      st.shuffle ? 1 : 0, st.radio_clock ? 1 : 0, st.volume);
        stations_.push_back(std::move(st));
        init_list.push_back(std::move(init));
    }

    if (cfg_.streaming.enabled && !is_valid_session_id(cfg_.streaming.session_id)) {
        cfg_.streaming.session_id = generate_session_id();
        persist_session_id(base_dir_ / "local_radio.ini", cfg_.streaming.session_id, any_stream_station);
    }

    load_state();
    if (stations_.empty()) {
        Logger::write("station: no stations with audio files or links.txt found in '%s'",
                      wide_to_utf8(cfg_.stations_dir.wstring()).c_str());
    }
    return init_list;
}

void StationManager::publish_now_playing(int idx) {
    if (idx < 0 || idx >= static_cast<int>(stations_.size())) return;
    auto& st = stations_[idx];
    if (st.order.empty()) {
        if (st.has_stream_links) {
            if (!st.sync_status_title.empty()) {
                engine::set_station_song(idx, st.sync_status_title, st.sync_status_subtitle);
            } else {
                engine::set_station_song(idx, "Syncing stream...", "Spotify / Apple / YT / Qobuz / Plex");
            }
        } else {
            engine::set_station_song(idx, st.name, "No Tracks");
        }
        return;
    }
    size_t ti = st.order[st.order_pos];
    ensure_track_tags(st, ti);
    engine::set_station_song(idx, st.tracks[ti].tags.title, st.tracks[ti].tags.artist);
}

void StationManager::on_sync_status(int station_idx,
                                    const std::string& title,
                                    const std::string& subtitle) {
    if (!running_.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lk(mu_);
    if (station_idx < 0 || station_idx >= static_cast<int>(stations_.size())) return;
    auto& st = stations_[station_idx];
    st.sync_status_title = title;
    st.sync_status_subtitle = subtitle;
    if (st.order.empty()) {
        publish_now_playing(station_idx);
        Logger::write("stream: [%d] '%s' wheel status -> '%s' (%s)",
                      station_idx, st.name.c_str(), title.c_str(), subtitle.c_str());
    }
}

void StationManager::request_prefetch_next(int station_idx) {
    PrefetchJob job;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (station_idx < 0 || station_idx >= static_cast<int>(stations_.size())) return;
        auto& st = stations_[station_idx];
        if (st.order.size() < 2) return;
        size_t next_pos = (st.order_pos + 1) % st.order.size();
        size_t next_ti = st.order[next_pos];
        if (next_ti >= st.tracks.size()) return;
        ensure_track_tags(st, next_ti);
        job.path = st.tracks[next_ti].path;
        job.station_dir = st.dir;
        job.has_replaygain = st.tracks[next_ti].tags.has_replaygain;
        job.replaygain_db = st.tracks[next_ti].tags.replaygain_db;
    }
    if (job.path.empty()) return;
    {
        std::lock_guard<std::mutex> plk(prefetch_mu_);
        if (prefetched_cover_.valid && paths_equal_ci(prefetched_cover_.path, job.path) &&
            paths_equal_ci(prefetch_job_.path, job.path)) {
            return;
        }
        job.seq = ++prefetch_seq_;
        prefetch_job_ = std::move(job);
    }
    prefetch_cv_.notify_one();
}

void StationManager::prefetch_loop() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_IDLE);
    uint64_t last_seq = 0;
    while (running_.load(std::memory_order_relaxed)) {
        PrefetchJob job;
        {
            std::unique_lock<std::mutex> lk(prefetch_mu_);
            prefetch_cv_.wait(lk, [&]() {
                return !running_.load(std::memory_order_relaxed) || prefetch_job_.seq != last_seq;
            });
            if (!running_.load(std::memory_order_relaxed)) break;
            job = prefetch_job_;
            last_seq = job.seq;
        }
        if (job.path.empty()) continue;

        if (cfg_.album_art && running_.load(std::memory_order_relaxed)) {
            auto raw_cover = extract_track_cover_bytes(job.path, job.station_dir);
            std::vector<uint8_t> px;
            uint64_t cov_hash = 0;
            if (!raw_cover.empty()) {
                px = decode_image_to_256(raw_cover.data(), raw_cover.size());
                if (px.size() == kIconBytes) {
                    cov_hash = hash_icon_pixels(px);
                } else {
                    px.clear();
                }
            }
            std::lock_guard<std::mutex> lk(prefetch_mu_);
            prefetched_cover_.path = job.path;
            prefetched_cover_.hash = cov_hash;
            prefetched_cover_.rgba = std::move(px);
            prefetched_cover_.valid = true;
        }

        if (cfg_.normalize_lufs && running_.load(std::memory_order_relaxed)) {
            (void)loudness_.get_track_gain(job.path, job.has_replaygain, job.replaygain_db, cfg_.target_lufs);
        }
    }
}

void StationManager::on_track_ready(int station_idx, const std::filesystem::path& path) {
    if (!running_.load(std::memory_order_relaxed)) return;
    if (path.empty() || !is_supported_audio_ext(path)) return;

    const auto norm_path = path.lexically_normal();
    bool notify = false;

    {
        std::lock_guard<std::mutex> lk(mu_);
        if (station_idx < 0 || station_idx >= static_cast<int>(stations_.size())) return;
        auto& st = stations_[station_idx];

        for (const auto& existing : st.tracks) {
            if (paths_equal_ci(existing.path, norm_path)) return;
        }

        const bool was_empty = st.order.empty();
        const size_t new_track_idx = st.tracks.size();

        TrackItem item;
        item.path = norm_path;
        st.tracks.push_back(std::move(item));
        st.sync_status_title.clear();
        st.sync_status_subtitle.clear();

        if (was_empty) {
            st.order.push_back(new_track_idx);
            st.order_pos = 0;
            st.elapsed_sec = 0.0;
            st.last_clock_update = std::chrono::steady_clock::now();
            if (station_idx == active_idx_) {
                need_seek_ = false;
                seek_target_sec_ = 0.0;
                ++command_gen_;
            }
            publish_now_playing(station_idx);
        } else if (!st.shuffle) {
            st.order.push_back(new_track_idx);
        } else {
            // Insert randomly after the currently playing track so order_pos stays undisturbed
            const size_t lo = std::min(st.order_pos + 1, st.order.size());
            const size_t hi = st.order.size();
            std::random_device rd;
            std::mt19937 rng(rd() ^ joaat(st.id) ^ static_cast<uint32_t>(new_track_idx));
            std::uniform_int_distribution<size_t> dist(lo, hi);
            const size_t insert_pos = dist(rng);
            st.order.insert(st.order.begin() + static_cast<std::ptrdiff_t>(insert_pos), new_track_idx);
        }

        Logger::write("stream: [%d] '%s' track ready: '%s' (%zu tracks)",
                      station_idx, st.name.c_str(),
                      wide_to_utf8(norm_path.filename().wstring()).c_str(),
                      st.tracks.size());
        notify = true;
    }

    if (notify) {
        cv_.notify_all();
    }
}

void StationManager::start(uintptr_t game_image) {
    if (running_.exchange(true)) return;
    game_image_ = game_image;

    // Seed initial wheel title/artist for every station so scrolling the wheel shows track names immediately
    std::vector<SyncStation> sync_stations;
    {
        std::lock_guard<std::mutex> lk(mu_);
        sync_stations.reserve(stations_.size());
        for (int i = 0; i < static_cast<int>(stations_.size()); ++i) {
            publish_now_playing(i);
            SyncStation ss;
            ss.station_idx = i;
            ss.dir = stations_[i].dir;
            ss.name = stations_[i].name;
            sync_stations.push_back(std::move(ss));
        }
    }

    if (cfg_.streaming.enabled) {
        sabrina_sync_.configure(
            cfg_.streaming,
            [this](int idx, const std::filesystem::path& p) { on_track_ready(idx, p); },
            [this](int idx, const std::string& t, const std::string& s) { on_sync_status(idx, t, s); });
        sabrina_sync_.set_stations(std::move(sync_stations));
        if (sabrina_sync_.start()) {
            Logger::write("stream: SabrinaSync started (mode=%s, backend=%s, format=%s, quality=%d)",
                          cfg_.streaming.mode.c_str(),
                          cfg_.streaming.backend_url.c_str(),
                          cfg_.streaming.format.c_str(),
                          cfg_.streaming.quality_kbps);
        }
    }

    if (cfg_.show_hud) hud_.start();
    prefetch_thread_ = std::thread([this]() { prefetch_loop(); });
    decoder_thread_ = std::thread([this]() { decoder_loop(); });
    control_thread_ = std::thread([this]() { control_loop(); });
}

void StationManager::stop() {
    if (!running_.exchange(false)) return;
    cv_.notify_all();
    prefetch_cv_.notify_all();
    sabrina_sync_.stop();
    hud_.stop();
    if (control_thread_.joinable()) control_thread_.join();
    if (decoder_thread_.joinable()) decoder_thread_.join();
    if (prefetch_thread_.joinable()) prefetch_thread_.join();
    engine::set_active_audio_station(-1, 0.0f);
    std::lock_guard<std::mutex> lk(mu_);
    save_state();
    loudness_.save();
}

int StationManager::presync_now() {
    ensure_default_files();
    load_config();
    loudness_.load(base_dir_ / "loudness_cache.tsv");

    if (!cfg_.streaming.enabled) {
        std::printf("[Pre-Sync] Streaming is disabled in local_radio.ini (streaming.enabled = false).\n");
        std::fflush(stdout);
        return 0;
    }

    std::vector<std::filesystem::path> dirs;
    std::error_code ec;
    if (std::filesystem::is_directory(cfg_.stations_dir, ec)) {
        for (const auto& entry : std::filesystem::directory_iterator(cfg_.stations_dir, ec)) {
            if (entry.is_directory(ec)) dirs.push_back(entry.path());
        }
    }
    std::sort(dirs.begin(), dirs.end());
    if (dirs.empty() && std::filesystem::is_directory(cfg_.stations_dir, ec) &&
        station_has_stream_links(cfg_.stations_dir)) {
        dirs.push_back(cfg_.stations_dir);
    }

    std::vector<SyncStation> sync_stations;
    for (const auto& d : dirs) {
        if (!station_has_stream_links(d)) continue;
        SyncStation ss;
        ss.station_idx = static_cast<int>(sync_stations.size());
        ss.dir = d;
        auto st_ini = parse_ini(d / "station.ini");
        ss.name = parse_str(st_ini, "name", wide_to_utf8(d.filename().wstring()));
        sync_stations.push_back(std::move(ss));
    }

    if (sync_stations.empty()) {
        std::printf("[Pre-Sync] No stations with active URLs in links.txt were found under:\n  %s\n",
                    wide_to_utf8(cfg_.stations_dir.wstring()).c_str());
        std::fflush(stdout);
        return 0;
    }

    if (!is_valid_session_id(cfg_.streaming.session_id)) {
        cfg_.streaming.session_id = generate_session_id();
        persist_session_id(base_dir_ / "local_radio.ini", cfg_.streaming.session_id, true);
    }
    // Pre-sync runs before launching GTA VI so no in-game cooldown is needed
    cfg_.streaming.direct_pace_ms = 0;

    std::printf("[Pre-Sync] Found %zu streaming station(s). Syncing tracks now...\n", sync_stations.size());
    for (const auto& ss : sync_stations) {
        auto links = parse_links_file(ss.dir / L"links.txt");
        std::printf("  - %s (%zu link(s))\n", ss.name.c_str(), links.size());
    }
    std::fflush(stdout);

    auto station_names = std::make_shared<std::vector<std::string>>();
    station_names->reserve(sync_stations.size());
    for (const auto& ss : sync_stations) station_names->push_back(ss.name);

    sabrina_sync_.configure(
        cfg_.streaming,
        [this, station_names](int idx, const std::filesystem::path& p) {
            const char* sname = (idx >= 0 && idx < static_cast<int>(station_names->size()))
                ? (*station_names)[static_cast<size_t>(idx)].c_str()
                : "Station";
            std::printf("  [OK] [%s] %s\n", sname, wide_to_utf8(p.filename().wstring()).c_str());
            std::fflush(stdout);
            if (cfg_.normalize_lufs) {
                auto tags = read_track_tags(p, sname);
                (void)loudness_.get_track_gain(p, tags.has_replaygain, tags.replaygain_db, cfg_.target_lufs);
            }
        },
        [station_names](int idx, const std::string& title, const std::string& sub) {
            const char* sname = (idx >= 0 && idx < static_cast<int>(station_names->size()))
                ? (*station_names)[static_cast<size_t>(idx)].c_str()
                : "Station";
            std::printf("  [!] [%s] %s (%s)\n", sname, title.c_str(), sub.c_str());
            std::fflush(stdout);
        });
    sabrina_sync_.set_stations(std::move(sync_stations));

    std::atomic<bool> run_flag{true};
    int count = sabrina_sync_.sync_once(run_flag);
    loudness_.save();
    std::printf("[Pre-Sync] Done! Downloaded %d new track(s). Cached tracks & loudness data will load instantly in-game.\n", count);
    std::fflush(stdout);
    return count;
}

void StationManager::switch_to_station(int idx) {
    auto now = std::chrono::steady_clock::now();
    int prev_idx = active_idx_;
    if (prev_idx >= 0 && prev_idx < static_cast<int>(stations_.size())) {
        stations_[prev_idx].last_clock_update = now;
        // Revert inactive station's wheel tile back to its own station logo
        if (cfg_.album_art && prev_idx != idx) {
            engine::set_station_cover(prev_idx, 0, {});
        }
    }

    active_idx_ = idx;
    ring_.request_flush();

    if (idx >= 0 && idx < static_cast<int>(stations_.size())) {
        auto& st = stations_[idx];
        advance_radio_clock(st, now);
        need_seek_ = true;
        seek_target_sec_ = st.elapsed_sec;
        ++command_gen_;
        engine::set_active_audio_station(idx, cfg_.master_volume * st.volume);
        publish_now_playing(idx);
        Logger::write("radio: tuned to [%d] '%s'", idx, st.name.c_str());
    } else {
        ++command_gen_;
        engine::set_active_audio_station(-1, 0.0f);
        if (prev_idx >= 0 && prev_idx < static_cast<int>(stations_.size())) {
            Logger::write("radio: off (was [%d] '%s')", prev_idx, stations_[prev_idx].name.c_str());
        }
    }
    cv_.notify_all();
}

void StationManager::handle_control_action(ControlAction act, int tuned_idx, bool& out_bump_toast) {
    out_bump_toast = false;
    if (act == ControlAction::None) return;

    if (act == ControlAction::Rescan) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            for (int i = 0; i < static_cast<int>(stations_.size()); ++i) {
                const bool was_empty = stations_[i].order.empty();
                stations_[i].has_stream_links = cfg_.streaming.enabled && station_has_stream_links(stations_[i].dir);
                stations_[i].sync_status_title.clear();
                stations_[i].sync_status_subtitle.clear();
                auto st_ini = parse_ini(stations_[i].dir / "station.ini");
                stations_[i].radio_clock = stations_[i].has_stream_links ? false : cfg_.radio_clock;
                if (st_ini.find("radio_clock") != st_ini.end()) {
                    stations_[i].radio_clock = parse_bool(st_ini, "radio_clock", stations_[i].radio_clock);
                }
                if (st_ini.find("pause_with_radio") != st_ini.end()) {
                    stations_[i].radio_clock = !parse_bool(st_ini, "pause_with_radio", !stations_[i].radio_clock);
                }
                scan_station_tracks(stations_[i], true);
                if (was_empty && !stations_[i].order.empty() && i == active_idx_) {
                    need_seek_ = false;
                    seek_target_sec_ = 0.0;
                    ++command_gen_;
                }
                publish_now_playing(i);
                Logger::write("radio: rescanned '%s' -> %zu tracks",
                              stations_[i].name.c_str(), stations_[i].tracks.size());
            }
        }
        cv_.notify_all();
        if (cfg_.streaming.enabled) {
            sabrina_sync_.request_resync();
        }
        return;
    }

    std::lock_guard<std::mutex> lk(mu_);

    // Volume works both while actively playing AND while hovering any custom station on the wheel
    if (act == ControlAction::VolUp || act == ControlAction::VolDown) {
        int vol_idx = (active_idx_ >= 0 && active_idx_ < static_cast<int>(stations_.size()))
            ? active_idx_
            : ((tuned_idx >= 0 && tuned_idx < static_cast<int>(stations_.size())) ? tuned_idx : -1);
        if (vol_idx < 0) return;
        auto& vst = stations_[vol_idx];
        float delta = (act == ControlAction::VolUp) ? 0.05f : -0.05f;
        vst.volume = std::clamp(std::round((vst.volume + delta) * 20.0f) / 20.0f, 0.0f, 2.0f);
        if (vol_idx == active_idx_) {
            engine::set_active_audio_station(active_idx_, cfg_.master_volume * vst.volume);
        }
        out_bump_toast = true;
        return;
    }

    if (active_idx_ < 0 || active_idx_ >= static_cast<int>(stations_.size())) return;
    auto& st = stations_[active_idx_];
    if (st.order.empty()) return;

    switch (act) {
        case ControlAction::NextTrack:
            st.order_pos = (st.order_pos + 1) % st.order.size();
            st.elapsed_sec = 0.0;
            st.paused = false;
            need_seek_ = false;
            ring_.request_flush();
            ++command_gen_;
            publish_now_playing(active_idx_);
            cv_.notify_all();
            break;

        case ControlAction::PrevTrack:
            if (st.elapsed_sec > 3.0) {
                st.elapsed_sec = 0.0;
            } else {
                st.order_pos = (st.order_pos == 0) ? (st.order.size() - 1) : (st.order_pos - 1);
                st.elapsed_sec = 0.0;
            }
            st.paused = false;
            need_seek_ = false;
            ring_.request_flush();
            ++command_gen_;
            publish_now_playing(active_idx_);
            cv_.notify_all();
            break;

        case ControlAction::PlayPause:
            st.paused = !st.paused;
            st.last_clock_update = std::chrono::steady_clock::now();
            if (st.paused) ring_.request_flush();
            out_bump_toast = true;
            cv_.notify_all();
            break;

        default:
            break;
    }
}

void StationManager::control_loop() {
    InputPoller input(cfg_.keys);
    int icon_ticks = 0;
    uint64_t toast_seq = 0;

    HudSnapshot hsnap;
    hsnap.enabled = cfg_.show_hud;
    hsnap.hud_x = cfg_.hud_x;
    hsnap.hud_y = cfg_.hud_y;
    hsnap.key_vol_down = vk_to_label(cfg_.keys.vol_down_vk);
    hsnap.key_vol_up   = vk_to_label(cfg_.keys.vol_up_vk);
    hsnap.key_prev     = vk_to_label(cfg_.keys.prev_vk);
    hsnap.key_next     = vk_to_label(cfg_.keys.next_vk);
    hsnap.key_pause    = vk_to_label(cfg_.keys.pause_vk);

    while (running_.load(std::memory_order_relaxed)) {
        // Publish custom station icons and apply pending album-cover swaps (~12.5 Hz).
        // Skip during an active volume-key hold so the slider animates at full 60 Hz with zero jitter.
        if (!input.is_holding_volume() && (icon_ticks++ % 2) == 0) {
            engine::keep_icons(game_image_);
        }

        // Detect pause menu / map state and active custom station
        bool pause_open = engine::is_pause_menu_open(game_image_);
        int detected = engine::detect_active_station(game_image_);
        bool wheel_open = !pause_open && engine::is_radio_wheel_open(game_image_);
        int tuned_idx = wheel_open ? engine::detect_tuned_station(game_image_) : -1;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (pause_open) {
                auto now = std::chrono::steady_clock::now();
                for (auto& st : stations_) {
                    st.last_clock_update = now;
                }
            }
            if (detected != active_idx_) {
                switch_to_station(detected);
            }
        }

        // Poll keyboard & controller shortcuts
        bool bump_toast = false;
        ControlAction act = input.poll();
        if (act != ControlAction::None) {
            handle_control_action(act, tuned_idx, bump_toast);
            if (bump_toast) ++toast_seq;
        }

        // Update native-style Radio Wheel Progress & Volume HUD
        if (cfg_.show_hud) {
            hsnap.using_gamepad = input.using_gamepad();
            hsnap.toast_seq = toast_seq;
            if (pause_open) {
                hsnap.wheel_open = false;
                hsnap.custom_active = false;
                hsnap.radio_off = false;
                hsnap.has_track = false;
                hsnap.elapsed_sec = 0.0;
                hsnap.duration_sec = 0.0;
            } else {
                int hud_idx = (tuned_idx >= 0) ? tuned_idx : detected;

                if (hud_idx >= 0) {
                    std::lock_guard<std::mutex> lk(mu_);
                    if (hud_idx < static_cast<int>(stations_.size())) {
                        const auto& st = stations_[hud_idx];
                        hsnap.custom_active = (detected >= 0);
                        hsnap.radio_off = (detected < 0);
                        hsnap.wheel_open = wheel_open && (tuned_idx >= 0 || detected >= 0);
                        hsnap.paused = st.paused;
                        hsnap.volume = std::clamp(cfg_.master_volume * st.volume, 0.0f, 2.0f);
                        hsnap.station_name = st.name;

                        hsnap.has_track = !st.order.empty();
                        if (hsnap.has_track && st.order_pos < st.order.size()) {
                            const size_t ti = st.order[st.order_pos];
                            const double dur = (ti < st.tracks.size() &&
                                                std::isfinite(st.tracks[ti].duration_sec) &&
                                                st.tracks[ti].duration_sec > 0.0)
                                ? st.tracks[ti].duration_sec
                                : 0.0;
                            double elapsed = (std::isfinite(st.elapsed_sec) && st.elapsed_sec > 0.0)
                                ? st.elapsed_sec
                                : 0.0;
                            if (dur > 0.0 && elapsed > dur) {
                                elapsed = dur;
                            }
                            hsnap.elapsed_sec = elapsed;
                            hsnap.duration_sec = dur;
                        } else {
                            hsnap.has_track = false;
                            hsnap.elapsed_sec = 0.0;
                            hsnap.duration_sec = 0.0;
                        }
                    } else {
                        hsnap.custom_active = false;
                        hsnap.radio_off = false;
                        hsnap.wheel_open = false;
                        hsnap.has_track = false;
                        hsnap.elapsed_sec = 0.0;
                        hsnap.duration_sec = 0.0;
                    }
                } else {
                    hsnap.custom_active = false;
                    hsnap.radio_off = false;
                    hsnap.wheel_open = false;
                    hsnap.has_track = false;
                    hsnap.elapsed_sec = 0.0;
                    hsnap.duration_sec = 0.0;
                }
            }
            hud_.update(hsnap);
        }

        // 0% extra CPU during normal gameplay (~28 Hz); boost to ~60 Hz strictly while holding volume keys
        Sleep(input.is_holding_volume() ? 15 : 35);
    }
}

void StationManager::decoder_loop() {
    // Low priority so decoding never competes with the game's render/audio threads
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

    AudioDecoder dec;
    SoftLimiter limiter;
    std::vector<float> chunk(1024 * 2);

    uint64_t local_gen = ~0ULL;
    int open_station = -1;
    size_t open_track = SIZE_MAX;
    float track_gain = 1.0f;
    size_t frames_decoded_this_track = 0;
    constexpr size_t kTrackFadeInFrames = 576; // ~12 ms smooth fade-in on every track start
    size_t track_fade_in_rem = 0;

    while (running_.load(std::memory_order_relaxed)) {
        int cur_station = -1;
        size_t cur_track = SIZE_MAX;
        uint64_t cur_gen = 0;
        bool paused = false;
        bool want_seek = false;
        double seek_sec = 0.0;
        std::filesystem::path track_path;
        std::filesystem::path station_dir;
        TrackTags tags;

        {
            std::unique_lock<std::mutex> lk(mu_);
            cv_.wait(lk, [&]() {
                if (!running_.load(std::memory_order_relaxed)) return true;
                if (active_idx_ < 0 || active_idx_ >= static_cast<int>(stations_.size())) return false;
                const auto& st = stations_[active_idx_];
                return !st.paused && !st.order.empty();
            });
            if (!running_.load(std::memory_order_relaxed)) break;

            cur_station = active_idx_;
            auto& st = stations_[cur_station];
            paused = st.paused;
            cur_gen = command_gen_;
            cur_track = st.order[st.order_pos];
            ensure_track_tags(st, cur_track);
            track_path = st.tracks[cur_track].path;
            station_dir = st.dir;
            tags = st.tracks[cur_track].tags;
            want_seek = need_seek_;
            seek_sec = seek_target_sec_;
            need_seek_ = false;
        }

        if (paused || cur_station < 0) {
            dec.close();
            open_station = -1;
            open_track = SIZE_MAX;
            continue;
        }

        // Open new track if station/track/command changed
        if (!dec.is_open() || cur_station != open_station || cur_track != open_track || cur_gen != local_gen) {
            dec.close();
            limiter.reset();
            local_gen = cur_gen;
            open_station = cur_station;
            open_track = cur_track;
            frames_decoded_this_track = 0;

            if (!dec.open(track_path)) {
                Logger::write("decoder: failed to open '%s', skipping", wide_to_utf8(track_path.wstring()).c_str());
                std::lock_guard<std::mutex> lk(mu_);
                if (cur_station == active_idx_ && !stations_[cur_station].order.empty()) {
                    stations_[cur_station].order_pos = (stations_[cur_station].order_pos + 1) % stations_[cur_station].order.size();
                    stations_[cur_station].elapsed_sec = 0.0;
                    ++command_gen_;
                    publish_now_playing(cur_station);
                }
                Sleep(50);
                continue;
            }

            double dur = dec.duration_seconds();
            {
                std::lock_guard<std::mutex> lk(mu_);
                if (cur_station < static_cast<int>(stations_.size()) && cur_track < stations_[cur_station].tracks.size()) {
                    stations_[cur_station].tracks[cur_track].duration_sec = dur;
                }
            }

            // Update the station's wheel tile IMMEDIATELY (using background-prefetched cover if ready)
            // and re-verify under lock that this station & track are still active so a fast skip,
            // station switch, or radio-OFF revert can never be overwritten by a stale decode.
            if (cfg_.album_art) {
                std::vector<uint8_t> px;
                uint64_t cov_hash = 0;
                bool cover_hit = false;
                {
                    std::lock_guard<std::mutex> plk(prefetch_mu_);
                    if (prefetched_cover_.valid && paths_equal_ci(prefetched_cover_.path, track_path)) {
                        px = prefetched_cover_.rgba;
                        cov_hash = prefetched_cover_.hash;
                        cover_hit = true;
                    }
                }
                if (!cover_hit) {
                    auto raw_cover = extract_track_cover_bytes(track_path, station_dir);
                    if (!raw_cover.empty()) {
                        px = decode_image_to_256(raw_cover.data(), raw_cover.size());
                        if (px.size() == kIconBytes) {
                            cov_hash = hash_icon_pixels(px);
                        } else {
                            px.clear();
                        }
                    }
                }
                bool still_current = false;
                std::string st_name;
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    still_current = (cur_station == active_idx_ &&
                                     cur_gen == command_gen_ &&
                                     cur_station < static_cast<int>(stations_.size()) &&
                                     !stations_[cur_station].paused);
                    if (still_current) {
                        st_name = stations_[cur_station].name;
                        if (cov_hash != 0) {
                            engine::set_station_cover(cur_station, cov_hash, std::move(px));
                        } else {
                            engine::set_station_cover(cur_station, 0, {});
                        }
                    }
                }
                if (still_current) {
                    Logger::write("radio: [%d] '%s' playing '%s' (cover %016llX%s)",
                                  cur_station, st_name.c_str(),
                                  wide_to_utf8(track_path.filename().wstring()).c_str(),
                                  static_cast<unsigned long long>(cov_hash),
                                  cover_hit ? ", prefetched" : "");
                } else {
                    dec.close();
                    open_track = SIZE_MAX;
                    continue;
                }
            }

            track_gain = cfg_.normalize_lufs
                ? loudness_.get_track_gain(track_path, tags.has_replaygain, tags.replaygain_db, cfg_.target_lufs)
                : 1.0f;
            loudness_.save();

            // Bail out right away if user switched stations / skipped while LUFS scan ran
            {
                std::lock_guard<std::mutex> lk(mu_);
                if (cur_station != active_idx_ || cur_gen != command_gen_ || stations_[cur_station].paused) {
                    dec.close();
                    open_track = SIZE_MAX;
                    continue;
                }
            }

            if (want_seek && seek_sec > 0.5) {
                dec.seek_seconds(seek_sec);
            }
            track_fade_in_rem = kTrackFadeInFrames;

            // Warm cover art + LUFS for the upcoming track while this one plays
            request_prefetch_next(cur_station);
        }

        // Throttle producer when ring buffer is >= 75% full (~512 ms buffered)
        if (ring_.available() > (ring_.capacity() * 3) / 4) {
            Sleep(8);
            continue;
        }

        size_t got = dec.read_frames(chunk.data(), 1024);
        if (got == 0) {
            if (frames_decoded_this_track == 0) {
                Logger::write("decoder: '%s' produced 0 audio frames, skipping",
                              wide_to_utf8(track_path.filename().wstring()).c_str());
                Sleep(120);
            }
            // Track finished -> advance to next track seamlessly
            dec.close();
            open_track = SIZE_MAX;
            std::lock_guard<std::mutex> lk(mu_);
            if (cur_station == active_idx_ && cur_gen == command_gen_ && !stations_[cur_station].order.empty()) {
                auto& st = stations_[cur_station];
                st.order_pos = (st.order_pos + 1) % st.order.size();
                st.elapsed_sec = 0.0;
                st.last_clock_update = std::chrono::steady_clock::now();
                ++command_gen_;
                publish_now_playing(cur_station);
            }
            continue;
        }
        frames_decoded_this_track += got;

        limiter.process(chunk.data(), got, track_gain);
        if (track_fade_in_rem > 0) {
            const size_t n_fade = std::min(got, track_fade_in_rem);
            for (size_t i = 0; i < n_fade; ++i) {
                const float env = static_cast<float>(kTrackFadeInFrames - track_fade_in_rem + 1) /
                                  static_cast<float>(kTrackFadeInFrames);
                chunk[i * 2 + 0] *= env;
                chunk[i * 2 + 1] *= env;
                --track_fade_in_rem;
            }
        }

        // Push all decoded frames into lock-free ring buffer (bail early if command changed)
        size_t pushed = 0;
        while (pushed < got && running_.load(std::memory_order_relaxed)) {
            {
                std::lock_guard<std::mutex> lk(mu_);
                if (command_gen_ != local_gen || active_idx_ != cur_station || stations_[cur_station].paused) {
                    break;
                }
            }
            size_t n = ring_.push(chunk.data() + pushed * 2, got - pushed);
            if (n > 0) {
                pushed += n;
            } else {
                Sleep(4);
            }
        }

        // Update elapsed timestamp for radio clock / PrevTrack behavior
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (cur_station == active_idx_ && command_gen_ == local_gen) {
                stations_[cur_station].elapsed_sec += static_cast<double>(pushed) / static_cast<double>(kSampleRate);
                stations_[cur_station].last_clock_update = std::chrono::steady_clock::now();
            }
        }
    }

    dec.close();
}

} // namespace lr
