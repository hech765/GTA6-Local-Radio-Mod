#include "phone_ui.hpp"
#include "engine_hooks.hpp"

#include <objidl.h>
#include <gdiplus.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace lr {
namespace {

using namespace Gdiplus;

// ---- Dynamic XInput (no static link dependency) ----
struct XInputGamepadMini {
    WORD  buttons;
    BYTE  left_trigger;
    BYTE  right_trigger;
    SHORT thumb_lx;
    SHORT thumb_ly;
    SHORT thumb_rx;
    SHORT thumb_ry;
};
struct XInputStateMini {
    DWORD packet_number;
    XInputGamepadMini gamepad;
};
using XInputGetStateFn = DWORD(WINAPI*)(DWORD, XInputStateMini*);

constexpr WORD kPadUp    = 0x0001;
constexpr WORD kPadDown  = 0x0002;
constexpr WORD kPadLeft  = 0x0004;
constexpr WORD kPadRight = 0x0008;
constexpr WORD kPadLB    = 0x0100;
constexpr WORD kPadRB    = 0x0200;
constexpr WORD kPadA     = 0x1000;
constexpr WORD kPadB     = 0x2000;
constexpr WORD kPadX     = 0x4000;
constexpr WORD kPadY     = 0x8000;

XInputGetStateFn load_xinput_fn() {
    static XInputGetStateFn fn = []() -> XInputGetStateFn {
        HMODULE mod = LoadLibraryW(L"xinput1_4.dll");
        if (!mod) mod = LoadLibraryW(L"xinput1_3.dll");
        if (!mod) mod = LoadLibraryW(L"xinput9_1_0.dll");
        if (!mod) return nullptr;
        return reinterpret_cast<XInputGetStateFn>(GetProcAddress(mod, "XInputGetState"));
    }();
    return fn;
}

WORD poll_xinput_buttons(XInputGetStateFn fn) {
    if (!fn) return 0;
    XInputStateMini st{};
    for (DWORD i = 0; i < 4; ++i) {
        if (fn(i, &st) == ERROR_SUCCESS) {
            return st.gamepad.buttons;
        }
    }
    return 0;
}

// ---- Find main game window ----
struct FindWinCtx {
    DWORD pid = 0;
    HWND best = nullptr;
    int64_t best_area = 0;
};

BOOL CALLBACK enum_win_proc(HWND hwnd, LPARAM lparam) {
    auto* ctx = reinterpret_cast<FindWinCtx*>(lparam);
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != ctx->pid) return TRUE;
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) return TRUE;
    if (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) return TRUE;
    RECT rc{};
    if (!GetClientRect(hwnd, &rc)) return TRUE;
    int64_t w = rc.right - rc.left;
    int64_t h = rc.bottom - rc.top;
    if (w < 320 || h < 200) return TRUE;
    if (w * h > ctx->best_area) {
        ctx->best_area = w * h;
        ctx->best = hwnd;
    }
    return TRUE;
}

HWND find_game_hwnd(HWND& cached, DWORD pid) {
    auto valid = [&](HWND h) {
        if (!h || !IsWindow(h) || !IsWindowVisible(h) || IsIconic(h)) return false;
        DWORD p = 0;
        GetWindowThreadProcessId(h, &p);
        if (p != pid) return false;
        if (GetWindowLongPtrW(h, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) return false;
        RECT rc{};
        return GetClientRect(h, &rc) && (rc.right - rc.left) >= 320 && (rc.bottom - rc.top) >= 200;
    };
    HWND fg = GetForegroundWindow();
    if (valid(fg)) { cached = fg; return fg; }
    if (valid(cached)) return cached;
    FindWinCtx ctx{ pid, nullptr, 0 };
    EnumWindows(enum_win_proc, reinterpret_cast<LPARAM>(&ctx));
    cached = ctx.best;
    return cached;
}

// ---- Lightweight GWLP_WNDPROC subclass for full keyboard isolation while Music is open ----
std::atomic<bool> g_app_open_hook{false};
std::atomic<bool> g_typing_active{false};
std::atomic<bool> g_esc_pressed{false};
std::atomic<bool> g_saw_wm_keydown{false};
std::atomic<int>  g_toggle_vk_hook{VK_F8};
std::atomic<WNDPROC> g_orig_wndproc{nullptr};
HWND g_subclassed_hwnd = nullptr;

std::mutex g_input_mu;
std::vector<wchar_t> g_typed_chars;
std::vector<uint32_t> g_typing_keys; // VK_BACK, VK_RETURN, VK_ESCAPE

bool should_passthrough_vk(WPARAM wp) {
    if (static_cast<int>(wp) == g_toggle_vk_hook.load(std::memory_order_relaxed)) return true;
    bool alt = (GetKeyState(VK_MENU) & 0x8000) != 0;
    if (alt && (wp == VK_F4 || wp == VK_TAB)) return true;
    return false;
}

void push_unicode_for_vk(WPARAM wp, LPARAM lp) {
    BYTE kb[256]{};
    if (!GetKeyboardState(kb)) return;
    // Ensure live Shift/Caps state is reflected even on subclassed SDL3 windows
    if (GetAsyncKeyState(VK_SHIFT) & 0x8000) kb[VK_SHIFT] |= 0x80;
    if (GetAsyncKeyState(VK_LSHIFT) & 0x8000) kb[VK_LSHIFT] |= 0x80;
    if (GetAsyncKeyState(VK_RSHIFT) & 0x8000) kb[VK_RSHIFT] |= 0x80;
    if (GetKeyState(VK_CAPITAL) & 0x0001) kb[VK_CAPITAL] |= 0x01;
    UINT scan = static_cast<UINT>((lp >> 16) & 0xFF);
    wchar_t buf[8]{};
    int n = ToUnicode(static_cast<UINT>(wp), scan, kb, buf, 8, 0);
    if (n > 0) {
        std::lock_guard<std::mutex> lk(g_input_mu);
        for (int i = 0; i < n && g_typed_chars.size() < 64; ++i) {
            if (buf[i] >= 0x20 && buf[i] != 0x7F) {
                g_typed_chars.push_back(buf[i]);
            }
        }
    }
}

LRESULT CALLBACK phone_game_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    WNDPROC orig = g_orig_wndproc.load(std::memory_order_acquire);
    if (!g_app_open_hook.load(std::memory_order_relaxed)) {
        return orig ? CallWindowProcW(orig, hwnd, msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
    }

    // Block ALL keyboard raw input key-downs (including W/A/S/D, Esc, Space, Tab) while Music is open.
    // Let key-ups (RI_KEY_BREAK) pass through so already-held keys never stick.
    if (msg == WM_INPUT) {
        RAWINPUT ri{};
        UINT sz = sizeof(ri);
        if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lp), RID_INPUT, &ri, &sz, sizeof(RAWINPUTHEADER)) != static_cast<UINT>(-1) &&
            ri.header.dwType == RIM_TYPEKEYBOARD) {
            bool is_up = (ri.data.keyboard.Flags & RI_KEY_BREAK) != 0;
            USHORT vk = ri.data.keyboard.VKey;
            if (!is_up && !should_passthrough_vk(vk)) {
                if (g_typing_active.load(std::memory_order_relaxed)) {
                    // Fallback only if the host window uses RIDEV_NOLEGACY (no WM_KEYDOWN delivered)
                    if (!g_saw_wm_keydown.load(std::memory_order_relaxed)) {
                        if (vk == VK_BACK || vk == VK_RETURN || vk == VK_ESCAPE) {
                            std::lock_guard<std::mutex> lk(g_input_mu);
                            if (g_typing_keys.size() < 32) g_typing_keys.push_back(vk);
                        } else {
                            push_unicode_for_vk(vk, static_cast<LPARAM>(ri.data.keyboard.MakeCode) << 16);
                        }
                    }
                } else if (vk == VK_ESCAPE) {
                    g_esc_pressed.store(true, std::memory_order_release);
                }
                return 0;
            }
        }
        return orig ? CallWindowProcW(orig, hwnd, msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
    }

    if (msg == WM_CHAR || msg == WM_SYSCHAR || msg == WM_UNICHAR || msg == WM_DEADCHAR) {
        return 0;
    }

    if (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) {
        g_saw_wm_keydown.store(true, std::memory_order_relaxed);
        if (should_passthrough_vk(wp)) {
            return orig ? CallWindowProcW(orig, hwnd, msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
        }
        if (g_typing_active.load(std::memory_order_relaxed)) {
            if (wp == VK_BACK || wp == VK_RETURN || wp == VK_ESCAPE) {
                std::lock_guard<std::mutex> lk(g_input_mu);
                if (g_typing_keys.size() < 32) g_typing_keys.push_back(static_cast<uint32_t>(wp));
            } else {
                push_unicode_for_vk(wp, lp);
            }
            return 0;
        }
        if (wp == VK_ESCAPE) {
            g_esc_pressed.store(true, std::memory_order_release);
        }
        // Swallow all key-downs while browsing Music so W/A/S/D/Space/Esc/Tab never reach the game
        return 0;
    }

    // Let WM_KEYUP / WM_SYSKEYUP pass through (except ESC) so keys pressed before opening release cleanly
    if ((msg == WM_KEYUP || msg == WM_SYSKEYUP) && wp == VK_ESCAPE) {
        return 0;
    }

    return orig ? CallWindowProcW(orig, hwnd, msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
}

void install_game_subclass(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return;
    if (g_subclassed_hwnd == hwnd && g_orig_wndproc.load(std::memory_order_acquire) != nullptr) return;
    if (g_subclassed_hwnd && g_subclassed_hwnd != hwnd) {
        WNDPROC old = g_orig_wndproc.exchange(nullptr, std::memory_order_acq_rel);
        if (old && IsWindow(g_subclassed_hwnd)) {
            SetWindowLongPtrW(g_subclassed_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(old));
        }
        g_subclassed_hwnd = nullptr;
    }
    SetLastError(0);
    LONG_PTR prev = SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&phone_game_wndproc));
    if (prev != 0 || GetLastError() == 0) {
        g_orig_wndproc.store(reinterpret_cast<WNDPROC>(prev), std::memory_order_release);
        g_subclassed_hwnd = hwnd;
        Logger::write("phone-ui: subclassed game hwnd=0x%llX (orig=0x%llX)",
                      static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(hwnd)),
                      static_cast<unsigned long long>(static_cast<uintptr_t>(prev)));
    }
}

void remove_game_subclass() {
    g_typing_active.store(false, std::memory_order_release);
    g_app_open_hook.store(false, std::memory_order_release);
    WNDPROC old = g_orig_wndproc.exchange(nullptr, std::memory_order_acq_rel);
    if (old && g_subclassed_hwnd && IsWindow(g_subclassed_hwnd)) {
        SetWindowLongPtrW(g_subclassed_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(old));
    }
    g_subclassed_hwnd = nullptr;
}

void clear_typing_queues() {
    std::lock_guard<std::mutex> lk(g_input_mu);
    g_typed_chars.clear();
    g_typing_keys.clear();
}

// ---- Offscreen 512x1024 DIB surface ----
struct PhoneSurface {
    HDC mem_dc = nullptr;
    HBITMAP bmp = nullptr;
    HBITMAP old_bmp = nullptr;
    uint8_t* bits = nullptr;
    int w = 0;
    int h = 0;

    void destroy() {
        if (mem_dc) {
            if (old_bmp) SelectObject(mem_dc, old_bmp);
            if (bmp) DeleteObject(bmp);
            DeleteDC(mem_dc);
        }
        mem_dc = nullptr; bmp = nullptr; old_bmp = nullptr; bits = nullptr; w = h = 0;
    }

    bool ensure(int nw, int nh) {
        if (nw <= 0 || nh <= 0) return false;
        if (mem_dc && bits && w == nw && h == nh) return true;
        destroy();
        HDC sdc = GetDC(nullptr);
        mem_dc = CreateCompatibleDC(sdc);
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = nw;
        bi.bmiHeader.biHeight = -nh; // top-down
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        void* raw = nullptr;
        bmp = CreateDIBSection(sdc, &bi, DIB_RGB_COLORS, &raw, nullptr, 0);
        ReleaseDC(nullptr, sdc);
        if (!mem_dc || !bmp || !raw) { destroy(); return false; }
        old_bmp = static_cast<HBITMAP>(SelectObject(mem_dc, bmp));
        bits = static_cast<uint8_t*>(raw);
        w = nw;
        h = nh;
        return true;
    }

    void swizzle_bgra_to_rgba(std::vector<uint8_t>& dst) const {
        const size_t px_count = static_cast<size_t>(w) * static_cast<size_t>(h);
        if (dst.size() != px_count * 4) dst.resize(px_count * 4);
        const uint32_t* src = reinterpret_cast<const uint32_t*>(bits);
        uint32_t* out = reinterpret_cast<uint32_t*>(dst.data());
        // Fast 32-bit BGRA -> opaque RGBA word swap
        for (size_t i = 0; i < px_count; ++i) {
            uint32_t p = src[i];
            out[i] = 0xFF000000u | ((p & 0x000000FFu) << 16) | (p & 0x0000FF00u) | ((p & 0x00FF0000u) >> 16);
        }
    }

    ~PhoneSurface() { destroy(); }
};

// ---- Drawing helpers ----
void add_rrect(GraphicsPath& path, float x, float y, float w, float h, float r) {
    r = std::min(r, std::min(w, h) * 0.5f);
    if (r <= 0.5f) { path.AddRectangle(RectF(x, y, w, h)); return; }
    float d = r * 2.0f;
    path.AddArc(x, y, d, d, 180.0f, 90.0f);
    path.AddArc(x + w - d, y, d, d, 270.0f, 90.0f);
    path.AddArc(x + w - d, y + h - d, d, d, 0.0f, 90.0f);
    path.AddArc(x, y + h - d, d, d, 90.0f, 90.0f);
    path.CloseFigure();
}

void fill_rrect(Graphics& g, Color col, float x, float y, float w, float h, float r) {
    SolidBrush br(col);
    GraphicsPath p;
    add_rrect(p, x, y, w, h, r);
    g.FillPath(&br, &p);
}

void draw_rrect(Graphics& g, Color col, float thickness, float x, float y, float w, float h, float r) {
    Pen pen(col, thickness);
    GraphicsPath p;
    add_rrect(p, x, y, w, h, r);
    g.DrawPath(&pen, &p);
}

void draw_focus_rrect(Graphics& g, float x, float y, float w, float h, float r, Color fill_col) {
    fill_rrect(g, fill_col, x, y, w, h, r);
    // Crisp glowing emerald focus ring
    draw_rrect(g, Color(90, 29, 185, 84), 5.0f, x - 1.0f, y - 1.0f, w + 2.0f, h + 2.0f, r + 1.0f);
    draw_rrect(g, Color(255, 48, 212, 126), 2.4f, x, y, w, h, r);
}

void draw_headphone_logo(Graphics& g, float x, float y, float sz) {
    // Crisp dark-teal circular badge + white studio headphones (NOT Spotify)
    SolidBrush badge(Color(255, 24, 42, 58));
    g.FillEllipse(&badge, x, y, sz, sz);
    Pen ring(Color(220, 48, 212, 126), std::max(1.8f, sz * 0.06f));
    g.DrawEllipse(&ring, x + 1.0f, y + 1.0f, sz - 2.0f, sz - 2.0f);

    Pen band(Color(255, 248, 250, 254), std::max(2.2f, sz * 0.11f));
    band.SetStartCap(LineCapRound);
    band.SetEndCap(LineCapRound);
    g.DrawArc(&band, x + sz * 0.22f, y + sz * 0.20f, sz * 0.56f, sz * 0.56f, 180.0f, 180.0f);

    fill_rrect(g, Color(255, 248, 250, 254), x + sz * 0.18f, y + sz * 0.48f, sz * 0.16f, sz * 0.30f, sz * 0.07f);
    fill_rrect(g, Color(255, 248, 250, 254), x + sz * 0.66f, y + sz * 0.48f, sz * 0.16f, sz * 0.30f, sz * 0.07f);
    fill_rrect(g, Color(255, 48, 212, 126),  x + sz * 0.31f, y + sz * 0.52f, sz * 0.06f, sz * 0.22f, sz * 0.03f);
    fill_rrect(g, Color(255, 48, 212, 126),  x + sz * 0.63f, y + sz * 0.52f, sz * 0.06f, sz * 0.22f, sz * 0.03f);
}

std::wstring fmt_time_w(int sec, bool valid) {
    if (!valid || sec < 0) return L"--:--";
    wchar_t b[24];
    std::swprintf(b, std::size(b), L"%d:%02d", sec / 60, sec % 60);
    return b;
}

std::wstring trunc_w(const std::string& utf8, size_t max_chars) {
    std::wstring w = utf8_to_wide(utf8);
    if (w.size() > max_chars && max_chars >= 3) {
        w.resize(max_chars - 1);
        w.push_back(L'\x2026');
    }
    return w;
}

void pop_utf8_char(std::string& s) {
    if (s.empty()) return;
    while (!s.empty() && (static_cast<unsigned char>(s.back()) & 0xC0) == 0x80) {
        s.pop_back();
    }
    if (!s.empty()) s.pop_back();
}

// ---- Phone app navigation & state ----
struct PhoneAppState {
    int tab = 0; // 0 = Search, 1 = Playlists, 2 = Queue
    bool albums_mode = false;
    bool in_album_view = false;
    int open_playlist_idx = -1; // >=0 when viewing inside a saved playlist

    bool typing_search = false;
    bool typing_new_pl = false;
    std::string search_text;
    std::string new_pl_text;

    int focus = 0;
    int scroll = 0;

    void set_typing(bool search, bool new_pl) {
        typing_search = search;
        typing_new_pl = new_pl;
        bool active = search || new_pl;
        if (active) clear_typing_queues();
        g_typing_active.store(active, std::memory_order_release);
    }

    int item_count(const PhoneUiSnapshot& snap) const {
        if (tab == 0) {
            if (in_album_view) {
                return 4 + static_cast<int>(snap.album_tracks.size()); // 0=search, 1=filter, 2=Play All, 3=Save PL, 4+=tracks
            }
            return 2 + static_cast<int>(snap.search_results.size()); // 0=search, 1=filter, 2+=results
        }
        if (tab == 1) {
            if (open_playlist_idx >= 0 && open_playlist_idx < static_cast<int>(snap.playlists.size())) {
                int extra = (snap.playlists.size() > 1) ? 2 : 1; // 0=Play All, [1=Delete PL], tracks...
                return extra + static_cast<int>(snap.playlists[static_cast<size_t>(open_playlist_idx)].tracks.size());
            }
            return 1 + static_cast<int>(snap.playlists.size()); // 0=+New Playlist, 1+=playlists
        }
        return static_cast<int>(snap.queue.size());
    }

    void clamp_focus(const PhoneUiSnapshot& snap) {
        int n = item_count(snap);
        if (n <= 0) {
            focus = 0;
            scroll = 0;
        } else {
            focus = std::clamp(focus, 0, n - 1);
        }
    }

    void reset_for_open() {
        set_typing(false, false);
        if (focus < 0) focus = 0;
        scroll = 0;
    }

    // Returns true if the app itself should close.
    bool handle_back(PhoneMusic* music) {
        if (typing_search || typing_new_pl) {
            set_typing(false, false);
            return false;
        }
        if (tab == 0 && in_album_view) {
            in_album_view = false;
            focus = 2;
            scroll = 0;
            if (music) music->clear_album_detail();
            return false;
        }
        if (tab == 1 && open_playlist_idx >= 0) {
            focus = 1 + open_playlist_idx;
            open_playlist_idx = -1;
            scroll = 0;
            return false;
        }
        return true;
    }

    void handle_tab_switch(int dir, PhoneMusic* music, const PhoneUiSnapshot& snap) {
        if (tab == 0 && !in_album_view && focus == 1) {
            albums_mode = !albums_mode;
            scroll = 0;
            if (music && !trim(search_text).empty()) {
                music->request_search(search_text, albums_mode);
            }
            return;
        }
        tab = (tab + dir + 3) % 3;
        focus = 0;
        scroll = 0;
        if (tab != 1) open_playlist_idx = -1;
        clamp_focus(snap);
    }

    void handle_enter(PhoneMusic* music, const PhoneUiSnapshot& snap) {
        if (!music) return;
        if (tab == 0) {
            if (focus == 0) {
                set_typing(true, false);
                return;
            }
            if (focus == 1) {
                albums_mode = !albums_mode;
                in_album_view = false;
                scroll = 0;
                if (!trim(search_text).empty()) music->request_search(search_text, albums_mode);
                return;
            }
            if (in_album_view) {
                if (focus == 2) {
                    if (!snap.album_tracks.empty()) music->play_tracks(snap.album_tracks, 0);
                } else if (focus == 3) {
                    if (!snap.album_tracks.empty()) music->save_album_as_playlist(snap.album_title, snap.album_tracks);
                } else {
                    size_t idx = static_cast<size_t>(focus - 4);
                    if (idx < snap.album_tracks.size()) music->play_tracks(snap.album_tracks, idx);
                }
                return;
            }
            size_t idx = static_cast<size_t>(focus - 2);
            if (idx < snap.search_results.size()) {
                const auto& r = snap.search_results[idx];
                if (r.is_album) {
                    in_album_view = true;
                    focus = 2;
                    scroll = 0;
                    music->request_album_detail(r.id, r.title, r.artist, r.cover_url);
                } else {
                    PhoneTrack pt{ r.id, r.title, r.artist, r.cover_url, r.duration_seconds };
                    music->play_track_now(pt);
                }
            }
            return;
        }

        if (tab == 1) {
            if (open_playlist_idx >= 0 && open_playlist_idx < static_cast<int>(snap.playlists.size())) {
                bool can_del = snap.playlists.size() > 1;
                if (focus == 0) {
                    music->play_playlist(static_cast<size_t>(open_playlist_idx), 0);
                    return;
                }
                if (can_del && focus == 1) {
                    music->delete_playlist(static_cast<size_t>(open_playlist_idx));
                    open_playlist_idx = -1;
                    focus = 0;
                    scroll = 0;
                    return;
                }
                int track_start = can_del ? 2 : 1;
                size_t tidx = static_cast<size_t>(focus - track_start);
                const auto& pl = snap.playlists[static_cast<size_t>(open_playlist_idx)];
                if (tidx < pl.tracks.size()) {
                    music->play_playlist(static_cast<size_t>(open_playlist_idx), tidx);
                }
                return;
            }

            if (focus == 0) {
                new_pl_text.clear();
                set_typing(false, true);
                return;
            }
            size_t pidx = static_cast<size_t>(focus - 1);
            if (pidx < snap.playlists.size()) {
                open_playlist_idx = static_cast<int>(pidx);
                music->set_active_playlist(pidx);
                focus = 0;
                scroll = 0;
            }
            return;
        }

        // Queue tab
        size_t qidx = static_cast<size_t>(focus);
        if (qidx < snap.queue.size()) {
            music->play_queue_index(qidx);
        }
    }

    void handle_enqueue(PhoneMusic* music, const PhoneUiSnapshot& snap) {
        if (!music) return;
        if (tab == 0) {
            if (in_album_view) {
                if (focus >= 4) {
                    size_t idx = static_cast<size_t>(focus - 4);
                    if (idx < snap.album_tracks.size()) {
                        music->enqueue_track(snap.album_tracks[idx]);
                    }
                }
            } else if (focus >= 2) {
                size_t idx = static_cast<size_t>(focus - 2);
                if (idx < snap.search_results.size()) {
                    const auto& r = snap.search_results[idx];
                    if (!r.is_album) {
                        PhoneTrack pt{ r.id, r.title, r.artist, r.cover_url, r.duration_seconds };
                        music->enqueue_track(pt);
                    }
                }
            }
        } else if (tab == 1 && open_playlist_idx >= 0 &&
                   open_playlist_idx < static_cast<int>(snap.playlists.size())) {
            bool can_del = snap.playlists.size() > 1;
            int track_start = can_del ? 2 : 1;
            if (focus >= track_start) {
                size_t tidx = static_cast<size_t>(focus - track_start);
                const auto& pl = snap.playlists[static_cast<size_t>(open_playlist_idx)];
                if (tidx < pl.tracks.size()) {
                    music->enqueue_track(pl.tracks[tidx]);
                }
            }
        }
    }

    void handle_quick_add(PhoneMusic* music, const PhoneUiSnapshot& snap) {
        if (!music) return;
        if (tab == 0) {
            if (in_album_view) {
                if (focus >= 4) {
                    size_t idx = static_cast<size_t>(focus - 4);
                    if (idx < snap.album_tracks.size()) {
                        music->add_track_to_playlist(snap.active_playlist_idx, snap.album_tracks[idx]);
                    }
                }
            } else if (focus >= 2) {
                size_t idx = static_cast<size_t>(focus - 2);
                if (idx < snap.search_results.size()) {
                    const auto& r = snap.search_results[idx];
                    if (r.is_album) {
                        in_album_view = true;
                        focus = 2;
                        scroll = 0;
                        music->request_album_detail(r.id, r.title, r.artist, r.cover_url);
                    } else {
                        PhoneTrack pt{ r.id, r.title, r.artist, r.cover_url, r.duration_seconds };
                        music->add_track_to_playlist(snap.active_playlist_idx, pt);
                    }
                }
            }
        } else if (tab == 1 && open_playlist_idx < 0 && focus >= 1) {
            size_t pidx = static_cast<size_t>(focus - 1);
            if (pidx < snap.playlists.size()) {
                music->play_playlist(pidx, 0);
            }
        }
    }

    void handle_delete_key(PhoneMusic* music, const PhoneUiSnapshot& snap) {
        if (!music) return;
        if (tab == 1 && open_playlist_idx >= 0 && open_playlist_idx < static_cast<int>(snap.playlists.size())) {
            bool can_del = snap.playlists.size() > 1;
            int track_start = can_del ? 2 : 1;
            if (focus >= track_start) {
                size_t tidx = static_cast<size_t>(focus - track_start);
                const auto& pl = snap.playlists[static_cast<size_t>(open_playlist_idx)];
                if (tidx < pl.tracks.size()) {
                    music->remove_track_from_playlist(static_cast<size_t>(open_playlist_idx), tidx);
                    if (focus > track_start && tidx + 1 == pl.tracks.size()) --focus;
                }
            }
        } else if (tab == 2 && !snap.queue.empty()) {
            size_t qidx = static_cast<size_t>(focus);
            if (qidx < snap.queue.size()) {
                music->remove_queue_index(qidx);
                if (focus > 0 && qidx + 1 == snap.queue.size()) --focus;
            }
        }
    }
};

struct PhoneGdiCache {
    std::unique_ptr<FontFamily> ff;
    std::unique_ptr<Font> f_hdr;
    std::unique_ptr<Font> f_tab;
    std::unique_ptr<Font> f_row;
    std::unique_ptr<Font> f_sub;
    std::unique_ptr<Font> f_btn;
    std::unique_ptr<Font> f_pill;
    std::unique_ptr<Font> f_key;
    std::unique_ptr<StringFormat> sf_l;
    std::unique_ptr<StringFormat> sf_c;
    std::unique_ptr<StringFormat> sf_r;

    void init() {
        if (ff) return;
        ff    = std::make_unique<FontFamily>(L"Segoe UI");
        f_hdr = std::make_unique<Font>(ff.get(), 29.0f, FontStyleBold, UnitPixel);
        f_tab = std::make_unique<Font>(ff.get(), 20.0f, FontStyleBold, UnitPixel);
        f_row = std::make_unique<Font>(ff.get(), 21.0f, FontStyleBold, UnitPixel);
        f_sub = std::make_unique<Font>(ff.get(), 17.0f, FontStyleRegular, UnitPixel);
        f_btn = std::make_unique<Font>(ff.get(), 17.5f, FontStyleBold, UnitPixel);
        f_pill= std::make_unique<Font>(ff.get(), 15.5f, FontStyleBold, UnitPixel);
        f_key = std::make_unique<Font>(ff.get(), 14.5f, FontStyleBold, UnitPixel);
        sf_l  = std::make_unique<StringFormat>(); sf_l->SetAlignment(StringAlignmentNear);   sf_l->SetLineAlignment(StringAlignmentCenter);
        sf_c  = std::make_unique<StringFormat>(); sf_c->SetAlignment(StringAlignmentCenter); sf_c->SetLineAlignment(StringAlignmentCenter);
        sf_r  = std::make_unique<StringFormat>(); sf_r->SetAlignment(StringAlignmentFar);    sf_r->SetLineAlignment(StringAlignmentCenter);
    }

    void reset() {
        sf_r.reset(); sf_c.reset(); sf_l.reset();
        f_key.reset(); f_pill.reset(); f_btn.reset(); f_sub.reset();
        f_row.reset(); f_tab.reset(); f_hdr.reset(); ff.reset();
    }
};

void draw_keycap(Graphics& g, const Font& font, const StringFormat& sf_c, const StringFormat& sf_l,
                 float& x, float y, const wchar_t* key, const wchar_t* label) {
    float kw = std::max(34.0f, static_cast<float>(std::wcslen(key)) * 10.0f + 14.0f);
    float lw = static_cast<float>(std::wcslen(label)) * 9.0f + 6.0f;
    fill_rrect(g, Color(255, 238, 242, 248), x, y + 1.0f, kw, 22.0f, 6.0f);
    SolidBrush brK(Color(255, 16, 18, 22));
    SolidBrush brL(Color(255, 224, 230, 240));
    g.DrawString(key, -1, &font, RectF(x, y, kw, 24.0f), &sf_c, &brK);
    g.DrawString(label, -1, &font, RectF(x + kw + 5.0f, y, lw, 24.0f), &sf_l, &brL);
    x += kw + lw + 10.0f;
}

// ---- Render 512x1024 native 3D phone-glass UI ----
void render_phone_screen(HDC dc, PhoneGdiCache& gc, PhoneAppState& st, const PhoneUiSnapshot& snap) {
    constexpr float W = static_cast<float>(engine::kPhoneScreenW); // 512

    st.clamp_focus(snap);
    gc.init();

    Graphics g(dc);
    g.SetSmoothingMode(SmoothingModeAntiAlias);
    g.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);

    const Color cBg(255, 13, 15, 19);
    const Color cStatus(255, 18, 20, 26);
    const Color cCard(255, 26, 29, 36);
    const Color cCardHi(255, 38, 43, 52);
    const Color cFocusBg(255, 26, 48, 38);
    const Color cGreen(255, 38, 212, 108);
    const Color cCyanBg(255, 26, 56, 74);
    const Color cCyanTxt(255, 128, 232, 255);
    const Color cPlBg(255, 25, 58, 40);
    const Color cWarnBg(255, 158, 48, 42);
    const Color cWarnCard(255, 68, 26, 24);
    const Color cWarnTxt(255, 255, 196, 118);
    const Color cWhite(255, 252, 253, 255);
    const Color cSub(255, 202, 210, 224);
    const Color cDim(255, 160, 170, 188);
    const Color cBorder(255, 62, 68, 82);

    g.Clear(cBg);

    // Subtle top status-bar tint so GTA VI's native white "8:17 am · 71°" stays crisp
    SolidBrush brStatus(cStatus);
    g.FillRectangle(&brStatus, 0.0f, 0.0f, W, 86.0f);
    Pen divPen(Color(200, 50, 56, 68), 1.5f);
    g.DrawLine(&divPen, 0.0f, 86.0f, W, 86.0f);

    Font& f_hdr  = *gc.f_hdr;
    Font& f_tab  = *gc.f_tab;
    Font& f_row  = *gc.f_row;
    Font& f_sub  = *gc.f_sub;
    Font& f_btn  = *gc.f_btn;
    Font& f_pill = *gc.f_pill;
    Font& f_key  = *gc.f_key;
    StringFormat& sf_l = *gc.sf_l;
    StringFormat& sf_c = *gc.sf_c;
    StringFormat& sf_r = *gc.sf_r;

    SolidBrush brW(cWhite), brSub(cSub), brDim(cDim), brGreen(cGreen), brCyan(cCyanTxt), brWarn(cWarnTxt), brDark(Color(255, 12, 14, 13));

    const float mx = 20.0f;
    const float mw = W - mx * 2.0f; // 472 px

    // ---- Header (y = 94) ----
    const float hy = 94.0f;
    draw_headphone_logo(g, mx, hy + 2.0f, 40.0f);
    g.DrawString(L"Music", -1, &f_hdr, RectF(mx + 50.0f, hy, 145.0f, 44.0f), &sf_l, &brW);

    std::wstring badge;
    Color badge_bg = cCardHi;
    SolidBrush* badge_fg = &brW;
    float bw = 136.0f;
    if (snap.now.in_vehicle) {
        badge = L"IN CAR";
        badge_bg = cGreen;
        badge_fg = &brDark;
        bw = 104.0f;
    } else if (snap.now.headphones_equipped) {
        badge = L"HEADPHONES";
        badge_bg = cGreen;
        badge_fg = &brDark;
        bw = 148.0f;
    } else {
        badge = L"NO HEADPHONES";
        badge_bg = cWarnBg;
        badge_fg = &brW;
        bw = 166.0f;
    }
    float bx = mx + mw - bw;
    fill_rrect(g, badge_bg, bx, hy + 7.0f, bw, 30.0f, 15.0f);
    g.DrawString(badge.c_str(), -1, &f_pill, RectF(bx, hy + 7.0f, bw, 30.0f), &sf_c, badge_fg);

    // ---- Tabs: Search | Playlists | Queue (y = 148) ----
    const float ty = 148.0f;
    const float th = 42.0f;
    const float tw = (mw - 16.0f) / 3.0f;
    const wchar_t* tnames[3] = { L"Search", L"Playlists", L"Queue" };
    for (int i = 0; i < 3; ++i) {
        float tx = mx + i * (tw + 8.0f);
        bool sel = (st.tab == i);
        fill_rrect(g, sel ? cGreen : cCard, tx, ty, tw, th, 21.0f);
        if (!sel) draw_rrect(g, cBorder, 1.4f, tx, ty, tw, th, 21.0f);
        g.DrawString(tnames[i], -1, &f_tab, RectF(tx, ty, tw, th), &sf_c, sel ? &brDark : &brW);
    }

    // ---- Content Area (y = 200 .. 708 if no-headphones banner else 730) ----
    float cy = 202.0f;
    const bool show_no_hp = snap.now.no_headphones_blocked;
    const float card_h = show_no_hp ? 228.0f : 196.0f;
    const float fy = 944.0f - card_h;
    const float content_bottom = fy - 12.0f;

    if (st.tab == 0) {
        // Focus 0: Search Box
        const float sbh = 48.0f;
        if (st.typing_search || st.focus == 0) {
            draw_focus_rrect(g, mx, cy, mw, sbh, 24.0f, cCardHi);
        } else {
            fill_rrect(g, cCard, mx, cy, mw, sbh, 24.0f);
            draw_rrect(g, cBorder, 1.5f, mx, cy, mw, sbh, 24.0f);
        }
        std::wstring sdisp;
        SolidBrush* sbr = &brW;
        if (st.search_text.empty()) {
            if (st.typing_search) {
                sdisp = L"|";
            } else {
                sdisp = L"Enter to search song or album...";
                sbr = &brSub;
            }
        } else {
            sdisp = trunc_w(st.search_text, 25) + (st.typing_search ? L"|" : L"");
        }
        g.DrawString(sdisp.c_str(), -1, &f_row, RectF(mx + 18.0f, cy, mw - 36.0f, sbh), &sf_l, sbr);
        cy += sbh + 10.0f;

        // Focus 1: Songs / Albums filter toggle + target playlist label
        const float fh = 36.0f;
        if (st.focus == 1) {
            draw_focus_rrect(g, mx - 4.0f, cy - 3.0f, mw + 8.0f, fh + 6.0f, 18.0f, Color(140, 26, 48, 38));
        }
        RectF f_song(mx, cy, 98.0f, fh);
        RectF f_alb(mx + 106.0f, cy, 106.0f, fh);
        fill_rrect(g, !st.albums_mode ? cWhite : cCard, f_song.X, f_song.Y, f_song.Width, f_song.Height, 18.0f);
        fill_rrect(g,  st.albums_mode ? cWhite : cCard, f_alb.X,  f_alb.Y,  f_alb.Width,  f_alb.Height,  18.0f);
        g.DrawString(L"Songs", -1, &f_btn, f_song, &sf_c, !st.albums_mode ? &brDark : &brW);
        g.DrawString(L"Albums", -1, &f_btn, f_alb, &sf_c,  st.albums_mode ? &brDark : &brW);

        if (snap.active_playlist_idx < snap.playlists.size()) {
            std::wstring plbl = L"TAB -> " + trunc_w(snap.playlists[snap.active_playlist_idx].name, 13);
            g.DrawString(plbl.c_str(), -1, &f_pill,
                         RectF(f_alb.X + f_alb.Width + 8.0f, cy, mw - (f_alb.X + f_alb.Width - mx) - 8.0f, fh),
                         &sf_r, &brSub);
        }
        cy += fh + 10.0f;

        if (st.in_album_view) {
            g.DrawString(trunc_w(snap.album_title, 26).c_str(), -1, &f_row,
                         RectF(mx + 2.0f, cy, mw - 4.0f, 28.0f), &sf_l, &brGreen);
            cy += 32.0f;

            float abw = (mw - 10.0f) * 0.5f;
            float abh = 40.0f;
            if (st.focus == 2) draw_focus_rrect(g, mx, cy, abw, abh, 20.0f, cGreen);
            else fill_rrect(g, cGreen, mx, cy, abw, abh, 20.0f);
            g.DrawString(L"Play All", -1, &f_btn, RectF(mx, cy, abw, abh), &sf_c, &brDark);

            float sbx = mx + abw + 10.0f;
            if (st.focus == 3) draw_focus_rrect(g, sbx, cy, abw, abh, 20.0f, cFocusBg);
            else {
                fill_rrect(g, cCardHi, sbx, cy, abw, abh, 20.0f);
                draw_rrect(g, cBorder, 1.4f, sbx, cy, abw, abh, 20.0f);
            }
            g.DrawString(L"+ Save Playlist", -1, &f_btn, RectF(sbx, cy, abw, abh), &sf_c, &brW);
            cy += abh + 10.0f;

            if (snap.album_busy) {
                g.DrawString(L"Loading album tracks...", -1, &f_row, RectF(mx, cy + 8.0f, mw, 32.0f), &sf_l, &brSub);
            } else {
                const float row_h = 62.0f;
                const float gap = 7.0f;
                int max_rows = std::max(1, static_cast<int>((content_bottom - cy) / (row_h + gap)));
                int sel_t = st.focus - 4;
                if (sel_t >= 0) {
                    if (sel_t < st.scroll) st.scroll = sel_t;
                    if (sel_t >= st.scroll + max_rows) st.scroll = sel_t - max_rows + 1;
                }
                int max_scroll = std::max(0, static_cast<int>(snap.album_tracks.size()) - max_rows);
                st.scroll = std::clamp(st.scroll, 0, max_scroll);

                for (int r = 0; r < max_rows && (st.scroll + r) < static_cast<int>(snap.album_tracks.size()); ++r) {
                    int idx = st.scroll + r;
                    const auto& t = snap.album_tracks[static_cast<size_t>(idx)];
                    float ry = cy + r * (row_h + gap);
                    bool focused = (st.focus == 4 + idx);
                    if (focused) draw_focus_rrect(g, mx, ry, mw, row_h, 13.0f, cFocusBg);
                    else fill_rrect(g, cCard, mx, ry, mw, row_h, 13.0f);

                    g.DrawString(trunc_w(t.title, 20).c_str(), -1, &f_row,
                                 RectF(mx + 14.0f, ry + 6.0f, mw - 144.0f, 27.0f), &sf_l, focused ? &brGreen : &brW);
                    std::string sub = t.artist + (t.duration_seconds > 0 ? (" · " + wide_to_utf8(fmt_time_w(t.duration_seconds, true))) : "");
                    g.DrawString(trunc_w(sub, 25).c_str(), -1, &f_sub,
                                 RectF(mx + 14.0f, ry + 34.0f, mw - 144.0f, 22.0f), &sf_l, &brSub);

                    // Visible +Q (Queue) and +PL (Playlist) pills
                    RectF qrc(mx + mw - 122.0f, ry + 14.0f, 52.0f, 34.0f);
                    RectF prc(mx + mw - 64.0f,  ry + 14.0f, 54.0f, 34.0f);
                    fill_rrect(g, cCyanBg, qrc.X, qrc.Y, qrc.Width, qrc.Height, 10.0f);
                    fill_rrect(g, cPlBg,   prc.X, prc.Y, prc.Width, prc.Height, 10.0f);
                    g.DrawString(L"+Q",  -1, &f_pill, qrc, &sf_c, &brCyan);
                    g.DrawString(L"+PL", -1, &f_pill, prc, &sf_c, &brGreen);
                }
            }
        } else if (snap.search_busy) {
            g.DrawString(L"Searching YouTube Music...", -1, &f_row, RectF(mx, cy + 20.0f, mw, 34.0f), &sf_l, &brGreen);
        } else if (!snap.search_err.empty()) {
            g.DrawString(trunc_w(snap.search_err, 36).c_str(), -1, &f_sub, RectF(mx, cy + 20.0f, mw, 34.0f), &sf_l, &brSub);
        } else if (snap.search_results.empty()) {
            g.DrawString(L"Press Enter above to search any song\nor album and build your playlists.",
                         -1, &f_sub, RectF(mx + 4.0f, cy + 18.0f, mw - 8.0f, 64.0f), &sf_l, &brSub);
            g.DrawString(L"Press Q on any song to Add to Queue,\nor TAB to save it to your active playlist.",
                         -1, &f_sub, RectF(mx + 4.0f, cy + 92.0f, mw - 8.0f, 64.0f), &sf_l, &brDim);
        } else {
            const float row_h = 66.0f;
            const float gap = 7.0f;
            int max_rows = std::max(1, static_cast<int>((content_bottom - cy) / (row_h + gap)));
            int sel_r = st.focus - 2;
            if (sel_r >= 0) {
                if (sel_r < st.scroll) st.scroll = sel_r;
                if (sel_r >= st.scroll + max_rows) st.scroll = sel_r - max_rows + 1;
            }
            int max_scroll = std::max(0, static_cast<int>(snap.search_results.size()) - max_rows);
            st.scroll = std::clamp(st.scroll, 0, max_scroll);

            for (int r = 0; r < max_rows && (st.scroll + r) < static_cast<int>(snap.search_results.size()); ++r) {
                int idx = st.scroll + r;
                const auto& item = snap.search_results[static_cast<size_t>(idx)];
                float ry = cy + r * (row_h + gap);
                bool focused = (st.focus == 2 + idx);
                if (focused) draw_focus_rrect(g, mx, ry, mw, row_h, 14.0f, cFocusBg);
                else fill_rrect(g, cCard, mx, ry, mw, row_h, 14.0f);

                float right_reserved = item.is_album ? 88.0f : 144.0f;
                g.DrawString(trunc_w(item.title, item.is_album ? 23 : 20).c_str(), -1, &f_row,
                             RectF(mx + 14.0f, ry + 7.0f, mw - right_reserved, 28.0f), &sf_l, focused ? &brGreen : &brW);
                std::string meta = item.artist;
                if (item.is_album && !item.album.empty()) meta += " (" + item.album + ")";
                else if (item.duration_seconds > 0) meta += " · " + wide_to_utf8(fmt_time_w(item.duration_seconds, true));
                g.DrawString(trunc_w(meta, item.is_album ? 28 : 24).c_str(), -1, &f_sub,
                             RectF(mx + 14.0f, ry + 36.0f, mw - right_reserved, 23.0f), &sf_l, &brSub);

                if (item.is_album) {
                    RectF brc(mx + mw - 78.0f, ry + 16.0f, 68.0f, 34.0f);
                    fill_rrect(g, cCardHi, brc.X, brc.Y, brc.Width, brc.Height, 10.0f);
                    g.DrawString(L"OPEN", -1, &f_pill, brc, &sf_c, &brGreen);
                } else {
                    RectF qrc(mx + mw - 122.0f, ry + 16.0f, 52.0f, 34.0f);
                    RectF prc(mx + mw - 64.0f,  ry + 16.0f, 54.0f, 34.0f);
                    fill_rrect(g, cCyanBg, qrc.X, qrc.Y, qrc.Width, qrc.Height, 10.0f);
                    fill_rrect(g, cPlBg,   prc.X, prc.Y, prc.Width, prc.Height, 10.0f);
                    g.DrawString(L"+Q",  -1, &f_pill, qrc, &sf_c, &brCyan);
                    g.DrawString(L"+PL", -1, &f_pill, prc, &sf_c, &brGreen);
                }
            }
        }
    } else if (st.tab == 1) {
        // ---- Playlists Tab ----
        if (st.open_playlist_idx >= 0 && st.open_playlist_idx < static_cast<int>(snap.playlists.size())) {
            const auto& pl = snap.playlists[static_cast<size_t>(st.open_playlist_idx)];
            bool can_del = snap.playlists.size() > 1;
            int track_start = can_del ? 2 : 1;

            g.DrawString(trunc_w(pl.name, 22).c_str(), -1, &f_hdr,
                         RectF(mx + 2.0f, cy, mw - 4.0f, 36.0f), &sf_l, &brGreen);
            cy += 42.0f;

            float abw = can_del ? (mw - 10.0f) * 0.56f : mw;
            float abh = 42.0f;
            if (st.focus == 0) draw_focus_rrect(g, mx, cy, abw, abh, 21.0f, cGreen);
            else fill_rrect(g, cGreen, mx, cy, abw, abh, 21.0f);
            g.DrawString(L"Play All", -1, &f_tab, RectF(mx, cy, abw, abh), &sf_c, &brDark);

            if (can_del) {
                float dbx = mx + abw + 10.0f;
                float dbw = mw - abw - 10.0f;
                Color delCol(255, 148, 42, 46);
                if (st.focus == 1) draw_focus_rrect(g, dbx, cy, dbw, abh, 21.0f, delCol);
                else fill_rrect(g, delCol, dbx, cy, dbw, abh, 21.0f);
                g.DrawString(L"Delete List", -1, &f_btn, RectF(dbx, cy, dbw, abh), &sf_c, &brW);
            }
            cy += abh + 12.0f;

            if (pl.tracks.empty()) {
                g.DrawString(L"Playlist is empty.\nSearch songs and press TAB (+PL) to add.",
                             -1, &f_sub, RectF(mx + 4.0f, cy + 12.0f, mw - 8.0f, 64.0f), &sf_l, &brSub);
            } else {
                const float row_h = 62.0f;
                const float gap = 7.0f;
                int max_rows = std::max(1, static_cast<int>((content_bottom - cy) / (row_h + gap)));
                int sel_t = st.focus - track_start;
                if (sel_t >= 0) {
                    if (sel_t < st.scroll) st.scroll = sel_t;
                    if (sel_t >= st.scroll + max_rows) st.scroll = sel_t - max_rows + 1;
                }
                int max_scroll = std::max(0, static_cast<int>(pl.tracks.size()) - max_rows);
                st.scroll = std::clamp(st.scroll, 0, max_scroll);

                for (int r = 0; r < max_rows && (st.scroll + r) < static_cast<int>(pl.tracks.size()); ++r) {
                    int idx = st.scroll + r;
                    const auto& t = pl.tracks[static_cast<size_t>(idx)];
                    float ry = cy + r * (row_h + gap);
                    bool focused = (st.focus == track_start + idx);
                    if (focused) draw_focus_rrect(g, mx, ry, mw, row_h, 13.0f, cFocusBg);
                    else fill_rrect(g, cCard, mx, ry, mw, row_h, 13.0f);

                    g.DrawString(trunc_w(t.title, 20).c_str(), -1, &f_row,
                                 RectF(mx + 14.0f, ry + 6.0f, mw - 144.0f, 27.0f), &sf_l, focused ? &brGreen : &brW);
                    g.DrawString(trunc_w(t.artist, 24).c_str(), -1, &f_sub,
                                 RectF(mx + 14.0f, ry + 34.0f, mw - 144.0f, 22.0f), &sf_l, &brSub);

                    RectF qrc(mx + mw - 122.0f, ry + 14.0f, 52.0f, 34.0f);
                    RectF drc(mx + mw - 64.0f,  ry + 14.0f, 54.0f, 34.0f);
                    fill_rrect(g, cCyanBg, qrc.X, qrc.Y, qrc.Width, qrc.Height, 10.0f);
                    fill_rrect(g, cCardHi, drc.X, drc.Y, drc.Width, drc.Height, 10.0f);
                    g.DrawString(L"+Q",  -1, &f_pill, qrc, &sf_c, &brCyan);
                    g.DrawString(L"DEL", -1, &f_pill, drc, &sf_c, focused ? &brW : &brSub);
                }
            }
        } else {
            const float nbh = 48.0f;
            if (st.typing_new_pl || st.focus == 0) {
                draw_focus_rrect(g, mx, cy, mw, nbh, 16.0f, cCardHi);
            } else {
                fill_rrect(g, cCardHi, mx, cy, mw, nbh, 16.0f);
                draw_rrect(g, cBorder, 1.4f, mx, cy, mw, nbh, 16.0f);
            }
            if (st.typing_new_pl) {
                std::wstring disp = st.new_pl_text.empty()
                    ? L"Playlist name... (Enter to create)"
                    : (trunc_w(st.new_pl_text, 24) + L"|");
                g.DrawString(disp.c_str(), -1, &f_row, RectF(mx + 16.0f, cy, mw - 32.0f, nbh),
                             &sf_l, st.new_pl_text.empty() ? &brSub : &brW);
            } else {
                g.DrawString(L"+ New Playlist", -1, &f_tab, RectF(mx, cy, mw, nbh), &sf_c, &brGreen);
            }
            cy += nbh + 12.0f;

            const float row_h = 68.0f;
            const float gap = 8.0f;
            int max_rows = std::max(1, static_cast<int>((content_bottom - cy) / (row_h + gap)));
            int sel_p = st.focus - 1;
            if (sel_p >= 0) {
                if (sel_p < st.scroll) st.scroll = sel_p;
                if (sel_p >= st.scroll + max_rows) st.scroll = sel_p - max_rows + 1;
            }
            int max_scroll = std::max(0, static_cast<int>(snap.playlists.size()) - max_rows);
            st.scroll = std::clamp(st.scroll, 0, max_scroll);

            for (int r = 0; r < max_rows && (st.scroll + r) < static_cast<int>(snap.playlists.size()); ++r) {
                int idx = st.scroll + r;
                const auto& pl = snap.playlists[static_cast<size_t>(idx)];
                float ry = cy + r * (row_h + gap);
                bool focused = (st.focus == 1 + idx);
                bool active_target = (static_cast<size_t>(idx) == snap.active_playlist_idx);

                if (focused) draw_focus_rrect(g, mx, ry, mw, row_h, 14.0f, cFocusBg);
                else {
                    fill_rrect(g, cCard, mx, ry, mw, row_h, 14.0f);
                    if (active_target) draw_rrect(g, Color(180, 38, 212, 108), 1.6f, mx, ry, mw, row_h, 14.0f);
                }

                g.DrawString(trunc_w(pl.name, 20).c_str(), -1, &f_row,
                             RectF(mx + 16.0f, ry + 8.0f, mw - 112.0f, 28.0f), &sf_l, focused ? &brGreen : &brW);
                std::wstring sub = std::to_wstring(pl.tracks.size()) + L" song(s)" + (active_target ? L" · Active" : L"");
                g.DrawString(sub.c_str(), -1, &f_sub,
                             RectF(mx + 16.0f, ry + 37.0f, mw - 112.0f, 23.0f), &sf_l, &brSub);

                RectF prc(mx + mw - 88.0f, ry + 17.0f, 76.0f, 34.0f);
                fill_rrect(g, cGreen, prc.X, prc.Y, prc.Width, prc.Height, 12.0f);
                g.DrawString(L"PLAY", -1, &f_pill, prc, &sf_c, &brDark);
            }
        }
    } else {
        // ---- Queue Tab ----
        if (snap.queue.empty()) {
            g.DrawString(L"Queue is empty.\nSearch a song and press Q (+Q) or Enter!",
                         -1, &f_sub, RectF(mx + 4.0f, cy + 20.0f, mw - 8.0f, 64.0f), &sf_l, &brSub);
        } else {
            const float row_h = 64.0f;
            const float gap = 7.0f;
            int max_rows = std::max(1, static_cast<int>((content_bottom - cy) / (row_h + gap)));
            if (st.focus < st.scroll) st.scroll = st.focus;
            if (st.focus >= st.scroll + max_rows) st.scroll = st.focus - max_rows + 1;
            int max_scroll = std::max(0, static_cast<int>(snap.queue.size()) - max_rows);
            st.scroll = std::clamp(st.scroll, 0, max_scroll);

            for (int r = 0; r < max_rows && (st.scroll + r) < static_cast<int>(snap.queue.size()); ++r) {
                int idx = st.scroll + r;
                const auto& t = snap.queue[static_cast<size_t>(idx)];
                float ry = cy + r * (row_h + gap);
                bool cur = (snap.now.has_track && static_cast<size_t>(idx) == snap.now.queue_pos);
                bool focused = (st.focus == idx);
                if (focused) draw_focus_rrect(g, mx, ry, mw, row_h, 13.0f, cFocusBg);
                else fill_rrect(g, cur ? cCardHi : cCard, mx, ry, mw, row_h, 13.0f);

                std::wstring title = (cur ? L"> " : L"") + trunc_w(t.title, 22);
                g.DrawString(title.c_str(), -1, &f_row,
                             RectF(mx + 14.0f, ry + 7.0f, mw - 86.0f, 27.0f), &sf_l, (cur || focused) ? &brGreen : &brW);
                g.DrawString(trunc_w(t.artist, 28).c_str(), -1, &f_sub,
                             RectF(mx + 14.0f, ry + 35.0f, mw - 86.0f, 22.0f), &sf_l, &brSub);

                RectF drc(mx + mw - 64.0f, ry + 15.0f, 54.0f, 34.0f);
                fill_rrect(g, cCardHi, drc.X, drc.Y, drc.Width, drc.Height, 10.0f);
                g.DrawString(L"DEL", -1, &f_pill, drc, &sf_c, focused ? &brW : &brSub);
            }
        }
    }

    // ---- Now Playing Card ----
    fill_rrect(g, Color(255, 21, 24, 31), mx - 4.0f, fy, mw + 8.0f, card_h, 22.0f);
    draw_rrect(g, show_no_hp ? cWarnBg : cBorder, 1.6f, mx - 4.0f, fy, mw + 8.0f, card_h, 22.0f);

    const float fx = mx + 14.0f;
    const float fw = mw - 28.0f;
    float ny = fy + 12.0f;

    if (show_no_hp) {
        fill_rrect(g, cWarnCard, fx - 4.0f, ny, fw + 8.0f, 30.0f, 10.0f);
        g.DrawString(L"No headphones detected — equip or use car radio",
                     -1, &f_key, RectF(fx, ny, fw, 30.0f), &sf_c, &brWarn);
        ny += 36.0f;
    }

    std::wstring np_title = snap.now.has_track ? trunc_w(snap.now.track.title, 25) : L"Nothing playing";
    std::wstring np_sub;
    SolidBrush* sub_br = &brSub;
    if (!snap.now.status_note.empty()) {
        np_sub = trunc_w(snap.now.status_note, 31);
        if (snap.now.loading) sub_br = &brGreen;
    } else if (snap.now.has_track) {
        np_sub = trunc_w(snap.now.track.artist, 31);
    } else {
        np_sub = show_no_hp ? L"Equip headphones or tune car radio" : L"Pick a song or switch to car radio";
    }
    g.DrawString(np_title.c_str(), -1, &f_row, RectF(fx, ny, fw, 27.0f), &sf_l, &brW);
    g.DrawString(np_sub.c_str(), -1, &f_sub, RectF(fx, ny + 27.0f, fw, 22.0f), &sf_l, sub_br);

    // Progress bar
    const float pby = ny + 62.0f;
    const float time_w = 56.0f;
    const float pbx = fx + time_w;
    const float pbw = fw - time_w * 2.0f;
    const float pbh = 8.0f;
    bool has_dur = snap.now.has_track && snap.now.duration_sec > 0.5;
    float ratio = has_dur ? static_cast<float>(std::clamp(snap.now.elapsed_sec / snap.now.duration_sec, 0.0, 1.0)) : 0.0f;
    g.DrawString(fmt_time_w(static_cast<int>(snap.now.elapsed_sec), snap.now.has_track).c_str(),
                 -1, &f_pill, RectF(fx, pby - 9.0f, time_w - 6.0f, 25.0f), &sf_l, &brSub);
    g.DrawString(fmt_time_w(static_cast<int>(snap.now.duration_sec), has_dur).c_str(),
                 -1, &f_pill, RectF(pbx + pbw + 6.0f, pby - 9.0f, time_w - 6.0f, 25.0f), &sf_r, &brSub);
    fill_rrect(g, Color(255, 68, 74, 88), pbx, pby, pbw, pbh, 4.0f);
    if (ratio > 0.005f) fill_rrect(g, show_no_hp ? cWarnTxt : cGreen, pbx, pby, pbw * ratio, pbh, 4.0f);

    // Transport icons: |<  [|| / >]  >|
    const float bty = pby + 18.0f;
    const float bth = 42.0f;
    const float mid = fx + fw * 0.5f;
    RectF prev_rc(mid - 116.0f, bty, 64.0f, bth);
    RectF pp_rc(mid - 38.0f, bty - 3.0f, 76.0f, bth + 6.0f);
    RectF next_rc(mid + 52.0f, bty, 64.0f, bth);
    fill_rrect(g, cCardHi, prev_rc.X, prev_rc.Y, prev_rc.Width, prev_rc.Height, 21.0f);
    fill_rrect(g, show_no_hp ? cCardHi : cGreen, pp_rc.X, pp_rc.Y, pp_rc.Width, pp_rc.Height, 24.0f);
    fill_rrect(g, cCardHi, next_rc.X, next_rc.Y, next_rc.Width, next_rc.Height, 21.0f);
    g.DrawString(L"|<", -1, &f_tab, prev_rc, &sf_c, &brW);
    bool actively_playing = snap.now.playing && !snap.now.paused && !show_no_hp;
    g.DrawString(actively_playing ? L"||" : L">", -1, &f_hdr, pp_rc, &sf_c, show_no_hp ? &brWarn : &brDark);
    g.DrawString(L">|", -1, &f_tab, next_rc, &sf_c, &brW);

    // Volume row: [-]  [====slider====]  [+]  100%
    const float vy = bty + bth + 15.0f;
    RectF vm_rc(fx, vy, 34.0f, 26.0f);
    RectF vp_rc(fx + fw - 96.0f, vy, 34.0f, 26.0f);
    RectF vbar(vm_rc.X + vm_rc.Width + 12.0f, vy + 9.0f,
               vp_rc.X - (vm_rc.X + vm_rc.Width + 24.0f), 8.0f);
    fill_rrect(g, cCardHi, vm_rc.X, vm_rc.Y, vm_rc.Width, vm_rc.Height, 10.0f);
    fill_rrect(g, cCardHi, vp_rc.X, vp_rc.Y, vp_rc.Width, vp_rc.Height, 10.0f);
    g.DrawString(L"-", -1, &f_tab, vm_rc, &sf_c, &brW);
    g.DrawString(L"+", -1, &f_tab, vp_rc, &sf_c, &brW);

    fill_rrect(g, Color(255, 68, 74, 88), vbar.X, vbar.Y, vbar.Width, vbar.Height, 4.0f);
    float vnorm = std::clamp(snap.now.volume / 2.0f, 0.0f, 1.0f);
    if (vnorm > 0.005f) fill_rrect(g, cWhite, vbar.X, vbar.Y, vbar.Width * vnorm, vbar.Height, 4.0f);
    float kx = vbar.X + vbar.Width * vnorm - 7.0f;
    g.FillEllipse(&brW, kx, vbar.Y - 3.0f, 14.0f, 14.0f);

    std::wstring vpct = std::to_wstring(static_cast<int>(std::lround(snap.now.volume * 100.0f))) + L"%";
    g.DrawString(vpct.c_str(), -1, &f_pill, RectF(vp_rc.X + vp_rc.Width + 4.0f, vy, 58.0f, 26.0f), &sf_r, &brW);

    // ---- Crisp High-Contrast Keybind Footer (y = 950 .. 1002) ----
    if (st.typing_search || st.typing_new_pl) {
        float kx_bar = 68.0f;
        draw_keycap(g, f_key, sf_c, sf_l, kx_bar, 956.0f, L"TYPE",  L"TEXT");
        draw_keycap(g, f_key, sf_c, sf_l, kx_bar, 956.0f, L"ENTER", L"GO");
        draw_keycap(g, f_key, sf_c, sf_l, kx_bar, 956.0f, L"ESC",   L"CANCEL");
    } else {
        float kx_bar = 22.0f;
        if (st.tab == 2) {
            draw_keycap(g, f_key, sf_c, sf_l, kx_bar, 950.0f, L"ENTER", L"PLAY");
            draw_keycap(g, f_key, sf_c, sf_l, kx_bar, 950.0f, L"DEL",   L"REMOVE");
            draw_keycap(g, f_key, sf_c, sf_l, kx_bar, 950.0f, L"ESC",   L"BACK");
        } else {
            draw_keycap(g, f_key, sf_c, sf_l, kx_bar, 950.0f, L"ENTER", L"PLAY");
            draw_keycap(g, f_key, sf_c, sf_l, kx_bar, 950.0f, L"Q",     L"+QUEUE");
            draw_keycap(g, f_key, sf_c, sf_l, kx_bar, 950.0f, L"TAB",   L"+LIST");
            draw_keycap(g, f_key, sf_c, sf_l, kx_bar, 950.0f, L"ESC",   L"BACK");
        }
        g.DrawString(L"L/R TABS  ·  SPACE PAUSE  ·  [ / ] SKIP  ·  - / = VOL",
                     -1, &f_key, RectF(8.0f, 978.0f, W - 16.0f, 22.0f), &sf_c, &brSub);
    }
}

struct RepeatKey {
    bool prev = false;
    ULONGLONG hold_start = 0;
    ULONGLONG last_fire = 0;

    bool poll(bool down, ULONGLONG now, bool allow_repeat) {
        if (!down) {
            prev = false;
            hold_start = 0;
            last_fire = 0;
            return false;
        }
        if (!prev) {
            prev = true;
            hold_start = now;
            last_fire = now;
            return true;
        }
        if (allow_repeat && (now - hold_start) >= 320 && (now - last_fire) >= 95) {
            last_fire = now;
            return true;
        }
        return false;
    }
};

} // namespace

PhoneUi::~PhoneUi() {
    stop();
}

void PhoneUi::start(PhoneMusic* music, int toggle_vk) {
    if (running_.exchange(true)) return;
    music_ = music;
    toggle_vk_ = (toggle_vk > 0) ? toggle_vk : VK_F8;
    g_toggle_vk_hook.store(toggle_vk_, std::memory_order_relaxed);
    wake_ev_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    thread_ = std::thread([this]() { ui_thread_main(); });
}

void PhoneUi::stop() {
    if (!running_.exchange(false)) return;
    app_open_.store(false, std::memory_order_release);
    g_typing_active.store(false, std::memory_order_release);
    g_app_open_hook.store(false, std::memory_order_release);
    if (wake_ev_) SetEvent(wake_ev_);
    if (thread_.joinable()) thread_.join();
    remove_game_subclass();
    if (wake_ev_) { CloseHandle(wake_ev_); wake_ev_ = nullptr; }
}

void PhoneUi::set_game_state(bool game_phone_open, bool pause_menu_open) {
    bool prev_p = game_phone_open_.exchange(game_phone_open, std::memory_order_relaxed);
    bool prev_m = pause_menu_open_.exchange(pause_menu_open, std::memory_order_relaxed);
    if (pause_menu_open && app_open_.load(std::memory_order_relaxed)) {
        app_open_.store(false, std::memory_order_release);
    }
    if (!game_phone_open && app_open_.load(std::memory_order_relaxed)) {
        app_open_.store(false, std::memory_order_release);
    }
    if (prev_p != game_phone_open || prev_m != pause_menu_open) {
        dirty_.store(true, std::memory_order_release);
        if (wake_ev_) SetEvent(wake_ev_);
    }
}

void PhoneUi::open_app(bool from_native_phone) {
    if (!game_phone_open_.load(std::memory_order_acquire) ||
        pause_menu_open_.load(std::memory_order_acquire)) {
        return;
    }
    opened_from_phone_.store(from_native_phone, std::memory_order_release);
    app_open_.store(true, std::memory_order_release);
    dirty_.store(true, std::memory_order_release);
    if (wake_ev_) SetEvent(wake_ev_);
}

void PhoneUi::toggle_app() {
    if (app_open_.load(std::memory_order_acquire)) {
        close_app();
    } else if (game_phone_open_.load(std::memory_order_acquire) &&
               !pause_menu_open_.load(std::memory_order_acquire)) {
        open_app(false);
    }
}

void PhoneUi::close_app() {
    if (app_open_.exchange(false, std::memory_order_release)) {
        g_typing_active.store(false, std::memory_order_release);
        dirty_.store(true, std::memory_order_release);
        if (wake_ev_) SetEvent(wake_ev_);
    }
}

void PhoneUi::ui_thread_main() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

    GdiplusStartupInput gi;
    ULONG_PTR gtoken = 0;
    if (GdiplusStartup(&gtoken, &gi, nullptr) != Ok) return;

    const DWORD my_pid = GetCurrentProcessId();
    XInputGetStateFn xinput_fn = load_xinput_fn();
    HWND cached_game = nullptr;
    PhoneSurface surf;
    PhoneGdiCache gc;
    std::vector<uint8_t> rgba_buf;
    PhoneAppState st;

    bool shown = false;
    uint64_t last_rev = 0;
    int last_sec = -1;
    bool prev_toggle_down = false;

    RepeatKey k_up, k_dn, k_lt, k_rt, k_ent, k_q, k_tab, k_bksp, k_del, k_spc, k_prev, k_next, k_vdn, k_vup;

    while (running_.load(std::memory_order_relaxed)) {
        HWND game_hwnd = find_game_hwnd(cached_game, my_pid);
        const bool pause_open = pause_menu_open_.load(std::memory_order_relaxed);
        const bool phone_open = game_phone_open_.load(std::memory_order_relaxed);
        const bool focused = (game_hwnd != nullptr) && (GetForegroundWindow() == game_hwnd);

        // Optional F8 fallback toggle (only opens when GTA VI's 3D phone is open)
        if (focused && !pause_open) {
            bool f_down = (GetAsyncKeyState(toggle_vk_) & 0x8000) != 0;
            if (f_down && !prev_toggle_down) {
                toggle_app();
            }
            prev_toggle_down = f_down;
        } else {
            prev_toggle_down = false;
        }

        const bool want_open = focused && phone_open && !pause_open &&
                               app_open_.load(std::memory_order_acquire) &&
                               engine::is_phone_screen_ready();

        if (!want_open) {
            if (shown) {
                shown = false;
                st.set_typing(false, false);
                g_app_open_hook.store(false, std::memory_order_release);
                g_esc_pressed.store(false, std::memory_order_release);
                engine::set_phone_music_screen(false);
                if (surf.bmp) surf.destroy();
                gc.reset();
                std::vector<uint8_t>().swap(rgba_buf);
            }
            WaitForSingleObject(wake_ev_, 120);
            continue;
        }

        // First frame opening Music onto the 3D phone glass
        if (!shown) {
            install_game_subclass(game_hwnd);
            g_app_open_hook.store(true, std::memory_order_release);
            g_esc_pressed.store(false, std::memory_order_release);
            // Drain any stale phone-back events left over from a previous close
            while (engine::consume_phone_music_back()) {}
            st.reset_for_open();
            clear_typing_queues();

            // Snapshot currently held keys/buttons so launching with Enter/A doesn't fire twice
            WORD pad = poll_xinput_buttons(xinput_fn);
            k_up.prev   = ((GetAsyncKeyState(VK_UP) & 0x8000) != 0)    || ((pad & kPadUp) != 0);
            k_dn.prev   = ((GetAsyncKeyState(VK_DOWN) & 0x8000) != 0)  || ((pad & kPadDown) != 0);
            k_lt.prev   = ((GetAsyncKeyState(VK_LEFT) & 0x8000) != 0)  || ((pad & kPadLeft) != 0);
            k_rt.prev   = ((GetAsyncKeyState(VK_RIGHT) & 0x8000) != 0) || ((pad & kPadRight) != 0);
            k_ent.prev  = ((GetAsyncKeyState(VK_RETURN) & 0x8000) != 0)|| ((pad & kPadA) != 0);
            k_q.prev    = ((GetAsyncKeyState('Q') & 0x8000) != 0)      || ((pad & kPadX) != 0);
            k_tab.prev  = ((GetAsyncKeyState(VK_TAB) & 0x8000) != 0)   || ((pad & kPadY) != 0);
            k_bksp.prev = ((GetAsyncKeyState(VK_BACK) & 0x8000) != 0)  || ((pad & kPadB) != 0);
            k_del.prev  = ((GetAsyncKeyState(VK_DELETE) & 0x8000) != 0);
            k_spc.prev  = ((GetAsyncKeyState(VK_SPACE) & 0x8000) != 0);
            k_prev.prev = ((GetAsyncKeyState(VK_OEM_4) & 0x8000) != 0);
            k_next.prev = ((GetAsyncKeyState(VK_OEM_6) & 0x8000) != 0);
            k_vdn.prev  = ((GetAsyncKeyState(VK_OEM_MINUS) & 0x8000) != 0) || ((GetAsyncKeyState(VK_SUBTRACT) & 0x8000) != 0) || ((pad & kPadLB) != 0);
            k_vup.prev  = ((GetAsyncKeyState(VK_OEM_PLUS) & 0x8000) != 0)  || ((GetAsyncKeyState(VK_ADD) & 0x8000) != 0)      || ((pad & kPadRB) != 0);

            shown = true;
            dirty_.store(true, std::memory_order_release);
        }

        PhoneUiSnapshot snap = music_ ? music_->ui_snapshot() : PhoneUiSnapshot{};
        st.clamp_focus(snap);

        bool input_dirty = false;
        ULONGLONG now = GetTickCount64();

        if (st.typing_search || st.typing_new_pl) {
            std::vector<wchar_t> chars;
            std::vector<uint32_t> keys;
            {
                std::lock_guard<std::mutex> lk(g_input_mu);
                chars.swap(g_typed_chars);
                keys.swap(g_typing_keys);
            }
            std::string* target = st.typing_search ? &st.search_text : &st.new_pl_text;
            for (wchar_t ch : chars) {
                if (target->size() < 60) {
                    std::wstring one(1, ch);
                    *target += wide_to_utf8(one);
                    input_dirty = true;
                }
            }
            for (uint32_t vk : keys) {
                if (vk == VK_BACK) {
                    if (!target->empty()) {
                        pop_utf8_char(*target);
                        input_dirty = true;
                    }
                } else if (vk == VK_ESCAPE) {
                    st.set_typing(false, false);
                    input_dirty = true;
                } else if (vk == VK_RETURN) {
                    if (st.typing_search && music_) {
                        st.set_typing(false, false);
                        st.in_album_view = false;
                        st.focus = 2;
                        st.scroll = 0;
                        if (!trim(st.search_text).empty()) {
                            music_->request_search(st.search_text, st.albums_mode);
                        }
                    } else if (st.typing_new_pl && music_) {
                        st.set_typing(false, false);
                        if (!trim(st.new_pl_text).empty()) {
                            music_->create_playlist(st.new_pl_text);
                        }
                        st.new_pl_text.clear();
                    }
                    input_dirty = true;
                }
            }
            if (engine::consume_phone_music_back()) {
                st.set_typing(false, false);
                input_dirty = true;
            }
        } else {
            WORD pad = poll_xinput_buttons(xinput_fn);
            int n = st.item_count(snap);

            if (k_up.poll(((GetAsyncKeyState(VK_UP) & 0x8000) != 0) || ((pad & kPadUp) != 0), now, true)) {
                if (n > 0) {
                    st.focus = (st.focus > 0) ? (st.focus - 1) : (n - 1);
                    input_dirty = true;
                }
            }
            if (k_dn.poll(((GetAsyncKeyState(VK_DOWN) & 0x8000) != 0) || ((pad & kPadDown) != 0), now, true)) {
                if (n > 0) {
                    st.focus = (st.focus + 1) % n;
                    input_dirty = true;
                }
            }
            if (k_lt.poll(((GetAsyncKeyState(VK_LEFT) & 0x8000) != 0) || ((pad & kPadLeft) != 0), now, false)) {
                st.handle_tab_switch(-1, music_, snap);
                input_dirty = true;
            }
            if (k_rt.poll(((GetAsyncKeyState(VK_RIGHT) & 0x8000) != 0) || ((pad & kPadRight) != 0), now, false)) {
                st.handle_tab_switch(+1, music_, snap);
                input_dirty = true;
            }
            if (k_ent.poll(((GetAsyncKeyState(VK_RETURN) & 0x8000) != 0) || ((pad & kPadA) != 0), now, false)) {
                st.handle_enter(music_, snap);
                input_dirty = true;
            }
            if (k_q.poll(((GetAsyncKeyState('Q') & 0x8000) != 0) || ((pad & kPadX) != 0), now, false)) {
                st.handle_enqueue(music_, snap);
                input_dirty = true;
            }
            if (k_tab.poll(((GetAsyncKeyState(VK_TAB) & 0x8000) != 0) || ((pad & kPadY) != 0), now, false)) {
                st.handle_quick_add(music_, snap);
                input_dirty = true;
            }
            if (k_del.poll(((GetAsyncKeyState(VK_DELETE) & 0x8000) != 0), now, false)) {
                st.handle_delete_key(music_, snap);
                input_dirty = true;
            }
            if (k_spc.poll(((GetAsyncKeyState(VK_SPACE) & 0x8000) != 0), now, false)) {
                if (music_) music_->toggle_pause();
                input_dirty = true;
            }
            if (k_prev.poll(((GetAsyncKeyState(VK_OEM_4) & 0x8000) != 0), now, false)) {
                if (music_) music_->prev_track();
                input_dirty = true;
            }
            if (k_next.poll(((GetAsyncKeyState(VK_OEM_6) & 0x8000) != 0), now, false)) {
                if (music_) music_->next_track();
                input_dirty = true;
            }
            if (k_vdn.poll(((GetAsyncKeyState(VK_OEM_MINUS) & 0x8000) != 0) ||
                           ((GetAsyncKeyState(VK_SUBTRACT) & 0x8000) != 0) ||
                           ((pad & kPadLB) != 0), now, true)) {
                if (music_) music_->adjust_volume(-0.10f);
                input_dirty = true;
            }
            if (k_vup.poll(((GetAsyncKeyState(VK_OEM_PLUS) & 0x8000) != 0) ||
                           ((GetAsyncKeyState(VK_ADD) & 0x8000) != 0) ||
                           ((pad & kPadRB) != 0), now, true)) {
                if (music_) music_->adjust_volume(0.10f);
                input_dirty = true;
            }

            bool back = k_bksp.poll(((GetAsyncKeyState(VK_BACK) & 0x8000) != 0) || ((pad & kPadB) != 0), now, false);
            if (g_esc_pressed.exchange(false, std::memory_order_acq_rel)) back = true;
            if (engine::consume_phone_music_back()) back = true;
            if (back) {
                if (st.handle_back(music_)) {
                    app_open_.store(false, std::memory_order_release);
                    while (engine::consume_phone_music_back()) {}
                    continue;
                }
                input_dirty = true;
            }
        }

        // Re-render & push texture ONLY when state, cursor, text, or elapsed second changed
        uint64_t rev = music_ ? music_->revision() : 0;
        if (input_dirty || rev != last_rev) {
            snap = music_ ? music_->ui_snapshot() : PhoneUiSnapshot{};
        }
        int cur_sec = static_cast<int>(snap.now.elapsed_sec);

        bool need_paint = dirty_.exchange(false, std::memory_order_acq_rel) ||
                          input_dirty ||
                          (rev != last_rev) ||
                          (snap.now.playing && !snap.now.paused && !snap.now.no_headphones_blocked && cur_sec != last_sec);

        if (need_paint) {
            if (surf.ensure(engine::kPhoneScreenW, engine::kPhoneScreenH)) {
                render_phone_screen(surf.mem_dc, gc, st, snap);
                surf.swizzle_bgra_to_rgba(rgba_buf);
                engine::set_phone_music_screen(true, rgba_buf.data(), rgba_buf.size());
                last_rev = rev;
                last_sec = cur_sec;
            }
        }

        // ~30 Hz polling while open (~0% CPU when idle)
        WaitForSingleObject(wake_ev_, 33);
    }

    if (shown) {
        engine::set_phone_music_screen(false);
    }
    gc.reset();
    remove_game_subclass();
    GdiplusShutdown(gtoken);
}

} // namespace lr
