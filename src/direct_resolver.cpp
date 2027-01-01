#include "audio_decoder.hpp"
#include "common.hpp"
#include "direct_resolver.hpp"
#include "http_client.hpp"
#include "json_min.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <sstream>
#include <thread>
#include <unordered_set>

namespace lr {
namespace {

constexpr const char* kBrowserHeaders =
    "User-Agent: Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
    "(KHTML, like Gecko) Chrome/124.0.0.0 Safari/537.36\r\n"
    "Accept-Language: en-US,en;q=0.9\r\n";

void set_err(std::string* out_err, const std::string& msg) {
    if (out_err) *out_err = msg;
}

std::string strip_trailing_slash(std::string s) {
    s = trim(std::move(s));
    while (!s.empty() && s.back() == '/') s.pop_back();
    return s;
}

bool is_safe_url(const std::string& s) {
    if (s.empty() || s.size() > 2048) return false;
    for (unsigned char c : s) {
        if (c <= 0x20 || c >= 0x7F || c == '"' || c == '\'' || c == '<' || c == '>') return false;
    }
    return true;
}

std::string url_encode(const std::string& s) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() * 3);
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0xF]);
            out.push_back(kHex[c & 0xF]);
        }
    }
    return out;
}

int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

std::string url_decode(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            int hi = hex_val(s[i + 1]);
            int lo = hex_val(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(s[i] == '+' ? ' ' : s[i]);
    }
    return out;
}

struct SplitUrl {
    std::string scheme;
    std::string host;
    std::string path;
    std::string query;
};

bool split_http_url(const std::string& raw, SplitUrl& out) {
    std::string u = trim(raw);
    if (!is_safe_url(u)) return false;

    std::string lower = to_lower_ascii(u);
    size_t pos = 0;
    if (lower.rfind("https://", 0) == 0) {
        out.scheme = "https";
        pos = 8;
    } else if (lower.rfind("http://", 0) == 0) {
        out.scheme = "http";
        pos = 7;
    } else {
        return false;
    }

    size_t frag = u.find('#', pos);
    std::string no_frag = (frag == std::string::npos) ? u : u.substr(0, frag);

    size_t auth_end = no_frag.find_first_of("/?", pos);
    std::string auth = (auth_end == std::string::npos)
        ? no_frag.substr(pos)
        : no_frag.substr(pos, auth_end - pos);
    if (auth.empty() || auth.find('@') != std::string::npos) return false;

    size_t colon = auth.rfind(':');
    if (colon != std::string::npos) {
        auth = auth.substr(0, colon);
    }
    if (auth.empty()) return false;
    out.host = to_lower_ascii(auth);

    out.path.clear();
    out.query.clear();
    if (auth_end != std::string::npos) {
        size_t qpos = no_frag.find('?', auth_end);
        if (qpos == std::string::npos) {
            out.path = no_frag.substr(auth_end);
        } else {
            out.path = no_frag.substr(auth_end, qpos - auth_end);
            out.query = no_frag.substr(qpos + 1);
        }
    }
    return true;
}

std::vector<std::string> split_path_segments(const std::string& path) {
    std::vector<std::string> segs;
    size_t i = 0;
    while (i < path.size()) {
        while (i < path.size() && path[i] == '/') ++i;
        size_t start = i;
        while (i < path.size() && path[i] != '/') ++i;
        if (i > start) segs.push_back(path.substr(start, i - start));
    }
    return segs;
}

std::string get_query_param(const std::string& query, const std::string& key) {
    size_t i = 0;
    while (i < query.size()) {
        size_t amp = query.find('&', i);
        std::string pair = (amp == std::string::npos) ? query.substr(i) : query.substr(i, amp - i);
        size_t eq = pair.find('=');
        if (eq != std::string::npos) {
            if (pair.substr(0, eq) == key) {
                return url_decode(pair.substr(eq + 1));
            }
        }
        if (amp == std::string::npos) break;
        i = amp + 1;
    }
    return {};
}

bool is_all_digits(const std::string& s) {
    if (s.empty()) return false;
    for (unsigned char c : s) {
        if (!std::isdigit(c)) return false;
    }
    return true;
}

bool is_alnum_str(const std::string& s) {
    if (s.empty()) return false;
    for (unsigned char c : s) {
        if (!std::isalnum(c)) return false;
    }
    return true;
}

std::string strip_topic_suffix(std::string s) {
    s = trim(std::move(s));
    const std::string suffix = " - Topic";
    if (s.size() > suffix.size() &&
        to_lower_ascii(s.substr(s.size() - suffix.size())) == " - topic") {
        s.erase(s.size() - suffix.size());
        s = trim(std::move(s));
    }
    return s;
}

// Replace non-breaking spaces (UTF-8 C2 A0) with ASCII spaces and trim.
std::string clean_display_text(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (i + 1 < s.size() &&
            static_cast<unsigned char>(s[i]) == 0xC2 &&
            static_cast<unsigned char>(s[i + 1]) == 0xA0) {
            out.push_back(' ');
            ++i;
        } else {
            out.push_back(s[i]);
        }
    }
    return trim(std::move(out));
}

std::string json_id_as_string(const json::Value* v) {
    if (!v) return {};
    if (v->is_string()) return v->str;
    if (v->is_number()) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%.0f", v->num);
        return buf;
    }
    return {};
}

int parse_iso8601_duration(const std::string& iso) {
    if (iso.empty()) return 0;
    std::string s = to_lower_ascii(trim(iso));
    if (s.size() < 3 || s[0] != 'p') return 0;
    size_t tpos = s.find('t');
    if (tpos == std::string::npos) return 0;

    int hours = 0, mins = 0, secs = 0;
    size_t i = tpos + 1;
    while (i < s.size()) {
        size_t num_start = i;
        while (i < s.size() && (std::isdigit(static_cast<unsigned char>(s[i])) || s[i] == '.')) ++i;
        if (i == num_start || i >= s.size()) break;
        double val = std::strtod(s.substr(num_start, i - num_start).c_str(), nullptr);
        char unit = s[i++];
        if (unit == 'h') hours = static_cast<int>(val);
        else if (unit == 'm') mins = static_cast<int>(val);
        else if (unit == 's') secs = static_cast<int>(std::lround(val));
    }
    return hours * 3600 + mins * 60 + secs;
}

int parse_colon_duration(const std::string& raw) {
    std::string s = trim(raw);
    if (s.empty() || s.size() > 16) return 0;
    std::vector<int> parts;
    size_t i = 0;
    while (i < s.size()) {
        size_t colon = s.find(':', i);
        std::string seg = (colon == std::string::npos) ? s.substr(i) : s.substr(i, colon - i);
        if (!is_all_digits(seg) || seg.size() > 4) return 0;
        parts.push_back(std::atoi(seg.c_str()));
        if (colon == std::string::npos) break;
        i = colon + 1;
    }
    if (parts.size() == 2) return parts[0] * 60 + parts[1];
    if (parts.size() == 3) return parts[0] * 3600 + parts[1] * 60 + parts[2];
    return 0;
}

std::string upscale_itunes_artwork(std::string url) {
    if (url.empty()) return url;
    size_t slash = url.rfind('/');
    if (slash == std::string::npos) return url;
    std::string tail = url.substr(slash + 1);
    std::string lower_tail = to_lower_ascii(tail);
    if (lower_tail.find("100x100") != std::string::npos ||
        lower_tail.find("60x60") != std::string::npos ||
        lower_tail.find("30x30") != std::string::npos) {
        return url.substr(0, slash + 1) + "600x600bb.jpg";
    }
    return url;
}

// Find all <script ...>...</script> bodies whose opening tag contains `needle_lower` (case-insensitive).
std::vector<std::string> extract_script_bodies(const std::string& html, const std::string& needle_lower) {
    std::vector<std::string> results;
    std::string lower = to_lower_ascii(html);
    size_t pos = 0;
    while ((pos = lower.find("<script", pos)) != std::string::npos) {
        size_t tag_end = lower.find('>', pos);
        if (tag_end == std::string::npos) break;
        std::string open_tag = lower.substr(pos, tag_end - pos + 1);
        size_t close_pos = lower.find("</script>", tag_end + 1);
        if (close_pos == std::string::npos) break;

        if (open_tag.find(needle_lower) != std::string::npos) {
            results.push_back(trim(html.substr(tag_end + 1, close_pos - (tag_end + 1))));
        }
        pos = close_pos + 9;
    }
    return results;
}

std::string pick_deezer_cover(const json::Value* obj) {
    if (!obj || !obj->is_object()) return {};
    static constexpr const char* kKeys[] = {
        "cover_xl", "cover_big", "cover_medium", "cover",
        "picture_xl", "picture_big", "picture_medium", "picture"
    };
    for (const char* k : kKeys) {
        std::string u = obj->get_str(k);
        if (!u.empty()) return u;
    }
    return {};
}

bool resolve_deezer(const std::string& url,
                    int max_tracks,
                    const DirectEndpoints& ep,
                    ResolvedResource& out,
                    std::string* out_err) {
    SplitUrl su;
    if (!split_http_url(url, su)) {
        set_err(out_err, "invalid Deezer URL");
        return false;
    }
    auto segs = split_path_segments(su.path);
    std::string kind, id;
    for (size_t i = 0; i + 1 < segs.size(); ++i) {
        std::string seg = to_lower_ascii(segs[i]);
        if ((seg == "track" || seg == "album" || seg == "playlist") && is_all_digits(segs[i + 1])) {
            kind = seg;
            id = segs[i + 1];
            break;
        }
    }
    if (kind.empty() || id.empty()) {
        set_err(out_err, "unsupported Deezer URL path");
        return false;
    }

    std::string api_url = strip_trailing_slash(ep.deezer_api) + "/" + kind + "/" + id;
    auto resp = http::request("GET", api_url, "", kBrowserHeaders, 15000);
    if (!resp.ok()) {
        set_err(out_err, "Deezer API failed: " + (resp.error.empty() ? ("HTTP " + std::to_string(resp.status_code)) : resp.error));
        return false;
    }

    json::Value root;
    if (!json::parse(resp.body, root) || !root.is_object()) {
        set_err(out_err, "invalid Deezer API JSON");
        return false;
    }
    if (const auto* err_obj = root.get("error")) {
        set_err(out_err, "Deezer API error: " + err_obj->get_str("message", "unknown"));
        return false;
    }

    auto parse_track = [](const json::Value& item,
                          const std::string& fallback_artist,
                          const std::string& fallback_album,
                          const std::string& fallback_cover) -> ResolvedTrack {
        ResolvedTrack t;
        t.id = json_id_as_string(item.get("id"));
        t.title = clean_display_text(item.get_str("title", item.get_str("title_short")));
        if (const auto* art = item.get("artist"); art && art->is_object()) {
            t.artist = clean_display_text(art->get_str("name"));
        }
        if (t.artist.empty()) t.artist = fallback_artist;
        if (const auto* alb = item.get("album"); alb && alb->is_object()) {
            t.album = clean_display_text(alb->get_str("title"));
            t.cover_url = pick_deezer_cover(alb);
        }
        if (t.album.empty()) t.album = fallback_album;
        if (t.cover_url.empty()) t.cover_url = fallback_cover;
        t.duration_seconds = item.get_int("duration", 0);
        t.source_url = item.get_str("link");
        if (t.source_url.empty() && !t.id.empty()) {
            t.source_url = "https://www.deezer.com/track/" + t.id;
        }
        t.provider = "deezer";
        return t;
    };

    if (kind == "track") {
        ResolvedTrack t = parse_track(root, {}, {}, {});
        if (t.title.empty()) {
            set_err(out_err, "Deezer track missing title");
            return false;
        }
        out.title = t.title;
        out.cover_url = t.cover_url;
        out.tracks.push_back(std::move(t));
        return true;
    }

    out.title = clean_display_text(root.get_str("title"));
    out.cover_url = pick_deezer_cover(&root);
    std::string fallback_artist;
    if (const auto* art = root.get("artist"); art && art->is_object()) {
        fallback_artist = clean_display_text(art->get_str("name"));
    }
    std::string fallback_album = (kind == "album") ? out.title : std::string{};

    const json::Value* tracks_arr = nullptr;
    if (const auto* tracks_obj = root.get("tracks"); tracks_obj && tracks_obj->is_object()) {
        tracks_arr = tracks_obj->get("data");
    } else if (const auto* data_arr = root.get("data"); data_arr && data_arr->is_array()) {
        tracks_arr = data_arr;
    }
    if (!tracks_arr || !tracks_arr->is_array()) {
        set_err(out_err, "Deezer response missing tracks");
        return false;
    }

    for (const auto& item : tracks_arr->arr) {
        if (static_cast<int>(out.tracks.size()) >= max_tracks) break;
        if (!item.is_object()) continue;
        ResolvedTrack t = parse_track(item, fallback_artist, fallback_album, out.cover_url);
        if (!t.title.empty()) out.tracks.push_back(std::move(t));
    }
    if (out.tracks.empty()) {
        set_err(out_err, "Deezer resource contains no tracks");
        return false;
    }
    return true;
}

std::string extract_jsonld_artist(const json::Value* v) {
    if (!v) return {};
    if (v->is_string()) return clean_display_text(v->str);
    if (v->is_object()) return clean_display_text(v->get_str("name"));
    if (v->is_array()) {
        std::string joined;
        for (const auto& el : v->arr) {
            std::string name = extract_jsonld_artist(&el);
            if (!name.empty()) {
                if (!joined.empty()) joined += ", ";
                joined += name;
            }
        }
        return joined;
    }
    return {};
}

std::string extract_jsonld_image(const json::Value* v) {
    if (!v) return {};
    if (v->is_string()) return v->str;
    if (v->is_object()) return v->get_str("url");
    if (v->is_array() && !v->arr.empty()) return extract_jsonld_image(&v->arr[0]);
    return {};
}

bool resolve_apple_music_html(const std::string& orig_url,
                              const SplitUrl& su,
                              int max_tracks,
                              const DirectEndpoints& ep,
                              ResolvedResource& out,
                              std::string* out_err) {
    std::string fetch_url = orig_url;
    std::string web_base = strip_trailing_slash(ep.apple_music_web_base);
    if (!web_base.empty() && to_lower_ascii(web_base) != "https://music.apple.com") {
        fetch_url = web_base + su.path;
        if (!su.query.empty()) fetch_url += "?" + su.query;
    }

    auto resp = http::request("GET", fetch_url, "", kBrowserHeaders, 15000);
    if (!resp.ok()) {
        set_err(out_err, "Apple Music HTML fetch failed: " +
                (resp.error.empty() ? ("HTTP " + std::to_string(resp.status_code)) : resp.error));
        return false;
    }

    auto scripts = extract_script_bodies(resp.body, "application/ld+json");
    for (const auto& body : scripts) {
        json::Value root;
        if (!json::parse(body, root) || !root.is_object()) continue;

        std::string at_type = to_lower_ascii(root.get_str("@type"));
        const json::Value* track_node = root.get("track");
        if (!track_node) track_node = root.get("itemListElement");
        if (!track_node && at_type != "musicrecording") continue;

        if (out.title.empty()) out.title = clean_display_text(root.get_str("name"));
        if (out.cover_url.empty()) out.cover_url = upscale_itunes_artwork(extract_jsonld_image(root.get("image")));
        std::string root_artist = extract_jsonld_artist(root.get("byArtist"));

        auto add_track_obj = [&](const json::Value& item) {
            if (static_cast<int>(out.tracks.size()) >= max_tracks) return;
            const json::Value* rec = &item;
            if (const auto* inner = item.get("item"); inner && inner->is_object()) rec = inner;
            if (!rec->is_object()) return;

            ResolvedTrack t;
            t.title = clean_display_text(rec->get_str("name"));
            if (t.title.empty()) return;
            t.artist = extract_jsonld_artist(rec->get("byArtist"));
            if (t.artist.empty()) t.artist = root_artist;
            if (const auto* alb = rec->get("inAlbum")) {
                t.album = alb->is_string() ? clean_display_text(alb->str) : clean_display_text(alb->get_str("name"));
            }
            if (t.album.empty() && at_type == "musicalbum") t.album = out.title;
            t.duration_seconds = parse_iso8601_duration(rec->get_str("duration"));
            t.cover_url = upscale_itunes_artwork(extract_jsonld_image(rec->get("image")));
            if (t.cover_url.empty()) t.cover_url = out.cover_url;
            t.source_url = rec->get_str("url");
            if (!t.source_url.empty() && t.source_url[0] == '/') {
                t.source_url = "https://music.apple.com" + t.source_url;
            }
            if (t.source_url.empty()) t.source_url = orig_url;
            t.id = t.source_url;
            t.provider = "apple_music";
            out.tracks.push_back(std::move(t));
        };

        if (track_node && track_node->is_array()) {
            for (const auto& item : track_node->arr) add_track_obj(item);
        } else if (track_node && track_node->is_object()) {
            add_track_obj(*track_node);
        } else if (at_type == "musicrecording") {
            add_track_obj(root);
        }
        if (!out.tracks.empty()) return true;
    }

    set_err(out_err, "no playable tracks found in Apple Music page JSON-LD");
    return false;
}

bool resolve_apple_music(const std::string& url,
                         int max_tracks,
                         const DirectEndpoints& ep,
                         ResolvedResource& out,
                         std::string* out_err) {
    SplitUrl su;
    if (!split_http_url(url, su)) {
        set_err(out_err, "invalid Apple Music URL");
        return false;
    }

    auto segs = split_path_segments(su.path);
    std::string country = "us";
    if (!segs.empty() && segs[0].size() == 2 &&
        std::isalpha(static_cast<unsigned char>(segs[0][0])) &&
        std::isalpha(static_cast<unsigned char>(segs[0][1]))) {
        country = to_lower_ascii(segs[0]);
    }

    bool is_playlist = false;
    for (const auto& seg : segs) {
        if (to_lower_ascii(seg) == "playlist") is_playlist = true;
    }

    std::string track_param = get_query_param(su.query, "i");
    std::string lookup_id;
    if (is_all_digits(track_param)) {
        lookup_id = track_param;
    } else if (!is_playlist && !segs.empty()) {
        std::string last = segs.back();
        if (last.size() > 2 && last[0] == 'i' && last[1] == 'd' && is_all_digits(last.substr(2))) {
            lookup_id = last.substr(2);
        } else if (is_all_digits(last)) {
            lookup_id = last;
        }
    }

    std::string sep = (ep.itunes_lookup.find('?') == std::string::npos) ? "?" : "&";
    if (!lookup_id.empty()) {
        std::string lookup_url = ep.itunes_lookup + sep + "id=" + lookup_id +
                                 "&country=" + country + "&entity=song";
        auto resp = http::request("GET", lookup_url, "", kBrowserHeaders, 15000);
        if (resp.ok()) {
            json::Value root;
            if (json::parse(resp.body, root) && root.is_object()) {
                if (const auto* results = root.get("results"); results && results->is_array()) {
                    for (const auto& item : results->arr) {
                        if (!item.is_object()) continue;
                        std::string wtype = to_lower_ascii(item.get_str("wrapperType"));
                        std::string kind = to_lower_ascii(item.get_str("kind"));
                        if (wtype == "collection") {
                            if (out.title.empty()) out.title = clean_display_text(item.get_str("collectionName"));
                            if (out.cover_url.empty()) {
                                out.cover_url = upscale_itunes_artwork(item.get_str("artworkUrl100", item.get_str("artworkUrl60")));
                            }
                            continue;
                        }
                        if (wtype == "track" || kind == "song") {
                            if (static_cast<int>(out.tracks.size()) >= max_tracks) break;
                            ResolvedTrack t;
                            t.id = json_id_as_string(item.get("trackId"));
                            t.title = clean_display_text(item.get_str("trackName"));
                            t.artist = clean_display_text(item.get_str("artistName"));
                            t.album = clean_display_text(item.get_str("collectionName"));
                            double ms = item.get_num("trackTimeMillis", 0.0);
                            if (ms > 0.0) t.duration_seconds = static_cast<int>(std::lround(ms / 1000.0));
                            t.cover_url = upscale_itunes_artwork(item.get_str("artworkUrl100", item.get_str("artworkUrl60")));
                            if (t.cover_url.empty()) t.cover_url = out.cover_url;
                            t.source_url = item.get_str("trackViewUrl", url);
                            t.provider = "apple_music";
                            if (!t.title.empty()) out.tracks.push_back(std::move(t));
                        }
                    }
                    if (!out.tracks.empty()) {
                        if (out.title.empty()) out.title = out.tracks[0].title;
                        if (out.cover_url.empty()) out.cover_url = out.tracks[0].cover_url;
                        return true;
                    }
                }
            }
        }
    }

    // Playlist or iTunes lookup fallback -> Apple Music public HTML ld+json
    return resolve_apple_music_html(url, su, max_tracks, ep, out, out_err);
}

std::string pick_spotify_cover(const json::Value* entity) {
    if (!entity || !entity->is_object()) return {};

    auto best_from_array = [](const json::Value* arr) -> std::string {
        if (!arr || !arr->is_array() || arr->arr.empty()) return {};
        std::string best_url;
        int best_size = -1;
        for (const auto& img : arr->arr) {
            if (!img.is_object()) continue;
            std::string u = img.get_str("url");
            if (u.empty()) continue;
            int sz = std::max(img.get_int("maxWidth", img.get_int("width", 0)),
                              img.get_int("maxHeight", img.get_int("height", 0)));
            if (best_url.empty() || sz > best_size) {
                best_url = u;
                best_size = sz;
            }
        }
        return best_url;
    };

    if (const auto* vi = entity->get("visualIdentity"); vi && vi->is_object()) {
        std::string u = best_from_array(vi->get("image"));
        if (!u.empty()) return u;
    }
    if (const auto* ca = entity->get("coverArt"); ca && ca->is_object()) {
        std::string u = best_from_array(ca->get("sources"));
        if (!u.empty()) return u;
    }
    if (const auto* imgs = entity->get("images")) {
        std::string u = best_from_array(imgs);
        if (!u.empty()) return u;
    }
    return entity->get_str("cover_url", entity->get_str("image"));
}

std::string extract_spotify_id_from_uri(const std::string& uri) {
    size_t last_colon = uri.rfind(':');
    if (last_colon == std::string::npos || last_colon + 1 >= uri.size()) return {};
    std::string id = uri.substr(last_colon + 1);
    return is_alnum_str(id) ? id : std::string{};
}

std::string join_spotify_artists(const json::Value* arr) {
    if (!arr || !arr->is_array()) return {};
    std::string out;
    for (const auto& a : arr->arr) {
        if (!a.is_object()) continue;
        std::string name = clean_display_text(a.get_str("name"));
        if (!name.empty()) {
            if (!out.empty()) out += ", ";
            out += name;
        }
    }
    return out;
}

bool parse_spotify_target(const std::string& raw, std::string& out_kind, std::string& out_id) {
    std::string u = trim(raw);
    std::string lower = to_lower_ascii(u);
    if (lower.rfind("spotify:", 0) == 0) {
        size_t p1 = u.find(':', 8);
        if (p1 == std::string::npos) return false;
        std::string kind = to_lower_ascii(u.substr(8, p1 - 8));
        std::string id = u.substr(p1 + 1);
        size_t extra = id.find_first_of(":?#");
        if (extra != std::string::npos) id = id.substr(0, extra);
        if ((kind == "track" || kind == "album" || kind == "playlist") && is_alnum_str(id)) {
            out_kind = kind;
            out_id = id;
            return true;
        }
        return false;
    }

    SplitUrl su;
    if (!split_http_url(u, su)) return false;
    auto segs = split_path_segments(su.path);
    for (size_t i = 0; i + 1 < segs.size(); ++i) {
        std::string seg = to_lower_ascii(segs[i]);
        if ((seg == "track" || seg == "album" || seg == "playlist") && is_alnum_str(segs[i + 1])) {
            out_kind = seg;
            out_id = segs[i + 1];
            return true;
        }
    }
    return false;
}

bool resolve_spotify(const std::string& url,
                     int max_tracks,
                     const DirectEndpoints& ep,
                     ResolvedResource& out,
                     std::string* out_err) {
    std::string kind, id;
    if (!parse_spotify_target(url, kind, id)) {
        set_err(out_err, "unsupported Spotify URL/URI");
        return false;
    }

    std::string embed_url = strip_trailing_slash(ep.spotify_embed_base) + "/" + kind + "/" + id;
    auto resp = http::request("GET", embed_url, "", kBrowserHeaders, 15000);
    if (!resp.ok()) {
        set_err(out_err, "Spotify embed fetch failed: " +
                (resp.error.empty() ? ("HTTP " + std::to_string(resp.status_code)) : resp.error));
        return false;
    }

    auto scripts = extract_script_bodies(resp.body, "__next_data__");
    if (scripts.empty()) {
        set_err(out_err, "Spotify embed page missing __NEXT_DATA__");
        return false;
    }

    json::Value root;
    if (!json::parse(scripts[0], root) || !root.is_object()) {
        set_err(out_err, "failed to parse Spotify __NEXT_DATA__ JSON");
        return false;
    }

    // Locate entity at props.pageProps.state.data.entity (with graceful fallbacks).
    const json::Value* entity = nullptr;
    if (const auto* props = root.get("props")) {
        if (const auto* pp = props->get("pageProps")) {
            if (const auto* st = pp->get("state")) {
                if (const auto* data = st->get("data")) {
                    entity = data->get("entity");
                }
            }
            if (!entity) entity = pp->get("entity");
        }
    }
    if (!entity || !entity->is_object()) {
        set_err(out_err, "Spotify __NEXT_DATA__ missing entity");
        return false;
    }

    out.title = clean_display_text(entity->get_str("title", entity->get_str("name")));
    out.cover_url = pick_spotify_cover(entity);

    auto duration_ms_to_sec = [](const json::Value& obj) -> int {
        double ms = obj.get_num("duration_ms", obj.get_num("duration", 0.0));
        if (ms <= 0.0) return 0;
        if (ms >= 1000.0) return static_cast<int>(std::lround(ms / 1000.0));
        return static_cast<int>(std::lround(ms));
    };

    const json::Value* track_list = entity->get("trackList");
    if (track_list && track_list->is_array() && !track_list->arr.empty()) {
        for (const auto& item : track_list->arr) {
            if (static_cast<int>(out.tracks.size()) >= max_tracks) break;
            if (!item.is_object()) continue;
            ResolvedTrack t;
            t.title = clean_display_text(item.get_str("title", item.get_str("name")));
            if (t.title.empty()) continue;

            t.artist = clean_display_text(item.get_str("subtitle"));
            if (t.artist.empty()) t.artist = join_spotify_artists(item.get("artists"));
            t.duration_seconds = duration_ms_to_sec(item);

            std::string tid = extract_spotify_id_from_uri(item.get_str("uri"));
            if (tid.empty()) tid = item.get_str("id", item.get_str("uid"));
            t.id = tid;
            t.source_url = !tid.empty()
                ? ("https://open.spotify.com/track/" + tid)
                : ("https://open.spotify.com/" + kind + "/" + id);
            t.cover_url = pick_spotify_cover(&item);
            if (t.cover_url.empty()) t.cover_url = out.cover_url;
            if (kind == "album") t.album = out.title;
            t.provider = "spotify";
            out.tracks.push_back(std::move(t));
        }
    } else if (kind == "track" || to_lower_ascii(entity->get_str("type")) == "track") {
        ResolvedTrack t;
        t.id = entity->get_str("id", extract_spotify_id_from_uri(entity->get_str("uri")));
        if (t.id.empty()) t.id = id;
        t.title = out.title;
        t.artist = join_spotify_artists(entity->get("artists"));
        if (t.artist.empty()) t.artist = clean_display_text(entity->get_str("subtitle"));
        t.duration_seconds = duration_ms_to_sec(*entity);
        t.cover_url = out.cover_url;
        t.source_url = "https://open.spotify.com/track/" + t.id;
        t.provider = "spotify";
        if (!t.title.empty()) out.tracks.push_back(std::move(t));
    }

    if (out.tracks.empty()) {
        set_err(out_err, "Spotify embed contained no playable tracks (playlist may be Private, Liked Songs, or 'Made For You' — set it to Public)");
        return false;
    }
    return true;
}

std::atomic<bool> g_odesli_auth_blocked{false};

bool query_odesli(const std::string& url,
                  const DirectEndpoints& ep,
                  json::Value& out_root,
                  std::string* out_err) {
    const bool is_default_odesli = (ep.odesli_api.find("api.song.link") != std::string::npos);
    if (is_default_odesli && g_odesli_auth_blocked.load(std::memory_order_relaxed)) {
        set_err(out_err, "Odesli requires API key (HTTP 401)");
        return false;
    }
    std::string sep = (ep.odesli_api.find('?') == std::string::npos) ? "?" : "&";
    std::string req_url = ep.odesli_api + sep + "url=" + url_encode(url);
    auto resp = http::request("GET", req_url, "", kBrowserHeaders, 12000);
    if (!resp.ok()) {
        if (is_default_odesli && (resp.status_code == 401 || resp.status_code == 403)) {
            g_odesli_auth_blocked.store(true, std::memory_order_relaxed);
        }
        set_err(out_err, "Odesli request failed: " +
                (resp.error.empty() ? ("HTTP " + std::to_string(resp.status_code)) : resp.error));
        return false;
    }
    if (!json::parse(resp.body, out_root) || !out_root.is_object()) {
        set_err(out_err, "invalid Odesli JSON");
        return false;
    }
    return true;
}

std::string extract_odesli_platform_url(const json::Value& root, const std::string& platform_key) {
    const auto* links = root.get("linksByPlatform");
    if (!links || !links->is_object()) return {};
    const auto* plat = links->get(platform_key);
    if (!plat || !plat->is_object()) return {};
    return plat->get_str("url");
}

bool resolve_odesli_service(const std::string& url,
                            const std::string& provider_name,
                            int max_tracks,
                            const DirectEndpoints& ep,
                            ResolvedResource& out,
                            std::string* out_err) {
    json::Value root;
    if (!query_odesli(url, ep, root, out_err)) return false;

    std::string ytm_url = extract_odesli_platform_url(root, "youtubeMusic");
    if (ytm_url.empty()) ytm_url = extract_odesli_platform_url(root, "youtube");
    std::string ytm_vid = extract_youtube_video_id(ytm_url);

    // If Odesli provides a Deezer link, delegate to Deezer public API for rich metadata/duration/artwork.
    std::string deezer_url = extract_odesli_platform_url(root, "deezer");
    if (!deezer_url.empty()) {
        ResolvedResource dz;
        if (resolve_deezer(deezer_url, max_tracks, ep, dz, nullptr) && !dz.tracks.empty()) {
            out = std::move(dz);
            for (auto& t : out.tracks) {
                t.provider = provider_name;
            }
            if (out.tracks.size() == 1 && is_valid_youtube_video_id(ytm_vid)) {
                out.tracks[0].youtube_video_id = ytm_vid;
            }
            return true;
        }
    }

    // Fallback: extract metadata directly from Odesli entitiesByUniqueId.
    const json::Value* entity = nullptr;
    const auto* entities = root.get("entitiesByUniqueId");
    if (entities && entities->is_object()) {
        std::string uid = root.get_str("entityUniqueId");
        if (!uid.empty()) entity = entities->get(uid);
        if (!entity) {
            for (const auto& [k, v] : entities->obj) {
                if (v.is_object() && !v.get_str("title").empty()) {
                    entity = &v;
                    break;
                }
            }
        }
    }

    ResolvedTrack t;
    t.id = root.get_str("entityUniqueId", url);
    if (entity && entity->is_object()) {
        t.title = clean_display_text(entity->get_str("title"));
        t.artist = clean_display_text(entity->get_str("artistName"));
        t.cover_url = entity->get_str("thumbnailUrl");
    }
    t.source_url = url;
    t.youtube_video_id = ytm_vid;
    t.provider = provider_name;

    if (t.title.empty() && !is_valid_youtube_video_id(t.youtube_video_id)) {
        set_err(out_err, "Odesli returned no metadata or YouTube ID for " + provider_name + " URL");
        return false;
    }
    if (t.title.empty()) t.title = t.youtube_video_id;

    out.title = t.title;
    out.cover_url = t.cover_url;
    out.tracks.push_back(std::move(t));
    return true;
}

bool is_tidal_id(const std::string& s) {
    if (s.empty() || s.size() > 64) return false;
    for (unsigned char c : s) {
        if (!(std::isalnum(c) || c == '-')) return false;
    }
    return true;
}

bool parse_tidal_target(const std::string& url, std::string& out_plural_kind, std::string& out_id) {
    SplitUrl su;
    if (!split_http_url(url, su)) return false;
    auto segs = split_path_segments(su.path);
    for (size_t i = 0; i + 1 < segs.size(); ++i) {
        std::string seg = to_lower_ascii(segs[i]);
        if ((seg == "track" || seg == "tracks") && is_tidal_id(segs[i + 1])) {
            out_plural_kind = "tracks";
            out_id = segs[i + 1];
            return true;
        }
        if ((seg == "album" || seg == "albums") && is_tidal_id(segs[i + 1])) {
            out_plural_kind = "albums";
            out_id = segs[i + 1];
            return true;
        }
        if ((seg == "playlist" || seg == "playlists") && is_tidal_id(segs[i + 1])) {
            out_plural_kind = "playlists";
            out_id = segs[i + 1];
            return true;
        }
    }
    return false;
}

// Extract the balanced JSON object following `marker` (e.g. `window.tidalMediaSessionMetadata=`)
std::string extract_js_json_object(const std::string& html, const std::string& marker) {
    size_t pos = html.find(marker);
    if (pos == std::string::npos) return {};
    size_t brace = html.find('{', pos + marker.size());
    if (brace == std::string::npos) return {};

    int depth = 0;
    bool in_str = false;
    bool escaped = false;
    for (size_t i = brace; i < html.size(); ++i) {
        char c = html[i];
        if (in_str) {
            if (escaped) {
                escaped = false;
            } else if (c == '\\') {
                escaped = true;
            } else if (c == '"') {
                in_str = false;
            }
            continue;
        }
        if (c == '"') {
            in_str = true;
        } else if (c == '{') {
            ++depth;
        } else if (c == '}') {
            --depth;
            if (depth == 0) {
                return html.substr(brace, i - brace + 1);
            }
        }
    }
    return {};
}

std::string pick_tidal_artwork(const json::Value* art_arr) {
    if (!art_arr || !art_arr->is_array()) return {};
    std::string best_url;
    int best_w = -1;
    for (const auto& item : art_arr->arr) {
        if (!item.is_object()) continue;
        std::string src = item.get_str("src");
        if (src.empty()) continue;
        std::string sz = item.get_str("sizes");
        int w = std::atoi(sz.c_str());
        // Prefer 640x640..1080x1080 (high quality without downloading huge files)
        if (best_url.empty() ||
            (w <= 1080 && (best_w > 1080 || w > best_w))) {
            best_url = std::move(src);
            best_w = w;
        }
    }
    return best_url;
}

bool resolve_tidal_embed(const std::string& url,
                         int max_tracks,
                         const DirectEndpoints& ep,
                         ResolvedResource& out,
                         std::string* out_err) {
    std::string plural_kind, id;
    if (!parse_tidal_target(url, plural_kind, id)) {
        set_err(out_err, "unsupported Tidal URL path (expected track, album, or playlist)");
        return false;
    }

    std::string embed_url = strip_trailing_slash(ep.tidal_embed_base) + "/" + plural_kind + "/" + id;
    auto resp = http::request("GET", embed_url, "", kBrowserHeaders, 15000);
    if (!resp.ok()) {
        set_err(out_err, "Tidal embed fetch failed: " +
                (resp.error.empty() ? ("HTTP " + std::to_string(resp.status_code)) : resp.error));
        return false;
    }

    std::string meta_json = extract_js_json_object(resp.body, "tidalMediaSessionMetadata");
    if (meta_json.empty()) {
        set_err(out_err, "Tidal embed page missing tidalMediaSessionMetadata (playlist may be private)");
        return false;
    }

    json::Value root;
    if (!json::parse(meta_json, root) || !root.is_object()) {
        set_err(out_err, "failed to parse Tidal embed metadata JSON");
        return false;
    }

    for (const auto& [tid, item] : root.obj) {
        if (static_cast<int>(out.tracks.size()) >= max_tracks) break;
        if (!item.is_object()) continue;
        ResolvedTrack t;
        t.id = tid;
        t.title = clean_display_text(item.get_str("title"));
        if (t.title.empty()) continue;
        t.artist = clean_display_text(item.get_str("artist"));
        t.album = clean_display_text(item.get_str("album"));
        t.cover_url = pick_tidal_artwork(item.get("artwork"));
        t.source_url = "https://tidal.com/browse/track/" + tid;
        t.provider = "tidal";
        out.tracks.push_back(std::move(t));
    }

    if (out.tracks.empty()) {
        set_err(out_err, "Tidal embed contained no playable tracks (make sure playlist is Public)");
        return false;
    }

    if (plural_kind == "albums" && !out.tracks[0].album.empty()) {
        out.title = out.tracks[0].album;
    } else if (plural_kind == "tracks") {
        out.title = out.tracks[0].title;
    } else {
        out.title = "Tidal Playlist";
    }
    out.cover_url = out.tracks[0].cover_url;
    return true;
}

bool resolve_tidal(const std::string& url,
                   int max_tracks,
                   const DirectEndpoints& ep,
                   ResolvedResource& out,
                   std::string* out_err) {
    // Prefer Tidal's public embed player (supports playlists, albums, AND tracks with zero API keys!)
    std::string embed_err;
    if (resolve_tidal_embed(url, max_tracks, ep, out, &embed_err)) {
        return true;
    }
    // Fallback to Odesli for single tracks/albums if embed failed
    std::string odesli_err;
    if (resolve_odesli_service(url, "tidal", max_tracks, ep, out, &odesli_err)) {
        return true;
    }
    set_err(out_err, !embed_err.empty() ? embed_err : odesli_err);
    return false;
}

bool resolve_qobuz(const std::string& url,
                   int max_tracks,
                   const DirectEndpoints& ep,
                   ResolvedResource& out,
                   std::string* out_err) {
    return resolve_odesli_service(url, "qobuz", max_tracks, ep, out, out_err);
}

bool resolve_youtube(const std::string& url,
                     int max_tracks,
                     const DirectEndpoints& ep,
                     ResolvedResource& out,
                     std::string* out_err) {
    SplitUrl su;
    if (!split_http_url(url, su)) {
        set_err(out_err, "invalid YouTube URL");
        return false;
    }
    bool is_ytm = (su.host == "music.youtube.com");

    std::string vid = extract_youtube_video_id(url);
    if (!is_valid_youtube_video_id(vid)) {
        if (is_youtube_playlist_url(url)) {
            auto ytdlp = find_ytdlp_executable("", {});
            if (!ytdlp.empty()) {
                std::atomic<bool> running{true};
                return resolve_yt_playlist_ytdlp(ytdlp, url, max_tracks, running, out, out_err);
            }
            set_err(out_err, "YouTube playlist resolution requires yt-dlp.exe");
            return false;
        }
        set_err(out_err, "could not extract valid 11-char YouTube video ID");
        return false;
    }

    std::string watch_url = "https://www.youtube.com/watch?v=" + vid;
    std::string sep = (ep.yt_oembed.find('?') == std::string::npos) ? "?" : "&";
    std::string oembed_url = ep.yt_oembed + sep + "url=" + url_encode(watch_url) + "&format=json";
    auto resp = http::request("GET", oembed_url, "", kBrowserHeaders, 12000);

    ResolvedTrack t;
    t.id = vid;
    t.youtube_video_id = vid;
    t.source_url = url;
    t.provider = is_ytm ? "youtube_music" : "youtube";

    if (resp.ok()) {
        json::Value root;
        if (json::parse(resp.body, root) && root.is_object()) {
            t.title = clean_display_text(root.get_str("title"));
            t.artist = strip_topic_suffix(clean_display_text(root.get_str("author_name")));
            t.cover_url = root.get_str("thumbnail_url");
        }
    }
    if (t.title.empty()) t.title = vid;
    if (t.cover_url.empty()) t.cover_url = "https://i.ytimg.com/vi/" + vid + "/hqdefault.jpg";

    out.title = t.title;
    out.cover_url = t.cover_url;
    out.tracks.push_back(std::move(t));
    return true;
}

bool is_single_odesli_track_url(const std::string& url) {
    if (url.empty()) return false;
    std::string lower = to_lower_ascii(trim(url));
    if (lower.rfind("spotify:track:", 0) == 0) return true;

    SplitUrl su;
    if (!split_http_url(url, su)) return false;
    auto segs = split_path_segments(su.path);

    if (su.host == "open.spotify.com" || su.host == "play.spotify.com") {
        for (const auto& s : segs) {
            if (to_lower_ascii(s) == "track") return true;
        }
        return false;
    }
    if (su.host == "deezer.com" || su.host == "www.deezer.com" ||
        su.host == "tidal.com" || su.host == "www.tidal.com" || su.host == "listen.tidal.com" ||
        su.host == "open.qobuz.com" || su.host == "play.qobuz.com" ||
        su.host == "qobuz.com" || su.host == "www.qobuz.com") {
        for (const auto& s : segs) {
            if (to_lower_ascii(s) == "track") return true;
        }
        return false;
    }
    if (su.host == "music.apple.com" || su.host == "geo.music.apple.com") {
        if (is_all_digits(get_query_param(su.query, "i"))) return true;
        for (const auto& s : segs) {
            if (to_lower_ascii(s) == "song") return true;
        }
        return false;
    }
    return false;
}

std::string find_video_id_in_node(const json::Value* node, int depth = 0) {
    if (!node || depth > 12) return {};
    if (node->is_object()) {
        std::string direct = node->get_str("videoId");
        if (is_valid_youtube_video_id(direct)) return direct;
        for (const auto& [k, v] : node->obj) {
            std::string found = find_video_id_in_node(&v, depth + 1);
            if (!found.empty()) return found;
        }
    } else if (node->is_array()) {
        for (const auto& el : node->arr) {
            std::string found = find_video_id_in_node(&el, depth + 1);
            if (!found.empty()) return found;
        }
    }
    return {};
}

std::string join_runs_text(const json::Value* text_obj) {
    if (!text_obj) return {};
    if (text_obj->is_string()) return clean_display_text(text_obj->str);
    if (!text_obj->is_object()) return {};
    if (const auto* runs = text_obj->get("runs"); runs && runs->is_array()) {
        std::string out;
        for (const auto& r : runs->arr) {
            if (r.is_object()) out += r.get_str("text");
        }
        return clean_display_text(out);
    }
    return clean_display_text(text_obj->get_str("simpleText"));
}

bool is_ytm_metadata_badge(const std::string& raw) {
    std::string s = to_lower_ascii(trim(raw));
    if (s.empty()) return true;
    if (s == "song" || s == "video" || s == "single" || s == "album" ||
        s == "ep" || s == "artist" || s == "playlist" || s == "episode") {
        return true;
    }
    if (s.find(" plays") != std::string::npos || s.find(" views") != std::string::npos) {
        return true;
    }
    return false;
}

std::vector<std::string> split_ytm_metadata_segments(const std::string& combined) {
    std::vector<std::string> out;
    std::string cur;
    auto flush = [&]() {
        std::string cleaned = clean_display_text(cur);
        if (!cleaned.empty()) out.push_back(std::move(cleaned));
        cur.clear();
    };
    for (size_t i = 0; i < combined.size(); ) {
        // UTF-8 bullet U+2022 (E2 80 A2)
        if (i + 2 < combined.size() &&
            static_cast<unsigned char>(combined[i]) == 0xE2 &&
            static_cast<unsigned char>(combined[i + 1]) == 0x80 &&
            static_cast<unsigned char>(combined[i + 2]) == 0xA2) {
            flush();
            i += 3;
            continue;
        }
        // UTF-8 middle dot U+00B7 (C2 B7)
        if (i + 1 < combined.size() &&
            static_cast<unsigned char>(combined[i]) == 0xC2 &&
            static_cast<unsigned char>(combined[i + 1]) == 0xB7) {
            flush();
            i += 2;
            continue;
        }
        // Pipe separator " | "
        if (i + 2 < combined.size() && combined[i] == ' ' && combined[i + 1] == '|' && combined[i + 2] == ' ') {
            flush();
            i += 3;
            continue;
        }
        cur.push_back(combined[i++]);
    }
    flush();
    return out;
}

std::string pick_best_thumbnail(const json::Value* thumb_container) {
    if (!thumb_container || !thumb_container->is_object()) return {};
    const json::Value* thumbs = thumb_container->get("thumbnails");
    if (!thumbs) {
        if (const auto* mtr = thumb_container->get("musicThumbnailRenderer")) {
            if (const auto* inner = mtr->get("thumbnail")) {
                thumbs = inner->get("thumbnails");
            }
        }
    }
    if (!thumbs || !thumbs->is_array() || thumbs->arr.empty()) return {};
    std::string best_url;
    int best_w = -1;
    for (const auto& t : thumbs->arr) {
        if (!t.is_object()) continue;
        std::string u = t.get_str("url");
        if (u.empty()) continue;
        int w = t.get_int("width", 0);
        if (best_url.empty() || w >= best_w) {
            best_url = u;
            best_w = w;
        }
    }
    return best_url;
}

void parse_ytm_item_renderer(const json::Value& item,
                             std::vector<MatchCandidate>& out,
                             std::unordered_set<std::string>& seen_ids) {
    std::string vid;
    if (const auto* overlay = item.get("overlay")) vid = find_video_id_in_node(overlay);
    if (vid.empty()) {
        if (const auto* pid = item.get("playlistItemData")) vid = pid->get_str("videoId");
    }
    if (vid.empty()) {
        if (const auto* nav = item.get("navigationEndpoint")) vid = find_video_id_in_node(nav);
    }
    if (vid.empty()) {
        if (const auto* flex = item.get("flexColumns")) vid = find_video_id_in_node(flex);
    }
    if (vid.empty()) vid = item.get_str("videoId");
    if (!is_valid_youtube_video_id(vid) || seen_ids.count(vid) > 0) return;

    MatchCandidate cand;
    cand.video_id = vid;
    cand.cover_url = pick_best_thumbnail(item.get("thumbnail"));
    if (cand.cover_url.empty()) {
        cand.cover_url = "https://i.ytimg.com/vi/" + vid + "/hqdefault.jpg";
    }

    if (const auto* flex = item.get("flexColumns"); flex && flex->is_array()) {
        // Column 0: track title
        if (!flex->arr.empty() && flex->arr[0].is_object()) {
            const auto* col0 = flex->arr[0].get("musicResponsiveListItemFlexColumnRenderer");
            if (col0 && col0->is_object()) {
                cand.title = join_runs_text(col0->get("text"));
            }
        }
        // Column 1+: artist / metadata / duration
        for (size_t ci = 1; ci < flex->arr.size(); ++ci) {
            if (!flex->arr[ci].is_object()) continue;
            const auto* col = flex->arr[ci].get("musicResponsiveListItemFlexColumnRenderer");
            if (!col || !col->is_object()) continue;
            const auto* text_obj = col->get("text");
            if (!text_obj || !text_obj->is_object()) continue;
            std::string combined = join_runs_text(text_obj);
            auto segments = split_ytm_metadata_segments(combined);

            for (const auto& seg : segments) {
                int dur = parse_colon_duration(seg);
                if (dur > 0) {
                    if (cand.duration_seconds == 0) cand.duration_seconds = dur;
                    continue;
                }
                if (is_ytm_metadata_badge(seg)) continue;
                if (cand.artist.empty()) {
                    cand.artist = strip_topic_suffix(seg);
                    if (to_lower_ascii(seg).find("topic") != std::string::npos) {
                        cand.uploader = seg;
                    }
                }
            }
        }
    }

    // Check fixedColumns for duration if still 0.
    if (cand.duration_seconds == 0) {
        if (const auto* fixed = item.get("fixedColumns"); fixed && fixed->is_array()) {
            for (const auto& fcol : fixed->arr) {
                if (!fcol.is_object()) continue;
                const auto* fr = fcol.get("musicResponsiveListItemFixedColumnRenderer");
                if (!fr || !fr->is_object()) continue;
                int dur = parse_colon_duration(join_runs_text(fr->get("text")));
                if (dur > 0) {
                    cand.duration_seconds = dur;
                    break;
                }
            }
        }
    }

    // Optional explicit fields (helpful for compact responses/tests)
    if (cand.title.empty()) cand.title = clean_display_text(item.get_str("title"));
    if (cand.artist.empty()) cand.artist = clean_display_text(item.get_str("artist"));
    if (cand.uploader.empty()) cand.uploader = clean_display_text(item.get_str("uploader"));
    if (cand.duration_seconds == 0) {
        int d = item.get_int("duration_seconds", item.get_int("duration", 0));
        if (d > 0) cand.duration_seconds = d;
    }

    if (!cand.title.empty()) {
        seen_ids.insert(vid);
        out.push_back(std::move(cand));
    }
}

void collect_ytm_candidates(const json::Value& node,
                            std::vector<MatchCandidate>& out,
                            std::unordered_set<std::string>& seen_ids,
                            int depth = 0) {
    if (depth > 32 || out.size() >= 30) return;
    if (node.is_object()) {
        if (const auto* renderer = node.get("musicResponsiveListItemRenderer");
            renderer && renderer->is_object()) {
            parse_ytm_item_renderer(*renderer, out, seen_ids);
        }
        for (const auto& [k, v] : node.obj) {
            if (k == "musicResponsiveListItemRenderer") continue;
            collect_ytm_candidates(v, out, seen_ids, depth + 1);
        }
    } else if (node.is_array()) {
        for (const auto& el : node.arr) {
            collect_ytm_candidates(el, out, seen_ids, depth + 1);
        }
    }
}

// Quote a single Windows command-line argument per CommandLineToArgvW rules.
std::wstring quote_win_arg(const std::wstring& arg) {
    if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) {
        return arg;
    }
    std::wstring out;
    out.push_back(L'"');
    size_t backslashes = 0;
    for (wchar_t ch : arg) {
        if (ch == L'\\') {
            ++backslashes;
        } else if (ch == L'"') {
            out.append(backslashes * 2 + 1, L'\\');
            out.push_back(L'"');
            backslashes = 0;
        } else {
            out.append(backslashes, L'\\');
            out.push_back(ch);
            backslashes = 0;
        }
    }
    out.append(backslashes * 2, L'\\');
    out.push_back(L'"');
    return out;
}

std::wstring build_command_line(const std::filesystem::path& exe,
                                const std::vector<std::wstring>& args) {
    std::wstring cmd = quote_win_arg(exe.wstring());
    for (const auto& a : args) {
        cmd.push_back(L' ');
        cmd += quote_win_arg(a);
    }
    return cmd;
}

struct WinHandleGuard {
    HANDLE h = nullptr;
    explicit WinHandleGuard(HANDLE handle = nullptr) : h(handle) {}
    ~WinHandleGuard() { reset(); }
    void reset(HANDLE next = nullptr) {
        if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h);
        h = next;
    }
    WinHandleGuard(const WinHandleGuard&) = delete;
    WinHandleGuard& operator=(const WinHandleGuard&) = delete;
};

bool is_youtube_host(const std::string& host) {
    return host == "youtube.com" || host == "www.youtube.com" ||
           host == "m.youtube.com" || host == "music.youtube.com" ||
           host == "youtu.be";
}

} // namespace

bool is_valid_youtube_video_id(const std::string& id) {
    if (id.size() != 11) return false;
    for (unsigned char c : id) {
        if (!(std::isalnum(c) || c == '-' || c == '_')) return false;
    }
    return true;
}

std::string extract_youtube_video_id(const std::string& url) {
    std::string trimmed = trim(url);
    if (is_valid_youtube_video_id(trimmed)) return trimmed;

    SplitUrl su;
    if (!split_http_url(trimmed, su)) return {};

    // Check ?v=<id> on any YouTube URL
    std::string v = get_query_param(su.query, "v");
    if (is_valid_youtube_video_id(v)) return v;

    auto segs = split_path_segments(su.path);
    if (su.host == "youtu.be" && !segs.empty()) {
        if (is_valid_youtube_video_id(segs[0])) return segs[0];
    }
    if (is_youtube_host(su.host) && segs.size() >= 2) {
        std::string kind = to_lower_ascii(segs[0]);
        if ((kind == "shorts" || kind == "embed" || kind == "live" || kind == "v") &&
            is_valid_youtube_video_id(segs[1])) {
            return segs[1];
        }
    }
    return {};
}

bool is_youtube_playlist_url(const std::string& url) {
    SplitUrl su;
    if (!split_http_url(url, su)) return false;
    if (!is_youtube_host(su.host)) return false;

    std::string list_id = get_query_param(su.query, "list");
    if (!list_id.empty()) {
        for (unsigned char c : list_id) {
            if (!(std::isalnum(c) || c == '-' || c == '_')) return false;
        }
        return true;
    }
    auto segs = split_path_segments(su.path);
    return !segs.empty() && to_lower_ascii(segs[0]) == "playlist";
}

bool resolve_link_direct(const std::string& url,
                         int max_tracks,
                         ResolvedResource& out,
                         std::string* out_err,
                         const DirectEndpoints& ep) {
    out = ResolvedResource{};
    if (max_tracks <= 0) max_tracks = 50;

    std::string trimmed = trim(url);
    if (trimmed.empty()) {
        set_err(out_err, "empty URL");
        return false;
    }

    // Spotify URI (spotify:track:...)
    if (to_lower_ascii(trimmed).rfind("spotify:", 0) == 0) {
        return resolve_spotify(trimmed, max_tracks, ep, out, out_err);
    }

    SplitUrl su;
    if (!split_http_url(trimmed, su)) {
        set_err(out_err, "invalid or unsupported URL");
        return false;
    }

    // Support direct Apple Music mock URLs matching ep.apple_music_web_base
    std::string apple_base = strip_trailing_slash(ep.apple_music_web_base);
    if (!apple_base.empty() && to_lower_ascii(apple_base) != "https://music.apple.com" &&
        to_lower_ascii(trimmed).rfind(to_lower_ascii(apple_base), 0) == 0) {
        return resolve_apple_music(trimmed, max_tracks, ep, out, out_err);
    }

    if (su.host == "deezer.com" || su.host == "www.deezer.com") {
        return resolve_deezer(trimmed, max_tracks, ep, out, out_err);
    }
    if (su.host == "deezer.page.link" || su.host == "link.deezer.com") {
        auto resp = http::request("GET", trimmed, "", kBrowserHeaders, 12000);
        if (resp.ok()) {
            if (!resp.final_url.empty() &&
                to_lower_ascii(resp.final_url).find("deezer.com/") != std::string::npos) {
                return resolve_deezer(resp.final_url, max_tracks, ep, out, out_err);
            }
            size_t dz_pos = resp.body.find("deezer.com/");
            if (dz_pos != std::string::npos) {
                size_t end = resp.body.find_first_of("\"'<> \t\r\n", dz_pos);
                std::string resolved_url = "https://www." + resp.body.substr(dz_pos, end - dz_pos);
                return resolve_deezer(resolved_url, max_tracks, ep, out, out_err);
            }
        }
        set_err(out_err, "could not expand Deezer short link");
        return false;
    }
    if (su.host == "music.apple.com" || su.host == "geo.music.apple.com" || su.host == "itunes.apple.com") {
        return resolve_apple_music(trimmed, max_tracks, ep, out, out_err);
    }
    if (su.host == "open.spotify.com" || su.host == "play.spotify.com") {
        return resolve_spotify(trimmed, max_tracks, ep, out, out_err);
    }
    if (su.host == "spotify.link" || su.host == "spotify.app.link") {
        auto resp = http::request("GET", trimmed, "", kBrowserHeaders, 12000);
        if (resp.ok()) {
            if (!resp.final_url.empty() &&
                to_lower_ascii(resp.final_url).find("open.spotify.com/") != std::string::npos) {
                return resolve_spotify(resp.final_url, max_tracks, ep, out, out_err);
            }
            size_t sp_pos = resp.body.find("open.spotify.com/");
            if (sp_pos != std::string::npos) {
                size_t end = resp.body.find_first_of("\"'<> \t\r\n", sp_pos);
                std::string resolved_url = "https://" + resp.body.substr(sp_pos, end - sp_pos);
                return resolve_spotify(resolved_url, max_tracks, ep, out, out_err);
            }
        }
        set_err(out_err, "could not expand Spotify short link");
        return false;
    }
    if (su.host == "tidal.com" || su.host == "www.tidal.com" ||
        su.host == "listen.tidal.com" || su.host == "embed.tidal.com") {
        return resolve_tidal(trimmed, max_tracks, ep, out, out_err);
    }
    if (su.host == "open.qobuz.com" || su.host == "play.qobuz.com" ||
        su.host == "qobuz.com" || su.host == "www.qobuz.com") {
        return resolve_qobuz(trimmed, max_tracks, ep, out, out_err);
    }
    if (is_youtube_host(su.host)) {
        return resolve_youtube(trimmed, max_tracks, ep, out, out_err);
    }

    set_err(out_err, "unsupported streaming host: " + su.host);
    return false;
}

std::string match_youtube_video_id(const ResolvedTrack& track,
                                   const DirectEndpoints& ep,
                                   double* out_score,
                                   std::string* out_err) {
    if (out_score) *out_score = 0.0;

    // 1. Existing valid YouTube video ID.
    if (is_valid_youtube_video_id(track.youtube_video_id)) {
        if (out_score) *out_score = 100.0;
        return track.youtube_video_id;
    }

    // 2. Odesli exact lookup for single Spotify/Apple/Deezer/Tidal track URLs.
    if (is_single_odesli_track_url(track.source_url) && !ep.odesli_api.empty()) {
        json::Value odesli_root;
        if (query_odesli(track.source_url, ep, odesli_root, nullptr)) {
            std::string ytm_url = extract_odesli_platform_url(odesli_root, "youtubeMusic");
            std::string vid = extract_youtube_video_id(ytm_url);
            if (is_valid_youtube_video_id(vid)) {
                if (out_score) *out_score = 100.0;
                return vid;
            }
        }
    }

    // 3. YouTube Music InnerTube WEB_REMIX search + TrackMatcher ranking.
    if (ep.ytm_innertube.empty()) {
        set_err(out_err, "YouTube Music InnerTube endpoint unavailable");
        return {};
    }
    std::string query = track.artist.empty()
        ? trim(track.title)
        : (trim(track.artist) + " - " + trim(track.title));
    if (query.empty()) {
        set_err(out_err, "track has empty title and artist");
        return {};
    }

    std::string payload =
        "{\"context\":{\"client\":{"
        "\"clientName\":\"WEB_REMIX\","
        "\"clientVersion\":\"1.20240101.01.00\","
        "\"hl\":\"en\",\"gl\":\"US\""
        "}},\"query\":" + json::escape_string(query) +
        ",\"params\":\"EgWKAQIIAWoMEAMQBBAJEAoQBRAV\"}";

    std::string headers =
        std::string(kBrowserHeaders) +
        "Content-Type: application/json\r\n"
        "Origin: https://music.youtube.com\r\n"
        "Referer: https://music.youtube.com/\r\n"
        "X-YouTube-Client-Name: 67\r\n"
        "X-YouTube-Client-Version: 1.20240101.01.00\r\n";

    auto resp = http::request("POST", ep.ytm_innertube, payload, headers, 15000);
    if (!resp.ok()) {
        set_err(out_err, "YouTube Music search failed: " +
                (resp.error.empty() ? ("HTTP " + std::to_string(resp.status_code)) : resp.error));
        return {};
    }

    json::Value root;
    if (!json::parse(resp.body, root) || !root.is_object()) {
        set_err(out_err, "invalid YouTube Music search JSON");
        return {};
    }

    std::vector<MatchCandidate> candidates;
    std::unordered_set<std::string> seen_ids;
    collect_ytm_candidates(root, candidates, seen_ids);
    if (candidates.empty()) {
        set_err(out_err, "no YouTube Music search candidates found");
        return {};
    }

    auto ranked = rank_track_candidates(track, std::move(candidates));
    if (out_score) *out_score = ranked[0].match_score;
    if (ranked[0].match_score >= kTrackMatchThreshold &&
        is_valid_youtube_video_id(ranked[0].video_id)) {
        return ranked[0].video_id;
    }

    char buf[128];
    std::snprintf(buf, sizeof(buf), "best candidate score %.1f below threshold %.1f",
                  ranked[0].match_score, kTrackMatchThreshold);
    set_err(out_err, buf);
    return {};
}

std::filesystem::path find_ytdlp_executable(const std::string& configured_path,
                                            const std::filesystem::path& mod_dir) {
    std::error_code ec;
    std::string cfg = trim(configured_path);
    if (!cfg.empty()) {
        std::filesystem::path p(utf8_to_wide(cfg));
        if (std::filesystem::is_regular_file(p, ec)) return p;
        if (p.is_relative() && !mod_dir.empty()) {
            std::filesystem::path rel = mod_dir / p;
            if (std::filesystem::is_regular_file(rel, ec)) return rel;
        }
    }

    if (!mod_dir.empty()) {
        // Prefer unpacked one-folder build (zero %TEMP%\_MEI PyInstaller unpacking or Defender storms)
        std::filesystem::path onedir_exe = mod_dir / L"tools" / L"yt-dlp" / L"yt-dlp.exe";
        if (std::filesystem::is_regular_file(onedir_exe, ec)) return onedir_exe;

        std::filesystem::path tools_exe = mod_dir / L"tools" / L"yt-dlp.exe";
        if (std::filesystem::is_regular_file(tools_exe, ec)) return tools_exe;

        std::filesystem::path root_exe = mod_dir / L"yt-dlp.exe";
        if (std::filesystem::is_regular_file(root_exe, ec)) return root_exe;
    }

    wchar_t buf[1024]{};
    DWORD n = SearchPathW(nullptr, L"yt-dlp.exe", nullptr,
                          static_cast<DWORD>(std::size(buf)), buf, nullptr);
    if (n > 0 && n < std::size(buf)) {
        std::filesystem::path found(std::wstring(buf, n));
        if (std::filesystem::is_regular_file(found, ec)) return found;
    }
    return {};
}

std::filesystem::path find_deno_executable(const std::filesystem::path& ytdlp_exe) {
    std::error_code ec;
    if (!ytdlp_exe.empty()) {
        auto dir = ytdlp_exe.parent_path();
        if (!dir.empty()) {
            auto same = dir / L"deno.exe";
            if (std::filesystem::is_regular_file(same, ec)) return same;
            auto parent = dir.parent_path();
            if (!parent.empty()) {
                auto sibling = parent / L"deno.exe";
                if (std::filesystem::is_regular_file(sibling, ec)) return sibling;
                auto sib_sub = parent / L"deno" / L"deno.exe";
                if (std::filesystem::is_regular_file(sib_sub, ec)) return sib_sub;
            }
        }
    }
    wchar_t buf[1024]{};
    DWORD n = SearchPathW(nullptr, L"deno.exe", nullptr,
                          static_cast<DWORD>(std::size(buf)), buf, nullptr);
    if (n > 0 && n < std::size(buf)) {
        std::filesystem::path found(std::wstring(buf, n));
        if (std::filesystem::is_regular_file(found, ec)) return found;
    }
    return {};
}

namespace {

std::string find_browse_id_in_node(const json::Value* node, int depth = 0) {
    if (!node || depth > 12) return {};
    if (node->is_object()) {
        std::string direct = node->get_str("browseId");
        if (direct.rfind("MPREb_", 0) == 0 || direct.rfind("OLAK5uy_", 0) == 0) return direct;
        for (const auto& [k, v] : node->obj) {
            std::string found = find_browse_id_in_node(&v, depth + 1);
            if (!found.empty()) return found;
        }
    } else if (node->is_array()) {
        for (const auto& el : node->arr) {
            std::string found = find_browse_id_in_node(&el, depth + 1);
            if (!found.empty()) return found;
        }
    }
    return {};
}

void collect_ytm_album_results(const json::Value& node,
                               std::vector<YtmSearchResult>& out,
                               std::unordered_set<std::string>& seen_ids,
                               int limit,
                               int depth = 0) {
    if (depth > 32 || static_cast<int>(out.size()) >= limit) return;
    if (node.is_object()) {
        if (const auto* r = node.get("musicResponsiveListItemRenderer"); r && r->is_object()) {
            std::string bid = find_browse_id_in_node(r->get("navigationEndpoint"));
            if (bid.empty()) bid = find_browse_id_in_node(r);
            if (!bid.empty() && seen_ids.insert(bid).second) {
                YtmSearchResult res;
                res.is_album = true;
                res.id = bid;
                res.cover_url = pick_best_thumbnail(r->get("thumbnail"));
                if (const auto* flex = r->get("flexColumns"); flex && flex->is_array()) {
                    if (!flex->arr.empty() && flex->arr[0].is_object()) {
                        if (const auto* col0 = flex->arr[0].get("musicResponsiveListItemFlexColumnRenderer")) {
                            res.title = join_runs_text(col0->get("text"));
                        }
                    }
                    for (size_t ci = 1; ci < flex->arr.size(); ++ci) {
                        if (!flex->arr[ci].is_object()) continue;
                        const auto* col = flex->arr[ci].get("musicResponsiveListItemFlexColumnRenderer");
                        if (!col || !col->is_object()) continue;
                        auto segs = split_ytm_metadata_segments(join_runs_text(col->get("text")));
                        for (const auto& seg : segs) {
                            if (is_ytm_metadata_badge(seg)) continue;
                            if (seg.size() == 4 && is_all_digits(seg)) {
                                if (res.album.empty()) res.album = seg; // year
                                continue;
                            }
                            if (res.artist.empty()) res.artist = strip_topic_suffix(seg);
                        }
                    }
                }
                if (!res.title.empty()) {
                    out.push_back(std::move(res));
                }
            }
            return;
        }
        for (const auto& [k, v] : node.obj) {
            collect_ytm_album_results(v, out, seen_ids, limit, depth + 1);
        }
    } else if (node.is_array()) {
        for (const auto& el : node.arr) {
            collect_ytm_album_results(el, out, seen_ids, limit, depth + 1);
        }
    }
}

} // namespace

bool search_youtube_music(const std::string& query,
                          bool search_albums,
                          int limit,
                          std::vector<YtmSearchResult>& out,
                          std::string* out_err,
                          const DirectEndpoints& ep) {
    out.clear();
    std::string q = trim(query);
    if (q.empty()) {
        set_err(out_err, "empty search query");
        return false;
    }
    if (limit <= 0) limit = 12;
    if (ep.ytm_innertube.empty()) {
        set_err(out_err, "YouTube Music search endpoint unavailable");
        return false;
    }

    // Songs filter vs Albums filter on YouTube Music InnerTube WEB_REMIX
    const char* params = search_albums
        ? "EgWKAQIYAWoKEAkQBRAKEAMQBA=="
        : "EgWKAQIIAWoKEAkQBRAKEAMQBA==";

    std::string payload =
        "{\"context\":{\"client\":{"
        "\"clientName\":\"WEB_REMIX\","
        "\"clientVersion\":\"1.20261201.01.00\","
        "\"hl\":\"en\",\"gl\":\"US\""
        "}},\"query\":" + json::escape_string(q) +
        ",\"params\":\"" + std::string(params) + "\"}";

    std::string headers =
        std::string(kBrowserHeaders) +
        "Content-Type: application/json\r\n"
        "Origin: https://music.youtube.com\r\n"
        "Referer: https://music.youtube.com/\r\n"
        "X-YouTube-Client-Name: 67\r\n"
        "X-YouTube-Client-Version: 1.20261201.01.00\r\n";

    auto resp = http::request("POST", ep.ytm_innertube, payload, headers, 15000);
    if (!resp.ok()) {
        set_err(out_err, "Search failed: " +
                (resp.error.empty() ? ("HTTP " + std::to_string(resp.status_code)) : resp.error));
        return false;
    }

    json::Value root;
    if (!json::parse(resp.body, root) || !root.is_object()) {
        set_err(out_err, "invalid YouTube Music search JSON");
        return false;
    }

    if (search_albums) {
        std::unordered_set<std::string> seen;
        collect_ytm_album_results(root, out, seen, limit);
    } else {
        std::vector<MatchCandidate> cands;
        std::unordered_set<std::string> seen;
        collect_ytm_candidates(root, cands, seen);
        for (const auto& c : cands) {
            if (static_cast<int>(out.size()) >= limit) break;
            if (!is_valid_youtube_video_id(c.video_id) || c.title.empty()) continue;
            YtmSearchResult r;
            r.is_album = false;
            r.id = c.video_id;
            r.title = c.title;
            r.artist = c.artist;
            r.cover_url = c.cover_url;
            r.duration_seconds = c.duration_seconds;
            out.push_back(std::move(r));
        }
    }

    if (out.empty()) {
        set_err(out_err, search_albums ? "No albums found" : "No songs found");
        return false;
    }
    return true;
}

bool resolve_ytm_album(const std::string& browse_id,
                       int max_tracks,
                       ResolvedResource& out,
                       std::string* out_err,
                       const DirectEndpoints& ep) {
    out = ResolvedResource{};
    std::string bid = trim(browse_id);
    if (bid.empty() || ep.ytm_browse.empty()) {
        set_err(out_err, "invalid album browse ID");
        return false;
    }
    if (max_tracks <= 0) max_tracks = 50;

    std::string payload =
        "{\"context\":{\"client\":{"
        "\"clientName\":\"WEB_REMIX\","
        "\"clientVersion\":\"1.20261201.01.00\","
        "\"hl\":\"en\",\"gl\":\"US\""
        "}},\"browseId\":" + json::escape_string(bid) + "}";

    std::string headers =
        std::string(kBrowserHeaders) +
        "Content-Type: application/json\r\n"
        "Origin: https://music.youtube.com\r\n"
        "Referer: https://music.youtube.com/\r\n"
        "X-YouTube-Client-Name: 67\r\n"
        "X-YouTube-Client-Version: 1.20261201.01.00\r\n";

    auto resp = http::request("POST", ep.ytm_browse, payload, headers, 15000);
    if (!resp.ok()) {
        set_err(out_err, "Album lookup failed: " +
                (resp.error.empty() ? ("HTTP " + std::to_string(resp.status_code)) : resp.error));
        return false;
    }

    json::Value root;
    if (!json::parse(resp.body, root) || !root.is_object()) {
        set_err(out_err, "invalid album JSON");
        return false;
    }

    // Extract album header title/cover if present
    std::string album_artist;
    if (const auto* hdr = root.get("header"); hdr && hdr->is_object()) {
        const json::Value* dhr = hdr->get("musicDetailHeaderRenderer");
        if (!dhr) dhr = hdr->get("musicResponsiveHeaderRenderer");
        if (dhr && dhr->is_object()) {
            out.title = join_runs_text(dhr->get("title"));
            out.cover_url = pick_best_thumbnail(dhr->get("thumbnail"));
            auto segs = split_ytm_metadata_segments(join_runs_text(dhr->get("subtitle")));
            for (const auto& s : segs) {
                if (!is_ytm_metadata_badge(s) && !(s.size() == 4 && is_all_digits(s))) {
                    album_artist = strip_topic_suffix(s);
                    break;
                }
            }
        }
    }

    std::vector<MatchCandidate> cands;
    std::unordered_set<std::string> seen;
    collect_ytm_candidates(root, cands, seen);
    for (const auto& c : cands) {
        if (static_cast<int>(out.tracks.size()) >= max_tracks) break;
        if (!is_valid_youtube_video_id(c.video_id) || c.title.empty()) continue;
        ResolvedTrack t;
        t.id = c.video_id;
        t.youtube_video_id = c.video_id;
        t.title = c.title;
        t.artist = !c.artist.empty() ? c.artist : album_artist;
        t.album = out.title;
        t.duration_seconds = c.duration_seconds;
        t.cover_url = !out.cover_url.empty() ? out.cover_url : c.cover_url;
        t.source_url = "https://music.youtube.com/watch?v=" + c.video_id;
        t.provider = "youtube_music";
        out.tracks.push_back(std::move(t));
    }

    if (out.tracks.empty()) {
        set_err(out_err, "No tracks found in album");
        return false;
    }
    if (out.cover_url.empty()) out.cover_url = out.tracks[0].cover_url;
    return true;
}

std::unordered_map<std::string, ResolvedAudioStream>
resolve_youtube_audio_urls_batch(const std::filesystem::path& ytdlp_exe,
                                 const std::vector<std::string>& video_ids,
                                 const std::atomic<bool>& running,
                                 std::string* out_err) {
    std::unordered_map<std::string, ResolvedAudioStream> result;
    if (!running.load(std::memory_order_relaxed)) {
        set_err(out_err, "aborted");
        return result;
    }

    std::error_code ec;
    if (ytdlp_exe.empty() || !std::filesystem::is_regular_file(ytdlp_exe, ec)) {
        set_err(out_err, "yt-dlp.exe not found");
        return result;
    }

    std::vector<std::string> clean_ids;
    std::unordered_set<std::string> seen;
    clean_ids.reserve(video_ids.size());
    for (const auto& id : video_ids) {
        if (is_valid_youtube_video_id(id) && seen.insert(id).second) {
            clean_ids.push_back(id);
        }
    }
    if (clean_ids.empty()) {
        set_err(out_err, "no valid YouTube video IDs");
        return result;
    }

    auto normalize_stream_ext = [](std::string raw) -> std::string {
        raw = to_lower_ascii(trim(std::move(raw)));
        if (raw == "mp4" || raw == "m4a") return "m4a";
        if (raw == "mp3" || raw == "opus" || raw == "ogg" || raw == "flac" || raw == "wav" || raw == "aac") {
            return raw;
        }
        return {};
    };

    const auto deno_exe = find_deno_executable(ytdlp_exe);

    auto run_batch = [&](const std::vector<std::wstring>& extra_args) -> bool {
        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;

        HANDLE raw_read = nullptr;
        HANDLE raw_write = nullptr;
        if (!CreatePipe(&raw_read, &raw_write, &sa, 0)) {
            set_err(out_err, "CreatePipe failed");
            return false;
        }
        WinHandleGuard h_read(raw_read);
        WinHandleGuard h_write(raw_write);
        SetHandleInformation(h_read.h, HANDLE_FLAG_INHERIT, 0);

        std::vector<std::wstring> args = {
            L"--no-playlist",
            L"--no-warnings",
            L"--ignore-errors",
            L"--skip-download",
            L"--no-cache-dir",
            L"--quiet",
        };
        if (!deno_exe.empty()) {
            args.push_back(L"--js-runtimes");
            args.push_back(L"deno:" + deno_exe.wstring());
        }
        args.insert(args.end(), extra_args.begin(), extra_args.end());
        args.push_back(L"-f");
        args.push_back(
            L"bestaudio[abr<=160][protocol=https][ext=m4a]/bestaudio[abr<=160][protocol=https][acodec^=mp4a]/"
            L"bestaudio[abr<=160][protocol=https][ext=mp3]/bestaudio[abr<=160][protocol=https][ext=opus]/"
            L"bestaudio[protocol=https][ext=m4a]/bestaudio[protocol=https][ext=opus]");
        args.push_back(L"--print");
        args.push_back(L"%(id)s\t%(ext)s\t%(protocol)s\t%(http_headers.User-Agent)s\t%(url)s");
        for (const auto& id : clean_ids) {
            args.push_back(L"https://music.youtube.com/watch?v=" + utf8_to_wide(id));
        }

        std::wstring cmdline = build_command_line(ytdlp_exe, args);

        WinHandleGuard h_nul_in(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                            &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
        WinHandleGuard h_nul_err(CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                             &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESHOWWINDOW | STARTF_USESTDHANDLES;
        si.wShowWindow = SW_HIDE;
        si.hStdOutput = h_write.h;
        si.hStdError = (h_nul_err.h != INVALID_HANDLE_VALUE) ? h_nul_err.h : nullptr;
        si.hStdInput = (h_nul_in.h != INVALID_HANDLE_VALUE) ? h_nul_in.h : nullptr;
        PROCESS_INFORMATION pi{};

        if (!CreateProcessW(ytdlp_exe.c_str(), cmdline.data(), nullptr, nullptr, TRUE,
                            CREATE_NO_WINDOW | IDLE_PRIORITY_CLASS, nullptr, nullptr, &si, &pi)) {
            set_err(out_err, "CreateProcessW failed for yt-dlp batch (err " + std::to_string(GetLastError()) + ")");
            return false;
        }

        h_write.reset();
        h_nul_in.reset();
        h_nul_err.reset();
        WinHandleGuard h_proc(pi.hProcess);
        WinHandleGuard h_thread(pi.hThread);

        constexpr ULONGLONG kTimeoutMs = 90000;
        constexpr size_t kMaxOutputBytes = 4 * 1024 * 1024;
        ULONGLONG start_tick = GetTickCount64();
        std::string stdout_data;
        char buf[8192];

        auto drain_pipe = [&]() {
            for (;;) {
                DWORD avail = 0;
                if (!PeekNamedPipe(h_read.h, nullptr, 0, nullptr, &avail, nullptr) || avail == 0) break;
                DWORD to_read = static_cast<DWORD>(std::min<size_t>(avail, sizeof(buf)));
                DWORD got = 0;
                if (!ReadFile(h_read.h, buf, to_read, &got, nullptr) || got == 0) break;
                if (stdout_data.size() < kMaxOutputBytes) {
                    size_t keep = std::min<size_t>(got, kMaxOutputBytes - stdout_data.size());
                    stdout_data.append(buf, keep);
                }
            }
        };

        bool aborted = false;
        for (;;) {
            drain_pipe();
            DWORD wait_rc = WaitForSingleObject(h_proc.h, 50);
            if (wait_rc == WAIT_OBJECT_0) {
                drain_pipe();
                break;
            }
            if (!running.load(std::memory_order_relaxed)) {
                TerminateProcess(h_proc.h, 1);
                WaitForSingleObject(h_proc.h, 3000);
                aborted = true;
                set_err(out_err, "aborted");
                break;
            }
            if (GetTickCount64() - start_tick > kTimeoutMs) {
                TerminateProcess(h_proc.h, 1);
                WaitForSingleObject(h_proc.h, 3000);
                aborted = true;
                set_err(out_err, "yt-dlp batch URL resolution timed out");
                break;
            }
        }
        if (aborted) return false;

        std::istringstream iss(stdout_data);
        std::string line;
        while (std::getline(iss, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty()) continue;

            // Format: id \t ext \t protocol \t user_agent \t url
            size_t t1 = line.find('\t');
            if (t1 == std::string::npos) continue;
            size_t t2 = line.find('\t', t1 + 1);
            if (t2 == std::string::npos) continue;
            size_t t3 = line.find('\t', t2 + 1);
            if (t3 == std::string::npos) continue;
            size_t t4 = line.find('\t', t3 + 1);
            if (t4 == std::string::npos) continue;

            std::string vid = trim(line.substr(0, t1));
            std::string ext = normalize_stream_ext(line.substr(t1 + 1, t2 - t1 - 1));
            std::string proto = to_lower_ascii(trim(line.substr(t2 + 1, t3 - t2 - 1)));
            std::string ua = trim(line.substr(t3 + 1, t4 - t3 - 1));
            std::string stream_url = trim(line.substr(t4 + 1));

            if (!is_valid_youtube_video_id(vid) || ext.empty()) continue;
            if (proto != "https" && proto != "http") continue;
            std::string lower_url = to_lower_ascii(stream_url);
            if (lower_url.rfind("https://", 0) != 0 && lower_url.rfind("http://", 0) != 0) continue;
            if (lower_url.find(".m3u8") != std::string::npos ||
                lower_url.find(".mpd") != std::string::npos ||
                lower_url.find("/manifest/hls") != std::string::npos ||
                lower_url.find("/manifest/dash") != std::string::npos) {
                continue;
            }
            if (ua == "NA" || ua == "None") ua.clear();

            ResolvedAudioStream s;
            s.video_id = vid;
            s.ext = std::move(ext);
            s.user_agent = std::move(ua);
            s.url = std::move(stream_url);
            result[vid] = std::move(s);
        }
        return true;
    };

    if (!run_batch({})) return result;

    // Retry once with alternate YouTube player clients only if zero direct URLs were resolved
    if (result.empty() && running.load(std::memory_order_relaxed)) {
        run_batch({ L"--extractor-args", L"youtube:player_client=tv,android_vr,ios" });
    }
    return result;
}

bool download_youtube_audio_ytdlp(const std::filesystem::path& ytdlp_exe,
                                  const std::string& video_id,
                                  const std::filesystem::path& output_stem_path,
                                  const std::atomic<bool>& running,
                                  std::filesystem::path& out_downloaded_file,
                                  std::string* out_err,
                                  bool high_priority) {
    out_downloaded_file.clear();

    if (!is_valid_youtube_video_id(video_id)) {
        set_err(out_err, "invalid YouTube video ID");
        return false;
    }
    if (!running.load(std::memory_order_relaxed)) {
        set_err(out_err, "aborted");
        return false;
    }

    std::error_code ec;
    if (ytdlp_exe.empty() || !std::filesystem::is_regular_file(ytdlp_exe, ec)) {
        set_err(out_err, "yt-dlp.exe not found");
        return false;
    }

    std::wstring stem_w = output_stem_path.wstring();
    if (stem_w.empty() || stem_w.find_first_of(L"\r\n") != std::wstring::npos) {
        set_err(out_err, "invalid output path");
        return false;
    }
    if (!output_stem_path.parent_path().empty()) {
        std::filesystem::create_directories(output_stem_path.parent_path(), ec);
    }

    std::wstring out_tmpl = stem_w + L".%(ext)s";
    std::wstring target_url = L"https://music.youtube.com/watch?v=" + utf8_to_wide(video_id);

    static constexpr const wchar_t* kExts[] = {
        L".m4a", L".mp3", L".opus", L".ogg", L".flac", L".wav"
    };

    const auto deno_exe = find_deno_executable(ytdlp_exe);

    auto run_attempt = [&](const std::vector<std::wstring>& extra_args,
                           const std::wstring& fmt_spec,
                           DWORD& out_exit_code,
                           bool& out_terminated) -> bool {
        out_exit_code = 1;
        out_terminated = false;

        std::vector<std::wstring> args = {
            L"--no-playlist",
            L"--no-part",
            L"--concurrent-fragments",
            high_priority ? L"4" : L"1",
            L"--retries",
            L"2",
            L"--socket-timeout",
            L"15",
            L"--quiet",
            L"--no-warnings",
        };
        if (high_priority && !output_stem_path.parent_path().empty()) {
            // Keep yt-dlp's JS player cache on disk so subsequent tracks skip re-downloading base.js
            auto ytc = output_stem_path.parent_path() / L"ytdlp_cache";
            std::filesystem::create_directories(ytc, ec);
            args.push_back(L"--cache-dir");
            args.push_back(ytc.wstring());
        } else {
            args.push_back(L"--no-cache-dir");
        }
        if (!deno_exe.empty()) {
            args.push_back(L"--js-runtimes");
            args.push_back(L"deno:" + deno_exe.wstring());
        }
        args.insert(args.end(), extra_args.begin(), extra_args.end());
        args.push_back(L"-f");
        args.push_back(fmt_spec);
        args.push_back(L"-o");
        args.push_back(out_tmpl);
        args.push_back(target_url);

        std::wstring cmdline = build_command_line(ytdlp_exe, args);

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION pi{};

        // Interactive phone track playback uses NORMAL_PRIORITY_CLASS so GTA VI's CPU load
        // doesn't starve Python/Deno startup (drops 18s load down to ~5-6s); background sync stays IDLE.
        DWORD prio = high_priority ? NORMAL_PRIORITY_CLASS : IDLE_PRIORITY_CLASS;
        if (!CreateProcessW(ytdlp_exe.c_str(), cmdline.data(), nullptr, nullptr, FALSE,
                            CREATE_NO_WINDOW | prio, nullptr, nullptr, &si, &pi)) {
            set_err(out_err, "CreateProcessW failed for yt-dlp (err " + std::to_string(GetLastError()) + ")");
            return false;
        }

        WinHandleGuard h_proc(pi.hProcess);
        WinHandleGuard h_thread(pi.hThread);

        const ULONGLONG kTimeoutMs = high_priority ? 45000 : 180000;
        ULONGLONG start_tick = GetTickCount64();
        for (;;) {
            DWORD wait_rc = WaitForSingleObject(h_proc.h, 100);
            if (wait_rc == WAIT_OBJECT_0) break;
            if (!running.load(std::memory_order_relaxed)) {
                TerminateProcess(h_proc.h, 1);
                WaitForSingleObject(h_proc.h, 3000);
                out_terminated = true;
                set_err(out_err, "aborted");
                break;
            }
            if (GetTickCount64() - start_tick > kTimeoutMs) {
                TerminateProcess(h_proc.h, 1);
                WaitForSingleObject(h_proc.h, 3000);
                out_terminated = true;
                set_err(out_err, "yt-dlp download timed out");
                break;
            }
        }

        if (out_terminated) {
            for (const wchar_t* ext : kExts) {
                std::filesystem::path p = output_stem_path;
                p += ext;
                std::filesystem::remove(p, ec);
            }
            return false;
        }

        GetExitCodeProcess(h_proc.h, &out_exit_code);
        return true;
    };

    static const std::wstring kFmt160 =
        L"140/251/bestaudio[abr<=160][ext=m4a]/bestaudio[abr<=160][acodec^=mp4a]/"
        L"bestaudio[abr<=160][ext=mp3]/bestaudio[abr<=160][ext=opus]/"
        L"bestaudio[ext=m4a]/bestaudio[ext=opus]/bestaudio";

    DWORD exit_code = 1;
    bool terminated = false;
    // Skip HLS/DASH manifest fetches (saves ~2-3s of extra visionos/m3u8 roundtrips)
    std::vector<std::wstring> fast_args = {
        L"--extractor-args",
        L"youtube:skip=hls,dash"
    };
    if (!run_attempt(fast_args, kFmt160, exit_code, terminated)) {
        return false;
    }

    // Retry once with default/alternate clients if fast pass fails
    if (exit_code != 0 && running.load(std::memory_order_relaxed)) {
        if (!run_attempt({}, kFmt160, exit_code, terminated)) {
            return false;
        }
    }

    if (exit_code != 0) {
        set_err(out_err, "yt-dlp exited with code " + std::to_string(exit_code));
        return false;
    }

    for (const wchar_t* ext : kExts) {
        std::filesystem::path cand = output_stem_path;
        cand += ext;
        if (std::filesystem::is_regular_file(cand, ec) &&
            std::filesystem::file_size(cand, ec) > 0) {
            out_downloaded_file = std::move(cand);
            return true;
        }
    }

    set_err(out_err, "yt-dlp completed but no non-empty audio file was produced");
    return false;
}

bool resolve_yt_playlist_ytdlp(const std::filesystem::path& ytdlp_exe,
                               const std::string& playlist_url,
                               int max_tracks,
                               const std::atomic<bool>& running,
                               ResolvedResource& out,
                               std::string* out_err) {
    out = ResolvedResource{};
    if (max_tracks <= 0) max_tracks = 50;

    std::string trimmed = trim(playlist_url);
    SplitUrl su;
    if (!split_http_url(trimmed, su) || !is_youtube_host(su.host)) {
        set_err(out_err, "invalid YouTube playlist URL");
        return false;
    }
    if (!running.load(std::memory_order_relaxed)) {
        set_err(out_err, "aborted");
        return false;
    }

    std::error_code ec;
    if (ytdlp_exe.empty() || !std::filesystem::is_regular_file(ytdlp_exe, ec)) {
        set_err(out_err, "yt-dlp.exe not found");
        return false;
    }

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE raw_read = nullptr;
    HANDLE raw_write = nullptr;
    if (!CreatePipe(&raw_read, &raw_write, &sa, 0)) {
        set_err(out_err, "CreatePipe failed");
        return false;
    }
    WinHandleGuard h_read(raw_read);
    WinHandleGuard h_write(raw_write);
    SetHandleInformation(h_read.h, HANDLE_FLAG_INHERIT, 0);

    std::vector<std::wstring> args = {
        L"--flat-playlist",
        L"--dump-single-json",
        L"--no-warnings",
        L"--quiet",
        L"--playlist-end",
        std::to_wstring(max_tracks),
        utf8_to_wide(trimmed)
    };
    std::wstring cmdline = build_command_line(ytdlp_exe, args);

    WinHandleGuard h_nul_in(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                        &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    WinHandleGuard h_nul_err(CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                         &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW | STARTF_USESTDHANDLES;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = h_write.h;
    si.hStdError = (h_nul_err.h != INVALID_HANDLE_VALUE) ? h_nul_err.h : nullptr;
    si.hStdInput = (h_nul_in.h != INVALID_HANDLE_VALUE) ? h_nul_in.h : nullptr;
    PROCESS_INFORMATION pi{};

    if (!CreateProcessW(ytdlp_exe.c_str(), cmdline.data(), nullptr, nullptr, TRUE,
                        CREATE_NO_WINDOW | IDLE_PRIORITY_CLASS, nullptr, nullptr, &si, &pi)) {
        set_err(out_err, "CreateProcessW failed for yt-dlp playlist (err " + std::to_string(GetLastError()) + ")");
        return false;
    }

    // Close parent's pipe write and NUL handles immediately so child EOF is observed cleanly.
    h_write.reset();
    h_nul_in.reset();
    h_nul_err.reset();
    WinHandleGuard h_proc(pi.hProcess);
    WinHandleGuard h_thread(pi.hThread);

    constexpr ULONGLONG kTimeoutMs = 60000;
    constexpr size_t kMaxOutputBytes = 16 * 1024 * 1024;
    ULONGLONG start_tick = GetTickCount64();
    std::string stdout_data;
    char buf[8192];

    auto drain_pipe = [&]() {
        for (;;) {
            DWORD avail = 0;
            if (!PeekNamedPipe(h_read.h, nullptr, 0, nullptr, &avail, nullptr) || avail == 0) {
                break;
            }
            DWORD to_read = static_cast<DWORD>(std::min<size_t>(avail, sizeof(buf)));
            DWORD got = 0;
            if (!ReadFile(h_read.h, buf, to_read, &got, nullptr) || got == 0) break;
            if (stdout_data.size() < kMaxOutputBytes) {
                size_t keep = std::min<size_t>(got, kMaxOutputBytes - stdout_data.size());
                stdout_data.append(buf, keep);
            }
        }
    };

    bool aborted = false;
    for (;;) {
        drain_pipe();
        DWORD wait_rc = WaitForSingleObject(h_proc.h, 50);
        if (wait_rc == WAIT_OBJECT_0) {
            drain_pipe();
            break;
        }
        if (!running.load(std::memory_order_relaxed)) {
            TerminateProcess(h_proc.h, 1);
            WaitForSingleObject(h_proc.h, 3000);
            aborted = true;
            set_err(out_err, "aborted");
            break;
        }
        if (GetTickCount64() - start_tick > kTimeoutMs) {
            TerminateProcess(h_proc.h, 1);
            WaitForSingleObject(h_proc.h, 3000);
            aborted = true;
            set_err(out_err, "yt-dlp playlist resolution timed out");
            break;
        }
    }
    if (aborted) return false;

    DWORD exit_code = 1;
    GetExitCodeProcess(h_proc.h, &exit_code);
    if (exit_code != 0) {
        set_err(out_err, "yt-dlp playlist exited with code " + std::to_string(exit_code));
        return false;
    }

    json::Value root;
    if (!json::parse(trim(stdout_data), root) || !root.is_object()) {
        set_err(out_err, "failed to parse yt-dlp playlist JSON");
        return false;
    }

    bool is_ytm = (su.host == "music.youtube.com");
    out.title = clean_display_text(root.get_str("title"));
    out.cover_url = pick_best_thumbnail(&root);

    const auto* entries = root.get("entries");
    if (!entries || !entries->is_array()) {
        // Single video fallback if yt-dlp returned a single video object
        std::string vid = root.get_str("id");
        if (is_valid_youtube_video_id(vid)) {
            ResolvedTrack t;
            t.id = vid;
            t.youtube_video_id = vid;
            t.title = clean_display_text(root.get_str("title", vid));
            t.artist = strip_topic_suffix(clean_display_text(
                root.get_str("artist", root.get_str("uploader", root.get_str("channel")))));
            t.duration_seconds = static_cast<int>(std::lround(root.get_num("duration", 0.0)));
            t.cover_url = pick_best_thumbnail(&root);
            if (t.cover_url.empty()) t.cover_url = "https://i.ytimg.com/vi/" + vid + "/hqdefault.jpg";
            t.source_url = "https://music.youtube.com/watch?v=" + vid;
            t.provider = is_ytm ? "youtube_music" : "youtube";
            out.tracks.push_back(std::move(t));
            return true;
        }
        set_err(out_err, "yt-dlp playlist JSON missing entries");
        return false;
    }

    for (const auto& entry : entries->arr) {
        if (static_cast<int>(out.tracks.size()) >= max_tracks) break;
        if (!entry.is_object()) continue;

        std::string vid = entry.get_str("id");
        if (!is_valid_youtube_video_id(vid)) {
            vid = extract_youtube_video_id(entry.get_str("url"));
        }
        if (!is_valid_youtube_video_id(vid)) continue;

        std::string title = clean_display_text(entry.get_str("title"));
        std::string lower_title = to_lower_ascii(title);
        if (lower_title == "[deleted video]" || lower_title == "[private video]") continue;
        if (title.empty()) title = vid;

        ResolvedTrack t;
        t.id = vid;
        t.youtube_video_id = vid;
        t.title = std::move(title);
        t.artist = strip_topic_suffix(clean_display_text(
            entry.get_str("artist", entry.get_str("uploader", entry.get_str("channel")))));
        t.duration_seconds = static_cast<int>(std::lround(entry.get_num("duration", 0.0)));
        t.cover_url = pick_best_thumbnail(&entry);
        if (t.cover_url.empty()) t.cover_url = "https://i.ytimg.com/vi/" + vid + "/hqdefault.jpg";
        t.source_url = "https://music.youtube.com/watch?v=" + vid;
        t.provider = is_ytm ? "youtube_music" : "youtube";
        out.tracks.push_back(std::move(t));
    }

    if (out.cover_url.empty() && !out.tracks.empty()) {
        out.cover_url = out.tracks[0].cover_url;
    }
    if (out.tracks.empty()) {
        set_err(out_err, "YouTube playlist contained no playable videos");
        return false;
    }
    return true;
}

namespace {

std::string extract_http_origin(const std::string& raw) {
    std::string u = trim(raw);
    if (!is_safe_url(u)) return {};
    std::string lower = to_lower_ascii(u);
    size_t pos = 0;
    if (lower.rfind("https://", 0) == 0) pos = 8;
    else if (lower.rfind("http://", 0) == 0) pos = 7;
    else return {};

    size_t end = u.find_first_of("/?#", pos);
    std::string auth = (end == std::string::npos) ? u.substr(pos) : u.substr(pos, end - pos);
    if (auth.empty() || auth.find('@') != std::string::npos) return {};
    return u.substr(0, pos) + auth;
}

std::string get_query_param_ci(const std::string& query, const std::string& key_lower) {
    size_t i = 0;
    while (i < query.size()) {
        size_t amp = query.find('&', i);
        std::string pair = (amp == std::string::npos) ? query.substr(i) : query.substr(i, amp - i);
        size_t eq = pair.find('=');
        if (eq != std::string::npos) {
            if (to_lower_ascii(pair.substr(0, eq)) == key_lower) {
                return url_decode(pair.substr(eq + 1));
            }
        }
        if (amp == std::string::npos) break;
        i = amp + 1;
    }
    return {};
}

std::string normalize_plex_audio_ext(const std::string& container,
                                     const std::string& file_path,
                                     const std::string& part_key) {
    auto map_ext = [](std::string s) -> std::string {
        s = to_lower_ascii(trim(std::move(s)));
        if (!s.empty() && s[0] == '.') s.erase(0, 1);
        if (s == "mp4" || s == "m4a" || s == "alac") return "m4a";
        if (s == "mpeg" || s == "mp3") return "mp3";
        if (s == "flac" || s == "ogg" || s == "opus" || s == "wav" || s == "aac" || s == "wma") {
            return s;
        }
        return {};
    };

    if (std::string e = map_ext(container); !e.empty()) return e;
    for (const std::string* src : { &file_path, &part_key }) {
        if (!src || src->empty()) continue;
        size_t q = src->find('?');
        std::string clean = (q == std::string::npos) ? *src : src->substr(0, q);
        size_t dot = clean.rfind('.');
        size_t slash = clean.find_last_of("/\\");
        if (dot != std::string::npos && (slash == std::string::npos || dot > slash)) {
            if (std::string e = map_ext(clean.substr(dot + 1)); !e.empty()) return e;
        }
    }
    return "mp3";
}

std::string join_plex_url(const std::string& base_url, const std::string& rel_or_abs) {
    std::string s = trim(rel_or_abs);
    if (s.empty()) return {};
    std::string lower = to_lower_ascii(s);
    if (lower.rfind("http://", 0) == 0 || lower.rfind("https://", 0) == 0) return s;
    if (s[0] == '/') return base_url + s;
    return base_url + "/" + s;
}

bool parse_plex_api_target(const std::string& path,
                           std::string& out_api_path,
                           std::string& out_rating_key,
                           bool& out_check_type) {
    auto segs = split_path_segments(path);
    for (size_t i = 0; i + 1 < segs.size(); ++i) {
        std::string seg = to_lower_ascii(segs[i]);
        if (seg == "playlists" && is_all_digits(segs[i + 1])) {
            out_rating_key = segs[i + 1];
            out_api_path = "/playlists/" + out_rating_key + "/items";
            out_check_type = false;
            return true;
        }
        if (seg == "library" && i + 2 < segs.size() &&
            to_lower_ascii(segs[i + 1]) == "metadata" && is_all_digits(segs[i + 2])) {
            out_rating_key = segs[i + 2];
            if (i + 3 < segs.size()) {
                std::string sub = to_lower_ascii(segs[i + 3]);
                if (sub == "children" || sub == "allleaves") {
                    out_api_path = "/library/metadata/" + out_rating_key + "/" +
                                   (sub == "allleaves" ? "allLeaves" : "children");
                    out_check_type = false;
                    return true;
                }
            }
            out_api_path = "/library/metadata/" + out_rating_key;
            out_check_type = true;
            return true;
        }
    }
    return false;
}

} // namespace

bool resolve_plex_direct(const std::string& url,
                         const std::string& configured_plex_url,
                         const std::string& configured_plex_token,
                         int max_tracks,
                         ResolvedResource& out,
                         std::string* out_err,
                         std::string* out_effective_token) {
    out = ResolvedResource{};
    if (out_effective_token) out_effective_token->clear();
    if (max_tracks <= 0) max_tracks = 50;

    std::string trimmed = trim(url);
    if (!is_safe_url(trimmed)) {
        set_err(out_err, "invalid Plex URL");
        return false;
    }

    // Separate optional #fragment (used by Plex Web URLs like #!/server/.../details?key=...)
    size_t hash_pos = trimmed.find('#');
    std::string before_hash = (hash_pos == std::string::npos) ? trimmed : trimmed.substr(0, hash_pos);
    std::string frag = (hash_pos == std::string::npos) ? std::string{} : trimmed.substr(hash_pos + 1);

    std::string main_query;
    if (size_t q = before_hash.find('?'); q != std::string::npos) {
        main_query = before_hash.substr(q + 1);
    }
    std::string frag_query;
    if (size_t q = frag.find('?'); q != std::string::npos) {
        frag_query = frag.substr(q + 1);
    }

    std::string token = get_query_param_ci(main_query, "x-plex-token");
    if (token.empty()) token = get_query_param_ci(frag_query, "x-plex-token");
    if (token.empty()) token = trim(configured_plex_token);
    if (out_effective_token) *out_effective_token = token;

    std::string base_url;
    std::string api_path;
    std::string rating_key;
    bool check_type = false;

    std::string lower = to_lower_ascii(trimmed);
    if (lower.rfind("plex://", 0) == 0) {
        base_url = strip_trailing_slash(configured_plex_url);
        if (base_url.empty()) {
            set_err(out_err, "plex:// links require [streaming] plex_url in local_radio.ini");
            return false;
        }
        std::string rest = before_hash.substr(7);
        if (size_t q = rest.find('?'); q != std::string::npos) rest.resize(q);
        auto segs = split_path_segments(rest);
        if (segs.size() < 2 || !is_all_digits(segs[1])) {
            set_err(out_err, "expected plex://playlist|album|track|artist/<id>");
            return false;
        }
        std::string kind = to_lower_ascii(segs[0]);
        rating_key = segs[1];
        if (kind == "playlist" || kind == "playlists") {
            api_path = "/playlists/" + rating_key + "/items";
        } else if (kind == "album" || kind == "albums") {
            api_path = "/library/metadata/" + rating_key + "/children";
        } else if (kind == "artist" || kind == "artists") {
            api_path = "/library/metadata/" + rating_key + "/allLeaves";
        } else if (kind == "track" || kind == "tracks") {
            api_path = "/library/metadata/" + rating_key;
        } else {
            set_err(out_err, "unsupported plex:// type: " + kind);
            return false;
        }
    } else {
        SplitUrl su;
        if (!split_http_url(trimmed, su)) {
            set_err(out_err, "invalid Plex HTTP URL");
            return false;
        }
        if (su.host == "app.plex.tv") {
            base_url = strip_trailing_slash(configured_plex_url);
            if (base_url.empty()) {
                set_err(out_err, "app.plex.tv links require [streaming] plex_url in local_radio.ini");
                return false;
            }
        } else {
            base_url = strip_trailing_slash(extract_http_origin(trimmed));
            if (base_url.empty()) {
                set_err(out_err, "could not parse Plex server origin");
                return false;
            }
        }

        std::string key_param = get_query_param_ci(main_query, "key");
        if (key_param.empty()) key_param = get_query_param_ci(frag_query, "key");

        bool matched = false;
        if (!key_param.empty()) {
            matched = parse_plex_api_target(key_param, api_path, rating_key, check_type);
        }
        if (!matched) {
            matched = parse_plex_api_target(su.path, api_path, rating_key, check_type);
        }
        if (!matched) {
            set_err(out_err, "unsupported Plex URL path (use playlist, album, artist, or track URL)");
            return false;
        }
    }

    if (extract_http_origin(base_url).empty()) {
        set_err(out_err, "invalid plex_url (expected http://host:32400 or https://...)");
        return false;
    }

    std::string headers = "Accept: application/json\r\n";
    if (!token.empty()) {
        headers += "X-Plex-Token: " + token + "\r\n";
    }

    auto fetch_mc = [&](const std::string& req_path, json::Value& out_root) -> bool {
        auto resp = http::request("GET", base_url + req_path, "", headers, 15000);
        if (!resp.ok()) {
            set_err(out_err, "Plex API failed: " +
                    (resp.error.empty() ? ("HTTP " + std::to_string(resp.status_code)) : resp.error));
            return false;
        }
        if (!json::parse(resp.body, out_root) || !out_root.is_object()) {
            set_err(out_err, "invalid Plex JSON response");
            return false;
        }
        return true;
    };

    json::Value root;
    if (!fetch_mc(api_path, root)) return false;

    const json::Value* mc = root.get("MediaContainer");
    if (!mc || !mc->is_object()) {
        set_err(out_err, "Plex response missing MediaContainer");
        return false;
    }

    // If URL pointed to generic /library/metadata/<id>, expand album/artist/playlist containers automatically.
    if (check_type) {
        const auto* meta = mc->get("Metadata");
        if (meta && meta->is_array() && !meta->arr.empty() && meta->arr[0].is_object()) {
            std::string mtype = to_lower_ascii(meta->arr[0].get_str("type"));
            std::string expand_path;
            if (mtype == "album") expand_path = "/library/metadata/" + rating_key + "/children";
            else if (mtype == "artist") expand_path = "/library/metadata/" + rating_key + "/allLeaves";
            else if (mtype == "playlist") expand_path = "/playlists/" + rating_key + "/items";

            if (!expand_path.empty()) {
                // Capture container title/cover before expanding
                out.title = clean_display_text(meta->arr[0].get_str("title"));
                out.cover_url = join_plex_url(base_url, meta->arr[0].get_str("thumb", meta->arr[0].get_str("composite")));

                json::Value child_root;
                if (!fetch_mc(expand_path, child_root)) return false;
                root = std::move(child_root);
                mc = root.get("MediaContainer");
                if (!mc || !mc->is_object()) {
                    set_err(out_err, "Plex expanded response missing MediaContainer");
                    return false;
                }
            }
        }
    }

    if (out.title.empty()) {
        out.title = clean_display_text(mc->get_str("title", mc->get_str("parentTitle", mc->get_str("title1"))));
    }
    if (out.cover_url.empty()) {
        out.cover_url = join_plex_url(base_url, mc->get_str("composite", mc->get_str("thumb", mc->get_str("art"))));
    }

    const auto* meta = mc->get("Metadata");
    if (!meta || !meta->is_array()) {
        set_err(out_err, "Plex MediaContainer contains no Metadata");
        return false;
    }

    for (const auto& item : meta->arr) {
        if (static_cast<int>(out.tracks.size()) >= max_tracks) break;
        if (!item.is_object()) continue;

        const auto* media_arr = item.get("Media");
        if (!media_arr || !media_arr->is_array() || media_arr->arr.empty() || !media_arr->arr[0].is_object()) {
            continue;
        }
        const auto& media0 = media_arr->arr[0];
        const auto* part_arr = media0.get("Part");
        if (!part_arr || !part_arr->is_array() || part_arr->arr.empty() || !part_arr->arr[0].is_object()) {
            continue;
        }
        const auto& part0 = part_arr->arr[0];
        std::string part_key = part0.get_str("key");
        if (part_key.empty()) continue;

        ResolvedTrack t;
        t.id = json_id_as_string(item.get("ratingKey"));
        if (t.id.empty()) t.id = part_key;
        t.title = clean_display_text(item.get_str("title"));
        if (t.title.empty()) continue;
        t.artist = clean_display_text(item.get_str("originalTitle"));
        if (t.artist.empty()) t.artist = clean_display_text(item.get_str("grandparentTitle"));
        t.album = clean_display_text(item.get_str("parentTitle"));
        double dur_ms = item.get_num("duration", 0.0);
        if (dur_ms > 0.0) t.duration_seconds = static_cast<int>(std::lround(dur_ms / 1000.0));
        t.cover_url = join_plex_url(
            base_url, item.get_str("thumb", item.get_str("parentThumb", item.get_str("grandparentThumb"))));
        if (t.cover_url.empty()) t.cover_url = out.cover_url;
        t.direct_audio_url = join_plex_url(base_url, part_key);
        t.direct_audio_ext = normalize_plex_audio_ext(
            part0.get_str("container", media0.get_str("container")),
            part0.get_str("file"),
            part_key);
        t.source_url = trimmed;
        t.provider = "plex";
        out.tracks.push_back(std::move(t));
    }

    if (out.tracks.empty()) {
        set_err(out_err, "Plex resource contained no playable audio tracks");
        return false;
    }
    if (out.title.empty()) out.title = out.tracks[0].title;
    if (out.cover_url.empty()) out.cover_url = out.tracks[0].cover_url;
    return true;
}

bool download_youtube_preview_fast(const std::string& video_id,
                                   const std::filesystem::path& out_preview_path,
                                   const std::atomic<bool>& running,
                                   bool& out_is_complete,
                                   std::string* out_err) {
    out_is_complete = false;
    if (!is_valid_youtube_video_id(video_id)) {
        set_err(out_err, "invalid YouTube video ID");
        return false;
    }
    if (!running.load(std::memory_order_relaxed)) {
        set_err(out_err, "aborted");
        return false;
    }

    static constexpr const char* kIosUa =
        "com.google.ios.youtube/20.10.4 (iPhone16,2; U; CPU iOS 18_3_2 like Mac OS X;)";

    std::string payload =
        "{\"videoId\":\"" + video_id +
        "\",\"contentCheckOk\":true,\"racyCheckOk\":true,"
        "\"context\":{\"client\":{\"clientName\":\"IOS\",\"clientVersion\":\"20.10.4\","
        "\"deviceMake\":\"Apple\",\"deviceModel\":\"iPhone16,2\","
        "\"osName\":\"iPhone\",\"osVersion\":\"18.3.2.22D82\",\"hl\":\"en\",\"gl\":\"US\"}}}";

    std::string headers =
        std::string("User-Agent: ") + kIosUa + "\r\n"
        "Content-Type: application/json\r\n"
        "X-YouTube-Client-Name: 5\r\n"
        "X-YouTube-Client-Version: 20.10.4\r\n";

    auto resp = http::request("POST",
                              "https://www.youtube.com/youtubei/v1/player?prettyPrint=false",
                              payload, headers, 6000);
    if (!resp.ok()) {
        set_err(out_err, "InnerTube IOS player HTTP failed");
        return false;
    }

    json::Value root;
    if (!json::parse(resp.body, root) || !root.is_object()) {
        set_err(out_err, "InnerTube IOS player JSON parse failed");
        return false;
    }

    const auto* ps = root.get("playabilityStatus");
    if (!ps || ps->get_str("status") != "OK") {
        set_err(out_err, "InnerTube IOS playability not OK");
        return false;
    }

    const auto* sd = root.get("streamingData");
    const auto* af = sd ? sd->get("adaptiveFormats") : nullptr;
    if (!af || !af->is_array()) {
        set_err(out_err, "InnerTube IOS missing adaptiveFormats");
        return false;
    }

    // Prefer itag 140 (128 kbps AAC M4A — universal Media Foundation support + fast fMP4 remux), fallback 139
    std::string best_url;
    uint64_t content_len = 0;
    int best_rank = 0;
    for (const auto& item : af->arr) {
        if (!item.is_object()) continue;
        int itag = static_cast<int>(item.get_num("itag", 0.0));
        std::string u = item.get_str("url");
        if (u.empty()) continue;
        int rank = (itag == 140) ? 3 : ((itag == 139) ? 2 : 0);
        if (rank > best_rank) {
            best_rank = rank;
            best_url = std::move(u);
            std::string cl = item.get_str("contentLength");
            content_len = cl.empty() ? 0 : std::strtoull(cl.c_str(), nullptr, 10);
        }
    }
    if (best_url.empty()) {
        set_err(out_err, "InnerTube IOS returned no direct AAC URL");
        return false;
    }

    // Download up to 1 MiB (~60-64 seconds of 128 kbps AAC) in one ranged GET (~300-600 ms)
    constexpr uint64_t kFastChunkBytes = 1048576ULL;
    uint64_t end_byte = (content_len > 0 && content_len < kFastChunkBytes)
        ? (content_len - 1ULL)
        : (kFastChunkBytes - 1ULL);

    std::string dl_headers =
        std::string("User-Agent: ") + kIosUa + "\r\n"
        "Range: bytes=0-" + std::to_string(end_byte) + "\r\n";

    std::string dl_err;
    if (!http::download_to_file(best_url, out_preview_path, dl_headers, running, 10000, &dl_err)) {
        set_err(out_err, dl_err.empty() ? "fast preview HTTP download failed" : dl_err);
        return false;
    }

    std::error_code ec;
    uint64_t got_bytes = std::filesystem::file_size(out_preview_path, ec);
    if (ec || got_bytes < 4096) {
        std::filesystem::remove(out_preview_path, ec);
        set_err(out_err, "fast preview too small");
        return false;
    }

    // Remux the DASH fMP4 fragments into a standard, instantly playable .m4a (~2 ms)
    defragment_mp4_if_needed(out_preview_path);
    got_bytes = std::filesystem::file_size(out_preview_path, ec);
    if (ec || got_bytes < 2048) {
        std::filesystem::remove(out_preview_path, ec);
        set_err(out_err, "fast preview remux failed");
        return false;
    }

    out_is_complete = (content_len > 0 && content_len <= kFastChunkBytes);
    return true;
}

} // namespace lr
