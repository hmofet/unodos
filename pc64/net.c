/* ===========================================================================
 * UnoDOS/pc64 - compact TCP/IP stack (see net.h).
 * ======================================================================== */
#include "net.h"
#include "unoauto.h"     /* net.tx / net.rx tap points; compiles away in prod */
#include <string.h>

/* ---- static config: matches QEMU SLIRP (-netdev user) defaults ---------- */
static u8 MYIP[4] = {10, 0, 2, 15};
static u8 GW[4]   = {10, 0, 2, 2};
static u8 MASK[4] = {255, 255, 255, 0};
static u8 DNS[4]  = {10, 0, 2, 3};        /* resolver (SLIRP default; DHCP opt 6) */
static int g_dhcp_ack_len, g_dhcp_had_dns, g_dhcp_had_rtr;   /* last-ACK diagnostics */
int net_dhcp_ack_len(void)  { return g_dhcp_ack_len; }
int net_dhcp_had_dns(void)  { return g_dhcp_had_dns; }
int net_dhcp_had_rtr(void)  { return g_dhcp_had_rtr; }

/* last-net_dns_query diagnostics: queries sent, datagrams that reached our
 * port, txid rejects, negative (an=0) responses. Splits "no reply ever
 * arrived" (TX side / router policy) from "replies arrived but were
 * rejected/negative" (parse / cold-cache) on metal. */
static int g_dns_sent, g_dns_rx, g_dns_badid, g_dns_neg;
int net_dns_sent(void)  { return g_dns_sent; }
int net_dns_rx(void)    { return g_dns_rx; }
int net_dns_badid(void) { return g_dns_badid; }
int net_dns_neg(void)   { return g_dns_neg; }

static uno_nic_t *g_nic;
static u8 g_mac[6];
static u32 g_ticks;

/* ---- byte helpers ------------------------------------------------------- */
static u16 rd16(const u8 *p) { return (u16)((p[0] << 8) | p[1]); }
static u32 rd32(const u8 *p)
{ return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3]; }
static void wr16(u8 *p, u16 v) { p[0] = v >> 8; p[1] = v & 0xFF; }
static void wr32(u8 *p, u32 v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static int ip_eq(const u8 *a, const u8 *b)
{ return a[0]==b[0] && a[1]==b[1] && a[2]==b[2] && a[3]==b[3]; }

/* ones-complement internet checksum */
static u16 cksum(const u8 *p, int n, u32 seed)
{
    u32 s = seed;
    int i;
    for (i = 0; i + 1 < n; i += 2) s += (u32)((p[i] << 8) | p[i + 1]);
    if (i < n) s += (u32)(p[i] << 8);
    while (s >> 16) s = (s & 0xFFFF) + (s >> 16);
    return (u16)(~s & 0xFFFF);
}

/* ---- frame scratch ------------------------------------------------------ */
#define FRM 1600
static u8 g_tx[FRM];

/* Link-level frame counters. The AX88179 batch round failed at DHCP with the
 * link up, and the NETLOG had no way to say whether we ever TRANSMITTED or ever
 * RECEIVED anything - so "L2 TX/RX or the server" stayed a three-way guess.
 * These make it a one-line answer: tx>0 rx==0 => our RX path or the cable/server
 * is deaf; tx==0 => our TX path never fired; rx>0 but ip==0 => frames arrive but
 * DHCP replies aren't parsed. Reset each net_init. */
static u32 g_tx_frames, g_rx_frames, g_rx_arp, g_rx_ip;
static int g_link_mbps;               /* negotiated link speed, 0 = unknown */
/* The "net.tx" / "net.rx" tap points (unoauto.h): one fire per frame that
 * actually crossed the seam, payload `long *` = the frame length in bytes.
 * Deliberately here and not per-byte - a hook fn runs synchronously inside the
 * producer, so frame granularity is the contract. Both fires compile away
 * entirely in a production build (unoauto.h's no-op macro consumes its args). */
static int nic_tx(int flen)
{ int r; if (!g_nic || flen <= 0) return -1;
  r = g_nic->send(g_nic->ctx, g_tx, flen);
  if (r >= 0) { long ev = flen;         /* count sends that left the driver, not attempts */
                g_tx_frames++; unoauto_hook_fire("net.tx", &ev); }
  return r; }
u32 net_tx_frames(void) { return g_tx_frames; }
u32 net_rx_frames(void) { return g_rx_frames; }
u32 net_rx_arp(void)    { return g_rx_arp; }
u32 net_rx_ip(void)     { return g_rx_ip; }

/* Ethernet: dst[6] src[6] type[2] then payload. Returns total frame length. */
static int eth_build(const u8 dst[6], u16 type, int payload_len)
{
    memcpy(g_tx, dst, 6);
    memcpy(g_tx + 6, g_mac, 6);
    wr16(g_tx + 12, type);
    return 14 + payload_len;
}

/* ======================= ARP ============================================= */
#define ARP_N 8
static struct { u8 ip[4]; u8 mac[6]; int used; } arp_cache[ARP_N];

static void arp_put(const u8 ip[4], const u8 mac[6])
{
    int i, slot = -1;
    for (i = 0; i < ARP_N; i++) {
        if (arp_cache[i].used && ip_eq(arp_cache[i].ip, ip)) { slot = i; break; }
        if (slot < 0 && !arp_cache[i].used) slot = i;
    }
    if (slot < 0) slot = 0;
    memcpy(arp_cache[slot].ip, ip, 4);
    memcpy(arp_cache[slot].mac, mac, 6);
    arp_cache[slot].used = 1;
}
static int arp_get(const u8 ip[4], u8 mac[6])
{
    int i;
    for (i = 0; i < ARP_N; i++)
        if (arp_cache[i].used && ip_eq(arp_cache[i].ip, ip)) {
            memcpy(mac, arp_cache[i].mac, 6); return 1;
        }
    return 0;
}

static void arp_send(int op, const u8 tip[4], const u8 tmac[6])
{
    static const u8 bcast[6] = {0xFF,0xFF,0xFF,0xFF,0xFF,0xFF};
    u8 *a = g_tx + 14;
    int flen;
    wr16(a + 0, 1);            /* HW: ethernet */
    wr16(a + 2, 0x0800);       /* proto: IPv4  */
    a[4] = 6; a[5] = 4;
    wr16(a + 6, op);           /* 1 req, 2 reply */
    memcpy(a + 8, g_mac, 6); memcpy(a + 14, MYIP, 4);
    memcpy(a + 18, tmac, 6);  memcpy(a + 24, tip, 4);
    flen = eth_build(op == 1 ? bcast : tmac, 0x0806, 28);
    nic_tx(flen);
}

static void arp_request(const u8 ip[4])
{
    static const u8 zero[6] = {0,0,0,0,0,0};
    arp_send(1, ip, zero);
}

int net_arp_resolve(const u8 ip[4], u8 mac_out[6])
{
    const u8 *target = ip;
    /* off-link -> resolve the gateway instead */
    if (((ip[0]^MYIP[0])&MASK[0]) | ((ip[1]^MYIP[1])&MASK[1]) |
        ((ip[2]^MYIP[2])&MASK[2]) | ((ip[3]^MYIP[3])&MASK[3]))
        target = GW;
    if (arp_get(target, mac_out)) return 1;
    arp_request(target);
    return 0;
}

static void arp_recv(const u8 *a, int len)
{
    if (len < 28) return;
    if (rd16(a + 6) == 1 && ip_eq(a + 24, MYIP))       /* request for us */
        arp_send(2, a + 14, a + 8);
    if (rd16(a + 6) == 2)                                /* a reply */
        arp_put(a + 14, a + 8);
    else if (rd16(a + 6) == 1)
        arp_put(a + 14, a + 8);                          /* learn requester */
}

/* ======================= IPv4 ============================================ */
static u16 g_ipid = 1;

/* build an IPv4 packet into g_tx payload; returns frame length or -1 if the
   destination MAC isn't resolved yet (caller retries after net_poll) */
static int ip_build(const u8 dst[4], u8 proto, const u8 *payload, int plen)
{
    u8 mac[6];
    u8 *ip = g_tx + 14;
    int total = 20 + plen;
    if (!net_arp_resolve(dst, mac)) return -1;
    ip[0] = 0x45; ip[1] = 0;
    wr16(ip + 2, (u16)total);
    wr16(ip + 4, g_ipid++);
    wr16(ip + 6, 0);              /* no fragmentation */
    ip[8] = 64; ip[9] = proto;
    wr16(ip + 10, 0);
    memcpy(ip + 12, MYIP, 4);
    memcpy(ip + 16, dst, 4);
    wr16(ip + 10, cksum(ip, 20, 0));
    memcpy(ip + 20, payload, plen);
    return eth_build(mac, 0x0800, total);
}

/* pseudo-header checksum seed for TCP/UDP */
static u32 pseudo_seed(const u8 src[4], const u8 dst[4], u8 proto, int l4len)
{
    u32 s = 0;
    s += (src[0]<<8)|src[1]; s += (src[2]<<8)|src[3];
    s += (dst[0]<<8)|dst[1]; s += (dst[2]<<8)|dst[3];
    s += proto; s += l4len;
    return s;
}

/* ======================= ICMP =========================================== */
static int g_ping_sent, g_ping_got, g_ping_t0, g_ping_ms;
static u16 g_ping_seq;
static u8 g_ping_dst[4];               /* S-NET-08: COPY, not the caller's ptr -
                                          the post-ARP retry runs a poll later,
                                          by which point a caller's stack IP is
                                          long gone (dangling read) */
static int g_ping_dst_set;

void net_ping(const u8 ip[4])
{
    u8 icmp[8];
    int flen;
    g_ping_dst[0] = ip[0]; g_ping_dst[1] = ip[1];
    g_ping_dst[2] = ip[2]; g_ping_dst[3] = ip[3];
    g_ping_dst_set = 1;
    icmp[0] = 8; icmp[1] = 0;          /* echo request */
    wr16(icmp + 2, 0);
    wr16(icmp + 4, 0x4944);            /* id */
    wr16(icmp + 6, ++g_ping_seq);
    wr16(icmp + 2, cksum(icmp, 8, 0));
    flen = ip_build(ip, 1, icmp, 8);
    if (flen > 0) {
        nic_tx(flen);
        g_ping_sent = 1; g_ping_got = 0; g_ping_t0 = g_ticks;
    } else {
        g_ping_sent = 2;               /* pending ARP: retry in poll */
    }
}
int net_ping_replied(void) { return g_ping_got; }
int net_ping_ms(void) { return g_ping_ms; }

static void icmp_recv(const u8 *ip, const u8 *icmp, int len)
{
    if (len >= 8 && icmp[0] == 0 && rd16(icmp + 4) == 0x4944) {   /* echo reply */
        g_ping_got = 1;
        g_ping_ms = g_ticks - g_ping_t0;
    }
    if (len >= 8 && icmp[0] == 8) {              /* echo request -> reply */
        u8 reply[64];
        int n = len; if (n > 64) n = 64;
        memcpy(reply, icmp, n);
        reply[0] = 0; wr16(reply + 2, 0);
        wr16(reply + 2, cksum(reply, n, 0));
        { int flen = ip_build(ip + 12, 1, reply, n);   /* ip+12 = their src */
          if (flen > 0) nic_tx(flen); }
    }
}

/* ======================= UDP ============================================= */
#define UDP_QN 4
static struct {
    u16 port; int used;
    u8 data[512]; int len; u8 src[4]; u16 sport;
} udp_q[UDP_QN];

static void udp_bind(u16 port)
{
    int i;
    for (i = 0; i < UDP_QN; i++) if (udp_q[i].used && udp_q[i].port == port) return;
    for (i = 0; i < UDP_QN; i++) if (!udp_q[i].used) {
        udp_q[i].used = 1; udp_q[i].port = port; udp_q[i].len = 0; return;
    }
}

int net_udp_send(const u8 dst[4], u16 dport, u16 sport, const void *data, int len)
{
    u8 udp[8 + 512];
    int flen;
    u32 seed;
    if (len > 512) len = 512;
    udp_bind(sport);
    wr16(udp + 0, sport); wr16(udp + 2, dport);
    wr16(udp + 4, (u16)(8 + len)); wr16(udp + 6, 0);
    memcpy(udp + 8, data, len);
    seed = pseudo_seed(MYIP, dst, 17, 8 + len);
    { u16 c = cksum(udp, 8 + len, seed); wr16(udp + 6, c ? c : 0xFFFF); }
    flen = ip_build(dst, 17, udp, 8 + len);
    if (flen < 0) return -1;
    return nic_tx(flen);
}

/* Limited broadcast (255.255.255.255). ARP cannot resolve a broadcast IP, so
 * build the Ethernet + IP + UDP frame directly with a broadcast dst MAC - the
 * same technique the DHCP path uses. Source is MYIP (0.0.0.0 before a lease).
 * Binds `sport` so a peer's unicast reply is queued for net_udp_recv. */
int net_udp_broadcast(u16 dport, u16 sport, const void *data, int len)
{
    static const u8 bcast_mac[6] = {0xFF,0xFF,0xFF,0xFF,0xFF,0xFF};
    static const u8 bcast_ip[4]  = {255,255,255,255};
    u8 *ip = g_tx + 14, *udp = ip + 20;
    int total, flen;
    u32 seed;
    if (len < 0) len = 0;
    if (len > 512) len = 512;
    udp_bind(sport);
    wr16(udp + 0, sport); wr16(udp + 2, dport);
    wr16(udp + 4, (u16)(8 + len)); wr16(udp + 6, 0);
    memcpy(udp + 8, data, len);
    seed = pseudo_seed(MYIP, bcast_ip, 17, 8 + len);
    { u16 c = cksum(udp, 8 + len, seed); wr16(udp + 6, c ? c : 0xFFFF); }
    ip[0] = 0x45; ip[1] = 0; wr16(ip + 2, (u16)(28 + len));
    wr16(ip + 4, g_ipid++); wr16(ip + 6, 0); ip[8] = 64; ip[9] = 17;
    wr16(ip + 10, 0); memcpy(ip + 12, MYIP, 4); memcpy(ip + 16, bcast_ip, 4);
    wr16(ip + 10, cksum(ip, 20, 0));
    total = 28 + len;
    flen = eth_build(bcast_mac, 0x0800, total);
    return nic_tx(flen);
}

void net_udp_listen(u16 port) { udp_bind(port); }

int net_udp_recv(u16 sport, void *buf, int cap, u8 src[4], u16 *src_port)
{
    int i;
    for (i = 0; i < UDP_QN; i++)
        if (udp_q[i].used && udp_q[i].port == sport && udp_q[i].len > 0) {
            int n = udp_q[i].len; if (n > cap) n = cap;
            memcpy(buf, udp_q[i].data, n);
            if (src) memcpy(src, udp_q[i].src, 4);
            if (src_port) *src_port = udp_q[i].sport;
            udp_q[i].len = 0;
            return n;
        }
    return 0;
}

static void udp_recv(const u8 *ip, const u8 *udp, int len)
{
    u16 dport = rd16(udp + 2);
    int i, dlen = len - 8;
    void dhcp_input(const u8 *udp, int len);
    if (dport == 68) { dhcp_input(udp, len); return; }
    if (dlen < 0) return;
    for (i = 0; i < UDP_QN; i++)
        if (udp_q[i].used && udp_q[i].port == dport) {
            int n = dlen; if (n > 512) n = 512;
            memcpy(udp_q[i].data, udp + 8, n);
            udp_q[i].len = n;
            udp_q[i].sport = rd16(udp + 0);
            memcpy(udp_q[i].src, ip + 12, 4);
            return;
        }
}

/* ======================= TCP / sockets ================================== *
 * A small socket table (netsock.h): NSOCK slots, each an SOCK_UDP port or an
 * SOCK_TCP connection - active, passive (TCP_LISTEN), or a child accepted from
 * a listener. The per-connection TCP engine is the metal-tested single-
 * connection logic (S-NET-15 partial-overlap accounting, window advertisement,
 * retransmit) generalized to run on any slot. UDP slots reuse the udp_q store.
 * The legacy net_tcp_* API (net.h) wraps a single reserved slot, so tls.c /
 * pc64_http / unoauto_remote / the .UNO app ABI are unchanged. */
#include "netsock.h"

/* --- TCP tuning (perf) ---------------------------------------------------- *
 * The old engine was stop-and-wait with a single 512-byte pend[] segment: one
 * unacked segment at a time and no MSS negotiation, so throughput was one
 * segment per round trip. These let it keep many full-size segments in flight
 * up to the peer's advertised window, the way a real TCP does. */
#define TCP_MSS      1460   /* our advertised MSS + the largest payload we emit */
#define SND_BUF      8192   /* per-socket send buffer: many segments in flight  */
#define RXQ_SZ      32768   /* per-socket rx queue = the window we advertise     */
#define RTO_MS_INIT   500   /* initial retransmit timeout (wall clock, ms)       */
#define RTO_MS_MAX   4000   /* exponential-backoff ceiling                       */

/* Wall-clock milliseconds off the calibrated TSC (net_ms). The retransmit timer
 * used to count net_poll iterations, whose rate swings with the caller's cadence
 * (60-200 Hz), so the effective RTO wandered by 3x. This gives it a real time
 * base. uno_native_tsc_per_us() is 0 only before the boot-time calibration, in
 * which case we fall back to a coarse per-poll estimate so timing still runs. */
unsigned long long uno_native_rdtsc(void);
unsigned long long uno_native_tsc_per_us(void);
static u32 net_ms(void)
{
    unsigned long long per_us = uno_native_tsc_per_us();
    if (per_us) return (u32)(uno_native_rdtsc() / (per_us * 1000ULL));
    return g_ticks * 5u;            /* no TSC base yet: ~5 ms per net_poll */
}

typedef struct {
    int   type;                  /* SOCK_NONE / SOCK_TCP / SOCK_UDP */
    int   state;                 /* TCP_* (SOCK_TCP); 1 if bound (SOCK_UDP) */
    u8    raddr[4];              /* remote peer IP */
    u16   lport, rport;          /* local, remote ports */
    u32   snd_nxt, snd_una, rcv_nxt;
    int   retx_at;               /* wall-clock ms (net_ms) to retransmit at */
    int   rto_ms;                /* current retransmit timeout; backs off on loss */
    u16   snd_wnd;               /* peer's last advertised receive window (bytes) */
    u16   mss;                   /* peer MSS from its SYN option, clamped to ours */
    /* Send buffer holding bytes [snd_una, snd_una+snd_len): those below snd_nxt
     * are sent-but-unacked, the rest queued-unsent. Replaces the old single
     * pend[512] so the pump can fill the peer's window with many segments. */
    u8    snd[SND_BUF]; int snd_len;
    /* rx queue per connection: a CA-validated TLS handshake's certificate flight
     * is ~4-5 KB back-to-back; too small a queue overflows the tail (S-NET-15)
     * and the stream comes out corrupt. Also the window we advertise, so a
     * bigger queue is a bigger window and a faster download. */
    u8    rxq[RXQ_SZ]; int rxq_len;
    int   accept_owner;          /* SYN_RCVD child: index of the LISTEN socket */
    int   born_at;               /* tick the child was created - see tcp_reap */
} sock_t;

static sock_t sk[NSOCK];
static int    g_legacy = -1;     /* reserved slot backing the legacy net_tcp_* API */

/* ephemeral local-port generator (40000-60000; avoids well-known + DNS 5300) */
static u16 g_eport = 40000;
static u16 eport_next(void)
{ g_eport++; if (g_eport < 40001u || g_eport > 60000u) g_eport = 40001; return g_eport; }

static int sock_alloc(int type)
{
    int i;
    for (i = 0; i < NSOCK; i++) if (!sk[i].type) {
        memset(&sk[i], 0, sizeof sk[i]);
        sk[i].type  = type;
        sk[i].state = (type == SOCK_TCP) ? TCP_CLOSED : 0;
        return i;
    }
    return -1;
}
static int sk_valid(int s) { return s >= 0 && s < NSOCK && sk[s].type; }

/* emit one segment for connection c */
static void tcp_out(sock_t *c, u8 flags, const u8 *data, int dlen)
{
    u8 seg[24 + TCP_MSS];
    int flen, hlen;
    u32 seed;
    hlen = (flags & 0x02) ? 24 : 20;   /* SYN carries a 4-byte MSS option */
    memset(seg, 0, hlen);
    wr16(seg + 0, c->lport); wr16(seg + 2, c->rport);
    wr32(seg + 4, c->snd_nxt);
    wr32(seg + 8, c->rcv_nxt);
    seg[12] = (u8)((hlen / 4) << 4);   /* data offset in 32-bit words */
    seg[13] = flags;
    /* advertise the space we can actually store (S-NET-23) */
    wr16(seg + 14, (u16)((int)sizeof c->rxq - c->rxq_len));
    wr16(seg + 16, 0);          /* checksum (filled below) */
    if (flags & 0x02) {         /* MSS option so peers stop capping us at 536 */
        seg[20] = 2; seg[21] = 4; wr16(seg + 22, TCP_MSS);
    }
    if (dlen > 0) memcpy(seg + hlen, data, dlen);   /* SYN never carries data */
    seed = pseudo_seed(MYIP, c->raddr, 6, hlen + dlen);
    wr16(seg + 16, cksum(seg, hlen + dlen, seed));
    flen = ip_build(c->raddr, 6, seg, hlen + dlen);
    if (flen > 0) nic_tx(flen);
}

/* Peer's usable MSS from a SYN's option area: the advertised value clamped to
 * our own segment cap and floored at a sane minimum, or the RFC default 536 when
 * the SYN carried no MSS option. Walks TCP options in [20,hl). */
static u16 tcp_peer_mss(const u8 *seg, int hl)
{
    u16 m = 0;
    int i = 20;
    while (i + 1 < hl) {
        u8 k = seg[i], l;
        if (k == 0) break;                 /* EOL */
        if (k == 1) { i++; continue; }     /* NOP */
        l = seg[i + 1];
        if (l < 2 || i + l > hl) break;    /* malformed / runs off the header */
        if (k == 2 && l == 4) { m = (u16)((seg[i + 2] << 8) | seg[i + 3]); break; }
        i += l;
    }
    if (m == 0)        m = 536;            /* no option: RFC default */
    if (m < 216)       m = 216;           /* absurdly small: floor it */
    if (m > TCP_MSS)   m = TCP_MSS;        /* never exceed our own cap */
    return m;
}

/* Send as many full segments as the peer's window and our buffered-but-unsent
 * data allow. Called after net_send queues data, after an ACK opens the window,
 * and by the RTO path (which first rewinds snd_nxt to snd_una to resend). */
static void tcp_pump(sock_t *c)
{
    while (c->state == TCP_ESTABLISHED) {
        int inflight = (int)(c->snd_nxt - c->snd_una);   /* sent, not yet acked */
        int unsent   = c->snd_len - inflight;            /* buffered, not sent  */
        int room     = (int)c->snd_wnd - inflight;       /* space in peer window */
        int seg;
        if (unsent <= 0) break;
        if (room <= 0) {
            /* Closed/zero window. Only probe with a single segment when nothing
             * is in flight, so a stalled window can never wedge the connection
             * (and this preserves the old code's always-send liveness). */
            if (inflight > 0) break;
            room = 1;
        }
        seg = unsent;
        if (seg > c->mss) seg = c->mss;
        if (seg > room)   seg = room;
        tcp_out(c, 0x18, c->snd + inflight, seg);        /* PSH|ACK */
        c->snd_nxt += (u32)seg;
        c->retx_at = (int)net_ms() + c->rto_ms;          /* (re)arm the RTO */
    }
}

/* ---- socket API (netsock.h) -------------------------------------------- */
int net_socket(int type)
{
    if (type != SOCK_TCP && type != SOCK_UDP) return -1;
    return sock_alloc(type);
}

int net_bind(int s, unsigned short port)
{
    if (!sk_valid(s)) return -1;
    sk[s].lport = port;
    if (sk[s].type == SOCK_UDP) { if (port) udp_bind(port); sk[s].state = 1; }
    return 0;
}

int net_listen(int s)
{
    if (!sk_valid(s) || sk[s].type != SOCK_TCP || !sk[s].lport) return -1;
    sk[s].state = TCP_LISTEN;
    return 0;
}

int net_connect(int s, const unsigned char dst[4], unsigned short dport)
{
    sock_t *c;
    if (!sk_valid(s) || sk[s].type != SOCK_TCP) return -1;
    c = &sk[s];
    memcpy(c->raddr, dst, 4);
    c->rport = dport;
    if (!c->lport) c->lport = eport_next();
    c->snd_nxt = 0x1000; c->snd_una = c->snd_nxt; c->rcv_nxt = 0;
    c->state = TCP_SYN_SENT;
    c->snd_len = 0; c->rxq_len = 0;
    c->snd_wnd = TCP_MSS; c->mss = 536; c->rto_ms = RTO_MS_INIT;  /* until SYN|ACK */
    tcp_out(c, 0x02, 0, 0);        /* SYN */
    c->snd_nxt++;                  /* SYN consumes a sequence number */
    c->retx_at = (int)net_ms() + c->rto_ms;
    return 0;
}

int net_sock_state(int s) { return sk_valid(s) ? sk[s].state : TCP_CLOSED; }

int net_send(int s, const void *data, int len)
{
    sock_t *c;
    int room;
    if (!sk_valid(s) || sk[s].type != SOCK_TCP) return -1;
    c = &sk[s];
    if (c->state != TCP_ESTABLISHED) return -1;    /* not writable / lost */
    if (len < 0) len = 0;
    /* Queue what fits in the send buffer, then pump segments out to the peer's
     * window. Returning fewer bytes than asked (0 when full) is the normal
     * back-pressure signal; every caller already loops on the partial count. */
    room = (int)sizeof c->snd - c->snd_len;
    if (len > room) len = room;
    if (len > 0) { memcpy(c->snd + c->snd_len, data, len); c->snd_len += len; }
    tcp_pump(c);
    return len;
}

int net_recv(int s, void *buf, int cap)
{
    sock_t *c;
    int n, free_before;
    if (!sk_valid(s) || sk[s].type != SOCK_TCP) return 0;
    c = &sk[s];
    n = c->rxq_len;
    free_before = (int)sizeof c->rxq - c->rxq_len;
    if (n <= 0) return 0;
    if (n > cap) n = cap;
    memcpy(buf, c->rxq, n);
    if (n < c->rxq_len) { memmove(c->rxq, c->rxq + n, c->rxq_len - n); c->rxq_len -= n; }
    else c->rxq_len = 0;
    /* reopen a collapsed window so the peer leaves zero-window probing */
    if (free_before < 1460 && c->state == TCP_ESTABLISHED) tcp_out(c, 0x10, 0, 0);
    return n;
}

int net_accept(int s)
{
    sock_t *l;
    int child, i;
    if (!sk_valid(s) || sk[s].type != SOCK_TCP || sk[s].state != TCP_LISTEN) return -1;
    l = &sk[s];
    /* the listener stores ready child ids in its rxq bytes? no - scan for a
     * child that is ESTABLISHED and owned by this listener, hand it over once. */
    for (child = 0; child < NSOCK; child++) {
        sock_t *ch = &sk[child];
        if (ch->type == SOCK_TCP && ch->state == TCP_ESTABLISHED &&
            ch->accept_owner == s + 1) {           /* +1: 0 means "no owner" */
            ch->accept_owner = 0;                  /* detach: now an app socket */
            return child;
        }
    }
    (void)i; (void)l;
    return -1;
}

int net_sendto(int s, const unsigned char dst[4], unsigned short dport,
               const void *data, int len)
{
    if (!sk_valid(s) || sk[s].type != SOCK_UDP) return -1;
    if (!sk[s].lport) sk[s].lport = eport_next();
    return net_udp_send(dst, dport, sk[s].lport, data, len);
}

int net_recvfrom(int s, void *buf, int cap, unsigned char src[4], unsigned short *sport)
{
    if (!sk_valid(s) || sk[s].type != SOCK_UDP) return 0;
    return net_udp_recv(sk[s].lport, buf, cap, src, sport);
}

int net_sendbcast(int s, unsigned short dport, const void *data, int len)
{
    if (!sk_valid(s) || sk[s].type != SOCK_UDP) return -1;
    if (!sk[s].lport) sk[s].lport = eport_next();
    return net_udp_broadcast(dport, sk[s].lport, data, len);
}

int net_sock_peer(int s, unsigned char ip[4], unsigned short *port)
{
    if (!sk_valid(s) || sk[s].type != SOCK_TCP) return -1;
    if (ip) memcpy(ip, sk[s].raddr, 4);
    if (port) *port = sk[s].rport;
    return 0;
}

unsigned short net_sock_port(int s) { return sk_valid(s) ? sk[s].lport : 0; }
int net_sock_count(void) { int i, n = 0; for (i = 0; i < NSOCK; i++) if (sk[i].type) n++; return n; }

void net_sock_close(int s)
{
    sock_t *c;
    if (!sk_valid(s)) return;
    c = &sk[s];
    if (c->type == SOCK_TCP && c->state == TCP_ESTABLISHED) {
        tcp_pump(c);                      /* flush any queued data before the FIN */
        tcp_out(c, 0x11, 0, 0);           /* FIN|ACK */
        c->snd_nxt++;
    }
    c->type = SOCK_NONE;                   /* free the slot */
    c->state = TCP_CLOSED;
}

/* ---- legacy single-connection API (net.h) over the reserved slot -------- */
static sock_t *legacy(void)
{
    if (g_legacy < 0) g_legacy = sock_alloc(SOCK_TCP);
    return (g_legacy >= 0) ? &sk[g_legacy] : 0;
}

int net_tcp_connect(const u8 dst[4], u16 dport)
{
    sock_t *c = legacy();
    if (!c) return -1;
    c->type = SOCK_TCP;
    memcpy(c->raddr, dst, 4);
    c->rport = dport;
    c->lport = eport_next();
    c->snd_nxt = 0x1000; c->snd_una = c->snd_nxt; c->rcv_nxt = 0;
    c->state = TCP_SYN_SENT;
    c->snd_len = 0; c->rxq_len = 0;
    c->snd_wnd = TCP_MSS; c->mss = 536; c->rto_ms = RTO_MS_INIT;  /* until SYN|ACK */
    c->accept_owner = 0;
    tcp_out(c, 0x02, 0, 0);        /* SYN */
    c->snd_nxt++;
    c->retx_at = (int)net_ms() + c->rto_ms;
    return 0;
}

int net_tcp_state(void) { return (g_legacy >= 0) ? sk[g_legacy].state : TCP_CLOSED; }
int net_tcp_send(const void *data, int len) { return (g_legacy >= 0) ? net_send(g_legacy, data, len) : -1; }
int net_tcp_recv(void *buf, int cap)        { return (g_legacy >= 0) ? net_recv(g_legacy, buf, cap) : 0; }

void net_tcp_close(void)
{
    sock_t *c;
    if (g_legacy < 0) return;
    c = &sk[g_legacy];
    if (c->state == TCP_ESTABLISHED) {
        tcp_pump(c);                      /* flush any queued data before the FIN */
        tcp_out(c, 0x11, 0, 0);           /* FIN|ACK */
        c->snd_nxt++;
        c->state = TCP_FIN_WAIT;          /* keep the slot: peer's FIN/ACK still drains */
    }
}

/* ---- per-connection receive + timers ----------------------------------- */
static sock_t *conn_find(const u8 *ip, u16 their_src, u16 their_dst)
{
    int i;
    for (i = 0; i < NSOCK; i++) {
        sock_t *c = &sk[i];
        if (c->type != SOCK_TCP) continue;
        if (c->state == TCP_LISTEN || c->state == TCP_CLOSED) continue;
        if (c->lport == their_dst && c->rport == their_src && ip_eq(c->raddr, ip + 12))
            return c;
    }
    return 0;
}
static sock_t *listener_find(u16 dport)
{
    int i;
    for (i = 0; i < NSOCK; i++)
        if (sk[i].type == SOCK_TCP && sk[i].state == TCP_LISTEN && sk[i].lport == dport)
            return &sk[i];
    return 0;
}

static void tcp_recv(const u8 *ip, const u8 *seg, int len)
{
    u16 sp = rd16(seg + 0), dp = rd16(seg + 2);
    u8  flags = seg[13];
    u32 seq = rd32(seg + 4), ack = rd32(seg + 8);
    int hl = (seg[12] >> 4) * 4;
    int dlen = len - hl;
    sock_t *c = conn_find(ip, sp, dp);

    if (!c) {
        /* No live connection for this 4-tuple. A bare SYN to a LISTEN port
         * opens a child connection (passive open -> SYN_RCVD). */
        if ((flags & 0x12) == 0x02) {
            sock_t *l = listener_find(dp);
            int cid;
            if (!l) return;
            cid = sock_alloc(SOCK_TCP);
            if (cid < 0) return;                   /* table full: drop, peer retries */
            c = &sk[cid];
            c->lport = dp; c->rport = sp;
            memcpy(c->raddr, ip + 12, 4);
            c->rcv_nxt = seq + 1;
            c->snd_nxt = 0x2000; c->snd_una = c->snd_nxt;
            c->state = TCP_SYN_RCVD;
            c->snd_wnd = rd16(seg + 14);           /* peer's initial window */
            c->mss = tcp_peer_mss(seg, hl);        /* peer MSS, clamped to ours */
            c->rto_ms = RTO_MS_INIT;
            c->accept_owner = (int)(l - sk) + 1;   /* +1 so 0 = "no owner" */
            c->born_at = g_ticks;                  /* tcp_reap ages it from here */
            c->retx_at = (int)net_ms() + c->rto_ms;
            tcp_out(c, 0x12, 0, 0);                /* SYN|ACK */
            c->snd_nxt++;
        }
        return;
    }

    if (flags & 0x04) { c->state = TCP_DONE; return; }   /* RST */

    if (c->state == TCP_SYN_SENT) {
        if ((flags & 0x12) == 0x12) {           /* SYN|ACK */
            c->rcv_nxt = seq + 1;
            c->snd_una = ack;                   /* the base of the send buffer */
            c->snd_wnd = rd16(seg + 14);
            c->mss = tcp_peer_mss(seg, hl);
            c->state = TCP_ESTABLISHED;
            tcp_out(c, 0x10, 0, 0);             /* ACK */
        }
        return;
    }

    if (c->state == TCP_SYN_RCVD) {             /* ACK completing our SYN|ACK */
        if (flags & 0x10) {
            c->snd_una = ack;
            c->state = TCP_ESTABLISHED;         /* now visible to net_accept */
        } else return;
        /* fall through: this ACK may piggyback the peer's first data */
    }

    c->snd_wnd = rd16(seg + 14);                 /* track the peer's window */
    /* Serial-number-safe: (int32)(a-b) > 0 orders correctly across a 2^32 wrap,
     * which a plain unsigned `ack > snd_una` gets wrong on a long-lived stream. */
    if ((int)(ack - c->snd_una) > 0) {           /* our data/FIN acked */
        u32 acked = ack - c->snd_una;
        int d = (int)acked; if (d > c->snd_len) d = c->snd_len;
        if (d > 0) {                             /* retire acked bytes from the buffer */
            if (d < c->snd_len) memmove(c->snd, c->snd + d, c->snd_len - d);
            c->snd_len -= d;
        }
        c->snd_una = ack;
        c->rto_ms  = RTO_MS_INIT;                /* forward progress: reset backoff */
    }
    /* a wider window or freed room may let queued data go out now */
    if (c->state == TCP_ESTABLISHED) tcp_pump(c);
    if ((int)(c->snd_una - c->snd_nxt) < 0)      /* still unacked: keep the RTO live */
        c->retx_at = (int)net_ms() + c->rto_ms;

    if (dlen > 0) {
        u32 diff = c->rcv_nxt - seq;             /* 0 = in-order; (0,dlen) = overlap */
        if (diff < (u32)dlen) {
            int off  = (int)diff;
            int room = (int)sizeof c->rxq - c->rxq_len;
            int n    = dlen - off; if (n > room) n = room;
            memcpy(c->rxq + c->rxq_len, seg + hl + off, n);
            c->rxq_len += n;
            /* advance rcv_nxt only past bytes actually STORED (S-NET-15) */
            c->rcv_nxt += (u32)n;
            tcp_out(c, 0x10, 0, 0);              /* ACK what fits */
        } else if (diff >= (u32)dlen && diff < 0x40000000u) {
            tcp_out(c, 0x10, 0, 0);              /* stale duplicate: re-ACK */
        } else {
            /* a future segment: there is a gap before it. Send an immediate
             * duplicate ACK of rcv_nxt (never advancing it) so the peer
             * fast-retransmits the hole instead of waiting out its RTO. */
            tcp_out(c, 0x10, 0, 0);
        }
    }

    /* FIN counts only at exactly rcv_nxt (after all its data was accepted) */
    if ((flags & 0x01) && seq + (u32)dlen == c->rcv_nxt && c->state != TCP_DONE) {
        c->rcv_nxt++;
        tcp_out(c, 0x10, 0, 0);
        c->state = TCP_DONE;
    }
}

/* ---- reaping children nobody ever accepted --------------------------------
 * A SYN on a LISTEN socket allocates a child slot. Until now the ONLY thing
 * that freed one was an app accepting it and later closing it, so every child
 * that was never accepted stayed allocated for the life of the boot: a
 * half-open handshake, a port scan, a client that connected while the app was
 * already busy with another, or one that connected and left without a clean
 * close. NSOCK is 16. Eight connect/query/close cycles against URC listen mode
 * filled the table, sock_alloc started failing, inbound SYNs were dropped, and
 * the box stopped accepting anything while still answering pings - which is
 * exactly the wedge filed against listen mode (UNOAUTOMATE-REQUESTS.md,
 * 2026-08-04), where a disarm/re-arm at the console did not clear it either,
 * because the leaked slots outlive the listener.
 *
 * REAPED (only ever an UNACCEPTED child - once accept_owner is cleared the
 * slot belongs to an app and is none of our business):
 *   - dead (FIN/RST) with nothing left to read: nobody can reach it, since
 *     net_accept only hands out ESTABLISHED children;
 *   - stuck mid-handshake past ~5 s of SYN|ACK retransmits;
 *   - established but unaccepted for ~30 s, which is an app that is never
 *     coming for it.
 * Ticks are net_poll iterations (~60-125/s depending on the caller's cadence),
 * the same base the retransmit timer uses at 30. */
#define REAP_SYN_TICKS      600      /* handshake that never completed  */
#define REAP_IDLE_TICKS    3600      /* established, nobody accepted it */

static void tcp_reap(void)
{
    int i;
    for (i = 0; i < NSOCK; i++) {
        sock_t *c = &sk[i];
        int age;
        if (c->type != SOCK_TCP || !c->accept_owner) continue;
        age = (int)(g_ticks - (u32)c->born_at);
        if ((c->state == TCP_DONE || c->state == TCP_CLOSED) && c->rxq_len == 0) {
            c->type = SOCK_NONE; c->state = TCP_CLOSED; c->accept_owner = 0;
        } else if (c->state == TCP_SYN_RCVD && age > REAP_SYN_TICKS) {
            c->type = SOCK_NONE; c->state = TCP_CLOSED; c->accept_owner = 0;
        } else if (c->state == TCP_ESTABLISHED && age > REAP_IDLE_TICKS) {
            net_sock_close(i);                    /* a real FIN: it is a live peer */
            c->accept_owner = 0;
        }
    }
}

static void tcp_tick(void)
{
    int i;
    tcp_reap();
    for (i = 0; i < NSOCK; i++) {
        sock_t *c = &sk[i];
        if (c->type != SOCK_TCP) continue;
        /* unacked = the SYN handshake, or any send bytes/ FIN below snd_nxt. The
         * timer is a wall-clock ms deadline (net_ms), so the RTO is a real time
         * and not a count of net_poll iterations at the caller's varying rate. */
        if ((c->state == TCP_SYN_SENT || c->state == TCP_SYN_RCVD ||
             (c->state == TCP_ESTABLISHED && (int)(c->snd_una - c->snd_nxt) < 0)) &&
            (int)((u32)net_ms() - (u32)c->retx_at) >= 0) {
            if (c->state == TCP_SYN_SENT) {
                c->snd_nxt = c->snd_una;
                tcp_out(c, 0x02, 0, 0); c->snd_nxt = c->snd_una + 1;
            } else if (c->state == TCP_SYN_RCVD) {
                c->snd_nxt = c->snd_una;
                tcp_out(c, 0x12, 0, 0); c->snd_nxt = c->snd_una + 1;
            } else {
                /* rewind to the unacked start and resend the buffered data; the
                 * pump re-emits it a segment at a time up to the peer window. */
                c->snd_nxt = c->snd_una;
                tcp_pump(c);
            }
            /* exponential backoff so a lossy path is not hammered every RTO */
            c->rto_ms += c->rto_ms; if (c->rto_ms > RTO_MS_MAX) c->rto_ms = RTO_MS_MAX;
            c->retx_at = (int)net_ms() + c->rto_ms;
        }
    }
}

/* ======================= DHCP =========================================== */
static int g_dhcp_state;          /* 0 idle, 1 discover sent, 2 request sent, 3 bound */
static u8  g_dhcp_xid[4] = {0x55, 0x4E, 0x4F, 0x21};
static u8  g_dhcp_srv[4], g_dhcp_offer[4];
static u32 g_dhcp_tx_tick;        /* g_ticks at the last DISCOVER/REQUEST send */

static void dhcp_send(int type, const u8 *reqip, const u8 *srvip)
{
    static const u8 bcast_ip[4] = {255,255,255,255};
    static const u8 zero_ip[4] = {0,0,0,0};
    u8 pkt[300];
    int olen;
    memset(pkt, 0, sizeof pkt);
    pkt[0] = 1; pkt[1] = 1; pkt[2] = 6;         /* BOOTREQUEST, ethernet, hlen 6 */
    memcpy(pkt + 4, g_dhcp_xid, 4);
    memcpy(pkt + 28, g_mac, 6);                 /* chaddr */
    wr32(pkt + 236, 0x63825363);                /* magic cookie */
    olen = 240;
    pkt[olen++] = 53; pkt[olen++] = 1; pkt[olen++] = (u8)type;   /* msg type */
#ifdef UNO_DHCP_CLIENT_ID
    /* option 61, type 1 + MAC: what Windows sends. A server that keys leases on
     * the client id otherwise gives a dual-boot machine a second address. */
    pkt[olen++] = 61; pkt[olen++] = 7; pkt[olen++] = 1;
    memcpy(pkt + olen, g_mac, 6); olen += 6;
#endif
    if (reqip) { pkt[olen++] = 50; pkt[olen++] = 4; memcpy(pkt+olen, reqip, 4); olen += 4; }
    if (srvip) { pkt[olen++] = 54; pkt[olen++] = 4; memcpy(pkt+olen, srvip, 4); olen += 4; }
    /* param request list: subnet, router, DNS. Option 6 was missing here -
     * RFC-compliant servers only return requested options, so real routers
     * omitted the DNS server and the resolver stayed at the SLIRP default
     * (Yoga metal run: ack len=300 opt3=1 opt6=0). */
    pkt[olen++] = 55; pkt[olen++] = 3; pkt[olen++] = 1; pkt[olen++] = 3; pkt[olen++] = 6;
    pkt[olen++] = 255;                          /* end */
    (void)zero_ip;
    /* UDP 68 -> 67, broadcast (source 0.0.0.0). Build a broadcast Ethernet
       frame directly since ARP can't resolve 255.255.255.255. */
    {
        static const u8 bcast_mac[6] = {0xFF,0xFF,0xFF,0xFF,0xFF,0xFF};
        u8 *ip = g_tx + 14, *udp;
        u8 zero[4] = {0,0,0,0};
        int total, flen;
        udp = ip + 20;
        wr16(udp + 0, 68); wr16(udp + 2, 67);
        wr16(udp + 4, (u16)(8 + olen)); wr16(udp + 6, 0);
        memcpy(udp + 8, pkt, olen);
        ip[0] = 0x45; ip[1] = 0; wr16(ip + 2, (u16)(28 + olen));
        wr16(ip + 4, g_ipid++); wr16(ip + 6, 0); ip[8] = 64; ip[9] = 17;
        wr16(ip + 10, 0); memcpy(ip + 12, zero, 4); memcpy(ip + 16, bcast_ip, 4);
        wr16(ip + 10, cksum(ip, 20, 0));
        total = 28 + olen;
        flen = eth_build(bcast_mac, 0x0800, total);
        nic_tx(flen);
        udp_bind(68);
    }
    g_dhcp_tx_tick = g_ticks;                   /* for the retransmit timer */
}

void net_dhcp_start(void)
{
    udp_bind(68);
    g_dhcp_state = 1;
    dhcp_send(1, 0, 0);            /* DISCOVER */
}
int net_dhcp_done(void) { return g_dhcp_state == 3; }

/* RFC-style retransmission, driven from net_poll. A single lost OFFER (state 1)
 * or ACK (state 2) - common on a marginal link or a dropped ax88179 RX frame -
 * otherwise stalls the whole lease forever, because the client only ever sent
 * one DISCOVER. Resend the current stage every ~1.5 s (net_poll is called at
 * ~200 Hz in the bring-up loops). This is the root-cause fix for the Yoga's
 * "tx=1 rx=1 ip=0 -> no lease": the OFFER was lost and never re-requested. */
static void dhcp_tick(void)
{
    if (g_dhcp_state != 1 && g_dhcp_state != 2) return;
    if ((u32)(g_ticks - g_dhcp_tx_tick) < 300) return;
    if (g_dhcp_state == 1) dhcp_send(1, 0, 0);                     /* re-DISCOVER */
    else                   dhcp_send(3, g_dhcp_offer, g_dhcp_srv); /* re-REQUEST  */
}

static const u8 *dhcp_opt(const u8 *o, int len, u8 want, int *olen)
{
    int i = 240;
    while (i + 1 < len) {
        u8 t = o[i], l;
        if (t == 255) break;
        if (t == 0) { i++; continue; }
        l = o[i + 1];
        /* the value must lie wholly inside the option area - a truncated ACK (or
         * a crafted length) must never hand a caller a pointer + length that
         * runs off the datagram (callers memcpy up to `l` bytes from it). */
        if (i + 2 + (int)l > len) break;
        if (t == want) { *olen = l; return o + i + 2; }
        i += 2 + l;
    }
    return 0;
}

void dhcp_input(const u8 *udp, int len)
{
    const u8 *boot = udp + 8;
    int blen = len - 8, ol;
    const u8 *mt, *srv;
    if (blen < 240 || boot[0] != 2) return;     /* BOOTREPLY */
    if (memcmp(boot + 4, g_dhcp_xid, 4)) return;
    mt = dhcp_opt(boot, blen, 53, &ol);
    if (!mt) return;
    if (mt[0] == 2 && g_dhcp_state == 1) {       /* OFFER */
        memcpy(g_dhcp_offer, boot + 16, 4);      /* yiaddr */
        srv = dhcp_opt(boot, blen, 54, &ol);
        if (srv) memcpy(g_dhcp_srv, srv, 4);
        g_dhcp_state = 2;
        dhcp_send(3, g_dhcp_offer, g_dhcp_srv);  /* REQUEST */
    } else if (mt[0] == 5 && g_dhcp_state == 2) { /* ACK */
        const u8 *rtr, *dns;
        memcpy(MYIP, boot + 16, 4);
        rtr = dhcp_opt(boot, blen, 3, &ol);  if (rtr && ol >= 4) memcpy(GW,  rtr, 4);
        dns = dhcp_opt(boot, blen, 6, &ol);  if (dns && ol >= 4) memcpy(DNS, dns, 4);
        /* diag: on real hardware the DNS came back as the SLIRP default 10.0.2.3,
         * i.e. option 6 wasn't applied. Record the ACK length + whether opts 3/6
         * were present so a metal run says "router omitted opt 6" vs "our RX
         * truncated the ACK before it" (a short blen = the AX88179 RX cut it). */
        g_dhcp_ack_len = blen;
        g_dhcp_had_dns = (dns && ol >= 4) ? 1 : 0;
        g_dhcp_had_rtr = (rtr) ? 1 : 0;
        /* no DNS option in the ACK -> the gateway is the best real-world
         * resolver guess (home routers run a forwarder); never keep the
         * SLIRP default on a real lease. */
        if (!g_dhcp_had_dns && g_dhcp_had_rtr) memcpy(DNS, GW, 4);
        g_dhcp_state = 3;
    }
}

/* ======================= dispatch ======================================= */
/* A destination we should accept: our unicast IP, the limited broadcast
 * 255.255.255.255, or a directed subnet broadcast (host bits all-ones on our
 * own network). Lets broadcast discovery/beacons reach a bound udp port. */
static int ip_is_bcast(const u8 d[4])
{
    int i, all = 1, sub = 1;
    for (i = 0; i < 4; i++) {
        if (d[i] != 255) all = 0;
        if ((u8)(d[i] | MASK[i]) != 0xFF) sub = 0;              /* a host bit is 0 */
        if ((d[i] & MASK[i]) != (MYIP[i] & MASK[i])) sub = 0;   /* different network */
    }
    return all || sub;
}

static u8 g_bcast[4];
const u8 *net_broadcast(void)
{
    int i;
    for (i = 0; i < 4; i++) g_bcast[i] = (u8)(MYIP[i] | ~MASK[i]);
    return g_bcast;
}

static void ip_recv(const u8 *ip, int len)
{
    int hl = (ip[0] & 0x0F) * 4;
    u8 proto = ip[9];
    int tot = rd16(ip + 2);         /* IP total length - attacker-controlled */
    int plen;
    if (hl < 20 || len < hl) return;
    /* clamp the claimed total length to what we actually received: a short
       frame whose header claims a huge length must never drive an L4 read past
       the capture buffer (remote OOB read / info-leak). */
    if (tot > len) tot = len;
    plen = tot - hl;
    if (plen < 0) return;
    if (!ip_eq(ip + 16, MYIP) && !ip_is_bcast(ip + 16)) {
        /* not for us (and not broadcast) - but accept during DHCP (no IP yet) */
        if (g_dhcp_state && g_dhcp_state < 3) { /* allow */ }
        else return;
    }
    if (proto == 1) icmp_recv(ip, ip + hl, plen);
    else if (proto == 17) udp_recv(ip, ip + hl, plen);
    else if (proto == 6)  tcp_recv(ip, ip + hl, plen);
}

static void dns_cache_clear(void);       /* defined with the DNS resolver below */

void net_init(uno_nic_t *nic, const u8 mac[6])
{
    g_nic = nic;
    memcpy(g_mac, mac, 6);
    memset(arp_cache, 0, sizeof arp_cache);
    memset(udp_q, 0, sizeof udp_q);
    memset(sk, 0, sizeof sk);
    g_legacy = -1;
    g_dhcp_state = 0;
    g_ticks = 0;
    g_tx_frames = g_rx_frames = g_rx_arp = g_rx_ip = 0;
    g_link_mbps = 0;
    dns_cache_clear();                    /* a fresh link may resolve differently */
}

int net_link(void) { return g_nic ? g_nic->link(g_nic->ctx) : 0; }

/* Negotiated link speed (Mbps), published by the NIC driver when it reads the
 * PHY, 0 until then. Consumed by the shell's LAN-chip tooltip. */
int  net_link_speed_mbps(void)      { return g_link_mbps; }
void net_set_link_speed_mbps(int m) { g_link_mbps = m; }

/* PROMISCUOUS, ASKED FOR RATHER THAN ASSUMED.  The appliance bridge puts a
 * SECOND MAC on the wire (unovdev_net.c), and a NIC only delivers frames for
 * a MAC that is not its own if its filter accepts everything.  That is a
 * request the bridge makes, for as long as a guest is running, and NOT a
 * state to leave a link in: the drain loop in net_poll is unbounded, so on a
 * busy LAN "every frame on the wire" is real frame time on a slow part - it
 * was measured at 7x the frames during one boot on a 1.1 GHz Celeron.
 * A driver that can do it publishes its own setter here, exactly like the
 * link speed above; a driver that cannot simply never registers, and the
 * bridge then works only for a guest whose traffic the NIC already accepts. */
static void (*g_promisc_fn)(int on);
static int g_promisc;
void net_set_promisc_fn(void (*fn)(int on)) { g_promisc_fn = fn; }
int  net_promisc(void) { return g_promisc; }
void net_set_promisc(int on)
{
    if (g_promisc == !!on) return;
    g_promisc = !!on;
    if (g_promisc_fn) g_promisc_fn(g_promisc);
}
const u8 *net_ip(void) { return MYIP; }
const u8 *net_gw(void) { return GW; }
const u8 *net_dns(void) { return DNS; }

/* ---- DNS (A-record resolver over UDP/53) --------------------------------- *
 * Synchronous + bounded: builds a query, then pumps net_poll while stalling a
 * few ms per turn until the answer arrives or the budget runs out. The browser
 * fetch is a discrete action, so blocking the UI for a beat is acceptable. */
void uno_pc64_delay_ms(int ms);          /* firmware Stall (from uefi_main) */

static int dns_name(u8 *o, const char *host)   /* encode "a.b.c" as labels */
{
    int n = 0; const char *p = host;
    while (*p) {
        const char *s = p; int len = 0;
        while (*p && *p != '.') { p++; len++; }
        if (len > 63) return -1;
        o[n++] = (u8)len;
        while (s < p) o[n++] = (u8)*s++;
        if (*p == '.') p++;
    }
    o[n++] = 0;                                /* root label */
    return n;
}

/* DNS tuning: more retries and a finer poll quantum than the old 4 x 8 ms, so a
 * cold-cache forwarder gets more chances while the UI stalls in smaller slices;
 * plus a tiny TTL cache so a repeat lookup (every page load hits the same few
 * hosts) is instant instead of another ~1 s round trip. */
#define DNS_TRIES     5
#define DNS_WAIT_N  500       /* poll iterations per try (x DNS_QUANTUM ms)      */
#define DNS_QUANTUM   2       /* ms per poll: was 8 - snappier + tighter budget  */
#define DNS_CACHE_N   8
#define DNS_TTL_MIN  30u      /* clamp the honoured TTL to a useful, bounded band */
#define DNS_TTL_MAX 3600u

static struct { char host[64]; u8 ip[4]; u32 expire_ms; int used; }
    dns_cache[DNS_CACHE_N];

static void dns_cache_clear(void) { memset(dns_cache, 0, sizeof dns_cache); }

static int dns_cache_get(const char *host, u8 out[4])
{
    int i; u32 now = net_ms();
    for (i = 0; i < DNS_CACHE_N; i++)
        if (dns_cache[i].used && (int)(dns_cache[i].expire_ms - now) > 0 &&
            !strcmp(dns_cache[i].host, host)) { memcpy(out, dns_cache[i].ip, 4); return 1; }
    return 0;
}
static void dns_cache_put(const char *host, const u8 ip[4], u32 ttl)
{
    int i, slot = -1; u32 now = net_ms(); unsigned hl = 0;
    while (host[hl]) hl++;
    if (hl >= sizeof dns_cache[0].host) return;           /* too long to cache */
    if (ttl < DNS_TTL_MIN) ttl = DNS_TTL_MIN;
    if (ttl > DNS_TTL_MAX) ttl = DNS_TTL_MAX;
    for (i = 0; i < DNS_CACHE_N; i++) {                    /* reuse / take a free-or-expired slot */
        if (dns_cache[i].used && !strcmp(dns_cache[i].host, host)) { slot = i; break; }
        if (slot < 0 && (!dns_cache[i].used || (int)(dns_cache[i].expire_ms - now) <= 0)) slot = i;
    }
    if (slot < 0) slot = 0;
    memcpy(dns_cache[slot].host, host, hl + 1);
    memcpy(dns_cache[slot].ip, ip, 4);
    dns_cache[slot].expire_ms = now + ttl * 1000u;
    dns_cache[slot].used = 1;
}

/* ---- the resolver, in two surfaces over one engine ------------------------
 * net_dns_begin/net_dns_poll are NON-BLOCKING: you start a lookup and advance
 * it from wherever you already call net_poll(), exactly as tls_open/tls_poll
 * work.  net_dns_query is those two plus a wait, so there is one
 * implementation of what a DNS lookup is.
 *
 * The blocking one is why this split exists.  UnoCode's assistant builds a
 * request from its frame loop, and a cold-cache lookup here costs up to five
 * seconds of retries - which is 300 dropped frames, during which the editor
 * cannot scroll, type or repaint.  Every other step of an HTTPS request was
 * already pumped; this was the last one that was not.
 *
 * ONE LOOKUP AT A TIME, deliberately.  A handle set would let two requests
 * resolve at once, and the two things that would use it are a request and its
 * retry - which are the same lookup.  A second begin() while one is in flight
 * is refused rather than queued, so the caller decides what to do about it
 * instead of discovering a hidden queue under load.
 */

#define DNS_TRY_MS   (DNS_WAIT_N * DNS_QUANTUM)   /* per-try patience, ms */
#define DNS_BACKOFF  300u                         /* after a negative answer */
static const u16 DNS_SPORT = 5300;

static struct {
    int  active;
    char host[64];
    u8   q[300];
    int  qn;
    int  tries;
    u32  deadline;        /* when the current try gives up, or a backoff ends */
} g_dq;

/* Pull an A record out of a response.  1 = got one (out + ttl filled),
 * 0 = a valid response with no A record in it, -1 = not for us / no answers. */
static int dns_parse(const u8 *r, int n, u8 out[4], u32 *ttl_out)
{
    int i, qd, an;
    if (n < 12) return -1;
    g_dns_rx++;
    /* S-NET-19: match our transaction id, else a stray or forged reply is
     * accepted as ours. */
    if (r[0] != 0x51 || r[1] != 0x53) { g_dns_badid++; return -1; }
    qd = (r[4]<<8)|r[5]; an = (r[6]<<8)|r[7];
    /* A no-answer response (SERVFAIL/NXDOMAIN/empty) must not hard-fail the
     * whole query: cold-cache forwarders commonly answer SERVFAIL instantly
     * while upstream recursion completes, so it is worth another try. (QEMU
     * never showed this - SLIRP proxies to the host's warm resolver.) */
    if (an < 1) { g_dns_neg++; return -1; }
    i = 12;
    for (; qd > 0; qd--) {                   /* skip questions */
        while (i < n && r[i]) { if ((r[i]&0xC0)==0xC0){ i++; break; } i += r[i]+1; }
        i++; i += 4;                         /* null + QTYPE + QCLASS */
    }
    for (; an > 0 && i + 12 <= n; an--) {    /* answers */
        u16 type, rdl; u32 ttl;
        if ((r[i]&0xC0)==0xC0) i += 2;       /* compressed name */
        else { while (i < n && r[i]) i += r[i]+1; i++; }
        if (i + 10 > n) break;               /* name walk ran off the buffer */
        type = (r[i]<<8)|r[i+1];
        ttl  = ((u32)r[i+4]<<24)|((u32)r[i+5]<<16)|((u32)r[i+6]<<8)|r[i+7];
        rdl  = (r[i+8]<<8)|r[i+9];
        i += 10;
        if (type == 1 && rdl == 4 && i + 4 <= n) {
            memcpy(out, r + i, 4);
            *ttl_out = ttl;
            return 1;
        }
        i += rdl;
    }
    return 0;
}

int net_dns_begin(const char *host, u8 out[4])
{
    int ql; unsigned hl = 0;

    if (!host || !*host) return -1;
    if (dns_cache_get(host, out)) return 1;   /* fresh cache hit: no round trip */
    if (g_dq.active) return -2;

    while (host[hl]) hl++;
    if (hl >= sizeof g_dq.host) return -1;    /* too long to remember or cache */

    /* header: id, flags(RD), qd=1 */
    g_dq.q[0]=0x51; g_dq.q[1]=0x53; g_dq.q[2]=0x01; g_dq.q[3]=0x00;
    g_dq.q[4]=0; g_dq.q[5]=1; g_dq.q[6]=0; g_dq.q[7]=0;
    g_dq.q[8]=0; g_dq.q[9]=0; g_dq.q[10]=0; g_dq.q[11]=0;
    g_dq.qn = 12;
    ql = dns_name(g_dq.q + g_dq.qn, host);
    if (ql < 0) return -1;
    g_dq.qn += ql;
    g_dq.q[g_dq.qn++]=0; g_dq.q[g_dq.qn++]=1;   /* QTYPE  A  */
    g_dq.q[g_dq.qn++]=0; g_dq.q[g_dq.qn++]=1;   /* QCLASS IN */

    memcpy(g_dq.host, host, hl + 1);
    g_dq.tries = 0;
    g_dq.deadline = net_ms();                   /* due immediately */
    g_dq.active = 1;
    g_dns_sent = g_dns_rx = g_dns_badid = g_dns_neg = 0;
    return 0;
}

int net_dns_poll(u8 out[4])
{
    u8 r[512], src[4]; u16 sp; int n;
    u32 now, ttl = 0;

    if (!g_dq.active) return -1;
    now = net_ms();

    /* Time to (re)send?  One field carries both the per-try timeout and the
     * post-negative backoff, because they are the same question: when may the
     * next query go out. */
    if ((int)(now - g_dq.deadline) >= 0) {
        if (g_dq.tries >= DNS_TRIES) { g_dq.active = 0; return -1; }
        net_udp_send(DNS, 53, DNS_SPORT, g_dq.q, g_dq.qn);
        g_dns_sent++;
        g_dq.tries++;
        g_dq.deadline = now + DNS_TRY_MS;
    }

    /* Drain whatever has arrived.  Several datagrams can be waiting - a
     * retried query gets an answer per send - so take them all rather than one
     * per call, or a late duplicate holds the queue for another frame. */
    while ((n = net_udp_recv(DNS_SPORT, r, sizeof r, src, &sp)) >= 12) {
        int got = dns_parse(r, n, out, &ttl);
        if (got == 1) {
            dns_cache_put(g_dq.host, out, ttl);   /* remember it for next time */
            g_dq.active = 0;
            return 1;
        }
        if (got < 0) {
            /* Negative or not ours: try again after a beat rather than
             * spending the remaining patience of this try doing nothing. */
            g_dq.deadline = now + DNS_BACKOFF;
        }
    }
    return 0;
}

void net_dns_abort(void) { g_dq.active = 0; }

int net_dns_query(const char *host, u8 out[4])
{
    int rc = net_dns_begin(host, out);
    if (rc == 1) return 1;                    /* cache */
    if (rc < 0)  return 0;                    /* unusable, or already busy */

    for (;;) {
        /* Cooperative wall-clock budget (unoauto_deadline_left_ms): the TEST
         * runner cannot preempt a synchronous wait, so a dead resolver used to
         * hold the whole SPECTEST batch past its budget and read as a hang.
         * 0 = out of budget; -1 = none armed, which is every production build
         * (the macro folds to a constant there and this compiles out). */
        if (unoauto_deadline_left_ms() == 0) { net_dns_abort(); return 0; }
        rc = net_dns_poll(out);
        if (rc == 1) return 1;
        if (rc < 0) return 0;
        net_poll();
        uno_pc64_delay_ms(DNS_QUANTUM);
    }
}

/* THE APPLIANCE'S TAP ON THE WIRE (unovirt M3), weak so a netstack-only
 * build - the host-side nettest, which links net.c and nothing else - has
 * no idea it exists.  `recv()` is destructive, so this is the only place a
 * second consumer can be: the guest is offered every frame BEFORE unonet
 * parses it, and answers 1 only for frames addressed to the guest's own MAC.
 * Broadcast and multicast are copied to the guest and still returned 0, so
 * ARP and DHCP reach both stacks - see pc64/unovdev_net.c for the rule. */
__attribute__((weak)) int uno_vnet_bridge_rx(const unsigned char *f, int n)
{ (void)f; (void)n; return 0; }

/* The link this stack was given, for the appliance bridge to send through.
 * NULL until net_init. */
uno_nic_t *net_nic(void) { return g_nic; }

/* Is this frame the HOST stack's business?  Until the bridge existed the NIC
 * answered that in hardware and the question never arose here.  It does now:
 * a promiscuous link delivers other machines' traffic too, and ip_recv
 * DELIBERATELY accepts anything addressed anywhere while DHCP is in flight
 * (there is no IP of ours to match yet) - so without this line another
 * machine's DHCP reply is one our own client can consume, and the lease we
 * end up with is not ours.  Broadcast and multicast (bit 0 of the first
 * octet) belong to both stacks, which is what a switch port does.  An unset
 * g_mac means we have no identity yet, so nothing can be judged foreign. */
static int frame_for_us(const u8 *f)
{
    int i, have = 0;
    if (f[0] & 1) return 1;                       /* broadcast + multicast  */
    for (i = 0; i < 6; i++) have |= g_mac[i];
    if (!have) return 1;                          /* no MAC yet - accept    */
    for (i = 0; i < 6; i++) if (f[i] != g_mac[i]) return 0;
    return 1;
}

void net_poll(void)
{
    static u8 rx[FRM];
    int n;
    if (!g_nic) return;
    g_ticks++;
    while ((n = g_nic->recv(g_nic->ctx, rx, FRM)) > 0) {
        u16 type; long ev = n;
        if (n < 14) continue;
        if (uno_vnet_bridge_rx(rx, n)) continue;   /* the guest's alone      */
        if (!frame_for_us(rx)) continue;           /* somebody else's        */
        g_rx_frames++; unoauto_hook_fire("net.rx", &ev);
        type = rd16(rx + 12);
        if (type == 0x0806) { g_rx_arp++; arp_recv(rx + 14, n - 14); }
        else if (type == 0x0800) { g_rx_ip++; ip_recv(rx + 14, n - 14); }
    }
    /* deferred ping once ARP resolves */
    if (g_ping_sent == 2 && g_ping_dst_set) net_ping(g_ping_dst);
    dhcp_tick();                    /* retransmit a lost DISCOVER/REQUEST */
    tcp_tick();
}
