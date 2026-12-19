# fcc 发布检查单（release checklist）

> 用途：每次 GitHub Release 发布前逐项核对。updater 链路源码：`src/updater.cpp`。
> 仓库：`feng5313/fcc`　产物：`fcc-setup-<M.m.b>-x64.exe`

---

## 1. 版本与产物

- [ ] 主分支 `install.bat` 全量构建通过，安装到 `%LOCALAPPDATA%\FanSeeSee` 冒烟正常
  （`FanSeeSee.exe --exit-sec 5` exit 0）
- [ ] `build/fcc_build_version.txt` 文件 = 待发布版本 `M.m.b`（构建自动递增，发布前核对无手误；
      文件缺失时构建自动从最新 git tag +1 初始化；**build 段固定 3 位零填充**（如 `0.38.067`），
      001..999 溢出进 minor——版本串/文件名字典序 = 数值序，tag 与 asset 名须保持同格式）
- [ ] 安装包 = `cmake --build . --target installer` 产物，文件名
  **`fcc-setup-<M.m.b>-x64.exe`**（CMake 自动生成该名——asset 名不含 `v` 前缀，
  updater 按此规则匹配）
- [ ] 安装包手工安装一遍：向导 → 装完启动 → 卸载器清单完整
- [ ] 杀软（#2362）：Defender **云 ML 按哈希**误报（案例 Program:Win32/Contebrew.A!ml，
      ThreatID 251873）——同一二进制某构建命中、重编译换哈希即脱钩（2026-10-24 实测
      全家产物新哈希全干净）。发布新包后本机 `MpCmdRun -Scan -ScanType 3 -File <安装包>`
      自测；若命中，用 https://www.microsoft.com/en-us/wdsi/filesubmission 提交误报
      （仅对该哈希生效）。长期少发版可选购买签名证书（个人可用 Azure Trusted Signing，
      Sign CLI 已装）；build.bat 已接签名钩子：`set FCC_TS_VAULT/FCC_TS_CERT`（Trusted
      Signing，epyc 需代理）或 `set FCC_SIGN_PFX[+FCC_SIGN_PWD]`（signtool，TSA 可达），
      配置后 install 末尾自动 SHA256+RFC3161 签名，未配置仅警告跳过

## 2. Release body 模板（`sha256:` 行必填）

body 中**必须**包含以下行（updater 解析 `sha256:` 后的 64 位十六进制，
大小写不敏感，首处命中；缺此行 = 自动更新视为解析失败而放弃）：

````text
<变更说明...>

sha256: <fcc-setup-M.m.b-x64.exe 的 SHA-256 小写十六进制>

安装包: fcc-setup-M.m.b-x64.exe
````

生成哈希（cmd）：

```bat
certutil -hashfile fcc-setup-M.m.b-x64.exe SHA256
```

> ⚠️ 哈希必须针对**实际上传的那个 exe 文件**计算（重打包后必须重算）。
> 上传后在另一台机器下载回来复核一次哈希一致。

## 3. Asset 命名与上传

- [ ] asset 文件名与 body 完全一致：`fcc-setup-<M.m.b>-x64.exe`
- [ ] tag = `v<M.m.b>`（带 v；updater 自动去 v 比较）
- [ ] release 标记为 Latest（`releases/latest` API 返回它）
- [ ] 不上传多余同名变体（x86/zip 等）——updater 只认上述精确名，
      多余 asset 无害但易混淆

## 4. 更新链路验证（旧版本 → 新版本；#3550 VSCode 式静默后台更新）

在装有**旧版本**的机器上（auto 默认开；存量配置经 compat v1→v2 迁移为开）：

- [ ] 关于页「更新」→ [检查更新] → 显示「新版本 vM.m.b 可用」
      （remind 开启时右上角 Toast 一次）→ 自动进入「下载中...」（独立 stage
      进程，父进程退出不影响下载）→「校验更新中...」→「更新已就绪（vM.m.b）」
      +「退出程序时自动安装」+ [重启以更新] 按钮；**程序继续正常运行，不被打断**
- [ ] 退出程序 → `%TEMP%\fcc_upd_install.exe --update-install` 静默安装
      （`%TEMP%\fcc_log.txt` 有「静默安装完成」）；再次启动 → 右上角 Toast 一次
      「已更新到风吹吹 M.m.b。」；关于页版本号 = 新版本；`fcc.json` 内容与更新前
      一致（用户设置零丢失）；自定义 lua/shader 完好
- [ ] 就绪后不退出、直接点 [重启以更新] → 程序退出 → 静默安装 → 新版本自动重启
      （同样弹「已更新到风吹吹」Toast）
- [ ] 关闭「自动更新」后检查：停在「新版本可用」+ [下载并安装]（点击 = 下载→
      就绪→立即安装并重启）；就绪态不会在退出时自动安装（手动路径已装）
- [ ] 多实例：就绪后一个实例退出不安装（stage 检测安装目录内仍有主程序 →
      推迟，日志「推迟到下次退出」），最后一个实例退出后安装
- [ ] 重试：断网或篡改 release body sha256 → 「下载失败，将自动重试（1/5）」→
      1 分钟后自动重试（延迟 1/5/15/30/60 分钟，`pay_upd\retry` 记录跨重启续期）；
      连续失败 5 次重试后不再自动下载（关于页 [检查更新] → [下载并安装] 仍可手动）；
      用户点 [取消下载] 不计失败不重试；网络恢复后任一重试成功 → 记录清零
- [ ] `%TEMP%` 内 `fcc_upd_stage.exe` / `fcc_upd_install.exe` / `fcc_update_*.part` /
      `fcc_upd_plan.json` / `fcc_upd_state.json` 在新实例启动 ~15s 后被清理
      （有在途下载或就绪安装包时跳过清理）

## 5. 回滚路径（安装失败时自动执行）

- [ ] 失败后 `%LOCALAPPDATA%\fcc\backup\<旧ver>\` 内有 fcc.json
      备份，且安装目录文件已恢复
- [ ] 下次启动 Toast「上次自动更新失败，已恢复原配置」；该失败计入自动重试
      （`pay_upd\result` = "rollback <reason> <ver>"，按版本最多 5 次重试）

## 6. 发布后

- [ ] GitHub release 页面核对 body 的 `sha256:` 行格式（64 hex、无空格插入）
- [ ] 匿名 API 抽查：
      `curl -H "Accept: application/vnd.github+json" -H "User-Agent: fcc/x"`
      `https://api.github.com/repos/feng5313/fcc/releases/latest`
      → `tag_name` / `body` / `assets[0].browser_download_url` 三字段齐备
      （仓库须公开可匿名访问；私有化时 GitHub 检查链 404 → 客户端自动回退
      fcc.zyfun.com `/api/v1/update`，见下条）
- [ ] 站点回退抽查（#13830 检查链第③源，GitHub 不可达/限速时生效）：
      `curl https://fcc.zyfun.com/api/v1/update`
      → `{"tag","asset","url","sha256"}` — tag=GitHub 最新 release（站点每
      小时对账）；sha256=缓存文件实测值（缓存就绪）或 body sha；url=站点
      `/dl/<asset>`（就绪）或 GitHub 直链。服务器对账失败时查
      `DL_GH_TOKEN`（私有仓库须配）与 `/api/v1/admin/dl` 的 `last_error`
- [ ] 若付费/更新链路有变更，同步更新本检查单对应小节

---

## 7. 付费体系发布节（2026-10-20 更新；付费方式：仅年度付费）

> 适用于任何包含付费体系（src/pay/、tools/paycrypt、seal 流程）的发布。
> 付费方式实况（2026-11-27 更新，事务#2877）：**仅年付**，固定 18.00（CNY/USD 1:1）；
> **通道无选择页、全自动决策（风主钦定）**：当且仅当 地址为中国大陆 且
> 界面语言=简体中文 → 支付宝（人民币区 ¥18.00/年），其余一律 PayPal
> （美元区 $18.00/年）——打开对话框即确认页；月付/结清/顶格
> 方案、首月礼遇入口与奖励（崩溃奖励/加星免计费）机制已按风主令移除；提前付费
> =捐赠（有机会获不计费使用时长，倍率纯内部）：跨度 >2 年→本机本账户永久停止
> 计费，≤2 年→暂停计费 N 天后恢复；超过一年需多次付费（每次固定一年金额）。
> 事件驱动模型（#10811）：Working 页两按钮「取消支付/我已完成支付」，任一点击
> 触发一次真实检测；未点击不自动轮询/无脑重试；单次通道故障即豁免（30 天延迟
> 提醒）。注册表键 = HKCU\Software\FanSeeSee（计费/文件关联均挂此键，值名 pay）。
> 通道实况（2026-10-20 更新）：PayPal = **托管按钮+PDT 验真唯一形态**（Orders API
> client_id/secret 通道已按作者要求移除）：webscr 收款 + return=127.0.0.1 回跳捕获
> tx + cmd=_notify-synch 官方验真四重校验 Completed/mc_gross=18.00/USD/invoice 后
> 落账；hosted_button_id 与 pdt_identity_token 均内嵌默认值（作者 paypal.com 实际
> 配置；token 仅交易查询权限泄露无害），`FCC_PAY_CREDS_FILE` JSON 可覆盖；token
> 缺失时诚实 Fail 绝不落账。支付宝当面付 = precreate 出码 + 按钮触发单次
> alipay.trade.query 验签落账（凭据仍待作者注入；故障单次即豁免）。

### 7.1 源码形态（入库态）

- [ ] 运营期入库态 = **密封**：`src/pay/` 仅 `*.enc`×10 + 薄壳
  `pay_stub.h`/`pay_channel.h`/`pay_site.h`（三处文件头 AI 声明一致，见 §7.6）；
  明文主档 `secrets/plaintext/`（剥注释版，不入库）
- [ ] 开发模式保留：明文直编 `src/pay/`（`FCC_PAY_SEAL=OFF` 默认；`build.bat`
  探测 `.enc` 自动 ON；产物 `pay_integrity.cpp` 由 `genint --plain` 对明文生成）
- [ ] `secrets/`（pay_master.key / plaintext/ / alipay_creds.json）不入库
  （`.gitignore`），作者离线备份 ≥2 份；密钥档可由仓库内落点重建
  （`tools/payseal/derive_master_key.py`，幂等实测 ✓）
- [ ] 泄漏审计零命中（工具 `temp/p9_audit.py` 可复跑）：PEM 私钥块 / PAT 值
  （ghp_/github_pat_）/ 主密钥值（64-hex 裸串与 0x 逗号形态）/ 分片值越出
  合法落点（CMakeLists `_rs_cache_ca`、build.bat `PAY_SHARD_B`、paycrypt 内嵌、
  pay_stub.h `kResCacheSalt4`）/ 凭据真实值。**双档口径**：私钥值零容忍；
  app_id+支付宝公钥=公开线路参数，仅允许内嵌落点 pay_channel.h 与测试断言
  （pay_tests.cpp）；PEM/PAT 测试 fixture 豁免（crash_tests/pay_tests）

### 7.2 上线前 seal 四步（流水线全程只用仓库内材料+明文主档，走查 2026-11-08）

- [ ] ① `secrets/plaintext/` 剥注释明文主档 → `python tools\payseal\seal.py`
  （derive→strip→encrypt×10[落点交叉校验]→verify×10→roundtrip×10 逐字节；
  清单=原 9+pay_site.cpp（含服务端共享密钥 #11630，genint hash 布局保持 8））
- [ ] ② `src/pay/` 删明文，仅留 `*.enc` + 薄壳×3（stub/channel/site）
- [ ] ③ `build.bat`（探测 `.enc` 自动 `-DFCC_PAY_SEAL=ON`）全量构建 + 篡改演练
  （tests/pay/README.md：演练①改 .enc 1 字节→无 UI/无 stdout/不退出/CPU<1%
  （实测 PASS 2026-11-08 ✓）；演练②已废（钩子随 PAY_TESTS 退役，参数归 updater）；
  演练③正常版 --exit-sec 5 exit 0 ✓）
- [ ] ④ 提交 `.enc`
- 走查记录：2026-11-08 seal.py 全流水线跑通（encrypt/verify/roundtrip ×10
  逐字节）；部分集 decryptset 必然整体降级（防篡改设计语义，勿在部分 .enc
  目录上期望"成功"）。旧 build_pay_tests\seal.bat 已被 tools/payseal/ 取代。

### 7.3 i18n 六语对齐（发布前必查）

- [ ] 六语言（zh_CN/en_US/ja_JP/fr_FR/de_DE/es_ES）key 计数一致：
  `pay.*` 32（2026-11-08 实测；含 #2332 daily_limit 等新增）、`update.*` 21
  （2026-11-21 #13830：+download_install/cancel_download/download_failed）、
  `crash.*` 24（star.* 与奖励键已随机制删除；
  机制类提示文案不进 UI：#10820/#10822 已删 channel_fail_credit/
  excluded_days/about_link，pay_failed 仅留"请稍后重试"用户指引；
  通道选择页已删（#10824 自动决策）：channel_page/recommended/next/back 删除；
  `editor.fcp_newer_readonly`（P7）各 1）
- [ ] src 内 `_()` 引用的全部 key 六语齐备（工具 `temp/i18n_audit.py` 可复跑，
  2026-11-08 零命中 ✓；含 secrets/plaintext 明文主档源）

### 7.4 版本一致性

- [ ] `build/VERSION` = `g_fcc_version`（build 目录 fcc_version_gen.cpp）：
  **发布必须在单一 build 目录流程内完成**（主分支 install.bat 天然满足）；
  多配置工作目录（build + build_RelWithDebInfo 并存）时 configure 才递增
  版本号，未重配置的目录会滞后一个编译号（P9 实测现象，非缺陷；
  发布前禁止混用多配置目录后直接打包）
  注：build/VERSION 位于固定的 `build/` 目录（被 git 忽略），多配置目录
  共享同一版本序列

### 7.5 release body / asset（见上方 §2/§3，updater 契约）

- [ ] body `sha256:` 行 + asset `fcc-setup-<M.m.b>-x64.exe` 命名规则与
  `src/updater.cpp` extractSha256/parseReleaseJson 同步修改（三方一致性）

### 7.6 LICENSE 与文档

- [ ] LICENSE 中英文条款逐条严格一致（第二条 2.1~2.7：后付费/金额以付费界面
  为准/提前付费捐赠+随机倍率免费时长（UI 不提倍率，LICENSE 保持泛化表述）；
  6.4 中英不一致以中文为准）；金额与倍率语义与 `src/pay/pay_core.cpp`
  实现一致（年费 1800 分、drawBonusMult 2~5=纯内部随机，捐赠跨度>2年=永久
  停止计费/≤2年=暂停计费，UI 文案按风主 #10877 定稿）
- [ ] AGENTS.md / pay_stub.h 文件头 / paycrypt --help 三处
  AI 协作协议声明一致（docs/pay.md 已作废删除，2026-10-20）
- [ ] PayPal 托管按钮核对：作者 paypal.com 按钮设置中金额与产品年费一致
  （18 USD；若按钮端保存了固定金额则以按钮端为准，客户端 amount 参数
  仅在按钮未保存金额时生效）
- [ ] PayPal PDT 令牌核对：内嵌默认 `kPaypalPdtTokenDefault`（pay_channel.cpp）
  与商家后台 Payment Data Transfer 页 Identity Token 一致（更换时同步常量并
  重跑 T21b）；`FCC_PAY_CREDS_FILE` 的 `paypal.pdt_identity_token` 仅联调覆盖用；
  检查按钮/账户未锁定 return URL（否则付款后无回跳 → 诚实 Timeout）

---

> 维护：updater 链路设计见 `src/updater.cpp` 头注释与本文档；
> seal 流程见 tests/pay/README.md。
> 发布模板与 updater 解析规则必须同步修改（`src/updater.cpp` extractSha256 /
> parseReleaseJson 与本文件 §2/§3）。
