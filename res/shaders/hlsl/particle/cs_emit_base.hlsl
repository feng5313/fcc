// ============================================================================
// [cs_emit_base.hlsl] 粒子出生CS公共decl (#2597 cs_emit拆分§3.1)
// 内容 = 原 cs_emit.hlsl L1-141(头注/cbuffer EmitParams/Particle/UAV/
// 水纹理+water_mask+bio_grid include/rng) + L340-373(fwAllocChild) 原样抽取;
// 鱼出生采样库(L143-339)在 cs_emit_fish_lib.hlsl(仅fish单元消费)。
// 消费宿主: cs_emit_{spark,bird,fish,snow,fire,fw,gen}.hlsl 七单元
// (旧单体 cs_emit.hlsl 保留 = FCC_EMIT_SPLIT=0 回退链/金标准对照)。
// ============================================================================
// cs_emit.glsl → HLSL (DX11 移植, 规范 docs/dx11-glsl2hlsl-spec.md)
// cs_emit — 粒子出生 CS (发射器分发/形状采样/类型初始化/鱼群水域出生/烟花分配)
// UAV 局部表(规范2B): u0=particles(GL binding=0), u1=freeList(GL binding=1),
//   u2=counters(GL binding=2), u3=emitters(GL binding=3),
//   u4=slotEpochs(GL binding=12), u5=varParams(GL binding=13);
//   u7=bioBuf(bio_grid.hlsl自带声明, GL binding=15单SSBO, 默认BIO_GRID_UAV=u7)
// 纹理(规范2A): uWaterMaskTex=t39(unit7, s0=linear+clamp), uWaterFieldTex=t41(unit9, Load直取)
// 原GLSL std140 UBO EmitUniform 字段(uint uEmitterCount,uMaxParticles,uAliveLimit,uTimeSeed;
//   float uElapsedTime)并入b1开头(字段序保持)。松散uniform全部并入b1。
// 数组uniform按规范2C "int数组4个/reg"打包: uTypeVariantCount/uTexBase为int4[16],
//   uBehaviorAlias为uint4[16]; 访问式 name[i>>2][i&3]。
// 注入点(hook=cs_variant_pick, 标记行在mid段)上下文名(供对齐): ptOrig/pt/e/pi/em/emMax/
//   typeBase/numVariants/texIdx/rnd()/particles/freeIndices/spanE +
//   counters[0].freeCount / counters[0].emitterAlive[em](GLSL裸名freeCount/emitterAlive的HLSL形态)。
//   (注释严禁出现"@LUA_INJECT:"字面 — 会被注入器判malformed告警, 见shader_manager契约)
cbuffer EmitParams : register(b1)
{
    // ── 原 EmitUniform(std140) ──
    uint  uEmitterCount;    // r0.x
    uint  uMaxParticles;    // r0.y
    uint  uAliveLimit;      // r0.z
    uint  uTimeSeed;        // r0.w
    float uElapsedTime;     // r1.x
    // ── 水面线框mask (鱼群出生rejection; 活动域限制在cs_physics同源实现)
    //    — CPU bindWaterMaskUniforms每帧写入, TEXTURE7 ──
    float uWaterMaskActive; // r1.y  1=水面线框mask激活
    int   uWaterMaskUvLocal;// r1.z  ImageArea模式: FBO即图片矩形
    int   uPhysRange;       // r1.w  物理CS扫描窗口 (=csRange): 弹出候选边界
    float2 uWaterMaskScreen;// r2    (W,H) px
    float2 uWaterMaskCosSin;// r3    旋转cos/sin
    float2 uWaterMaskCenter;// r4    mask中心(屏幕px, y向下)
    float2 uWaterMaskDisp;  // r5    mask显示尺寸px
    float2 uFishPerspSpan;  // r6    水域纵向范围(mask局部v域[top,bot], 全图水域=[0,1])
                             //      — 出生z限带(f0 z带同源; CPU每帧emit dispatch前上传, L4359)
    float2 uWaterFieldInfo; // r7    (场分辨率, 有水1/无水0)
    float2 _pad0;           // r8
    float4 uFishMaskRect;   // r9    mask矩形鱼域坐标单源 — 同cs_physics.glsl头注。
                             //      (鱼域px↔世界域换算仅"图居中+RT==AABB"时成立,
                             //       缩放(图心偏移+RT封顶/量化)即错位)
                             //      (cx,cy,hw,hh) 鱼域坐标, y上
    float4 uOceanAlignA;    // r10   #9954 海洋3D对齐 (A=开关/camH/k m-per-px/cPx; B=horizonV/fovV/aspect/波高m)
    float4 uOceanAlignB;    // r11   — 叶族出生落点反推的逆投影消费(与cs_physics decl_env_water同源; CPU上传)
    // ── 动态变体系统 ──
    int  uDynTexBase;       // r12.x 动态域槽位起点(CPU单源TEX_DYN_BASE; shader零槽位硬编码)
    int3 _pad1;             // r12.yzw
    // uTypeVariantCount[type]=随机发射变体域总数(=max(内置数, registry注册数))
    // — Lua注册的动态变体(槽位base+10..15)可被随机发射到
    // [64]=kMaxParticleTypes — 动态注册类型按原始id寻址
    int4  uTypeVariantCount[16];  // r13..r28
    // varParams[type*1024+variant*3+i](u5, 与vs/cs_physics同布局):
    // i=0 shape(mode,aspect,scale,bend) — 纸片出生aspect从SSBO读(默认=旧表)
    int4  uTexBase[16];           // r29..r44
    // 行为域别名表(动态注册类型→内置行为管线; 默认identity)
    uint4 uBehaviorAlias[16];     // r45..r60
    // ── 生物网格 (bio_grid.hlsl 消费; 出生空槽不足拒绝) ──
    float3 uBioGridMin;     // r61   网格域下界(=cs_physics同源env bounds)
    float  _p2;
    float3 uBioGridMax;     // r62   网格域上界
    float  _p3;
    float3 uBioDim;         // r63   每轴格数(nx,ny,nz) #9361 长宽比维度
    float  _p4;
    float4 uBioGrid;        // r64   x=enable(1=开) y=predation z=悬殊槽位倍率 w=eatScale
    float4 uFlowSpawn;      // r65   #2210 水流源头出生: xy=源点(屏幕px, mask
                             //      矩形沿逆流向边中点内缩0.9), zw=屏幕流向单位
                             //      (y向下系; 模0=未激活, CPU海洋+flow>0才填)
    float4 uEmitImgBounds;  // r66   #2336 图片内容域中心xy/半宽高zw(世界px,
                             //      imgContentRect_单源; zw≤1=不可用)
    float4 uBirdGridEm;     // r67   #2327 v13 鸟格出生检查: xyz=格数(nx,ny,nz),
                             //      w=鸟格区基址(uint偏移, 与physics
                             //      uBirdGridB.w同源; bioBuf单UAV直读)
    float4 uBirdGridEmOrg;  // r68   #2327 v17: xyz=鸟格盒下角(与physics
                             //      uBirdGridB.xyz同源), w=格步px(与uBirdGridA.w同源)
    float4 uGlobalWind;     // r66   全局风(粒子面板风废除): xy=等效向量
                             //      (微风+声浪换算; 叶族出生漂移/逆风侧图外
                             //      出生方向源), z=全局湍流
    // #12296 per-type渲染尺寸缩放(动态mesh域id≥18出生psize乘数 —
    // 器物=5: 面板默认10≈50px@1080; 未注册槽=1.0恒等;
    // 与cs_physics b1同源CPU上传)
    float4 uTypeSizeScale4[16]; // r69.. float[64]扁平: uTypeSizeScaleEM(i)
    float4 uWorldScaleE;        // #2720 世界尺度(cs_emit镜像): x=k(图片渲染高/1000)
                                 // — 雪雹出生坠速×k(与cs_physics b2同源CPU直传)
    // #3483 3D物体浮力密度表(cs_emit镜像, 同cs_physics uTypeDensity4单源) —
    // 器物出生落点反推门控: 声明密度(>0)=待落水刚体(与c2浮力块同判据, 按原始id)
    float4 uTypeDensity4[16];   // r86.. float[64]扁平: uTypeDensityEM(i)
}
float uTypeSizeScaleEM(uint i){ return uTypeSizeScale4[i >> 2][i & 3]; }
float uTypeDensityEM(uint i){ return uTypeDensity4[i >> 2][i & 3]; }
// 等价 C++ struct (particle_dx11_bindings.h 收录):
// struct alignas(16) EmitParams {
//     uint32_t emitterCount; uint32_t maxParticles;             // r0
//     uint32_t aliveLimit; uint32_t timeSeed;
//     float elapsedTime; float waterMaskActive;                 // r1
//     int waterMaskUvLocal; int physRange;
//     float waterMaskScreen[2]; float waterMaskCosSin[2];       // r2..r3 (各1reg)
//     float waterMaskCenter[2]; float waterMaskDisp[2];         // r4..r5
//     float fishPerspSpan[2]; float waterFieldInfo[2];          // r6..r7
//     float pad0[2];                                            // r8
//     float fishMaskRect[4];                                    // r9
//     float oceanAlignA[4]; float oceanAlignB[4];               // r10..r11
//     int dynTexBase; int pad1[3];                              // r12
//     int32_t typeVariantCount[64];                             // r13..r28 (4个/reg)
//     int32_t texBase[64];                                      // r29..r44
//     uint32_t behaviorAlias[64];                               // r45..r60
//     float bioGridMin[3]; float p2;                            // r61
//     float bioGridMax[3]; float p3;                            // r62
//     float bioDim[3]; float p4;                                // r63
//     float bioGrid[4];                                         // r64
//     float flowSpawn[4];                                       // r65 (#2210 水流源头出生)
// };
// 粒子核心结构单一真源(#3113): 布局探针+CPU侧static_assert双侧锁定
#include "hlsl/particle/common/decl_structs.hlsl"
RWStructuredBuffer<Particle> particles : register(u0);   // ParticleBuffer(GL binding=0)
RWStructuredBuffer<uint> freeIndices : register(u1);     // FreeList(GL binding=1)
// 每槽epoch — 安全环抢索取bump+槽主写回比对(详见cs_physics.glsl)
RWStructuredBuffer<uint> slotEpoch : register(u4);       // SlotEpochs(GL binding=12)
struct EmitCounters {
    uint freeCount; uint aliveCount; uint emitterAlive[64]; uint fwSfx[4]; uint fwRing;
    uint fwKindAlive[10];
    uint maxLiveSlot;   // [81] 本帧新分配槽索引atomicMax — 窗口回落安全下限
                        // (与cs_defrag同槽; defrag帧首记活/待回收, emit帧末记新分配)
    uint liveCount;     // [82] 真活数(cs_defrag产出, 本CS不读写)
    uint bioStats[5];   // [83..87] bio统计/解散截止(物理CS维护, 占位对齐)
    uint leadFish[414]; // [88..501] 头鱼槽(占位对齐)
    uint freeCursor;    // [502] #2540头弹消费游标 — defrag升序入栈+头弹=低索引
                        // 优先复用→分配聚集低位→窗口回落; pop时++, >=freeCount=弹尽;
                        // freeCount不再被pop递减(纯入栈计数), CPU帧首清零
};
RWStructuredBuffer<EmitCounters> counters : register(u2);   // Counters(GL binding=2)
// EmitterGPU 单一真源(#3113, 已由上方 decl_structs.hlsl 引入)
RWStructuredBuffer<EmitterGPU> emitters : register(u3);   // EmitterBuffer(GL binding=3)
RWStructuredBuffer<float4> varParams : register(u5);      // VariantParams(GL binding=13)

// 最近水点场(TEXTURE8, CPU BFS预计算) — 出生水域采样单源化
// 水面mask采样公共库: maskLocal19/waterMaskAt/waterFieldAt (与cs_physics
// 同源统一; 依赖的uniform已在上方b1声明, y取反语义等价性见water_mask.hlsl头注)
Texture2D uWaterMaskTex : register(t39);   // TEXTURE7
Texture2D uWaterFieldTex : register(t41);  // TEXTURE8
SamplerState s0 : register(s0); // linear + clamp (waterMaskAt SampleLevel)
SamplerState s1 : register(s1); // point + clamp (waterField GL侧NEAREST; 走Load不实际消费)
#include "hlsl/common/water_mask.hlsl"

// 生物粒子空间管理系统 — 出生空槽不足拒绝(网格槽位由
// cs_physics首帧claim): 覆盖格集(≤2格)任一空槽数<该鱼每格槽位nSlot → 重投
// (与水域rejection同构); 全败不出生(配额归还下帧重试)。避免新生儿扎堆满格
// (分离力疏散负担+gridless计数)。
// (bioBuf自动声明于u7, GL binding=15单SSBO)
#include "hlsl/common/bio_grid.hlsl"

static uint rngState;
uint xs(){ rngState ^= rngState << 13; rngState ^= rngState >> 17; rngState ^= rngState << 5; return rngState; }
float rnd(){ return float(xs()) / 4294967296.0; }

// 安全环抢 — freeList弹尽(窗口饥饿)时
// 回收普通拖尾(严格1.5<phase<2.4, 绝不抢crackle 2.5/2.6让其活到终结, 不抢配额2.9)。
// epoch协议防撕裂: atomicCompSwap(slotEpoch→+1)索取, cs_physics槽主帧首快照
// 比对≠即放弃写回 (emit与physics顺序dispatch, 无同帧并发写)。
bool fwAllocChild(out uint ti){
    uint span = max(uint(uPhysRange), 512u);
    for(int t=0;t<8;t++){
        uint pc;   // #2540头弹: cursor++从头取(低索引优先→窗口回落)
        InterlockedAdd(counters[0].freeCursor, 1u, pc);
        if(pc >= counters[0].freeCount) break;
        uint cand=freeIndices[pc];
        if(cand<span&&particles[cand].velLife.w<=0.0){
            InterlockedMax(counters[0].maxLiveSlot,cand); // 记录分配索引(窗口回落下限)
            ti=cand;return true;
        }
        // 陈旧条目丢弃(cursor已前进, 该条目作废)
    }
    uint base;
    InterlockedAdd(counters[0].fwRing, 1u, base);
    for(int k=0;k<64;k++){
        uint cand=(base+uint(k)*40503u+base*2654435761u)%span;
        if(particles[cand].velLife.w<=0.0)continue;
        if(uint(particles[cand].typeColor.x)!=13u)continue;
        float pw=particles[cand].extra.w;
        if(pw<=1.5||pw>=2.4)continue;
        uint ep=slotEpoch[cand];
        uint casPrev;
        InterlockedCompareExchange(slotEpoch[cand], ep, ep+1u, casPrev);
        if(casPrev!=ep)continue; // 他人已索取
        InterlockedMax(counters[0].maxLiveSlot,cand); // 记录分配索引(窗口回落下限)
        ti=cand;return true;
    }
    return false;
}
