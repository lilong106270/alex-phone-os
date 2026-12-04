/*
 * P0b2 reordered side-channel probe: P0B came back fully silent
 * (2026-11-28 23:13) - neither its DWC3 soft-connect nor its
 * end-of-sequence watchdog return was ever observed. P0B armed
 * the watchdog only AFTER the DWC3 sequence, so "never started"
 * and "died on the first DWC3 touch" share one signature. P0B2
 * inverts the order so the return path is armed before anything
 * risky happens:
 *   1. FIRST action: write the IMEM NORMAL restart magic
 *      (0x77665501) - the always-on-domain write whose consumer
 *      side is proven on this unit (MAGIC-HONORED, 2026-11-28).
 *   2. Arm the MSM watchdog (same register values as the WDOG
 *      variant / P0B return path) and pet once. From here on,
 *      ANY death - fault, hang, bad translation - is bounded by
 *      the ~45 s bite, and the bite lands in MIUI via the magic.
 *   3. Only then the P0B DWC3 sequence, verbatim (GSNPSID touch,
 *      DCTL core soft reset with bounded poll, GCTL force device,
 *      GUSB2PHYCFG0 unsuspend, DCFG high-speed, DCTL RunStop).
 *   4. Pet loop: pet every ~5 s for ~16 rounds (~80 s nominal),
 *      giving the soft-connect ample time to show on the host,
 *      then stop petting - the bite resets the SoC and ABL boots
 *      stock MIUI per the NORMAL magic.
 * Judgement: returns to MIUI on schedule = entry executed, IMEM
 * write landed, watchdog works; the fault (if any) is confined
 * to the DWC3 block. USB attach seen = the whole chain works.
 * Still fully silent = the entry was never executed or the very
 * first IMEM store itself faults - the handoff/entry itself is
 * the problem and software probing is at its limit.
 * Pure assembly, no C, no stack, no BSS - like P0B, the probe IS
 * the whole kernel.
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
    /* 1) IMEM NORMAL magic - first store of the image */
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
