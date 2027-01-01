#include "phone_music.hpp"
#include "http_client.hpp"

#include <mmsystem.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <unordered_set>

namespace lr {
namespace {

constexpr uint64_t kPhoneCacheLimitBytes = 1024ULL * 1024ULL * 1024ULL; // 1 GiB LRU cap
constexpr WORD kWaveFormatIeeeFloat = 0x0003;

std::string clean_tsv(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        if (c == '\t' || c == '\r' || c == '\n') out.push_back(' ');
        else if (c >= 0x20) out.push_back(static_cast<char>(c));
    }
    return trim(std::move(out));
}

// Dynamically loaded winmm waveOut API (zero static import table changes on local_radio.asi)
struct WinmmApi {
    HMODULE mod = nullptr;
    using OpenFn = MMRESULT(WINAPI*)(LPHWAVEOUT, UINT, LPCWAVEFORMATEX, DWORD_PTR, DWORD_PTR, DWORD);
    using CloseFn = MMRESULT(WINAPI*)(HWAVEOUT);
    using ResetFn = MMRESULT(WINAPI*)(HWAVEOUT);
    using PrepFn = MMRESULT(WINAPI*)(HWAVEOUT, LPWAVEHDR, UINT);
    using UnprepFn = MMRESULT(WINAPI*)(HWAVEOUT, LPWAVEHDR, UINT);
    using WriteFn = MMRESULT(WINAPI*)(HWAVEOUT, LPWAVEHDR, UINT);

    OpenFn open = nullptr;
    CloseFn close = nullptr;
    ResetFn reset = nullptr;
    PrepFn prep = nullptr;
    UnprepFn unprep = nullptr;
    WriteFn write = nullptr;
    bool ready = false;

    static WinmmApi& get() {
        static WinmmApi api;
        return api;
    }

    WinmmApi() {
        mod = LoadLibraryW(L"winmm.dll");
        if (!mod) return;
        open   = reinterpret_cast<OpenFn>(GetProcAddress(mod, "waveOutOpen"));
        close  = reinterpret_cast<CloseFn>(GetProcAddress(mod, "waveOutClose"));
        reset  = reinterpret_cast<ResetFn>(GetProcAddress(mod, "waveOutReset"));
        prep   = reinterpret_cast<PrepFn>(GetProcAddress(mod, "waveOutPrepareHeader"));
        unprep = reinterpret_cast<UnprepFn>(GetProcAddress(mod, "waveOutUnprepareHeader"));
        write  = reinterpret_cast<WriteFn>(GetProcAddress(mod, "waveOutWrite"));
        ready  = (open && close && reset && prep && unprep && write);
    }
};

} // namespace

PhoneMusic::~PhoneMusic() {
    stop();
}

void PhoneMusic::initialize(const std::filesystem::path& mod_dir,
                            const std::string& configured_ytdlp_path,
                            LoudnessCache* loudness,
                            bool normalize_lufs,
                            float target_lufs,
                            PhoneCarNotifyCallback on_car_notify) {
    std::lock_guard<std::mutex> lk(mu_);
    mod_dir_ = mod_dir;
    data_dir_ = mod_dir / L"phone_music";
    cache_dir_ = data_dir_ / L"cache";
    playlists_path_ = data_dir_ / L"playlists.tsv";
    configured_ytdlp_ = configured_ytdlp_path;
    loudness_ = loudness;
    normalize_lufs_ = normalize_lufs;
    target_lufs_ = target_lufs;
    on_car_notify_ = std::move(on_car_notify);

    std::error_code ec;
    std::filesystem::create_directories(cache_dir_, ec);
    // Clean up any leftover temporary fast-start preview files from prior sessions
    for (const auto& entry : std::filesystem::directory_iterator(cache_dir_, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        std::wstring fn = entry.path().filename().wstring();
        if (fn.find(L".preview.") != std::wstring::npos) {
            std::filesystem::remove(entry.path(), ec);
        }
    }
    load_playlists();
    if (playlists_.empty()) {
        playlists_.push_back(PhonePlaylist{ "My Playlist", {} });
        save_playlists_locked();
    }
    // Seed initial queue from first non-empty playlist (paused) so the car station is immediately ready
    for (const auto& pl : playlists_) {
        if (!pl.tracks.empty()) {
            queue_ = pl.tracks;
            queue_pos_ = 0;
            break;
        }
    }
    revision_.fetch_add(1, std::memory_order_release);
}

void PhoneMusic::start() {
    if (running_.exchange(true)) return;
    search_thread_ = std::thread([this]() { search_loop(); });
    dl_thread_     = std::thread([this]() { download_loop(); });
    audio_thread_  = std::thread([this]() { audio_loop(); });
}

void PhoneMusic::stop() {
    if (!running_.exchange(false)) return;
    dl_active_ok_.store(false, std::memory_order_release);
    search_cv_.notify_all();
    dl_cv_.notify_all();
    audio_cv_.notify_all();
    if (audio_thread_.joinable()) audio_thread_.join();
    if (dl_thread_.joinable()) dl_thread_.join();
    if (search_thread_.joinable()) search_thread_.join();
}

std::filesystem::path PhoneMusic::cached_audio_path(const std::string& video_id) const {
    if (!is_valid_youtube_video_id(video_id)) return {};
    static constexpr const wchar_t* kExts[] = { L".m4a", L".mp3", L".opus", L".ogg", L".flac", L".wav" };
    std::error_code ec;
    for (const wchar_t* ext : kExts) {
        auto p = cache_dir_ / (utf8_to_wide(video_id) + ext);
        if (std::filesystem::is_regular_file(p, ec) && std::filesystem::file_size(p, ec) > 0) {
            return p;
        }
    }
    return {};
}

std::filesystem::path PhoneMusic::preview_audio_path(const std::string& video_id) const {
    if (!is_valid_youtube_video_id(video_id)) return {};
    std::error_code ec;
    auto p = cache_dir_ / (utf8_to_wide(video_id) + L".preview.m4a");
    if (std::filesystem::is_regular_file(p, ec) && std::filesystem::file_size(p, ec) > 0) {
        return p;
    }
    return {};
}

std::filesystem::path PhoneMusic::playable_audio_path(const std::string& video_id, bool* out_is_preview) const {
    auto full = cached_audio_path(video_id);
    if (!full.empty()) {
        if (out_is_preview) *out_is_preview = false;
        return full;
    }
    auto prev = preview_audio_path(video_id);
    if (!prev.empty()) {
        if (out_is_preview) *out_is_preview = true;
        return prev;
    }
    if (out_is_preview) *out_is_preview = false;
    return {};
}

void PhoneMusic::load_playlists() {
    playlists_.clear();
    std::ifstream f(playlists_path_);
    if (!f) return;

    std::unordered_map<std::string, size_t> name_to_idx;
    std::string line;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;

        // Format: playlist_name \t video_id \t title \t artist \t duration_sec
        std::vector<std::string> cols;
        size_t start = 0;
        while (start <= line.size()) {
            size_t tab = line.find('\t', start);
            if (tab == std::string::npos) {
                cols.push_back(line.substr(start));
                break;
            }
            cols.push_back(line.substr(start, tab - start));
            start = tab + 1;
        }
        if (cols.empty()) continue;
        std::string pname = trim(cols[0]);
        if (pname.empty()) continue;

        auto it = name_to_idx.find(pname);
        size_t pidx = 0;
        if (it == name_to_idx.end()) {
            pidx = playlists_.size();
            name_to_idx[pname] = pidx;
            playlists_.push_back(PhonePlaylist{ pname, {} });
        } else {
            pidx = it->second;
        }

        if (cols.size() >= 2 && is_valid_youtube_video_id(trim(cols[1]))) {
            PhoneTrack tr;
            tr.video_id = trim(cols[1]);
            tr.title = (cols.size() >= 3 && !trim(cols[2]).empty()) ? trim(cols[2]) : tr.video_id;
            tr.artist = (cols.size() >= 4) ? trim(cols[3]) : "";
            tr.duration_seconds = (cols.size() >= 5) ? std::max(0, std::atoi(cols[4].c_str())) : 0;
            tr.cover_url = "https://i.ytimg.com/vi/" + tr.video_id + "/hqdefault.jpg";

            bool dup = false;
            for (const auto& ex : playlists_[pidx].tracks) {
                if (ex.video_id == tr.video_id) { dup = true; break; }
            }
            if (!dup) playlists_[pidx].tracks.push_back(std::move(tr));
        }
    }
}

void PhoneMusic::save_playlists_locked() {
    if (playlists_path_.empty()) return;
    std::error_code ec;
    std::filesystem::create_directories(playlists_path_.parent_path(), ec);
    auto tmp = playlists_path_;
    tmp += L".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) return;
        f << "# GTA VI Phone Music Playlists (playlist\\tvideo_id\\ttitle\\tartist\\tduration_sec)\n";
        for (const auto& pl : playlists_) {
            std::string pn = clean_tsv(pl.name);
            if (pn.empty()) continue;
            if (pl.tracks.empty()) {
                f << pn << "\n";
                continue;
            }
            for (const auto& tr : pl.tracks) {
                if (!is_valid_youtube_video_id(tr.video_id)) continue;
                f << pn << '\t' << tr.video_id << '\t' << clean_tsv(tr.title)
                  << '\t' << clean_tsv(tr.artist) << '\t' << tr.duration_seconds << '\n';
            }
        }
        if (!f.good()) return;
    }
    MoveFileExW(tmp.c_str(), playlists_path_.c_str(), MOVEFILE_REPLACE_EXISTING);
}

void PhoneMusic::request_download_locked(const PhoneTrack& tr) {
    if (!is_valid_youtube_video_id(tr.video_id)) return;
    if (!cached_audio_path(tr.video_id).empty()) return;
    dl_failed_.erase(tr.video_id);
    // Preempt any in-flight yt-dlp/download for a DIFFERENT track so skipping starts the new track in <1.5s!
    if (!loading_id_.empty() && loading_id_ != tr.video_id) {
        dl_active_ok_.store(false, std::memory_order_release);
    }
    for (auto it = dl_queue_.begin(); it != dl_queue_.end(); ++it) {
        if (it->track.video_id == tr.video_id) {
            DlJob moved = std::move(*it);
            moved.high_priority = true;
            dl_queue_.erase(it);
            dl_queue_.insert(dl_queue_.begin(), std::move(moved));
            return;
        }
    }
    dl_queue_.insert(dl_queue_.begin(), DlJob{ tr, true });
}

void PhoneMusic::request_search(const std::string& query, bool albums_mode) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        search_req_query_ = trim(query);
        search_req_albums_ = albums_mode;
        search_busy_ = !search_req_query_.empty();
        search_err_.clear();
        ++search_req_seq_;
        revision_.fetch_add(1, std::memory_order_release);
    }
    search_cv_.notify_one();
}

void PhoneMusic::request_album_detail(const std::string& browse_id,
                                      const std::string& title,
                                      const std::string& artist,
                                      const std::string& cover_url) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        album_req_id_ = trim(browse_id);
        album_title_ = title;
        album_artist_ = artist;
        album_cover_ = cover_url;
        album_tracks_.clear();
        album_busy_ = !album_req_id_.empty();
        ++album_req_seq_;
        revision_.fetch_add(1, std::memory_order_release);
    }
    search_cv_.notify_one();
}

void PhoneMusic::clear_album_detail() {
    std::lock_guard<std::mutex> lk(mu_);
    album_req_id_.clear();
    album_title_.clear();
    album_artist_.clear();
    album_cover_.clear();
    album_tracks_.clear();
    album_busy_ = false;
    revision_.fetch_add(1, std::memory_order_release);
}

size_t PhoneMusic::create_playlist(const std::string& name) {
    std::string clean = clean_tsv(name);
    if (clean.empty()) return active_playlist_idx_;
    std::lock_guard<std::mutex> lk(mu_);
    for (size_t i = 0; i < playlists_.size(); ++i) {
        if (to_lower_ascii(playlists_[i].name) == to_lower_ascii(clean)) {
            active_playlist_idx_ = i;
            revision_.fetch_add(1, std::memory_order_release);
            return i;
        }
    }
    playlists_.push_back(PhonePlaylist{ clean, {} });
    active_playlist_idx_ = playlists_.size() - 1;
    save_playlists_locked();
    revision_.fetch_add(1, std::memory_order_release);
    return active_playlist_idx_;
}

void PhoneMusic::set_active_playlist(size_t idx) {
    std::lock_guard<std::mutex> lk(mu_);
    if (idx < playlists_.size()) {
        active_playlist_idx_ = idx;
        revision_.fetch_add(1, std::memory_order_release);
    }
}

bool PhoneMusic::add_track_to_playlist(size_t playlist_idx, const PhoneTrack& track) {
    if (!is_valid_youtube_video_id(track.video_id)) return false;
    bool notify_dl = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (playlists_.empty()) playlists_.push_back(PhonePlaylist{ "My Playlist", {} });
        if (playlist_idx >= playlists_.size()) playlist_idx = active_playlist_idx_;
        if (playlist_idx >= playlists_.size()) playlist_idx = 0;
        auto& pl = playlists_[playlist_idx];
        for (const auto& ex : pl.tracks) {
            if (ex.video_id == track.video_id) return false;
        }
        pl.tracks.push_back(track);
        save_playlists_locked();
        if (queue_.empty()) {
            queue_.push_back(track);
            queue_pos_ = 0;
        }
        // Background cache newly added track at back of download queue
        if (cached_audio_path(track.video_id).empty()) {
            bool dup = false;
            for (const auto& q : dl_queue_) if (q.track.video_id == track.video_id) { dup = true; break; }
            if (!dup && loading_id_ != track.video_id) {
                dl_queue_.push_back(DlJob{ track, false });
                notify_dl = true;
            }
        }
        status_note_ = "Added to " + pl.name;
        revision_.fetch_add(1, std::memory_order_release);
    }
    if (notify_dl) dl_cv_.notify_one();
    return true;
}

size_t PhoneMusic::add_tracks_to_playlist(size_t playlist_idx, const std::vector<PhoneTrack>& tracks) {
    size_t added = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (playlists_.empty()) playlists_.push_back(PhonePlaylist{ "My Playlist", {} });
        if (playlist_idx >= playlists_.size()) playlist_idx = active_playlist_idx_;
        if (playlist_idx >= playlists_.size()) playlist_idx = 0;
        auto& pl = playlists_[playlist_idx];
        for (const auto& tr : tracks) {
            if (!is_valid_youtube_video_id(tr.video_id)) continue;
            bool dup = false;
            for (const auto& ex : pl.tracks) if (ex.video_id == tr.video_id) { dup = true; break; }
            if (!dup) {
                pl.tracks.push_back(tr);
                ++added;
            }
        }
        if (added > 0) {
            save_playlists_locked();
            status_note_ = "Saved " + std::to_string(added) + " track(s) to " + pl.name;
            revision_.fetch_add(1, std::memory_order_release);
        }
    }
    return added;
}

size_t PhoneMusic::save_album_as_playlist(const std::string& album_name,
                                          const std::vector<PhoneTrack>& tracks) {
    size_t idx = create_playlist(album_name.empty() ? "Saved Album" : album_name);
    add_tracks_to_playlist(idx, tracks);
    return idx;
}

void PhoneMusic::remove_track_from_playlist(size_t playlist_idx, size_t track_idx) {
    std::lock_guard<std::mutex> lk(mu_);
    if (playlist_idx >= playlists_.size()) return;
    auto& pl = playlists_[playlist_idx];
    if (track_idx >= pl.tracks.size()) return;
    pl.tracks.erase(pl.tracks.begin() + static_cast<std::ptrdiff_t>(track_idx));
    save_playlists_locked();
    revision_.fetch_add(1, std::memory_order_release);
}

void PhoneMusic::delete_playlist(size_t playlist_idx) {
    std::lock_guard<std::mutex> lk(mu_);
    if (playlists_.size() <= 1 || playlist_idx >= playlists_.size()) return;
    playlists_.erase(playlists_.begin() + static_cast<std::ptrdiff_t>(playlist_idx));
    if (active_playlist_idx_ >= playlists_.size()) active_playlist_idx_ = playlists_.size() - 1;
    save_playlists_locked();
    revision_.fetch_add(1, std::memory_order_release);
}

void PhoneMusic::play_track_now(const PhoneTrack& track) {
    if (!is_valid_youtube_video_id(track.video_id)) return;
    PhoneCarNotifyCallback notify;
    {
        std::lock_guard<std::mutex> lk(mu_);
        size_t found_pos = SIZE_MAX;
        for (size_t i = 0; i < queue_.size(); ++i) {
            if (queue_[i].video_id == track.video_id) { found_pos = i; break; }
        }
        if (found_pos != SIZE_MAX) {
            queue_pos_ = found_pos;
        } else {
            if (queue_.empty()) {
                queue_.push_back(track);
                queue_pos_ = 0;
            } else {
                size_t ins = std::min(queue_pos_ + 1, queue_.size());
                queue_.insert(queue_.begin() + static_cast<std::ptrdiff_t>(ins), track);
                queue_pos_ = ins;
            }
        }
        playing_ = true;
        paused_ = false;
        elapsed_sec_ = 0.0;
        duration_sec_ = static_cast<double>(track.duration_seconds);
        status_note_.clear();
        ++play_gen_;
        request_download_locked(track);
        notify = on_car_notify_;
        user_play_seq_.fetch_add(1, std::memory_order_release);
        revision_.fetch_add(1, std::memory_order_release);
    }
    dl_cv_.notify_one();
    audio_cv_.notify_one();
    if (notify) notify();
}

bool PhoneMusic::enqueue_track(const PhoneTrack& track) {
    if (!is_valid_youtube_video_id(track.video_id)) return false;
    bool added = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        queue_.push_back(track);
        added = true;
        if (queue_.size() == 1) {
            queue_pos_ = 0;
            duration_sec_ = static_cast<double>(track.duration_seconds);
        }
        status_note_ = "Added to Queue: " + track.title;
        if (cached_audio_path(track.video_id).empty()) {
            bool already = false;
            for (const auto& q : dl_queue_) {
                if (q.track.video_id == track.video_id) { already = true; break; }
            }
            if (!already && loading_id_ != track.video_id) {
                dl_queue_.push_back(DlJob{ track, false });
            }
        }
        revision_.fetch_add(1, std::memory_order_release);
    }
    dl_cv_.notify_one();
    return added;
}

void PhoneMusic::remove_queue_index(size_t pos) {
    PhoneCarNotifyCallback notify;
    bool changed_active = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (pos >= queue_.size()) return;
        queue_.erase(queue_.begin() + static_cast<std::ptrdiff_t>(pos));
        if (queue_.empty()) {
            queue_pos_ = 0;
            playing_ = false;
            paused_ = false;
            elapsed_sec_ = 0.0;
            duration_sec_ = 0.0;
            ++play_gen_;
            changed_active = true;
        } else if (pos < queue_pos_) {
            --queue_pos_;
        } else if (pos == queue_pos_) {
            if (queue_pos_ >= queue_.size()) queue_pos_ = 0;
            elapsed_sec_ = 0.0;
            duration_sec_ = static_cast<double>(queue_[queue_pos_].duration_seconds);
            ++play_gen_;
            if (playing_) request_download_locked(queue_[queue_pos_]);
            changed_active = true;
        }
        if (changed_active) notify = on_car_notify_;
        revision_.fetch_add(1, std::memory_order_release);
    }
    if (changed_active) {
        dl_cv_.notify_one();
        audio_cv_.notify_one();
        if (notify) notify();
    }
}

void PhoneMusic::play_playlist(size_t playlist_idx, size_t start_pos) {
    std::vector<PhoneTrack> tracks;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (playlist_idx >= playlists_.size() || playlists_[playlist_idx].tracks.empty()) return;
        tracks = playlists_[playlist_idx].tracks;
    }
    play_tracks(tracks, start_pos);
}

void PhoneMusic::play_tracks(const std::vector<PhoneTrack>& tracks, size_t start_pos) {
    if (tracks.empty()) return;
    PhoneCarNotifyCallback notify;
    {
        std::lock_guard<std::mutex> lk(mu_);
        queue_ = tracks;
        queue_pos_ = std::min(start_pos, queue_.size() - 1);
        playing_ = true;
        paused_ = false;
        elapsed_sec_ = 0.0;
        duration_sec_ = static_cast<double>(queue_[queue_pos_].duration_seconds);
        status_note_.clear();
        ++play_gen_;
        request_download_locked(queue_[queue_pos_]);
        for (size_t ahead = 1; ahead <= 2 && ahead < queue_.size(); ++ahead) {
            const auto& next_tr = queue_[(queue_pos_ + ahead) % queue_.size()];
            if (cached_audio_path(next_tr.video_id).empty()) {
                bool already = false;
                for (const auto& q : dl_queue_) {
                    if (q.track.video_id == next_tr.video_id) { already = true; break; }
                }
                if (!already && loading_id_ != next_tr.video_id) {
                    dl_queue_.push_back(DlJob{ next_tr, false });
                }
            }
        }
        notify = on_car_notify_;
        user_play_seq_.fetch_add(1, std::memory_order_release);
        revision_.fetch_add(1, std::memory_order_release);
    }
    dl_cv_.notify_one();
    audio_cv_.notify_one();
    if (notify) notify();
}

void PhoneMusic::play_queue_index(size_t pos) {
    PhoneCarNotifyCallback notify;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (pos >= queue_.size()) return;
        queue_pos_ = pos;
        playing_ = true;
        paused_ = false;
        elapsed_sec_ = 0.0;
        duration_sec_ = static_cast<double>(queue_[queue_pos_].duration_seconds);
        status_note_.clear();
        ++play_gen_;
        request_download_locked(queue_[queue_pos_]);
        notify = on_car_notify_;
        user_play_seq_.fetch_add(1, std::memory_order_release);
        revision_.fetch_add(1, std::memory_order_release);
    }
    dl_cv_.notify_one();
    audio_cv_.notify_one();
    if (notify) notify();
}

void PhoneMusic::next_track() {
    PhoneCarNotifyCallback notify;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (queue_.empty()) return;
        queue_pos_ = (queue_pos_ + 1) % queue_.size();
        playing_ = true;
        paused_ = false;
        elapsed_sec_ = 0.0;
        duration_sec_ = static_cast<double>(queue_[queue_pos_].duration_seconds);
        status_note_.clear();
        ++play_gen_;
        request_download_locked(queue_[queue_pos_]);
        for (size_t ahead = 1; ahead <= 2 && ahead < queue_.size(); ++ahead) {
            const auto& next_tr = queue_[(queue_pos_ + ahead) % queue_.size()];
            if (cached_audio_path(next_tr.video_id).empty()) {
                bool already = false;
                for (const auto& q : dl_queue_) {
                    if (q.track.video_id == next_tr.video_id) { already = true; break; }
                }
                if (!already && loading_id_ != next_tr.video_id) {
                    dl_queue_.push_back(DlJob{ next_tr, false });
                }
            }
        }
        notify = on_car_notify_;
        revision_.fetch_add(1, std::memory_order_release);
    }
    dl_cv_.notify_one();
    audio_cv_.notify_one();
    if (notify) notify();
}

void PhoneMusic::prev_track() {
    PhoneCarNotifyCallback notify;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (queue_.empty()) return;
        if (elapsed_sec_ > 3.0) {
            elapsed_sec_ = 0.0;
        } else {
            queue_pos_ = (queue_pos_ == 0) ? (queue_.size() - 1) : (queue_pos_ - 1);
            elapsed_sec_ = 0.0;
            duration_sec_ = static_cast<double>(queue_[queue_pos_].duration_seconds);
        }
        playing_ = true;
        paused_ = false;
        status_note_.clear();
        ++play_gen_;
        request_download_locked(queue_[queue_pos_]);
        notify = on_car_notify_;
        revision_.fetch_add(1, std::memory_order_release);
    }
    dl_cv_.notify_one();
    audio_cv_.notify_one();
    if (notify) notify();
}

void PhoneMusic::toggle_pause() {
    PhoneCarNotifyCallback notify;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (queue_.empty()) return;
        if (!playing_) {
            playing_ = true;
            paused_ = false;
            request_download_locked(queue_[queue_pos_]);
            user_play_seq_.fetch_add(1, std::memory_order_release);
        } else {
            paused_ = !paused_;
            if (!paused_) {
                user_play_seq_.fetch_add(1, std::memory_order_release);
            }
        }
        notify = on_car_notify_;
        revision_.fetch_add(1, std::memory_order_release);
    }
    dl_cv_.notify_one();
    audio_cv_.notify_one();
    if (notify) notify();
}

void PhoneMusic::set_paused(bool paused) {
    PhoneCarNotifyCallback notify;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (paused_ == paused) return;
        paused_ = paused;
        notify = on_car_notify_;
        revision_.fetch_add(1, std::memory_order_release);
    }
    audio_cv_.notify_one();
    if (notify) notify();
}

void PhoneMusic::adjust_volume(float delta) {
    set_volume(volume_ + delta);
}

void PhoneMusic::set_volume(float vol) {
    PhoneCarNotifyCallback notify;
    {
        std::lock_guard<std::mutex> lk(mu_);
        volume_ = std::clamp(std::round(vol * 20.0f) / 20.0f, 0.0f, 2.0f);
        notify = on_car_notify_;
        revision_.fetch_add(1, std::memory_order_release);
    }
    if (notify) notify();
}

void PhoneMusic::set_headphones_equipped(bool equipped) {
    bool wake_audio = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (headphones_equipped_ == equipped) return;
        headphones_equipped_ = equipped;
        wake_audio = true;
        if (equipped && playing_ && !paused_ && !car_handoff_ && !queue_.empty() && queue_pos_ < queue_.size()) {
            request_download_locked(queue_[queue_pos_]);
        }
        revision_.fetch_add(1, std::memory_order_release);
    }
    if (wake_audio) {
        dl_cv_.notify_one();
        audio_cv_.notify_one();
    }
}

void PhoneMusic::set_in_vehicle(bool in_vehicle) {
    std::lock_guard<std::mutex> lk(mu_);
    if (in_vehicle_ == in_vehicle) return;
    in_vehicle_ = in_vehicle;
    revision_.fetch_add(1, std::memory_order_release);
}

void PhoneMusic::set_external_radio_active(bool active) {
    bool wake = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (external_radio_active_ == active) return;
        external_radio_active_ = active;
        if (active && !car_handoff_ && playing_ && !paused_) {
            // Another game radio station (e.g. Afrobank FM on foot) started playing -> pause Music app so they never overlap
            paused_ = true;
            wake = true;
        }
        revision_.fetch_add(1, std::memory_order_release);
    }
    if (wake) audio_cv_.notify_one();
}

void PhoneMusic::set_car_handoff(bool active, bool other_radio_took_over) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (car_handoff_ == active && !other_radio_took_over) return;
        car_handoff_ = active;
        if (active) {
            if (!queue_.empty()) {
                // Always resume cleanly when tuning back onto "Music from Phone..."
                // (even if turning the car radio off previously paused playback).
                playing_ = true;
                paused_ = false;
                if (status_note_.rfind("Added to Queue:", 0) == 0) status_note_.clear();
                request_download_locked(queue_[queue_pos_]);
            }
        } else if (other_radio_took_over && playing_) {
            // Player turned car radio off or tuned to another station -> pause so two stations never overlap
            paused_ = true;
        }
        ++play_gen_;
        revision_.fetch_add(1, std::memory_order_release);
    }
    dl_cv_.notify_one();
    audio_cv_.notify_one();
}

void PhoneMusic::update_car_progress(double elapsed_sec, double duration_sec) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!car_handoff_) return;
    if (std::isfinite(elapsed_sec) && elapsed_sec >= 0.0) elapsed_sec_ = elapsed_sec;
    if (std::isfinite(duration_sec) && duration_sec > 0.5) duration_sec_ = duration_sec;
}

void PhoneMusic::notify_car_track_finished() {
    next_track();
}

PhoneNowPlaying PhoneMusic::now_playing() const {
    std::lock_guard<std::mutex> lk(mu_);
    PhoneNowPlaying np;
    np.playing = playing_;
    np.paused = paused_;
    np.car_handoff = car_handoff_;
    np.in_vehicle = in_vehicle_;
    np.headphones_equipped = headphones_equipped_;
    np.no_headphones_blocked = (!car_handoff_ && !in_vehicle_ && !headphones_equipped_);
    np.volume = volume_;
    np.elapsed_sec = elapsed_sec_;
    np.duration_sec = duration_sec_;
    np.queue_pos = queue_pos_;
    np.queue_size = queue_.size();
    np.status_note = status_note_;
    if (!queue_.empty() && queue_pos_ < queue_.size()) {
        np.has_track = true;
        np.track = queue_[queue_pos_];
        np.cached_path = playable_audio_path(np.track.video_id, &np.is_preview);
        np.loading = (np.playing && np.cached_path.empty() && dl_failed_.count(np.track.video_id) == 0);
        if (np.loading && np.status_note.empty()) {
            np.status_note = "Loading track...";
        } else if (auto it = dl_failed_.find(np.track.video_id); it != dl_failed_.end()) {
            np.status_note = it->second;
        }
    }
    return np;
}

PhoneUiSnapshot PhoneMusic::ui_snapshot() const {
    std::lock_guard<std::mutex> lk(mu_);
    PhoneUiSnapshot snap;
    snap.now.playing = playing_;
    snap.now.paused = paused_;
    snap.now.car_handoff = car_handoff_;
    snap.now.in_vehicle = in_vehicle_;
    snap.now.headphones_equipped = headphones_equipped_;
    snap.now.no_headphones_blocked = (!car_handoff_ && !in_vehicle_ && !headphones_equipped_);
    snap.now.volume = volume_;
    snap.now.elapsed_sec = elapsed_sec_;
    snap.now.duration_sec = duration_sec_;
    snap.now.queue_pos = queue_pos_;
    snap.now.queue_size = queue_.size();
    snap.now.status_note = status_note_;
    if (!queue_.empty() && queue_pos_ < queue_.size()) {
        snap.now.has_track = true;
        snap.now.track = queue_[queue_pos_];
        snap.now.cached_path = playable_audio_path(snap.now.track.video_id, &snap.now.is_preview);
        snap.now.loading = (snap.now.playing && snap.now.cached_path.empty() &&
                            dl_failed_.count(snap.now.track.video_id) == 0);
        if (snap.now.loading && snap.now.status_note.empty()) {
            snap.now.status_note = "Loading track...";
        } else if (auto it = dl_failed_.find(snap.now.track.video_id); it != dl_failed_.end()) {
            snap.now.status_note = it->second;
        }
    }
    snap.search_busy = search_busy_;
    snap.search_albums_mode = search_req_albums_;
    snap.search_err = search_err_;
    snap.search_results = search_results_;
    snap.album_busy = album_busy_;
    snap.album_title = album_title_;
    snap.album_artist = album_artist_;
    snap.album_cover = album_cover_;
    snap.album_tracks = album_tracks_;
    snap.playlists = playlists_;
    snap.active_playlist_idx = active_playlist_idx_;
    snap.queue = queue_;
    snap.revision = revision_.load(std::memory_order_acquire);
    return snap;
}

void PhoneMusic::search_loop() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    uint64_t last_search_seq = 0;
    uint64_t last_album_seq = 0;

    while (running_.load(std::memory_order_relaxed)) {
        std::string q;
        bool albums = false;
        uint64_t sseq = 0;
        std::string bid;
        uint64_t aseq = 0;
        {
            std::unique_lock<std::mutex> lk(mu_);
            search_cv_.wait(lk, [&]() {
                return !running_.load(std::memory_order_relaxed) ||
                       search_req_seq_ != last_search_seq ||
                       album_req_seq_ != last_album_seq;
            });
            if (!running_.load(std::memory_order_relaxed)) break;
            if (album_req_seq_ != last_album_seq) {
                aseq = album_req_seq_;
                bid = album_req_id_;
                last_album_seq = aseq;
            } else {
                sseq = search_req_seq_;
                q = search_req_query_;
                albums = search_req_albums_;
                last_search_seq = sseq;
            }
        }

        if (aseq != 0 && !bid.empty()) {
            ResolvedResource res;
            std::string err;
            bool ok = resolve_ytm_album(bid, 50, res, &err);
            std::lock_guard<std::mutex> lk(mu_);
            if (album_req_seq_ == aseq) {
                album_busy_ = false;
                album_tracks_.clear();
                if (ok) {
                    if (!res.title.empty()) album_title_ = res.title;
                    if (!res.cover_url.empty()) album_cover_ = res.cover_url;
                    for (const auto& t : res.tracks) {
                        PhoneTrack pt;
                        pt.video_id = t.youtube_video_id;
                        pt.title = t.title;
                        pt.artist = t.artist;
                        pt.cover_url = t.cover_url;
                        pt.duration_seconds = t.duration_seconds;
                        album_tracks_.push_back(std::move(pt));
                    }
                } else {
                    status_note_ = err.empty() ? "Album unavailable" : err;
                }
                revision_.fetch_add(1, std::memory_order_release);
            }
        } else if (sseq != 0) {
            std::vector<YtmSearchResult> results;
            std::string err;
            bool ok = !q.empty() && search_youtube_music(q, albums, 12, results, &err);
            std::lock_guard<std::mutex> lk(mu_);
            if (search_req_seq_ == sseq) {
                search_busy_ = false;
                search_results_ = ok ? std::move(results) : std::vector<YtmSearchResult>{};
                search_err_ = ok ? "" : (err.empty() ? "No results" : err);
                // Speculatively pre-cache the #1 song result at IDLE priority while the user browses
                // so pressing Enter 3-5 seconds later plays almost instantaneously!
                if (!albums && !search_results_.empty() && dl_queue_.empty() && loading_id_.empty()) {
                    const auto& top = search_results_[0];
                    if (!top.is_album && is_valid_youtube_video_id(top.id) &&
                        cached_audio_path(top.id).empty() && dl_failed_.count(top.id) == 0) {
                        PhoneTrack pt{ top.id, top.title, top.artist, top.cover_url, top.duration_seconds };
                        dl_queue_.push_back(DlJob{ std::move(pt), false });
                        dl_cv_.notify_one();
                    }
                }
                revision_.fetch_add(1, std::memory_order_release);
            }
        }
    }
}

void PhoneMusic::evict_cache_lru() {
    std::error_code ec;
    struct Entry { std::filesystem::file_time_type mt; uint64_t sz; std::filesystem::path p; };
    std::vector<Entry> files;
    uint64_t total = 0;
    for (const auto& e : std::filesystem::directory_iterator(cache_dir_, ec)) {
        if (!e.is_regular_file(ec)) continue;
        if (!is_supported_audio_ext(e.path())) continue;
        uint64_t sz = e.file_size(ec);
        auto mt = e.last_write_time(ec);
        total += sz;
        files.push_back(Entry{ mt, sz, e.path() });
    }
    if (total <= kPhoneCacheLimitBytes) return;

    std::unordered_set<std::string> keep;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (const auto& q : queue_) keep.insert(q.video_id);
    }
    std::sort(files.begin(), files.end(), [](const Entry& a, const Entry& b) { return a.mt < b.mt; });
    for (const auto& f : files) {
        if (total <= kPhoneCacheLimitBytes) break;
        std::string stem = wide_to_utf8(f.p.stem().wstring());
        if (keep.count(stem) > 0) continue;
        if (std::filesystem::remove(f.p, ec)) {
            total -= f.sz;
        }
    }
}

void PhoneMusic::download_loop() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

    while (running_.load(std::memory_order_relaxed)) {
        DlJob djob;
        {
            std::unique_lock<std::mutex> lk(mu_);
            dl_cv_.wait(lk, [&]() {
                return !running_.load(std::memory_order_relaxed) || !dl_queue_.empty();
            });
            if (!running_.load(std::memory_order_relaxed)) break;
            djob = std::move(dl_queue_.front());
            dl_queue_.erase(dl_queue_.begin());
            loading_id_ = djob.track.video_id;
            dl_active_ok_.store(running_.load(std::memory_order_relaxed), std::memory_order_release);
        }
        const PhoneTrack& job = djob.track;

        if (!cached_audio_path(job.video_id).empty()) {
            std::lock_guard<std::mutex> lk(mu_);
            loading_id_.clear();
            audio_cv_.notify_one();
            continue;
        }

        const std::filesystem::path stem_path = cache_dir_ / utf8_to_wide(job.video_id);
        const std::filesystem::path preview_path = cache_dir_ / (utf8_to_wide(job.video_id) + L".preview.m4a");
        std::filesystem::path downloaded_path;
        std::string dl_err;
        bool preview_ready = !preview_audio_path(job.video_id).empty();

        // Stage 1 (Progressive Fast-Start): for foreground playback, grab up to 1 MiB (~60s of 128 kbps AAC)
        // directly from YouTube InnerTube IOS in C++ WinHTTP (~0.8-1.5s, zero yt-dlp/Deno spawn) so music
        // starts playing almost immediately while the full file completes in the background!
        if (djob.high_priority && !preview_ready && dl_active_ok_.load(std::memory_order_acquire)) {
            ULONGLONG tp0 = GetTickCount64();
            bool is_complete = false;
            std::string prev_err;
            if (download_youtube_preview_fast(job.video_id, preview_path, dl_active_ok_, is_complete, &prev_err)) {
                ULONGLONG ms = GetTickCount64() - tp0;
                std::error_code ec;
                uint64_t fkb = std::filesystem::file_size(preview_path, ec) / 1024;
                if (is_complete) {
                    auto final_m4a = stem_path;
                    final_m4a += L".m4a";
                    if (MoveFileExW(preview_path.c_str(), final_m4a.c_str(), MOVEFILE_REPLACE_EXISTING)) {
                        downloaded_path = final_m4a;
                        Logger::write("phone: fast-cached complete '%s' (%s, %llu KB in %llu ms)",
                                      job.title.c_str(), job.video_id.c_str(),
                                      static_cast<unsigned long long>(fkb),
                                      static_cast<unsigned long long>(ms));
                    }
                } else {
                    preview_ready = true;
                    Logger::write("phone: progressive preview ready '%s' (%s, %llu KB in %llu ms)",
                                  job.title.c_str(), job.video_id.c_str(),
                                  static_cast<unsigned long long>(fkb),
                                  static_cast<unsigned long long>(ms));
                    PhoneCarNotifyCallback notify_prev;
                    {
                        std::lock_guard<std::mutex> lk(mu_);
                        dl_failed_.erase(job.video_id);
                        notify_prev = on_car_notify_;
                        revision_.fetch_add(1, std::memory_order_release);
                    }
                    // Wake playback IMMEDIATELY before starting full-track completion!
                    audio_cv_.notify_one();
                    if (notify_prev) notify_prev();
                }
            } else if (dl_active_ok_.load(std::memory_order_acquire)) {
                Logger::write("phone: fast preview skipped for '%s' (%s): %s -> using yt-dlp",
                              job.title.c_str(), job.video_id.c_str(), prev_err.c_str());
            }
        }

        // Stage 2: download the full track in the background (while the 60s preview is already playing!)
        bool preempted = !dl_active_ok_.load(std::memory_order_acquire);
        if (downloaded_path.empty() && !preempted && running_.load(std::memory_order_relaxed)) {
            auto ytdlp = find_ytdlp_executable(configured_ytdlp_, mod_dir_);
            if (ytdlp.empty()) {
                dl_err = "yt-dlp missing (run installer)";
            } else {
                ULONGLONG t0 = GetTickCount64();
                // If preview is already playing, run full-track completion at low priority so gameplay stays 0% affected!
                bool fg_prio = djob.high_priority && !preview_ready;
                if (download_youtube_audio_ytdlp(ytdlp, job.video_id, stem_path, dl_active_ok_,
                                                 downloaded_path, &dl_err, /*high_priority=*/fg_prio)) {
                    defragment_mp4_if_needed(downloaded_path);
                    std::error_code sz_ec;
                    uint64_t fkb = std::filesystem::file_size(downloaded_path, sz_ec) / 1024;
                    Logger::write("phone: cached full '%s' (%s, %llu KB in %llu ms)",
                                  job.title.c_str(), job.video_id.c_str(),
                                  static_cast<unsigned long long>(fkb),
                                  static_cast<unsigned long long>(GetTickCount64() - t0));
                } else {
                    preempted = !dl_active_ok_.load(std::memory_order_acquire);
                    if (!preempted) {
                        Logger::write("phone: download failed for '%s' (%s): %s",
                                      job.title.c_str(), job.video_id.c_str(), dl_err.c_str());
                    }
                }
            }
        }

        // Wake audio & car radio BEFORE downloading cover art / running LRU cleanup!
        PhoneCarNotifyCallback notify;
        {
            std::lock_guard<std::mutex> lk(mu_);
            loading_id_.clear();
            if (!downloaded_path.empty()) {
                dl_failed_.erase(job.video_id);
                notify = on_car_notify_;
            } else if (!preempted && !preview_ready) {
                dl_failed_[job.video_id] = dl_err.empty() ? "Download failed" : dl_err;
            }
            revision_.fetch_add(1, std::memory_order_release);
        }
        audio_cv_.notify_one();
        if (notify) notify();

        // Sidecar cover + cache maintenance run AFTER audio is already playing
        if (!downloaded_path.empty() && running_.load(std::memory_order_relaxed)) {
            auto jpg = downloaded_path;
            jpg.replace_extension(L".jpg");
            std::error_code ec;
            if (!std::filesystem::is_regular_file(jpg, ec)) {
                std::string cov = !job.cover_url.empty()
                    ? job.cover_url
                    : ("https://i.ytimg.com/vi/" + job.video_id + "/hqdefault.jpg");
                http::download_to_file(cov, jpg, "", running_, 8000, nullptr);
            }
            // Best-effort remove temporary preview once full file is cached (if still open, audio_loop removes it)
            if (std::filesystem::is_regular_file(preview_path, ec)) {
                std::filesystem::remove(preview_path, ec);
            }
            evict_cache_lru();
        }
    }
}

void PhoneMusic::audio_loop() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

    AudioDecoder dec;
    SoftLimiter limiter;
    auto& winmm = WinmmApi::get();

    constexpr int kNumBufs = 3;
    constexpr size_t kBufFrames = 2048; // ~42.6 ms @ 48 kHz
    std::vector<float> pcm_bufs[kNumBufs];
    WAVEHDR hdrs[kNumBufs]{};
    for (int i = 0; i < kNumBufs; ++i) pcm_bufs[i].resize(kBufFrames * 2, 0.0f);

    HWAVEOUT hwo = nullptr;
    HANDLE wave_ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    auto close_wave = [&]() {
        if (!hwo) return;
        winmm.reset(hwo);
        for (int i = 0; i < kNumBufs; ++i) {
            if (hdrs[i].dwFlags & WHDR_PREPARED) {
                winmm.unprep(hwo, &hdrs[i], sizeof(WAVEHDR));
            }
            hdrs[i] = WAVEHDR{};
        }
        winmm.close(hwo);
        hwo = nullptr;
    };

    auto open_wave = [&]() -> bool {
        if (hwo) return true;
        if (!winmm.ready || !wave_ev) return false;
        WAVEFORMATEX wf{};
        wf.wFormatTag = kWaveFormatIeeeFloat;
        wf.nChannels = 2;
        wf.nSamplesPerSec = kSampleRate;
        wf.wBitsPerSample = 32;
        wf.nBlockAlign = 8;
        wf.nAvgBytesPerSec = kSampleRate * 8;
        if (winmm.open(&hwo, WAVE_MAPPER, &wf, reinterpret_cast<DWORD_PTR>(wave_ev), 0, CALLBACK_EVENT) != MMSYSERR_NOERROR) {
            hwo = nullptr;
            return false;
        }
        for (int i = 0; i < kNumBufs; ++i) {
            hdrs[i] = WAVEHDR{};
            hdrs[i].lpData = reinterpret_cast<LPSTR>(pcm_bufs[i].data());
            hdrs[i].dwBufferLength = static_cast<DWORD>(kBufFrames * 2 * sizeof(float));
            winmm.prep(hwo, &hdrs[i], sizeof(WAVEHDR));
            hdrs[i].dwFlags |= WHDR_DONE;
        }
        return true;
    };

    uint64_t local_gen = ~0ULL;
    std::string open_vid;
    bool open_is_preview = false;
    std::filesystem::path open_path;
    float track_gain = 1.0f;
    size_t fade_in_rem = 0;

    while (running_.load(std::memory_order_relaxed)) {
        std::filesystem::path track_path;
        bool track_is_preview = false;
        std::string cur_vid;
        uint64_t cur_gen = 0;
        double seek_sec = 0.0;
        float user_vol = 1.0f;

        {
            std::unique_lock<std::mutex> lk(mu_);
            bool can_play = false;
            auto check_ready = [&]() -> bool {
                if (!running_.load(std::memory_order_relaxed)) return true;
                if (!playing_ || paused_ || car_handoff_ || !headphones_equipped_ || external_radio_active_ ||
                    queue_.empty() || queue_pos_ >= queue_.size()) return false;
                return !playable_audio_path(queue_[queue_pos_].video_id).empty();
            };
            can_play = check_ready();
            if (!can_play) {
                lk.unlock();
                close_wave();
                dec.close();
                open_vid.clear();
                open_is_preview = false;
                open_path.clear();
                lk.lock();
                audio_cv_.wait(lk, check_ready);
            }
            if (!running_.load(std::memory_order_relaxed)) break;
            if (!playing_ || paused_ || car_handoff_ || !headphones_equipped_ || external_radio_active_ ||
                queue_.empty() || queue_pos_ >= queue_.size()) continue;

            cur_vid = queue_[queue_pos_].video_id;
            track_path = playable_audio_path(cur_vid, &track_is_preview);
            cur_gen = play_gen_;
            seek_sec = elapsed_sec_;
            user_vol = volume_;
        }

        if (track_path.empty()) continue;

        // Open new track (if already playing this exact track's preview, let preview finish to EOF before upgrading!)
        if (!dec.is_open() || cur_vid != open_vid || cur_gen != local_gen) {
            close_wave();
            dec.close();
            limiter.reset();
            local_gen = cur_gen;
            open_vid = cur_vid;
            open_is_preview = track_is_preview;
            open_path = track_path;
            if (!dec.open(track_path)) {
                Sleep(150);
                continue;
            }
            double dur = dec.duration_seconds();
            // Never overwrite real full-song duration with the ~60s preview's shorter duration
            if (!open_is_preview && dur > 0.5) {
                std::lock_guard<std::mutex> lk(mu_);
                if (play_gen_ == local_gen) duration_sec_ = dur;
            }
            if (seek_sec > 0.5 && (dur <= 0.0 || seek_sec < dur - 0.5)) {
                dec.seek_seconds(seek_sec);
            }
            track_gain = (!open_is_preview && normalize_lufs_ && loudness_)
                ? loudness_->get_track_gain(track_path, false, 0.0f, target_lufs_)
                : 1.0f;
            fade_in_rem = 576; // 12 ms smooth start
            if (!open_wave()) {
                Sleep(200);
                continue;
            }
        }

        // Fill any completed waveOut buffer
        bool queued_any = false;
        bool reached_eof = false;
        for (int i = 0; i < kNumBufs; ++i) {
            if (!(hdrs[i].dwFlags & WHDR_DONE)) continue;
            size_t got = dec.read_frames(pcm_bufs[i].data(), kBufFrames);
            if (got == 0) {
                reached_eof = true;
                break;
            }
            {
                std::lock_guard<std::mutex> lk(mu_);
                user_vol = volume_;
            }
            // Scale slightly to match comfortable on-foot listening level
            limiter.process(pcm_bufs[i].data(), got, track_gain * user_vol * 0.55f);
            if (fade_in_rem > 0) {
                size_t nf = std::min(got, fade_in_rem);
                for (size_t k = 0; k < nf; ++k) {
                    float env = static_cast<float>(576 - fade_in_rem + 1) / 576.0f;
                    pcm_bufs[i][k * 2 + 0] *= env;
                    pcm_bufs[i][k * 2 + 1] *= env;
                    --fade_in_rem;
                }
            }
            hdrs[i].dwBufferLength = static_cast<DWORD>(got * 2 * sizeof(float));
            hdrs[i].dwFlags &= ~WHDR_DONE;
            winmm.write(hwo, &hdrs[i], sizeof(WAVEHDR));
            queued_any = true;

            std::lock_guard<std::mutex> lk(mu_);
            if (play_gen_ == local_gen && !car_handoff_) {
                elapsed_sec_ += static_cast<double>(got) / static_cast<double>(kSampleRate);
            }
        }

        if (reached_eof) {
            // If we just reached EOF of the ~60s progressive preview, seamlessly continue from the full file!
            if (open_is_preview) {
                dec.close();
                std::error_code rm_ec;
                std::filesystem::remove(open_path, rm_ec);
                open_is_preview = false;
                open_path.clear();

                // Wait briefly if background full-track download is still wrapping up
                std::filesystem::path full_p = cached_audio_path(open_vid);
                for (int w = 0; full_p.empty() && w < 80 && running_.load(std::memory_order_relaxed); ++w) {
                    {
                        std::lock_guard<std::mutex> lk(mu_);
                        if (play_gen_ != local_gen || !playing_ || paused_ || car_handoff_) break;
                        if (dl_failed_.count(open_vid) > 0) break;
                    }
                    Sleep(100);
                    full_p = cached_audio_path(open_vid);
                }

                double resume_at = 0.0;
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    resume_at = elapsed_sec_;
                }
                if (!full_p.empty() && dec.open(full_p)) {
                    double dur = dec.duration_seconds();
                    if (dur > 0.5) {
                        std::lock_guard<std::mutex> lk(mu_);
                        if (play_gen_ == local_gen) duration_sec_ = dur;
                    }
                    if (resume_at > 0.5 && (dur <= 0.0 || resume_at < dur - 0.5)) {
                        dec.seek_seconds(resume_at);
                    }
                    track_gain = (normalize_lufs_ && loudness_)
                        ? loudness_->get_track_gain(full_p, false, 0.0f, target_lufs_)
                        : 1.0f;
                    open_path = full_p;
                    fade_in_rem = 384; // 8 ms seamless cross-boundary ramp
                    Logger::write("phone: seamlessly handed off preview -> full '%s' at %.2fs",
                                  open_vid.c_str(), resume_at);
                    continue;
                }
            }

            // Wait briefly for remaining queued buffers to drain unless interrupted
            for (int w = 0; w < 15 && running_.load(std::memory_order_relaxed); ++w) {
                bool all_done = true;
                for (int i = 0; i < kNumBufs; ++i) {
                    if (!(hdrs[i].dwFlags & WHDR_DONE)) all_done = false;
                }
                if (all_done) break;
                WaitForSingleObject(wave_ev, 25);
            }
            bool still_same = false;
            {
                std::lock_guard<std::mutex> lk(mu_);
                still_same = (play_gen_ == local_gen && playing_ && !paused_ && !car_handoff_);
            }
            if (still_same) next_track();
            continue;
        }

        if (!queued_any) {
            WaitForSingleObject(wave_ev, 30);
        }
    }

    close_wave();
    dec.close();
    if (wave_ev) CloseHandle(wave_ev);
}

} // namespace lr
