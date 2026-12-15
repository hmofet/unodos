/* q8b/stubs.c - the pc64 subsystems this machine does not carry.
 *
 * Each answers "not here" in the way its callers already handle. mk.sh names
 * the files these stand in for.
 */
#include "../pc64/installer.h"
#include "../pc64/unovirt.h"
#include <string.h>

/* ---- IDE ------------------------------------------------------------------------- */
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
