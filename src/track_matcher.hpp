#pragma once

#include <string>
#include <vector>

namespace lr {

struct ResolvedTrack {
    std::string id;
    std::string title;
    std::string artist;
    std::string album;
    std::string cover_url;
    std::string source_url;
    std::string youtube_video_id;
    std::string direct_audio_url;
    std::string direct_audio_ext;
    std::string provider;
    int duration_seconds = 0;
};

struct MatchCandidate {
    std::string title;
    std::string artist;
    std::string uploader;
    std::string video_id;
    std::string stream_url;
    std::string cover_url;
    int duration_seconds = 0;
    double match_score = 0.0;
};

constexpr double kTrackMatchThreshold = 70.0;

// Normalize text for track matching: lowercase, fold common UTF-8 diacritics to ASCII,
// replace punctuation with spaces, and collapse consecutive whitespace.
std::string clean_match_text(const std::string& text);

// Compute a 0..100 confidence score for how well `cand` matches `target`.
// Returns 0.0 on hard rejections (ambient/noise loops, zero significant token overlap,
// or severe duration mismatch).
double score_track_candidate(const ResolvedTrack& target, const MatchCandidate& cand);

// Score each candidate against `target` (populating `match_score`) and return them sorted
// in descending order of `match_score`.
std::vector<MatchCandidate> rank_track_candidates(const ResolvedTrack& target,
                                                  std::vector<MatchCandidate> candidates);

} // namespace lr
