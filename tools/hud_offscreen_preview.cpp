// Offscreen harness: renders the HUD card with the real code (radio_hud.cpp is included, not copied)
// onto fake game backdrops, writes a PNG contact sheet and prints text contrast ratios.
// It never creates a window.
#include "radio_hud.cpp"

#include <cstdio>
#include <vector>

using namespace vradio;

static bool png_clsid(CLSID* out) {
    UINT n = 0, size = 0;
    Gdiplus::GetImageEncodersSize(&n, &size);
    if (!size) return false;
    std::vector<BYTE> buf(size);
    auto* info = reinterpret_cast<Gdiplus::ImageCodecInfo*>(buf.data());
    Gdiplus::GetImageEncoders(n, size, info);
    for (UINT i = 0; i < n; ++i) {
        if (wcscmp(info[i].MimeType, L"image/png") == 0) {
            *out = info[i].Clsid;
            return true;
        }
    }
    return false;
}

static std::unique_ptr<Gdiplus::Bitmap> make_cover(int kind) {
    auto b = std::make_unique<Gdiplus::Bitmap>(300, 300, PixelFormat32bppARGB);
    Gdiplus::Graphics g(b.get());
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    using Gdiplus::Color;
    switch (kind) {
        case 0: {
            Gdiplus::LinearGradientBrush lg(Gdiplus::PointF(0, 0), Gdiplus::PointF(300, 300), Color(255, 255, 45, 120),
                                            Color(255, 255, 150, 30));
            g.FillRectangle(&lg, 0, 0, 300, 300);
            Gdiplus::SolidBrush c(Color(255, 30, 90, 230));
            g.FillEllipse(&c, 90, 90, 150, 150);
            break;
        }
        case 1: {
            Gdiplus::SolidBrush bg(Color(255, 255, 221, 0));
            g.FillRectangle(&bg, 0, 0, 300, 300);
            Gdiplus::SolidBrush c(Color(255, 200, 150, 0));
            g.FillEllipse(&c, 80, 80, 140, 140);
            break;
        }
        case 2: {
            Gdiplus::SolidBrush bg(Color(255, 250, 250, 250));
            g.FillRectangle(&bg, 0, 0, 300, 300);
            Gdiplus::Pen p(Color(255, 170, 170, 170), 14.0f);
            g.DrawEllipse(&p, 70, 70, 160, 160);
            break;
        }
        default: {
            Gdiplus::SolidBrush bg(Color(255, 20, 25, 40));
            g.FillRectangle(&bg, 0, 0, 300, 300);
            Gdiplus::SolidBrush c(Color(255, 20, 150, 150));
            g.FillEllipse(&c, 90, 90, 120, 120);
            break;
        }
    }
    return b;
}

struct Case {
    const char* name;
    int cover; // -1 = none
    RadioHudPayload p;
};

static void draw_bg(Gdiplus::Graphics& g, int kind, int x, int y, int w, int h) {
    using Gdiplus::Color;
    if (kind == 0) {
        Gdiplus::LinearGradientBrush lg(Gdiplus::Point(x, y), Gdiplus::Point(x, y + h), Color(255, 14, 20, 38),
                                        Color(255, 44, 52, 78));
        g.FillRectangle(&lg, x, y, w, h);
        Gdiplus::Pen p(Color(255, 90, 110, 160), 3.0f);
        for (int i = -h; i < w; i += 46) g.DrawLine(&p, x + i, y + h, x + i + h, y);
    } else {
        Gdiplus::LinearGradientBrush lg(Gdiplus::Point(x, y), Gdiplus::Point(x, y + h), Color(255, 238, 243, 252),
                                        Color(255, 176, 202, 236));
        g.FillRectangle(&lg, x, y, w, h);
        Gdiplus::SolidBrush cloud(Color(255, 255, 255, 255));
        g.FillEllipse(&cloud, x + 40, y + 30, 160, 70);
        g.FillEllipse(&cloud, x + 260, y + 70, 190, 60);
    }
}

static double lin(double c) {
    c /= 255.0;
    return c <= 0.03928 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4);
}
static double lum(double r, double g, double b) {
    return 0.2126 * lin(r) + 0.7152 * lin(g) + 0.0722 * lin(b);
}
static double contrast(double l1, double l2) {
    if (l1 < l2) std::swap(l1, l2);
    return (l1 + 0.05) / (l2 + 0.05);
}

int main(int argc, char** argv) {
    const char* out_png = argc > 1 ? argv[1] : "sheet.png";
    Gdiplus::GdiplusStartupInput in;
    ULONG_PTR tok = 0;
    Gdiplus::GdiplusStartup(&tok, &in, nullptr);
    int rc = 0;
    {
        std::vector<Case> cases;
        {
            Case c{"colorful cover, 3D radio, 2 stations", 0, {}};
            c.p.station_name = "VODKA";
            c.p.station_index = 0;
            c.p.station_count = 3;
            c.p.track_title = "I Wanna Be Honest";
            c.p.track_artist = "PureSnow";
            c.p.track_index = 2;
            c.p.track_count = 12;
            c.p.volume = 0.75f;
            c.p.playing = true;
            c.p.realistic_3d_active = true;
            cases.push_back(std::move(c));
        }
        {
            Case c{"no cover, on air", -1, {}};
            c.p.station_name = "VODKA";
            c.p.track_title = "Midnight City";
            c.p.track_artist = "M83";
            c.p.track_index = 0;
            c.p.track_count = 4;
            c.p.volume = 0.3f;
            c.p.playing = true;
            cases.push_back(std::move(c));
        }
        {
            Case c{"yellow cover, paused, long title", 1, {}};
            c.p.station_name = "VODKA";
            c.p.track_title = "A Very Long Track Title That Must Be Trimmed With An Ellipsis Cleanly";
            c.p.track_artist = "An Artist With A Really Long Name Featuring Several Other Artists";
            c.p.track_index = 6;
            c.p.track_count = 40;
            c.p.volume = 1.0f;
            c.p.playing = false;
            cases.push_back(std::move(c));
        }
        {
            Case c{"white cover, game muted, volume 0", 2, {}};
            c.p.station_name = "Selfradio";
            c.p.track_title = "Heroes (2017 Remaster)";
            c.p.track_artist = "David Bowie";
            c.p.track_index = 1;
            c.p.track_count = 9;
            c.p.volume = 0.0f;
            c.p.playing = true;
            c.p.game_muted = true;
            cases.push_back(std::move(c));
        }
        {
            Case c{"dark cover", 3, {}};
            c.p.station_name = "VODKA";
            c.p.track_title = "Nightcall";
            c.p.track_artist = "Kavinsky";
            c.p.track_index = 4;
            c.p.track_count = 5;
            c.p.volume = 0.5f;
            c.p.playing = true;
            cases.push_back(std::move(c));
        }
        {
            Case c{"empty folder", -1, {}};
            c.p.station_name = "";
            c.p.volume = 0.75f;
            c.p.playing = false;
            cases.push_back(std::move(c));
        }

        const int cell_w = kWinWidth;
        const int cell_h = kWinHeight;
        const int gap = 6;
        const int cols = 2;
        const int rows = static_cast<int>(cases.size());
        const int sheet_w = cols * cell_w + (cols + 1) * gap;
        const int sheet_h = rows * cell_h + (rows + 1) * gap;
        Gdiplus::Bitmap sheet(sheet_w, sheet_h, PixelFormat32bppRGB);
        Gdiplus::Graphics sg(&sheet);
        sg.SetInterpolationMode(Gdiplus::InterpolationModeNearestNeighbor);
        sg.Clear(Gdiplus::Color(255, 0, 0, 0));

        double worst_primary = 99, worst_secondary = 99, worst_tertiary = 99;
        for (int r = 0; r < rows; ++r) {
            for (int c = 0; c < cols; ++c) {
                HudWindowState st;
                st.current = cases[r].p;
                if (cases[r].cover >= 0) {
                    st.cover_bmp = make_cover(cases[r].cover);
                    st.backdrop_bmp = build_backdrop(st.cover_bmp.get());
                    st.backdrop_luma = average_luma(*st.backdrop_bmp);
                }
                auto card = render_card_bitmap(st);
                if (!card) {
                    std::printf("render failed for %s\n", cases[r].name);
                    rc = 1;
                    continue;
                }
                const int x = gap + c * (cell_w + gap);
                const int y = gap + r * (cell_h + gap);
                draw_bg(sg, c, x, y, cell_w, cell_h);
                sg.SetInterpolationMode(Gdiplus::InterpolationModeNearestNeighbor);
                sg.DrawImage(card.get(), x, y, cell_w, cell_h);

                // Contrast of the white text hierarchy against the glass, sampled in the text-free gaps.
                Gdiplus::BitmapData d{};
                Gdiplus::Rect rect(0, 0, sheet_w, sheet_h);
                sheet.LockBits(&rect, Gdiplus::ImageLockModeRead, PixelFormat32bppRGB, &d);
                const int pts[][2] = {{97, 50}, {432, 50}, {97, 90}, {432, 92}, {300, 22}};
                for (auto& pt : pts) {
                    const BYTE* px = static_cast<const BYTE*>(d.Scan0) + static_cast<ptrdiff_t>(y + kShadowPad + pt[1]) * d.Stride +
                                     (x + kShadowPad + pt[0]) * 4;
                    const double B = px[0], G = px[1], R = px[2];
                    const double lb = lum(R, G, B);
                    auto over = [&](double a) { return lum(R + (255 - R) * a, G + (255 - G) * a, B + (255 - B) * a); };
                    worst_primary = std::min(worst_primary, contrast(over(1.0), lb));
                    worst_secondary = std::min(worst_secondary, contrast(over(Palette{}.secondary / 255.0), lb));
                    worst_tertiary = std::min(worst_tertiary, contrast(over(Palette{}.tertiary / 255.0), lb));
                }
                sheet.UnlockBits(&d);
            }
        }
        std::printf("worst contrast vs glass (WCAG ratio): primary %.2f  secondary %.2f  tertiary %.2f\n", worst_primary,
                    worst_secondary, worst_tertiary);

        // DIB cache path: pixels copied into the layered window DIB must equal the rendered bitmap,
        // and every pixel must be a valid premultiplied colour (channel <= alpha).
        {
            HudWindowState st;
            st.current = cases[0].p;
            st.cover_bmp = make_cover(0);
            st.backdrop_bmp = build_backdrop(st.cover_bmp.get());
            st.backdrop_luma = average_luma(*st.backdrop_bmp);
            const bool ok = rebuild_cache(st);
            BITMAP bm{};
            GetObject(st.cache_dib, sizeof(bm), &bm);
            auto ref = render_card_bitmap(st);
            Gdiplus::BitmapData d{};
            Gdiplus::Rect rect(0, 0, kWinWidth, kWinHeight);
            ref->LockBits(&rect, Gdiplus::ImageLockModeRead, PixelFormat32bppPARGB, &d);
            long bad_premul = 0, diff = 0, translucent = 0;
            for (int yy = 0; yy < kWinHeight; ++yy) {
                const BYTE* a = static_cast<const BYTE*>(d.Scan0) + static_cast<ptrdiff_t>(yy) * d.Stride;
                const BYTE* b = static_cast<const BYTE*>(bm.bmBits) + static_cast<size_t>(yy) * kWinWidth * 4;
                for (int xx = 0; xx < kWinWidth; ++xx) {
                    const BYTE* pa = a + xx * 4;
                    const BYTE* pb = b + xx * 4;
                    if (std::memcmp(pa, pb, 4) != 0) ++diff;
                    if (pb[3] > 0 && pb[3] < 255) ++translucent;
                    if (pb[0] > pb[3] || pb[1] > pb[3] || pb[2] > pb[3]) ++bad_premul;
                }
            }
            ref->UnlockBits(&d);
            std::printf("cache: built=%d  dib=%ldx%ld  pixels differing from render=%ld  translucent=%ld  not-premultiplied=%ld\n",
                        ok ? 1 : 0, static_cast<long>(bm.bmWidth), static_cast<long>(bm.bmHeight), diff, translucent, bad_premul);
            st.release_all();
            if (!ok || diff != 0 || bad_premul != 0) rc = 1;
        }

        // Which faces were picked on this machine.
        for (bool semi : {true, false}) {
            FontFace f = pick_face(semi);
            wchar_t name[LF_FACESIZE]{};
            f.family->GetFamilyName(name);
            std::printf("face %-8s -> %ls (style %d)\n", semi ? "semibold" : "regular", name, f.style);
        }
        std::printf("ease_out_back: t=0 %.3f  t=0.5 %.3f  t=1 %.3f  max %.3f\n", ease_out_back(0.0f), ease_out_back(0.5f),
                    ease_out_back(1.0f), [] {
                        float m = 0;
                        for (int i = 0; i <= 100; ++i) m = std::max(m, ease_out_back(i / 100.0f));
                        return m;
                    }());

        CLSID png{};
        if (png_clsid(&png)) {
            std::wstring w;
            for (const char* p = out_png; *p; ++p) w += static_cast<wchar_t>(*p);
            if (sheet.Save(w.c_str(), &png, nullptr) != Gdiplus::Ok) {
                std::printf("save failed\n");
                rc = 1;
            }
        }
    }
    Gdiplus::GdiplusShutdown(tok);
    return rc;
}
