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

namespace {

constexpr size_t kMaxCoverBytes = 12 * 1024 * 1024;

std::vector<uint8_t> undo_id3_unsync(const uint8_t* data, size_t len) {
    std::vector<uint8_t> out;
    out.reserve(len);
    for (size_t i = 0; i < len; ++i) {
        out.push_back(data[i]);
        if (data[i] == 0xFF && i + 1 < len && data[i + 1] == 0x00) {
            ++i;
        }
    }
    return out;
}

std::vector<uint8_t> base64_decode(const char* src, size_t len) {
    static const int8_t kDec[256] = {
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,62,-1,-1,-1,63,
        52,53,54,55,56,57,58,59,60,61,-1,-1,-1,-1,-1,-1,
        -1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14,
        15,16,17,18,19,20,21,22,23,24,25,-1,-1,-1,-1,-1,
        -1,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,
        41,42,43,44,45,46,47,48,49,50,51,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1
    };
    std::vector<uint8_t> out;
    out.reserve((len * 3) / 4);
    uint32_t val = 0;
    int valb = -8;
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = static_cast<unsigned char>(src[i]);
        if (c == '=') break;
        int8_t d = kDec[c];
        if (d == -1) continue;
        val = (val << 6) | static_cast<uint32_t>(d);
        valb += 6;
        if (valb >= 0) {
            out.push_back(static_cast<uint8_t>((val >> valb) & 0xFF));
            valb -= 8;
        }
    }
    return out;
}

bool parse_flac_picture_payload(const uint8_t* p, size_t len, uint32_t& pic_type, std::vector<uint8_t>& out_img) {
    if (len < 32) return false;
    size_t pos = 0;
    pic_type = read_be32(p + pos); pos += 4;
    uint32_t mime_len = read_be32(p + pos); pos += 4;
    if (pos + mime_len + 4 > len) return false;
    pos += mime_len;
    uint32_t desc_len = read_be32(p + pos); pos += 4;
    if (pos + desc_len + 20 > len) return false;
    pos += desc_len + 16; // skip width, height, depth, colors
    uint32_t data_len = read_be32(p + pos); pos += 4;
    if (data_len == 0 || data_len > kMaxCoverBytes || pos + data_len > len) return false;
    out_img.assign(p + pos, p + pos + data_len);
    return true;
}

std::vector<uint8_t> extract_id3_cover(std::ifstream& f) {
    f.seekg(0, std::ios::beg);
    uint8_t hdr[10]{};
    if (!f.read(reinterpret_cast<char*>(hdr), 10)) return {};
    if (hdr[0] != 'I' || hdr[1] != 'D' || hdr[2] != '3') return {};

    uint8_t ver = hdr[3];
    bool tag_unsync = (hdr[5] & 0x80) != 0;
    uint32_t tag_size = read_syncsafe(hdr + 6);
    if (tag_size == 0 || tag_size > 16 * 1024 * 1024) return {};

    std::vector<uint8_t> buf(tag_size);
    f.read(reinterpret_cast<char*>(buf.data()), tag_size);
    size_t got = static_cast<size_t>(f.gcount());
    if (tag_unsync && ver < 4) {
        buf = undo_id3_unsync(buf.data(), got);
        got = buf.size();
    }

    size_t pos = 0;
    if ((hdr[5] & 0x40) && ver >= 3 && got >= 4) {
        uint32_t ext_sz = (ver == 4) ? read_syncsafe(buf.data()) : read_be32(buf.data());
        pos += (ver == 4) ? ext_sz : (ext_sz + 4);
    }

    std::vector<uint8_t> fallback;
    if (ver == 2) {
        // ID3v2.2: 3-char frame ID + 3-byte big-endian size
        while (pos + 6 <= got) {
            if (buf[pos] == 0) break;
            uint32_t fsz = (uint32_t(buf[pos + 3]) << 16) | (uint32_t(buf[pos + 4]) << 8) | uint32_t(buf[pos + 5]);
            bool is_pic = (std::memcmp(buf.data() + pos, "PIC", 3) == 0);
            pos += 6;
            if (fsz == 0 || pos + fsz > got) break;
            if (is_pic && fsz > 6) {
                const uint8_t* p = buf.data() + pos;
                uint8_t enc = p[0];
                uint8_t pic_type = p[4]; // enc(1) + fmt(3) + pic_type(1) + desc(\0)
                size_t off = 5;
                if (enc == 1 || enc == 2) {
                    while (off + 1 < fsz && !(p[off] == 0 && p[off + 1] == 0)) off += 2;
                    off += 2;
                } else {
                    while (off < fsz && p[off] != 0) ++off;
                    off += 1;
                }
                if (off < fsz && (fsz - off) <= kMaxCoverBytes) {
                    std::vector<uint8_t> img(p + off, p + fsz);
                    if (pic_type == 3) return img;
                    if (fallback.empty()) fallback = std::move(img);
                }
            }
            pos += fsz;
        }
        return fallback;
    }

    // ID3v2.3 / v2.4: 4-char frame ID + 4-byte size + 2-byte flags
    while (pos + 10 <= got) {
        if (buf[pos] == 0) break;
        bool is_apic = (std::memcmp(buf.data() + pos, "APIC", 4) == 0);
        uint32_t fsz = (ver == 4) ? read_syncsafe(buf.data() + pos + 4) : read_be32(buf.data() + pos + 4);
        uint8_t fflags1 = buf[pos + 9];
        pos += 10;
        if (fsz == 0 || pos + fsz > got) break;

        if (is_apic && fsz > 4) {
            const uint8_t* p = buf.data() + pos;
            size_t plen = fsz;
            std::vector<uint8_t> clean;
            if (ver == 4 && (tag_unsync || (fflags1 & 0x02))) {
                // Skip optional 4-byte data length indicator if flag bit 0 is set
                size_t skip = (fflags1 & 0x01) ? 4 : 0;
                if (skip < plen) {
                    clean = undo_id3_unsync(p + skip, plen - skip);
                    p = clean.data();
                    plen = clean.size();
                }
            } else if (ver == 4 && (fflags1 & 0x01) && plen > 4) {
                p += 4;
                plen -= 4;
            }

            if (plen > 4) {
                uint8_t enc = p[0];
                size_t off = 1;
                while (off < plen && p[off] != 0) ++off; // skip MIME
                if (off + 2 < plen) {
                    ++off; // past NUL
                    uint8_t pic_type = p[off++];
                    if (enc == 1 || enc == 2) {
                        while (off + 1 < plen && !(p[off] == 0 && p[off + 1] == 0)) off += 2;
                        off += 2;
                    } else {
                        while (off < plen && p[off] != 0) ++off;
                        off += 1;
                    }
                    if (off < plen && (plen - off) <= kMaxCoverBytes) {
                        std::vector<uint8_t> img(p + off, p + plen);
                        if (pic_type == 3) return img; // Front Cover
                        if (fallback.empty()) fallback = std::move(img);
                    }
                }
            }
        }
        pos += fsz;
    }
    return fallback;
}

std::vector<uint8_t> extract_flac_cover(std::ifstream& f) {
    f.seekg(0, std::ios::beg);
    char magic[4]{};
    if (!f.read(magic, 4) || std::memcmp(magic, "fLaC", 4) != 0) return {};

    std::vector<uint8_t> fallback;
    for (int iter = 0; iter < 128; ++iter) {
        uint8_t hdr[4]{};
        if (!f.read(reinterpret_cast<char*>(hdr), 4)) break;
        bool last = (hdr[0] & 0x80) != 0;
        uint8_t type = hdr[0] & 0x7F;
        uint32_t len = (uint32_t(hdr[1]) << 16) | (uint32_t(hdr[2]) << 8) | uint32_t(hdr[3]);
        if (type == 6 && len >= 32 && len <= kMaxCoverBytes) {
            std::vector<uint8_t> buf(len);
            if (f.read(reinterpret_cast<char*>(buf.data()), len)) {
                uint32_t pic_type = 0;
                std::vector<uint8_t> img;
                if (parse_flac_picture_payload(buf.data(), buf.size(), pic_type, img)) {
                    if (pic_type == 3) return img;
                    if (fallback.empty()) fallback = std::move(img);
                }
            }
        } else {
            f.seekg(len, std::ios::cur);
        }
        if (last) break;
    }
    return fallback;
}

std::vector<uint8_t> extract_ogg_cover(std::ifstream& f) {
    // Reassemble the 2nd OGG packet (Vorbis comment / OpusTags), which may span multiple OGG pages for large covers.
    f.seekg(0, std::ios::beg);
    std::vector<uint8_t> packet;
    int packet_idx = 0;
    constexpr size_t kMaxPacket = 16 * 1024 * 1024;

    for (int page = 0; page < 512; ++page) {
        uint8_t hdr[27]{};
        if (!f.read(reinterpret_cast<char*>(hdr), 27) || std::memcmp(hdr, "OggS", 4) != 0) break;
        uint8_t nseg = hdr[26];
        std::vector<uint8_t> segs(nseg);
        if (nseg > 0 && !f.read(reinterpret_cast<char*>(segs.data()), nseg)) break;

        for (uint8_t s : segs) {
            if (packet_idx == 1) {
                if (packet.size() + s > kMaxPacket) return {};
                size_t old = packet.size();
                packet.resize(old + s);
                if (s > 0 && !f.read(reinterpret_cast<char*>(packet.data() + old), s)) return {};
            } else {
                if (s > 0) f.seekg(s, std::ios::cur);
            }
            if (s < 255) {
                ++packet_idx;
                if (packet_idx >= 2) break;
            }
        }
        if (packet_idx >= 2) break;
    }

    size_t start = 0;
    if (packet.size() > 15 && packet[0] == 0x03 && std::memcmp(packet.data() + 1, "vorbis", 6) == 0) {
        start = 7;
    } else if (packet.size() > 16 && std::memcmp(packet.data(), "OpusTags", 8) == 0) {
        start = 8;
    } else {
        return {};
    }

    const uint8_t* p = packet.data() + start;
    size_t len = packet.size() - start;
    if (len < 8) return {};
    size_t pos = 0;
    uint32_t vlen = read_le32(p + pos); pos += 4;
    if (pos + vlen + 4 > len) return {};
    pos += vlen;
    uint32_t count = read_le32(p + pos); pos += 4;

    std::vector<uint8_t> fallback;
    for (uint32_t i = 0; i < count && pos + 4 <= len; ++i) {
        uint32_t clen = read_le32(p + pos); pos += 4;
        if (pos + clen > len) break;
        static constexpr char kKey[] = "metadata_block_picture=";
        constexpr size_t kKeyLen = sizeof(kKey) - 1;
        if (clen > kKeyLen) {
            std::string prefix = to_lower_ascii(std::string(reinterpret_cast<const char*>(p + pos), kKeyLen));
            if (prefix == kKey) {
                auto decoded = base64_decode(reinterpret_cast<const char*>(p + pos + kKeyLen), clen - kKeyLen);
                uint32_t pic_type = 0;
                std::vector<uint8_t> img;
                if (parse_flac_picture_payload(decoded.data(), decoded.size(), pic_type, img)) {
                    if (pic_type == 3) return img;
                    if (fallback.empty()) fallback = std::move(img);
                }
            }
        }
        pos += clen;
    }
    return fallback;
}

bool find_mp4_covr_in_mem(const uint8_t* p, size_t len, std::vector<uint8_t>& out, int depth = 0) {
    if (depth > 8) return false;
    size_t pos = 0;
    while (pos + 8 <= len) {
        uint32_t sz = read_be32(p + pos);
        if (sz < 8 || pos + sz > len) break;
        const uint8_t* type = p + pos + 4;
        const uint8_t* body = p + pos + 8;
        size_t blen = sz - 8;

        auto is4 = [&](const char* s) { return std::memcmp(type, s, 4) == 0; };
        if (is4("moov") || is4("udta") || is4("ilst")) {
            if (find_mp4_covr_in_mem(body, blen, out, depth + 1)) return true;
        } else if (is4("meta") && blen > 4) {
            if (find_mp4_covr_in_mem(body + 4, blen - 4, out, depth + 1)) return true;
        } else if (is4("covr")) {
            size_t sub = 0;
            while (sub + 16 <= blen) {
                uint32_t dsz = read_be32(body + sub);
                if (dsz < 16 || sub + dsz > blen) break;
                if (std::memcmp(body + sub + 4, "data", 4) == 0 && (dsz - 16) <= kMaxCoverBytes) {
                    out.assign(body + sub + 16, body + sub + dsz);
                    return true;
                }
                sub += dsz;
            }
        }
        pos += sz;
    }
    return false;
}

std::vector<uint8_t> extract_mp4_cover(std::ifstream& f) {
    // Walk top-level MP4 boxes via seekg so huge mdat boxes are skipped in O(1) without reading them.
    f.seekg(0, std::ios::end);
    uint64_t total = static_cast<uint64_t>(f.tellg());
    f.seekg(0, std::ios::beg);

    uint64_t pos = 0;
    for (int iter = 0; iter < 64 && pos + 8 <= total; ++iter) {
        f.seekg(static_cast<std::streamoff>(pos), std::ios::beg);
        uint8_t hdr[16]{};
        if (!f.read(reinterpret_cast<char*>(hdr), 8)) break;
        uint64_t sz = read_be32(hdr);
        uint64_t hdr_len = 8;
        if (sz == 1) {
            if (!f.read(reinterpret_cast<char*>(hdr + 8), 8)) break;
            sz = (uint64_t(read_be32(hdr + 8)) << 32) | read_be32(hdr + 12);
            hdr_len = 16;
        } else if (sz == 0) {
            sz = total - pos;
        }
        if (sz < hdr_len || pos + sz > total) break;

        if (std::memcmp(hdr + 4, "moov", 4) == 0 && (sz - hdr_len) <= 16 * 1024 * 1024) {
            std::vector<uint8_t> moov(static_cast<size_t>(sz - hdr_len));
            if (f.read(reinterpret_cast<char*>(moov.data()), static_cast<std::streamsize>(moov.size()))) {
                std::vector<uint8_t> out;
                if (find_mp4_covr_in_mem(moov.data(), moov.size(), out)) return out;
            }
            break;
        }
        pos += sz;
    }
    return {};
}

std::vector<uint8_t> load_track_sidecar_cover(const std::filesystem::path& file_path) {
    static constexpr const wchar_t* kExts[] = { L".jpg", L".jpeg", L".png" };
    std::error_code ec;
    for (const wchar_t* ext : kExts) {
        auto p = file_path;
        p.replace_extension(ext);
        if (!std::filesystem::is_regular_file(p, ec)) continue;
        auto sz = std::filesystem::file_size(p, ec);
        if (ec || sz == 0 || sz > kMaxCoverBytes) continue;
        std::ifstream f(p, std::ios::binary);
        if (!f) continue;
        return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    }
    return {};
}

std::vector<uint8_t> load_sidecar_cover(const std::filesystem::path& track_dir) {
    static constexpr const wchar_t* kNames[] = {
        L"cover.jpg", L"cover.png", L"folder.jpg", L"folder.png",
        L"front.jpg", L"front.png", L"album.jpg", L"album.png"
    };
    std::error_code ec;
    for (const wchar_t* name : kNames) {
        auto p = track_dir / name;
        if (!std::filesystem::is_regular_file(p, ec)) continue;
        auto sz = std::filesystem::file_size(p, ec);
        if (ec || sz == 0 || sz > kMaxCoverBytes) continue;
        std::ifstream f(p, std::ios::binary);
        if (!f) continue;
        return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    }
    return {};
}

} // namespace

std::vector<uint8_t> extract_track_cover_bytes(const std::filesystem::path& file_path,
                                               const std::filesystem::path& station_root) {
    std::string ext = to_lower_ascii(wide_to_utf8(file_path.extension().wstring()));
    std::ifstream f(file_path, std::ios::binary);
    std::vector<uint8_t> img;
    if (f) {
        if (ext == ".mp3" || ext == ".wav") img = extract_id3_cover(f);
        else if (ext == ".flac") img = extract_flac_cover(f);
        else if (ext == ".ogg" || ext == ".oga" || ext == ".opus") img = extract_ogg_cover(f);
        else if (ext == ".m4a" || ext == ".mp4" || ext == ".aac") img = extract_mp4_cover(f);
    }
    if (!img.empty()) return img;

    // Per-track sidecar image (<stem>.jpg / <stem>.jpeg / <stem>.png in same directory)
    img = load_track_sidecar_cover(file_path);
    if (!img.empty()) return img;

    // Fallback: album subfolder sidecar image (cover.jpg / folder.jpg / etc.)
    auto parent = file_path.parent_path();
    if (!parent.empty() && (station_root.empty() || parent != station_root)) {
        img = load_sidecar_cover(parent);
    }
    return img;
}

} // namespace lr
