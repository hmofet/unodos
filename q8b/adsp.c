/* q8b/adsp.c - sound, through the SoC's audio DSP, out of the HDMI port.
 *
 * The CPU cannot reach this board's audio hardware: the audio block is not even
 * mapped. The audio DSP owns it, and the board's firmware has already started
 * that DSP (it also runs USB-C power delivery), so no DSP firmware is loaded or
 * shipped here. This file only talks to it:
 *
 *   SMEM    a RAM area where each pair of processors has a partition. Ours
 *           with the DSP holds two 16 KB message rings and their cursors.
 *   IPCC    the doorbell: one write tells the DSP to look at its ring.
 *   GLINK   the link protocol in those rings: channels, and receive buffers
 *           ("intents") that each side offers before the other may send.
 *   GPR     audio commands on the channel "adsp_apps". A command names a graph
 *           of processing modules; ours is three modules long:
 *
 *             shared-memory source -> PCM decoder -> DisplayPort sink
 *
 * Samples do not travel in messages. The ring snd_pcm.c fills is ordinary RAM
 * that the DSP reads by itself (through the SMMU, stream 0xC01); it is cut into
 * blocks that are handed over in order, forever, as the DSP returns them.
 *
 * The last step is the display controller, which has to be told to put the
 * samples on the wire next to the picture. HDMI here is a DisplayPort output
 * with a converter chip behind it.
 *
 * POLLED, like every pc64 sound driver.
 *
 * NOT FINISHED, AND IT HANGS THE BOARD. Off unless built with -DQ8B_SOUND.
 * The firmware has its own client on the same rings (USB-C power) and talks to
 * the DSP all the time. This file switches that client's doorbell off to have
 * the rings to itself. Both times that was run the whole machine stopped
 * within about a minute, firmware watchdog included, and needed its power cut.
 * The likely reason: the client waits for an answer it can no longer hear.
 * So the rings must not be taken over. The way forward is to open the audio
 * channel through the firmware's own link service.
 *
 * Also learnt on the board:
 *   - a reset through PSCI works, but this firmware saves its boot settings
 *     only in its OWN reset: after PSCI, or a power cut, "boot Windows next" is
 *     lost and the last one-time choice is used again. reset_now() below is
 *     therefore not good enough to ship.
 *   - the SoC watchdog at 0x17c10000 stops the board instead of resetting it.
 *
 * -DADSP_TRACE logs every link message.
 */
#include "q8b.h"
#include "adsp.h"
#include "../pc64/pc64_native.h"
#include <string.h>

typedef unsigned char u8; typedef unsigned int u32; typedef unsigned long long u64;

#define rd(a)      (*(volatile u32 *)(UINTN)(a))
#define wr(a, v)   (*(volatile u32 *)(UINTN)(a) = (u32)(v))
#define barrier()  __asm__ volatile ("dsb sy" ::: "memory")

/* Is this address mapped for a write? Asking first turns a firmware that lays
 * things out differently into "no sound" instead of a crash. */
static int mapped(u64 a)
{
    u64 p;
    __asm__ volatile ("at s1e1w, %1\n\tisb\n\tmrs %0, par_el1" : "=r"(p) : "r"(a));
    return !(p & 1);
}

/* three boot services uefi.h leaves untyped */
static void *boot_fn(int i)
{
    EFI_SYSTEM_TABLE *st = (EFI_SYSTEM_TABLE *)uno_pc64_st();
    return ((void **)((char *)st->BootServices + sizeof(EFI_TABLE_HEADER)))[i];
}
static UINTN tpl_raise(void)    { return ((UINTN (*)(UINTN))boot_fn(0))(31); }
static void  tpl_restore(UINTN t) { ((void (*)(UINTN))boot_fn(1))(t); }
static int pages_below_4g(u32 bytes, u64 *a)
{
    *a = 0xFFFFFFFFull;
    return ((EFI_STATUS (*)(int, int, UINTN, u64 *))boot_fn(2))(1, 2, (bytes + 4095) / 4096, a) == EFI_SUCCESS;
}

/* ---- SMEM: find the two rings ------------------------------------------------ */
#define SMEM      0x80900000u
#define SMEM_TOC  0x80AFF000u                  /* the partition table, last page  */
#define DSP_HOST  2u                           /* processor numbers: 0 is ours    */
static u64 g_cur, g_tx, g_rx;                  /* cursors, ring out, ring in      */
static u32 g_txn, g_rxn;

static u64 smem_item(u32 id, u32 *size)
{
    u32 i, n;
    if (!mapped(SMEM) || !mapped(SMEM_TOC) || rd(SMEM_TOC) != 0x434F5424u /* $TOC */) return 0;
    n = rd(SMEM_TOC + 8);
    for (i = 0; i < n && i < 40; i++) {
        u64 e = SMEM_TOC + 32 + 48 * i, p = SMEM + rd(e), q, end;
        if (rd(e + 12) != (DSP_HOST << 16) || rd(p) != 0x54525024u /* $PRT */) continue;
        for (q = p + 32, end = p + rd(p + 12); q < end && (rd(q) & 0xFFFF) == 0xA5A5; ) {
            u32 len = rd(q + 4), pad = rd(q + 8);
            if ((rd(q) >> 16) == id) { *size = len - (pad & 0xFFFF); return q + 16 + (pad >> 16); }
            q += 16 + (pad >> 16) + len;
        }
    }
    return 0;
}

/* ---- GLINK ---------------------------------------------------------------------- */
enum { G_OPEN = 2, G_OPEN_ACK = 4, G_INTENT = 5, G_RX_DONE = 6, G_INTENT_REQ = 7,
       G_INTENT_REQ_ACK = 8, G_DATA = 9, G_DATA_CONT = 12, G_RX_DONE_REUSE = 14 };
#define IPCC       0x408000u
#define DSP_BELL   ((3u << 16) | 0u)           /* client 3 (the DSP), signal 0    */
#define INTENTS    16u
#define MSG_MAX    512u
#define CHANNEL    "adsp_apps"
#define LCID       3u                          /* our number for the channel      */

static u32 g_rcid;                             /* the DSP's number for it         */
static int g_open;                             /* it has accepted ours            */
static struct { u32 id, size; int busy; } g_peer[32];   /* buffers the DSP offers */
static int g_peers;
static u32 g_msg[MSG_MAX / 4], g_msglen;

static void ring_put(const void *src, u32 n, u32 *head)
{
    u32 i, v = 0;
    for (i = 0; i < n; i += 4) {
        if (src) memcpy(&v, (const char *)src + i, 4);
        wr(g_tx + *head, v);
        *head = (*head + 4) % g_txn;
    }
}
/* one command: an 8-byte header, then a payload padded to 8 */
static int tx(u32 cmd, u32 p1, u32 p2, const void *data, u32 n)
{
    u32 h[4], hn = 8, pad = (n + 7) & ~7u, head, room;
    UINTN old;
    h[0] = cmd | (p1 << 16); h[1] = p2; h[2] = n; h[3] = 0;
    if (cmd == G_DATA) hn = 16;
    old = tpl_raise();                         /* the firmware's client may run from a timer */
    head = rd(g_cur + 4);
    room = (rd(g_cur) + g_txn - head - 1) % g_txn;
    if (room < hn + pad + 8) { tpl_restore(old); return 0; }
    ring_put(h, hn, &head);
    ring_put(data, (n + 3) & ~3u, &head);
    ring_put(0, pad - ((n + 3) & ~3u), &head);
    barrier();
    wr(g_cur + 4, head);
    barrier();
    wr(IPCC + 0x0C, DSP_BELL);
    tpl_restore(old);
    return 1;
}

static u32 rx_at(u32 tail, u32 off) { return rd(g_rx + (tail + off) % g_rxn); }
static void on_message(void);                  /* a block came back, or an answer */

static u32 g_tail = ~0u, g_stolen;             /* messages read by somebody else */
static void pump(void)
{
    int guard = 200;
    if (g_tail != ~0u && rd(g_cur + 8) != g_tail) {
        g_stolen++;
        q8b_log("sound: the ring was read behind our back: %x, not %x", rd(g_cur + 8), g_tail);
        g_tail = rd(g_cur + 8);
    }
    while (guard--) {
        u32 tail = rd(g_cur + 8), head = rd(g_cur + 12), avail = (head + g_rxn - tail) % g_rxn;
        u32 cmd, p1, p2, take = 8, i;
        if (avail < 8) return;
        barrier();
        cmd = rx_at(tail, 0); p2 = rx_at(tail, 4);
        p1 = cmd >> 16; cmd &= 0xFFFF;
#ifdef ADSP_TRACE
        q8b_log("rx cmd %d p1 %x p2 %x: %x %x %x %x %x %x", cmd, p1, p2, rx_at(tail, 8), rx_at(tail, 12), rx_at(tail, 16), rx_at(tail, 20), rx_at(tail, 24), rx_at(tail, 28));
#endif
        switch (cmd) {
        case G_OPEN:
            take += ((p2 & 0xFFFF) + 7) & ~7u;
            if (rx_at(tail, 8) == 0x70736461u && rx_at(tail, 12) == 0x7070615Fu) g_rcid = p1;
            tx(G_OPEN_ACK, p1, 0, 0, 0);
            break;
        case G_OPEN_ACK: if (p1 == LCID) g_open = 1; break;
        case G_INTENT:
            for (i = 0; i < p2; i++)
                if (p1 == g_rcid && g_peers < 32) {
                    g_peer[g_peers].size = rx_at(tail, 8 + 8 * i);
                    g_peer[g_peers].id = rx_at(tail, 12 + 8 * i);
                    g_peer[g_peers++].busy = 0;
                }
            take += 8 * p2;
            break;
        case G_RX_DONE: case G_RX_DONE_REUSE:
            for (i = 0; p1 == g_rcid && i < (u32)g_peers; i++)
                if (g_peer[i].id == p2) {
                    if (cmd == G_RX_DONE_REUSE) g_peer[i].busy = 0;
                    else g_peer[i] = g_peer[--g_peers];
                    break;
                }
            break;
        case G_INTENT_REQ: tx(G_INTENT_REQ_ACK, p1 == g_rcid ? LCID : p1, 0, 0, 0); break;
        case G_DATA: case G_DATA_CONT: {
            u32 n = rx_at(tail, 8);
            int mine = p1 == g_rcid && n <= MSG_MAX;
            take = 16 + ((n + 7) & ~7u);
            if (avail < take) return;          /* still being written */
            for (i = 0; mine && i < n; i += 4) g_msg[i / 4] = rx_at(tail, 16 + i);
            g_msglen = n;
            g_tail = (tail + take) % g_rxn;
            wr(g_cur + 8, g_tail);
            barrier();
            /* give the buffer back; the firmware's own channels use one number
             * for both directions */
            tx(G_RX_DONE_REUSE, p1 == g_rcid ? LCID : p1, p2, 0, 0);
            if (mine) on_message();
            continue; }
        default: break;                        /* versions, acks: header only */
        }
        g_tail = (tail + take) % g_rxn;
        wr(g_cur + 8, g_tail);
        barrier();
    }
}

static int wait_for(const int *flag, int ms)
{
    u64 end = q8b_ms() + (u64)ms;
    while (!*flag && q8b_ms() < end) pump();
    return *flag;
}

static int send_msg(const void *m, u32 n, int ms)
{
    u64 end = q8b_ms() + (u64)ms, ask = 0;
    for (;;) {
        int i, best = -1;
        for (i = 0; i < g_peers; i++)
            if (!g_peer[i].busy && g_peer[i].size >= n && (best < 0 || g_peer[i].size < g_peer[best].size)) best = i;
        if (best >= 0) {
            g_peer[best].busy = 1;
            if (tx(G_DATA, LCID, g_peer[best].id, m, n)) return 1;
            g_peer[best].busy = 0;
        } else if (q8b_ms() >= ask) { tx(G_INTENT_REQ, LCID, n, 0, 0); ask = q8b_ms() + 50; }
        if (q8b_ms() >= end) return 0;
        pump();
    }
}

/* ---- GPR: audio commands --------------------------------------------------------- */
#define APM         1u                         /* the graph manager's port         */
#define OUR_PORT    0x10000001u
#define IID_SRC     0x6030u                    /* names we give to our modules     */
#define IID_DEC     0x6031u
#define IID_SINK    0x6141u
#define SG          0x4004u                    /* one subgraph, two containers     */
#define CONT_SRC    0x4004u
#define CONT_SINK   0x4014u

#define OP_GRAPH_OPEN    0x01001000u
#define OP_GRAPH_PREPARE 0x01001001u
#define OP_GRAPH_START   0x01001002u
#define OP_SET_CFG       0x01001006u
#define OP_MEM_MAP       0x0100100Cu
#define OP_WRITE         0x0400100Au
#define RSP_RESULT       0x02001005u
#define RSP_MEM_MAP      0x02001001u
#define EV_WRITE_DONE    0x05001004u

static u32 g_p[128], g_want, g_status, g_memh;
static int g_pn, g_param, g_answered;
static void w(u32 v) { if (g_pn < 128) g_p[g_pn++] = v; }

static void begin(u32 op, u32 src, u32 dst)
{
    g_pn = 0; g_param = 0; g_want = op;
    w(0x60); w(2u | (3u << 8)); w(src); w(dst); w(0); w(op);
}
/* commands that carry parameters have a 4-word preamble, completed at the end */
static void params(void) { w(0); w(0); w(0); w(0); }
static void param_end(void)
{
    if (g_param) { g_p[g_param + 2] = (u32)(g_pn - g_param - 4) * 4; if (g_pn & 1) w(0); }
    g_param = 0;
}
static void param(u32 iid, u32 id) { param_end(); g_param = g_pn; w(iid); w(id); w(0); w(0); }

static int command(const char *what, int has_params)
{
    if (has_params) { param_end(); g_p[9] = (u32)(g_pn - 10) * 4; }
    g_p[0] |= (u32)(g_pn * 4) << 8;
    g_answered = 0; g_status = 0;
    if (!send_msg(g_p, (u32)g_pn * 4, 300)) { q8b_log("sound: %s: the DSP offers no buffer", what); return 0; }
    if (!wait_for(&g_answered, 1000)) { q8b_log("sound: %s: no answer", what); return 0; }
    if (g_status) { q8b_log("sound: %s: error %x", what, g_status); return 0; }
    return 1;
}

static void sg_list(u32 op) { begin(op, APM, APM); params(); param(APM, 0x08001005u); w(1); w(SG); }
static void prop(u32 id, u32 v) { w(id); w(4); w(v); }
static void container(u32 id, u32 type)
{ w(id); w(4); w(0x08001011u); w(8); w(1); w(type); prop(0x08001012u, 1); prop(0x08001013u, 0x2000); prop(0x08001014u, 2); }
static void ports(u32 iid, u32 in, u32 out) { w(iid); w(1); w(0x08001015u); w(8); w(in); w(out); }

static int graph_up(void)
{
    begin(OP_GRAPH_OPEN, APM, APM); params();
    param(APM, 0x08001001u);                                        /* the subgraph       */
    w(1); w(SG); w(3); prop(0x0800100Eu, 2); prop(0x0800100Fu, 2); prop(0x08001010u, 1);
    param(APM, 0x08001000u);                                        /* its containers     */
    w(2); container(CONT_SRC, 2 /* general */); container(CONT_SINK, 3 /* endpoint */);
    param(APM, 0x08001002u);                                        /* modules in each    */
    w(2); w(SG); w(CONT_SRC);  w(2); w(0x07001000u); w(IID_SRC); w(0x07001005u); w(IID_DEC);
          w(SG); w(CONT_SINK); w(1); w(0x07001069u); w(IID_SINK);
    param(APM, 0x08001003u);                                        /* ports: in, out     */
    w(3); ports(IID_SRC, 0, 1); ports(IID_DEC, 1, 1); ports(IID_SINK, 1, 0);
    param(APM, 0x08001004u);                                        /* wires: 1 out, 2 in */
    w(2); w(IID_SRC); w(1); w(IID_DEC); w(2); w(IID_DEC); w(1); w(IID_SINK); w(2);
    if (!command("graph", 1)) return 0;

    begin(OP_SET_CFG, APM, APM); params();
    param(IID_SINK, 0x08001017u); w(48000); w(16 | (2 << 16)); w(1); /* rate, bits, channels */
    param(IID_SINK, 0x08001018u); w(1);
    param(IID_SINK, 0x08001154u); w(0); w(0); w(2);                  /* stereo, stream 0, DP port 2 = HDMI */
    if (!command("display sink", 1)) return 0;

    begin(OP_SET_CFG, OUR_PORT, IID_SRC); params();                  /* what we will send    */
    param(IID_SRC, 0x0800100Cu);
    w(1); w(0x09001000u); w(0x24); w(48000); w(16 | (1 << 16)); w(16 | (15 << 16)); w(1 | (2 << 16)); w(0x0201);
    if (!command("source format", 1)) return 0;

    begin(OP_SET_CFG, APM, APM); params();                           /* what the sink gets   */
    param(IID_DEC, 0x08001008u);
    w(1); w(0x09001000u); w(0x14); w(16 | (1 << 16)); w(16 | (15 << 16)); w(1 | (3 << 16)); w(2 << 16); w(0x0201);
    return command("decoder format", 1);
}

/* ---- the sample ring ------------------------------------------------------------------ */
#define BLOCKS       8u
#define BLOCK_FRAMES 2048u
#define BLOCK_BYTES  (BLOCK_FRAMES * 4u)
#define RING_BYTES   (BLOCKS * BLOCK_BYTES)
#define DMA_SID      1u                        /* names SMMU stream 0xC01 to the DSP  */
static short *g_ring;
static int    g_up;
static u32    g_done;                          /* blocks played, counted forever      */
static u64    g_t;                             /* when the last one came back (ns)    */
static u8     g_home[BLOCKS];                  /* back here, to be sent again         */

static void clean(const void *p, u32 n)        /* the DSP does not see our caches     */
{
    u64 a = (u64)(UINTN)p & ~63ull, e = (u64)(UINTN)p + n;
    for (; a < e; a += 64) __asm__ volatile ("dc cvac, %0" :: "r"(a));
    barrier();
}

static int give(u32 b)
{
    u32 m[17];
    memset(m, 0, sizeof m);
    m[0] = 0x60 | ((u32)sizeof m << 8); m[1] = 2u | (3u << 8); m[2] = OUR_PORT; m[3] = IID_SRC; m[4] = b; m[5] = OP_WRITE;
    m[6] = (u32)(UINTN)g_ring + b * BLOCK_BYTES; m[7] = DMA_SID; m[8] = g_memh; m[9] = BLOCK_BYTES;
    m[12] = 0xFF00;
    return send_msg(m, sizeof m, 20);
}

static void on_message(void)
{
    if (g_msglen < 28) return;
    switch (g_msg[5]) {
    case EV_WRITE_DONE:
        if (g_msg[4] < BLOCKS) g_home[g_msg[4]] = 1;
        g_done++; g_t = uno_native_rdtsc();
        break;
    case RSP_RESULT:
        if (g_msglen >= 32 && g_msg[6] == g_want) { g_status = g_msg[7]; g_answered = 1; }
        break;
    case RSP_MEM_MAP: g_memh = g_msg[6]; g_answered = 1; break;
    }
}

/* Let stream 0xC01 through the SMMU. The firmware leaves it out of the stream
 * table, and unlisted streams are refused. The table has a "bypass" type, but
 * the hypervisor turns a write of it into "refuse". So the stream is sent to
 * the last context bank, which nobody uses, with translation switched off
 * there: addresses come out as they went in. */
#define SMMU 0x15000000u
static int smmu_open(void)
{
    u32 n, i, id1, page, bank, pages, slot = ~0u, s2;
    u64 cb;
    if (!mapped(SMMU)) return 0;
    id1 = rd(SMMU + 0x24);
    page = (id1 >> 31) ? 65536 : 4096;
    pages = 2u << ((id1 >> 28) & 7);
    bank = (id1 & 0xFF) - 1;
    cb = SMMU + (u64)(pages + bank) * page;
    if (!mapped(cb)) { q8b_log("sound: SMMU bank %d at %llx is not mapped", (int)bank, cb); return 0; }
    n = rd(SMMU + 0x20) & 0xFF;
    for (i = 0; i < n; i++) {
        u32 s = rd(SMMU + 0x800 + 4 * i);
        if (!(s >> 31)) { if (slot == ~0u) slot = i; }
        else if (!((s ^ 0xC01u) & 0x7FFFu & ~(s >> 16))) { slot = i; break; }
    }
    if (slot == ~0u) { q8b_log("sound: no free SMMU entry"); return 0; }
    wr(cb, 0);                                  /* SCTLR: translation off        */
    wr(SMMU + page + 0x800 + 4 * bank, 1);      /* CBA2R: 64-bit addresses       */
    wr(SMMU + page + 4 * bank, 1u << 16);       /* CBAR: stage 1 only            */
    wr(SMMU + 0xC00 + 4 * slot, bank);          /* S2CR: translate, through bank */
    wr(SMMU + 0x800 + 4 * slot, 0x80000C01u);
    barrier();
    s2 = rd(SMMU + 0xC00 + 4 * slot);
    if ((s2 & 0x300FFu) != bank) { q8b_log("sound: the SMMU refused the stream (%x)", s2); return 0; }
    return 1;
}

/* ---- resets, once the firmware can no longer hear the DSP ------------------------ */
static void (*g_fw_reset)(int, EFI_STATUS, UINTN, void *);
static void reset_now(int type, EFI_STATUS st, UINTN n, void *data)
{
    register u64 x0 __asm__("x0") = type == 2 /* shutdown */ ? 0x84000008u : 0x84000009u;
    barrier();
    __asm__ volatile ("smc #0" : "+r"(x0) :: "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9",
                      "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
    /* still here: the secure world said no, so ask the firmware after all */
    wr(IPCC + 0x14, DSP_BELL);
    g_fw_reset(type, st, n, data);
}
static void take_over(void)
{
    /* ResetSystem is the 11th entry of the runtime table */
    void **rt = (void **)((char *)((EFI_SYSTEM_TABLE *)uno_pc64_st())->RuntimeServices + sizeof(EFI_TABLE_HEADER));
    if (g_fw_reset) return;
    g_fw_reset = (void (*)(int, EFI_STATUS, UINTN, void *))rt[10];
    rt[10] = (void *)reset_now;
    wr(IPCC + 0x18, DSP_BELL);                 /* the firmware's client stops listening */
    barrier();
}

/* ---- the display side -------------------------------------------------------------------
 * The HDMI port's DisplayPort controller. Beside the picture it sends "secondary
 * data" packets; audio needs five kinds. Each header byte goes out with a parity
 * byte that the DisplayPort standard defines, already worked out here for 48 kHz
 * stereo. */
#define DP 0xAE9A400u
static int dp_audio(void)
{
    static const struct { unsigned short reg; u32 v; } t[] = {
        { 0x230, 0x67010000 }, { 0x234, 0x33443517 },      /* time stamp             */
        { 0x240, 0xCE020000 }, { 0x244, 0x67010000 },      /* samples, two channels  */
        { 0x2A8, 0x84840000 }, { 0x2AC, 0x3344D71B },      /* audio description      */
        { 0x278, 0xD8050000 }, { 0x27C, 0x00004B0F },      /* copy management        */
        { 0x290, 0x71060000 }, { 0x294, 0x00004B0F },      /* ISRC                   */
        { 0x210, 0x80004130 },                             /* clock recovery, 8.1 Gb/s lanes */
    };
    unsigned i;
    if (!mapped(DP) || !(rd(DP) & 1)) { q8b_log("sound: no picture on HDMI"); return 0; }
    for (i = 0; i < sizeof t / sizeof t[0]; i++) wr(DP + t[i].reg, t[i].v);
    wr(DP + 0x228, rd(DP + 0x228) | 0x00100066u);          /* send those five        */
    wr(DP + 0x22C, 0x1B800004u);
    wr(DP + 0x44, (rd(DP + 0x44) & ~0x1Fu) | 5u);          /* how late a line may end, four lanes */
    barrier();
    wr(DP + 0x200, rd(DP + 0x200) | 1u);
    barrier();
    return 1;
}

/* ---- what snd_pcm.c asks for ------------------------------------------------------------------ */
static int bring_up(u64 a);
int uno_snd_port_init(void)
{
    u64 a;
    UINTN old;
#ifndef Q8B_SOUND
    return 0;
#endif
    if (g_up) return 1;
    if (!mapped(SMEM) || !mapped(SMEM_TOC)) { q8b_log("sound: the firmware has not started the audio DSP"); return 0; }
    if (!pages_below_4g(RING_BYTES, &a)) return 0;         /* the DSP's addresses are 32 bits */
    old = tpl_raise();        /* nothing of the firmware's may read the ring meanwhile */
    g_up = bring_up(a);
    tpl_restore(old);
    return g_up;
}

static int bring_up(u64 a)
{
    static const char name[16] = CHANNEL;
    u32 n, i;
    if (!(g_cur = smem_item(478, &n)) || !(g_tx = smem_item(479, &g_txn)) || !(g_rx = smem_item(480, &g_rxn))) {
        q8b_log("sound: the firmware has not started the audio DSP"); return 0;
    }
    /* Has the DSP offered its audio channel? The firmware's client accepted the
     * offer and ignored it, but it is still in the ring, unless minutes of power
     * messages have gone round and over it. The number has always been 3. */
    for (i = 0; i + 24 < g_rxn && !g_rcid; i += 8)
        if ((rd(g_rx + i) & 0xFFFF) == G_OPEN && rd(g_rx + i + 8) == 0x70736461u && rd(g_rx + i + 12) == 0x7070615Fu)
            g_rcid = rd(g_rx + i) >> 16;
    q8b_log("sound: DSP link: rings %x %x, audio channel %d", g_txn, g_rxn, (int)g_rcid);
    if (!g_rcid) g_rcid = 3;
    take_over();
    tx(G_OPEN, LCID, sizeof CHANNEL, name, sizeof CHANNEL);
    if (!wait_for(&g_open, 500)) { q8b_log("sound: the DSP did not open the channel"); return 0; }
    for (i = 0; i < INTENTS; i++) { u32 d[2]; d[0] = MSG_MAX; d[1] = i; tx(G_INTENT, LCID, 1, d, 8); }

    g_ring = (short *)(UINTN)a;
    memset(g_ring, 0, RING_BYTES);
    clean(g_ring, RING_BYTES);
    if (!smmu_open() || !graph_up()) return 0;

    begin(OP_MEM_MAP, OUR_PORT, APM);
    w(3 | (1 << 16)); w(0); w((u32)a); w(DMA_SID); w(RING_BYTES);
    if (!command("memory", 0)) return 0;
    sg_list(OP_GRAPH_PREPARE); if (!command("prepare", 1)) return 0;
    if (!dp_audio()) return 0;
    sg_list(OP_GRAPH_START);   if (!command("start", 1)) return 0;
    for (i = 0; i < BLOCKS; i++) if (!give(i)) return 0;
    g_t = uno_native_rdtsc();
    q8b_log("sound: HDMI is up");
    return 1;
}

short *uno_snd_port_ring(unsigned *frames) { if (frames) *frames = BLOCKS * BLOCK_FRAMES; return g_ring; }

unsigned uno_snd_port_pos(void)
{
    u64 f = (uno_native_rdtsc() - g_t) * 6ull / 125000ull;                /* ns -> frames at 48 kHz */
    if (f >= BLOCK_FRAMES) f = BLOCK_FRAMES - 1;
    return (unsigned)((g_done * BLOCK_FRAMES + (u32)f) % (BLOCKS * BLOCK_FRAMES));
}

void uno_snd_port_kick(void)
{
    u32 i;
    if (!g_up) return;
    clean(g_ring, RING_BYTES);
    pump();
    for (i = 0; i < BLOCKS; i++) {             /* oldest first: they come back in order */
        u32 b = (g_done + i) % BLOCKS;
        if (g_home[b]) { if (!give(b)) break; g_home[b] = 0; }
    }
}

unsigned uno_snd_port_blocks(void) { return g_done; }
