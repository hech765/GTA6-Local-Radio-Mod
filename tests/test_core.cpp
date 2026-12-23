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

} // namespace

int main() {
    test_hash_and_sha256();
    test_ring_buffer();
    test_audio_decoder_and_loudness();
    test_tags_and_icon();
    test_row_scan();
    std::printf("ALL TESTS PASSED!\n");
    return 0;
}
