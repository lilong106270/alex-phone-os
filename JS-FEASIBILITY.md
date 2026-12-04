# JS-FEASIBILITY.md — JS-S0 可行性侦察结论（2026-12-03）

**结论先行：可行，且比预想便宜。** 与桌面线同版本的 QuickJS（2024-01-13＋CONFIG_BIGNUM）
已在手机客机内真跑通：试编译全过、外部未解析符号只有 63 个（全部有现成解法）、
客机 harness 14 项脚本测试全对（含 RegExp、BigInt、Date、异常、GC 压力）。
真正的工程量不在引擎，在 **DOM**：现渲染器是流式行模型、不保留节点树，
JS 要操作页面必须另建保留式节点模型——这是 JS-S2 的活，JS-S1（引擎裸跑）不依赖它。

试验全程只在 `state/js-s0/` 内进行，未改默认构建（arm64-p1 零写入，
默认构建 MD5 门禁不受影响），longos-419 只读参考。

---

## 1. 目标环境盘点（手机 BUILD_UI 客机现状）

| 服务面 | 现状（实证） | 对 JS 的意义 |
|---|---|---|
| 字节级分配器 | **不存在**。kernel.c 只有 PMM 页分配器（4KiB 页、位图，`pmm_alloc` 且为 static 不导出）；ui.c 里 `malloc` 出现次数为 **0**，全部内存是静态 BSS 竞技场（帧缓冲、TCACHE 32MB、jpg_coef 6MiB 等） | JS 堆要新写一个真 malloc/free（桌面 shim 同款：头＋空闲链表）。垫片级，非难题 |
| 字符串/内存函数 | 无标准命名 libc 面；kernel.c/ui.c 各自有私有副本（ui.c 注释明言 "own copy; kernel.c's helpers are static"） | shim 提供标准名，实现可抄树内现有代码。垫片级 |
| 浮点 | **全树禁用**：CFLAGS 全局 `-mgeneral-regs-only`，kernel.c 文件头明言 "no FP/SIMD"。ui.c 的 TLS/编解码全是整数实现 | 引擎簇必须单独关掉该旗（见 §2 试编译 A/B）。这是本步最大的结构性发现 |
| FP 硬件使能 | boot.S/kernel.c 从不写 CPACR_EL1；harness 实测 ui_main 入口 **CPACR_EL1=0x0000000000000000（FPEN=0，FP 指令会陷阱）** | 在 ui.c 侧代码里 `msr cpacr_el1` 置 FPEN 即可使能（harness 实证有效），**不需要动 boot.S、不碰默认构建** |
| 运行栈 | ui_main 跑在 link.ld 的 **64KiB 启动栈**上（kernel_main 直调） | 解释器 C 递归不够用（桌面 o151 教训：32KiB 栈＋256KiB 预算冲出栈底写花 PMM）。解法已实证：ui.c 侧静态 1MiB 栈＋跳板切 SP＋`JS_SetMaxStackSize` 与之自洽 |
| 时间 | ui.c 已有 CNT 计数 `elapsed_sec()`＋联网校准的 `g_epoch_base`（`unix_now()`） | gettimeofday/localtime_r 直接接线即可（harness 本轮用固定 epoch 0 验证机制） |
| 随机 | 只有游戏用的定种 LCG，无真随机源 | Math.random 以 CNTPCT/定时器抖动播种即可。垫片级 |
| 文件 | persist KV 存储层已在（PERSIST-S1） | JS-S1 不需要 fs；后续 localStorage 类需求可挂 KV |
| 中断模型 | UI 是单线程主循环；IRQ 处理代码全是 general-regs 编译、不碰 FP 寄存器 | JS 在主循环上下文跑则 FP 状态不会被中断破坏——须立为设计约束：**JS 不得在 IRQ 上下文执行** |

## 2. 试编译（aarch64-linux-gnu-gcc 13.3.0，freestanding）

源码与桌面线**同一份**（`longos-419/fix/longos419/src/` 的 quickjs.c/cutils.c/libbf.c/
libregexp.c/libunicode.c，版本由桌面 build_full.sh 的 `-DCONFIG_VERSION="2024-01-13"
-DCONFIG_BIGNUM` 定版），复制到 `state/js-s0/src/`，include 用桌面同款 qjsinc 假 libc 头。

- **口径 A（手机现行旗，含 `-mgeneral-regs-only`）：失败，且是硬错误。**
  quickjs.c 报 97 行 `'-mgeneral-regs-only' is incompatible with the use of
  floating-point types`（首错 js_strtod）；libbf.c 同错（bf_set_float64）。
  cutils/libregexp/libunicode 三个文件在此口径下可过。
- **口径 B（去掉 `-mgeneral-regs-only`，其余旗不变）：五文件全过，零警告级错误。**

体积（口径 B，`size` 实测）：

| 对象 | text (B) | data (B) | bss |
|---|---|---|---|
| quickjs.o | 602,698 | 21,884 | 0 |
| libbf.o | 76,985 | 0 | 0 |
| libunicode.o | 52,517 | 400 | 0 |
| libregexp.o | 17,549 | 0 | 0 |
| cutils.o | 5,652 | 0 | 0 |
| **引擎小计** | **755,401** | 22,284 | 0 |
| musl libm 子集 56 文件（桌面 qjsm 同款） | 31,744 | 0 | 0 |

引擎＋libm ≈ **787 KiB text**。对照：现 UI 构建镜像 38MB（绝大部分是图块/图片 blob），
JS 增量约 +2%。**体积完全不是问题。**

## 3. 符号对表（外部未解析共 63 个）

五对象内部互引 105 个符号（bf_*/lre_*/unicode_*/dbuf_* 等）自相闭合；
对外未解析 **63 个**，逐类裁决：

| 类 | 符号 | 裁决 |
|---|---|---|
| 分配（5） | malloc free realloc malloc_usable_size（＋calloc 未被引用） | **可小垫片**：新写（§1 无现成分配器）；桌面 qjs_shim.c 772 行就是同款实现，手机版换静态竞技场/PMM 供页即可，harness 已实证 |
| 内存/字符串（11） | memcpy memmove memset memcmp memchr strlen strcpy strcat strcmp strchr strrchr | **可小垫片**：树内有私有实现可抄，改标准名即可 |
| 数值解析（2） | atoi strtod | **可小垫片**：JS 语义解析走 QuickJS 内部 js_strtod；libc 版只需常规正确（harness 版已够用；生产版可直接搬桌面 shim 的实现） |
| printf 族（6） | printf fprintf putchar snprintf sprintf vsnprintf | **可小垫片但必须全格 conformant**：QuickJS 用 `"%+.*e"` 格式化浮点、用 `"%02d"/"%0*d"` 拼 Date——harness 首版简化 formatter 曾把格式串漏进结果（`math => +.*e`、日期未补零），补齐 flags/精度/`*` 后全对。**这是本步踩实的唯一真坑** |
| 时间（3） | gettimeofday localtime_r fesetround | **可小垫片**：接 `unix_now()`＋UTC civil 换算（harness 已实现并验 Date）；fesetround 空转返回 0 即可（默认舍入模式） |
| libm（29） | acos acosh asin asinh atan atan2 atanh cbrt ceil cos cosh exp expm1 fabs floor fmax fmin fmod hypot log log10 log1p log2 pow round sin sinh sqrt tan tanh trunc ＋ lrint | **现成**：桌面 qjsm 的 musl libm 子集 56 文件原样可编（本轮实测全过）。例外：musl 把 sqrt/lrint 放在架构汇编里、子集不含——aarch64 上各是一条硬件指令（fsqrt；frintx＋fcvtzs），桌面 shim 亦自备同名 glue，有先例 |
| libgcc（4） | __divti3 __modti3 __udivti3 __umodti3（libbf 的 128 位肢体除法） | **现成**：工具链 libgcc.a 自带（nm 实证）；或照桌面 shim 手写约 40 行。二选一即可 |
| 其他（1） | abort | **可小垫片**：串口打印＋停机 |

**「缺且代价大」一类：空。** 没有任何符号需要新造轮子或大改内核。
另注：QuickJS 默认分配器只用 malloc 家族（JS_NewRuntime2 亦可注入自定义分配器，
后续若要与 PMM 深度整合有现成挂钩）。

## 4. 客机 harness 实证（最强证据，已达成全程）

`state/js-s0/build-harness.sh` 独立构建（不经 build.sh）：手机内核（-DUI_PREVIEW）
＋ harness.c 顶替 ui.c ＋ 引擎簇 ＋ musl libm ＋ phone_shim.c（约 700 行：竞技场
malloc、字符串、conformant printf、UTC 时间），链接 libgcc，产物 Image-js0
（790,216 B；ELF text 765,708 / data 22,712 / bss 17,854,484，其中 bss 含
16MiB JS 竞技场＋1MiB JS 栈）。QEMU virt 512M 原口径启动，串口原文
`state/js-s0/serial-js0-r3.log`。全程：

```
[JS0] cpacr_el1(before)=0x0000000000000000   ← FP 默认陷阱，实证
[JS0] cpacr_el1(after) =0x0000000000300000   ← ui.c 侧置 FPEN 使能
[JS0] arith => 2
[JS0] string => HELLO, PHONE len=12
[JS0] array-json => [1,2,3]
[JS0] object => a,b=4
[JS0] regexp => bb/a#b#
[JS0] closure-fib => 610
[JS0] math => 2.2556845471809916             ← 与宿主双精度逐字一致
[JS0] math-intcast => 1414213/841470
[JS0] num-tostring => 2.5/0.30000000000000004 ← IEEE 正确结果
[JS0] parse => 48.28000000000001
[JS0] bigint => 100000000000000000007        ← CONFIG_BIGNUM 活
[JS0] date0 => 1970-01-01T00:00:00.000Z      ← 标准 ISO 串
[JS0] gc-pressure => 20000:19999             ← 2 万对象分配/GC 无恙
[JS0] throw => EXCEPTION: Error: boom | stack: at <eval> (<js0>)
[JS0] mem malloc_size=3079664 count=40946
[JS0] DONE
```

14/14 全对。堆规模参考：整套测试后 malloc_size ≈ 3.08MB（含被全局变量保留的
2 万对象数组）；harness 设的内存上限 16MiB、JS 栈预算 512KiB（物理栈 1MiB）全程无碍。
未做：性能基准（TCG 下解释器吞吐未量，JS-S1 验收应加计时腿）。

## 5. 集成形态：DOM 才是真工程

现浏览器解析/渲染的实情（ui.c WEB 节实测）：流式解析直接产出
`web_lines[2600]` 行盒（每行 ≤8 个样式段），旁表 links[48]/hits[64]/imgs[8]/
forms[4]×fields[24]；CSS 的元素栈只在解析期瞬时存在，**id/class/属性在布局后
全部丢弃，没有可寻址的节点树**。JS 的 document.* 无处落脚——这是与桌面线的
根本差异（桌面有 jsdom 的完整 DOM）。

定案形态：**保留式节点树与行模型并存**。解析时同步建一棵有上限的节点树
（标签/id/class/属性/文本，量级建议 ≤1024 节点、文本池另计），行模型照旧负责
渲染；脚本改动 DOM 后以节点树为源**整页重排**（不做子树增量重排——行模型
不支持，且整页重排对静态页足够）。事件：现有 hit-rect 机制可反查节点，
click 派发不需要新输入通路。

## 6. 分步路线建议

### JS-S1 引擎裸跑（建议第一步，范围精确如下）
- build.sh 的 BUILD_UI 分支内加一组「JS 簇」对象：quickjs/cutils/libbf/
  libregexp/libunicode＋musl libm 子集＋新 `js_shim.c`（以 state/js-s0/
  phone_shim.c 为底，竞技场改挂 ui.c BSS 或 PMM 供页）——**仅这组对象**
  去掉 `-mgeneral-regs-only`，其余对象旗不变；默认（非 UI）构建不含 JS 簇，
  门禁 MD5 天然不受影响。
- ui_main 入口置 CPACR FPEN；JS 专用静态栈（1MiB）＋跳板；运行时参数定版：
  内存上限 16MiB、JS 栈预算 512KiB、`JS_SetInterruptHandler` 以主循环节拍
  设执行预算（防死循环脚本挂死整机——桌面 #17 wedge 的教训）。
- 浏览器接线：解析时收 `<script>` 文本（内联脚本；外链脚本经现有取页通路
  拉取），页面载入完成后顺序 eval；全局对象只给 `console.log/warn/error`
  （→串口＋页内 console 区）、`setTimeout/setInterval/clearTimeout`（主循环
  tick 泵，照桌面 browser_tick 先例）、`location.href` 读/写（写＝导航，
  JS 跳转页当场受益）、`document.title` 读。脚本异常显示在页内 console 区、
  不许带崩页面。
- 验收口径：受控页四腿——计数器脚本 console 输出对拍；setTimeout 改
  console 区文本（经 S1 的输出通道）延时量级对拍；location 跳转真达目标页；
  死循环脚本被中断、页面可继续操作。加一条宿主计时腿（fib(25) 墙钟，
  给出 TCG 吞吐基线）。既有 36 模式回归全 PASS、门禁三项照旧。

### JS-S2 最小 DOM
- 解析期建保留节点树（上限明标）；绑定 getElementById、querySelector
  （单选择器子集）、textContent/innerHTML 读写、get/setAttribute、
  addEventListener('click')＋表单字段 value 读写（接 FORMS-S1 的字段表）。
- 脚本改动后整页重排；验收：受控页按钮点击计数、脚本改标题/段落文本
  像素级对拍、表单值被脚本读取并提交。
- 规模预估：本线至今最大单步（桌面 jsdom.c 7,676 行是全功能参照；
  本步子集目标控制在其 1/4 以内）。风险：节点树与行模型双表示一致性、
  重排后滚动/命中表重建。

### JS-S3 及以后（逐项立项，不预先打包）
- fetch/XHR 子集（挂现有 HTTP/HTTPS 通路）、history、简单 classList/
  style 内联样式读写（接 CSS-S1 子集）、ES module（type=module 静态图）。
- **不在射程（明标）**：框架级 SPA（React/Vue 类虚拟 DOM 全家桶）、
  WebGL/WebGPU、Worker、WebAssembly（QuickJS 无 wasm 引擎）、
  完整 CSSOM、布局反馈类 API（offsetWidth 等需真布局引擎）。

## 7. 残余与未验项

- FP 与中断的交互只做了推理（IRQ 代码不碰 FP 寄存器），未做压力实证；
  JS-S1 若引入定时器泵须保持「JS 只在主循环上下文跑」的约束。
- TCG 下性能未基准化；真机（KVM/实机）口径归真机线。
- harness 的 strtod 是常规实现（JS 语义解析不依赖它）；生产 shim 建议
  直接搬桌面 qjs_shim.c 的对应实现以求与桌面线同口径。
- Date 的时区恒 UTC（localtime_r＝gmtime_r）；真时区/本地化不在 S1 范围。

*证据文件：state/js-s0/（src/ 引擎源码副本、libm/、phone_shim.c、harness.c、
build-harness.sh、build.log、serial-js0-r3.log、undef-external.txt、sizes-b.txt）。*
