#ifdef __APPLE__
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif
#else
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#include "net_nat.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

/* 10.0.2.0/24 virtual LAN (QEMU/SLIRP convention) */
#define GUEST_IP_HOST        0x0a00020fu /* 10.0.2.15 */
#define GW_IP_HOST           0x0a000202u /* 10.0.2.2  */
#define DNS_IP_HOST          0x0a000203u /* 10.0.2.3  */
#define BCAST_IP_HOST        0x0a0002ffu /* 10.0.2.255 */
#define MASK_HOST            0xffffff00u /* 255.255.255.0 */
#define FALLBACK_UPSTREAM_IP 0x01010101u /* 1.1.1.1 (used only for non-A/AAAA when resolv.conf unavailable) */

#define NAT_MAX_TCP          128
#define NAT_MAX_UDP          64
#define NAT_RX_RING          512
#define NAT_RX_RESERVE       16          /* keep slots free for ARP/DHCP/DNS/ACK/FIN/RST */
#define NAT_MAX_FRAME        1600
#define NAT_TCP_MSS          1440
#define NAT_TCP_SND_BUF      65536u      /* power of two: host -> guest retransmit ring */
#define NAT_TCP_SND_MASK     (NAT_TCP_SND_BUF - 1u)
#define NAT_TCP_TX_BUF       65536u      /* power of two: guest -> host send ring */
#define NAT_TCP_TX_MASK      (NAT_TCP_TX_BUF - 1u)

#define NAT_TCP_RTO_INIT_MS  250u
#define NAT_TCP_RTO_MAX_MS   8000u
#define NAT_TCP_ZWP_MS       500u
#define NAT_TCP_MAX_RETRIES  8
#define NAT_TCP_CONNECT_MS   30000ull
#define NAT_TCP_CLOSING_MS   30000ull
#define NAT_TCP_IDLE_MS      300000ull
#define NAT_UDP_IDLE_MS      60000ull

#define NAT_DNS_WORKERS      4
#define NAT_DNS_QSIZE        64
#define NAT_DNS_MAX_PACKET   1472
#define NAT_DNS_MAX_NAME     256
#define NAT_DNS_CACHE_TTL_MS 30000ull

#ifdef MSG_NOSIGNAL
#define NAT_SEND_FLAGS MSG_NOSIGNAL
#else
#define NAT_SEND_FLAGS 0
#endif

static const uint8_t GW_MAC[6] = {0x52, 0x54, 0x00, 0x12, 0x34, 0x02};

enum {
    TCP_FREE = 0,
    TCP_CONNECTING = 1,   /* host non-blocking connect() in progress */
    TCP_SYN_RCVD = 2,     /* SYN+ACK sent to guest, awaiting 3-way handshake ACK */
    TCP_ESTABLISHED = 3,  /* bidirectional open */
    TCP_CLOSE_WAIT = 4,   /* guest sent FIN; host -> guest still open */
    TCP_FIN_WAIT = 5,     /* host reached EOF; guest -> host still open */
    TCP_CLOSING = 6,      /* both sides sent FIN; awaiting final ACK of our FIN */
};

typedef struct {
    int state;
    int fd;
    uint32_t src_ip;       /* guest IP, host byte order */
    uint32_t dst_ip;       /* destination IP seen by guest, host byte order */
    uint16_t src_port;     /* guest port, host byte order */
    uint16_t dst_port;     /* destination port seen by guest, host byte order */
    uint8_t guest_mac[6];

    uint32_t guest_seq;    /* next expected seq from guest */
    uint32_t host_una;     /* oldest unacknowledged seq sent to guest */
    uint32_t host_nxt;     /* next seq to transmit to guest */
    uint32_t guest_win;    /* guest advertised receive window (unscaled) */

    uint8_t syn_unacked;   /* 1 while SYN occupies 1 seq at host_una */
    uint8_t host_eof;      /* 1 once host socket returned EOF */
    uint8_t fin_sent;      /* 1 while our FIN occupies 1 seq at host_una + snd_len */
    uint8_t fin_acked;     /* 1 once guest has acknowledged our FIN */
    uint8_t guest_fin;     /* 1 once guest sent in-order FIN */
    uint8_t shut_wr_done;  /* 1 once shutdown(fd, SHUT_WR) called */

    uint8_t *snd_buf;      /* host -> guest unacked + queued bytes [NAT_TCP_SND_BUF] */
    uint32_t snd_head;
    uint32_t snd_len;

    uint8_t *tx_buf;       /* guest -> host pending send bytes [NAT_TCP_TX_BUF] */
    uint32_t tx_head;
    uint32_t tx_len;

    uint8_t dup_acks;
    uint8_t rto_armed;
    uint8_t rto_retries;
    uint32_t rto_ms;
    uint64_t rto_deadline_ms;
    uint64_t last_active_ms;
} TcpConn;

typedef struct {
    int used;
    int fd;
    uint32_t src_ip;       /* guest IP, host byte order */
    uint32_t dst_ip;       /* original destination IP (e.g. 10.0.2.3) */
    uint32_t real_ip;      /* actual upstream IP */
    uint16_t src_port;
    uint16_t dst_port;     /* original destination port (e.g. 53) */
    uint16_t real_port;    /* actual upstream port */
    uint8_t guest_mac[6];
    uint64_t last_active_ms;
} UdpConn;

typedef struct {
    uint16_t len;
    uint8_t data[NAT_MAX_FRAME];
} RxFrame;

typedef struct {
    uint8_t src_mac[6];
    uint32_t src_ip;
    uint32_t dst_ip;
    uint16_t src_port;
    uint16_t dst_port;
    uint16_t txid;
    uint16_t flags;
    uint16_t q_len;        /* length of question section bytes starting at offset 12 */
    uint8_t question[512]; /* verbatim question wire bytes */
    char qname[NAT_DNS_MAX_NAME];
} DnsRequest;

struct SvmNetNat {
    HvMachine *m;
    HvVirtioNet *nic;
    int allow_loopback;

    pthread_mutex_t mu;
    TcpConn tcp[NAT_MAX_TCP];
    UdpConn udp[NAT_MAX_UDP];
    uint32_t upstream_dns_ip;
    uint16_t upstream_dns_port;
    uint64_t upstream_dns_checked_ms;
    uint32_t isn_counter;

    _Atomic uint16_t ip_id;

    pthread_mutex_t rx_mu;
    RxFrame rx_ring[NAT_RX_RING];
    uint32_t rx_head, rx_tail;

    pthread_mutex_t dns_mu;
    pthread_cond_t dns_cv;
    DnsRequest dns_q[NAT_DNS_QSIZE];
    uint32_t dns_head, dns_tail;
    pthread_t dns_threads[NAT_DNS_WORKERS];
    int dns_started;

    int wake_pipe[2];
    pthread_t io_thread;
    int io_started;
    _Atomic int stopping;
};

/* ---- Byte order, time, checksum & ring helpers ---- */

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

static uint64_t now_monotonic_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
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

static uint16_t ip_checksum(const uint8_t *hdr, size_t len) {
    return csum_finish(csum_add(0, hdr, len));
}

static uint16_t l4_checksum(uint32_t src_ip, uint32_t dst_ip, uint8_t proto,
                            const uint8_t *seg, size_t len) {
    uint8_t pseudo[12];
    wr32(pseudo + 0, src_ip);
    wr32(pseudo + 4, dst_ip);
    pseudo[8] = 0;
    pseudo[9] = proto;
    wr16(pseudo + 10, (uint16_t)len);
    uint32_t s = csum_add(0, pseudo, 12);
    s = csum_add(s, seg, len);
    return csum_finish(s);
}

static void ring_write(uint8_t *buf, uint32_t mask, uint32_t head, uint32_t *len,
                       const uint8_t *src, uint32_t n) {
    uint32_t cap = mask + 1u;
    uint32_t pos = (head + *len) & mask;
    uint32_t first = cap - pos;
    if (first > n) first = n;
    memcpy(buf + pos, src, first);
    if (n > first) memcpy(buf, src + first, n - first);
    *len += n;
}

static void ring_read_at(const uint8_t *buf, uint32_t mask, uint32_t head, uint32_t off,
                         uint8_t *dst, uint32_t n) {
    uint32_t cap = mask + 1u;
    uint32_t pos = (head + off) & mask;
    uint32_t first = cap - pos;
    if (first > n) first = n;
    memcpy(dst, buf + pos, first);
    if (n > first) memcpy(dst + first, buf, n - first);
}

static void ring_consume(uint32_t mask, uint32_t *head, uint32_t *len, uint32_t n) {
    if (n > *len) n = *len;
    *head = (*head + n) & mask;
    *len -= n;
}

static void set_nonblock(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
#ifdef SO_NOSIGPIPE
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
}

static void wake_io(SvmNetNat *nat) {
    if (nat->wake_pipe[1] >= 0) {
        uint8_t b = 1;
        ssize_t n = write(nat->wake_pipe[1], &b, 1);
        (void)n;
    }
}

static int ip_is_disallowed_external(const SvmNetNat *nat, uint32_t ip) {
    uint8_t top = (uint8_t)(ip >> 24);
    if (ip == 0xffffffffu || top == 0) return 1;
    if ((ip & 0xf0000000u) == 0xe0000000u) return 1; /* multicast 224.0.0.0/4 */
    if ((ip & MASK_HOST) == (GW_IP_HOST & MASK_HOST)) return 1; /* virtual LAN */
    if (top == 127 && !nat->allow_loopback) return 1;
    return 0;
}

/* ---- RX ring & packet builders ---- */

static uint32_t rx_ring_free_slots(SvmNetNat *nat) {
    pthread_mutex_lock(&nat->rx_mu);
    uint32_t used = (nat->rx_tail + NAT_RX_RING - nat->rx_head) % NAT_RX_RING;
    pthread_mutex_unlock(&nat->rx_mu);
    return (NAT_RX_RING - 1u) - used;
}

static int rx_enqueue(SvmNetNat *nat, const uint8_t *frame, size_t len) {
    if (len < 14 || len > NAT_MAX_FRAME) return 0;
    int ok = 0;
    pthread_mutex_lock(&nat->rx_mu);
    uint32_t next = (nat->rx_tail + 1u) % NAT_RX_RING;
    if (next != nat->rx_head) {
        nat->rx_ring[nat->rx_tail].len = (uint16_t)len;
        memcpy(nat->rx_ring[nat->rx_tail].data, frame, len);
        nat->rx_tail = next;
        ok = 1;
    }
    pthread_mutex_unlock(&nat->rx_mu);
    if (ok && nat->m) hv_machine_wake(nat->m);
    return ok;
}

static int send_ipv4(SvmNetNat *nat, const uint8_t dst_mac[6], uint32_t src_ip, uint32_t dst_ip,
                     uint8_t proto, const uint8_t *payload, size_t plen) {
    if (14 + 20 + plen > NAT_MAX_FRAME) return 0;
    uint8_t f[NAT_MAX_FRAME];
    memcpy(f + 0, dst_mac, 6);
    memcpy(f + 6, GW_MAC, 6);
    wr16(f + 12, 0x0800);

    uint16_t id = (uint16_t)(atomic_fetch_add_explicit(&nat->ip_id, 1u, memory_order_relaxed) + 1u);
    uint8_t *ip = f + 14;
    ip[0] = 0x45;
    ip[1] = 0;
    wr16(ip + 2, (uint16_t)(20 + plen));
    wr16(ip + 4, id);
    wr16(ip + 6, 0x4000); /* DF */
    ip[8] = 64;
    ip[9] = proto;
    wr16(ip + 10, 0);
    wr32(ip + 12, src_ip);
    wr32(ip + 16, dst_ip);
    wr16(ip + 10, ip_checksum(ip, 20));
    memcpy(ip + 20, payload, plen);
    return rx_enqueue(nat, f, 14 + 20 + plen);
}

static int send_udp(SvmNetNat *nat, const uint8_t dst_mac[6], uint32_t src_ip, uint16_t src_port,
                    uint32_t dst_ip, uint16_t dst_port, const uint8_t *data, size_t dlen) {
    if (8 + dlen > NAT_MAX_FRAME - 34) return 0;
    uint8_t seg[NAT_MAX_FRAME];
    wr16(seg + 0, src_port);
    wr16(seg + 2, dst_port);
    wr16(seg + 4, (uint16_t)(8 + dlen));
    wr16(seg + 6, 0);
    if (dlen) memcpy(seg + 8, data, dlen);
    uint16_t cs = l4_checksum(src_ip, dst_ip, 17, seg, 8 + dlen);
    wr16(seg + 6, cs ? cs : 0xffffu);
    return send_ipv4(nat, dst_mac, src_ip, dst_ip, 17, seg, 8 + dlen);
}

static int send_tcp(SvmNetNat *nat, const uint8_t dst_mac[6], uint32_t src_ip, uint16_t src_port,
                    uint32_t dst_ip, uint16_t dst_port, uint32_t seq, uint32_t ack,
                    uint8_t flags, uint16_t win, const uint8_t *data, size_t dlen) {
    int syn = (flags & 0x02) != 0;
    size_t hlen = syn ? 24 : 20;
    if (hlen + dlen > NAT_MAX_FRAME - 34) return 0;
    uint8_t seg[NAT_MAX_FRAME];
    memset(seg, 0, hlen);
    wr16(seg + 0, src_port);
    wr16(seg + 2, dst_port);
    wr32(seg + 4, seq);
    wr32(seg + 8, ack);
    seg[12] = (uint8_t)((hlen / 4) << 4);
    seg[13] = flags;
    wr16(seg + 14, win);
    if (syn) {
        seg[20] = 2;
        seg[21] = 4;
        wr16(seg + 22, NAT_TCP_MSS); /* MSS option (no Window Scale -> guest uses unscaled window) */
    }
    if (dlen) memcpy(seg + hlen, data, dlen);
    wr16(seg + 16, l4_checksum(src_ip, dst_ip, 6, seg, hlen + dlen));
    return send_ipv4(nat, dst_mac, src_ip, dst_ip, 6, seg, hlen + dlen);
}

/* ---- Host upstream DNS discovery (for non-A/AAAA & TCP DNS fallback) ---- */

static int parse_ip_port_spec(const char *spec, uint32_t *out_ip, uint16_t *out_port) {
    char buf[64];
    size_t n = strlen(spec);
    if (n == 0 || n >= sizeof(buf)) return 0;
    memcpy(buf, spec, n + 1);

    uint16_t port = 53;
    char *colon = strchr(buf, ':');
    if (colon) {
        *colon++ = '\0';
        long p = strtol(colon, NULL, 10);
        if (p <= 0 || p > 65535) return 0;
        port = (uint16_t)p;
    }
    struct in_addr ina;
    if (inet_pton(AF_INET, buf, &ina) != 1) return 0;
    *out_ip = ntohl(ina.s_addr);
    *out_port = port;
    return 1;
}

static void get_upstream_dns_locked(SvmNetNat *nat, uint64_t now_ms, uint32_t *out_ip, uint16_t *out_port) {
    if (nat->upstream_dns_ip != 0 &&
        now_ms >= nat->upstream_dns_checked_ms &&
        now_ms - nat->upstream_dns_checked_ms < NAT_DNS_CACHE_TTL_MS) {
        *out_ip = nat->upstream_dns_ip;
        *out_port = nat->upstream_dns_port;
        return;
    }

    uint32_t ip = 0;
    uint16_t port = 53;

    const char *env = getenv("SVM_UPSTREAM_DNS");
    if (env && *env && parse_ip_port_spec(env, &ip, &port)) {
        nat->upstream_dns_ip = ip;
        nat->upstream_dns_port = port;
        nat->upstream_dns_checked_ms = now_ms;
        *out_ip = ip;
        *out_port = port;
        return;
    }

    FILE *f = fopen("/etc/resolv.conf", "r");
    if (f) {
        char line[256];
        while (fgets(line, sizeof(line), f)) {
            char *p = line;
            while (*p == ' ' || *p == '\t') p++;
            if (strncmp(p, "nameserver", 10) != 0) continue;
            p += 10;
            if (*p != ' ' && *p != '\t') continue;
            while (*p == ' ' || *p == '\t') p++;
            char *end = p;
            while (*end && *end != ' ' && *end != '\t' && *end != '\r' && *end != '\n' && *end != '#') end++;
            *end = '\0';
            struct in_addr ina;
            if (inet_pton(AF_INET, p, &ina) == 1) {
                uint32_t cand = ntohl(ina.s_addr);
                if (cand != 0 && cand != DNS_IP_HOST && cand != GW_IP_HOST) {
                    ip = cand;
                    break;
                }
            }
        }
        fclose(f);
    }

    if (ip == 0) ip = FALLBACK_UPSTREAM_IP;
    nat->upstream_dns_ip = ip;
    nat->upstream_dns_port = 53;
    nat->upstream_dns_checked_ms = now_ms;
    *out_ip = ip;
    *out_port = 53;
}

/* ---- Host-native async DNS proxy ---- */

/* Parses standard RFC 1035 query. Returns 1 on valid IN query, 0 if unsupported/malformed. */
static int dns_parse_query(const uint8_t *data, size_t dlen,
                           char *qname, size_t qname_cap,
                           uint16_t *qtype, uint16_t *qclass, uint16_t *q_len) {
    if (dlen < 17) return 0;
    uint16_t flags = rd16(data + 2);
    uint16_t qdcount = rd16(data + 4);
    if ((flags & 0x8000u) != 0) return 0;   /* must be query (QR=0) */
    if ((flags & 0x7800u) != 0) return 0;   /* must be standard query (OPCODE=0) */
    if (qdcount < 1) return 0;

    size_t off = 12;
    size_t out = 0;
    while (off < dlen) {
        uint8_t llen = data[off++];
        if (llen == 0) break;
        if ((llen & 0xc0u) != 0) return 0;  /* compression pointer in question: forward raw */
        if (llen > 63 || off + llen > dlen) return 0;
        if (out > 0) {
            if (out + 1 >= qname_cap) return 0;
            qname[out++] = '.';
        }
        if (out + llen >= qname_cap) return 0;
        memcpy(qname + out, data + off, llen);
        out += llen;
        off += llen;
    }
    qname[out] = '\0';
    if (off + 4 > dlen) return 0;
    *qtype = rd16(data + off);
    *qclass = rd16(data + off + 2);
    off += 4;
    if (off - 12 > 512) return 0;
    *q_len = (uint16_t)(off - 12);
    return 1;
}

static size_t dns_build_response(uint8_t *out, size_t cap,
                                 uint16_t txid, uint16_t req_flags, uint8_t rcode,
                                 const uint8_t *question, uint16_t q_len,
                                 const uint32_t *addrs, size_t n_addrs) {
    if (12u + q_len > cap) return 0;
    memset(out, 0, 12);
    wr16(out + 0, txid);
    /* QR=1 (0x8000), copy RD (0x0100), RA=1 (0x0080), RCODE */
    uint16_t rflags = (uint16_t)(0x8080u | (req_flags & 0x0100u) | (rcode & 0x0fu));
    wr16(out + 2, rflags);
    wr16(out + 4, 1); /* QDCOUNT */
    memcpy(out + 12, question, q_len);
    size_t pos = 12u + q_len;

    uint16_t ancount = 0;
    for (size_t i = 0; i < n_addrs; i++) {
        if (pos + 16u > cap) break;
        out[pos + 0] = 0xc0; /* name pointer to offset 12 (QNAME) */
        out[pos + 1] = 0x0c;
        wr16(out + pos + 2, 1);  /* TYPE A */
        wr16(out + pos + 4, 1);  /* CLASS IN */
        wr32(out + pos + 6, 60); /* TTL 60s */
        wr16(out + pos + 10, 4); /* RDLENGTH */
        wr32(out + pos + 12, addrs[i]);
        pos += 16u;
        ancount++;
    }
    wr16(out + 6, ancount);
    return pos;
}

static void *dns_worker_main(void *arg) {
    SvmNetNat *nat = arg;
    for (;;) {
        DnsRequest req;
        pthread_mutex_lock(&nat->dns_mu);
        while (nat->dns_head == nat->dns_tail &&
               !atomic_load_explicit(&nat->stopping, memory_order_acquire)) {
            pthread_cond_wait(&nat->dns_cv, &nat->dns_mu);
        }
        if (atomic_load_explicit(&nat->stopping, memory_order_acquire)) {
            pthread_mutex_unlock(&nat->dns_mu);
            break;
        }
        req = nat->dns_q[nat->dns_head];
        nat->dns_head = (nat->dns_head + 1u) % NAT_DNS_QSIZE;
        pthread_mutex_unlock(&nat->dns_mu);

        uint32_t addrs[8];
        size_t n_addrs = 0;
        uint8_t rcode = 0;

        if (req.qname[0] == '\0') {
            rcode = 3; /* NXDOMAIN */
        } else {
            struct addrinfo hints;
            memset(&hints, 0, sizeof(hints));
            hints.ai_family = AF_INET;
            hints.ai_socktype = SOCK_STREAM;

            struct addrinfo *res = NULL;
            int rc = getaddrinfo(req.qname, NULL, &hints, &res);
            if (rc == 0 && res) {
                for (struct addrinfo *ai = res; ai && n_addrs < 8; ai = ai->ai_next) {
                    if (ai->ai_family != AF_INET || !ai->ai_addr) continue;
                    const struct sockaddr_in *sin = (const struct sockaddr_in *)ai->ai_addr;
                    uint32_t ip = ntohl(sin->sin_addr.s_addr);
                    int dup = 0;
                    for (size_t j = 0; j < n_addrs; j++) {
                        if (addrs[j] == ip) { dup = 1; break; }
                    }
                    if (!dup) addrs[n_addrs++] = ip;
                }
                freeaddrinfo(res);
                rcode = 0;
            } else {
                if (res) freeaddrinfo(res);
                if (rc == EAI_NONAME
#ifdef EAI_NODATA
                    || rc == EAI_NODATA
#endif
                ) {
                    /* Distinguish true NXDOMAIN from IPv6-only hostname (NODATA). */
                    struct addrinfo h6;
                    memset(&h6, 0, sizeof(h6));
                    h6.ai_family = AF_INET6;
                    h6.ai_socktype = SOCK_STREAM;
                    struct addrinfo *res6 = NULL;
                    if (getaddrinfo(req.qname, NULL, &h6, &res6) == 0 && res6) {
                        freeaddrinfo(res6);
                        rcode = 0; /* NOERROR, 0 answers */
                    } else {
                        if (res6) freeaddrinfo(res6);
                        rcode = 3; /* NXDOMAIN */
                    }
                } else {
                    rcode = 2; /* SERVFAIL */
                }
            }
        }

        if (atomic_load_explicit(&nat->stopping, memory_order_acquire)) break;

        uint8_t resp[NAT_DNS_MAX_PACKET];
        size_t rlen = dns_build_response(resp, sizeof(resp), req.txid, req.flags, rcode,
                                         req.question, req.q_len, addrs, n_addrs);
        if (rlen > 0) {
            (void)send_udp(nat, req.src_mac, req.dst_ip, req.dst_port,
                           req.src_ip, req.src_port, resp, rlen);
        }
    }
    return NULL;
}

/* Returns 1 if handled locally/asynchronously by host DNS proxy, 0 to forward via raw UDP NAT. */
static int handle_dns_udp(SvmNetNat *nat, const uint8_t *src_mac, uint32_t src_ip,
                          uint16_t sport, uint32_t dst_ip, uint16_t dport,
                          const uint8_t *data, size_t dlen) {
    char qname[NAT_DNS_MAX_NAME];
    uint16_t qtype = 0, qclass = 0, q_len = 0;
    if (!dns_parse_query(data, dlen, qname, sizeof(qname), &qtype, &qclass, &q_len)) {
        return 0;
    }
    if (qclass != 1 || qname[0] == '\0') return 0; /* non-IN or root: forward upstream */

    uint16_t txid = rd16(data + 0);
    uint16_t flags = rd16(data + 2);

    /* Virtual LAN is IPv4-only: answer AAAA immediately with NODATA to avoid 5s stalls. */
    if (qtype == 28) {
        uint8_t resp[NAT_DNS_MAX_PACKET];
        size_t rlen = dns_build_response(resp, sizeof(resp), txid, flags, 0,
                                         data + 12, q_len, NULL, 0);
        if (rlen > 0) {
            (void)send_udp(nat, src_mac, dst_ip, dport, src_ip, sport, resp, rlen);
        }
        return 1;
    }

    if (qtype != 1) return 0; /* TXT, SRV, MX, PTR, NS, etc.: forward to upstream DNS */

    pthread_mutex_lock(&nat->dns_mu);
    uint32_t next = (nat->dns_tail + 1u) % NAT_DNS_QSIZE;
    if (next != nat->dns_head) {
        DnsRequest *r = &nat->dns_q[nat->dns_tail];
        memcpy(r->src_mac, src_mac, 6);
        r->src_ip = src_ip;
        r->dst_ip = dst_ip;
        r->src_port = sport;
        r->dst_port = dport;
        r->txid = txid;
        r->flags = flags;
        r->q_len = q_len;
        memcpy(r->question, data + 12, q_len);
        memcpy(r->qname, qname, strlen(qname) + 1);
        nat->dns_tail = next;
        pthread_cond_signal(&nat->dns_cv);
    }
    pthread_mutex_unlock(&nat->dns_mu);
    return 1;
}

/* ---- ARP ---- */

static void handle_arp(SvmNetNat *nat, const uint8_t *f, size_t len) {
    if (len < 42) return;
    const uint8_t *arp = f + 14;
    if (rd16(arp + 0) != 1 || rd16(arp + 2) != 0x0800 ||
        arp[4] != 6 || arp[5] != 4 || rd16(arp + 6) != 1) {
        return;
    }
    uint32_t spa = rd32(arp + 14);
    uint32_t tpa = rd32(arp + 24);
    /* Ignore DAD probes for guest IP and gratuitous ARP announcements. */
    if (tpa == GUEST_IP_HOST || (spa != 0 && spa == tpa)) return;

    uint8_t rep[42];
    memcpy(rep + 0, arp + 8, 6); /* dst = sender MAC */
    memcpy(rep + 6, GW_MAC, 6);
    wr16(rep + 12, 0x0806);
    wr16(rep + 14, 1);
    wr16(rep + 16, 0x0800);
    rep[18] = 6;
    rep[19] = 4;
    wr16(rep + 20, 2); /* reply */
    memcpy(rep + 22, GW_MAC, 6);
    wr32(rep + 28, tpa);
    memcpy(rep + 32, arp + 8, 6);
    memcpy(rep + 38, arp + 14, 4);
    (void)rx_enqueue(nat, rep, sizeof(rep));
}

/* ---- DHCP (RFC 2131: 10.0.2.15/24, gw 10.0.2.2, dns 10.0.2.3) ---- */

static void handle_dhcp(SvmNetNat *nat, const uint8_t *src_mac, const uint8_t *udp, size_t ulen) {
    if (ulen < 240) return;
    if (udp[0] != 1) return;                     /* BOOTREQUEST */
    if (rd32(udp + 236) != 0x63825363u) return;  /* magic cookie */

    uint8_t msg_type = 0;
    for (size_t i = 240; i < ulen;) {
        uint8_t opt = udp[i++];
        if (opt == 0) continue;
        if (opt == 255) break;
        if (i >= ulen) break;
        uint8_t olen = udp[i++];
        if (i + olen > ulen) break;
        if (opt == 53 && olen >= 1) msg_type = udp[i];
        i += olen;
    }
    if (msg_type != 1 && msg_type != 3 && msg_type != 8) return; /* DISCOVER, REQUEST, INFORM */

    uint16_t req_flags = rd16(udp + 10);
    uint32_t ciaddr = rd32(udp + 12);

    uint8_t rep[320];
    memset(rep, 0, sizeof(rep));
    rep[0] = 2; /* BOOTREPLY */
    rep[1] = 1;
    rep[2] = 6;
    memcpy(rep + 4, udp + 4, 4);    /* xid */
    wr16(rep + 10, req_flags);      /* RFC 2131 §4.1: echo flags */
    if (ciaddr != 0) wr32(rep + 12, ciaddr);
    if (msg_type != 8) wr32(rep + 16, GUEST_IP_HOST); /* yiaddr (0 for INFORM) */
    wr32(rep + 20, GW_IP_HOST);     /* siaddr */
    memcpy(rep + 28, udp + 28, 16); /* chaddr */
    wr32(rep + 236, 0x63825363u);

    size_t o = 240;
    rep[o++] = 53; rep[o++] = 1; rep[o++] = (msg_type == 1) ? 2 : 5; /* OFFER / ACK */
    rep[o++] = 54; rep[o++] = 4; wr32(rep + o, GW_IP_HOST); o += 4;
    if (msg_type != 8) {
        rep[o++] = 51; rep[o++] = 4; wr32(rep + o, 86400); o += 4; /* lease 24h */
        rep[o++] = 58; rep[o++] = 4; wr32(rep + o, 43200); o += 4; /* T1 12h */
        rep[o++] = 59; rep[o++] = 4; wr32(rep + o, 75600); o += 4; /* T2 21h */
    }
    rep[o++] = 1;  rep[o++] = 4; wr32(rep + o, MASK_HOST); o += 4;
    rep[o++] = 28; rep[o++] = 4; wr32(rep + o, BCAST_IP_HOST); o += 4;
    rep[o++] = 3;  rep[o++] = 4; wr32(rep + o, GW_IP_HOST); o += 4;
    rep[o++] = 6;  rep[o++] = 4; wr32(rep + o, DNS_IP_HOST); o += 4;
    rep[o++] = 26; rep[o++] = 2; wr16(rep + o, 1500); o += 2;
    rep[o++] = 255;

    /* Pad to BOOTP standard 300-byte minimum payload. */
    size_t out_len = o < 300 ? 300 : o;

    static const uint8_t bcast[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    const uint8_t *dst_mac = src_mac;
    uint32_t dst_ip = GUEST_IP_HOST;
    if (ciaddr != 0) {
        dst_mac = src_mac;
        dst_ip = ciaddr;
    } else if ((req_flags & 0x8000u) != 0 || msg_type == 1) {
        dst_mac = bcast;
        dst_ip = 0xffffffffu;
    }
    (void)send_udp(nat, dst_mac, GW_IP_HOST, 67, dst_ip, 68, rep, out_len);
}

/* ---- ICMP ---- */

static void handle_icmp(SvmNetNat *nat, const uint8_t *src_mac, uint32_t src_ip, uint32_t dst_ip,
                        const uint8_t *icmp, size_t len) {
    if (len < 8 || icmp[0] != 8) return; /* Echo Request only */
    if (len > NAT_MAX_FRAME - 34) return;
    uint8_t rep[NAT_MAX_FRAME];
    memcpy(rep, icmp, len);
    rep[0] = 0; /* Echo Reply */
    wr16(rep + 2, 0);
    wr16(rep + 2, ip_checksum(rep, len));
    (void)send_ipv4(nat, src_mac, dst_ip, src_ip, 1, rep, len);
}

/* ---- UDP NAT ---- */

static void handle_udp(SvmNetNat *nat, const uint8_t *src_mac, uint32_t src_ip, uint32_t dst_ip,
                       const uint8_t *seg, size_t len) {
    if (len < 8) return;
    uint16_t sport = rd16(seg + 0);
    uint16_t dport = rd16(seg + 2);
    uint16_t ulen = rd16(seg + 4);
    if (ulen < 8 || ulen > len) return;
    const uint8_t *data = seg + 8;
    size_t dlen = ulen - 8;

    if (dport == 67) {
        handle_dhcp(nat, src_mac, data, dlen);
        return;
    }

    int is_dns_redir = (dst_ip == DNS_IP_HOST || dst_ip == GW_IP_HOST) && dport == 53;
    if (is_dns_redir) {
        if (handle_dns_udp(nat, src_mac, src_ip, sport, dst_ip, dport, data, dlen)) {
            return;
        }
    } else if (ip_is_disallowed_external(nat, dst_ip)) {
        return;
    }

    uint64_t now_ms = now_monotonic_ms();
    pthread_mutex_lock(&nat->mu);

    uint32_t target_ip = dst_ip;
    uint16_t target_port = dport;
    if (is_dns_redir) {
        get_upstream_dns_locked(nat, now_ms, &target_ip, &target_port);
    }

    UdpConn *c = NULL;
    for (int i = 0; i < NAT_MAX_UDP; i++) {
        if (nat->udp[i].used && nat->udp[i].src_port == sport &&
            nat->udp[i].src_ip == src_ip &&
            nat->udp[i].dst_ip == dst_ip && nat->udp[i].dst_port == dport) {
            c = &nat->udp[i];
            break;
        }
    }
    if (!c) {
        int slot = -1;
        uint64_t oldest = UINT64_MAX;
        for (int i = 0; i < NAT_MAX_UDP; i++) {
            if (!nat->udp[i].used) { slot = i; break; }
            if (nat->udp[i].last_active_ms < oldest) {
                oldest = nat->udp[i].last_active_ms;
                slot = i;
            }
        }
        if (slot >= 0) {
            c = &nat->udp[slot];
            if (c->used && c->fd >= 0) close(c->fd);
            int fd = socket(AF_INET, SOCK_DGRAM, 0);
            if (fd >= 0) {
                set_nonblock(fd);
                struct sockaddr_in sa;
                memset(&sa, 0, sizeof(sa));
                sa.sin_family = AF_INET;
                sa.sin_addr.s_addr = htonl(target_ip);
                sa.sin_port = htons(target_port);
                if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0) {
                    c->used = 1;
                    c->fd = fd;
                    c->src_ip = src_ip;
                    c->dst_ip = dst_ip;
                    c->real_ip = target_ip;
                    c->src_port = sport;
                    c->dst_port = dport;
                    c->real_port = target_port;
                    memcpy(c->guest_mac, src_mac, 6);
                } else {
                    close(fd);
                    c->used = 0;
                    c->fd = -1;
                    c = NULL;
                }
            } else {
                c->used = 0;
                c->fd = -1;
                c = NULL;
            }
        }
    }
    if (c) {
        c->last_active_ms = now_ms;
        (void)send(c->fd, data, dlen, NAT_SEND_FLAGS);
    }
    pthread_mutex_unlock(&nat->mu);
    wake_io(nat);
}

/* ---- TCP NAT (reliable state machine, retransmit ring, TX backpressure, half-close) ---- */

static uint16_t tcp_advert_win(const TcpConn *c) {
    uint32_t free_bytes = NAT_TCP_TX_BUF - c->tx_len;
    return free_bytes > 65535u ? 65535u : (uint16_t)free_bytes;
}

static uint32_t tcp_payload_inflight(const TcpConn *c) {
    if (c->syn_unacked) return 0;
    uint32_t seq_in_flight = c->host_nxt - c->host_una;
    if (c->fin_sent && seq_in_flight > 0) seq_in_flight--;
    return seq_in_flight <= c->snd_len ? seq_in_flight : c->snd_len;
}

static void tcp_close_locked(TcpConn *c) {
    if (c->fd >= 0) close(c->fd);
    free(c->snd_buf);
    free(c->tx_buf);
    memset(c, 0, sizeof(*c));
    c->fd = -1;
    c->state = TCP_FREE;
}

/* Flushes guest -> host tx_buf into the host socket.
   Returns 1 if drained, 0 if blocked (EAGAIN), -1 on fatal socket error. */
static int tcp_flush_tx_locked(TcpConn *c) {
    while (c->tx_len > 0) {
        uint32_t chunk = NAT_TCP_TX_BUF - c->tx_head;
        if (chunk > c->tx_len) chunk = c->tx_len;
        ssize_t w = send(c->fd, c->tx_buf + c->tx_head, chunk, NAT_SEND_FLAGS);
        if (w > 0) {
            ring_consume(NAT_TCP_TX_MASK, &c->tx_head, &c->tx_len, (uint32_t)w);
        } else if (w < 0 && errno == EINTR) {
            continue;
        } else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            return 0;
        } else {
            return -1;
        }
    }
    if (c->guest_fin && !c->shut_wr_done && c->fd >= 0) {
        (void)shutdown(c->fd, SHUT_WR);
        c->shut_wr_done = 1;
    }
    return 1;
}

/* Sends queued host -> guest payload segments and/or FIN respecting guest_win & rx_ring room. */
static void tcp_flush_rx_locked(SvmNetNat *nat, TcpConn *c, uint64_t now_ms) {
    if (c->state == TCP_FREE || c->state == TCP_CONNECTING || c->state == TCP_SYN_RCVD) return;
    if (c->syn_unacked) return;

    uint32_t inflight = tcp_payload_inflight(c);
    uint32_t win = c->guest_win;

    if (win == 0) {
        /* Zero-window pause: arm a probe timer if data is waiting to be sent. */
        if (c->snd_len > inflight && !c->rto_armed) {
            c->rto_armed = 1;
            c->rto_deadline_ms = now_ms + NAT_TCP_ZWP_MS;
        }
        return;
    }

    uint16_t adv_win = tcp_advert_win(c);
    uint8_t seg_buf[NAT_TCP_MSS];

    while (inflight < c->snd_len && inflight < win) {
        if (rx_ring_free_slots(nat) <= NAT_RX_RESERVE) break;
        uint32_t avail = c->snd_len - inflight;
        uint32_t wroom = win - inflight;
        uint32_t chunk = avail < wroom ? avail : wroom;
        if (chunk > NAT_TCP_MSS) chunk = NAT_TCP_MSS;

        ring_read_at(c->snd_buf, NAT_TCP_SND_MASK, c->snd_head, inflight, seg_buf, chunk);
        int is_last = (inflight + chunk == c->snd_len) || (inflight + chunk == win);
        uint8_t fl = is_last ? 0x18 : 0x10; /* PSH|ACK on end of burst, ACK otherwise */

        if (!send_tcp(nat, c->guest_mac, c->dst_ip, c->dst_port, c->src_ip, c->src_port,
                      c->host_nxt, c->guest_seq, fl, adv_win, seg_buf, chunk)) {
            break;
        }
        c->host_nxt += chunk;
        inflight += chunk;
        c->last_active_ms = now_ms;
    }

    /* Send FIN only after all buffered host -> guest payload bytes have been transmitted. */
    if (c->host_eof && !c->fin_sent && !c->fin_acked && inflight == c->snd_len) {
        if (rx_ring_free_slots(nat) > 0) {
            if (send_tcp(nat, c->guest_mac, c->dst_ip, c->dst_port, c->src_ip, c->src_port,
                         c->host_nxt, c->guest_seq, 0x11, adv_win, NULL, 0)) {
                c->host_nxt++;
                c->fin_sent = 1;
                if (c->state == TCP_ESTABLISHED) c->state = TCP_FIN_WAIT;
                else if (c->state == TCP_CLOSE_WAIT) c->state = TCP_CLOSING;
                c->last_active_ms = now_ms;
            }
        }
    }

    if (c->host_nxt != c->host_una && !c->rto_armed) {
        c->rto_armed = 1;
        c->rto_deadline_ms = now_ms + c->rto_ms;
    }
}

/* Retransmits the oldest unacknowledged segment (SYN+ACK, 1 MSS data / ZWP, or FIN+ACK). */
static void tcp_retransmit_locked(SvmNetNat *nat, TcpConn *c, uint64_t now_ms, int is_rto) {
    uint16_t adv_win = tcp_advert_win(c);
    if (c->syn_unacked) {
        (void)send_tcp(nat, c->guest_mac, c->dst_ip, c->dst_port, c->src_ip, c->src_port,
                       c->host_una, c->guest_seq, 0x12, adv_win, NULL, 0);
        return;
    }
    if (c->snd_len > 0) {
        uint32_t chunk = c->snd_len;
        if (chunk > NAT_TCP_MSS) chunk = NAT_TCP_MSS;
        if (c->guest_win == 0) {
            chunk = 1; /* 1-byte Zero-Window Probe */
        } else if (chunk > c->guest_win) {
            chunk = c->guest_win;
        }
        uint8_t seg_buf[NAT_TCP_MSS];
        ring_read_at(c->snd_buf, NAT_TCP_SND_MASK, c->snd_head, 0, seg_buf, chunk);
        if (send_tcp(nat, c->guest_mac, c->dst_ip, c->dst_port, c->src_ip, c->src_port,
                     c->host_una, c->guest_seq, 0x18, adv_win, seg_buf, chunk)) {
            if (is_rto) {
                /* Go-Back-N recovery on timeout (or advance host_nxt by 1 for ZWP). */
                uint32_t target_nxt = c->host_una + chunk;
                if (c->guest_win == 0) {
                    if (c->host_nxt == c->host_una) c->host_nxt = target_nxt;
                } else {
                    c->host_nxt = target_nxt;
                    c->fin_sent = 0; /* will re-send FIN once payload drains again */
                }
            }
            c->last_active_ms = now_ms;
        }
        return;
    }
    if (c->fin_sent) {
        (void)send_tcp(nat, c->guest_mac, c->dst_ip, c->dst_port, c->src_ip, c->src_port,
                       c->host_una, c->guest_seq, 0x11, adv_win, NULL, 0);
        c->last_active_ms = now_ms;
    }
}

static void handle_tcp(SvmNetNat *nat, const uint8_t *src_mac, uint32_t src_ip, uint32_t dst_ip,
                       const uint8_t *seg, size_t len) {
    if (len < 20) return;
    uint16_t sport = rd16(seg + 0);
    uint16_t dport = rd16(seg + 2);
    uint32_t seq = rd32(seg + 4);
    uint32_t ack = rd32(seg + 8);
    size_t hlen = (size_t)((seg[12] >> 4) * 4);
    if (hlen < 20 || hlen > len) return;
    uint8_t flags = seg[13];
    uint16_t win = rd16(seg + 14);
    const uint8_t *data = seg + hlen;
    size_t dlen = len - hlen;

    uint64_t now_ms = now_monotonic_ms();
    pthread_mutex_lock(&nat->mu);

    TcpConn *c = NULL;
    for (int i = 0; i < NAT_MAX_TCP; i++) {
        if (nat->tcp[i].state != TCP_FREE &&
            nat->tcp[i].src_ip == src_ip && nat->tcp[i].src_port == sport &&
            nat->tcp[i].dst_ip == dst_ip && nat->tcp[i].dst_port == dport) {
            c = &nat->tcp[i];
            break;
        }
    }

    if (flags & 0x04) { /* RST */
        if (c) tcp_close_locked(c);
        pthread_mutex_unlock(&nat->mu);
        return;
    }

    if ((flags & 0x02) && !(flags & 0x10)) { /* SYN */
        if (c) {
            /* Handle guest SYN retransmission without tearing down an in-progress handshake. */
            if (c->state == TCP_CONNECTING && seq + 1u == c->guest_seq) {
                c->last_active_ms = now_ms;
                pthread_mutex_unlock(&nat->mu);
                return;
            }
            if (c->state == TCP_SYN_RCVD && seq + 1u == c->guest_seq) {
                c->last_active_ms = now_ms;
                tcp_retransmit_locked(nat, c, now_ms, 0);
                pthread_mutex_unlock(&nat->mu);
                return;
            }
            tcp_close_locked(c);
            c = NULL;
        }

        int is_dns_redir = (dst_ip == DNS_IP_HOST || dst_ip == GW_IP_HOST) && dport == 53;
        if (!is_dns_redir && ip_is_disallowed_external(nat, dst_ip)) {
            pthread_mutex_unlock(&nat->mu);
            (void)send_tcp(nat, src_mac, dst_ip, dport, src_ip, sport, 0, seq + 1u, 0x14, 0, NULL, 0);
            return;
        }

        int slot = -1;
        uint64_t oldest = UINT64_MAX;
        for (int i = 0; i < NAT_MAX_TCP; i++) {
            if (nat->tcp[i].state == TCP_FREE) { slot = i; break; }
            if (nat->tcp[i].last_active_ms < oldest) {
                oldest = nat->tcp[i].last_active_ms;
                slot = i;
            }
        }
        if (slot < 0) {
            pthread_mutex_unlock(&nat->mu);
            (void)send_tcp(nat, src_mac, dst_ip, dport, src_ip, sport, 0, seq + 1u, 0x14, 0, NULL, 0);
            return;
        }
        c = &nat->tcp[slot];
        if (c->state != TCP_FREE) tcp_close_locked(c);

        uint8_t *sbuf = malloc(NAT_TCP_SND_BUF);
        uint8_t *tbuf = malloc(NAT_TCP_TX_BUF);
        int fd = (sbuf && tbuf) ? socket(AF_INET, SOCK_STREAM, 0) : -1;
        if (fd < 0) {
            free(sbuf);
            free(tbuf);
            pthread_mutex_unlock(&nat->mu);
            (void)send_tcp(nat, src_mac, dst_ip, dport, src_ip, sport, 0, seq + 1u, 0x14, 0, NULL, 0);
            return;
        }
        set_nonblock(fd);
        int one = 1;
        (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

        uint32_t target_ip = dst_ip;
        uint16_t target_port = dport;
        if (is_dns_redir) {
            get_upstream_dns_locked(nat, now_ms, &target_ip, &target_port);
        }

        struct sockaddr_in sa;
        memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_addr.s_addr = htonl(target_ip);
        sa.sin_port = htons(target_port);

        int rc = connect(fd, (struct sockaddr *)&sa, sizeof(sa));
        if (rc < 0 && errno != EINPROGRESS) {
            close(fd);
            free(sbuf);
            free(tbuf);
            pthread_mutex_unlock(&nat->mu);
            (void)send_tcp(nat, src_mac, dst_ip, dport, src_ip, sport, 0, seq + 1u, 0x14, 0, NULL, 0);
            return;
        }

        uint32_t isn = 0x10000000u + (++nat->isn_counter) * 65537u + (uint32_t)(now_ms & 0xffffu);
        c->fd = fd;
        c->src_ip = src_ip;
        c->dst_ip = dst_ip;
        c->src_port = sport;
        c->dst_port = dport;
        memcpy(c->guest_mac, src_mac, 6);
        c->guest_seq = seq + 1u;
        c->host_una = isn;
        c->host_nxt = isn;
        c->guest_win = win ? win : 16384u;
        c->snd_buf = sbuf;
        c->tx_buf = tbuf;
        c->rto_ms = NAT_TCP_RTO_INIT_MS;
        c->last_active_ms = now_ms;

        if (rc == 0) {
            c->state = TCP_SYN_RCVD;
            c->syn_unacked = 1;
            c->host_nxt = isn + 1u;
            c->rto_armed = 1;
            c->rto_deadline_ms = now_ms + c->rto_ms;
            (void)send_tcp(nat, src_mac, dst_ip, dport, src_ip, sport,
                           isn, c->guest_seq, 0x12, tcp_advert_win(c), NULL, 0);
        } else {
            c->state = TCP_CONNECTING;
        }
        pthread_mutex_unlock(&nat->mu);
        wake_io(nat);
        return;
    }

    if (!c) {
        pthread_mutex_unlock(&nat->mu);
        if (flags & 0x10) {
            (void)send_tcp(nat, src_mac, dst_ip, dport, src_ip, sport, ack, 0, 0x04, 0, NULL, 0);
        } else {
            uint32_t r_ack = seq + (uint32_t)dlen + ((flags & 0x01) ? 1u : 0u);
            (void)send_tcp(nat, src_mac, dst_ip, dport, src_ip, sport, 0, r_ack, 0x14, 0, NULL, 0);
        }
        return;
    }

    if (c->state == TCP_CONNECTING) {
        pthread_mutex_unlock(&nat->mu);
        return;
    }

    c->last_active_ms = now_ms;
    int need_ack = 0;
    int wake_needed = 0;

    /* 1. Process ACK & window update */
    if (flags & 0x10) {
        uint32_t old_win = c->guest_win;
        c->guest_win = win;

        uint32_t max_adv = c->host_nxt - c->host_una;
        int32_t adv_s = (int32_t)(ack - c->host_una);

        if (adv_s > 0 && (uint32_t)adv_s <= max_adv) {
            uint32_t adv = (uint32_t)adv_s;
            c->host_una += adv;
            c->dup_acks = 0;
            c->rto_ms = NAT_TCP_RTO_INIT_MS;
            c->rto_retries = 0;

            if (c->syn_unacked) {
                c->syn_unacked = 0;
                adv--;
                if (c->state == TCP_SYN_RCVD) {
                    c->state = TCP_ESTABLISHED;
                    wake_needed = 1;
                }
            }
            uint32_t data_ack = adv <= c->snd_len ? adv : c->snd_len;
            if (data_ack > 0) {
                ring_consume(NAT_TCP_SND_MASK, &c->snd_head, &c->snd_len, data_ack);
                adv -= data_ack;
                wake_needed = 1;
            }
            if (adv > 0 && c->fin_sent) {
                c->fin_sent = 0;
                c->fin_acked = 1;
                adv--;
            }

            if (c->host_una == c->host_nxt) {
                c->rto_armed = 0;
            } else {
                c->rto_armed = 1;
                c->rto_deadline_ms = now_ms + c->rto_ms;
            }

            if (c->state == TCP_CLOSING && c->fin_acked && c->snd_len == 0) {
                tcp_close_locked(c);
                pthread_mutex_unlock(&nat->mu);
                return;
            }
        } else if (adv_s == 0 && dlen == 0 && !(flags & 0x01)) {
            if (win != old_win) {
                /* Window update (e.g. reopened from 0): reset ZWP backoff and flush! */
                c->dup_acks = 0;
                if (old_win == 0 && win > 0) {
                    c->rto_ms = NAT_TCP_RTO_INIT_MS;
                    c->rto_retries = 0;
                }
                wake_needed = 1;
            } else if (!c->syn_unacked && c->snd_len > 0 && c->host_nxt != c->host_una) {
                if (c->dup_acks < 255 && ++c->dup_acks == 3) {
                    /* Fast retransmit on 3 duplicate ACKs */
                    tcp_retransmit_locked(nat, c, now_ms, 0);
                    c->rto_armed = 1;
                    c->rto_deadline_ms = now_ms + c->rto_ms;
                }
            }
        }
    }

    /* 2. Process incoming guest payload (including partial retransmit overlaps) */
    if (dlen > 0 && (c->state == TCP_ESTABLISHED || c->state == TCP_FIN_WAIT)) {
        int32_t diff = (int32_t)(c->guest_seq - seq);
        if (diff >= 0 && (size_t)diff < dlen) {
            const uint8_t *new_data = data + (size_t)diff;
            size_t avail = dlen - (size_t)diff;
            uint32_t space = NAT_TCP_TX_BUF - c->tx_len;
            uint32_t take = (uint32_t)(avail < space ? avail : space);
            if (take > 0) {
                ring_write(c->tx_buf, NAT_TCP_TX_MASK, c->tx_head, &c->tx_len, new_data, take);
                c->guest_seq += take;
                int frc = tcp_flush_tx_locked(c);
                if (frc < 0) {
                    uint32_t hseq = c->host_nxt, gseq = c->guest_seq;
                    tcp_close_locked(c);
                    pthread_mutex_unlock(&nat->mu);
                    (void)send_tcp(nat, src_mac, dst_ip, dport, src_ip, sport, hseq, gseq, 0x14, 0, NULL, 0);
                    return;
                }
                if (c->tx_len > 0) wake_needed = 1;
            }
        }
        need_ack = 1;
    } else if (dlen == 0 && (flags & 0x10) && !(flags & 0x01) &&
               (c->state == TCP_ESTABLISHED || c->state == TCP_CLOSE_WAIT || c->state == TCP_FIN_WAIT) &&
               (int32_t)(seq - c->guest_seq) < 0) {
        need_ack = 1; /* reply to TCP keepalive probe */
    }

    /* 3. Process guest FIN (works even when piggybacked on DATA|FIN!) */
    if ((flags & 0x01) && c->state != TCP_SYN_RCVD) {
        if (!c->guest_fin && (seq + (uint32_t)dlen == c->guest_seq)) {
            c->guest_fin = 1;
            c->guest_seq++;
            need_ack = 1;

            if (c->tx_len == 0 && !c->shut_wr_done && c->fd >= 0) {
                (void)shutdown(c->fd, SHUT_WR);
                c->shut_wr_done = 1;
            } else if (c->tx_len > 0) {
                wake_needed = 1;
            }

            if (c->state == TCP_ESTABLISHED) {
                /* Half-close: keep reading host -> guest until host sends EOF! */
                c->state = TCP_CLOSE_WAIT;
            } else if (c->state == TCP_FIN_WAIT) {
                c->state = TCP_CLOSING;
                if (c->fin_acked && c->snd_len == 0) {
                    uint32_t hseq = c->host_nxt, gseq = c->guest_seq;
                    uint16_t awin = tcp_advert_win(c);
                    tcp_close_locked(c);
                    pthread_mutex_unlock(&nat->mu);
                    (void)send_tcp(nat, src_mac, dst_ip, dport, src_ip, sport, hseq, gseq, 0x10, awin, NULL, 0);
                    return;
                }
            }
        } else if (c->guest_fin) {
            need_ack = 1; /* duplicate FIN: re-ACK */
        }
    }

    /* 4. Try sending queued host -> guest data (piggybacking ACK) or send bare ACK */
    uint32_t nxt_before = c->host_nxt;
    tcp_flush_rx_locked(nat, c, now_ms);
    if (need_ack && c->host_nxt == nxt_before) {
        (void)send_tcp(nat, c->guest_mac, c->dst_ip, c->dst_port, c->src_ip, c->src_port,
                       c->host_nxt, c->guest_seq, 0x10, tcp_advert_win(c), NULL, 0);
    }

    pthread_mutex_unlock(&nat->mu);
    if (wake_needed) wake_io(nat);
}

static void on_guest_tx(void *opaque, const uint8_t *frame, uint32_t len) {
    SvmNetNat *nat = opaque;
    if (len < 14) return;
    uint16_t etype = rd16(frame + 12);
    if (etype == 0x0806) {
        handle_arp(nat, frame, len);
        return;
    }
    if (etype != 0x0800 || len < 34) return;

    const uint8_t *ip = frame + 14;
    if ((ip[0] >> 4) != 4) return;
    size_t ihl = (size_t)((ip[0] & 0x0f) * 4);
    uint16_t tot = rd16(ip + 2);
    if (ihl < 20 || tot < ihl || 14u + tot > len) return;

    /* Drop fragmented IPv4 packets (MF flag or non-zero fragment offset). */
    if ((rd16(ip + 6) & 0x3fffu) != 0) return;

    uint8_t proto = ip[9];
    uint32_t src_ip = rd32(ip + 12);
    uint32_t dst_ip = rd32(ip + 16);
    const uint8_t *l4 = ip + ihl;
    size_t l4len = tot - ihl;

    if (proto == 1) handle_icmp(nat, frame + 6, src_ip, dst_ip, l4, l4len);
    else if (proto == 17) handle_udp(nat, frame + 6, src_ip, dst_ip, l4, l4len);
    else if (proto == 6) handle_tcp(nat, frame + 6, src_ip, dst_ip, l4, l4len);
}

/* ---- Background Host Socket Poller ---- */

static void nat_housekeeping_locked(SvmNetNat *nat, uint64_t now_ms) {
    for (int i = 0; i < NAT_MAX_TCP; i++) {
        TcpConn *c = &nat->tcp[i];
        if (c->state == TCP_FREE) continue;

        /* Flush any buffered host -> guest segments if RX ring now has room. */
        tcp_flush_rx_locked(nat, c, now_ms);

        /* Retransmit / Zero-Window Probe timers */
        if (c->rto_armed && now_ms >= c->rto_deadline_ms) {
            if (c->guest_win == 0 && !c->syn_unacked && c->snd_len > 0) {
                /* RFC 1122 §4.2.2.17: ZWP must not abort a paused receiver; rely on idle timeout. */
                tcp_retransmit_locked(nat, c, now_ms, 1);
                c->rto_ms = c->rto_ms < NAT_TCP_RTO_MAX_MS ? c->rto_ms * 2u : NAT_TCP_RTO_MAX_MS;
                c->rto_deadline_ms = now_ms + (c->rto_ms < NAT_TCP_ZWP_MS ? NAT_TCP_ZWP_MS : c->rto_ms);
            } else if (++c->rto_retries > NAT_TCP_MAX_RETRIES) {
                uint8_t mac[6];
                memcpy(mac, c->guest_mac, 6);
                uint32_t sip = c->src_ip, dip = c->dst_ip, hseq = c->host_nxt, gseq = c->guest_seq;
                uint16_t sp = c->src_port, dp = c->dst_port;
                tcp_close_locked(c);
                (void)send_tcp(nat, mac, dip, dp, sip, sp, hseq, gseq, 0x14, 0, NULL, 0);
                continue;
            } else {
                tcp_retransmit_locked(nat, c, now_ms, 1);
                c->rto_ms = c->rto_ms < NAT_TCP_RTO_MAX_MS ? c->rto_ms * 2u : NAT_TCP_RTO_MAX_MS;
                c->rto_deadline_ms = now_ms + c->rto_ms;
            }
        }

        /* Idle & handshake timeout reclamation */
        uint64_t age = now_ms > c->last_active_ms ? (now_ms - c->last_active_ms) : 0;
        if (c->state == TCP_CONNECTING && age > NAT_TCP_CONNECT_MS) {
            uint8_t mac[6];
            memcpy(mac, c->guest_mac, 6);
            uint32_t sip = c->src_ip, dip = c->dst_ip, gseq = c->guest_seq;
            uint16_t sp = c->src_port, dp = c->dst_port;
            tcp_close_locked(c);
            (void)send_tcp(nat, mac, dip, dp, sip, sp, 0, gseq, 0x14, 0, NULL, 0);
        } else if ((c->state == TCP_CLOSING || (c->state == TCP_FIN_WAIT && c->fin_acked && c->snd_len == 0)) &&
                   age > NAT_TCP_CLOSING_MS) {
            tcp_close_locked(c);
        } else if (age > NAT_TCP_IDLE_MS) {
            tcp_close_locked(c);
        }
    }

    for (int i = 0; i < NAT_MAX_UDP; i++) {
        UdpConn *u = &nat->udp[i];
        if (!u->used) continue;
        uint64_t uage = now_ms > u->last_active_ms ? (now_ms - u->last_active_ms) : 0;
        if (uage > NAT_UDP_IDLE_MS) {
            if (u->fd >= 0) close(u->fd);
            u->fd = -1;
            u->used = 0;
        }
    }
}

static void *nat_io_main(void *arg) {
    SvmNetNat *nat = arg;
    struct pollfd pfds[1 + NAT_MAX_TCP + NAT_MAX_UDP];
    int pkind[1 + NAT_MAX_TCP + NAT_MAX_UDP]; /* 0=wake, 1=tcp, 2=udp */
    int pidx[1 + NAT_MAX_TCP + NAT_MAX_UDP];

    while (!atomic_load_explicit(&nat->stopping, memory_order_acquire)) {
        int nfds = 0;
        pfds[nfds].fd = nat->wake_pipe[0];
        pfds[nfds].events = POLLIN;
        pkind[nfds] = 0;
        pidx[nfds] = 0;
        nfds++;

        pthread_mutex_lock(&nat->mu);
        uint64_t now_ms = now_monotonic_ms();
        nat_housekeeping_locked(nat, now_ms);

        for (int i = 0; i < NAT_MAX_TCP; i++) {
            TcpConn *c = &nat->tcp[i];
            if (c->state == TCP_FREE || c->fd < 0) continue;
            short ev = 0;
            if (c->state == TCP_CONNECTING) {
                ev = POLLOUT;
            } else {
                if ((c->state == TCP_ESTABLISHED || c->state == TCP_CLOSE_WAIT) &&
                    !c->host_eof && c->snd_len < NAT_TCP_SND_BUF) {
                    ev |= POLLIN;
                }
                if (c->tx_len > 0) {
                    ev |= POLLOUT;
                }
            }
            if (ev) {
                pfds[nfds].fd = c->fd;
                pfds[nfds].events = ev;
                pkind[nfds] = 1;
                pidx[nfds] = i;
                nfds++;
            }
        }
        for (int i = 0; i < NAT_MAX_UDP; i++) {
            UdpConn *u = &nat->udp[i];
            if (!u->used || u->fd < 0) continue;
            pfds[nfds].fd = u->fd;
            pfds[nfds].events = POLLIN;
            pkind[nfds] = 2;
            pidx[nfds] = i;
            nfds++;
        }
        pthread_mutex_unlock(&nat->mu);

        int prc = poll(pfds, (nfds_t)nfds, 25);
        if (prc <= 0) continue;

        now_ms = now_monotonic_ms();
        for (int k = 0; k < nfds; k++) {
            short rev = pfds[k].revents;
            if (!rev) continue;

            if (pkind[k] == 0) {
                uint8_t drain[64];
                while (read(nat->wake_pipe[0], drain, sizeof(drain)) > 0) {}
                continue;
            }

            if (pkind[k] == 2) {
                uint8_t buf[1472];
                for (int burst = 0; burst < 16; burst++) {
                    if (rx_ring_free_slots(nat) == 0) break;
                    pthread_mutex_lock(&nat->mu);
                    UdpConn *u = &nat->udp[pidx[k]];
                    if (!u->used || u->fd != pfds[k].fd) {
                        pthread_mutex_unlock(&nat->mu);
                        break;
                    }
                    ssize_t n = recv(u->fd, buf, sizeof(buf), 0);
                    if (n <= 0) {
                        pthread_mutex_unlock(&nat->mu);
                        break;
                    }
                    uint32_t sip = u->src_ip, dip = u->dst_ip;
                    uint16_t sp = u->src_port, dp = u->dst_port;
                    uint8_t mac[6];
                    memcpy(mac, u->guest_mac, 6);
                    u->last_active_ms = now_ms;
                    pthread_mutex_unlock(&nat->mu);
                    (void)send_udp(nat, mac, dip, dp, sip, sp, buf, (size_t)n);
                }
                continue;
            }

            if (pkind[k] == 1) {
                pthread_mutex_lock(&nat->mu);
                TcpConn *c = &nat->tcp[pidx[k]];
                if (c->state == TCP_FREE || c->fd != pfds[k].fd) {
                    pthread_mutex_unlock(&nat->mu);
                    continue;
                }

                if (c->state == TCP_CONNECTING) {
                    int so_err = 0;
                    socklen_t slen = sizeof(so_err);
                    if (getsockopt(c->fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) != 0) so_err = errno;
                    if (so_err != 0) {
                        uint8_t mac[6];
                        memcpy(mac, c->guest_mac, 6);
                        uint32_t sip = c->src_ip, dip = c->dst_ip, gseq = c->guest_seq;
                        uint16_t sp = c->src_port, dp = c->dst_port;
                        tcp_close_locked(c);
                        pthread_mutex_unlock(&nat->mu);
                        (void)send_tcp(nat, mac, dip, dp, sip, sp, 0, gseq, 0x14, 0, NULL, 0);
                    } else {
                        c->state = TCP_SYN_RCVD;
                        c->syn_unacked = 1;
                        uint32_t isn = c->host_una;
                        c->host_nxt = isn + 1u;
                        c->rto_armed = 1;
                        c->rto_deadline_ms = now_ms + c->rto_ms;
                        c->last_active_ms = now_ms;
                        (void)send_tcp(nat, c->guest_mac, c->dst_ip, c->dst_port, c->src_ip, c->src_port,
                                       isn, c->guest_seq, 0x12, tcp_advert_win(c), NULL, 0);
                        pthread_mutex_unlock(&nat->mu);
                    }
                    continue;
                }

                /* Flush pending guest -> host TX buffer when host socket becomes writable */
                if ((rev & POLLOUT) && c->tx_len > 0) {
                    uint16_t old_win = tcp_advert_win(c);
                    int frc = tcp_flush_tx_locked(c);
                    if (frc < 0) {
                        uint8_t mac[6];
                        memcpy(mac, c->guest_mac, 6);
                        uint32_t sip = c->src_ip, dip = c->dst_ip, hseq = c->host_nxt, gseq = c->guest_seq;
                        uint16_t sp = c->src_port, dp = c->dst_port;
                        tcp_close_locked(c);
                        pthread_mutex_unlock(&nat->mu);
                        (void)send_tcp(nat, mac, dip, dp, sip, sp, hseq, gseq, 0x14, 0, NULL, 0);
                        continue;
                    }
                    uint16_t new_win = tcp_advert_win(c);
                    if ((old_win == 0 && new_win >= NAT_TCP_MSS) ||
                        (old_win < NAT_TCP_MSS && new_win >= NAT_TCP_MSS * 2)) {
                        (void)send_tcp(nat, c->guest_mac, c->dst_ip, c->dst_port, c->src_ip, c->src_port,
                                       c->host_nxt, c->guest_seq, 0x10, new_win, NULL, 0);
                    }
                    c->last_active_ms = now_ms;
                }

                /* Read from host socket into retransmit-capable snd_buf */
                if ((rev & (POLLIN | POLLHUP | POLLERR)) &&
                    (c->state == TCP_ESTABLISHED || c->state == TCP_CLOSE_WAIT) &&
                    !c->host_eof) {
                    int reset_conn = 0;
                    while (c->snd_len < NAT_TCP_SND_BUF) {
                        uint32_t space = NAT_TCP_SND_BUF - c->snd_len;
                        uint8_t rbuf[8192];
                        size_t want = space < sizeof(rbuf) ? space : sizeof(rbuf);
                        ssize_t n = recv(c->fd, rbuf, want, 0);
                        if (n > 0) {
                            ring_write(c->snd_buf, NAT_TCP_SND_MASK, c->snd_head, &c->snd_len,
                                       rbuf, (uint32_t)n);
                            c->last_active_ms = now_ms;
                        } else if (n == 0) {
                            c->host_eof = 1;
                            c->last_active_ms = now_ms;
                            break;
                        } else if (errno == EINTR) {
                            continue;
                        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                            break;
                        } else {
                            reset_conn = 1;
                            break;
                        }
                    }

                    if (reset_conn) {
                        uint8_t mac[6];
                        memcpy(mac, c->guest_mac, 6);
                        uint32_t sip = c->src_ip, dip = c->dst_ip, hseq = c->host_nxt, gseq = c->guest_seq;
                        uint16_t sp = c->src_port, dp = c->dst_port;
                        tcp_close_locked(c);
                        pthread_mutex_unlock(&nat->mu);
                        (void)send_tcp(nat, mac, dip, dp, sip, sp, hseq, gseq, 0x14, 0, NULL, 0);
                        continue;
                    }

                    tcp_flush_rx_locked(nat, c, now_ms);
                }

                pthread_mutex_unlock(&nat->mu);
            }
        }
    }
    return NULL;
}

/* ---- Public lifecycle & RX delivery ---- */

SvmNetNat *svm_net_nat_create(HvMachine *m, HvVirtioNet *nic) {
    if (!nic) return NULL;
    SvmNetNat *nat = calloc(1, sizeof(*nat));
    if (!nat) return NULL;
    nat->m = m;
    nat->nic = nic;
    const char *allow_lo = getenv("SVM_NAT_ALLOW_LOOPBACK");
    nat->allow_loopback = (allow_lo && strcmp(allow_lo, "1") == 0) ? 1 : 0;
    nat->wake_pipe[0] = -1;
    nat->wake_pipe[1] = -1;
    atomic_init(&nat->ip_id, 0);
    atomic_init(&nat->stopping, 0);

    pthread_mutex_init(&nat->mu, NULL);
    pthread_mutex_init(&nat->rx_mu, NULL);
    pthread_mutex_init(&nat->dns_mu, NULL);
    pthread_cond_init(&nat->dns_cv, NULL);

    for (int i = 0; i < NAT_MAX_TCP; i++) nat->tcp[i].fd = -1;
    for (int i = 0; i < NAT_MAX_UDP; i++) nat->udp[i].fd = -1;

    if (pipe(nat->wake_pipe) == 0) {
        set_nonblock(nat->wake_pipe[0]);
        set_nonblock(nat->wake_pipe[1]);
    }

    nic->transmit = on_guest_tx;
    nic->rx_ready = svm_net_nat_deliver;
    nic->opaque = nat;

    for (int i = 0; i < NAT_DNS_WORKERS; i++) {
        if (pthread_create(&nat->dns_threads[i], NULL, dns_worker_main, nat) == 0) {
            nat->dns_started++;
        } else {
            break;
        }
    }

    if (pthread_create(&nat->io_thread, NULL, nat_io_main, nat) == 0) {
        nat->io_started = 1;
    }
    return nat;
}

void svm_net_nat_deliver(void *opaque) {
    SvmNetNat *nat = opaque;
    if (!nat || !nat->nic) return;

    int delivered = 0;
    int rx_blocked = 0;
    int more_pending = 0;

    for (int budget = 0; budget < 64; budget++) {
        uint8_t frame[NAT_MAX_FRAME];
        uint16_t len = 0;
        pthread_mutex_lock(&nat->rx_mu);
        if (nat->rx_head == nat->rx_tail) {
            pthread_mutex_unlock(&nat->rx_mu);
            break;
        }
        len = nat->rx_ring[nat->rx_head].len;
        memcpy(frame, nat->rx_ring[nat->rx_head].data, len);
        pthread_mutex_unlock(&nat->rx_mu);

        if (!hv_virtio_net_receive(nat->nic, frame, len)) {
            rx_blocked = 1;
            break;
        }

        pthread_mutex_lock(&nat->rx_mu);
        nat->rx_head = (nat->rx_head + 1u) % NAT_RX_RING;
        more_pending = (nat->rx_head != nat->rx_tail);
        pthread_mutex_unlock(&nat->rx_mu);
        delivered++;
    }

    if (delivered > 0) {
        wake_io(nat);
        if (more_pending && !rx_blocked && nat->m) {
            hv_machine_wake(nat->m);
        }
    }
}

void svm_net_nat_destroy(SvmNetNat *nat) {
    if (!nat) return;
    if (nat->nic && nat->nic->opaque == nat) {
        nat->nic->transmit = NULL;
        nat->nic->rx_ready = NULL;
        nat->nic->opaque = NULL;
    }

    atomic_store_explicit(&nat->stopping, 1, memory_order_release);
    wake_io(nat);

    pthread_mutex_lock(&nat->dns_mu);
    pthread_cond_broadcast(&nat->dns_cv);
    pthread_mutex_unlock(&nat->dns_mu);

    if (nat->io_started) pthread_join(nat->io_thread, NULL);
    for (int i = 0; i < nat->dns_started; i++) {
        pthread_join(nat->dns_threads[i], NULL);
    }

    for (int i = 0; i < NAT_MAX_TCP; i++) {
        if (nat->tcp[i].state != TCP_FREE || nat->tcp[i].fd >= 0 ||
            nat->tcp[i].snd_buf || nat->tcp[i].tx_buf) {
            tcp_close_locked(&nat->tcp[i]);
        }
    }
    for (int i = 0; i < NAT_MAX_UDP; i++) {
        if (nat->udp[i].fd >= 0) close(nat->udp[i].fd);
    }
    if (nat->wake_pipe[0] >= 0) close(nat->wake_pipe[0]);
    if (nat->wake_pipe[1] >= 0) close(nat->wake_pipe[1]);

    pthread_cond_destroy(&nat->dns_cv);
    pthread_mutex_destroy(&nat->dns_mu);
    pthread_mutex_destroy(&nat->mu);
    pthread_mutex_destroy(&nat->rx_mu);
    free(nat);
}
