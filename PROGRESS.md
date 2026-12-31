# Alex Phone OS 进度（自动同步自 CHECKPOINT 尾部，2026-12-31）

ENV 签名：css3/4/6/7/9 openbsd extcss、css5 example、
css8/flexprobe/table wikipedia、ime search marker、
sattiles 40/50、search proxy 未起、https status -2。
回归跨 VM 三度换代凭 regress.json 断点续跑，Image MD5
全程不变同一构建；工具链按清华源整行换 URIs 恢复后
还原。门禁全过：默认构建 MD5
`07ff86acf3959c10ec7373ac93488b9a` 不变、run-shell 与
s8 diff 零、字库 MD5 未动零新字、无 aarch64 QEMU
残留、longos-419 未动。UI 封存构建 43,423,520 B／MD5
`87445fdf4b427e658a1fbb4a2ae4f983`（门禁重建与回归
构建一致），存 state/pna-s1/Image-pna-s1-final，盘上
Image 为封存构建。演示视频 results/demo-pna-s1.mp4
（70 秒，封存构建录制，关键帧目检绿盒＋DEMO pna=ok）。

**残余明标**：DNS 结果不分类（public 名解析到私有 IP
不抓）；简写/十六进制 IPv4 按主机名；顶层导航与表单
提交不 gate（规范口径）；worker 脚本 same-origin 不
单独 gate、worker/SW realm fetch 不 gate（CORS 先例）；
重定向中间跳进更私密空间不逐跳复查（CORS 残余）；
font 本就不抓取、SW 脚本未 gate；targetAddressSpace
不一致在 fetch 时 reject（构造只存声明）；iframe allow
只做 private-network-access token、无 permissionsPolicy
API；WebSocket 无预检直接拒绝。**无新包**（商店仍
23 包、邮箱 mail 1.4）。
**浏览器面：Private Network Access 子集落地。**

## PERMPOL-S1 Permissions Policy 子集（2026-12-31 收官）

PNA-S1 残余「iframe allow 只做 private-network-access
token、无 permissionsPolicy API」销账。只进 BUILD_UI：
新 `arm64-p1/permpol.c/h`（约 950 行）＋ui.c 页面安装
（pp_page_begin 与 csp/coop/pna 并列、文档响应头）＋
jsrun.c 接线（pp_install 在 coop_install 后、
pp_end_page、live 表尾追加 PERMPOL 条目且全部填充
偏移逐项 +1 程序化核对、live blob 2560K→3072K、
iframe 元素 permissionsPolicy getter、全屏/PiP 闸口）
＋iframe.c（pp_frame_begin 在 load_frame 尾、子脚本
前；子 document permissionsPolicy；iframe_cur_frame
导出供闸口判当前文档；iframe_ensure_loaded 供元素面
首次访问触发加载——元素面首跑全假定罪：父脚本在
tick scan 加载子帧前读元素面、策略未装，与
contentWindow 同口径首次访问加载修复）＋各功能
模块闸口（record/device/pay/webusb/serial/midi/
clip/sensor/xr/cred/speech 各一至三处 pp_allows）
＋build.sh permpol.o＋web-proxy.py 转发
Permissions-Policy/Report-Only/Feature-Policy 头
（白名单丢头第五度定罪同 CSP/CORS/COOPCOEP/PNA）
＋夹具 /permpol*.html＋ui-drive permpol 模式。
longos-419 只读未动，字库零新字。

**实现**：38 功能表（accelerometer 至
xr-spatial-tracking，默认 self，autoplay/gamepad/
picture-in-picture/attribution-reporting/
browsing-topics 默认 *，Chrome 形）；Permissions-
Policy 头指令 feature=(allowlist)/feature=*/feature=()
（self/星号/带引号 origin 解析、未知指令忽略、
不可解析 origin 丢弃、allowlist 上限 4 origin）；
legacy Feature-Policy 头（分号、'self'/'none'/星号，
PP 头同名指令覆盖）；Permissions-Policy-Report-Only
不执法、allowsFeature 命中 would-block 打串口
marker（无 Reporting API body 明标）；iframe allow
属性委托（裸 feature=src origin、allowlist 形
self/src/星号/'none'/origin、allowfullscreen 旧式
fullscreen 星号）；子帧有效策略＝委托 ∩ 子文档头
策略，同源子帧无 allow 继承父策略、跨源无 allow
默认 self 功能全阻断而默认星号功能放行、srcdoc/
about:blank 继承父 origin 与策略再被 allow 收窄、
sandbox 无 allow-same-origin 子帧 origin null 全
阻断；document.permissionsPolicy（顶层＋子文档）与
iframe 元素 permissionsPolicy 三面同源
allowsFeature（含 origin 参数）/features/
allowedFeatures/getAllowlistForFeature，未知功能
allowsFeature 回 false。闸口与既有权限仓联动：
getUserMedia camera/microphone（提示对话框前
NotAllowedError）、geolocation get/watch（error
code 1）、battery、screen-wake-lock、PaymentRequest
.show、usb/bluetooth/nfc、serial/hid、midi、
clipboard read/write、web-share、Generic Sensor
start（error 事件 NotAllowedError）、xr
requestSession、WebAuthn get/create
（publickey-credentials-get/create）、speech
recognition（error not-allowed）、fullscreen/
picture-in-picture、navigator.permissions.query
对策略阻断名回 denied（仓状态不变、放行名照旧
反映真实仓）；阻断打串口 PERMPOL blocked
feature=<名> marker，页面/子帧策略打 PERMPOL
policy/frame marker。子帧脚本闸口按子帧策略判
（iframe_cur_frame），父页脚本按顶层策略。

**验收逐腿**：/permpol.html 35 腿全过（API 面/
features 38/allowedFeatures 含 mic geo 不含
camera payment/allowsFeature self 与 origin 参数
三向/未知 false/getAllowlist 空/双 origin/星号；
gum camera、battery、wakelock、payment、usb、
bluetooth、nfc、serial、hid、clipboard-write、
share、sensor、xr、cred get/create 逐一
NotAllowedError 阻断，geo 定位、midi、fullscreen、
PiP 放行，perm query camera/clipboard-write
denied 而 geo granted）；/permpol-block.html 10 腿
（mic/geo/fullscreen/PiP/clipboard-read 阻断、
geo get+watch code 1、gum mic、speech
not-allowed、perm query geo denied、camera 默认
放行）；/permpol-legacy.html 4 腿（Feature-Policy
camera 'none'/geo 'self'/payment 星号＋gum 阻断）；
/permpol-ro.html 2 腿＋report-only marker；
/permpol-frames.html 9 腿＋子帧串口逐帧
（same cam=1 geo=1 继承、cross cam=0 geo=0
pip=1、allow cam=1 geo=1 mic=0、none cam=0
geo=1、hdr cam=1 fs=0 子头收窄、afs fs=1；
子帧 geo same/allow fix、cross err1；元素面与
子文档面一致）；demo 点按绿盒。证据
logs/parallel-permpol-{serial,proxy,site}.log、
results/parallel-permpol-{page,demo,scan}.png。

**回归与门禁**：170 模式（169 驱动含新增 permpol＋
default 门禁）回归批跑 155 PASS＋12 ENV＋2 FAIL，
批 FAIL 单跑裁定 forms/http2 均 PASS（批污染/时序，
http2 flow-echo 缺失单跑复原），裁定后 **157 驱动
PASS＋12 环境单列、零未解释 FAIL**（含 default
158 PASS）。12 ENV 签名：css3/4/6/7/9 openbsd
extcss、css5 example、css8/flexprobe/table
wikipedia、ime search marker、search proxy 未起、
https status -2（sattiles/nettiles 本轮 PASS）。
回归跨 VM 四度换代凭 regress.json 断点续跑、工具链
按清华源整行换 URIs 恢复后还原，Image MD5 全程不变
同一构建。门禁全过：默认构建 MD5
`07ff86acf3959c10ec7373ac93488b9a` 不变、run-shell 与
s8 diff 零、字库 MD5 未动零新字、无 aarch64 QEMU
残留、longos-419 未动。UI 封存构建 43,438,016 B／
MD5 `cb1c1ccb1b04086b35a1c970931fd5d1`（门禁重建与
回归构建一致），存 state/permpol-s1/
Image-permpol-s1-final，盘上 Image 为封存构建。
演示视频 results/demo-permpol-s1.mp4（70 秒，封存
构建录制，关键帧目检绿盒＋DEMO permpol=ok＋子帧
cam=0 geo=0 pip=1）。

**残余明标**：allowlist 上限 4 origin、未知指令
忽略、不可解析 origin 丢弃；report-only 只打
marker 无 Reporting API body；autoplay/
display-capture/encrypted-media/storage-access/
local-fonts/idle-detection/window-management/
speaker-selection/compute-pressure/sync-xhr 只
列名可查无闸口（无对应 API 面或 play() 非
autoplay）；worker realm 无 permissionsPolicy 面、
其功能调用不 gate（CORS 先例）；嵌套 iframe 按
顶层策略委托（iframe.c 父模型）；父头显式
feature=星号 时跨源子帧无 allow 仍阻断（委托须
allow 属性、默认星号功能除外，规范口径）。
**无新包**（商店仍 23 包、邮箱 mail 1.4）。
**浏览器面：Permissions Policy 子集落地。**
