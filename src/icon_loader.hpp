#pragma once

#include "common.hpp"
#include <filesystem>
#include <string>
#include <vector>

namespace lr {

// Loads a station's icon (icon.png / logo.png / icon.jpg / logo.jpg) and center-crops/resizes to 256x256 RGBA8.
// If no valid image file exists, generates a crisp 256x256 RGBA8 vinyl/radio badge with a deterministic color palette.
std::vector<uint8_t> load_or_generate_station_icon(const std::filesystem::path& station_dir,
                                                   const std::string& station_name,
                                                   int station_index);

} // namespace lr
