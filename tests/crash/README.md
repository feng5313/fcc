# tests/crash — P6 崩溃收集与奖励单元测试（docs/pay.md §8 P6）

单测：独立 `main`，不引 gtest，不接入 CMake 主目标（与 tests/pay、tests/updater
同款方式）。`-DCRASH_TESTS -DCRASH_CORE_ONLY` 编入 crash_report 纯逻辑核心 +
注入钩子（http / 目录 / exe 基名 / pay 回调），**不联网、不触碰真实
%LOCALAPPDATA% 与 `HKCU\Software\fcc`**；工作目录全部位于
`build_pay_tests\crash_work\`。

## 编译运行（MSVC 环境，仓库根目录执行）

```bat
rem 需要 MSVC 环境（VS 开发人员命令提示符，或先 call vcvarsall.bat x64）
rem crash_report.cpp 以 -DCRASH_TESTS -DCRASH_CORE_ONLY 编入（filter/纯逻辑；
rem ImGui/Env/worker 线程段被编译期裁掉）；net_http.cpp 仅链接不实际调用
rem （http 由注入函数替代）；crypt32 = DPAPI token 往返
mkdir build_pay_tests 2>nul
cl /nologo /std:c++17 /utf-8 /W3 /EHsc /O2 /MT /DCRASH_TESTS /DCRASH_CORE_ONLY /D_CRT_SECURE_NO_WARNINGS ^
   /Isrc /I3rd\json\single_include ^
   tests\crash\crash_tests.cpp src\crash_report.cpp src\net\net_http.cpp ^
   /Fe:build_pay_tests\crash_tests.exe /Fo:build_pay_tests\crash\ ^
   /link crypt32.lib winhttp.lib

build_pay_tests\crash_tests.exe
```

退出码 0=全过，1=有失败；末行打印 `crash tests: N passed, M failed`。

## 覆盖矩阵

| 组 | 内容 |
|----|------|
| map symbolize | x64 真实格式 fixture（16 位 VA/Preferred load address/Publics+Static symbols 双段/垃圾行/$ 编译器标签过滤）→ rva 升序表；最近 ≤ 查找（命中/区间/低于首符号/超界）；容错：空文本/无头/头有但无符号行/无 preferred load address |
| demangle | MSVC 修饰名 → 可读名（`?x@@YAXXZ`→`x`）；非修饰名/空串原样；非法修饰名不崩 |
| report text | ReportInput → 确定性快照（逐字节比对）；未知模块 (unknown)/空文件名/两位序号帧；极小缓冲截断安全 |
| fingerprint | 同栈两次一致/一帧之差即不同/空栈有定义值；与自含 SHA-256 一致；SHA-256 KAT("abc") |
| dpapi | protect/unprotect 往返；密文不含明文；空 token；损坏 blob/垃圾/空输入拒绝不崩 |
| parse issue url | 201 body 完整/空 url/缺键/非字符串/非 JSON/401 形态 body |
| submit flow | 注入 http+pay 钩子：201→OK（fp=SHA-256(栈文本)[0..16)、URL 传递、pending.flag 清理）；attach_raw 勾选→file_raw 保留、不勾选→剔除且保留 file_hash；pay 拒绝→DUP；401/422/传输失败/无 token/201 缺 html_url→FAILED（401 时 URL 断言+标记保留可重试）；标题=[crash] ver code；标记指向不存在/路径穿越/垃圾报告→忽略；dismiss 清标记留文件 |
| retention | 14 份→保留最新 10 份（字典序=时间序）；wd_ 卡死报告与崩溃报告分家族各保留 10 份（#2198：wd_ 字典序靠后曾把真实崩溃报告挤出删除）；crash\maps\ 归档 map 保留：未引用的按 mtime 留最新 5 份（名字=指纹不可字典序；风主定量），**现存报告 map_hash 引用的指纹永不裁**（#2230：报告在→其构建 map 必在，符号化归档回退永不落空；此前纯 mtime 留 5 在并行高频重链下冲光致留存报告永远失配） |
| star check | 无 token→NEED_TOKEN 不发网不动 pay；204→pay(true)/STARRED+URL 断言；404→pay(false)/NOT_STARRED；500/传输失败→FAILED 且 pay 不动（24h 离线宽限语义） |
| symbolize e2e | exe 目录注入 fixture fcc.map → 提交体 fcc.exe 帧标注 `-> demangled+0xoff`（dbghelp 反修饰）；exc_module 行标注；`call chain:` 一行调用链；ntdll 帧不标注；#1923 报告 map_hash=正确指纹→标注生效 / 错误指纹**且无归档**→跳过符号化+note 行（宁缺毋错）/ 错误指纹**有归档**（crash\maps\<hash>.map，#2198 构建期 gen_map_hash.cmake 按指纹留存，并行构建重链场景）→归档 map 精确符号化+note 行 / 无 map_hash 行→兼容照常；无 map→note 行说明 |
| large map | ~2.5MB（3.5 万符号）map 正常读取与符号化 — readFileAllW 曾有 1MB 上限挡住 27MB 真实 fcc.map 的回归防线 |
| write-back (#2236) | 启动符号化写回 txt 本体：指纹匹配报告（exe 旁配套 fcc.map，安装器保证配套 #9662）→ 文件获得帧/exc_module `-> demangled+0xoff` 标注 + call chain；**报告机械帧（writeCrashReport/crashFilter）整行剔除**（风主#10511：只保留有用的 callstack；采集侧 attributeFrames 按地址区间+符号化端判定双保险，call chain 同步过滤 #2198）；幂等（重跑启动文件逐字节不变）；写回后文件仍可加载为 pending 且**提交栈指纹=原始 mod+rva 栈指纹**（DUP 判定不受写回影响）；指纹失配无归档/无自有帧 → 文件原样（宁缺毋错，note 只进弹窗） |
| token file | save→exists；落盘为 DPAPI 密文（不含明文）；过短 token 拒绝 |
| attribution | pending.flag exe= 行=当前 exe 目录→加载；大小写不敏感；归属其他实例→不加载且标记/报告保留；无归属行（v1）→兼容加载 |

## 未覆盖（设计取舍，说明）

- `crashFilter` 真实崩溃路径（SEH/filter 内落盘）：涉及真实进程崩溃，属集成层 —
  由演练覆盖（`FCC_CRASH_TEST=1` 人为除零 → 报告落盘 → 重启独立报告窗口 →
  `FCC_CRASH_MOCK_ISSUE=1` 假 201 自动提交 → 奖励生效），见 docs/pay.md §8 P6。
- UI 渲染段（`renderCrashReportWindow` / 关于页令牌+加星区块）/worker 线程节奏
  （5min/24h）：交付形态编译，人工/debug-server 截屏与 Env（crash.*/star.*）验证
  （P3/P5 同款验收）。

## 演练端到端（真实 fcc.exe，验收用）

```bat
rem ① 人为崩溃：5s 后除零 → 报告落盘（pending.flag 首行报告名+exe=归属行）
set FCC_CRASH_TEST=1
build_RelWithDebInfo\RelWithDebInfo\fcc.exe --exit-sec 30
rem 预期：进程异常退出（C0000094）；exe 目录 crash 子目录出现
rem       <yyyyMMdd_HHmmss>_C0000094.txt 与 pending.flag
rem       （#1923 起报告落 exe\crash，开发版/安装版各自独立）

rem ② 下次启动（同一路径的 exe）：独立崩溃报告窗口自动弹出；mock 假 201
rem   自动提交（3s）。归属其他实例（flag 内 exe= 指向别的目录）时不弹窗。
set FCC_CRASH_TEST=
set FCC_CRASH_MOCK_ISSUE=1
build_RelWithDebInfo\RelWithDebInfo\fcc.exe --debug-server --exit-sec 30
curl http://127.0.0.1:8620/env?prefix=crash.
curl http://127.0.0.1:8620/lua -d "return fcc.env_get('pay.rewardRemainDays')"
rem 预期：crash.winOpen=true；crash.submitState=OK；pay.rewardRemainDays=365

rem ③ 加星 mock（可选）：FCC_CRASH_MOCK_STAR=1(已加星)/2(未加星)，首检 5s
set FCC_CRASH_MOCK_STAR=1
build_RelWithDebInfo\RelWithDebInfo\fcc.exe --debug-server --exit-sec 30
curl http://127.0.0.1:8620/env?prefix=star.
curl http://127.0.0.1:8620/lua -d "return fcc.env_get('pay.starActive')"
rem 预期：star.state=STARRED；pay.starActive=true
```
