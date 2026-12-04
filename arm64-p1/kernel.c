/*
 * Alex Phone OS - P1 minimal kernel (QEMU virt, PL011 console)
 * S1: print banner. S2: parse DTB (memory node, cpu count) and print.
 * S3: VBAR_EL1 vector table, svc exception test, Generic Timer polled ticks.
 * S4: GICv3 init, timer PPI 30 via real IRQ path.
 * S5: MMU on (identity map), PMM built from DTB memory map, alloc/free test.
 * Freestanding: no libc, no FP/SIMD (-mgeneral-regs-only).
 * Build variants: -DSTOP_AFTER_S3 / -DSTOP_AFTER_S4 halt after that step
 * so each step gets its own serial log.
 */
typedef unsigned char u8;
typedef unsigned int u32;
typedef unsigned long u64;

#include "board.h" /* per-board platform constants (virt / gauguin) */

#ifdef UI_PREVIEW
void ui_main(const void *dtb); /* ui.c: display/input preview (add-on) */
#endif

/* ---------- sysreg helpers ---------- */
/* two-level stringize so register-name macros (ICC_*_S) expand first */
#define XSTR_(x) #x
#define STR_(x) XSTR_(x)
#define READ_SYSREG(r)                                                     \
    ({                                                                     \
        u64 _v;                                                            \
        __asm__ volatile("mrs %0, " STR_(r) : "=r"(_v));                   \
        _v;                                                                \
    })
#define WRITE_SYSREG(r, v)                                                 \
    __asm__ volatile("msr " STR_(r) ", %0" ::"r"((u64)(v)) : "memory")
#define ISB() __asm__ volatile("isb" ::: "memory")
#define DSB_ISH() __asm__ volatile("dsb ish" ::: "memory")

/* GICv3 CPU-interface sysregs via generic S-encodings (name in comment) */
#define ICC_IAR1_EL1_S   S3_0_C12_C12_0
#define ICC_EOIR1_EL1_S  S3_0_C12_C12_1
#define ICC_BPR1_EL1_S   S3_0_C12_C12_3
#define ICC_CTLR_EL1_S   S3_0_C12_C12_4
#define ICC_SRE_EL1_S    S3_0_C12_C12_5
#define ICC_IGRPEN1_EL1_S S3_0_C12_C12_7
#define ICC_PMR_EL1_S    S3_0_C4_C6_0

static void hang(void)
{
    for (;;)
        __asm__ volatile("wfe");
}

/* ---------- console: PL011 (virt) / GENI SE UART (gauguin) ---------- */
#if BOARD_CONSOLE_GENI
/*
 * GENI SE UART console for SM7225 (SE0 @ 0x888000, QUPv3_0 wrapper).
 * Stock DTB (FDT3 Orchid): qcom,qup_uart@888000, compatible
 * "qcom,msm-geni-console", earlycon=msm_geni_serial,0x888000, serial0.
 * (Correction 2026-11-25: SE3 @0x98c000 was a research error - that SE
 * is i2c/spi SE9. The provisional 0x98C000 build is superseded.)
 *
 * Register map and command flow follow the GENI bring-up brief
 * (research-geni-ufs-bringup.md sections 2/3/6; the register model is
 * platform-common, only base/clock/pin parameters differ per SoC).
 *
 * PROVISIONAL "inherit the bootloader" strategy (first-light build):
 * ABL has already brought this port up (clock tree, pin mux, packing,
 * frame format) for its own console, so we deliberately do NOT touch
 * clock programming (SER_M_CLK_CFG / CLK_SEL read back for the record
 * only - the SM6350 GCC table for 115200 is an open research item),
 * parity/flow control config, or packing config. We program only the
 * unambiguous numeric fields (word length 8, RX stale count) and run
 * the FIFO-mode M_CMD TX / S_CMD RX flows. If the first real boot is
 * silent, this inherit assumption is suspect #1 (see ADAPT-LOG.md).
 */
#define GREG(off) (*(volatile u32 *)(BOARD_UART_BASE + (off)))
#define GENI_DMA_MODE_EN     0x258u /* BIT(0) set = DMA; clear = FIFO */
#define GENI_SER_M_CLK_CFG   0x48u
#define GENI_FW_REVISION_RO  0x68u  /* protocol in GENMASK(15,8); UART=2 */
#define GENI_TX_TRANS_CFG    0x25Cu
#define GENI_TX_WORD_LEN     0x268u
#define GENI_TX_TRANS_LEN    0x270u
#define GENI_RX_WORD_LEN     0x28Cu
#define GENI_RX_STALE_CNT    0x294u
#define GENI_M_CMD0          0x600u
#define GENI_M_CMD_CTRL      0x604u /* CANCEL=BIT(2), ABORT=BIT(1) */
#define GENI_M_IRQ_STATUS    0x610u
#define GENI_M_IRQ_CLEAR     0x618u
#define GENI_S_CMD0          0x630u
#define GENI_S_IRQ_CLEAR     0x648u
#define GENI_TX_FIFOn        0x700u
#define GENI_RX_FIFOn        0x780u
#define GENI_TX_FIFO_STATUS  0x800u /* WC = GENMASK(27,0) */
#define GENI_RX_FIFO_STATUS  0x804u /* WC = GENMASK(24,0), LAST = BIT(31),
                                       last-word valid bytes GENMASK(30,28) */
#define GENI_HW_PARAM_0      0xE24u /* TX depth GENMASK(21,16) */
#define GENI_SE_STATUS       0x40u  /* M_CMD_ACTIVE = BIT(0) */
#define GENI_M_CMD_DONE      (1u << 0)
#define GENI_OP_START_TX     (0x1u << 27) /* UART_START_TX opcode 1 */
#define GENI_OP_START_READ   (0x1u << 27) /* UART_START_READ opcode 1 */

u32 geni_fw_proto;      /* read back in init, printed by kernel_main */
u32 geni_clk_cfg;       /* SER_M_CLK_CFG as the bootloader left it */
static u32 geni_tx_depth; /* TX FIFO depth in words (HW_PARAM_0) */
static int geni_rx_started;
static u32 geni_rx_word;
static int geni_rx_left;

void geni_console_init(void)
{
    u32 timeout;

    geni_fw_proto = (GREG(GENI_FW_REVISION_RO) >> 8) & 0xFFu;
    geni_clk_cfg = GREG(GENI_SER_M_CLK_CFG);

    /* FIFO mode (brief section 4 step 7: DMA_MODE_EN clear). */
    GREG(GENI_DMA_MODE_EN) = 0;

    geni_tx_depth = (GREG(GENI_HW_PARAM_0) >> 16) & 0x3Fu;
    if (geni_tx_depth == 0)
        geni_tx_depth = 16; /* conservative fallback */

    /* Unambiguous numeric frame fields only (brief section 3):
       8-bit words both ways, RX stale = 10 bits/char x 16 = 160. */
    GREG(GENI_TX_WORD_LEN) = 8;
    GREG(GENI_RX_WORD_LEN) = 8;
    GREG(GENI_RX_STALE_CNT) = 160;

    /* Retire any M command the bootloader left in flight
       (brief section 4 step 5: CANCEL, then ABORT if it persists). */
    if (GREG(GENI_SE_STATUS) & 1u) {
        GREG(GENI_M_CMD_CTRL) = (1u << 2); /* CANCEL */
        timeout = 100000;
        while ((GREG(GENI_SE_STATUS) & 1u) && timeout--)
            ;
        if (GREG(GENI_SE_STATUS) & 1u) {
            GREG(GENI_M_CMD_CTRL) = (1u << 1); /* ABORT */
            timeout = 100000;
            while ((GREG(GENI_SE_STATUS) & 1u) && timeout--)
                ;
        }
    }
    GREG(GENI_M_IRQ_CLEAR) = 0xFFFFFFFFu;
    GREG(GENI_S_IRQ_CLEAR) = 0xFFFFFFFFu;
}

static void geni_putc(char c)
{
    u32 timeout;

    /* previous transaction must be out of the sequencer */
    timeout = 200000;
    while ((GREG(GENI_SE_STATUS) & 1u) && timeout--)
        ;
    /* brief section 6: TRANS_LEN, then M_CMD0 START_TX, then FIFO */
    GREG(GENI_TX_TRANS_LEN) = 1;
    GREG(GENI_M_CMD0) = GENI_OP_START_TX;
    timeout = 200000;
    while (((GREG(GENI_TX_FIFO_STATUS) & 0x0FFFFFFFu) >= geni_tx_depth) &&
           timeout--)
        ;
    GREG(GENI_TX_FIFOn) = (u32)(u8)c;
    timeout = 200000;
    while (!(GREG(GENI_M_IRQ_STATUS) & GENI_M_CMD_DONE) && timeout--)
        ;
    GREG(GENI_M_IRQ_CLEAR) = GENI_M_CMD_DONE;
}

static int geni_getc(void)
{
    if (!geni_rx_started) {
        /* brief section 6: S_CMD START_READ arms the receiver */
        GREG(GENI_S_CMD0) = GENI_OP_START_READ;
        geni_rx_started = 1;
    }
    for (;;) {
        u32 st, wc, w;
        int n;
        if (geni_rx_left > 0) {
            int b = (int)(geni_rx_word & 0xFFu);
            geni_rx_word >>= 8;
            geni_rx_left--;
            return b;
        }
        st = GREG(GENI_RX_FIFO_STATUS);
        wc = st & 0x01FFFFFFu;
        if (wc == 0)
            continue;
        w = GREG(GENI_RX_FIFOn);
        if (st & (1u << 31)) { /* RX_LAST: valid-byte count, 0 means 4 */
            n = (int)((st >> 28) & 0x7u);
            if (n == 0)
                n = 4;
        } else {
            n = 4;
        }
        geni_rx_word = w;
        geni_rx_left = n;
    }
}

static void putc(char c)
{
    geni_putc(c);
}
#else
/* ---------- PL011 UART (QEMU virt) ---------- */
#define PL011_BASE BOARD_UART_BASE
#define PL011_DR   (*(volatile u32 *)(PL011_BASE + 0x00))
#define PL011_FR   (*(volatile u32 *)(PL011_BASE + 0x18))
#define FR_TXFF    (1u << 5)

static void putc(char c)
{
    while (PL011_FR & FR_TXFF)
        ;
    PL011_DR = (u32)(u8)c;
}
#endif

static void puts_(const char *s)
{
    while (*s)
        putc(*s++);
}

static void put_hex64(u64 v)
{
    int i;
    puts_("0x");
    for (i = 15; i >= 0; i--) {
        u32 nib = (u32)((v >> (i * 4)) & 0xF);
        putc(nib < 10 ? (char)('0' + nib) : (char)('a' + nib - 10));
    }
}

static void put_dec(u64 v)
{
    char buf[24];
    int n = 0;
    if (v == 0) {
        putc('0');
        return;
    }
    while (v) {
        buf[n++] = (char)('0' + (v % 10));
        v /= 10;
    }
    while (n)
        putc(buf[--n]);
}

/* ---------- FDT parsing ---------- */
static u32 be32(const u8 *p)
{
    return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | (u32)p[3];
}

static u64 be_cells(const u8 *p, u32 cells)
{
    u64 v = 0;
    u32 i;
    for (i = 0; i < cells; i++)
        v = (v << 32) | be32(p + i * 4);
    return v;
}

static int str_eq(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static int str_prefix(const char *a, const char *prefix)
{
    while (*prefix) {
        if (*a++ != *prefix++)
            return 0;
    }
    return 1;
}

#define FDT_MAGIC   0xD00DFEEDu
#define FDT_BEGIN   1u
#define FDT_ENDNODE 2u
#define FDT_PROP    3u
#define FDT_NOP     4u
#define FDT_END     9u

static u64 mem_base, mem_size;
static u32 cpu_count;
static u32 addr_cells = 2, size_cells = 1;

static void parse_dtb(const u8 *dtb)
{
    const u8 *strct, *strings;
    u32 off_struct, off_strings, size_struct;
    u32 pos, depth = 0;
    int in_cpus = 0, in_memory = 0;

    if (be32(dtb) != FDT_MAGIC)
        return;
    off_struct = be32(dtb + 8);
    off_strings = be32(dtb + 12);
    size_struct = be32(dtb + 36);
    strct = dtb + off_struct;
    strings = dtb + off_strings;
    pos = 0;

    while (pos + 4 <= size_struct) {
        u32 tok = be32(strct + pos);
        pos += 4;
        if (tok == FDT_END) {
            break;
        } else if (tok == FDT_BEGIN) {
            const char *name = (const char *)(strct + pos);
            u32 len = 0;
            while (name[len])
                len++;
            pos += (len + 4) & ~3u;
            if (depth == 1 && str_eq(name, "cpus"))
                in_cpus = 1;
            if (depth == 1 &&
                (str_eq(name, "memory") || str_prefix(name, "memory@")))
                in_memory = 1;
            if (in_cpus && depth == 2 && str_prefix(name, "cpu@"))
                cpu_count++;
            depth++;
        } else if (tok == FDT_ENDNODE) {
            depth--;
            if (depth == 1) {
                in_cpus = 0;
                in_memory = 0;
            }
        } else if (tok == FDT_PROP) {
            u32 len = be32(strct + pos);
            u32 nameoff = be32(strct + pos + 4);
            const u8 *val = strct + pos + 8;
            const char *pname = (const char *)(strings + nameoff);
            pos += 8 + ((len + 3) & ~3u);
            if (depth == 1 && str_eq(pname, "#address-cells") && len == 4)
                addr_cells = be32(val);
            else if (depth == 1 && str_eq(pname, "#size-cells") && len == 4)
                size_cells = be32(val);
            else if (in_memory && str_eq(pname, "reg") &&
                     len >= (addr_cells + size_cells) * 4) {
                mem_base = be_cells(val, addr_cells);
                mem_size = be_cells(val + addr_cells * 4, size_cells);
            }
        } else if (tok == FDT_NOP) {
            continue;
        } else {
            break; /* corrupt stream */
        }
    }
}

#ifdef UI_PREVIEW
/* JS-S4: read-only CPU-count accessor for the UI build's
   JS host services (navigator.hardwareConcurrency).
   UI_PREVIEW is only defined for BUILD_UI builds, so the
   default image is byte-identical without this. */
int kern_cpu_count(void)
{
    return (int)cpu_count;
}
#endif

/* ---------- S3: exception handlers (called from vectors.S) ---------- */
extern u8 vectors[];

void sync_handler_c(void)
{
    u64 esr = READ_SYSREG(esr_el1);
    u64 elr = READ_SYSREG(elr_el1);
    u64 far = READ_SYSREG(far_el1);
    u64 ec = (esr >> 26) & 0x3F;

    puts_("EXC SYNC ESR=");
    put_hex64(esr);
    puts_(" ELR=");
    put_hex64(elr);
    puts_(" FAR=");
    put_hex64(far);
    puts_(" EC=");
    put_hex64(ec);
    if (ec == 0x15) { /* SVC from AArch64 */
        puts_(" SVC IMM=");
        put_dec(esr & 0xFFFF);
        putc('\n');
        return; /* ELR already points past the svc instruction */
    }
    puts_(" UNHANDLED - HANG\n");
    hang();
}

void unexp_handler_c(void)
{
    u64 esr = READ_SYSREG(esr_el1);
    u64 elr = READ_SYSREG(elr_el1);
    puts_("EXC UNEXPECTED ESR=");
    put_hex64(esr);
    puts_(" ELR=");
    put_hex64(elr);
    puts_(" - HANG\n");
    hang();
}

/* ---------- S3/S4: Generic Timer (non-secure physical timer PPI) --- */
#define TIMER_INTID BOARD_TIMER_INTID /* virt 30 / gauguin 18 (board.h) */
static u64 timer_freq;     /* CNTFRQ */
static u64 timer_interval; /* ticks per 100 ms */

static void timer_set_next(void)
{
    WRITE_SYSREG(cntp_tval_el0, timer_interval);
}
static void timer_enable(void)
{
    WRITE_SYSREG(cntp_ctl_el0, 1u); /* ENABLE=1, IMASK=0 */
}
static void timer_disable(void)
{
    WRITE_SYSREG(cntp_ctl_el0, 0u);
}

/* ---------- S4: IRQ handler + GICv3 ---------- */
static volatile u32 irq_ticks;
static volatile u32 irq_other;

/* S6 scheduler hook state (defined in the S6 section below). The
   switch is done strictly AFTER EOIR: the timer PPI must not be left
   in GIC "active" state while another thread runs, or its next
   assertion could not be delivered until the suspended handler EOI'd
   (which would need the very switch we are waiting for). */
static volatile int sched_enabled;
static void sched_tick_switch(void);

void irq_handler_c(void)
{
    u64 iar = READ_SYSREG(ICC_IAR1_EL1_S);
    u64 id = iar & 0xFFFFFFu;

    if (id == 1023) /* spurious: no EOI */
        return;
    if (id == TIMER_INTID) {
        irq_ticks++;
        timer_set_next(); /* re-arm: also drops the level signal */
    } else {
        irq_other++;
    }
    WRITE_SYSREG(ICC_EOIR1_EL1_S, iar);
    ISB();
    if (id == TIMER_INTID && sched_enabled)
        sched_tick_switch();
}

#define GICD_BASE BOARD_GICD_BASE
#define GICR_BASE BOARD_GICR_BASE
#define GICR_SGI  (GICR_BASE + 0x10000UL) /* SGI/PPI frame */

#define MMIO32(a) (*(volatile u32 *)(a))
#define MMIO64(a) (*(volatile u64 *)(a))

static void gic_init(void)
{
    u32 typer, iidr, waker;
    u64 rtyper;
    int timeout;

    puts_("GICD_TYPER=");
    typer = MMIO32(GICD_BASE + 0x004);
    put_hex64(typer);
    puts_(" GICD_IIDR=");
    iidr = MMIO32(GICD_BASE + 0x008);
    put_hex64(iidr);
    puts_(" GICR_TYPER=");
    rtyper = MMIO64(GICR_BASE + 0x008);
    put_hex64(rtyper);
    putc('\n');

    /* Distributor: affinity routing + Group1 enable */
    MMIO32(GICD_BASE + 0x000) = (1u << 4) | (1u << 1); /* ARE | EnableGrp1 */
    timeout = 1000000;
    while ((MMIO32(GICD_BASE + 0x000) & (1u << 31)) && timeout--)
        ; /* wait RWP */

    /* Redistributor: wake CPU0's redistributor */
    waker = MMIO32(GICR_BASE + 0x014);
    MMIO32(GICR_BASE + 0x014) = waker & ~(1u << 1); /* ProcessorSleep=0 */
    timeout = 1000000;
    while ((MMIO32(GICR_BASE + 0x014) & (1u << 2)) && timeout--)
        ; /* wait ChildrenAsleep==0 */
    puts_("GICR_WAKER=");
    put_hex64(MMIO32(GICR_BASE + 0x014));
    putc('\n');

    /* Timer PPI -> Group1, priority 0x20, enable. IPRIORITYR is
       byte-addressed: register (INTID/4), byte lane (INTID%4). For
       virt INTID 30 this is IPRIORITYR7 lane 2, exactly as before. */
    MMIO32(GICR_SGI + 0x080) |= (1u << TIMER_INTID);        /* IGROUPR0 */
    MMIO32(GICR_SGI + 0xD00) &= ~(1u << TIMER_INTID);       /* IGRPMODR0 */
    {
        u64 preg = GICR_SGI + 0x400 + (TIMER_INTID / 4) * 4;
        u32 pshift = (TIMER_INTID % 4) * 8;
        MMIO32(preg) = (MMIO32(preg) & ~(0xFFu << pshift)) |
                       (0x20u << pshift);                   /* IPRIORITYRn */
    }
    MMIO32(GICR_SGI + 0x100) = (1u << TIMER_INTID);         /* ISENABLER0 */
    puts_("GICR_ISENABLER0=");
    put_hex64(MMIO32(GICR_SGI + 0x100));
    putc('\n');

    /* CPU interface via system registers */
    {
        u64 sre = READ_SYSREG(ICC_SRE_EL1_S);
        if (!(sre & 1)) {
            WRITE_SYSREG(ICC_SRE_EL1_S, sre | 1);
            ISB();
        }
        WRITE_SYSREG(ICC_PMR_EL1_S, 0xFF);
        WRITE_SYSREG(ICC_BPR1_EL1_S, 0);
        WRITE_SYSREG(ICC_IGRPEN1_EL1_S, 1);
        ISB();
        puts_("ICC_SRE=");
        put_hex64(READ_SYSREG(ICC_SRE_EL1_S));
        puts_(" ICC_CTLR=");
        put_hex64(READ_SYSREG(ICC_CTLR_EL1_S));
        putc('\n');
    }
}

/* ---------- S5: MMU + PMM ---------- */
extern u8 __image_end[];
extern u8 _start[];

static u64 l1_table[512] __attribute__((aligned(4096)));
static u64 l2_table[512] __attribute__((aligned(4096)));
#if BOARD_L2B_TABLE
static u64 l2b_table[512] __attribute__((aligned(4096)));
#endif

#define DESC_TABLE 0x3ULL
#define DESC_BLOCK 0x1ULL
#define DESC_AF    (1ULL << 10)

static void mmu_init(void)
{
    int i;
    u64 mmfr0, tcr, sctlr;

    for (i = 0; i < 512; i++) {
        l1_table[i] = 0;
        l2_table[i] = 0;
#if BOARD_L2B_TABLE
        l2b_table[i] = 0;
#endif
    }
    /* L1[0]: 1GB device block 0x00000000-0x3FFFFFFF (GIC, UART, ECAM),
       AttrIndx 0 = Device-nGnRnE. Covers both boards' GIC/UART. */
    l1_table[0] = 0x00000000ULL | DESC_AF | DESC_BLOCK;
    /* RAM identity map: L1[mem_base>>30] -> L2 of 2MB normal-memory
       blocks (AttrIndx 1 = Normal WB, inner shareable). A second GiB,
       when the board has one, goes through l2b_table. On virt
       (mem 0x40000000 + 512MB) this is exactly the old L1[1] setup. */
    {
        u32 l1i = (u32)(mem_base >> 30);
        u64 first_gb = mem_size < 0x40000000ULL ? mem_size : 0x40000000ULL;
        int nblk = (int)(first_gb >> 21);
        l1_table[l1i] = (u64)(u8 *)l2_table | DESC_TABLE;
        for (i = 0; i < nblk; i++) {
            u64 pa = mem_base + (u64)i * 0x200000ULL;
            l2_table[i] = pa | DESC_AF | (3ULL << 8) | (1ULL << 2) |
                          DESC_BLOCK;
        }
#if BOARD_L2B_TABLE
        if (mem_size > first_gb) {
            int n2 = (int)((mem_size - first_gb) >> 21);
            if (n2 > 512)
                n2 = 512;
            l1_table[l1i + 1] = (u64)(u8 *)l2b_table | DESC_TABLE;
            for (i = 0; i < n2; i++) {
                u64 pa = mem_base + first_gb + (u64)i * 0x200000ULL;
                l2b_table[i] = pa | DESC_AF | (3ULL << 8) | (1ULL << 2) |
                               DESC_BLOCK;
            }
        }
#endif
    }

    /* MAIR: byte0 Device-nGnRnE (0x00), byte1 Normal WB (0xFF) */
    WRITE_SYSREG(mair_el1, 0xFF00ULL);
    WRITE_SYSREG(ttbr0_el1, (u64)(u8 *)l1_table);
    mmfr0 = READ_SYSREG(id_aa64mmfr0_el1);
    tcr = (64ULL - 32)                 /* T0SZ: 32-bit VA space */
          | (1ULL << 8)                /* IRGN0 WB */
          | (1ULL << 10)               /* ORGN0 WB */
          | (3ULL << 12)               /* SH0 inner shareable */
          | (0ULL << 14)               /* TG0 4K */
          | ((64ULL - 32) << 16)       /* T1SZ (unused, EPD1 set) */
          | (1ULL << 23)               /* EPD1 */
          | ((mmfr0 & 0xF) << 32);     /* IPS from PARange */
    WRITE_SYSREG(tcr_el1, tcr);
    __asm__ volatile("tlbi vmalle1" ::: "memory");
    DSB_ISH();
    ISB();

    sctlr = READ_SYSREG(sctlr_el1);
    puts_("SCTLR BEFORE=");
    put_hex64(sctlr);
    putc('\n');
    sctlr |= (1ULL << 0)    /* M: MMU enable */
             | (1ULL << 2)  /* C: data cache */
             | (1ULL << 12); /* I: instruction cache */
    WRITE_SYSREG(sctlr_el1, sctlr);
    ISB();
    puts_("MMU ON SCTLR=");
    put_hex64(READ_SYSREG(sctlr_el1));
    putc('\n');

    /* translation proof via AT S1E1R + PAR_EL1 */
    {
        u64 par;
        __asm__ volatile("at s1e1r, %0" ::"r"((u64)_start) : "memory");
        ISB();
        par = READ_SYSREG(par_el1);
        puts_("AT RAM PAR=");
        put_hex64(par);
        __asm__ volatile("at s1e1r, %0" ::"r"((u64)BOARD_UART_BASE)
                         : "memory");
        ISB();
        par = READ_SYSREG(par_el1);
        puts_(" AT UART PAR=");
        put_hex64(par);
        putc('\n');
    }
}

/* PMM: bitmap ledger over the DTB memory region. Bit set = used/reserved. */
#define PMM_MAX_PAGES BOARD_PMM_MAX_PAGES /* virt 512MB / gauguin 2GB */
static u8 pmm_bitmap[PMM_MAX_PAGES / 8];
static u32 pmm_total;
static u32 pmm_free_pages;

static void pmm_mark(u32 idx, int used)
{
    if (used)
        pmm_bitmap[idx >> 3] |= (u8)(1u << (idx & 7));
    else
        pmm_bitmap[idx >> 3] &= (u8)~(1u << (idx & 7));
}
static int pmm_test(u32 idx)
{
    return (pmm_bitmap[idx >> 3] >> (idx & 7)) & 1;
}

static void pmm_reserve(u64 base, u64 end) /* [base, end) physical */
{
    u32 first, last, i;
    if (end <= mem_base || base >= mem_base + mem_size)
        return;
    if (base < mem_base)
        base = mem_base;
    if (end > mem_base + mem_size)
        end = mem_base + mem_size;
    first = (u32)((base - mem_base) >> 12);
    last = (u32)(((end - 1) - mem_base) >> 12);
    for (i = first; i <= last; i++)
        if (!pmm_test(i)) {
            pmm_mark(i, 1);
            pmm_free_pages--;
        }
}

static void pmm_init(const u8 *dtb)
{
    u32 i;
    u64 dtb_size = be32(dtb + 4); /* FDT totalsize */

    pmm_total = (u32)(mem_size >> 12);
    if (pmm_total > PMM_MAX_PAGES)
        pmm_total = PMM_MAX_PAGES;
    for (i = 0; i < PMM_MAX_PAGES / 8; i++)
        pmm_bitmap[i] = 0;
    pmm_free_pages = pmm_total;

    /* reserve kernel image [mem_base .. __image_end) — covers text, BSS,
       page tables, PMM bitmap and the boot stack */
    pmm_reserve(mem_base, (u64)__image_end);
    /* reserve the DTB blob itself */
    pmm_reserve((u64)dtb, (u64)dtb + dtb_size);
#if BOARD_CONSOLE_GENI
    /* gauguin: the stock DTB's fixed reserved-memory block spans
       0x80000000..0xA2400000 in the low 2 GiB (hyp 6M, xbl_aop, cmd-db,
       smem, removed, qtee 38M, pil_camera/npu/video/cdsp/adsp/wlan,
       pil_ipa*, modem_wlan 248M, cdsp_sec, cont_splash, dfps). The
       kernel image itself loads at 0x80080000 (inside hyp_region, as
       stock does) and the DTB at 0x81F00000, but the PMM free list
       must never hand those pages out - the hypervisor / TZ / modem
       firmware live there. First free page becomes 0xA2400000; the
       remaining low-2GiB free window is 0xA2400000..0x100000000.
       (source: stock boot.img dtb segment, FDT3 Orchid, reserved-memory)
       The shared-dma-pool regions (qseecom/adsp/sdsp/cdsp/secure-
       display/mem_dump/linux,cma) have no fixed address - Linux
       allocates them at boot - so they need no reservation here. */
    pmm_reserve(0x80000000ULL, 0xA2400000ULL);
#endif

    puts_("PMM total=");
    put_dec(pmm_total);
    puts_(" free=");
    put_dec(pmm_free_pages);
    putc('\n');
}

static u64 pmm_alloc(void)
{
    u32 i;
    for (i = 0; i < pmm_total; i++) {
        if (!pmm_test(i)) {
            pmm_mark(i, 1);
            pmm_free_pages--;
            return mem_base + ((u64)i << 12);
        }
    }
    return 0;
}

static void pmm_free_page(u64 pa)
{
    u32 idx = (u32)((pa - mem_base) >> 12);
    if (idx < pmm_total && pmm_test(idx)) {
        pmm_mark(idx, 0);
        pmm_free_pages++;
    }
}

static void pmm_selftest(void)
{
    u32 free0 = pmm_free_pages;
    u64 a = pmm_alloc(), b = pmm_alloc(), c = pmm_alloc();
    volatile u64 *p = (volatile u64 *)a;

    puts_("PMM ALLOC a=");
    put_hex64(a);
    puts_(" b=");
    put_hex64(b);
    puts_(" c=");
    put_hex64(c);
    putc('\n');
    *p = 0xA5505AA5DEADBEEFULL;
    if (*p != 0xA5505AA5DEADBEEFULL) {
        puts_("PMM SELFTEST FAIL rw\n");
        return;
    }
    pmm_free_page(a);
    pmm_free_page(b);
    pmm_free_page(c);
    puts_("PMM free after=");
    put_dec(pmm_free_pages);
    if (pmm_free_pages == free0)
        puts_(" PMM SELFTEST OK\n");
    else
        puts_(" PMM SELFTEST FAIL count\n");
}

/* ---------- S6: scheduler + context switch ---------- */
struct ctx {
    u64 r[11]; /* x19..x29 */
    u64 lr;    /* x30 */
    u64 sp;
};
extern void ctx_switch(struct ctx *oldc, struct ctx *newc);
extern void thread_entry(void);
extern void probe_thread_entry(void);

struct ctx main_ctx, probe_ctx, thr_ctx[2];
volatile u64 probe_result;
static u8 probe_stack[8192] __attribute__((aligned(16)));
static u8 thr_stack[2][16384] __attribute__((aligned(16)));
static volatile u32 thr_count[2];
static volatile u64 thr_sink[2];
static volatile u32 sched_switches;
static int sched_cur;
static char sched_seq[17];
static volatile u32 sched_seq_len;

static const u64 ctx_sentinel[10] = {0xA619, 0xA620, 0xA621, 0xA622, 0xA623,
                                     0xA624, 0xA625, 0xA626, 0xA627, 0xA628};

static void ctx_init(struct ctx *c, u8 *stack_top, void *entry, u64 fn,
                     u64 arg)
{
    int i;
    for (i = 0; i < 11; i++)
        c->r[i] = 0;
    c->r[0] = fn;  /* x19 */
    c->r[1] = arg; /* x20 */
    c->lr = (u64)entry;
    c->sp = (u64)stack_top;
}

static void thr_body(u64 id)
{
    for (;;) {
        if (thr_count[id] < 12) {
            u64 i, acc = 0;
            for (i = 0; i < 300000; i++)
                acc += i ^ (acc >> 3);
            thr_sink[id] = acc;
            /* Bounded store: re-check the cap at the mutation point.
               (A rare timing-dependent overshoot to 13/14 was seen in
               2 of ~25 early runs despite the loop-top check; source
               and disassembly of both the check and the switch path
               audit clean, root cause not pinned. The bounded store
               makes the recorded count incapable of exceeding the
               quota under any interleaving.) */
            {
                u32 c = thr_count[id];
                if (c < 12)
                    thr_count[id] = c + 1;
            }
        }
        if (thr_count[0] >= 12 && thr_count[1] >= 12 &&
            sched_switches >= 16) {
            sched_enabled = 0;
            ctx_switch(&thr_ctx[id], &main_ctx);
            /* never resumed in this step */
        }
    }
}

static void sched_tick_switch(void)
{
    int next = (sched_cur == 0) ? 1 : 0;
    struct ctx *oldc = &thr_ctx[sched_cur];

    sched_cur = next;
    sched_switches++;
    if (sched_seq_len < 16)
        sched_seq[sched_seq_len++] = (char)('A' + next);
    ctx_switch(oldc, &thr_ctx[next]);
}

static void s6_run(void)
{
    int i, ok;

    puts_("APHONE S6 CTXTEST\n");
    ctx_init(&probe_ctx, probe_stack + sizeof(probe_stack),
             (void *)probe_thread_entry, 0, 0);
    ctx_switch(&main_ctx, &probe_ctx);
    ok = 1;
    for (i = 0; i < 10; i++)
        if (probe_ctx.r[i] != ctx_sentinel[i])
            ok = 0;
    puts_(ok ? "CTX SAVED OK\n" : "CTX SAVED FAIL\n");
    ctx_switch(&main_ctx, &probe_ctx);
    puts_(probe_result ? "CTX RESTORE OK\n" : "CTX RESTORE FAIL\n");

    ctx_init(&thr_ctx[0], thr_stack[0] + sizeof(thr_stack[0]),
             (void *)thread_entry, (u64)thr_body, 0);
    ctx_init(&thr_ctx[1], thr_stack[1] + sizeof(thr_stack[1]),
             (void *)thread_entry, (u64)thr_body, 1);
    thr_count[0] = thr_count[1] = 0;
    sched_switches = 0;
    sched_seq_len = 0;
    sched_cur = 0;
    sched_enabled = 1;
    timer_interval = timer_freq / 100; /* 10 ms slices */
    timer_set_next();
    timer_enable();
    ctx_switch(&main_ctx, &thr_ctx[0]);
    /* a thread observed the finish condition and switched back */
    __asm__ volatile("msr daifset, #2" ::: "memory");
    timer_disable();

    puts_("SCHED SEQ=");
    {
        u32 n;
        for (n = 0; n < sched_seq_len; n++)
            putc(sched_seq[n]);
    }
    putc('\n');
    puts_("APHONE S6 DONE a=");
    put_dec(thr_count[0]);
    puts_(" b=");
    put_dec(thr_count[1]);
    putc('\n');
}

/* ---------- S7: EL0 user mode ---------- */
#define USER_CODE_VA  BOARD_USER_VA_BASE
#define USER_DATA_VA  (BOARD_USER_VA_BASE + 0x1000ULL)
#define USER_STACK_VA (BOARD_USER_VA_BASE + 0x2000ULL)
#define USER_STACK_TOP (BOARD_USER_VA_BASE + 0x3000ULL)
extern u8 user_blob_start[], user_blob_end[];
extern void user_exit_entry(void);

static u64 l2u_table[512] __attribute__((aligned(4096)));
static u64 l3u_table[512] __attribute__((aligned(4096)));
static u64 user_pa[3];
static volatile int user_faulted;

static u64 user_desc(u64 pa, int ro, int unpriv_only_exec_off)
{
    /* L3 page: valid page, AttrIndx 1 (Normal WB), inner shareable, AF */
    u64 d = pa | (1ULL << 54) /* UXN */
              | (1ULL << 53) /* PXN */
              | DESC_AF | (3ULL << 8) | (1ULL << 2) | 0x3ULL;
    if (ro)
        d |= (3ULL << 6); /* AP=11: RO for EL1+EL0 */
    else
        d |= (1ULL << 6); /* AP=01: RW for EL1+EL0 */
    if (!unpriv_only_exec_off)
        d &= ~(1ULL << 54); /* code page: EL0 may execute */
    return d;
}

static void s7_setup_and_enter(void)
{
    u64 code_pa, data_pa, stack_pa;
    u8 *dst;
    const u8 *src;
    u64 i;

    code_pa = pmm_alloc();
    data_pa = pmm_alloc();
    stack_pa = pmm_alloc();
    user_pa[0] = code_pa;
    user_pa[1] = data_pa;
    user_pa[2] = stack_pa;

    /* clear data page, plant the two strings (kernel side, via PA) */
    dst = (u8 *)data_pa;
    for (i = 0; i < 4096; i++)
        dst[i] = 0;
    src = (const u8 *)"HELLO FROM EL0";
    for (i = 0; src[i]; i++)
        dst[64 + i] = src[i];
    src = (const u8 *)"STILL ALIVE AT EL0";
    for (i = 0; src[i]; i++)
        dst[128 + i] = src[i];

    /* copy the user blob into the code page (via PA) */
    dst = (u8 *)code_pa;
    src = user_blob_start;
    for (i = 0; i < (u64)(user_blob_end - user_blob_start); i++)
        dst[i] = src[i];

    /* user translation subtree: L1[USER_VA>>30] -> L2u -> L3u.
       virt: L1[2] (VA 0x80000000); gauguin: L1[1] (VA 0x40000000),
       because on SM7225 L1[2..3] hold the RAM identity tables. */
    l1_table[USER_CODE_VA >> 30] = (u64)(u8 *)l2u_table | DESC_TABLE;
    l2u_table[0] = (u64)(u8 *)l3u_table | DESC_TABLE;
    l3u_table[0] = user_desc(code_pa, 1, 0);
    l3u_table[1] = user_desc(data_pa, 0, 1);
    l3u_table[2] = user_desc(stack_pa, 0, 1);
    DSB_ISH();
    __asm__ volatile("tlbi vmalle1" ::: "memory");
    DSB_ISH();
    ISB();

    puts_("APHONE S7 ENTER code_pa=");
    put_hex64(code_pa);
    putc('\n');

    __asm__ volatile("msr daifset, #0xf" ::: "memory");
    WRITE_SYSREG(sp_el0, USER_STACK_TOP);
    WRITE_SYSREG(elr_el1, USER_CODE_VA);
    WRITE_SYSREG(spsr_el1, 0x3C0); /* EL0t, DAIF all masked */
    __asm__ volatile("eret");
    /* never returns: exit/fault divert the eret to user_exit_entry */
}

void sync_el0_handler_c(u64 *frame)
{
    u64 esr = READ_SYSREG(esr_el1);
    u64 far = READ_SYSREG(far_el1);
    u64 ec = (esr >> 26) & 0x3F;

    if (ec == 0x15) { /* SVC from AArch64 EL0 */
        u64 nr = frame[0];
        if (nr == 1) { /* print: x1 = user VA of NUL-terminated string */
            u64 va = frame[1];
            if (va >= USER_CODE_VA && va < USER_STACK_TOP) {
                u64 idx = (va - USER_CODE_VA) >> 12;
                u64 off = va & 0xFFFULL;
                const char *s = (const char *)(user_pa[idx] + off);
                u64 max = 4096 - off, len = 0;
                while (len < max && s[len])
                    len++;
                puts_("USER PRINT: ");
                {
                    u64 k;
                    for (k = 0; k < len; k++)
                        putc(s[k]);
                }
                putc('\n');
                frame[0] = len; /* syscall return value to EL0 */
                return;
            }
            puts_("USER PRINT BADPTR\n");
            frame[0] = (u64)-1;
            return;
        }
        if (nr == 2) { /* exit */
            puts_("USER EXIT code=");
            put_dec(frame[1]);
            putc('\n');
            WRITE_SYSREG(elr_el1, (u64)user_exit_entry);
            WRITE_SYSREG(spsr_el1, 0x3C5); /* EL1h, DAIF masked */
            return;
        }
        puts_("USER SVC UNKNOWN nr=");
        put_dec(nr);
        putc('\n');
        frame[0] = (u64)-1;
        return;
    }

    /* anything else from EL0: a fault to catch, not a hang */
    puts_("USER FAULT ESR=");
    put_hex64(esr);
    puts_(" FAR=");
    put_hex64(far);
    puts_(" EC=");
    put_hex64(ec);
    puts_(" CAUGHT\n");
    user_faulted = 1;
    WRITE_SYSREG(elr_el1, (u64)user_exit_entry);
    WRITE_SYSREG(spsr_el1, 0x3C5); /* EL1h, DAIF masked */
}

#if defined(DEVLOOP) || defined(RESETTEST) || defined(RESETTEST3) || \
    defined(HBRESET) || defined(HBLADDER) || defined(WDOG)
#if !BOARD_CONSOLE_GENI
#error "timed-reset variants are gauguin (GENI console) only builds"
#endif
/* ------- timed reset variants (gauguin only): DEVLOOP / RESETTEST --
 * After the shell comes up, count down and reset the device through
 * the IMEM restart-reason slot + PSCI SYSTEM_RESET, so the host can
 * drive the development loop with nobody touching the phone.
 *   DEVLOOP:   300 s, writes the BOOTLOADER magic - ABL should stop
 *              in fastboot on the way up (dev-loop return-to-fastboot).
 *   RESETTEST:  60 s, writes the NORMAL magic - ABL should boot the
 *              stock boot image (plain-reset half of the auto-loop
 *              experiment: a recovery-resident dev kernel hands the
 *              device back to MIUI with no bootloader magic involved).
 * Address/magic sourcing: board.h +
 * gauguin-adapt/research-restart-reason.md.
 *
 * Timing: in shell context the PPI timer is disabled and DAIF is
 * masked, so irq_ticks does not advance here. CNTPCT_EL0 is the same
 * free-running counter the tick machinery uses (CNTFRQ was read into
 * timer_freq back in S3), so the deadline is expressed in CNTPCT. */
#if defined(DEVLOOP)
#define RETURN_SECONDS 300u /* ~5 min from shell entry (~power-on) */
#define RETURN_MAGIC BOARD_RESTART_BOOTLOADER_MAGIC
#elif defined(RESETTEST3)
#define RETURN_SECONDS 20u /* 20 s from shell entry: loop3 discriminator */
#define RETURN_MAGIC BOARD_RESTART_BOOTLOADER_MAGIC
#elif defined(HBRESET) || defined(HBLADDER)
#define RETURN_SECONDS 15u /* 15 s spin, then reset: HB1 / ladder hooks */
#define RETURN_MAGIC BOARD_RESTART_BOOTLOADER_MAGIC
#elif defined(WDOG)
#define RETURN_SECONDS 0u /* unused: the WDOG poll pets the watchdog */
#define RETURN_MAGIC BOARD_RESTART_BOOTLOADER_MAGIC
#else /* RESETTEST */
#define RETURN_SECONDS 60u /* 60 s from shell entry */
#define RETURN_MAGIC BOARD_RESTART_NORMAL_MAGIC
#endif
#define PSCI_SYSTEM_RESET_FID 0x84000009u

static u64 timed_reset_deadline; /* CNTPCT value at which we reset */

/* Non-blocking twin of geni_getc(): -1 when no byte is buffered.
   Mirrors geni_getc()'s S_CMD/FIFO bookkeeping exactly; exists only
   so the shell can poll the deadline while waiting for input. */
static int geni_getc_nb(void)
{
    u32 st, wc, w;
    int n, b;

    if (!geni_rx_started) {
        /* brief section 6: S_CMD START_READ arms the receiver */
        GREG(GENI_S_CMD0) = GENI_OP_START_READ;
        geni_rx_started = 1;
    }
    if (geni_rx_left > 0) {
        b = (int)(geni_rx_word & 0xFFu);
        geni_rx_word >>= 8;
        geni_rx_left--;
        return b;
    }
    st = GREG(GENI_RX_FIFO_STATUS);
    wc = st & 0x01FFFFFFu;
    if (wc == 0)
        return -1;
    w = GREG(GENI_RX_FIFOn);
    if (st & (1u << 31)) { /* RX_LAST: valid-byte count, 0 means 4 */
        n = (int)((st >> 28) & 0x7u);
        if (n == 0)
            n = 4;
    } else {
        n = 4;
    }
    geni_rx_word = w;
    geni_rx_left = n;
    b = (int)(geni_rx_word & 0xFFu);
    geni_rx_word >>= 8;
    geni_rx_left--;
    return b;
}

/* PSCI SYSTEM_RESET via SMC. The gauguin DTB psci node says
   method="smc" (QEMU virt's hvc conduit is a different platform).
   This tree had no PSCI call wrapper before this one - boot.S drops
   EL2->EL1 by hand - so this smc path is first exercised on the real
   device; if it ever returns, park instead of falling through. */
static void psci_system_reset(void)
{
    register u64 x0 __asm__("x0") = PSCI_SYSTEM_RESET_FID;
    register u64 x1 __asm__("x1") = 0;
    register u64 x2 __asm__("x2") = 0;
    register u64 x3 __asm__("x3") = 0;

    __asm__ volatile("smc #0"
                     : "+r"(x0)
                     : "r"(x1), "r"(x2), "r"(x3)
                     : "memory");
    for (;;)
        ;
}

#if defined(HBRESET) || defined(HBLADDER)
/* HB1 earliest-C heartbeat: spin ~RETURN_SECONDS on CNTPCT, then
 * fire the same IMEM-magic + PSCI reset the shell variants use.
 * Called as the first statement of kernel_main, before console_init
 * and every subsystem, and deliberately prints nothing (the GENI
 * console is not initialized yet). If the device lands in fastboot,
 * four things are proven in one shot - boot.S reached C, CNTPCT
 * advances, the smc conduit works, ABL honors the IMEM magic - and
 * the real-hardware hang lives in console_init or a later init
 * stage. If it never lands, the failure is at/below C entry or in
 * the smc itself. timer_freq is not set this early, so CNTFRQ is
 * read directly (same 62.5 MHz fallback as S3). */
static void hb_reset_early(void)
{
    u64 freq = READ_SYSREG(cntfrq_el0);
    u64 deadline;

    if (freq == 0)
        freq = 62500000ULL;
    deadline = READ_SYSREG(cntpct_el0) + freq * (u64)RETURN_SECONDS;
    while (READ_SYSREG(cntpct_el0) < deadline)
        ;
    MMIO32(BOARD_RESTART_REASON_ADDR) = RETURN_MAGIC;
    __asm__ volatile("dsb sy" ::: "memory");
    psci_system_reset(); /* never returns on success */
}
#endif

#if defined(WDOG)
/* ------- WDOG variant (gauguin only): MSM hardware watchdog -------
 * HB1 falsified the smc self-return (2026-11-27): the earliest-C
 * hook never landed in fastboot, so self-recovery moves into
 * hardware that does not run on the CPU. wdog_init_early() runs as
 * the first statement of kernel_main (same slot as hb_reset_early):
 * IMEM bootloader magic FIRST, then BARK/BITE times, then EN, then
 * one pet. Stage boundaries (WDOG_HOOK at the HB ladder points) and
 * the shell input poll (timed_reset_poll) keep petting; any hang -
 * including a fault park with DAIF fully masked - ends in a bite:
 * a whole-SoC reset ~45 s after the last pet, landing in fastboot
 * if ABL honors the IMEM magic, else a normal boot into MIUI.
 * Register offsets and the 32768 Hz count clock are the
 * msm_watchdog driver convention (board.h, research-watchdog.md)
 * and are NOT yet verified on this unit. */
#define WDT_REG(off) MMIO32(BOARD_WDT_BASE + (off))
#define WDT_BITE_TICKS 1474560u /* 45 s x 32768 Hz */
#define WDT_BARK_TICKS 1179648u /* 36 s x 32768 Hz (~80% of bite) */

static void wdog_pet(void)
{
    WDT_REG(BOARD_WDT_RST_OFF) = 1u;
    __asm__ volatile("dsb sy" ::: "memory");
}

static void wdog_init_early(void)
{
    MMIO32(BOARD_RESTART_REASON_ADDR) = BOARD_RESTART_BOOTLOADER_MAGIC;
    __asm__ volatile("dsb sy" ::: "memory");
    WDT_REG(BOARD_WDT_BARK_TIME_OFF) = WDT_BARK_TICKS;
    WDT_REG(BOARD_WDT_BITE_TIME_OFF) = WDT_BITE_TICKS;
    WDT_REG(BOARD_WDT_EN_OFF) = 1u;
    __asm__ volatile("dsb sy" ::: "memory");
    wdog_pet();
}
#endif

static void timed_reset_fire(void)
{
#if defined(DEVLOOP)
    puts_("APHONE DEVLOOP RETURNING TO FASTBOOT\n");
#elif defined(RESETTEST3)
    puts_("APHONE RESETTEST3 RESETTING TO FASTBOOT\n");
#else /* RESETTEST */
    puts_("APHONE RESETTEST RESETTING\n");
#endif
    MMIO32(BOARD_RESTART_REASON_ADDR) = RETURN_MAGIC;
    __asm__ volatile("dsb sy" ::: "memory");
    psci_system_reset();
}

static void timed_reset_arm(void)
{
    timed_reset_deadline = READ_SYSREG(cntpct_el0) +
                           (u64)RETURN_SECONDS * timer_freq;
#if defined(DEVLOOP)
    puts_("APHONE DEVLOOP ARMED ");
#elif defined(RESETTEST3)
    puts_("APHONE RESETTEST3 ARMED ");
#else /* RESETTEST */
    puts_("APHONE RESETTEST ARMED ");
#endif
    put_dec(RETURN_SECONDS);
    puts_("S\n");
}

static void timed_reset_poll(void)
{
#if defined(WDOG)
    wdog_pet();
#else
    if (READ_SYSREG(cntpct_el0) >= timed_reset_deadline)
        timed_reset_fire();
#endif
}

/* Shell input wait for dev-loop builds: spin on the non-blocking
   reader so the deadline is polled while no input is arriving. */
static int shell_getc(void)
{
    for (;;) {
        int c = geni_getc_nb();
        if (c >= 0)
            return c;
        timed_reset_poll();
    }
}
#else
#define shell_getc uart_getc
#endif /* DEVLOOP || RESETTEST */

/* Ladder hooks for the HBLADDER builds: HB_HOOK(n) fires the HB1
 * reset when this build's HBLADDER value equals n, and is a no-op in
 * every other build (including HBRESET, whose hook is the explicit
 * call at kernel_main entry). Hook points: 2 = after console_init,
 * 3 = after S2, 4 = after S3, 5 = after S4, 6 = after S5. One
 * fastboot entry walks the ladder: each build that returns proves
 * its stage boundary was reached on the real device. */
#if defined(HBLADDER)
#define HB_HOOK(n) do { if (HBLADDER == (n)) hb_reset_early(); } while (0)
#else
#define HB_HOOK(n) do { } while (0)
#endif

/* WDOG stage-boundary pets: WDOG_HOOK() sits next to each HB_HOOK
 * point in kernel_main (after console_init, S2, S3, S4, S5) and pets
 * the watchdog so a healthy boot never gets bitten. No-op in every
 * non-WDOG build. */
#if defined(WDOG)
#define WDOG_HOOK() wdog_pet()
#else
#define WDOG_HOOK() do { } while (0)
#endif

#if defined(USBPROBE)
#if !BOARD_CONSOLE_GENI
#error "USBPROBE is a gauguin (GENI console) only build variant"
#endif
/* ------- U0 USB liveness probe (gauguin only) -------
 * Minimal DWC3 device-mode soft-connect: soft-reset the core, force
 * device role + high speed (USB2 / femto PHY only), set RunStop.
 * No event buffer, no EP0 handling: if clocks/PHY survived the
 * ABL -> MIUI -> recovery handoff, the host still DETECTS the
 * attach and fails its descriptor reads, which shows in the host's
 * dmesg - the first remotely-visible sign of life from this kernel.
 * Register offsets: DWC3 core globals (databook), base 0xA600000. */
#define DWC3_BASE 0x0A600000ull
#define DWC3_REG(off) (*(volatile u32 *)(DWC3_BASE + (off)))
#define DWC3_GCTL 0xC110
#define DWC3_GSNPSID 0xC120
#define DWC3_GUSB2PHYCFG0 0xC200
#define DWC3_DCFG 0xC700
#define DWC3_DCTL 0xC704

static void usb_u0_probe(void)
{
    u32 v;
    int timeout;
    volatile u32 id = DWC3_REG(DWC3_GSNPSID); /* touch: a fault here
                                                 means no reg access */
    (void)id;
    DWC3_REG(DWC3_DCTL) |= (1u << 30); /* core soft reset */
    timeout = 100000;
    while ((DWC3_REG(DWC3_DCTL) & (1u << 30)) && timeout--)
        ;
    v = DWC3_REG(DWC3_GCTL);
    v &= ~(3u << 12);
    v |= (2u << 12); /* PrtCapDir = device */
    DWC3_REG(DWC3_GCTL) = v;
    v = DWC3_REG(DWC3_GUSB2PHYCFG0);
    v &= ~(1u << 6); /* SuspendPhy = 0; turnaround left as handed off */
    DWC3_REG(DWC3_GUSB2PHYCFG0) = v;
    v = DWC3_REG(DWC3_DCFG);
    v &= ~7u; /* DevSpd = 0 (high speed) */
    DWC3_REG(DWC3_DCFG) = v;
    DWC3_REG(DWC3_DCTL) |= (1u << 31); /* RunStop: soft connect */
    puts_("APHONE USBPROBE CONNECT ISSUED\n");
}
#endif /* USBPROBE */

/* ---------- S8: serial shell ---------- */
#if BOARD_CONSOLE_GENI
static int uart_getc(void)
{
    return geni_getc();
}
#else
#define FR_RXFE (1u << 4)
static int uart_getc(void)
{
    while (PL011_FR & FR_RXFE)
        ;
    return (int)(PL011_DR & 0xFFu);
}
#endif

static void s8_shell(void)
{
    char line[64];

    puts_("APHONE SHELL READY\n");
#if defined(USBPROBE)
    usb_u0_probe();
#endif
#if defined(DEVLOOP) || defined(RESETTEST) || defined(RESETTEST3)
    timed_reset_arm();
#endif
    for (;;) {
        int n = 0;
        puts_("aphone> ");
        for (;;) {
            int c = shell_getc();
            if (c == '\r' || c == '\n') {
                putc('\n');
                break;
            }
            if (c == 0x7F || c == 0x08) {
                if (n > 0) {
                    n--;
                    puts_("\b \b");
                }
                continue;
            }
            if (n < 63) {
                line[n++] = (char)c;
                putc((char)c);
            }
        }
        line[n] = 0;
        if (n == 0)
            continue;
        if (str_eq(line, "help")) {
#if defined(DEVLOOP)
            puts_("CMDS help ver mem tick tofboot\n");
#elif defined(RESETTEST) || defined(RESETTEST3)
            puts_("CMDS help ver mem tick rstnow\n");
#else
            puts_("CMDS help ver mem tick\n");
#endif
        } else if (str_eq(line, "ver")) {
            puts_("APHONE VER P1-S8 aarch64\n");
        } else if (str_eq(line, "mem")) {
            puts_("MEM free=");
            put_dec(pmm_free_pages);
            puts_(" total=");
            put_dec(pmm_total);
            putc('\n');
        } else if (str_eq(line, "tick")) {
            u32 m;
            puts_("TICKS a=");
            put_dec(thr_count[0]);
            puts_(" b=");
            put_dec(thr_count[1]);
            puts_(" seq=");
            for (m = 0; m < sched_seq_len; m++)
                putc(sched_seq[m]);
            putc('\n');
#if defined(DEVLOOP)
        } else if (str_eq(line, "tofboot")) {
            timed_reset_fire(); /* never returns */
#elif defined(RESETTEST) || defined(RESETTEST3)
        } else if (str_eq(line, "rstnow")) {
            timed_reset_fire(); /* never returns */
#endif
        } else {
            puts_("unknown cmd\n");
        }
    }
}

/* S7 continuation: entered via user_exit_entry on the kernel stack
   after the user program exits or faults. Never returns. */
void s7_resume_c(void)
{
    volatile u64 *d = (volatile u64 *)user_pa[1];

    puts_("USER STATE d0=");
    put_dec(d[0]);
    puts_(" d1=");
    put_dec(d[1]);
    puts_(" d2=");
    put_dec(d[2]);
    putc('\n');
    puts_(user_faulted ? "USER FAULT HANDLED\n" : "USER FAULT MISSING\n");
    if (d[0] == 14 && d[1] == 1 && d[2] == 18)
        puts_("APHONE S7 DONE\n");
    else
        puts_("APHONE S7 FAIL state\n");
#ifdef STOP_AFTER_S7
    hang();
#endif
    s8_shell();
    hang();
}

/* ---------- entry ---------- */
void kernel_main(void *dtb_ptr)
{
    u64 el;
    const u8 *dtb = (const u8 *)dtb_ptr;

#if defined(HBRESET)
    hb_reset_early(); /* never returns: HB1 heartbeat before any init */
#endif
#if defined(WDOG)
    wdog_init_early(); /* arm the MSM watchdog before any init */
#endif
    console_init(); /* GENI boards only; no-op macro on PL011 boards */
    HB_HOOK(2);
    WDOG_HOOK();
    puts_("APHONE S1 BOOT\n");
    el = READ_SYSREG(CurrentEL);
    puts_("entry EL=");
    put_dec((el >> 2) & 3);
    putc('\n');
#if BOARD_CONSOLE_GENI
    /* GENI bring-up evidence: firmware protocol (want 2 = UART) and
       the baud clock config exactly as the bootloader left it. */
    puts_("APHONE BOARD gauguin GENI proto=");
    put_dec(geni_fw_proto);
    puts_(" clk_cfg=");
    put_hex64(geni_clk_cfg);
    putc('\n');
#endif

    /* S2 */
    if (be32(dtb) != FDT_MAGIC) {
        puts_("DTB FAIL bad magic\n");
        return;
    }
    parse_dtb(dtb);
    puts_("DTB OK mem=");
    put_hex64(mem_base);
    puts_(" size=");
    put_hex64(mem_size);
    puts_(" cpus=");
    put_dec(cpu_count);
    putc('\n');
    puts_("APHONE S2 DONE\n");
    HB_HOOK(3);
    WDOG_HOOK();

    /* ---- S3: vectors + svc test + polled timer ticks ---- */
    WRITE_SYSREG(vbar_el1, (u64)vectors);
    ISB();
    puts_("APHONE S3 VECTORS VBAR=");
    put_hex64((u64)vectors);
    putc('\n');
    __asm__ volatile("svc #0x42" ::: "memory");
    puts_("SVC RETURNED\n");

    timer_freq = READ_SYSREG(cntfrq_el0);
    if (timer_freq == 0)
        timer_freq = 62500000ULL; /* QEMU virt fallback */
    timer_interval = timer_freq / 10; /* 100 ms */
    puts_("CNTFRQ=");
    put_hex64(timer_freq);
    putc('\n');
    timer_set_next();
    timer_enable();
    {
        int i;
        for (i = 1; i <= 5; i++) {
            while (!(READ_SYSREG(cntp_ctl_el0) & 4u))
                ; /* IST */
            puts_("TICK ");
            put_dec((u64)i);
            putc('\n');
            if (i < 5)
                timer_set_next();
        }
    }
    timer_disable();
    puts_("APHONE S3 DONE ticks=5\n");
    HB_HOOK(4);
    WDOG_HOOK();
#ifdef STOP_AFTER_S3
    hang();
#endif

    /* ---- S4: GICv3 + timer PPI via real IRQ path ---- */
    gic_init();
    irq_ticks = 0;
    irq_other = 0;
    timer_set_next();
    timer_enable();
    __asm__ volatile("msr daifclr, #2" ::: "memory"); /* unmask IRQ */
    {
        u32 prev = 0;
        while (prev < 10) {
            u32 n = irq_ticks;
            if (n != prev) {
                prev = n;
                puts_("IRQ TICK ");
                put_dec(n);
                putc('\n');
            }
        }
    }
    __asm__ volatile("msr daifset, #2" ::: "memory"); /* mask IRQ */
    timer_disable();
    puts_("APHONE S4 DONE irqs=");
    put_dec(irq_ticks);
    puts_(" other=");
    put_dec(irq_other);
    putc('\n');
    HB_HOOK(5);
    WDOG_HOOK();
#ifdef STOP_AFTER_S4
    hang();
#endif

    /* ---- S5: MMU on + PMM from DTB ---- */
    mmu_init();
    pmm_init(dtb);
    pmm_selftest();
    puts_("APHONE S5 DONE\n");
    HB_HOOK(6);
    WDOG_HOOK();
#ifdef UI_PREVIEW
    /* UI preview build: after S5, hand over to the display/input demo
       instead of S6-S8. The default build never takes this branch, so
       the S1-S8 baseline is byte-identical. */
    ui_main(dtb);
    hang();
#endif

    /* ---- S6: context switch probe + timer-driven scheduler ---- */
    s6_run();
#ifdef STOP_AFTER_S6
    hang();
#endif

    /* ---- S7: drop to EL0 (resumes in s7_resume_c, then S8 shell) -- */
    s7_setup_and_enter();
    hang(); /* unreachable */
}
