#pragma once

#include "common.hpp"
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

namespace lr {

// Decodes MP3/FLAC/WAV/OGG via miniaudio+stb_vorbis, with Windows Media Foundation
// fallback for M4A/AAC/WMA/Opus. Always outputs 48,000 Hz stereo f32 PCM.
class AudioDecoder {
public:
    AudioDecoder();
    ~AudioDecoder();
    AudioDecoder(const AudioDecoder&) = delete;
    AudioDecoder& operator=(const AudioDecoder&) = delete;

    bool open(const std::filesystem::path& path);
    void close();
    bool is_open() const;

    // Seek to timestamp in seconds (best-effort; clamped to [0, duration]).
    bool seek_seconds(double sec);

    // Total duration in seconds (0.0 if unknown).
    double duration_seconds() const;

    // Decode up to `max_frames` interleaved stereo f32 frames. Returns frames read (0 on EOF).
    size_t read_frames(float* out_stereo, size_t max_frames);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Lightweight stereo-linked lookahead-free peak limiter (prevents clipping on boosted tracks).
class SoftLimiter {
public:
    void reset() { gain_ = 1.0f; }
    void process(float* interleaved_stereo, size_t frames, float pre_gain);

private:
    float gain_ = 1.0f;
};

// Fast cached integrated-loudness helper (ITU-R BS.1770 K-weighted RMS) targeting -14 LUFS.
class LoudnessCache {
public:
    void load(const std::filesystem::path& cache_file);
    void save();

    // Returns linear gain multiplier for `path` to hit `target_lufs` (clamped to [-12 dB, +12 dB]).
    // Uses ReplayGain tag if present, else cached measurement, else fast sampled K-weighted measurement.
    float get_track_gain(const std::filesystem::path& path,
                         bool has_replaygain,
                         float replaygain_db,
                         float target_lufs);

private:
    mutable std::mutex mu_;
    std::filesystem::path file_;
    std::unordered_map<std::string, float> lufs_by_key_;
    bool dirty_ = false;
};

// Check whether a file extension is a supported local audio format.
bool is_supported_audio_ext(const std::filesystem::path& path);

// If `path` is a DASH fragmented MP4/M4A (`ftypdash` / `moof`+`mdat` with empty `stsz`,
// which Windows Media Foundation returns 0 frames for), losslessly remux it in-place into
// a standard seekable `.m4a` (`ftypM4A ` + populated `stts`/`stsc`/`stsz`/`stco` + `mdat`).
// Returns true if the file was defragmented on disk, false if untouched or not fragmented.
bool defragment_mp4_if_needed(const std::filesystem::path& path);

} // namespace lr
