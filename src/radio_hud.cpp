#include "radio_hud.hpp"

#include <windows.h>
#include <shlwapi.h>
#include <objidl.h>
#include <gdiplus.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iomanip>
#include <memory>
#include <sstream>

namespace vradio {

namespace {

constexpr UINT kMsgShowToast = WM_APP + 42;
constexpr UINT kMsgQuitHud = WM_APP + 43;
constexpr UINT_PTR kAnimTimerId = 1;
constexpr UINT_PTR kHoldTimerId = 2;

// Padded transparent canvas so the soft ambient shadow around the glass card never clips.
constexpr int kShadowPadX = 18;
constexpr int kShadowPadTop = 14;
constexpr int kShadowPadBottom = 22;
constexpr int kCardWidth = 420;
constexpr int kCardHeight = 98;
constexpr int kCanvasWidth = kCardWidth + kShadowPadX * 2;
constexpr int kCanvasHeight = kCardHeight + kShadowPadTop + kShadowPadBottom;
constexpr int kScreenMargin = 22;
constexpr float kCornerRadius = 22.0f;

constexpr ULONGLONG kFadeInMs = 260;
constexpr ULONGLONG kFadeOutMs = 340;
constexpr float kSlideOffsetInPx = -16.0f;
constexpr float kSlideOffsetOutPx = -8.0f;

std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) return {};
    int needed = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (needed <= 0) {
        return std::wstring(s.begin(), s.end());
    }
    std::wstring w(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), needed);
    return w;
}

void add_rounded_rect(Gdiplus::GraphicsPath& path, float x, float y, float w, float h, float r) {
    const float clamped_r = std::min(r, std::min(w, h) * 0.5f);
    const float d = clamped_r * 2.0f;
    path.AddArc(x, y, d, d, 180.0f, 90.0f);
    path.AddArc(x + w - d, y, d, d, 270.0f, 90.0f);
    path.AddArc(x + w - d, y + h - d, d, d, 0.0f, 90.0f);
    path.AddArc(x, y + h - d, d, d, 90.0f, 90.0f);
    path.CloseFigure();
}

std::unique_ptr<Gdiplus::Bitmap> decode_cover_bitmap(const std::vector<uint8_t>& bytes) {
    if (bytes.empty()) return nullptr;
    IStream* stream = SHCreateMemStream(bytes.data(), static_cast<UINT>(bytes.size()));
    if (!stream) return nullptr;
    auto bmp = std::make_unique<Gdiplus::Bitmap>(stream, FALSE);
    stream->Release();
    if (!bmp || bmp->GetLastStatus() != Gdiplus::Ok || bmp->GetWidth() == 0 || bmp->GetHeight() == 0) {
        return nullptr;
    }
    return bmp;
}

struct GlassTint {
    BYTE r = 210;
    BYTE g = 218;
    BYTE b = 230;
    bool from_cover = false;
};

// Samples an 8x8 grid of the album cover to extract a restrained, desaturated glass tint
// (never neon or garish), falling back to clean frosted neutral silver when no cover is present.
GlassTint extract_subtle_glass_tint(Gdiplus::Bitmap* bmp) {
    GlassTint tint{};
    if (!bmp) return tint;
    const UINT w = bmp->GetWidth();
    const UINT h = bmp->GetHeight();
    if (w == 0 || h == 0) return tint;

    double sum_r = 0.0;
    double sum_g = 0.0;
    double sum_b = 0.0;
    int count = 0;
    for (int gy = 0; gy < 8; ++gy) {
        const UINT py = std::min(h - 1, (h * static_cast<UINT>(gy * 2 + 1)) / 16u);
        for (int gx = 0; gx < 8; ++gx) {
            const UINT px = std::min(w - 1, (w * static_cast<UINT>(gx * 2 + 1)) / 16u);
            Gdiplus::Color c;
            if (bmp->GetPixel(px, py, &c) == Gdiplus::Ok) {
                sum_r += c.GetR();
                sum_g += c.GetG();
                sum_b += c.GetB();
                ++count;
            }
        }
    }
    if (count <= 0) return tint;

    double r = sum_r / count;
    double g = sum_g / count;
    double b = sum_b / count;

    // Desaturate by 55% toward luminance so the glass stays refined and neutral (no loud neon wash).
    const double lum = 0.2126 * r + 0.7152 * g + 0.0722 * b;
    r = lum + (r - lum) * 0.45;
    g = lum + (g - lum) * 0.45;
    b = lum + (b - lum) * 0.45;

    // Normalize brightness into a soft frosted highlight band (110..195).
    const double cur_lum = std::max(1.0, 0.2126 * r + 0.7152 * g + 0.0722 * b);
    const double target_lum = std::clamp(cur_lum, 115.0, 185.0);
    const double scale = target_lum / cur_lum;
    tint.r = static_cast<BYTE>(std::clamp(r * scale, 0.0, 255.0));
    tint.g = static_cast<BYTE>(std::clamp(g * scale, 0.0, 255.0));
    tint.b = static_cast<BYTE>(std::clamp(b * scale, 0.0, 255.0));
    tint.from_cover = true;
    return tint;
}

std::unique_ptr<Gdiplus::FontFamily> resolve_glass_font_family() {
    static constexpr const wchar_t* kCandidates[] = {
        L"Segoe UI Variable Display",
        L"Segoe UI Variable Text",
        L"Segoe UI"
    };
    for (const wchar_t* name : kCandidates) {
        auto ff = std::make_unique<Gdiplus::FontFamily>(name);
        if (ff->IsAvailable()) {
            return ff;
        }
    }
    return std::make_unique<Gdiplus::FontFamily>(L"Segoe UI");
}

float ease_out_cubic(float t) noexcept {
    t = std::clamp(t, 0.0f, 1.0f);
    const float inv = 1.0f - t;
    return 1.0f - inv * inv * inv;
}

// Gentle spring-like overshoot curve (peaks ~1.025 around t=0.72 then settles cleanly to 1.0).
float ease_out_spring(float t) noexcept {
    t = std::clamp(t, 0.0f, 1.0f);
    constexpr float c1 = 1.15f;
    constexpr float c3 = c1 + 1.0f;
    const float u = t - 1.0f;
    return 1.0f + c3 * u * u * u + c1 * u * u;
}

struct HudWindowState {
    RadioHudOverlay* owner = nullptr;
    HudPosition position = HudPosition::TopCenter;
    uint32_t duration_ms = 3500;

    bool visible = false;
    bool holding = false;
    ULONGLONG start_tick = 0;
    RadioHudPayload current;
    std::unique_ptr<Gdiplus::Bitmap> cover_bmp;

    // Cached premultiplied 32-bit ARGB DIB rendered once per toast; animations only move & alpha-blend it.
    HDC cached_dc = nullptr;
    HBITMAP cached_dib = nullptr;
    HGDIOBJ cached_old_bmp = nullptr;
    bool has_cached_card = false;

    void release_cached_surface() noexcept {
        if (cached_dc) {
            if (cached_old_bmp) {
                SelectObject(cached_dc, cached_old_bmp);
                cached_old_bmp = nullptr;
            }
            DeleteDC(cached_dc);
            cached_dc = nullptr;
        }
        if (cached_dib) {
            DeleteObject(cached_dib);
            cached_dib = nullptr;
        }
        has_cached_card = false;
    }

    ~HudWindowState() {
        release_cached_surface();
    }
};

bool rebuild_cached_glass_card(HudWindowState& st) {
    st.release_cached_surface();

    HDC screen_dc = GetDC(nullptr);
    if (!screen_dc) return false;
    HDC mem_dc = CreateCompatibleDC(screen_dc);
    if (!mem_dc) {
        ReleaseDC(nullptr, screen_dc);
        return false;
    }

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = kCanvasWidth;
    bmi.bmiHeader.biHeight = -kCanvasHeight; // top-down premultiplied ARGB DIB
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* dib_bits = nullptr;
    HBITMAP dib = CreateDIBSection(screen_dc, &bmi, DIB_RGB_COLORS, &dib_bits, nullptr, 0);
    ReleaseDC(nullptr, screen_dc);
    if (!dib || !dib_bits) {
        if (dib) DeleteObject(dib);
        DeleteDC(mem_dc);
        return false;
    }

    std::memset(dib_bits, 0, static_cast<size_t>(kCanvasWidth) * kCanvasHeight * 4);
    HGDIOBJ old_bmp = SelectObject(mem_dc, dib);

    {
        Gdiplus::Graphics g(mem_dc);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
        g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);

        const float cx = static_cast<float>(kShadowPadX);
        const float cy = static_cast<float>(kShadowPadTop);
        const float cw = static_cast<float>(kCardWidth);
        const float ch = static_cast<float>(kCardHeight);

        const GlassTint tint = extract_subtle_glass_tint(st.cover_bmp.get());

        // 1. Multi-layer soft ambient drop shadow (apple-style floating glass elevation)
        struct ShadowLayer {
            float spread;
            float dy;
            BYTE alpha;
        };
        static constexpr ShadowLayer kShadows[] = {
            {11.0f, 7.0f, 10},
            {8.0f,  5.5f, 16},
            {5.0f,  4.0f, 24},
            {2.5f,  2.5f, 34},
            {0.8f,  1.2f, 44},
        };
        for (const auto& sh : kShadows) {
            Gdiplus::GraphicsPath sp;
            add_rounded_rect(sp,
                             cx - sh.spread,
                             cy - sh.spread * 0.55f + sh.dy,
                             cw + sh.spread * 2.0f,
                             ch + sh.spread * 1.35f,
                             kCornerRadius + sh.spread * 0.65f);
            Gdiplus::SolidBrush sb(Gdiplus::Color(sh.alpha, 0, 0, 0));
            g.FillPath(&sb, &sp);
        }

        // 2. Frosted dark liquid-glass base (clean smoked obsidian/graphite — zero purple/magenta)
        Gdiplus::GraphicsPath card_path;
        add_rounded_rect(card_path, cx, cy, cw, ch, kCornerRadius);

        {
            Gdiplus::GraphicsState saved = g.Save();
            g.SetClip(&card_path);

            // Base frosted glass body: subtle top-to-bottom depth
            Gdiplus::LinearGradientBrush glass_base(
                Gdiplus::PointF(cx, cy),
                Gdiplus::PointF(cx, cy + ch),
                Gdiplus::Color(196, 30, 33, 39),
                Gdiplus::Color(214, 15, 17, 21));
            g.FillRectangle(&glass_base, cx, cy, cw, ch);

            // Subtle adaptive cover-art frosted diffusion on the left side (restrained neutral glow)
            if (tint.from_cover) {
                Gdiplus::GraphicsPath glow_ellipse;
                glow_ellipse.AddEllipse(cx - 40.0f, cy - 34.0f, 230.0f, ch + 68.0f);
                Gdiplus::PathGradientBrush pgb(&glow_ellipse);
                pgb.SetCenterColor(Gdiplus::Color(44, tint.r, tint.g, tint.b));
                Gdiplus::Color surround_colors[] = {Gdiplus::Color(0, tint.r, tint.g, tint.b)};
                int surround_count = 1;
                pgb.SetSurroundColors(surround_colors, &surround_count);
                g.FillPath(&pgb, &glow_ellipse);
            }

            // Upper liquid-glass specular sheen (curved frosted glass reflection across top 48%)
            Gdiplus::LinearGradientBrush top_sheen(
                Gdiplus::PointF(cx, cy),
                Gdiplus::PointF(cx, cy + ch * 0.52f),
                Gdiplus::Color(52, 255, 255, 255),
                Gdiplus::Color(0, 255, 255, 255));
            g.FillRectangle(&top_sheen, cx, cy, cw, ch * 0.52f);

            // Soft bottom internal refraction bounce (very faint silver frost at bottom edge)
            Gdiplus::LinearGradientBrush bottom_bounce(
                Gdiplus::PointF(cx, cy + ch * 0.72f),
                Gdiplus::PointF(cx, cy + ch),
                Gdiplus::Color(0, 255, 255, 255),
                Gdiplus::Color(18, 230, 238, 250));
            g.FillRectangle(&bottom_bounce, cx, cy + ch * 0.72f, cw, ch * 0.28f);

            g.Restore(saved);
        }

        // 3. Crisp Liquid Glass rim (bright frosted top highlight, delicate translucent sides, subtle bottom catch)
        {
            Gdiplus::LinearGradientBrush rim_brush(
                Gdiplus::PointF(cx, cy),
                Gdiplus::PointF(cx, cy + ch),
                Gdiplus::Color(150, 255, 255, 255),
                Gdiplus::Color(52, 255, 255, 255));
            const Gdiplus::Color rim_colors[3] = {
                Gdiplus::Color(155, 255, 255, 255),
                Gdiplus::Color(36, 255, 255, 255),
                Gdiplus::Color(72, 255, 255, 255)
            };
            const Gdiplus::REAL rim_positions[3] = {0.0f, 0.55f, 1.0f};
            rim_brush.SetInterpolationColors(rim_colors, rim_positions, 3);
            Gdiplus::Pen outer_rim(&rim_brush, 1.15f);
            g.DrawPath(&outer_rim, &card_path);

            // Inner 1px specular bevel inset
            Gdiplus::GraphicsPath inner_path;
            add_rounded_rect(inner_path, cx + 1.2f, cy + 1.2f, cw - 2.4f, ch - 2.4f, kCornerRadius - 1.2f);
            Gdiplus::LinearGradientBrush inner_brush(
                Gdiplus::PointF(cx, cy + 1.2f),
                Gdiplus::PointF(cx, cy + ch * 0.45f),
                Gdiplus::Color(48, 255, 255, 255),
                Gdiplus::Color(0, 255, 255, 255));
            Gdiplus::Pen inner_rim(&inner_brush, 1.0f);
            g.DrawPath(&inner_rim, &inner_path);
        }

        // 4. Cover art tile (72x72 continuous rounded square on left with soft elevation)
        const float cov_s = 72.0f;
        const float cov_x = cx + 13.0f;
        const float cov_y = cy + (ch - cov_s) * 0.5f;
        const float cov_r = 14.0f;

        {
            Gdiplus::GraphicsPath cov_shadow;
            add_rounded_rect(cov_shadow, cov_x - 1.0f, cov_y + 2.5f, cov_s + 2.0f, cov_s + 2.0f, cov_r + 1.0f);
            Gdiplus::SolidBrush csb(Gdiplus::Color(72, 0, 0, 0));
            g.FillPath(&csb, &cov_shadow);
        }

        Gdiplus::GraphicsPath cov_path;
        add_rounded_rect(cov_path, cov_x, cov_y, cov_s, cov_s, cov_r);
        {
            Gdiplus::GraphicsState saved = g.Save();
            g.SetClip(&cov_path);
            if (st.cover_bmp) {
                // Center-crop square so non-square covers never look stretched
                const UINT bw = st.cover_bmp->GetWidth();
                const UINT bh = st.cover_bmp->GetHeight();
                const UINT side = std::min(bw, bh);
                const INT sx = static_cast<INT>((bw - side) / 2);
                const INT sy = static_cast<INT>((bh - side) / 2);
                g.DrawImage(st.cover_bmp.get(),
                            Gdiplus::RectF(cov_x, cov_y, cov_s, cov_s),
                            static_cast<Gdiplus::REAL>(sx),
                            static_cast<Gdiplus::REAL>(sy),
                            static_cast<Gdiplus::REAL>(side),
                            static_cast<Gdiplus::REAL>(side),
                            Gdiplus::UnitPixel);
            } else {
                // Minimal smoked-silver glass disc placeholder (zero purple/pink)
                Gdiplus::LinearGradientBrush tile_bg(
                    Gdiplus::PointF(cov_x, cov_y),
                    Gdiplus::PointF(cov_x + cov_s, cov_y + cov_s),
                    Gdiplus::Color(255, 58, 63, 72),
                    Gdiplus::Color(255, 26, 29, 35));
                g.FillRectangle(&tile_bg, cov_x, cov_y, cov_s, cov_s);

                Gdiplus::SolidBrush disc(Gdiplus::Color(150, 16, 18, 22));
                g.FillEllipse(&disc, cov_x + 11.0f, cov_y + 11.0f, cov_s - 22.0f, cov_s - 22.0f);

                Gdiplus::Pen groove1(Gdiplus::Color(72, 255, 255, 255), 1.1f);
                g.DrawEllipse(&groove1, cov_x + 16.0f, cov_y + 16.0f, cov_s - 32.0f, cov_s - 32.0f);
                Gdiplus::Pen groove2(Gdiplus::Color(46, 255, 255, 255), 1.0f);
                g.DrawEllipse(&groove2, cov_x + 22.0f, cov_y + 22.0f, cov_s - 44.0f, cov_s - 44.0f);

                Gdiplus::SolidBrush hub(Gdiplus::Color(210, 235, 240, 248));
                g.FillEllipse(&hub, cov_x + 29.0f, cov_y + 29.0f, 14.0f, 14.0f);
                Gdiplus::SolidBrush hole(Gdiplus::Color(255, 24, 27, 33));
                g.FillEllipse(&hole, cov_x + 33.5f, cov_y + 33.5f, 5.0f, 5.0f);
            }

            // Subtle top-left glass reflection over the cover art
            Gdiplus::LinearGradientBrush cov_gloss(
                Gdiplus::PointF(cov_x, cov_y),
                Gdiplus::PointF(cov_x, cov_y + cov_s * 0.45f),
                Gdiplus::Color(36, 255, 255, 255),
                Gdiplus::Color(0, 255, 255, 255));
            g.FillRectangle(&cov_gloss, cov_x, cov_y, cov_s, cov_s * 0.45f);
            g.Restore(saved);
        }

        Gdiplus::Pen cov_border(Gdiplus::Color(92, 255, 255, 255), 1.0f);
        g.DrawPath(&cov_border, &cov_path);

        // 5. Typography & Layout
        const float tx = cov_x + cov_s + 14.0f;
        const float right_edge = cx + cw - 15.0f;
        const float tw = right_edge - tx;

        auto font_family = resolve_glass_font_family();
        Gdiplus::Font font_station(font_family.get(), 10.5f, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
        Gdiplus::Font font_title(font_family.get(), 16.5f, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
        Gdiplus::Font font_artist(font_family.get(), 13.0f, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
        Gdiplus::Font font_meta(font_family.get(), 10.0f, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);

        Gdiplus::StringFormat fmt_ellipsis;
        fmt_ellipsis.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
        fmt_ellipsis.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);

        // Row 1: Station label (clean frosted silver) + translucent glass status capsule
        std::ostringstream st_line;
        st_line << (st.current.station_name.empty() ? "VODKA" : st.current.station_name);
        if (st.current.station_count > 1) {
            st_line << "  " << (st.current.station_index + 1) << "/" << st.current.station_count;
        }
        std::wstring wst = utf8_to_wide(st_line.str());
        for (wchar_t& ch_w : wst) ch_w = static_cast<wchar_t>(towupper(ch_w));

        const float pill_w = 66.0f;
        const float pill_h = 18.0f;
        const float pill_x = right_edge - pill_w;
        const float pill_y = cy + 12.0f;

        Gdiplus::SolidBrush station_brush(Gdiplus::Color(185, 224, 230, 240));
        Gdiplus::RectF r_station(tx, cy + 13.5f, (pill_x - tx) - 8.0f, 16.0f);
        g.DrawString(wst.c_str(), -1, &font_station, r_station, &fmt_ellipsis, &station_brush);

        // Frosted glass status capsule with minimal live dot
        Gdiplus::GraphicsPath pill;
        add_rounded_rect(pill, pill_x, pill_y, pill_w, pill_h, pill_h * 0.5f);
        Gdiplus::SolidBrush pill_bg(Gdiplus::Color(30, 255, 255, 255));
        g.FillPath(&pill_bg, &pill);
        Gdiplus::Pen pill_rim(Gdiplus::Color(72, 255, 255, 255), 0.9f);
        g.DrawPath(&pill_rim, &pill);

        const Gdiplus::Color dot_color = !st.current.playing
                                             ? Gdiplus::Color(180, 168, 174, 184)
                                             : Gdiplus::Color(245, 74, 222, 128);
        Gdiplus::SolidBrush dot_brush(dot_color);
        g.FillEllipse(&dot_brush, pill_x + 8.0f, pill_y + 6.0f, 6.0f, 6.0f);

        const wchar_t* status_txt = !st.current.playing
                                        ? L"PAUSE"
                                        : (st.current.realistic_3d_active ? L"3D LIVE" : L"LIVE");
        Gdiplus::StringFormat fmt_pill;
        fmt_pill.SetAlignment(Gdiplus::StringAlignmentNear);
        fmt_pill.SetLineAlignment(Gdiplus::StringAlignmentCenter);
        Gdiplus::SolidBrush pill_txt_brush(Gdiplus::Color(235, 248, 250, 252));
        Gdiplus::RectF r_pill(pill_x + 17.5f, pill_y, pill_w - 20.0f, pill_h);
        g.DrawString(status_txt, -1, &font_meta, r_pill, &fmt_pill, &pill_txt_brush);

        // Row 2: Track title (crisp pure white)
        std::wstring wtitle = utf8_to_wide(
            st.current.track_title.empty() ? "No Local Tracks Found" : st.current.track_title);
        Gdiplus::SolidBrush title_brush(Gdiplus::Color(250, 255, 255, 255));
        Gdiplus::RectF r_title(tx, cy + 31.0f, tw, 22.0f);
        g.DrawString(wtitle.c_str(), -1, &font_title, r_title, &fmt_ellipsis, &title_brush);

        // Row 3: Artist (frosted silver)
        std::wstring wartist = utf8_to_wide(
            st.current.track_artist.empty() ? "Drop MP3/FLAC/OGG/OPUS in music\\" : st.current.track_artist);
        Gdiplus::SolidBrush artist_brush(Gdiplus::Color(196, 226, 232, 242));
        Gdiplus::RectF r_artist(tx, cy + 54.0f, tw, 18.0f);
        g.DrawString(wartist.c_str(), -1, &font_artist, r_artist, &fmt_ellipsis, &artist_brush);

        // Row 4: Track counter (left) + minimal Apple-style frosted volume capsule (right)
        std::ostringstream meta_line;
        if (st.current.track_count > 0) {
            meta_line << std::setw(2) << std::setfill('0') << (st.current.track_index + 1)
                      << " / " << std::setw(2) << std::setfill('0') << st.current.track_count;
        } else {
            meta_line << "EMPTY";
        }
        if (st.current.game_muted) {
            meta_line << "  MUTED";
        }
        std::wstring wmeta = utf8_to_wide(meta_line.str());

        const float bar_w = 92.0f;
        const float bar_h = 4.5f;
        const float bar_x = right_edge - bar_w;
        const float bar_y = cy + 80.0f;

        Gdiplus::SolidBrush meta_brush(Gdiplus::Color(150, 210, 216, 228));
        Gdiplus::RectF r_meta(tx, cy + 75.0f, (bar_x - tx) - 10.0f, 14.0f);
        g.DrawString(wmeta.c_str(), -1, &font_meta, r_meta, &fmt_ellipsis, &meta_brush);

        // Frosted volume bar: subtle translucent glass track + crisp frosted white fill
        Gdiplus::GraphicsPath bg_bar_path;
        add_rounded_rect(bg_bar_path, bar_x, bar_y, bar_w, bar_h, bar_h * 0.5f);
        Gdiplus::SolidBrush bar_bg(Gdiplus::Color(46, 255, 255, 255));
        g.FillPath(&bar_bg, &bg_bar_path);

        const float vol = std::clamp(st.current.volume, 0.0f, 1.0f);
        if (vol > 0.01f) {
            const float fill_w = std::max(bar_h, bar_w * vol);
            Gdiplus::GraphicsPath fg_bar_path;
            add_rounded_rect(fg_bar_path, bar_x, bar_y, fill_w, bar_h, bar_h * 0.5f);
            Gdiplus::LinearGradientBrush bar_fg(
                Gdiplus::PointF(bar_x, bar_y),
                Gdiplus::PointF(bar_x + fill_w, bar_y),
                Gdiplus::Color(205, 232, 238, 248),
                Gdiplus::Color(245, 255, 255, 255));
            g.FillPath(&bar_fg, &fg_bar_path);
        }
    }

    st.cached_dc = mem_dc;
    st.cached_dib = dib;
    st.cached_old_bmp = old_bmp;
    st.has_cached_card = true;
    return true;
}

void present_cached_card(HWND hwnd, const HudWindowState& st, BYTE alpha, int y_offset_px) {
    if (!st.has_cached_card || !st.cached_dc) return;

    HDC screen_dc = GetDC(nullptr);
    if (!screen_dc) return;

    const int sw = GetSystemMetrics(SM_CXSCREEN);
    int card_x = (sw - kCardWidth) / 2;
    if (st.position == HudPosition::TopRight) {
        card_x = sw - kCardWidth - kScreenMargin;
    } else if (st.position == HudPosition::TopLeft) {
        card_x = kScreenMargin;
    }
    const int pos_x = card_x - kShadowPadX;
    const int pos_y = (kScreenMargin - kShadowPadTop) + y_offset_px;

    POINT pt_dst{pos_x, pos_y};
    SIZE sz{kCanvasWidth, kCanvasHeight};
    POINT pt_src{0, 0};
    BLENDFUNCTION bf{};
    bf.BlendOp = AC_SRC_OVER;
    bf.BlendFlags = 0;
    bf.SourceConstantAlpha = alpha;
    bf.AlphaFormat = AC_SRC_ALPHA;

    UpdateLayeredWindow(hwnd, screen_dc, &pt_dst, &sz, st.cached_dc, &pt_src, 0, &bf, ULW_ALPHA);
    ReleaseDC(nullptr, screen_dc);
}

LRESULT CALLBACK hud_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = reinterpret_cast<HudWindowState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_NCCREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            return TRUE;
        }
        case kMsgShowToast: {
            if (!st) return 0;
            auto* payload = reinterpret_cast<RadioHudPayload*>(lp);
            if (payload) {
                KillTimer(hwnd, kAnimTimerId);
                KillTimer(hwnd, kHoldTimerId);
                st->current = std::move(*payload);
                delete payload;
                st->cover_bmp = decode_cover_bitmap(st->current.cover_bytes);
                if (!rebuild_cached_glass_card(*st)) {
                    return 0;
                }
                st->start_tick = GetTickCount64();
                st->visible = true;
                st->holding = false;
                ShowWindow(hwnd, SW_SHOWNOACTIVATE);
                SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
                present_cached_card(hwnd, *st, 12, static_cast<int>(std::lround(kSlideOffsetInPx)));
                SetTimer(hwnd, kAnimTimerId, 16, nullptr);
            }
            return 0;
        }
        case WM_TIMER: {
            if (!st || !st->visible) return 0;

            if (wp == kHoldTimerId) {
                KillTimer(hwnd, kHoldTimerId);
                st->holding = false;
                SetTimer(hwnd, kAnimTimerId, 16, nullptr);
                return 0;
            }
            if (wp != kAnimTimerId) return 0;

            const ULONGLONG elapsed = GetTickCount64() - st->start_tick;
            const ULONGLONG hold = st->duration_ms;
            const ULONGLONG fade_out_start = kFadeInMs + hold;
            const ULONGLONG total = fade_out_start + kFadeOutMs;

            if (elapsed >= total) {
                KillTimer(hwnd, kAnimTimerId);
                st->visible = false;
                st->holding = false;
                ShowWindow(hwnd, SW_HIDE);
                return 0;
            }

            if (elapsed < kFadeInMs) {
                const float t = static_cast<float>(elapsed) / static_cast<float>(kFadeInMs);
                const float alpha_f = ease_out_cubic(t);
                const float slide_f = ease_out_spring(t);
                const BYTE alpha = static_cast<BYTE>(std::clamp(alpha_f * 255.0f, 0.0f, 255.0f));
                const int y_off = static_cast<int>(std::lround(kSlideOffsetInPx * (1.0f - slide_f)));
                present_cached_card(hwnd, *st, alpha, y_off);
            } else if (elapsed < fade_out_start) {
                // Snap cleanly to full opacity at rest, then sleep with a single one-shot hold timer.
                present_cached_card(hwnd, *st, 255, 0);
                KillTimer(hwnd, kAnimTimerId);
                st->holding = true;
                const UINT remain_ms = static_cast<UINT>(std::max<ULONGLONG>(16, fade_out_start - elapsed));
                SetTimer(hwnd, kHoldTimerId, remain_ms, nullptr);
            } else {
                const float t = static_cast<float>(elapsed - fade_out_start) / static_cast<float>(kFadeOutMs);
                const float eased = ease_out_cubic(t);
                const BYTE alpha = static_cast<BYTE>(std::clamp((1.0f - eased) * 255.0f, 0.0f, 255.0f));
                const int y_off = static_cast<int>(std::lround(kSlideOffsetOutPx * eased));
                present_cached_card(hwnd, *st, alpha, y_off);
            }
            return 0;
        }
        case kMsgQuitHud: {
            KillTimer(hwnd, kAnimTimerId);
            KillTimer(hwnd, kHoldTimerId);
            DestroyWindow(hwnd);
            return 0;
        }
        case WM_DESTROY: {
            if (st) {
                st->release_cached_surface();
            }
            PostQuitMessage(0);
            return 0;
        }
        default:
            return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

} // namespace

RadioHudOverlay::RadioHudOverlay() = default;

RadioHudOverlay::~RadioHudOverlay() {
    stop();
}

bool RadioHudOverlay::start(bool enabled, HudPosition pos, uint32_t duration_ms) {
    enabled_.store(enabled, std::memory_order_release);
    position_ = pos;
    duration_ms_ = std::clamp<uint32_t>(duration_ms, 500, 15000);
    if (!enabled) return true;
    if (worker_.joinable()) return true;
    stop_req_.store(false, std::memory_order_release);
    worker_ = std::thread([this]() { thread_main(); });
    return true;
}

void RadioHudOverlay::stop() {
    stop_req_.store(true, std::memory_order_release);
    HWND h = nullptr;
    {
        std::lock_guard<std::mutex> lk(mu_);
        h = static_cast<HWND>(hwnd_);
    }
    if (h) {
        PostMessageW(h, kMsgQuitHud, 0, 0);
    }
    if (worker_.joinable()) {
        worker_.join();
    }
}

void RadioHudOverlay::show_toast(RadioHudPayload payload) {
    if (!enabled_.load(std::memory_order_acquire)) return;
    HWND h = nullptr;
    {
        std::lock_guard<std::mutex> lk(mu_);
        h = static_cast<HWND>(hwnd_);
        if (!h) {
            pending_ = std::move(payload);
            has_pending_ = true;
            return;
        }
    }
    auto* heap_payload = new RadioHudPayload(std::move(payload));
    if (!PostMessageW(h, kMsgShowToast, 0, reinterpret_cast<LPARAM>(heap_payload))) {
        delete heap_payload;
    }
}

void RadioHudOverlay::thread_main() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

    Gdiplus::GdiplusStartupInput gdip_in;
    ULONG_PTR gdip_token = 0;
    if (Gdiplus::GdiplusStartup(&gdip_token, &gdip_in, nullptr) != Gdiplus::Ok) {
        return;
    }

    const wchar_t* kClassName = L"VodkaRadioHudOverlayClass";
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = hud_wnd_proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = kClassName;
    RegisterClassExW(&wc);

    HudWindowState st;
    st.owner = this;
    st.position = position_;
    st.duration_ms = duration_ms_;

    const DWORD ex_style = WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST |
                           WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW;
    HWND hwnd = CreateWindowExW(ex_style, kClassName, L"VODKA Radio HUD",
                                WS_POPUP, 0, 0, kCanvasWidth, kCanvasHeight,
                                nullptr, nullptr, wc.hInstance, &st);
    if (!hwnd) {
        Gdiplus::GdiplusShutdown(gdip_token);
        return;
    }

    {
        std::lock_guard<std::mutex> lk(mu_);
        hwnd_ = hwnd;
        if (has_pending_) {
            auto* heap_payload = new RadioHudPayload(std::move(pending_));
            has_pending_ = false;
            PostMessageW(hwnd, kMsgShowToast, 0, reinterpret_cast<LPARAM>(heap_payload));
        }
    }

    if (stop_req_.load(std::memory_order_acquire)) {
        DestroyWindow(hwnd);
    }

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    {
        std::lock_guard<std::mutex> lk(mu_);
        hwnd_ = nullptr;
    }

    UnregisterClassW(kClassName, wc.hInstance);
    Gdiplus::GdiplusShutdown(gdip_token);
}

} // namespace vradio
