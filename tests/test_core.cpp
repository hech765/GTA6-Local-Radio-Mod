#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#undef WIN32_LEAN_AND_MEAN
#undef NOMINMAX

#include "../src/audio_decoder.hpp"
#include "../src/common.hpp"
#include "../src/direct_resolver.hpp"
#include "../src/engine_hooks.hpp"
#include "../src/game.hpp"
#include "../src/hook.hpp"
#include "../src/http_client.hpp"
#include "../src/icon_loader.hpp"
#include "../src/json_min.hpp"
#include "../src/ring_buffer.hpp"
#include "../src/sabrina_sync.hpp"
#include "../src/tags.hpp"
#include "../src/track_matcher.hpp"

#include <atomic>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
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
        in[i * 2 + 0] = 1.0f;
        in[i * 2 + 1] = -1.0f;
    }
    assert(rb.push(in.data(), 2048) == 2048);
    assert(rb.available() == 2048);

    // Block 0 (frames 0..255): smooth 12ms fade-in (576 frames) starts near 0 -> no click!
    float l[256], r[256], m[256];
    assert(rb.pop_planar(l, r, m, 256, 1.0f));
    assert(l[0] > 0.0f && l[0] < 0.01f);
    assert(l[255] > l[0] && l[255] < 0.55f);
    assert(std::fabs(m[10]) < 1e-6f);

    // Block 1 (256..511) + Block 2 (512..767): finishes fade-in and reaches exact steady-state 1.0f / -1.0f
    assert(rb.pop_planar(l, r, m, 256, 1.0f));
    assert(rb.pop_planar(l, r, m, 256, 1.0f));
    assert(std::fabs(l[200] - 1.0f) < 1e-6f);
    assert(std::fabs(r[200] + 1.0f) < 1e-6f);
    assert(std::fabs(m[200]) < 1e-6f);

    // Flush mid-signal: smoothly fades from last_out (1.0 / -1.0) down to 0.0 over 256 frames (no pop!)
    rb.request_flush();
    assert(!rb.pop_planar(l, r, m, 256, 1.0f));
    assert(l[0] > 0.98f && l[0] < 1.0f);
    assert(l[127] > 0.45f && l[127] < 0.55f);
    assert(std::fabs(l[255]) < 1e-6f && std::fabs(r[255]) < 1e-6f);

    // Subsequent block after fade-out is pure silence
    assert(!rb.pop_planar(l, r, m, 256, 1.0f));
    assert(l[0] == 0.0f && r[0] == 0.0f && l[255] == 0.0f);
    std::printf("[PASS] StereoRingBuffer (click-free fade-in & fade-out ramp)\n");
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

void test_json_min() {
    using namespace lr::json;

    // 1. Complex nested object, arrays, primitives, numbers, unicode & surrogate pairs
    const std::string doc = R"JSON({
        "str": "hello \"world\" \\ \/ \b\f\n\r\t",
        "unicode": "caf\u00e9 \u4e2d \uD83D\uDE00",
        "int_pos": 42,
        "int_neg": -17,
        "flt": 3.25,
        "sci_neg": -1.5e-2,
        "sci_pos": 2E+3,
        "zero": 0,
        "t": true,
        "f": false,
        "n": null,
        "empty_obj": {},
        "empty_arr": [],
        "nested": {
            "arr": [1, "two", {"k": true}, [null, false]]
        }
    })JSON";

    Value v;
    assert(parse(doc, v));
    assert(v.is_object());
    assert(v.get_str("str") == "hello \"world\" \\ / \b\f\n\r\t");
    // "caf\u00e9 \u4e2d \uD83D\uDE00" -> UTF-8 bytes
    const std::string expected_u = "caf\xC3\xA9 \xE4\xB8\xAD \xF0\x9F\x98\x80";
    assert(v.get_str("unicode") == expected_u);
    assert(v.get_int("int_pos") == 42);
    assert(v.get_int("int_neg") == -17);
    assert(std::fabs(v.get_num("flt") - 3.25) < 1e-9);
    assert(std::fabs(v.get_num("sci_neg") - (-0.015)) < 1e-9);
    assert(std::fabs(v.get_num("sci_pos") - 2000.0) < 1e-9);
    assert(v.get_int("zero", 99) == 0);
    assert(v.get_bool("t") == true);
    assert(v.get_bool("f", true) == false);
    assert(v.get("n") != nullptr && v.get("n")->is_null());
    assert(v.get("empty_obj") != nullptr && v.get("empty_obj")->is_object() && v.get("empty_obj")->obj.empty());
    assert(v.get("empty_arr") != nullptr && v.get("empty_arr")->is_array() && v.get("empty_arr")->arr.empty());

    // Fallback defaults on missing / wrong-type keys
    assert(v.get_str("missing", "def") == "def");
    assert(v.get_str("int_pos", "def") == "def");
    assert(v.get_bool("str", true) == true);
    assert(v.get_int("str", 77) == 77);
    assert(std::fabs(v.get_num("t", 1.25) - 1.25) < 1e-9);

    const Value* nested = v.get("nested");
    assert(nested && nested->is_object());
    const Value* arr = nested->get("arr");
    assert(arr && arr->is_array() && arr->arr.size() == 4);
    assert(arr->arr[0].is_number() && arr->arr[0].num == 1.0);
    assert(arr->arr[1].is_string() && arr->arr[1].str == "two");
    assert(arr->arr[2].is_object() && arr->arr[2].get_bool("k") == true);
    assert(arr->arr[3].is_array() && arr->arr[3].arr[0].is_null() && !arr->arr[3].arr[1].b);

    // 2. Value reset on re-parse
    assert(parse("[10, 20]", v));
    assert(v.is_array() && v.obj.empty() && v.arr.size() == 2);

    // 3. escape_string round-trip including control characters
    std::string raw = "A\"B\\C\b\f\n\r\t";
    raw.push_back(static_cast<char>(0x01));
    raw.push_back(static_cast<char>(0x1F));
    raw += expected_u;
    std::string escaped = escape_string(raw);
    assert(escaped.find("\\u0001") != std::string::npos);
    assert(escaped.find("\\u001f") != std::string::npos);
    Value roundtrip;
    assert(parse(escaped, roundtrip));
    assert(roundtrip.is_string() && roundtrip.str == raw);

    // 4. Malformed inputs must be rejected
    const char* bad_inputs[] = {
        "",
        "   ",
        "{",
        "[1, 2,]",
        "{\"a\": 1,}",
        "{\"a\": 1} trailing",
        "\"unterminated",
        "\"bad\\xescape\"",
        "\"bad\\u123\"",
        "\"bad\\uZZZZ\"",
        "\"raw\nnewline\"",
        "\"raw\ttab\"",
        "01",
        "-",
        "1.",
        "1e",
        "1e+",
        "tru",
        "nul",
        "NaN",
        "Infinity",
        "{1: 2}",
    };
    for (const char* bad : bad_inputs) {
        Value bv;
        assert(!parse(bad, bv));
    }

    // Excessive nesting depth (> 64) rejected safely
    std::string deep(70, '[');
    deep.append(70, ']');
    Value dv;
    assert(!parse(deep, dv));

    std::printf("[PASS] json_min (parsing, unicode, escaping, malformed rejection)\n");
}

void test_links_and_platform_classification() {
    using lr::LinkPlatform;

    // Spotify
    assert(lr::classify_stream_url("https://open.spotify.com/track/4cOdK2wGLETKBW3PvgPWqT") == LinkPlatform::Spotify);
    assert(lr::classify_stream_url("https://open.spotify.com/playlist/37i9dQZF1DXdLEN7aqioXM?si=abc") == LinkPlatform::Spotify);
    assert(lr::classify_stream_url("https://play.spotify.com/album/123456") == LinkPlatform::Spotify);
    assert(lr::classify_stream_url("https://spotify.link/abc123") == LinkPlatform::Spotify);
    assert(lr::classify_stream_url("spotify:track:4cOdK2wGLETKBW3PvgPWqT") == LinkPlatform::Spotify);
    assert(lr::classify_stream_url("HTTPS://OPEN.SPOTIFY.COM/track/4cOdK2wGLETKBW3PvgPWqT") == LinkPlatform::Spotify);

    // Apple Music
    assert(lr::classify_stream_url("https://music.apple.com/us/album/after-hours/1499378108") == LinkPlatform::AppleMusic);
    assert(lr::classify_stream_url("https://music.apple.com/us/playlist/synthwave/pl.u-123") == LinkPlatform::AppleMusic);

    // YouTube Music & YouTube
    assert(lr::classify_stream_url("https://music.youtube.com/watch?v=dQw4w9WgXcQ") == LinkPlatform::YouTubeMusic);
    assert(lr::classify_stream_url("https://music.youtube.com/playlist?list=RDCLAK5uy_abc") == LinkPlatform::YouTubeMusic);
    assert(lr::classify_stream_url("https://www.youtube.com/watch?v=dQw4w9WgXcQ") == LinkPlatform::YouTube);
    assert(lr::classify_stream_url("https://youtube.com/playlist?list=PL12345") == LinkPlatform::YouTube);
    assert(lr::classify_stream_url("https://m.youtube.com/watch?v=dQw4w9WgXcQ") == LinkPlatform::YouTube);
    assert(lr::classify_stream_url("https://youtu.be/dQw4w9WgXcQ?t=10") == LinkPlatform::YouTube);

    // Tidal
    assert(lr::classify_stream_url("https://tidal.com/browse/track/12345678") == LinkPlatform::Tidal);
    assert(lr::classify_stream_url("https://www.tidal.com/browse/album/87654321") == LinkPlatform::Tidal);
    assert(lr::classify_stream_url("https://listen.tidal.com/playlist/abc-def-123") == LinkPlatform::Tidal);

    // Deezer
    assert(lr::classify_stream_url("https://deezer.com/track/3135556") == LinkPlatform::Deezer);
    assert(lr::classify_stream_url("https://www.deezer.com/album/302127") == LinkPlatform::Deezer);
    assert(lr::classify_stream_url("https://www.deezer.com/us/playlist/908622995") == LinkPlatform::Deezer);
    assert(lr::classify_stream_url("https://deezer.com/en/track/3135556?utm_source=copy") == LinkPlatform::Deezer);
    assert(lr::classify_stream_url("https://deezer.page.link/abc123XYZ") == LinkPlatform::Deezer);
    assert(lr::classify_stream_url("https://link.deezer.com/s/30aBcDeFgHiJ") == LinkPlatform::Deezer);
    assert(lr::classify_stream_url("HTTPS://WWW.DEEZER.COM/fr/album/302127") == LinkPlatform::Deezer);
    assert(std::strcmp(lr::platform_name(LinkPlatform::Deezer), "deezer") == 0);

    // Qobuz
    assert(lr::classify_stream_url("https://open.qobuz.com/track/12345678") == LinkPlatform::Qobuz);
    assert(lr::classify_stream_url("https://play.qobuz.com/album/abcdef12345") == LinkPlatform::Qobuz);
    assert(lr::classify_stream_url("https://www.qobuz.com/us-en/album/example/012345") == LinkPlatform::Qobuz);
    assert(std::strcmp(lr::platform_name(LinkPlatform::Qobuz), "qobuz") == 0);

    // Plex
    assert(lr::classify_stream_url("plex://playlist/42") == LinkPlatform::Plex);
    assert(lr::classify_stream_url("plex://album/100") == LinkPlatform::Plex);
    assert(lr::classify_stream_url("plex://track/200?X-Plex-Token=abc") == LinkPlatform::Plex);
    assert(lr::classify_stream_url("plex://artist/300") == LinkPlatform::Plex);
    assert(lr::classify_stream_url("https://app.plex.tv/desktop/#!/server/abc/playlist?key=%2Fplaylists%2F42") == LinkPlatform::Plex);
    assert(lr::classify_stream_url("http://192.168.1.50:32400/playlists/42/items") == LinkPlatform::Plex);
    assert(lr::classify_stream_url("http://127.0.0.1:8080/library/metadata/100") == LinkPlatform::Plex);
    assert(std::strcmp(lr::platform_name(LinkPlatform::Plex), "plex") == 0);
    assert(lr::classify_stream_url("plex://invalid/42") == LinkPlatform::Unknown);
    assert(lr::classify_stream_url("plex://playlist/notdigits") == LinkPlatform::Unknown);

    // Unsupported / invalid
    assert(lr::classify_stream_url("") == LinkPlatform::Unknown);
    assert(lr::classify_stream_url("   ") == LinkPlatform::Unknown);
    assert(lr::classify_stream_url("https://open.spotify.com/") == LinkPlatform::Unknown);
    assert(lr::classify_stream_url("https://open.spotify.com") == LinkPlatform::Unknown);
    assert(lr::classify_stream_url("https://www.deezer.com/") == LinkPlatform::Unknown);
    assert(lr::classify_stream_url("https://deezer.com") == LinkPlatform::Unknown);
    assert(lr::classify_stream_url("https://deezer.page.link/") == LinkPlatform::Unknown);
    assert(lr::classify_stream_url("https://link.deezer.com/") == LinkPlatform::Unknown);
    assert(lr::classify_stream_url("https://example.com/track/123") == LinkPlatform::Unknown);
    assert(lr::classify_stream_url("https://soundcloud.com/artist/track") == LinkPlatform::Unknown);
    assert(lr::classify_stream_url("ftp://open.spotify.com/track/123") == LinkPlatform::Unknown);
    assert(lr::classify_stream_url("https://user@open.spotify.com/track/123") == LinkPlatform::Unknown);
    assert(lr::classify_stream_url("https://open.spotify.com/track/123 extra") == LinkPlatform::Unknown);
    assert(lr::classify_stream_url("spotify:invalid:123") == LinkPlatform::Unknown);
    assert(lr::classify_stream_url("not a url at all") == LinkPlatform::Unknown);

    // Quality mapping & session IDs
    assert(lr::resolve_quality_id("mp3", 320) == "mp3_320");
    assert(lr::resolve_quality_id("mp3", 256) == "mp3_256");
    assert(lr::resolve_quality_id("mp3", 192) == "mp3_192");
    assert(lr::resolve_quality_id("flac", 320) == "flac");
    assert(lr::resolve_quality_id("m4a", 320) == "aac_256");
    assert(lr::resolve_quality_id("aac", 256) == "aac_256");
    assert(lr::resolve_quality_id("opus", 320) == "original");
    assert(lr::resolve_quality_id("mp3_256", 320) == "mp3_256");

    assert(lr::is_valid_session_id("lr_0123456789abcdef"));
    assert(lr::is_valid_session_id("abcDEF_09-12"));
    assert(!lr::is_valid_session_id("short"));
    assert(!lr::is_valid_session_id("bad session!"));
    assert(!lr::is_valid_session_id(std::string(65, 'a')));
    assert(lr::is_valid_session_id(lr::generate_session_id()));

    // parse_links_file & station_has_stream_links
    auto tmp_dir = std::filesystem::temp_directory_path() / "lr_test_links";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    std::filesystem::create_directories(tmp_dir, ec);

    assert(!lr::station_has_stream_links(tmp_dir));

    auto links_path = tmp_dir / "links.txt";
    // Only comments / blanks / unsupported URLs -> station_has_stream_links == false
    {
        std::ofstream f(links_path, std::ios::binary);
        f << "# comment line\r\n; semicolon comment\r\n\r\nhttps://example.com/nope\r\n";
    }
    assert(!lr::station_has_stream_links(tmp_dir));

    // UTF-8 BOM + mixed platforms + comments + unsupported + duplicates (incl. spotify: URI dup)
    {
        std::ofstream f(links_path, std::ios::binary);
        f << "\xEF\xBB\xBF"
          << "# Vice City playlist\r\n"
          << "  https://open.spotify.com/track/4cOdK2wGLETKBW3PvgPWqT  \r\n"
          << "spotify:track:4cOdK2wGLETKBW3PvgPWqT\n"
          << "\n"
          << "; ignored\n"
          << "https://unsupported.example.org/song/1\n"
          << "https://music.apple.com/us/album/test/12345\r\n"
          << "https://music.youtube.com/watch?v=abc123\n"
          << "https://youtu.be/xyz789\n"
          << "https://listen.tidal.com/playlist/my-pl\n"
          << "https://www.deezer.com/us/playlist/908622995\n"
          << "https://www.deezer.com/\n"
          << "https://www.deezer.com/us/playlist/908622995\n"
          << "https://music.apple.com/us/album/test/12345\n";
    }

    assert(lr::station_has_stream_links(tmp_dir));
    auto parsed = lr::parse_links_file(links_path);
    assert(parsed.size() == 6);
    assert(parsed[0].platform == LinkPlatform::Spotify && parsed[0].url == "https://open.spotify.com/track/4cOdK2wGLETKBW3PvgPWqT");
    assert(parsed[1].platform == LinkPlatform::AppleMusic && parsed[1].url == "https://music.apple.com/us/album/test/12345");
    assert(parsed[2].platform == LinkPlatform::YouTubeMusic && parsed[2].url == "https://music.youtube.com/watch?v=abc123");
    assert(parsed[3].platform == LinkPlatform::YouTube && parsed[3].url == "https://youtu.be/xyz789");
    assert(parsed[4].platform == LinkPlatform::Tidal && parsed[4].url == "https://listen.tidal.com/playlist/my-pl");
    assert(parsed[5].platform == LinkPlatform::Deezer && parsed[5].url == "https://www.deezer.com/us/playlist/908622995");

    std::filesystem::remove_all(tmp_dir, ec);
    std::printf("[PASS] links.txt parsing, platform classification, quality & session helpers\n");
}

void test_synced_store_and_sanitize_filename() {
    // 1. Filename sanitization
    assert(lr::sanitize_filename("Kavinsky - Nightcall") == "Kavinsky - Nightcall");
    assert(lr::sanitize_filename("Bad:Name/With\\Illegal*?\"<>|Chars") == "Bad_Name_With_Illegal_Chars");
    assert(lr::sanitize_filename("   ...leading and trailing...   ") == "leading and trailing");
    assert(lr::sanitize_filename("Multiple    Spaces   Here") == "Multiple Spaces Here");
    assert(lr::sanitize_filename("...") == "track");
    assert(lr::sanitize_filename("") == "track");
    assert(lr::sanitize_filename("CON") == "_CON");
    assert(lr::sanitize_filename("nul.mp3") == "_nul.mp3");
    assert(lr::sanitize_filename("COM1") == "_COM1");
    assert(lr::sanitize_filename("LPT9") == "_LPT9");

    // UTF-8 safe truncation: 3-byte char "\xE4\xB8\xAD" repeated 5 times = 15 bytes; max_len=10 -> 9 bytes (3 chars)
    std::string utf8_five = "\xE4\xB8\xAD\xE4\xB8\xAD\xE4\xB8\xAD\xE4\xB8\xAD\xE4\xB8\xAD";
    std::string trunc = lr::sanitize_filename(utf8_five, 10);
    assert(trunc.size() == 9);
    assert(trunc == "\xE4\xB8\xAD\xE4\xB8\xAD\xE4\xB8\xAD");

    // 2. SyncedTrackStore persistence & deduplication
    auto tmp_dir = std::filesystem::temp_directory_path() / "lr_test_synced_store";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    std::filesystem::create_directories(tmp_dir / "stream_cache", ec);

    auto tsv = tmp_dir / ".sabrina_synced.tsv";
    lr::SyncedTrackStore store;
    store.load(tsv);
    assert(store.size() == 0);

    // Record track 1 whose file exists and is non-empty
    auto rel1 = std::filesystem::path("stream_cache") / "Artist - Song 1.mp3";
    { std::ofstream f(tmp_dir / rel1, std::ios::binary); f << "ID3_AUDIO_BYTES"; }
    assert(store.record("spotify:trk1", rel1));
    assert(store.is_synced("spotify:trk1", tmp_dir));

    // Record track 2 whose file is missing -> is_synced must be false
    auto rel2 = std::filesystem::path("stream_cache") / "Missing.mp3";
    assert(store.record("spotify:trk2", rel2));
    assert(!store.is_synced("spotify:trk2", tmp_dir));

    // Record track 3 whose file exists but is 0 bytes -> is_synced must be false
    auto rel3 = std::filesystem::path("stream_cache") / "Empty.mp3";
    { std::ofstream f(tmp_dir / rel3, std::ios::binary); }
    assert(store.record("spotify:trk3", rel3));
    assert(!store.is_synced("spotify:trk3", tmp_dir));

    // Duplicate key overwrites cleanly without growing store size
    assert(store.record("spotify:trk1", rel1));
    assert(store.size() == 3);
    assert(!std::filesystem::exists(tmp_dir / ".sabrina_synced.tsv.tmp", ec));

    // Reload from disk into a fresh SyncedTrackStore
    lr::SyncedTrackStore reloaded;
    reloaded.load(tsv);
    assert(reloaded.size() == 3);
    assert(reloaded.is_synced("spotify:trk1", tmp_dir));
    assert(!reloaded.is_synced("spotify:trk2", tmp_dir));
    assert(!reloaded.is_synced("spotify:trk3", tmp_dir));

    std::filesystem::remove_all(tmp_dir, ec);
    std::printf("[PASS] SyncedTrackStore persistence/dedup & sanitize_filename\n");
}

// ---- Minimal Winsock loopback HTTP/1.1 mock server for end-to-end SabrinaSync tests ----

struct RecordedRequest {
    std::string method;
    std::string path;
    std::string session_header;
    std::string body;
};

class MockSabrinaServer {
public:
    MockSabrinaServer() = default;
    ~MockSabrinaServer() { stop(); }

    bool start() {
        WSADATA wsa{};
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return false;
        wsa_ok_ = true;

        listen_sock_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listen_sock_ == INVALID_SOCKET) return false;

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0; // ephemeral port

        if (bind(listen_sock_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) return false;
        int alen = sizeof(addr);
        if (getsockname(listen_sock_, reinterpret_cast<sockaddr*>(&addr), &alen) != 0) return false;
        port_ = ntohs(addr.sin_port);

        if (listen(listen_sock_, 16) != 0) return false;

        running_.store(true);
        thread_ = std::thread([this]() { serve_loop(); });
        return true;
    }

    void stop() {
        running_.store(false);
        if (listen_sock_ != INVALID_SOCKET) {
            closesocket(listen_sock_);
            listen_sock_ = INVALID_SOCKET;
        }
        if (thread_.joinable()) thread_.join();
        if (wsa_ok_) {
            WSACleanup();
            wsa_ok_ = false;
        }
    }

    std::string base_url() const {
        return "http://127.0.0.1:" + std::to_string(port_);
    }

    std::vector<RecordedRequest> snapshot_requests() const {
        std::lock_guard<std::mutex> lk(mu_);
        return requests_;
    }

    size_t count_path(const std::string& method, const std::string& path) const {
        std::lock_guard<std::mutex> lk(mu_);
        size_t n = 0;
        for (const auto& r : requests_) {
            if (r.method == method && r.path == path) ++n;
        }
        return n;
    }

    static std::string track1_bytes() {
        static constexpr char kBuf[] = "ID3\x03\x00MOCK_MP3_TRACK_ONE_PAYLOAD_1234567890";
        return std::string(kBuf, sizeof(kBuf) - 1);
    }
    static std::string track2_bytes() {
        static constexpr char kBuf[] = "ID3\x03\x00MOCK_MP3_TRACK_TWO_PAYLOAD_ABCDEFGHIJ";
        return std::string(kBuf, sizeof(kBuf) - 1);
    }

private:
    static std::string lower_str(std::string s) {
        for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return s;
    }

    void send_all(SOCKET s, const std::string& data) {
        size_t sent = 0;
        while (sent < data.size()) {
            int n = send(s, data.data() + sent, static_cast<int>(data.size() - sent), 0);
            if (n <= 0) break;
            sent += static_cast<size_t>(n);
        }
    }

    void send_response(SOCKET s, int code, const std::string& reason,
                       const std::string& content_type, const std::string& body) {
        std::ostringstream oss;
        oss << "HTTP/1.1 " << code << " " << reason << "\r\n"
            << "Content-Type: " << content_type << "\r\n"
            << "Content-Length: " << body.size() << "\r\n"
            << "Connection: close\r\n\r\n";
        std::string hdr = oss.str();
        send_all(s, hdr);
        if (!body.empty()) send_all(s, body);
    }

    void handle_client(SOCKET c) {
        DWORD timeout_ms = 5000;
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));

        std::string raw;
        char buf[4096];
        size_t hdr_end = std::string::npos;
        while (hdr_end == std::string::npos) {
            int n = recv(c, buf, sizeof(buf), 0);
            if (n <= 0) return;
            raw.append(buf, static_cast<size_t>(n));
            hdr_end = raw.find("\r\n\r\n");
            if (raw.size() > 65536) return;
        }

        std::string header_part = raw.substr(0, hdr_end);
        std::string body = raw.substr(hdr_end + 4);

        std::istringstream hss(header_part);
        std::string req_line;
        std::getline(hss, req_line);
        if (!req_line.empty() && req_line.back() == '\r') req_line.pop_back();

        std::istringstream rlss(req_line);
        std::string method, path;
        rlss >> method >> path;

        size_t content_len = 0;
        std::string session_hdr;
        std::string hline;
        while (std::getline(hss, hline)) {
            if (!hline.empty() && hline.back() == '\r') hline.pop_back();
            size_t col = hline.find(':');
            if (col == std::string::npos) continue;
            std::string k = lower_str(lr::trim(hline.substr(0, col)));
            std::string val = lr::trim(hline.substr(col + 1));
            if (k == "content-length") {
                content_len = static_cast<size_t>(std::strtoull(val.c_str(), nullptr, 10));
            } else if (k == "x-chords-session") {
                session_hdr = val;
            }
        }

        while (body.size() < content_len) {
            int n = recv(c, buf, sizeof(buf), 0);
            if (n <= 0) break;
            body.append(buf, static_cast<size_t>(n));
        }
        if (body.size() > content_len) body.resize(content_len);

        int poll_num = 0;
        {
            std::lock_guard<std::mutex> lk(mu_);
            requests_.push_back(RecordedRequest{method, path, session_hdr, body});
            if (method == "GET" && path == "/api/downloads/job_1") {
                poll_num = ++job1_polls_;
            }
        }

        if (method == "GET" && path == "/api/health") {
            send_response(c, 200, "OK", "application/json", R"({"status":"ok"})");
        } else if (method == "POST" && path == "/api/resolve") {
            std::string resp = std::string("{")
                + "\"resource_id\":\"res_mock_1\","
                + "\"provider\":\"spotify\","
                + "\"cover_url\":" + lr::json::escape_string(base_url() + "/cover.png") + ","
                + "\"tracks\":["
                + "{\"id\":\"trk_1\",\"title\":\"Nightcall\",\"artist\":\"Kavinsky\",\"is_available\":true},"
                + "{\"id\":\"trk_2\",\"title\":\"Blinding: Lights?\",\"artist\":\"The Weeknd\",\"is_available\":true},"
                + "{\"id\":\"trk_3\",\"title\":\"Unavailable\",\"artist\":\"Nobody\",\"is_available\":false}"
                + "]}";
            send_response(c, 200, "OK", "application/json", resp);
        } else if (method == "GET" && path == "/cover.png") {
            const auto& png = tiny_red_png();
            std::string png_str(reinterpret_cast<const char*>(png.data()), png.size());
            send_response(c, 200, "OK", "image/png", png_str);
        } else if (method == "POST" && path == "/api/downloads") {
            // Return job_1 as pending (exercises polling) and job_2 as already completed
            std::string resp = "["
                "{\"job_id\":\"job_1\",\"track_id\":\"trk_1\",\"title\":\"Nightcall\",\"artist\":\"Kavinsky\",\"status\":\"pending\",\"format\":\"mp3\"},"
                "{\"job_id\":\"job_2\",\"track_id\":\"trk_2\",\"title\":\"Blinding: Lights?\",\"artist\":\"The Weeknd\",\"status\":\"completed\",\"format\":\"mp3\"}"
                "]";
            send_response(c, 200, "OK", "application/json", resp);
        } else if (method == "GET" && path == "/api/downloads/job_1") {
            if (poll_num < 2) {
                send_response(c, 200, "OK", "application/json",
                              R"({"job_id":"job_1","status":"downloading","format":"mp3"})");
            } else {
                send_response(c, 200, "OK", "application/json",
                              R"({"job_id":"job_1","status":"completed","format":"mp3"})");
            }
        } else if (method == "GET" && path == "/api/stream/job_1") {
            send_response(c, 200, "OK", "audio/mpeg", track1_bytes());
        } else if (method == "GET" && path == "/api/stream/job_2") {
            send_response(c, 200, "OK", "audio/mpeg", track2_bytes());
        } else {
            send_response(c, 404, "Not Found", "application/json", R"({"detail":"not found"})");
        }
    }

    void serve_loop() {
        while (running_.load()) {
            SOCKET c = accept(listen_sock_, nullptr, nullptr);
            if (c == INVALID_SOCKET) {
                if (!running_.load()) break;
                continue;
            }
            handle_client(c);
            closesocket(c);
        }
    }

    bool wsa_ok_ = false;
    SOCKET listen_sock_ = INVALID_SOCKET;
    uint16_t port_ = 0;
    std::atomic<bool> running_{false};
    std::thread thread_;
    mutable std::mutex mu_;
    std::vector<RecordedRequest> requests_;
    int job1_polls_ = 0;
};

std::string read_file_bytes(const std::filesystem::path& p) {
    std::ifstream f(p, std::ios::binary);
    assert(f.good());
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

void test_http_client_and_sabrina_sync_e2e() {
    MockSabrinaServer server;
    assert(server.start());

    auto tmp_dir = std::filesystem::temp_directory_path() / "lr_test_sabrina_e2e";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    auto st_dir = tmp_dir / "Vice Synth";
    auto empty_st_dir = tmp_dir / "Local Only";
    std::filesystem::create_directories(st_dir, ec);
    std::filesystem::create_directories(empty_st_dir, ec);

    const std::string kSession = "test_session_0123456789";

    // 1. Direct http::request smoke test (GET 200 + 404 + X-Chords-Session header)
    {
        auto r = lr::http::request("GET", server.base_url() + "/api/health", {},
                                   "X-Chords-Session: " + kSession + "\r\n", 5000);
        assert(r.ok());
        assert(r.status_code == 200);
        assert(r.body.find("\"ok\"") != std::string::npos);

        auto r404 = lr::http::request("GET", server.base_url() + "/api/nonexistent", {},
                                      "X-Chords-Session: " + kSession + "\r\n", 5000);
        assert(!r404.ok());
        assert(r404.status_code == 404);
    }

    // 2. Zero-overhead check: no links.txt -> start() returns false and sync_once() makes 0 requests
    {
        size_t reqs_before = server.snapshot_requests().size();
        lr::SabrinaSync idle_sync;
        lr::SyncConfig cfg;
        cfg.enabled = true;
        cfg.backend_url = server.base_url();
        cfg.session_id = kSession;
        idle_sync.configure(cfg, nullptr);
        idle_sync.set_stations({ lr::SyncStation{0, empty_st_dir, "Local Only"} });
        assert(!idle_sync.start());
        assert(!idle_sync.is_running());
        std::atomic<bool> flag{true};
        assert(idle_sync.sync_once(flag) == 0);
        assert(server.snapshot_requests().size() == reqs_before);
    }

    // 3. End-to-end SabrinaSync pass 1: resolve -> enqueue -> poll -> atomic stream download -> callback
    {
        std::ofstream lf(st_dir / "links.txt", std::ios::binary);
        lf << "# Test streaming station\n"
           << "https://open.spotify.com/playlist/37i9dQZF1DXdLEN7aqioXM\n";
    }

    std::vector<std::pair<int, std::filesystem::path>> ready_tracks;
    std::mutex ready_mu;

    lr::SabrinaSync sync;
    lr::SyncConfig cfg;
    cfg.enabled = true;
    cfg.backend_url = server.base_url();
    cfg.format = "mp3";
    cfg.quality_kbps = 320;
    cfg.max_tracks_per_link = 50;
    cfg.session_id = kSession;
    cfg.batch_size = 3;
    cfg.poll_interval_ms = 20;
    cfg.job_timeout_ms = 10000;

    sync.configure(cfg, [&](int station_idx, const std::filesystem::path& path) {
        std::lock_guard<std::mutex> lk(ready_mu);
        ready_tracks.emplace_back(station_idx, path);
    });
    assert(sync.effective_session_id() == kSession);
    sync.set_stations({
        lr::SyncStation{7, st_dir, "Vice Synth"},
        lr::SyncStation{8, empty_st_dir, "Local Only"},
    });

    std::atomic<bool> running_flag{true};
    int dl_count_1 = sync.sync_once(running_flag);
    assert(dl_count_1 == 2);
    assert(ready_tracks.size() == 2);

    // Verify callbacks, atomic files, exact bytes, sanitized filenames, no leftover .part files
    bool saw_t1 = false, saw_t2 = false;
    for (const auto& [sidx, p] : ready_tracks) {
        assert(sidx == 7);
        assert(std::filesystem::is_regular_file(p));
        assert(p.parent_path().filename() == "stream_cache");
        auto part = p;
        part += L".part";
        assert(!std::filesystem::exists(part, ec));

        std::string bytes = read_file_bytes(p);
        if (bytes == MockSabrinaServer::track1_bytes()) {
            assert(p.filename() == "Kavinsky - Nightcall.mp3");
            saw_t1 = true;
        } else if (bytes == MockSabrinaServer::track2_bytes()) {
            assert(p.filename() == "The Weeknd - Blinding_ Lights_.mp3");
            saw_t2 = true;
        } else {
            assert(false && "Unexpected downloaded track bytes");
        }
    }
    assert(saw_t1 && saw_t2);

    // Verify station cover artwork was downloaded as icon.jpg
    auto icon_path = st_dir / "icon.jpg";
    assert(std::filesystem::is_regular_file(icon_path));
    const auto& png = tiny_red_png();
    assert(read_file_bytes(icon_path) == std::string(reinterpret_cast<const char*>(png.data()), png.size()));

    // Verify .sabrina_synced.tsv persisted both tracks
    lr::SyncedTrackStore verify_store;
    verify_store.load(st_dir / ".sabrina_synced.tsv");
    assert(verify_store.size() == 2);
    assert(verify_store.is_synced("spotify:trk_1", st_dir));
    assert(verify_store.is_synced("spotify:trk_2", st_dir));

    // Verify all API requests carried X-Chords-Session and POST /api/downloads used mp3_320
    auto reqs_after_1 = server.snapshot_requests();
    bool verified_dl_payload = false;
    for (const auto& req : reqs_after_1) {
        if (req.path.rfind("/api/", 0) == 0) {
            assert(req.session_header == kSession);
        }
        if (req.method == "POST" && req.path == "/api/downloads") {
            lr::json::Value body_v;
            assert(lr::json::parse(req.body, body_v));
            assert(body_v.get_str("resource_id") == "res_mock_1");
            assert(body_v.get_str("quality_id") == "mp3_320");
            const auto* tids = body_v.get("track_ids");
            assert(tids && tids->is_array() && tids->arr.size() == 2);
            verified_dl_payload = true;
        }
    }
    assert(verified_dl_payload);
    assert(server.count_path("GET", "/api/downloads/job_1") == 2);
    assert(server.count_path("POST", "/api/downloads") == 1);
    assert(server.count_path("GET", "/api/stream/job_1") == 1);
    assert(server.count_path("GET", "/api/stream/job_2") == 1);

    // 4. Second sync pass: ZERO re-downloads, ZERO new callbacks, ZERO cover re-downloads
    int dl_count_2 = sync.sync_once(running_flag);
    assert(dl_count_2 == 0);
    assert(ready_tracks.size() == 2);
    assert(server.count_path("POST", "/api/downloads") == 1);
    assert(server.count_path("GET", "/api/stream/job_1") == 1);
    assert(server.count_path("GET", "/api/stream/job_2") == 1);
    assert(server.count_path("GET", "/cover.png") == 1);

    // 5. Background worker thread lifecycle: start() -> request_resync() -> stop()
    assert(sync.start());
    assert(sync.is_running());
    sync.request_resync();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    sync.stop();
    assert(!sync.is_running());
    assert(server.count_path("POST", "/api/downloads") == 1);

    server.stop();
    std::filesystem::remove_all(tmp_dir, ec);
    std::printf("[PASS] HTTP Client & SabrinaSync E2E (mock server, X-Chords-Session, atomic DL, zero re-DL)\n");
}

// Valid 1x1 solid blue PNG (RGB 0, 0, 255) to distinguish per-track sidecar from folder cover
const std::vector<uint8_t>& tiny_blue_png() {
    static const std::vector<uint8_t> kPng = {
        0x89,0x50,0x4E,0x47,0x0D,0x0A,0x1A,0x0A, 0x00,0x00,0x00,0x0D,0x49,0x48,0x44,0x52,
        0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x01, 0x08,0x02,0x00,0x00,0x00,0x90,0x77,0x53,
        0xDE,0x00,0x00,0x00,0x0C,0x49,0x44,0x41, 0x54,0x78,0x9C,0x63,0x60,0x60,0xF8,0x0F,
        0x00,0x01,0x04,0x01,0x00,0x5D,0xCE,0x7B, 0x11,0x00,0x00,0x00,0x00,0x49,0x45,0x4E,
        0x44,0xAE,0x42,0x60,0x82
    };
    return kPng;
}

void test_track_matcher() {
    // 1. clean_match_text normalization (case, UTF-8 diacritics, punctuation, whitespace)
    assert(lr::clean_match_text("  Caf\xC3\xA9 -- Beyonc\xC3\xA9! (2024)  ") == "cafe beyonce 2024");
    assert(lr::clean_match_text("M\xC3\xB6tley Cr\xC3\xBC""e: Kickstart My Heart") == "motley crue kickstart my heart");

    lr::ResolvedTrack target;
    target.title = "Alison";
    target.artist = "Slowdive";
    target.duration_seconds = 231; // 3:51

    // 2. Exact studio match (>= 70)
    lr::MatchCandidate exact;
    exact.title = "Alison";
    exact.artist = "Slowdive";
    exact.uploader = "Slowdive - Topic";
    exact.video_id = "goodStudio1";
    exact.duration_seconds = 231;
    double exact_score = lr::score_track_candidate(target, exact);
    assert(exact_score >= lr::kTrackMatchThreshold);
    assert(exact_score >= 95.0);

    // 3. Hard reject ambient / sleep / noise loops
    for (const char* bad_title : {
            "Alison 1 hour loop",
            "Alison sleep music",
            "Alison rain sounds relaxing",
            "Alison white noise 10 hours" }) {
        lr::MatchCandidate amb = exact;
        amb.title = bad_title;
        assert(lr::score_track_candidate(target, amb) == 0.0);
    }
    // If target explicitly asks for rain sounds, do not hard-reject it
    {
        lr::ResolvedTrack rain_target;
        rain_target.title = "Rain Sounds";
        rain_target.artist = "Ambient";
        rain_target.duration_seconds = 300;
        lr::MatchCandidate rain_cand;
        rain_cand.title = "Rain Sounds";
        rain_cand.artist = "Ambient";
        rain_cand.duration_seconds = 300;
        assert(lr::score_track_candidate(rain_target, rain_cand) >= lr::kTrackMatchThreshold);
    }

    // 4. Hard reject >90s AND >50% duration mismatch (both too long and too short)
    {
        lr::MatchCandidate too_long = exact;
        too_long.duration_seconds = 400; // diff=169 > 90, ratio=1.73 > 1.5
        assert(lr::score_track_candidate(target, too_long) == 0.0);

        lr::MatchCandidate too_short = exact;
        too_short.duration_seconds = 100; // diff=131 > 90, ratio=0.43 < 0.5
        assert(lr::score_track_candidate(target, too_short) == 0.0);

        // Within 90s difference -> not hard rejected
        lr::MatchCandidate slightly_off = exact;
        slightly_off.duration_seconds = 240; // diff=9
        assert(lr::score_track_candidate(target, slightly_off) >= lr::kTrackMatchThreshold);
    }

    // 5. Hard reject zero significant token overlap
    {
        lr::MatchCandidate unrelated = exact;
        unrelated.title = "Bohemian Rhapsody";
        assert(lr::score_track_candidate(target, unrelated) == 0.0);
    }

    // 6. Penalize unwanted modifiers (live, remix, slowed, reverb, sped up, nightcore, cover)
    lr::MatchCandidate plain_studio = exact;
    plain_studio.uploader = "SomeUser";
    double base_score = lr::score_track_candidate(target, plain_studio);
    assert(base_score >= 95.0);

    for (const char* mod_title : {
            "Alison (Live)",
            "Alison (Remix)",
            "Alison (Slowed)",
            "Alison (Reverb)",
            "Alison (Sped Up)",
            "Alison (Nightcore)",
            "Alison (Cover)" }) {
        lr::MatchCandidate modded = plain_studio;
        modded.title = mod_title;
        double s = lr::score_track_candidate(target, modded);
        assert(s < base_score - 25.0);
        assert(s < lr::kTrackMatchThreshold);
    }

    // Double penalty for slowed + reverb drops very low
    {
        lr::MatchCandidate sr = plain_studio;
        sr.title = "Alison (Slowed + Reverb)";
        assert(lr::score_track_candidate(target, sr) < 45.0);
    }

    // 7. Reward requested modifier ("Acoustic" when target asks for "Acoustic")
    {
        lr::ResolvedTrack ac_target = target;
        ac_target.title = "Alison (Acoustic)";
        lr::MatchCandidate with_ac = plain_studio;
        with_ac.title = "Alison (Acoustic)";
        lr::MatchCandidate without_ac = plain_studio;
        without_ac.title = "Alison";
        double s_with = lr::score_track_candidate(ac_target, with_ac);
        double s_without = lr::score_track_candidate(ac_target, without_ac);
        assert(s_with >= lr::kTrackMatchThreshold);
        assert(s_with > s_without);
    }

    // 8. Reward Topic / Official / VEVO channel bonus
    {
        // Use a slightly imperfect duration so scores are below the 100.0 clamp and +8 bonus is observable
        lr::MatchCandidate generic = plain_studio;
        generic.duration_seconds = 250; // diff=19 -> duration_score=65
        generic.uploader = "RandomChannel";
        double s_generic = lr::score_track_candidate(target, generic);

        lr::MatchCandidate topic = generic;
        topic.uploader = "Slowdive - Topic";
        double s_topic = lr::score_track_candidate(target, topic);

        lr::MatchCandidate official = generic;
        official.uploader = "Slowdive Official";
        double s_official = lr::score_track_candidate(target, official);

        assert(std::fabs((s_topic - s_generic) - 8.0) < 1e-6);
        assert(std::fabs((s_official - s_generic) - 8.0) < 1e-6);
    }

    // 9. rank_track_candidates() picks exact studio track over live / cover / slowed / ambient
    {
        std::vector<lr::MatchCandidate> pool;
        lr::MatchCandidate c_live = plain_studio;
        c_live.title = "Alison (Live at Glastonbury)";
        c_live.video_id = "vidLive0001";
        pool.push_back(c_live);

        lr::MatchCandidate c_cover = plain_studio;
        c_cover.title = "Alison (Acoustic Cover)";
        c_cover.video_id = "vidCover001";
        pool.push_back(c_cover);

        lr::MatchCandidate c_slowed = plain_studio;
        c_slowed.title = "Alison (Slowed + Reverb)";
        c_slowed.video_id = "vidSlowed01";
        pool.push_back(c_slowed);

        lr::MatchCandidate c_ambient = plain_studio;
        c_ambient.title = "Alison 1 hour sleep music";
        c_ambient.video_id = "vidSleep001";
        pool.push_back(c_ambient);

        pool.push_back(exact); // "goodStudio1"

        auto ranked = lr::rank_track_candidates(target, pool);
        assert(ranked.size() == 5);
        assert(ranked[0].video_id == "goodStudio1");
        assert(ranked[0].match_score >= lr::kTrackMatchThreshold);
        for (size_t i = 1; i < ranked.size(); ++i) {
            assert(ranked[i - 1].match_score >= ranked[i].match_score);
            assert(ranked[i].match_score < lr::kTrackMatchThreshold);
        }
        assert(ranked.back().match_score == 0.0);
    }

    std::printf("[PASS] TrackMatcher (normalization, ambient/duration rejects, modifiers, Topic bonus, ranking)\n");
}

void test_per_track_sidecar_cover() {
    auto tmp_dir = std::filesystem::temp_directory_path() / "lr_test_track_sidecar";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    auto cache_dir = tmp_dir / "stream_cache";
    std::filesystem::create_directories(cache_dir, ec);

    const auto& red = tiny_red_png();
    const auto& blue = tiny_blue_png();
    assert(red != blue);

    // Write folder-level cover.jpg (blue) in stream_cache
    {
        std::ofstream f(cache_dir / "cover.jpg", std::ios::binary);
        f.write(reinterpret_cast<const char*>(blue.data()), static_cast<std::streamsize>(blue.size()));
    }

    // 1. Untagged .m4a with per-track sidecar <stem>.jpg (red) -> must pick red over folder cover.jpg
    auto m4a = cache_dir / "Slowdive - Alison.m4a";
    { std::ofstream f(m4a, std::ios::binary); f << "RAW_M4A_NO_COVR"; }
    {
        std::ofstream f(cache_dir / "Slowdive - Alison.jpg", std::ios::binary);
        f.write(reinterpret_cast<const char*>(red.data()), static_cast<std::streamsize>(red.size()));
    }
    assert(lr::extract_track_cover_bytes(m4a, tmp_dir) == red);

    // 2. Untagged .mp3 with per-track sidecar <stem>.png (red) -> must pick red over folder cover.jpg
    auto mp3 = cache_dir / "Kavinsky - Nightcall.mp3";
    { std::ofstream f(mp3, std::ios::binary); f << "RAW_MP3_NO_APIC"; }
    {
        std::ofstream f(cache_dir / "Kavinsky - Nightcall.png", std::ios::binary);
        f.write(reinterpret_cast<const char*>(red.data()), static_cast<std::streamsize>(red.size()));
    }
    assert(lr::extract_track_cover_bytes(mp3, tmp_dir) == red);

    // 3. Untagged .m4a WITHOUT per-track sidecar -> falls back to folder-level cover.jpg (blue)
    auto fallback_m4a = cache_dir / "NoSidecar - Track.m4a";
    { std::ofstream f(fallback_m4a, std::ios::binary); f << "RAW_M4A_FALLBACK"; }
    assert(lr::extract_track_cover_bytes(fallback_m4a, tmp_dir) == blue);

    // 4. Per-track sidecar directly in station_root still works even though folder cover.jpg is skipped at station_root
    auto root_m4a = tmp_dir / "Root - Song.m4a";
    { std::ofstream f(root_m4a, std::ios::binary); f << "RAW_ROOT_M4A"; }
    {
        std::ofstream f(tmp_dir / "Root - Song.jpeg", std::ios::binary);
        f.write(reinterpret_cast<const char*>(red.data()), static_cast<std::streamsize>(red.size()));
    }
    assert(lr::extract_track_cover_bytes(root_m4a, tmp_dir) == red);

    std::filesystem::remove_all(tmp_dir, ec);
    std::printf("[PASS] Per-track sidecar cover priority (<stem>.jpg/.jpeg/.png over folder cover.jpg)\n");
}

// ---- Loopback HTTP/1.1 mock server for DirectResolver & Auto-Fallback tests ----

class MockDirectServer {
public:
    MockDirectServer() = default;
    ~MockDirectServer() { stop(); }

    bool start() {
        WSADATA wsa{};
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return false;
        wsa_ok_ = true;

        listen_sock_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listen_sock_ == INVALID_SOCKET) return false;

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        if (bind(listen_sock_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) return false;
        int alen = sizeof(addr);
        if (getsockname(listen_sock_, reinterpret_cast<sockaddr*>(&addr), &alen) != 0) return false;
        port_ = ntohs(addr.sin_port);

        if (listen(listen_sock_, 16) != 0) return false;
        running_.store(true);
        thread_ = std::thread([this]() { serve_loop(); });
        return true;
    }

    void stop() {
        running_.store(false);
        if (listen_sock_ != INVALID_SOCKET) {
            closesocket(listen_sock_);
            listen_sock_ = INVALID_SOCKET;
        }
        if (thread_.joinable()) thread_.join();
        if (wsa_ok_) {
            WSACleanup();
            wsa_ok_ = false;
        }
    }

    std::string base_url() const {
        return "http://127.0.0.1:" + std::to_string(port_);
    }

    lr::DirectEndpoints endpoints() const {
        lr::DirectEndpoints ep;
        const std::string b = base_url();
        ep.deezer_api = b + "/deezer";
        ep.itunes_lookup = b + "/itunes/lookup";
        ep.odesli_api = b + "/odesli/links";
        ep.ytm_innertube = b + "/ytm/search";
        ep.yt_oembed = b + "/yt/oembed";
        ep.spotify_embed_base = b + "/spotify-embed";
        ep.apple_music_web_base = b;
        ep.tidal_embed_base = b + "/tidal-embed";
        return ep;
    }

    size_t count_path_prefix(const std::string& method, const std::string& prefix) const {
        std::lock_guard<std::mutex> lk(mu_);
        size_t n = 0;
        for (const auto& r : requests_) {
            if (r.method == method && r.path.rfind(prefix, 0) == 0) ++n;
        }
        return n;
    }

    void clear_requests() {
        std::lock_guard<std::mutex> lk(mu_);
        requests_.clear();
    }

private:
    static std::string lower_str(std::string s) {
        for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return s;
    }

    void send_all(SOCKET s, const std::string& data) {
        size_t sent = 0;
        while (sent < data.size()) {
            int n = send(s, data.data() + sent, static_cast<int>(data.size() - sent), 0);
            if (n <= 0) break;
            sent += static_cast<size_t>(n);
        }
    }

    void send_response(SOCKET s, int code, const std::string& reason,
                       const std::string& content_type, const std::string& body) {
        std::ostringstream oss;
        oss << "HTTP/1.1 " << code << " " << reason << "\r\n"
            << "Content-Type: " << content_type << "\r\n"
            << "Content-Length: " << body.size() << "\r\n"
            << "Connection: close\r\n\r\n";
        send_all(s, oss.str());
        if (!body.empty()) send_all(s, body);
    }

    static std::string make_ytm_item(const std::string& vid,
                                     const std::string& title,
                                     const std::string& artist_or_uploader,
                                     const std::string& duration_mmss) {
        return "{\"musicResponsiveListItemRenderer\":{"
            "\"playlistItemData\":{\"videoId\":" + lr::json::escape_string(vid) + "},"
            "\"flexColumns\":["
              "{\"musicResponsiveListItemFlexColumnRenderer\":{\"text\":{\"runs\":["
                "{\"text\":" + lr::json::escape_string(title) + "}"
              "]}}},"
              "{\"musicResponsiveListItemFlexColumnRenderer\":{\"text\":{\"runs\":["
                "{\"text\":\"Song\"},{\"text\":\" \xE2\x80\xA2 \"},"
                "{\"text\":" + lr::json::escape_string(artist_or_uploader) + "},"
                "{\"text\":\" \xE2\x80\xA2 \"},"
                "{\"text\":" + lr::json::escape_string(duration_mmss) + "}"
              "]}}}"
            "]}}";
    }

    void handle_client(SOCKET c) {
        DWORD timeout_ms = 5000;
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));

        std::string raw;
        char buf[4096];
        size_t hdr_end = std::string::npos;
        while (hdr_end == std::string::npos) {
            int n = recv(c, buf, sizeof(buf), 0);
            if (n <= 0) return;
            raw.append(buf, static_cast<size_t>(n));
            hdr_end = raw.find("\r\n\r\n");
            if (raw.size() > 65536) return;
        }

        std::string header_part = raw.substr(0, hdr_end);
        std::string body = raw.substr(hdr_end + 4);

        std::istringstream hss(header_part);
        std::string req_line;
        std::getline(hss, req_line);
        if (!req_line.empty() && req_line.back() == '\r') req_line.pop_back();

        std::istringstream rlss(req_line);
        std::string method, path;
        rlss >> method >> path;

        size_t content_len = 0;
        std::string hline;
        while (std::getline(hss, hline)) {
            if (!hline.empty() && hline.back() == '\r') hline.pop_back();
            size_t col = hline.find(':');
            if (col == std::string::npos) continue;
            std::string k = lower_str(lr::trim(hline.substr(0, col)));
            std::string val = lr::trim(hline.substr(col + 1));
            if (k == "content-length") {
                content_len = static_cast<size_t>(std::strtoull(val.c_str(), nullptr, 10));
            }
        }
        while (body.size() < content_len) {
            int n = recv(c, buf, sizeof(buf), 0);
            if (n <= 0) break;
            body.append(buf, static_cast<size_t>(n));
        }
        if (body.size() > content_len) body.resize(content_len);

        {
            std::lock_guard<std::mutex> lk(mu_);
            requests_.push_back(RecordedRequest{method, path, {}, body});
        }

        const std::string b = base_url();
        const auto& red = tiny_red_png();
        const auto& blue = tiny_blue_png();

        if (method == "GET" && path == "/api/health") {
            // Simulate Sabrina backend down -> triggers "auto" fallback to Direct Mode
            send_response(c, 503, "Service Unavailable", "application/json", R"({"status":"down"})");
        } else if (method == "GET" && path == "/art/track.png") {
            send_response(c, 200, "OK", "image/png",
                          std::string(reinterpret_cast<const char*>(red.data()), red.size()));
        } else if (method == "GET" && path == "/art/station.png") {
            send_response(c, 200, "OK", "image/png",
                          std::string(reinterpret_cast<const char*>(blue.data()), blue.size()));
        } else if (method == "GET" && path == "/deezer/track/3135556") {
            std::string resp = "{"
                "\"id\":3135556,"
                "\"title\":\"Harder, Better, Faster, Stronger\","
                "\"duration\":224,"
                "\"link\":\"https://www.deezer.com/track/3135556\","
                "\"artist\":{\"name\":\"Daft Punk\"},"
                "\"album\":{\"title\":\"Discovery\",\"cover_xl\":" + lr::json::escape_string(b + "/art/track.png") + "}"
                "}";
            send_response(c, 200, "OK", "application/json", resp);
        } else if (method == "GET" && path == "/deezer/playlist/908622995") {
            std::string resp = "{"
                "\"id\":908622995,"
                "\"title\":\"Vice City Drive\","
                "\"picture_xl\":" + lr::json::escape_string(b + "/art/station.png") + ","
                "\"tracks\":{\"data\":["
                  "{\"id\":101,\"title\":\"Nightcall\",\"duration\":258,\"link\":\"https://www.deezer.com/track/101\","
                   "\"artist\":{\"name\":\"Kavinsky\"},\"album\":{\"title\":\"OutRun\",\"cover_xl\":" + lr::json::escape_string(b + "/art/track.png") + "}},"
                  "{\"id\":102,\"title\":\"Alison\",\"duration\":231,\"link\":\"https://www.deezer.com/track/102\","
                   "\"artist\":{\"name\":\"Slowdive\"},\"album\":{\"title\":\"Souvlaki\",\"cover_xl\":" + lr::json::escape_string(b + "/art/track.png") + "}}"
                "]}}";
            send_response(c, 200, "OK", "application/json", resp);
        } else if (method == "GET" && path.rfind("/itunes/lookup?", 0) == 0 &&
                   path.find("id=1499378115") != std::string::npos) {
            std::string resp = R"JSON({
                "resultCount": 2,
                "results": [
                    {
                        "wrapperType": "collection",
                        "collectionName": "After Hours",
                        "artworkUrl100": "https://is1-ssl.mzstatic.com/image/thumb/Music/100x100bb.jpg"
                    },
                    {
                        "wrapperType": "track",
                        "kind": "song",
                        "trackId": 1499378115,
                        "trackName": "Blinding Lights",
                        "artistName": "The Weeknd",
                        "collectionName": "After Hours",
                        "trackTimeMillis": 200040,
                        "artworkUrl100": "https://is1-ssl.mzstatic.com/image/thumb/Music/100x100bb.jpg",
                        "trackViewUrl": "https://music.apple.com/us/album/blinding-lights/1499378108?i=1499378115"
                    }
                ]
            })JSON";
            send_response(c, 200, "OK", "application/json", resp);
        } else if (method == "GET" && path == "/us/playlist/synthwave-nights/pl.u-mock123") {
            std::string html = "<!doctype html><html><head>"
                "<script type=\"application/ld+json\">{"
                "\"@type\":\"MusicPlaylist\","
                "\"name\":\"Synthwave Nights\","
                "\"image\":\"https://is1-ssl.mzstatic.com/image/thumb/Pl/100x100bb.jpg\","
                "\"track\":["
                  "{\"@type\":\"MusicRecording\",\"name\":\"A Real Hero\",\"duration\":\"PT4M27S\","
                   "\"byArtist\":[{\"name\":\"College\"},{\"name\":\"Electric Youth\"}],"
                   "\"url\":\"/us/song/a-real-hero/12345\"},"
                  "{\"@type\":\"MusicRecording\",\"name\":\"Tech Noir\",\"duration\":\"PT4M57S\","
                   "\"byArtist\":{\"name\":\"GUNSHIP\"},"
                   "\"url\":\"https://music.apple.com/us/song/tech-noir/67890\"}"
                "]}</script></head><body></body></html>";
            send_response(c, 200, "OK", "text/html; charset=utf-8", html);
        } else if (method == "GET" && path == "/spotify-embed/track/4cOdK2wGLETKBW3PvgPWqT") {
            std::string html = "<!doctype html><html><body>"
                "<script id=\"__NEXT_DATA__\" type=\"application/json\">{"
                "\"props\":{\"pageProps\":{\"state\":{\"data\":{\"entity\":{"
                "\"type\":\"track\",\"id\":\"4cOdK2wGLETKBW3PvgPWqT\",\"title\":\"Never Gonna Give You Up\","
                "\"duration\":213000,"
                "\"artists\":[{\"name\":\"Rick Astley\"}],"
                "\"visualIdentity\":{\"image\":[{\"url\":" + lr::json::escape_string(b + "/art/track.png") + ",\"maxWidth\":640}]}"
                "}}}}}}</script></body></html>";
            send_response(c, 200, "OK", "text/html; charset=utf-8", html);
        } else if (method == "GET" && path == "/spotify-embed/playlist/37i9dQZF1DXdLEN7aqioXM") {
            std::string html = "<!doctype html><html><body>"
                "<script id=\"__NEXT_DATA__\" type=\"application/json\">{"
                "\"props\":{\"pageProps\":{\"state\":{\"data\":{\"entity\":{"
                "\"type\":\"playlist\",\"title\":\"Shoegaze Classics\","
                "\"coverArt\":{\"sources\":[{\"url\":" + lr::json::escape_string(b + "/art/station.png") + ",\"width\":640}]},"
                "\"trackList\":["
                  "{\"uri\":\"spotify:track:spExactOdesli01\",\"title\":\"Nightcall\",\"subtitle\":\"Kavinsky\","
                   "\"duration\":258000,\"cover_url\":" + lr::json::escape_string(b + "/art/track.png") + "},"
                  "{\"uri\":\"spotify:track:spNeedYtmSrch02\",\"title\":\"Alison\",\"subtitle\":\"Slowdive\","
                   "\"duration\":231000,\"cover_url\":" + lr::json::escape_string(b + "/art/track.png") + "}"
                "]}}}}}}</script></body></html>";
            send_response(c, 200, "OK", "text/html; charset=utf-8", html);
        } else if (method == "GET" && path == "/tidal-embed/playlists/36ea71a8-445e-41a4-82ab-6628c581535d") {
            std::string html = "<!doctype html><html><body><script>"
                "window.tidalCountryCode='US';"
                "window.tidalMediaSessionMetadata={"
                "\"440421394\":{\"album\":\"Midnight Sun\",\"artist\":\"Zara Larsson\","
                "\"artwork\":[{\"sizes\":\"640x640\",\"src\":" + lr::json::escape_string(b + "/art/track.png") + "}],"
                "\"title\":\"Midnight Sun\"},"
                "\"440421395\":{\"album\":\"Souvlaki\",\"artist\":\"Slowdive\","
                "\"artwork\":[{\"sizes\":\"640x640\",\"src\":" + lr::json::escape_string(b + "/art/track.png") + "}],"
                "\"title\":\"Alison\"}"
                "};</script></body></html>";
            send_response(c, 200, "OK", "text/html; charset=utf-8", html);
        } else if (method == "GET" && path.rfind("/odesli/links?", 0) == 0) {
            if (path.find("4cOdK2wGLETKBW3PvgPWqT") != std::string::npos) {
                std::string resp = R"JSON({
                    "entityUniqueId": "SPOTIFY_SONG::4cOdK2wGLETKBW3PvgPWqT",
                    "linksByPlatform": {
                        "youtubeMusic": { "url": "https://music.youtube.com/watch?v=dQw4w9WgXcQ" }
                    }
                })JSON";
                send_response(c, 200, "OK", "application/json", resp);
            } else if (path.find("spExactOdesli01") != std::string::npos) {
                std::string resp = R"JSON({
                    "entityUniqueId": "SPOTIFY_SONG::spExactOdesli01",
                    "linksByPlatform": {
                        "youtubeMusic": { "url": "https://music.youtube.com/watch?v=MV_3Dpw-BRY" }
                    }
                })JSON";
                send_response(c, 200, "OK", "application/json", resp);
            } else if (path.find("tidal.com") != std::string::npos) {
                std::string resp = "{"
                    "\"entityUniqueId\":\"TIDAL_SONG::12345678\","
                    "\"linksByPlatform\":{"
                      "\"youtubeMusic\":{\"url\":\"https://music.youtube.com/watch?v=gAjR4_CbPpQ\"},"
                      "\"deezer\":{\"url\":\"https://www.deezer.com/track/3135556\"}"
                    "}}";
                send_response(c, 200, "OK", "application/json", resp);
            } else if (path.find("qobuz.com") != std::string::npos) {
                std::string resp = "{"
                    "\"entityUniqueId\":\"QOBUZ_SONG::99887766\","
                    "\"linksByPlatform\":{"
                      "\"youtubeMusic\":{\"url\":\"https://music.youtube.com/watch?v=gAjR4_CbPpQ\"},"
                      "\"deezer\":{\"url\":\"https://www.deezer.com/track/3135556\"}"
                    "}}";
                send_response(c, 200, "OK", "application/json", resp);
            } else {
                send_response(c, 404, "Not Found", "application/json", R"({"code":404})");
            }
        } else if (method == "POST" && path == "/ytm/search") {
            lr::json::Value req_v;
            std::string q;
            if (lr::json::parse(body, req_v) && req_v.is_object()) {
                q = lower_str(req_v.get_str("query"));
            }
            if (q.find("alison") != std::string::npos) {
                // Return multiple candidates: wrong slowed remix, ambient 1h loop, live version, and right studio track
                std::string resp = "{\"contents\":{\"tabbedSearchResultsRenderer\":{\"tabs\":[{\"tabRenderer\":{\"content\":{\"sectionListRenderer\":{\"contents\":[{\"musicShelfRenderer\":{\"contents\":["
                    + make_ytm_item("badSlowed01", "Alison (Slowed + Reverb)", "Slowed Vibes", "4:50") + ","
                    + make_ytm_item("badAmbient1", "Alison 1 hour sleep music", "Sleep Channel", "60:00") + ","
                    + make_ytm_item("goodStudio1", "Alison", "Slowdive - Topic", "3:51") + ","
                    + make_ytm_item("badLiveVer1", "Alison (Live)", "Slowdive", "4:12")
                    + "]}}]}}}}]}}}";
                send_response(c, 200, "OK", "application/json", resp);
            } else {
                // Only garbage candidates -> match_youtube_video_id() must reject and return empty
                std::string resp = "{\"contents\":{\"musicShelfRenderer\":{\"contents\":["
                    + make_ytm_item("badGarb0001", "Completely Different Song", "Random Artist", "3:30") + ","
                    + make_ytm_item("badGarb0002", "Mystery Track 1 hour rain sounds", "Noise", "60:00")
                    + "]}}}";
                send_response(c, 200, "OK", "application/json", resp);
            }
        } else if (method == "GET" && path.rfind("/yt-audio/", 0) == 0) {
            // Serve mock direct HTTPS audio bytes for batched yt-dlp -> native WinHTTP download test
            std::string tail = path.substr(10); // "<vid>.m4a"
            size_t dot = tail.rfind('.');
            std::string vid = (dot == std::string::npos) ? tail : tail.substr(0, dot);
            send_response(c, 200, "OK", "audio/mp4", "MOCK_WINHTTP_M4A_" + vid);
        } else if (method == "GET" && path.rfind("/yt/oembed?", 0) == 0) {
            std::string resp = R"JSON({
                "title": "Alison",
                "author_name": "Slowdive - Topic",
                "thumbnail_url": "https://i.ytimg.com/vi/goodStudio1/hqdefault.jpg"
            })JSON";
            send_response(c, 200, "OK", "application/json", resp);
        } else {
            send_response(c, 404, "Not Found", "application/json", R"({"detail":"not found"})");
        }
    }

    void serve_loop() {
        while (running_.load()) {
            SOCKET c = accept(listen_sock_, nullptr, nullptr);
            if (c == INVALID_SOCKET) {
                if (!running_.load()) break;
                continue;
            }
            handle_client(c);
            closesocket(c);
        }
    }

    bool wsa_ok_ = false;
    SOCKET listen_sock_ = INVALID_SOCKET;
    uint16_t port_ = 0;
    std::atomic<bool> running_{false};
    std::thread thread_;
    mutable std::mutex mu_;
    std::vector<RecordedRequest> requests_;
};

std::filesystem::path current_exe_path() {
    wchar_t buf[MAX_PATH]{};
    DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    assert(n > 0 && n < MAX_PATH);
    return std::filesystem::path(std::wstring(buf, n));
}

void test_direct_resolver_mock_http() {
    MockDirectServer server;
    assert(server.start());
    const auto ep = server.endpoints();

    // 1. Deezer /track/{id}
    {
        lr::ResolvedResource res;
        std::string err;
        assert(lr::resolve_link_direct("https://www.deezer.com/track/3135556", 50, res, &err, ep));
        assert(res.tracks.size() == 1);
        assert(res.tracks[0].title == "Harder, Better, Faster, Stronger");
        assert(res.tracks[0].artist == "Daft Punk");
        assert(res.tracks[0].album == "Discovery");
        assert(res.tracks[0].duration_seconds == 224);
        assert(res.tracks[0].provider == "deezer");
        assert(res.tracks[0].cover_url == server.base_url() + "/art/track.png");
    }

    // 2. Deezer /playlist/{id} (with country prefix + max_tracks cap)
    {
        lr::ResolvedResource res;
        assert(lr::resolve_link_direct("https://www.deezer.com/us/playlist/908622995", 50, res, nullptr, ep));
        assert(res.title == "Vice City Drive");
        assert(res.cover_url == server.base_url() + "/art/station.png");
        assert(res.tracks.size() == 2);
        assert(res.tracks[0].artist == "Kavinsky" && res.tracks[0].title == "Nightcall");
        assert(res.tracks[1].artist == "Slowdive" && res.tracks[1].title == "Alison");

        lr::ResolvedResource capped;
        assert(lr::resolve_link_direct("https://www.deezer.com/us/playlist/908622995", 1, capped, nullptr, ep));
        assert(capped.tracks.size() == 1);
    }

    // 3. iTunes /lookup for Apple Music song-in-album (?i=...)
    {
        lr::ResolvedResource res;
        assert(lr::resolve_link_direct("https://music.apple.com/us/album/after-hours/1499378108?i=1499378115", 50, res, nullptr, ep));
        assert(res.tracks.size() == 1);
        assert(res.tracks[0].title == "Blinding Lights");
        assert(res.tracks[0].artist == "The Weeknd");
        assert(res.tracks[0].album == "After Hours");
        assert(res.tracks[0].duration_seconds == 200);
        assert(res.tracks[0].cover_url.find("600x600bb.jpg") != std::string::npos);
        assert(res.tracks[0].provider == "apple_music");
    }

    // 4. Apple Music HTML <script type="application/ld+json"> playlist
    {
        lr::ResolvedResource res;
        assert(lr::resolve_link_direct("https://music.apple.com/us/playlist/synthwave-nights/pl.u-mock123", 50, res, nullptr, ep));
        assert(res.title == "Synthwave Nights");
        assert(res.cover_url.find("600x600bb.jpg") != std::string::npos);
        assert(res.tracks.size() == 2);
        assert(res.tracks[0].title == "A Real Hero");
        assert(res.tracks[0].artist == "College, Electric Youth");
        assert(res.tracks[0].duration_seconds == 267); // PT4M27S
        assert(res.tracks[0].source_url == "https://music.apple.com/us/song/a-real-hero/12345");
        assert(res.tracks[1].title == "Tech Noir");
        assert(res.tracks[1].artist == "GUNSHIP");
        assert(res.tracks[1].duration_seconds == 297); // PT4M57S
    }

    // 5. Spotify embed HTML <script id="__NEXT_DATA__"> (single track + playlist)
    {
        lr::ResolvedResource tr_res;
        assert(lr::resolve_link_direct("https://open.spotify.com/track/4cOdK2wGLETKBW3PvgPWqT", 50, tr_res, nullptr, ep));
        assert(tr_res.tracks.size() == 1);
        assert(tr_res.tracks[0].title == "Never Gonna Give You Up");
        assert(tr_res.tracks[0].artist == "Rick Astley");
        assert(tr_res.tracks[0].duration_seconds == 213);
        assert(tr_res.tracks[0].source_url == "https://open.spotify.com/track/4cOdK2wGLETKBW3PvgPWqT");

        // Exact Odesli match via linksByPlatform.youtubeMusic.url
        double score = 0.0;
        std::string vid = lr::match_youtube_video_id(tr_res.tracks[0], ep, &score, nullptr);
        assert(vid == "dQw4w9WgXcQ");
        assert(score == 100.0);

        lr::ResolvedResource pl_res;
        assert(lr::resolve_link_direct("https://open.spotify.com/playlist/37i9dQZF1DXdLEN7aqioXM", 50, pl_res, nullptr, ep));
        assert(pl_res.title == "Shoegaze Classics");
        assert(pl_res.tracks.size() == 2);
        assert(pl_res.tracks[0].id == "spExactOdesli01");
        assert(pl_res.tracks[1].id == "spNeedYtmSrch02");
    }

    // 6. Tidal (embed playlist + Odesli track fallback) & Qobuz via Odesli
    {
        lr::ResolvedResource tidal_pl;
        assert(lr::resolve_link_direct("https://tidal.com/browse/playlist/36ea71a8-445e-41a4-82ab-6628c581535d", 50, tidal_pl, nullptr, ep));
        assert(tidal_pl.tracks.size() == 2);
        assert(tidal_pl.tracks[0].provider == "tidal");
        assert(tidal_pl.tracks[0].cover_url == server.base_url() + "/art/track.png");

        lr::ResolvedResource tidal_res;
        assert(lr::resolve_link_direct("https://tidal.com/browse/track/12345678", 50, tidal_res, nullptr, ep));
        assert(tidal_res.tracks.size() == 1);
        assert(tidal_res.tracks[0].title == "Harder, Better, Faster, Stronger");
        assert(tidal_res.tracks[0].youtube_video_id == "gAjR4_CbPpQ");
        assert(tidal_res.tracks[0].provider == "tidal");

        lr::ResolvedResource qobuz_res;
        assert(lr::resolve_link_direct("https://open.qobuz.com/track/99887766", 50, qobuz_res, nullptr, ep));
        assert(qobuz_res.tracks.size() == 1);
        assert(qobuz_res.tracks[0].title == "Harder, Better, Faster, Stronger");
        assert(qobuz_res.tracks[0].artist == "Daft Punk");
        assert(qobuz_res.tracks[0].youtube_video_id == "gAjR4_CbPpQ");
        assert(qobuz_res.tracks[0].provider == "qobuz");
    }

    // 7. YouTube Music InnerTube WEB_REMIX candidate selection & garbage rejection
    {
        lr::ResolvedTrack alison;
        alison.title = "Alison";
        alison.artist = "Slowdive";
        alison.duration_seconds = 231;
        alison.source_url = "https://open.spotify.com/track/spNeedYtmSrch02"; // Odesli returns 404 -> falls back to InnerTube

        double score = 0.0;
        std::string vid = lr::match_youtube_video_id(alison, ep, &score, nullptr);
        assert(vid == "goodStudio1");
        assert(score >= lr::kTrackMatchThreshold);

        lr::ResolvedTrack garbage;
        garbage.title = "Mystery Track";
        garbage.artist = "Unknown Artist";
        garbage.duration_seconds = 200;
        double bad_score = -1.0;
        std::string bad_err;
        std::string bad_vid = lr::match_youtube_video_id(garbage, ep, &bad_score, &bad_err);
        assert(bad_vid.empty());
        assert(bad_score < lr::kTrackMatchThreshold);
        assert(!bad_err.empty());
    }

    // 8. YouTube oEmbed resolution
    {
        lr::ResolvedResource yt_res;
        assert(lr::resolve_link_direct("https://youtu.be/goodStudio1", 50, yt_res, nullptr, ep));
        assert(yt_res.tracks.size() == 1);
        assert(yt_res.tracks[0].youtube_video_id == "goodStudio1");
        assert(yt_res.tracks[0].artist == "Slowdive"); // "- Topic" stripped
        assert(yt_res.tracks[0].title == "Alison");
    }

    server.stop();
    std::printf("[PASS] DirectResolver loopback mock HTTP (Deezer, iTunes/Apple ld+json, Spotify __NEXT_DATA__, Odesli, YTM InnerTube)\n");
}

void test_direct_mode_auto_fallback_and_ytdlp() {
    // 1. Video ID & playlist URL validation
    assert(lr::is_valid_youtube_video_id("dQw4w9WgXcQ"));
    assert(lr::is_valid_youtube_video_id("MV_3Dpw-BRY"));
    assert(!lr::is_valid_youtube_video_id(""));
    assert(!lr::is_valid_youtube_video_id("short"));
    assert(!lr::is_valid_youtube_video_id("toolong12345"));
    assert(!lr::is_valid_youtube_video_id("bad;whoami!"));
    assert(!lr::is_valid_youtube_video_id("bad space12"));
    assert(lr::extract_youtube_video_id("https://music.youtube.com/watch?v=dQw4w9WgXcQ&list=RD123") == "dQw4w9WgXcQ");
    assert(lr::extract_youtube_video_id("https://youtu.be/MV_3Dpw-BRY?t=42") == "MV_3Dpw-BRY");
    assert(lr::extract_youtube_video_id("https://www.youtube.com/shorts/goodStudio1") == "goodStudio1");
    assert(lr::is_youtube_playlist_url("https://music.youtube.com/playlist?list=PL12345_abc"));
    assert(lr::is_youtube_playlist_url("https://www.youtube.com/watch?v=dQw4w9WgXcQ&list=PL12345"));
    assert(!lr::is_youtube_playlist_url("https://www.youtube.com/watch?v=dQw4w9WgXcQ"));
    assert(!lr::is_youtube_playlist_url("https://example.com/playlist?list=PL12345"));

    const auto self_exe = current_exe_path();
    auto tmp_dir = std::filesystem::temp_directory_path() / "lr_test_direct_fallback";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    std::filesystem::create_directories(tmp_dir, ec);

    // 2. download_youtube_audio_ytdlp strictly rejects invalid/injection video IDs before launching any process
    {
        std::atomic<bool> running{true};
        std::filesystem::path out_file;
        std::string err;
        for (const char* bad_id : { "", "short", "bad&calc.exe", "../etc/pass", "1234567890!" }) {
            assert(!lr::download_youtube_audio_ytdlp(self_exe, bad_id, tmp_dir / "bad_out", running, out_file, &err));
            assert(out_file.empty());
        }
    }

    // 3. download_youtube_audio_ytdlp graceful cancellation kills child cleanly when running -> false
    {
        std::atomic<bool> running{true};
        std::thread stopper([&]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            running.store(false);
        });
        std::filesystem::path out_file;
        std::string err;
        auto t0 = std::chrono::steady_clock::now();
        bool ok = lr::download_youtube_audio_ytdlp(self_exe, "sleepTest01", tmp_dir / "cancelled_track", running, out_file, &err);
        auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        stopper.join();
        assert(!ok);
        assert(out_file.empty());
        assert(elapsed_ms < 4000);
    }

    // 4. resolve_yt_playlist_ytdlp via PE helper + pipe read
    {
        std::atomic<bool> running{true};
        lr::ResolvedResource pl;
        std::string err;
        assert(lr::resolve_yt_playlist_ytdlp(self_exe, "https://music.youtube.com/playlist?list=PLMock123",
                                             10, running, pl, &err));
        assert(pl.title == "Mock YT Playlist");
        assert(pl.tracks.size() == 1); // [Deleted video] skipped
        assert(pl.tracks[0].youtube_video_id == "goodStudio1");
        assert(pl.tracks[0].artist == "Slowdive");
        assert(pl.tracks[0].title == "Alison");
    }

    // 5. find_ytdlp_executable checks configured path, one-folder tools/yt-dlp/yt-dlp.exe, legacy tools/yt-dlp.exe
    {
        auto fake_mod = tmp_dir / "fake_mod";
        std::filesystem::create_directories(fake_mod / "tools", ec);
        auto tools_yt = fake_mod / "tools" / "yt-dlp.exe";
        { std::ofstream f(tools_yt, std::ios::binary); f << "MZ"; }
        assert(lr::find_ytdlp_executable("", fake_mod) == tools_yt);

        // One-folder tools/yt-dlp/yt-dlp.exe takes priority over legacy single-file tools/yt-dlp.exe
        std::filesystem::create_directories(fake_mod / "tools" / "yt-dlp", ec);
        auto onedir_yt = fake_mod / "tools" / "yt-dlp" / "yt-dlp.exe";
        { std::ofstream f(onedir_yt, std::ios::binary); f << "MZ"; }
        assert(lr::find_ytdlp_executable("", fake_mod) == onedir_yt);
        assert(lr::find_ytdlp_executable(lr::wide_to_utf8(self_exe.wstring()), fake_mod) == self_exe);
    }

    // 6. End-to-end SabrinaSync "auto" fallback when backend returns 503 -> Direct Mode
    //    (tests batched yt-dlp URL resolution -> native WinHTTP download for track 1,
    //     plus automatic fallback to yt-dlp download for track 2!)
    MockDirectServer server;
    assert(server.start());
    SetEnvironmentVariableA("LR_TEST_BATCH_BASE_URL", server.base_url().c_str());

    auto st_dir = tmp_dir / "Shoegaze FM";
    std::filesystem::create_directories(st_dir, ec);
    {
        std::ofstream lf(st_dir / "links.txt", std::ios::binary);
        lf << "https://open.spotify.com/playlist/37i9dQZF1DXdLEN7aqioXM\n";
    }

    std::vector<std::pair<int, std::filesystem::path>> ready_tracks;
    std::mutex ready_mu;

    lr::SabrinaSync sync;
    lr::SyncConfig cfg;
    cfg.enabled = true;
    cfg.mode = "auto";
    cfg.backend_url = server.base_url(); // /api/health returns 503 -> triggers fallback!
    cfg.ytdlp_path = lr::wide_to_utf8(self_exe.wstring());
    cfg.mod_dir = tmp_dir;
    cfg.direct_endpoints = server.endpoints();
    cfg.max_tracks_per_link = 50;

    sync.configure(cfg, [&](int station_idx, const std::filesystem::path& path) {
        std::lock_guard<std::mutex> lk(ready_mu);
        ready_tracks.emplace_back(station_idx, path);
    });
    sync.set_stations({ lr::SyncStation{3, st_dir, "Shoegaze FM"} });

    std::atomic<bool> running_flag{true};
    int dl1 = sync.sync_once(running_flag);
    assert(dl1 == 2);
    assert(ready_tracks.size() == 2);
    assert(server.count_path_prefix("GET", "/api/health") == 1);
    assert(server.count_path_prefix("GET", "/yt-audio/MV_3Dpw-BRY.m4a") == 1);

    const auto& red = tiny_red_png();
    const auto& blue = tiny_blue_png();
    bool saw_nightcall = false, saw_alison = false;
    for (const auto& [sidx, p] : ready_tracks) {
        assert(sidx == 3);
        assert(std::filesystem::is_regular_file(p));
        assert(p.parent_path().filename() == "stream_cache");
        // Per-track sidecar cover downloaded alongside audio and resolved by extract_track_cover_bytes()
        auto sidecar = p;
        sidecar.replace_extension(L".jpg");
        assert(std::filesystem::is_regular_file(sidecar));
        assert(lr::extract_track_cover_bytes(p, st_dir) == red);

        std::string payload = read_file_bytes(p);
        if (p.filename() == "Kavinsky - Nightcall.m4a") {
            assert(payload == "MOCK_WINHTTP_M4A_MV_3Dpw-BRY"); // downloaded natively via WinHTTP!
            saw_nightcall = true;
        } else if (p.filename() == "Slowdive - Alison.m4a") {
            assert(payload == "MOCK_M4A_AUDIO_goodStudio1");   // omitted from batch -> fallback yt-dlp!
            saw_alison = true;
        } else {
            assert(false && "Unexpected Direct Mode downloaded filename");
        }
    }
    assert(saw_nightcall && saw_alison);
    SetEnvironmentVariableA("LR_TEST_BATCH_BASE_URL", nullptr);

    // Station icon.jpg downloaded from playlist cover
    assert(std::filesystem::is_regular_file(st_dir / "icon.jpg"));
    assert(read_file_bytes(st_dir / "icon.jpg") ==
           std::string(reinterpret_cast<const char*>(blue.data()), blue.size()));

    // Second sync_once in mode="direct": skips /api/health completely AND downloads 0 already-cached tracks!
    server.clear_requests();
    cfg.mode = "direct";
    sync.configure(cfg, [&](int station_idx, const std::filesystem::path& path) {
        std::lock_guard<std::mutex> lk(ready_mu);
        ready_tracks.emplace_back(station_idx, path);
    });
    int dl2 = sync.sync_once(running_flag);
    assert(dl2 == 0);
    assert(ready_tracks.size() == 2);
    assert(server.count_path_prefix("GET", "/api/health") == 0);

    server.stop();
    std::filesystem::remove_all(tmp_dir, ec);
    std::printf("[PASS] Direct Mode E2E (auto fallback on 503, yt-dlp validation/cancel/playlist, sidecar art, zero re-DL)\n");
}

// ---- Loopback mock Plex Media Server for direct FLAC/MP3 streaming tests (no yt-dlp!) ----

class MockPlexServer {
public:
    MockPlexServer() = default;
    ~MockPlexServer() { stop(); }

    static constexpr const char* kExpectedToken = "plex_secret_token_xyz";
    static std::string flac_bytes() { return "fLaC_MOCK_LOSSLESS_PLEX_TRACK_1"; }
    static std::string mp3_bytes()  { return "ID3_MOCK_PLEX_ALBUM_TRACK_2"; }

    bool start() {
        WSADATA wsa{};
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return false;
        wsa_ok_ = true;

        listen_sock_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listen_sock_ == INVALID_SOCKET) return false;

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        if (bind(listen_sock_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) return false;
        int alen = sizeof(addr);
        if (getsockname(listen_sock_, reinterpret_cast<sockaddr*>(&addr), &alen) != 0) return false;
        port_ = ntohs(addr.sin_port);

        if (listen(listen_sock_, 16) != 0) return false;
        running_.store(true);
        thread_ = std::thread([this]() { serve_loop(); });
        return true;
    }

    void stop() {
        running_.store(false);
        if (listen_sock_ != INVALID_SOCKET) {
            closesocket(listen_sock_);
            listen_sock_ = INVALID_SOCKET;
        }
        if (thread_.joinable()) thread_.join();
        if (wsa_ok_) {
            WSACleanup();
            wsa_ok_ = false;
        }
    }

    std::string base_url() const {
        return "http://127.0.0.1:" + std::to_string(port_);
    }

    size_t count_path(const std::string& path) const {
        std::lock_guard<std::mutex> lk(mu_);
        size_t n = 0;
        for (const auto& r : requests_) {
            if (r.path == path) ++n;
        }
        return n;
    }

    bool all_requests_had_token() const {
        std::lock_guard<std::mutex> lk(mu_);
        if (requests_.empty()) return false;
        for (const auto& r : requests_) {
            if (r.session_header != kExpectedToken) return false;
        }
        return true;
    }

private:
    static std::string lower_str(std::string s) {
        for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return s;
    }

    void send_all(SOCKET s, const std::string& data) {
        size_t sent = 0;
        while (sent < data.size()) {
            int n = send(s, data.data() + sent, static_cast<int>(data.size() - sent), 0);
            if (n <= 0) break;
            sent += static_cast<size_t>(n);
        }
    }

    void send_response(SOCKET s, int code, const std::string& reason,
                       const std::string& content_type, const std::string& body) {
        std::ostringstream oss;
        oss << "HTTP/1.1 " << code << " " << reason << "\r\n"
            << "Content-Type: " << content_type << "\r\n"
            << "Content-Length: " << body.size() << "\r\n"
            << "Connection: close\r\n\r\n";
        send_all(s, oss.str());
        if (!body.empty()) send_all(s, body);
    }

    void handle_client(SOCKET c) {
        DWORD timeout_ms = 5000;
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));

        std::string raw;
        char buf[4096];
        size_t hdr_end = std::string::npos;
        while (hdr_end == std::string::npos) {
            int n = recv(c, buf, sizeof(buf), 0);
            if (n <= 0) return;
            raw.append(buf, static_cast<size_t>(n));
            hdr_end = raw.find("\r\n\r\n");
            if (raw.size() > 65536) return;
        }

        std::string header_part = raw.substr(0, hdr_end);
        std::istringstream hss(header_part);
        std::string req_line;
        std::getline(hss, req_line);
        if (!req_line.empty() && req_line.back() == '\r') req_line.pop_back();

        std::istringstream rlss(req_line);
        std::string method, path;
        rlss >> method >> path;

        std::string plex_token;
        std::string hline;
        while (std::getline(hss, hline)) {
            if (!hline.empty() && hline.back() == '\r') hline.pop_back();
            size_t col = hline.find(':');
            if (col == std::string::npos) continue;
            if (lower_str(lr::trim(hline.substr(0, col))) == "x-plex-token") {
                plex_token = lr::trim(hline.substr(col + 1));
            }
        }

        {
            std::lock_guard<std::mutex> lk(mu_);
            requests_.push_back(RecordedRequest{method, path, plex_token, {}});
        }

        if (plex_token != kExpectedToken) {
            send_response(c, 401, "Unauthorized", "application/json", R"({"error":"missing token"})");
            return;
        }

        const auto& red = tiny_red_png();
        const auto& blue = tiny_blue_png();

        if (path == "/playlists/42/items") {
            std::string resp = R"JSON({
                "MediaContainer": {
                    "title": "Vice Hi-Fi",
                    "composite": "/art/plex_station.png",
                    "Metadata": [
                        {
                            "ratingKey": "901",
                            "type": "track",
                            "title": "Nightcall",
                            "grandparentTitle": "Kavinsky",
                            "parentTitle": "OutRun",
                            "duration": 258000,
                            "thumb": "/art/plex_track.png",
                            "Media": [{
                                "container": "flac",
                                "Part": [{
                                    "key": "/library/parts/901/file.flac",
                                    "file": "/music/Kavinsky - Nightcall.flac",
                                    "container": "flac"
                                }]
                            }]
                        }
                    ]
                }
            })JSON";
            send_response(c, 200, "OK", "application/json", resp);
        } else if (path == "/library/metadata/100") {
            // Generic album metadata -> triggers automatic /children expansion!
            std::string resp = R"JSON({
                "MediaContainer": {
                    "Metadata": [{
                        "ratingKey": "100",
                        "type": "album",
                        "title": "Souvlaki",
                        "thumb": "/art/plex_station.png"
                    }]
                }
            })JSON";
            send_response(c, 200, "OK", "application/json", resp);
        } else if (path == "/library/metadata/100/children") {
            std::string resp = R"JSON({
                "MediaContainer": {
                    "parentTitle": "Souvlaki",
                    "Metadata": [{
                        "ratingKey": "902",
                        "type": "track",
                        "title": "Alison",
                        "grandparentTitle": "Slowdive",
                        "parentTitle": "Souvlaki",
                        "duration": 231000,
                        "thumb": "/art/plex_track.png",
                        "Media": [{
                            "container": "mp3",
                            "Part": [{
                                "key": "/library/parts/902/file.mp3",
                                "file": "/music/Slowdive - Alison.mp3",
                                "container": "mp3"
                            }]
                        }]
                    }]
                }
            })JSON";
            send_response(c, 200, "OK", "application/json", resp);
        } else if (path == "/library/parts/901/file.flac") {
            send_response(c, 200, "OK", "audio/flac", flac_bytes());
        } else if (path == "/library/parts/902/file.mp3") {
            send_response(c, 200, "OK", "audio/mpeg", mp3_bytes());
        } else if (path == "/art/plex_track.png") {
            send_response(c, 200, "OK", "image/png",
                          std::string(reinterpret_cast<const char*>(red.data()), red.size()));
        } else if (path == "/art/plex_station.png") {
            send_response(c, 200, "OK", "image/png",
                          std::string(reinterpret_cast<const char*>(blue.data()), blue.size()));
        } else {
            send_response(c, 404, "Not Found", "application/json", R"({"error":"not found"})");
        }
    }

    void serve_loop() {
        while (running_.load()) {
            SOCKET c = accept(listen_sock_, nullptr, nullptr);
            if (c == INVALID_SOCKET) {
                if (!running_.load()) break;
                continue;
            }
            handle_client(c);
            closesocket(c);
        }
    }

    bool wsa_ok_ = false;
    SOCKET listen_sock_ = INVALID_SOCKET;
    uint16_t port_ = 0;
    std::atomic<bool> running_{false};
    std::thread thread_;
    mutable std::mutex mu_;
    std::vector<RecordedRequest> requests_;
};

void test_plex_direct_sync_without_ytdlp() {
    MockPlexServer plex;
    assert(plex.start());

    auto tmp_dir = std::filesystem::temp_directory_path() / "lr_test_plex_e2e";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    auto st_dir = tmp_dir / "Plex Radio";
    std::filesystem::create_directories(st_dir, ec);

    // Mix plex:// playlist link + Plex Web app.plex.tv album link (tests #fragment key= + album expansion!)
    {
        std::ofstream lf(st_dir / "links.txt", std::ios::binary);
        lf << "plex://playlist/42\n"
           << "https://app.plex.tv/desktop/#!/server/abc123/details?key=%2Flibrary%2Fmetadata%2F100\n";
    }

    std::vector<std::pair<int, std::filesystem::path>> ready_tracks;
    std::mutex ready_mu;

    lr::SabrinaSync sync;
    lr::SyncConfig cfg;
    cfg.enabled = true;
    cfg.mode = "direct";
    cfg.ytdlp_path = "C:\\nonexistent\\missing_ytdlp_must_not_be_needed.exe";
    cfg.mod_dir = tmp_dir; // No yt-dlp.exe anywhere here!
    cfg.plex_url = plex.base_url();
    cfg.plex_token = MockPlexServer::kExpectedToken;
    cfg.max_tracks_per_link = 50;

    sync.configure(cfg, [&](int station_idx, const std::filesystem::path& path) {
        std::lock_guard<std::mutex> lk(ready_mu);
        ready_tracks.emplace_back(station_idx, path);
    });
    sync.set_stations({ lr::SyncStation{5, st_dir, "Plex Radio"} });

    std::atomic<bool> running_flag{true};
    int dl1 = sync.sync_once(running_flag);
    assert(dl1 == 2);
    assert(ready_tracks.size() == 2);
    assert(plex.all_requests_had_token());

    const auto& red = tiny_red_png();
    const auto& blue = tiny_blue_png();
    bool saw_flac = false, saw_mp3 = false;
    for (const auto& [sidx, p] : ready_tracks) {
        assert(sidx == 5);
        assert(std::filesystem::is_regular_file(p));
        assert(p.parent_path().filename() == "stream_cache");
        assert(lr::extract_track_cover_bytes(p, st_dir) == red);
        if (p.filename() == "Kavinsky - Nightcall.flac") {
            assert(read_file_bytes(p) == MockPlexServer::flac_bytes());
            saw_flac = true;
        } else if (p.filename() == "Slowdive - Alison.mp3") {
            assert(read_file_bytes(p) == MockPlexServer::mp3_bytes());
            saw_mp3 = true;
        } else {
            assert(false && "Unexpected Plex filename");
        }
    }
    assert(saw_flac && saw_mp3);
    assert(read_file_bytes(st_dir / "icon.jpg") ==
           std::string(reinterpret_cast<const char*>(blue.data()), blue.size()));

    // Second sync pass: zero re-downloads!
    int dl2 = sync.sync_once(running_flag);
    assert(dl2 == 0);
    assert(ready_tracks.size() == 2);
    assert(plex.count_path("/library/parts/901/file.flac") == 1);
    assert(plex.count_path("/library/parts/902/file.mp3") == 1);

    plex.stop();
    std::filesystem::remove_all(tmp_dir, ec);
    std::printf("[PASS] Plex Direct Sync E2E (X-Plex-Token, FLAC/MP3, album expansion, sidecar art, NO yt-dlp needed)\n");
}

void test_wheel_ordering() {
    using lr::engine::TestWheelItem;
    using lr::engine::WheelOrder;

    std::vector<TestWheelItem> vanilla = {
        { 0x101, "Afro Bank FM", false, false, 0 },
        { 0x102, "Back Country Radio", false, false, 0 },
        { 0x103, "Symphony FM", false, false, 0 },
        { 0x104, "The Wipe", false, false, 0 },
        { 0x105, "VCRR", false, false, 0 },
    };

    std::vector<TestWheelItem> custom = {
        { 0x201, "Zebra FM", true, false, 0 },
        { 0x202, "Souvlaki", true, false, 0 },
        { 0x203, "90s Hip-Hop", true, false, 0 },
        { 0x204, "Custom Radio", true, false, 0 },
    };

    // 1. Alphabetical: 90s -> Afro -> Back Country -> Custom -> Souvlaki -> Symphony -> The Wipe -> VCRR -> Zebra
    {
        auto got = lr::engine::test_order_wheel_items(vanilla, custom, WheelOrder::Alphabetical);
        std::vector<uintptr_t> expected = { 0x203, 0x101, 0x102, 0x204, 0x202, 0x103, 0x104, 0x105, 0x201 };
        assert(got == expected);
    }

    // 2. First: all custom A->Z first, then vanilla
    {
        auto got = lr::engine::test_order_wheel_items(vanilla, custom, WheelOrder::First);
        std::vector<uintptr_t> expected = { 0x203, 0x204, 0x202, 0x201, 0x101, 0x102, 0x103, 0x104, 0x105 };
        assert(got == expected);
    }

    // 3. Last: all vanilla first, then custom A->Z
    {
        auto got = lr::engine::test_order_wheel_items(vanilla, custom, WheelOrder::Last);
        std::vector<uintptr_t> expected = { 0x101, 0x102, 0x103, 0x104, 0x105, 0x203, 0x204, 0x202, 0x201 };
        assert(got == expected);
    }

    // 4. Per-station manual order override (`order = 1` pins Zebra FM to slot 1)
    {
        auto custom_pinned = custom;
        custom_pinned[0].has_manual_order = true;
        custom_pinned[0].manual_order = 1;
        auto got = lr::engine::test_order_wheel_items(vanilla, custom_pinned, WheelOrder::Alphabetical);
        assert(got.front() == 0x201);
        assert(got.size() == vanilla.size() + custom.size());
    }

    std::printf("[PASS] Radio wheel ordering (alphabetical, first, last, per-station manual order)\n");
}

void test_defragment_fmp4() {
    auto be32 = [](uint32_t v) -> std::vector<uint8_t> {
        return { uint8_t(v >> 24), uint8_t(v >> 16), uint8_t(v >> 8), uint8_t(v) };
    };
    auto box = [&](const char cc[4], const std::vector<uint8_t>& body) -> std::vector<uint8_t> {
        auto out = be32(static_cast<uint32_t>(8 + body.size()));
        out.insert(out.end(), cc, cc + 4);
        out.insert(out.end(), body.begin(), body.end());
        return out;
    };
    auto cat = [](std::initializer_list<std::vector<uint8_t>> parts) -> std::vector<uint8_t> {
        std::vector<uint8_t> out;
        for (const auto& p : parts) out.insert(out.end(), p.begin(), p.end());
        return out;
    };

    // Minimal valid fragmented DASH M4A (`ftypdash` + `moov` with empty `stsz` + `moof`/`mdat` with 2 samples)
    std::vector<uint8_t> ftyp_p = { 'd','a','s','h', 0,0,0,0, 'i','s','o','6', 'm','p','4','1' };
    auto ftyp = box("ftyp", ftyp_p);

    std::vector<uint8_t> mvhd_p(100, 0);
    mvhd_p[12] = 0; mvhd_p[13] = 0; mvhd_p[14] = 0x03; mvhd_p[15] = 0xE8; // timescale=1000, dur=0
    auto mvhd = box("mvhd", mvhd_p);

    std::vector<uint8_t> trex_p(24, 0);
    trex_p[14] = 0x04; trex_p[15] = 0x00; // default_sample_duration = 1024
    auto mvex = box("mvex", box("trex", trex_p));

    std::vector<uint8_t> tkhd_p(84, 0);
    auto tkhd = box("tkhd", tkhd_p);

    std::vector<uint8_t> mdhd_p(24, 0);
    mdhd_p[14] = 0xAC; mdhd_p[15] = 0x44; // timescale = 44100, dur = 0
    auto mdhd = box("mdhd", mdhd_p);

    auto hdlr = box("hdlr", std::vector<uint8_t>(24, 0));
    auto smhd = box("smhd", std::vector<uint8_t>(8, 0));
    auto dinf = box("dinf", std::vector<uint8_t>(28, 0));
    auto stsd = box("stsd", std::vector<uint8_t>(16, 0));
    auto stsz_empty = box("stsz", std::vector<uint8_t>(12, 0)); // sample_count = 0
    auto stbl = box("stbl", cat({ stsd, stsz_empty }));
    auto minf = box("minf", cat({ smhd, dinf, stbl }));
    auto mdia = box("mdia", cat({ mdhd, hdlr, minf }));
    auto trak = box("trak", cat({ tkhd, mdia }));
    auto moov = box("moov", cat({ mvhd, mvex, trak }));

    std::vector<uint8_t> payload_bytes = { 'A','A','C','1','B','B','B','C','C' }; // sample1=4B, sample2=5B
    auto tfhd = box("tfhd", std::vector<uint8_t>(8, 0));
    // trun flags = 0x000201 (data_offset_present | sample_size_present)
    auto make_trun = [&](uint32_t data_off) {
        std::vector<uint8_t> p = { 0, 0x00, 0x02, 0x01 };
        auto sc = be32(2); p.insert(p.end(), sc.begin(), sc.end());
        auto d0 = be32(data_off); p.insert(p.end(), d0.begin(), d0.end());
        auto s1 = be32(4); p.insert(p.end(), s1.begin(), s1.end());
        auto s2 = be32(5); p.insert(p.end(), s2.begin(), s2.end());
        return box("trun", p);
    };
    auto moof_probe = box("moof", box("traf", cat({ tfhd, make_trun(0) })));
    uint32_t data_off = static_cast<uint32_t>(moof_probe.size() + 8); // right into mdat payload
    auto moof = box("moof", box("traf", cat({ tfhd, make_trun(data_off) })));
    auto mdat = box("mdat", payload_bytes);

    auto fmp4 = cat({ ftyp, moov, moof, mdat });

    auto tmp_file = std::filesystem::temp_directory_path() / "lr_test_fmp4_defrag.m4a";
    std::error_code ec;
    {
        std::ofstream f(tmp_file, std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(fmp4.data()), static_cast<std::streamsize>(fmp4.size()));
    }

    assert(lr::defragment_mp4_if_needed(tmp_file));
    assert(!lr::defragment_mp4_if_needed(tmp_file)); // idempotent on second call

    std::string fixed = read_file_bytes(tmp_file);
    assert(fixed.size() > 64);
    assert(fixed.substr(4, 8) == "ftypM4A ");
    assert(fixed.find("moof") == std::string::npos);
    assert(fixed.find("AAC1BBBCC") != std::string::npos);

    std::filesystem::remove(tmp_file, ec);
    std::printf("[PASS] DASH fMP4 (ftypdash -> standard M4A) lossless defragmenter\n");
}

void test_sync_wheel_error_status() {
    // 1. Unit tests for concise wheel error classification
    auto e_yt = lr::format_sync_error_for_wheel("", true, false);
    assert(e_yt.title == "yt-dlp.exe missing");
    assert(e_yt.subtitle.find("Install-Local-Radio.cmd") != std::string::npos);

    auto e_priv = lr::format_sync_error_for_wheel("Tidal embed page missing tidalMediaSessionMetadata (playlist may be private)", false, false);
    assert(e_priv.title == "Playlist private or invalid");

    auto e_plex = lr::format_sync_error_for_wheel("plex: HTTP 401 unauthorized (check plex_token)", false, false);
    assert(e_plex.title == "Playlist private or invalid" || e_plex.title == "Plex server unreachable");

    auto e_plex2 = lr::format_sync_error_for_wheel("plex: server connection refused", false, false);
    assert(e_plex2.title == "Plex server unreachable");

    auto e_dl = lr::format_sync_error_for_wheel("yt-dlp exited with code 1", false, true);
    assert(e_dl.title == "Audio download failed");

    // 2. End-to-end SabrinaSync status callback when yt-dlp is missing in direct mode
    auto tmp_dir = std::filesystem::temp_directory_path() / "lr_test_wheel_status";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    auto st_dir = tmp_dir / "stations" / "Broken Radio";
    std::filesystem::create_directories(st_dir, ec);
    {
        std::ofstream f(st_dir / "links.txt", std::ios::trunc);
        f << "https://open.spotify.com/playlist/37i9dQZF1DXdLEN7aqioXM\n";
    }

    lr::SyncConfig cfg;
    cfg.enabled = true;
    cfg.mode = "direct";
    cfg.mod_dir = tmp_dir;
    cfg.ytdlp_path = (tmp_dir / "nonexistent_ytdlp.exe").string();

    std::string got_title, got_sub;
    int got_idx = -1;
    lr::SabrinaSync sync;
    sync.configure(
        cfg,
        [](int, const std::filesystem::path&) {},
        [&](int idx, const std::string& t, const std::string& s) {
            got_idx = idx;
            got_title = t;
            got_sub = s;
        });
    sync.set_stations({ lr::SyncStation{ 3, st_dir, "Broken Radio" } });

    std::atomic<bool> run{true};
    int dl = sync.sync_once(run);
    assert(dl == 0);
    // Note: if system PATH happens to have yt-dlp.exe it could still fail resolve or succeed;
    // only assert missing-ytdlp when no yt-dlp exists on PATH, otherwise assert status_cb fired if dl==0.
    if (lr::find_ytdlp_executable(cfg.ytdlp_path, cfg.mod_dir).empty()) {
        assert(got_idx == 3);
        assert(got_title == "yt-dlp.exe missing");
        assert(!got_sub.empty());
    }

    std::filesystem::remove_all(tmp_dir, ec);
    std::printf("[PASS] Actionable sync error wheel status & callback\n");
}

// Self-mocking PE helper mode so tests exercise real CreateProcessW(ytdlp_exe, ...) without cmd.exe
int maybe_run_mock_ytdlp(int argc, char** argv) {
    if (argc < 2) return -1;
    std::string first = argv[1];
    if (first == "--no-playlist") {
        bool is_batch_print = false;
        std::string out_tmpl;
        for (int i = 1; i < argc; ++i) {
            std::string a = argv[i];
            if (a == "--skip-download") is_batch_print = true;
            if (a == "-o" && i + 1 < argc) out_tmpl = argv[i + 1];
        }

        if (is_batch_print) {
            char base_buf[512]{};
            DWORD n = GetEnvironmentVariableA("LR_TEST_BATCH_BASE_URL", base_buf, sizeof(base_buf));
            if (n == 0 || n >= sizeof(base_buf)) return 0; // empty -> exercises fallback path
            std::string base(base_buf, n);
            for (int i = 1; i < argc; ++i) {
                std::string vid = lr::extract_youtube_video_id(argv[i]);
                if (vid == "MV_3Dpw-BRY") {
                    std::printf("%s\tm4a\thttps\tMockAgent/1.0\t%s/yt-audio/%s.m4a\n",
                                vid.c_str(), base.c_str(), vid.c_str());
                }
                // Deliberately omit goodStudio1 so the test also proves automatic yt-dlp fallback!
            }
            std::fflush(stdout);
            return 0;
        }

        std::string url = argv[argc - 1];
        std::string vid = lr::extract_youtube_video_id(url);
        if (vid == "sleepTest01") {
            for (int i = 0; i < 200; ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            return 1;
        }
        if (out_tmpl.empty() || !lr::is_valid_youtube_video_id(vid)) return 2;
        const std::string marker = ".%(ext)s";
        size_t pos = out_tmpl.rfind(marker);
        if (pos == std::string::npos) return 3;
        std::string dest = out_tmpl.substr(0, pos) + ".m4a";
        std::ofstream f(std::filesystem::path(lr::utf8_to_wide(dest)), std::ios::binary | std::ios::trunc);
        if (!f) return 4;
        f << "MOCK_M4A_AUDIO_" << vid;
        return 0;
    }
    if (first == "--flat-playlist") {
        std::printf(
            "{\"title\":\"Mock YT Playlist\",\"entries\":["
            "{\"id\":\"goodStudio1\",\"title\":\"Alison\",\"uploader\":\"Slowdive - Topic\",\"duration\":231},"
            "{\"id\":\"deletedVid1\",\"title\":\"[Deleted video]\",\"uploader\":\"Nobody\",\"duration\":0}"
            "]}\n");
        std::fflush(stdout);
        return 0;
    }
    return -1;
}

} // namespace

// CNF 2.0 maps the title itself, so it is not in the module list: find it at its preferred base.
void test_find_manually_mapped_title() {
    using namespace lr::game;
    constexpr uintptr_t kBase = 0x140000000ULL;
    constexpr size_t kSize = 184995840;
    assert(lr::hook::find_game_image() == 0);
    void* mem = VirtualAlloc(reinterpret_cast<void*>(kBase), kSize, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
    if (!mem) {
        std::printf("[SKIP] Manually mapped title (0x140000000 is in use by this test process)\n");
        return;
    }
    assert(lr::hook::find_game_image() == 0); // blank memory

    IMAGE_DOS_HEADER dos{};
    dos.e_magic = IMAGE_DOS_SIGNATURE;
    dos.e_lfanew = 0x80;
    IMAGE_NT_HEADERS64 nt{};
    nt.Signature = IMAGE_NT_SIGNATURE;
    nt.FileHeader.TimeDateStamp = 0x6AF783D4;
    nt.OptionalHeader.SizeOfImage = static_cast<DWORD>(kSize);
    std::memcpy(mem, &dos, sizeof(dos));
    std::memcpy(static_cast<char*>(mem) + 0x80, &nt, sizeof(nt));
    assert(lr::hook::find_game_image() == 0); // right header, no code yet

    auto put = [&](uintptr_t rva, const uint8_t* bytes, size_t n) {
        std::memcpy(reinterpret_cast<void*>(kBase + rva), bytes, n);
    };
    put(FN_CREATE_STREAM, PRO_CREATE_STREAM, sizeof(PRO_CREATE_STREAM));
    put(FN_TEXT_RESOLVE, PRO_TEXT_RESOLVE, sizeof(PRO_TEXT_RESOLVE));
    put(FN_TITLE_KEY, PRO_KEY, sizeof(PRO_KEY));
    put(FN_ARTIST_KEY, PRO_KEY, sizeof(PRO_KEY));
    put(FN_TITLE_STREAM_KEY, PRO_STREAM_KEY, sizeof(PRO_STREAM_KEY));
    put(FN_ARTIST_STREAM_KEY, PRO_STREAM_KEY, sizeof(PRO_STREAM_KEY));
    put(FN_ASSET_LOOKUP, PRO_LOOKUP, sizeof(PRO_LOOKUP));
    put(FN_ASSET_LOADED, PRO_LOADED, sizeof(PRO_LOADED));
    size_t size = 0;
    assert(lr::hook::find_game_image(&size) == kBase);
    assert(size == kSize);

    nt.FileHeader.TimeDateStamp ^= 1; // another build
    std::memcpy(static_cast<char*>(mem) + 0x80, &nt, sizeof(nt));
    assert(lr::hook::find_game_image() == 0);
    VirtualFree(mem, 0, MEM_RELEASE);
    std::printf("[PASS] Manually mapped title (CNF 2.0) detection\n");
}

// 44.1 kHz AAC must come out at 48 kHz stereo with its pitch and length intact (Windows and Wine/Proton).
void test_m4a_pitch_and_length() {
    const char* env = std::getenv("LR_TEST_DATA");
    std::filesystem::path dir = env ? std::filesystem::path(env)
                                    : std::filesystem::path(__FILE__).parent_path() / "data";
    for (const char* name : { "tone440_44100_stereo.m4a", "tone440_44100_mono.m4a" }) {
        auto tmp = std::filesystem::temp_directory_path() / name; // open() may rewrite fragmented files
        std::filesystem::copy_file(dir / name, tmp, std::filesystem::copy_options::overwrite_existing);
        lr::AudioDecoder dec;
        bool opened = dec.open(tmp);
        assert(opened);
        std::vector<float> buf(960 * 2);
        size_t frames = 0, crossings = 0, n = 0;
        float last = 0.0f, channel_diff = 0.0f;
        while ((n = dec.read_frames(buf.data(), 960)) > 0) {
            for (size_t i = 0; i < n; ++i) {
                float l = buf[i * 2];
                // Only the steady middle 2 s: AAC padding at both ends holds near-silent noise.
                size_t at = frames + i;
                if (at >= 24000 && at < 120000 && last < 0.0f && l >= 0.0f) ++crossings;
                last = l;
                channel_diff = std::max(channel_diff, std::fabs(l - buf[i * 2 + 1]));
            }
            frames += n;
        }
        dec.close();
        double sec = static_cast<double>(frames) / 48000.0;
        double hz = static_cast<double>(crossings) / 2.0;
        std::printf("       %s: %.3f s, %.1f Hz\n", name, sec, hz);
        assert(std::fabs(sec - 3.0) < 0.1);
        assert(std::fabs(hz - 440.0) < 1.5);
        assert(channel_diff < 0.01f);
        std::error_code ec;
        std::filesystem::remove(tmp, ec);
    }
    std::printf("[PASS] M4A/AAC 44.1k stereo & mono -> 48k stereo keeps pitch and length\n");
}

int main(int argc, char** argv) {
    int mock_rc = maybe_run_mock_ytdlp(argc, argv);
    if (mock_rc >= 0) return mock_rc;

    test_hash_and_sha256();
    test_ring_buffer();
    test_audio_decoder_and_loudness();
    test_tags_and_icon();
    test_row_scan();
    test_embedded_album_covers_and_view_steer();
    test_json_min();
    test_links_and_platform_classification();
    test_synced_store_and_sanitize_filename();
    test_http_client_and_sabrina_sync_e2e();
    test_track_matcher();
    test_per_track_sidecar_cover();
    test_direct_resolver_mock_http();
    test_direct_mode_auto_fallback_and_ytdlp();
    test_plex_direct_sync_without_ytdlp();
    test_wheel_ordering();
    test_defragment_fmp4();
    test_sync_wheel_error_status();
    test_find_manually_mapped_title();
    test_m4a_pitch_and_length();
    std::printf("ALL TESTS PASSED!\n");
    return 0;
}
