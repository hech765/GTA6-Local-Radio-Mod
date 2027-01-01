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
            WORD b = st.gamepad.buttons;
            // Map left thumbstick cleanly to directional navigation (deadzone 18000)
            if (st.gamepad.thumb_ly >  18000) b |= kPadUp;
            if (st.gamepad.thumb_ly < -18000) b |= kPadDown;
            if (st.gamepad.thumb_lx < -20000) b |= kPadLeft;
            if (st.gamepad.thumb_lx >  20000) b |= kPadRight;
            return b;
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

// ---- Lightweight GWLP_WNDPROC subclass for full keyboard + mouse-wheel isolation ----
std::atomic<bool> g_app_open_hook{false};
std::atomic<bool> g_typing_active{false};
std::atomic<bool> g_esc_pressed{false};
std::atomic<bool> g_saw_wm_keydown{false};
std::atomic<bool> g_saw_wm_wheel{false};
std::atomic<int>  g_wheel_steps{0};
std::atomic<int>  g_toggle_vk_hook{VK_F8};
std::atomic<WNDPROC> g_orig_wndproc{nullptr};
HWND g_subclassed_hwnd = nullptr;

std::mutex g_input_mu;
std::vector<wchar_t> g_typed_chars;
std::vector<uint32_t> g_typing_keys; // VK_BACK, VK_DELETE, VK_RETURN, VK_ESCAPE, or 0x10000|VK_BACK for Ctrl+Backspace

constexpr uint32_t kKeyCtrlBack = 0x10000u | VK_BACK;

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

void push_typing_key(uint32_t vk) {
    std::lock_guard<std::mutex> lk(g_input_mu);
    if (g_typing_keys.size() < 32) g_typing_keys.push_back(vk);
}

LRESULT CALLBACK phone_game_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    WNDPROC orig = g_orig_wndproc.load(std::memory_order_acquire);
    if (!g_app_open_hook.load(std::memory_order_relaxed)) {
        return orig ? CallWindowProcW(orig, hwnd, msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
    }

    // Capture mouse wheel for effortless list scrolling while Music is open
    if (msg == WM_MOUSEWHEEL) {
        g_saw_wm_wheel.store(true, std::memory_order_relaxed);
        short delta = GET_WHEEL_DELTA_WPARAM(wp);
        if (delta != 0) {
            int step = (delta > 0) ? -1 : 1; // wheel up -> move focus up (-1), down -> +1
            g_wheel_steps.fetch_add(step, std::memory_order_relaxed);
        }
        return 0;
    }

    // Block ALL keyboard raw input key-downs (including W/A/S/D, Esc, Space, Tab) while Music is open.
    // Let key-ups (RI_KEY_BREAK) pass through so already-held keys never stick.
    if (msg == WM_INPUT) {
        RAWINPUT ri{};
        UINT sz = sizeof(ri);
        if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lp), RID_INPUT, &ri, &sz, sizeof(RAWINPUTHEADER)) != static_cast<UINT>(-1)) {
            if (ri.header.dwType == RIM_TYPEKEYBOARD) {
                bool is_up = (ri.data.keyboard.Flags & RI_KEY_BREAK) != 0;
                USHORT vk = ri.data.keyboard.VKey;
                if (!is_up && !should_passthrough_vk(vk)) {
                    if (g_typing_active.load(std::memory_order_relaxed)) {
                        // Fallback only if the host window uses RIDEV_NOLEGACY (no WM_KEYDOWN delivered)
                        if (!g_saw_wm_keydown.load(std::memory_order_relaxed)) {
                            bool ctrl = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
                            if (vk == VK_BACK) {
                                push_typing_key(ctrl ? kKeyCtrlBack : VK_BACK);
                            } else if (vk == VK_DELETE || vk == VK_RETURN || vk == VK_ESCAPE) {
                                push_typing_key(vk);
                            } else if (!ctrl) {
                                push_unicode_for_vk(vk, static_cast<LPARAM>(ri.data.keyboard.MakeCode) << 16);
                            }
                        }
                    } else if (vk == VK_ESCAPE) {
                        g_esc_pressed.store(true, std::memory_order_release);
                    }
                    return 0;
                }
            } else if (ri.header.dwType == RIM_TYPEMOUSE &&
                       (ri.data.mouse.usButtonFlags & RI_MOUSE_WHEEL) != 0) {
                short delta = static_cast<short>(ri.data.mouse.usButtonData);
                if (delta != 0 && !g_typing_active.load(std::memory_order_relaxed) &&
                    !g_saw_wm_wheel.load(std::memory_order_relaxed)) {
                    g_wheel_steps.fetch_add((delta > 0) ? -1 : 1, std::memory_order_relaxed);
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
            bool ctrl = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
            if (wp == VK_BACK) {
                push_typing_key(ctrl ? kKeyCtrlBack : VK_BACK);
            } else if (wp == VK_DELETE || wp == VK_RETURN || wp == VK_ESCAPE) {
                push_typing_key(static_cast<uint32_t>(wp));
            } else if (!ctrl) {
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
        for (size_t i = 0; i < px_count; ++i) {
            uint32_t p = src[i];
            out[i] = 0xFF000000u | ((p & 0x000000FFu) << 16) | (p & 0x0000FF00u) | ((p & 0x00FF0000u) >> 16);
        }
    }

    ~PhoneSurface() { destroy(); }
};

// ---- High-Contrast GTA VI Vice Noir Palette (Disciplined: Obsidian + Pure White + One Vice Rose Accent) ----
namespace vc {
    inline Color Bg()         { return Color(255,   8,   8,  10); } // Pure OLED obsidian
    inline Color Surface()    { return Color(255,  19,  19,  24); } // Input / dock surface
    inline Color SurfaceHi()  { return Color(255,  29,  29,  36); } // Focused row fill
    inline Color DockBg()     { return Color(255,  16,  16,  21); } // Seamless bottom player bar
    inline Color Rule()       { return Color(255,  36,  36,  44); } // Crisp 1px divider
    inline Color Border()     { return Color(255,  62,  62,  74); } // Subtle control border

    inline Color Accent()     { return Color(255, 255,  55,  95); } // Signature Vice Rose (single accent!)
    inline Color AccentHi()   { return Color(255, 255,  98, 126); } // Lighter rose for text on dark
    inline Color AccentDim()  { return Color(255,  64,  18,  30); } // Subtle rose chip fill
    inline Color WarnBg()     { return Color(255, 198,  46,  64); }
    inline Color WarnBar()    { return Color(255,  52,  16,  24); }
    inline Color Amber()      { return Color(255, 255, 196,  92); }

    inline Color White()      { return Color(255, 255, 255, 255); }
    inline Color Sub()        { return Color(255, 174, 174, 188); } // High-contrast readable secondary
    inline Color Dim()        { return Color(255, 126, 126, 142); } // Subtle metadata / durations
    inline Color DarkInk()    { return Color(255,   8,   8,  10); }
}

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

// Native GTA VI crisp high-contrast white focus frame (zero neon glow, zero stripe clutter)
void draw_focus_frame(Graphics& g, float x, float y, float w, float h, float r, Color fill_col) {
    fill_rrect(g, fill_col, x, y, w, h, r);
    draw_rrect(g, vc::White(), 2.2f, x, y, w, h, r);
}

void draw_search_glyph(Graphics& g, float cx, float cy, float r, Color col) {
    Pen p(col, 2.2f);
    p.SetStartCap(LineCapRound);
    p.SetEndCap(LineCapRound);
    g.DrawEllipse(&p, cx - r, cy - r, r * 2.0f, r * 2.0f);
    float d = r * 0.72f;
    g.DrawLine(&p, cx + d, cy + d, cx + r * 1.42f, cy + r * 1.42f);
}

void draw_eq_bars(Graphics& g, float x, float y, float h, bool active, int phase) {
    static constexpr float kH[4][3] = {
        { 0.42f, 0.96f, 0.62f },
        { 0.86f, 0.48f, 0.92f },
        { 0.54f, 0.88f, 0.40f },
        { 0.94f, 0.58f, 0.78f },
    };
    const float* hs = active ? kH[phase & 3] : kH[0];
    Color col = active ? vc::Accent() : vc::Sub();
    for (int i = 0; i < 3; ++i) {
        float bh = active ? (h * hs[i]) : (h * 0.34f);
        fill_rrect(g, col, x + i * 5.5f, y + h - bh, 3.6f, bh, 1.5f);
    }
}

void draw_music_note_glyph(Graphics& g, float cx, float cy, float sz, Color col) {
    Pen stem(col, 2.0f);
    stem.SetStartCap(LineCapRound);
    stem.SetEndCap(LineCapRound);
    SolidBrush br(col);
    float x1 = cx - sz * 0.16f;
    float x2 = cx + sz * 0.28f;
    float yTop = cy - sz * 0.36f;
    float yBot = cy + sz * 0.24f;
    g.DrawLine(&stem, x1, yBot, x1, yTop + 3.0f);
    g.DrawLine(&stem, x2, yBot - 4.0f, x2, yTop);
    Pen beam(col, 3.2f);
    g.DrawLine(&beam, x1, yTop + 3.0f, x2, yTop);
    g.FillEllipse(&br, x1 - 7.5f, yBot - 4.0f, 9.0f, 7.0f);
    g.FillEllipse(&br, x2 - 7.5f, yBot - 8.0f, 9.0f, 7.0f);
}

void draw_play_icon(Graphics& g, float cx, float cy, float sz, Color col) {
    SolidBrush br(col);
    PointF pts[3] = {
        PointF(cx - sz * 0.34f, cy - sz * 0.48f),
        PointF(cx + sz * 0.50f, cy),
        PointF(cx - sz * 0.34f, cy + sz * 0.48f)
    };
    g.FillPolygon(&br, pts, 3);
}

void draw_pause_icon(Graphics& g, float cx, float cy, float sz, Color col) {
    float bw = sz * 0.27f;
    float bh = sz * 0.86f;
    float gap = sz * 0.22f;
    fill_rrect(g, col, cx - gap * 0.5f - bw, cy - bh * 0.5f, bw, bh, 1.8f);
    fill_rrect(g, col, cx + gap * 0.5f,      cy - bh * 0.5f, bw, bh, 1.8f);
}

void draw_prev_icon(Graphics& g, float cx, float cy, float sz, Color col) {
    SolidBrush br(col);
    float bar_w = sz * 0.17f;
    float bh = sz * 0.80f;
    fill_rrect(g, col, cx - sz * 0.46f, cy - bh * 0.5f, bar_w, bh, 1.2f);
    PointF pts[3] = {
        PointF(cx + sz * 0.46f, cy - bh * 0.5f),
        PointF(cx - sz * 0.22f, cy),
        PointF(cx + sz * 0.46f, cy + bh * 0.5f)
    };
    g.FillPolygon(&br, pts, 3);
}

void draw_next_icon(Graphics& g, float cx, float cy, float sz, Color col) {
    SolidBrush br(col);
    float bar_w = sz * 0.17f;
    float bh = sz * 0.80f;
    PointF pts[3] = {
        PointF(cx - sz * 0.46f, cy - bh * 0.5f),
        PointF(cx + sz * 0.22f, cy),
        PointF(cx - sz * 0.46f, cy + bh * 0.5f)
    };
    g.FillPolygon(&br, pts, 3);
    fill_rrect(g, col, cx + sz * 0.29f, cy - bh * 0.5f, bar_w, bh, 1.2f);
}

void draw_speaker_icon(Graphics& g, float x, float y, float sz, float vol, Color col) {
    SolidBrush br(col);
    PointF body[6] = {
        PointF(x,              y + sz * 0.34f),
        PointF(x + sz * 0.28f, y + sz * 0.34f),
        PointF(x + sz * 0.58f, y + sz * 0.10f),
        PointF(x + sz * 0.58f, y + sz * 0.90f),
        PointF(x + sz * 0.28f, y + sz * 0.66f),
        PointF(x,              y + sz * 0.66f)
    };
    g.FillPolygon(&br, body, 6);
    Pen wave(col, 1.8f);
    wave.SetStartCap(LineCapRound);
    wave.SetEndCap(LineCapRound);
    if (vol > 0.05f) {
        g.DrawArc(&wave, x + sz * 0.44f, y + sz * 0.24f, sz * 0.36f, sz * 0.52f, -55.0f, 110.0f);
    }
    if (vol > 0.55f) {
        g.DrawArc(&wave, x + sz * 0.52f, y + sz * 0.08f, sz * 0.54f, sz * 0.84f, -55.0f, 110.0f);
    }
}

void draw_scrollbar(Graphics& g, float x, float y, float h, int total, int visible, int scroll) {
    if (total <= visible || visible <= 0 || h < 24.0f) return;
    fill_rrect(g, Color(75, 255, 255, 255), x, y, 3.0f, h, 1.5f);
    float thumb_h = std::max(28.0f, h * (static_cast<float>(visible) / static_cast<float>(total)));
    int max_scroll = std::max(1, total - visible);
    float frac = std::clamp(static_cast<float>(scroll) / static_cast<float>(max_scroll), 0.0f, 1.0f);
    float ty = y + (h - thumb_h) * frac;
    fill_rrect(g, vc::White(), x, ty, 3.0f, thumb_h, 1.5f);
}

// Clean album art thumbnail tile: draws real cached cover .jpg if present, else refined tonal square
void draw_track_thumb(Graphics& g, Bitmap* cover, const std::string& seed,
                      float x, float y, float sz, bool playing, bool active_eq, int eq_phase) {
    GraphicsState gs = g.Save();
    GraphicsPath clip;
    add_rrect(clip, x, y, sz, sz, 7.0f);
    g.SetClip(&clip);

    if (cover) {
        g.DrawImage(cover, x, y, sz, sz);
    } else {
        // Restrained muted tonal cover tiles (tasteful, high-contrast, never garish rainbow)
        static constexpr uint8_t kTones[][3] = {
            { 38, 22, 32 }, // Deep Vice Rose
            { 28, 26, 40 }, // Slate Indigo
            { 36, 28, 24 }, // Warm Espresso
            { 24, 34, 38 }, // Deep Teal Slate
            { 34, 24, 38 }, // Plum Charcoal
            { 32, 32, 36 }, // Graphite
        };
        uint32_t h = joaat(seed);
        const auto& c = kTones[h % std::size(kTones)];
        LinearGradientBrush bg(PointF(x, y), PointF(x + sz, y + sz),
                               Color(255, static_cast<BYTE>(c[0] + 18), static_cast<BYTE>(c[1] + 14), static_cast<BYTE>(c[2] + 18)),
                               Color(255, c[0], c[1], c[2]));
        g.FillRectangle(&bg, x, y, sz, sz);
        if (!playing) {
            draw_music_note_glyph(g, x + sz * 0.5f, y + sz * 0.5f, sz * 0.56f, Color(165, 255, 255, 255));
        }
    }

    if (playing) {
        SolidBrush dim(Color(168, 8, 8, 12));
        g.FillRectangle(&dim, x, y, sz, sz);
        draw_eq_bars(g, x + sz * 0.5f - 7.5f, y + sz * 0.5f - 9.0f, 18.0f, active_eq, eq_phase);
    }

    g.Restore(gs);
    draw_rrect(g, playing ? vc::Accent() : Color(70, 255, 255, 255), playing ? 1.5f : 1.0f, x, y, sz, sz, 7.0f);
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

void pop_utf8_word(std::string& s) {
    while (!s.empty() && s.back() == ' ') s.pop_back();
    while (!s.empty() && s.back() != ' ') pop_utf8_char(s);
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

    // Auto-focus first result when a search completes
    bool was_search_busy = false;

    // Short toast confirmation banner
    std::wstring toast_text;
    bool toast_accent_pink = false;
    ULONGLONG toast_until = 0;

    void show_toast(const std::wstring& msg, ULONGLONG now, bool pink = false) {
        toast_text = msg;
        toast_accent_pink = pink;
        toast_until = now + 2200;
    }

    bool toast_active(ULONGLONG now) const {
        return !toast_text.empty() && now < toast_until;
    }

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

    void select_tab(int new_tab, const PhoneUiSnapshot& snap) {
        new_tab = std::clamp(new_tab, 0, 2);
        if (tab == new_tab && open_playlist_idx < 0 && !in_album_view) return;
        tab = new_tab;
        focus = 0;
        scroll = 0;
        if (tab != 1) open_playlist_idx = -1;
        clamp_focus(snap);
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

    void handle_enter(PhoneMusic* music, const PhoneUiSnapshot& snap, ULONGLONG now) {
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
                    if (!snap.album_tracks.empty()) {
                        music->play_tracks(snap.album_tracks, 0);
                        show_toast(L"Playing album", now, false);
                    }
                } else if (focus == 3) {
                    if (!snap.album_tracks.empty()) {
                        music->save_album_as_playlist(snap.album_title, snap.album_tracks);
                        show_toast(L"Saved album to Playlists", now, true);
                    }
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
                    const auto& pl = snap.playlists[static_cast<size_t>(open_playlist_idx)];
                    if (!pl.tracks.empty()) {
                        music->play_playlist(static_cast<size_t>(open_playlist_idx), 0);
                        show_toast(L"Playing " + trunc_w(pl.name, 18), now, false);
                    }
                    return;
                }
                if (can_del && focus == 1) {
                    music->delete_playlist(static_cast<size_t>(open_playlist_idx));
                    open_playlist_idx = -1;
                    focus = 0;
                    scroll = 0;
                    show_toast(L"Playlist deleted", now, true);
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

    void handle_enqueue(PhoneMusic* music, const PhoneUiSnapshot& snap, ULONGLONG now) {
        if (!music) return;
        if (tab == 0) {
            if (in_album_view) {
                if (focus >= 4) {
                    size_t idx = static_cast<size_t>(focus - 4);
                    if (idx < snap.album_tracks.size()) {
                        if (music->enqueue_track(snap.album_tracks[idx])) {
                            show_toast(L"Added to Queue", now, false);
                        }
                    }
                }
            } else if (focus >= 2) {
                size_t idx = static_cast<size_t>(focus - 2);
                if (idx < snap.search_results.size()) {
                    const auto& r = snap.search_results[idx];
                    if (!r.is_album) {
                        PhoneTrack pt{ r.id, r.title, r.artist, r.cover_url, r.duration_seconds };
                        if (music->enqueue_track(pt)) {
                            show_toast(L"Added to Queue", now, false);
                        }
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
                    if (music->enqueue_track(pl.tracks[tidx])) {
                        show_toast(L"Added to Queue", now, false);
                    }
                }
            }
        }
    }

    void handle_quick_add(PhoneMusic* music, const PhoneUiSnapshot& snap, ULONGLONG now) {
        if (!music) return;
        std::wstring target_name = (snap.active_playlist_idx < snap.playlists.size())
            ? trunc_w(snap.playlists[snap.active_playlist_idx].name, 16)
            : L"Playlist";

        if (tab == 0) {
            if (in_album_view) {
                if (focus >= 4) {
                    size_t idx = static_cast<size_t>(focus - 4);
                    if (idx < snap.album_tracks.size()) {
                        bool ok = music->add_track_to_playlist(snap.active_playlist_idx, snap.album_tracks[idx]);
                        show_toast(ok ? (L"Saved to " + target_name) : (L"Already in " + target_name), now, true);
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
                        bool ok = music->add_track_to_playlist(snap.active_playlist_idx, pt);
                        show_toast(ok ? (L"Saved to " + target_name) : (L"Already in " + target_name), now, true);
                    }
                }
            }
        } else if (tab == 1 && open_playlist_idx < 0 && focus >= 1) {
            size_t pidx = static_cast<size_t>(focus - 1);
            if (pidx < snap.playlists.size()) {
                const auto& pl = snap.playlists[pidx];
                if (pl.tracks.empty()) {
                    show_toast(L"Playlist is empty", now, true);
                } else {
                    music->play_playlist(pidx, 0);
                    show_toast(L"Playing " + trunc_w(pl.name, 18), now, false);
                }
            }
        }
    }

    void handle_delete_key(PhoneMusic* music, const PhoneUiSnapshot& snap, ULONGLONG now) {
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
                    show_toast(L"Removed from playlist", now, true);
                }
            }
        } else if (tab == 2 && !snap.queue.empty()) {
            size_t qidx = static_cast<size_t>(focus);
            if (qidx < snap.queue.size()) {
                music->remove_queue_index(qidx);
                if (focus > 0 && qidx + 1 == snap.queue.size()) --focus;
                show_toast(L"Removed from Queue", now, true);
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

    // Tiny 24-slot 48x48 cached album cover thumbnails (~200 KB max, freed on phone close)
    std::unordered_map<std::string, std::unique_ptr<Bitmap>> covers;

    void init() {
        if (ff) return;
        ff    = std::make_unique<FontFamily>(L"Segoe UI");
        f_hdr = std::make_unique<Font>(ff.get(), 26.0f, FontStyleBold, UnitPixel);
        f_tab = std::make_unique<Font>(ff.get(), 17.5f, FontStyleBold, UnitPixel);
        f_row = std::make_unique<Font>(ff.get(), 19.5f, FontStyleBold, UnitPixel);
        f_sub = std::make_unique<Font>(ff.get(), 15.5f, FontStyleRegular, UnitPixel);
        f_btn = std::make_unique<Font>(ff.get(), 16.0f, FontStyleBold, UnitPixel);
        f_pill= std::make_unique<Font>(ff.get(), 14.0f, FontStyleBold, UnitPixel);
        f_key = std::make_unique<Font>(ff.get(), 13.5f, FontStyleBold, UnitPixel);
        sf_l  = std::make_unique<StringFormat>(); sf_l->SetAlignment(StringAlignmentNear);   sf_l->SetLineAlignment(StringAlignmentCenter); sf_l->SetFormatFlags(StringFormatFlagsNoWrap);
        sf_c  = std::make_unique<StringFormat>(); sf_c->SetAlignment(StringAlignmentCenter); sf_c->SetLineAlignment(StringAlignmentCenter); sf_c->SetFormatFlags(StringFormatFlagsNoWrap);
        sf_r  = std::make_unique<StringFormat>(); sf_r->SetAlignment(StringAlignmentFar);    sf_r->SetLineAlignment(StringAlignmentCenter); sf_r->SetFormatFlags(StringFormatFlagsNoWrap);
    }

    Bitmap* get_cover(const std::filesystem::path& cache_dir, const std::string& vid) {
        if (vid.empty() || cache_dir.empty()) return nullptr;
        auto it = covers.find(vid);
        if (it != covers.end()) return it->second.get();
        if (covers.size() >= 24) covers.clear();

        auto jpg = cache_dir / (utf8_to_wide(vid) + L".jpg");
        std::error_code ec;
        if (!std::filesystem::is_regular_file(jpg, ec)) {
            covers.emplace(vid, nullptr);
            return nullptr;
        }
        auto raw = std::make_unique<Bitmap>(jpg.c_str());
        if (!raw || raw->GetLastStatus() != Ok || raw->GetWidth() == 0 || raw->GetHeight() == 0) {
            covers.emplace(vid, nullptr);
            return nullptr;
        }
        auto thumb = std::make_unique<Bitmap>(48, 48, PixelFormat32bppARGB);
        {
            Graphics tg(thumb.get());
            tg.SetInterpolationMode(InterpolationModeHighQualityBicubic);
            UINT sw = raw->GetWidth(), sh = raw->GetHeight();
            UINT side = std::min(sw, sh);
            tg.DrawImage(raw.get(), Rect(0, 0, 48, 48),
                         static_cast<INT>((sw - side) / 2), static_cast<INT>((sh - side) / 2),
                         static_cast<INT>(side), static_cast<INT>(side), UnitPixel);
        }
        Bitmap* ptr = thumb.get();
        covers.emplace(vid, std::move(thumb));
        return ptr;
    }

    void reset() {
        covers.clear();
        sf_r.reset(); sf_c.reset(); sf_l.reset();
        f_key.reset(); f_pill.reset(); f_btn.reset(); f_sub.reset();
        f_row.reset(); f_tab.reset(); f_hdr.reset(); ff.reset();
    }
};

struct KeycapItem {
    const wchar_t* key;
    const wchar_t* label;
};

// Authentic GTA VI native bottom prompt strip (crisp white keycaps + bold white uppercase labels, zero box clutter)
void draw_native_prompt_strip(Graphics& g, const Font& font, const StringFormat& sf_c,
                              float screen_w, float y, const KeycapItem* items, size_t count) {
    if (count == 0) return;
    StringFormat sf_nw;
    sf_nw.SetAlignment(StringAlignmentNear);
    sf_nw.SetLineAlignment(StringAlignmentCenter);
    sf_nw.SetFormatFlags(StringFormatFlagsNoWrap);

    float kws[6]{}, lws[6]{};
    float total_w = 0.0f;
    const float key_h = 22.0f;
    const float gap_lbl = 6.0f;
    const float gap_item = 16.0f;
    for (size_t i = 0; i < count && i < 6; ++i) {
        RectF kb{}, lb{};
        g.MeasureString(items[i].key,   -1, &font, PointF(0.0f, 0.0f), &sf_nw, &kb);
        g.MeasureString(items[i].label, -1, &font, PointF(0.0f, 0.0f), &sf_nw, &lb);
        kws[i] = std::max(24.0f, std::ceil(kb.Width) + 12.0f);
        lws[i] = std::ceil(lb.Width) + 2.0f;
        total_w += kws[i] + gap_lbl + lws[i];
        if (i + 1 < count) total_w += gap_item;
    }

    float x = std::max(14.0f, (screen_w - total_w) * 0.5f);
    SolidBrush brK(vc::DarkInk());
    SolidBrush brL(vc::White());
    for (size_t i = 0; i < count && i < 6; ++i) {
        fill_rrect(g, vc::White(), x, y, kws[i], key_h, 4.5f);
        g.DrawString(items[i].key,   -1, &font, RectF(x, y - 0.5f, kws[i], key_h + 1.0f), &sf_c, &brK);
        g.DrawString(items[i].label, -1, &font, RectF(x + kws[i] + gap_lbl, y - 0.5f, lws[i] + 4.0f, key_h + 1.0f), &sf_nw, &brL);
        x += kws[i] + gap_lbl + lws[i] + gap_item;
    }
}

// ---- Render 512x1024 High-Contrast GTA VI Vice Noir native 3D phone-glass UI ----
void render_phone_screen(HDC dc, PhoneGdiCache& gc, PhoneAppState& st, const PhoneUiSnapshot& snap,
                         ULONGLONG now, const std::filesystem::path& cache_dir = {}) {
    constexpr float W = static_cast<float>(engine::kPhoneScreenW); // 512
    constexpr float H = static_cast<float>(engine::kPhoneScreenH); // 1024

    st.clamp_focus(snap);
    gc.init();

    Graphics g(dc);
    g.SetSmoothingMode(SmoothingModeAntiAlias);
    g.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);

    // 1. Pure high-contrast OLED obsidian canvas
    g.Clear(vc::Bg());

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

    SolidBrush brW(vc::White()), brSub(vc::Sub()), brDim(vc::Dim()),
               brAcc(vc::Accent()), brAccHi(vc::AccentHi()),
               brWarn(vc::Amber()), brDark(vc::DarkInk());
    Pen rulePen(vc::Rule(), 1.0f);

    const float mx = 16.0f;
    const float mw = W - mx * 2.0f; // 480 px
    const bool actively_playing = snap.now.playing && !snap.now.paused && !snap.now.no_headphones_blocked;
    const int eq_phase = static_cast<int>(snap.now.elapsed_sec);

    // 2. Tight top status bar divider (y = 58 — hugs native clock/weather cleanly)
    g.DrawLine(&rulePen, 0.0f, 58.0f, W, 58.0f);

    // 3. Clean Editorial Underline Tab Bar (y = 60..104) — zero heavy pill boxes!
    const float ty = 60.0f;
    const float th = 44.0f;
    const float seg_w = mw / 3.0f;
    std::wstring q_tab_label = snap.queue.empty()
        ? L"QUEUE"
        : (L"QUEUE (" + std::to_wstring(snap.queue.size()) + L")");
    std::wstring tnames[3] = { L"SEARCH", L"PLAYLISTS", q_tab_label };
    for (int i = 0; i < 3; ++i) {
        float tx = mx + i * seg_w;
        bool sel = (st.tab == i);
        g.DrawString(tnames[i].c_str(), -1, &f_tab, RectF(tx, ty, seg_w, th - 4.0f), &sf_c, sel ? &brW : &brDim);
        if (sel) {
            fill_rrect(g, vc::Accent(), tx + 22.0f, ty + th - 3.5f, seg_w - 44.0f, 3.0f, 1.5f);
        }
    }
    g.DrawLine(&rulePen, 0.0f, ty + th, W, ty + th);

    // ---- Layout Bounds ----
    float cy = 116.0f;
    const bool show_no_hp = snap.now.no_headphones_blocked;
    const float dock_h = show_no_hp ? 156.0f : 130.0f;
    const float footer_y = 966.0f;
    const float fy = footer_y - dock_h;
    const float content_bottom = fy - 4.0f;

    auto is_track_playing = [&](const std::string& vid) -> bool {
        return snap.now.has_track && !vid.empty() && snap.now.track.video_id == vid;
    };

    if (st.tab == 0) {
        // Focus 0: Clean GTA VI rectangular Search Input (r = 10)
        const float sbh = 46.0f;
        if (st.typing_search || st.focus == 0) {
            draw_focus_frame(g, mx, cy, mw, sbh, 10.0f, vc::SurfaceHi());
        } else {
            fill_rrect(g, vc::Surface(), mx, cy, mw, sbh, 10.0f);
            draw_rrect(g, vc::Border(), 1.2f, mx, cy, mw, sbh, 10.0f);
        }
        draw_search_glyph(g, mx + 22.0f, cy + sbh * 0.5f - 1.0f, 7.0f,
                          (st.typing_search || st.focus == 0) ? vc::White() : vc::Sub());

        std::wstring sdisp;
        SolidBrush* sbr = &brW;
        if (st.search_text.empty()) {
            if (st.typing_search) {
                sdisp = L"Type song or album...|";
                sbr = &brW;
            } else {
                sdisp = L"Search songs or albums";
                sbr = &brSub;
            }
        } else {
            sdisp = trunc_w(st.search_text, 26) + (st.typing_search ? L"|" : L"");
        }
        g.DrawString(sdisp.c_str(), -1, &f_row, RectF(mx + 42.0f, cy, mw - 56.0f, sbh), &sf_l, sbr);
        cy += sbh + 10.0f;

        // Focus 1: Clean Songs / Albums switcher + active target playlist
        const float fh = 32.0f;
        if (st.focus == 1) {
            draw_focus_frame(g, mx - 3.0f, cy - 2.0f, 192.0f, fh + 4.0f, 8.0f, vc::Surface());
        }
        RectF f_song(mx, cy, 88.0f, fh);
        RectF f_alb(mx + 94.0f, cy, 92.0f, fh);
        if (!st.albums_mode) fill_rrect(g, vc::White(), f_song.X, f_song.Y, f_song.Width, f_song.Height, 6.0f);
        else fill_rrect(g, vc::Surface(), f_song.X, f_song.Y, f_song.Width, f_song.Height, 6.0f);
        if (st.albums_mode) fill_rrect(g, vc::White(), f_alb.X, f_alb.Y, f_alb.Width, f_alb.Height, 6.0f);
        else fill_rrect(g, vc::Surface(), f_alb.X, f_alb.Y, f_alb.Width, f_alb.Height, 6.0f);
        g.DrawString(L"Songs",  -1, &f_btn, f_song, &sf_c, !st.albums_mode ? &brDark : &brSub);
        g.DrawString(L"Albums", -1, &f_btn, f_alb,  &sf_c,  st.albums_mode ? &brDark : &brSub);

        if (snap.active_playlist_idx < snap.playlists.size()) {
            std::wstring plbl = L"Save \x2192 " + trunc_w(snap.playlists[snap.active_playlist_idx].name, 16);
            g.DrawString(plbl.c_str(), -1, &f_pill,
                         RectF(f_alb.X + f_alb.Width + 10.0f, cy, mw - (f_alb.X + f_alb.Width - mx) - 10.0f, fh),
                         &sf_r, &brSub);
        }
        cy += fh + 10.0f;

        if (st.in_album_view) {
            g.DrawString(L"\x2039 Search", -1, &f_pill, RectF(mx, cy, 82.0f, 24.0f), &sf_l, &brAccHi);
            g.DrawString(trunc_w(snap.album_title, 24).c_str(), -1, &f_row,
                         RectF(mx + 82.0f, cy - 1.0f, mw - 82.0f, 26.0f), &sf_l, &brW);
            cy += 30.0f;

            float abw = (mw - 10.0f) * 0.5f;
            float abh = 38.0f;
            if (st.focus == 2) draw_focus_frame(g, mx, cy, abw, abh, 8.0f, vc::Accent());
            else fill_rrect(g, vc::Accent(), mx, cy, abw, abh, 8.0f);
            g.DrawString(L"Play All", -1, &f_btn, RectF(mx, cy, abw, abh), &sf_c, &brW);

            float sbx = mx + abw + 10.0f;
            if (st.focus == 3) draw_focus_frame(g, sbx, cy, abw, abh, 8.0f, vc::SurfaceHi());
            else {
                fill_rrect(g, vc::Surface(), sbx, cy, abw, abh, 8.0f);
                draw_rrect(g, vc::Border(), 1.2f, sbx, cy, abw, abh, 8.0f);
            }
            g.DrawString(L"+ Save Playlist", -1, &f_btn, RectF(sbx, cy, abw, abh), &sf_c, &brW);
            cy += abh + 10.0f;

            if (snap.album_busy) {
                g.DrawString(L"Loading album tracks...", -1, &f_row, RectF(mx, cy + 16.0f, mw, 32.0f), &sf_l, &brSub);
            } else {
                const float row_h = 62.0f;
                int max_rows = std::max(1, static_cast<int>((content_bottom - cy) / row_h));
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
                    float ry = cy + r * row_h;
                    bool focused = (st.focus == 4 + idx);
                    bool cur = is_track_playing(t.video_id);

                    if (focused) draw_focus_frame(g, mx - 4.0f, ry + 2.0f, mw + 4.0f, row_h - 4.0f, 10.0f, vc::SurfaceHi());
                    else if (r > 0) g.DrawLine(&rulePen, mx + 54.0f, ry, mx + mw - 6.0f, ry);

                    draw_track_thumb(g, gc.get_cover(cache_dir, t.video_id), t.video_id + t.title,
                                     mx + 2.0f, ry + 9.0f, 44.0f, cur, actively_playing, eq_phase);

                    float tx = mx + 58.0f;
                    float right_w = focused ? 124.0f : 62.0f;
                    g.DrawString(trunc_w(t.title, focused ? 18 : 24).c_str(), -1, &f_row,
                                 RectF(tx, ry + 9.0f, (mx + mw - right_w) - tx, 24.0f),
                                 &sf_l, cur ? &brAccHi : &brW);
                    std::string sub = t.artist + (focused && t.duration_seconds > 0 ? (" \xC2\xB7 " + wide_to_utf8(fmt_time_w(t.duration_seconds, true))) : "");
                    g.DrawString(trunc_w(sub, focused ? 22 : 28).c_str(), -1, &f_sub,
                                 RectF(tx, ry + 34.0f, (mx + mw - right_w) - tx, 20.0f), &sf_l, &brSub);

                    if (focused) {
                        RectF qrc(mx + mw - 114.0f, ry + 15.0f, 48.0f, 32.0f);
                        RectF prc(mx + mw - 60.0f,  ry + 15.0f, 52.0f, 32.0f);
                        fill_rrect(g, vc::Surface(), qrc.X, qrc.Y, qrc.Width, qrc.Height, 6.0f);
                        draw_rrect(g, vc::Border(), 1.2f, qrc.X, qrc.Y, qrc.Width, qrc.Height, 6.0f);
                        fill_rrect(g, vc::Accent(), prc.X, prc.Y, prc.Width, prc.Height, 6.0f);
                        g.DrawString(L"+Q",  -1, &f_pill, qrc, &sf_c, &brW);
                        g.DrawString(L"+PL", -1, &f_pill, prc, &sf_c, &brW);
                    } else if (t.duration_seconds > 0) {
                        g.DrawString(fmt_time_w(t.duration_seconds, true).c_str(), -1, &f_pill,
                                     RectF(mx + mw - 64.0f, ry, 54.0f, row_h), &sf_r, &brDim);
                    }
                }
                draw_scrollbar(g, W - 7.0f, cy + 4.0f, content_bottom - cy - 8.0f,
                               static_cast<int>(snap.album_tracks.size()), max_rows, st.scroll);
            }
        } else if (snap.search_busy) {
            g.DrawString(L"Searching...", -1, &f_row, RectF(mx, cy + 32.0f, mw, 36.0f), &sf_c, &brW);
        } else if (!snap.search_err.empty()) {
            g.DrawString(trunc_w(snap.search_err, 36).c_str(), -1, &f_sub, RectF(mx, cy + 32.0f, mw, 36.0f), &sf_c, &brWarn);
        } else if (snap.search_results.empty()) {
            StringFormat sf_wrap;
            sf_wrap.SetAlignment(StringAlignmentCenter);
            sf_wrap.SetLineAlignment(StringAlignmentCenter);
            g.DrawString(L"Search any song or album", -1, &f_row, RectF(mx, cy + 68.0f, mw, 30.0f), &sf_c, &brW);
            g.DrawString(L"Press Enter above to type.\nQ adds to Queue  \x00B7  Tab saves to Playlist.",
                         -1, &f_sub, RectF(mx + 20.0f, cy + 102.0f, mw - 40.0f, 52.0f), &sf_wrap, &brSub);
        } else {
            const float row_h = 62.0f;
            int max_rows = std::max(1, static_cast<int>((content_bottom - cy) / row_h));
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
                float ry = cy + r * row_h;
                bool focused = (st.focus == 2 + idx);
                bool cur = !item.is_album && is_track_playing(item.id);

                if (focused) draw_focus_frame(g, mx - 4.0f, ry + 2.0f, mw + 4.0f, row_h - 4.0f, 10.0f, vc::SurfaceHi());
                else if (r > 0 && st.focus != 2 + idx - 1) g.DrawLine(&rulePen, mx + 56.0f, ry, mx + mw - 6.0f, ry);

                draw_track_thumb(g, item.is_album ? nullptr : gc.get_cover(cache_dir, item.id),
                                 item.id + item.title, mx + 2.0f, ry + 9.0f, 44.0f, cur, actively_playing, eq_phase);

                float tx = mx + 58.0f;
                float right_reserved = item.is_album ? 78.0f : (focused ? 124.0f : 62.0f);
                size_t title_chars = item.is_album ? 22 : (focused ? 18 : 24);
                g.DrawString(trunc_w(item.title, title_chars).c_str(), -1, &f_row,
                             RectF(tx, ry + 9.0f, (mx + mw - right_reserved) - tx, 24.0f),
                             &sf_l, cur ? &brAccHi : &brW);

                std::string meta = item.artist;
                if (item.is_album && !item.album.empty()) meta += " (" + item.album + ")";
                else if (focused && item.duration_seconds > 0) meta += " \xC2\xB7 " + wide_to_utf8(fmt_time_w(item.duration_seconds, true));
                g.DrawString(trunc_w(meta, focused ? 22 : 29).c_str(), -1, &f_sub,
                             RectF(tx, ry + 34.0f, (mx + mw - right_reserved) - tx, 20.0f), &sf_l, &brSub);

                if (item.is_album) {
                    RectF brc(mx + mw - 68.0f, ry + 15.0f, 60.0f, 32.0f);
                    fill_rrect(g, focused ? vc::Accent() : vc::Surface(), brc.X, brc.Y, brc.Width, brc.Height, 6.0f);
                    g.DrawString(L"OPEN", -1, &f_pill, brc, &sf_c, focused ? &brW : &brSub);
                } else if (focused) {
                    RectF qrc(mx + mw - 114.0f, ry + 15.0f, 48.0f, 32.0f);
                    RectF prc(mx + mw - 60.0f,  ry + 15.0f, 52.0f, 32.0f);
                    fill_rrect(g, vc::Surface(), qrc.X, qrc.Y, qrc.Width, qrc.Height, 6.0f);
                    draw_rrect(g, vc::Border(), 1.2f, qrc.X, qrc.Y, qrc.Width, qrc.Height, 6.0f);
                    fill_rrect(g, vc::Accent(), prc.X, prc.Y, prc.Width, prc.Height, 6.0f);
                    g.DrawString(L"+Q",  -1, &f_pill, qrc, &sf_c, &brW);
                    g.DrawString(L"+PL", -1, &f_pill, prc, &sf_c, &brW);
                } else if (item.duration_seconds > 0) {
                    g.DrawString(fmt_time_w(item.duration_seconds, true).c_str(), -1, &f_pill,
                                 RectF(mx + mw - 64.0f, ry, 54.0f, row_h), &sf_r, &brDim);
                }
            }
            draw_scrollbar(g, W - 7.0f, cy + 4.0f, content_bottom - cy - 8.0f,
                           static_cast<int>(snap.search_results.size()), max_rows, st.scroll);
        }
    } else if (st.tab == 1) {
        // ---- Playlists Tab ----
        if (st.open_playlist_idx >= 0 && st.open_playlist_idx < static_cast<int>(snap.playlists.size())) {
            const auto& pl = snap.playlists[static_cast<size_t>(st.open_playlist_idx)];
            bool can_del = snap.playlists.size() > 1;
            int track_start = can_del ? 2 : 1;

            g.DrawString(L"\x2039 Playlists", -1, &f_pill, RectF(mx, cy, 108.0f, 22.0f), &sf_l, &brAccHi);
            std::wstring cnt = std::to_wstring(pl.tracks.size()) + (pl.tracks.size() == 1 ? L" song" : L" songs");
            g.DrawString(cnt.c_str(), -1, &f_pill, RectF(mx + mw - 120.0f, cy, 120.0f, 22.0f), &sf_r, &brDim);
            cy += 24.0f;

            g.DrawString(trunc_w(pl.name, 24).c_str(), -1, &f_hdr, RectF(mx, cy, mw, 34.0f), &sf_l, &brW);
            cy += 40.0f;

            float abw = can_del ? (mw - 10.0f) * 0.66f : mw;
            float abh = 40.0f;
            if (st.focus == 0) draw_focus_frame(g, mx, cy, abw, abh, 8.0f, vc::Accent());
            else fill_rrect(g, vc::Accent(), mx, cy, abw, abh, 8.0f);
            g.DrawString(L"Play All", -1, &f_btn, RectF(mx, cy, abw, abh), &sf_c, &brW);

            if (can_del) {
                float dbx = mx + abw + 10.0f;
                float dbw = mw - abw - 10.0f;
                if (st.focus == 1) draw_focus_frame(g, dbx, cy, dbw, abh, 8.0f, vc::WarnBg());
                else {
                    fill_rrect(g, vc::Surface(), dbx, cy, dbw, abh, 8.0f);
                    draw_rrect(g, vc::Border(), 1.2f, dbx, cy, dbw, abh, 8.0f);
                }
                g.DrawString(L"Delete", -1, &f_btn, RectF(dbx, cy, dbw, abh), &sf_c, &brW);
            }
            cy += abh + 12.0f;

            if (pl.tracks.empty()) {
                StringFormat sf_wrap; sf_wrap.SetAlignment(StringAlignmentCenter); sf_wrap.SetLineAlignment(StringAlignmentCenter);
                g.DrawString(L"This playlist is empty.\nSearch any song and press TAB to save it here.",
                             -1, &f_sub, RectF(mx + 18.0f, cy + 36.0f, mw - 36.0f, 64.0f), &sf_wrap, &brSub);
            } else {
                const float row_h = 62.0f;
                int max_rows = std::max(1, static_cast<int>((content_bottom - cy) / row_h));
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
                    float ry = cy + r * row_h;
                    bool focused = (st.focus == track_start + idx);
                    bool cur = is_track_playing(t.video_id);

                    if (focused) draw_focus_frame(g, mx - 4.0f, ry + 2.0f, mw + 4.0f, row_h - 4.0f, 10.0f, vc::SurfaceHi());
                    else if (r > 0 && st.focus != track_start + idx - 1) g.DrawLine(&rulePen, mx + 56.0f, ry, mx + mw - 6.0f, ry);

                    draw_track_thumb(g, gc.get_cover(cache_dir, t.video_id), t.video_id + t.title,
                                     mx + 2.0f, ry + 9.0f, 44.0f, cur, actively_playing, eq_phase);

                    float tx = mx + 58.0f;
                    float right_w = focused ? 124.0f : 62.0f;
                    g.DrawString(trunc_w(t.title, focused ? 18 : 24).c_str(), -1, &f_row,
                                 RectF(tx, ry + 9.0f, (mx + mw - right_w) - tx, 24.0f),
                                 &sf_l, cur ? &brAccHi : &brW);
                    std::string sub = t.artist + (focused && t.duration_seconds > 0 ? (" \xC2\xB7 " + wide_to_utf8(fmt_time_w(t.duration_seconds, true))) : "");
                    g.DrawString(trunc_w(sub, focused ? 22 : 29).c_str(), -1, &f_sub,
                                 RectF(tx, ry + 34.0f, (mx + mw - right_w) - tx, 20.0f), &sf_l, &brSub);

                    if (focused) {
                        RectF qrc(mx + mw - 114.0f, ry + 15.0f, 48.0f, 32.0f);
                        RectF drc(mx + mw - 60.0f,  ry + 15.0f, 52.0f, 32.0f);
                        fill_rrect(g, vc::Surface(), qrc.X, qrc.Y, qrc.Width, qrc.Height, 6.0f);
                        draw_rrect(g, vc::Border(), 1.2f, qrc.X, qrc.Y, qrc.Width, qrc.Height, 6.0f);
                        fill_rrect(g, vc::WarnBg(), drc.X, drc.Y, drc.Width, drc.Height, 6.0f);
                        g.DrawString(L"+Q",  -1, &f_pill, qrc, &sf_c, &brW);
                        g.DrawString(L"DEL", -1, &f_pill, drc, &sf_c, &brW);
                    } else if (t.duration_seconds > 0) {
                        g.DrawString(fmt_time_w(t.duration_seconds, true).c_str(), -1, &f_pill,
                                     RectF(mx + mw - 64.0f, ry, 54.0f, row_h), &sf_r, &brDim);
                    }
                }
                draw_scrollbar(g, W - 7.0f, cy + 4.0f, content_bottom - cy - 8.0f,
                               static_cast<int>(pl.tracks.size()), max_rows, st.scroll);
            }
        } else {
            const float nbh = 44.0f;
            if (st.typing_new_pl || st.focus == 0) {
                draw_focus_frame(g, mx, cy, mw, nbh, 10.0f, vc::SurfaceHi());
            } else {
                fill_rrect(g, vc::Surface(), mx, cy, mw, nbh, 10.0f);
                draw_rrect(g, vc::Border(), 1.2f, mx, cy, mw, nbh, 10.0f);
            }
            if (st.typing_new_pl) {
                std::wstring disp = st.new_pl_text.empty()
                    ? L"New playlist name... (Enter)"
                    : (trunc_w(st.new_pl_text, 24) + L"|");
                g.DrawString(disp.c_str(), -1, &f_row, RectF(mx + 14.0f, cy, mw - 28.0f, nbh),
                             &sf_l, st.new_pl_text.empty() ? &brSub : &brW);
            } else {
                g.DrawString(L"+ New Playlist", -1, &f_btn, RectF(mx, cy, mw, nbh), &sf_c, &brW);
            }
            cy += nbh + 12.0f;

            const float row_h = 66.0f;
            int max_rows = std::max(1, static_cast<int>((content_bottom - cy) / row_h));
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
                float ry = cy + r * row_h;
                bool focused = (st.focus == 1 + idx);
                bool active_target = (static_cast<size_t>(idx) == snap.active_playlist_idx);

                if (focused) draw_focus_frame(g, mx - 4.0f, ry + 2.0f, mw + 4.0f, row_h - 4.0f, 10.0f, vc::SurfaceHi());
                else if (r > 0 && st.focus != 1 + idx - 1) g.DrawLine(&rulePen, mx + 56.0f, ry, mx + mw - 6.0f, ry);

                std::string cover_vid = pl.tracks.empty() ? "" : pl.tracks[0].video_id;
                draw_track_thumb(g, gc.get_cover(cache_dir, cover_vid), pl.name,
                                 mx + 2.0f, ry + 11.0f, 44.0f, false, false, 0);

                float tx = mx + 58.0f;
                g.DrawString(trunc_w(pl.name, 20).c_str(), -1, &f_row,
                             RectF(tx, ry + 10.0f, mw - 148.0f, 25.0f), &sf_l, &brW);
                std::wstring sub = std::to_wstring(pl.tracks.size()) + (pl.tracks.size() == 1 ? L" song" : L" songs")
                                 + (active_target ? L" \x00B7 Save target" : L"");
                g.DrawString(sub.c_str(), -1, &f_sub,
                             RectF(tx, ry + 36.0f, mw - 148.0f, 22.0f), &sf_l, active_target ? &brAccHi : &brSub);

                if (focused) {
                    RectF prc(mx + mw - 78.0f, ry + 17.0f, 70.0f, 32.0f);
                    fill_rrect(g, vc::Accent(), prc.X, prc.Y, prc.Width, prc.Height, 6.0f);
                    g.DrawString(L"TAB \x25B6", -1, &f_pill, prc, &sf_c, &brW);
                } else {
                    g.DrawString(L"\x203A", -1, &f_hdr, RectF(mx + mw - 32.0f, ry, 24.0f, row_h), &sf_r, &brDim);
                }
            }
            draw_scrollbar(g, W - 7.0f, cy + 4.0f, content_bottom - cy - 8.0f,
                           static_cast<int>(snap.playlists.size()), max_rows, st.scroll);
        }
    } else {
        // ---- Queue Tab ----
        if (snap.queue.empty()) {
            StringFormat sf_wrap; sf_wrap.SetAlignment(StringAlignmentCenter); sf_wrap.SetLineAlignment(StringAlignmentCenter);
            g.DrawString(L"Queue is empty", -1, &f_row, RectF(mx, cy + 72.0f, mw, 30.0f), &sf_c, &brW);
            g.DrawString(L"Search any song and press Enter to play\nor Q to queue it up next.",
                         -1, &f_sub, RectF(mx + 20.0f, cy + 106.0f, mw - 40.0f, 52.0f), &sf_wrap, &brSub);
        } else {
            std::wstring qhdr = L"UP NEXT  \x00B7  " + std::to_wstring(snap.queue.size()) +
                                (snap.queue.size() == 1 ? L" TRACK" : L" TRACKS");
            g.DrawString(qhdr.c_str(), -1, &f_key, RectF(mx + 2.0f, cy, mw - 4.0f, 22.0f), &sf_l, &brDim);
            cy += 26.0f;

            const float row_h = 62.0f;
            int max_rows = std::max(1, static_cast<int>((content_bottom - cy) / row_h));
            if (st.focus < st.scroll) st.scroll = st.focus;
            if (st.focus >= st.scroll + max_rows) st.scroll = st.focus - max_rows + 1;
            int max_scroll = std::max(0, static_cast<int>(snap.queue.size()) - max_rows);
            st.scroll = std::clamp(st.scroll, 0, max_scroll);

            for (int r = 0; r < max_rows && (st.scroll + r) < static_cast<int>(snap.queue.size()); ++r) {
                int idx = st.scroll + r;
                const auto& t = snap.queue[static_cast<size_t>(idx)];
                float ry = cy + r * row_h;
                bool cur = (snap.now.has_track && static_cast<size_t>(idx) == snap.now.queue_pos);
                bool focused = (st.focus == idx);

                if (focused) draw_focus_frame(g, mx - 4.0f, ry + 2.0f, mw + 4.0f, row_h - 4.0f, 10.0f, vc::SurfaceHi());
                else if (r > 0 && st.focus != idx - 1) g.DrawLine(&rulePen, mx + 56.0f, ry, mx + mw - 6.0f, ry);

                draw_track_thumb(g, gc.get_cover(cache_dir, t.video_id), t.video_id + t.title,
                                 mx + 2.0f, ry + 9.0f, 44.0f, cur, actively_playing, eq_phase);

                float tx = mx + 58.0f;
                float right_w = focused ? 72.0f : 62.0f;
                g.DrawString(trunc_w(t.title, 22).c_str(), -1, &f_row,
                             RectF(tx, ry + 9.0f, (mx + mw - right_w) - tx, 24.0f),
                             &sf_l, cur ? &brAccHi : &brW);
                g.DrawString(trunc_w(t.artist, 28).c_str(), -1, &f_sub,
                             RectF(tx, ry + 34.0f, (mx + mw - right_w) - tx, 20.0f), &sf_l, &brSub);

                if (focused) {
                    RectF drc(mx + mw - 60.0f, ry + 15.0f, 52.0f, 32.0f);
                    fill_rrect(g, vc::WarnBg(), drc.X, drc.Y, drc.Width, drc.Height, 6.0f);
                    g.DrawString(L"DEL", -1, &f_pill, drc, &sf_c, &brW);
                } else if (t.duration_seconds > 0) {
                    g.DrawString(fmt_time_w(t.duration_seconds, true).c_str(), -1, &f_pill,
                                 RectF(mx + mw - 64.0f, ry, 54.0f, row_h), &sf_r, &brDim);
                }
            }
            draw_scrollbar(g, W - 7.0f, cy + 4.0f, content_bottom - cy - 8.0f,
                           static_cast<int>(snap.queue.size()), max_rows, st.scroll);
        }
    }

    // ---- Crisp Floating Toast Confirmation ----
    if (st.toast_active(now)) {
        const float tw_pill = std::min(mw - 32.0f, std::max(176.0f, static_cast<float>(st.toast_text.size()) * 10.5f + 36.0f));
        const float th_pill = 32.0f;
        const float tx_pill = (W - tw_pill) * 0.5f;
        const float ty_pill = fy - th_pill - 10.0f;
        fill_rrect(g, vc::White(), tx_pill, ty_pill, tw_pill, th_pill, 16.0f);
        g.DrawString(st.toast_text.c_str(), -1, &f_pill, RectF(tx_pill, ty_pill, tw_pill, th_pill), &sf_c, &brDark);
    }

    // ---- Seamless Edge-to-Edge Now Playing Bar (Apple Music / GTA VI style) ----
    {
        SolidBrush dockBr(vc::DockBg());
        g.FillRectangle(&dockBr, 0.0f, fy, W, dock_h);
    }

    // Full-width razor-sharp 4px progress bar flush along the top edge of the dock
    bool has_dur = snap.now.has_track && snap.now.duration_sec > 0.5;
    float ratio = has_dur ? static_cast<float>(std::clamp(snap.now.elapsed_sec / snap.now.duration_sec, 0.0, 1.0)) : 0.0f;
    {
        SolidBrush trkBr(Color(255, 42, 42, 52));
        g.FillRectangle(&trkBr, 0.0f, fy, W, 4.0f);
        if (ratio > 0.003f) {
            SolidBrush fillBr(show_no_hp ? vc::Amber() : vc::Accent());
            g.FillRectangle(&fillBr, 0.0f, fy, W * ratio, 4.0f);
        }
    }

    float ny = fy + 4.0f;
    if (show_no_hp) {
        SolidBrush wb(vc::WarnBar());
        g.FillRectangle(&wb, 0.0f, ny, W, 26.0f);
        g.DrawString(L"NO HEADPHONES  \x00B7  EQUIP OR USE CAR RADIO",
                     -1, &f_key, RectF(mx, ny, mw, 26.0f), &sf_c, &brWarn);
        ny += 26.0f;
    }

    // Dock Row 1: [46x46 Album Cover] + Title / Artist + Status Badge & Time
    const float r1y = ny + 10.0f;
    draw_track_thumb(g, snap.now.has_track ? gc.get_cover(cache_dir, snap.now.track.video_id) : nullptr,
                     snap.now.has_track ? (snap.now.track.video_id + snap.now.track.title) : "idle",
                     mx, r1y, 46.0f, false, false, 0);

    std::wstring np_title = snap.now.has_track ? trunc_w(snap.now.track.title, 20) : L"Nothing playing";
    std::wstring np_sub;
    SolidBrush* sub_br = &brSub;
    if (!snap.now.status_note.empty()) {
        np_sub = trunc_w(snap.now.status_note, 26);
        if (snap.now.loading) sub_br = &brAccHi;
    } else if (snap.now.has_track) {
        np_sub = trunc_w(snap.now.track.artist, 26);
    } else {
        np_sub = show_no_hp ? L"Equip headphones or use car radio" : L"Pick a song or playlist";
    }

    const float info_x = mx + 58.0f;
    const float right_col_w = 114.0f;
    g.DrawString(np_title.c_str(), -1, &f_row, RectF(info_x, r1y + 1.0f, mw - 58.0f - right_col_w - 6.0f, 24.0f), &sf_l, &brW);
    g.DrawString(np_sub.c_str(),   -1, &f_sub, RectF(info_x, r1y + 25.0f, mw - 58.0f - right_col_w - 6.0f, 20.0f), &sf_l, sub_br);

    // Compact output mode tag + elapsed/total time right-aligned
    if (snap.now.in_vehicle) {
        fill_rrect(g, vc::White(), mx + mw - 66.0f, r1y + 2.0f, 66.0f, 20.0f, 4.0f);
        g.DrawString(L"IN CAR", -1, &f_key, RectF(mx + mw - 66.0f, r1y + 2.0f, 66.0f, 20.0f), &sf_c, &brDark);
    } else if (snap.now.headphones_equipped) {
        fill_rrect(g, vc::AccentDim(), mx + mw - 102.0f, r1y + 2.0f, 102.0f, 20.0f, 4.0f);
        g.DrawString(L"HEADPHONES", -1, &f_key, RectF(mx + mw - 102.0f, r1y + 2.0f, 102.0f, 20.0f), &sf_c, &brAccHi);
    } else {
        fill_rrect(g, vc::WarnBg(), mx + mw - 68.0f, r1y + 2.0f, 68.0f, 20.0f, 4.0f);
        g.DrawString(L"MUTED", -1, &f_key, RectF(mx + mw - 68.0f, r1y + 2.0f, 68.0f, 20.0f), &sf_c, &brW);
    }
    std::wstring tstr = fmt_time_w(static_cast<int>(snap.now.elapsed_sec), snap.now.has_track)
                      + L" / " + fmt_time_w(static_cast<int>(snap.now.duration_sec), has_dur);
    g.DrawString(tstr.c_str(), -1, &f_key, RectF(mx + mw - right_col_w, r1y + 26.0f, right_col_w, 20.0f), &sf_r, &brDim);

    // Dock Row 2: Compact Volume (left) + Sleek Transport Controls (center-right)
    const float r2y = r1y + 56.0f;
    const float r2h = 46.0f;
    const float r2mid = r2y + r2h * 0.5f;

    // Left: Speaker + thin high-contrast white volume slider + %
    draw_speaker_icon(g, mx + 2.0f, r2mid - 9.0f, 18.0f, snap.now.volume, vc::Sub());
    const float vbx = mx + 28.0f;
    const float vbw = 104.0f;
    fill_rrect(g, Color(255, 48, 48, 58), vbx, r2mid - 2.5f, vbw, 5.0f, 2.5f);
    float vnorm = std::clamp(snap.now.volume / 2.0f, 0.0f, 1.0f);
    if (vnorm > 0.005f) {
        fill_rrect(g, vc::White(), vbx, r2mid - 2.5f, std::max(5.0f, vbw * vnorm), 5.0f, 2.5f);
    }
    g.FillEllipse(&brW, vbx + vbw * vnorm - 5.0f, r2mid - 5.0f, 10.0f, 10.0f);
    std::wstring vpct = std::to_wstring(static_cast<int>(std::lround(snap.now.volume * 100.0f))) + L"%";
    g.DrawString(vpct.c_str(), -1, &f_key, RectF(vbx + vbw + 8.0f, r2mid - 10.0f, 44.0f, 20.0f), &sf_l, &brSub);

    // Right-aligned transport: Prev  (White Circle Play/Pause)  Next
    const float pp_d = 42.0f;
    const float pp_cx = mx + mw - 72.0f;
    draw_prev_icon(g, pp_cx - 52.0f, r2mid, 17.0f, vc::White());
    draw_next_icon(g, pp_cx + 52.0f, r2mid, 17.0f, vc::White());
    SolidBrush ppBr(show_no_hp ? vc::SurfaceHi() : vc::White());
    g.FillEllipse(&ppBr, pp_cx - pp_d * 0.5f, r2mid - pp_d * 0.5f, pp_d, pp_d);
    if (actively_playing) {
        draw_pause_icon(g, pp_cx, r2mid, 17.0f, vc::DarkInk());
    } else {
        draw_play_icon(g, pp_cx + 1.5f, r2mid, 18.0f, show_no_hp ? vc::Amber() : vc::DarkInk());
    }

    g.DrawLine(&rulePen, 0.0f, footer_y, W, footer_y);

    // ---- Authentic GTA VI Native Bottom Prompt Strip (y = 976) ----
    if (st.typing_search || st.typing_new_pl) {
        const KeycapItem keys[] = {
            { L"ENTER", L"SEARCH" },
            { L"DEL",   L"CLEAR" },
            { L"ESC",   L"CANCEL" },
        };
        draw_native_prompt_strip(g, f_key, sf_c, W, footer_y + 13.0f, keys, std::size(keys));
    } else if (st.tab == 0 && st.focus == 0) {
        const KeycapItem keys[] = {
            { L"ENTER", L"TYPE" },
            { L"SPACE", L"PAUSE" },
            { L"A/D",   L"TABS" },
            { L"ESC",   L"BACK" },
        };
        draw_native_prompt_strip(g, f_key, sf_c, W, footer_y + 13.0f, keys, std::size(keys));
    } else if (st.tab == 2) {
        const KeycapItem keys[] = {
            { L"ENTER", L"PLAY" },
            { L"DEL",   L"REMOVE" },
            { L"SPACE", L"PAUSE" },
            { L"ESC",   L"BACK" },
        };
        draw_native_prompt_strip(g, f_key, sf_c, W, footer_y + 13.0f, keys, std::size(keys));
    } else if (st.tab == 1 && st.open_playlist_idx < 0) {
        const KeycapItem keys[] = {
            { L"ENTER", L"OPEN" },
            { L"TAB",   L"PLAY" },
            { L"SPACE", L"PAUSE" },
            { L"ESC",   L"BACK" },
        };
        draw_native_prompt_strip(g, f_key, sf_c, W, footer_y + 13.0f, keys, std::size(keys));
    } else if (st.tab == 1 && st.open_playlist_idx >= 0) {
        const KeycapItem keys[] = {
            { L"ENTER", L"PLAY" },
            { L"Q",     L"QUEUE" },
            { L"DEL",   L"REMOVE" },
            { L"ESC",   L"BACK" },
        };
        draw_native_prompt_strip(g, f_key, sf_c, W, footer_y + 13.0f, keys, std::size(keys));
    } else {
        const KeycapItem keys[] = {
            { L"ENTER", L"PLAY" },
            { L"Q",     L"QUEUE" },
            { L"TAB",   L"SAVE" },
            { L"ESC",   L"BACK" },
        };
        draw_native_prompt_strip(g, f_key, sf_c, W, footer_y + 13.0f, keys, std::size(keys));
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
        if (allow_repeat && (now - hold_start) >= 290 && (now - last_fire) >= 85) {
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
    bool prev_toast_shown = false;
    bool prev_toggle_down = false;

    RepeatKey k_up, k_dn, k_lt, k_rt, k_ent, k_q, k_tab, k_bksp, k_del, k_spc, k_prev, k_next, k_vdn, k_vup;
    RepeatKey k_t1, k_t2, k_t3;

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
                g_wheel_steps.store(0, std::memory_order_relaxed);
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
            g_wheel_steps.store(0, std::memory_order_relaxed);
            while (engine::consume_phone_music_back()) {}
            st.reset_for_open();
            clear_typing_queues();

            // Snapshot currently held keys/buttons so launching with Enter/Space/A doesn't fire twice
            WORD pad = poll_xinput_buttons(xinput_fn);
            k_up.prev   = ((GetAsyncKeyState(VK_UP) & 0x8000) != 0)    || ((GetAsyncKeyState('W') & 0x8000) != 0) || ((pad & kPadUp) != 0);
            k_dn.prev   = ((GetAsyncKeyState(VK_DOWN) & 0x8000) != 0)  || ((GetAsyncKeyState('S') & 0x8000) != 0) || ((pad & kPadDown) != 0);
            k_lt.prev   = ((GetAsyncKeyState(VK_LEFT) & 0x8000) != 0)  || ((GetAsyncKeyState('A') & 0x8000) != 0) || ((pad & kPadLeft) != 0);
            k_rt.prev   = ((GetAsyncKeyState(VK_RIGHT) & 0x8000) != 0) || ((GetAsyncKeyState('D') & 0x8000) != 0) || ((pad & kPadRight) != 0);
            k_ent.prev  = ((GetAsyncKeyState(VK_RETURN) & 0x8000) != 0)|| ((GetAsyncKeyState('E') & 0x8000) != 0) || ((pad & kPadA) != 0);
            k_q.prev    = ((GetAsyncKeyState('Q') & 0x8000) != 0)      || ((pad & kPadX) != 0);
            k_tab.prev  = ((GetAsyncKeyState(VK_TAB) & 0x8000) != 0)   || ((pad & kPadY) != 0);
            k_bksp.prev = ((GetAsyncKeyState(VK_BACK) & 0x8000) != 0)  || ((pad & kPadB) != 0);
            k_del.prev  = ((GetAsyncKeyState(VK_DELETE) & 0x8000) != 0)|| ((GetAsyncKeyState('X') & 0x8000) != 0);
            k_spc.prev  = ((GetAsyncKeyState(VK_SPACE) & 0x8000) != 0) || ((GetAsyncKeyState('P') & 0x8000) != 0);
            k_prev.prev = ((GetAsyncKeyState(VK_OEM_4) & 0x8000) != 0) || ((GetAsyncKeyState(VK_OEM_COMMA) & 0x8000) != 0);
            k_next.prev = ((GetAsyncKeyState(VK_OEM_6) & 0x8000) != 0) || ((GetAsyncKeyState(VK_OEM_PERIOD) & 0x8000) != 0);
            k_vdn.prev  = ((GetAsyncKeyState(VK_OEM_MINUS) & 0x8000) != 0) || ((GetAsyncKeyState(VK_SUBTRACT) & 0x8000) != 0) || ((pad & kPadLB) != 0);
            k_vup.prev  = ((GetAsyncKeyState(VK_OEM_PLUS) & 0x8000) != 0)  || ((GetAsyncKeyState(VK_ADD) & 0x8000) != 0)      || ((pad & kPadRB) != 0);
            k_t1.prev   = ((GetAsyncKeyState('1') & 0x8000) != 0);
            k_t2.prev   = ((GetAsyncKeyState('2') & 0x8000) != 0);
            k_t3.prev   = ((GetAsyncKeyState('3') & 0x8000) != 0);

            shown = true;
            dirty_.store(true, std::memory_order_release);
        }

        PhoneUiSnapshot snap = music_ ? music_->ui_snapshot() : PhoneUiSnapshot{};

        // Auto-focus first search result when a search completes
        if (st.was_search_busy && !snap.search_busy && st.tab == 0 && !st.in_album_view && !snap.search_results.empty()) {
            st.focus = 2;
            st.scroll = 0;
        }
        st.was_search_busy = snap.search_busy;
        st.clamp_focus(snap);

        bool input_dirty = false;
        ULONGLONG now = GetTickCount64();

        if (st.typing_search || st.typing_new_pl) {
            g_wheel_steps.store(0, std::memory_order_relaxed);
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
                if (vk == kKeyCtrlBack) {
                    if (!target->empty()) {
                        pop_utf8_word(*target);
                        input_dirty = true;
                    }
                } else if (vk == VK_BACK) {
                    if (!target->empty()) {
                        pop_utf8_char(*target);
                        input_dirty = true;
                    }
                } else if (vk == VK_DELETE) {
                    if (!target->empty()) {
                        target->clear();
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
                        std::string clean_name = trim(st.new_pl_text);
                        if (!clean_name.empty()) {
                            music_->create_playlist(clean_name);
                            st.show_toast(L"Created " + trunc_w(clean_name, 18), now, true);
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

            // Mouse wheel scrolling (clamped to +-3 steps per frame)
            int wsteps = std::clamp(g_wheel_steps.exchange(0, std::memory_order_relaxed), -3, 3);
            if (wsteps != 0 && n > 0) {
                st.focus = std::clamp(st.focus + wsteps, 0, n - 1);
                input_dirty = true;
            }

            // Up/Down: Arrow keys, W/S, Gamepad D-Pad & Left Stick
            if (k_up.poll(((GetAsyncKeyState(VK_UP) & 0x8000) != 0) ||
                          ((GetAsyncKeyState('W') & 0x8000) != 0) ||
                          ((pad & kPadUp) != 0), now, true)) {
                if (n > 0) {
                    st.focus = (st.focus > 0) ? (st.focus - 1) : (n - 1);
                    input_dirty = true;
                }
            }
            if (k_dn.poll(((GetAsyncKeyState(VK_DOWN) & 0x8000) != 0) ||
                          ((GetAsyncKeyState('S') & 0x8000) != 0) ||
                          ((pad & kPadDown) != 0), now, true)) {
                if (n > 0) {
                    st.focus = (st.focus + 1) % n;
                    input_dirty = true;
                }
            }

            // Left/Right: Arrow keys, A/D, Gamepad D-Pad & Left Stick
            if (k_lt.poll(((GetAsyncKeyState(VK_LEFT) & 0x8000) != 0) ||
                          ((GetAsyncKeyState('A') & 0x8000) != 0) ||
                          ((pad & kPadLeft) != 0), now, false)) {
                st.handle_tab_switch(-1, music_, snap);
                input_dirty = true;
            }
            if (k_rt.poll(((GetAsyncKeyState(VK_RIGHT) & 0x8000) != 0) ||
                          ((GetAsyncKeyState('D') & 0x8000) != 0) ||
                          ((pad & kPadRight) != 0), now, false)) {
                st.handle_tab_switch(+1, music_, snap);
                input_dirty = true;
            }

            // Direct 1/2/3 tab jump
            if (k_t1.poll((GetAsyncKeyState('1') & 0x8000) != 0, now, false)) { st.select_tab(0, snap); input_dirty = true; }
            if (k_t2.poll((GetAsyncKeyState('2') & 0x8000) != 0, now, false)) { st.select_tab(1, snap); input_dirty = true; }
            if (k_t3.poll((GetAsyncKeyState('3') & 0x8000) != 0, now, false)) { st.select_tab(2, snap); input_dirty = true; }

            // Select / Play: Enter, E, Gamepad A
            if (k_ent.poll(((GetAsyncKeyState(VK_RETURN) & 0x8000) != 0) ||
                           ((GetAsyncKeyState('E') & 0x8000) != 0) ||
                           ((pad & kPadA) != 0), now, false)) {
                st.handle_enter(music_, snap, now);
                input_dirty = true;
            }

            // Add to Queue (+Q): Q, Gamepad X (except in Queue tab where Pad X removes)
            bool pad_x_for_q = (st.tab != 2) && ((pad & kPadX) != 0);
            if (k_q.poll(((GetAsyncKeyState('Q') & 0x8000) != 0) || pad_x_for_q, now, false)) {
                st.handle_enqueue(music_, snap, now);
                input_dirty = true;
            }

            // Add to Playlist (+PL) / Quick Play Playlist: Tab, Gamepad Y
            if (k_tab.poll(((GetAsyncKeyState(VK_TAB) & 0x8000) != 0) || ((pad & kPadY) != 0), now, false)) {
                st.handle_quick_add(music_, snap, now);
                input_dirty = true;
            }

            // Remove item: Delete, X, or Gamepad X on Queue tab
            bool pad_x_for_del = (st.tab == 2) && ((pad & kPadX) != 0);
            if (k_del.poll(((GetAsyncKeyState(VK_DELETE) & 0x8000) != 0) ||
                           ((GetAsyncKeyState('X') & 0x8000) != 0) ||
                           pad_x_for_del, now, false)) {
                st.handle_delete_key(music_, snap, now);
                input_dirty = true;
            }

            // Play / Pause: Space or P
            if (k_spc.poll(((GetAsyncKeyState(VK_SPACE) & 0x8000) != 0) ||
                           ((GetAsyncKeyState('P') & 0x8000) != 0), now, false)) {
                if (music_) music_->toggle_pause();
                input_dirty = true;
            }

            // Previous / Next track: [ / ] or , / .
            if (k_prev.poll(((GetAsyncKeyState(VK_OEM_4) & 0x8000) != 0) ||
                            ((GetAsyncKeyState(VK_OEM_COMMA) & 0x8000) != 0), now, false)) {
                if (music_) music_->prev_track();
                input_dirty = true;
            }
            if (k_next.poll(((GetAsyncKeyState(VK_OEM_6) & 0x8000) != 0) ||
                            ((GetAsyncKeyState(VK_OEM_PERIOD) & 0x8000) != 0), now, false)) {
                if (music_) music_->next_track();
                input_dirty = true;
            }

            // Volume Down / Up: - / =, Numpad - / +, Gamepad LB / RB
            if (k_vdn.poll(((GetAsyncKeyState(VK_OEM_MINUS) & 0x8000) != 0) ||
                           ((GetAsyncKeyState(VK_SUBTRACT) & 0x8000) != 0) ||
                           ((pad & kPadLB) != 0), now, true)) {
                if (music_) music_->adjust_volume(-0.08f);
                input_dirty = true;
            }
            if (k_vup.poll(((GetAsyncKeyState(VK_OEM_PLUS) & 0x8000) != 0) ||
                           ((GetAsyncKeyState(VK_ADD) & 0x8000) != 0) ||
                           ((pad & kPadRB) != 0), now, true)) {
                if (music_) music_->adjust_volume(0.08f);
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

        // Re-render & push texture ONLY when state, cursor, text, toast, or elapsed second changed
        uint64_t rev = music_ ? music_->revision() : 0;
        if (input_dirty || rev != last_rev) {
            snap = music_ ? music_->ui_snapshot() : PhoneUiSnapshot{};
        }
        int cur_sec = static_cast<int>(snap.now.elapsed_sec);
        bool toast_now = st.toast_active(now);

        bool need_paint = dirty_.exchange(false, std::memory_order_acq_rel) ||
                          input_dirty ||
                          (rev != last_rev) ||
                          (toast_now != prev_toast_shown) ||
                          (snap.now.playing && !snap.now.paused && !snap.now.no_headphones_blocked && cur_sec != last_sec);

        if (need_paint) {
            if (surf.ensure(engine::kPhoneScreenW, engine::kPhoneScreenH)) {
                render_phone_screen(surf.mem_dc, gc, st, snap, now, music_ ? music_->cache_dir() : std::filesystem::path{});
                surf.swizzle_bgra_to_rgba(rgba_buf);
                engine::set_phone_music_screen(true, rgba_buf.data(), rgba_buf.size());
                last_rev = rev;
                last_sec = cur_sec;
                prev_toast_shown = toast_now;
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
