#define _WIN32_WINNT 0x0600
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <d3dcompiler.h>
#include <dwmapi.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
#include <libavutil/imgutils.h>
}

#include "video_d3d11.h"

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif

#define WM_APP_NEW_FRAME (WM_APP + 1)
#define WM_APP_HIDE      (WM_APP + 2)
#define WM_APP_QUIT      (WM_APP + 3)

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

    uint8_t *bgra_buf;
    int bgra_w;
    int bgra_h;
    int bgra_stride;
    int frame_dirty;

    HANDLE ui_thread;
    HANDLE ui_ready_ev;
    HWND hwnd;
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

static void resize_window_to_video(HWND hwnd, int vid_w, int vid_h) {
    if (vid_w <= 0 || vid_h <= 0 || g_v.is_fullscreen || IsZoomed(hwnd)) return;

    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi;
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(mon, &mi);

    int work_w = mi.rcWork.right - mi.rcWork.left;
    int work_h = mi.rcWork.bottom - mi.rcWork.top;
    int max_w = (int)(work_w * 0.82);
    int max_h = (int)(work_h * 0.82);

    double scale = (double)max_h / (double)vid_h;
    if ((double)vid_w * scale > (double)max_w) {
        scale = (double)max_w / (double)vid_w;
    }
    if (scale > 1.0) scale = 1.0;

    int target_cw = (int)(vid_w * scale);
    int target_ch = (int)(vid_h * scale);
    if (target_cw < 240) target_cw = 240;
    if (target_ch < 240) target_ch = 240;

    DWORD style = (DWORD)GetWindowLongPtrW(hwnd, GWL_STYLE);
    DWORD ex_style = (DWORD)GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    RECT adj = { 0, 0, target_cw, target_ch };
    AdjustWindowRectEx(&adj, style, FALSE, ex_style);

    int win_w = adj.right - adj.left;
    int win_h = adj.bottom - adj.top;
    int x = mi.rcWork.left + (work_w - win_w) / 2;
    int y = mi.rcWork.top + (work_h - win_h) / 2;

    SetWindowPos(hwnd, NULL, x, y, win_w, win_h, SWP_NOZORDER | SWP_NOACTIVATE);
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

static void d3d_render(void) {
    if (!g_v.device || !g_v.ctx || !g_v.swapchain || !g_v.rtv) return;

    int size_changed = 0;
    int new_w = 0, new_h = 0;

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
        printf("[VIDEO] Resolucion: %dx%d\n", new_w, new_h);
        fflush(stdout);
        resize_window_to_video(g_v.hwnd, new_w, new_h);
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

    g_v.swapchain->Present(1, 0);
}

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_APP_NEW_FRAME:
            d3d_render();
            return 0;

        case WM_APP_HIDE:
            if (g_v.is_fullscreen) toggle_fullscreen(hwnd);
            ShowWindow(hwnd, SW_HIDE);
            safe_release(g_v.video_srv);
            safe_release(g_v.video_tex);
            g_v.tex_w = 0;
            g_v.tex_h = 0;
            return 0;

        case WM_APP_QUIT:
            DestroyWindow(hwnd);
            return 0;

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

        case WM_LBUTTONDBLCLK:
            toggle_fullscreen(hwnd);
            return 0;

        case WM_KEYDOWN:
            if (wp == 'F' || wp == VK_F11) {
                toggle_fullscreen(hwnd);
            } else if (wp == VK_ESCAPE && g_v.is_fullscreen) {
                toggle_fullscreen(hwnd);
            }
            return 0;

        case WM_CLOSE:
            if (g_v.is_fullscreen) toggle_fullscreen(hwnd);
            ShowWindow(hwnd, SW_HIDE);
            return 0;

        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static DWORD WINAPI ui_thread_proc(LPVOID arg) {
    (void)arg;
    HINSTANCE hinst = GetModuleHandleW(NULL);

    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = hinst;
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
        CW_USEDEFAULT, CW_USEDEFAULT, 480, 854,
        NULL, NULL, hinst, NULL
    );

    if (hwnd) {
        BOOL dark = TRUE;
        DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
        if (d3d_init(hwnd) != 0) {
            fprintf(stderr, "[VIDEO] Error al inicializar Direct3D 11.\n");
            DestroyWindow(hwnd);
            hwnd = NULL;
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
    g_v.hwnd = NULL;
    return 0;
}

extern "C" int video_init(const char *window_title) {
    memset(&g_v, 0, sizeof(g_v));
    InitializeCriticalSection(&g_v.dec_lock);
    InitializeCriticalSection(&g_v.frame_lock);
    g_v.locks_ready = 1;

    snprintf(g_v.title, sizeof(g_v.title), "%s", window_title ? window_title : "AirPlay");

    const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_H264);
    if (!codec) {
        fprintf(stderr, "[VIDEO] No se encontro decodificador H.264 en FFmpeg.\n");
        return -1;
    }

    g_v.codec_ctx = avcodec_alloc_context3(codec);
    if (!g_v.codec_ctx) return -1;
    g_v.codec_ctx->thread_count = 4;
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

extern "C" void video_feed_h264(const uint8_t *data, int len) {
    if (!data || len <= 0 || !g_v.codec_ctx || !g_v.hwnd) return;

    EnterCriticalSection(&g_v.dec_lock);
    if (av_new_packet(g_v.av_pkt, len) == 0) {
        memcpy(g_v.av_pkt->data, data, (size_t)len);
        if (avcodec_send_packet(g_v.codec_ctx, g_v.av_pkt) == 0) {
            while (avcodec_receive_frame(g_v.codec_ctx, g_v.av_frame) == 0) {
                int w = g_v.av_frame->width;
                int h = g_v.av_frame->height;
                if (w <= 0 || h <= 0) continue;

                g_v.sws_ctx = sws_getCachedContext(
                    g_v.sws_ctx,
                    w, h, (AVPixelFormat)g_v.av_frame->format,
                    w, h, AV_PIX_FMT_BGRA,
                    SWS_BILINEAR, NULL, NULL, NULL
                );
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

                PostMessageW(g_v.hwnd, WM_APP_NEW_FRAME, 0, 0);
            }
        }
        av_packet_unref(g_v.av_pkt);
    }
    LeaveCriticalSection(&g_v.dec_lock);
}

extern "C" void video_flush_decoder(void) {
    if (!g_v.locks_ready) return;
    EnterCriticalSection(&g_v.dec_lock);
    if (g_v.codec_ctx) avcodec_flush_buffers(g_v.codec_ctx);
    LeaveCriticalSection(&g_v.dec_lock);
}

extern "C" void video_on_disconnect(void) {
    video_flush_decoder();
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
    if (g_v.locks_ready) {
        DeleteCriticalSection(&g_v.frame_lock);
        DeleteCriticalSection(&g_v.dec_lock);
        g_v.locks_ready = 0;
    }
}

extern "C" void ff_aom_uninit_film_grain_params(void *s) { (void)s; }
