/*
 * P1B entry-EL report (research-boot-audit.md section 8): pure
 * assembly, 1 bit encoded in the IMEM restart magic. CurrentEL
 * == EL2 -> BOOTLOADER magic (watchdog bite lands the phone in
 * fastboot); anything else -> NORMAL magic (bite lands it in
 * MIUI). Both paths arm the watchdog so the phone always comes
 * back on its own. The landing spot IS the readout: fastboot =
 * ABL enters the kernel at EL2 (the expected Android handoff,
 * H6 dead); MIUI = EL1 (or other) direct entry.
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
    mrs     x0, CurrentEL
    cmp     x0, #(2 << 2)           /* EL2 = 0x8 */
    b.eq    1f
    movz    w2, #0x5501             /* NORMAL magic 0x77665501 */
    movk    w2, #0x7766, lsl #16
    b       2f
1:  movz    w2, #0x5500             /* BOOTLOADER magic 0x77665500 */
    movk    w2, #0x7766, lsl #16
2:  ldr     x0, =0x146AB65C
    str     w2, [x0]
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
3:  b       3b                      /* spin: bite at ~45 s */
