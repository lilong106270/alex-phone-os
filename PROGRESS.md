# Alex Phone OS 进度（自动同步自 CHECKPOINT 尾部，2026-12-30）

（good day）/policy-args/policy-dup/policy-badname/policy-norule/policy-null/
ctor-illegal/empty/default-null/type-lookup/string-inner/trusted-inner/outer
（outerHTML get 含 id、set 替换）/adjacent/doc-write/script-src-open/srcdoc-open/
san-default（onclick/script/javascript:/onerror/iframe/style 全除、data:image
保留、__pwn=0）/san-allow（div/span 解包、title/id 除、class 留）/san-remove/
san-dataattr/san-frag/san-for（DIV）/san-get/sethtml-unsafe（onclick 保留）；
绿盒。tt-enforce.html 28 腿全 ok——policy-allowed/policy-denied/
inner-string-blocked（内容不变）/inner-trusted/inner-wrong-type/adjacent 双向/
outer 双向/write 双向/eval 双向/function 双向/timer-blocked/timer-trusted/
script-src property 双向/script-setattr 双向/srcdoc 双向/sethtml-open（消毒
非 TT sink）/unsafe 双向/violation-event（n=12、directive/disposition/
blockedURI 全对）/report-uri（count>0）。tt-default.html 6 腿——default-policy/
default-convert（evil→safe）/default-sink-name（含 innerHTML）/default-eval/
default-script-url/default-dup。tt-report.html 3 腿——inner-allowed/
eval-allowed/violation-event（disposition=report）。demo 真 tap 绿盒
（DEMO tt=ok）。

**定罪链**：①san-allow 嵌套解包漏 span（promoted 子节点未再查白名单）→
san_process 递归处理 promoted 子节点；②dataAttributes:false 未生效（只在
attributes 白名单分支判）→data-* 无条件丢弃；③new Function(TrustedScript)
报 must be called with new（tt 包装 JS_Call 调 CSP constructor 包装）→改
JS_CallConstructor；④setTimeout(TrustedScript) 不跑（引擎 timer 只收函数、
字符串静默回 0）→unwrap 后经 CSP-gated Function 构造转函数体；⑤report-uri
腿时序（fetch 计数 900ms 未回）→夹具等待放宽 1800ms。均修复复验（tt-run6
rc=0）。VM 四度换代丢工具链（回归两度 SIGTERM 中断、裁定跑一度被杀），均按
既定流程恢复（清华源整行换源、装 qemu-system-arm/gcc-aarch64-linux-gnu/
device-tree-compiler/ipxe-qemu/python3-pil/ffmpeg、还原源、版本核验
QEMU 8.2.2/gcc 13.3.0/dtc 1.7.0），回归凭 regress.json 断点续跑、全程同一
构建（封存 MD5 与回归构建一致）。

**回归与门禁**：交叉先行 csp/iframe/forms/jsdom/shadow/sel/clip/tabs2/web/
worker/sw 11/11 rc=0。167 模式（166 驱动含新 tt＋default）批跑
152/166 PASS＋12 环境单列＋2 FAIL，单跑裁定 idb PASS（批跑 test site 未起
基础设施抖动）、live PASS（批跑 RemoteDisconnected 上游断连）→**154 驱动
PASS＋12 环境单列、零未解释 FAIL**（含 default 155 PASS）。环境单列签名：
css3/4/6/7/9 openbsd extcss、css5 example、css8/flexprobe/table wikipedia、
https status -2、ime search marker、search proxy 未起。门禁全过
（state/tt-s1/gates.txt）：默认构建 MD5 恒 07ff86acf3959c10ec7373ac93488b9a、
run-shell.sh 带 logfile 真跑与 s8 基线 diff 零、字库 MD5
ce9d3ff55674695d9c436a55e7111f0c 不变零新字、无 aarch64 QEMU 残留、
longos-419 未动；UI 封存构建 43,398,720 B／MD5
167e754810dad08dfd6dafd188e1748c，盘上 Image 即封存构建，存
state/tt-s1/Image-tt-s1-final。演示视频 results/demo-tt-s1.mp4（65 秒，
封存构建脚本化真屏实录，关键帧目检绿盒＋三行日志）。

**残余明标**：cap 16 策略/256 trusted 值（槽位 end_page 才释放，长页大量
create 可耗尽）/32 sanitizer/48 名；属性名 >15 字符无法枚举过滤
（dom_attr_names cap）；注释被解析器先行丢弃；setHTML 不触发 shadow DOM
生命周期回调（innerHTML setter 会）；worker realm 无 trustedTypes；
eval 包装 indirect（CSP-S1 先例）；document.write 无解析插入点（追加 body
末尾）；动态 script 执行无路径（CSP-S1 残余，script src 只 gate＋落属性）；
meta 交付 require/trusted-types 按 CSP meta 规则处理；Sanitizer 配置
elements/attributes 的命名空间/属性级 {name,attributes} 细粒度不建模；
getAttributeType/getPropertyType 子集表外回 null。**无新包**（商店仍
23 包、邮箱 mail 1.4）。
**浏览器面：Trusted Types＋Sanitizer 子集落地。**

## COOPCOEP-S1 跨源隔离子集（2026-12-30 收官）

**口径**：Cross-Origin-Opener-Policy（same-origin/same-origin-allow-popups/
unsafe-none＋Report-Only）、Cross-Origin-Embedder-Policy（require-corp/
credentialless＋Report-Only）、Cross-Origin-Resource-Policy（same-origin/
same-site/cross-origin 本体执法）、crossOriginIsolated 真值（secure context
＋COOP same-origin＋COEP require-corp/credentialless）、隔离联动
SharedArrayBuffer/Atomics.wait/WebAssembly.Memory({shared:true}) 真门控、
COEP 下跨源子资源 CORP/CORS 闸口、Reporting-Endpoints/Report-To 报告
（application/reports+json）。同站判定 scheme 相同＋host 末两段相同
（IP/localhost/单段为自身站、127.0.0.1 与 localhost 互为跨站，无公共
后缀表明标）。

**实现**（全进 BUILD_UI；备份 state/coopcoep-s1/*.orig）：
- `arm64-p1/coopcoep.c/h` 新约 1100 行：文档头解析（非法值回落
  unsafe-none/none、多头首个获胜明标、report-to 参数、Reporting-Endpoints
  name="url" 列表、Report-To JSON 子集首 group 首 url、cap 4 端点）、
  隔离真值、CORP 本体闸口（no-cors 子资源 img/script/style/media/poster/
  fetch/worker 脚本/iframe 文档）、COEP require-corp 闸口（跨源 no-cors
  无 CORP 放行且无 ACAO 则阻断、report-only 放行＋报告）、credentialless
  省略 cookie（fetch/jsrun cors_plan suppress、iframe/worker 脚本/ui.c
  ui_ck_suppress_set＋g_ck_suppress＋TLS job no_cookies 逐 job；CORP 在
  credentialless 下仍执法明标）、iframe 闸口（父 require-corp 时跨源子
  文档须 CORP 放行或自带 COEP、子 crossOriginIsolated＝父隔离∧（同源
  ∨子带 COEP）、srcdoc/about:blank 继承）、window.open WindowProxy
  （closed/opener/name/location.href get/set/postMessage/close/focus/blur，
  弹窗文档不真加载不新开标签明标、COOP same-origin 跨源切断 opener=null
  ＋href getter SecurityError＋setter 可导航、allow-popups 保留、
  report-only 只报告、noopener/noreferrer 返回 null、命名复用、cap 8）、
  报告队列 cap 16 tick 泵 POST、串口 marker COOPCOEP/COEP/CORP/COOP。
- SAB 真门控：非隔离页 coop_install 删除全局 SharedArrayBuffer、worker
  realm 按 coop_isolated() 装 SAB＋真值 crossOriginIsolated（替换原硬编码
  true）、wasm shared 非隔离抛 TypeError；/wasm2.html 与 /worker.html
  路由加 COOP+COEP 头走诚实隔离路线。定罪三项：wk SAB 套原生 SAB 原型
  致 sab.byteLength 类校验抛错（改自建原型＋自有 byteLength getter）、
  原生 Atomics 拒非 shared 类 SAB（Atomics 全套改 JS shim 无条件安装、
  单 agent 口径）、wasm shared buffer instanceof（buffer 原型指向自家
  SAB.prototype）。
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
