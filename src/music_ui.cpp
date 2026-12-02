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

enum MusicView {
    VIEW_PLAYER = 0,
    VIEW_LYRICS = 1,
    VIEW_QUEUE  = 2
};

struct LyricLine {
    double time_sec;
    std::wstring text;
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

    Gdiplus::Bitmap *cover_bmp;
    Gdiplus::Bitmap *blur_bg_bmp;

    int has_progress;
    double duration_sec;
    double current_elapsed_sec;
    ULONGLONG last_tick_ms;
    ULONGLONG optimistic_until_ms;
    int is_playing;

    int view_mode;
    int hover_btn;

    int lyrics_gen;
    int lyrics_loading;
    int lyrics_synced;
    int lyrics_offset_ms;
    std::vector<LyricLine> lyrics;
    float lyrics_scroll_offset;
    float smooth_scroll_y;
    int scroll_initialized;
    ULONGLONG last_anim_ms;
    int is_animating;

    std::vector<HistoryTrack> history;
    float queue_scroll_offset;
};

static MusicState g_m;

static std::wstring utf8_to_wstr(const char *src) {
    if (!src || src[0] == '\0') return std::wstring();
    int need = MultiByteToWideChar(CP_UTF8, 0, src, -1, NULL, 0);
    if (need <= 1) return std::wstring();
    std::wstring out((size_t)need - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, src, -1, &out[0], need);
    return out;
}

static void add_round_rect(Gdiplus::GraphicsPath &path, float x, float y, float w, float h, float r) {
    if (r * 2.0f > w) r = w * 0.5f;
    if (r * 2.0f > h) r = h * 0.5f;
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
                    ll.focus = 0.0f;
                    if (!ll.text.empty()) out.push_back(ll);
                }
            }
        } else {
            LyricLine ll;
            ll.time_sec = -1.0;
            ll.text = utf8_to_wstr(line.c_str());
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
        g_m.lyrics_scroll_offset = 0.0f;
        g_m.scroll_initialized = 0;
        g_m.smooth_scroll_y = 0.0f;
        g_m.is_animating = 0;
        parse_lyrics_lines(is_synced, raw_text, g_m.lyrics);
        notify = (g_m.view_mode == VIEW_LYRICS);
    }
    LeaveCriticalSection(&g_m.lock);
    if (notify && g_m.on_redraw) {
        g_m.on_redraw();
    }
}

static double get_elapsed_locked(void) {
    ULONGLONG now = GetTickCount64();
    if (g_m.has_progress && g_m.is_playing && g_m.last_tick_ms > 0) {
        double dt = (double)(now - g_m.last_tick_ms) / 1000.0;
        if (dt > 0.0 && dt < 5.0) {
            g_m.current_elapsed_sec += dt;
            if (g_m.current_elapsed_sec > g_m.duration_sec) {
                g_m.current_elapsed_sec = g_m.duration_sec;
            }
        }
    }
    g_m.last_tick_ms = now;
    return g_m.current_elapsed_sec;
}

static int hit_test_button(float vx, float vy) {
    /* Botones de transporte (y = 975) */
    float ty = 975.0f;
    float dx_prev = vx - 240.0f, dy_t = vy - ty;
    if (dx_prev * dx_prev + dy_t * dy_t <= 50.0f * 50.0f) return MUSIC_ACT_PREV;

    float dx_play = vx - 420.0f;
    if (dx_play * dx_play + dy_t * dy_t <= 56.0f * 56.0f) return MUSIC_ACT_PLAYPAUSE;

    float dx_next = vx - 600.0f;
    if (dx_next * dx_next + dy_t * dy_t <= 50.0f * 50.0f) return MUSIC_ACT_NEXT;

    /* Barra inferior (y = 1074): Letra a la izquierda, Cola a la derecha */
    float by = 1074.0f;
    if (fabsf(vy - by) <= 32.0f) {
        if (fabsf(vx - 154.0f) <= 52.0f) return MUSIC_ACT_LYRICS;
        if (fabsf(vx - 686.0f) <= 52.0f) return MUSIC_ACT_QUEUE;
    }
    return MUSIC_ACT_NONE;
}

static void draw_prev_icon(Gdiplus::Graphics &g, float cx, float cy, Gdiplus::Color col) {
    Gdiplus::SolidBrush br(col);
    Gdiplus::PointF t1[3] = {
        Gdiplus::PointF(cx - 26.0f, cy),
        Gdiplus::PointF(cx + 2.0f,  cy - 18.0f),
        Gdiplus::PointF(cx + 2.0f,  cy + 18.0f)
    };
    Gdiplus::PointF t2[3] = {
        Gdiplus::PointF(cx + 2.0f,  cy),
        Gdiplus::PointF(cx + 30.0f, cy - 18.0f),
        Gdiplus::PointF(cx + 30.0f, cy + 18.0f)
    };
    g.FillPolygon(&br, t1, 3);
    g.FillPolygon(&br, t2, 3);
}

static void draw_next_icon(Gdiplus::Graphics &g, float cx, float cy, Gdiplus::Color col) {
    Gdiplus::SolidBrush br(col);
    Gdiplus::PointF t1[3] = {
        Gdiplus::PointF(cx - 30.0f, cy - 18.0f),
        Gdiplus::PointF(cx - 2.0f,  cy),
        Gdiplus::PointF(cx - 30.0f, cy + 18.0f)
    };
    Gdiplus::PointF t2[3] = {
        Gdiplus::PointF(cx - 2.0f,  cy - 18.0f),
        Gdiplus::PointF(cx + 26.0f, cy),
        Gdiplus::PointF(cx - 2.0f,  cy + 18.0f)
    };
    g.FillPolygon(&br, t1, 3);
    g.FillPolygon(&br, t2, 3);
}

static void draw_play_pause_icon(Gdiplus::Graphics &g, float cx, float cy, int is_playing, Gdiplus::Color col) {
    Gdiplus::SolidBrush br(col);
    if (is_playing) {
        Gdiplus::GraphicsPath p1, p2;
        add_round_rect(p1, cx - 22.0f, cy - 26.0f, 15.0f, 52.0f, 4.0f);
        add_round_rect(p2, cx + 7.0f,  cy - 26.0f, 15.0f, 52.0f, 4.0f);
        g.FillPath(&br, &p1);
        g.FillPath(&br, &p2);
    } else {
        Gdiplus::PointF tri[3] = {
            Gdiplus::PointF(cx - 17.0f, cy - 26.0f),
            Gdiplus::PointF(cx + 25.0f, cy),
            Gdiplus::PointF(cx - 17.0f, cy + 26.0f)
        };
        g.FillPolygon(&br, tri, 3);
    }
}

static void draw_lyrics_icon(Gdiplus::Graphics &g, float cx, float cy, int active, int hovered) {
    if (active || hovered) {
        Gdiplus::GraphicsPath pill;
        add_round_rect(pill, cx - 34.0f, cy - 24.0f, 68.0f, 48.0f, 14.0f);
        Gdiplus::SolidBrush pbr(active ? Gdiplus::Color(238, 255, 255, 255) : Gdiplus::Color(40, 255, 255, 255));
        g.FillPath(&pbr, &pill);
    }

    Gdiplus::Color fg = active ? Gdiplus::Color(255, 22, 22, 26) : Gdiplus::Color(210, 255, 255, 255);
    Gdiplus::Pen pen(fg, 2.7f);
    pen.SetLineJoin(Gdiplus::LineJoinRound);
    pen.SetStartCap(Gdiplus::LineCapRound);
    pen.SetEndCap(Gdiplus::LineCapRound);

    /* Globo continuo redondeado con cola integrada abajo a la izquierda */
    float x = cx - 17.5f, y = cy - 14.5f, w = 35.0f, h = 24.5f, r = 6.0f, d = r * 2.0f;
    Gdiplus::GraphicsPath bubble;
    bubble.AddArc(x + w - d, y + h - d, d, d, 0.0f, 90.0f);
    bubble.AddLine(x + w - r, y + h, x + 13.5f, y + h);
    bubble.AddLine(x + 13.5f, y + h, x + 5.5f, y + h + 6.5f);
    bubble.AddLine(x + 5.5f, y + h + 6.5f, x + 6.5f, y + h);
    bubble.AddArc(x, y + h - d, d, d, 90.0f, 90.0f);
    bubble.AddArc(x, y, d, d, 180.0f, 90.0f);
    bubble.AddArc(x + w - d, y, d, d, 270.0f, 90.0f);
    bubble.CloseFigure();
    g.DrawPath(&pen, &bubble);

    /* Comillas vectoriales limpias (estilo Apple Music) */
    Gdiplus::SolidBrush qbr(fg);
    Gdiplus::Pen qpen(fg, 2.4f);
    qpen.SetStartCap(Gdiplus::LineCapRound);
    qpen.SetEndCap(Gdiplus::LineCapRound);

    float qxs[2] = { cx - 5.0f, cx + 4.8f };
    float qy = cy - 4.4f;
    for (int i = 0; i < 2; i++) {
        float qx = qxs[i];
        g.FillEllipse(&qbr, qx - 3.0f, qy - 3.0f, 6.0f, 6.0f);
        g.DrawArc(&qpen, qx - 5.2f, qy - 2.6f, 7.6f, 10.0f, -15.0f, 115.0f);
    }
}

static void draw_queue_icon(Gdiplus::Graphics &g, float cx, float cy, int active, int hovered) {
    if (active || hovered) {
        Gdiplus::GraphicsPath pill;
        add_round_rect(pill, cx - 34.0f, cy - 24.0f, 68.0f, 48.0f, 14.0f);
        Gdiplus::SolidBrush pbr(active ? Gdiplus::Color(235, 255, 255, 255) : Gdiplus::Color(40, 255, 255, 255));
        g.FillPath(&pbr, &pill);
    }
    Gdiplus::Color fg = active ? Gdiplus::Color(255, 22, 22, 26) : Gdiplus::Color(200, 255, 255, 255);
    Gdiplus::SolidBrush br(fg);
    Gdiplus::Pen pen(fg, 3.0f);
    pen.SetStartCap(Gdiplus::LineCapRound);
    pen.SetEndCap(Gdiplus::LineCapRound);

    float ys[3] = { cy - 10.0f, cy, cy + 10.0f };
    for (int i = 0; i < 3; i++) {
        g.FillEllipse(&br, cx - 17.0f, ys[i] - 2.5f, 5.0f, 5.0f);
        g.DrawLine(&pen, cx - 7.0f, ys[i], cx + 17.0f, ys[i]);
    }
}

static void draw_airplay_mini_icon(Gdiplus::Graphics &g, float cx, float cy, Gdiplus::Color col) {
    Gdiplus::Pen pen(col, 2.2f);
    pen.SetStartCap(Gdiplus::LineCapRound);
    pen.SetEndCap(Gdiplus::LineCapRound);
    float x = cx - 13.0f, y = cy - 11.0f, w = 26.0f, h = 17.0f;
    Gdiplus::GraphicsPath fp;
    fp.AddLine(cx - 5.0f, y + h, x + 3.0f, y + h);
    fp.AddArc(x, y + h - 6.0f, 6.0f, 6.0f, 90.0f, 90.0f);
    fp.AddArc(x, y, 6.0f, 6.0f, 180.0f, 90.0f);
    fp.AddArc(x + w - 6.0f, y, 6.0f, 6.0f, 270.0f, 90.0f);
    fp.AddArc(x + w - 6.0f, y + h - 6.0f, 6.0f, 6.0f, 0.0f, 90.0f);
    fp.AddLine(x + w - 3.0f, y + h, cx + 5.0f, y + h);
    g.DrawPath(&pen, &fp);

    Gdiplus::SolidBrush br(col);
    Gdiplus::PointF tri[3] = {
        Gdiplus::PointF(cx, y + h - 2.5f),
        Gdiplus::PointF(cx - 7.5f, y + h + 7.5f),
        Gdiplus::PointF(cx + 7.5f, y + h + 7.5f)
    };
    g.FillPolygon(&br, tri, 3);
}

static void draw_cover_art(Gdiplus::Graphics &g, float x, float y, float sz, float radius, int with_shadow) {
    if (with_shadow) {
        for (int i = 4; i >= 1; i--) {
            float exp_px = (float)i * 7.0f;
            Gdiplus::GraphicsPath sp;
            add_round_rect(sp, x - exp_px * 0.35f, y + (float)i * 6.0f,
                           sz + exp_px * 0.7f, sz + exp_px * 0.4f, radius + 4.0f);
            Gdiplus::SolidBrush sb(Gdiplus::Color((BYTE)(26 - i * 4), 0, 0, 0));
            g.FillPath(&sb, &sp);
        }
    }

    Gdiplus::GraphicsPath clip_path;
    add_round_rect(clip_path, x, y, sz, sz, radius);
    Gdiplus::GraphicsState saved = g.Save();
    g.SetClip(&clip_path);
    if (g_m.cover_bmp) {
        g.DrawImage(g_m.cover_bmp, x, y, sz, sz);
    } else {
        Gdiplus::LinearGradientBrush card_bg(
            Gdiplus::PointF(x, y), Gdiplus::PointF(x + sz, y + sz),
            Gdiplus::Color(255, 250, 65, 95), Gdiplus::Color(255, 224, 38, 86)
        );
        g.FillRectangle(&card_bg, x, y, sz, sz);

        Gdiplus::SolidBrush note_br(Gdiplus::Color(235, 255, 255, 255));
        float cx = x + sz * 0.5f, cy = y + sz * 0.5f;
        float sc = sz / 660.0f;
        g.FillEllipse(&note_br, cx - 95.0f * sc, cy + 52.0f * sc, 68.0f * sc, 50.0f * sc);
        g.FillEllipse(&note_br, cx + 32.0f * sc, cy + 28.0f * sc, 68.0f * sc, 50.0f * sc);
        g.FillRectangle(&note_br, cx - 41.0f * sc, cy - 102.0f * sc, 16.0f * sc, 174.0f * sc);
        g.FillRectangle(&note_br, cx + 86.0f * sc, cy - 126.0f * sc, 16.0f * sc, 174.0f * sc);
        Gdiplus::PointF beam[4] = {
            Gdiplus::PointF(cx - 41.0f * sc, cy - 102.0f * sc),
            Gdiplus::PointF(cx + 102.0f * sc, cy - 126.0f * sc),
            Gdiplus::PointF(cx + 102.0f * sc, cy - 86.0f * sc),
            Gdiplus::PointF(cx - 41.0f * sc, cy - 62.0f * sc)
        };
        g.FillPolygon(&note_br, beam, 4);
    }
    g.Restore(saved);

    Gdiplus::Pen border_pen(Gdiplus::Color(40, 255, 255, 255), 1.5f);
    g.DrawPath(&border_pen, &clip_path);
}

extern "C" int music_ui_init(const char *device_name, MusicRedrawNotifyCb on_redraw) {
    g_m.lock_ready = 0;
    InitializeCriticalSection(&g_m.lock);
    g_m.lock_ready = 1;
    g_m.on_redraw = on_redraw;
    g_m.is_playing = 1;
    g_m.optimistic_until_ms = 0;
    g_m.view_mode = VIEW_PLAYER;
    g_m.hover_btn = MUSIC_ACT_NONE;
    g_m.cover_bmp = NULL;
    g_m.blur_bg_bmp = NULL;
    g_m.has_progress = 0;
    g_m.lyrics_gen = 0;
    g_m.lyrics_loading = 0;
    g_m.lyrics_synced = 0;
    g_m.lyrics_offset_ms = 1250;
    g_m.lyrics_scroll_offset = 0.0f;
    g_m.smooth_scroll_y = 0.0f;
    g_m.scroll_initialized = 0;
    g_m.last_anim_ms = 0;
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

        /* Resetear progreso y scroll para que la cancion nueva arranque siempre desde arriba */
        g_m.has_progress = 0;
        g_m.current_elapsed_sec = 0.0;
        g_m.last_tick_ms = GetTickCount64();

        g_m.lyrics_gen++;
        gen_to_fetch = g_m.lyrics_gen;
        g_m.lyrics.clear();
        g_m.lyrics_synced = 0;
        g_m.lyrics_scroll_offset = 0.0f;
        g_m.smooth_scroll_y = 0.0f;
        g_m.scroll_initialized = 0;
        g_m.is_animating = 0;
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
        g_m.current_elapsed_sec = el;
        g_m.last_tick_ms = GetTickCount64();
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
    LeaveCriticalSection(&g_m.lock);
}

extern "C" void music_ui_set_playing_state(int is_playing, int force_now) {
    if (!g_m.lock_ready) return;
    EnterCriticalSection(&g_m.lock);
    ULONGLONG now = GetTickCount64();
    if (!force_now && now < g_m.optimistic_until_ms) {
        LeaveCriticalSection(&g_m.lock);
        return;
    }
    get_elapsed_locked();
    g_m.is_playing = is_playing ? 1 : 0;
    g_m.last_tick_ms = now;
    if (force_now) g_m.optimistic_until_ms = 0;
    LeaveCriticalSection(&g_m.lock);
}

extern "C" void music_ui_toggle_play_optimistic(void) {
    if (!g_m.lock_ready) return;
    EnterCriticalSection(&g_m.lock);
    get_elapsed_locked();
    g_m.is_playing = !g_m.is_playing;
    g_m.last_tick_ms = GetTickCount64();
    g_m.optimistic_until_ms = g_m.last_tick_ms + 650;
    LeaveCriticalSection(&g_m.lock);
}

extern "C" int music_ui_recommended_tick_ms(void) {
    if (!g_m.lock_ready) return 200;
    int ms = 200;
    EnterCriticalSection(&g_m.lock);
    if (g_m.view_mode == VIEW_LYRICS && g_m.lyrics_synced) {
        ms = g_m.is_animating ? 20 : 80;
    }
    LeaveCriticalSection(&g_m.lock);
    return ms;
}

extern "C" int music_ui_on_mouse_move(float vx, float vy) {
    if (!g_m.lock_ready) return 0;
    int hit = hit_test_button(vx, vy);
    int changed = 0;
    EnterCriticalSection(&g_m.lock);
    if (g_m.hover_btn != hit) {
        g_m.hover_btn = hit;
        changed = 1;
    }
    LeaveCriticalSection(&g_m.lock);
    return changed ? (hit > 0 ? 2 : 1) : (hit > 0 ? 3 : 0);
}

extern "C" int music_ui_on_click(float vx, float vy) {
    int hit = hit_test_button(vx, vy);
    if (hit == MUSIC_ACT_LYRICS) {
        music_ui_toggle_lyrics();
    } else if (hit == MUSIC_ACT_QUEUE) {
        music_ui_toggle_queue();
    }
    return hit;
}

extern "C" void music_ui_toggle_lyrics(void) {
    if (!g_m.lock_ready) return;
    EnterCriticalSection(&g_m.lock);
    g_m.view_mode = (g_m.view_mode == VIEW_LYRICS) ? VIEW_PLAYER : VIEW_LYRICS;
    g_m.lyrics_scroll_offset = 0.0f;
    g_m.scroll_initialized = 0;
    g_m.last_anim_ms = GetTickCount64();
    LeaveCriticalSection(&g_m.lock);
}

extern "C" void music_ui_toggle_queue(void) {
    if (!g_m.lock_ready) return;
    EnterCriticalSection(&g_m.lock);
    g_m.view_mode = (g_m.view_mode == VIEW_QUEUE) ? VIEW_PLAYER : VIEW_QUEUE;
    g_m.queue_scroll_offset = 0.0f;
    LeaveCriticalSection(&g_m.lock);
}

extern "C" void music_ui_on_scroll(int wheel_delta) {
    if (!g_m.lock_ready) return;
    float step = (wheel_delta > 0) ? -55.0f : 55.0f;
    EnterCriticalSection(&g_m.lock);
    if (g_m.view_mode == VIEW_LYRICS) {
        g_m.lyrics_scroll_offset += step;
        if (!g_m.lyrics_synced && g_m.lyrics_scroll_offset < 0.0f) g_m.lyrics_scroll_offset = 0.0f;
    } else if (g_m.view_mode == VIEW_QUEUE) {
        g_m.queue_scroll_offset += step;
        if (g_m.queue_scroll_offset < 0.0f) g_m.queue_scroll_offset = 0.0f;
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
    g_m.current_elapsed_sec = 0.0;
    g_m.is_playing = 1;
    g_m.optimistic_until_ms = 0;
    g_m.view_mode = VIEW_PLAYER;
    g_m.hover_btn = MUSIC_ACT_NONE;
    g_m.lyrics_gen++;
    g_m.lyrics_loading = 0;
    g_m.lyrics.clear();
    g_m.lyrics_scroll_offset = 0.0f;
    g_m.smooth_scroll_y = 0.0f;
    g_m.scroll_initialized = 0;
    g_m.is_animating = 0;
    g_m.queue_scroll_offset = 0.0f;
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

    double elapsed = get_elapsed_locked();

    /* 1. Fondo ambiental difuminado oscuro (estilo Apple Music iOS) */
    if (g_m.blur_bg_bmp) {
        g.DrawImage(g_m.blur_bg_bmp, -40, -40, w + 80, h + 80);
        Gdiplus::LinearGradientBrush tint(
            Gdiplus::Point(0, 0), Gdiplus::Point(0, h),
            Gdiplus::Color(155, 16, 17, 20),
            Gdiplus::Color(222, 12, 13, 16)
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

    Gdiplus::FontFamily ff(L"Segoe UI");
    const Gdiplus::FontFamily *uff = (ff.GetLastStatus() == Gdiplus::Ok)
        ? &ff : Gdiplus::FontFamily::GenericSansSerif();

    Gdiplus::Font font_title(uff, 38.0f, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
    Gdiplus::Font font_artist(uff, 28.0f, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
    Gdiplus::Font font_mini_title(uff, 26.0f, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
    Gdiplus::Font font_mini_sub(uff, 21.0f, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
    Gdiplus::Font font_time(uff, 20.0f, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
    Gdiplus::Font font_badge(uff, 18.0f, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
    Gdiplus::Font font_lyric_active(uff, 34.0f, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
    Gdiplus::Font font_lyric_dim(uff, 30.0f, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
    Gdiplus::Font font_lyric_plain(uff, 25.0f, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);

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
    Gdiplus::SolidBrush br_sub(Gdiplus::Color(168, 255, 255, 255));
    Gdiplus::SolidBrush br_muted(Gdiplus::Color(135, 255, 255, 255));

    std::wstring w_title = g_m.title[0] ? utf8_to_wstr(g_m.title) : std::wstring(L"En reproducci\u00F3n");
    std::wstring w_artist;
    if (g_m.artist[0]) w_artist = utf8_to_wstr(g_m.artist);
    else if (g_m.album[0]) w_artist = utf8_to_wstr(g_m.album);
    else w_artist = L"Audio AirPlay";

    float pad = 74.0f;
    float content_w = (float)w - pad * 2.0f;

    if (g_m.view_mode == VIEW_PLAYER) {
        /* --- VISTA PRINCIPAL (identica a Apple Music iOS sin volumen/estrella/3 puntos) --- */
        float cover_sz = content_w;
        float cover_y = 54.0f;
        draw_cover_art(g, pad, cover_y, cover_sz, 28.0f, 1);

        float text_y = cover_y + cover_sz + 34.0f;
        g.DrawString(w_title.c_str(), -1, &font_title, Gdiplus::RectF(pad, text_y, content_w, 48.0f), &sf_left, &br_white);
        g.DrawString(w_artist.c_str(), -1, &font_artist, Gdiplus::RectF(pad, text_y + 46.0f, content_w, 38.0f), &sf_left, &br_sub);

        /* Barra de progreso + tiempos */
        float bar_y = text_y + 104.0f;
        float bar_h = 8.0f;
        Gdiplus::GraphicsPath track_path;
        add_round_rect(track_path, pad, bar_y, content_w, bar_h, 4.0f);
        Gdiplus::SolidBrush br_track(Gdiplus::Color(58, 255, 255, 255));
        g.FillPath(&br_track, &track_path);

        if (g_m.has_progress && g_m.duration_sec > 0.5) {
            double frac = elapsed / g_m.duration_sec;
            if (frac < 0.0) frac = 0.0;
            if (frac > 1.0) frac = 1.0;
            float fill_w = (float)(content_w * frac);
            if (fill_w < bar_h) fill_w = bar_h;

            Gdiplus::GraphicsPath fill_path;
            add_round_rect(fill_path, pad, bar_y, fill_w, bar_h, 4.0f);
            Gdiplus::SolidBrush br_fill(Gdiplus::Color(220, 255, 255, 255));
            g.FillPath(&br_fill, &fill_path);

            wchar_t t_left[32], t_right[32];
            format_mmss(elapsed, 0, t_left, 32);
            format_mmss(g_m.duration_sec - elapsed, 1, t_right, 32);
            g.DrawString(t_left, -1, &font_time, Gdiplus::RectF(pad, bar_y + 16.0f, 120.0f, 28.0f), &sf_left, &br_muted);
            g.DrawString(t_right, -1, &font_time, Gdiplus::RectF(pad + content_w - 120.0f, bar_y + 16.0f, 120.0f, 28.0f), &sf_right, &br_muted);
        }
    } else {
        /* --- CABECERA COMPACTA PARA VISTAS DE LETRA Y COLA --- */
        draw_cover_art(g, pad, 46.0f, 86.0f, 14.0f, 0);
        g.DrawString(w_title.c_str(), -1, &font_mini_title, Gdiplus::RectF(pad + 106.0f, 54.0f, content_w - 106.0f, 36.0f), &sf_left, &br_white);
        g.DrawString(w_artist.c_str(), -1, &font_mini_sub, Gdiplus::RectF(pad + 106.0f, 90.0f, content_w - 106.0f, 30.0f), &sf_left, &br_sub);

        Gdiplus::Pen div_pen(Gdiplus::Color(35, 255, 255, 255), 1.0f);
        g.DrawLine(&div_pen, pad, 152.0f, pad + content_w, 152.0f);

        Gdiplus::RectF body_rc(pad, 168.0f, content_w, 735.0f);
        Gdiplus::GraphicsState saved = g.Save();
        g.SetClip(body_rc);

        if (g_m.view_mode == VIEW_LYRICS) {
            if (g_m.lyrics_loading) {
                g.DrawString(L"Buscando letra...", -1, &font_artist,
                             Gdiplus::RectF(pad, 470.0f, content_w, 44.0f), &sf_center, &br_sub);
            } else if (g_m.lyrics.empty()) {
                g.DrawString(L"Letra no disponible para esta canci\u00F3n", -1, &font_mini_sub,
                             Gdiplus::RectF(pad, 470.0f, content_w, 44.0f), &sf_center, &br_sub);
            } else if (g_m.lyrics_synced) {
                double lyric_time = elapsed + (double)g_m.lyrics_offset_ms / 1000.0;
                int active_idx = 0;
                for (size_t i = 0; i < g_m.lyrics.size(); i++) {
                    if (g_m.lyrics[i].time_sec <= lyric_time) active_idx = (int)i;
                }

                ULONGLONG now_anim = GetTickCount64();
                float dt = (g_m.last_anim_ms > 0) ? ((float)(now_anim - g_m.last_anim_ms) / 1000.0f) : 0.016f;
                if (dt < 0.001f) dt = 0.001f;
                if (dt > 0.1f) dt = 0.1f;
                g_m.last_anim_ms = now_anim;

                std::vector<float> heights(g_m.lyrics.size(), 48.0f);
                float active_y_raw = 0.0f;
                float total_y = 0.0f;
                for (size_t i = 0; i < g_m.lyrics.size(); i++) {
                    Gdiplus::RectF bound;
                    g.MeasureString(g_m.lyrics[i].text.c_str(), -1, &font_lyric_active,
                                    Gdiplus::RectF(0, 0, content_w, 600.0f), &sf_wrap, &bound);
                    heights[i] = bound.Height + 24.0f;
                    if ((int)i == active_idx) active_y_raw = total_y;
                    total_y += heights[i];
                }

                float target_scroll = active_y_raw + g_m.lyrics_scroll_offset;
                if (!g_m.scroll_initialized) {
                    g_m.smooth_scroll_y = target_scroll;
                    g_m.scroll_initialized = 1;
                    for (size_t i = 0; i < g_m.lyrics.size(); i++) {
                        g_m.lyrics[i].focus = ((int)i == active_idx) ? 1.0f : 0.0f;
                    }
                } else {
                    float ks = 1.0f - expf(-9.5f * dt);
                    g_m.smooth_scroll_y += (target_scroll - g_m.smooth_scroll_y) * ks;
                    if (fabsf(target_scroll - g_m.smooth_scroll_y) < 0.35f) {
                        g_m.smooth_scroll_y = target_scroll;
                    }
                }

                int still_anim = (fabsf(target_scroll - g_m.smooth_scroll_y) > 0.35f) ? 1 : 0;
                float kf = 1.0f - expf(-10.5f * dt);
                for (size_t i = 0; i < g_m.lyrics.size(); i++) {
                    float target_f = ((int)i == active_idx) ? 1.0f : 0.0f;
                    g_m.lyrics[i].focus += (target_f - g_m.lyrics[i].focus) * kf;
                    if (fabsf(target_f - g_m.lyrics[i].focus) < 0.01f) {
                        g_m.lyrics[i].focus = target_f;
                    } else {
                        still_anim = 1;
                    }
                }
                g_m.is_animating = still_anim;

                float cur_y = 395.0f - g_m.smooth_scroll_y;
                for (size_t i = 0; i < g_m.lyrics.size(); i++) {
                    if (cur_y + heights[i] >= 150.0f && cur_y <= 920.0f) {
                        float focus = g_m.lyrics[i].focus;
                        float edge_fade = 1.0f;
                        if (cur_y < 235.0f) edge_fade = (cur_y - 155.0f) / 80.0f;
                        else if (cur_y > 810.0f) edge_fade = (905.0f - cur_y) / 95.0f;
                        if (edge_fade < 0.0f) edge_fade = 0.0f;
                        if (edge_fade > 1.0f) edge_fade = 1.0f;

                        BYTE alpha = (BYTE)((88.0f + 164.0f * focus) * edge_fade);
                        float sc = 0.91f + 0.09f * focus;
                        Gdiplus::GraphicsState ls = g.Save();
                        g.TranslateTransform(pad, cur_y);
                        g.ScaleTransform(sc, sc);
                        Gdiplus::SolidBrush lbr(Gdiplus::Color(alpha, 255, 255, 255));
                        g.DrawString(g_m.lyrics[i].text.c_str(), -1, &font_lyric_active,
                                     Gdiplus::RectF(0.0f, 0.0f, content_w, heights[i]), &sf_wrap, &lbr);
                        g.Restore(ls);
                    }
                    cur_y += heights[i];
                }
            } else {
                float cur_y = 180.0f - g_m.lyrics_scroll_offset;
                for (size_t i = 0; i < g_m.lyrics.size(); i++) {
                    float lh = 34.0f;
                    if (!g_m.lyrics[i].text.empty()) {
                        Gdiplus::RectF bound;
                        g.MeasureString(g_m.lyrics[i].text.c_str(), -1, &font_lyric_plain,
                                        Gdiplus::RectF(0, 0, content_w, 400.0f), &sf_wrap, &bound);
                        lh = bound.Height + 10.0f;
                        if (cur_y + lh >= 150.0f && cur_y <= 920.0f) {
                            g.DrawString(g_m.lyrics[i].text.c_str(), -1, &font_lyric_plain,
                                         Gdiplus::RectF(pad, cur_y, content_w, lh), &sf_wrap, &br_white);
                        }
                    }
                    cur_y += lh;
                }
            }
        } else {
            /* --- VISTA DE COLA / HISTORIAL DE SESION --- */
            g.DrawString(L"Historial de esta sesi\u00F3n", -1, &font_mini_title,
                         Gdiplus::RectF(pad, 174.0f, content_w, 36.0f), &sf_left, &br_white);
            g.DrawString(L"AirPlay no transmite la lista de pr\u00F3ximas canciones del iPhone", -1, &font_time,
                         Gdiplus::RectF(pad, 212.0f, content_w, 28.0f), &sf_left, &br_muted);

            float cy = 260.0f - g_m.queue_scroll_offset;
            for (size_t i = 0; i < g_m.history.size(); i++) {
                if (cy + 78.0f >= 240.0f && cy <= 910.0f) {
                    if (i == 0) {
                        Gdiplus::GraphicsPath row_bg;
                        add_round_rect(row_bg, pad, cy - 6.0f, content_w, 72.0f, 14.0f);
                        Gdiplus::SolidBrush rbr(Gdiplus::Color(30, 255, 255, 255));
                        g.FillPath(&rbr, &row_bg);
                    }
                    std::wstring tline = (i == 0) ? (L"\u25B6  " + g_m.history[i].title) : g_m.history[i].title;
                    g.DrawString(tline.c_str(), -1, &font_mini_title,
                                 Gdiplus::RectF(pad + 14.0f, cy, content_w - 28.0f, 34.0f), &sf_left,
                                 (i == 0) ? &br_white : &br_sub);
                    g.DrawString(g_m.history[i].artist.c_str(), -1, &font_mini_sub,
                                 Gdiplus::RectF(pad + 14.0f, cy + 34.0f, content_w - 28.0f, 28.0f), &sf_left, &br_muted);
                }
                cy += 82.0f;
            }
        }
        g.Restore(saved);
    }

    /* --- BOTONES DE TRANSPORTE (siempre visibles abajo: <<   ||   >>) --- */
    float ty = 975.0f;
    if (g_m.hover_btn == MUSIC_ACT_PREV) {
        Gdiplus::SolidBrush hb(Gdiplus::Color(32, 255, 255, 255));
        g.FillEllipse(&hb, 240.0f - 44.0f, ty - 44.0f, 88.0f, 88.0f);
    } else if (g_m.hover_btn == MUSIC_ACT_PLAYPAUSE) {
        Gdiplus::SolidBrush hb(Gdiplus::Color(32, 255, 255, 255));
        g.FillEllipse(&hb, 420.0f - 50.0f, ty - 50.0f, 100.0f, 100.0f);
    } else if (g_m.hover_btn == MUSIC_ACT_NEXT) {
        Gdiplus::SolidBrush hb(Gdiplus::Color(32, 255, 255, 255));
        g.FillEllipse(&hb, 600.0f - 44.0f, ty - 44.0f, 88.0f, 88.0f);
    }

    Gdiplus::Color c_btn(245, 255, 255, 255);
    draw_prev_icon(g, 240.0f, ty, c_btn);
    draw_play_pause_icon(g, 420.0f, ty, g_m.is_playing, c_btn);
    draw_next_icon(g, 600.0f, ty, c_btn);

    /* --- BARRA INFERIOR: Letra | AirPlay -> PC | Cola --- */
    float by = 1074.0f;
    draw_lyrics_icon(g, 154.0f, by, g_m.view_mode == VIEW_LYRICS, g_m.hover_btn == MUSIC_ACT_LYRICS);
    draw_queue_icon(g, 686.0f, by, g_m.view_mode == VIEW_QUEUE, g_m.hover_btn == MUSIC_ACT_QUEUE);

    draw_airplay_mini_icon(g, 420.0f, by - 12.0f, Gdiplus::Color(220, 255, 255, 255));
    char badge_utf8[180];
    snprintf(badge_utf8, sizeof(badge_utf8), "iPhone \u2192 %s", g_m.device_name);
    std::wstring w_badge = utf8_to_wstr(badge_utf8);
    g.DrawString(w_badge.c_str(), -1, &font_badge, Gdiplus::RectF(230.0f, by + 10.0f, 380.0f, 26.0f), &sf_center, &br_sub);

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