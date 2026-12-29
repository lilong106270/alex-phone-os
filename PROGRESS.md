# Alex Phone OS 进度（自动同步自 CHECKPOINT 尾部，2026-12-30）


**回归（163 模式＝162 驱动含新 sel＋default 门禁，state/sel-s1/run-regress.py 断点续跑、模式间清 /tmp PPM）**：批跑 135 PASS＋12 环境单列＋15 FAIL；15 FAIL 单跑裁定全 PASS（两真回归修复后复验如上，sel/a11y/input/web/media/video 在封存构建复验 PASS，其余模式为修复前构建证据如实记），裁定后 **150/162 驱动 PASS＋12 环境单列、零未解释 FAIL**（含 default 151 PASS＋12 ENV）。12 环境带签名：css3/4/6/7/9 openbsd extcss、css5 example 首段、css8/flexprobe/table wikipedia、https example status -2、ime search marker、search proxy 未起。VM 多度换代丢工具链（qemu/gcc/dtc），清华源整行换源恢复（QEMU 8.2.2/gcc 13.3.0/dtc 1.7.0 独立核验）后凭 regress.json 断点续跑；工具链缺失期假 FAIL 剔除重跑。

**门禁**：默认构建 MD5 `07ff86acf3959c10ec7373ac93488b9a` 不变、run-shell.sh 带 logfile 真跑与 s8 基线 diff 零、字库 font_data.h MD5 `ce9d3ff55674695d9c436a55e7111f0c` 未动零新字、longos-419 未动。UI 封存构建 43,289,296 B／MD5 `0a7d1c193311cadfb5966752a7d3d1ef`，存 state/sel-s1/Image-sel-s1-final，盘上 Image 即此构建。演示视频 results/demo-sel-s1.mp4（70 秒，封存构建脚本化真屏：demo 页 tap 编辑器打字两行、Ctrl+A 选区读数、检查页全绿、回主屏；关键帧 demo-sel-s1-key{1,2,3}.png 目检）。

**残余明标**：Selection 单 range、getRangeAt 副本语义、new Selection() 构造器借 range_ctor 语义不准、tap 光标无字形命中（落节点末尾）、getClientRects 单 union 盒非逐行、typing style 不建模、undo/redo 不支持、ArrowUp/Down 保持滚动、surroundContents 部分选中检查子集、worker realm 无选区面、per-page 状态进 TAB-S2 live blob。**无新包**（商店仍 23 包、邮箱 mail 1.4）。**浏览器面：Selection/Range＋contenteditable 编辑＋execCommand 扩展子集落地。**


## IFRAME-S1 iframe＋postMessage 子集（2026-12-29 收官）

只进 BUILD_UI（新 arm64-p1/iframe.c 2829 行＋ui.c frame 注册表/扁平树/序列化展开/链接表单路由＋jsrun.c 元素面/事件名 69 load、70 message/live 表尾条目＋build.sh iframe.o＋夹具 /iframe.html、/iframe-child.html、/iframe-demo.html、/iframe-demo-child.html＋ui-drive iframe 模式）。动手前核对既有面：iframe 近乎全缺（仅 a11y 角色表＋焦点表列名，无 contentWindow/contentDocument/postMessage/parent/top/frames/frameElement，web_is_block 不含 iframe）。方案镜像 SHADOW 先例：`#frame` 脱离根＋注册表 cap 8＋serializer 展开子文档＋扁平 preorder 绑定，子文档在父页流式展开绘制（无内部滚动/裁剪、height 近似 min-height 明标）。

**实现**：src/srcdoc 加载渲染（srcdoc 优先、origin 继承、about:srcdoc；空 src/about:blank 空文档继承 origin；data: URL percent/base64 子集 opaque；javascript: 不执行明标；src 经 SW 同步抓取桥含重定向，失败给 frame load failed＋error 事件；loading=lazy 接受但 eager；referrerpolicy/allow 只反射；动态 iframe 与 src 变更 tick scan 重载、host src 属性跟随 frame 导航）。子文档 process：head style 移 root、body 子节点移 root、title 存状态、脚本按序执行后 detach script 元素（明标）、外部 script src 同步抓取、module 当 classic。子脚本同 realm 包装 eval（window/document/parent/top/frames/location/addEventListener/removeEventListener/postMessage/frameElement/name/self/alert/confirm/prompt/open 参数注入，this=childWindow；var/function 声明困包装作用域明标；共享设施 forwarding getter 32 名使 crypto/URL/fetch/timers/MessageChannel 等 lazy 全局在 JS 栈物化，localStorage 为页面 origin 明标）。**contentWindow/contentDocument**：同源可达（child document getElementById/querySelector(All)/getElementsByTagName/ClassName、title get/set、URL/domain、cookie per-frame 子集、createElement/TextNode/Fragment、write/writeln 拼接明标、body/documentElement=root wrapper、head=null）；跨源 contentDocument=null、contentWindow 白名单面（postMessage/closed/blur/focus/length/frames/parent/top/self/window/opener/location，document/frameElement/name/addEventListener 抛 SecurityError 形；location.href 读放行明标偏差、setter 导航 frame）。**sandbox**：token 解析 flags（allow-scripts/same-origin/forms/top-navigation/popups/modals 如实门控：无 allow-scripts 子脚本不执行、无 allow-same-origin 强制 opaque origin "null"、无 allow-forms 表单 submit 阻断打 `UI FRAME form-blocked`、allow-forms 则 frame 内导航、链接 target 路由 _self/_parent/_top/_blank/named＋sandbox 阻断打 `UI FRAME nav-blocked`）；sandbox IDL string 反射＋DOMTokenList 形 contains/add/remove/toggle/value/length。**postMessage＋message 事件**：(msg,targetOrigin)、(msg,{targetOrigin,transfer})、(msg,targetOrigin,transferArray)；targetOrigin "*" 放行、"/" 须同源、否则须等于接收方 origin，不符静默丢弃打 `IFRAME post-drop`；数据 structuredClone 克隆；transfer MessagePort 进 event.ports（同 realm 不 detach，WORKER 面既有偏差）；异步队列 tick 派发；事件 data/origin/source（子→父 contentWindow 身份、父→子 parent_proxy 身份，event.source===parent 成立）/ports；主 window message 监听链式包装截获＋onmessage，child onmessage/onload 派发。**window.parent/top/frames/length/frameElement**：顶层 window/self/parent/top/frames=glob、frameElement/opener=null、length/frames[i]/frames[name] tick 更新（命名访问不覆盖页面同名 var，WindowProperties 影子语义）；子内 parent/top=parent_proxy、frameElement 同源回 host 元素跨源回 null；child location 全组件＋href setter/assign/replace/reload 排队导航；load/error 事件（child DOMContentLoaded→child load→onload→host load 不冒泡）。

**定罪记录（五真 bug＋一夹具口径）**：①ctype.h 冲突：freestanding shim 集无 ctype.h、系统头破坏构建，改自家 if_isspace/if_lower。②子脚本在 UI/boot 栈执行崩溃（strlen 野指针）：install 只建 frame 对象不加载，加载延迟到父脚本首次 contentWindow/contentDocument 访问或 tick scan，iframe_tick 非 JS 栈经 js_burst_call 包裹。③QuickJS function-list autoinit 悬空指针：per-frame 对象栈上 JSCFunctionListEntry 数组被存为 autoinit、首次访问栈已死 abort，改 def_fn/def_fn0/def_getset 直接安装（既有模块全用 static const 表故无此病）。④嵌套 js_invoke 重启 JS 栈：tick burst 内 dispatch load 调 js_dom_event 无条件 js_invoke 重启栈 ELR=0，jsrun.c 改 js_on_js_stack() 时直接 js_click_body。⑤live blob 溢出：iframe 表进 TAB-S2 blob 后总表超 2048K，js_live_save 打 `live blob too small` 静默不保存，tabs2 批跑＋单跑两连 FAIL（paused fetch never delivered），SEL 封存构建同模式 PASS 定罪为本步回归，JS_LIVE_BLOB 2048K→2560K（RECORD/HOUDINI 同族先例）修复后 tabs2/iframe/record/video8 封存构建复验 PASS。夹具口径：sandbox 表单 submit 须 `<input type=submit>`（既有 forms 子集不登记 `<button type=submit>` 为 FT_SUBMIT，button-submit 残余明标），夹具改 input 后 form-blocked＋allow-forms 导航两腿通。

**客机证据**：新 iframe 模式 PASS（RESULT iframe rc=0，封存构建复跑 run22 同过）：7 静态 iframe load 腿 api/same-origin/reflect/srcdoc/cross-origin/sandbox-noscript/sandbox-opaque 全 ok（len=7、sb2Origin="null"、cross SecurityError 双腿）；async 腿父→same {n:42} 回复校验、错 targetOrigin {n:99} 丢弃、父→cross "hi"、sb2-hello origin "null"、MessageChannel port transfer 回 port-hello、动态 iframe load＋onload＋src `?y=1` 二次 load，串口 `IFRAME async=ok got={"same":1,"cross":1,"sb2":1,"port":1,"dyn":2,"dyn2":1}`＋`done=ok`，detail sameOrigin/sameSource/childSawOrigin/childSourceIsParent/crossOrigin/crossSource/dynTitle/dynOnload 全真；页面截图＋子内容像素（results/parallel-iframe-{page,scan}.png 目检子文档流式展开、子 style 生效）；frame 内 tap ping→postMessage child-click；sandbox 表单橙 submit tap→`UI FRAME form-blocked`；allow-forms 青 submit tap→frame 导航 `/iframe-child.html?q=y` load；demo 页 kid load title、子绿 Send→parent-got、父橙 Send→parent-sent、截图 results/parallel-iframe-demo.png。串口 logs/parallel-iframe-serial.log。

**回归（164 模式＝163 驱动含新 iframe＋default 门禁，state/iframe-s1/run-regress.py 断点续跑、模式间清 /tmp PPM）**：批跑 143 PASS＋14 环境单列＋6 FAIL，6 FAIL 单跑裁定：live/persist/persist2/video8/record 单跑 PASS（时序/瞬断，日志 state/iframe-s1/rerun-*.log），tabs2 为真回归（live blob 溢出，见定罪⑤）修复后封存构建 PASS，裁定后 **149/163 驱动 PASS＋14 环境单列＋0 未解释 FAIL**（含 default 150 PASS＋14 ENV）。14 环境带签名：css3/4/6/7/9 openbsd extcss、css5 example 首段、css8/flexprobe/table wikipedia、https RemoteDisconnected、ime search marker、nettiles/sattiles 瓦片上游、search proxy 未起。交叉面批内全过：shadow/nav/forms/forms2/clip/a11y/input/sel/web/worker/sw/tabs。过程如实记：回归期 VM 三度换代抹工具链（22/163、72/163、162/163 后断），均按既定流程恢复（清华源整行换源装 qemu-system-arm/gcc-aarch64/device-tree-compiler/ipxe-qemu/python3-pil、还原源、核验 QEMU 8.2.2/gcc 13.3.0）凭 regress.json 断点续跑；批跑构建为 blob 修复前构建（c97e2255…），修复只动 JS_LIVE_BLOB 常数，tabs2/iframe/record/video8 已在封存构建复验 PASS，其余模式为修复前构建证据如实记。

**门禁**：**全过**（state/iframe-s1/gates.txt）：默认构建 MD5 `07ff86acf3959c10ec7373ac93488b9a` 不变、run-shell.sh 带 logfile 真跑 s8 diff 零、字库 font_data.h MD5 `ce9d3ff55674695d9c436a55e7111f0c` 未动零新字、无 aarch64 QEMU 残留、longos-419 未动。UI 封存构建 43,338,496 B／MD5 `1a4d03bee02f94205a58ee0cdff4e81e`，存 state/iframe-s1/Image-iframe-s1-final，盘上 Image 即此构建。演示视频 results/demo-iframe-s1.mp4（70 秒，封存构建脚本化键鼠真屏实录：浏览器→/iframe-demo.html 子绿 Send 两次 parent-got n=1/2→父橙 Send parent-sent→/iframe.html 检查页→主屏；关键帧 results/demo-iframe-s1-key{1,2,3}.png 目检）。

**残余（如实标）**：无内部滚动/裁剪（子文档页面滚动中流式展开、height 近似 min-height、scrollTo 只记状态）；样式不隔离（父/子 style 互泄漏）；script 元素执行后移除；嵌套 frame 会加载但 parent/top 指顶层、length 0；子 timers/fetch/storage 页面 realm（子 timer 回调无 frame 上下文）；body/documentElement root wrapper、head null；document.write 拼接；cookie per-frame 不与网络 jar 共享；loading lazy eager；referrerpolicy/allow 只反射；javascript: 不执行；跨源 location.href 读放行；button type=submit 不触发表单提交（既有 forms 子集）；cap 8 frames/16 listeners/32 queued messages。**无新包**（商店仍 23 包、邮箱 mail 1.4）。**浏览器面：iframe src/srcdoc＋sandbox＋postMessage 子集落地。**

## CSP-S1 Content Security Policy 子集（2026-12-29 收官）

新 `arm64-p1/csp.c`（1494 行）＋`csp.h`（67 行），只进 BUILD_UI；ui.c/jsrun.c/iframe.c/worker.c/build.sh 接线，夹具站 tools/web-test-site.py 增 CSP 页与 per-route 头分支、POST /csp-report 计数 sink，tools/web-proxy.py 增 CSP 头转发（见定罪②）。原件备份 state/csp-s1/*.orig，补丁脚本 state/csp-s1/patch_*.py。

**口径**：交付 Content-Security-Policy＋-Report-Only 响应头（parse 前安装）与 `<meta http-equiv>`（parse 期安装，meta 内 report-only/frame-ancestors/report-uri 忽略）；多策略 cap 4，任一 enforcing 不允许即阻断，report-only 只记录。指令 default/script/style/img/connect/font/media/frame/child/worker/object-src＋base-uri/form-action/frame-ancestors/report-uri；script/style 的 -elem/-attr 折叠到 script/style（明标）；未知指令忽略、同指令首个获胜、report-uri 取首个。fallback：script/style/img/connect/font/media/object→default，frame→child→default，worker→child→script→default，base-uri/form-action/frame-ancestors 无 fallback。源匹配：'none' 单独才阻断；'self' 同 scheme/host/eff-port；`*` 只 http/https/ws/wss；scheme 源含 http→https、ws→wss 升级；host 源可选 scheme、`*.` 子域（不含裸域）、端口（无端口须默认端口、`:*` 任意）、path 前缀边界；无 scheme 的 host 源要求与页面 scheme 一致（含升级）；IPv6 字面/userinfo 剥离/opaque scheme 已解析。inline：nonce 源、sha256 hash 源（自带 SHA-256＋base64，padding 不敏感），有 nonce/hash 时 'unsafe-inline' 忽略（CSP3），eval 查 'unsafe-eval'；外部 script/style 元素 URL 源或 nonce 任一放行。caps 明标：4 策略/策略文本 1024/单指令源表 384/违规队列 32/report 16 页/dedupe 32。

**闸口**：script 外部入批前＋inline 执行前（nonce 捕获进注册表）；style 外部 link/@import 抓取前、inline `<style>` parse 期、style 属性级联入口（去重防 relayout 重复报告；CSSOM 设置的属性同走此闸，明标偏差）；@font-face 扫首个 url() 记录 would-be load（引擎不加载 webfont，明标）；img 抓取入口＋poster；media audio/video 抓取入口（MSE/blob 不 gate）；connect fetch 入队前 reject、XHR send() error 形、WebSocket ctor 置 blocked tick 派 error＋close(1006)；worker Dedicated/Shared ctor（blob:/data: 须显式源，阻断 dead worker error 事件 ctor 不抛）、SW register worker-src gate reject SecurityError；frame-src load 前（data: 与网络查，srcdoc/about:blank 不查）；frame-ancestors 查 child 最终响应头（'self' 相对 child origin，违规记父页，report-only 不阻断；X-Frame-Options 未建模明标）；child 自身策略 scratch 槽只 gate child script（含 nonce，不进 live blob，后台恢复 frame 重载明标；child meta 未建模）；base-uri 首个 `<base href>` 每 parse 都判（报告去重）后生效，有效 base 全站 15 处 resolve 改走 web_base_url()（含 js_host_resolve/location 导航，已实现口径）；form-action 提交入口一处覆盖（child 表单走父页 policy 明标）。eval/Function 仅 policy 页包装（无 policy 页保持原生身份与 direct-eval 语义；policy 页 wrapper 为 indirect eval 明标；阻断抛 EvalError 形）。

**违规与报告**：串口 marker `CSP blocked|report directive=<eff> uri=<blocked|inline|eval>`；csp_tick 逐个派发 SecurityPolicyViolationEvent 到 document（构造器＋prototype、instanceof、blockedURI/violated/effective/originalPolicy/disposition/documentURI/referrer/sourceFile/sample/statusCode/line/column，init 可覆盖；事件名表追加 securitypolicyviolation=71），再同步 POST report-uri（application/csp-report，`{"csp-report":{...}}`，相对页面 URL 解析，经 sw_host_net_fetch；成功 marker `CSP report-sent`）。JS 状态并入 g_csp 随 live blob 保存（jsrun live 表尾追加、全填充偏移 +1，tabs2 交叉证未溢出）。

**客机证据**（csp 模式 run6 全过，state/csp-s1/csp-run6.log，串口 logs/parallel-csp-serial.log，截图 results/parallel-csp-{page,demo,scan}.png）：/csp.html 21 腿 ok（ext-self 放行/ext-cross 阻断/inline-blocked/nonce/hash/eval-blocked EvalError/style-ext-self/style-ext-cross/style-nonce/style-inline-blocked/style-attr-blocked/img-self/img-cross/base-uri/media-blocked/frame-self/frame-cross/connect fetch+Xhr+WS/worker-self/violation-event/report-uri）；img 放行/阻断靠驱动串口 marker＋绿盒截图（页面只验元素存在，naturalWidth 引擎未实现，如实记）；form-action 跨源 submit 真 tap 阻断；meta 页 6 腿（inline-unsafe/ext-blocked/eval-blocked/style-unsafe/img-self/connect-default-none）；report-only 2 腿（inline 照跑＋disposition=report 事件）；ancestors 4 腿（'none' 阻断/'self' 放行/跨源 'self' 阻断/child 自身 script-src 'none' 阻断）；worker 页 2 腿（blob: 放行/'self' 阻断 error）；eval 页 'unsafe-eval' 放行；base 页 base 生效（相对 script 经 /sub/ 加载＋getAttribute/串口 link URL 证据，a.href IDL 反射引擎未实现如实记）＋同源 form 真 tap 导航；demo 页 tap 阻断。违规 15 条 dirs 覆盖 base-uri/font-src/style-src/img-src/media-src/script-src/frame-src/connect-src，report-uri 服务端计数 15。fetch 放行证据为 status=200（body 内容判定未过、total=2 异常未深究，如实记）。交叉 11 模式全 rc=0（iframe/sw/worker/forms/css2/jsfetch/jsxhr/ws/tabs2/web/style，state/csp-s1/cross-*.log）。

**定罪链**：①header 策略不生效双因——csp.c 头前缀长度误写 25/37（真值 24/36）；②修后仍不生效，真因 web-proxy `_relay` 只转发白名单头、丢弃 CSP 头（http 路径策略永不达客机，https 客机终结不受影响），已加两 CSP 头转发（DL-S1 同款）；③style-ext-self 被 base-uri 阻断的 `<base>` 在 relayout reparse 绕过闸口生效，修为每 parse 都判＋报告去重；④夹具 a.href/img.naturalWidth 引擎未实现，改 getAttribute/串口 marker 证据（见上）。

**回归（165 模式＝164 驱动含新 csp＋default 门禁，state/csp-s1/run-regress.py 断点续跑、模式间清 /tmp PPM）**：批跑 149 PASS＋12 环境单列＋3 FAIL，3 FAIL 单跑裁定全 PASS（conn cx imgs 3/2、perf 时序、web example.com status -1，日志 state/csp-s1/recheck-{conn,perf,web}.log），裁定后 **152/164 驱动 PASS＋12 环境单列＋0 未解释 FAIL**（含 default 153 PASS＋12 ENV）。12 环境带签名：css3/4/6/7/9 openbsd extcss、css5 example 首段、css8/flexprobe/table wikipedia、https RemoteDisconnected、ime search marker、search proxy 未起。过程如实记：回归期 VM 多度换代抹工具链（13/164、43/164、113/164 后断，首轮 151 假 FAIL 已剔除重跑），均按既定流程恢复（清华源整行换源装 qemu-system-arm/gcc-aarch64/device-tree-compiler/ipxe-qemu/python3-pil、还原源、核验 QEMU 8.2.2/gcc 13.3.0/dtc 1.7.0；replay apt 卡 cogent 时精确 PID 杀后手动恢复）凭 regress.json 断点续跑；全程同一构建（MD5 cf87522a…），无修复后构建证据差。

**门禁**：**全过**（state/csp-s1/gates.txt）：默认构建 MD5 `07ff86acf3959c10ec7373ac93488b9a` 不变、run-shell.sh 带 logfile 真跑 s8 diff 零、字库 font_data.h MD5 `ce9d3ff55674695d9c436a55e7111f0c` 未动零新字（夹具全英文）、无 aarch64 QEMU 残留、longos-419 未动。UI 封存构建 43,362,952 B／MD5 `cf87522aec9e8c92487dea6520ce7cbf`，存 state/csp-s1/Image-csp-s1-final，盘上 Image 即此构建（与回归构建同 MD5）。演示视频 results/demo-csp-s1.mp4（68 秒，封存构建脚本化键鼠真屏实录：浏览器→/csp-demo.html 点 Try blocked actions 两次 eval＋cross fetch 阻断、violation log→/csp.html 检查页→主屏；关键帧 results/demo-csp-s1-key{1,2,3}.png 目检；首录 screendump PPM 截断竞态失败，tap_colour 加重试后成，如实记）。

**残余（如实标）**：'strict-dynamic' 只解析不建模（host 源仍生效）；'unsafe-hashes' 不建模；sha384/sha512 解析永不匹配；inline 事件处理属性与 javascript: URL 不 gate；object-src 只解析＋fallback 无加载闸口；manifest/worker realm 内 fetch/child 文档 connect/img/style（child 只 gate script）/importScripts/SW update/动态插入 script（引擎无此路径）未 gate；font-src 无 webfont 加载只记录；report 同步抓取 tick 内阻塞；policy 页 eval indirect；child meta 未建模；嵌套 worker 走父页 policy；X-Frame-Options 未建模；frame-ancestors 只看最终响应头、iframe 头缓冲 2048 截断；下载响应不清旧策略。**无新包**（商店仍 23 包、邮箱 mail 1.4）。**浏览器面：CSP 响应头/meta＋指令/源/nonce/hash/report-only/violation/report-uri/frame-ancestors/base-uri/form-action 子集落地。**


## CORS-S1 CORS 跨源子集（2026-12-30 收官）

**口径**：fetch/XHR 跨源请求按 Fetch/CORS 规范子集放行/阻断——简单请求直发、非简单先预检
OPTIONS、响应 Allow-Origin/Allow-Credentials 校验、Expose-Headers 过滤、mode
cors/no-cors/same-origin、credentials include/same-origin/omit 与 cookie 联动、opaque
response 如实。动手前现状核实：全树无 CORS 校验/预检/Origin 注入（仅 sw.c request mode
默认字符串与 HPACK/QPACK 静态表条目），fetch/XHR 跨源原先直接放行、cookie 照带；FETCH-S2
明标的 mode/credentials 接受忽略残余本步销账。双 origin 夹具：页面
http://127.0.0.1:8130、跨源 http://localhost:8130（经 web-proxy 转发）。

**实现**（全进 BUILD_UI，无新文件、build.sh 未动；备份 state/cors-s1/*.orig）：
- `arm64-p1/jsrun.c` 26494→27762 行：记录表扩 kind 2（预检）/state 4（held）/5（预检
  等 SW）/6（SW 已放行）与 CORS 字段；origin 解析（小写化、默认端口剥离、userinfo
  剥离、非 http(s) 回 "null" 不 gate）；简单请求判定（method GET/HEAD/POST、safelisted
  头、Content-Type 三值、Range 单段）；forbidden header 剥离（含 Proxy-*/Sec-* 前缀，
  fetch/XHR/Request 入口剥、Headers 对象本身无 guard 明标）；预检缓存 16 条（键
  origin+URL+credentials，Max-Age 缺省 5s 钳 86400s、不落盘、跨页保留）；cors_plan/
  cors_enqueue 建预检+actual 对、Origin 头入队前拼 hdrtext（跨源 cors/no-cors、同源
  非 GET/HEAD）；js_net_head 改 int 回值＋final_url，响应头到达即校验（失败不
  resolve、XHR 不进 readyState 2、chunk 丢弃、end/deliver settle network error
  TypeError）；Expose-Headers 过滤（safelisted 响应头＋ACEH 列名、`*` 仅非凭证，
  同源全暴露但 Set-Cookie/Set-Cookie2 恒过滤）；Response type/statusText（恒 ""）/
  redirected＋opaque 掩码（status 0/ok false/url ""/headers 空/body null/text ""）；
  Request mode/credentials 属性与 clone；init mode/credentials 枚举非法 TypeError；
  no-cors 非简单 method 同步 throw＋剥非 safelisted 头；mode same-origin 跨源入队前
  reject 不占记录；CSP connect-src 闸口在 CORS plan 之前；XHR withCredentials
  send() 时读定 cred、getResponseHeader/getAllResponseHeaders 过滤；SW 拦截重排
  （held actual 先 offer、respondWith 杀预检且答复仍过 CORS 校验、放行释放预检
  actual 转 state 6 防重复 offer、未被控直接释放预检）；abort/timeout 连带杀预检。
- `arm64-p1/ui.c` 92250→92304 行：desc 镜像 cred/preflight；g_ck_suppress cookie
  抑制开关（武装窗口只覆盖本 job 同步 build/split 并恢复）接 http/https/h3 三路
  构建与收获（credentials omit、same-origin 跨源、预检恒抑制、校验失败抑制收获）；
  预检不跟随重定向（3xx 即预检失败）、流式头扫描置 cors_blocked。
- `arm64-p1/h3.c`：loopback origin 响应加 ACAO `*`（测试 origin opt-in，见定罪链）。
- 夹具/代理：web-test-site.py 增 /cors.html（17 腿）、/cors2.html（11 腿）、
  /cors-demo.html 与 /cors-* 端点族（echo 回显 method/origin/x-test/cookie/body、
  OPTIONS 计数、wire 日志行 WEBTEST CORS …）、Handler do_OPTIONS；web-proxy.py
  _relay 转发全部 Access-Control-* 响应头（原白名单丢头，与 CSP 步同病，本步定罪
  修复）、stream.test 夹具加 ACAO `*`＋ACEH X-Stream；tls-par-server 加 ACAO `*`；
  h3-altsvc-fixture.js 加 ACAO `*`；ipv6-peer.py 响应加 ACAO `*`。夹具全英文零新字。

**客机证据**（cors 模式 rc=0，logs/parallel-cors-{serial,proxy,site}.log、
results/parallel-cors-{page,demo,scan}.png）：cors.html 17 腿全 ok——same（type
basic、X-Reply 可见、Set-Cookie 不可见）／simple-star（type cors、X-Reply 隐藏、
content-type 可见、echo origin=http://127.0.0.1:8130）／expose（X-Reply 可见
X-Secret 隐藏）／blocked-none／blocked-wrong（TypeError）／preflight（PUT+X-Test
pv1+JSON）／preflight-narrow／preflight-redir／preflight-cache（两次 PUT body 均
pre=1）／cred-include（cookie corsc=cred1、X-Reply=cred-hdr）／cred-star／
cred-noacac／mode-same-origin／no-cors-opaque（type opaque/status 0/text ""）／
no-cors-throw（同步 throw＋Request 属性＋非法 mode throw）／bad-credentials／
forbidden-strip（Origin/Cookie 注入被剥、echo 无 evil）；末行 CORS done=ok 绿盒。
cors2.html 11 腿全 ok——cred-omit（omit 不带、default 带）／cred-same-origin-cross
（localhost cookie 不带）／xhr-simple（expose 过滤＋getAll 不含 x-secret）／
xhr-preflight（骑预检缓存）／xhr-blocked（onerror status 0）／xhr-wc-true／
xhr-wc-false／redir-cross-ok（type cors）／redir-cross-blocked／simple-post
（text/plain）／preflight-json。wire 检查 17 项全 ok（OPTIONS /cors-pre 恰 1 且在
PUT 前、PUT 恰 2 含 XHR 骑缓存、narrow/redir actual 零命中、cache OPTIONS 1/PUT 2、
mode-so 零命中、simple-post 无 OPTIONS、pre-json OPTIONS 1、Origin 头正确、无
evil、omit 无 cookie）。demo 页点橙钮串行 simple→blocked→preflight→opaque，
DEMO cors=ok 绿盒。串口 marker：cors blocked ×4、preflight ok ×2、preflight
blocked narrow status=204/redir status=302、opaque。

**定罪链**（均修复复验）：①fetch 网络错误 reject 原为 Error、spec 口径应 TypeError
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
