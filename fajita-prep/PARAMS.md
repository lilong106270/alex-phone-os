# fajita boot.img 打包参数表（每项注明来源）

样本镜像 `sample-boot.img` 的打包参数。**这些参数只够保证结构自洽，不等于可刷**：
当前内核是 QEMU virt 构建（PL011 串口、virt 内存图），刷上真机也不会跑通，
样本用途仅是验证打包/拆包链路。标「待真机复核」的项在首刷前必须用目标机
自带 stock boot.img 拆包读准，不许照抄本表。

## 参数

| 参数 | 取值 | 来源 | 状态 |
|---|---|---|---|
| page_size | 4096 | ① 本项目硬件档案 §1.3（一加 6 实测 + 6T 重打包实录两处一致）② pwner.gg 一加 6T 自编内核实录：mkbootimg `--pagesize 4096` ③ Mobile NixOS enchilada（同 SoC 兄弟机）mkbootimg `--pagesize 4096` | 多源一致 |
| base | 0x00000000 | ① 硬件档案 §1.3 ② Mobile NixOS enchilada：`--base 0x0` ③ swift-linux SDM845 abootimg cfg：kerneladdr 写绝对值 0x8000（即 base=0） | 多源一致 |
| kernel_offset | 0x00008000（kernel_addr=0x8000） | ① 硬件档案 §1.3 ② pwner.gg fajita 实录 `--kernel_offset 0x00008000` ③ Mobile NixOS `--kernel_offset 0x8000` ④ swift-linux cfg `kerneladdr = 0x8000` | 多源一致 |
| ramdisk_offset | 0x01000000（ramdisk_addr=0x01000000） | ① 硬件档案 §1.3 ② pwner.gg fajita 实录 ③ Mobile NixOS ④ swift-linux cfg `ramdiskaddr = 0x1000000` | 多源一致 |
| second_offset | 0x00F00000（second_addr=0xF00000） | ① mkbootimg 工具默认值（osm0sis/mkbootimg 文档）② swift-linux SDM845 cfg `secondaddr = 0xf00000`。fajita 本机无直接记录；本项目不用 second 段（size=0），地址仅占位 | 旁证，低风险 |
| tags_offset | 0x00000100（tags_addr=0x100） | ① 硬件档案 §1.3 ② pwner.gg fajita 实录 ③ Mobile NixOS `--tags_offset 0x100` ④ swift-linux cfg `tagsaddr = 0x100` | 多源一致 |
| dtb_offset（v2 才用） | 0x01F00000 | mkbootimg 工具默认值；fajita 走 DTB 追加在 kernel 之后（Image.gz-dtb），不走 v2 独立 dtb 段，此值不出现在样本里 | 不适用 |
| **header_version** | **样本取 1** | **互相矛盾**：硬件档案 §1.3 记一加 6 的 stock 与 LineageOS 22.2 镜像测得 v0，但同记录后又更正某台机器 boot_a 解析为 v1；pwner.gg 的 fajita 本机重打包实录用 `--header_version 1` 成功刷入自编内核（该文 2026-04）。样本取 1 的依据是这条 fajita 本机实录；打包脚本支持 0/1/2 任意切换 | ⚠️ **待真机复核：首刷前必须 `unpack_bootimg.py` 拆目标机 stock boot.img 读准** |
| os_version / os_patch_level | 样本为 0（未设） | pwner.gg 实录里填的是其自编 Android 15 的 15.0.0 / 2026-03，与其 ROM 配套；自研系统无此语义，样本留 0。真机上 AVB/vbmeta 校验是另一条线（硬件档案 §1.2：刷第三方镜像需处理 AVB），不在打包结构范围内 | 待真机（与 vbmeta 一起定） |
| cmdline | 样本为占位串 `aphone-prep placeholder ...` | stock/LineageOS 的 cmdline 是 Android 专用参数集，对自研内核无意义；真机 cmdline 内容等 P1 点亮步按自研内核需要另定 | 占位，真机步定版 |
| kernel 形态 | gzip(Image) + 尾部追加 DTB（Image.gz-dtb） | 硬件档案 §1.3：ABL 负责解压且要求 kernel 带 ARM64 Image 头。样本里追加的 DTB 是 **virt 平台的 state/virt.dtb 占位**，不是 fajita 的 DTB（fajita DTB 需从主线 sdm845-oneplus-fajita.dts 编译，真机步做） | 结构同构，DTB 为占位 |
| boot 分区容量上限 | 0x4000000（64 MiB） | swift-linux SDM845 cfg `bootsize = 0x4000000`；XDA fajita 帖附的 stock boot 文件亦为 64 MB。样本远小于此 | 旁证 |

## 格式规范来源

- 头结构（v0 1632B / v1 1648B / v2 1660B）、字段顺序、id=SHA1(各段数据+LE32 尺寸)
  的算法：AOSP `system/tools/mkbootimg/include/bootimg/bootimg.h` 与 AOSP
  mkbootimg.py 语义；版本沿革见 source.android.com「Boot image header」
  （Android 9 引入版本字段、v1 起支持 recovery DTBO 段）。
- 段布局：header 占 1 页，kernel/ramdisk/second/recovery_dtbo/dtb 依次页对齐排列。

## 待真机复核清单（首刷前逐项销）

1. header_version 本机值（拆 stock boot.img）——上表已标。
2. stock boot.img 的全部地址字段与本表逐项对拍（kernel/ramdisk/second/tags addr）。
3. os_version/os_patch_level 与 vbmeta/AVB 的处理口径（是否需要 `--disable-verity --disable-verification` 或刷空 vbmeta）。
4. fajita DTB：从主线 sdm845-oneplus-fajita.dts 编译，替换样本占位 DTB。
5. stock cmdline 原文存档（拆包时顺手留底，与自研 cmdline 对照）。
