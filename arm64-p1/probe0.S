/*
 * P0 "keystone" probe (research-boot-audit.md section 8): the
 * smallest possible pure-assembly kernel image. No EL drop, no
 * stack, no BSS, no C - the entry writes the IMEM bootloader magic,
 * arms the MSM watchdog exactly like the WDOG variant (BARK 36 s,
 * BITE 45 s, 32768 Hz ticks), pets it once, then spins WITHOUT
 * petting. If the watchdog bites and ABL honors the magic, the
 * phone lands in fastboot within ~45-70 s, proving in one shot:
 * ABL jumped here, assembly executes, absolute MMIO reaches IMEM
 * and the watchdog, the watchdog resets the SoC, and ABL reads
 * the restart reason. The hang is then bracketed into the stock
 * boot.S descent / stack / BSS / bl segment (H1/H2/H4). If it
 * never lands, software probing is exhausted (worst-case H1 /
 * H3 / H5) and only a physical GENI serial channel remains.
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
    /* IMEM restart reason = bootloader magic (0x77665500) */
    ldr     x0, =0x146AB65C
    movz    w1, #0x5500
    movk    w1, #0x7766, lsl #16
    str     w1, [x0]
    dsb     sy
    /* MSM watchdog @0x17C10000: BARK=1179648 (36 s), BITE=1474560
       (45 s), EN=1, one pet - then never pet again. */
    ldr     x0, =0x17C10000
    movz    w1, #0x12, lsl #16      /* 1179648 */
    str     w1, [x0, #0x10]         /* WDT_BARK_TIME */
    movz    w1, #0x8000
    movk    w1, #0x16, lsl #16      /* 1474560 */
    str     w1, [x0, #0x14]         /* WDT_BITE_TIME */
    mov     w1, #1
    str     w1, [x0, #0x08]         /* WDT_EN */
    str     w1, [x0, #0x04]         /* WDT_RST (pet) */
    dsb     sy
1:  b       1b                      /* spin: bite at ~45 s */
