/*
 * DNS UDP Connection Tracker for GoodbyeDPI
 *
 * This is a simple connection tracker for DNS UDP data.
 * It's not a proper one. The caveats as follows:
 *    * Uses only source IP address and port as a hash key;
 *    * One-shot only. Removes conntrack record as soon as gets the reply;
 *    * Does not properly parse DNS request and response, only checks some bytes;
 *
 * But anyway, it works fine for DNS.
 *
 * DNS over TCP has its own table (see dns_tcp_handle): a connection is many packets, so its
 * record lives until the connection has been idle for a while.
 */

#include <windows.h>
#include <time.h>
#include <stdio.h>
#include "goodbyedpi.h"
#include "dnsredir.h"
#include "utils/uthash.h"

/* key ('4' for IPv4 or '6' for IPv6 + srcip[16] + srcport[2]) */
#define UDP_CONNRECORD_KEY_LEN 19

#define DNS_CLEANUP_INTERVAL_SEC 30
#define DNS_TCP_IDLE_SEC 120

/* HACK!
 * uthash uses strlen() for HASH_FIND_STR.
 * We have null bytes in our key, so we can't use strlen()
 * And since it's always UDP_CONNRECORD_KEY_LEN bytes long,
 * we don't need to use any string function to determine length.
 */
#undef uthash_strlen
#define uthash_strlen(s) UDP_CONNRECORD_KEY_LEN

typedef struct udp_connrecord {
    /* key ('4' for IPv4 or '6' for IPv6 + srcip[16] + srcport[2]) */
    char key[UDP_CONNRECORD_KEY_LEN];
    time_t time;         /* time when this record was added */
    uint32_t dstip[4];
    uint16_t dstport;
    UT_hash_handle hh;   /* makes this structure hashable */
} udp_connrecord_t;

static time_t last_cleanup = 0;
static udp_connrecord_t *conntrack = NULL;

void flush_dns_cache() {
    INT_PTR (WINAPI *DnsFlushResolverCache)(void);

    HMODULE dnsapi = LoadLibrary("dnsapi.dll");
    if (dnsapi == NULL)
    {
        printf("Can't load dnsapi.dll to flush DNS cache!\n");
        exit(EXIT_FAILURE);
    }

    DnsFlushResolverCache = (INT_PTR (WINAPI *)(void))GetProcAddress(dnsapi, "DnsFlushResolverCache");
    if (DnsFlushResolverCache == NULL || !DnsFlushResolverCache())
        printf("Can't flush DNS cache!");
    FreeLibrary(dnsapi);
}

inline static void fill_key_data(char *key, const uint8_t is_ipv6, const uint32_t srcip[4],
                          const uint16_t srcport)
{
    if (is_ipv6) {
        *(uint8_t*)(key) = '6';
        ipv6_copy_addr((uint32_t*)(key + sizeof(uint8_t)), srcip);
    }
    else {
        *(uint8_t*)(key) = '4';
        ipv4_copy_addr((uint32_t*)(key + sizeof(uint8_t)), srcip);
    }

    *(uint16_t*)(key + sizeof(uint8_t) + sizeof(uint32_t) * 4) = srcport;
}

inline static void fill_data_from_key(uint8_t *is_ipv6, uint32_t srcip[4], uint16_t *srcport,
                                      const char *key)
{
    if (key[0] == '6') {
        *is_ipv6 = 1;
        ipv6_copy_addr(srcip, (uint32_t*)(key + sizeof(uint8_t)));
    }
    else {
        *is_ipv6 = 0;
        ipv4_copy_addr(srcip, (uint32_t*)(key + sizeof(uint8_t)));
    }
    *srcport = *(uint16_t*)(key + sizeof(uint8_t) + sizeof(uint32_t) * 4);
}

inline static void construct_key(const uint32_t srcip[4], const uint16_t srcport,
                                 char *key, const uint8_t is_ipv6)
{
    debug("Construct key enter\n");
    if (key) {
        debug("Constructing key\n");
        fill_key_data(key, is_ipv6, srcip, srcport);
    }
    debug("Construct key end\n");
}

inline static void deconstruct_key(const char *key, const udp_connrecord_t *connrecord,
                                   conntrack_info_t *conn_info)
{
    debug("Deconstruct key enter\n");
    if (key && conn_info) {
        debug("Deconstructing key\n");
        fill_data_from_key(&conn_info->is_ipv6, conn_info->srcip,
                           &conn_info->srcport, key);

        if (conn_info->is_ipv6)
            ipv6_copy_addr(conn_info->dstip, connrecord->dstip);
        else
            ipv4_copy_addr(conn_info->dstip, connrecord->dstip);

        conn_info->dstport = connrecord->dstport;
    }
    debug("Deconstruct key end\n");
}

static int check_get_udp_conntrack_key(const char *key, udp_connrecord_t **connrecord) {
    udp_connrecord_t *tmp_connrecord = NULL;
    if (!conntrack) return FALSE;

    HASH_FIND_STR(conntrack, key, tmp_connrecord);
    if (tmp_connrecord) {
        if (connrecord)
            *connrecord = tmp_connrecord;
        debug("check_get_udp_conntrack_key found key\n");
        return TRUE;
    }
    debug("check_get_udp_conntrack_key key not found\n");
    return FALSE;
}

static int add_udp_conntrack(const uint32_t srcip[4], const uint16_t srcport,
                             const uint32_t dstip[4], const uint16_t dstport,
                             const uint8_t is_ipv6
                            )
{
    if (!(srcip && srcport && dstip && dstport))
        return FALSE;

    char key[UDP_CONNRECORD_KEY_LEN];
    udp_connrecord_t *tmp_connrecord = NULL;
    construct_key(srcip, srcport, key, is_ipv6);

    /* A record for this source port already exists when the resolver retransmits a query whose
     * reply was lost, or asks several DNS servers from the same socket. Refresh it instead of
     * failing: failing made the caller drop the query, so those lookups timed out. The reply is
     * then attributed to the latest server asked, which the client accepts. */
    if (!check_get_udp_conntrack_key(key, &tmp_connrecord)) {
        tmp_connrecord = malloc(sizeof(udp_connrecord_t));
        if (!tmp_connrecord)
            return FALSE;
        memcpy(tmp_connrecord->key, key, UDP_CONNRECORD_KEY_LEN);
        HASH_ADD_STR(conntrack, key, tmp_connrecord);
        debug("Added UDP conntrack\n");
    }
    tmp_connrecord->time = time(NULL);
    if (is_ipv6) {
        ipv6_copy_addr(tmp_connrecord->dstip, dstip);
    }
    else {
        ipv4_copy_addr(tmp_connrecord->dstip, dstip);
    }
    tmp_connrecord->dstport = dstport;
    return TRUE;
}

static void dns_cleanup() {
    udp_connrecord_t *tmp_connrecord, *tmp_connrecord2 = NULL;

    if (last_cleanup == 0) {
        last_cleanup = time(NULL);
        return;
    }

    if (difftime(time(NULL), last_cleanup) >= DNS_CLEANUP_INTERVAL_SEC) {
        last_cleanup = time(NULL);

        HASH_ITER(hh, conntrack, tmp_connrecord, tmp_connrecord2) {
            if (difftime(last_cleanup, tmp_connrecord->time) >= DNS_CLEANUP_INTERVAL_SEC) {
                HASH_DEL(conntrack, tmp_connrecord);
                free(tmp_connrecord);
            }
        }
    }
}

int dns_is_dns_packet(const char *packet_data, const UINT packet_dataLen, const int outgoing) {
    if (packet_dataLen < 16) return FALSE;

    if (outgoing && (ntohs(*(const uint16_t*)(packet_data + 2)) & 0xFA00) == 0 &&
        (ntohs(*(const uint32_t*)(packet_data + 6))) == 0) {
        return TRUE;
    }
    else if (!outgoing &&
        (ntohs(*(const uint16_t*)(packet_data + 2)) & 0xF800) == 0x8000) {
        return TRUE;
    }
    return FALSE;
}

int dns_handle_outgoing(const uint32_t srcip[4], const uint16_t srcport,
                        const uint32_t dstip[4], const uint16_t dstport,
                        const char *packet_data, const UINT packet_dataLen,
                        const uint8_t is_ipv6)
{
    if (packet_dataLen < 16)
        return FALSE;

    dns_cleanup();

    if (dns_is_dns_packet(packet_data, packet_dataLen, 1)) {
        /* Looks like DNS request */
        debug("trying to add srcport = %hu, dstport = %hu\n", ntohs(srcport), ntohs(dstport));
        return add_udp_conntrack(srcip, srcport, dstip, dstport, is_ipv6);
    }
    debug("____dns_handle_outgoing FALSE: srcport = %hu, dstport = %hu\n", ntohs(srcport), ntohs(dstport));
    return FALSE;
}

int dns_handle_incoming(const uint32_t srcip[4], const uint16_t srcport,
                        const char *packet_data, const UINT packet_dataLen,
                        conntrack_info_t *conn_info, const uint8_t is_ipv6)
{
    char key[UDP_CONNRECORD_KEY_LEN];
    udp_connrecord_t *tmp_connrecord = NULL;

    if (packet_dataLen < 16 || !conn_info)
        return FALSE;

    dns_cleanup();

    if (dns_is_dns_packet(packet_data, packet_dataLen, 0)) {
        /* Looks like DNS response */
        construct_key(srcip, srcport, key, is_ipv6);
        if (check_get_udp_conntrack_key(key, &tmp_connrecord) && tmp_connrecord) {
            /* Connection exists in conntrack, moving on */
            deconstruct_key(key, tmp_connrecord, conn_info);
            HASH_DEL(conntrack, tmp_connrecord);
            free(tmp_connrecord);
            return TRUE;
        }
    }
    debug("____dns_handle_incoming FALSE: srcport = %hu\n", ntohs(srcport));
    return FALSE;
}

/*
 * DNS over TCP.
 *
 * Resolvers do not only use UDP. Chromium switches to TCP for the rest of the browser session once it
 * considers its UDP queries too predictable (many lookups in a short time: lots of tabs or extensions
 * at startup), and anyone retries over TCP after a truncated reply. Those queries used to reach the ISP
 * resolver untouched and brought back poisoned answers (127.0.0.1) while UDP DNS was fine.
 */
static udp_connrecord_t *tcp_conntrack = NULL;
static time_t tcp_last_cleanup = 0;

static void dns_tcp_cleanup(const time_t now) {
    udp_connrecord_t *rec, *tmp = NULL;

    if (difftime(now, tcp_last_cleanup) < DNS_CLEANUP_INTERVAL_SEC)
        return;
    tcp_last_cleanup = now;
    HASH_ITER(hh, tcp_conntrack, rec, tmp) {
        if (difftime(now, rec->time) >= DNS_TCP_IDLE_SEC) {
            HASH_DEL(tcp_conntrack, rec);
            free(rec);
        }
    }
}

static int is_link_local6(const uint32_t ip[4]) {
    const uint8_t *b = (const uint8_t*)ip;
    return b[0] == 0xFE && (b[1] & 0xC0) == 0x80;
}

/* Must an IPv6 DNS query from this address be refused?
 * Yes when IPv6 DNS is blocked, and also when it would be redirected but cannot arrive: a router that
 * advertises itself (fe80::...) as DNS server is asked from our link-local address, and packets from
 * such an address are never routed to the Internet. Every lookup would first wait for a timeout. */
static int must_refuse_v6(const dns_redirect_t *cfg, const uint32_t srcip[4]) {
    if (cfg->v6)
        return is_link_local6(srcip) && !is_link_local6(cfg->v6_addr);
    return cfg->v6_block;
}

static void swap_ports(uint16_t *a, uint16_t *b) {
    uint16_t tmp = *a;
    *a = *b;
    *b = tmp;
}

static void swap_ipv6(PWINDIVERT_IPV6HDR ip6) {
    uint32_t tmp[4];
    ipv6_copy_addr(tmp, ip6->SrcAddr);
    ipv6_copy_addr(ip6->SrcAddr, ip6->DstAddr);
    ipv6_copy_addr(ip6->DstAddr, tmp);
}

/* Turn an outgoing segment, in place, into the RST its receiver would answer with. */
static void make_tcp_reset(PWINDIVERT_IPHDR ip, PWINDIVERT_IPV6HDR ip6, PWINDIVERT_TCPHDR tcp,
                           const UINT data_len, WINDIVERT_ADDRESS *addr, UINT *packet_len)
{
    const uint32_t next_seq = ntohl(tcp->SeqNum) + data_len + tcp->Syn + tcp->Fin;
    const UINT ip_header_len = (UINT)((char*)tcp - (ip ? (char*)ip : (char*)ip6));

    tcp->SeqNum = tcp->Ack ? tcp->AckNum : 0;
    tcp->AckNum = htonl(next_seq);
    tcp->Syn = tcp->Fin = tcp->Psh = tcp->Urg = 0;
    tcp->Rst = tcp->Ack = 1;
    tcp->Window = 0;
    tcp->UrgPtr = 0;
    tcp->HdrLength = sizeof(WINDIVERT_TCPHDR) / 4;
    swap_ports(&tcp->SrcPort, &tcp->DstPort);

    *packet_len = ip_header_len + sizeof(WINDIVERT_TCPHDR);
    if (ip) {
        uint32_t tmp = ip->SrcAddr;
        ip->SrcAddr = ip->DstAddr;
        ip->DstAddr = tmp;
        ip->Length = htons((uint16_t)*packet_len);
    }
    else {
        swap_ipv6(ip6);
        ip6->Length = htons((uint16_t)(*packet_len - sizeof(WINDIVERT_IPV6HDR)));
    }
    addr->Outbound = 0;
}

enum dns_verdict dns_tcp_handle(const dns_redirect_t *cfg,
                                PWINDIVERT_IPHDR ip, PWINDIVERT_IPV6HDR ip6,
                                PWINDIVERT_TCPHDR tcp, UINT data_len,
                                WINDIVERT_ADDRESS *addr, UINT *packet_len)
{
    const uint8_t is_ipv6 = ip == NULL;
    uint32_t src[4], dst[4];
    char key[UDP_CONNRECORD_KEY_LEN];
    udp_connrecord_t *rec = NULL;
    const time_t now = time(NULL);

    if (is_ipv6) {
        ipv6_copy_addr(src, ip6->SrcAddr);
        ipv6_copy_addr(dst, ip6->DstAddr);
    }
    else {
        ipv4_copy_addr(src, &ip->SrcAddr);
        ipv4_copy_addr(dst, &ip->DstAddr);
    }

    if (!addr->Outbound) {
        /* Reply from the server we redirected to: make it look like it came from the original one */
        if (!(is_ipv6 ? cfg->v6 : cfg->v4) || !tcp_conntrack ||
            tcp->SrcPort != (is_ipv6 ? cfg->v6_port : cfg->v4_port) ||
            (is_ipv6 ? memcmp(src, cfg->v6_addr, sizeof(src)) != 0 : src[0] != cfg->v4_addr))
            return DNS_PASS;
        construct_key(dst, tcp->DstPort, key, is_ipv6);
        HASH_FIND_STR(tcp_conntrack, key, rec);
        if (!rec)
            return DNS_PASS;
        rec->time = now;
        if (is_ipv6)
            ipv6_copy_addr(ip6->SrcAddr, rec->dstip);
        else
            ip->SrcAddr = rec->dstip[0];
        tcp->SrcPort = rec->dstport;
        return DNS_SEND;
    }

    if (tcp->DstPort != htons(53))
        return DNS_PASS;
    if (is_ipv6 ? !(cfg->v6 || cfg->v6_block) : !cfg->v4)
        return DNS_PASS;

    dns_tcp_cleanup(now);

    if (is_ipv6 && must_refuse_v6(cfg, src)) {
        if (tcp->Rst)
            return DNS_DROP;
        make_tcp_reset(ip, ip6, tcp, data_len, addr, packet_len);
        return DNS_SEND;
    }

    construct_key(src, tcp->SrcPort, key, is_ipv6);
    HASH_FIND_STR(tcp_conntrack, key, rec);

    if (tcp->Syn && !tcp->Ack) {
        if (!rec) {
            rec = malloc(sizeof(udp_connrecord_t));
            if (!rec)
                return DNS_DROP;
            memcpy(rec->key, key, UDP_CONNRECORD_KEY_LEN);
            HASH_ADD_STR(tcp_conntrack, key, rec);
        }
        ipv6_copy_addr(rec->dstip, dst);
        rec->dstport = tcp->DstPort;
    }
    else if (!rec || memcmp(rec->dstip, dst, sizeof(dst)) != 0) {
        /* Opened before we were running, so it goes to the ISP resolver: close it, the client reconnects */
        if (tcp->Rst)
            return DNS_DROP;
        make_tcp_reset(ip, ip6, tcp, data_len, addr, packet_len);
        return DNS_SEND;
    }

    rec->time = now;
    if (is_ipv6) {
        ipv6_copy_addr(ip6->DstAddr, cfg->v6_addr);
        tcp->DstPort = cfg->v6_port;
    }
    else {
        ip->DstAddr = cfg->v4_addr;
        tcp->DstPort = cfg->v4_port;
    }
    return DNS_SEND;
}

/* Answer an outgoing IPv6 DNS query with SERVFAIL when it must not or cannot be served, so the resolver
 * asks its next (IPv4) server right away. Silently dropping it costs a timeout (1 s) per lookup. */
enum dns_verdict dns_udp6_reject(const dns_redirect_t *cfg,
                                 PWINDIVERT_IPV6HDR ip6, PWINDIVERT_UDPHDR udp,
                                 char *data, UINT data_len, WINDIVERT_ADDRESS *addr)
{
    uint32_t src[4];

    if (!addr->Outbound || udp->DstPort != htons(53) || !dns_is_dns_packet(data, data_len, 1))
        return DNS_PASS;
    ipv6_copy_addr(src, ip6->SrcAddr);
    if (!must_refuse_v6(cfg, src))
        return DNS_PASS;

    data[2] = (char)(data[2] | 0x80);   /* QR: this is a response */
    data[3] = (char)0x82;               /* RA, RCODE = 2 (SERVFAIL) */
    swap_ports(&udp->SrcPort, &udp->DstPort);
    swap_ipv6(ip6);
    addr->Outbound = 0;
    return DNS_SEND;
}
