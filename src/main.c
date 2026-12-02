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

#include "raop.h"
#include "dnssd.h"
#include "stream.h"
#include "logger.h"

static volatile LONG g_keep_running = 1;
static unsigned long g_video_frames = 0;
static unsigned long g_audio_packets = 0;

static BOOL WINAPI on_ctrl_c(DWORD ctrl_type) {
    if (ctrl_type == CTRL_C_EVENT || ctrl_type == CTRL_CLOSE_EVENT || ctrl_type == CTRL_BREAK_EVENT) {
        InterlockedExchange(&g_keep_running, 0);
        return TRUE;
    }
    return FALSE;
}

static void on_log(void *cls, int level, const char *msg) {
    (void)cls;
    if (level <= LOGGER_WARNING) {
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
}

static void on_video_process(void *cls, raop_ntp_t *ntp, h264_decode_struct *data) {
    (void)cls; (void)ntp;
    if (!data) return;
    g_video_frames++;
    if (g_video_frames == 1 || (g_video_frames % 30) == 0) {
        printf("[VIDEO] Frame #%lu | %d bytes\n", g_video_frames, data->data_len);
        fflush(stdout);
    }
}

static void on_audio_process(void *cls, raop_ntp_t *ntp, audio_decode_struct *data) {
    (void)cls; (void)ntp;
    if (!data) return;
    g_audio_packets++;
    if (g_audio_packets == 1 || (g_audio_packets % 60) == 0) {
        printf("[AUDIO] Paquete #%lu | %d bytes | ct=%u\n",
               g_audio_packets,
               data->data_len,
               (unsigned)data->ct);
        fflush(stdout);
    }
}

static void on_audio_flush(void *cls) { (void)cls; }
static void on_video_flush(void *cls) { (void)cls; }
static void on_audio_volume(void *cls, float volume) {
    (void)cls;
    printf("[AUDIO] Volumen: %.2f\n", volume);
    fflush(stdout);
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
        snprintf(keyfile, sizeof(keyfile), "%sairplay_stage1.pem", tmp_dir);
    } else {
        snprintf(keyfile, sizeof(keyfile), "airplay_stage1.pem");
    }

    printf("==================================================\n");
    printf(" AirPlay Etapa 1 - Prueba de conexion (sin Bonjour)\n");
    printf("==================================================\n");
    printf("Nombre visible en iPhone: %s\n", server_name);
    printf("ID de dispositivo:        %s\n", device_id);
    printf("Archivo de clave:         %s\n", keyfile);
    fflush(stdout);

    raop_callbacks_t cbs;
    memset(&cbs, 0, sizeof(cbs));
    cbs.conn_init        = on_conn_init;
    cbs.conn_destroy     = on_conn_destroy;
    cbs.video_process    = on_video_process;
    cbs.audio_process    = on_audio_process;
    cbs.audio_flush      = on_audio_flush;
    cbs.video_flush      = on_video_flush;
    cbs.audio_set_volume = on_audio_volume;

    printf("[1/6] Iniciando raop_init...\n"); fflush(stdout);
    raop_t *raop = raop_init(&cbs);
    if (!raop) {
        fprintf(stderr, "Error: raop_init devolvio NULL.\n");
        WSACleanup();
        return 1;
    }

    printf("[2/6] Iniciando raop_init2...\n"); fflush(stdout);
    if (raop_init2(raop, 0, device_id, keyfile) != 0) {
        fprintf(stderr, "Error: raop_init2 fallo.\n");
        raop_destroy(raop);
        WSACleanup();
        return 1;
    }

    raop_set_log_level(raop, LOGGER_INFO);
    raop_set_log_callback(raop, on_log, NULL);
    raop_set_plist(raop, "width", 1920);
    raop_set_plist(raop, "height", 1080);
    raop_set_plist(raop, "refreshRate", 60);
    raop_set_plist(raop, "maxFPS", 60);

    printf("[3/6] Iniciando dnssd_init...\n"); fflush(stdout);
    int dnssd_err = 0;
    dnssd_t *dnssd = dnssd_init(server_name, (int)strlen(server_name), hw_addr, 6, &dnssd_err, 0);
    if (!dnssd || dnssd_err != 0) {
        fprintf(stderr, "Error: dnssd_init fallo (%d).\n", dnssd_err);
        raop_destroy(raop);
        WSACleanup();
        return 1;
    }

    printf("[4/6] Vinculando dnssd a raop...\n"); fflush(stdout);
    raop_set_dnssd(raop, dnssd);

    printf("[5/6] Iniciando servidor TCP en puerto 7000...\n"); fflush(stdout);
    unsigned short port = 7000;
    if (raop_start(raop, &port) < 0) {
        fprintf(stderr, "Error: no se pudo iniciar el servidor en puerto %u.\n", (unsigned)port);
        raop_destroy(raop);
        dnssd_destroy(dnssd);
        WSACleanup();
        return 1;
    }
    raop_set_port(raop, port);

    printf("[6/6] Anunciando servicios mDNS...\n"); fflush(stdout);
    int r_raop = dnssd_register_raop(dnssd, port);
    int r_air  = dnssd_register_airplay(dnssd, port);
    printf("Registro mDNS -> raop=%d, airplay=%d\n", r_raop, r_air);
    printf("Servidor escuchando en puerto TCP %u.\n", (unsigned)port);
    printf("\nEn tu iPhone: Centro de Control -> Duplicar pantalla -> %s\n", server_name);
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
    WSACleanup();
    return 0;
}
