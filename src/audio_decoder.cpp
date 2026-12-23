#include "audio_decoder.hpp"

#define MA_NO_DEVICE_IO
#define MA_NO_THREADING
#define MA_NO_GENERATION
#define MA_NO_ENCODING
#define MA_NO_ENGINE
#define MA_NO_NODE_GRAPH
#define MA_NO_RESOURCE_MANAGER
#include "../third_party/miniaudio.h"

#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>

#include <algorithm>
#include <cmath>
#include <fstream>
#include <sstream>
#include <vector>

namespace lr {
namespace {

// Dynamically loaded Media Foundation entrypoints so the DLL has zero hard import failures
// if MF isn't needed or on stripped Windows installs.
struct MfApi {
    HMODULE mfplat = nullptr;
    HMODULE mfreadwrite = nullptr;
    using StartupFn = HRESULT(WINAPI*)(ULONG, DWORD);
    using CreateReaderFn = HRESULT(WINAPI*)(LPCWSTR, IMFAttributes*, IMFSourceReader**);
    using CreateMediaTypeFn = HRESULT(WINAPI*)(IMFMediaType**);

    StartupFn startup = nullptr;
    CreateReaderFn create_reader = nullptr;
    CreateMediaTypeFn create_media_type = nullptr;
    bool ready = false;

    static MfApi& get() {
        static MfApi api;
        return api;
    }

    MfApi() {
        mfplat = LoadLibraryW(L"mfplat.dll");
        mfreadwrite = LoadLibraryW(L"mfreadwrite.dll");
        if (!mfplat || !mfreadwrite) return;
        startup = reinterpret_cast<StartupFn>(GetProcAddress(mfplat, "MFStartup"));
        create_media_type = reinterpret_cast<CreateMediaTypeFn>(GetProcAddress(mfplat, "MFCreateMediaType"));
        create_reader = reinterpret_cast<CreateReaderFn>(GetProcAddress(mfreadwrite, "MFCreateSourceReaderFromURL"));
        if (startup && create_media_type && create_reader) {
            if (SUCCEEDED(startup(MF_VERSION, MFSTARTUP_NOSOCKET))) {
                ready = true;
            }
        }
    }
};

// Simple ITU-R BS.1770 K-weighting biquad pair at 48 kHz
struct Biquad {
    double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
    double z1 = 0, z2 = 0;
    double step(double x) {
        double y = b0 * x + z1;
        z1 = b1 * x - a1 * y + z2;
        z2 = b2 * x - a2 * y;
        return y;
    }
};

struct KWeightFilter {
    // Stage 1: High-shelf (+4 dB @ ~1.68 kHz), 48 kHz
    Biquad shelf_l{ 1.53512485958697, -2.69169618940638, 1.19839281085285, -1.69065929318241, 0.73248077421585 };
    Biquad shelf_r{ 1.53512485958697, -2.69169618940638, 1.19839281085285, -1.69065929318241, 0.73248077421585 };
    // Stage 2: High-pass (~38 Hz), 48 kHz
    Biquad hp_l{ 1.0, -2.0, 1.0, -1.99004745483398, 0.99007225036621 };
    Biquad hp_r{ 1.0, -2.0, 1.0, -1.99004745483398, 0.99007225036621 };

    double process_energy(const float* stereo, size_t frames) {
        double sum = 0.0;
        for (size_t i = 0; i < frames; ++i) {
            double l = hp_l.step(shelf_l.step(stereo[i * 2 + 0]));
            double r = hp_r.step(shelf_r.step(stereo[i * 2 + 1]));
            sum += l * l + r * r;
        }
        return sum;
    }
};

} // namespace

struct AudioDecoder::Impl {
    enum class Backend { None, MiniAudio, MediaFoundation };
    Backend backend = Backend::None;

    // miniaudio state
    ma_decoder ma{};
    bool ma_init = false;

    // Media Foundation state
    IMFSourceReader* mf_reader = nullptr;
    std::vector<float> mf_pending;
    size_t mf_offset = 0;
    bool mf_eof = false;

    double duration_sec = 0.0;

    void close() {
        if (ma_init) {
            ma_decoder_uninit(&ma);
            ma_init = false;
        }
        if (mf_reader) {
            mf_reader->Release();
            mf_reader = nullptr;
        }
        mf_pending.clear();
        mf_offset = 0;
        mf_eof = false;
        duration_sec = 0.0;
        backend = Backend::None;
    }

    ~Impl() { close(); }
};

AudioDecoder::AudioDecoder() : impl_(std::make_unique<Impl>()) {}
AudioDecoder::~AudioDecoder() = default;

bool AudioDecoder::open(const std::filesystem::path& path) {
    close();

    // 1. Try miniaudio (native WAV, MP3, FLAC, OGG/Vorbis -> 48 kHz stereo f32)
    ma_decoder_config cfg = ma_decoder_config_init(ma_format_f32, 2, kSampleRate);
    if (ma_decoder_init_file_w(path.c_str(), &cfg, &impl_->ma) == MA_SUCCESS) {
        impl_->ma_init = true;
        impl_->backend = Impl::Backend::MiniAudio;
        ma_uint64 len_frames = 0;
        if (ma_decoder_get_length_in_pcm_frames(&impl_->ma, &len_frames) == MA_SUCCESS && len_frames > 0) {
            impl_->duration_sec = static_cast<double>(len_frames) / static_cast<double>(kSampleRate);
        }
        return true;
    }

    // 2. Fallback: Windows Media Foundation (M4A, AAC, WMA, Opus, etc.)
    auto& mf = MfApi::get();
    if (!mf.ready) return false;

    IMFSourceReader* reader = nullptr;
    if (FAILED(mf.create_reader(path.c_str(), nullptr, &reader)) || !reader) return false;

    IMFMediaType* out_type = nullptr;
    if (FAILED(mf.create_media_type(&out_type)) || !out_type) {
        reader->Release();
        return false;
    }

    out_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    out_type->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_Float);
    out_type->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
    out_type->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kSampleRate);
    out_type->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 32);
    out_type->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 8);
    out_type->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, kSampleRate * 8);

    HRESULT hr = reader->SetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), nullptr, out_type);
    out_type->Release();
    if (FAILED(hr)) {
        reader->Release();
        return false;
    }

    // Query duration (in 100-ns units)
    PROPVARIANT var;
    PropVariantInit(&var);
    if (SUCCEEDED(reader->GetPresentationAttribute(static_cast<DWORD>(MF_SOURCE_READER_MEDIASOURCE),
                                                   MF_PD_DURATION, &var))) {
        if (var.vt == VT_UI8) {
            impl_->duration_sec = static_cast<double>(var.uhVal.QuadPart) / 1e7;
        }
        PropVariantClear(&var);
    }

    impl_->mf_reader = reader;
    impl_->backend = Impl::Backend::MediaFoundation;
    return true;
}

void AudioDecoder::close() { impl_->close(); }
bool AudioDecoder::is_open() const { return impl_->backend != Impl::Backend::None; }
double AudioDecoder::duration_seconds() const { return impl_->duration_sec; }

bool AudioDecoder::seek_seconds(double sec) {
    if (!is_open()) return false;
    if (sec < 0.0) sec = 0.0;
    if (impl_->duration_sec > 0.0 && sec >= impl_->duration_sec) {
        sec = std::fmod(sec, impl_->duration_sec);
    }

    if (impl_->backend == Impl::Backend::MiniAudio) {
        ma_uint64 target = static_cast<ma_uint64>(sec * static_cast<double>(kSampleRate));
        return ma_decoder_seek_to_pcm_frame(&impl_->ma, target) == MA_SUCCESS;
    }

    if (impl_->backend == Impl::Backend::MediaFoundation && impl_->mf_reader) {
        PROPVARIANT var;
        PropVariantInit(&var);
        var.vt = VT_I8;
        var.hVal.QuadPart = static_cast<LONGLONG>(sec * 1e7);
        HRESULT hr = impl_->mf_reader->SetCurrentPosition(GUID_NULL, var);
        PropVariantClear(&var);
        impl_->mf_pending.clear();
        impl_->mf_offset = 0;
        impl_->mf_eof = false;
        return SUCCEEDED(hr);
    }
    return false;
}

size_t AudioDecoder::read_frames(float* out_stereo, size_t max_frames) {
    if (!is_open() || !out_stereo || max_frames == 0) return 0;

    if (impl_->backend == Impl::Backend::MiniAudio) {
        ma_uint64 got = 0;
        ma_result res = ma_decoder_read_pcm_frames(&impl_->ma, out_stereo, max_frames, &got);
        if (res != MA_SUCCESS && res != MA_AT_END) return 0;
        return static_cast<size_t>(got);
    }

    if (impl_->backend == Impl::Backend::MediaFoundation && impl_->mf_reader) {
        size_t written = 0;
        while (written < max_frames) {
            size_t avail_floats = impl_->mf_pending.size() - impl_->mf_offset;
            if (avail_floats >= 2) {
                size_t avail_frames = avail_floats / 2;
                size_t take = std::min(avail_frames, max_frames - written);
                std::memcpy(out_stereo + written * 2,
                            impl_->mf_pending.data() + impl_->mf_offset,
                            take * 2 * sizeof(float));
                impl_->mf_offset += take * 2;
                written += take;
                if (impl_->mf_offset >= impl_->mf_pending.size()) {
                    impl_->mf_pending.clear();
                    impl_->mf_offset = 0;
                }
                continue;
            }
            if (impl_->mf_eof) break;

            DWORD flags = 0;
            IMFSample* sample = nullptr;
            HRESULT hr = impl_->mf_reader->ReadSample(
                static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM),
                0, nullptr, &flags, nullptr, &sample);
            if (FAILED(hr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) {
                if (sample) sample->Release();
                impl_->mf_eof = true;
                break;
            }
            if (!sample) continue;

            IMFMediaBuffer* buf = nullptr;
            if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buf)) && buf) {
                BYTE* ptr = nullptr;
                DWORD bytes = 0;
                if (SUCCEEDED(buf->Lock(&ptr, nullptr, &bytes)) && ptr && bytes >= 8) {
                    size_t floats = bytes / sizeof(float);
                    impl_->mf_pending.resize(floats);
                    std::memcpy(impl_->mf_pending.data(), ptr, floats * sizeof(float));
                    impl_->mf_offset = 0;
                    buf->Unlock();
                }
                buf->Release();
            }
            sample->Release();
        }
        return written;
    }
    return 0;
}

void SoftLimiter::process(float* interleaved_stereo, size_t frames, float pre_gain) {
    constexpr float kCeiling = 0.95f;
    static const float kRelease = 1.0f - std::exp(-1.0f / (0.25f * static_cast<float>(kSampleRate)));

    for (size_t i = 0; i < frames; ++i) {
        float l = interleaved_stereo[i * 2 + 0] * pre_gain;
        float r = interleaved_stereo[i * 2 + 1] * pre_gain;
        float peak = std::max(std::fabs(l), std::fabs(r));
        float want = (peak > kCeiling) ? (kCeiling / peak) : 1.0f;
        gain_ = (want < gain_) ? want : (gain_ + (want - gain_) * kRelease);
        interleaved_stereo[i * 2 + 0] = std::clamp(l * gain_, -1.0f, 1.0f);
        interleaved_stereo[i * 2 + 1] = std::clamp(r * gain_, -1.0f, 1.0f);
    }
}

void LoudnessCache::load(const std::filesystem::path& cache_file) {
    file_ = cache_file;
    lufs_by_key_.clear();
    std::ifstream f(file_);
    if (!f) return;
    std::string line;
    while (std::getline(f, line)) {
        size_t tab = line.rfind('\t');
        if (tab == std::string::npos) continue;
        std::string key = line.substr(0, tab);
        float val = std::strtof(line.substr(tab + 1).c_str(), nullptr);
        if (std::isfinite(val) && val > -60.0f && val < 0.0f) {
            lufs_by_key_[key] = val;
        }
    }
}

void LoudnessCache::save() {
    if (!dirty_ || file_.empty()) return;
    std::ofstream f(file_, std::ios::trunc);
    if (!f) return;
    for (const auto& kv : lufs_by_key_) {
        f << kv.first << '\t' << kv.second << '\n';
    }
    dirty_ = false;
}

float LoudnessCache::get_track_gain(const std::filesystem::path& path,
                                    bool has_replaygain,
                                    float replaygain_db,
                                    float target_lufs) {
    if (has_replaygain) {
        // ReplayGain reference is -18 LUFS
        float db = std::clamp(replaygain_db + (target_lufs + 18.0f), -12.0f, 12.0f);
        return std::pow(10.0f, db / 20.0f);
    }

    std::error_code ec;
    auto sz = std::filesystem::file_size(path, ec);
    auto mt = std::filesystem::last_write_time(path, ec).time_since_epoch().count();
    std::string key = wide_to_utf8(path.wstring()) + "|" + std::to_string(sz) + "|" + std::to_string(mt);

    auto it = lufs_by_key_.find(key);
    float measured_lufs = 0.0f;
    if (it != lufs_by_key_.end()) {
        measured_lufs = it->second;
    } else {
        // Fast 3-window loudness probe (~15s total decoded at 20%, 50%, 80% of track) -> takes ~5 ms!
        AudioDecoder dec;
        if (!dec.open(path)) return 1.0f;
        double dur = dec.duration_seconds();
        KWeightFilter kw;
        std::vector<float> tmp(4096 * 2);
        double total_energy = 0.0;
        size_t total_frames = 0;

        double starts[3] = { 0.0, 0.0, 0.0 };
        int windows = 1;
        if (dur >= 30.0) {
            starts[0] = dur * 0.20;
            starts[1] = dur * 0.50;
            starts[2] = dur * 0.78;
            windows = 3;
        }
        constexpr size_t kWindowFrames = kSampleRate * 4; // 4 sec per window

        for (int w = 0; w < windows; ++w) {
            if (windows > 1) dec.seek_seconds(starts[w]);
            size_t read_in_win = 0;
            while (read_in_win < kWindowFrames) {
                size_t got = dec.read_frames(tmp.data(), std::min<size_t>(4096, kWindowFrames - read_in_win));
                if (got == 0) break;
                total_energy += kw.process_energy(tmp.data(), got);
                total_frames += got;
                read_in_win += got;
            }
        }

        if (total_frames == 0 || total_energy <= 1e-12) return 1.0f;
        // Mean square over stereo sum (ITU-R BS.1770-4: -0.691 + 10*log10(mean_sum_sq))
        double mean_sq = total_energy / static_cast<double>(total_frames);
        measured_lufs = static_cast<float>(-0.691 + 10.0 * std::log10(mean_sq));
        if (!std::isfinite(measured_lufs) || measured_lufs < -50.0f || measured_lufs > 0.0f) return 1.0f;

        lufs_by_key_[key] = measured_lufs;
        dirty_ = true;
    }

    float delta_db = std::clamp(target_lufs - measured_lufs, -12.0f, 12.0f);
    return std::pow(10.0f, delta_db / 20.0f);
}

bool is_supported_audio_ext(const std::filesystem::path& path) {
    std::string ext = to_lower_ascii(wide_to_utf8(path.extension().wstring()));
    return ext == ".mp3" || ext == ".flac" || ext == ".wav" || ext == ".ogg" ||
           ext == ".oga" || ext == ".m4a"  || ext == ".aac" || ext == ".wma" || ext == ".opus";
}

} // namespace lr
