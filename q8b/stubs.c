/* q8b/stubs.c - the pc64 subsystems this machine does not carry.
 *
 * Each answers "not here" in the way its callers already handle. mk.sh names
 * the files these stand in for.
 */
#include "../pc64/pc64_pci.h"
#include "../pc64/installer.h"
#include "../pc64/unovirt.h"
#include <string.h>

/* ---- PCI config space: x86 port mechanism #1 ---------------------------------
 * Every native PCI driver asks here first and finds an empty bus, which is the
 * intent: while the firmware is attached, its drivers own the hardware. */
int  pci_find(unsigned short v, unsigned short d, pci_dev *o) { (void)v; (void)d; (void)o; return 0; }
int  pci_find_class(unsigned char c, unsigned char s, pci_dev *o) { (void)c; (void)s; (void)o; return 0; }
unsigned int   pci_cfg_read32(const pci_dev *d, int off) { (void)d; (void)off; return 0xFFFFFFFFu; }
unsigned short pci_cfg_read16(const pci_dev *d, int off) { (void)d; (void)off; return 0xFFFFu; }
void pci_cfg_write32(const pci_dev *d, int off, unsigned int v) { (void)d; (void)off; (void)v; }
void pci_cfg_write16(const pci_dev *d, int off, unsigned short v) { (void)d; (void)off; (void)v; }
void pci_enable_bus_master(const pci_dev *d) { (void)d; }
unsigned long long pci_bar(const pci_dev *d, int n) { (void)d; (void)n; return 0; }

/* ---- sound and IDE ------------------------------------------------------------- */
int       uno_ac97_init(void) { return 0; }
void      uno_ac97_kick(void) { }
unsigned  uno_ac97_pos(void) { return 0; }
short    *uno_ac97_ring(unsigned *frames) { if (frames) *frames = 0; return 0; }
int       uno_ide_init(void) { return 0; }

/* ---- the legacy BIOS path and ACPI ------------------------------------------------ */
unsigned long long uno_acpi_rsdp(void) { return 0; }
unsigned long long uno_bios_calibrate_tsc(void) { return 0; }
unsigned long long uno_bios_find_ram(const void *bi, unsigned long long n) { (void)bi; (void)n; return 0; }

/* ---- the installer --------------------------------------------------------------------
 * Deliberately absent, not merely unported: its targets are whole disks, and the
 * internal one on this board holds Windows and Linux. */
int         uno_inst_scan(void) { return 0; }
const char *uno_inst_desc(int i) { (void)i; return ""; }
int         uno_inst_kind(int i) { (void)i; return -1; }
int         uno_inst_usable(int i) { (void)i; return 0; }
const char *uno_inst_error(void) { return "not available on this machine"; }
int uno_inst_install(int i, int d, void (*p)(int, const char *)) { (void)i; (void)d; (void)p; return 0; }

/* ---- the hypervisor (VMX / SVM) ---------------------------------------------------------- */
const uno_vm_caps *uno_vmm_probe(void) { static uno_vm_caps none; return &none; }
int         uno_vmm_eligible(unsigned *b) { if (b) *b = 0; return 0; }
const char *uno_vmm_blocker_str(unsigned b) { (void)b; return "appliances need an x86 processor"; }
unsigned    uno_vmm_carve_mb(void) { return 0; }
void       *uno_vmm_gpa(unsigned long long a, unsigned long long n) { (void)a; (void)n; return 0; }
unsigned long long uno_vmm_guest_cycles(void) { return 0; }
int         uno_vmm_place_guest(void) { return 0; }
void        uno_vmm_stop_guest(void) { }
void        uno_vmm_tick(void) { }
const char *uno_vmm_linux_str(void) { return ""; }
void       *uno_vmm_fb(int *w, int *h) { if (w) *w = 0; if (h) *h = 0; return 0; }
void        uno_vmm_focus_display(int on) { (void)on; }
