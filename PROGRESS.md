# Alex Phone OS 进度汇总

摘自工程 CHECKPOINT.md，截至 **2026-12-04**。全量裁决与证据见 [CHECKPOINT.md](CHECKPOINT.md)。

## 最新收官

- **CSS-S5 相对单位与声明扩容（2026-12-04 收官）**：em/rem/%/pt 真字号解算＋分数缩放光栅、opacity 四路 alpha 合成、text-decoration/visibility/letter-spacing 落地；`/s.js` 的 `p+p` 规则在真页 example.com 上首次产生可观测效果。顺带定罪修复块背景双重绘制真缺陷（CSS-S2 起盒/行两路重复绘制，alpha 合成下暴露）。回归 47 模式 **46 PASS＋1 环境单列（search，出口地理分流）**；门禁全过（默认构建 Image MD5 不变、字库零改动）。
- **CSS-S4 选择器升级（2026-12-04 收官）**：组合子/属性/伪类与 querySelector 共用同一引擎；OpenBSD 真页规则命中 7→47 条。
- **JS-S4 页面环境补全（2026-12-04 收官）**：navigator/prepend/append/dataset/lang 反射/getComputedStyle 补齐；example.com 的 `/s.js` 自此完整跑通。45 模式 44 PASS＋1 环境单列。
- **DOM-S3 DOM 补全（2026-12-04 收官）**：classList、insertAdjacentHTML、removeChild、.class 选择器补实现＋10 项补验全过；44 模式全 PASS。
- **GIFANIM-S1（2026-12-04）／TABLE-S1（2026-12-03）**：多帧 GIF 动画（宿主逐帧对拍 10/10）；表格布局（维基真页信息框/数据表逐项对拍）。

## 进行中

- **CSS-S6（position 定位）**：CSS 线下一步，声明子集继续扩容。

## 里程碑摘要

- 平台：P1 QEMU 侧收官（S0–S8）；并行软件线九步收官（P4 界面手势/锁屏＋P6 包格式/商店页/安装管线/后端）；现代化地基 1080×2400 抗锯齿。
- 商店 **23 包**真功能应用；记事本/待办/通讯录/健康/验证器/主题/地图收藏/保险箱密文/已装清单/阅读进度/表格数据均已落盘持久化。
- 网络与浏览器：NET-S1–S4、TLS-S1/S2/S3（1.2/1.3 端到端对拍）、COOKIE-S1、FORMS-S1、IME-S1 拼音、SAVEIMG-S1、PNG/JPEG（基线＋渐进）/GIF 真显、地图真图块（OSM＋Esri 卫星层）、天气 Open-Meteo 真数据、汇率 Frankfurter 真数据。
- 邮件：MAIL-S1＋SMTP-S1（POP3 收、SMTP 发）。

## 已知余界（如实标）

- CSS：无 flex/grid、position 进行中（CSS-S6）、无 margin collapsing；行高仍档位粒度；绘制无抗锯齿；opacity 无组隔离。
- JS：无流式 body/Headers 类/WebSocket；getComputedStyle 仅三项。
- 媒体/网络：算术编码 JPEG 不支持；邮箱无 AUTH/TLS/附件/IMAP、单收件人；TLS 无 ChaCha/0-RTT/ALPN；DNS 在本沙箱未验通（待备用机 KVM 复验）。
- 硬件：电量为 POWER-S1 软件模型（QEMU 无电量计、关于页明标模拟）；录音捕获在沙箱为静默，真麦克风/真机网卡驱动待真机线；载体一加 6 待用户下单。
