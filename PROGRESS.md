# Alex Phone OS 进度（自动同步自 CHECKPOINT 尾部，2026-12-30）

（首跑 5 腿 err=Error）→ js_net_settle 改 js_type_error。②web-proxy 丢
Access-Control-* 头（http 路径 ACAO 永不达客机）→ 转发全族。③夹具站 /cors- 前缀
分发吞 /cors-demo.html 致 demo 404 → 分发排除 .html。④交叉面 jsfetch2 stream-hdr
null：x-stream 跨源被过滤是正确 CORS 行为，夹具 opt-in ACEH 后 PASS。⑤perf demo
longtask missing（CORS 构建 3/3 FAIL、CSP 封存 PASS）：click handler burst 原只靠
buffered-replay 竞态浮现，js_click_body 加 perf_longtask 记录后 PASS。⑥回归批
h3/ipv6eng FAIL：跨源 fetch 目标夹具未 opt-in（h3-altsvc /echo、ipv6-peer 字面
[2001:db8:1::99] data.json、客机 h3 loopback origin /hello，串口 cors blocked
url=… 在案）→ 三处加 ACAO `*`，单跑全 PASS（h3/ipv6eng 在封存构建复验）。

**回归**：166 模式（165 驱动＋default）。批跑（构建 69261be5）145 PASS＋12 ENV＋
8 FAIL；单跑裁定 conn/idb/nettiles/polish PASS（时序/夹具 bind/瓦片上游）、
http2 PASS（批+首单 perf 页 tls err=io 传输抖动）、h3/ipv6eng PASS（夹具 opt-in，
封存构建）、https ENV（example.com status -2 出口签名）。**总账 152/165 驱动 PASS
＋13 环境单列＋0 未解释 FAIL（含 default 153 PASS）**。ENV 13 项带签名：css3/4/6/7/9
openbsd extcss、css5 example 首段、css8/flexprobe/table wikipedia、ime search
marker、sattiles 瓦片、search proxy 未起、https example.com status -2。VM 三度
换代抹工具链均按既定流程恢复（杀 replay apt 精确 PID 含父 sh、清华源整行换源装
qemu-system-arm/gcc-aarch64/device-tree-compiler/ipxe-qemu/python3-pil、还原源、
独立核验 QEMU 8.2.2/gcc 13.3.0/dtc 1.7.0）凭 regress.json 断点续跑；批跑构建
69261be5 与封存构建 3a956505 仅差 h3.c origin ACAO 字符串，h3/ipv6eng/http2/
https/cors 五模式已在封存构建复验，如实记不冒充单构建。模式间清 /tmp PPM。

**门禁**（state/cors-s1/gates.txt 全 rc=0）：默认构建 MD5
`07ff86acf3959c10ec7373ac93488b9a` 不变、run-shell 真跑与 logs/s8-full-serial.log
diff 零差异、字库 font_data.h MD5 `ce9d3ff55674695d9c436a55e7111f0c` 未动零新字
（1350 字形）、无 qemu-system-aarch64 残留、longos-419 未动、新代码只进 BUILD_UI。
UI 封存构建 43,376,232 B／MD5 `3a95650596a958041363f928d143cc7a`，存
state/cors-s1/Image-cors-s1-final（门禁重建 MD5 与候选一致）。

**演示视频**：results/demo-cors-s1.mp4（70 秒、837,999 B，封存构建脚本化键鼠真屏
实录，关键帧 demo-cors-s1-key{1,2,3}.png 目检）。

**残余明标**：worker/SW realm fetch 不 CORS-gate（SW respondWith 答复过校验）；
重定向中间跳不逐跳校验、Origin 不重算/不补（同源起始重定向到跨源 wire origin=-）、
cookie 决策入队定版不随重定向重算、Response.url 恒原始 URL（final_url 仅供
分类/redirected）；预检缓存 cap 16/Max-Age 钳制/不落盘；ACRH 头名插入序非 spec
排序；Range safelist 单段子集；getAllResponseHeaders 格式子集；legacy/h3 deliver
路径 cookie 已收获（流式为主路径、deliver 无 final_url 用初始 xo 校验）；非
http(s) 目标不 gate；private network access/COEP/COOP 不做；Headers 对象无
guard；statusText 恒 ""。**无新包**（商店仍 23 包、邮箱 mail 1.4）。
**浏览器面：CORS 跨源子集落地，FETCH-S2 mode/credentials 残余销账。**

## TT-S1 Trusted Types＋Sanitizer 子集（2026-12-30 收官）

**口径**：Trusted Types 策略/类型/sink 闸口与 Sanitizer API 子集——
trustedTypes.createPolicy（createHTML/createScript/createScriptURL、额外参数转发、
null/undefined 规则结果转空串、缺规则 TypeError、策略名 token 校验、重名 TypeError
除非 'allow-duplicates'、enforcing trusted-types 指令限名含 default、'none' 全禁）、
TrustedHTML/TrustedScript/TrustedScriptURL 不透明值（非法构造器、toString/valueOf）、
isHTML/isScript/isScriptURL、emptyHTML/emptyScript、defaultPolicy、
getAttributeType/getPropertyType 子集表；CSP require-trusted-types-for 'script'
联动 sink 闸口（enforcing 字符串 TypeError＋违规事件/report-uri、report-only 记录
放行、default policy 转换并转发 sink 名、错误种类 trusted 值恒 TypeError、无指令
字符串直通）。Sink 面：innerHTML/outerHTML（本步新增 get/set）/insertAdjacentHTML/
setHTMLUnsafe/document.write/writeln（本步新增，追加 body 末尾子集口径明标）/
iframe srcdoc（property＋setAttribute）/script src（property＋setAttribute）/
eval/Function/setTimeout/setInterval 字符串形。Sanitizer：new Sanitizer(config?)/
sanitize→DocumentFragment/sanitizeFor/get()、Element.setHTML(input,{sanitizer})；
配置 elements/removeElements/attributes/removeAttributes（字符串或 {name}）、
comments、dataAttributes；默认整棵丢弃 script/iframe/object/embed/link/meta/base/
title/frame/frameset/applet/style/noscript/template/slot/portal、删全部 on* 属性、
删 URL 属性中 javascript:/vbscript:/livescript: 与非图片 data:（src/poster 的
data:image/* 非 svg 放行）；elements 白名单未列元素解包保留子节点（危险表仍整棵
丢）、attributes 白名单只留列名（data-* 视 dataAttributes）、on* 永不保留。
动手前现状核实：全树无 trustedTypes/TrustedHTML/Sanitizer/setHTML/
require-trusted 任何实现。

**实现**（全进 BUILD_UI；备份 state/tt-s1/*.orig）：
- `arm64-p1/tt.c` 新 1417 行：策略/值/sanitizer 池（cap 16/256/32、每配置列表
  48 名明标）、三独立 QuickJS class 不透明值、tt_unwrap 闸口核心、eval/Function/
  timer 包装（仅 require 指令任一 disposition 时安装、链在 CSP 包装外层、Function
  只 gate 末参函数体、timer 字符串经 CSP-gated Function 构造转函数体——引擎 timer
  只收函数）、Sanitizer 解析走既有 DOM 桥（js_el_proto_value/js_el_node_of/
  js_el_wrap_node）、状态入 TAB-S2 live blob（tt_live_table）。
- `arm64-p1/csp.c` 1494→1556 行＋`csp.h`：指令表追加 require-trusted-types-for/
  trusted-types（无 fallback），导出 csp_tt_mode（0 无/1 enforcing/2 report-only）、
  csp_tt_policy_allowed（限名＋allow-duplicates）、csp_tt_violation（复用
  record_violation，effective directive=require-trusted-types-for、
  blockedURI=trusted-types-sink、sample=sink 名＋值片段）。
- `arm64-p1/jsrun.c` 27762→28001 行：tt_install 在 csp_install 后、tt_end_page、
  live 表尾追加 tt 条目且全部填充偏移逐项 +1 核对；sink 接线 innerHTML/
  insertAdjacentHTML/setAttribute（script src/iframe srcdoc）/script src property/
  iframe srcdoc property；新增 outerHTML get/set（序列化标签＋属性＋inner、setter
  beforebegin 插入＋移除节点＋shadow 生命周期）与 document.write/writeln。
- `arm64-p1/build.sh`：UI 组加 tt.c→tt.o（紧随 csp.o）。
- 夹具：web-test-site.py 增 /tt.html（无策略面 26 腿）、/tt-enforce.html（header
  require-trusted-types-for 'script'; trusted-types ttpol default; report-uri
  28 腿）、/tt-default.html（default 转换 6 腿）、/tt-report.html（report-only
  3 腿）、/tt-demo.html；ui-drive 新 tt 模式（单启动、proxy:8126＋site:8130、
  新鲜盘 state/tt-s1/tt-disk.img）。夹具全英文零新字。

**客机证据**（tt 模式 rc=0，logs/parallel-tt-serial.log、
results/parallel-tt-{page,demo}.png）：tt.html 26 腿全 ok——api/policy-create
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
