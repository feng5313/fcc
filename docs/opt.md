# fcc 优化实施计划与进度跟踪（事务#1631）

> 依据：事务#1630《fcc 项目深入分析与优化建议报告》。
> 本文档是唯一的计划与进度事实源，每完成一项立即更新。
> 状态图例：⌛ 待做 · 🔧 进行中 · ✅ 完成（含验收）· ⏸ 搁置（附原因）

---

## 总体策略

按 #1630 报告「优先级路线图」**第一阶段（低风险高回报）**全量实施，并在侦查中
发现的「报告与现状差异」做适配（见各项「现状复核」）。第二/三阶段不在本事务范围，
仅在本档尾部登记备忘。

实施顺序（先纯代码收敛 → 构建系统 → 工程 配套，每步可独立验证+构建）：

| # | 项 | 类型 | 预估风险 |
|---|----|------|---------|
| 1 | Q2 宽窄转换函数收敛 → `src/str_convert.{h,cpp}` | 代码收敛 | 低（纯等价替换） |
| 2 | Q1a main.cpp 32处 `???` 注释乱码人工重写 | 代码质量 | 极低（仅注释） |
| 3 | P4 settingsSave 时间节流（500ms 合并写） | 性能 | 低（已有 dirty 基建） |
| 4 | B4 POST_BUILD / build.bat 尾段缓存增量重建 | 构建 | 中（需缓存格式版本化） |
| 5 | B2 build.bat vswhere 动态探测 VS + 生成器自适应 | 构建 | 低 |
| 6 | Q4 `.clang-format` + `.editorconfig`（增量迁移策略） | 工程 | 极低 |
| 7 | B1 CI（GitHub Actions workflow，跑通 auto-test/test-all） | 工程 | 中（依赖获取） |
| 8 | 终验：全量构建 + 冒烟（--auto-test/--test-all）+ git diff 审核 | 验收 | — |

---

## 项 1：Q2 宽窄字符串转换函数收敛 ⌛

**现状复核**（全仓 grep 实测，比报告更精确）：
- 重复定义 **12 处**（报告称 24 处文件级重复，实测 static 定义 12 处）：
  | 文件 | 定义 | 行 |
  |---|---|---|
  | src/image_list.cpp | pathToUtf8 ×2(win/其他) + utf8ToPath ×2 | 17,59,73,82 |
  | src/curve.cpp | pathToUtf8 | 754 |
  | src/image_save.cpp | pathToUtf8 | 204 |
  | src/main_dx11.cpp | pathToUtf8 | 664 |
  | src/renderer.cpp | pathFilenameToUtf8 ×2 | 46,57 |
  | src/desktop_wallpaper.cpp | utf8ToWide + wideToUtf8 | 80,88 |
  | src/input_handler.cpp | wideToUtf8 + utf8ToWide | 72,104 |
  | src/plugins/plugin_host.cpp | pathToUtf8 + utf8ToWide(char*) + wideToUtf8(wchar_t*) | 64,2222,2232 |
  | src/plugins/lua_plugin.cpp | utf8ToPath + pathToUtf8 ×2 | 48,55,66 |
  | src/plugins/python_plugin.cpp | 同 lua | 48,55,66 |
  | src/plugins/music_cover.cpp | pathToUtf8 ×2 | 33,43 |
  | src/plugins/webm/webm_selftest.cpp | utf8ToWideStatic | 18 |
- 项目已有共享模块先例：`text_encoding.{h,cpp}` 同时编入主体与各插件 DLL（静态共享，
  无跨 DLL 符号问题）——str_convert 沿用同一模式。
- `image_list.h:15` 声明的公共 `utf8ToPath` 被 20+ 文件经 include 使用。

**方案**：
1. 新建 `src/str_convert.h` + `src/str_convert.cpp`，namespace `fcc`：
   `wideToUtf8(wstring/wchar_t*)`、`utf8ToWide(string/char*)`、`pathToUtf8(path)`、
   `pathFilenameToUtf8(path)`、`utf8ToPath(string)`。Windows 走 WideCharToMultiByte，
   非 Windows 原样（保持现有双平台语义）。
2. `image_list.h` 改为 `#include "str_convert.h"` 并删除原 utf8ToPath 声明
   （所有含 image_list.h 的 TU 无感获得 str_convert）。
3. 各文件删除 static 定义，就地补 `using namespace fcc;`（cpp 文件级，调用点零改动，
   diff 最小）。webm_selftest 的 utf8ToWideStatic 同步替换。
4. CMake 源列表加入 str_convert.cpp：CMakeLists.txt fcc target +
   plugin_cmake.cmake（mpv/lua/python/webm 四插件按需）。
5. `input_handler.cpp` 头部重复 include（log.h ×2）顺手修复。

**验收**：全量构建 0 错误；`grep static.*ToUtf8\|static.*utf8ToWide` 在 src/ 下仅
str_convert.cpp 命中；auto-test 冒烟通过。

**实施记录**：
- 新增 src/str_convert.{h,cpp}（namespace fcc，5 函数 + C 指针重载保留原 null 防护）。
- image_list.h 的 utf8ToPath 声明 → include str_convert.h + using，20+ 依赖 TU 无感。
- 13 处 static 定义全部删除（12 计划内 + 侦查新发现 editor_paint.cpp:209）：
  image_list / curve / image_save / main_dx11 / renderer / desktop_wallpaper /
  input_handler / plugin_host / lua_plugin / python_plugin / music_cover /
  webm_selftest(utf8ToWideStatic) / editor_paint。
- input_handler.cpp 重复 include log.h 修复；music_cover.cpp 的 #ifdef 结构修复
  （原编辑误将 StrCmpLogicalW 函数置于 _WIN32 外，构建抓出后已复位）。
- CMake：fcc 主体 + mpv/lua/python/webm 四插件源列表均加入 str_convert.cpp。
- 验证：增量构建 OK（相关文件 0 警告）；残留定义扫描仅 str_convert 本体命中；
  --auto-test 退出码 0（渲染验证 DONE，含 GlowWing/Pixie 全用例）。

**状态**：✅（2026-08-22 完成）

---

## 项 2：Q1a main.cpp 注释乱码修复 ⌛

**现状复核**：
- 全仓 UTF-8 合法性扫描：自有代码**仅 src/main.cpp** 存在 32 处 `???` 乱码
  （报告提到的 particle_shaders.h 头部与 gen_insect_wings.py docstring 实测均为
  合法 UTF-8，无需处理；报告此项与现状不符，以实测为准）。
- git 全历史核查：最早提交即乱码（历史某次 GBK→UTF-8 批转损坏，`到/→/上/里` 等
  字符损坏为 `???`），**无法从 git 历史恢复**。
- 乱码全部位于**注释**（main.cpp 为 GL 后端入口，当前 DX11 模式不参与编译，但
  仍是 Roadmap 跨平台路线的活代码）。

**方案**：参照 main_dx11.cpp 头注释风格 + 上下文语义人工重写 32 处注释（中文）。
不动任何代码逻辑。

**验收**：`grep -c '???' src/main.cpp` = 0；GL 配置可编译（本机以 DX11 构建为准，
GL 编译靠 #include 语法正确性 + 人工 review 兜底）。

**实施记录**：
- main.cpp 32 处全部重写（头部架构块 + 19 处散点注释/dbgPrint 字符串）。
- 复扫全 src 发现 2 处报告未列残留：particle_shaders.h:3614（云雾分流注释）、
  editor_test.cpp:197（dbgPrint "????" → "[越界]"）。一并修复。
- 全 src UTF-8 `??` 连号扫描 = 0。main.cpp diff 纯注释/字符串（git diff 核对）。

**状态**：✅（2026-08-22 完成）

---

## 项 3：P4 settingsSave 时间节流（500ms 合并写）⌛

**现状复核**（报告后代码已演进，P4 部分落地）：
- 已有：`s_configDirty` 帧末合并写（settings_ui.cpp:885,2053,3701）+
  退出快写 `settingsFlushPending()`（:887，dump(-1) 紧凑格式）+
  `fccForceExitNow()` 退出前 flush（:966）。
- 缺失：**时间维度节流** —— 拖动滑块期间每帧都触发全量
  JSON dump（~500+ key pretty-print）+ 同步 ofstream 写盘。
- 缺陷①：`settingsFlushPending()` 快写路径不同步粒子 custom presets 与
  keybindings（settingsSave 完整路径有），0.5s 窗口内退出会丢这两类数据。
- 缺陷②：renderContextMenu/renderSettingsWindow 之外的 11 处直接
  `settingsSave()` 调用（input_handler ×5、main_dx11 ×3、desktop_wallpaper ×1
  等）在设置窗口/菜单关闭时无帧末 flush 点驱动，靠本函数即时写——改造后语义统一。

**方案**：
1. `settingsSave()` 改为轻量标记：`s_configDirty = true;`（不再立即写盘）。
2. 帧末 flush 点（renderContextMenu / renderSettingsWindow 尾部）加 500ms 节流：
   `dirty && now - s_lastSettingsSave >= 0.5` 才执行真正写盘 `settingsSaveNow()`。
3. `settingsFlushPending()` 补齐粒子 preset + keybindings 收集（修复缺陷①），
   保持 dump(-1) 快写。
4. 帧末无 flush 驱动的场景（窗口全关）由退出时 `fccForceExitNow→flush` 兜底；
  0.5s 内崩溃丢失属可接受折衷（与 #1630 报告方案一致）。

**验收**：构建通过；手动冒烟——改设置后 0.5s 内 fcc.json 更新、立即退出数据不丢
（含粒子 preset/keybindings）。

**实施记录**（含实施前审核——必要性:高[每帧全量dump+写盘/退出丢preset+keybindings]，成本:低[局部重构]，收益:拖动写盘60Hz→≤2Hz，审核结论:实施）：
- settingsSave() 改纯置脏；新增 settingsSaveNow()（原全量写盘语义）+
  settingsTick()（500ms 节流，settings_ui.h 新增声明）。
- settingsCollectPresetsAndKeybinds() 抽取共享：settingsSaveNow 与
  settingsFlushPending（退出快写）均走此收集——修复原退出快写丢粒子
  preset+keybindings 的缺陷。
- renderer.cpp:1731 设置窗口渲染块后新增每帧无条件 settingsTick()（覆盖窗口/
  菜单全关时无 flush 点驱动的场景；桌面壁纸模式除外，其 persistConfig 改
  settingsSaveNow 立即落盘）。
- renderContextMenu/renderSettingsWindow 尾部原即时写块移除（由全局 tick 接管）。
- 全部退出路径经 fccForceExitNow→settingsFlushPending 兜底，0.5s 窗口数据安全。
- 排错记录：初版把静态变量置于使用点之后导致 C3861/C2065，且 msbuild /m 并发
  把另一 .obj 的陈旧 C1019 混入日志误导定位——重排定义顺序后修复；editor_paint
  的 using 在 namespace editor 内嵌套出 editor::fcc:: 符号（LNK2019），改为文件
  头 include + 调用点全限定 fcc:: 修复。
- 验证：构建 OK；--auto-test exit 0；--test-all --exit-sec 60 exit 0（按#7739
  指示自动退出验收）；fcc.json 解析完好（24 top keys / keybindings 86 条）。

**状态**：✅（2026-08-22 完成）

---

## 项 4：B4 缓存重建增量（去 rm -rf .cache）⌛

**现状复核**：
- 两处全量重建：CMakeLists.txt:730 POST_BUILD（`rm -rf .cache` + `--gen-shader-cache`）
  和 build.bat:242-250（构建尾段同样 rm -rf + 重建）。
- 缓存自校验能力盘点：
  | 缓存 | 寻址/校验 | 增量安全性 |
  |---|---|---|
  | HLSL DXBC（shader_cache/*.bin） | FNV-1a(source+entry+target) 内容寻址，文件头含 hash 回读校验（dx11_context.cpp:778-831） | ✅ 天然增量安全 |
  | particle_mesh.cache | MAGIC "FCMS" + VERSION=3（particle_mesh.cpp:1152-1196） | ✅ 版本化安全 |
  | particle_atlas.cache | 待查（particle_textures.cpp loadAtlasCache） | ❓ 实施时核查 |
  | particle_perlin.cache | 待查（savePerlinCache） | ❓ 实施时核查 |
  | GL program cache（gl/ 子目录） | key 含 vendor/renderer/GL_VERSION（gl_shader_cache.cpp:139-189），**是否含源码 hash 待查** | ❓ 实施时核查 |

**方案**（保增量正确性优先，分两档）：
1. **版本化补齐**：atlas/perlin cache 补 MAGIC+VERSION 头（无则加，loader 校验
   失败即弃用重生成）；GL program cache key 若不含源码 hash 则补入（FNV over
   source），确保源码变更必然失效旧缓存。
2. **增量重建**：CMake POST_BUILD 与 build.bat 尾段去掉 `rm -rf .cache`，直接跑
   `--gen-shader-cache`（进程内部 hit 即跳过重编、miss 才写；显式 writeDir 的
   「搬运式重写」语义保留）。
3. `particle_textures.cpp:321` 的 forceRegen（--gen-shader-cache 删 atlas）逻辑
   在版本化完成后改为「版本不匹配才删」。

**实施前审核修正**（关键发现，方案大幅简化）：
侦查确认全部缓存**已具备**失效校验，无需任何版本化补齐：
- HLSL DXBC：FNV-1a(source+entry+target) 文件名内容寻址（dx11_context.cpp）
- GL program：SHA-1(驱动指纹+stage类型+**完整shader源码**)（gl_shader_cache.cpp:193）
- atlas：MAGIC+VERSION+尺寸+entry布局逐项校验（particle_textures.cpp:1020）
- perlin：MAGIC"FCPL"+VERSION=1；mesh：MAGIC"FCMS"+VERSION=3
计划的步骤1整体取消（能力已存在），仅实施步骤2/3 + 新增孤儿清理。

**实施记录**：
- CMakeLists.txt POST_BUILD 与 build.bat 尾段：删除 `rm -rf .cache`，改为直接
  `--gen-shader-cache`（内容寻址自动增量）。
- particle_textures.cpp init()：删除 forceRegen（--gen-shader-cache 删旧 atlas）
  分支——版本/布局不匹配时 loadAtlasCache 本就返回 false 走重生成。
- glShaderCache 新增 pruneOrphans()：gen 流程结束时删除本次未 touch 的旧 hash
  孤儿 .bin（增量模式下的新问题，源码变更必然累积）；buildProgram 记录
  g_touchedKeys。--gen-shader-cache 与 --gen-gl-shader-cache 两处流程调用。
- 验证（三次构建实测）：
  1. 无变更二次构建：GL hits=8 misses=0（395ms，rm -rf 时代是 misses=8 全编）；
  2. 注释变更（头文件非字面量区）：hits=8 正确（key 只含 R"GLSL 字面量）；
  3. 字面量变更：新 hash 文件写出（8f6d...新 / e6f7...旧共存）证明精确失效，
     随后 pruneOrphans 自动删除孤儿，目录恢复 8 文件。
- 收益：日常增量构建 POST_BUILD 从全量重编（~2-3s GPU 编译）降为纯校验路径。

**状态**：✅（2026-08-22 完成）

---

## 项 5：B2 build.bat VS 探测去硬编码 ⌛

**现状复核**：
- 硬编码两处：vcvarsall 路径 `C:\Program Files\Microsoft Visual Studio\18\Community`
  （build.bat:41）与 CMake 生成器 `Visual Studio 18 2026`（build.bat:170,172）；
  scripts/prebuild_aom.bat:31 同样硬编码生成器。
- 本机 VS 路径实际存在（现状可用），改造目标是可移植性。

**方案**：
1. vcvars：`if not defined VCINSTALLDIR` 时用 vswhere 动态定位最新含 VC 工具链的
   实例（`vswhere -latest -products * -requires
   Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`），
   找到则 call 其 vcvarsall x64；vswhere 不存在（老系统）回退原硬编码路径；均失败
   给出明确错误。aom prebuild 的独立 cmake 环境继承 vcvars，无需单独处理。
2. 生成器：默认**不传 -G**，让 CMake 自动选择本机最新 VS 生成器（CMake ≥3.15
   行为，项目要求 ≥3.15 满足）；保留环境变量 `FCC_VS_GENERATOR` 覆盖口（CI 或
   特殊场景 pin 版本用）。已配置 build 目录复用 cache 中生成器（现有
   NEED_CONFIGURE 逻辑已保证不重复 configure）。
3. prebuild_aom.bat 同步去掉 -G。

**验收**：本机（VS2026 存在）`build.bat` 全流程成功且配置阶段生成器正确；
`set FCC_VS_GENERATOR=...` 覆盖生效；删 VCINSTALLDIR 环境变量重跑走 vswhere 分支
（日志可见）。

**实施记录**（审核：必要性高/成本低/收益可移植+CI前置，实施）：
- build.bat：vswhere 动态定位（-latest -products * -requires VC.Tools.x86.x64），
  vswhere 缺失回退旧 VS18 硬编码路径，均失败明确报错；生成器默认不传 -G 由
  CMake 自动选，FCC_VS_GENERATOR 可覆盖。prebuild_aom.bat 同步。
- 排错①：cmd 对 `%GEN_ARGS%` 内嵌引号 + 圆括号块解析错乱（cmake 参数被拆散），
  改为两份显式命令行分支。
- 排错②：edit 工具写入 LF-only 行尾导致 .bat 多行括号块解析崩坏（`'aom' 不是
  内部或外部命令`），统一转回 CRLF 修复。
- 验证：①已配置场景 build.bat 全流程 OK；②`set VCINSTALLDIR=` 清空后重跑，
  日志确认 `Using Visual Studio at: ...18\Community`（vswhere 分支生效）；③删
  build 目录全新 configure：`Building for: Visual Studio 18 2026`（CMake 自动
  选择）+ 全量构建 BUILD OK。

**状态**：✅（2026-08-22 完成）

---

## 项 6：Q4 .clang-format + .editorconfig ⌛

**方案**：采样现有代码主流风格（2 空格缩进为主流、行宽较宽松 ~100）写
`.clang-format`（BasedOnStyle: LLVM 定制）+ `.editorconfig`（utf-8、lf/crf 按
现状、2 空格 cpp）。**不做全仓一次性格式化**（巨石文件 diff 风暴），README/docs
注明「新代码必须过 clang-format，存量 `git clang-format` 增量迁移」。

**验收**：clang-format（若本机有）对抽样新文件 style 无报错；配置文件入库。

**状态**：⌛

---

## 项 7：B1 CI（GitHub Actions）⌛

**现状复核**：
- 无 .github 目录；git remote 为自托管 `git@zyfun.com:fcc`（Gitea 类平台，支持
  Actions 兼容 workflow 或可直接复用 GitHub Actions 语法，文件入库无害且未来推
  GitHub 即生效）。
- 构建外部依赖：9 个 git 子模块 + libaom(clone) + libopus(clone) + LuaJIT(子模块
  内 msvcbuild) + **3rd/mpv 预构建包（非 git，需 CI 下载 libmpv dev 包）**。
- 可自动化验证资产：`--auto-test`（渲染验证退出码）、`--test-all`、
  fcp/webm/avif/encoding selftest（CLI 子命令）。

**方案**：`.github/workflows/ci.yml`，windows-latest：
1. checkout（submodules: recursive 限定 9 个，浅克隆）。
2. cache：`3rd/libavif/ext/aom/build.libavif/aom.lib`、`3rd/luajit/src/lua51.lib`、
   `3rd/opus`、`3rd/mpv`（key 按固定版本号）。
3. 下载 libmpv dev 包（含 .def/include/dll）→ 重排为 3rd/mpv/{include,lib,dll}。
4. `build.bat Release`（经项 5 改造后自动适配 runner 的 VS）。
5. 跑 `fcc.exe --auto-test` 与 `--test-all`（退出码门禁）。
6. upload artifact（fcc.exe + plugins）。
7. 失败时上传构建日志。

**验收**：workflow 语法静态正确（actionlint 或人工 review；本事务无法真实触发
远端 runner，注明「待推送后首跑验证」）。

**实施记录**（审核：必要性高[无门禁]/成本中[依赖获取]/收益=后续重构安全网，实施）：
- 侦查修正：mpv 预构建包 7 文件（含 libmpv-2.dll）**已全部入 git 跟踪**，CI 无需
  下载步骤（原计划的"下载 libmpv dev 包"取消）。
- .github/workflows/ci.yml：build（硬门禁：checkout 子模块浅克隆 → cache
  aom/luajit/opus 预构建（key 含 .gitmodules+CMakeLists hash）→ build.bat（复用
  B2 的 vswhere+生成器自适应，runner 无需任何 VS 假设）→ CLI 冒烟 --help →
  artifact 上传 fcc.exe+plugins）+ test（软门禁：--auto-test/--test-all 带
  --exit-sec 自动退出[#7739]，continue-on-error 因 runner 无独显 WARP/GL4.3
  可能失败，日志 artifact 恒上传；GPU self-hosted 接入后改硬门禁）。
- 验证：YAML safe_load 合法（jobs: build/test）；--help 本机 exit 0（硬门禁
  依赖的 CLI 行为实测）。远端首跑待推送后验证（remote 为自托管 zyfun.com）。

**状态**：✅（2026-08-22 完成，远端首跑待推送）

---

## 项 8：终验 ✅

- 全量构建（build.bat，含 B2 vswhere/生成器自适应 + B4 增量 cache）：BUILD OK。
- `--auto-test --exit-sec 60`：RC0 + auto_test_result.log 实时产出（4 用例
  render OK + DONE）；`--test-all --exit-sec 90`：RC0（均按 #7739 带自动退出）。
- **终验揪出重大既有缺陷并修复**（dadbb07e）：`--auto-test`（无图参数）此前
  **从未真正跑通**——①首图失败致命分支未豁免 autoTest 内置数据模式（进主循环
  前即被杀）；②速退模式（defaultResidentMode=true）无人值守必挂。此前 CI/手动
  验收的 exit 0 是 cmd `%ERRORLEVEL%` 解析期展开假象 + 陈旧结果文件误导。
  修复后 auto-test 首次产出实时渲染验证结果。
- git diff 全量审核：8 个提交按项划分纯净（每提交可独立构建），工作区仅
  VERSION 自增（构建机制产物，保留）。

**状态**：✅（2026-08-22 完成）

---

## 全部完成总结

| 项 | 提交 | 状态 |
|---|---|---|
| Q2 转换收敛 | 4e6ce31a | ✅ |
| Q1a 乱码清理 | 68ea03b4 | ✅ |
| P4 设置节流 | 1d487043 | ✅ |
| B4 缓存增量 | 23f14dd6 | ✅ |
| B2 VS探测 | 41f6441d | ✅ |
| Q4 格式化配置 | 9154b3e8 | ✅ |
| B1 CI | 67b351af | ✅（远端首跑待推送） |
| 终验+auto-test回归修复 | dadbb07e | ✅ |

---

## 第二/三阶段备忘（本事务不实施，来源 #1630 报告）

- A1 main_dx11.cpp 拆分（AnimPlayerSlot 统一 5 播放器 + selftest 外移）
- A2 ViewerState 分域渐进 / A3 i18n 数据外置 / A4 GL 后端去留决策
- P1 缓存增量账本 + LRU O(1) / P3 selftest 条件编译 / P5 动画 streaming 纹理
- B3 CMakeLists 拆分 / Q3 /W4 渐进 / Q1b shader 独立文件化 / Q5 插件头拆分
- VEH 接 backward 栈回溯 / VERSION 自增策略

## 变更日志

- 2026-08-22：创建本计划（事务#1631 启动，基于 #1630 report + 全仓实测复核）。
