#pragma once

#include "common.hpp"
#include <filesystem>
#include <string>

namespace lr {

struct TrackTags {
    std::string title;
    std::string artist;
    bool has_replaygain = false;
    float replaygain_db = 0.0f; // track gain in dB (relative to -18 LUFS reference)
};

// Reads embedded metadata (ID3v2/ID3v1, FLAC/OGG Vorbis comments, MP4 ilst) with clean filename fallback.
TrackTags read_track_tags(const std::filesystem::path& file_path, const std::string& fallback_artist);

} // namespace lr
