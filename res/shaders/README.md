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
│       ├── cs_emit.hlsl           发射(水域采样/变体抽取/出生门)
│       ├── cs_defrag/_compact/_fill_sentinel/_mesh_sort/_bb_sort.hlsl
│       ├── cs_lua_spawn/_lua_clear/_lua_setstate.hlsl   Lua出生/清场/状态写回
│       ├── vs_particle / fs_particle             billboard 渲染
│       ├── vs_particle_mesh / fs_particle_mesh   mesh 渲染(鱼群/昆虫/PBR)
│       ├── vs/fs_fullscreen_rain, fs_ripple_*    全屏雨/涟漪模拟
│       ├── physics/               物理步进分层包含(decl/body/species)
│       └── inject/                ★ Lua 注入片段(引擎 loadInjectSnippets 自动注册)
│           ├── vs_type_deform.hlsl     报纸 V 形折叠(papers)
│           ├── cs_paper_aero.hlsl      报纸折态气动(papers)
│           ├── fs_paper_color.hlsl     彩纸屑随机色(papers)
│           └── fish/               ★ 鱼缸扩展模板(fish.lua 读取+bake数据后RPC提交;
│                                      子目录不被 loadInjectSnippets 扫描 — 非递归)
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
- `#include "hlsl/common/xxx.hlsl"`：加载时文本展开 + `#line` 行号校正；被包含
  文件变化触发所有引用方重编（依赖检测内建）。
- 内容寻址编译缓存：FNV-1a。**目录重组不改内容 ⇒ 缓存键不变 ⇒ 零重编**。
- last-good 快照：`<cache>/shader_lkg/hlsl/particle/*` 镜像（粒子域专属,
  前缀常量 `kParticleDirPrefix`）。

## Lua 注入体系 (@LUA_INJECT)

引擎 shader 中 `// @LUA_INJECT:hookName` 整行标记，运行期被注册代码整行替换：

1. **静态片段**（`hlsl/particle/inject/*.hlsl`）：引擎 `loadInjectSnippets`
   启动自动注册（owner=papers），与 `--gen-shader-cache` 预热共享源码。
2. **模板+数据 bake**（`inject/fish/*.hlsl`）：fish.lua 读模板 → bake 占位符
   （`__TT__`/`__TB__`/`__NV__`/`__NVM1__`/`__CAPS__`，语义见各模板头注）→
   `rpc shader.set_inject` 提交（owner=fish）；watchdog 10s 轮询模板内容，
   变化自动重提交 = **模板文件热重载**。

## 修改影响面速查

| 修改文件 | 重编程序(热重载组) |
|---|---|
| hlsl/common/* | 所有 #include 方(cs_physics/cs_emit/fs_particle/vs/fs_particle_mesh/fs_scene_mesh) |
| hlsl/particle/cs_physics | particle_physics |
| hlsl/particle/vs|fs_particle_mesh | particle_mesh |
| hlsl/render/* | render 组(毫秒级 D3DCompile) |
| hlsl/particle/inject/*.hlsl | particles 组(注入版程序, 后台编译) |
| hlsl/particle/inject/fish/* | fish.lua watchdog 自动重提交 → particles 组 |

## 已知技术债

- `physics/species/*` 分层后主入口仍较厚 — 内容寻址缓存+base-first+后台编译+
  LKG 快照四层优化已缓解；进一步拆分=行为级重构（permutation 化），待专项立项。
