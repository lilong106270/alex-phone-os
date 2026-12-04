# 二手一加 6（OnePlus 6 / enchilada / SDM845）作纯开发载体 — 可行性核实

查证日期：2026-12-01。方法：公开来源逐项核实（postmarketOS wiki、主线内核 DTS/LKML、TWRP 官方页、XDA 系教程、小米官方解锁指南），不凭印象；查不实的项明确标注。

## 结论先行

**值得买。** 一加 6 把红米 Note 9 Pro 5G 卡死我们的三条全部反过来：`fastboot boot` 有官方级一手证据可用、BL 即时解锁无等待无账号、EDL 救砖工具公开可得；且 SDM845 是主线 Linux 支持最好的手机 SoC 之一，显示/触控/基带参考驱动与设备树全部现成。预算量级 **¥300–600 全套**（机器约 ¥250–500＋串口转接几十元），比 PinePhone 全套 ¥2,000+ 低一个数量级。风险点集中在二手成色（AMOLED 烧屏、电池老化）与一个待实测项（SBU 串口在一加 6 板级走线，下文 §3）。

附带利好：项目 CHECKPOINT 里 2026-11-24 已为同平台的**一加 6T（fajita）**做过真机预备（fajita-prep/：mkbootimg 打包链、PARAMS 参数表、EL2→EL1 降级代码且 QEMU 验过），enchilada 与 fajita 共用 sdm845-oneplus 平台层，预备资产基本可平移。

## 1. 解锁与启动

- **解锁流程（国行 A6000，氢 OS）**：开发者选项开 OEM 解锁 → fastboot 下 `fastboot oem unlock`（一加 6 用老式 oem 命令，非 flashing unlock，LineageOS 安装页口径）→ 机身确认 → 抹数据重启。**即时完成，无小米账号绑定、无 168 小时等待、无申请审核**。氢 OS 时代的一加没有 ColorOS 的「深度测试」申请制（那是 9 系之后国行 ColorOS 的事），国内一加 6 刷机教程（腾讯云 Win11 教程基于氢 OS 10.0.10 实机）走的也是同一条直通流程。
- **`fastboot boot` 真能用（一手证据）**：TWRP 官方 enchilada 页把「临时启动」定为标准安装法（原文：*Temporary boot the downloaded image using the following command: `fastboot boot twrp.img`*）；/e/ 社区教程贴出真实终端回显 `Sending 'boot.img' (28380 KB) OKAY / Booting OKAY`。这是红米 ABL 明拒、我们死在上面的那一条——在一加 6 上是八年社区日常。
- **无 crclist/签名刷写校验**：解锁后 fastboot 可刷任意未签名 boot/分区（整个 TWRP/ROM 生态即证据）；不存在红米那种按 crclist.txt 逐文件 CRC 拦截跨区件的机制。注意两个真实存在的坑（非拦截，是口径）：①A/B 分区，刷错槽位会启到旧系统；②主线式镜像启动前要 `fastboot erase dtbo`（原厂 dtbo 覆盖层会干扰外来 DTB，postmarketOS 安装流程明列此步）；③ABL 偶有刷写卡顿，重启 bootloader 即解（pmOS wiki 注明）。
- **EDL 9008 救砖**：一加官方售后工具 MSMDownloadTool（内含 SDM845 firehose programmer 与解密原厂包）已泄露并公开流通多年（XDA Some_Random_Username 发布，thecustomdroid/droidwin 等有完整硬砖救砖教程）；**锁 BL 状态下也能刷**（工具自动解锁→刷→回锁）。进 EDL：关机按住音量 +/− 插 USB。另有开源 edl 工具（bkerler）可直写分区，pmOS wiki 的固件升级流程即用 `edl w abl_a abl.img`。**结论：这台机在软件层面板不死。**

## 2. 主线支持度（postmarketOS enchilada 页，community 档，主线内核）

| 子系统 | 状态 | 依据/备注 |
|---|---|---|
| 显示 | ✅ Works | 两批面板 samsung,sofef00 与 samsung,s6e3fc2x01 均支持；驱动 drm/panel panel-oneplus6，主线 DTS 现成 |
| 触控 | ✅ Works | Synaptics RMI4（I2C） |
| USB | ✅ gadget/网络 | USB Networking Works；**OTG 主机角色切换 Broken**（开发用 gadget 口不受影响） |
| Wi-Fi | ⚠️ Partial | ath10k/WCN3990 能用（社区实测联网/4G 数据正常），pmOS 标 Partial（细节项未全清） |
| 蓝牙 | ✅ Works | uart6 挂 WCN3990 |
| 基带 | ⚠️ 三项均 Partial | 远程处理器经 QRTR 起得来；短信、移动数据社区实测可用；通话可接通，通话音频 pmOS 注明新版 PipeWire 下应可工作——「Partial」是完成度标注，不是不可用 |
| GPS/NFC | ⚠️ Partial | 非 P1 关切 |
| 指纹/霍尔 | ❌ Broken | 非关切 |
| 传感器/振动/电量计 | ✅ Works | 加速度/磁力/光感/接近均 Works |

参考代码位置：主线内核 `arch/arm64/boot/dts/qcom/sdm845-oneplus-enchilada.dts`＋`sdm845-oneplus-common.dtsi`＋`sdm845.dtsi`；sdm845-mainline 社区树（gitlab sdm845-mainline/linux、~calebccff/sdm845-linux）；pmaports 的 device-oneplus-enchilada。海外选机指南（2026）直接把一加 6/6T 列为「能买到的 postmarketOS 支持最好的设备」。

## 3. 调试通道

- **串口（SoC 侧已定版）**：主线 `sdm845-oneplus-common.dtsi` 写死 `serial0 = &uart9; stdout-path = "serial0:115200n8"`——控制台就是 **GENI UART9，基址 0xA84000**（QUP1 SE1；sdm845-mtp 补丁里同址标 `qcom,geni-debug-uart`）。与红米 SM7225 的 GENI QUP 是同一代 IP，但这次寄存器口径、地址、波特率全有公开定版，不再盲猜。
- **物理引出（平台惯例＋一个待实测项）**：SDM845 平台惯例是该 UART 引到 USB-C 的 SBU 脚——**RX=SBU1、TX=SBU2、1.8V 电平、115200**（同 SoC 的 Pixel 3、LG G7 均有主线补丁/pmOS 页实证；市售 "USB Cereal" 转接板即插即用，Pixel 3 还需 ABL 侧 `fastboot oem uart enable`）。**待实测**：一加 6 本机的 SBU 走线未找到一手拆解/实测记录，到手第一周要验这一条；不通的后路是主板测试点（需拆机）——但即便串口全灭，本机仍有下面这条红米没有的闭环。
- **无串口开发闭环成立**：`fastboot boot` 临时启动（不落盘）＋ABL 连续闪屏帧缓冲写标记（edk2-sdm845/WOA 社区在同平台同 ABL 上就是这么点起来的；我们 P0B4 的「上色报存活」套路可直接复用）＋ramoops（主线 DTS 已预留 ramoops@ac300000 4MB 区）＋EDL 兜底。红米当年三条腿（看门狗/复位魔数/USB）全断的局面，在这台机上每条都有公开先例。

## 4. 内核移植增量（对照现 QEMU virt 内核，链接基址 0x40080000）

主线 sdm845.dtsi 原始补丁实证的平台常量：

- **RAM 基址 0x80000000**（memory@80000000）⇒ 链接基址改 **0x80080000**（link.ld 一处；text_offset 0x80000 不变）。注意 fajita-prep 的 PARAMS 用的是下游 mkbootimg 约定（base 0/kernel_offset 0x8000），与我们主线 Image 头约定不同——到手拆 enchilada stock boot.img 复核 header 版本与偏移，本就是预备清单第一项。
- **GICv3（与现内核同代，不用重写）**：GICD 0x17A00000（64KB）、GICR 0x17A60000（1MB，8 个 redistributor，stride 0x20000）、ITS 0x17A40000。现 GICv3 驱动只改地址常量。定时器 PPI 号表须按 sdm845.dtsi 现行版逐项核对（virt 号表不通用，CHECKPOINT 真机清单第 4 项已列）。
- **PSCI**：`arm,psci-1.0`、method=**smc**（virt 是 hvc）——conduit 改一处。ABL 按 EL2 交权（同平台主线 KVM/edk2 的前提），项目 EL2→EL1 降级代码已备且 QEMU 验过。
- **UART**：PL011 → GENI QUP 串口**新写一个轮询驱动**（寄存器模型不同；早期 putc 只需 TX FIFO 轮询，ABL 已把 debug SE 初始化到可用状态，主线 geni 早期控制台同理）。地址 0xA84000。
- **DTB**：直接用主线 sdm845-oneplus-enchilada.dtb（现 FDT 解析只读 memory/cpus，够 P1 用）。
- **分级：小—中**。P1 点亮路径上没有需要「发明」的部分，每一处都有公开常量或参考实现；大头（DSI 面板初始化序列、UFS、RPMh 电源域）在 P3–P5，且主线都有可抄的驱动/命令表——与红米「无资料盲探」性质完全不同。对比 PinePhone A64 路线：那边省了改链接基址，但要付 GICv3→GICv2 驱动重写，量级相当，而机器贵 4 倍以上。

## 5. 二手购买要点

- **价格（如实）**：闲鱼/淘宝实时成交价**网页检索查不到**（闲鱼不被搜索引擎索引），下单前必须在闲鱼 App 内搜「一加6」看最近成交。可查的锚点：海外二手约 **$50–70**（2026 年 postmarketOS 选机指南）；国内自媒体 2026 年文称一加 6T 二手 ¥600–800（来源为新浪转载的自媒体文，可信度一般、疑偏高）。综合量级判断：一加 6 本体 **约 ¥250–500**（6+64 低沿、8+128 成色好取高沿），**此为量级估计、非实时成交价**。
- **版本**：认准 codename **enchilada**（A6000 国行/A6003 国际版均可，同设备树）；优先 **8+128**。一加 6 没有美版运营商锁变体（那是 6T 的 T-Mobile 版），少一个坑。
- **到手必验（按顺序）**：
  1. 能进 fastboot（关机音量上＋电源），电脑 `fastboot devices` 认到、`fastboot getvar product` 回 enchilada；
  2. 屏幕烧屏：纯白/纯灰图全屏看状态栏与导航区残影（AMOLED 机龄 7 年的头号通病）；触控划线全屏无断触；
  3. 电池：无鼓包（后盖缝隙）、待机掉电不离谱——3300mAh 老电池普遍衰减，换电成本约 ¥40–60，预算内预留；
  4. 能正常恢复出厂、无账号激活锁拦截（一加氢 OS 无小米式账号锁，但要确认卖家已退出账号/解绑）；
  5. Type-C 口不松动（开发期高频插拔＋SBU 串口都靠它）、音量/电源键手感正常（进 fastboot/EDL 全靠组合键）。
- **Poco F1 备选一句话**：同为 SDM845、主线支持同样好，但小米解锁要绑小米账号走 Mi Unlock 且**强制等 168 小时**（小米官方指南原文），二手还多一层账号未解绑风险——同价位没理由选它当开发机。

## 来源（2026-12-01 查证）

- postmarketOS wiki · OnePlus 6 (oneplus-enchilada)（镜像）：https://moritz.ddns.berlin/kiwix/content/wiki.nura.eco_en_all_maxi_2026-10/OnePlus_6_(oneplus-enchilada)
- TWRP 官方 enchilada 页（fastboot boot 标准流程）：https://twrp.me/oneplus/oneplus6.html
- /e/ 教程（fastboot boot 真实回显）：https://community.e.foundation/t/howto-install-e-on-oneplus-6-running-android-10/11134/1
- MSMDownloadTool 救砖教程：https://www.thecustomdroid.com/oneplus-6-6t-unbrick-guide/ ；工具汇总：https://droidwin.com/download-msm-download-tool-unbrick-any-oneplus-device/
- 一加解锁命令口径（引 LineageOS 页）：https://thecustomrom.com/guides/unlock-bootloader-oneplus ；国内教程：https://www.spider007.com/posts/oneplus-flashing-guide/ 、https://cloud.tencent.com/developer/article/1967296
- 主线 DTS（console=uart9/stdout-path）：http://mirrors.hust.edu.cn/git/kernel-doc-zh.git/tree/arch/arm64/boot/dts/qcom/sdm845-oneplus-common.dtsi?id=d05e342882e4fb2ccd8e4b6af00b0b82e22ad325
- SDM845 平台常量原始补丁（GICv3/PSCI/memory@80000000）：https://lkml.indiana.edu/hypermail/linux/kernel/1802.2/04748.html ；GENI debug UART @0xA84000：https://www.mail-archive.com/linux-doc@vger.kernel.org/msg19218.html
- SBU 串口平台实证（同 SoC）：https://lkml.indiana.edu/2510.0/03381.html（LG G7 补丁：uart9 on SBU1/2，1.8V）、https://moritz.ddns.berlin/kiwix/content/wiki.nura.eco_en_all_maxi_2026-10/Google_Pixel_3_(google-blueline)
- 小米 168 小时等待（官方指南）：https://new.c.mi.com/global/post/101245
- 二手价锚点：https://www.bigiron.cc/guides/postmarketos-device-support-in-2026-what-to-buy
