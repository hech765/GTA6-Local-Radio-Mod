#include "../src/audio_decoder.hpp"
#include "../src/common.hpp"
#include "../src/engine_hooks.hpp"
#include "../src/game.hpp"
#include "../src/icon_loader.hpp"
#include "../src/ring_buffer.hpp"
#include "../src/tags.hpp"

#include <cassert>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <vector>

namespace {

void write_test_wav(const std::filesystem::path& p, uint32_t rate, double sec, float amp) {
    uint32_t frames = static_cast<uint32_t>(rate * sec);
    uint32_t data_bytes = frames * 2 * sizeof(int16_t);
    uint32_t riff_size = 36 + data_bytes;

    std::ofstream f(p, std::ios::binary);
    assert(f.good());
    auto w16 = [&](uint16_t v) { f.write(reinterpret_cast<const char*>(&v), 2); };
    auto w32 = [&](uint32_t v) { f.write(reinterpret_cast<const char*>(&v), 4); };

    f.write("RIFF", 4); w32(riff_size); f.write("WAVE", 4);
    f.write("fmt ", 4); w32(16); w16(1); w16(2); w32(rate); w32(rate * 4); w16(4); w16(16);
    f.write("data", 4); w32(data_bytes);

    constexpr double kPi2 = 6.283185307179586;
    for (uint32_t i = 0; i < frames; ++i) {
        float s = amp * static_cast<float>(std::sin(kPi2 * 1000.0 * i / rate));
        int16_t pcm = static_cast<int16_t>(std::clamp(s, -1.0f, 1.0f) * 32767.0f);
        w16(static_cast<uint16_t>(pcm));
        w16(static_cast<uint16_t>(pcm));
    }
}

void test_hash_and_sha256() {
    assert(lr::joaat("vip_radio_custom") == 0xF60CF1EAu);
    assert(lr::joaat("vi_radio_station_name") == 0xDFA218BDu);

    const char* msg = "abc";
    auto d = lr::sha256(reinterpret_cast<const uint8_t*>(msg), 3);
    // SHA-256("abc") starts with ba7816bf 8f01cfea
    assert(d[0] == 0xba && d[1] == 0x78 && d[2] == 0x16 && d[3] == 0xbf);
    assert(d[4] == 0x8f && d[5] == 0x01 && d[6] == 0xcf && d[7] == 0xea);
    std::printf("[PASS] joaat & sha256\n");
}

void test_ring_buffer() {
    lr::StereoRingBuffer<4096> rb;
    std::vector<float> in(2048 * 2);
    for (size_t i = 0; i < 2048; ++i) {
        in[i * 2 + 0] = static_cast<float>(i) * 0.001f;
        in[i * 2 + 1] = -static_cast<float>(i) * 0.001f;
    }
    assert(rb.push(in.data(), 2048) == 2048);
    assert(rb.available() == 2048);

    float l[256], r[256], m[256];
    assert(rb.pop_planar(l, r, m, 256, 1.0f));
    assert(std::fabs(l[10] - 0.01f) < 1e-6f);
    assert(std::fabs(r[10] + 0.01f) < 1e-6f);
    assert(std::fabs(m[10]) < 1e-6f);

    rb.request_flush();
    assert(!rb.pop_planar(l, r, m, 256, 1.0f));
    assert(l[0] == 0.0f && r[0] == 0.0f);
    std::printf("[PASS] StereoRingBuffer\n");
}

void test_audio_decoder_and_loudness() {
    auto tmp = std::filesystem::temp_directory_path() / "lr_test_tone.wav";
    write_test_wav(tmp, 44100, 1.0, 0.25f);

    lr::AudioDecoder dec;
    assert(dec.open(tmp));
    assert(dec.duration_seconds() > 0.95 && dec.duration_seconds() < 1.05);

    std::vector<float> buf(4096 * 2);
    size_t total = 0;
    float peak = 0.0f;
    for (;;) {
        size_t n = dec.read_frames(buf.data(), 4096);
        if (n == 0) break;
        for (size_t i = 0; i < n * 2; ++i) peak = std::max(peak, std::fabs(buf[i]));
        total += n;
    }
    // 1.0 s resampled from 44.1 kHz -> 48.0 kHz
    assert(total >= 47000 && total <= 49000);
    assert(peak > 0.20f && peak < 0.30f);

    assert(dec.seek_seconds(0.5));
    size_t after_seek = dec.read_frames(buf.data(), 256);
    assert(after_seek == 256);
    dec.close();

    lr::LoudnessCache lc;
    float gain = lc.get_track_gain(tmp, false, 0.0f, -14.0f);
    // 0.25 amp 1 kHz sine is around -15 dBFS; K-weighting boosts 1 kHz slightly -> gain near 0.7..1.4
    assert(gain > 0.5f && gain < 2.0f);

    std::error_code ec;
    std::filesystem::remove(tmp, ec);
    std::printf("[PASS] AudioDecoder (44.1k->48k resample) & LoudnessCache (gain=%.3f)\n", gain);
}

void test_tags_and_icon() {
    auto tmp_dir = std::filesystem::temp_directory_path() / "lr_test_station";
    std::error_code ec;
    std::filesystem::create_directories(tmp_dir, ec);

    // Filename fallback "Artist - Title.mp3"
    auto fake_mp3 = tmp_dir / "Kavinsky - Nightcall.mp3";
    { std::ofstream f(fake_mp3, std::ios::binary); f << "dummy"; }
    auto tags = lr::read_track_tags(fake_mp3, "Synthwave FM");
    assert(tags.artist == "Kavinsky");
    assert(tags.title == "Nightcall");

    // Procedural icon badge generation
    auto px = lr::load_or_generate_station_icon(tmp_dir, "Synthwave FM", 0);
    assert(px.size() == lr::kIconBytes);
    bool has_opaque = false, has_transparent = false;
    for (size_t i = 3; i < px.size(); i += 4) {
        if (px[i] == 255) has_opaque = true;
        if (px[i] == 0) has_transparent = true;
    }
    assert(has_opaque && has_transparent);

    std::filesystem::remove_all(tmp_dir, ec);
    std::printf("[PASS] Tags & Procedural Icon\n");
}

void test_row_scan() {
    uint8_t table[2 * lr::game::ROW_SIZE]{};
    lr::game::wd(reinterpret_cast<uintptr_t>(table) + 0, 0x1111u);
    lr::game::wd(reinterpret_cast<uintptr_t>(table) + 4, 0x2222u);
    lr::game::w64(reinterpret_cast<uintptr_t>(table) + 8, 0x3333444455556666ULL);
    lr::game::wd(reinterpret_cast<uintptr_t>(table) + 16, 0x77u);

    uint8_t out[lr::game::ROW_SIZE]{};
    lr::engine::test_row_scan_entry(reinterpret_cast<uintptr_t>(table), 2, 0x1111u, reinterpret_cast<uintptr_t>(out));
    assert(lr::game::rd(reinterpret_cast<uintptr_t>(out) + 0) == 0x1111u);
    assert(lr::game::rd(reinterpret_cast<uintptr_t>(out) + 4) == 0x2222u);
    assert(lr::game::r64(reinterpret_cast<uintptr_t>(out) + 8) == 0x3333444455556666ULL);

    std::memset(out, 0x5A, sizeof(out));
    lr::engine::test_row_scan_entry(reinterpret_cast<uintptr_t>(table), 2, 0x9999u, reinterpret_cast<uintptr_t>(out));
    assert(lr::game::rd(reinterpret_cast<uintptr_t>(out) + 4) == lr::game::NO_TEXT_KEY);
    std::printf("[PASS] RowScan hook logic\n");
}

// Valid 1x1 solid red PNG (RGB 255, 0, 0)
const std::vector<uint8_t>& tiny_red_png() {
    static const std::vector<uint8_t> kPng = {
        0x89,0x50,0x4E,0x47,0x0D,0x0A,0x1A,0x0A, 0x00,0x00,0x00,0x0D,0x49,0x48,0x44,0x52,
        0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x01, 0x08,0x02,0x00,0x00,0x00,0x90,0x77,0x53,
        0xDE,0x00,0x00,0x00,0x0C,0x49,0x44,0x41, 0x54,0x78,0x9C,0x63,0xF8,0xCF,0xC0,0x00,
        0x00,0x03,0x01,0x01,0x00,0x18,0xDD,0x8D, 0xB0,0x00,0x00,0x00,0x00,0x49,0x45,0x4E,
        0x44,0xAE,0x42,0x60,0x82
    };
    return kPng;
}

void push_be32(std::vector<uint8_t>& b, uint32_t v) {
    b.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
    b.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    b.push_back(static_cast<uint8_t>(v & 0xFF));
}

void push_syncsafe(std::vector<uint8_t>& b, uint32_t v) {
    b.push_back(static_cast<uint8_t>((v >> 21) & 0x7F));
    b.push_back(static_cast<uint8_t>((v >> 14) & 0x7F));
    b.push_back(static_cast<uint8_t>((v >> 7) & 0x7F));
    b.push_back(static_cast<uint8_t>(v & 0x7F));
}

void test_embedded_album_covers_and_view_steer() {
    auto tmp_dir = std::filesystem::temp_directory_path() / "lr_test_covers";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    std::filesystem::create_directories(tmp_dir / "AlbumSub", ec);
    const auto& png = tiny_red_png();

    // 1. MP3 with ID3v2.3 APIC frame (Front Cover = 3)
    {
        std::vector<uint8_t> apic;
        apic.push_back(0); // ISO-8859-1
        const char* mime = "image/png";
        apic.insert(apic.end(), mime, mime + std::strlen(mime) + 1);
        apic.push_back(3); // Front Cover
        apic.push_back(0); // Empty desc
        apic.insert(apic.end(), png.begin(), png.end());

        std::vector<uint8_t> file = { 'I', 'D', '3', 3, 0, 0 };
        push_syncsafe(file, static_cast<uint32_t>(10 + apic.size()));
        file.insert(file.end(), { 'A', 'P', 'I', 'C' });
        push_be32(file, static_cast<uint32_t>(apic.size()));
        file.insert(file.end(), { 0, 0 });
        file.insert(file.end(), apic.begin(), apic.end());

        auto p = tmp_dir / "track.mp3";
        std::ofstream f(p, std::ios::binary);
        f.write(reinterpret_cast<const char*>(file.data()), static_cast<std::streamsize>(file.size()));
        f.close();

        auto got = lr::extract_track_cover_bytes(p, tmp_dir);
        assert(got == png);
        auto px = lr::decode_image_to_256(got.data(), got.size());
        assert(px.size() == lr::kIconBytes);
        assert(px[0] == 255 && px[1] == 0 && px[2] == 0 && px[3] == 255);
        assert(lr::hash_icon_pixels(px) != 0);
    }

    // 2. FLAC with METADATA_BLOCK_PICTURE (type 6)
    {
        std::vector<uint8_t> pic;
        push_be32(pic, 3); // Front Cover
        push_be32(pic, 9);
        const char* mime = "image/png";
        pic.insert(pic.end(), mime, mime + 9);
        push_be32(pic, 0); // desc
        push_be32(pic, 1); push_be32(pic, 1); push_be32(pic, 24); push_be32(pic, 0);
        push_be32(pic, static_cast<uint32_t>(png.size()));
        pic.insert(pic.end(), png.begin(), png.end());

        std::vector<uint8_t> file = { 'f', 'L', 'a', 'C' };
        uint32_t plen = static_cast<uint32_t>(pic.size());
        file.push_back(0x80 | 6); // last=1, type=6
        file.push_back(static_cast<uint8_t>((plen >> 16) & 0xFF));
        file.push_back(static_cast<uint8_t>((plen >> 8) & 0xFF));
        file.push_back(static_cast<uint8_t>(plen & 0xFF));
        file.insert(file.end(), pic.begin(), pic.end());

        auto p = tmp_dir / "track.flac";
        std::ofstream f(p, std::ios::binary);
        f.write(reinterpret_cast<const char*>(file.data()), static_cast<std::streamsize>(file.size()));
        f.close();

        auto got = lr::extract_track_cover_bytes(p, tmp_dir);
        assert(got == png);
    }

    // 3. MP4/M4A with moov -> udta -> meta -> ilst -> covr -> data
    {
        auto wrap = [](const char* id, const std::vector<uint8_t>& body) {
            std::vector<uint8_t> box;
            push_be32(box, static_cast<uint32_t>(8 + body.size()));
            box.insert(box.end(), id, id + 4);
            box.insert(box.end(), body.begin(), body.end());
            return box;
        };
        std::vector<uint8_t> data_body = { 0,0,0,14, 0,0,0,0 }; // PNG type=14
        data_body.insert(data_body.end(), png.begin(), png.end());
        auto covr = wrap("covr", wrap("data", data_body));
        auto ilst = wrap("ilst", covr);
        std::vector<uint8_t> meta_body = { 0,0,0,0 }; // version+flags
        meta_body.insert(meta_body.end(), ilst.begin(), ilst.end());
        auto moov = wrap("moov", wrap("udta", wrap("meta", meta_body)));

        auto p = tmp_dir / "track.m4a";
        std::ofstream f(p, std::ios::binary);
        f.write(reinterpret_cast<const char*>(moov.data()), static_cast<std::streamsize>(moov.size()));
        f.close();

        auto got = lr::extract_track_cover_bytes(p, tmp_dir);
        assert(got == png);
    }

    // 4. Album subfolder sidecar cover.png fallback
    {
        auto p = tmp_dir / "AlbumSub" / "untagged.mp3";
        { std::ofstream f(p, std::ios::binary); f << "dummy"; }
        auto cov = tmp_dir / "AlbumSub" / "cover.png";
        { std::ofstream f(cov, std::ios::binary); f.write(reinterpret_cast<const char*>(png.data()), static_cast<std::streamsize>(png.size())); }
        auto got = lr::extract_track_cover_bytes(p, tmp_dir);
        assert(got == png);
    }

    // 5. Safe wheel view descriptor steering
    {
        uintptr_t view[4] = { 0, 123, 456, 0x1111 };
        uintptr_t v = reinterpret_cast<uintptr_t>(view);
        assert(lr::engine::test_steer_view(v, 0x1111, 0x2222) == 0x2222);
        assert(view[3] == 0x2222);
        assert(lr::engine::test_steer_view(v, 0x2222, 0x1111) == 0x1111);
        assert(view[3] == 0x1111);
        view[3] = 0x9999; // changed under us -> must stop and leave untouched
        assert(lr::engine::test_steer_view(v, 0x1111, 0x2222) == 0);
        assert(view[3] == 0x9999);
    }

    std::filesystem::remove_all(tmp_dir, ec);
    std::printf("[PASS] Embedded Album Covers (MP3/FLAC/M4A/sidecar) & View Steer\n");
}

} // namespace

int main() {
    test_hash_and_sha256();
    test_ring_buffer();
    test_audio_decoder_and_loudness();
    test_tags_and_icon();
    test_row_scan();
    test_embedded_album_covers_and_view_steer();
    std::printf("ALL TESTS PASSED!\n");
    return 0;
}
