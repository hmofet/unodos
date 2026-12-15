// q8b/cpu.s - the AArch64 pieces that have no C spelling.
//
// uno_pc64_code_sync and __chkstk follow cosmo64/cpu.s; see the notes there
// for why each step is needed. Here the stack belongs to the firmware, fully
// mapped, so the Windows guard-page probe has nothing to do.
    .text
    .balign 4
    .globl __chkstk
__chkstk:
    ret

// uno_pc64_code_sync(x0 = start, x1 = bytes): make stored code fetchable.
    .globl uno_pc64_code_sync
uno_pc64_code_sync:
    cbz   x1, 9f
    mrs   x3, ctr_el0
    ubfx  x4, x3, #16, #4
    mov   x2, #4
    lsl   x4, x2, x4                    // D-cache line bytes
    and   x5, x3, #0xf
    lsl   x5, x2, x5                    // I-cache line bytes
    add   x1, x0, x1
    sub   x2, x4, #1
    bic   x3, x0, x2
1:  dc    cvau, x3
    add   x3, x3, x4
    cmp   x3, x1
    b.lo  1b
    dsb   ish
    sub   x2, x5, #1
    bic   x3, x0, x2
2:  ic    ivau, x3
    add   x3, x3, x5
    cmp   x3, x1
    b.lo  2b
    dsb   ish
    isb
9:  ret

// q8b_entry(x0 = image handle, x1 = system table): what the firmware calls.
// UEFI promises an application only 128 KB of stack, shared with every firmware
// call and timer callback made on top of it, and what this board gives beyond
// that is not documented. The kernel brings 1 MB of its own; the firmware gets
// its stack back if efi_main ever returns.
    .globl q8b_entry
q8b_entry:
    stp   x29, x30, [sp, #-32]!
    str   x19, [sp, #16]
    mov   x19, sp
    // Add the size as a number. COFF keeps a section-relative offset inside
    // ADRP's own 21 bits, so a local "top" label far into .bss can be silently
    // truncated to an address in some other section.
    adrp  x9, q8b_stack
    add   x9, x9, :lo12:q8b_stack
    add   x9, x9, #0x100, lsl #12
    mov   sp, x9
    bl    q8b_start
    mov   sp, x19
    ldr   x19, [sp, #16]
    ldp   x29, x30, [sp], #32
    ret

    .bss
    .balign 4096
    .globl q8b_stack
q8b_stack:
    .zero 0x100000
