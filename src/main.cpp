#define _WIN32_WINNT 0x0600
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <type_traits>

extern "C" {
#include "raop.h"
#include "dnssd.h"
#include "stream.h"
#include "logger.h"
}

#include "config.h"
#include "dacp_client.h"
#include "video_d3d11.h"
#include "audio_wasapi.h"

static volatile LONG g_keep_running = 1;
static volatile LONG g_audio_paused_ui = 0;
static unsigned long g_video_frames = 0;
static unsigned long g_audio_packets = 0;
static raop_t *g_raop = NULL;
static AirPlayConfig g_cfg;
static char g_cfg_path[MAX_PATH] = {0};

static void enable_per_monitor_dpi(void) {
    typedef BOOL (WINAPI *SetDpiCtxFn)(HANDLE);
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    if (u32) {
        SetDpiCtxFn fn = (SetDpiCtxFn)GetProcAddress(u32, "SetProcessDpiAwarenessContext");
        if (fn) {
            fn((HANDLE)(intptr_t)-4);
            return;
        }
    }
    SetProcessDPIAware();
}

static void apply_raop_plist(raop_t *raop, const AirPlayConfig *cfg) {
    if (!raop || !cfg) return;
    int w = 2560, h = 1440, fps = 60;
    config_resolve_video(cfg, &w, &h, &fps);
    raop_set_plist(raop, "width", w);
    raop_set_plist(raop, "height", h);
    raop_set_plist(raop, "refreshRate", fps);
    raop_set_plist(raop, "maxFPS", fps);
}

static void on_ui_config_changed(const AirPlayConfig *new_cfg) {
    if (!new_cfg) return;
    g_cfg = *new_cfg;
    config_save(g_cfg_path, &g_cfg);
    video_apply_config(&g_cfg);
    audio_set_max_latency_ms(g_cfg.audio_buffer_ms);
    apply_raop_plist(g_raop, &g_cfg);

    int w = 0, h = 0, fps = 0;
    config_resolve_video(&g_cfg, &w, &h, &fps);
    printf("[CONFIG] Actualizado: preset=%s (%dx%d @ %dfps) | vsync=%d | lock_aspect=%d | audio=%dms\n",
           g_cfg.preset, w, h, fps, g_cfg.vsync, g_cfg.lock_aspect, g_cfg.audio_buffer_ms);
    fflush(stdout);
}

static void on_exit_requested(void) {
    InterlockedExchange(&g_keep_running, 0);
}

static void parse_dmap_tags(const uint8_t *buf, int len, char *title, size_t tcap, char *artist, size_t acap, char *album, size_t alcap) {
    int pos = 0;
    while (pos + 8 <= len) {
        const char *tag = (const char *)(buf + pos);
        uint32_t vlen = ((uint32_t)buf[pos + 4] << 24) |
                        ((uint32_t)buf[pos + 5] << 16) |
                        ((uint32_t)buf[pos + 6] << 8)  |
                        ((uint32_t)buf[pos + 7]);
        pos += 8;
        if (vlen > (uint32_t)(len - pos)) break;

        if (memcmp(tag, "mlit", 4) == 0) {
            parse_dmap_tags(buf + pos, (int)vlen, title, tcap, artist, acap, album, alcap);
        } else if (memcmp(tag, "minm", 4) == 0 && vlen > 0) {
            size_t n = (vlen < tcap - 1) ? vlen : (tcap - 1);
            memcpy(title, buf + pos, n);
            title[n] = '\0';
        } else if (memcmp(tag, "asar", 4) == 0 && vlen > 0) {
            size_t n = (vlen < acap - 1) ? vlen : (acap - 1);
            memcpy(artist, buf + pos, n);
            artist[n] = '\0';
        } else if (memcmp(tag, "asal", 4) == 0 && vlen > 0) {
            size_t n = (vlen < alcap - 1) ? vlen : (alcap - 1);
            memcpy(album, buf + pos, n);
            album[n] = '\0';
        }
        pos += (int)vlen;
    }
}

static void on_audio_metadata(void *cls, const void *buffer, int buflen) {
    (void)cls;
    if (!buffer || buflen <= 0) return;
    char title[256] = {0};
    char artist[256] = {0};
    char album[256] = {0};
    parse_dmap_tags((const uint8_t *)buffer, buflen, title, sizeof(title), artist, sizeof(artist), album, sizeof(album));
    if (title[0] || artist[0] || album[0]) {
        /* Solo imprime en consola cuando cambia la pista (elimina spam repetido) */
        if (video_on_music_metadata(title, artist, album)) {
            printf("[MUSICA] %s - %s (%s)\n", artist[0] ? artist : "?", title[0] ? title : "?", album);
            fflush(stdout);
        }
    }
}

static void on_audio_coverart(void *cls, const void *buffer, int buflen) {
    (void)cls;
    if (buffer && buflen > 0) {
        video_on_music_coverart((const uint8_t *)buffer, buflen);
    } else {
        video_on_music_coverart(NULL, 0);
    }
}

static void on_audio_progress_ptr(void *cls, uint32_t *start, uint32_t *curr, uint32_t *end) {
    (void)cls;
    if (start && curr && end) {
        video_on_music_progress(*start, *curr, *end);
    }
}

static void on_audio_progress_val(void *cls, uint32_t start, uint32_t curr, uint32_t end) {
    (void)cls;
    video_on_music_progress(start, curr, end);
}

template <typename T>
static auto bind_audio_progress(T &o, int) -> decltype(o.audio_set_progress = &on_audio_progress_ptr, void()) {
    o.audio_set_progress = &on_audio_progress_ptr;
}

template <typename T>
static auto bind_audio_progress(T &o, long) -> decltype(o.audio_set_progress = &on_audio_progress_val, void()) {
    o.audio_set_progress = &on_audio_progress_val;
}

static void bind_audio_progress(...) {}

static void on_export_dacp(void *cls, const char *active_remote, const char *dacp_id) {
    (void)cls;
    if (active_remote && dacp_id) {
        dacp_set_credentials(active_remote, dacp_id);
    }
}

template <typename T>
static auto bind_export_dacp(T &o, int) -> decltype(o.export_dacp = &on_export_dacp, void()) {
    o.export_dacp = &on_export_dacp;
}

template <typename T>
static void bind_export_dacp(T &, long) {}

template <typename... Args>
static void on_video_reset_flush(void *cls, Args...) {
    (void)cls;
    video_flush_decoder();
}

template <typename... Args>
static void bind_video_reset_impl(void (*&slot)(void *, Args...)) {
    slot = &on_video_reset_flush<Args...>;
}

template <typename T>
static auto try_bind_video_reset_flush(T &o, int) -> decltype(bind_video_reset_impl(o.video_reset), void()) {
    bind_video_reset_impl(o.video_reset);
}

template <typename T>
static void try_bind_video_reset_flush(T &, long) {}

template <typename R, typename... Args>
static R noop_cb(Args...) {
    if constexpr (std::is_same_v<R, void>) {
        return;
    } else if constexpr (std::is_same_v<R, bool>) {
        return true;
    } else {
        return R{};
    }
}

template <typename R, typename... Args>
static void bind_noop(R (*&slot)(Args...)) {
    if (!slot) slot = &noop_cb<R, Args...>;
}

static intptr_t generic_fallback_cb(void) {
    return 0;
}

#define DEF_OPTIONAL_BINDER(field) \
    template <typename T> \
    static auto try_bind_##field(T &o, int) -> decltype(bind_noop(o.field), void()) { bind_noop(o.field); } \
    template <typename T> \
    static void try_bind_##field(T &, long) {}

DEF_OPTIONAL_BINDER(conn_feedback)
DEF_OPTIONAL_BINDER(conn_reset)
DEF_OPTIONAL_BINDER(conn_teardown)
DEF_OPTIONAL_BINDER(video_reset)
DEF_OPTIONAL_BINDER(video_pause)
DEF_OPTIONAL_BINDER(video_resume)
DEF_OPTIONAL_BINDER(video_report_size)
DEF_OPTIONAL_BINDER(video_set_codec)
DEF_OPTIONAL_BINDER(audio_stop_coverart_rendering)
DEF_OPTIONAL_BINDER(audio_set_client_volume)
DEF_OPTIONAL_BINDER(audio_get_format)
DEF_OPTIONAL_BINDER(report_client_request)
DEF_OPTIONAL_BINDER(display_pin)
DEF_OPTIONAL_BINDER(register_client)
DEF_OPTIONAL_BINDER(check_register)

static LONG WINAPI on_unhandled_crash(EXCEPTION_POINTERS *ep) {
    fprintf(stderr, "\n!!! [CRASH] Excepcion 0x%08lX en direccion %p !!!\n",
            (unsigned long)ep->ExceptionRecord->ExceptionCode,
            ep->ExceptionRecord->ExceptionAddress);
    fflush(stderr);
    return EXCEPTION_EXECUTE_HANDLER;
}

static BOOL WINAPI on_ctrl_c(DWORD ctrl_type) {
    if (ctrl_type == CTRL_C_EVENT || ctrl_type == CTRL_CLOSE_EVENT || ctrl_type == CTRL_BREAK_EVENT) {
        InterlockedExchange(&g_keep_running, 0);
        return TRUE;
    }
    return FALSE;
}

static void on_log(void *cls, int level, const char *msg) {
    (void)cls;
    if (!msg) return;
    if (level <= LOGGER_WARNING ||
        strstr(msg, "raop_rtp") != NULL ||
        strstr(msg, "error") != NULL ||
        strstr(msg, "Error") != NULL) {
        printf("[UxPlay] %s\n", msg);
        fflush(stdout);
    }
}

static void on_conn_init(void *cls) {
    (void)cls;
    g_video_frames = 0;
    g_audio_packets = 0;
    InterlockedExchange(&g_audio_paused_ui, 0);
    printf("\n>>> [CONEXION] Dispositivo AirPlay conectado! <<<\n");
    fflush(stdout);
}

static void on_conn_destroy(void *cls) {
    (void)cls;
    printf("\n<<< [CONEXION] Dispositivo desconectado (frames=%lu, audio=%lu) >>>\n",
           g_video_frames, g_audio_packets);
    fflush(stdout);
    InterlockedExchange(&g_audio_paused_ui, 0);
    dacp_clear();
    video_on_disconnect();
    audio_flush_buffer();
}

static void on_video_process(void *cls, raop_ntp_t *ntp, h264_decode_struct *data) {
    (void)cls; (void)ntp;
    if (!data || !data->data || data->data_len <= 0) return;
    g_video_frames++;
    if (g_video_frames == 1) {
        printf("[VIDEO] Primer frame recibido (%d bytes), abriendo ventana Direct3D 11...\n", data->data_len);
        fflush(stdout);
    }
    video_feed_h264(data->data, data->data_len);
}

static void on_audio_process(void *cls, raop_ntp_t *ntp, audio_decode_struct *data) {
    (void)cls; (void)ntp;
    if (!data || !data->data || data->data_len <= 0) return;
    g_audio_packets++;
    if (g_audio_packets == 1) {
        printf("[AUDIO] Primer paquete recibido (%d bytes, ct=%u)\n", data->data_len, (unsigned)data->ct);
        fflush(stdout);
    }
    if (g_video_frames == 0 && g_audio_packets == 15) {
        video_notify_audio_active();
    }
    if (InterlockedCompareExchange(&g_audio_paused_ui, 0, 1) == 1) {
        video_on_music_resumed();
    }
    audio_feed_packet(data->data, data->data_len, data->ct);
}

static void on_audio_flush(void *cls) {
    (void)cls;
    audio_flush_buffer();
    InterlockedExchange(&g_audio_paused_ui, 1);
    video_on_music_paused();
}

static void on_video_flush(void *cls) {
    (void)cls;
    video_flush_decoder();
}

static void on_audio_volume(void *cls, float volume) {
    (void)cls;
    audio_set_volume_db(volume);
    video_on_music_volume(audio_get_volume_linear());
}

static void get_hw_mac(char hw_addr[6]) {
    unsigned char fallback[6] = { 0x02, 0x41, 0x49, 0x52, 0x50, 0x31 };
    memcpy(hw_addr, fallback, 6);

    ULONG buflen = 16384;
    PIP_ADAPTER_ADDRESSES addrs = (PIP_ADAPTER_ADDRESSES)malloc(buflen);
    if (!addrs) return;
    if (GetAdaptersAddresses(AF_INET, 0, NULL, addrs, &buflen) == ERROR_BUFFER_OVERFLOW) {
        free(addrs);
        addrs = (PIP_ADAPTER_ADDRESSES)malloc(buflen);
        if (!addrs) return;
    }
    if (GetAdaptersAddresses(AF_INET, 0, NULL, addrs, &buflen) == NO_ERROR) {
        for (PIP_ADAPTER_ADDRESSES a = addrs; a; a = a->Next) {
            if (a->OperStatus != IfOperStatusUp) continue;
            if (a->IfType == IF_TYPE_SOFTWARE_LOOPBACK || a->IfType == IF_TYPE_TUNNEL) continue;
            if (a->PhysicalAddressLength == 6) {
                memcpy(hw_addr, a->PhysicalAddress, 6);
                break;
            }
        }
    }
    free(addrs);
}

int main(int argc, char *argv[]) {
    enable_per_monitor_dpi();
    SetUnhandledExceptionFilter(on_unhandled_crash);

    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        fprintf(stderr, "Error al iniciar Winsock2.\n");
        return 1;
    }

    SetConsoleCtrlHandler(on_ctrl_c, TRUE);

    char server_name[128] = {0};
    const char *custom_cfg = NULL;
    for (int i = 1; i + 1 < argc; i++) {
        if (strcmp(argv[i], "--name") == 0) {
            snprintf(server_name, sizeof(server_name), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--config") == 0) {
            custom_cfg = argv[++i];
        }
    }
    if (server_name[0] == '\0') {
        DWORD sz = sizeof(server_name);
        if (!GetComputerNameA(server_name, &sz)) {
            snprintf(server_name, sizeof(server_name), "AirPlay-PC");
        }
    }

    config_init_path(custom_cfg, g_cfg_path, (int)sizeof(g_cfg_path));
    config_load_or_create(g_cfg_path, &g_cfg);

    int cfg_w = 0, cfg_h = 0, cfg_fps = 0;
    config_resolve_video(&g_cfg, &cfg_w, &cfg_h, &cfg_fps);

    char hw_addr[6];
    get_hw_mac(hw_addr);

    char device_id[32];
    snprintf(device_id, sizeof(device_id), "%02X:%02X:%02X:%02X:%02X:%02X",
             (unsigned char)hw_addr[0], (unsigned char)hw_addr[1], (unsigned char)hw_addr[2],
             (unsigned char)hw_addr[3], (unsigned char)hw_addr[4], (unsigned char)hw_addr[5]);

    char tmp_dir[MAX_PATH] = {0};
    char keyfile[MAX_PATH + 64] = {0};
    DWORD tlen = GetTempPathA((DWORD)sizeof(tmp_dir), tmp_dir);
    if (tlen > 0 && tlen < sizeof(tmp_dir)) {
        snprintf(keyfile, sizeof(keyfile), "%sairplay_stage2.pem", tmp_dir);
    } else {
        snprintf(keyfile, sizeof(keyfile), "airplay_stage2.pem");
    }

    printf("===================================================\n");
    printf(" AirPlay Etapa 2.2 - Tray + Apple Music + DACP + Letras\n");
    printf("===================================================\n");
    printf("Nombre visible: %s\n", server_name);
    printf("Configuracion:  %s\n", g_cfg_path);
    printf("Calidad activa: preset=%s (%dx%d @ %dfps) | vsync=%d | aspect=%d | audio=%dms\n",
           g_cfg.preset, cfg_w, cfg_h, cfg_fps, g_cfg.vsync, g_cfg.lock_aspect, g_cfg.audio_buffer_ms);
    printf("Atajos musica:  Espacio=Pausa | Izq/Der=Pista | L=Letra | Q=Cola\n");
    fflush(stdout);

    dacp_init();

    if (video_init(server_name, g_cfg_path, &g_cfg, on_ui_config_changed, on_exit_requested) != 0) {
        fprintf(stderr, "Error al iniciar modulo de video Direct3D 11.\n");
        dacp_destroy();
        WSACleanup();
        return 1;
    }
    if (audio_init(g_cfg.audio_buffer_ms) != 0) {
        fprintf(stderr, "Aviso: no se pudo iniciar audio WASAPI, continuando solo con video.\n");
    }

    raop_callbacks_t cbs;
    memset(&cbs, 0, sizeof(cbs));
    cbs.conn_init          = on_conn_init;
    cbs.conn_destroy       = on_conn_destroy;
    cbs.video_process      = on_video_process;
    cbs.audio_process      = on_audio_process;
    cbs.audio_flush        = on_audio_flush;
    cbs.video_flush        = on_video_flush;
    cbs.audio_set_volume   = on_audio_volume;
    cbs.audio_set_metadata = on_audio_metadata;
    cbs.audio_set_coverart = on_audio_coverart;

    bind_audio_progress(cbs, 0);
    bind_export_dacp(cbs, 0);

    try_bind_conn_feedback(cbs, 0);
    try_bind_conn_reset(cbs, 0);
    try_bind_conn_teardown(cbs, 0);
    try_bind_video_reset_flush(cbs, 0);
    try_bind_video_reset(cbs, 0);
    try_bind_video_pause(cbs, 0);
    try_bind_video_resume(cbs, 0);
    try_bind_video_report_size(cbs, 0);
    try_bind_video_set_codec(cbs, 0);
    try_bind_audio_stop_coverart_rendering(cbs, 0);
    try_bind_audio_set_client_volume(cbs, 0);
    try_bind_audio_get_format(cbs, 0);
    try_bind_report_client_request(cbs, 0);
    try_bind_display_pin(cbs, 0);
    try_bind_register_client(cbs, 0);
    try_bind_check_register(cbs, 0);

    uintptr_t *slots = reinterpret_cast<uintptr_t *>(&cbs);
    size_t num_slots = sizeof(cbs) / sizeof(uintptr_t);
    for (size_t i = 1; i < num_slots; i++) {
        if (slots[i] == 0) {
            slots[i] = reinterpret_cast<uintptr_t>(&generic_fallback_cb);
        }
    }

    raop_t *raop = raop_init(&cbs);
    if (!raop) {
        fprintf(stderr, "Error: raop_init devolvio NULL.\n");
        audio_destroy();
        video_destroy();
        dacp_destroy();
        WSACleanup();
        return 1;
    }
    g_raop = raop;

    if (raop_init2(raop, 0, device_id, keyfile) != 0) {
        fprintf(stderr, "Error: raop_init2 fallo.\n");
        raop_destroy(raop);
        audio_destroy();
        video_destroy();
        dacp_destroy();
        WSACleanup();
        return 1;
    }

    raop_set_log_level(raop, LOGGER_INFO);
    raop_set_log_callback(raop, on_log, NULL);
    apply_raop_plist(raop, &g_cfg);

    int dnssd_err = 0;
    dnssd_t *dnssd = dnssd_init(server_name, (int)strlen(server_name), hw_addr, 6, &dnssd_err, 0);
    if (!dnssd || dnssd_err != 0) {
        fprintf(stderr, "Error: dnssd_init fallo (%d).\n", dnssd_err);
        raop_destroy(raop);
        audio_destroy();
        video_destroy();
        dacp_destroy();
        WSACleanup();
        return 1;
    }

    raop_set_dnssd(raop, dnssd);

    unsigned short port = 7000;
    if (raop_start(raop, &port) < 0) {
        fprintf(stderr, "Error: no se pudo iniciar el servidor en puerto %u.\n", (unsigned)port);
        raop_destroy(raop);
        dnssd_destroy(dnssd);
        audio_destroy();
        video_destroy();
        dacp_destroy();
        WSACleanup();
        return 1;
    }
    raop_set_port(raop, port);

    dnssd_register_raop(dnssd, port);
    dnssd_register_airplay(dnssd, port);

    printf("Servidor escuchando en puerto TCP %u (icono activo en la bandeja del sistema).\n\n", (unsigned)port);
    fflush(stdout);

    ULONGLONG last_cfg_poll = GetTickCount64();
    while (g_keep_running && raop_is_running(raop)) {
        Sleep(200);
        ULONGLONG now = GetTickCount64();
        if (now - last_cfg_poll >= 500) {
            last_cfg_poll = now;
            if (config_check_reload(g_cfg_path, &g_cfg)) {
                video_apply_config(&g_cfg);
                audio_set_max_latency_ms(g_cfg.audio_buffer_ms);
                apply_raop_plist(raop, &g_cfg);
                int nw = 0, nh = 0, nfps = 0;
                config_resolve_video(&g_cfg, &nw, &nh, &nfps);
                printf("[CONFIG] Recargado desde archivo: preset=%s (%dx%d @ %dfps) | vsync=%d | aspect=%d | audio=%dms\n",
                       g_cfg.preset, nw, nh, nfps, g_cfg.vsync, g_cfg.lock_aspect, g_cfg.audio_buffer_ms);
                fflush(stdout);
            }
        }
    }

    printf("\nCerrando receptor...\n");
    fflush(stdout);
    dnssd_unregister_raop(dnssd);
    dnssd_unregister_airplay(dnssd);
    raop_destroy(raop);
    dnssd_destroy(dnssd);
    audio_destroy();
    video_destroy();
    dacp_destroy();
    WSACleanup();
    return 0;
}