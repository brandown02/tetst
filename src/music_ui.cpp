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
#include <vector>
#include <string>

#include "music_ui.h"
#include "lyrics_client.h"

#define PILL_MIN_MS (-1000.0f)
#define PILL_MAX_MS (5000.0f)

enum MusicView {
    VIEW_PLAYER = 0,
    VIEW_LYRICS = 1,
    VIEW_QUEUE  = 2
};

struct LyricLine {
    double time_sec;
    std::wstring text;
    float height;
    float cur_y;
    float focus;
};

struct HistoryTrack {
    std::wstring title;
    std::wstring artist;
};

struct MusicState {
    CRITICAL_SECTION lock;
    int lock_ready;
    ULONG_PTR gdiplus_token;
    MusicRedrawNotifyCb on_redraw;

    char device_name[128];
    char title[256];
    char artist[256];
    char album[256];

    Gdiplus::Bitmap *cover_large_bmp;
    Gdiplus::Bitmap *cover_mini_bmp;
    Gdiplus::Bitmap *blur_bg_bmp;
    uint8_t *bg_cache_bgra;
    int bg_cache_dirty;

    int has_progress;
    double duration_sec;
    double current_elapsed_sec;
    double last_elapsed_time;
    ULONGLONG track_changed_ms;
    ULONGLONG optimistic_until_ms;
    ULONGLONG seek_lock_until_ms;
    ULONGLONG vol_lock_until_ms;
    int is_playing;

    int view_mode;
    int hover_btn;
    int pressed_btn;

    /* Fisica de resorte criticamente amortiguado para transiciones tipo iOS */
    float panel_t;
    float panel_v;
    float lyrics_alpha;
    float queue_alpha;

    /* Barra de progreso interactiva */
    int dragging_seek;
    float seek_preview_frac;
    float seek_expand;

    /* Barra de volumen interactiva */
    float volume_frac;
    int dragging_vol;
    float vol_expand;

    /* Pildora vertical estilo volumen iOS para retraso de letra */
    int dragging_pill;
    int pill_hovered;
    float pill_expand;
    ULONGLONG pill_active_until_ms;

    int lyrics_gen;
    int lyrics_loading;
    int lyrics_synced;
    int lyrics_offset_ms;
    std::vector<LyricLine> lyrics;
    int lyrics_measured;
    float lyrics_scroll_offset;
    int scroll_initialized;
    double last_anim_time;
    int is_animating;

    std::vector<HistoryTrack> history;
    float queue_scroll_offset;
};

static MusicState g_m;

static double qpc_sec(void) {
    static LARGE_INTEGER freq = {0};
    if (freq.QuadPart == 0) QueryPerformanceFrequency(&freq);
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return (double)now.QuadPart / (double)freq.QuadPart;
}

static inline float clamp_f(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline float lerp_f(float a, float b, float t) {
    return a + (b - a) * t;
}

static std::wstring utf8_to_wstr(const char *src) {
    if (!src || src[0] == '\0') return std::wstring();
    int need = MultiByteToWideChar(CP_UTF8, 0, src, -1, NULL, 0);
    if (need <= 1) return std::wstring();
    std::wstring out((size_t)need - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, src, -1, &out[0], need);
    return out;
}

static void add_round_rect(Gdiplus::GraphicsPath &path, float x, float y, float w, float h, float r) {
    if (w <= 0.0f || h <= 0.0f) return;
    if (r * 2.0f > w) r = w * 0.5f;
    if (r * 2.0f > h) r = h * 0.5f;
    float d = r * 2.0f;
    path.AddArc(x, y, d, d, 180.0f, 90.0f);
    path.AddArc(x + w - d, y, d, d, 270.0f, 90.0f);
    path.AddArc(x + w - d, y + h - d, d, d, 0.0f, 90.0f);
    path.AddArc(x, y + h - d, d, d, 90.0f, 90.0f);
    path.CloseFigure();
}

static Gdiplus::Bitmap *bake_rounded_cover(Gdiplus::Bitmap *src, int dst_sz, float radius) {
    if (!src || dst_sz <= 0) return NULL;
    int w = (int)src->GetWidth();
    int h = (int)src->GetHeight();
    if (w <= 0 || h <= 0) return NULL;

    Gdiplus::Bitmap *out = new Gdiplus::Bitmap(dst_sz, dst_sz, PixelFormat32bppARGB);
    if (out->GetLastStatus() != Gdiplus::Ok) {
        delete out;
        return NULL;
    }

    Gdiplus::Graphics g(out);
    g.Clear(Gdiplus::Color(0, 0, 0, 0));
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
    g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);

    Gdiplus::GraphicsPath clip;
    add_round_rect(clip, 0.5f, 0.5f, (float)dst_sz - 1.0f, (float)dst_sz - 1.0f, radius);
    Gdiplus::GraphicsState st = g.Save();
    g.SetClip(&clip);

    int side = (w < h) ? w : h;
    int sx = (w - side) / 2;
    int sy = (h - side) / 2;
    g.DrawImage(src, Gdiplus::Rect(0, 0, dst_sz, dst_sz), sx, sy, side, side, Gdiplus::UnitPixel);
    g.Restore(st);

    Gdiplus::Pen rim(Gdiplus::Color(42, 255, 255, 255), 1.2f);
    g.DrawPath(&rim, &clip);
    return out;
}

static Gdiplus::Bitmap *build_blurred_backdrop(Gdiplus::Bitmap *src) {
    if (!src) return NULL;
    const int BW = 36;
    const int BH = 36;
    Gdiplus::Bitmap *small_bmp = new Gdiplus::Bitmap(BW, BH, PixelFormat32bppARGB);
    if (small_bmp->GetLastStatus() != Gdiplus::Ok) {
        delete small_bmp;
        return NULL;
    }
    {
        Gdiplus::Graphics g(small_bmp);
        g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBilinear);
        g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
        int w = (int)src->GetWidth(), h = (int)src->GetHeight();
        int side = (w < h) ? w : h;
        g.DrawImage(src, Gdiplus::Rect(0, 0, BW, BH), (w - side) / 2, (h - side) / 2, side, side, Gdiplus::UnitPixel);
    }

    Gdiplus::Rect rect(0, 0, BW, BH);
    Gdiplus::BitmapData bd;
    if (small_bmp->LockBits(&rect, Gdiplus::ImageLockModeRead | Gdiplus::ImageLockModeWrite, PixelFormat32bppARGB, &bd) == Gdiplus::Ok) {
        uint8_t tmp[BW * BH * 4];
        uint8_t *px = (uint8_t *)bd.Scan0;
        int stride = bd.Stride;
        for (int pass = 0; pass < 4; pass++) {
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

static void rebuild_bg_cache_locked(int w, int h) {
    if (!g_m.bg_cache_bgra) {
        g_m.bg_cache_bgra = (uint8_t *)malloc((size_t)w * (size_t)h * 4);
        if (!g_m.bg_cache_bgra) return;
    }

    Gdiplus::Bitmap bg_bmp(w, h, w * 4, PixelFormat32bppARGB, g_m.bg_cache_bgra);
    Gdiplus::Graphics g(&bg_bmp);
    g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
    g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);

    if (g_m.blur_bg_bmp) {
        Gdiplus::ImageAttributes ia;
        ia.SetWrapMode(Gdiplus::WrapModeTileFlipXY);
        int bw = (int)g_m.blur_bg_bmp->GetWidth();
        int bh = (int)g_m.blur_bg_bmp->GetHeight();
        g.DrawImage(g_m.blur_bg_bmp,
                    Gdiplus::Rect(0, 0, w, h),
                    2, 2, bw - 4, bh - 4,
                    Gdiplus::UnitPixel, &ia);

        Gdiplus::LinearGradientBrush tint(
            Gdiplus::Point(0, 0), Gdiplus::Point(0, h),
            Gdiplus::Color(145, 16, 17, 20),
            Gdiplus::Color(222, 11, 12, 15)
        );
        g.FillRectangle(&tint, 0, 0, w, h);
    } else {
        Gdiplus::LinearGradientBrush bg(
            Gdiplus::Point(0, 0), Gdiplus::Point(0, h),
            Gdiplus::Color(255, 38, 36, 46),
            Gdiplus::Color(255, 16, 16, 20)
        );
        g.FillRectangle(&bg, 0, 0, w, h);
    }
    g_m.bg_cache_dirty = 0;
}

static void format_mmss(double sec, int neg, wchar_t *out, int cap) {
    if (sec < 0.0) sec = 0.0;
    int total = (int)floor(sec + 0.5);
    int mins = total / 60;
    int secs = total % 60;
    if (neg) swprintf(out, (size_t)cap, L"-%d:%02d", mins, secs);
    else     swprintf(out, (size_t)cap, L"%d:%02d", mins, secs);
}

static void parse_lyrics_lines(int is_synced, const char *raw, std::vector<LyricLine> &out) {
    out.clear();
    if (!raw || raw[0] == '\0') return;

    const char *p = raw;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        std::string line(p, len);
        if (!line.empty() && line.back() == '\r') line.pop_back();

        if (is_synced) {
            int mins = 0;
            double secs = 0.0;
            const char *br = strchr(line.c_str(), ']');
            if (line.size() > 6 && line[0] == '[' && br != NULL &&
                sscanf(line.c_str() + 1, "%d:%lf", &mins, &secs) == 2) {
                const char *txt = br + 1;
                while (*txt == ' ') txt++;
                if (*txt != '\0') {
                    LyricLine ll;
                    ll.time_sec = mins * 60.0 + secs;
                    ll.text = utf8_to_wstr(txt);
                    ll.height = 44.0f;
                    ll.cur_y = 0.0f;
                    ll.focus = 0.0f;
                    if (!ll.text.empty()) out.push_back(ll);
                }
            }
        } else {
            LyricLine ll;
            ll.time_sec = -1.0;
            ll.text = utf8_to_wstr(line.c_str());
            ll.height = 30.0f;
            ll.cur_y = 0.0f;
            ll.focus = 0.0f;
            out.push_back(ll);
        }

        if (!nl) break;
        p = nl + 1;
    }
}

static void on_lyrics_loaded(int generation, int is_synced, const char *raw_text) {
    if (!g_m.lock_ready) return;
    int notify = 0;
    EnterCriticalSection(&g_m.lock);
    if (generation == g_m.lyrics_gen) {
        g_m.lyrics_loading = 0;
        g_m.lyrics_synced = is_synced;
        g_m.lyrics_measured = 0;
        g_m.lyrics_scroll_offset = 0.0f;
        g_m.scroll_initialized = 0;
        g_m.is_animating = 1;
        parse_lyrics_lines(is_synced, raw_text, g_m.lyrics);
        notify = (g_m.view_mode == VIEW_LYRICS);
    }
    LeaveCriticalSection(&g_m.lock);
    if (notify && g_m.on_redraw) {
        g_m.on_redraw();
    }
}

static double get_elapsed_locked(void) {
    double now = qpc_sec();
    if (g_m.has_progress && g_m.is_playing && !g_m.dragging_seek && g_m.last_elapsed_time > 0.0) {
        double dt = now - g_m.last_elapsed_time;
        if (dt > 0.0 && dt < 5.0) {
            g_m.current_elapsed_sec += dt;
            if (g_m.current_elapsed_sec > g_m.duration_sec) {
                g_m.current_elapsed_sec = g_m.duration_sec;
            }
        }
    }
    g_m.last_elapsed_time = now;
    return g_m.current_elapsed_sec;
}

static void get_chrome_y_locked(float *bar_y, float *trans_y, float *vol_y, float *bot_y) {
    float p = g_m.panel_t;
    if (bar_y)   *bar_y   = lerp_f(624.0f, 672.0f, p);
    if (trans_y) *trans_y = lerp_f(724.0f, 748.0f, p);
    if (vol_y)   *vol_y   = lerp_f(812.0f, 822.0f, p);
    if (bot_y)   *bot_y   = 898.0f;
}

static int pill_offset_from_y(float vy) {
    float top = 263.0f;
    float bot = 493.0f;
    float frac = 1.0f - clamp_f((vy - top) / (bot - top), 0.0f, 1.0f);
    int ms = (int)lround((PILL_MIN_MS + frac * (PILL_MAX_MS - PILL_MIN_MS)) / 50.0f) * 50;
    if (ms < (int)PILL_MIN_MS) ms = (int)PILL_MIN_MS;
    if (ms > (int)PILL_MAX_MS) ms = (int)PILL_MAX_MS;
    return ms;
}

static int hit_test_control_locked(float vx, float vy) {
    float bar_y = 0.0f, ty = 0.0f, vol_y = 0.0f, by = 0.0f;
    get_chrome_y_locked(&bar_y, &ty, &vol_y, &by);

    /* Pildora vertical de retraso en el borde derecho (solo en Letras) */
    if (g_m.view_mode == VIEW_LYRICS && g_m.lyrics_alpha > 0.25f) {
        float hit_left = lerp_f((float)MUSIC_UI_W - 34.0f, (float)MUSIC_UI_W - 58.0f, g_m.pill_expand);
        if (vx >= hit_left && vx <= (float)MUSIC_UI_W && vy >= 245.0f && vy <= 515.0f) {
            return MUSIC_ACT_OFFSET_PILL;
        }
    }

    /* Barra de progreso interactiva */
    if (g_m.has_progress && g_m.duration_sec > 0.5) {
        if (vx >= 28.0f && vx <= 512.0f && fabsf(vy - (bar_y + 4.0f)) <= 20.0f) {
            return MUSIC_ACT_SEEK;
        }
    }

    /* Botones de transporte (<<  ||  >>) */
    float dy_t = vy - ty;
    float dx_prev = vx - 134.0f;
    if (dx_prev * dx_prev + dy_t * dy_t <= 38.0f * 38.0f) return MUSIC_ACT_PREV;

    float dx_play = vx - 270.0f;
    if (dx_play * dx_play + dy_t * dy_t <= 44.0f * 44.0f) return MUSIC_ACT_PLAYPAUSE;

    float dx_next = vx - 406.0f;
    if (dx_next * dx_next + dy_t * dy_t <= 38.0f * 38.0f) return MUSIC_ACT_NEXT;

    /* Barra de volumen interactiva (con altavoces izq/der) */
    if (vx >= 32.0f && vx <= 508.0f && fabsf(vy - vol_y) <= 22.0f) {
        return MUSIC_ACT_VOLUME;
    }

    /* Barra inferior: Letra (izq) y Cola/Historial (der) */
    if (fabsf(vy - by) <= 28.0f) {
        if (fabsf(vx - 104.0f) <= 44.0f) return MUSIC_ACT_LYRICS;
        if (fabsf(vx - 436.0f) <= 44.0f) return MUSIC_ACT_QUEUE;
    }
    return MUSIC_ACT_NONE;
}

static void draw_prev_icon(Gdiplus::Graphics &g, float cx, float cy, Gdiplus::Color col) {
    Gdiplus::SolidBrush br(col);
    Gdiplus::PointF t1[3] = {
        Gdiplus::PointF(cx - 21.0f, cy),
        Gdiplus::PointF(cx + 1.0f,  cy - 14.0f),
        Gdiplus::PointF(cx + 1.0f,  cy + 14.0f)
    };
    Gdiplus::PointF t2[3] = {
        Gdiplus::PointF(cx + 1.0f,  cy),
        Gdiplus::PointF(cx + 23.0f, cy - 14.0f),
        Gdiplus::PointF(cx + 23.0f, cy + 14.0f)
    };
    g.FillPolygon(&br, t1, 3);
    g.FillPolygon(&br, t2, 3);
}

static void draw_next_icon(Gdiplus::Graphics &g, float cx, float cy, Gdiplus::Color col) {
    Gdiplus::SolidBrush br(col);
    Gdiplus::PointF t1[3] = {
        Gdiplus::PointF(cx - 23.0f, cy - 14.0f),
        Gdiplus::PointF(cx - 1.0f,  cy),
        Gdiplus::PointF(cx - 23.0f, cy + 14.0f)
    };
    Gdiplus::PointF t2[3] = {
        Gdiplus::PointF(cx - 1.0f,  cy - 14.0f),
        Gdiplus::PointF(cx + 21.0f, cy),
        Gdiplus::PointF(cx - 1.0f,  cy + 14.0f)
    };
    g.FillPolygon(&br, t1, 3);
    g.FillPolygon(&br, t2, 3);
}

static void draw_play_pause_icon(Gdiplus::Graphics &g, float cx, float cy, int is_playing, Gdiplus::Color col) {
    Gdiplus::SolidBrush br(col);
    if (is_playing) {
        Gdiplus::GraphicsPath p1, p2;
        add_round_rect(p1, cx - 17.5f, cy - 21.0f, 12.0f, 42.0f, 3.5f);
        add_round_rect(p2, cx + 5.5f,  cy - 21.0f, 12.0f, 42.0f, 3.5f);
        g.FillPath(&br, &p1);
        g.FillPath(&br, &p2);
    } else {
        Gdiplus::PointF tri[3] = {
            Gdiplus::PointF(cx - 13.0f, cy - 21.0f),
            Gdiplus::PointF(cx + 21.0f, cy),
            Gdiplus::PointF(cx - 13.0f, cy + 21.0f)
        };
        g.FillPolygon(&br, tri, 3);
    }
}

static void draw_speaker_icon(Gdiplus::Graphics &g, float cx, float cy, int waves, Gdiplus::Color col) {
    Gdiplus::SolidBrush br(col);
    float sx = waves ? (cx - 5.5f) : cx;
    Gdiplus::PointF body[6] = {
        Gdiplus::PointF(sx - 6.5f, cy - 3.2f),
        Gdiplus::PointF(sx - 2.2f, cy - 3.2f),
        Gdiplus::PointF(sx + 2.8f, cy - 7.8f),
        Gdiplus::PointF(sx + 2.8f, cy + 7.8f),
        Gdiplus::PointF(sx - 2.2f, cy + 3.2f),
        Gdiplus::PointF(sx - 6.5f, cy + 3.2f)
    };
    g.FillPolygon(&br, body, 6);

    if (waves > 0) {
        Gdiplus::Pen pen(col, 1.8f);
        pen.SetStartCap(Gdiplus::LineCapRound);
        pen.SetEndCap(Gdiplus::LineCapRound);
        for (int i = 0; i < waves; i++) {
            float r = 4.6f + (float)i * 3.4f;
            g.DrawArc(&pen, sx + 2.2f - r, cy - r, r * 2.0f, r * 2.0f, -42.0f, 84.0f);
        }
    }
}

static void draw_lyrics_icon(Gdiplus::Graphics &g, float cx, float cy, int active, int hovered) {
    if (active || hovered) {
        Gdiplus::GraphicsPath pill;
        add_round_rect(pill, cx - 28.0f, cy - 20.0f, 56.0f, 40.0f, 12.0f);
        Gdiplus::SolidBrush pbr(active ? Gdiplus::Color(238, 255, 255, 255) : Gdiplus::Color(40, 255, 255, 255));
        g.FillPath(&pbr, &pill);
    }

    Gdiplus::Color fg = active ? Gdiplus::Color(255, 22, 22, 26) : Gdiplus::Color(210, 255, 255, 255);
    Gdiplus::Pen pen(fg, 2.3f);
    pen.SetLineJoin(Gdiplus::LineJoinRound);
    pen.SetStartCap(Gdiplus::LineCapRound);
    pen.SetEndCap(Gdiplus::LineCapRound);

    float x = cx - 14.5f, y = cy - 12.0f, w = 29.0f, h = 20.5f, r = 5.0f, d = r * 2.0f;
    Gdiplus::GraphicsPath bubble;
    bubble.AddArc(x + w - d, y + h - d, d, d, 0.0f, 90.0f);
    bubble.AddLine(x + w - r, y + h, x + 11.0f, y + h);
    bubble.AddLine(x + 11.0f, y + h, x + 4.5f, y + h + 5.5f);
    bubble.AddLine(x + 4.5f, y + h + 5.5f, x + 5.5f, y + h);
    bubble.AddArc(x, y + h - d, d, d, 90.0f, 90.0f);
    bubble.AddArc(x, y, d, d, 180.0f, 90.0f);
    bubble.AddArc(x + w - d, y, d, d, 270.0f, 90.0f);
    bubble.CloseFigure();
    g.DrawPath(&pen, &bubble);

    Gdiplus::SolidBrush qbr(fg);
    Gdiplus::Pen qpen(fg, 2.0f);
    qpen.SetStartCap(Gdiplus::LineCapRound);
    qpen.SetEndCap(Gdiplus::LineCapRound);
    float qxs[2] = { cx - 4.2f, cx + 4.0f };
    float qy = cy - 3.6f;
    for (int i = 0; i < 2; i++) {
        float qx = qxs[i];
        g.FillEllipse(&qbr, qx - 2.4f, qy - 2.4f, 4.8f, 4.8f);
        g.DrawArc(&qpen, qx - 4.2f, qy - 2.2f, 6.2f, 8.2f, -15.0f, 115.0f);
    }
}

static void draw_queue_icon(Gdiplus::Graphics &g, float cx, float cy, int active, int hovered) {
    if (active || hovered) {
        Gdiplus::GraphicsPath pill;
        add_round_rect(pill, cx - 28.0f, cy - 20.0f, 56.0f, 40.0f, 12.0f);
        Gdiplus::SolidBrush pbr(active ? Gdiplus::Color(238, 255, 255, 255) : Gdiplus::Color(40, 255, 255, 255));
        g.FillPath(&pbr, &pill);
    }
    Gdiplus::Color fg = active ? Gdiplus::Color(255, 22, 22, 26) : Gdiplus::Color(210, 255, 255, 255);
    Gdiplus::SolidBrush br(fg);
    Gdiplus::Pen pen(fg, 2.5f);
    pen.SetStartCap(Gdiplus::LineCapRound);
    pen.SetEndCap(Gdiplus::LineCapRound);

    float ys[3] = { cy - 8.5f, cy, cy + 8.5f };
    for (int i = 0; i < 3; i++) {
        g.FillEllipse(&br, cx - 14.0f, ys[i] - 2.2f, 4.4f, 4.4f);
        g.DrawLine(&pen, cx - 5.5f, ys[i], cx + 14.0f, ys[i]);
    }
}

static void draw_airplay_mini_icon(Gdiplus::Graphics &g, float cx, float cy, Gdiplus::Color col) {
    Gdiplus::Pen pen(col, 2.0f);
    pen.SetStartCap(Gdiplus::LineCapRound);
    pen.SetEndCap(Gdiplus::LineCapRound);
    float x = cx - 11.0f, y = cy - 9.0f, w = 22.0f, h = 14.5f;
    Gdiplus::GraphicsPath fp;
    fp.AddLine(cx - 4.2f, y + h, x + 2.5f, y + h);
    fp.AddArc(x, y + h - 5.0f, 5.0f, 5.0f, 90.0f, 90.0f);
    fp.AddArc(x, y, 5.0f, 5.0f, 180.0f, 90.0f);
    fp.AddArc(x + w - 5.0f, y, 5.0f, 5.0f, 270.0f, 90.0f);
    fp.AddArc(x + w - 5.0f, y + h - 5.0f, 5.0f, 5.0f, 0.0f, 90.0f);
    fp.AddLine(x + w - 2.5f, y + h, cx + 4.2f, y + h);
    g.DrawPath(&pen, &fp);

    Gdiplus::SolidBrush br(col);
    Gdiplus::PointF tri[3] = {
        Gdiplus::PointF(cx, y + h - 2.0f),
        Gdiplus::PointF(cx - 6.2f, y + h + 6.2f),
        Gdiplus::PointF(cx + 6.2f, y + h + 6.2f)
    };
    g.FillPolygon(&br, tri, 3);
}

static void draw_cover_art_fast(Gdiplus::Graphics &g, float x, float y, float sz, float p) {
    /* Sombra ligera solo en vista principal (se desvanece rapido al animar) */
    float sh_a = clamp_f(1.0f - p * 2.2f, 0.0f, 1.0f);
    if (sh_a > 0.02f) {
        Gdiplus::GraphicsPath sp;
        add_round_rect(sp, x - 4.0f, y + 10.0f, sz + 8.0f, sz + 4.0f, 22.0f);
        Gdiplus::SolidBrush sb(Gdiplus::Color((BYTE)(52.0f * sh_a), 0, 0, 0));
        g.FillPath(&sb, &sp);
    }

    if (g_m.cover_large_bmp) {
        int in_motion = (p > 0.004f && p < 0.996f);
        Gdiplus::Bitmap *bmp = (p >= 0.996f && g_m.cover_mini_bmp) ? g_m.cover_mini_bmp : g_m.cover_large_bmp;
        /* Bilinear simple durante el movimiento evita tirones de CPU en GDI+ */
        g.SetInterpolationMode(in_motion ? Gdiplus::InterpolationModeBilinear : Gdiplus::InterpolationModeHighQualityBilinear);
        g.DrawImage(bmp, x, y, sz, sz);
        return;
    }

    /* Fallback si aun no llego la portada */
    float rad = lerp_f(20.0f, 10.0f, p);
    Gdiplus::GraphicsPath clip_path;
    add_round_rect(clip_path, x, y, sz, sz, rad);
    Gdiplus::GraphicsState saved = g.Save();
    g.SetClip(&clip_path);
    Gdiplus::LinearGradientBrush card_bg(
        Gdiplus::PointF(x, y), Gdiplus::PointF(x + sz, y + sz),
        Gdiplus::Color(255, 250, 65, 95), Gdiplus::Color(255, 224, 38, 86)
    );
    g.FillRectangle(&card_bg, x, y, sz, sz);

    Gdiplus::SolidBrush note_br(Gdiplus::Color(235, 255, 255, 255));
    float cx = x + sz * 0.5f, cy = y + sz * 0.5f;
    float sc = sz / 560.0f;
    g.FillEllipse(&note_br, cx - 80.0f * sc, cy + 44.0f * sc, 58.0f * sc, 42.0f * sc);
    g.FillEllipse(&note_br, cx + 26.0f * sc, cy + 24.0f * sc, 58.0f * sc, 42.0f * sc);
    g.FillRectangle(&note_br, cx - 34.0f * sc, cy - 86.0f * sc, 14.0f * sc, 146.0f * sc);
    g.FillRectangle(&note_br, cx + 72.0f * sc, cy - 106.0f * sc, 14.0f * sc, 146.0f * sc);
    Gdiplus::PointF beam[4] = {
        Gdiplus::PointF(cx - 34.0f * sc, cy - 86.0f * sc),
        Gdiplus::PointF(cx + 86.0f * sc, cy - 106.0f * sc),
        Gdiplus::PointF(cx + 86.0f * sc, cy - 72.0f * sc),
        Gdiplus::PointF(cx - 34.0f * sc, cy - 52.0f * sc)
    };
    g.FillPolygon(&note_br, beam, 4);
    g.Restore(saved);
}

static void draw_offset_pill(Gdiplus::Graphics &g, int w, float alpha_mul, const Gdiplus::FontFamily *uff) {
    if (alpha_mul <= 0.02f) return;
    float e = g_m.pill_expand;
    float pw = lerp_f(6.5f, 28.0f, e);
    float ph = lerp_f(96.0f, 230.0f, e);
    float cy = 378.0f;
    float px = (float)w - lerp_f(11.0f, 42.0f, e);
    float py = cy - ph * 0.5f;
    float rad = pw * 0.5f;

    Gdiplus::GraphicsPath track;
    add_round_rect(track, px, py, pw, ph, rad);

    BYTE bg_a = (BYTE)(lerp_f(72.0f, 68.0f, e) * alpha_mul);
    Gdiplus::SolidBrush tr_br(Gdiplus::Color(bg_a, 255, 255, 255));
    g.FillPath(&tr_br, &track);

    float frac = clamp_f(((float)g_m.lyrics_offset_ms - PILL_MIN_MS) / (PILL_MAX_MS - PILL_MIN_MS), 0.0f, 1.0f);
    float fill_h = ph * frac;
    if (fill_h > 1.0f) {
        Gdiplus::GraphicsState saved = g.Save();
        g.SetClip(&track);
        BYTE fg_a = (BYTE)(lerp_f(120.0f, 238.0f, e) * alpha_mul);
        Gdiplus::SolidBrush fl_br(Gdiplus::Color(fg_a, 255, 255, 255));
        g.FillRectangle(&fl_br, px, py + ph - fill_h, pw, fill_h + 1.0f);
        g.Restore(saved);
    }

    if (e > 0.12f) {
        Gdiplus::Pen rim(Gdiplus::Color((BYTE)(55.0f * e * alpha_mul), 255, 255, 255), 1.0f);
        g.DrawPath(&rim, &track);

        wchar_t lbl[32];
        float sec = (float)g_m.lyrics_offset_ms / 1000.0f;
        swprintf(lbl, 32, (sec >= 0.0f) ? L"+%.1fs" : L"%.1fs", sec);

        float bw = 60.0f, bh = 26.0f;
        float bx = px - bw - 10.0f;
        float by = clamp_f(py + ph - fill_h - bh * 0.5f, py, py + ph - bh);

        Gdiplus::GraphicsPath bp;
        add_round_rect(bp, bx, by, bw, bh, 8.0f);
        Gdiplus::SolidBrush bbg(Gdiplus::Color((BYTE)(185.0f * e * alpha_mul), 16, 16, 20));
        g.FillPath(&bbg, &bp);
        Gdiplus::Pen bpen(Gdiplus::Color((BYTE)(50.0f * e * alpha_mul), 255, 255, 255), 1.0f);
        g.DrawPath(&bpen, &bp);

        Gdiplus::Font f_lbl(uff, 13.5f, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
        Gdiplus::SolidBrush btxt(Gdiplus::Color((BYTE)(245.0f * e * alpha_mul), 255, 255, 255));
        Gdiplus::StringFormat sf;
        sf.SetAlignment(Gdiplus::StringAlignmentCenter);
        sf.SetLineAlignment(Gdiplus::StringAlignmentCenter);
        g.DrawString(lbl, -1, &f_lbl, Gdiplus::RectF(bx, by, bw, bh), &sf, &btxt);
    }
}

extern "C" int music_ui_init(const char *device_name, MusicRedrawNotifyCb on_redraw) {
    g_m.lock_ready = 0;
    InitializeCriticalSection(&g_m.lock);
    g_m.lock_ready = 1;
    g_m.on_redraw = on_redraw;
    g_m.is_playing = 1;
    g_m.optimistic_until_ms = 0;
    g_m.seek_lock_until_ms = 0;
    g_m.vol_lock_until_ms = 0;
    g_m.track_changed_ms = 0;
    g_m.view_mode = VIEW_PLAYER;
    g_m.hover_btn = MUSIC_ACT_NONE;
    g_m.pressed_btn = MUSIC_ACT_NONE;
    g_m.panel_t = 0.0f;
    g_m.panel_v = 0.0f;
    g_m.lyrics_alpha = 0.0f;
    g_m.queue_alpha = 0.0f;
    g_m.dragging_seek = 0;
    g_m.seek_preview_frac = 0.0f;
    g_m.seek_expand = 0.0f;
    g_m.volume_frac = 1.0f;
    g_m.dragging_vol = 0;
    g_m.vol_expand = 0.0f;
    g_m.dragging_pill = 0;
    g_m.pill_hovered = 0;
    g_m.pill_expand = 0.0f;
    g_m.pill_active_until_ms = 0;
    g_m.cover_large_bmp = NULL;
    g_m.cover_mini_bmp = NULL;
    g_m.blur_bg_bmp = NULL;
    g_m.bg_cache_bgra = NULL;
    g_m.bg_cache_dirty = 1;
    g_m.has_progress = 0;
    g_m.last_elapsed_time = 0.0;
    g_m.lyrics_gen = 0;
    g_m.lyrics_loading = 0;
    g_m.lyrics_synced = 0;
    g_m.lyrics_measured = 0;
    g_m.lyrics_offset_ms = 2200;
    g_m.lyrics_scroll_offset = 0.0f;
    g_m.scroll_initialized = 0;
    g_m.last_anim_time = 0.0;
    g_m.is_animating = 0;
    g_m.queue_scroll_offset = 0.0f;
    snprintf(g_m.device_name, sizeof(g_m.device_name), "%s", device_name ? device_name : "AirPlay");

    Gdiplus::GdiplusStartupInput si;
    if (Gdiplus::GdiplusStartup(&g_m.gdiplus_token, &si, NULL) != Gdiplus::Ok) {
        g_m.gdiplus_token = 0;
        return -1;
    }
    return 0;
}

extern "C" int music_ui_set_metadata(const char *title, const char *artist, const char *album) {
    if (!g_m.lock_ready) return 0;
    const char *nt = title ? title : "";
    const char *na = artist ? artist : "";
    const char *nal = album ? album : "";

    int changed = 0;
    int gen_to_fetch = 0;

    EnterCriticalSection(&g_m.lock);
    if (strcmp(g_m.title, nt) != 0 || strcmp(g_m.artist, na) != 0 || strcmp(g_m.album, nal) != 0) {
        changed = 1;
        snprintf(g_m.title, sizeof(g_m.title), "%s", nt);
        snprintf(g_m.artist, sizeof(g_m.artist), "%s", na);
        snprintf(g_m.album, sizeof(g_m.album), "%s", nal);

        ULONGLONG now_ms = GetTickCount64();
        g_m.has_progress = 0;
        g_m.current_elapsed_sec = 0.0;
        g_m.last_elapsed_time = qpc_sec();
        g_m.track_changed_ms = now_ms;
        g_m.seek_lock_until_ms = 0;
        g_m.dragging_seek = 0;

        g_m.lyrics_gen++;
        gen_to_fetch = g_m.lyrics_gen;
        g_m.lyrics.clear();
        g_m.lyrics_synced = 0;
        g_m.lyrics_measured = 0;
        g_m.lyrics_scroll_offset = 0.0f;
        g_m.scroll_initialized = 0;
        g_m.is_animating = 1;
        g_m.lyrics_loading = (nt[0] != '\0') ? 1 : 0;

        if (nt[0] != '\0') {
            std::wstring wt = utf8_to_wstr(nt);
            std::wstring wa = utf8_to_wstr(na);
            if (g_m.history.empty() || g_m.history[0].title != wt || g_m.history[0].artist != wa) {
                HistoryTrack ht;
                ht.title = wt;
                ht.artist = wa;
                g_m.history.insert(g_m.history.begin(), ht);
                if (g_m.history.size() > 30) g_m.history.pop_back();
            }
        }
    }
    LeaveCriticalSection(&g_m.lock);

    if (changed && gen_to_fetch > 0 && nt[0] != '\0') {
        lyrics_fetch_async(gen_to_fetch, nt, na, nal, on_lyrics_loaded);
    }
    return changed;
}

extern "C" void music_ui_set_coverart(const uint8_t *img_bytes, int len) {
    if (!g_m.lock_ready || !g_m.gdiplus_token) return;

    Gdiplus::Bitmap *owned_large = NULL;
    Gdiplus::Bitmap *owned_mini = NULL;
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
                    owned_large = bake_rounded_cover(tmp, 468, 20.0f);
                    owned_mini  = bake_rounded_cover(tmp, 60, 10.0f);
                    owned_blur  = build_blurred_backdrop(tmp);
                }
                delete tmp;
                stream->Release();
            } else {
                GlobalFree(hmem);
            }
        }
    }

    EnterCriticalSection(&g_m.lock);
    delete g_m.cover_large_bmp;
    delete g_m.cover_mini_bmp;
    delete g_m.blur_bg_bmp;
    g_m.cover_large_bmp = owned_large;
    g_m.cover_mini_bmp = owned_mini;
    g_m.blur_bg_bmp = owned_blur;
    g_m.bg_cache_dirty = 1;
    LeaveCriticalSection(&g_m.lock);
}

extern "C" void music_ui_set_progress(uint32_t start, uint32_t curr, uint32_t end) {
    if (!g_m.lock_ready) return;
    EnterCriticalSection(&g_m.lock);
    ULONGLONG now_ms = GetTickCount64();
    if (g_m.dragging_seek || now_ms < g_m.seek_lock_until_ms) {
        LeaveCriticalSection(&g_m.lock);
        return;
    }
    if (end > start) {
        double dur = (double)(end - start) / 44100.0;
        double el = (curr >= start) ? ((double)(curr - start) / 44100.0) : 0.0;
        if (el > dur) el = dur;

        if (!g_m.has_progress && g_m.history.size() > 1 &&
            (now_ms - g_m.track_changed_ms) < 1200 && el > 8.0) {
            LeaveCriticalSection(&g_m.lock);
            return;
        }

        g_m.duration_sec = dur;
        g_m.current_elapsed_sec = el;
        g_m.last_elapsed_time = qpc_sec();
        g_m.has_progress = 1;
    } else {
        g_m.has_progress = 0;
    }
    LeaveCriticalSection(&g_m.lock);
}

extern "C" void music_ui_set_lyrics_offset_ms(int offset_ms) {
    if (!g_m.lock_ready) return;
    EnterCriticalSection(&g_m.lock);
    g_m.lyrics_offset_ms = offset_ms;
    g_m.is_animating = 1;
    LeaveCriticalSection(&g_m.lock);
}

extern "C" int music_ui_get_lyrics_offset_ms(void) {
    if (!g_m.lock_ready) return 2200;
    EnterCriticalSection(&g_m.lock);
    int v = g_m.lyrics_offset_ms;
    LeaveCriticalSection(&g_m.lock);
    return v;
}

extern "C" void music_ui_set_volume_frac(float frac) {
    if (!g_m.lock_ready) return;
    EnterCriticalSection(&g_m.lock);
    if (!g_m.dragging_vol && GetTickCount64() >= g_m.vol_lock_until_ms) {
        g_m.volume_frac = clamp_f(frac, 0.0f, 1.0f);
    }
    LeaveCriticalSection(&g_m.lock);
}

extern "C" float music_ui_get_volume_frac(void) {
    if (!g_m.lock_ready) return 1.0f;
    EnterCriticalSection(&g_m.lock);
    float v = g_m.volume_frac;
    LeaveCriticalSection(&g_m.lock);
    return v;
}

extern "C" void music_ui_set_playing_state(int is_playing, int force_now) {
    if (!g_m.lock_ready) return;
    EnterCriticalSection(&g_m.lock);
    ULONGLONG now_ms = GetTickCount64();
    if (!force_now && now_ms < g_m.optimistic_until_ms) {
        LeaveCriticalSection(&g_m.lock);
        return;
    }
    get_elapsed_locked();
    g_m.is_playing = is_playing ? 1 : 0;
    g_m.last_elapsed_time = qpc_sec();
    if (force_now) g_m.optimistic_until_ms = 0;
    LeaveCriticalSection(&g_m.lock);
}

extern "C" void music_ui_toggle_play_optimistic(void) {
    if (!g_m.lock_ready) return;
    EnterCriticalSection(&g_m.lock);
    get_elapsed_locked();
    g_m.is_playing = !g_m.is_playing;
    g_m.last_elapsed_time = qpc_sec();
    g_m.optimistic_until_ms = GetTickCount64() + 650;
    LeaveCriticalSection(&g_m.lock);
}

extern "C" int music_ui_recommended_tick_ms(void) {
    if (!g_m.lock_ready) return 150;
    int ms = 150;
    EnterCriticalSection(&g_m.lock);
    ULONGLONG now_ms = GetTickCount64();
    int pill_pending_hide = (g_m.pill_expand > 0.01f && !g_m.dragging_pill && !g_m.pill_hovered && now_ms >= g_m.pill_active_until_ms);
    if (g_m.is_animating || g_m.dragging_seek || g_m.dragging_vol || g_m.dragging_pill || pill_pending_hide) {
        ms = 12; /* ~60 FPS continuos en Windows durante animaciones */
    } else if (g_m.view_mode == VIEW_LYRICS && g_m.lyrics_synced) {
        ms = 30;
    }
    LeaveCriticalSection(&g_m.lock);
    return ms;
}

extern "C" int music_ui_hit_test(float vx, float vy) {
    if (!g_m.lock_ready) return MUSIC_ACT_NONE;
    EnterCriticalSection(&g_m.lock);
    int hit = hit_test_control_locked(vx, vy);
    LeaveCriticalSection(&g_m.lock);
    return hit;
}

extern "C" int music_ui_on_mouse_move(float vx, float vy, int *out_vol_changed) {
    if (out_vol_changed) *out_vol_changed = 0;
    if (!g_m.lock_ready) return 0;
    int need_redraw = 0;
    int hand = 0;
    EnterCriticalSection(&g_m.lock);
    ULONGLONG now_ms = GetTickCount64();

    if (g_m.dragging_seek) {
        g_m.seek_preview_frac = clamp_f((vx - 36.0f) / 468.0f, 0.0f, 1.0f);
        g_m.is_animating = 1;
        need_redraw = 1;
        hand = 1;
    } else if (g_m.dragging_vol) {
        g_m.volume_frac = clamp_f((vx - 74.0f) / 392.0f, 0.0f, 1.0f);
        g_m.is_animating = 1;
        need_redraw = 1;
        hand = 1;
        if (out_vol_changed) *out_vol_changed = 1;
    } else if (g_m.dragging_pill) {
        g_m.lyrics_offset_ms = pill_offset_from_y(vy);
        g_m.pill_active_until_ms = now_ms + 2000;
        g_m.is_animating = 1;
        need_redraw = 1;
        hand = 1;
    } else {
        int hit = hit_test_control_locked(vx, vy);
        if (g_m.hover_btn != hit) {
            g_m.hover_btn = hit;
            g_m.is_animating = 1;
            need_redraw = 1;
        }
        int ph = (hit == MUSIC_ACT_OFFSET_PILL) ? 1 : 0;
        if (g_m.pill_hovered != ph) {
            g_m.pill_hovered = ph;
            if (!ph) g_m.pill_active_until_ms = now_ms + 1400;
            g_m.is_animating = 1;
            need_redraw = 1;
        }
        hand = (hit != MUSIC_ACT_NONE) ? 1 : 0;
    }
    LeaveCriticalSection(&g_m.lock);
    if (need_redraw) return hand ? 2 : 1;
    return hand ? 3 : 0;
}

extern "C" void music_ui_on_mouse_leave(void) {
    if (!g_m.lock_ready) return;
    EnterCriticalSection(&g_m.lock);
    g_m.hover_btn = MUSIC_ACT_NONE;
    if (g_m.pill_hovered) {
        g_m.pill_hovered = 0;
        g_m.pill_active_until_ms = GetTickCount64() + 1200;
    }
    g_m.is_animating = 1;
    LeaveCriticalSection(&g_m.lock);
}

extern "C" int music_ui_on_mouse_down(float vx, float vy, int *out_vol_changed) {
    if (out_vol_changed) *out_vol_changed = 0;
    if (!g_m.lock_ready) return MUSIC_ACT_NONE;
    EnterCriticalSection(&g_m.lock);
    int hit = hit_test_control_locked(vx, vy);
    g_m.pressed_btn = hit;
    if (hit == MUSIC_ACT_SEEK && g_m.has_progress && g_m.duration_sec > 0.5) {
        g_m.dragging_seek = 1;
        g_m.seek_preview_frac = clamp_f((vx - 36.0f) / 468.0f, 0.0f, 1.0f);
        g_m.is_animating = 1;
    } else if (hit == MUSIC_ACT_VOLUME) {
        g_m.dragging_vol = 1;
        g_m.volume_frac = clamp_f((vx - 74.0f) / 392.0f, 0.0f, 1.0f);
        g_m.is_animating = 1;
        if (out_vol_changed) *out_vol_changed = 1;
    } else if (hit == MUSIC_ACT_OFFSET_PILL) {
        g_m.dragging_pill = 1;
        g_m.pill_hovered = 1;
        g_m.pill_active_until_ms = GetTickCount64() + 2000;
        g_m.lyrics_offset_ms = pill_offset_from_y(vy);
        g_m.is_animating = 1;
    }
    LeaveCriticalSection(&g_m.lock);
    return hit;
}

extern "C" int music_ui_on_mouse_up(float vx, float vy, int *out_seek_ms, int *out_offset_changed, int *out_vol_final_pct) {
    if (out_seek_ms) *out_seek_ms = -1;
    if (out_offset_changed) *out_offset_changed = 0;
    if (out_vol_final_pct) *out_vol_final_pct = -1;
    if (!g_m.lock_ready) return MUSIC_ACT_NONE;

    int result = MUSIC_ACT_NONE;
    EnterCriticalSection(&g_m.lock);
    ULONGLONG now_ms = GetTickCount64();

    if (g_m.dragging_seek) {
        g_m.dragging_seek = 0;
        double target = (double)g_m.seek_preview_frac * g_m.duration_sec;
        g_m.current_elapsed_sec = target;
        g_m.last_elapsed_time = qpc_sec();
        g_m.seek_lock_until_ms = now_ms + 900;
        g_m.is_animating = 1;
        if (out_seek_ms) *out_seek_ms = (int)lround(target * 1000.0);
        result = MUSIC_ACT_SEEK;
    } else if (g_m.dragging_vol) {
        g_m.dragging_vol = 0;
        g_m.vol_lock_until_ms = now_ms + 600;
        g_m.is_animating = 1;
        if (out_vol_final_pct) *out_vol_final_pct = (int)lround(g_m.volume_frac * 100.0f);
        result = MUSIC_ACT_VOLUME;
    } else if (g_m.dragging_pill) {
        g_m.dragging_pill = 0;
        g_m.pill_active_until_ms = now_ms + 1800;
        g_m.is_animating = 1;
        if (out_offset_changed) *out_offset_changed = 1;
        result = MUSIC_ACT_OFFSET_PILL;
    } else {
        int hit = hit_test_control_locked(vx, vy);
        int act = (hit == g_m.pressed_btn) ? hit : MUSIC_ACT_NONE;
        if (act == MUSIC_ACT_LYRICS) {
            g_m.view_mode = (g_m.view_mode == VIEW_LYRICS) ? VIEW_PLAYER : VIEW_LYRICS;
            g_m.lyrics_scroll_offset = 0.0f;
            g_m.scroll_initialized = 0;
            g_m.is_animating = 1;
            g_m.last_anim_time = qpc_sec();
        } else if (act == MUSIC_ACT_QUEUE) {
            g_m.view_mode = (g_m.view_mode == VIEW_QUEUE) ? VIEW_PLAYER : VIEW_QUEUE;
            g_m.queue_scroll_offset = 0.0f;
            g_m.is_animating = 1;
            g_m.last_anim_time = qpc_sec();
        }
        result = act;
    }
    g_m.pressed_btn = MUSIC_ACT_NONE;
    LeaveCriticalSection(&g_m.lock);
    return result;
}

extern "C" void music_ui_toggle_lyrics(void) {
    if (!g_m.lock_ready) return;
    EnterCriticalSection(&g_m.lock);
    g_m.view_mode = (g_m.view_mode == VIEW_LYRICS) ? VIEW_PLAYER : VIEW_LYRICS;
    g_m.lyrics_scroll_offset = 0.0f;
    g_m.scroll_initialized = 0;
    g_m.is_animating = 1;
    g_m.last_anim_time = qpc_sec();
    LeaveCriticalSection(&g_m.lock);
}

extern "C" void music_ui_toggle_queue(void) {
    if (!g_m.lock_ready) return;
    EnterCriticalSection(&g_m.lock);
    g_m.view_mode = (g_m.view_mode == VIEW_QUEUE) ? VIEW_PLAYER : VIEW_QUEUE;
    g_m.queue_scroll_offset = 0.0f;
    g_m.is_animating = 1;
    g_m.last_anim_time = qpc_sec();
    LeaveCriticalSection(&g_m.lock);
}

extern "C" void music_ui_nudge_offset_ms(int delta_ms) {
    if (!g_m.lock_ready) return;
    EnterCriticalSection(&g_m.lock);
    int v = g_m.lyrics_offset_ms + delta_ms;
    if (v < (int)PILL_MIN_MS) v = (int)PILL_MIN_MS;
    if (v > (int)PILL_MAX_MS) v = (int)PILL_MAX_MS;
    g_m.lyrics_offset_ms = v;
    g_m.pill_active_until_ms = GetTickCount64() + 1800;
    g_m.is_animating = 1;
    LeaveCriticalSection(&g_m.lock);
}

extern "C" int music_ui_on_scroll(float vx, float vy, int wheel_delta, int *out_offset_changed, int *out_vol_final_pct) {
    if (out_offset_changed) *out_offset_changed = 0;
    if (out_vol_final_pct) *out_vol_final_pct = -1;
    if (!g_m.lock_ready) return 0;
    EnterCriticalSection(&g_m.lock);
    int hit = hit_test_control_locked(vx, vy);
    if (hit == MUSIC_ACT_VOLUME) {
        float step_v = (wheel_delta > 0) ? 0.05f : -0.05f;
        g_m.volume_frac = clamp_f(g_m.volume_frac + step_v, 0.0f, 1.0f);
        g_m.vol_lock_until_ms = GetTickCount64() + 600;
        g_m.is_animating = 1;
        if (out_vol_final_pct) *out_vol_final_pct = (int)lround(g_m.volume_frac * 100.0f);
        LeaveCriticalSection(&g_m.lock);
        return 1;
    }
    if (hit == MUSIC_ACT_OFFSET_PILL) {
        int delta = (wheel_delta > 0) ? 100 : -100;
        int v = g_m.lyrics_offset_ms + delta;
        if (v < (int)PILL_MIN_MS) v = (int)PILL_MIN_MS;
        if (v > (int)PILL_MAX_MS) v = (int)PILL_MAX_MS;
        g_m.lyrics_offset_ms = v;
        g_m.pill_active_until_ms = GetTickCount64() + 1800;
        g_m.is_animating = 1;
        if (out_offset_changed) *out_offset_changed = 1;
        LeaveCriticalSection(&g_m.lock);
        return 1;
    }
    float step = (wheel_delta > 0) ? -48.0f : 48.0f;
    if (g_m.view_mode == VIEW_LYRICS) {
        g_m.lyrics_scroll_offset += step;
        if (!g_m.lyrics_synced && g_m.lyrics_scroll_offset < 0.0f) g_m.lyrics_scroll_offset = 0.0f;
        g_m.is_animating = 1;
    } else if (g_m.view_mode == VIEW_QUEUE) {
        g_m.queue_scroll_offset += step;
        if (g_m.queue_scroll_offset < 0.0f) g_m.queue_scroll_offset = 0.0f;
        g_m.is_animating = 1;
    }
    LeaveCriticalSection(&g_m.lock);
    return 1;
}

extern "C" void music_ui_clear(void) {
    if (!g_m.lock_ready) return;
    EnterCriticalSection(&g_m.lock);
    g_m.title[0] = '\0';
    g_m.artist[0] = '\0';
    g_m.album[0] = '\0';
    g_m.has_progress = 0;
    g_m.current_elapsed_sec = 0.0;
    g_m.is_playing = 1;
    g_m.optimistic_until_ms = 0;
    g_m.seek_lock_until_ms = 0;
    g_m.vol_lock_until_ms = 0;
    g_m.view_mode = VIEW_PLAYER;
    g_m.panel_t = 0.0f;
    g_m.panel_v = 0.0f;
    g_m.lyrics_alpha = 0.0f;
    g_m.queue_alpha = 0.0f;
    g_m.hover_btn = MUSIC_ACT_NONE;
    g_m.pressed_btn = MUSIC_ACT_NONE;
    g_m.dragging_seek = 0;
    g_m.dragging_vol = 0;
    g_m.dragging_pill = 0;
    g_m.pill_hovered = 0;
    g_m.pill_expand = 0.0f;
    g_m.lyrics_gen++;
    g_m.lyrics_loading = 0;
    g_m.lyrics_measured = 0;
    g_m.lyrics.clear();
    g_m.lyrics_scroll_offset = 0.0f;
    g_m.scroll_initialized = 0;
    g_m.is_animating = 0;
    g_m.queue_scroll_offset = 0.0f;
    delete g_m.cover_large_bmp; g_m.cover_large_bmp = NULL;
    delete g_m.cover_mini_bmp;  g_m.cover_mini_bmp = NULL;
    delete g_m.blur_bg_bmp;     g_m.blur_bg_bmp = NULL;
    g_m.bg_cache_dirty = 1;
    LeaveCriticalSection(&g_m.lock);
}

extern "C" int music_ui_render_bgra(uint8_t *dst_bgra, int w, int h) {
    if (!dst_bgra || w <= 0 || h <= 0 || !g_m.lock_ready || !g_m.gdiplus_token) return -1;

    EnterCriticalSection(&g_m.lock);

    if (g_m.bg_cache_dirty || !g_m.bg_cache_bgra) {
        rebuild_bg_cache_locked(w, h);
    }
    if (g_m.bg_cache_bgra) {
        memcpy(dst_bgra, g_m.bg_cache_bgra, (size_t)w * (size_t)h * 4);
    } else {
        memset(dst_bgra, 0, (size_t)w * (size_t)h * 4);
    }

    Gdiplus::Bitmap canvas(w, h, w * 4, PixelFormat32bppARGB, dst_bgra);
    Gdiplus::Graphics g(&canvas);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAlias);
    g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);

    double now_s = qpc_sec();
    float dt = (g_m.last_anim_time > 0.0) ? (float)(now_s - g_m.last_anim_time) : 0.016f;
    if (dt < 0.001f) dt = 0.001f;
    if (dt > 0.05f) dt = 0.05f;
    g_m.last_anim_time = now_s;

    ULONGLONG now_ms = GetTickCount64();
    double elapsed = get_elapsed_locked();
    int still_anim = 0;

    /* 1. Resorte criticamente amortiguado para panel_t (aceleracion y frenado organicos tipo iOS) */
    float target_panel = (g_m.view_mode == VIEW_PLAYER) ? 0.0f : 1.0f;
    {
        float omega = 13.5f;
        float diff = target_panel - g_m.panel_t;
        if (fabsf(diff) < 0.0015f && fabsf(g_m.panel_v) < 0.01f) {
            g_m.panel_t = target_panel;
            g_m.panel_v = 0.0f;
        } else {
            float acc = omega * omega * diff - 2.0f * omega * g_m.panel_v;
            g_m.panel_v += acc * dt;
            g_m.panel_t += g_m.panel_v * dt;
            g_m.panel_t = clamp_f(g_m.panel_t, 0.0f, 1.0f);
            still_anim = 1;
        }
    }

    float k_ui = 1.0f - expf(-15.0f * dt);
    float target_lyr  = (g_m.view_mode == VIEW_LYRICS) ? 1.0f : 0.0f;
    float target_que  = (g_m.view_mode == VIEW_QUEUE)  ? 1.0f : 0.0f;
    float target_seek = (g_m.dragging_seek || g_m.hover_btn == MUSIC_ACT_SEEK) ? 1.0f : 0.0f;
    float target_vol  = (g_m.dragging_vol  || g_m.hover_btn == MUSIC_ACT_VOLUME) ? 1.0f : 0.0f;
    float target_pill = (g_m.view_mode == VIEW_LYRICS &&
                         (g_m.dragging_pill || g_m.pill_hovered || now_ms < g_m.pill_active_until_ms)) ? 1.0f : 0.0f;

    auto step_val = [&](float &cur, float tgt, float k) {
        if (fabsf(tgt - cur) < 0.003f) cur = tgt;
        else { cur += (tgt - cur) * k; still_anim = 1; }
    };
    step_val(g_m.lyrics_alpha, target_lyr, k_ui);
    step_val(g_m.queue_alpha, target_que, k_ui);
    step_val(g_m.seek_expand, target_seek, 1.0f - expf(-16.0f * dt));
    step_val(g_m.vol_expand,  target_vol,  1.0f - expf(-16.0f * dt));
    step_val(g_m.pill_expand, target_pill, 1.0f - expf(-15.0f * dt));

    Gdiplus::FontFamily ff(L"Segoe UI");
    const Gdiplus::FontFamily *uff = (ff.GetLastStatus() == Gdiplus::Ok)
        ? &ff : Gdiplus::FontFamily::GenericSansSerif();

    float pad = 36.0f;
    float content_w = (float)w - pad * 2.0f;
    float p = g_m.panel_t;

    std::wstring w_title = g_m.title[0] ? utf8_to_wstr(g_m.title) : std::wstring(L"En reproducci\u00F3n");
    std::wstring w_artist;
    if (g_m.artist[0]) w_artist = utf8_to_wstr(g_m.artist);
    else if (g_m.album[0]) w_artist = utf8_to_wstr(g_m.album);
    else w_artist = L"Audio AirPlay";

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

    Gdiplus::StringFormat sf_wrap;
    sf_wrap.SetAlignment(Gdiplus::StringAlignmentNear);

    Gdiplus::SolidBrush br_white(Gdiplus::Color(250, 255, 255, 255));
    Gdiplus::SolidBrush br_sub(Gdiplus::Color(175, 255, 255, 255));
    Gdiplus::SolidBrush br_muted(Gdiplus::Color(135, 255, 255, 255));

    /* 2. Portada y Titulo/Artista animados sin recrear fuentes ni clips */
    float cov_sz = lerp_f(content_w, 60.0f, p);
    float cov_x  = pad;
    float cov_y  = lerp_f(26.0f, 22.0f, p);
    draw_cover_art_fast(g, cov_x, cov_y, cov_sz, p);

    float tx   = lerp_f(pad, pad + 74.0f, p);
    float ty_t = lerp_f(522.0f, 25.0f, p);
    float ty_a = lerp_f(558.0f, 52.0f, p);
    float tw   = (float)w - pad - tx;
    float sc_t = lerp_f(1.0f, 0.74f, p);
    float sc_a = lerp_f(1.0f, 0.78f, p);

    Gdiplus::Font font_t(uff, 27.0f, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
    Gdiplus::Font font_a(uff, 21.0f, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
    {
        Gdiplus::GraphicsState st = g.Save();
        g.TranslateTransform(tx, ty_t);
        g.ScaleTransform(sc_t, sc_t);
        g.DrawString(w_title.c_str(), -1, &font_t, Gdiplus::RectF(0.0f, 0.0f, tw / sc_t, 38.0f), &sf_left, &br_white);
        g.Restore(st);
    }
    {
        Gdiplus::GraphicsState st = g.Save();
        g.TranslateTransform(tx, ty_a);
        g.ScaleTransform(sc_a, sc_a);
        g.DrawString(w_artist.c_str(), -1, &font_a, Gdiplus::RectF(0.0f, 0.0f, tw / sc_a, 32.0f), &sf_left, &br_sub);
        g.Restore(st);
    }

    if (p > 0.02f) {
        Gdiplus::Pen div_pen(Gdiplus::Color((BYTE)(36.0f * p), 255, 255, 255), 1.0f);
        g.DrawLine(&div_pen, pad, 95.0f, pad + content_w, 95.0f);
    }

    Gdiplus::Font font_time(uff, 15.0f, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
    Gdiplus::Font font_badge(uff, 14.5f, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
    Gdiplus::Font font_lyric(uff, 25.5f, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
    Gdiplus::Font font_lyric_plain(uff, 20.5f, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
    Gdiplus::Font font_row_t(uff, 19.5f, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
    Gdiplus::Font font_row_s(uff, 16.0f, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);

    /* 3. Panel animado de Letras (cascada suave tipo Apple Music) */
    if (g_m.lyrics_alpha > 0.01f) {
        float la = g_m.lyrics_alpha;
        float slide_in = (1.0f - la) * 24.0f;
        float text_w = content_w - 22.0f;
        Gdiplus::RectF body_rc(pad, 104.0f, content_w, 548.0f);
        Gdiplus::GraphicsState saved = g.Save();
        g.SetClip(body_rc);

        if (g_m.lyrics_loading) {
            Gdiplus::SolidBrush bl(Gdiplus::Color((BYTE)(180.0f * la), 255, 255, 255));
            g.DrawString(L"Buscando letra...", -1, &font_row_t,
                         Gdiplus::RectF(pad, 355.0f + slide_in, content_w, 34.0f), &sf_center, &bl);
        } else if (g_m.lyrics.empty()) {
            Gdiplus::SolidBrush bl(Gdiplus::Color((BYTE)(165.0f * la), 255, 255, 255));
            g.DrawString(L"Letra no disponible para esta canci\u00F3n", -1, &font_row_s,
                         Gdiplus::RectF(pad, 355.0f + slide_in, content_w, 34.0f), &sf_center, &bl);
        } else if (g_m.lyrics_synced) {
            if (!g_m.lyrics_measured) {
                for (size_t i = 0; i < g_m.lyrics.size(); i++) {
                    Gdiplus::RectF bound;
                    g.MeasureString(g_m.lyrics[i].text.c_str(), -1, &font_lyric,
                                    Gdiplus::RectF(0, 0, text_w, 500.0f), &sf_wrap, &bound);
                    g_m.lyrics[i].height = bound.Height + 20.0f;
                }
                g_m.lyrics_measured = 1;
            }

            double eff_elapsed = g_m.dragging_seek ? ((double)g_m.seek_preview_frac * g_m.duration_sec) : elapsed;
            double lyric_time = eff_elapsed + (double)g_m.lyrics_offset_ms / 1000.0;
            int active_idx = 0;
            for (size_t i = 0; i < g_m.lyrics.size(); i++) {
                if (g_m.lyrics[i].time_sec <= lyric_time) active_idx = (int)i;
            }

            float active_offset = 0.0f;
            float acc_y = 0.0f;
            std::vector<float> base_offsets(g_m.lyrics.size(), 0.0f);
            for (size_t i = 0; i < g_m.lyrics.size(); i++) {
                base_offsets[i] = acc_y;
                if ((int)i == active_idx) active_offset = acc_y;
                acc_y += g_m.lyrics[i].height;
            }

            float anchor_y = 296.0f;
            float kf = 1.0f - expf(-11.5f * dt);

            for (size_t i = 0; i < g_m.lyrics.size(); i++) {
                float target_y = anchor_y + (base_offsets[i] - active_offset) - g_m.lyrics_scroll_offset;
                float target_f = ((int)i == active_idx) ? 1.0f : 0.0f;

                if (!g_m.scroll_initialized) {
                    g_m.lyrics[i].cur_y = target_y;
                    g_m.lyrics[i].focus = target_f;
                } else {
                    int dist = abs((int)i - active_idx);
                    if (dist > 6) dist = 6;
                    float rate = 11.5f / (1.0f + 0.16f * (float)dist);
                    float ky = 1.0f - expf(-rate * dt);

                    if (fabsf(target_y - g_m.lyrics[i].cur_y) < 0.2f) {
                        g_m.lyrics[i].cur_y = target_y;
                    } else {
                        g_m.lyrics[i].cur_y += (target_y - g_m.lyrics[i].cur_y) * ky;
                        still_anim = 1;
                    }

                    if (fabsf(target_f - g_m.lyrics[i].focus) < 0.008f) {
                        g_m.lyrics[i].focus = target_f;
                    } else {
                        g_m.lyrics[i].focus += (target_f - g_m.lyrics[i].focus) * kf;
                        still_anim = 1;
                    }
                }

                float draw_y = g_m.lyrics[i].cur_y + slide_in;
                float lh = g_m.lyrics[i].height;
                if (draw_y + lh >= 96.0f && draw_y <= 660.0f) {
                    float f = g_m.lyrics[i].focus;
                    float edge_fade = 1.0f;
                    if (draw_y < 168.0f) edge_fade = (draw_y - 104.0f) / 64.0f;
                    else if (draw_y + lh > 585.0f) edge_fade = (652.0f - (draw_y + lh)) / 67.0f;
                    edge_fade = clamp_f(edge_fade, 0.0f, 1.0f);

                    float base_dim = ((int)i < active_idx) ? 70.0f : 112.0f;
                    BYTE alpha = (BYTE)((base_dim + (252.0f - base_dim) * f) * edge_fade * la);
                    if (alpha > 2) {
                        float sc = 0.92f + 0.08f * f;
                        Gdiplus::GraphicsState ls = g.Save();
                        g.TranslateTransform(pad, draw_y);
                        g.ScaleTransform(sc, sc);
                        Gdiplus::SolidBrush lbr(Gdiplus::Color(alpha, 255, 255, 255));
                        g.DrawString(g_m.lyrics[i].text.c_str(), -1, &font_lyric,
                                     Gdiplus::RectF(0.0f, 0.0f, text_w, lh + 8.0f), &sf_wrap, &lbr);
                        g.Restore(ls);
                    }
                }
            }
            g_m.scroll_initialized = 1;
        } else {
            if (!g_m.lyrics_measured) {
                for (size_t i = 0; i < g_m.lyrics.size(); i++) {
                    if (g_m.lyrics[i].text.empty()) {
                        g_m.lyrics[i].height = 22.0f;
                    } else {
                        Gdiplus::RectF bound;
                        g.MeasureString(g_m.lyrics[i].text.c_str(), -1, &font_lyric_plain,
                                        Gdiplus::RectF(0, 0, text_w, 360.0f), &sf_wrap, &bound);
                        g_m.lyrics[i].height = bound.Height + 10.0f;
                    }
                }
                g_m.lyrics_measured = 1;
            }
            float cur_y = 114.0f - g_m.lyrics_scroll_offset + slide_in;
            for (size_t i = 0; i < g_m.lyrics.size(); i++) {
                float lh = g_m.lyrics[i].height;
                if (!g_m.lyrics[i].text.empty() && cur_y + lh >= 100.0f && cur_y <= 655.0f) {
                    Gdiplus::SolidBrush pl(Gdiplus::Color((BYTE)(238.0f * la), 255, 255, 255));
                    g.DrawString(g_m.lyrics[i].text.c_str(), -1, &font_lyric_plain,
                                 Gdiplus::RectF(pad, cur_y, text_w, lh), &sf_wrap, &pl);
                }
                cur_y += lh;
            }
        }
        g.Restore(saved);

        draw_offset_pill(g, w, la, uff);
    }

    /* 4. Panel animado de Historial / Cola */
    if (g_m.queue_alpha > 0.01f) {
        float qa = g_m.queue_alpha;
        float slide_in = (1.0f - qa) * 24.0f;
        Gdiplus::RectF body_rc(pad, 104.0f, content_w, 548.0f);
        Gdiplus::GraphicsState saved = g.Save();
        g.SetClip(body_rc);

        Gdiplus::SolidBrush qt_w(Gdiplus::Color((BYTE)(248.0f * qa), 255, 255, 255));
        Gdiplus::SolidBrush qt_s(Gdiplus::Color((BYTE)(175.0f * qa), 255, 255, 255));
        Gdiplus::SolidBrush qt_m(Gdiplus::Color((BYTE)(135.0f * qa), 255, 255, 255));

        g.DrawString(L"Historial de esta sesi\u00F3n", -1, &font_row_t,
                     Gdiplus::RectF(pad, 112.0f + slide_in, content_w, 28.0f), &sf_left, &qt_w);
        g.DrawString(L"AirPlay no env\u00EDa las pr\u00F3ximas canciones", -1, &font_time,
                     Gdiplus::RectF(pad, 140.0f + slide_in, content_w, 22.0f), &sf_left, &qt_m);

        float cy = 178.0f - g_m.queue_scroll_offset + slide_in;
        for (size_t i = 0; i < g_m.history.size(); i++) {
            if (cy + 62.0f >= 165.0f && cy <= 655.0f) {
                if (i == 0) {
                    Gdiplus::GraphicsPath row_bg;
                    add_round_rect(row_bg, pad, cy - 5.0f, content_w, 58.0f, 12.0f);
                    Gdiplus::SolidBrush rbr(Gdiplus::Color((BYTE)(32.0f * qa), 255, 255, 255));
                    g.FillPath(&rbr, &row_bg);
                }
                std::wstring tline = (i == 0) ? (L"\u25B6  " + g_m.history[i].title) : g_m.history[i].title;
                g.DrawString(tline.c_str(), -1, &font_row_t,
                             Gdiplus::RectF(pad + 12.0f, cy, content_w - 24.0f, 26.0f), &sf_left,
                             (i == 0) ? &qt_w : &qt_s);
                g.DrawString(g_m.history[i].artist.c_str(), -1, &font_row_s,
                             Gdiplus::RectF(pad + 12.0f, cy + 26.0f, content_w - 24.0f, 22.0f), &sf_left, &qt_m);
            }
            cy += 68.0f;
        }
        g.Restore(saved);
    }

    /* 5. Barra de progreso interactiva (en las 3 vistas) */
    float bar_y = 0.0f, ty = 0.0f, vol_y = 0.0f, by = 0.0f;
    get_chrome_y_locked(&bar_y, &ty, &vol_y, &by);

    float bar_h = lerp_f(7.0f, 12.0f, g_m.seek_expand);
    float bar_draw_y = bar_y - (bar_h - 7.0f) * 0.5f;
    Gdiplus::GraphicsPath track_path;
    add_round_rect(track_path, pad, bar_draw_y, content_w, bar_h, bar_h * 0.5f);
    Gdiplus::SolidBrush br_track(Gdiplus::Color(58, 255, 255, 255));
    g.FillPath(&br_track, &track_path);

    if (g_m.has_progress && g_m.duration_sec > 0.5) {
        double show_el = g_m.dragging_seek ? ((double)g_m.seek_preview_frac * g_m.duration_sec) : elapsed;
        double frac = show_el / g_m.duration_sec;
        if (frac < 0.0) frac = 0.0;
        if (frac > 1.0) frac = 1.0;
        float fill_w = (float)(content_w * frac);
        if (fill_w < bar_h) fill_w = bar_h;

        Gdiplus::GraphicsPath fill_path;
        add_round_rect(fill_path, pad, bar_draw_y, fill_w, bar_h, bar_h * 0.5f);
        BYTE fa = (BYTE)lerp_f(215.0f, 252.0f, g_m.seek_expand);
        Gdiplus::SolidBrush br_fill(Gdiplus::Color(fa, 255, 255, 255));
        g.FillPath(&br_fill, &fill_path);

        wchar_t t_left[32], t_right[32];
        format_mmss(show_el, 0, t_left, 32);
        format_mmss(g_m.duration_sec - show_el, 1, t_right, 32);
        g.DrawString(t_left, -1, &font_time, Gdiplus::RectF(pad, bar_y + 13.0f, 110.0f, 20.0f), &sf_left, &br_muted);
        g.DrawString(t_right, -1, &font_time, Gdiplus::RectF(pad + content_w - 110.0f, bar_y + 13.0f, 110.0f, 20.0f), &sf_right, &br_muted);
    }

    /* 6. Botones de transporte (<<   ||   >>) */
    if (g_m.hover_btn == MUSIC_ACT_PREV) {
        Gdiplus::SolidBrush hb(Gdiplus::Color(34, 255, 255, 255));
        g.FillEllipse(&hb, 134.0f - 34.0f, ty - 34.0f, 68.0f, 68.0f);
    } else if (g_m.hover_btn == MUSIC_ACT_PLAYPAUSE) {
        Gdiplus::SolidBrush hb(Gdiplus::Color(34, 255, 255, 255));
        g.FillEllipse(&hb, 270.0f - 40.0f, ty - 40.0f, 80.0f, 80.0f);
    } else if (g_m.hover_btn == MUSIC_ACT_NEXT) {
        Gdiplus::SolidBrush hb(Gdiplus::Color(34, 255, 255, 255));
        g.FillEllipse(&hb, 406.0f - 34.0f, ty - 34.0f, 68.0f, 68.0f);
    }

    Gdiplus::Color c_btn(246, 255, 255, 255);
    draw_prev_icon(g, 134.0f, ty, c_btn);
    draw_play_pause_icon(g, 270.0f, ty, g_m.is_playing, c_btn);
    draw_next_icon(g, 406.0f, ty, c_btn);

    /* 7. Barra de volumen interactiva estilo Apple Music */
    Gdiplus::Color c_spk(lerp_f(148.0f, 225.0f, g_m.vol_expand), 255, 255, 255);
    draw_speaker_icon(g, 48.0f, vol_y, 0, c_spk);
    draw_speaker_icon(g, 492.0f, vol_y, 3, c_spk);

    float vol_x = 74.0f, vol_w = 392.0f;
    float vol_h = lerp_f(7.0f, 12.0f, g_m.vol_expand);
    Gdiplus::GraphicsPath v_track;
    add_round_rect(v_track, vol_x, vol_y - vol_h * 0.5f, vol_w, vol_h, vol_h * 0.5f);
    Gdiplus::SolidBrush v_tbr(Gdiplus::Color(58, 255, 255, 255));
    g.FillPath(&v_tbr, &v_track);

    float v_fill_w = vol_w * clamp_f(g_m.volume_frac, 0.0f, 1.0f);
    if (v_fill_w > 0.5f) {
        if (v_fill_w < vol_h) v_fill_w = vol_h;
        Gdiplus::GraphicsPath v_fill;
        add_round_rect(v_fill, vol_x, vol_y - vol_h * 0.5f, v_fill_w, vol_h, vol_h * 0.5f);
        BYTE va = (BYTE)lerp_f(212.0f, 252.0f, g_m.vol_expand);
        Gdiplus::SolidBrush v_fbr(Gdiplus::Color(va, 255, 255, 255));
        g.FillPath(&v_fbr, &v_fill);
    }

    /* 8. Barra inferior anclada abajo: Letra | AirPlay -> PC | Cola */
    draw_lyrics_icon(g, 104.0f, by, g_m.view_mode == VIEW_LYRICS, g_m.hover_btn == MUSIC_ACT_LYRICS);
    draw_queue_icon(g, 436.0f, by, g_m.view_mode == VIEW_QUEUE, g_m.hover_btn == MUSIC_ACT_QUEUE);

    draw_airplay_mini_icon(g, 270.0f, by - 7.0f, Gdiplus::Color(220, 255, 255, 255));
    char badge_utf8[180];
    snprintf(badge_utf8, sizeof(badge_utf8), "iPhone \u2192 %s", g_m.device_name);
    std::wstring w_badge = utf8_to_wstr(badge_utf8);
    g.DrawString(w_badge.c_str(), -1, &font_badge, Gdiplus::RectF(140.0f, by + 22.0f, 260.0f, 22.0f), &sf_center, &br_sub);

    g_m.is_animating = still_anim;
    LeaveCriticalSection(&g_m.lock);
    return 0;
}

extern "C" void music_ui_destroy(void) {
    if (g_m.lock_ready) {
        EnterCriticalSection(&g_m.lock);
        delete g_m.cover_large_bmp; g_m.cover_large_bmp = NULL;
        delete g_m.cover_mini_bmp;  g_m.cover_mini_bmp = NULL;
        delete g_m.blur_bg_bmp;     g_m.blur_bg_bmp = NULL;
        free(g_m.bg_cache_bgra);    g_m.bg_cache_bgra = NULL;
        g_m.lyrics.clear();
        g_m.history.clear();
        LeaveCriticalSection(&g_m.lock);
        DeleteCriticalSection(&g_m.lock);
        g_m.lock_ready = 0;
    }
    if (g_m.gdiplus_token) {
        Gdiplus::GdiplusShutdown(g_m.gdiplus_token);
        g_m.gdiplus_token = 0;
    }
}