# Alex Phone OS 包格式定版（P6-S1，2026-12-01）

手机版 `.apkg` 与桌面开发者平台 v1（longos-419 `tools/sdk/API.md`
§7/§8、`tools/sdk/alexos-pack`、`src/pkg.c`）**同一格式、同一口径**：
容器字节、仓库索引、签名方案逐字对齐，桌面打包工具产出的包与手机
工具产出的包对同一应用目录逐字节相同（P6-S1 已对拍实证）。手机侧
只在 manifest 里追加目标字段，桌面注册表对未知键只注记不拒绝，
双向兼容。

## 1. 容器格式（APKG1）

```
APKG1\n
file <guest-path> <size> <sha256hex>\n      # 每文件一行，目录遍历序
...                                          # （目录/文件名各自排序）
DATA\n
<各文件原始字节按头行序拼接>
```

- guest-path 形如 `/APPS/<name>/<relpath>`；包内必须含
  `/APPS/<name>/MANIFEST.TXT`，安装后应用凭它自登记（桌面 §7 写入点②
  同口径，手机 P6-S3 安装管线沿用）。
- 注：桌面 API.md §8 的文字把行内字段写作
  `file <size> <sha256hex> <guest-path>`，与实现不符；以实现为准——
  `alexos-pack` 与客机 `pkg.c` 的实际字节序为
  `file <guest-path> <size> <sha256hex>`，本定版从实现。
- 上限（与桌面 pkg 逐字一致）：文件数 ≤128、整包 ≤16 MiB、
  guest 路径 ≤159 字符且无空白、重复路径拒绝。

## 2. MANIFEST.TXT

`key=value` 行，`#` 注释，容忍 CRLF，键长 <16。桌面键沿用：
`name`（必填，`[A-Za-z0-9-_]{1,23}`，与目录名大小写不敏感相等，
且合 pkg 名规 `[a-z0-9-_]{1,31}`）、`entry`（必填，须被包内容覆盖）、
`title`、`icon`、`version`、`category`、`loader`（native/lx，缺省
native）、`caps`（仅登记/展示，v1 不执法）。

手机目标字段（P6-S1 新增，手机包必填/可选如下）：

| 键 | 必填 | 口径 |
|---|---|---|
| `target=phone` | 必填 | 声明包目标为手机平台；缺失或异值，手机侧打包/验签响亮拒绝 |
| `arch=arm64` | 必填 | 目标架构；手机 v1 仅 arm64 |
| `minapi=<n>` | 可选 | 所需最低手机平台 API 级别（正整数）；平台现行 API=1，超过即拒绝 |
| `screen=<w>x<h>` | 可选 | 设计分辨率，如 `1080x2400`，仅登记/展示 |

`loader=native` 在手机侧的语义是「目标平台原生入口」——由
`target`/`arch` 消歧（桌面 native 指 x86 Alex OS ABI，手机 native
指 arm64 手机 ABI），入口 ABI 本身待 P5/P6-S3 定，本格式不预设。

## 3. 仓库索引 INDEX.TXT

每行：`pkg <name> <version> <file.apkg> <size> <sha256hex> [<sig>]`，
`<sig>` 为可选第 7 字段（128 位十六进制）。同名行替换、他行保留
（与桌面 `--repo` 行为一致）。手机商店后端（P6-S4）直接沿用。

托管端点（P6-S4 已上线）：备用机 alexos-host 的 systemd 服务
`phone-store.service`（python3 http.server :8124，目录
~/phone-store）——`http://192.168.101.18:8124/INDEX.TXT` 与
`http://192.168.101.18:8124/packages/<file.apkg>`；发布走
`tools/publish-phone.sh`（重打签名仓库→推送→宿主侧 curl＋sha256
实证）。客机侧拉取待网络栈移植件（virtio-net＋TCP/IP）就绪后
另验，端点不变。

## 4. 签名（Ed25519，与桌面统一口径）

- 发布者 Ed25519 密钥对整包字节签名：`openssl pkeyutl -sign
  -inkey KEY.pem -rawin`（与桌面 `alexos-pack --sign`、
  `tools/sign_catalog.py` 同原语），64 字节签名以 128 hex 进
  INDEX 第 7 字段。
- 验签策略（手机 P6-S3 落地时逐字沿用桌面口径）：**有签必验、
  验不过响亮拒绝；无签按签名策略定**（桌面 sigpol=1 拒绝无签、
  缺省放行并在安装行标注 `sig=none`）。
- 本项目开发期发布钥：`tools/publisher_ed25519.pem`（私钥，仅
  宿主侧打包用）＋`tools/publisher_ed25519.pub.pem`（公钥，验签用）。
  这是开发钥，非正式发布钥；正式发布钥的生成/托管待 P6-S4 与
  商店托管一并定。

## 5. 工具

- `tools/apkg_phone.py pack <appdir> [-o out.apkg] [--repo DIR]
  [--sign KEY.pem]`：按桌面同口径校验＋手机目标字段校验后打包。
- `tools/apkg_phone.py verify <pkg.apkg> [--index INDEX.TXT]
  [--pubkey PUB.pem]`：独立验包——结构、逐文件 sha256、manifest
  全规则、INDEX 行 size/sha 对照、Ed25519 验签，全过打印
  `APKG VERIFY PASS`，任一不过响亮退出（exit 2）。
- 桌面 `alexos-pack` 可直接打包手机应用目录（目标字段只被注记），
  产物与手机工具逐字节相同——格式对齐的常态证据。

## 6. 示例

`examples/hellophone/`（name=hellophone，entry=HELLO.ELF 为最小
freestanding ARM64 ELF，源码 `examples/src-hellophone/hello.S`），
签名仓库样本在 `examples/repo/`（hellophone.apkg + INDEX.TXT）。
验收全程记录：`logs/parallel-p6s1-pack.log`（双工具对拍 cmp 一致、
验签 PASS、篡改包验签 FAIL、缺 target 打包拒绝）。
