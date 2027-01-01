#include "engine_hooks.hpp"
#include "game.hpp"
#include "hook.hpp"
#include "icon_loader.hpp"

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

// Native In-Game Phone "Music" App state (Headphone icon + label + grid tile + launch hook)
constexpr uint32_t kPhoneMusicLabelKey = 0x5B005001u;
constexpr uint64_t kPhoneMusicIconKey  = kIconKeyBase + static_cast<uint64_t>(kMaxStations);
constexpr uint32_t kPhoneMusicAppId    = 0x4D555349u; // 'MUSI'
constexpr uint32_t kPhoneNameHome      = 0x5AF9E133u;
constexpr uint32_t kPhoneClassHome     = 0x910D6A0Fu;
constexpr uint32_t kPhoneClassWrapper  = 0x3300F2B0u;
constexpr uint32_t kPhoneClassGridItem = 0x5E564F80u;
constexpr uint64_t kPhoneVmPtrMask     = 0x00FFFFFFFFFFFFFFULL;

TextObj g_phone_label_obj{};
char g_phone_label_buf[32] = "Music";
uintptr_t g_phone_icon_pixels = 0;
uintptr_t g_phone_icon_tex = 0;
uintptr_t g_phone_icon_slot = 0;
std::atomic<uintptr_t> g_phone_icon_entry{0};

std::atomic<uintptr_t> g_orig_phone_reg{0};
std::atomic<uintptr_t> g_orig_phone_unreg{0};
std::atomic<uintptr_t> g_orig_phone_cleared{0};
std::atomic<uintptr_t> g_orig_phone_text{0};
std::atomic<uintptr_t> g_orig_phone_event{0};
std::atomic<bool>      g_phone_hooks_ready{false};
std::atomic<uint64_t>  g_phone_home{0};
std::atomic<uint64_t>  g_phone_grid_off{0x28u};
std::atomic<bool>      g_phone_fill_active{false};
std::atomic<bool>      g_phone_tile_added{false};
std::atomic<uint32_t>  g_phone_music_launches{0};

struct PhoneFocusState {
    bool active = false;
    uint32_t slot = 0;
    uint32_t prev_label = 0;
    uint32_t prev_narr = 0;
    uint8_t prev_vis = 0;
    uint8_t prev_enabled = 1;
    void* last_accept_rec = nullptr;
    uint32_t last_accept_idx = 0xFFFFFFFFu;
    void* last_back_rec = nullptr;
    uint32_t last_back_idx = 0xFFFFFFFFu;
};
std::mutex g_phone_mu;
PhoneFocusState g_phone_focus{};
std::atomic<bool> g_phone_focus_active{false};

// Native 3D Phone-Glass Music Screen (Path A: double-buffered wallpaper texture override)
constexpr uint64_t kPhoneScreenKeyA  = 0xF878D05E3192CD01ULL;
constexpr uint64_t kPhoneScreenKeyB  = 0xF878D05E3192CD02ULL;
constexpr uint32_t kPhoneScreenHashA = 0x4C524D41u; // 'LRMA'
constexpr uint32_t kPhoneScreenHashB = 0x4C524D42u; // 'LRMB'

struct PhoneScreenBuf {
    uint64_t key = 0;
    uint32_t tex_hash = 0;
    void* texture = nullptr;
    void* dictionary = nullptr;
    uint32_t slot = 0x3FFFFFu;
    std::atomic<bool> registered{false};
};

struct TextureDescBytes {
    uint16_t width = 0;
    uint16_t height = 0;
    uint16_t mips = 1;
    uint8_t unk6 = 1;
    uint8_t format = 0x1Cu; // DXGI_FORMAT_R8G8B8A8_UNORM
    uint8_t unk8 = 0xFFu;
    uint8_t unk9 = 0;
    uint8_t unk10 = 1;
    uint8_t unk11 = 0;
    uint8_t flags12 = 0;
    uint8_t flags13 = 0;
    uint8_t reserved14[2]{};
};
static_assert(sizeof(TextureDescBytes) == 16, "TextureDescBytes must be 16 bytes");

struct TextureSourceBytes {
    const void* pixels = nullptr;
    uint64_t size = 0;
    uint64_t reserved[3]{};
};

PhoneScreenBuf g_phone_buf[2] = {
    { kPhoneScreenKeyA, kPhoneScreenHashA },
    { kPhoneScreenKeyB, kPhoneScreenHashB },
};

std::mutex g_phone_screen_mu;
std::atomic<uintptr_t> g_orig_pic_override{0};
std::atomic<uintptr_t> g_orig_pic_size{0};
std::atomic<uintptr_t> g_orig_phone_field{0};
std::atomic<uintptr_t> g_orig_widget_vis{0};
std::atomic<bool>      g_phone_pic_hooks_ready{false};
std::atomic<bool>      g_phone_screen_active{false};
std::atomic<uint64_t>  g_phone_wanted_wallpaper{0};
std::atomic<uint32_t>  g_phone_back_presses{0};
std::atomic<bool>      g_phone_screen_dirty{false};
bool g_phone_pending_active = false;
std::vector<uint8_t> g_phone_pending_rgba;
std::vector<uint8_t> g_phone_work_rgba;
int g_phone_active_buf = -1;
bool g_phone_saved_valid = false;
uint64_t g_phone_saved_wallpaper = 0;
uint8_t g_phone_saved_show_name = 0;
uint8_t g_phone_saved_enable_inputs = 1;
uint32_t g_phone_saved_grid_count = 0;
uint32_t g_phone_saved_rem_count = 0;

// UI widget tree tracker for hiding/restoring the Phone Reminders card (SetVisible 0x00B844A0)
constexpr uint32_t kWidgetRingSize = 1024;
std::atomic<uintptr_t> g_widget_ring[kWidgetRingSize]{};
std::atomic<uint32_t>  g_widget_ring_head{0};
std::atomic<uintptr_t> g_hidden_rem_widget{0};
std::atomic<uint8_t>   g_hidden_rem_wanted{1};
uintptr_t g_cached_rem_widget = 0;
std::atomic<bool> g_pad_disable_ready{false};
std::atomic<bool> g_radio_tune_ready{false};
std::atomic<int>  g_pending_hp_tune_idx{-1};

void apply_phone_screen_on_game_thread(uintptr_t image);
void disable_gameplay_controls_on_game_thread(uintptr_t image);
void apply_pending_headphone_tune_on_game_thread(uintptr_t image);

struct WheelRankEntry {
    uintptr_t st_ptr = 0;
    int32_t rank = 0;
};
constexpr size_t kMaxWheelRanks = 256;
WheelRankEntry g_wheel_ranks[kMaxWheelRanks]{};
std::atomic<size_t> g_wheel_rank_count{0};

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

// ---- 1b. Radio Wheel Order Comparator Replacement ----
inline int station_visibility_tier(uintptr_t st_ptr) {
    if (!st_ptr) return 0;
    uintptr_t a = rq(st_ptr + ST_ASSET);
    if (!a) return 0;
    uint32_t flags = rd(a + 0x01);
    if ((flags & 0x0Cu) == 0x04u) return 1; // hidden / locked
    if ((flags & 0x30u) == 0x10u) return 2; // disabled / non-wheel
    return 0;
}

inline int32_t vanilla_sort_key(uintptr_t st_ptr) {
    if (!st_ptr) return 0;
    uintptr_t a = rq(st_ptr + ST_ASSET);
    if (!a) return 0;
    uint32_t flags = rd(a + 0x01);
    int32_t pos = static_cast<int32_t>(rd(a + AS_WHEEL_POS));
    if ((flags & 0x0Cu) == 0x04u) return pos + 100000;
    if ((flags & 0x30u) == 0x10u) return pos + 2000000;
    return pos;
}

inline int32_t lookup_visible_rank(uintptr_t st_ptr) {
    size_t n = g_wheel_rank_count.load(std::memory_order_acquire);
    for (size_t i = 0; i < n; ++i) {
        if (g_wheel_ranks[i].st_ptr == st_ptr) return g_wheel_ranks[i].rank;
    }
    // Any station added dynamically after install sorts cleanly after known stations by vanilla key
    return 100000 + vanilla_sort_key(st_ptr);
}

int __cdecl station_sort_cmp_hook(const uintptr_t* pa, const uintptr_t* pb) {
    uintptr_t sa = pa ? *pa : 0;
    uintptr_t sb = pb ? *pb : 0;
    if (sa == sb) return 0;

    int ta = station_visibility_tier(sa);
    int tb = station_visibility_tier(sb);
    if (ta != tb) return ta - tb;
    if (ta != 0) return vanilla_sort_key(sa) - vanilla_sort_key(sb);

    return lookup_visible_rank(sa) - lookup_visible_rank(sb);
}

std::string normalize_wheel_sort_name(const std::string& raw) {
    std::string s = to_lower_ascii(trim(raw));
    // Collapse whitespace for deterministic A-Z comparison
    std::string out;
    out.reserve(s.size());
    bool prev_ws = false;
    for (unsigned char c : s) {
        if (c <= ' ') {
            if (!out.empty() && !prev_ws) { out.push_back(' '); prev_ws = true; }
        } else {
            out.push_back(static_cast<char>(c));
            prev_ws = false;
        }
    }
    return out;
}

std::vector<TestWheelItem> build_ordered_wheel_list(const std::vector<TestWheelItem>& vanilla_in_order,
                                                    const std::vector<TestWheelItem>& custom_items,
                                                    WheelOrder mode) {
    std::vector<TestWheelItem> sorted_custom = custom_items;
    std::stable_sort(sorted_custom.begin(), sorted_custom.end(), [](const TestWheelItem& a, const TestWheelItem& b) {
        if (a.has_manual_order != b.has_manual_order) return a.has_manual_order;
        if (a.has_manual_order && a.manual_order != b.manual_order) return a.manual_order < b.manual_order;
        return normalize_wheel_sort_name(a.name) < normalize_wheel_sort_name(b.name);
    });

    std::vector<TestWheelItem> auto_custom;
    std::vector<TestWheelItem> manual_custom;
    for (const auto& c : sorted_custom) {
        if (c.has_manual_order) manual_custom.push_back(c);
        else auto_custom.push_back(c);
    }

    std::vector<TestWheelItem> result;
    result.reserve(vanilla_in_order.size() + custom_items.size());

    if (mode == WheelOrder::First) {
        result.insert(result.end(), auto_custom.begin(), auto_custom.end());
        result.insert(result.end(), vanilla_in_order.begin(), vanilla_in_order.end());
    } else if (mode == WheelOrder::Last || mode == WheelOrder::Default) {
        result.insert(result.end(), vanilla_in_order.begin(), vanilla_in_order.end());
        result.insert(result.end(), auto_custom.begin(), auto_custom.end());
    } else {
        // Alphabetical: preserve vanilla stations' native relative order and insert each custom
        // station right before the first vanilla station whose display name comes after it A->Z.
        result = vanilla_in_order;
        for (const auto& c : auto_custom) {
            std::string cname = normalize_wheel_sort_name(c.name);
            auto insert_it = result.end();
            for (auto it = result.begin(); it != result.end(); ++it) {
                if (it->is_custom) continue;
                std::string vname = normalize_wheel_sort_name(it->name);
                if (!vname.empty() && cname < vname) {
                    insert_it = it;
                    break;
                }
            }
            // Keep multiple custom stations inserted in the same gap sorted A->Z
            while (insert_it != result.end() && insert_it->is_custom &&
                   normalize_wheel_sort_name(insert_it->name) <= cname) {
                ++insert_it;
            }
            result.insert(insert_it, c);
        }
    }

    // Apply per-station `order = <1-based slot>` overrides cleanly on top
    for (const auto& m : manual_custom) {
        size_t pos = 0;
        if (m.manual_order <= 1) pos = 0;
        else pos = std::min<size_t>(static_cast<size_t>(m.manual_order - 1), result.size());
        result.insert(result.begin() + static_cast<std::ptrdiff_t>(pos), m);
    }
    return result;
}

std::string resolve_vanilla_station_name(uintptr_t tab, uint16_t tab_n,
                                         uintptr_t text_vt, uint32_t st_hash) {
    uint32_t name_key = 0;
    for (uint16_t i = 0; i < tab_n; ++i) {
        uintptr_t row = tab + static_cast<size_t>(i) * ROW_SIZE;
        if (rd(row) == st_hash) {
            name_key = rd(row + 4);
            break;
        }
    }
    if (!name_key || name_key == NO_TEXT_KEY) return {};
    uintptr_t fn_addr = g_orig_resolve.load(std::memory_order_acquire);
    if (!fn_addr) return {};
    using Fn = uintptr_t(__stdcall*)(uintptr_t, uint32_t, uintptr_t, uintptr_t);
    uint64_t ctx = 0;
    uintptr_t obj = reinterpret_cast<Fn>(fn_addr)(reinterpret_cast<uintptr_t>(&ctx), name_key, 0, 0);
    if (!obj || !mem_readable(obj, 16) || rq(obj) != text_vt) return {};
    uintptr_t str_ptr = rq(obj + 8);
    if (!str_ptr || !mem_readable(str_ptr, 1)) return {};
    std::string out;
    out.reserve(64);
    for (size_t k = 0; k < 127; ++k) {
        if (!mem_readable(str_ptr + k, 1)) break;
        char ch = static_cast<char>(rb(str_ptr + k));
        if (ch == '\0') break;
        out.push_back(ch);
    }
    return trim(std::move(out));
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

    if (key == kPhoneMusicLabelKey) {
        uint32_t model = g_model_name_key.load(std::memory_order_relaxed);
        if (out && model) {
            if (!orig(ctx, model, flag, out)) {
                uint64_t any = 0;
                orig(reinterpret_cast<uintptr_t>(&any), model, flag, out);
            }
        }
        return reinterpret_cast<uintptr_t>(&g_phone_label_obj);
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
    if (key == kPhoneMusicIconKey) {
        uintptr_t entry = g_phone_icon_entry.load(std::memory_order_acquire);
        if (entry && called_from_lookup(ret)) return static_cast<uint64_t>(entry);
    }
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
    if (g_phone_pic_hooks_ready.load(std::memory_order_acquire) &&
        fast_ptr_ok(static_cast<uintptr_t>(obj))) {
        uint64_t key = r64(static_cast<uintptr_t>(obj) + 8);
        if ((key == kPhoneScreenKeyA && g_phone_buf[0].registered.load(std::memory_order_acquire)) ||
            (key == kPhoneScreenKeyB && g_phone_buf[1].registered.load(std::memory_order_acquire))) {
            return 1;
        }
    }
    if (obj && called_from_loaded(ret)) {
        uint64_t key = r64(static_cast<uintptr_t>(obj) + 8);
        if (key == kPhoneMusicIconKey && g_phone_icon_entry.load(std::memory_order_acquire) != 0) {
            return 1;
        }
        uint64_t idx = key - kIconKeyBase;
        int n = g_station_count.load(std::memory_order_acquire);
        if (idx < static_cast<uint64_t>(n) && g_st[idx].icon_entry.load(std::memory_order_acquire) != 0) {
            return 1;
        }
    }
    using Fn = uint64_t(__stdcall*)(uint64_t, uint64_t);
    return reinterpret_cast<Fn>(g_orig_icon_loaded.load(std::memory_order_relaxed))(obj, a2);
}

void __stdcall pic_natural_size_hook(float* out_size, uint64_t key) {
    if (out_size && (key == kPhoneScreenKeyA || key == kPhoneScreenKeyB)) {
        int slot = (key == kPhoneScreenKeyA) ? 0 : 1;
        if (g_phone_buf[slot].registered.load(std::memory_order_acquire)) {
            out_size[0] = static_cast<float>(kPhoneScreenW);
            out_size[1] = static_cast<float>(kPhoneScreenH);
            return;
        }
    }
    using Fn = void(__stdcall*)(float*, uint64_t);
    reinterpret_cast<Fn>(g_orig_pic_size.load(std::memory_order_relaxed))(out_size, key);
}

void* __stdcall pic_asset_override_hook(void* context, void* data, uint64_t asset_key, void* place) {
    if (context && data && place && (asset_key == kPhoneScreenKeyA || asset_key == kPhoneScreenKeyB)) {
        int slot = (asset_key == kPhoneScreenKeyA) ? 0 : 1;
        if (g_phone_buf[slot].registered.load(std::memory_order_acquire)) {
            uintptr_t image = g_image.load(std::memory_order_relaxed);
            if (image && fast_ptr_ok(reinterpret_cast<uintptr_t>(context)) &&
                fast_ptr_ok(reinterpret_cast<uintptr_t>(data)) &&
                fast_ptr_ok(reinterpret_cast<uintptr_t>(place))) {
                void* renderer = nullptr;
                uint32_t flags = 0;
                alignas(16) float rect[4]{};
                std::memcpy(&renderer, static_cast<const uint8_t*>(context) + 0x18u, sizeof(renderer));
                std::memcpy(&flags, static_cast<const uint8_t*>(data) + 0x10u, sizeof(flags));
                std::memcpy(rect, place, sizeof(rect));
                if (renderer) {
                    using StoreLookupFn = void*(__stdcall*)(void*, uint32_t, uint64_t, uint32_t, const void*);
                    void* res = reinterpret_cast<StoreLookupFn>(image + FN_PIC_STORE_LOOKUP)(
                        renderer, flags, asset_key, g_phone_buf[slot].tex_hash, rect);
                    if (res) return res;
                }
            }
        }
    }
    using Fn = void*(__stdcall*)(void*, void*, uint64_t, void*);
    return reinterpret_cast<Fn>(g_orig_pic_override.load(std::memory_order_relaxed))(context, data, asset_key, place);
}

uint64_t __stdcall widget_set_visible_hook(uintptr_t widget, uint8_t on) {
    using Fn = uint64_t(__stdcall*)(uintptr_t, uint8_t);
    auto orig = reinterpret_cast<Fn>(g_orig_widget_vis.load(std::memory_order_relaxed));
    if (!widget) return orig(widget, on);
    if (g_hidden_rem_widget.load(std::memory_order_acquire) == widget) {
        g_hidden_rem_wanted.store(on ? 1u : 0u, std::memory_order_relaxed);
        return 0;
    }
    if (fast_ptr_ok(widget) && rb(widget + 0x154u) != on) {
        uint32_t idx = g_widget_ring_head.fetch_add(1, std::memory_order_relaxed) % kWidgetRingSize;
        g_widget_ring[idx].store(widget, std::memory_order_relaxed);
    }
    return orig(widget, on);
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

bool publish_phone_music_icon(uintptr_t image) {
    if (!g_phone_icon_pixels || g_phone_icon_entry.load(std::memory_order_relaxed) != 0) return true;
    uintptr_t d = image + G_TEX_DESCS + static_cast<size_t>(TEX_DESC_CLASS) * 0x38;
    if (rw(d + 8) != kIconDim || rw(d + 10) != kIconDim) return false;
    uintptr_t slots = rq(image + G_TEX_SLOTS);
    if (!slots) return false;
    uint32_t total_slots = rd(image + G_TEX_SLOT_N);
    uint32_t used_slots = rd(image + G_TEX_SLOT_USED);
    if (total_slots <= used_slots || (total_slots - used_slots) < kSlotMargin) return false;

    uintptr_t tex = create_icon_texture(image, g_phone_icon_pixels, kPhoneMusicIconKey);
    if (!tex) return false;
    uintptr_t view = rq(tex + 0x28);
    if (!view || !rq(view + 0x18)) return false;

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
    wd(s + 8, 1);
    wb(s + 0xC, 1);
    wb(s + 0xD, 1);
    wb(s + 0xE, 1);
    wb(s + 0xF, 0);

    g_phone_icon_tex = tex;
    g_phone_icon_slot = s;
    g_phone_icon_entry.store(entry_page, std::memory_order_release);
    Logger::write("phone: published native headphone icon (key 0x%016llX, slot 0x%x)",
                  static_cast<unsigned long long>(kPhoneMusicIconKey), slot_idx);
    return true;
}

// ---- 3b. Native GTA VI In-Game Phone App Tile & Launch Hooks ----
bool phone_read_vm_class_id(uint64_t obj, uint32_t& out_id) {
    if (obj < 0x10000ULL || !mem_readable(static_cast<uintptr_t>(obj), 8)) return false;
    uint64_t klass = r64(static_cast<uintptr_t>(obj)) & kPhoneVmPtrMask;
    if (klass < 0x10000ULL || !mem_readable(static_cast<uintptr_t>(klass + 0x18u), 4)) return false;
    out_id = rd(static_cast<uintptr_t>(klass + 0x18u));
    return true;
}

void phone_ui_lock(uintptr_t image, bool take) {
    using LockFn = void(__stdcall*)(void*);
    auto fn = reinterpret_cast<LockFn>(image + (take ? FN_HUD_LOCK : FN_HUD_UNLOCK));
    fn(reinterpret_cast<void*>(image + G_HUD_LOCK_OBJ));
}

uint64_t phone_resolve_home_locked(uintptr_t image) {
    uint64_t cached = g_phone_home.load(std::memory_order_acquire);
    if (!cached || !image) return 0;
    uintptr_t reg = image + G_PHONE_BINDING_TABLE;
    if (!mem_readable(reg, 16)) return cached;
    uint32_t groups = rd(reg);
    uintptr_t storage = rq(reg + 8);
    if (groups == 0 || groups > 4096 || (groups & (groups - 1)) != 0 || !storage) return cached;

    uint32_t h = kPhoneNameHome;
    h = (h ^ (h >> 16)) * 0x85EBCA6Bu;
    h = (h ^ (h >> 13)) * 0xC2B2AE35u;
    h ^= (h >> 16);
    for (uint32_t probe = 0; probe < groups; ++probe) {
        uint32_t idx = ((h >> 7) + probe) & (groups - 1);
        uintptr_t grp = storage + static_cast<size_t>(idx) * 0x190u;
        if (!mem_readable(grp, 0x190u)) break;
        bool has_empty = false;
        for (uint32_t slot = 0; slot < 16; ++slot) {
            uint8_t ctrl = rb(grp + slot);
            if (ctrl == 0x80u) has_empty = true;
            if (ctrl != static_cast<uint8_t>(h & 0x7Fu)) continue;
            uintptr_t ent = grp + 0x10u + static_cast<size_t>(slot) * 0x18u;
            if (rd(ent) != kPhoneNameHome) continue;
            uintptr_t binding = rq(ent + 8);
            if (!binding || !mem_readable(binding + 0x4C0u, 12)) return 0;
            uint32_t handle = rd(binding + 0x4C0u);
            uint32_t cid = rd(binding + 0x4C8u);
            if ((handle & 0x8000000Fu) != 0x80000002u || cid != kPhoneClassHome) return 0;
            using ResolveFn = void*(__stdcall*)(uint32_t);
            uint64_t obj = reinterpret_cast<uint64_t>(
                reinterpret_cast<ResolveFn>(image + FN_PHONE_RESOLVE_HANDLE)(handle));
            uint32_t live_cid = 0;
            if (obj && phone_read_vm_class_id(obj, live_cid) && live_cid == kPhoneClassHome) {
                uint64_t live = obj + 8u;
                g_phone_home.store(live, std::memory_order_release);
                return live;
            }
            return 0;
        }
        if (has_empty) break;
    }
    return cached;
}

uint64_t phone_resolve_home(uintptr_t image, bool holds_lock) {
    if (holds_lock) return phone_resolve_home_locked(image);
    phone_ui_lock(image, true);
    uint64_t h = phone_resolve_home_locked(image);
    phone_ui_lock(image, false);
    return h;
}

struct NativePhoneGrid {
    uint64_t list = 0;
    uint64_t storage = 0;
    uint32_t length = 0;
    uint32_t count = 0;
    uint32_t changes = 0;
    uint32_t room = 0;
    void* wrapper_class = nullptr;
    void* item_class = nullptr;
    uint64_t item = 0;
    uint64_t word = 0;
};

bool phone_read_grid(uint64_t home, NativePhoneGrid& g) {
    uint64_t goff = g_phone_grid_off.load(std::memory_order_acquire);
    if (!home || !mem_readable(static_cast<uintptr_t>(home + goff), 8)) return false;
    g.list = r64(static_cast<uintptr_t>(home + goff));
    if (g.list < 0x10000ULL || !mem_readable(static_cast<uintptr_t>(g.list), 0x18)) return false;
    g.storage = r64(static_cast<uintptr_t>(g.list + 0x08u));
    g.count   = rd(static_cast<uintptr_t>(g.list + 0x10u));
    g.changes = rd(static_cast<uintptr_t>(g.list + 0x14u));
    if (g.storage < 0x10000ULL || !mem_readable(static_cast<uintptr_t>(g.storage), 0x28)) return false;
    g.length = rd(static_cast<uintptr_t>(g.storage + 0x08u));
    g.room   = rd(static_cast<uintptr_t>(g.storage + 0x0Cu));
    if (g.count == 0 || g.room == 0 || g.count > g.room || g.room > 64) return false;

    for (uint32_t i = g.count; i > 0; --i) {
        uintptr_t slot_p = static_cast<uintptr_t>(g.storage + 0x28u + static_cast<uint64_t>(i - 1) * 8u);
        if (!mem_readable(slot_p, 8)) continue;
        uint64_t wrap = r64(slot_p);
        uint32_t wtype = 0;
        if (!phone_read_vm_class_id(wrap, wtype) || wtype != kPhoneClassWrapper) continue;
        uint64_t wcls = r64(static_cast<uintptr_t>(wrap)) & kPhoneVmPtrMask;
        if (!mem_readable(static_cast<uintptr_t>(wcls + 0x6Cu), 4)) continue;
        if ((rd(static_cast<uintptr_t>(wcls + 0x6Cu)) & 0x405Cu) != 0) continue;
        if (!mem_readable(static_cast<uintptr_t>(wrap + 0x08u), 16)) continue;
        uint64_t item = r64(static_cast<uintptr_t>(wrap + 0x08u));
        uint64_t word = r64(static_cast<uintptr_t>(wrap + 0x10u));
        uint32_t itype = 0;
        if (!phone_read_vm_class_id(item, itype) || itype != kPhoneClassGridItem) continue;
        if (!mem_readable(static_cast<uintptr_t>(item + 0x08u), 0x20)) continue;
        uint64_t icls = r64(static_cast<uintptr_t>(item)) & kPhoneVmPtrMask;
        uint64_t ikey = r64(static_cast<uintptr_t>(item + 0x08u + 0x08u));
        g.wrapper_class = reinterpret_cast<void*>(static_cast<uintptr_t>(wcls));
        g.item_class = reinterpret_cast<void*>(static_cast<uintptr_t>(icls));
        g.item = item;
        g.word = word;
        if (ikey != 0) return true;
    }
    return g.item != 0;
}

void phone_notify_field(uintptr_t image, uint64_t field, bool holds_lock) {
    using NotifyFn = void(__stdcall*)(void*);
    auto fn = reinterpret_cast<NotifyFn>(image + FN_PHONE_FIELD_IMPL);
    if (!holds_lock) phone_ui_lock(image, true);
    fn(reinterpret_cast<void*>(static_cast<uintptr_t>(field)));
    if (!holds_lock) phone_ui_lock(image, false);
}

void phone_restore_focus(uintptr_t image, uint64_t home, bool holds_lock) {
    if (!g_phone_focus_active.load(std::memory_order_acquire)) return;
    PhoneFocusState prev{};
    {
        std::lock_guard<std::mutex> lk(g_phone_mu);
        if (!g_phone_focus.active) return;
        prev = g_phone_focus;
        g_phone_focus.active = false;
        g_phone_focus_active.store(false, std::memory_order_release);
    }
    if (!home || !mem_readable(static_cast<uintptr_t>(home + 0x44u), 0x58)) return;
    if (rd(static_cast<uintptr_t>(home + 0x44u)) == kPhoneMusicLabelKey) {
        wd(static_cast<uintptr_t>(home + 0x44u), prev.prev_label);
        phone_notify_field(image, home + 0x44u, holds_lock);
    }
    if (rd(static_cast<uintptr_t>(home + 0x48u)) == kPhoneMusicLabelKey) {
        wd(static_cast<uintptr_t>(home + 0x48u), prev.prev_narr);
        phone_notify_field(image, home + 0x48u, holds_lock);
    }
    if (rb(static_cast<uintptr_t>(home + 0x90u)) == 1u) {
        wb(static_cast<uintptr_t>(home + 0x90u), prev.prev_vis);
        phone_notify_field(image, home + 0x90u, holds_lock);
    }
    if (rb(static_cast<uintptr_t>(home + 0x98u)) == 1u) {
        wb(static_cast<uintptr_t>(home + 0x98u), prev.prev_enabled);
        phone_notify_field(image, home + 0x98u, holds_lock);
    }
}

void phone_append_music_tile(uintptr_t image) {
    uint64_t home = phone_resolve_home(image, false);
    if (!home) return;
    NativePhoneGrid g{};
    if (!phone_read_grid(home, g) || g.count >= g.room) return;

    // Avoid duplicate tile if already present
    for (uint32_t i = 0; i < g.count; ++i) {
        uint64_t w = r64(static_cast<uintptr_t>(g.storage + 0x28u + static_cast<uint64_t>(i) * 8u));
        if (w < 0x10000ULL || !mem_readable(static_cast<uintptr_t>(w + 8), 8)) continue;
        uint64_t it = r64(static_cast<uintptr_t>(w + 8));
        if (it >= 0x10000ULL && mem_readable(static_cast<uintptr_t>(it + 8), 4) &&
            rd(static_cast<uintptr_t>(it + 8)) == kPhoneMusicAppId) {
            g_phone_tile_added.store(true, std::memory_order_release);
            return;
        }
    }

    // Use custom headphone icon if published, else fall back to Settings icon key
    uint64_t icon_key = (g_phone_icon_entry.load(std::memory_order_acquire) != 0)
        ? kPhoneMusicIconKey
        : 0x6FC7906F07CE87BAULL;
    const uint32_t slot_index = g.count;

    using NewFn = void(__stdcall*)(void**, void*);
    using StoreFn = void(__stdcall*)(void*, uint32_t, void*);
    using AppendFn = void(__stdcall*)(void*);
    auto fn_new   = reinterpret_cast<NewFn>(image + FN_PHONE_NEW_OBJ);
    auto fn_store = reinterpret_cast<StoreFn>(image + FN_PHONE_ARRAY_STORE);

    void* wrapper = nullptr;
    fn_new(&wrapper, g.wrapper_class);
    if (!wrapper) return;

    home = phone_resolve_home(image, false);
    if (!home || !phone_read_grid(home, g) || slot_index != g.count || g.count >= g.room) return;
    fn_store(reinterpret_cast<void*>(static_cast<uintptr_t>(g.storage)), slot_index, wrapper);
    wd(static_cast<uintptr_t>(g.storage + 0x08u), std::max(g.length, slot_index + 1u));

    void* item = nullptr;
    fn_new(&item, g.item_class);
    if (!item) return;

    home = phone_resolve_home(image, false);
    if (!home || !phone_read_grid(home, g) || slot_index != g.count || g.count >= g.room) return;

    uint64_t live_wrap = r64(static_cast<uintptr_t>(g.storage + 0x28u + static_cast<uint64_t>(slot_index) * 8u));
    if (live_wrap < 0x10000ULL) return;
    uint64_t live_item = reinterpret_cast<uint64_t>(item);

    // Clone template tile fields and stamp our Music app ID, label, and headphone icon
    uint8_t* dst = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(live_item + 8u));
    std::memcpy(dst, reinterpret_cast<const void*>(static_cast<uintptr_t>(g.item + 8u)), 0x20u);
    wd(reinterpret_cast<uintptr_t>(dst + 0x00u), kPhoneMusicAppId);
    wd(reinterpret_cast<uintptr_t>(dst + 0x04u), kPhoneMusicLabelKey);
    w64(reinterpret_cast<uintptr_t>(dst + 0x08u), icon_key);
    dst[0x10u] = 0u; // no notification dot
    dst[0x11u] = 1u; // enabled
    dst[0x12u] = 0u; // no pulse

    w64(static_cast<uintptr_t>(live_wrap + 0x08u), live_item);
    w64(static_cast<uintptr_t>(live_wrap + 0x10u), g.word);

    uint64_t fbase = reinterpret_cast<uint64_t>(dst);
    phone_notify_field(image, fbase + 0x00u, false);
    phone_notify_field(image, fbase + 0x08u, false);
    phone_notify_field(image, fbase + 0x10u, false);
    phone_notify_field(image, fbase + 0x04u, false);

    // Re-read after notifies (GC safe) before committing count
    home = phone_resolve_home(image, false);
    NativePhoneGrid fresh{};
    if (!home || !phone_read_grid(home, fresh) || fresh.count != slot_index) return;
    uint32_t new_count = fresh.count + 1u;
    wd(static_cast<uintptr_t>(fresh.storage + 0x08u), std::max(fresh.length, new_count));
    wd(static_cast<uintptr_t>(fresh.list + 0x10u), new_count);
    wd(static_cast<uintptr_t>(fresh.list + 0x14u), fresh.changes + 1u);

    uint64_t goff = g_phone_grid_off.load(std::memory_order_acquire);
    phone_ui_lock(image, true);
    reinterpret_cast<AppendFn>(image + FN_PHONE_APPENDED_IMPL)(
        reinterpret_cast<void*>(static_cast<uintptr_t>(home + goff)));
    phone_ui_lock(image, false);

    g_phone_tile_added.store(true, std::memory_order_release);
    Logger::write("phone: added native 'Music' app tile at slot %u (icon 0x%016llX)",
                  slot_index, static_cast<unsigned long long>(icon_key));
}

void __stdcall phone_reg_hook(void* cell, void* unk) {
    using Fn = void(__stdcall*)(void*, void*);
    reinterpret_cast<Fn>(g_orig_phone_reg.load(std::memory_order_relaxed))(cell, unk);
    if (!fast_ptr_ok(reinterpret_cast<uintptr_t>(cell))) return;
    uint64_t* args = *reinterpret_cast<uint64_t**>(cell);
    if (!fast_ptr_ok(reinterpret_cast<uintptr_t>(args))) return;
    if (static_cast<uint32_t>(args[0]) != kPhoneNameHome) return;
    uint64_t obj = args[1];
    uint32_t cid = 0;
    if (phone_read_vm_class_id(obj, cid) && cid == kPhoneClassHome) {
        g_phone_home.store(obj + 8u, std::memory_order_release);
        g_phone_tile_added.store(false, std::memory_order_release);
        g_phone_focus_active.store(false, std::memory_order_release);
        std::lock_guard<std::mutex> lk(g_phone_mu);
        g_phone_focus = {};
    }
}

void __stdcall phone_unreg_hook(void* cell, void* unk) {
    using Fn = void(__stdcall*)(void*, void*);
    reinterpret_cast<Fn>(g_orig_phone_unreg.load(std::memory_order_relaxed))(cell, unk);
    uint64_t cur = g_phone_home.load(std::memory_order_acquire);
    if (!cur) return;
    if (!fast_ptr_ok(reinterpret_cast<uintptr_t>(cell))) return;
    uint64_t* args = *reinterpret_cast<uint64_t**>(cell);
    if (!fast_ptr_ok(reinterpret_cast<uintptr_t>(args))) return;
    uint64_t obj = args[0];
    if (obj != cur - 8u) {
        if (!fast_ptr_ok(static_cast<uintptr_t>(obj))) return;
        uint64_t klass = r64(static_cast<uintptr_t>(obj)) & kPhoneVmPtrMask;
        if (!fast_ptr_ok(static_cast<uintptr_t>(klass)) || rd(static_cast<uintptr_t>(klass + 0x18u)) != kPhoneClassHome) return;
    }
    g_phone_home.store(0, std::memory_order_release);
    g_phone_fill_active.store(false, std::memory_order_release);
    g_phone_tile_added.store(false, std::memory_order_release);
    g_phone_focus_active.store(false, std::memory_order_release);
    g_phone_screen_active.store(false, std::memory_order_release);
    g_phone_wanted_wallpaper.store(0, std::memory_order_release);
    g_phone_screen_dirty.store(false, std::memory_order_release);
    g_hidden_rem_widget.store(0, std::memory_order_release);
    g_cached_rem_widget = 0;
    {
        std::lock_guard<std::mutex> lk(g_phone_mu);
        g_phone_focus = {};
    }
    {
        std::lock_guard<std::mutex> slk(g_phone_screen_mu);
        g_phone_pending_active = false;
        std::vector<uint8_t>().swap(g_phone_pending_rgba);
        std::vector<uint8_t>().swap(g_phone_work_rgba);
        g_phone_saved_valid = false;
    }
}

void __stdcall phone_field_hook(void* cell, void* unk) {
    using Fn = void(__stdcall*)(void*, void*);
    reinterpret_cast<Fn>(g_orig_phone_field.load(std::memory_order_relaxed))(cell, unk);
    if (!g_phone_screen_active.load(std::memory_order_acquire)) return;
    if (!fast_ptr_ok(reinterpret_cast<uintptr_t>(cell))) return;
    uint64_t* args = *reinterpret_cast<uint64_t**>(cell);
    if (!fast_ptr_ok(reinterpret_cast<uintptr_t>(args))) return;
    uint64_t field = args[0];
    uint64_t home = g_phone_home.load(std::memory_order_acquire);
    uint64_t wanted = g_phone_wanted_wallpaper.load(std::memory_order_acquire);
    if (!home || !wanted || field != home + 0x50u) return;
    if (!fast_ptr_ok(static_cast<uintptr_t>(field))) return;
    if (r64(static_cast<uintptr_t>(field)) == wanted) return;
    uintptr_t image = g_image.load(std::memory_order_relaxed);
    if (!image) return;
    w64(static_cast<uintptr_t>(field), wanted);
    phone_notify_field(image, field, false);
}

void __stdcall phone_cleared_hook(void* cell, void* unk) {
    using Fn = void(__stdcall*)(void*, void*);
    reinterpret_cast<Fn>(g_orig_phone_cleared.load(std::memory_order_relaxed))(cell, unk);
    uint64_t cached = g_phone_home.load(std::memory_order_acquire);
    if (!cached) return;
    if (!fast_ptr_ok(reinterpret_cast<uintptr_t>(cell))) return;
    uint64_t* args = *reinterpret_cast<uint64_t**>(cell);
    if (!fast_ptr_ok(reinterpret_cast<uintptr_t>(args))) return;
    uint64_t field = args[0];
    // Ultra-fast rejection before taking HUD lock: only match home's grid fields (+0x28 / +0x30)
    if (field != cached + 0x28u && field != cached + 0x30u) return;
    uintptr_t image = g_image.load(std::memory_order_relaxed);
    if (!image) return;
    uint64_t home = phone_resolve_home(image, false);
    if (!home) return;
    if (field == home + 0x28u || field == home + 0x30u) {
        g_phone_grid_off.store(field - home, std::memory_order_release);
        g_phone_fill_active.store(true, std::memory_order_release);
        g_phone_tile_added.store(false, std::memory_order_release);
        phone_restore_focus(image, home, false);
    }
}

void __stdcall phone_text_hook(void* cell, void* unk) {
    using Fn = void(__stdcall*)(void*, void*);
    reinterpret_cast<Fn>(g_orig_phone_text.load(std::memory_order_relaxed))(cell, unk);
    if (!g_phone_fill_active.load(std::memory_order_acquire)) return;
    if (!fast_ptr_ok(reinterpret_cast<uintptr_t>(cell))) return;
    uint64_t* args = *reinterpret_cast<uint64_t**>(cell);
    if (!fast_ptr_ok(reinterpret_cast<uintptr_t>(args))) return;

    bool is_card = false;
    for (int i = 0; i < 3; ++i) {
        uint32_t h = static_cast<uint32_t>(args[i]);
        if (h == 0xCC808DDDu || h == 0xB779D600u || h == 0xA7853678u) { is_card = true; break; }
    }
    if (!is_card) return;

    g_phone_fill_active.store(false, std::memory_order_release);
    uintptr_t image = g_image.load(std::memory_order_relaxed);
    if (image) {
        phone_append_music_tile(image);
    }
}

uint8_t __stdcall phone_event_peek_hook(uint32_t channel, void* ev_ptr) {
    using Fn = uint8_t(__stdcall*)(uint32_t, void*);
    uint8_t present = reinterpret_cast<Fn>(g_orig_phone_event.load(std::memory_order_relaxed))(channel, ev_ptr);
    if (channel != HUD_CELLPHONE) return present;

    // Apply any staged 3D phone Music screen upload/hide/restore right here on GTA VI's real
    // script/UI thread (which has valid title thread TLS and already holds G_HUD_LOCK_OBJ).
    if (g_phone_screen_dirty.load(std::memory_order_acquire)) {
        uintptr_t image = g_image.load(std::memory_order_relaxed);
        if (image) apply_phone_screen_on_game_thread(image);
    }
    if (g_pending_hp_tune_idx.load(std::memory_order_acquire) >= 0) {
        uintptr_t image = g_image.load(std::memory_order_relaxed);
        if (image) apply_pending_headphone_tune_on_game_thread(image);
    }

    const bool screen_on = g_phone_screen_active.load(std::memory_order_acquire);
    if (screen_on) {
        uintptr_t image = g_image.load(std::memory_order_relaxed);
        if (image) disable_gameplay_controls_on_game_thread(image);
    }
    if (!present || !ev_ptr) {
        if (!present) {
            // Always clear accept/back dedup pointers when the event queue drains so an immediate
            // reopen on the same event slot is never dropped as a duplicate.
            if (g_phone_focus.last_accept_rec != nullptr || g_phone_focus.last_back_rec != nullptr) {
                std::lock_guard<std::mutex> lk(g_phone_mu);
                g_phone_focus.last_accept_rec = nullptr;
                g_phone_focus.last_accept_idx = 0xFFFFFFFFu;
                g_phone_focus.last_back_rec = nullptr;
                g_phone_focus.last_back_idx = 0xFFFFFFFFu;
            }
        }
        return present;
    }
    if (!screen_on && !g_phone_tile_added.load(std::memory_order_acquire)) return present;
    if (!fast_ptr_ok(reinterpret_cast<uintptr_t>(ev_ptr))) return present;

    uint32_t ev[3]{};
    std::memcpy(ev, ev_ptr, sizeof(ev));
    uint32_t type = ev[0];
    uint32_t idx  = ev[1];
    uint32_t param = ev[2];
    if (type == 0) return present;

    // While our native 3D Music screen is open on the phone glass, intercept Back and swallow
    // hidden home-grid focus/accept events so the phone stays open on our app.
    if (screen_on) {
        if (param == 0xDE4D21CBu) {
            bool emit_back = false;
            {
                std::lock_guard<std::mutex> lk(g_phone_mu);
                bool dup = (g_phone_focus.last_back_rec == ev_ptr && g_phone_focus.last_back_idx == idx);
                if (!dup) {
                    g_phone_focus.last_back_rec = ev_ptr;
                    g_phone_focus.last_back_idx = idx;
                    emit_back = true;
                }
            }
            if (emit_back) {
                g_phone_back_presses.fetch_add(1, std::memory_order_release);
            }
            uint32_t zero = 0;
            std::memcpy(ev_ptr, &zero, sizeof(zero));
            return present;
        }
        if (type == 0x984750E7u || type == 0xDA4D50F6u || type == 0xB841988Cu) {
            uint32_t zero = 0;
            std::memcpy(ev_ptr, &zero, sizeof(zero));
            return present;
        }
        return present;
    }

    // Fast path: only resolve home when an event can actually affect our Music tile focus or launch.
    // Also check Accept (0xB841988C / 0xE15DE0A1) even if focus_now was cleared during a recent close,
    // because GTA VI keeps the cursor on our Music tile without re-emitting Focus Gained.
    const bool focus_now = g_phone_focus_active.load(std::memory_order_acquire);
    const bool is_accept = (type == 0xB841988Cu && param == 0xE15DE0A1u);
    const bool relevant = focus_now || is_accept || (type == 0x984750E7u && param == kPhoneMusicAppId);
    if (!relevant) return present;

    uintptr_t image = g_image.load(std::memory_order_relaxed);
    uint64_t home = phone_resolve_home(image, true);
    if (!home) return present;

    if (!fast_ptr_ok(static_cast<uintptr_t>(home + 0x40u)) ||
        rb(static_cast<uintptr_t>(home + 0x40u)) != 1u ||
        param == 0xDE4D21CBu) {
        phone_restore_focus(image, home, true);
        return present;
    }

    // Launch (Accept / Enter / Controller A) while our Music tile is focused!
    if (is_accept) {
        const bool label_is_music = mem_readable(static_cast<uintptr_t>(home + 0x44u), 0x50) &&
                                    rd(static_cast<uintptr_t>(home + 0x44u)) == kPhoneMusicLabelKey &&
                                    rb(static_cast<uintptr_t>(home + 0x90u)) == 1u;
        bool launch = false;
        {
            std::lock_guard<std::mutex> lk(g_phone_mu);
            if (!g_phone_focus.active && label_is_music) {
                g_phone_focus.active = true;
                g_phone_focus_active.store(true, std::memory_order_release);
            }
            if (g_phone_focus.active) {
                bool dup = (g_phone_focus.last_accept_rec == ev_ptr && g_phone_focus.last_accept_idx == idx);
                if (!dup) {
                    g_phone_focus.last_accept_rec = ev_ptr;
                    g_phone_focus.last_accept_idx = idx;
                    launch = true;
                }
                uint32_t zero = 0;
                std::memcpy(ev_ptr, &zero, sizeof(zero));
            }
        }
        if (launch) {
            g_phone_music_launches.fetch_add(1, std::memory_order_release);
            Logger::write("phone: launched native 'Music' app from in-game phone!");
        }
        return present;
    }

    // Focus Lost on our tile
    if (type == 0xDA4D50F6u) {
        if (param == kPhoneMusicAppId) {
            phone_restore_focus(image, home, true);
        }
        return present;
    }

    // Focus Gained
    if (type == 0x984750E7u) {
        if (param != kPhoneMusicAppId) {
            phone_restore_focus(image, home, true);
            return present;
        }
        if (!mem_readable(static_cast<uintptr_t>(home + 0x44u), 0x58)) return present;
        {
            std::lock_guard<std::mutex> lk(g_phone_mu);
            if (!g_phone_focus.active) {
                g_phone_focus.prev_label   = rd(static_cast<uintptr_t>(home + 0x44u));
                g_phone_focus.prev_narr    = rd(static_cast<uintptr_t>(home + 0x48u));
                g_phone_focus.prev_vis     = rb(static_cast<uintptr_t>(home + 0x90u));
                g_phone_focus.prev_enabled = rb(static_cast<uintptr_t>(home + 0x98u));
            }
            g_phone_focus.active = true;
            g_phone_focus.slot = idx;
            g_phone_focus_active.store(true, std::memory_order_release);
        }
        wd(static_cast<uintptr_t>(home + 0x44u), kPhoneMusicLabelKey);
        wd(static_cast<uintptr_t>(home + 0x48u), kPhoneMusicLabelKey);
        wb(static_cast<uintptr_t>(home + 0x90u), 1u);
        wb(static_cast<uintptr_t>(home + 0x98u), 1u);
        phone_notify_field(image, home + 0x44u, true);
        phone_notify_field(image, home + 0x48u, true);
        phone_notify_field(image, home + 0x90u, true);
        phone_notify_field(image, home + 0x98u, true);
        uint32_t zero = 0;
        std::memcpy(ev_ptr, &zero, sizeof(zero));
    }
    return present;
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
uintptr_t clone_station_from_template(uintptr_t r, uintptr_t tpl, uint32_t new_hash,
                                      int32_t wheel_pos, int idx) {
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

    // Configure cloned asset: unique hash, wheel position, no tracks, no mono/left-only submix effect
    wd(page + AS_OFF + AS_HASH, new_hash);
    wd(page + AS_OFF + AS_WHEEL_POS, static_cast<uint32_t>(wheel_pos));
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

bool install_all(uintptr_t image,
                 const std::vector<StationInit>& stations,
                 StereoRingBuffer<>* ring,
                 WheelOrder wheel_order) {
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

    // 5. Capture vanilla station order & display names before cloning, compute wheel ranks, and clone
    uint32_t orig_total = station_count(r);
    uint32_t orig_wheel = wheel_count(r);
    int32_t min_vanilla_pos = 100000;
    int32_t max_vanilla_pos = -100000;
    std::vector<TestWheelItem> vanilla_visible;
    std::vector<uintptr_t> vanilla_other;
    vanilla_visible.reserve(orig_wheel);

    for (uint32_t i = 0; i < orig_total && i < 254; ++i) {
        uintptr_t s = station_at(r, i);
        if (!s) continue;
        if (i < orig_wheel && station_visibility_tier(s) == 0) {
            int32_t vp = vanilla_sort_key(s);
            min_vanilla_pos = std::min(min_vanilla_pos, vp);
            max_vanilla_pos = std::max(max_vanilla_pos, vp);
            TestWheelItem item;
            item.ptr = s;
            item.is_custom = false;
            if (wheel_order == WheelOrder::Alphabetical) {
                item.name = resolve_vanilla_station_name(tab, tab_n, text_vt, station_hash(s));
            }
            vanilla_visible.push_back(std::move(item));
        } else {
            vanilla_other.push_back(s);
        }
    }
    if (min_vanilla_pos > max_vanilla_pos) {
        min_vanilla_pos = 0;
        max_vanilla_pos = 0;
    }

    int32_t tpl_wheel_pos = vanilla_sort_key(tpl);
    int added = 0;
    std::vector<TestWheelItem> custom_items;
    custom_items.reserve(count);

    for (int i = 0; i < count; ++i) {
        int32_t fallback_pos = tpl_wheel_pos;
        if (wheel_order == WheelOrder::First) {
            fallback_pos = min_vanilla_pos - count + i;
        } else if (wheel_order == WheelOrder::Last) {
            fallback_pos = std::min<int32_t>(89000, max_vanilla_pos + 1 + i);
        }

        uintptr_t existing = 0;
        if (find_station_in_game(r, g_st[i].hash, nullptr, &existing)) {
            g_st[i].clone = existing;
            ++added;
        } else {
            uintptr_t clone = clone_station_from_template(r, tpl, g_st[i].hash, fallback_pos, i);
            if (!clone) break;
            g_st[i].clone = clone;
            ++added;
            Logger::write("engine: added station[%d] '%s' (hash 0x%08X, clone 0x%llX)",
                          i, g_st[i].name_buf, g_st[i].hash, static_cast<unsigned long long>(clone));
        }

        TestWheelItem ci;
        ci.ptr = g_st[i].clone;
        ci.name = stations[i].display_name;
        ci.is_custom = true;
        ci.has_manual_order = stations[i].has_manual_order;
        ci.manual_order = stations[i].manual_order;
        custom_items.push_back(std::move(ci));
    }

    // Install wheel sort comparator hook when custom wheel ordering or manual order is active
    bool any_manual_order = false;
    for (const auto& ci : custom_items) {
        if (ci.has_manual_order) { any_manual_order = true; break; }
    }
    if (added > 0 && (wheel_order != WheelOrder::Default || any_manual_order)) {
        auto ordered = build_ordered_wheel_list(vanilla_visible, custom_items, wheel_order);
        size_t rc = 0;
        for (size_t i = 0; i < ordered.size() && rc < kMaxWheelRanks; ++i) {
            g_wheel_ranks[rc++] = { ordered[i].ptr, static_cast<int32_t>((i + 1) * 10) };
        }
        // Keep non-visible vanilla stations ranked after visible ones if they ever unlock later
        for (size_t i = 0; i < vanilla_other.size() && rc < kMaxWheelRanks; ++i) {
            g_wheel_ranks[rc++] = { vanilla_other[i], 50000 + static_cast<int32_t>(i) };
        }
        g_wheel_rank_count.store(rc, std::memory_order_release);

        std::string serr;
        if (hook::install_replace(cursor, image + FN_STATION_SORT_CMP,
                                  STATION_SORT_CMP_LEN, STATION_SORT_CMP_SHA256,
                                  reinterpret_cast<uintptr_t>(&station_sort_cmp_hook),
                                  g_patches, serr)) {
            const char* mode_str = (wheel_order == WheelOrder::Alphabetical) ? "alphabetical"
                                 : (wheel_order == WheelOrder::First) ? "first"
                                 : (wheel_order == WheelOrder::Last) ? "last" : "default";
            Logger::write("engine: installed radio wheel order hook (mode=%s, %zu ranked stations)",
                          mode_str, rc);
        } else {
            Logger::write("engine: wheel order hook skipped (%s); using asset wheel_pos fallback",
                          serr.c_str());
        }
    }

    // Prepare native phone "Music" label and 256x256 Headphone app icon pixels
    g_phone_label_obj = { text_vt, reinterpret_cast<uintptr_t>(g_phone_label_buf) };
    if (!g_phone_icon_pixels) {
        auto hp_px = generate_headphone_icon_256();
        if (hp_px.size() == kIconBytes) {
            g_phone_icon_pixels = reinterpret_cast<uintptr_t>(
                VirtualAlloc(nullptr, 0x40000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
            if (g_phone_icon_pixels) {
                std::memcpy(reinterpret_cast<void*>(g_phone_icon_pixels), hp_px.data(), kIconBytes);
            }
        }
    }

    // Install native in-game phone home grid & launch hooks (non-fatal if build differs)
    {
        std::string perr;
        bool p_ok =
            hook::install_detour(cursor, image + FN_PHONE_REG_OBJ, PRO_PHONE_REG, sizeof(PRO_PHONE_REG),
                                 reinterpret_cast<uintptr_t>(&phone_reg_hook), false, g_orig_phone_reg, g_patches, perr) &&
            hook::install_detour(cursor, image + FN_PHONE_UNREG_OBJ, PRO_PHONE_UNREG, sizeof(PRO_PHONE_UNREG),
                                 reinterpret_cast<uintptr_t>(&phone_unreg_hook), false, g_orig_phone_unreg, g_patches, perr) &&
            hook::install_detour(cursor, image + FN_PHONE_NOTIFY_CLEARED, PRO_PHONE_CLEARED, sizeof(PRO_PHONE_CLEARED),
                                 reinterpret_cast<uintptr_t>(&phone_cleared_hook), false, g_orig_phone_cleared, g_patches, perr) &&
            hook::install_detour(cursor, image + FN_PHONE_CREATE_TEXT, PRO_PHONE_TEXT, sizeof(PRO_PHONE_TEXT),
                                 reinterpret_cast<uintptr_t>(&phone_text_hook), false, g_orig_phone_text, g_patches, perr) &&
            hook::install_detour(cursor, image + FN_PHONE_EVENT_PEEK, PRO_PHONE_EVENT_PEEK, sizeof(PRO_PHONE_EVENT_PEEK),
                                 reinterpret_cast<uintptr_t>(&phone_event_peek_hook), false, g_orig_phone_event, g_patches, perr);
        g_phone_hooks_ready.store(p_ok, std::memory_order_release);
        Logger::write("engine: native in-game phone 'Music' app hooks %s%s",
                      p_ok ? "installed" : "skipped: ", p_ok ? "" : perr.c_str());

        if (p_ok) {
            std::string pic_err;
            bool pic_ok =
                hook::install_detour(cursor, image + FN_PIC_ASSET_OVERRIDE, PRO_PIC_ASSET_OVERRIDE, sizeof(PRO_PIC_ASSET_OVERRIDE),
                                     reinterpret_cast<uintptr_t>(&pic_asset_override_hook), false, g_orig_pic_override, g_patches, pic_err) &&
                hook::install_detour(cursor, image + FN_PIC_NATURAL_SIZE, PRO_PIC_NATURAL_SIZE, sizeof(PRO_PIC_NATURAL_SIZE),
                                     reinterpret_cast<uintptr_t>(&pic_natural_size_hook), false, g_orig_pic_size, g_patches, pic_err) &&
                hook::install_detour(cursor, image + FN_PHONE_NOTIFY_FIELD, PRO_PHONE_NOTIFY_FIELD, sizeof(PRO_PHONE_NOTIFY_FIELD),
                                     reinterpret_cast<uintptr_t>(&phone_field_hook), false, g_orig_phone_field, g_patches, pic_err);
            g_phone_pic_hooks_ready.store(pic_ok && g_icon_hooks_in, std::memory_order_release);
            Logger::write("engine: native 3D phone screen override hooks %s%s",
                          (pic_ok && g_icon_hooks_in) ? "installed" : "skipped: ",
                          (pic_ok && g_icon_hooks_in) ? "" : (pic_err.empty() ? "icon hook missing" : pic_err.c_str()));

            std::string werr;
            if (hook::install_detour(cursor, image + FN_WIDGET_SET_VISIBLE, PRO_WIDGET_SET_VISIBLE, sizeof(PRO_WIDGET_SET_VISIBLE),
                                     reinterpret_cast<uintptr_t>(&widget_set_visible_hook), false, g_orig_widget_vis, g_patches, werr)) {
                Logger::write("engine: widget SetVisible hook installed (for clean Reminders hide)");
            } else {
                Logger::write("engine: widget SetVisible hook skipped: %s", werr.c_str());
            }

            if (mem_readable(image + FN_PAD_DISABLE_CONTROL_IMPL, sizeof(PRO_PAD_DISABLE_CONTROL)) &&
                std::memcmp(reinterpret_cast<const void*>(image + FN_PAD_DISABLE_CONTROL_IMPL),
                            PRO_PAD_DISABLE_CONTROL, sizeof(PRO_PAD_DISABLE_CONTROL)) == 0) {
                g_pad_disable_ready.store(true, std::memory_order_release);
                Logger::write("engine: native PAD control suppression ready (0x%llX)",
                              static_cast<unsigned long long>(FN_PAD_DISABLE_CONTROL_IMPL));
            }
            if (mem_readable(image + FN_RADIO_TUNE_INIT, sizeof(PRO_RADIO_TUNE_INIT)) &&
                mem_readable(image + FN_EMITTER_TUNE, sizeof(PRO_EMITTER_TUNE)) &&
                std::memcmp(reinterpret_cast<const void*>(image + FN_RADIO_TUNE_INIT),
                            PRO_RADIO_TUNE_INIT, sizeof(PRO_RADIO_TUNE_INIT)) == 0 &&
                std::memcmp(reinterpret_cast<const void*>(image + FN_EMITTER_TUNE),
                            PRO_EMITTER_TUNE, sizeof(PRO_EMITTER_TUNE)) == 0) {
                g_radio_tune_ready.store(true, std::memory_order_release);
                Logger::write("engine: native on-foot headphone radio tuner ready (0x%llX)",
                              static_cast<unsigned long long>(FN_EMITTER_TUNE));
            }
        }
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
        if (g_phone_icon_entry.load(std::memory_order_relaxed) == 0) {
            if (!publish_phone_music_icon(image)) all_done = false;
        }
        if (published_now > 0) {
            uintptr_t r = radio_object(image);
            if (r) set_changed(r);
            g_last_art_create_ms = GetTickCount64(); // let base icons render first before creating covers
        }
        if (all_done) g_icons_all_published = true;
        return;
    }

    if (g_phone_icon_entry.load(std::memory_order_relaxed) == 0) {
        publish_phone_music_icon(image);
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

    // If the player is inside a vehicle with a valid radio emitter, OR on foot with a headphone
    // radio emitter (even OFF or tuned to a vanilla station), return -1 immediately so stale mixer
    // ticks never ghost a custom station after turning the radio off.
    if ((rq(r + O_PLAYER_VEH) != 0 && player_veh_emitter(image, r) != 0) ||
        player_headphone_emitter(image, r) != 0) {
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

struct HudCompCacheEntry {
    uintptr_t mgr = 0;
    uintptr_t entries = 0;
    uint16_t  count = 0;
    uint32_t  hash = 0;
    uintptr_t obj = 0;
};
constexpr size_t kHudCacheSlots = 4;
HudCompCacheEntry g_hud_cache[kHudCacheSlots]{};

bool hud_component_shown(uintptr_t image, uint32_t component_hash, uint32_t* out_page_hash = nullptr) {
    if (out_page_hash) *out_page_hash = 0;
    if (!image) return false;
    uintptr_t mgr = rq(image + G_HUD_MANAGER);
    if (!fast_ptr_ok(mgr)) return false;
    uintptr_t entries = rq(mgr + 0x20);
    uint16_t count = rw(mgr + 0x28);
    if (!fast_ptr_ok(entries) || count == 0 || count > 4096) return false;

    // Fast path: reuse cached HUD component pointer while entries/count haven't reallocated
    // (eliminates ~570 VirtualQuery kernel syscalls/sec from control_loop!)
    uintptr_t obj = 0;
    for (size_t i = 0; i < kHudCacheSlots; ++i) {
        if (g_hud_cache[i].hash == component_hash &&
            g_hud_cache[i].mgr == mgr &&
            g_hud_cache[i].entries == entries &&
            g_hud_cache[i].count == count &&
            g_hud_cache[i].obj != 0) {
            obj = g_hud_cache[i].obj;
            break;
        }
    }

    if (!obj) {
        if (!mem_readable(mgr, 0x30) || !mem_readable(entries, static_cast<size_t>(count) * 16)) return false;
        uint32_t lo = 0, hi = count;
        while (lo < hi) {
            uint32_t mid = lo + (hi - lo) / 2;
            uintptr_t e = entries + static_cast<size_t>(mid) * 16;
            uint32_t name = rd(e);
            if (name < component_hash) { lo = mid + 1; continue; }
            if (name > component_hash) { hi = mid; continue; }

            uintptr_t cand = rq(e + 8);
            if (!cand || !mem_readable(cand, 0x40)) return false;
            uintptr_t vt = rq(cand);
            if (!vt || !mem_readable(vt + 0x28, 8)) return false;
            if (rq(vt + 0x28) != image + FN_HUD_STATE_METHOD) return false;
            obj = cand;
            // Store in cache slot
            size_t slot = component_hash % kHudCacheSlots;
            for (size_t i = 0; i < kHudCacheSlots; ++i) {
                if (g_hud_cache[i].hash == component_hash || g_hud_cache[i].hash == 0) { slot = i; break; }
            }
            g_hud_cache[slot] = {mgr, entries, count, component_hash, obj};
            break;
        }
        if (!obj) return false;
    }

    uint32_t flags = rd(obj + 0x34);
    uint16_t suppressed = rw(obj + 0x38);
    uint8_t state = rb(obj + 0x3A);
    bool hidden = (flags & 3u) == 1u;
    bool shown = (state == 2 && suppressed == 0 && !hidden);

    if (shown && out_page_hash) {
        uint32_t page_hash = rd(obj + 0x30);
        uintptr_t stack = rq(obj + 0x20);
        if (fast_ptr_ok(stack)) {
            uint32_t scnt = rd(stack + 0x04);
            if (scnt > 0 && scnt < 256) {
                uintptr_t arr = rq(stack + 0x08);
                if (fast_ptr_ok(arr)) {
                    uintptr_t top = rq(arr + static_cast<size_t>(scnt - 1) * 8ULL);
                    if (fast_ptr_ok(top)) {
                        page_hash = rd(top + 0x08);
                    }
                }
            }
        }
        *out_page_hash = page_hash;
    }

    if (rq(mgr + 0x20) != entries || rw(mgr + 0x28) != count) return false;
    return shown;
}

} // namespace

bool is_pause_menu_open(uintptr_t image) {
    return hud_component_shown(image, HUD_PAUSE_MENU);
}

bool is_phone_open(uintptr_t image) {
    if (hud_component_shown(image, HUD_PAUSE_MENU)) return false;
    return hud_component_shown(image, HUD_CELLPHONE);
}

bool is_player_in_vehicle(uintptr_t image) {
    uintptr_t r = radio_object(image);
    if (!r) return false;
    return rq(r + O_PLAYER_VEH) != 0;
}

bool are_headphones_equipped(uintptr_t image) {
    static std::atomic<int> s_last_logged{-1};
    auto record = [](bool val) {
        int iv = val ? 1 : 0;
        if (s_last_logged.exchange(iv, std::memory_order_relaxed) != iv) {
            Logger::write("phone: headphones equipped -> %s", val ? "YES" : "NO");
        }
        return val;
    };

    if (!image) return record(false);
    uintptr_t ped = rq(image + G_LOCAL_PLAYER_PED);
    if (!fast_ptr_ok(ped) || !mem_readable(ped + 0x9Cu, 4)) return record(false);

    uint32_t eid = rd(ped + 0x9Cu);
    if ((eid & 0x3E0000u) != 0x60000u) return record(false);
    uint32_t idx = eid & 0x1FFFFu;

    uint32_t stride = rd(image + G_ECS_STRIDE);
    uintptr_t idx_tab = rq(image + G_ECS_INDEX_TABLE);
    uintptr_t pool = rq(image + G_ECS_COMP_POOL);
    if (stride == 0 || stride > 256 || !fast_ptr_ok(idx_tab) || !fast_ptr_ok(pool)) return record(false);

    uintptr_t slot_addr = idx_tab + (static_cast<size_t>(idx) * static_cast<size_t>(stride) + 7u) * 2u;
    if (!mem_readable(slot_addr, 2)) return record(false);
    uint16_t slot = rw(slot_addr);
    if (slot == 0xFFFFu) return record(false);

    if (!mem_readable(pool + 0x70u, 16)) return record(false);
    uintptr_t base = rq(pool + 0x70u);
    uintptr_t elem_sz = rq(pool + 0x78u);
    if (!fast_ptr_ok(base) || elem_sz == 0 || elem_sz > 0x10000) return record(false);

    uintptr_t comp = base + static_cast<size_t>(slot) * elem_sz;
    if (!mem_readable(comp, 0x2E0u)) return record(false);
    if (rd(comp + 0x154u) == 0) return record(false);

    // Exact read-only SwissTable probe matching GTA VI's 0x140329F40(ped, joaat("headphones"))
    uint32_t groups = rd(comp + 0x2D0u);
    uintptr_t table = rq(comp + 0x2D8u);
    if (groups == 0 || groups > 4096 || (groups & (groups - 1u)) != 0 || !fast_ptr_ok(table)) {
        return record(false);
    }

    const uint32_t mask = groups - 1u;
    const uint8_t h2 = static_cast<uint8_t>(HASH_HEADPHONES & 0x7Fu);
    uint32_t gidx = (HASH_HEADPHONES >> 7) & mask;

    for (uint32_t probe = 0; probe < groups; ++probe) {
        uintptr_t grp = table + static_cast<size_t>((gidx + probe) & mask) * 0x90u;
        if (!mem_readable(grp, 0x90u)) return record(false);
        bool has_empty = false;
        for (uint32_t s = 0; s < 16u; ++s) {
            uint8_t ctrl = rb(grp + s);
            if (ctrl == 0x80u) {
                has_empty = true;
            } else if (ctrl == h2) {
                if (rd(grp + 0x10u + static_cast<size_t>(s) * 8u) == HASH_HEADPHONES) {
                    return record(true);
                }
            }
        }
        if (has_empty) break;
    }
    return record(false);
}

bool is_other_radio_playing(uintptr_t image, int ignore_station_idx) {
    uintptr_t r = radio_object(image);
    if (!r) return false;
    uintptr_t playing = player_station_playing(image, r);
    if (!playing) return false;
    int idx = station_index_by_ptr(playing);
    return (idx != ignore_station_idx);
}

void request_tune_headphone_radio(int station_idx) {
    int n = g_station_count.load(std::memory_order_acquire);
    if (station_idx < 0 || station_idx >= n) return;
    if (!g_radio_tune_ready.load(std::memory_order_acquire)) return;
    g_pending_hp_tune_idx.store(station_idx, std::memory_order_release);
}

bool consume_phone_music_launch() {
    uint32_t cur = g_phone_music_launches.load(std::memory_order_acquire);
    while (cur > 0) {
        if (g_phone_music_launches.compare_exchange_weak(cur, cur - 1, std::memory_order_acq_rel)) {
            return true;
        }
    }
    return false;
}

bool is_native_phone_app_ready() {
    return g_phone_hooks_ready.load(std::memory_order_acquire);
}

bool is_phone_screen_ready() {
    return g_phone_pic_hooks_ready.load(std::memory_order_acquire);
}

bool consume_phone_music_back() {
    uint32_t cur = g_phone_back_presses.load(std::memory_order_acquire);
    while (cur > 0) {
        if (g_phone_back_presses.compare_exchange_weak(cur, cur - 1, std::memory_order_acq_rel)) {
            return true;
        }
    }
    return false;
}

namespace {

// Must run ONLY on GTA VI's script/UI thread while G_HUD_LOCK_OBJ is already held.
bool upload_phone_screen_slot_on_game_thread(uintptr_t image, int slot, const uint8_t* rgba, size_t byte_len) {
    if (!image || slot < 0 || slot > 1 || !rgba || byte_len != kPhoneScreenBytes) return false;
    auto& buf = g_phone_buf[slot];

    using CreateTexFn = void*(__stdcall*)(uint64_t, const void*, uint32_t, uint32_t,
                                          const void*, uint32_t, uint8_t, void*, uint64_t, void*);
    using AllocFn     = void*(__stdcall*)(size_t);
    using MakeDictFn  = void*(__stdcall*)(void*);
    using AddTexFn    = bool(__stdcall*)(void*, uint32_t, void*);
    using RegDictFn   = void(__stdcall*)(void**, uint32_t*, uint64_t, void*);
    using KeyExistsFn = bool(__stdcall*)(void*, uint64_t);
    using ReleaseFn   = void(__stdcall*)(void*);

    auto fn_create   = reinterpret_cast<CreateTexFn>(image + FN_PIC_CREATE_TEXTURE);
    auto fn_alloc    = reinterpret_cast<AllocFn>(image + FN_PIC_ALLOC);
    auto fn_makedict = reinterpret_cast<MakeDictFn>(image + FN_PIC_MAKE_DICT);
    auto fn_addtex   = reinterpret_cast<AddTexFn>(image + FN_PIC_ADD_TEXTURE);
    auto fn_regdict  = reinterpret_cast<RegDictFn>(image + FN_PIC_REG_DICT);
    auto fn_exists   = reinterpret_cast<KeyExistsFn>(image + FN_PIC_KEY_EXISTS);
    auto fn_release  = reinterpret_cast<ReleaseFn>(image + FN_PIC_RELEASE_TEXTURE);

    void* store = reinterpret_cast<void*>(image + G_PIC_STORE);
    void* vtable = nullptr;
    if (mem_readable(reinterpret_cast<uintptr_t>(store), sizeof(void*))) {
        std::memcpy(&vtable, store, sizeof(vtable));
    }
    if (vtable != reinterpret_cast<void*>(image + VT_PIC_STORE)) {
        Logger::write("phone-screen: picture store vtable mismatch");
        return false;
    }

    const bool replacing = buf.registered.load(std::memory_order_acquire);
    void** tex_slot_ptr = nullptr;
    if (replacing) {
        if (!fn_exists(store, buf.key) || !buf.dictionary || !buf.texture) {
            return false;
        }
        auto* dict_bytes = static_cast<uint8_t*>(buf.dictionary);
        auto* hashes = *reinterpret_cast<const uint32_t* const*>(dict_bytes + 0x20u);
        auto* textures = *reinterpret_cast<void** const*>(dict_bytes + 0x30u);
        if (!hashes || !textures ||
            *reinterpret_cast<const uint16_t*>(dict_bytes + 0x28u) != 1u ||
            *reinterpret_cast<const uint16_t*>(dict_bytes + 0x38u) != 1u ||
            hashes[0] != buf.tex_hash || textures[0] != buf.texture) {
            Logger::write("phone-screen: dictionary slot mismatch for buf %d", slot);
            return false;
        }
        tex_slot_ptr = textures;
    } else if (fn_exists(store, buf.key)) {
        Logger::write("phone-screen: key collision for buf %d", slot);
        return false;
    }

    TextureDescBytes desc{};
    desc.width = static_cast<uint16_t>(kPhoneScreenW);
    desc.height = static_cast<uint16_t>(kPhoneScreenH);
    TextureSourceBytes source{};
    source.pixels = rgba;
    source.size = static_cast<uint64_t>(byte_len);
    uint8_t extra[0x30]{};

    void* new_tex = fn_create(0u, &desc, 0u, 2u, &source, 8u, 0u, extra, 0u, nullptr);
    if (!new_tex) {
        Logger::write("phone-screen: create_texture failed for buf %d", slot);
        return false;
    }

    if (replacing && tex_slot_ptr) {
        void* old_tex = buf.texture;
        *tex_slot_ptr = new_tex;
        buf.texture = new_tex;
        fn_release(old_tex);
        return true;
    }

    auto* dict = static_cast<uint8_t*>(fn_alloc(0x40u));
    if (!dict) {
        fn_release(new_tex);
        return false;
    }
    fn_makedict(dict);
    if (!fn_addtex(dict, buf.tex_hash, new_tex)) {
        auto* refcnt = reinterpret_cast<std::atomic<uint32_t>*>(dict + 0x18u);
        if (refcnt->fetch_sub(1, std::memory_order_acq_rel) == 1u) {
            auto* const* vt = *reinterpret_cast<void* const* const*>(dict);
            reinterpret_cast<void(__stdcall*)(void*, int)>(vt[0])(dict, 1);
        }
        fn_release(new_tex);
        return false;
    }
    void* store_slot = store;
    uint32_t reg_slot = 0x3FFFFFu;
    fn_regdict(&store_slot, &reg_slot, buf.key, dict);
    if (reg_slot == 0x3FFFFFu) {
        auto* refcnt = reinterpret_cast<std::atomic<uint32_t>*>(dict + 0x18u);
        if (refcnt->fetch_sub(1, std::memory_order_acq_rel) == 1u) {
            auto* const* vt = *reinterpret_cast<void* const* const*>(dict);
            reinterpret_cast<void(__stdcall*)(void*, int)>(vt[0])(dict, 1);
        }
        Logger::write("phone-screen: register_dictionary failed for buf %d", slot);
        return false;
    }
    buf.texture = new_tex;
    buf.dictionary = dict;
    buf.slot = reg_slot;
    buf.registered.store(true, std::memory_order_release);
    Logger::write("phone-screen: registered native 512x1024 buf %d (key 0x%016llX, slot 0x%x)",
                  slot, static_cast<unsigned long long>(buf.key), reg_slot);
    return true;
}

bool read_list_bounds_safe(uint64_t field_addr, uint64_t& out_list, uint32_t& out_count,
                           uint32_t& out_changes, uint32_t& out_len, uint32_t max_count) {
    if (!mem_readable(static_cast<uintptr_t>(field_addr), 8)) return false;
    uint64_t list = r64(static_cast<uintptr_t>(field_addr));
    if (list < 0x10000ULL || !mem_readable(static_cast<uintptr_t>(list), 0x18)) return false;
    uint64_t storage = r64(static_cast<uintptr_t>(list + 0x08u));
    uint32_t count   = rd(static_cast<uintptr_t>(list + 0x10u));
    uint32_t changes = rd(static_cast<uintptr_t>(list + 0x14u));
    if (storage < 0x10000ULL || !mem_readable(static_cast<uintptr_t>(storage), 0x10)) return false;
    uint32_t len = rd(static_cast<uintptr_t>(storage + 0x08u));
    if (count > len || count > max_count) return false;
    out_list = list;
    out_count = count;
    out_changes = changes;
    out_len = len;
    return true;
}

// Fast VirtualQuery range cache to prevent kernel syscall stalls when walking UI widget heaps.
struct MemRangeCache {
    struct Entry { uintptr_t base = 0; uintptr_t end = 0; };
    Entry entries[16]{};
    size_t count = 0;

    bool readable(uintptr_t addr, size_t len) {
        if (!fast_ptr_ok(addr) || addr + len < addr) return false;
        uintptr_t end_req = addr + len;
        for (size_t i = 0; i < count; ++i) {
            if (addr >= entries[i].base && end_req <= entries[i].end) return true;
        }
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(reinterpret_cast<LPCVOID>(addr), &mbi, sizeof(mbi))) return false;
        if (mbi.State != MEM_COMMIT) return false;
        if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
        uintptr_t b = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
        uintptr_t e = b + mbi.RegionSize;
        if (end_req > e) return false;
        if (count < 16) {
            entries[count++] = { b, e };
        } else {
            entries[count - 1] = { b, e };
        }
        return true;
    }
};

void disable_gameplay_controls_on_game_thread(uintptr_t image) {
    if (!g_pad_disable_ready.load(std::memory_order_acquire)) return;
    // Per-pad targeted sets (cuts per-frame native calls by ~70% vs calling all on all 3 pads)
    static const uint32_t kPlayerBlocked[] = {
        joaat("input_move_lr"),
        joaat("input_move_ud"),
        joaat("input_move_up_only"),
        joaat("input_move_down_only"),
        joaat("input_move_left_only"),
        joaat("input_move_right_only"),
        joaat("input_sprint"),
        joaat("input_jump"),
        joaat("input_duck"),
        joaat("input_crouch"),
        joaat("input_cover"),
        joaat("input_reload"),
        joaat("input_enter"),
        joaat("input_attack"),
        joaat("input_attack2"),
        joaat("input_aim"),
        joaat("input_melee_attack"),
        joaat("input_melee_attack_light"),
        joaat("input_melee_attack_heavy"),
        joaat("input_open_wheel_menu"),
        joaat("input_select_weapon"),
        joaat("input_next_weapon"),
        joaat("input_prev_weapon"),
        joaat("input_character_wheel"),
        joaat("input_quick_select"),
        joaat("input_interact"),
        joaat("input_context"),
        joaat("input_context_secondary"),
        joaat("input_next_camera"),
        joaat("input_prev_camera"),
        joaat("input_camera_mode"),
        joaat("input_toggle_first_person"),
        joaat("input_look_behind"),
        joaat("input_cinematic_cam"),
        joaat("input_veh_cin_cam"),
        joaat("input_map"),
        joaat("input_open_map"),
        joaat("input_toggle_map"),
        joaat("input_hud_special"),
        joaat("input_select_radar_mode"),
        joaat("input_expand_radar"),
        joaat("input_phone"),
        joaat("input_phone_cancel"),
        joaat("input_phone_extra_option"),
        joaat("input_veh_move_lr"),
        joaat("input_veh_move_ud"),
        joaat("input_veh_accelerate"),
        joaat("input_veh_brake"),
        joaat("input_veh_handbrake"),
        joaat("input_veh_exit"),
        joaat("input_veh_horn"),
        joaat("input_veh_headlight"),
        joaat("input_veh_radio_wheel"),
        joaat("input_veh_next_radio"),
        joaat("input_veh_prev_radio"),
    };
    static const uint32_t kCameraBlocked[] = {
        joaat("input_next_camera"),
        joaat("input_prev_camera"),
        joaat("input_camera_mode"),
        joaat("input_toggle_first_person"),
        joaat("input_look_behind"),
        joaat("input_cinematic_cam"),
        joaat("input_veh_cin_cam"),
        joaat("input_switch_camera"),
    };
    static const uint32_t kFrontendBlocked[] = {
        joaat("input_frontend_pause"),
        joaat("input_frontend_pause_alternate"),
        joaat("input_pause_menu"),
        joaat("input_open_pause_menu"),
        joaat("input_game_menu_pause"),
        joaat("input_frontend_map"),
        joaat("input_frontend_select"),
        joaat("input_frontend_view"),
        joaat("input_pause_menu_map"),
        joaat("input_map"),
        joaat("input_map_menu"),
        joaat("input_open_map_menu"),
        joaat("input_phone"),
        joaat("input_phone_cancel"),
        joaat("input_phone_extra_option"),
        joaat("input_cellphone_cancel"),
        joaat("input_cellphone_select"),
        joaat("input_cellphone_extra_option"),
        joaat("input_cellphone_option"),
        joaat("input_cellphone_up"),
        joaat("input_cellphone_down"),
        joaat("input_cellphone_left"),
        joaat("input_cellphone_right"),
        joaat("input_frontend_accept"),
        joaat("input_frontend_cancel"),
        joaat("input_frontend_x"),
        joaat("input_frontend_y"),
        joaat("input_frontend_lb"),
        joaat("input_frontend_rb"),
        joaat("input_game_menu_accept"),
        joaat("input_game_menu_cancel"),
        joaat("input_game_menu_option"),
        joaat("input_game_menu_extra_option"),
    };
    using DisableFn = void(__stdcall*)(int, uint32_t, uint8_t);
    auto fn = reinterpret_cast<DisableFn>(image + FN_PAD_DISABLE_CONTROL_IMPL);
    for (uint32_t h : kPlayerBlocked)   fn(0, h, 1u);
    for (uint32_t h : kCameraBlocked)   fn(1, h, 1u);
    for (uint32_t h : kFrontendBlocked) fn(2, h, 1u);
}

bool widget_is_text(uintptr_t image, uintptr_t w, MemRangeCache& mc) {
    if (!mc.readable(w, 0x1A0)) return false;
    uintptr_t vt = rq(w);
    return (vt == image + VT_WIDGET_TEXT_A || vt == image + VT_WIDGET_TEXT_B);
}

bool widget_has_visible_text_child(uintptr_t image, uintptr_t node, int depth, int& budget, MemRangeCache& mc) {
    if (!node || depth > 6 || budget <= 0 || !mc.readable(node, 0x178)) return false;
    --budget;
    if (rb(node + 0x154u) == 0) return false;
    if (widget_is_text(image, node, mc)) return true;
    uint32_t cnt = rd(node + 0x16Cu);
    uintptr_t arr = rq(node + 0x170u);
    if (cnt == 0 || cnt > 64 || !mc.readable(arr, static_cast<size_t>(cnt) * 8)) return false;
    for (uint32_t i = 0; i < cnt && budget > 0; ++i) {
        uintptr_t ch = rq(arr + static_cast<size_t>(i) * 8);
        if (!mc.readable(ch, 0x178) || rq(ch + 0x70u) != node) continue;
        if (widget_has_visible_text_child(image, ch, depth + 1, budget, mc)) return true;
    }
    return false;
}

uintptr_t climb_to_reminders_card(uintptr_t text_widget, MemRangeCache& mc) {
    uintptr_t cur = text_widget;
    for (int step = 0; step < 6; ++step) {
        uintptr_t par = rq(cur + 0x70u);
        if (!mc.readable(par, 0x178)) break;
        float ph = rf(par + 0x9Cu);
        float py = rf(par + 0x124u);
        if (!std::isfinite(ph) || ph <= 0.0f || ph > 460.0f) break;
        if (std::isfinite(py) && py < 80.0f) break;
        cur = par;
    }
    return cur;
}

void scan_widget_tree_for_reminders(uintptr_t image, uintptr_t node, int depth, int& budget,
                                    bool inside_phone_frame, MemRangeCache& mc,
                                    uintptr_t& hash_match, uintptr_t& box_match) {
    if (!node || depth > 12 || budget <= 0 || hash_match != 0) return;
    if (!mc.readable(node, 0x178)) return;
    --budget;
    if (rb(node + 0x154u) == 0) return;

    float w = rf(node + 0x98u);
    float h = rf(node + 0x9Cu);
    float y = rf(node + 0x124u);

    bool is_phone = inside_phone_frame ||
                    (std::isfinite(w) && std::isfinite(h) &&
                     w >= 800.0f && w <= 920.0f && h >= 1400.0f && h <= 1650.0f);

    if (widget_is_text(image, node, mc)) {
        uint32_t th = rd(node + 0x198u);
        if (th == 0xA7853678u || th == 0xB779D600u || th == 0xCC808DDDu) {
            hash_match = climb_to_reminders_card(node, mc);
            return;
        }
    }

    if (is_phone && !box_match && std::isfinite(w) && std::isfinite(h) && std::isfinite(y) &&
        w >= 420.0f && w <= 860.0f && h >= 90.0f && h <= 420.0f && y >= 100.0f && y <= 460.0f) {
        int tb = 32;
        if (widget_has_visible_text_child(image, node, 0, tb, mc)) {
            box_match = node;
        }
    }

    uint32_t cnt = rd(node + 0x16Cu);
    uintptr_t arr = rq(node + 0x170u);
    if (cnt == 0 || cnt > 128 || !mc.readable(arr, static_cast<size_t>(cnt) * 8)) return;
    for (uint32_t i = 0; i < cnt && budget > 0 && hash_match == 0; ++i) {
        uintptr_t ch = rq(arr + static_cast<size_t>(i) * 8);
        if (!mc.readable(ch, 0x178) || rq(ch + 0x70u) != node) continue;
        scan_widget_tree_for_reminders(image, ch, depth + 1, budget, is_phone, mc, hash_match, box_match);
    }
}

void hide_phone_reminders_widget_on_game_thread(uintptr_t image) {
    uintptr_t orig_vis = g_orig_widget_vis.load(std::memory_order_acquire);
    if (!orig_vis || g_hidden_rem_widget.load(std::memory_order_acquire) != 0) return;

    MemRangeCache mc{};
    uintptr_t target = 0;

    // Fast path: reuse cached Reminders widget pointer (0 tree walk, ~0.002 ms)
    if (g_cached_rem_widget && mc.readable(g_cached_rem_widget, 0x178)) {
        float w = rf(g_cached_rem_widget + 0x98u);
        float h = rf(g_cached_rem_widget + 0x9Cu);
        float y = rf(g_cached_rem_widget + 0x124u);
        if (std::isfinite(w) && std::isfinite(h) && std::isfinite(y) &&
            w >= 420.0f && w <= 860.0f && h >= 90.0f && h <= 460.0f && y >= 90.0f && y <= 460.0f) {
            target = g_cached_rem_widget;
        } else {
            g_cached_rem_widget = 0;
        }
    }

    bool matched_by_hash = false;
    if (!target) {
        uintptr_t roots[24]{};
        size_t root_n = 0;
        uintptr_t seen_w[128]{};
        size_t seen_n = 0;

        uint32_t head = g_widget_ring_head.load(std::memory_order_relaxed);
        uint32_t scan = std::min<uint32_t>(head, 256u);
        for (uint32_t i = 0; i < scan && root_n < 24; ++i) {
            uintptr_t w = g_widget_ring[(head - 1u - i) % kWidgetRingSize].load(std::memory_order_relaxed);
            if (!fast_ptr_ok(w)) continue;
            bool dup = false;
            for (size_t s = 0; s < seen_n; ++s) { if (seen_w[s] == w) { dup = true; break; } }
            if (dup) continue;
            if (seen_n < 128) seen_w[seen_n++] = w;
            if (!mc.readable(w, 0x178)) continue;

            uintptr_t cur = w;
            for (int step = 0; step < 20; ++step) {
                uintptr_t par = rq(cur + 0x70u);
                if (!par) break;
                if (!mc.readable(par, 0x178)) { cur = 0; break; }
                cur = par;
            }
            if (!cur || !mc.readable(cur, 0x178) || rb(cur + 0x154u) == 0) continue;
            bool rseen = false;
            for (size_t k = 0; k < root_n; ++k) { if (roots[k] == cur) { rseen = true; break; } }
            if (!rseen) roots[root_n++] = cur;
        }

        uintptr_t hash_match = 0;
        uintptr_t box_match = 0;
        for (size_t k = 0; k < root_n && hash_match == 0; ++k) {
            int budget = 320;
            scan_widget_tree_for_reminders(image, roots[k], 0, budget, false, mc, hash_match, box_match);
        }
        matched_by_hash = (hash_match != 0);
        target = hash_match ? hash_match : box_match;
    }

    if (target && mc.readable(target, 0x178)) {
        g_cached_rem_widget = target;
        uint8_t prev = rb(target + 0x154u);
        g_hidden_rem_wanted.store(prev, std::memory_order_relaxed);
        g_hidden_rem_widget.store(target, std::memory_order_release);
        using SetVisFn = uint64_t(__stdcall*)(uintptr_t, uint8_t);
        reinterpret_cast<SetVisFn>(orig_vis)(target, 0u);
        Logger::write("phone-screen: hid Reminders widget 0x%llX (%s, pos=%.0f,%.0f sz=%.0fx%.0f)",
                      static_cast<unsigned long long>(target),
                      matched_by_hash ? "text-hash" : "phone-box",
                      rf(target + 0x120u), rf(target + 0x124u),
                      rf(target + 0x98u), rf(target + 0x9Cu));
    }
}

void restore_phone_reminders_widget_on_game_thread() {
    uintptr_t target = g_hidden_rem_widget.exchange(0, std::memory_order_acq_rel);
    uintptr_t orig_vis = g_orig_widget_vis.load(std::memory_order_acquire);
    if (!target || !orig_vis) return;
    if (!fast_ptr_ok(target) || !mem_readable(target, 0x178)) return;
    uint8_t wanted = g_hidden_rem_wanted.load(std::memory_order_relaxed);
    using SetVisFn = uint64_t(__stdcall*)(uintptr_t, uint8_t);
    reinterpret_cast<SetVisFn>(orig_vis)(target, wanted);
}

void apply_pending_headphone_tune_on_game_thread(uintptr_t image) {
    int st_idx = g_pending_hp_tune_idx.exchange(-1, std::memory_order_acq_rel);
    if (st_idx < 0 || !g_radio_tune_ready.load(std::memory_order_acquire)) return;
    int n = g_station_count.load(std::memory_order_acquire);
    if (st_idx >= n) return;
    uintptr_t clone = g_st[st_idx].clone;
    if (!clone) return;

    uintptr_t r = radio_object(image);
    if (!r) return;
    uintptr_t hp_em = player_headphone_emitter(image, r);
    if (!hp_em) return;

    // Already playing our target station on the headphone emitter? Nothing to do.
    if (rb(hp_em + EM_HEADPHONE_ON) != 0 &&
        rd(hp_em + EM_STATE) == 2 &&
        rq(hp_em + EM_STATION) == clone) {
        return;
    }

    alignas(16) uint8_t req[0x40]{};
    using InitFn = void*(__stdcall*)(void*);
    using TuneFn = uint8_t(__stdcall*)(void*, const void*);
    reinterpret_cast<InitFn>(image + FN_RADIO_TUNE_INIT)(req);

    // Populate audRadioTuneRequest: station*, state=2 (ON/PLAYING), reason=8 (user), owner=R+0xF54
    wq(reinterpret_cast<uintptr_t>(req + 0x00u), clone);
    wd(reinterpret_cast<uintptr_t>(req + 0x20u), 2u);
    wd(reinterpret_cast<uintptr_t>(req + 0x28u), 8u);
    wd(reinterpret_cast<uintptr_t>(req + 0x2Cu), rd(r + O_RADIO_OWNER));

    uint8_t ok = reinterpret_cast<TuneFn>(image + FN_EMITTER_TUNE)(
        reinterpret_cast<void*>(hp_em), req);
    Logger::write("phone: tuned on-foot headphone radio to [%d] '%s' (em=0x%llX, ok=%u)",
                  st_idx, g_st[st_idx].name_buf,
                  static_cast<unsigned long long>(hp_em), static_cast<unsigned>(ok));
}

void apply_phone_screen_on_game_thread(uintptr_t image) {
    bool want_active = false;
    {
        std::lock_guard<std::mutex> slk(g_phone_screen_mu);
        if (!g_phone_screen_dirty.exchange(false, std::memory_order_acq_rel)) return;
        want_active = g_phone_pending_active;
        if (want_active) {
            // Reuse persistent 2 MB staging buffers (zero per-frame heap alloc/free)
            g_phone_work_rgba.swap(g_phone_pending_rgba);
        } else {
            std::vector<uint8_t>().swap(g_phone_pending_rgba);
            std::vector<uint8_t>().swap(g_phone_work_rgba);
        }
    }

    using ClearedFn  = void(__stdcall*)(void*);
    using AppendedFn = void(__stdcall*)(void*);
    auto fn_cleared  = reinterpret_cast<ClearedFn>(image + FN_PHONE_CLEARED_IMPL);
    auto fn_appended = reinterpret_cast<AppendedFn>(image + FN_PHONE_APPENDED_IMPL);
    const uint64_t goff = g_phone_grid_off.load(std::memory_order_acquire);

    if (want_active) {
        if (g_phone_work_rgba.size() != kPhoneScreenBytes ||
            !g_phone_pic_hooks_ready.load(std::memory_order_acquire)) {
            return;
        }
        uint64_t home = phone_resolve_home_locked(image);
        if (!home || !mem_readable(static_cast<uintptr_t>(home + 0x50u), 0x48)) {
            return;
        }
        int next = (g_phone_active_buf == 0) ? 1 : 0;
        if (!upload_phone_screen_slot_on_game_thread(image, next, g_phone_work_rgba.data(), g_phone_work_rgba.size())) {
            return;
        }

        // Re-resolve home after texture allocation (GC-safe)
        home = phone_resolve_home_locked(image);
        if (!home || !mem_readable(static_cast<uintptr_t>(home + 0x50u), 0x48)) {
            return;
        }

        if (!g_phone_screen_active.load(std::memory_order_acquire)) {
            g_phone_saved_wallpaper = r64(static_cast<uintptr_t>(home + 0x50u));
            g_phone_saved_show_name = rb(static_cast<uintptr_t>(home + 0x90u));
            g_phone_saved_enable_inputs = rb(static_cast<uintptr_t>(home + 0x40u));
            g_phone_saved_grid_count = 0;
            g_phone_saved_rem_count = 0;

            uint64_t glist = 0; uint32_t gcnt = 0, gchg = 0, glen = 0;
            if (read_list_bounds_safe(home + goff, glist, gcnt, gchg, glen, 64u)) {
                g_phone_saved_grid_count = gcnt;
                if (gcnt > 0) {
                    wd(static_cast<uintptr_t>(glist + 0x10u), 0u);
                    wd(static_cast<uintptr_t>(glist + 0x14u), gchg + 1u);
                    fn_cleared(reinterpret_cast<void*>(static_cast<uintptr_t>(home + goff)));
                }
            }

            uint64_t rlist = 0; uint32_t rcnt = 0, rchg = 0, rlen = 0;
            if (read_list_bounds_safe(home + goff + 8u, rlist, rcnt, rchg, rlen, 32u)) {
                g_phone_saved_rem_count = rcnt;
                if (rcnt > 0) {
                    wd(static_cast<uintptr_t>(rlist + 0x10u), 0u);
                    wd(static_cast<uintptr_t>(rlist + 0x14u), rchg + 1u);
                    fn_cleared(reinterpret_cast<void*>(static_cast<uintptr_t>(home + goff + 8u)));
                }
            }

            wb(static_cast<uintptr_t>(home + 0x90u), 0u);
            phone_notify_field(image, home + 0x90u, true);
            wb(static_cast<uintptr_t>(home + 0x40u), 0u);
            phone_notify_field(image, home + 0x40u, true);

            {
                std::lock_guard<std::mutex> lk(g_phone_mu);
                g_phone_focus.active = false;
                g_phone_focus.last_accept_rec = nullptr;
                g_phone_focus.last_accept_idx = 0xFFFFFFFFu;
                g_phone_focus.last_back_rec = nullptr;
                g_phone_focus.last_back_idx = 0xFFFFFFFFu;
            }
            g_phone_focus_active.store(false, std::memory_order_release);
            g_phone_back_presses.store(0, std::memory_order_release);
            g_phone_saved_valid = true;
            g_phone_screen_active.store(true, std::memory_order_release);
            hide_phone_reminders_widget_on_game_thread(image);
            Logger::write("phone-screen: opened on 3D phone (grid=%u, rem=%u, orig_wp=0x%016llX)",
                          g_phone_saved_grid_count, g_phone_saved_rem_count,
                          static_cast<unsigned long long>(g_phone_saved_wallpaper));
        } else if (g_hidden_rem_widget.load(std::memory_order_acquire) == 0) {
            hide_phone_reminders_widget_on_game_thread(image);
        }

        uint64_t new_key = g_phone_buf[next].key;
        g_phone_wanted_wallpaper.store(new_key, std::memory_order_release);
        w64(static_cast<uintptr_t>(home + 0x50u), new_key);
        phone_notify_field(image, home + 0x50u, true);
        g_phone_active_buf = next;
        return;
    }

    // want_active == false: restore original phone wallpaper, app grid, reminders, and bottom pill
    g_phone_screen_active.store(false, std::memory_order_release);
    g_phone_wanted_wallpaper.store(0, std::memory_order_release);
    g_phone_back_presses.store(0, std::memory_order_release);
    if (!g_phone_saved_valid) return;

    uint64_t home = phone_resolve_home_locked(image);
    if (home && mem_readable(static_cast<uintptr_t>(home + 0x50u), 0x48)) {
        if (g_phone_saved_wallpaper != 0) {
            w64(static_cast<uintptr_t>(home + 0x50u), g_phone_saved_wallpaper);
            phone_notify_field(image, home + 0x50u, true);
        }

        if (g_phone_saved_grid_count > 0) {
            uint64_t glist = 0; uint32_t gcnt = 0, gchg = 0, glen = 0;
            if (read_list_bounds_safe(home + goff, glist, gcnt, gchg, glen, 64u)) {
                uint32_t target = std::min(g_phone_saved_grid_count, glen);
                for (uint32_t c = gcnt + 1u; c <= target; ++c) {
                    ++gchg;
                    wd(static_cast<uintptr_t>(glist + 0x10u), c);
                    wd(static_cast<uintptr_t>(glist + 0x14u), gchg);
                    fn_appended(reinterpret_cast<void*>(static_cast<uintptr_t>(home + goff)));
                }
            }
        }

        if (g_phone_saved_rem_count > 0) {
            uint64_t rlist = 0; uint32_t rcnt = 0, rchg = 0, rlen = 0;
            if (read_list_bounds_safe(home + goff + 8u, rlist, rcnt, rchg, rlen, 32u)) {
                uint32_t target = std::min(g_phone_saved_rem_count, rlen);
                for (uint32_t c = rcnt + 1u; c <= target; ++c) {
                    ++rchg;
                    wd(static_cast<uintptr_t>(rlist + 0x10u), c);
                    wd(static_cast<uintptr_t>(rlist + 0x14u), rchg);
                    fn_appended(reinterpret_cast<void*>(static_cast<uintptr_t>(home + goff + 8u)));
                }
            }
        }

        wb(static_cast<uintptr_t>(home + 0x90u), g_phone_saved_show_name);
        phone_notify_field(image, home + 0x90u, true);
        wb(static_cast<uintptr_t>(home + 0x40u), g_phone_saved_enable_inputs);
        phone_notify_field(image, home + 0x40u, true);
        restore_phone_reminders_widget_on_game_thread();

        // Clear stale dedup pointers and preserve Music tile focus if the home screen
        // is still highlighting our Music tile so immediate reopening works on the first press.
        const bool still_on_music = (g_phone_saved_show_name == 1u &&
                                     rd(static_cast<uintptr_t>(home + 0x44u)) == kPhoneMusicLabelKey);
        {
            std::lock_guard<std::mutex> lk(g_phone_mu);
            g_phone_focus.active = still_on_music;
            g_phone_focus.last_accept_rec = nullptr;
            g_phone_focus.last_accept_idx = 0xFFFFFFFFu;
            g_phone_focus.last_back_rec = nullptr;
            g_phone_focus.last_back_idx = 0xFFFFFFFFu;
        }
        g_phone_focus_active.store(still_on_music, std::memory_order_release);
        Logger::write("phone-screen: restored 3D phone home screen (music_focus=%d)", still_on_music ? 1 : 0);
    } else {
        g_hidden_rem_widget.store(0, std::memory_order_release);
    }

    g_phone_saved_valid = false;
}

} // namespace

// Safe to call from any thread: stages pixels/state for GTA VI's script/UI thread to apply cleanly.
bool set_phone_music_screen(bool active, const uint8_t* rgba_512x1024, size_t byte_len) {
    if (!g_image.load(std::memory_order_acquire)) return false;
    if (active) {
        if (!rgba_512x1024 || byte_len != kPhoneScreenBytes ||
            !g_phone_pic_hooks_ready.load(std::memory_order_acquire)) {
            return false;
        }
        std::lock_guard<std::mutex> slk(g_phone_screen_mu);
        if (g_phone_pending_rgba.size() != byte_len) g_phone_pending_rgba.resize(byte_len);
        std::memcpy(g_phone_pending_rgba.data(), rgba_512x1024, byte_len);
        g_phone_pending_active = true;
        g_phone_screen_dirty.store(true, std::memory_order_release);
        return true;
    }

    std::lock_guard<std::mutex> slk(g_phone_screen_mu);
    g_phone_pending_active = false;
    std::vector<uint8_t>().swap(g_phone_pending_rgba);
    if (g_phone_screen_active.load(std::memory_order_acquire) || g_phone_saved_valid) {
        g_phone_screen_dirty.store(true, std::memory_order_release);
    }
    return true;
}

bool is_radio_wheel_open(uintptr_t image) {
    uint32_t qs_page = 0;
    if (!hud_component_shown(image, HUD_QUICK_SELECT, &qs_page)) return false;
    if (hud_component_shown(image, HUD_PAUSE_MENU)) return false;

    // Only treat Quick-Select as the Radio Wheel when the active sub-page is GTA VI's
    // audio/radio menu (never when the Weapon Selection Wheel is open while driving).
    return (qs_page == HUD_QS_AUDIO_MENU || qs_page == HUD_QS_AUDIO_MENU_ALT);
}

void teardown_all() {
    if (!g_installed.exchange(false, std::memory_order_seq_cst)) return;
    g_active_station.store(-1, std::memory_order_seq_cst);
    g_phone_screen_active.store(false, std::memory_order_seq_cst);
    g_phone_wanted_wallpaper.store(0, std::memory_order_seq_cst);
    g_phone_screen_dirty.store(false, std::memory_order_seq_cst);
    g_hidden_rem_widget.store(0, std::memory_order_seq_cst);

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

std::vector<uintptr_t> test_order_wheel_items(const std::vector<TestWheelItem>& vanilla_in_order,
                                              const std::vector<TestWheelItem>& custom_items,
                                              WheelOrder mode) {
    auto ordered = build_ordered_wheel_list(vanilla_in_order, custom_items, mode);
    std::vector<uintptr_t> out;
    out.reserve(ordered.size());
    for (const auto& item : ordered) out.push_back(item.ptr);
    return out;
}

} // namespace lr::engine
