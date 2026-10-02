#version 430 core
layout(local_size_x=64) in;
// ============================================================================
// cs_lua_spawn.glsl — Lua精确批出生 CS
//
// CPU侧 staging SSBO (binding=17): [0]=条目数(uint), [1..3]=pad, 之后
// 每条目 20f (5×vec4):
//   posSize  = x, y, z, size
//   velLife  = vx, vy, vz, life(<=0.1钳0.1; 大值=长存, 由kill_tagged清除)
//   misc     = type, variant(tex槽偏移,钳[0,count-1]), emitter(-1=无归属), tag
//   flags    = pin(0/1/2), hue(昆虫式编码: 整数=色相, 小数=饱和度), light, alpha(-1=缺省1)
//   fx       = Lua自由通道4f (b1p钉住占格约定: fx.x=infoLen=生物格info体长px)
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
struct Particle{vec4 posSize,velLife,rotation,angVel,typeColor,extra,extra2,extra3;};
layout(std430,binding=0) buffer ParticleBuffer{Particle particles[];};
layout(std430,binding=1) buffer FreeList{uint freeIndices[];};
layout(std430,binding=2) buffer Counters{
    uint freeCount;uint aliveCount;uint emitterAlive[64];uint fwSfx[4];uint fwRing;
    uint fwKindAlive[10];
    uint maxLiveSlot; // [81] 分配索引atomicMax(窗口回落安全下限)
};
struct LuaSpawnItem { vec4 posSize; vec4 velLife; vec4 misc; vec4 flags; vec4 fx; };
layout(std430,binding=17) buffer LuaSpawnBuffer {
    uint spCount; uint _spPad[3];
    LuaSpawnItem items[];
};
uniform int  uMaxParticles;        // 粒子池真实容量(freeCount边界)
uniform int  uPhysRange;           // 物理CS扫描窗口(弹出候选边界)
uniform int  uTypeVariantCount[64];
uniform int  uTexBase[64];
uniform uint uTimeSeedLS;
uniform vec4 uImgContent;          // 内容域矩形(居中世界系min.xy+size.zw)
                                   // ⚠不变式: ≡本帧实际FBO/CS世界域(见decl_core)
                                    // — 钉住粒子出生锚点基准(b1p绝对定位)
uniform vec4 uScreenRT;            // xy=RT宽高(px) — 出生尺寸直接消费式
                                    // (size×1080/rtH: 显示∝图片高, 首帧即对)
void main(){
    uint i = gl_GlobalInvocationID.x;
    if (i >= spCount) return;
    if (i >= 2048u) return;                    // staging容量硬上界
    LuaSpawnItem it = items[i];
    int type = int(it.misc.x);
    if (type < 0 || type >= 64) return;
    if (uTypeVariantCount[type] <= 0) return;  // 未注册类型拒生(与cs_emit同源)
    // === freeList 弹槽 (与cs_emit主路径同协议) ===
    // 窗口限制放宽: killAll后freeList顶部堆满高位死槽(窗口按活跃数回落),
    // 限窗口内弹槽会8试全丢→零出生死锁。死槽即可用, 出生后maxLiveSlot
    // atomicMax自动扩窗(下帧物理/bio生效)。
    uint pi = 0xFFFFFFFFu;
    for (int t = 0; t < 8; t++) {
        uint prevFree = atomicAdd(freeCount, 0xFFFFFFFFu);
        if (prevFree == 0u || prevFree > uint(uMaxParticles)) {
            atomicAdd(freeCount, 1u);
            break;
        }
        uint cand = freeIndices[prevFree - 1u];
        if (particles[cand].velLife.w <= 0.0) { pi = cand; break; }
        // 陈旧活槽: 丢弃继续
    }
    if (pi >= uint(uMaxParticles)) return;
    atomicMax(maxLiveSlot, pi);
    // === own-domain texIdx (动态类型=注册槽段内; 与cs_emit寻址同源) ===
    int vc = max(uTypeVariantCount[type], 1);
    float texIdx = float(uTexBase[type])
                 + float(clamp(int(it.misc.y), 0, vc - 1));
    float life = max(it.velLife.w, 0.1);
    // per槽伪随机seed(供b2重力抖动/未来效果)
    float seed = fract(sin(float(pi) * 12.9898 + float(i) * 78.233
                           + float(uTimeSeedLS) * 0.0173) * 43758.5453) * 1000.0;
    // 昆虫式色相编码: 整数=色相(0-360), 小数=饱和度override(0=缺省)
    float hueEnc = floor(it.flags.y) + clamp(fract(it.flags.y), 0.0, 0.99);
    Particle p;
    p.posSize  = it.posSize;
    p.velLife  = vec4(it.velLife.xyz, life);
    p.rotation = vec4(0.0, 0.0, life, 0.0);    // initLife=life(orphan回收标记)
    p.angVel   = vec4(0.0, seed, 0.0, 0.0);
    p.typeColor = vec4(float(type), texIdx, hueEnc, it.flags.z);
    // 出生alpha: flags.w(-1哨兵=缺省不透明); 半透出生消除"先实心后修正"闪现
    p.extra    = vec4(it.flags.w < -0.5 ? 1.0 : clamp(it.flags.w, 0.0, 1.0),
                      it.misc.z, 0.0, 0.0);
    p.extra2   = it.fx;
    // pin编码重映射: Lua侧flags.x=0/1/2 → 槽内10/11(避开鱼夺食相位{1,2,3})
    float pinEnc = (it.flags.x > 0.5) ? (it.flags.x + 9.0) : 0.0;
    p.extra3   = vec4(it.misc.w, pinEnc, 0.0, 0.0);
    // 钉住粒子出生锚点(extra3.zw, +10哨兵编码防旧数据误判):
    // 锚=出生位置在图片内容矩形内的归一化坐标 → b1p每帧绝对定位
    // pos=imgRect.min+anchor×imgRect.size。幂等: 物理CS多次dispatch/
    // 跳帧/RT量化跳变(含居中平移分量)全免疫 — 增量比例法在这些场景
    // 过/欠补偿累计漂移(实测纵横压扁2:1)。范围[7.5,13.5]外=无锚点
    // (图片矩形无效时的出生) → b1p回落增量比例法。
    if (pinEnc > 0.5 && uImgContent.z > 1.0 && uImgContent.w > 1.0) {
        vec2 aP = (it.posSize.xy - uImgContent.xy) / uImgContent.zw;
        p.extra3.zw = clamp(aP, vec2(-2.5), vec2(3.5)) + vec2(10.0);
        // 尺寸锚(extra.w)=size/内容域高(lua传blockPx=0.017×h ⇒ 锚≡0.017);
        // 消费式size=锚×h×1080/rtH(b1p同式幂等; imgRect≡RT域 ⇒ ≡锚×1080
        // 出生定死) — 屏上显示∝图片高(AABB_H), 与格距同源
        p.extra.w = it.posSize.w / uImgContent.w;
        if (uScreenRT.y > 1.0)
            p.posSize.w = p.extra.w * uImgContent.w * 1080.0 / uScreenRT.y;
    }
    particles[pi] = p;
}
