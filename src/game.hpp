#pragma once

#include "common.hpp"
#include <cstddef>
#include <cstdint>

namespace lr::game {

// GTA VI Xbox Series master build 1.0.2.1 RVAs (hosted on PC via VODKA/Larp/etc.)
constexpr uintptr_t GLOBAL_RADIO_RVA      = 0x0AB5CDF8; // qword -> radio manager R
constexpr uintptr_t RADIO_VTABLE_RVA      = 0x061DA110; // R's vtable (sanity check)

// Radio manager R fields
constexpr size_t O_UI_TABLE               = 0x008;      // pointer to wheel UI rows
constexpr size_t O_UI_TABLE_CNT           = 0x010;      // u16 row count
constexpr size_t O_STATION_LIST           = 0x040;      // station pointer array (max ~255)
constexpr size_t O_STATION_COUNT          = 0x840;      // u32 total stations
constexpr size_t O_WHEEL_COUNT            = 0x964;      // u32 wheel stations
constexpr size_t O_CHANGE_FLAG            = 0x978;      // u32 change trigger (write 0x00010001)
constexpr size_t O_RADIO_OWNER            = 0xF54;      // u32 global player radio owner ID
constexpr size_t O_CUR_STATION            = 0xF60;      // current station pointer
constexpr size_t O_PLAYER_VEH             = 0xF90;      // player's current vehicle pointer
constexpr size_t O_PED_EMITTERS_N         = 0xFA0;      // u32 SwissTable group count for on-foot headphone emitters
constexpr size_t O_PED_EMITTERS_TAB       = 0xFA8;      // ptr to SwissTable of on-foot headphone emitters
constexpr size_t O_RADIO_ON               = 0x1000;     // u8 radio active flag

// Vehicle & on-foot headphone emitter lookup & fields
constexpr uintptr_t FN_VEH_EMITTER        = 0x00643E10; // (veh, u32 flags, u32 0) -> emitter
constexpr uintptr_t FN_RADIO_TUNE_INIT    = 0x014E4890; // (void* req_64B) -> req
constexpr uintptr_t FN_EMITTER_TUNE       = 0x014E4FC0; // (void* emitter, const void* req_64B) -> bool
constexpr size_t EM_STATION               = 0x1C0;      // emitter -> station*
constexpr size_t EM_STATE                 = 0x38C;      // u32: 2 = playing, 0 = off, 1 = NPC
constexpr size_t EM_HEADPHONE_ON          = 0x3D7;      // u8: 1 = on-foot headphone radio ON, 0 = OFF

constexpr uint8_t PRO_RADIO_TUNE_INIT[12] = { 0xC5, 0xF8, 0x28, 0x0D, 0x98, 0x73, 0xC7, 0x04, 0xC5, 0xF8, 0x57, 0xC0 };
constexpr uint8_t PRO_EMITTER_TUNE[12]    = { 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53 };

// Station object fields
constexpr size_t ST_SIZE                  = 0x670;
constexpr size_t ST_SOUND_ID              = 0x008;      // u16 audio sound ID (0xFFFF until played)
constexpr size_t ST_STREAM_COUNT          = 0x014;      // u32 inline stream count
constexpr size_t ST_STREAM_PTR            = 0x018;      // ptr to stream array (inline at +0x20)
constexpr size_t ST_STREAM_INLINE         = 0x020;      // up to 32 stream pointers
constexpr size_t ST_ASSET                 = 0x360;      // station -> asset record
constexpr size_t ST_SLOT                  = 0x61C;      // u32 physical slot (-1 = none)
constexpr size_t AS_OFF                   = 0x700;      // asset copy offset inside cloned 4KB page
constexpr size_t AS_MAX                   = 0x400;
constexpr size_t AS_HASH                  = 0x008;      // u32 station hash inside asset
constexpr size_t AS_WHEEL_POS             = 0x00C;      // i32 wheel sort position inside asset
constexpr size_t AS_EFFECT                = 0x02C;      // u32 stereo submix effect (0xFFFFFFFF = none)

// Template station (VCRR)
constexpr uint32_t TEMPLATE_HASH          = 0xA7E557A1;

// Wheel UI row scan
constexpr uintptr_t FN_ROW_SCAN           = 0x02462970;
constexpr size_t ROW_SCAN_LEN             = 57;
constexpr size_t ROW_SIZE                 = 0x18;
constexpr uint32_t NO_TEXT_KEY            = 0xA4CB4487;
constexpr std::array<uint8_t, 32> ROW_SCAN_SHA256 = {
    0x81, 0x87, 0xfc, 0xb2, 0x7a, 0xb6, 0x36, 0x5e, 0xae, 0xa9, 0x49, 0xd1, 0x4f, 0xff, 0x4b, 0x4c,
    0xb2, 0x1c, 0xac, 0x55, 0x91, 0xd4, 0xe3, 0x3e, 0xa7, 0x4e, 0x57, 0x93, 0x1b, 0xc3, 0xbb, 0x34
};

// Radio wheel qsort comparator: int __cdecl cmp(const station** a, const station** b)
constexpr uintptr_t FN_STATION_SORT_CMP   = 0x010460C0;
constexpr size_t STATION_SORT_CMP_LEN     = 52;
constexpr std::array<uint8_t, 32> STATION_SORT_CMP_SHA256 = {
    0x3c, 0xd6, 0x70, 0xe3, 0xea, 0x80, 0xa3, 0x37, 0xe6, 0x7d, 0xf8, 0x2d, 0x4d, 0xe0, 0xd7, 0xdd,
    0x22, 0xd6, 0x16, 0x9f, 0xb8, 0x95, 0x3e, 0x28, 0xe9, 0xf1, 0xbe, 0x8e, 0x09, 0xbe, 0x51, 0xd3
};

// WavePlayer / Audio mixer
constexpr uintptr_t VT_WAVE_PLAYER        = 0x065F4E20; // slot 0 = GenerateFrame
constexpr uintptr_t FN_GENERATE_FRAME     = 0x00034EB0;
constexpr uintptr_t G_MIXER_OUT           = 0x0A923120; // [g] + 0x28 -> channel f32 buffers (slot * 0x400)
constexpr uintptr_t G_AUDIO_ENGINE        = 0x0A924088; // [g] + 0x1548 -> u32 mixer tick (187.5 Hz)
constexpr size_t OUT_BUFS_OFF             = 0x28;
constexpr size_t AUDIO_TICK_OFF           = 0x1548;
constexpr size_t WP_SLOTS_OFF             = 0x08;       // u16 channel slot indices
constexpr size_t WP_SOUND_ID_OFF          = 0x34;       // u16 station sound ID
constexpr size_t WP_CHANNELS_OFF          = 0x78;       // u16 channel count
constexpr size_t WP_HEADROOM_OFF          = 0xEC;       // f32 AWC mastering headroom in dB

// Text / Song metadata hooks
constexpr uintptr_t FN_TEXT_RESOLVE       = 0x037580D0;
constexpr uintptr_t FN_TITLE_KEY          = 0x04C0BBD0;
constexpr uintptr_t FN_ARTIST_KEY         = 0x04C0BD00;
constexpr uintptr_t FN_TITLE_STREAM_KEY   = 0x04C0BC70;
constexpr uintptr_t FN_ARTIST_STREAM_KEY  = 0x04C0BDA0;
constexpr uintptr_t VT_TEXT_OBJ           = 0x06501A20;
constexpr uintptr_t VT_TEXT_OBJ_FIRST     = 0x03756740;
constexpr uintptr_t FN_CREATE_STREAM      = 0x0245E150;

// Icon / Texture system
constexpr uintptr_t FN_TLS_INIT           = 0x055DB994;
constexpr uintptr_t G_TLS_INDEX           = 0x06E08B2C;
constexpr uintptr_t FN_D3D_DESC           = 0x00C4B010;
constexpr uintptr_t FN_TEX_CREATE         = 0x05204E60;
constexpr uintptr_t FN_ASSET_LOOKUP       = 0x04F66960;
constexpr uintptr_t FN_ASSET_LOADED       = 0x013B8A20;
constexpr uintptr_t FN_SLOT_ALLOC         = 0x055CC180;
constexpr uintptr_t G_TEX_SLOTS           = 0x09C3E108;
constexpr uintptr_t G_TEX_SLOT_N          = 0x092A7F4C;
constexpr uintptr_t G_TEX_SLOT_USED       = 0x09C3E118;
constexpr uintptr_t G_TEX_DESCS           = 0x09C3E1D0;
constexpr uint64_t  TEX_DESC_CLASS        = 0x10;       // 256x256 station icon class
constexpr uintptr_t ICON_LOOKUP_SITES[2]  = { 0x015BE97C, 0x04037A2D };
constexpr uintptr_t ICON_LOADED_SITES[3]  = { 0x013B88DC, 0x022CAD08, 0x015BE7A6 };

// HUD Component Manager (read-only wheel & pause visibility checks)
constexpr uintptr_t G_HUD_MANAGER         = 0x0999ABD8;
constexpr uintptr_t FN_HUD_STATE_METHOD   = 0x04DF8430;
constexpr uint32_t  HUD_QUICK_SELECT      = 0x2C790E9Cu; // Shared quick-select wheel (weapons / vehicle / radio)
constexpr uint32_t  HUD_QS_AUDIO_MENU     = 0x9A00EF05u; // joaat("inventory_audio_menu")
constexpr uint32_t  HUD_QS_AUDIO_MENU_ALT = 0x392E6CCBu; // companion audio/radio quick-select page (0x141176480)
constexpr uint32_t  HUD_PAUSE_MENU        = 0x01C46AD2u;
constexpr uint32_t  HUD_CELLPHONE         = 0xC44A10D7u; // joaat("cellphone")

// Native In-Game Phone Home Grid & Launch Hooks (GTA VI Xbox Series 1.0.2.1)
constexpr uintptr_t FN_HUD_LOCK             = 0x00004B40;
constexpr uintptr_t FN_HUD_UNLOCK           = 0x04D9DAB0;
constexpr uintptr_t G_HUD_LOCK_OBJ          = 0x0AAD44E0;
constexpr uintptr_t G_PHONE_BINDING_TABLE   = 0x09E24948;
constexpr uintptr_t FN_PHONE_RESOLVE_HANDLE = 0x01540FD0;
constexpr uintptr_t FN_PHONE_REG_OBJ        = 0x044CCEE0;
constexpr uintptr_t FN_PHONE_UNREG_OBJ      = 0x044CE460;
constexpr uintptr_t FN_PHONE_NOTIFY_CLEARED = 0x044CC860;
constexpr uintptr_t FN_PHONE_CREATE_TEXT    = 0x037589B0;
constexpr uintptr_t FN_PHONE_EVENT_PEEK     = 0x044D1130;
constexpr uintptr_t FN_PHONE_NEW_OBJ        = 0x007CD470;
constexpr uintptr_t FN_PHONE_ARRAY_STORE    = 0x03DFDBB0;
constexpr uintptr_t FN_PHONE_FIELD_IMPL     = 0x01517F10;
constexpr uintptr_t FN_PHONE_APPENDED_IMPL  = 0x044D1310;

constexpr uint8_t PRO_PHONE_REG[5]          = { 0x56, 0x48, 0x83, 0xEC, 0x30 };
constexpr uint8_t PRO_PHONE_UNREG[5]        = { 0x56, 0x48, 0x83, 0xEC, 0x30 };
constexpr uint8_t PRO_PHONE_CLEARED[6]      = { 0x56, 0x57, 0x48, 0x83, 0xEC, 0x28 };
constexpr uint8_t PRO_PHONE_TEXT[7]         = { 0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x30 };
constexpr uint8_t PRO_PHONE_EVENT_PEEK[6]   = { 0x56, 0x57, 0x48, 0x83, 0xEC, 0x28 };

// Native UI picture store & wallpaper override (GTA VI 1.0.2.1)
constexpr uintptr_t FN_PIC_CREATE_TEXTURE   = 0x0034BEB0;
constexpr uintptr_t FN_PIC_ALLOC            = 0x04F97130;
constexpr uintptr_t FN_PIC_MAKE_DICT        = 0x01D5A370;
constexpr uintptr_t FN_PIC_ADD_TEXTURE      = 0x05C061F0;
constexpr uintptr_t FN_PIC_REG_DICT         = 0x01D5A3E0;
constexpr uintptr_t FN_PIC_KEY_EXISTS       = 0x01D5A310;
constexpr uintptr_t FN_PIC_RELEASE_TEXTURE  = 0x04FB0380;
constexpr uintptr_t FN_PIC_STORE_LOOKUP     = 0x01A2FED0;
constexpr uintptr_t G_PIC_STORE             = 0x0AB42E88;
constexpr uintptr_t VT_PIC_STORE            = 0x061CF7C0;
constexpr uintptr_t FN_PIC_ASSET_OVERRIDE   = 0x04037A10;
constexpr uintptr_t FN_PIC_NATURAL_SIZE     = 0x015BE960;
constexpr uintptr_t FN_PHONE_NOTIFY_FIELD   = 0x044CC9A0;
constexpr uintptr_t FN_PHONE_CLEARED_IMPL   = 0x05A74BB0;
constexpr uintptr_t FN_WIDGET_SET_VISIBLE      = 0x00B844A0;
constexpr uintptr_t VT_WIDGET_TEXT_A           = 0x061A2C90;
constexpr uintptr_t VT_WIDGET_TEXT_B           = 0x061A38E0;
constexpr uintptr_t FN_PAD_DISABLE_CONTROL_IMPL = 0x04BED290;

// Local player ped & ECS outfit/wearable component #7 (for equipped headphones detection)
constexpr uintptr_t G_LOCAL_PLAYER_PED         = 0x0AB56E38;
constexpr uintptr_t G_ECS_STRIDE               = 0x0ABBEECC;
constexpr uintptr_t G_ECS_INDEX_TABLE          = 0x0ABBEED8;
constexpr uintptr_t G_ECS_COMP_POOL            = 0x0ABBEEE8;
constexpr uint32_t  HASH_HEADPHONES            = 0xBCC9A791u; // joaat("headphones")

constexpr uint8_t PRO_PIC_ASSET_OVERRIDE[5]    = { 0x41, 0x56, 0x56, 0x57, 0x53 };
constexpr uint8_t PRO_PIC_NATURAL_SIZE[5]      = { 0x56, 0x48, 0x83, 0xEC, 0x20 };
constexpr uint8_t PRO_PHONE_NOTIFY_FIELD[6]    = { 0x56, 0x57, 0x48, 0x83, 0xEC, 0x28 };
constexpr uint8_t PRO_WIDGET_SET_VISIBLE[5]    = { 0x56, 0x48, 0x83, 0xEC, 0x20 };
constexpr uint8_t PRO_PAD_DISABLE_CONTROL[16]  = {
    0x41, 0x57, 0x41, 0x56, 0x41, 0x54, 0x56, 0x57,
    0x55, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x44, 0x89
};

// Expected function prologues for build verification
constexpr uint8_t PRO_CREATE_STREAM[6]    = { 0x41, 0x56, 0x56, 0x57, 0x55, 0x53 };
constexpr uint8_t PRO_TEXT_RESOLVE[6]     = { 0x41, 0x57, 0x41, 0x56, 0x41, 0x55 };
constexpr uint8_t PRO_KEY[5]              = { 0x56, 0x48, 0x83, 0xEC, 0x50 };
constexpr uint8_t PRO_STREAM_KEY[6]       = { 0x56, 0x57, 0x48, 0x83, 0xEC, 0x38 };
constexpr uint8_t PRO_LOOKUP[5]           = { 0x56, 0x48, 0x83, 0xEC, 0x20 };
constexpr uint8_t PRO_LOADED[6]           = { 0x41, 0x57, 0x41, 0x56, 0x41, 0x55 };

// Raw unaligned memory helpers
inline uintptr_t rq(uintptr_t a) { uintptr_t v; std::memcpy(&v, reinterpret_cast<const void*>(a), sizeof(v)); return v; }
inline uint64_t  r64(uintptr_t a) { uint64_t v; std::memcpy(&v, reinterpret_cast<const void*>(a), sizeof(v)); return v; }
inline uint32_t  rd(uintptr_t a) { uint32_t v; std::memcpy(&v, reinterpret_cast<const void*>(a), sizeof(v)); return v; }
inline uint16_t  rw(uintptr_t a) { uint16_t v; std::memcpy(&v, reinterpret_cast<const void*>(a), sizeof(v)); return v; }
inline uint8_t   rb(uintptr_t a) { return *reinterpret_cast<const uint8_t*>(a); }
inline float     rf(uintptr_t a) { float v; std::memcpy(&v, reinterpret_cast<const void*>(a), sizeof(v)); return v; }

inline void wq(uintptr_t a, uintptr_t v) { std::memcpy(reinterpret_cast<void*>(a), &v, sizeof(v)); }
inline void w64(uintptr_t a, uint64_t v) { std::memcpy(reinterpret_cast<void*>(a), &v, sizeof(v)); }
inline void wd(uintptr_t a, uint32_t v)  { std::memcpy(reinterpret_cast<void*>(a), &v, sizeof(v)); }
inline void ww(uintptr_t a, uint16_t v)  { std::memcpy(reinterpret_cast<void*>(a), &v, sizeof(v)); }
inline void wb(uintptr_t a, uint8_t v)   { *reinterpret_cast<uint8_t*>(a) = v; }

inline bool mem_readable(uintptr_t addr, size_t len) {
    if (addr < 0x10000) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(reinterpret_cast<LPCVOID>(addr), &mbi, sizeof(mbi))) return false;
    if (mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
    uintptr_t end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    return addr + len <= end;
}

inline bool fast_ptr_ok(uintptr_t addr) {
    return addr >= 0x10000ULL && addr < 0x00007FFFFFFFFFFFULL;
}

inline uintptr_t radio_object(uintptr_t image) {
    if (!image) return 0;
    uintptr_t r = rq(image + GLOBAL_RADIO_RVA);
    if (!fast_ptr_ok(r)) return 0;
    // Cache validated radio object address to avoid VirtualQuery kernel syscalls on every poll
    static std::atomic<uintptr_t> s_cached_r{0};
    if (r != s_cached_r.load(std::memory_order_acquire)) {
        if (!mem_readable(r, 0x1008)) return 0;
        if (rq(r) != image + RADIO_VTABLE_RVA) return 0;
        s_cached_r.store(r, std::memory_order_release);
        return r;
    }
    if (rq(r) != image + RADIO_VTABLE_RVA) {
        s_cached_r.store(0, std::memory_order_release);
        return 0;
    }
    return r;
}

inline uint32_t station_count(uintptr_t r) { return rd(r + O_STATION_COUNT); }
inline uint32_t wheel_count(uintptr_t r)   { return rd(r + O_WHEEL_COUNT); }
inline uintptr_t station_at(uintptr_t r, size_t i) { return rq(r + O_STATION_LIST + 8 * i); }
inline uintptr_t current_station(uintptr_t r) { return rq(r + O_CUR_STATION); }
inline bool radio_on(uintptr_t r) { return rb(r + O_RADIO_ON) == 1; }

inline uint32_t station_hash(uintptr_t st) {
    uintptr_t a = rq(st + ST_ASSET);
    return a ? rd(a + AS_HASH) : 0;
}

inline void set_changed(uintptr_t r) {
    wd(r + O_CHANGE_FLAG, 0x00010001u);
}

inline uintptr_t player_headphone_emitter(uintptr_t image, uintptr_t r) {
    if (!image || !r) return 0;
    uintptr_t ped = rq(image + G_LOCAL_PLAYER_PED);
    if (!fast_ptr_ok(ped) || !mem_readable(ped + 0x20u, 8)) return 0;
    uintptr_t p20 = rq(ped + 0x20u);
    uint64_t key = 0;
    if (fast_ptr_ok(p20) && mem_readable(p20 + 0x60u, 8)) {
        key = r64(p20 + 0x60u);
    }
    uint32_t groups = rd(r + O_PED_EMITTERS_N);
    uintptr_t tab = rq(r + O_PED_EMITTERS_TAB);
    if (groups == 0 || groups > 4096 || (groups & (groups - 1u)) != 0 || !fast_ptr_ok(tab)) return 0;

    // Exact read-only SwissTable probe matching GTA VI's 0x144FD4620 (group stride 0x110, 16x16B slots)
    const uint32_t mask = groups - 1u;
    const uint8_t h2 = static_cast<uint8_t>(key & 0x7Fu);
    uint32_t gidx = (static_cast<uint32_t>(key) >> 7) & mask;
    for (uint32_t probe = 0; probe < groups; ++probe) {
        uintptr_t grp = tab + static_cast<size_t>((gidx + probe) & mask) * 0x110u;
        if (!mem_readable(grp, 0x110u)) return 0;
        bool has_empty = false;
        for (uint32_t s = 0; s < 16u; ++s) {
            uint8_t ctrl = rb(grp + s);
            if (ctrl == 0x80u) {
                has_empty = true;
            } else if (ctrl == h2) {
                uintptr_t slot = grp + 0x10u + static_cast<size_t>(s) * 0x10u;
                if (r64(slot) == key) {
                    uintptr_t em = rq(slot + 8u);
                    return (fast_ptr_ok(em) && mem_readable(em, 0x3E0u)) ? em : 0;
                }
            }
        }
        if (has_empty) break;
    }
    return 0;
}

inline uintptr_t player_veh_emitter(uintptr_t image, uintptr_t r) {
    uintptr_t veh = rq(r + O_PLAYER_VEH);
    if (!veh) return 0;
    using Fn = uintptr_t(__stdcall*)(uintptr_t, uint32_t, uint32_t);
    auto fn = reinterpret_cast<Fn>(image + FN_VEH_EMITTER);
    return fn(veh, 1, 0);
}

// Mirrors GTA VI's 0x144FD4560: active on-foot headphone emitter takes priority, then vehicle emitter,
// falling back to the off headphone emitter when on foot so wheel hover still sees the tuned station.
inline uintptr_t player_emitter(uintptr_t image, uintptr_t r) {
    uintptr_t hp = player_headphone_emitter(image, r);
    if (hp && rb(hp + EM_HEADPHONE_ON) != 0) return hp;
    uintptr_t veh = player_veh_emitter(image, r);
    if (veh) return veh;
    return hp;
}

inline uintptr_t player_station_playing(uintptr_t image, uintptr_t r) {
    uintptr_t hp = player_headphone_emitter(image, r);
    if (hp && rb(hp + EM_HEADPHONE_ON) != 0) {
        return (rd(hp + EM_STATE) == 2) ? rq(hp + EM_STATION) : 0;
    }
    uintptr_t veh = player_veh_emitter(image, r);
    if (veh) return (rd(veh + EM_STATE) == 2) ? rq(veh + EM_STATION) : 0;
    if (hp) return 0; // On-foot headphone emitter exists and is explicitly OFF
    return current_station(r);
}

inline uintptr_t player_station_tuned(uintptr_t image, uintptr_t r) {
    uintptr_t em = player_emitter(image, r);
    if (em) return rq(em + EM_STATION);
    return current_station(r);
}

} // namespace lr::game
