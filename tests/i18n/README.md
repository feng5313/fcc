# tests/i18n — i18n 运行期语种注册单元测试（#2400）

独立 main、无 gtest（同 compat/pay/updater 模式）。stub `dbgPrint`/`fpk::*`，
只链 `src/i18n.cpp`；工作产物在 `build_pay_tests\i18n_work\`；不碰真实配置。
测试 exe 置于 `build_pay_tests\` 下以保证 initDefaults 向上探测到仓库根
`res\i18n\`（T0 显式校验该前提）。

## CMake 接入（#3107，CI test job 真实入口）

`CMakeLists.txt` 定义 `fcc_i18n_tests`（`enable_testing()` + `add_test(i18n_parity)`），
随 `build.bat` 一起构建，产物 `build\Release\fcc_i18n_tests.exe`：

```bat
ctest --test-dir build -C Release -R i18n_parity
```

测试 WORKING_DIRECTORY = 仓库根（`res/i18n` 经 cwd 兜底可达，产物相对路径同手工路线）。

## 编译运行（MSVC 环境，仓库根目录）

```bat
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvarsall.bat" x64
mkdir build_pay_tests\i18n 2>nul
cl /nologo /std:c++17 /utf-8 /W3 /EHsc /O2 /MT /D_CRT_SECURE_NO_WARNINGS ^
   /Isrc /I3rd\json\single_include ^
   tests\i18n\i18n_tests.cpp src\i18n.cpp ^
   /Fe:build_pay_tests\i18n_tests.exe /Fo:build_pay_tests\i18n\
build_pay_tests\i18n_tests.exe
```

退出码 0=全过。

## 覆盖

| 组 | 内容 |
|----|------|
| T0 | res/i18n 官方 json 可达（懒加载前提） |
| T3 | **守门**：运行期注册键不被官方 json 懒加载覆盖（先注册后查；恢复 #2233 前语义）；对照非运行期键仍取 json 值 |
| T4 | 非官方语种 addLanguage+setTranslation；不读文件；未知 key 回退原文 |
| T2 | setTranslation 新 code 自动登记可选列表（空 name→UI 显示 code） |
| T5 | loadLanguageFile 任意路径三形态（单语种须 langCode / languages 包装 / dumpAll）+失败路径 |
| T7 | 运行期注册 vs 查询并发冒烟（m_rwMtx，不崩不死锁） |

（#2624: language.json 已废除，原 T6 用例移除 — 自定义语言/译文仅经运行期注册）

## 未覆盖（设计取舍）

lua/插件 ABI/RPC 绑定层由真机 debug-server E2E 覆盖（#2400：注册→列表→任意路径
json→官方重名 key 运行期赢→切换持久化→跨进程重启恢复，全链路实测通过）。
设置面板 radio 渲染为既有代码路径（禁键鼠注入无法点选验证）。
