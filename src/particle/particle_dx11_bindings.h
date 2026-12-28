#pragma once
// ============================================================================
// particle_dx11_bindings.h — 粒子系统 DX11 域寄存器绑定契约(单一登记处)
//
// 依据: docs/dx11-glsl2hlsl-spec.md 表2A(SRV全局)/2B(UAV局部)/2C(cbuffer)/
//       2D(sampler) + 第5节 C++架构。
//
// ⚠ 契约协议: 本文件与 res/shaders/hlsl/particle/*.hlsl 头部注释互为镜像。
//   子事务A/B/C按本文件布局翻译 GLSL; 若 hlsl 落地后与本文冲突,
//   **以 hlsl 实际为准并回填此处登记**(规范§2B脚注)。
//   C++ 侧(particle_system_dx11.cpp)按本文创建视图/上传常量。
//
// 布局约定(规范§2C):
//   - 每个 GLSL 标量/vec2/vec3 松散 uniform → HLSL 单个 float4 寄存器
//     (名同GL, 分量补零); C++ 侧用 F4(16B)成员对应。
//   - int/uint 标量按出现顺序 4个/寄存器 组包为 I4/U4(不足补零)。
//   - GLSL 数组 uniform(int[64]/uint[64]/vec4[8]) → 原名扁平数组,
//     长度为4的倍数(HLSL cbuffer 自动4元素/寄存器, 与C++字节一致)。
//   - b0 = Env 块(与 GL std140 EnvUBO 逐字节一致, 规范§2C)。
// ============================================================================
#include <cstdint>

namespace particles {
namespace dxb {

// ----------------------------------------------------------------------------
// 表2D — 采样器 (C++ 端 init 创建4个静态 sampler, shader 按语义选用)
// ----------------------------------------------------------------------------
enum SamplerSlot {
    kSmpLinearClamp  = 0,   // s0: linear + clamp   (mask/场景/波场采样)
    kSmpPointClamp   = 1,   // s1: point  + clamp   (texelFetch精确取cell)
    kSmpLinearWrap   = 2,   // s2: linear + wrap    (程序化纹理平铺)
    kSmpLinearMirror = 3,   // s3: linear + mirror
    kSamplerCount    = 4,
};

// ----------------------------------------------------------------------------
// 表2A — SRV 全局 t 表 (全 shader 统一, 只读)
//   缓冲(t0..t18): 与 GL SSBO binding 同号; 纹理(t32..t47): t = 32 + GL纹理单元
// ----------------------------------------------------------------------------
enum SrvSlot {
    kTParticles    = 0,   // StructuredBuffer<Pool128> 粒子池 (stride128, VS块Load取分量;
                           //   D3D11禁structured+RAW双misc标志→无stride4 float视图)
    kTFreeList     = 1,   // StructuredBuffer<uint>  (GL binding1)
    kTCounters     = 2,   // StructuredBuffer<uint>  (GL binding2)
    kTEmitters     = 3,   // StructuredBuffer<EmitterGPU> (stride224, GL binding3)
    kTMeshVerts    = 4,   // StructuredBuffer<float4> (GL binding4)
    kTMeshInfo     = 5,   // StructuredBuffer<int4> [64] (GL binding5)
    kTMeshIdx      = 6,   // StructuredBuffer<uint> (GL binding6)
    kTAliveCounter = 7,   // StructuredBuffer<uint> [4] (GL binding7)
    kTBbIdx        = 8,   // StructuredBuffer<uint> (GL binding8)
    kTHailIdx      = 9,   // StructuredBuffer<uint> (GL binding9)
    kTFishIdx      = 10,  // StructuredBuffer<uint> (GL binding10)
    kTMeshVarOff   = 11,  // StructuredBuffer<int> (GL binding11)
    kTSlotEpochs   = 12,  // StructuredBuffer<uint> (GL binding12)
    kTVarParams    = 13,  // StructuredBuffer<float4> (GL binding13)
    kTAtlasPages   = 14,  // StructuredBuffer<int> [512] (GL binding14; render消费, 子任务E)
    kTBioGrid      = 15,  // StructuredBuffer<uint> (GL binding15→UAV u7; 布局见视图契约)
    kTWaterEvents  = 16,  // StructuredBuffer<WaterEventsBuf> (UAV u6; t16槽现无消费方)
    kTLuaSpawn     = 17,  // StructuredBuffer<float4> (UAV u3; t17槽现无消费方)
    kTLuaSetState  = 18,  // StructuredBuffer<float4> (UAV u1; t18槽现无消费方)
    kTMeshSkin     = 19,  // StructuredBuffer<float4> 蒙皮 2×float4/顶点 [idx][w]
    kTMorphVB      = 20,  // StructuredBuffer<float4> morph增量流 (2×float4/顶点:
                           //   [Δpos.xyz,_][Δnor.xyz,_]; #2605 vs_morph模块)
    kTMorphInfo    = 21,  // StructuredBuffer<int4> [128] morph声明表 (A行[type]
                           //   =vbBase|-1/位图/数/wMin; B行[64+type]=4偏移)
    kTSlotNormal   = 22,  // StructuredBuffer<int> [512] #2662 槽→器物法线槽
                           //   (-1=无; fs_particle_mesh uSlotNormal, render/E)
    kTHullParams   = 23,  // StructuredBuffer<float4> [64*256] #2990 变体浮力船体
                           //   hull=(rx,yMin,yMax,rz) 局部单位包围盒(setMeshData
                           //   展平时按变体区间计算; cs_physics c2 块体浮力消费)
    // ---- 纹理: t = 32 + 原GL纹理单元 ----
    kTexFirst      = 32,
    kTAtlas        = 32,  // Texture2DArray 图集 (GL u0, render/E)
    kTSceneBg      = 33,  // Texture2D 场景背景 uSceneTex (GL u1, render/E)
    kTAtmosMask    = 34,  // Texture2D uAtmosMask (GL u2, render/E)
    kTGroundMask   = 35,  // Texture2D 雨uGroundMask (GL u3, render/E)
    kTCollisionTex = 36,  // Texture2D uCollisionTex (GL u4, physics CS像素碰撞/暗部)
    kTRippleHF     = 37,  // Texture2D uRippleHF (GL u5, mesh VS波高, render/E)
    kTBonePalette  = 38,  // Texture2D RGBA32F 骨骼矩阵 (x=槽*4+列, y=类型行)
    kTWaterMask    = 39,  // Texture2D uWaterMaskTex (t39; physics/emit/render,
                          //   消费方各自声明 — water_mask.hlsl为纯函数库零资源,
                          //   A/B协调定稿, 父事务#2159转达)
    kTOceanSurf    = 40,  // Texture2D uOceanSurfTex (#10284 波面信息图, physics CS
                           //   浮叶贴波面/随流漂移; dx11ocean::surfaceInfoSrv 桥接)
    kTWaterField   = 41,  // Texture2D uWaterFieldTex (t41; 最近水点场 —
                           //   A/B协调定稿=规范表2A条目"t41=uWaterFieldTex"采纳,
                           //   非主规则32+GL单元的t40)
    kTRippleHFPhy  = 42,  // Texture2D uRippleHFPhy (GL u9, physics CS波高采样;
                           //   t42顺延登记, 待B(#2161) hlsl落地核对回填)
    kTVsOceanSurf  = 44,  // Texture2D uOceanSurfV (VS侧波面信息图 — #11328
                           //   漂浮叶/浮力物体波峰遮挡; vs_particle/vs_particle_mesh)
    kTModelEnvRad  = 45,  // TextureCube uEnvRad (#2566 模型IBL天空辐射;
                           //   pbr_core.hlsl声明, model_ibl bake, fs_particle_mesh)
    kTModelShadow  = 46,  // Texture2D<float> uShadowMap (#2566 模型方向光
                           //   1024²深度图; pbr_core.hlsl声明, render/E caster pass)
    // ---- #2669 烟雾3D体积云 (fs_smoke_march消费; render/E每帧绑) ----
    kTSmokeField   = 47,  // Texture3D uSmokeField — 演化后密度场(ping)
    kTSmokeNoise   = 48,  // Texture3D uSmokeNoise — 天空云噪声128³(dx11sky桥接)
    kCSmokeAcc     = 49,  // StructuredBuffer<uint4> S1增量(cs_smoke_merge读)
    kCSmokeFieldSrc= 50,  // Texture3D 旧场(cs_smoke_merge平流/扩散采样)
    // ---- #3298 refine3项15: 电场槽位紧凑索引表 (cs_phys_field_list构建,
    //      species/field.hlsl消费; t51=idx列表, t52=append计数counter缓冲) ----
    kTFieldList    = 51,  // StructuredBuffer<uint> 电场粒子idx列表
    kTFieldCount   = 52,  // StructuredBuffer<uint> [1] append计数
};

// ----------------------------------------------------------------------------
// 表2B — UAV 局部 u 表 (每shader头部注释声明, ≤8; FL11 CS上限u0..u7)
//   规范§2B脚注: 移植中新发现的RW缓冲按"声明顺序续排"局部编号并在此登记。
// ----------------------------------------------------------------------------
enum : int {
    // cs_physics 9单元(#2595拆分): GL bindings 0,1,2 + 12,13,16 + 15(bioGrid续排);
    // u3=physState scratch(唯一路径, 旧单体已退役#2587; emitters→t3 SRV=kTEmitters)
    kUPhyParticles = 0, kUPhyFreeList = 1, kUPhyCounters = 2,
    kUPhyPhysState = 3,   // #2595: physState buffer(PhysStateGpu stride328方案B, fxc实测)
    kUPhySlotEpochs = 4, kUPhyVarParams = 5,
    kUPhyWaterEvents = 6, kUPhyBioGrid = 7,      // ⚠ bioGrid=续排登记(GL b15)
    // cs_emit: GL bindings 0,1,2,3,12,13 + 15(bioGrid统一u7; A/B定稿,
    //   u6预留 — 父事务#2159转达: cs_physics/cs_emit bioBuf统一@u7,
    //   宏BIO_GRID_UAV可覆盖)
    kUEmitParticles = 0, kUEmitFreeList = 1, kUEmitCounters = 2,
    kUEmitEmitters = 3, kUEmitSlotEpochs = 4, kUEmitVarParams = 5,
    kUEmitReserved6 = 6, kUEmitBioGrid = 7,
    // cs_defrag
    kUDefragParticles = 0, kUDefragFreeList = 1, kUDefragCounters = 2,
    // cs_compact
    kUCmpParticles = 0, kUCmpMeshIdx = 1, kUCmpAliveCounter = 2,
    kUCmpBbIdx = 3, kUCmpHailIdx = 4, kUCmpFishIdx = 5,
    kUCmpFlakeIdx = 6,   // #2527: 雪flake专属列表(t8 hv0-3)
    kUCmpTypeIdx = 7,    // #2597 B1: per-mesh-type四域并置(bird/insect/
                         //   paper/smoke, 域宽=typeDomStride; D3D11 CS 5_0
                         //   UAV上限8 → 单buffer+CPU段视图)
    // cs_fill_sentinel
    kUFillMeshIdx = 0, kUFillBbIdx = 1, kUFillAliveCounter = 2,
    kUFillHailIdx = 3, kUFillFishIdx = 4,
    kUFillFlakeIdx = 5,  // #2527: 雪flake专属哨兵
    kUFillTypeIdx = 6,   // #2597 B1: per-mesh-type四域并置哨兵
    // cs_mesh_sort
    kUMshSortParticles = 0, kUMshSortMeshIdx = 1, kUMshSortEmitters = 2,
    // cs_bb_sort
    kUBbSortParticles = 0, kUBbSortBbIdx = 1, kUBbSortEmitters = 2,
    // cs_lua_spawn
    kULuaSpawnParticles = 0, kULuaSpawnFreeList = 1, kULuaSpawnCounters = 2,
    kULuaSpawnStaging = 3, kULuaSpawnSlotEpochs = 4,
    // cs_lua_setstate
    kULuaSetParticles = 0, kULuaSetStaging = 1,
    // cs_lua_clear
    kULuaClrParticles = 0,
    // cs_phys_field_list (#3298 refine3项15): u0=particles(沿用phys绑定),
    // u7=append列表(临时占bioGrid槽, initialCount=0重置计数)
    kUFieldListParticles = 0, kUFieldListAppend = 7,
};

// ----------------------------------------------------------------------------
// §2B-L — Lua自注册管线(xgl域, F#2173): 独立于粒子系统管线的私有缓冲。
//   StructuredBuffer<float> stride4, binding20..23按声明序→
//   CS: RWStructuredBuffer u0..u3(UAV写) / 只读StructuredBuffer t0..t3(SRV);
//   VS/FS: StructuredBuffer t0..t3(SRV读)。
//   (同一buffer持有SRV+UAV双视图, 但单次dispatch/draw仅按shader声明槽位
//    绑其一 — D3D11禁同资源同时SRV+UAV绑定; 槽位掩码=D3DReflect实测,
//    lua_pipeline.cpp reflectStage。)
//   cbuffer: 任意布局($Globals松散uniform亦可), b寄存器=反射BindPoint,
//   uniform按name逐个定位(=GL glGetUniformLocation语义)。
// ----------------------------------------------------------------------------

// ----------------------------------------------------------------------------
// 视图类型契约 (C++按此创建 SRV/UAV; hlsl 声明须对应)
//   - 标量u32缓冲(freeList/counters/slotEpochs/meshIdx/bbIdx/hailIdx/
//     fishIdx/aliveCounter/meshVarOff/atlasPages/bioGrid):
//       StructuredBuffer<uint>/RWStructuredBuffer<uint>  — stride 4
//   - 粒子池: RWStructuredBuffer<Particle> (stride128, CS写u0) +
//     StructuredBuffer<Pool128>(t0, VS块Load取分量pdF) — 同一 buffer
//     结构化视图×3(UAV+SRV+SRV), 布局见规范§3(128B=32f);
//     ⚠D3D11禁structured+RAW双misc标志(实测E_INVALIDARG)→无RAW/float视图
//   - emitters: StructuredBuffer<EmitterGPU>/RW — stride 224 (14×vec4, 规范§3)
//   - varParams / meshVerts: stride 16 (float4); meshInfo: stride 16 (int4)
//   - bioGrid (A/B定稿, 父事务#2159转达): 单缓冲
//       RWStructuredBuffer<uint> bioBuf @ cs_physics/cs_emit统一u7
//       (宏BIO_GRID_UAV可覆盖); 内存布局与GL binding15单SSBO逐字节同构:
//         bioCells区: uint cell[8] → bioBuf[c*8 + i] (i: 0..3=ids, 4..7=info)
//         owner区:   bioBuf[BIO_OWNER_BASE + idx*8 + k], BIO_OWNER_BASE=262144*8
//       总u32数 = 262144*8 + maxParticles*8 (8MB+maxParticles*32B)
//   - 混合布局缓冲(结构化整块stride, shader侧声明为准):
//       waterEvents: RWStructuredBuffer<uint> stride4
//                    ([0]=count, [4+4i]=float4 位型 iuv.xy/σ米/坑深米, 容量256)
//       luaSpawn staging: RWStructuredBuffer<float4> stride16
//                    (头16B count+pad + 2048×80B, 条目luaSpawn[5i+1..5])
//       luaSetState staging: RWStructuredBuffer<float4> stride16
//                    (头16B count+pad + 2048×48B, 条目luaSetState[3i+1..3])
// ----------------------------------------------------------------------------

// ----------------------------------------------------------------------------
// 缓冲容量常量 (与 GL init 一致)
// ----------------------------------------------------------------------------
enum : int {
    kMaxEmittersGpu   = 64,    // 发射器SSBO槽位(稳定槽位, GL init同值)
    kCounterU32       = 506,   // counters(uint): 头鱼槽414+余量(GL同值)
    kWaterEventsMax   = 256,   // 水面事件容量
    kLuaSpawnItems    = 2048,  // Lua出生staging条目
    kLuaSpawnItemF    = 20,    // 每条目float数
    kLuaSetStateItems = 2048,  // set_state staging条目
    kLuaSetStateItemF = 12,    // 每条目float数
    kAtlasPageSlots   = 512,   // 槽→页号表容量(TEX_SLOT_CAPACITY同值)
    kMaxKillEmittersCb = 64,   // uKillEmitters[64](cs_physics)
};
static_assert(kLuaSpawnItems * kLuaSpawnItemF == 2048 * 20, "staging布局");
// Counters 字段偏移 (与 GL cs_defrag/cs_physics 严格一致, 规范§3)
enum : int {
    kCFreeCount = 0, kCAliveCount = 1, kCEmitterAlive = 2,   // [2..65]
    kCFwSfx = 66,      // [66..69] mortar/lightBoom/heavyBoom/crackle
    kCFwRing = 70,
    kCFwKindAlive = 71, // [71..80]
    kCMaxLiveSlot = 81,
    kCLiveCount = 82,
    kCBioGridless = 83, kCBioBlocked = 84, kCBioEaten = 85, kCBioSlotsPeak = 86,
    kCSchoolDisband = 87, kCSchoolHeads = 88,  // [88..501] 物种×9 zone
};

// ----------------------------------------------------------------------------
// 16B 对齐基本类型 (HLSL cbuffer 寄存器镜像; 平台无关POD)
// ----------------------------------------------------------------------------
struct F4 { float x = 0, y = 0, z = 0, w = 0; };

// ----------------------------------------------------------------------------
// #2595 PhysState — 物理9单元跨帧scratch(hlsl/particle/physics/phys_state.hlsl)
// 布局=fxc列表实测紧打包(p_list.txt; float3=12B无pad/float4=16B/float2=8B/标量4B,
// 与连续成员自然衔接) — C++仅按stride建buffer不读字段, 镜像供stride断言+回读调试.
struct PhysStateGpu {
    /*   0*/ uint32_t alive;         /*   4*/ uint32_t ep0;
    /*   8*/ float pos[3];           /*  20*/ float vel[3];        /*  32*/ float accel[3];
    /*  44*/ float roll, pitch;
    /*  52*/ float rollVel, pitchVel, yawVel;
    /*  64*/ float life, initLife, size, shapeParam;
    /*  80*/ float velStep[3];       /*  92*/ float velDir[3];   /* 104*/ float speed;
    /* 108*/ float fishSteerDir2[2];
    /* 116*/ float fishSteerDirZ, fishSteerW, fishSteerOrbit;
    /* 128*/ float fishMouseCpS[2];  /* 136*/ float fishMouseAttract, fishO3;
    /* 144*/ float fishViewCe, fishViewSe;
    /* 152*/ float emWindTurb, cloudAdvDrive;
    /* 160*/ float turbFactor, typeBounce, massInv, fwStarLifeScale, sparkSpdMul;
    /* 180*/ F4 paperFA;
    /* 196*/ uint32_t sparkPin4;
    // 方案B(#2587裁定): Particle p 全量128B尾追加 — 物种/mid段swizzle写p的
    // 持久态(pitchEMA/尾摆相位/航点编码/落水时刻等~47处)经physState跨单元传递,
    // post d3:105守卫宽写落盘 ≡ 旧链单体语义
    /* 200*/ F4 p_posSize, p_velLife, p_rotation, p_angVel;
    /* 264*/ F4 p_typeColor, p_extra, p_extra2, p_extra3;
};
static_assert(sizeof(PhysStateGpu) == 328 && alignof(PhysStateGpu) == 4, "PhysState布局须=fxc实测328B(200+Particle128)");
// ----------------------------------------------------------------------------
// ⚠ 布局权威说明: 以下各 struct 的字段顺序/偏移/总大小 = **编译后DXBC反射
// 实测**(工具 temp/psD_refl.cpp + D3DReflect)。fxc采用紧打包(连续float2
// 共享一个16B寄存器、标量4个/寄存器、数组按整寄存器对齐), 与各hlsl头部
// 手写"r编号"注释多处不一致(如 decl_core.hlsl "832B=52reg"实为816B/51reg;
// cs_emit.hlsl float2逐寄存器编号实为两两共享)。按规范§2C"hlsl实际优先,
// 冲突在此登记" — 反射布局为唯一权威, hlsl注释勘误由A/B侧后续修订。
// ----------------------------------------------------------------------------

// ----------------------------------------------------------------------------
// b0 — Env 块 (cs_physics; 与 GL std140 EnvUBO 逐字段/逐字节一致, 规范§2C)
// ----------------------------------------------------------------------------
struct alignas(16) EnvParams {
    F4 uWindBase;            // +0   CPU恒0 (粒子面板无全局风; 越界回退=无风)
    F4 uWindParams;          // +16  (windScale, windTimeScale, time, viewScale)
    F4 uGround;              // +32  (groundY, groundBounce, 水花强度vfxC, 水波时长参考)
    F4 uBoundsMin;           // +48  (minX, minY, minZ, viewPivotX)
    F4 uBoundsMax;           // +64  (maxX, maxY, maxZ, viewPivotY)
    F4 uFrameParams;         // +80  (dt, csRange, viewDeltaX, viewDeltaY)
    F4 uCollision;           // +96  (0.25, 0.3, 0.7, screenW)
    F4 uCollision2;          // +112 (screenH, 雨密度vfxA, 雨丝粗细vfxB, anyPixelCollision)
    F4 uTypePhysics[17];     // +128 per type: gravity, bounce, windFactor, turbFactor
    float uTypeMass[20];     // +400 uTypeMass[type] 扁平(=GL vec4[5]同字节)
    float uTypeBuoyancy[20]; // +480 同上(昆虫vfxA/飞鸟vfxA/烟雾升腾等复用槽)
    F4 uBreezeWind;          // +560 (breezeX, 0, breezeZ深处, 0) 3D水平风#11549
    F4 uAirwaveWind;         // +576 (airwaveX, 0, airwaveZ深处, 0)
    float uTypeWindScale[36];// +592 [type*2]=breezeScale, [type*2+1]=airwaveScale
    F4 uMouse;               // +736 (mouseX, mouseY, 吸引激活度, 散开冲量)
    F4 uMouseRadiusScale;    // +752 x=半径倍率
    F4 uViewScale2;          // +768 x=viewScaleY(RT高比例)
    F4 uImgContent;          // +784 图片内容矩形(居中世界系min.xy+size.zw)
    F4 uScreenRT;            // +800 (RT宽, RT高, 0, 0)
    F4 uGlobalWind;          // +816 全局风(粒子面板风废除): xy=等效向量
                             //      (微风+声浪换算, X右Y上), z=全局湍流0~2
    F4 uMouseTrail[8];       // +832 #2483 鼠标轨迹环(泡泡/气球b2b_pop连续轨迹):
                             //      xy=同uMouse域px z=有效(mouseInside) w=age秒;
                             //      主系统每帧从mousesample统一层记点, FS/无鼠标恒零
    F4 uWorldScale;          // +960 #2720 世界尺度: x=k(图片渲染高px/1000, 图片高=100m)
                             //      y=图片渲染高px(imgRectFbo_[3]单源); FS/无图=回退屏幕高
    // 声浪事件驱动(节律事件/大音量重低音事件) — 昆虫/飞鸟/鱼群 行为层消费
    F4 uSoundEvents;         // +976 (节律脉冲, 驱散脉冲, 节律事件序号, 驱散事件序号)
    F4 uSoundEvents2;        // +992 (节律共享转向 X, Z, Y(竖直), 0)
    F4 uSoundDir;            // +1008 (声浪力度方向x, 0, 声浪力度方向z深处, 节律活跃0/1)
};
static_assert(sizeof(EnvParams) == 1024, "Env=64×float4(+uSoundEvents/SoundDir尾部追加)");

// ----------------------------------------------------------------------------
// b1 — 每 shader 松散 uniform 参数块 (规范§2C; 布局=反射实测)
// ----------------------------------------------------------------------------

// cs_defrag (16B)
struct alignas(16) DefragParams {
    int32_t uDefragRange;    // +0
    int32_t uDefragBudget;   // +4 死槽入栈预算(窗口回落, 见cs_defrag头注)
    int32_t _pad0[2];        // +8
};

// cs_lua_clear (16B)
struct alignas(16) LuaClearParams {
    int32_t uMaxParticles;   // +0
    int32_t uClearType;      // +4 快照批逐type清场
    int32_t _pad0[2];        // +8
};

// cs_lua_setstate (528B)
struct alignas(16) LuaSetStateParams {
    int32_t uMaxParticles;        // +0
    int32_t _pad0[3];             // +4 (int3)
    int32_t uTypeVariantCount[64];// +16 (hlsl int4[16], 64类型)
    int32_t uTexBase[64];         // +272
};

// cs_lua_spawn (560B; 条目由 t17 staging SRV 提供)
struct alignas(16) LuaSpawnParams {
    int32_t uMaxParticles;        // +0
    int32_t uPhysRange;           // +4 出生候选边界
    int32_t uTimeSeedLS;          // +8
    int32_t _padA;                // +12
    int32_t uTypeVariantCount[64];// +16
    int32_t uTexBase[64];         // +272
    F4 uImgContent;               // +528 b1p锚点基准
    F4 uScreenRT;                 // +544
};

// cs_physics (1632B = 102 reg; 命名与GL uniform一一对应)
struct alignas(16) PhysicsParams {
    float uTypePixelCollision[64]; // +0   (hlsl float4[16]: [type]扁平)
    F4 uLuaKillTag[8];             // +256 (type,tag,mask,1+exGen/256)×8
    F4 uLuaMove[12];               // +384 4槽×3×vec4
    F4 uFishMaskRect;              // +576 (rcx,rcy,rhw,rhh) 鱼域坐标y上
    F4 uOceanAlignA;               // +592
    F4 uOceanAlignB;               // +608
    F4 uOceanAlignC;               // +624
    F4 uOceanAlignD;               // +640
    F4 uBioGrid;                   // +656 (enable,predation,悬殊倍率,eatScale)
    float uBioGridMin[3]; float _padB1_0; // +672
    float uBioGridMax[3]; float _padB1_1; // +688
    float uBioDim[3];    float _padB1_2;  // +704
    float uWaterMaskScreen[2];     // +720 (W,H) 世界域px
    float uWaterMaskCenter[2];     // +728 mask中心(屏幕px, y向下)
    float uWaterMaskDisp[2];       // +736 mask显示尺寸px
    float uWaterMaskCosSin[2];     // +744 旋转cos/sin
    float uWaterFieldInfo[2];      // +752 (场分辨率, 有水1/0)
    float uWorldScreen[2];         // +760 世界屏幕尺寸(显示空间)
    float uFishPerspSpan[2];       // +768 水域纵向范围[top,bot]
    int32_t uContactDynBase;       // +776
    int32_t uPaperVariantCount;    // +780
    float uHasSceneBg;             // +784
    float uWaterMaskActive;        // +788
    float uViewAngle;              // +792 全局回退(0俯视~1仰视)
    float uRippleHFOn;             // +796 波高场开关
    float uFishPerspT;             // +800 水波透视T(0~1)
    int32_t uWaterMaskUvLocal;     // +804 ImageArea: FBO即图片矩形
    int32_t uKillFire;             // +808 单帧脉冲
    int32_t uKillType;             // +812 -1=无
    int32_t uEmitterWindCount;     // +816 风场条目上界
    int32_t uMaxParticlesPhys;     // +820 fwAllocChild边界
    float uOceanHorizon;            // +824 #10287 海洋地平线v(-1=无效)
    float uHumidity;              // +828 (#2919)空气湿度0~1 — 电场电离(原_padB1_5垫片)
    int32_t uKillEmitters4[64];    // +832 (hlsl int4[16]) -1=空槽
    int32_t uTexBase4[64];         // +1088
    uint32_t uBehaviorAlias4[64];  // +1344
    F4 uBirdGridA;                 // +1600 #2327 v10p 鸟群直接映射网格:
    F4 uBirdGridB;                 // +1616 xyz=格数(nx,ny,nz) w=格步px
                                    //      xyz=域原点min(世界px) w=缓冲区uint基址
    float uTypeDensity[64];        // +1632 #2412 3D物体浮力: per-type密度
                                    //      (g/cm³相对水; 0=禁用浮力。hlsl
                                    //      uTypeDensity4[16] 扁平, 按原始类型id)
    float uTypeSizeScale[64];      // +1888 #12296 per-type渲染尺寸缩放
                                    //      (动态mesh域出生/摆放pin posSize.w乘数;
                                    //      内置/未注册=1.0恒等。hlsl uTypeSizeScale4[16] 扁平)
};
static_assert(sizeof(PhysicsParams) == 2144, "PhysicsParams=134reg(+sizeScale#12296)");

// cs_emit (992B = 62 reg; 原std140 EmitUniform(uint×4+float)并入r0/r1开头)
struct alignas(16) EmitParams {
    uint32_t uEmitterCount;        // +0   稳定槽位记录数(含死槽占位)
    uint32_t uMaxParticles;        // +4
    uint32_t uAliveLimit;          // +8   Σ em.maxParticles
    uint32_t uTimeSeed;            // +12
    float uElapsedTime;            // +16
    float uWaterMaskActive;        // +20
    int32_t uWaterMaskUvLocal;     // +24
    int32_t uPhysRange;            // +28  物理CS扫描窗口(=csRange)
    float uWaterMaskScreen[2];     // +32  (W,H) px
    float uWaterMaskCosSin[2];     // +40
    float uWaterMaskCenter[2];     // +48
    float uWaterMaskDisp[2];       // +56
    float uFishPerspSpan[2];      // +64
    float uWaterFieldInfo[2];     // +72
    float _pad0[2];               // +80
    float _padF4[2];              // +88 fxc行对齐垫片: 前2对float2紧打包后
                                  //     余8B, float4不可跨16B寄存器行→跳到+96
                                  //     (std140无此紧打包, GL→DX翻译陷阱;
                                  //     缺此垫片则后续全部字段-8B错位=变体表
                                  //     /texBase/alias/bioGrid全读错位数据,
                                  //     t16昆虫被变体门拒生实锤 run31探针)
    F4 uFishMaskRect;              // +96  鱼域坐标y上(同cs_physics头注)
    F4 uOceanAlignA;               // +112
    F4 uOceanAlignB;               // +128
    int32_t uDynTexBase;           // +144 动态域槽位起点(TEX_DYN_BASE)
    int32_t _pad1[3];              // +148
    int32_t uTypeVariantCount[64]; // +160
    int32_t uTexBase[64];          // +416
    uint32_t uBehaviorAlias[64];   // +672
    float uBioGridMin[3]; float _p2; // +928
    float uBioGridMax[3]; float _p3; // +944
    float uBioDim[3];    float _p4;  // +960
    F4 uBioGrid;                   // +976 (enable,predation,悬殊倍率,eatScale)
    F4 uFlowSpawn;                 // +992 #2210 水流源头出生: xy=源点(屏幕px,
                                   //      mask矩形逆流向边中点内缩0.9), zw=屏幕
                                   //      流向单位(模0=未激活; 海洋+flow>0才填)
    F4 uEmitImgBounds;             // +1008 #2336 图片内容域中心xy/半宽高zw
                                   //      (世界px, imgContentRect_单源; zw≤1=不可用)
     F4 uBirdGridEm;                // +1024 #2327 v13 鸟格出生检查: xyz=格数
                                    //      (nx,ny,nz), w=鸟格区基址(uint偏移,
                                    //      与physics uBirdGridB.w同源)
     F4 uBirdGridEmOrg;             // +1040 #2327 v17: xyz=盒下角(与physics
                                     //      uBirdGridB.xyz同源), w=格步px
     F4 uGlobalWind;                // +1056 全局风(粒子面板风废除): xy=等效向量
                                      //      (微风+声浪换算), z=全局湍流
                                      //      (叶族出生漂移/鱼洄游回退源)
      float uTypeSizeScale[64];      // +1072 #12296 per-type渲染尺寸缩放(同
                                       //      PhysicsParams; cs_emit出生psize乘数,
                                       //      动态mesh域。hlsl float4[16] 扁平)
       F4 uWorldScaleE;               // +1328 #2720 世界尺度(cs_emit镜像): x=k(图片
                                        //      渲染高px/1000) y=渲染高px; 雪雹出生坠速×k
       float uTypeDensity[64];        // +1344 #3483 3D物体浮力密度表(cs_emit镜像,
                                        //      同PhysicsParams; 器物出生落点反推门控:
                                        //      声明密度=待落水刚体。hlsl float4[16]扁平,
                                        //      按原始类型id)
};
static_assert(sizeof(EmitParams) == 1600, "EmitParams=100reg(+density#3483)");
static_assert(offsetof(EmitParams, uFishMaskRect) == 96, "fxc float4行对齐(+88垫片)");
static_assert(offsetof(EmitParams, uTypeVariantCount) == 160, "变体表@r10");
static_assert(offsetof(EmitParams, uTexBase) == 416, "texBase@r26");
static_assert(offsetof(EmitParams, uBehaviorAlias) == 672, "alias@r42");
static_assert(offsetof(EmitParams, uBioGrid) == 976, "bioGrid@r61");
static_assert(offsetof(EmitParams, uFlowSpawn) == 992, "flowSpawn@r62(#2210)");

// cs_compact (304B; 数组整寄存器对齐; #2527: +4/+8=flake变体判定参数,
// 尾部+cullRect视域剔除; 各变体tri数自由; #2597 B1: pad0→typeIdx域宽)
struct alignas(16) CompactParams {
    int32_t uScanRange;            // +0
    int32_t uFlakeTexBase;         // +4 雪flake变体基(TEX_SNOWHAIL_BASE=82)
    int32_t uFlakeVarMax;          // +8 flake变体上限(3; texIdx-base≤3=flake)
    int32_t uTypeDomStride;        // +12 typeIdx四域并置域宽(#2597 B1, =maxParticles)
    uint32_t uBehaviorAlias[64];   // +16
    float uCullRect[4];            // +272 t8视域剔除矩形(minX,minY,maxX,maxY 世界px)
    int32_t uCullOn;               // +288 1=启用
    int32_t _pad1[3];              // +292
};

// cs_mesh_sort (288B)
struct alignas(16) MeshSortParams {
    int32_t uEmitterWindCount;     // +0
    float uViewAngle;              // +4
    int32_t uCount;                // +8
    int32_t uStage;                // +12 bitonic k
    int32_t uPass;                 // +16 bitonic j
    float _pad0[3];                // +20
    uint32_t uBehaviorAlias[64];   // +32
};

// cs_bb_sort (32B; 无别名表 — bb族不查behavior)
struct alignas(16) BbSortParams {
    int32_t uEmitterWindCount;     // +0
    int32_t uCount;                // +4
    int32_t uStage;                // +8
    int32_t uPass;                 // +12
    float uViewAngle;              // +16 per-emitter视角回退
    float _pad0[3];                // +20
};

// cs_fill_sentinel (16B)
struct alignas(16) FillSentinelParams {
    int32_t uPadded;               // +0
    int32_t uMode;                 // +4 0=mesh,1=bb,2=hail,3=fish,4=flake(#2527),5..8=typeIdx四域(#2597 B1)
    int32_t uTypeDomStride;        // +8 typeIdx域宽(#2597 B1)
    int32_t _pad0;                 // +12
};

static_assert(sizeof(DefragParams) == 16, "DefragParams 16B");
static_assert(sizeof(LuaClearParams) == 16, "LuaClearParams 16B");
static_assert(sizeof(LuaSetStateParams) == 528, "LuaSetStateParams 528B");
static_assert(sizeof(LuaSpawnParams) == 560, "LuaSpawnParams 560B");
static_assert(sizeof(CompactParams) == 304, "CompactParams 304B");
static_assert(sizeof(MeshSortParams) == 288, "MeshSortParams 288B");
static_assert(sizeof(BbSortParams) == 32, "BbSortParams 32B");
static_assert(sizeof(FillSentinelParams) == 16, "FillSentinelParams 16B");

// ----------------------------------------------------------------------------
// 子任务E挂载点 (render()/雨/水波sim/FXAA/track诊断/readback):
//   渲染侧 VS/PS 的 b1/b2 参数结构体(RtParams/MeshParams/RainParams/
//   RippleParams等)由子任务E在其hlsl头部定义后追加登记到本节,
//   并与 particle_system_dx11_render.cpp 的上传结构镜像。
//   消费的SRV纹理(t32图集/t33场景/t34 atmos/t35 ground/t37 rippleHF)、
//   RT(RGBA8+D24+鱼MRT)与渲染shader句柄见 particle_system.h
//   #ifdef FCC_USE_DX11 区块 GPUResources 的 render-side 注释段。
// ----------------------------------------------------------------------------

// ----------------------------------------------------------------------------
// §2C-E — 渲染域 b1/b2 参数块 (子任务E; 布局=temp/psD_refl.exe D3DReflect
//   实测, 与各hlsl头部"等价C++ struct"注释互为印证 — fs_particle_mesh/
//   fs_particle用SKIP_OPTIMIZATION反射, 其余默认级别, 布局与优化级别无关)
// ----------------------------------------------------------------------------

// vs_particle b1 (1120B = 70 reg)
struct alignas(16) ParticleBBVSParams {
    F4 uTypeVfx[64];            // +0    per-type A/B/C/D
    F4 uOceanAlignA;            // +1024
    F4 uOceanAlignB;            // +1040
    F4 uOceanAlignC;            // +1056
    float uScreenSize[2];       // +1072
    float uTime;                // +1080
    float uFwTrail;             // +1084 烟花曳尾(vfxB)
    float uEnvWind[2];          // +1088 面板风+微风+声浪(火焰VS剪切兜底)
    float uEnvWindExt[2];       // +1096 外部风(与uEnvWind同值, GL 5893/5896)
    float uViewAngle;           // +1104
    float uFireWindFactor;      // +1108
    int32_t uSkipMeshTypes;     // +1112 0/1=quad族, 2=additive族, 3=火焰细分
    int32_t uEmitterWindCount;  // +1116
    F4 uDeformParams;           // +1120 x=deformOn(布料形变场), y=deformDiv
    F4 uDeformImgRect;          // +1134 RT域图片内容矩形归一(x,y,w,h) — 光心warp域换算
    F4 uLightDomain;            // +1152 全屏光照域: xy=全屏尺寸px, zw=图片域→屏幕域
                                //        仿射平移px(#2422: offX=图片中心-屏幕中心,
                                //        offY=屏幕中心行-图片中心行/NDC-y翻转)
    F4 uLightScale;             // +1168 xy=图片域→屏幕域缩放(AABB/RT), zw保留
                                //        (#2422 光照圈贴图片: 拖动/缩放跟随)
};
static_assert(sizeof(ParticleBBVSParams) == 1184, "ParticleBBVS=74reg(uLightScale #2422)");

// fs_particle b2 (12704B = 794 reg)
struct alignas(16) ParticleBBFSParams {
    F4 uTypeVfx[64];            // +0
    F4 uTypeLight[64];          // +1024
    F4 uTypeAniso[64];          // +2048
    F4 uTypeNormalWind[64];     // +3072
    F4 uAtlasUVs[512];          // +4096 512槽位(仅前atlasCount_个有效)
    float uLtGlow[3]; float uFieldHumidity;  // +12288 电离光晕色 + 电场空气湿度0~1(#2919)
    float uScreenSize[2]; float uTime; float _p1; // +12304
    float uEnvWind[2]; float uAtmosCenter[2];     // +12320
    float uAtmosDisp[2]; float uAtmosCosSin[2];   // +12336
    int32_t uAtlasCount; int32_t uAtmosMode; int32_t uMaskUvLocal; int32_t _p2; // +12352
    int32_t uTexBaseArr[64];    // +12368 (hlsl int4[16], 4个/reg打包)
    F4 meteorSky[5];             // +12624 dx11sky::MeteorSky
};
static_assert(sizeof(ParticleBBFSParams) == 12704, "ParticleBBFS=794reg");

// vs_particle_mesh b1 (5584B = 349 reg)
struct alignas(16) ParticleMeshVSParams {
    F4 uTypeVfx[64];            // +0
    F4 uTypeLight[64];          // +1024
    F4 uTypeAniso[64];          // +2048
    F4 uTypeNormalWind[64];     // +3072
    F4 uOceanAlignA;            // +4096
    F4 uOceanAlignB;            // +4112
    F4 uOceanAlignC;            // +4128
    F4 uRippleB;                // +4144 [水波透视vfxE, perturbance, 0, 0]
    F4 uRippleC;                // +4160 [windDirX, windDirY, windAmp, 0]
    F4 uRippleD;                // +4176 [turbAmp, windPhase, turbPhase, gustAmp]
    F4 uRippleE;                // +4192 [0, 0, active, 0]
    F4 uFishMaskRect;           // +4208 (cx,cy,hw,hh) 鱼域坐标y上
    float uScreenSize[2];       // +4224
    float uWorldScreen[2];      // +4232 世界域尺寸(透视cameraDist用, 非RT)
    float uEnvWindExt[2];       // +4240 ⚠ GL meshProgram_从不设置→恒{0,0}
    float uWaterMaskCosSin[2];  // +4248 图旋转cos/sin(同maskLocal19)
    float uFishPerspSpan[2];    // +4256 水域纵向范围[mask局部v: top,bot]
    float uTime;                // +4264
    float uViewAngle;           // +4268
    float uInsectDisplayMode;   // +4272
    float uFishCamBack;         // +4276 鱼域取景相机后移量
    int32_t uCurrentType;       // +4280 -1=按粒子type / 3=纸片 / 8=雹 / -2=鱼 / -3=不透明
    int32_t uHaloPass;          // +4284 1=光晕溢出pass(mesh放大, FS b2同步)
    int32_t uHailPassMode;      // +4288 雪雹二分: 1=flake无深度 / 2=mesh写深度
    int32_t uEmitterWindCount;  // +4292
    int32_t uDynTexBase;        // +4296 动态域槽位起点(TEX_DYN_BASE)
    int32_t _p0;                // +4300
    float uTypeWindFactorArr[64];  // +4304 (hlsl float4[16]) per-type风感度回退表
    int32_t uTexBaseArr[64];       // +4560 (hlsl int4[16])
    int32_t uBehaviorAliasArr[64]; // +4816 (hlsl uint4[16]; 字节同int4)
    int32_t uTypeDepthModeArr[64]; // +5072 (hlsl int4[16]) registry深度模式
    int32_t uTypeVariantCountArr[64]; // +5328 (hlsl int4[16])
    float uTypeDensityArr[64];     // +5584 #2412 per-type水中密度(0=禁用;
                                   //      浮力物体vUnder实际位置判定; hlsl float4[16])
    float uGlobalWind[2];          // +5840 全局风等效向量xy(微风+声浪换算;
                                   //      纸折态风驱动注入体消费)
    float _pGW[2];                 // +5848 对齐垫片
    // ---- #2566 模型方向光阴影: 光空间VP行主序(uCurrentType==-4 caster pass) ----
    F4 uShadowVP[4];               // +5856 行0..3 (行主序; 与FS b2 uShadowVP同值)
    F4 uLightNdc;                  // +5920 粒子NDC→全屏点光NDC: xy缩放 zw平移
};
static_assert(sizeof(ParticleMeshVSParams) == 5936, "ParticleMeshVS=371reg");

// fs_particle_mesh b2 (12816B = 801 reg)
struct alignas(16) ParticleMeshFSParams {
    F4 uTypeVfx[64];            // +0
    F4 uTypeLight[64];          // +1024
    F4 uTypeAniso[64];          // +2048
    F4 uTypeNormalWind[64];     // +3072
    F4 uAtlasUVs[512];          // +4096
    F4 uAniso;                  // +12288 xyz=颜色 w=强度(首emitter)
    F4 uImgRect;                // +12304 FBO像素 left,bottom,width,height
    F4 uRippleB;                // +12320
    F4 uRippleC;                // +12336
    F4 uRippleD;                // +12352
    F4 uRippleE;                // +12368
    float uLightDir[3]; float _p0;      // +12384 roll°,pitch°,强度
    float uEnvAmbient[3]; float _p1;    // +12400 全局环境光色(图片平均色)
    float uEnvAmbientCoef; float _p2[3];// +12416
    float uWeatherLight[3]; float _p3;  // +12432 昼夜/天气光照色(#10077)
    float uLtGlow[3]; float _p4;        // +12448
    float uScreenSize[2]; float uTime; float _p5; // +12464
    float uAtmosCenter[2]; float uAtmosDisp[2];   // +12480
    float uAtmosCosSin[2]; float uNormalStrength; float _p6; // +12496
    int32_t uAtlasCount; int32_t uSceneUVMode; int32_t uHasScene; int32_t uAtmosMode; // +12512
    int32_t uMaskUvLocal; int32_t uUseNormalMap; int32_t uHaloPass; int32_t uPaperDepthPass; // +12528
    int32_t uDynTexBase; int32_t _p7[3];          // +12544
    int32_t uTexBaseArr[64];    // +12560 (hlsl int4[16])
    // ---- #2566 模型IBL/阴影 (reg 801-807; HLSL尾部同序追加) ----
    F4 uModelIbl;               // +12816 [iblOn, iblStrength, specMaxLod(未用=0), -]
    F4 uShadowCtl;              // +12832 [shadowOn, shadowStrength, camDist, -]
    F4 uShadowVP[4];            // +12848 光空间VP行主序(与VS b1同值)
    F4 uSunOverride;            // +12912 [视图空间太阳方向xyz, 启用>0.5]
                                //        (sunFromWeather联动; 模型域PBR/shadow共用)
};
static_assert(sizeof(ParticleMeshFSParams) == 12928, "ParticleMeshFS=808reg(+IBL/shadow #2566)");

// vs/fs_fullscreen_rain b1 (192B = 12 reg; VS无参数, 仅PS消费)
// (#2622) 彩虹字段已剥离 → 独立fs_rainbow(RainbowParams), 雨FS回归纯雨
struct alignas(16) FullscreenRainParams {
    float uScreenSize[2]; float uTime; float uIntensity;          // +0
    float uWind[2]; float uWindFactor; float uFallSpeed;          // +16
    float uOpacity; float uDensity; float uStreak; float uSplash; // +32
    int32_t uTestMode; int32_t uHasScene; int32_t uUseGroundMask; int32_t uUseWaterMask; // +48
    float uImgCenter[2]; float uImgDisp[2];                       // +64
    float uImgCosSin[2]; float uWaterCenter[2];                   // +80
    float uWaterDisp[2]; float uWaterCosSin[2];                   // +96
    int32_t uAtmosMode; int32_t uMaskUvLocal; int32_t uUseCustomColor; int32_t _padCc; // +112
    float uAtmosCenter[2]; float uAtmosDisp[2];                   // +128
    float uAtmosCosSin[2]; float _pad0[2];                        // +144
    float uRainColor[3]; float _pad1;                             // +160
    float uWeatherLight[3]; float _pad2;                          // +176
};
static_assert(sizeof(FullscreenRainParams) == 192, "FullscreenRain=12reg(彩虹剥离#2622)");

// vs_fullscreen_rain/fs_rainbow b1 (176B = 11 reg; VS无参数, 仅PS消费)
// (#2622) 彩虹独立FS — 几何域=显示参考域(归一化): RT→显示X/Y独立仿射
// (kx≠ky时RT域正圆→显示椭圆弧) → 圆心/半径归一化传入, FS内换算显示px,
// 与UI十字参考圆(er×max(显示W,H))像素级对齐
struct alignas(16) RainbowParams {
    float uScreenSize[2]; float uDispSize[2];                     // +0 RTpx / 显示参考域px(=lightScale×RT)
    int32_t uAtmosMode; int32_t uMaskUvLocal; float _pad0[2];     // +16
    float uAtmosCenter[2]; float uAtmosDisp[2];                   // +32 RT像素(y上)
    float uAtmosCosSin[2]; float _pad1[2];                        // +48
    int32_t uRainbowCount; float _pad2[3];                        // +64 弧条数(≤4, 0=关)
    float uRainbowArc[4][4];                                      // +80 x,y=圆心归一化显示域(y上0), z=半径比例(×max(uDispSize)), w=弧占比
    float uRainbowAlpha[4];                                       // +144 峰值不透明度
    float uRainbowTheta[4];                                       // +160 中心方位角rad(π/2=正上)
};
static_assert(sizeof(RainbowParams) == 176, "Rainbow=11reg(#2622独立)");

// fs_ripple_drop b1 (16B; 单寄存器块无打包歧义)
struct alignas(16) RippleDropParams {
    float center[2]; float radius; float strength;   // [0,1]域(v向上)/长边归一
};
// fs_ripple_update b1 (16B)
struct alignas(16) RippleUpdateParams {
    float delta[2]; float _pad0[2];                  // 1/res 邻域步长
};
// fs_ripple_render b1 (16B)
struct alignas(16) RippleRenderParams {
    float delta[2]; float perturbance; float _pad0;  // 折射强度
};
// FXAA b1 (16B; E内嵌翻译shader, 非磁盘hlsl文件)
struct alignas(16) FxaaParams {
    float uInvSize[2]; float _pad0[2];               // 1/宽, 1/高
};

// ----------------------------------------------------------------------------
// #2669 烟雾3D体积云: CS/PS共用CB(b1; cs_smoke_splat/cs_smoke_merge/
// fs_smoke_march共用128B; fs_smoke_up无CB)
// ----------------------------------------------------------------------------
struct alignas(16) SmokeCloudCB {
    float uGrid[4];     // +0   xyz=体素数(nx,ny,nz), w=S1实例数上限(splat暂存)
    float uDomain[4];   // +16  xyz=域半尺寸px(wx,wy,wz), w=dt
    float uInject[4];   // +32  x=kIn注入系数, y=发射器数, z=vfxA密度, w=vfxB扩散
    float uEvolve[4];   // +48  x=风Xpx/s, y=风Ypx/s, z=升腾px/s, w=交互画笔(未用)
    float uMouse[4];    // +64  xy=鼠标世界px(未用), z=stamp数, w=动画钟s
    float uSun[4];      // +80  xyz=太阳方向(Y上), w=太阳强度
    float uSunCol[4];   // +96  rgb=太阳色, w=dayF
    float uAmb[4];      // +112 rgb=环境光色, w=闪电加成
    // (fs_smoke_march的步数/volRT尺寸经uMarch传 — 见下pad扩展)
    float uMarch[4];    // +128 x=噪声就绪, y=march步数(分级6/8/10), z=volW, w=volH
    float splats[32][4];   // +144 #2669④轨迹stamp: xyz=球心世界px, w=半径px
    float uStampAmp[8][4]; // +656 32 stamp幅(正生成/负驱散; ∝划过间距)
    float uStampCol[4];    // +784 rgb=轨迹生成色(变体自定义/经典色), w=RT半高
    float uWaterRect[2][4];// +800 仅[1].w=RT半宽(fs_smoke_march wxy像素映射);
                           // 旧#12795水面矩形/#12902七⑩水面2D高度裁烟已删
};
static_assert(sizeof(SmokeCloudCB) == 144 + 32 * 16 + 8 * 16 + 16 + 32,
              "SmokeCloud=9reg+32splats+amp+col+water(#2669)");

// ----------------------------------------------------------------------------
// §编译flag裁定 (父事务#2159转达C(#2162)最终裁定 + A/C实测; 2026-10;
// #2597拆分后逐单元复测更新 2026-11):
//   ⚠ d3dcompiler_47 优化器(/O1=LEVEL1及以上)对以下shader触发内部bug:
//     - cs_physics (8.6k行巨函数): 优化器非确定性栈溢出(A/C实测)
//     - fs_particle / fs_particle_mesh: "internal error: argument pulled
//       into unrelated predicate"(C 20+二分实验+4处数学等价重构无法根治)
//     - fs_mesh_* 6个PS宿主(#2597 B2): 同fs_particle_mesh模式级internal
//       error(b2_fxc矩阵: SKIP全绿/OPT 6/6崩 — 巨函数拆分不消解,
//       fs_particle_mesh特定代码模式触发); VS宿主6单元OPT全绿
//     - cs_phys_fish(#2595): 64MB栈下优化器深递归仍崩(rc=0x80000001),
//       SKIP路径25s/1188KB稳定
//   → 上述必须 D3DCOMPILE_SKIP_OPTIMIZATION(0x4) 编译(dx11CompileShaderEx)。
//   其余(vs_particle/vs_particle_mesh/全部其余CS/雨/水波/FXAA/E内嵌)默认
//   级别(全优化)全部通过。渲染PS非优化的掉帧风险由PS吞吐富余覆盖(实测裁定)。
//   #2597拆分成果: cs_emit 7单元OPT全绿(gen0.91/fw0.81/bird0.71/spark0.39/
//   snow0.45/fire0.43s/fish5.84s, 原12.79s×2份); cs_phys 8/9单元OPT放开
//   (产物-28%~-55%); VS渲染宿主6单元OPT全绿(0.82-1.99s, 35-56KB折叠生效,
//   uber 4.38s对照)。
//   实现: particle_system_dx11_render.cpp 定义 compileFlagsFor(relPath);
//   particle_system_dx11.cpp 的 CS编译路径与本表同步消费。
// ----------------------------------------------------------------------------
uint32_t compileFlagsFor(const char* hlslRelPath);  // relPath如"hlsl/particle/cs_physics.hlsl"

} // namespace dxb
} // namespace particles
