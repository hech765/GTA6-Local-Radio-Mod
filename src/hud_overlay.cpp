#include "hud_overlay.hpp"

#include <objidl.h>
#include <gdiplus.h>
#include <psapi.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdio>

namespace lr {
namespace {

using namespace Gdiplus;

// ---- VISE in-frame UI bridge (vise_luau_ui_bridge_v1) ----
// When VISE is installed with enable_overlay=true, it passes its per-frame ImGui draw
// bridge to plugins exporting vise_luau_set_ui_bridge / vise_luau_dispatch_ui.
// We draw our frameless progress & volume bars right into the game frame (so Game Bar,
// ShadowPlay, and OBS Game Capture record them cleanly) and chain calls to any other
// loaded VISE plugins so nothing else breaks.
struct ViseUiBridge {
    uint32_t size;
    void* ctx;
    void* begin_window; void* end_window; void* text; void* button; void* checkbox;
    void* slider_float; void* slider_int; void* separator; void* same_line;
    void* push_color; void* pop_color;
    void(__cdecl* draw_rect)(void*, float, float, float, float, float, float, float, float, float);
    void(__cdecl* draw_text)(void*, float, float, const char*, float, float, float, float);
    void(__cdecl* draw_line)(void*, float, float, float, float, float, float, float, float, float);
    int(__cdecl* draw_image)(void*, const char*, float, float, float, float, float, float, float, float);
    uint32_t(__cdecl* load_font)(void*, const char*, float);
    void* push_font; void* pop_font;
    void(__cdecl* measure_text)(void*, const char*, uint32_t, float*, float*);
    void(__cdecl* draw_text_ex)(void*, float, float, const char*, float, float, float, float, uint32_t);
    uint32_t(__cdecl* create_canvas)(void*, uint32_t, uint32_t);
    int(__cdecl* update_canvas)(void*, uint32_t, const uint8_t*, size_t, uint32_t);
    int(__cdecl* draw_canvas)(void*, uint32_t, float, float, float, float, float, float, float, float);
    void(__cdecl* destroy_canvas)(void*, uint32_t);
    void(__cdecl* get_viewport_size)(void*, float*, float*);
};
using ViseSetBridgeFn = int(__cdecl*)(const ViseUiBridge*);
using ViseDispatchFn = int(__cdecl*)(int);

std::atomic<const ViseUiBridge*> g_vise_bridge{nullptr};
std::atomic<ULONGLONG> g_vise_last_draw_ms{0};
thread_local int g_vise_chain_depth = 0;

std::mutex g_vise_peers_mu;
ViseSetBridgeFn g_vise_peer_sets[8]{};
ViseDispatchFn g_vise_peer_disps[8]{};
int g_vise_peer_count = -1;

std::mutex g_vise_snap_mu;
HudSnapshot g_vise_snap{};
float g_vise_alpha = 0.0f;
uint64_t g_vise_last_toast_seq = 0;
ULONGLONG g_vise_toast_until_ms = 0;
ULONGLONG g_vise_last_tick_ms = 0;

int find_other_vise_plugins(ViseSetBridgeFn* sets, ViseDispatchFn* disps, int max_n) {
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&find_other_vise_plugins), &self);
    HMODULE mods[512]{};
    DWORD needed = 0;
    if (!EnumProcessModules(GetCurrentProcess(), mods, sizeof(mods), &needed)) return 0;
    int n = 0;
    size_t count = std::min<size_t>(needed / sizeof(HMODULE), std::size(mods));
    for (size_t i = 0; i < count && n < max_n; ++i) {
        if (mods[i] == self) continue;
        auto set_fn = reinterpret_cast<ViseSetBridgeFn>(GetProcAddress(mods[i], "vise_luau_set_ui_bridge"));
        auto disp_fn = reinterpret_cast<ViseDispatchFn>(GetProcAddress(mods[i], "vise_luau_dispatch_ui"));
        if (set_fn && disp_fn) {
            sets[n] = set_fn;
            disps[n] = disp_fn;
            ++n;
        }
    }
    return n;
}

// Enable Per-Monitor DPI Aware v2 ONLY on the HUD overlay thread so VODKA/LMB's own
// DPI context is untouched while our layered window renders 1:1 at native physical
// resolution (1440p / 1600p / 4K) instead of being bitmap-stretched by Windows DWM.
void enable_thread_hidpi() {
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    if (!u32) return;
    using SetDpiCtxFn = HANDLE(WINAPI*)(HANDLE);
    auto set_ctx = reinterpret_cast<SetDpiCtxFn>(GetProcAddress(u32, "SetThreadDpiAwarenessContext"));
    if (!set_ctx) return;
    // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 = (HANDLE)-4, fallback PER_MONITOR_AWARE = (HANDLE)-3
    if (!set_ctx(reinterpret_cast<HANDLE>(static_cast<intptr_t>(-4)))) {
        set_ctx(reinterpret_cast<HANDLE>(static_cast<intptr_t>(-3)));
    }
}

struct FindWinCtx {
    DWORD pid = 0;
    HWND best = nullptr;
    int64_t best_area = 0;
};

BOOL CALLBACK enum_game_win_proc(HWND hwnd, LPARAM lparam) {
    auto* ctx = reinterpret_cast<FindWinCtx*>(lparam);
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != ctx->pid) return TRUE;
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) return TRUE;
    LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if (ex & WS_EX_TOOLWINDOW) return TRUE;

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

bool is_valid_game_window(HWND hwnd, DWORD my_pid) {
    if (!hwnd || !IsWindowVisible(hwnd) || IsIconic(hwnd)) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != my_pid) return false;
    LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if (ex & WS_EX_TOOLWINDOW) return false;
    RECT rc{};
    if (!GetClientRect(hwnd, &rc)) return false;
    return (rc.right - rc.left) >= 320 && (rc.bottom - rc.top) >= 200;
}

HWND find_game_window(HWND& cached, DWORD my_pid) {
    HWND fg = GetForegroundWindow();
    if (is_valid_game_window(fg, my_pid)) {
        cached = fg;
        return fg;
    }
    if (cached && IsWindow(cached) && is_valid_game_window(cached, my_pid)) {
        return cached;
    }
    FindWinCtx ctx{};
    ctx.pid = my_pid;
    EnumWindows(enum_game_win_proc, reinterpret_cast<LPARAM>(&ctx));
    cached = ctx.best;
    return cached;
}

void add_rounded_rect(GraphicsPath& path, float x, float y, float w, float h, float r) {
    r = std::min(r, std::min(w, h) * 0.5f);
    if (r <= 0.5f) {
        path.AddRectangle(RectF(x, y, w, h));
        return;
    }
    float d = r * 2.0f;
    path.AddArc(x, y, d, d, 180.0f, 90.0f);
    path.AddArc(x + w - d, y, d, d, 270.0f, 90.0f);
    path.AddArc(x + w - d, y + h - d, d, d, 0.0f, 90.0f);
    path.AddArc(x, y + h - d, d, d, 90.0f, 90.0f);
    path.CloseFigure();
}

void fill_rounded_rect(Graphics& g, const Brush& br, float x, float y, float w, float h, float r) {
    GraphicsPath p;
    add_rounded_rect(p, x, y, w, h, r);
    g.FillPath(&br, &p);
}

void draw_rounded_rect(Graphics& g, const Pen& pen, float x, float y, float w, float h, float r) {
    GraphicsPath p;
    add_rounded_rect(p, x, y, w, h, r);
    g.DrawPath(&pen, &p);
}

// Draw crisp vector speaker icon with soft drop shadow (frameless Rockstar HUD style)
void draw_speaker_icon(Graphics& g, float x, float y, float size, float vol, BYTE alpha) {
    auto draw_pass = [&](float ox, float oy, Color body_col, Color x_col) {
        SolidBrush br(body_col);
        PointF poly[6] = {
            PointF(x + ox + size * 0.08f, y + oy + size * 0.34f),
            PointF(x + ox + size * 0.28f, y + oy + size * 0.34f),
            PointF(x + ox + size * 0.52f, y + oy + size * 0.14f),
            PointF(x + ox + size * 0.52f, y + oy + size * 0.86f),
            PointF(x + ox + size * 0.28f, y + oy + size * 0.66f),
            PointF(x + ox + size * 0.08f, y + oy + size * 0.66f),
        };
        g.FillPolygon(&br, poly, 6);

        float stroke = std::max(1.3f, size * 0.095f);
        if (vol <= 0.005f) {
            Pen xpen(x_col, stroke);
            xpen.SetStartCap(LineCapRound);
            xpen.SetEndCap(LineCapRound);
            g.DrawLine(&xpen, x + ox + size * 0.64f, y + oy + size * 0.32f, x + ox + size * 0.94f, y + oy + size * 0.68f);
            g.DrawLine(&xpen, x + ox + size * 0.94f, y + oy + size * 0.32f, x + ox + size * 0.64f, y + oy + size * 0.68f);
        } else {
            Pen wpen(body_col, stroke);
            wpen.SetStartCap(LineCapRound);
            wpen.SetEndCap(LineCapRound);
            g.DrawArc(&wpen, x + ox + size * 0.42f, y + oy + size * 0.28f, size * 0.34f, size * 0.44f, -48.0f, 96.0f);
            if (vol >= 0.45f) {
                g.DrawArc(&wpen, x + ox + size * 0.48f, y + oy + size * 0.14f, size * 0.48f, size * 0.72f, -48.0f, 96.0f);
            }
        }
    };

    // Soft dark drop shadow for legibility over bright skies
    draw_pass(1.0f, 1.4f, Color(static_cast<BYTE>(alpha * 0.58f), 0, 0, 0),
                          Color(static_cast<BYTE>(alpha * 0.58f), 0, 0, 0));
    Color fg = (vol <= 0.005f) ? Color(alpha, 195, 198, 206) : Color(alpha, 250, 250, 252);
    draw_pass(0.0f, 0.0f, fg, Color(alpha, 245, 110, 118));
}

// Helper: draw crisp white text with GTA-style dark drop shadow (frameless)
void draw_shadow_text(Graphics& g, const std::wstring& txt, const Font& font,
                      const RectF& rect, const StringFormat& sf, Color fg) {
    SolidBrush sh1(Color(150, 0, 0, 0));
    SolidBrush sh2(Color(75, 0, 0, 0));
    g.DrawString(txt.c_str(), static_cast<INT>(txt.size()), &font,
                 RectF(rect.X + 1.0f, rect.Y + 1.5f, rect.Width, rect.Height), &sf, &sh1);
    g.DrawString(txt.c_str(), static_cast<INT>(txt.size()), &font,
                 RectF(rect.X, rect.Y + 1.0f, rect.Width, rect.Height), &sf, &sh2);
    SolidBrush br(fg);
    g.DrawString(txt.c_str(), static_cast<INT>(txt.size()), &font, rect, &sf, &br);
}

// Compute sanitized progress values shared by rendering and dirty-tracking
struct TrackProgressState {
    bool visible = false;
    bool has_duration = false;
    int elapsed_sec = 0;
    int duration_sec = -1;
    float ratio = 0.0f;
};

constexpr float kProgBarBaseW = 196.0f;

TrackProgressState compute_track_progress(const HudSnapshot& s) {
    TrackProgressState st{};
    st.visible = s.wheel_open && s.has_track && !s.radio_off;
    if (!st.visible) return st;

    st.has_duration = std::isfinite(s.duration_sec) && (s.duration_sec > 0.5);
    double dur = st.has_duration ? std::min(s.duration_sec, 359999.0) : 0.0;
    double el  = (std::isfinite(s.elapsed_sec) && s.elapsed_sec > 0.0)
                     ? std::min(s.elapsed_sec, 359999.0)
                     : 0.0;
    if (st.has_duration) {
        el = std::min(el, dur);
        st.duration_sec = static_cast<int>(std::floor(dur));
        st.ratio = static_cast<float>(std::clamp(el / dur, 0.0, 1.0));
    }
    st.elapsed_sec = static_cast<int>(std::floor(el));
    return st;
}

std::wstring format_time_label(int total_sec, bool valid) {
    if (!valid || total_sec < 0) return L"--:--";
    int hrs  = total_sec / 3600;
    int mins = (total_sec % 3600) / 60;
    int secs = total_sec % 60;
    wchar_t buf[24];
    if (hrs > 0) {
        swprintf(buf, 24, L"%d:%02d:%02d", hrs, mins, secs);
    } else {
        swprintf(buf, 24, L"%d:%02d", mins, secs);
    }
    return std::wstring(buf);
}

// Draw tiny crisp vector pause bars (||) with soft drop shadow
void draw_pause_icon(Graphics& g, float x, float y, float w, float h, Color fg) {
    float bar_w = std::max(2.0f, w * 0.34f);
    float gap_w = std::max(1.8f, w - bar_w * 2.0f);
    float x2 = x + bar_w + gap_w;
    float r = std::max(0.8f, bar_w * 0.3f);

    SolidBrush sh(Color(155, 0, 0, 0));
    fill_rounded_rect(g, sh, x + 1.0f,  y + 1.3f, bar_w, h, r);
    fill_rounded_rect(g, sh, x2 + 1.0f, y + 1.3f, bar_w, h, r);

    SolidBrush br(fg);
    fill_rounded_rect(g, br, x,  y, bar_w, h, r);
    fill_rounded_rect(g, br, x2, y, bar_w, h, r);
}

// Draw a GTA-style button prompt: crisp white rounded keycap (keyboard) or circular Xbox badge (gamepad)
float measure_prompt_width(Graphics& g, const Font& font, const std::wstring& label, bool gamepad, float h) {
    if (gamepad) {
        return (label.size() <= 1) ? h : std::max(h * 1.15f, h * 0.95f + label.size() * h * 0.26f);
    }
    RectF bb{};
    g.MeasureString(label.c_str(), static_cast<INT>(label.size()), &font, PointF(0, 0),
                    StringFormat::GenericTypographic(), &bb);
    return std::max(h * 1.05f, bb.Width + h * 0.68f);
}

void draw_prompt_badge(Graphics& g, const Font& font, const std::wstring& label,
                       bool gamepad, float x, float y, float w, float h, BYTE alpha) {
    StringFormat sf(StringFormat::GenericTypographic());
    sf.SetAlignment(StringAlignmentCenter);
    sf.SetLineAlignment(StringAlignmentCenter);

    if (gamepad) {
        // Xbox-styled circular button with authentic subtle face color accent
        Color bg(alpha, 238, 240, 246);
        Color fg(alpha, 18, 18, 26);
        if (label == L"B")      { bg = Color(alpha, 232, 72, 78);   fg = Color(alpha, 255, 255, 255); }
        else if (label == L"X") { bg = Color(alpha, 58, 152, 240);  fg = Color(alpha, 255, 255, 255); }
        else if (label == L"Y") { bg = Color(alpha, 242, 186, 46);  fg = Color(alpha, 20, 18, 24); }
        else if (label == L"A") { bg = Color(alpha, 72, 204, 108);  fg = Color(alpha, 18, 22, 20); }
        else                    { bg = Color(alpha, 46, 46, 62);    fg = Color(alpha, 240, 242, 248); }

        float rad = h * 0.5f;
        SolidBrush br(bg);
        fill_rounded_rect(g, br, x, y, w, h, rad);
        Pen rim(Color(static_cast<BYTE>(alpha * 0.45f), 255, 255, 255), std::max(1.0f, h * 0.06f));
        draw_rounded_rect(g, rim, x + 0.5f, y + 0.5f, w - 1.0f, h - 1.0f, rad);

        SolidBrush tbr(fg);
        g.DrawString(label.c_str(), static_cast<INT>(label.size()), &font, RectF(x, y + 0.5f, w, h), &sf, &tbr);
    } else {
        // Crisp GTA VI PC solid-white keycap (matches [Tab], [Q], [Shift] on the radio wheel)
        float rad = std::max(3.0f, h * 0.18f);
        SolidBrush shadow(Color(static_cast<BYTE>(alpha * 0.52f), 0, 0, 0));
        fill_rounded_rect(g, shadow, x + 0.8f, y + 1.5f, w, h, rad);

        SolidBrush cap(Color(alpha, 252, 252, 254));
        fill_rounded_rect(g, cap, x, y, w, h, rad);

        SolidBrush tbr(Color(alpha, 16, 16, 20));
        g.DrawString(label.c_str(), static_cast<INT>(label.size()), &font, RectF(x, y + 0.5f, w, h), &sf, &tbr);
    }
}

struct RenderSurface {
    HDC mem_dc = nullptr;
    HBITMAP bmp = nullptr;
    HBITMAP old_bmp = nullptr;
    void* bits = nullptr;
    int width = 0;
    int height = 0;

    void release() {
        if (mem_dc && old_bmp) SelectObject(mem_dc, old_bmp);
        if (bmp) DeleteObject(bmp);
        if (mem_dc) DeleteDC(mem_dc);
        mem_dc = nullptr; bmp = nullptr; old_bmp = nullptr; bits = nullptr;
        width = height = 0;
    }

    bool ensure(int w, int h) {
        if (w <= 0 || h <= 0) return false;
        if (w == width && h == height && mem_dc && bmp) return true;
        release();
        HDC screen = GetDC(nullptr);
        mem_dc = CreateCompatibleDC(screen);
        ReleaseDC(nullptr, screen);
        if (!mem_dc) return false;

        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = w;
        bmi.bmiHeader.biHeight = -h; // top-down 32-bit BGRA
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        bmp = CreateDIBSection(mem_dc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!bmp) { release(); return false; }
        old_bmp = static_cast<HBITMAP>(SelectObject(mem_dc, bmp));
        width = w;
        height = h;
        return true;
    }

    ~RenderSurface() { release(); }
};

void render_hud(HWND hwnd, RenderSurface& surf, const HudSnapshot& s,
                float alpha_f, const RECT& game_screen_rc) {
    const int gw = game_screen_rc.right - game_screen_rc.left;
    const int gh = game_screen_rc.bottom - game_screen_rc.top;
    if (gw < 320 || gh < 200) return;

    const TrackProgressState prog = compute_track_progress(s);
    const float sc = std::clamp(static_cast<float>(gh) / 1080.0f, 0.72f, 2.25f);
    const int card_w = static_cast<int>(std::lround(360.0f * sc));
    const int card_h = static_cast<int>(std::lround((prog.visible ? 54.0f : 34.0f) * sc));
    if (!surf.ensure(card_w, card_h)) return;

    std::memset(surf.bits, 0, static_cast<size_t>(card_w) * static_cast<size_t>(card_h) * 4);

    // Render directly into the DIB's premultiplied PARGB pixel buffer for crisp anti-aliased alpha
    Bitmap canvas(card_w, card_h, card_w * 4, PixelFormat32bppPARGB, static_cast<BYTE*>(surf.bits));
    Graphics g(&canvas);
    g.SetSmoothingMode(SmoothingModeAntiAlias);
    g.SetTextRenderingHint(TextRenderingHintAntiAlias);
    g.SetPixelOffsetMode(PixelOffsetModeHighQuality);

    // Bahnschrift matches GTA VI's crisp condensed uppercase radio wheel typography
    FontFamily fam_cond(L"Bahnschrift");
    FontFamily fam_ui(L"Segoe UI");
    const FontFamily& fam = (fam_cond.GetLastStatus() == Ok) ? fam_cond : fam_ui;

    Font f_time(&fam, 12.5f * sc, FontStyleBold, UnitPixel);
    Font f_pct(&fam, 14.0f * sc, FontStyleBold, UnitPixel);
    Font f_key(&fam, 11.5f * sc, FontStyleBold, UnitPixel);

    const float W = static_cast<float>(card_w);
    StringFormat sf_left(StringFormat::GenericTypographic());
    sf_left.SetAlignment(StringAlignmentNear);
    sf_left.SetLineAlignment(StringAlignmentCenter);
    sf_left.SetFormatFlags(StringFormatFlagsNoWrap);

    StringFormat sf_right(StringFormat::GenericTypographic());
    sf_right.SetAlignment(StringAlignmentFar);
    sf_right.SetLineAlignment(StringAlignmentCenter);
    sf_right.SetFormatFlags(StringFormatFlagsNoWrap);

    // Frameless Song Progress Bar right above volume bar when radio wheel is open on a playing/paused track:
    //   [||] M:SS  ━━━━━━━━│────────  M:SS
    if (prog.visible) {
        const float prog_y = 4.0f * sc;
        const float prog_row_h = 18.0f * sc;
        const float prog_bar_w = kProgBarBaseW * sc;
        const float prog_x = (W - prog_bar_w) * 0.5f;
        const float prog_gap = 9.0f * sc;
        const float time_box_w = std::max(36.0f * sc, prog_x - prog_gap - 2.0f * sc);

        std::wstring el_str  = format_time_label(prog.elapsed_sec, true);
        std::wstring dur_str = format_time_label(prog.duration_sec, prog.has_duration);

        Color el_col = s.paused ? Color(196, 222, 218, 226) : Color(248, 252, 252, 255);
        Color dur_col = s.paused
                            ? Color(165, 206, 206, 214)
                            : (prog.has_duration ? Color(218, 234, 236, 242) : Color(170, 210, 212, 220));

        draw_shadow_text(g, el_str, f_time, RectF(prog_x - prog_gap - time_box_w, prog_y, time_box_w, prog_row_h),
                         sf_right, el_col);

        if (s.paused) {
            RectF ebb{};
            g.MeasureString(el_str.c_str(), static_cast<INT>(el_str.size()), &f_time, PointF(0, 0), &sf_left, &ebb);
            float pause_w = 7.5f * sc;
            float pause_h = 9.5f * sc;
            float pause_x = std::max(3.0f * sc, (prog_x - prog_gap) - ebb.Width - 6.0f * sc - pause_w);
            float pause_y = prog_y + (prog_row_h - pause_h) * 0.5f;
            draw_pause_icon(g, pause_x, pause_y, pause_w, pause_h, Color(242, 255, 226, 236));
        }

        // Sleek thin track with subtle dark outline/shadow for legibility over bright skies
        float ptr_h = std::max(3.0f, 3.5f * sc);
        float ptr_y = prog_y + (prog_row_h - ptr_h) * 0.5f;
        float ptr_r = ptr_h * 0.5f;

        SolidBrush ptr_sh(Color(125, 0, 0, 0));
        fill_rounded_rect(g, ptr_sh, prog_x - 1.0f, ptr_y - 1.0f, prog_bar_w + 2.0f, ptr_h + 2.2f, ptr_r + 1.0f);

        SolidBrush ptr_bg(Color(s.paused ? 64 : 84, 255, 255, 255));
        fill_rounded_rect(g, ptr_bg, prog_x, ptr_y, prog_bar_w, ptr_h, ptr_r);

        if (prog.has_duration) {
            float pfill_w = prog_bar_w * prog.ratio;
            if (pfill_w >= 1.0f) {
                if (s.paused) {
                    SolidBrush pfill_br(Color(156, 214, 206, 214));
                    fill_rounded_rect(g, pfill_br, prog_x, ptr_y, pfill_w, ptr_h, ptr_r);
                } else {
                    LinearGradientBrush pfill_br(
                        PointF(prog_x, ptr_y),
                        PointF(prog_x + prog_bar_w, ptr_y),
                        Color(248, 255, 252, 253),
                        Color(250, 255, 222, 236));
                    fill_rounded_rect(g, pfill_br, prog_x, ptr_y, pfill_w, ptr_h, ptr_r);
                }
            }

            // Small vertical playhead tick
            float ptick_w = std::max(2.5f, 2.5f * sc);
            float ptick_h = ptr_h + 5.0f * sc;
            float ptick_x = std::clamp(prog_x + pfill_w - ptick_w * 0.5f, prog_x, prog_x + prog_bar_w - ptick_w);
            float ptick_y = ptr_y - (ptick_h - ptr_h) * 0.5f;
            SolidBrush ptick_sh(Color(160, 0, 0, 0));
            g.FillRectangle(&ptick_sh, ptick_x - 1.0f, ptick_y - 1.0f, ptick_w + 2.0f, ptick_h + 2.2f);
            SolidBrush ptick_br(s.paused ? Color(196, 228, 222, 230) : Color(255, 255, 255, 255));
            g.FillRectangle(&ptick_br, ptick_x, ptick_y, ptick_w, ptick_h);
        }

        draw_shadow_text(g, dur_str, f_time, RectF(prog_x + prog_bar_w + prog_gap, prog_y, time_box_w, prog_row_h),
                         sf_left, dur_col);
    }

    // Single frameless volume bar — identical visual style to Rockstar's [Tab] ───█─── [Q] bar above
    // Centered horizontally: [Speaker] [-] [━━━━━━━│──────] [+] 100%
    const float vol_y = prog.visible ? (26.0f * sc) : (6.0f * sc);
    const float btn_h = 20.0f * sc;
    const float icon_sz = 16.0f * sc;
    const float bar_w = 144.0f * sc;
    const float gap = 8.0f * sc;

    std::wstring vdown_lbl = s.using_gamepad ? L"LS" : utf8_to_wide(s.key_vol_down.empty() ? "-" : s.key_vol_down);
    std::wstring vup_lbl   = s.using_gamepad ? L"Y"  : utf8_to_wide(s.key_vol_up.empty() ? "+" : s.key_vol_up);
    float vdown_w = measure_prompt_width(g, f_key, vdown_lbl, s.using_gamepad, btn_h);
    float vup_w   = measure_prompt_width(g, f_key, vup_lbl, s.using_gamepad, btn_h);

    int vol_pct = static_cast<int>(std::lround(std::clamp(s.volume, 0.0f, 2.0f) * 100.0f));
    wchar_t pct_buf[16];
    swprintf(pct_buf, 16, L"%d%%", vol_pct);
    std::wstring pct_str(pct_buf);
    RectF pbb{};
    g.MeasureString(pct_str.c_str(), static_cast<INT>(pct_str.size()), &f_pct, PointF(0, 0), &sf_left, &pbb);
    float pct_w = std::max(34.0f * sc, pbb.Width + 4.0f);

    float row1_w = icon_sz + gap + vdown_w + gap + bar_w + gap + vup_w + gap + pct_w;
    float x = (W - row1_w) * 0.5f;

    draw_speaker_icon(g, x, vol_y + (btn_h - icon_sz) * 0.5f, icon_sz, s.volume, 250);
    x += icon_sz + gap;

    draw_prompt_badge(g, f_key, vdown_lbl, s.using_gamepad, x, vol_y, vdown_w, btn_h, 252);
    x += vdown_w + gap;

    // Thin monochrome slider matching GTA VI's native [Tab] ───█─── [Q] track
    float tr_h = std::max(4.0f, 4.5f * sc);
    float tr_y = vol_y + (btn_h - tr_h) * 0.5f;

    SolidBrush tr_sh(Color(115, 0, 0, 0));
    g.FillRectangle(&tr_sh, x - 1.0f, tr_y - 1.0f, bar_w + 2.0f, tr_h + 2.5f);
    SolidBrush tr_bg(Color(88, 255, 255, 255));
    g.FillRectangle(&tr_bg, x, tr_y, bar_w, tr_h);

    float norm = std::clamp(s.volume / 2.0f, 0.0f, 1.0f);
    float fill_w = bar_w * norm;
    if (fill_w > 1.0f) {
        SolidBrush fill_br(Color(248, 252, 252, 255));
        g.FillRectangle(&fill_br, x, tr_y, fill_w, tr_h);
    }

    // Subtle 100% center reference tick
    float mid_x = x + bar_w * 0.5f;
    Pen tick_pen(Color(135, 255, 255, 255), std::max(1.0f, 1.1f * sc));
    g.DrawLine(&tick_pen, mid_x, tr_y - 2.5f * sc, mid_x, tr_y + tr_h + 2.5f * sc);

    // Crisp white indicator notch
    float knob_w = std::max(3.5f, 4.0f * sc);
    float knob_h = tr_h + 6.0f * sc;
    float knob_x = std::clamp(x + fill_w - knob_w * 0.5f, x - 1.0f, x + bar_w - knob_w + 1.0f);
    float knob_y = tr_y - 3.0f * sc;
    SolidBrush knob_sh(Color(165, 0, 0, 0));
    g.FillRectangle(&knob_sh, knob_x - 1.0f, knob_y - 1.0f, knob_w + 2.0f, knob_h + 2.5f);
    SolidBrush knob_br(Color(255, 255, 255, 255));
    g.FillRectangle(&knob_br, knob_x, knob_y, knob_w, knob_h);

    x += bar_w + gap;
    draw_prompt_badge(g, f_key, vup_lbl, s.using_gamepad, x, vol_y, vup_w, btn_h, 252);
    x += vup_w + gap;

    Color pct_col = (vol_pct == 0) ? Color(220, 200, 204, 212) : Color(252, 252, 252, 255);
    draw_shadow_text(g, pct_str, f_pct, RectF(x, vol_y, pct_w, btn_h), sf_left, pct_col);

    // Center horizontally directly underneath GTA VI's radio wheel (station name + song title/artist)
    float hx = std::clamp(s.hud_x, 0.10f, 0.90f);
    float hy = std::clamp(s.hud_y, 0.05f, 0.90f);
    int dst_x = game_screen_rc.left + static_cast<int>(std::lround(gw * hx)) - card_w / 2;
    int dst_y = game_screen_rc.top  + static_cast<int>(std::lround(gh * hy));
    dst_x = std::clamp(dst_x, static_cast<int>(game_screen_rc.left), static_cast<int>(game_screen_rc.right) - card_w);
    dst_y = std::clamp(dst_y, static_cast<int>(game_screen_rc.top),  static_cast<int>(game_screen_rc.bottom) - card_h);
    POINT dst_pt = { dst_x, dst_y };
    SIZE dst_sz = { card_w, card_h };
    POINT src_pt = { 0, 0 };

    BLENDFUNCTION bf{};
    bf.BlendOp = AC_SRC_OVER;
    bf.BlendFlags = 0;
    bf.SourceConstantAlpha = static_cast<BYTE>(std::clamp(static_cast<int>(std::lround(alpha_f * 255.0f)), 0, 255));
    bf.AlphaFormat = AC_SRC_ALPHA;

    UpdateLayeredWindow(hwnd, nullptr, &dst_pt, &dst_sz, surf.mem_dc, &src_pt, 0, &bf, ULW_ALPHA);
}

LRESULT CALLBACK overlay_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCHITTEST) return HTTRANSPARENT;
    if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    return DefWindowProcW(hwnd, msg, wp, lp);
}

std::string format_time_utf8(int total_sec, bool valid) {
    if (!valid || total_sec < 0) return "--:--";
    int hrs  = total_sec / 3600;
    int mins = (total_sec % 3600) / 60;
    int secs = total_sec % 60;
    char buf[24];
    if (hrs > 0) std::snprintf(buf, sizeof(buf), "%d:%02d:%02d", hrs, mins, secs);
    else         std::snprintf(buf, sizeof(buf), "%d:%02d", mins, secs);
    return std::string(buf);
}

bool draw_via_vise_bridge(const ViseUiBridge* b) {
    if (!b || !b->draw_rect || !b->draw_text || !b->draw_line) return false;

    HudSnapshot s;
    {
        std::lock_guard<std::mutex> lk(g_vise_snap_mu);
        s = g_vise_snap;
    }

    ULONGLONG now = GetTickCount64();
    if (g_vise_last_tick_ms == 0) g_vise_last_tick_ms = now;
    float dt = std::clamp(static_cast<float>(now - g_vise_last_tick_ms) / 1000.0f, 0.001f, 0.1f);
    g_vise_last_tick_ms = now;

    if (s.toast_seq != g_vise_last_toast_seq) {
        g_vise_last_toast_seq = s.toast_seq;
        if (s.enabled && s.custom_active) {
            g_vise_toast_until_ms = now + 2200;
        }
    }

    bool toast_active = (now < g_vise_toast_until_ms) && s.custom_active;
    bool want_visible = s.enabled && (s.wheel_open || toast_active);
    float target_alpha = want_visible ? 1.0f : 0.0f;
    if (g_vise_alpha < target_alpha) {
        g_vise_alpha = std::min(target_alpha, g_vise_alpha + dt / 0.13f);
    } else if (g_vise_alpha > target_alpha) {
        g_vise_alpha = std::max(target_alpha, g_vise_alpha - dt / 0.18f);
    }
    if (g_vise_alpha <= 0.005f) return true;

    float vw = 0.0f, vh = 0.0f;
    if (b->size >= offsetof(ViseUiBridge, get_viewport_size) + sizeof(b->get_viewport_size) && b->get_viewport_size) {
        b->get_viewport_size(b->ctx, &vw, &vh);
    }
    if (vw < 320.0f || vh < 200.0f) {
        static HWND s_vise_game_hwnd = nullptr;
        HWND game_hwnd = find_game_window(s_vise_game_hwnd, GetCurrentProcessId());
        if (!game_hwnd) return false;
        RECT rc{};
        if (!GetClientRect(game_hwnd, &rc)) return false;
        vw = static_cast<float>(rc.right - rc.left);
        vh = static_cast<float>(rc.bottom - rc.top);
    }
    if (vw < 320.0f || vh < 200.0f) return false;

    const float a = g_vise_alpha;
    const float sc = std::clamp(vh / 1080.0f, 0.72f, 2.25f);
    const TrackProgressState prog = compute_track_progress(s);
    const float cx = vw * std::clamp(s.hud_x, 0.10f, 0.90f);
    const float top_y = vh * std::clamp(s.hud_y, 0.05f, 0.90f);

    auto measure_txt = [&](const std::string& t, float& tw, float& th) {
        if (b->size >= offsetof(ViseUiBridge, measure_text) + sizeof(b->measure_text) && b->measure_text) {
            b->measure_text(b->ctx, t.c_str(), 0, &tw, &th);
            if (tw > 0.0f && th > 0.0f) return;
        }
        tw = static_cast<float>(t.size()) * 7.2f * sc;
        th = 14.0f * sc;
    };
    auto shadow_txt = [&](float x, float y, const std::string& t, float r, float g, float bl, float al) {
        b->draw_text(b->ctx, x + 1.0f, y + 1.4f, t.c_str(), 0.0f, 0.0f, 0.0f, 0.62f * al);
        b->draw_text(b->ctx, x, y, t.c_str(), r, g, bl, al);
    };

    if (prog.visible) {
        const float bar_w = kProgBarBaseW * sc;
        const float bar_h = std::max(3.0f, 3.5f * sc);
        const float bar_x = cx - bar_w * 0.5f;
        const float row_y = top_y + 4.0f * sc;
        const float bar_y = row_y + 7.0f * sc;
        const float gap = 9.0f * sc;

        std::string el = format_time_utf8(prog.elapsed_sec, true);
        if (s.paused) el = "|| " + el;
        std::string dur = format_time_utf8(prog.duration_sec, prog.has_duration);
        float el_w = 0.0f, el_h = 0.0f, dur_w = 0.0f, dur_h = 0.0f;
        measure_txt(el, el_w, el_h);
        measure_txt(dur, dur_w, dur_h);

        shadow_txt(bar_x - gap - el_w, bar_y - el_h * 0.5f + bar_h * 0.5f, el,
                   s.paused ? 0.85f : 0.99f, s.paused ? 0.85f : 0.99f, 1.0f, a);
        shadow_txt(bar_x + bar_w + gap, bar_y - dur_h * 0.5f + bar_h * 0.5f, dur,
                   0.88f, 0.90f, 0.94f, a * (prog.has_duration ? 0.88f : 0.65f));

        b->draw_rect(b->ctx, bar_x - 1.0f, bar_y - 1.0f, bar_w + 2.0f, bar_h + 2.0f,
                     0.0f, 0.0f, 0.0f, 0.48f * a, bar_h * 0.5f + 1.0f);
        b->draw_rect(b->ctx, bar_x, bar_y, bar_w, bar_h,
                     1.0f, 1.0f, 1.0f, (s.paused ? 0.25f : 0.34f) * a, bar_h * 0.5f);
        if (prog.has_duration) {
            float fw = bar_w * prog.ratio;
            if (fw >= 1.0f) {
                b->draw_rect(b->ctx, bar_x, bar_y, fw, bar_h,
                             s.paused ? 0.82f : 1.0f, s.paused ? 0.80f : 0.93f, s.paused ? 0.84f : 0.96f,
                             (s.paused ? 0.68f : 0.97f) * a, bar_h * 0.5f);
            }
            float tick_w = std::max(2.5f, 2.5f * sc);
            float tick_h = bar_h + 5.0f * sc;
            float tick_x = std::clamp(bar_x + fw - tick_w * 0.5f, bar_x, bar_x + bar_w - tick_w);
            float tick_y = bar_y - (tick_h - bar_h) * 0.5f;
            b->draw_rect(b->ctx, tick_x - 1.0f, tick_y - 1.0f, tick_w + 2.0f, tick_h + 2.0f,
                         0.0f, 0.0f, 0.0f, 0.55f * a, 0.0f);
            b->draw_rect(b->ctx, tick_x, tick_y, tick_w, tick_h, 1.0f, 1.0f, 1.0f, a, 0.0f);
        }
    }

    // Frameless volume row right below the progress bar (or at top_y for driving toast)
    const float vol_y = top_y + (prog.visible ? 28.0f * sc : 6.0f * sc);
    const float vbar_w = 144.0f * sc;
    const float vbar_h = std::max(4.0f, 4.5f * sc);
    const float vgap = 9.0f * sc;
    const float vbar_x = cx - vbar_w * 0.5f;
    const float vbar_y = vol_y + 7.0f * sc;

    std::string left_lbl = s.using_gamepad ? "[LS]" : ("[" + (s.key_vol_down.empty() ? "-" : s.key_vol_down) + "]");
    std::string right_lbl = s.using_gamepad ? "[Y]" : ("[" + (s.key_vol_up.empty() ? "+" : s.key_vol_up) + "]");
    int vol_pct = static_cast<int>(std::lround(std::clamp(s.volume, 0.0f, 2.0f) * 100.0f));
    std::string pct_lbl = std::to_string(vol_pct) + "%";
    std::string right_full = right_lbl + "  " + pct_lbl;

    float lw = 0.0f, lh = 0.0f, rw = 0.0f, rh = 0.0f;
    measure_txt(left_lbl, lw, lh);
    measure_txt(right_full, rw, rh);

    shadow_txt(vbar_x - vgap - lw, vbar_y - lh * 0.5f + vbar_h * 0.5f, left_lbl, 0.98f, 0.98f, 1.0f, a);
    shadow_txt(vbar_x + vbar_w + vgap, vbar_y - rh * 0.5f + vbar_h * 0.5f, right_full, 0.98f, 0.98f, 1.0f, a);

    b->draw_rect(b->ctx, vbar_x - 1.0f, vbar_y - 1.0f, vbar_w + 2.0f, vbar_h + 2.0f,
                 0.0f, 0.0f, 0.0f, 0.45f * a, 0.0f);
    b->draw_rect(b->ctx, vbar_x, vbar_y, vbar_w, vbar_h, 1.0f, 1.0f, 1.0f, 0.34f * a, 0.0f);

    float vnorm = std::clamp(s.volume / 2.0f, 0.0f, 1.0f);
    float vfw = vbar_w * vnorm;
    if (vfw >= 1.0f) {
        b->draw_rect(b->ctx, vbar_x, vbar_y, vfw, vbar_h, 0.99f, 0.99f, 1.0f, 0.97f * a, 0.0f);
    }
    float mid_x = vbar_x + vbar_w * 0.5f;
    b->draw_line(b->ctx, mid_x, vbar_y - 2.5f * sc, mid_x, vbar_y + vbar_h + 2.5f * sc,
                 1.0f, 1.0f, 1.0f, 0.52f * a, std::max(1.0f, 1.1f * sc));

    float kw = std::max(3.5f, 4.0f * sc);
    float kh = vbar_h + 6.0f * sc;
    float kx = std::clamp(vbar_x + vfw - kw * 0.5f, vbar_x - 1.0f, vbar_x + vbar_w - kw + 1.0f);
    float ky = vbar_y - 3.0f * sc;
    b->draw_rect(b->ctx, kx - 1.0f, ky - 1.0f, kw + 2.0f, kh + 2.0f, 0.0f, 0.0f, 0.0f, 0.62f * a, 0.0f);
    b->draw_rect(b->ctx, kx, ky, kw, kh, 1.0f, 1.0f, 1.0f, a, 0.0f);
    return true;
}

} // namespace

HudOverlay::~HudOverlay() {
    stop();
}

void HudOverlay::start() {
    if (running_.exchange(true)) return;
    wake_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    thread_ = std::thread([this]() { ui_thread_main(); });
}

void HudOverlay::stop() {
    if (!running_.exchange(false)) return;
    if (wake_event_) SetEvent(wake_event_);
    if (thread_.joinable()) thread_.join();
    if (wake_event_) {
        CloseHandle(wake_event_);
        wake_event_ = nullptr;
    }
}

void HudOverlay::update(const HudSnapshot& snap) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        snap_ = snap;
    }
    {
        std::lock_guard<std::mutex> lk(g_vise_snap_mu);
        g_vise_snap = snap;
    }
    if (wake_event_) SetEvent(wake_event_);
}

void HudOverlay::ui_thread_main() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    enable_thread_hidpi();

    GdiplusStartupInput gdip_in;
    ULONG_PTR gdip_token = 0;
    if (GdiplusStartup(&gdip_token, &gdip_in, nullptr) != Ok) {
        Logger::write("hud: GdiplusStartup failed; radio HUD overlay disabled");
        return;
    }

    static constexpr wchar_t kClassName[] = L"GTA6LocalRadioHudOverlay";
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = overlay_wnd_proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = kClassName;
    RegisterClassExW(&wc);

    HWND hwnd = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
        kClassName, L"", WS_POPUP,
        0, 0, 1, 1, nullptr, nullptr, wc.hInstance, nullptr);

    if (!hwnd) {
        Logger::write("hud: CreateWindowExW failed; radio HUD overlay disabled");
        GdiplusShutdown(gdip_token);
        return;
    }

    const DWORD my_pid = GetCurrentProcessId();
    HWND cached_game_hwnd = nullptr;
    RenderSurface surf;
    bool shown = false;
    float alpha = 0.0f;
    uint64_t last_toast_seq = 0;
    ULONGLONG toast_until_ms = 0;
    ULONGLONG last_tick_ms = GetTickCount64();

    // Dirty tracking to avoid redrawing identical frames while wheel stays open
    float last_rendered_alpha = -1.0f;
    float last_rendered_vol = -1.0f;
    float last_rendered_hx = -1.0f;
    float last_rendered_hy = -1.0f;
    bool last_rendered_pad = false;
    bool last_rendered_show_prog = false;
    bool last_rendered_paused = false;
    int last_rendered_elapsed_sec = -1;
    int last_rendered_duration_sec = -2;
    int last_rendered_prog_px = -2;
    std::string last_rendered_key_down;
    std::string last_rendered_key_up;
    RECT last_game_rc{};

    while (running_.load(std::memory_order_relaxed)) {
        MSG msg{};
        while (PeekMessageW(&msg, hwnd, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        HudSnapshot s;
        {
            std::lock_guard<std::mutex> lk(mu_);
            s = snap_;
        }

        ULONGLONG now = GetTickCount64();
        float dt = std::clamp(static_cast<float>(now - last_tick_ms) / 1000.0f, 0.001f, 0.1f);
        last_tick_ms = now;

        if (s.toast_seq != last_toast_seq) {
            last_toast_seq = s.toast_seq;
            if (s.enabled && s.custom_active) {
                toast_until_ms = now + 2200;
            }
        }

        // When VISE's in-frame UI bridge is actively rendering, keep our Win32 layered window hidden.
        ULONGLONG last_vise = g_vise_last_draw_ms.load(std::memory_order_relaxed);
        bool vise_active = (g_vise_bridge.load(std::memory_order_acquire) != nullptr) &&
                           (last_vise != 0) && ((now - last_vise) < 450);

        bool toast_active = (now < toast_until_ms) && s.custom_active;
        if ((!s.enabled || vise_active || (!s.wheel_open && !toast_active)) && alpha <= 0.005f) {
            if (shown) {
                ShowWindow(hwnd, SW_HIDE);
                shown = false;
                last_rendered_alpha = -1.0f;
            }
            if (surf.bmp) surf.release();
            WaitForSingleObject(wake_event_, INFINITE);
            last_tick_ms = GetTickCount64();
            continue;
        }

        HWND game_hwnd = find_game_window(cached_game_hwnd, my_pid);
        bool focused = (game_hwnd != nullptr) && (GetForegroundWindow() == game_hwnd);
        bool want_visible = !vise_active && s.enabled && focused && (s.wheel_open || toast_active);

        // Smooth fade in (130 ms) / fade out (180 ms)
        float target_alpha = want_visible ? 1.0f : 0.0f;
        if (alpha < target_alpha) {
            alpha = std::min(target_alpha, alpha + dt / 0.13f);
        } else if (alpha > target_alpha) {
            alpha = std::max(target_alpha, alpha - dt / 0.18f);
        }

        if (alpha <= 0.005f || !game_hwnd) {
            if (shown) {
                ShowWindow(hwnd, SW_HIDE);
                shown = false;
                last_rendered_alpha = -1.0f;
            }
            // Idle sleep: 0% CPU until woken by update() or periodic check
            WaitForSingleObject(wake_event_, 120);
            last_tick_ms = GetTickCount64();
            continue;
        }

        RECT cli{};
        GetClientRect(game_hwnd, &cli);
        POINT tl = { cli.left, cli.top };
        POINT br = { cli.right, cli.bottom };
        ClientToScreen(game_hwnd, &tl);
        ClientToScreen(game_hwnd, &br);
        RECT screen_rc = { tl.x, tl.y, br.x, br.y };

        const int gh = screen_rc.bottom - screen_rc.top;
        const float sc = std::clamp(static_cast<float>(gh) / 1080.0f, 0.72f, 2.25f);
        const TrackProgressState prog = compute_track_progress(s);
        const int prog_px = (prog.visible && prog.has_duration)
                                ? static_cast<int>(std::lround(prog.ratio * (kProgBarBaseW * sc)))
                                : -1;

        bool dirty = (std::fabs(alpha - last_rendered_alpha) > 0.004f) ||
                     (std::fabs(s.volume - last_rendered_vol) > 0.001f) ||
                     (std::fabs(s.hud_x - last_rendered_hx) > 0.0005f) ||
                     (std::fabs(s.hud_y - last_rendered_hy) > 0.0005f) ||
                     (s.using_gamepad != last_rendered_pad) ||
                     (prog.visible != last_rendered_show_prog) ||
                     (s.key_vol_down != last_rendered_key_down) ||
                     (s.key_vol_up != last_rendered_key_up) ||
                     (std::memcmp(&screen_rc, &last_game_rc, sizeof(RECT)) != 0);

        if (!dirty && prog.visible) {
            dirty = (s.paused != last_rendered_paused) ||
                    (prog.elapsed_sec != last_rendered_elapsed_sec) ||
                    (prog.duration_sec != last_rendered_duration_sec) ||
                    (prog_px != last_rendered_prog_px);
        }

        if (dirty) {
            render_hud(hwnd, surf, s, alpha, screen_rc);
            last_rendered_alpha = alpha;
            last_rendered_vol = s.volume;
            last_rendered_hx = s.hud_x;
            last_rendered_hy = s.hud_y;
            last_rendered_pad = s.using_gamepad;
            last_rendered_show_prog = prog.visible;
            last_rendered_paused = s.paused;
            last_rendered_elapsed_sec = prog.elapsed_sec;
            last_rendered_duration_sec = prog.duration_sec;
            last_rendered_prog_px = prog_px;
            last_rendered_key_down = s.key_vol_down;
            last_rendered_key_up = s.key_vol_up;
            last_game_rc = screen_rc;
        }

        if (!shown) {
            SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
            shown = true;
        }

        // 60 Hz only while fading; 100 ms while steady and open (minimal DWM/FrameGen impact)
        bool animating = (std::fabs(alpha - target_alpha) > 0.004f);
        WaitForSingleObject(wake_event_, animating ? 16 : 100);
    }

    DestroyWindow(hwnd);
    UnregisterClassW(kClassName, wc.hInstance);
    GdiplusShutdown(gdip_token);
}

extern "C" __declspec(dllexport) int __cdecl vise_luau_set_ui_bridge(const ViseUiBridge* bridge) {
    const int d = g_vise_chain_depth;
    ViseSetBridgeFn sets[8]{};
    ViseDispatchFn disps[8]{};
    int n = find_other_vise_plugins(sets, disps, 8);
    if (d == 0) {
        if (bridge && bridge->size < offsetof(ViseUiBridge, draw_line) + sizeof(bridge->draw_line)) {
            return 1;
        }
        g_vise_bridge.store(bridge, std::memory_order_release);
        g_vise_last_draw_ms.store(0, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lk(g_vise_peers_mu);
            for (int i = 0; i < n; ++i) {
                g_vise_peer_sets[i] = sets[i];
                g_vise_peer_disps[i] = disps[i];
            }
            g_vise_peer_count = n;
        }
        Logger::write("hud: VISE in-frame UI bridge %s", bridge ? "bound" : "cleared");
    }
    int r = 0;
    if (d < n) {
        ++g_vise_chain_depth;
        r = sets[d](bridge);
        --g_vise_chain_depth;
    }
    return (d == 0) ? 0 : r;
}

extern "C" __declspec(dllexport) int __cdecl vise_luau_dispatch_ui(int overlay_open) {
    const int d = g_vise_chain_depth;
    if (d == 0) {
        if (const ViseUiBridge* b = g_vise_bridge.load(std::memory_order_acquire)) {
            if (draw_via_vise_bridge(b)) {
                g_vise_last_draw_ms.store(GetTickCount64(), std::memory_order_relaxed);
            }
        }
    }
    ViseDispatchFn disp = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_vise_peers_mu);
        if (g_vise_peer_count < 0) {
            g_vise_peer_count = find_other_vise_plugins(g_vise_peer_sets, g_vise_peer_disps, 8);
        }
        if (d < g_vise_peer_count) disp = g_vise_peer_disps[d];
    }
    int r = 0;
    if (disp) {
        ++g_vise_chain_depth;
        r = disp(overlay_open);
        --g_vise_chain_depth;
    }
    return r;
}

} // namespace lr
