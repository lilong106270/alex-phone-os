# 新载体调研：PinePhone（A64）vs PinePhone Pro（RK3399S）

查证日期：2026-12-01。标准：用户拍板「纯开发」——只看开发友好度，不看日常使用体验。
现载体痛点（对照基准）：红米 Note 9 Pro 5G（gauguinpro）——ABL 闭源且显式拒绝 `fastboot boot`、
入口 EL 不可观测、无串口、刷机要绕 crclist CRC 校验、DTB 靠拆 stock 包逆向。

## 结论先行

**买 PinePhone（A64）Beta Edition Convergence Package（3GB/32GB），官网在售 $199.99，立即下单。**

决定性理由只有一条但足够：**PinePhone Pro 已于 2025-08 官方停产、官网缺货下架**，新机无处可买，
只剩二手/翻新碰运气——「可下单」这一关直接出局。其余维度 A64 还在启动确定性、价格、
SoC 简单程度上占优；Pro 仅在 GICv3 延续性与 CPU 性能上占优，不足以翻盘。

---

## 1. 启动链控制度

| 项 | PinePhone（A64） | PinePhone Pro（RK3399S） | 红米 gauguin（对照） |
|---|---|---|---|
| 引导锁定 | 无锁、无签名校验、无解锁流程 | 无锁 | BL 虽解锁，ABL 仍拒 `fastboot boot` |
| 启动介质优先级 | **microSD 恒第一**（硬件 BROM 顺序），插卡即从卡启动，eMMC 写坏也锁不死 | SPI → eMMC → SD；靠 Tow-Boot/rk2aw/按 RE 键或音量键选 SD，**因出厂批次而异**（2022-01 前批次要拆盖按 RE 键） | 只能刷分区，无 SD 引导 |
| 链条开源度 | BROM（片内）→ SPL/U-Boot + TF-A BL31（sun50i 全开源）→ 内核；可整链自替换 | BROM → TPL/SPL（U-Boot/Tow-Boot 开源）+ TF-A（开源，挂起恢复另需 Rockchip 专用 TF-A blob 才完整） | xbl/ABL 闭源 |
| 刷入/回滚 | dd 写卡即刷；换卡即回滚；JumpDrive/Tow-Boot 可把 eMMC 暴露成 U 盘直写 | dd 写卡/eMMC；流程同左但先要处理启动顺序 | fastboot 刷分区＋crclist 改 CRC，写错有变砖面 |
| 终极救砖 | BROM 的 USB **FEL 模式**（sunxi-tools 经 USB 直灌内存执行），无条件可救 | Maskrom 模式＋rkdeveloptool，同为硬件级救砖 | 9008 EDL 需授权/拆机 |

来源：PINE64 官方文档 Boot priority（PinePhone）/ Boot order（PinePhone Pro）。

## 2. 调试通道

- **两机相同**：3.5mm 耳机孔复用为硬件 UART，后盖内 DIP 开关第 6 位切音频/UART 模式；
  3.3V 电平；针脚 Tip=RX、Ring=TX、Sleeve=GND。PinePhone 波特率 115200n8，Pro 为 1500000n8。
- **现成线**：PINE64 官方串口线（CH340 芯片）$6.99，官网在售；任意 3.3V USB-TTL 线可代
  （注意要 TX/RX 交叉，即 null-modem 接法）。——红米那边要买 1.8V 模块＋SBU 测试板还未到货，
  这里是插上就有的成品通道，且电平 3.3V 与常见模块直接兼容。
- JTAG：两机均无引出易用的 JTAG（SoC 本身支持，但板上无座）——对本项目无影响，
  UART＋FEL/Maskrom 已构成完整调试闭环。另有 pogo pins 引出 I2C/中断/电源，可做扩展。

来源：PINE64 wiki「Serial console」节、官方文档 PinePhone Pro postmarketOS 页。

## 3. 文档开放度

| 项 | A64 | RK3399S |
|---|---|---|
| SoC 手册 | 《Allwinner A64 User Manual》公开 PDF（内存映射、GIC、UART 逐寄存器齐全，社区 NuttX 移植即照此书）；另有 Datasheet | 《RK3399 TRM》Part 1/2 公开 PDF（Rockchip 官方，Mouser 等有镜像）；GIC 部分 TRM 不展开、引 ARM GICv3 规范（我们已有 GICv3 实现，无碍） |
| 板级资料 | 原理图官方公开；主线 Linux 设备树 `sun50i-a64-pinephone-*.dts` 现成 | 原理图官方公开；主线设备树 `rk3399-pinephone-pro.dts` 现成 |
| 关键地址（公开文档可查） | GIC-400（GICv2）：GICD `0x01C81000`、GICC `0x01C82000`；UART0 `0x01C28000`（snps,dw-apb-uart，SPI 0）；RAM `0x40000000` 起；架构定时器 PPI 与 virt 同口径 | GICv3（GIC-500）：GICD `0xFEE00000`、GICR `0xFEF00000`；调试 UART2 `0xFF1A0000`（snps,dw-apb-uart，SPI 100）；RAM `0x0` 起；CNTFRQ 24MHz |
| 显示/触控 | DSI 面板＋触控均有主线驱动与公开 DT，初始化序列可从主线源码取得 | 同左 |
| 基带 EG25-G（两机同颗） | Quectel AT 命令手册公开；社区 megi 有逆向文档；另有 biktorgj 的近开源自制固件（可刷、降功耗）。模组经 USB 挂接、AT 指令驱动——对自研系统是最友好的基带形态之一 | 同左 |

## 4. 硬件规格与短板

| | PinePhone | PinePhone Pro |
|---|---|---|
| CPU | 4×A53 @1.2GHz | 2×A72＋4×A53 @1.5GHz（降频特挑版） |
| RAM/存储 | 3GB LPDDR3 / 32GB eMMC（Convergence 版） | 4GB LPDDR4 / 128GB eMMC |
| 屏幕 | 5.95″ 1440×720 IPS | 6″ 1440×720 IPS 大猩猩 4 |
| 电池 | 3000mAh 可拆（三星 J7 规格） | 同左 |
| GPU | Mali-400MP2 | Mali-T860MP4 |

- **够不够用**：两机屏幕同为 720p 级；我们 UI 是帧缓冲软件渲染，A53 四核足够跑
  1080p 级画布逻辑再缩放输出（QEMU 侧 UI 本就纯软件绘制）。Pro 的 A72 只在编译/重负载时
  有感，不是开发瓶颈。存储/RAM 两机都远超自研系统需求。
- **A64 的坑**：性能弱（开大应用慢）；EG25 模组原厂固件有功耗/稳定性毛病（社区固件可解）；
  WiFi/BT 模组（RTL8723CS）无电池不工作；整机续航平庸但挂起（crust 固件）反而是两机里最稳的。
- **Pro 的坑**：发热与降频明显（RK3399 本非手机 SoC）；续航差、电量计量漂移、挂起唤醒
  至今不稳（社区内核仍在打补丁）；功耗显著高于 A64。纯开发插电使用可忍，但全是无谓的税。
- **供应风险（重要）**：PINE64 2026 年公开口径为 Linux 硬件线整体收缩（DRAM/eMMC 涨价），
  PinePhone 属存量库存销售；官网基础版（$149.99）已缺货，Convergence 版今日在售。
  **要买趁早，并建议顺手备一块备用主板/电池**（官方配件仍在售）。

来源：PINE64 官网商品页（2026-12-01 实时抓取）、PINE64 2025-08 社区公告、Wikipedia Pine64 条目。

## 5. 购买

**PinePhone（胜出方）**
- 官网：Beta Edition with Convergence Package，**$199.99，In stock**（2026-12-01 抓取）；
  非 EU 订单从香港仓每周发出。基础版 $149.99 当前缺货。
- 串口线：官方 Serial Console Cable **$6.99，In stock**（注意：手机因锂电池规则
  不能与其它商品合并下单，串口线须单独一单）。
- **官网不直邮中国大陆**（Pine Store 为香港/新加坡注册主体，官方 wiki 明示不能寄中国地址）；
  标准路线＝寄香港转运仓再转内地。2023 年国内买家实测（Pro）：官网运费十几美元＋
  转运约 ¥200、约一周到手。此为历史口径，现价以转运公司报价为准。
- 总价估算（汇率按 ≈7.15 估算，注明为估算）：整机 $199.99 ≈ ¥1,430；运至香港
  约 $12–30；转运入境约 ¥150–250 → **整机到手约 ¥1,750–1,950**；串口线单买到手
  约 ¥150–250；microSD 卡国内自购约 ¥60–100。**全套预算约 ¥2,000–2,300**。
- 国内渠道：淘宝/闲鱼有二手与代购流通，但本次网页检索未查到可信的实时在售报价
  （闲鱼不被搜索引擎索引）——不确定，需在 App 内自查。历史参考：2023 年淘宝代购
  PinePhone Pro 约 ¥4,500（明显加价，不推荐）。

**PinePhone Pro（落选方）**
- 官网：$399 标价、**OutOfStock 并标注 Discontinued**（2025-08 停产，官方公告确认）；
  2025-08 底曾限时卖过翻新机，现已无。海外二手（eBay 美国）约 $200–350（2025-08 报道）。
  国内无可信报价。**结论：不具备可下单性，不列入计划。**

## 6. 移植增量评估（从现 QEMU virt 内核出发）

现内核基线：ARM64 Image（x0=DTB）、PL011 轮询串口、GICv3、架构定时器、EL2→EL1
降级已验、最小 FDT 解析、PMM 吃 DTB 内存节点。

迁到 **PinePhone（A64）**——工作量分级：**中（偏小）**
1. 启动协议：Android boot.img/ABL 整套退役，改 U-Boot `booti` 标准流；SD 卡镜像布局
   （SPL/U-Boot 占卡头固定偏移，我们的 Image＋DTB 随后）。**RAM 基址同为 0x40000000，
   现链接地址 0x40080000 与 Image 头 text_offset 原样可用**——这是 A64 的隐藏福利。
2. UART 驱动：PL011 → DW-APB UART @0x01C28000（16550 系寄存器、reg-shift 2）新写一个
   轮询驱动；另需 CCU 放行 UART0 时钟门＋复位、PB8/PB9 管脚复用（U-Boot 控制台已配好
   时可蹭，保险起见自己配一遍）。小。
3. **GIC：GICv3 → GICv2 是最大单项**。新写 GIC-400 初始化路径（GICD/GICC MMIO、
   无 redistributor、CPU 接口改 MMIO 口径）；定时器 PPI 号与 virt 同为非安全物理
   定时器口径，中断框架其余部分（分发/ EOIR 语义）需按 v2 调整。中。
4. DTB：换主线 pinephone DTB（公开），现有 FDT 解析只读 /memory，可直接复用；
   PSCI 节点 method 为 smc（virt 是 hvc），SMP/电源步（P2）时改一处常量。
5. 入口 EL：U-Boot 交权在 EL2，现 EL2 降级代码已在 QEMU 验证过，原样用。

迁到 Pro（备查）——工作量分级：**中**：GICv3 驱动零改（仅换基址），但 RAM 基址变 0x0
需重链接＋改 MMU 映射基线，UART 同样要新写 DW 驱动，外加各批次启动顺序处理。
总量与 A64 相当，但叠加停产/二手风险后不值。

**后续步序建议**：新机到手第一步只做 P1 点亮（SD 卡镜像＋UART 打印＋GICv2 中断＋
定时器 tick），验收口径照抄 QEMU 侧 S1–S4 串口标记；显示/触控（P4）、EG25（P3）
按原路线图排。

## 来源（查证于 2026-12-01）

- PINE64 官网商品页：PinePhone Convergence（$199.99/InStock）、PinePhone 基础版
  （$149.99/OutOfStock）、PinePhone Pro（$399/OutOfStock/Discontinued）、串口线（$6.99）
  ——均 2026-12-01 实时抓取 pine64.com
- PINE64 官方博客 2025-08-14《A Quick Community Update on PinePhone Pro and What's Next》
  （Pro 停产、A64 续卖）https://pine64.org/2025/08/14/august_2025_short_update/
- PINE64 官方文档：PinePhone Boot priority / PinePhone Pro Boot order / PinePhone Pro Modem
  （pine64.org/documentation）
- PINE64 wiki：PinePhone（串口控制台、EG25-G、电池）、Shipping and Tracking
  （官网不能寄中国地址一段）（wiki.pine64.org）
- A64 地址：主线内核 sun50i-a64.dtsi（arm,gic-400 @0x01c81000、uart0 @0x01c28000）
  及《A64 User Manual》转引（NuttX PinePhone 移植日志 lupyuen.github.io）
- RK3399 地址：主线内核 rk3399.dtsi（gic @0xfee00000/0xfef00000、uart2 @0xff1a0000）、
  TF-A rk3399_def.h（UART2 0xff1a0000、1.5Mbaud）、《RK3399 TRM》公开 PDF
- Pro 发热/续航/挂起问题：社区长期评测（blog.luigi311.com 2026-01、xnux.eu、Mobian 内核补丁集）
- 国内购买实测：c2lang.com《PinePhone Pro 初体验》（2023，官网不直邮内地＋转运路线与费用）
