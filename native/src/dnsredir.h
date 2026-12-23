#ifndef _DNSREDIR_H
#define _DNSREDIR_H
#include <stdint.h>
#include "windivert.h"

typedef struct conntrack_info {
    uint8_t  is_ipv6;
    uint32_t srcip[4];
    uint16_t srcport;
    uint32_t dstip[4];
    uint16_t dstport;
} conntrack_info_t;

inline static void ipv4_copy_addr(uint32_t dst[4], const uint32_t src[4]) {
    dst[0] = src[0];
    dst[1] = 0;
    dst[2] = 0;
    dst[3] = 0;
}

inline static void ipv6_copy_addr(uint32_t dst[4], const uint32_t src[4]) {
    dst[0] = src[0];
    dst[1] = src[1];
    dst[2] = src[2];
    dst[3] = src[3];
}

int dns_handle_incoming(const uint32_t srcip[4], const uint16_t srcport,
                        const char *packet_data, const UINT packet_dataLen,
                        conntrack_info_t *conn_info, const uint8_t is_ipv6);

int dns_handle_outgoing(const uint32_t srcip[4], const uint16_t srcport,
                        const uint32_t dstip[4], const uint16_t dstport,
                        const char *packet_data, const UINT packet_dataLen,
                        const uint8_t is_ipv6
                       );

/* What to do with a packet after dns_tcp_handle() / dns_udp6_reject() */
enum dns_verdict {
    DNS_PASS,   /* not ours: continue with the usual processing */
    DNS_SEND,   /* modified: recalculate checksums and send */
    DNS_DROP    /* do not send */
};

/* Redirect targets; addresses and ports in network byte order */
typedef struct dns_redirect {
    int v4;             /* redirect IPv4 DNS */
    int v6;             /* redirect IPv6 DNS */
    int v6_block;       /* refuse IPv6 DNS (when not redirected) */
    uint32_t v4_addr;
    uint16_t v4_port;
    uint32_t v6_addr[4];
    uint16_t v6_port;
} dns_redirect_t;

enum dns_verdict dns_tcp_handle(const dns_redirect_t *cfg,
                                PWINDIVERT_IPHDR ip, PWINDIVERT_IPV6HDR ip6,
                                PWINDIVERT_TCPHDR tcp, UINT data_len,
                                WINDIVERT_ADDRESS *addr, UINT *packet_len);

enum dns_verdict dns_udp6_reject(const dns_redirect_t *cfg,
                                 PWINDIVERT_IPV6HDR ip6, PWINDIVERT_UDPHDR udp,
                                 char *data, UINT data_len, WINDIVERT_ADDRESS *addr);

void flush_dns_cache();
int dns_is_dns_packet(const char *packet_data, const UINT packet_dataLen, const int outgoing);
#endif
