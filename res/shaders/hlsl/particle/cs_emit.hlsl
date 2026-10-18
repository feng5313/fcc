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
// 注入点(hook=cs_variant_pick, 标记行在L691)上下文名(供对齐): ptOrig/pt/e/pi/em/emMax/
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
}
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
struct Particle { float4 posSize, velLife, rotation, angVel, typeColor, extra, extra2, extra3; }; // extra2/extra3=扩展自定义状态槽(96B→128B)
RWStructuredBuffer<Particle> particles : register(u0);   // ParticleBuffer(GL binding=0)
RWStructuredBuffer<uint> freeIndices : register(u1);     // FreeList(GL binding=1)
// 每槽epoch — 安全环抢索取bump+槽主写回比对(详见cs_physics.glsl)
RWStructuredBuffer<uint> slotEpoch : register(u4);       // SlotEpochs(GL binding=12)
struct EmitCounters {
    uint freeCount; uint aliveCount; uint emitterAlive[64]; uint fwSfx[4]; uint fwRing;
    uint fwKindAlive[10];
    uint maxLiveSlot; // [81] 本帧新分配槽索引atomicMax — 窗口回落安全下限
                      // (与cs_defrag同槽; defrag帧首记活/待回收, emit帧末记新分配)
                      // emitterAlive为64(kMaxParticleTypes) — 少于64时发射器
                      // em≥32越界写踩fwSfx/fwRing=配额门控失效超发。
};
RWStructuredBuffer<EmitCounters> counters : register(u2);   // Counters(GL binding=2)
struct EmitterGPU {
    float4 posShape, sizeDir, velParams, typeParams, lifeParams, emitParams, extraParams, dirCone, windEnv, lightParams, anisoParams, normalWind, emitShift, viewParams;
};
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

// 出生覆盖格集是否空槽不足(域外=false不限制 — 网格只管域内)。
// lenB=渲染全长近似(psize×spScale×1.75×pxS, 物理帧按fishBioLenF精确值重算
// claim — 预检只需保守近似; 动态类型近似偏低=乐观预检, 首帧claim失败走
// gridless疏散自愈); fwdB=体轴(出生速度方向)。
float bioSpScaleE(uint fsvE){
    return (fsvE == 0u || fsvE == 5u) ? 1.00
         : (fsvE == 1u || fsvE == 6u) ? 2.60
         : (fsvE == 4u || fsvE == 8u || fsvE == 9u) ? 2.40 : 2.20;
}
bool bioBirthBlocked(float3 posB, float3 fwdB, float lenB){
    if(uBioGrid.x < 0.5) return false;
    // HLSL: 预初始化满足fxc"out数组完全初始化"检查(GLSL无此要求; 值由bioCoverCells覆写)
    uint cellsB[BIO_SEGS] = {0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
    int  nB;
    if(!bioCoverCells(posB, fwdB, lenB, cellsB, nB)) return false;
    int nCellB, nSlotB;
    bioShapeOf(lenB, nCellB, nSlotB);
    for(int i = 0; i < nB; i++)
        if(bioCellFree(cellsB[i], 0u) < nSlotB) return true;
    return false;
}
// 图内水域出生采样 — 采样域=mask矩形鱼域全域(uFishMaskRect单源)。
// ⚠ 必须定义在rnd()之后(消费rnd)。
// 首选**最近水点场**采样 — 矩形内均匀随机探针→场查询返回其最近深水点
// (分布=深水Voronoi权重: 大水域多生小水洼少生=自然; 返回点=水cell中心,
// 出生水内**数学保证**; 两级阈值随机重投命中率≈水域占比, 窄水带近似全败)。
// 场不可用(mask无水)退回两级阈值随机循环(首级>0.72深水避开岸带, 降级>0.5)。
// 采样点必须**实心水内**(waterMaskAt>0.99, 软边blur带=视觉岸线不出生):
// 场路径=多探针取场点+实心复检(场点cell中心≠实心时换探针重试,
// Voronoi自然分布保留); 全域无实心水=不出生。
// ⚠ xyOut=屏幕px(判定域); 调用方经fishPlaneY逆映射回平面出生pos.xy。
bool fishBirthWaterSample(out float2 xyOut){
    if(waterFieldOk()){
        float wWs = 2.0 * uFishMaskRect.z;
        float wHs = 2.0 * uFishMaskRect.w;
        for(int tF = 0; tF < 8; tF++){
            float2 pTry = float2(uFishMaskRect.x + (rnd() - 0.5) * wWs,
                                 uFishMaskRect.y + (rnd() - 0.5) * wHs);
            float2 pFld = waterFieldAt(pTry, true);
            if(waterMaskAt(pFld) > 0.99){ xyOut = pFld; return true; }
        }
        return false;
    }
    float wWs = 2.0 * uFishMaskRect.z;
    float wHs = 2.0 * uFishMaskRect.w;
    float cxS = uFishMaskRect.x, cyS = uFishMaskRect.y;
    for(int tR = 0; tR < 16; tR++){
        float2 pTry = float2(cxS + (rnd() - 0.5) * wWs, cyS + (rnd() - 0.5) * wHs);
        if(waterMaskAt(pTry) > 0.99){ xyOut = pTry; return true; }
    }
    return false;
}
// === #2210 水流源头出生采样 ===
// 水流激活(海洋+flowSpeed>0)时新鱼从源头带进入 — 被冲出图的鱼销毁后
// emitter自动补发到源头=生态循环闭环(源头进鱼→逆流顶水/顺流漂移→
// 出图销毁→源头再补)。源带=源点(uFlowSpawn.xy, CPU=mask矩形沿逆流向
// 边中点)沿源边(垂直流向)±0.85×投影半长 + 顺流向0~0.22×图短边; 采样
// 语义与fishBirthWaterSample同构(场收缩到最近深水点+实心0.99复检;
// 源边全旱=带内无水, 调用方fallback全域水域保活)。生物3D网格/航点/
// 锚点相对图片2D固定(#10286), 源头出生不迁移网格域。
// ⚠ xyOut=屏幕px(判定域); 调用方经fishPlaneY逆映射回平面出生pos.xy。
bool fishFlowSrcSample(out float2 xyOut){
    float2 fS = uFlowSpawn.zw;
    if(dot(fS, fS) < 0.5) return false;   // 模0=未激活(单位向量模≈1)
    fS = normalize(fS);
    float2 perp = float2(-fS.y, fS.x);
    // 源边半长=perp方向矩形投影(斜流向时对角分量)
    float eH = abs(perp.x) * uFishMaskRect.z + abs(perp.y) * uFishMaskRect.w;
    float band = 0.22 * min(uFishMaskRect.z, uFishMaskRect.w);
    for(int tQ = 0; tQ < 9; tQ++){
        float2 pQ = uFlowSpawn.xy
                  + perp * ((rnd() - 0.5) * 1.70 * eH)
                  + fS * (rnd() * band);
        if(waterFieldOk()){
            float2 pFq = waterFieldAt(pQ, true);
            if(waterMaskAt(pFq) > 0.99){ xyOut = pFq; return true; }
        } else if(waterMaskAt(pQ) > 0.99){
            xyOut = pQ; return true;
        }
    }
    return false;
}
// === 鱼出生点=生物网格随机格子(nx×ny×nz) ===
// 从网格随机取一格→格内均匀随机点(纯世界系, 与视角参数零相关), 调用方随后
// 检测水面mask。domLo/domHi=出生域盒: xy=模式水面域(mode0/5=全网格, mode1/2=
// 发射盒), z=全网格nz层(3D分布)。域盒∩网格域空=本试失败。
bool fishGridSpawn(float3 domLo, float3 domHi, out float3 pOut){
    float3 dim4 = bioDim();
    float3 csz4 = bioGridStep();
    float3 lo4 = max(domLo, uBioGridMin);
    float3 hi4 = min(domHi, uBioGridMax);
    if(any(hi4 < lo4)) return false;
    float3 kLo4 = clamp(floor((lo4 - uBioGridMin) / csz4), float3(0.0, 0.0, 0.0), dim4 - 1.0);
    float3 kHi4 = clamp(floor((hi4 - uBioGridMin) / csz4), float3(0.0, 0.0, 0.0), dim4 - 1.0);
    float3 k4 = floor(kLo4 + float3(rnd(), rnd(), rnd()) * (kHi4 - kLo4 + 1.0));
    pOut = clamp(uBioGridMin + (k4 + float3(rnd(), rnd(), rnd())) * csz4, lo4, hi4);
    return true;
}
// mode4固定位置xyr圆柱(按视角计算): 圆柱=屏幕系椭圆盘(中心=
// 发射器屏幕投影, 半径r)沿视轴拉伸。ceF=鱼camEff角(camPitch−锚90°, 与VS
// Rx同式): 俯视ceF=0→盘在水面xy(z=视轴全自由), 侧视ceF=−90°→盘在(x,z)
// 竖直面(y=视轴全自由), 斜视=斜盘(屏幕投影判定统一承载)。随机格=圆柱世界
// bbox∩网格(x∈px±r, y/z按|cos|/|sin|分摊盘半径+轴向全幅), 格内点投影盘内
// 验收(盘外换新格重投)。半径<1.5格(格量化无意义+验收率塌缩)退化柱坐标精确
// 采样(盘内(a,b)+轴向d均匀, 半径0单点线由此覆盖)。特写展台(closeup4, 锚0
// 静态展示)豁免: 平面盘+窄z带zSlab4(构图确定性)。
bool fishDiskSpawn4(float3 cn4, float rx4, float ry4, float viewA4,
                    bool closeup4, float zSlab4, out float3 pOut){
    if(closeup4){
        float a4 = rnd() * 6.2831853, r4 = sqrt(rnd());
        pOut = float3(cn4.x + cos(a4) * r4 * rx4,
                      cn4.y + sin(a4) * r4 * ry4,
                      (rnd() * 2.0 - 1.0) * zSlab4);
        return true;
    }
    float tV = clamp(viewA4, 0.0, 1.0);
    float cpA = (tV < 0.5) ? lerp(1.5708, 0.0, tV * 2.0)
                           : lerp(0.0, -1.5708, (tV - 0.5) * 2.0);
    float ceF = cpA - 1.5708;
    float cS = cos(ceF), sS = sin(ceF);
    float rMax4 = max(rx4, ry4);
    float3 dimD4 = bioDim();
    float3 csz4 = bioGridStep();
    if(rMax4 < max(csz4.x, csz4.y) * 1.5){
        // 柱坐标精确采样: 盘内(a,b)+视轴d — p=cn+a·ex+b·u+d·v
        // (u=屏幕y世界轴(0,cS,−sS), v=视轴(0,sS,cS)); d范围=轴向穿越网格域
        // 的可行区间(y/z两约束求交, 盘偏移by4计入), 区间空=贴边钳。
        float a4 = rnd() * 6.2831853, r4 = sqrt(rnd());
        float ax4 = cos(a4) * r4 * rx4, by4 = sin(a4) * r4 * ry4;
        float dLo4 = -1e9, dHi4 = 1e9;
        if(abs(sS) > 1e-4){
            float yA4 = (uBioGridMin.y - cn4.y - by4 * cS) / sS;
            float yB4 = (uBioGridMax.y - cn4.y - by4 * cS) / sS;
            dLo4 = max(dLo4, min(yA4, yB4));
            dHi4 = min(dHi4, max(yA4, yB4));
        }
        if(abs(cS) > 1e-4){
            float zA4 = (uBioGridMin.z - cn4.z + by4 * sS) / cS;
            float zB4 = (uBioGridMax.z - cn4.z + by4 * sS) / cS;
            dLo4 = max(dLo4, min(zA4, zB4));
            dHi4 = min(dHi4, max(zA4, zB4));
        }
        if(dHi4 < dLo4) dHi4 = dLo4;
        float d4 = dLo4 + rnd() * (dHi4 - dLo4);
        pOut = cn4 + float3(ax4, by4 * cS + d4 * sS, -by4 * sS + d4 * cS);
        pOut = clamp(pOut, uBioGridMin, uBioGridMax);  // 轴⊥残量(亚格)贴边
        return true;
    }
    float3 lo4, hi4;
    lo4.x = max(cn4.x - rMax4, uBioGridMin.x);
    hi4.x = min(cn4.x + rMax4, uBioGridMax.x);
    float extY4 = rMax4 * abs(cS) + (uBioGridMax.y - uBioGridMin.y) * 0.5 * abs(sS);
    float extZ4 = rMax4 * abs(sS) + (uBioGridMax.z - uBioGridMin.z) * 0.5 * abs(cS);
    lo4.y = max(cn4.y - extY4, uBioGridMin.y);
    hi4.y = min(cn4.y + extY4, uBioGridMax.y);
    lo4.z = max(cn4.z - extZ4, uBioGridMin.z);
    hi4.z = min(cn4.z + extZ4, uBioGridMax.z);
    if(any(hi4 < lo4)) return false;
    float3 kLo4 = clamp(floor((lo4 - uBioGridMin) / csz4), float3(0.0, 0.0, 0.0), dimD4 - 1.0);
    float3 kHi4 = clamp(floor((hi4 - uBioGridMin) / csz4), float3(0.0, 0.0, 0.0), dimD4 - 1.0);
    float3 k4 = floor(kLo4 + float3(rnd(), rnd(), rnd()) * (kHi4 - kLo4 + 1.0));
    float3 p4 = clamp(uBioGridMin + (k4 + float3(rnd(), rnd(), rnd())) * csz4, lo4, hi4);
    float2 d4 = float2(p4.x - cn4.x,
                       (p4.y - cn4.y) * cS - (p4.z - cn4.z) * sS)
             / max(float2(rx4, ry4), float2(1e-3, 1e-3));
    if(dot(d4, d4) > 1.0) return false;
    pOut = p4;
    return true;
}
// 深度带内随机z格(mode3洄游专用: 物理z钳带±max(|sz.z|,176)内取格, 带边半格
// 钳回 — 恒向洄游硬钳外出生=瞬跳, 故mode3不走全网格z)
float fishCellZ(float zC4, float zHalf4){
    float csz4 = bioGridStep().z;
    float lo4 = max(zC4 - zHalf4, uBioGridMin.z);
    float hi4 = min(zC4 + zHalf4, uBioGridMax.z);
    if(hi4 - lo4 <= csz4 * 0.5) return clamp(zC4, lo4, hi4);
    float dimZ4 = bioDim().z - 1.0;
    float kLo4 = clamp(floor((lo4 - uBioGridMin.z) / csz4), 0.0, dimZ4);
    float kHi4 = clamp(floor((hi4 - uBioGridMin.z) / csz4), 0.0, dimZ4);
    float k4 = floor(kLo4 + rnd() * (kHi4 - kLo4 + 1.0));
    return clamp(uBioGridMin.z + (k4 + rnd()) * csz4, lo4, hi4);
}
// #2079 出生z限带(mask场景): 水面mask判定=投影域(sy=y·ce−z·se), (y,z)
// 等值线自由度全放行 — 全网格z均匀出生会落等值线远端(z=−255实锤):
// 屏幕看在水内但3D出池, 出生后由航点z带(f0 F3)渐进拉回浪费~10s/条
// +过渡期垃圾航点。出生钳到与航点带同源带内(zBand=水域屏高半幅/|se|,
// 俯视|se|→0带=半域上限=不钳, 大水域全图span同=零回归)。调用时机=
// 出生点采样后/投影mask检查前(先钳后查, 判定与出生点3D自洽)。
float fishSpawnZBand(float zIn, float ceB, float seB){
    float gzB = max(bioGridStep().z, 1e-3);
    float zMidB = (uBioGridMin.z + uBioGridMax.z) * 0.5;
    float spanB = max(uFishPerspSpan.y - uFishPerspSpan.x, 0.02)
                * 2.0 * uFishMaskRect.w;
    float bandB = clamp(spanB * 0.5 / max(abs(seB), 0.15),
                        3.0 * gzB, (uBioGridMax.z - uBioGridMin.z) * 0.5);
    return clamp(zIn, zMidB - bandB, zMidB + bandB);
}
// 安全环抢 — freeList弹尽(窗口饥饿)时
// 回收普通拖尾(严格1.5<phase<2.4, 绝不抢crackle 2.5/2.6让其活到终结, 不抢配额2.9)。
// epoch协议防撕裂: atomicCompSwap(slotEpoch→+1)索取, cs_physics槽主帧首快照
// 比对≠即放弃写回 (emit与physics顺序dispatch, 无同帧并发写)。
bool fwAllocChild(out uint ti){
    uint span = max(uint(uPhysRange), 512u);
    for(int t=0;t<8;t++){
        uint pf;
        InterlockedAdd(counters[0].freeCount, 0xFFFFFFFFu, pf);
        if(pf==0u||pf>uMaxParticles){InterlockedAdd(counters[0].freeCount,1u);break;}
        uint cand=freeIndices[pf-1u];
        if(cand<span&&particles[cand].velLife.w<=0.0){
            InterlockedMax(counters[0].maxLiveSlot,cand); // 记录分配索引(窗口回落下限)
            ti=cand;return true;
        }
        // 陈旧条目丢弃, 不 restore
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
// spanE: 主粒子/子粒子共用的窗口限制 (与fwAllocChild同一不变量)
[numthreads(64,1,1)]
void CSMain(uint3 DTid : SV_DispatchThreadID)
{
    uint ei=DTid.x; uint acc=0; int em=-1; uint li=0;
    for(uint i=0;i<uEmitterCount;i++){uint c=uint(emitters[i].emitParams.x);if(ei<acc+c){em=int(i);li=ei-acc;break;}acc+=c;}
    if(em<0)return;
    EmitterGPU e=emitters[em];
    // 类型未就绪禁止出生 — 动态注册类型(扩展register_type)在注册完成前,
    // sidecar/面板恢复的发射器照常emit: typeParams.y基址未定(texIdx落内置槽
    // =错槽错模"坏鱼")。从源头拒绝: uTypeVariantCount[type]=registry注册
    // 变体数(内置类型恒≥1; 动态类型register_type后=注册数, 未注册=0) —
    // =0即拒生(分配配额前return, 零计算零配额占用); 注册完成后CPU上传表
    // (uploadTypeUniforms TTL≤0.3s)下一帧自动开始出生。注册后mesh上传窗口
    // (~0.5s)出生的粒子texIdx正确/VS mesh空=顶点塌缩不可见(无视觉伤害,
    // mesh就位后自然显现=鱼群渐次出现观感)。
    int tveIdx = min(int(uint(e.typeParams.x)), 63);
    if(uTypeVariantCount[tveIdx >> 2][tveIdx & 3] <= 0) return;
    // === 每发射器配额 (先于freeList, 避免全局aliveLimit回退破坏空闲栈) ===
    // velParams.x = maxParticles; 无全局和时第一个发射器会占满配额导致后续"停止发射"
    uint emMax=uint(max(e.velParams.x,0.0));
    if(emMax>0u){
        uint prevAlive;
        InterlockedAdd(counters[0].emitterAlive[em],1u,prevAlive);
        if(prevAlive>=emMax){InterlockedAdd(counters[0].emitterAlive[em],0xFFFFFFFFu);return;}
    }
    uint pi=0xFFFFFFFFu;
    // 主粒子也限制在物理CS窗口内 (与fwAllocChild同一不变量: 活粒子索引恒<窗口)
    // freeList 逆序初始化 → 窗口内死槽天然被优先弹出, 仅陈旧高索引条目被跳过
    uint spanE = max(uint(uPhysRange), 512u);
    for(int t=0;t<8;t++){
        uint prevFree;
        InterlockedAdd(counters[0].freeCount,0xFFFFFFFFu,prevFree);
        if(prevFree==0u||prevFree>uMaxParticles){
            InterlockedAdd(counters[0].freeCount,1u);
            break;
        }
        uint cand=freeIndices[prevFree-1u];
        if(cand<spanE && particles[cand].velLife.w<=0.0){ pi=cand; break; }
        // 陈旧活槽: 丢弃不清 count, 继续找下一个
    }
    if(pi>=uMaxParticles){
        if(emMax>0u)InterlockedAdd(counters[0].emitterAlive[em],0xFFFFFFFFu);
        return;
    }
    InterlockedMax(counters[0].maxLiveSlot,pi); // 主粒子分配索引 (窗口回落安全下限)
    rngState=uint(pi*2654435761u+ei*40503u+li*65521u+uTimeSeed);
    float3 pos=e.posShape.xyz; uint sh=uint(e.posShape.w); float3 sz=e.sizeDir.xyz;
    if(sh==1)pos+=float3((rnd()-0.5)*sz.x,(rnd()-0.5)*sz.y,(rnd()-0.5)*sz.z);
    else if(sh==2){float t=rnd()*6.2832,ph=acos(2.0*rnd()-1.0),r=pow(rnd(),1.0/3.0);pos+=float3(r*sin(ph)*cos(t)*sz.x,r*sin(ph)*sin(t)*sz.y,r*cos(ph)*sz.z);}
    else if(sh==3){float a=rnd()*6.2832,r=sqrt(rnd());pos+=float3(cos(a)*r*sz.x,0.0,sin(a)*r*sz.z);}
    else if(sh==5){float a=rnd()*e.dirCone.w,az=rnd()*6.2832,r=tan(a)*sz.y;pos+=float3(cos(az)*r,0.0,sin(az)*r);}
    // DiskXY — XY平面圆盘(均匀面积采样 r=sqrt(u)*R): 固定位置+半径的出生点
    else if(sh==6){float a=rnd()*6.2832,r=sqrt(rnd());pos+=float3(cos(a)*r*sz.x,sin(a)*r*sz.y,0.0);}
    float3 dir=e.dirCone.xyz; float cr=e.dirCone.w;
    if(cr>0.0){float t=rnd()*cr,ph=rnd()*6.2832;dir=normalize(dir+float3(sin(t)*cos(ph),sin(t)*sin(ph),cos(t))*0.5);}
    float sp=e.emitParams.y+(rnd()-0.5)*2.0*e.emitParams.z;
    // 昆虫飞行速度倍率 — 发射初速×flyMul (1=原生)
    // 飞鸟(type5)同乘flyMul; 且初速方向取水平随机 (dir.y=0)
    if(uint(e.typeParams.x)==16u){
        float flyMul = clamp(e.emitParams.w, 0.0, 3.0);
        sp = max(sp, 1.0) * flyMul;
    }
    // 横穿种方向传出槽(#10592): case5批hash方向 → phaseW装配extra.w(±1, 0=非横穿)
    float birdCross5 = 0.0;
    if(uint(e.typeParams.x)==5u){
        float flyMul = clamp(e.emitParams.w, 0.0, 3.0);
        sp = max(sp, 1.0) * flyMul;
        int emitMode = int(e.extraParams.x + 0.5);
        if(emitMode==3){
            // 逆风侧: 横向穿越, 初速沿 dirCone.x (CPU按风向水平分量写入)
            // 出生即3D — y/z适度扰动 (真实飞行微起伏+纵深)
            float dirX = (abs(e.dirCone.x) > 0.01) ? sign(e.dirCone.x) : 1.0;
            dir = normalize(float3(dirX, (rnd()-0.5)*0.18, (rnd()-0.5)*0.35));
            sp = max(sp, 40.0);
        } else if(sp > 0.5){
            // 真3D出生: 水平主导+适度垂直/纵深扰动 (非纯XY平面=避免2D飞行观感)
            float hAng = rnd() * 6.28318;
            dir = normalize(float3(cos(hAng), (rnd()-0.5)*0.3, (rnd()-0.5)*0.7));
        } else if(dot(dir, dir) < 0.01){
            dir = float3(1.0, 0.0, 0.0);   // 特写零方向兜底: iyv=atan(-1,0)=-π/2 头朝+X
        }
    }
    // 鱼群(type6) — 初速参照飞鸟: 真3D出生=水平主导+适度垂直/纵深扰动;
    // mode3逆风侧=初速沿dirCone.xy(逆水波风向2D单位向量,CPU写入)
    // + z扰动; 特写sp=0保留发射方向(侧影展示, CS特写块锁定朝向)
    // mode3初速与cs_physics cruiseDir3严格同源 —
    // 屏幕纵向按视角拆分世界Y/Z(cosθ/sinθ, vy保底0.35), 纯vy初速在俯视下
    // yaw无从表达=出生即侧身平移一帧起步
    // 动态类型: 同鱼初速块(flyMul/3D出生/mode3) — 行为域查表
    uint tpE = uint(e.typeParams.x);
    bool aliasE = (uBehaviorAlias[min(tpE, 63u) >> 2][min(tpE, 63u) & 3] != tpE);
    // 出生判定用视投影角(与vs/cs_physics b3修正链同源):
    // 水面鱼未动滑条(默认0.5)→俯视0; 特写展台→平视(锚0°Δ=0)。
    // 出生mask判定/场点=屏幕域(fishScrXY), Δ=0恒等。初速块/出生块共用。
    float ceE = 1.0, seE = 0.0;
    {
        float tVe = clamp(e.viewParams.x, 0.0, 1.0);
        bool wfE = e.viewParams.y > 0.5;
        bool swE = e.viewParams.w > 0.5;
        if(wfE && abs(tVe - 0.5) < 0.001) tVe = 0.0;
        if(swE) tVe = 0.5;
        float angE = (tVe < 0.5) ? lerp(1.5708, 0.0, tVe * 2.0)
                                 : lerp(0.0, -1.5708, (tVe - 0.5) * 2.0);
        float dE = angE - (swE ? 0.0 : 1.5708);
        ceE = cos(dE);
        seE = sin(dE);
    }
    if(tpE == 6u || aliasE){
        float flyMulF = clamp(e.emitParams.w, 0.0, 3.0);
        sp = max(sp, 1.0) * flyMulF;
        int emitModeF = int(e.extraParams.x + 0.5);
        // 洄游群(锁定variant9=textureIndex-typeBase==9)
        // 初速与mode3同门(fishModeE), 方向源=自身风向: windEnv.xy(顺风; 风力=0
        // 时xy=(0,0)缺失)→dirCone.xy(CPU已携带自身风向单位向量)兜底;
        // mode3方向源=dirCone.xy(逆水波风向)不变。出生即沿洄游向(零转向瞬态)
        // 仅内置type6洄游 — 动态类型own-domain(v9=真实物种)不得当洄游群
        bool mig9E = (e.extraParams.z > 0.5)
                  && (uint(max(0.0, e.typeParams.y - e.extraParams.w)) == 9u)
                  && !aliasE;
        int fishModeE = mig9E ? 3 : emitModeF;
        if(fishModeE==3){
            float2 dwF3 = (mig9E && dot(e.windEnv.xy, e.windEnv.xy) > 0.01)
                      ? e.windEnv.xy : e.dirCone.xy;
            if(dot(dwF3, dwF3) > 0.01){
                float2 d2F3 = normalize(dwF3);
                dir = normalize(float3(d2F3, (rnd()-0.5)*0.35));
            } else {
                // 回退: 水平横穿 (dirCone.xy未写入的兼容路径)
                float dirXF = (abs(e.dirCone.x) > 0.01) ? sign(e.dirCone.x) : 1.0;
                dir = normalize(float3(dirXF, (rnd()-0.5)*0.18, (rnd()-0.5)*0.35));
            }
            sp = max(sp, 40.0);
        } else if(sp > 0.5){
            float hAngF = rnd() * 6.28318;
            dir = normalize(float3(cos(hAngF), sin(hAngF), (rnd()-0.5)*0.25));
            // 出生初速朝场最近深水点±25°(窄扇保留个体差异; 宽扇含朝上
            // 分量会让出生瞬间y冲出水面)。
            // 初速大小减半(180→90px/s, 0.3s位移45px在软带35px内可被v22b
            // 拦停; 成年后seek快速恢复巡航, 视觉先缓后快=自然)。
            // mask未激活/场不可用时保持随机(无水语义不变)。
            // 场点/方向=屏幕域(视投影), 经fishScrDir3逆映射平面3D
            // (Δ=0恒等旧2D语义)。
            if(uWaterMaskActive > 0.5 && waterFieldOk()){
                float2 scrEw = fishScrXY(pos, ceE, seE);
                float2 dwE = waterFieldAt(scrEw, true) - scrEw;
                float dwL = length(dwE);
                if(dwL > 1.0){
                    float3 dw3 = fishScrDir3(dwE / dwL, ceE, seE);
                    float aW = atan2(dw3.y, dw3.x) + (rnd() - 0.5) * 0.8727;
                    dir = normalize(float3(cos(aW), sin(aW),
                                           dw3.z * 0.5 + (rnd()-0.5)*0.25));
                    sp *= 0.5;
                }
            }
        } else if(dot(dir, dir) < 0.01){
            dir = float3(1.0, 0.0, 0.0);   // 特写零方向兜底: 头朝+X侧影
        }
        // 出生域=世界系水面xy(俯视锚90°面) — 出生点或初速
        // 朝域外时收到域内并转向内侧, 全鱼统一。
        if(fishModeE != 3){
            float2 hhE = max(uWaterMaskScreen, float2(64.0, 64.0)) * 0.41;
            if(any(abs(pos.xy) > hhE))
                pos.xy = clamp(pos.xy, -hhE * 0.72, hhE * 0.72);
            float2 dxy = dir.xy;
            float dl = length(dxy);
            if(dl > 1e-4){
                float2 dn = dxy / dl;
                float rxE = 1e5, ryE = 1e5;
                if(dn.x > 1e-4) rxE = (hhE.x - pos.x) / dn.x;
                else if(dn.x < -1e-4) rxE = (-hhE.x - pos.x) / dn.x;
                if(dn.y > 1e-4) ryE = (hhE.y - pos.y) / dn.y;
                else if(dn.y < -1e-4) ryE = (-hhE.y - pos.y) / dn.y;
                if(min(rxE, ryE) < 160.0){
                    float2 inw = -pos.xy;
                    float il = length(inw);
                    dxy = (il > 8.0) ? normalize(lerp(dn, inw / il, 0.85)) : -dn;
                    dir = normalize(float3(dxy, dir.z));
                }
            }
        }
    }
    float3 vel=dir*sp;
    // 寿命禁止随机,严格=参数 — 除雨(7)/水波(14,15)/闪电(9)/
    // 烟花(13)/火星(4)五大类外, lifeParams.y方差不再消费(随机寿命不守参数值,
    // 且跨29.9无限寿命边界造成同批粒子生死混合)
    uint pt=uint(e.typeParams.x);
    // 动态类型: 行为域重映射(查表) — 全部 pt==6u 分支(尺寸钳/出生模式/
    // roll白名单/群槽)对alias类型自动生效; 变体域寻址(uTypeVariantCount/
    // own-domain texIdx)用 ptOrig(原始id, registry动态分配)
    const uint ptOrig = pt;
    if (aliasE) { uint pa = uBehaviorAlias[min(ptOrig, 63u) >> 2][min(ptOrig, 63u) & 3]; pt = pa; }
    // === #9954 叶族出生落点反推 (风主令: 叶/瓣/蒲/纸应落图片底部1/4) ===
    // 旧出生z=发射器带(strata±zHalf) → 落水线y=f(z)近似同值=只落中间一条屏线
    // (#9951落水后重采样漂移=事后爬行补救, 观感仍是先钉线)。现直接以目标落点
    // 反推发射点: 目标屏点=水域纵向带∩图底1/4(mask局部v∈[0.75,0.97], 窄水回退
    // 全span), 逆投影z*(与c2漂浮重采样同式), 出生=目标水线上方fallH — 垂直飘落
    // 命中目标(出生即摊开, 无钉线/无落水后横漂)。
    // 门控: 海洋模式+水mask激活+非特写+shape≠6(DiskXY固定位置=用户构图意图
    // 不改); 目标带8试无实心水=回退旧出生(零回归)。
    bool leafRT = false;
    float leafZT = 0.0;
    if((pt==0u||pt==1u||pt==2u||pt==3u) && uOceanAlignA.x > 0.5
       && uWaterMaskActive > 0.5 && e.viewParams.w < 0.5){
        // 发射位置门: shape6=DiskXY固定位置(UI用户构图意图不改)。
        // ⚠extraParams.x对叶族=rotationSpeed(≈3.x)非模式值 — 模式经
        // windEnv.w转发(CPU叶族分支写emitPositionMode), mode4在此补门
        if(uint(e.posShape.w) != 6u){
            // 叶mesh家族渲染角(与c2海洋块同源: 无鱼锚90°修正链)
            float tVL = clamp(e.viewParams.x, 0.0, 1.0);
            float angVL = (tVL < 0.5) ? lerp(1.5708, 0.0, tVL * 2.0)
                                      : lerp(0.0, -1.5708, (tVL - 0.5) * 2.0);
            float ceL = cos(angVL), seL = sin(angVL);
            float ceCL = (abs(ceL) < 0.15) ? ((ceL >= 0.0) ? 0.15 : -0.15) : ceL;
                // 目标v带 = 图底1/4 ∩ 水域span (带空=窄水回退全域span)
                // 上界0.92: 落点离图底留边(#9971 近底水线随漂移穿出RT底=
                // 浮叶沉屏+死循环重生跳动, c2重采样0.90同源收紧)
                float vLoL = max(uFishPerspSpan.x, 0.75);
                float vHiL = min(uFishPerspSpan.y, 0.92);
            if(vHiL - vLoL < 0.04) vLoL = uFishPerspSpan.x;
            for(int tL = 0; tL < 8; tL++){
                float vTL = lerp(vLoL, vHiL, rnd());
                float txL = uFishMaskRect.x + (rnd() - 0.5) * 2.0 * uFishMaskRect.z;
                float syL = uFishMaskRect.y + (0.5 - vTL) * 2.0 * uFishMaskRect.w;
                if(waterMaskAt(float2(txL, syL)) < 0.99) continue;  // 实心水才落
                float pcTL = (uOceanAlignB.x - vTL) * uOceanAlignB.y;
                float sTL = sin(pcTL);
                if(sTL > -0.02) continue;              // 地平线上方带无效
                float dMTL = -uOceanAlignA.y / sTL;
                float zTL = clamp(uOceanAlignA.w - dMTL / max(uOceanAlignA.z, 1e-7),
                                  -uOceanAlignA.w * 0.50, uOceanAlignA.w * 0.62);
                float yTL = (syL + zTL * seL) / ceCL;  // 落点平面y(贴线, c2钉线同源)
                // #9956 出生区域按发射位置模式 (风主令): 顶部=相机视野上方 /
                // 逆风侧=视野外侧面且风吹入图 / 全图·底部=视野内盒采样(不低于
                // 水线) / 全屏=屏幕上方外部。模式经windEnv.w转发(CPU对叶族写
                // emitPositionMode; 旧盒几何推断对RPC/扩展emitters.add自建
                // 发射器不可靠, 其盒不走applyEmitterPose可为任意几何):
                // 0=全图 1=顶部 2=底部 3=逆风侧 5=全屏(FS系统)
                float dragKL = 0.1 * lerp(0.3, 0.7, rnd());   // 翻转姿态采样
                float vTermL = sqrt(980.0 / dragKL);         // 终端坠速px/s
                float2 wAccL = e.windEnv.xy * (100.0 * max(e.extraParams.y, 0.0));
                float2 vDriftL = sign(wAccL) * sqrt(abs(wAccL) / dragKL);
                uint modeL = uint(max(e.windEnv.w, 0.0) + 0.5);
                if(modeL == 4u) continue;   // 固定位置: 用户构图意图, 不反推
                                            // (半径≤0.5时shape=Box不触发外层
                                            // shape6门控, 此处等价补门)
                bool topL = (modeL == 1u || modeL == 5u);
                bool sideL = (modeL == 3u);
                if(topL){
                    // 顶部/全屏: 相机视野上方外部带
                    pos.y = uFishMaskRect.w + 14.0
                          + rnd() * uFishMaskRect.w * 0.5;
                }else if(sideL){
                    // 逆风侧: y保留盒采样(侧面带), x由下方风吹入逻辑定
                }else{
                    // 全图/底部: 视野内盒采样, 钳不低于水线上方(防水下出生)
                    pos.y = max(pos.y, yTL + 24.0);
                }
                float tFallL = clamp((pos.y - yTL) / vTermL, 0.3, 30.0);
                if(sideL){
                    // 逆风侧: 出生=风的来向侧图外(视野外), 漂移入图命中目标;
                    // 出生深度封顶寿命内可达距离(防半路死图外), 风弱退化图内
                    float wxL = (abs(vDriftL.x) > 0.5) ? sign(vDriftL.x)
                              : (abs(e.windEnv.x) > 1e-4) ? sign(e.windEnv.x) : 0.0;
                    float outW = uFishMaskRect.z + 30.0
                               + rnd() * uFishMaskRect.z * 0.55;   // 图外带
                    float tLife = max(e.lifeParams.x * 0.8, 0.5);   // 寿命约束
                    float reachMax = abs(vDriftL.x) * tLife;        // 寿命内最大漂移
                    float depth = min(outW, reachMax * 0.85);
                    if(wxL != 0.0 && abs(vDriftL.x) > 1.0 && depth > 200.0){
                        pos.x = -wxL * depth;                       // 逆风侧图外
                        // 按需漂移时间反推出生高度(封顶寿命80%)
                        float tNeed = clamp((abs(txL - pos.x)) / abs(vDriftL.x),
                                            0.3, tLife);
                        pos.y = yTL + tNeed * vTermL;
                        tFallL = tNeed;
                    }else{
                        pos.x = txL - vDriftL.x * tFallL;           // 风弱: 图内保落点
                    }
                }else{
                    pos.x = txL - vDriftL.x * tFallL;
                }
                pos.z = zTL - vDriftL.y * tFallL;
                vel.xz *= 0.15;   // 反推=垂直飘落主导: 水平初速大幅衰减
                                  // (初速z分量×tFall会把落点冲出目标带)
                leafZT = zTL;
                leafRT = true;
                break;
            }
        }
    }
    // #9957 mode5全屏FS(无海洋对齐, 反推块被门控跳过): 叶族出生=屏幕上方
    // 外部带(盒顶上方14~+25%盒高; FS盒=整屏满幅 → 屏顶上方) — 全屏粒子
    // 从屏幕外上方飘入, 不在屏中间凭空出现
    if((pt==0u||pt==1u||pt==2u||pt==3u) && !leafRT && uOceanAlignA.x <= 0.5
       && uint(max(e.windEnv.w, 0.0) + 0.5) == 5u && e.viewParams.w < 0.5){
        float shE = abs(e.sizeDir.y);
        pos.y = shE * 0.5 + 14.0 + rnd() * shE * 0.25;
    }
    // 非反推路径: 落叶(0)/花瓣(1)/纸片(3)/火星(4) 出生z分层错开防重叠
    // (帧内黄金比例序列铺满带宽, 帧间相位随机; 特写展台跳过保构图确定性)
    if((pt==0u||pt==1u||pt==3u||pt==4u) && !leafRT){
        bool zCloseup = (em >= 0 && em < int(uEmitterCount) && emitters[em].viewParams.w > 0.5);
        if(!zCloseup){
            float zHalf = max(abs(sz.z) * 0.5, 60.0);
            float zStrata = frac(float(li) * 0.6180339887 + rnd());
            pos.z = e.posShape.z + (zStrata - 0.5) * 2.0 * zHalf;
        }
    }

    bool lifeExact=(pt!=4u && pt!=7u && pt!=9u && pt!=13u && pt!=14u && pt!=15u);
    float life = lifeExact ? max(e.lifeParams.x, 0.1)
                           : max(e.lifeParams.x+(rnd()-0.5)*2.0*e.lifeParams.y,0.1);
    float initLife=life;
    // (initialFill首批不做寿命截断: 截断会让前80%配额的粒子寿命被随机缩短,
    //  与后继粒子参数不一致; 死亡时间随机化已由 lifeVariance 提供)
    float psize=e.lifeParams.z+(rnd()-0.5)*2.0*e.lifeParams.w;
    float shapeParam=0.0, irv=0.0, ipv=0.0, iyv=0.0;
    float initPitch=0.0;
    float meteRoll = -100.0; // 流星: 首帧roll(速度方向对齐), <-99=非流星用随机roll
    // shapeParam编码: angVel.z
    // 对于叶子/花瓣: shapeParam = aspect ratio (length/width ratio, <1=长条, >1=宽圆)
    // texIdx先计算(需要用于形状参数)
    // 每种类型的实际变体数 (与纹理生成一致)
    // Leaf 10种, Petal 12种, Rain 1种, 火星10种, 飞鸟10种, 其余10种
    float numVariants = (pt==0u) ? 10.0 : (pt==1u) ? 12.0
                   : (pt==7u) ? 1.0 : 10.0;
    // 动态注册变体扩域 — uTypeVariantCount=registry注册数(≥内置),
    // Lua注册的新变体可被随机发射选中
    // 按原始类型id取域(动态类型=注册变体数)
    {
        int dvcIdx = min(int(ptOrig), 63);
        int dvc = uTypeVariantCount[dvcIdx >> 2][dvcIdx & 3];
        if (dvc > int(numVariants)) numVariants = float(dvc);
    }
    // typeBase从CPU端传入(e.extraParams.w = tp.textureIndex = TEX_xxx_BASE)
    // 不再在shader中硬编码, 避免删/增粒子类型时遗漏
    float typeBase = e.extraParams.w;
    float texIdx;
    // extraParams.z: CPU端设置 — 1=锁定变体(textureIndex>=0), 0=随机选择
    if (e.extraParams.z > 0.5) {
        // 锁定变体: 使用精确值
        texIdx = e.typeParams.y;
    } else if (pt == 13u) {
        // 烟花随机: 同时存在种类 ≤ lifeParams.w (1~10)
        uint maxK = uint(clamp(e.lifeParams.w, 1.0, 10.0));
        uint nActive = 0u;
        uint activeMask = 0u;
        for (uint k = 0u; k < 10u; k++) {
            if (counters[0].fwKindAlive[k] > 0u) { activeMask |= (1u << k); nActive++; }
        }
        uint vPick = 0u;
        if (nActive >= maxK && nActive > 0u) {
            uint pick = uint(floor(rnd() * float(nActive)));
            uint seen = 0u;
            for (uint k = 0u; k < 10u; k++) {
                if ((activeMask & (1u << k)) != 0u) {
                    if (seen == pick) { vPick = k; break; }
                    seen++;
                }
            }
        } else {
            vPick = uint(floor(rnd() * 10.0));
        }
        texIdx = e.typeParams.y + float(vPick);
    } else {
        // 随机选择变体
        texIdx = e.typeParams.y + floor(rnd()*numVariants);
        // @LUA_INJECT:cs_variant_pick
        // (扩展注入槽: 按变体存活计数+每变体上限重采样texIdx — 随机模式下
        //  每物种数量不超过其默认最大粒子数; 全满员时归还槽位/配额并中止出生。
        //  注入代码上下文: ptOrig/pt/e/pi/em/emMax/typeBase/numVariants/texIdx/rnd()/
        //  particles[]/freeCount/freeIndices/emitterAlive/spanE。未注入=本注释零行为)
    }
    // 变体号解析: texIdx 有两个合法域——
    //   ①类型域 base+variant (v0..15): 随机变体路径
    //   ②动态域 TEX_DYN_BASE+variant-10 = 167+ (variant越过内置数的 atlas槽,
    //     与 particle_textures.h variantAtlasSlot/TEX_DYN_BASE 严格同源):
    //     CPU锁定变体(emitter.textureIndex>=0)时 g.typeParams[1] 已是该值
    //     (uploadEmitterData), 不得再算
    //     texIdx-typeBase二次映射(越界槽+variant被钳15=贴图/变体号全错)。
    // own-domain优先 — 动态域类型(base≥uDynTexBase, registry分配槽段)的
    // texIdx∈[typeBase, typeBase+varDom) ⇒ variant=texIdx-typeBase 直接有效。
    // 仅内置类型域(base<uDynTexBase)的texIdx落动态域才走共享池10-15映射。
    uint variant;
    float dynBE = float(uDynTexBase);
    int ownIdx = min(int(ptOrig), 63);
    bool ownDom = (typeBase >= dynBE && texIdx >= typeBase &&
                   texIdx < typeBase + float(uTypeVariantCount[ownIdx >> 2][ownIdx & 3]));
    if(texIdx >= dynBE && !ownDom) variant = uint(texIdx - dynBE) + 10u;
    else                           variant = uint(max(0.0, texIdx - typeBase));
    // 内置槽域边界: 花瓣12(变体10/11=梅花/腊梅专属槽20/21, 随机路径
    // texIdx=base+10/11是合法内置槽), 其余类型10 — variant越过内置域
    // 才落共享动态池(锚定variant-10, 与variantAtlasSlot同源)。旧逻辑
    // 一律variant>=10即重映射, 梅花/腊梅被错误踢到空动态槽167/168
    // =贴图采空槽UV错乱。
    uint builtinDom = (pt==1u) ? 12u : 10u;
    if(variant >= builtinDom && texIdx < dynBE) texIdx = dynBE + float(variant) - 10.0;
    // === #10150 雪雹出生落点反推 (风主令: 参考落叶#9954, 3D空间粒子) ===
    // 旧出生带z≈0扁平 → 全部同深度 → 同一投影水线(z≈0线, 图片中段)齐刷刷
    // 消失。反推: 目标落点=水域∩图底1/4(叶#9954同带v[0.75,0.92], 窄水回退
    // 全span), 逆投影出生z* → 各flake落到自深度的水线: 雪落水消失/雹砸水花,
    // 天然摊开; 出生=水面矩形上方外部带(叶top同式)。落点列不做风漂预
    // 补偿: 云风漂移直接改变轨迹与落点分布(#9656顶部带同语义, 风可见)。
    // 门控: 海洋模式+水mask+非特写; 8试无有效俯仰=回退旧出生带(零回归)。
    bool precipRT = false;
    if(pt==8u && variant <= 5u && uOceanAlignA.x > 0.5
       && uWaterMaskActive > 0.5 && e.viewParams.w < 0.5
       && uint(e.posShape.w) != 6u){   // 固定位置出生盘=用户构图意图不改(叶同门)
        float tVP = clamp(e.viewParams.x, 0.0, 1.0);
        float angVP = (tVP < 0.5) ? lerp(1.5708, 0.0, tVP * 2.0)
                                  : lerp(0.0, -1.5708, (tVP - 0.5) * 2.0);
        float ceP = cos(angVP), seP = sin(angVP);
        float ceCP = (abs(ceP) < 0.15) ? ((ceP >= 0.0) ? 0.15 : -0.15) : ceP;
        float vLoP = max(uFishPerspSpan.x, 0.75);
        float vHiP = min(uFishPerspSpan.y, 0.92);
        if(vHiP - vLoP < 0.04) vLoP = uFishPerspSpan.x;
        for(int tP = 0; tP < 8; tP++){
            float vTP = lerp(vLoP, vHiP, rnd());
            float txP = uFishMaskRect.x + (rnd() - 0.5) * 2.0 * uFishMaskRect.z;
            float syP = uFishMaskRect.y + (0.5 - vTP) * 2.0 * uFishMaskRect.w;
            // 雪/雹全图宽下落(与叶不同: 叶必须落在水上漂浮, 雪雹列不限水;
            // 落点列若为陆, c2按屏位走地面分支落到图底=出图消失)
            float pcTP = (uOceanAlignB.x - vTP) * uOceanAlignB.y;
            float sTP = sin(pcTP);
            if(sTP > -0.02) continue;              // 地平线上方带无效
            float dMTP = -uOceanAlignA.y / sTP;
            float zTP = clamp(uOceanAlignA.w - dMTP / max(uOceanAlignA.z, 1e-7),
                              -uOceanAlignA.w * 0.50, uOceanAlignA.w * 0.62);
            float yTP = (syP + zTP * seP) / ceCP;  // 落点平面y(贴自深度水线)
            pos.y = uFishMaskRect.w + 14.0 + rnd() * uFishMaskRect.w * 0.5;
            pos.x = txP;
            pos.z = zTP;
            precipRT = true;
            break;
        }
    }
    switch(pt){
        case 0: { // Leaf — aspect ratio决定空气动力学行为
            static const float la[10] = {0.35,1.08,0.40,1.05,1.28,1.05,1.14,0.59,0.55,0.65};
            shapeParam = la[min(variant,9u)];
            initPitch=rnd()*3.14159; // 扁平粒子: 随机初始倾角→翻滚效果
            if(shapeParam<0.3){ // 细长叶: 偏航摆动为主, 不翻滚
                irv=(rnd()-0.5)*1.0; ipv=(rnd()-0.5)*0.5; iyv=(rnd()-0.5)*4.0;
            } else { // 宽叶: 翻滚+偏航
                irv=(rnd()-0.5)*5.0; ipv=(rnd()-0.5)*4.0; iyv=(rnd()-0.5)*2.0;
            }
            break;
        }
        case 1: { // Petal — aspect + 真实相对大小
            static const float pa[12] = {1.05,0.78,0.78,0.42,0.88,0.18,0.22,0.48,0.68,1.05,0.95,0.82};
            static const float psz[12] = {0.736,0.65,0.78,1.344,0.42,1.55,0.95,0.52,0.85,0.736,0.55,0.40};
            uint vi=min(variant,11u);
            shapeParam = pa[vi];
            psize *= psz[vi];
            initPitch=rnd()*3.14159;
            irv=(rnd()-0.5)*3.0; ipv=(rnd()-0.5)*2.0; iyv=(rnd()-0.5)*3.0;
            break;
        }
        case 2: shapeParam=0.3; initPitch=rnd()*3.14159; irv=(rnd()-0.5)*1.5; ipv=(rnd()-0.5)*1.0; iyv=(rnd()-0.5)*2.0; break;
        case 3: { // Paper: shapeParam varies by variant for mesh VS deformation
            // aspect读variantParams SSBO(默认=硬编码表; Lua改aspect即时生效于新粒子)
            float4 psh = varParams[3*48 + min(variant,15u)*3 + 0];
            shapeParam = max(psh.y, 0.05);
            // 废纸片/彩纸屑(v3揉皱..v9彩虹)出生每片大小随机
            // (0.55~1.5×, 叠加于全局size滑条; 报纸/纸巾/信纸v0-2不受影响;
            //  psize不进cs_physics → 纯视觉随机, 飘落行为仍由fallA/fallB掌控)
            if(variant >= 3u) psize *= 0.55 + rnd() * 0.95;
            initPitch=rnd()*3.14159; // 扁平粒子: 随机初始倾角
            irv=(rnd()-0.5)*8.0; ipv=(rnd()-0.5)*5.0; iyv=(rnd()-0.5)*3.0;
            break;
        }
        case 4: { // Spark: 10种发光模型, 行为按变体分化
            // 0光点 1星芒 2十字 3螺旋 4六角 5萤火虫(漂浮) 6熔滴 7电弧 8流星 9光斑(同光点)
            shapeParam = float(min(variant, 9u)); // 记录变体供CS物理variant分支
            if (variant == 5u) {
                // 萤火虫:
                // 水平慢飞 + 长寿命30±10 (火星默认3s) + size14±4 + speed90±50水平随机
                iyv = (rnd() - 0.5) * 1.0;                 // 近水平发射
                psize = 14.0 + (rnd() - 0.5) * 8.0;        // size 14±4
                life = 30.0 + (rnd() - 0.5) * 20.0;        // life 30±10
                initLife = life;
                float spd = 90.0 + (rnd() - 0.5) * 100.0;  // speed 90±50
                float angE = rnd() * 6.2831853;            // 水平面随机方向
                vel = float3(cos(angE) * spd, (rnd() - 0.5) * 40.0, (rnd() - 0.5) * 60.0);
            }
            // v9光斑行为=光点(默认发射), 无特殊分支
            // 真实流星(sv8): 陨石高速斜向划落 — 绝非普通火星的慢速漂移!
            //  - 初速 900~1600 px/s 斜向下 (倾角10°~35°)
            //  - 寿命 1.0~2.2s: 短暂划过画面即烧蚀殆尽
            //  - 头部 11~17px (VS按速度再拉伸成火球+长尾)
            //  - 水平方向: 发射域在图片内(UI锚定), dirCone.x≠0时沿进场方向
            //    (逆风侧UI设dirX=进场向), 否则随机左/右划入
            if (variant == 8u) {
                // 尊重面板「寿命」/「大小」滑条 — 面板值=均值(±20%/±15%随机)
                // (默认1.8s/12px; 用户拉大寿命/大小流星必须实时响应)
                life = max(e.lifeParams.x * (0.8 + rnd() * 0.4), 0.3);
                initLife = life;
                psize = max(e.lifeParams.z * (0.85 + rnd() * 0.3), 4.0);
                float mSpd = 900.0 + rnd() * 700.0;
                float mDirX = (abs(e.dirCone.x) > 0.01)
                                  ? sign(e.dirCone.x)
                                  : ((rnd() > 0.5) ? 1.0 : -1.0);
                float mPitch = radians(10.0 + rnd() * 25.0);
                vel = normalize(float3(mDirX * cos(mPitch), -sin(mPitch),
                                       (rnd() - 0.5) * 0.06)) * mSpd;
                iyv = 0.0; ipv = 0.0; irv = 0.0;   // 禁角速度扰动尾迹朝向
                meteRoll = atan2(-vel.x, vel.y);    // 与物理CS sv8对齐公式一致
            }
            break;
        }
        case 5: {
            // Bird: 飞鸟 — 3D飞行(真纵深/俯仰) + 翅膀扇动(VS驱动) + 鸟群编队(CS物理驱动)
            shapeParam = float(min(variant, 9u)); // 记录鸟种索引(0..9)供VS/FS/CS使用
            irv = 0.0;  // rotation.w复用为yaw方向EMA sin分量状态, 初始0 (同鱼)
            ipv = 0.0;  // angVel.x复用为yaw方向EMA cos分量, 初始0
            // 横穿种(#10592): 大雁3/白鹤4/雁阵7/火烈鸟9 全图模式默认川流横穿 —
            // 批方向hash(批周期32~48s+发射器seed): 同批同向, 前进出口销毁,
            // 新批反向图外缘随机重生(往返川流); 出生=起点侧盒外带(60~260px
            // 随机), 初速朝图内水平主导; extra.w=方向±1(0=非横穿; 鸟域空闲
            // 槽 — 鱼swimPhase/水花相位与鸟互斥, CS物理鸟块读extra.w定航向)
            {
                int bsv5 = int(min(variant, 9u));
                int emitMode5 = int(e.extraParams.x + 0.5);
                if(emitMode5 == 0 && (bsv5 == 3 || bsv5 == 4 || bsv5 == 7 || bsv5 == 9)){
                    float batchPer5 = 32.0 + frac(float(em) * 0.371) * 16.0;
                    float batchNo5 = floor(uElapsedTime / batchPer5);
                    float dirX5 = (frac(sin(batchNo5 * 12.9898 + float(em) * 78.233)
                                        * 43758.5453) > 0.5) ? 1.0 : -1.0;
                    float boxHalfX5 = abs(e.sizeDir.x) * 0.5;
                    pos.x = e.posShape.x - dirX5 * (boxHalfX5 + 60.0 + rnd() * 200.0);
                    dir = normalize(float3(dirX5, (rnd() - 0.5) * 0.18,
                                           (rnd() - 0.5) * 0.35));
                    sp = max(sp, 40.0);
                    birdCross5 = dirX5;
                }
            }
            // 出生头即对齐3D初速 — yaw公式与CS状态机/VS heading同源:
            // yaw=atan(-vx,-vz) (头(0,0,-1)经Ry(yaw)指向水平速度方向)
            iyv = atan2(-dir.x, -dir.z);
            // 鸟寿命完全遵守设置 — 顶格30=无限寿命(写1e5≈27.7h; FS生消=固定
            // 0.66s绝对时间, 无限寿命不破坏fade)。
            // 有限寿命=精确等于设置值, 禁±15%错峰(错峰由发射率控制)。
            life = clamp(life, 0.3, 30.0);
            if (life >= 29.9) life = 100000.0;
            initLife = life;
            // 发射率保真 — 无条件从边缘带发射, 不做集结门槛丢弃
            // (集结窗口仅~2.4s的门槛会让低发射率下表观出生率暴跌)。
            // 中途出生的鸟由CS侧1.6×巡航追赶: 追上则入队; 追不上=队尾散兵
            // 快速横穿不停留; 老队伍出图(oob逐个杀)时新鸟自动成为新前沿
            // → 新队伍无缝衔接。
            break;
        }
        case 6: {
            // Fish: 鱼群 — 水平巡游, yaw状态机管理朝向(同鸟/昆虫); shapeParam=fsv
            // 鱼体姿态pitch/roll由CS航迹+VS heading块处理, 禁随机翻滚
            // 动态类型: shapeParam保留原始变体号0-255(注入表按变体号
            // 索引物种参数; 内置鱼种表fsv钳0-9索引, 洄游判定=原始值9+非alias)
            shapeParam = float(min(variant, 255u));    // 记录鱼种/编队索引供VS/FS/CS
            // 出生yaw按【类型锚角】同源公式 — atan(-vx,-vz)是锚0°(平视)公式,
            // 内置鱼群(type6非alias)锚90°(俯视,水平面=屏幕xy), 须用
            // atan(-vx,dir.y); 错向出生=全群同向斜冲边缘。
            // EMA槽(irv/ipv)同步初始化为出生yaw的sin/cos → yaw状态机首帧
            // yawTgt≡yawCur零瞬态(EMA(0,0)起步atan(0,0)=0是伪目标)。
            iyv = atan2(-dir.x, dir.y);
            irv = sin(iyv); ipv = cos(iyv);
            initPitch = 0.0;
            // 单鱼寿命长 (巡游持久); 群鱼略短保持循环流动性
            // 寿命钳[0.3,30]精确遵守设置(顶格30=无限1e5, 无限寿命规则在
            // 下方lifeExact外统一处理), 不做[25,60]大寿命钳制(观感无限)。
            life = clamp(life, 0.3, 30.0);
            initLife = life;
            break;
        }
        case 7: shapeParam=0.0; break;                  // Rain: 条状billboard
        case 8: {
            // 雪雹: hv0-3雪flake(轻灵翻滚) / hv4-5冰雹(hv4随机大小) / hv6-9陨石(斜向高速入场)
            // 家族尺寸统一由VS sizeMul标定, emit侧不做家族缩放(避免双重缩放
            // 把冰雹/陨石压得过小)
            int hv=int(min(variant,9u));
            // 雪花/冰雹/陨石 初速=终端坠速(恒速落地, 无收敛段):
            // famK家族坠速表 — 与cs_physics fallTargetPx家族表严格同值(单源双写):
            //   flake0.07(112@1600) / 冰雹1.2 / 陨铁1.75 / 熔岩1.30
            //   / 星尘0.95 / 焰星2.05。出生vel=dir×sp×famK=终端坠速;
            //   cs_physics approach仅回弹风扰(起点=终点, 分级approach=坠感保留)
            float famK = (hv<=3) ? 0.07 : (hv<=5) ? 1.2
                       : (hv==6) ? 1.75 : (hv==7) ? 1.30 : (hv==8) ? 0.95 : 2.05;
            float vFall = sp * famK;
            // #10251: 天气真实坠速(米制换算本屏px/s, emitShift.w绝对通道) —
            // 出生vel=终端坠速(雪花hv0-3/冰雹hv4-5, 与b2 fallTargetPx同源)
            if(hv <= 5 && e.emitShift.w > 0.5) vFall = e.emitShift.w;
            if(hv<=3){
                psize *= lerp(0.95, 1.30, rnd());
                vel = dir * vFall;
                // 姿态偏置: 初始pitch收敛到面向相机侧(±40°), 保留yaw/roll随机+轻旋翻滚
                // (全随机0~π会导致约半数flake纯侧视→薄线不可见)
                shapeParam=0.35+rnd()*0.30; initPitch=(rnd()-0.5)*1.4;
                irv=(rnd()-0.5)*4.0; ipv=(rnd()-0.5)*3.0; iyv=(rnd()-0.5)*2.5;
            } else if(hv<=5){
                float hsz = (hv==4) ? lerp(0.65, 1.45, rnd()) : 1.10;   // 圆砾雹: 随机大小
                psize *= hsz;
                vel = dir * vFall;
                shapeParam=0.15+rnd()*0.35; initPitch=rnd()*3.14159;
                irv=(rnd()-0.5)*6.0; ipv=(rnd()-0.5)*5.0; iyv=(rnd()-0.5)*4.0;
            } else {
                // 陨石: 斜向下高速弹道 (落地触发爆裂→见cs_physics t8块)
                // 4种陨石姿态互不相同:
                //   6陨铁=狂暴翻滚(铁块乱滚) / 7熔岩核=缓慢沉稳滚落(巨岩 inertia)
                //   8幽蓝星尘=轻微漂摆(光尘悬浮) / 9金焰焰星=弹道稳定头朝前(彗星不翻滚!
                //   mesh沿-Z拉长→yaw/pitch对齐速度方向, 微进动)
                shapeParam=0.12+rnd()*0.28;
                float mAng=rnd()*6.2831853;
                float vx9=cos(mAng), vy9=-1.1-rnd()*1.3, vz9=sin(mAng);
                // 特写静态展台(viewParams.w, 同cs_physics boltStatic) → vFall=0
                // 原地展示形态+双层辉光融合本体
                if(em >= 0 && em < int(uEmitterCount) && emitters[em].viewParams.w > 0.5)
                    vFall = 0.0;
                vel=normalize(float3(vx9,vy9,vz9))*vFall;
                int hv9=int(min(variant,9u));
                if(hv9==6){                                   // 陨铁: 最狂暴
                    initPitch=rnd()*3.14159;
                    irv=(rnd()-0.5)*28.0; ipv=(rnd()-0.5)*20.0; iyv=(rnd()-0.5)*16.0;
                } else if(hv9==7){                            // 熔岩核: 沉缓
                    initPitch=rnd()*3.14159;
                    irv=(rnd()-0.5)*9.0; ipv=(rnd()-0.5)*7.0; iyv=(rnd()-0.5)*6.0;
                } else if(hv9==8){                            // 星尘: 漂摆
                    initPitch=rnd()*3.14159;
                    irv=(rnd()-0.5)*5.0; ipv=(rnd()-0.5)*4.0; iyv=(rnd()-0.5)*3.0;
                } else {                                      // 焰星: 弹道对齐
                    // 头(-Z)指向飞行方向 (与鱼/鸟heading公式同源 yaw=atan(-vx,-vz))
                    iyv = atan2(-vx9, -vz9);
                    initPitch = atan2(vy9, sqrt(vx9*vx9+vz9*vz9));
                    irv=(rnd()-0.5)*1.6; ipv=(rnd()-0.5)*1.2; // 仅微进动, 不翻滚
                }
            }
            break;
        }
        case 9: {
            // 闪电领袖: 大 billboard 画整条折线电弧
            shapeParam=float(min(variant,9u));
            psize = clamp(psize, 140.0, 520.0);
            life = lerp(0.40, 0.70, rnd());
            initLife = life;
            vel = float3(0.0, 0.0, 0.0);
            iyv = psize;
            ipv = 0.0;
            irv = 0.0;
            break;
        }
        case 10: {
            static const float fsz[10] = {1.35,0.55,0.95,1.55,0.70,0.85,0.80,1.10,0.42,1.70};
            psize *= fsz[min(variant,9u)];
            // 火焰强度 vfxA(velParams.w, 默认0.9) — 强度0→几乎无火:
            // 发射尺寸随强度坍缩 (0.9=1.0×, 0=0.15×; FS 再乘密度存在度)
            float fA = clamp(e.velParams.w / 0.9, 0.0, 1.67);
            psize *= 0.15 + 0.85 * pow(fA, 1.2);
            // 喷射方向 emitParams.w = vfxE 角度0~360°(0=上,90=右,顺时针);
            // θ持久存 angVel.w — VS 按变体旋转画布朝向(喷枪恒定/其他回正),
            // 物理CS 按变体维持喷射速度 (不再只是出射瞬间剪切)
            float jetAng = clamp(e.emitParams.w, 0.0, 360.0);
            if (e.emitParams.w <= -0.5) jetAng = 0.0; // 未初始化(-1) → 默认上
            iyv = radians(jetAng);
            uint svF = min(variant, 9u);
            if (svF == 4u) {
                // 烛火: 火苗大小约半, 根固定原地 (焰体形态/升腾全在FS/VS)
                psize *= 0.85;
                vel = float3(0.0, 0.0, 0.0);
            } else if (svF == 5u) {
                // 喷枪火焰: 大小减半, 根固定;
                // 喷射长度由VS画布拉伸(∝强度), 焰层(心/内/外)在FS
                psize *= 0.35;
                vel = float3(0.0, 0.0, 0.0);
            } else if (svF == 8u) {
                // 喷射火舌: 根固定, 长度=力度
                vel = float3(0.0, 0.0, 0.0);
            }
            shapeParam=float(svF); irv=(rnd()-0.5)*0.3; break;
        }
        case 11: shapeParam=0.0; irv=(rnd()-0.5)*0.2; break;
        case 12: shapeParam=0.0; irv=(rnd()-0.5)*0.15; break;
        case 13: {
            // lifeParams.z=弹体上限; 在 [≥75%上限, 上限] 抽, 避免 20+rand*max 抽到暗淡稀疏劣质弹
            float maxS = clamp(e.lifeParams.z, 40.0, 350.0);
            // 对齐原版 fireworks.js: size = 20 + rand * min(350, maxSize)
            // maxSize 从 20 起每发烟花 +20 (原版 this.maxSize += 20)
            // 用 elapsedTime × emitRate 近似发射次数; 5 发后 maxSize 才到 120, 后期才偶有大烟花
            float launchCount = uElapsedTime * 3.0;  // emitRate≈3/s
            // 斜坡下限对齐160 — uElapsedTime是系统全局时间, 首次选烟花时≈0;
            // CPU侧s_fwMaxSize已160起步("勿从过低起步爬出劣质头几发"),
            // GPU侧launchCount斜坡对齐同一下限(20起步的首批弹bsz仅40px=稀疏粗颗粒)
            float maxSizeCur = min(maxS, max(160.0, 20.0 + floor(launchCount) * 20.0));
            // 按既定意图 [≥75%上限, 上限] 采样 —
            // 20+rnd*max会让maxS=160时bsz中位仅100、25%概率<60px=暗淡稀疏劣质弹
            float bsz = maxSizeCur * (0.75 + rnd() * 0.25);
            bsz = clamp(bsz, 40.0, 350.0);
            psize = bsz;
            shapeParam = bsz;
            // 按模型变体映射 seed; 随机模型也走完整 10 种 (含满天星/盘龙/大椰树)
            float seedF = float(variant % 4u);
            if(variant == 4u) seedF = 6.0;      // 大椰树
            else if(variant == 5u) seedF = 4.0; // 满天星
            else if(variant == 7u) seedF = 5.0; // 盘龙升天
            iyv = seedF;
            ipv = 10.0 + rnd() * 20.0;
            irv = -9.82;
            vel = float3(0.0, 10.0 + min(bsz / 30.0, 7.0), 0.0);
            life = 20.0; initLife = 20.0;
            // 盘龙: 隐形引导壳, 持续螺旋上冲 (无迫击炮火星/无开爆)
            if(abs(seedF - 5.0) < 0.5){
                psize = 0.25;
                irv = -0.5;
                vel = float3(0.0, 12.0 + min(bsz / 40.0, 5.0), 0.0);
            }
            break;
        }
        case 14: shapeParam=0.75+rnd()*0.7; break; // Splash: 撞击强度
        case 15: shapeParam=0.65+rnd()*0.55; break; // Ripple: 扩散强度
        case 16: {
            // 昆虫: 飞行模式 — 漂浮 + 随机方向 + 翅膀扇动
            shapeParam = float(variant); // 记录变体索引供VS/FS使用
            irv = 0.0;  // rotation.w复用为朝向EMA sin分量状态, 初始0(无置信)
            ipv = 0.0;  // 不翻滚 (angVel.x复用为EMA cos分量, 初始0)
            iyv = 0.0;  // 初始朝向=0(头朝-Z正前方)。yaw持久化在angVel.w由CS状态机管理,
                        // 高速时平滑追踪速度方向, 悬停时冻结 — 禁随机初值(会悬停自旋)
            break;
        }
    }
    // 体积天气: 严格限制冲向镜头的 Z 速度/尺寸 (防遮蔽+掉帧); 雪花/闪电走 billboard
    bool isVolType = ((pt>=7u && pt<=12u) && pt!=8u && pt!=9u) || pt==14u || pt==15u;
    if(pt==6u){
        // 鱼群: 七种鱼大型化(鲨340/鲸380px), 上限与UI滑条一致800; 群鱼由VS二次缩小
        psize = clamp(psize, 10.0, 800.0);
        // 固定位置发射器(mode4): 出生=发射器屏幕XY圆盘(半径=sizeDir全量,
        // 统一半径语义=sizeX=UI圈半径; r==0→sizeDir全0→圆盘退化=出生点
        // (x,y)单点, 活动域全图)
        // + 对称深度带(与CS z独立深度带max(esz.z,220px)匹配)
        int emModeS = int(emitters[em].extraParams.x + 0.5);
        // 洄游群(variant9)出生与mode3全parity — 有效模式
        // 恒mode3(全水域均匀采样铺满各自洄游线), 真实emitter mode不再分流出生
        // (mode4圆盘/mode2底部盒出生会把种群捆在发射域小团, 与洄游语义冲突)
        // 动态类型own-domain(v9=真实物种槽)豁免洄游重映射
        int fishModeS = (variant == 9u && !aliasE) ? 3 : emModeS;
        // 出生预检参数 — 渲染全长近似(psize×spScale×1.75×pxS, 动态
        // alias类型spScale=9槽2.40同物理端clamp(shapeParam,0,9)) + 体轴(出生速度方向)
        float bioLenE = psize * bioSpScaleE(aliasE ? 9u : variant) * 1.75
                      * (max(uWaterMaskScreen.x, uWaterMaskScreen.y) / 1080.0);
        float3  bioFwdE = (length(vel) > 1e-3) ? normalize(vel) : float3(1.0, 0.0, 0.0);
        if(fishModeS == 4){
            float rxS = emitters[em].sizeDir.x;
            float ryS = emitters[em].sizeDir.y;
            // 出生点=生物网格随机格 —
            // 固定位置=视角计算xyr圆柱内随机格(fishDiskSpawn4: 屏幕椭圆盘沿
            // 视轴=圆柱, 俯视盘在水面xy/侧视盘在(x,z)竖直面/斜视投影判定;
            // 特写展台豁免平面盘)。
            // 固定位置+半径超出水面mask时防出生在mask外:
            // mask激活即rejection; 全败不出生(归还配额, 下帧重试;
            // freeList槽由帧首defrag全量重建自愈)。
            // 出生阈值=实心1.0(>0.99), 软边blur带整体禁出生;
            // 深水无源(窄浅溪全soft)由fishBirthWaterSample场fallback兜底,
            // 全域无实心水=不出生。
            // 水命中过=发射域有水, 格满是瞬态(死亡格子随kill释放)→不出生
            // 下帧重试, 杜绝fallback偏移到盘外水域; 只有发射域全旱(零水命中)
            // 才fallback水域保活(窄浅溪语义不变)。
            // 9试统一承载圆柱格点+水域+出生格空槽rejection; 无mask时
            // 仅查格(bioBirthBlocked自门控uBioGrid.x)。
            bool born4 = false, waterHit4 = false;
            for(int t4 = 0; t4 < 9 && !born4; t4++){
                if(!fishDiskSpawn4(e.posShape.xyz, rxS, ryS,
                                   emitters[em].viewParams.x,
                                   emitters[em].viewParams.w > 0.5,
                                   max(abs(emitters[em].sizeDir.z) * 0.20, 88.0),
                                   pos))
                    continue;
                if(uWaterMaskActive > 0.5){
                    // #2079 出生z限带(先钳后查): 盘z自由度同样可落等值线
                    // 远端(特写se≈0带=半域不钳, 零回归)
                    pos.z = fishSpawnZBand(pos.z, ceE, seE);
                    if(waterMaskAt(fishScrXY(pos, ceE, seE)) > 0.99){
                        waterHit4 = true;
                        born4 = !bioBirthBlocked(pos, bioFwdE, bioLenE);
                    }
                } else {
                    born4 = !bioBirthBlocked(pos, bioFwdE, bioLenE);
                }
            }
            if(!born4){
                if(waterHit4){
                    // 水内但格满: 不出生(归还配额, 下帧重试 — 格子随kill释放)
                    if(emMax > 0u) InterlockedAdd(counters[0].emitterAlive[em], 0xFFFFFFFFu);
                    return;
                }
                if(uWaterMaskActive > 0.5){
                    float2 xyF4;
                    if(fishBirthWaterSample(xyF4)){
                        // #2079 fallback出生z同样限带(半域均匀=全网格z,
                        // bug①的fallback路径)
                        pos.z = fishSpawnZBand(
                            fishCellZ(e.posShape.z,
                                      (uBioGridMax.z - uBioGridMin.z) * 0.5),
                            ceE, seE);
                        // 场点=屏幕px → 平面xy(保持z逆映射)
                        pos.xy = float2(xyF4.x,
                                        fishPlaneY(xyF4.y, pos.z, ceE, seE));
                        if(bioBirthBlocked(pos, bioFwdE, bioLenE)){
                            if(emMax > 0u) InterlockedAdd(counters[0].emitterAlive[em], 0xFFFFFFFFu);
                            return;
                        }
                    } else {
                        if(emMax > 0u) InterlockedAdd(counters[0].emitterAlive[em], 0xFFFFFFFFu);
                        return;
                    }
                } else {
                    // 无mask: 极端全败(格满, 概率~1e-6) → 下帧重试
                    if(emMax > 0u) InterlockedAdd(counters[0].emitterAlive[em], 0xFFFFFFFFu);
                    return;
                }
            }
        }
        // 底部(mode2)/逆风侧(mode3)出生同样限制在水面mask内:
        // mode2: 出生盒(图内下1/3)内重投≤6次到水内 (mask激活即启用 — 盒内
        //        无水时重投全败→不出生)
        // mode3: 出生盒在图外(水面mask=0, 盒内rejection必败) → 出生域改为
        //        图内水域随机采样≤8次 (水mask激活图内必有水域)
        // 洄游群(variant9)与mode3同门 — 单向洄游的鱼必须出生在图内
        //        水域(图外出生=顺流穿越整图前半无水区=岸上行军观感)
        // mode2/mode3重投全败→**不出生**(归还配额return, 下帧重试) —
        // 图内随机点仍可能落在岸上; 弹出的freeList槽由
        // 帧首defrag全量重建自愈, 零泄漏。
        // mode0全图/mode1顶部出生同样受rejection约束: 0/1/2共用本分支
        // (出生盒重投≤6→盒内无水时fishBirthWaterSample两级水域采样
        // fallback(与mode3同源)→bio复检→全败不出生归还配额) — 出生分布
        // 优先尊重发射盒, 盒整体旱区时fallback水域保活, 活动域由
        // cs_physics水域约束接管。
        // mode5(全屏/FS系统)并入出生分支但豁免mask水验(#2225: 全屏鱼不受
        // 水面mask范围约束 — 全屏盒=发射盒均匀网格出生, 岸上/图外均可;
        // mask仍同步到FS供渲染效果, 出生/物理约束侧 wmSp5=false 旁路)。
        else if(fishModeS == 0 || fishModeS == 1 || fishModeS == 2 || fishModeS == 5){
            // #2225 本分支mask有效性(全屏mode5=false)
            bool wmSp5 = (uWaterMaskActive > 0.5) && (fishModeS != 5);
            // 出生点=生物网格64×64×64随机格
            // (纯世界系, 与视角参数零相关 — 侧视下水深z轴贴屏幕竖直, 固定
            // 平面带会横线出生)。域盒: mode0/5=全网格64³, mode1/2=发射盒
            // xy域×全z层(顶/底带语义保留)。
            // mask激活=实心0.99水域rejection; 全败走场
            // fallback。水命中过但格满=重生期瞬态→不出生下帧重试(杜绝fallback
            // 偏移到域外水域); 域内全旱(零水命中)才fallback水域保活。
            float3 domLo2 = uBioGridMin, domHi2 = uBioGridMax;
            if(fishModeS == 1 || fishModeS == 2){
                domLo2.xy = e.posShape.xy - emitters[em].sizeDir.xy * 0.5;
                domHi2.xy = e.posShape.xy + emitters[em].sizeDir.xy * 0.5;
            }
            bool born2 = false, waterHit2 = false;
            // #2210 水流源头出生: 水流激活(海洋+flow>0, uFlowSpawn模>0)时
            // 新鱼从源边带进入(生态循环: 顺流出图销毁→源头补发) — 出生点=
            // fishFlowSrcSample(源带随机+场收缩+实心复检); 格满→归还配额
            // 下帧重试(源带鱼顶流游散后释放, 不fallback保源头语义); 带内
            // 无水(源边全旱)→走下方原盒采样/fallback全域保活。z=域心带
            // 随机(与fallback路径同式)。
            {
                float2 xySrc6;
                if(wmSp5 && fishFlowSrcSample(xySrc6)){
                    pos.z = fishSpawnZBand(
                        fishCellZ(e.posShape.z,
                                  (uBioGridMax.z - uBioGridMin.z) * 0.5),
                        ceE, seE);
                    // 源点=屏幕px → 平面xy(保持z逆映射)
                    pos.xy = float2(xySrc6.x,
                                    fishPlaneY(xySrc6.y, pos.z, ceE, seE));
                    if(bioBirthBlocked(pos, bioFwdE, bioLenE)){
                        if(emMax > 0u) InterlockedAdd(counters[0].emitterAlive[em], 0xFFFFFFFFu);
                        return;
                    }
                    born2 = true;
                }
            }
            for(int t2 = 0; t2 < 9 && !born2; t2++){
                if(!fishGridSpawn(domLo2, domHi2, pos)) continue;
                if(wmSp5){
                    // #2079 出生z限带(先钳后查): fishGridSpawn z域=全nz层
                    // 均匀, 投影水检查(y,z)等值线自由度放行→等值线远端出生
                    // (z=−255实锤)=3D出池, 航点带拉回浪费~10s/条
                    pos.z = fishSpawnZBand(pos.z, ceE, seE);
                    // 出生判定=屏幕域(视投影; 出生平面点3D含z)
                    if(waterMaskAt(fishScrXY(pos, ceE, seE)) > 0.99){
                        waterHit2 = true;
                        born2 = !bioBirthBlocked(pos, bioFwdE, bioLenE);
                    }
                } else {
                    born2 = !bioBirthBlocked(pos, bioFwdE, bioLenE);
                }
            }
            if(!born2){
                if(waterHit2){
                    // 水内但格满: 不出生(下帧重试, 格子随kill释放)
                    if(emMax > 0u) InterlockedAdd(counters[0].emitterAlive[em], 0xFFFFFFFFu);
                    return;
                }
                if(wmSp5){
                    // 域内9试零水命中(域整体旱区/图外) → 图内水域
                    // 采样保活(出生点偏移域, 鱼被图边软域约束回水域)
                    float2 xyF2;
                    if(fishBirthWaterSample(xyF2)){
                        // #2079 fallback出生z同样限带(半域均匀=全网格z,
                        // bug①的fallback路径)
                        pos.z = fishSpawnZBand(
                            fishCellZ(e.posShape.z,
                                      (uBioGridMax.z - uBioGridMin.z) * 0.5),
                            ceE, seE);
                        // 场点=屏幕px → 平面xy(保持z逆映射)
                        pos.xy = float2(xyF2.x,
                                        fishPlaneY(xyF2.y, pos.z, ceE, seE));
                        if(bioBirthBlocked(pos, bioFwdE, bioLenE)){
                            if(emMax > 0u) InterlockedAdd(counters[0].emitterAlive[em], 0xFFFFFFFFu);
                            return;
                        }
                    } else {
                        if(emMax > 0u) InterlockedAdd(counters[0].emitterAlive[em], 0xFFFFFFFFu);
                        return;
                    }
                } else {
                    // 无mask: 格满极端(概率~1e-6) → 下帧重试
                    if(emMax > 0u) InterlockedAdd(counters[0].emitterAlive[em], 0xFFFFFFFFu);
                    return;
                }
            }
        }
        else if(fishModeS == 3){
            // 洄游流出生z同走生物网格随机格 — 带域=物理z钳单源
            // (±max(|sz.z|,176), cs_physics R12同式), 世界系与视角无关。
            pos.z = fishCellZ(e.posShape.z, max(abs(emitters[em].sizeDir.z), 176.0));
            if(uWaterMaskActive > 0.5){
                // 采样域=水面线框矩形(图片显示区) — 全屏均匀采样在图片
                // 占屏比例小时8试全败率高, fallback图中心±随机会让大量
                // 鱼出生在岸上/图外, 沿风向乱穿=不遵水道; 矩形域内采样
                // 命中率≈水域占比(~40%), 8试全败率≈1%。
                // 采样域=mask矩形鱼域坐标(uFishMaskRect单源) —
                // 世界域center换算在缩放/图心偏移下会错位。两模式
                // 统一: 矩形心=鱼域坐标, 全宽高=2×半宽高。
                // 两级阈值循环提取为fishBirthWaterSample共用
                // (mode2全败fallback同源; 行为等价: 0.72首级+0.5降级+z独立采样)
                float2 xyW3;
                // #2210 水流源头出生优先(洄游鱼=顺流生态循环主体):
                // 命中→出生点=源带; 源带全旱/未激活→原全域水域采样
                if(fishFlowSrcSample(xyW3)){
                    pos.z = fishCellZ(e.posShape.z, max(abs(emitters[em].sizeDir.z), 176.0));
                    // 场点=屏幕px → 平面xy(保持z逆映射)
                    pos.xy = float2(xyW3.x,
                                    fishPlaneY(xyW3.y, pos.z, ceE, seE));
                    if(bioBirthBlocked(pos, bioFwdE, bioLenE)){
                        if(emMax > 0u) InterlockedAdd(counters[0].emitterAlive[em], 0xFFFFFFFFu);
                        return;
                    }
                } else if(fishBirthWaterSample(xyW3)){
                    pos.z = fishCellZ(e.posShape.z, max(abs(emitters[em].sizeDir.z), 176.0));
                    // 场点=屏幕px → 平面xy(保持z逆映射)
                    pos.xy = float2(xyW3.x,
                                    fishPlaneY(xyW3.y, pos.z, ceE, seE));
                    // 满格重投 — 域全域两级采样后bio仍满(极端拥挤)→归还
                    // 配额下帧重试(出生点水内已保证, 仅让位网格)
                    if(bioBirthBlocked(pos, bioFwdE, bioLenE)){
                        if(emMax > 0u) InterlockedAdd(counters[0].emitterAlive[em], 0xFFFFFFFFu);
                        return;
                    }
                } else {
                    if(emMax > 0u) InterlockedAdd(counters[0].emitterAlive[em], 0xFFFFFFFFu);
                    return;
                }
            }
        }
        // 朝向初值=0(头朝-Z正前方, 与飞鸟/昆虫一致); yaw由CS状态机管理,
        // 首帧大角差立即贴合速度方向 — 出生零瞬跳
        iyv = 0.0;
    }
    if(pt==8u){
        // 雪雹: 分家族尺寸在case8内完成 — 上限160对齐UI大小滑条, 尊重sizeOverride
        // 大小滑条最小值0全类型 — 下限0 (0=不可见合法值)
        psize = clamp(psize, 0.0, 160.0);
        // 寿命分化 — 雪flake=面板寿命(默认10s, 漫天飘舞);
        // 冰雹/陨石(hv4-9)坠落很快出画钳短防堆积 — #10150雹(hv4-5)放宽5.5s:
        // 反推出生在视野上方+坠速600px/s, 落底部水线需~4.2s, 短钳会半路消亡
        if(variant >= 6u) life = min(life, 2.8);
        else if(variant >= 4u) life = min(life, 5.5);
    }
    if(isVolType){
        vel.z = clamp(vel.z + (rnd()-0.5)*sp*0.04, -18.0, 18.0);
        if(pt==7u) psize = clamp(psize, 4.0, 16.0);
        else if(pt==10u) psize = clamp(psize, 0.0, 220.0); // 大小滑条0~160, 下限0 (大小0=极小火舌)
        else if(pt==11u || pt==12u){
            // 语义: paramSize = 云絮团块半宽(像素)
            // v58烟雾: 发射时随机30%~100%体量(此后CS按年龄扩散生长, VS不重算)
            // 云雾(11): VS 每帧用 uTypeVfx[11].w 重算(保留原逻辑)
            if(pt==12u){
                float D=max(e.lifeParams.z, 0.0);
                psize = lerp(D*0.30, D, rnd());
                psize = clamp(psize, 4.0, 1500.0);
            } else {
                float D=max(e.lifeParams.z, 0.0);
                psize=D;
                psize=clamp(psize, 0.0, 1500.0);
            }
         }
         else if(pt==14u) psize = clamp(psize, 36.0, 88.0);
        else if(pt==15u) psize = clamp(psize, 42.0, 100.0);
        else if(pt==8u) psize = clamp(psize, 5.0, 30.0);
        // 鱼缸: fbx鱼按物种编码size(13~58), 可见全长=psize×sizeMul×0.43×sS
        // (sizeMul=fsv钳档5.26~6.38); 上限300容纳大鱼种
        // 大小滑条下限0全类型 (0=不可见合法值)
        else if(pt==6u) psize = clamp(psize, 0.0, 300.0);
        else psize = clamp(psize, 0.0, 36.0);
        // 火焰寿命 — 滑条顶格(>=29.9)→无限寿命(1e5秒≈27.7h, float32下 life-=dt 正常),
        // 随发射器销毁/隐藏消亡 (CPU置uKillFire单帧脉冲, 物理CS对type=10置life=0);
        // 寿命0.3~30全范围有效(无1.8硬钳)
        if(pt==10u){
            if(life >= 29.9) life = 100000.0;
            else life = clamp(life, 0.3, 30.0);
        }
        if(pt==11u || pt==12u) life = clamp(life, 2.0, 30.0); // 与UI寿命上限一致; 生消按比例25%/25%
        if(pt==7u) life = min(life, 2.8);
        // v57 烟雾(升腾系)与云雾分流: 烟=明确上升初速 + per-variant 体量/寿命
        if(pt==11u || pt==12u){
            vel.x *= 0.15; vel.z = 0.0;
            // v60: 云雾(11)/烟雾(12)发射时分配【不重叠】的z带→相对深度顺序恒定→交叠区over混合顺序稳定→消除两者间z-fighting闪烁。
            //      默认平视(viewAngle≈0.5,pitchCam≈0)时渲染深度∝pos.z且z大=远:
            //      烟雾(前景/更近)=更负z带[-8,-4.5]; 云雾(背景/更远)=较浅z带[-4,-0.5]; 中间[-4.5,-4]留空隔离带。
            if(pt==12u){
                pos.z = -(4.5 + rnd() * 3.5);   // 烟雾前景带 [-8,-4.5]
            } else {
                pos.z = -(0.5 + rnd() * 3.5);   // 云雾背景带 [-4,-0.5]
            }
            if(pt==12u){
                // 升腾烟系: 初速取发射速度向上 (speedBase=1, UI「速度」可调);
                // 后续每帧由物理CS按「升腾速度」滑条目标趋近, 这里只管起步
                vel.y = abs(vel.y);
                uint sv=min(variant, 9u);
                // 寿命严格=参数(无各变体系数0.95/1.15/0.90/1.20;
                // 系数会让参数30时部分变体27s, 跨29.9无限寿命边界生死混合)。psize乘数保留
                if(sv<=2u){                // 水蒸气(0-2): 大团蓬松
                    psize *= lerp(0.85, 1.20, rnd());
                } else if(sv<=5u){         // 热雾(3-5): 宽展薄纱
                    psize *= lerp(1.05, 1.35, rnd());
                } else if(sv==6u || sv==8u || sv==9u){ // 炊烟/青烟/蜡烛: 细瘦
                    psize *= lerp(0.42, 0.68, rnd());
                } else {                   // 黑烟(7): 粗大浓重
                    psize *= lerp(1.00, 1.40, rnd());
                }
            } else {
                vel.y = max(abs(vel.y), 6.0) * 0.35;
            }
            if(pt==11u){
                uint sv=min(variant, 9u);
                if(sv<=1u){ // 水蒸气: 更快上升、略瘦
                    vel.y = max(abs(vel.y), 9.0) * 0.55;
                    psize *= lerp(0.70, 0.95, rnd());
                } else if(sv==4u || sv==5u){ // 白云: 慢漂、更大更蓬
                    vel.y = max(abs(vel.y), 2.5) * 0.16;
                    vel.x *= 0.35;
                    psize *= (sv==4u) ? lerp(1.05, 1.35, rnd()) : lerp(1.20, 1.55, rnd());
                    psize=clamp(psize, 0.0, 1500.0);
                } else if(sv>=8u){ // 雾气: 几乎不升、很散
                    vel.y = max(abs(vel.y), 1.5) * 0.12;
                    psize *= lerp(1.10, 1.40, rnd());
                    psize=clamp(psize, 0.0, 1500.0);
                }
            }
        }
        initLife = life;
    } else {
        if(pt!=9u && !leafRT && !precipRT) vel.z += (rnd()-0.5)*sp*0.3;
        if(pt==9u){ vel=float3(0.0,0.0,0.0); psize=clamp(psize, 140.0, 520.0); iyv=psize; initPitch=0.0; irv=0.0; life=min(life, 0.90); initLife=life; }
    }
    // 通用无限寿命 — 寿命>=29.9(滑条顶格30) → 写1e5
    // ≈27.7h, 不因寿命到期销毁; 出图(oob出界回收)/
    // killType等显式清除不受影响。置于所有类型钳制之后(先钳后判, 冰雹陨石2.8s/
    // 闪电0.9s等短寿命钳制不被顶格值覆盖); 与鸟case5/火焰isVolType既有1e5幂等。
    // 寿命>29.9对**全部类型**无限寿命处理(含火星/雨/烟花/水花/水波随机寿命路径)。
    if(life >= 29.9){
        life = 100000.0;
        initLife = life;
    }
    Particle p;
    p.posSize=float4(pos,psize); p.velLife=float4(vel,life);
    // 闪电/烟花/火焰: 禁止随机 roll (否则带状/电弧绕心拧转、方边外露)
    // 昆虫/飞鸟: roll=banking倾角, 初始必须0(平飞); 朝向yaw由CS状态机管理
    // 鱼群(t6)同样禁随机roll(否则鱼出生随机翻转: 背鳍忽上忽下/
    //          countershading背腹色颠倒, 侧视对称无法察觉)
    // 流星(sv8): 首帧roll即对齐速度方向 (尾迹拖后, 等不到下一帧物理CS)
    float initRoll = (pt==9u || pt==10u || pt==13u || pt==16u || pt==5u || pt==6u) ? 0.0
                   : (meteRoll > -99.0) ? meteRoll : rnd()*6.2832;
    if(pt==9u || pt==10u){ initPitch=0.0; irv=0.0; }
    // 飞鸟初始水平平飞, pitch=0
    if(pt==5u){ initPitch=0.0; }
    // t12烟雾 roll槽复用=发射基准尺寸(有界扩散的生长下限锚点);
    //        rollVel(irv)清零防物理累积漂移污染基准值。t12渲染不用roll。
    if(pt==12u){ irv=0.0; initRoll=psize; }
    if(pt==13u){ initPitch=0.0; } // 保留 irv=gravity (fireworks-master)
    p.rotation=float4(initRoll,initPitch,life,irv); // pitch: 扁平粒子随机倾角, billboard类型=0
    p.angVel=float4(ipv,rnd()*1000.0,shapeParam,iyv);  // w=初始yawVel; 烟花=seed
    // 鱼群槽位(variant5-9)出生时映射渲染物种texIdx=62-66 —
    // shapeParam保留群槽位(cs_physics群行为/mode3洄游), 渲染mesh/皮肤=成员物种:
    // 小鱼群→小鱼(62) / 大鱼群→大鱼(63) / 锦鲤群→红金锦鲤随机混合(64/65)
    // / 鲑鱼群·洄游群→鲑鱼(66); atlas槽67-71=dup皮肤(存档兼容)
    // 仅内置群槽5-9重映射 — 动态类型own-domain槽段=真实物种
    if(pt==6u && !aliasE && variant >= 5u && variant < 10u){
        float rSp = (variant==5u) ? 0.0 : (variant==6u) ? 1.0
                  : (variant==7u) ? ((rnd() < 0.5) ? 2.0 : 3.0) : 4.0;
        texIdx = typeBase + rSp;
    }
    p.typeColor=float4(e.typeParams.x,texIdx,e.typeParams.z,e.typeParams.w);
    // 烟花随机色: 禁止白色主粒子 — 仅彩色 (S=0.99 L=0.5)
    if(pt==13u && e.typeParams.z < 0.0){
        const int N = 13;
        static const float fH[13] = {
            2.0, 8.0, 28.0, 32.0, 48.0, 55.0,
            128.0, 135.0,
            215.0, 222.0,
            290.0, 300.0,
            330.0
        };
        int ci = int(floor(rnd() * float(N)));
        ci = clamp(ci, 0, N - 1);
        // 彩色: S=0.99 L=0.5
        p.typeColor = float4(13.0, texIdx, floor(fH[ci]) + 0.99, 0.50);
        // 特殊模型在随机池中保留经典主体色, 便于辨认效果
        if(abs(iyv - 4.0) < 0.5) p.typeColor = float4(13.0, texIdx, 55.99, 0.50);      // 满天星 黄
        else if(abs(iyv - 5.0) < 0.5) p.typeColor = float4(13.0, texIdx, 55.99, 0.50); // 盘龙 黄
        else if(abs(iyv - 6.0) < 0.5) p.typeColor = float4(13.0, texIdx, 128.99, 0.50); // 大椰树 绿
    } else if(pt==13u){
        // 非随机模型: 完整尊重自定义主体色 (H/S/L), 不强制冲成 S=1 L=0.5
        float hInt = floor(e.typeParams.z);
        float sIn = frac(e.typeParams.z);
        if(sIn < 0.001) sIn = 0.0;
        float sUse = clamp(sIn, 0.0, 0.99);
        float L = clamp(e.typeParams.w, 0.0, 1.0);
        // 禁止白色主粒子: 低饱和+高亮度 → 提升饱和度并限制亮度
        if(sUse < 0.15 && L > 0.82){
            sUse = max(sUse, 0.15);
            L = min(L, 0.80);
        }
        if(sUse < 0.01) sUse = 0.01; // 避免 VS 着色当成无色崩掉
        p.typeColor = float4(13.0, texIdx, hInt + sUse, L);
    }
    float phaseW = 0.0;
    if(uint(e.typeParams.x)==14u) phaseW = 1.0; // Splash
    if(uint(e.typeParams.x)==15u) phaseW = 2.0; // Ripple
    // 鱼出生尾摆相位均匀随机[0,2π) — 否则全群同相位起步=齐刷刷同步摆尾;
    // CS swimPhase累加器从此值连续积分 (extra.w槽位按type与splash/ripple互斥复用)
    if(pt==6u) phaseW = 6.2831853 * rnd();
    // 鸟extra.w=横穿种方向(#10592): ±1(0=非横穿; 出生后CS物理鸟块读
    // extra.w定链式横穿航向 — 鸟域空闲槽, 与鱼swimPhase/水花相位互斥)
    if(pt==5u) phaseW = birdCross5;
    // 鱼 typeColor.w征用为捕食状态机计时槽condT (全链路唯一无消费者
    // 分量; 出生lightness无读者) — 0=哨兵未计时, >0=计时起点, <0=hunt触发时刻
    if(pt==6u) p.typeColor.w = 0.0;
    // 鱼(t6) extra.z=出生墙钟时间戳 — VS用
    // smoothstep(0,0.9,uTime+0.6-stamp)做纯尺寸渐变(1px→全尺寸)。
    // +0.6偏移编码: 保配额语义(全代码extra.z仅布尔">0.5=已计额"; 物理CS
    // 活鱼期间从不写extra.z, 死亡归还按>0.5判定与时间戳恒≥0.6兼容);
    // 不用ageSec=(1-lifeRatio)*initLife(无限寿命initLife=1e5+
    // physDeferred生命冻结期间恒0, 出图后鱼会隐形数秒)。
    float quotaZ = (pt==6u) ? (uElapsedTime + 0.6) : 1.0;
    p.extra=float4(e.sizeDir.w,float(em),quotaZ,phaseW); // x=alpha, y=发射器索引, z=配额标记/鱼出生时间戳, w=水花/水波相位/鱼swimPhase
    p.extra2=float4(0.0,0.0,0.0,0.0); p.extra3=float4(0.0,0.0,0.0,0.0); // 扩展自定义状态槽: 出生清零(自定义状态默认无效)
    // #9954 反推出生预置漂浮深度目标: c2落水重采样门(|extra2.y|<1e-4)跳过,
    // z漂移目标=出生z → 落点即出生目标(零落水后横漂)
    if(leafRT) p.extra2.y = leafZT;
    // 出生水域限制=“发射位置=固定位置(mode4)且发射点在水面mask内” —
    // mode4出生圆盘rejection已在上方案6块内同源实现;
    // 全图/顶部/底部模式不做出生限制(发射位置非固定位置, 参照飞鸟行为)
    particles[pi]=p;
    // 烟花壳占配额: 计入随机种类存活数 (与 orphan 归还成对)
    if(pt==13u){
        uint vk=min(variant,9u);
        InterlockedAdd(counters[0].fwKindAlive[vk],1u);
    }
    // fireworks-master mortarEffect: 升空音 + 少量地面火星 (禁 80 颗抽干 freeList)
    // 盘龙升天无普通升空/迫击炮火星
    if(pt==13u && abs(iyv - 5.0) > 0.5){
        InterlockedAdd(counters[0].fwSfx[0], 1u);
        int nM = 12 + int(rnd()*12.0);
        nM = min(nM, 24);
        for(int m=0;m<24;m++){
            if(m>=nM) break;
            uint mi;
            if(!fwAllocChild(mi)) break;
            float hm=rnd();
            float mLife=max(hm*2.5,0.12);
            Particle mp;
            mp.posSize=float4(pos.x+(rnd()-0.5)*16.0, pos.y+rnd()*6.0, pos.z+(rnd()-0.5)*16.0, 10.0+hm*22.0);
            mp.velLife=float4(0.0,0.0,0.0,mLife);
            mp.rotation=float4(0.0,0.0,mLife,rnd()*0.6);
            mp.angVel=float4(20.0+rnd()*20.0, rnd()*1000.0, psize, iyv);
            mp.typeColor=float4(13.0, texIdx, 30.05, 0.35);
            mp.extra=float4(e.sizeDir.w,float(em),0.0,2.0);
            mp.extra2=float4(0.0,0.0,0.0,0.0); mp.extra3=float4(0.0,0.0,0.0,0.0); // 扩展槽清零
            particles[mi]=mp;
        }
    }
}
