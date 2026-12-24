#include "engine_hooks.hpp"
#include "game.hpp"
#include "hook.hpp"

#include <cmath>
#include <mutex>

namespace lr::engine {
namespace {

using namespace lr::game;

// Non-colliding key ranges (fast O(1) unsigned range checks in hot hooks)
constexpr uint32_t kNameKeyBase   = 0x7A100000u; // + i (0..31)
constexpr uint32_t kTitleKeyBase  = 0x7A200000u; // + i * 64 + (gen % 64)
constexpr uint32_t kArtistKeyBase = 0x7A300000u; // + i * 64 + (gen % 64)
constexpr uint32_t kKeysPerStation = 64;
constexpr uint64_t kIconKeyBase   = 0xF878D05E3192CA00ULL; // + i (0..31)
constexpr uint64_t kCoverKeyBase  = 0xF878D05E3192CB00ULL; // unique owner key per cover texture

constexpr float kHeadroomMaxDb    = 24.0f;
constexpr uint32_t kSlotMargin    = 256;
constexpr size_t kSpareBuf        = 256;

// Linear 256x256 R8G8B8A8_UNORM rage_tex_desc (swizzle=0)
constexpr uint8_t kTexDesc[16] = {
    0x00, 0x01, 0x00, 0x01, 0x01, 0x00, 0x01, 0x1C,
    0x00, 0x00, 0x01, 0x00, 0x40, 0x00, 0x00, 0x00
};
constexpr uint64_t kTexBind = 8;

struct alignas(8) WheelRow {
    uint32_t hash;
    uint32_t name_key;
    uint64_t icon_key;
    uint32_t f10;
    uint32_t f14;
};
static_assert(sizeof(WheelRow) == ROW_SIZE, "WheelRow must be 0x18 bytes");

struct TextObj {
    uintptr_t vtable;
    uintptr_t str_ptr;
};

struct StationRuntime {
    uint32_t hash = 0;
    uintptr_t clone = 0;           // VirtualAlloc'd 4KB station page
    uint32_t name_key = 0;
    uint32_t title_key_base = 0;
    uint32_t artist_key_base = 0;
    uint64_t icon_key = 0;

    // Text objects & UTF-8 string buffers (live on a dedicated RW page so pointers stay valid)
    TextObj name_obj{};
    TextObj title_obj{};
    TextObj artist_obj{};
    char name_buf[128]{};
    char title_buf[256]{};
    char artist_buf[256]{};
    std::atomic<uint32_t> song_gen{0};

    // Icon texture state
    uintptr_t icon_pixels = 0;     // VirtualAlloc'd 256 KB linear RGBA8 buffer
    uintptr_t icon_tex = 0;        // stable base texture held in icon_slot
    uintptr_t icon_slot = 0;       // 16-byte mip slot address
    uintptr_t icon_record = 0;     // original descriptor record of icon_tex's view
    uintptr_t view_record = 0;     // descriptor record we last left in icon_tex's view (0 = stopped)
    uintptr_t shown_tex = 0;       // currently displayed texture (base or cached cover)
    std::atomic<uintptr_t> icon_entry{0};

    // Pending album cover update (guarded by g_art_mu)
    bool art_dirty = false;
    bool want_has_art = false;
    uint64_t want_art_hash = 0;
    std::vector<uint8_t> want_art_pixels;
    bool shown_has_art = false;
    uint64_t shown_art_hash = 0;

    // Audio activity tracking (written from mixer thread with zero syscalls)
    std::atomic<uint32_t> last_audio_tick{0};
};

// Global runtime state
std::atomic<uintptr_t> g_image{0};
std::atomic<int> g_station_count{0};
StationRuntime g_st[kMaxStations];
WheelRow g_rows[kMaxStations];

std::atomic<uint32_t> g_model_name_key{0};
std::atomic<uintptr_t> g_orig_resolve{0};
std::atomic<uintptr_t> g_orig_title_key{0};
std::atomic<uintptr_t> g_orig_artist_key{0};
std::atomic<uintptr_t> g_orig_title_stream{0};
std::atomic<uintptr_t> g_orig_artist_stream{0};
std::atomic<uintptr_t> g_orig_icon_lookup{0};
std::atomic<uintptr_t> g_orig_icon_loaded{0};

std::mutex g_patch_mu;
std::vector<hook::PatchRecord> g_patches;
std::atomic<bool> g_installed{false};
std::atomic<bool> g_vtable_hooked{false};
std::atomic<uint32_t> g_audio_inflight{0};

// Audio injection state (lock-free on real-time mixer thread)
StereoRingBuffer<>* g_ring = nullptr;
std::atomic<int> g_active_station{-1};
std::atomic<uint32_t> g_output_gain_bits{0x3F800000u}; // 1.0f

// Per-tick double-buffered decoded block (L, R, Mono) + carrier song-change overlap suppression
float g_tick_blk[2][kBlockFrames * 3]{};
const float g_silent_blk[kBlockFrames * 3]{};
std::atomic<uint32_t> g_tick_clock{0xFFFFFFFFu};
std::atomic<uint32_t> g_tick_ready{0xFFFFFFFFu};

// Overlap detector for carrier transitions (silences the outgoing carrier wave player so volume doesn't double)
std::atomic<bool> g_ep_lock{false};
std::atomic<uint32_t> g_tick_at{0};
std::atomic<uint32_t> g_tick_n{0};
std::atomic<uintptr_t> g_tick_wp[2]{};
std::atomic<uint32_t> g_tick_h[2]{};
std::atomic<uintptr_t> g_solo_wp{0};
std::atomic<uintptr_t> g_mute_wp{0};

std::mutex g_icon_mu;
std::mutex g_art_mu;
bool g_icons_all_published = false;
bool g_icon_hooks_in = false;

// Shared LRU pool of cover-art textures (32 * 256 KB = 8 MB max, allocated lazily).
// A cover buffer currently displayed on any station's wheel slot is never overwritten.
constexpr size_t kMaxCoverTextures = 32;
struct CoverTex {
    uint64_t hash = 0;
    uintptr_t buf = 0;
    uintptr_t tex = 0;
    uint64_t last_used = 0;
};
std::vector<CoverTex> g_covers;
uint64_t g_cover_clock = 0;
uint64_t g_cover_key_seq = 0;
ULONGLONG g_last_art_create_ms = 0;

// ---- Helpers ----
void copy_utf8_trunc(char* dst, size_t dst_cap, const std::string& src) {
    if (dst_cap == 0) return;
    size_t n = std::min(src.size(), dst_cap - 1);
    // Avoid slicing in the middle of a multi-byte UTF-8 sequence
    while (n > 0 && (static_cast<unsigned char>(src[n]) & 0xC0) == 0x80) --n;
    if (n > 0) std::memcpy(dst, src.data(), n);
    dst[n] = '\0';
}

bool find_station_in_game(uintptr_t r, uint32_t hash, size_t* out_idx, uintptr_t* out_ptr) {
    uint32_t n = station_count(r);
    for (uint32_t i = 0; i < n; ++i) {
        uintptr_t s = station_at(r, i);
        if (s && station_hash(s) == hash) {
            if (out_idx) *out_idx = i;
            if (out_ptr) *out_ptr = s;
            return true;
        }
    }
    return false;
}

int station_index_by_ptr(uintptr_t st_ptr) {
    if (!st_ptr) return -1;
    int n = g_station_count.load(std::memory_order_acquire);
    for (int i = 0; i < n; ++i) {
        if (g_st[i].clone == st_ptr) return i;
    }
    return -1;
}

int station_index_by_stream(uintptr_t stream) {
    if (!stream) return -1;
    int n = g_station_count.load(std::memory_order_acquire);
    for (int i = 0; i < n; ++i) {
        uintptr_t st = g_st[i].clone;
        if (!st) continue;
        uint32_t cnt = rd(st + ST_STREAM_COUNT);
        if (cnt == 0 || cnt > 32) continue;
        if (rq(st + ST_STREAM_PTR) != st + ST_STREAM_INLINE) continue;
        for (uint32_t j = 0; j < cnt; ++j) {
            if (rq(st + ST_STREAM_INLINE + j * 8) == stream) return i;
        }
    }
    return -1;
}

int station_index_by_sound_id(uint16_t sid) {
    if (sid == 0xFFFF) return -1;
    int n = g_station_count.load(std::memory_order_acquire);
    for (int i = 0; i < n; ++i) {
        uintptr_t st = g_st[i].clone;
        if (st && rw(st + ST_SOUND_ID) == sid) return i;
    }
    return -1;
}

// ---- 1. Wheel Row Scan Replacement ----
inline void copy_row_fields(uintptr_t src, uintptr_t dst) {
    wd(dst + 0x00, rd(src + 0x00));
    wd(dst + 0x04, rd(src + 0x04));
    w64(dst + 0x08, r64(src + 0x08));
    wd(dst + 0x10, rd(src + 0x10));
}

void __stdcall row_scan_hook(uintptr_t rows, uint16_t count, uint32_t hash, uintptr_t out) {
    uintptr_t e = rows;
    for (uint16_t i = 0; i < count; ++i) {
        if (rd(e) == hash) {
            copy_row_fields(e, out);
            return;
        }
        e += ROW_SIZE;
    }
    int n = g_station_count.load(std::memory_order_acquire);
    for (int i = 0; i < n; ++i) {
        if (g_rows[i].hash == hash) {
            copy_row_fields(reinterpret_cast<uintptr_t>(&g_rows[i]), out);
            return;
        }
    }
    wd(out + 4, NO_TEXT_KEY);
}

// ---- 2. Text / Song Label Hooks ----
int tuned_custom_station_idx() {
    uintptr_t img = g_image.load(std::memory_order_relaxed);
    if (!img) return -1;
    uintptr_t r = radio_object(img);
    if (!r) return -1;
    return station_index_by_ptr(player_station_tuned(img, r));
}

uint32_t __stdcall title_key_hook(uintptr_t handle) {
    using Fn = uint32_t(__stdcall*)(uintptr_t);
    uint32_t orig = reinterpret_cast<Fn>(g_orig_title_key.load(std::memory_order_relaxed))(handle);
    int idx = tuned_custom_station_idx();
    if (idx >= 0) {
        uint32_t g = g_st[idx].song_gen.load(std::memory_order_relaxed) % kKeysPerStation;
        return g_st[idx].title_key_base + g;
    }
    return orig;
}

uint32_t __stdcall artist_key_hook(uintptr_t handle) {
    using Fn = uint32_t(__stdcall*)(uintptr_t);
    uint32_t orig = reinterpret_cast<Fn>(g_orig_artist_key.load(std::memory_order_relaxed))(handle);
    int idx = tuned_custom_station_idx();
    if (idx >= 0) {
        uint32_t g = g_st[idx].song_gen.load(std::memory_order_relaxed) % kKeysPerStation;
        return g_st[idx].artist_key_base + g;
    }
    return orig;
}

void __stdcall title_stream_key_hook(uint32_t* out, uintptr_t stream) {
    using Fn = void(__stdcall*)(uint32_t*, uintptr_t);
    reinterpret_cast<Fn>(g_orig_title_stream.load(std::memory_order_relaxed))(out, stream);
    int idx = station_index_by_stream(stream);
    if (idx >= 0 && out) {
        uint32_t g = g_st[idx].song_gen.load(std::memory_order_relaxed) % kKeysPerStation;
        *out = g_st[idx].title_key_base + g;
    }
}

void __stdcall artist_stream_key_hook(uint32_t* out, uintptr_t stream) {
    using Fn = void(__stdcall*)(uint32_t*, uintptr_t);
    reinterpret_cast<Fn>(g_orig_artist_stream.load(std::memory_order_relaxed))(out, stream);
    int idx = station_index_by_stream(stream);
    if (idx >= 0 && out) {
        uint32_t g = g_st[idx].song_gen.load(std::memory_order_relaxed) % kKeysPerStation;
        *out = g_st[idx].artist_key_base + g;
    }
}

uintptr_t __stdcall text_resolve_hook(uintptr_t ctx, uint32_t key, uintptr_t flag, uintptr_t out) {
    using Fn = uintptr_t(__stdcall*)(uintptr_t, uint32_t, uintptr_t, uintptr_t);
    auto orig = reinterpret_cast<Fn>(g_orig_resolve.load(std::memory_order_relaxed));
    int n = g_station_count.load(std::memory_order_acquire);

    uint32_t ni = key - kNameKeyBase;
    if (ni < static_cast<uint32_t>(n)) {
        uint32_t model = g_model_name_key.load(std::memory_order_relaxed);
        if (out && model) {
            if (!orig(ctx, model, flag, out)) {
                uint64_t any = 0;
                orig(reinterpret_cast<uintptr_t>(&any), model, flag, out);
            }
        }
        return reinterpret_cast<uintptr_t>(&g_st[ni].name_obj);
    }

    uint32_t ti = key - kTitleKeyBase;
    if (ti < static_cast<uint32_t>(n) * kKeysPerStation) {
        return reinterpret_cast<uintptr_t>(&g_st[ti / kKeysPerStation].title_obj);
    }

    uint32_t ai = key - kArtistKeyBase;
    if (ai < static_cast<uint32_t>(n) * kKeysPerStation) {
        return reinterpret_cast<uintptr_t>(&g_st[ai / kKeysPerStation].artist_obj);
    }

    return orig(ctx, key, flag, out);
}

// ---- 3. Multi-Station Wheel Icon Hooks ----
inline bool called_from_lookup(uintptr_t ret) {
    uintptr_t off = ret - g_image.load(std::memory_order_relaxed);
    return off == ICON_LOOKUP_SITES[0] || off == ICON_LOOKUP_SITES[1];
}

inline bool called_from_loaded(uintptr_t ret) {
    uintptr_t off = ret - g_image.load(std::memory_order_relaxed);
    return off == ICON_LOADED_SITES[0] || off == ICON_LOADED_SITES[1] || off == ICON_LOADED_SITES[2];
}

uint64_t __stdcall icon_lookup_hook(uint64_t key, uint64_t a2, uintptr_t ret) {
    uint64_t idx = key - kIconKeyBase;
    int n = g_station_count.load(std::memory_order_acquire);
    if (idx < static_cast<uint64_t>(n)) {
        uintptr_t entry = g_st[idx].icon_entry.load(std::memory_order_acquire);
        if (entry && called_from_lookup(ret)) return static_cast<uint64_t>(entry);
    }
    using Fn = uint64_t(__stdcall*)(uint64_t, uint64_t);
    return reinterpret_cast<Fn>(g_orig_icon_lookup.load(std::memory_order_relaxed))(key, a2);
}

uint64_t __stdcall icon_loaded_hook(uint64_t obj, uint64_t a2, uintptr_t ret) {
    if (obj && called_from_loaded(ret)) {
        uint64_t key = r64(static_cast<uintptr_t>(obj) + 8);
        uint64_t idx = key - kIconKeyBase;
        int n = g_station_count.load(std::memory_order_acquire);
        if (idx < static_cast<uint64_t>(n) && g_st[idx].icon_entry.load(std::memory_order_acquire) != 0) {
            return 1;
        }
    }
    using Fn = uint64_t(__stdcall*)(uint64_t, uint64_t);
    return reinterpret_cast<Fn>(g_orig_icon_loaded.load(std::memory_order_relaxed))(obj, a2);
}

void ensure_title_tls(uintptr_t image) {
    thread_local bool done = false;
    if (done) return;
    done = true;

    uintptr_t tls_array = 0;
    asm volatile("movq %%gs:0x58, %0" : "=r"(tls_array));
    uint32_t idx = rd(image + G_TLS_INDEX);
    uintptr_t block = rq(tls_array + 8ULL * idx);
    if (!block || rb(block + 8) == 0) {
        using InitFn = uintptr_t(__stdcall*)();
        reinterpret_cast<InitFn>(image + FN_TLS_INIT)();
    }
}

uintptr_t game_asset_lookup(uintptr_t image, uint64_t key) {
    uintptr_t fn_addr = g_orig_icon_lookup.load(std::memory_order_acquire);
    if (!fn_addr) fn_addr = image + FN_ASSET_LOOKUP;
    using Fn = uint64_t(__stdcall*)(uint64_t, uint64_t);
    return static_cast<uintptr_t>(reinterpret_cast<Fn>(fn_addr)(key, 0));
}

bool game_icons_are_loaded(uintptr_t image) {
    uintptr_t r = radio_object(image);
    if (!r) return false;
    uintptr_t slots = rq(image + G_TEX_SLOTS);
    if (!slots) return false;
    uintptr_t tab = rq(r + O_UI_TABLE);
    uint16_t n = static_cast<uint16_t>(rd(r + O_UI_TABLE_CNT) & 0xFFFF);
    if (!tab) return false;
    for (uint16_t i = 0; i < n && i < 64; ++i) {
        uintptr_t row = tab + i * ROW_SIZE;
        uint64_t key = r64(row + 8);
        if (!key) continue;
        uintptr_t e = game_asset_lookup(image, key);
        if (!e) continue;
        uint16_t sidx = rw(e + 6);
        if (sidx == 0) continue;
        uintptr_t s = slots + 16ULL * sidx;
        if (rq(s) != 0 && std::min(rb(s + 0xC), rb(s + 0xE)) != 0) return true;
    }
    return false;
}

uintptr_t create_icon_texture(uintptr_t image, uintptr_t pixel_buf, uint64_t owner_key) {
    uint8_t desc[kSpareBuf]{};
    std::memcpy(desc, kTexDesc, sizeof(kTexDesc));

    uint8_t placement[kSpareBuf]{};
    uint64_t p_addr = static_cast<uint64_t>(pixel_buf);
    uint64_t p_size = static_cast<uint64_t>(kIconBytes);
    std::memcpy(placement + 0x10, &p_addr, 8);
    std::memcpy(placement + 0x18, &p_size, 8);

    uint8_t clear[kSpareBuf]{};
    using CreateFn = uint64_t(__stdcall*)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                                          uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
    auto fn = reinterpret_cast<CreateFn>(image + FN_TEX_CREATE);
    return static_cast<uintptr_t>(fn(owner_key,
                                     reinterpret_cast<uint64_t>(desc),
                                     1, 2,
                                     reinterpret_cast<uint64_t>(placement),
                                     kTexBind, 0,
                                     reinterpret_cast<uint64_t>(clear),
                                     0, 0));
}

bool publish_station_icon(uintptr_t image, int idx) {
    auto& st = g_st[idx];
    if (!st.icon_pixels || st.icon_entry.load(std::memory_order_relaxed) != 0) return true;

    uintptr_t d = image + G_TEX_DESCS + static_cast<size_t>(TEX_DESC_CLASS) * 0x38;
    if (rw(d + 8) != kIconDim || rw(d + 10) != kIconDim) {
        Logger::write("icon: unexpected texture desc class dimensions (%ux%u)", rw(d + 8), rw(d + 10));
        return false;
    }

    uintptr_t slots = rq(image + G_TEX_SLOTS);
    if (!slots) return false;
    uint32_t total_slots = rd(image + G_TEX_SLOT_N);
    uint32_t used_slots = rd(image + G_TEX_SLOT_USED);
    if (total_slots <= used_slots || (total_slots - used_slots) < kSlotMargin) {
        Logger::write("icon: low mip slots (%u/%u), skipping icon %d", used_slots, total_slots, idx);
        return false;
    }

    uintptr_t tex = create_icon_texture(image, st.icon_pixels, st.icon_key);
    if (!tex) {
        Logger::write("icon: tex_create failed for station %d", idx);
        return false;
    }
    uintptr_t view = rq(tex + 0x28);
    uintptr_t record = view ? rq(view + 0x18) : 0;
    if (!view || !record) {
        Logger::write("icon: tex view not ready for station %d", idx);
        return false;
    }

    uintptr_t entry_page = reinterpret_cast<uintptr_t>(
        VirtualAlloc(nullptr, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!entry_page) return false;
    w64(entry_page, TEX_DESC_CLASS);

    using AllocFn = void(__stdcall*)(uintptr_t);
    reinterpret_cast<AllocFn>(image + FN_SLOT_ALLOC)(entry_page);
    uint16_t slot_idx = rw(entry_page + 6);
    if (slot_idx == 0) return false;

    uintptr_t s = slots + 16ULL * slot_idx;
    wq(s, tex);
    wd(s + 8, 1); // standing ref=1, next_free=0
    wb(s + 0xC, 1);
    wb(s + 0xD, 1);
    wb(s + 0xE, 1);
    wb(s + 0xF, 0);

    st.icon_tex = tex;
    st.icon_slot = s;
    st.icon_record = record;
    st.view_record = record;
    st.shown_tex = tex;
    st.icon_entry.store(entry_page, std::memory_order_release);
    Logger::write("icon: station[%d] '%s' published (slot 0x%x, tex 0x%llX, view 0x%llX, rec 0x%llX)",
                  idx, st.name_buf, slot_idx,
                  static_cast<unsigned long long>(tex),
                  static_cast<unsigned long long>(view),
                  static_cast<unsigned long long>(record));
    return true;
}

uintptr_t tex_view_record(uintptr_t tex) {
    if (!tex) return 0;
    uintptr_t view = rq(tex + 0x28);
    return view ? rq(view + 0x18) : 0;
}

// Single aligned pointer swap on the stable view's descriptor record (+0x18).
// Stops writing permanently (returns 0) if anything outside our mod changed the view pointer.
uintptr_t steer_view_record(uintptr_t view, uintptr_t expected_left, uintptr_t new_record) {
    if (!expected_left || !view || rq(view + 0x18) != expected_left) return 0;
    if (!new_record || new_record == expected_left) return expected_left;
    wq(view + 0x18, new_record);
    return new_record;
}

bool slot_is_intact(uintptr_t s, uintptr_t tex) {
    return s != 0 && tex != 0 && rq(s) == tex && rd(s + 8) == 1;
}

bool cover_tex_in_use(uintptr_t tex, int station_count) {
    for (int i = 0; i < station_count; ++i) {
        if (g_st[i].shown_tex == tex) return true;
    }
    return false;
}

uintptr_t find_cached_cover_texture(uint64_t hash) {
    for (auto& c : g_covers) {
        if (c.tex && c.hash == hash) {
            c.last_used = ++g_cover_clock;
            return c.tex;
        }
    }
    return 0;
}

uintptr_t acquire_cover_texture(uintptr_t image, uint64_t hash, const std::vector<uint8_t>& px,
                                int station_count, bool& out_created_new) {
    out_created_new = false;
    if (uintptr_t cached = find_cached_cover_texture(hash)) {
        return cached;
    }

    ++g_cover_clock;
    // Pick an empty slot, grow up to kMaxCoverTextures, or evict LRU not currently displayed
    size_t slot = SIZE_MAX;
    for (size_t i = 0; i < g_covers.size(); ++i) {
        if (g_covers[i].tex == 0) { slot = i; break; }
    }
    if (slot == SIZE_MAX && g_covers.size() < kMaxCoverTextures) {
        uintptr_t buf = reinterpret_cast<uintptr_t>(
            VirtualAlloc(nullptr, 0x40000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        if (!buf) return 0;
        g_covers.push_back({ 0, buf, 0, 0 });
        slot = g_covers.size() - 1;
    }
    if (slot == SIZE_MAX) {
        uint64_t oldest = UINT64_MAX;
        for (size_t i = 0; i < g_covers.size(); ++i) {
            if (!cover_tex_in_use(g_covers[i].tex, station_count) && g_covers[i].last_used < oldest) {
                oldest = g_covers[i].last_used;
                slot = i;
            }
        }
    }
    if (slot == SIZE_MAX) return 0;

    auto& c = g_covers[slot];
    c.hash = 0;
    c.tex = 0;
    std::memcpy(reinterpret_cast<void*>(c.buf), px.data(), kIconBytes);
    uint64_t unique_owner = kCoverKeyBase + (++g_cover_key_seq);
    uintptr_t tex = create_icon_texture(image, c.buf, unique_owner);
    if (!tex || !tex_view_record(tex)) {
        Logger::write("icon: cover tex_create failed (hash %016llX, slot %zu)",
                      static_cast<unsigned long long>(hash), slot);
        return 0;
    }

    c.hash = hash;
    c.tex = tex;
    c.last_used = g_cover_clock;
    out_created_new = true;
    return tex;
}

void update_station_covers_locked(uintptr_t image, int n) {
    ULONGLONG now_ms = GetTickCount64();
    bool created_this_tick = false;

    for (int i = 0; i < n; ++i) {
        auto& st = g_st[i];
        if (!st.icon_tex || st.icon_entry.load(std::memory_order_relaxed) == 0) continue;

        if (!slot_is_intact(st.icon_slot, st.icon_tex)) {
            st.icon_entry.store(0, std::memory_order_release);
            st.view_record = 0;
            Logger::write("icon: station[%d] mip slot changed under us; icon disabled", i);
            continue;
        }
        if (st.view_record == 0) continue;

        bool has_art = false;
        uint64_t art_hash = 0;
        std::vector<uint8_t> pixels;
        {
            std::lock_guard<std::mutex> alk(g_art_mu);
            if (!st.art_dirty) continue;
            // If this requires creating a brand-new GPU texture and we are still in cooldown,
            // leave art_dirty=true (keep pixels) for the next tick instead of blocking cheap reverts/cache hits.
            bool needs_create = st.want_has_art &&
                                (st.want_art_pixels.size() == kIconBytes) &&
                                !(st.shown_has_art && st.want_art_hash == st.shown_art_hash) &&
                                (find_cached_cover_texture(st.want_art_hash) == 0);
            if (needs_create && (created_this_tick || (g_last_art_create_ms && (now_ms - g_last_art_create_ms) < 200))) {
                continue;
            }
            st.art_dirty = false;
            has_art = st.want_has_art;
            art_hash = st.want_art_hash;
            pixels = std::move(st.want_art_pixels);
            st.want_art_pixels.clear();
        }

        if (has_art == st.shown_has_art && (!has_art || art_hash == st.shown_art_hash)) {
            continue;
        }

        uintptr_t target_tex = st.icon_tex;
        uintptr_t target_rec = st.icon_record;
        bool created_new = false;
        if (has_art && pixels.size() == kIconBytes) {
            uintptr_t ctex = acquire_cover_texture(image, art_hash, pixels, n, created_new);
            if (ctex) {
                uintptr_t crec = tex_view_record(ctex);
                if (crec) {
                    target_tex = ctex;
                    target_rec = crec;
                }
            }
        }

        uintptr_t view = rq(st.icon_tex + 0x28);
        uintptr_t prev_rec = st.view_record;
        uintptr_t now_rec = steer_view_record(view, st.view_record, target_rec);
        st.view_record = now_rec;
        if (now_rec != 0) {
            st.shown_tex = target_tex;
            st.shown_has_art = (target_tex != st.icon_tex);
            st.shown_art_hash = st.shown_has_art ? art_hash : 0;
            if (st.shown_has_art) {
                Logger::write("icon: station[%d] '%s' -> cover %016llX (%s, tex 0x%llX, view 0x%llX, rec 0x%llX->0x%llX)",
                              i, st.name_buf,
                              static_cast<unsigned long long>(art_hash),
                              created_new ? "new" : "cached",
                              static_cast<unsigned long long>(target_tex),
                              static_cast<unsigned long long>(view),
                              static_cast<unsigned long long>(prev_rec),
                              static_cast<unsigned long long>(now_rec));
            } else {
                Logger::write("icon: station[%d] '%s' -> base logo (view 0x%llX, rec 0x%llX->0x%llX)",
                              i, st.name_buf,
                              static_cast<unsigned long long>(view),
                              static_cast<unsigned long long>(prev_rec),
                              static_cast<unsigned long long>(now_rec));
            }
            if (created_new) {
                g_last_art_create_ms = now_ms;
                created_this_tick = true;
            }
        } else {
            Logger::write("icon: station[%d] view changed under us (view 0x%llX, expected 0x%llX, actual 0x%llX); stopped cover swaps",
                          i,
                          static_cast<unsigned long long>(view),
                          static_cast<unsigned long long>(prev_rec),
                          static_cast<unsigned long long>(view ? rq(view + 0x18) : 0));
        }
    }
}

// ---- 4. Real-Time WavePlayer GenerateFrame Hook ----
inline float bits_to_float(uint32_t b) { float f; std::memcpy(&f, &b, 4); return f; }
inline uint32_t float_to_bits(float f) { uint32_t b; std::memcpy(&b, &f, 4); return b; }

void close_audio_tick(uint32_t tick) {
    if (g_ep_lock.exchange(true, std::memory_order_acquire)) return;
    uint32_t prev = g_tick_at.exchange(tick, std::memory_order_relaxed);
    uint32_t n = g_tick_n.exchange(0, std::memory_order_relaxed);
    bool gap = (tick - prev) > 1;
    uintptr_t wp0 = g_tick_wp[0].load(std::memory_order_relaxed);
    uintptr_t wp1 = g_tick_wp[1].load(std::memory_order_relaxed);
    uint32_t h0 = g_tick_h[0].load(std::memory_order_relaxed);
    uint32_t h1 = g_tick_h[1].load(std::memory_order_relaxed);
    uintptr_t solo = g_solo_wp.load(std::memory_order_relaxed);

    uintptr_t mute = 0;
    if (!gap && n == 2 && solo != 0 && wp0 != wp1 && h0 != h1) {
        float fh0 = bits_to_float(h0), fh1 = bits_to_float(h1);
        if (std::isfinite(fh0) && std::fabs(fh0) <= kHeadroomMaxDb &&
            std::isfinite(fh1) && std::fabs(fh1) <= kHeadroomMaxDb) {
            if (wp0 == solo) mute = wp0;
            else if (wp1 == solo) mute = wp1;
        }
    }
    g_mute_wp.store(mute, std::memory_order_relaxed);
    if (gap) g_solo_wp.store(0, std::memory_order_relaxed);
    else if (n == 1) g_solo_wp.store(wp0, std::memory_order_relaxed);
    g_ep_lock.store(false, std::memory_order_release);
}

void replace_wave_player_audio(uintptr_t wp) {
    uint16_t sid = rw(wp + WP_SOUND_ID_OFF);
    int idx = station_index_by_sound_id(sid);
    if (idx < 0) return;

    uintptr_t image = g_image.load(std::memory_order_relaxed);
    uintptr_t g_out = rq(image + G_MIXER_OUT);
    if (!g_out) return;
    uintptr_t out_bufs = rq(g_out + OUT_BUFS_OFF);
    if (!out_bufs) return;
    uintptr_t audio = rq(image + G_AUDIO_ENGINE);
    if (!audio) return;
    uint32_t tick = rd(audio + AUDIO_TICK_OFF);

    // Record mixer tick activity for this custom station (zero syscalls)
    g_st[idx].last_audio_tick.store(tick, std::memory_order_relaxed);

    uint16_t ch = rw(wp + WP_CHANNELS_OFF);
    if (ch > 8) ch = 8;

    // Non-active custom station: always overwrite with silence so carrier never leaks
    if (idx != g_active_station.load(std::memory_order_acquire) || !g_ring) {
        for (uint16_t c = 0; c < ch; ++c) {
            uint16_t slot = rw(wp + WP_SLOTS_OFF + 2 * c);
            if (slot == 0xFFFF) continue;
            std::memset(reinterpret_cast<void*>(out_bufs + static_cast<size_t>(slot) * 0x400),
                        0, kBlockFrames * sizeof(float));
        }
        return;
    }

    const size_t par = tick & 1u;
    uint32_t old = g_tick_clock.load(std::memory_order_acquire);
    bool lost = false;
    if (old != tick && g_tick_clock.compare_exchange_strong(old, tick, std::memory_order_acq_rel, std::memory_order_relaxed)) {
        close_audio_tick(tick);
        float gain = bits_to_float(g_output_gain_bits.load(std::memory_order_relaxed));
        float* blk = g_tick_blk[par];
        g_ring->pop_planar(blk, blk + kBlockFrames, blk + 2 * kBlockFrames, kBlockFrames, gain);
        g_tick_ready.store(tick, std::memory_order_release);
    } else {
        int spins = 0;
        while (g_tick_ready.load(std::memory_order_acquire) != tick) {
            if (++spins > 20000) { lost = true; break; }
            asm volatile("pause");
        }
    }

    bool muted = !lost && (wp == g_mute_wp.load(std::memory_order_relaxed));
    const float* blk = (lost || muted) ? g_silent_blk : g_tick_blk[par];

    float h = rf(wp + WP_HEADROOM_OFF);
    float hg = (std::isfinite(h) && std::fabs(h) <= kHeadroomMaxDb) ? std::pow(10.0f, h / 20.0f) : 1.0f;

    if (!lost && g_tick_at.load(std::memory_order_relaxed) == tick) {
        uint32_t slot_n = g_tick_n.fetch_add(1, std::memory_order_relaxed);
        if (slot_n < 2) {
            g_tick_wp[slot_n].store(wp, std::memory_order_relaxed);
            g_tick_h[slot_n].store(float_to_bits(h), std::memory_order_relaxed);
        }
    }

    for (uint16_t c = 0; c < ch; ++c) {
        uint16_t slot = rw(wp + WP_SLOTS_OFF + 2 * c);
        if (slot == 0xFFFF) continue;
        const float* src = (ch == 1) ? (blk + 2 * kBlockFrames) : (blk + (c & 1u) * kBlockFrames);
        auto* dst = reinterpret_cast<float*>(out_bufs + static_cast<size_t>(slot) * 0x400);
        for (size_t k = 0; k < kBlockFrames; ++k) {
            dst[k] = src[k] * hg;
        }
    }
}

uintptr_t __stdcall generate_frame_hook(uintptr_t wp) {
    g_audio_inflight.fetch_add(1, std::memory_order_seq_cst);
    using Fn = uintptr_t(__stdcall*)(uintptr_t);
    auto orig = reinterpret_cast<Fn>(g_image.load(std::memory_order_relaxed) + FN_GENERATE_FRAME);
    uintptr_t r = orig(wp);
    if ((r & 0xFF) != 0) {
        replace_wave_player_audio(wp);
    }
    g_audio_inflight.fetch_sub(1, std::memory_order_seq_cst);
    return r;
}

bool write_vtable_slot(uintptr_t slot, uintptr_t value) {
    DWORD old_prot = 0;
    if (!VirtualProtect(reinterpret_cast<LPVOID>(slot), 8, PAGE_READWRITE, &old_prot)) return false;
    *reinterpret_cast<volatile uintptr_t*>(slot) = value;
    DWORD tmp = 0;
    VirtualProtect(reinterpret_cast<LPVOID>(slot), 8, old_prot, &tmp);
    return true;
}

// ---- Station cloning ----
uintptr_t clone_station_from_template(uintptr_t r, uintptr_t tpl, uint32_t new_hash, int idx) {
    uint32_t count = station_count(r);
    uint32_t wheel = wheel_count(r);
    if (count >= 254) {
        Logger::write("setup: station list full (%u), cannot add station %d", count, idx);
        return 0;
    }

    uintptr_t asset = rq(tpl + ST_ASSET);
    if (!asset) return 0;

    uintptr_t page = reinterpret_cast<uintptr_t>(
        VirtualAlloc(nullptr, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!page) return 0;

    auto* st_bytes = reinterpret_cast<uint8_t*>(page);
    auto* as_bytes = reinterpret_cast<uint8_t*>(page + AS_OFF);
    std::memcpy(st_bytes, reinterpret_cast<const void*>(tpl), ST_SIZE);
    std::memcpy(as_bytes, reinterpret_cast<const void*>(asset), AS_MAX);

    size_t alen = AS_MAX;
    for (size_t k = 12; k + 5 < AS_MAX; ++k) {
        if (as_bytes[k] == 0x10 && as_bytes[k + 2] == 0xA0 && as_bytes[k + 3] == 0xAA && as_bytes[k + 4] == 0xAA) {
            alen = k;
            break;
        }
    }
    if (alen < AS_MAX) std::memset(as_bytes + alen, 0, AS_MAX - alen);

    // Fix self-pointers & asset pointer
    wq(page + 0x000, page + 0x000);
    wq(page + 0x018, page + 0x020);
    wq(page + 0x190, page + 0x198);
    wq(page + 0x268, page + 0x270);
    wq(page + ST_ASSET, page + AS_OFF);

    // Clear sound ID so GTA VI assigns a unique audio sound ID when this station first plays
    ww(page + ST_SOUND_ID, 0xFFFF);

    // Reset stream list and runtime playback state
    wd(page + 0x014, 0);
    std::memset(st_bytes + 0x020, 0, 0x100);
    w64(page + 0x330, 0xFFFFFFFFULL);
    wd(page + 0x338, 0);
    w64(page + 0x340, 0x7FULL);
    w64(page + 0x348, 0x7FULL);
    std::memset(st_bytes + 0x350, 0, 0x10);
    std::memset(st_bytes + 0x368, 0, 0x38);
    w64(page + 0x3A0, 0xBFF0000000000000ULL);
    std::memset(st_bytes + 0x3E7, 0, 0x60A - 0x3E7);
    wd(page + ST_SLOT, 0xFFFFFFFFu);

    // Configure cloned asset: unique hash, no tracks, no mono/left-only submix effect
    wd(page + AS_OFF + AS_HASH, new_hash);
    if (alen > 0x48) {
        wd(page + AS_OFF + 0x3C, 0);
        std::memset(as_bytes + 0x40, 0, alen - 0x40);
    }
    wd(page + AS_OFF + 0x38, 0);
    wd(page + AS_OFF + 0x14, 0xFFFFFFFFu);
    std::memset(as_bytes + 0x18, 0, 0x28);
    wd(page + AS_OFF + AS_EFFECT, 0xFFFFFFFFu);

    // Insert at end of wheel: list[count] = list[wheel]; count++; list[wheel] = page; wheel++;
    uintptr_t list = r + O_STATION_LIST;
    wq(list + 8ULL * count, rq(list + 8ULL * wheel));
    wd(r + O_STATION_COUNT, count + 1);
    wq(list + 8ULL * wheel, page);
    wd(r + O_WHEEL_COUNT, wheel + 1);
    wd(r + O_CHANGE_FLAG, 1);
    return page;
}

} // namespace

bool is_game_ready(uintptr_t image) {
    uintptr_t r = radio_object(image);
    if (!r) return false;

    uint32_t count = station_count(r);
    uint32_t wheel = wheel_count(r);
    if (count < 100 || count >= 255 || wheel < 20 || wheel > 24 + kMaxStations) return false;

    uintptr_t tpl = 0;
    if (!find_station_in_game(r, TEMPLATE_HASH, nullptr, &tpl)) return false;
    if (rq(tpl) != tpl || rq(tpl + 0x18) != tpl + 0x20 ||
        rq(tpl + 0x190) != tpl + 0x198 || rq(tpl + 0x268) != tpl + 0x270 || rq(tpl + ST_ASSET) == 0) {
        return false;
    }

    uintptr_t tab = rq(r + O_UI_TABLE);
    uint16_t n = static_cast<uint16_t>(rd(r + O_UI_TABLE_CNT) & 0xFFFF);
    if (!tab || n == 0) return false;
    bool tpl_row_found = false;
    for (uint16_t i = 0; i < n; ++i) {
        if (rd(tab + i * ROW_SIZE) == TEMPLATE_HASH) { tpl_row_found = true; break; }
    }
    if (!tpl_row_found) return false;

    return rq(image + G_TEX_SLOTS) != 0;
}

bool install_all(uintptr_t image, const std::vector<StationInit>& stations, StereoRingBuffer<>* ring) {
    if (g_installed.load(std::memory_order_seq_cst)) return true;
    if (stations.empty()) return false;

    uintptr_t r = radio_object(image);
    if (!r) { Logger::write("engine: radio object unavailable"); return false; }

    uintptr_t tpl = 0;
    if (!find_station_in_game(r, TEMPLATE_HASH, nullptr, &tpl)) {
        Logger::write("engine: template station (VCRR) not found");
        return false;
    }

    // Find VCRR's UI row for model name key and last two fields
    uintptr_t tab = rq(r + O_UI_TABLE);
    uint16_t tab_n = static_cast<uint16_t>(rd(r + O_UI_TABLE_CNT) & 0xFFFF);
    uintptr_t tpl_row = 0;
    for (uint16_t i = 0; i < tab_n; ++i) {
        if (rd(tab + i * ROW_SIZE) == TEMPLATE_HASH) { tpl_row = tab + i * ROW_SIZE; break; }
    }
    if (!tpl_row) { Logger::write("engine: template UI row not found"); return false; }

    // Verify text vtable
    uintptr_t text_vt = image + VT_TEXT_OBJ;
    if (rq(text_vt) != image + VT_TEXT_OBJ_FIRST) {
        Logger::write("engine: text vtable mismatch");
        return false;
    }

    // Verify WavePlayer vtable before cloning any stations so carrier audio is guaranteed to be hooked
    uintptr_t wp_slot = image + VT_WAVE_PLAYER;
    if (rq(wp_slot) != image + FN_GENERATE_FRAME) {
        Logger::write("engine: WavePlayer vtable slot 0 mismatch (another radio mod active?)");
        return false;
    }

    g_image.store(image, std::memory_order_seq_cst);
    g_ring = ring;
    g_model_name_key.store(rd(tpl_row + 4), std::memory_order_seq_cst);
    uint32_t tpl_f10 = rd(tpl_row + 0x10);
    uint32_t tpl_f14 = rd(tpl_row + 0x14);

    int count = static_cast<int>(std::min<size_t>(stations.size(), kMaxStations));

    // Allocate code page(s) near the image for trampolines/thunks
    uintptr_t code_page = hook::alloc_near_page(image);
    if (!code_page) { Logger::write("engine: alloc_near_page failed"); return false; }
    uintptr_t cursor = code_page;

    // 1. Prepare station metadata, rows, text objects, icon pixel buffers
    for (int i = 0; i < count; ++i) {
        auto& st = g_st[i];
        st.hash = joaat("lradio_st_" + std::to_string(i) + "_" + stations[i].id);
        if (st.hash == 0 || st.hash == TEMPLATE_HASH) st.hash ^= 0x5A5A5A5Au;
        st.name_key = kNameKeyBase + static_cast<uint32_t>(i);
        st.title_key_base = kTitleKeyBase + static_cast<uint32_t>(i) * kKeysPerStation;
        st.artist_key_base = kArtistKeyBase + static_cast<uint32_t>(i) * kKeysPerStation;
        st.icon_key = kIconKeyBase + static_cast<uint64_t>(i);

        copy_utf8_trunc(st.name_buf, sizeof(st.name_buf), stations[i].display_name);
        copy_utf8_trunc(st.title_buf, sizeof(st.title_buf), stations[i].display_name);
        copy_utf8_trunc(st.artist_buf, sizeof(st.artist_buf), "Local Radio");
        st.name_obj   = { text_vt, reinterpret_cast<uintptr_t>(st.name_buf) };
        st.title_obj  = { text_vt, reinterpret_cast<uintptr_t>(st.title_buf) };
        st.artist_obj = { text_vt, reinterpret_cast<uintptr_t>(st.artist_buf) };

        g_rows[i] = { st.hash, st.name_key, st.icon_key, tpl_f10, tpl_f14 };

        if (stations[i].icon_rgba.size() == kIconBytes) {
            void* p = VirtualAlloc(nullptr, 0x40000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
            if (p) {
                std::memcpy(p, stations[i].icon_rgba.data(), kIconBytes);
                st.icon_pixels = reinterpret_cast<uintptr_t>(p);
            }
        }
    }

    // 2. Hook WavePlayer GenerateFrame first so clones are immediately intercepted
    if (!write_vtable_slot(wp_slot, reinterpret_cast<uintptr_t>(&generate_frame_hook))) {
        Logger::write("engine: failed to hook WavePlayer vtable");
        return false;
    }
    g_vtable_hooked.store(true, std::memory_order_seq_cst);

    // 3. Install text, song-key, row-scan, and icon detours
    std::lock_guard<std::mutex> lk(g_patch_mu);
    std::string err;
    bool ok = true;

    ok = ok && hook::install_detour(cursor, image + FN_TEXT_RESOLVE, PRO_TEXT_RESOLVE, sizeof(PRO_TEXT_RESOLVE),
                                    reinterpret_cast<uintptr_t>(&text_resolve_hook), false, g_orig_resolve, g_patches, err);
    if (!ok) Logger::write("engine: text_resolve hook failed: %s", err.c_str());

    if (ok) {
        if (!hook::install_replace(cursor, image + FN_ROW_SCAN, ROW_SCAN_LEN, ROW_SCAN_SHA256,
                                   reinterpret_cast<uintptr_t>(&row_scan_hook), g_patches, err)) {
            Logger::write("engine: row_scan replace failed: %s", err.c_str());
            ok = false;
        }
    }

    if (ok) {
        if (!hook::install_detour(cursor, image + FN_TITLE_KEY, PRO_KEY, sizeof(PRO_KEY),
                                  reinterpret_cast<uintptr_t>(&title_key_hook), false, g_orig_title_key, g_patches, err)) {
            Logger::write("engine: title_key hook failed (non-fatal): %s", err.c_str());
        }
        if (!hook::install_detour(cursor, image + FN_ARTIST_KEY, PRO_KEY, sizeof(PRO_KEY),
                                  reinterpret_cast<uintptr_t>(&artist_key_hook), false, g_orig_artist_key, g_patches, err)) {
            Logger::write("engine: artist_key hook failed (non-fatal): %s", err.c_str());
        }
        hook::install_detour(cursor, image + FN_TITLE_STREAM_KEY, PRO_STREAM_KEY, sizeof(PRO_STREAM_KEY),
                             reinterpret_cast<uintptr_t>(&title_stream_key_hook), false, g_orig_title_stream, g_patches, err);
        hook::install_detour(cursor, image + FN_ARTIST_STREAM_KEY, PRO_STREAM_KEY, sizeof(PRO_STREAM_KEY),
                             reinterpret_cast<uintptr_t>(&artist_stream_key_hook), false, g_orig_artist_stream, g_patches, err);
    }

    if (!ok) {
        hook::undo_patches(g_patches);
        write_vtable_slot(wp_slot, image + FN_GENERATE_FRAME);
        g_vtable_hooked.store(false, std::memory_order_seq_cst);
        return false;
    }

    // 4. Optional icon hooks (verify linear layout word == 0x100 first)
    ensure_title_tls(image);
    uint32_t d3d_desc[kSpareBuf / 4]{};
    uint8_t desc_tmp[kSpareBuf]{};
    std::memcpy(desc_tmp, kTexDesc, sizeof(kTexDesc));
    using D3dDescFn = uint64_t(__stdcall*)(uint64_t, uint64_t, uint64_t, uint64_t);
    reinterpret_cast<D3dDescFn>(image + FN_D3D_DESC)(
        reinterpret_cast<uint64_t>(d3d_desc), reinterpret_cast<uint64_t>(desc_tmp), kTexBind, 1);

    if (d3d_desc[11] == 0x100) {
        std::string ierr;
        if (hook::install_detour(cursor, image + FN_ASSET_LOOKUP, PRO_LOOKUP, sizeof(PRO_LOOKUP),
                                 reinterpret_cast<uintptr_t>(&icon_lookup_hook), true, g_orig_icon_lookup, g_patches, ierr) &&
            hook::install_detour(cursor, image + FN_ASSET_LOADED, PRO_LOADED, sizeof(PRO_LOADED),
                                 reinterpret_cast<uintptr_t>(&icon_loaded_hook), true, g_orig_icon_loaded, g_patches, ierr)) {
            g_icon_hooks_in = true;
            Logger::write("engine: icon hooks installed for %d stations", count);
        } else {
            Logger::write("engine: icon hooks skipped: %s", ierr.c_str());
        }
    } else {
        Logger::write("engine: unexpected D3D layout word 0x%X (want 0x100); icons disabled", d3d_desc[11]);
    }

    // 5. Clone & insert each station into the radio wheel
    int added = 0;
    for (int i = 0; i < count; ++i) {
        uintptr_t existing = 0;
        if (find_station_in_game(r, g_st[i].hash, nullptr, &existing)) {
            g_st[i].clone = existing;
            ++added;
            continue;
        }
        uintptr_t clone = clone_station_from_template(r, tpl, g_st[i].hash, i);
        if (!clone) break;
        g_st[i].clone = clone;
        ++added;
        Logger::write("engine: added station[%d] '%s' (hash 0x%08X, clone 0x%llX)",
                      i, g_st[i].name_buf, g_st[i].hash, static_cast<unsigned long long>(clone));
    }

    g_station_count.store(added, std::memory_order_release);
    set_changed(r);
    g_installed.store(true, std::memory_order_seq_cst);
    Logger::write("engine: installed %d custom station(s) on the radio wheel", added);
    return added > 0;
}

void keep_icons(uintptr_t image) {
    if (!g_icon_hooks_in) return;
    std::lock_guard<std::mutex> lk(g_icon_mu);

    ensure_title_tls(image);
    int n = g_station_count.load(std::memory_order_acquire);

    if (!g_icons_all_published) {
        if (!game_icons_are_loaded(image)) return;

        int published_now = 0;
        bool all_done = true;
        for (int i = 0; i < n; ++i) {
            if (g_st[i].icon_entry.load(std::memory_order_relaxed) != 0) continue;
            if (publish_station_icon(image, i)) {
                ++published_now;
            } else {
                all_done = false;
            }
        }
        if (published_now > 0) {
            uintptr_t r = radio_object(image);
            if (r) set_changed(r);
            g_last_art_create_ms = GetTickCount64(); // let base icons render first before creating covers
        }
        if (all_done) g_icons_all_published = true;
        return;
    }

    update_station_covers_locked(image, n);
}

void set_station_song(int idx, const std::string& title, const std::string& artist) {
    int n = g_station_count.load(std::memory_order_acquire);
    if (idx < 0 || idx >= n) return;
    copy_utf8_trunc(g_st[idx].title_buf, sizeof(g_st[idx].title_buf), title);
    copy_utf8_trunc(g_st[idx].artist_buf, sizeof(g_st[idx].artist_buf), artist);
    g_st[idx].song_gen.fetch_add(1, std::memory_order_release);
}

void set_station_cover(int idx, uint64_t pixel_hash, std::vector<uint8_t> rgba_256) {
    int n = g_station_count.load(std::memory_order_acquire);
    if (idx < 0 || idx >= n) return;
    bool has_art = (rgba_256.size() == kIconBytes && pixel_hash != 0);
    std::lock_guard<std::mutex> alk(g_art_mu);
    auto& st = g_st[idx];
    st.want_has_art = has_art;
    st.want_art_hash = has_art ? pixel_hash : 0;
    st.want_art_pixels = has_art ? std::move(rgba_256) : std::vector<uint8_t>{};
    st.art_dirty = true;
}

void set_active_audio_station(int idx, float volume_gain) {
    g_output_gain_bits.store(float_to_bits(std::clamp(volume_gain, 0.0f, 4.0f)), std::memory_order_relaxed);
    g_active_station.store(idx, std::memory_order_release);
}

int detect_active_station(uintptr_t image, bool* out_in_car_playing) {
    if (out_in_car_playing) *out_in_car_playing = false;
    uintptr_t r = radio_object(image);
    if (!r) return -1;

    // 1. Primary: player's car radio (playing)
    uintptr_t playing = player_station_playing(image, r);
    int idx = station_index_by_ptr(playing);
    if (idx >= 0) {
        if (out_in_car_playing) *out_in_car_playing = true;
        return idx;
    }

    // If the player is inside a vehicle with a valid radio emitter and the car radio is OFF or
    // tuned to a vanilla station, stop immediately instead of letting stale mixer ticks ghost a station.
    if (rq(r + O_PLAYER_VEH) != 0 && player_emitter(image, r) != 0) {
        return -1;
    }

    // 2. Fallback: a world radio / speaker / headphones actively generating audio within the last ~0.25s (~48 mixer ticks)
    uintptr_t audio = rq(image + G_AUDIO_ENGINE);
    if (!audio) return -1;
    uint32_t now_tick = rd(audio + AUDIO_TICK_OFF);
    int n = g_station_count.load(std::memory_order_acquire);
    int best = -1;
    uint32_t best_age = 48;
    for (int i = 0; i < n; ++i) {
        uint32_t t = g_st[i].last_audio_tick.load(std::memory_order_relaxed);
        if (t == 0) continue;
        uint32_t age = now_tick - t;
        if (age < best_age) {
            best_age = age;
            best = i;
        }
    }
    return best;
}

int detect_tuned_station(uintptr_t image) {
    uintptr_t r = radio_object(image);
    if (!r) return -1;
    return station_index_by_ptr(player_station_tuned(image, r));
}

namespace {

bool hud_component_shown(uintptr_t image, uint32_t component_hash) {
    if (!image || !mem_readable(image + G_HUD_MANAGER, 8)) return false;
    uintptr_t mgr = rq(image + G_HUD_MANAGER);
    if (!mgr || !mem_readable(mgr, 0x30)) return false;
    uintptr_t entries = rq(mgr + 0x20);
    uint16_t count = rw(mgr + 0x28);
    if (!entries || count == 0 || count > 4096) return false;
    if (!mem_readable(entries, static_cast<size_t>(count) * 16)) return false;

    uint32_t lo = 0, hi = count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        uintptr_t e = entries + static_cast<size_t>(mid) * 16;
        uint32_t name = rd(e);
        if (name < component_hash) { lo = mid + 1; continue; }
        if (name > component_hash) { hi = mid; continue; }

        uintptr_t obj = rq(e + 8);
        if (!obj || !mem_readable(obj, 0x40)) return false;
        uintptr_t vt = rq(obj);
        if (!vt || !mem_readable(vt + 0x28, 8)) return false;
        if (rq(vt + 0x28) != image + FN_HUD_STATE_METHOD) return false;

        uint32_t flags = rd(obj + 0x34);
        uint16_t suppressed = rw(obj + 0x38);
        uint8_t state = rb(obj + 0x3A);
        // Re-verify table didn't reallocate mid-read
        if (rq(mgr + 0x20) != entries || rw(mgr + 0x28) != count) return false;
        bool hidden = (flags & 3u) == 1u;
        return state == 2 && suppressed == 0 && !hidden;
    }
    return false;
}

} // namespace

bool is_pause_menu_open(uintptr_t image) {
    return hud_component_shown(image, HUD_PAUSE_MENU);
}

bool is_radio_wheel_open(uintptr_t image) {
    if (!hud_component_shown(image, HUD_QUICK_SELECT)) return false;
    if (hud_component_shown(image, HUD_PAUSE_MENU)) return false;
    uintptr_t r = radio_object(image);
    if (!r) return false;
    // Quick-select HUD is the radio wheel when in a vehicle (or when tuned to a custom station)
    if (rq(r + O_PLAYER_VEH) != 0) return true;
    return detect_tuned_station(image) >= 0;
}

void teardown_all() {
    if (!g_installed.exchange(false, std::memory_order_seq_cst)) return;
    g_active_station.store(-1, std::memory_order_seq_cst);

    uintptr_t image = g_image.load(std::memory_order_seq_cst);
    if (g_vtable_hooked.exchange(false, std::memory_order_seq_cst) && image) {
        write_vtable_slot(image + VT_WAVE_PLAYER, image + FN_GENERATE_FRAME);
        for (int i = 0; i < 200 && g_audio_inflight.load(std::memory_order_seq_cst) > 0; ++i) {
            Sleep(2);
        }
        Sleep(15);
    }

    // Restore all station views back to their original base icons before unhooking
    {
        std::lock_guard<std::mutex> ilk(g_icon_mu);
        int n = g_station_count.load(std::memory_order_acquire);
        for (int i = 0; i < n; ++i) {
            if (g_st[i].icon_tex && g_st[i].view_record && g_st[i].icon_record) {
                steer_view_record(rq(g_st[i].icon_tex + 0x28), g_st[i].view_record, g_st[i].icon_record);
                g_st[i].view_record = 0;
            }
            g_st[i].icon_entry.store(0, std::memory_order_release);
        }
    }

    std::lock_guard<std::mutex> lk(g_patch_mu);
    size_t restored = hook::undo_patches(g_patches);
    Logger::write("engine: teardown complete (%zu hooks restored)", restored);
}

void test_row_scan_entry(uintptr_t rows, uint16_t count, uint32_t hash, uintptr_t out) {
    row_scan_hook(rows, count, hash, out);
}

uintptr_t test_steer_view(uintptr_t view, uintptr_t expected_left, uintptr_t new_record) {
    return steer_view_record(view, expected_left, new_record);
}

} // namespace lr::engine
