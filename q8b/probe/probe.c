/* q8b/probe/probe.c - ask the Q8B's firmware what it offers, log it, go home.
 *
 * Writes \PROBE.TXT on the volume it was loaded from, then sets BootNext to the
 * entry called "Windows Boot Manager" and resets. Two guards keep a headless
 * board reachable: the firmware watchdog stays armed, and a run marker
 * (\PROBE.RAN) makes any second run return an error at once, so the boot
 * manager falls through to the internal disk instead of looping here.
 */
#include "../../pc64/uefi.h"
#include <stdarg.h>

typedef struct { UINT16 Year; UINT8 Mon, Day, H, M, S, P1; UINT32 Ns; short Tz; UINT8 Dl, P2; } ETIME;
typedef struct {
    UINT8 Hdr[24];
    EFI_STATUS (*GetTime)(ETIME *, void *);
    void *SetTime, *GetWake, *SetWake, *SetVam, *ConvPtr;
    EFI_STATUS (*GetVariable)(CHAR16 *, EFI_GUID *, UINT32 *, UINTN *, void *);
    void *GetNextVar;
    EFI_STATUS (*SetVariable)(CHAR16 *, EFI_GUID *, UINT32, UINTN, void *);
    void *Mono;
    void (*ResetSystem)(int, EFI_STATUS, UINTN, void *);
} RTS;
typedef struct EFILE EFILE;
struct EFILE {
    UINT64 Rev;
    EFI_STATUS (*Open)(EFILE *, EFILE **, CHAR16 *, UINT64, UINT64);
    EFI_STATUS (*Close)(EFILE *);
    void *Delete;
    EFI_STATUS (*Read)(EFILE *, UINTN *, void *);
    EFI_STATUS (*Write)(EFILE *, UINTN *, void *);
    void *GetPos, *SetPos, *GetInfo, *SetInfo;
    EFI_STATUS (*Flush)(EFILE *);
};
typedef struct SFS { UINT64 Rev; EFI_STATUS (*OpenVolume)(struct SFS *, EFILE **); } SFS;
typedef struct {
    UINT32 Rev; EFI_HANDLE Parent; void *St; EFI_HANDLE Dev; void *Path; void *Rsv;
    UINT32 LoSize; void *Lo; void *Base; UINT64 Size; int Code, Data; void *Unload;
} LIMG;
typedef struct { UINT8 Type, Sub, Len[2]; } DP;

typedef struct {
    UINT32 State, HwAddrSize, MediaHdr, MaxPkt, NvSize, NvAcc, RxMask, RxSet, MaxMc, McCnt;
    UINT8 Mc[16][32]; UINT8 Cur[32], Bcast[32], Perm[32];
    UINT8 IfType, MacChg, MultiTx, MediaDet, Media;
} SNPMODE;
typedef struct SNP {
    UINT64 Rev;
    EFI_STATUS (*Start)(struct SNP *); EFI_STATUS (*Stop)(struct SNP *);
    EFI_STATUS (*Initialize)(struct SNP *, UINTN, UINTN);
    void *Reset; EFI_STATUS (*Shutdown)(struct SNP *);
    EFI_STATUS (*RxFilters)(struct SNP *, UINT32, UINT32, EFI_BOOLEAN, UINTN, void *);
    void *StAddr, *Stats, *McIp, *Nv;
    EFI_STATUS (*GetStatus)(struct SNP *, UINT32 *, void **);
    EFI_STATUS (*Transmit)(struct SNP *, UINTN, UINTN, void *, void *, void *, UINT16 *);
    EFI_STATUS (*Receive)(struct SNP *, UINTN *, UINTN *, void *, void *, void *, UINT16 *);
    EFI_EVENT Wait; SNPMODE *Mode;
} SNP;

typedef struct PCIIO {
    void *PollMem, *PollIo;
    EFI_STATUS (*MemRead)(struct PCIIO *, int, UINT8, UINT64, UINTN, void *);
    void *MemWrite, *IoRead, *IoWrite;
    EFI_STATUS (*CfgRead)(struct PCIIO *, int, UINT32, UINTN, void *);
    void *CfgWrite, *Copy, *Map, *Unmap, *AllocBuf, *FreeBuf, *FlushB;
    EFI_STATUS (*GetLocation)(struct PCIIO *, UINTN *, UINTN *, UINTN *, UINTN *);
    EFI_STATUS (*Attributes)(struct PCIIO *, int, UINT64, UINT64 *);
    void *GetBar, *SetBar; UINT64 RomSize; void *Rom;
} PCIIO;
typedef struct { UINT32 Id; UINT8 Removable, Present, LogPart, Ro, Wc; UINT32 Bs, Align; UINT64 Last; } BMEDIA;
typedef struct { UINT64 Rev; BMEDIA *M; } BLKIO;

static EFI_SYSTEM_TABLE *ST; static EFI_BOOT_SERVICES *BS; static RTS *RT;
static EFILE *F;

void *memset(void *d, int c, UINTN n) { UINT8 *p = d; while (n--) *p++ = (UINT8)c; return d; }
void *memcpy(void *d, const void *s, UINTN n) { UINT8 *p = d; const UINT8 *q = s; while (n--) *p++ = *q++; return d; }

static void out(const char *s, int n)
{
    CHAR16 w[400]; int i, k = 0; UINTN z = (UINTN)n;
    if (F) { F->Write(F, &z, (void *)s); F->Flush(F); }
    for (i = 0; i < n && k < 396; i++) { if (s[i] == '\n') w[k++] = '\r'; w[k++] = (CHAR16)(UINT8)s[i]; }
    w[k] = 0; if (ST->ConOut) ST->ConOut->OutputString(ST->ConOut, w);
}
/* %s, %S (char16), %u and %x (both 64-bit), %m (6-byte MAC) */
static void p(const char *f, ...)
{
    char b[400]; int n = 0; va_list a; va_start(a, f);
    for (; *f && n < 360; f++) {
        if (*f != '%') { b[n++] = *f; continue; }
        f++;
        if (*f == 's') { const char *s = va_arg(a, const char *); while (*s && n < 360) b[n++] = *s++; }
        else if (*f == 'S') { CHAR16 *s = va_arg(a, CHAR16 *); while (s && *s && n < 360) { b[n++] = *s < 128 ? (char)*s : '?'; s++; } }
        else if (*f == 'm') { UINT8 *m = va_arg(a, UINT8 *); int i; for (i = 0; i < 6; i++) { b[n++] = "0123456789abcdef"[m[i] >> 4]; b[n++] = "0123456789abcdef"[m[i] & 15]; if (i < 5) b[n++] = ':'; } }
        else { UINT64 v = va_arg(a, UINT64); char t[24]; int k = 0, base = *f == 'x' ? 16 : 10;
               do { t[k++] = "0123456789abcdef"[v % base]; v /= base; } while (v); while (k) b[n++] = t[--k]; }
    }
    va_end(a); out(b, n);
}
#define U(x) ((UINT64)(x))

static EFI_GUID gLI = {0x5B1B31A1,0x9562,0x11d2,{0x8E,0x3F,0x00,0xA0,0xC9,0x69,0x72,0x3B}};
static EFI_GUID gFS = {0x964e5b22,0x6459,0x11d2,{0x8e,0x39,0x00,0xa0,0xc9,0x69,0x72,0x3b}};
static EFI_GUID gVar = {0x8BE4DF61,0x93CA,0x11d2,{0xAA,0x0D,0x00,0xE0,0x98,0x03,0x2B,0x8C}};
static EFI_GUID gSnp = {0xA19832B9,0xAC25,0x11D3,{0x9A,0x2D,0x00,0x90,0x27,0x3f,0xc1,0x4d}};
static EFI_GUID gPci = {0x4cf5b200,0x68b8,0x4ca5,{0x9e,0xec,0xb2,0x3e,0x3f,0x50,0x02,0x9a}};
static EFI_GUID gBlk = {0x964e5b21,0x6459,0x11d2,{0x8e,0x39,0x00,0xa0,0xc9,0x69,0x72,0x3b}};
static EFI_GUID gDp  = {0x09576e91,0x6d3f,0x11d2,{0x8e,0x39,0x00,0xa0,0xc9,0x69,0x72,0x3b}};
static EFI_GUID gGopG = EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID, gKx = EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL_GUID;
static EFI_GUID gSp = EFI_SIMPLE_POINTER_PROTOCOL_GUID, gAp = EFI_ABSOLUTE_POINTER_PROTOCOL_GUID, gUsb = EFI_USB_IO_PROTOCOL_GUID;
static struct { const char *n; EFI_GUID g; } named[] = {
    {"SNP",    {0xA19832B9,0xAC25,0x11D3,{0x9A,0x2D,0x00,0x90,0x27,0x3f,0xc1,0x4d}}},
    {"MNP-SB", {0xF36FF770,0xA7E1,0x42CF,{0x9E,0xD2,0x56,0xF0,0xF2,0x71,0xF4,0x4C}}},
    {"DHCP4-SB",{0x9D9A39D8,0xBD42,0x4A73,{0xA4,0xD5,0x8E,0xE9,0x4B,0xE1,0x13,0x80}}},
    {"TCP4-SB",{0x00720665,0x67EB,0x4A99,{0xBA,0xF7,0xD3,0xC3,0x3A,0x1C,0x7C,0xC9}}},
    {"PXE-BC", {0x03C4E603,0xAC28,0x11D3,{0x9A,0x2D,0x00,0x90,0x27,0x3F,0xC1,0x4D}}},
    {"NII31",  {0x1ACED566,0x76ED,0x4218,{0xBC,0x81,0x76,0x7F,0x1F,0x97,0x7A,0x89}}},
    {"PciIo",  {0x4cf5b200,0x68b8,0x4ca5,{0x9e,0xec,0xb2,0x3e,0x3f,0x50,0x02,0x9a}}},
    {"PciRootBridge",{0x2F707EBB,0x4A1A,0x11D4,{0x9A,0x38,0x00,0x90,0x27,0x3F,0xC1,0x4D}}},
    {"UsbIo",  EFI_USB_IO_PROTOCOL_GUID},
    {"Usb2Hc", {0x3E745226,0x9818,0x45B6,{0xA2,0xAC,0xD7,0xCD,0x0E,0x8B,0xA2,0xBC}}},
    {"DriverBinding",{0x18A031AB,0xB443,0x4D1A,{0xA5,0xC0,0x0C,0x09,0x26,0x1E,0x9F,0x71}}},
    {"Rng",    {0x3152BCA5,0xEADE,0x433D,{0x86,0x2E,0xC0,0x1C,0xDC,0x29,0x1F,0x44}}},
};

static UINTN handles(EFI_GUID *g, EFI_HANDLE **h)
{ UINTN n = 0; *h = 0; if (BS->LocateHandleBuffer(EFI_LOCATE_BY_PROTOCOL, g, 0, &n, h)) return 0; return n; }
static void dpath(EFI_HANDLE h)
{
    DP *d; int g = 0;
    if (BS->HandleProtocol(h, &gDp, (void **)&d)) { p(" dp=none"); return; }
    p(" dp=");
    while (d->Type != 0x7f && g++ < 16) {
        int l = d->Len[0] | d->Len[1] << 8, i; UINT8 *q = (UINT8 *)d;
        p("%x/%x[", U(d->Type), U(d->Sub));
        for (i = 4; i < l && i < 24; i++) p("%x%x", U(q[i] >> 4), U(q[i] & 15));
        p("]"); if (l < 4) break; d = (DP *)(q + l);
    }
}

static int win_bootnext(void)
{
    UINT16 ord[64]; UINTN n = sizeof ord; UINT32 at; int i, win = -1; EFI_STATUS s;
    UINT16 cur; UINTN cn = 2; static UINT8 v[4096];
    if (!RT->GetVariable(L"BootCurrent", &gVar, &at, &cn, &cur)) p("BootCurrent %x\n", U(cur));
    s = RT->GetVariable(L"BootOrder", &gVar, &at, &n, ord);
    p("BootOrder st=%x n=%u:", s, U(n / 2)); if (s) { p("\n"); return -1; }
    for (i = 0; i < (int)(n / 2); i++) p(" %x", U(ord[i]));
    p("\n");
    for (i = 0; i < 64; i++) {
        UINTN z = sizeof v; CHAR16 nm[9] = L"Boot0000"; CHAR16 *d; const char *w = "Windows Boot Manager"; int k;
        nm[6] = "0123456789ABCDEF"[i >> 4]; nm[7] = "0123456789ABCDEF"[i & 15];
        if (RT->GetVariable(nm, &gVar, &at, &z, v)) continue;
        d = (CHAR16 *)(v + 6);
        p("  %S attr=%x len=%u \"%S\"\n", nm, U(*(UINT32 *)v), U(z), d);
        for (k = 0; w[k] && d[k] == (CHAR16)w[k]; k++) {}
        if (!w[k] && win < 0) win = i;
    }
    return win;
}

static void snp_test(void)
{
    EFI_HANDLE *h; UINTN n = handles(&gSnp, &h), i;
    static UINT8 rx[2048], tx[64];
    for (i = 0; i < n; i++) {
        SNP *s; EFI_STATUS r; int t, got = 0, sent = 0;
        if (BS->HandleProtocol(h[i], &gSnp, (void **)&s)) continue;
        p("SNP%u state=%u mac=%m maxpkt=%u mediadet=%u media=%u multitx=%u rxmask=%x", i, U(s->Mode->State), s->Mode->Cur,
          U(s->Mode->MaxPkt), U(s->Mode->MediaDet), U(s->Mode->Media), U(s->Mode->MultiTx), U(s->Mode->RxMask));
        dpath(h[i]); p("\n");
        if (s->Mode->State == 0) { r = s->Start(s); p("  start=%x\n", r); }
        if (s->Mode->State != 2) { r = s->Initialize(s, 0, 0); p("  init=%x\n", r); if (r) continue; }
        r = s->RxFilters(s, 0x0D & s->Mode->RxMask, 0, 0, 0, 0); p("  filters=%x set=%x\n", r, U(s->Mode->RxSet));
        for (t = 0; t < 40 && !s->Mode->Media; t++) { UINT32 is; s->GetStatus(s, &is, 0); BS->Stall(100000); }
        p("  media=%u after %u00 ms\n", U(s->Mode->Media), U(t));
        memset(tx, 0, sizeof tx); memset(tx, 0xff, 6); memcpy(tx + 6, s->Mode->Cur, 6);
        tx[12] = 8; tx[13] = 6; tx[15] = 1; tx[16] = 8; tx[18] = 6; tx[19] = 4; tx[21] = 1;
        memcpy(tx + 22, s->Mode->Cur, 6); tx[38] = 192; tx[39] = 168; tx[40] = 2; tx[41] = 1;
        for (t = 0; t < 4000; t++) {
            UINTN z = sizeof rx, hd = 0; UINT32 is; void *tb = 0;
            if (t % 1000 == 0) { r = s->Transmit(s, 0, 60, tx, 0, 0, 0); p("  tx=%x\n", r); if (!r) sent++; }
            s->GetStatus(s, &is, &tb); if (tb) p("  tx done\n");
            r = s->Receive(s, &hd, &z, rx, 0, 0, 0);
            if (!r) { if (got++ < 6) p("  rx %u from %m type %x %x\n", U(z), rx + 6, U(rx[12]), U(rx[13])); }
            BS->Stall(1000);
        }
        p("  sent %u, received %u frames in ~4 s\n", U(sent), U(got));
    }
}

EFI_STATUS efi_main(EFI_HANDLE ih, EFI_SYSTEM_TABLE *st)
{
    LIMG *li; SFS *fs; EFILE *root, *m; EFI_HANDLE *h; UINTN n, i; UINT64 r, e; int win;
    ST = st; BS = st->BootServices; RT = st->RuntimeServices;
    BS->SetWatchdogTimer(120, 0x10000, 0, 0);
    if (BS->HandleProtocol(ih, &gLI, (void **)&li) || BS->HandleProtocol(li->Dev, &gFS, (void **)&fs) || fs->OpenVolume(fs, &root))
        return EFI_NOT_FOUND;
    if (!root->Open(root, &m, L"PROBE.RAN", 1, 0)) return EFI_NOT_FOUND;
    if (root->Open(root, &m, L"PROBE.RAN", 0x8000000000000003ULL, 0)) return EFI_NOT_FOUND;
    m->Close(m);
    if (root->Open(root, &F, L"PROBE.TXT", 0x8000000000000003ULL, 0)) F = 0;

    p("fw \"%S\" rev %x, UEFI %x\n", st->FirmwareVendor, U(st->FirmwareRevision), U(st->Hdr.Revision));
    __asm__ volatile("mrs %0, CurrentEL" : "=r"(e)); e = (e >> 2) & 3; p("CurrentEL %u", e);
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(r)); p(" cntfrq %u", r);
    if (e == 2) __asm__ volatile("mrs %0, sctlr_el2" : "=r"(r)); else __asm__ volatile("mrs %0, sctlr_el1" : "=r"(r));
    p(" sctlr %x\n", r);
    { ETIME t; memset(&t, 0, sizeof t); r = RT->GetTime(&t, 0);
      p("GetTime st=%x %u-%u-%u %u:%u:%u\n", r, U(t.Year), U(t.Mon), U(t.Day), U(t.H), U(t.M), U(t.S)); }
    for (i = 0; i < sizeof named / sizeof named[0]; i++) p("%s x%u  ", named[i].n, U(handles(&named[i].g, &h)));
    p("\n");
    /* Bind everything, then count again: what appears only now needs the sweep. */
    n = 0; if (!BS->LocateHandleBuffer(EFI_LOCATE_ALL_HANDLES, 0, 0, &n, &h)) for (i = 0; i < n; i++) BS->ConnectController(h[i], 0, 0, 1);
    p("after connect-all over %u handles:\n", n);
    for (i = 0; i < sizeof named / sizeof named[0]; i++) p("%s x%u  ", named[i].n, U(handles(&named[i].g, &h)));
    p("\n");

    n = handles(&gGopG, &h); p("GOP x%u\n", n);
    for (i = 0; i < n; i++) { EFI_GRAPHICS_OUTPUT_PROTOCOL *g; UINT32 k;
        if (BS->HandleProtocol(h[i], &gGopG, (void **)&g)) continue;
        p(" mode %u/%u fb=%x size=%x\n", U(g->Mode->Mode), U(g->Mode->MaxMode), g->Mode->FrameBufferBase, g->Mode->FrameBufferSize);
        for (k = 0; k < g->Mode->MaxMode && k < 16; k++) { UINTN z; EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *mi;
            if (!g->QueryMode(g, k, &z, &mi)) p("  m%u %ux%u fmt=%u stride=%u\n", U(k), U(mi->HorizontalResolution), U(mi->VerticalResolution), U(mi->PixelFormat), U(mi->PixelsPerScanLine)); } }
    p("TextInEx x%u ", handles(&gKx, &h)); p("SimplePtr x%u ", handles(&gSp, &h)); p("AbsPtr x%u\n", handles(&gAp, &h));
    n = handles(&gUsb, &h);
    for (i = 0; i < n; i++) { EFI_USB_IO_PROTOCOL *u; EFI_USB_DEVICE_DESCRIPTOR d; EFI_USB_INTERFACE_DESCRIPTOR f;
        if (BS->HandleProtocol(h[i], &gUsb, (void **)&u)) continue;
        if (!u->UsbGetDeviceDescriptor(u, &d) && !u->UsbGetInterfaceDescriptor(u, &f))
            p(" usb %x:%x if class %x/%x/%x\n", U(d.IdVendor), U(d.IdProduct), U(f.InterfaceClass), U(f.InterfaceSubClass), U(f.InterfaceProtocol)); }
    n = handles(&gPci, &h);
    for (i = 0; i < n; i++) { PCIIO *c; UINT32 cf[16]; UINTN sg = 0, b = 0, dv = 0, fn = 0; UINT64 at = 0;
        if (BS->HandleProtocol(h[i], &gPci, (void **)&c)) continue;
        c->GetLocation(c, &sg, &b, &dv, &fn); c->CfgRead(c, 2, 0, 16, cf); c->Attributes(c, 0, 0, &at);
        p(" pci %x:%x:%x.%x id=%x class=%x cmd=%x attr=%x bars %x %x %x %x %x %x\n", sg, b, dv, fn, U(cf[0]), U(cf[2] >> 8), U(cf[1]), at,
          U(cf[4]), U(cf[5]), U(cf[6]), U(cf[7]), U(cf[8]), U(cf[9])); }
    n = handles(&gBlk, &h);
    for (i = 0; i < n; i++) { BLKIO *b; if (BS->HandleProtocol(h[i], &gBlk, (void **)&b)) continue;
        p(" blk part=%u rem=%u present=%u bs=%u blocks=%u\n", U(b->M->LogPart), U(b->M->Removable), U(b->M->Present), U(b->M->Bs), b->M->Last + 1); }
    for (i = 0; i < st->NumberOfTableEntries; i++) { EFI_GUID *g = &st->ConfigurationTable[i].VendorGuid;
        p(" cfgtable %x-%x-%x @%x\n", U(g->Data1), U(g->Data2), U(g->Data3), U(st->ConfigurationTable[i].VendorTable)); }
    snp_test();
    win = win_bootnext();
    if (win >= 0) { UINT16 v = (UINT16)win; r = RT->SetVariable(L"BootNext", &gVar, 7, 2, &v); p("BootNext=%x st=%x\n", U(win), r); }
    else p("no Windows entry found\n");
    p("END\n");
    if (F) F->Close(F);
    root->Close(root);
    BS->Stall(3000000);
    RT->ResetSystem(0, 0, 0, 0);
    return EFI_NOT_FOUND;
}
