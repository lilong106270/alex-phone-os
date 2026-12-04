/*
 * Alex Phone OS - P1 board parameter sets.
 *
 * All platform constants that used to be hard-coded for QEMU virt live
 * here, selected at build time:
 *   (default)        BOARD_VIRT    - QEMU virt, PL011 console
 *   -DBOARD_GAUGUIN  BOARD_GAUGUIN - Redmi Note 9 Pro 5G (SM7225),
 *                                    GENI SE UART console
 *
 * gauguin values are PROVISIONAL: they come from the SM7225 bring-up
 * research (goals/alex-phone-os/hidden_files/
 * research-sm7225-gauguin-bringup.md, mainline sm6350.dtsi + LineageOS
 * gauguin sources) and must be re-checked against this unit's stock
 * DTB / boot.img tonight (research section 5.4 checklist). RAM size is
 * deliberately conservative (2 GiB of the 8 GiB fitted); the stock DTB
 * memory map (with its reserved holes) replaces it.
 */
#ifndef APHONE_BOARD_H
#define APHONE_BOARD_H

#if defined(BOARD_GAUGUIN)

/* ---- gauguin / SM7225 (research: sm7225 bring-up brief) ---- */
#define BOARD_NAME_STR     "gauguin"
#define BOARD_CONSOLE_GENI 1
/* Debug UART: QUPv3_0 SE0 @0x888000, qcom,msm-geni-console, SPI 603
   (INTID 635), earlycon=msm_geni_serial,0x888000, serial0 alias.
   STOCK DTB (boot.img dtb segment, FDT3 Orchid) is authoritative here.
   CORRECTION 2026-11-25: the research brief said SE3 @0x98C000 (SPI 356,
   GPIO25/26) - WRONG for gauguin. 0x98C000 is QUPv3 SE9 i2c/spi
   (fsa4480 + pm8008); the ABL debug console is SE0 @0x888000. The
   provisional build's 0x98C000 would have printed to the wrong SE. */
#define BOARD_UART_BASE    0x000888000UL
/* GICv3: GICD 0x17a00000, GICR 0x17a60000 (research section 1.1) */
#define BOARD_GICD_BASE    0x17A00000UL
#define BOARD_GICR_BASE    0x17A60000UL
/* Non-secure physical timer: GIC_PPI 2 -> INTID 18 (research 1.2) */
#define BOARD_TIMER_INTID  18u
/* RAM: DTB-driven at runtime (stock DTB memory node, ABL-patched to the
   fitted 8 GiB); PMM ledger sized for 2 GiB because the MMU only maps
   the low 2 GiB (T0SZ=32, L1[2..3]). pmm_total is capped at this value.
   The low 2 GiB's fixed reserved-memory block (0x80000000..0xA2400000:
   hyp/xbl/smem/qtee/pil_* /modem/splash/dfps, per stock DTB FDT3) is
   reserved out of the PMM free list in pmm_init (gauguin only). */
#define BOARD_PMM_MAX_PAGES 524288u /* 2 GiB / 4K */
/* IMEM restart reason (reboot-to-bootloader), for the dev-loop build.
   Stock DTB FDT3 (this unit, authoritative): qcom,msm-imem@146ab000
   with child restart_reason@65c (compatible
   "qcom,msm-imem-restart_reason", reg <0x65c 0x4>) -> the slot the
   stock kernel's msm-poweroff writes and ABL's GetRebootReason reads.
   Magics are the Qualcomm-wide convention (downstream msm-poweroff.c;
   mainline syscon-reboot-mode DT uses the same values at offset
   0x65c). Full sourcing: gauguin-adapt/research-restart-reason.md.
   The address falls inside the existing L1[0] 1GB device block, so a
   plain MMIO32 write reaches it; no extra mapping. */
#define BOARD_IMEM_BASE             0x146AB000UL
#define BOARD_RESTART_REASON_OFF    0x65CUL
#define BOARD_RESTART_REASON_ADDR   (BOARD_IMEM_BASE + BOARD_RESTART_REASON_OFF)
#define BOARD_RESTART_BOOTLOADER_MAGIC 0x77665500u
#define BOARD_RESTART_NORMAL_MAGIC     0x77665501u
/* SoC MSM watchdog (WDOG variant): stock DTB FDT3 node
   qcom,wdt@17c10000, compatible qcom,msm-watchdog, reg 0x17C10000 /
   0x1000, pure MMIO (no SPMI). FDT bark-time=11000 ms, pet-time=
   9360 ms. Register offsets are the msm_watchdog driver convention
   (RST +0x04 write 1 = pet, EN +0x08 bit0, STS +0x0C, BARK_TIME
   +0x10, BITE_TIME +0x14; count clock 32768 Hz) - NOT yet verified
   on this unit. Full sourcing: gauguin-adapt/research-watchdog.md.
   0x17C10000 sits in the same L1[0] 1GB device block as the IMEM
   slot and the GIC, so a plain MMIO32 write reaches it. */
#define BOARD_WDT_BASE          0x17C10000UL
#define BOARD_WDT_RST_OFF       0x04u
#define BOARD_WDT_EN_OFF        0x08u
#define BOARD_WDT_STS_OFF       0x0Cu
#define BOARD_WDT_BARK_TIME_OFF 0x10u
#define BOARD_WDT_BITE_TIME_OFF 0x14u
/* User VA window: L1[1] (0x40000000). On SM7225, L1[2..3] are the RAM
   identity tables, so the virt choice (0x80000000) would collide. */
#define BOARD_USER_VA_BASE 0x40000000ULL
/* RAM identity map may need a second L2 table (mem_size > 1 GiB) */
#define BOARD_L2B_TABLE    1

#else

/* ---- QEMU virt (P1 baseline, unchanged values) ---- */
#define BOARD_NAME_STR     "virt"
#define BOARD_CONSOLE_GENI 0
#define BOARD_UART_BASE    0x09000000UL /* PL011 UART0 */
#define BOARD_GICD_BASE    0x08000000UL
#define BOARD_GICR_BASE    0x080A0000UL
#define BOARD_TIMER_INTID  30u /* DT PPI 13 -> INTID 30 (measured) */
#define BOARD_PMM_MAX_PAGES 131072u /* 512 MiB / 4K */
#define BOARD_USER_VA_BASE 0x80000000ULL /* L1[2]; L1[1] is RAM here */
#define BOARD_L2B_TABLE    0

#endif

/* console_init(): GENI boards run real early console setup; on PL011
   boards this is a no-op macro so the virt build is bit-identical in
   behaviour (PL011 needs no init for polled TX). */
#if BOARD_CONSOLE_GENI
void geni_console_init(void);
#define console_init() geni_console_init()
#else
#define console_init() do { } while (0)
#endif

#endif /* APHONE_BOARD_H */
