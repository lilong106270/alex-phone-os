# Alex Phone OS 进度（自动同步自 CHECKPOINT 尾部，2026-12-31）

- 接线：ui.c 文档头 coop_page_begin 与 csp 并列、子资源事后闸口读
  g_resp_hdrs（串行/并行/TLS 完成点、poster、音视频 range 后）；jsrun.c
  tt_install 后 coop_install、fetch no-cors 双路闸口、live 表尾追加
  coop 条目（34 个 fill 偏移 +1 程序核验）；iframe.c 闸口在
  frame-ancestors 前；worker.c 脚本闸口；build.sh coopcoep.o。
  tools/web-proxy.py _relay 新增转发 COOP/COOP-RO/COEP/COEP-RO/CORP/
  Reporting-Endpoints/Report-To（丢头同病第四次，宿主冒烟实证）。
- 夹具 tools/web-test-site.py ROUTE_HEADERS＋/xiso* 端点（双 origin
  127.0.0.1/localhost:8130 经 proxy 8126）；ui-drive coopcoep 模式单 boot
  逐页腿＋串口 marker＋site 日志 cookie 证据＋demo 点按绿盒。

**验收逐腿**：/xiso.html 11 腿（not-isolated/sab-absent/atomics-present/
wasm-shared-blocked/opener-null/open-same/reuse/cross-kept/noopener-null/
noreferrer-null/close）、/xiso-iso.html 18 腿（isolated/sab 64/8/7/7/8/
atomics-wait not-equal/timed-out/TypeError/wasm-shared 65536 instanceof/
script-blocked/script-corp/style-corp rgb(255,0,0)/frame-same-isolated/
frame-blocked/frame-coep-isolated/frame-corp-not-isolated/popup-severed
SecurityError/popup-same-kept/worker-isolated [true,"function"]/
fetch-nocors-blocked TypeError/fetch-nocors-corp opaque/fetch-cors-acao/
reports count=7；串口 policy isolated=1、COEP blocked
style/image/script/iframe/fetch、CORP blocked corp-so、COOP severed、
report-sent type=coep/coop status=200）、/xiso-cred.html 4 腿＋site 日志
xiso-echo-cookie 无 xisoc=（credentialless cookie 省略实证）、
/xiso-ro.html 5 腿、/xiso-allowpop.html 3 腿、/xiso-corp.html 1 腿＋CORP
blocked corp-so/corp-ss、demo 点按 DEMO xiso=ok 绿盒。coopcoep 模式
rc=0（批内亦 PASS 218s）。

**回归与门禁**：168 模式（167 驱动含新 coopcoep＋default）批跑
141 驱动 PASS＋12 环境单列＋14 FAIL；14 FAIL 单跑逐个裁定全 PASS
（conn/jsdom/jsfetch/jsfetch2/jsnet/nettiles/par/sattiles/tabs2/tlspar/
cred/stream/a11y/input，日志在 state/coopcoep-s1/adjudicate-*.log；
批内 site/proxy 日志类签名簇、单跑全过，批污染）→**155 驱动 PASS＋12
环境单列、零未解释 FAIL**（含 default 156 PASS）。环境单列：css3/4/6/7/9
openbsd extcss、css5 example、css8/flexprobe/table wikipedia、https
status -2、ime search marker、search status -2。VM 三度换代（工具链
清华源整行换源恢复 qemu-system-arm/gcc-aarch64/dtc/ipxe-qemu、还原源、
QEMU 8.2.2/gcc 13.3.0 核验），回归凭 regress.json 断点续跑、全程同一
构建。门禁全过（state/coopcoep-s1/gates.txt）：默认构建 MD5 恒
07ff86acf3959c10ec7373ac93488b9a、run-shell.sh 带 logfile 真跑与 s8
基线 diff 零、字库 MD5 ce9d3ff55674695d9c436a55e7111f0c 不变零新字、
无 aarch64 QEMU 残留、longos-419 未动；UI 封存构建 43,416,800 B／MD5
4122369b6f80a91e673eebe43b13319d，盘上 Image 即封存构建，存
state/coopcoep-s1/Image-coopcoep-s1-final。演示视频
results/demo-coopcoep-s1.mp4（70 秒，封存构建脚本化真屏实录，关键帧
目检绿盒＋DEMO xiso=ok 日志）。

**残余明标**：弹窗文档不真加载/不新开标签（WindowProxy 形、切断判定只用
opener 页策略＋目标 origin、弹窗自身 COOP 不可知）；COOP 导航切断只报告
不执行；多头首个获胜；Report-To JSON 子集（首 group 首 url）；同站末两段
近似无公共后缀表；credentialless 下 CORP 仍执法；cap 4 端点/16 报告/
8 弹窗；font/SW 脚本未 gate；动态 script 无执行路径（既有残余）；
Atomics 单 agent（wait 不真阻塞、notify 恒 0）；SAB 原型继承
ArrayBuffer.prototype（与规范不符明标）。**无新包**（商店仍 23 包、
邮箱 mail 1.4）。
**浏览器面：跨源隔离（COOP/COEP/CORP）子集落地，PNA 仍未做。**

## PNA-S1 Private Network Access 子集（2026-12-31 收官）

**范围**：地址空间分类 public/private/local、公网→私有/本地
fetch/XHR 预检（Access-Control-Request-Private-Network /
Allow-Private-Network）、targetAddressSpace、iframe
allow="private-network-access" 联动、子资源预抓取闸口；
残余明标。只进 BUILD_UI。

**实现**：
- 新 pna.c/h（分类＋页面空间＋子资源闸口＋响应头 opt-in
  检查，宿主单测 29 例全过）：127/8、0/8、::1、localhost、
  *.localhost=local；10/8、172.16/12、192.168/16、
  169.254/16、100.64/10、fc00::/7、fe80::/10、*.local=
  private；其余主机名/IP=public；非 http(s)/ws(s)=unknown
  不 gate。按 URL host 分类不按 DNS 结果（明标）。
- jsrun.c：cors_plan 增 pna（目标比页面更私密且 mode 非
  same-origin 时强制预检，simple/no-cors 亦然；XHR 同路），
  预检带 ACRPN: true，答案须 ACAPN: true 否则 actual 永不
  发送 TypeError；预检缓存带 pna 位（非 PNA 答案不覆盖
  PNA 请求）；forbidden 表加 ACRPN 防伪造；
  targetAddressSpace 解析（unknown/public/private/local，
  非法 TypeError）、Request 属性/继承/clone、声明与实际
  空间不一致 fetch 入队前 reject（子集口径明标）；
  WebSocket 到更私密空间异步 error/close 1006 拒绝
  （无预检，明标）。
- ui.c：pna_page_begin 与 coop 并列安装（文档＋错误页）；
  img/script/style/@import/media/poster 预抓取闸口紧邻
  CSP 闸口，阻断打 PNA blocked marker 且 wire 零请求。
- iframe.c：更私密 frame 须 allow token（无则抓取前阻断）
  ＋子文档响应 ACAPN（无则抓取后阻断不呈现）；
  srcdoc/about:blank/data: 不 gate。无完整 Permissions
  Policy API（明标）。
- 夹具：proxy :8130 别名主机 plumbing（93.184.216.34
  public / 192.168.1.50 private / 10.0.0.5，改写上游
  127.0.0.1 保 Host 头，真 80/443 不受影响，明标）；
  site /pna.html、/pna-private.html、/pna-local.html、
  /pna-demo.html＋/pna-* 端点（wire 日志 host/origin/
  acrpn）；ui-drive pna 模式单 boot 逐页腿＋串口＋wire
  11 项＋demo 点按。

**验收逐腿**：public 页 21 腿全过（embed script/style 阻断 wire 零请求＋
同源放行；iframe 三帧仅 allow token＋ACAPN 头一帧
postMessage msgs=1，无 token 抓取前阻断、有 token 无头
抓取后阻断；fetch priv/local 预检带 ACRPN 放行、
noallow 预检无 ACAPN reject 且 actual 零命中、预检缓存
OPTIONS 恰 1 次两次命中、no-cors opaque 放行/reject、
XHR 放行/onerror；targetAddressSpace match 放行、
mismatch reject、bogus TypeError、Request 属性＋fetch
继承；WebSocket 私有 error/close 1006），private 页 4 腿
（img 同空间放行、local img 阻断、fetch local 预检放行、
fetch public 无预检 acao 零预检）、local 页 4 腿（img
私有放行、fetch 三向放行），wire 11 项全过（预检
acrpn=true、noallow actual 零命中、私有 img 仅 local 页
命中 1 次、私有 script/style 零请求、child-allow 恰 1
次、child 私有 host 恰 2 次、local child 零命中），
demo 点按绿盒。串口 marker 齐（page space 三档、PNA
blocked img/script/style/iframe×2/websocket、pna
preflight ok/blocked、tas-mismatch）。证据
logs/parallel-pna-{serial,proxy,site}.log、
results/parallel-pna-{page,demo,scan}.png。交叉模式
cors/csp/iframe/coopcoep/tt/web 单跑全过。

**回归与门禁**：169 模式（168 驱动含新增 pna＋default 门禁）回归
**155 驱动 PASS＋13 环境单列、零未解释 FAIL**（含
default 156 PASS）。批跑 150 PASS＋12 ENV＋6 FAIL，批
FAIL 单跑裁定：conn/mail3/sec/nettiles/http2 单跑全
PASS（批污染/时序，mail3 body 截断、nettiles z7 28/55、
http2 h2-api 缺失均单跑复原），https 单跑 status -2
为已知出口环境签名（批内 status -1 同族）转 ENV；13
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
