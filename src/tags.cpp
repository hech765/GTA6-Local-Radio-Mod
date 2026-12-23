#include "tags.hpp"

#include <cmath>
#include <cstdlib>
#include <fstream>
#include <vector>

namespace lr {
namespace {

uint32_t read_be32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}
uint32_t read_le32(const uint8_t* p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}
uint32_t read_syncsafe(const uint8_t* p) {
    return ((uint32_t(p[0]) & 0x7F) << 21) | ((uint32_t(p[1]) & 0x7F) << 14) |
           ((uint32_t(p[2]) & 0x7F) << 7)  |  (uint32_t(p[3]) & 0x7F);
}

std::string decode_id3_string(uint8_t enc, const uint8_t* data, size_t len) {
    if (len == 0) return {};
    if (enc == 0) {
        // ISO-8859-1 -> UTF-8
        std::string out;
        out.reserve(len);
        for (size_t i = 0; i < len && data[i] != 0; ++i) {
            uint8_t c = data[i];
            if (c < 0x80) {
                out.push_back(static_cast<char>(c));
            } else {
                out.push_back(static_cast<char>(0xC0 | (c >> 6)));
                out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
            }
        }
        return trim(out);
    }
    if (enc == 3) {
        // UTF-8
        size_t n = 0;
        while (n < len && data[n] != 0) ++n;
        return trim(std::string(reinterpret_cast<const char*>(data), n));
    }
    if (enc == 1 || enc == 2) {
        // UTF-16 (with or without BOM)
        bool big_endian = (enc == 2);
        size_t pos = 0;
        if (enc == 1 && len >= 2) {
            if (data[0] == 0xFE && data[1] == 0xFF) { big_endian = true; pos = 2; }
            else if (data[0] == 0xFF && data[1] == 0xFE) { big_endian = false; pos = 2; }
        }
        std::wstring ws;
        while (pos + 1 < len) {
            uint16_t ch = big_endian
                ? static_cast<uint16_t>((data[pos] << 8) | data[pos + 1])
                : static_cast<uint16_t>(data[pos] | (data[pos + 1] << 8));
            pos += 2;
            if (ch == 0) break;
            ws.push_back(static_cast<wchar_t>(ch));
        }
        return trim(wide_to_utf8(ws));
    }
    return {};
}

bool parse_rg_db(const std::string& val, float& out_db) {
    char* end = nullptr;
    float v = std::strtof(val.c_str(), &end);
    if (end == val.c_str() || !std::isfinite(v) || v < -30.0f || v > 30.0f) return false;
    out_db = v;
    return true;
}

void parse_id3(std::ifstream& f, TrackTags& tags) {
    f.seekg(0, std::ios::beg);
    uint8_t hdr[10]{};
    if (!f.read(reinterpret_cast<char*>(hdr), 10)) return;
    if (hdr[0] == 'I' && hdr[1] == 'D' && hdr[2] == '3') {
        uint8_t ver = hdr[3];
        uint32_t tag_size = read_syncsafe(hdr + 6);
        if (tag_size > 0 && tag_size <= 8 * 1024 * 1024) {
            std::vector<uint8_t> buf(tag_size);
            f.read(reinterpret_cast<char*>(buf.data()), tag_size);
            size_t got = static_cast<size_t>(f.gcount());
            size_t pos = 0;
            if ((hdr[5] & 0x40) && got >= 4) {
                uint32_t ext_sz = (ver == 4) ? read_syncsafe(buf.data()) : read_be32(buf.data());
                pos += (ver == 4) ? ext_sz : (ext_sz + 4);
            }
            while (pos + 10 <= got) {
                if (buf[pos] == 0) break;
                char id[5] = { (char)buf[pos], (char)buf[pos + 1], (char)buf[pos + 2], (char)buf[pos + 3], 0 };
                uint32_t fsz = (ver == 4) ? read_syncsafe(buf.data() + pos + 4) : read_be32(buf.data() + pos + 4);
                pos += 10;
                if (fsz == 0 || pos + fsz > got) break;
                const uint8_t* payload = buf.data() + pos;
                if (std::strcmp(id, "TIT2") == 0 && fsz > 1 && tags.title.empty()) {
                    tags.title = decode_id3_string(payload[0], payload + 1, fsz - 1);
                } else if (std::strcmp(id, "TPE1") == 0 && fsz > 1 && tags.artist.empty()) {
                    tags.artist = decode_id3_string(payload[0], payload + 1, fsz - 1);
                } else if (std::strcmp(id, "TXXX") == 0 && fsz > 2 && !tags.has_replaygain) {
                    // TXXX: enc + desc\0 + val
                    uint8_t enc = payload[0];
                    size_t sep = 1;
                    if (enc == 1 || enc == 2) {
                        while (sep + 1 < fsz && !(payload[sep] == 0 && payload[sep + 1] == 0)) sep += 2;
                        std::string desc = to_lower_ascii(decode_id3_string(enc, payload + 1, sep - 1));
                        if (desc == "replaygain_track_gain" && sep + 2 < fsz) {
                            std::string val = decode_id3_string(enc, payload + sep + 2, fsz - (sep + 2));
                            tags.has_replaygain = parse_rg_db(val, tags.replaygain_db);
                        }
                    } else {
                        while (sep < fsz && payload[sep] != 0) ++sep;
                        std::string desc = to_lower_ascii(decode_id3_string(enc, payload + 1, sep - 1));
                        if (desc == "replaygain_track_gain" && sep + 1 < fsz) {
                            std::string val = decode_id3_string(enc, payload + sep + 1, fsz - (sep + 1));
                            tags.has_replaygain = parse_rg_db(val, tags.replaygain_db);
                        }
                    }
                }
                pos += fsz;
            }
        }
    }

    // Fallback to ID3v1 at end of file
    if (tags.title.empty() || tags.artist.empty()) {
        f.clear();
        f.seekg(-128, std::ios::end);
        char v1[128]{};
        if (f.read(v1, 128) && std::memcmp(v1, "TAG", 3) == 0) {
            if (tags.title.empty())  tags.title  = decode_id3_string(0, reinterpret_cast<uint8_t*>(v1 + 3), 30);
            if (tags.artist.empty()) tags.artist = decode_id3_string(0, reinterpret_cast<uint8_t*>(v1 + 33), 30);
        }
    }
}

void parse_vorbis_comments_block(const uint8_t* p, size_t len, TrackTags& tags) {
    if (len < 8) return;
    size_t pos = 0;
    uint32_t vendor_len = read_le32(p + pos); pos += 4;
    if (pos + vendor_len + 4 > len) return;
    pos += vendor_len;
    uint32_t count = read_le32(p + pos); pos += 4;
    for (uint32_t i = 0; i < count && pos + 4 <= len; ++i) {
        uint32_t clen = read_le32(p + pos); pos += 4;
        if (pos + clen > len) break;
        std::string entry(reinterpret_cast<const char*>(p + pos), clen);
        pos += clen;
        size_t eq = entry.find('=');
        if (eq == std::string::npos) continue;
        std::string k = to_lower_ascii(entry.substr(0, eq));
        std::string v = trim(entry.substr(eq + 1));
        if (k == "title" && tags.title.empty()) tags.title = v;
        else if (k == "artist" && tags.artist.empty()) tags.artist = v;
        else if (k == "replaygain_track_gain" && !tags.has_replaygain) {
            tags.has_replaygain = parse_rg_db(v, tags.replaygain_db);
        }
    }
}

void parse_flac(std::ifstream& f, TrackTags& tags) {
    f.seekg(0, std::ios::beg);
    char magic[4]{};
    if (!f.read(magic, 4) || std::memcmp(magic, "fLaC", 4) != 0) return;
    for (int iter = 0; iter < 64; ++iter) {
        uint8_t hdr[4]{};
        if (!f.read(reinterpret_cast<char*>(hdr), 4)) break;
        bool last = (hdr[0] & 0x80) != 0;
        uint8_t type = hdr[0] & 0x7F;
        uint32_t len = (uint32_t(hdr[1]) << 16) | (uint32_t(hdr[2]) << 8) | uint32_t(hdr[3]);
        if (type == 4 && len > 0 && len <= 2 * 1024 * 1024) {
            std::vector<uint8_t> buf(len);
            if (f.read(reinterpret_cast<char*>(buf.data()), len)) {
                parse_vorbis_comments_block(buf.data(), buf.size(), tags);
            }
            break;
        }
        f.seekg(len, std::ios::cur);
        if (last) break;
    }
}

void parse_ogg(std::ifstream& f, TrackTags& tags) {
    // Scan first 64 KB for "\x03vorbis" or "OpusTags" packet
    f.seekg(0, std::ios::beg);
    std::vector<uint8_t> buf(65536);
    f.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
    size_t got = static_cast<size_t>(f.gcount());
    for (size_t i = 0; i + 8 < got; ++i) {
        if (buf[i] == 0x03 && std::memcmp(buf.data() + i + 1, "vorbis", 6) == 0) {
            parse_vorbis_comments_block(buf.data() + i + 7, got - (i + 7), tags);
            return;
        }
        if (std::memcmp(buf.data() + i, "OpusTags", 8) == 0) {
            parse_vorbis_comments_block(buf.data() + i + 8, got - (i + 8), tags);
            return;
        }
    }
}

void scan_mp4_atoms(const uint8_t* p, size_t len, TrackTags& tags, int depth = 0) {
    if (depth > 8) return;
    size_t pos = 0;
    while (pos + 8 <= len) {
        uint32_t sz = read_be32(p + pos);
        if (sz < 8 || pos + sz > len) break;
        const uint8_t* type = p + pos + 4;
        const uint8_t* body = p + pos + 8;
        size_t blen = sz - 8;

        auto is4 = [&](const char* s) { return std::memcmp(type, s, 4) == 0; };
        if (is4("moov") || is4("udta") || is4("ilst")) {
            scan_mp4_atoms(body, blen, tags, depth + 1);
        } else if (is4("meta") && blen > 4) {
            scan_mp4_atoms(body + 4, blen - 4, tags, depth + 1);
        } else if (type[0] == 0xA9 && (std::memcmp(type + 1, "nam", 3) == 0 || std::memcmp(type + 1, "ART", 3) == 0)) {
            bool is_title = (type[1] == 'n');
            // Look for child "data" atom (8-byte header + 8-byte flags/reserved + UTF-8 text)
            size_t sub = 0;
            while (sub + 16 <= blen) {
                uint32_t dsz = read_be32(body + sub);
                if (dsz < 16 || sub + dsz > blen) break;
                if (std::memcmp(body + sub + 4, "data", 4) == 0) {
                    std::string val = trim(std::string(reinterpret_cast<const char*>(body + sub + 16), dsz - 16));
                    if (is_title && tags.title.empty()) tags.title = val;
                    if (!is_title && tags.artist.empty()) tags.artist = val;
                    break;
                }
                sub += dsz;
            }
        }
        pos += sz;
    }
}

void parse_mp4(std::ifstream& f, TrackTags& tags) {
    // Read up to 2 MB from start (fast path for moov-at-front) or end (moov-at-end)
    f.seekg(0, std::ios::end);
    std::streamoff total = f.tellg();
    if (total <= 0) return;

    auto try_window = [&](std::streamoff offset, size_t max_bytes) {
        f.clear();
        f.seekg(offset, std::ios::beg);
        std::vector<uint8_t> buf(max_bytes);
        f.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(max_bytes));
        size_t got = static_cast<size_t>(f.gcount());
        // Find "ilst" directly inside window for speed and resilience
        for (size_t i = 4; i + 8 <= got; ++i) {
            if (std::memcmp(buf.data() + i, "ilst", 4) == 0) {
                uint32_t sz = read_be32(buf.data() + i - 4);
                if (sz >= 8 && (i - 4) + sz <= got) {
                    scan_mp4_atoms(buf.data() + i + 4, sz - 8, tags);
                    return;
                }
            }
        }
    };

    size_t head = static_cast<size_t>(std::min<std::streamoff>(total, 512 * 1024));
    try_window(0, head);
    if (tags.title.empty() && total > static_cast<std::streamoff>(head)) {
        size_t tail = static_cast<size_t>(std::min<std::streamoff>(total, 1024 * 1024));
        try_window(total - static_cast<std::streamoff>(tail), tail);
    }
}

} // namespace

TrackTags read_track_tags(const std::filesystem::path& file_path, const std::string& fallback_artist) {
    TrackTags tags;
    std::string ext = to_lower_ascii(wide_to_utf8(file_path.extension().wstring()));

    std::ifstream f(file_path, std::ios::binary);
    if (f) {
        if (ext == ".mp3" || ext == ".wav") parse_id3(f, tags);
        else if (ext == ".flac") parse_flac(f, tags);
        else if (ext == ".ogg" || ext == ".oga" || ext == ".opus") parse_ogg(f, tags);
        else if (ext == ".m4a" || ext == ".mp4" || ext == ".aac") parse_mp4(f, tags);
    }

    // Clean filename fallback ("Artist - Title.mp3" or just "Title")
    if (tags.title.empty() || tags.artist.empty()) {
        std::string stem = trim(wide_to_utf8(file_path.stem().wstring()));
        size_t dash = stem.find(" - ");
        if (dash != std::string::npos) {
            if (tags.artist.empty()) tags.artist = trim(stem.substr(0, dash));
            if (tags.title.empty())  tags.title  = trim(stem.substr(dash + 3));
        } else {
            if (tags.title.empty()) tags.title = stem;
        }
    }
    if (tags.title.empty()) tags.title = "Unknown Track";
    if (tags.artist.empty()) tags.artist = fallback_artist;
    return tags;
}

} // namespace lr
