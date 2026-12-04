/*
 * Alex Phone OS - P1 S1/S2 minimal ARM64 boot (QEMU virt)
 * Linux ARM64 Image header (64 bytes) + entry.
 * QEMU loads Image at 0x40080000, x0 = DTB physical address.
 */
    .section .text.boot
    .globl _start
_start:
    b       real_start              /* code0 */
    .word   0                       /* code1 */
    .quad   0x80000                 /* text_offset */
    .quad   __image_end - _start    /* image_size */
    .quad   8                       /* flags: LE, 4K pages, place anywhere 2M-aligned */
    .quad   0                       /* res2 */
    .quad   0                       /* res3 */
    .quad   0                       /* res4 */
    .word   0x644d5241              /* magic "ARM\x64" */
    .word   0                       /* res5 */

real_start:
#ifdef TRIPWIRE
    /* P3 early vector tripwire (research-boot-audit.md section 8):
       point VBAR_EL1 (and VBAR_EL2 when entered at EL2) at the
       tripwire table BEFORE anything else can fault, so a silent
       early fault becomes a visible fastboot landing within ~45 s
       (the stub writes the bootloader magic and arms the watchdog,
       then never pets). Register-only, no stack/BSS/C. Once S3
       installs the real vectors this is superseded, as intended:
       the tripwire only guards the pre-C window. */
    adr     x1, trip_vectors
    msr     vbar_el1, x1
    mrs     x2, CurrentEL
    cmp     x2, #(2 << 2)
    b.ne    9f
    msr     vbar_el2, x1
9:  isb
#endif /* TRIPWIRE */
    /* Entry EL check. QEMU virt (P1口径) enters at EL1; real SDM845 via
       ABL enters at EL2. If EL2: configure EL2 controls, eret down to
       EL1, then join the common EL1 path. EL1 entry is byte-identical
       to the pre-EL2-support flow. */
    mrs     x1, CurrentEL
    cmp     x1, #(2 << 2)
    b.ne    el_common
    /* ---- EL2 -> EL1 drop ---- */
    mov     x19, x0                 /* preserve DTB pointer across eret */
#ifndef SKIP_EL2_PRINT
    /* Early UART note (PL011 poll, no stack/calls; clobbers x2-x4,x9).
       On real hardware this console address differs - best effort only;
       the authoritative marker is kernel_main's "entry EL=1" after drop.
       gauguin builds define SKIP_EL2_PRINT: the GENI console needs the
       full M_CMD flow, which this stackless stub cannot do; first sign
       of life there is kernel_main's GENI output (or ramoops). */
    adr     x2, msg_el2
    ldr     x9, =0x09000000
el2_print_loop:
    ldrb    w3, [x2], #1
    cbz     w3, el2_print_done
el2_putc_wait:
    ldr     w4, [x9, #0x18]         /* PL011 FR */
    tst     w4, #0x20               /* TXFF */
    b.ne    el2_putc_wait
    str     w3, [x9]                /* PL011 DR */
    b       el2_print_loop
el2_print_done:
#endif /* SKIP_EL2_PRINT */
#ifdef PURIFY
#ifdef PURIFY_EL2
    /* P2b front patch (research-p2-entry-review.md section 5):
       P2 purified only the EL1 side - its whole descent ran under
       ABL's EL2 translation regime, so the first literal-pool
       load could fault before any purification took effect.
       Stock's el2_setup closes the EL2 window first; do the same
       HERE, before any data access in this section: SCTLR_EL2
       full write with stock's own value 0x30C50830 (stock file
       offset 0x135E038; M/C/I off, EL2 translation off), VBAR_EL2
       pointed at the trip vectors so a fault inside the remaining
       window is loud instead of silent, and an I-cache
       invalidate for the stale-line case (review candidate 3).
       Register-only: movz/movk/adr touch no memory. */
    movz    x1, #0x0830
    movk    x1, #0x30C5, lsl #16    /* x1 = 0x30C50830 */
    msr     sctlr_el2, x1
    adr     x1, trip_vectors
    msr     vbar_el2, x1
    ic      iallu
    dsb     sy
    isb
#endif /* PURIFY_EL2 */
    /* P2 purified descent (research-boot-audit.md sections 2.3/8,
       the H1/H2 fix candidate): replace the read-modify-write of
       HCR_EL2 with the el2_setup discipline. The constants are
       THIS UNIT's stock kernel's own writes, read out of the
       stock recovery kernel by disassembly (el2_setup at file
       offset 0x135E008): HCR_EL2 full write 0x30080000000 (RW +
       stock's own reserved bits, no ABL residue), SCTLR_EL1 =
       0x30500800 (stock INIT_SCTLR_EL1_MMU_OFF: RES1 set,
       M/C/I = 0) written BEFORE the eret, a TLB invalidate of
       the EL1&0 regime, and SP_EL1 preset to __stack_top so the
       landing never depends on an inherited stack pointer. */
    movz    x1, #0x8000, lsl #16
    movk    x1, #0x0300, lsl #32    /* x1 = 0x30080000000 */
    msr     hcr_el2, x1
    movz    x1, #0x0800
    movk    x1, #0x3050, lsl #16    /* x1 = 0x30500800 */
    msr     sctlr_el1, x1
    dsb     sy
    tlbi    vmalle1
    dsb     sy
    isb
    ldr     x1, =__stack_top
    msr     sp_el1, x1
#else
    mrs     x1, hcr_el2
    orr     x1, x1, #(1 << 31)      /* HCR_EL2.RW: EL1 is AArch64 */
    msr     hcr_el2, x1
#endif /* PURIFY */
    mrs     x1, cnthctl_el2
    orr     x1, x1, #3              /* EL1PCTEN|EL1PCEN: EL1 timer access */
    msr     cnthctl_el2, x1
    msr     cntvoff_el2, xzr        /* virtual offset 0 */
    mov     x1, #0x3c5              /* SPSR_EL2: DAIF masked, EL1h */
    msr     spsr_el2, x1
    adr     x1, el1_from_el2
    msr     elr_el2, x1
    isb
    eret
el1_from_el2:
    mov     x0, x19                 /* restore DTB pointer */
el_common:
    /* x0 = DTB pointer; preserved until kernel_main call (only x1-x4 used below) */
    ldr     x1, =__stack_top
    mov     sp, x1
    /* Force SPx (SP_EL1) so exceptions take the Current-EL/SPx vectors
       (0x200/0x280) deterministically regardless of the SPSel QEMU gave us.
       First mov covers whichever SP was selected; after switching, the
       second mov sets SP_EL1 itself. No stack use in between. */
    msr     spsel, #1
    mov     sp, x1
    /* clear BSS */
    ldr     x1, =__bss_start
    ldr     x2, =__bss_end
1:  cmp     x1, x2
    b.ge    2f
    str     xzr, [x1], #8
    b       1b
2:  bl      kernel_main
    /* kernel_main never returns; hang */
3:  wfe
    b       3b

msg_el2:
    .asciz  "APHONE ENTRY EL=2 DROP TO EL1\n"

#if defined(TRIPWIRE) || defined(PURIFY_EL2)
/* P3 tripwire vector table + stub (see the install site at
   real_start). PURIFY_EL2 (P2b) also pulls this table in: its
   front patch points VBAR_EL2 here without installing the
   TRIPWIRE block at real_start. The table must be 2 KiB aligned (VBAR_ELx[10:0]
   are RES0); every one of the 16 entries branches to the stub.
   The stub is a one-way trap: write the IMEM bootloader magic,
   arm the MSM watchdog (WDOG values), spin without petting - a
   whole-SoC bite reset follows within ~45 s and ABL lands the
   phone in fastboot. It uses only x0/x1 and physical constants:
   no stack, no BSS, no C. If the faulting context also blocks
   these MMIO writes the stub re-faults into itself and nothing
   is observed - a documented blind spot, not a silent success. */
    .section .text.trip, "ax"
    .balign 2048
    .globl trip_vectors
trip_vectors:
    .rept 16
    b       trip_stub
    .space  124
    .endr
trip_stub:
    ldr     x0, =0x146AB65C
    movz    w1, #0x5500
    movk    w1, #0x7766, lsl #16    /* bootloader magic 0x77665500 */
    str     w1, [x0]
    dsb     sy
    ldr     x0, =0x17C10000
    movz    w1, #0x12, lsl #16      /* 1179648 */
    str     w1, [x0, #0x10]         /* WDT_BARK_TIME (36 s) */
    movz    w1, #0x8000
    movk    w1, #0x16, lsl #16      /* 1474560 */
    str     w1, [x0, #0x14]         /* WDT_BITE_TIME (45 s) */
    mov     w1, #1
    str     w1, [x0, #0x08]         /* WDT_EN */
    str     w1, [x0, #0x04]         /* WDT_RST (pet) */
    dsb     sy
1:  b       1b                      /* spin: bite at ~45 s */
#endif /* TRIPWIRE */
