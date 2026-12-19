# tests/compat — P7 版本兼容单元测试

单测：独立 `main`，不引 gtest，不接入 CMake 主目标（与 tests/pay、tests/updater、
tests/crash 同款方式）。只读 `tests\compat\fixtures\`，工作产物全部位于
`build_pay_tests\compat_work\`（build_* 已 gitignore）；不触碰任何真实配置、
用户数据与网络。

## 编译运行（MSVC 环境，仓库根目录执行）

```bat
rem 需要 MSVC 环境（VS 开发人员命令提示符，或先 call vcvarsall.bat x64）
mkdir build_pay_tests\compat 2>nul
cl /nologo /std:c++17 /utf-8 /W3 /EHsc /O2 /MT /D_CRT_SECURE_NO_WARNINGS ^
   /Isrc /I3rd\json\single_include ^
   tests\compat\compat_tests.cpp src\compat.cpp src\svg_geom.cpp ^
   /Fe:build_pay_tests\compat_tests.exe /Fo:build_pay_tests\compat\

build_pay_tests\compat_tests.exe
```

退出码 0=全过，1=有失败；末行打印 `compat tests: N passed, M failed`。

## fixtures（提交入库，历史版本样例）

| 文件 | 内容 |
|------|------|
| `fcc_json_v0.json` | 无 `config_version` 的完整旧版 fcc.json（display/zoom/airwave 局部 version:3/sway 局部 version:3 + 未知自定义键 `user_future_thing`） |
| `fcc_json_v1.json` | 带 `config_version=1` + `update` 节的参照形态（与 v0 迁移结果逐字节一致，交叉校验） |
| `meta_v0.json` | 无 `meta_version` 的旧版 .fcc.json（ts/rotation/curves/physics/settings/particles + 未知键） |
| `meta_v1.json` | 带 `meta_version=1`（含 vr_stereo_mode/airwave/music_cover_label 等后加键的全集） |
| `fcp_v0.fcc` | 最小 FCP STORED ZIP：mimetype + stack.xml（**无** fcc_version 属性=历史文件）+ metadata.json（无版本字段） |
| `fcp_v1.fcc` | stack.xml `fcc_version="1"` + metadata.json `meta_version/format_version=1` |
| `fcp_future.fcc` | stack.xml `fcc_version="99"`（未知更高版本 → 只读保护演练） |

FCP fixture 由 `temp/gen_compat_fixtures.py` 生成（python zipfile ZIP_STORED，
mimetype 恒首位；脚本在 temp/ 不入库，可随时重跑重建）。

## 覆盖矩阵（206 断言）

| 组 | 内容 |
|----|------|
| config chain | v0→v1 update 默认值→v2（#3550）auto_enabled false→true 迁移矩阵（true 不动/非布尔不动/update 非对象不动/remind 不受影响/幂等）并落章 2；未知键 `user_future_thing` 全程保留；airwave/sway 局部 version 不触碰；display 既有节不动；幂等（跑两遍 dump 一致）；v0 迁移结果==v1 fixture（两者均迁至 v2）；损坏版本号（-5/字符串/浮点）容错按 v0 修复；用户自定义 update 子键只补缺不覆盖（auto_enabled 为 v2 迁移例外）；update 非对象不删不覆盖；**注入失败步骤→-3+json 原样**；fromVer 负数→-1；链断裂→-2；未来版本(9)原样返回不降级；注册表完整性（单调/首 from=0/尾 to=kConfigVersion） |
| image meta | v0 推断=0→迁移落章 meta_version=1（未知键/curves 保留+幂等）；v1 推断=1 不变；损坏 meta_version（字符串/负数）容错；空对象合法落章；非对象原样返回 0；meta 链完整性（单步 0→1） |
| fcp version | stack.xml 解析：缺失=v1/正常=1/更高=99/垃圾"abc"=v1/负数=v1/子串边界(`xffcc_version`)不命中/无根元素=v1；fcpReadOnly(0/1=false,2/99=true)；metadata.json format_version 落章（未知键保留/重复落章稳定/损坏/空/非对象透传 false）；真实 fixture ZIP 最小读取器逐条目断言（mimetype 首位+版本+未知键） |
| lua api decl | 无声明 has=false；代码行之后的声明不生效；`>=1`/`>=2`；区间 `>=1 <=3`；只有 `<=2`；多行头部注释区+空行容忍；损坏声明（`>=abc`）malformed 放行；宿主版本判定矩阵（过旧跳过/命中/过新跳过/未声明恒满足）；版本常量契约 |
| state | lastConfigVersion 随 migrateConfigJson 更新（Env compat.configVersion 数据源） |
| fcp str codecs (#2859) | A2 样式token：encode/decode roundtrip 全字段无损；**转义安全契约（token 无逗号无分号→旧版曲线解析器静默跳过）**；解码失败矩阵（空/单S/非S前缀；垃圾体=宽松解析默认值口径）；parseFccCurvesAttr+token 锚点口径与无 token 出口逐点一致（旧版读者行为零变化）；token 按曲线捕获对齐；**无效曲线丢弃时 token 同步丢弃**；formatFccVStyle/parseFccVStyleAttr 位置配对/缺项默认/空串；kFcpManifestVersion 契约 |
| image_meta::migrateJsonString (#2859) | P7 读收口：v0→落章 dump（未知键保留）；v1 原样字节一致（未变零序列化）；空串/`{}`空壳短路/损坏/非对象/未来版本(meta_version=9) 原样返回 |

注：`parseFccCurvesAttr`/`parseFccVStyleAttr`/`formatFccVStyle`/A2 token 编解码/
`image_meta::migrateJsonString` 的**实现自 fcp_format.cpp / image_meta.cpp 迁至
compat.cpp**（#2859 P5：纯字符串零重依赖，本测试直接链接；image_meta.cpp 被编入
mpv 插件须保持零 nlohmann 依赖——迁移逻辑集中 compat.cpp 依赖隔离，lua/mpv 插
件链接安全）。fcp_format.h 经 `fcp_str.h` 重导出，既有消费者零改动。

## 未覆盖（设计取舍，说明）

- `parseFcp/loadFcp`/编辑器全量加载（依赖 avif/webp 解码器与 ImGui，属集成层）—
  真实 FanSeeSee.exe 冒烟（`--exit-sec 5`）+ debug-server 覆盖；只读保护写路径守卫
  （writeFcpMetadata/editorSave*）为单点 `if (compat::fcpReadOnly(...))` 调用
  本测试覆盖的纯函数。
- lua_plugin 宿主跳过行为（加载循环 UI 集成）— 交付形态编译，日志断言由
  构建后人工/debug-server 抽查。
