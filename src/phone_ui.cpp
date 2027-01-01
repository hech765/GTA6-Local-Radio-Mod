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

// ---- High-Contrast Vice City OLED Palette ----
namespace vc {
    inline Color BgTop()      { return Color(255,   8,   6,  16); } // Deep OLED Vice night
    inline Color BgMid()      { return Color(255,   5,   5,  11); }
    inline Color BgBot()      { return Color(255,   4,   4,   9); }
    inline Color StatusBg()   { return Color(255,   9,   7,  18); }

    inline Color Pink()       { return Color(255, 255,  46, 151); } // Vivid Hot Vice Pink
    inline Color Coral()      { return Color(255, 255,  96,  92); } // Bright Sunset Coral
    inline Color Cyan()       { return Color(255,   0, 240, 255); } // Electric Miami Cyan
    inline Color CyanBright() { return Color(255, 132, 248, 255); }
    inline Color PinkSoft()   { return Color(255, 255, 156, 212); }
    inline Color Amber()      { return Color(255, 255, 210, 110); } // High-contrast sunset gold

    inline Color Card()       { return Color(255,  18,  17,  29); }
    inline Color CardAlt()    { return Color(255,  27,  23,  46); }
    inline Color FocusBg()    { return Color(255,  32,  20,  58); }
    inline Color DockBg()     { return Color(255,  15,  14,  25); }
    inline Color Border()     { return Color(255,  72,  64, 112); }
    inline Color BorderSub()  { return Color(255,  48,  43,  78); }

    inline Color PillCyanBg() { return Color(255,   8,  68,  88); }
    inline Color PillPinkBg() { return Color(255,  92,  18,  64); }
    inline Color PillDimBg()  { return Color(255,  34,  30,  54); }
    inline Color WarnBg()     { return Color(255, 214,  44,  78); }
    inline Color WarnCard()   { return Color(255,  76,  20,  42); }
    inline Color DelBg()      { return Color(255, 184,  36,  68); }

    inline Color White()      { return Color(255, 255, 255, 255); }
    inline Color Sub()        { return Color(255, 224, 220, 244); }
    inline Color Dim()        { return Color(255, 178, 172, 210); }
    inline Color DarkInk()    { return Color(255,   6,   5,  12); }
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

void fill_rrect_grad(Graphics& g, Color c1, Color c2, float x, float y, float w, float h, float r, bool vertical = false) {
    PointF p1(x, y);
    PointF p2 = vertical ? PointF(x, y + h) : PointF(x + w, y);
    LinearGradientBrush br(p1, p2, c1, c2);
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

void draw_focus_rrect(Graphics& g, float x, float y, float w, float h, float r, Color fill_col, bool left_accent = false) {
    fill_rrect(g, fill_col, x, y, w, h, r);
    // Soft Miami Cyan ambient halo + crisp 2.2px focus border
    draw_rrect(g, Color(72, 44, 230, 245), 5.0f, x - 1.0f, y - 1.0f, w + 2.0f, h + 2.0f, r + 1.0f);
    draw_rrect(g, vc::Cyan(), 2.2f, x, y, w, h, r);
    if (left_accent && h >= 28.0f) {
        fill_rrect_grad(g, vc::Pink(), vc::Coral(), x + 3.0f, y + 9.0f, 4.0f, h - 18.0f, 2.0f, true);
    }
}

void draw_focus_grad_btn(Graphics& g, float x, float y, float w, float h, float r, Color c1, Color c2) {
    fill_rrect_grad(g, c1, c2, x, y, w, h, r, false);
    draw_rrect(g, Color(85, 44, 230, 245), 5.0f, x - 1.0f, y - 1.0f, w + 2.0f, h + 2.0f, r + 1.0f);
    draw_rrect(g, vc::White(), 2.0f, x, y, w, h, r);
}

void draw_headphone_logo(Graphics& g, float x, float y, float sz) {
    // Sleek Vice City circular badge + studio headphones
    LinearGradientBrush badge(PointF(x, y), PointF(x + sz, y + sz), Color(255, 52, 22, 92), Color(255, 18, 16, 44));
    g.FillEllipse(&badge, x, y, sz, sz);

    LinearGradientBrush rimBr(PointF(x, y), PointF(x + sz, y + sz), vc::Pink(), vc::Cyan());
    Pen ring(&rimBr, std::max(2.0f, sz * 0.065f));
    g.DrawEllipse(&ring, x + 1.0f, y + 1.0f, sz - 2.0f, sz - 2.0f);

    Pen band(vc::White(), std::max(2.2f, sz * 0.11f));
    band.SetStartCap(LineCapRound);
    band.SetEndCap(LineCapRound);
    g.DrawArc(&band, x + sz * 0.22f, y + sz * 0.20f, sz * 0.56f, sz * 0.56f, 180.0f, 180.0f);

    fill_rrect(g, vc::White(), x + sz * 0.18f, y + sz * 0.48f, sz * 0.16f, sz * 0.30f, sz * 0.07f);
    fill_rrect(g, vc::White(), x + sz * 0.66f, y + sz * 0.48f, sz * 0.16f, sz * 0.30f, sz * 0.07f);
    fill_rrect(g, vc::Cyan(),  x + sz * 0.31f, y + sz * 0.52f, sz * 0.06f, sz * 0.22f, sz * 0.03f);
    fill_rrect(g, vc::Cyan(),  x + sz * 0.63f, y + sz * 0.52f, sz * 0.06f, sz * 0.22f, sz * 0.03f);
}

void draw_search_glyph(Graphics& g, float cx, float cy, float r, Color col) {
    Pen p(col, 2.3f);
    p.SetStartCap(LineCapRound);
    p.SetEndCap(LineCapRound);
    g.DrawEllipse(&p, cx - r, cy - r, r * 2.0f, r * 2.0f);
    float d = r * 0.72f;
    g.DrawLine(&p, cx + d, cy + d, cx + r * 1.42f, cy + r * 1.42f);
}

void draw_eq_bars(Graphics& g, float x, float y, float h, bool active, int phase) {
    // 3 crisp equalizer bars (subtle pulse synced to elapsed second — zero extra redraws)
    static constexpr float kH[4][3] = {
        { 0.45f, 0.95f, 0.65f },
        { 0.85f, 0.50f, 0.92f },
        { 0.55f, 0.88f, 0.42f },
        { 0.92f, 0.60f, 0.80f },
    };
    const float* hs = active ? kH[phase & 3] : kH[0];
    Color cols[3] = { vc::Pink(), vc::Cyan(), vc::CyanBright() };
    for (int i = 0; i < 3; ++i) {
        float bh = active ? (h * hs[i]) : (h * 0.35f);
        float bx = x + i * 6.0f;
        fill_rrect(g, active ? cols[i] : vc::Dim(), bx, y + h - bh, 4.0f, bh, 2.0f);
    }
}

void draw_play_icon(Graphics& g, float cx, float cy, float sz, Color col) {
    SolidBrush br(col);
    PointF pts[3] = {
        PointF(cx - sz * 0.36f, cy - sz * 0.50f),
        PointF(cx + sz * 0.52f, cy),
        PointF(cx - sz * 0.36f, cy + sz * 0.50f)
    };
    g.FillPolygon(&br, pts, 3);
}

void draw_pause_icon(Graphics& g, float cx, float cy, float sz, Color col) {
    float bw = sz * 0.28f;
    float bh = sz * 0.92f;
    float gap = sz * 0.22f;
    fill_rrect(g, col, cx - gap * 0.5f - bw, cy - bh * 0.5f, bw, bh, 2.2f);
    fill_rrect(g, col, cx + gap * 0.5f,      cy - bh * 0.5f, bw, bh, 2.2f);
}

void draw_prev_icon(Graphics& g, float cx, float cy, float sz, Color col) {
    SolidBrush br(col);
    float bar_w = sz * 0.18f;
    float bh = sz * 0.84f;
    fill_rrect(g, col, cx - sz * 0.48f, cy - bh * 0.5f, bar_w, bh, 1.5f);
    PointF pts[3] = {
        PointF(cx + sz * 0.48f, cy - bh * 0.5f),
        PointF(cx - sz * 0.24f, cy),
        PointF(cx + sz * 0.48f, cy + bh * 0.5f)
    };
    g.FillPolygon(&br, pts, 3);
}

void draw_next_icon(Graphics& g, float cx, float cy, float sz, Color col) {
    SolidBrush br(col);
    float bar_w = sz * 0.18f;
    float bh = sz * 0.84f;
    PointF pts[3] = {
        PointF(cx - sz * 0.48f, cy - bh * 0.5f),
        PointF(cx + sz * 0.24f, cy),
        PointF(cx - sz * 0.48f, cy + bh * 0.5f)
    };
    g.FillPolygon(&br, pts, 3);
    fill_rrect(g, col, cx + sz * 0.30f, cy - bh * 0.5f, bar_w, bh, 1.5f);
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
    Pen wave(col, 2.0f);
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
    if (total <= visible || visible <= 0 || h < 20.0f) return;
    fill_rrect(g, Color(110, 62, 52, 98), x, y, 4.0f, h, 2.0f);
    float thumb_h = std::max(26.0f, h * (static_cast<float>(visible) / static_cast<float>(total)));
    int max_scroll = std::max(1, total - visible);
    float frac = std::clamp(static_cast<float>(scroll) / static_cast<float>(max_scroll), 0.0f, 1.0f);
    float ty = y + (h - thumb_h) * frac;
    fill_rrect_grad(g, vc::Pink(), vc::Cyan(), x, ty, 4.0f, thumb_h, 2.0f, true);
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

    void init() {
        if (ff) return;
        ff    = std::make_unique<FontFamily>(L"Segoe UI");
        f_hdr = std::make_unique<Font>(ff.get(), 28.0f, FontStyleBold, UnitPixel);
        f_tab = std::make_unique<Font>(ff.get(), 19.0f, FontStyleBold, UnitPixel);
        f_row = std::make_unique<Font>(ff.get(), 20.5f, FontStyleBold, UnitPixel);
        f_sub = std::make_unique<Font>(ff.get(), 16.5f, FontStyleRegular, UnitPixel);
        f_btn = std::make_unique<Font>(ff.get(), 17.0f, FontStyleBold, UnitPixel);
        f_pill= std::make_unique<Font>(ff.get(), 15.0f, FontStyleBold, UnitPixel);
        f_key = std::make_unique<Font>(ff.get(), 14.0f, FontStyleBold, UnitPixel);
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

struct KeycapItem {
    const wchar_t* key;
    const wchar_t* label;
};

void draw_keycap_grid_row(Graphics& g, const Font& font, const StringFormat& sf_c,
                          float x0, float w, float y, const KeycapItem* items, size_t count, bool primary_row) {
    if (count == 0) return;
    StringFormat sf_nw;
    sf_nw.SetAlignment(StringAlignmentNear);
    sf_nw.SetLineAlignment(StringAlignmentCenter);
    sf_nw.SetFormatFlags(StringFormatFlagsNoWrap);

    const float cell_w = w / static_cast<float>(count);
    const float key_h = 20.0f;
    const float gap_lbl = 5.0f;

    SolidBrush brKPrimary(vc::DarkInk());
    SolidBrush brKSecondary(vc::White());
    SolidBrush brLPrimary(vc::White());
    SolidBrush brLSecondary(vc::Sub());

    for (size_t i = 0; i < count; ++i) {
        RectF kb{}, lb{};
        g.MeasureString(items[i].key,   -1, &font, PointF(0.0f, 0.0f), &sf_nw, &kb);
        g.MeasureString(items[i].label, -1, &font, PointF(0.0f, 0.0f), &sf_nw, &lb);
        float kw = std::max(24.0f, std::ceil(kb.Width) + 10.0f);
        float lw = std::ceil(lb.Width) + 2.0f;
        float item_w = kw + gap_lbl + lw;
        float cx0 = x0 + static_cast<float>(i) * cell_w;
        float ix = cx0 + std::max(0.0f, (cell_w - item_w) * 0.5f);

        if (primary_row) {
            fill_rrect(g, Color(255, 246, 244, 255), ix, y + 1.0f, kw, key_h, 5.0f);
            g.DrawString(items[i].key,   -1, &font, RectF(ix, y, kw, key_h + 2.0f), &sf_c, &brKPrimary);
            g.DrawString(items[i].label, -1, &font, RectF(ix + kw + gap_lbl, y, lw + 4.0f, key_h + 2.0f), &sf_nw, &brLPrimary);
        } else {
            fill_rrect(g, Color(255, 34, 30, 56), ix, y + 1.0f, kw, key_h, 5.0f);
            draw_rrect(g, Color(220, 110, 98, 168), 1.1f, ix, y + 1.0f, kw, key_h, 5.0f);
            g.DrawString(items[i].key,   -1, &font, RectF(ix, y, kw, key_h + 2.0f), &sf_c, &brKSecondary);
            g.DrawString(items[i].label, -1, &font, RectF(ix + kw + gap_lbl, y, lw + 4.0f, key_h + 2.0f), &sf_nw, &brLSecondary);
        }

        // Subtle vertical divider between columns
        if (i + 1 < count) {
            Pen divP(Color(95, 96, 86, 148), 1.0f);
            float dx = cx0 + cell_w;
            g.DrawLine(&divP, dx, y + 4.0f, dx, y + key_h - 2.0f);
        }
    }
}

// ---- Render 512x1024 Vice City native 3D phone-glass UI ----
void render_phone_screen(HDC dc, PhoneGdiCache& gc, PhoneAppState& st, const PhoneUiSnapshot& snap, ULONGLONG now) {
    constexpr float W = static_cast<float>(engine::kPhoneScreenW); // 512
    constexpr float H = static_cast<float>(engine::kPhoneScreenH); // 1024

    st.clamp_focus(snap);
    gc.init();

    Graphics g(dc);
    g.SetSmoothingMode(SmoothingModeAntiAlias);
    g.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);

    // 1. High-Contrast OLED Vice Night Canvas
    {
        LinearGradientBrush bgTop(PointF(0.0f, 0.0f), PointF(0.0f, 360.0f), vc::BgTop(), vc::BgMid());
        g.FillRectangle(&bgTop, 0.0f, 0.0f, W, 360.0f);
        SolidBrush bgBot(vc::BgBot());
        g.FillRectangle(&bgBot, 0.0f, 360.0f, W, H - 360.0f);
    }

    // 2. Compact Top Status-Bar Backing (tight edges around native clock/weather) + Vice Hairline
    {
        SolidBrush brStatus(vc::StatusBg());
        g.FillRectangle(&brStatus, 0.0f, 0.0f, W, 62.0f);
        LinearGradientBrush lineBr(PointF(0.0f, 61.0f), PointF(W, 61.0f), vc::Pink(), vc::Cyan());
        Color stops[3] = { vc::Pink(), vc::Coral(), vc::Cyan() };
        REAL  pos[3]   = { 0.0f, 0.45f, 1.0f };
        lineBr.SetInterpolationColors(stops, pos, 3);
        g.FillRectangle(&lineBr, 0.0f, 60.5f, W, 2.2f);
    }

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
               brPink(vc::Pink()), brPinkSoft(vc::PinkSoft()),
               brCyan(vc::Cyan()), brCyanBright(vc::CyanBright()),
               brWarn(vc::Amber()), brDark(vc::DarkInk());

    const float mx = 16.0f;
    const float mw = W - mx * 2.0f; // 480 px
    const bool actively_playing = snap.now.playing && !snap.now.paused && !snap.now.no_headphones_blocked;
    const int eq_phase = static_cast<int>(snap.now.elapsed_sec);

    // ---- Unified Segmented Tab Bar directly below status bar (y = 72) — maximum content space! ----
    const float ty = 72.0f;
    const float th = 42.0f;
    fill_rrect(g, vc::Card(), mx, ty, mw, th, 21.0f);
    draw_rrect(g, vc::Border(), 1.5f, mx, ty, mw, th, 21.0f);

    const float pad_seg = 4.0f;
    const float seg_w = (mw - pad_seg * 2.0f) / 3.0f;
    std::wstring q_tab_label = snap.queue.empty()
        ? L"Queue"
        : (L"Queue (" + std::to_wstring(snap.queue.size()) + L")");
    std::wstring tnames[3] = { L"Search", L"Playlists", q_tab_label };
    for (int i = 0; i < 3; ++i) {
        float tx = mx + pad_seg + i * seg_w;
        bool sel = (st.tab == i);
        if (sel) {
            fill_rrect_grad(g, vc::Pink(), vc::Coral(), tx, ty + pad_seg, seg_w, th - pad_seg * 2.0f, 17.0f);
        }
        g.DrawString(tnames[i].c_str(), -1, &f_tab,
                     RectF(tx, ty + pad_seg, seg_w, th - pad_seg * 2.0f), &sf_c, sel ? &brW : &brSub);
    }

    // ---- Content Area Bounds (expanded by ~76px!) ----
    float cy = 124.0f;
    const bool show_no_hp = snap.now.no_headphones_blocked;
    const float card_h = show_no_hp ? 218.0f : 188.0f;
    const float fy = 934.0f - card_h;
    const float content_bottom = fy - 10.0f;

    auto is_track_playing = [&](const std::string& vid) -> bool {
        return snap.now.has_track && !vid.empty() && snap.now.track.video_id == vid;
    };

    if (st.tab == 0) {
        // Focus 0: Search Box with vector magnifying glass
        const float sbh = 48.0f;
        if (st.typing_search || st.focus == 0) {
            draw_focus_rrect(g, mx, cy, mw, sbh, 24.0f, vc::CardAlt());
        } else {
            fill_rrect(g, vc::Card(), mx, cy, mw, sbh, 24.0f);
            draw_rrect(g, vc::Border(), 1.3f, mx, cy, mw, sbh, 24.0f);
        }
        draw_search_glyph(g, mx + 24.0f, cy + sbh * 0.5f - 1.0f, 7.5f,
                          (st.typing_search || st.focus == 0) ? vc::Cyan() : vc::Sub());

        std::wstring sdisp;
        SolidBrush* sbr = &brW;
        if (st.search_text.empty()) {
            if (st.typing_search) {
                sdisp = L"Type song or album...|";
                sbr = &brCyanBright;
            } else {
                sdisp = L"Search songs or albums...";
                sbr = &brSub;
            }
        } else {
            sdisp = trunc_w(st.search_text, 23) + (st.typing_search ? L"|" : L"");
        }
        g.DrawString(sdisp.c_str(), -1, &f_row, RectF(mx + 44.0f, cy, mw - 60.0f, sbh), &sf_l, sbr);
        cy += sbh + 10.0f;

        // Focus 1: Songs / Albums filter toggle + active target playlist
        const float fh = 36.0f;
        if (st.focus == 1) {
            draw_focus_rrect(g, mx - 4.0f, cy - 3.0f, mw + 8.0f, fh + 6.0f, 18.0f, Color(150, 38, 26, 68));
        }
        RectF f_song(mx, cy, 94.0f, fh);
        RectF f_alb(mx + 102.0f, cy, 102.0f, fh);
        fill_rrect(g, !st.albums_mode ? vc::White() : vc::Card(), f_song.X, f_song.Y, f_song.Width, f_song.Height, 18.0f);
        fill_rrect(g,  st.albums_mode ? vc::White() : vc::Card(), f_alb.X,  f_alb.Y,  f_alb.Width,  f_alb.Height,  18.0f);
        if ( st.albums_mode) draw_rrect(g, vc::BorderSub(), 1.2f, f_song.X, f_song.Y, f_song.Width, f_song.Height, 18.0f);
        if (!st.albums_mode) draw_rrect(g, vc::BorderSub(), 1.2f, f_alb.X,  f_alb.Y,  f_alb.Width,  f_alb.Height,  18.0f);
        g.DrawString(L"Songs",  -1, &f_btn, f_song, &sf_c, !st.albums_mode ? &brDark : &brSub);
        g.DrawString(L"Albums", -1, &f_btn, f_alb,  &sf_c,  st.albums_mode ? &brDark : &brSub);

        if (snap.active_playlist_idx < snap.playlists.size()) {
            std::wstring plbl = L"+PL \x2192 " + trunc_w(snap.playlists[snap.active_playlist_idx].name, 13);
            g.DrawString(plbl.c_str(), -1, &f_pill,
                         RectF(f_alb.X + f_alb.Width + 8.0f, cy, mw - (f_alb.X + f_alb.Width - mx) - 8.0f, fh),
                         &sf_r, &brPinkSoft);
        }
        cy += fh + 10.0f;

        if (st.in_album_view) {
            // Breadcrumb + Album title
            g.DrawString(L"\x2039 Search", -1, &f_pill, RectF(mx + 2.0f, cy, 86.0f, 26.0f), &sf_l, &brCyan);
            g.DrawString(trunc_w(snap.album_title, 22).c_str(), -1, &f_row,
                         RectF(mx + 88.0f, cy - 1.0f, mw - 90.0f, 28.0f), &sf_l, &brW);
            cy += 32.0f;

            float abw = (mw - 10.0f) * 0.5f;
            float abh = 40.0f;
            if (st.focus == 2) draw_focus_grad_btn(g, mx, cy, abw, abh, 20.0f, vc::Pink(), vc::Coral());
            else fill_rrect_grad(g, vc::Pink(), vc::Coral(), mx, cy, abw, abh, 20.0f);
            g.DrawString(L"Play All", -1, &f_btn, RectF(mx, cy, abw, abh), &sf_c, &brW);

            float sbx = mx + abw + 10.0f;
            if (st.focus == 3) draw_focus_rrect(g, sbx, cy, abw, abh, 20.0f, vc::FocusBg());
            else {
                fill_rrect(g, vc::CardAlt(), sbx, cy, abw, abh, 20.0f);
                draw_rrect(g, vc::Border(), 1.3f, sbx, cy, abw, abh, 20.0f);
            }
            g.DrawString(L"+ Save Playlist", -1, &f_btn, RectF(sbx, cy, abw, abh), &sf_c, &brW);
            cy += abh + 10.0f;

            if (snap.album_busy) {
                g.DrawString(L"Loading album tracks...", -1, &f_row, RectF(mx + 4.0f, cy + 12.0f, mw, 32.0f), &sf_l, &brCyan);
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
                    bool cur = is_track_playing(t.video_id);

                    if (focused) draw_focus_rrect(g, mx, ry, mw - 6.0f, row_h, 14.0f, vc::FocusBg(), true);
                    else {
                        fill_rrect(g, cur ? vc::CardAlt() : vc::Card(), mx, ry, mw - 6.0f, row_h, 14.0f);
                        if (cur) draw_rrect(g, Color(140, 44, 230, 245), 1.3f, mx, ry, mw - 6.0f, row_h, 14.0f);
                    }

                    float tx = mx + 14.0f;
                    if (cur) {
                        draw_eq_bars(g, tx, ry + 20.0f, 20.0f, actively_playing, eq_phase);
                        tx += 24.0f;
                    } else {
                        std::wstring num = std::to_wstring(idx + 1);
                        g.DrawString(num.c_str(), -1, &f_pill, RectF(mx + 8.0f, ry, 24.0f, row_h), &sf_c, &brDim);
                        tx = mx + 34.0f;
                    }
                    float right_w = focused ? 132.0f : 72.0f;
                    g.DrawString(trunc_w(t.title, focused ? 18 : 23).c_str(), -1, &f_row,
                                 RectF(tx, ry + 6.0f, (mx + mw - 6.0f - right_w) - tx, 27.0f),
                                 &sf_l, cur ? &brCyanBright : &brW);
                    std::string sub = t.artist + (t.duration_seconds > 0 ? (" \xC2\xB7 " + wide_to_utf8(fmt_time_w(t.duration_seconds, true))) : "");
                    g.DrawString(trunc_w(sub, focused ? 22 : 28).c_str(), -1, &f_sub,
                                 RectF(tx, ry + 34.0f, (mx + mw - 6.0f - right_w) - tx, 22.0f), &sf_l, &brSub);

                    if (focused) {
                        RectF qrc(mx + mw - 126.0f, ry + 14.0f, 50.0f, 34.0f);
                        RectF prc(mx + mw - 70.0f,  ry + 14.0f, 54.0f, 34.0f);
                        fill_rrect(g, vc::PillCyanBg(), qrc.X, qrc.Y, qrc.Width, qrc.Height, 10.0f);
                        fill_rrect(g, vc::PillPinkBg(), prc.X, prc.Y, prc.Width, prc.Height, 10.0f);
                        g.DrawString(L"+Q",  -1, &f_pill, qrc, &sf_c, &brCyanBright);
                        g.DrawString(L"+PL", -1, &f_pill, prc, &sf_c, &brPinkSoft);
                    } else if (t.duration_seconds > 0) {
                        g.DrawString(fmt_time_w(t.duration_seconds, true).c_str(), -1, &f_pill,
                                     RectF(mx + mw - 74.0f, ry, 58.0f, row_h), &sf_r, &brDim);
                    }
                }
                draw_scrollbar(g, W - 12.0f, cy, content_bottom - cy,
                               static_cast<int>(snap.album_tracks.size()), max_rows, st.scroll);
            }
        } else if (snap.search_busy) {
            fill_rrect(g, vc::Card(), mx, cy + 12.0f, mw, 76.0f, 16.0f);
            draw_rrect(g, Color(140, 44, 230, 245), 1.3f, mx, cy + 12.0f, mw, 76.0f, 16.0f);
            g.DrawString(L"Searching Vice Music...", -1, &f_row, RectF(mx, cy + 12.0f, mw, 76.0f), &sf_c, &brCyanBright);
        } else if (!snap.search_err.empty()) {
            fill_rrect(g, vc::WarnCard(), mx, cy + 12.0f, mw, 76.0f, 16.0f);
            g.DrawString(trunc_w(snap.search_err, 36).c_str(), -1, &f_sub, RectF(mx + 16.0f, cy + 12.0f, mw - 32.0f, 76.0f), &sf_c, &brWarn);
        } else if (snap.search_results.empty()) {
            // Clean frosted welcome card
            const float eh = 178.0f;
            fill_rrect(g, vc::Card(), mx, cy + 14.0f, mw, eh, 18.0f);
            draw_rrect(g, vc::BorderSub(), 1.3f, mx, cy + 14.0f, mw, eh, 18.0f);
            draw_headphone_logo(g, mx + mw * 0.5f - 24.0f, cy + 30.0f, 48.0f);
            g.DrawString(L"Find any song or album", -1, &f_row,
                         RectF(mx + 16.0f, cy + 88.0f, mw - 32.0f, 28.0f), &sf_c, &brW);
            g.DrawString(L"Press Enter above to search.\nQ adds to Queue  \x00B7  Tab saves to Playlist.",
                         -1, &f_sub, RectF(mx + 20.0f, cy + 118.0f, mw - 40.0f, 54.0f), &sf_c, &brSub);
        } else {
            const float row_h = 64.0f;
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
                bool cur = !item.is_album && is_track_playing(item.id);

                if (focused) draw_focus_rrect(g, mx, ry, mw - 6.0f, row_h, 14.0f, vc::FocusBg(), true);
                else {
                    fill_rrect(g, cur ? vc::CardAlt() : vc::Card(), mx, ry, mw - 6.0f, row_h, 14.0f);
                    if (cur) draw_rrect(g, Color(140, 44, 230, 245), 1.3f, mx, ry, mw - 6.0f, row_h, 14.0f);
                }

                float tx = mx + 14.0f;
                if (cur) {
                    draw_eq_bars(g, tx, ry + 21.0f, 20.0f, actively_playing, eq_phase);
                    tx += 24.0f;
                }

                float right_reserved = item.is_album ? 86.0f : (focused ? 132.0f : 72.0f);
                size_t title_chars = item.is_album ? 22 : (focused ? 19 : 25);
                g.DrawString(trunc_w(item.title, title_chars).c_str(), -1, &f_row,
                             RectF(tx, ry + 7.0f, (mx + mw - 6.0f - right_reserved) - tx, 28.0f),
                             &sf_l, cur ? &brCyanBright : &brW);

                std::string meta = item.artist;
                if (item.is_album && !item.album.empty()) meta += " (" + item.album + ")";
                else if (focused && item.duration_seconds > 0) meta += " \xC2\xB7 " + wide_to_utf8(fmt_time_w(item.duration_seconds, true));
                g.DrawString(trunc_w(meta, focused ? 24 : 30).c_str(), -1, &f_sub,
                             RectF(tx, ry + 35.0f, (mx + mw - 6.0f - right_reserved) - tx, 23.0f), &sf_l, &brSub);

                if (item.is_album) {
                    RectF brc(mx + mw - 80.0f, ry + 15.0f, 66.0f, 34.0f);
                    fill_rrect(g, focused ? vc::PillPinkBg() : vc::PillDimBg(), brc.X, brc.Y, brc.Width, brc.Height, 10.0f);
                    g.DrawString(L"OPEN", -1, &f_pill, brc, &sf_c, focused ? &brPinkSoft : &brSub);
                } else if (focused) {
                    RectF qrc(mx + mw - 126.0f, ry + 15.0f, 50.0f, 34.0f);
                    RectF prc(mx + mw - 70.0f,  ry + 15.0f, 54.0f, 34.0f);
                    fill_rrect(g, vc::PillCyanBg(), qrc.X, qrc.Y, qrc.Width, qrc.Height, 10.0f);
                    fill_rrect(g, vc::PillPinkBg(), prc.X, prc.Y, prc.Width, prc.Height, 10.0f);
                    g.DrawString(L"+Q",  -1, &f_pill, qrc, &sf_c, &brCyanBright);
                    g.DrawString(L"+PL", -1, &f_pill, prc, &sf_c, &brPinkSoft);
                } else if (item.duration_seconds > 0) {
                    g.DrawString(fmt_time_w(item.duration_seconds, true).c_str(), -1, &f_pill,
                                 RectF(mx + mw - 74.0f, ry, 58.0f, row_h), &sf_r, &brDim);
                }
            }
            draw_scrollbar(g, W - 12.0f, cy, content_bottom - cy,
                           static_cast<int>(snap.search_results.size()), max_rows, st.scroll);
        }
    } else if (st.tab == 1) {
        // ---- Playlists Tab ----
        if (st.open_playlist_idx >= 0 && st.open_playlist_idx < static_cast<int>(snap.playlists.size())) {
            const auto& pl = snap.playlists[static_cast<size_t>(st.open_playlist_idx)];
            bool can_del = snap.playlists.size() > 1;
            int track_start = can_del ? 2 : 1;

            // Breadcrumb + Playlist Title + Count
            g.DrawString(L"\x2039 Playlists", -1, &f_pill, RectF(mx + 2.0f, cy, 108.0f, 24.0f), &sf_l, &brCyan);
            std::wstring cnt = std::to_wstring(pl.tracks.size()) + (pl.tracks.size() == 1 ? L" song" : L" songs");
            g.DrawString(cnt.c_str(), -1, &f_pill, RectF(mx + mw - 120.0f, cy, 118.0f, 24.0f), &sf_r, &brDim);
            cy += 24.0f;

            g.DrawString(trunc_w(pl.name, 22).c_str(), -1, &f_hdr,
                         RectF(mx + 2.0f, cy, mw - 4.0f, 36.0f), &sf_l, &brW);
            cy += 42.0f;

            float abw = can_del ? (mw - 10.0f) * 0.62f : mw;
            float abh = 42.0f;
            if (st.focus == 0) draw_focus_grad_btn(g, mx, cy, abw, abh, 21.0f, vc::Pink(), vc::Coral());
            else fill_rrect_grad(g, vc::Pink(), vc::Coral(), mx, cy, abw, abh, 21.0f);
            g.DrawString(L"Play All", -1, &f_tab, RectF(mx, cy, abw, abh), &sf_c, &brW);

            if (can_del) {
                float dbx = mx + abw + 10.0f;
                float dbw = mw - abw - 10.0f;
                if (st.focus == 1) draw_focus_rrect(g, dbx, cy, dbw, abh, 21.0f, vc::DelBg());
                else {
                    fill_rrect(g, Color(255, 64, 24, 44), dbx, cy, dbw, abh, 21.0f);
                    draw_rrect(g, Color(160, 186, 46, 80), 1.3f, dbx, cy, dbw, abh, 21.0f);
                }
                g.DrawString(L"Delete", -1, &f_btn, RectF(dbx, cy, dbw, abh), &sf_c, &brW);
            }
            cy += abh + 12.0f;

            if (pl.tracks.empty()) {
                fill_rrect(g, vc::Card(), mx, cy + 8.0f, mw, 92.0f, 16.0f);
                g.DrawString(L"This playlist is empty.\nSearch any song and press TAB (+PL) to save it here.",
                             -1, &f_sub, RectF(mx + 18.0f, cy + 8.0f, mw - 36.0f, 92.0f), &sf_c, &brSub);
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
                    bool cur = is_track_playing(t.video_id);

                    if (focused) draw_focus_rrect(g, mx, ry, mw - 6.0f, row_h, 14.0f, vc::FocusBg(), true);
                    else {
                        fill_rrect(g, cur ? vc::CardAlt() : vc::Card(), mx, ry, mw - 6.0f, row_h, 14.0f);
                        if (cur) draw_rrect(g, Color(140, 44, 230, 245), 1.3f, mx, ry, mw - 6.0f, row_h, 14.0f);
                    }

                    float tx = mx + 14.0f;
                    if (cur) {
                        draw_eq_bars(g, tx, ry + 20.0f, 20.0f, actively_playing, eq_phase);
                        tx += 24.0f;
                    }
                    float right_w = focused ? 132.0f : 72.0f;
                    g.DrawString(trunc_w(t.title, focused ? 19 : 25).c_str(), -1, &f_row,
                                 RectF(tx, ry + 6.0f, (mx + mw - 6.0f - right_w) - tx, 27.0f),
                                 &sf_l, cur ? &brCyanBright : &brW);
                    std::string sub = t.artist + (focused && t.duration_seconds > 0 ? (" \xC2\xB7 " + wide_to_utf8(fmt_time_w(t.duration_seconds, true))) : "");
                    g.DrawString(trunc_w(sub, focused ? 24 : 30).c_str(), -1, &f_sub,
                                 RectF(tx, ry + 34.0f, (mx + mw - 6.0f - right_w) - tx, 22.0f), &sf_l, &brSub);

                    if (focused) {
                        RectF qrc(mx + mw - 126.0f, ry + 14.0f, 50.0f, 34.0f);
                        RectF drc(mx + mw - 70.0f,  ry + 14.0f, 54.0f, 34.0f);
                        fill_rrect(g, vc::PillCyanBg(), qrc.X, qrc.Y, qrc.Width, qrc.Height, 10.0f);
                        fill_rrect(g, vc::PillDimBg(),  drc.X, drc.Y, drc.Width, drc.Height, 10.0f);
                        g.DrawString(L"+Q",  -1, &f_pill, qrc, &sf_c, &brCyanBright);
                        g.DrawString(L"DEL", -1, &f_pill, drc, &sf_c, &brW);
                    } else if (t.duration_seconds > 0) {
                        g.DrawString(fmt_time_w(t.duration_seconds, true).c_str(), -1, &f_pill,
                                     RectF(mx + mw - 74.0f, ry, 58.0f, row_h), &sf_r, &brDim);
                    }
                }
                draw_scrollbar(g, W - 12.0f, cy, content_bottom - cy,
                               static_cast<int>(pl.tracks.size()), max_rows, st.scroll);
            }
        } else {
            // Playlists list
            const float nbh = 48.0f;
            if (st.typing_new_pl || st.focus == 0) {
                draw_focus_rrect(g, mx, cy, mw, nbh, 16.0f, vc::CardAlt());
            } else {
                fill_rrect(g, vc::CardAlt(), mx, cy, mw, nbh, 16.0f);
                draw_rrect(g, vc::Border(), 1.3f, mx, cy, mw, nbh, 16.0f);
            }
            if (st.typing_new_pl) {
                std::wstring disp = st.new_pl_text.empty()
                    ? L"New playlist name... (Enter)"
                    : (trunc_w(st.new_pl_text, 24) + L"|");
                g.DrawString(disp.c_str(), -1, &f_row, RectF(mx + 16.0f, cy, mw - 32.0f, nbh),
                             &sf_l, st.new_pl_text.empty() ? &brCyanBright : &brW);
            } else {
                g.DrawString(L"+ New Playlist", -1, &f_tab, RectF(mx, cy, mw, nbh), &sf_c, &brPinkSoft);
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

                if (focused) draw_focus_rrect(g, mx, ry, mw - 6.0f, row_h, 14.0f, vc::FocusBg(), true);
                else {
                    fill_rrect(g, vc::Card(), mx, ry, mw - 6.0f, row_h, 14.0f);
                    if (active_target) draw_rrect(g, Color(160, 255, 62, 157), 1.4f, mx, ry, mw - 6.0f, row_h, 14.0f);
                }

                g.DrawString(trunc_w(pl.name, 20).c_str(), -1, &f_row,
                             RectF(mx + 16.0f, ry + 8.0f, mw - 122.0f, 28.0f), &sf_l, focused ? &brCyanBright : &brW);
                std::wstring sub = std::to_wstring(pl.tracks.size()) + (pl.tracks.size() == 1 ? L" song" : L" songs")
                                 + (active_target ? L" \x00B7 Save Target" : L"");
                g.DrawString(sub.c_str(), -1, &f_sub,
                             RectF(mx + 16.0f, ry + 37.0f, mw - 122.0f, 23.0f), &sf_l, active_target ? &brPinkSoft : &brSub);

                RectF prc(mx + mw - 94.0f, ry + 17.0f, 78.0f, 34.0f);
                if (focused) {
                    fill_rrect_grad(g, vc::Pink(), vc::Coral(), prc.X, prc.Y, prc.Width, prc.Height, 12.0f);
                    g.DrawString(L"TAB \x25B6", -1, &f_pill, prc, &sf_c, &brW);
                } else {
                    fill_rrect(g, vc::PillDimBg(), prc.X, prc.Y, prc.Width, prc.Height, 12.0f);
                    g.DrawString(L"OPEN", -1, &f_pill, prc, &sf_c, &brSub);
                }
            }
            draw_scrollbar(g, W - 12.0f, cy, content_bottom - cy,
                           static_cast<int>(snap.playlists.size()), max_rows, st.scroll);
        }
    } else {
        // ---- Queue Tab ----
        if (snap.queue.empty()) {
            fill_rrect(g, vc::Card(), mx, cy + 14.0f, mw, 118.0f, 18.0f);
            draw_rrect(g, vc::BorderSub(), 1.3f, mx, cy + 14.0f, mw, 118.0f, 18.0f);
            g.DrawString(L"Your queue is empty", -1, &f_row, RectF(mx, cy + 32.0f, mw, 28.0f), &sf_c, &brW);
            g.DrawString(L"Search a song and press Enter to play\nor Q to add it up next.",
                         -1, &f_sub, RectF(mx + 20.0f, cy + 64.0f, mw - 40.0f, 52.0f), &sf_c, &brSub);
        } else {
            std::wstring qhdr = L"Up Next \x00B7 " + std::to_wstring(snap.queue.size()) +
                                (snap.queue.size() == 1 ? L" track" : L" tracks");
            g.DrawString(qhdr.c_str(), -1, &f_pill, RectF(mx + 4.0f, cy, mw - 8.0f, 24.0f), &sf_l, &brSub);
            cy += 28.0f;

            const float row_h = 62.0f;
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

                if (focused) draw_focus_rrect(g, mx, ry, mw - 6.0f, row_h, 14.0f, vc::FocusBg(), true);
                else {
                    fill_rrect(g, cur ? vc::CardAlt() : vc::Card(), mx, ry, mw - 6.0f, row_h, 14.0f);
                    if (cur) draw_rrect(g, Color(150, 44, 230, 245), 1.4f, mx, ry, mw - 6.0f, row_h, 14.0f);
                }

                float tx = mx + 14.0f;
                if (cur) {
                    draw_eq_bars(g, tx, ry + 20.0f, 20.0f, actively_playing, eq_phase);
                    tx += 24.0f;
                } else {
                    std::wstring num = std::to_wstring(idx + 1);
                    g.DrawString(num.c_str(), -1, &f_pill, RectF(mx + 8.0f, ry, 24.0f, row_h), &sf_c, &brDim);
                    tx = mx + 34.0f;
                }

                float right_w = focused ? 76.0f : 68.0f;
                g.DrawString(trunc_w(t.title, 22).c_str(), -1, &f_row,
                             RectF(tx, ry + 6.0f, (mx + mw - 6.0f - right_w) - tx, 27.0f),
                             &sf_l, cur ? &brCyanBright : &brW);
                g.DrawString(trunc_w(t.artist, 28).c_str(), -1, &f_sub,
                             RectF(tx, ry + 34.0f, (mx + mw - 6.0f - right_w) - tx, 22.0f), &sf_l, &brSub);

                if (focused) {
                    RectF drc(mx + mw - 70.0f, ry + 14.0f, 54.0f, 34.0f);
                    fill_rrect(g, vc::DelBg(), drc.X, drc.Y, drc.Width, drc.Height, 10.0f);
                    g.DrawString(L"DEL", -1, &f_pill, drc, &sf_c, &brW);
                } else if (t.duration_seconds > 0) {
                    g.DrawString(fmt_time_w(t.duration_seconds, true).c_str(), -1, &f_pill,
                                 RectF(mx + mw - 74.0f, ry, 58.0f, row_h), &sf_r, &brDim);
                }
            }
            draw_scrollbar(g, W - 12.0f, cy, content_bottom - cy,
                           static_cast<int>(snap.queue.size()), max_rows, st.scroll);
        }
    }

    // ---- Floating Toast Banner (right above Now Playing dock) ----
    if (st.toast_active(now)) {
        const float tw_pill = std::min(mw - 24.0f, std::max(190.0f, static_cast<float>(st.toast_text.size()) * 11.0f + 44.0f));
        const float th_pill = 34.0f;
        const float tx_pill = (W - tw_pill) * 0.5f;
        const float ty_pill = fy - th_pill - 8.0f;
        fill_rrect(g, Color(244, 24, 16, 48), tx_pill, ty_pill, tw_pill, th_pill, 17.0f);
        draw_rrect(g, st.toast_accent_pink ? vc::Pink() : vc::Cyan(), 1.8f, tx_pill, ty_pill, tw_pill, th_pill, 17.0f);
        g.DrawString(st.toast_text.c_str(), -1, &f_pill, RectF(tx_pill, ty_pill, tw_pill, th_pill), &sf_c, &brW);
    }

    // ---- High-Contrast Vice City Now Playing Dock ----
    fill_rrect(g, vc::DockBg(), mx, fy, mw, card_h, 20.0f);
    draw_rrect(g, show_no_hp ? vc::WarnBg() : vc::Border(), 1.8f, mx, fy, mw, card_h, 20.0f);

    const float fx = mx + 14.0f;
    const float fw = mw - 28.0f;
    float ny = fy + 11.0f;

    if (show_no_hp) {
        fill_rrect(g, vc::WarnCard(), fx - 2.0f, ny, fw + 4.0f, 26.0f, 9.0f);
        draw_rrect(g, vc::WarnBg(), 1.2f, fx - 2.0f, ny, fw + 4.0f, 26.0f, 9.0f);
        g.DrawString(L"Equip headphones or use car radio to listen",
                     -1, &f_key, RectF(fx, ny, fw, 26.0f), &sf_c, &brWarn);
        ny += 32.0f;
    }

    // Title + compact output mode pill + queue position
    float badge_w = 0.0f;
    if (snap.now.in_vehicle) {
        badge_w = 78.0f;
        fill_rrect(g, vc::Cyan(), fx + fw - badge_w, ny + 1.0f, badge_w, 24.0f, 12.0f);
        g.DrawString(L"IN CAR", -1, &f_key, RectF(fx + fw - badge_w, ny + 1.0f, badge_w, 24.0f), &sf_c, &brDark);
    } else if (snap.now.headphones_equipped) {
        badge_w = 114.0f;
        fill_rrect_grad(g, vc::Pink(), vc::Coral(), fx + fw - badge_w, ny + 1.0f, badge_w, 24.0f, 12.0f);
        g.DrawString(L"HEADPHONES", -1, &f_key, RectF(fx + fw - badge_w, ny + 1.0f, badge_w, 24.0f), &sf_c, &brW);
    } else {
        badge_w = 132.0f;
        fill_rrect(g, vc::WarnBg(), fx + fw - badge_w, ny + 1.0f, badge_w, 24.0f, 12.0f);
        g.DrawString(L"NO HEADPHONES", -1, &f_key, RectF(fx + fw - badge_w, ny + 1.0f, badge_w, 24.0f), &sf_c, &brW);
    }

    std::wstring np_title = snap.now.has_track ? trunc_w(snap.now.track.title, 20) : L"Nothing playing";
    std::wstring np_sub;
    SolidBrush* sub_br = &brSub;
    if (!snap.now.status_note.empty()) {
        np_sub = trunc_w(snap.now.status_note, 28);
        if (snap.now.loading) sub_br = &brCyanBright;
    } else if (snap.now.has_track) {
        np_sub = trunc_w(snap.now.track.artist, 28);
    } else {
        np_sub = show_no_hp ? L"Equip headphones or tune car radio" : L"Search a song or play a playlist";
    }

    g.DrawString(np_title.c_str(), -1, &f_row, RectF(fx, ny, fw - badge_w - 8.0f, 26.0f), &sf_l, &brW);
    g.DrawString(np_sub.c_str(),   -1, &f_sub, RectF(fx, ny + 26.0f, fw - 66.0f, 22.0f), &sf_l, sub_br);

    if (snap.now.queue_size > 0) {
        std::wstring qpos = std::to_wstring(snap.now.queue_pos + 1) + L"/" + std::to_wstring(snap.now.queue_size);
        g.DrawString(qpos.c_str(), -1, &f_pill, RectF(fx + fw - 64.0f, ny + 26.0f, 64.0f, 22.0f), &sf_r, &brPinkSoft);
    }

    // Vice Sunset -> Miami Cyan Progress Bar
    const float pby = ny + 58.0f;
    const float time_w = 54.0f;
    const float pbx = fx + time_w;
    const float pbw = fw - time_w * 2.0f;
    const float pbh = 7.0f;
    bool has_dur = snap.now.has_track && snap.now.duration_sec > 0.5;
    float ratio = has_dur ? static_cast<float>(std::clamp(snap.now.elapsed_sec / snap.now.duration_sec, 0.0, 1.0)) : 0.0f;
    g.DrawString(fmt_time_w(static_cast<int>(snap.now.elapsed_sec), snap.now.has_track).c_str(),
                 -1, &f_pill, RectF(fx, pby - 9.0f, time_w - 6.0f, 24.0f), &sf_l, &brSub);
    g.DrawString(fmt_time_w(static_cast<int>(snap.now.duration_sec), has_dur).c_str(),
                 -1, &f_pill, RectF(pbx + pbw + 6.0f, pby - 9.0f, time_w - 6.0f, 24.0f), &sf_r, &brSub);
    fill_rrect(g, Color(255, 48, 40, 78), pbx, pby, pbw, pbh, 3.5f);
    if (ratio > 0.005f) {
        float fill_w = std::max(7.0f, pbw * ratio);
        if (show_no_hp) {
            fill_rrect(g, vc::Amber(), pbx, pby, fill_w, pbh, 3.5f);
        } else {
            fill_rrect_grad(g, vc::Pink(), vc::Cyan(), pbx, pby, fill_w, pbh, 3.5f);
            g.FillEllipse(&brW, pbx + fill_w - 5.5f, pby - 2.0f, 11.0f, 11.0f);
        }
    }

    // Vector Transport Controls: Prev  [Play/Pause]  Next
    const float bty = pby + 18.0f;
    const float bth = 42.0f;
    const float mid = fx + fw * 0.5f;
    RectF prev_rc(mid - 114.0f, bty, 62.0f, bth);
    RectF pp_rc(mid - 38.0f, bty - 3.0f, 76.0f, bth + 6.0f);
    RectF next_rc(mid + 52.0f, bty, 62.0f, bth);

    fill_rrect(g, vc::CardAlt(), prev_rc.X, prev_rc.Y, prev_rc.Width, prev_rc.Height, 21.0f);
    fill_rrect(g, vc::CardAlt(), next_rc.X, next_rc.Y, next_rc.Width, next_rc.Height, 21.0f);
    if (show_no_hp) {
        fill_rrect(g, vc::CardAlt(), pp_rc.X, pp_rc.Y, pp_rc.Width, pp_rc.Height, 24.0f);
    } else {
        fill_rrect_grad(g, vc::Pink(), vc::Coral(), pp_rc.X, pp_rc.Y, pp_rc.Width, pp_rc.Height, 24.0f);
    }
    draw_prev_icon(g, prev_rc.X + prev_rc.Width * 0.5f, prev_rc.Y + prev_rc.Height * 0.5f, 18.0f, vc::White());
    draw_next_icon(g, next_rc.X + next_rc.Width * 0.5f, next_rc.Y + next_rc.Height * 0.5f, 18.0f, vc::White());
    if (actively_playing) {
        draw_pause_icon(g, pp_rc.X + pp_rc.Width * 0.5f, pp_rc.Y + pp_rc.Height * 0.5f, 20.0f, vc::White());
    } else {
        draw_play_icon(g, pp_rc.X + pp_rc.Width * 0.5f + 1.0f, pp_rc.Y + pp_rc.Height * 0.5f, 21.0f,
                       show_no_hp ? vc::Amber() : vc::White());
    }

    // Sleek Volume Row: [Speaker]  [====Miami Cyan slider====]  100%
    const float vy = bty + bth + 15.0f;
    draw_speaker_icon(g, fx + 2.0f, vy + 3.0f, 20.0f, snap.now.volume, vc::Cyan());
    RectF vbar(fx + 34.0f, vy + 9.0f, fw - 98.0f, 7.0f);
    fill_rrect(g, Color(255, 48, 40, 78), vbar.X, vbar.Y, vbar.Width, vbar.Height, 3.5f);
    float vnorm = std::clamp(snap.now.volume / 2.0f, 0.0f, 1.0f);
    if (vnorm > 0.005f) {
        fill_rrect_grad(g, vc::Cyan(), vc::CyanBright(), vbar.X, vbar.Y, std::max(7.0f, vbar.Width * vnorm), vbar.Height, 3.5f);
    }
    float kx = vbar.X + vbar.Width * vnorm - 6.5f;
    g.FillEllipse(&brW, kx, vbar.Y - 3.0f, 13.0f, 13.0f);

    std::wstring vpct = std::to_wstring(static_cast<int>(std::lround(snap.now.volume * 100.0f))) + L"%";
    g.DrawString(vpct.c_str(), -1, &f_pill, RectF(fx + fw - 58.0f, vy, 58.0f, 25.0f), &sf_r, &brW);

    // ---- Organized Structured Keybind Dock (y = 942 .. 1006) ----
    const float kb_y = 942.0f;
    const float kb_h = 62.0f;
    fill_rrect(g, vc::Card(), mx, kb_y, mw, kb_h, 14.0f);
    draw_rrect(g, vc::BorderSub(), 1.3f, mx, kb_y, mw, kb_h, 14.0f);

    if (st.typing_search || st.typing_new_pl) {
        const KeycapItem keys[] = {
            { L"TYPE",  L"Text" },
            { L"ENTER", L"Done" },
            { L"DEL",   L"Clear" },
            { L"ESC",   L"Cancel" },
        };
        draw_keycap_grid_row(g, f_key, sf_c, mx + 6.0f, mw - 12.0f, kb_y + 20.0f, keys, std::size(keys), true);
    } else {
        if (st.tab == 0 && st.focus == 0) {
            const KeycapItem row1[] = {
                { L"ENTER", L"Type" },
                { L"W/S",   L"Move" },
                { L"A/D",   L"Tabs" },
                { L"ESC",   L"Exit" },
            };
            draw_keycap_grid_row(g, f_key, sf_c, mx + 6.0f, mw - 12.0f, kb_y + 6.0f, row1, std::size(row1), true);
        } else if (st.tab == 2) {
            const KeycapItem row1[] = {
                { L"ENTER", L"Play" },
                { L"DEL",   L"Remove" },
                { L"A/D",   L"Tabs" },
                { L"ESC",   L"Exit" },
            };
            draw_keycap_grid_row(g, f_key, sf_c, mx + 6.0f, mw - 12.0f, kb_y + 6.0f, row1, std::size(row1), true);
        } else if (st.tab == 1 && st.open_playlist_idx < 0) {
            const KeycapItem row1[] = {
                { L"ENTER", L"Open" },
                { L"TAB",   L"Play" },
                { L"A/D",   L"Tabs" },
                { L"ESC",   L"Exit" },
            };
            draw_keycap_grid_row(g, f_key, sf_c, mx + 6.0f, mw - 12.0f, kb_y + 6.0f, row1, std::size(row1), true);
        } else if (st.tab == 1 && st.open_playlist_idx >= 0) {
            const KeycapItem row1[] = {
                { L"ENTER", L"Play" },
                { L"Q",     L"Queue" },
                { L"DEL",   L"Remove" },
                { L"ESC",   L"Back" },
            };
            draw_keycap_grid_row(g, f_key, sf_c, mx + 6.0f, mw - 12.0f, kb_y + 6.0f, row1, std::size(row1), true);
        } else {
            const KeycapItem row1[] = {
                { L"ENTER", L"Play" },
                { L"Q",     L"Queue" },
                { L"TAB",   L"Save" },
                { L"ESC",   L"Back" },
            };
            draw_keycap_grid_row(g, f_key, sf_c, mx + 6.0f, mw - 12.0f, kb_y + 6.0f, row1, std::size(row1), true);
        }

        // Clean hairline separating action controls & playback controls
        Pen kbDiv(Color(95, 96, 86, 148), 1.0f);
        g.DrawLine(&kbDiv, mx + 12.0f, kb_y + 31.0f, mx + mw - 12.0f, kb_y + 31.0f);

        const KeycapItem row2[] = {
            { L"SPACE", L"Pause" },
            { L"[ / ]", L"Skip" },
            { L"- / =", L"Volume" },
        };
        draw_keycap_grid_row(g, f_key, sf_c, mx + 6.0f, mw - 12.0f, kb_y + 35.0f, row2, std::size(row2), false);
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
                render_phone_screen(surf.mem_dc, gc, st, snap, now);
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
