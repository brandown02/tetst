#define _WIN32_WINNT 0x0600
#include <algorithm>
using std::min;
using std::max;
#include <windows.h>
#include <objidl.h>
#include <gdiplus.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>

#include "music_ui.h"

struct MusicState {
    CRITICAL_SECTION lock;
    int lock_ready;
    ULONG_PTR gdiplus_token;

    char device_name[128];
    char title[256];
    char artist[256];
    char album[256];

    Gdiplus::Bitmap *cover_bmp;
    Gdiplus::Bitmap *blur_bg_bmp;

    int has_progress;
    double duration_sec;
    double base_elapsed_sec;
    ULONGLONG base_tick_ms;
};

static MusicState g_m;

static void add_round_rect(Gdiplus::GraphicsPath &path, float x, float y, float w, float h, float r) {
    float d = r * 2.0f;
    path.AddArc(x, y, d, d, 180.0f, 90.0f);
    path.AddArc(x + w - d, y, d, d, 270.0f, 90.0f);
    path.AddArc(x + w - d, y + h - d, d, d, 0.0f, 90.0f);
    path.AddArc(x, y + h - d, d, d, 90.0f, 90.0f);
    path.CloseFigure();
}

static Gdiplus::Bitmap *build_blurred_backdrop(Gdiplus::Bitmap *src) {
    if (!src) return NULL;
    const int BW = 32;
    const int BH = 32;
    Gdiplus::Bitmap *small_bmp = new Gdiplus::Bitmap(BW, BH, PixelFormat32bppARGB);
    if (small_bmp->GetLastStatus() != Gdiplus::Ok) {
        delete small_bmp;
        return NULL;
    }
    {
        Gdiplus::Graphics g(small_bmp);
        g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBilinear);
        g.DrawImage(src, 0, 0, BW, BH);
    }

    /* 2 pasadas de box blur 3x3 sobre 32x32 para fondo ambiental suave */
    Gdiplus::Rect rect(0, 0, BW, BH);
    Gdiplus::BitmapData bd;
    if (small_bmp->LockBits(&rect, Gdiplus::ImageLockModeRead | Gdiplus::ImageLockModeWrite, PixelFormat32bppARGB, &bd) == Gdiplus::Ok) {
        uint8_t tmp[BW * BH * 4];
        uint8_t *px = (uint8_t *)bd.Scan0;
        int stride = bd.Stride;
        for (int pass = 0; pass < 3; pass++) {
            for (int y = 0; y < BH; y++) {
                for (int x = 0; x < BW; x++) {
                    int b = 0, g = 0, r = 0, cnt = 0;
                    for (int dy = -2; dy <= 2; dy++) {
                        int yy = y + dy;
                        if (yy < 0) yy = 0;
                        if (yy >= BH) yy = BH - 1;
                        for (int dx = -2; dx <= 2; dx++) {
                            int xx = x + dx;
                            if (xx < 0) xx = 0;
                            if (xx >= BW) xx = BW - 1;
                            uint8_t *p = px + yy * stride + xx * 4;
                            b += p[0]; g += p[1]; r += p[2]; cnt++;
                        }
                    }
                    uint8_t *d = tmp + (y * BW + x) * 4;
                    d[0] = (uint8_t)(b / cnt);
                    d[1] = (uint8_t)(g / cnt);
                    d[2] = (uint8_t)(r / cnt);
                    d[3] = 255;
                }
            }
            for (int y = 0; y < BH; y++) {
                memcpy(px + y * stride, tmp + y * BW * 4, BW * 4);
            }
        }
        small_bmp->UnlockBits(&bd);
    }
    return small_bmp;
}

static void utf8_to_wide(const char *src, wchar_t *dst, int dst_cap) {
    if (!src || src[0] == '\0') {
        dst[0] = L'\0';
        return;
    }
    MultiByteToWideChar(CP_UTF8, 0, src, -1, dst, dst_cap);
    dst[dst_cap - 1] = L'\0';
}

static void format_mmss(double sec, int neg, wchar_t *out, int cap) {
    if (sec < 0.0) sec = 0.0;
    int total = (int)floor(sec + 0.5);
    int mins = total / 60;
    int secs = total % 60;
    if (neg) {
        swprintf(out, (size_t)cap, L"-%d:%02d", mins, secs);
    } else {
        swprintf(out, (size_t)cap, L"%d:%02d", mins, secs);
    }
}

extern "C" int music_ui_init(const char *device_name) {
    memset(&g_m, 0, sizeof(g_m));
    InitializeCriticalSection(&g_m.lock);
    g_m.lock_ready = 1;
    snprintf(g_m.device_name, sizeof(g_m.device_name), "%s", device_name ? device_name : "AirPlay");

    Gdiplus::GdiplusStartupInput si;
    if (Gdiplus::GdiplusStartup(&g_m.gdiplus_token, &si, NULL) != Gdiplus::Ok) {
        g_m.gdiplus_token = 0;
        return -1;
    }
    return 0;
}

extern "C" void music_ui_set_metadata(const char *title, const char *artist, const char *album) {
    if (!g_m.lock_ready) return;
    EnterCriticalSection(&g_m.lock);
    snprintf(g_m.title, sizeof(g_m.title), "%s", title ? title : "");
    snprintf(g_m.artist, sizeof(g_m.artist), "%s", artist ? artist : "");
    snprintf(g_m.album, sizeof(g_m.album), "%s", album ? album : "");
    LeaveCriticalSection(&g_m.lock);
}

extern "C" void music_ui_set_coverart(const uint8_t *img_bytes, int len) {
    if (!g_m.lock_ready || !g_m.gdiplus_token) return;

    Gdiplus::Bitmap *owned_cover = NULL;
    Gdiplus::Bitmap *owned_blur = NULL;

    if (img_bytes && len > 0) {
        HGLOBAL hmem = GlobalAlloc(GMEM_MOVEABLE, (SIZE_T)len);
        if (hmem) {
            void *ptr = GlobalLock(hmem);
            if (ptr) {
                memcpy(ptr, img_bytes, (size_t)len);
                GlobalUnlock(hmem);
            }
            IStream *stream = NULL;
            if (SUCCEEDED(CreateStreamOnHGlobal(hmem, TRUE, &stream)) && stream) {
                Gdiplus::Bitmap *tmp = Gdiplus::Bitmap::FromStream(stream, FALSE);
                if (tmp && tmp->GetLastStatus() == Gdiplus::Ok) {
                    int w = (int)tmp->GetWidth();
                    int h = (int)tmp->GetHeight();
                    if (w > 0 && h > 0) {
                        int dst_sz = 640;
                        owned_cover = new Gdiplus::Bitmap(dst_sz, dst_sz, PixelFormat32bppARGB);
                        if (owned_cover->GetLastStatus() == Gdiplus::Ok) {
                            Gdiplus::Graphics g(owned_cover);
                            g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
                            g.SetSmoothingMode(Gdiplus::SmoothingModeHighQuality);
                            int side = (w < h) ? w : h;
                            int sx = (w - side) / 2;
                            int sy = (h - side) / 2;
                            g.DrawImage(tmp, Gdiplus::Rect(0, 0, dst_sz, dst_sz), sx, sy, side, side, Gdiplus::UnitPixel);
                            owned_blur = build_blurred_backdrop(owned_cover);
                        } else {
                            delete owned_cover;
                            owned_cover = NULL;
                        }
                    }
                }
                delete tmp;
                stream->Release();
            } else {
                GlobalFree(hmem);
            }
        }
    }

    EnterCriticalSection(&g_m.lock);
    delete g_m.cover_bmp;
    delete g_m.blur_bg_bmp;
    g_m.cover_bmp = owned_cover;
    g_m.blur_bg_bmp = owned_blur;
    LeaveCriticalSection(&g_m.lock);
}

extern "C" void music_ui_set_progress(uint32_t start, uint32_t curr, uint32_t end) {
    if (!g_m.lock_ready) return;
    EnterCriticalSection(&g_m.lock);
    if (end > start) {
        g_m.duration_sec = (double)(end - start) / 44100.0;
        double el = (curr >= start) ? ((double)(curr - start) / 44100.0) : 0.0;
        if (el > g_m.duration_sec) el = g_m.duration_sec;
        g_m.base_elapsed_sec = el;
        g_m.base_tick_ms = GetTickCount64();
        g_m.has_progress = 1;
    } else {
        g_m.has_progress = 0;
    }
    LeaveCriticalSection(&g_m.lock);
}

extern "C" void music_ui_clear(void) {
    if (!g_m.lock_ready) return;
    EnterCriticalSection(&g_m.lock);
    g_m.title[0] = '\0';
    g_m.artist[0] = '\0';
    g_m.album[0] = '\0';
    g_m.has_progress = 0;
    delete g_m.cover_bmp; g_m.cover_bmp = NULL;
    delete g_m.blur_bg_bmp; g_m.blur_bg_bmp = NULL;
    LeaveCriticalSection(&g_m.lock);
}

extern "C" int music_ui_render_bgra(uint8_t *dst_bgra, int w, int h) {
    if (!dst_bgra || w <= 0 || h <= 0 || !g_m.lock_ready || !g_m.gdiplus_token) return -1;

    Gdiplus::Bitmap canvas(w, h, PixelFormat32bppARGB);
    if (canvas.GetLastStatus() != Gdiplus::Ok) return -1;

    Gdiplus::Graphics g(&canvas);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);
    g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);

    EnterCriticalSection(&g_m.lock);

    /* 1. Fondo ambiental difuminado (estilo Apple Music) */
    if (g_m.blur_bg_bmp) {
        g.DrawImage(g_m.blur_bg_bmp, -40, -40, w + 80, h + 80);
        Gdiplus::LinearGradientBrush tint(
            Gdiplus::Point(0, 0), Gdiplus::Point(0, h),
            Gdiplus::Color(125, 14, 14, 20),
            Gdiplus::Color(205, 10, 10, 14)
        );
        g.FillRectangle(&tint, 0, 0, w, h);
    } else {
        Gdiplus::LinearGradientBrush bg(
            Gdiplus::Point(0, 0), Gdiplus::Point(0, h),
            Gdiplus::Color(255, 42, 34, 56),
            Gdiplus::Color(255, 18, 18, 24)
        );
        g.FillRectangle(&bg, 0, 0, w, h);
    }

    float pad = (float)w * 0.105f;
    float cover_sz = (float)w - pad * 2.0f;
    float cover_x = pad;
    float cover_y = (float)h * 0.068f;
    float radius = cover_sz * 0.055f;

    /* 2. Sombra suave debajo de la portada */
    for (int i = 4; i >= 1; i--) {
        float exp_px = (float)i * 7.0f;
        Gdiplus::GraphicsPath sp;
        add_round_rect(sp, cover_x - exp_px * 0.35f, cover_y + (float)i * 6.0f,
                       cover_sz + exp_px * 0.7f, cover_sz + exp_px * 0.4f, radius + 4.0f);
        Gdiplus::SolidBrush sb(Gdiplus::Color((BYTE)(26 - i * 4), 0, 0, 0));
        g.FillPath(&sb, &sp);
    }

    /* 3. Portada redondeada (o icono musical si aun no llego la caratula) */
    Gdiplus::GraphicsPath clip_path;
    add_round_rect(clip_path, cover_x, cover_y, cover_sz, cover_sz, radius);
    Gdiplus::GraphicsState saved = g.Save();
    g.SetClip(&clip_path);
    if (g_m.cover_bmp) {
        g.DrawImage(g_m.cover_bmp, cover_x, cover_y, cover_sz, cover_sz);
    } else {
        Gdiplus::LinearGradientBrush card_bg(
            Gdiplus::PointF(cover_x, cover_y),
            Gdiplus::PointF(cover_x + cover_sz, cover_y + cover_sz),
            Gdiplus::Color(255, 250, 65, 95),
            Gdiplus::Color(255, 224, 38, 86)
        );
        g.FillRectangle(&card_bg, cover_x, cover_y, cover_sz, cover_sz);

        /* Nota musical minimalista centrada */
        Gdiplus::SolidBrush note_br(Gdiplus::Color(235, 255, 255, 255));
        float cx = cover_x + cover_sz * 0.5f;
        float cy = cover_y + cover_sz * 0.5f;
        g.FillEllipse(&note_br, cx - 95.0f, cy + 52.0f, 68.0f, 50.0f);
        g.FillEllipse(&note_br, cx + 32.0f, cy + 28.0f, 68.0f, 50.0f);
        g.FillRectangle(&note_br, cx - 41.0f, cy - 102.0f, 16.0f, 174.0f);
        g.FillRectangle(&note_br, cx + 86.0f, cy - 126.0f, 16.0f, 174.0f);
        Gdiplus::PointF beam[4] = {
            Gdiplus::PointF(cx - 41.0f, cy - 102.0f),
            Gdiplus::PointF(cx + 102.0f, cy - 126.0f),
            Gdiplus::PointF(cx + 102.0f, cy - 86.0f),
            Gdiplus::PointF(cx - 41.0f, cy - 62.0f)
        };
        g.FillPolygon(&note_br, beam, 4);
    }
    g.Restore(saved);

    Gdiplus::Pen border_pen(Gdiplus::Color(45, 255, 255, 255), 1.5f);
    g.DrawPath(&border_pen, &clip_path);

    /* 4. Titulo y Artista - Album */
    Gdiplus::FontFamily ff(L"Segoe UI");
    const Gdiplus::FontFamily *use_ff = (ff.GetLastStatus() == Gdiplus::Ok)
        ? &ff : Gdiplus::FontFamily::GenericSansSerif();

    Gdiplus::Font font_title(use_ff, 36.0f, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
    Gdiplus::Font font_sub(use_ff, 25.0f, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
    Gdiplus::Font font_time(use_ff, 19.0f, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
    Gdiplus::Font font_badge(use_ff, 17.0f, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);

    Gdiplus::StringFormat sf_left;
    sf_left.SetAlignment(Gdiplus::StringAlignmentNear);
    sf_left.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
    sf_left.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);

    Gdiplus::StringFormat sf_right;
    sf_right.SetAlignment(Gdiplus::StringAlignmentFar);
    sf_right.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);

    Gdiplus::StringFormat sf_center;
    sf_center.SetAlignment(Gdiplus::StringAlignmentCenter);
    sf_center.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);

    wchar_t w_title[256];
    if (g_m.title[0] != '\0') {
        utf8_to_wide(g_m.title, w_title, 256);
    } else {
        wcscpy(w_title, L"En reproducci\u00F3n");
    }

    char sub_utf8[540];
    if (g_m.artist[0] != '\0' && g_m.album[0] != '\0') {
        snprintf(sub_utf8, sizeof(sub_utf8), "%s \u2014 %s", g_m.artist, g_m.album);
    } else if (g_m.artist[0] != '\0') {
        snprintf(sub_utf8, sizeof(sub_utf8), "%s", g_m.artist);
    } else if (g_m.album[0] != '\0') {
        snprintf(sub_utf8, sizeof(sub_utf8), "%s", g_m.album);
    } else {
        snprintf(sub_utf8, sizeof(sub_utf8), "Audio AirPlay");
    }
    wchar_t w_sub[540];
    utf8_to_wide(sub_utf8, w_sub, 540);

    float text_y = cover_y + cover_sz + 38.0f;
    Gdiplus::SolidBrush br_white(Gdiplus::Color(250, 255, 255, 255));
    Gdiplus::SolidBrush br_sub(Gdiplus::Color(185, 255, 255, 255));
    Gdiplus::SolidBrush br_muted(Gdiplus::Color(145, 255, 255, 255));

    g.DrawString(w_title, -1, &font_title, Gdiplus::RectF(cover_x, text_y, cover_sz, 48.0f), &sf_left, &br_white);
    g.DrawString(w_sub, -1, &font_sub, Gdiplus::RectF(cover_x, text_y + 46.0f, cover_sz, 36.0f), &sf_left, &br_sub);

    /* 5. Barra de progreso estilo Apple Music */
    float bar_y = text_y + 106.0f;
    float bar_h = 8.0f;
    Gdiplus::GraphicsPath track_path;
    add_round_rect(track_path, cover_x, bar_y, cover_sz, bar_h, 4.0f);
    Gdiplus::SolidBrush br_track(Gdiplus::Color(60, 255, 255, 255));
    g.FillPath(&br_track, &track_path);

    if (g_m.has_progress && g_m.duration_sec > 0.5) {
        double dt = (double)(GetTickCount64() - g_m.base_tick_ms) / 1000.0;
        double el = g_m.base_elapsed_sec + dt;
        if (el < 0.0) el = 0.0;
        if (el > g_m.duration_sec) el = g_m.duration_sec;
        double frac = el / g_m.duration_sec;
        float fill_w = (float)(cover_sz * frac);
        if (fill_w < bar_h) fill_w = bar_h;

        Gdiplus::GraphicsPath fill_path;
        add_round_rect(fill_path, cover_x, bar_y, fill_w, bar_h, 4.0f);
        Gdiplus::SolidBrush br_fill(Gdiplus::Color(230, 255, 255, 255));
        g.FillPath(&br_fill, &fill_path);

        wchar_t t_left[32], t_right[32];
        format_mmss(el, 0, t_left, 32);
        format_mmss(g_m.duration_sec - el, 1, t_right, 32);
        g.DrawString(t_left, -1, &font_time, Gdiplus::RectF(cover_x, bar_y + 16.0f, 120.0f, 28.0f), &sf_left, &br_muted);
        g.DrawString(t_right, -1, &font_time, Gdiplus::RectF(cover_x + cover_sz - 120.0f, bar_y + 16.0f, 120.0f, 28.0f), &sf_right, &br_muted);
    }

    /* 6. Etiqueta inferior sutil */
    char badge_utf8[180];
    snprintf(badge_utf8, sizeof(badge_utf8), "AirPlay  \u2022  %s", g_m.device_name);
    wchar_t w_badge[180];
    utf8_to_wide(badge_utf8, w_badge, 180);
    g.DrawString(w_badge, -1, &font_badge, Gdiplus::RectF(cover_x, (float)h - 46.0f, cover_sz, 26.0f), &sf_center, &br_muted);

    LeaveCriticalSection(&g_m.lock);

    Gdiplus::Rect lock_rc(0, 0, w, h);
    Gdiplus::BitmapData bd;
    if (canvas.LockBits(&lock_rc, Gdiplus::ImageLockModeRead, PixelFormat32bppARGB, &bd) != Gdiplus::Ok) {
        return -1;
    }
    for (int y = 0; y < h; y++) {
        memcpy(dst_bgra + (size_t)y * (size_t)w * 4,
               (const uint8_t *)bd.Scan0 + (intptr_t)y * (intptr_t)bd.Stride,
               (size_t)w * 4);
    }
    canvas.UnlockBits(&bd);
    return 0;
}

extern "C" void music_ui_destroy(void) {
    if (g_m.lock_ready) {
        EnterCriticalSection(&g_m.lock);
        delete g_m.cover_bmp; g_m.cover_bmp = NULL;
        delete g_m.blur_bg_bmp; g_m.blur_bg_bmp = NULL;
        LeaveCriticalSection(&g_m.lock);
        DeleteCriticalSection(&g_m.lock);
        g_m.lock_ready = 0;
    }
    if (g_m.gdiplus_token) {
        Gdiplus::GdiplusShutdown(g_m.gdiplus_token);
        g_m.gdiplus_token = 0;
    }
}