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
  口径销账。残余挂账：DNS 在本沙箱被宿主 UDP 封锁未验通（环境项）、TCP 仅客户端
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
  多音字只收首选。细节见 CHECKPOINT.md IME-S1 节。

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
  不变：存图 GIF 仍只显首帧。**43 模式回归 38 PASS
  ＋5 环境单列（css3 仅 OpenBSD 真页腿、search/
  live/nettiles/sattiles 真站取数腿）；链跑窗口 VM
  再换代、出口 CA 再轮换，根束刷新（121 根、仅第
  120 号）后 https/table/ime 单跑转 PASS。门禁不
  变；字库未动；UI 构建 39,269,512 B／MD5
  76c91a7e…。**无新包**（商店仍 23 包）。残余：帧
  全量预合成入池（大动画易 capped）、推进整页重
  绘、无 APNG/WebP、相册 GIF 只首帧。细节见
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
  弃）、~= /An+B/动态伪类/伪元素不支持、类与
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
  23 包）。残余：无 IMAP/附件/多收件人、多账号未做、安全模式手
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
  包）。残余：无 IMAP/单收件人/单账号、嵌套仅一层、每封附件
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
  与 grid-area 不支持、% gap 不解算。**布局三件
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
  ChaCha 套件 0xCCA8 未做；无 0-RTT/ALPN/会话恢复【其后已由 TLS-S6 销账，见文末 TLS-S6 条】、根束快照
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
  默认（非浏览器 text/plain）；XHR 无 abort/timeout、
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

- **HTTP11-S1 HTTP/1.1 与 chunked（2026-12-07 收官，HTTP-S1 审计残余销账）**：请求六处构造统一升 HTTP/1.1＋Host 完备＋明示 `Connection: close`；chunked 真解码进 `web_split_response` 公共路径（串行／并发引擎／JSF 三路同享、串口 `UI WEB chunked body=<n>`），CL 与 chunked 并存时 chunked 胜出（RFC 9112 §6.3），四路读取完成判定改 framing 驱动、不再靠关连接定界。**连接复用不做（明标口径）**：每取一连接，服务端回 keep-alive 由 framing 判定收齐即主动关（夹具 120 s 保持实测 0.04 s 关闭）。新 http11 模式六腿全 PASS（本地 PKI TLS 夹具 chunked 文档 245 B 逐字节对拍＋chunked 图 313 B 像素对＋JSF fetch chunked JSON＋CL 老端点零回归＋代理中继 http chunked 页/图）；真页 chunked 证据未取到、如实标夹具级（Bing/DDG/Cloudflare HEAD 均不回 chunked）。66 模式回归 **55 PASS＋11 环境单列**（css3/4/6/7/8/9＋table＋flexprobe 真页 err=cert、nettiles/sattiles 上游图块 301、persist2 标记时序；jsnet/ws/gifanim/https/mail3/ime/search 单跑转 PASS）。门禁全过（默认构建 MD5 不变、s8 diff 零、字库未动）；UI 构建 39,464,016 B／MD5 eba78030…。**无新包**（商店仍 23 包）。残余：keep-alive 连接池未做；http_get_at 与 WS CONNECT 保留 HTTP/1.0（受控路径明标）。细节见 CHECKPOINT.md HTTP11-S1 节。
