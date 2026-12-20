# 风吹吹（Fan See See / fcc）隐私政策 / Privacy Policy

- 版本 / Version: 1.0
- 生效日期 / Effective: 2026-11-08
- 本政策与《用户协议》（[LICENSE](./LICENSE)）配套，构成您与作者之间关于个人信息处理的完整约定。
- This policy accompanies the User Agreement ([LICENSE](./LICENSE)) and governs the processing of your personal information.
- 中英文本不一致时，以中文版为准。/ The Chinese text prevails in case of any inconsistency.

---

# 一、中文版

## 1. 适用范围

本政策适用于"风吹吹（fcc）"Windows 桌面应用程序及其官方网站（https://fcc.zyfun.com）。fcc 是一款本地照片查看/编辑软件：图片的浏览、编辑、渲染与导出全部在本机完成，不依赖任何服务器。仅下列第 5 节明确列出的功能会产生网络通信。

## 2. 总原则

- **离线优先**：核心功能零联网。不联网时软件照常可用（更新检查、崩溃提交等附加功能静默失败）。
- **最小化**：网络请求只传输完成该功能所必需的最少字段（见第 5 节明细）。
- **无广告、无第三方追踪**：本软件不含任何广告 SDK、统计分析 SDK 或跨应用追踪；官方服务器仅保存匿名计数（安装/活跃统计，见 5.4 节），无用户行为画像。
- **不上传您的图片**：您的照片/视频/音乐永远不会被自动上传（全部网络出口明细见第 5 节）。

## 3. 我们不收集的信息

本软件不收集：姓名、电子邮箱、电话号码、通讯录、地理位置、身份证件信息、生物识别信息；不读取浏览器数据或其他应用数据；不收集设备上与软件功能无关的任何文件。

## 4. 本地存储的数据（不上传）

| 数据 | 位置 | 内容与用途 |
|---|---|---|
| 用户设置 | `%LOCALAPPDATA%\fcc\fcc.json` | 界面/显示/交互偏好、更新开关、AI 助手配置（若您填写：API 地址、提示词历史；API 密钥经 Windows DPAPI 当前用户加密后保存，不以明文落盘） |
| 图片伴随数据 | 图片所在目录 `.fcc_cache\`（`<文件名>.fcc.json`、`<文件名>.fcc.history.json`） | 每张图的效果参数与编辑撤销历史，随图片存放、可随时删除 |
| 缓存 | `%LOCALAPPDATA%\fcc\.cache\`、程序目录 `.cache\` | 着色器/纹理/模型缓存等，可整目录删除 |
| 计费账本（加密） | 注册表 `HKCU\Software\FanSeeSee`、`%LOCALAPPDATA%\fcc\pay.dat` 及安装目录副本（三副本仲裁） | 为实施《用户协议》"后付费"原则：AES-GCM 加密保存硬件指纹摘要、账户名摘要、累计使用天数、已付/应付金额、订单记录（订单号、渠道、金额、时间、状态、第三方交易号）。**硬件指纹 = SHA-256(Windows MachineGuid ‖ C 盘卷序列号 ‖ 用户 SID) 前 16 字节，单向散列，原文不出本机** |
| 崩溃报告文本 | 程序目录 `crash\` 子目录（默认安装即 `%LOCALAPPDATA%\fcc\crash\`；安装器/分享程序运行期写入 `%TEMP%\fcc_installer\crash`） | 见 5.2，未提交前仅存本地 |
| GitHub 访问令牌 | `%LOCALAPPDATA%\fcc\gh.token` | 可选；仅当您主动配置时存在，仅用于插件市场提升 GitHub API 限流；Windows DPAPI（当前用户）加密 |
| 插件试用/付费记录 | 注册表 `HKCU\Software\FanSeeSee\ExtPay\` | 插件试用期状态（本地加盐校验），不含个人身份信息 |
| 运行日志 | `%TEMP%\fcc_log.txt` | 本机排错日志（512MB 上限），不自动上传 |

## 5. 网络传输明细（全部出口）

以下按功能列出**全部**网络通信：目的地、传输字段、默认状态与关闭方式。

### 5.1 更新检查（默认开启检查；自动安装默认关闭）

- **触发**：启动后延迟数分钟检查一次，此后每 24 小时一次；也可在"关于"页手动检查。
- **目的地**：`https://fcc.zyfun.com/api/v1/update`（作者站点）。
- **传输字段**：仅 HTTP 常规元数据（IP 地址、User-Agent）。**不发送任何设备标识或个人信息**。
- **默认**：新版本提醒（Toast）默认开；"自动下载并静默安装"默认关（`update.auto_enabled=false`），均可在设置中更改。
- **关闭方式**：设置中关闭更新提醒/自动更新；或防火墙阻断。

### 5.2 崩溃报告（严格 opt-in，默认零上传）

- **触发**：软件崩溃/卡死后的下次启动，本地生成报告文本；**仅当您在崩溃报告窗口中确认提交后**，才会发送到 `https://fcc.zyfun.com/api/v1/crash`（作者站点，无需任何令牌）入库，作者经站点后台查看。未确认时报告仅存本地，不产生任何网络请求（崩溃弹窗也可设置不再提示，默认不自动弹出）。
- **报告内容**：崩溃时间、软件版本、操作系统版本、异常代码/地址/模块、线程 ID、内存信息、调用栈地址（含符号化函数名）、当前浏览文件名的单向散列摘要（仅散列值，**无法还原出文件名**；默认不含原文件名，您可主动勾选附带，仅 basename）及您填写的附言。
- **注意**：崩溃报告由作者经站点后台查看，请勿在附言中填写个人敏感信息。
- **关闭方式**：不在崩溃报告窗口确认提交即永不上传（默认）。

### 5.3 插件市场（您主动打开时）

- **目的地**：GitHub API（搜索 `fcc-plugin-`/`fcc-extension-` 前缀仓库、获取仓库元数据、下载 zip）；GitHub 直连失败或触发匿名限额时回退镜像站（如 `gh-proxy.com`，镜像站仅能看到请求 URL 与您的 IP）。
- **传输字段**：搜索关键词/仓库名；已配置 GitHub PAT（同 5.2 的令牌）时附带 `Authorization` 头以提升限额。**注意**：当 API 请求回退镜像站时，携带令牌的请求同样经镜像站转发（镜像站理论上可见令牌）。若介意请勿配置 PAT——匿名模式功能完整，仅限额较低。
- **关闭方式**：不使用插件市场功能。

### 5.4 付费功能（您主动打开付费窗口时）

- **中国大陆（支付宝当面付）**：`https://openapi.alipay.com/gateway.do` — 发送订单号（格式 `FCC+时间戳+随机数`，**不含任何设备/账户信息**）、金额（分）、主题 "fcc support"；生成二维码供您扫码；轮询订单状态。受[支付宝隐私政策](https://openhome.alipay.com/)约束。
- **其他地区（PayPal）**：浏览器打开 PayPal 托管按钮付款页；付款完成后浏览器回跳 `127.0.0.1` 本地端口接收交易号，并经 PayPal 官方 PDT 接口验真（校验金额与订单号）；软件重启后对未完结订单经 PayPal Transaction Search API（`api-m.paypal.com`）回查。受 [PayPal 隐私政策](https://www.paypal.com/webapps/mpp/ua/privacy-full)约束。
- **官网订单同步（fcc.zyfun.com，作者服务器）**：支付成功后，每日至多 2 次将"已结算订单"上传至官网：**设备标识 + 订单记录（订单号、渠道、金额、时间、第三方交易号）**。设备标识 = `SHA-256(小写归一 Windows 账户名 ‖ 硬件指纹16字节)` 的 64 位十六进制**单向散列**——不传输明文账户名、不传输 MachineGuid/卷序列号/SID 原文。用途：跨设备/重装后的付费状态识别与防重复。官网亦可查询（每日至多 2 次，返回已支付订单数与支付时间）。服务器侧仅保存该单向散列与订单记录，**不含也无法还原任何硬件信息、账户名或个人身份信息**，因此不构成可识别到个人的数据。
- **官网访问链接**：软件"关于"页中的官网链接附带设备识别参数（加密形式）——内容仅为上述 SHA-256 单向散列设备标识本身，不含硬件信息、账户名或任何可还原的个人数据，用于作者官网识别访问来源设备。
- **安装与活跃统计（fcc.zyfun.com）**：安装器在安装开始与安装成功时各上报一次"安装"事件；软件启动时按周期上报"活跃"事件（安装起前 7 日每日至多 1 次，其后每月至多 1 次；传输超时 3 秒，失败当日不重发）。字段仅含：上述 SHA-256 单向散列设备标识、事件类型（install/install_ok/active）、软件版本、界面语言。**不含任何使用行为或内容数据**；服务器按国家级 IP 段库进行地区聚合统计（不保存精确位置）。用途：统计安装量、安装成功率与活跃度，用于改进产品质量。
- **关闭方式**：不使用付费功能即零传输（账本数据仍按第 4 节本地保存）。

### 5.5 AI 助手（完全可选；未配置端点前零请求）

- **默认状态**：API 地址默认为空——**未配置前 AI 功能不产生任何网络请求**。您可配置任意 OpenAI 兼容端点（推荐本地推理服务如 vLLM/sglang，此时数据不出本机）。
- **发送内容**（发送至**您配置的端点**）：您的指令与会话历史；您使用截图工具时附加的屏幕截图（base64 PNG）；AI 按您的指令调用工具（fcc 功能、Lua 脚本、读写/搜索工作目录文件、执行命令）产生的上下文。端点为远程服务时，上述数据离开本机并受该服务商政策约束。
- **联网搜索工具**：启用 web_search 时，查询词发送至 Bing（Microsoft）——系统区域为中国大陆时为 `https://cn.bing.com/search`，其他地区为 `https://www.bing.com/search` 国际版。
- **首次使用代理工具时**：从 GitHub 下载 ripgrep 可执行文件。
- **关闭方式**：清空 AI 配置或不使用该功能；API 密钥以 Windows DPAPI（当前用户）加密保存在本机 `fcc.json`。

### 5.6 组件下载

- 播放音乐/视频需要 `libmpv-2.dll` 时，从 GitHub Releases（`feng5313/fcc-3rd-mpv`）下载，失败时回退镜像站（`gh-proxy.com`/`ghproxy.net`）。仅下载公开静态文件，不发送标识信息。

### 5.7 插件收款页（第三方）

- 付费插件的购买由插件作者自行收款：软件仅在**您的浏览器**中打开插件作者声明的收款页（如爱发电、PayPal.me 等）。该页面及其后的支付流程完全在您、浏览器与插件作者/支付商之间进行，与 fcc 无关。

## 6. 第三方接收方与跨境传输

您使用对应功能时，数据可能被下列第三方接收并按其隐私政策处理，其中部分位于中华人民共和国境外（数据将在境外处理）：

| 接收方 | 功能 | 所在地 |
|---|---|---|
| GitHub（Microsoft） | 插件市场、组件下载 | 美国 |
| 支付宝（Alipay） | 大陆付费 | 中国 |
| PayPal | 国际付费 | 美国/新加坡等 |
| Bing（Microsoft） | AI 联网搜索 | 中国/美国 |
| 镜像站（gh-proxy.com 等） | 下载回退 | 以站点公示为准（仅见 URL+IP） |
| fcc.zyfun.com（作者官网） | 订单同步/查询/访问识别/安装活跃统计 | 中国 |
| 您配置的 LLM 服务商 | AI 助手 | 由您的配置决定 |

## 7. 安全措施

- 账本与订单记录：AES-256-GCM 加密 + 防篡改校验（HKDF 派生密钥）；设备标识使用 SHA-256 单向散列。
- GitHub 令牌：Windows DPAPI（当前用户）加密存储，绝不写入日志或崩溃报告。
- 传输全部走 HTTPS（镜像站为 HTTPS 反代）。
- 官网同步与遥测实施每日配额、幂等去重与周期限制（活跃：前 7 日每日 ≤1 次、其后每月 ≤1 次，超时当日不重发），防止重复传输。

## 8. 保留与删除

- 本地数据保留至您删除为止：可直接删除第 4 节列出的文件/目录；注册表项可经 `regedit` 删除 `HKCU\Software\FanSeeSee`。注意：删除计费账本会影响计费连续性（见《用户协议》2.7）。
- 卸载软件可移除程序文件；`%LOCALAPPDATA%\fcc\` 与注册表数据请按需手动清理。
- 官网订单数据：服务器仅保存单向散列设备标识与订单记录（无法关联或还原到具体设备、账户或个人），用于对账与防重复。

## 9. 您的权利与功能开关

| 权利/控制 | 操作方式 |
|---|---|
| 停止更新检查/提醒/自动安装 | 设置 → 更新（提醒与自动安装独立开关） |
| 拒绝崩溃上传 | 不在崩溃报告窗口确认提交（默认即不上传） |
| 避免 AI 数据外发 | 不配置远程端点（或配置本地服务）；清除 API 密钥 |
| 不使用付费/订单同步 | 不打开付费功能 |
| 不使用插件市场/镜像 | 不使用该功能 |
| 查阅/复制/更正/删除本地数据 | 第 4 节路径均为普通文件/注册表，可直接访问 |
| 撤回同意 | 关闭对应功能并删除对应本地数据 |

## 10. 未成年人

本软件不面向未成年人，也不明知收集未成年人个人信息。若监护人发现未成年人提供了个人信息，可联系我们删除。

## 11. 政策变更

本政策可能随软件版本更新修订，修订版随软件发布并在官方渠道公布。继续使用即视为接受修订后的政策。

## 12. 联系我们

- 反馈页：https://fcc.zyfun.com/feedback（请勿包含敏感个人信息）
- 软件内"关于"页提供的反馈入口

## 13. 法律适用

本政策适用中华人民共和国法律，履约地与争议解决地均为作者所在地（与《用户协议》一致）。

---

# 二、English Version

# Fan See See (fcc) Privacy Policy

Version 1.0 — Effective 2026-11-08. The Chinese text above prevails.

## 1. Scope

This policy applies to the Fan See See (fcc) Windows desktop application and its official website (https://fcc.zyfun.com). fcc is a **local-first** photo viewer/editor: browsing, editing, rendering and exporting all happen on your device. Only the features explicitly listed in Section 5 involve network communication.

## 2. Principles

- **Offline first**: core features need no network; auxiliary features fail silently when offline.
- **Data minimization**: each network request carries only the minimum fields needed.
- **No ads, no third-party trackers**: no ad SDK, no analytics SDK, no cross-app tracking, no behavioral profiling; the official server keeps only anonymous install/active counts (device hash + version + language, see 5.4).
- **Your images stay local**: photos/videos/music are never uploaded automatically (see Section 5 for the complete list of network transfers).

## 3. Information we never collect

We do not collect names, email addresses, phone numbers, contacts, location, government IDs, biometric data, browser data, or files unrelated to the software's functionality.

## 4. Locally stored data (never uploaded)

| Data | Location | Content / Purpose |
|---|---|---|
| Settings | `%LOCALAPPDATA%\fcc\fcc.json` | UI/display preferences, update options; if configured: AI endpoint URL, prompt history; the API key is stored DPAPI-encrypted (current user), never in plaintext |
| Per-image sidecars | `.fcc_cache\` next to your images | Effect parameters and undo history per image; delete anytime |
| Caches | `%LOCALAPPDATA%\fcc\.cache\`, install-dir `.cache\` | Shader/texture/model caches |
| Billing ledger (encrypted) | Registry `HKCU\Software\FanSeeSee`, `%LOCALAPPDATA%\fcc\pay.dat`, install-dir copy | AES-GCM encrypted: hardware-fingerprint digest, account-name digest, days used, paid/owed amounts, order records. **Hardware fingerprint = first 16 bytes of SHA-256(Windows MachineGuid ‖ C: volume serial ‖ user SID) — one-way hash, raw values never leave the device** |
| Crash report text | `crash\` subfolder of the program directory (default install: `%LOCALAPPDATA%\fcc\crash\`; installer/share-program runs write to `%TEMP%\fcc_installer\crash`) | Local until submitted (see 5.2) |
| GitHub access token | `%LOCALAPPDATA%\fcc\gh.token` | Optional; only if you configure one, used solely to raise the plugin market's GitHub API rate limit; DPAPI-encrypted |
| Plugin trial records | Registry `HKCU\Software\FanSeeSee\ExtPay\` | Trial states with anti-tamper check |
| Log | `%TEMP%\fcc_log.txt` | Local diagnostic log (512MB cap), never auto-uploaded |

## 5. Network transfers (complete list)

**5.1 Update check (on by default; auto-install off by default)** — Daily anonymous GET to the author's site `fcc.zyfun.com/api/v1/update` for the latest release: no device identifiers, only standard HTTP metadata (IP, User-Agent). Reminders on by default, silent auto-install off; both configurable in Settings.

**5.2 Crash reports (strictly opt-in)** — Reports (time, version, OS version, exception info, thread ID, memory info, stack addresses, a one-way digest of the current file name — a hash only, **the file name cannot be recovered**; the raw name is excluded by default and attached only if you opt in) are stored locally; they are submitted **only** if you confirm submission in the crash report window — to the author's site `fcc.zyfun.com/api/v1/crash` (no token required), where the author reviews them via the site's admin backend. Without your confirmation there is zero upload.

**5.3 Plugin market (user-initiated)** — GitHub API searches/downloads for `fcc-plugin-`/`fcc-extension-` repositories; falls back to mirror proxies (e.g., gh-proxy.com — the mirror sees the URL and your IP). Your PAT, if configured, is attached to GitHub API calls to raise rate limits; **on mirror fallback the authorized request is relayed through the mirror (the mirror could theoretically see the token)** — do not configure a PAT if this concerns you; anonymous mode is fully functional with lower rate limits.

**5.4 Payments (user-initiated)** —
- **Mainland China**: Alipay face-to-face payment (`openapi.alipay.com`): order number (`FCC+timestamp+random`, no device data), amount, subject "fcc support"; QR code + status polling.
- **Other regions**: PayPal hosted button in your browser; the browser returns a transaction token to a `127.0.0.1` port, verified via PayPal PDT; pending orders are re-checked via the PayPal Transaction Search API after restart.
- **Official-site order sync (fcc.zyfun.com)**: after a successful payment, at most 2 requests/day upload settled orders (order no., channel, amount, time, transaction id) together with a **device identifier = SHA-256(lowercased Windows account name ‖ hardware fingerprint) — a one-way hash; the plaintext account name and raw hardware values are never transmitted**. Purpose: cross-device payment recognition and de-duplication. The server stores only this one-way hash and the order records — **no hardware values, account names, or personal identities that could be linked back to you**. The About-page website link carries a device-recognition parameter (in encrypted form) whose content is nothing more than that same one-way SHA-256 device identifier — no hardware values, account names, or any reversible personal data — so the official site can recognize the visiting device.
- **Install & active statistics (fcc.zyfun.com)**: the installer reports one "install" event at install start and one at install success; the app reports an "active" event at startup on a fixed cadence (at most once per day for the first 7 days after install, then at most once per month; 3-second timeout, no retry the same day on failure). Fields: the one-way SHA-256 device identifier, event type (install/install_ok/active), app version, UI language — **no usage-behavior or content data**. The server aggregates regions with a country-level IP-range database (no precise location stored). Purpose: measuring install volume, install success rate, and activity to improve the product.
- Do not use the payment feature = zero transfers.

**5.5 AI assistant (optional; zero requests until configured)** — Connects only to the **user-configured** OpenAI-compatible endpoint (a local inference server keeps data on-device). Sends: your prompts and conversation history; screenshots you attach (base64 PNG); tool-execution context (app operations, Lua, file read/write/search in the working directory, command output per your instructions). The web_search tool sends queries to Bing (`cn.bing.com` when the system locale is mainland China, `www.bing.com` otherwise); ripgrep is downloaded from GitHub on first use of agent tooling.

**5.6 Component download** — `libmpv-2.dll` fetched from GitHub Releases (mirrors as fallback) when music/video playback is needed; static public file, no identifiers.

**5.7 Plugin payment pages (third party)** — Paid plugins are sold by their own authors: fcc merely opens the author's declared payment page (e.g., afdian, PayPal.me) in **your browser**; the subsequent payment flow does not involve fcc.

## 6. Recipients and cross-border transfers

GitHub (Microsoft: plugin market, component downloads), Alipay, PayPal, Bing (Microsoft), download mirrors, fcc.zyfun.com (author's site: update check, crash reports, feedback, order sync/query, visit recognition, install & active statistics), and any LLM provider you configure. Some recipients are located outside your country; data is processed there under each provider's privacy policy.

## 7. Security

AES-256-GCM encrypted ledger/order records with tamper checks; SHA-256 one-way device identifiers; DPAPI-protected tokens; HTTPS everywhere; daily quotas, idempotent de-duplication and cadence limits for site sync and telemetry (active: ≤1/day for the first 7 days, then ≤1/month; no same-day retry on timeout).

## 8. Retention and deletion

Local data is kept until you delete it (paths in Section 4; the registry key `HKCU\Software\FanSeeSee` can be removed via regedit — note this resets billing continuity per the User Agreement §2.7). Official-site order data consists solely of one-way device hashes and order records — nothing that can be linked back to a device, account, or person.

## 9. Your rights and controls

Update reminders/auto-install toggles; crash uploads impossible without your confirmation in the crash report window; AI requests impossible without a configured endpoint; payments optional; all local data directly accessible as ordinary files; consent withdrawable by disabling features and deleting the corresponding local data.

## 10. Children

The software is not directed at children; we do not knowingly collect children's personal information.

## 11. Changes

Revisions ship with software releases; continued use constitutes acceptance.

## 12. Contact

Feedback page: https://fcc.zyfun.com/feedback (please omit sensitive personal data), or the in-app About page.

## 13. Governing law

The laws of the People's Republic of China, consistent with the User Agreement.
