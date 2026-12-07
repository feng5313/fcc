// cs_lua_spawn.glsl → HLSL (DX11 移植, 规范 docs/dx11-glsl2hlsl-spec.md)
// ============================================================================
// cs_lua_spawn — Lua精确批出生 CS
//
// CPU侧 staging (GL binding=17, 本shader绑u3): [0]=条目数(uint), [1..3]=pad,
// 之后每条目 20f (5×vec4):
//   posSize  = x, y, z, size
//   velLife  = vx, vy, vz, life(<=0.1钳0.1; 大值=长存, 由kill_tagged清除)
//   misc     = type, variant(tex槽偏移,钳[0,count-1]), emitter(-1=无归属), tag
//   flags    = pin(0/1/2), hue(昆虫式编码: 整数=色相, 小数=饱和度), light, alpha(-1=缺省1)
//   fx       = Lua自由通道4f (b1p钉住占格约定: fx.x=infoLen=生物格info体长px)
// HLSL访问: 统一float4视图(stride=16B): 元素0.x=条目数(位模式),
//   条目i = 元素[5i+1..5i+5](posSize,velLife,misc,flags,fx)。
// 写入粒子槽:
//   typeColor = (type, texIdx, hue编码, light)
//   extra     = (alpha=flags.w(-1哨兵→1), emitter, 0无配额, 0)
//   extra2    = fx
//   extra3    = (tag, pin编码, 0, 0) — pin编码=0(非钉)/10(落地块)/11(下落块):
//   ⚠不写原值1/2: 鱼夺食相位槽extra3.y取值{1,2,3}(f0_wp_lib), 原值区间
//   与b1p钉住判定重叠=相位1/2的鱼被误判pin永久冻结。
// 出生协议与cs_emit主路径严格同源: freeList弹槽8试+span窗口守卫+陈旧丢弃,
// uTypeVariantCount[type]>0注册门控, own-domain texIdx=base+variant,
// maxLiveSlot atomicMax; 无配额(extra.z=0 → 死亡不归还emitterAlive)。
// ============================================================================
// UAV 局部表(规范2B): u0=particles(GL binding=0), u1=freeList(GL binding=1),
//   u2=counters(GL binding=2), u3=luaSpawn(GL binding=17),
//   u4=slotEpochs(GL binding=12; GL源未消费, 规范2B表登记预留)
cbuffer LuaSpawnParams : register(b1)
{
    int uMaxParticles;        // 粒子池真实容量(freeCount边界)
    int uPhysRange;           // 物理CS扫描窗口(弹出候选边界)
    uint uTimeSeedLS;
    uint _padA;
    // GLSL int uTypeVariantCount[64] → int4[16]打包(规范2C: int数组4个/reg)
    int4 uTypeVariantCount[16];
    int4 uTexBase[16];
    float4 uImgContent;       // 内容域矩形(居中世界系min.xy+size.zw)
                             // ⚠不变式: ≡本帧实际FBO/CS世界域(见decl_core)
                             //  — 钉住粒子出生锚点基准(b1p绝对定位)
    float4 uScreenRT;         // xy=RT宽高(px) — 出生尺寸直接消费式
                             // (size×1080/rtH: 显示∝图片高, 首帧即对)
}
// 等价 C++ struct (particle_dx11_bindings.h 收录):
// struct alignas(16) LuaSpawnParams {
//     int maxParticles; int physRange;                   // 16B (r0)
//     uint32_t timeSeedLS; uint32_t padA;
//     int32_t typeVariantCount[64];                      // 256B (r1..r16)
//     int32_t texBase[64];                               // 256B (r17..r32)
//     float imgContent[4];                               // 16B (r33)
//     float screenRT[4];                                 // 16B (r34)
// };
// 粒子核心结构单一真源(#3113): 布局探针+CPU侧static_assert双侧锁定
#include "hlsl/particle/common/decl_structs.hlsl"
RWStructuredBuffer<Particle> particles : register(u0);
RWStructuredBuffer<uint> freeIndices : register(u1);   // FreeList(GL binding=1)
struct LuaSpawnCounters {   // Counters(GL binding=2) 布局对齐主Counters
    uint freeCount; uint aliveCount; uint emitterAlive[64]; uint fwSfx[4]; uint fwRing;
    uint fwKindAlive[10];
    uint maxLiveSlot;   // [81] 分配索引atomicMax(窗口回落安全下限)
    uint liveCount;     // [82] (cs_defrag产出, 占位)
    uint bioStats[5];   // [83..87] (占位对齐)
    uint leadFish[414]; // [88..501] 头鱼槽(占位对齐)
    uint freeCursor;    // [502] #2540头弹消费游标(与cs_emit同协议)
};
RWStructuredBuffer<LuaSpawnCounters> counters : register(u2);
struct LuaSpawnItem { float4 posSize; float4 velLife; float4 misc; float4 flags; float4 fx; };
RWStructuredBuffer<float4> luaSpawn : register(u3);     // 头16B+条目80B, 见上访问式
RWStructuredBuffer<uint> slotEpoch : register(u4);      // SlotEpochs(预留, GL源未消费)

[numthreads(64,1,1)]
void CSMain(uint3 DTid : SV_DispatchThreadID)
{
    uint i = DTid.x;
    uint spCount = asuint(luaSpawn[0].x);
    if (i >= spCount) return;
    if (i >= 2048u) return;                    // staging容量硬上界
    LuaSpawnItem it;
    it.posSize = luaSpawn[5 * i + 1];
    it.velLife = luaSpawn[5 * i + 2];
    it.misc    = luaSpawn[5 * i + 3];
    it.flags   = luaSpawn[5 * i + 4];
    it.fx      = luaSpawn[5 * i + 5];
    int type = int(it.misc.x);
    if (type < 0 || type >= 64) return;
    if (uTypeVariantCount[type >> 2][type & 3] <= 0) return;  // 未注册类型拒生(与cs_emit同源)
    // === freeList 弹槽 (与cs_emit主路径同协议) ===
    // 窗口限制放宽: killAll后freeList顶部堆满高位死槽(窗口按活跃数回落),
    // 限窗口内弹槽会8试全丢→零出生死锁。死槽即可用, 出生后maxLiveSlot
    // atomicMax自动扩窗(下帧物理/bio生效)。
    uint pi = 0xFFFFFFFFu;
    for (int t = 0; t < 8; t++) {
        uint pc;   // #2540头弹: cursor++从头取(低索引优先→窗口回落)
        InterlockedAdd(counters[0].freeCursor, 1u, pc);
        if (pc >= counters[0].freeCount) break;
        uint cand = freeIndices[pc];
        if (particles[cand].velLife.w <= 0.0) { pi = cand; break; }
        // 陈旧活槽: 丢弃继续(cursor已前进, 条目作废)
    }
    if (pi >= uint(uMaxParticles)) return;
    InterlockedMax(counters[0].maxLiveSlot, pi);
    // === own-domain texIdx (动态类型=注册槽段内; 与cs_emit寻址同源) ===
    int vc = max(uTypeVariantCount[type >> 2][type & 3], 1);
    float texIdx = float(uTexBase[type >> 2][type & 3])
                 + float(clamp(int(it.misc.y), 0, vc - 1));
    float life = max(it.velLife.w, 0.1);
    // per槽伪随机seed(供b2重力抖动/未来效果)
    float seed = frac(sin(float(pi) * 12.9898 + float(i) * 78.233
                           + float(uTimeSeedLS) * 0.0173) * 43758.5453) * 1000.0;
    // 昆虫式色相编码: 整数=色相(0-360), 小数=饱和度override(0=缺省)
    float hueEnc = floor(it.flags.y) + clamp(frac(it.flags.y), 0.0, 0.99);
    Particle p;
    p.posSize  = it.posSize;
    p.velLife  = float4(it.velLife.xyz, life);
    p.rotation = float4(0.0, 0.0, life, 0.0);    // initLife=life(orphan回收标记)
    p.angVel   = float4(0.0, seed, 0.0, 0.0);
    p.typeColor = float4(float(type), texIdx, hueEnc, it.flags.z);
    // 出生alpha: flags.w(-1哨兵=缺省不透明); 半透出生消除"先实心后修正"闪现
    p.extra    = float4(it.flags.w < -0.5 ? 1.0 : clamp(it.flags.w, 0.0, 1.0),
                        it.misc.z, 0.0, 0.0);
    p.extra2   = it.fx;
    // pin编码重映射: Lua侧flags.x=0/1/2 → 槽内10/11(避开鱼夺食相位{1,2,3})
    float pinEnc = (it.flags.x > 0.5) ? (it.flags.x + 9.0) : 0.0;
    p.extra3   = float4(it.misc.w, pinEnc, 0.0, 0.0);
    // 钉住粒子出生锚点(extra3.zw, +10哨兵编码防旧数据误判):
    // 锚=出生位置在图片内容矩形内的归一化坐标 → b1p每帧绝对定位
    // pos=imgRect.min+anchor×imgRect.size。幂等: 物理CS多次dispatch/
    // 跳帧/RT量化跳变(含居中平移分量)全免疫 — 增量比例法在这些场景
    // 过/欠补偿累计漂移(实测纵横压扁2:1)。范围[7.5,13.5]外=无锚点
    // (图片矩形无效时的出生) → b1p回落增量比例法。
    if (pinEnc > 0.5 && uImgContent.z > 1.0 && uImgContent.w > 1.0) {
        float2 aP = (it.posSize.xy - uImgContent.xy) / uImgContent.zw;
        p.extra3.zw = clamp(aP, float2(-2.5, -2.5), float2(3.5, 3.5)) + float2(10.0, 10.0);
        // 尺寸锚(extra.w)=size/内容域高(lua传blockPx=0.017×h ⇒ 锚≡0.017);
        // 消费式size=锚×h×1080/rtH(b1p同式幂等; imgRect≡RT域 ⇒ ≡锚×1080
        // 出生定死) — 屏上显示∝图片高(AABB_H), 与格距同源
        p.extra.w = it.posSize.w / uImgContent.w;
        if (uScreenRT.y > 1.0)
            p.posSize.w = p.extra.w * uImgContent.w * 1080.0 / uScreenRT.y;
    }
    particles[pi] = p;
}
