# Alex Phone OS 进度（自动同步自 CHECKPOINT 尾部，2026-12-31）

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

## FETCHMETA-S1 Fetch Metadata＋Referrer Policy 子集（2026-12-31 收官）

只进 BUILD_UI：新 `arm64-p1/fetchmeta.c/h`（765＋120 行）
＋ui.c 请求构建注入（8 个 UA tail 前统一注入、整块
fits 才拷贝绝不截断半行、6 个请求缓冲 2048→4096、
per-job ctx 防并行串扰、重定向 Referrer-Policy 更新
剩余跳、导航 pending arm、parse 期捕获
script/link/img/form/media/iframe 覆盖、子资源
loader arming）＋jsrun.c（fetch/XHR/Request
referrer/referrerPolicy 解析与反射、document.referrer、
元素 referrerPolicy/rel 反射、live 表尾追加 FETCHMETA
条目且全部填充偏移逐项 +1 程序化核对至 WEBGL -38）
＋iframe.c（nested-navigate 子文档、子脚本、routed
link/form pending metadata、子 document.referrer 活读）
＋worker.c/sw.c/houdini.c/csp.c/coopcoep.c（worker/
sharedworker/importScripts/worker fetch、SW script/
fetch/Cache.add、SW 拦截 mode/dest/initiator 线程化、
addModule、CSP/COOP-COEP report arming，作者伪造
Sec-*/Referer/Origin 剥离）＋WebSocket 升级请求
metadata（CONNECT 不带）＋quic.h H3 字段 cap 24→40
与 names 越界写 guard 修复＋build.sh fetchmeta.o
＋web-proxy.py 转发 Referrer-Policy 响应头（白名单
丢头第六度定罪；请求头 Sec-Fetch-*/Referer 本就转发）
＋夹具 /fetchmeta*.html 与 _fetchmeta 回显端点
＋ui-drive fetchmeta 模式。longos-419 只读未动，
字库零新字（夹具全英文）。

**实现**：Sec-Fetch-Site/Mode/Dest/User 全路径——
导航（地址栏/书签/历史 site=none＋user=?1、链接/
表单 user=?1 且元素覆盖 live 读、脚本 location/
Navigation API 无 user；Navigation API offer 前先
arm 链接 metadata，cross-doc pending 不被 script
arm 覆盖——rel=noreferrer 首跑失效定罪修复）、
子资源（img/script/style/@import/manifest/media/
poster/iframe nested-navigate）、fetch/XHR（含预检、
mode cors/no-cors/same-origin、dest empty）、
WebSocket（mode websocket）、worker/sharedworker/
serviceworker/importScripts/worker 与 SW realm fetch、
Houdini addModule、CSP/COOP-COEP report。Sec-Fetch
只发 potentially trustworthy 目标（https/wss/
localhost/127/8/::1），Referer 按 policy 发
http/https/ws/wss。Site 为 schemeful same-site
（可注册域末两段＋常见二级后缀小表，https→http
降级 cross-site）。Referrer Policy 八档
（no-referrer 至 unsafe-url，默认
strict-origin-when-cross-origin）：Referrer-Policy
头逗号列表取最后有效 token、legacy
never/default/always 映射、meta name=referrer 覆盖
响应头、元素 referrerpolicy 优先、rel=noreferrer
强制 no-referrer、重定向响应 restate 更新剩余跳、
fragment/userinfo 剥离、origin 形尾斜杠。
document.referrer 为导航实际发送值（顶层＋子帧
活读）；Request referrer/referrerPolicy 反射
（referrer "" 抑制 Referer 但 site 仍按 initiator、
about:client、显式 referrer 须 same-origin 否则
TypeError、无效 referrerPolicy TypeError）；
元素 referrerPolicy 反射 a/area/img/iframe/link
（无效值归一 ""）＋rel 反射 a/area/link。

**验收逐腿**：/fetchmeta.html 17 腿全过
（referrer-empty、fetch-same/cross/same-origin-mode/
preflight/no-referrer、Request 反射、XHR、script/
style loaded、element-reflect、worker-fetch 等）、
/fetchmeta-policy.html 2 腿（Referrer-Policy: origin
同源 fetch/img referer 为 origin 形）、
/fetchmeta-meta.html 2 腿（meta no-referrer fetch
无 referer）、link 三变体 tap（normal 全 URL、
noreferrer 无、origin 形 document.referrer）、
地址栏直达复验空 referrer、wire 12 项全过
（同源/跨源 img、script、style、iframe 同源/跨源、
manifest、worker 脚本、worker fetch、预检 OPTIONS、
地址栏导航 site=none user=?1、链接导航
site=same-origin user=?1；48 条 WEBTEST FETCHMETA
行）。证据 logs/parallel-fetchmeta-{serial,proxy,
site}.log、results/parallel-fetchmeta-*.png。

**回归与门禁**：171 模式（170 驱动含新增
fetchmeta＋default 门禁）回归批跑 153 PASS＋12 ENV
＋5 FAIL，批 FAIL 单跑裁定 fetchmeta/pna/conn/
jsfetch/jsfetch2 均 PASS（批污染/时序/pool 瞬断，
见 state/fetchmeta-s1/adjudication.txt），裁定后
**158 驱动 PASS＋12 环境单列、零未解释 FAIL**
（含 default 159 PASS）。12 ENV 签名：css3/4/6/7/9
openbsd extcss、css5 example、css8/flexprobe/table
wikipedia、ime search marker、search proxy 未起、
https status -2。回归跨 VM 多度换代凭 regress.json
断点续跑、工具链按清华源整行换 URIs 恢复后还原、
qemu 缺失假 FAIL 条目剔除重跑，Image MD5 全程不变
同一构建。门禁全过：默认构建 MD5
`07ff86acf3959c10ec7373ac93488b9a` 不变、run-shell 与
s8 diff 零、字库 MD5 未动零新字、无 aarch64 QEMU
残留、longos-419 未动。UI 封存构建 43,455,656 B／
MD5 `6108f939c372981e0e1b65d6cf4e314b`（门禁重建与
回归构建一致），存 state/fetchmeta-s1/
Image-fetchmeta-s1-final，盘上 Image 为封存构建。
演示视频 results/demo-fetchmeta-s1.mp4（70 秒，封存
构建录制，关键帧目检绿盒＋DEMO fetchmeta=ok
same/cross dest/mode/site/referer）。

**残余明标**：site 近似无公共后缀全表（末两段＋
小表）；worker/SW 脚本响应 Referrer-Policy 未记录，
worker realm fetch/importScripts 用默认 policy
（init referrerPolicy/referrer 覆盖已支持）；Origin
头仍只有页面 fetch/XHR（导航/表单 POST/子资源/
worker/SW/iframe/WS 无 Origin，相邻缺口未静默修）；
DL chunk/resume、bgfetch、地图瓦片、商店、天气等
内部抓取不发 metadata；动态插入 img/script/link
不抓取（既有 scope）、动态 meta 不安装、子文档
meta 未建模；DOM 属性 cap 8/名截断 15 使属性多的
元素 referrerpolicy 可能被挤掉（script/link parse
期捕获避开）；g_resp_hdrs 4096/child_hdrs 2048
截断可切 Referrer-Policy 行；网络/TLS 失败分支
旧页面 policy 状态残留；window.open 假弹窗无
referrer 线程化；WebTransport CONNECT 未加
Sec-Fetch；后台标签 media initiator 可能串页；
form/script 无 referrerPolicy IDL 反射（form 覆盖
parse 期捕获、script 同）。**无新包**（商店仍
23 包、邮箱 mail 1.4）。
**浏览器面：Fetch Metadata＋Referrer Policy 子集落地。**
