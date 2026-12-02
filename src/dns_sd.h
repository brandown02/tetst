#ifndef DNS_SD_SHIM_H
#define DNS_SD_SHIM_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef DNSSD_API
#ifdef _WIN32
#define DNSSD_API __stdcall
#else
#define DNSSD_API
#endif
#endif

#ifndef DNSSD_EXPORT
#ifdef _WIN32
#define DNSSD_EXPORT __declspec(dllexport)
#else
#define DNSSD_EXPORT
#endif
#endif

#define kDNSServiceErr_NoError  0
#define kDNSServiceErr_Unknown  (-65537)
#define kDNSServiceErr_NoMemory (-65539)
#define kDNSServiceErr_BadParam (-65540)
#define kDNSServiceMaxDomainName 1009

typedef int32_t DNSServiceErrorType;
typedef uint32_t DNSServiceFlags;
typedef struct _DNSServiceRef_t *DNSServiceRef;

typedef void (DNSSD_API *DNSServiceRegisterReply)(
    DNSServiceRef sdRef,
    DNSServiceFlags flags,
    DNSServiceErrorType errorCode,
    const char *name,
    const char *regtype,
    const char *domain,
    void *context
);

typedef struct _TXTRecordRef_t {
    uint8_t *buf;
    uint16_t len;
    uint16_t cap;
    int owned;
} TXTRecordRef;

DNSSD_EXPORT void DNSSD_API TXTRecordCreate(TXTRecordRef *txtRecord, uint16_t bufferLen, void *buffer);
DNSSD_EXPORT DNSServiceErrorType DNSSD_API TXTRecordSetValue(TXTRecordRef *txtRecord, const char *key, uint8_t valueSize, const void *value);
DNSSD_EXPORT uint16_t DNSSD_API TXTRecordGetLength(const TXTRecordRef *txtRecord);
DNSSD_EXPORT const void * DNSSD_API TXTRecordGetBytesPtr(const TXTRecordRef *txtRecord);
DNSSD_EXPORT void DNSSD_API TXTRecordDeallocate(TXTRecordRef *txtRecord);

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
);

DNSSD_EXPORT void DNSSD_API DNSServiceRefDeallocate(DNSServiceRef sdRef);

/* Resolucion mDNS de servicio DACP del iPhone (para Play/Pausa/Siguiente/Anterior) */
int mdns_resolve_dacp(const char *dacp_id, char *out_ip, int ip_cap, uint16_t *out_port);

#ifdef __cplusplus
}
#endif

#endif