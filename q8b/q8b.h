/* q8b/q8b.h - what the files of this port share. See README.md. */
#ifndef Q8B_H
#define Q8B_H

#include "../pc64/uefi.h"
#include "../pc64/uno_nic.h"

void *uno_pc64_st(void);                     /* uefi_main.c: the system table */
extern EFI_HANDLE q8b_image;                 /* native.c: our image handle    */

unsigned long long q8b_ms(void);             /* milliseconds on the Arm counter */
void q8b_watchdog_pet(void);

/* One line into the port log: the unoautomate KERNEL channel (so a connected
 * dev PC sees it live) and the text q8b_log_save() writes to the stick. */
void q8b_log(const char *fmt, ...);
void q8b_log_save(void);                     /* \Q8BLOG.TXT on the boot volume */

/* net_snp.c */
uno_nic_t *q8b_snp_open(void);               /* NULL until a port has a link */
void q8b_snp_close(void);                    /* before a reset */

/* urc.c */
void q8b_urc_tick(void);
void q8b_net_started(void);                  /* the shell asked for the network */
int  q8b_guard_on(void);                     /* a URC dead-man's switch is armed */

#endif
