// q8b/pyregs.s - uintptr_t gc_helper_get_regs_and_sp(uintptr_t regs[11])
//
// MicroPython's collector scans the stack and the callee-saved registers for
// live objects. On x86 the port uses setjmp for that; clang has none for this
// target, so this stores x19..x29 and returns the stack pointer.
    .text
    .balign 4
    .globl gc_helper_get_regs_and_sp
gc_helper_get_regs_and_sp:
    stp   x19, x20, [x0]
    stp   x21, x22, [x0, #16]
    stp   x23, x24, [x0, #32]
    stp   x25, x26, [x0, #48]
    stp   x27, x28, [x0, #64]
    str   x29, [x0, #80]
    mov   x0, sp
    ret
