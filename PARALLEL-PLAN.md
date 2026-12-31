# Alex Phone OS — 并行软件线计划（P4 界面 / P6 应用与商店 提前量）

立项：2026-11-30 23:42 用户拍板。背景：真机线卡在 P1 点亮定案（P0B4 探针待验、GENI 串口件在途），
等串口件期间不空转，把 P4/P6 中**不依赖真机**的部分提前到 QEMU virt 平台做完验完；
真机点亮后只需替换显示/触控/网络后端并做真机验收。

## 纪律
- 一步一收官：每步只做一小块，验收三件套齐了才算完——**串口标记行 + results/ 截图 + 回归 diff**。
- 回归门禁（每步必跑）：默认构建复跑 `run-shell.sh` 与 `logs/s8-full-serial.log` **diff 零差异**；
  UI 构建走 `BUILD_UI=1`，不得影响默认/gauguin 构建产物。
- 证据命名：并行线串口日志与截图统一带步骤前缀（如 `parallel-p4s1-*`）放 `logs/`、`results/`。
- 真机线优先：串口件到货 / P0B4 可验时，并行线让路，先收真机线。
- ~/workspace/longos-419/ 桌面基准只读，不动。

## P4 界面线（依赖顺序）
- **S1 应用模型骨架（本轮）**：ui.c 时钟单应用硬编码泛化为应用注册表——主屏 8 个图标
  （电话/短信/浏览器/相机/设置/时钟/文件/商店）各自打开自己的应用页；时钟保留实时页，
  其余为占位页（标题栏＋应用名＋占位内容＋返回）。串口标记泛化为 `UI OPEN app=<id>` /
  `UI BACK state=home`。验收：ui-drive 逐个点开 8 应用逐个截图、逐个返回；回归 diff 零。
- **S1.5 现代化地基（2026-11-30 用户看 S1 截图后追加，先于 S2 完成）**：画布 720×1280 →
  **1080×2400**（gauguin 面板原生分辨率，顺带对齐真机后端）；去像素风——gen-font.py 改为
  构建期生成 4-bit 灰度覆盖率字形（18×36 ASCII / 36×36 CJK），draw_glyph 双线性采样＋
  alpha 混合；绘图原语（圆/环/线/圆角矩形）改解析覆盖率抗锯齿（blend_px 单漏斗）；图标
  16×16 art 改双线性放大；布局按新画布重排（圆角/留白/柔和配色，现代化扁平风）。
  验收：主屏＋时钟页＋占位页新分辨率截图（parallel-p4s15-*）、ui-drive all 全环 PASS、
  回归 diff 零。**S2 起全部步骤基于此地基**（布局/字号/坐标以 1080×2400 为准）。
- **S2 设置页成形**：设置占位页换成真列表页（显示/声音/网络/存储/关于本机——字形已在
  font_data.h 内备齐），行可点入二级占位页；其余应用仍占位。验收：串口 `UI OPEN page=<id>`＋截图。
- **S3 手势导航**：底部上滑回主屏、应用页左缘右滑返回（virtio-input 拖动序列注入验证）。
  验收：ui-drive 手势序列＋串口 `UI GESTURE home/back`＋截图。
- **S4 锁屏**：锁屏页（大时钟＋日期）＋上滑解锁＋超时自动锁。验收：串口 `UI LOCK` /
  `UI UNLOCK`＋截图。
- **S5 全屏应用模型收尾**：应用切换动画占位（淡入）、最近任务列表占位页，为 P5 系统服务
  接入留接口（通知下拉占位）。验收：全环 ui-drive＋截图组。

## P6 应用/商店线（依赖 P4-S1 注册表）
- **S1 包格式对齐**：.apkg 手机版清单格式定版（复用桌面开发者平台 v1 的打包/签名口径，
  清单加 phone 目标字段）；宿主侧打包一个示例应用并验签通过即验收（纸面＋宿主工具步，
  不进内核）。
- **S2 商店页接注册表**：商店应用页列出「可安装应用」目录（先内核内嵌），点安装 →
  图标注册进主屏网格空位。验收：串口 `UI INSTALL app=<id>`＋安装前后截图。
- **S3 安装管线**：.apkg 经 virtio-blk 盘镜像送入客机，内核侧解析清单＋验签＋注册；
  持久化依赖 P1 后半的 virtio-blk 根盘项（未就绪前先内存注册并在 CHECKPOINT 注明）。
  验收：串口验签/安装标记＋截图。
- **S4 商店后端**：应用目录与包托管到备用机公网端点（沿用 OTA 托管口径），QEMU 侧经
  virtio-net 拉清单选装。依赖网络栈移植件，排最后，可跨阶段。**后端已落地（备用机
  :8124）；QEMU 侧拉清单选装已由 NET-S1 收官（见下），残余为真机通路。**

## NET 网络线
- **NET-S1 客机网络栈（2026-12-01 收官）**：自研 virtio-net 驱动（复用 mmio legacy
  vq 基础设施）＋最小栈（ARP/IPv4/ICMP/UDP/DHCP/DNS/TCP 客户端单连接/HTTP/1.0），
  商店「联网刷新」拉 INDEX、点行经 HTTP 下载 .apkg 走既有 pkg_verify 安装；
  ui-drive net 模式 PASS、十七模式回归全绿、默认门禁不变。「客机联网拉包」QEMU
  口径销账。残余挂账：DNS 在本沙箱被宿主 UDP 封锁未验通（环境项）【已由 DNS-S2 销账，见文末 DNS-S2 条】、TCP 仅客户端
  单连接（已由 TCP-S2 销账，见下条）、无 IPv6（TLS 已由 TLS-S1/S2/S3 落地于浏览器：端到端 1.3＋1.2、测试 CA＋
  公共根束双锚、真站点 example.com 已通（1.3 协商），见 WEB 浏览器线）、真机网卡驱动与备用机真后端直连归真机线。细节见
  CHECKPOINT.md NET-S1 节。
- **TCP-S2 多连接并行取图（2026-12-02 收官）**：TCP 客户端单例改 **4 槽连接表**
  （`TC[4]`＋当前槽下标；`tcp_input` 按三元组分发、本地端口扫描避撞、每槽独立
  状态机/重传计时），旧消费者恒驱动槽 0、行为逐字不变。浏览器 http 取图改
  **并行引擎**（至多 4 并发、完成即解码、重定向回队列 ≤3 跳、结果记录制使
  `UI WEB img` 标记仍按注册序打印）；https 图仍串行（TLS 一次一会话，
  **已由 TLS-S4 销账，见下 TLS-S4 条**）。
  ui-drive 新 par 模式 PASS：8 图页每图宿主延迟 300ms，取图窗口串行基线
  2.53s → 并行 **0.71s（28%）**、串口实证 `maxconn=4`、像素/正文全等；libpng
  外站页 8 图全解码 fetch 980ms。WEB_MAXIMG 6→8。30 模式有效全 PASS、门禁
  不变、字库未动。残余：并发上限 4、https 图串行（**已由 TLS-S4 销账**）、无 IPv6（不变）、DNS 单发
  查询不变。细节见 CHECKPOINT.md TCP-S2 节。
- **NET-S2 地图联网实时拉块（2026-12-01 收官）**：标准层内嵌未命中时经 NET-S1
  栈实时取块进同一 LRU。取舍＝**代理转码**（tools/tile-proxy.py :8125 用与
  pack-tiles 相同的 pack_tile() 把 FOSSGIS PNG 转引擎记录；客机无 PNG 解码，
  直连解析继续挂账、不冒充）。ui-drive nettiles 模式 PASS：北京 z6–z13 逐级
  窗口全满、中心块像素 35/35 对拍、代理日志 361 请求为旁证；回无锡内嵌矩形
  零再请求。途中修真 bug：长拉块 draw 后自动锁屏抢先触发，已改为取块 draw
  刷新空闲计时。map 包升 3.1 已发布（sha256 bdb10f0e…）。十八模式＋nettiles
  全 PASS、门禁不变。残余：客机直连 DNS/PNG 未做、实时路径待备用机 KVM
  复验、卫星层仍内嵌。细节见 CHECKPOINT.md NET-S2 节。
- **MAP-S4 地图直连图块（2026-12-01 收官，NET-S2 的销账步）**：退掉代理
  转码拐杖——覆盖外图块改经通用 web 代理（:8126，仅解析名＋TLS 终结）
  直取 FOSSGIS **原始 PNG**，客机用 WEB-S2 的自研 pngdec 解码进同一 LRU；
  tile-proxy 停用、无回退。失败口径：水域色＋`UI MAP pngfail` 标记、同块
  20 秒节流、连败 3 次整路冷却 30 秒（取代闩死）。ui-drive nettiles 按新
  口径 PASS：北京 z6–z13 逐级全满、361 个原始 PNG 请求（代理日志字节数
  与客机串口 `UI MAP png` 标记三方对齐）、中心块与同一份 pngdec 宿主构建
  像素 35/35 对拍、回无锡零请求；批内曾因上游重渲染竞态（参考图与客机
  字节不同长）FAIL 一次，驱动改为按客机字节数钉死参考图后单跑复核 PASS。
  map 升 3.2 已发布（sha256 edbc96e6…）。26 模式有效全 PASS（live 本轮
  PASS，Open-Meteo 503 挂账销账）、门禁不变。残余：卫星层联网未做、
  客机直连 DNS 与 KVM 复验待环境。细节见 CHECKPOINT.md MAP-S4 节。

- **MAP-S5 地图卫星层联网（2026-12-02 收官，MAP-S4 残余销账步）**：卫星层
  覆盖外图块同路联网——经通用 web 代理直取 Esri World Imagery **原始
  JPEG**（路径序 z/y/x），客机用 JPEG-S1 的自研 jpegdec 解码进同一 LRU
  （键含图层）；失败口径沿用 MAP-S4（jpgfail＋节流＋冷却、不假图），联网
  无果才回退内嵌标准块。图块缓存 64→128 槽使双层窗口同时驻留、切层零
  重取。ui-drive 新 sattiles 模式 PASS：无锡家卫星内嵌矩形内零请求、北京
  z13 卫星窗口 50 块全联网取回（串口 jpg 集合与代理 Esri 日志逐块相等）、
  中心块与同一份 jpegdec 宿主构建像素 35/35 对拍、图层往返双向零新请求。
  map 升 3.3 已发布（sha256 051e960d…，INDEX 仍 23 包）。34 模式有效全
  PASS、门禁不变。标注层（Reference_Labels）实测可达但砍掉：需 alpha
  合成通路＋第二缓存，独立工程另立项。细节见 CHECKPOINT.md MAP-S5 节。

- **IME-S1 拼音输入法（2026-12-03 收官，键盘通道纯 ASCII 残余销账步）**：客机
  自研全拼引擎——分发层拦截（ime_feed 先行、未消费走原链），只在文本上下
  文激活（notes/totp/todo/contacts/sheet/vault/web 三编辑态/mail 写信；
  health 纯数字与游戏排除）；Ctrl+Space 或候选栏 chip 切中/英，英文态与
  旧通道逐字节一致。候选栏底部浮层：组合串＋每页 6 候选，数字/点按/空格
  （首候选）选字、-/= 翻页、贪心最长匹配（整串查词→逐短前缀查音节，提
  交消耗前缀余串续组），无候选组合 raw 提交不假造；退格按整 UTF-8 字删
  除推广到全部字段。词库 tools/gen-ime-dict.py 生成（读音 pypinyin 首选
  读音、词频 jieba 公版语料）：1,324 字/346 音节/600 双字词，字频
  top-1000 覆盖 1000/1000；天气/地图/你好不在 600 词内、逐字组词（如实
  记）。字库两段末尾追加 388+1 字（961→1350、旧表全表前缀对拍）。ui-drive
  新 ime 模式两启 PASS：记事本 tianqi 组「天气」存盘逐字节 exact、搜索框
  ditu 组「地图」真搜 Bing（url 含 %E5%9C%B0%E5%9B%BE）、表单 q 拼音填
  充 GET 提交、写信主题 nihao 组词真发送（outbox RFC 2047 解码 exact）。
  35 模式有效全 PASS、门禁不变。残余：仅全拼、无整句联想、无用户词、
  多音字只收首选【词频学习与选词联想已由 IME-S2 销账（2026-12-07），
  见下 IME-S2 条】。细节见 CHECKPOINT.md IME-S1 节。

- **SAVEIMG-S1 浏览器存图→相册（2026-12-03 收官，浏览器/相册打通步）**：
  浏览器点图→底部选择条「存图」→原格式字节（PNG/JPEG/GIF）落 persist
  盘尾独立 IMG 区（≥64MiB 盘切 16MiB，APIMG001 魔数头；KV 单值 8KiB
  装不下图字节，故 KV 新键 "imgs" 只存 48B/条索引），先写字节后提交
  索引；相册内嵌 6 张之后接已存图区，三解码器看大图、红色删除钮真删
  （索引即刻删、字节下次保存压实回收）。上限明标：单图 ≤128KiB、
  最多 12 张，超限/满额/无区全明示拒绝不假存。ui-drive 新 saveimg 模
  式两度 PASS：存 PNG＋JPEG 重启都在、大图四象限像素对拍全中、删一
  张重启不复活、168KiB 图 toobig 被拒、宿主直解盘字节逐字节全等。
  36 模式 34 有效 PASS＋sattiles/search 环境单列（出口节奏/地理分流，
  各自验收 PASS 在案）。残余：GIF 只显首帧、小盘无图区、无重命名。
  细节见 CHECKPOINT.md SAVEIMG-S1 节。

- **JS-S1 引擎接线（2026-12-03 收官，浏览器开始跑脚本步）**：
  QuickJS 按 JS-S0 定案接进 BUILD_UI 浏览器（仅 JS 簇去
  -mgeneral-regs-only、默认构建门禁不变）：收 `<script>`
  内联＋src 外链（先取齐再按文档序 eval）；全局只给 console
  （串口＋页内琥珀色 console 区）、setTimeout/setInterval
  （主循环 tick 泵）、location.href 读写、document.title
  读。运行时定版 16MiB 内存／512KiB 栈／墙钟中断预算
  （eval 10s、回调 3s）＋1MiB 专用栈跳板＋ui_main 置
  FPEN＋eval 前源文拷入 JS 竞技场补 NUL。新 js 模式全腿
  过：console 逐行全等（含 0.1+0.2 浮点格式化）、**fib(25)
  客机 140–175 ms（TCG）**、定时器 400/2000 间隔 1.61s、
  location 相对跳转落地、while(1) 被中断后页面与浏览器
  照常、外链 404 不阻塞、example.com 自带 DOM 脚本报错
  进 console 区而文档无损。37 模式 **37 PASS**（批内经
  VM 换代＋出口 CA 第九度轮换、断点续跑＋刷新根束收官）；
  门禁不变；字库未动；UI 构建 39,169,064 B／MD5
  8586b612…。**无新包**（商店仍 23 包）。残余：**无 DOM
  操作（归 JS-S2）**、无 fetch/XHR、时区恒 UTC、定时器
  仅浏览器打开时走、每页脚本 ≤8 个／源文池 128KiB。
  首跑三真 bug 已修并记档（跳板 x0/x1 参数错位、Date.now
  组合时钟倒退、直读网页池 eval 偶发误解析→改引擎自有
  缓冲，机理挂账）。细节见 CHECKPOINT.md JS-S1 节。

- **JS-S2 最小 DOM（2026-12-03 收官，脚本能摸到页面）**：
  解析期并行建保留节点树（≤2048 节点、标签/属性/父子全
  留），脚本突变后序列化整页重排、节点下标不失效。绑定
  子集：getElementById、querySelector(All)（仅 #id/.class/
  标签）、textContent、innerHTML、get/set/removeAttribute、
  id/className/title、表单 value＋checked、style 三项
  （display/color/backgroundColor）、addEventListener
  （仅 click、带冒泡）、createElement、appendChild、
  parentElement、children、document.body/documentElement。
  新 jsdom 模式两轮全腿 PASS：九条 console 断言逐字全等、
  改文本重排新旧对拍、注入段落链接点穿、计数器连点
  1→2、改背景像素恰 #22c55e、脚本填值 POST body 逐字节
  全等、新节点进 dump。38 模式 **37 PASS＋search 环境
  单列**（Bing 出口 tarpit/地理分流，客机侧历次无误、
  历史 PASS 在案）；批内 live/https/ime 经单跑复核 PASS
  （根束随出口 CA 第十/十一度轮换两度刷新、途中 VM 换
  代一次已恢复）。门禁不变；字库未动；UI 构建
  39,203,304 B／MD5 e2c00672…。**无新包**（商店仍 23
  包）。残余：removeChild/insertAdjacentHTML/classList/
  dataset/navigator 等缺席不冒充（example.com 的 /s.js
  仍因此跑不完、报错如实进 console 区）；get/setAttribute、
  checked、.class 选择器、元素级 querySelector、冒泡等
  已实现但夹具未逐项验、待后续步补验；选择器无组合子；
  重排为整页级。细节见 CHECKPOINT.md JS-S2 节。

- **JS-S3 脚本网络 fetch/XHR（2026-12-03 收官，动态页闭环）**：
  fetch 子集（Promise/.then 链、Response 的 text()/json()/
  status/ok、相对 URL 按页基址、init 只认 method/body）＋
  XMLHttpRequest 子集（open/send/onload/onerror/
  onreadystatechange、readyState/status/responseText，
  GET＋POST），共用 UI 侧 JSF 异步引擎：主循环 tick 推进、
  http 非阻塞增量引擎＋https 串行独占、**并发上限 2**、
  Cookie 收发与页面加载同路径、完成经脚本突发结算并整页
  重排（不阻塞 eval、不在中断上下文跑 JS）。新 jsnet 模式
  五腿全 PASS：fetch JSON 写 DOM 字段逐字、XHR 回填、
  双 POST 站点日志逐字对拍、404 resolve ok=false＋死端点
  reject 进 catch、慢请求在飞时计数器连点到 2 而后数据
  落地（截图 parallel-jsnet-page.png）。39 模式回归
  **36 PASS＋https 单跑复核 PASS＋ime/search 环境单列**
  （客机 bing.com tls err=cert 窗口、宿主经客机同路径验链
  全过，IME/搜索功能本身无误、历次验收在案）；中途 VM
  换代一次已按流程恢复。门禁不变；字库未动；UI 构建
  39,216,296 B／MD5 05677d9f…。**无新包**（商店仍 23 包）。
  残余：无流式 body、无 Headers/Request/FormData 类、
  无 abort、无跨页长连接/WebSocket、Response.url 非
  重定向后最终 URL、https 脚本请求串行独占、XHR 无进度
  事件。细节见 CHECKPOINT.md JS-S3 节。【Headers/FormData/
  AbortController 已由 FETCH-S1 销账（2026-12-06，见文末
  FETCH-S1 条目）；Request 类仍无。】

- **CSS-S2 盒模型与浮动（2026-12-03 收官，浏览器真盒模型排版）**：
  块级盒 margin/padding（简写 1–4 值）/border（真边框）/
  width/height（px 与 %、% 按包含块宽、content-box 口径
  明标）真生效；float left/right 对块与图片生效、正文按
  浮动 occupation 绕排、clear:both/left/right 真清浮；
  display:inline-block 最小支持（认 width/height、按行内
  块排）。布局新增包含块＋帧栈＋盒/浮动表，行记录带
  xoff/lw/yfix/hfix 与 ib 矩形；间距模型明标（16 基础＋
  前下链＋后上链、不做 margin 折叠）。新 css2 模式三页
  33 项断言全 PASS：嵌套盒 (30,126,948,214)/(57,152,894,
  70)、width:50% 内容宽 455＝包含块 910 之半、左浮绕排
  行宽 808＋clear 段首行落浮动底 250、右浮 (858,304)、
  双 inline-block 同行 0–190/190–350 撑行高 80、空
  height:90px 盒 (0,212,1008,102)，标记与像素双对拍
  （截图 parallel-css2-float.png）。40 模式回归 35 批内
  PASS＋https/ime/mail/persist2 单跑 PASS＋**search 环境
  单列**（Bing 出口两轮回无关英文结果集、客机管线完好）；
  本轮 VM 两度换代、出口 CA 两度轮换、根束两度刷新。
  门禁不变；字库未动；UI 构建 39,231,016 B／MD5
  9d660f93…。**无新包**（商店仍 23 包）。残余：无 margin
  折叠【2026-12-07 已由 MARGIN-S1 销账，见文末 MARGIN-S1
  条】、行内元素横向 margin/padding 不生效、表单控件行
  不参与盒偏移/绕排、dashed/dotted 画实线、auto margin
  按 0、无 position/弹性/网格。细节见 CHECKPOINT.md
  CSS-S2 节。

- **CSS-S3 外部样式表（2026-12-03 收官，真页样式主源接通）**：
  `<link rel=stylesheet>` 真取表（解析期登记、解析后取表
  再重排，link 在其文档位置入表，层叠按文档序＋CSS-S1
  特异度、内联最高；≤3 表/页、单表 ≤64KiB、池 192KiB，
  http/https 两路、重定向 ≤3 跳）。@media 子集：带类型
  all/screen 应用（条件不求值）、print 等跳过、纯条件
  查询整块跳过；@import 只计数不取。新 css3 模式三腿
  PASS：受控页 panel 盒 (40,130,928,86) 与规则手算对上、
  screen 改色命中/print 零像素；层叠三元素（style 胜先
  表、后表胜 style、内联胜 id）逐一像素验；真页
  openbsd.org＋真表 5,325 B 取回、#callout 的 #E00000
  生效（43,406 像素，含未闭合 `<p>` 继承观察项，见
  CHECKPOINT 注）。41 模式回归 36 批内 PASS＋sattiles/
  live 单跑 PASS＋https/search/ime 刷根束后 PASS（本步
  VM 再换代、出口 CA 第十二度轮换），最终 41/41。门禁
  不变；字库未动；UI 构建 39,233,192 B／MD5 afb62df3…。
  **无新包**（商店仍 23 包）。残余：@import 不取
  （**已由 IMPORT-S1 销账，2026-12-06，见文末
  IMPORT-S1 条**）、媒体条件不求值（纯条件查询跳过；
  其后 CSS-S8 已补真求值）、取表依赖重排可用、无
  @charset 处理。细节见 CHECKPOINT.md CSS-S3 节。

- **TABLE-S1 表格布局（2026-12-03 收官，浏览器认表格）**：
  table/thead/tbody/tr/td/th/caption 进 DOM＋网格布局
  （两遍制：影子扫描量测＋计划列宽＋实时排格）；列宽
  ＝内容最长行估算、显式宽（CSS＞属性，px/%）优先、
  总宽钳包含块、超宽按比例压缩至 min-content 下限
  （最长不可断词、钳包含块半宽）；rowspan/colspan＋
  占用栅格；border-collapse 两模式（collapse 线宽取
  相邻最大值、分段避跨格；separate 格自有边框、
  cellspacing 默认 0 明标）；cellpadding/border 属性
  口径、th 粗体居中、caption 置顶；td/th/tr 隐含闭合
  全实现，CSS-S3 的 `<p>` 未闭合观察项以独立小修销账
  （块级开启自动闭 p）。新 table 模式四腿 PASS：3×3
  表格位/列宽/线像素逐项对上、跨格几何＋跨格无线像
  素、长文本换行撑高＋同行顶对齐、表内链接可点＋格
  背景像素；真页腿维基 OnePlus 6 三张正文表（infobox
  26×2、wikitable 3×6、succession 1×3）与宿主提取逐
  项一致、cells=72 全等；真页定罪一修：infobox 标签
  列首版被压碎→min-content 下限修毕（截图
  parallel-table-wiki-info1.png）。42 模式回归 38 PASS
  ＋nettiles/sattiles/live/css3 环境单列（失败全在真
  站取数腿、css3 有串口 status=-1＋代理 down=5314 断
  流定罪、今晨 e608 批内均 PASS）。本步 VM 三度换代、
  出口 CA 三度轮换、根束三度刷新。门禁不变；字库未
  动；UI 构建 39,259,976 B／MD5 fd339506…。**无新包**
  （商店仍 23 包）。残余：foster parenting 未实现
  （格外杂散内容不布局）、col/colgroup 宽度不读、
  table 的 float 不生效、扫描样式为开表时快照、跨格
  记录/tblbox/gridline 超限截断。细节见 CHECKPOINT.md
  TABLE-S1 节。

- **GIFANIM-S1 多帧 GIF 动画（2026-12-04 收官，浏览器
  里的 GIF 会动了）**：gifdec.h 只增不改扩
  `gifdec_decode_frames`（两遍：扫元数据＋逐帧合成全
  画布；disposal 0/1 保留、2 还原背景色、3 还原绘前
  快照；延时 ≤1cs 钳 100ms；NETSCAPE loop -1/0/n 语
  义全；上限 ≤32 帧、画布 ≤1024×1024、总像素＝池预
  算，超限 E_TOOMANY 回落静态首帧＋capped 标记）。
  宿主对拍：手编 8 样本＋2 负例与 PIL 逐帧逐像素
  10/10、GIF-S1 宿主 20/20 零回归、客机自检 pass=1。
  浏览器：多帧全入池、web_anim_tick 与 JS 泵同遍推
  进（非当前应用暂停、出视口不推进无追赶），标记
  `UI WEB anim img=<i> frames=<n> loop=<l>`＋逐帧
  `frame=<k>`。新 gifanim 模式 PASS：4 帧色块＋数字
  动画两时刻截图帧号不同且像素对拍（f1 数字 2/f3
  数字 4）、disposal 五帧逐帧状态全对。**相册口径
  不变：存图 GIF 仍只显首帧【→GIF-S2 已销账
  （2026-12-08）：相册多帧播放，见文末 GIF-S2 条】。**43 模式回归 38 PASS
  ＋5 环境单列（css3 仅 OpenBSD 真页腿、search/
  live/nettiles/sattiles 真站取数腿）；链跑窗口 VM
  再换代、出口 CA 再轮换，根束刷新（121 根、仅第
  120 号）后 https/table/ime 单跑转 PASS。门禁不
  变；字库未动；UI 构建 39,269,512 B／MD5
  76c91a7e…。**无新包**（商店仍 23 包）。残余：帧
  全量预合成入池（大动画易 capped）、推进整页重
  绘、无 APNG/WebP、相册 GIF 只首帧【→GIF-S2 已
  销账（2026-12-08）】。细节见
  CHECKPOINT.md GIFANIM-S1 节。

- **DOM-S3 DOM 补全与补验（2026-12-04 收官，JS-S2
  两类账清账）**：补实现四项——classList（add/
  remove/contains/toggle±force，坏 token 跳过明
  标）、insertAdjacentHTML 四位置（dom_frag_parse
  游离根移入；void 内插 no-op、坏位置 JS 抛
  TypeError）、removeChild（detach 不 kill 可回
  插、清子树行范围；非子节点抛 TypeError）、选择
  器扩 tag.class 复合（组合子/属性/伪类仍缺
  席）。补验十项全 PASS 无降级：get/set/
  removeAttribute、id/className/title 属性写、
  checked＋value、元素级 querySelector(All)、
  parentElement/children/documentElement/body 同
  一性、click 冒泡（target/currentTarget 实
  证）、removeChild 回插、提交 POST body 逐字
  节对上。新 dom3 模式 PASS（9 组 console 断言
  逐字全等，截图 results/parallel-dom3-page.
  png）。**/s.js 新止步点＝navigator 未定义**
  （已越 insertAdjacentHTML，五段译文真插入）；
  js leg5 与 web/forms/https 的 example.com 期
  望同步钉到新口径（宿主 `_example_expected()`
  从活 /s.js 建模插入段落）。**44 模式全
  PASS**（本步环境单列全数复验销账）；窗口内
  VM 三度换代、出口 CA 两度轮换，工具链手动恢
  复一轮（qemu 钉 .18 版解索引冲突）＋根束两刷
  后全绿。门禁不变；字库未动；UI 构建
  39,274,088 B／MD5 f538fdfe…。**无新包**
  （商店仍 23 包）。残余：navigator、prepend、
  dataset、组合子/属性/伪类选择器仍缺席；
  lang 等属性写不回 attribute（仅 JS 自有属
  性）。细节见 CHECKPOINT.md DOM-S3 节。

- **JS-S4 页面环境补全（2026-12-04 收官，/s.js 完整
  跑通）**：navigator（UA 自报 AlexPhoneOS/1.0、
  language(s) zh-CN、platform ARM64、onLine＝DHCP
  绑定活状态、hardwareConcurrency＝DTB 核数）、
  prepend/append 混合参数（字符串成文本节点、元素
  移动）、dataset（exotic 类、data-* 双向活映射）、
  lang/dir 真反射（DOM-S3「写不回 attribute」销
  账）、window.innerWidth/Height（真视口
  1008×2032）、devicePixelRatio=1、getComputedStyle
  三项子集（color/background-color/font-size、级联
  本体与解析共用、其余回 ""）。新 js4 模式六组断
  言首跑全过。**example.com 的 /s.js 自此完整跑
  通**（console 零行；中文段被 prepend 到 dump 首
  位、宿主 `_example_expected()` 已扩建模）。**45
  模式 44 PASS＋search 环境单列**（Bing 出口地理
  分流、客机结构完好）。窗口内 VM 一度换代、工
  具链按既定流程恢复、根束一刷。门禁不变；字库
  未动；UI 构建 39,283,152 B／MD5 19eb8370…。
  **无新包**（商店仍 23 包）。残余：navigator 仅
  六成员、getComputedStyle 仅三项、dataset 无
  accessor、反射属性仅五个、组合子选择器仍缺
  席。细节见 CHECKPOINT.md JS-S4 节。

- **CSS-S4 选择器升级（2026-12-04 收官，组合子＋属性
  ＋伪类共用引擎）**：链式文法 ≤4 段（后代/子 `>`/
  相邻 `+`），属性五形（存在/=/^=/$=/*=），伪类最
  小集（:first-child/:last-child/:nth-child(n/odd/
  even)/:not(单复合）)；CSS 规则匹配与
  querySelector(All) **共用一份引擎**（流式＋DOM
  两后端、级联收敛单一 web_cascade），特异度整链
  累加。css4 模式四腿全过（组合子 16/16、属性伪
  类 20/20、JS 侧 15/15、真页腿）。**OpenBSD 真
  表命中面 7→47 条**（宿主镜像计数同为 47；
  `#project-main nav` 背景真落色）；/s.js 的
  `p+p` 已命中、但其声明（em 字号/opacity）在样
  式子集外、无可观测变化，如实记。**本步引入并
  修复一真缺陷**：新遍历 sel_desc_span 缺双守卫、
  在 Bing 悬空引号标签上自旋挂死搜索页——已按
  WEB-S3 旧训补 `>` 即停＋零进度推进，同页
  6.7s 复原、ime 单跑 PASS。**46 模式 45 PASS
  ＋search 环境单列**。窗口内 VM 两度换代、根束
  两刷。门禁不变；字库未动；UI 构建 39,293,456 B
  ／MD5 8015cf0a…。**无新包**（商店仍 23 包）。
  残余：流式 `+` 只解最右一步、祖先 :last-child
  靠 relayout 补正、链长 ≤4（真页 6 段规则被
  弃）、~= /An+B/伪元素不支持（动态伪类已于 2026-12-11 CSS-S10 销账）、类与
  id 改大小写敏感（浏览器口径）。细节见
  CHECKPOINT.md CSS-S4 节。

- **CSS-S5 相对单位与声明扩容（2026-12-04 收官，
  /s.js 的 p+p 自此有可观测效果）**：字号解算改真
  计算值——em（对父）/rem（对根）/%/pt（×4/3）全
  解算、钳 1000..288000（×1000 定点）；绘制新增
  分数缩放光栅器按真像素字号取样（名义尺寸与整数
  档与旧 draw_glyph 逐点一致），行高档位改就近取
  档表（≤54px 档 1、≤90 档 2、其余档 3，明标）；
  getComputedStyle 的 font-size 改报真值（JS-S4
  名义值口径销账，js4 断言 gcs3 72px→40px）。
  opacity 入级联（自身不继承、有效值＝祖先乘
  积），文字/背景/边框/图片四路统一走
  (c·cov＋d·(256−cov))>>8 合成；顺手声明：
  text-decoration（underline/line-through 真画
  线、overline 只解析不画）、visibility（继承、
  占位不绘、hidden 内 visible 子元素复现）、
  letter-spacing（px、行宽量测同步）。本步定罪
  修复一真缺陷：块背景被 box 与行两路重复绘制，
  alpha 下双重合成——行背景与覆盖盒同色同 op 时
  跳过行侧（op=100 路径逐位不变）。css5 模式五
  腿全过（字号八值 gcs 全等＋墨高缩放 36/18/73/
  36/14/48/66/64、opacity 背景/文字/嵌套乘积/
  图片四象限手算全等、划线/隐形占位/字距 +18px、
  p+p 复刻 36→31.5px＋墨高 22→20、真 example.com
  混合色 5,115 px＋未混合 8,059 px 并存）；CSS-S1
  样式页几何按新档位表更新断言后 web 模式 PASS；
  OpenBSD 命中面维持 47（css3/css4 真页腿零回
  归）。**47 模式 46 PASS＋search 环境单列**（客
  机 Bing 页完整、宿主参考标题地理分流零重合，
  同前例）。窗口内 VM 一度换代：replay 自动恢复
  工具链、根束一刷（恒 121 根仅第 120 号换新）。
  门禁不变；字库未动（夹具文案避开缺字 6 个、零
  新字）；UI 构建 39,299,824 B／MD5 4c6ccc64…。
  **无新包**（商店仍 23 包）。残余：字号只解算
  到行高档位粒度（行高仍按档）、opacity 无
  group 隔离（逐图元合成、与规范组透明度在重叠
  图元处有别）、overline 不画、letter-spacing 只
  px 且每字形后加（含行末）、混合公式为整数近
  似。细节见 CHECKPOINT.md CSS-S5 节。

- **CSS-S6 定位（2026-12-04 收官，真页绝对定位
  元素不再堆错位置）**：position 四值入级联
  （sticky→static 明标）；relative＝流内几何不动
  ＋子树记录绘制偏移（% 以包含块宽为基准、left/
  top 优先、嵌套累加）；absolute/fixed＝仿 float
  脱流（行钉住、extent 不外传）＋解析后 fixup 按
  注册表把子树平移到偏移解算点——CB＝最近
  positioned 祖先的 padding 盒（relative 祖先含
  其视觉偏移）、无则页面根，fixed 的 CB＝视口
  且记录免滚动；未给偏移一侧落静态位置（不拉
  伸）。z-index 改所有者分组绘制（负 z 升序→流
  →auto/0 文档序→正 z 升序，负 z 先画 DOM 父背
  景记录再画自身＝沉到父背景之上、流之下），绘
  制序即堆叠序（命中逆序扫描天然一致）；无定位
  元素时逐位同旧遍。新标记 UI POS 输出最终视觉
  几何。css6 模式五腿全过（relative 偏移留空＋
  兄弟不补位、absolute 相对祖先 (74,170,120,80)
  与相对根 (10,200,80,80) 手算合、fixed 滚动
  934 前后同像素、z 三层叠压＋负 z 降格/被流盖
  双验、OpenBSD rules=47＋nav 1,622,793px＋
  callout 4,389px 零回归）。**48 模式 47 PASS
  ＋search 环境单列**（客机 Bing 页完整、宿主参
  考地理分流 0/5，同前例）；批内 https/table 败
  于窗口内 VM 二度换代致根束过期，刷新后单跑
  PASS（恒 121 根仅第 120 号换新）；persist/
  ime 为拖拽时序/出口窗口、单跑 PASS。门禁不
  变；字库未动；UI 构建 39,310,192 B／MD5
  5682fd36…。**无新包**（商店仍 23 包）。残余：
  inline/inline-block 与表格元素 position 不生
  效、positioned img 不支持、无嵌套堆叠上下文
  （z 全页平坦排序）、脱流双侧偏移不决定尺寸、
  注册表上限 48 触顶回落静态。细节见
  CHECKPOINT.md CSS-S6 节。

- **CSS-S7 弹性布局（2026-12-04 收官，flex 子集
  落地）**：display:flex/inline-flex 入级联（均
  块化为容器）；flex-direction row/row-reverse/
  column、flex-wrap nowrap/wrap、gap（px 两轴）、
  justify-content 六值、align-items 四值（baseline
  降级 stretch）、align-content 四值、子项
  flex-grow/shrink/basis（＋flex 简写）、order、
  align-self。布局＝既有三件套组合：容器开标签
  先跑影子量测扫描（仿表格扫描，量 pref/min-
  content 宽）、子项走脱流帧（仿 abs 帧；img 项
  合成帧包裹、行内 run 为匿名项）、容器关闭时
  解算（basis→grow 分余量/shrink 按权重压到
  min-content 下限、wrap 贪心分行、justify 处理
  行剩余、row-reverse 末尾镜像；列向主轴按实测
  高度在关闭时解算）并平移落位（仿 CSS-S6）。
  新标记 UI FLEX/FLEXITEM 输出最终几何。css7 模
  式四腿逐项几何全合手算（grow 等分 300×3、
  space-between 0/400/800、wrap 两行＋gap 10、
  column grow 150/150、order 换位、shrink 三子
  300→200、align-self 三态、嵌套 flex、匿名文
  本项 76px）。**真页命中：go.dev 首页 44 个 flex
  容器/60 条子项几何实载解析**（维基门户 0 命中
  经查为正确行为：flex 全在 JS 注入横幅与
  max-width:768px 媒体查询内）。OpenBSD 零回归
  （rules=47、nav 1,622,793px、callout 4,389px）。
  **49 模式 44 PASS＋5 环境单列**（search 地理分
  流、live 宿主 429、nettiles/sattiles 瓦片 CDN
  限速断连、css7 仅 OpenBSD 表空回窗——夹具腿全
  过、同构建 css4 同页同表 PASS 旁证）；窗口内
  VM 三度换代、出口 CA 多次轮换致中段诸真页腿
  齐败，根束刷新（恒 121 根仅第 120 号）后
  https/table/css4 转 PASS。门禁不变；字库未
  动；UI 构建 39,333,200 B／MD5 218be8e6…。
  **无新包**（商店仍 23 包）。残余：column-
  reverse 按 column、wrap-reverse 按 nowrap、
  % gap 不解算、align-content 的 stretch/
  around/evenly 不解算、绘制序＝文档序、表格子
  元素不作项、容器上限 4/项上限 24 触顶降级。
  细节见 CHECKPOINT.md CSS-S7 节。

- **SETTINGS-S1 真设置（2026-12-01 收官）**：设置应用五个二级占位页全换真
  功能——显示（自动锁屏 20 秒/60 秒/5 分钟/从不，锁轮询读配置、立即生效）、
  声音（主音量低/中/高＝合成 PCM 幅度缩放，试听/闹钟/提示音统一生效，录音
  回放不缩放）、网络（DHCP 地址/网关/DNS 真值＋最近同步时间＋立即刷新回报
  三路成败）、存储（盘容量/日志已用/键数真值＋整理压实前后字节）、关于
  （版本/构建/屏幕/包数/开机时长/存储网络摘要）；两项选择落 kv 新键
  settings 持久。ui-drive settings 重写三段验收：逐区真值、重启读回
  lock=2 vol=0、「从不」静置 32 秒不锁屏、WAV 高/低档 RMS 8401/2100
  （比值 0.250）。26 模式全 PASS（中途 VM 换代杀回归，断点续跑补完）、
  门禁不变。细节见 CHECKPOINT.md SETTINGS-S1 节。

- **MUSIC-S1 音乐应用（2026-12-01 收官）**：商店第 22 包、首个娱乐类真
  应用（页种 26）。三首公版旋律（欢乐颂/小星星/茉莉花）以音符表内置，
  TX 引擎加 mode 5 旋律模式：整曲客机合成（正弦表＋相位累加器、主音量、
  每音边沿斜坡）后流式播放，暂停按已播采样冻结、继续按偏移重入；进度
  条与串口 prog 标记同源于 TX 已完成采样；播完自动切下一首、末首停；
  录音机落盘片段并入列表点播（既有 clip 路径、不缩放）。ui-drive music
  模式两启同盘 PASS：WAV 宿主分析前四音 262/262/392/392 Hz 分毫不差、
  暂停期 WAV 零增长（真静默）、接缝两侧同音高（续播非重播）、prog 39 记
  单调至总量。商店随之 22 行（滚动上限 1800、关于页包数 22 等断言同步
  更新）；music.apkg 已发布（sha256 67098a01…）。27 模式全 PASS、门禁
  不变。残余：单音正弦音色、曲库仅 3 首内置。细节见 CHECKPOINT.md
  MUSIC-S1 节。

- **MAIL-S1 邮箱最小版（2026-12-01 收官）**：商店第 23 包（新应用邮
  箱、页种 27），客机第一次说真 POP3——**不接用户真实邮箱**，宿主侧
  新 tools/pop3-server.py（:8110、标准 POP3 全命令、邮箱目录 .eml 落
  盘、测试账号 alex/phoneos-test）＋种子 3 封（中文 B 编码标题/纯英
  文/4111 字节长正文 Q 编码标题）；客机经自家 TCP 栈 USER/PASS→STAT
  →逐封 RETR 解析（RFC2047 B/Q 解码、去点填充）→列表/读信分页→DELE
  ＋退出 QUIT 真落盘删除；错误五分类诚实明示（connect/auth 等）。ui-
  drive mail 模式四阶段 PASS：标题逐字对拍、长正文串口分段回读 4111
  字节逐字节全等、删信后宿主 003.eml 真消失余二封字节一致、重连剩
  2 封。商店随之 23 行（滚动上限 1980、关于页包数 23 等断言同步）；
  mail.apkg 已发布（sha256 1511b5adf…、INDEX 23 包）。28 模式全 PASS
  （nettiles/live 批内外部单点、单跑销账）、门禁不变。残余：仅 POP3
  收信（无 SMTP/IMAP）、测试箱口径、无 MIME 附件/折行/TLS、正文上限
  8192 字节。细节见 CHECKPOINT.md MAIL-S1 节。

- **SMTP-S1 邮箱发信（2026-12-02 收官）**：MAIL-S1 的另一半——邮
  箱升 1.1，能收也能发。宿主新 tools/smtp-server.py（:8025，SMTP
  子集 EHLO 多行/MAIL/RCPT/DATA/RSET/QUIT）：accepted 邮件双写
  outbox 逐字副本＋pop3 同一 maildir（收发闭环拓扑）；收件人策略
  确定性（*@alex.local 接受、nobody@alex.local 恒 550、异域
  550）。客机邮箱加写信页（三段键盘编辑＋中文主题/正文模板片——
  键盘通道纯 ASCII、无 IME，中文经客机内置常量由客机编码发
  送）：真 SMTP 会话（多行应答、DATA 点填充＋CRLF 规范化、中文
  主题 RFC2047 B 编码、单连接约束下先 QUIT POP3 再发、发后重开
  刷新）。mail 模式扩三阶段 PASS：550 拒收明示失败＋草稿保留＋
  宿主零落盘；997 字节正文三方逐字节对拍（客机转储/outbox/
  maildir）、主题解回中文；新信经 POP3 回到收件箱打开对拍（闭
  环）。mail 1.1 已发布（sha256 17345a32…、INDEX 仍 23 包）。
  30 模式 30 有效 PASS、门禁不变；字库追加写按此 3 字（957→
  960）。途中 VM 换代一次：工具链按既定流程恢复、出口 CA 轮换
  致公共根束刷新一次（详见 CHECKPOINT）。残余：无 SMTP AUTH/
  TLS、无附件、单收件人、无 IMAP。细节见 CHECKPOINT.md
  SMTP-S1 节。

- **MAIL-S2 邮箱 AUTH＋TLS（2026-12-06 收官）**：MAIL-S1/SMTP-S1
  残余「无 AUTH/TLS」销账——SMTP AUTH PLAIN/LOGIN（EHLO 能力解
  析、未广告所选机制时在 MAIL 前明示失败不降级裸发）、STARTTLS
  升级后重发 EHLO、SMTPS/POP3S 隐式 TLS、POP3 STLS（拒升级即
  err tls、绝不裸发密码），全走自研 TLS 客户端（双锚：测试根＋
  公共束）。账号进邮箱内账户设置页（用户/密码掩码/双端口/双安
  全模式/认证方式），kv 新键 mailacct 落盘、开机读回（标记不含
  密码；密码盘上明文存储，与 TOTP 密钥同信任口径、明标）。新夹
  具 tools/mail-secure-server.py 四监听（8587/8465/8112/8995）＋
  gen-mail-cert.py 测试 CA 签发。ui-drive 新 mail2 模式两启全
  PASS：错密码落盘生效、STLS/STARTTLS+PLAIN/LOGIN/双隐式六腿、
  535 明示拒、:8025 不降级实证、Boot B 凭落盘账户直开 TLS 收件
  箱；串口＋服务日志脱敏自查零凭据。途中定罪一真 bug：tls config
  指针悬空（mail_tls_begin 栈帧 config）致握手后首调用跳飞，已改
  静态区。61 模式回归 52 PASS＋9 环境单列（css 族真页 err=cert
  ＋search；persist 连败定案为 /tmp 被塞满的环境事件、隔离对照
  旧构建同 PASS）、零未解释 FAIL；链中 VM 换代一次（工具链恢复
  ＋根束刷新续跑）。mail 1.2 已发布（sha256 09f26b8d…、INDEX 仍
  23 包）。残余：无 IMAP/多收件人【MAIL-S4 已销账】、附件【MAIL-S3 已销账】、多账号未做、安全模式手
  动选择不自动探测、TLS 1.2 ChaCha 0xCCA8 未做。细节见
  CHECKPOINT.md MAIL-S2 节。

- **MAIL-S3 附件与 MIME 多段（2026-12-06 收官）**：MAIL-S1/
  SMTP-S1/MAIL-S2 残余「无附件、无 MIME 多段」销账——收信解析
  multipart/mixed 与 alternative（嵌套一层）、正文取 text/plain
  段、无纯文本段时 HTML 降级剥离为纯文本显示（读信页明示）；
  附件列名/真实大小，base64 与 quoted-printable 双解码，超
  64 KiB 只计数不保留、读信页标「附件过大」明示不截断。附件落
  地新 ATT 区（镜像 IMG 纪律：APATT001、4 MiB、单件 ≤64 KiB/
  8 件/512 KiB、kv "atts" 索引、字节先行索引后提交；仅有 IMG
  区的盘才切、16 MiB 盘几何不变），文件应用加第 5 类「附件」。
  写信页可选一已存文件组 multipart/mixed 发送（客机生成
  boundary 并避撞、无附件时线上字节与单段口径逐字一致）。文
  本附件末尾换行按主流栈往返口径计入（base64 逐字节精确不受
  影响）。ui-drive 新 mail3 模式全 PASS：嵌套/alternative/
  HTML 降级/QP/旧明文零回归/超限六腿正文逐字节、存盘后宿主解
  析盘面（几何＋CRC 回放＋区域字节）逐字节对拍、发附件信宿主
  Python email 解出 PNG 逐字节、回环信再解析。途中定罪：QP
  文本附件差一字节（换行口径，已改明）、saveimg 宿主解析被新
  几何绊倒（纯驱动修正、客机零改动）。62 模式回归 54 PASS＋
  8 环境单列（css 族＋table＋flexprobe 真页 err=cert 同族）、
  零未解释 FAIL；链中 VM 三度换代（工具链三度恢复、根束两度
  刷新）。mail 1.3 已发布（sha256 f577cc4a…、INDEX 仍 23
  包）。残余：无 IMAP/单收件人【MAIL-S4 已销账】/单账号、嵌套仅一层、每封附件
  ≤4、ATT 区无删除、头部折行不支持。细节见 CHECKPOINT.md
  MAIL-S3 节。

- **POWER-S1 电量模型（2026-12-02 收官）**：QEMU virt 无电量计——做
  **软件电量模型**（开发期标准做法、关于页明标「电量：软件模型
  （QEMU 无电量计）」、不冒充硬件读数）：微百分内部量由主循环按
  cntpct 积分，亮屏活动 25,000 µ%/s（1.5%/min）、锁屏待机 2,500
  （慢 10 倍）、模拟充电 100,000（6%/min），默认开机 80%。新 kv 键
  "power"（电量＋充电标志）百分比变化即存、重启接续误差 ≤1%；设
  置-网络页加「模拟充电」开关（页内明标模拟、即时生效＋持久）。
  主屏电量卡与状态栏图标改由模型驱动——**「示例数据」标摘除，主
  屏再无示例标**；≤20% 图标/条转红、≤5% 锁屏加红色「电量低」；
  关于页加电量行（%＋充电中/放电中）＋模型脚注。ui-drive power 模
  式三启同盘 PASS：活动斜率实测 23.5 µ%/s、充电 90.9（3.9× 活
  动）、待机窗平均 8.9、重启读回差 +281 mpct、宿主预置 4% 后红条
  像素验＋锁屏 low 标记。**无新包**（商店仍 23 包）。29 模式全
  PASS、门禁不变。残余：真电量计待真机 P2 置换底层（UI 零改）、
  速率常数为演示标定、0% 无关机动作。细节见 CHECKPOINT.md
  POWER-S1 节。

- **NET-S3 浏览器最小版（2026-12-01 收官）**：占位浏览器（内置应用、页种 25）
  第一次真上网：经 NET-S1 栈＋新 web 代理（tools/web-proxy.py :8126，解析
  主机名/取页/记日志，NET-S2 同模式）打开 http 网页；最小 HTML 解析（title/
  块级断行/实体解码/链接蓝下划线可点/[图] 占位/缺字显「·」计数）渲染为可
  滚动阅读页，地址栏可输 URL（前缀可省）、历史栈 10、3xx 客机跟随 ≤5 跳。
  ui-drive web 模式 PASS：本地受控站 51 段正文与宿主独立提取逐段全等、
  链接跳页/后退/重定向/滚动到精确底部全通；外站 example.com 经代理实开
  （title＋正文对拍、代理日志旁证）。十九模式＋web 全 PASS、门禁不变。
  **边界：无 JS/CSS/图片/HTTPS（页面明标），不冒充全功能浏览器**；浏览器为
  内置应用无 .apkg。残余：取页/DNS 经代理（客机直连待 KVM 复验）、超长页
  截断、表格逐格成行。细节见 CHECKPOINT.md NET-S3 节。

- **NET-S4 真数据（2026-12-01 收官）**：最后两处假数据换真——主屏天气与换算
  货币汇率。新 data 代理（tools/data-proxy.py :8127，NET-S2 同模式）把
  Open-Meteo 天气（公司点当前温度/状况/当日高低温）与 Frankfurter ECB
  参考汇率（反算 CNY 价＋上游 date 原样）整形成两份极简 JSON；客机自写
  最小 JSON 取值器，开机（有网卡时）/点天气块/进货币类三处触发拉取。
  天气「示例数据」摘除（失败回退内置值＋「离线值」标），汇率 live 时标
  「实时汇率 · 数据日期 <上游日期>」、失败回退内置率＋「内置 · 非实时」。
  ui-drive live 模式 PASS：天气与宿主同刻直取 ±1° 内、汇率同 date 同值
  精确对拍、100 USD 按 live 率 = 665.2475 CNY 与宿主同算一致。conv 包
  升 1.2 已发布（sha256 c60d022a…）。二十模式＋live 全 PASS、门禁不变。
  残余：~~电量示例待 P2 电源~~（POWER-S1 软件电量模型已销账、真驱动
  待 P2 置换）、上游经代理（客机直连 DNS/TLS 挂账）、天气仅公司点。
  细节见 CHECKPOINT.md NET-S4 节。

## SEC 安全线
- **SEC-S1 内核 Ed25519 整包验签（2026-12-01 收官）**：整包验签从宿主侧
  搬进客机内核——自研整数-only Ed25519 verify＋SHA-512（arm64-p1/
  ed25519.h，只进 BUILD_UI），与 PACKAGE-FORMAT §4／apkg_phone 同口径
  （签名覆盖整包字节、INDEX 第 7 字段载 128hex）。宿主同代码先行验证
  pass=94 fail=0（RFC 8032 向量以 rfc-editor.org 原文为准、21 真包全过
  ＋逐包翻字节必拒、openssl 互签）；客机开机自检 pass=12 fail=0。
  pkg_verify 先验签后 sha256，失败 `UI PKG reject reason=sig` 不留半装；
  内嵌＋联网两条入包路径同走新校验，且验签拒绝后**不许回退**内嵌通道
  （刻意加固）。ui-drive sec 模式三情形全过：签坏内容好拒、签好内容坏
  拒、恢复真包 sig ok ms=1 装上打开。22 模式全 PASS、门禁不变；UI 构建
  37,773,544 B／MD5 27d3a53d…。残余：发布钥托管/轮换未定（开发钥、公钥
  内嵌镜像）。细节见 CHECKPOINT.md SEC-S1 节。

## PERSIST 存储线
- **PERSIST-S1 块存储＋数据落盘（2026-12-01 收官）**：自研 virtio-blk
  驱动（legacy mmio、复用 vq 机器）＋追加日志 KV 存储层（超级块
  已提交长度即提交标记、CRC32 坏记录扫描丢弃计数不崩、满盘压实），
  接口 kv_get/kv_put/kv_del。首批落盘：记事本/待办/通讯录/健康/
  验证器账户/主题（壁纸＋强调色）/地图收藏掩码/保险箱（**只落密文**
  ＝内存形态逐字，无明文无钥，恢复后锁定态待主密码）。各应用页脚
  「重启不保留」改按有盘条件显示（无盘原文不变）。ui-drive persist
  模式三启全过：写入逐项 SAVE 标记→同盘重启 keys=8 bad=0 逐项
  逐字恢复（主题首绘前生效）→宿主翻待办最新记录 1 字节后 bad=1
  回退上一版、其余完好不崩。23 模式全 PASS、门禁不变；UI 构建
  37,786,384 B／MD5 44082322…。残余：真机闪存驱动归真机线；
  已装应用清单不落盘（重启后商店重装即用，数据在盘上）。细节见
  CHECKPOINT.md PERSIST-S1 节。
- **PERSIST-S2 落盘补全（2026-12-01 收官）**：清 S1 残余——已装应用
  清单落盘（key=installed，安装/卸载即存、开机自动恢复注册，id 不可
  解析跳过计数不崩）＋商店新增卸载入口（只删注册不删数据，重装数据
  回归）；阅读器逐书进度落盘（key=reader，开书 resume 回原页）；表格
  单元格（含公式原文）落盘（key=sheet，恢复后 recalc 与宿主对拍）；
  文件页新增「本机存储」区只读列示全部 kv 条目（文本类按原始文本
  呈现，totp/vault 恒判二进制只显大小＋标注）。ui-drive 新增
  persist2 模式三启全过（装 4 应用→重启全恢复→卸载 1 应用→再重启
  不在、数据仍在、重装回归）；persist 旧剧本键数期望 8→9 同步更新。
  25 模式全 PASS、门禁不变；UI 构建 37,796,408 B／MD5 2968ce05…。
  细节见 CHECKPOINT.md PERSIST-S2 节。

## TIME 时间线
- **TIME-S1 真时间源（2026-12-01 收官）**：数据代理加 `GET /time`
  （宿主当前 unix epoch、不缓存、逐请求记日志）；客机在 live_fetch_all
  同批拉取并以 `time_apply_proxy` 换掉单一 epoch 基准——ui.c 原三处
  写死基线（wall_time/today_ymd/unix_now）全部改由 `g_epoch_base＋
  elapsed` 派生，tick 机制不动；fmt_date 改按 today_ymd 动态拼。
  取不到保持内置基准并打 `UI TIME src=builtin`，不清零不乱跳。
  ui-drive time 模式全过：epoch 与宿主差 0.6 秒（口径 ≤120）、代理
  日志同值、日历今日＝真日期、世界时钟六城复算全中、验证器新账户
  ctr 与宿主同刻分毫不差且码对拍。既有日期/TOTP 旧断言零改动
  （均在无网卡口径下运行、基准仍内置）。24 模式全 PASS、门禁不变；
  UI 构建 37,786,448 B／MD5 aeb5bea1…。残余：无网仍内置基准、无
  RTC（归真机线）、直连 NTP 待 UDP 限制解除环境。细节见
  CHECKPOINT.md TIME-S1 节。

## AUDIO 音频线
- **AUDIO-S1 音频通路（2026-12-01 收官）**：自研 virtio-snd 驱动
  （设备在 mmio 上实为 legacy 传输，复用既有 vq 机器；PCM_INFO
  布局以 QEMU 8.2.2 源码定版：响应无 count 字段、记录 32B、
  direction OUTPUT=0/INPUT=1）。8000Hz 单声道 S16，control/TX/RX
  四队列；TX 流式投递。录音机改真采集：RX 采 PCM 存 PERSIST 盘
  尾独立 PCM 区（4MiB、6 片段、头 CRC；不进 KV——单条/arena 装不下
  音频流），电平改实测 RMS，回放走 TX 真播，页内标注改真实状态。
  ui-drive audio 模式三启全过：wav 后端宿主分析试听音 **440Hz／
  1.99s／RMS 8401**（播放铁证）；none 后端录 3s 得 56000 字节落盘、
  回放 7 帧、重启恢复且宿主解析盘头对拍。**诚实口径：沙箱捕获
  后端给静默（实测 rms=0），证明的是管线真通＋样本真落盘＋回放
  真出声，录到的内容是静默**；真麦克风归真机线。26 模式回归：
  25 PASS（persist2 链内抖动单跑复核 PASS）＋live 被 Open-Meteo
  503 阻断于宿主侧（待恢复补跑）；门禁不变；UI 构建 37,805,736 B／
  MD5 6e624026…。残余：闹钟/提示音接出声（链已通、属接线小步）、
  采样率仅 8000 单声道。细节见 CHECKPOINT.md AUDIO-S1 节。
- **AUDIO-S2 出声接线（2026-12-01 收官）**：TX 引擎加 mode 3/4——
  闹钟到点播客机合成铃声（880/660Hz 交替 0.25s 段×20＝5s，
  `UI SND alarm start/done/stop`，点「知道了」经 alarm_dismiss
  停声、响铃抢占媒体流），倒计时到点播双 pip 提示音（880Hz
  0.2s×2＋间隔，`UI SND beep start/done`）；主循环每 pass 调
  snd_poll 收完成事件（此前仅录音机页 rec_poll 调用，非录音机
  页的播放永远收不了尾）。apps5 双轮闹钟实证 stop 与 done 两
  标记＋wav 旁证（6.21s／峰值 660Hz／RMS 8114），apps 倒计时
  beep 全链；26 模式回归 24 批内 PASS＋tiles 单跑复核 PASS、
  live 仍被 Open-Meteo 503 阻断于宿主侧（本步前单跑补验同症，
  待上游恢复）。门禁不变；UI 构建 37,805,944 B／MD5 23c94cc9…。
  残余：采样率仅 8000 单声道不变。细节见 CHECKPOINT.md
  AUDIO-S2 节。

## WEB 浏览器线
- **WEB-S2 浏览器图片（2026-12-01 收官）**：自研客机 PNG 解码器
  `pngdec.h`（整数-only：zlib/DEFLATE 三块型全、PNG 全颜色类型/
  位深/五滤波/Adam7、CRC 校验计数、alpha 白底合成、输出 RGB565、
  上限 1024×1024 超限降级占位）。宿主同码对拍先行：16 个生成样本
  （BTYPE 0/1/2 全、含 Pillow 交错图）逐像素全等 pass=16 fail=0，
  客机开机自检 `UI PNG selftest pass=3 fail=0`。浏览器接线：解析期
  登记 <img>（每页 ≤6 张）、解析后经 web 代理逐图取字节（代理直通
  零改动、MD5 实证）→解码→按栏宽等比缩放插入文档流，alt 在图下
  灰字小注，失败/非 PNG 保留 [图] 占位，串口 `UI WEB img …` 逐图
  标记。验收：web 模式 PASS——受控页 demo.png（240×160 四象限＋
  渐变已知图案）客机解码标记 ok、截图五点采样与源图逐点对拍全中、
  原 51 段正文对拍零回归；外站 libpng.org pngintro 真开，6 图中
  4 张 PNG 客机真解（32x24～350x150），失败 2 张为 JPEG/GIF
  （rc=1 落占位、如实记）。26 模式回归 25 有效 PASS（persist2
  批内抖动单跑复核 PASS）＋live 仍被 Open-Meteo 503 单列；门禁
  不变；UI 构建 37,815,064 B／MD5 ccfb7ebd…。浏览器现行边界：
  仅 http、无 JS/CSS 布局/HTTPS，图片支持 PNG（其他格式占位）。
  残余：每页图上限 6 张、单图 ≤256KB 取字节上限（地图管线已由
  MAP-S4 切至客机直解码、代理转码销账）。细节见 CHECKPOINT.md
  WEB-S2 节。
- **JPEG-S1 浏览器 JPEG 图片（2026-12-01 收官）**：自研客机
  基线 JPEG 解码器 `jpegdec.h`（整数-only：Huffman、整数 IDCT、
  (3,1)/4 三角升采样、JFIF 定点色彩转换；SOF0/SOF1、灰度与
  4:4:4/4:2:2/4:2:0、restart 标记；渐进式/算术编码如实回
  E_UNSUP 落占位）。宿主对拍先行：14 个正样本（采样×质量网格
  ＋奇数尺寸＋restart＋灰度）对 Pillow/libjpeg 逐通道统计
  **MAE 0.06–0.61（限 ≤2）、max 1–5（限 ≤12）全过**，4 个负
  样本（渐进 rc=4/PNG rc=1/超宽 rc=5/截断 rc=6）全对；真图
  toucans.jpg 宿主同码 MAE 0.278。客机自检 `UI JPEG selftest
  pass=3 fail=0`（容差口径）。浏览器按魔数分发（FFD8→jpg=
  标记），web 模式 PASS：受控页新增 demo.jpg（120×80 四象限）
  客机真解＋四点采样全中、52 段正文（51＋新图题注）零回归；
  **外站 libpng 页复测 5/6 真显**——toucans.jpg（241×201
  4:2:0）由占位变真解码，仅 GIF 仍占位。27 模式回归 **26
  PASS＋nettiles 外部阻断单列**（五轮失败全为宿主出口/上游
  或驱动时序、零产品故障；途中修 web-proxy 单次 read 截断
  relay 的真 bug：改读到 EOF＋Content-Length 校验＋瞬时失败
  重试，详见 CHECKPOINT）。门禁不变；UI 构建 37,849,360 B／
  MD5 6247f87a…。浏览器现行边界：仅 http、无 JS/CSS 布局/
  HTTPS，图片支持 PNG＋基线 JPEG（渐进式/EXIF 方向/GIF
  未支持）。细节见 CHECKPOINT.md JPEG-S1 节。
- **TLS-S1 浏览器 HTTPS（2026-12-02 收官）**：浏览器 https 走
  **端到端 TLS**——客机经 web 代理开 CONNECT 隧道后自己与源站
  完成 TLS 1.2 握手，代理只通字节、看不到明文（与 MAP-S4 地图
  图块的**代理终结 TLS** 口径不同，两者在代理日志上可分辨）。
  新密码学件 `tls.h`（整数-only）：SHA-256/384/512＋HMAC/HKDF/
  TLS 1.2 PRF、AES-GCM、P-256 ECDHE/ECDSA、RSA 验签、X.509 最
  小解析＋链验证（内置测试 CA 根、有效期按 TIME-S1 真时间、
  SAN 校验）；宿主对拍先行全过（22 向量＋openssl 互签＋链验
  证，途中修 5 个真 bug 含 GCM AAD 长度口径与 SNI 扩展长度）。
  套件仅 ECDHE_RSA/ECDSA＋AES128-GCM 两支；随机数走 virtio-rng
  （仅 https 模式加挂）。ui-drive https 模式 PASS：openssl
  s_server 双腿（RSA suite 0xc02f／ECDSA 0xc02b）取页与宿主独
  立提取逐段全等、相对链接经隧道跳页＋后退、**错 CA 与过期证
  书均 err=cert 被拒**、http 旧路径零回归、代理日志 6 条
  CONNECT 只有字节数无明文。30 模式全 PASS、门禁不变；UI 构
  建 37,901,976 B／MD5 0d722f31…。**无新包**（商店仍 23 包）。
  浏览器现行边界：http＋https（TLS 1.2、仅测试 CA）、无 JS/
  CSS 布局，图片 PNG＋基线 JPEG（渐进式/GIF 未支持）。残余：
  无 TLS 1.3、公共根证书束与真公网站点为后续步、SNI 仅 DNS
  名、无 ALPN/EMS/会话恢复、实现非常量时间、无 CRL/OCSP、
  DNS 仍经代理主机名解析。细节见 CHECKPOINT.md TLS-S1 节。
- **TLS-S2 公共根证书＋真站点（2026-12-02 收官）**：公共根束进
  客机——新工具 `tools/gen-root-bundle.py` 把宿主 ca-certificates
  束（/etc/ssl/certs/ca-certificates.crt）机械转换全部 **121 根、
  129,058 DER 字节**为 `arm64-p1/tls_roots_pub.h`（blob＋偏移/长度
  索引，逐条 openssl 解析校验后才发）。`tls.h` 链验证改为锚点搜
  索：先 TLS-S1 测试根（`anchor=test`）、后公共束任一根
  （`anchor=pub<N>`），**两束并存、口径分开标注**；tls-ok 串口标
  记带锚点名。真站点：浏览器开 `https://example.com/` 端到端取
  页——web 代理 CONNECT 新增**链式转发**（本沙箱裸出站 TCP 被
  透明拦截成明文 HTTP 代理端点，非回环目标经环境命名的出口代
  理再 CONNECT，密文不变、日志只多 `via=egress`；回环测试腿仍
  直连）；客机以 suite 0xc02b 握手、链锚定公共束第 120 号，正文
  与宿主同刻参考取页**逐段全等**，截图 results/parallel-https-
  example.png（地址栏＋「https · TLS 1.2」状态行＋真页面）。须如
  实标：**本沙箱出口对 TLS 做中间人终结**——客机实际收到的叶/
  链证书由宿主束内本地添加的「Hatch Sandbox Egress CA」（束内
  第 120 号）签发，客机验证的是它真实收到的链、锚点在转换束
  内，验证逻辑与对真公网根的路径完全同一；代理日志只有
  CONNECT 字节数、无明文。第二站 kernel.org 本轮经出口握手超
  时（代理日志 up=114 down=0、客机 err=timeout）**外部单列**，
  不阻塞裁决。https 模式扩真站段＋开机真时间同步断言（data 代
  理 /time）后 PASS、TLS-S1 四腿零回归；30 模式 30 有效 PASS
  （批内 27＋live/persist/https 单跑复核）、门禁不变；UI 构建
  38,032,040 B／MD5 1f130e83…。**无新包**（商店仍
  23 包）。浏览器现行边界：http＋https（TLS 1.2、测试 CA＋公共
  根束双锚）、无 JS/CSS 布局，图片 PNG＋基线 JPEG。残余：**无
  TLS 1.3**（强制 1.3 的站点仍打不开）、**根束为构建期快照、无
  更新机制**、SNI 仅 DNS 名、无 ALPN/EMS/会话恢复、实现非常量
  时间、无 CRL/OCSP、DNS 仍经代理主机名解析。细节见
  CHECKPOINT.md TLS-S2 节。
- **TLS-S3 浏览器 TLS 1.3（2026-12-02 收官）**：`tls.h` 升
  **TLS 1.3（RFC 8446 子集）＋1.2 双栈**——同一 ClientHello
  提供双版本、双 key_share（新写 X25519＋既有 P-256）、双套件
  0x1301/0x1302、HKDF 密钥调度（双 transcript 并行）、PSS 验签
  新写（CertificateVerify 与 PSS 签名证书链）、HRR 按 RFC 处
  理一次、NST 收下丢弃、KeyUpdate 收端 rekey；1.2 流连带补
  x25519 SKE 与 PSS SKE 验签（新 CH 广告后 1.2 服务器会改选，
  不补即回归）＋降级哨兵检查。宿主测试架全过（向量双路核准、
  1.3 五腿含 HRR 与 0x1302、1.2 四腿零回归）；客机 https 模
  式 PASS：强制 1.3 两腿 `ver=1.3` 标记＋逐段对拍、**真站
  example.com 经出口协商 TLS 1.3**（suite 0x1301、anchor=
  pub120；出口中间人实情照 TLS-S2 口径）、截图 results/
  parallel-https-tls13.png；30 模式 30 有效 PASS、门禁不变；
  UI 构建 38,080,712 B／MD5 7313f303…。**无新包**（商店仍
  23 包）。浏览器现行边界：http＋https（**TLS 1.3＋1.2**、测
  试 CA＋公共根束双锚）、CSS 仅 S1 子集、无 JS。残余：**无
  0x1303（ChaCha）【TLS-S5 已销账，见文末 TLS-S5 条】**、无 0-RTT/会话恢复【会话恢复已由 TLS-S6 销账，见文末 TLS-S6 条】、KeyUpdate 回应路径
  未获活体触发、根束快照（换代须刷新、本步再实证一次）、无
  ALPN、非常量时间、无 CRL/OCSP。细节见 CHECKPOINT.md
  TLS-S3 节。
- **CSS-S1 浏览器基本样式（2026-12-02 收官）**：文档流排版第一
  次吃样式——`<style>` 块（元素／.class／#id 选择器＋逗号组）与
  `style=""` 内联，层叠 内联＞id＞类＞元素、后到覆盖先到，UA
  默认垫底（h1 档 2、b/strong 粗体、可导航 a 链接蓝）；属性子
  集＝color／background-color（#rgb/#rrggbb/rgb()/命名色）、
  font-size（px 映射 3 档）、font-weight（**无粗体字库、同字
  形 1px 双绘近似**）、text-align、display:none 真隐藏（整子
  树不产行不进 dump）、margin-top/bottom（px 折段距）、
  line-height（倍数/%/px 进线距）。验收：测试站 /style.html
  （12 规则＋link 计数 1＋13 段）——dump 逐段全等且隐藏段缺
  席，像素断言全过（h2 #e11d48 815 px、居中墨迹左右隙
  393/397、72px 段墨高 98、粗体/普通同文墨量 2655/2255、背
  景块 #1d4ed8 51,921 px、id 胜类绿/内联胜 id 紫/逗号组青、
  mt40 与 lh×2＋mb24 的段位精确）；零回归：page1 52 段＋图
  像像素＋滚动 1958、page2、example.com 正文全等、libpng
  5/6。web 模式 PASS、30 模式 30 有效 PASS（https 批内无裁
  决行单跑复核）、门禁不变；UI 构建 38,050,584 B／MD5
  cef9087b…；字库 CJK 949→957（追加 8 字、旧字形零变化）。
  **无新包**（商店仍 23 包）。浏览器现行边界：http＋https
  （TLS 1.2、双锚）、无 JS、**CSS 仅本子集**，图片 PNG＋基
  线 JPEG。残余：无盒模型/浮动/定位/弹性布局、无外部样式表
  （<link> 只记录不取）、选择器无组合子/复合/伪类、样式只对
  样式块之后元素生效（流式单遍）、字号仅 3 档、bold 双绘近
  似。细节见 CHECKPOINT.md CSS-S1 节。
- **GIF-S1 浏览器 GIF 图片（2026-12-02 收官）**：图片三件套最后
  一块——自研客机 GIF 解码器 `gifdec.h`（整数-only：87a/89a、
  全局/局部调色板、LZW 可变码长＋字典增长＋满字典停增、隔行
  四遍正向映射、GCE 透明按白底合成、扩展块跳过、子矩形帧偏
  移合成；**多帧只取首帧**）。宿主对拍先行：`tools/gif_test.c`
  20 样本 **逐像素全等 pass=20 fail=0**（PIL 编码 6＋手编 7＋
  真实 adam7 522×278；负例 6 错误码全对），客机自检
  `UI GIF selftest pass=3 fail=0`（逐像素口径）。浏览器按魔数
  分发加 GIF8→`gif=` 标记，web 模式 PASS：**外站 libpng 页
  6/6 全真显**（adam7gif.gif 96,477 B、gif=522x278 result=ok；
  WEB-S2 4/6→JPEG-S1 5/6→本步 6/6），52 段正文零回归。30 模
  式 30 有效 PASS（https 批内无裁决行单跑复核）、门禁不变；
  UI 构建 38,053,240 B／MD5 eb533fdb…；字库未动。**无新包**
  （商店仍 23 包）。浏览器现行边界：http＋https（TLS 1.2、
  双锚）、无 JS、CSS 仅 CSS-S1 子集，图片 PNG＋基线 JPEG＋
  GIF（首帧）。残余：**多帧动画未做（只首帧静图）**、渐进式
  JPEG 仍占位。细节见 CHECKPOINT.md GIF-S1 节。
- **PJPEG-S1 渐进式 JPEG（2026-12-02 收官）**：图片三件套最后
  一块占位——`jpegdec.h` 扩 SOF2 多扫描（光谱选择＋逐次逼
  近：DC 首扫/精修、AC 首扫/精修＋EOBRUN、restart 跨扫描；
  系数先累积进 6 MiB 缓冲、全扫描收齐后统一反量化＋IDCT
  走既有转换；基线路径逐字未动、基线集复跑 17/17 零回归）。
  宿主对拍先行：渐进集 **11/11**（4:4:4/4:2:2/4:2:0/灰度/奇
  数尺寸/restart 渐进 518 标记/真照片转渐进，MAE 0.15–0.61、
  max ≤5；中途截断渐进 rc=6 如实落占位）。**DC 精修「补码
  位追加 vs 符号-幅值」两变体同码差分定案**（后者 MAE 约
  2 倍、q50 FAIL；AC 修正则确为符号-幅值，两者不对称）。
  客机自检向量 3→4、开机 pass=4；web 模式 PASS：受控页第
  三图 demo-prog.jpg（909 B、驱动宿主侧先验所服字节含
  FFC2）`jpg=120x80 result=ok`＋四象限对拍。30 模式 **30 有
  效 PASS**（批内 VM 换代杀于 19/30、工具链按既定流程恢
  复＋UI 复建逐字节一致后断点续跑；https 遇出口 CA 三度
  轮换、刷新根束后单跑 PASS）、门禁不变、字库未动；UI 构
  建 38,090,056 B／MD5 f30ebf60…。**无新包**（商店仍 23
  包）。浏览器现行边界：http＋https（TLS 1.3＋1.2、双锚）、
  无 JS、CSS 仅 CSS-S1 子集，图片 PNG＋JPEG（基线＋渐进）
  ＋GIF（首帧）。残余：**算术编码仍不支持**、多帧动画未做
  （只首帧静图）。细节见 CHECKPOINT.md PJPEG-S1 节。
- **COOKIE-S1 浏览器 Cookie（2026-12-02 收官）**：浏览器从无
  状态变有会话——RFC 6265 子集 Cookie 罐（≤64 条、单条
  ≤1KB、最旧淘汰；Domain 后缀/Path 前缀匹配、Max-Age 优先
  Expires、Secure 只走 https、HttpOnly 仅记录）。三条取页
  路径统一收发：http 路径的 web 代理此前不透传 Cookie，本
  步改通（逐字转发＋Set-Cookie 全量回传、代理自身不存
  罐）；https 在客机 TLS 内自理。罐进 persist kv 新键
  "cookies" 落盘（只存最新后缀合 KV 预算），起始页加
  「清除 Cookie · 当前 N 条」入口（真清＋落盘同步）。
  cookies 模式四启全过：/sticky 首访下发二访回显、过期双
  路（Max-Age=0＋过去 Expires）二访不带、Secure 在 http
  不发 https 必发（宿主双日志对拍）、重启 `UI LOAD
  cookies n=3` 落盘实证、清除后 n=0 亦落盘。31 模式 **31
  有效 PASS**（https 批内无裁决单跑复核、含 example.com
  零回归）、门禁不变、字库未动（零新字形）；UI 构建
  38,100,560 B／MD5 abaf6fb2…。**无新包**（商店仍 23
  包）。残余：**无第三方 cookie 策略区分**（无 SameSite）、
  **无 Cookie 编辑界面**（仅一键全清）、无 PSL/前缀校验、
  过期惰性淘汰。细节见 CHECKPOINT.md COOKIE-S1 节。
- **FORMS-S1 浏览器表单（2026-12-02 收官）**：浏览器从只读
  变可写——解析 form/input（text/password 掩码/hidden/
  submit/checkbox）/textarea/select，控件进文档流自占
  widget 行、点按命中矩形；输入框复用地址栏键盘通道编辑
  （ASCII、字段间可切换、Enter 只结束编辑不隐式提交）；
  提交按 method 走 urlencoded（空格 +、%XX、中文 UTF-8
  百分号）：GET 拼 query、POST 作 body（http 代理新增
  do_POST 透传、https 隧道内同支持），301/302/303 后
  POST 降 GET，hidden 原样带、checkbox 勾选按规则带值。
  forms 模式三腿全过：GET 搜索（站点日志原始 query 逐字
  对拍，含空格/&/中文 hidden 值）、POST 登录（原始 body
  逐字＋Set-Cookie auth＋302 欢迎页＋直访受保护页仍已登
  录，与 COOKIE-S1 串成闭环）、错密码回错误页且不带假
  cookie；example.com 零回归。32 模式 **32 有效 PASS**
  （https 批内因换代四度轮换出口 CA 无裁决、刷新根束快
  照后单跑 PASS，与本步无关、如实记）；门禁不变；字库
  960→961（仅末尾追加「词」、旧字形全表零变化）；UI 构
  建 38,116,320 B／MD5 42a138ed…。**无新包**（商店仍 23
  包）。残余：**select 不可交互**（只读渲染首选项＋明标
  不支持、提交带默认值）、**无文件上传**、**无 JS 表单
  验证**、radio 近似 checkbox、body 上限 1024B。细节见
  CHECKPOINT.md FORMS-S1 节。
- **WEB-S3 浏览器搜索入口（2026-12-02 收官）**：起始页加
  真搜索框（占位明标引擎名）＋预置词 chip（天气／Alex
  Phone OS），地址栏智能判定（含空格或无点号→搜索、
  余者按 URL，规则明标）；三路共用 web_search 漏斗
  （urlenc 编码→引擎 URL→导航）。**选型实测裁决**：
  DDG html／Lite 均被本出口风控挑战（202／403）淘汰，
  **Bing 入选写死**；其 ck/a 结果链接靠 JS 跳转，客机
  在 web_navigate 解包 u=a1<base64> 真目标直达。连带：
  tls 请求行改 HTTP/1.0（本栈无 de-chunk、Bing 对 1.0
  回 close-delimited）；**修真挂死 bug**——Bing 页尾
  `<div style="display:none" \">` 的悬挂引号使属性遍
  历器在 '>' 处零进展死循环，web_attr 两处加守卫。
  search 模式四腿全过（中文 chip 编码标记逐字、地址
  栏搜索与宿主同刻取页标题子序列 4/5、点第一条结果
  解包落地标题对拍、判定两分支＋example.com 零回归）。
  33 模式 **33 有效 PASS**（https/search 批内因换代轮
  换出口 CA、刷新根束后单跑 PASS）；门禁不变；字库未
  动；UI 构建 38,120,576 B／MD5 5437ae41…。**无新包**
  （商店仍 23 包）。残余：**引擎写死一家、无切换
  UI**；中文任意词仍无键盘输入（靠 chip 与页面表单，
  待 IME）；unwrap 只认 Bing u=a1 形；Bing 对本出口
  有快速重复 tarpit（模式带 55s 冷却、约 5–7 分钟）。
  细节见 CHECKPOINT.md WEB-S3 节。

## 必须等真机的验收（并行线不冒充）
- P4：真触控（多点/惯性/手势在真电容屏上的手感与坐标标定）、真屏后端（DSI 面板＋
  Adreno 替换 virtio-gpu）、高刷、锁屏与电源键联动。
- P6：真机安装与冷启持久化实测、公网 OTA 式更新全链（下载→验签→recovery 写入→回滚）。
- PERSIST：真机闪存（eMMC/UFS）驱动与掉电一致性实测（QEMU 口径的提交/压实语义已验，见 PERSIST-S1）。
- TIME：真机 RTC 与基带/网络时间（QEMU 口径的代理校时已验，见 TIME-S1；无网/无 RTC 时的基准行为待真机定）。
- P2/P3/P7/P8 全部真机验收点不变，仍以 P1 真机点亮为前置。

- **CSS-S8 媒体查询求值（2026-12-05 收官，@media 条件
  真求值）**：css_media_query 整段重写为真求值器
  css_media_applies（@media 块与 link media 同引擎）：
  类型 all/screen 命中、已知非屏类型不命中、未知类型
  毒化整条为假；only 忽略、not 对整条 alternative 取
  反；and 链、逗号或（括号/引号感知切分）；特性仅
  width/height 六形＋orientation；长度 px/em/rem
  （MQ 初始字号 16px）/pt/vw/vh；**未知特性毒化判
  假、带 not 不许误真**（prefers-color-scheme、
  min-resolution 等）；range 语法与 or 链不支持判
  假；嵌套 @media 递归复合。视口口径明标：1008×
  2032 CSS px、portrait、DPR 1、**只按初始视口静态
  求值、无 resize 重算**。新计数 mqhit/mqmiss 入
  UI WEB css 行；css3 断言按新口径更新（mqhit=1
  mqmiss=1）。css8 模式三腿：受控页十带逐带像素全
  合（双断点夹 1008 的 max/min-width 各命中/不命中、
  portrait、and 链＋not、嵌套、逗号或靠 min-height、
  未知特性全假、link media 取/跳各一；mqhit=7
  mqmiss=7、泄漏色 0）；维基门户负例对拍（rules=
  128、mqhit=1 mqmiss=25、FLEX=0——max-width:768px
  块在 1008 宽正确不命中，命中 1 条为 min-width:
  720px 块）；OpenBSD 零回归＋正例（rules=48＝原
  47 零丢失＋min-width:57em 块真命中净增 1、nav/
  callout 像素全过）。**50 模式 45 PASS＋5 环境单
  列**（css4 仅 OpenBSD 表空回窗、同构建 css3/
  css6/css7/css8 同页 PASS 旁证；search/live/
  nettiles/sattiles 出口窗两轮无判定）；窗口内 VM
  一度换代打断回归链，replay 自补工具链、根束刷新
  （恒 121 根仅第 120 号）后续跑收官。门禁不变；
  字库未动；UI 构建 39,337,536 B／MD5 ac58ba07…。
  **无新包**（商店仍 23 包）。残余：无 resize 重
  算、range/or 链不支持、未知特性全判假、MQ 内
  em/rem 按 16px 与页面根字号两套基准并存（规范
  口径）。细节见 CHECKPOINT.md CSS-S8 节。

- **CSS-S9 网格布局（2026-12-05 收官，display:grid
  子集）**：沿 CSS-S7 三件套（影子量测扫描＋脱流帧
  ＋关闭解算）实现 grid 引擎：模板双轴 px/%/fr/
  auto/repeat 五形＋minmax 两端归约、gap 双轴、放
  置四阶段（双轴显式→列锁定→行锁定→行优先自动
  流）、列解算 固定→%→auto→fr 分余量（min-content
  下限）、行高＝模板/内容最高、justify/align-items
  四值。css9 模式六腿：受控四腿几何与手算逐值全
  等（fr 等分 300×3、repeat＋gap 轨道 100/220/100/
  220、跨列 span 410＋自动流换行、行跨拉伸 130、
  %＋fr 200/500/100＋居中对齐、auto 列 152/76、
  fr 行 210、minmax 轨道 254/346）；OpenBSD 零回
  归（rules=48 维持）；go.dev 探针如实记未命中
  （其样式表宿主核实含 13 处 display:grid，客机三
  度未载完该页）。**51 模式 46 PASS＋5 环境单列**
  （https/search/ime/table/css8 全为真页出口窗逐
  个复核定性，table/css8 受控腿复跑全过、css8 同
  日单跑全 PASS）。链中两度 VM 换代打断、replay
  自补工具链后续跑。门禁不变；字库未动；UI 构建
  39,358,480 B／MD5 6f09ae2f…。**无新包**（商店仍
  23 包）。残余：auto-flow 只有 row、跨行/跨列项
  不撑轨道、justify/align-content 不解算、具名线
  与 grid-area 不支持（**→GRID-S2 已销账，见文末
  GRID-S2 条**）、% gap 不解算。**布局三件
  套＋表格＋grid 至此齐全。**细节见 CHECKPOINT.md
  CSS-S9 节。

- **WS-S1 WebSocket（2026-12-05 收官，RFC 6455
  客户端子集＋JS API 子集，JS-S3 残余销账）**：
  ui.c 新 WS 引擎＋jsrun.c 新 PhoneWebSocket 类；
  双路都走 web 代理 CONNECT 隧道——ws 明文走 TCP
  引擎槽非阻塞增量、wss 走独立 tls_conn（握手同
  步、JSF https 串行先例）；握手 Accept 校验、分
  片重组、ping→pong、close 握手、发送必掩码；连
  接 ≤2、单消息 ≤64KiB（超限 close 1009）。JS
  API：构造/readyState/send/close/on* 四事件＋
  addEventListener、页面卸载关连接；**二进制帧
  转 base64 字符串交付（明标）**、子协议不协商。
  ws 模式全腿 PASS：onopen、服务端推帧双路交付、
  echo 逐字、二进制 base64、close 1000、夹具实
  证客机 pong、死口 onerror＋close 1006；wss 腿
  握手＋echo＋close 1000 全过（测试 PKI 链口径）。
  本步定罪修复 tls cfg 栈悬空一处（cfg 移进连接
  结构体）。**52 模式 51 PASS＋1 环境单列**
  （search，Bing 出口窗同族）。窗口内 VM 两度换
  代、工具链按流程恢复、根束两度刷新（恒 121 根
  仅第 120 号）。门禁不变；字库未动；UI 构建
  39,375,632 B／MD5 c0c2d16e…。**无新包**（商店仍
  23 包）。残余：无 Blob/ArrayBuffer、bufferedAmount、
  removeEventListener、permessage-deflate；wss 握
  手同步阻塞泵。**脚本网络面（fetch/XHR/WebSocket）
  至此齐全。**细节见 CHECKPOINT.md WS-S1 节。
- **FORMS-S2 表单补完（2026-12-05 收官，select
  可交互＋radio 组语义，FORMS-S1 明标缺口销账）**：
  select 解析全 option（value/selected/disabled、
  value 缺省取文本）、点击弹下拉（8 行可见＋拖拽
  滚动、disabled 行不选、选后回显）、JS value/
  selectedIndex 读写＋点选发 change、提交按
  name=value；radio 独立类型同 name 组单选互斥
  （点选/JS checked 均联动清组友、已选项重点不
  重发 change、只交选中项）；disabled 全类型真
  禁用（不聚焦不提交）、readonly 可聚焦不改值。
  **新 forms2 模式全腿 PASS**（下拉展开/滚动/点
  选/change 计数/JS 三写读回/两腿提交 body 与站
  点日志逐字节对拍）；forms 模式零回归全 PASS
  （顺手修测试站 /login 一处 parse_qs 笔误）。
  真页旁证：Wikipedia 门户页实载出真 radio 组
  （amount×8＋monthly×2）；select 真页证据未单
  独取到、如实记。**53 模式 52 PASS＋1 环境单
  列**（search，Bing 出口窗同族）。链中 VM 换
  代一次、断点续跑＋根束刷新（恒 121 根仅第
  120 号）后 https 转 PASS。门禁不变；字库未
  动；UI 构建 39,384,144 B／MD5 68e4dbfc…。
  **无新包**（商店仍 23 包）。残余：multiple
  按单选、选项池 96 上限、无 options 集合 API、
  下拉无键盘导航。**表单明标缺口至此全销账。**
  细节见 CHECKPOINT.md FORMS-S2 节。
- **TLS-S4 并发 TLS 连接（2026-12-05 收官，TCP-S2
  明标残余「https 图仍串行」销账）**：TLS 串行路
  径全局缓冲对象化（tls_xport：tcpi/rx_off/
  block/stage 48KiB/raw 18KiB/app 16KiB/conn 全
  挂连接对象；tls.h 握手状态本就在 tls_conn 内）；
  新并发引擎 TLS_PAR_N=4（与 TCP 4 槽对齐、每
  会话另备 256KiB 响应缓冲），相位机 tcp→
  CONNECT 隧道→握手→协同读，3xx ≤3 跳重入队、
  完成走同一 web_split_response（Set-Cookie 同
  路收割）；图片/外部 CSS/外部脚本三消费者接入
  （标记仍按文档序）。**附带密码学加速**：P-256
  mulmod 改 Barrett 约化（标量乘 36.6→1.25ms、
  fuzz 90 万例与旧实现全等）、RSA modexp 改
  Montgomery 乘法（对 python pow 30/30）；原生
  全握手 217→94ms、客机握手 ~650→~100ms。
  **新 tlspar 模式全腿 PASS**：本地 PKI 4 图页
  （各 300ms 宿主延迟）TLS 1.2 fetch **720ms**、
  1.3 **535ms**，同构建串行基线 1727/1489ms →
  **2.41×/2.81×**；宿主日志实证 4 图峰值同时在
  飞；4/4 图像素精确；混合页（https 表+2 图+
  脚本）全走引擎；并发下错 CA 仍拒（err=cert、
  好图照载）。**56 模式 47 PASS＋9 环境单列**
  （css3/4/6/7/8/9＝出口对 openbsd 走 TLS 直通、
  真 LE 新层级链与 TLS-S2 期验证器名称匹配不
  合、本地腿全 PASS；flexprobe＝真门户页 CSS
  漂移；nettiles/sattiles＝出口图块拉取；search
  ＝Bing 漂移）。新发现既有缺陷单列待修：
  web_split_response 的 Content-Length 扫描大小
  写敏感且未锚定行首，遇小写响应头＋
  access-control-expose-headers 值内含
  "Content-Length" 时误钳 body=0（串行/引擎同
  病、非本步引入）——**已由 HTTP-S1 销账
  （2026-12-05），见下 HTTP-S1 条**。门禁不变；字库未动；UI 构
  建 39,394,432 B。残余：握手在相位转换内阻塞
  执行（~100ms/连接）、无会话复用、引擎仅
  GET、JSF 的 https fetch/XHR 仍串行（**已由
  JSF-S2 销账，见下 JSF-S2 条**）、加载器相
  位间不重叠（混合页并发只在同类资源内成立）。
  细节见 CHECKPOINT.md TLS-S4 节。
- **HTTP-S1 响应头解析修复（2026-12-05 收官，
  TLS-S4 明标既有缺陷销账）**：web_split_response
  的 Content-Length 裸字节扫描（大小写敏感、未
  锚行首）改逐行锚定＋web_ci_word 大小写不敏感
  匹配，与 Location/Set-Cookie 同口径；钳制语
  义不变。复刻端点先行定罪（测试站 /ats.html
  全小写头＋expose 值含 "Content-Length"、修复
  前客机 bytes=0/title 空实锤），新 http1 模式
  三腿 PASS（串行文档 244B 对拍、引擎图 314B
  像素对上、http 回归无恙）。同函数审计：其余
  头已合规、Transfer-Encoding 不解析（HTTP/1.0
  口径）；http_get_at 有孪生扫描、本步只记不修
  （服务端为自家商店后端、明标待收编）。**57
  模式 47 PASS＋10 环境单列**（css3/4/6/7/8/9
  ＋table＋flexprobe＝真页腿 tls err=cert 出口
  呈现链族、本地腿全 PASS；search＝Bing 族；
  ime＝长跑中客机自动锁屏无裁决、组词腿在案
  全过）；链中两次 VM 换代、根束刷新后 https
  复跑转 PASS。门禁不变；字库未动；UI 构建
  39,394,448 B。细节见 CHECKPOINT.md HTTP-S1
  节。
- **JSF-S2 脚本 https 并发（2026-12-06 收官，
  TLS-S4 明标残余「JSF 的 https fetch/XHR 仍
  串行独占」销账）**：TLS-S4 引擎的传输层析出
  pump 可驱动的 tls_sess_launch/step（完成政策
  留消费者），引擎补 POST（串行路同形）；JSF
  的 https 作业各占一个 tls_pool 会话、每 pass
  推进一步，JSF_MAX 2→4 与 TCP/TLS 槽对齐，
  http/https 可同飞、失败只失败该请求。顺手
  定罪修复 JS-S3 潜伏 bug：js_net_take 先翻在
  飞态再交引擎，旧串行路遇第二个 https 请求
  直接吞掉（Promise 永不结算）——加
  js_net_peek 改 peek 先行、能接纳才 take。
  **新 jspar 模式全腿 PASS**：本地 PKI 页脚本
  同发 3 fetch＋1 XHR（各 300ms 延迟）批窗
  TLS 1.2 **0.95–1.03s**／1.3 **0.90–0.91s**、
  夹具峰值 4/4 在飞、四 body 对拍＋POST 回显；
  串行基线构建同测 2.26/1.97s → **2.2–2.4×**；
  混合腿 2 http＋2 https 同飞全对拍；错证腿
  err=cert 进 .catch、同批三好腿不受扰。
  **58 模式 49 PASS＋9 环境单列**（css3/4/6/
  7/8/9＋flexprobe＝真页腿出口呈现链/页面漂
  移族、本地腿全 PASS；search＝Bing 族；
  ime＝组词腿在案全过、长跑无裁决；https/
  table 批内无裁决系换代后根束陈旧、刷新复
  建后单跑 PASS）；链中 VM 两度换代、工具链
  两度按既定流程恢复。门禁不变；字库未动；
  UI 构建 39,394,416 B。残余：握手在 step 内
  阻塞（~100ms/连接）、无会话复用、引擎
  POST 受 2048B 请求缓冲约束。细节见
  CHECKPOINT.md JSF-S2 节。
- **IMPORT-S1 CSS @import 取表（2026-12-06 收官，
  CSS-S3 明标残余「@import 不取」销账）**：@import
  目标与 link 表共用 extcss 登记/取表/应用机器
  （style 块的在解析期登记、已取回表的由
  css_scan_imports 扫前导段登记、web_css_load 多
  轮取表至前沿穷尽）；应用在重排重解析的语句位
  置就地递归——导入规则排在导入者自身规则之前
  入表、同特异度导入者胜，级联序合规范。有效
  性：只认前导语句段（前置只许 @charset）、
  @media 内无效；尾随媒体列表按 CSS-S8 求值、
  不命中登记 status=skip 永不取（link media 同
  口径），layer/supports 判不命中。防护：导入
  计入 ≤3 表/页＋单表 ≤64KiB＋池 192KiB 合并
  上限、链深 ≤3 跳、applying 标记断循环导入、
  相对 URL 按导入表自身基址逐层解析、同 URL
  只取一次。**新 imp 模式六腿全 PASS**（link 表
  导入＋共享选择器导入者胜、style 链式两层＋逐
  层基址、a↔b 循环不挂死且双规则落地、规则后
  @import 只计数且站点日志实证零请求、print
  skip／screen 条件真取、https 表经 TLS-S4 引
  擎导入第二张 https 表）。**59 模式 51 PASS＋
  8 环境单列**（css3/4/6/7/8/9＋flexprobe＝真
  页腿出口呈现链 err=cert 族、本地腿全 PASS；
  search＝Bing 族）；链中 VM 一度换代、工具链
  按既定流程恢复＋根束刷新后断点续跑，table/
  ws 复跑转 PASS。门禁不变；字库未动；UI 构
  建 39,398,528 B。残余：layer/supports 条件不
  解、3 表上限下真页深层链式表仍可缺席、重复
  导入规则重复入表（级联等价）。细节见
  CHECKPOINT.md IMPORT-S1 节。
- **TLS-S5 ChaCha20-Poly1305 套件（2026-12-06 收官）**：`tls.h`
  新写 RFC 8439 ChaCha20＋Poly1305 AEAD 接入 TLS 1.3 套件
  **0x1303**（记录层按套件分发、密钥调度与 AES 同路）；ClientHello
  顺序 0x1301→0x1303→0x1302→0xC02F→0xC02B（AES-128-GCM 居首、
  ChaCha 先于 AES-256-GCM、与 Firefox 同序，注释在案）。宿主
  对拍全绿（独立参考实现锚 RFC 三组向量＋随机 95 例逐字节全等
  ＋openssl 强制腿协商 0x1303／回落 0x1301）；客机新 chacha
  模式五腿 PASS（页面/图片/fetch 全 0x1303、篡改密文必拒、
  AES-only 回落正常），自检 9→10 项。60 模式 51 PASS＋9 环境
  单列（css 真页 err=cert 族 7＋search Bing 族＋ws 真站 wss
  族，本地腿全过），门禁不变；UI 构建 39,400,864 B／MD5
  2bc0c7aa…。**无新包**（商店仍 23 包）。残余：TLS 1.2 的
  ChaCha 套件 0xCCA8 未做【已由 TLS-S7 销账，见文末 TLS-S7 条】；无 0-RTT/ALPN/会话恢复【其后已由 TLS-S6 销账，见文末 TLS-S6 条】、根束快照
  须随出口代际刷新。细节见 CHECKPOINT.md TLS-S5 节。**TLS-S3
  残余「无 ChaCha（0x1303）」至此销账。**

- **FETCH-S1 fetch API 补完（2026-12-06 收官，JS-S3 残余
  「无 Headers/FormData/AbortController」销账）**：jsrun.c 新写
  Headers 类（构造三形/get/set/has/append/delete/forEach、
  fetch 与 XHR 共用、请求侧真发线上、响应侧 Response.headers
  可读）、FormData（append/get/getAll/has/delete＋multipart/
  form-data 规范编码发送）、AbortController/AbortSignal
  （abort 真取消在飞请求、Promise 以 AbortError 拒绝、不占
  槽位）；fetch(url,{method,headers,body}) 支持自定义方法与
  字符串/FormData body；XHR 补 setRequestHeader/
  getResponseHeader/getAllResponseHeaders。ui.c 引擎泛化
  （web_build_req3、js_net_desc/tls_pjob/jsf_job 扩
  method/hdrs/ctype、响应头块捕获、js_host_net_cancel）。
  新 jsfetch 模式全腿 PASS（Headers 单元、PUT＋自定义头
  回显逐字节、FormData 服务端字段序对拍、XHR 头合并回显、
  慢端点 abort 后快速 AbortError＋后续请求照常；截图
  parallel-jsfetch-page.png）。63 模式回归 **55 PASS＋8
  环境单列**（css3/css4/css6/css7/css8/css9＋table＋
  flexprobe，与 MAIL-S3 同集：本地腿全过、真页腿出口呈现
  链 tls err=cert/proto）。门禁全过（默认构建 MD5 不变、
  s8 diff 零、字库未动）；UI 构建 39,451,456 B／MD5
  025fb8ef…。**无新包**（商店仍 23 包）。途中：VM 换代
  杀链一次（工具链按既定流程恢复、出口 CA 轮换致根束
  刷新复建）；自家代理夹具日志格式回归一处已定罪修复
  （WEB 行误加方法令牌、与驱动断言格式不符，波及
  web/nettiles/sattiles，改回 `WEB <url> status=…` 后三者
  单跑全 PASS）；ws 模式批内 FAIL 定案为驱动一次性检查
  与串口落盘的竞态（客机侧 msg/lst 双标记同突发实证、
  单跑 PASS，非客机回归）。残余：无 Request 类、无流式
  body；字符串 body 的 Content-Type 沿用引擎 urlencoded
  默认（非浏览器 text/plain）；XHR 无 abort/timeout【**→
  XHR-S1 已销账（2026-12-08），见文末 XHR-S1 条**】、
  open 第三参接受但忽略（恒异步）；getAllResponseHeaders
  回原始头块（不 lowercase/重排）；响应头块上限 4096 B
  截断明标；signal 仅 fetch、每 signal 最多看 8 请求；
  Headers 上限 24 条目/名 64 B/值 512 B、FormData 上限
  32 条目（超限响亮失败不截断）。细节见 CHECKPOINT.md
  FETCH-S1 节。

- **MARGIN-S1 margin 折叠（2026-12-07 收官，CSS-S2 残余
  「无 margin 折叠」销账）**：按 CSS 2.1 §8.3.1 子集实现
  真折叠——引擎 16 基础间距保留、仅 margin 分量折叠
  （collapse＝正部取大＋负部取小：同正 max、同负 min、
  混合代数和；padding/border 分量永不折叠）。兄弟折叠
  用前块「有效下 margin」；父子穿透：无 border/padding
  分隔、高 auto、普通流内父子间首子 mt 链式合并（整链
  盒共用上缘、经帧 thru 记账＋etop 钳位实现）、末子 mb
  穿透父 mb；空块自折叠（mt 与 mb 互折、无行无子无
  边框/填充时）。不折叠面写明：浮动/绝对定位（旧加法
  消耗 pending 不变）、flex/grid 子项与容器子元素、
  浮动/脱流帧子元素、clear 元素、表格单元格（状态
  保存/恢复为界；表格外框 margin 参与折叠但不入链
  段）；根元素 html/body 本引擎无帧无 margin 入流、
  规则真空满足（首版误以帧 0 为根帧拦截 join、DBG 定
  罪撤销）；overflow 引擎不解析不作触发面。实现：
  web_block_open_gap 统一两打开点＋pending/链段三元组
  ＋帧 ebm/last_ebm 传播＋串口 `UI MGN fold/join/thru`
  计数标记。新 mgn 模式四页全腿 PASS（兄弟三符号
  46/−8/34、父子顶穿透 gap 56＋上缘重合/边框阻断 43/
  负链 36、底穿透 60、空块自折 42、浮动加法 66 与 abs
  中性 31 反例；计数 fold=12 join=3 thru=4；基线旧几何
  先录后改逐值对拍）。既有腿影响仅 css2 一处：css2a
  inner mb12/w50 mt10 折叠后 w50 上移 10（盒 260→250、
  行 266→256、outer 高 214→204），三 expect＋两像素采样
  已更新、新旧标记对拍存 state/margin-s1/css2-*-markers
  .txt，css2b/css2c 逐项不变。64 模式回归 **56 PASS＋8
  环境单列**（css3/css4/css6/css7/css8/css9/flexprobe 真
  页腿 tls err=cert＋search Bing fetch −2，与 FETCH-S1
  同集同裁；table 本轮单跑 PASS）、零未解释 FAIL；途中
  VM 三度换代（工具链三度恢复、根束两度刷新、回归断
  点续跑）。门禁全过（默认构建 MD5 不变、s8 diff 零、
  字库未动）；UI 构建 39,453,536 B／MD5 a2f34020…。
  **无新包**（商店仍 23 包）。残余：首子前有裸文本时
  该首子走加法（保守少折叠）；穿透链毒化后已入链段
  thru 不回滚（etop 钳位兜底）；abs 居中介消耗兄弟
  margin 为既有行为；inline-block/行内盒 margin 不参
  与折叠；单元格内折叠不跨格。细节见 CHECKPOINT.md
  MARGIN-S1 节。

- **TLS-S6 会话恢复（2026-12-07 收官，TLS-S3 残余
  「无会话恢复」销账）**：TLS 1.3 收存 NewSessionTicket
  （PSK＝res_master 经 Expand-Label "resumption" 派生）
  按 (host, 端口) 缓存、再连带 psk_key_exchange_modes
  ＋pre_shared_key 恢复，只提供 psk_dhe_ke（ECDHE 照
  常、保前向保密）；TLS 1.2 顺带 session-id 复用
  （echo 全等＋缓存 master 才走 abbreviated、sid
  300 s TTL）。binder 两处 RFC 口径定案修复：恢复型
  PSK 的 binder_key label 为 "res binder"（§7.1）、
  partial 转录哈希长度字段按 binders 已就位的全长
  口径（§4.2.11.2）——初版被 s_server 拒、抓包＋
  python 复算＋s_client 真值对拍后修复。安全口径：
  键精确命中才 offer（SNI 一致性由此保证）；**领用
  一刷一用**（offer 即消耗内存＋kv 条目，并发引擎同
  host 只有首个握手领到、余者全握手，无竞态）；过
  期双查（领用＋发送前）；落盘走凭据同区 kv 键
  "tlstix"（明文口径同邮箱密码/TOTP、已明示）。
  验收：宿主 6 条 resume 腿全过（1.3 双套件恢复、
  篡改/过期回落、1.2 恢复/回落）；客机新 resume 模
  式 PASS——时延对拍 full 95/57/129 ms 对 resumed
  55/27/29 ms（恒快 2–4.4 倍）、服务端 session_
  reused 双侧实证、换端口不 offer、服务端重启清票
  据自动回落、1.2 abbreviated（两连接一份 Certifi-
  cate）、跨重启落盘恢复（tlstix n=3）、时钟同步真
  实时间后过期条目不 offer（客机时钟为 epoch 基＋
  elapsed 不读 RTC、RTC 拨钟口径已证伪换 /time 同
  步）。夹具教训：s_server 单连接串行饿死并发引擎
  第二握手——带图腿改线程版 python TLS 服务器
  （state/tls-s6/tls_server.py）。65 模式回归 **56
  PASS＋9 环境单列**（css3/css4/css6/css7/css8/
  css9/flexprobe 真页腿 err=cert＋search＋ime 终局
  Bing 搜索腿；途中 VM 两度换代、工具链两度恢复、
  根束刷新后 https 复验 PASS、断点续跑）。门禁全
  过（默认构建 MD5 不变、字库未动）；UI 构建
  39,461,888 B／MD5 97e2e5ba…。**无新包**（商店仍
  23 包）。残余：无 0-RTT；缓存 6＋6 条目、单 host
  一条；1.2 ChaCha 0xCCA8 未做不变。细节见
  CHECKPOINT.md TLS-S6 节。

- **HTTP11-S1 HTTP/1.1 与 chunked（2026-12-07 收官，HTTP-S1 审计残余销账）**：请求六处构造统一升 HTTP/1.1＋Host 完备＋明示 `Connection: close`；chunked 真解码进 `web_split_response` 公共路径（串行／并发引擎／JSF 三路同享、串口 `UI WEB chunked body=<n>`），CL 与 chunked 并存时 chunked 胜出（RFC 9112 §6.3），四路读取完成判定改 framing 驱动、不再靠关连接定界。**连接复用不做（明标口径）**：每取一连接，服务端回 keep-alive 由 framing 判定收齐即主动关（夹具 120 s 保持实测 0.04 s 关闭）。新 http11 模式六腿全 PASS（本地 PKI TLS 夹具 chunked 文档 245 B 逐字节对拍＋chunked 图 313 B 像素对＋JSF fetch chunked JSON＋CL 老端点零回归＋代理中继 http chunked 页/图）；真页 chunked 证据未取到、如实标夹具级（Bing/DDG/Cloudflare HEAD 均不回 chunked）。66 模式回归 **55 PASS＋11 环境单列**（css3/4/6/7/8/9＋table＋flexprobe 真页 err=cert、nettiles/sattiles 上游图块 301、persist2 标记时序；jsnet/ws/gifanim/https/mail3/ime/search 单跑转 PASS）。门禁全过（默认构建 MD5 不变、s8 diff 零、字库未动）；UI 构建 39,464,016 B／MD5 eba78030…。**无新包**（商店仍 23 包）。残余：keep-alive 连接池未做【**→CONN-S1 已销账（2026-12-07），见文末 CONN-S1 条**】；http_get_at 与 WS CONNECT 保留 HTTP/1.0（受控路径明标）。细节见 CHECKPOINT.md HTTP11-S1 节。

- **GRID-S2 网格具名线与模板区域（2026-12-07 收官，CSS-S9 残余销账）**：模板双轴 `[name]` 具名线（repeat 展开随轨复制）、放置延迟解析 web_gref（线名/序号 `name N`/`span 名` 计划期对线名表＋区域矩形解算，解析序＝精确线名→区域起止线→`<name>-start`/`-end` 线，数值组合语义与 CSS-S9 严格一致）、grid-template-areas 矩阵解析（矩形校验、非矩形整条无效、`"none"` 合法空值、行列扩展容器）、区域隐含具名线并入线名表、grid-area 数值/命名/混合三形与命名长手。新 grid2 模式四腿全 PASS（具名线双轴、areas 经典五区＋隐含线骑乘、非矩形无效回落自动流、三线同名序号/span 名、grid-area 三形），几何与手算逐值全等＋像素全对。67 模式回归 **58 PASS＋9 环境单列**（css3/4/6/7/8/9＋table＋flexprobe 真页腿经出口 `tls err=cert`——同轮 example.com 已通、出口按主机链差异、本地腿全过且 css9 本地四腿与收官值逐值全等；search Bing 出口族；途中 VM 两度换代、工具链按既定流程恢复、根束两度刷新仅第 120 号出口 CA 变，nettiles/sattiles/https/ime/mail3 复跑转 PASS）。门禁全过（默认构建 MD5 不变、s8 diff 零、字库未动、无 aarch64 QEMU 残留）；UI 构建 39,475,312 B／MD5 a2b658ae…。**无新包**（商店仍 23 包）。残余：每线至多 2 名、名长 ≤15、区域 ≤12、名字按小写化形态匹配、span 名不认区域名本身、序号越界取最后匹配线。细节见 CHECKPOINT.md GRID-S2 节。

- **IME-S2 输入法自学习与联想（2026-12-07 收官，IME-S1 残余「无用户词/词频学习」销账）**：学习表落 persist 新 kv 键 `imelearn`（ver=1、每条 {u32 id（bit31=词/低位词表下标，清=单字/音节字全局下标）, u16 count}，**容量 128 条满淘汰最低频**（同频淘汰最靠后）、count 饱和 999、每次 commit 写穿、开机校验恢复）；排序 key＝**基线位 − min(count,12)**（每次选中恰升 1 位、封顶 12 位不冲掉全部基础序，同 key 已学习优先、全同分保持语料序，空表与 IME-S1 逐字节同序）。联想：commit 耗尽组合串后以末字为触发字、候选栏给 600 词表中以该字开头的全部双字词（同学习重排），**仅点选上屏**、点选后以其末字再接龙一轮；任意键先消联想再走 IME-S1 原行为（IME-S1 提交字经宿主核对全无联想、零回归有据）。设置→存储区「输入法学习 <n> 条」＋「清除输入法学习记录」按钮（清表＋kv_del 墓碑、无盘不提供）。新 ime2 模式三启全 PASS：shi「始」基线第 12 位连选 7 次→第 5 位（12−7 逐位对拍、前五名不动）、重启读回仍第 5 位；中国→国家/国际/国内、点国家→家庭、单字中→中国/中心/中央/中学，笔记全文逐字节「中国国家家庭中中国」；清除后回基线、再启墓碑持久。68 模式回归 **60 PASS＋8 环境单列**（css3/4/6/7/8/9 真页腿各恰 1 处 err=cert 本地腿全过、flexprobe 门户页腿、search Bing 出口族；途中 VM 两度换代、工具链两度恢复、根束刷新仅第 120 号出口 CA 变，persist/https/ime/table/css6/7/8 复跑转 PASS，chacha/mail3 单跑 PASS）。门禁全过（默认构建 MD5 不变、s8 diff 零、字库未动）；UI 构建 39,477,520 B／MD5 774cbbed…。**无新包**（商店仍 23 包）。残余：仅全拼、无自造词（只调序不收新词）、联想仅 600 词表单步接龙非整句预测、学习 128 条/升位封顶 12 位、无盘仅会话内。细节见 CHECKPOINT.md IME-S2 节。

- **CONN-S1 连接复用（2026-12-07 收官，HTTP11-S1 残余「连接复用留待后续步评估」销账）**：同页同源连接池——池键 (TLS 与否， host 名， 端口）（127.0.0.1 与 localhost 不串池）、**无独立连接数、停泊直接占 TCP 4 槽之一**、无空槽 LRU 驱逐；入池须 framing 精确完备＋无 `Connection: close` 头＋TLS 无解密残留＋TCP 无 FIN/RST；五处请求构造器统一改明示 `Connection: keep-alive`；停泊记录带 g_tcp_gen 代际校验防踩、认领即消费防同批重复认领。失效自愈两形：使用时发现（写失败/首读 EOF 且 0 字节已收）自动新开重发一次、**仅 GET**（串口 `pool heal` 标记），认领前已察觉（FIN 已被泵处理）静默丢弃死停泊后新开；POST 永不自动重发。TLS 复用＝整条通道停泊，优先级 **池命中＞TLS-S6 票据恢复＞全握手**；明文/TLS 串行/TLS 引擎三类停泊统一登记驱逐，导航经 js_host_net_reset 清池。试跑定罪并修复「死停泊饿死槽位」真 bug（对端闲置 FIN 后记录只忘不关、TC 槽 state=2 永久占位——cpool_reap_slot 按代际真关回收）。新 conn 模式六腿全 PASS（池/基线双构建）：https 7 请求 **5 连接 vs 基线 7**、http 7 请求 **4 连接 vs 基线 7**、时延腿回环粒度内持平 0.90s（如实标、收益在连接数与握手轮次）、自愈腿 conn 号更替实证、POST 不重发裁决表双形、跨源三图三连接不串池。69 模式回归 **61 PASS＋8 环境单列**（css3/4/6/7/9 本地腿全过仅 OpenBSD 腿 err=cert、css8/flexprobe Wikipedia 出口呈现族、search Bing 出口族；途中 VM 三度换代、工具链三度恢复、根束刷新仅第 120 号出口 CA 变，https/ime/table 复跑转 PASS、mail3 单跑 rc=0）。门禁全过（默认构建 MD5 不变、s8 diff 零、字库未动、无 aarch64 QEMU 残留）；UI 构建 39,487,936 B／MD5 19ff079f…。**无新包**（商店仍 23 包）。残余：池与 TCP 4 槽共享无按源配额、自愈仅 GET 且限 0 字节已收、http_get_at 与 WS 不入池、无 HTTP/2 与预热预取、跨页不保活（页面级清池、口径明标）。细节见 CHECKPOINT.md CONN-S1 节。

- **HIST-S1 浏览器历史与书签（2026-12-08 收官）**：盘点定案——会话前进/后退栈既有且语义完整（g_web_hist[10]、新导航截断前进项）**不重做只验收**；持久历史与书签从零补齐：历史 40 条 newest-first（URL＋标题＋时间戳、与 newest 同 URL 去重刷新）、书签 20 条，落盘新 kv 键 webhist/webbmk（双限：条数＋8192B 序列化预算，历史先到先淘汰最旧、书签满额响亮拒绝不静默丢）；记录钩子只挂 200 落地（重定向中间跳与失败页不入）。UI：地址栏缩宽让出星钮（☆/★ 切换收藏）＋菜单钮，菜单浮层与历史/收藏列表视图（标题＋URL＋时间、点行回访、收藏行内删除、历史整表清空），起始页加两行入口，列表可拖动滚动；「签」缺字库→全程用「收藏」同词、**字库零改动**。新 hist 模式三启全腿 PASS（截断语义、302 去重、404 不入、重启读回、删除/清空持久）。70 模式回归 **60 PASS＋10 环境单列**（css3/4/6/7/8/9＋flexprobe 真页腿各恰 1 处 err=cert 本地腿全过、table 真页腿出口呈现族、ime 末腿 Bing 标记、search Bing 族；途中 VM 两度换代、工具链两度恢复、根束刷新后 https/ws 单跑转 PASS、mail3 单跑 rc=0、persist2 重试 PASS）。门禁全过（默认构建 MD5 不变、s8 diff 零、字库未动、无 aarch64 QEMU 残留）；UI 构建 39,494,432 B／MD5 c51d4f75…。**无新包**（商店仍 23 包）。残余：历史无按条删除/搜索、书签无文件夹/排序、时间戳为客机时钟帧。细节见 CHECKPOINT.md HIST-S1 节。

- **STYLE-S1 getComputedStyle 扩容（2026-12-08 收官，JS-S4 残余「仅三项」销账）**：盘点定案——旧三项实为 color/background-color/font-size（任务书所记 display/visibility/opacity 与代码不符、以代码为准）。`dom_computed` 在祖先链行走中跟踪包含块宽度（公式与布局同源），扩至级联真算全集三十余项：font-weight、display、visibility、opacity、width/height 已用值（% 按包含块解算、块填充＝包含块宽、行内收缩宽与 auto 高如实报 `"auto"`）、margin/padding 简写＋四长手（负值保真）、position/float/clear/text-align、line-height（报引擎实际行高、口径明标）、z-index、text-decoration、letter-spacing、border-width/color、top/right/bottom/left；颜色 `rgb()` 串、长度 `"Npx"` 串；引擎未算的属性仍回 ""（font-family 夹具实证）不编造。PhoneStyle 补同集读写对（含缺失的 fontSize），JS 活写六项写后 computed 即见新值。新 style 模式八组断言首跑全过（期望全按同一级联规则宿主手算）；js4 旧腿 gcs5 改 `getPropertyValue("margin-top")="0px"`＋新增 gcs5b。71 模式回归 **60 PASS＋11 环境单列**（css3/4/6/7/8/9＋table＋flexprobe 真页腿各恰 1 处 `tls err=cert` 本地腿全过、nettiles/sattiles 瓦片在途实证但出口吞吐窗口内 900s 超时、search Bing 出口族；途中 VM 两度换代、工具链两度恢复、根束两度刷新仅第 120 号出口 CA 变，https/ws/ime 复跑转 PASS、mail3 单跑 rc=0）。门禁全过（默认构建 MD5 不变、s8 diff 零、字库未动、无 aarch64 QEMU 残留）；UI 构建 39,504,944 B／MD5 2a8a6ec5…。**无新包**（商店仍 23 包）。残余：伪元素参数不处理、未算属性回 ""、行内收缩宽/auto 高报 "auto"、line-height 报实际行高。细节见 CHECKPOINT.md STYLE-S1 节。

- **XHR-S1 XHR 补完（2026-12-08 收官，FETCH-S1 残余「XHR 无 abort/timeout」销账）**：全在 jsrun.c（ui.c 零改动、取消通路按请求 id 与 fetch 共用）。abort()：排队/在飞时置 abort_pending、共用 js_tick 排空真释放引擎作业、以 -2 哨兵结算走 onabort；readyState 口径按浏览器——事件内 4、跑完回落 0，其余状态调用无副作用。timeout 属性：自 send() 计时、新排空以 -4 哨兵结算走 ontimeout（0＝不限、负值钳 0 明标）。responseType：""/text 时 response 镜像 responseText；"json" 时 response 为解析值（空/坏/失败一律 null、onload 照常）、responseText 读 ""（浏览器抛错的替代口径、明标）；blob 等其余值接受赋值按 text。withCredentials 接受赋值、无行为差异（全请求同走浏览器 Cookie 罐、明标）。新 jsxhr 模式六腿首跑全 PASS（json 对象对拍、jsonbad null、blob 文本回落、慢端点 abort rs=4→0 且无 onerror＋后续请求照常、timeout 实测 dt=805 ms 且 load/err 双不触发；截图 parallel-jsxhr-page.png）。72 模式回归 **63 PASS＋9 环境单列**（css3/4/6/7/8/9 真页腿各恰 1 处 err=cert 本地腿全过、table err=proto、flexprobe 门户腿、search Bing 族；途中 VM 两度换代、工具链两度恢复、根束两度刷新仅第 120 号出口 CA 变，https/ws/mgn 单跑转 PASS、mail3 单跑 rc=0）。门禁全过（默认构建 MD5 不变、s8 diff 零、字库未动、无 aarch64 QEMU 残留）；UI 构建 39,507,184 B／MD5 a43aaf18…。**无新包**（商店仍 23 包）。残余：无 onloadend/进度事件、responseType 仅三值有效、fetch 侧无 timeout（AbortController 覆盖）。细节见 CHECKPOINT.md XHR-S1 节。

- **GIF-S2 相册多帧 GIF 播放（2026-12-08 收官，GIFANIM-S1/SAVEIMG-S1 残余「相册存图只显首帧」销账）**：只动 ui.c（相册为内置应用、非 .apkg、无升版发布）。`img_decode_saved` 的 GIF 支先走 GIFANIM-S1 的 `gifdec_decode_frames`（disposal/延时钳制/loop 语义同口径、不另起一套），帧全量合成进既有 gal_px（零新分配、预算 1024×1024 像素跨帧累计）；≥2 帧建动画（`UI GAL anim frames=<f> loop=<l>`），超预算 capped=1＋回落静态首帧明标、单帧/失败回落旧路径逐字不变。**播放口径**：打开自动播放、点按图片横向中段暂停/继续（「已暂停」药丸标、恢复计满当前帧延时），左/右段仍翻页、删图判定在先，切图/删图自动停播复位；帧推进挂主循环心跳（仅相册页、与 web_anim_tick 同构：一遍至多一帧、无追赶、推进保亮屏）。新 gifgal 模式首跑全腿 PASS＋链内复验 PASS（双时刻 frame=1/3 像素对拍绿场数字 2/黄场数字 4、暂停 2.6s 双截图逐点全等、恢复再推进、单帧 GIF 静态、800×600×3 帧超限 capped 静态红首帧）。73 模式回归 **63 PASS＋10 环境单列**（css3/4/6/7/8/9＋flexprobe 真页腿 err=cert 本地腿全过、nettiles/sattiles 真图块上游、search Bing 族；途中 VM 两度换代、工具链两度恢复、根束两度刷新仅第 120 号出口 CA 变，live/https/ime 续跑转 PASS、ws 单跑 PASS、mail3 单跑 rc=0）。门禁全过（默认构建 MD5 不变、s8 diff 零、字库未动、无 aarch64 QEMU 残留）；UI 构建 39,509,488 B／MD5 35cc8e95…。**无新包**（商店仍 23 包）。残余：帧全量预合成（≤32 帧、总像素 ≤1024×1024 超限静态）、无帧号/进度显示、内嵌壁纸区无动画、无 APNG/WebP。细节见 CHECKPOINT.md GIF-S2 节。

- **TAB-S1 浏览器多标签页（2026-12-08 收官）**：只动 ui.c（diff 对基线纯增量＋1 行替换、只进 BUILD_UI 路径）。模型：活全局恒描述当前标签、`struct web_tab` 槽位（前进后退栈 10 条＋url/addr/title/err/state/scroll）为其快照，离开存、进入恢复；**页面活状态（DOM/JS）不保活、切换按 URL 重载**（连接池/会话恢复使重载便宜、JS 天然不跨标签泄漏，口径明标不冒充全保活）。标签条进页眉行替换居中标题（chip 宽随数收缩、当前高亮、当前 chip 右端 44px 关闭区绘「×」、文案回落 标题→URL→「起始页」）；**上限 6**、满时 `UI TAB full` 明示拒绝；关当前由右邻（或左邻）接管、关最后一个重置为空白起始页（恒 ≥1）；标签不落盘。新 tabs 模式首跑全腿 PASS＋收尾复跑 PASS（三标签各访一页切换正确、滚动恢复 600→661、各栈独立且前进栈存活、JS 全局不泄漏、关中间/关当前/关唯一/开满 6 拒第 7 全验）。74 模式回归 **65 PASS＋9 环境单列**（css3/4/6/7/8/9＋table＋flexprobe 真页腿 err=cert 本地腿全过——宿主探针实测 openbsd 为出口透传真实 LE 链、wikipedia/example 为出口重签链，属呈现链方差同族；ws 的 addEventListener 腿为 hist-s1/import-s1 两轮同形间歇腿、本轮 3 连败单列观察、与本步代码零交叠；途中 VM 两度换代、replay 自恢复工具链、根束刷新仅第 121 号出口 CA 变，https/search/ime 刷新后转 PASS、mail3 单跑 rc=0）。门禁全过（默认构建 MD5 不变、s8 diff 零、字库未动、无 aarch64 QEMU 残留）；UI 构建 39,513,744 B／MD5 922b378a…。**无新包**（商店仍 23 包）。残余：活状态不保活【TAB-S2 已销账】、标签不落盘、无拖拽排序/关闭撤销、上限 6 受页眉宽约束。细节见 CHECKPOINT.md TAB-S1 节。
- **DL-S1 浏览器文件下载（2026-12-09 收官）**：盘点实测改前无下载通路（二进制直导航被当 HTML 解析成 180 行乱码、attachment 响应被当文本页渲染、且 http 路径下 web-proxy 丢 Content-Disposition 头）。实现只进 BUILD_UI（ui.c＋web-proxy 补透传一行）：web_split_response 解析 Content-Type/Content-Disposition；web_load_m 对重定向后**最终响应**判定——disposition=attachment 或非 HTML 类型→下载，无类型→照旧成页；链接点击与地址栏同漏斗同口径。落地复用 MAIL-S3 的 att_store 与 ATT 区（单件 ≤64 KiB、共 8 件、与邮件附件同居文件应用附件类目、不另起存储）；命名 disposition filename=→URL 末段（%XX 解码）→download.bin，清洗路径字符；同名插 -1…-9 改名永不覆盖；超限/空/满/同名尽在落盘前预检明示失败（UI DL fail why=…）、整件不落无半截。反馈：成功走新通知态（状态 4）绿字「已下载 <name> · 见文件应用」＋地址栏恢复原页、不记持久历史；失败走错误态红字分因文案。新 dl 模式首跑全腿 PASS＋最终构建链内复验 PASS（点链下载 dl.bin 逐字节对拍、/report 取 disposition 名 report-dl.txt、重下得 dl-1.bin、100,000 B 超限拒落、HTML 页零误判、文件应用三件在列、宿主盘面 KV 回放＋区域字节全等闭环）。75 模式回归 **67 PASS＋8 环境单列、零未解释 FAIL**（css3/4/6/7/8/9＋flexprobe 真页腿 err=cert 本地腿全过、search 实时结果漂移——均历轮同族；途中 VM 两度换代杀链、工具链两度按既定流程恢复、根束刷新一次仅本地 CA 变，live/https/ime/table 刷新后转 PASS、tabs 批内两败第三跑全绿、mail3 单跑 rc=0）。门禁全过（默认构建 MD5 不变、s8 带参真跑 diff 零、字库未动、无 QEMU 残留）；UI 构建 39,518,368 B／MD5 6d4f2cc5…。**无新包**（商店仍 23 包）。残余：64 KiB/8 件与附件共用配额、filename* 不支持、text/plain 直导航转下载（任务书口径）、无进度/续传、通知不落盘。细节见 CHECKPOINT.md DL-S1 节。
- **TLS-S7 TLS 1.2 ChaCha 套件（2026-12-09 收官，TLS-S5 残余「TLS 1.2 的 ChaCha 套件 0xCCA8 未做」销账）**：`tls.h` 接入 RFC 7905 双套件 **0xCCA8/0xCCA9**（复用 TLS-S5 的 ChaCha/Poly 本体不重写；PRF/密钥扩展与既有 1.2 同路、仅记录层换 AEAD 与 key block 切分：88 字节＝32/32/12/12）。ClientHello 1.2 组内口径：ChaCha 对领先 GCM（本栈无 AES 硬件、ChaCha 为最廉软件 AEAD，与 0x1303 压 0x1302 同理），GCM 留后供只讲 AES-GCM 的服务端回落。**关键定罪**：初版按「4 字节盐‖序号」构造 nonce，宿主自洽对拍全过、真 openssl 互通必 bad_record_mac——中继抓包＋keylog 对拍实证 RFC 7905 真形为 **12 字节固定 IV⊕序号**（与 1.3 同构），改后全通；教训：自洽对拍不代替互通。宿主全套 ALL HOST TESTS PASS（rec12 线形独立构造逐字节对拍、强制 0xCCA8/0xCCA9/回落 0xC02F 三腿、TLS-S6 resume 1.2 两腿零回归）；客机新 cha12 模式全腿 PASS（RSA 页＋双图全 0xCCA8/ver=1.2、EC 页 0xCCA9、篡改 server Finished 必拒 tls err=proto、GCM-only 回落 0xC02F）。连带：https 模式两处写死的 1.2 套件期望随协商偏好变更更新（默认套件夹具改协商 CCA8/CCA9、接受两值并注释在案）。76 模式回归 **65 PASS＋11 环境单列、零未解释 FAIL**（css3/4/6/7/8/9＋flexprobe 真页 err=cert 族、nettiles/sattiles 瓦片上游部分计数、live 上游 429、ws 已知间歇 message 腿观察列；途中 VM 三度换代、工具链一度手动清华源恢复两度 replay 自恢复、根束每代刷新仅本地 CA 变）。门禁全过（默认构建 MD5 不变、s8 带参真跑 diff 零、字库未动、无 aarch64 QEMU 残留、longos-419 未动）；UI 构建 MD5 b0ca6550…（根束代际轮换后的最终构建），存 state/tls-s7/Image-tls-s7-final。**无新包**（商店仍 23 包）。残余：TLS 无 0-RTT/ALPN 不变。细节见 CHECKPOINT.md TLS-S7 节。
- **DNS-S2 客机直连 DNS（2026-12-09 收官，NET-S1 挂账「DNS 在本沙箱未验通」销账）**：只进 BUILD_UI（ui.c）。NET-S1 的最小 A 查询探针（固定 txid/单次 6 秒/无缓存、真实取页全靠宿主代理解析）升级为生产解析器：旋转 txid＋问题段回显双重校验、两尝试（1.2s/2s）、8 条缓存（正答按 TTL 钳 3600s、负缓存 30s）、CNAME 追随 depth≤2、AAAA 不查；浏览器串行取页路与商店路对命名主机先问解析器，失败带 `UI DNS fallback` 标记有声回落代理，IP 字面量不解析（夹具口径不变）。本地 dns2 模式 PASS（沙箱 UDP 被封、本机只验回落面：fail→fallback→neghit、页面照常）。**备用机复验全过**（无 UDP 限制）：夹具构建五腿（直解/缓存 hit/CNAME/badtxid/NXDOMAIN 回落，夹具 DNS 日志恰 4 查询）＋生产构建真域名 example.com 直解 172.66.147.243→直连取页 200/577B、商店直解取 INDEX 200/n=23；同机 https 真页 err=cert 一腿如实记（呈现链/根束快照方差、不影响 DNS 裁决）。77 模式回归 **70 PASS＋7 环境单列、零未解释 FAIL**（css3/4/6/7/8/9 真页腿 err=cert 本地腿全过、flexprobe 真门户内容漂移；mail3 单跑 rc=0；途中两任代理接力、双跑抢 QMP 已杀一树改单跑、VM 三度换代、工具链两度手动清华源恢复、根束两度刷新仅本地 CA 变）。门禁全过（默认构建 MD5 不变、s8 带参真跑 diff 零、字库未动、无 aarch64 QEMU 残留、longos-419 未动）；UI 构建 39,524,640 B／MD5 5d1e0aca…，存 state/dns-s2/Image-dns-s2-final。**无新包**（商店仍 23 包）。残余：并行引擎仍走代理（仅串行路与商店路接解析器）、缓存 8 条不落盘、备用机 https 真页一腿未解。细节见 CHECKPOINT.md DNS-S2 节。
- **DNS-S3 解析器接入并发引擎（2026-12-09 收官，DNS-S2 残余「并行引擎仍走代理」销账）**：只进 BUILD_UI（ui.c）。共用助手 dns_engine_route 把 DNS-S2 规则接进 TLS 并发引擎（https 图/表）、plain 取图引擎与 JSF（http＋https，https 经共享 TLS transport 继承）：命名主机先解析直连、解析失败/直连 connect 失败各带一次 `UI DNS fallback` 标记回落代理、握手失败永不回落；请求形式随 route 切 origin/绝对形式、连接池认领与 park 按 via 对齐；同批同 host 解析只发一次（launch 串行扫描＋同步解析器＋缓存的构造性合并，口径落注释）。SNI/证书校验名恒为 URL 原名、与拨号 IP 解耦（错名证书专腿实证仍拒）。本地 dns3 模式 PASS（沙箱封 UDP 只验回落面：H1 六标记、H2 CONNECT＋tls ok）；**备用机复验四腿全过**（无代理进程下多图页 http/https 引擎直连、localhost 全程首批恰 1 查询、错名证书 err=cert 不回落、JSF 双 fetch 骑缓存）。78 模式回归 **67 PASS＋11 环境单列、零未解释 FAIL**（真页 err=cert 族/真页腿/ime 超时吞裁决/mail3 单跑 rc=0；途中 VM 两度换代、工具链两度清华源恢复）。门禁全过（默认构建 MD5 不变、s8 带参真跑 diff 零、字库未动、无 aarch64 QEMU 残留、longos-419 未动）；UI 构建 MD5 e3e0f1d1…，存 state/dns-s3/Image-dns-s3-final。**无新包**（商店仍 23 包）。残余：WS 引擎仍走代理（未点名）、缓存不落盘、备用机 https 真页一腿未解（原记）。细节见 CHECKPOINT.md DNS-S3 节。
- **DNS-S4 解析器接入 WebSocket 引擎（2026-12-09 收官，DNS-S3 残余「WS 引擎仍走代理」销账——DNS 接入最后一块）**：只进 BUILD_UI（ui.c）。`ws_start` 对命名主机先走 `dns_engine_route` 直连（ws 直拨、wss 直连后 TLS 握手、SNI/证书名恒原域名）；解析失败 marker 恰一次后回落代理、直连 rst/超时经 `ws_dns_fallback` 同口径回落、TLS 失败 `why=tls` 终局不回落；IP 字面量照旧走代理。本地 dns4 模式 PASS（沙箱封 UDP 只验回落面：fail/neghit 各一 marker、双 CONNECT 坐实）；**备用机复验三腿全过**（无代理进程下 ws/wss 命名主机直连回显、localhost 全程恰 1 次查询骑缓存、错名证书 wss 拒于 why=tls 不回落）。79 模式回归 **66 PASS＋13 环境单列、零未解释 FAIL**（DNS-S3 同族 11 条＋真瓦片服务 301/502 的 nettiles/sattiles；mail3 单跑 rc=0；途中 VM 两度换代、工具链两度清华源恢复）。门禁全过（默认构建 MD5 不变、s8 带参真跑 diff 零、字库未动、无 aarch64 QEMU 残留、longos-419 未动）；UI 构建 MD5 a4df154d…，存 state/dns-s4/Image-dns-s4-final。**无新包**（商店仍 23 包）。残余：缓存不落盘、备用机 https 真页一腿未解（原记）。**浏览器全部网络消费者至此均解析器优先，DNS 接入全线完工。** 细节见 CHECKPOINT.md DNS-S4 节。
- **IPV6-S1 IPv6 双栈基础（2026-12-09 收官，NET-S1 起「无 IPv6」明标残余开账销账第一步）**：只进 BUILD_UI（ui.c）。链路：EtherType 0x86DD 分流＋放行 33:33:* 组播帧；地址口径——链路本地 fe80::/64 恒有（EUI-64 IID）、全局至多一个 SLAAC（RA 前缀 A 标志＋/64＋同一 IID、RA 源即默认路由器、RDNSS 学习 DNS），net6_ensure 懒启动有界等 RA（2.5s）；ICMPv6 Echo 应答＋ping6 客户端、NS 应答/NA 捕获/RS 发/RA 收、NDP 单条缓存。传输：UDP over v6（伪头校验和强制）；TCP over v6 与 TCP-S2 状态机共用（槽加族标志与 v6 端点、tcp6_connect 孪生、引擎原语仍 v4）。DNS AAAA 与 A 侧逐行同构孪生（qtype 28 独立查询、同款校验环/CNAME 追随/TTL 钳 3600/负缓存 30s/独立 4 条缓存；服务器口径：RDNSS 优先→slirp 时 fec0::3→否则如实 fail）。浏览器：`http://[v6]/` 字面直拨 TCP6 不回落代理；命名主机 **A 优先**（A 无果才 AAAA 直连、再无果才打原有一次 fallback 标记；Happy Eyeballs 不做明标）。修三个真 bug：NDP 报文 hop limit 须 255（slirp 不答 RS 真因）、icmp6_send 静态缓冲被嵌套 NS 覆写（ping6 实发第二条 NS、「slirp 不答 echo」误判随之推翻）、fec0::3 常量少 2 元素（备用机无 RDNSS 才暴露）。验收三环境分列：本地 slirp ipv6 模式 PASS（字面腿 TCP6 取页 200、ping6 路由器 ok、AAAA 环境性 fail）；新 ipv6peer 虚拟对端模式 PASS（三腿全正面：A NODATA→AAAA→TCP6 取页零 fallback、字面腿、ping6 echo 往返、AAAA 正面裁决）；备用机 SPARE IPV6 PASS（ll/SLAAC/ping6/v4 真解析全过，AAAA 环境单列——libslirp v6 DNS 无 IPv6 上游、查询真发零回包 pcap 在案）。81 模式回归 **70 PASS＋11 环境单列、零未解释 FAIL**（https/search/ime/css3/css4/css6/css7/css8/css9/table/flexprobe 真页出口方差族；cha12/dns2/dns3/dns4 批跑被孤儿夹具污染、单跑全 PASS 覆盖；途中 VM 三度换代、工具链三度清华源恢复、QEMU 包 .18→.20 注记在 CHECKPOINT）。门禁全过（默认构建 MD5 不变、s8 带参真跑 diff 零、字库 1350 字形未动、无 aarch64 QEMU 残留、longos-419 未动）；UI 构建 MD5 7c2f38b2…，存 state/ipv6-s1/Image-ipv6-s1-final。**无新包**（商店仍 23 包）。残余：三并发引擎/WS 不走 v6/AAAA、https 命名主机不走 AAAA 与 `https://[v6]/` 不特殊处理、v6 子资源走 v4 引擎、v6 连接不入池、AAAA 缓存仅会话、无 Happy Eyeballs、真公网 AAAA-over-v6 未验（双 slirp 环境 v6 DNS 上游均不可用）。**NET-S1「无 IPv6」残余销账为「双栈基础已立、引擎面待续」。** 细节见 CHECKPOINT.md IPV6-S1 节。
- **IPV6-S2 引擎面 v6 接续（2026-12-10 收官，IPV6-S1 残余 ①②③④ 销账）**：只进 BUILD_UI（ui.c＋tls.h）。统一路由助手 `dns_engine_route6`（A 优先→AAAA→一次 fallback 标记走代理；字面直拨不回落）＋`tcp_xstart6` 孪生，接进 plain/JSF/TLS 三并发引擎、串行 TLS（tls_https_get 路由前移到池 claim 前）与 WS 引擎；连接池键方括号感知、`via` 扩三态（2=v6 直连）、TLS park 记开连接族（pfam）claim 须同族——v6 连接入池、跨族不串池；字面页子资源同族直连。tls.h 新增 `tls_parse_ip6`＋iPAddress SAN 匹配（`https://[v6]/` 可验字面证书）。夹具 ipv6-peer.py 扩 S2 服务（8133 keep-alive/8132 WS 回显/8443·8444·8445 MemoryBIO TLS；证书须按宾客 BUILTIN_EPOCH 时钟签 2025→2035 有效期，首签起期过晚被判未生效实证）。新 ipv6eng 模式九腿全 PASS 且全程零 fallback 标记（plain 命名/字面多图、JSF 双 fetch、池 5 图落 4 连接＋双 pool hit、TLS 引擎 AAAA 多图、错名证书 err=cert 终局、IP SAN 字面 https、WS 三腿分两页——每页 WS 记录上限 2 为 WS-S1 既有设计）。82 模式回归 **71 PASS＋11 环境单列、零未解释 FAIL**（单列与 S1 同名单、逐条单跑签名在案；dns2/dns3/dns4 计数断言不破、ipv6/ipv6peer 复跑 PASS；途中 VM 三度换代、工具链三度恢复、重构建 MD5 复现验证）。门禁全过（默认构建 MD5 不变、s8 带参真跑 diff 零、字库 1350 字形未动、无 aarch64 QEMU 残留、longos-419 未动）；UI 构建 39,547,552 B／MD5 51d40dbd…，存 state/ipv6-s2/Image-ipv6-s2-final。**无新包**（商店仍 23 包）。残余：AAAA 缓存仅会话、无 Happy Eyeballs、真公网 AAAA-over-v6 未验（S1 ⑤⑥⑦ 沿留）；新观察：JS 层每页 WS 记录上限 2 且仅页面销毁释放（WS 线自家后续步）。**IPV6 线：双栈基础＋引擎面全通（对端环境口径）。** 细节见 CHECKPOINT.md IPV6-S2 节。
- **WEBP-S1 WebP 有损解码（2026-12-10 收官）**：只进 BUILD_UI。新增独立头文件 `webpdec.h`（与 png/jpeg/gif 三解码器同构：整数-only、统一错误码、1024×1024 上限）：RIFF/WEBP 容器扫描＋VP8 帧头/段/滤波头/量化/概率更新全解析、宏块模式＋系数解码（布尔算术解码器）、iDCT/WHT 重建、simple＋complex 双型环路滤波（整帧后按 MB 光栅序原地滤、与参考流式调度等价）、fancy 色度上采样（默认；另备 simple 点采样开关）。接入点：浏览器 `web_img_decode` 按 RIFF/WEBP 魔数分发 fmt=4（串口 `webp=` 标记）、相册 `img_decode_saved` fmt=4 分支、存图校验放行 fmt≤4、`img_fmt_name` 加 webp、开机 `UI WEBP selftest pass=3 fail=0`（三向量、JPEG 同款容差）。**对拍**：宿主 21 正样本（PIL 生成＋libvpx 夹具，含段映射/双滤波型/sharpness/2·4·8 令牌分区）对 PIL RGB：MAE ≤0.004、max ≤10（非零尾系参考 YUV→RGB 抖动、本实现按口径不做）；手工拼流单系数扫描（双模式×16 位置×6 值）＋稠密多块拼流对 libwebp 解码 Y 平面**逐像素零差**；4 负样本错误码全对。**关键 bug 一桩（盘点级教训）**：初版对拍密纹理样本 MAE 16–36、呈「高频抹平」状，逐项排除布尔解码器/概率表/量化表/模式/重建后，最终以自拼 VP8 码流＋插桩 libwebp 双向定位：VP8 iDCT 的 `MUL1(x)` 真定义是 `((x*20091)>>16) + x`（常数 1.30656），初版转写漏掉 `+x` 只剩 0.30656——DC 路径不经此常数故纯色/渐变样本全过、AC 能量被衰减约 4 倍；一行修复后全对拍归零。客机新 webp 模式 PASS（selftest 3/3、webp=160x100 标记、四象限像素、存图 fmt=webp、重启后相册区解码 160x100＋颜色在场扫描）。83 模式回归 **72 PASS＋11 环境单列、零未解释 FAIL**（单列与 IPV6-S2 同名单、逐条单跑签名在案；webp/dom3 批跑假阴经单跑裁定转 PASS、mail3 历轮同判；裁定轮末 VM 换代抹工具链、恢复后重构建 MD5 复现再补裁 flexprobe）。门禁全过（默认构建 MD5 `07ff86ac…` 不变、s8 带参真跑 diff 零、字库未动、无新字）；UI 构建 MD5 `452495c9…`，存 state/webp-s1/Image-webp-s1-final。**残余（如实标）**：VP8L 无损、ALPH alpha（带 ALPH 的流仅解 VP8 主图、alpha 通道忽略）、动图 WebP（ANIM/ANMF 回 E_UNSUP 进占位）、EXIF/XMP/ICCP 跳过不解析；VP8X 仅简单位流（动画标志拒绝）；YUV→RGB 不做抖动（与参考差 ≤10/通道、MAE ≤0.004 实测口径）；libwebp 静态图编码器不按 config 出多令牌分区，多分区覆盖由 libvpx 夹具承担。**无新包**（商店仍 23 包）。细节见 CHECKPOINT.md WEBP-S1 节。
- **WEBP-S2 WebP 无损＋透明（2026-12-10 收官，WEBP-S1 残余 ①VP8L ②ALPH 销账）**：只进 BUILD_UI（webpdec.h 扩 VP8L＋ALPH 节、ui.c 接线）。VP8L 全解码（五通道 Huffman、LZ77 平面距离映射、颜色缓存、meta 分组≤32、四变换、ARGB 输出；流序 ABNF 7.3）；ALPH 两路（comp=0 原始/comp=1 无头 VP8L 流取绿通道、filter 0–3 解滤波）；容器全块扫描分发（VP8L 优先、VP8+ALPH 先解 alpha、动画仍 E_UNSUP、EXIF/XMP 跳过）；新入口 decode_rgba8888（原样）/decode_bg（565＋调用方底色复合），浏览器与相册同传底色 (13,17,38) 同口径合成（PNG 白底为既有口径差异明记）。**对拍**：宿主 35/35——21 VP8L 对 PIL RGBA **全通道逐像素零差**、9 ALPH（PIL 3＋手工构造 6 覆盖 comp/filter 组合）**alpha 精确**＋RGB MAE≤0.007/max≤4、5 负样本码全对（动图恰 4）；S1 电池复跑仅 neg lossless 由期望 E_UNSUP 变 rc=0（功能落地）。原型先行（精选 30/30＋随机 fuzz 60/60 零差），**关键语义**：普通码 max_symbol 是码长 token 计数非条目数（libwebp 源码实证、规范散文不给语义），定案全录 state/webp-s2/debug/PROTO-FINDINGS.md。客机 webp2 模式 PASS（双自检 3/3、无损象限精确、alpha 三段复合实测中段 (24,109,33) 对预测 (24,111,37)/右段见底色、双图存图＋重启相册双解码；中途闲置锁屏经驱动 ensure_unlocked 恢复）。84 模式回归 **77 PASS＋7 环境单列、零未解释 FAIL**（css3/4/6/7/8/9/flexprobe 真页族；mail3/live 单跑裁定转 PASS；https/search/ime/table/nettiles/sattiles 本轮环境腿恰过）。**过程**：VM 两度换代（工具链两度清华源恢复、出口 CA 两度轮换→根束两度刷新），回归分跨三个仅根束不同的 UI 构建、本步代码逐字节相同，口径明记 CHECKPOINT 不冒充单构建。门禁全过（默认构建 MD5 `07ff86ac…` 不变、s8 带参真跑 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 39,582,624 B／MD5 `b850c4ec…`，存 state/webp-s2/Image-webp-s2-final。**残余**：动图 WebP、EXIF/XMP 跳过、YUV 不抖动、多分区 libvpx 夹具覆盖（S1 ③④⑤⑥ 沿留）；meta 分组上限 32；复合底色固定不随 CSS 背景。**图片格式全通：PNG/JPEG/GIF/WebP（有损＋无损＋透明）；余算术 JPEG、动图 WebP/APNG。无新包**（商店仍 23 包）。细节见 CHECKPOINT.md WEBP-S2 节。

- **ANIM-S1 动图补齐 APNG＋动图 WebP（2026-12-10 收官，WEBP-S2 残余③销账）**：只进 BUILD_UI（pngdec.h/webpdec.h 扩多帧节、ui.c 接线）。APNG：acTL/fcTL/fdAT、默认图计入动画按规范（首 fcTL 在 IDAT 前）、dispose 0/1/2＋blend source/over 规范 Porter-Duff 精确有理数、tRNS 三形（调色板/灰/RGB 全样本比较）、延时钳制与 loop 映射同 GIF 口径；动图 WebP：VP8X＋ANIM/ANMF（flags bit0=dispose/bit1=overwrite 实证定版、ANIM 背景色不绘制同 libwebp）、子图走既有 VP8/VP8L/ALPH、blend alpha 精确/颜色差 ≤1；静态入口对动图显首帧、超预算 TOOMANY＋capped 静态回落。浏览器与相册复用 GIF 帧调度/预合成/暂停（上限同 GIF：≤32 帧、总像素 ≤1024×1024 预算）。**对拍**：宿主 32/32——13 APNG 对独立规范合成器逐像素零差（PIL seek 的 lerp blend 分歧如实记、参考不用 PIL）、10 动图 WebP 对 PIL seek 无损零差/blend max≤1/有损 max=0、7 负样本码全对；既有电池 webp2 35/35、png 16/16、gifanim 10/10（webp S1 唯一 FAIL 为 neg lossless 旧账）。客机 anim 模式双启 PASS（自检 2/2、浏览器双图标记＋中心色推进实证、存图、相册 APNG frame=1/3 像素＋暂停/恢复、动图 WebP frame=2 像素）。85 模式回归 **74 PASS＋11 环境单列、零未解释 FAIL**（nettiles/sattiles/live/search＋css3/4/6/7/8/9/flexprobe 真页 err=cert 族；mail3/http11 单跑裁定转 PASS；途中 VM 两度换代、工具链两度恢复、根束两度刷新仅出口 CA 变，回归分跨三构建仅根束不同）。门禁全过（默认构建 MD5 `07ff86ac…` 不变、s8 带参真跑 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 39,593,280 B／MD5 `57cff793…`，存 state/anim-s1/Image-anim-s1-final。**残余**：帧全量预合成超限 capped（同 GIF）、WebP blend 差 ≤1、EXIF/XMP 跳过、YUV 不抖动、多分区 libvpx 覆盖沿留；算术编码 JPEG 仍未做。**图片格式全通含动图。无新包**（商店仍 23 包）。细节见 CHECKPOINT.md ANIM-S1 节。

- **STORAGE-S1 Web Storage（2026-12-11 收官）**：只进 BUILD_UI（ui.c host 引擎＋jsrun.c Storage exotic 类）。localStorage/sessionStorage 全套 API（getItem/setItem/removeItem/clear/key/length、命名属性直达、Object.keys 插入序、内置名不被同名 key 遮蔽、WebIDL argc 检查、ToString 口径、缺失/越界回 null）；origin=scheme://host[:port] 规范化（小写/剥 userinfo/默认端口删/IPv6 括号保留），非 http(s) 统一 `"opaque"` 桶明标。local 按 origin 隔离、全部 origin 存单个 kv key `webstore` 写穿落盘（开机 `UI LOAD webstore n=… origins=…`、畸形整表回滚、无盘仅 RAM）；session 按 (tab, origin) 隔离（web_tab sess_id 身份随标签走、同 tab 导航/切换保留、新 tab 空、关标签 sessdrop 清除、永不落盘重启全清、不做 duplicate-tab 复制）。配额每 bucket ≤4096 B 且 ≤64 条、local 全 origin 序列化 ≤8176 B，超限抛 Error（name=QuotaExceededError、code=22）且不改原状态、串口 quota marker。新 storage 模式双 origin 双启同盘全腿 PASS（phase1 25 项＋跨 origin 隔离＋新 tab session 空＋关 tab sessdrop＋boot2 双 origin 持久读回 session 清零）。86 模式回归 **78 PASS＋8 环境单列、零未解释 FAIL**（search Bing 漂移＋css3/4/6/7/8/9/flexprobe 真页 err=cert 族；mail3 单跑 rc=0；首轮漏跑 9 模式续跑补裁；途中 VM 两度换代、工具链两度恢复、根束两度刷新仅出口 CA 变，回归分跨三构建仅根束不同）。门禁全过（默认构建 MD5 `07ff86ac…` 不变、s8 带参真跑 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 39,604,256 B／MD5 `43cd6b01…`，存 state/storage-s1/Image-storage-s1-final。**无新包**（商店仍 23 包）。残余：配额 4 KiB/bucket（kv 约束取舍）、无 storage 事件、无 DOMException 类、key(n) wrap 未建模、U+0000 host 边界截断。细节见 CHECKPOINT.md STORAGE-S1 节。

- **CANVAS-S1 Canvas 2D 基础（2026-12-11 收官）**：只进 BUILD_UI（ui.c 表面/光栅化＋jsrun.c 上下文绑定，两侧只传 milli 定点整数）。`<canvas>` replaced-element 行布局（默认 300×150、CSS 显示尺寸/单轴比例/flex-grid 合成框、fallback 消费不渲染），straight-alpha RGBA8888 表面按 DOM node 键控（每页 ≤8 个、每维 ≤1024、共享 1M 像素池）跨 relayout/滚动保留，draw_browser 每帧合成、纯绘制经 dirty 标记 burst 后重绘。绘制：fillRect/strokeRect/clearRect（destination-out）、路径 moveTo/lineTo/arc/ellipse/rect/二次贝塞尔/三次贝塞尔/closePath/fill（nonzero＋evenodd）/stroke，4×4 超采样覆盖、圆头圆角；fillStyle/strokeStyle 颜色名/hex 三四六八位/rgb()/rgba() 双形＋百分比、非法忽略；lineWidth/globalAlpha/save/restore/translate/scale/rotate/transform/setTransform；fillText/strokeText/measureText（既有字库、font px＝em device px、align/baseline 全集、strokeText 膨胀带近似明标）；drawImage 三/五/九参（同页已解 img 或 canvas、最近邻、逆矩阵、自拷贝快照）。getContext 仅 '2d'（webgl 回 null）、width/height setter 清空位图＋重置状态。暂不做明标：渐变/图案、阴影、getImageData/toDataURL（不存在）、WebGL、Path2D、clip、非 source-over 合成；inline 近似 block、float 不 honoured。新 canvas 模式 PASS（16 项 API 自检＋组合图逐项像素断言：原点品红块定位、中心采样、不透明 ±3/alpha ±5；relayout 后表面保留、滚动 120px 内容 intact）。87 模式回归 **73 PASS＋14 环境单列、零未解释 FAIL**（css3/4/6/7/8/9/flexprobe/https 真页 err=cert、table wiki 真页、search/ime Bing 漂移、live wx 502、nettiles/sattiles 瓦片上游；mail3/persist2 单跑转 PASS；途中 VM 两度换代、工具链两度恢复、回归单构建）。门禁全过（默认构建 MD5 `07ff86ac…` 不变、s8 带参真跑 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 39,644,928 B／MD5 `4da2f57b…`，存 state/canvas-s1/Image-canvas-s1-final。**无新包**（商店仍 23 包）。细节见 CHECKPOINT.md CANVAS-S1 节。

- **CANVAS-S2 渐变/图案/像素读写/clip（2026-12-11 收官，CANVAS-S1 明标残余销账）**：只进 BUILD_UI（ui.c paint 描述符/光栅化＋jsrun.c 绑定，两侧只传 milli 定点整数）。线性/径向渐变＋addColorStop 可作 fill/strokeStyle，预乘 alpha 插值（透明红→不透明蓝中点 over 白 (128,128,255) 非紫实证）、无色标不绘制、径向二次方程取大根；createPattern(img/canvas, 四种 repeat) tile 锚 user 原点、未解码 img 回 null；clip() 多组路径求交（evenodd 支持、save/restore 正确、mask 按 node+version 同步）；getImageData/putImageData（脏矩形、负尺寸翻转、越界透明黑、put 免疫变换/clip）/createImageData＋ImageData 构造器（data 与像素缓冲同体）；toDataURL 恒 PNG（最小编码器、存储块 deflate 明标）＋toBlob 异步回调＋Blob 构造器（size/type/arrayBuffer/text/slice）。新 canvas2 模式 PASS（24 项 API 自检＋组合图逐项像素断言＋上传 PNG 宿主 PIL 解码对拍；stop_color 32 位溢出洗白一桩经像素断言定罪修复）。88 模式回归 **79 PASS＋9 环境单列、零未解释 FAIL**（search Bing 漂移＋css3/table/css4/css6/css7/css8/css9/flexprobe 真页 err=cert 族；mail3/ime 单跑转 PASS；途中 VM 多度换代、工具链多次恢复、根束多次刷新仅出口 CA 变，回归分跨仅根束不同的构建）。门禁全过（默认构建 MD5 `07ff86ac…` 不变、s8 带参真跑 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 39,669,104 B／MD5 `2a805e4c…`，存 state/canvas-s2/Image-canvas-s2-final。**残余**：阴影/WebGL/Path2D/非 source-over 合成未做；图案 setTransform 不生效；色标 ≤32、ImageData ≤2M 像素；PNG 无压缩。**无新包**（商店仍 23 包）。细节见 CHECKPOINT.md CANVAS-S2 节。

- **FETCH-S2 Request＋流式 body＋XHR 进度（2026-12-11 收官，FETCH-S1/XHR-S1 明标残余销账、JS-S3 残余清单清零）**：只进 BUILD_UI（jsrun.c＋ui.c JSF 引擎）。传输层真流式：引擎每 pump pass 只读增量扫描接收缓冲，头到即交付（fetch Promise 在头 resolve）、解码体字节随到随交（chunked 增量解帧含部分 chunk、CL/close 切片），重定向跳不流、最终响应才流，完成仍跑 split 收获 Cookie 后以 end 收尾；upload 进度 http 按对端 ACK、https 写完报全量明标。Request 类全套（url/method/live headers/body/bodyUsed/signal、text/json/arrayBuffer、clone 深拷贝、init 覆盖、GET 带 body/禁用方法/disturbed 源 throw），fetch(request[,init]) 等价、复用 reject；body 扩 ArrayBuffer/TypedArray/Blob、超限响亮失败。Response.body ReadableStream 子集（getReader/read {done,value}/cancel 真停引擎/releaseLock/locked、bodyUsed 互斥、text/json/arrayBuffer 流中 park 等全量、clone 仅已完成体、tee throw 明标；构造器 throw 但 instanceof 成立）。XHR onloadstart/onprogress（ProgressEvent loaded/total/lengthComputable）/onloadend、readyState 2→3→4、upload 进度事件。记录表 8→24/页。新 jsfetch2 模式 PASS（慢速夹具 stream.test 三片 700 ms 间隔＋tls /slowchunk，54 项检查全 ok：reader 首末块时差 ≥800 ms、头早于末块、cancel、XHR progress 11/22/34 与 34/34、upload 600/600、https 流）。89 模式回归 **80 PASS＋9 环境单列、零未解释 FAIL**（search Bing 漂移＋css3/table/css4/css6/css7/css8/css9/flexprobe 真页 err=cert 族；mail3/https/ws/nettiles/sattiles/live 单跑转 PASS；途中 VM 两度换代、工具链两度恢复、根束两度刷新仅出口 CA 变，回归分跨仅根束不同的三构建）。门禁全过（默认构建 MD5 `07ff86ac…` 不变、s8 带参真跑 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 39,688,976 B／MD5 `f1bc55ed…`，存 state/fetch-s2/Image-fetch-s2-final。**残余**：clone tee/BYOB/pipe 未做、https upload 无 ACK 流、XHR 无 addEventListener。**无新包**（商店仍 23 包）。细节见 CHECKPOINT.md FETCH-S2 节。

- **CSS-S10 动态伪类（2026-12-11 收官，CSS 线残余「无动态伪类」销账）**：只进 BUILD_UI（ui.c）。:active/:hover/:focus/:focus-within/:checked/:disabled/:enabled 全套：状态三节点（active/hover/focus）＋含动态规则页才付 relayout；选择器 dyn 位掩码双后端填充（DOM 全七位、祖先链匹配；流式首 parse 属性派生 checked/disabled/enabled 首屏生效）；press/release 通道与 tap 并行、按下样式先于 tap 绘制，触摸口径明记（按下即 hover、松开清 active 而 hover 保留至下次按下别处、拖滚清 active）；focus/checked 观察者收口全部焦点变化点，relayout 保编辑状态；控件作者 bg/border/color 绘制（:focus 边框、:disabled 灰显在控件本身可见）。新 css10 模式 PASS（press-and-hold 像素断言：active 红底＋body:active 祖先链、松开恢复 hover 黄字保留/按别处清除、focus 橙边框＋focus-within、失焦恢复、checked label 变色开/关、disabled 灰/enabled 绿首屏、JS 计数 checked=1/disabled=2/enabled=4/nothover=3）。90 模式回归 **79 PASS＋11 环境单列、零未解释 FAIL**（search Bing 漂移＋css3/table/css4/css6/css7/css8/css9/flexprobe/https/ime 真页 err=cert 族；mail3/hist 单跑转 PASS；途中 VM 两度换代、工具链两度恢复、根束刷新后 https 单跑 PASS 实证环境因，回归主体与最终构建仅根束不同）。门禁全过（默认构建 MD5 `07ff86ac…` 不变、s8 带参真跑 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 39,695,408 B／MD5 `a5bbe4c2…`，存 state/css-s10/Image-css-s10-final。**残余**：命中行内 x 不解析、流式首 parse 无触摸/焦点位、fieldset 禁用传播未做、:focus 只认字段/select、整页 relayout 无增量。**无新包**（商店仍 23 包）。细节见 CHECKPOINT.md CSS-S10 节。

- **MEDIA-S1 <audio> 元素（2026-12-12 收官）**：只进 BUILD_UI（ui.c/jsrun.c＋新 mediadec.c/mp3tab.h）。WAV（PCM 8/16/24/32、float 32/64、A/mu-law、EXTENSIBLE、任意声道下混）＋MP3 MPEG-1 Layer III 全解码（哈夫曼/反量化/MS+intensity/alias/IMDCT/多相合成/CBR/VBR/reservoir），规格常量表经 mpg123 源码包读出变换、provenance 在案；OGG/Opus/AAC/FLAC/MPEG-2/2.5 明标拒绝。宿主对拍 ffmpeg 12 夹具 corr≥0.999992、relRMSerr≤0.004。元素：controls 原生控件行（钮/进度/时间）、无 controls 不占行、`<source>` 首 src 胜、每页 ≤4 按 node 键控跨 relayout；全量下载后解码播放（非流式明记，源 ≤256 KiB、PCM 保留 ≤60 s/元素、8 kHz 单声道送 virtio-snd TX mode 6、进度凭 TX 完成样本）。JS：play() Promise/pause/load/paused/ended/readyState/duration/currentTime/volume（越界抛 IndexSizeError）/muted/loop/controls/src，事件 loadedmetadata/play/pause/ended/timeupdate/error 不冒泡、主循环队列派发。新 media 模式 PASS（WAV 440/MP3 660 双源、loadedmetadata 时长、推进/冻结/seek/ended/volume、原生 tap play/seek/pause、QEMU 捕获双频 Goertzel、OGG 拒绝 rc=-2）。91 模式回归 **78 PASS＋13 环境单列、零未解释 FAIL**（css 家族 err=cert、search Bing 漂移、瓦片上游、live 429、ime 商店滚动抖动；https/persist/music/mail3/ws 单跑转 PASS；途中 VM 换代抹工具链、恢复＋根束刷新，主体与最终构建仅根束不同）。门禁全过（默认构建 MD5 `07ff86ac…` 不变、s8 带参真跑 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 39,755,288 B／MD5 `1850373c…`，存 state/media-s1/Image-media-s1-final。**残余**：非流式、无 video/playbackRate/buffered/canPlayType、autoplay 无手势策略、controls 固定几何。**无新包**（商店仍 23 包）。细节见 CHECKPOINT.md MEDIA-S1 节。

- **SVG-S1 内联 SVG 基础（2026-12-12 收官）**：`<svg>` 作 replaced-element 行渲染进 canvas 注册表表面（kind=1、注册表 8→64 槽、池 1M px 共享），子树完整进 DOM、每次 parse/relayout 重渲染（拾取 JS 突变与 :hover）；元素 rect（圆角）/circle/ellipse/line/polyline/polygon/path 全命令 M/L/H/V/C/S/Q/T/A/Z、g/a、use+symbol 同文档、text/tspan 既有字库、clipPath（userSpaceOnUse）、linear/radial 渐变（objectBoundingBox+userSpaceOnUse、gradientTransform、href 继承 stops、pad spread）；viewBox+preserveAspectRatio 全集（meet/slice/none）。样式自写 mini-cascade（继承→呈现属性→样式表规则共用 sel_match_from 引擎→style 属性），fill/stroke/双 opacity/fill-rule evenodd/linecap/linejoin/miterlimit/dasharray/transform 全形/currentColor/url(#id)+fallback；描边自建轮廓（miter/bevel/round join、butt/square/round cap、dash 切分），光栅复用 CANVAS 整数管线。新 svg 模式一启全 PASS（组合图 60+ 像素断言：基本图形/图表/路径图标 evenodd/变换/use/四种 opacity/渐变/CSS 级联/继承/clip/dash/text＋plain/meet/par-none 三 svg 普查＋JS DOM 自检）。92 模式回归 **82 PASS＋10 环境单列**（css3-9/table/flexprobe 真页 err=cert 族、search Bing 漂移；jsfetch2/mail3/forms/js4/chacha/web/https/conn/hist/css10 单跑转 PASS；途中 VM 两度换代、工具链与根束两度恢复刷新、回归跨仅根束不同构建明记；example.com 出口变体带内联 svg logo 定罪、驱动宿主模型补 [svg] 段后四模式转 PASS）。门禁全过（默认构建 MD5 不变、s8 diff 零、字库未动）；UI 构建 39,805,224 B／MD5 499e7524…。**无新包**（商店仍 23 包）。残余：inline 流内排版未做（block 行）、pattern/marker/filter/mask/SMIL/foreignObject/image 元素未做、clipPath 仅 userSpaceOnUse、组 opacity alpha 乘积近似、描边非均匀缩放平均轴、每元素 ≤8 属性/属性名 15 字符截断（DOM 约束）、样式表 url(#id) id 须小写。细节见 CHECKPOINT.md SVG-S1 节。

- **NET-S3 网络抛光包（2026-12-12 收官，与 2026-12-01 NET-S3 浏览器最小版重名以日期消歧；IPV6-S2/DNS 残余三项销账）**：Happy Eyeballs——命名主机双族都查、偏好 IPv6 先行、v4 250 ms 后加入竞速（RST 立即加入），先 established 胜、败者取消，双败/5 s 窗判负才打一次 fallback 标记走代理，无 alt 槽降级顺序尝试；串行 plain/TLS＋三引擎＋WS 统一口径，池 claim 任一族。DNS 正答缓存落盘 kv `dnscache`（负答不落盘；开机载入、TTL 按墙钟折算，无 RTC 时钟重置不续命、过期即弃）。WS 每页上限 2→8（表约 2.5 MiB BSS，同时 established 仍受 TCP 4 槽限）。新 net3 模式双启同盘八腿全 PASS（双向竞速、双 RST 标记恰一次、引擎竞速、TLS 竞速、WS 4 连接、缓存第二启零查询命中）。93 模式回归 **81 PASS＋12 环境单列**（css3–9/table/flexprobe err=cert 族、search/ime Bing 腿、https err=cert；途中 VM 重启工具链已恢复）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动）；UI 构建 39,811,464 B／MD5 d0e8f116…。**无新包**（商店仍 23 包）。残余：真公网 AAAA-over-v6 未验、备用机 https err=cert 未解、竞速阻塞 launch ≤5 s。细节见 CHECKPOINT.md NET-S3（2026-12-12）节。

- **IDB-S1 IndexedDB 子集（2026-12-12 收官）**：`indexedDB.open/deleteDatabase/cmp`＋IDBDatabase/Transaction/ObjectStore/Index/KeyRange/Request 全套子集，只进 BUILD_UI（ui.c host 引擎＋jsrun.c API/序列化）。host 持全 origin 状态、origin 按 STORAGE-S1 口径 host 内算、记录为不透明 key/value blob；全状态序列化进 kv 键 `idb`（**第 24 个、最后一个 KV 槽**）写穿落盘，配额：全 origin 序列化 ≤8176 B、≤8 库/每库 ≤6 店/每店 ≤4 索引/每店 ≤48 记录/单值 ≤4096 B，先查后改拒写不改状态。keyPath inline 与 out-of-line 两形、autoIncrement（生成器落盘、abort 不回滚）、索引（含 unique/multiEntry，扫描匹配）、key 排序 number<Date<string<binary<array；值结构化克隆子集（基本类型/Date/Array/plain object/ArrayBuffer/TypedArray/Blob，函数/Symbol/RegExp/Map/Set/循环 DataCloneError）。事务 pending 保活＋oncomplete、错误冒泡 preventDefault 保活、未阻止 abort 全量 undo 回滚（含 versionchange 建删店/索引/建库/改版本）、on* 与 addEventListener 双支持；请求微任务时序、单连接模型（无 blocked/versionchange）、游标未做，均明标。新 idb 模式双启同盘双 origin 全 PASS（phase1 28 项＋隔离/持久/升 v2/VersionError/配额标记恰 1 处，boot2 `UI LOAD idb dbs=2 recs=6`）。94 模式回归 **81 PASS＋13 环境单列**（css3–9/table/https err=cert 族、css5/flexprobe DNS fail、search/ime Bing 腿、ws 间歇腿换 NET-S3 构建同败实证非回归；web/tabs/mail3 单跑裁定转 PASS；途中 VM 两度换代、工具链与根束两度恢复刷新、回归跨仅根束不同三构建明记）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动）；UI 构建 39,873,640 B／MD5 2fb8037d…。**无新包**（商店仍 23 包）。残余：游标 openCursor、复合 keyPath、databases() 未做；**kv 键槽用满 24/24**，后续新持久面须先扩 KV_MAXKEYS 或合并既有键。细节见 CHECKPOINT.md IDB-S1 节。
- **JPEG-S2 算术编码 JPEG＋KV 扩容（2026-12-12 收官，PJPEG-S1 残余销账＋IDB-S1 键槽解满）**：只进 BUILD_UI（jpegdec.h 扩算术节＋新表头 jpeg_arith_tab.h＋ui.c 自检/KV 常量）。SOF9/SOF10 全解码：QM 解码器（Annex D 重归一化/条件交换/概率状态机，bin 一字节 MPS＋状态、113 固定 bin）＋Annex F 模型（DC 差分幅值类 {1}/{2}/{3,4}/{5..8}＋DAC L/U 三类条件上下文、AC 三 bin 谱位＋Kx 条件区 189/217、渐进 DC/AC 首扫与精修、无 EOBRUN 逐块 EOB）；DAC 解析（表号 0..3、默认 L=0/U=1/Kx=5）；restart 按扫描类型复统计；补零口径实测定案（标记补零恒合法同 libjpeg、仅无标记输入结束补零始于末 MCU 前判截断）。概率表为 T.81 Table D.2 规范常量，deb-src 取 libjpeg-turbo 2.1.5 源码脚本抽取重排（MEDIA-S1 先例，不取解码代码）。**对拍**：宿主算术集 32/32（顺序 15＋渐进 9 含 restart 518 标记/真照片转码＋非默认 DAC 4（tools/arith_dac_gen.c）＋负 4），MAE 0.12–0.61/max≤5 且与 Huffman 孪生样本 MAE 逐值相同（熵层逐位精确）；基线 17/17、渐进 11/11 零回归。自检向量 4→6（pass=6）；受控页第四图 demo-arith.jpg（驱动验 FFC9＋FFCC 防冒充、imgs 4/4、四象限像素、滚动底 2242px）。**KV_MAXKEYS 24→48＋KV_ARENA 48→96KiB**，新 kv 模式双启实证旧盘兼容（宿主造满 24 键旧盘→keys=24 bad=0＋power 42% 恢复→写第 25 键→boot2 keys=25 bad=0→宿主回读载荷逐字节全对）；**余量 24/48**。95 模式回归 ****81 PASS＋14 环境单列、零未解释 FAIL**（css3/4/6/7/8/9/table/flexprobe/https err=cert/io 族、css5 DNS、search/ime Bing、nettiles/sattiles 图块；mail3 单跑转 PASS；32/95 处 VM 换代抹工具链、假 FAIL 剔除恢复续跑，全程同一构建）**。门禁 **全过（默认 MD5 不变、s8 diff 零、字库未动）**；UI 构建 39,880,040 B／MD5 485925f8…，存 state/jpeg-s2/Image-jpeg-s2-final。**残余**：12 位/4 分量/采样>2/EXIF 同旧界；末 MCU 内截断接受尾垃圾（明标）。**图片格式全通无进程残余：PNG/APNG、JPEG（基线＋渐进＋算术）、GIF、WebP（有损＋无损＋透明＋动图）。无新包**（商店仍 23 包）。细节见 CHECKPOINT.md JPEG-S2 节。
- **TAB-S2 标签页保活（2026-12-12 收官，TAB-S1 残余销账）**：状态槽交换架构，只进 BUILD_UI（ui.c＋jsrun.c＋驱动/夹具）。切走已加载标签时全部活状态入槽（ui.c 表驱动清单：布局池/行/文本/链接/命中/解码图/canvas 表面/表单/脚本/样式/DOM，只拷已用前缀；jsrun.c：JSRuntime/JSContext＋定时器/监听器/包装缓存/fetch·XHR/WebSocket 记录，拷后 live 全局脱钩防误杀），切回双半恢复零请求重发，指针写回同址恒有效。**预算**：后台 2 槽＋前台＝至多 3 页活状态，存第 4 页 LRU 丢弃（discard/livefree 标记、切换目标永不为受害者），被丢标签切回 TAB-S1 重载；槽 blob 12MiB×2＋jsrun 384KiB×2 BSS，JS arena 16MiB 三 runtime 共享；错误页不保活切回重试。**后台口径**：定时器暂停（due 平移无追赶）、fetch/XHR/WebSocket 引擎按 live-page id 归属暂停（不推进不交付、时间戳平移、占引擎槽）、`<audio>` 继续播放（media 全局归属、事件按页排队、timeupdate 后台丢弃、前台 play 单 TX 抢占、4 元素全页共享）、动图随页暂停；关标签全释放；前进/后退仍重载（无 bfcache 明标）。新 tabs2 模式全腿 PASS（keep1 计数器+表单 hello+canvas 红块+6s 慢 fetch：切 B 冻结未交付、切回零重载 site 计数 1、计数 n+1 val 续、fetch 交付、红像素 14400；C/D 填槽 LRU 丢 A、B 保活存 D 丢 C、A 重载计数重置；关 D 邻居接管；keepaudio 后台 currentTime 推进定时器冻结 tone.wav 取 1 次）；tabs/storage 驱动随保活口径更新后 PASS。96 模式回归 **80 PASS＋16 环境单列、零未解释 FAIL**（nettiles/sattiles/live/mail3/https/search/ime/css3–9/table/flexprobe 全历轮同族；途中 VM 两度换代、工具链两度恢复、假 FAIL 剔除断点续跑，全程同一构建）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动）；UI 构建 39,927,560 B／MD5 00920ee3…，存 state/tab-s2/Image-tab-s2-final。**无新包**（商店仍 23 包）。残余：保活上限 3 页、无 bfcache、后台 WS 不读 socket、暂停作业占引擎槽、arena 三页共享、:focus 框不保留（表单值保留）、标签不落盘。细节见 CHECKPOINT.md TAB-S2 节。
- **DL-S2 下载扩容＋续传（2026-12-13 收官，DL-S1 残余销账）**：下载与邮件附件解耦——新增独立 DL 区（APDL0001、32 MiB，carve 在 ATT 前、IMG/ATT 位置不变），单件上限 64 KiB→**1.5 MiB**、件数 8→**32**（邮件附件维持 64 KiB/8 件），文件应用新增「下载」类目、「附件」回归纯邮件附件；下载记录即续传状态落 kv `dls`（name/url/total/got/secoff/state，URL 超 127 字符无自动续传身份明示）。**旧盘几何收缩迁移**：记录几何大于当前计算时按旧几何扫 KV 日志、改写超级块或 kv_compact 压回，附件字节与 atts 索引不丢（宿主造 DL-S1 几何盘实证 migrate old=90112 new=24576、重启 atts/dls 双在）；几何增长维持旧格式化明标。**分块续传**：首响判下载后完整体直落、已知总长写前缀、未知总长 Range 探针取 Content-Range 再建记录，192 KiB Range 分块续拉（Range 头接入代理形/源站形/https 三个 GET 构造点、武装位即用即清），206 校验 start/total（文件变化 why=changed 丢弃）、服务器忽略 Range 明示 why=norange（got=0 整件在手则明示重下）、中断/取消保留 partial；同 URL 再导航或文件应用点按 partial 行续传。**进度 UI**：每块 `UI DL prog` 标记、浏览器状态条百分比/字节＋进度条、文件应用覆盖层，Esc/点状态条取消（chunk 间轮询、积压事件清掉，均明标）。**filename\*（RFC 5987）**：UTF-8/US-ASCII charset、%XX 解码、胜 filename=；web-proxy 补 Content-Range 透传。新 dl2 模式全腿 PASS（1.25 MiB 分块 7 条进度至 pct=100 逐字节对拍、filename* 中文名「报告文件.txt」胜出、1.75 MiB toobig 拒、norange 明示丢弃、掐连接 partial got=458596 后 Range 续传夹具日志验 `bytes=458596-`、慢文件进度截图＋Esc 取消＋文件应用点按续传、双启 dls n=4 宿主盘解析四文件逐字节、迁移腿、32 件满额 why=full）；dl 模式随新口径更新 PASS（dlbig 100000 B 下载成功 total=4）。97 模式回归 **84 PASS＋13 环境单列、零未解释 FAIL**（css3–9/flexprobe/https/table err=cert 族、ime/search Bing 腿、ws 间歇腿；tlspar/mail2 批内抖动单跑转 PASS；途中 VM 换代杀 runner 抹工具链、按既定流程恢复＋根束刷新、回归跨仅根束不同两构建明记）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字）；UI 构建 39,940,824 B／MD5 b04ecba5…，存 state/dl-s2/Image-dl-s2-final。**无新包**（商店仍 23 包）。残余：单件 1.5 MiB 上限、DL 区无删除/压缩高水位只涨、列表约 12 行可见、取消仅 chunk 间、URL 超长无续传身份。细节见 CHECKPOINT.md DL-S2 节。

- **MAIL-S4 IMAP 子集＋多收件人（2026-12-13 收官，邮箱残余「无 IMAP、单收件人」销账）**：只进 BUILD_UI（ui.c＋驱动＋新夹具 tools/imap-server.py），测试箱口径不接真邮箱。账户收信协议可切 POP3/IMAP（IMAP 独立端口/安全模式明文·STARTTLS·隐式 TLS，kv mailacct 尾部追加、旧记录兼容）；IMAP 会话 CAPABILITY→LOGIN→LIST（≤8 文件夹）→SELECT→SEARCH UNSEEN→FETCH (UID FLAGS ENVELOPE BODY.PEEK[])（≤16 封，ENVELOPE 解码、literal 喂共用 MIME 解析），打开未读 STORE \Seen 回写、删除 STORE \Deleted＋EXPUNGE（本地 renumber 与服务器一致），UID/UIDVALIDITY 记录口径明记；STARTTLS/LOGINDISABLED 不满足时明示失败绝不明文发密码。写信加 Cc 字段，To/Cc 多地址解析校验去重、任一非法整封不发，SMTP 多 RCPT 全接受才 DATA、头规范化；读信页回复/回复全部（Cc 排除自己与发件人）。新 mail4 模式两启同盘全腿 PASS（种子逐字对拍、PEEK 不置 Seen、Seen 回写、回复全部 3 RCPT 投递收养、坏地址整封 550 零投递、文件夹切换、EXPUNGE＋renumber、STARTTLS/隐式 TLS/错密码修复、重启 IMAP 直开；日志无密码）。98 模式回归 **86 PASS＋12 环境单列、零未解释 FAIL**（css3–9/flexprobe/https/table 真页腿、ime/search Bing 腿；途中 VM 三度换代、工具链三度恢复、根束三度刷新仅出口 CA 变，回归跨仅根束不同四构建明记）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 39,960,248 B／MD5 10dcb317…，存 state/mail-s4/Image-mail-s4-final。**mail 升 1.4 发布商店（23 包，INDEX/HTTP/盘上三方一致）**。残余：单账号、IMAP 子集外（IDLE/APPEND/建删文件夹/复杂 SEARCH/BODYSTRUCTURE）未做、文件夹 ≤8 每夹 16 封、头部折行、正文 8192 B、附件嵌套一层。细节见 CHECKPOINT.md MAIL-S4 节。
- **VIDEO-S1 <video> 元素子集（2026-12-13 收官，MEDIA-S1 残余「无 <video>」销账）**：只进 BUILD_UI（ui.c/jsrun.c＋新 webmdec.h/vp8dec.h）。WebM（EBML 子集、lacing 四形）＋VP8 全解码（帧间/三参考/SPLIT MV/概率更新/segmentation/lf deltas/不可见帧，RFC 6386）；**音频轨静音**（Opus/Vorbis 只报告跳过、volume 只存值，明标）；MP4/H.264/VP9 拒绝。元素：replaced-element 占行、letterbox、poster 独立缓冲、controls 底条、点画面 toggle、全量下载后播（源 ≤256 KiB、帧 ≤600、coded ≤640×480、video 槽 ≤2、media 表 ≤4 共享、单播）；JS 与 audio 同面＋videoWidth/Height/poster，墙钟驱动、seek 关键帧重解、后台冻结（与 audio 差异明记）。对拍：宿主 8 夹具 YUV 逐比特 MAE=0/max=0（含 altref 不可见帧、奇数尺寸、segmentation），负样本码全对；demux 对 ffprobe 一致。客机 video 模式 PASS（load/poster/MP4 拒绝、transport 推进/冻结/seek/ended、seek 帧像素精确＋白块扫描、poster 像素、原生 tap）；TCG 实测 320×240 解码 avg 8–10 ms/帧、墙钟呈现约半帧率 drop≈59/90，不冒充流畅。99 模式回归 **86 PASS＋13 环境/间歇单列、零未解释 FAIL**（真页/Bing 族＋ws 间歇同形；途中 VM 三度换代、工具链与根束三度恢复刷新、跨仅根束不同四构建）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 39,998,904 B／MD5 dbdea29c…，存 state/video-s1/Image-video-s1-final。**无新包**（商店仍 23 包）。残余：静音、非流式与三上限、laced 共用时间戳、poster setter 不重取、无 playbackRate/buffered/canPlayType/MediaSource/fullscreen、token 多分区/version 1-3 未经流验证。细节见 CHECKPOINT.md VIDEO-S1 节。
- **OPUS-S1 Opus 解码（2026-12-13 收官，MEDIA-S1 残余「OGG/Opus 拒绝」＋VIDEO-S1 残余「音频轨静音」销账）**：只进 BUILD_UI（ui.c/mediadec/webmdec＋新 opusdec/opus_silk/opus_celt/opus_ec）。RFC 6716 全解码 SILK（NB/MB/WB、10–60 ms、MS 立体声、LBRR 消费丢弃、定点合成内部状态与参考逐包 exact）＋CELT（2.5–20 ms、end_band 13/17/19/21、allocation 整数逐位一致）＋hybrid＋redundancy 5 ms 冗余帧 2.5 ms 跨淡；常量表 deb-src opus 1.4 抽取变换、provenance 在案。`<audio>` Ogg-Opus（family 0、pre-skip/gain/granule 时长；Vorbis/multistream 拒绝）；`<video>` WebM Opus 音轨出声（整轨解码、共同起点同步口径：pause/seek/loop/ended 双路同步、后台双冻结、闹钟抢占只静音、无声卡静音播）。对拍 25 夹具对 libopus corr≥0.9971（CELT 全 1.000000；ffmpeg 原生 opus 解码器 tonal WB 发散为参考侧假象、已钉 libopus 参考）。客机新 opus 模式＋video 带声＋media 三模式 PASS（捕获 Goertzel 三频/440 实证管线、不冒充真机）。100 模式回归 **87 PASS＋13 环境单列、零未解释 FAIL**（同族真页/Bing/ws；VM 两度换代工具链恢复断点续跑、同一构建）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 40,048,232 B／MD5 a6d669b3…，存 state/opus-s1/Image-opus-s1-final。**无新包**（商店仍 23 包）。残余：无 PLC/FEC 重建、transition fade 未复现、Vorbis 仍拒绝、Ogg family 0 单流、非流式三上限。细节见 CHECKPOINT.md OPUS-S1 节。
- **VORBIS-S1 Vorbis 解码（2026-12-13 收官，OPUS-S1 残余「Vorbis 仍拒绝」销账）**：只进 BUILD_UI（新 vorbisdec.c＋mediadec/webmdec/ui.c＋jsrun.c 栈锚点修复）。Vorbis I 全解码（码本 lookup 0/1/2＋规范 greedy Huffman、floor 0/1、residue 0/1/2、mapping 0 coupling、FFT IMDCT；IMDCT/floor0 double、余 float；静态池上限明示拒绝）。`<audio>` Ogg-Vorbis（granule 定长、单流、CRC 不验）；`<video>` WebM A_VORBIS 音轨出声（CodecPrivate 三头、同步口径同 OPUS-S1，WebM 音轨第二格式）；AAC/FLAC 明标拒绝不变。途中定罪 JS 栈锚点潜伏 bug（BSS 增 11 MB 使 boot 栈远离 JS 栈、QuickJS stack_limit 假溢出，5 个 burst 入口 JS_UpdateStackTop 重锚修复）。对拍 49 夹具对 libvorbis corr 全 1.000000（8k–96k、质量 -1..10、码率 16k–256k、多声道下混至 7.1）；floor0 手工流奇偶阶对拍 corr≥0.999956。客机新 vorbis 模式 PASS（三 ogg 解码＋FLAC 拒绝＋video Vorbis 轨 asamples=24089＋AAC 拒绝，捕获四频实证管线、不冒充真机）。101 模式回归 **89 PASS＋12 环境单列、零未解释 FAIL**（真页/Bing 族；hist/live/mail3/vorbis 批内抖动单跑全过；VM 三度换代工具链恢复断点续跑、同一构建）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 40,064,744 B／MD5 34b9c7c0…，存 state/vorbis-s1/Image-vorbis-s1-final。**无新包**（商店仍 23 包）。残余：AAC/FLAC 仍拒绝、Ogg 单流、非流式三上限、floor0 仅手工流验证。细节见 CHECKPOINT.md VORBIS-S1 节。
- **FLAC-S1 FLAC 解码（2026-12-14 收官，VORBIS-S1 残余「FLAC 仍拒绝」销账）**：只进 BUILD_UI（新 flacdec.c＋mediadec 分发 MEDIA_FMT_FLAC=5＋ui.c fmt 标记）。RFC 9639 原生 FLAC 全解码（STREAMINFO/帧头全 code/UTF-8 编号、子帧 constant/verbatim/fixed 0–4/LPC 1–32、Rice 4/5-bit＋partition＋escape、wasted bits、decorrelation 四形，int64 样本＋__int128 累加整数精确）；Ogg-FLAC 重组首流去 mapping 前缀拼原生流；帧头 CRC-8/帧尾 CRC-16 均验、坏帧重同步跳过、无帧或截断短于 total 回 -3、STREAMINFO MD5 不验；上限明示拒绝（声道 ≤8、blocksize ≤65535、bps 4..32、Ogg 重组 ≤2 MiB）。`<audio>` 播 .flac＋Ogg-FLAC；AAC 明标拒绝不变（音频格式余此一项）。对拍 98 exact 夹具逐样本零差（ffmpeg 矩阵 8k–96k/1–8 声道/16·24 bps/压缩 0–12/四 ch_mode＋手工流 bps 4–32/wasted/fixed 全阶/负 shift/escape 等）＋6 负样本码全对；ffmpeg precision-0 自产自拒、负 shift ffmpeg 拒两发现如实记。客机新 flac 模式 PASS（三源 fmt=flac＋AAC 拒绝、transport 全腿、捕获 Goertzel 880/440/660）；media/opus/vorbis/video 交叉 PASS。102 模式回归 **91 PASS＋11 环境单列、零未解释 FAIL**（css3–9/flexprobe/table 真页 err=cert 族、search 代理、ws 间歇；tlspar 单跑转 PASS；VM 两度换代工具链恢复＋根束两度刷新、回归跨仅根束不同三构建明记）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 40,071,160 B／MD5 f42c8ace…，存 state/flac-s1/Image-flac-s1-final。**无新包**（商店仍 23 包）。残余：AAC/MPEG-2/2.5 仍拒绝、Ogg 单流、非流式三上限。细节见 CHECKPOINT.md FLAC-S1 节。
- **AAC-S1 AAC 解码（2026-12-14 收官，FLAC-S1 残余「AAC 仍拒绝」销账，音频格式最后一项）**：只进 BUILD_UI（新 aacdec.c＋aactab.h 规范常量表＋mediadec 分发 MEDIA_FMT_AAC=6＋ui.c fmt 标记）。MPEG-4/MPEG-2 AAC-LC 全解码（ADTS＋MP4/M4A 容器子集、元素 SCE/CPE/LFE/DSE/FIL/PCE、section 游程/scalefactor 差分/频谱 Huffman 1..11 含 cb11 逃逸/pulse、M/S 与 intensity、PNS、TNS、sine/KBD 四窗序列、FFT IMDCT；采样率 7350..96000、声道 1..8 平均下混）；常量表 deb-src FFmpeg 6.1.1 抽 ISO 14496-3 常量变换布局、断言全过重跑稳定、不取解码代码。HE-AAC SBR/PS、Main/SSR/LTP、CCE、960 帧、LATM/LOAS 明标拒绝。`<audio>` 播 .aac/.m4a。对拍 30 夹具对 ffmpeg：非 PNS corr 全 ≥0.99996（码率 12k–256k、采样率全档、MS/IS/TNS/PCE/容器）；PNS 能量正确波形不相关（corr 0.94–0.995 明标）；clicks 首帧 priming、3ch/5.1 下混口径差如实记；6 负样本码全对。客机新 aac 模式 PASS（三源 fmt=aac＋Main 拒绝、transport 全腿、捕获 Goertzel 880/440/660）；media/opus/vorbis/flac/video 交叉 PASS。103 模式回归 **89 PASS＋13 环境单列、零未解释 FAIL**（css3–9/flexprobe/table/https 真页族、ime/search、ws 间歇；hist/mail4/net3 单跑转 PASS；VM 四度换代工具链恢复断点续跑同一构建）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 40,108,360 B／MD5 28829a5d…，存 state/aac-s1/Image-aac-s1-final。**无新包**（商店仍 23 包）。残余：HE-AAC 仍拒绝、MPEG-2/2.5（**MEDIA-S2 已销账，见下**）、PNS 波形、priming 不修剪、非流式三上限。**音频格式全通：WAV/MP3/Opus/Vorbis/FLAC/AAC-LC。**细节见 CHECKPOINT.md AAC-S1 节。
- **MEDIA-S2 媒体抛光包（2026-12-14 收官，MEDIA-S1/VIDEO-S1 残余合批销账）**：只进 BUILD_UI（mediadec.c/h＋ui.c/jsrun.c＋驱动/夹具）。MPEG-2/2.5 MP3 LSF Layer III 全解码（576 样本/帧、9-bit sfc 三档 type＋preflag 编码、intensity type 3/4/5 与 2^(−0.25·(scale+1)) 口径、mixed 6 long sfb、region 起点分版本；常量 deb-src mpg123 1.32.5 读规范口径不抄代码；Layer I/II 拒绝、priming 不修剪）。playbackRate 线性插值重采样（**音调随速、无 WSOLA 明标**、钳制 0.25..4、非正/NaN 抛 NotSupportedError、defaultPlaybackRate＋load 回 default、播放中改速冻结重渲染只发 ratechange）；buffered/seekable 单 range [0, retained] TimeRanges 子集（越界 IndexSizeError、保留上限不虚报）；canPlayType 按元素种类如实 probably/maybe/空（audio 全格式面含仅 mp4a.40.2、video 仅 webm 须含 vp8，与 Chrome 宽松口径差异明标）。对拍 16/16 PASS（MPEG-2 七例/MPEG-2.5 六例 corr 全 1.000000、8000 Hz raw 边缘差如实打印；MPEG-1 回归 corr≥0.999994；强 impulse clicks MPEG-1 既有偏差备份二进制复测同值、非回归未修明标；负样本 Layer II/garbage 拒绝、截断停尾、ID3v2 正常）。客机新 media2 模式 PASS（LSF 双样本解码＋Main 拒绝、canPlayType 20+10 矩阵精确、ranges/clamp/异常、0.5/2 倍速 transport＋捕获 Goertzel 330/1320 证音高减半/加倍、video 2 倍速 ct=1.97）；media/video/opus/vorbis/flac/aac 交叉 PASS。104 模式回归 **91 PASS＋12 环境单列、零未解释 FAIL**（css3–9/flexprobe/table/https 真页族、ime/search；jspar/ws 单跑转 PASS；VM 换代抹工具链 56 假 FAIL 剔除、replay 恢复断点续跑同一构建）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 40,117,440 B／MD5 6f6a98af…（复建复现），存 state/media-s2/Image-media-s2-final。**无新包**（商店仍 23 包）。残余：无 WSOLA、单 range、canPlayType 元素口径、HE-AAC/MP4/H.264/VP9 拒绝、MediaSource/fullscreen/PiP 未做、非流式三上限、priming 不修剪。**音频格式全通含低采样率 MP3。**细节见 CHECKPOINT.md MEDIA-S2 节。
- **CANVAS-S3 阴影/合成/Path2D（2026-12-14 收官，CANVAS-S2 残余销账）**：只进 BUILD_UI（ui.c＋jsrun.c＋驱动/夹具）。globalCompositeOperation 全集 26 值（Porter-Duff 11＋W3C blend 15 含非分离 hue/saturation/color/luminosity，预乘 alpha 整数公式单点 web_canvas_blend；擦除型四模式扩整幅、clip 外不擦；clearRect 恒 destination-out 不受 comp/shadow；SVG 默认 source-over 不变）。阴影 shadowColor/Blur/OffsetX/Y 覆盖 fill/stroke/rect/path/text/drawImage（掩码＝alpha×globalAlpha×覆盖率、合成乘 clip；**3 次可分离 box blur 近似高斯 σ=blur/2 device px、光栅钳制 128、getter 回原值**；偏移分数像素双线性、device space 不随变换；非法赋值忽略）。Path2D 共享 builder 双驱动（上下文 device-space milli 点、Path2D user-space double 绘制时套变换；8192 点/256 子路径上限）；构造空/深拷贝/SVG path 全命令串（相对/隐式重复/S·T 反射/弧 endpoint→center，SyntaxError/TypeError 分明）；addPath 带 transform 对象先快照；fill/stroke/clip 接受 Path2D 含 evenodd；isPointInPath/isPointInStroke 双形。验收新 canvas3 模式 PASS（24 项 API 自检全 ok；22 合成网格对宿主独立 W3C 公式 ±5 全中；阴影硬/半透明/文字/图像/clip 全中、blur 剖面对 erf 模型 ±10；Path2D 复用/SVG/addPath/clip/evenodd 全中；定罪三桩：box 窗口差一位、夹具超 1M 像素池、两处驱动期望写错）。105 模式回归 **92 PASS＋12 环境单列、零未解释 FAIL**（css3–9/flexprobe/table/https 真页族、ime/search Bing；tlspar/jsfetch2 单跑转 PASS；VM 两度换代工具链恢复断点续跑同一构建 aed97bb6…）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 40,139,232 B／MD5 aed97bb6…（复建复现），存 state/canvas-s3/Image-canvas-s3-final。**无新包**（商店仍 23 包）。残余：WebGL/roundRect 未做、pattern setTransform 不生效、blur 钳制与近似口径明标。**Canvas 2D 全通。**细节见 CHECKPOINT.md CANVAS-S3 节。
- **WEBGL-S1 WebGL 1.0 软件子集（2026-12-14 收官，CANVAS-S3 残余「WebGL 未做」销账）**：只进 BUILD_UI（新 webgl.c 约 6.5k 行＋jsrun.c 四钩子＋build.sh 浮点组；ui.c 零改动，成品 RGBA 行经 dom_canvas_put_pixels 呈现）。GLSL ES 1.00 子集编译器（词法/预处理/解析/类型检查→vec4 寄存器 VM）：全数值类型＋mat2-4/sampler2D、数组动态索引、attribute/varying/uniform/const、用户函数 in/out/inout、控制流全套、swizzle 读写、构造器、builtin 数学/比较族＋texture2D；不支持构造（struct/samplerCube/递归/未声明/只读赋值/超限）明示编译错误＋info log 不静默错绘；int 骑 float 槽明标。管线：buffer/vertexAttribPointer 全类型、drawArrays/drawElements×TRIANGLES/STRIP/FAN/POINTS/LINES 族、六平面裁剪、透视正确插值、top-left 填充规则、深度/混合全因子/分离 alpha/scissor/cull/colorMask、纹理 RGBA 族×NEAREST/LINEAR×CLAMP/REPEAT/MIRRORED＋FLIP_Y＋ImageData 源、FBO 子集（color tex＋depth RB）、readPixels/getParameter/常量全集；明标不做 AA（单采样）/stencil（no-op 恒 pass）/扩展（null）/mipmap（level 0 采样）/bindAttribLocation（声明序）；上限 8 上下文/1024² buffer/8 纹理单元/4 MiB buffer。性能实测 TCG 480×480 立方体约 290–380 ms/帧（约 3 fps，不冒充流畅）。验收新 webgl 模式 PASS（22 API 自检含两条编译错误腿、三角形重心/深度立方体/纹理四象限/混合 readPixels (128,128,0,191) 全中；定罪四桩：instanceof 构造器、ACTIVE_ATTRIBUTES 枚举、夹具深度、填充规则）；canvas/canvas2/canvas3/js/tabs2 交叉 PASS。106 模式回归 **92 PASS＋14 环境单列、零未解释 FAIL**（css3–9/flexprobe/table/https err=cert、ime/search Bing、nettiles/sattiles 瓦片；web/ws 单跑转 PASS；VM 两度换代工具链恢复断点续跑同一构建 b7421a1d…）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 40,234,352 B／MD5 b7421a1d…（复建复现），存 state/webgl-s1/Image-webgl-s1-final。**无新包**（商店仍 23 包）。残余：roundRect、pattern setTransform、WebGL 子集边界明标。**浏览器图形：Canvas 2D 全通＋WebGL 1.0 软件子集。**细节见 CHECKPOINT.md WEBGL-S1 节。

## AAC-S2 HE-AAC SBR/PS（2026-12-15 收官，AAC-S1 残余「HE-AAC 明标拒绝」销账）

SBR 全解码（QMF 分析/合成 64/32 带、HF 生成 patch＋逆滤波＋chirp、包络调整 limiter/增益平滑、噪声/正弦添加、grid 四类、耦合 balance、频带表规范公式）＋PS 全解码（hybrid 91/71 带、去相关器全通链＋transient gain、IID/ICC HA/HB 逐 slot 插值、IPD/OPD pd 平滑、参数带 remap）；ADTS/MP4 隐式（FIL 检测翻倍）＋显式 ASC AOT=5/29（含 downsampled）；canPlayType 放开 mp4a.40.5 与 40.29。规范常量 provenance 同先例（FFmpeg 6.1.1 deb-src 只抽 ISO 14496-3 常量/公式口径，gen 脚本断言、sbrtab.h MD5 b80b3405…）。宿主对拍 20/20（上游 fdk-aac 2.0.3 夹具，Ubuntu fdk-aac-free 拒 HE 故自编）：HE v1 corr 0.878–0.996、HE v2 PS 0.713（噪声 mono 下混）–0.974、MP4 四路 0.922–0.985、LC 回归 0.9846；SBR v1 lag 384 样本未补偿明标、PS lag≈0；Main/SSR/LTP/garbage 拒绝。客机新 aac2 模式 PASS（HE v1 隐式＋PS v2＋MP4 explicit＋Main 拒绝、canPlayType 腿、transport、捕获 Goertzel 四频全中）。107 模式回归 93 PASS＋13 环境单列、零未解释 FAIL（ws 单跑转 PASS；VM 三度换代恢复断点续跑同一构建）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 40,279,440 B／MD5 c60b34bf…（复建复现），存 state/aac-s2/Image-aac-s2-final。**无新包**（商店仍 23 包、邮箱 mail 1.4）。残余：SBR 时延 384 样本、噪声波形不相关、960/LATM/CCE/Main/SSR/LTP 仍拒。**音频格式全通：WAV/MP3/Opus/Vorbis/FLAC/AAC-LC/HE-AAC v1+v2。**细节见 CHECKPOINT.md AAC-S2 节。

## VIDEO-S2 MP4/H.264（2026-12-15 收官，VIDEO-S1/MEDIA-S2 残余「MP4/H.264 明标拒绝」销账，媒体面最大缺口）

只进 BUILD_UI（新 mp4dec.h＋h264dec.h/h264tab.h、ui.c ftyp 分流/B 帧重排 decode_to、jsrun.c canPlayType、mediadec/aacdec AAC packets 入口）。MP4 容器 ftyp/moov/trak/mdia/minf/stbl 全表（stsd avc1+avcC、mp4a+esds、stts/ctts/stsz/stsc/stco/co64/stss）、decode 序＋presentation pts 归一、AAC 音轨整轨解码共同起点同步；edit list 忽略/fragmented 拒绝/非 avc1 rc=-2 明标。H.264 Baseline/Main/Extended/High 8-bit 4:2:0 frame only：CABAC＋CAVLC、I/P/B、intra 4/8/16、inter 至 4x4、1/4 像素 MC、多参考/MMCO/long-term、POC 0/1/2、加权、spatial/temporal direct、8x8 transform、scaling lists、deblock、I_PCM、crop、多 slice；field/MBAFF/SP/SI/FMO/422/444/bit depth>8/High 以上 profile 明示拒绝。宿主对拍 13 夹具：8 逐比特精确（bad=0/MAE=0/max=0）、5 极小局部误差如实记（meanMAE≤0.00530、worstmax≤37，未定罪明标残余）；负样本 High10/422/field/VP9-MP4 全 rc=-2。客机新 video2 PASS（demo2.mp4 320×240 High B 帧＋AAC、canPlayType 矩阵精确、transport/seek/ended、poster 像素、tap 腿、捕获 amp440≈4027）；TCG 320×240 解码 avg 16–17 ms/帧、drop≈37/60 不冒充流畅；video/media2 交叉 PASS。108 模式回归 95 PASS＋12 环境单列、零未解释 FAIL（真页/Bing 族；persist/tlspar/web/ws 单跑转 PASS）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 40,361,056 B／MD5 2d9a878a…（复建复现），存 state/video-s2/Image-video-s2-final。**无新包**（商店仍 23 包、邮箱 mail 1.4）。残余：5 夹具小误差、edit list/priming、fragmented 拒绝、非流式上限、chroma 最近邻、MediaSource/fullscreen/PiP 未做。**媒体面：音频全通＋视频 WebM/VP8 与 MP4/H.264+AAC。**细节见 CHECKPOINT.md VIDEO-S2 节。

## POLISH-S1 残余小项合批（2026-12-15 收官，CANVAS-S2/S3＋SVG-S1＋JPEG 残余四项销账）

只进 BUILD_UI（jsrun.c roundRect/pattern setTransform、ui.c 图案变换/EXIF orientation/SVG pattern/marker/filter、jpegdec.h 头注）。① roundRect 上下文＋Path2D：radii number/DOMPointInit/1–4 元 Array 展开、负/非有限半径 RangeError（非有限为选定口径明标）、空/>4 元 RangeError、非有限 x/y/w/h 静默、负 w/h 翻转置换、溢出按比例缩小。② CanvasPattern.setTransform 真生效：无参重置、DOMMatrixInit a..f＋m11 别名、非对象/非有限 TypeError、inverse 映射、奇异不绘制。③ JPEG EXIF orientation 1–8 浏览器/相册/poster 正确旋转（PIL exif_transpose 对拍；首个 Exif APP1、II/MM、畸形/越界 stored；XMP 与 EXIF 其余跳过明标；image-orientation 默认 from-image、none 不应用、angle/flip 丢弃明标、getComputedStyle 未暴露明标；地图瓦片不应用、存图存原始字节）。④ SVG pattern（units/contentUnits/viewBox/patternTransform/href、tile cap 512px、嵌套/池满 fallback）/marker（start/mid/end、orient 三型、markerUnits、overflow、CSS/继承、context-fill 不支持明标）/filter（13 原语族、in/result 命名、区域 cap 512²、feTurbulence 等不支持明示、clip 顺序差异明标）子集落地；mask/SMIL/foreignObject/image、inline 流内排版仍未做。客机新 polish 模式 PASS（30＋5 JS 自检、SVG pattern/marker/filter 17 cells 采样、exifgal 保存→相册 orient=6 象限质心全中）。109 模式回归 94 PASS＋15 环境单列、零未解释 FAIL（css10/tabs2/vorbis 单跑转 PASS；真页/Bing/瓦片/live 429 族单列；VM 两度换代工具链恢复断点续跑同一构建）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 40,401,440 B／MD5 c6e92e1a…（复建复现），存 state/polish-s1/Image-polish-s1-final。**无新包**（商店仍 23 包、邮箱 mail 1.4）。**Canvas 2D 残余清零；EXIF orientation 销账；SVG pattern/marker/filter 落地。**细节见 CHECKPOINT.md POLISH-S1 节。

## VIDEO-S3 WebM/VP9（2026-12-15 收官，VIDEO-S1/MEDIA-S2 残余「VP9 明标拒绝」销账）

只进 BUILD_UI（新 vp9dec.h＋vp9tab.h 规范常量表 MD5 a70f8ad6…、webmdec 放行 V_VP9、ui.c vcodec10 分流、jsrun canPlayType、web-test-site /video3.html、ui-drive video3）。VP9 profile 0 8-bit 4:2:0 全解码：bool 熵/压缩头 diff-update/partition/segmentation/tx DCT·ADST·WHT（矩阵基逆变换）/intra 10 模式/inter 四模式＋sub-8x8/compound/sign_bias/MV candidate·clamp/8-tap MC/tile/超帧/不可见 altref/show_existing/error_resilient/reset context/frame_parallel=0 概率自适应（coef/mode/mv counts＋merge）/loop filter；profile 1/2/3、10/12-bit、422/444/SRGB rc=-2 明示拒绝，VP9-in-MP4 拒绝不变；音轨 Opus/Vorbis 复用既有解码。宿主对拍：flat/lossgrad 逐样本 exact，demo3 0.04563/132、tiles 0.44661/251、altref 超帧 0.61942/204、odd 0.59482/210、par0 adapt 1.01855/239、seg 1.13294/235 等全夹具全程解完；**非逐比特明标**（矩阵变换、worstmax 200+ 局部误差与 intra-only LF 反 worsen 未定罪）。客机新 video3 PASS（demo3 VP9+Opus、bad3 profile2 拒绝、canPlayType 矩阵精确、transport/seek/ended、poster/帧像素精确、tap 腿、捕获 amp440=4034）；TCG 320×240 avg 30–41 ms/帧、drop≈43–45/60 不冒充流畅；video/video2/media2 交叉 PASS。110 模式回归 97 PASS＋12 环境单列、零未解释 FAIL（video3/hist/jsfetch2/net3 单跑转 PASS；真页/Bing/代理族单列；VM 换代工具链恢复断点续跑同一构建）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 40,490,416 B／MD5 32b3a7a9…（复建复现），存 state/video-s3/Image-video-s3-final。**无新包**（商店仍 23 包、邮箱 mail 1.4）。残余：非逐比特局部误差、profile3 无夹具、VP9+Vorbis 无单独客机页、tile rows 无夹具、非流式上限、MediaSource/fullscreen/PiP 未做。**媒体面：音频全通＋视频 WebM/VP8、WebM/VP9 与 MP4/H.264+AAC。**细节见 CHECKPOINT.md VIDEO-S3 节。

## MEDIA-S3 流式媒体＋MSE＋fullscreen/PiP（2026-12-16 收官，MEDIA/VIDEO 残余「非流式上限、MediaSource/fullscreen/PiP 未做」销账）

只进 BUILD_UI（ui.c 流式下载/增量解码/seek 跳转/MSE host/fs·PiP 呈现输入、jsrun.c MediaSource/SourceBuffer/URL＋document fs/PiP 面＋多 range TimeRanges、mediadec partial 前缀解码、webmdec 前缀安全/audio-only、mp4dec fMP4、web-test-site slow Range 夹具＋mse.mp4、ui-drive media3）。流式：Range 首块 192 KiB＋后续 64 KiB/poll、前缀重解码（音频 PCM pos+6 s、视频音轨 pos+8 s）、buffered 真实多区间、readyState 真中间态、waiting/canplay/progress/loadeddata、preload 三档、duration 容器 exact/字节比估计、moov-at-end 尾部 Range；seek 未下载区 MP3/ADTS 估计跳转、MP4 关键帧精确 Range、WebM cluster 扫描拼接，WAV/Ogg/FLAC stall 明标；上限源 2 MiB/PCM 120 s/帧 1800/包 6000。MSE 单合并 SourceBuffer 子集（第二 buffer NotSupportedError）：fMP4/WebM 给 video、audio/mp4 与 audio/webm 给 audio、timestampOffset 段边界平移、buffered 真区间、remove、endOfStream、updating/updateend 异步、QuotaExceededError。fullscreen/PiP 仅 video：满屏 letterbox＋Esc/back/home/钮四路退出、PiP 480×270 角盒 home 悬浮＋关闭防幽灵、原生钮、document 面与事件。客机新 media3 PASS：慢 MP3 首块 196608/391233 buffered[0,6] dur48.91 meta_ms≈4.6s（客机时钟）seek40 Range 跳转 bytes=320000- buffered 双区间；慢 WebM 首块 buffered56.6/dur95.9 meta_ms≈2.2s；JS+原生 fs/PiP 像素与三路退出；MSE fMP4 红/绿/蓝、WebM timestampOffset+remove、audio MSE；捕获 amp660=3760/amp440=4042。111 模式回归 97 PASS＋14 环境单列、零未解释 FAIL（批跑 93/110，hist/polish/ws 单跑转 PASS；css3–9/flexprobe/table/https/ime/search/nettiles/sattiles 环境族；VM 两度换代工具链恢复断点续跑同一构建）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 40,530,368 B／MD5 7ae90a51…（复建复现），存 state/media-s3/Image-media-s3-final。**无新包**（商店仍 23 包、邮箱 mail 1.4）。残余：2 MiB/120 s 等上限、流式需 Range、同步 fetch 阻塞、前缀重解码、MSE 单 buffer、fs/PiP 仅 video 且 PiP 固定角盒、autoplay 无手势策略。**媒体面：流式边下边播＋MSE 子集＋fullscreen/PiP 子集落地。**细节见 CHECKPOINT.md MEDIA-S3 节。

## VIDEO-S4 AV1 帧内解码（2026-12-16 收官，媒体面最后大编码缺口分步落地：帧内全通、帧间明标拒绝）

只进 BUILD_UI（新 av1dec.h 7860 行＋av1tab.h 243 张规范常量表 MD5 ce59a4e4…、webmdec 认 V_AV1、mp4dec 认 av01/av1C、ui.c vcodec11 分流、jsrun canPlayType/MSE 放开 av01、web-test-site /video4.html、ui-drive video4）。AV1 profile 0 8-bit 4:2:0、coded ≤640×480：OBU/seq/frame header、key＋intra-only 帧全解码（partition/intra 13 模式+angle delta/filter-intra/palette/CFL/segmentation/delta-q·lf/multi-tile/loop filter/CDEF/show_existing/refresh 存槽/**intraBC 全通** DV 候选+copy+vartx+inter ext-tx）；矩阵基逆变换近精确非逐比特。明示 rc=-2：inter/S 帧（GOP 首 key 可播、帧间 decerr）、profile1/2、10/12-bit、422/444/mono/sRGB、scaled superres、large-scale tile。film grain/restoration 解析不应用、qmatrix 不应用。宿主 dav1d 对拍全夹具解完：flat/lossless exact，多数 meanMAE 0.00016–0.00641、worstmax ≤17，grad 0.04532/3（restoration 差）、noise 0.29075/17；bad4 profile2 rc=-2、inter4 key 0.00631/3 后帧间 rc=-2。定罪记：CDEF 6-bit、extradata 无长度前缀、ADST 8/16 DST-IV（noise 8.57→0.29）、intraBC tx-context/mi 对齐/cul 边缘三处。客机新 video4 PASS（demo4 WebM+Opus 与 MP4 av01+AAC 双容器、poster/transport/seek/ended、t=3 像素双容器精确、原生 tap、canPlayType 14 元与 MSE 矩阵精确、bad4/inter4 decerr、捕获 amp440=4034）；TCG 320×240 avg 42–43 ms/帧、drop 45–53/60 不冒充流畅；video/video2/video3/media2/media3 交叉 PASS。112 模式回归 99 驱动 PASS＋12 环境单列、零未解释 FAIL（含 default 100 PASS＋12 ENV；批跑 96/111，hist/vorbis/ws 单跑转 PASS；css3–9/flexprobe/table/https/ime/search 环境族，nettiles/sattiles 本轮 PASS；VM 三度换代工具链恢复断点续跑同一构建）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 40,698,752 B／MD5 1eb72bc6…（复建复现），存 state/video-s4/Image-video-s4-final。**无新包**（商店仍 23 包、邮箱 mail 1.4）。残余：AV1 帧间未做（**VIDEO-S5 已销账，见下节**）、film grain/restoration/qmatrix 不应用、非逐比特、MSE AV1 无实播页腿、seek Range AV1 未客机覆盖、既有上限/MSE 单 buffer/fs·PiP 仅 video/autoplay 无手势策略。**媒体面：音频全通＋视频 VP8/VP9/H.264 与 AV1 profile0 帧内全通。**细节见 CHECKPOINT.md VIDEO-S4 节。

## VIDEO-S5 AV1 帧间解码（2026-12-16 收官，VIDEO-S4 残余「AV1 帧间未做」销账）

只进 BUILD_UI（av1dec.h 扩至 12358 行：帧头重写＋参考帧管理/MV 候选投影/compound·warped·global motion/OBMC/interintra/masked compound/temporal MV/CDF 自适应两路/qmatrix 应用；av1tab.h 10107 行 295 表 MD5 227f6247…、生成器重跑逐字节稳定；web-test-site /video5.html＋demo5/bad5 夹具、video4 inter 腿同步播通；ui-drive video5）。AV1 profile0 8-bit 4:2:0、coded ≤640×480：key/intra-only/inter/S 全解码，正常 GOP+altref/show_existing 整段可播；scaled ref、skip_mode、seg temporal、multi-tile、LF inter delta、CDEF 全通；qmatrix 应用并夹具验证（0.01004/12）。明示 rc=-2：profile1/2、10/12-bit、422/444/mono/sRGB、scaled superres、large-scale tile。film grain/restoration 解析存储不应用（像素差 1.81502/13、0.09765/3 如实）；S 帧路径实现无夹具（无 sframe 开关/aomenc，明标）；逆变换非逐比特。宿主 dav1d 对拍全夹具整段解完：demo5 双容器 0.00003/2、gop 0.00914/10、warped 0.00695/8、screen 0.00900/4、compound 0.01793/16、temporal on/off 0.01680/11·0.01669/17、tiles 640×480 0.00985/18；lowdelay 0.42712/14、skip-zeromv 0.15629/3 为低 q 逆变换系统误差（关键帧本身同量级）；bad5 profile2 帧间正确拒绝。定罪记三处 DRL/CDF desync 根因（CDF reset counters variable-nsym 位置、compound 扩展去重 count 不足、single 扩展内层 break 丢第三候选，均 inspection 逐块对拍定位）。客机新 video5 PASS（demo5 WebM+Opus 与 MP4 av01+AAC 双容器整段、t=3 像素精确、transport/seek/ended、原生 tap、canPlayType/MSE 矩阵精确、bad5 decerr、捕获 amp440=4034）；TCG 320×240 avg 25 ms/帧、drop 51/60 不冒充流畅；video4 复验 PASS（inter4 播通）。113 模式回归 100 驱动 PASS＋12 环境单列、零未解释 FAIL（含 default 101 PASS＋12 ENV；批跑 97/112，live/vorbis/web 单跑转 PASS；css3–9/flexprobe/table/https/ime/search 环境族带签名；VM 一度换代工具链恢复断点续跑同一构建）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 40,867,312 B／MD5 740bab3f…（复建复现），存 state/video-s5/Image-video-s5-final。**无新包**（商店仍 23 包、邮箱 mail 1.4）。残余：S 帧无夹具、film grain/restoration 不应用、非逐比特、MSE AV1 无实播页腿、seek Range AV1 未客机覆盖、既有上限/MSE 单 buffer/fs·PiP 仅 video/autoplay 无手势策略。**媒体面：音频全通＋视频 VP8/VP9/H.264 与 AV1 profile0 帧内+帧间全通。**细节见 CHECKPOINT.md VIDEO-S5 节。

## VIDEO-S6 HEVC/H.265 解码（2026-12-16 收官，媒体编码最后缺口销账）

只进 BUILD_UI（新 hevcdec.h 5799 行＋hevctab.h 规范常量表 MD5 17bca89d…、mp4dec 认 hev1/hvc1+hvcC、ui.c vcodec12 复用 H.264 重排路径、jsrun canPlayType/MSE 放开 hev1/hvc1 Main、web-test-site /video6.html、ui-drive video6）。HEVC Main 8-bit 4:2:0、coded ≤640×480：I/P/B、CTU 16..64、intra 35+chroma DM、AMP/merge/AMVP/temporal/weighted/scaling/transform skip/signhide/tiles/WPP/多 slice/deblock/SAO/transquant bypass 全通；明示 rc=-2：Main10/12、422/444/mono、bit depth>8、PCM、range extensions。宿主 ffmpeg 参考对拍：gop_b 0.00873/9、wpp 0.01012/12、tiles 640×480 0.00248/16（HM 编码 2x2、PPS tiles=1；本机 x265 无 tiles 选项）、scaling 0.01179/14、amp_tskip 0.00920/11、weighted 0.01053/8、signhide_off 0.00963/7、sao_deblock 0.01498/10、lossless/intra exact；负样本 Main10/422/444 rc=-2；demo6 CABAC 事件与 PU 运动与 HM 全等、残余为重建舍入非逐比特。客机新 video6 PASS（hev1+hvc1 双 tag 整段、t=3 像素精确、transport/seek/ended、原生 tap、canPlayType/MSE 矩阵精确、bad6 Main10 拒绝、捕获 amp440=4037）；TCG 320×240 avg 7 ms/帧、drop 49/60 不冒充流畅。114 模式回归 101 驱动 PASS＋12 环境单列、零未解释 FAIL（含 default 102 PASS＋12 ENV；批跑 99/113，dl2/live 单跑转 PASS、https/ime 带环境签名计 ENV；css3–9/flexprobe/table/https/ime/search 环境族，nettiles/sattiles 本轮 PASS；VM 两度换代工具链恢复断点续跑同一构建）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 40,941,952 B／MD5 6c2ef798…（复建复现），存 state/video-s6/Image-video-s6-final。**无新包**（商店仍 23 包、邮箱 mail 1.4）。残余：非逐比特、PCM/range-ext 拒绝、dependent/long-term 无夹具、MSE HEVC 无实播页腿、seek Range 未客机覆盖、既有上限/MSE 单 buffer/fs·PiP 仅 video/autoplay 无手势策略。**媒体面：音频全通＋视频 VP8/VP9/H.264/AV1 profile0/HEVC Main 全通。**细节见 CHECKPOINT.md VIDEO-S6 节。

## WASM-S1 WebAssembly（2026-12-16 收官，浏览器下一大件销账）

只进 BUILD_UI（新 wasmcore.h 约 4500 行纯 C 解释器核、宿主 testsuite runner 直接 include 同一文件＋新 wasm.c 约 1600 行 JS API 绑定＋jsrun 接线/live blob 增 wasm 表/build.sh 浮点组）。MVP 核心（i32/i64/f32/f64、控制流、内存/表/全局、imports/exports、start）＋post-MVP sign-extension/saturating truncation/multi-value/bulk memory/reference types（funcref/externref、多表）/extended-const；typed-ref 折叠执行、子类型不区分明标。明示 compile error 拒绝：SIMD/threads/GC/tail-call/exceptions/memory64/multi-memory/relaxed SIMD/annotations/custom page sizes/stringref/compact imports。无 JIT：验证同遍解码扁平指令＋分支预解析，switch 解释器。JS API：Module/Instance/Memory/Table/Global/三错误类、compile/instantiate/validate/compileStreaming/instantiateStreaming（arrayBuffer 全量后编译、MIME 不校验明标）、Module.exports/imports/customSections、Memory buffer 同内存视图＋grow detach、Table 身份保真、Global i64 BigInt、externref 注册表上限 1024、deadline 中断每 8192 指令查。官方 testsuite（spec main core 97 .wast、wabt 1.0.42 wast2json、ASAN+UBSAN 无崩溃）**18303/18426 = 99.3%**，22 文件 SKIPPED（未支持提案/文本格式）、call_indirect/ref_null 转换失败 0/0、183 条 text/unsupported 跳过；残余失败约 123 条为 tag/exception 与 typed-ref 子类型明标口径。性能：宿主 fib(25) 17–38ms、sumloop 10–15M iter/s；客机 TCG sumloop(500000) 501ms 约 1M iter/s 不冒充原生。客机新 wasm PASS 29/29（fib(20)=6765、sieve(1000)=168、内存读写/data 段/JS 写回、import 回调、BigInt、multi-value、trap、grow detach、table/global/memory 对象、externref 身份、Compile/LinkError、异步＋streaming）。115 模式回归 101 PASS＋14 环境单列、零未解释 FAIL（批跑 98/114＋13 ENV＋3 FAIL，hist/ws 单跑转 PASS——ws 定罪驱动查标记竞态非产品回归、nettiles 环境签名计 ENV；VM 换代抹工具链后 replay 恢复断点续跑同一构建）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 41,015,328 B／MD5 ba68c1dd…（复建复现），存 state/wasm-s1/Image-wasm-s1-final。**无新包**（商店仍 23 包、邮箱 mail 1.4）。残余：SIMD/threads/GC 等明示不支持、无 JIT、streaming 非真流式、plain callable funcref 空签名、客机内存 cap 256 页/调用深度 512。**浏览器面：WebAssembly MVP＋常用 post-MVP 解释器与 JS API 子集落地。**细节见 CHECKPOINT.md WASM-S1 节。

- **SW-S1 Service Worker＋Cache API（2026-12-17 收官）**：只进 BUILD_UI（新 sw.c 4014 行＋jsrun.c 页面侧＋ui.c host 桥）。register/scope 子集、install/activate/fetch/message 事件、waitUntil/respondWith 同步泵、Cache Storage 全套（open/match/matchAll/put/add/addAll/delete/keys、ignoreSearch）、skipWaiting/clients.claim、离线导航命中缓存、版本更新 waiting→message skip 换缓存；Push/后台同步/navigation preload/importScripts 明示不做（absent）。持久化 kv `swreg`＋每缓存 `swc0..3` 各 ≤8176B，更新检查 register/update/导航后字节比对。顺带补页面 Response 构造器与 location 部件。新 sw 模式 PASS（p1 13/p2 5/p3 6/p4 4/off 断网 5/boot2 p5 6 检查全 ok，截图 results/parallel-sw-{page,offline}.png）。116 模式回归 **105 PASS＋10 环境单列、零未解释 FAIL**（video3/video4 单跑转 PASS、flexprobe 真页签名计 ENV；途中 VM 三度换代、工具链三度恢复、根束三度刷新仅出口 CA 变，回归分跨仅根束不同的四构建）。门禁全过（默认构建 MD5 `07ff86ac…` 不变、s8 带参真跑 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 41,090,128 B／MD5 `6c3a2840…`，存 state/sw-s1/Image-sw-s1-final。**残余**：子资源不拦、postMessage JSON 子集、配额/脚本上限明标。**无新包**（商店仍 23 包）。细节见 CHECKPOINT.md SW-S1 节。

- **RTC-S1 WebRTC DataChannel 子集（2026-12-17 收官）**：只进 BUILD_UI（新 rtc.c 3611 行＋jsrun 接线/live blob 增 rtc 表、JS_LIVE_BLOB 448→640 KiB＋ui.c UDP 桥）。SDP 单 m=application 生成/解析、ICE host/srflx 尝试/候选解析/STUN 检查（MESSAGE-INTEGRITY＋FINGERPRINT）/aggressive nomination、DTLS 1.2 ECDHE-ECDSA-AES128-GCM 自签 P-256 证书＋fingerprint/SKE/CertificateVerify 真验签＋EMS＋HVR cookie 双角色、SCTP over DTLS（INIT/COOKIE/DATA 分片/SACK/原 TSN 重传/HEARTBEAT/RE-CONFIG 关通道）＋DCEP open/ack；ordered reliable，ordered=false 按 TSN 序交付明标，maxRetransmits/maxPacketLifeTime 拒绝；音视频轨/SRTP/TURN allocation/renegotiation/getStats 明示不做（absent）。验收分列：沙箱宿主 UDP 全封，真公网 ICE/备用机对端环境单列未验不冒充；同页双 PC 回环全栈真跑，新 rtc 模式 25 检查全 ok（文本双向/二进制 arraybuffer+blob/ordered-50/6000B 分片/第二通道/close 对端等，截图 results/parallel-rtc-page.png）。117 模式回归 **104 PASS＋12 环境单列、零未解释 FAIL**（含 default 105 PASS；双 runner 污染 21 模式＋tabs2 live-blob 修复后单跑全转 PASS，VM 两度换代工具链恢复）。门禁全过（默认 MD5 `07ff86ac…` 不变、s8 带参真跑 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 41,152,192 B／MD5 `c3821141…`，存 state/rtc-s1/Image-rtc-s1-final。**无新包**（商店仍 23 包）。细节见 CHECKPOINT.md RTC-S1 节。

- **HTTP2-S1 HTTP/2 客户端（2026-12-17 收官，CONN-S1 残余「无 HTTP/2」销账）**：只进 BUILD_UI（新纯核 http2.h 约 2058 行＋tls.h ALPN＋ui.c 三路接入）。翻译设计：整段 HTTP/1.1 请求文本→伪头＋HPACK HEADERS/DATA，响应合成 HTTP/1.1 形回调用方缓冲，下游 split/framing/cookie/重定向/JSF streaming 零改动。HPACK 动态表/Huffman 全表、帧层全集、我方 SETTINGS（表 4096/ENABLE_PUSH 0/并发 16/初始窗 1MiB/帧 16384）、流控双向、push 按 RFC 9113 §6.6 连接错误拒绝、GOAWAY refused 重试；串行停泊/认领＋安全阀无 ALPN 回落、并发引擎 mux attach（同源新流、响应池）、JSF 一 job 一流；h2c 明文不做明标。顺带修 TCP 窗口恒 65535 溢出 48KiB TLS stage 被 ACK 丢弃（窗口＝free stage＋压实 window-update ACK）。宿主 http2_test 66/66（RFC 7541 C.4/C.6、Huffman、流控、mux 隔离、协议违规）；客机新 http2 PASS（Node/nghttp2＋raw 帧级双夹具：mux 8 图 4 连接、fetch/POST/6 并行、cookie、重定向、chunked 合成、60KB、ALPN 回落、HPACK 对拍、PING ACK、SETTINGS 表缩同步、push/GOAWAY 回落、发送流控；**性能同页 8 图 span h2 0.55–0.62s vs h1.1 1.00–1.08s**；真站 example.com 200 alpn=h2 出口分列）。118 模式回归 **102 PASS＋14 环境单列＋live 429 单列、零未解释 FAIL**（含 default 103 PASS；ws/ime2/js 单跑转 PASS、nettiles 环境签名；VM 多度换代工具链恢复断点续跑同一构建）。门禁全过（默认 MD5 `07ff86ac…` 不变、s8 带参真跑 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 41,174,192 B／MD5 `b0f7059d…`，存 state/http2-s1/Image-http2-s1-final。**无新包**（商店仍 23 包）。细节见 CHECKPOINT.md HTTP2-S1 节。

- **WEBGPU-S1 WebGPU 软件子集（2026-12-17 收官）**：只进 BUILD_UI（新 webgpu.c 8255 行＋jsrun 接线/live blob 增 webgpu 表、ui.c 零改动经 dom_canvas_put_pixels 收成品行）。navigator.gpu requestAdapter（软件适配器 info/features 空集/limits 如实）/requestDevice（requiredFeatures 非空 reject）、getPreferredCanvasFormat=rgba8unorm 软件口径；Device/Queue/Buffer（mapAsync/getMappedRange 直指数据、mappedAtCreation 持久）/Texture/Sampler/ShaderModule（getCompilationInfo）/BindGroupLayout/PipelineLayout/BindGroup（动态偏移）/RenderPipeline/ComputePipeline（layout 'auto' 推导）/CommandEncoder（四类 copy）/RenderPass（draw/drawIndexed/viewport/scissor/blendConstant）/ComputePass（dispatch/Indirect）/error scope/lost Promise；Promise 同步 settled、pipeline Async 明示 reject、copyExternalImageToTexture 明示不支持。WGSL AST 解释器子集（struct/uniform/storage/texture_2d/sampler、控制流全集含 switch desugar、swizzle 读写、textureSample 家族、数学 builtin、host-shareable layout 字节↔slot；atomics/导数/f16/subgroup/指针值/override/cube 等明示编译错误；workgroup 不真并行 barrier no-op 明标）。光栅单 color attachment＋可选 depth、vertex attributes 多格式、topology 五种、cull/depthCompare/blend 全集、NDC z∈[0,1] 六平面裁剪、透视正确插值、nearest/linear 采样、sRGB/bgra 通道处理；上限纹理 ≤1024²/buffer ≤16MiB/无 MSAA。宿主两套全过（三角形读回、compute 加法、纹理四角、atomic 拒绝、error scope、present 像素、mat4+深度+blend+indexed、WGSL 语言腿 12 值、动态偏移、mappedAtCreation）；客机新 webgpu PASS（18 检查全 ok、四象限组合图像素断言全过：三角形质心 84,85,86、纹理四角精确、深度蓝/绿、blend 128,0,128；**性能 TCG 10 帧 240×240 三角形 7.1–7.9s、约 1.3 fps 不冒充流畅**；截图 results/parallel-webgpu-page.png）。119 模式回归 **104 PASS＋14 环境单列、零未解释 FAIL**（含 default 105 PASS；time/video2 单跑转 PASS、nettiles 上游 re-render race 签名计 ENV；css3–9/flexprobe/table/https/ime/search/live429/nettiles 环境族；VM 多度换代工具链恢复断点续跑同一构建）。门禁全过（默认 MD5 `07ff86ac…` 不变、s8 带参真跑 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 41,296,424 B／MD5 `5b1d92a5…`（复建复现），存 state/webgpu-s1/Image-webgpu-s1-final。**无新包**（商店仍 23 包）。细节见 CHECKPOINT.md WEBGPU-S1 节。

- **SVG-S2 SVG 补完（2026-12-17 收官，SVG-S1/POLISH-S1 残余销账）**：只进 BUILD_UI（ui.c 新增约 2600 行＋pngdec.h 静态 RGBA 解码 pngdec_decode_rgba，plain PNG 按 frames 契约不解码故补静态孪生、tRNS honoured）。mask：呈现属性＋CSS mask:url(#id)/none（shorthand 其余图层丢弃明标）、mask-type luminance 默认/alpha、maskUnits obb 默认（-10%/-10%/120%/120%）或 userSpace、maskContentUnits usu 默认或 obb（截断名 maskcontentunit 含 t，首版少 t 定罪）、元素/内容双 scratch（node -9/-10，cap 512²）、composite alpha×mask 值尊重 clip、无效引用不遮罩、mask 不嵌套（filter 在内仍生效，顺序 filter→clip→mask）。SMIL：animate/animateTransform/animateMotion/set 须为目标子元素（href 不支持明标）；begin 首个 offset、dur/repeatCount/repeatDur/fill、from/to/by/values+keyTimes、calcMode linear/discrete/paced（spline 近似 linear 明标）、additive/accumulate；几何/opacity/颜色/stroke-width/font-size/visibility 目标；transform 五类、motion path/mpath/rotate 弧长 pacing（keyPoints 忽略明标）；同属性后者胜；tick 约 30fps 重渲染 live 表面静默不打标记，区域 bbox 用 base 几何不随动画 stated。foreignObject：HTML 子树展平文本、block+br 换行、词 wrap 入盒 clip、cascade＋首个元素子 style 背景/色/字号，无嵌套布局明标。image：外链入页面图片管线（文档序去重、fetch 后只重渲染含 image 表面）或 data: base64 光栅（data:image/svg+xml 不支持明标），RGBA 8 条目缓存（PNG/APNG 首帧/WebP/JPEG/GIF 首帧 alpha 丢明标）、preserveAspectRatio meet/slice/none、逐 device 像素逆变换采样。inline：display:inline-block 或小显式尺寸（宽高属性均 ≤96px）且在文本行内的 svg 入流（底对齐、行高长、wrap），其余 block 行明标偏离。clipPath objectBoundingBox＋自身 transform 两模式复合＋clip 子元素 use/text（text bbox 矩形近似明标）。顺带根治 svg_parse_path 有界拷贝（d 末尾数字与 vpool 粘连致 motion 终点 y=2e9）。客机新 svg2 PASS（JS DOM 自检 5 项、像素断言 40 项：mask luminance 三点/alpha/黑/obb、clip obb/usu+transform/use、image meet/slice 四象限＋data 红/半透蓝、foreignObject 背景＋白字 census 1699px、SMIL freeze 全腿终点/起点消失、moving 质心 240→158 时间推进实证、inline 红圆 1452px、inline-block 蓝 16000px；截图 results/parallel-svg2-page.png＋-move.png）。120 模式回归 **110 PASS＋10 环境单列、零未解释 FAIL**（含 default；8 批跑 FAIL 单跑全转 PASS；css3–9/flexprobe/table/search 环境族；VM 三度换代工具链恢复断点续跑，根束刷新致回归分跨仅根束不同的构建如实记）。门禁全过（默认 MD5 `07ff86ac…` 不变、s8 带参真跑 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 41,329,560 B／MD5 `9d95e379…`，存 state/svg-s2/Image-svg-s2-final。**无新包**（商店仍 23 包）。细节见 CHECKPOINT.md SVG-S2 节。

## WASM-S2 SIMD＋threads 子集（2026-12-18 收官，WASM-S1 残余销账）

只进 BUILD_UI（wasmcore.h 6430 行、值栈槽 128 位＋wasm.c 2020 行）。fixed-width SIMD v128 全指令集＋relaxed（确定性选择）、threads/atomics（shared memory、atomic 全宽度 RMW/cmpxchg、wait/notify/fence；单线程 agent 口径：有限超时 wait 立即 timed-out、无限 wait trap、notify 回 0）、tail calls 蹦床、exceptions（tag/try_table/throw/throw_ref/exnref）；JS 面 SharedArrayBuffer/Atomics 子集/Tag/Exception，v128 与 exnref 不跨 JS 边界。官方 testsuite 43572/43663 = 99.79%（simd/ 全文件 100%、exceptions 全过；残余 typed-ref/GC 明标口径），threads 宿主自测 20/20。客机新 wasm2 PASS 28/28。121 模式回归 111 PASS＋10 环境单列、零未解释 FAIL（批跑 96/120，14 单跑裁定转 PASS，10 环境带签名；首代理故障后凭 regress.json 断点续跑、VM 换代恢复工具链，全程同一构建）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 41,361,944 B／MD5 5d85929e…，存 state/wasm-s2/Image-wasm-s2-final。**无新包**（商店仍 23 包、邮箱 mail 1.4）。残余：单线程无真并行、GC/memory64/multi-memory 明示不支持、无 JIT。细节见 CHECKPOINT.md WASM-S2 节。

## VIDEO-S7 HEVC Main10＋4:2:2/4:4:4＋HDR10（2026-12-18 收官，VIDEO-S6 残余销账）

只进 BUILD_UI（hevcdec.h 6504 行：u16 平面、profile 1–4/chroma 1–3/bd≤12、VUI colour＋SEI mastering/CLL/FALL/alt-transfer 解析、422 半块 cbf/残差/预测、444 PB 色度模式、HDR PQ→SDR 整数色调映射明标非直出；jsrun canPlayType/MSE 放开 Main/Main10/RExt；web-test-site /video7.html，bad6 拒绝腿改 mono；ui-drive video7）。宿主 ffmpeg 对拍：main10 0.04910/43、hdr10 0.06331/204、f422 GOP 1.52965/158（色度误差未定罪如实记，帧内 0.056）、f444 0.14738/30、f444_10 0.57326/131、12-bit 8.61547、mono rc=-2；旧 420 夹具复测同基线（gop_b 末 2 帧异常未定罪）。客机新 video7 PASS（Main10/422/444/HDR 四腿整段＋t=3 像素、MSE Main10 实播销 VIDEO-S6 残余、bad7 mono 拒绝、矩阵精确、捕获 amp440=4031）；TCG avg 7 ms/帧、drop 52/60 不冒充流畅。122 模式回归 **112 驱动 PASS＋9 环境单列、零未解释 FAIL**（含 default 113 PASS；8 批跑 FAIL 单跑全转 PASS；css3–9/flexprobe/search 环境族；VM 三度换代工具链恢复断点续跑、根束刷新致构建分跨如实记）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 41,375,304 B／MD5 516020b1…，存 state/video-s7/Image-video-s7-final。**无新包**（商店仍 23 包、邮箱 mail 1.4）。残余：非逐比特（422 GOP 色度、12-bit、lossless 高位深）、mono/PCM/range-ext 拒绝、MP4 colr/mdcv/clli 未读、HLG 近似、dependent/long-term 无夹具。**媒体面：音频全通＋视频 VP8/VP9/H.264/AV1 profile0/HEVC Main＋Main10＋RExt 422/444 全通，HDR10 SDR 映射。**细节见 CHECKPOINT.md VIDEO-S7 节。

## VIDEO-S8 AV1 profile1/2＋film grain＋loop restoration（2026-12-18 收官，VIDEO-S4/S5 残余销账）

只进 BUILD_UI（av1dec.h 13785 行：u16 平面、ss_x/ss_y 全路径分轴、dq 10/12 表入 av1tab.h、film grain spec 7.18.3 应用于 shown 副本、loop restoration spec 7.17 Wiener/SGR 应用于 cur 含 per-unit 系数落盘；jsrun canPlayType/MSE 放开 av01 profile0/1 08/10、profile2 10/12 组合表；web-test-site /video8.html，video4/video5 拒绝腿改 mono；ui-drive video8）。AV1 profile0/1/2、8/10/12-bit、420/422/444 约束内全组合、coded ≤640×480；明示 rc=-2：mono/scaled superres/large-scale tile；S 帧无夹具。宿主 dav1d 原生对拍：p0-420p10 0.01357/36、p1-444 0.05295/27、p1-444p10 0.06667/78、p2-422p10 0.16196/122、p2-420p12 0.15004/118、p2-422p12 0.60362/509、p2-444p12 0.12644/253、demo8 0.01369/7；filmgrain8 应用后 4.47614/80→0.14149/79（模块独立验证 30/30 exact）、restoration8 0.71935/42→0.10233/15；bad8 mono rc=-2；旧 420 夹具复测同基线。444/422 色度弥散误差未定罪如实记。客机新 video8 PASS（demo8 WebM/MP4/MSE fragmented 三腿整段＋t=3 像素、bad8 mono 拒绝、矩阵精确、捕获 amp440=4146）；TCG 422p10 avg 61 ms/帧、drop 52/60 不冒充流畅。123 模式回归 **109 驱动 PASS＋13 环境单列、零未解释 FAIL**（含 default 110 PASS；7 批跑 FAIL 单跑 5 转 PASS、flexprobe/nettiles 环境签名计 ENV；VM 两度换代工具链恢复断点续跑、根束刷新致构建分跨如实记）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 41,402,024 B／MD5 a2c7d0d6…，存 state/video-s8/Image-video-s8-final。**无新包**（商店仍 23 包、邮箱 mail 1.4）。残余：非逐比特（色度弥散、12-bit worstmax）、mono/superres/large-scale tile 拒绝、S 帧无夹具、restoration stripe 边界近似。**媒体面：音频全通＋视频 VP8/VP9/H.264/AV1 profile0/1/2 全通（含 film grain/restoration）/HEVC Main＋Main10＋RExt 全通，HDR10 SDR 映射。**细节见 CHECKPOINT.md VIDEO-S8 节。

## H3-S1 QUIC＋HTTP/3＋WebTransport 子集（2026-12-19 收官）

只进 BUILD_UI（新纯核 quic.h 5776 行双端＋h3.c 1526 行 WT JS 子集/回环 origin 127.0.0.1:4433＋ui.c UDP 队列/loopback/Alt-Svc 缓存/串行+JSF 两路升级＋jsrun 接线＋/h3.html＋Node Alt-Svc 夹具＋ui-drive h3）。QUIC v1（Initial/Handshake/1-RTT、TLS 1.3 只 0x1301+X25519+ALPN h3、Retry/VN、流多路复用 12 槽/16KiB、流控、ACK ranges、包阈值+PTO 恢复、简单 cwnd、key update 双向、PATH_CHALLENGE 迁移子集同 CID、DATAGRAM）；HTTP/3（SETTINGS/HEADERS/DATA/GOAWAY、push 拒绝、QPACK 静态 99+动态表+blocked+Huffman）；WebTransport（extended CONNECT、datagram/bidi/uni echo、close capsule，JS ready/closed/datagrams/streams）；Alt-Svc 只 https 教学、升级失败回落 TCP。明示不做：0-RTT/ChaCha/P-256 key share/客户端证书/会话恢复/ECN/pacing/stateless reset/preferred_address/multipath/v2/push/WT-over-h2。宿主 quic_test 57/57（RFC 9001 附录 A 逐字节、RFC 9204 附录 B、回环多流/QPACK 动态/12KB、WT、Retry/VN、丢包重排恢复、key update、migration、GOAWAY）。客机新 h3 PASS 12/12（WT ready/datagram/bidi/uni/close＋Alt-Svc 教学后 h3 hello/big/404/POST/6 并行，截图 results/parallel-h3-page.png）；真公网 QUIC 环境单列（沙箱封宿主 UDP、备用机对端未做）。124 模式回归 **111 驱动 PASS＋12 环境单列、零未解释 FAIL**（含 default 112 PASS；4 批跑 FAIL 单跑全转 PASS 含 rtc；VM 多度换代恢复断点续跑、清 qemu 缺失假 FAIL）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 41,697,048 B／MD5 75491133…，存 state/h3-s1/Image-h3-s1-final。**无新包**（商店仍 23 包、邮箱 mail 1.4）。残余：cap 明标（流 12/16KiB、请求体 4KiB）、WT 主机只 IP literal/localhost、origin 单连接测试端点、JSF 升级只 IP literal。**网络面：HTTP/1.1＋HTTP/2＋HTTP/3（Alt-Svc 升级）＋WebTransport 子集落地。**细节见 CHECKPOINT.md H3-S1 节。

## WEBGL2-S1 WebGL 2.0 子集（2026-12-19 收官，WEBGL-S1 残余销账）

只进 BUILD_UI（webgl.c 原地扩展约 11.5k 行 is2 标志＋WebGL2RenderingContext/扩展对象类、jsrun.c getContext 'webgl2'＋2d/webgl1/webgl2/webgpu 互斥、/webgl2.html 夹具、ui-drive webgl2 模式；build.sh/ui.c 未改）。GLSL ES 3.00 子集（in/out/layout/flat、uniform block std140、texture/textureProj/textureLod/texelFetch/textureSize、gl_VertexID/InstanceID、MRT frag out 0–3、uint/isampler/usampler、位运算、bits builtins；derivatives/samplerCube/2DArray/struct 明示编译错误，ES1 shader 在 webgl2 可用、300 es 在 webgl1 报错）。管线：VAO、UBO＋block 查询全套、transform feedback 子集、instancing、MRT 4 draw buffer＋per-attachment blend/mask＋clearBuffer*、3D 纹理三线性、整数纹理/FBO 精确 int32、深度纹理、MSAA RB（钳 4、2x2 网格、blit resolve）、sampler 对象、query/sync、copyBufferSubData、blitFramebuffer、vertexAttribIPointer、texStorage、pixelStorei 全套。WEBGL-S1 残余销账：stencil 真实现（front/back 分离）、mipmap 真生成＋LOD、扩展（WebGL1 七件：OES_vertex_array_object/ANGLE_instanced_arrays/WEBGL_draw_buffers/WEBGL_depth_texture/OES_element_index_uint/WEBGL_debug_renderer_info/EXT_texture_filter_anisotropic；WebGL2 两件）、bindAttribLocation 真生效、AA 显式 antialias:true 2x SSAA（默认关 stated deviation）。宿主 harness 37/37＋webgl1 22/22。客机新 webgl2 PASS 37/37（instancing/UBO/TF/MRT/mipmap/stencil/3D/整数/MSAA/扩展双上下文全腿＋组合图 13 像素断言，截图 results/parallel-webgl2-page.png）；webgl 复验 PASS。性能 TCG 100-instance 480x480 约 9.7 s/帧、宿主 -O2 约 459 ms/帧，不冒充流畅。125 模式回归 **112 驱动 PASS＋12 环境单列、零未解释 FAIL**（含 default 113 PASS；8 批跑 FAIL 单跑全转 PASS 含 rtc；12 环境与 H3 同集；VM 三度换代恢复断点续跑）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 41,776,024 B／MD5 ef797768…，存 state/webgl2-s1/Image-webgl2-s1-final。**无新包**（商店仍 23 包、邮箱 mail 1.4）。残余：derivatives/cube/array/struct/compressed 不做、float 纹理转 RGBA8、sRGB 不解码、LOD 近似、coverage no-op、canvas/img 纹理源未接、AA 默认关。**图形面：Canvas 2D＋SVG＋WebGL 1.0/2.0 子集＋WebGPU 子集并存。**细节见 CHECKPOINT.md WEBGL2-S1 节。

## WAUDIO-S1 Web Audio API 子集（2026-12-19 收官）

只进 BUILD_UI（新纯 DSP 核 waudio.h 1280 行立体声 float 图/128 帧 quantum/pull rendering＋waudio.c 2779 行 QuickJS 绑定＋ui.c virtio-snd TX mode 7 环形播放＋jsrun 接线含 TAB-S2 live 表＋build.sh waudio.o＋/waudio.html 夹具＋ui-drive waudio 模式＋tools/waudio_test.c）。AudioContext（sampleRate 恒 8000 管线率明标、无 autoplay policy、suspend/resume/close、currentTime 凭 TX 完成 period）＋OfflineAudioContext（同步渲染、suspend(time) block boundary 暂停、complete 事件）；节点 Gain/Oscillator（五波形含 PeriodicWave）/AudioBufferSource（loop/rate/detune/offset+duration）/Biquad 8 型/Delay feedback 环路/Convolver/Analyser FFT/Compressor＋reduction/StereoPanner/Panner（equal-power、距离三模型、cone、listener 参数，HRTF 按 equal-power 明标）/ConstantSource/WaveShaper（无 oversampling 明标）/Splitter/Merger；AudioParam automation 全套＋connect(param) LFO；decodeAudioData 复用既有解码器 mono/120s cap。明示 absent：AudioWorklet/MediaStream/MediaElement/ScriptProcessor（构造抛 NotSupportedError）。管线口径：TX 单 owner 占用冻结、render-ahead 3 period（1.5s）suspend/切标签丢弃跳过明标、背景标签暂停。宿主 waudio_test 34/34。客机新 waudio PASS 33/33（offline 包络/滤波/delay echo/analyser peak/compressor/pan/loop-rate/LFO/convolver/shaper/panner/exp ramp/错误腿/offline suspend/decode WAV＋realtime 660Hz 真出声 QEMU 捕获 Goertzel 660Hz RMS 11328、时钟推进/冻结/恢复/ended/close，截图 results/parallel-waudio-page.png）。126 模式回归 **113 驱动 PASS＋12 环境单列、零未解释 FAIL**（含 default 114 PASS；4 批跑 FAIL 单跑全转 PASS；VM 两度换代恢复断点续跑、根束刷新分跨构建明记）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 41,830,208 B／MD5 f78b5eed…，存 state/waudio-s1/Image-waudio-s1-final。**无新包**（商店仍 23 包、邮箱 mail 1.4）。残余：8000Hz 恒定、1.5s render-ahead、HRTF equal-power、k-rate 块取样、decode mono。**媒体面：<audio>/<video> 全通＋Web Audio 子集落地。**细节见 CHECKPOINT.md WAUDIO-S1 节。

## ANIMAPI-S1 Web Animations API＋CSS 动画补完（2026-12-19 收官）

只进 BUILD_UI（新纯核 animcore.h 619 行 easing 全集＋timing model＋桥 anim.h＋引擎 anim.c 3976 行浮点组＋ui.c transform/@keyframes/animation/transition 声明级联/overlay/paint＋jsrun.c animate/getAnimations/timeline/事件/live blob＋build.sh anim.o＋/animapi.html 夹具＋ui-drive animapi 模式＋tools/animcore_test.c）。element.animate/KeyframeEffect/Animation（play/pause/reverse/finish/cancel/playbackRate/currentTime/finished promise/commitStyles）、composite/iterationComposite、easing 全集（cubic-bezier overshoot 外推/steps 全 jump/linear() stops）、CSS @keyframes＋animation shorthand/longhands＋transition（中断/事件）、document/element getAnimations、document.timeline；单 document timeline 时钟、约 30fps 静默 relayout 重渲染、后台停钟。宿主 animcore_test 70/70。客机新 animapi PASS 41/41（插值/easing/方向/填充/分数迭代/composite/offset/color/transform matrix/构造器/负 delay/iterationStart/CSS seek/realtime finished/transition 中值终值事件＋红盒 slide 像素 bbox x 336..455，截图 results/parallel-animapi-page.png）。127 模式回归 **114 驱动 PASS＋12 环境单列、零未解释 FAIL**（含 default 115 PASS；3 批跑 FAIL jspar/video4/rtc 单跑全转 PASS；VM 三度换代恢复断点续跑、全程同一 UI 构建明记）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 41,904,664 B／MD5 99e2eb13…，存 state/animapi-s1/Image-animapi-s1-final。**无新包**（商店仍 23 包、邮箱 mail 1.4）。残余：池上限 48/48/8/8、未知属性丢弃、px/% 混合离散、skew dropped、transform paint 整数近似（glyph 不 rescale/rotate bbox/inline 不绘制）、spec 整体级联、name 大小写不敏感、pending 立即 resolved。**浏览器面：CSS transform/@keyframes/animation/transition 与 WAAPI 子集落地。**细节见 CHECKPOINT.md ANIMAPI-S1 节。

## OPFS-S1 Origin Private File System＋IDB 游标补完（2026-12-19 收官，IDB-S1 残余销账）

只进 BUILD_UI（ui.c OPFS host 引擎：origin host 计算、扁平条目双池 GC、kv 键 opfs 写穿、配额全 origin 8176 B/条目 96/path 255 B/单文件 4096 B 如实标＋jsrun.c OPFS API：getDirectory/estimate/persist、DirectoryHandle/FileHandle/WritableFileStream/SyncAccessHandle/File 类、getFileHandle/createWritable write-seek-truncate/close-abort、同步句柄主线程可用明标偏离、resolve/keys-values-entries 异步迭代、错误 DOM name 普通 Error＋IDB 游标 openCursor/openKeyCursor/continue/advance/update/delete（键序快照＋活取值模型明标、continuePrimaryKey 未建模）＋blocked/versionchange 多连接停泊模型＋/opfs.html 夹具与 /opfs-demo.html 演示页（宿主侧）＋ui-drive opfs 模式）。客机新 opfs PASS（双启同盘双 origin：p1 31 项全 ok 含文件读写/keepExistingData/遍历/resolve/错误腿/同步句柄/estimate/quota、游标 next/prev/index/unique/keyonly/continue-advance/update/delete/readonly、blocked-open/delete 顺序断言；隔离腿与 boot2 重启持久腿全过，串口 LOAD opfs ents=4 files=3）。128 模式回归 **117 驱动 PASS＋10 环境单列、零未解释 FAIL**（含 default 118 PASS；批跑唯一 FAIL video5 单跑裁定 PASS；VM 两度换代恢复断点续跑、根束刷新分跨三构建明记）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 41,939,112 B／MD5 48f21148…，存 state/opfs-s1/Image-opfs-s1-final。**无新包**（商店仍 23 包、邮箱 mail 1.4）。演示视频 results/demo-opfs-s1.mp4（47 秒）。残余：OPFS 小配额/move 未做/lastModified 恒 0/同步句柄主线程；IDB 游标快照模型/continuePrimaryKey 未建模/微任务时序/databases() 未做。**浏览器面：OPFS＋IDB 游标/blocked 落地。**细节见 CHECKPOINT.md OPFS-S1 节。
- **WORKER-S1 Web Workers（2026-12-20 收官）**：只进 BUILD_UI（新 worker.c 约 4.8k 行＋jsrun 接线/live blob worker 表/Blob 克隆桥/createObjectURL 保留字节＋build.sh worker.o＋/worker.html 夹具与演示页＋ui-drive worker 模式）。Dedicated Worker（postMessage 结构化克隆全类型含循环/共享引用/transfer detach、importScripts、terminate、onerror、嵌套 worker、blob:/data: 脚本）＋SharedWorker 同页复用子集（不跨标签明标）＋MessageChannel/MessagePort transfer（e.ports）＋structuredClone；worker realm 内 timers/console/location/navigator/fetch 子集/Blob/File/TextEncoder 等。**单线程口径明标**：独立 realm 共用 UI 线程协作式调度、长计算阻塞页面、terminate 不抢占。SAB 真共享 backing（postMessage 不拷贝、Atomics 互见；采用 WASM-S2 SAB prototype 互 instanceof），Atomics.wait 单 agent（有限超时 timed-out/无限抛错/notify 0），WASM threads 仍单 agent、worker 内 WebAssembly absent、WASM shared buffer 克隆为拷贝，均明标。新 worker 模式 PASS 32/32（素数 9592、克隆三腿、transfer、shared 计数 1→2、SAB 42、错误腿全套）。129 模式回归 **116 驱动 PASS＋12 环境单列、零未解释 FAIL**（含 default 117 PASS；web/wasm2/video2 单跑裁定 PASS，wasm2 为 SAB 原型真回归修复后复绿；VM 多度换代恢复断点续跑、根束刷新分跨构建明记）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 42,009,056 B／MD5 `1ec54f51a…`，存 state/worker-s1/Image-worker-s1-final。演示视频 results/demo-worker-s1.mp4（41.5 秒）。残余：协作式调度、SharedWorker 不跨标签、module worker 不支持、worker 内无 WASM、上限明标。**无新包**（商店仍 23 包、邮箱 mail 1.4）。细节见 CHECKPOINT.md WORKER-S1 节。
- **HOUDINI-S1 CSS Houdini 子集（2026-12-20 收官）**：只进 BUILD_UI（新 houdini.c 约 3342 行＋houdini.h＋ui.c 自定义属性级联/var()/@property/paint 背景＋anim 注册属性插值＋jsrun computedStyleMap/attributeStyleMap/live blob houdini 表＋build.sh houdini.o＋/houdini.html 夹具与演示页＋ui-drive houdini 模式）。CSS.registerProperty（syntax 子集/inherits/initialValue 校验与错误腿）＋自定义属性级联与 var() 替换＋注册属性 WAAPI/@keyframes/transition 插值＋Typed OM 子集（CSSUnitValue/CSSMathValue/parse/computedStyleMap/attributeStyleMap）＋Paint Worklet（paintWorklet.addModule 同源/data:/registerPaint/paint() 背景/inputProperties/arguments/2D context 子集，绘制期同步执行明标）；**Layout/Animation worklet 未做**（addModule 回 NotSupportedError 明标）。新 houdini 模式 PASS 32/32（paint 像素五色断言）。130 模式回归批跑 111/129 PASS＋14 环境单列＋4 FAIL，单跑裁定后 **114 驱动 PASS＋14 ENV＋1 既存 FAIL**（含 default 115 PASS；nettiles 瓦片环境、resume 时序 PASS、tabs2 live blob 扩 1536K 修复 PASS、rtc inbox full 在 WORKER 封存构建同现定性既存挂账；VM 两度换代恢复断点续跑）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 42,077,264 B／MD5 `be890a1da…`，存 state/houdini-s1/Image-houdini-s1-final。演示视频 results/demo-houdini-s1.mp4（41 秒）。残余：属性名 lowercase-only、上限明标、calc 不求值、颜色/transform Unparsed、paint 仅 block 背景、blob: module 不支持等。**无新包**（商店仍 23 包、邮箱 mail 1.4）。细节见 CHECKPOINT.md HOUDINI-S1 节。
- **CODECS-S1 WebCodecs 子集（2026-12-20 收官）**：只进 BUILD_UI（新 codecs.c 约 2100 行＋codecs.h 桥＋ui.c 借 `<video>` 槽解码桥＋jsrun codecs_install/drawImage(VideoFrame)＋build.sh codecs.o＋/codecs.html 夹具与演示页＋ui-drive codecs 模式）。VideoDecoder（vp8/vp09/av01/avc1/avc3/hev1/hvc1，Annex B 与 avcC/hvcC 双路，借 2 槽并发上限明标）＋AudioDecoder（opus/AAC/Vorbis，mono 下混明标，mp3/flac 包解码不支持明标）＋ImageDecoder（png/jpeg/gif/webp 急切解码）＋VideoFrame/AudioData/EncodedChunk＋isConfigSupported 如实回答；**VideoEncoder/AudioEncoder 无编码核明标不支持**；同步解码口径明标。新 codecs 模式 PASS 32/32（七视频腿逐帧像素＋三音频腿样本/RMS＋五图片腿）。131 模式回归批跑 116/130 PASS＋10 环境单列＋4 FAIL，单跑裁定后 **119 驱动 PASS＋10 ENV＋1 既存 FAIL**（含 default 120 PASS；apps5/js/http2 单跑 PASS、rtc inbox full 既存挂账同签名；VM 两度换代恢复、根束两次刷新分跨三构建）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 42,112,144 B／MD5 `b7adc726…`，存 state/codecs-s1/Image-codecs-s1-final。演示视频 results/demo-codecs-s1.mp4（46 秒）。残余：编码器不支持、同步解码、借槽上限 2、mono 下混、ImageDecoder 预算 1M px/32 帧、HEVC inter 色度残余等。**无新包**（商店仍 23 包、邮箱 mail 1.4）。细节见 CHECKPOINT.md CODECS-S1 节。
- **RTC-S2 既存故障猎修（2026-12-20 收官，HOUDINI/CODECS 挂账销账）**：根因非时序——SCTP 初始 TSN 随机 u32 存入 int 型 sent_tsn 并以 -1 作未发哨兵，TSN 高位置位（约 50%/PC）时已发消息被误判未发、每 tick 以新 TSN 重发整队，SACK 永不释放，致重复交付（hello 交付 20 次）＋inbox full 洪泛（复现 405/6475 行）＋binary/ordered 下标错位 FAIL；抽到低位 TSN 则 PASS，故自 RTC-S1 起时过时不过、三封存构建同现。修复：rtc_msg 独立 sent 标志＋sent_tsn 改 u32，四处判定改走标志，同族审计无同型；夹具/断言零改动。验收：rtc 连跑 3 次全 PASS（inbox full 0、deliver 恰 55 无重复），批内 rtc PASS。131 模式回归批跑 115/130 PASS＋12 ENV＋3 FAIL，jsdom/video6/nettiles 单跑裁定全 PASS，裁定后 **118 驱动 PASS＋12 环境单列、零未解释 FAIL**（含 default 119 PASS；VM 三度换代恢复断点续跑、全程同一构建）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 42,112,144 B／MD5 `87e2fa51…`，存 state/rtc-s2/Image-rtc-s2-final。演示视频 results/demo-rtc-s2.mp4（48.5 秒）。残余：RTC-S1 残余不变。**无新包**（商店仍 23 包、邮箱 mail 1.4）。细节见 CHECKPOINT.md RTC-S2 节。
- **XR-S1 WebXR 子集（2026-12-20 收官）**：只进 BUILD_UI（新 xr.c 约 1300 行＋webgl.c layer FBO/composite helper＋jsrun navigator.xr/帧泵/live blob＋build.sh xr.o＋/xr.html 夹具与演示页＋ui-drive xr 模式）。inline 真会话（isSessionSupported inline true、immersive-vr/ar 明标 false 且请求 reject NotSupportedError 不伪造）、XRSession rAF 约 60Hz 泵/end/事件/inputSources 空集、viewer/local 参考空间＋offset（local-floor 等 reject）、XRFrame getViewerPose/getPose、XRView eye none＋projectionMatrix 真算、XRRigidTransform matrix/inverse、XRWebGLLayer 真 FBO（RGBA8+DEPTH24）帧后 composite 到 canvas、makeXRCompatible。姿态脚本化模拟（眼高 1.6m＋yaw 慢摆、emulatedPosition true、无真传感器归真机线）。新 xr 模式 PASS 29/29（30 帧 MVP 三角形逐帧渲染、pose/投影/offset/getPose 校验、中心像素绿、错误腿全套，截图 results/parallel-xr-page.png）。132 模式回归批跑 113/131 PASS＋14 ENV＋4 FAIL，单跑裁定后 **116 驱动 PASS＋15 环境单列、零未解释 FAIL**（含 default 117 PASS；polish/video4/video8 单跑 PASS、live 429 环境；VM 两度换代恢复断点续跑、全程同一构建）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 42,136,160 B／MD5 `68950619…`，存 state/xr-s1/Image-xr-s1-final。演示视频 results/demo-xr-s1.mp4（55 秒）。残余：immersive/真姿态/手柄/local-floor/hit-test 等未做。**无新包**（商店仍 23 包、邮箱 mail 1.4）。细节见 CHECKPOINT.md XR-S1 节。
- **DEVICE-S1 设备 API 子集（2026-12-21 收官）**：只进 BUILD_UI（新 device.c 1457 行＋ui.c js_host_battery 只读导出＋jsrun 接线/live 表＋build.sh device.o＋/device.html 夹具与演示页＋ui-drive device 模式）。Geolocation 模拟常数坐标（31.4970,120.3780 明标）＋secure 门＋timeout/watch/clear 全腿；Battery 接 POWER-S1 模型单例＋change 事件；Vibration 记录 pattern 无马达明标；DeviceOrientation/Motion 模拟姿态 2Hz 事件＋requestPermission granted 明标；Screen Orientation lock/unlock 状态机（帧缓冲不真旋转明标）；Wake Lock sentinel/release；Network Information 常数口径＋online/offline 派发；Permissions 逐 name 如实状态、未知 reject。新 device 模式 PASS 32/32（截图 results/parallel-device-page.png）。133 模式回归批跑 119/132 PASS＋12 ENV＋1 FAIL，tlspar 单跑 PASS 裁定后 **120 驱动 PASS＋12 环境单列、零未解释 FAIL**（含 default 121 PASS；VM 三度换代恢复断点续跑、全程同一构建）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 42,159,360 B／MD5 `7bd35b49…`，存 state/device-s1/Image-device-s1-final。演示视频 results/demo-device-s1.mp4（56 秒）。残余：定位/姿态模拟、vibrate 无马达、lock 不真旋转、connection 常数、permission 静态表。**无新包**（商店仍 23 包、邮箱 mail 1.4）。细节见 CHECKPOINT.md DEVICE-S1 节。
- **WASM-GC-S1 WASM GC 子集＋typed function references（2026-12-21 收官，WASM-S2 残余销账）**：只进 BUILD_UI（wasmcore.h 约 7.9k 行＋wasm.c JS 边界＋/wasmgc.html 夹具与演示页＋ui-drive wasmgc 模式）。rec/sub/struct/array 类型、packed i8/i16、struct/array 全指令族（new/default/fixed/data/elem/get/set/len/fill/copy/init）、ref.null/is_null/as_non_null、br_on_null/non_null、ref.eq、ref.test/cast（含 exact 0x62）、br_on_cast/fail、any/extern convert 身份保持往返、i31、call_ref/return_call_ref、const expr GC 构造、elem 段求值一次缓存。**回收如实标：永不回收 arena**（上限 1<<20 对象/单数组元素，超限 trap）；**折叠口径如实标**（具体 ref 按 kind 折叠、验证期子类型/nullability 身份不全区分、运行时 cast/call_indirect 查 supertype 链、跨模块只比 kind、GC ref 不跨 JS TypeError）。夹具与 Node 24 逐项全一致；官方 testsuite gc/＋相关根文件 **659/685（skipped 147，Binaryen 组装、解析失败单列）**，残余 26 全为 assert_invalid/unlinkable 折叠口径被接受、无运行时语义失败。新 wasmgc 模式 PASS 29/29。134 模式回归批跑 116/133 PASS＋12 ENV＋5 FAIL，单跑裁定后 **120 驱动 PASS＋13 环境单列、零未解释 FAIL**（含 default 121 PASS；apps2/live/nettiles/flac 单跑 PASS、flexprobe 真页漂移计 ENV；VM 两度换代恢复断点续跑、根束刷新分跨三构建明记）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 42,178,816 B／MD5 `24418896…`，存 state/wasm-gc-s1/Image-wasm-gc-s1-final。演示视频 results/demo-wasmgc-s1.mp4（56 秒）。残余：arena 不回收、验证折叠、GC 不跨 JS、memory64/multi-memory/无 JIT 不变。**无新包**（商店仍 23 包、邮箱 mail 1.4）。**浏览器面：WebAssembly MVP＋SIMD/threads/tail-call/exceptions＋GC 子集＋typed function references 落地。**细节见 CHECKPOINT.md WASM-GC-S1 节。
- **PWA-S1 Web App Manifest＋安装子集（2026-12-21 收官）**：只进 BUILD_UI（新 pwa.c＋ui.c PWA 宿主引擎＋sw.c sw_has_active_for＋jsrun 接线/live 表＋build.sh pwa.o＋夹具 manifest/SW/图标/五页＋ui-drive pwa 模式）。manifest 抓取解析 name/short_name/icons/display/start_url/scope/theme/background/shortcuts（≤2）/share_target（解析存储、无 share sheet 明标）；安装判定逐项如实拒绝（manifest-json/display-browser/no-active-sw 等串口 reason，与 SW-S1 联动无 ACTIVE SW 不可装）；beforeinstallprompt/prompt() 单次/userChoice 真 Promise/appinstalled；安装 ≤8 槽进启动器、kv 持久化含 32×32 图标、standalone 打开（theme header/shortcut chips/卸载）、display-mode CSS＋matchMedia 双面真值、fullscreen 以 standalone chrome 渲染明标。新 pwa 模式 PASS（双启：三拒绝腿＋安装全流程＋重启图标＋standalone＋shortcut＋卸载，截图 results/parallel-pwa-*.png）。135 模式回归批跑 113/134 PASS＋13 ENV＋8 FAIL，单跑裁定后 **119 驱动 PASS＋15 环境单列、零未解释 FAIL**（含 default 120 PASS；jspar/tlspar 时序临界单跑 PASS、https 出口签名、nettiles 瓦片上游封存构建同现计 ENV；VM 三度换代恢复断点续跑、全程同一构建）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 42,204,784 B／MD5 `5c8a0c6d…`，存 state/pwa-s1/Image-pwa-s1-final。演示视频 results/demo-pwa-s1.mp4（61 秒）。残余：≤8 PWA、manifest ≤16 KiB、图标仅 PNG、share_target 无 sheet、matchMedia change 不派发。**无新包**（商店仍 23 包、邮箱 mail 1.4）。**浏览器面：Manifest＋安装提示＋主屏安装＋standalone 落地。**细节见 CHECKPOINT.md PWA-S1 节。
- **NOTIF-S1 Notifications API 子集（2026-12-22 收官）**：只进 BUILD_UI（新 notif.c＋ui.c 宿主引擎＋sw.c notificationclick/close＋device.c permissions 联动＋jsrun 接线/live 表＋build.sh notif.o＋夹具 /notif.html、/notif-demo.html、/notif-sw.js＋ui-drive notif 模式）。Notification 构造器/permission/requestPermission（secure context 门、原生对话框取消/同意、按 origin 持久化 ≤16）、未授予不展示/showNotification reject；宿主仓 ≤16、tag 原地替换、icon/badge PNG 32×32（非 PNG 回落首字 tile）、actions ≤2；shade 真实卡片（≤4＋更多、状态栏计数徽标、点卡 onclick/action/X close）；registration.showNotification/getNotifications、notificationclick/close 回 SW（waitUntil 泵、非前台亦派发）、SW 通知＋权限 kv `notif` 持久化、页面通知随页面消失；Push 无服务明标（subscribe reject NotSupportedError、getSubscription null、permissionState denied、构造器 absent，SW-S1 Push 残余销账：通知面落地、Push 仍不做）；permissions.query(notifications) 反映真实仓。新 notif 模式 PASS（双启：同意全流程＋shade 像素＋onclick/notificationclick/onclose＋拒绝 origin＋boot2 持久化，截图 results/parallel-notif-*.png）。136 模式回归批跑 119/135 PASS＋12 ENV＋4 FAIL，单跑裁定后 **123 驱动 PASS＋12 环境单列、零未解释 FAIL**（含 default 124 PASS；device 夹具期望 prompt 更新、persist/http2/live 单跑 PASS；VM 两度换代恢复断点续跑、全程同一构建）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 42,235,200 B／MD5 `2a58beb4…`，存 state/notif-s1/Image-notif-s1-final。演示视频 results/demo-notif-s1.mp4（87.5 秒）。残余：≤16 通知/≤16 origin/actions ≤2、data JSON 子集、图标不持久、点击不自动关闭、silent 等只记账、Push 不支持。**无新包**（商店仍 23 包、邮箱 mail 1.4）。**浏览器面：Notifications＋shade＋SW 通知事件落地。**细节见 CHECKPOINT.md NOTIF-S1 节。
- **CLIP-S1 Clipboard＋Web Share 子集（2026-12-22 收官）**：只进 BUILD_UI（新 clip.c JS 面＋ui.c 系统剪贴板仓/权限仓/原生对话框/分享面板/记事本 chips＋jsrun.c Blob 桥与 focus/selection 模型＋device.c permissions 联动＋build.sh clip.o＋夹具 /clip.html、/clip-demo.html、/clip.webmanifest＋ui-drive clip 模式）。navigator.clipboard readText/writeText/read/write＋ClipboardItem（text/plain、image/png 子集）；secure context 门、write granted（transient activation 未建模明标）、read 按 origin prompt/granted/denied 对话框持久化、permissions.query(clipboard-read/write) 真实仓；execCommand copy/cut/paste/selectAll 子集（paste 无 read prompt legacy 明标）；clipboardchange 事件。navigator.share/canShare 系统分享面板（记事本/邮箱草稿/复制链接或文本/GET share_target PWA，取消 AbortError），share_target 接收与 PWA-S1 联动（POST 不提供明标），share files 不支持明标。系统剪贴板与原生记事本插入/复制 chips 互通；文本与 read 权限 kv `clip` 持久化、图片仅内存；caps 明标（文本 ≤4096 B、png ≤64 KiB、write 首项、Promise 值 NotSupportedError）。新 clip 模式 PASS（双启：PWA 安装/写读往返/items/错误腿/execCommand/对话框同意/分享面板像素＋五腿/记事本互通/deny origin/boot2 perms=2 持久，截图 results/parallel-clip-*.png）。137 模式回归批跑 120/136 PASS＋12 ENV＋4 FAIL，单跑裁定 hist/jspar/polish/opfs 全 PASS，裁定后 **124 驱动 PASS＋12 环境单列、零未解释 FAIL**（含 default 125 PASS；VM 两度换代恢复断点续跑、全程同一构建）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 42,263,712 B／MD5 `ce13f5b3…`，存 state/clip-s1/Image-clip-s1-final。演示视频 results/demo-clip-s1.mp4（56 秒）。残余：caps 明标、图片不持久、share files/POST share_target 不支持、paste 无 prompt。**无新包**（商店仍 23 包、邮箱 mail 1.4）。**浏览器面：Clipboard＋execCommand 子集＋Web Share＋share_target 接收落地。**细节见 CHECKPOINT.md CLIP-S1 节。
- **CRED-S1 Credential Management＋WebAuthn 子集（2026-12-22 收官）**：只进 BUILD_UI（新 cred.c JS 面＋ui.c 宿主仓/对话框/保险箱联动＋jsrun 接线/live 表＋build.sh cred.o＋夹具 /cred.html、/cred-demo.html＋ui-drive cred 模式）。navigator.credentials get/store/preventSilentAccess＋PasswordCredential 子集（form 形式明标不支持），保险箱联动（store 镜像进已解锁保险箱、get 读保险箱条目；联动腿未夹具实测如实标）；PublicKeyCredential create/get、attestation none、ES256 真 P-256 签名、authenticatorData/clientDataJSON、CBOR attestationObject/COSE、signCount 递增、SPKI getPublicKey；平台认证器模拟明标（无生物识别/安全芯片归真机，uvpaa 如实 false），条件式 mediation 子集（有凭证对话框、无凭证 resolve null 明标偏离、无 autofill）；secure context 门、rpId 校验 SecurityError、alg/exclude/abort/单 pending 错误腿明标；kv `cred` 持久、私钥密码 kv 明文口径不外发。新 cred 模式 PASS（双启：store/silent/prevent/错误腿/optional get/create/断言/conditional/exclude/取消 NotAllowedError/boot2 pw=1 pk=1 signCount 3，宿主侧 P-256 验签＋CBOR/clientDataJSON 对拍全过，截图 results/parallel-cred-*.png）。138 模式回归批跑 118/137 PASS＋12 ENV＋7 FAIL，单跑裁定 idb/live/nettiles/tabs2/polish/video6/http2 全 PASS，裁定后 **125 驱动 PASS＋12 环境单列、零未解释 FAIL**（含 default 126 PASS；VM 三度换代恢复断点续跑、全程同一构建）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 42,299,408 B／MD5 `6c1658c2…`，存 state/cred-s1/Image-cred-s1-final。演示视频 results/demo-cred-s1.mp4（55 秒）。残余：认证器模拟/attestation none/ES256 only/条件式无 autofill/单 pending/Federated absent/保险箱联动与 insecure 腿未实测/kv 明文。**无新包**（商店仍 23 包、邮箱 mail 1.4）。**浏览器面：Credential Management＋WebAuthn ES256 子集落地。**细节见 CHECKPOINT.md CRED-S1 节。
- **PAY-S1 Payment Request 子集（2026-12-22 收官）**：只进 BUILD_UI（新 pay.c JS 面＋ui.c 原生支付面板＋jsrun 接线/live 表＋build.sh pay.o＋夹具 /pay.html、/pay-demo.html＋ui-drive pay 模式）。构造同步校验（methodData/total/currency RangeError/value 与负总额 TypeError/shippingType）；仅 basic-card＋模拟测试卡 4242…4242 双明标、无真支付通道不碰真卡号，URL/第三方方式明标不支持（canMakePayment/hasEnrolledInstrument 如实 false、show NotSupportedError）；show 原生面板（总额/items/测试卡/shipping）、Pay→PaymentResponse＋processing、complete success/fail、retry 重开、Cancel/abort AbortError、show 二次 InvalidStateError；shipping 地址/选项变更事件＋updateWith 应用新总额，paymentmethodchange 不派发明标。新 pay 模式 PASS（面板像素断言、事件 updateWith 11.80→16.80、retry/complete 全腿、错误腿齐全，截图 results/parallel-pay-*.png）。139 模式回归批跑 122/138 PASS＋12 ENV＋4 FAIL，单跑裁定 forms/mapui2/storage/video3 全 PASS，裁定后 **126 驱动 PASS＋12 环境单列、零未解释 FAIL**（含 default 127 PASS；VM 两度换代恢复断点续跑、全程同一构建）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 42,320,528 B／MD5 `58ebd503…`，存 state/pay-s1/Image-pay-s1-final。演示视频 results/demo-pay-s1.mp4（49 秒）。残余：模拟卡无真通道/仅 basic-card/测试身份地址/insecure 腿未实测。**无新包**（商店仍 23 包、邮箱 mail 1.4）。**浏览器面：Payment Request basic-card 子集落地。**细节见 CHECKPOINT.md PAY-S1 节。
- **WEBUSB-S1 WebUSB＋Web Bluetooth＋Web NFC 子集（2026-12-22 收官）**：只进 BUILD_UI（新 webusb.c JS 面＋ui.c 原生 device picker＋jsrun 接线/live 表＋build.sh webusb.o＋device.c permissions usb/bluetooth/nfc prompt＋夹具 /webusb.html、/webusb-demo.html＋ui-drive webusb 模式）。全部硬件模拟明标：两虚拟 USB gadget（loopback echo＋sensor）、一虚拟 BLE 外设（heart-rate/battery/echo GATT）、一虚拟 NFC tag，不触真实总线/射频；secure context only、原生 picker 选设备/取消（USB/BT NotFoundError、NFC AbortError）、USB grant 仅页面会话、无 user-activation 门明标。新 webusb 模式 PASS（load/USB picker+echo+control+forget+cancel/BT GATT+notify+disconnect+cancel/NFC scan+write+rescan+cancel 全腿，截图 results/parallel-webusb-*.png）。140 模式回归批跑 122/139 PASS＋12 ENV＋5 FAIL，单跑裁定 conn/dl2/dns3/hist/mail 全 PASS，裁定后 **127 驱动 PASS＋12 环境单列、零未解释 FAIL**（含 default 128 PASS；VM 两度换代恢复断点续跑、全程同一构建）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 42,363,176 B／MD5 `8c33b504…`，存 state/webusb-s1/Image-webusb-s1-final。演示视频 results/demo-webusb-s1.mp4（70 秒）。残余：全模拟无真硬件/grant 不持久/无 activation 门/单 picker/insecure 腿未实测。**无新包**（商店仍 23 包、邮箱 mail 1.4）。**浏览器面：WebUSB＋Web Bluetooth＋Web NFC 子集落地。**细节见 CHECKPOINT.md WEBUSB-S1 节。
- **MSESSION-S1 Media Session＋Document PiP 子集（2026-12-23 收官）**：只进 BUILD_UI（新 msession.c JS 面＋ui.c 系统媒体卡/Document PiP overlay 宿主引擎＋jsrun 接线/live 表＋build.sh msession.o＋夹具 /msession.html、/msession-demo.html＋ui-drive msession 模式）。navigator.mediaSession metadata/playbackState/setActionHandler 八动作/setPositionState 规范形校验；shade 与锁屏共用媒体卡（web 会话优先、否则原生音乐，web 按钮排队 action 给 handler、进度条 seekto、原生按钮直驱 mus_*，无 handler no-op 明标）；documentPictureInPicture.requestWindow 悬浮窗（尺寸钳制明标、body.appendChild 真移动元素、live text flow 渲染、含 video 画帧、enter/pagehide、与 MEDIA-S3 video PiP 分离 overlay 可同开）；secure 门只加 requestWindow、无 activation 门明标。新 msession 模式 PASS（原生卡/load 校验腿/shade 卡像素＋按钮全达 handler 真控 audio/DPIP 开关移动恢复/锁屏卡不解锁，截图 results/parallel-msession-*.png）。141 模式回归批跑 125/140 PASS＋12 ENV＋3 FAIL，单跑裁定 live/persist2/video4 全 PASS，裁定后 **128 驱动 PASS＋12 环境单列、零未解释 FAIL**（含 default 129 PASS；VM 三度换代恢复断点续跑；回归后卡几何微调、封存构建 msession/notif/lock 复验 PASS）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 42,383,752 B／MD5 `c5eb305c…`，存 state/msession-s1/Image-msession-s1-final。演示视频 results/demo-msession-s1.mp4（73.5 秒）。残余：artwork 不渲染/setCameraActive/setMicrophoneActive absent/metadata 快照不刷新/负 rate 外推按 0/原生自动下一曲在 shade 锁屏不推进/DPIP 无 CSS layout。**无新包**（商店仍 23 包、邮箱 mail 1.4）。**浏览器面：Media Session＋系统媒体卡＋Document PiP 子集落地。**细节见 CHECKPOINT.md MSESSION-S1 节。
- **SPEECH-S1 Web Speech 子集（2026-12-23 收官）**：只进 BUILD_UI（新 speech.c＋ui.c 麦克风权限仓/原生对话框/virtio-snd TX mode 8＋device.c permissions microphone 实时仓＋jsrun 接线/live 表＋build.sh speech.o＋夹具 /speech.html、/speech-demo.html＋ui-drive speech 模式）。speechSynthesis 两本地 simulated 声音（en-US default/zh-CN）、speak/pause/resume/cancel、utterance rate/pitch/volume 钳制、start/词级 boundary/end/pause/resume/error（interrupted/canceled）；真共振峰合成（喉源＋三路 formant、擦音噪声、英文 G2P-lite、中文拼音＋声调、8000Hz PCM 经 TX mode 8，无声卡虚拟时钟明标）。SpeechRecognition **完全模拟明标**（无麦克风/ASR 归真机）：每 origin 麦克风权限对话框＋kv 持久、事件序 start→…→interim→final→…→end、轮换 transcript＋注入钩子、continuous/stop/abort、grammar 忽略明标。新 speech 模式 PASS 双启（合成事件序/队列/暂停/取消/中文、对话框像素、识别 grant/inject/abort/deny、WAV RMS=1416 peak=9416、boot2 perms=2 不再弹框，截图 results/parallel-speech-*.png）。142 模式回归批跑 125/141 PASS＋12 ENV＋4 FAIL，单跑裁定 idb/storage/video5/video4 全 PASS，裁定后 **129 驱动 PASS＋12 环境单列、零未解释 FAIL**（含 default 130 PASS；VM 三度换代恢复断点续跑、128 假 FAIL 剔除重跑、全程同一构建）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 42,421,576 B／MD5 `26844589…`，存 state/speech-s1/Image-speech-s1-final。演示视频 results/demo-speech-s1.mp4（58 秒）。残余：G2P-lite/中文常用字表/共振峰近似、识别全模拟、注入钩子非标准、grammar 忽略、单会话、caps。**无新包**（商店仍 23 包、邮箱 mail 1.4）。**浏览器面：Web Speech 子集落地。**细节见 CHECKPOINT.md SPEECH-S1 节。
- **FILEAPI-S1 File System Access＋拖放子集（2026-12-23 收官）**：只进 BUILD_UI（JS 面进 jsrun.c 复用 OPFS handle 类、host 引擎进 ui.c、夹具 /fileapi.html、/fileapi-demo.html＋/upecho＋ui-drive fileapi 模式）。共享文件区扁平树（种子 12 条目）kv `fileapi` 持久（条目＋per-origin read/write grant 覆盖子树，上限 ≤64 条目/单文件 ≤4096B/序列化 ≤8176B 明标）；共享路径 `/` 前缀路由、DL 已完成下载只读虚拟文件进 /Downloads、Files 应用文档分类联动。showOpen/Save/DirectoryPicker 原生 sheet（accept 扩展名过滤、multiple、suggestedName、startIn、取消 AbortError）；query/requestPermission 原生对话框＋handle 操作强制检查。HTML 拖放全事件＋DataTransfer/DragEvent/dispatchEvent、页面内拖、长按 picker 文件拖入模拟明标（只对 drop listener 元素武装）。input type=file（fakepath、FileList、change、accept/multiple、urlencoded 文件名、multipart 原生提交 cap 1024 明标）。新 fileapi 模式 PASS 双启（open/multi/save/dir/cancel/deny/synth/拖放/文件拖入/input/multipart/boot2 ents=13 grants=5 无对话框/Files 联动，截图 results/parallel-fileapi-*.png）。143 模式回归批跑 120/142 PASS＋11 ENV＋11 FAIL，单跑裁定 jsdom/storage/settings 全 PASS、kv/persist/persist2/settings 为 fileapi kv 键计数 +1 同步期望后全 PASS、css10/animapi 为本步真回归修复后 PASS（封存构建 css10＋animapi＋fileapi 复验）、css4/css5/nettiles 转环境签名，裁定后 **128 驱动 PASS＋14 环境单列、零未解释 FAIL**（含 default 129 PASS；VM 多度换代恢复断点续跑）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、longos-419 未动）；UI 构建 42,463,208 B／MD5 `b440a159…`，存 state/fileapi-s1/Image-fileapi-s1-final。演示视频 results/demo-fileapi-s1.mp4（58.8 秒，1.6x 回放）。残余：小配额/DL 虚拟只读 cap/accept mime 不建模/迭代无权限空/setDragImage noop/文件拖入模拟/multipart cap。**无新包**（商店仍 23 包、邮箱 mail 1.4）。**浏览器面：File System Access＋HTML 拖放＋input type=file 落地。**细节见 CHECKPOINT.md FILEAPI-S1 节。
- **MIDI-S1 Web MIDI＋Gamepad 子集收官（2026-12-23）**：只进 BUILD_UI（新 midi.c 1644 行＋ui.c sysex 宿主引擎/原生对话框＋jsrun 接线/live 表 MIDI 槽＋device.c permissions 联动）。全部硬件模拟明标（虚拟输入 sim-keys-in、虚拟输出 sim-synth-out/sim-thru-out 回环、虚拟手柄 AlexSim Pad standard mapping 17 buttons/4 axes，真外设归真机）。requestMIDIAccess secure 门、sysex 对话框按 origin 持久化（kv midi）、inputs/outputs Map 形、open/close 两级 statechange、onmidimessage 音符发生器（700ms 交替 60/64/67/72）、send 时间戳调度＋clear()、消息校验无 running status 明标；getGamepads 长度 4、加载约 800ms gamepadconnected（无 user-activation 门明标）、buttons/axes 确定性图案、vibrationActuator.playEffect 模拟（complete/preempted）、非标准断开/重连模拟钩子。顺手修复 FILEAPI-S1 live 表填充偏移错位（speech 表从未入 blob）。新 midi 模式 PASS 双启（load/midi-run/sysex 同意＋deny SecurityError/pad-run/pad-disconnect/boot2 perms=2 无对话框，截图 results/parallel-midi-*.png）。144 模式回归批跑 125/143 PASS＋12 ENV＋6 FAIL，单跑裁定 ipv6/live/resume/vorbis/video5 全 PASS、ws 定罪驱动竞态改 wait 后 PASS，裁定后 **131 驱动 PASS＋12 环境单列、零未解释 FAIL**（含 default 132 PASS；VM 三度换代恢复断点续跑）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、longos-419 未动）；UI 构建 42,494,528 B／MD5 `76d903f3…`，存 state/midi-s1/Image-midi-s1-final。演示视频 results/demo-midi-s1.mp4（58 秒）。残余：虚拟回环/确定性手柄/无真马达/无 running status/单 sysex prompt/调度上限 16。**无新包**（商店仍 23 包、邮箱 mail 1.4）。**浏览器面：Web MIDI＋Gamepad API 落地，硬件模拟明标。**细节见 CHECKPOINT.md MIDI-S1 节。
- **SERIAL-S1 Web Serial＋WebHID 子集收官（2026-12-24）**：只进 BUILD_UI（新 serial.c 1819 行＋ui.c picker kind 4/5＋webusb picker busy 互斥＋jsrun 接线/live 表 SERIAL 槽＋device.c permissions serial/hid prompt）。全部硬件模拟明标（虚拟串口 Loopback 1209:0004 回环 echo、Sensor 1209:0005 回 TEMP=25.0；虚拟 HID Keyboard 1209:0006、Sensor 1209:0007，真硬件归真机）。navigator.serial requestPort picker/filters/getPorts/connect-disconnect、SerialPort open baudRate 校验/readable-writable 流（单锁、pending read、无 BYOB 明标）/setSignals-getSignals 模拟线/forget；navigator.hid requestDevice filters 必填/resolve 数组/getDevices、HIDDevice collections/sendReport echo inputreport/feature report。secure 门、grant 仅页面会话、无 activation 门明标。新 serial 模式首跑 PASS（load/serial/sensor/cancel/hid/hid-cancel 全腿，截图 results/parallel-serial-*.png）。145 模式回归批跑 128/144 PASS＋14 ENV＋2 FAIL，单跑裁定 video/nettiles 全 PASS，裁定后 **130 驱动 PASS＋14 环境单列、零未解释 FAIL**（含 default 131 PASS；VM 两度换代恢复断点续跑、全程同一构建）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 42,524,384 B／MD5 `01c299c4…`，存 state/serial-s1/Image-serial-s1-final。演示视频 results/demo-serial-s1.mp4（60 秒）。残余：虚拟回环/grant 不持久/流单锁/HID items 空/inputreport 仅 echo/insecure 腿未实测。**无新包**（商店仍 23 包、邮箱 mail 1.4）。**浏览器面：Web Serial＋WebHID 子集落地，硬件模拟明标。**细节见 CHECKPOINT.md SERIAL-S1 节。
- **ENCODER-S1 WebCodecs 编码器子集收官（2026-12-24）**：只进 BUILD_UI（新 encoder.c/encoder.h 编码核＋enc_vp8tab.h＋codecs.c VideoEncoder/AudioEncoder 真实现＋build.sh encoder.o＋夹具 /encoder.html、/encoder-demo.html＋ui-drive encoder 模式；旧 CODECS encoder 腿改 supported 保持 32 腿）。VideoEncoder vp8（intra-only DC 预测、loop filter 0、任意宽高 ≤640x480）＋avc1/avc3（H.264 Baseline intra-only CAVLC、IDR/delta、去块关闭、偶数尺寸、avcC/Annex B 双路）；AudioEncoder opus（CELT-only mono 48kHz 20ms、intra energy、120 样本 lookahead 一帧滞后 flush 补零）＋mp4a.40.2（AAC-LC long windows、无 TNS/PNS/MS、简化 scalefactor）；bitrate 粗映射明标，isConfigSupported 如实（vp09/av01/hev1 编码、opus stereo、HE-AAC/mp3/flac 均 false）。宿主 ffmpeg 对拍四路可解（Opus corr 0.997）。新 encoder 模式 PASS 16/16（编码回喂自家解码器像素/波形往返＋错误腿＋reset/flush 语义，截图 results/parallel-encoder-page.png），codecs 复验 32/32。146 模式回归批跑 126/145 PASS＋13 ENV＋6 FAIL，单跑裁定 idb/music/nettiles/persist2/storage/web 全 PASS，裁定后 **132 驱动 PASS＋13 环境单列、零未解释 FAIL**（含 default 133 PASS；VM 三度换代恢复断点续跑、全程同一构建）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 42,600,800 B／MD5 `92ba8220…`，存 state/encoder-s1/Image-encoder-s1-final。演示视频 results/demo-encoder-s1.mp4（68 秒）。残余：intra-only、VP8 DC-only、Opus CELT mono 一帧滞后、AAC long windows、bitrate 粗映射、同步编码。**无新包**（商店仍 23 包、邮箱 mail 1.4）。**浏览器面：WebCodecs 编码器子集落地。**细节见 CHECKPOINT.md ENCODER-S1 节。
- **RECORD-S1 getUserMedia＋MediaRecorder 子集收官（2026-12-24）**：只进 BUILD_UI（新 record.c＋ui.c camera 权限仓/对话框＋jsrun 接线/live 表 RECORD 槽＋canvas.captureStream＋device.c camera 实时仓＋夹具 /record.html、/record-demo.html＋ui-drive record 模式）。**捕获全模拟明标**：虚拟摄像头动画测试图、虚拟麦克风 440Hz 正弦（真件归真机）；getUserMedia 约束子集（exact 超限 OverconstrainedError）、camera→mic 双对话框 grant 按 origin 持久、enumerateDevices label 门、MediaStream/track 全面、canvas.captureStream 真像素；MediaRecorder 真 WebM mux（VP8 intra＋Opus、timeslice 分片、pause/resume/requestData、isTypeSupported 如实）产物 MSE 回放自家播放器验证（duration 2.067、320x240）。新 record 模式 PASS 双启（load/get/record 91KB/play/canvas 10KB/pause/stop/deny/boot2 无框）。147 模式回归批跑 127/146 PASS＋14 ENV＋5 FAIL，裁定 conn/hist PASS、tabs2/vorbis 本步真回归（live blob 1536K 溢出升 2048K 后复验 PASS）、nettiles 转环境，裁定后 **131 驱动 PASS＋15 环境单列、零未解释 FAIL**（含 default 132 PASS；VM 多度换代恢复断点续跑）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 42,634,816 B／MD5 `a0fbc671…`，存 state/record-s1/Image-record-s1-final。演示视频 results/demo-record-s1.mp4（67 秒）。残余：模拟捕获、VP8 intra 体积大、无 Duration、Blob URL 直播不支持走 MSE。**无新包**（商店仍 23 包、邮箱 mail 1.4）。**浏览器面：getUserMedia＋captureStream＋MediaRecorder 落地。**细节见 CHECKPOINT.md RECORD-S1 节。
- **RTC-S3 WebRTC 音视频轨子集收官（2026-12-24）**：只进 BUILD_UI（rtc.c 媒体面＋record.c 桥/remote 轨＋ui.c 共享 VP8 解码桥/帧注入＋jsrun.c srcObject MediaStream＋夹具 /rtcmedia.html、/rtcmedia-demo.html＋ui-drive rtcmedia 模式；既有 rtc 夹具 nomedia 断言改 media-api）。**addTrack/addTransceiver**（direction/streams、getSenders/getReceivers/getTransceivers、removeTrack、replaceTrack kind 不符 reject、每 PC ≤4 transceiver）；**SDP** m=audio opus PT111＋m=video VP8 PT96（SAVPF/rtcp-mux/ssrc/msid/bundle、方向协商 currentDirection、远端段自动建 recvonly）；**RTP/SRTP** VP8 RFC7741 分片＋Opus RFC7587、SRTP AES128_CM_HMAC_SHA1_80（RFC3711 KDF 宿主对附录 B.3 向量逐字节验、ROC A.1 估计）、RFC5764 DTLS-SRTP exporter、SRTCP SR/RR/PLI 全真；发送复用 ENCODER-S1 VP8 intra＋Opus CELT mono 核（虚拟摄像头/麦克风/canvas.captureStream），接收 VP8 重组→共享解码实例（关键帧 reset、inter 仅续同一流明标）→remote track、Opus 逐包解码只测量不出声明标；**ontrack＋video.srcObject 上屏**（本地预览同路）；**getStats 子集** outbound/inbound-rtp/codec/candidate-pair 真计数、jitter 恒 0 明标。新 rtcmedia 模式 PASS（双端通话 media-flow 双向 frames≥10＋音频样本≥4800、stats、DataChannel 共存、replaceTrack 后远端切 canvas 绿屏截图目检、色条像素断言全过、零 srtp auth fail）；交叉 rtc/record/codecs/encoder/tabs2 全 PASS。148 模式回归批跑 131/147 PASS＋13 ENV＋3 FAIL，storage/video2/http2 单跑裁定全 PASS，裁定后 **134 驱动 PASS＋13 环境单列、零未解释 FAIL**（含 default 135 PASS；sattiles/nettiles 本轮真 PASS；VM 三度换代恢复断点续跑、全程同一构建）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 42,663,232 B／MD5 `4b20db66…`，存 state/rtc-s3/Image-rtc-s3-final。演示视频 results/demo-rtc-s3.mp4（66 秒）。残余：真公网 ICE/TURN/真浏览器互通未验、renegotiation/simulcast/RTX/FEC 不做、VP8 intra-only、远端音频不出声。**无新包**（商店仍 23 包、邮箱 mail 1.4）。**浏览器面：WebRTC 音视频轨（addTrack/SDP/RTP/SRTP/SRTCP/ontrack/replaceTrack/getStats/srcObject）落地，同页双 PC 回环全双工验证。**细节见 CHECKPOINT.md RTC-S3 节。
- **BGSYNC-S1 Background Sync/Fetch＋Badging 子集收官（2026-12-25）**：只进 BUILD_UI（新 bgsync.c JS 面＋ui.c 宿主引擎＋sw.c 六新事件＋jsrun 接线/live 表＋device.c permissions＋build.sh bgsync.o＋夹具 /bgsync.html、/bgsync-demo.html、/bgsync-sw.js＋ui-drive bgsync 模式）。**sync** register/getTags、事件派发 waitUntil 泵、失败 3s backoff 共 3 attempts lastChance、离线排队已实现未实测翻转明标；**periodicSync** register/getTags/unregister、minInterval 默认 12h/10s 加速地板、无 prompt granted；**backgroundFetch** fetch/get/getIds、≤4×4 只 GET、16KiB Range 分块与 DL 区联动、progress 事件逐块、failureReason 分型（download-total-exceeded/bad-status/fetch-error/quota-exceeded/aborted）、records/responseReady 全 body cap 256KiB、abort、shade 进度卡点卡 backgroundfetchclick、SW success/fail/abort/click 全派发；**badging** setAppBadge/clearAppBadge 按 origin 存、启动器 grid/dock 红角标真渲染、PWA 图标优先否则浏览器图标近似明标；kv `bgsync` 持久、只在真使用后写入。新 bgsync 模式 PASS 双启（sync outbox＋retry attempt2、periodic fire、bgfetch 6 块 progress/body 校验和、shade 点卡、双 failureReason、abort、dock 角标像素 set/clear、装 PWA 后角标移 PWA 图标、boot2 LOAD periodic=1/badges=1/fetches=4＋角标像素持久＋sync refire，截图 results/parallel-bgsync-*.png）。149 模式回归批跑 **136 驱动 PASS＋12 环境单列、零 FAIL**（含 default 137 PASS；live/sattiles/nettiles 本轮真 PASS；VM 两度换代恢复断点续跑、全程同一构建）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 42,700,128 B／MD5 `6ab2f18a…`，存 state/bgsync-s1/Image-bgsync-s1-final。演示视频 results/demo-bgsync-s1.mp4（65 秒）。残余：离线翻转/drop 全败/periodic unregister/bgfetch match/flag/99+/worker badge 未实测、跨重启不续传、Push 仍不做。**无新包**（商店仍 23 包、邮箱 mail 1.4）。**浏览器面：Background Sync＋Periodic Sync＋Background Fetch＋Badging 子集落地。**细节见 CHECKPOINT.md BGSYNC-S1 节。
- **INTL-S1 Intl 国际化子集收官（2026-12-25）**：只进 BUILD_UI（新 intl.c 内嵌 JS 程序＋jsrun/worker/sw 三 realm 懒安装接线＋build.sh intl.o＋夹具 /intl.html、/intl-demo.html、/intl-worker.js＋ui-drive intl 模式）。Intl.DateTimeFormat/NumberFormat/RelativeTimeFormat/ListFormat/PluralRules/Collator/Segmenter/DisplayNames/Locale＋getCanonicalLocales/supportedValuesOf/supportedLocalesOf，Date/Number/String locale 方法路由；仅 zh-CN/en-US 双 locale 真数据、其余回落系统默认（navigator.language 联动），六时区子集（含三地 DST、其余抛 RangeError），gregory/latn only，Collator 中文码点序、Segmenter 中文逐字明标。宿主 Node/ICU 对拍 68/68；客机 intl 模式 30 项全 ok（含 Worker realm）＋演示页双 locale 切换，截图 results/parallel-intl-*.png。懒安装（Intl getter＋原型 stub＋原生 loader 首次使用才解析）修复急切解析拖慢 realm 启动致 tabs2 keepaudio 竞态。150 模式回归 **136 驱动 PASS＋13 环境单列、零未解释 FAIL**（含 default 137 PASS；hist 时序抖动单跑 PASS、tabs2 懒安装修复 PASS、nettiles 封存构建同签名转环境；VM 三度换代＋根束刷新、回归分跨仅根束不同的构建如实记）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 42,744,416 B／MD5 `1f6529c7…`，存 state/intl-s1/Image-intl-s1-final。演示视频 results/demo-intl-s1.mp4（84 秒）。残余：双 locale/六时区/gregory/latn only、中文排序码点序、分词逐字、DisplayNames 小表。**无新包**（商店仍 23 包、邮箱 mail 1.4）。**浏览器面：Intl 国际化子集落地。**细节见 CHECKPOINT.md INTL-S1 节。
- **SENSOR-S1 Generic Sensor API 子集收官（2026-12-25）**：只进 BUILD_UI（新 sensor.c＋jsrun 接线/live 表尾追加＋device.c permissions 加 ambient-light-sensor＋build.sh sensor.o＋夹具 /sensor.html、/sensor-demo.html＋ui-drive sensor 模式）。八类传感器（Accelerometer/Linear/Gravity/Gyroscope/Magnetometer/AmbientLight/Absolute/RelativeOrientation）全模拟明标、与 DEVICE-S1 同一确定性姿态模型（重力倾斜分量、gyro 角速度、地磁/昼光明标模型、四元数 qz·qx·qy、populateMatrix）；start/stop/activate/reading/error、frequency 默认 10Hz 钳 [1,60]、referenceFrame 校验、secure 门（insecure error 腿未客机实测）、权限四名 granted 仓联动、24 对象/8 监听上限、仅页面 realm。客机 sensor 模式 24 项全 ok＋演示页 live 读数，截图 results/parallel-sensor-*.png。151 模式回归 **138 驱动 PASS＋12 环境单列、零未解释 FAIL**（含 default 139 PASS；storage 单跑 PASS、ime 单跑转环境；VM 三度换代恢复断点续跑、全程同一构建）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 42,753,864 B／MD5 `fb4a7643…`，存 state/sensor-s1/Image-sensor-s1-final。演示视频 results/demo-sensor-s1.mp4（85 秒）。残余：模拟源、权限无 prompt、worker realm 未建模、screen==device 参考系。**无新包**（商店仍 23 包、邮箱 mail 1.4）。**浏览器面：Generic Sensor API 子集落地。**细节见 CHECKPOINT.md SENSOR-S1 节。
- **CRYPTO-S1 WebCrypto SubtleCrypto 子集收官（2026-12-26）**：只进 BUILD_UI（新 wcprim.h 原语核＋crypto.c（crypto.js 规范面＋glue 生成）＋jsrun/worker/sw 三 realm 接线＋build.sh crypto.o＋夹具 /crypto.html、/crypto-demo.html、/crypto-worker.js＋ui-drive crypto 模式）。digest SHA-1/256/384/512、HMAC、AES-GCM/CBC/CTR/KW、ECDSA/ECDH P-256、RSASSA-PKCS1-v1_5/RSA-PSS/RSA-OAEP（1024/2048）、PBKDF2/HKDF、import/export raw/jwk/spki/pkcs8、wrap/unwrap、getRandomValues/randomUUID；subtle 懒加载＋secure 门；熵源 virtio-rng/fallback 明标、非常量时间、同步计算明标。宿主对拍 test-prim 57/57 标准向量＋test-node 39/39 与 Node subtle 互通。客机 crypto 模式 31 项全 ok＋演示页，截图 results/parallel-crypto-*.png。152 模式回归 **138 驱动 PASS＋13 环境单列、零未解释 FAIL**（含 default 139 PASS；8 批内 FAIL 单跑全 PASS；VM 多度换代恢复断点续跑、孤儿 proxy 假 FAIL 段剔除重跑、全程同一构建）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 42,842,640 B／MD5 `1ddac3b8…`，存 state/crypto-s1/Image-crypto-s1-final。演示视频 results/demo-crypto-s1.mp4（80 秒）。残余：EC 仅 P-256、RSA ≤2048、CryptoKey 不跨 realm、insecure 腿未实测。**无新包**（商店仍 23 包、邮箱 mail 1.4）。**浏览器面：WebCrypto SubtleCrypto 子集落地。**细节见 CHECKPOINT.md CRYPTO-S1 节。
- **TEMPORAL-S1 Temporal API 子集收官（2026-12-26）**：只进 BUILD_UI（新 temporal.c（temporal.js 规范面生成）懒安装三 realm＋jsrun/worker/sw 接线＋build.sh temporal.o＋夹具 /temporal.html、/temporal-demo.html、/temporal-worker.js＋ui-drive temporal 模式）。Now＋Instant/ZonedDateTime/PlainDateTime/PlainDate/PlainTime/PlainYearMonth/PlainMonthDay/Duration：add/subtract/until/since/round/compare/with、overflow/disambiguation/offset 选项、ISO 解析格式化、toLocaleString 路由 INTL；日历 iso8601 only、时区 INTL 六区＋offset 区、年份 cap ±9999 明标。顺手修复 INTL 美国 DST 转换时刻公式 bug（潜伏，intl 回归 PASS）。宿主对拍 @js-temporal/polyfill 121/121。客机 temporal 模式 27 项全 ok＋演示页，截图 results/parallel-temporal-*.png。153 模式回归 **138 驱动 PASS＋14 环境单列、零未解释 FAIL**（含 default 139 PASS；4 批内 FAIL 单跑全 PASS；VM 三度换代恢复断点续跑、全程同一构建）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 42,924,752 B／MD5 `5f58aad8…`，存 state/temporal-s1/Image-temporal-s1-final。演示视频 results/demo-temporal-s1.mp4（81 秒）。残余：非 ISO 日历/六区外时区 RangeError、Duration locale 简单列表、era 未建模。**无新包**（商店仍 23 包、邮箱 mail 1.4）。**浏览器面：Temporal API 子集落地。**细节见 CHECKPOINT.md TEMPORAL-S1 节。
- **NAV-S1 View Transitions＋Navigation API 子集收官（2026-12-26）**：只进 BUILD_UI（新 nav.c＋ui.c 宿主桥（会话栈 samedoc 标志/工具栏同文档 traverse/链接 offer/VT 双快照交叉淡化）＋jsrun.c 接线（live 表尾追加偏移整体后移、location override、viewTransitionName style/computed）＋build.sh nav.o＋夹具 /nav.html、/nav-demo.html、/nav2.html＋ui-drive nav 模式）。navigation navigate/reload/traverseTo/back/forward {committed,finished}、entries/currentEntry/canGoBack/Forward、navigate 事件 intercept/preventDefault、currententrychange/navigatesuccess/navigateerror、updateCurrentEntry、dispose；history length/state/scrollRestoration/pushState/replaceState/back/forward/go（同源校验、popstate/hashchange）；同文档提交镜像会话栈 cap10、工具栏/链接 offer；跨文档先 fire navigate 可取消。VT startViewTransition update/ready/updateCallbackDone/finished/skipTransition/types/activeViewTransition，root 快照 300ms 交叉淡化，命名元素无 morph、伪元素动画不执行、跨文档 VT 不做（明标）。客机 nav 模式 23 项全 ok＋VT blend 中间 alpha 标记＋最终像素＋链接 intercept＋工具栏同文档 back 无重载＋nav2 跨文档＋演示三路由，截图 results/parallel-nav-*.png。154 模式回归 **140 驱动 PASS＋13 环境单列、零未解释 FAIL**（含 default 141 PASS；3 批内 FAIL 单跑全 PASS；VM 三度换代恢复断点续跑、全程同一构建）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 42,973,472 B／MD5 `af215cbd…`，存 state/nav-s1/Image-nav-s1-final。演示视频 results/demo-nav-s1.mp4（80 秒）。残余：VT root-only、signal plain-object、表单/下载/location 导航不 offer、key 跨加载不稳定。**无新包**（商店仍 23 包、邮箱 mail 1.4）。**浏览器面：Navigation API＋View Transitions 子集落地。**细节见 CHECKPOINT.md NAV-S1 节。
- **POP-S1 Popover＋Dialog＋Anchor 子集收官（2026-12-26）**：只进 BUILD_UI（ui.c top-layer/anchor 注册表＋UA 后调整＋backdrop/hit 门/Esc/form-dialog＋jsrun.c 状态机/元素面＋夹具 /pop.html、/pop-demo.html＋ui-drive pop 模式；无新 .c）。popover auto/manual/hint、show/hide/togglePopover、beforetoggle 可取消/toggle 排队、popovertarget invoker、light dismiss、auto/hint 堆叠规则、top layer 渲染序、:popover-open、Element.matches 新建；dialog show/showModal/close/returnValue/cancel/close 事件、模态阻断、::backdrop、:modal、form method=dialog；anchor-name/position-anchor/anchor() 基本定位＋inset 简写＋隐式 invoker anchor。客机 pop 模式 27 项全 ok＋invoker/light dismiss/manual/anchored 像素/modal backdrop 变暗＋阻断/form 关闭 rv=done/Esc cancel 两段/demo，截图 results/parallel-pop-*.png。155 模式回归 **142 驱动 PASS＋12 环境单列、零未解释 FAIL**（含 default 143 PASS；3 批内 FAIL 单跑全 PASS，http2 时序三败后 PASS＋NAV 构建对照；VM 换代抹工具链恢复断点续跑、全程同一构建）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 42,991,424 B／MD5 `4b659f15…`，存 state/pop-s1/Image-pop-s1-final。演示视频 results/demo-pop-s1.mp4（89 秒）。残余：UA 几何近似、light dismiss tap 吞、嵌套堆叠子集、command/closedby/position-area/formmethod 未做、anchor 名小写。**无新包**（商店仍 23 包、邮箱 mail 1.4）。**浏览器面：Popover＋Dialog＋Anchor 子集落地。**细节见 CHECKPOINT.md POP-S1 节。
- **SHADOW-S1 Shadow DOM＋Custom Elements 子集收官（2026-12-26）**：只进 BUILD_UI（新 shadow.c＋ui.c shadow 注册表/扁平树/序列化展开/样式改写＋jsrun.c 监听表自定义名/变异钩子/事件派发重构＋build.sh shadow.o＋夹具 /shadow.html、/shadow-demo.html＋ui-drive shadow 模式）。customElements.define/get/whenDefined、升级身份保持、生命周期 connected/disconnected/attributeChanged（observedAttributes）、attachShadow open/closed、ShadowRoot 查询/增删/事件面、slot 分配＋fallback＋slotchange、declarative shadow DOM、样式隔离（标记属性＋sheet 改写、:host/::slotted、relayout 前预注册）、composed 事件 retarget/composedPath、Event/CustomEvent 构造器。客机 shadow 模式 34 项全 ok＋像素五色＋真 tap shadow 按钮＋demo retarget，截图 results/parallel-shadow-*.png。156 模式回归 **143 驱动 PASS＋12 环境单列、零未解释 FAIL**（含 default 144 PASS；5 批内 FAIL 单跑全 PASS；VM 换代抹工具链恢复断点续跑、全程同一构建）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 43,031,040 B／MD5 `02eea2b1…`，存 state/shadow-s1/Image-shadow-s1-final。演示视频 results/demo-shadow-s1.mp4（68 秒）。残余：32 根/32 定义上限、外部 link 不隔离、::part/adoptedStyleSheets/ElementInternals/is= 未做、worker realm 无 customElements、capture 未建模、childNodes 未做。**无新包**（商店仍 23 包、邮箱 mail 1.4）。**浏览器面：Shadow DOM＋Custom Elements 子集落地。**细节见 CHECKPOINT.md SHADOW-S1 节。
- **OBSERVER-S1 Intersection/Resize/Mutation Observer 子集收官（2026-12-27）**：只进 BUILD_UI（新 observer.c＋ui.c 几何/滚动宿主桥＋jsrun.c 接线/live 表尾追加＋build.sh observer.o＋夹具 /observer.html、/observer-demo.html＋ui-drive observer 模式；顺带补 getBoundingClientRect/scrollIntoView/offset*/client*/firstChild 等遍历面/window scrollTo/scrollX）。IO threshold/root/rootMargin、isIntersecting/intersectionRatio、滚动触发、takeRecords；RO contentRect/borderBoxSize/contentBoxSize、box 三档、循环保护 latch 8 tick；MO childList/attributes/characterData/subtree 快照 diff 模型、attributeFilter/oldValue、takeRecords、微任务一 job 一轮交错批派发。客机 observer 模式 28 项全 ok＋像素＋demo tap Add/MO 计数/自动滚动 IO 点亮，截图 results/parallel-observer-*.png。157 模式回归 **144 驱动 PASS＋12 环境单列、零未解释 FAIL**（含 default 145 PASS；3 批内 FAIL 单跑全 PASS；VM 多度换代抹工具链恢复断点续跑、全程同一构建）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、longos-419 未动）；UI 构建 43,060,632 B／MD5 `4615a53c…`，存 state/observer-s1/Image-observer-s1-final。演示视频 results/demo-observer-s1.mp4（88 秒）。残余：几何 line-model 近似、IO scrollMargin 未做、RO 无 window error 事件、MO 快照 diff 偏差与 caps、pending 不进 live blob、worker realm 无 observer、childNodes 未做。**无新包**（商店仍 23 包、邮箱 mail 1.4）。**浏览器面：Intersection/Resize/Mutation Observer 子集＋几何/滚动面落地。**细节见 CHECKPOINT.md OBSERVER-S1 节。
- **PERF-S1 Performance API 子集收官（2026-12-27）**：只进 BUILD_UI（新 perf.c＋ui.c 导航/子资源记录器＋jsrun.c 接线/fetch-XHR 资源钩子/longtask 计时/live 表尾追加＋build.sh perf.o＋夹具 /perf.html、/perf-demo.html＋ui-drive perf 模式）。performance.now/timeOrigin（origin＝导航开始、1ms 分辨率明标）、mark/measure/clear*、getEntries/ByType/ByName、PerformanceObserver（mark/measure/navigation/resource/longtask、buffered/entryTypes、takeRecords）、navigation/resource timing 真计数（串行子资源＋图片阶段补记＋fetch/XHR 完成钩、abort status 0）、longtask 真计时、performance.memory 真堆口径、legacy timing/navigation。客机 perf 模式 23 项全 ok＋像素＋demo tap Run measure/longtask，截图 results/parallel-perf-*.png。158 模式回归 **145 驱动 PASS＋12 环境单列、零未解释 FAIL**（含 default 146 PASS；批跑 50 FAIL 单跑裁定 48 PASS＋table 环境签名＋video4 时序二次 PASS，批 FAIL 簇根因夹具站顶层生成约 10s bind 超驱动期限；VM 两度换代抹工具链恢复断点续跑、全程同一构建）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、longos-419 未动）；UI 构建 43,083,696 B／MD5 `128e7034…`，存 state/perf-s1/Image-perf-s1-final。演示视频 results/demo-perf-s1.mp4（70 秒）。残余：now 1ms、navigation type 恒 navigate 且 dom/load 戳近似、resource 分相戳 0/encoded=decoded/图片时戳阶段近似/https 并行子资源不记录、detail 字符串化、observer tick 交付、paint/event 等条目未建模、caps 256/16/64、worker realm 无完整 performance。**无新包**（商店仍 23 包、邮箱 mail 1.4）。**浏览器面：Performance API 子集落地。**细节见 CHECKPOINT.md PERF-S1 节。
- **URLPAT-S1 URLPattern＋URLSearchParams 子集收官（2026-12-27）**：只进 BUILD_UI（新 urlpat.c 生成物＋jsrun/worker/sw 三 realm 懒安装接线＋build.sh urlpat.o＋夹具 /urlpat.html、/urlpat-demo.html＋ui-drive urlpat 模式）。URLPattern 字符串/对象 init、baseURL、ignoreCase、test/exec 分组捕获、命名组/匿名正则组/通配/{} 组/?+* 修饰符、八组件模式、hasRegExpGroups；URLSearchParams 全常用面（此前全缺）；URL 由 stub 升级真组件解析＋live searchParams＋canParse/parse（保留 createObjectURL 静态）。宿主对拍 Node 原生 90/90。客机 urlpat 模式 21 项全 ok＋像素＋demo tap，截图 results/parallel-urlpat-*.png。159 模式回归 **145 驱动 PASS＋13 环境单列、零未解释 FAIL**（含 default 146 PASS；5 批 FAIL 单跑裁定 hist/media3/perf/svg2 PASS＋https 环境签名；VM 两度换代抹工具链恢复断点续跑、全程同一构建）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、longos-419 未动）；UI 构建 43,125,440 B／MD5 `5276d3f0…`，存 state/urlpat-s1/Image-urlpat-s1-final。演示视频 results/demo-urlpat-s1.mp4（54 秒）。残余：无 IDNA/punycode、IPv6 字面 hostname 模式抛 TypeError、模式 pathname 不做 dot-segment 移除、自定义正则嵌套捕获组拒绝。**无新包**（商店仍 23 包、邮箱 mail 1.4）。**浏览器面：URLPattern＋URLSearchParams 子集落地。**细节见 CHECKPOINT.md URLPAT-S1 节。
- **STREAM-S1 Streams API 子集收官（2026-12-28）**：只进 BUILD_UI（新 stream.c 生成物＋jsrun/worker/sw 三 realm 懒安装接线＋build.sh stream.o＋夹具 /stream.html、/stream-demo.html、/stream.txt＋ui-drive stream 模式）。Readable/Writable/Transform 三类（underlying source/sink/transformer、reader/writer 锁、tee、pipeTo/pipeThrough、desiredSize/highWaterMark 背压、BYOB 子集、async iteration、ReadableStream.from）；TextEncoderStream/TextDecoderStream（UTF-8 流式、跨 chunk 多字节）；CompressionStream/DecompressionStream gzip/deflate/deflate-raw（压缩 stored-block 明标、解压完整 inflate 整缓冲明标）；与 fetch body/Response 互通（JS 流与 native C body 共用 prototype、body.pipeTo/tee、Response(stream)、fetch 上传流缓冲明标）。宿主 44/44（含 Node zlib 三格式互验）。客机 stream 模式 27 项全 ok＋像素＋demo tap，截图 results/parallel-stream-*.png。160 模式回归 **146 驱动 PASS＋12 环境单列＋1 既存 perf（封存构建同签名）、零本步未解释 FAIL**（含 default 147 PASS；5 批 FAIL 单跑裁定 vorbis/hist/persist/storage PASS＋perf 既存；VM 换代抹工具链恢复断点续跑、全程同一构建）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、longos-419 未动）；UI 构建 43,183,904 B／MD5 `a514ec35…`，存 state/stream-s1/Image-stream-s1-final。演示视频 results/demo-stream-s1.mp4（70 秒）。残余：无 transferable streams、TextDecoder 仅 UTF-8、压缩无缩减/解压整缓冲、上传缓冲。**无新包**（商店仍 23 包、邮箱 mail 1.4）。**浏览器面：Streams API 子集落地。**细节见 CHECKPOINT.md STREAM-S1 节。
- **A11Y-S1 无障碍/ARIA 子集收官（2026-12-28）**：只进 BUILD_UI（新 a11y.c＋jsrun 焦点模型/键盘事件/ARIA 反射/live 表尾追加＋ui.c 设置「朗读」节/朗读面板/焦点环/键盘路由/prefers 媒体查询/:focus-visible＋pwa.c matchMedia prefers＋speech.c announce/cancel＋build.sh a11y.o＋夹具 /a11y.html、/a11y-demo.html＋ui-drive a11y 模式）。ARIA 52 项 IDL 反射（role/aria* 字符串、ValueNow/Min/Max 数值、computedRole/computedName、tabIndex、hidden）＋角色计算（known 约 80、explicit 首已知 token、implicit HTML-AAM 子集）＋可访问名/描述计算（labelledby referenced hidden 计入、aria-label、label/alt/value/legend/figcaption/name-from-content/placeholder/title、describedby/aria-description）＋accessibility tree 快照（generic/none 剪除提升、hidden 剪除、cap 256）＋朗读面板 sheet（上一项/下一项/朗读当前、tap 行聚焦）＋焦点播报走 SPEECH 合成（名＋英文 role＋state 词）＋live region（polite/assertive、250ms 轮询 cap 16、assertive 先 cancel）＋统一焦点模型（focusout→blur→focusin→focus＋relatedTarget、activeElement）＋键盘 Tab/Shift+Tab tabindex 序/Enter/Space 激活/keydown-keyup 真派发＋:focus-visible 模态＋UA 黄色焦点环（文本/select 字段不画）＋prefers-reduced-motion/contrast 双路（CSS mq＋matchMedia＋change 事件）联动设置三开关。客机 a11y 模式 16 项全 ok＋live/Tab 8 站序/面板/MQCHANGE/demo Save 全腿，截图 results/parallel-a11y-*.png；交叉 css10/forms/jsdom/shadow/observer/pwa/settings/tabs2/speech/pop/nav/clip 先行 PASS。161 模式回归 **148 驱动 PASS＋12 环境单列、零未解释 FAIL**（含 default 149 PASS；8 批 FAIL 单跑裁定全 PASS，resume 第二跑；VM 两度换代恢复断点续跑、15 条污染裁剪重跑、全程同一构建）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 构建 43,225,864 B／MD5 `2fd2daa8…`，存 state/a11y-s1/Image-a11y-s1-final。演示视频 results/demo-a11y-s1.mp4（70 秒）。残余：display:none 引用内容不贡献名（DOM 解析边界）、无 generated content 名、shadow 无 slot 拼接、树 cap 256/live 轮询、播报英文 role/state、focus() 宽容偏离、hasFocus 恒 true、worker realm 无 a11y。**无新包**（商店仍 23 包、邮箱 mail 1.4）。**浏览器面：ARIA 反射＋可访问名/描述＋朗读面板＋键盘焦点序＋prefers 联动落地。**细节见 CHECKPOINT.md A11Y-S1 节。
- **INPUT-S1 Pointer/Touch Events 子集收官（2026-12-28）**：只进 BUILD_UI（新 input.c＋jsrun 接线/live 表尾追加＋ui.c touch-action/virtio-mouse/gesture hooks＋build.sh input.o＋夹具 /input.html、/input-demo.html＋ui-drive input 模式）。pointerdown/up/move/cancel/over/out/enter/leave、got/lostpointercapture＋set/release/hasPointerCapture（implicit+explicit）、mousedown/up/move/over/out/enter/leave、dblclick（detail 2）、contextmenu（长按 800ms＋右键路）、wheel、touchstart/move/end/cancel（changedTouches 真语义）、touch-action auto/none/pan-x/pan-y/manipulation 祖先求交＋scroll takeover（pointercancel＋touchcancel）、preventDefault 抑制链、构造器 Mouse/Pointer/Wheel/Touch/TouchEvent、navigator.maxTouchPoints=1 如实。客机 input 模式全腿 PASS（tap 序串精确、capture drag、touch-action none、hover relatedTarget、模拟多点、wheel prevent/scroll、scroll takeover scroll=299）；交叉 css10/forms/forms2/jsdom/shadow/observer/pop/nav/clip/fileapi/a11y/tabs2 12/12。162 模式回归 **149 驱动 PASS＋12 环境单列、零未解释 FAIL**（含 default 150 PASS；3 批 FAIL 单跑裁定全 PASS；VM 三度换代恢复断点续跑、全程同一构建；演示首跑发现 contextmenu suppress 未清除真 bug 已修、修复构建复验 input/a11y/pop/forms PASS、其余模式为修复前构建证据如实记）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、longos-419 未动）；UI 封存构建（修复构建）MD5 `faec5fd67…`，存 state/input-s1/Image-input-s1-final。演示视频 results/demo-input-s1.mp4（70 秒）。残余：单接触真机面、pressure/width/height 模拟值、wheel/第二接触点 sim hook 明标（rig 注入不可达）、右键 rig 不可测、on* handler 与 window/document 监听不做、getPredictedEvents 不做、worker realm 无 input。**无新包**（商店仍 23 包、邮箱 mail 1.4）。**浏览器面：Pointer/Touch/Mouse/Wheel 事件＋pointer capture＋touch-action 子集落地。**细节见 CHECKPOINT.md INPUT-S1 节。

**SEL-S1 Selection/Range＋编辑子集（2026-12-28 收官）**：新 sel.c 约 74KB＋ui.c/jsrun.c 接线（只进 BUILD_UI）。Range 全常用面（setStart/End、selectNode、collapse、clone/extract/delete/surround/insertNode、compareBoundaryPoints/comparePoint/isPointInRange/intersectsNode、createContextualFragment、getClientRects 单 union 盒明标）、Selection 单例单 range（addRange/extend/selectAllChildren/modify/deleteFromDocument、selectionchange tick 派发）、contenteditable 编辑（tap 种光标、打字/Backspace/Enter `<br>`/方向键 Shift 扩展/Ctrl+A/B/I/U、beforeinput/input）、execCommand 扩展 CLIP（copy/cut/paste 兼文档选区、insertText/insertHTML、bold/italic/underline/strikeThrough 包裹解包 toggle、queryCommandState；undo/redo 回 false 明标）、字段 selectionStart/End/setSelectionRange/setRangeText（UTF-16 口径）。顺手补 createTextNode/createDocumentFragment。客机 sel 模式全腿 PASS（载入八腿＋真输入编辑＋Bold＋demo）；交叉 11/11。163 模式回归 **150 驱动 PASS＋12 环境单列、零未解释 FAIL**（含 default 151 PASS；批 15 FAIL 单跑裁定全 PASS，其中 media/video tap 认领与 web 绘制慢两真回归已修、封存构建复验 sel/a11y/input/web/media/video PASS，其余为修复前构建证据如实记；VM 多度换代恢复断点续跑）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、longos-419 未动）；UI 封存构建 MD5 `0a7d1c19…`，存 state/sel-s1/Image-sel-s1-final。演示视频 results/demo-sel-s1.mp4（70 秒）。残余：单 range、getRangeAt 副本、tap 无字形命中、rects 单盒、typing style/undo 不做、worker realm 无选区。**无新包**（商店仍 23 包、邮箱 mail 1.4）。**浏览器面：Selection/Range＋contenteditable 编辑子集落地。**细节见 CHECKPOINT.md SEL-S1 节。


**IFRAME-S1 iframe＋postMessage 子集（2026-12-29 收官）**：新 iframe.c 2829 行＋ui.c/jsrun.c 接线（只进 BUILD_UI）。src/srcdoc 加载渲染（子文档流式展开、无内部滚动明标）、contentWindow/contentDocument 同源可达跨源 opaque、sandbox allow-scripts/same-origin/forms/top-navigation/popups/modals 门控＋DOMTokenList、postMessage＋message 事件（origin/source 校验、targetOrigin 丢弃、transfer MessagePort 联动 WORKER 面）、window.parent/top/frames/length/frameElement、child location 导航、load/error 事件。客机 iframe 模式全腿 PASS（7 load 腿＋async 往返＋frame 内 tap＋sandbox 表单阻断＋allow-forms 导航＋demo 双向）；交叉 shadow/nav/forms/clip/a11y/input/sel/web/worker/sw 全过。164 模式回归 **149 驱动 PASS＋14 环境单列、零未解释 FAIL**（含 default 150 PASS；批 6 FAIL 单跑裁定 5 PASS，tabs2 为 live blob 溢出真回归、JS_LIVE_BLOB 升 2560K 修复封存构建复验 PASS，其余为修复前构建证据如实记；VM 三度换代恢复断点续跑）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、longos-419 未动）；UI 封存构建 43,338,496 B／MD5 `1a4d03be…`，存 state/iframe-s1/Image-iframe-s1-final。演示视频 results/demo-iframe-s1.mp4（70 秒）。残余：无内部滚动/样式隔离、嵌套 frame parent 指顶层、子 realm 共享设施、cookie per-frame、button-submit 不触发、cap 8 frames。**无新包**（商店仍 23 包、邮箱 mail 1.4）。**浏览器面：iframe＋sandbox＋postMessage 子集落地。**细节见 CHECKPOINT.md IFRAME-S1 节。

**CSP-S1 Content Security Policy 子集（2026-12-29 收官）**：新 csp.c 1494 行＋csp.h（只进 BUILD_UI），ui.c/jsrun.c/iframe.c/worker.c 接线，夹具站增 CSP 页/per-route 头/report sink，web-proxy 增 CSP 头转发（原白名单丢头、http 策略永不达客机，本步定罪）。响应头＋meta 交付、report-only、多策略 cap 4；default/script/style/img/connect/font/media/frame/child/worker/object-src＋base-uri/form-action/frame-ancestors/report-uri，fallback 链 spec 口径；'self'/'none'/'unsafe-inline'/'unsafe-eval'/nonce/sha256 hash（有 nonce/hash 时 unsafe-inline 忽略）、scheme/host/*.子域/端口/path 源匹配。闸口覆盖 script/style（外部/inline/属性/@import/@font-face 记录）/img/poster/media/fetch/XHR/WS/worker/SW register/frame-src/frame-ancestors/child script/base（有效 base 全站 resolve）/form-action/eval-Function（仅 policy 页包装、indirect 明标）。违规串口 marker＋SecurityPolicyViolationEvent 派发 document＋report-uri 同步 POST（application/csp-report）。客机 csp 模式全腿 PASS（/csp.html 21 腿＋meta 6＋report-only 2＋ancestors 4＋worker 2＋eval/base/demo，违规 15 条、report 计数 15；img/base/fetch 证据口径如实记 CHECKPOINT）；交叉 11/11。165 模式回归 **152 驱动 PASS＋12 环境单列、零未解释 FAIL**（含 default 153 PASS；批 3 FAIL conn/perf/web 单跑全 PASS；VM 多度换代恢复断点续跑、全程同一构建）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、longos-419 未动）；UI 封存构建 43,362,952 B／MD5 `cf87522a…`，存 state/csp-s1/Image-csp-s1-final。演示视频 results/demo-csp-s1.mp4（68 秒）。残余：strict-dynamic/unsafe-hashes 不建模、sha384/512 永不匹配、事件属性/javascript: 不 gate、object-src 无闸口、child 只 gate script、importScripts/worker-realm fetch 未 gate、font 只记录、X-Frame-Options 未建模。**无新包**（商店仍 23 包、邮箱 mail 1.4）。**浏览器面：CSP 子集落地。**细节见 CHECKPOINT.md CSP-S1 节。


**CORS-S1 CORS 跨源子集（2026-12-30 收官）**：jsrun.c 记录层 CORS 状态机（kind 2 预检/state 4 held/5 等 SW/6 SW 放行）＋ui.c cookie 抑制与预检重定向拒绝＋h3.c loopback origin ACAO opt-in，全进 BUILD_UI 无新文件；web-proxy 增 Access-Control-* 转发（原白名单丢头，本步定罪）、夹具站增 cors/cors2/cors-demo 三页与 /cors-* 端点族、stream/tls-par/h3-altsvc/ipv6-peer 夹具 ACAO opt-in。简单请求/预检 OPTIONS（ACRM/ACRH）/Allow-Origin（`*`/回显/credentials 组合）/Allow-Methods/Headers/Max-Age 预检缓存 16 条/Expose-Headers 过滤/fetch/XHR mode cors/no-cors/same-origin/credentials include/same-origin/omit 与 cookie 联动/opaque response 如实/forbidden header 剥离；FETCH-S2 mode/credentials 残余销账。客机 cors 模式全腿 PASS（cors.html 17 腿＋cors2.html 11 腿＋wire 17 项＋demo 点按，串口 cors blocked ×4/preflight ok ×2/narrow 204/redir 302/opaque）；定罪链六项（TypeError 口径、proxy 丢头、夹具分发吞 .html、jsfetch2 ACEH opt-in、perf longtask 竞态真修复、h3/ipv6eng 夹具 opt-in）均修复复验。166 模式回归 **152 驱动 PASS＋13 环境单列、零未解释 FAIL**（含 default 153 PASS；批 8 FAIL 单跑裁定 conn/idb/nettiles/polish/http2/h3/ipv6eng PASS、https ENV；VM 三度换代恢复断点续跑，批跑构建与封存构建仅差 h3.c ACAO 字符串、五模式封存构建复验如实记）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、longos-419 未动）；UI 封存构建 43,376,232 B／MD5 `3a956505…`，存 state/cors-s1/Image-cors-s1-final。演示视频 results/demo-cors-s1.mp4（70 秒）。残余：worker/SW realm fetch 不 gate、重定向中间跳不逐跳校验/Origin 不重算、cookie 决策不随重定向重算、预检缓存 cap/钳制/不落盘、PNA/COEP/COOP 不做、Headers 无 guard、statusText 恒 ""。**无新包**（商店仍 23 包、邮箱 mail 1.4）。**浏览器面：CORS 跨源子集落地。**细节见 CHECKPOINT.md CORS-S1 节。
- **TT-S1 Trusted Types＋Sanitizer 子集（2026-12-30 收官）**：只进 BUILD_UI（新 tt.c 1417 行＋csp.c/h require-trusted-types-for/trusted-types 指令与 TT 钩子＋jsrun sink 接线/live 表/build.sh tt.o＋五页夹具＋ui-drive tt 模式）。createPolicy（规则转发/null 转空串/缺规则抛/名 token/重名抛除非 allow-duplicates/trusted-types 限名含 default/'none' 全禁）、TrustedHTML/Script/ScriptURL 不透明值＋is*/empty*/defaultPolicy/getAttributeType/getPropertyType 子集；require-trusted-types-for 'script' sink 闸口（innerHTML/outerHTML 新增/insertAdjacentHTML/setHTMLUnsafe/document.write 新增/iframe srcdoc/script src/eval/Function/timer 字符串，enforcing 抛 TypeError＋违规事件/report-uri、report-only 记录放行、default policy 转换转发 sink 名、错型恒抛）；Sanitizer（sanitize/sanitizeFor/get/setHTML，elements/removeElements/attributes/removeAttributes/comments/dataAttributes，默认丢危险元素整棵＋on*＋javascript:/非图 data: URL，白名单解包/留名）。客机 tt 模式全腿 PASS（tt.html 26＋tt-enforce 28＋tt-default 6＋tt-report 3＋demo 点按，violation n=12）；定罪五项（嵌套解包、dataAttributes、Function 构造调用、timer 字符串转函数体、report 时序）均修复复验。167 模式回归 **154 驱动 PASS＋12 环境单列、零未解释 FAIL**（含 default 155 PASS；批 2 FAIL 单跑裁定 idb/live PASS；VM 四度换代恢复断点续跑、全程同一构建）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 封存构建 43,398,720 B／MD5 `167e7548…`，存 state/tt-s1/Image-tt-s1-final。演示视频 results/demo-tt-s1.mp4（65 秒）。残余：cap 16/256/32/48、属性名 >15 字符不可枚举、注释解析期丢弃、setHTML 无 shadow 生命周期、worker 无 trustedTypes、document.write 追加 body 末尾、动态 script 无执行路径。**无新包**（商店仍 23 包、邮箱 mail 1.4）。**浏览器面：Trusted Types＋Sanitizer 子集落地。**细节见 CHECKPOINT.md TT-S1 节。
- **COOPCOEP-S1 跨源隔离子集（2026-12-30 收官）**：只进 BUILD_UI（新 coopcoep.c/h 约 1100 行＋ui.c/jsrun.c/iframe.c/worker.c/wasm.c 接线＋web-proxy 头转发＋/xiso* 夹具＋ui-drive coopcoep 模式）。COOP same-origin/allow-popups/unsafe-none＋COEP require-corp/credentialless＋CORP 本体执法＋crossOriginIsolated 真值＋SAB/Atomics.wait/wasm shared 真门控（非隔离删 SAB、worker 真值、wasm2/worker 路由加隔离头）＋iframe 闸口/子隔离继承＋window.open WindowProxy 切断（弹窗不真加载明标）＋Reporting-Endpoints/Report-To 报告。客机 coopcoep 全腿 PASS（xiso 11＋iso 18＋cred 4＋cookie 省略实证＋ro 5＋allowpop 3＋corp 1＋demo，reports count=7）；定罪三项（SAB 原型 byteLength、Atomics shim、wasm instanceof）修复复验。168 模式回归 **155 驱动 PASS＋12 环境单列、零未解释 FAIL**（含 default 156 PASS；批 14 FAIL 单跑全 PASS 裁定批污染；VM 三度换代断点续跑同一构建）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 封存构建 43,416,800 B／MD5 `4122369b…`，存 state/coopcoep-s1/Image-coopcoep-s1-final。演示视频 results/demo-coopcoep-s1.mp4（70 秒）。残余：弹窗不真加载/导航切断只报告、多头首胜、Report-To 子集、同站末两段近似、credentialless 下 CORP 仍执法、cap 4/16/8、font/SW 未 gate、Atomics 单 agent。**无新包**（商店仍 23 包、邮箱 mail 1.4）。**浏览器面：跨源隔离子集落地，PNA 仍未做。**细节见 CHECKPOINT.md COOPCOEP-S1 节。
- **PNA-S1 Private Network Access 子集（2026-12-31 收官）**：只进 BUILD_UI（新 pna.c/h＋jsrun.c/ui.c/iframe.c 接线＋web-proxy :8130 别名主机 plumbing＋/pna* 夹具＋ui-drive pna 模式）。地址空间分类 public/private/local（127/8、localhost=local；10/8、172.16/12、192.168/16、169.254/16、100.64/10、fc00::/7、fe80::/10、*.local=private；按 URL host 不按 DNS 明标）；fetch/XHR 目标更私密强制预检带 Access-Control-Request-Private-Network、须 Allow-Private-Network: true 否则 actual 不发、预检缓存 pna 位、ACRPN 入 forbidden 表；targetAddressSpace 解析/Request 属性/继承/不一致 reject；img/script/style/@import/media/poster 预抓取闸口 wire 零请求；iframe 更私密须 allow="private-network-access" token＋子文档 ACAPN 头双闸；WebSocket 更私密异步拒绝。客机 pna 全腿 PASS（public 21＋private 4＋local 4 腿＋wire 11 项＋demo 绿盒）；交叉 cors/csp/iframe/coopcoep/tt/web 单跑全过。169 模式回归 **155 驱动 PASS＋13 环境单列、零未解释 FAIL**（含 default 156 PASS；批 6 FAIL 单跑裁定 5 PASS 批污染＋https status -2 环境；VM 三度换代断点续跑同一构建）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 封存构建 43,423,520 B／MD5 `87445fdf…`，存 state/pna-s1/Image-pna-s1-final。演示视频 results/demo-pna-s1.mp4（70 秒）。残余：DNS 不分类、导航/表单不 gate、worker/SW realm 不 gate、重定向中间跳不复查、font/SW 脚本未 gate、tas 不一致 fetch 时 reject、iframe allow 仅 token 无 permissionsPolicy API、WS 无预检。**无新包**（商店仍 23 包、邮箱 mail 1.4）。**浏览器面：Private Network Access 子集落地。**细节见 CHECKPOINT.md PNA-S1 节。
- **PERMPOL-S1 Permissions Policy 子集（2026-12-31 收官）**：只进 BUILD_UI（新 permpol.c/h＋ui.c/jsrun.c/iframe.c 接线＋record/device/pay/webusb/serial/midi/clip/sensor/xr/cred/speech 闸口＋web-proxy 转发 PP/Report-Only/Feature-Policy 头＋/permpol* 夹具＋ui-drive permpol 模式；live blob 2560K→3072K、填充偏移逐项 +1 核对）。38 功能表（默认 self、autoplay/gamepad/PiP 等默认星号）；Permissions-Policy 头（self/星号/origin allowlist 上限 4）＋legacy Feature-Policy（PP 覆盖）＋Report-Only 只打 marker；iframe allow 委托（裸 feature=src、allowfullscreen 旧式）＋子帧有效策略＝委托∩子头、同源继承/跨源默认阻断/srcdoc 继承/sandbox null origin；document/子文档/iframe 元素 permissionsPolicy 三面 allowsFeature/features/allowedFeatures/getAllowlistForFeature；闸口联动既有权限仓（gum camera/mic、geo get/watch、battery、wakelock、payment、usb/bluetooth/nfc、serial/hid、midi、clipboard、share、sensor、xr、WebAuthn get/create、speech、fullscreen/PiP、permissions.query 阻断名 denied），子帧脚本按子帧策略判。元素面首跑全假定罪修复（父脚本在子帧加载前读面，getter 首次访问触发加载同 contentWindow）。客机 permpol 全腿 PASS（主面 35＋block 10＋legacy 4＋report-only 2＋frames 9 腿子帧逐帧＋demo 绿盒）。170 模式回归 **157 驱动 PASS＋12 环境单列、零未解释 FAIL**（含 default 158 PASS；批 forms/http2 单跑裁定 PASS；VM 四度换代断点续跑同一构建）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 封存构建 43,438,016 B／MD5 `cb1c1ccb…`，存 state/permpol-s1/Image-permpol-s1-final。演示视频 results/demo-permpol-s1.mp4（70 秒）。残余：allowlist 上限 4、report-only 无 body、autoplay/display-capture 等只列名无闸口、worker realm 无面不 gate、嵌套帧按顶层委托。**无新包**（商店仍 23 包、邮箱 mail 1.4）。**浏览器面：Permissions Policy 子集落地。**细节见 CHECKPOINT.md PERMPOL-S1 节。
- **FETCHMETA-S1 Fetch Metadata＋Referrer Policy 子集（2026-12-31 收官）**：只进 BUILD_UI（新 fetchmeta.c/h 765+120 行＋ui.c 8 构建点注入/per-job ctx/导航 arm/parse 捕获/子资源 arming＋jsrun.c fetch/XHR/Request referrer 解析反射/document.referrer/元素 referrerPolicy+rel 反射/live 表偏移逐项 +1 至 -38＋iframe.c nested-navigate/子脚本/routed pending/子 doc.referrer 活读＋worker/sw/houdini/csp/coopcoep arming 与伪造头剥离/SW mode/dest/initiator 线程化＋WS 升级 metadata＋quic.h H3 cap 24→40 与越界 guard＋web-proxy 转发 Referrer-Policy 头（白名单第六度）＋/fetchmeta* 夹具回显＋ui-drive fetchmeta 模式）。Sec-Fetch-Site/Mode/Dest/User 全路径（导航 site=none/user 区分、子资源、fetch/XHR 含预检、WS、worker/SW、addModule、report；只发 trustworthy 目标）；Referrer Policy 八档（头逗号取最后有效/legacy 映射/meta 覆盖/元素优先/rel=noreferrer/重定向 restate）；document.referrer 实际发送值；Request/元素反射。客机 fetchmeta 全腿 PASS（主面 17＋policy 2＋meta 2＋link 三变体＋地址栏复验＋wire 12 项/48 行）。171 模式回归 **158 驱动 PASS＋12 环境单列、零未解释 FAIL**（含 default 159 PASS；批 fetchmeta/pna/conn/jsfetch/jsfetch2 单跑裁定 PASS；VM 多度换代断点续跑同一构建）。门禁全过（默认 MD5 不变、s8 diff 零、字库未动零新字、无残留、longos-419 未动）；UI 封存构建 43,455,656 B／MD5 `6108f939…`，存 state/fetchmeta-s1/Image-fetchmeta-s1-final。演示视频 results/demo-fetchmeta-s1.mp4（70 秒）。残余：site 无公共后缀全表、worker/SW 脚本响应 policy 未记录（默认 policy）、Origin 仍仅页面 fetch/XHR、内部抓取不发、动态 meta/子文档 meta 未建模、属性/响应头 cap 截断、失败分支旧 policy 残留、WT CONNECT 无 Sec-Fetch。**无新包**（商店仍 23 包、邮箱 mail 1.4）。**浏览器面：Fetch Metadata＋Referrer Policy 子集落地。**细节见 CHECKPOINT.md FETCHMETA-S1 节。
