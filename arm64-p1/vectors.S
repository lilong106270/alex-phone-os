/*
 * Alex Phone OS - P1 S3: VBAR_EL1 vector table (QEMU virt, EL1 only)
 * 16 entries x 128B, 2048B aligned. Only Current-EL/SPx sync+IRQ are
 * real in this step; everything else lands in unexp (print + hang).
 * Stubs save the full GP register set (256B frame) so the interrupted
 * C code is untouched, call a C handler, restore, eret.
 */
    .section .text.vectors
    .balign 2048
    .globl vectors
vectors:
    /* ---- Current EL with SP0 ---- */
    .balign 128
    b       vec_unexp           /* 0x000 Sync */
    .balign 128
    b       vec_unexp           /* 0x080 IRQ */
    .balign 128
    b       vec_unexp           /* 0x100 FIQ */
    .balign 128
    b       vec_unexp           /* 0x180 SError */
    /* ---- Current EL with SPx ---- */
    .balign 128
    b       vec_sync            /* 0x200 Sync */
    .balign 128
    b       vec_irq             /* 0x280 IRQ */
    .balign 128
    b       vec_unexp           /* 0x300 FIQ */
    .balign 128
    b       vec_unexp           /* 0x380 SError */
    /* ---- Lower EL, AArch64 ---- */
    .balign 128
    b       vec_sync_el0        /* 0x400 Sync (S7: svc + user faults) */
    .balign 128
    b       vec_unexp           /* 0x480 IRQ */
    .balign 128
    b       vec_unexp           /* 0x500 FIQ */
    .balign 128
    b       vec_unexp           /* 0x580 SError */
    /* ---- Lower EL, AArch32 ---- */
    .balign 128
    b       vec_unexp           /* 0x600 Sync */
    .balign 128
    b       vec_unexp           /* 0x680 IRQ */
    .balign 128
    b       vec_unexp           /* 0x700 FIQ */
    .balign 128
    b       vec_unexp           /* 0x780 SError */

    .macro SAVE_REGS
    sub     sp, sp, #256
    stp     x0, x1, [sp, #0]
    stp     x2, x3, [sp, #16]
    stp     x4, x5, [sp, #32]
    stp     x6, x7, [sp, #48]
    stp     x8, x9, [sp, #64]
    stp     x10, x11, [sp, #80]
    stp     x12, x13, [sp, #96]
    stp     x14, x15, [sp, #112]
    stp     x16, x17, [sp, #128]
    stp     x18, x19, [sp, #144]
    stp     x20, x21, [sp, #160]
    stp     x22, x23, [sp, #176]
    stp     x24, x25, [sp, #192]
    stp     x26, x27, [sp, #208]
    stp     x28, x29, [sp, #224]
    str     x30, [sp, #240]
    .endm

    .macro RESTORE_REGS
    ldr     x30, [sp, #240]
    ldp     x28, x29, [sp, #224]
    ldp     x26, x27, [sp, #208]
    ldp     x24, x25, [sp, #192]
    ldp     x22, x23, [sp, #176]
    ldp     x20, x21, [sp, #160]
    ldp     x18, x19, [sp, #144]
    ldp     x16, x17, [sp, #128]
    ldp     x14, x15, [sp, #112]
    ldp     x12, x13, [sp, #96]
    ldp     x10, x11, [sp, #80]
    ldp     x8, x9, [sp, #64]
    ldp     x6, x7, [sp, #48]
    ldp     x4, x5, [sp, #32]
    ldp     x2, x3, [sp, #16]
    ldp     x0, x1, [sp, #0]
    add     sp, sp, #256
    .endm

vec_sync:
    SAVE_REGS
    bl      sync_handler_c
    RESTORE_REGS
    eret

vec_irq:
    SAVE_REGS
    bl      irq_handler_c
    RESTORE_REGS
    eret

vec_unexp:
    SAVE_REGS
    bl      unexp_handler_c     /* never returns */
    RESTORE_REGS
    eret

/* S7: synchronous exception from EL0 (svc / data abort / ...).
   Passes the saved-register frame pointer to C; the C handler may
   rewrite ELR/SPSR to divert the eret into user_exit_entry. */
vec_sync_el0:
    SAVE_REGS
    mov     x0, sp
    bl      sync_el0_handler_c
    RESTORE_REGS
    eret

/* S7 landing pad: the EL0 sync handler points ELR here with SPSR=EL1h
   when the user program exits or faults. SP_EL1 is the kernel stack
   (exception frame already popped). s7_resume_c never returns. */
    .globl user_exit_entry
user_exit_entry:
    bl      s7_resume_c
1:  wfe
    b       1b
