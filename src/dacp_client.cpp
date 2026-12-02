#define _WIN32_WINNT 0x0600
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "dacp_client.h"
#include "dns_sd.h"

struct DacpState {
    CRITICAL_SECTION lock;
    int lock_ready;
    char active_remote[64];
    char dacp_id[64];
    char cached_ip[64];
    uint16_t cached_port;
};

static DacpState g_d;

struct DacpCmdArg {
    char cmd[32];
};

static int send_http_cmd(const char *ip, uint16_t port, const char *active_remote, const char *cmd) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return 0;

    DWORD timeout_ms = 1500;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&timeout_ms, sizeof(timeout_ms));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&timeout_ms, sizeof(timeout_ms));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, ip, &addr.sin_addr) != 1) {
        closesocket(s);
        return 0;
    }

    if (connect(s, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        closesocket(s);
        return 0;
    }

    char req[512];
    int n = snprintf(req, sizeof(req),
        "GET /ctrl-int/1/%s HTTP/1.1\r\n"
        "Host: %s:%u\r\n"
        "Active-Remote: %s\r\n"
        "Connection: close\r\n\r\n",
        cmd, ip, (unsigned)port, active_remote
    );

    int ok = (send(s, req, n, 0) == n);
    if (ok) {
        char resp[128];
        recv(s, resp, sizeof(resp) - 1, 0);
    }
    closesocket(s);
    return ok;
}

static DWORD WINAPI dacp_worker(LPVOID param) {
    DacpCmdArg *arg = (DacpCmdArg *)param;
    if (!arg) return 0;

    char active_remote[64] = {0};
    char dacp_id[64] = {0};
    char ip[64] = {0};
    uint16_t port = 0;

    if (g_d.lock_ready) {
        EnterCriticalSection(&g_d.lock);
        snprintf(active_remote, sizeof(active_remote), "%s", g_d.active_remote);
        snprintf(dacp_id, sizeof(dacp_id), "%s", g_d.dacp_id);
        snprintf(ip, sizeof(ip), "%s", g_d.cached_ip);
        port = g_d.cached_port;
        LeaveCriticalSection(&g_d.lock);
    }

    if (active_remote[0] == '\0' || dacp_id[0] == '\0') {
        free(arg);
        return 0;
    }

    int sent = 0;
    if (ip[0] != '\0' && port > 0) {
        sent = send_http_cmd(ip, port, active_remote, arg->cmd);
    }

    if (!sent) {
        if (mdns_resolve_dacp(dacp_id, ip, sizeof(ip), &port)) {
            if (g_d.lock_ready) {
                EnterCriticalSection(&g_d.lock);
                snprintf(g_d.cached_ip, sizeof(g_d.cached_ip), "%s", ip);
                g_d.cached_port = port;
                LeaveCriticalSection(&g_d.lock);
            }
            sent = send_http_cmd(ip, port, active_remote, arg->cmd);
        }
    }

printf("[DACP] Comando '%s' -> %s\n", arg->cmd, sent ? "OK" : "Sin respuesta DACP del iPhone");
    fflush(stdout);
    free(arg);
    return 0;
}

static DWORD WINAPI dacp_preresolve_worker(LPVOID param) {
    char *id = (char *)param;
    if (!id) return 0;

    char ip[64] = {0};
    uint16_t port = 0;
    if (mdns_resolve_dacp(id, ip, sizeof(ip), &port)) {
        if (g_d.lock_ready) {
            EnterCriticalSection(&g_d.lock);
            if (strcmp(g_d.dacp_id, id) == 0) {
                snprintf(g_d.cached_ip, sizeof(g_d.cached_ip), "%s", ip);
                g_d.cached_port = port;
            }
            LeaveCriticalSection(&g_d.lock);
        }
    }
    free(id);
    return 0;
}

extern "C" void dacp_init(void) {
    memset(&g_d, 0, sizeof(g_d));
    InitializeCriticalSection(&g_d.lock);
    g_d.lock_ready = 1;
}

extern "C" void dacp_set_credentials(const char *active_remote, const char *dacp_id) {
    if (!g_d.lock_ready) return;
    int need_resolve = 0;
    EnterCriticalSection(&g_d.lock);
    if (active_remote) snprintf(g_d.active_remote, sizeof(g_d.active_remote), "%s", active_remote);
    if (dacp_id && dacp_id[0] != '\0') {
        if (strcmp(g_d.dacp_id, dacp_id) != 0 || g_d.cached_port == 0) {
            snprintf(g_d.dacp_id, sizeof(g_d.dacp_id), "%s", dacp_id);
            g_d.cached_ip[0] = '\0';
            g_d.cached_port = 0;
            need_resolve = 1;
        }
    }
    LeaveCriticalSection(&g_d.lock);

    if (need_resolve) {
        char *copy = (char *)calloc(1, 64);
        if (copy) {
            snprintf(copy, 64, "%s", dacp_id);
            HANDLE th = CreateThread(NULL, 0, dacp_preresolve_worker, copy, 0, NULL);
            if (th) CloseHandle(th);
            else free(copy);
        }
    }
}

extern "C" void dacp_clear(void) {
    if (!g_d.lock_ready) return;
    EnterCriticalSection(&g_d.lock);
    g_d.active_remote[0] = '\0';
    g_d.dacp_id[0] = '\0';
    g_d.cached_ip[0] = '\0';
    g_d.cached_port = 0;
    LeaveCriticalSection(&g_d.lock);
}

extern "C" void dacp_send_command_async(const char *cmd) {
    if (!cmd || cmd[0] == '\0' || !g_d.lock_ready) return;
    DacpCmdArg *arg = (DacpCmdArg *)calloc(1, sizeof(DacpCmdArg));
    if (!arg) return;
    snprintf(arg->cmd, sizeof(arg->cmd), "%s", cmd);
    HANDLE th = CreateThread(NULL, 0, dacp_worker, arg, 0, NULL);
    if (th) CloseHandle(th);
    else free(arg);
}

extern "C" void dacp_destroy(void) {
    if (g_d.lock_ready) {
        DeleteCriticalSection(&g_d.lock);
        g_d.lock_ready = 0;
    }
}