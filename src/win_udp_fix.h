#ifndef AIRPLAY_WIN_UDP_FIX_H
#define AIRPLAY_WIN_UDP_FIX_H

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>

#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif

static inline SOCKET airplay_win_socket(int af, int type, int proto) {
    SOCKET s = socket(af, type, proto);
    if (s != INVALID_SOCKET && type == SOCK_DGRAM) {
        BOOL new_behavior = FALSE;
        DWORD bytes_ret = 0;
        WSAIoctl(s, SIO_UDP_CONNRESET, &new_behavior, sizeof(new_behavior),
                 NULL, 0, &bytes_ret, NULL, NULL);
        int rcvbuf = 512 * 1024;
        setsockopt(s, SOL_SOCKET, SO_RCVBUF, (const char *)&rcvbuf, sizeof(rcvbuf));
    }
    return s;
}

static inline int airplay_win_recvfrom(SOCKET s, char *buf, int len, int flags,
                                       struct sockaddr *from, int *fromlen) {
    int r = recvfrom(s, buf, len, flags, from, fromlen);
    if (r == SOCKET_ERROR) {
        int err = WSAGetLastError();
        if (err == WSAECONNRESET || err == WSAEINTR || err == WSAEMSGSIZE) {
            return 0;
        }
    }
    return r;
}

#define socket(af, type, proto) airplay_win_socket((af), (type), (proto))
#define recvfrom(s, b, l, f, fr, fl) airplay_win_recvfrom((s), (char *)(b), (int)(l), (int)(f), (struct sockaddr *)(fr), (int *)(fl))
#endif

#endif