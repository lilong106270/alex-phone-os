/*
 * P1A load-address report (research-boot-audit.md section 8):
 * pure assembly, 1 bit of information encoded in the IMEM restart
 * magic. `adr` reads the RUNTIME address of _start (the adr
 * offset is relocation-invariant, so the result is the true load
 * address). Equal to the link base 0x80080000 -> BOOTLOADER magic
 * (watchdog bite lands the phone in fastboot); different ->
 * NORMAL magic (bite lands it in MIUI). Both paths arm the
 * watchdog so the phone always comes back on its own. The
 * landing spot IS the readout: fastboot = H3 dead (ABL really
 * loads at 0x80080000), MIUI = H3 alive (relink at the measured
 * class of address - the bit says "different", not by how much).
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
    adr     x0, _start              /* runtime load address */
    movz    x1, #0x8008, lsl #16    /* link base 0x80080000 */
    cmp     x0, x1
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
