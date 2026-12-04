/*
 * P0B3: P0B2 with the EL2 purification sequence in front
 * (2026-11-29, per research-foreign-payload.md + the P0B2
 * verdict). P0B2 came back fully silent (240 s window, zero
 * observable effects) even though its FIRST stores go to
 * always-on domains (IMEM + watchdog) and its watchdog return
 * was armed before anything risky. The foreign-payload review
 * then killed the "ABL never hands over" theory (LineageOS /
 * postmarketOS boot foreign kernels through this very ABL, and
 * our boot headers match stock field for field), swinging the
 * read back to "handed over, dies in the earliest entry window"
 * - with one concrete untested suspect: the EL2 state at
 * handoff. P0B2, like P0/P0B before it, never writes SCTLR_EL2:
 * its first literal-pool load and its first MMIO store execute
 * under whatever EL2 translation regime ABL left behind, and its
 * tlbi-free design has no EL1 regime to hide in. P2b carries the
 * fix on the full boot.S path but was gated off in the next2
 * batch and has never run.
 *
 * P0B3 = probe0b2.S verbatim, with ONE insertion at the very
 * front of real_start, before any data access (register-only:
 * mrs/cmp/movz/movk/msr/adr/ic/dsb/isb touch no memory): the
 * PURIFY_EL2 block from boot.S (P2b), same values, same order -
 * gated on CurrentEL (skip the EL2 writes when entered at EL1):
 *   SCTLR_EL2 full write 0x30C50830 (stock el2_setup's own value,
 *   stock file offset 0x135E038; M/C/I off, EL2 translation off)
 *   VBAR_EL2 -> the trip table carried in this file (below), so
 *   a fault anywhere later in the probe is LOUD: the stub writes
 *   the BOOTLOADER magic and arms the watchdog, landing the
 *   phone in fastboot within ~45 s instead of parking silently
 *   ic iallu + dsb sy + isb
 * Everything after the insertion is probe0b2.S unchanged: IMEM
 * NORMAL magic first, watchdog arm second, DWC3 sequence third,
 * bounded pet loop, then stop petting and let the bite land the
 * phone back in MIUI.
 *
 * Judgement (against P0B2-SILENT, 2026-11-29 00:34):
 *   returns to MIUI (or USB seen) = the EL2 handoff state was
 *     the killer on the pure-assembly path; the purification
 *     sequence graduates into mainline boot.S.
 *   lands in fastboot ~45 s in = the purification executed and
 *     a later fault was caught by the trip stub - execution is
 *     proven and the death point is inside the probe body, past
 *     the purification; read the timing.
 *   still fully silent = the death is even earlier than the
 *     purification window or outside its reach (entry never
 *     reached / first instructions fault in a regime this block
 *     cannot fix); software probing is exhausted and the GENI
 *     serial channel reads the answer directly.
 * Pure assembly, no C, no stack, no BSS - like P0B/P0B2, the
 * probe IS the whole kernel. The trip table lives in this file
 * because link-probe.ld has no .text.trip section: it sits in
 * .text.boot, 2048-aligned, all 16 entries branching to the
 * stub (same content as boot.S's trip table/stub).
 */
    .section .text.boot
    .globl _start
_start:
    b       real_start              /* code0 */
    .word   0                       /* code1 */
    .quad   0x80000                 /* text_offset */
    .quad   __image_end - _start    /* image_size */
    .quad   8                       /* flags: LE, 4K, place anywhere */
    .quad   0                       /* res2 */
    .quad   0                       /* res3 */
    .quad   0                       /* res4 */
    .word   0x644d5241              /* magic "ARM\x64" */
    .word   0                       /* res5 */

real_start:
    /* 0) EL2 purification (P2b's PURIFY_EL2 block, same values,
       same order) BEFORE any data access. Register-only. Skipped
       entirely when entered at EL1 (the EL2 registers are not
       writable/meaningful there). */
    mrs     x1, CurrentEL
    cmp     x1, #(2 << 2)
    b.ne    8f                      /* entered at EL1: skip */
    movz    x1, #0x0830
    movk    x1, #0x30C5, lsl #16    /* x1 = 0x30C50830 */
    msr     sctlr_el2, x1
    adr     x1, trip_vectors
    msr     vbar_el2, x1
    ic      iallu
    dsb     sy
    isb
8:
    /* ---- probe0b2.S body, verbatim from here ---- */
    /* 1) IMEM NORMAL magic - first store of the body */
    ldr     x0, =0x146AB65C
    movz    w1, #0x5501
    movk    w1, #0x7766, lsl #16    /* 0x77665501 NORMAL */
    str     w1, [x0]
    dsb     sy
    /* 2) watchdog arm + one pet (base kept in x5 for the pet loop) */
    ldr     x5, =0x17C10000
    movz    w1, #0x12, lsl #16      /* 1179648 */
    str     w1, [x5, #0x10]         /* WDT_BARK_TIME (36 s) */
    movz    w1, #0x8000
    movk    w1, #0x16, lsl #16      /* 1474560 */
    str     w1, [x5, #0x14]         /* WDT_BITE_TIME (45 s) */
    mov     w1, #1
    str     w1, [x5, #0x08]         /* WDT_EN */
    str     w1, [x5, #0x04]         /* WDT_RST (pet) */
    dsb     sy
    /* 3) DWC3 sequence - verbatim from probe0b.S. Register
       addresses are absolute (base 0xA600000 + databook offsets),
       materialized in x3 via the literal pool. */
    ldr     x3, =0xA60C120          /* GSNPSID */
    ldr     w1, [x3]                /* touch (fault check) */
    ldr     x3, =0xA60C704          /* DCTL */
    ldr     w1, [x3]
    orr     w1, w1, #0x40000000     /* CSftRst */
    str     w1, [x3]
    movz    w2, #0x86A0
    movk    w2, #0x1, lsl #16       /* w2 = 100000: bounded poll */
1:  ldr     w1, [x3]
    tbz     w1, #30, 2f
    sub     w2, w2, #1
    cbnz    w2, 1b
2:  ldr     x3, =0xA60C110          /* GCTL */
    ldr     w1, [x3]
    bic     w1, w1, #(3 << 12)
    orr     w1, w1, #(2 << 12)      /* PrtCapDir = device */
    str     w1, [x3]
    ldr     x3, =0xA60C200          /* GUSB2PHYCFG0 */
    ldr     w1, [x3]
    bic     w1, w1, #(1 << 6)       /* SuspendPhy = 0 */
    str     w1, [x3]
    ldr     x3, =0xA60C700          /* DCFG */
    ldr     w1, [x3]
    bic     w1, w1, #7              /* DevSpd = 0 (high speed) */
    str     w1, [x3]
    ldr     x3, =0xA60C704          /* DCTL */
    ldr     w1, [x3]
    orr     w1, w1, #0x80000000     /* RunStop: soft connect */
    str     w1, [x3]
    dsb     sy
    /* 4) pet loop: ~5 s per round (2.5e9 spin iterations at
       ~2 cycles each, ~1 GHz nominal; even at 300 MHz a round
       stays under the 36 s bark), 16 rounds, then stop petting
       and let the bite land the phone back in MIUI. */
    mov     w4, #16
4:  ldr     x2, =2500000000
5:  sub     x2, x2, #1
    cbnz    x2, 5b
    mov     w1, #1
    str     w1, [x5, #0x04]         /* WDT_RST (pet) */
    dsb     sy
    sub     w4, w4, #1
    cbnz    w4, 4b
6:  b       6b                      /* no more pets: bite -> MIUI */

    /* Tripwire vector table for VBAR_EL2 (content identical to
       boot.S's .text.trip table; link-probe.ld collects only
       .text.boot/.text/.rodata, so the table is carried here).
       Must be 2 KiB aligned (VBAR_ELx[10:0] are RES0); every one
       of the 16 entries branches to the stub. The stub is a
       one-way trap: write the IMEM bootloader magic, arm the
       watchdog, spin without petting - a bite reset follows
       within ~45 s and ABL lands the phone in fastboot. It uses
       only x0/x1 and physical constants. If the faulting context
       also blocks these MMIO writes the stub re-faults into
       itself and nothing is observed - the documented blind
       spot, not a silent success. */
    .balign 2048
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
7:  b       7b                      /* spin: bite at ~45 s */
