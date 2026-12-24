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

std::wstring to_upper_wide(const std::string& utf8) {
    std::wstring w = utf8_to_wide(utf8);
    for (wchar_t& c : w) {
        if (c >= L'a' && c <= L'z') c = static_cast<wchar_t>(c - L'a' + L'A');
    }
    return w;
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

// Draw crisp vector speaker icon (with 0, 1, or 2 sound waves, or mute X)
void draw_speaker_icon(Graphics& g, float x, float y, float size, float vol, BYTE alpha) {
    Color fg = (vol <= 0.005f) ? Color(alpha, 165, 168, 186) : Color(alpha, 242, 244, 250);
    SolidBrush br(fg);

    // Speaker body + cone polygon
    PointF poly[6] = {
        PointF(x + size * 0.08f, y + size * 0.34f),
        PointF(x + size * 0.28f, y + size * 0.34f),
        PointF(x + size * 0.52f, y + size * 0.14f),
        PointF(x + size * 0.52f, y + size * 0.86f),
        PointF(x + size * 0.28f, y + size * 0.66f),
        PointF(x + size * 0.08f, y + size * 0.66f),
    };
    g.FillPolygon(&br, poly, 6);

    float stroke = std::max(1.3f, size * 0.095f);
    if (vol <= 0.005f) {
        Pen xpen(Color(alpha, 255, 102, 128), stroke);
        xpen.SetStartCap(LineCapRound);
        xpen.SetEndCap(LineCapRound);
        g.DrawLine(&xpen, x + size * 0.64f, y + size * 0.32f, x + size * 0.94f, y + size * 0.68f);
        g.DrawLine(&xpen, x + size * 0.94f, y + size * 0.32f, x + size * 0.64f, y + size * 0.68f);
    } else {
        Pen wpen(Color(alpha, 242, 244, 250), stroke);
        wpen.SetStartCap(LineCapRound);
        wpen.SetEndCap(LineCapRound);
        // Inner wave
        g.DrawArc(&wpen, x + size * 0.42f, y + size * 0.28f, size * 0.34f, size * 0.44f, -48.0f, 96.0f);
        if (vol >= 0.45f) {
            // Outer wave
            g.DrawArc(&wpen, x + size * 0.48f, y + size * 0.14f, size * 0.48f, size * 0.72f, -48.0f, 96.0f);
        }
    }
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
        // Crisp GTA PC white keycap with dark rim & dark bold glyph
        float rad = std::max(3.0f, h * 0.19f);
        SolidBrush outer(Color(static_cast<BYTE>(alpha * 0.85f), 14, 14, 22));
        fill_rounded_rect(g, outer, x, y, w, h, rad);

        float inset = std::max(1.0f, h * 0.065f);
        SolidBrush inner(Color(alpha, 242, 244, 248));
        fill_rounded_rect(g, inner, x + inset, y + inset, w - 2 * inset, h - 2 * inset, std::max(2.0f, rad - inset));

        SolidBrush tbr(Color(alpha, 18, 18, 28));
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
    const int card_w = static_cast<int>(std::lround(366.0f * sc));
    const int card_h = static_cast<int>(std::lround((show_controls_row ? 116.0f : 74.0f) * sc));
    if (!surf.ensure(card_w, card_h)) return;

    std::memset(surf.bits, 0, static_cast<size_t>(card_w) * static_cast<size_t>(card_h) * 4);

    // Render directly into the DIB's premultiplied PARGB pixel buffer for crisp anti-aliased alpha
    Bitmap canvas(card_w, card_h, card_w * 4, PixelFormat32bppPARGB, static_cast<BYTE*>(surf.bits));
    Graphics g(&canvas);
    g.SetSmoothingMode(SmoothingModeAntiAlias);
    g.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);
    g.SetPixelOffsetMode(PixelOffsetModeHighQuality);

    // Choose Bahnschrift (built into Win10/11 — sleek GTA-style condensed geometric sans) with Segoe UI fallback
    FontFamily fam_cond(L"Bahnschrift");
    FontFamily fam_ui(L"Segoe UI");
    const FontFamily& fam = (fam_cond.GetLastStatus() == Ok) ? fam_cond : fam_ui;

    Font f_header(&fam, 14.0f * sc, FontStyleBold, UnitPixel);
    Font f_pct(&fam, 14.5f * sc, FontStyleBold, UnitPixel);
    Font f_label(&fam, 11.5f * sc, FontStyleBold, UnitPixel);
    Font f_key(&fam, 11.0f * sc, FontStyleBold, UnitPixel);
    Font f_badge(&fam, 9.5f * sc, FontStyleBold, UnitPixel);

    const float pad = 14.0f * sc;
    const float W = static_cast<float>(card_w);
    const float H = static_cast<float>(card_h);
    const float rad = 4.0f * sc;

    // 1. Dark translucent obsidian-indigo card body
    SolidBrush bg_br(Color(218, 15, 14, 24));
    fill_rounded_rect(g, bg_br, 0.5f, 0.5f, W - 1.0f, H - 1.0f, rad);

    // Subtle outer hairline border
    Pen border_pen(Color(42, 255, 255, 255), 1.0f);
    draw_rounded_rect(g, border_pen, 0.5f, 0.5f, W - 1.0f, H - 1.0f, rad);

    // 2. Signature GTA VI Vice neon gradient hairline along the top edge (2px)
    float accent_h = std::max(2.0f, 2.2f * sc);
    LinearGradientBrush accent_br(PointF(0, 0), PointF(W, 0),
                                  Color(245, 255, 96, 172),   // Vice Pink
                                  Color(245, 56, 224, 245));  // Miami Cyan
    g.FillRectangle(&accent_br, 1.0f, 1.0f, W - 2.0f, accent_h);

    // 3. Header row: Station name (+ PAUSED pill if paused) on left, Volume % on right
    const float hdr_y = pad * 0.72f + accent_h;
    const float hdr_h = 20.0f * sc;

    int vol_pct = static_cast<int>(std::lround(std::clamp(s.volume, 0.0f, 2.0f) * 100.0f));
    wchar_t pct_buf[16];
    swprintf(pct_buf, 16, L"%d%%", vol_pct);

    StringFormat sf_right(StringFormat::GenericTypographic());
    sf_right.SetAlignment(StringAlignmentFar);
    sf_right.SetLineAlignment(StringAlignmentCenter);
    SolidBrush pct_br(vol_pct == 0 ? Color(210, 170, 174, 192) : Color(250, 246, 248, 255));
    g.DrawString(pct_buf, -1, &f_pct, RectF(W - pad - 62.0f * sc, hdr_y, 62.0f * sc, hdr_h), &sf_right, &pct_br);

    std::wstring st_title = to_upper_wide(s.station_name.empty() ? "LOCAL RADIO" : s.station_name);
    StringFormat sf_left(StringFormat::GenericTypographic());
    sf_left.SetAlignment(StringAlignmentNear);
    sf_left.SetLineAlignment(StringAlignmentCenter);
    sf_left.SetTrimming(StringTrimmingEllipsisCharacter);
    sf_left.SetFormatFlags(StringFormatFlagsNoWrap);

    float title_max_w = W - pad * 2.0f - (s.paused ? 124.0f : 66.0f) * sc;
    SolidBrush title_br(Color(248, 244, 246, 252));
    g.DrawString(st_title.c_str(), static_cast<INT>(st_title.size()), &f_header,
                 RectF(pad, hdr_y, std::max(40.0f, title_max_w), hdr_h), &sf_left, &title_br);

    if (s.paused) {
        RectF tbb{};
        g.MeasureString(st_title.c_str(), static_cast<INT>(st_title.size()), &f_header, PointF(0, 0), &sf_left, &tbb);
        float px = pad + std::min(tbb.Width, title_max_w) + 8.0f * sc;
        float pw = 50.0f * sc;
        float ph = 15.0f * sc;
        float py = hdr_y + (hdr_h - ph) * 0.5f;
        SolidBrush pbg(Color(235, 242, 174, 52));
        fill_rounded_rect(g, pbg, px, py, pw, ph, 3.0f * sc);
        StringFormat sfc(StringFormat::GenericTypographic());
        sfc.SetAlignment(StringAlignmentCenter);
        sfc.SetLineAlignment(StringAlignmentCenter);
        SolidBrush pfg(Color(255, 20, 18, 26));
        g.DrawString(L"PAUSED", 6, &f_badge, RectF(px, py + 0.5f, pw, ph), &sfc, &pfg);
    }

    // 4. Volume Slider Row: [Speaker] [ - ] [======|----] [ + ]
    const float vol_y = hdr_y + hdr_h + 9.0f * sc;
    const float btn_h = 20.0f * sc;
    const float icon_sz = 18.0f * sc;
    draw_speaker_icon(g, pad, vol_y + (btn_h - icon_sz) * 0.5f, icon_sz, s.volume, 245);

    std::wstring vdown_lbl = s.using_gamepad ? L"LS" : to_upper_wide(s.key_vol_down.empty() ? "-" : s.key_vol_down);
    std::wstring vup_lbl   = s.using_gamepad ? L"Y"  : to_upper_wide(s.key_vol_up.empty() ? "+" : s.key_vol_up);
    float vdown_w = measure_prompt_width(g, f_key, vdown_lbl, s.using_gamepad, btn_h);
    float vup_w   = measure_prompt_width(g, f_key, vup_lbl, s.using_gamepad, btn_h);

    float vdown_x = pad + icon_sz + 8.0f * sc;
    float vup_x   = W - pad - vup_w;
    draw_prompt_badge(g, f_key, vdown_lbl, s.using_gamepad, vdown_x, vol_y, vdown_w, btn_h, 245);
    draw_prompt_badge(g, f_key, vup_lbl,   s.using_gamepad, vup_x,   vol_y, vup_w,   btn_h, 245);

    // Track geometry between the two volume buttons
    float tr_x = vdown_x + vdown_w + 9.0f * sc;
    float tr_w = (vup_x - 9.0f * sc) - tr_x;
    float tr_h = std::max(6.0f, 7.0f * sc);
    float tr_y = vol_y + (btn_h - tr_h) * 0.5f;

    if (tr_w > 24.0f) {
        // Dark ink rim + recessed track
        SolidBrush tr_bg(Color(235, 38, 37, 54));
        fill_rounded_rect(g, tr_bg, tr_x, tr_y, tr_w, tr_h, tr_h * 0.5f);

        // Scale bar 0..200% (100% sits right in the middle with a subtle unity tick)
        float norm = std::clamp(s.volume / 2.0f, 0.0f, 1.0f);
        float fill_w = tr_w * norm;
        if (fill_w > 1.5f) {
            LinearGradientBrush fill_br(PointF(tr_x, tr_y), PointF(tr_x + tr_w, tr_y),
                                        Color(250, 255, 102, 178),
                                        Color(250, 62, 224, 246));
            fill_rounded_rect(g, fill_br, tr_x, tr_y, fill_w, tr_h, tr_h * 0.5f);
        }

        // Subtle 100% reference notch
        float mid_x = tr_x + tr_w * 0.5f;
        Pen tick_pen(Color(115, 255, 255, 255), std::max(1.0f, 1.1f * sc));
        g.DrawLine(&tick_pen, mid_x, tr_y - 2.0f * sc, mid_x, tr_y + tr_h + 2.0f * sc);

        // Crisp glowing playhead thumb
        float knob_w = std::max(4.0f, 4.5f * sc);
        float knob_h = tr_h + 6.0f * sc;
        float knob_x = std::clamp(tr_x + fill_w - knob_w * 0.5f, tr_x - 1.0f, tr_x + tr_w - knob_w + 1.0f);
        float knob_y = tr_y - 3.0f * sc;
        SolidBrush knob_rim(Color(240, 14, 14, 22));
        fill_rounded_rect(g, knob_rim, knob_x - 1.0f, knob_y - 1.0f, knob_w + 2.0f, knob_h + 2.0f, 2.5f * sc);
        SolidBrush knob_br(Color(255, 252, 253, 255));
        fill_rounded_rect(g, knob_br, knob_x, knob_y, knob_w, knob_h, 2.0f * sc);
    }

    // 5. Radio Wheel Controls Strip (only when radio wheel is open)
    if (show_controls_row) {
        float div_y = vol_y + btn_h + 10.0f * sc;
        Pen div_pen(Color(34, 255, 255, 255), 1.0f);
        g.DrawLine(&div_pen, pad, div_y, W - pad, div_y);

        float row_y = div_y + 9.0f * sc;
        float row_h = 20.0f * sc;
        float cur_x = pad;

        auto draw_hint = [&](const std::wstring& k1, const std::wstring& k2, const std::wstring& caption) {
            if (!k1.empty()) {
                float w1 = measure_prompt_width(g, f_key, k1, s.using_gamepad, row_h);
                draw_prompt_badge(g, f_key, k1, s.using_gamepad, cur_x, row_y, w1, row_h, 240);
                cur_x += w1 + 4.0f * sc;
            }
            if (!k2.empty()) {
                float w2 = measure_prompt_width(g, f_key, k2, s.using_gamepad, row_h);
                draw_prompt_badge(g, f_key, k2, s.using_gamepad, cur_x, row_y, w2, row_h, 240);
                cur_x += w2 + 6.0f * sc;
            } else if (!k1.empty()) {
                cur_x += 2.0f * sc;
            }
            RectF lbb{};
            g.MeasureString(caption.c_str(), static_cast<INT>(caption.size()), &f_label, PointF(0, 0), &sf_left, &lbb);
            SolidBrush lbr(Color(224, 212, 216, 232));
            g.DrawString(caption.c_str(), static_cast<INT>(caption.size()), &f_label,
                         RectF(cur_x, row_y, lbb.Width + 4.0f, row_h), &sf_left, &lbr);
            cur_x += lbb.Width + 16.0f * sc;
        };

        if (s.using_gamepad) {
            draw_hint(L"X", L"B", L"TRACK");
            draw_hint(L"RS", L"", s.paused ? L"PLAY" : L"PAUSE");
        } else {
            draw_hint(to_upper_wide(s.key_prev), to_upper_wide(s.key_next), L"TRACK");
            draw_hint(to_upper_wide(s.key_pause), L"", s.paused ? L"PLAY" : L"PAUSE");
        }
    }

    // Anchor cleanly at bottom-right safe area of the game window
    int margin_r = static_cast<int>(std::lround(gw * 0.026f));
    int margin_b = static_cast<int>(std::lround(gh * 0.052f));
    POINT dst_pt = { game_screen_rc.right - margin_r - card_w, game_screen_rc.bottom - margin_b - card_h };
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
                     (s.using_gamepad != last_rendered_pad) ||
                     (s.station_name != last_rendered_name) ||
                     (std::memcmp(&screen_rc, &last_game_rc, sizeof(RECT)) != 0);

        if (dirty) {
            render_hud(hwnd, surf, s, show_controls, alpha, screen_rc);
            last_rendered_alpha = alpha;
            last_rendered_vol = s.volume;
            last_rendered_controls = show_controls;
            last_rendered_paused = s.paused;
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
