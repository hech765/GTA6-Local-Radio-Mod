#include "track_matcher.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <string_view>
#include <unordered_set>

namespace lr {
namespace {

// Decode one UTF-8 codepoint starting at `pos` and advance `pos`.
uint32_t next_utf8_cp(const std::string& s, size_t& pos) {
    unsigned char b0 = static_cast<unsigned char>(s[pos]);
    if (b0 < 0x80) {
        ++pos;
        return b0;
    }
    if ((b0 & 0xE0) == 0xC0 && pos + 1 < s.size()) {
        unsigned char b1 = static_cast<unsigned char>(s[pos + 1]);
        if ((b1 & 0xC0) == 0x80) {
            pos += 2;
            return ((b0 & 0x1Fu) << 6) | (b1 & 0x3Fu);
        }
    }
    if ((b0 & 0xF0) == 0xE0 && pos + 2 < s.size()) {
        unsigned char b1 = static_cast<unsigned char>(s[pos + 1]);
        unsigned char b2 = static_cast<unsigned char>(s[pos + 2]);
        if ((b1 & 0xC0) == 0x80 && (b2 & 0xC0) == 0x80) {
            pos += 3;
            return ((b0 & 0x0Fu) << 12) | ((b1 & 0x3Fu) << 6) | (b2 & 0x3Fu);
        }
    }
    if ((b0 & 0xF8) == 0xF0 && pos + 3 < s.size()) {
        unsigned char b1 = static_cast<unsigned char>(s[pos + 1]);
        unsigned char b2 = static_cast<unsigned char>(s[pos + 2]);
        unsigned char b3 = static_cast<unsigned char>(s[pos + 3]);
        if ((b1 & 0xC0) == 0x80 && (b2 & 0xC0) == 0x80 && (b3 & 0xC0) == 0x80) {
            pos += 4;
            return ((b0 & 0x07u) << 18) | ((b1 & 0x3Fu) << 12) | ((b2 & 0x3Fu) << 6) | (b3 & 0x3Fu);
        }
    }
    ++pos;
    return 0xFFFDu;
}

void append_utf8_cp(std::string& out, uint32_t cp) {
    if (cp <= 0x7Fu) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFu) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0xFFFFu) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0x10FFFFu) {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

// Fold common Latin-1 Supplement and Latin Extended-A accented letters to lowercase ASCII.
// Returns nullptr if not a mapped Latin letter.
const char* fold_latin_diacritic(uint32_t cp) {
    switch (cp) {
        case 0x00C0: case 0x00C1: case 0x00C2: case 0x00C3: case 0x00C4: case 0x00C5:
        case 0x00E0: case 0x00E1: case 0x00E2: case 0x00E3: case 0x00E4: case 0x00E5:
        case 0x0100: case 0x0101: case 0x0102: case 0x0103: case 0x0104: case 0x0105:
            return "a";
        case 0x00C6: case 0x00E6:
            return "ae";
        case 0x00C7: case 0x00E7:
        case 0x0106: case 0x0107: case 0x0108: case 0x0109: case 0x010A: case 0x010B: case 0x010C: case 0x010D:
            return "c";
        case 0x00D0: case 0x00F0: case 0x010E: case 0x010F: case 0x0110: case 0x0111:
            return "d";
        case 0x00C8: case 0x00C9: case 0x00CA: case 0x00CB:
        case 0x00E8: case 0x00E9: case 0x00EA: case 0x00EB:
        case 0x0112: case 0x0113: case 0x0114: case 0x0115: case 0x0116: case 0x0117: case 0x0118: case 0x0119: case 0x011A: case 0x011B:
            return "e";
        case 0x011C: case 0x011D: case 0x011E: case 0x011F: case 0x0120: case 0x0121: case 0x0122: case 0x0123:
            return "g";
        case 0x0124: case 0x0125: case 0x0126: case 0x0127:
            return "h";
        case 0x00CC: case 0x00CD: case 0x00CE: case 0x00CF:
        case 0x00EC: case 0x00ED: case 0x00EE: case 0x00EF:
        case 0x0128: case 0x0129: case 0x012A: case 0x012B: case 0x012C: case 0x012D: case 0x012E: case 0x012F: case 0x0130: case 0x0131:
            return "i";
        case 0x0134: case 0x0135:
            return "j";
        case 0x0136: case 0x0137:
            return "k";
        case 0x0139: case 0x013A: case 0x013B: case 0x013C: case 0x013D: case 0x013E: case 0x013F: case 0x0140: case 0x0141: case 0x0142:
            return "l";
        case 0x00D1: case 0x00F1:
        case 0x0143: case 0x0144: case 0x0145: case 0x0146: case 0x0147: case 0x0148:
            return "n";
        case 0x00D2: case 0x00D3: case 0x00D4: case 0x00D5: case 0x00D6: case 0x00D8:
        case 0x00F2: case 0x00F3: case 0x00F4: case 0x00F5: case 0x00F6: case 0x00F8:
        case 0x014C: case 0x014D: case 0x014E: case 0x014F: case 0x0150: case 0x0151:
            return "o";
        case 0x0152: case 0x0153:
            return "oe";
        case 0x0154: case 0x0155: case 0x0156: case 0x0157: case 0x0158: case 0x0159:
            return "r";
        case 0x00DF:
            return "ss";
        case 0x015A: case 0x015B: case 0x015C: case 0x015D: case 0x015E: case 0x015F: case 0x0160: case 0x0161:
            return "s";
        case 0x0162: case 0x0163: case 0x0164: case 0x0165: case 0x0166: case 0x0167:
            return "t";
        case 0x00D9: case 0x00DA: case 0x00DB: case 0x00DC:
        case 0x00F9: case 0x00FA: case 0x00FB: case 0x00FC:
        case 0x0168: case 0x0169: case 0x016A: case 0x016B: case 0x016C: case 0x016D: case 0x016E: case 0x016F: case 0x0170: case 0x0171: case 0x0172: case 0x0173:
            return "u";
        case 0x0174: case 0x0175:
            return "w";
        case 0x00DD: case 0x00FD: case 0x00FF: case 0x0176: case 0x0177: case 0x0178:
            return "y";
        case 0x0179: case 0x017A: case 0x017B: case 0x017C: case 0x017D: case 0x017E:
            return "z";
        default:
            return nullptr;
    }
}

bool is_unicode_separator_or_punct(uint32_t cp) {
    if (cp == 0x00A0 || (cp >= 0x00A1 && cp <= 0x00BF)) return true; // NBSP & Latin-1 punct/symbols
    if (cp == 0x00D7 || cp == 0x00F7) return true;                   // × ÷
    if (cp >= 0x2000 && cp <= 0x206F) return true;                   // General punctuation (dashes, quotes, bullets)
    if (cp >= 0x2190 && cp <= 0x27BF) return true;                   // Arrows, math, box, dingbats
    if (cp >= 0x3000 && cp <= 0x303F) return true;                   // CJK symbols & punctuation
    if (cp >= 0xFF01 && cp <= 0xFF0F) return true;                   // Fullwidth punctuation
    if (cp >= 0xFF1A && cp <= 0xFF20) return true;
    if (cp >= 0xFF3B && cp <= 0xFF40) return true;
    if (cp >= 0xFF5B && cp <= 0xFF65) return true;
    if (cp == 0xFFFD) return true;
    return false;
}

std::vector<std::string> split_tokens(const std::string& cleaned) {
    std::vector<std::string> tokens;
    size_t i = 0;
    while (i < cleaned.size()) {
        while (i < cleaned.size() && cleaned[i] == ' ') ++i;
        size_t start = i;
        while (i < cleaned.size() && cleaned[i] != ' ') ++i;
        if (i > start) {
            tokens.emplace_back(cleaned.substr(start, i - start));
        }
    }
    return tokens;
}

bool contains_whole_phrase(const std::string& cleaned_haystack, std::string_view cleaned_phrase) {
    if (cleaned_phrase.empty() || cleaned_haystack.size() < cleaned_phrase.size()) return false;
    size_t pos = 0;
    while ((pos = cleaned_haystack.find(cleaned_phrase, pos)) != std::string::npos) {
        bool left_ok = (pos == 0) || (cleaned_haystack[pos - 1] == ' ');
        size_t end = pos + cleaned_phrase.size();
        bool right_ok = (end == cleaned_haystack.size()) || (cleaned_haystack[end] == ' ');
        if (left_ok && right_ok) return true;
        pos += 1;
    }
    return false;
}

bool is_stopword(const std::string& tok) {
    static const std::unordered_set<std::string> kStopwords = {
        "a", "an", "the", "and", "or", "of", "in", "on", "at", "to", "for",
        "by", "with", "from", "is", "it", "be", "as", "are", "was", "were",
        "feat", "ft", "featuring", "official", "video", "audio", "music",
        "lyric", "lyrics", "hd", "hq", "4k", "remastered", "remaster",
        "version", "edit", "mix", "track", "song", "original", "explicit",
        "album", "single", "prod", "topic", "vevo"
    };
    return tok.size() <= 1 || kStopwords.count(tok) > 0;
}

std::unordered_set<std::string> significant_tokens(const std::vector<std::string>& toks) {
    std::unordered_set<std::string> out;
    for (const auto& t : toks) {
        if (!is_stopword(t)) out.insert(t);
    }
    return out;
}

// DP Longest Common Subsequence ratio: 2 * LCS(a, b) / (len(a) + len(b)).
double sequence_similarity(const std::string& a, const std::string& b) {
    if (a.empty() && b.empty()) return 1.0;
    if (a.empty() || b.empty()) return 0.0;
    if (a == b) return 1.0;

    constexpr size_t kMaxLen = 256;
    std::string_view sa(a.data(), std::min(a.size(), kMaxLen));
    std::string_view sb(b.data(), std::min(b.size(), kMaxLen));
    if (sa.size() < sb.size()) std::swap(sa, sb);

    std::vector<uint16_t> prev(sb.size() + 1, 0);
    std::vector<uint16_t> curr(sb.size() + 1, 0);
    for (size_t i = 0; i < sa.size(); ++i) {
        for (size_t j = 0; j < sb.size(); ++j) {
            if (sa[i] == sb[j]) {
                curr[j + 1] = static_cast<uint16_t>(prev[j] + 1);
            } else {
                curr[j + 1] = std::max(prev[j + 1], curr[j]);
            }
        }
        std::swap(prev, curr);
    }
    double lcs = static_cast<double>(prev[sb.size()]);
    return (2.0 * lcs) / static_cast<double>(sa.size() + sb.size());
}

double jaccard_token_similarity(const std::vector<std::string>& a, const std::vector<std::string>& b) {
    if (a.empty() && b.empty()) return 1.0;
    if (a.empty() || b.empty()) return 0.0;
    std::unordered_set<std::string> set_a(a.begin(), a.end());
    std::unordered_set<std::string> set_b(b.begin(), b.end());
    size_t inter = 0;
    for (const auto& t : set_a) {
        if (set_b.count(t) > 0) ++inter;
    }
    size_t uni = set_a.size() + set_b.size() - inter;
    return uni > 0 ? (static_cast<double>(inter) / static_cast<double>(uni)) : 0.0;
}

} // namespace

std::string clean_match_text(const std::string& text) {
    std::string out;
    out.reserve(text.size());

    auto push_space = [&]() {
        if (!out.empty() && out.back() != ' ') out.push_back(' ');
    };

    size_t pos = 0;
    while (pos < text.size()) {
        uint32_t cp = next_utf8_cp(text, pos);
        if (cp < 0x80) {
            unsigned char c = static_cast<unsigned char>(cp);
            if (c >= 'A' && c <= 'Z') {
                out.push_back(static_cast<char>(c + 32));
            } else if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
                out.push_back(static_cast<char>(c));
            } else {
                push_space();
            }
            continue;
        }
        // Strip combining diacritical marks (NFD accents)
        if (cp >= 0x0300 && cp <= 0x036F) {
            continue;
        }
        if (const char* folded = fold_latin_diacritic(cp)) {
            out += folded;
            continue;
        }
        if (is_unicode_separator_or_punct(cp)) {
            push_space();
            continue;
        }
        // Preserve non-Latin letters (e.g. Cyrillic, Greek, CJK, Hangul, Arabic)
        // Lowercase basic Cyrillic (U+0410..U+042F) and Greek (U+0391..U+03A9)
        if (cp >= 0x0410 && cp <= 0x042F) cp += 0x20;
        else if (cp >= 0x0391 && cp <= 0x03A9 && cp != 0x03A2) cp += 0x20;
        append_utf8_cp(out, cp);
    }

    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

double score_track_candidate(const ResolvedTrack& target, const MatchCandidate& cand) {
    const std::string target_title = clean_match_text(target.title);
    const std::string cand_title = clean_match_text(cand.title);
    const std::string target_artist = clean_match_text(target.artist);
    const std::string cand_artist = clean_match_text(cand.artist);
    const std::string cand_uploader = clean_match_text(cand.uploader);

    if (target_title.empty() || cand_title.empty()) {
        return 0.0;
    }

    // 1. Hard reject on ambient / sleep / noise loops unless target asks for them.
    static constexpr std::array<std::string_view, 17> kAmbientRejects = {
        "1 hour", "2 hours", "3 hours", "8 hours", "10 hours", "12 hours", "100 hours",
        "deep sleep", "sleep music", "white noise", "rain sounds", "waterfall",
        "nature sounds", "relaxing sounds", "ambient sound", "binaural", "meditation"
    };
    for (std::string_view kw : kAmbientRejects) {
        if (cand_title.find(kw) != std::string::npos &&
            target_title.find(kw) == std::string::npos) {
            return 0.0;
        }
    }

    // 2. Hard reject if both have significant non-stopword tokens, share 0 common tokens,
    //    and neither cleaned title contains the other.
    const auto target_tokens = split_tokens(target_title);
    const auto cand_tokens = split_tokens(cand_title);
    const auto target_sig = significant_tokens(target_tokens);
    const auto cand_sig = significant_tokens(cand_tokens);

    if (!target_sig.empty() && !cand_sig.empty()) {
        bool has_common = false;
        for (const auto& t : target_sig) {
            if (cand_sig.count(t) > 0) {
                has_common = true;
                break;
            }
        }
        bool title_contained = (cand_title.find(target_title) != std::string::npos) ||
                               (target_title.find(cand_title) != std::string::npos);
        if (!has_common && !title_contained) {
            return 0.0;
        }
    }

    // 3. Duration sanity & scoring.
    double duration_score = 75.0;
    if (target.duration_seconds > 0 && cand.duration_seconds > 0) {
        int diff = std::abs(target.duration_seconds - cand.duration_seconds);
        double ratio = static_cast<double>(cand.duration_seconds) /
                       static_cast<double>(target.duration_seconds);
        if (diff > 90 && (ratio > 1.5 || ratio < 0.5)) {
            return 0.0;
        }
        if (diff <= 2)       duration_score = 100.0;
        else if (diff <= 5)  duration_score = 95.0;
        else if (diff <= 12) duration_score = 85.0;
        else if (diff <= 25) duration_score = 65.0;
        else if (diff <= 45) duration_score = 45.0;
        else                 duration_score = 20.0;
    }

    // 4. Title similarity score (0..100).
    double seq_sim = sequence_similarity(target_title, cand_title);
    double jac_sim = jaccard_token_similarity(target_tokens, cand_tokens);
    double title_score = std::max(seq_sim, jac_sim) * 100.0;

    // 5. Artist score (0..100).
    double artist_score = 50.0;
    if (!target_artist.empty()) {
        if (contains_whole_phrase(cand_artist, target_artist)) {
            artist_score = 100.0;
        } else if (contains_whole_phrase(cand_title, target_artist)) {
            artist_score = 95.0;
        } else if (contains_whole_phrase(cand_uploader, target_artist)) {
            artist_score = 90.0;
        } else {
            auto ta_tokens = split_tokens(target_artist);
            std::unordered_set<std::string> cand_pool;
            for (const auto& t : split_tokens(cand_artist)) cand_pool.insert(t);
            for (const auto& t : cand_tokens) cand_pool.insert(t);
            for (const auto& t : split_tokens(cand_uploader)) cand_pool.insert(t);

            size_t matched = 0;
            for (const auto& t : ta_tokens) {
                if (cand_pool.count(t) > 0) ++matched;
            }
            artist_score = ta_tokens.empty()
                ? 50.0
                : (static_cast<double>(matched) / static_cast<double>(ta_tokens.size())) * 85.0;
        }
    }

    // 6. Forbidden/requested version modifiers (whole-word/phrase match).
    static constexpr std::array<std::string_view, 25> kModifiers = {
        "remix", "live", "acoustic", "slowed", "reverb", "bassboosted", "bass boosted",
        "instrumental", "karaoke", "cover", "tribute", "extended", "speed up", "speedup",
        "sped up", "nightcore", "orchestral", "mashup", "parody", "clean", "radio edit",
        "demo", "snippet", "preview", "teaser"
    };
    double penalty = 0.0;
    double bonus = 0.0;
    for (std::string_view mod : kModifiers) {
        bool in_cand = contains_whole_phrase(cand_title, mod);
        bool in_target = contains_whole_phrase(target_title, mod);
        if (in_cand && !in_target) {
            penalty += 30.0;
        } else if (in_cand && in_target) {
            bonus += 15.0;
        }
    }

    // 7. Official / Topic / VEVO channel bonus.
    double official_bonus = 0.0;
    if (!cand_uploader.empty()) {
        if (cand_uploader.find("topic") != std::string::npos ||
            cand_uploader.find("vevo") != std::string::npos ||
            cand_uploader.find("official") != std::string::npos) {
            official_bonus = 8.0;
        }
    }

    double total = title_score * 0.45 +
                   artist_score * 0.30 +
                   duration_score * 0.25 -
                   penalty + bonus + official_bonus;
    return std::clamp(total, 0.0, 100.0);
}

std::vector<MatchCandidate> rank_track_candidates(const ResolvedTrack& target,
                                                  std::vector<MatchCandidate> candidates) {
    for (auto& cand : candidates) {
        cand.match_score = score_track_candidate(target, cand);
    }
    std::stable_sort(candidates.begin(), candidates.end(),
                     [](const MatchCandidate& a, const MatchCandidate& b) {
                         return a.match_score > b.match_score;
                     });
    return candidates;
}

} // namespace lr
