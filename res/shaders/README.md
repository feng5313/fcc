# fcc Shader 树 — 架构说明

> 对应代码抽象 `src/render_backend.h`（DX11 唯一后端, #10086 GL链清除）。
> 顶层按渲染功能模块分域, 全部 HLSL。

## 目录结构

```
res/shaders/
├── hlsl/                          ═══ DX11 RHI 域 (render_backend_dx11 + 各效果) ═══
│   ├── backend/                   DX11 上下文基础 pass(DComp hold)
│   │   └── hold_vs.hlsl / hold_ps.hlsl
│   ├── render/                    图像渲染/照片编辑/后处理/UI overlay
│   │   ├── vs.hlsl / ps.hlsl                 主图像渲染
│   │   ├── brush_vs/ps.hlsl                  照片编辑画笔
│   │   ├── adjust_vs/ps.hlsl                 调色
│   │   ├── blur_ps.hlsl, beauty_smooth/adjust_ps.hlsl   模糊/美颜
│   │   └── cursor_vs/ps.hlsl, overlay_vs(_flip)/ps.hlsl 光标/视频overlay
│   ├── ripples/                   桌面涟漪模拟(高度场 drop/update/render/copy)
│   ├── softbody/                  布料物理(verlet/pbd/render/bind_rigid)
│   ├── ornament/                  饰品 overlay
│   ├── sway/                      摇曳效果
│   ├── ocean/                     FFT海洋
│   ├── common/                    跨域共享函数库 — #include 文本展开(见下), 修改级联重编
│   │   ├── noise.hlsl             3D噪声(hash33/fbm3)
│   │   ├── pbr_core.hlsl          PBR BRDF 核心(ggx/smith/schlick/rgb2hsv/pbrShadeCore)
│   │   ├── bio_grid.hlsl          生物粒子空间管理网格(64³×4槽位)
│   │   ├── water_mask.hlsl        水面线框 mask 采样
│   │   ├── snow.hlsl              雪晶程序化 SDF
│   │   └── wind_ripple.hlsl       风生微波折射
│   ├── scene/                     GPU 场景查看器(FBX PBR mesh)
│   │   └── vs_scene_mesh.hlsl / fs_scene_mesh.hlsl
│   └── particle/                  GPU 粒子系统(16类型+动态类型)
│       ├── cs_physics.hlsl        物理步进(空气动力学/生物网格/鱼群行为)
│       ├── cs_emit.hlsl           发射骨架(公共出生流程; 大类型case拆至 type/, 见下)
│       ├── cs_defrag/_compact/_fill_sentinel/_mesh_sort/_bb_sort.hlsl
│       ├── cs_lua_spawn/_lua_clear/_lua_setstate.hlsl   Lua出生/清场/状态写回
│       ├── vs_particle / fs_particle             billboard 渲染骨架
│       ├── vs_particle_mesh / fs_particle_mesh   mesh 渲染骨架(鱼群/昆虫/PBR)
│       ├── bb_fns.hlsl            billboard 渲染函数聚合器(仅 include type/bb_fn_*)
│       ├── type/                  ★ 类型模块 (#10646 拆分; shaderMgr 按激活集过滤展开,
│       │                            单文件不可独立编译 — 语法以展开后主文件为准)
│       │   ├── vs_type2/3, vs_snowmesh, vs_fish_a/b/c, vs_bird_a/b,
│       │   │   vs_insect_a/b, vs_smoke_size.hlsl        mesh VS 类型分支体
│       │   ├── fs_rain/splash/water/lightning/fire/cloud/smoke,
│       │   │   fs_snowvol/snow/fish/insect.hlsl         mesh FS 类型分支/函数群
│       │   ├── cs_emit_spark/bird/fish/snow/fire/fw/fishspawn.hlsl  发射类型case体
│       │   ├── bb_fn_firework/fire/vol/lightning/ripple/splash/rain.hlsl
│       │   │                                            billboard 渲染函数群
│       │   └── bb_call_firework/fire/vol/lightning/ripple/splash/rain.hlsl
│       │                         billboard 类型调用片段(与 bb_fn_ 同生共死过滤)
│       ├── vs/fs_fullscreen_rain, fs_ripple_*    全屏雨/涟漪模拟
│       ├── common/                ★ 核心结构单一真源(#3113): decl_structs.hlsl =
│       │                            struct Particle/EmitterGPU 唯一声明源(12处
│       │                            include消费)+布局探针(fxc无static_assert/sizeof
│       │                            →位置初始化器+常量负索引, 增删/重排/改名漂移
│       │                            即编译失败X3017/X3504; CPU侧static_assert双侧锁定)
│       ├── physics/               物理步进分层包含(decl/body/species)
│       └── inject/                ★ Lua 注入片段目录
│           └── fish/               ★ 鱼缸扩展模板(fish.lua 读取+bake数据后RPC提交;
│                                      顶层*.hlsl由 loadInjectSnippets 自动注册 —
│                                      #2549: papers三段注入已原生内联宿主shader,
│                                      当前顶层无snippet)
│               ├── vs_type_deform.hlsl     鱼体变形(鳍膜流波/眼球/须/腹丝)
│               ├── fs_fish_skin.hlsl       鱼皮直采/背面剔除/hue/水下氛围
│               ├── cs_fish_params.hlsl     物种8参数覆盖
│               ├── cs_fish_behavior.hlsl   生态行为体
│               └── cs_variant_pick.hlsl    随机变体容量加权抽取
```

## 命名规范

- 阶段前缀：`vs_` / `ps_` / `cs_`，文件名即语义。

## 加载与热重载机制 (src/shader_manager.cpp)

- relPath 相对本目录（正斜杠），如 `getSource("hlsl/particle/cs_physics.hlsl", "particles")`。
- 根定位：安装尾部提取 → 各级祖先 `res/shaders`（开发树直读）→ `exe/shaders` → cwd → fpk vfs。
- 热重载：mtime+size 轮询（150ms 节流+0.25s 静默窗），按**热重载组**重建
  （`render`/`particles`/`dx11-hold`/`ripples`/`softbody`/`sway`/`ornament`/`scene`）。
  粒子域重编**完全后台异步**：`reloadProgramsAsync` 后台线程 D3DCompile + 主线程
  帧驱动分帧 adopt（每帧 ≤3 个 Create），编译期间旧程序服役 UI 不冻结；
  失败不自动重试（提交即清 dirty 天然退避），编译失败时 last-good 旧程序继续服役。
- `#include "hlsl/common/xxx.hlsl"`：加载时文本展开 + `#line` 行号校正；被包含
  文件变化触发所有引用方重编（依赖检测内建）。
- `#include "type/xxx.hlsl"`（**激活集过滤展开**, #10646）：shaderMgr 展开粒子
  主文件时按**激活类型集**（场景发射器推导, `setActiveTypeFiles`）只展开命中的
  type/ 模块；空集=全包含（`--gen-shader-cache` 预热即全包含 → 首跑零编译）。
  未展开模块的内容不进缓存键 → 场景只用 2-3 个类型时编译量按比例骤降。
- 内容寻址编译缓存：FNV-1a。**目录重组不改内容 ⇒ 缓存键不变 ⇒ 零重编**。
- last-good 快照：`<cache>/shader_lkg/hlsl/particle/*` 镜像（粒子域专属,
  前缀常量 `kParticleDirPrefix`）。

## Lua 注入体系 (@LUA_INJECT)

引擎 shader 中 `// @LUA_INJECT:hookName` 整行标记，运行期被注册代码整行替换：

1. **静态片段**（`hlsl/particle/inject/*.hlsl`）：引擎 `loadInjectSnippets`
   启动自动注册（通用机制；当前仓库无顶层 snippet — #2549 papers 三段注入
   已原生内联宿主 shader：vs_particle_mesh 报纸V折+淡入淡出 /
   b2_type_params 报纸折态气动 / fs_particle_mesh 彩纸屑随机色+金属光泽）。
2. **模板+数据 bake**（`inject/fish/*.hlsl`）：fish.lua 读模板 → bake 占位符
   （`__TT__`/`__TB__`/`__NV__`/`__NVM1__`/`__CAPS__`，语义见各模板头注）→
   `rpc shader.set_inject` 提交（owner=fish）；watchdog 10s 轮询模板内容，
   变化自动重提交 = **模板文件热重载**。

## 类型模块化 (type/, #10646) — 维护铁律

四大粒子主文件已按类型物理拆分（fs_particle_mesh 3045→1345 / vs_particle_mesh
2204→1249 / cs_emit 1557→1094 / fs_particle 1142→404 行），模块内容与拆分前
逐 token 等价（多重集校验零丢失），**改模块必须保持这些形态约束**：

1. **类型分发必须 else-if 链形态 + 主文件链锚点 `if(false){}`**。独立
   `if+return` 形态在 fs_particle_mesh volDensity 域实测触发 fxc X8000
   验证器病态（temp r26 未初始化误报）；锚点保证全部模块被激活集过滤后
   链仍语法合法。
2. **cs_emit 大类型 case 已转独立 `if(pt==Nu){}`**（原 switch 17 case 全带
   break 无 fallthrough，语义等价）；留在主 switch 的小 case 勿再增大。
3. **模块间依赖须拓扑排序 + typeFilesFor 映射表连带**（src/particle_system_dx11.cpp）：
   fs_splash 用 ripple/splash 函数、fireworks 用 fire 函数、fs_fish 内嵌
   volDensity 雪花体积段 — 新拆模块必须同步维护该映射表，否则缺函数编译失败。
4. type/ 单文件不可独立编译（分支体/函数片段粒度），语法以展开后为准；
   模块头注释行不计入语义。
5. bb_call_*（调用）与 bb_fn_*（定义）同生共死：过滤 bb_fn 必须同时过滤
   bb_call，否则未定义引用。

## 修改影响面速查

| 修改文件 | 重编程序(热重载组) |
|---|---|
| hlsl/common/* | 所有 #include 方(cs_physics/cs_emit/fs_particle/vs/fs_particle_mesh/fs_scene_mesh) |
| hlsl/particle/common/decl_structs.hlsl | 全部12个include方: physics链(decl_core)+emit链(cs_emit_base)+cs_defrag/compact/mesh_sort/bb_sort/lua_*(CS) + vs_particle/vs_particle_mesh(VS) — 粒子域核心结构, 改动前先对账CPU侧(Pool128/PhysStateGpu/EmitterGPUData) |
| hlsl/particle/cs_physics | particle_physics |
| hlsl/particle/vs|fs_particle_mesh | particle_mesh |
| hlsl/particle/cs_emit / fs_particle(+bb_fns) | particles 组(仅激活类型模块参与展开) |
| hlsl/particle/type/单模块 | particles/particle_mesh 组中**激活该类型**的程序; 未激活模块不进缓存键 |
| hlsl/render/* | render 组(毫秒级 D3DCompile) |
| hlsl/particle/inject/*.hlsl | particles 组(注入版程序, 后台编译) |
| hlsl/particle/inject/fish/* | fish.lua watchdog 自动重提交 → particles 组 |

## 已知技术债

- `physics/species/*` 分层后主入口仍较厚 — 内容寻址缓存+base-first+后台编译+
  LKG 快照四层优化已缓解；进一步拆分=行为级重构（permutation 化），待专项立项。
- cs_physics 物理域尚未按类型拆分模块（发射/渲染域已拆）— 同激活集过滤思路
  可复用，但物理是单一大 kernel，需 permutation 专项立项。
