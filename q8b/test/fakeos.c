/* q8b/test/fakeos.c - the "other systems" for the emulator gate.
 *
 * ROLE_SETUP writes three firmware entries the way the real board has them
 * ("Windows Boot Manager", "Radxa OS", "UnoDOS", in that boot order), asks for
 * UnoDOS once, and resets. The other two roles print their name and power off,
 * so the gate can see which system a `bootto` really reached.
 */
#include "../../pc64/uefi.h"

typedef EFI_STATUS (*SETV)(CHAR16 *, EFI_GUID *, UINT32, UINTN, void *);
typedef struct { UINT8 Hdr[24]; void *time[4], *virt[2]; void *GetVar, *GetNext; SETV SetVar;
                 void *Mono; void (*Reset)(int, EFI_STATUS, UINTN, void *); } RT;
typedef struct { UINT32 Rev; EFI_HANDLE Parent; void *St; EFI_HANDLE Dev; } LI;

static EFI_SYSTEM_TABLE *ST;
static EFI_GUID gv = { 0x8BE4DF61, 0x93CA, 0x11d2, { 0xAA,0x0D,0x00,0xE0,0x98,0x03,0x2B,0x8C } };
static EFI_GUID gLi = { 0x5b1b31a1, 0x9562, 0x11d2, { 0x8e,0x3f,0x00,0xa0,0xc9,0x69,0x72,0x3b } };
static EFI_GUID gDp = { 0x09576e91, 0x6d3f, 0x11d2, { 0x8e,0x39,0x00,0xa0,0xc9,0x69,0x72,0x3b } };
static EFI_GUID gFs = { 0x964e5b22, 0x6459, 0x11d2, { 0x8e,0x39,0x00,0xa0,0xc9,0x69,0x72,0x3b } };

void *memset(void *d, int c, UINTN n) { UINT8 *p = d; while (n--) *p++ = (UINT8)c; return d; }
void *memcpy(void *d, const void *s, UINTN n) { UINT8 *p = d; const UINT8 *q = s; while (n--) *p++ = *q++; return d; }

static void say(CHAR16 *s) { ST->ConOut->OutputString(ST->ConOut, s); }

#ifdef ROLE_SETUP
static void entry(int n, CHAR16 *desc, EFI_HANDLE dev, CHAR16 *file)
{
    static UINT8 b[1024];
    CHAR16 name[9] = L"Boot0000";
    UINT8 *p = b, *dp = 0, *len;
    UINTN i, start;
    ST->BootServices->HandleProtocol(dev, &gDp, (void **)&dp);
    name[7] = (CHAR16)('0' + n);
    memset(b, 0, sizeof b);
    b[0] = 1;                                          /* active */
    len = b + 4; p = b + 6;
    for (i = 0; ; i++) { *p++ = (UINT8)desc[i]; *p++ = (UINT8)(desc[i] >> 8); if (!desc[i]) break; }
    start = (UINTN)(p - b);
    while (dp[0] != 0x7F) { UINTN l = dp[2] | (dp[3] << 8); memcpy(p, dp, l); p += l; dp += l; }
    for (i = 0; file[i]; i++) ;
    i = 4 + 2 * (i + 1);
    p[0] = 4; p[1] = 4; p[2] = (UINT8)i; p[3] = (UINT8)(i >> 8);
    memcpy(p + 4, file, i - 4); p += i;
    p[0] = 0x7F; p[1] = 0xFF; p[2] = 4; p[3] = 0; p += 4;
    i = (UINTN)(p - b) - start; len[0] = (UINT8)i; len[1] = (UINT8)(i >> 8);
    ((RT *)ST->RuntimeServices)->SetVar(name, &gv, 7, (UINTN)(p - b), b);
}
#endif

EFI_STATUS efi_main(EFI_HANDLE ih, EFI_SYSTEM_TABLE *st)
{
    RT *rt = (RT *)st->RuntimeServices;
    ST = st;
#if defined(ROLE_SETUP)
    {
        static UINT16 order[3] = { 5, 6, 7 }; static UINT16 next = 7;
        EFI_HANDLE *h = 0; UINTN n = 0, i; LI *li = 0;
        /* the emulator's firmware connects only what it boots from */
        st->BootServices->LocateHandleBuffer(0, 0, 0, &n, &h);
        for (i = 0; i < n; i++) st->BootServices->ConnectController(h[i], 0, 0, 1);
        st->BootServices->HandleProtocol(ih, &gLi, (void **)&li);
        entry(5, L"Windows Boot Manager", li->Dev, L"\\WIN.EFI");
        entry(6, L"Radxa OS", li->Dev, L"\\LIN.EFI");
        st->BootServices->LocateHandleBuffer(2, &gFs, 0, &n, &h);
        for (i = 0; i < n; i++)
            if (h[i] != li->Dev) entry(7, L"UnoDOS", h[i], L"\\EFI\\BOOT\\BOOTAA64.EFI");
        rt->SetVar(L"BootOrder", &gv, 7, sizeof order, order);
        rt->SetVar(L"BootNext", &gv, 7, 2, &next);
        say(L"\r\nFAKEOS setup done\r\n");
        rt->Reset(0, 0, 0, 0);
    }
#elif defined(ROLE_WIN)
    (void)ih; say(L"\r\nFAKEOS this is WINDOWS\r\n"); rt->Reset(2, 0, 0, 0);
#else
    (void)ih; say(L"\r\nFAKEOS this is LINUX\r\n"); rt->Reset(2, 0, 0, 0);
#endif
    for (;;) ;
}
