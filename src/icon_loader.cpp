#include "icon_loader.hpp"
#include "../third_party/stb_image.h"

#include <cmath>

namespace lr {
namespace {

std::vector<uint8_t> resize_cover_256(const uint8_t* src, int sw, int sh) {
    std::vector<uint8_t> out(kIconBytes, 0);
    // Center square crop
    int side = std::min(sw, sh);
    int ox = (sw - side) / 2;
    int oy = (sh - side) / 2;

    for (int y = 0; y < kIconDim; ++y) {
        float fy = oy + (y + 0.5f) * (static_cast<float>(side) / kIconDim) - 0.5f;
        int y0 = std::clamp(static_cast<int>(std::floor(fy)), 0, sh - 1);
        int y1 = std::min(y0 + 1, sh - 1);
        float wy = fy - std::floor(fy);

        for (int x = 0; x < kIconDim; ++x) {
            float fx = ox + (x + 0.5f) * (static_cast<float>(side) / kIconDim) - 0.5f;
            int x0 = std::clamp(static_cast<int>(std::floor(fx)), 0, sw - 1);
            int x1 = std::min(x0 + 1, sw - 1);
            float wx = fx - std::floor(fx);

            const uint8_t* p00 = src + (y0 * sw + x0) * 4;
            const uint8_t* p10 = src + (y0 * sw + x1) * 4;
            const uint8_t* p01 = src + (y1 * sw + x0) * 4;
            const uint8_t* p11 = src + (y1 * sw + x1) * 4;
            uint8_t* dst = out.data() + (y * kIconDim + x) * 4;

            for (int c = 0; c < 4; ++c) {
                float top = p00[c] * (1.0f - wx) + p10[c] * wx;
                float bot = p01[c] * (1.0f - wx) + p11[c] * wx;
                float val = top * (1.0f - wy) + bot * wy;
                dst[c] = static_cast<uint8_t>(std::clamp(static_cast<int>(val + 0.5f), 0, 255));
            }
        }
    }
    return out;
}

// Clean procedural vinyl + neon ring badge (distinct accent color per station)
std::vector<uint8_t> generate_badge(const std::string& name, int index) {
    static constexpr uint8_t kPalette[][3] = {
        { 255,  72, 165 }, // Vice Pink
        {  38, 222, 245 }, // Miami Cyan
        { 255, 162,  46 }, // Sunset Orange
        { 148,  92, 255 }, // Electric Violet
        {  52, 232, 142 }, // Palm Mint
        { 255,  88,  88 }, // Coral Red
        { 255, 214,  64 }, // Gold
        {  82, 165, 255 }, // Ocean Blue
    };
    uint32_t h = joaat(name) ^ static_cast<uint32_t>(index * 2654435761u);
    const auto& col = kPalette[h % std::size(kPalette)];

    std::vector<uint8_t> px(kIconBytes, 0);
    constexpr float cx = 127.5f, cy = 127.5f;

    for (int y = 0; y < kIconDim; ++y) {
        for (int x = 0; x < kIconDim; ++x) {
            float dx = x - cx;
            float dy = y - cy;
            float r = std::sqrt(dx * dx + dy * dy);
            uint8_t* dst = px.data() + (y * kIconDim + x) * 4;

            if (r > 120.0f) {
                dst[0] = dst[1] = dst[2] = dst[3] = 0;
                continue;
            }

            // Smooth outer edge anti-aliasing
            float alpha = std::clamp(120.0f - r, 0.0f, 1.0f);
            float bg_r = 18.0f, bg_g = 20.0f, bg_b = 28.0f;

            // Vinyl grooves between r = 52 and r = 104
            if (r >= 52.0f && r <= 104.0f) {
                float groove = 0.5f + 0.5f * std::sin(r * 1.15f);
                float sheen = 0.12f * std::pow(std::fabs(dx - dy) / (r + 1.0f), 2.0f);
                float shade = 14.0f + groove * 10.0f + sheen * 70.0f;
                bg_r = shade; bg_g = shade; bg_b = shade + 6.0f;
            }

            // Neon outer ring (r = 106..115) & center label (r <= 46)
            if (r >= 106.0f && r <= 115.0f) {
                bg_r = col[0]; bg_g = col[1]; bg_b = col[2];
            } else if (r <= 46.0f) {
                float grad = 0.72f + 0.28f * (1.0f - r / 46.0f);
                bg_r = col[0] * grad; bg_g = col[1] * grad; bg_b = col[2] * grad;
                if (r <= 11.0f) {
                    bg_r = 18.0f; bg_g = 20.0f; bg_b = 26.0f; // spindle hole
                }
            }

            // Equalizer bars across the lower-center arc for visual polish
            int bar_idx = (x - 88) / 14;
            int bar_x = (x - 88) % 14;
            if (x >= 88 && x < 168 && bar_x >= 2 && bar_x <= 9 && r < 40.0f && r > 14.0f) {
                int bar_h = 12 + static_cast<int>(((h >> (bar_idx * 3)) & 7) * 2);
                if (y >= 128 - bar_h && y <= 128 + bar_h) {
                    bg_r = 250.0f; bg_g = 250.0f; bg_b = 255.0f;
                }
            }

            dst[0] = static_cast<uint8_t>(std::clamp(bg_r, 0.0f, 255.0f));
            dst[1] = static_cast<uint8_t>(std::clamp(bg_g, 0.0f, 255.0f));
            dst[2] = static_cast<uint8_t>(std::clamp(bg_b, 0.0f, 255.0f));
            dst[3] = static_cast<uint8_t>(alpha * 255.0f);
        }
    }
    return px;
}

} // namespace

std::vector<uint8_t> decode_image_to_256(const uint8_t* data, size_t len) {
    if (!data || len == 0 || len > 16 * 1024 * 1024) return {};
    int w = 0, h = 0, ch = 0;
    unsigned char* img = stbi_load_from_memory(data, static_cast<int>(len), &w, &h, &ch, 4);
    if (!img || w <= 0 || h <= 0) {
        if (img) stbi_image_free(img);
        return {};
    }
    auto resized = resize_cover_256(img, w, h);
    stbi_image_free(img);
    return resized;
}

uint64_t hash_icon_pixels(const std::vector<uint8_t>& px) {
    uint64_t h = 14695981039346656037ULL;
    for (uint8_t b : px) {
        h ^= b;
        h *= 1099511628211ULL;
    }
    return h;
}

std::vector<uint8_t> load_or_generate_station_icon(const std::filesystem::path& station_dir,
                                                   const std::string& station_name,
                                                   int station_index) {
    static constexpr const wchar_t* kNames[] = { L"icon.png", L"logo.png", L"icon.jpg", L"logo.jpg", L"icon.jpeg" };
    for (const wchar_t* fname : kNames) {
        auto p = station_dir / fname;
        std::error_code ec;
        if (!std::filesystem::is_regular_file(p, ec)) continue;
        std::ifstream f(p, std::ios::binary);
        if (!f) continue;
        std::vector<uint8_t> raw((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        auto resized = decode_image_to_256(raw.data(), raw.size());
        if (resized.size() == kIconBytes) {
            Logger::write("icon: loaded '%s' for station '%s'",
                          wide_to_utf8(p.filename().wstring()).c_str(), station_name.c_str());
            return resized;
        }
    }

    return generate_badge(station_name, station_index);
}

} // namespace lr
