#define _WIN32_WINNT 0x0600
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#include "dns_sd.h"

#define MAX_SERVICES 8
#define MAX_LOCAL_IPS 16
#define MDNS_PORT 5353
#define MDNS_GROUP "224.0.0.251"

typedef struct {
    int active;
    char name[128];
    char regtype[64];
    uint16_t host_port;
    uint8_t *txt;
    uint16_t txt_len;
} mdns_service_t;

struct _DNSServiceRef_t {
    int slot;
};

static CRITICAL_SECTION g_lock;
static volatile LONG g_lock_init = 0;
static mdns_service_t g_services[MAX_SERVICES];
static HANDLE g_thread = NULL;
static volatile LONG g_running = 0;
static char g_hostname[128] = "airplay-pc";

static void ensure_lock(void) {
    if (InterlockedCompareExchange(&g_lock_init, 1, 0) == 0) {
        InitializeCriticalSection(&g_lock);
        InterlockedExchange(&g_lock_init, 2);
    } else {
        while (g_lock_init < 2) Sleep(1);
    }
}

static void init_hostname(void) {
    char buf[128] = {0};
    if (gethostname(buf, sizeof(buf) - 1) == 0 && buf[0] != '\0') {
        char *dot = strchr(buf, '.');
        if (dot) *dot = '\0';
        size_t i;
        for (i = 0; buf[i] && i < sizeof(g_hostname) - 1; i++) {
            g_hostname[i] = (char)tolower((unsigned char)buf[i]);
        }
        g_hostname[i] = '\0';
    }
}

static int get_local_ipv4s(uint32_t *out_ips, int max_ips) {
    ULONG buflen = 16384;
    PIP_ADAPTER_ADDRESSES addrs = (PIP_ADAPTER_ADDRESSES)malloc(buflen);
    if (!addrs) return 0;

    ULONG ret = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER, NULL, addrs, &buflen);
    if (ret == ERROR_BUFFER_OVERFLOW) {
        free(addrs);
        addrs = (PIP_ADAPTER_ADDRESSES)malloc(buflen);
        if (!addrs) return 0;
        ret = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER, NULL, addrs, &buflen);
    }

    int count = 0;
    if (ret == NO_ERROR) {
        for (PIP_ADAPTER_ADDRESSES a = addrs; a && count < max_ips; a = a->Next) {
            if (a->OperStatus != IfOperStatusUp) continue;
            if (a->IfType == IF_TYPE_SOFTWARE_LOOPBACK || a->IfType == IF_TYPE_TUNNEL) continue;
            for (PIP_ADAPTER_UNICAST_ADDRESS u = a->FirstUnicastAddress; u && count < max_ips; u = u->Next) {
                if (u->Address.lpSockaddr && u->Address.lpSockaddr->sa_family == AF_INET) {
                    struct sockaddr_in *sin = (struct sockaddr_in *)u->Address.lpSockaddr;
                    uint32_t ip = sin->sin_addr.s_addr;
                    uint8_t b0 = (uint8_t)(ip & 0xFF);
                    uint8_t b1 = (uint8_t)((ip >> 8) & 0xFF);
                    if (b0 == 127 || b0 == 0 || (b0 == 169 && b1 == 254)) continue;
                    out_ips[count++] = ip;
                }
            }
        }
    }
    free(addrs);
    return count;
}

static int put_u16(uint8_t *buf, int *pos, int cap, uint16_t v) {
    if (*pos + 2 > cap) return -1;
    buf[(*pos)++] = (uint8_t)((v >> 8) & 0xFF);
    buf[(*pos)++] = (uint8_t)(v & 0xFF);
    return 0;
}

static int put_u32(uint8_t *buf, int *pos, int cap, uint32_t v) {
    if (*pos + 4 > cap) return -1;
    buf[(*pos)++] = (uint8_t)((v >> 24) & 0xFF);
    buf[(*pos)++] = (uint8_t)((v >> 16) & 0xFF);
    buf[(*pos)++] = (uint8_t)((v >> 8) & 0xFF);
    buf[(*pos)++] = (uint8_t)(v & 0xFF);
    return 0;
}

static int put_label(uint8_t *buf, int *pos, int cap, const char *label, size_t len) {
    if (len == 0 || len > 63 || *pos + 1 + (int)len > cap) return -1;
    buf[(*pos)++] = (uint8_t)len;
    memcpy(buf + *pos, label, len);
    *pos += (int)len;
    return 0;
}

static int put_dotted(uint8_t *buf, int *pos, int cap, const char *str) {
    const char *p = str;
    while (*p) {
        const char *dot = strchr(p, '.');
        size_t len = dot ? (size_t)(dot - p) : strlen(p);
        if (len > 0) {
            if (put_label(buf, pos, cap, p, len) != 0) return -1;
        }
        if (!dot) break;
        p = dot + 1;
    }
    return 0;
}

static int put_service_type(uint8_t *buf, int *pos, int cap, const char *regtype) {
    if (put_dotted(buf, pos, cap, regtype) != 0) return -1;
    if (put_label(buf, pos, cap, "local", 5) != 0) return -1;
    if (*pos + 1 > cap) return -1;
    buf[(*pos)++] = 0x00;
    return 0;
}

static int put_service_instance(uint8_t *buf, int *pos, int cap, const char *instance, const char *regtype) {
    if (put_label(buf, pos, cap, instance, strlen(instance)) != 0) return -1;
    return put_service_type(buf, pos, cap, regtype);
}

static int put_host_fqdn(uint8_t *buf, int *pos, int cap) {
    if (put_label(buf, pos, cap, g_hostname, strlen(g_hostname)) != 0) return -1;
    if (put_label(buf, pos, cap, "local", 5) != 0) return -1;
    if (*pos + 1 > cap) return -1;
    buf[(*pos)++] = 0x00;
    return 0;
}

static int build_service_response(uint8_t *pkt, int cap, const mdns_service_t *svc, uint32_t ip_net, uint32_t ttl) {
    memset(pkt, 0, 12);
    pkt[2] = 0x84; /* QR=1, AA=1 */
    pkt[3] = 0x00;
    uint16_t ancount = 4; /* PTR + SRV + TXT + A */
    pkt[6] = (uint8_t)((ancount >> 8) & 0xFF);
    pkt[7] = (uint8_t)(ancount & 0xFF);

    int pos = 12;

    /* 1. PTR: <regtype>.local -> <instance>.<regtype>.local */
    if (put_service_type(pkt, &pos, cap, svc->regtype) != 0) return -1;
    if (put_u16(pkt, &pos, cap, 12) != 0) return -1;     /* TYPE PTR */
    if (put_u16(pkt, &pos, cap, 0x0001) != 0) return -1; /* CLASS IN */
    if (put_u32(pkt, &pos, cap, ttl) != 0) return -1;
    int rdl_pos = pos;
    if (put_u16(pkt, &pos, cap, 0) != 0) return -1;
    int rdata_start = pos;
    if (put_service_instance(pkt, &pos, cap, svc->name, svc->regtype) != 0) return -1;
    uint16_t rdl = (uint16_t)(pos - rdata_start);
    pkt[rdl_pos] = (uint8_t)(rdl >> 8);
    pkt[rdl_pos + 1] = (uint8_t)(rdl & 0xFF);

    /* 2. SRV: <instance>.<regtype>.local -> 0 0 port <host>.local */
    if (put_service_instance(pkt, &pos, cap, svc->name, svc->regtype) != 0) return -1;
    if (put_u16(pkt, &pos, cap, 33) != 0) return -1;     /* TYPE SRV */
    if (put_u16(pkt, &pos, cap, 0x8001) != 0) return -1; /* CLASS IN + cache flush */
    if (put_u32(pkt, &pos, cap, ttl) != 0) return -1;
    rdl_pos = pos;
    if (put_u16(pkt, &pos, cap, 0) != 0) return -1;
    rdata_start = pos;
    if (put_u16(pkt, &pos, cap, 0) != 0) return -1; /* priority */
    if (put_u16(pkt, &pos, cap, 0) != 0) return -1; /* weight */
    if (put_u16(pkt, &pos, cap, svc->host_port) != 0) return -1;
    if (put_host_fqdn(pkt, &pos, cap) != 0) return -1;
    rdl = (uint16_t)(pos - rdata_start);
    pkt[rdl_pos] = (uint8_t)(rdl >> 8);
    pkt[rdl_pos + 1] = (uint8_t)(rdl & 0xFF);

    /* 3. TXT: <instance>.<regtype>.local -> raw TXT */
    if (put_service_instance(pkt, &pos, cap, svc->name, svc->regtype) != 0) return -1;
    if (put_u16(pkt, &pos, cap, 16) != 0) return -1;     /* TYPE TXT */
    if (put_u16(pkt, &pos, cap, 0x8001) != 0) return -1; /* CLASS IN + cache flush */
    if (put_u32(pkt, &pos, cap, ttl) != 0) return -1;
    uint16_t tlen = (svc->txt && svc->txt_len > 0) ? svc->txt_len : 1;
    if (put_u16(pkt, &pos, cap, tlen) != 0) return -1;
    if (pos + tlen > cap) return -1;
    if (svc->txt && svc->txt_len > 0) {
        memcpy(pkt + pos, svc->txt, svc->txt_len);
    } else {
        pkt[pos] = 0x00;
    }
    pos += tlen;

    /* 4. A: <host>.local -> IPv4 */
    if (put_host_fqdn(pkt, &pos, cap) != 0) return -1;
    if (put_u16(pkt, &pos, cap, 1) != 0) return -1;      /* TYPE A */
    if (put_u16(pkt, &pos, cap, 0x8001) != 0) return -1; /* CLASS IN + cache flush */
    if (put_u32(pkt, &pos, cap, ttl) != 0) return -1;
    if (put_u16(pkt, &pos, cap, 4) != 0) return -1;
    if (pos + 4 > cap) return -1;
    memcpy(pkt + pos, &ip_net, 4);
    pos += 4;

    return pos;
}

static void send_all_announcements(SOCKET sock, const struct sockaddr_in *unicast_target, uint32_t ttl) {
    uint32_t ips[MAX_LOCAL_IPS];
    int ip_count = get_local_ipv4s(ips, MAX_LOCAL_IPS);
    if (ip_count <= 0) return;

    struct sockaddr_in mcast;
    memset(&mcast, 0, sizeof(mcast));
    mcast.sin_family = AF_INET;
    mcast.sin_port = htons(MDNS_PORT);
    inet_pton(AF_INET, MDNS_GROUP, &mcast.sin_addr);

    uint8_t pkt[1400];

    EnterCriticalSection(&g_lock);
    for (int s = 0; s < MAX_SERVICES; s++) {
        if (!g_services[s].active) continue;
        for (int i = 0; i < ip_count; i++) {
            int len = build_service_response(pkt, sizeof(pkt), &g_services[s], ips[i], ttl);
            if (len <= 0) continue;

            struct in_addr if_addr;
            if_addr.s_addr = ips[i];
            setsockopt(sock, IPPROTO_IP, IP_MULTICAST_IF, (const char *)&if_addr, sizeof(if_addr));
            sendto(sock, (const char *)pkt, len, 0, (const struct sockaddr *)&mcast, sizeof(mcast));

            if (unicast_target) {
                /* Only send matching subnet IP to unicast requester */
                if ((ips[i] & 0x00FFFFFF) == (unicast_target->sin_addr.s_addr & 0x00FFFFFF)) {
                    sendto(sock, (const char *)pkt, len, 0, (const struct sockaddr *)unicast_target, sizeof(*unicast_target));
                }
            }
        }
    }
    LeaveCriticalSection(&g_lock);
}

static int query_matches_us(const uint8_t *pkt, int len) {
    if (len < 12) return 0;
    if ((pkt[2] & 0x80) != 0) return 0; /* Ignore responses */

    /* Extract ASCII lowercase version of packet payload to check service names quickly */
    char lowered[1500];
    int n = (len < (int)sizeof(lowered) - 1) ? len : (int)sizeof(lowered) - 1;
    for (int i = 0; i < n; i++) {
        uint8_t c = pkt[i];
        lowered[i] = (c >= 32 && c < 127) ? (char)tolower(c) : '.';
    }
    lowered[n] = '\0';

    if (strstr(lowered, "_airplay") != NULL) return 1;
    if (strstr(lowered, "_raop") != NULL) return 1;
    if (strstr(lowered, "_services") != NULL) return 1;
    if (g_hostname[0] != '\0' && strstr(lowered, g_hostname) != NULL) return 1;
    return 0;
}

static DWORD WINAPI mdns_thread_proc(LPVOID arg) {
    (void)arg;
    init_hostname();

    SOCKET sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock == INVALID_SOCKET) {
        fprintf(stderr, "[mDNS] Error al crear socket UDP (%d)\n", WSAGetLastError());
        return 1;
    }

    BOOL reuse = TRUE;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, (const char *)&reuse, sizeof(reuse));

    struct sockaddr_in bind_addr;
    memset(&bind_addr, 0, sizeof(bind_addr));
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_port = htons(MDNS_PORT);
    bind_addr.sin_addr.s_addr = htonl(INADDR_ANY);

    if (bind(sock, (const struct sockaddr *)&bind_addr, sizeof(bind_addr)) != 0) {
        fprintf(stderr, "[mDNS] Aviso: bind puerto 5353 fallo (%d), usando puerto efimero\n", WSAGetLastError());
    }

    int ttl_val = 255;
    setsockopt(sock, IPPROTO_IP, IP_MULTICAST_TTL, (const char *)&ttl_val, sizeof(ttl_val));
    BOOL loop = TRUE;
    setsockopt(sock, IPPROTO_IP, IP_MULTICAST_LOOP, (const char *)&loop, sizeof(loop));

    uint32_t ips[MAX_LOCAL_IPS];
    int ip_count = get_local_ipv4s(ips, MAX_LOCAL_IPS);
    for (int i = 0; i < ip_count; i++) {
        struct ip_mreq mreq;
        inet_pton(AF_INET, MDNS_GROUP, &mreq.imr_multiaddr);
        mreq.imr_interface.s_addr = ips[i];
        setsockopt(sock, IPPROTO_IP, IP_ADD_MEMBERSHIP, (const char *)&mreq, sizeof(mreq));
    }

    DWORD rcv_timeout = 250;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, (const char *)&rcv_timeout, sizeof(rcv_timeout));

    /* Burst inicial para que el iPhone descubra la PC al instante */
    for (int b = 0; b < 3 && g_running; b++) {
        send_all_announcements(sock, NULL, 120);
        Sleep(350);
    }

    ULONGLONG last_periodic = GetTickCount64();
    ULONGLONG last_reply = 0;
    uint8_t rbuf[1500];

    while (g_running) {
        struct sockaddr_in from;
        int fromlen = sizeof(from);
        int n = recvfrom(sock, (char *)rbuf, sizeof(rbuf), 0, (struct sockaddr *)&from, &fromlen);
        ULONGLONG now = GetTickCount64();

        if (n > 12 && query_matches_us(rbuf, n)) {
            if (now - last_reply >= 150) {
                send_all_announcements(sock, &from, 120);
                last_reply = now;
            }
        }

        if (now - last_periodic >= 4000) {
            send_all_announcements(sock, NULL, 120);
            last_periodic = now;
        }
    }

    /* Goodbye (TTL=0) al cerrar */
    send_all_announcements(sock, NULL, 0);
    closesocket(sock);
    return 0;
}

DNSSD_EXPORT void DNSSD_API TXTRecordCreate(TXTRecordRef *txtRecord, uint16_t bufferLen, void *buffer) {
    if (!txtRecord) return;
    txtRecord->len = 0;
    if (buffer && bufferLen > 0) {
        txtRecord->buf = (uint8_t *)buffer;
        txtRecord->cap = bufferLen;
        txtRecord->owned = 0;
    } else {
        txtRecord->cap = 512;
        txtRecord->buf = (uint8_t *)malloc(txtRecord->cap);
        txtRecord->owned = 1;
    }
}

DNSSD_EXPORT DNSServiceErrorType DNSSD_API TXTRecordSetValue(
    TXTRecordRef *txtRecord,
    const char *key,
    uint8_t valueSize,
    const void *value
) {
    if (!txtRecord || !key) return kDNSServiceErr_BadParam;
    size_t klen = strlen(key);
    size_t entry_len = klen + (value ? (1 + valueSize) : 0);
    if (entry_len > 255) return kDNSServiceErr_BadParam;

    if ((size_t)txtRecord->len + 1 + entry_len > txtRecord->cap) {
        if (!txtRecord->owned) return kDNSServiceErr_NoMemory;
        uint16_t new_cap = (uint16_t)(txtRecord->cap * 2 + entry_len + 16);
        uint8_t *nb = (uint8_t *)realloc(txtRecord->buf, new_cap);
        if (!nb) return kDNSServiceErr_NoMemory;
        txtRecord->buf = nb;
        txtRecord->cap = new_cap;
    }

    uint8_t *dst = txtRecord->buf + txtRecord->len;
    *dst++ = (uint8_t)entry_len;
    memcpy(dst, key, klen);
    dst += klen;
    if (value) {
        *dst++ = '=';
        if (valueSize > 0) memcpy(dst, value, valueSize);
    }
    txtRecord->len = (uint16_t)(txtRecord->len + 1 + entry_len);
    return kDNSServiceErr_NoError;
}

DNSSD_EXPORT uint16_t DNSSD_API TXTRecordGetLength(const TXTRecordRef *txtRecord) {
    return txtRecord ? txtRecord->len : 0;
}

DNSSD_EXPORT const void * DNSSD_API TXTRecordGetBytesPtr(const TXTRecordRef *txtRecord) {
    return txtRecord ? txtRecord->buf : NULL;
}

DNSSD_EXPORT void DNSSD_API TXTRecordDeallocate(TXTRecordRef *txtRecord) {
    if (!txtRecord) return;
    if (txtRecord->owned && txtRecord->buf) {
        free(txtRecord->buf);
    }
    txtRecord->buf = NULL;
    txtRecord->len = 0;
    txtRecord->cap = 0;
    txtRecord->owned = 0;
}

DNSSD_EXPORT DNSServiceErrorType DNSSD_API DNSServiceRegister(
    DNSServiceRef *sdRef,
    DNSServiceFlags flags,
    uint32_t interfaceIndex,
    const char *name,
    const char *regtype,
    const char *domain,
    const char *host,
    uint16_t port,
    uint16_t txtLen,
    const void *txtRecord,
    DNSServiceRegisterReply callBack,
    void *context
) {
    (void)flags; (void)interfaceIndex; (void)domain; (void)host;
    if (!sdRef || !name || !regtype) return kDNSServiceErr_BadParam;

    ensure_lock();
    EnterCriticalSection(&g_lock);

    int slot = -1;
    for (int i = 0; i < MAX_SERVICES; i++) {
        if (!g_services[i].active) { slot = i; break; }
    }
    if (slot < 0) {
        LeaveCriticalSection(&g_lock);
        return kDNSServiceErr_NoMemory;
    }

    mdns_service_t *svc = &g_services[slot];
    memset(svc, 0, sizeof(*svc));
    svc->active = 1;
    snprintf(svc->name, sizeof(svc->name), "%s", name);
    snprintf(svc->regtype, sizeof(svc->regtype), "%s", regtype);
    size_t rlen = strlen(svc->regtype);
    while (rlen > 0 && svc->regtype[rlen - 1] == '.') {
        svc->regtype[--rlen] = '\0';
    }
    svc->host_port = ntohs(port);
    if (txtRecord && txtLen > 0) {
        svc->txt = (uint8_t *)malloc(txtLen);
        if (svc->txt) {
            memcpy(svc->txt, txtRecord, txtLen);
            svc->txt_len = txtLen;
        }
    }

    if (InterlockedCompareExchange(&g_running, 1, 0) == 0) {
        g_thread = CreateThread(NULL, 0, mdns_thread_proc, NULL, 0, NULL);
    }

    LeaveCriticalSection(&g_lock);

    DNSServiceRef ref = (DNSServiceRef)calloc(1, sizeof(struct _DNSServiceRef_t));
    if (!ref) return kDNSServiceErr_NoMemory;
    ref->slot = slot;
    *sdRef = ref;

    printf("[mDNS] Servicio anunciado: %s.%s.local (puerto %u)\n", svc->name, svc->regtype, (unsigned)svc->host_port);
    fflush(stdout);

    if (callBack) {
        callBack(ref, 0, kDNSServiceErr_NoError, svc->name, svc->regtype, "local.", context);
    }
    return kDNSServiceErr_NoError;
}

DNSSD_EXPORT void DNSSD_API DNSServiceRefDeallocate(DNSServiceRef sdRef) {
    if (!sdRef) return;
    ensure_lock();
    EnterCriticalSection(&g_lock);

    int slot = sdRef->slot;
    if (slot >= 0 && slot < MAX_SERVICES && g_services[slot].active) {
        free(g_services[slot].txt);
        memset(&g_services[slot], 0, sizeof(g_services[slot]));
    }

    int any_active = 0;
    for (int i = 0; i < MAX_SERVICES; i++) {
        if (g_services[i].active) { any_active = 1; break; }
    }

    HANDLE th = NULL;
    if (!any_active && InterlockedCompareExchange(&g_running, 0, 1) == 1) {
        th = g_thread;
        g_thread = NULL;
    }
    LeaveCriticalSection(&g_lock);

    if (th) {
        WaitForSingleObject(th, 1500);
        CloseHandle(th);
    }
    free(sdRef);
}