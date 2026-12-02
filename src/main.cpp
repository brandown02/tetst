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

#include "video_d3d11.h"
#include "audio_wasapi.h"

static volatile LONG g_keep_running = 1;
static unsigned long g_video_frames = 0;
static unsigned long g_audio_packets = 0;

/* Enlazador seguro para cualquier callback opcional (void, bool o cualquier retorno) */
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
DEF_OPTIONAL_BINDER(audio_set_metadata)
DEF_OPTIONAL_BINDER(audio_set_coverart)
DEF_OPTIONAL_BINDER(audio_stop_coverart_rendering)
DEF_OPTIONAL_BINDER(audio_set_progress)
DEF_OPTIONAL_BINDER(audio_set_client_volume)
DEF_OPTIONAL_BINDER(audio_get_format)
DEF_OPTIONAL_BINDER(report_client_request)
DEF_OPTIONAL_BINDER(display_pin)
DEF_OPTIONAL_BINDER(register_client)
DEF_OPTIONAL_BINDER(check_register)
DEF_OPTIONAL_BINDER(export_dacp)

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
    if (level <= LOGGER_INFO && msg) {
        printf("[UxPlay] %s\n", msg);
        fflush(stdout);
    }
}

static void on_conn_init(void *cls) {
    (void)cls;
    g_video_frames = 0;
    g_audio_packets = 0;
    printf("\n>>> [CONEXION] Dispositivo AirPlay conectado! <<<\n");
    fflush(stdout);
}

static void on_conn_destroy(void *cls) {
    (void)cls;
    printf("\n<<< [CONEXION] Dispositivo desconectado (frames=%lu, audio=%lu) >>>\n",
           g_video_frames, g_audio_packets);
    fflush(stdout);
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
    audio_feed_packet(data->data, data->data_len, data->ct);
}

static void on_audio_flush(void *cls) {
    (void)cls;
    audio_flush_buffer();
}

static void on_video_flush(void *cls) {
    (void)cls;
    video_flush_decoder();
}

static void on_audio_volume(void *cls, float volume) {
    (void)cls;
    audio_set_volume_db(volume);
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
    SetUnhandledExceptionFilter(on_unhandled_crash);

    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        fprintf(stderr, "Error al iniciar Winsock2.\n");
        return 1;
    }

    SetConsoleCtrlHandler(on_ctrl_c, TRUE);

    char server_name[128] = "AirPlay-PC";
    if (argc >= 3 && strcmp(argv[1], "--name") == 0) {
        snprintf(server_name, sizeof(server_name), "%s", argv[2]);
    } else {
        DWORD sz = sizeof(server_name);
        if (!GetComputerNameA(server_name, &sz)) {
            snprintf(server_name, sizeof(server_name), "AirPlay-PC");
        }
    }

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
    printf(" AirPlay Etapa 2 - Direct3D 11 + WASAPI (sin Bonjour)\n");
    printf("===================================================\n");
    printf("Nombre visible en iPhone: %s\n", server_name);
    printf("ID de dispositivo:        %s\n", device_id);
    printf("Atajos ventana: Doble clic o 'F' = Pantalla completa | Esc = Salir\n");
    fflush(stdout);

    if (video_init(server_name) != 0) {
        fprintf(stderr, "Error al iniciar modulo de video Direct3D 11.\n");
        WSACleanup();
        return 1;
    }
    if (audio_init() != 0) {
        fprintf(stderr, "Aviso: no se pudo iniciar audio WASAPI, continuando solo con video.\n");
    }

    raop_callbacks_t cbs;
    memset(&cbs, 0, sizeof(cbs));
    cbs.conn_init        = on_conn_init;
    cbs.conn_destroy     = on_conn_destroy;
    cbs.video_process    = on_video_process;
    cbs.audio_process    = on_audio_process;
    cbs.audio_flush      = on_audio_flush;
    cbs.video_flush      = on_video_flush;
    cbs.audio_set_volume = on_audio_volume;

    try_bind_conn_feedback(cbs, 0);
    try_bind_conn_reset(cbs, 0);
    try_bind_conn_teardown(cbs, 0);
    try_bind_video_reset(cbs, 0);
    try_bind_video_pause(cbs, 0);
    try_bind_video_resume(cbs, 0);
    try_bind_video_report_size(cbs, 0);
    try_bind_video_set_codec(cbs, 0);
    try_bind_audio_set_metadata(cbs, 0);
    try_bind_audio_set_coverart(cbs, 0);
    try_bind_audio_stop_coverart_rendering(cbs, 0);
    try_bind_audio_set_progress(cbs, 0);
    try_bind_audio_set_client_volume(cbs, 0);
    try_bind_audio_get_format(cbs, 0);
    try_bind_report_client_request(cbs, 0);
    try_bind_display_pin(cbs, 0);
    try_bind_register_client(cbs, 0);
    try_bind_check_register(cbs, 0);
    try_bind_export_dacp(cbs, 0);

    /* Seguro final: si UxPlay tiene algun callback extra no listado, evita salto a 0x0 */
    uintptr_t *slots = reinterpret_cast<uintptr_t *>(&cbs);
    size_t num_slots = sizeof(cbs) / sizeof(uintptr_t);
    int patched = 0;
    for (size_t i = 1; i < num_slots; i++) {
        if (slots[i] == 0) {
            slots[i] = reinterpret_cast<uintptr_t>(&generic_fallback_cb);
            patched++;
        }
    }
    if (patched > 0) {
        printf("[UxPlay] %d callback(s) adicional(es) protegidos con fallback.\n", patched);
        fflush(stdout);
    }

    raop_t *raop = raop_init(&cbs);
    if (!raop) {
        fprintf(stderr, "Error: raop_init devolvio NULL.\n");
        audio_destroy();
        video_destroy();
        WSACleanup();
        return 1;
    }

    if (raop_init2(raop, 0, device_id, keyfile) != 0) {
        fprintf(stderr, "Error: raop_init2 fallo.\n");
        raop_destroy(raop);
        audio_destroy();
        video_destroy();
        WSACleanup();
        return 1;
    }

    raop_set_log_level(raop, LOGGER_INFO);
    raop_set_log_callback(raop, on_log, NULL);
    raop_set_plist(raop, "width", 1920);
    raop_set_plist(raop, "height", 1080);
    raop_set_plist(raop, "refreshRate", 60);
    raop_set_plist(raop, "maxFPS", 60);

    int dnssd_err = 0;
    dnssd_t *dnssd = dnssd_init(server_name, (int)strlen(server_name), hw_addr, 6, &dnssd_err, 0);
    if (!dnssd || dnssd_err != 0) {
        fprintf(stderr, "Error: dnssd_init fallo (%d).\n", dnssd_err);
        raop_destroy(raop);
        audio_destroy();
        video_destroy();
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
        WSACleanup();
        return 1;
    }
    raop_set_port(raop, port);

    dnssd_register_raop(dnssd, port);
    dnssd_register_airplay(dnssd, port);

    printf("Servidor escuchando en puerto TCP %u.\n", (unsigned)port);
    printf("En tu iPhone: Centro de Control -> Duplicar pantalla -> %s\n", server_name);
    printf("Presiona Ctrl+C para detener.\n\n");
    fflush(stdout);

    while (g_keep_running && raop_is_running(raop)) {
        Sleep(200);
    }

    printf("\nCerrando receptor...\n");
    fflush(stdout);
    dnssd_unregister_raop(dnssd);
    dnssd_unregister_airplay(dnssd);
    raop_destroy(raop);
    dnssd_destroy(dnssd);
    audio_destroy();
    video_destroy();
    WSACleanup();
    return 0;
}
