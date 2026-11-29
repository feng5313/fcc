# fcc Windows OpenGL→DX11 移植规范 (GLSL→HLSL + C++ RHI)

> 风主#10086: Windows 版全面去 OpenGL。本文档是全部子事务的**强制规范**（"宪法"）。
> 任何与本文档冲突的实现都视为 bug；发现规范本身有误时，先在事务内提出修订并同步所有受影响子事务，不得单方面偏离。

---

## 0. 范围与原则

- **目标**：`FCC_USE_DX11 AND WIN32` 构建链路中不再出现任何 OpenGL/GLFW/GLSL：
  编译单元、链接库、shader 文件、运行期隐藏 GL 上下文、WGL interop、PBO 回读。
- **已清除**：原"不动"清单里的非 Windows GL 路径（`src/main.cpp`、`src/render_backend_opengl.cpp`、`res/shaders/glsl/**`、`particle_system_opengl.cpp`）已随 GL 链下线；`gl_helpers.cpp/h` 的 GL 分支与死支由 #2914 序6 删除，存活符号（g_maxTextureSize/g_pixelBuffer/g_fboW/g_fboH）迁至 `src/tex_limits.h`。仓内 shader 只有 `res/shaders/hlsl/**`。
- **保真**：HLSL 版粒子系统视觉/物理行为与 GL 版一致（同一份数据布局、同一组常量语义）。移植是"翻译"不是"重设计"。所有原始注释必须保留（翻译注释中与 GL 强相关措辞除外）。
- **性能**：粒子渲染直接产出 DX11 纹理（SRV）供主循环合成，零 CPU 回读（诊断/缩略图除外）。

## 1. 目录与文件约定

```
res/shaders/hlsl/                    # DX11 域 (已存在, ocean/sky/render/...)
    common/                            # 公共库 (原 glsl/common 对应物已随 GL 链清除)
    noise.hlsl  pbr_core.hlsl  bio_grid.hlsl  snow.hlsl
    water_mask.hlsl  wind_ripple.hlsl
  particle/                          # 粒子系统 (原 glsl/particle 对应物已随 GL 链清除)
    cs_physics.hlsl  cs_emit.hlsl  cs_defrag.hlsl  cs_compact.hlsl
    cs_fill_sentinel.hlsl  cs_mesh_sort.hlsl  cs_bb_sort.hlsl
    cs_lua_spawn.hlsl  cs_lua_clear.hlsl  cs_lua_setstate.glsl→hlsl
    vs_particle.hlsl  fs_particle.hlsl
    vs_particle_mesh.hlsl  fs_particle_mesh.hlsl
    vs_fullscreen_rain.hlsl  fs_fullscreen_rain.hlsl
    fs_ripple_drop.hlsl  fs_ripple_update.hlsl  fs_ripple_render.hlsl
    physics/…(目录结构与 glsl/particle/physics 完全对称)
    inject/…(与 glsl/particle/inject 对称, .hlsl)
  scene/                             # gpu_scene (与 glsl/scene 对称)
    vs_scene_mesh.hlsl  fs_scene_mesh.hlsl
src/particle/
  particle_system_dx11.cpp           # ParticleSystem 的 DX11 实现(计算+资源+update)
  particle_system_dx11_render.cpp    # ParticleSystem 的 DX11 render()/水波/FXAA/诊断
src/gpu_scene/gpu_scene_dx11.cpp     # SceneGpu::Impl 的 DX11 实现
```

- **#include 展开**：shader_manager 的文本展开与语言无关。HLSL 内使用
  `#include "hlsl/particle/physics/decl_core.hlsl"`（路径相对 `res/shaders` 根，正斜杠）。
- **热重载/Lua注入(@LUA_INJECT)**：机制不变，标记行语法不变，注入内容改为 HLSL 代码。

## 2. 寄存器绑定总表（权威）

D3D11 FL11 约束：CS 单次 dispatch 最多 **8 个 UAV (u0..u7)**；SRV 每阶段 128 槽。
因此：**UAV 采用"每 shader 局部密集编号"**（表 2B），**SRV/纹理采用全局固定编号**（表 2A）。

### 2A. SRV 全局表（t 空间，全 shader 统一，只读）

| t 寄存器 | 内容 | 原 GL |
|---|---|---|
| t0 | StructuredBuffer 粒子池 (float4×8N 或结构体) | SSBO binding 0 |
| t1 | FreeList (uint) | binding 1 |
| t2 | Counters (结构化) | binding 2 |
| t3 | EmitterGPU 数组 | binding 3 |
| t4 | MeshData meshVerts (float4) | binding 4 |
| t5 | MeshInfo (int4[64]) | binding 5 |
| t6 | MeshDrawIndices meshIdx (uint) | binding 6 |
| t7 | AliveCounter (uint4: mesh/bb/hail/fish alive) | binding 7 |
| t8 | BbDrawIndices bbIdx (uint) | binding 8 |
| t9 | HailDrawIndices hailIdx | binding 9 |
| t10 | FishDrawIndices fishIdx | binding 10 |
| t11 | MeshVarOff (int) | binding 11 |
| t12 | SlotEpochs (uint) | binding 12 |
| t13 | VariantParams varParams (float4) | binding 13 |
| t14 | AtlasPages (int) | binding 14 |
| t16 | WaterEvents | binding 16 |
| t17 | LuaSpawnStaging | binding 17 |
| t18 | LuaSetStateStaging | binding 18 |
| t32..t47 | **纹理**：t(32+纹理单元)。t32=图集Texture2DArray(u0), t33=场景背景uSceneTex(u1), t34=uAtmosMask(u2), t36=uPerlinNormalTex(u4), t37=uRippleHF(u5), t39=uWaterMaskTex(u7), t41=uWaterFieldTex(u9), t35=雨uGroundMask(u3), t38/t40/t42.. 预留 |

### 2B. UAV 局部表（u 空间，每 shader 头部注释声明，≤8 个）

| Shader | u0 | u1 | u2 | u3 | u4 | u5 | u6 |
|---|---|---|---|---|---|---|---|
| cs_physics | particles | freeList | counters | emitters | slotEpochs | varParams | waterEvents |
| cs_emit | particles | freeList | counters | emitters | slotEpochs | varParams | — |
| cs_defrag | particles | freeList | counters | — | — | — | — |
| cs_compact | particles | meshIdx | aliveCounter | bbIdx | hailIdx | fishIdx | — |
| cs_fill_sentinel | meshIdx | bbIdx | aliveCounter | — | — | — | — |
| cs_mesh_sort | particles | meshIdx | emitters | — | — | — | — |
| cs_bb_sort | particles | bbIdx | emitters | — | — | — | — |
| cs_lua_spawn | particles | freeList | counters | luaSpawn | slotEpochs | — | — |
| cs_lua_setstate | particles | luaSetState | — | — | — | — | — |
| cs_lua_clear | particles | — | — | — | — | — | — |

**水波模拟 (fs_ripple_drop/update/render) 保持 PS 全屏三角形 + RTV 形态**（与 GL draw-to-FBO 语义一致，零 UAV）：
- t48 = 水波乒乓**读**纹理（GL 的 `texture0`/`samplerRipples`，RG32F，PS SampleLevel/Load）
- t33 = fs_ripple_render 的 `samplerBackground`（场景 RT，沿用 unit1→t33 约定）
- 输出：RTV = 水波乒乓写纹理（RG32F，`oHeight : SV_Target0`）

（若移植中发现某 shader 还绑定其它 RW 缓冲，按"声明顺序续排"原则局部编号，并在该 shader 头部注释表与 C++ 侧 `particle_dx11_bindings.h` 同步登记；**禁止超过 u7**。）

### 2C. cbuffer（b 空间）

- `b0`：Env 块（原 std140 UBO，字段顺序/数量**逐字节一致**，全部 float4 数组）：
  `uWindBase,uWindParams,uGround,uBoundsMin,uBoundsMax,uFrameParams,uCollision,uCollision2,uTypePhysics[17],uTypeMass[5],uTypeBuoyancy[5],uBreezeWind,uAirwaveWind,uTypeWindScale[9],uMouse,uMouseRadiusScale,uViewScale2,uImgContent,uScreenRT`
- `b1`：每 shader 松散 uniform 参数块（原 glUniform* 全部并入）。**规则**：
  - 按"16 字节对齐"手工布局（float4 优先；标量相邻打包成 float4；int 数组 4 个/reg）。
  - 每个 HLSL 文件头部注释必须给出**等价 C++ struct**（`struct alignas(16) XxxParams {...}`），C++ 端 `particle_dx11_bindings.h` 逐一收录，两侧布局必须逐字段一致。
  - 一个 shader 多个 stage（VS+FS 共享常量）可共用同一 b1 布局（按需拆 b1=VS、b2=FS 也可，但必须在头部注释与 C++ 登记表同步）。

### 2D. 采样器

| s | 语义 |
|---|---|
| s0 | linear + clamp |
| s1 | point + clamp |
| s2 | linear + wrap |
| s3 | linear + mirror |

（C++ 端启动创建 4 个静态 sampler；shader 内按语义选用并在头部注释标注。）

## 3. 数据布局不变量

- 每粒子槽 **128B = 32 floats**（`kParticleSlotFloats`）；结构体声明两种等价形态：
  HLSL `struct Particle { float4 posSize, velLife, rotation, angVel, typeColor, extra, extra2, extra3; };`
  或 `StructuredBuffer<float> particleData`（VS 直播下标访问，沿用 GL 版 base=pi*32 写法，**禁止改动字段次序**）。
- EmitterGPU：14×float4=224B（posShape,sizeDir,velParams,typeParams,lifeParams,emitParams,extraParams,dirCone,windEnv,lightParams,anisoParams,normalWind,emitShift,viewParams）。
- Counters 结构（uint 单缓冲，字段偏移与 GL 完全一致）：freeCount0, aliveCount1, emitterAlive[2..65], fwSfx[66..69], fwRing70, fwKindAlive[71..80], maxLiveSlot81, _padBio82, bioGridless83, bioBlocked84, bioEaten85, bioSlotsPeak86, schoolDisband87, schoolHeads[88..501]。
- AliveCounter 独立缓冲：meshAlive0, bbAlive1, hailAlive2, fishAlive3（cs_compact 计数用，原子递增）。

## 4. GLSL→HLSL 翻译规则

类型：vec2/3/4→float2/3/4；ivec2/3/4→int2/3/4；uvec→uint2/3/4；mat2/3/4→float2x2/3x3/4x4；double→无（应无）。

内建函数对照：

| GLSL | HLSL | 备注 |
|---|---|---|
| mix(a,b,t) | lerp(a,b,t) | |
| fract(x) | frac(x) | |
| mod(a,b) | `(a - b*floor(a/b))` | ⚠ fmod 是截断语义，负数结果不同，必须用左式 |
| atan(y,x) | atan2(y,x) | |
| inversesqrt | rsqrt | |
| texture(s,uv) | s.Sample(sN,uv) | 采样器寄存器按表 2D |
| textureLod(s,uv,l) | s.SampleLevel(sN,uv,l) | |
| texelFetch(s,ivec2,l) | s.Load(int3(x,y,l)) | Texture2DArray: Load(int4(x,y,slice,l)) |
| imageLoad(im,p) | im[p] | RWTexture2D |
| imageStore(im,p,v) | im[p]=v | |
| atomicAdd(d,v) | InterlockedAdd(d,v) | 返回旧值时用 out 参 |
| atomicMax/Min | InterlockedMax/Min | |
| atomicCompSwap | InterlockedCompareExchange | |
| gl_GlobalInvocationID | `DTid : SV_DispatchThreadID` | |
| gl_WorkGroupID / gl_LocalInvocationID / gl_LocalInvocationIndex | Gid/Lid/GI(SV_GroupIndex) | |
| gl_VertexID / gl_InstanceID | SV_VertexID / SV_InstanceID | |
| gl_FragCoord | SV_Position(PS输入) | 像素中心 (x+0.5,y+0.5) 两侧一致 |
| gl_FragDepth | SV_Depth 输出 | |
| flat out | nointerpolation | |
| barrier()+memoryBarrierShared() | GroupMemoryBarrierWithGroup() | 仅当用到 groupshared |
| memoryBarrierBuffer() (CS 尾) | 不需要（D3D11 同 context 顺序保证） | |

矩阵：GLSL 列主序 `M*v`。HLSL 构造 `float4x4(c0,c1,c2,c3)` 按**行**拼。规则：
**所有矩阵先检查是否可改写为向量运算**；确需矩阵时，用 `mul(v, M)` 配合按列写入的转置构造，并在该处注释 `// GL: M*v (column-major)`。

常量数组：`vec2 qo[4]=vec2[4](...)` → `static const float2 qo[4]={...};`。

着色器入口命名：
- CS：`[numthreads(X,1,1)] void CSMain(uint3 DTid : SV_DispatchThreadID, uint3 Gid:SV_GroupID, uint GI:SV_GroupIndex)`（X=原 local_size_x，physics=64；按各文件头部原值）
- VS：`PsoOut VSMain(uint vid:SV_VertexID, uint iid:SV_InstanceID)`（不用输入装配时可以缺省语义参数；用 IA 时按顶点布局）
- PS：`void PSMain(PsoIn i, out float4 oCol:SV_Target0 [, out float4 oFish:SV_Target1][, out float d:SV_Depth])`

**输出结构体**：VS 输出 struct 必须含 `float4 pos:SV_POSITION`，其余 varying 字段用与 GLSL 同名（vUV→uv 等可重命名，但插值修饰必须对应：`flat`→`nointerpolation`）。

坐标/朝向不变量：**不改任何投影/旋向/混合数学**。GL FBO 渲染坐标 y 向上、预乘 alpha(ONE, ONE_MINUS_SRC_ALPHA)；DX 渲染到同一尺寸纹理时 rasterizer 状态保持默认(top-left, clockwise)；如出现整幅上下颠倒，**只允许在最终 SRV 采样侧或 viewport/UV 处统一处理一次**，禁止在各 shader 内私改 V 翻转（由集成子事务统一裁定并记录到本文档附录 A）。

## 5. C++ 侧架构（DX11 实现约定）

- `ParticleSystem` 接口（particle_system.h 公有段）**不变**；GL 专属私有成员以 `#ifndef FCC_USE_DX11` 隔离，DX11 专属成员 `#ifdef FCC_USE_DX11`。
- DX11 实现文件：`particle_system_dx11.cpp`（资源/init/update/mask/lua 队列/热重载构建）+ `particle_system_dx11_render.cpp`（render 各 pass/雨/水波/FXAA/MRT/诊断回读）。
- 程序编译：统一走 `dx11CompileShader(src, entry, target, &blob)`（FNV-1a 内容寻址磁盘缓存自动生效）。shader 源经 `shaderMgr::getSource("hlsl/particle/xxx.hlsl","particles")`。
- UAV/SRV 绑定：每个 CS dispatch 前按表 2B 局部绑定；dispatch 后在进入 draw 前统一清 UAV 槽（防 SRV/UAV 冲突）。
- 常量上传：每 shader 一个 staging struct（表 2C b1），`UpdateSubresource` 到默认堆 cbuffer。
- 线程模型：粒子 update/render 在**主线程** g_dx11 immediate context 上执行（D3D11 提交开销低且顺序一致；移除 GL worker 线程/隐藏 GL 上下文/interop/PBO 像素通道）。
- 渲染目标：粒子直接渲染到自持 `ID3D11Texture2D`（RGBA8_UNORM，+可选 depth D24 + MRT 鱼水下层 L8A8→RGBA8），产出 SRV 交主循环合成；RT 尺寸逻辑（ImageArea/量化/云雾降采样）沿用 main_dx11 现有计算。
- 热重载：仿 `render::dx11CompileRenderShadersBg/Dx11AdoptRenderShaders` 模式（后台 D3DCompile 线程安全；换装在主线程）。`ReloadProgs` 换为 DX 句柄集结构。
- gen-shader-cache：Windows 端编译全部 HLSL（dx11CompileShader）+ 安装期全量暖机链 `genwarm`（#2203）——无窗口设备、编译出口建对象收驱动 DXBC→ISA JIT、插件/注入收敛泵、atlas/perlin/mesh 数据落盘、last-good 快照推进；不再生成 GL program 缓存。

## 6. 验证要求（每子事务必做）

1. **语法**：每个产出 HLSL 必须过 fxc 编译（Windows SDK `fxc /T cs_5_0|vs_5_0|ps_5_0 /E entry /I res\shaders src.hlsl`）。fxc 不可用时写最小 C++ 驱动调 D3DCompile。
2. **对拍**：转换完成的 shader 与 GLSL 原文逐段对照（结构/公式/常量字面量必须一一对应），在事务 checklist 中登记核对结论。
3. C++ 改动必须 build.bat 编译通过（MSVC 0 error；新增警告需消除）。
4. 禁止运行期行为"顺手优化"（数值、顺序、阈值一律保持）。

## 附录 A：集成期裁定记录

0. **V 方向总裁定（父事务权威版，E/F 必读）**：GL 链"GL 光栅化(y-up,row0=内容底)+readback 行翻转"≡ DX 链"D3D 光栅化(top-left,row0=内容顶)直出"——两条链**最终像素 buffer 均顶行在前**。推论：
   - A/B/C 翻译的 shader **不需要任何 y-flip**（gl_Position.y 原样保留即与 GL 视觉一致）；
   - FXAA/全屏 blit 类内嵌 VS（GL 直通语义 vUV=p）在 D3D 坐标系下采样会垂直翻转，**必须局部修正**（如 vUV.y=1-...）——E 已独立推出此结论，正确；
   - **F 集成时**：main_dx11 对粒子 RT 的消费路径不得沿用 GL-interop/PBO 纹理的 flipY 假设（DX 原生纹理直通无需翻转）。

1. **NDC z 域**（G 落地）：GL z∈[-1,1] → D3D z∈[0,1]，由 CPU 侧单点 zFix 矩阵（m[10]=0.5, m[14]=0.5）左乘 VP 完成，shader 内零改动。粒子/场景渲染凡涉及投影矩阵处同此约定。
2. **绕向**（G 落地）：`FrontCounterClockwise=FALSE` + 背面剔除 ≡ GL 默认 CCW+cullBack（y 翻转恰好抵消）。
3. **CPU→GPU 贴图上传**（G 落地）：逐 mip 行翻转上传（v=0=CPU 底行=GL 同构；DX 直传会垂直镜像）。
4. **staging 回读**：DX staging 顶→底直拷 ≡ GL 底→顶回读+行翻转，逐字节同构。
5. **水波模拟**（B 落地）：PS 全屏三角 + RG32F RTV；t48=乒乓读(s0)；fs_ripple_render 背景 t33。
6. **bio 网格**（A/B 落地）：单缓冲 `RWStructuredBuffer<uint> bioBuf`，默认 u7（宏 `BIO_GRID_UAV` 可覆盖）；布局与 GL binding15 逐字节同构；访问 API=bioCellIds/bioCellInfo/bioCellSetInfo/bioOwnerAt/bioOwnerSet。
7. **采样器实测**（B 落地）：ground/water/atmos mask 与场景 RT 均 linear+clamp→s0；waterField=NEAREST 但走 Load（无需采样器）；水波 RG32F=linear+clamp→s0。
8. **数组打包**（B 落地）：int/uint 数组按 4 个/reg 打包为 int4[16]/uint4[16]，访问式 `[i>>2][i&3]`；luaSpawn/luaSetState staging 以 float4 stride=16B 视图绑定。
9. **GLSL 单标量 splat**（G 发现）：`vec3(x)` → `float3(x,x,x)`（fxc X3014 硬错误）。
10. **gpu_scene 线程模型**（G 落地）：Service worker 持模块专用 ID3D11Device（独立于 g_dx11），接口语义保真；调用方零改动。
11. **粒子 VS 直写 NDC 的 z 域**（E #2171 发现/裁定）：粒子 VS（vs_particle/vs_particle_mesh）不经 VP 矩阵、直写 gl_Position.z=depthNDC*2-1（GL NDC[-1,1]→窗口深度=depthNDC）。裁定#1的 zFix 矩阵方案不适用（无矩阵可左乘）；D3D NDC z∈[0,1] 直映射窗口深度 → HLSL 侧 `o.pos.z = depthNDC`（两文件已改），窗口深度与 GL **逐位一致**，LEQUAL/写深语义零漂移。⚠ 原样照搬 `*2-1` 会使 z_ndc<0（即世界 pos.z<1000px 的绝大多数粒子）被 D3D 近平面裁掉=整层消失。
12. **粒子域编译 flag**（父#2159转达 C(#2162)/A/C 实测裁定）：cs_physics（8.6k行巨函数，优化器非确定栈溢出）与 fs_particle / fs_particle_mesh（d3dcompiler_47 优化器内部bug "argument pulled into unrelated predicate"，/O1+ 级别均触发，C 20+二分实验+4处数学等价重构无法根治）三个 shader **必须 D3DCOMPILE_SKIP_OPTIMIZATION(0x4) 编译**（经 dx11CompileShaderEx，flags≠0 混入磁盘缓存 hash）；其余粒子 shader（vs_particle/vs_particle_mesh/其余全部CS/雨/水波/FXAA/E内嵌翻译）默认全优化。名单登记于 particle_dx11_bindings.h「§编译flag裁定」节。
13. **#2597 拆分后逐单元复测裁定**（shader-arch 分支实测，2026-11）：#2162 的 internal error 属 fs_particle_mesh **模式级**缺陷——PS 宿主 6 单元（fs_mesh_{fish,bird,insect,snow,paper,smoke}，拆到 19-98KB）OPT 仍 6/6 崩、SKIP 全绿 → fs_mesh_ 前缀整体保 SKIP（与 uber 同 flag 零回退）；VS 宿主 6 单元 OPT 全绿（35-56KB 折叠生效）；cs_emit 7 单元 OPT 全绿（原 12.79s×2 → 单单元 <1s，fish 5.84s）；cs_phys 8/9 单元 OPT 放开（cs_phys_fish 独保 SKIP，64MB 栈下深递归仍崩）。⚠前缀匹配实现坑：`strncmp(rel, "hlsl/particle/fs_mesh_", 22)` 前缀恰 22 字符，n=23 时第 23 字节比 '\0' vs 'f' 永不等 → SKIP 静默失效 → PS 宿主全走 OPT 崩（gen exit 3 阻断构建，错误文本仅在 error blob 末行）。
