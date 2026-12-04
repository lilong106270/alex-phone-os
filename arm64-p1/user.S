/*
 * Alex Phone OS - P1 S7: EL0 user program blob.
 * Position independent; copied byte-for-byte into a user page mapped
 * at USER_VA (default 0x80000000 on virt; 0x40000000 on gauguin, whose
 * RAM identity map owns 0x80000000 - see board.h). Data page at
 * USER_VA+0x1000:
 *   +0   u64 ret of print #1 (written by this code from x0)
 *   +8   u64 run counter (incremented by this code)
 *   +16  u64 ret of print #2
 *   +64  string 1 (filled by kernel), +128 string 2 (filled by kernel)
 * Syscalls: svc #0 with x0 = nr (1 = print string at x1, 2 = exit
 * with code in x1). After two prints this code deliberately reads a
 * kernel address (KERN_ADDR: the kernel load address) - the data
 * abort from EL0 must be caught by the kernel. The exit svc after it
 * is only reached if the fault unexpectedly does not happen.
 */
#ifndef USER_VA
#define USER_VA 0x80000000
#endif
#ifndef KERN_ADDR
#define KERN_ADDR 0x40080000
#endif
    .section .text.user
    .globl user_blob_start
    .globl user_blob_end
user_blob_start:
    mov     x0, #1
    ldr     x1, =(USER_VA + 0x1040)
    svc     #0
    ldr     x2, =(USER_VA + 0x1000)
    str     x0, [x2]
    ldr     x3, [x2, #8]
    add     x3, x3, #1
    str     x3, [x2, #8]
    mov     x0, #1
    ldr     x1, =(USER_VA + 0x1080)
    svc     #0
    str     x0, [x2, #16]
    ldr     x4, =KERN_ADDR
    ldr     x5, [x4]                /* <-- EL0 data abort expected */
    mov     x0, #2
    mov     x1, #7
    svc     #0
1:  b       1b
    .ltorg
user_blob_end:
