# tests/updater — P5 自动更新单元测试

单测：独立 `main`，不引 gtest，不接入 CMake 主目标（与 tests/pay 同款方式）。
`-DUPDATER_TESTS -DUPDATER_CORE_ONLY` 编入 updater 纯逻辑核心 + 注入钩子
（http / 目录 / remind-auto 布尔），**不联网、不触碰真实 %LOCALAPPDATA% 与
`HKCU\Software\FanSeeSee`**；工作目录全部位于 `build_pay_tests\upd_work\`。

## 编译运行（MSVC 环境，仓库根目录执行）

```bat
rem 需要 MSVC 环境（VS 开发人员命令提示符，或先 call vcvarsall.bat x64）
rem updater.cpp 以 -DUPDATER_CORE_ONLY 编入（纯逻辑；ImGui/Env/worker 线程段
rem 被编译期裁掉）；str_convert.cpp 提供宽窄转换；net_http.cpp 仅链接不实际
rem 调用（http 由注入函数替代）
mkdir build_pay_tests 2>nul
cl /nologo /std:c++17 /utf-8 /W3 /EHsc /O2 /MT /DUPDATER_TESTS /DUPDATER_CORE_ONLY /D_CRT_SECURE_NO_WARNINGS ^
   /Isrc /I3rd\json\single_include ^
   tests\updater\updater_tests.cpp src\updater.cpp src\net\net_http.cpp src\str_convert.cpp ^
   /Fe:build_pay_tests\updater_tests.exe /Fo:build_pay_tests\upd\ ^
   /link advapi32.lib winhttp.lib shell32.lib

build_pay_tests\updater_tests.exe
```

退出码 0=全过，1=有失败；末行打印 `updater tests: N passed, M failed`。

## 覆盖矩阵

| 组 | 内容 |
|----|------|
| sha256 KAT | FIPS 180-4 官方向量（空串 / "abc" / 56 字节块边界）+ mock payload sha 自洽性 |
| semver | 相等 / v·V 前缀 / 短版本补 0 / 前导零 / 四段拒绝 / 尾随点 / 非数字垃圾 / 数值比较（1.9<1.10） / 解析失败=0（不更新） |
| body sha256 解析 | 正常 / 缺失 / 大写 hex 归一 / 杂文本 / dash 形式 / 63 位拒绝 / 非十六进制拒绝 / 多处取首 |
| release json | 完整解析（version/sha/assetUrl）/ tag 垃圾 / asset 名不匹配（x86、错版本）/ 无 assets / body 缺 sha / 非 JSON |
| 站点回退 json（#13830） | fcc.zyfun.com /api/v1/update 形态完整解析 / GitHub 直链形态 / v 前缀归一 / tag 垃圾 / sha 63 位与非 hex 拒绝 / 大写归一 / http url 拒绝 / url 缺失 / 字段缺失 / 非 JSON |
| 状态机 | http 注入三态：AVAILABLE / UP_TO_DATE / FAILED（网络失败、解析失败）；auto 链 DOWNLOADING→VERIFYING→READY（确定性 payload 落注入临时目录）；sha 不匹配→删产物→FAILED |
| 备份/回滚 | 目录注入：fcc.json 备份→破坏→回滚恢复（#2624 起单文件，language.json 已废除）；空目录；回滚源缺失不崩溃 |
| 24h 节流 | 0/负数不跳过；<24h 跳过；恰满 24h 检查 |
| 失败不重试（#12500） | 检查发起即记录 last_check：网络失败/解析失败后 FAILED 且时刻已记录 → <24h 跳过（一天最多自动检查一次，检查失败不重试）；恰满 24h 允许下次；成功路径语义不变 |
| 自动重试纯逻辑（#3550） | 失败后重试延迟 1/5/15/30/60 分钟、越界=0；`kMaxAutoRetries=5`（第 6 次失败耗尽）；注册表记录 `"<ver> <count> <nextFt>"` 编解码往返与非法输入拒绝；安装结果标记 `ok <ver>` / `rollback <reason> [<ver>]` 解析（旧格式无版本尾注→ver 空） |

## 未覆盖（设计取舍，说明）

- `runUpdateStage` 双模式（`--update-download`：下载/校验/就绪；`--update-install`：
  等父退出/其他实例检测/复核/备份/安装/回滚/结果标记）、watcher（阶段镜像/取消/
  停滞 10 分钟自动取消 #13831）、退出钩子 `onAppExit`、worker 定时重试唤醒与
  注册表 `pay_upd` 结果/重试标记读写：涉及真实子进程/注册表/进程存活监视，属
  集成层 — 由 mock env（`FCC_UPD_MOCK=1`）+ debug-server 状态流转验证与真实
  更新演练覆盖（docs/release-checklist.md §4/§5）。
- UI 渲染段（`renderAboutUpdateSection`）：交付形态编译，人工/debug-server
  截屏验证（P3 同款验收方式）。

## mock 端到端（真实 FanSeeSee.exe，验收用）

```bat
rem #12500: 自动检查为事件驱动 — 仅用户打开文件时异步触发（≤1次/天, 失败不
rem 重试）；无文件参数启动/后台进程(--gen-thumb/--desktop-wallpaper)不检查。
rem 需安装版(update.enabled=true; 开发树 exe 不启动 worker)。
set FCC_UPD_MOCK=1
"%LOCALAPPDATA%\FanSeeSee\FanSeeSee.exe" 某图.jpg --debug-server --no-exit --exit-sec 60
:: 另开终端（打开文件后异步流转；不带文件参数启动则保持 IDLE=不检查）：
curl http://127.0.0.1:8620/env?prefix=update.
:: auto 链验证（config.* 全字段桥实时可写）：
curl -X POST http://127.0.0.1:8620/env -d "{\"config.update.auto_enabled\":true}"
curl -X POST http://127.0.0.1:8620/lua -d "return fcc.env_get('update.state')"
:: 预期流转：CHECKING → AVAILABLE（remind Toast）→ DOWNLOADING → VERIFYING → READY
:: （#3550 静默模型：READY=安装包驻留，退出程序时由安装 stage 静默安装；mock 驻留包
::  非真实安装器，READY 态不显示「重启以更新」且退出不安装，无副作用）
:: 重试观测：注入失败后 curl http://127.0.0.1:8620/env?prefix=update. 可见
::  update.autoRetries="<ver> <count> <nextFt>"；FAILED 态关于页显示「将自动重试（n/5）」
:: 24h 节流：再次带文件启动 → update.last_check 已记录（config.update.last_check）→ 保持 IDLE 不再检查
```
