#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#undef WIN32_LEAN_AND_MEAN
#undef NOMINMAX

#include "../src/audio_decoder.hpp"
#include "../src/common.hpp"
#include "../src/engine_hooks.hpp"
#include "../src/game.hpp"
#include "../src/http_client.hpp"
#include "../src/icon_loader.hpp"
#include "../src/json_min.hpp"
#include "../src/ring_buffer.hpp"
#include "../src/sabrina_sync.hpp"
#include "../src/tags.hpp"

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

} // namespace

int main() {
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
    std::printf("ALL TESTS PASSED!\n");
    return 0;
}
