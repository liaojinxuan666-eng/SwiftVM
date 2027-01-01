#ifdef __APPLE__
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif
#else
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "net_nat.h"

/* ---- Stubs for HvMachine / HvVirtioNet ---- */

#define CAPTURE_CAP 2048
#define MAX_FRM     1600

typedef struct {
    uint16_t len;
    uint8_t data[MAX_FRM];
} CapFrame;

static pthread_mutex_t g_cap_mu = PTHREAD_MUTEX_INITIALIZER;
static CapFrame g_cap[CAPTURE_CAP];
static uint32_t g_cap_head, g_cap_tail;
static _Atomic int g_rx_pause = 0;
static _Atomic int g_wake_count = 0;

void hv_machine_wake(HvMachine *m) {
    (void)m;
    atomic_fetch_add(&g_wake_count, 1);
}

int hv_virtio_net_receive(HvVirtioNet *n, const uint8_t *frame, uint32_t len) {
    (void)n;
    if (atomic_load(&g_rx_pause)) return 0;
    if (len > MAX_FRM) return 1;
    pthread_mutex_lock(&g_cap_mu);
    uint32_t next = (g_cap_tail + 1u) % CAPTURE_CAP;
    if (next == g_cap_head) {
        pthread_mutex_unlock(&g_cap_mu);
        return 0;
    }
    g_cap[g_cap_tail].len = (uint16_t)len;
    memcpy(g_cap[g_cap_tail].data, frame, len);
    g_cap_tail = next;
    pthread_mutex_unlock(&g_cap_mu);
    return 1;
}

static void cap_clear(void) {
    pthread_mutex_lock(&g_cap_mu);
    g_cap_head = g_cap_tail = 0;
    pthread_mutex_unlock(&g_cap_mu);
}

static int cap_pop(SvmNetNat *nat, uint8_t *out, uint16_t *out_len, int timeout_ms) {
    int elapsed = 0;
    while (elapsed <= timeout_ms) {
        svm_net_nat_deliver(nat);
        pthread_mutex_lock(&g_cap_mu);
        if (g_cap_head != g_cap_tail) {
            *out_len = g_cap[g_cap_head].len;
            memcpy(out, g_cap[g_cap_head].data, *out_len);
            g_cap_head = (g_cap_head + 1u) % CAPTURE_CAP;
            pthread_mutex_unlock(&g_cap_mu);
            return 1;
        }
        pthread_mutex_unlock(&g_cap_mu);
        if (elapsed == timeout_ms) break;
        struct timespec ts = {.tv_sec = 0, .tv_nsec = 2000000L}; /* 2 ms */
        nanosleep(&ts, NULL);
        elapsed += 2;
    }
    return 0;
}

/* ---- Wire helpers ---- */

static const uint8_t GUEST_MAC[6] = {0x52, 0x54, 0x00, 0x12, 0x34, 0x56};
static const uint8_t GW_MAC_EXP[6] = {0x52, 0x54, 0x00, 0x12, 0x34, 0x02};
static const uint8_t BCAST_MAC[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};

#define IP_GUEST 0x0a00020fu
#define IP_GW    0x0a000202u
#define IP_DNS   0x0a000203u
#define IP_LO    0x7f000001u

static uint16_t rd16(const uint8_t *p) { return (uint16_t)((uint16_t)p[0] << 8 | p[1]); }
static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
static void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static uint32_t csum_add(uint32_t sum, const uint8_t *data, size_t len) {
    size_t i = 0;
    for (; i + 1 < len; i += 2) sum += (uint32_t)data[i] << 8 | data[i + 1];
    if (i < len) sum += (uint32_t)data[i] << 8;
    return sum;
}

static uint16_t csum_finish(uint32_t sum) {
    while (sum >> 16) sum = (sum & 0xffffu) + (sum >> 16);
    return (uint16_t)~sum;
}

static uint16_t verify_ip_csum(const uint8_t *ip) {
    size_t ihl = (size_t)((ip[0] & 0x0f) * 4);
    return csum_finish(csum_add(0, ip, ihl));
}

static uint16_t verify_l4_csum(const uint8_t *ip, const uint8_t *l4, size_t l4len) {
    uint8_t pseudo[12];
    memcpy(pseudo + 0, ip + 12, 4);
    memcpy(pseudo + 4, ip + 16, 4);
    pseudo[8] = 0;
    pseudo[9] = ip[9];
    wr16(pseudo + 10, (uint16_t)l4len);
    uint32_t s = csum_add(0, pseudo, 12);
    s = csum_add(s, l4, l4len);
    return csum_finish(s);
}

static void inject_ipv4(HvVirtioNet *nic, uint32_t src_ip, uint32_t dst_ip, uint8_t proto,
                        const uint8_t *l4, size_t l4len) {
    uint8_t f[MAX_FRM];
    assert(14 + 20 + l4len <= sizeof(f));
    memcpy(f + 0, GW_MAC_EXP, 6);
    memcpy(f + 6, GUEST_MAC, 6);
    wr16(f + 12, 0x0800);
    uint8_t *ip = f + 14;
    ip[0] = 0x45;
    ip[1] = 0;
    wr16(ip + 2, (uint16_t)(20 + l4len));
    wr16(ip + 4, 1);
    wr16(ip + 6, 0x4000);
    ip[8] = 64;
    ip[9] = proto;
    wr16(ip + 10, 0);
    wr32(ip + 12, src_ip);
    wr32(ip + 16, dst_ip);
    wr16(ip + 10, csum_finish(csum_add(0, ip, 20)));
    memcpy(ip + 20, l4, l4len);
    nic->transmit(nic->opaque, f, (uint32_t)(14 + 20 + l4len));
}

static void inject_udp(HvVirtioNet *nic, uint32_t src_ip, uint16_t sport,
                       uint32_t dst_ip, uint16_t dport, const uint8_t *data, size_t dlen) {
    uint8_t seg[MAX_FRM];
    wr16(seg + 0, sport);
    wr16(seg + 2, dport);
    wr16(seg + 4, (uint16_t)(8 + dlen));
    wr16(seg + 6, 0);
    if (dlen) memcpy(seg + 8, data, dlen);
    inject_ipv4(nic, src_ip, dst_ip, 17, seg, 8 + dlen);
}

static void inject_tcp(HvVirtioNet *nic, uint32_t src_ip, uint16_t sport,
                       uint32_t dst_ip, uint16_t dport, uint32_t seq, uint32_t ack,
                       uint8_t flags, uint16_t win, const uint8_t *data, size_t dlen) {
    uint8_t seg[MAX_FRM];
    memset(seg, 0, 20);
    wr16(seg + 0, sport);
    wr16(seg + 2, dport);
    wr32(seg + 4, seq);
    wr32(seg + 8, ack);
    seg[12] = 0x50;
    seg[13] = flags;
    wr16(seg + 14, win);
    if (dlen) memcpy(seg + 20, data, dlen);
    inject_ipv4(nic, src_ip, dst_ip, 6, seg, 20 + dlen);
}

/* ---- Test 1: ARP ---- */

static void test_arp(HvVirtioNet *nic, SvmNetNat *nat) {
    cap_clear();
    uint8_t req[42];
    memset(req, 0, sizeof(req));
    memcpy(req + 0, BCAST_MAC, 6);
    memcpy(req + 6, GUEST_MAC, 6);
    wr16(req + 12, 0x0806);
    wr16(req + 14, 1);
    wr16(req + 16, 0x0800);
    req[18] = 6; req[19] = 4;
    wr16(req + 20, 1);
    memcpy(req + 22, GUEST_MAC, 6);
    wr32(req + 28, IP_GUEST);
    wr32(req + 38, IP_GW);

    nic->transmit(nic->opaque, req, sizeof(req));
    uint8_t rep[MAX_FRM];
    uint16_t rlen = 0;
    assert(cap_pop(nat, rep, &rlen, 200));
    assert(rlen == 42);
    assert(rd16(rep + 12) == 0x0806);
    assert(rd16(rep + 20) == 2);
    assert(memcmp(rep + 22, GW_MAC_EXP, 6) == 0);
    assert(rd32(rep + 28) == IP_GW);

    /* DAD probe for 10.0.2.15 must be ignored */
    wr32(req + 28, 0);
    wr32(req + 38, IP_GUEST);
    nic->transmit(nic->opaque, req, sizeof(req));
    assert(!cap_pop(nat, rep, &rlen, 20));

    /* Gratuitous ARP for custom IP must be ignored */
    wr32(req + 28, 0x0a000242u);
    wr32(req + 38, 0x0a000242u);
    nic->transmit(nic->opaque, req, sizeof(req));
    assert(!cap_pop(nat, rep, &rlen, 20));

    printf("  [PASS] ARP\n");
}

/* ---- Test 2: RFC 2131 DHCP ---- */

static void send_dhcp_req(HvVirtioNet *nic, uint32_t xid, uint16_t flags,
                          uint32_t ciaddr, uint8_t msg_type) {
    uint8_t bootp[260];
    memset(bootp, 0, sizeof(bootp));
    bootp[0] = 1; bootp[1] = 1; bootp[2] = 6;
    wr32(bootp + 4, xid);
    wr16(bootp + 10, flags);
    wr32(bootp + 12, ciaddr);
    memcpy(bootp + 28, GUEST_MAC, 6);
    wr32(bootp + 236, 0x63825363u);
    bootp[240] = 53; bootp[241] = 1; bootp[242] = msg_type;
    bootp[243] = 255;
    inject_udp(nic, ciaddr, 68, ciaddr ? IP_GW : 0xffffffffu, 67, bootp, sizeof(bootp));
}

static void test_dhcp(HvVirtioNet *nic, SvmNetNat *nat) {
    cap_clear();
    uint8_t f[MAX_FRM];
    uint16_t flen = 0;

    /* 1. DISCOVER with broadcast bit -> broadcast OFFER */
    send_dhcp_req(nic, 0x11223344u, 0x8000u, 0, 1);
    assert(cap_pop(nat, f, &flen, 200));
    assert(memcmp(f, BCAST_MAC, 6) == 0);
    const uint8_t *ip = f + 14;
    assert(verify_ip_csum(ip) == 0);
    assert(rd32(ip + 16) == 0xffffffffu);
    const uint8_t *udp = ip + 20;
    assert(verify_l4_csum(ip, udp, rd16(udp + 4)) == 0);
    const uint8_t *dh = udp + 8;
    assert(dh[0] == 2);
    assert(rd32(dh + 4) == 0x11223344u);
    assert(rd16(dh + 10) == 0x8000u); /* flags echoed */
    assert(rd32(dh + 16) == IP_GUEST);
    assert(dh[240] == 53 && dh[242] == 2); /* OFFER */

    /* 2. REQUEST with broadcast bit -> broadcast ACK */
    send_dhcp_req(nic, 0x11223345u, 0x8000u, 0, 3);
    assert(cap_pop(nat, f, &flen, 200));
    assert(memcmp(f, BCAST_MAC, 6) == 0);
    assert(rd32(f + 14 + 16) == 0xffffffffu);
    assert(f[14 + 20 + 8 + 242] == 5); /* ACK */

    /* 3. Renewal REQUEST with ciaddr -> unicast ACK */
    send_dhcp_req(nic, 0x11223346u, 0, IP_GUEST, 3);
    assert(cap_pop(nat, f, &flen, 200));
    assert(memcmp(f, GUEST_MAC, 6) == 0);
    assert(rd32(f + 14 + 16) == IP_GUEST);
    assert(rd32(f + 14 + 20 + 8 + 12) == IP_GUEST);
    assert(f[14 + 20 + 8 + 242] == 5);

    /* 4. INFORM -> ACK with yiaddr == 0 */
    send_dhcp_req(nic, 0x11223347u, 0, IP_GUEST, 8);
    assert(cap_pop(nat, f, &flen, 200));
    assert(rd32(f + 14 + 20 + 8 + 16) == 0);
    assert(f[14 + 20 + 8 + 242] == 5);

    printf("  [PASS] DHCP (DISCOVER/REQUEST broadcast, renewal unicast, INFORM)\n");
}

/* ---- Test 3: Host-native async DNS proxy + upstream non-A & TCP DNS ---- */

static size_t build_dns_query(uint8_t *out, uint16_t txid, const char *name,
                              uint16_t qtype, int add_edns) {
    memset(out, 0, 12);
    wr16(out + 0, txid);
    wr16(out + 2, 0x0100); /* RD=1 */
    wr16(out + 4, 1);      /* QDCOUNT=1 */
    wr16(out + 10, add_edns ? 1 : 0);
    size_t pos = 12;
    const char *p = name;
    while (*p) {
        const char *dot = strchr(p, '.');
        size_t llen = dot ? (size_t)(dot - p) : strlen(p);
        out[pos++] = (uint8_t)llen;
        memcpy(out + pos, p, llen);
        pos += llen;
        p += llen;
        if (*p == '.') p++;
    }
    out[pos++] = 0;
    wr16(out + pos, qtype); pos += 2;
    wr16(out + pos, 1);     pos += 2; /* IN */
    if (add_edns) {
        /* Minimal RFC 6891 OPT pseudo-RR */
        out[pos++] = 0;
        wr16(out + pos, 41);   pos += 2;
        wr16(out + pos, 4096); pos += 2;
        wr32(out + pos, 0);    pos += 4;
        wr16(out + pos, 0);    pos += 2;
    }
    return pos;
}

typedef struct {
    int udp_fd;
    int tcp_fd;
    _Atomic int stop;
} MockUpstreamDns;

static void *mock_dns_thread(void *arg) {
    MockUpstreamDns *s = arg;
    while (!atomic_load(&s->stop)) {
        uint8_t buf[512];
        struct sockaddr_in peer;
        socklen_t plen = sizeof(peer);
        ssize_t n = recvfrom(s->udp_fd, buf, sizeof(buf), MSG_DONTWAIT,
                             (struct sockaddr *)&peer, &plen);
        if (n >= 12) {
            /* Echo back as a valid DNS reply (QR=1, RA=1) */
            buf[2] |= 0x80;
            buf[3] |= 0x80;
            (void)sendto(s->udp_fd, buf, (size_t)n, 0, (struct sockaddr *)&peer, plen);
        }
        int cfd = accept(s->tcp_fd, NULL, NULL);
        if (cfd >= 0) {
            ssize_t rn = recv(cfd, buf, sizeof(buf), 0);
            if (rn > 0) (void)send(cfd, buf, (size_t)rn, 0);
            close(cfd);
        }
        struct timespec ts = {.tv_sec = 0, .tv_nsec = 2000000L};
        nanosleep(&ts, NULL);
    }
    return NULL;
}

static void test_dns(HvVirtioNet *nic, SvmNetNat *nat, uint16_t mock_port) {
    cap_clear();
    uint8_t q[256], f[MAX_FRM];
    uint16_t flen = 0;

    /* 1. A query for localhost with EDNS0 OPT record -> resolved via host getaddrinfo() */
    size_t qlen = build_dns_query(q, 0xabcd, "localhost", 1, 1);
    inject_udp(nic, IP_GUEST, 40001, IP_DNS, 53, q, qlen);
    assert(cap_pop(nat, f, &flen, 2000));
    const uint8_t *ip = f + 14;
    assert(verify_ip_csum(ip) == 0);
    assert(rd32(ip + 12) == IP_DNS && rd32(ip + 16) == IP_GUEST);
    const uint8_t *udp = ip + 20;
    assert(verify_l4_csum(ip, udp, rd16(udp + 4)) == 0);
    assert(rd16(udp + 0) == 53 && rd16(udp + 2) == 40001);
    const uint8_t *dns = udp + 8;
    assert(rd16(dns + 0) == 0xabcd);
    assert((rd16(dns + 2) & 0x800fu) == 0x8000u); /* QR=1, NOERROR */
    assert(rd16(dns + 6) >= 1);                   /* ANCOUNT >= 1 */
    assert(rd16(dns + 10) == 0);                  /* ARCOUNT == 0 */
    /* Answer RDATA at end of first 16-byte RR must be 127.0.0.1 */
    size_t dns_len = rd16(udp + 4) - 8;
    assert(rd32(dns + dns_len - 4) == IP_LO);

    /* 2. AAAA query for localhost -> immediate NODATA (RCODE=0, ANCOUNT=0) */
    qlen = build_dns_query(q, 0xabce, "localhost", 28, 0);
    inject_udp(nic, IP_GUEST, 40002, IP_DNS, 53, q, qlen);
    assert(cap_pop(nat, f, &flen, 200));
    dns = f + 14 + 20 + 8;
    assert(rd16(dns + 0) == 0xabce);
    assert((rd16(dns + 2) & 0x800fu) == 0x8000u);
    assert(rd16(dns + 6) == 0);

    /* 3. Nonexistent domain -> NXDOMAIN (RCODE=3) */
    qlen = build_dns_query(q, 0xabcf, "nonexistent.swiftvm.invalid", 1, 0);
    inject_udp(nic, IP_GUEST, 40003, IP_DNS, 53, q, qlen);
    assert(cap_pop(nat, f, &flen, 3000));
    dns = f + 14 + 20 + 8;
    assert(rd16(dns + 0) == 0xabcf);
    assert((rd16(dns + 2) & 0x000fu) == 3u); /* NXDOMAIN */

    /* 4. Non-A/AAAA (TXT, type 16) -> forwarded to upstream mock UDP server */
    qlen = build_dns_query(q, 0xabd0, "txt.example.test", 16, 0);
    inject_udp(nic, IP_GUEST, 40004, IP_DNS, 53, q, qlen);
    assert(cap_pop(nat, f, &flen, 1000));
    ip = f + 14;
    udp = ip + 20;
    dns = udp + 8;
    assert(rd32(ip + 12) == IP_DNS && rd16(udp + 0) == 53); /* appears from 10.0.2.3:53 */
    assert(rd16(dns + 0) == 0xabd0 && (dns[2] & 0x80));

    /* 5. TCP DNS (10.0.2.3:53) -> redirected to upstream mock TCP server */
    (void)mock_port;
    inject_tcp(nic, IP_GUEST, 40005, IP_DNS, 53, 1000, 0, 0x02, 16384, NULL, 0);
    assert(cap_pop(nat, f, &flen, 1000));
    const uint8_t *tcp = f + 14 + 20;
    assert(rd32(f + 14 + 12) == IP_DNS && rd16(tcp + 0) == 53);
    assert((tcp[13] & 0x12) == 0x12);
    uint32_t hseq = rd32(tcp + 4) + 1;
    inject_tcp(nic, IP_GUEST, 40005, IP_DNS, 53, 1001, hseq, 0x10, 16384, NULL, 0);
    const uint8_t probe[6] = {0, 4, 't', 'e', 's', 't'};
    inject_tcp(nic, IP_GUEST, 40005, IP_DNS, 53, 1001, hseq, 0x18, 16384, probe, sizeof(probe));
    int got_echo = 0;
    for (int i = 0; i < 10 && !got_echo; i++) {
        assert(cap_pop(nat, f, &flen, 500));
        tcp = f + 14 + 20;
        size_t thlen = (size_t)((tcp[12] >> 4) * 4);
        size_t dlen = rd16(f + 14 + 2) - 20 - thlen;
        if (dlen == sizeof(probe) && memcmp(tcp + thlen, probe, sizeof(probe)) == 0) {
            got_echo = 1;
        }
    }
    assert(got_echo);
    inject_tcp(nic, IP_GUEST, 40005, IP_DNS, 53, 1001 + sizeof(probe), hseq + sizeof(probe), 0x04, 0, NULL, 0);

    printf("  [PASS] Host-native async DNS proxy (A/EDNS0, AAAA NODATA, NXDOMAIN, TXT & TCP fallback)\n");
}

/* ---- Test 4: UDP NAT ---- */

static void test_udp_nat(HvVirtioNet *nic, SvmNetNat *nat) {
    cap_clear();
    int sfd = socket(AF_INET, SOCK_DGRAM, 0);
    assert(sfd >= 0);
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = 0;
    assert(bind(sfd, (struct sockaddr *)&sa, sizeof(sa)) == 0);
    socklen_t slen = sizeof(sa);
    assert(getsockname(sfd, (struct sockaddr *)&sa, &slen) == 0);
    uint16_t port = ntohs(sa.sin_port);

    /* Custom guest IP 10.0.2.42 must be preserved on reply */
    uint32_t custom_guest_ip = 0x0a00022au;
    const char *msg = "hello-swiftvm-udp";
    inject_udp(nic, custom_guest_ip, 51234, IP_LO, port, (const uint8_t *)msg, strlen(msg));

    uint8_t rbuf[64];
    struct sockaddr_in peer;
    socklen_t plen = sizeof(peer);
    ssize_t rn = recvfrom(sfd, rbuf, sizeof(rbuf), 0, (struct sockaddr *)&peer, &plen);
    assert(rn == (ssize_t)strlen(msg));
    assert(memcmp(rbuf, msg, (size_t)rn) == 0);
    assert(sendto(sfd, rbuf, (size_t)rn, 0, (struct sockaddr *)&peer, plen) == rn);

    uint8_t f[MAX_FRM];
    uint16_t flen = 0;
    assert(cap_pop(nat, f, &flen, 1000));
    const uint8_t *ip = f + 14;
    const uint8_t *udp = ip + 20;
    assert(verify_ip_csum(ip) == 0);
    assert(verify_l4_csum(ip, udp, rd16(udp + 4)) == 0);
    assert(rd32(ip + 12) == IP_LO && rd32(ip + 16) == custom_guest_ip);
    assert(rd16(udp + 0) == port && rd16(udp + 2) == 51234);
    assert(rd16(udp + 4) == 8 + strlen(msg));
    assert(memcmp(udp + 8, msg, strlen(msg)) == 0);

    /* Multicast / broadcast must be dropped cleanly */
    inject_udp(nic, IP_GUEST, 5353, 0xe00000fbu, 5353, (const uint8_t *)"mdns", 4);
    inject_udp(nic, IP_GUEST, 9999, 0xffffffffu, 9999, (const uint8_t *)"bcast", 5);
    assert(!cap_pop(nat, f, &flen, 20));

    close(sfd);
    printf("  [PASS] UDP NAT (echo, custom guest IP preservation, multicast filter)\n");
}

/* ---- Test 5: TCP Full Lifecycle (retransmit, zero-window, upload overlap, half-close) ---- */

static int make_listen_tcp(uint16_t *out_port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = 0;
    assert(bind(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0);
    assert(listen(fd, 8) == 0);
    socklen_t slen = sizeof(sa);
    assert(getsockname(fd, (struct sockaddr *)&sa, &slen) == 0);
    *out_port = ntohs(sa.sin_port);
    return fd;
}

typedef struct {
    int lfd;
    size_t send_bytes;
} BulkDownloadArg;

static void *bulk_download_server(void *arg) {
    BulkDownloadArg *a = arg;
    int cfd = accept(a->lfd, NULL, NULL);
    assert(cfd >= 0);
    uint8_t *buf = malloc(a->send_bytes);
    assert(buf != NULL);
    for (size_t i = 0; i < a->send_bytes; i++) buf[i] = (uint8_t)((i * 37u + 13u) & 0xffu);
    size_t off = 0;
    while (off < a->send_bytes) {
        ssize_t w = send(cfd, buf + off, a->send_bytes - off, 0);
        assert(w > 0);
        off += (size_t)w;
    }
    free(buf);
    close(cfd);
    return NULL;
}

static void test_tcp_download_retransmit_and_backpressure(HvVirtioNet *nic, SvmNetNat *nat) {
    cap_clear();
    uint16_t port = 0;
    int lfd = make_listen_tcp(&port);

    const size_t TOTAL = 128 * 1024;
    BulkDownloadArg arg = {.lfd = lfd, .send_bytes = TOTAL};
    pthread_t th;
    assert(pthread_create(&th, NULL, bulk_download_server, &arg) == 0);

    uint16_t sport = 41001;
    uint32_t g_isn = 50000;

    /* 1. SYN + duplicate SYN retransmission (must NOT reset handshake!) */
    inject_tcp(nic, IP_GUEST, sport, IP_LO, port, g_isn, 0, 0x02, 16384, NULL, 0);
    uint8_t f[MAX_FRM];
    uint16_t flen = 0;
    assert(cap_pop(nat, f, &flen, 1000));
    const uint8_t *ip = f + 14;
    const uint8_t *tcp = ip + 20;
    assert(verify_ip_csum(ip) == 0);
    assert(verify_l4_csum(ip, tcp, rd16(ip + 2) - 20) == 0);
    assert((tcp[13] & 0x12) == 0x12);
    uint32_t h_isn = rd32(tcp + 4);
    assert(rd32(tcp + 8) == g_isn + 1);

    /* Retransmit SYN: must receive SYN|ACK with identical h_isn */
    inject_tcp(nic, IP_GUEST, sport, IP_LO, port, g_isn, 0, 0x02, 16384, NULL, 0);
    assert(cap_pop(nat, f, &flen, 500));
    tcp = f + 14 + 20;
    assert((tcp[13] & 0x12) == 0x12);
    assert(rd32(tcp + 4) == h_isn);

    /* Complete 3-way handshake */
    uint32_t g_seq = g_isn + 1;
    uint32_t expect_hseq = h_isn + 1;
    inject_tcp(nic, IP_GUEST, sport, IP_LO, port, g_seq, expect_hseq, 0x10, 16384, NULL, 0);

    uint8_t *got = calloc(1, TOTAL);
    assert(got != NULL);
    size_t received = 0;
    int dropped_fast = 0;
    int dropped_rto = 0;
    int paused_rx_once = 0;
    int got_fin = 0;

    while (!got_fin) {
        /* Simulate RX queue full backpressure mid-download */
        if (!paused_rx_once && received >= 48 * 1024) {
            paused_rx_once = 1;
            atomic_store(&g_rx_pause, 1);
            struct timespec ts = {.tv_sec = 0, .tv_nsec = 40000000L}; /* 40 ms */
            nanosleep(&ts, NULL);
            atomic_store(&g_rx_pause, 0);
        }

        assert(cap_pop(nat, f, &flen, 3000));
        ip = f + 14;
        tcp = ip + 20;
        assert(verify_ip_csum(ip) == 0);
        size_t l4len = rd16(ip + 2) - 20;
        assert(verify_l4_csum(ip, tcp, l4len) == 0);
        assert(rd16(tcp + 0) == port && rd16(tcp + 2) == sport);

        uint32_t seg_seq = rd32(tcp + 4);
        uint8_t flags = tcp[13];
        size_t thlen = (size_t)((tcp[12] >> 4) * 4);
        size_t dlen = l4len - thlen;
        const uint8_t *payload = tcp + thlen;
        if (flags & 0x04) {
            fprintf(stderr, "UNEXPECTED RST in download test: received=%zu seg_seq=%u expect_hseq=%u flags=0x%02x\n",
                    received, seg_seq, expect_hseq, flags);
            assert(!(flags & 0x04));
        }

        /* Drop one segment around 16 KB to test 3x DupACK fast retransmit */
        if (!dropped_fast && dlen > 0 && seg_seq == expect_hseq && received >= 16 * 1024) {
            dropped_fast = 1;
            inject_tcp(nic, IP_GUEST, sport, IP_LO, port, g_seq, expect_hseq, 0x10, 16384, NULL, 0);
            inject_tcp(nic, IP_GUEST, sport, IP_LO, port, g_seq, expect_hseq, 0x10, 16384, NULL, 0);
            inject_tcp(nic, IP_GUEST, sport, IP_LO, port, g_seq, expect_hseq, 0x10, 16384, NULL, 0);
            continue;
        }

        /* Drop one segment around 80 KB and stay silent to test RTO Go-Back-N retransmit */
        if (!dropped_rto && dlen > 0 && seg_seq == expect_hseq && received >= 80 * 1024) {
            dropped_rto = 1;
            continue;
        }

        if (dlen > 0 && seg_seq == expect_hseq) {
            assert(received + dlen <= TOTAL);
            memcpy(got + received, payload, dlen);
            received += dlen;
            expect_hseq += (uint32_t)dlen;
        }
        if ((flags & 0x01) && (seg_seq + (uint32_t)dlen == expect_hseq)) {
            expect_hseq++;
            got_fin = 1;
        }
        inject_tcp(nic, IP_GUEST, sport, IP_LO, port, g_seq, expect_hseq, 0x10, 16384, NULL, 0);
    }

    assert(dropped_fast && dropped_rto && paused_rx_once);
    assert(received == TOTAL);
    for (size_t i = 0; i < TOTAL; i++) {
        assert(got[i] == (uint8_t)((i * 37u + 13u) & 0xffu));
    }

    /* Guest sends FIN to complete clean teardown */
    inject_tcp(nic, IP_GUEST, sport, IP_LO, port, g_seq, expect_hseq, 0x11, 16384, NULL, 0);
    int got_fin_ack = 0;
    for (int i = 0; i < 32 && !got_fin_ack; i++) {
        assert(cap_pop(nat, f, &flen, 500));
        if (rd32(f + 14 + 20 + 8) == g_seq + 1) got_fin_ack = 1;
    }
    assert(got_fin_ack);

    free(got);
    pthread_join(th, NULL);
    close(lfd);
    printf("  [PASS] TCP 128KB download + SYN retry + 3x DupACK + RTO + RX backpressure\n");
}

static void test_tcp_zero_window(HvVirtioNet *nic, SvmNetNat *nat) {
    cap_clear();
    uint16_t port = 0;
    int lfd = make_listen_tcp(&port);

    const size_t TOTAL = 32 * 1024;
    BulkDownloadArg arg = {.lfd = lfd, .send_bytes = TOTAL};
    pthread_t th;
    assert(pthread_create(&th, NULL, bulk_download_server, &arg) == 0);

    uint16_t sport = 41002;
    uint32_t g_seq = 60001;
    inject_tcp(nic, IP_GUEST, sport, IP_LO, port, g_seq - 1, 0, 0x02, 1440, NULL, 0);
    uint8_t f[MAX_FRM];
    uint16_t flen = 0;
    assert(cap_pop(nat, f, &flen, 1000));
    uint32_t expect_hseq = rd32(f + 14 + 20 + 4) + 1;

    /* Handshake ACK with win = 1440 -> expect first segment */
    inject_tcp(nic, IP_GUEST, sport, IP_LO, port, g_seq, expect_hseq, 0x10, 1440, NULL, 0);

    uint8_t *got = calloc(1, TOTAL);
    assert(got != NULL);
    size_t received = 0;
    assert(cap_pop(nat, f, &flen, 1000));
    const uint8_t *tcp = f + 14 + 20;
    size_t thlen = (size_t)((tcp[12] >> 4) * 4);
    size_t dlen = rd16(f + 14 + 2) - 20 - thlen;
    assert(dlen > 0 && dlen <= 1440);
    memcpy(got, tcp + thlen, dlen);
    received += dlen;
    expect_hseq += (uint32_t)dlen;

    /* Advertise ZERO WINDOW (win = 0) */
    inject_tcp(nic, IP_GUEST, sport, IP_LO, port, g_seq, expect_hseq, 0x10, 0, NULL, 0);

    /* For 150ms (< 500ms ZWP timer), NAT MUST NOT send any more data! */
    assert(!cap_pop(nat, f, &flen, 150));

    /* Wait for 1-byte Zero-Window Probe (~500ms) */
    assert(cap_pop(nat, f, &flen, 1000));
    tcp = f + 14 + 20;
    thlen = (size_t)((tcp[12] >> 4) * 4);
    dlen = rd16(f + 14 + 2) - 20 - thlen;
    if (dlen != 1) {
        fprintf(stderr, "ZWP unexpected: dlen=%zu flen=%u proto=%u sport=%u dport=%u flags=0x%02x seq=%u expect=%u\n",
                dlen, flen, f[14 + 9], rd16(tcp + 0), rd16(tcp + 2), tcp[13], rd32(tcp + 4), expect_hseq);
    }
    assert(dlen == 1);
    assert(rd32(tcp + 4) == expect_hseq);

    /* Accept the ZWP byte and reopen window to 16384! */
    got[received++] = tcp[thlen];
    expect_hseq++;
    inject_tcp(nic, IP_GUEST, sport, IP_LO, port, g_seq, expect_hseq, 0x10, 16384, NULL, 0);

    int got_fin = 0;
    while (!got_fin) {
        assert(cap_pop(nat, f, &flen, 2000));
        tcp = f + 14 + 20;
        uint32_t seg_seq = rd32(tcp + 4);
        thlen = (size_t)((tcp[12] >> 4) * 4);
        dlen = rd16(f + 14 + 2) - 20 - thlen;
        if (dlen > 0 && seg_seq == expect_hseq) {
            memcpy(got + received, tcp + thlen, dlen);
            received += dlen;
            expect_hseq += (uint32_t)dlen;
        }
        if ((tcp[13] & 0x01) && (seg_seq + (uint32_t)dlen == expect_hseq)) {
            expect_hseq++;
            got_fin = 1;
        }
        inject_tcp(nic, IP_GUEST, sport, IP_LO, port, g_seq, expect_hseq, 0x10, 16384, NULL, 0);
    }

    assert(received == TOTAL);
    for (size_t i = 0; i < TOTAL; i++) {
        assert(got[i] == (uint8_t)((i * 37u + 13u) & 0xffu));
    }

    inject_tcp(nic, IP_GUEST, sport, IP_LO, port, g_seq, expect_hseq, 0x11, 16384, NULL, 0);
    (void)cap_pop(nat, f, &flen, 200);
    free(got);
    pthread_join(th, NULL);
    close(lfd);
    printf("  [PASS] TCP zero-window pause, 1-byte ZWP, and window-update resume\n");
}

typedef struct {
    int lfd;
    size_t expect_upload;
    size_t reply_bytes;
} HalfCloseArg;

static void *half_close_server(void *arg) {
    HalfCloseArg *a = arg;
    int cfd = accept(a->lfd, NULL, NULL);
    assert(cfd >= 0);

    uint8_t *got = malloc(a->expect_upload + 1024);
    assert(got != NULL);
    size_t total = 0;
    for (;;) {
        ssize_t n = recv(cfd, got + total, a->expect_upload + 1024 - total, 0);
        assert(n >= 0);
        if (n == 0) break; /* client FIN -> shutdown(SHUT_WR) reached us! */
        total += (size_t)n;
    }
    assert(total == a->expect_upload);
    for (size_t i = 0; i < total; i++) {
        assert(got[i] == (uint8_t)((i * 19u + 7u) & 0xffu));
    }
    free(got);

    /* Now respond AFTER client's FIN (true TCP half-close)! */
    uint8_t *resp = malloc(a->reply_bytes);
    assert(resp != NULL);
    for (size_t i = 0; i < a->reply_bytes; i++) resp[i] = (uint8_t)((i * 53u + 3u) & 0xffu);
    size_t off = 0;
    while (off < a->reply_bytes) {
        ssize_t w = send(cfd, resp + off, a->reply_bytes - off, 0);
        assert(w > 0);
        off += (size_t)w;
    }
    free(resp);
    close(cfd);
    return NULL;
}

static void test_tcp_upload_overlap_and_data_fin_half_close(HvVirtioNet *nic, SvmNetNat *nat) {
    cap_clear();
    uint16_t port = 0;
    int lfd = make_listen_tcp(&port);

    const size_t UPLOAD = 96 * 1024;
    const size_t REPLY = 4096;
    HalfCloseArg arg = {.lfd = lfd, .expect_upload = UPLOAD, .reply_bytes = REPLY};
    pthread_t th;
    assert(pthread_create(&th, NULL, half_close_server, &arg) == 0);

    uint16_t sport = 41003;
    uint32_t g_seq = 70001;
    inject_tcp(nic, IP_GUEST, sport, IP_LO, port, g_seq - 1, 0, 0x02, 16384, NULL, 0);
    uint8_t f[MAX_FRM];
    uint16_t flen = 0;
    assert(cap_pop(nat, f, &flen, 1000));
    uint32_t expect_hseq = rd32(f + 14 + 20 + 4) + 1;
    inject_tcp(nic, IP_GUEST, sport, IP_LO, port, g_seq, expect_hseq, 0x10, 16384, NULL, 0);

    uint8_t *payload = malloc(UPLOAD);
    assert(payload != NULL);
    for (size_t i = 0; i < UPLOAD; i++) payload[i] = (uint8_t)((i * 19u + 7u) & 0xffu);

    uint32_t g_base = g_seq;
    size_t acked = 0;
    uint16_t peer_win = 65535;
    int did_overlap = 0;
    while (acked < UPLOAD) {
        size_t rem = UPLOAD - acked;
        if (peer_win == 0) {
            /* Wait for NAT's window update ACK after host socket drains tx_buf */
            assert(cap_pop(nat, f, &flen, 2000));
            const uint8_t *tcp = f + 14 + 20;
            uint32_t a = rd32(tcp + 8);
            if ((int32_t)(a - g_base) >= 0 && (size_t)(a - g_base) <= UPLOAD) acked = (size_t)(a - g_base);
            peer_win = rd16(tcp + 14);
            continue;
        }
        if (!did_overlap && acked >= 1440 && rem > 1000 && peer_win >= 600) {
            /* Send a segment overlapping 400 already-ACKed bytes + 600 new bytes */
            did_overlap = 1;
            inject_tcp(nic, IP_GUEST, sport, IP_LO, port, g_base + (uint32_t)acked - 400, expect_hseq,
                       0x18, 16384, payload + acked - 400, 1000);
        } else if (rem <= 512 && peer_win >= rem) {
            /* Final chunk piggybacked with FIN|PSH|ACK (0x19) in ONE packet! */
            inject_tcp(nic, IP_GUEST, sport, IP_LO, port, g_base + (uint32_t)acked, expect_hseq,
                       0x19, 16384, payload + acked, rem);
            g_seq = g_base + (uint32_t)UPLOAD + 1;
            acked = UPLOAD;
            break;
        } else {
            size_t chunk = rem > 1440 ? 1440 : rem;
            if (rem - chunk < 512 && rem > 512) chunk = rem - 512;
            if (chunk > peer_win) chunk = peer_win;
            inject_tcp(nic, IP_GUEST, sport, IP_LO, port, g_base + (uint32_t)acked, expect_hseq,
                       0x18, 16384, payload + acked, chunk);
        }
        /* Wait for NAT's ACK before advancing (verifying real tx_buf backpressure) */
        assert(cap_pop(nat, f, &flen, 2000));
        const uint8_t *tcp = f + 14 + 20;
        size_t thlen = (size_t)((tcp[12] >> 4) * 4);
        size_t dlen = rd16(f + 14 + 2) - 20 - thlen;
        assert(dlen == 0); /* server must not reply before seeing FIN */
        uint32_t a = rd32(tcp + 8);
        assert((int32_t)(a - g_base) >= 0 && (size_t)(a - g_base) <= UPLOAD);
        acked = (size_t)(a - g_base);
        peer_win = rd16(tcp + 14);
    }
    free(payload);

    /* Now receive the server's 4096-byte reply + FIN after our FIN! */
    uint8_t reply[4096];
    size_t got = 0;
    int got_fin = 0;
    while (!got_fin) {
        assert(cap_pop(nat, f, &flen, 2000));
        const uint8_t *tcp = f + 14 + 20;
        uint32_t seg_seq = rd32(tcp + 4);
        size_t thlen = (size_t)((tcp[12] >> 4) * 4);
        size_t dlen = rd16(f + 14 + 2) - 20 - thlen;
        if (dlen > 0 && seg_seq == expect_hseq) {
            assert(got + dlen <= REPLY);
            memcpy(reply + got, tcp + thlen, dlen);
            got += dlen;
            expect_hseq += (uint32_t)dlen;
        }
        if ((tcp[13] & 0x01) && (seg_seq + (uint32_t)dlen == expect_hseq)) {
            expect_hseq++;
            got_fin = 1;
        }
        inject_tcp(nic, IP_GUEST, sport, IP_LO, port, g_seq, expect_hseq, 0x10, 16384, NULL, 0);
    }

    assert(did_overlap);
    assert(got == REPLY);
    for (size_t i = 0; i < REPLY; i++) {
        assert(reply[i] == (uint8_t)((i * 53u + 3u) & 0xffu));
    }

    pthread_join(th, NULL);
    close(lfd);
    printf("  [PASS] TCP 96KB upload + partial overlap + DATA|FIN + half-close reply\n");
}

static void test_tcp_rst_and_blocked(HvVirtioNet *nic, SvmNetNat *nat) {
    cap_clear();
    uint8_t f[MAX_FRM];
    uint16_t flen = 0;

    /* Connecting to non-DNS gateway port 10.0.2.2:80 must immediately RST */
    inject_tcp(nic, IP_GUEST, 41004, IP_GW, 80, 9000, 0, 0x02, 16384, NULL, 0);
    assert(cap_pop(nat, f, &flen, 500));
    assert((f[14 + 20 + 13] & 0x04) != 0);

    /* Connecting to an unbound localhost port must RST */
    uint16_t closed_port = 0;
    int tmp = make_listen_tcp(&closed_port);
    close(tmp);
    inject_tcp(nic, IP_GUEST, 41005, IP_LO, closed_port, 9100, 0, 0x02, 16384, NULL, 0);
    assert(cap_pop(nat, f, &flen, 1000));
    assert((f[14 + 20 + 13] & 0x04) != 0);

    printf("  [PASS] TCP RST on refused/blocked destinations\n");
}

int main(void) {
    printf("test_net_nat: starting...\n");

    /* Start mock upstream DNS server (UDP + TCP on same localhost port) */
    MockUpstreamDns mdns;
    memset(&mdns, 0, sizeof(mdns));
    atomic_init(&mdns.stop, 0);

    mdns.udp_fd = socket(AF_INET, SOCK_DGRAM, 0);
    mdns.tcp_fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(mdns.udp_fd >= 0 && mdns.tcp_fd >= 0);

    int one = 1;
    setsockopt(mdns.tcp_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = 0;
    assert(bind(mdns.tcp_fd, (struct sockaddr *)&sa, sizeof(sa)) == 0);
    assert(listen(mdns.tcp_fd, 4) == 0);
    socklen_t slen = sizeof(sa);
    assert(getsockname(mdns.tcp_fd, (struct sockaddr *)&sa, &slen) == 0);
    uint16_t mock_port = ntohs(sa.sin_port);
    assert(bind(mdns.udp_fd, (struct sockaddr *)&sa, sizeof(sa)) == 0);

    int flags = fcntl(mdns.tcp_fd, F_GETFL, 0);
    fcntl(mdns.tcp_fd, F_SETFL, flags | O_NONBLOCK);

    pthread_t dns_th;
    assert(pthread_create(&dns_th, NULL, mock_dns_thread, &mdns) == 0);

    char env_dns[64];
    snprintf(env_dns, sizeof(env_dns), "127.0.0.1:%u", mock_port);
    setenv("SVM_UPSTREAM_DNS", env_dns, 1);
    setenv("SVM_NAT_ALLOW_LOOPBACK", "1", 1);

    HvVirtioNet *nic = calloc(1, sizeof(*nic));
    assert(nic != NULL);
    SvmNetNat *nat = svm_net_nat_create(NULL, nic);
    assert(nat != NULL);
    assert(nic->transmit != NULL);
    assert(nic->rx_ready == svm_net_nat_deliver);

    test_arp(nic, nat);
    test_dhcp(nic, nat);
    test_dns(nic, nat, mock_port);
    test_udp_nat(nic, nat);
    test_tcp_rst_and_blocked(nic, nat);
    test_tcp_download_retransmit_and_backpressure(nic, nat);
    test_tcp_zero_window(nic, nat);
    test_tcp_upload_overlap_and_data_fin_half_close(nic, nat);

    svm_net_nat_destroy(nat);
    assert(nic->transmit == NULL && nic->rx_ready == NULL && nic->opaque == NULL);
    free(nic);

    atomic_store(&mdns.stop, 1);
    pthread_join(dns_th, NULL);
    close(mdns.udp_fd);
    close(mdns.tcp_fd);

    printf("test_net_nat: ALL PASS\n");
    return 0;
}
