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

std::vector<uint8_t> generate_headphone_icon_256() {
    std::vector<uint8_t> out(kIconBytes, 0);
    const float cx = 127.5f, cy = 127.5f;

    auto blend = [&](int x, int y, uint8_t r, uint8_t g, uint8_t b, float a) {
        if (x < 0 || x >= 256 || y < 0 || y >= 256 || a <= 0.0f) return;
        a = std::clamp(a, 0.0f, 1.0f);
        size_t o = (static_cast<size_t>(y) * 256u + static_cast<size_t>(x)) * 4u;
        float dst_a = out[o + 3] / 255.0f;
        float out_a = a + dst_a * (1.0f - a);
        if (out_a <= 1e-5f) return;
        out[o + 0] = static_cast<uint8_t>(std::clamp((r * a + out[o + 0] * dst_a * (1.0f - a)) / out_a, 0.0f, 255.0f));
        out[o + 1] = static_cast<uint8_t>(std::clamp((g * a + out[o + 1] * dst_a * (1.0f - a)) / out_a, 0.0f, 255.0f));
        out[o + 2] = static_cast<uint8_t>(std::clamp((b * a + out[o + 2] * dst_a * (1.0f - a)) / out_a, 0.0f, 255.0f));
        out[o + 3] = static_cast<uint8_t>(std::clamp(out_a * 255.0f, 0.0f, 255.0f));
    };

    auto sd_rrect = [](float px, float py, float rx, float ry, float rw, float rh, float rad) {
        float bx = rx + rw * 0.5f, by = ry + rh * 0.5f;
        float qx = std::fabs(px - bx) - (rw * 0.5f - rad);
        float qy = std::fabs(py - by) - (rh * 0.5f - rad);
        float ox = std::max(qx, 0.0f), oy = std::max(qy, 0.0f);
        return std::sqrt(ox * ox + oy * oy) + std::min(std::max(qx, qy), 0.0f) - rad;
    };

    for (int y = 0; y < 256; ++y) {
        for (int x = 0; x < 256; ++x) {
            float fx = static_cast<float>(x);
            float fy = static_cast<float>(y);
            float dx = fx - cx;
            float dy = fy - cy;
            float dist = std::sqrt(dx * dx + dy * dy);

            // 1. Sleek circular app badge in GTA VI Vice City twilight palette (deep violet-indigo + pink/cyan rim)
            float bg_a = std::clamp(118.0f - dist, 0.0f, 1.0f);
            if (bg_a > 0.0f) {
                float ty = std::clamp((fy - 10.0f) / 236.0f, 0.0f, 1.0f);
                float tx = std::clamp((fx - 10.0f) / 236.0f, 0.0f, 1.0f);
                // Deep twilight indigo-violet diagonal gradient
                float br = 44.0f * (1.0f - ty) + 14.0f * ty + 18.0f * (1.0f - tx) * (1.0f - ty);
                float bg = 18.0f * (1.0f - ty) + 12.0f * ty + 12.0f * tx * ty;
                float bb = 78.0f * (1.0f - ty) + 34.0f * ty + 16.0f * tx;
                // Luminous Vice Sunset Pink -> Miami Cyan outer accent ring
                float ring = std::fabs(dist - 113.5f);
                if (ring < 3.6f) {
                    float ra = std::clamp(1.0f - ring / 3.6f, 0.0f, 1.0f) * 0.85f;
                    float rr = 255.0f * (1.0f - tx) +  44.0f * tx;
                    float rg =  62.0f * (1.0f - tx) + 230.0f * tx;
                    float rb = 157.0f * (1.0f - tx) + 245.0f * tx;
                    br = br * (1.0f - ra) + rr * ra;
                    bg = bg * (1.0f - ra) + rg * ra;
                    bb = bb * (1.0f - ra) + rb * ra;
                }
                blend(x, y,
                      static_cast<uint8_t>(std::clamp(br, 0.0f, 255.0f)),
                      static_cast<uint8_t>(std::clamp(bg, 0.0f, 255.0f)),
                      static_cast<uint8_t>(std::clamp(bb, 0.0f, 255.0f)),
                      bg_a);
            }

            // 2. Crisp white over-ear Studio Headphones logo
            float h_cov = 0.0f;

            // Headband arch centered at (127.5, 134), radius 62, thickness 15 (upper semicircle + side stems)
            float adx = fx - cx;
            float ady = fy - 134.0f;
            float adist = std::sqrt(adx * adx + ady * ady);
            if (ady <= 10.0f) {
                float band_d = std::fabs(adist - 62.0f) - 7.8f;
                if (ady > 0.0f) band_d = std::max(band_d, ady - 4.0f);
                h_cov = std::max(h_cov, std::clamp(0.7f - band_d, 0.0f, 1.0f));
            }
            // Inner cushion accent line on top of headband (Vice Sunset Pink)
            if (ady < -34.0f) {
                float pad_d = std::fabs(adist - 53.5f) - 2.6f;
                float pad_a = std::clamp(0.7f - pad_d, 0.0f, 1.0f) * 0.92f;
                if (pad_a > 0.0f) blend(x, y, 255, 62, 157, pad_a);
            }

            // Left & right earcup outer shells (rounded pills)
            float l_cup = sd_rrect(fx, fy, 52.0f, 122.0f, 28.0f, 56.0f, 12.5f);
            float r_cup = sd_rrect(fx, fy, 176.0f, 122.0f, 28.0f, 56.0f, 12.5f);
            h_cov = std::max(h_cov, std::clamp(0.7f - l_cup, 0.0f, 1.0f));
            h_cov = std::max(h_cov, std::clamp(0.7f - r_cup, 0.0f, 1.0f));

            // Inner ear cushions (Miami Cyan accent)
            float l_in = sd_rrect(fx, fy, 74.0f, 128.0f, 12.0f, 44.0f, 5.5f);
            float r_in = sd_rrect(fx, fy, 170.0f, 128.0f, 12.0f, 44.0f, 5.5f);
            float in_cov = std::max(std::clamp(0.7f - l_in, 0.0f, 1.0f),
                                    std::clamp(0.7f - r_in, 0.0f, 1.0f));

            if (h_cov > 0.0f) blend(x, y, 250, 248, 255, h_cov);
            if (in_cov > 0.0f) blend(x, y, 44, 230, 245, in_cov);
        }
    }
    return out;
}

} // namespace lr
