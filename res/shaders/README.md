# fcc Shader 树 — 架构说明 (#2020 AAA 引擎架构重构)

> 对应代码抽象 `src/render_backend.h`（DX11/GL 双后端）。本目录与 C++ 双后端
> 同构分层：**顶层按 RHI（着色语言）分域，二级按渲染功能模块分域**。

## 目录结构

```
res/shaders/
├── glsl/                          ═══ OpenGL RHI 域 (render_backend_opengl + 粒子GL) ═══
│   ├── common/                    跨域共享函数库 — #include 文本展开(见下), 修改级联重编
│   │   ├── noise.glsl             3D噪声(hash33/fbm3)
│   │   ├── pbr_core.glsl          PBR BRDF 核心(ggx/smith/schlick/rgb2hsv/pbrShadeCore)
│   │   ├── bio_grid.glsl          生物粒子空间管理网格(64³×4槽位)
│   │   ├── water_mask.glsl        水面线框 mask 采样
│   │   ├── snow.glsl              雪晶程序化 SDF
│   │   └── wind_ripple.glsl       风生微波折射
│   ├── backend/                   GL 后端基础 pass(主图像 quad)
│   │   ├── backend_vs.glsl / backend_fs.glsl
│   ├── scene/                     GPU 场景查看器(FBX PBR mesh)
│   │   ├── vs_scene_mesh.glsl / fs_scene_mesh.glsl
│   └── particle/                  GPU 粒子系统(16类型, 13个GL程序)
│       ├── cs_physics.glsl        物理步进(空气动力学/生物网格/鱼群行为)
│       ├── cs_emit.glsl           发射(水域采样/变体抽取/出生门)
│       ├── cs_defrag/_compact/_fill_sentinel/_mesh_sort/_bb_sort.glsl
│       ├── vs_particle / fs_particle             billboard 渲染
│       ├── vs_particle_mesh / fs_particle_mesh   mesh 渲染(鱼群/昆虫/PBR)
│       ├── vs/fs_fullscreen_rain, fs_ripple_*    全屏雨/涟漪模拟
│       └── inject/                ★ Lua 注入片段(引擎 loadInjectSnippets 自动注册)
│           ├── vs_type_deform.glsl     报纸 V 形折叠(papers)
│           ├── cs_paper_aero.glsl      报纸折态气动(papers)
│           ├── fs_paper_color.glsl     彩纸屑随机色(papers)
│           └── fish/               ★ 鱼缸扩展模板(fish.lua 读取+bake数据后RPC提交;
│                                      子目录不被 loadInjectSnippets 扫描 — 非递归)
│               ├── vs_type_deform.glsl     鱼体变形(鳍膜流波/眼球/须/腹丝)
│               ├── fs_fish_skin.glsl       鱼皮直采/背面剔除/hue/水下氛围
│               ├── cs_fish_params.glsl     物种8参数覆盖
│               ├── cs_fish_behavior.glsl   生态行为体
│               └── cs_variant_pick.glsl    随机变体容量加权抽取
└── hlsl/                          ═══ DX11 RHI 域 (render_backend_dx11 + 各效果) ═══
    ├── backend/                   DX11 上下文基础 pass(DComp hold)
    │   ├── hold_vs.hlsl / hold_ps.hlsl
    ├── render/                    图像渲染/照片编辑/后处理/UI overlay
    │   ├── vs.hlsl / ps.hlsl                 主图像渲染
    │   ├── brush_vs/ps.hlsl                  照片编辑画笔
    │   ├── adjust_vs/ps.hlsl                 调色
    │   ├── blur_ps.hlsl, beauty_smooth/adjust_ps.hlsl   模糊/美颜
    │   └── cursor_vs/ps.hlsl, overlay_vs(_flip)/ps.hlsl 光标/视频overlay
    ├── ripples/                   桌面涟漪模拟(高度场 drop/update/render/copy)
    ├── softbody/                  布料物理(verlet/pbd/render/bind_rigid)
    ├── ornament/                  饰品 overlay
    └── sway/                      摇曳效果
```

## 命名规范

- 阶段前缀：`vs_` / `ps_`(GL 侧写作 `fs_`) / `cs_`，文件名即语义。
- GLSL 与 HLSL 同语义文件保持同名异扩展（如 `vs.hlsl` / `backend_vs.glsl`）。

## 加载与热重载机制 (src/shader_manager.cpp)

- relPath 相对本目录（正斜杠），如 `getSource("glsl/particle/cs_physics.glsl", "particles")`。
- 根定位：安装尾部提取 → 各级祖先 `res/shaders`（开发树直读）→ `exe/shaders` → cwd → fpk vfs。
- 热重载：mtime+size 轮询（150ms 节流+0.25s 静默窗），按**热重载组**重建
  （`render`/`particles`/`glsl backend=gl-backend`/`dx11-hold`/`ripples`/`softbody`/`sway`/`ornament`/`scene`）。
- `#include "glsl/common/xxx.glsl"`：加载时文本展开 + `#line` 行号校正；被包含
  文件变化触发所有引用方重编（依赖检测内建）。
- 内容寻址编译缓存：GL=SHA-1(展开后源码)，HLSL=FNV-1a。**目录重组不改内容
  ⇒ 缓存键不变 ⇒ 零重编**。
- #1960 last-good 快照：`<cache>/shader_lkg/glsl/particle/*` 镜像（GL 粒子域
  专属，前缀常量 `kParticleDirPrefix`）。

## Lua 注入体系 (@LUA_INJECT)

引擎 shader 中 `// @LUA_INJECT:hookName` 整行标记，运行期被注册代码整行替换：

1. **静态片段**（`glsl/particle/inject/*.glsl`）：引擎 `loadInjectSnippets`
   启动自动注册（owner=papers），与 `--gen-shader-cache` 预热共享源码。
2. **模板+数据 bake**（`inject/fish/*.glsl`）：fish.lua 读模板 → bake 占位符
   （`__TT__`/`__TB__`/`__NV__`/`__NVM1__`/`__CAPS__`，语义见各模板头注）→
   `rpc shader.set_inject` 提交（owner=fish）；watchdog 10s 轮询模板内容，
   变化自动重提交 = **模板文件热重载**。

## 修改影响面速查

| 修改文件 | 重编程序(热重载组) |
|---|---|
| glsl/common/* | 所有 #include 方(cs_physics/cs_emit/fs_particle/vs/fs_particle_mesh/fs_scene_mesh) |
| glsl/particle/cs_physics | particle_physics |
| glsl/particle/vs|fs_particle_mesh | particle_mesh |
| hlsl/render/* | render 组(毫秒级 D3DCompile) |
| glsl/particle/inject/*.glsl | particles 组(注入版程序, 后台编译) |
| glsl/particle/inject/fish/* | fish.lua watchdog 自动重提交 → particles 组 |

## 已知技术债

- `cs_physics.glsl`(438KB/6800行) 单 CS 承载16类型全部行为 — GL 冷编译 5~10s
  （已由内容寻址缓存+base-first+后台编译+LKG 快照四层优化缓解；内容寻址保证
  只重编内容变化者）。进一步拆分=行为级重构（permutation 化），影响面大，
  待专项立项。
