#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace lr {

// Single-producer, single-consumer lock-free stereo f32 ring buffer.
// Capacity must be a power of 2 frames. 32768 frames @ 48 kHz = ~682 ms (~256 KB).
template <size_t CapacityFrames = 32768>
class StereoRingBuffer {
    static_assert((CapacityFrames & (CapacityFrames - 1)) == 0, "CapacityFrames must be power of 2");
    static constexpr size_t kMask = CapacityFrames - 1;

public:
    StereoRingBuffer() = default;

    // Producer: push up to `frames` interleaved stereo f32 samples. Returns frames pushed.
    size_t push(const float* interleaved, size_t frames) noexcept {
        const uint32_t w = write_pos_.load(std::memory_order_relaxed);
        const uint32_t r = read_pos_.load(std::memory_order_acquire);
        const uint32_t used = w - r;
        const size_t free_frames = (used < CapacityFrames) ? (CapacityFrames - used) : 0;
        const size_t to_write = (frames < free_frames) ? frames : free_frames;
        if (to_write == 0) return 0;

        const size_t start = w & kMask;
        const size_t first = std::min(to_write, CapacityFrames - start);
        std::memcpy(&buf_[start * 2], interleaved, first * 2 * sizeof(float));
        const size_t second = to_write - first;
        if (second > 0) {
            std::memcpy(&buf_[0], interleaved + first * 2, second * 2 * sizeof(float));
        }

        write_pos_.store(w + static_cast<uint32_t>(to_write), std::memory_order_release);
        return to_write;
    }

    // Consumer (audio thread): pop `frames` into planar L, R, and mono buffers.
    // Returns false (and fills with silence) if fewer than `frames` are available.
    bool pop_planar(float* out_l, float* out_r, float* out_mono, size_t frames, float gain = 1.0f) noexcept {
        // Check if producer requested a flush (track skip / station switch)
        const uint32_t want_gen = flush_gen_.load(std::memory_order_acquire);
        if (want_gen != seen_gen_) {
            seen_gen_ = want_gen;
            read_pos_.store(write_pos_.load(std::memory_order_acquire), std::memory_order_release);
            primed_ = false;
        }

        const uint32_t w = write_pos_.load(std::memory_order_acquire);
        const uint32_t r = read_pos_.load(std::memory_order_relaxed);
        const uint32_t avail = w - r;

        // Preroll (~40 ms = 1920 frames) avoids stutter right after a skip/start
        constexpr uint32_t kPreroll = 1920;
        if (!primed_) {
            if (avail < kPreroll) {
                std::memset(out_l, 0, frames * sizeof(float));
                std::memset(out_r, 0, frames * sizeof(float));
                std::memset(out_mono, 0, frames * sizeof(float));
                return false;
            }
            primed_ = true;
        }

        if (avail < frames) {
            primed_ = false;
            std::memset(out_l, 0, frames * sizeof(float));
            std::memset(out_r, 0, frames * sizeof(float));
            std::memset(out_mono, 0, frames * sizeof(float));
            return false;
        }

        for (size_t i = 0; i < frames; ++i) {
            const size_t idx = ((r + i) & kMask) * 2;
            const float l = buf_[idx] * gain;
            const float rr = buf_[idx + 1] * gain;
            out_l[i] = l;
            out_r[i] = rr;
            out_mono[i] = (l + rr) * 0.5f;
        }

        read_pos_.store(r + static_cast<uint32_t>(frames), std::memory_order_release);
        return true;
    }

    // Producer: discard buffered audio (e.g., on track skip or station change).
    void request_flush() noexcept {
        flush_gen_.fetch_add(1, std::memory_order_release);
    }

    // Producer: how many frames are currently queued.
    uint32_t available() const noexcept {
        return write_pos_.load(std::memory_order_relaxed) - read_pos_.load(std::memory_order_acquire);
    }

    static constexpr size_t capacity() noexcept { return CapacityFrames; }

private:
    alignas(64) float buf_[CapacityFrames * 2]{};
    alignas(64) std::atomic<uint32_t> write_pos_{0};
    alignas(64) std::atomic<uint32_t> read_pos_{0};
    alignas(64) std::atomic<uint32_t> flush_gen_{0};
    uint32_t seen_gen_{0};
    bool primed_{false};
};

} // namespace lr
