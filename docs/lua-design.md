# fcc Lua 脚本绑定控制设计 — 天空天气 / 海洋 / 粒子 / fcc 文件动画

> 事务 #3297 设计文档（风主消息 #16202）。基线：HEAD `8ab6cec75`（2026-12-11，主工作区）。
> 性质：**设计规格，未实施**。所有「现状」条目均锚定真实符号；所有「新增」条目为待实施设计。
> 配套阅读：`docs/lua-api.md`（API 版本与废弃管理）、`docs/dev-begin.md`（构建与铁律）、
> `AGENTS.md`（开发规范）、`docs/refine3.md`（在途优化计划，实施时避让其热区）。

---

## 1. 背景与目标

### 1.1 需求原文

> 设计 天空天气、海洋特效、粒子系统、fcc文件动画 lua 脚本绑定控制 功能，含UI、入口、
> 自动清理，交互，事件系统、属性系统、buff系统、线程协程透明、热重载。

### 1.2 目标

让纯 Lua 脚本（无需编译）能够**完整驱动**四类视觉系统：

| 域 | 对应核心 | 脚本可做的事 |
|---|---|---|
| 天空天气 | `weather::Params/State` + `dx11sky` | 拨时间/云/雾/降水/闪电；接管为实时天气；云轨迹注入 |
| 海洋特效 | `dx11_ocean/_fft/_grid` + `dx11_ripples` | 波场参数、水体光学、相机、交互波 |
| 粒子系统 | `src/particle/*`（16 内置 + 动态类型） | 注册类型/变体、发射器、批量出生/击杀/变换、自注册 GPU 管线 |
| fcc 文件动画 | `FcpAnimPlayer` + `svganim::Track` | 播放控制、帧事件、轨道求值、帧级元数据（音频/歌词） |

以及七项横切能力：**属性系统**（带元数据的对象属性）、**buff 系统**（限时修饰符栈）、
**事件系统**（域事件推送）、**UI**（数据驱动面板 + 即时 UI）、**入口**（多通道加载）、
**自动清理**（注册源跟踪卸载）、**线程协程透明**（脚本只见顺序逻辑）、**热重载**（编辑即生效）。

### 1.3 非目标

- 不重写渲染核心（dx11_sky/ocean/particle 渲染路径零改动，只加参数/事件出口）。
- 不改捐赠模块（`src/pay/`、`tools/paycrypt`，密封保护，不得篡改/绕过）。
- 不引入第二种脚本语言；继续 LuaJIT 2.1。
- 不做脚本市场/签名分发（复用现有 `market` 域与扩展包机制）。
- 不承诺跨进程编排（单实例内完成；进程间走既有 debug-server HTTP）。

### 1.4 设计原则

1. **三通道同源**：Lua 胶水 → `fcc.rpc` 域 → 与 debug-server `/rpc/<domain>/<op>`、
   插件 ABI 完全同一份实现（先例：i18n v3 三通道、audio 域）。禁止出现 Lua 专享旁路。
2. **糖衣不换芯**：对象式 API（`fcc.weather.timeOfDay = 9`）只是 Env/RPC 的语法糖，
   面板滑条、`.fcc.json` 持久化、预设系统照常生效——脚本与用户手动操作可互换。
3. **宿主最小侵入**：宿主核心只新增「buff 引擎、属性元数据、事件推送、热重载通知」
   四个正交通道；四域读写全部复用现有 Env setter 与 RPC op。
4. **失败即回滚**：热重载、buff 到期、脚本卸载的每条路径都要能恢复用户手设基线
   （weather.lua 快照/恢复模式泛化）。
5. **性能零预算突破**：事件帧末合并、订阅位图快速判定、worker 串行不新增锁；
   热路径（渲染帧内）禁止 Lua 调用（现状铁律维持）。

---

## 2. 设计基线：现状盘点

### 2.1 Lua 宿主运行时（现状）

| 项 | 事实 | 锚点 |
|---|---|---|
| 解释器 | LuaJIT 2.1 静态链接进插件 DLL | `src/plugins/lua_plugin.cpp`（lua51.lib） |
| 线程模型 | **worker 线程独占 Lua state**；主线程 `fcc_lua_exec` 入队，worker 持 `g_luaRenderMutex` 执行；渲染线程 UI 回调用 `try_lock_for(12ms)` 限时获取防互等死锁 | lua_plugin.cpp:88~135 |
| 宿主桥 | `FccHostApi` C 回调表 v48（尾部追加演进，190+ 指针）：config/viewer/texture/video/physics/ui/input/keybind/file/clipboard… | `src/plugins/fcc_plugin_api.h` |
| 模块 | `fcc.*` 全局表（180+ 函数）+ `fcc.events` 子表 + `pay`/`node` 子表 | lua_plugin.cpp:4430 `fcc_funcs` |
| 版本门 | 脚本头部 `-- fcc-api: >=2 <=3` 声明，宿主 `kLuaApiVersion=3` 校验，不满足跳过加载 | `src/compat.h` + docs/lua-api.md §1 |
| 协程 | `fcc.async(fn)`：纯 Lua `coroutine.yield` + C 侧 `__fcc_http_dispatch` 泵（HTTP/dir 结果回流 worker），免疫 C-yield 边界陷阱 | lua_plugin.cpp:521~640 |
| 异步线程 | HTTP worker 独立线程（50ms 轮询 job 队列）；结果进 worker 分发 | lua_plugin.cpp:582 |
| 扩展 RPC | `fcc.rpc_register(domain, handler)` 注册 Lua 域 → 宿主 `rpc_register_domains`（v37 桥，HTTP 线程调用排队 worker 串行，worker 内递归直调零死锁） | lua_plugin.cpp:4164~4283 |
| 命令行入口 | `fcc.register_run(name, fn)` + `--run <name>` | lua_plugin.cpp:4207 胶水 |

### 2.2 脚本入口矩阵（现状）

| 入口 | 触发时机 | 说明 |
|---|---|---|
| `<exe>/lua/*.lua` | 启动 worker 起点自动加载 | 生产脚本（weather.lua / explorer.lua） |
| `<exe>/scripts.txt` | 同上逐行列表 | 兼容旧机制 |
| 扩展包 `extensions/<pkg>/*.lua` | 扩展安装后自动加载 | 市场安装/本地目录（`market` 域 add_local） |
| fcp 内嵌 `startup.lua` | 打开该文档进编辑器时执行（`FcpMetadataItem::isStartupScript`） | 文档级脚本 |
| `--run <name>` | 命令行 | `fcc.register_run` 注册名 |
| debug-server `/lua` | HTTP POST Lua 代码 | 运行期注入（`fcc_lua_exec` 排队 worker） |
| RPC `plugin.call` → lua_bridge | 任意宿主侧调用 | 插件枚举与定向分发 |
| 键绑/菜单回调 | 用户交互 | `keybind_register_action` / `ui_register_menu` |

**现状缺口**：无「面板按钮 → 脚本」入口声明；无「打开图片/切图条件触发」入口声明（on_image_loaded 回调有，但无声明式路由）。

### 2.3 四域绑定现状与缺口矩阵

| 能力 | weather（天空天气） | ocean（海洋） | particles（粒子） | anim（fcp 动画） |
|---|---|---|---|---|
| 参数读 | ✅ Env `weather.*` 全字段 | ✅ 同左（波/水色/相机在 weather.Params） | ✅ particle 域 `info`/emitters 状态 | ❌ **零绑定**（FcpAnimPlayer 无 RPC 面） |
| 参数写 | ✅ Env setter（含 `setPrecipKind`/`setTimeOfDay`/`setCloudCoverageRatio` 唯一写入口） | ✅ 同左 | ✅ emitters.update / set_params | ❌ |
| 对象注册 | ✅ 实时天气（weather.lua 接管模式） | — | ✅ register_type/variant + 持久槽段 | — |
| 批量操作 | ⚠️ 云轨迹 trailSplatInject（sky RPC） | ✅ ripples 注入（声浪/雨） | ✅ spawn_batch / kill_tagged / move_tagged（tag 位掩码） | — |
| 播放控制 | ✅ autoCycle/cycleSpeed | — | — | ❌（C++ 面板独占：paused/speed/loop/seek/step） |
| 帧事件 | ❌ | ❌ | ⚠️ EV_PARTICLE（状态变化） | ❌（帧音频/歌词只有 C++ 消费链） |
| UI | ✅ weather_panel + ui.skySection/waterSection + live.* 双向 | ✅ 同左 | ✅ TypePanelParam 数据驱动滑条 | ✅ 视频面板接管（C++） |
| 脚本 UI | ✅ ui_begin/ui_end 即时 UI + 菜单 + toast | 同 | 同 | 同 |
| 自动清理 | ⚠️ callbacks_drop（事件/回调）；接管恢复 | — | ✅ kill_types_by_src + typesBySrcPrefix | ⚠️ startup.lua 无重载/清理协议 |
| 热重载 | ❌ Lua 重启生效 | ❌ | ❌（xgl 管线注册无重载语义） | ❌ |
| buff | ❌ | ❌ | ❌ | ❌ |
| GPU 管线 | — | — | ✅ xgl 域 LuaPipelineSet（vs/fs/cs + SSBO + 反射 cbuffer） | — |

**结论**：粒子域绑定最深（RPC+注册+管线+UI+清理全套），天气/海洋次之（Env 通道成熟但
无对象化/无事件/无 buff），**fcp 文件动画域完全空白**。横切系统（属性元数据、域事件、
buff、热重载）四域均缺。

### 2.4 可复用的既有先例

| 先例 | 复用到 |
|---|---|
| weather.lua：快照→接管→恢复 + `weather.live.apply` 落盘抑制 + timer 节拍 + 协程异步 | buff 引擎的基线快照/恢复；实时天气即「永久 buff」的退化形态 |
| `TypePanelParam`（粒子类型自描述滑条：param/label/min/max/fmt/tip/defV） | 四域统一数据驱动面板声明 |
| `typesBySrcPrefix` + `callbacks_drop(src)`（#2059 扩展卸载清场） | 统一注册源清理矩阵 |
| `LuaPipelineSet::queueUpload`（worker 产生 / owner 帧首 drain，同 name 覆盖合并） | 事件帧末合并、buff 状态泵 |
| `Env::unregisterPrefix`（node 域生命周期） | 脚本命名空间注销 |
| `sky 域 cloud_trail_path`（debug-server 笔迹注入，不动真实键鼠） | 交互回放/自动化测试 |
| `weather::clampWaveCoupling`（波陡物理约束写入口联动） | 属性校验器的「联动约束」实现点 |

---

## 3. 总体架构

### 3.1 分层图

```
┌─ 脚本层 ────────────────────────────────────────────────────────────┐
│  lua/weather.lua   扩展包 *.lua   fcp 内嵌 startup.lua   /lua 注入  │
└──────────────┬──────────────────────────────────────────────────────┘
               │  fcc.weather / fcc.ocean / fcc.particles / fcc.anim
               │  fcc.buffs / fcc.events / fcc.ui / fcc.async
┌─ 糖衣层（Lua，宿主内置脚本 lua/_std/domains.lua，随插件加载）─────────┐
│  对象表 = __index 元表 → fcc.env_get/env_set / fcc.rpc(domain,op)    │
│  语法糖：属性赋值、链式查询、批量 set、buff 便捷函数                  │
└──────────────┬──────────────────────────────────────────────────────┘
               │  既有通道（零新 ABI 优先）
┌─ 绑定桥（现状，不动）────────────────────────────────────────────────┐
│  FccHostApi: env_get/env_set (v30) · rpc 分发 (fcc_rpc.cpp)         │
│  push_event (v49 新增，唯一 ABI 扩展) · callbacks_drop               │
└──────────────┬──────────────────────────────────────────────────────┘
               │
┌─ 宿主域实现（主程序侧）──────────────────────────────────────────────┐
│  Env 注册表（weather.* 已全量）   RPC 域: particle/xgl/ocean/sky/... │
│  [新增] src/lua_prop_meta.*  属性元数据+校验+帧末变更事件            │
│  [新增] src/lua_buff.*        buff 引擎(主循环 tick)                │
│  [新增] src/lua_event_bridge.* 宿主→worker 事件推送                 │
│  [新增] src/lua_hotreload.*   Lua 脚本热重载(状态迁移协议)           │
└──────────────┬──────────────────────────────────────────────────────┘
               │
┌─ 渲染/系统核心（零改动）─────────────────────────────────────────────┐
│  dx11_sky · dx11_ocean/_fft/_grid · dx11_ripples · particle/*        │
│  FcpAnimPlayer · svganim · weather::frameUpdate/syncWeatherParticles │
└─────────────────────────────────────────────────────────────────────┘
```

### 3.2 三通道同源对照

| 通道 | 入口 | 同一实现 |
|---|---|---|
| Lua | `fcc.weather.set(...)` → `fcc.rpc("weather", "set", {...})` | 宿主 RPC 域函数 |
| HTTP | `POST /rpc/weather/set` | 同上（debug_server 连接线程） |
| 插件 | `FccHostApi` → RPC dispatch | 同上 |

新增能力全部以「新 RPC 域 + 新 Env 命名空间」落地（`buff` 域、`prop` 域、`luareload` 域），
天然三通道。**v49 唯一 ABI 新增**：`void (*push_event)(const char* name, const char* jsonPayload)`
（宿主域实现 → lua 插件事件队列，见 §7.3）。

### 3.3 部署拓扑（新代码落点）

| 组件 | 位置 | 理由 |
|---|---|---|
| 属性元数据/校验/变更收集 | 主程序 `src/env_meta.cpp/h`（Env 尾部扩展，不新建巨型文件） | 与 Env 注册表同源同锁 |
| buff 引擎 | 主程序 `src/buff_engine.cpp/h`（独立小文件，主循环 tick 驱动） | 数值求值必须主帧序确定性 |
| 事件推送桥 | 主程序侧收集（各域帧末）→ `push_event` ABI → 插件 `BusEvent` 队列 | 复用 evPush 队列（上限 4096 防堆积） |
| Lua 热重载 | 主程序 `src/lua_hotreload.cpp/h`（挂 `hot_reload.cpp` watchLoop 同址改造） | 与 Shader 热重载共用 ReadDirectoryChangesW 基础设施 |
| Lua 糖衣/域对象 | 宿主内置脚本 `lua/_std/domains.lua`（P7 版本声明 `>=4`） | 无需编译、随安装包分发、可被用户覆盖 |
| 动画 RPC 域 `anim` | 主程序 `src/anim_rpc.cpp`（新）→ `FcpAnimPlayer`/`svganim` | 零绑定域补齐 |

> 巨型函数禁令（#3114）：所有新增实现按域拆独立小函数/分发表，禁止挂到
> `mainImpl`/`renderFrame` 等现有巨型函数尾部；主循环接线仅一处单行调用
> （`buffEngineTick(dt)` / `luaEventPump()`，落 `renderer.cpp` 帧序列既有 slot）。

### 3.4 版本与兼容

- 本设计全部新增 API 归入 **`kLuaApiVersion = 4`**（`src/compat.h` 递增 +
  `tests/compat/compat_tests.cpp` T28 断言 + `docs/lua-api.md` §3 登记）。
- 存量脚本（`-- fcc-api: >=1` 无上限声明者）不受影响；声明 `<=3` 的脚本按既有规则跳过。
- 无 API 废弃，shim 表本版为空。

---

## 4. 属性系统（PropertyHub）

### 4.1 目标

现状 Env 只有 `name → {type, readOnly, desc}`，缺：**值域校验、默认值、分组、变更通知、
快照/恢复、运行态写入（持久化抑制）**。属性系统 = Env 的元数据扩展层，不新建平行注册表。

### 4.2 Env 扩展设计

```cpp
// env.h 追加（Field 结构尾部扩展，注册 API 重载）
struct Field {
    ...
    nlohmann::json meta;   // [新增] 属性元数据(见 §4.3); null=未声明(存量字段)
};
void registerField(name, type, readOnly, get, set,
                   const std::string& desc,
                   const nlohmann::json& meta);          // [新增] 重载
// RPC/Env 域新增 op:
//   meta  {name}        → 元数据 json(含所有已声明字段)
//   meta_list {prefix}  → [{name, meta}] 批量(面板声明生成用)
```

`set` 路径在校验失败时返回 false 并给出 `error`（调用方可见：RPC 返回
`{"error":"prop 'weather.waveHeight' 12.5 out of range [0,10]"}`）。
校验规则在 setter 内联（如 `weather::clampWaveCoupling` 在 waveLength 写入时联动），
Env 层只做通用 clamp/enum 检查，域语义约束留在域 setter（单一职责）。

### 4.3 属性元数据 schema

```json
{
  "min": 0.0, "max": 10.0,        // 数值域(clamp; 越界报错不静默)
  "step": 0.01,                    // 面板滑条步进
  "def": 0.16,                     // 默认值(restore_defaults 用)
  "group": "waves",                // 分组键(面板分区/快照过滤)
  "label": "波高",                  // i18n key(面板显示)
  "enum": ["off","rain","snow","hail"],  // 枚举值(字符串糖衣映射)
  "persist": "image",              // image=per-image .fcc.json | global=fcc.json | none=运行态
  "readonly": false,
  "units": "m"                     // 单位提示(仅 UI)
}
```

> `persist` 是**声明性标注**（供面板/快照/诊断读取语义），实际持久化路径仍由既有
> `weather::autoSaveIfChanged` / `settingsTick` 机制执行——Env 不新增写盘通道。

### 4.4 变更通知（env.change 事件）

- Env setter 成功后置 dirty 名入帧末收集集（`std::set` + mutex，写者任意线程）。
- 主循环帧末（`luaEventPump`）：对收集集按「同帧同名合并、只发最终值」生成事件
  `env.change`，payload `{name, value}`，经 push_event 桥进 worker 队列。
- 订阅侧：`fcc.events.on("env.change", fn, {filter="weather.*"})`——
  filter 前缀在**入队前**由宿主事件桥判断（worker 订阅表原子镜像机制扩展），
  无订阅者的事件零成本（不序列化）。
- 防风暴：滑条拖动每帧写 N 个字段 → 合并为一条 `env.change` 事件
  payload `{changes:{name:value,...}}`（帧内全量合并）；订阅者按 key 拆。

### 4.5 快照与恢复（泛化 weather.lua 模式）

```
RPC prop.snapshot {prefix, groups?}  → {token, values:{...}}   // 注册表 typed 全量读
RPC prop.restore {token, values?}    → bool                     // 逐键回写(经校验)
RPC prop.restore_defaults {prefix}   → bool                     // meta.def 回写
```

- token 为递增序号（诊断/对账用），values 持久在脚本侧（Lua 表）。
- 图片切换不自动恢复（per-image 语义由 `weather::loadForImage` 管辖）；
  脚本可订阅 `image.loaded` 事件自行决定（weather.lua 现行为）。

### 4.6 运行态写入与持久化抑制

weather.lua 现用 `weather.live.apply` 标志抑制 per-image 落盘。泛化为计数抑制：

```
RPC prop.hold {prefix, on:true}   → 抑制该前缀落盘(引用计数, buff/live 共用)
                                   关闭/计数归零 → 解除(下一 autoSaveIfChanged 正常写)
```

- `weather::autoSaveIfChanged` 入口检查 `propHoldCount("weather.") > 0` 则跳过本帧比较
  （零改动其内部逻辑，只加一个早退条件）。
- buff 引擎 apply 期间自动 `hold`，全部到期/移除后解除——**buff 期间用户磁盘基线不动**。

### 4.7 四域属性注册清单（节选，实施时全量登记）

| 前缀 | 数量级 | 特殊写入口（保持唯一性） |
|---|---|---|
| `weather.` | ~60 | `setTimeOfDay`（基线+运行钟同步）、`setPrecipKind`（云联动）、`setCloudCoverage(Ratio)`（成对映射）、`clampWaveCoupling`（波陡联动） |
| `ocean.` | — | 复用 `weather.wave*/water*/cam*`（**别名桥**：`ocean.waveHeight` → `weather.waveHeight`，meta.group 标注 ocean 域；不复制字段，防双源） |
| `particle.` | ~20 全局 + 每类型动态 | emitters 参数走 particle 域 op（对象句柄式，不经 Env）；Env 只放全局开关/诊断 |
| `anim.` | ~15（当前文档） | 播放态写经 anim 域 op（见 §6.5）；Env 放只读快照 `anim.position/frame/duration` |
| `buff.` | 只读诊断 | buff 引擎发布（见 §5.4） |

> 别名桥实现：`Env::registerField("ocean.waveHeight", ...)` 注册时 getter/setter 直接
> 指向 weather 实现（注册表两条目共享同一 lambda 捕获）——debug-server /env 可见两键，
> 写任一键另一键读出一致（同一次 Params 写入）。`meta.alias_of="weather.waveHeight"` 标注。

---

## 5. buff 系统

### 5.1 概念模型

**Buff = 限时（或手动）生效的属性修饰符集合**，作用于任一属性前缀/对象。语义类比游戏
buff：施加 → 修改属性 → 到期自动恢复基线。它是「接管模式」的标准化形态
（weather.lua 实时天气 = duration=∞、props=映射结果的退化 buff）。

```lua
fcc.buffs.apply{
    id       = "storm_surge",        -- 唯一键; 同 id 重复 apply = refresh(重置时长)
    target   = "weather",            -- 目标: "weather"|"ocean"|"particle:<type>"|
                                     --       "emitter:<id>"|"anim"|"env:<prefix>"
    props    = {                     -- 属性修饰集(键=属性名, 值=修饰描述)
        cloudCoverageRatio = {mode="override", value=0.9},
        precipIntensity    = {mode="add",      value=0.3},
        lightning          = {mode="mul",      value=1.5},
    },
    duration = 30.0,                 -- 秒; nil=永久(手动 dismiss)
    priority = 10,                   -- 同属性冲突仲裁(§5.2)
    tags     = {"wx.live"},          -- 分组标签(批量 dismiss)
    label    = "暴风雨",              -- UI 显示名(i18n key)
    on_expire = function(b) ... end, -- 到期回调(worker; pcall 装甲, 预算见 §5.5)
}
```

### 5.2 修饰模式与复合求值管线

每属性独立复合，顺序固定（确定性）：

1. **base**：当前基线值（用户手设/快照值；buff 引擎在 apply 时记录）。
2. **add/mul 层**：按 priority 降序应用全部激活 buff 的 `add`/`mul`（同优先级按 apply 序）。
3. **override 层**：priority 最高者的 `override` 值直接生效（同优先级后 apply 者胜）。
4. **clamp**：经属性元数据域钳制（§4.2）。

```
final = clamp( override(highest) | add/mul(base, ordered) )
```

- **重算时机**：任一 buff 状态变化（apply/refresh/expire）或 base 变化（用户直写）→
  dirty 标记 → 下一 tick 重算该属性 → 写入目标。
- **base 直写检测**：用户/脚本直接 `env_set`（非经 buff）→ 引擎视为新基线，重复合
  （实现：Env setter 回调通知引擎「base dirty」，与 §4.4 变更收集同点）。
- **多 buff 同属性**：add/mul 线性叠加、override 仲裁——不做百分比/曲线复合（保持可预测）。

### 5.3 生命周期与事件

```
apply → [active: tick 驱动] → expire(自动恢复) | dismiss(手动) | clear(按 tag/目标批量)
refresh = 重置 duration + 重算
stack   = 同 id refresh（默认）; stack="new" 允许同 id 多实例(带序号后缀)
```

事件（全部经 §7.3 桥推送，worker 分发）：

| 事件 | payload |
|---|---|
| `buff.apply` | `{id, target, label, duration}` |
| `buff.refresh` | `{id}` |
| `buff.expire` | `{id, target}`（回调在 worker 执行，pcall 装甲） |
| `buff.dismiss` | `{id, reason}`（reason: manual/tag/target_clear） |

### 5.4 宿主侧引擎（src/buff_engine.cpp/h）

- **主循环 tick 驱动**（与 `weather::frameUpdate` 同帧序，renderer.cpp 单行接线）：
  到期判定 → 恢复 → dirty 属性重算 → `prop.hold` 计数维护。
- **数值求值全 C++**（Lua 只在 on_expire/apply 回调参与）——worker 卡死时 buff
  仍正确过期恢复（崩溃隔离）。
- **Env 只读诊断**：`buff.list`（[{id,target,priority,remainSec}]）、`buff.stats`
  （active/expired_total/last_recalc_ms）；RPC `buff` 域 op：
  `apply/refresh/dismiss/clear/list/stats/hold_count`。
- **目标写入**：经既有 setter 通道（Env set / particle RPC），不直写渲染结构。

### 5.5 沙盒与预算

| 限制 | 值 | 超限行为 |
|---|---|---|
| 同时激活 buff 数 | ≤64 | apply 返回 `{error}` |
| 单 buff props 数 | ≤32 | 同上 |
| on_expire/apply 回调时长 | worker 串行自然限（无显式超时） | pcall 装甲 + LOGW |
| tick 重算成本 | O(active×props)，µs 级 | — |

### 5.6 典型场景

```lua
-- 暴风雨: 30秒云量拉满+闪电, 到期自动恢复用户基线
fcc.buffs.apply{ id="storm", target="weather", duration=30,
    props={ cloudCoverageRatio={mode="override",value=0.95},
            precipKind={mode="override",value=1}, lightning={mode="override",value=0.8} } }

-- 粒子增益: 纸片类型发射率×2, 10秒
fcc.buffs.apply{ id="paper_boost", target="particle:3", duration=10,
    props={ emitRate={mode="mul", value=2.0} } }

-- 动画加速 buff(见 §6.5): fcp 动画倍速×2
fcc.buffs.apply{ id="fast", target="anim", duration=5,
    props={ speed={mode="mul", value=2.0} } }
```

---

## 6. 四域对象 API

### 6.1 API 风格约定

- **对象表**：`fcc.weather` / `fcc.ocean` / `fcc.particles` / `fcc.anim`（宿主内置糖衣
  `lua/_std/domains.lua` 提供，P7 声明 `>=4`）。
- **属性访问**：读 = Env get；写 = Env set（经校验）；批量 = `set({...})`。
- **错误约定**：返回 `{error="..."}`（不抛异常，脚本可 `if r.error then`）。
- **只读 state**：派生状态（太阳方向/帧位置等）走 RPC info 快照，不缓存。
- **句柄**：发射器/动画用整数 id（宿主侧注册表持有），脚本侧不透明化。

### 6.2 fcc.weather（天空天气）

```lua
-- 属性(糖衣, 底层 Env weather.*)
fcc.weather.timeOfDay = 9            -- 经 setTimeOfDay(基线+运行钟同步)
fcc.weather.cloudCoverageRatio = 0.5 -- 经 setCloudCoverageRatio(成对映射)
local t = fcc.weather.timeOfDay

-- 动作
fcc.weather.set_time(9, {cycle=true})      -- setTimeOfDay + autoCycle
fcc.weather.set_precip("rain", 0.6)        -- setPrecipKind(云联动) + precipIntensity
fcc.weather.apply_preset("sky", "stormy")  -- 预设系统(skyPresets/oceanPresets)
fcc.weather.snapshot() / fcc.weather.restore(token)   -- §4.5

-- 交互注入(现状 sky RPC 糖衣)
fcc.weather.trail_splat(x, z, radiusM, strength)   -- dx11sky::trailSplatInject
fcc.weather.trail_path(u, v, frames)               -- cloudTrailPathPoint(笔迹回放)

-- 事件订阅(§7.2)
fcc.events.on("weather.change", fn)     -- env.change filter=weather.* 别名
```

### 6.3 fcc.ocean（海洋特效）

```lua
fcc.ocean.waveHeight = 0.5            -- 别名桥 → weather.waveHeight(§4.7)
fcc.ocean.camHeight = 12
fcc.ocean.set_flow(2.0, 90)           -- flowSpeed/flowDir(波场平流)
fcc.ocean.burst(x, y, strength)       -- ripples 注入(交互波)
fcc.ocean.info()                      -- ocean RPC info(FFT/CB 快照)
fcc.ocean.wireframe(true)             -- 线框调试
```

> 海洋参数与天气共享 `weather::Params`（同一光照世界），别名桥保证单源。

### 6.4 fcc.particles（粒子系统）

```lua
-- 类型/变体注册(现状 particle RPC 糖衣)
local tid = fcc.particles.register_type{name="fish", behavior=..., variants=4, ...}
fcc.particles.register_variant(tid, {id="koi", cn="锦鲤", en="Koi"})

-- 发射器
local eid = fcc.particles.emitter_add{type=tid, x=..., y=..., count=800}
fcc.particles.emitter_update(eid, {...})
fcc.particles.emitter_remove(eid)

-- 批量操作(现状 spawn_batch/kill_tagged/move_tagged)
fcc.particles.spawn_batch({{x,y,type,variant,tag,pin,...}, ...})   -- 20f/项
fcc.particles.kill_tagged(mask) / fcc.particles.move_tagged(mask, dx, dy, scale)

-- 自注册 GPU 管线(现状 xgl 域)
fcc.particles.pipeline_register{name="fx", vs=..., fs=..., cs=..., buffers={...}}
fcc.particles.buffer_upload(name, idx, data)   -- 跨线程队列(queueUpload)
```

### 6.5 fcc.anim（fcc 文件动画）—— 零绑定域补齐

新增 RPC 域 `anim`（`src/anim_rpc.cpp`），桥接 `FcpAnimPlayer` + `svganim`：

```lua
-- 播放控制(现状 C++ 视频面板独占 → 开放脚本)
fcc.anim.load(path) / fcc.anim.unload()
fcc.anim.play() / fcc.anim.pause() / fcc.anim.toggle()
fcc.anim.set_speed(2.0) / fcc.anim.set_loop(true) / fcc.anim.set_repeat(3)
fcc.anim.seek(t) / fcc.anim.step_frame(+1)
fcc.anim.set_subset({0,2,4})              -- 帧子集播放

-- 状态(只读快照)
local s = fcc.anim.info()   -- {frame, frameCount, position, duration, paused, speed}

-- 帧事件(§7.2 新增 anim.* 事件)
fcc.events.on("anim.frame", fn)           -- {frame, prevFrame}
fcc.events.on("anim.audio", fn)           -- 帧级音频条目触发(现状 takeFrameAudio C++ 消费链旁路)
fcc.events.on("anim.lyrics", fn)          -- 帧歌词变化(frameLyrics)

-- 矢量轨道动画(svganim Track, #3085 F11 统一链)
fcc.anim.tracks() / fcc.anim.track_add(trackSpec) / fcc.anim.track_remove(id)
```

> `anim.*` Env 只读键（position/frame/duration）供面板与诊断；写走 RPC op。
> buff 目标 `"anim"` 修饰 `speed`/`loop`（§5.6 场景）。


---

## 7. 事件系统

### 7.1 现状盘点（lua_plugin.cpp:1660~）

| 类型 | 说明 |
|---|---|
| tick / timer | 每帧 / 定时间隔（minInterval 限频、dt） |
| key / mouse / wheel | 键盘位图过滤、鼠标合并、滚轮；capture=独占消费 |
| ui / particle / physics / anim | 宿主侧触发（EV_ANIM 已存在——动画曲线事件） |
| custom | `emit(name, payload)` 同步分发；订阅可空名通配 |
| frame_slow (#13768) | 帧时长超阈值 |

线程模型：主线程原子位图快速判定入队（≤4096 防堆积）→ worker 独占分发。

### 7.2 新增域事件（全部经 custom 通道，零枚举扩展）

| 事件名 | 触发源（宿主） | payload |
|---|---|---|
| `env.change` | Env setter（§4.4 帧末合并） | `{changes:{name:value,...}}` |
| `weather.change` | env.change 前缀过滤别名（订阅糖衣） | 同上 |
| `ocean.change` | 同上（ocean.* 别名键） | 同上 |
| `particle.spawn` / `particle.kill` | particle RPC spawn_batch/kill_tagged 后桥接 | `{count, type?}` |
| `anim.frame` / `anim.audio` / `anim.lyrics` | anim_rpc 帧切换/元数据消费点（§6.5） | `{frame, prevFrame}` 等 |
| `buff.apply/refresh/expire/dismiss` | buff 引擎（§5.3） | 见 §5.3 表 |
| `image.loaded` | on_image_loaded 已有回调 → 事件化（声明式路由用） | `{path, w, h}` |
| `script.reload` / `script.error` | lua_hotreload（§11） | `{path, ok, err}` |

### 7.3 宿主→Lua 事件桥（唯一 ABI 扩展）

```cpp
// fcc_plugin_api.h v49 尾追:
void (*push_event)(const char* name, const char* jsonPayload);
```

- 插件侧实现：构造 `BusEvent{EV_CUSTOM, str=name, payloadJson}` → `evPush`（复用
  既有队列/上限/通知）。`BusEvent` 尾部加 `std::string payloadJson`（插件内部结构，非 ABI）。
- 订阅过滤：worker 订阅表原子镜像扩展「custom 名前缀位图」（与 keyInterest 同机制），
  无订阅者零成本。
- payload 惰性解析：handler 收到原始 json 字符串，`fcc.json_decode` 由脚本按需调用。

### 7.4 派发时序与预算

- 帧末统一泵（`luaEventPump`）：env.change/buff.* 合并后推送；anim/particle 事件即时。
- worker 串行分发（现状），单 handler pcall 装甲；慢 handler 阻塞后续事件（已知权衡，
  与 on_update 同语义）。

---

## 8. UI 与入口

### 8.1 脚本 UI 能力现状

| 能力 | API |
|---|---|
| 即时模式 UI | `fcc.ui_begin/ui_end/ui_button/ui_slider_*/ui_checkbox/...`（worker 持锁渲染，12ms 限时） |
| 菜单/键绑/toast | `ui_register_menu` / `keybind_register_action` / `show_toast` |
| draw 队列 | worker 入队、渲染线程执行（on_render 跳帧保护） |
| 面板互通 | Env 双向（weather_panel live.* 模式先例） |

### 8.2 数据驱动面板声明（TypePanelParam 泛化）

粒子 `TypePanelParam`（param/label/min/max/fmt/tip/defV）模式推广为四域统一声明：

```lua
fcc.ui.declare_panel{
    section = "weather",              -- 挂接面板区(weather_panel skySection 等)
    params  = { {key="stormIntensity", label="风暴强度", min=0, max=1, ...}, ... },
    buttons = { {label="暴风雨", action=function() ... end} },
}
```

- 宿主侧 `PanelDecl` 注册表（按 src 跟踪，卸载清场 §9）；面板渲染通用循环（零域特判）。
- 与既有 weather_panel/粒子面板同址渲染（ImGui 帧内，主线程）。

### 8.3 入口矩阵（含新增）

| 入口 | 状态 |
|---|---|
| lua/、scripts.txt、extensions、--run、startup.lua、/lua、plugin.call | ✅ 现状 |
| 面板按钮声明（§8.2） | 🆕 |
| `image.loaded` 条件路由（声明式：脚本声明触发条件） | 🆕 |
| buff 回调入口（on_expire/on_apply） | 🆕 |

### 8.4 i18n

沿用 weather.lua `regI18n` 模式 + v3 `fcc.add_language`；面板声明 label/tip 为 i18n key。

---

## 9. 自动清理

### 9.1 注册源跟踪（现状机制）

- Lua RPC `_caller` 注入（脚本路径）→ `TypeMeta.src`、`g_cb*Srcs`、`EvSub.src`。
- `callbacks_drop(prefix)`：按注册源前缀清理事件订阅/回调（#2059 扩展卸载）。
- `kill_types_by_src` / `typesBySrcPrefix`：粒子类型按源清场。

### 9.2 统一卸载矩阵（新增项标 🆕）

| 资源 | 清理通道 |
|---|---|
| 事件订阅/回调 | ✅ callbacks_drop |
| 粒子类型/变体/发射器 | ✅ kill_types_by_src + emitters.clear(按 src) 🆕 |
| xgl 管线 | ✅ pipeline_remove（按 src 枚举）🆕 |
| buff（apply 时记录 src） | 🆕 `buff.clear_by_src`（到期恢复基线） |
| Env 命名空间（脚本自定义键） | 🆕 `env.unregister_prefix`（已有 API，接线） |
| 面板声明/菜单/键绑 | 🆕 PanelDecl/menu/keybind 按 src 清场 |
| anim 轨道（track_add 记录 src） | 🆕 track_remove_by_src |

### 9.3 退出清理

worker join → Lua state close（现状顺序）；宿主侧 buff/管线/注册表随进程退出自然释放。
扩展包删除路径：market remove → callbacks_drop + 上述矩阵全量执行（现有 #2059 流程扩展）。

### 9.4 泄漏审计

`lua_stats` RPC 扩展：按 src 统计 {subs, types, emitters, pipelines, buffs, panels}，
debug-server `/rpc/plugin/list` 可见——卸载后应全零。

---

## 10. 线程与协程透明

### 10.1 执行域规则表

| API | 执行线程 | 阻塞性 |
|---|---|---|
| `fcc.env_get/set`、`fcc.rpc(domain,op)` | worker（HTTP 线程排队） | 同步 ≤10s（现状） |
| `fcc.events.*` | worker 独占（订阅表无锁） | 非阻塞 |
| `fcc.async(fn)` | worker 协程 + HTTP 线程执行体 | 零阻塞（yield/resume） |
| `fcc.ui_*`（即时 UI） | worker 持锁、渲染帧消费 | try_lock_for(12ms) |
| particle GPU 提交 | owner 线程路由（particleRunOnOwner） | 队列非阻塞 |
| buff 引擎 tick / env.change 泵 | 主线程（渲染帧内） | µs 级 |

### 10.2 协程模型（现状 fcc.async + 扩展）

- 现状：HTTP/dir 结果经 `__fcc_http_dispatch` 泵回 worker，纯 Lua coroutine。
- 🆕 扩展等待原语（同一泵机制）：
  - `fcc.wait_frame()` — yield 至下一帧 tick；
  - `fcc.wait_event(name, timeout)` — yield 至事件分发；
  - `fcc.wait_buff(id, timeout)` — yield 至 buff 到期。
- 脚本写法保持顺序逻辑（协程透明）：

```lua
fcc.async(function()
    local r = fcc.rpc("particle", "spawn_batch", {...})   -- 同步语义
    fcc.wait_event("anim.frame", 5.0)                     -- 等帧事件
end)
```

### 10.3 死锁防护（现状铁律维持）

- worker↔主线程互等：12ms 限时锁 + RPC promise ≤10s + worker 内递归直调。
- 🆕 buff/事件泵不引入新锁竞争（帧末单点收集）。

---

## 11. 热重载

### 11.1 目标语义

编辑 `lua/*.lua`（或扩展包脚本）保存 → **≤500ms 自动重载**（与 Shader 热重载同节奏），
状态保留、失败回滚、不闪断。现状：Lua 重启生效（dev-begin §7）。

### 11.2 文件监控

- `hot_reload.cpp` watchLoop（现 150ms 全树轮询，refine3 §4.18 已列 ReadDirectoryChangesW
  改造方向）扩展监听 `lua/` + `extensions/`；事件去抖（同 Shader 组 ≤500ms）。

### 11.3 脚本重载协议（状态迁移）

```
1. 旧脚本导出: __fcc_export_state() → table (脚本自愿; 无则视为无状态)
2. 清场: callbacks_drop(src) + §9.2 矩阵按 src 执行(粒子/管线/buff/面板/轨道)
3. 重执行: 新脚本加载(同 worker, pcall 装甲)
4. 新脚本导入: __fcc_import_state(state) (自愿; 键匹配才恢复)
5. 事件: script.reload {path, ok} / script.error {path, err}
```

- **无状态脚本**（不声明两函数）：直接清场+重执行（幂等注册型脚本零成本）。
- **注册型资源重放**：粒子类型/管线/buff 在重执行时自然重建（注册即恢复）。

### 11.4 UI/键绑/菜单重载

面板声明与菜单按 src 清场后由新脚本重声明（同 §9.2）；键绑 handler 替换。

### 11.5 故障回滚

- 新脚本执行失败（pcall err）→ `script.error` 事件 + LOGW；**旧脚本状态不恢复**
  （已清场），但宿主侧注册资源（buff/粒子）保持——脚本可经 `script.error` 事件
  自行决定重放。设计取舍：回滚 = 重执行旧文件（debug-server `/rpc/luareload/reload`
  手动触发），自动回滚不做（避免双版本状态竞争）。

---

## 12. 实施计划

### 12.1 落点清单

| 文件 | 内容 |
|---|---|
| `src/env_meta.cpp/h` | Env Field.meta 扩展 + prop RPC 域（meta/snapshot/restore/hold）+ 变更收集 |
| `src/buff_engine.cpp/h` | buff 引擎（tick/复合/生命周期/RPC buff 域） |
| `src/anim_rpc.cpp` | anim RPC 域（FcpAnimPlayer/svganim 桥接 + 帧事件推送） |
| `src/lua_hotreload.cpp/h` | Lua 热重载（watchLoop 扩展 + 状态迁移协议） |
| `src/plugins/fcc_plugin_api.h` | v49 `push_event` 尾追 |
| `src/plugins/lua_plugin.cpp` | BusEvent.payloadJson + push_event 实现 + wait_* 协程原语 |
| `lua/_std/domains.lua` | 四域对象糖衣 + buffs/ui.declare_panel（P7 `>=4`） |
| `src/compat.h` + `tests/compat/` | kLuaApiVersion=4 + T28 断言 |
| `docs/lua-api.md` | v4 新增 API 面登记 |

### 12.2 阶段划分

| 阶段 | 内容 | 依赖 |
|---|---|---|
| P0 | anim RPC 域 + domains.lua 糖衣（四域读写打通） | — |
| P1 | env_meta（校验/快照/hold）+ buff 引擎 + push_event 桥 + 域事件 | P0 |
| P2 | lua_hotreload + 卸载矩阵补全 + lua_stats 审计 | P1 |

### 12.3 测试与验收

- `--exit-sec 5` 冒烟：启动加载 `_std/domains.lua`、buff apply/expire 恢复、热重载。
- debug-server `/lua` 断言脚本（四域读写往返、事件订阅计数）。
- compat T28 常量契约 + 声明解析矩阵单测。
- 零新警告（build.bat）；`git diff` 逐处核对（与事务#3291 worktree merge 后 rebase）。

### 12.4 风险与规避

| 风险 | 规避 |
|---|---|
| sky/ocean/particle 域热区冲突（refine3/事务#3291） | 本设计只加参数出口与 RPC 桥，渲染核心零改动；实施时 rebase |
| v49 ABI 尾追与插件版本协商 | FccHostApi 既有 version 门控（`g_host->version >= 49`） |
| buff 与用户直写竞争 | base dirty 检测 + hold 计数（§4.6/§5.2） |
| 热重载状态迁移遗漏 | §9.2 矩阵全量清场兜底（宁可重建不残留） |

---

## 13. 附录：API 完整签名表（v4 新增面）

| 类别 | API |
|---|---|
| 域对象 | `fcc.weather` / `fcc.ocean` / `fcc.particles` / `fcc.anim`（§6.2~6.5） |
| buff | `fcc.buffs.apply/refresh/dismiss/clear/list/stats` |
| 属性 | `fcc.prop.meta/list/snapshot/restore/restore_defaults/hold` |
| 事件 | `env.change` / `weather.*` / `ocean.*` / `particle.*` / `anim.*` / `buff.*` / `image.loaded` / `script.reload/error`（§7.2） |
| 协程 | `fcc.wait_frame/wait_event/wait_buff`（§10.2） |
| UI | `fcc.ui.declare_panel`（§8.2） |
| 热重载 | `/rpc/luareload/reload` + 自动 ≤500ms（§11） |

> 版本登记：全部归 `kLuaApiVersion=4`；无废弃项（shim 表空）。

---

> 最后更新：2026-12-11（事务#3297 设计稿）

