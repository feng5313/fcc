# fcc Lua API 版本与废弃管理（P7 · docs/pay.md §4.7）

> 维护者须知：本文档与 `src/compat.h` 的 `kLuaApiVersion` 常量、
> `tests/compat/compat_tests.cpp` T28 常量契约断言**三处同步维护**。

## 1. 版本声明（脚本侧，可选）

脚本可在**头部注释区**（首个非注释、非空行之前）声明所需的宿主 API 版本：

```lua
-- fcc-api: >=1          -- 最低版本（宿主 < 1 时跳过加载）
-- fcc-api: >=1 <=3      -- 版本区间（宿主 > 3 时同样跳过：防未来 API 破坏）
-- fcc-api: <=2          -- 只有上限（无下限）
```

- 宿主在自动加载（`lua/`、`scripts.txt`、`extensions/<pkg>/*.lua`）前解析声明：
  不满足 → **跳过加载 + 日志警告**（`[Lua] 跳过 ...`），不弹窗、不中断其他脚本。
- 解析规则（`compat::parseLuaApiDecl`，单测 tests/compat T21~T27 覆盖）：
  - 仅扫描头部注释区，代码行之后的声明不生效；
  - 空行视为仍在头部区；
  - 数字解析失败（如 `>=abc`）→ `malformed`，按未声明放行 + 日志告警；
  - 未声明 → 不限制（向后兼容：存量脚本零改动）。
- 当前宿主版本经 Env 查询：`app.luaApiVersion`（debug-server `/env?prefix=app.`）。

## 2. 版本升级流程（宿主侧）

1. `src/compat.h`：`kLuaApiVersion` 递增（`1 → 2 → ...`）。
2. 同步更新 `tests/compat/compat_tests.cpp` T28 常量契约断言。
3. 本文 §3 shim 表登记当版废弃项（无则写「无」）。
4. 发版说明中列出破坏性变更与迁移指引。

## 3. 废弃 API shim 表（当前：无废弃项）

机制预留：当某 API 废弃时，宿主在注册表中保留旧名转发到新实现（shim），
并在此登记。shim 遵循「两个大版本后移除」策略。

| API 版本 | 废弃项 | 替代 | shim 落点 | 移除版本 |
|----------|--------|------|-----------|----------|
| 1 | （无） | — | — | — |
| 2 | （无新增废弃） | — | — | — |

### v2 (#2077) 新增 API 面

| 类别 | API | 说明 |
|------|-----|------|
| 事件总线 | `fcc.events.on/off/off_all/emit/timer/debug_key/key_code/key_name/stats` | 高性能事件: 定时(tick/timer)/键盘(key)/鼠标(mouse)/UI/粒子/物理/动画/自定义; `opts.capture=true`=独占处理权(最后注册的独占者独占: 其余订阅者不收事件, key/mouse/wheel同时消费宿主输入) |
| 扩展RPC域 | `fcc.rpc_register(domain, handler)` / `fcc.register_run(name, fn)` / `fcc.run(name)` | Lua自注册debug-server域(HTTP /rpc/<domain>/<op>同源) + `--run <name>`命令行入口 |
| 粒子精确出生 | particle域 `spawn_batch`/`kill_tagged`/`move_tagged`/`bio_grid_info` | 20f/项精确出生(位置/类型/变体/tag/pin钉住/威胁体长), tag位掩码批量击杀, tag位掩码批量变换(dx/dy/scale/pivot/size_scale), 生物网格几何查询 |
| 自注册Shader管线 | xgl域 `pipeline_register`/`buffer_upload`(data或data_b64)/`buffer_count`/`uniforms`/`pipeline_remove`/`pipelines` | vs+fs实例化渲染(render末)+cs计算(update末), SSBO binding20..23, 自动uniform uTime/uScreenSize/uInstanceCount/uBufferCount, 跨线程上传队列 |
| 音频 | audio域 `play`/`stop`/`stop_all`/`volume`/`master`/`status` | WAV直解析/OGG异步解码→XAudio2, 通道音量/循环, 相对路径基于exe目录 |

> 新增示例（模板）：
>
> | API 版本 | 废弃项 | 替代 | shim 落点 | 移除版本 |
> |----------|--------|------|-----------|----------|
> | 2 | `fcc.old_thing(a)` | `fcc.new_thing(a, b)` | `lua_plugin.cpp` `fcc_funcs` 表内 `{"old_thing", l_old_thing_shim}` 转发 | 4 |

## 4. 相关落点

| 位置 | 职责 |
|------|------|
| `src/compat.h/.cpp` | `kLuaApiVersion` 常量、`parseLuaApiDecl`/`luaApiSatisfied` 纯函数 |
| `src/plugins/lua_plugin.cpp` | `loadAutoScripts()` 自动加载前校验 + 跳过 + 日志 |
| `src/env.cpp` | `app.luaApiVersion` 只读 Env 注册（debug-server 可观测） |
| `tests/compat/` | 声明解析/判定矩阵单测 |
