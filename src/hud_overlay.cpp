#include "hud_overlay.hpp"

#include <objidl.h>
#include <gdiplus.h>

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace lr {
namespace {

using namespace Gdiplus;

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

HWND find_game_window() {
    FindWinCtx ctx{};
    ctx.pid = GetCurrentProcessId();
    EnumWindows(enum_game_win_proc, reinterpret_cast<LPARAM>(&ctx));
    return ctx.best;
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
                bool show_controls_row, float alpha_f, const RECT& game_screen_rc) {
    const int gw = game_screen_rc.right - game_screen_rc.left;
    const int gh = game_screen_rc.bottom - game_screen_rc.top;
    if (gw < 320 || gh < 200) return;

    const float sc = std::clamp(static_cast<float>(gh) / 1080.0f, 0.72f, 2.25f);
    const int card_w = static_cast<int>(std::lround(420.0f * sc));
    const int card_h = static_cast<int>(std::lround((show_controls_row ? 68.0f : 34.0f) * sc));
    if (!surf.ensure(card_w, card_h)) return;

    std::memset(surf.bits, 0, static_cast<size_t>(card_w) * static_cast<size_t>(card_h) * 4);

    // Render directly into the DIB's premultiplied PARGB pixel buffer for crisp anti-aliased alpha
    Bitmap canvas(card_w, card_h, card_w * 4, PixelFormat32bppPARGB, static_cast<BYTE*>(surf.bits));
    Graphics g(&canvas);
    g.SetSmoothingMode(SmoothingModeAntiAlias);
    g.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);
    g.SetPixelOffsetMode(PixelOffsetModeHighQuality);

    // Bahnschrift matches GTA VI's crisp condensed uppercase radio wheel typography
    FontFamily fam_cond(L"Bahnschrift");
    FontFamily fam_ui(L"Segoe UI");
    const FontFamily& fam = (fam_cond.GetLastStatus() == Ok) ? fam_cond : fam_ui;

    Font f_pct(&fam, 14.0f * sc, FontStyleBold, UnitPixel);
    Font f_label(&fam, 13.0f * sc, FontStyleBold, UnitPixel);
    Font f_key(&fam, 11.5f * sc, FontStyleBold, UnitPixel);

    const float W = static_cast<float>(card_w);
    StringFormat sf_left(StringFormat::GenericTypographic());
    sf_left.SetAlignment(StringAlignmentNear);
    sf_left.SetLineAlignment(StringAlignmentCenter);
    sf_left.SetFormatFlags(StringFormatFlagsNoWrap);

    // 1. Row 1 (Frameless — identical visual style to Rockstar's [Tab] ───█─── [Q] bar above!)
    //    Centered horizontally: [Speaker] [-] [━━━━━━━│──────] [+] 100%
    const float vol_y = 6.0f * sc;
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

    // Subtle dark backing shadow so the thin bar stays crisp over bright backgrounds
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

    // Crisp white indicator notch (same aesthetic as the radio wheel position marker)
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

    // 2. Row 2 (Frameless prompt strip — identical style to Rockstar's [Shift] TURN ON)
    if (show_controls_row) {
        const float row_y = vol_y + btn_h + 14.0f * sc;
        const float row_h = 20.0f * sc;

        struct PromptItem {
            std::wstring k1, k2, caption;
            float w1 = 0, w2 = 0, lw = 0, total = 0;
        };
        std::vector<PromptItem> items;
        if (s.using_gamepad) {
            items.push_back({ L"X", L"B", L"TRACK" });
            items.push_back({ L"RS", L"", s.paused ? L"PLAY" : L"PAUSE" });
        } else {
            items.push_back({ utf8_to_wide(s.key_prev), utf8_to_wide(s.key_next), L"TRACK" });
            items.push_back({ utf8_to_wide(s.key_pause), L"", s.paused ? L"PLAY" : L"PAUSE" });
        }

        const float item_gap = 20.0f * sc;
        float total_w = 0.0f;
        for (size_t i = 0; i < items.size(); ++i) {
            auto& it = items[i];
            if (!it.k1.empty()) it.w1 = measure_prompt_width(g, f_key, it.k1, s.using_gamepad, row_h);
            if (!it.k2.empty()) it.w2 = measure_prompt_width(g, f_key, it.k2, s.using_gamepad, row_h);
            RectF lbb{};
            g.MeasureString(it.caption.c_str(), static_cast<INT>(it.caption.size()), &f_label, PointF(0, 0), &sf_left, &lbb);
            it.lw = lbb.Width + 2.0f;
            it.total = it.w1 + (it.w2 > 0 ? (4.0f * sc + it.w2) : 0.0f) + 7.0f * sc + it.lw;
            total_w += it.total + (i > 0 ? item_gap : 0.0f);
        }

        float cx = (W - total_w) * 0.5f;
        for (size_t i = 0; i < items.size(); ++i) {
            const auto& it = items[i];
            if (i > 0) cx += item_gap;
            if (!it.k1.empty()) {
                draw_prompt_badge(g, f_key, it.k1, s.using_gamepad, cx, row_y, it.w1, row_h, 252);
                cx += it.w1 + (it.w2 > 0 ? 4.0f * sc : 7.0f * sc);
            }
            if (!it.k2.empty()) {
                draw_prompt_badge(g, f_key, it.k2, s.using_gamepad, cx, row_y, it.w2, row_h, 252);
                cx += it.w2 + 7.0f * sc;
            }
            draw_shadow_text(g, it.caption, f_label, RectF(cx, row_y, it.lw + 4.0f, row_h), sf_left, Color(252, 252, 252, 255));
            cx += it.lw;
        }
    }

    // Center horizontally directly underneath GTA VI's radio wheel (SOUVLAKI + song title/artist)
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
    if (wake_event_) SetEvent(wake_event_);
}

void HudOverlay::ui_thread_main() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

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

    RenderSurface surf;
    bool shown = false;
    float alpha = 0.0f;
    uint64_t last_toast_seq = 0;
    ULONGLONG toast_until_ms = 0;
    ULONGLONG last_tick_ms = GetTickCount64();

    // Dirty tracking to avoid redrawing identical frames while wheel stays open
    float last_rendered_alpha = -1.0f;
    float last_rendered_vol = -1.0f;
    bool last_rendered_controls = false;
    bool last_rendered_paused = false;
    bool last_rendered_off = false;
    bool last_rendered_pad = false;
    std::string last_rendered_name;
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

        HWND game_hwnd = find_game_window();
        bool focused = (game_hwnd != nullptr) && (GetForegroundWindow() == game_hwnd);
        bool toast_active = (now < toast_until_ms) && s.custom_active;
        bool want_visible = s.enabled && focused && (s.wheel_open || toast_active);
        bool show_controls = s.wheel_open;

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

        bool dirty = (std::fabs(alpha - last_rendered_alpha) > 0.004f) ||
                     (std::fabs(s.volume - last_rendered_vol) > 0.001f) ||
                     (show_controls != last_rendered_controls) ||
                     (s.paused != last_rendered_paused) ||
                     (s.radio_off != last_rendered_off) ||
                     (s.using_gamepad != last_rendered_pad) ||
                     (s.station_name != last_rendered_name) ||
                     (std::memcmp(&screen_rc, &last_game_rc, sizeof(RECT)) != 0);

        if (dirty) {
            render_hud(hwnd, surf, s, show_controls, alpha, screen_rc);
            last_rendered_alpha = alpha;
            last_rendered_vol = s.volume;
            last_rendered_controls = show_controls;
            last_rendered_paused = s.paused;
            last_rendered_off = s.radio_off;
            last_rendered_pad = s.using_gamepad;
            last_rendered_name = s.station_name;
            last_game_rc = screen_rc;
        }

        if (!shown) {
            SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
            shown = true;
        }

        // 60 Hz only while fading; 30 ms while steady and open
        bool animating = (std::fabs(alpha - target_alpha) > 0.004f);
        WaitForSingleObject(wake_event_, animating ? 16 : 33);
    }

    DestroyWindow(hwnd);
    UnregisterClassW(kClassName, wc.hInstance);
    GdiplusShutdown(gdip_token);
}

} // namespace lr
