# Alex Phone OS

从零自研的手机操作系统，路线 P0→P8，沿用 Alex OS 的内核/浏览器/开发者平台积累：ARM64 内核、自研浏览器（HTML/DOM/布局/渲染 + QuickJS + TLS 1.2/1.3）、应用商店与包格式、拼音输入法、地图（真图块）、邮件（POP3/SMTP）等。载体走纯开发路线：QEMU/KVM 侧先行，真机载体为二手一加 6（enchilada，待购）。

> 本仓库是源码与进度的同步镜像（精选文本源码快照，不含构建镜像、图块缓存与状态数据）。本地主工作区为 `alex-phone-os/`。

## 当前进度快照（2026-12-04）

- **应用商店 23 包**（计算器/日历/记事本/文件/表格/保险箱/阅读器/音乐/邮件/地图等真功能应用，包格式与安装管线已收官）。
- **浏览器线最新收官：CSS-S5**（2026-12-04）——em/rem/%/pt 真字号解算＋分数缩放、opacity 四路 alpha 合成、text-decoration/visibility/letter-spacing；example.com 的 `/s.js` 完整跑通，`p+p` 规则在真页产生可观测效果；47 模式 46 PASS（search 为出口环境单列）。
- **进行中：CSS-S6（position 定位）**。
- 近期连收：TABLE-S1 表格布局、GIFANIM-S1 多帧 GIF、DOM-S3 DOM 补全（44 模式全 PASS）、JS-S4 页面环境（navigator/dataset/getComputedStyle）、CSS-S4 选择器共用引擎（真页规则命中 7→47）。
- 已知余界（如实标）：无 flex/grid、无 margin collapsing；算术编码 JPEG 不支持；邮箱无 AUTH/TLS/附件/IMAP；TLS 无 ChaCha/0-RTT/ALPN；电量为软件模型（真驱动待真机）。

详见 [PROGRESS.md](PROGRESS.md)、[CHECKPOINT.md](CHECKPOINT.md) 与 [PARALLEL-PLAN.md](PARALLEL-PLAN.md)。

## 仓库内容

| 仓库路径 | 说明 |
|---|---|
| `arm64-p1/` | 主工程：内核、UI/浏览器、JS 引擎接线、应用与商店 |
| `CHECKPOINT.md` | 全程检查点（每步收官裁决与证据） |
| `PARALLEL-PLAN.md` | 并行软件线计划与队列 |
| `PACKAGE-FORMAT.md` / `JS-FEASIBILITY.md` | 包格式规约 / JS 引擎可行性 |
| `research-oneplus6.md` / `research-pinephone.md` | 载体机调研 |
| `tools/`、`examples/` | 工具与示例 |

未同步：`results/`、`state/`、`logs/`、`tiles-cache/`（构建产物、运行状态与图块缓存）、真机适配大包 `gauguin-adapt/`、`kernel-src/` 参考树。
