/* q8b/net_snp.c - Ethernet through the firmware, and the network bring-up.
 *
 * The board's two gigabit ports hang off a Toshiba TC956x PCIe bridge whose
 * driver is already in the firmware, published as EFI Simple Network. While
 * UnoDOS stays attached that driver is ours to use, so there is no MAC or PHY
 * code here: SNP moves raw Ethernet frames and net.c does the rest.
 */
#include "q8b.h"
#include "../pc64/net.h"
#include "../pc64/pc64_http.h"
#ifdef Q8B_PCI_TEST
#include "../pc64/e1000e.h"
#else
#include "../pc64/iwlwifi.h"
#include "../pc64/rtwifi.h"
#include "../pc64/mrvlwifi.h"
#endif
#include <string.h>

void uno_pc64_delay_ms(int ms);

typedef struct {
    UINT32 State, HwAddrSize, MediaHdr, MaxPkt, NvSize, NvAcc, RxMask, RxSet, MaxMc, McCnt;
    UINT8 Mc[16][32], Cur[32], Bcast[32], Perm[32];
    UINT8 IfType, MacChg, MultiTx, MediaDet, Media;
} SNP_MODE;
typedef struct SNP {
    UINT64 Rev;
    EFI_STATUS (*Start)(struct SNP *);
    EFI_STATUS (*Stop)(struct SNP *);
    EFI_STATUS (*Initialize)(struct SNP *, UINTN, UINTN);
    void *Reset;
    EFI_STATUS (*Shutdown)(struct SNP *);
    EFI_STATUS (*ReceiveFilters)(struct SNP *, UINT32, UINT32, EFI_BOOLEAN, UINTN, void *);
    void *StationAddress, *Statistics, *McIpToMac, *NvData;
    EFI_STATUS (*GetStatus)(struct SNP *, UINT32 *, void **);
    EFI_STATUS (*Transmit)(struct SNP *, UINTN, UINTN, void *, void *, void *, UINT16 *);
    EFI_STATUS (*Receive)(struct SNP *, UINTN *, UINTN *, void *, void *, void *, UINT16 *);
    EFI_EVENT WaitForPacket;
    SNP_MODE *Mode;
} SNP;

#define SNP_STOPPED      0
#define SNP_STARTED      1
#define SNP_INITIALIZED  2
#define RX_UNICAST       0x01
#define RX_MULTICAST     0x02
#define RX_BROADCAST     0x04

static SNP *g_snp;
static unsigned char g_mac[6];

/* ---- transmit buffers ------------------------------------------------------
 * SNP keeps a transmit buffer until GetStatus hands its address back, so each
 * frame needs storage that outlives the call. A buffer that never comes back
 * is taken again after a second: losing one frame beats losing the link. */
#define NTX   64
#define TXBUF 1536
static unsigned char g_tx[NTX][TXBUF] __attribute__((aligned(64)));
static unsigned long long g_txat[NTX];           /* 0 = free, else ms when sent */

static void tx_reclaim(void)
{
    int guard, i;
    for (guard = 0; guard < NTX; guard++) {
        void *done = 0;
        UINT32 irq = 0;
        if (g_snp->GetStatus(g_snp, &irq, &done) != EFI_SUCCESS || !done) return;
        for (i = 0; i < NTX; i++)
            if (done == (void *)g_tx[i]) { g_txat[i] = 0; break; }
    }
}

static int snp_send(void *ctx, const void *pkt, int len)
{
    unsigned long long now = q8b_ms();
    int i, n = len < 60 ? 60 : len;
    (void)ctx;
    if (!g_snp || len <= 0 || len > 1514) return -1;
    tx_reclaim();
    for (i = 0; i < NTX; i++)
        if (!g_txat[i] || now - g_txat[i] > 1000) break;
    if (i == NTX) return -1;                     /* net.c retransmits */
    memcpy(g_tx[i], pkt, (size_t)len);
    if (len < 60) memset(g_tx[i] + len, 0, (size_t)(60 - len));
    /* header size 0: the frame already carries its Ethernet header */
    if (g_snp->Transmit(g_snp, 0, (UINTN)n, g_tx[i], 0, 0, 0) != EFI_SUCCESS) return -1;
    g_txat[i] = now ? now : 1;
    return len;
}

static int snp_recv(void *ctx, void *pkt, int cap)
{
    static unsigned char buf[2048] __attribute__((aligned(64)));
    UINTN n = sizeof buf;
    (void)ctx;
    if (!g_snp) return 0;
    q8b_watchdog_pet();           /* blocking network waits all come through here */
    if (g_snp->Receive(g_snp, 0, &n, buf, 0, 0, 0) != EFI_SUCCESS || !n) return 0;
    if (n > (UINTN)cap) return 0;                /* drop, do not truncate */
    memcpy(pkt, buf, (size_t)n);
    return (int)n;
}

static int snp_link(void *ctx)
{
    (void)ctx;
    if (!g_snp) return 0;
    tx_reclaim();                                /* GetStatus also refreshes Media */
    return !g_snp->Mode->MediaDet || g_snp->Mode->Media;
}

static uno_nic_t g_nic = { 0, snp_send, snp_recv, snp_link };

/* ---- finding and taking a port --------------------------------------------- */
static int snp_ready(SNP *s)
{
    UINT32 irq = 0;
    if (s->Mode->State == SNP_STOPPED && s->Start(s) != EFI_SUCCESS) return 0;
    if (s->Mode->State == SNP_STARTED && s->Initialize(s, 0, 0) != EFI_SUCCESS) return 0;
    if (s->Mode->State != SNP_INITIALIZED || s->Mode->HwAddrSize != 6) return 0;
    s->GetStatus(s, &irq, 0);
    return !s->Mode->MediaDet || s->Mode->Media;
}

uno_nic_t *q8b_snp_open(void)
{
    static EFI_GUID gSnp = { 0xA19832B9, 0xAC25, 0x11D3,
                             { 0x9A, 0x2D, 0x00, 0x90, 0x27, 0x3f, 0xc1, 0x4d } };
    typedef EFI_STATUS (*OPEN_FN)(EFI_HANDLE, EFI_GUID *, void **, EFI_HANDLE,
                                  EFI_HANDLE, UINT32);
    EFI_BOOT_SERVICES *bs = ((EFI_SYSTEM_TABLE *)uno_pc64_st())->BootServices;
    EFI_HANDLE *h = 0;
    UINTN n = 0, i;
    if (g_snp) return &g_nic;
    if (bs->LocateHandleBuffer(2, &gSnp, 0, &n, &h) != EFI_SUCCESS || !h) return 0;
    for (i = 0; i < n && !g_snp; i++) {
        SNP *s = 0;
        EFI_STATUS r;
        UINT32 want = RX_UNICAST | RX_BROADCAST | RX_MULTICAST;
        if (bs->HandleProtocol(h[i], &gSnp, (void **)&s) != EFI_SUCCESS || !s) continue;
        if (!snp_ready(s)) continue;
        /* EXCLUSIVE evicts the firmware's own network stack, which would
         * otherwise poll the same port and eat our frames. Without the
         * eviction the port still works, just with a competitor. */
        r = ((OPEN_FN)bs->OpenProtocol)(h[i], &gSnp, (void **)&s, q8b_image, 0, 0x20);
        if (r != EFI_SUCCESS) q8b_log("net: port %d not exclusive (0x%llx)", (int)i, r);
        /* the eviction can shut the port down on its way out */
        if (!snp_ready(s)) continue;
        r = s->ReceiveFilters(s, want & s->Mode->RxMask, 0, 0, 0, 0);
        if (r != EFI_SUCCESS) {
            q8b_log("net: port %d filters refused (0x%llx)", (int)i, r);
            continue;
        }
        memcpy(g_mac, s->Mode->Cur, 6);
        g_snp = s;
        q8b_log("net: using firmware port %d of %d", (int)i, (int)n);
    }
    bs->FreePool(h);
    return g_snp ? &g_nic : 0;
}

void q8b_snp_close(void)
{
    int i;
    if (!g_snp) return;
    /* The last reply ("rebooting into ...") is still in the adapter, and
     * Shutdown drops it: without this wait the gate sometimes never saw it. */
    for (i = 0; i < 30; i++) { tx_reclaim(); uno_pc64_delay_ms(10); }
    g_snp->Shutdown(g_snp);
    g_snp->Stop(g_snp);
    g_snp = 0;
}

/* ---- bring-up (pc64_http.c's UNO_NET_BRINGUP_EXTERNAL seam) -----------------
 * The shell calls pc64_net_boot() once; everything that wants the network
 * calls pc64_net_up() first and tries again later on 0. Neither may hold the
 * frame loop for long, so a missing cable costs one look every two seconds and
 * DHCP is finished by the shell's own net_poll() calls. */
/* No cable: is there a Wi-Fi card in the M.2 slot, and a network it knows?
 * Bringing one up holds the frame loop for seconds, so this is tried twice at
 * most; after that the Control Panel's Wi-Fi page is the way to join. */
static uno_nic_t *card_nic(const unsigned char **mac)
{
    static const struct { uno_nic_t *(*nic)(void); const unsigned char *(*mac)(void); } t[] = {
#ifdef Q8B_PCI_TEST
        { e1000e_nic, e1000e_mac },
#else
        { iwl_nic, iwl_mac }, { rtwifi_nic, rtwifi_mac }, { mrvlwifi_nic, mrvlwifi_mac },
#endif
    };
    unsigned i;
    for (i = 0; i < sizeof t / sizeof t[0]; i++) {
        uno_nic_t *n = t[i].nic();
        if (n) { *mac = t[i].mac(); return n; }
    }
    return 0;
}

static int bind_nic(void)
{
    static int looks;
    const unsigned char *mac = g_mac;
    static int bound;
    static unsigned long long next;
    uno_nic_t *nic;
    if (bound) return 1;
    if (next && q8b_ms() < next) return 0;
    nic = q8b_snp_open();
    if (!nic && (looks == 3 || looks == 15)) {     /* a cable gets 6 s to come up first */
        nic = card_nic(&mac);
        if (nic) q8b_log("net: using the card in the M.2 slot");
    }
    looks++;
    next = q8b_ms() + 2000;
    if (!nic) return 0;
    net_init(nic, mac);
    net_dhcp_start();
    bound = 1;
    return 1;
}

int pc64_net_up(void)
{
    static int waits = 400;       /* 2 s in total, spent once, on the first lease */
    if (!bind_nic()) return 0;
    while (waits > 0 && !net_dhcp_done()) {
        waits--;
        net_poll();
        uno_pc64_delay_ms(5);
    }
    return net_dhcp_done();
}

int pc64_net_boot(void) { q8b_net_started(); return pc64_net_up(); }
