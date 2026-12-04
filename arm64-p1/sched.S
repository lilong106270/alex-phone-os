/*
 * Alex Phone OS - P1 S6: context switch + thread entry + register probe.
 * struct ctx layout (must match kernel.c):
 *   +0   x19, +8 x20, +16 x21, +24 x22, +32 x23, +40 x24,
 *   +48  x25, +56 x26, +64 x27, +72 x28, +80 x29, +88 x30(lr), +96 sp
 * Threads run at EL1 on their own stacks; rotation is driven by the
 * timer IRQ handler calling ctx_switch mid-handler (EOIR already done).
 */
    .section .text
    .globl ctx_switch
    .globl thread_entry
    .globl probe_thread_entry

/* void ctx_switch(struct ctx *old, struct ctx *new) */
ctx_switch:
    stp     x19, x20, [x0, #0]
    stp     x21, x22, [x0, #16]
    stp     x23, x24, [x0, #32]
    stp     x25, x26, [x0, #48]
    stp     x27, x28, [x0, #64]
    stp     x29, x30, [x0, #80]
    mov     x9, sp
    str     x9, [x0, #96]
    ldp     x19, x20, [x1, #0]
    ldp     x21, x22, [x1, #16]
    ldp     x23, x24, [x1, #32]
    ldp     x25, x26, [x1, #48]
    ldp     x27, x28, [x1, #64]
    ldp     x29, x30, [x1, #80]
    ldr     x9, [x1, #96]
    mov     sp, x9
    ret

/* First entry of a scheduled thread: x19 = fn, x20 = arg (set by
   ctx_init). Unmask IRQ here: a thread first entered via ctx_switch
   out of the IRQ handler inherits DAIF.I=1 from the exception entry,
   and only an explicit daifclr gives it a live timer. Threads later
   suspended/resumed inside the IRQ handler return via eret, whose
   SPSR carries the unmasked state captured at their own IRQ entry. */
thread_entry:
    msr     daifclr, #2
    mov     x0, x20
    blr     x19
1:  wfe
    b       1b

/* Register save/restore probe: load x19-x28 with sentinels, switch
   back to main (which inspects probe_ctx memory), then on resume
   verify the registers still hold the sentinels and report via
   probe_result, then switch back to main for good. */
probe_thread_entry:
    mov     x19, #0xA619
    mov     x20, #0xA620
    mov     x21, #0xA621
    mov     x22, #0xA622
    mov     x23, #0xA623
    mov     x24, #0xA624
    mov     x25, #0xA625
    mov     x26, #0xA626
    mov     x27, #0xA627
    mov     x28, #0xA628
    ldr     x0, =probe_ctx
    ldr     x1, =main_ctx
    bl      ctx_switch
    /* resumed: x19-x28 must have been restored from probe_ctx */
    mov     x9, #1
    mov     x11, #0xA619
    cmp     x19, x11
    b.eq    1f
    mov     x9, xzr
1:  mov     x11, #0xA620
    cmp     x20, x11
    b.eq    2f
    mov     x9, xzr
2:  mov     x11, #0xA621
    cmp     x21, x11
    b.eq    3f
    mov     x9, xzr
3:  mov     x11, #0xA622
    cmp     x22, x11
    b.eq    4f
    mov     x9, xzr
4:  mov     x11, #0xA623
    cmp     x23, x11
    b.eq    5f
    mov     x9, xzr
5:  mov     x11, #0xA624
    cmp     x24, x11
    b.eq    6f
    mov     x9, xzr
6:  mov     x11, #0xA625
    cmp     x25, x11
    b.eq    7f
    mov     x9, xzr
7:  mov     x11, #0xA626
    cmp     x26, x11
    b.eq    8f
    mov     x9, xzr
8:  mov     x11, #0xA627
    cmp     x27, x11
    b.eq    9f
    mov     x9, xzr
9:  mov     x11, #0xA628
    cmp     x28, x11
    b.eq    10f
    mov     x9, xzr
10: ldr     x10, =probe_result
    str     x9, [x10]
    ldr     x0, =probe_ctx
    ldr     x1, =main_ctx
    bl      ctx_switch
11: wfe
    b       11b
