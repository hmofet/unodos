/* q8b/adsp.c - sound, through the SoC's audio DSP, out of the HDMI port.
 *
 * The CPU cannot reach this board's audio hardware: the audio block is not even
 * mapped. The audio DSP owns it, and the board's firmware has already started
 * that DSP (it also runs USB-C power delivery), so no DSP firmware is loaded or
 * shipped here. This file only talks to it, in two layers:
 *
 *   GLINK   the link to the DSP: named channels, and receive buffers
 *           ("intents") that each side offers before the other may send.
 *           The firmware runs it and offers it as a protocol.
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
 * NEVER TOUCH THE LINK'S RINGS DIRECTLY. The first version did, with the
 * firmware's doorbell masked, and the whole machine froze within a minute, both
 * times, until the power was cut. The exact cause is not known. The firmware's
 * link code does loop forever when one of its own checks fails.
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

static EFI_BOOT_SERVICES *bs(void) { return ((EFI_SYSTEM_TABLE *)uno_pc64_st())->BootServices; }
static int pages_below_4g(u32 bytes, u64 *a)
{
    *a = 0xFFFFFFFFull;                        /* type 1: at most this address */
    return ((EFI_STATUS (*)(int, int, UINTN, u64 *))bs()->AllocatePages)(1, 2, (bytes + 4095) / 4096, a) == EFI_SUCCESS;
}

/* ---- the firmware's GLINK service --------------------------------------------------
 * Undocumented; the layout was worked out from how the firmware's own USB-C
 * driver uses it (BIOS 6.0.260923). Every call also returns a link status, 0 for
 * success, through its last argument. */
typedef void *GCH;
typedef struct {
    const char *transport, *remote, *name;
    u32 options; const void *priv;
    void (*rx)(GCH, const void *priv, const void *pkt, const void *data, UINTN n, UINTN intent);
    void *rx_vector, *rx_trace;
    void (*tx_done)(GCH, const void *priv, const void *pkt, const void *data, UINTN n);
    void (*state)(GCH, const void *priv, int event);
    void *more[8];                             /* optional: 0 = the service's defaults */
} GCFG;                                        /* 0x90 bytes */
typedef struct {
    u64 version;
    void *link_watch, *link_unwatch;
    EFI_STATUS (*open)(GCFG *, GCH *, int *);
    EFI_STATUS (*close)(GCH, int *);
    EFI_STATUS (*tx)(GCH, const void *pkt, const void *data, UINTN n, u32 options, int *);
    void *txv;
    EFI_STATUS (*offer)(GCH, const void *pkt, UINTN n, int *);
    EFI_STATUS (*rx_done)(GCH, const void *data, int reuse, int *);
    void *signals[6], *link_poll;
    EFI_STATUS (*poll)(GCH, int *);
} GLINK;
#define GLINK_VERSION 0x10001u
_Static_assert(sizeof(GCFG) == 0x90 && __builtin_offsetof(GCFG, state) == 0x48 &&
               __builtin_offsetof(GLINK, rx_done) == 0x40 && __builtin_offsetof(GLINK, poll) == 0x80,
               "the firmware's layout");

#define INTENTS  16u
#define MSG_MAX  512u
#define SLOTS    32u
static GLINK *g_gl;
static GCH    g_ch;
static volatile int g_event = -1;              /* 0 connected, 1 closed, 2 the DSP left */

/* Callbacks may come from the firmware's interrupt: copy, and nothing else. */
static struct { const void *ptr; u32 n, w[MSG_MAX / 4]; } g_in[SLOTS];
static volatile u32 g_in_put, g_in_get;
static struct { volatile int busy; u32 w[MSG_MAX / 4]; } g_out[SLOTS];
static const u32 *g_msg;
static u32 g_msglen;
static void on_message(void);                  /* a block came back, or an answer */

static void cb_rx(GCH c, const void *priv, const void *pkt, const void *data, UINTN n, UINTN intent)
{
    u32 i = g_in_put % SLOTS;
    (void)c; (void)priv; (void)pkt; (void)intent;
    if (g_in_put - g_in_get >= SLOTS) return;  /* cannot happen: the DSP has INTENTS buffers */
    g_in[i].ptr = data;
    g_in[i].n = n > MSG_MAX ? 0 : (u32)n;
    memcpy(g_in[i].w, data, g_in[i].n);
    barrier();
    g_in_put++;
}
static void cb_tx_done(GCH c, const void *priv, const void *pkt, const void *data, UINTN n)
{
    (void)c; (void)priv; (void)data; (void)n;
    *(volatile int *)(UINTN)pkt = 0;
}
static void cb_state(GCH c, const void *priv, int event) { (void)c; (void)priv; g_event = event; }

static void pump(void)
{
    int r = 0;
    if (!g_ch) return;
    g_gl->poll(g_ch, &r);
    while (g_in_get != g_in_put) {
        u32 i = g_in_get % SLOTS;
        barrier();
        g_gl->rx_done(g_ch, g_in[i].ptr, 1, &r);
        g_msg = g_in[i].w; g_msglen = g_in[i].n;
#ifdef ADSP_TRACE
        if (g_msg[5] != 0x05001004u /* EV_WRITE_DONE */)
            q8b_log("dsp says %x to %x: %x %x (%d bytes)", g_msg[5], g_msg[3], g_msg[6], g_msg[7], (int)g_msglen);
        else if (g_in_get % 64 == 0)
            q8b_log("block done: %x %x %x %x %x %x %x %x", g_msg[6], g_msg[7], g_msg[8], g_msg[9], g_msg[10], g_msg[11], g_msg[12], g_msg[13]);
#endif
        on_message();
        g_in_get++;
    }
}

static int wait_for(const volatile int *flag, int want, int ms)
{
    u64 end = q8b_ms() + (u64)ms;
    while (*flag != want && q8b_ms() < end) pump();
    return *flag == want;
}

/* Options stay 0: then "the DSP has offered no buffer" (-5) is an answer. With
 * any other value the service waits for one, without a time limit. */
static int send_msg(const void *m, u32 n, int ms)
{
    u64 end = q8b_ms() + (u64)ms;
    int i, r = 0;
    for (;;) {
        for (i = 0; i < (int)SLOTS && g_out[i].busy; i++) ;
        if (i < (int)SLOTS && g_event == 0) {
            memcpy(g_out[i].w, m, n);
            g_out[i].busy = 1;
            r = 0;
            if (g_gl->tx(g_ch, (const void *)(UINTN)&g_out[i].busy, g_out[i].w, n, 0, &r) == EFI_SUCCESS && !r) return 1;
            g_out[i].busy = 0;
        }
        if (q8b_ms() >= end) { q8b_log("sound: cannot send (%d)", r); return 0; }
        pump();
    }
}

/* Also the proof that this is the board: nothing below may touch a hardware
 * register before it says yes. */
static int link_find(void)
{
    static EFI_GUID id = { 0x3BFCF64D, 0x00CD, 0x41CB, { 0xBE, 0xA5, 0xA7, 0x6C, 0x3A, 0x24, 0x3D, 0xED } };
    EFI_HANDLE *h = 0;
    UINTN n = 0;
    if (bs()->LocateHandleBuffer(2, &id, 0, &n, &h) != EFI_SUCCESS || !h) {
        q8b_log("sound: the firmware has no DSP link"); return 0;
    }
    if (bs()->HandleProtocol(h[0], &id, (void **)&g_gl) != EFI_SUCCESS) g_gl = 0;
    bs()->FreePool(h);
    if (!g_gl || g_gl->version != GLINK_VERSION) { q8b_log("sound: unknown DSP link version"); return 0; }
    return 1;
}

static int link_open(void)
{
    static GCFG cfg;
    u32 i;
    int r = 0;
    cfg.transport = "SMEM"; cfg.remote = "lpass"; cfg.name = "adsp_apps";
    cfg.rx = cb_rx; cfg.tx_done = cb_tx_done; cfg.state = cb_state;
    if (g_gl->open(&cfg, &g_ch, &r) != EFI_SUCCESS || r || !g_ch) {
        g_ch = 0; q8b_log("sound: the audio channel does not open (%d)", r); return 0;
    }
    if (!wait_for(&g_event, 0, 1000)) { q8b_log("sound: the DSP does not answer on the audio channel"); return 0; }
    for (i = 0; i < INTENTS; i++)
        if (g_gl->offer(g_ch, &g_in[0], MSG_MAX, &r) != EFI_SUCCESS || r) {
            q8b_log("sound: buffer %d refused (%d)", (int)i, r); return 0;
        }
    return 1;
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
#define OP_GRAPH_STOP    0x01001003u
#define OP_GRAPH_CLOSE   0x01001004u
#define OP_STATE         0x01001021u
#define OP_SET_CFG       0x01001006u
#define OP_MEM_MAP       0x0100100Cu
#define OP_WRITE         0x0400100Au
#define RSP_RESULT       0x02001005u
#define RSP_STATE        0x02001007u
#define RSP_MEM_MAP      0x02001001u
#define EV_WRITE_DONE    0x05001004u

static u32 g_p[128], g_want, g_status, g_memh;
static int g_pn, g_param;
static volatile int g_answered;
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
    if (!wait_for(&g_answered, 1, 1000)) { q8b_log("sound: %s: no answer", what); return 0; }
    if (g_status) { q8b_log("sound: %s: error %x", what, g_status); return 0; }
    return 1;
}

static void sg_list(u32 op) { begin(op, APM, APM); params(); param(APM, 0x08001005u); w(1); w(SG); }
static void prop(u32 id, u32 v) { w(id); w(4); w(v); }
static void container(u32 id, u32 type)
{ w(id); w(4); w(0x08001011u); w(8); w(1); w(type); prop(0x08001012u, 1); prop(0x08001013u, 0x2000); prop(0x08001014u, 2); }
static void ports(u32 iid, u32 in, u32 out) { w(iid); w(1); w(0x08001015u); w(8); w(in); w(out); }

static int g_graph;                            /* the DSP holds our graph */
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
    g_graph = 1;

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
    case RSP_STATE:
        if (g_want == OP_STATE) { g_status = !g_msg[6]; g_answered = 1; }
        break;
    case RSP_MEM_MAP: g_memh = g_msg[6]; g_answered = 1; break;
    }
}

/* Let stream 0xC01 through the SMMU. The firmware leaves it out of the stream
 * table, and unlisted streams are refused. The table has a "bypass" type, but
 * the hypervisor turns a write of it into "refuse". So the stream is sent to
 * the last context bank we can reach, which nobody uses, with translation
 * switched off there: addresses come out as they went in. */
#define SMMU 0x15000000u
static int smmu_open(void)
{
    u32 n, i, id1, page, bank, pages, slot = ~0u, s2;
    u64 cb;
    if (!mapped(SMMU)) return 0;
    id1 = rd(SMMU + 0x24);
    page = (id1 >> 31) ? 65536 : 4096;
    pages = 2u << ((id1 >> 28) & 7);
    /* the firmware maps 80 of the 110 banks, and uses the first few itself */
    for (bank = (id1 & 0xFF) - 1; bank > 15 && !mapped(SMMU + (u64)(pages + bank) * page); bank--) ;
    if (bank <= 15) { q8b_log("sound: no SMMU bank to use"); return 0; }
    cb = SMMU + (u64)(pages + bank) * page;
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
    static const u8 late[4] = { 14, 8, 8, 5 };             /* by lanes - 1 */
    unsigned i, lanes = (rd(DP + 8) >> 4) & 3;
    for (i = 0; i < sizeof t / sizeof t[0]; i++) wr(DP + t[i].reg, t[i].v);
    wr(DP + 0x228, rd(DP + 0x228) | 0x00100066u);          /* send those five        */
    wr(DP + 0x22C, 0x1B800004u);
    wr(DP + 0x44, (rd(DP + 0x44) & ~0x1Fu) | late[lanes]);  /* how late a line may end */
    barrier();
    wr(DP + 0x200, rd(DP + 0x200) | 1u);
    barrier();
    q8b_log("sound: HDMI carries %d lanes", (int)lanes + 1);
    return 1;
}

/* ---- what snd_pcm.c asks for ------------------------------------------------------------------ */
static int bring_up(void)
{
    u64 a;
    u32 i;
    if (!link_find()) return 0;
    if (!mapped(DP) || !(rd(DP) & 1)) { q8b_log("sound: no picture on HDMI, so no sound"); return 0; }
    if (!link_open()) return 0;
    begin(OP_STATE, APM, APM);
    if (!command("DSP state", 0)) return 0;
    if (!pages_below_4g(RING_BYTES, &a)) return 0;         /* the DSP's addresses are 32 bits */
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

int uno_snd_port_init(void)
{
    static int tried;
    if (tried) return g_up;
    tried = 1;
    g_up = bring_up();
    if (!g_up) uno_snd_port_stop();
    return g_up;
}

/* Before a reset: the DSP must not go on reading memory that is no longer ours. */
void uno_snd_port_stop(void)
{
    int r = 0;
    g_up = 0;
    if (!g_ch) return;
    if (g_event == 0 && g_graph) {
        sg_list(OP_GRAPH_STOP);  command("stop", 1);
        sg_list(OP_GRAPH_CLOSE); command("close", 1);
        g_graph = 0;
    }
    g_gl->close(g_ch, &r);
    if (!wait_for(&g_event, 1, 500)) q8b_log("sound: the audio channel did not close (%d)", r);
    g_ch = 0;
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
