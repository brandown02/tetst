#define _WIN32_WINNT 0x0600
#define INITGUID
#include <windows.h>
#include <mmsystem.h>
#include <initguid.h>
#include <mmdeviceapi.h>
#include <audioclient.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/mem.h>
#include <libswresample/swresample.h>
}

#include "audio_wasapi.h"

#ifndef AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
#define AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM 0x80000000
#endif
#ifndef AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY
#define AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY 0x08000000
#endif

#define AUDIO_RING_CAP (1024 * 1024) /* ~5.9 segundos @ 44.1kHz 16-bit estereo */
#define BYTES_PER_MS   176           /* 44100 * 4 / 1000 = 176.4 */

struct AudioState {
    CRITICAL_SECTION dec_lock;
    CRITICAL_SECTION ring_lock;
    int locks_ready;

    AVCodecContext *codec_ctx;
    AVFrame *av_frame;
    AVPacket *av_pkt;
    SwrContext *swr_ctx;
    int swr_in_rate;
    int swr_in_fmt;
    int swr_in_ch;
    unsigned char active_ct;

    uint8_t ring[AUDIO_RING_CAP];
    size_t r_head;
    size_t r_tail;
    size_t r_used;
    int prebuffering;
    int music_mode;

    volatile LONG mirroring_latency_ms;
    volatile ULONGLONG last_pkt_ms;
    volatile LONG flush_req;

    volatile LONG running;
    HANDLE play_thread;
    float gain;
    float volume_frac;
};

static AudioState g_a;

static size_t target_max_bytes_locked(void) {
    int ms = g_a.music_mode ? 1200 : (int)g_a.mirroring_latency_ms;
    if (!g_a.music_mode && ms < 100) ms = 100;
    if (ms < 30) ms = 30;
    if (ms > 2000) ms = 2000;
    size_t b = (size_t)ms * BYTES_PER_MS;
    b = (b + 3) & ~(size_t)3;
    if (b > AUDIO_RING_CAP - 4096) b = AUDIO_RING_CAP - 4096;
    return b;
}

static size_t target_prebuffer_bytes_locked(void) {
    /* Musica (ALAC): 240 ms para absorber Wi-Fi; Espejo (AAC-ELD): 30 ms baja latencia */
    int ms = g_a.music_mode ? 240 : 30;
    size_t b = (size_t)ms * BYTES_PER_MS;
    return (b + 3) & ~(size_t)3;
}

static void ring_clear_locked(void) {
    g_a.r_head = 0;
    g_a.r_tail = 0;
    g_a.r_used = 0;
    g_a.prebuffering = 1;
}

static void ring_push(const uint8_t *pcm, size_t bytes, int is_music) {
    if (!pcm || bytes == 0) return;
    EnterCriticalSection(&g_a.ring_lock);

    if (g_a.music_mode != is_music) {
        g_a.music_mode = is_music;
        g_a.prebuffering = 1;
    }

    size_t max_lat = target_max_bytes_locked();
    if (g_a.r_used + bytes > max_lat) {
        size_t drop = (g_a.r_used + bytes) - max_lat;
        drop = (drop + 3) & ~(size_t)3;
        if (drop >= g_a.r_used) {
            g_a.r_head = 0;
            g_a.r_tail = 0;
            g_a.r_used = 0;
        } else {
            g_a.r_tail = (g_a.r_tail + drop) % AUDIO_RING_CAP;
            g_a.r_used -= drop;
        }
    }
    if (bytes > AUDIO_RING_CAP) {
        pcm += (bytes - AUDIO_RING_CAP);
        bytes = AUDIO_RING_CAP;
        g_a.r_head = 0;
        g_a.r_tail = 0;
        g_a.r_used = 0;
    }

    size_t first = AUDIO_RING_CAP - g_a.r_head;
    if (first > bytes) first = bytes;
    memcpy(g_a.ring + g_a.r_head, pcm, first);
    if (bytes > first) {
        memcpy(g_a.ring, pcm + first, bytes - first);
    }
    g_a.r_head = (g_a.r_head + bytes) % AUDIO_RING_CAP;
    g_a.r_used += bytes;

    if (g_a.prebuffering && g_a.r_used >= target_prebuffer_bytes_locked()) {
        g_a.prebuffering = 0;
    }

    LeaveCriticalSection(&g_a.ring_lock);
}

static size_t ring_available_bytes(void) {
    EnterCriticalSection(&g_a.ring_lock);
    if (g_a.prebuffering) {
        ULONGLONG age = GetTickCount64() - g_a.last_pkt_ms;
        if (g_a.r_used == 0 || age < 180) {
            LeaveCriticalSection(&g_a.ring_lock);
            return 0;
        }
        g_a.prebuffering = 0;
    }
    size_t avail = g_a.r_used & ~(size_t)3;
    LeaveCriticalSection(&g_a.ring_lock);
    return avail;
}

static size_t ring_pop(uint8_t *out, size_t want) {
    EnterCriticalSection(&g_a.ring_lock);
    size_t take = (g_a.r_used < want) ? g_a.r_used : want;
    take &= ~(size_t)3;
    if (take > 0) {
        size_t first = AUDIO_RING_CAP - g_a.r_tail;
        if (first > take) first = take;
        memcpy(out, g_a.ring + g_a.r_tail, first);
        if (take > first) {
            memcpy(out + first, g_a.ring, take - first);
        }
        g_a.r_tail = (g_a.r_tail + take) % AUDIO_RING_CAP;
        g_a.r_used -= take;
    }
    if (g_a.r_used == 0 && g_a.music_mode) {
        g_a.prebuffering = 1;
    }
    LeaveCriticalSection(&g_a.ring_lock);
    return take;
}

static int open_audio_decoder(unsigned char ct) {
    if (g_a.codec_ctx) {
        avcodec_free_context(&g_a.codec_ctx);
    }
    g_a.active_ct = ct;

    if (ct == 1) {
        printf("[AUDIO] Formato: PCM sin comprimir (buffer musica)\n");
        fflush(stdout);
        return 0;
    }

    AVCodecID cid = AV_CODEC_ID_NONE;
    const uint8_t *extra = NULL;
    int extra_len = 0;

    static const uint8_t aac_eld_asc[4] = { 0xF8, 0xE8, 0x50, 0x00 };
    static const uint8_t aac_lc_asc[2]  = { 0x12, 0x10 };
    static const uint8_t alac_cookie[36] = {
        0x00, 0x00, 0x00, 0x24, 'a', 'l', 'a', 'c',
        0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x01, 0x60,
        0x00, 0x10, 0x28, 0x0A, 0x0E, 0x02, 0x00, 0xFF,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0xAC, 0x44
    };

    if (ct == 8) {
        cid = AV_CODEC_ID_AAC;
        extra = aac_eld_asc;
        extra_len = sizeof(aac_eld_asc);
        printf("[AUDIO] Decodificador: AAC-ELD (baja latencia)\n");
    } else if (ct == 4) {
        cid = AV_CODEC_ID_AAC;
        extra = aac_lc_asc;
        extra_len = sizeof(aac_lc_asc);
        printf("[AUDIO] Decodificador: AAC-LC (buffer musica)\n");
    } else if (ct == 2) {
        cid = AV_CODEC_ID_ALAC;
        extra = alac_cookie;
        extra_len = sizeof(alac_cookie);
        printf("[AUDIO] Decodificador: ALAC (buffer musica anti-cortes)\n");
    } else {
        fprintf(stderr, "[AUDIO] Formato ct=%u no soportado.\n", (unsigned)ct);
        return -1;
    }
    fflush(stdout);

    const AVCodec *codec = avcodec_find_decoder(cid);
    if (!codec) return -1;

    g_a.codec_ctx = avcodec_alloc_context3(codec);
    if (!g_a.codec_ctx) return -1;

    g_a.codec_ctx->sample_rate = 44100;
    av_channel_layout_default(&g_a.codec_ctx->ch_layout, 2);

    if (extra && extra_len > 0) {
        g_a.codec_ctx->extradata = (uint8_t *)av_mallocz((size_t)extra_len + AV_INPUT_BUFFER_PADDING_SIZE);
        if (!g_a.codec_ctx->extradata) {
            avcodec_free_context(&g_a.codec_ctx);
            return -1;
        }
        memcpy(g_a.codec_ctx->extradata, extra, (size_t)extra_len);
        g_a.codec_ctx->extradata_size = extra_len;
    }

    if (avcodec_open2(g_a.codec_ctx, codec, NULL) < 0) {
        avcodec_free_context(&g_a.codec_ctx);
        return -1;
    }
    return 0;
}

static DWORD WINAPI wasapi_thread_proc(LPVOID arg) {
    (void)arg;
    timeBeginPeriod(1);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);

    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    int com_init = SUCCEEDED(hr);

    IMMDeviceEnumerator *enumerator = NULL;
    IMMDevice *device = NULL;
    IAudioClient *client = NULL;
    IAudioRenderClient *render = NULL;
    WAVEFORMATEX wfx;
    REFERENCE_TIME hns_buf = 800000; /* 80 ms */
    UINT32 buf_frames = 0;

    hr = CoCreateInstance(CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, IID_IMMDeviceEnumerator, (void **)&enumerator);
    if (FAILED(hr) || !enumerator) goto cleanup;

    hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
    if (FAILED(hr) || !device) goto cleanup;

    hr = device->Activate(IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&client);
    if (FAILED(hr) || !client) goto cleanup;

    memset(&wfx, 0, sizeof(wfx));
    wfx.wFormatTag = WAVE_FORMAT_PCM;
    wfx.nChannels = 2;
    wfx.nSamplesPerSec = 44100;
    wfx.wBitsPerSample = 16;
    wfx.nBlockAlign = (WORD)(wfx.nChannels * wfx.wBitsPerSample / 8);
    wfx.nAvgBytesPerSec = wfx.nSamplesPerSec * wfx.nBlockAlign;

    hr = client->Initialize(
        AUDCLNT_SHAREMODE_SHARED,
        AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
        hns_buf, 0, &wfx, NULL
    );
    if (FAILED(hr)) {
        fprintf(stderr, "[AUDIO] Error al iniciar WASAPI (0x%08lX)\n", (unsigned long)hr);
        goto cleanup;
    }

    client->GetBufferSize(&buf_frames);
    hr = client->GetService(IID_IAudioRenderClient, (void **)&render);
    if (FAILED(hr) || !render) goto cleanup;

    hr = client->Start();
    if (FAILED(hr)) goto cleanup;

    while (g_a.running) {
        if (InterlockedExchange(&g_a.flush_req, 0) != 0) {
            client->Stop();
            client->Reset();
            client->Start();
            Sleep(4);
            continue;
        }

        UINT32 padding = 0;
        if (FAILED(client->GetCurrentPadding(&padding))) {
            Sleep(8);
            continue;
        }
        UINT32 avail = (buf_frames > padding) ? (buf_frames - padding) : 0;
        if (avail > 0) {
            UINT32 ring_frames = (UINT32)(ring_available_bytes() / 4);
            if (ring_frames > 0) {
                UINT32 take_frames = (avail < ring_frames) ? avail : ring_frames;
                BYTE *dst = NULL;
                if (SUCCEEDED(render->GetBuffer(take_frames, &dst)) && dst) {
                    size_t want_bytes = (size_t)take_frames * 4;
                    size_t got = ring_pop(dst, want_bytes);
                    if (got < want_bytes) {
                        memset(dst + got, 0, want_bytes - got);
                    }
                    render->ReleaseBuffer(take_frames, 0);
                }
            } else if (padding < 441) {
                UINT32 sil = (avail < 220) ? avail : 220;
                BYTE *dst = NULL;
                if (SUCCEEDED(render->GetBuffer(sil, &dst)) && dst) {
                    memset(dst, 0, (size_t)sil * 4);
                    render->ReleaseBuffer(sil, 0);
                }
            }
        }
        Sleep(4);
    }

    client->Stop();

cleanup:
    if (render) render->Release();
    if (client) client->Release();
    if (device) device->Release();
    if (enumerator) enumerator->Release();
    if (com_init) CoUninitialize();
    timeEndPeriod(1);
    return 0;
}

extern "C" void audio_set_max_latency_ms(int ms) {
    if (ms < 25) ms = 25;
    if (ms > 250) ms = 250;
    InterlockedExchange(&g_a.mirroring_latency_ms, (LONG)ms);
}

extern "C" int audio_init(int mirroring_latency_ms) {
    memset(&g_a, 0, sizeof(g_a));
    InitializeCriticalSection(&g_a.dec_lock);
    InitializeCriticalSection(&g_a.ring_lock);
    g_a.locks_ready = 1;
    g_a.gain = 1.0f;
    g_a.volume_frac = 1.0f;
    g_a.running = 1;
    g_a.prebuffering = 1;
    audio_set_max_latency_ms(mirroring_latency_ms);

    g_a.av_frame = av_frame_alloc();
    g_a.av_pkt = av_packet_alloc();
    if (!g_a.av_frame || !g_a.av_pkt) return -1;

    g_a.play_thread = CreateThread(NULL, 0, wasapi_thread_proc, NULL, 0, NULL);
    return g_a.play_thread ? 0 : -1;
}

extern "C" void audio_set_volume_db(float volume_db) {
    if (volume_db <= -140.0f) {
        g_a.gain = 0.0f;
        g_a.volume_frac = 0.0f;
    } else {
        float g = powf(10.0f, volume_db / 20.0f);
        if (g < 0.0f) g = 0.0f;
        if (g > 1.0f) g = 1.0f;
        g_a.gain = g;
        float f = (volume_db + 30.0f) / 30.0f;
        if (f < 0.0f) f = 0.0f;
        if (f > 1.0f) f = 1.0f;
        g_a.volume_frac = f;
    }
}

extern "C" void audio_set_volume_linear(float frac) {
    if (frac < 0.0f) frac = 0.0f;
    if (frac > 1.0f) frac = 1.0f;
    g_a.volume_frac = frac;
    if (frac <= 0.001f) {
        g_a.gain = 0.0f;
    } else {
        float db = -30.0f + frac * 30.0f;
        float g = powf(10.0f, db / 20.0f);
        if (g > 1.0f) g = 1.0f;
        g_a.gain = g;
    }
}

extern "C" float audio_get_volume_linear(void) {
    return g_a.volume_frac;
}

extern "C" int audio_is_playing_recent(void) {
    ULONGLONG last = g_a.last_pkt_ms;
    if (last == 0) return 0;
    return (GetTickCount64() - last) < 500 ? 1 : 0;
}

static void audio_drain_frames_locked(int is_music) {
    while (avcodec_receive_frame(g_a.codec_ctx, g_a.av_frame) == 0) {
        int in_rate = g_a.av_frame->sample_rate > 0 ? g_a.av_frame->sample_rate : 44100;
        int in_fmt  = g_a.av_frame->format;
        int in_ch   = g_a.av_frame->ch_layout.nb_channels > 0 ? g_a.av_frame->ch_layout.nb_channels : 2;

        if (!g_a.swr_ctx || g_a.swr_in_rate != in_rate || g_a.swr_in_fmt != in_fmt || g_a.swr_in_ch != in_ch) {
            if (g_a.swr_ctx) swr_free(&g_a.swr_ctx);
            AVChannelLayout out_layout;
            AVChannelLayout in_layout;
            av_channel_layout_default(&out_layout, 2);
            if (g_a.av_frame->ch_layout.nb_channels > 0) {
                av_channel_layout_copy(&in_layout, &g_a.av_frame->ch_layout);
            } else {
                av_channel_layout_default(&in_layout, 2);
            }

            if (swr_alloc_set_opts2(
                    &g_a.swr_ctx,
                    &out_layout, AV_SAMPLE_FMT_S16, 44100,
                    &in_layout, (AVSampleFormat)in_fmt, in_rate,
                    0, NULL) == 0 && swr_init(g_a.swr_ctx) == 0) {
                g_a.swr_in_rate = in_rate;
                g_a.swr_in_fmt  = in_fmt;
                g_a.swr_in_ch   = in_ch;
            } else if (g_a.swr_ctx) {
                swr_free(&g_a.swr_ctx);
            }
            av_channel_layout_uninit(&out_layout);
            av_channel_layout_uninit(&in_layout);
        }

        if (g_a.swr_ctx) {
            int max_out = (int)av_rescale_rnd(
                swr_get_delay(g_a.swr_ctx, in_rate) + g_a.av_frame->nb_samples,
                44100, in_rate, AV_ROUND_UP
            );
            if (max_out > 0 && max_out <= 16384) {
                int16_t pcm_buf[16384 * 2];
                uint8_t *out_planes[1] = { (uint8_t *)pcm_buf };
                int converted = swr_convert(
                    g_a.swr_ctx,
                    out_planes, max_out,
                    (const uint8_t **)g_a.av_frame->extended_data,
                    g_a.av_frame->nb_samples
                );
                if (converted > 0) {
                    float gain = g_a.gain;
                    int total_samples = converted * 2;
                    if (gain < 0.999f) {
                        for (int i = 0; i < total_samples; i++) {
                            pcm_buf[i] = (int16_t)(pcm_buf[i] * gain);
                        }
                    }
                    ring_push((const uint8_t *)pcm_buf, (size_t)converted * 4, is_music);
                }
            }
        }
    }
}

extern "C" void audio_feed_packet(const uint8_t *data, int len, unsigned char ct) {
    if (!data || len <= 0 || !g_a.locks_ready) return;
    g_a.last_pkt_ms = GetTickCount64();

    int is_music = (ct != 8) ? 1 : 0;

    EnterCriticalSection(&g_a.dec_lock);
    if (ct != g_a.active_ct) {
        if (open_audio_decoder(ct) != 0) {
            LeaveCriticalSection(&g_a.dec_lock);
            return;
        }
    }

    if (ct == 1) {
        ring_push(data, (size_t)len, is_music);
        LeaveCriticalSection(&g_a.dec_lock);
        return;
    }

    if (g_a.codec_ctx && av_new_packet(g_a.av_pkt, len) == 0) {
        memcpy(g_a.av_pkt->data, data, (size_t)len);
        int ret = avcodec_send_packet(g_a.codec_ctx, g_a.av_pkt);
        if (ret == AVERROR(EAGAIN)) {
            audio_drain_frames_locked(is_music);
            ret = avcodec_send_packet(g_a.codec_ctx, g_a.av_pkt);
        }
        if (ret == 0) {
            audio_drain_frames_locked(is_music);
        }
        av_packet_unref(g_a.av_pkt);
    }
    LeaveCriticalSection(&g_a.dec_lock);
}

extern "C" void audio_flush_buffer(void) {
    if (!g_a.locks_ready) return;
    g_a.last_pkt_ms = 0;
    EnterCriticalSection(&g_a.ring_lock);
    ring_clear_locked();
    LeaveCriticalSection(&g_a.ring_lock);

    EnterCriticalSection(&g_a.dec_lock);
    if (g_a.codec_ctx) avcodec_flush_buffers(g_a.codec_ctx);
    LeaveCriticalSection(&g_a.dec_lock);

    InterlockedExchange(&g_a.flush_req, 1);
}

extern "C" void audio_destroy(void) {
    InterlockedExchange(&g_a.running, 0);
    if (g_a.play_thread) {
        WaitForSingleObject(g_a.play_thread, 2000);
        CloseHandle(g_a.play_thread);
        g_a.play_thread = NULL;
    }
    if (g_a.swr_ctx) swr_free(&g_a.swr_ctx);
    if (g_a.av_pkt) av_packet_free(&g_a.av_pkt);
    if (g_a.av_frame) av_frame_free(&g_a.av_frame);
    if (g_a.codec_ctx) avcodec_free_context(&g_a.codec_ctx);
    if (g_a.locks_ready) {
        DeleteCriticalSection(&g_a.ring_lock);
        DeleteCriticalSection(&g_a.dec_lock);
        g_a.locks_ready = 0;
    }
}