# 真机预备包日志（2026-11-24）

把 P1 收官清单里两件「等真机」的活提前做掉：boot.img 打包链路、EL2 入口降级。
两件都只验到「结构/仿真」层级，**没有一件构成可刷机结论**。

## 环境注记
- 本轮开机 VM 又换代，ARM 工具链消失。按 S0 既定流程恢复（备份
  state/ubuntu.sources.r3.bak → URIs 整行换清华源 → 装 qemu-system-arm /
  gcc-aarch64-linux-gnu / device-tree-compiler → 源还原 azure+cogent 并复核
  → 独立核验 QEMU 8.2.2、gcc 13.3.0、dtc 1.7.0，与核验清单逐字一致）。

## 1. boot.img 打包（fajita-prep/）

产出：
- `mkbootimg.py`：mkbootimg 等价打包器（纯标准库），支持 header v0/v1/v2、
  AOSP 段布局（header 1 页 + 各段页对齐）、id=SHA1(段数据+LE32 尺寸) 按
  AOSP mkbootimg.py 语义（含 v1 起追加 recovery_dtbo、v2 追加 dtb 的哈希口径）。
- `unpack_bootimg.py`：拆包+结构校验器（magic、header_size 字段对规范、
  段偏移/总尺寸自洽、id 回算比对、kernel 解 gzip 后验 ARM64 Image magic
  与尾部追加 DTB 的 FDT magic）。
- `PARAMS.md`：每个参数的取值与来源（见该文件）。要点：
  pagesize=4096、base=0、kernel_offset=0x8000、ramdisk_offset=0x01000000、
  tags_offset=0x100 四项有多源一致证据（硬件档案 §1.3、pwner.gg 的 fajita
  本机重打包实录、Mobile NixOS enchilada、swift-linux SDM845 cfg）；
  second_offset=0xF00000 仅工具默认值+abootimg cfg 旁证（本项目不用 second 段）。
- `sample-boot.img`（header v1）：kernel = gzip(当前 virt Image) + 尾部追加
  **virt DTB 占位**（非 fajita DTB），ramdisk 为 32B 占位文件。

校验输出（make-sample.sh，退出码 0）：
```
wrote sample-boot.img: total=1064960 page=4096 header_version=1
  kernel  @0x00008000 size=1054734 (file off 4096)
  ramdisk @0x01000000 size=32 (file off 1060864)
  rec_dtbo size=0 (file off 1064960)
[PASS] magic / header_size field matches spec (1648) / total size self-consistent
[PASS] recovery_dtbo_offset matches layout / id field = SHA1 per AOSP
kernel blob is gzip, decompressed 1054734 -> 16512 bytes, 1048576 bytes after gzip stream
ARM64 Image: text_offset=0x80000 image_size=0x28000
[PASS] kernel carries ARM64 Image magic
[PASS] appended DTB after Image (Image.gz-dtb) - FDT magic ok
RESULT: ALL CHECKS PASS
```
另在 /tmp 对 v0、v2 各打包一份同内容镜像并回读校验，均 ALL CHECKS PASS
（证明版本切换三档都结构成立；临时文件已删）。

⚠️ 未定项（详见 PARAMS.md 待复核清单）：**header_version 在 fajita 本机
到底是 v0 还是 v1，公开记录互相矛盾**（一加 6 记录测得 v0、又更正为 v1；
pwner.gg 的 fajita 实录用 v1 刷入成功）。样本取 v1 仅因它有 fajita 本机
实录；首刷前必须拆目标机 stock boot.img 读准。其余待复核：stock 地址字段
逐项对拍、os_version/AVB 口径、fajita 真 DTB（主线 sdm845-oneplus-fajita.dts
编译，替换样本占位）、stock cmdline 存档。

## 2. EL2 入口降级（arm64-p1/boot.S）

改动：real_start 最前面加 CurrentEL 判定。EL2 入口时：x19 暂存 DTB 指针 →
PL011 轮询打一行早期标记 → HCR_EL2.RW=1（读改写）、CNTHCTL_EL2 的
EL1PCTEN|EL1PCEN 置位、CNTVOFF_EL2=0 → SPSR_EL2=0x3C5（DAIF 掩码、EL1h）、
ELR_EL2=el1_from_el2 → eret 落 EL1，恢复 x0 后汇入原 EL1 路径。
EL1 直入路径与改动前逐指令一致（判定不成立直接落原代码）。

证据（logs/el2-drop-serial.log，-machine virt,gic-version=3,virtualization=on，
新增 arm64-p1/run-qemu-el2.sh）：
```
APHONE ENTRY EL=2 DROP TO EL1
APHONE S1 BOOT
entry EL=1
DTB OK mem=0x0000000040000000 size=0x0000000020000000 cpus=1
...（S3–S7 全标记、APHONE SHELL READY）
```
除首行外，该日志 S1→SHELL READY 前缀与 EL1 收官日志**逐字一致**
（VBAR/ELR/SCTLR BEFORE 等数值全同，S6 为 a=12 b=12）。

回归（logs/el1-regression-serial.log，原 EL1 直入配置 run-shell.sh 全量）：
与 logs/s8-full-serial.log（P1 收官证据）**diff 零差异**，S1–S8 全标记
+ shell 四命令不破。

注记：EL2 早期打印里的 PL011 地址 0x09000000 是 virt 控制台；真机 GENI-UART
地址不同，这行在真机上只是尽力而为，权威标记仍是降级后 kernel_main 的
`entry EL=1`。真机 EL2 环境还有 QEMU 验不了的差异（TZ 固件对 HCR/PSCI 的
实际设置、ABL 留下的寄存器状态），首刷时以真机实测为准。
