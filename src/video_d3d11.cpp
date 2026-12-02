#define _WIN32_WINNT 0x0600
#include <windows.h>
#include <shellapi.h>
#include <d3d11.h>
#include <dxgi.h>
#include <d3dcompiler.h>
#include <dwmapi.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
#include <libavutil/imgutils.h>
#include <libavutil/log.h>
}

#include "resource.h"
#include "video_d3d11.h"
#include "music_ui.h"
#include "audio_wasapi.h"
#include "dacp_client.h"

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif

#define WM_APP_NEW_FRAME    (WM_APP + 1)
#define WM_APP_HIDE         (WM_APP + 2)
#define WM_APP_QUIT         (WM_APP + 3)
#define WM_APP_MUSIC_REDRAW (WM_APP + 4)
#define WM_APP_TRAY         (WM_APP + 10)

#define TIMER_MUSIC_TICK 101

#define MENU_STATUS_HEADER   2000
#define MENU_PRESET_LOW      2001
#define MENU_PRESET_BALANCED 2002
#define MENU_PRESET_HIGH     2003
#define MENU_PRESET_ULTRA    2004
#define MENU_FPS_30          2010
#define MENU_FPS_60          2011
#define MENU_TOGGLE_VSYNC    2020
#define MENU_TOGGLE_ASPECT   2021
#define MENU_FULLSCREEN      2030
#define MENU_OPEN_CFG        2031
#define MENU_SHOW_WINDOW     2032
#define MENU_EXIT_APP        2099

enum DisplayMode {
    MODE_IDLE = 0,
    MODE_VIDEO = 1,
    MODE_MUSIC = 2
};

static const char *g_hlsl =
    "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
    "VSOut vs_main(uint id : SV_VertexID) {\n"
    "    VSOut o;\n"
    "    float2 uv = float2((id << 1) & 2, id & 2);\n"
    "    o.uv = uv;\n"
    "    o.pos = float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, 0.0f, 1.0f);\n"
    "    return o;\n"
    "}\n"
    "Texture2D tex0 : register(t0);\n"
    "SamplerState smp0 : register(s0);\n"
    "float4 ps_main(VSOut i) : SV_Target {\n"
    "    return tex0.Sample(smp0, i.uv);\n"
    "}\n";

struct VideoState {
    CRITICAL_SECTION dec_lock;
    CRITICAL_SECTION frame_lock;
    int locks_ready;

    AVCodecContext *codec_ctx;
    AVFrame *av_frame;
    AVPacket *av_pkt;
    SwsContext *sws_ctx;
    int sws_w;
    int sws_h;
    int sws_fmt;
    int sws_range;
    int sws_cs;

    uint8_t *bgra_buf;
    int bgra_w;
    int bgra_h;
    int bgra_stride;
    int frame_dirty;
    volatile LONG frame_msg_pending;
    volatile LONG mode;
    UINT music_timer_ms;

    AirPlayConfig cfg;
    char cfg_path[MAX_PATH];
    VideoConfigChangedCb on_cfg_change;
    VideoExitRequestedCb on_exit_req;

    HANDLE ui_thread;
    HANDLE ui_ready_ev;
    HWND hwnd;
    HICON hicon_big;
    HICON hicon_small;
    NOTIFYICONDATAW nid;
    int tray_added;
    UINT msg_taskbar_created;
    char title[128];

    ID3D11Device *device;
    ID3D11DeviceContext *ctx;
    IDXGISwapChain *swapchain;
    ID3D11RenderTargetView *rtv;
    ID3D11VertexShader *vs;
    ID3D11PixelShader *ps;
    ID3D11SamplerState *sampler;
    ID3D11RasterizerState *rast;
    ID3D11Texture2D *video_tex;
    ID3D11ShaderResourceView *video_srv;
    int tex_w;
    int tex_h;
    int client_w;
    int client_h;
    float vp_x;
    float vp_y;
    float vp_w;
    float vp_h;
    int hover_hand;
    int drag_active;
    int tracking_mouse;

    int is_fullscreen;
    WINDOWPLACEMENT saved_placement;
    DWORD saved_style;
};

static VideoState g_v;

template <typename T>
static void safe_release(T *&p) {
    if (p) {
        p->Release();
        p = NULL;
    }
}

static void on_music_redraw_from_lyrics(void) {
    if (g_v.hwnd && g_v.mode == MODE_MUSIC) {
        PostMessageW(g_v.hwnd, WM_APP_MUSIC_REDRAW, 0, 0);
    }
}

static void tray_add(HWND hwnd) {
    if (!hwnd || g_v.tray_added) return;
    memset(&g_v.nid, 0, sizeof(g_v.nid));
    g_v.nid.cbSize = sizeof(g_v.nid);
    g_v.nid.hWnd = hwnd;
    g_v.nid.uID = 1;
    g_v.nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_v.nid.uCallbackMessage = WM_APP_TRAY;
    g_v.nid.hIcon = g_v.hicon_small ? g_v.hicon_small : g_v.hicon_big;

    char tip_utf8[128];
    snprintf(tip_utf8, sizeof(tip_utf8), "AirPlay - %s", g_v.title);
    MultiByteToWideChar(CP_UTF8, 0, tip_utf8, -1, g_v.nid.szTip, 128);
    g_v.nid.szTip[127] = L'\0';

    if (Shell_NotifyIconW(NIM_ADD, &g_v.nid)) {
        g_v.tray_added = 1;
    }
}

static void tray_remove(void) {
    if (g_v.tray_added) {
        Shell_NotifyIconW(NIM_DELETE, &g_v.nid);
        g_v.tray_added = 0;
    }
}

static int d3d_create_rtv(void) {
    safe_release(g_v.rtv);
    ID3D11Texture2D *backbuf = NULL;
    HRESULT hr = g_v.swapchain->GetBuffer(0, IID_ID3D11Texture2D, (void **)&backbuf);
    if (FAILED(hr) || !backbuf) return -1;
    hr = g_v.device->CreateRenderTargetView(backbuf, NULL, &g_v.rtv);
    backbuf->Release();
    return SUCCEEDED(hr) ? 0 : -1;
}

static int d3d_init(HWND hwnd) {
    RECT rc;
    GetClientRect(hwnd, &rc);
    g_v.client_w = (rc.right - rc.left) > 0 ? (rc.right - rc.left) : 640;
    g_v.client_h = (rc.bottom - rc.top) > 0 ? (rc.bottom - rc.top) : 480;

    DXGI_SWAP_CHAIN_DESC sd;
    memset(&sd, 0, sizeof(sd));
    sd.BufferCount = 1;
    sd.BufferDesc.Width = (UINT)g_v.client_w;
    sd.BufferDesc.Height = (UINT)g_v.client_h;
    sd.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hwnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0 };
    D3D_FEATURE_LEVEL chosen = D3D_FEATURE_LEVEL_11_0;

    HRESULT hr = D3D11CreateDeviceAndSwapChain(
        NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0,
        levels, 3, D3D11_SDK_VERSION,
        &sd, &g_v.swapchain, &g_v.device, &chosen, &g_v.ctx
    );
    if (FAILED(hr)) {
        hr = D3D11CreateDeviceAndSwapChain(
            NULL, D3D_DRIVER_TYPE_WARP, NULL, 0,
            levels, 3, D3D11_SDK_VERSION,
            &sd, &g_v.swapchain, &g_v.device, &chosen, &g_v.ctx
        );
        if (FAILED(hr)) return -1;
    }

    if (d3d_create_rtv() != 0) return -1;

    ID3DBlob *vs_blob = NULL;
    ID3DBlob *ps_blob = NULL;
    ID3DBlob *err_blob = NULL;

    hr = D3DCompile(g_hlsl, strlen(g_hlsl), NULL, NULL, NULL, "vs_main", "vs_4_0", 0, 0, &vs_blob, &err_blob);
    if (err_blob) { err_blob->Release(); err_blob = NULL; }
    if (FAILED(hr)) return -1;

    hr = D3DCompile(g_hlsl, strlen(g_hlsl), NULL, NULL, NULL, "ps_main", "ps_4_0", 0, 0, &ps_blob, &err_blob);
    if (err_blob) { err_blob->Release(); err_blob = NULL; }
    if (FAILED(hr)) { vs_blob->Release(); return -1; }

    hr = g_v.device->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), NULL, &g_v.vs);
    vs_blob->Release();
    if (FAILED(hr)) { ps_blob->Release(); return -1; }

    hr = g_v.device->CreatePixelShader(ps_blob->GetBufferPointer(), ps_blob->GetBufferSize(), NULL, &g_v.ps);
    ps_blob->Release();
    if (FAILED(hr)) return -1;

    D3D11_SAMPLER_DESC samp;
    memset(&samp, 0, sizeof(samp));
    samp.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    samp.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp.ComparisonFunc = D3D11_COMPARISON_NEVER;
    samp.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(g_v.device->CreateSamplerState(&samp, &g_v.sampler))) return -1;

    D3D11_RASTERIZER_DESC rd;
    memset(&rd, 0, sizeof(rd));
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    if (FAILED(g_v.device->CreateRasterizerState(&rd, &g_v.rast))) return -1;

    return 0;
}

static void d3d_cleanup(void) {
    safe_release(g_v.video_srv);
    safe_release(g_v.video_tex);
    safe_release(g_v.rast);
    safe_release(g_v.sampler);
    safe_release(g_v.ps);
    safe_release(g_v.vs);
    safe_release(g_v.rtv);
    safe_release(g_v.swapchain);
    safe_release(g_v.ctx);
    safe_release(g_v.device);
    g_v.tex_w = 0;
    g_v.tex_h = 0;
}

static void get_non_client_size(HWND hwnd, int *out_w, int *out_h) {
    DWORD style = (DWORD)GetWindowLongPtrW(hwnd, GWL_STYLE);
    DWORD ex_style = (DWORD)GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    RECT adj = { 0, 0, 0, 0 };
    AdjustWindowRectEx(&adj, style, FALSE, ex_style);
    if (out_w) *out_w = adj.right - adj.left;
    if (out_h) *out_h = adj.bottom - adj.top;
}

static void resize_window_to_content(HWND hwnd, int content_w, int content_h, int is_music) {
    if (content_w <= 0 || content_h <= 0 || g_v.is_fullscreen || IsZoomed(hwnd)) return;

    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi;
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(mon, &mi);

    int work_w = mi.rcWork.right - mi.rcWork.left;
    int work_h = mi.rcWork.bottom - mi.rcWork.top;

    int target_cw, target_ch;
    if (is_music) {
        target_ch = (int)(work_h * 0.72);
        if (target_ch < 540) target_ch = 540;
        if (target_ch > 780) target_ch = 780;
        target_cw = (int)lround((double)target_ch * ((double)content_w / (double)content_h));
    } else {
        int max_w = (int)(work_w * 0.85);
        int max_h = (int)(work_h * 0.85);
        double scale = (double)max_h / (double)content_h;
        if ((double)content_w * scale > (double)max_w) {
            scale = (double)max_w / (double)content_w;
        }
        if (scale > 1.0) scale = 1.0;
        target_cw = (int)lround(content_w * scale);
        target_ch = (int)lround(content_h * scale);
        if (target_cw < 240) target_cw = 240;
        if (target_ch < 240) target_ch = 240;
    }

    int nc_w = 0, nc_h = 0;
    get_non_client_size(hwnd, &nc_w, &nc_h);
    int win_w = target_cw + nc_w;
    int win_h = target_ch + nc_h;
    int x = mi.rcWork.left + (work_w - win_w) / 2;
    int y = mi.rcWork.top + (work_h - win_h) / 2;

    SetWindowPos(hwnd, NULL, x, y, win_w, win_h, SWP_NOZORDER | SWP_NOACTIVATE);
}

static void enforce_aspect_ratio_on_sizing(HWND hwnd, WPARAM edge, RECT *r) {
    if (!g_v.cfg.lock_aspect || g_v.is_fullscreen || g_v.tex_w <= 0 || g_v.tex_h <= 0) return;

    double ar = (double)g_v.tex_w / (double)g_v.tex_h;
    int nc_w = 0, nc_h = 0;
    get_non_client_size(hwnd, &nc_w, &nc_h);

    int cw = (r->right - r->left) - nc_w;
    int ch = (r->bottom - r->top) - nc_h;
    int min_side = 240;

    if (edge == WMSZ_LEFT || edge == WMSZ_RIGHT) {
        if (cw < min_side) cw = min_side;
        int new_ch = (int)lround((double)cw / ar);
        if (new_ch < min_side) {
            new_ch = min_side;
            cw = (int)lround((double)new_ch * ar);
        }
        if (edge == WMSZ_LEFT) r->left = r->right - (cw + nc_w);
        else r->right = r->left + (cw + nc_w);
        r->bottom = r->top + (new_ch + nc_h);
    } else if (edge == WMSZ_TOP || edge == WMSZ_BOTTOM) {
        if (ch < min_side) ch = min_side;
        int new_cw = (int)lround((double)ch * ar);
        if (new_cw < min_side) {
            new_cw = min_side;
            ch = (int)lround((double)new_cw / ar);
        }
        if (edge == WMSZ_TOP) r->top = r->bottom - (ch + nc_h);
        else r->bottom = r->top + (ch + nc_h);
        r->right = r->left + (new_cw + nc_w);
    } else {
        if (cw < min_side) cw = min_side;
        int new_ch = (int)lround((double)cw / ar);
        if (new_ch < min_side) {
            new_ch = min_side;
            cw = (int)lround((double)new_ch * ar);
        }
        if (edge == WMSZ_TOPLEFT || edge == WMSZ_BOTTOMLEFT) {
            r->left = r->right - (cw + nc_w);
        } else {
            r->right = r->left + (cw + nc_w);
        }
        if (edge == WMSZ_TOPLEFT || edge == WMSZ_TOPRIGHT) {
            r->top = r->bottom - (new_ch + nc_h);
        } else {
            r->bottom = r->top + (new_ch + nc_h);
        }
    }
}

static void toggle_fullscreen(HWND hwnd) {
    if (!g_v.is_fullscreen) {
        g_v.saved_placement.length = sizeof(WINDOWPLACEMENT);
        GetWindowPlacement(hwnd, &g_v.saved_placement);
        g_v.saved_style = (DWORD)GetWindowLongPtrW(hwnd, GWL_STYLE);

        HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO mi;
        mi.cbSize = sizeof(mi);
        GetMonitorInfoW(mon, &mi);

        SetWindowLongPtrW(hwnd, GWL_STYLE, g_v.saved_style & ~(WS_OVERLAPPEDWINDOW));
        SetWindowPos(
            hwnd, HWND_TOP,
            mi.rcMonitor.left, mi.rcMonitor.top,
            mi.rcMonitor.right - mi.rcMonitor.left,
            mi.rcMonitor.bottom - mi.rcMonitor.top,
            SWP_NOOWNERZORDER | SWP_FRAMECHANGED
        );
        g_v.is_fullscreen = 1;
    } else {
        SetWindowLongPtrW(hwnd, GWL_STYLE, g_v.saved_style);
        SetWindowPlacement(hwnd, &g_v.saved_placement);
        SetWindowPos(hwnd, NULL, 0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        g_v.is_fullscreen = 0;
    }
}

static void refresh_music_frame_locked(void) {
    if (g_v.mode != MODE_MUSIC) return;
    EnterCriticalSection(&g_v.frame_lock);
    if (g_v.bgra_w != MUSIC_UI_W || g_v.bgra_h != MUSIC_UI_H || !g_v.bgra_buf) {
        free(g_v.bgra_buf);
        g_v.bgra_w = MUSIC_UI_W;
        g_v.bgra_h = MUSIC_UI_H;
        g_v.bgra_stride = MUSIC_UI_W * 4;
        g_v.bgra_buf = (uint8_t *)malloc((size_t)g_v.bgra_stride * (size_t)MUSIC_UI_H);
    }
    if (g_v.bgra_buf) {
        if (music_ui_render_bgra(g_v.bgra_buf, MUSIC_UI_W, MUSIC_UI_H) == 0) {
            g_v.frame_dirty = 1;
        }
    }
    LeaveCriticalSection(&g_v.frame_lock);
}

static void d3d_render(void) {
    if (!g_v.device || !g_v.ctx || !g_v.swapchain || !g_v.rtv) return;

    int size_changed = 0;
    int new_w = 0, new_h = 0;
    int is_music = (g_v.mode == MODE_MUSIC);

    EnterCriticalSection(&g_v.frame_lock);
    if (g_v.frame_dirty && g_v.bgra_buf && g_v.bgra_w > 0 && g_v.bgra_h > 0) {
        if (g_v.bgra_w != g_v.tex_w || g_v.bgra_h != g_v.tex_h) {
            safe_release(g_v.video_srv);
            safe_release(g_v.video_tex);

            D3D11_TEXTURE2D_DESC td;
            memset(&td, 0, sizeof(td));
            td.Width = (UINT)g_v.bgra_w;
            td.Height = (UINT)g_v.bgra_h;
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DYNAMIC;
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

            if (SUCCEEDED(g_v.device->CreateTexture2D(&td, NULL, &g_v.video_tex))) {
                g_v.device->CreateShaderResourceView(g_v.video_tex, NULL, &g_v.video_srv);
                g_v.tex_w = g_v.bgra_w;
                g_v.tex_h = g_v.bgra_h;
                size_changed = 1;
                new_w = g_v.tex_w;
                new_h = g_v.tex_h;
            }
        }

        if (g_v.video_tex) {
            D3D11_MAPPED_SUBRESOURCE mapped;
            if (SUCCEEDED(g_v.ctx->Map(g_v.video_tex, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
                int row_bytes = g_v.bgra_w * 4;
                uint8_t *dst = (uint8_t *)mapped.pData;
                const uint8_t *src = g_v.bgra_buf;
                for (int y = 0; y < g_v.bgra_h; y++) {
                    memcpy(dst + y * mapped.RowPitch, src + y * g_v.bgra_stride, (size_t)row_bytes);
                }
                g_v.ctx->Unmap(g_v.video_tex, 0);
            }
        }
        g_v.frame_dirty = 0;
    }
    LeaveCriticalSection(&g_v.frame_lock);

    if (size_changed) {
        if (!is_music) {
            printf("[VIDEO] Resolucion recibida: %dx%d\n", new_w, new_h);
            fflush(stdout);
        }
        resize_window_to_content(g_v.hwnd, new_w, new_h, is_music);
        if (!IsWindowVisible(g_v.hwnd)) {
            ShowWindow(g_v.hwnd, SW_SHOW);
            SetForegroundWindow(g_v.hwnd);
        }
    }

    float clear[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    g_v.ctx->OMSetRenderTargets(1, &g_v.rtv, NULL);
    g_v.ctx->ClearRenderTargetView(g_v.rtv, clear);

    if (g_v.video_srv && g_v.tex_w > 0 && g_v.tex_h > 0 && g_v.client_w > 0 && g_v.client_h > 0) {
        double src_ar = (double)g_v.tex_w / (double)g_v.tex_h;
        double dst_ar = (double)g_v.client_w / (double)g_v.client_h;
        float vp_w, vp_h, vp_x, vp_y;
        if (dst_ar > src_ar) {
            vp_h = (float)g_v.client_h;
            vp_w = (float)(vp_h * src_ar);
            vp_x = ((float)g_v.client_w - vp_w) * 0.5f;
            vp_y = 0.0f;
        } else {
            vp_w = (float)g_v.client_w;
            vp_h = (float)(vp_w / src_ar);
            vp_x = 0.0f;
            vp_y = ((float)g_v.client_h - vp_h) * 0.5f;
        }
        g_v.vp_x = vp_x;
        g_v.vp_y = vp_y;
        g_v.vp_w = vp_w;
        g_v.vp_h = vp_h;

        D3D11_VIEWPORT vp;
        vp.TopLeftX = vp_x;
        vp.TopLeftY = vp_y;
        vp.Width = vp_w;
        vp.Height = vp_h;
        vp.MinDepth = 0.0f;
        vp.MaxDepth = 1.0f;
        g_v.ctx->RSSetViewports(1, &vp);
        g_v.ctx->RSSetState(g_v.rast);
        g_v.ctx->IASetInputLayout(NULL);
        g_v.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        g_v.ctx->VSSetShader(g_v.vs, NULL, 0);
        g_v.ctx->PSSetShader(g_v.ps, NULL, 0);
        g_v.ctx->PSSetShaderResources(0, 1, &g_v.video_srv);
        g_v.ctx->PSSetSamplers(0, 1, &g_v.sampler);
        g_v.ctx->Draw(3, 0);
    }

    g_v.swapchain->Present(g_v.cfg.vsync ? 1 : 0, 0);
}

static int client_to_music_coords(int mx, int my, float *out_vx, float *out_vy) {
    if (g_v.vp_w <= 1.0f || g_v.vp_h <= 1.0f) return 0;
    float vx = ((float)mx - g_v.vp_x) * ((float)MUSIC_UI_W / g_v.vp_w);
    float vy = ((float)my - g_v.vp_y) * ((float)MUSIC_UI_H / g_v.vp_h);
    if (vx < 0.0f || vx > (float)MUSIC_UI_W || vy < 0.0f || vy > (float)MUSIC_UI_H) return 0;
    *out_vx = vx;
    *out_vy = vy;
    return 1;
}

static void update_music_timer(HWND hwnd) {
    if (!hwnd || g_v.mode != MODE_MUSIC) return;
    UINT want = (UINT)music_ui_recommended_tick_ms();
    if (g_v.music_timer_ms != want) {
        g_v.music_timer_ms = want;
        SetTimer(hwnd, TIMER_MUSIC_TICK, want, NULL);
    }
}

static void save_offset_from_ui(void) {
    int ms = music_ui_get_lyrics_offset_ms();
    if (g_v.cfg.lyrics_offset_ms != ms) {
        g_v.cfg.lyrics_offset_ms = ms;
        if (g_v.on_cfg_change) g_v.on_cfg_change(&g_v.cfg);
    }
}

static void handle_music_down(HWND hwnd, int mx, int my) {
    float vx = 0.0f, vy = 0.0f;
    if (!client_to_music_coords(mx, my, &vx, &vy)) return;
    int vol_ch = 0;
    int act = music_ui_on_mouse_down(vx, vy, &vol_ch);
    if (vol_ch) {
        audio_set_volume_linear(music_ui_get_volume_frac());
    }
    if (act == MUSIC_ACT_SEEK || act == MUSIC_ACT_OFFSET_PILL || act == MUSIC_ACT_VOLUME) {
        g_v.drag_active = 1;
        SetCapture(hwnd);
        refresh_music_frame_locked();
        d3d_render();
        update_music_timer(hwnd);
    }
}

static void handle_music_up(HWND hwnd, int mx, int my) {
    if (g_v.drag_active) {
        g_v.drag_active = 0;
        if (GetCapture() == hwnd) ReleaseCapture();
    }
    float vx = 0.0f, vy = 0.0f;
    client_to_music_coords(mx, my, &vx, &vy);
    int seek_ms = -1;
    int offset_changed = 0;
    int vol_pct = -1;
    int act = music_ui_on_mouse_up(vx, vy, &seek_ms, &offset_changed, &vol_pct);

    if (act == MUSIC_ACT_PREV) {
        dacp_send_command_async("previtem");
    } else if (act == MUSIC_ACT_PLAYPAUSE) {
        music_ui_toggle_play_optimistic();
        refresh_music_frame_locked();
        d3d_render();
        dacp_send_command_async("playpause");
    } else if (act == MUSIC_ACT_NEXT) {
        dacp_send_command_async("nextitem");
    } else if (act == MUSIC_ACT_SEEK && seek_ms >= 0) {
        char cmd[96];
        snprintf(cmd, sizeof(cmd), "setproperty?dacp.playingtime=%d", seek_ms);
        dacp_send_command_async(cmd);
        refresh_music_frame_locked();
        d3d_render();
        update_music_timer(hwnd);
    } else if (act == MUSIC_ACT_VOLUME) {
        audio_set_volume_linear(music_ui_get_volume_frac());
        if (vol_pct >= 0) {
            char cmd[96];
            snprintf(cmd, sizeof(cmd), "setproperty?dmcp.volume=%d", vol_pct);
            dacp_send_command_async(cmd);
        }
        refresh_music_frame_locked();
        d3d_render();
        update_music_timer(hwnd);
    } else if (act == MUSIC_ACT_OFFSET_PILL) {
        if (offset_changed) save_offset_from_ui();
        refresh_music_frame_locked();
        d3d_render();
        update_music_timer(hwnd);
    } else if (act == MUSIC_ACT_LYRICS || act == MUSIC_ACT_QUEUE) {
        refresh_music_frame_locked();
        d3d_render();
        update_music_timer(hwnd);
    }
}

static void show_context_menu(HWND hwnd, int from_tray) {
    HMENU menu = CreatePopupMenu();
    HMENU sub_q = CreatePopupMenu();
    HMENU sub_fps = CreatePopupMenu();

    char hdr_utf8[160];
    snprintf(hdr_utf8, sizeof(hdr_utf8), "AirPlay  -  %s", g_v.title);
    wchar_t w_hdr[160];
    MultiByteToWideChar(CP_UTF8, 0, hdr_utf8, -1, w_hdr, 160);
    AppendMenuW(menu, MF_STRING | MF_DISABLED | MF_GRAYED, MENU_STATUS_HEADER, w_hdr);
    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);

    if (from_tray && g_v.mode != MODE_IDLE) {
        AppendMenuW(menu, MF_STRING, MENU_SHOW_WINDOW, L"Mostrar ventana");
        AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
    }

    AppendMenuW(sub_q, MF_STRING | (strcmp(g_v.cfg.preset, "low") == 0 ? MF_CHECKED : 0), MENU_PRESET_LOW, L"Baja (720p)");
    AppendMenuW(sub_q, MF_STRING | (strcmp(g_v.cfg.preset, "balanced") == 0 ? MF_CHECKED : 0), MENU_PRESET_BALANCED, L"Equilibrada (1080p)");
    AppendMenuW(sub_q, MF_STRING | (strcmp(g_v.cfg.preset, "high") == 0 ? MF_CHECKED : 0), MENU_PRESET_HIGH, L"Alta (1440p)");
    AppendMenuW(sub_q, MF_STRING | (strcmp(g_v.cfg.preset, "ultra") == 0 ? MF_CHECKED : 0), MENU_PRESET_ULTRA, L"Ultra (4K)");

    AppendMenuW(sub_fps, MF_STRING | (g_v.cfg.fps <= 30 ? MF_CHECKED : 0), MENU_FPS_30, L"30 FPS");
    AppendMenuW(sub_fps, MF_STRING | (g_v.cfg.fps > 30 ? MF_CHECKED : 0), MENU_FPS_60, L"60 FPS");

    AppendMenuW(menu, MF_POPUP, (UINT_PTR)sub_q, L"Calidad (al reconectar)");
    AppendMenuW(menu, MF_POPUP, (UINT_PTR)sub_fps, L"Cuadros por segundo (al reconectar)");
    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(menu, MF_STRING | (g_v.cfg.vsync ? MF_CHECKED : 0), MENU_TOGGLE_VSYNC, L"VSync (evitar tearing)");
    AppendMenuW(menu, MF_STRING | (g_v.cfg.lock_aspect ? MF_CHECKED : 0), MENU_TOGGLE_ASPECT, L"Mantener relaci\u00F3n de aspecto");
    if (!from_tray) {
        AppendMenuW(menu, MF_STRING | (g_v.is_fullscreen ? MF_CHECKED : 0), MENU_FULLSCREEN, L"Pantalla completa (F)");
    }
    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(menu, MF_STRING, MENU_OPEN_CFG, L"Abrir airplay.cfg");
    AppendMenuW(menu, MF_STRING, MENU_EXIT_APP, L"Salir");

    POINT pt;
    GetCursorPos(&pt);
    if (from_tray) SetForegroundWindow(hwnd);
    UINT cmd = (UINT)TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, NULL);
    if (from_tray) PostMessageW(hwnd, WM_NULL, 0, 0);
    DestroyMenu(menu);

    int cfg_changed = 0;
    switch (cmd) {
        case MENU_SHOW_WINDOW:
            if (g_v.mode != MODE_IDLE) {
                ShowWindow(hwnd, SW_SHOWNORMAL);
                SetForegroundWindow(hwnd);
            }
            break;
        case MENU_PRESET_LOW:      snprintf(g_v.cfg.preset, sizeof(g_v.cfg.preset), "low");      g_v.cfg.width = 0; g_v.cfg.height = 0; cfg_changed = 1; break;
        case MENU_PRESET_BALANCED: snprintf(g_v.cfg.preset, sizeof(g_v.cfg.preset), "balanced"); g_v.cfg.width = 0; g_v.cfg.height = 0; cfg_changed = 1; break;
        case MENU_PRESET_HIGH:     snprintf(g_v.cfg.preset, sizeof(g_v.cfg.preset), "high");     g_v.cfg.width = 0; g_v.cfg.height = 0; cfg_changed = 1; break;
        case MENU_PRESET_ULTRA:    snprintf(g_v.cfg.preset, sizeof(g_v.cfg.preset), "ultra");    g_v.cfg.width = 0; g_v.cfg.height = 0; cfg_changed = 1; break;
        case MENU_FPS_30:          g_v.cfg.fps = 30; cfg_changed = 1; break;
        case MENU_FPS_60:          g_v.cfg.fps = 60; cfg_changed = 1; break;
        case MENU_TOGGLE_VSYNC:    g_v.cfg.vsync = !g_v.cfg.vsync; cfg_changed = 1; break;
        case MENU_TOGGLE_ASPECT:   g_v.cfg.lock_aspect = !g_v.cfg.lock_aspect; cfg_changed = 1; break;
        case MENU_FULLSCREEN:      toggle_fullscreen(hwnd); break;
        case MENU_OPEN_CFG:
            if (g_v.cfg_path[0]) {
                ShellExecuteA(NULL, "open", g_v.cfg_path, NULL, NULL, SW_SHOWNORMAL);
            }
            break;
        case MENU_EXIT_APP:
            if (g_v.on_exit_req) g_v.on_exit_req();
            break;
        default: break;
    }

    if (cfg_changed && g_v.on_cfg_change) {
        g_v.on_cfg_change(&g_v.cfg);
    }
}

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (g_v.msg_taskbar_created != 0 && msg == g_v.msg_taskbar_created) {
        g_v.tray_added = 0;
        tray_add(hwnd);
        return 0;
    }

    switch (msg) {
        case WM_APP_TRAY: {
            UINT ev = LOWORD(lp);
            if (ev == WM_RBUTTONUP || ev == WM_CONTEXTMENU) {
                show_context_menu(hwnd, 1);
            } else if (ev == WM_LBUTTONUP || ev == WM_LBUTTONDBLCLK) {
                if (g_v.mode != MODE_IDLE) {
                    ShowWindow(hwnd, SW_SHOWNORMAL);
                    SetForegroundWindow(hwnd);
                }
            }
            return 0;
        }

        case WM_APP_NEW_FRAME:
            InterlockedExchange(&g_v.frame_msg_pending, 0);
            if (g_v.mode == MODE_VIDEO) {
                KillTimer(hwnd, TIMER_MUSIC_TICK);
                g_v.music_timer_ms = 0;
                g_v.hover_hand = 0;
            }
            d3d_render();
            return 0;

        case WM_APP_MUSIC_REDRAW:
            if (g_v.mode == MODE_MUSIC) {
                music_ui_set_playing_state(audio_is_playing_recent(), 0);
                refresh_music_frame_locked();
                d3d_render();
                update_music_timer(hwnd);
            }
            return 0;

        case WM_TIMER:
            if (wp == TIMER_MUSIC_TICK && g_v.mode == MODE_MUSIC && IsWindowVisible(hwnd)) {
                music_ui_set_playing_state(audio_is_playing_recent(), 0);
                refresh_music_frame_locked();
                d3d_render();
                update_music_timer(hwnd);
            }
            return 0;

        case WM_APP_HIDE:
            KillTimer(hwnd, TIMER_MUSIC_TICK);
            g_v.music_timer_ms = 0;
            g_v.hover_hand = 0;
            g_v.drag_active = 0;
            if (g_v.is_fullscreen) toggle_fullscreen(hwnd);
            ShowWindow(hwnd, SW_HIDE);
            safe_release(g_v.video_srv);
            safe_release(g_v.video_tex);
            g_v.tex_w = 0;
            g_v.tex_h = 0;
            return 0;

        case WM_APP_QUIT:
            KillTimer(hwnd, TIMER_MUSIC_TICK);
            DestroyWindow(hwnd);
            return 0;

        case WM_SIZING:
            enforce_aspect_ratio_on_sizing(hwnd, wp, (RECT *)lp);
            return TRUE;

        case WM_SIZE:
            if (wp != SIZE_MINIMIZED && g_v.swapchain) {
                int w = LOWORD(lp);
                int h = HIWORD(lp);
                if (w > 0 && h > 0) {
                    g_v.client_w = w;
                    g_v.client_h = h;
                    safe_release(g_v.rtv);
                    if (SUCCEEDED(g_v.swapchain->ResizeBuffers(0, (UINT)w, (UINT)h, DXGI_FORMAT_UNKNOWN, 0))) {
                        d3d_create_rtv();
                        d3d_render();
                    }
                }
            }
            return 0;

        case WM_PAINT: {
            PAINTSTRUCT ps;
            BeginPaint(hwnd, &ps);
            d3d_render();
            EndPaint(hwnd, &ps);
            return 0;
        }

        case WM_ERASEBKGND:
            return 1;

        case WM_MOUSEMOVE:
            if (g_v.mode == MODE_MUSIC) {
                if (!g_v.tracking_mouse) {
                    TRACKMOUSEEVENT tme;
                    tme.cbSize = sizeof(tme);
                    tme.dwFlags = TME_LEAVE;
                    tme.hwndTrack = hwnd;
                    tme.dwHoverTime = 0;
                    if (TrackMouseEvent(&tme)) g_v.tracking_mouse = 1;
                }
                int mx = (int)(short)LOWORD(lp);
                int my = (int)(short)HIWORD(lp);
                float vx = -1.0f, vy = -1.0f;
                client_to_music_coords(mx, my, &vx, &vy);
                int vol_ch = 0;
                int st = music_ui_on_mouse_move(vx, vy, &vol_ch);
                if (vol_ch) {
                    audio_set_volume_linear(music_ui_get_volume_frac());
                }
                g_v.hover_hand = (st == 2 || st == 3) ? 1 : 0;
                if (st == 1 || st == 2) {
                    refresh_music_frame_locked();
                    d3d_render();
                    update_music_timer(hwnd);
                }
            }
            return 0;

        case WM_MOUSELEAVE:
            g_v.tracking_mouse = 0;
            g_v.hover_hand = 0;
            if (g_v.mode == MODE_MUSIC && !g_v.drag_active) {
                music_ui_on_mouse_leave();
                refresh_music_frame_locked();
                d3d_render();
                update_music_timer(hwnd);
            }
            return 0;

        case WM_SETCURSOR:
            if (LOWORD(lp) == HTCLIENT && g_v.mode == MODE_MUSIC && g_v.hover_hand) {
                SetCursor(LoadCursorW(NULL, MAKEINTRESOURCEW(32649)));
                return TRUE;
            }
            break;

        case WM_LBUTTONDOWN:
            if (g_v.mode == MODE_MUSIC) {
                handle_music_down(hwnd, (int)(short)LOWORD(lp), (int)(short)HIWORD(lp));
            }
            return 0;

        case WM_LBUTTONUP:
            if (g_v.mode == MODE_MUSIC) {
                handle_music_up(hwnd, (int)(short)LOWORD(lp), (int)(short)HIWORD(lp));
            }
            return 0;

        case WM_CAPTURECHANGED:
            g_v.drag_active = 0;
            return 0;

        case WM_LBUTTONDBLCLK:
            if (g_v.mode == MODE_MUSIC) {
                int mx = (int)(short)LOWORD(lp);
                int my = (int)(short)HIWORD(lp);
                float vx = -1.0f, vy = -1.0f;
                if (client_to_music_coords(mx, my, &vx, &vy) && music_ui_hit_test(vx, vy) != MUSIC_ACT_NONE) {
                    /* Tratar el segundo clic rapido sobre controles como bajada normal (evita triple toggle) */
                    handle_music_down(hwnd, mx, my);
                    return 0;
                }
            }
            toggle_fullscreen(hwnd);
            return 0;

        case WM_MOUSEWHEEL:
            if (g_v.mode == MODE_MUSIC) {
                POINT pt = { (int)(short)LOWORD(lp), (int)(short)HIWORD(lp) };
                ScreenToClient(hwnd, &pt);
                float vx = -1.0f, vy = -1.0f;
                client_to_music_coords(pt.x, pt.y, &vx, &vy);
                int offset_changed = 0;
                int vol_pct = -1;
                music_ui_on_scroll(vx, vy, (int)(short)HIWORD(wp), &offset_changed, &vol_pct);
                if (offset_changed) save_offset_from_ui();
                if (vol_pct >= 0) {
                    audio_set_volume_linear(music_ui_get_volume_frac());
                    char cmd[96];
                    snprintf(cmd, sizeof(cmd), "setproperty?dmcp.volume=%d", vol_pct);
                    dacp_send_command_async(cmd);
                }
                refresh_music_frame_locked();
                d3d_render();
                update_music_timer(hwnd);
            }
            return 0;

        case WM_RBUTTONUP:
            show_context_menu(hwnd, 0);
            return 0;

        case WM_KEYDOWN:
            if (wp == 'F' || wp == VK_F11) {
                toggle_fullscreen(hwnd);
            } else if (wp == VK_ESCAPE && g_v.is_fullscreen) {
                toggle_fullscreen(hwnd);
            } else if (g_v.mode == MODE_MUSIC) {
                if (wp == VK_SPACE) {
                    music_ui_toggle_play_optimistic();
                    refresh_music_frame_locked();
                    d3d_render();
                    dacp_send_command_async("playpause");
                } else if (wp == VK_LEFT) {
                    dacp_send_command_async("previtem");
                } else if (wp == VK_RIGHT) {
                    dacp_send_command_async("nextitem");
                } else if (wp == 'L') {
                    music_ui_toggle_lyrics();
                    refresh_music_frame_locked();
                    d3d_render();
                    update_music_timer(hwnd);
                } else if (wp == 'Q') {
                    music_ui_toggle_queue();
                    refresh_music_frame_locked();
                    d3d_render();
                    update_music_timer(hwnd);
                } else if (wp == VK_OEM_6 || wp == VK_UP) {
                    music_ui_nudge_offset_ms(100);
                    save_offset_from_ui();
                    refresh_music_frame_locked();
                    d3d_render();
                    update_music_timer(hwnd);
                } else if (wp == VK_OEM_4 || wp == VK_DOWN) {
                    music_ui_nudge_offset_ms(-100);
                    save_offset_from_ui();
                    refresh_music_frame_locked();
                    d3d_render();
                    update_music_timer(hwnd);
                }
            }
            return 0;

        case WM_CLOSE:
            KillTimer(hwnd, TIMER_MUSIC_TICK);
            g_v.music_timer_ms = 0;
            g_v.drag_active = 0;
            if (g_v.is_fullscreen) toggle_fullscreen(hwnd);
            ShowWindow(hwnd, SW_HIDE);
            return 0;

        case WM_DESTROY:
            tray_remove();
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static DWORD WINAPI ui_thread_proc(LPVOID arg) {
    (void)arg;
    HINSTANCE hinst = GetModuleHandleW(NULL);
    g_v.msg_taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");

    g_v.hicon_big   = (HICON)LoadImageW(hinst, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON, 32, 32, LR_DEFAULTCOLOR);
    g_v.hicon_small = (HICON)LoadImageW(hinst, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON, 16, 16, LR_DEFAULTCOLOR);

    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = hinst;
    wc.hIcon = g_v.hicon_big;
    wc.hIconSm = g_v.hicon_small;
    wc.hCursor = LoadCursorW(NULL, MAKEINTRESOURCEW(32512));
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.lpszClassName = L"AirPlayD3D11Window";
    RegisterClassExW(&wc);

    wchar_t wtitle[160];
    MultiByteToWideChar(CP_UTF8, 0, g_v.title, -1, wtitle, 160);

    HWND hwnd = CreateWindowExW(
        0,
        L"AirPlayD3D11Window",
        wtitle,
        WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT, 360, 780,
        NULL, NULL, hinst, NULL
    );

    if (hwnd) {
        if (g_v.hicon_big)   SendMessageW(hwnd, WM_SETICON, ICON_BIG, (LPARAM)g_v.hicon_big);
        if (g_v.hicon_small) SendMessageW(hwnd, WM_SETICON, ICON_SMALL, (LPARAM)g_v.hicon_small);
        BOOL dark = TRUE;
        DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
        if (d3d_init(hwnd) != 0) {
            fprintf(stderr, "[VIDEO] Error al inicializar Direct3D 11.\n");
            DestroyWindow(hwnd);
            hwnd = NULL;
        } else {
            tray_add(hwnd);
        }
    }

    g_v.hwnd = hwnd;
    SetEvent(g_v.ui_ready_ev);
    if (!hwnd) return 1;

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    d3d_cleanup();
    if (g_v.hicon_big)   { DestroyIcon(g_v.hicon_big);   g_v.hicon_big = NULL; }
    if (g_v.hicon_small) { DestroyIcon(g_v.hicon_small); g_v.hicon_small = NULL; }
    g_v.hwnd = NULL;
    return 0;
}

extern "C" int video_init(const char *window_title, const char *cfg_path, const AirPlayConfig *initial_cfg,
                          VideoConfigChangedCb on_cfg_change, VideoExitRequestedCb on_exit_req) {
    memset(&g_v, 0, sizeof(g_v));
    InitializeCriticalSection(&g_v.dec_lock);
    InitializeCriticalSection(&g_v.frame_lock);
    g_v.locks_ready = 1;
    g_v.on_cfg_change = on_cfg_change;
    g_v.on_exit_req = on_exit_req;
    if (initial_cfg) g_v.cfg = *initial_cfg;
    else config_defaults(&g_v.cfg);
    if (cfg_path) snprintf(g_v.cfg_path, sizeof(g_v.cfg_path), "%s", cfg_path);

    av_log_set_level(AV_LOG_ERROR);
    snprintf(g_v.title, sizeof(g_v.title), "%s", window_title ? window_title : "AirPlay");
    music_ui_init(g_v.title, on_music_redraw_from_lyrics);
    music_ui_set_lyrics_offset_ms(g_v.cfg.lyrics_offset_ms);

    const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_H264);
    if (!codec) {
        fprintf(stderr, "[VIDEO] No se encontro decodificador H.264 en FFmpeg.\n");
        return -1;
    }

    g_v.codec_ctx = avcodec_alloc_context3(codec);
    if (!g_v.codec_ctx) return -1;
    g_v.codec_ctx->thread_count = 4;
    g_v.codec_ctx->thread_type = FF_THREAD_SLICE;
    g_v.codec_ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
    g_v.codec_ctx->flags2 |= AV_CODEC_FLAG2_FAST;

    if (avcodec_open2(g_v.codec_ctx, codec, NULL) < 0) {
        fprintf(stderr, "[VIDEO] No se pudo abrir decodificador H.264.\n");
        return -1;
    }

    g_v.av_frame = av_frame_alloc();
    g_v.av_pkt = av_packet_alloc();
    if (!g_v.av_frame || !g_v.av_pkt) return -1;

    g_v.ui_ready_ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_v.ui_thread = CreateThread(NULL, 0, ui_thread_proc, NULL, 0, NULL);
    if (!g_v.ui_thread) return -1;

    WaitForSingleObject(g_v.ui_ready_ev, 5000);
    return g_v.hwnd ? 0 : -1;
}

extern "C" void video_apply_config(const AirPlayConfig *cfg) {
    if (!cfg) return;
    g_v.cfg = *cfg;
    music_ui_set_lyrics_offset_ms(g_v.cfg.lyrics_offset_ms);
}

static void video_drain_frames_locked(void) {
    while (avcodec_receive_frame(g_v.codec_ctx, g_v.av_frame) == 0) {
        int w = g_v.av_frame->width;
        int h = g_v.av_frame->height;
        if (w <= 0 || h <= 0) continue;

        AVPixelFormat src_fmt = (AVPixelFormat)g_v.av_frame->format;
        int src_range = (g_v.av_frame->color_range == AVCOL_RANGE_JPEG) ? 1 : 0;
        if (src_fmt == AV_PIX_FMT_YUVJ420P) { src_fmt = AV_PIX_FMT_YUV420P; src_range = 1; }
        else if (src_fmt == AV_PIX_FMT_YUVJ422P) { src_fmt = AV_PIX_FMT_YUV422P; src_range = 1; }
        else if (src_fmt == AV_PIX_FMT_YUVJ444P) { src_fmt = AV_PIX_FMT_YUV444P; src_range = 1; }

        int cs = SWS_CS_ITU709;
        if (g_v.av_frame->colorspace == AVCOL_SPC_BT470BG ||
            g_v.av_frame->colorspace == AVCOL_SPC_SMPTE170M) {
            cs = SWS_CS_ITU601;
        }

        if (!g_v.sws_ctx || g_v.sws_w != w || g_v.sws_h != h ||
            g_v.sws_fmt != (int)src_fmt || g_v.sws_range != src_range || g_v.sws_cs != cs) {
            g_v.sws_ctx = sws_getCachedContext(
                g_v.sws_ctx,
                w, h, src_fmt,
                w, h, AV_PIX_FMT_BGRA,
                SWS_FAST_BILINEAR, NULL, NULL, NULL
            );
            if (g_v.sws_ctx) {
                const int *inv_table = sws_getCoefficients(cs);
                const int *dst_table = sws_getCoefficients(SWS_CS_ITU709);
                sws_setColorspaceDetails(g_v.sws_ctx, inv_table, src_range, dst_table, 1, 0, 1 << 16, 1 << 16);
                g_v.sws_w = w;
                g_v.sws_h = h;
                g_v.sws_fmt = (int)src_fmt;
                g_v.sws_range = src_range;
                g_v.sws_cs = cs;
            }
        }
        if (!g_v.sws_ctx) continue;

        EnterCriticalSection(&g_v.frame_lock);
        if (w != g_v.bgra_w || h != g_v.bgra_h || !g_v.bgra_buf) {
            free(g_v.bgra_buf);
            g_v.bgra_stride = w * 4;
            g_v.bgra_buf = (uint8_t *)malloc((size_t)g_v.bgra_stride * (size_t)h);
            g_v.bgra_w = w;
            g_v.bgra_h = h;
        }
        if (g_v.bgra_buf) {
            uint8_t *dst_planes[1] = { g_v.bgra_buf };
            int dst_lines[1] = { g_v.bgra_stride };
            sws_scale(
                g_v.sws_ctx,
                g_v.av_frame->data, g_v.av_frame->linesize,
                0, h,
                dst_planes, dst_lines
            );
            g_v.frame_dirty = 1;
        }
        LeaveCriticalSection(&g_v.frame_lock);

        if (InterlockedCompareExchange(&g_v.frame_msg_pending, 1, 0) == 0) {
            PostMessageW(g_v.hwnd, WM_APP_NEW_FRAME, 0, 0);
        }
    }
}

extern "C" void video_feed_h264(const uint8_t *data, int len) {
    if (!data || len <= 0 || !g_v.codec_ctx || !g_v.hwnd) return;
    InterlockedExchange(&g_v.mode, MODE_VIDEO);

    EnterCriticalSection(&g_v.dec_lock);
    if (av_new_packet(g_v.av_pkt, len) == 0) {
        memcpy(g_v.av_pkt->data, data, (size_t)len);
        int ret = avcodec_send_packet(g_v.codec_ctx, g_v.av_pkt);
        if (ret == AVERROR(EAGAIN)) {
            video_drain_frames_locked();
            ret = avcodec_send_packet(g_v.codec_ctx, g_v.av_pkt);
        }
        if (ret == 0) {
            video_drain_frames_locked();
        }
        av_packet_unref(g_v.av_pkt);
    }
    LeaveCriticalSection(&g_v.dec_lock);
}

extern "C" void video_notify_audio_active(void) {
    if (!g_v.hwnd) return;
    if (InterlockedCompareExchange(&g_v.mode, MODE_MUSIC, MODE_IDLE) == MODE_IDLE) {
        PostMessageW(g_v.hwnd, WM_APP_MUSIC_REDRAW, 0, 0);
    }
}

extern "C" int video_on_music_metadata(const char *title, const char *artist, const char *album) {
    int changed = music_ui_set_metadata(title, artist, album);
    if (!g_v.hwnd) return changed;
    if (g_v.mode != MODE_VIDEO && (changed || g_v.mode == MODE_IDLE)) {
        InterlockedExchange(&g_v.mode, MODE_MUSIC);
        PostMessageW(g_v.hwnd, WM_APP_MUSIC_REDRAW, 0, 0);
    }
    return changed;
}

extern "C" void video_on_music_coverart(const uint8_t *bytes, int len) {
    music_ui_set_coverart(bytes, len);
    if (!g_v.hwnd) return;
    if (g_v.mode != MODE_VIDEO) {
        InterlockedExchange(&g_v.mode, MODE_MUSIC);
        PostMessageW(g_v.hwnd, WM_APP_MUSIC_REDRAW, 0, 0);
    }
}

extern "C" void video_on_music_progress(uint32_t start, uint32_t curr, uint32_t end) {
    music_ui_set_progress(start, curr, end);
    if (!g_v.hwnd) return;
    if (g_v.mode == MODE_MUSIC) {
        PostMessageW(g_v.hwnd, WM_APP_MUSIC_REDRAW, 0, 0);
    }
}

extern "C" void video_on_music_volume(float frac) {
    music_ui_set_volume_frac(frac);
    if (g_v.hwnd && g_v.mode == MODE_MUSIC) {
        PostMessageW(g_v.hwnd, WM_APP_MUSIC_REDRAW, 0, 0);
    }
}

extern "C" void video_on_music_paused(void) {
    music_ui_set_playing_state(0, 1);
    if (g_v.hwnd && g_v.mode == MODE_MUSIC) {
        PostMessageW(g_v.hwnd, WM_APP_MUSIC_REDRAW, 0, 0);
    }
}

extern "C" void video_on_music_resumed(void) {
    music_ui_set_playing_state(1, 0);
    if (g_v.hwnd && g_v.mode == MODE_MUSIC) {
        PostMessageW(g_v.hwnd, WM_APP_MUSIC_REDRAW, 0, 0);
    }
}

extern "C" void video_flush_decoder(void) {
    if (!g_v.locks_ready) return;
    EnterCriticalSection(&g_v.dec_lock);
    if (g_v.codec_ctx) avcodec_flush_buffers(g_v.codec_ctx);
    LeaveCriticalSection(&g_v.dec_lock);
}

extern "C" void video_on_disconnect(void) {
    InterlockedExchange(&g_v.mode, MODE_IDLE);
    video_flush_decoder();
    music_ui_clear();
    if (g_v.hwnd) {
        PostMessageW(g_v.hwnd, WM_APP_HIDE, 0, 0);
    }
}

extern "C" void video_destroy(void) {
    if (g_v.hwnd) {
        PostMessageW(g_v.hwnd, WM_APP_QUIT, 0, 0);
    }
    if (g_v.ui_thread) {
        WaitForSingleObject(g_v.ui_thread, 3000);
        CloseHandle(g_v.ui_thread);
        g_v.ui_thread = NULL;
    }
    if (g_v.ui_ready_ev) {
        CloseHandle(g_v.ui_ready_ev);
        g_v.ui_ready_ev = NULL;
    }
    if (g_v.sws_ctx) { sws_freeContext(g_v.sws_ctx); g_v.sws_ctx = NULL; }
    if (g_v.av_pkt) { av_packet_free(&g_v.av_pkt); }
    if (g_v.av_frame) { av_frame_free(&g_v.av_frame); }
    if (g_v.codec_ctx) { avcodec_free_context(&g_v.codec_ctx); }
    free(g_v.bgra_buf);
    g_v.bgra_buf = NULL;
    music_ui_destroy();
    if (g_v.locks_ready) {
        DeleteCriticalSection(&g_v.frame_lock);
        DeleteCriticalSection(&g_v.dec_lock);
        g_v.locks_ready = 0;
    }
}

extern "C" void ff_aom_uninit_film_grain_params(void *s) { (void)s; }