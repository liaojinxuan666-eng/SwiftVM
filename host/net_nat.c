#include "net_nat.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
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
#define GUEST_IP_HOST   0x0a00020fu /* 10.0.2.15 */
#define GW_IP_HOST      0x0a000202u /* 10.0.2.2  */
#define DNS_IP_HOST     0x0a000203u /* 10.0.2.3  */
#define MASK_HOST       0xffffff00u /* 255.255.255.0 */
#define UPSTREAM_DNS    0x08080808u /* 8.8.8.8 */

#define NAT_MAX_TCP     64
#define NAT_MAX_UDP     32
#define NAT_RX_RING     256
#define NAT_MAX_FRAME   1600
#define NAT_TCP_MSS     1440

static const uint8_t GW_MAC[6] = {0x52, 0x54, 0x00, 0x12, 0x34, 0x02};

enum {
    TCP_FREE = 0,
    TCP_CONNECTING = 1,
    TCP_ESTABLISHED = 2,
    TCP_FIN_SENT = 3,
};

typedef struct {
    int state;
    int fd;
    uint32_t dst_ip;       /* host byte order */
    uint16_t src_port;     /* guest port, host byte order */
    uint16_t dst_port;     /* remote port, host byte order */
    uint32_t guest_seq;    /* next expected seq from guest */
    uint32_t host_seq;     /* next seq we will send */
    uint32_t host_acked;   /* highest ack received from guest */
    uint32_t guest_win;    /* guest advertised window */
    uint8_t guest_mac[6];
    time_t last_active;
} TcpConn;

typedef struct {
    int used;
    int fd;
    uint32_t dst_ip;       /* original destination IP (e.g. 10.0.2.3) */
    uint32_t real_ip;      /* actual upstream IP */
    uint16_t src_port;
    uint16_t dst_port;
    uint8_t guest_mac[6];
    time_t last_active;
} UdpConn;

typedef struct {
    uint16_t len;
    uint8_t data[NAT_MAX_FRAME];
} RxFrame;

struct SvmNetNat {
    HvMachine *m;
    HvVirtioNet *nic;
    uint8_t guest_mac[6];

    pthread_mutex_t mu;
    TcpConn tcp[NAT_MAX_TCP];
    UdpConn udp[NAT_MAX_UDP];
    uint16_t ip_id;

    pthread_mutex_t rx_mu;
    RxFrame rx_ring[NAT_RX_RING];
    uint32_t rx_head, rx_tail;

    int wake_pipe[2];
    pthread_t io_thread;
    int io_started;
    _Atomic int stopping;
};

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
        (void)write(nat->wake_pipe[1], &b, 1);
    }
}

static void rx_enqueue(SvmNetNat *nat, const uint8_t *frame, size_t len) {
    if (len < 14 || len > NAT_MAX_FRAME) return;
    pthread_mutex_lock(&nat->rx_mu);
    uint32_t next = (nat->rx_tail + 1) % NAT_RX_RING;
    if (next != nat->rx_head) {
        nat->rx_ring[nat->rx_tail].len = (uint16_t)len;
        memcpy(nat->rx_ring[nat->rx_tail].data, frame, len);
        nat->rx_tail = next;
    }
    pthread_mutex_unlock(&nat->rx_mu);
    if (nat->m) hv_machine_wake(nat->m);
}

static void send_ipv4(SvmNetNat *nat, const uint8_t dst_mac[6], uint32_t src_ip, uint32_t dst_ip,
                      uint8_t proto, const uint8_t *payload, size_t plen) {
    if (14 + 20 + plen > NAT_MAX_FRAME) return;
    uint8_t f[NAT_MAX_FRAME];
    memcpy(f + 0, dst_mac, 6);
    memcpy(f + 6, GW_MAC, 6);
    wr16(f + 12, 0x0800);

    uint8_t *ip = f + 14;
    ip[0] = 0x45;
    ip[1] = 0;
    wr16(ip + 2, (uint16_t)(20 + plen));
    wr16(ip + 4, ++nat->ip_id);
    wr16(ip + 6, 0x4000); /* DF */
    ip[8] = 64;
    ip[9] = proto;
    wr16(ip + 10, 0);
    wr32(ip + 12, src_ip);
    wr32(ip + 16, dst_ip);
    wr16(ip + 10, ip_checksum(ip, 20));
    memcpy(ip + 20, payload, plen);
    rx_enqueue(nat, f, 14 + 20 + plen);
}

static void send_udp(SvmNetNat *nat, const uint8_t dst_mac[6], uint32_t src_ip, uint16_t src_port,
                     uint32_t dst_ip, uint16_t dst_port, const uint8_t *data, size_t dlen) {
    if (8 + dlen > NAT_MAX_FRAME - 34) return;
    uint8_t seg[NAT_MAX_FRAME];
    wr16(seg + 0, src_port);
    wr16(seg + 2, dst_port);
    wr16(seg + 4, (uint16_t)(8 + dlen));
    wr16(seg + 6, 0);
    if (dlen) memcpy(seg + 8, data, dlen);
    uint16_t cs = l4_checksum(src_ip, dst_ip, 17, seg, 8 + dlen);
    wr16(seg + 6, cs ? cs : 0xffffu);
    send_ipv4(nat, dst_mac, src_ip, dst_ip, 17, seg, 8 + dlen);
}

static void send_tcp(SvmNetNat *nat, const uint8_t dst_mac[6], uint32_t src_ip, uint16_t src_port,
                     uint32_t dst_ip, uint16_t dst_port, uint32_t seq, uint32_t ack,
                     uint8_t flags, uint16_t win, const uint8_t *data, size_t dlen) {
    int syn = (flags & 0x02) != 0;
    size_t hlen = syn ? 24 : 20;
    if (hlen + dlen > NAT_MAX_FRAME - 34) return;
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
        seg[20] = 2; seg[21] = 4; wr16(seg + 22, NAT_TCP_MSS); /* MSS option */
    }
    if (dlen) memcpy(seg + hlen, data, dlen);
    wr16(seg + 16, l4_checksum(src_ip, dst_ip, 6, seg, hlen + dlen));
    send_ipv4(nat, dst_mac, src_ip, dst_ip, 6, seg, hlen + dlen);
}

/* ---- ARP ---- */
static void handle_arp(SvmNetNat *nat, const uint8_t *f, size_t len) {
    if (len < 42) return;
    const uint8_t *arp = f + 14;
    if (rd16(arp + 0) != 1 || rd16(arp + 2) != 0x0800 || rd16(arp + 6) != 1) return;
    uint32_t tpa = rd32(arp + 24);
    if (tpa == GUEST_IP_HOST) return;

    uint8_t rep[42];
    memcpy(rep + 0, arp + 8, 6); /* dst = sender MAC */
    memcpy(rep + 6, GW_MAC, 6);
    wr16(rep + 12, 0x0806);
    wr16(rep + 14, 1);
    wr16(rep + 16, 0x0800);
    rep[18] = 6; rep[19] = 4;
    wr16(rep + 20, 2); /* reply */
    memcpy(rep + 22, GW_MAC, 6);
    wr32(rep + 28, tpa);
    memcpy(rep + 32, arp + 8, 6);
    memcpy(rep + 38, arp + 14, 4);
    rx_enqueue(nat, rep, sizeof(rep));
}

/* ---- DHCP (minimal server: 10.0.2.15 /24, gw 10.0.2.2, dns 10.0.2.3) ---- */
static void handle_dhcp(SvmNetNat *nat, const uint8_t *src_mac, const uint8_t *udp, size_t ulen) {
    if (ulen < 240) return;
    if (udp[0] != 1) return; /* BOOTREQUEST */
    if (rd32(udp + 236) != 0x63825363u) return; /* magic cookie */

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
    if (msg_type != 1 && msg_type != 3) return; /* DISCOVER or REQUEST */

    uint8_t rep[300];
    memset(rep, 0, sizeof(rep));
    rep[0] = 2; /* BOOTREPLY */
    rep[1] = 1; rep[2] = 6;
    memcpy(rep + 4, udp + 4, 4);   /* xid */
    wr32(rep + 16, GUEST_IP_HOST); /* yiaddr */
    wr32(rep + 20, GW_IP_HOST);    /* siaddr */
    memcpy(rep + 28, udp + 28, 16); /* chaddr */
    wr32(rep + 236, 0x63825363u);

    size_t o = 240;
    rep[o++] = 53; rep[o++] = 1; rep[o++] = (msg_type == 1) ? 2 : 5; /* OFFER / ACK */
    rep[o++] = 54; rep[o++] = 4; wr32(rep + o, GW_IP_HOST); o += 4;
    rep[o++] = 51; rep[o++] = 4; wr32(rep + o, 86400); o += 4;
    rep[o++] = 1;  rep[o++] = 4; wr32(rep + o, MASK_HOST); o += 4;
    rep[o++] = 3;  rep[o++] = 4; wr32(rep + o, GW_IP_HOST); o += 4;
    rep[o++] = 6;  rep[o++] = 4; wr32(rep + o, DNS_IP_HOST); o += 4;
    rep[o++] = 255;

    static const uint8_t bcast[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    send_udp(nat, (msg_type == 1) ? bcast : src_mac, GW_IP_HOST, 67,
             (msg_type == 1) ? 0xffffffffu : GUEST_IP_HOST, 68, rep, o);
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
    send_ipv4(nat, src_mac, dst_ip, src_ip, 1, rep, len);
}

/* ---- UDP NAT (including DNS 10.0.2.3:53 -> 8.8.8.8:53) ---- */
static void handle_udp(SvmNetNat *nat, const uint8_t *src_mac, uint32_t dst_ip,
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

    uint32_t target_ip = (dst_ip == DNS_IP_HOST || dst_ip == GW_IP_HOST) ? UPSTREAM_DNS : dst_ip;

    pthread_mutex_lock(&nat->mu);
    UdpConn *c = NULL;
    time_t now = time(NULL);
    for (int i = 0; i < NAT_MAX_UDP; i++) {
        if (nat->udp[i].used && nat->udp[i].src_port == sport &&
            nat->udp[i].dst_ip == dst_ip && nat->udp[i].dst_port == dport) {
            c = &nat->udp[i];
            break;
        }
    }
    if (!c) {
        int slot = -1;
        time_t oldest = now + 1;
        for (int i = 0; i < NAT_MAX_UDP; i++) {
            if (!nat->udp[i].used) { slot = i; break; }
            if (nat->udp[i].last_active < oldest) { oldest = nat->udp[i].last_active; slot = i; }
        }
        if (slot >= 0) {
            c = &nat->udp[slot];
            if (c->used && c->fd >= 0) close(c->fd);
            int fd = socket(AF_INET, SOCK_DGRAM, 0);
            if (fd >= 0) {
                set_nonblock(fd);
                c->used = 1;
                c->fd = fd;
                c->dst_ip = dst_ip;
                c->real_ip = target_ip;
                c->src_port = sport;
                c->dst_port = dport;
                memcpy(c->guest_mac, src_mac, 6);
            } else {
                c->used = 0;
                c = NULL;
            }
        }
    }
    if (c) {
        c->last_active = now;
        struct sockaddr_in sa;
        memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_addr.s_addr = htonl(c->real_ip);
        sa.sin_port = htons(c->dst_port);
        (void)sendto(c->fd, data, dlen, 0, (struct sockaddr *)&sa, sizeof(sa));
    }
    pthread_mutex_unlock(&nat->mu);
    wake_io(nat);
}

/* ---- TCP NAT ---- */
static void tcp_close_locked(TcpConn *c) {
    if (c->fd >= 0) close(c->fd);
    c->fd = -1;
    c->state = TCP_FREE;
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

    pthread_mutex_lock(&nat->mu);
    time_t now = time(NULL);
    TcpConn *c = NULL;
    for (int i = 0; i < NAT_MAX_TCP; i++) {
        if (nat->tcp[i].state != TCP_FREE && nat->tcp[i].src_port == sport &&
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
        if (c) tcp_close_locked(c);
        int slot = -1;
        time_t oldest = now + 1;
        for (int i = 0; i < NAT_MAX_TCP; i++) {
            if (nat->tcp[i].state == TCP_FREE) { slot = i; break; }
            if (nat->tcp[i].last_active < oldest) { oldest = nat->tcp[i].last_active; slot = i; }
        }
        if (slot < 0) {
            pthread_mutex_unlock(&nat->mu);
            return;
        }
        c = &nat->tcp[slot];
        if (c->state != TCP_FREE) tcp_close_locked(c);

        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) {
            pthread_mutex_unlock(&nat->mu);
            send_tcp(nat, src_mac, dst_ip, dport, src_ip, sport, 0, seq + 1, 0x14, 0, NULL, 0);
            return;
        }
        set_nonblock(fd);
        int one = 1;
        (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

        struct sockaddr_in sa;
        memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_addr.s_addr = htonl(dst_ip);
        sa.sin_port = htons(dport);

        int rc = connect(fd, (struct sockaddr *)&sa, sizeof(sa));
        if (rc < 0 && errno != EINPROGRESS) {
            close(fd);
            pthread_mutex_unlock(&nat->mu);
            send_tcp(nat, src_mac, dst_ip, dport, src_ip, sport, 0, seq + 1, 0x14, 0, NULL, 0);
            return;
        }

        c->fd = fd;
        c->dst_ip = dst_ip;
        c->src_port = sport;
        c->dst_port = dport;
        c->guest_seq = seq + 1;
        c->host_seq = 0x10000000u + (uint32_t)(now & 0xffffu) * 1024u + (uint32_t)slot * 65536u;
        c->host_acked = c->host_seq;
        c->guest_win = win ? win : 16384;
        memcpy(c->guest_mac, src_mac, 6);
        c->last_active = now;

        if (rc == 0) {
            c->state = TCP_ESTABLISHED;
            uint32_t syn_seq = c->host_seq++;
            uint32_t gseq = c->guest_seq;
            pthread_mutex_unlock(&nat->mu);
            send_tcp(nat, src_mac, dst_ip, dport, src_ip, sport, syn_seq, gseq, 0x12, 65535, NULL, 0);
        } else {
            c->state = TCP_CONNECTING;
            pthread_mutex_unlock(&nat->mu);
        }
        wake_io(nat);
        return;
    }

    if (!c) {
        pthread_mutex_unlock(&nat->mu);
        if (!(flags & 0x04))
            send_tcp(nat, src_mac, dst_ip, dport, src_ip, sport, ack, seq + (uint32_t)dlen, 0x04, 0, NULL, 0);
        return;
    }

    c->last_active = now;
    if (flags & 0x10) { /* ACK */
        if ((int32_t)(ack - c->host_acked) > 0) c->host_acked = ack;
        c->guest_win = win;
    }

    if (dlen > 0 && c->state == TCP_ESTABLISHED) {
        if (seq == c->guest_seq) {
            ssize_t w = send(c->fd, data, dlen, 0);
            if (w > 0) c->guest_seq += (uint32_t)w;
        }
        uint32_t hseq = c->host_seq, gseq = c->guest_seq;
        pthread_mutex_unlock(&nat->mu);
        send_tcp(nat, src_mac, dst_ip, dport, src_ip, sport, hseq, gseq, 0x10, 65535, NULL, 0);
        wake_io(nat);
        return;
    }

    if (flags & 0x01) { /* FIN */
        c->guest_seq = seq + (uint32_t)dlen + 1;
        uint32_t hseq = c->host_seq, gseq = c->guest_seq;
        int send_fin = (c->state != TCP_FIN_SENT);
        if (send_fin) c->host_seq++;
        tcp_close_locked(c);
        pthread_mutex_unlock(&nat->mu);
        send_tcp(nat, src_mac, dst_ip, dport, src_ip, sport, hseq, gseq, send_fin ? 0x11 : 0x10, 65535, NULL, 0);
        return;
    }

    pthread_mutex_unlock(&nat->mu);
    wake_io(nat);
}

static void on_guest_tx(void *opaque, const uint8_t *frame, uint32_t len) {
    SvmNetNat *nat = opaque;
    if (len < 14) return;
    memcpy(nat->guest_mac, frame + 6, 6);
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
    if (ihl < 20 || tot < ihl || 14 + tot > len) return;

    uint8_t proto = ip[9];
    uint32_t src_ip = rd32(ip + 12);
    uint32_t dst_ip = rd32(ip + 16);
    const uint8_t *l4 = ip + ihl;
    size_t l4len = tot - ihl;

    if (proto == 1) handle_icmp(nat, frame + 6, src_ip, dst_ip, l4, l4len);
    else if (proto == 17) handle_udp(nat, frame + 6, dst_ip, l4, l4len);
    else if (proto == 6) handle_tcp(nat, frame + 6, src_ip, dst_ip, l4, l4len);
}

/* ---- Background Host Socket Poller ---- */
static void *nat_io_main(void *arg) {
    SvmNetNat *nat = arg;
    struct pollfd pfds[1 + NAT_MAX_TCP + NAT_MAX_UDP];
    int pkind[1 + NAT_MAX_TCP + NAT_MAX_UDP]; /* 0=wake, 1=tcp, 2=udp */
    int pidx[1 + NAT_MAX_TCP + NAT_MAX_UDP];

    while (!atomic_load_explicit(&nat->stopping, memory_order_relaxed)) {
        int nfds = 0;
        pfds[nfds].fd = nat->wake_pipe[0];
        pfds[nfds].events = POLLIN;
        pkind[nfds] = 0; pidx[nfds] = 0;
        nfds++;

        pthread_mutex_lock(&nat->mu);
        for (int i = 0; i < NAT_MAX_TCP; i++) {
            TcpConn *c = &nat->tcp[i];
            if (c->state == TCP_FREE || c->fd < 0) continue;
            short ev = 0;
            if (c->state == TCP_CONNECTING) {
                ev = POLLOUT;
            } else if (c->state == TCP_ESTABLISHED) {
                uint32_t inflight = c->host_seq - c->host_acked;
                uint32_t limit = c->guest_win > 0 ? c->guest_win : 4096;
                if (limit > 32768) limit = 32768;
                if (inflight + NAT_TCP_MSS <= limit) ev = POLLIN;
            }
            if (ev) {
                pfds[nfds].fd = c->fd;
                pfds[nfds].events = ev;
                pkind[nfds] = 1; pidx[nfds] = i;
                nfds++;
            }
        }
        for (int i = 0; i < NAT_MAX_UDP; i++) {
            UdpConn *u = &nat->udp[i];
            if (!u->used || u->fd < 0) continue;
            pfds[nfds].fd = u->fd;
            pfds[nfds].events = POLLIN;
            pkind[nfds] = 2; pidx[nfds] = i;
            nfds++;
        }
        pthread_mutex_unlock(&nat->mu);

        int prc = poll(pfds, (nfds_t)nfds, 50);
        if (prc <= 0) continue;

        for (int k = 0; k < nfds; k++) {
            if (!pfds[k].revents) continue;
            if (pkind[k] == 0) {
                uint8_t drain[64];
                while (read(nat->wake_pipe[0], drain, sizeof(drain)) > 0) {}
                continue;
            }
            if (pkind[k] == 2) {
                uint8_t buf[1472];
                pthread_mutex_lock(&nat->mu);
                UdpConn *u = &nat->udp[pidx[k]];
                if (!u->used || u->fd != pfds[k].fd) {
                    pthread_mutex_unlock(&nat->mu);
                    continue;
                }
                ssize_t n = recv(u->fd, buf, sizeof(buf), 0);
                uint32_t dip = u->dst_ip;
                uint16_t sp = u->src_port, dp = u->dst_port;
                uint8_t mac[6];
                memcpy(mac, u->guest_mac, 6);
                u->last_active = time(NULL);
                pthread_mutex_unlock(&nat->mu);
                if (n > 0) send_udp(nat, mac, dip, dp, GUEST_IP_HOST, sp, buf, (size_t)n);
                continue;
            }
            if (pkind[k] == 1) {
                pthread_mutex_lock(&nat->mu);
                TcpConn *c = &nat->tcp[pidx[k]];
                if (c->state == TCP_FREE || c->fd != pfds[k].fd) {
                    pthread_mutex_unlock(&nat->mu);
                    continue;
                }
                uint32_t dip = c->dst_ip;
                uint16_t sp = c->src_port, dp = c->dst_port;
                uint8_t mac[6];
                memcpy(mac, c->guest_mac, 6);

                if (c->state == TCP_CONNECTING) {
                    int so_err = 0;
                    socklen_t slen = sizeof(so_err);
                    getsockopt(c->fd, SOL_SOCKET, SO_ERROR, &so_err, &slen);
                    if (so_err != 0) {
                        uint32_t gseq = c->guest_seq;
                        tcp_close_locked(c);
                        pthread_mutex_unlock(&nat->mu);
                        send_tcp(nat, mac, dip, dp, GUEST_IP_HOST, sp, 0, gseq, 0x14, 0, NULL, 0);
                    } else {
                        c->state = TCP_ESTABLISHED;
                        uint32_t syn_seq = c->host_seq++;
                        uint32_t gseq = c->guest_seq;
                        pthread_mutex_unlock(&nat->mu);
                        send_tcp(nat, mac, dip, dp, GUEST_IP_HOST, sp, syn_seq, gseq, 0x12, 65535, NULL, 0);
                    }
                    continue;
                }

                uint8_t buf[NAT_TCP_MSS];
                ssize_t n = recv(c->fd, buf, sizeof(buf), 0);
                if (n > 0) {
                    uint32_t seq = c->host_seq;
                    c->host_seq += (uint32_t)n;
                    uint32_t gseq = c->guest_seq;
                    c->last_active = time(NULL);
                    pthread_mutex_unlock(&nat->mu);
                    send_tcp(nat, mac, dip, dp, GUEST_IP_HOST, sp, seq, gseq, 0x18, 65535, buf, (size_t)n);
                } else if (n == 0) {
                    uint32_t seq = c->host_seq++;
                    uint32_t gseq = c->guest_seq;
                    c->state = TCP_FIN_SENT;
                    pthread_mutex_unlock(&nat->mu);
                    send_tcp(nat, mac, dip, dp, GUEST_IP_HOST, sp, seq, gseq, 0x11, 65535, NULL, 0);
                } else if (errno != EAGAIN && errno != EWOULDBLOCK) {
                    uint32_t seq = c->host_seq, gseq = c->guest_seq;
                    tcp_close_locked(c);
                    pthread_mutex_unlock(&nat->mu);
                    send_tcp(nat, mac, dip, dp, GUEST_IP_HOST, sp, seq, gseq, 0x14, 0, NULL, 0);
                } else {
                    pthread_mutex_unlock(&nat->mu);
                }
            }
        }
    }
    return NULL;
}

SvmNetNat *svm_net_nat_create(HvMachine *m, HvVirtioNet *nic) {
    if (!nic) return NULL;
    SvmNetNat *nat = calloc(1, sizeof(*nat));
    if (!nat) return NULL;
    nat->m = m;
    nat->nic = nic;
    nat->wake_pipe[0] = -1;
    nat->wake_pipe[1] = -1;
    pthread_mutex_init(&nat->mu, NULL);
    pthread_mutex_init(&nat->rx_mu, NULL);
    for (int i = 0; i < NAT_MAX_TCP; i++) nat->tcp[i].fd = -1;
    for (int i = 0; i < NAT_MAX_UDP; i++) nat->udp[i].fd = -1;

    if (pipe(nat->wake_pipe) == 0) {
        set_nonblock(nat->wake_pipe[0]);
        set_nonblock(nat->wake_pipe[1]);
    }

    nic->transmit = on_guest_tx;
    nic->opaque = nat;

    if (pthread_create(&nat->io_thread, NULL, nat_io_main, nat) == 0)
        nat->io_started = 1;
    return nat;
}

void svm_net_nat_deliver(void *opaque) {
    SvmNetNat *nat = opaque;
    if (!nat || !nat->nic) return;
    for (int budget = 0; budget < 32; budget++) {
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

        if (!hv_virtio_net_receive(nat->nic, frame, len)) break;

        pthread_mutex_lock(&nat->rx_mu);
        nat->rx_head = (nat->rx_head + 1) % NAT_RX_RING;
        pthread_mutex_unlock(&nat->rx_mu);
    }
}

void svm_net_nat_destroy(SvmNetNat *nat) {
    if (!nat) return;
    atomic_store_explicit(&nat->stopping, 1, memory_order_release);
    wake_io(nat);
    if (nat->io_started) pthread_join(nat->io_thread, NULL);
    for (int i = 0; i < NAT_MAX_TCP; i++)
        if (nat->tcp[i].fd >= 0) close(nat->tcp[i].fd);
    for (int i = 0; i < NAT_MAX_UDP; i++)
        if (nat->udp[i].fd >= 0) close(nat->udp[i].fd);
    if (nat->wake_pipe[0] >= 0) close(nat->wake_pipe[0]);
    if (nat->wake_pipe[1] >= 0) close(nat->wake_pipe[1]);
    pthread_mutex_destroy(&nat->mu);
    pthread_mutex_destroy(&nat->rx_mu);
    free(nat);
}
