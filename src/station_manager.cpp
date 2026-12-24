#include "station_manager.hpp"
#include "icon_loader.hpp"

#include <algorithm>
#include <cmath>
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
              << "#   station.ini            -> override name=, shuffle=, volume=\n\n"
              << "[general]\n"
              << "stations_dir = stations\n"
              << "shuffle = true\n"
              << "radio_clock = true\n"
              << "remember_position = true\n"
              << "album_art = true\n"
              << "show_hud = true\n"
              << "hud_x = 0.50\n"
              << "hud_y = 0.285\n\n"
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
              << "controller_wheel_skip = true\n";
        }
    }

    auto default_stations = base_dir_ / "stations";
    if (!std::filesystem::exists(default_stations, ec)) {
        auto sample = default_stations / "My Radio";
        std::filesystem::create_directories(sample, ec);
        std::ofstream readme(sample / "PUT_MUSIC_HERE.txt");
        if (readme) {
            readme << "Drop your local audio files (.mp3, .flac, .wav, .ogg, .m4a, .aac, .opus, .wma) here.\n"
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
    cfg_.remember_position = parse_bool(ini, "general.remember_position", true);
    cfg_.album_art = parse_bool(ini, "general.album_art", true);
    cfg_.show_hud = parse_bool(ini, "general.show_hud", true);
    cfg_.hud_x = parse_float(ini, "general.hud_x", 0.50f, 0.10f, 0.90f);
    cfg_.hud_y = parse_float(ini, "general.hud_y", 0.285f, 0.05f, 0.90f);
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
            found.push_back(it->path());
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
            if (st.tracks[st.order[i]].path == prev_path) {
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
    if (!cfg_.radio_clock || st.paused || st.order.empty()) {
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

    // If user put audio files directly in stations\ with no subfolders, treat stations\ itself as one station
    bool has_loose = false;
    if (dirs.empty() && std::filesystem::is_directory(cfg_.stations_dir, ec)) {
        for (const auto& entry : std::filesystem::directory_iterator(cfg_.stations_dir, ec)) {
            if (entry.is_regular_file(ec) && is_supported_audio_ext(entry.path())) {
                has_loose = true;
                break;
            }
        }
        if (has_loose) dirs.push_back(cfg_.stations_dir);
    }

    auto now = std::chrono::steady_clock::now();
    std::vector<engine::StationInit> init_list;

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

        scan_station_tracks(st, false);
        if (st.tracks.empty()) {
            Logger::write("station: skipping empty folder '%s'", st.id.c_str());
            continue;
        }

        int idx = static_cast<int>(stations_.size());
        engine::StationInit init;
        init.id = st.id;
        init.display_name = st.name;
        init.icon_rgba = load_or_generate_station_icon(st.dir, st.name, idx);

        Logger::write("station[%d]: '%s' (%zu tracks, shuffle=%d, vol=%.2f)",
                      idx, st.name.c_str(), st.tracks.size(), st.shuffle ? 1 : 0, st.volume);
        stations_.push_back(std::move(st));
        init_list.push_back(std::move(init));
    }

    load_state();
    if (stations_.empty()) {
        Logger::write("station: no stations with audio files found in '%s'",
                      wide_to_utf8(cfg_.stations_dir.wstring()).c_str());
    }
    return init_list;
}

void StationManager::publish_now_playing(int idx) {
    if (idx < 0 || idx >= static_cast<int>(stations_.size())) return;
    auto& st = stations_[idx];
    if (st.order.empty()) {
        engine::set_station_song(idx, st.name, "No Tracks");
        return;
    }
    size_t ti = st.order[st.order_pos];
    ensure_track_tags(st, ti);
    engine::set_station_song(idx, st.tracks[ti].tags.title, st.tracks[ti].tags.artist);
}

void StationManager::start(uintptr_t game_image) {
    if (running_.exchange(true)) return;
    game_image_ = game_image;

    // Seed initial wheel title/artist for every station so scrolling the wheel shows track names immediately
    for (int i = 0; i < static_cast<int>(stations_.size()); ++i) {
        publish_now_playing(i);
    }

    if (cfg_.show_hud) hud_.start();
    decoder_thread_ = std::thread([this]() { decoder_loop(); });
    control_thread_ = std::thread([this]() { control_loop(); });
}

void StationManager::stop() {
    if (!running_.exchange(false)) return;
    cv_.notify_all();
    hud_.stop();
    if (control_thread_.joinable()) control_thread_.join();
    if (decoder_thread_.joinable()) decoder_thread_.join();
    engine::set_active_audio_station(-1, 0.0f);
    std::lock_guard<std::mutex> lk(mu_);
    save_state();
    loudness_.save();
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

void StationManager::handle_control_action(ControlAction act, bool& out_bump_toast) {
    out_bump_toast = false;
    if (act == ControlAction::None) return;

    std::lock_guard<std::mutex> lk(mu_);
    if (act == ControlAction::Rescan) {
        for (int i = 0; i < static_cast<int>(stations_.size()); ++i) {
            scan_station_tracks(stations_[i], true);
            publish_now_playing(i);
            Logger::write("radio: rescanned '%s' -> %zu tracks",
                          stations_[i].name.c_str(), stations_[i].tracks.size());
        }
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

        case ControlAction::VolUp:
            st.volume = std::clamp(std::round((st.volume + 0.05f) * 20.0f) / 20.0f, 0.0f, 2.0f);
            engine::set_active_audio_station(active_idx_, cfg_.master_volume * st.volume);
            out_bump_toast = true;
            break;

        case ControlAction::VolDown:
            st.volume = std::clamp(std::round((st.volume - 0.05f) * 20.0f) / 20.0f, 0.0f, 2.0f);
            engine::set_active_audio_station(active_idx_, cfg_.master_volume * st.volume);
            out_bump_toast = true;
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
        // Publish custom station icons and apply pending album-cover swaps (~12.5 Hz)
        if ((icon_ticks++ % 2) == 0) {
            engine::keep_icons(game_image_);
        }

        // Detect which custom station is active
        int detected = engine::detect_active_station(game_image_);
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (detected != active_idx_) {
                switch_to_station(detected);
            }
        }

        // Poll keyboard & controller shortcuts
        bool bump_toast = false;
        ControlAction act = input.poll();
        if (act != ControlAction::None) {
            handle_control_action(act, bump_toast);
            if (bump_toast) ++toast_seq;
        }

        // Update native-style Radio Wheel Volume & Controls HUD
        if (cfg_.show_hud) {
            bool wheel_open = engine::is_radio_wheel_open(game_image_);
            int tuned_idx = wheel_open ? engine::detect_tuned_station(game_image_) : -1;
            int hud_idx = (tuned_idx >= 0) ? tuned_idx : detected;

            hsnap.using_gamepad = input.using_gamepad();
            hsnap.toast_seq = toast_seq;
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
                }
            } else {
                hsnap.custom_active = false;
                hsnap.radio_off = false;
                hsnap.wheel_open = false;
            }
            hud_.update(hsnap);
        }

        Sleep(40); // 25 Hz: ~0.01% CPU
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

            // Update the station's wheel tile IMMEDIATELY (before any slow first-play LUFS scan)
            // and re-verify under lock that this station & track are still active so a fast skip,
            // station switch, or radio-OFF revert can never be overwritten by a stale decode.
            if (cfg_.album_art) {
                auto raw_cover = extract_track_cover_bytes(track_path, station_dir);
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
                    Logger::write("radio: [%d] '%s' playing '%s' (cover %016llX)",
                                  cur_station, st_name.c_str(),
                                  wide_to_utf8(track_path.filename().wstring()).c_str(),
                                  static_cast<unsigned long long>(cov_hash));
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
        }

        // Throttle producer when ring buffer is >= 75% full (~512 ms buffered)
        if (ring_.available() > (ring_.capacity() * 3) / 4) {
            Sleep(8);
            continue;
        }

        size_t got = dec.read_frames(chunk.data(), 1024);
        if (got == 0) {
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

        limiter.process(chunk.data(), got, track_gain);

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
