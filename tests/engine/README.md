# tests/engine — 引擎核心单元测试 (refine-plan P0)

独立 `main`，不引 gtest（与 tests/compat 同款模式）；#3107 起接入 CMake 测试目标。
只测 L2/L3 纯核心（object/class_db/node/world_tree），零 ImGui/主程序依赖；
不触碰真实配置/用户数据。engine_rpc 集成层(依赖 main_dispatch/env/plugin_host)
不进单测，其验收走 debug-server 会话冒烟（P0-12）。
## CMake 接入（#3107，CI test job 真实入口）

`CMakeLists.txt` 定义 `fcc_engine_tests`（`enable_testing()` + `add_test(engine_core)`），
只链 `src/engine/{object,class_db,node,world_tree}.cpp`，随 `build.bat` 构建：

```bat
ctest --test-dir build -C Release -R engine_core
```


## 编译运行（MSVC 环境，仓库根目录执行）

```bat
mkdir build_pay_tests\engine 2>nul
cl /nologo /std:c++17 /utf-8 /W3 /EHsc /O2 /MT /D_CRT_SECURE_NO_WARNINGS ^
   /Isrc /Isrc\engine /I3rd\json\single_include ^
   tests\engine\engine_tests.cpp src\engine\object.cpp src\engine\class_db.cpp ^
   src\engine\node.cpp src\engine\world_tree.cpp ^
   /Fe:build_pay_tests\engine\engine_tests.exe /Fo:build_pay_tests\engine\

build_pay_tests\engine\engine_tests.exe
```

退出码 0=全过，1=有失败；末行打印 `engine tests: N passed, M failed`。

## 覆盖矩阵

| 组 | 内容 |
|----|------|
| object | id 唯一递增/className/defProperty+get/set/clamp(越界/整数保型)/readOnly 拒绝/未知 key 拒绝/changed 信号(key/value/old)/listProps 字典序 |
| signal | defSignal 声明/connect/emit 参数/disconnect 后不再触发/未声明信号 emit 无效/connect 未声明拒绝/emit 重入深度限 8 断言丢弃/观察者先于 slots/回调内 disconnect 自身安全(快照) |
| classdb | registerBuiltins Node 注册/isA 继承链/create+initProps 注入/未知类 nullptr/同名重复注册拒绝/工厂空指针拒绝 |
| node | addChild 父子链/parent/children 只读视图/同名兄弟拒绝/循环引用拒绝(name 含 '.' '/' 拒绝)/find 相对路径/绝对路径 /world/.. 上溯/reparent 挂载协议/destroy 后序 onDestroy/onInit 首次挂入触发一次/markDirty 祖先链传播/clearDirty |
| worldtree | 单根 /world/stepFrame 驱动 onTick 顺序(父先子后)/遍历期内 addChild 转 deferred(边界应用后生效)/遍历期 destroy deferred/deferred 排空(nodeCount 稳定)/dumpJson 结构/节点 id 寻址 nodeById |
| rpc(op级, 纯逻辑) | dispatchMain 经 json 校验(非法 json args)/unknown op 报错——仅走 worldTree 公开 API 的分支(不经 mainThreadSync 的集成部分) |

## 设计说明

- emit 深度限 8 的断言路径: 生产构建 assert 编译为 nop( NDEBUG ), 单测以
  Release /O2 构建 → 环路只被"丢弃"兜底, 用例断言"环路不炸+计数正确"。
- deferred 协议用例复刻 §3.2 契约: onTick 内 addChild 不立即生效,
  stepFrame 返回后 children 生效(对标 Godot queue_free 语义)。
