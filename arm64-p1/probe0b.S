/*
 * P0b side-channel probe (research-boot-audit.md section 8 +
 * research-usb-console.md U0): pure-assembly DWC3 soft-connect.
 * Replays the U0 register sequence from the C USBPROBE build -
 * GSNPSID touch, DCTL core soft reset (bounded poll), GCTL force
 * device role, GUSB2PHYCFG0 unsuspend, DCFG high-speed, DCTL
 * RunStop - with no C, no stack, no console. If the assembly path
 * executes and DWC3 MMIO is reachable, the host sees a USB attach
 * / enumeration attempt in dmesg even though no EP0 handling
 * exists. Return path (the audit's P0b rode P0's watchdog; as a
 * standalone image it carries its own): write the NORMAL restart
 * magic and arm the watchdog, never pet - the bite resets the
 * SoC and ABL boots MIUI, so the batch needs no second key press.
 * A fault anywhere in the DWC3 sequence parks the phone (no
 * watchdog armed yet) - the batch script records that and stops.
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
    /* DWC3 register addresses are absolute (base 0xA600000 + the
       databook offsets): the ldr/str immediate offset field cannot
       reach +0xC704 from the base, so each register address is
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
    /* return path: NORMAL magic (0x77665501) + watchdog, no pet */
    ldr     x0, =0x146AB65C
    movz    w1, #0x5501
    movk    w1, #0x7766, lsl #16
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
3:  b       3b                      /* spin: bite at ~45 s -> MIUI */
