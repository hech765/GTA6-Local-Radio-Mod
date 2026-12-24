#pragma once

#include "common.hpp"
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace lr {

struct TrackTags {
    std::string title;
    std::string artist;
    bool has_replaygain = false;
    float replaygain_db = 0.0f; // track gain in dB (relative to -18 LUFS reference)
};

// Reads embedded metadata (ID3v2/ID3v1, FLAC/OGG Vorbis comments, MP4 ilst) with clean filename fallback.
TrackTags read_track_tags(const std::filesystem::path& file_path, const std::string& fallback_artist);

// Extracts raw embedded album cover image bytes (JPEG/PNG/BMP) from MP3 (ID3v2 APIC/PIC),
// FLAC (PICTURE block), OGG/Opus (METADATA_BLOCK_PICTURE), or M4A/MP4 (covr atom),
// with optional sidecar album-folder fallback (cover.jpg/png, folder.jpg/png, front.jpg/png).
// Returns empty vector if no cover art is found.
std::vector<uint8_t> extract_track_cover_bytes(const std::filesystem::path& file_path,
                                               const std::filesystem::path& station_root = {});

} // namespace lr
