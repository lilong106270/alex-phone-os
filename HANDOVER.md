# Alex Phone OS 接手手册（换号/换助手用）

更新：2026-12-20。状态：并行软件线收官至 OPFS-S1（128 模式 118 PASS＋10 环境单列），WORKER-S1 进行中。商店 23 包、mail 1.4。

## 先读什么（按序）
1. `CHECKPOINT.md` — 权威进度与每步证据、残余、教训（最重要）。
2. `PARALLEL-PLAN.md` — 并行线计划与步序。
3. 本文件 — 环境、门禁、凭据与纪律。

## 代码在哪
- 本仓即全部源码：`arm64-p1/` 内核+UI+浏览器，`gauguin-adapt/` 红米适配，`tools/` 构建与发布脚本，`results/` 截图与演示视频，`state/` 封存构建（大文件可能不在 git 内）。
- GitHub：github.com/lilong106270/alex-phone-os（Public）。桌面线 alex-os 同账号，`~/workspace/longos-419/` 只读基准，勿改。

## 怎么构建与验收
- 工具链：qemu-system-arm、gcc-aarch64-linux-gnu、device-tree-compiler、ipxe-qemu（QEMU 8.2.2 / gcc 13.3 / dtc 1.7）。VM 换代后 /tmp 清空、工具链丢失，按 CHECKPOINT 恢复流程重装（apt 源整行换清华源、装完还原、独立核验版本）。
- 门禁（每步必过）：①默认构建 Image MD5 恒 `07ff86acf3959c10ec7373ac93488b9a`；②`run-shell.sh` 带 logfile 真跑且与 `logs/s8-full-serial.log` diff 零；③字库 `font_data.h` 旧字形逐字节零变化、新字只许末尾追加＋全表对拍（现 1350 字形，MD5 `ce9d3ff55674695d9c436a55e7111f0c`）。
- 新功能代码只许进 BUILD_UI 路径。回归模式间清 /tmp PPM（512MB tmpfs）。杀进程只按精确 PID/comm，禁止按名全杀（会误伤桌面线 x86 QEMU）。
- 环境单列不冒充 PASS：沙箱封 UDP、出口 TLS 中间人、真页呈现链差异等，口径见 CHECKPOINT 各节。

## 纪律（用户长期授权）
- 并行软件线逐轮自动推进，不用逐次发令；只在收官、真卡住、需拍板（花钱/真机/SIM）时冒头。
- 每步收官：更新 CHECKPOINT/PARALLEL-PLAN → 附演示视频（脚本化键鼠真屏实录 MP4 30–90 秒，`results/demo-<步>.mp4`）→ 同步 GitHub → 向用户汇报。主动消息时间窗 09:00–21:30 Asia/Shanghai，深夜收官压到次日上午合并报。
- 不代办用户个人账号登录/下单/实名。真机实验攒批一次跑完（按键预算）。

## 外部依赖（新号需重新接）
- GitHub 推送：新号自己的凭据（仓库在 lilong106270 名下，需用户加 collaborator 或给 token）。
- 备用机 alexos-host（商店后端 phone-store.service:8124、发布脚本 tools/publish-phone.sh）：SSH 需新号生成密钥、用户把公钥加进备用机 authorized_keys；连法见用户侧记录（ControlMaster/18822 直连，经出口代理 CONNECT）。
- 飞牛 NAS、Google Drive「Alex OS 镜像」文件夹：按需重连。
- 发布钥仍为开发钥，托管/轮换未定。

## 真机线现状
- 载体定版二手一加 6（enchilada），用户尚未确认下单；红米 Note 9 Pro 5G 线搁置（P0B4 探针建成未实测，跨区绝不能重锁 BL）。细节见 CHECKPOINT 与 gauguin-adapt/。
