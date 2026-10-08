// ============================================================================
// [cs_physics·decl_core.glsl] 粒子结构/SSBO缓冲/计数器/Env UBO/发射器GPU/动态变体系统 声明区
// 管线位置: 翻译单元声明区
// ============================================================================

struct Particle {
    vec4 posSize; vec4 velLife; vec4 rotation; vec4 angVel; vec4 typeColor; vec4 extra;
    vec4 extra2; vec4 extra3; // 扩展自定义状态槽 (96B→128B; 现有24f语义/顺序不变, 尾部追加)
};
layout(std430, binding = 0) coherent buffer ParticleBuffer { Particle particles[]; };
layout(std430, binding = 1) coherent buffer FreeList { uint freeIndices[]; };
// 每槽epoch(单调递增uint) — 安全环抢索取时bump; 槽主帧首快照ep0,
// 写回前比对≠即被索取→放弃写回(防128B撕裂)。GLSL核心原子仅标量uint,
// Particle无标量成员 → 独立epoch数组(binding=12)
layout(std430, binding = 12) coherent buffer SlotEpochs { uint slotEpoch[]; };
// 清除火焰粒子 (CPU端发射器销毁/隐藏置1, 单帧脉冲; type=10 → life=0)
uniform int uKillFire;
// 清除指定类型所有粒子 (参数变更→即时重发射); -1=无
uniform int uKillType;
// 清除指定发射器所有存量粒子 (面板删除slot→该slot粒子立刻消亡);
// 粒子 extra.y=发射器槽位(稳定槽位: ==CPU数组下标, 增删不移位);
// -1=空槽; 单帧脉冲 (CPU端killEmitterParticles置位, update消费)
// [64]=单帧可移除发射器上界(emitterAlive槽位同宽, 越界丢弃kill脉冲
// =永生粒子残留满屏)
uniform int uKillEmitters[64];
// Lua标签击杀(8×vec4批量): [i]=(类型,tag值,位掩码,enable);
// 命中=(粒子extra3.x类型匹配 && (extra3.x&mask)==(tag&mask)); w>0.5=有效,
// 首个w<=0.5即止(CPU端连续填充); 单帧脉冲(kill_tagged RPC队列每帧
// 最多消费8条); b1p钉住粒子自查(钉住分支不经c2清除脉冲块);
// 非钉住粒子由c2统一消费。
uniform vec4 uLuaKillTag[8];
// Lua标签批量变换(4槽×3×vec4): 每槽[i]=[0](type,tag,mask,enable)
// [1](dx,dy,scale,pivotX) [2](pivotY,sizeScale,0,0) — 命中同uLuaKillTag;
// 槽[i]有效=[i][0].w>0.5, 首个无效即止; 应用:
// pos.xy=pivot+(pos.xy-pivot)*scale+delta; size*=sizeScale
uniform vec4 uLuaMove[12];
layout(std430, binding = 2) coherent buffer Counters {
    uint freeCount; uint aliveCount; uint emitterAlive[64]; uint fwSfx[4]; uint fwRing;
    uint fwKindAlive[10]; // 烟花随机: 各模型变体(0..9)当前壳/占位场数
    uint maxLiveSlot;  // [81] 子粒子分配索引atomicMax(窗口回落安全下限,
                       // 与cs_defrag/cs_emit同槽 — defrag帧首记活/待回收, 帧中各方记新分配)
                       // emitterAlive为64(kMaxParticleTypes) — 少于64时发射器
                       // em≥32越界写踩fwSfx/fwRing=配额门控失效超发。
    uint _padBio82;    // [82] liveCount (cs_defrag产出, 本CS不读写)
    uint bioGridless;  // [83] 网格占位失败数(满格新生儿, CPU每帧清零)
    uint bioBlocked;   // [84] 满格移动拒绝数(滑动/回退)
    uint bioEaten;     // [85] 被捕食消亡数(生态循环指标)
    uint bioSlotsPeak; // [86] 当前帧最大单鱼占用格数(atomicMax, 大鱼分段占用指标)
    uint schoolDisband;  // [87] 解散截止(uint秒, 0/过期=无) —
                         // 头鱼速度低于脱群阈值时
                         // 解散全群(槽清零), 冷却期内禁止头鱼选举(不组群),
                         // 各鱼自巡游; 到期自动重建. 多物种共用(全局冷却).
    // [88..501] 头鱼槽: 高11位=换届序号, 低21位=粒子idx+1. 0=无.
    // 槽号=物种×9+zone(#2100 海洋3D对齐): zone=bioGrid xy 3×3空间分区
    // (按鱼当前位置) — 每物种9个分区槽, 同物种多群分布全水域(全图1群
    // →9群分散, 生物网格与水域规模对齐); zone=选举分区不限活动, 群跨界
    // 巡游自然(头鱼带群跨zone, 原zone剩余鱼换届重组新群=鱼群分裂/聚合)。
    // 物种槽: 内置0..9, 动态10..45(=speciesQ-246)。全0=该zone无头鱼。
    uint schoolHeads[414];
};

layout(std140) uniform Env {
    vec4 uWindBase, uWindParams, uGround, uBoundsMin, uBoundsMax, uFrameParams;
    vec4 uCollision;
    vec4 uCollision2;
    vec4 uTypePhysics[17];
    vec4 uTypeMass[5]; // per-type mass: uTypeMass[type/4][type%4], 0=极轻(高阻力悬浮)
    vec4 uTypeBuoyancy[5]; // per-type buoyancy: 正=上升(px/s²)
    vec4 uBreezeWind; // 微风风力基础向量 xyz (与面板风分离; 雨/云雾免疫)
    vec4 uAirwaveWind; // 声浪风力基础向量 xyz (与面板风分离; 雨/云雾免疫)
    vec4 uTypeWindScale[9]; // per-type [breezeScale, airwaveScale] packed 2 types per vec4 — 17 types need 9 vec4
    vec4 uMouse; // xy=鼠标世界坐标, z=吸引强度(-1~1), w=散开冲量(>0=施加径向力)
    vec4 uMouseRadiusScale; // x=鼠标吸引/驱离影响半径倍率 (主系统1.0, FS全屏2.0)
    vec4 uViewScale2; // x=viewScaleY(RT高比例) — RT宽高量化/封顶异步跳变时
                      // y分量须按高比跟随(y用宽比会累计纵向漂移)
    vec4 uImgContent; // 内容域矩形(居中世界系: min.xy+size.zw, px) —
                      // ⚠不变式: ≡本帧实际FBO/CS世界域(main_dx11在cap/
                      // 量化/云雾降采样全部生效后推送) — 锚点分数≡RT分数
                      // ≡屏幕分数(overlay整幅RT→AABB拉伸精确逆映射)。
                      // b1p钉住粒子锚点绝对定位基准(cs_lua_spawn写锚):
                      // 幂等, 多次dispatch/跳帧/RT量化跳变全免疫, 替代增量
                      // 比例法(量化帧失准=纵横压扁)。zw<1=无效。
    vec4 uScreenRT;   // xy=RT宽高(px) — b1p尺寸锚消费(size=锚×h×1080/
                      // rtH; imgRect≡RT域 ⇒ ≡锚×1080出生定死, 屏上∝图片高,
                      // 消除VS screenScale与格距解耦漂移)。std140尾部追加。
};
// per-emitter 面板风场 (风力×风向/湍流随emitter独立)
// 粒子 extra.y = 发射器索引; 越界(无归属/占位粒子)回退 uWindBase (CPU恒0: 无归属=无风)
// ⚠ 布局与 uploadEmitterData EmitterGPUData 严格一致 (13×vec4=208B):
// windEnv 是第9个vec4 → 步进208B, 不能当作紧凑vec4数组步进16B!
// velParams.y=vfxB(发光), .z=vfxC(鼠标吸引), .w=vfxA(翅膀频率);
// lightParams/anisoParams/normalWind = per-emitter光照/各向异性/法线+风系数
struct EmitterGPU { vec4 posShape, sizeDir, velParams, typeParams, lifeParams, emitParams, extraParams, dirCone, windEnv, lightParams, anisoParams, normalWind, emitShift, viewParams; };
layout(std430, binding = 3) buffer EmitterWindBuffer { EmitterGPU emitters[]; };
uniform int uEmitterWindCount; // 可用风场条目数 (emitters 有效上界)
uniform int uMaxParticlesPhys; // 粒子池真实大小 (用于fwAllocChild边界检查, ≠ csRange)
// === 动态变体系统 ===
// uTexBase[type]=每类型贴图基址(variantIdx = typeColor.y - base; -1=无变体域)
// [64]=kMaxParticleTypes — 动态注册类型按原始id寻址
uniform int uTexBase[64];
// 行为域别名表(动态注册类型→内置行为管线; 默认identity)
uniform uint uBehaviorAlias[64];
// varParams[type*1024+variant*4+i] (binding=13; 与 vs_particle_mesh 同布局):
//   i=0 shape(mode,aspect,scale,bend) / 1 fallA(flutterMul,tumbleMul,yawSpin,swayAmp)
//   / 2 fallB(swayHz,glide,dragMul,massMul) / 3 user(lua自由通道)
//   — 默认=硬编码观感; 256变体×4vec4/类型
layout(std430, binding = 13) buffer VariantParams { vec4 varParams[]; };
