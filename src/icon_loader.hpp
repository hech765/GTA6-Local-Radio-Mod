#pragma once

#include "common.hpp"
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace lr {

// Decodes an in-memory PNG/JPEG/BMP image and center-crops/resizes it to 256x256 RGBA8 (kIconBytes).
// Returns empty vector if decoding fails.
std::vector<uint8_t> decode_image_to_256(const uint8_t* data, size_t len);

// Fast 64-bit FNV-1a hash of a 256x256 RGBA8 buffer (for cover-art texture caching).
uint64_t hash_icon_pixels(const std::vector<uint8_t>& px);

// Loads a station's icon (icon.png / logo.png / icon.jpg / logo.jpg) and center-crops/resizes to 256x256 RGBA8.
// If no valid image file exists, generates a crisp 256x256 RGBA8 vinyl/radio badge with a deterministic color palette.
std::vector<uint8_t> load_or_generate_station_icon(const std::filesystem::path& station_dir,
                                                   const std::string& station_name,
                                                   int station_index);

// Generates a crisp 256x256 RGBA8 circular Headphone app icon (matching GTA VI's in-game phone icon style).
std::vector<uint8_t> generate_headphone_icon_256();

} // namespace lr
