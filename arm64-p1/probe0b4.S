/*
 * P0B4: third-channel discriminator - EL-sanitizing entry on BOTH
 * branches + continuous-splash framebuffer paint (2026-11-29, per
 * gauguin-adapt/research-entry-forensics.md section 4).
 *
 * Why this probe exists. The forensic entry diff closed the last
 * offline angle with three facts: (i) on the EL1 entry path, every
 * variant we ever flashed (boot.S line and pure-asm line alike)
 * performs absolute data accesses - literal-pool loads of linked
 * addresses, then absolute MMIO stores - with NO SCTLR_EL1 write
 * anywhere before them, while stock's EL1 branch writes
 * SCTLR_EL1=0x30500800 as its 5th effective instruction; if ABL
 * hands over at EL1 with a leftover translation regime, our EL1
 * path faults on its very first instruction into a VBAR_EL1 nobody
 * installed. (ii) The pure-asm probes' only two observation
 * channels - the MSM watchdog bite and the DWC3 soft-connect -
 * each carry an unverified platform assumption on this unit
 * (watchdog register model never once observed to bite in four
 * armings; DWC3 register block poked with its clocks never
 * enabled), so "probe silent" no longer proves "code never ran".
 * (iii) The Image header's only value-domain difference from
 * stock is flags=0x8 vs stock 0xA (page-size field unspecified
 * vs 4K) - judged innocent, zero cost to close.
 *
 * P0B4 answers all three in one run, using a channel that depends
 * on NONE of watchdog / DWC3 clocks / PSCI / serial:
 * the ABL continuous-splash framebuffer (FDT3 /reserved-memory:
 * cont_splash_region 0xA0000000 + 35 MB). The display pipeline
 * keeps scanning that DRAM out to the panel across the handoff;
 * stock recovery's own UI arrives by exactly this road. A plain
 * DRAM fill after entry-state sanitation is visible to the user
 * watching the screen - the user's eyes are the receiver.
 *
 * Entry discipline (the point of the probe):
 *   mrs CurrentEL is saved in x6 (the color bit) first.
 *   EL2 branch: P0B3's purification block verbatim - SCTLR_EL2
 *   full write 0x30C50830, VBAR_EL2 -> this file's trip table,
 *   ic iallu, dsb sy, isb.
 *   Non-EL2 branch (NEW): SCTLR_EL1 full write 0x30500800 (stock
 *   el2_setup EL1 branch's own value) + tlbi vmalle1 + dsb sy +
 *   isb, executed BEFORE any data access of any kind - on this
 *   path the only instructions preceding the SCTLR_EL1 write are
 *   the CurrentEL read, the compare/branch and register-only
 *   movz/movk. No literal pool, no load, no store.
 * Only after the merge point does the body touch memory:
 *   1. IMEM NORMAL magic (0x77665501 @ 0x146AB65C) - the reset
 *      landing insurance, consumer side proven on this unit.
 *   2. Paint: fill 0xA0000000..0xA1000000 (16 MB, >= one full
 *      1080x2400x4 frame = 0x9E3400) with the EL-encoded color:
 *      entered at EL2 -> 0xFF00FF00 (pure green, G only);
 *      not EL2        -> 0xFFFF00FF (magenta, R+B).
 *      Both colors are invariant under an RGB<->BGR byte-order
 *      swap (green stays green, magenta stays magenta), so the
 *      unknown frame format cannot flip the verdict.
 *   3. Watchdog armed ONLY NOW (same register sequence/values as
 *      P0B2/P0B3), as the secondary return path: 16 pet rounds,
 *      then stop petting and park - a bite (if the watchdog
 *      channel works at all on this unit) resets per the NORMAL
 *      magic back into MIUI.
 *
 * Judgement (user reports the screen; see forensics section 4):
 *   green screen   = entry IS EL2 and code runs: every entry-side
 *     theory dies; the hunt moves to the channel side (watchdog /
 *     DWC3 clock enablement per stock), never back to entry.
 *   magenta screen = entry is NOT EL2 (EL1 in practice):
 *     candidate 1's front half is proven, and the paint happened
 *     AFTER the new EL1 sanitation - the fix is validated in the
 *     same run; the sanitation block graduates into boot.S's EL1
 *     branch and the ladder resumes at the HB1 level.
 *   color appears but no self-return within the window =
 *     execution proven + watchdog channel convicted alone:
 *     rebuild the watchdog model per stock; probe returns switch
 *     to user-key restore or a repaired PSCI channel.
 *   no change on screen (Mi logo persists or black) = with both
 *     branches sanitizing first, the code dies within ~20
 *     instructions or never runs: candidate 3 (closed-source ABL
 *     load-but-no-jump) takes the lead, software probing is done,
 *     the GENI serial log is the only next step.
 *
 * Header note: flags = 0xA this time (stock's value: 4K page
 * size field set + place anywhere), closing the last header
 * value-domain difference at zero cost.
 *
 * Pure assembly, no C, no stack, no BSS - like P0B2/P0B3, the
 * probe IS the whole kernel. The trip table lives in this file
 * (link-probe.ld has no .text.trip section), 2048-aligned, all
 * 16 entries branching to the stub (same content as boot.S's
 * trip table/stub and P0B3's).
 */
    .section .text.boot
    .globl _start
_start:
    b       real_start              /* code0 */
    .word   0                       /* code1 */
    .quad   0x80000                 /* text_offset */
    .quad   __image_end - _start    /* image_size */
    .quad   0xA                     /* flags: LE, 4K (stock's value), place anywhere */
    .quad   0                       /* res2 */
    .quad   0                       /* res3 */
    .quad   0                       /* res4 */
    .word   0x644d5241              /* magic "ARM\x64" */
    .word   0                       /* res5 */

real_start:
    /* 0) Save the entry EL (the color bit), then sanitize the
       branch we are actually on - before ANY data access. */
    mrs     x6, CurrentEL
    cmp     x6, #(2 << 2)
    b.eq    1f                      /* entered at EL2 */
    /* Non-EL2 branch: sanitize EL1 FIRST. Only the CurrentEL
       read, cmp/branch and the two register-only movs precede
       the SCTLR_EL1 write - no load, no store, no literal pool. */
    movz    x1, #0x0800
    movk    x1, #0x3050, lsl #16    /* x1 = 0x30500800 (stock EL1 value) */
    msr     sctlr_el1, x1
    tlbi    vmalle1
    dsb     sy
    isb
    b       2f
1:  /* EL2 branch: P0B3's purification block, same values, same
       order (SCTLR_EL2 full write, VBAR_EL2 trip table, ic iallu). */
    movz    x1, #0x0830
    movk    x1, #0x30C5, lsl #16    /* x1 = 0x30C50830 */
    msr     sctlr_el2, x1
    adr     x1, trip_vectors
    msr     vbar_el2, x1
    ic      iallu
    dsb     sy
    isb
2:  /* ---- merge: first data access of the image happens here,
       under a sanitized regime on either branch ---- */
    /* 1) IMEM NORMAL magic - reset landing insurance */
    ldr     x0, =0x146AB65C
    movz    w1, #0x5501
    movk    w1, #0x7766, lsl #16    /* 0x77665501 NORMAL */
    str     w1, [x0]
    dsb     sy
    /* 2) Paint the continuous-splash framebuffer: 16 MB from
       0xA0000000, color encodes the entry EL (see header note:
       both colors are RGB<->BGR swap invariant). */
    ldr     x0, =0xA0000000         /* fill cursor = splash base */
    ldr     x2, =0xA1000000         /* fill end = base + 16 MB */
    cmp     x6, #(2 << 2)
    b.eq    3f
    ldr     w1, =0xFFFF00FF         /* not EL2: magenta (R+B full) */
    b       4f
3:  ldr     w1, =0xFF00FF00         /* EL2: pure green (G full) */
4:  str     w1, [x0], #4
    cmp     x0, x2
    b.lo    4b
    dsb     sy
    /* 3) Watchdog arm + first pet - ONLY after the paint (base
       kept in x5 for the pet loop). Same register sequence and
       values as P0B2/P0B3; here it is the secondary return path,
       no longer the only witness. */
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
    /* 4) pet loop: ~5 s per round (2.5e9 spin iterations at
       ~2 cycles each, ~1 GHz nominal; even at 300 MHz a round
       stays under the 36 s bark), 16 rounds, then stop petting
       and park - the bite (if the channel works) lands the
       phone back in MIUI per the NORMAL magic. */
    mov     w4, #16
5:  ldr     x2, =2500000000
6:  sub     x2, x2, #1
    cbnz    x2, 6b
    mov     w1, #1
    str     w1, [x5, #0x04]         /* WDT_RST (pet) */
    dsb     sy
    sub     w4, w4, #1
    cbnz    w4, 5b
7:  b       7b                      /* no more pets: bite -> MIUI */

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
8:  b       8b                      /* spin: bite at ~45 s */
