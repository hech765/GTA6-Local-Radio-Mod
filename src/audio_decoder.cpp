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

// Ensure COM is initialized on every worker thread that invokes Windows Media Foundation.
struct ThreadComInit {
    bool should_uninit = false;
    ThreadComInit() {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        should_uninit = (hr == S_OK || hr == S_FALSE);
    }
    ~ThreadComInit() {
        if (should_uninit) CoUninitialize();
    }
};

void ensure_thread_com() {
    thread_local ThreadComInit init;
    (void)init;
}

// ---- Zero-dependency C++ DASH fMP4 (ftypdash / moof+mdat) -> standard seekable M4A remuxer ----
// YouTube direct HTTPS M4A streams (itag 140) are fragmented MP4s whose `moov/stbl` tables have
// 0 samples and whose AAC frames live in `moof`+`mdat` fragments. Windows Media Foundation opens
// them with S_OK and immediately returns MF_SOURCE_READERF_ENDOFSTREAM on ReadSample #1.
// Remuxing them losslessly into a standard non-fragmented `.m4a` takes ~10 ms and makes every
// track (including previously cached ones!) 100% playable and sample-accurately seekable.

inline uint32_t read_be32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}
inline uint64_t read_be64(const uint8_t* p) {
    return (uint64_t(read_be32(p)) << 32) | uint64_t(read_be32(p + 4));
}
inline void write_be32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>((v >> 24) & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 16) & 0xFF);
    p[2] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[3] = static_cast<uint8_t>(v & 0xFF);
}
inline void write_be64(uint8_t* p, uint64_t v) {
    write_be32(p, static_cast<uint32_t>(v >> 32));
    write_be32(p + 4, static_cast<uint32_t>(v & 0xFFFFFFFFu));
}
inline void append_be32(std::vector<uint8_t>& dst, uint32_t v) {
    uint8_t b[4]; write_be32(b, v); dst.insert(dst.end(), b, b + 4);
}
inline void append_fourcc(std::vector<uint8_t>& dst, const char cc[4]) {
    dst.insert(dst.end(), reinterpret_cast<const uint8_t*>(cc), reinterpret_cast<const uint8_t*>(cc) + 4);
}

struct Mp4Box {
    uint64_t offset = 0;
    uint64_t size = 0;
    uint64_t payload_off = 0;
    uint64_t payload_size = 0;
    char type[4]{};

    bool is(const char cc[4]) const { return std::memcmp(type, cc, 4) == 0; }
};

bool read_mp4_box(const uint8_t* buf, size_t limit, uint64_t pos, Mp4Box& out) {
    if (pos + 8 > limit) return false;
    uint32_t sz32 = read_be32(buf + pos);
    uint64_t hdr = 8;
    uint64_t sz = sz32;
    if (sz32 == 1) {
        if (pos + 16 > limit) return false;
        sz = read_be64(buf + pos + 8);
        hdr = 16;
    } else if (sz32 == 0) {
        sz = limit - pos;
    }
    if (sz < hdr || pos + sz > limit) return false;
    out.offset = pos;
    out.size = sz;
    out.payload_off = pos + hdr;
    out.payload_size = sz - hdr;
    std::memcpy(out.type, buf + pos + 4, 4);
    return true;
}

bool find_child_box(const uint8_t* buf, const Mp4Box& parent, const char cc[4], Mp4Box& out) {
    uint64_t pos = parent.payload_off;
    uint64_t end = parent.offset + parent.size;
    while (pos + 8 <= end) {
        Mp4Box b;
        if (!read_mp4_box(buf, static_cast<size_t>(end), pos, b)) break;
        if (b.is(cc)) { out = b; return true; }
        pos += b.size;
    }
    return false;
}

std::vector<uint8_t> wrap_mp4_box(const char cc[4], const std::vector<uint8_t>& payload) {
    std::vector<uint8_t> out;
    out.reserve(8 + payload.size());
    append_be32(out, static_cast<uint32_t>(8 + payload.size()));
    append_fourcc(out, cc);
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}

std::vector<uint8_t> copy_raw_box(const uint8_t* buf, const Mp4Box& b) {
    return std::vector<uint8_t>(buf + b.offset, buf + b.offset + b.size);
}

void patch_duration_if_zero(std::vector<uint8_t>& fullbox, uint64_t new_dur, uint32_t* out_timescale = nullptr) {
    // Handles mvhd and mdhd (both have identical version/timescale/duration layout)
    if (fullbox.size() < 28) return;
    uint8_t ver = fullbox[8];
    if (ver == 0 && fullbox.size() >= 28) {
        if (out_timescale) *out_timescale = read_be32(fullbox.data() + 20);
        if (read_be32(fullbox.data() + 24) == 0 && new_dur > 0) {
            write_be32(fullbox.data() + 24, static_cast<uint32_t>(std::min<uint64_t>(new_dur, 0xFFFFFFFFu)));
        }
    } else if (ver == 1 && fullbox.size() >= 40) {
        if (out_timescale) *out_timescale = read_be32(fullbox.data() + 28);
        if (read_be64(fullbox.data() + 32) == 0 && new_dur > 0) {
            write_be64(fullbox.data() + 32, new_dur);
        }
    }
}

void patch_tkhd_duration_if_zero(std::vector<uint8_t>& tkhd, uint64_t new_dur) {
    if (tkhd.size() < 32 || new_dur == 0) return;
    uint8_t ver = tkhd[8];
    if (ver == 0 && tkhd.size() >= 32) {
        if (read_be32(tkhd.data() + 28) == 0) {
            write_be32(tkhd.data() + 28, static_cast<uint32_t>(std::min<uint64_t>(new_dur, 0xFFFFFFFFu)));
        }
    } else if (ver == 1 && tkhd.size() >= 44) {
        if (read_be64(tkhd.data() + 36) == 0) {
            write_be64(tkhd.data() + 36, new_dur);
        }
    }
}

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
    // Converts the stream's own rate/channels to 48 kHz stereo. Wine/Proton's source reader accepts
    // a 48 kHz output type but does not resample or upmix, which plays 44.1 kHz files 9% fast.
    ma_data_converter mf_conv{};
    bool mf_conv_init = false;
    uint32_t mf_channels = 2;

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
        if (mf_conv_init) {
            ma_data_converter_uninit(&mf_conv, nullptr);
            mf_conv_init = false;
        }
        mf_channels = 2;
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
    ensure_thread_com();
    defragment_mp4_if_needed(path);

    auto& mf = MfApi::get();
    if (!mf.ready) return false;

    IMFSourceReader* reader = nullptr;
    if (FAILED(mf.create_reader(path.c_str(), nullptr, &reader)) || !reader) return false;

    UINT32 src_rate = 0, src_channels = 0;
    IMFMediaType* native_type = nullptr;
    if (SUCCEEDED(reader->GetNativeMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), 0, &native_type)) && native_type) {
        native_type->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &src_rate);
        native_type->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &src_channels);
        native_type->Release();
    }
    if (src_rate < 8000 || src_rate > 384000) src_rate = kSampleRate;
    if (src_channels < 1 || src_channels > 8) src_channels = 2;

    IMFMediaType* out_type = nullptr;
    if (FAILED(mf.create_media_type(&out_type)) || !out_type) {
        reader->Release();
        return false;
    }

    out_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    out_type->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_Float);
    out_type->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, src_channels);
    out_type->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, src_rate);
    out_type->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 32);
    out_type->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, src_channels * 4);
    out_type->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, src_rate * src_channels * 4);

    HRESULT hr = reader->SetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), nullptr, out_type);
    out_type->Release();
    if (FAILED(hr)) {
        reader->Release();
        return false;
    }

    if (src_rate != kSampleRate || src_channels != 2) {
        ma_data_converter_config cc = ma_data_converter_config_init(
            ma_format_f32, ma_format_f32, src_channels, 2, src_rate, kSampleRate);
        cc.resampling.linear.lpfOrder = MA_MAX_FILTER_ORDER;
        if (ma_data_converter_init(&cc, nullptr, &impl_->mf_conv) != MA_SUCCESS) {
            reader->Release();
            return false;
        }
        impl_->mf_conv_init = true;
    }
    impl_->mf_channels = src_channels;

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
        if (impl_->mf_conv_init) ma_data_converter_reset(&impl_->mf_conv);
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
                    if (impl_->mf_conv_init) {
                        ma_uint64 in_total = bytes / (sizeof(float) * impl_->mf_channels);
                        ma_uint64 cap = in_total * kSampleRate / impl_->mf_conv.sampleRateIn + 64;
                        impl_->mf_pending.resize(static_cast<size_t>(cap * 2));
                        ma_uint64 in_done = 0, out_done = 0;
                        while (in_done < in_total && out_done < cap) {
                            ma_uint64 in_n = in_total - in_done, out_n = cap - out_done;
                            if (ma_data_converter_process_pcm_frames(&impl_->mf_conv,
                                    reinterpret_cast<const float*>(ptr) + in_done * impl_->mf_channels, &in_n,
                                    impl_->mf_pending.data() + out_done * 2, &out_n) != MA_SUCCESS ||
                                (in_n == 0 && out_n == 0)) break;
                            in_done += in_n;
                            out_done += out_n;
                        }
                        impl_->mf_pending.resize(static_cast<size_t>(out_done * 2));
                    } else {
                        size_t floats = bytes / sizeof(float);
                        impl_->mf_pending.resize(floats);
                        std::memcpy(impl_->mf_pending.data(), ptr, floats * sizeof(float));
                    }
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
    std::lock_guard<std::mutex> lk(mu_);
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
    std::filesystem::path out_file;
    std::vector<std::pair<std::string, float>> snapshot;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!dirty_ || file_.empty()) return;
        out_file = file_;
        snapshot.reserve(lufs_by_key_.size());
        for (const auto& kv : lufs_by_key_) snapshot.push_back(kv);
        dirty_ = false;
    }
    std::ofstream f(out_file, std::ios::trunc);
    if (!f) return;
    for (const auto& kv : snapshot) {
        f << kv.first << '\t' << kv.second << '\n';
    }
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
    std::string key = wide_to_utf8(path.wstring()) + "|" + std::to_string(sz) + "|" + std::to_string(static_cast<long long>(mt));

    float measured_lufs = 0.0f;
    bool cache_hit = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = lufs_by_key_.find(key);
        if (it != lufs_by_key_.end()) {
            measured_lufs = it->second;
            cache_hit = true;
        }
    }

    if (!cache_hit) {
        // Fast 3-window loudness probe (~12s total decoded at 20%, 50%, 78% of track) without holding lock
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

        std::lock_guard<std::mutex> lk(mu_);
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

bool defragment_mp4_if_needed(const std::filesystem::path& path) {
    std::string ext = to_lower_ascii(wide_to_utf8(path.extension().wstring()));
    if (ext != ".m4a" && ext != ".mp4") return false;

    std::error_code ec;
    auto fsize = std::filesystem::file_size(path, ec);
    if (ec || fsize < 64 || fsize > 128ULL * 1024ULL * 1024ULL) return false;

    // Fast 24-byte header sniff so standard non-fragmented M4A files cost ~0 ms
    uint8_t hdr24[24]{};
    {
        std::ifstream f(path, std::ios::binary);
        if (!f.read(reinterpret_cast<char*>(hdr24), sizeof(hdr24))) return false;
    }
    if (std::memcmp(hdr24 + 4, "ftyp", 4) != 0) return false;
    const bool dash_brand = (std::memcmp(hdr24 + 8, "dash", 4) == 0 ||
                             std::memcmp(hdr24 + 8, "iso5", 4) == 0 ||
                             std::memcmp(hdr24 + 8, "iso6", 4) == 0);
    if (!dash_brand) return false;

    std::vector<uint8_t> in(static_cast<size_t>(fsize));
    {
        std::ifstream f(path, std::ios::binary);
        if (!f.read(reinterpret_cast<char*>(in.data()), static_cast<std::streamsize>(in.size()))) return false;
    }

    // Parse top-level boxes: locate moov and all (moof, following mdat) pairs
    Mp4Box moov{};
    bool has_moov = false;
    struct FragPair {
        Mp4Box moof;
        Mp4Box mdat;
        bool has_mdat = false;
    };
    std::vector<FragPair> frags;

    uint64_t pos = 0;
    while (pos + 8 <= in.size()) {
        Mp4Box b;
        if (!read_mp4_box(in.data(), in.size(), pos, b)) break;
        if (b.is("moov") && !has_moov) {
            moov = b;
            has_moov = true;
        } else if (b.is("moof")) {
            frags.push_back(FragPair{ b, {}, false });
        } else if (b.is("mdat") && !frags.empty() && !frags.back().has_mdat) {
            frags.back().mdat = b;
            frags.back().has_mdat = true;
        }
        pos += b.size;
    }
    if (!has_moov || frags.empty()) return false;

    Mp4Box mvhd_b{}, trak_b{}, tkhd_b{}, mdia_b{}, mdhd_b{}, hdlr_b{}, minf_b{}, smhd_b{}, dinf_b{}, stbl_b{}, stsd_b{};
    if (!find_child_box(in.data(), moov, "mvhd", mvhd_b) ||
        !find_child_box(in.data(), moov, "trak", trak_b) ||
        !find_child_box(in.data(), trak_b, "tkhd", tkhd_b) ||
        !find_child_box(in.data(), trak_b, "mdia", mdia_b) ||
        !find_child_box(in.data(), mdia_b, "mdhd", mdhd_b) ||
        !find_child_box(in.data(), mdia_b, "hdlr", hdlr_b) ||
        !find_child_box(in.data(), mdia_b, "minf", minf_b) ||
        !find_child_box(in.data(), minf_b, "smhd", smhd_b) ||
        !find_child_box(in.data(), minf_b, "dinf", dinf_b) ||
        !find_child_box(in.data(), minf_b, "stbl", stbl_b) ||
        !find_child_box(in.data(), stbl_b, "stsd", stsd_b)) {
        return false;
    }

    // Bail out if stsz already contains samples (already non-fragmented)
    Mp4Box stsz_orig{};
    if (find_child_box(in.data(), stbl_b, "stsz", stsz_orig) && stsz_orig.payload_size >= 12) {
        if (read_be32(in.data() + stsz_orig.payload_off + 8) > 0) return false;
    }

    uint32_t trex_def_dur = 0;
    uint32_t trex_def_size = 0;
    Mp4Box mvex_b{}, trex_b{};
    if (find_child_box(in.data(), moov, "mvex", mvex_b) &&
        find_child_box(in.data(), mvex_b, "trex", trex_b) &&
        trex_b.payload_size >= 20) {
        trex_def_dur  = read_be32(in.data() + trex_b.payload_off + 12);
        trex_def_size = read_be32(in.data() + trex_b.payload_off + 16);
    }

    std::vector<uint8_t> mdat_payload;
    mdat_payload.reserve(in.size());
    std::vector<uint32_t> sample_sizes;
    std::vector<std::pair<uint32_t, uint32_t>> stts_runs; // (count, delta)
    uint64_t total_sample_dur = 0;

    for (const auto& fp : frags) {
        uint64_t mpos = fp.moof.payload_off;
        uint64_t mend = fp.moof.offset + fp.moof.size;
        while (mpos + 8 <= mend) {
            Mp4Box traf;
            if (!read_mp4_box(in.data(), static_cast<size_t>(mend), mpos, traf)) break;
            mpos += traf.size;
            if (!traf.is("traf")) continue;

            uint32_t def_dur = trex_def_dur;
            uint32_t def_size = trex_def_size;
            bool has_base_data_off = false;
            uint64_t base_data_off = 0;

            Mp4Box tfhd{};
            if (find_child_box(in.data(), traf, "tfhd", tfhd) && tfhd.payload_size >= 8) {
                const uint8_t* p = in.data() + tfhd.payload_off;
                uint32_t flags = (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
                size_t cur = 8;
                if ((flags & 0x01u) && cur + 8 <= tfhd.payload_size) {
                    has_base_data_off = true;
                    base_data_off = read_be64(p + cur);
                    cur += 8;
                }
                if ((flags & 0x02u) && cur + 4 <= tfhd.payload_size) cur += 4;
                if ((flags & 0x08u) && cur + 4 <= tfhd.payload_size) { def_dur = read_be32(p + cur); cur += 4; }
                if ((flags & 0x10u) && cur + 4 <= tfhd.payload_size) { def_size = read_be32(p + cur); cur += 4; }
            }

            uint64_t tpos = traf.payload_off;
            uint64_t tend = traf.offset + traf.size;
            uint64_t fallback_cursor = fp.has_mdat ? fp.mdat.payload_off : 0;

            while (tpos + 8 <= tend) {
                Mp4Box trun;
                if (!read_mp4_box(in.data(), static_cast<size_t>(tend), tpos, trun)) break;
                tpos += trun.size;
                if (!trun.is("trun") || trun.payload_size < 8) continue;

                const uint8_t* p = in.data() + trun.payload_off;
                uint32_t flags = (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
                uint32_t scount = read_be32(p + 4);
                size_t cur = 8;

                uint64_t sample_pos = fallback_cursor;
                if (flags & 0x01u) {
                    if (cur + 4 > trun.payload_size) continue;
                    int32_t data_off = static_cast<int32_t>(read_be32(p + cur));
                    cur += 4;
                    int64_t base = static_cast<int64_t>(has_base_data_off ? base_data_off : fp.moof.offset);
                    if (base + data_off < 0) continue;
                    sample_pos = static_cast<uint64_t>(base + data_off);
                }
                if (flags & 0x04u) {
                    if (cur + 4 > trun.payload_size) continue;
                    cur += 4;
                }

                for (uint32_t k = 0; k < scount; ++k) {
                    uint32_t sdur = def_dur ? def_dur : 1024u;
                    uint32_t ssz = def_size;
                    if (flags & 0x100u) {
                        if (cur + 4 > trun.payload_size) break;
                        sdur = read_be32(p + cur);
                        cur += 4;
                    }
                    if (flags & 0x200u) {
                        if (cur + 4 > trun.payload_size) break;
                        ssz = read_be32(p + cur);
                        cur += 4;
                    }
                    if (flags & 0x400u) {
                        if (cur + 4 > trun.payload_size) break;
                        cur += 4;
                    }
                    if (flags & 0x800u) {
                        if (cur + 4 > trun.payload_size) break;
                        cur += 4;
                    }
                    if (ssz == 0 || sample_pos + ssz > in.size()) break;

                    mdat_payload.insert(mdat_payload.end(), in.data() + sample_pos, in.data() + sample_pos + ssz);
                    sample_sizes.push_back(ssz);
                    if (!stts_runs.empty() && stts_runs.back().second == sdur) {
                        stts_runs.back().first += 1;
                    } else {
                        stts_runs.emplace_back(1u, sdur);
                    }
                    total_sample_dur += sdur;
                    sample_pos += ssz;
                }
                fallback_cursor = sample_pos;
            }
        }
    }

    if (sample_sizes.empty() || mdat_payload.empty()) return false;

    // Build standard non-fragmented M4A: ftyp + moov (with populated stts/stsc/stsz/stco) + mdat
    std::vector<uint8_t> ftyp_payload;
    append_fourcc(ftyp_payload, "M4A ");
    append_be32(ftyp_payload, 0);
    append_fourcc(ftyp_payload, "isom");
    append_fourcc(ftyp_payload, "iso2");
    append_fourcc(ftyp_payload, "mp41");
    auto ftyp_box = wrap_mp4_box("ftyp", ftyp_payload);

    auto mvhd_raw = copy_raw_box(in.data(), mvhd_b);
    auto tkhd_raw = copy_raw_box(in.data(), tkhd_b);
    auto mdhd_raw = copy_raw_box(in.data(), mdhd_b);
    auto hdlr_raw = copy_raw_box(in.data(), hdlr_b);
    auto smhd_raw = copy_raw_box(in.data(), smhd_b);
    auto dinf_raw = copy_raw_box(in.data(), dinf_b);
    auto stsd_raw = copy_raw_box(in.data(), stsd_b);

    uint32_t mdhd_ts = 44100;
    uint32_t mvhd_ts = 1000;
    patch_duration_if_zero(mdhd_raw, total_sample_dur, &mdhd_ts);
    patch_duration_if_zero(mvhd_raw, 0, &mvhd_ts);
    uint64_t movie_dur = (mdhd_ts > 0 && mvhd_ts > 0)
        ? ((total_sample_dur * mvhd_ts) / mdhd_ts)
        : total_sample_dur;
    patch_duration_if_zero(mvhd_raw, movie_dur);
    patch_tkhd_duration_if_zero(tkhd_raw, movie_dur);

    // stts
    std::vector<uint8_t> stts_p;
    append_be32(stts_p, 0); // version+flags
    append_be32(stts_p, static_cast<uint32_t>(stts_runs.size()));
    for (const auto& [cnt, delta] : stts_runs) {
        append_be32(stts_p, cnt);
        append_be32(stts_p, delta);
    }
    auto stts_box = wrap_mp4_box("stts", stts_p);

    // stsc: 1 single chunk containing all samples
    std::vector<uint8_t> stsc_p;
    append_be32(stsc_p, 0);
    append_be32(stsc_p, 1);
    append_be32(stsc_p, 1);
    append_be32(stsc_p, static_cast<uint32_t>(sample_sizes.size()));
    append_be32(stsc_p, 1);
    auto stsc_box = wrap_mp4_box("stsc", stsc_p);

    // stsz
    std::vector<uint8_t> stsz_p;
    stsz_p.reserve(12 + sample_sizes.size() * 4);
    append_be32(stsz_p, 0);
    append_be32(stsz_p, 0);
    append_be32(stsz_p, static_cast<uint32_t>(sample_sizes.size()));
    for (uint32_t s : sample_sizes) append_be32(stsz_p, s);
    auto stsz_box = wrap_mp4_box("stsz", stsz_p);

    // Build stco with placeholder offset (patched once final moov size is known)
    auto build_moov = [&](uint32_t mdat_data_off) -> std::vector<uint8_t> {
        std::vector<uint8_t> stco_p;
        append_be32(stco_p, 0);
        append_be32(stco_p, 1);
        append_be32(stco_p, mdat_data_off);
        auto stco_box = wrap_mp4_box("stco", stco_p);

        std::vector<uint8_t> stbl_p;
        stbl_p.reserve(stsd_raw.size() + stts_box.size() + stsc_box.size() + stsz_box.size() + stco_box.size());
        stbl_p.insert(stbl_p.end(), stsd_raw.begin(), stsd_raw.end());
        stbl_p.insert(stbl_p.end(), stts_box.begin(), stts_box.end());
        stbl_p.insert(stbl_p.end(), stsc_box.begin(), stsc_box.end());
        stbl_p.insert(stbl_p.end(), stsz_box.begin(), stsz_box.end());
        stbl_p.insert(stbl_p.end(), stco_box.begin(), stco_box.end());
        auto stbl_box = wrap_mp4_box("stbl", stbl_p);

        std::vector<uint8_t> minf_p;
        minf_p.insert(minf_p.end(), smhd_raw.begin(), smhd_raw.end());
        minf_p.insert(minf_p.end(), dinf_raw.begin(), dinf_raw.end());
        minf_p.insert(minf_p.end(), stbl_box.begin(), stbl_box.end());
        auto minf_box = wrap_mp4_box("minf", minf_p);

        std::vector<uint8_t> mdia_p;
        mdia_p.insert(mdia_p.end(), mdhd_raw.begin(), mdhd_raw.end());
        mdia_p.insert(mdia_p.end(), hdlr_raw.begin(), hdlr_raw.end());
        mdia_p.insert(mdia_p.end(), minf_box.begin(), minf_box.end());
        auto mdia_box = wrap_mp4_box("mdia", mdia_p);

        std::vector<uint8_t> trak_p;
        trak_p.insert(trak_p.end(), tkhd_raw.begin(), tkhd_raw.end());
        Mp4Box edts_b{};
        if (find_child_box(in.data(), trak_b, "edts", edts_b)) {
            auto edts_raw = copy_raw_box(in.data(), edts_b);
            trak_p.insert(trak_p.end(), edts_raw.begin(), edts_raw.end());
        }
        trak_p.insert(trak_p.end(), mdia_box.begin(), mdia_box.end());
        auto trak_box = wrap_mp4_box("trak", trak_p);

        std::vector<uint8_t> moov_p;
        moov_p.insert(moov_p.end(), mvhd_raw.begin(), mvhd_raw.end());
        moov_p.insert(moov_p.end(), trak_box.begin(), trak_box.end());
        Mp4Box udta_b{};
        if (find_child_box(in.data(), moov, "udta", udta_b)) {
            auto udta_raw = copy_raw_box(in.data(), udta_b);
            moov_p.insert(moov_p.end(), udta_raw.begin(), udta_raw.end());
        }
        return wrap_mp4_box("moov", moov_p);
    };

    auto moov_measure = build_moov(0);
    uint64_t mdat_data_off = ftyp_box.size() + moov_measure.size() + 8;
    if (mdat_data_off > 0xFFFFFFFFULL || mdat_payload.size() + 8 > 0xFFFFFFFFULL) return false;
    auto moov_box = build_moov(static_cast<uint32_t>(mdat_data_off));

    uint8_t mdat_hdr[8];
    write_be32(mdat_hdr, static_cast<uint32_t>(8 + mdat_payload.size()));
    std::memcpy(mdat_hdr + 4, "mdat", 4);

    auto tmp_path = path;
    tmp_path += L".defrag.tmp";
    {
        std::ofstream out(tmp_path, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        out.write(reinterpret_cast<const char*>(ftyp_box.data()), static_cast<std::streamsize>(ftyp_box.size()));
        out.write(reinterpret_cast<const char*>(moov_box.data()), static_cast<std::streamsize>(moov_box.size()));
        out.write(reinterpret_cast<const char*>(mdat_hdr), 8);
        out.write(reinterpret_cast<const char*>(mdat_payload.data()), static_cast<std::streamsize>(mdat_payload.size()));
        if (!out.good()) {
            out.close();
            std::filesystem::remove(tmp_path, ec);
            return false;
        }
    }

    if (!MoveFileExW(tmp_path.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        std::filesystem::remove(tmp_path, ec);
        return false;
    }

    Logger::write("decoder: defragmented DASH M4A '%s' (%zu samples, %.1fs)",
                  wide_to_utf8(path.filename().wstring()).c_str(),
                  sample_sizes.size(),
                  mdhd_ts > 0 ? (static_cast<double>(total_sample_dur) / mdhd_ts) : 0.0);
    return true;
}

} // namespace lr
