# tests/selfinst — 安装器编译段进度驱动单测 (#2539)

单测：独立 `main`，不引 gtest，不接入 CMake 主目标（与 tests/updater 同款方式）。
纯头文件逻辑（`src/gen_seg_drive.h` 无平台依赖），直接包含验证，无需链接库。

## 编译运行（MSVC 环境，仓库根目录执行）

```bat
rem 需要 MSVC 环境（VS 开发人员命令提示符，或先 call vcvarsall.bat x64）
mkdir build_pay_tests 2>nul
cl /nologo /std:c++17 /utf-8 /W3 /EHsc /O2 /MT /D_CRT_SECURE_NO_WARNINGS ^
   /Isrc tests\selfinst\gen_seg_drive_tests.cpp ^
   /Fe:build_pay_tests\gen_seg_drive_tests.exe /Fo:build_pay_tests\selfinst\ ^

build_pay_tests\gen_seg_drive_tests.exe
```

退出码 0=全过，1=有失败；末行打印 `gen_seg_drive tests: N passed, M failed`。

## 覆盖矩阵

| 组 | 内容 |
|----|------|
| 冷装估计模式 | 首条编译中零观测兜底 f=(n+s)/m 渐近爬升(15s 下限预估)；每条完成单调推进；n=m→f=1；编译中条内渐近 s=1-e^(-el/pr) 不超上界 |
| 预算模式 | f=done/budget 按耗时占比（非计数线性，大文件早期大幅推进）；超预算贴段末；编译中渐近推进超预估不贴死；完成回落被单调锁存吸收 |
| 缓存型免疫 | HIT 秒级流失真数据下估计模式照常逐条推进收敛 |
| 混合参考 | 实测均值抬高估计（pr=max(obsMax, avgRef·1.25, 15s)） |
| 计数通道 | calibrate 独占 n（成对行不重复计数/乱序补/只增） |
| 段边界 | 转出清理/再入重置/absFracAt 映射/genCompileSegRange 表（撕裂残名不误匹配） |
| 场景回放 | 53条(前50小+末3大)：小文件期单调；大文件编译中贴高位渐近+锁存不回退；最终收敛 1.0 |

## 未覆盖（设计取舍，说明）

- `runFccExeLogged` 日志行解析与事件接线（CreateProcess/文件轮询，属集成层）—
  由安装器实际安装 + dbgPrint 的 `seg+1` 观测日志验证。
- `GenFracWarp` 构造放宽/stageBudgetMs 形态把关 — 编译验证 + 安装实测覆盖。
