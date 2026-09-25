#version 430 core
layout(local_size_x = 64) in;

struct Particle {
    vec4 posSize; vec4 velLife; vec4 rotation; vec4 angVel; vec4 typeColor; vec4 extra;
    vec4 extra2; vec4 extra3; // #1940扩展自定义状态槽 (96B→128B; 现有24f语义/顺序不变, 尾部追加)
};
layout(std430, binding = 0) coherent buffer ParticleBuffer { Particle particles[]; };
layout(std430, binding = 1) coherent buffer FreeList { uint freeIndices[]; };
// #1766-R3: 每槽epoch(单调递增uint) — 安全环抢索取时bump; 槽主帧首快照ep0,
// 写回前比对≠即被索取→放弃写回(防128B撕裂)。GLSL核心原子仅标量uint,
// Particle无标量成员 → 独立epoch数组(binding=12)
layout(std430, binding = 12) coherent buffer SlotEpochs { uint slotEpoch[]; };
// #1674: 清除火焰粒子 (CPU端发射器销毁/隐藏置1, 单帧脉冲; type=10 → life=0)
uniform int uKillFire;
// #1675: 清除指定类型所有粒子 (参数变更→即时重发射); -1=无
uniform int uKillType;
// #1818: 清除指定发射器所有存量粒子 (面板删除slot→该slot粒子立刻消亡);
// 粒子 extra.y=发射器槽位(#1873稳定槽位: ==CPU数组下标, 增删不移位);
// -1=空槽; 单帧脉冲 (CPU端killEmitterParticles置位, update消费)
// #1873: [8]→[64] — 扩展单帧移除36+发射器(生态让位)时8槽丢弃kill脉冲
// =永生粒子残留满屏; 64=emitterAlive槽位上界恒不溢出
uniform int uKillEmitters[64];
layout(std430, binding = 2) coherent buffer Counters {
    uint freeCount; uint aliveCount; uint emitterAlive[64]; uint fwSfx[4]; uint fwRing;
    uint fwKindAlive[10]; // 烟花随机: 各模型变体(0..9)当前壳/占位场数
    uint maxLiveSlot;  // [81] #1766-R10: 子粒子分配索引atomicMax(窗口回落安全下限,
                       // 与cs_defrag/cs_emit同槽 — defrag帧首记活/待回收, 帧中各方记新分配)
                       // #1873修复: emitterAlive 32→64 (kMaxParticleTypes) — 36发射器
                       // (动态类型36变体分组)时em≥32越界写踩fwSfx/fwRing=配额门控失效超发。
    uint _padBio82;    // [82] liveCount (cs_defrag产出, 本CS不读写)
    uint bioGridless;  // [83] #1915: 网格占位失败数(满格新生儿, CPU每帧清零)
    uint bioBlocked;   // [84] #1915: 满格移动拒绝数(滑动/回退)
    uint bioEaten;     // [85] #1915: 被捕食消亡数(生态循环指标)
    uint bioSlotsPeak; // [86] #8832: 当前帧最大单鱼占用格数(atomicMax, 大鱼分段占用指标)
    uint schoolDisband;  // [87] #9274(风主): 解散截止(uint秒, 0/过期=无) —
                         // 复用废弃旧全局头鱼槽. 头鱼速度低于脱群阈值时
                         // 解散全群(槽清零), 冷却期内禁止头鱼选举(不组群),
                         // 各鱼自巡游; 到期自动重建. 多物种共用(全局冷却).
    // [88..133] 每物种头鱼槽x46: 高11位=换届序号, 低21位=粒子idx+1. 0=无.
    // 槽号=物种: 内置0..9, 动态10..45(=speciesQ-246). 全0=该物种无头鱼.
    uint schoolHeads[46];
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
    vec4 uMouseRadiusScale; // #1867: x=鼠标吸引/驱离影响半径倍率 (主系统1.0, FS全屏2.0)
};
// #1655: per-emitter 面板风场 (风力×风向/湍流随emitter独立)
// 粒子 extra.y = 发射器索引; 越界(无归属/占位粒子)回退 uWindBase (CPU恒0: 无归属=无风)
// ⚠ 布局与 uploadEmitterData EmitterGPUData 严格一致 (13×vec4=208B):
// windEnv 是第9个vec4 → 步进208B, 不能当作紧凑vec4数组步进16B!
// velParams.y=vfxB(发光), .z=vfxC(鼠标吸引), .w=vfxA(翅膀频率);
// lightParams/anisoParams/normalWind = #1667 per-emitter光照/各向异性/法线+风系数
struct EmitterGPU { vec4 posShape, sizeDir, velParams, typeParams, lifeParams, emitParams, extraParams, dirCone, windEnv, lightParams, anisoParams, normalWind, emitShift, viewParams; };
layout(std430, binding = 3) buffer EmitterWindBuffer { EmitterGPU emitters[]; };
uniform int uEmitterWindCount; // 可用风场条目数 (emitters 有效上界)
uniform int uMaxParticlesPhys; // 粒子池真实大小 (用于fwAllocChild边界检查, ≠ csRange)
// === #1815: 动态变体系统 ===
// uTexBase[type]=每类型贴图基址(variantIdx = typeColor.y - base; -1=无变体域)
// #1873R3: [64]=kMaxParticleTypes — 动态注册类型按原始id寻址
uniform int uTexBase[64];
// #1873R3: 行为域别名表(动态注册类型→内置行为管线; 默认identity)
uniform uint uBehaviorAlias[64];
// varParams[type*1024+variant*4+i] (binding=13; 与 vs_particle_mesh 同布局):
//   i=0 shape(mode,aspect,scale,bend) / 1 fallA(flutterMul,tumbleMul,yawSpin,swayAmp)
//   / 2 fallB(swayHz,glide,dragMul,massMul) / 3 user(#1822 lua自由通道)
//   — 默认=旧硬编码观感(零回归); 256变体×4vec4/类型
layout(std430, binding = 13) buffer VariantParams { vec4 varParams[]; };

// 烟花子粒子 — 对齐 fireworks-master ParticlePool 环形覆盖:
// 1) freeList (陈旧活槽丢弃清堵, 不回滚 freeCount); 2) 覆盖 1.5<phase<2.9 拖尾/crackle。
// 禁抢壳弹/爆星/配额占位(phase≥3); 禁占已在 freeList 的死槽 (双重分配会瞬灭)。
// 环抢范围=span(=物理CS扫描窗口): 保证活粒子索引恒<span → 渲染/物理无需满池实例化
// (满池1M实例×昆虫mesh数千顶点会GPU饱和; 见 csRange 计算)
// 烟花子粒子 — 对齐 fireworks-master ParticlePool 环形覆盖:
// 1) freeList (陈旧活槽丢弃清堵, 不回滚 freeCount);
// #1766-R3(风主"椰树转圈喷发/连续爆发+满天星空爆"): ②安全环抢 — freeList弹尽
// (窗口饥饿: 拖尾需求>>span=alive*2+512且pop丢弃≥span条目)时回收普通拖尾槽
// (严格1.5<phase<2.4, 不含crackle 2.5/2.6让其完整活到终结, 不含配额2.9防停发)。
// 撕裂防护(epoch协议): 偷取者 atomicCompSwap(slotEpoch[cand]→+1) 原子索取; 槽主
// (死亡/orphan/主写回)帧首快照ep0, 写回前比对≠即被索取→放弃写回→偷取者独占写。
// 壳/爆星/配额永不被偷(仅偷拖尾), 撕裂仅存"死拖尾×新子粒子"交错=有界无雪崩链。
// 旧版无索取协议, 偷取与死亡写回无序交错128B撕裂→幽灵壳(phase=0语义)→乘数雪崩
// (12s alive 100万/crackle 31万)。
// 索取后复核+水位门 版本见下; critical=爆星环专用(无条件), 其余乘数型走水位门
bool fwAllocChildSteal(out uint ti, bool critical){
    uint maxP = uint(uMaxParticlesPhys);
    uint span = max(uint(uFrameParams.y), 512u);
    // H2水位门: 乘数型子粒子(拖尾/头/尾迹)池饱和时禁环抢 — 盘龙头尾迹/椰树拖尾
    // 的潜在负载(头1800×4/帧×多秒)可达数十万, 池紧曾是事实上的限流器, 环抢解锁
    // 后必须以水位重建预算 (csRange≈alive*2+512 → 阈值maxP/8 ≈ alive<6%池)
    if(!critical && uint(uFrameParams.y) >= (maxP >> 3)) return false;
    uint base = atomicAdd(fwRing, 1u);
    for(int k = 0; k < 64; k++){
        uint cand = (base + uint(k) * 40503u + base * 2654435761u) % span;
        // H1双读一致性: velLife→extra→重读velLife (emit主分配写壳时 velLife先落
        // extra后落 — 单读会把"新壳命+旧拖尾phase"误判为活拖尾 → 索取→与壳写
        // 交错→伪壳(extra.w=0+子粒子命)→伪壳每帧喷子粒子=乘数雪崩(#1766-R4探针
        // 实测盘龙段808壳→5.3万头→95万crackle, R1幽灵壳的真正母源))
        float lf1 = particles[cand].velLife.w;
        if(lf1 <= 0.0) continue;
        if(uint(particles[cand].typeColor.x) != 13u) continue;
        float pw = particles[cand].extra.w;
        if(pw <= 1.5 || pw >= 2.4) continue;
        if(particles[cand].velLife.w <= 0.0) continue; // 写序已变, 弃
        // epoch CAS 索取
        uint ep = slotEpoch[cand];
        if(atomicCompSwap(slotEpoch[cand], ep, ep + 1u) != ep) continue;
        // H1索取后复核: CAS到写之间存在被换防窗口 — 状态不再是活普通拖尾则
        // 放弃(槽保持他人写入的状态; epoch多+1仅令原主跳过一帧写回, 无害)
        if(uint(particles[cand].typeColor.x) != 13u) continue;
        float pw2 = particles[cand].extra.w;
        float lf2 = particles[cand].velLife.w;
        if(lf2 <= 0.0 || pw2 <= 1.5 || pw2 >= 2.4) continue;
        atomicMax(maxLiveSlot, cand); // #1766-R10: 记录分配索引(窗口回落安全下限)
        ti = cand; return true;
    }
    return false;
}
bool fwAllocChild(out uint ti){
    uint maxP = uint(uMaxParticlesPhys);
    for(int t = 0; t < 8; t++){
        uint pf = atomicAdd(freeCount, 0xFFFFFFFFu);
        if(pf == 0u || pf > maxP){ atomicAdd(freeCount, 1u); break; }
        uint cand = freeIndices[pf - 1u];
        if(cand < uint(uFrameParams.y) && particles[cand].velLife.w <= 0.0){
            atomicMax(maxLiveSlot, cand); // #1766-R10
            ti = cand; return true;
        }
        // 陈旧条目: 已消耗, 不 restore (清堵)
    }
    return fwAllocChildSteal(ti, false);
}
// 爆星环专用: 爆星必须瞬间齐全(转圈喷发根因), 环抢不受水位门限制
bool fwAllocStar(out uint ti){
    uint maxP = uint(uMaxParticlesPhys);
    for(int t = 0; t < 8; t++){
        uint pf = atomicAdd(freeCount, 0xFFFFFFFFu);
        if(pf == 0u || pf > maxP){ atomicAdd(freeCount, 1u); break; }
        uint cand = freeIndices[pf - 1u];
        if(cand < uint(uFrameParams.y) && particles[cand].velLife.w <= 0.0){
            atomicMax(maxLiveSlot, cand); // #1766-R10
            ti = cand; return true;
        }
    }
    return fwAllocChildSteal(ti, true);
}
uniform sampler2D uCollisionTex;
uniform float uHasSceneBg; // 1=背景已上传, 可供暗部亮度采样
// per-type 像素碰撞标志: 17 types packed in 5 vec4 (4 types each)
// uTypePixelCollision[type/4][type%4]: 1.0=启用像素碰撞, 0.0=禁用
uniform vec4 uTypePixelCollision[16];  // #1873R3: 64类型
// #1699R6: 水面线框mask (鱼群活动域限制, 风主#8039"水面mask限制出生和活动范围";
// 出生rejection在cs_emit同源实现) — CPU bindWaterMaskUniforms每帧写入, TEXTURE7
uniform float uWaterMaskActive;   // 1=水面线框mask激活
uniform int   uWaterMaskUvLocal;  // ImageArea模式: FBO即图片矩形
uniform vec2  uWaterMaskScreen;   // (W,H) px
uniform vec2  uWaterMaskCenter;   // mask中心(屏幕px, y向下)
uniform vec2  uWaterMaskDisp;     // mask显示尺寸px
uniform vec2  uWaterMaskCosSin;   // 旋转cos/sin
uniform sampler2D uWaterMaskTex;
// #1955 v17: 最近水点场(TEXTURE8, CPU setWaterMask像素变更时BFS预计算) —
// 每mask cell存最近水点uv(xy=任意水/zw=深水), 查询=一次texelFetch精确取水点。
// 根治8向45°径向步进(窄水带射线整体漏检+52px步长/步数硬编码=图缩放失效)的
// 结构性缺陷, 水域钳制全链(域心/锚点/目标/软推)单源切换。
uniform sampler2D uWaterFieldTex; // RGBA32F res×res
uniform vec2  uWaterFieldInfo;    // (分辨率, 有水1/无水0) bindWaterMaskUniforms
// #1778R7: 世界屏幕尺寸(显示空间=粒子世界坐标域) — mode3出屏wrap等几何
// 语义专用; uCollision保持RT语义(巡航速度=FBO尺度校准, 风主钦定, 勿动!)
uniform vec2  uWorldScreen;
// #1778R19(风主#8383"放大图片鱼游出mask/缩小图片活动范围变小"根治):
// mask矩形中心+半宽高, **鱼模拟域坐标**(y上, 原点=鱼域中心: ImageArea=
// 图片AABB RT局部原点图心 / FullScreen=全屏RT局部原点屏心)。
// 旧waterMaskAt的fx=posPx.x+W/2公式把鱼域当世界屏域 — 仅"图居中+RT==AABB"
// 时误差恰好为0; 缩放后图心偏离屏心(光标锚点缩放)+RT封顶(2x屏像素)/量化
// (256x64块+缩半滞回)使RT≠AABB → 放大=鱼坐标欠缩放=采样误判水内=游出mask;
// 缩小=过缩放=活动范围塌缩。所有mask消费点(waterMaskAt/maskRectIn/waterAt3/
// oob判框/rc3探针/cs_emit出生域)统一走maskLocal19()单公式, C++按scope把
// 矩形换算成鱼域坐标一次到位。
uniform vec4  uFishMaskRect;   // (cx,cy,hw,hh) 鱼域坐标, y上
// #1784R6b(风主): 水波透视T(0~1, 全局) — 生产权威链: Ripple emitter vfxE →
// main_dx11 rp.perspective → dx11ripples → getWindParams → setRippleWindParams
// → ripplePersp_(与mesh VS鱼折射/透视渲染uRippleB.x同源); CPU随
// bindWaterMaskUniforms每帧上传(rAct门控: 水波未激活=0)。消费: 鱼块
// mode3/fsv9/mode4游速图顶×(1-T)。
uniform float uFishPerspT;
// #1805: 水域纵向范围(mask局部v域[top,bot], 全图水域=[0,1]) — 游速透视
// 衰减参考域(与mesh VS上小下大同一来源bindWaterMaskUniforms上传)
uniform vec2  uFishPerspSpan;
// 水面mask采样公共库: maskLocal19/waterMaskAt (#1797 与cs_emit同源统一;
// 依赖的uniform已在上方声明: uWaterMaskActive/uWaterMaskCosSin/uFishMaskRect/uWaterMaskTex)
#include "glsl/common/water_mask.glsl"

// #1915 生物粒子空间管理系统 — 64³格子×4槽位网格(binding=15, 鱼行为域6专用):
// 满格移动约束 + 槽位增量迁移(claim-then-release) + 邻域行为力数据源(分离/
// 群游/捕食躲避)。uBioGrid.x=0时全部路径旁路(零回归); 域=env bounds轴向均分。
uniform vec4 uBioGrid;     // x=enable(1=开) y=predation(1=开) z=悬殊体长倍率(#2033风主钦定2.0) w=eatScale捕食半径系数(默认0.35)
uniform vec3 uBioGridMin;  // 网格域下界(=uBoundsMin.xyz同源)
uniform vec3 uBioGridMax;  // 网格域上界(=uBoundsMax.xyz同源)
#include "glsl/common/bio_grid.glsl"


// #1778R6曾在此定义maskRectIn(图内判定) — #1800后waterAt3图外改贴边最近点
// 求值(不再需要独立图内判定), 无调用者已删; 图内/图外语义见waterAt3。

// #1778R6: mask感知采样 — 图内=mask真值(边缘带赦blur软边)。
// #1778R6b(风主"图片底部等边界还是减速阻挡"): 边缘带(距矩形边<14px)也
// 视为水 — mask栅格blur软边(256res×blur1≈4-8px渐变)在图片最后几像素
// 值<0.5, 软推把它当岸推回=边缘隐形墙; 边缘带放行=鱼流畅穿出图。
// #1778R14c: 边缘带只豁免blur软边(raw>0.25), 不豁免深地(raw≈0)。
// #1778R16曾改"图外=恒陆(图矩形硬边界)"根治"鱼在桌面背景巡游" — 但图边
// 重现隐形墙(#1800风主#8413-5"图边/与图边重叠的mask边不得阻挡鱼的游动")。
// #1800(风主#8413-5): 图外恢复R14f贴边最近点求值 — local钳到矩形内, 逆变换
// 回鱼域采样(maskLocal19逆: pos=center+(c·lx−s·ly, −(s·lx+c·ly))同源y翻转):
//   水贴边处=水面延续(=水, 放行穿出图边, 不改速度方向; "桌面巡游"由oob整鱼
//   出图销毁根治——已扩展到全部鱼模式, 鱼整体出图即刻销毁不滞留);
//   陆贴边处=陆(延伸常量场: 不穿越陆地, 梯度≈0不再产生图边推回)。
// 全部水域消费点(黄金收缩/mode3触岸状态机/软推/锚点让行)单源生效。
float waterAt3(vec2 posPx){
    vec2 rH19;
    vec2 l19 = maskLocal19(posPx, rH19);
    vec2 sPx = posPx;
    if(abs(l19.x) > rH19.x || abs(l19.y) > rH19.y){
        // 图外: 贴边最近点(角域clamp=角点)
        vec2 lc19 = clamp(l19, -rH19, rH19);
        sPx = vec2(uFishMaskRect.x + uWaterMaskCosSin.x*lc19.x
                                    - uWaterMaskCosSin.y*lc19.y,
                   uFishMaskRect.y - uWaterMaskCosSin.y*lc19.x
                                    - uWaterMaskCosSin.x*lc19.y);
    }
    float dE = min(rH19.x - abs(l19.x), rH19.y - abs(l19.y));  // 图外为负<14恒赦
    float raw3 = waterMaskAt(sPx);
    if(dE < 14.0 && raw3 > 0.25) return 1.0;  // 只赦blur软边, 不赦深地
    return raw3;
}

vec3 bioCellCenter(int cell){
    vec3 gsz = (uBioGridMax - uBioGridMin) / float(BIO_DIM);
    return uBioGridMin + (vec3(float(cell & 63),
                               float((cell >> 6) & 63),
                               float((cell >> 12) & 63)) + 0.5) * gsz;
}

// 格子中心必须在鱼真正能停住的域里. 圆盘/方盒外的空格会被边墙挡成贴边滑行.
// diskR>0.5 用圆盘, 否则用方盒. mask开时还得在水里. 不读视角.
// #2032(风主钦定): z(水深)域=生物网格全域 — 深水/浅水由网格决定(格1..62
// 全合法), 与游动域(domExt=0.4×缩放)/视角无关; xy仍按活动域验收。
bool bioWpInside(vec3 ctr, vec3 domCn, vec3 domExt, float diskR){
    vec3 gsz = (uBioGridMax - uBioGridMin) / float(BIO_DIM);
    float padX = gsz.x * 0.75;
    float padY = gsz.y * 0.75;
    if(diskR > 0.5){
        float lim = max(diskR - max(padX, padY), diskR * 0.55);
        if(length(ctr.xy - domCn.xy) > lim) return false;
    } else {
        if(abs(ctr.x - domCn.x) > max(domExt.x - padX, domExt.x * 0.55)) return false;
        if(abs(ctr.y - domCn.y) > max(domExt.y - padY, domExt.y * 0.55)) return false;
    }
    float gzZi = max((uBioGridMax.z - uBioGridMin.z) / float(BIO_DIM), 1e-4);
    return (ctr.z > uBioGridMin.z + gzZi * 1.5 && ctr.z < uBioGridMax.z - gzZi * 1.5);
}

// 网格最外层, 以及活动域墙内一圈, 都是边界格. 边界格算越界.
// #2032: z rim=纯网格层边界(格0/63已在上方判定), 深水/浅水端格1..62全合法
// (旧z域墙rim判定按domExt.z×0.55把两端30%格全标rim=航点内推回中部根源)。
bool bioCellRim(ivec3 c, vec3 domCn, vec3 domExt, float diskR){
    if(c.x <= 0 || c.x >= 63 || c.y <= 0 || c.y >= 63 || c.z <= 0 || c.z >= 63)
        return true;
    vec3 gsz = (uBioGridMax - uBioGridMin) / float(BIO_DIM);
    int ci = c.x + 64 * (c.y + 64 * c.z);
    vec3 ctr = bioCellCenter(ci);
    if(diskR > 0.5){
        float lim = max(diskR - max(gsz.x, gsz.y), diskR * 0.55);
        if(length(ctr.xy - domCn.xy) > lim) return true;
    } else {
        if(abs(ctr.x - domCn.x) > max(domExt.x - gsz.x, domExt.x * 0.55)) return true;
        if(abs(ctr.y - domCn.y) > max(domExt.y - gsz.y, domExt.y * 0.55)) return true;
    }
    return false;
}

int bioMirrorAxis(int v){
    if(v < 0) v = -v;
    if(v > 63){
        v = 126 - v;
        if(v < 0) v = 0;
        if(v > 63) v = 63;
    }
    return v;
}

// 转向后沿"速度挡位×3~6秒"的生物格前进(越界/出水/出圆盘→截断至界内).
// 人已经贴在边界上时, 新方向改向域内.
// #9231(风主): spdOv/durOv>阈值=事件航点(逃离/躲避/捕食/驱离: 最高速度挡位
// ×固定2秒); 否则常规(当前速度×3~6秒)。
int bioStepWp(ivec3 cc, vec3 dir, float salt, vec3 fromPos,
              vec3 domCn, vec3 domExt, float diskR,
              float spdOv, float durOv){
    vec3 d = dir;
    if(length(d) < 0.2)
        d = vec3(cos(salt), sin(salt * 1.3), 0.0);
    d = normalize(d);
    // 航段偏转角: ±20°~±72°(单段不掉头, 掉头由边界折返/逃离承载)
    float ang = (fract(salt * 1.7) < 0.5 ? -1.0 : 1.0) * mix(0.35, 1.25, fract(salt * 3.11));
    vec3 up = (abs(d.z) < 0.85) ? vec3(0.0, 0.0, 1.0) : vec3(0.0, 1.0, 0.0);
    vec3 side = normalize(cross(d, up));
    vec3 nd = normalize(d * cos(ang) + side * sin(ang));
    float gszW = max((uBioGridMax.x - uBioGridMin.x) / float(BIO_DIM), 1e-3);
    vec3 nOut = vec3(0.0);
    bool hit = false;
    // #9226(风主): 边缘附近2格内 → 航点决策避开边缘(方向改向内/切向, 不选朝外)
    float edgeRW = 2.0 * gszW;
    if(diskR > 0.5){
        vec2 rv = fromPos.xy - domCn.xy;
        float rl = length(rv);
        if(rl > max(diskR - edgeRW, diskR * 0.5) && rl > 1.0){
            hit = true;
            nOut = vec3(rv / rl, 0.0);
        }
    } else {
        vec3 rel = fromPos - domCn;
        vec3 lim = max(domExt, vec3(1.0));
        if(abs(rel.x) > lim.x - edgeRW){ hit = true; nOut.x = sign(rel.x); }
        if(abs(rel.y) > lim.y - edgeRW){ hit = true; nOut.y = sign(rel.y); }
        // #2032(风主钦定): z(水深)边缘=生物网格层两端(2格内才内向) — 深水/
        // 浅水端为合法活动区, 旧按domExt.z(0.4×缩放)判边缘=极端层鱼方向恒
        // 被推向中部根源; xy仍按活动域边缘回避。
        float gzZw = max((uBioGridMax.z - uBioGridMin.z) / float(BIO_DIM), 1e-3);
        if(fromPos.z < uBioGridMin.z + 2.0 * gzZw){ hit = true; nOut.z = 1.0; }
        else if(fromPos.z > uBioGridMax.z - 2.0 * gzZw){ hit = true; nOut.z = -1.0; }
        if(hit && dot(nOut, nOut) > 0.5) nOut = normalize(nOut);
    }
    if(hit && dot(nd, nOut) > -0.35)
        nd = normalize(nd - nOut * (dot(nd, nOut) + 0.65));
    // #9226(风主): 航点距离=速度挡位×3~6秒（生物格折算） — 旧"2~10格"固定步
    // 数使快鱼航段过短(频繁换点=边界方向抖动源); 慢鱼相对过长(到达迟滞)。
    // #9231: 事件航点=最高速度挡位×固定2秒(spdOv/durOv覆盖)
    float spdWp = (spdOv > 0.5) ? spdOv : max(length(dir), 1.0);
    float durWp = (durOv > 0.1) ? durOv : (3.0 + fract(salt * 5.7) * 3.0);
    int steps = clamp(int(spdWp * durWp / gszW + 0.5), 1, 60);
    ivec3 st = ivec3(int(round(nd.x * float(steps))),
                     int(round(nd.y * float(steps))),
                     int(round(nd.z * float(steps))));
    if(st.x == 0 && st.y == 0 && st.z == 0){
        if(abs(nd.x) >= abs(nd.y) && abs(nd.x) >= abs(nd.z))
            st.x = (nd.x >= 0.0) ? steps : -steps;
        else if(abs(nd.y) >= abs(nd.z))
            st.y = (nd.y >= 0.0) ? steps : -steps;
        else
            st.z = (nd.z >= 0.0) ? steps : -steps;
    }
    // 航点不得在正上/正下方30°锥内(逃离不经此函数): 竖直步长≤水平步长×√3.
    // #2032(风主钦定"不应该有任何轴向偏好或压制"): 事件航点(spdOv>0.5)
    // 跳过锥约束 — 朝鼠标/逃离方向的深度位移不被水平陪衬稀释; 常规巡游
    // 航点保留锥(生态: 巡游主水平, 深潜/上浮斜向)。
    bool evtC = (spdOv > 0.5);
    if(!evtC && st.z != 0){
        float hxW = sqrt(float(st.x * st.x + st.y * st.y));
        if(hxW < 0.75){
            // 水平被取整抹零: 沿nd水平分量(无则随机)补一条水平步.
            vec2 hW = nd.xy;
            float hlW = length(hW);
            if(hlW < 1e-4){
                hW = vec2(cos(salt * 7.31), sin(salt * 7.31));
                hlW = 1.0;
            }
            hW /= hlW;
            if(abs(hW.x) >= abs(hW.y)) st.x = (hW.x >= 0.0) ? steps : -steps;
            else                        st.y = (hW.y >= 0.0) ? steps : -steps;
        }
        hxW = sqrt(float(st.x * st.x + st.y * st.y));
        float capW = 1.7320508 * hxW;
        if(abs(float(st.z)) > capW)
            st.z = (st.z > 0 ? 1 : -1) * max(int(capW), 1);
    }
    // #9226(风主): 越界/出水/出固定位置圆盘 → 沿方向缩距**截断至界内**
    // (保持方向) — 替代旧"反向(cc-st)+镜像": 反向=到边界掉头, 是底部/边缘
    // 方向跳变源; 截断=鱼朝边界继续游到最近界内点, 下段决策再自然回域。
    ivec3 use = cc;
    {
        for(int kT = 0; kT < 10; ++kT){
            ivec3 cand = cc + st;
            if(cand.x >= 1 && cand.x <= 62 && cand.y >= 1 && cand.y <= 62
               && cand.z >= 1 && cand.z <= 62){
                int ciC = cand.x + 64 * (cand.y + 64 * cand.z);
                vec3 ctrC = bioCellCenter(ciC);
                // 按目标格中心实际仰角复核30°锥(补水平步去竖直步)
                // #2032: 事件航点跳过(同上evtC — 无轴向压制)
                float dzC = ctrC.z - fromPos.z;
                vec2 dhC = ctrC.xy - fromPos.xy;
                if(!evtC && abs(dzC) > 0.0 && dot(dhC, dhC) < dzC * dzC * 3.0){
                    vec2 hW2 = nd.xy;
                    float hlW2 = length(hW2);
                    if(hlW2 < 1e-4) hW2 = vec2(cos(salt * 7.31), sin(salt * 7.31));
                    else            hW2 /= hlW2;
                    ivec3 st2 = ivec3(0);
                    if(abs(hW2.x) >= abs(hW2.y))
                        st2.x = (hW2.x >= 0.0) ? max(steps, 1) : -max(steps, 1);
                    else
                        st2.y = (hW2.y >= 0.0) ? max(steps, 1) : -max(steps, 1);
                    ivec3 cand2 = cc + st2;
                    if(cand2.x >= 1 && cand2.x <= 62 && cand2.y >= 1 && cand2.y <= 62
                       && cand2.z >= 1 && cand2.z <= 62){
                        cand = cand2;
                        ctrC = bioCellCenter(cand2.x + 64 * (cand2.y + 64 * cand2.z));
                    }
                }
                if(bioWpInside(ctrC, domCn, domExt, diskR)
                   && !bioCellRim(cand, domCn, domExt, diskR)
                   && !(uWaterMaskActive > 0.5 && waterAt3(ctrC.xy) < 0.5)){
                    use = cand;
                    break;
                }
            }
            ivec3 stN = ivec3(int(round(float(st.x) * 0.72)),
                              int(round(float(st.y) * 0.72)),
                              int(round(float(st.z) * 0.72)));
            if(stN.x == 0 && stN.y == 0 && stN.z == 0) break;
            st = stN;
        }
        // 缩距到0仍无界内点 → 朝域心1格(兜底, 防航点=自身死循环)
        if(use.x == cc.x && use.y == cc.y && use.z == cc.z){
            vec3 inward = domCn - fromPos;
            ivec3 stI = ivec3(0);
            if(abs(inward.x) >= abs(inward.y) && abs(inward.x) >= abs(inward.z))
                stI.x = (inward.x >= 0.0) ? 1 : -1;
            else if(abs(inward.y) >= abs(inward.z))
                stI.y = (inward.y >= 0.0) ? 1 : -1;
            else
                stI.z = (inward.z >= 0.0) ? 1 : -1;
            use = cc + stI;
        }
    }
    for(int k = 0; k < 4; ++k){
        if(!bioCellRim(use, domCn, domExt, diskR)) break;
        int ciU = use.x + 64 * (use.y + 64 * use.z);
        vec3 inward = domCn - bioCellCenter(ciU);
        if(abs(inward.x) >= abs(inward.y) && abs(inward.x) >= abs(inward.z))
            use.x += (inward.x >= 0.0) ? 1 : -1;
        else if(abs(inward.y) >= abs(inward.z))
            use.y += (inward.y >= 0.0) ? 1 : -1;
        else
            use.z += (inward.z >= 0.0) ? 1 : -1;
        use = ivec3(clamp(use.x, 1, 62), clamp(use.y, 1, 62), clamp(use.z, 1, 62));
    }
    // 终审: 边界内推可能又步回竖直, 仍进30°锥则拉回自身z层(dz=0必在锥外).
    // #2032: 事件航点跳过(同evtC — 无轴向压制).
    if(!evtC){
        int ciE = use.x + 64 * (use.y + 64 * use.z);
        vec3 ctrE = bioCellCenter(ciE);
        float dzE = ctrE.z - fromPos.z;
        vec2 dhE = ctrE.xy - fromPos.xy;
        if(abs(dzE) > 0.0 && dot(dhE, dhE) < dzE * dzE * 3.0)
            use.z = clamp(cc.z, 1, 62);
    }
    return use.x + 64 * (use.y + 64 * use.z);
}

// #1991: 航点z层抽取 — 物种垂直习性在网格z层上的承载。
// #2032(风主钦定): 深水/浅水区完全由生物网格决定, 与游动域(boundsExtF
// 0.4×缩放)/视角无关 — z抽取域=生物网格z全域[gMin.z,gMax.z]均匀+altF
// 习性偏置(±25%全域, clamp域内): 习性只构成分布倾向, 不构成子带限制
// (旧带幅(0.06+0.12×zUse)×domExt.z等一切以domExt为基准的窄带语义废除)。
// 目标层抽取=目标选择(x/y同为随机抽取), 非力/速度/位置钳制; x/y仍由
// bioStepWp沿动量方向步进。全鱼统一调用(#1993: 鱼缸双轨豁免已删)。
int wpZhabit(int cell, float altW, vec3 gMin, vec3 gMax, float salt){
    float rZ = fract(sin(salt * 43.17 + 11.5) * 43758.5453);
    float zQ = clamp(rZ + altW * 0.25, 0.0, 1.0);
    float zTgt = mix(gMin.z, gMax.z, zQ);
    float gzW = max((gMax.z - gMin.z) / 64.0, 1e-3);
    int zc = clamp(int(floor((zTgt - gMin.z) / gzW)), 1, 62);
    ivec3 pc = ivec3(cell & 63, (cell >> 6) & 63, (cell >> 12) & 63);
    if(pc.z != zc) return pc.x + 64 * (pc.y + 64 * zc);
    return cell;
}

// === #9269(风主): 头鱼航点同类避让 ===
// 航点格上下左右前后6个轴向邻格(±x/±y/±z)是否有同种活鱼 — bioCells 直接
// 读格槽(info的species位, ids=0/自身=跳过; 槽释放即ids清零, info残影无害)。
bool wpHasSameSpecies(int cell, uint species, uint selfPid){
    ivec3 c = ivec3(cell & 63, (cell >> 6) & 63, (cell >> 12) & 63);
    for(int a = 0; a < 6; a++){
        ivec3 n = c + ((a == 0) ? ivec3( 1, 0, 0) : (a == 1) ? ivec3(-1, 0, 0)
                        : (a == 2) ? ivec3( 0, 1, 0) : (a == 3) ? ivec3( 0,-1, 0)
                        : (a == 4) ? ivec3( 0, 0, 1) : ivec3( 0, 0,-1));
        if(any(lessThan(n, ivec3(0))) || any(greaterThanEqual(n, ivec3(BIO_DIM))))
            continue;
        uint ciA = uint(n.x) + 64u * (uint(n.y) + 64u * uint(n.z));
        uvec4 idsA = bioCells[ciA].ids;
        uvec4 infA = bioCells[ciA].info;
        for(int s = 0; s < 4; s++){
            if(idsA[s] == 0u || idsA[s] == selfPid) continue;
            if(bioInfoSpecies(infA[s]) == species) return true;
        }
    }
    return false;
}

// #9269(风主): 航点6邻格有同类 → 向前延伸寻找新航点 — 决策起点(cc)沿
// 行进向(dir)每次前移2格重新bioStepWp(航点更前更远, salt递变重抽偏转角),
// 最多4次仍拥挤则接受(防把头鱼推越界/死循环)。事件航点保持事件参数
// (spdOv/durOv); 常规航点经wpZhabit z层抽取。夺食状态机不经此(航点=鼠标锚定)。
int wpAvoidSameSpecies(int cellIn, ivec3 ccIn, vec3 dir, float saltIn,
                       float spdOv, float durOv, uint species, uint selfPid,
                       vec3 fromPos, vec3 domCn, vec3 domExt, float diskR,
                       float altW){
    int cell = cellIn;
    ivec3 cc = ccIn;
    float salt = saltIn;
    for(int kA = 0; kA < 4; kA++){
        if(!wpHasSameSpecies(cell, species, selfPid)) break;
        vec3 dA = (length(dir) > 0.2) ? normalize(dir) : vec3(1.0, 0.0, 0.0);
        cc += ivec3(round(dA * 2.0));                 // 向前延伸2格
        cc = clamp(cc, ivec3(1), ivec3(62));
        salt += 0.618034;                             // 盐递变 → 偏转重抽
        cell = bioStepWp(cc, dir, salt, fromPos, domCn, domExt, diskR, spdOv, durOv);
        if(spdOv < 0.5)
            cell = wpZhabit(cell, altW, uBioGridMin, uBioGridMax, salt);
    }
    return cell;
}

// === #9275(风主): 常规航点避驱离圈 ===
// 驱离激活(attract<0)时常规航点落在影响圈附近会把鱼群引回圈边反复
// 进出(进圈逃→出圈被群游目标拉回=对冲拥堵/满格方格堆积根源);
// #9276(风主钦定): 航点推到**2倍影响半径外**(与事件航点同标准);
// 航点xy沿背离鼠标向推出(世界格clamp 1..62, z层保持)。
// 事件航点不经此(evtDurW已保证出圈距离); 吸引(>0)/无交互原样返回。
int wpAvoidMouse(int cell, float attractM, float vCeM, float vSeM, float pxsM){
    if(attractM >= -0.001) return cell;
    float imgW_M = uBoundsMax.x - uBoundsMin.x;
    float inflR_M = -attractM * imgW_M * 0.5 * 0.165 * uMouseRadiusScale.x;
    vec3 ctr = bioCellCenter(cell);
    vec2 toM_M = vec2(uMouse.x - ctr.x,
                      uMouse.y - (ctr.y * vCeM - ctr.z * vSeM));
    float dM_M = length(toM_M);
    float limM = inflR_M * 2.0;
    if(dM_M >= limM) return cell;                     // 已在2倍圈外
    // 屏面背离向 → 世界xy(#2018逆映射, z小量并入x向近似)
    vec2 awayS = (dM_M > 1.0) ? -toM_M / dM_M : vec2(1.0, 0.0);
    vec2 pushW = vec2(awayS.x, awayS.y * vCeM);
    float pW = length(pushW);
    if(pW < 1e-4) pushW = vec2(1.0, 0.0);
    else          pushW /= pW;
    float needM = limM - dM_M + 60.0 * pxsM;
    vec3 tgtM = vec3(ctr.xy + pushW * needM, ctr.z);
    vec3 relM = (tgtM - uBioGridMin) * float(BIO_DIM)
              / max(uBioGridMax - uBioGridMin, vec3(1e-4));
    ivec3 cM = clamp(ivec3(floor(relM)), ivec3(1), ivec3(62));
    return cM.x + 64 * (cM.y + 64 * cM.z);
}

// === #2033(风主#9267钦定): 夺食四阶段航点状态机 ===
// ①快速转身加速冲向鼠标(航点=鼠标投影点, 逐帧跟随) ②到达后不减速继续前冲
// 3~6身长(航点=前方位置, 进入②时快照) ③减速转弯绕鼠标慢速游2~3秒(航点=
// 鼠标侧方切向点=绕鼠标圆周游) ④循环回①。
// 位置/方向变化唯一源=航点变化 — 废除一切连续场/每帧直改方向(旧穿掠-回转
// 场的航向相对方向正反馈 + #2032事件航点每帧重抽随机方向 = 原地自旋根源)。
// 状态槽: extra3.y=相位(0=未激活/1/2/3), extra2.w=相位起始time(出生清零)。
// 返回航点格(1..62); -1=保持当前航点(②前冲快照段); phOut/t0Out=新状态
// (调用方写回槽; 吸引失活时由调用方清extra3.y=0)。
int attractWpCell(vec3 posW, vec3 velW, vec3 wpCur, bool wpValid,
                  vec2 toM, float vCe, float vSe, float o3,
                  float seedF, float timeF, float reachR,
                  float phIn, float t0In,
                  out float phOut, out float t0Out){
    // 鼠标→世界投影(#2018映射: 屏面(u1,u2)→世界(u1, u2·ce, −u2·se); 俯视
    // Δ=0时恒等鼠标xy — 目标点世界锚定, 与鱼自身航向零耦合=无自旋反馈)
    float tmL = length(toM);
    vec3 dirM = (tmL > 1e-3)
              ? normalize(vec3(toM.x, toM.y * vCe, -toM.y * vSe))
              : vec3(1.0, 0.0, 0.0);
    vec3 mW = posW + dirM * tmL;
    // 绕行侧: 慢变hash(~6s换侧, 与检测端fishO3同周期)
    float tcA = timeF * 0.16 + seedF * 7.13;
    float cycA = floor(tcA);
    float fA = smoothstep(0.85, 1.0, fract(tcA));
    float hA2 = mix(fract(sin(cycA * 93.989 + seedF * 15.781) * 16384.0),
                    fract(sin((cycA + 1.0) * 93.989 + seedF * 15.781) * 16384.0),
                    fA);
    float sideA = (hA2 > 0.5) ? 1.0 : -1.0;
    float orbR = o3 * mix(0.6, 0.9, fract(sin(seedF * 43.7) * 43758.5453));
    // 鼠标侧方切向点(水平面内垂直于鱼→鼠标连线, 同侧保持=绕圆周)
    vec3 rv = posW - mW;
    rv.z = 0.0;
    float rl = length(rv);
    vec3 perp = (rl > 1e-3) ? vec3(-rv.y, rv.x, 0.0) / rl : vec3(0.0, 1.0, 0.0);
    vec3 sideW = mW + perp * sideA * orbR;
    sideW.z = mW.z;
    float ph = (phIn < 0.5) ? 1.0 : phIn;
    float t0 = (phIn < 0.5) ? timeF : t0In;
    vec3 wp = mW;
    bool keep = false;
    if(ph < 1.5){
        // ① 冲向鼠标(逐帧跟随); 到达/超时 → ②
        if(tmL < reachR || timeF - t0 > 4.0){
            vec3 hd = (length(velW) > 1.0) ? normalize(velW) : dirM;
            wp = posW + hd * o3;                  // 前方3~6身长快照
            ph = 2.0; t0 = timeF;
        }
    } else if(ph < 2.5){
        // ② 前冲(航点=快照); 航点丢失重建; 到达/超时 → ③
        if(!wpValid){
            vec3 hd = (length(velW) > 1.0) ? normalize(velW) : dirM;
            wp = posW + hd * o3;
        } else if(length(wpCur - posW) < reachR || timeF - t0 > 2.5){
            wp = sideW;
            ph = 3.0; t0 = timeF;
        } else keep = true;
    } else {
        // ③ 绕行: 航点=鼠标侧方切向点(随位置绕圆); 时长(2~3s)到 → ①
        wp = sideW;
        float dur3 = mix(2.0, 3.0, fract(sin(seedF * 91.13) * 43758.5453));
        if(timeF - t0 > dur3){
            ph = 1.0; t0 = timeF;
            wp = mW;                              // ④ 回①
        }
    }
    phOut = ph; t0Out = t0;
    if(keep) return -1;
    // 世界点→网格格(1..62避rim, 与捕食重生块同法)
    vec3 relA = (wp - uBioGridMin) * float(BIO_DIM)
              / max(uBioGridMax - uBioGridMin, vec3(1e-4));
    ivec3 cA = clamp(ivec3(floor(relA)), ivec3(1), ivec3(62));
    return cA.x + 64 * (cA.y + 64 * cA.z);
}

// 3D噪声公共库: hash33/perlin3D/fbm3 (#1797 与vs/fs粒子shader同源统一)
#include "glsl/common/noise.glsl"
// 闪电路径点: t∈[0,1] 沿电弧延伸; 随 time 抖动 (CS 链式粒子)
vec3 boltPathPoint(vec3 root, float t, float seed, float time, int sv, float jag, float lenPx){
    vec3 p;
    if(sv==2){
        // 云间横闪
        p = root + vec3(mix(-lenPx, lenPx, t),
                        (fract(seed*0.13)-0.5)*40.0 + sin(t*6.0+time*8.0)*18.0*jag,
                        (fract(seed*0.27)-0.5)*50.0);
    } else if(sv==4){
        // 面闪: 扇形网格
        float row = floor(t*6.0);
        float col = fract(t*6.0);
        p = root + vec3((col-0.5)*lenPx*1.35,
                        (0.55-row/6.0)*lenPx*0.95,
                        sin(time*6.0+col*5.0+row)*28.0*jag);
    } else if(sv==7){
        // 球闪: 螺旋绕核
        float ang = t*12.566 + time*4.5 + seed*0.01;
        float rr = lenPx*0.18*(0.35+0.65*sin(t*3.14159));
        p = root + vec3(cos(ang)*rr, (t-0.5)*lenPx*0.55, sin(ang)*rr);
    } else {
        // 云地类: 顶→底延伸
        float drop = lenPx * (0.85 + 0.35*float(sv==1||sv==9));
        p = root + vec3((fract(seed*0.07)-0.5)*lenPx*0.12*jag,
                        mix(drop*0.15, -drop, t),
                        (fract(seed*0.19)-0.5)*lenPx*0.10*jag);
    }
    float w1 = sin(t*14.0 + time*28.0 + seed)*jag*lenPx*0.08;
    float w2 = cos(t*11.0 - time*22.0 + seed*1.7)*jag*lenPx*0.06;
    float w3 = sin(t*17.0 + time*31.0 + seed*0.5)*jag*lenPx*0.07;
    if(sv==2) p += vec3(0.0, w1, w2);
    else if(sv==4) p += vec3(w1*0.4, w2*0.3, w3);
    else if(sv==7) p += vec3(w1*0.3, w2*0.2, w3*0.3);
    else p += vec3(w1, w2*0.25, w3);
    return p;
}

void main(){

    uint idx=gl_GlobalInvocationID.x;
    if(idx>=uint(uFrameParams.y))return;
    Particle p=particles[idx];
    uint ep0=slotEpoch[idx]; // #1766-R3: 帧首epoch快照(环抢索取比对基准)
    if(p.velLife.w<=0.0){
        // === 孤儿粒子回收 (self-healing) ===
        // rotation.z(initLife) > 0 表示待回收。必须先写回清空标记, 再入 freeList —
        // 若先入栈再写回, 同帧 spawn 复用后会被本线程死态覆盖并丢槽。
        if(p.rotation.z>0.0){
            // #1915 生物网格: 孤儿回收安全网释放槽位 (正常死亡在帧末dead分支已
            // 释放并清owner; 此处兜底撕裂/异常路径残留。CAS只释放仍属于自己的槽)
            // #8832: 多格占用版本(体轴分段多槽)
            if(uBioGrid.x > 0.5){
                bioReleaseOwner(idx + 1u, idx);
            }
            if(p.extra.z>0.5){
                uint emId=uint(p.extra.y);
                if(emId<64u){  // #1873: 32→64 (emitterAlive[64]扩容同步, 36发射器时emId32-35泄漏配额)
                    uint old=atomicAdd(emitterAlive[emId],0xFFFFFFFFu);
                    if(old==0u)atomicAdd(emitterAlive[emId],1u);
                }
                // 烟花壳/配额占位消亡: 归还随机种类计数 (TEX_FW_BASE=132)
                if(uint(p.typeColor.x)==13u){
                    uint vk=uint(clamp(p.typeColor.y-132.0,0.0,9.0));
                    uint ok=atomicAdd(fwKindAlive[vk],0xFFFFFFFFu);
                    if(ok==0u)atomicAdd(fwKindAlive[vk],1u);
                }
                p.extra.z=0.0;
            }
            p.rotation.z=0.0;
            // #1766-R5(伪壳根治): 死亡回收改窄写(4B原子分量) — 旧版整体96B写回与
            // 同帧pop者96B新粒子写交错撕裂, "死壳快照extra.w=0×新粒子velLife.w>0"
            // 组合出伪壳(phase=0活壳)→以壳身份每帧喷子→死亡入栈→更多pop交错→
            // 指数雪崩(fwprobe10: crackle95万/GHOST槽49324)。窄写交错极限=误杀
            // 新粒子(有界丢失), 任何交错组合不可能产生 velLife>0+extra.w=0 伪壳。
            if(slotEpoch[idx]!=ep0) return;
            particles[idx].extra.z=0.0;
            particles[idx].rotation.z=0.0;
            memoryBarrier();
            if(slotEpoch[idx]!=ep0) return; // 写回中被索取: 不入栈(偷取者接管)
            // #1766(风主#8321): 守卫改uMaxParticlesPhys(缓冲真实容量) — 旧uFrameParams.y
            // (≈alive*2+512)当栈容量, 排水期入栈位置超窗被丢但freeCount已++ → 死槽
            // 永久泄漏+计数虚高 → 池假满 → 全走环抢(撕裂写温床)
            uint slot=atomicAdd(freeCount,1);
            if(slot<uint(uMaxParticlesPhys))freeIndices[slot]=idx;
        }
        return;
    }

    float dt=uFrameParams.x;
    float time=uWindParams.z;
    uint type=uint(p.typeColor.x);
    // #1873R3 动态类型: 行为域重映射(查表) — 动态注册类型(register_type
    // behavior=X)的全部 type==Xu 物理分支(巡游/鼠标吸引/主鱼块/群游/oob回收)
    // 自动生效; 洄游shapeParam==9与群游邻居过滤见 aliasP 旁路。
    // uTypePhysics/UBO压缩表按重映射后行为域索引(≤16, 零扩容)与CPU端
    // per-type数组写槽对齐(uploadEmitterData tiEff=registry behavior查表)。
    const bool aliasP = (uBehaviorAlias[min(type, 63u)] != type);
    if (aliasP) type = uBehaviorAlias[min(type, 63u)];
    float seed=p.angVel.y;
    float shapeParam=p.angVel.z;
    vec3 pos=p.posSize.xyz; vec3 vel=p.velLife.xyz;
    vec3 posPreSwim = pos;
    vec3 velStep = vel;
    float life=p.velLife.w, initLife=p.rotation.z, size=p.posSize.w;
    float roll=p.rotation.x, pitch=p.rotation.y;
    float rollVel=p.rotation.w, pitchVel=p.angVel.x, yawVel=p.angVel.w;

    // 独立水花/水波: 贴在发射高度, 禁止每帧钉死到 groundY(否则永远沉底全屏闪)
    if(type==14u || type==15u){
        vel.y = 0.0;
        pitchVel = 0.0; rollVel = 0.0;
    }

    // === 类型物理参数 ===
    vec4 tp = uTypePhysics[min(type, 16u)];
    float gravity = tp.x;       // 980 px/s² (统一常量, CPU端 9.8×100)
    float typeBounce = tp.y;    // 类型反弹系数 (冰雹等); 烟花复用=曳尾密度
    float windFactor = tp.z;
    // #1686: 风感度 per-emitter — uTypePhysics.z是per-type表(同type多slot时
    // overrideWind后写覆盖先写→风感度互串)。有归属时读emitters[emId].extraParams.y
    // (CPU uploadEmitterData已写入该emitter override后的tp.windFactor)。
    // 粒子面板没有全局参数, 所有粒子只使用自己的发射器参数(#7985)
    {
        int emIdWf = int(p.extra.y);
        if(emIdWf >= 0 && emIdWf < uEmitterWindCount){
            windFactor = emitters[emIdWf].extraParams.y;
        }
    }
    float turbFactor = tp.w;
    // 烟花: UI「大小」→爆星寿命系数 (turb 槽复用); 禁用统一物理
    float fwStarLifeScale = 1.0;
    if(type==13u){
        fwStarLifeScale = clamp(tp.w, 0.0, 3.0);
        gravity = 0.0; windFactor = 0.0; turbFactor = 0.0;
    }
    // 闪电段/领袖: 无重力, 纯 CS 路径延伸
    if(type==9u){
        gravity = 0.0;
        windFactor = 0.0;
        turbFactor = 0.0;
    }
    // 火焰: 禁风场平移 (歪斜=VS×风感度; 分离=发射域)
    // #1675: 根部固定位置和方向 — 火焰是"喷口锚定的连续焰体", 任何风力/湍流/
    // 声浪/微风都不得移动火焰粒子; 视觉歪斜全部由VS顶点变形承担
    if(type==10u){
        windFactor = 0.0;
        turbFactor = 0.0;   // 湍流漂移力归零 (旧×0.15残余会导致缓慢漂移)
    }
    // 昆虫: 漂浮飞行 (mass=0 → 无重力, 自由飞舞)
    if(type==16u){
        gravity = 0.0;
    }
    // #1679 飞鸟: 漂浮飞行 (mass=0 → 无重力; 目标驱动+鸟群编队在下方专用块)
    if(type==5u){
        gravity = 0.0;
    }
    // #1768 鱼群: 水中巡游 — 无重力(漂浮), 风感度/湍流一并清零(水下鱼不受
    // 风场/微风/声浪, 面板风也不推动鱼漂移; 火焰t10同款处理), 专用游动块(飞鸟同构)接管运动
    if(type==6u){
        gravity = 0.0;
        windFactor = 0.0;
        turbFactor = 0.0;
    }
    // drag 从 mass 推导

    // === 每粒子随机参数 ===
    float seedA = fract(sin(seed * 0.013) * 43758.5453);
    float seedB = fract(sin(seed * 0.0291) * 16384.0 + 0.5);
    float seedC = fract(sin(seed * 0.0737) * 8192.0 + 0.3);
    vec3 noiseOffset = vec3(seedA*500.0, seedB*500.0, seedC*500.0);

    // === 统一物理模型: gravity=980常量, mass决定一切 ===
    // mass > 0 → 下落 (重物)
    // mass < 0 → 上升浮力 (火焰/蒸汽/烟雾)
    // mass ≈ 0 → 漂浮 (蒲公英/萤火虫)
    // 空气阻力 drag = AIR_CONST / max(|mass|, 0.3) → 轻=阻力大(慢), 重=阻力小(快)
    // 终端速度 v_t = sqrt(|gravity| × max(|mass|,0.3) / AIR_CONST)
    // 终端速度 v_t = sqrt(|gravity| × max(|mass|,0.3) / 0.06)
    uint tIdx = min(type, 16u);
    float baseMass = uTypeMass[tIdx/4u][tIdx%4u];
    // #7926: 火星(type4)变体分化 — 质量/重力/阻力 per-variant:
    //   v5萤火虫: mass0漂浮(旧Firefly); v6熔滴/v8流星: 正重力下坠; 其余: 火星默认浮力上升
    // #1726: 流星(sv8)质量3.0 — 致密陨石必须正质量下坠, 绝不允许负质量上升!
    uint svSp4 = (type==4u) ? uint(clamp(p.typeColor.y - 42.0, 0.0, 9.0)) : 0u;
    if(type==4u){
        if(svSp4 == 5u)       baseMass = 0.0;   // 萤火虫: 漂浮
        else if(svSp4 == 6u)  baseMass = 2.0;   // 熔滴: 重质下坠
        else if(svSp4 == 8u)  baseMass = 3.0;   // 流星: 致密陨石 正质量下坠
    }
    // #1726 真实流星(sv8): 弹道物理 —
    //  - 重力×0.16: 高速划落时重力弯曲可忽略, 轨迹近似直线 (真实流星以
    //    11~72km/s进入大气层, 视觉上是一条直线火线而非抛物线)
    //  - 风感度0: 平流层流星不受任何风场/湍流影响
    if(type==4u && svSp4==8u){
        gravity *= 0.16;
        windFactor = 0.0;
    }
    // #1699R6h2(风主): 删除t8按hv强制质量分化 — 完全信任CPU uTypeMass
    // (面板质量滑条per-slot传递: flake默认0.1/变体切换冰雹3/陨石10, 用户可调;
    //  "下落速度和质量相关"→用户改质量滑条→坠速即时变, GPU不再覆盖用户值)
    float absMass = abs(baseMass);
    float massInv;
    if (absMass < 0.01) {
        // 质量为0: 无重力, 高风感度, 自由漂浮
        massInv = 5.0;
        gravity = 0.0;
    } else {
        massInv = (1.0 / absMass) * (0.7 + seedB * 0.6);
        // 负质量 = 浮力上升 (重力反向)
        if (baseMass < 0.0) gravity = -gravity;
    }
    // #1699R6g2(风主: 默认参数雪花落不下来/晃动夸张): mass=0.1→massInv≈10把
    // 通用气动公式(湍流飘移driftMag/升力liftMag/翻滚扭矩)全部×10放大 —
    // driftMag≈gravity×1.2×turb×10≈13000px/s² > 重力13倍 → 雪花被湍流抛着走落不下来。
    // 雪花"轻"已由坠速块(termV)+drag(0.1)+风力直加(不经massInv)表达; 气动响应
    // 封顶=落叶级(massInv≈1.0), 冰雹3/陨石10的massInv 0.33/0.1不受影响
    if(type==8u && massInv > 1.0) massInv = 1.0;
    // === #1815: 纸片per-variant飘落参数(读一次, 质量/阻力/滑翔/摆动/扭矩块共用) ===
    // 默认 fallA=(1,1,0,0) fallB=(0,0,1,1) = 旧硬编码观感(零回归)
    vec4 paperFA = vec4(1.0, 1.0, 0.0, 0.0);   // flutterMul, tumbleMul, yawSpin, swayAmp
    vec4 paperFB = vec4(0.0, 0.0, 1.0, 1.0);   // swayHz, glide, dragMul, massMul
    vec4 paperUser = vec4(0.0);                // #1822 user通道(lua注入代码消费)
    if(type==3u){
        uint pv3 = uint(clamp(p.typeColor.y - float(uTexBase[3]), 0.0, 15.0));
        paperFA   = varParams[3*1024 + pv3*4 + 1];
        paperFB   = varParams[3*1024 + pv3*4 + 2];
        paperUser = varParams[3*1024 + pv3*4 + 3];
        // massMul: 质量感知缩放 — 轻(小)纸片高气动响应/乱舞, 重(大)报纸沉稳
        massInv /= max(paperFB.w, 0.05);
        // ===== #1822: Lua 注入钩子 — 纸片气动特性扩展入口 =====
        // 本体只放标记行: shader.set_inject("cs_paper_aero", code) 注册的
        // GLSL(Lua运行时提交)整行替换此标记 → 重编译 → CS每帧GPU执行。
        // 作用域可见: type(uint)/pv3(纸片变体号)/paperFA,paperFB,paperUser/
        // massInv/gravity/dt/p(seed,vel,pos,rot...)。修改质量/重力/后续
        // drag/翻滚扭矩块消费的参数即可改变气动特性(与VS形变闭环)。
        // @LUA_INJECT:cs_paper_aero
    }
    // 空气阻力系数: 从质量推导
    // 质量为0的粒子(萤火虫/蒲公英): 极低阻力, 保持灵动飞舞
    float drag;
    if (absMass < 0.01) {
        drag = 0.005;  // 萤火虫/蒲公英: 极低阻力→高速漂移→灵动飞舞
        // #7926: 火星熔滴(6)/流星(8) — 液滴/陨铁致密: 略高阻力防秒速坠落
    } else {
        drag = 0.03 / max(absMass, 0.3);
        // #7926: 熔滴(6) — 液滴致密, 略高阻力防秒速坠落
        // #1726: 流星(8) — 陨石烧蚀减速极缓 (0.0004: 1200px/s时减速≈576px/s²,
        //        约半个重力加速度 → 全程高速划落, 末期由烧蚀块接管)
        if(type==4u && svSp4==6u)      drag = 0.015;
        else if(type==4u && svSp4==8u) drag = 0.0004;
    }
    // 冰雹/雨: turb 槽位已被 CPU 写成目标下落速度(px/s), 先取出再随机化真实湍流
    // #1699R3c: 雪flake(hv0-3)剥离冰雹fallTarget统治 — 旧路径flake同冰雹一样
    // 强力对齐fallTargetPx+压横向漂移+风响应×0.25 → 雪花像石头直线砸落(风主#8096)。
    // flake改走专属飘落: 雪速=滑条×0.035+正弦摇摆+翻滚气动
    //   (0.18→0.035: 默认滑条1600→56px/s, 落入真实雪25~60px/s飘逸区间;
    //    288px/s仍是"急雪砸落", 56px/s才是轻雪飘舞)
    // vfxE坠速倍率(emitShift.w, #1699R6h4滑条已删CPU强制1.0)对flake/hv4-9全家族生效。
    float fallTargetPx = 0.0;
    uint hvPhys = (type==8u) ? uint(clamp(p.typeColor.y - 82.0, 0.0, 9.0)) : 0u;
    bool boltMeshFamP = (type==8u && hvPhys >= 4u);   // 冰雹(hv4/5)+陨石(hv6-9)保留坠落物理
    // #1699R8: 特写静态展台 — viewParams.w=closeupStatic(特写API专用, 生产恒0):
    // 旧vfxF8钳制读windEnv.w, CPU对Hail强制1.0(L1156)→钳制从未生效, 特写陨石
    // 全速弹道飞行+拖尾火星浮力上升堆叠 = "光球与岩体分离"残骸拼图真因。
    // 静态展台: 坠落对齐/重力全关, 岩体原地展示形态+双层辉光融合本体,
    // 火星拖尾以零速门放行(火花迸溅绕体)
    int emIdSt = int(p.extra.y);
    bool boltStatic = (type==8u && hvPhys>=4u && emIdSt>=0 && emIdSt<uEmitterWindCount
                       && emitters[emIdSt].viewParams.w > 0.5);
    float vfxEFall = 1.0;                             // 雪雹坠速倍率 (emitShift.w)
    if(type==8u){
        int emIdEf = int(p.extra.y);
        if(emIdEf >= 0 && emIdEf < uEmitterWindCount)
            vfxEFall = max(emitters[emIdEf].emitShift.w, 0.05);
    }
    if(type==7u || type==8u){
        // #1699R9(风主: 雪花/冰雹/陨石 初速=终端坠速, 没落地前一个速度!): famK家族
        // 坠速表(与cs_emit初速严格同表同值, 单源双写): flake0.28(448@1600)/冰雹1.2(1920)
        // /陨铁1.75(2800)/熔岩1.30(2080)/星尘0.95(1520)/焰星2.05(3280)/雨1.0。
        // 旧双源(sqrt(g·m/drag)×14.4质量关联termV=450 vs 初速dir×speedBase=1600)
        // →出生即1600砸落+2.5s收敛段=观感"和陨石一样快"且改坠速"毫无变化"。
        // 现在出生vel=终端坠速, approach仅回弹风扰(起点=终点, 分级approach=坠感保留)
        float famK = (type==7u) ? 1.0
                   : (hvPhys<=3u) ? 0.14 : (hvPhys<=5u) ? 1.2
                   : (hvPhys==6u) ? 1.75 : (hvPhys==7u) ? 1.30 : (hvPhys==8u) ? 0.95 : 2.05;
        // #1699R9: 滑条/特写API速度=0 → 悬停(fallTargetPx=0, 下行重力清零配合),
        // 删旧clamp下限80(曾把特写冰雉抬到96px/s坠出采集画面)
        fallTargetPx = (turbFactor > 0.5)
                     ? clamp(turbFactor, 80.0, 3000.0) * vfxEFall * famK : 0.0;
        // #1699R5e/R6f: 湍流响应(陨石0.60/冰雹0.45/雨0.06) + flake 1.1轻灵摇摆
        turbFactor = (type==8u) ? ((hvPhys>=6u) ? 0.60 : (hvPhys<=3u) ? 1.1 : 0.45) : 0.06;
    }
    // #1815 glide(纸片滑翔): 重力按滑翔系数衰减 — 信纸大面滑翔缓降,
    // 报纸/纸屑 glide=0 观感不变; drag/massMul独立控制终端速度层次
    if(type==3u && paperFB.y > 0.001)
        gravity *= clamp(1.0 - 0.85 * paperFB.y, 0.15, 1.0);
    gravity *= (0.8 + seedA * 0.4);
    if(boltStatic) gravity = 0.0;   // 特写静态展台: 零重力 (mesh陨石原地展示)
    // #1699R6h4(风主#8139: 雪花下落速度×4毫无改善的根因修复): flake(hv0-3)垂直
    // 运动全权接管 — 旧通用重力(980px/s²)+二次阻力(dragK≤0.1)在坠速块approach
    // 之前持续对抗, 平衡解 dragK·u²+r·u = g+r·T 中 g 项主导 → 实测坠速被
    // sqrt(g/dragK)≈110-170px/s 地板钉死, termV系数7.2→14.4翻倍观感几乎不变
    // (风主"改了这么多代码毫无改善"的物理根因)。现在: 重力/阻力清零(捕获
    // gFall/dragFall供termV质量物理公式), flake垂直速度=termV精确可达:
    // 默认mass0.1 → sqrt(980×0.1/0.1)×14.4≈450px/s = 旧实测110×4 兑现×4;
    // 质量滑条单调加速(m0.3→1040/m1.0→2600)。drag必须=0(非小值!):
    // 二次阻力dragK×v²在450px/s下drag0.002→405px/s²上向减速, 会把平衡
    // 压到-320(实测); flake的vel.xz由摆动块一阶趋近全权接管, 阻力无职可司
    // #1699R6h4(风主#8139): flake(hv0-3)垂直运动全权接管 — 旧通用重力+二次阻力
    // 与坠速approach对抗把坠速钉死。#1699R9: 匀速语义下重力/阻力必须清零
    // (初速=终端坠速, 重力在则恒速段被加速破坏); 风扰由approach回弹。
    // fallTargetPx=0(特写/滑条0)=悬停也清零(否则自由落体破坏悬停)
    if(type==8u && (hvPhys<=3u || fallTargetPx < 0.5)){
        gravity = 0.0;
        drag = 0.0;
    }
    // #1699R5e: hv6-9火流星风感度保底 — 高空等离子体受风横推可见(风向滑条生效)
    // #1699R6g(风主: 风30雪花只偏移一点点, 参照树叶): 雪flake飘落块drift缩水
    //           3.5→1.5 + CPU默认windFactor 0.12→0.8(轻雪高风感) —
    //           滑条风感度是用户全权控制, GPU不再保底压制滑条低段
    if(type==8u && hvPhys>=6u) windFactor = max(windFactor, 0.45);
    if(type==8u && hvPhys==4u) windFactor = max(windFactor, 0.30);
    if(type==8u && hvPhys==5u) windFactor = max(windFactor, 0.30);
    if(type!=7u && type!=8u && type!=9u)
        turbFactor *= (0.6 + seedC * 0.8);

    float speed=length(vel);
    vec3 velDir=speed>0.01?vel/speed:vec3(0,-1,0);

    // === 形状分类 ===
    float aspectOrFlat = shapeParam;
    bool isFlat = (type<=3u) && aspectOrFlat > 0.1; // 仅叶/纸; 鱼群(t6)走专用游动块(飞鸟同构), 不算扁平气动
    bool isLight = (type<=2u || type==6u || type==7u); // Leaf/Petal/Dandelion/鱼群(漂浮无落地)/Rain: no bounce on ground
    float aspect = shapeParam; // leaf=aspect ratio

    // ================================================================
    // 力计算
    // ================================================================
    vec3 accel = vec3(0);

    // --- 屏幕尺度补偿: 4K屏幕上同样的绝对像素加速度视觉效果小7倍 ---
    // 所有力按1080p基准归一化, 让物理效果在不同分辨率下视觉一致
    float screenScale = max(uCollision.w, uCollision2.x) / 1080.0;

    // --- 1. 重力 (统一980 px/s², 负质量自动反向=浮力上升) ---
    accel.y -= gravity;
    // buoyancy已废弃 — 统一用负质量实现上升

    // --- 2. 风场(3D Perlin) ---
    // #1655 per-emitter 风场: 粒子 extra.y = 发射器索引 → emitters[em].windEnv
    // 每个emitter独立的面板风力×风向(xyz前两分量)与湍流强度(z);
    // 无归属(emId越界)时回退 uWindBase (CPU恒0: 无归属=无风, #1686无全局面板风)
    vec3 emWindBase = uWindBase.xyz;
    float emWindTurb = uWindBase.w;
    {
        int emId = int(p.extra.y);
        if(emId >= 0 && emId < uEmitterWindCount){
            vec4 wenv = emitters[emId].windEnv;
            emWindBase = vec3(wenv.x, wenv.y, 0.0);
            emWindTurb = wenv.z;
        }
    }
    vec3 wp = pos*uWindParams.x + vec3(0, time*uWindParams.y, 0) + noiseOffset*0.1;
    vec3 wn = vec3(perlin3D(wp), perlin3D(wp+vec3(100)), perlin3D(wp+vec3(200)));
    // #1686h: 云雾/烟雾面板风响应倍率 (风主指示: 烟雾×5, 云雾×2 —
    // 基础倍率太微弱, 风力滑条视觉可见)。只放大面板风+湍流项,
    // 微风/声浪按各自系数缩放不放大。
    float cloudWindMul = (type==12u) ? 5.0 : ((type==11u) ? 2.0 : 1.0);
    vec3 windForce = (emWindBase*100.0*cloudWindMul + wn*emWindTurb*50.0*cloudWindMul*turbFactor) * windFactor;
    // 微风/声浪风力: per-type系数(uTypeWindScale)控制各emitter的响应倍率
    // 所有粒子类型都受微风/声浪影响 (系数为0时自然不受力)
    // 注意: 不乘windFactor — windFactor只控制基础Perlin风场;
    //       微风/声浪系数本身就是per-type的独立控制, 不应被windFactor=0的类型(火/闪电/烟花)屏蔽
    // 注意2: 外部风力(微风/声浪)不乘massInv, 用与风力值匹配的固定系数;
    //        质量0的昆虫(massInv=5)不能被放大, 质量5的落叶(massInv=0.2)也不能被缩小
    // #1686: extWindN 提升作用域 — t11/t12 动态平流上限需要归一化外部风力
    //   (breezeScale/airwaveScale 默认 20000/15000 ≈ 满档, /80000与/30000归一到0~1)
    // #1686b: 云雾/烟雾 平流改 per-emitter drive —
    //   drive = max(|本emitter面板风|×windFactor/12, 归一化外部风(本emitter系数))
    //   旧版取 per-type uTypeWindScale 首个emitter值, 多类型共存时互相覆盖 →
    //   修改烟雾风参数导致云雾速度变化(用户实测)。粒子面板无全局参数!
    //   windEnv.z 槽复用: CPU uploadEmitterData 已把 windTurbulence 存 z;
    //   云雾/烟雾的 drive 由本处用 emWindBase/emWindTurb/windFactor + 本emitter
    //   的微风/声浪系数(emitters[emId].normalWind.zw)直接计算, 不再依赖全局表。
    float extWindN = 0.0;
    float cloudAdvDrive = 0.0; // #1686b: t11/t12 本粒子所属emitter的平流drive
    {
        // #1699R6: 微风/声浪系数 per-emitter【全类型】 —
        // 风主#8039: 粒子面板的独立环境参数必须全部生效, 禁止per-type聚合表
        // (旧uTypeWindScale同类多emitter后写覆盖 → 调一个全变)
        float breezeScale = 0.0;
        float airwaveScale = 0.0;
        int emIdBs = int(p.extra.y);
        if(emIdBs >= 0 && emIdBs < uEmitterWindCount){
            breezeScale = emitters[emIdBs].normalWind.z;
            airwaveScale = emitters[emIdBs].normalWind.w;
        } else {
            // 无归属(越界)回退 per-type 表(旧语义)
            uint pairIdx = (type % 2u) * 2u;
            breezeScale = uTypeWindScale[type/2u][pairIdx];
            airwaveScale = uTypeWindScale[type/2u][pairIdx + 1u];
        }
        // #1666: 火焰(type10)禁微风/声浪平移力 — 火焰粒子位置不受外部风改变,
        // 微风/声浪与面板风统一在 VS 顶点剪切(uEnvWindExt)共同决定火焰倾斜形态
        // #1726: 流星(sv8)同禁 — 平流层陨石不受微风/声浪, 弹道直线
        // R10f(A4风主#8039): 鱼群(t6)同禁 — 水下鱼不受微风/声浪(系数默认也应为0,
        // 此处类型级硬禁=用户误调大系数也不破坏水下物理)
        if(type != 10u && type != 6u && !(type==4u && svSp4==8u)){
            // 微风力: 直接施加, 不经massInv, 系数含100放大
            windForce += uBreezeWind.xyz * breezeScale * 100.0;
            // 声浪力: 直接施加, 不经massInv, 系数含100放大
            windForce += uAirwaveWind.xyz * airwaveScale * 100.0;
        }
        // 归一化外部风强度(0~1): 供 t11/t12 平流上限动态扩展 (#1686)
        float bN = clamp(breezeScale / 80000.0, 0.0, 1.0);
        float aN = clamp(airwaveScale / 30000.0, 0.0, 1.0);
        extWindN = max(extWindN, bN * clamp(length(uBreezeWind.xyz) * 10.0, 0.0, 1.0));
        extWindN = max(extWindN, aN * clamp(length(uAirwaveWind.xyz) * 2.5, 0.0, 1.0));
        if(type==11u || type==12u){
            cloudAdvDrive = clamp(length(emWindBase) * windFactor / 12.0, 0.0, 1.0);
            cloudAdvDrive = max(cloudAdvDrive, extWindN);
        }
    }
    accel += windForce;

    // --- 3. 多尺度湍流飘移 (v4: 大幅增强, 加入阵风和多层频率) ---
    // 三层频率叠加:
    //   低频: 阵风事件(2-5s周期), 改变整体飘移方向 → 大幅S形轨迹
    //   中频: 可见飘动(0.5-1s周期), 产生曲线飘落路径
    //   高频: 细微抖动(0.1-0.2s周期), 翅膀般颤动
    float turbUI = max(emWindTurb, 0.2); // #1655: 湍流强度 per-emitter
    
    // 低频: 阵风方向变化 (每粒子不同相位)
    vec3 gustDir = vec3(
        perlin3D(vec3(seed*0.1, time*0.3, 0.0) + noiseOffset*0.01),
        perlin3D(vec3(seed*0.1, time*0.3, 50.0) + noiseOffset*0.01) * 0.2,
        perlin3D(vec3(seed*0.1, time*0.3, 100.0) + noiseOffset*0.01) * 0.5
    );
    
    // 中频: 可见飘移
    vec3 dp = pos*0.015 + noiseOffset + vec3(time*2.5, -time*1.5, time*1.2);
    vec3 driftForce = vec3(
        fbm3(dp),
        fbm3(dp + vec3(17.3, 0, 0)),
        fbm3(dp + vec3(0, 0, 43.7)) * 0.4
    );
    
    // 高频: 细微颤动 (仅轻粒子)
    vec3 dp2 = pos*0.05 + noiseOffset*2.0 + vec3(time*12.0, -time*8.0, time*6.0);
    vec3 jitter = vec3(
        perlin3D(dp2),
        perlin3D(dp2 + vec3(5.0, 0, 0)),
        perlin3D(dp2 + vec3(0, 0, 13.0))
    );
    
    // 合并三层: 低频0.6 + 中频1.0 + 高频0.3
    vec3 totalDrift = gustDir * 0.6 + driftForce + jitter * 0.3;
    
    // 飘移强度: 对轻粒子大幅增强(下落速度的80-150%), 屏幕尺度补偿
    float driftMag = abs(gravity) * 1.2 * max(turbFactor, 0.3) * turbUI * massInv * screenScale;
    if(abs(gravity) < 1.0) driftMag = 150.0 * turbFactor * turbUI * massInv * screenScale;
    // #1699R6g2: flake湍流飘移与质量解耦 — 锚定坠速(飘移加速度≈坠速度级):
    // 通用公式(gravity×1.2×turb×massInv)在mass0.1下≈1300px/s²(经massInv封顶1.0),
    // 相对坠速56px/s仍偏大; 雪花摆飘加速度≈坠速×1.2×湍流 = 温和摇摆不夺下落
    if(type==8u && hvPhys <= 3u) driftMag = fallTargetPx * 0.6 * turbUI * screenScale;  // #1699R9: 锚回224基准
    // #1726 流星(sv8): 弹道直线 — 湍流漂移几乎归零 (仅余1%微扰保持火花活感)
    if(type==4u && svSp4==8u) driftMag *= 0.01;
    // 萤火虫与落叶同套 2D 飘移 (压 Y); 仅略抬 Z 分量做前后景深, 禁止另写 wander/dart
    totalDrift.y *= 0.2;
    // #1679: 飞鸟(type5)改走目标驱动飞行(下方专用块), 此处禁用飘移Z增强
    // (type5的统一飘移在飞行块内被抵消: 见飞行块 basicAccel 差分)
    // 昆虫: Z飘移增强(更多前后景深飞舞感)
    if(type==16u) totalDrift.z *= 1.4;
    // #7926: 火星萤火虫(sv5) — 旧Firefly vfxA=2.0飘移倍率 + Z×1.35 (游走+前后景深)
    if(type==4u && svSp4==5u){ totalDrift *= 2.0; totalDrift.z *= 1.35; }
    accel += totalDrift * driftMag;

    // --- 3.5 昆虫/飞鸟鼠标交互力 ---
    // attract参数: 正=吸引绕飞, 负=驱散; 绝对值0~1对应影响半径=图片宽度×|attract|/2
    // #8296(风主): 负值驱散距离过大 — 驱散影响半径×0.33 (吸引不变)
    // 昆虫/飞鸟是活体自行飞行, 鼠标交互力与质量无关
    // #1667: uMouse.z 改为「归一化激活度」(符号=当前操作极性, 幅度=动态调制: cooldown/长按渐变);
    //        实际attract = 激活度 × 本发射器|vfxC| → 多昆虫发射器各自强度, 不再互串。
    //        无归属(emId越界)粒子回退旧全局语义(uMouse.z原值)。
    // #1679/#1699: 飞鸟与鱼群同享鼠标交互 (vfxC语义与昆虫一致)
    // #1778R3(风主): 鱼群鼠标交互转向语义状态 — 鼠标块写入, 鱼块(L1640+)消费。
    // 根因: 斥力直推vel在俯视/斜俯视下推的是vel.y(屏幕纵向≈世界Y), 而
    // yaw=atan(-vx,-vz)对vel.y不敏感 → 头不动身体横滑=倒退; 且15000px/s²
    // 一帧Δv=240px/s≫巡航40。改记录期望行进向由鱼块旋转行进向(转向语义)。
    // #1778R6(风主#8346-2): 驱离/吸引统一转向链 — steerW>0即偏转;
    // steerOrbit=吸引轨道模式(转向更柔和, 鱼块取低转速); R5的vel直转已废
    // (与槽位恢复打架=负值挤一小团根因), 吸引直推accel已废(per-fish随机
    // 切向orbitSign=正值分两团根因, 改emitter派生=整群同向绕行)。
    vec2 fishSteerDir2 = vec2(0.0);
    // #2018(风主#9142): 期望行进向的世界z分量(纵深通道) — (fishSteerDir2,
    // fishSteerDirZ)=单位3D方向; 俯视锚Δ=0时恒0=旧2D零回归
    float fishSteerDirZ = 0.0;
    float fishSteerW = 0.0;
    // #1909R2b: 视补偿后的鼠标S系坐标(鼠标块写入; 群锚点导向/鱼块消费;
    // 默认Δ=0时=uMouse.xy恒等)
    vec2 fishMouseCpS = uMouse.xy;
    // #2018(风主#9142): 鱼光标【视线】补偿角 Δ=camEffAng(检测端写入;
    // 默认1/0=Δ0俯视锚恒等) — 光标是过屏幕点的视线非S系点:
    //   垂距=|(mx−px, my−viewY)|, viewY=[Rx(Δ)pos].y=鱼视投影y;
    //   屏向(u1,u2)→世界方向=(u1, u2·ce, −u2·se) (Rx(−Δ)逆映射)
    float fishViewCe = 1.0;
    float fishViewSe = 0.0;
    // #1790R3: fishSteerOrbit编码 — [0,1]=驱离/穿掠敏捷段转身权重(0=纯直线
    // 冲刺, 1=吸引回转绕弧); +2.0偏移=吸引语义(消费端解码orb=w-2·attr, 省
    // 独立flag寄存器 — 全kernel寄存器压力敏感: 附加局部数组曾致鸟/雹2×回归)
    float fishSteerOrbit = 0.0;
    // #1790R4(风主#8402/#8403): 群锚点鼠标导向用发射器级attract(门控后,
    // 全体成员同值=编队一致; 无状态纯函数, 行为目标级无速度/位置硬改)
    float fishMouseAttract = 0.0;
    // #1993(统一世界系): 鼠标交互=统一2D管道 — 世界系水面xy(内置鱼群原路径),
    // 全鱼(含动态鱼缸aliasP, 行为域已重映射type6)同路径; 光标域=pos.xy同系。
    // ⚠禁局部数组(寄存器压力, 鸟/雹曾2×回归), 仅标量+vec2
    float fishO3 = 0.0;                // 游离距离=3~8身长(hash, 影响半径扩容)
    if(type==16u || type==5u || type==6u){
        // === #1909R2b(风主#8780): 真3D鼠标视补偿 ===
        // 视角θ下光标是视线不是S系点(世界随Rx(Δ)刚体旋转, Δ=θ−锚角: #1993
        // 全鱼锚90°(世界系水面xy+z水深)/鸟·昆虫锚0°) — 光标按本粒子当前视深
        // zV=[Rx(Δ)·pos].z 反变换回S系: 家族A(鸟/昆虫/动态非鱼)聚拢到光标的
        // 【屏幕】位置(默认Δ=0恒等=原行为); 鱼走type==6u分支(光标与pos.xy同系,
        // 零视补偿)。
        vec2 mousePos = uMouse.xy;
        {
            int emIdVc = int(p.extra.y);
            if(emIdVc >= 0 && emIdVc < uEmitterWindCount){
                float tVc = clamp(emitters[emIdVc].viewParams.x, 0.0, 1.0);
                bool wfVc = emitters[emIdVc].viewParams.y > 0.5;
                bool swVc = emitters[emIdVc].viewParams.w > 0.5;
                if(wfVc && abs(tVc - 0.5) < 0.001) tVc = 0.0;  // 水面鱼未动滑条=俯视(同VS)
                if(swVc) tVc = 0.5;                            // 特写展台=平视(同VS)
                float angVc = (tVc < 0.5) ? mix(1.5708, 0.0, tVc*2.0)
                                          : mix(0.0, -1.5708, (tVc-0.5)*2.0);
                // #1993(统一世界系): 鱼类(行为域6, 含动态鱼缸)锚恒90°=
                // 世界系水面xy+z水深(与内置鱼群同系) — dVc仅剩鸟/昆虫等
                // 家族A的鼠标视补偿用(鱼走type==6u原2D路径)。
                float anchorVc = (type==6u && !swVc) ? 1.5708 : 0.0;
                float dVc = angVc - anchorVc;
                if(type == 6u){
                    // #2018(风主#9142): 鱼=环绕相机(world随Rx(Δ)投影, Δ=dVc=
                    // camEffAng, tVc修正链与VS同源) — 光标必须是视线非S系点。
                    // 旧#1993零补偿把屏点当水面xy点: 侧视(Δ=−90°)下屏纵=世界z
                    // 而检测比pos.y(纵深轴)=域错位=交互近乎失效根因。
                    fishViewCe = cos(dVc);
                    fishViewSe = sin(dVc);
                    // 鱼: 光标与pos.xy同系(世界系水面xy), 游动不读视角(#1993)。
                    // (mask/显示域判定仍用屏点uMouse.xy; 垂距补偿在toMouse处)
                    mousePos = uMouse.xy;
                } else if(abs(dVc) > 1e-5){
                    float cdVc = cos(dVc), sdVc = sin(dVc);
                    float zVv = pos.y*sdVc + pos.z*cdVc;    // 本粒子视深=[Rx(Δ)pos].z
                    mousePos = vec2(uMouse.x, uMouse.y*cdVc + zVv*sdVc);
                }
            }
        }
        fishMouseCpS = mousePos;   // #1909R2b: 补偿值供群锚点导向/鱼块消费
        float attract = uMouse.z;       // 归一化激活度 -1~1 (CPU端已除以|面板vfxC|)
        // #1699R9d(风主#8039): 水面线框内的鱼群 — 鼠标吸引/驱散/点击散开
        // 忽略水面范围外的鼠标事件 (鼠标不在水内→整个交互块跳过):
        // 1) 线框mask激活 → waterMaskAt采样鼠标点 (与出生/活动限制同源判定;
        //    注意uWaterMaskActive<0.5时waterMaskAt恒返1.0, 故必须显式分支)
        // 2) mask未激活但CPU判定水面鱼(GL水波sim激活→图片显示矩形=水面,
        //    emitterWaterFish fallback同语义) → uBounds显示矩形判定
        // 非水面鱼(viewParams.y≤0.5)/无归属粒子不受任何影响
        bool waterMouseIgnore = false;
        {
            int emIdAt = int(p.extra.y);
            if(emIdAt >= 0 && emIdAt < uEmitterWindCount){
                attract *= abs(emitters[emIdAt].velParams.z); // per-emitter |vfxC| 强度
                // #1699R9e(风主#8039): 发射位置为固定位置且半径>0 — 鼠标吸引/驱散/
                // 点击散开忽略发射半径范围外的鼠标事件 (飞鸟/昆虫/鱼群统一;
                // 半径==0点发射器无鼠标域限制, 交互全图生效)
                int emModeAt = int(emitters[emIdAt].extraParams.x + 0.5);
                // #1803(风主#8417): 发射位置为全图(0)/顶部(1)/底部(2)时, 鼠标交互
                // 不限制在水面mask内 — 仅mode3(逆风侧)/mode4(固定位置)保留mask限制
                if(emitters[emIdAt].viewParams.y > 0.5 && emModeAt != 0 && emModeAt != 1 && emModeAt != 2){
                    float mIn = (uWaterMaskActive > 0.5)
                        ? waterMaskAt(mousePos)
                        : ((mousePos.x > uBoundsMin.x && mousePos.x < uBoundsMax.x &&
                            mousePos.y > uBoundsMin.y && mousePos.y < uBoundsMax.y) ? 1.0 : 0.0);
                    if(mIn < 0.5) waterMouseIgnore = true;
                }
                if(emModeAt == 4){
                    // R17: 鱼原生坐标(与其他类型一致) — posShape.xy/sizeDir.xy即屏幕域
                    // #2007评估(风主#9113③): 盘检查语义对鱼合理, 维持 — mode4鱼活动域
                    // 被域钳块(目标回返diskWp·0.98)恒钳盘内=鱼永不离开圆盘, 盘外鼠标
                    // 无鱼可交互; 检查按emitter mode判定(类型无关, 动态鱼类自动同权),
                    // 放开反致盘外鼠标把贴盘边缘鱼持续拽向盘边堆积。
                    float radAt = max(abs(emitters[emIdAt].sizeDir.x),
                                      abs(emitters[emIdAt].sizeDir.y));
                    if(radAt > 0.5 && distance(mousePos, emitters[emIdAt].posShape.xy) > radAt)
                        waterMouseIgnore = true;
                }
            }
        }
        if(!waterMouseIgnore){
        // #1790R4: 发射器级attract(全体成员同值) — 群锚点鼠标导向消费;
        // 仅type6鱼块读取(鸟/昆虫不消费, 赋值无害)
        fishMouseAttract = attract;
        float scatter = uMouse.w;       // 瞬时散开冲量 (全局, 点击散开对所有昆虫生效)
        // R17: 鱼原生屏幕坐标 pos.xy — accel积分式物理下鼠标力直接生效
        // #1993: 检测域=世界系水面xy(mousePos与pos.xy同系), 全鱼统一
        // #2018(风主#9142): 鱼=光标视线垂距(屏域) — viewY=[Rx(Δ)pos].y为鱼
        // 视投影y, 垂距=|(mx−px, my−viewY)|=屏上点到光标屏距(正交相机下
        // =点到视线垂距精确值); Δ=0(俯视锚)时viewY≡pos.y恒等旧2D零回归。
        vec2 toMouse = mousePos - pos.xy;
        if(type == 6u)
            toMouse.y = uMouse.y - (pos.y*fishViewCe - pos.z*fishViewSe);
        float dist = length(toMouse);
        // 影响半径: |attract| × 图片宽度/2
        // #8296(风主): attract<0驱散时半径×0.33 (驱散距离过大, 吸引分支不变)
        // #1790R5(风主06:44): 鱼恢复×0.33 — R4废除后负值半径过大; 鱼和昆虫/
        // 飞鸟统一原样; 滑条|attract|→0时半径→0(公式天然满足)。
        // #9276(风主): 驱散半径再减半 0.33→0.165 (实测过大)。
        // #1867(风主#8619): ×uMouseRadiusScale.x — FS全屏粒子世界=窗口(常远
        // 小于用户放大图片的AABB), 半径体感太小 → FS设2.0(主系统1.0不变)。
        float imgW = uBoundsMax.x - uBoundsMin.x;
        float influenceR = abs(attract) * imgW * 0.5
                         * ((attract < 0.0) ? 0.165 : 1.0)
                         * uMouseRadiusScale.x;

        // #2033(风主#9267钦定): 鱼吸引=四阶段航点状态机(见attractWpCell)
        // — 本块仅产出**激活信号**(fishSteerW=falloff / fishSteerOrbit>1.5
        // 吸引标记 / fishO3游离距离供状态机航点步长), 旧穿掠-回转连续场的
        // 目标偏转消费已废除(航向相对方向正反馈=原地自旋根源)。
        // 影响半径容纳完整夺食活动域(1.9×O3+60)。⚠禁局部数组(动态索引→
        // 编译器提升出分支=全类型粒子局部内存代价, 鸟/雹实测2×帧率回归):
        // 物种身长比例用三元链内联(与鱼块spSF表同值)。
        float fishOrbSide71 = 0.0;    // 回转侧向系数(-1~+1连续, 侧偏/前导δ共用)
        float fishOrbMag71 = 1.309;   // 回转侧偏幅度rad(45°~90°每循环hash)
        float fishLead71 = 0.0;       // 前导侧偏角δ(rad): 穿掠线方向随机漂移
        if(type == 6u && attract > 0.0){
            int fsvM = clamp(int(shapeParam + 0.5), 0, 9);
            float spScL = (fsvM == 0 || fsvM == 5) ? 1.00
                         : (fsvM == 1 || fsvM == 6) ? 3.00
                         : (fsvM == 4 || fsvM == 8 || fsvM == 9) ? 4.00 : 5.00;
            // 每循环hash: floor(time·0.16+seed)为循环号, 末15%淡入下一循环
            // (无状态纯函数; 鱼类航段hash同法)
            float tcI = time * 0.16 + seed * 7.13;
            float cycI = floor(tcI);
            float fI = smoothstep(0.85, 1.0, fract(tcI));
            float h1a = fract(sin(cycI * 12.9898 + seed * 78.233) * 43758.5453);
            float h1b = fract(sin((cycI + 1.0) * 12.9898 + seed * 78.233) * 43758.5453);
            float h2a = fract(sin(cycI * 93.989 + seed * 15.781) * 16384.0);
            float h2b = fract(sin((cycI + 1.0) * 93.989 + seed * 15.781) * 16384.0);
            float h3a = fract(sin(cycI * 45.123 + seed * 31.717) * 8192.0);
            float h3b = fract(sin((cycI + 1.0) * 45.123 + seed * 31.717) * 8192.0);
            float rOL = mix(h1a, h1b, fI);
            float rOS = mix(h2a, h2b, fI);
            float rOM = mix(h3a, h3b, fI);
            float bodyL71 = size * spScL * 1.75 * max(screenScale, 0.05);
            float imgW71 = uBoundsMax.x - uBoundsMin.x;
            // #8854R14→#2033(风主#9267钦定): 游离距离=3~6身长(O3=3+3·rOL,
            // hash per-fish per循环) — 30pxS纯数值下限(防零距离)。
            fishO3 = clamp((3.0 + 3.0 * rOL) * bodyL71,
                           30.0 * max(screenScale, 0.05),
                           imgW71 * 0.34);
            fishOrbSide71 = rOS * 2.0 - 1.0;            // 连续侧向(无符号阶跃)
            fishOrbMag71 = mix(0.785, 1.571, rOM);      // 回转侧偏45°~90°
            fishLead71 = fishOrbSide71 * (0.5 + 0.6 * rOM);  // 前导δ=±28~63°
            influenceR = max(influenceR, 1.9 * fishO3 + 60.0);
        }

        // (#8854R7历史注: R7兴趣门/R8饱食衰减已废除 — 回归#1871纯穿掠-回转场;
        //  #1993: R14夺食3D状态机随鱼缸双轨删除, 全鱼统一2D穿掠-回转管道)

        if(dist > 1.0 && abs(attract) > 0.001 && dist < influenceR){
            vec2 dir = toMouse / dist;  // 指向鼠标的单位向量
            // falloff: 线性衰减(中心=1, 边缘=0), 不平方避免过度衰减
            float falloff = 1.0 - dist / influenceR;

            if(attract > 0.0){
                if(type == 6u){
                    // #1790(风主#8396"聚集成小团效果垃圾"): 鱼吸引=穿掠-回转
                    // 循环(替代R2c目标恒指鼠标=近距arrive减速+全群同点聚团)。
                    // 无状态镜像前导目标场: toT = (鼠标-pos) + 航向ĥ×O3 —
                    //   接近段: toT≈过鼠标随机3~8身长的前方点 → 快速穿掠
                    //     (转身权重→0, 速度×1.3巡航=风主钦定穿掠速度);
                    //   越过O3点: toT连续过零翻转到身后 → 慢速回转
                    //     (转身权重→1: 速度×0.5巡航+方向±75°随机侧偏
                    //     =每鱼随机左右绕1/4圈弧转身);
                    //   回转对准后再次快速穿回鼠标, 如此循环(连续场无翻转点
                    //   无状态机; 前导点冻结于冲刺方向=越过点前不折返)。
                    // #1869(风主#8621"原地快速绕自身旋转转身/抖动"根治):
                    //   航向源h2=头朝向(yawVel持久状态) — 旧值=速度水平投影
                    //   normalize(门限6px/s), 垂直游动/悬停时|vel.xy|低信噪比
                    //   =噪声方向, 而h2以mixCap(0.88)权重驱动交互目标方向
                    //   → 高刚度seek(×10)拉速度矢量乱转 → 水平投影更乱 → 正反馈
                    //   闭环 = 原地自旋根因(数值模拟实证: 鱼在距鼠标~940px的
                    //   80×70px区域以4000°/s连续旋转1067ms, EMA(τ=16ms)死跟
                    //   +大角差kAF=1瞬跳放大)。头朝向=EMA平滑持久状态, 无速度
                    //   反馈环天然稳定; 高速时头≡速度方向语义自动一致(EMA收敛),
                    //   低速时冻结稳定; 映射: yawRaw=atan2(-vx,vy) → 单位速度
                    //   方向(vx,vy)∝(-cos(yawVel), sin(yawVel))。
                    // 航向源h2=头朝向(yawVel持久EMA状态): 高速时头≡速度方向,
                    // 低速时冻结稳定(垂直游动/悬停时速度投影低信噪比不可用)。
                    // #1871: h2=(-sin,cos)=速度单位向量(yaw=atan2(-vx,vy)恒等
                    // 映射) — 任意来向的鱼 alignH 都能对准穿掠方向。
                    // #1993: 全鱼统一2D穿掠-回转(世界系水面xy, 内置鱼群原路径)
                    // #2018: 航向屏面化 — 全3D heading(yaw=世界xy + pitch=
                    // extra2.w=z俯仰)经Rx(−Δ)投影到屏面, 与检测垂距同域;
                    // Δ=0时cos(p)因子归一化后恒等旧(-sin,cos)零回归。
                    // #9226: 俯仰源=CS pitchEMA状态机槽(typeColor.z编码, 守卫
                    // 同VS端) — 旧读extra2.w(航向锁定俯仰槽, 已随3~6s转向逻辑
                    // 删除); 滞后一帧无害
                    float rawH18 = p.typeColor.z;
                    float pw18 = (rawH18 > -6.0 && rawH18 < -2.6)
                               ? clamp(rawH18 + 4.0, -1.55, 1.55) : 0.0;
                    vec2 h2P18 = vec2(-sin(yawVel) * cos(pw18),
                                      cos(yawVel) * cos(pw18) * fishViewCe
                                      - sin(pw18) * fishViewSe);
                    float h2L18 = length(h2P18);
                    vec2 h2 = (h2L18 > 1e-3) ? h2P18 / h2L18
                             : vec2(-sin(yawVel), cos(yawVel));
                    // #1871: 掠过点=鼠标+前导跟随(ĥ旋转hash侧偏角δ)·O3 —
                    // 目标恒在航向侧前方(冲刺为主体), δ每循环hash(±28~63°)
                    // 使穿掠线方向随机漂移。
                    float hAng71 = atan(h2.y, h2.x);
                    float phi71 = hAng71 + fishLead71;
                    vec2 toT = toMouse + vec2(cos(phi71), sin(phi71)) * fishO3;
                    float tL = length(toT);
                    if(tL > 2.0){
                        vec2 dT = toT / tL;
                        float alignH = dot(h2, dT);
                        // 对齐门限(-0.15,0.35): 对准即冲刺(orbA→0), 背离即
                        // 回转(orbA→1) — 转身段最短, 快速穿梭为主体
                        float orbA = 1.0 - smoothstep(-0.15, 0.35, alignH);
                        // 回转绕行方向偏置(×转身权重orbA): 鱼沿hash选定侧划弧
                        // 转身; 对准后权重衰减偏置归零=直线冲刺穿回。
                        // 侧向/幅度每循环hash(连续侧向×45°~90°随机幅度)。
                        float biasT = fishOrbSide71 * orbA * fishOrbMag71;
                        float caT = cos(biasT), saT = sin(biasT);
                        // #2018: dT=屏面穿掠向 → 世界3D=(u1, u2·ce, −u2·se);
                        // Δ=0时Z≡0且xy恒等旧赋值零回归
                        vec2 dR18 = vec2(caT * dT.x - saT * dT.y,
                                         saT * dT.x + caT * dT.y);
                        fishSteerDir2 = vec2(dR18.x, dR18.y * fishViewCe);
                        fishSteerDirZ = -dR18.y * fishViewSe;
                        fishSteerW = falloff;
                        fishSteerOrbit = orbA + 2.0;   // +2=吸引语义编码
                    } else {
                        // 恰在回转翻转点(瞬间): 保持航向直行冲出翻转
                        fishSteerDir2 = vec2(h2.x, h2.y * fishViewCe);
                        fishSteerDirZ = -h2.y * fishViewSe;
                        fishSteerW = falloff;
                        fishSteerOrbit = 2.5;
                    }
                } else {

                // === 吸引(正值): 绕鼠标附近飞行, 不聚点 (昆虫/飞鸟保持直推) ===
                float orbitR = mix(influenceR * 0.4, influenceR * 0.08, attract);
                float radialError = dist - orbitR;
                float radialForce = sign(radialError) * min(abs(radialError), 200.0) * 50.0 * attract * falloff;
                vec2 tangent = vec2(-dir.y, dir.x);
                float orbitSign = (fract(seed * 0.137) > 0.5) ? 1.0 : -1.0;
                float tangentForce = attract * 8000.0 * falloff * orbitSign;
                accel.xy += dir * radialForce + tangent * tangentForce;
                accel.z += sin(time * 2.0 + seed * 0.1) * attract * 300.0 * falloff;
                }
            } else {
                // === 驱散(负值): 远离鼠标 ===
                if(type == 6u){
                    // #1790R4(风主#8400/#8402"驱散逻辑重写, 不分群/单鱼"):
                    // 鱼=期望行进向背离鼠标(与吸引同构反向), 由鱼块目标偏转
                    // (mixCap 0.88)+期望速度×(1+1.2w)+刚度×(1+9w)承载 —
                    // 行为目标级: 无斥力直推/无速度硬改/无群单之分;
                    // 群的整体让位由锚点鼠标导向块承载(见锚点计算处)。
                    // #1993: 全鱼统一2D背离(世界系水面xy)。
                    // #2018: dir=屏面背离向 → 世界3D=(u1, u2·ce, −u2·se);
                    // Δ=0时恒等旧-dir零回归。
                    fishSteerDir2 = vec2(-dir.x, -dir.y * fishViewCe);
                    fishSteerDirZ = dir.y * fishViewSe;
                    fishSteerW = falloff;
                    fishSteerOrbit = 0.0;
                } else {
                    float repelForce = attract * 15000.0 * falloff;
                    accel.xy += dir * repelForce;
                }
            }
        }

        // === 散开冲量 (鼠标点击) ===
        // #7851: 点击驱散速度加倍 — 力度×2 (12000→24000, 6000→12000)
        if(scatter > 0.01){
            // #1993: toMouse=世界系水面xy检测(全鱼统一)
            vec2 toM = toMouse;
            float dist2 = dist;
            float falloff2 = (dist2 > 1.0) ? 1.0 / (1.0 + dist2 * dist2 * 0.000002) : 1.0;
            vec2 dir2 = (dist2 > 1.0) ? toM / dist2 : vec2(cos(seed*6.28), sin(seed*6.28));
            if(type == 6u){
                // #1778R3(风主): 点击散开同转语义 — 记录各自背离方向(群体径向
                // 炸开), 由鱼块旋转行进向。
                // #1786R2b(风主#8390): 禁冲量直推(硬改速度+冲出水面mask);
                // 炸群爆发由行为强化承载(fishSteerW=0.9·falloff2 → 期望速度
                // ×1.7+转向刚度×1.9, 见maxSpdF行为强化块)。
                // #2018: dir2=屏面径向 → 世界3D=(u1, u2·ce, −u2·se), Δ=0恒等
                fishSteerDir2 = vec2(-dir2.x, -dir2.y * fishViewCe);
                fishSteerDirZ = dir2.y * fishViewSe;
                fishSteerW = max(fishSteerW, 0.9 * falloff2);
                fishSteerOrbit = 0.0;
            } else {
                accel.xy -= dir2 * scatter * 24000.0 * falloff2;
                float zScatter = fract(seed * 0.731) * 2.0 - 1.0;
                accel.z += zScatter * scatter * 12000.0 * falloff2;
            }
        }
        } // #1699R9d end if(!waterMouseIgnore) — 水面鱼忽略水面外鼠标
    }

    // --- 4. 朝向相关阻力 (v3核心改进!) ---
    // 对扁平粒子: pitch≈0(平展) → 迎风面积最大 → 高阻力 → 慢速下落
    //             pitch≈π/2(竖立) → 迎风面积最小 → 低阻力 → 快速下落
    // 这个振荡产生落叶特有的"快-慢-快-慢"间歇性下落模式
    // #1699R3c: 雪flake加入扁平气动 (翻滚姿态→间歇飘落, 雪花摇曳核心)
    bool flakeFlat = (type==8u && hvPhys <= 3u && aspectOrFlat > 0.1);
    float dragK;
    if(isFlat || flakeFlat) {
        float projArea = abs(cos(pitch)); // 投影面积: 1=平展, 0=竖立
        // drag倍率: 平展=1.0, 竖立=0.12 → 终端速度比≈3:1
        float dragMulF = mix(1.0, 0.12, 1.0 - projArea*projArea);
        dragK = drag * dragMulF;
        // #1815: 纸片per-variant阻力倍率(纸巾高阻缓降/报纸低阻直坠)
        if(type==3u) dragK *= max(paperFB.z, 0.05);
    } else {
        dragK = drag;
    }
    // 冰雹/雨: 速度滑条 = 终端下落速度 (v_t=sqrt(g/dragK))
    if((type==7u || boltMeshFamP) && fallTargetPx > 1.0){
        float gAbs = max(abs(gravity), 1.0);
        dragK = gAbs / max(fallTargetPx * fallTargetPx, 100.0);
        // 压横向飘移, 冰雹要砸下来不是飘 (#1699R6f: 0.25→0.60 — 风感度保底0.30后
        // 有效0.18, 面板风横向力可感但仍显著弱于flake, 保留"冰雹直落"物理层次)
        if(type==8u){ windFactor *= 0.60; }
    }
    // v46: 昆虫/飞鸟/鱼群 靠自身动力移动, 不受空气阻力影响(活物)
    if(type!=16u && type!=5u && type!=6u)
        accel -= velDir * dragK * speed * speed;

    // #7926: 火星电弧(sv7) — 高频颤抖 (电弧沿路径抖动)
    if(type==4u && svSp4==7u){
        float jagT = time * 34.0 + seed * 0.71;
        accel.xy += vec2(perlin3D(vec3(seed*0.31, jagT, 3.7)),
                         perlin3D(vec3(seed*0.17, jagT*1.13, 9.1))) * 900.0;
    }

    // --- 5. 翻滚升力 (v4: 大幅增强!) ---
    // 翻转的叶片产生侧向气动力 → 滑翔/蛇形轨迹效果
    if((isFlat || flakeFlat) && speed > 5.0) {
        float liftC = sin(pitch) * cos(pitch) * 2.0; // [-1,1], 45°时最大
        vec2 perp = vec2(-velDir.y, velDir.x);
        // 升力系数从0.15提高到0.5, 轻粒子升力更显著
        float liftMag = speed * abs(liftC) * massInv * 0.5 * screenScale;
        liftMag *= (0.5 + min(abs(pitchVel) * 0.1, 1.0));
        accel.x += perp.x * liftMag * sign(liftC);
        accel.y += perp.y * liftMag * sign(liftC);
    }

    // #1815: 纸片附加横向摆动(swayAmp px/s², swayHz Hz, 相位per-particle)
    // — 报纸大幅左右摇曳/彩纸屑高频微颤; swayAmp=0完全不加(零回归)
    if(type==3u && paperFA.w > 0.5){
        vec2 swayDir2 = vec2(-velDir.y, velDir.x);
        float swPh3 = time * max(paperFB.x, 0.05) * 6.2831853 + seed * 6.2831853;
        accel.xy += swayDir2 * sin(swPh3) * paperFA.w * screenScale;
    }

    // === 积分 ===
    // 烟花走 fireworks-master 物理 (下方专用块), 跳过统一积分
    if(type!=13u){
        vel += accel*dt;
        // v60: 云雾(11)/烟雾(12)风场/湍流/微风/声浪全部正常作用(统一积分);
        //      失控漂移的根治在下方type块: vel.x有界clamp(平流封顶), 而非禁风力。
        // #1686: 平流封顶改为「风驱动动态上限」— 旧固定±90下, 风加速度极大
        // (风力×100×windFactor), 任何非零风1秒内把vel.x推满固定上限 →
        // 风力1~30/风感度0.1~1视觉全同速(饱和), 用户感知"参数无效"。
        // #1686b: 拉满×30(用户指示满速至少×100观感: 基准60/85→1800/2550px/s≈
        // 2屏/s, 拉满狂飙仍受上限保护不失控); drive改为per-emitter(cloudAdvDrive)。
        if(type==11u || type==12u){
            float advBase = (type==11u) ? 1800.0 : 2550.0;
            float advCap = advBase * (0.03 + 0.97 * cloudAdvDrive);
            vel.x = clamp(vel.x, -advCap, advCap);
        }
        // 冰雹/雨: 强力对齐到目标下落速度 (滑条即时可见, 非只改初速)
        // #1699 雪雹家族: hv6-9陨石=1.75×更迅疾且保留斜向弹道(不压横向);
        // #1699R3c 雪flake(hv0-3)不走对齐 — 飘落专属块(下方)负责摇摆+慢速终端
        if((type==7u || boltMeshFamP) && fallTargetPx > 1.0 && !boltStatic){
            float vyT = -fallTargetPx;   // #1699R9: 去per-particle随机域(风主"一个速度")
            if(type==8u){
                // #1699R7 姿态/坠感分化: 收敛速率分级 — 陨铁/焰星硬弹道(快收敛),
                // 熔岩核沉缓(中), 星尘飘(慢approach=轻盈悬浮感)
                float apR = (hvPhys==6u) ? 3.0 : (hvPhys==7u) ? 2.0
                          : (hvPhys==8u) ? 1.1 : 3.4;
                vel.y = mix(vel.y, -fallTargetPx*1.75, clamp(apR*dt, 0.0, 1.0));
            } else {
                vel.y = mix(vel.y, vyT, clamp(6.0*dt, 0.0, 1.0));
                vel.xz *= max(0.0, 1.0 - 2.5*dt);
            }
        }
        // 速度上限(防止异常)
        float maxSpeed = 2000.0;
        if(dot(vel,vel) > maxSpeed*maxSpeed) vel = normalize(vel)*maxSpeed;
        // #1699R3c 雪flake(hv0-3) 飘落专属: 慢终端+正弦横摆 (治"像石头砸落")
        // 雪速=面板速度滑条×0.035(fallTargetPx已乘, 默认56px/s飘逸);
        // 摆动频率1.1~1.9Hz按seed独立; 横摆幅度∝雪速(慢雪小摆/急雪大摆),
        // 叠加微升沉(空气中涡脱落语义)。
        // #1699R3d(环境参数生效): 摆动目标并入风力稳态漂移速度 —
        // 一阶环节(3.5/s)下加速度a的稳态速度=a/3.5, 面板风力/风向/湍流/
        // 微风/声浪全部经windForce以"顺风漂移+摆动叠加"生效, 不再被
        // 每帧趋近抹掉(旧版拖风力滑条雪完全无反应)。
        if(type==8u && hvPhys <= 3u && fallTargetPx > 1.0){
            float swF = 1.1 + fract(seed*0.041)*0.8;               // 摆频 1.1~1.9Hz
            // #1699R6g2(风主: 湍流晃动过于夸张): 面板湍流放大摆幅系数 1.5→0.6 —
            // 默认湍流1.0→摆幅×1.6(温和摇摆), 湍流5→×4(风暴乱舞); 滑条全范围可用
            // #1699R9b(风主: 固有摆动也要乘湍流系数!): 湍流0→摆幅0纯直落,
            // 湍流1→0.6×基础, 湍流5→3×基础(风暴乱舞); 摆幅锚回R6h的224基准
            // #1699R9c(风主调校: 湍流1→1.8x; 湍流2在3.6x仍嫌弱x3≈10.8 → 幂曲线
            // 1.8×turb^2.5 两点同时满足: 1→1.8x / 2→10.2x / 0→0纯直落, min20防失控)
            float swT = min(1.8 * pow(max(emWindTurb, 0.0), 2.5), 20.0);
            float swA = fallTargetPx * 0.5 * (0.85 + fract(seed*0.017)*0.7) * swT;
            float swPh = seed*6.2831853;
            float swX = sin(time*swF + swPh) * swA;
            float swZ = sin(time*swF*0.71 + swPh*1.3) * swA * 0.35;
            // #1699R6h(风主#8139): 坠速×4+质量关联 — 终端坠速=sqrt(g×m/drag)×14.4:
            //   mass0.1→450px/s; drag=0.03/m随质量反比→重=阻力小=快, 物理自洽
            // #1699R9(风主: 初速=终端坠速一个速度!): termV单源化=-fallTargetPx
            //   (=speedBase×0.28×vfxEFall, 与cs_emit初速同表同值) — 出生即匀速,
            //   质量滑条不再关联坠速(改管风感/摆动惯量), 速度滑条全权管坠速
            float termV = -fallTargetPx;
            float driftX = windForce.x / 1.5;                      // 风漂稳态速度
            float driftZ = windForce.z / 1.5;
            vel.x += (swX + driftX - vel.x) * min(3.5*dt, 1.0);    // 一阶趋近摆动+风漂目标
            vel.z += (swZ + driftZ - vel.z) * min(3.5*dt, 1.0);
            vel.y += (termV - vel.y) * min(1.6*dt, 1.0);           // 柔性终端速度
        }
        posPreSwim = pos;
        velStep = vel;
        pos += vel*dt;

        // #1699R7(风主#8039: 4种陨石拖尾/发光必须完全不同): per-variant 拖尾风格 —
        //   6陨铁=稀疏迸溅金属火花(40Hz 大角度散射 短命白黄)
        //   7熔岩核=熔岩滴(55Hz 大滴慢速下坠弧 长命橙红)
        //   8幽蓝星尘=连续细光带(110Hz 极小散布贴弹道 幽蓝)
        //   9金焰焰星=长彗尾(70Hz 大粒子长寿命+热浮力上飘 金色)
        if(type==8u){
            uint hvT = uint(clamp(p.typeColor.y - 82.0, 0.0, 9.0));
            if(hvT >= 6u){
                float spdT = length(vel);
                // #1699R5c: 门限回世界单位 — vs_particle L112渲染端统一×screenScale,
                // spawn端任何size/速度再乘screenScale都是双重缩放(FBO512下quad缩水47%)
                // #1699R8: 静态展台放行 (vel=0仍生成绕体迸溅火花, hugK→0贴体)
                if(spdT > 60.0 || boltStatic){
                    float trailHz, lifeLo, lifeHi, szLo, szHi, spSpread, backK, velK, dHue, alT;
                    float upDrift = 0.0;
                    if(hvT==6u){        // 陨铁: 稀疏迸溅火花
                        trailHz=40.0; lifeLo=0.25; lifeHi=0.45; szLo=12.0; szHi=26.0;
                        spSpread=95.0; backK=0.35; velK=0.10; dHue=48.0; alT=0.95;
                    } else if(hvT==7u){ // 熔岩核: 熔岩滴下坠弧
                        trailHz=55.0; lifeLo=0.70; lifeHi=1.30; szLo=22.0; szHi=42.0;
                        spSpread=45.0; backK=0.55; velK=0.50; dHue=22.0; alT=0.90;
                    } else if(hvT==8u){ // 星尘: 连续细光带
                        trailHz=110.0; lifeLo=0.35; lifeHi=0.60; szLo=14.0; szHi=24.0;
                        spSpread=10.0; backK=0.90; velK=0.30; dHue=205.0; alT=0.85;
                    } else {            // 焰星: 长彗尾+热浮力
                        trailHz=70.0; lifeLo=0.55; lifeHi=0.85; szLo=30.0; szHi=56.0;
                        spSpread=26.0; backK=0.55; velK=0.30; dHue=45.0; alT=0.90;
                        upDrift=140.0;
                    }
                    float hueT = p.typeColor.z;
                    float dHueT = (hueT < 0.0) ? dHue : hueT;   // 随机哨兵→变体主题色
                    float phT = fract(time * trailHz + float(idx) * 0.61803);
                    if(phT < trailHz * dt){
                        uint ciT;
                        if(fwAllocChild(ciT)){
                            float tickT = floor(time * trailHz);
                            float rT  = fract(sin((float(idx) + tickT) * 91.173) * 43758.5453);
                            float rT2 = fract(sin((float(idx) + tickT) * 29.771) * 123.456);
                            // 按tick回溯主体弹道精确布点 (ageT连续递增→位置连续铺满弹道)
                            float ageT = max(time - tickT / trailHz, 0.0);
                            vec3 backT = -vel / max(spdT, 1.0);
                            // #1699R8(vision: 特写"光球与岩体分离"残骸拼图真因):
                            // 固定后移backT*size*(0.45~0.70)在弹道速(500-900px/s)下读作
                            // "火焰拖尾"正确, 特写微漂(51-102px/s)下=脱离岩体90-140px的
                            // 独立火球。按速度自适应: 弹道速→1(拖尾全展开), 微漂→0(贴体)。
                            // 弹道拖尾长度仍由 -vel*ageT*backK 项承担(∝速度), 不受损
                            float hugK = smoothstep(60.0, 300.0, spdT);
                            vec3 trailPos = pos - vel * ageT * backK
                                          + backT * size * (0.45 + rT2 * 0.25) * hugK;
                            float lifeT = lifeLo + rT * (lifeHi - lifeLo);
                            Particle mt;
                            // size禁乘screenScale — vs渲染端统一乘一次(双重缩放详见R5c)
                            mt.posSize = vec4(trailPos, szLo + rT2 * (szHi - szLo));
                            // 散布: 星尘≈零散布(细光带) / 陨铁大角度迸溅
                            mt.velLife = vec4(vel * velK + vec3((rT - 0.5) * spSpread,
                                              (rT2 - 0.3) * spSpread * 0.7 + upDrift, 0.0), lifeT);
                            mt.rotation = vec4(0.0, 0.0, lifeT, rT * 1.2);
                            mt.angVel = vec4(0.0);
                            mt.typeColor = vec4(4.0, 165.0, floor(clamp(dHueT, 0.0, 360.0)) + 0.96, alT);
                            mt.extra = vec4(0.9, 0.0, 0.0, 0.0);        // extra.z=0 不占配额
                            mt.extra2 = vec4(0.0); mt.extra3 = vec4(0.0); // #1940新槽清零
                            particles[ciT] = mt;
                        }
                    }
                }
                // === 火焰包裹层: ember常驻本体位置, additive叠出辉光火球 ===
                // #1699R7 发光模型分化: 6薄橙光(45Hz×0.9-1.05, α0.25) /
                // 7强橙脉动(80Hz×1.10-1.45, α0.55) / 8幽蓝冷光(60Hz×1.15-1.35, α0.45) /
                // 9过曝金白(100Hz×1.20-1.50, α0.70) — 四种辉光频率/尺寸/亮度全不同
                // #1699R7v4: 寿命0.12-0.2s — 单颗特写下滞后≈86px/s×0.15≈13px贴体,
                // alive≈Hz×life重叠成稳定光环 (0.04s寿命=alive 2-3颗闪烁)
                float wrapHz = (hvT==6u) ? 45.0 : (hvT==7u) ? 80.0 : (hvT==8u) ? 60.0 : 100.0;
                float phW = fract(time * wrapHz + float(idx) * 0.311);
                if(phW < wrapHz * dt){
                    uint ciW;
                    if(fwAllocChild(ciW)){
                        Particle mw;
                        float rW = fract(sin((float(idx) + floor(time * wrapHz)) * 53.77) * 269.5);
                        float spdW = max(length(vel), 1.0);
                        vec3 backW = -vel / spdW;
                        float hueW = p.typeColor.z;
                        float dHueW = (hueW < 0.0) ? ((hvT==6u) ? 48.0 : (hvT==7u) ? 22.0
                                                     : (hvT==8u) ? 205.0 : 45.0) : hueW;
                        float wrapMul, wrapAl, wrapVelK, wrapLife;
                        if(hvT==6u){      wrapMul=0.95+rW*0.10; wrapAl=0.25; wrapVelK=0.92; wrapLife=0.10+rW*0.06; }
                        else if(hvT==7u){ wrapMul=1.10+rW*0.35; wrapAl=0.55; wrapVelK=0.90; wrapLife=0.12+rW*0.06; }
                        else if(hvT==8u){ wrapMul=1.15+rW*0.20; wrapAl=0.45; wrapVelK=0.94; wrapLife=0.10+rW*0.05; }
                        else {            wrapMul=1.20+rW*0.30; wrapAl=0.70; wrapVelK=0.92; wrapLife=0.14+rW*0.06; }
                        mw.posSize = vec4(pos + backW * size * 0.10, size * wrapMul);
                        mw.velLife = vec4(vel * wrapVelK, wrapLife);
                        mw.rotation = vec4(0.0);
                        mw.angVel = vec4(0.0);
                        mw.typeColor = vec4(4.0, 165.0, floor(clamp(dHueW, 0.0, 360.0)) + 0.96, wrapAl);
                        mw.extra = vec4(0.9, 0.0, 0.0, 0.0);
                        mw.extra2 = vec4(0.0); mw.extra3 = vec4(0.0); // #1940新槽清零
                        particles[ciW] = mw;
                    }
                }
                // === 外层大光晕 (#1699R7 双层包裹) — 大尺寸低α主题色光雾,
                // 与本体mesh融合成完整"燃烧团", 消除"石头+分离光球"的割裂感 ===
                {
                    float outerHz = 40.0;
                    float phO = fract(time * outerHz + float(idx) * 0.707);
                    if(phO < outerHz * dt){
                        uint ciO;
                        if(fwAllocChild(ciO)){
                            Particle mo;
                            float rO = fract(sin((float(idx) + floor(time * outerHz)) * 77.71) * 391.7);
                            float spdO = max(length(vel), 1.0);
                            vec3 backO = -vel / spdO;
                            float hueO = p.typeColor.z;
                            float dHueO = (hueO < 0.0) ? ((hvT==6u) ? 30.0 : (hvT==7u) ? 22.0
                                                         : (hvT==8u) ? 205.0 : 45.0) : hueO;
                            float oMul = (hvT==6u) ? 1.45+rO*0.35 : (hvT==7u) ? 1.70+rO*0.45
                                       : (hvT==8u) ? 1.55+rO*0.40 : 1.80+rO*0.50;
                            float oAl  = (hvT==6u) ? 0.16 : (hvT==7u) ? 0.30
                                       : (hvT==8u) ? 0.22 : 0.32;
                            mo.posSize = vec4(pos + backO * size * 0.16, size * oMul);
                            mo.velLife = vec4(vel * 0.90, 0.10 + rO * 0.06);
                            mo.rotation = vec4(0.0); mo.angVel = vec4(0.0);
                            mo.typeColor = vec4(4.0, 165.0, floor(clamp(dHueO, 0.0, 360.0)) + 0.96, oAl);
                            mo.extra = vec4(0.9, 0.0, 0.0, 0.0);
                            mo.extra2 = vec4(0.0); mo.extra3 = vec4(0.0); // #1940新槽清零
                            particles[ciO] = mo;
                        }
                    }
                }
            }
        }
    }

    // 视图跟随: 平移 + 绕图片中心缩放 (缩放漏跟会导致水花/水波相对画面偏移)
    float viewScale = uWindParams.w;
    if(abs(viewScale - 1.0) > 1e-4){
        vec2 pivot = vec2(uBoundsMin.w, uBoundsMax.w);
        pos.xy = pivot + (pos.xy - pivot) * viewScale;
        // 飞鸟速度跟图片缩放: 只缩位置不缩速度 → 缩得越小飞得越快
        if(type==5u) vel.xy *= viewScale;
        // 贴地水体尺寸随图片等比, 避免位置对齐后外观脱节
        if(type==14u || type==15u || (type==7u && p.extra.w > 0.5))
            size = clamp(size * viewScale, 2.0, 400.0);
    }
    // #7949 发射器一次性平移增量 (十字星拖动/位置滑条变化):
    // 归属本emitter的已有粒子整体平移跟随 — 而非只在新位置重新发射。
    // CPU端上传后立即清零, 每帧仅变化帧有非零值 (与图片拖动的viewDelta同帧不冲突)
    {
        int emIdSh = int(p.extra.y);
        if(emIdSh >= 0 && emIdSh < uEmitterWindCount){
            vec2 sh = emitters[emIdSh].emitShift.xy;
            if(abs(sh.x) > 1e-6 || abs(sh.y) > 1e-6){
                pos.x += sh.x;
                pos.y += sh.y;
            }
        }
    }
    pos.xy += uFrameParams.zw;

    // === #1749 飞鸟真3D飞行物理 — 前向航路点走廊 + 3D航向 + 物种特征矩阵 ===
    // 需求来源(#8286): ①3D程序鸟必须在3D空间飞(真纵深/俯仰/透视近大远小);
    //   ②不原地转向(前向扇区航路点=目标恒在航向前方, 永不到点悬停换向;
    //     旧全域随机目标+seek近距衰减→到点减速原地打转=根因);
    //   ③各鸟种/鸟群独特飞行特征(速度/转向率/航段周期/高度带/纵深/扇翅/轨迹全维分化)。
    // 设计(#1749): 废除#1748"图片平面演员"2D模式, 改用鱼/昆虫已验证的3D航向架构:
    //   yaw=atan(-vx,-vz)+VS侧pitch=atan(vy,|vxz|) → 头≡3D速度方向(构造性无倒飞);
    //   视角滑条camPitch自然旋转mesh(俯视看背/平视侧影/仰视看腹), 与鱼/昆虫统一。
    // CRITICAL: 二次积分与昆虫块相同 — 飞行力差分(flightAccel)二次积分。
    if(type==5u){
        vec3 basicAccelB = accel;
        int bsv = clamp(int(shapeParam + 0.5), 0, 9); // 鸟种 0..9
        float flapPhaseB = fract(seed * 0.013) * 6.2832;
        float activityB = 0.5 + seedC * 1.0;
        int emitModeB = 0;
        float crossDirXB = 1.0;
        {
            int emIdM = int(p.extra.y);
            if(emIdM >= 0 && emIdM < uEmitterWindCount){
                emitModeB = int(emitters[emIdM].extraParams.x + 0.5);
                float dx = emitters[emIdM].dirCone.x;
                if(abs(dx) > 0.01) crossDirXB = sign(dx);
            }
        }

        // === 物种飞行特征参数 (全维分化) ===
        // maxSpd/seekF: 巡航速度/转向刚度 | flapLift: 扇翅升力 | glide: 滑翔占比
        // turnMax: 航路点扇区半角(rad) | legPer: 航段周期(s) | altB: 高度带(-1低~+1高)
        // zUse: 纵深穿越幅度(0~1) | bankG: 转弯倾斜增益
        float maxSpdB, seekFB, flapLiftB, glideB, flockB;
        float turnMaxB, legPerB, altB, zUseB, bankGB;
        if(bsv==0){            // 麻雀: 低速波浪弹跳, 频繁小转向, 高频扇翅
            maxSpdB=280.0+activityB*80.0; seekFB=420.0; flapLiftB=60.0; glideB=0.05; flockB=0.0;
            turnMaxB=0.75; legPerB=1.8+fract(seed*0.371)*1.2; altB=0.0;  zUseB=0.32; bankGB=1.0;
        } else if(bsv==1){     // 燕子: 高速俯冲急转zigzag, 大纵深穿越
            maxSpdB=340.0+activityB*80.0; seekFB=800.0; flapLiftB=45.0; glideB=0.30; flockB=0.0;
            turnMaxB=1.35; legPerB=0.9+fract(seed*0.371)*1.1; altB=0.15; zUseB=0.55; bankGB=1.3;
        } else if(bsv==2){     // 老鹰: 热气流螺旋盘旋+长滑翔, 高空域
            maxSpdB=120.0+activityB*30.0; seekFB=180.0; flapLiftB=30.0; glideB=0.75; flockB=0.0;
            turnMaxB=0.50; legPerB=9.0+fract(seed*0.371)*7.0;  altB=0.65; zUseB=0.40; bankGB=0.8;
        } else if(bsv==3){     // 大雁: 高空直线巡航, 极少转向, 稳定节律
            maxSpdB=200.0+activityB*40.0; seekFB=350.0; flapLiftB=50.0; glideB=0.15; flockB=0.0;
            turnMaxB=0.35; legPerB=12.0+fract(seed*0.371)*8.0; altB=0.55; zUseB=0.18; bankGB=0.7;
        } else if(bsv==4){     // 白鹤: 优雅大弧线慢扑, 中高空
            maxSpdB=130.0+activityB*30.0; seekFB=260.0; flapLiftB=55.0; glideB=0.35; flockB=0.0;
            turnMaxB=0.60; legPerB=6.0+fract(seed*0.371)*4.0;  altB=0.35; zUseB=0.30; bankGB=0.9;
        } else if(bsv==5){     // 鸽群: 领飞梯队+快速大回路巡飞 (#1749R5: 速度×1.5)
            maxSpdB=270.0+activityB*60.0; seekFB=500.0; flapLiftB=50.0; glideB=0.15; flockB=1.0;
            turnMaxB=1.0; legPerB=4.0; altB=0.0; zUseB=0.55; bankGB=1.2;
        } else if(bsv==6){     // 雀群: 领飞梯队+密集波浪行进 (#1749R5: 速度×2)
            maxSpdB=300.0+activityB*80.0; seekFB=450.0; flapLiftB=60.0; glideB=0.05; flockB=1.0;
            turnMaxB=1.1; legPerB=3.0; altB=0.0; zUseB=0.45; bankGB=1.2;
        } else if(bsv==7){     // 雁阵: 人字/一字编队直线巡航
            maxSpdB=200.0+activityB*30.0; seekFB=380.0; flapLiftB=50.0; glideB=0.15; flockB=1.0;
            turnMaxB=0.35; legPerB=10.0; altB=0.55; zUseB=0.25; bankGB=0.7;
        } else if(bsv==8){     // 海鸥: 沿岸往返滑翔+悬停
            maxSpdB=160.0+activityB*40.0; seekFB=300.0; flapLiftB=40.0; glideB=0.55; flockB=1.0;
            turnMaxB=0.8; legPerB=5.0; altB=0.2; zUseB=0.60; bankGB=1.0;
        } else {               // 火烈鸟: 低空线阵缓飞
            maxSpdB=110.0+activityB*25.0; seekFB=240.0; flapLiftB=58.0; glideB=0.20; flockB=1.0;
            turnMaxB=0.5; legPerB=7.0; altB=-0.6; zUseB=0.20; bankGB=0.8;
        }

        // 飞行速度倍率 vfxF: per-emitter (emitParams.w), 无归属回退 uTypeBuoyancy[4].w
        // (CPU端: typeBuoyancy[19]=昆虫vfxF回退槽 — 鸟与昆虫共用该回退值, 首个emitter优先)
        float flyMulB = 1.0;
        {
            int emIdFb = int(p.extra.y);
            float vfxFb = uTypeBuoyancy[4].w; // CPU回退槽 (typeBuoyancy[19])
            if(emIdFb >= 0 && emIdFb < uEmitterWindCount){
                vfxFb = emitters[emIdFb].emitParams.w;
            }
            flyMulB = clamp(vfxFb, 0.0, 3.0);
        }
        // 面板飞行速度=1 为原生; 原生再×0.5 (此前偏快)
        maxSpdB *= flyMulB * 0.5;
        // #1749 转向增益(物种机动性): seekF表×0.005 → 鹰0.9宽慢转/燕4.0急 darting
        // (速率参数不随flyMul/pxS缩放 — 慢动作时转向仍敏捷才是鸟)
        float alignKB = seekFB * 0.005;
        // 巡航速度按图片/FBO 尺度 (1080 为 1): ImageArea 缩小时 FBO 变小, 不乘会相对图面飞太快
        float pxS = max(screenScale, 0.05);
        maxSpdB *= pxS;
        flapLiftB *= pxS;

        // === 目标生成 ===
        vec3 boundsCenterB = (uBoundsMin.xyz + uBoundsMax.xyz) * 0.5;
        vec3 boundsExtentB = (uBoundsMax.xyz - uBoundsMin.xyz) * 0.4;
        // #1749: z纵深全额恢复 — #1748的×0.25弱化废除(2D化根因);
        // 真纵深飞行产生透视近大远小+姿态纵深变化, 深度排序已有mesh pass保障
        // 顶部/底部: 飞行范围=发射盒 (图片上/下 1/3)
        if(emitModeB==1 || emitModeB==2){
            int emIdB = int(p.extra.y);
            if(emIdB >= 0 && emIdB < uEmitterWindCount){
                boundsCenterB = emitters[emIdB].posShape.xyz;
                boundsExtentB = emitters[emIdB].sizeDir.xyz * 0.5;
            }
        }
        // #1696: 固定位置+半径 — 飞行活动范围=位置圆盘
        // #1699R9e(风主#8039): 半径==0 → 活动范围=全图 (不覆盖目标域, 目标=uBounds)
        if(emitModeB==4){
            int emIdB = int(p.extra.y);
            if(emIdB >= 0 && emIdB < uEmitterWindCount){
                vec3 esz = emitters[emIdB].sizeDir.xyz * 0.5;
                if(max(esz.x, max(esz.y, esz.z)) > 0.5){
                    boundsCenterB = emitters[emIdB].posShape.xyz;
                    // 半径>0: 最小活动半径防目标退化成单点原地打转
                    boundsExtentB = vec3(max(esz.x, 60.0*pxS),
                                         max(esz.y, 60.0*pxS),
                                         max(esz.z, 60.0*pxS));
                }
            }
        }
        vec3 targetB;
        vec3 flockAnchor = vec3(0.0);
        vec3 anchorVelB = vec3(0.0);   // #1749R2 锚速(群分支赋值) — seek块移动编队控制用
        bool isFlock = (flockB > 0.5);
        // #1749R6: 群参数提升到flock分支外 (mode3横穿编队块在分支之后, 需复用)
        int memberN = 0;
        float spacing = 30.0 * pxS;
        float flockSeed = 0.0;

        if(!isFlock){
            // === 单鸟 #1749: 前向航路点走廊 (根治原地转向) ===
            // 目标恒在当前航向±turnMax扇区前方 → 永不到点悬停/原地掉头;
            // 航段周期到达即换新目标, 路径=平滑曲弧 (鱼#1709同思路, 鸟屏幕XY主导)
            if(bsv==2){
                // 老鹰: 3D热气流螺旋 — 绕慢漂中心盘旋, 热气流窗爬升/滑翔窗缓沉
                // (真3D: 螺旋半径含z分量+中心z慢漂 → 纵深穿越的盘旋)
                float eOrb = time*(0.20+fract(seed*0.061)*0.08)
                           * ((fract(seed*0.77)>0.5)?1.0:-1.0) + seed*0.13;
                float therm = 0.5+0.5*sin(time*0.11+seed*0.6);
                vec3 ecc = boundsCenterB + vec3(sin(time*0.035+seed)*boundsExtentB.x*0.30,
                                                boundsExtentB.y*altB*0.8,
                                                sin(time*0.021+seed*0.7)*boundsExtentB.z*0.50);
                float rE = boundsExtentB.x*(0.30+0.18*fract(seed*0.313));
                targetB = ecc + vec3(cos(eOrb)*rE, 0.0, sin(eOrb)*rE*0.85);
                targetB.y += mix(-boundsExtentB.y*0.28, boundsExtentB.y*0.55, therm);
                targetB = clamp(targetB, boundsCenterB - boundsExtentB*0.92,
                                           boundsCenterB + boundsExtentB*0.92);
            } else {
                // 雀/燕/雁/鹤: 经典航路点分解 — 水平航向扇区转向 + 高度带爬升角限幅引导 +
                // 深度带回归 (#1749定案保留扇区+slopeMax限幅; #1768R2风主"飞鸟同样修复":
                // ①旧丢hRotB.y=水平转向纯x化(小域左右来回)→转向y分量0.5权重(翼型爬升
                // 弱于鱼)融入垂直通道, 与带引导相加后统一slopeMax限幅=完整xy转向且防
                // #1749的陡峭耦合; ②z一次性相对偏移(收敛后0速)→域内带目标+行程限幅)
                float slopeMaxB = (bsv==1) ? 0.80 : (bsv==0) ? 0.45
                               : (bsv==3) ? 0.22 : (bsv==2) ? 0.28 : 0.32; // 物种爬升极限
                vec2 vXYB = vel.xy;
                float hLenB = length(vXYB);
                vec2 hDirB = (hLenB > 20.0*pxS) ? vXYB / hLenB
                            : normalize(vec2(cos(seed*3.1), sin(seed*2.3)*0.4) + vec2(1e-4));
                float cycB = floor(time / legPerB + seed*0.01);
                float t1 = fract(sin(cycB * 12.9898 + seed * 78.233) * 43758.5453);
                float t2 = fract(sin(cycB * 93.989 + seed * 15.781) * 16384.0);
                float t3 = fract(sin(cycB * 45.123 + seed * 31.717) * 8192.0);
                float aT = (t1 - 0.5) * 2.0 * turnMaxB;
                float cT = cos(aT), sT = sin(aT);
                vec2 hRotB = vec2(hDirB.x*cT - hDirB.y*sT, hDirB.x*sT + hDirB.y*cT);
                float legLenB = (0.30 + 0.45*t3) * min(boundsExtentB.x*1.6, boundsExtentB.y*2.2);
                // 高度带: 物种偏好高度+航段散布 (垂直运动走带通道+转向通道, 统一限幅)
                float yAltB = boundsCenterB.y + altB*boundsExtentB.y*0.8
                            + (t3 - 0.5)*boundsExtentB.y*0.55;
                float dyNeedB = yAltB - pos.y;
                float dyLegB = clamp(dyNeedB, -slopeMaxB*legLenB, slopeMaxB*legLenB);
                // #1768R2: 转向y分量0.5权重+带引导 → 统一slopeMax爬升限幅
                float dyTotB = clamp(hRotB.y*legLenB*0.5 + dyLegB,
                                     -slopeMaxB*legLenB, slopeMaxB*legLenB);
                // #1768R2: 深度带目标(域内回归, 替代一次性相对偏移=持续纵深穿越)
                float zAltB = boundsCenterB.z + (t2 - 0.5) * 1.6 * boundsExtentB.z;
                float dzMaxB = max(90.0*pxS, zUseB*legLenB);
                float dzLegB = clamp(zAltB - pos.z, -dzMaxB, dzMaxB);
                targetB = pos + vec3(hRotB.x*legLenB, dyTotB, dzLegB);
                // 钳回活动域 (走廊+钳制=近边自然柔和转弯, 不撞墙急折)
                targetB = clamp(targetB, boundsCenterB - boundsExtentB*0.92,
                                           boundsCenterB + boundsExtentB*0.92);
            }
            // 物种轨迹节律修饰: 高度带上的节律波动 (爬升角限幅自动约束其速度)
            if(bsv==0){
                // 麻雀: 弹跳式短波
                targetB.y += sin(time*2.0 + seed*0.3) * boundsExtentB.y * 0.03;
            } else if(bsv==1){
                // 燕子: 俯冲-拉起大摆
                targetB.y += sin(time*0.7 + seed*0.5) * boundsExtentB.y * 0.25;
            } else if(bsv==4){
                // 白鹤: 优雅慢弧
                targetB.y += sin(time*0.35 + seed*0.4) * boundsExtentB.y * 0.11;
            }
        } else {
            // === #1749R2 鸟群: 行进式锚点 + 锚速解析导数 + 编队槽位 ===
            // 风主#8287: 群体必须"整体快速飞行不原地停留" — 锚点恒运动(R2鸽/雀群
            // 废除慢轨道改大幅行进Lissajous), 成员速度匹配锚速(移动编队控制, 见seek块)
            int emIdG = int(p.extra.y);
            flockSeed = float(emIdG >= 0 ? emIdG : 0);
            float gT = time * 0.045 + flockSeed * 0.37;
            vec3 anchor;
            vec3 anchorVel = vec3(0.0);   // 锚速(解析导数) — 成员速度匹配的流动主体
            if(bsv==8){
                // 海鸥: 沿岸往返 — X往复(峰值~1.1×巡航) + 纵深大弧穿越 (3D斜切画面)
                float bA = gT * 6.2832;
                anchor = boundsCenterB + vec3(sin(bA) * 0.9 * boundsExtentB.x * 0.50,
                                              sin(bA * 2.3 + flockSeed) * boundsExtentB.y * 0.12,
                                              sin(gT * 3.7 + flockSeed) * boundsExtentB.z * 0.80);
                anchorVel = vec3(cos(bA) * 0.9 * boundsExtentB.x * 0.50 * (6.2832 * 0.045),
                                 cos(bA * 2.3 + flockSeed) * boundsExtentB.y * 0.12 * (2.3 * 6.2832 * 0.045),
                                 cos(gT * 3.7 + flockSeed) * boundsExtentB.z * 0.80 * (3.7 * 0.045));
            } else if(bsv==9){
                // 火烈鸟: 低空线阵 — 低空缓慢横移, 纵深浅摆
                anchor = boundsCenterB + vec3(sin(gT * 6.2832) * boundsExtentB.x * 0.35,
                                              -boundsExtentB.y * 0.55,
                                              sin(gT * 3.1 + flockSeed) * boundsExtentB.z * 0.30);
                anchorVel = vec3(cos(gT * 6.2832) * boundsExtentB.x * 0.35 * (6.2832 * 0.045),
                                 0.0,
                                 cos(gT * 3.1 + flockSeed) * boundsExtentB.z * 0.30 * (3.1 * 0.045));
            } else if(bsv==5){
                // 鸽群: 快速大回路巡飞 — 主椭圆xz恒速行进(#1749R2v2: 仿真实锤Lissajous
                // 极值速度过零+180°折返→成员小半径急转=蚊群残留; 椭圆|v|无零点、方向
                // 连续旋转永不折返) + 慢调制y/z(路径不重复)
                // 标定: |v|∈[0.6,1.35]×巡航 均值0.9×, 转弯率≈wP(0.19-0.23rad/s)
                float wP = 0.29 + fract(flockSeed * 0.11) * 0.05;
                float thP = time * wP + flockSeed * 1.7;
                // R5: 速度×1.5 → ω×1.55且Rx 0.78→0.62(锚峰值≈cap1.12×巡航);
                // R4: z半轴必须绑Ez — v2曾用RxP·0.82(绑Ex), 宽屏Ex_B≫Ez_B时
                // 锚z最大≫oob线 → 整群周期性z越界即杀; R1锚z本就绑Ez
                float RxP = boundsExtentB.x * 0.62;
                float RzP = boundsExtentB.z * 0.66;
                anchor = boundsCenterB + vec3(cos(thP) * RxP,
                                              sin(time * wP * 0.5 + flockSeed * 1.3) * boundsExtentB.y * 0.30,
                                              sin(thP) * RzP)
                        + vec3(0.0, 0.0, sin(time * wP * 0.37 + flockSeed * 3.7) * boundsExtentB.z * 0.12);
                anchorVel = vec3(-sin(thP) * RxP * wP,
                                 cos(time * wP * 0.5 + flockSeed * 1.3) * boundsExtentB.y * 0.30 * (wP * 0.5),
                                 cos(thP) * RzP * wP
                                 + cos(time * wP * 0.37 + flockSeed * 3.7) * boundsExtentB.z * 0.12 * (wP * 0.37));
            } else if(bsv==6){
                // 雀群: 密集体波浪行进 — 主椭圆xz恒速行进(R2v2同鸽群, 幅度略小) +
                // 慢调制 + 同步波浪(慢化1.3rad/s)
                // 标定: |v|∈[0.56,1.42]×巡航 常态≈1.0×巡航全速行进
                float wS = 0.40 + fract(flockSeed * 0.13) * 0.06;
                float thS = time * wS + flockSeed;
                // R5: 速度×2 → ω×2且Rx 0.70→0.52(锚峰值≈cap); R4: z半轴绑Ez
                float RxS = boundsExtentB.x * 0.52;
                float RzS = boundsExtentB.z * 0.62;
                anchor = boundsCenterB + vec3(cos(thS) * RxS,
                                              sin(time * wS * 0.5 + flockSeed * 2.0) * boundsExtentB.y * 0.28,
                                              sin(thS) * RzS)
                        + vec3(0.0, 0.0, sin(time * wS * 0.4 + flockSeed * 4.1) * boundsExtentB.z * 0.12);
                anchorVel = vec3(-sin(thS) * RxS * wS,
                                 cos(time * wS * 0.5 + flockSeed * 2.0) * boundsExtentB.y * 0.28 * (wS * 0.5),
                                 cos(thS) * RzS * wS
                                 + cos(time * wS * 0.4 + flockSeed * 4.1) * boundsExtentB.z * 0.12 * (wS * 0.4));
            } else {
                // 雁阵(bsv7): 人字/一字 — 锚点直线巡航 (周期折返) + 纵深慢摆
                anchor = boundsCenterB + vec3(sin(gT * 6.2832) * boundsExtentB.x * 0.60,
                                              sin(gT * 12.0 + flockSeed) * boundsExtentB.y * 0.05,
                                              sin(gT * 2.9 + flockSeed) * boundsExtentB.z * 0.45);
                anchorVel = vec3(cos(gT * 6.2832) * boundsExtentB.x * 0.60 * (6.2832 * 0.045),
                                 cos(gT * 12.0 + flockSeed) * boundsExtentB.y * 0.05 * (12.0 * 0.045),
                                 cos(gT * 2.9 + flockSeed) * boundsExtentB.z * 0.45 * (2.9 * 0.045));
            }
            flockAnchor = anchor;
            anchorVelB = anchorVel;    // 传出锚速: 成员速度匹配=整体随群飞行(不停留)

            // 编队槽位: 雀/鸽群=领飞梯队(#1749R5); 雁阵/海鸥/火烈鸟有序阵型
            // slotIdx: 粒子seed派生的稳定成员编号 (0..~31)
            float memberF = fract(sin(seed * 0.7193) * 43758.5453);
            memberN = int(memberF * 31.0);
            float rowF = floor(memberN / 7.0 + 0.5);        // 每排7只
            float colF = mod(float(memberN), 7.0) - 3.0;    // -3..+3
            float sideS = (colF >= 0.0) ? 1.0 : -1.0;       // 左右翼
            float colA = abs(colF);                          // 距中轴
            // 阵型基础间距 (px, 随体型)
            spacing = ((bsv==7) ? 46.0 : (bsv==9) ? 38.0 : 30.0) * pxS;

            // === #1749R5(风主#8291): 领飞粒子(寿终轮换) + 成员分离力 ===
            // 领飞者: 时间片轮换(任期鸽15s/雀12s, 步进7与32互素遍历全员;
            // 任期到=老领飞退位居后=寿终轮换; 用户有限寿命下领飞者寿终时
            // 扫描捕获不到→跟随者自动以锚点为领航直到下任接替=自然顺位)。
            // 领飞者目标=锚点全速领航; 跟随者槽位=领飞者实际位置后方梯队。
            int leaderId = -1;
            vec3 leaderPosB = anchor;
            bool leaderAliveB = false;
            if(bsv==5 || bsv==6){
                // (#1749R9: mode3不再扫描 — 恒速刚体架构无前沿/领队依赖)
                float leaderTerm = (bsv==5) ? 15.0 : 12.0;
                leaderId = int(mod(floor(time / leaderTerm) * 3.0 + floor(flockSeed), 32.0));
                // 领飞者捕获+分离力 (鱼#1709 boids同款邻域扫描; 捕获前移到槽位前,
                // break须已捕获领飞者; q.angVel.y=seed→memberN同款哈希)
                vec3 sepB = vec3(0.0);
                int nBd = 0;
                int spanBd = int(uFrameParams.y);
                if(spanBd > 4096) spanBd = 4096;
                float sepRadB = max(size * 3.0, 26.0 * pxS);
                for(int k = 0; k < spanBd; k++){
                    if(k == int(idx)) continue;
                    Particle q = particles[k];
                    if(q.velLife.w <= 0.0) continue;
                    if(uint(q.typeColor.x) != 5u) continue;
                    if(abs(q.typeColor.y - p.typeColor.y) > 0.5) continue;  // 同种bsv
                    if(abs(q.extra.y - p.extra.y) > 0.5) continue;          // 同发射器
                    if(!leaderAliveB){
                        int qMemN = int(fract(sin(q.angVel.y * 0.7193) * 43758.5453) * 31.0);
                        if(qMemN == leaderId){
                            leaderPosB = q.posSize.xyz;
                            leaderAliveB = true;
                        }
                    }
                    vec3 dq = q.posSize.xyz - pos;
                    float d2 = dot(dq, dq);
                    if(d2 < sepRadB*sepRadB && d2 > 1e-3){
                        float d = sqrt(d2);
                        sepB -= dq * ((1.0 - d/sepRadB) / max(d, 0.5));
                        nBd++;
                    }
                    if(nBd > 23 && leaderAliveB) break;
                }
                accel += sepB * 300.0;
            }

            // 航向由seek力自然对齐 (锚点运动方向数值微分已废弃)
            // 编队偏移 (世界系近似: 以锚点航向≈X为主, 简化为水平排布+深度)
            if(bsv==7){
                // 雁阵: 人字 (V) — 后方逐级后退+左右展开; 30%概率一字
                bool lineForm = (fract(flockSeed * 0.777) < 0.3);
                if(lineForm){
                    // 一字: 横排
                    targetB = anchor + vec3(colF * spacing * 1.1, 0.0, 0.0);
                } else {
                    // 人字: 斜向两翼 (colA越大越靠后; z纵深分级=3D人字)
                    targetB = anchor + vec3(sideS * colA * spacing * 0.9, 0.0,
                                            (rowF * 0.5 + colA * 0.55) * spacing);
                }
                // 微起伏 (雁群换班节奏感)
                targetB.y += sin(time * 0.7 + memberN * 1.7) * 6.0;
            } else if(bsv==9){
                // 火烈鸟: 低空线阵 (横排紧密)
                targetB = anchor + vec3(colF * spacing, 0.0, rowF * spacing * 0.6);
                targetB.y += sin(time * 1.1 + memberN * 0.9) * 4.0;
            } else if(bsv==8){
                // 海鸥: 松散弧形带
                targetB = anchor + vec3(colF * spacing * 1.3, sin(colA) * 10.0,
                                        rowF * spacing * 0.8);
                // 海鸥悬停: 偶发定点悬停 (槽位静止+上下浮)
                bool hoverSlot = (memberN == 0);
                if(hoverSlot) targetB.y += sin(time * 2.2) * 18.0;
            } else {
                // #1749R5 雀/鸽群: 领飞梯队 — 领飞者锚点领航, 跟随者沿行进方向
                // 逐级后退(sqrt压缩)+横向/纵向hash散布 (根治"乱作一团像蚊群")
                vec3 vDirL = anchorVel / max(length(anchorVel), 1e-3);
                vec3 sideL = normalize(vec3(-vDirL.z, 0.0, vDirL.x) + vec3(1e-5, 0.0, 0.0));
                bool isLeaderB = (memberN == leaderId);
                if(isLeaderB){
                    targetB = anchor;
                    targetB.y += sin(time * 1.1 + memberF * 6.0) * 8.0;   // 头鸟节律起伏
                } else {
                    float rankF = float((memberN - leaderId + 32) % 32);
                    float latH = fract(sin(seed * 0.1913) * 43758.5453);
                    float widH = fract(sin(seed * 0.3117) * 43758.5453);
                    float upH  = fract(sin(seed * 0.2711) * 43758.5453);
                    float backD = spacing * (1.0 + sqrt(rankF) * 1.3);
                    float latD  = (latH - 0.5) * 2.0 * spacing * (1.2 + widH * 1.8);
                    float upD   = (upH - 0.5) * 2.0 * spacing * 1.1;
                    // 参照=领飞者实际位置75%+锚点25%(锚点连续→轮换过渡柔, 领飞者仍实领)
                    vec3 leadRef = mix(leaderPosB, anchor, 0.25);
                    targetB = leadRef - vDirL * backD + sideL * latD + vec3(0.0, upD, 0.0);
                }
                // 雀群特有: 密集同步波浪起伏 (1.3rad/s 波浪行进特征)
                if(bsv==6) targetB.y += sin(time * 1.3 + flockSeed * 3.0) * 22.0;
                // 鸽群特有: 成员各自慢漂旋 (8-13px/s 慢漂有机感)
                if(bsv==5){
                    float mAng = time * (0.35 + memberF * 0.25) + memberF * 6.2832;
                    targetB.xz += vec2(cos(mAng), sin(mAng)) * 22.0;
                }
            }
        }

        // === #1768R2 水平近边回拉 (与鱼同构, 飞鸟同步修复) ===
        // 边缘带(>0.70域)内目标xy向域心回拉0.35×ext(k²平滑) — 走廊自然弧线折返,
        // 根治小域"目标钳到边缘=直奔墙硬钳反弹"的左右来回; mode3恒向豁免(下块覆盖)
        if(emitModeB != 3){
            vec2 relXYB = targetB.xy - boundsCenterB.xy;
            vec2 eXYB = max(vec2(boundsExtentB.x, boundsExtentB.y), vec2(1e-3));
            vec2 pullB = clamp((abs(relXYB) - 0.70*eXYB) / (0.30*eXYB), vec2(0.0), vec2(1.0));
            targetB.xy -= sign(relXYB) * pullB * pullB * 0.35 * eXYB;
        }

        // === #1749R11(风主): 逆风侧链式跟随人字阵 — 前方最近粒子 ===
        // 每鸟扫描"前方最近的同群鸟"(x·dir最小正距离)并跟随其后方槽位:
        // 链式排布自然收敛成两翼人字(memberN定左右翼/层级); 队首(无前方者)
        // 恒速领航; 前方者出图→自动接上更前一只=无缝轮换。一字/人字变形
        // 仅收放z侧向(x槽位恒定=零速度影响)。出生/销毁都在图片外部(R9)。
        if(emitModeB==3){
            if(isFlock){
                float wobY3 = sin(time * 0.9 + seed * 6.2832) * 8.0 * pxS;   // 个体起伏
                vec3 nearPosB = vec3(0.0);
                float nearD3 = 1e9;
                bool hasNearB = false;
                {
                    int span3 = int(uFrameParams.y);
                    if(span3 > 4096) span3 = 4096;
                    for(int k = 0; k < span3; k++){
                        if(k == int(idx)) continue;
                        Particle q = particles[k];
                        if(q.velLife.w <= 0.0) continue;
                        if(uint(q.typeColor.x) != 5u) continue;
                        if(abs(q.typeColor.y - p.typeColor.y) > 0.5) continue;  // 同种
                        if(abs(q.extra.y - p.extra.y) > 0.5) continue;          // 同发射器
                        float ahead3 = (q.posSize.x - pos.x) * crossDirXB;
                        if(ahead3 > 1.0 && ahead3 < nearD3){      // 严格在前方且最近
                            nearD3 = ahead3;
                            nearPosB = q.posSize.xyz;
                            hasNearB = true;
                        }
                    }
                }
                // 槽位: 前方最近者后方backD + z侧向latD (左右翼=memberN符号)
                float colF3 = mod(float(memberN), 7.0) - 3.0;
                float colA3 = abs(colF3);
                float side3 = (colF3 >= 0.0) ? 1.0 : -1.0;
                float sp3 = spacing * 1.1;
                float backD3 = sp3 * (0.7 + colA3 * 0.32);       // 翼外逐级后退(两形同x)
                // 一字/人字morphing: 仅z侧向收放(6~20s周期, 段末25%平滑过渡)
                float formPer = 6.0 + fract(flockSeed * 0.617) * 14.0;
                float phM = fract(time / formPer + flockSeed);
                float segM = floor(time / formPer + flockSeed);
                bool lineNowM = fract(sin(segM * 91.7) * 43758.5453) < 0.5;
                bool lineNxtM = fract(sin((segM + 1.0) * 91.7) * 43758.5453) < 0.5;
                float morphM = smoothstep(0.75, 1.0, phM);
                float toLine = (lineNowM == lineNxtM) ? (lineNxtM ? 1.0 : 0.0)
                             : mix(lineNowM ? 1.0 : 0.0, lineNxtM ? 1.0 : 0.0, morphM);
                float latV3 = side3 * colA3 * sp3 * 0.85;        // 人字: 两翼展开
                float latL3 = side3 * colA3 * sp3 * 0.12;        // 一字: 近乎同列
                float latD3 = mix(latV3, latL3, toLine);
                float upD3 = sin(time * 0.7 + float(memberN) * 1.7) * 5.0 * pxS;
                if(hasNearB){
                    // 跟随者: 槽位在前方最近者后方 (温和追赶, k=0.35)
                    targetB = nearPosB - vec3(crossDirXB * backD3, 0.0, 0.0)
                            + vec3(0.0, upD3, latD3);
                    anchorVelB = vec3(crossDirXB, 0.0, 0.0) * maxSpdB;
                } else {
                    // 队首: 恒速领航 + 群级慢漂(z向, 全群同相=领航节奏)
                    float wobZ3 = sin(time * 0.13 + flockSeed * 2.1) * 12.0 * pxS;
                    vec3 dirW3 = normalize(vec3(crossDirXB * 3000.0, wobY3, wobZ3));
                    anchorVelB = dirW3 * maxSpdB;
                    targetB = pos + dirW3 * 400.0;
                }
            } else {
                // 单鸟: 恒速直线横穿 (arrive-seek远目标→恒速巡航)
                targetB = pos + vec3(crossDirXB * 3000.0, 0.0, 0.0);
            }
        }



        // === #1749 Seek → Reynolds速度匹配转向 (转向率有界=平滑弧线, 根治急翻) ===
        // 旧位置seek×4=840px/s²在速度饱和70px/s下产生12rad/s瞬时甩头(仿真实锤:
        // vx 0.2s内±60px/s来回翻, yawErr≈2.6rad持续) — 改Reynolds转向行为学标准形:
        // 期望速度=巡航×目标方向(近目标35%减速), 比例控制器kAlign收敛 →
        // 转向率≈alignKB(0.9~4.0 rad/s物种分化), 速度方向恒连续可微。
        vec3 toTargetB = targetB - pos;
        float distB = length(toTargetB);
        if(distB > 1.0 && maxSpdB > 1.0){
            if(isFlock){
                // #1749R2 群: 移动编队控制 — 期望速度=锚速+槽位恢复项(比例1.6/s)。
                // 成员速度匹配锚点=随群整体飞行, 无arrive减速→永不停留原地;
                // 恢复项把脱槽成员拉回槽位; 限幅1.12×巡航(短暂超速追槽, 稳态≈锚速;
                // v2椭圆锚速标定: 鸽|v|∈[0.6,1.35]×巡航均值0.9×, 雀[0.56,1.42]×均值1.0×)。
                // #1749R11 mode3: 链式跟随温和追赶 — velDes=锚速+槽位恢复×0.35
                // (追赶温和±, 稳态误差→0即恒速; cap/末级1.12×吸收瞬态)。
                bool m3FlockB = (emitModeB==3);
                vec3 velDesB = m3FlockB ? anchorVelB + toTargetB * 0.35
                             : anchorVelB + toTargetB * 1.6;
                if(m3FlockB){
                    // 横穿航向分量下限0.9×巡航 — 链式追赶的超前减速被钳住
                    // (全程无明显减速; 落后加速不受限, z/y自由)
                    float vx3 = crossDirXB * velDesB.x;
                    if(vx3 < maxSpdB * 0.9) velDesB.x = crossDirXB * maxSpdB * 0.9;
                }
                float capB = maxSpdB * 1.12;
                float vdLenB = length(velDesB);
                if(vdLenB > capB) velDesB *= capB / vdLenB;
                accel += (velDesB - vel) * alignKB;
            } else {
                // 单鸟: arrive-seek (近目标35%减速盘旋)
                vec3 seekDirB = toTargetB / distB;
                float arriveB = smoothstep(0.0, 160.0 * pxS, distB);
                vec3 velDesiredB = seekDirB * maxSpdB * (0.35 + 0.65 * arriveB);
                accel += (velDesiredB - vel) * alignKB;
            }
        }

        // === 扇翅升力 + 滑翔 ===
        // 扇翅节律: 每鸟相位独立; 滑翔窗(能量保存式): 周期性停扑
        float flapFreqB = (bsv==0||bsv==6) ? 8.0 : (bsv==1) ? 5.0 : (bsv==2) ? 1.5
                       : (bsv==3||bsv==7) ? 2.0 : (bsv==4) ? 2.0 : (bsv==5) ? 6.0
                       : (bsv==8) ? 3.6 : 3.0;
        // 锁定变体: 用面板 vfxA (含 0=滑翔). 随机: 用上表, 不被类型默认6盖掉.
        {
            int emIdW = int(p.extra.y);
            if(emIdW >= 0 && emIdW < uEmitterWindCount){
                if(emitters[emIdW].extraParams.z > 0.5)
                    flapFreqB = emitters[emIdW].velParams.w;
            }
        }
        float beatCycle = time * flapFreqB * 0.5 + flapPhaseB;
        // 滑翔窗: 每鸟独立节律 (glideB越大滑翔占比越大)
        float glideWin = step(fract(beatCycle * 0.23 + seed * 0.17), glideB);
        // 扇翅升力: 下扇正升力; 滑翔期=0 (靠seek维持高度)
        float flapLiftNow = (1.0 - glideWin) * max(0.0, sin(beatCycle * 3.14159)) * flapLiftB;
        accel.y += flapLiftNow;
        // 滑翔期微下沉+前倾加速 (真实滑翔能量交换)
        if(glideWin > 0.5){
            accel.y -= 30.0 * pxS;
            accel += velDir * 22.0 * pxS;
        }

        // === 有机微扰 (20%噪声, 自然感) ===
        float tFB = time * (0.5 + seedA * 0.5);
        vec3 npB = vec3(seed * 0.073, seed * 0.131, seed * 0.271);
        float wanderXB = fbm3(npB + vec3(tFB * 0.15, 0, 0)) - 0.5;
        float wanderYB = fbm3(npB + vec3(0, tFB * 0.15, 0)) - 0.5;
        float wanderZB = fbm3(npB + vec3(0, 0, tFB * 0.15)) - 0.5;
        accel += vec3(wanderXB * (emitModeB==3 ? 0.15 : 1.0), wanderYB * 0.6, wanderZB * 0.8) * 30.0 * activityB * pxS;

        // 物种机动修饰:
        if(bsv==1 && emitModeB!=3){
            // 燕子: 中频急转zigzag (俯冲标志)
            float zzT = time * (5.0 + seedB * 3.0);
            accel.xy += vec2(sin(zzT + seed * 10.0), cos(zzT * 1.4 + seed * 5.0)) * 90.0 * activityB * flyMulB * pxS;
        } else if(bsv==0){
            // 麻雀: 高频小幅波浪 (弹跳式; vy幅≈11px/s=0.16×巡航, 不压水平速度)
            float hb = time * (8.0 + seedB * 4.0);
            accel.y += sin(hb + seed * 7.0) * 90.0 * activityB * pxS;
        }

        // === 飞行力二次积分 (与昆虫同构) ===
        vec3 flightAccelB = accel - basicAccelB;
        vel += flightAccelB * dt;
        pos += flightAccelB * dt * dt * 0.5;

        // 速度上限 (散开冲量临时×2) + #1749 巡航速度下限 (活鸟不停滞)
        {
            float scatterBoostB = clamp(uMouse.w * 2.0, 0.0, 1.0);
            // #1749R11: mode3群末级钳1.12× — 链式追赶余量(温和, 稳态恒速)
            float maxSpdEffB = maxSpdB * (((isFlock && emitModeB==3) ? 1.12 : 1.0)
                                           + scatterBoostB);
            float spd3B = length(vel);
            if(spd3B > maxSpdEffB){ vel *= maxSpdEffB / spd3B; }
            // 巡航下限: 群成员0.55(#1749R2: 0.25→0.55 移动编队下槽位跟踪不减速停悬);
            // maxSpdB=0(vfxF=0特写)时下限同为0 → 与上限钳0不冲突
            float vminB = maxSpdB * (isFlock ? 0.55 : 0.45);
            if(maxSpdB > 1.0 && spd3B < vminB && spd3B > 0.01) vel *= vminB / spd3B;
        }

        // 顶部/底部: 钳在图片上/下 1/3 矩形内 (碰边折返, 不出带)
        if(emitModeB==1 || emitModeB==2){
            float yLo = boundsCenterB.y - boundsExtentB.y;
            float yHi = boundsCenterB.y + boundsExtentB.y;
            float xLo = boundsCenterB.x - boundsExtentB.x;
            float xHi = boundsCenterB.x + boundsExtentB.x;
            if(pos.y < yLo){ pos.y = yLo; vel.y = abs(vel.y); }
            if(pos.y > yHi){ pos.y = yHi; vel.y = -abs(vel.y); }
            if(pos.x < xLo){ pos.x = xLo; vel.x = abs(vel.x); }
            if(pos.x > xHi){ pos.x = xHi; vel.x = -abs(vel.x); }
        }
        // #1696: 固定位置+半径 — 钳在位置圆盘内 (碰边折返; 半径=0时最小圈兜底)
        if(emitModeB==4){
            float yLo = boundsCenterB.y - boundsExtentB.y;
            float yHi = boundsCenterB.y + boundsExtentB.y;
            float xLo = boundsCenterB.x - boundsExtentB.x;
            float xHi = boundsCenterB.x + boundsExtentB.x;
            if(pos.y < yLo){ pos.y = yLo; vel.y = abs(vel.y); }
            if(pos.y > yHi){ pos.y = yHi; vel.y = -abs(vel.y); }
            if(pos.x < xLo){ pos.x = xLo; vel.x = abs(vel.x); }
            if(pos.x > xHi){ pos.x = xHi; vel.x = -abs(vel.x); }
        }
        // 逆风侧: 锁定期望前进方向, 最低前飞速度, 禁止掉头
        if(emitModeB==3){
            float minFwd = max(maxSpdB * 0.35, 20.0 * pxS);
            vel.x = crossDirXB * max(abs(vel.x), minFwd);
        }

        // === #1749 3D航向状态机 — yaw=atan(-vx,-vz) (鱼/昆虫同构, 根治倒飞+死锁) ===
        // 语义: 头≡3D速度的水平方向; VS侧pitch=atan(vy,|vxz|)补垂直 → 头≡3D速度。
        // ⚠R2教训保留(#1748): 分量EMA直接当朝向有对顶角死锁 — 本块=分量EMA仅作
        //   平滑中间量, 权威朝向yawVel用角度最短弧dB直接平滑, 对顶角天然收敛。
        // ⚠R5语义保留(#1748): 大角差(>45°)立即贴合(头必须跟速度), 小角差快速平滑。
        // 门限随巡航速度缩放(R9n82鱼同款): 慢鸟(火烈鸟55px/s)巡游时trust不全冻结。
        {
            float spdHB = length(vel.xz);
            float thrLoB = min(40.0 * pxS, maxSpdB * 0.55);
            float thrHiB = max(min(75.0 * pxS, maxSpdB * 1.15), thrLoB + 8.0 * pxS);
            float trustB = smoothstep(thrLoB, thrHiB, spdHB);
            float yawCurB = yawVel;
            float emaCB = pitchVel, emaSB = rollVel;
            yawCurB = mod(yawCurB + 3.14159265, 6.2831853) - 3.14159265;
            if(trustB > 0.001){
                float yawRawB = atan(-vel.x, -vel.z);
                // EMA权重×trust² (#1749仿真: 近门限水平速度的yawRaw噪声翻转
                // 会把分量EMA平均塌缩到对顶方向 — trust²强抑制临界区更新)
                float kB = (1.0 - exp(-dt / 0.13)) * trustB * trustB;
                emaCB += (cos(yawRawB) - emaCB) * kB;
                emaSB += (sin(yawRawB) - emaSB) * kB;
                float yawTgtB = atan(emaSB, emaCB);
                float dB = yawTgtB - yawCurB;
                dB = mod(dB + 3.14159265, 6.2831853) - 3.14159265;
                float kA = (abs(dB) > 0.7853) ? 1.0 : min(1.0, 26.0 * dt);
                yawCurB += dB * kA * trustB;
                yawCurB = mod(yawCurB + 3.14159265, 6.2831853) - 3.14159265;
                float nL = max(length(vec2(emaCB, emaSB)), 1e-4);
                emaCB /= nL; emaSB /= nL;
            }
            yawVel = yawCurB;
            pitchVel = emaCB;   // angVel.x: yaw方向EMA cos (VS fallback)
            rollVel  = emaSB;   // rotation.w: yaw方向EMA sin (VS fallback)
        }

        // === Banking roll: 转弯倾斜 (屏幕XY转向面; 物种增益bankG) ===
        {
            float bankF = 0.0;
            float spdXY = length(vel.xy);
            if(spdXY > 5.0 * pxS && distB > 10.0 * pxS){
                vec2 vDirB = vel.xy / spdXY;
                vec2 tDirB = toTargetB.xy / max(distB, 1.0);
                float crossB = vDirB.x * tDirB.y - vDirB.y * tDirB.x;
                float trustB2 = smoothstep(25.0 * pxS, 55.0 * pxS, spdXY);
                bankF = clamp(crossB * 2.0, -0.45, 0.45) * bankGB * trustB2;
            }
            roll = clamp(bankF, -0.6, 0.6);
        }
        pitch = 0.0; // heading pitch由VS从vel计算
    }

    // === #1768 鱼群真3D游动物理 — 参照飞鸟(#1749)完全重写 (风主#8324) ===
    // #1993(统一世界系, 全鱼): 水面=xy(俯视锚90°面), z=水深(负=远/深, 透视
    // 近大远小)。水平巡游=xy(航向±turnMax扇区), 上下浮潜=z(物种垂直带altF),
    // 深浅穿越=z(zUseF); 视角只属相机, 游动/出生/行为零视角代码。
    // 架构(飞鸟同构):
    //   单鱼: 前向航路点走廊(水平航向±turnMax扇区转向 + 垂直带爬升角限幅引导 +
    //         深度限幅偏移) → Reynolds arrive-seek速度匹配转向(velDes-vel)×alignK
    //   群:   恒速行进锚点(椭圆|v|无零点无折返, ω自适应=锚速峰值0.55×巡航≤成员
    //         cap1.12×永不掉队) + 锚速解析导数 + 编队槽位 + 分离力 → Reynolds移动
    //         编队控制: velDes=锚速+槽位恢复×1.6 (成员速度匹配锚速=整体随群行进)
    //   与飞鸟差异(唯一, 需求#8324): 发射位置=固定位置(mode4)且发射点在水面mask
    //   内 → 出生(cs_emit圆盘rejection)与活动范围(目标/锚点黄金收缩+软推回水)
    //   全程控制在水面mask内。
    // 鱼mesh渲染接口(VS消费, 飞鸟无此): extra.w=swimPhase尾摆相位累加器,
    //   rotation.y=beatE尾摆能量(速比^0.75×转弯响应) — VS摆幅/行波包络。
    if(type==6u){
        // 逃离大鱼后10秒内不被鼠标吸引拉回(#2033风主#9267: 30→10s; 威胁在场
        // 的实时优先级门在扫描后L2882 — 本门覆盖扫描前速度强化等早期消费者)
        if(p.extra2.x > time && p.extra2.x < time + 60.0
           && fishSteerOrbit > 1.5)
            fishSteerW = 0.0;
        vec3 basicAccelF = accel;
        // 块首位置已含本帧 pos+=vel*dt. 满格退回再减 velStep*dt, 槽位留在游动前的格子.
        vec3 posBegF = pos;
        // #1915 生物网格: 块级共享状态(扫描块产出, 统一力块/迁移块消费)
        float bioMyLen = 1.0;                           // 本鱼有效体长px(扫描块按物种表+pxS细化)
        uint  bioSpecies = 0u;                          // speciesQ: 内置fsv / 动态256+variant
        vec3  bioSepF = vec3(0.0);                      // 分离力累积(全鱼含跨发射器跨物种)
        int   bioNSame = 0;                             // 同种邻居数(头鱼选举连任门)
        float bioThreatD = 1e9;                         // 最近捕食者距离
        vec3  bioThreatDir = vec3(0.0);                 // 指向捕食者单位向量
        float bioThreatLen = 0.0;                       // 捕食者体长px
        float bioEatD = 0.0;                            // 被捕食判定距离(体长×系数)
        float bioPreyD = 1e9;                           // 最近猎物距离
        vec3  bioPreyDir = vec3(0.0);                   // 指向猎物单位向量
        float bioPreyFarD = 1e9;                        // #1929R3: hunt远场锁定猎物距离
        vec3  bioPreyFarDir = vec3(0.0);                // #1929R3: hunt追击方向
        float bioPreyFarSpd = 0.0;                      // #1929R3: 远场猎物速度模(追击期望速度挂钩)
        bool  bioThreatHunt = false;                    // #1929R3: 最近威胁info位15=捕食中
        float bioThreatChase = 0.0;                     // #1929R3: 威胁速度朝向自己程度[-1,1]
        float condT = p.typeColor.w;                    // #1929R3: 捕食状态机计时槽
                                                          // (0=未计 | >0=正前锥猎物连续
                                                          // 起点time | <0=hunt触发时刻-|v|)
        bool  bioInGrid = false;                        // 本鱼在网格域内(出域=自由态)
        uint  myCellBg = 0u;
        bool  schoolJoin = false;                       // 已入群
        bool  schoolAmHead = false;                     // 本帧自己是头鱼
        bool  schoolToHead = false;                     // 未入群, 目标=头鱼
        int   disbandSlot = -1;                         // #9275: 头鱼槽号块级镜像(迁移块受阻解散CAS消费; -1=无效)
        uint  disbandCurH = 0u;                         // #9275: 头鱼槽值块级镜像
        vec3  schoolHeadPos = vec3(0.0);
        vec3  schoolHeadVel = vec3(0.0);
        bool  schoolHaveHead = false;
        vec3  schoolHeadWp = vec3(0.0);                 // #9277: 头鱼航点世界坐标(落群/追赶目标源; 0=无效)
        int fsv = clamp(int(shapeParam + 0.5), 0, 9); // 鱼种 0..9
        // #1873R3 动态类型: own-domain变体号(0..255)与内置fsv物种表语义无关 —
        // 统一fsv=9 与VS端(动态槽段→clamp(texIdx-62,0,9)=9)及前轮type6动态槽
        // 实测观感完全一致: spScF2==SPSCALE[10]渲染体长(#9092前=2.40)/slopeMax0.50/
        // 纺锤群形; 物种差异由@LUA_INJECT:cs_fish_params注入(tankBeh表按
        // shapeParam原始变体号索引)+cs_fish_behavior角色行为承担。
        if(aliasP) fsv = 9;
        float activityF = 0.5 + seedC * 1.0;
        int emitModeF = 0;
        float crossDirXF = 1.0;
        {
            int emIdM = int(p.extra.y);
            if(emIdM >= 0 && emIdM < uEmitterWindCount){
                emitModeF = int(emitters[emIdM].extraParams.x + 0.5);
                float dxM = emitters[emIdM].dirCone.x;
                if(abs(dxM) > 0.01) crossDirXF = sign(dxM);
            }
        }
        // #1800(风主#8413-1): 洄游群(fsv9)默认行为≡逆风侧(mode3) — 有效模式
        // 单点统一: 下游鱼块全部消费fishModeF(出生域/恒向穿越/wrap/消亡拦截/
        // 恒速钳/软推豁免/位置钳豁免/oob), 不再散布||fsv==9补丁(旧补丁漏掉
        // mode4圆钳/消亡力拦截等=行为parity缺口)。唯一差异=行进方向源:
        // mode3=dirCone.xy(逆水波风向), fsv9=windEnv.xy(自身面板风向, 顺风)
        // #1873 鱼缸: fsv9洄游判定用原始shapeParam(变体0-15) — 旧fsv钳9会把
        // 动态变体10-15误判成洄游群(恒向+编队雁阵); 内置表索引仍用钳9的fsv
        // #1873R3: 动态类型own-domain v9=真实物种槽豁免洄游模式
        int fishModeF = (int(shapeParam + 0.5) == 9 && !aliasP) ? 3 : emitModeF;

        // 游动不读视角, 也不按锚角拆轴. 俯视 Z=水深, 侧视 Y=水深, 只在水面 mask、鼠标射线和渲染旋转里用视角.

        // === 鱼种游动特征参数 (飞鸟十参数制同构) ===
        // maxSpd/seekF: 巡航速度/转向刚度 | turnMax: 航路点扇区半角(rad)
        // legPer: 航段周期(s) | altF: 垂直活动带(-1低~+1高) | zUse: 纵深穿越幅度
        // bankG: 转弯倾斜增益 | flock: 0=单鱼 1=群
        float maxSpdF, seekFF, turnMaxF, legPerF, altF, zUseF, bankGF, flockF;
        // #1873R11: 鱼缸Lua注入hook扩展参数通道(fish.lua CS_PARAMS_BODY写入)
        //   fishCruiseF=物种巡航速度(1080域): 摆频摆幅vCr基准/ram ventilation
        //   判据/交互速度地板共用 — 内置鱼群10类的巡航=vCr表本就同源零变化;
        //   fishHzF=物种尾摆频率: 内置fsv表只覆盖内置10类(鱼缸alias后恒fsv9
        //   →恒2.0Hz), 36物种anim.swimHz(1.2~4.6Hz,与体长负相关)经此直达
        //   CS相位累加器(与VS effHzV/FS sk1.x同源, 旧=频率域三端脱钩)。
        //   0=未设置 → 内置鱼群全走原逻辑零回归。
        //   fishIdleK=#1873R18 idle状态导出(0=游动/1=悬停): cs_fish_params
        //   注入体计算, cs_fish_behavior注入体frzY冻结yaw消费(注入体作用域
        //   隔离, 必须经此main级声明传递); 内置鱼恒0。
        float fishCruiseF = 0.0, fishHzF = 0.0, fishIdleK = 0.0;
        // #1929(槽位化空间管理): fishBioLenF=精确渲染全长px(cs_fish_params注入
        // 按VS同源链计算: 2.271×sizeK×cm×scaleOf×个体方差×szLive/10×pxS —
        // 旧近似size×spScale×1.75对动态鱼低估~3倍, 槽位/分离/体型判定全失准)。
        // 0=未设置 → 内置鱼群走旧近似链零回归。
        // #2011: fishFlockF群游权重通道废除 — 动态flock种直接flockF=1走
        // isSchool默认群游(头鱼领航+槽位), boids邻域力消费块已删。
        float fishBioLenF = 0.0;
        // 逃离系数: 内置鱼按fsv给默认, 鱼缸注入按物种表覆盖.
        // fishEscStyle: 1疾游 2减速回游 3急转. fishLen1080>0走体长爆发公式.
        float fishEscK = 1.8, fishEscStyle = 2.0, fishEscT = 2.2;
        float fishLen1080 = 0.0, fishSzRatio = 1.0, fishCruiseRaw = 0.0;
        // #1768R2: legPer缩短~35%(航段频更新=y/z带目标常换, 参照鸟短航段)+
        //          zUse↑(深度穿越幅度增大)
        // #1784(风主)重构物种表: 5单鱼(小鱼/大鱼/红金锦鲤/鲑鱼)+5鱼群
        // (小鱼群/大鱼群/锦鲤群/鲑鱼群/洄游群 — 洄游群flock0走mode3恒向行为)
        if(fsv==0){            // 小鱼: 快而碎, 频繁小转向
            maxSpdF=90.0+activityF*25.0; seekFF=450.0; turnMaxF=0.55; legPerF=2.2+fract(seed*0.371)*1.4; altF=0.0;  zUseF=0.55; bankGF=1.0; flockF=0.0;
        } else if(fsv==1){     // 大鱼: 稳重巡航, 大回环慢转
            maxSpdF=60.0+activityF*18.0; seekFF=380.0; turnMaxF=0.42; legPerF=4.0+fract(seed*0.371)*4.0;  altF=0.0;  zUseF=0.50; bankGF=1.0; flockF=0.0;
        } else if(fsv==2 || fsv==3){ // 红锦鲤/金锦鲤: 悠缓漫游, 偶发上浮
            // #2019(风主#9150): 锦鲤游速加倍 38+10a→76+20a (vfxF游速倍率默认1不动)
            maxSpdF=76.0+activityF*20.0; seekFF=300.0; turnMaxF=0.40; legPerF=5.0+fract(seed*0.371)*4.0;  altF=-0.2; zUseF=0.45; bankGF=0.9; flockF=0.0;
        } else if(fsv==4){     // 鲑鱼: 巡航+周期冲刺
            maxSpdF=70.0+activityF*20.0; seekFF=420.0; turnMaxF=0.50; legPerF=3.0+fract(seed*0.371)*2.5;  altF=0.0;  zUseF=0.50; bankGF=1.0; flockF=0.0;
        } else if(fsv==5){     // 小鱼群: 密集饵球急转
            // #1869(风主): 小鱼速度×0.66 — 旧120+30act过于夸张(全场最快最躁)
            maxSpdF=(120.0+activityF*30.0)*0.66; seekFF=550.0; turnMaxF=0.70; legPerF=2.0+fract(seed*0.371)*1.5; altF=0.0;  zUseF=0.50; bankGF=1.2; flockF=1.0;
        } else if(fsv==6){     // 大鱼群: 松散纺锤洄游
            maxSpdF=95.0+activityF*20.0; seekFF=450.0; turnMaxF=0.60; legPerF=2.5+fract(seed*0.371)*1.5; altF=0.0;  zUseF=0.45; bankGF=1.1; flockF=1.0;
        } else if(fsv==7){     // 锦鲤群: 缓游聚团, 悠然巡游
            // #2019(风主#9150): 锦鲤游速加倍 45+12a→90+24a
            maxSpdF=90.0+activityF*24.0; seekFF=320.0; turnMaxF=0.40; legPerF=4.5+fract(seed*0.371)*3.0; altF=-0.1; zUseF=0.45; bankGF=0.9; flockF=1.0;
        } else if(fsv==8){     // 鲑鱼群: 纺锤编队巡航冲刺
            maxSpdF=88.0+activityF*22.0; seekFF=430.0; turnMaxF=0.55; legPerF=2.8+fract(seed*0.371)*2.0; altF=0.0;  zUseF=0.50; bankGF=1.1; flockF=1.0;
        } else {               // 9洄游群: 鲑鱼洄游 — 单向恒向(方向=粒子风向, mode3行为强制)
            maxSpdF=75.0+activityF*20.0; seekFF=420.0; turnMaxF=0.50; legPerF=3.0+fract(seed*0.371)*2.5; altF=0.0;  zUseF=0.50; bankGF=1.0; flockF=0.0;
        }
        if(fsv == 0 || fsv == 5){ fishEscStyle = 3.0; fishEscK = 2.2; fishEscT = 1.4; }
        else if(fsv == 4 || fsv == 8){ fishEscStyle = 1.0; fishEscK = 2.0; fishEscT = 2.6; }
        else if(fsv == 2 || fsv == 3 || fsv == 7){ fishEscK = 1.5; fishEscT = 2.8; }
        fishCruiseRaw = maxSpdF;
        // 鱼缸注入可写. 游动不读这两个量.
        float camPitchAngF = 0.0;
        float viewCosF = 1.0;
        // #1873 鱼缸: Lua注入钩子 — 物种表覆盖入口(fvidx 10-15动态变体的
        // 行为参数重定义: maxSpdF/seekFF/turnMaxF/legPerF/altF/zUseF/bankGF/flockF
        // 均可直接重新赋值; fishModeF=fsv9洄游映射亦在此后可改)。
        // 作用域: 上述8参数 + fsv/emitModeF/fishModeF/activityF/pxS + emitters SSBO。
        // @LUA_INJECT:cs_fish_params

        // 鱼群/鱼缸共用: 胆怯、逃离余波、急转、吸引游离、大鱼驱离抬速.
        // 鱼缸注入只写 fishEsc*/fishLen1080/fishCruiseRaw, 算法在这里.
        {
            float cruiseRef = (fishCruiseF > 1.0) ? fishCruiseF : maxSpdF;
            bool repelS = (fishSteerW > 0.001 && fishSteerOrbit < 1.5);
            float flockS = flockF;   // #2011: fishFlockF通道废除, 群游种flockF=1
            // 驱离转向刚度保持引擎原值(×(1+9w)). 胆怯只进惊慌和冲刺, 不把转弯磨慢.
            float fearS = 1.0;
            if(repelS){
                fearS = clamp(1.35 - cruiseRef / 120.0, 0.30, 1.15)
                      * ((flockS > 0.05) ? 1.12 : 1.0)
                      * (1.0 + fishIdleK * 0.45)
                      * (0.70 + 0.60 * fract(seed * 0.371));
            }
            float indS = 0.85 + 0.35 * fract(sin(seed * 91.17) * 43758.55);
            float panicS = clamp(p.extra2.y, 0.0, 1.0);
            float decS = dt / max(fishEscT * (0.8 + 0.4 * indS), 0.5);
            if(!repelS) decS *= 2.5;
            panicS = max(panicS - decS, 0.0);
            if(repelS) panicS = max(panicS, min(fishSteerW * clamp(fearS, 0.55, 1.25), 0.98));
            p.extra2.y = panicS;
            fishIdleK *= 1.0 - smoothstep(0.03, 0.25, panicS);
            if(repelS || panicS > 0.001){
                if(fishLen1080 > 1.0){
                    float baseE = maxSpdF;
                    float cycE = floor(time / max(legPerF, 0.1));
                    float epE = 0.90 + 0.30
                        * fract(sin(cycE * 53.77 + seed * 91.73) * 43758.55);
                    float vmaxE = cruiseRef * fishEscK * 2.0 * indS * epE * fishSzRatio;
                    vmaxE = min(vmaxE, 6.0 * fishLen1080);
                    vmaxE = max(vmaxE, baseE);
                    float rampE = smoothstep(0.05, 0.75, fishSteerW);
                    float postE = (fishEscStyle < 1.5) ? panicS
                                : (fishEscStyle < 2.5) ? panicS * panicS * sqrt(panicS)
                                                       : panicS * sqrt(panicS);
                    float vE = baseE + (vmaxE - baseE) * max(rampE, postE);
                    float flyE = uTypeBuoyancy[4].w;
                    int emE = int(p.extra.y);
                    if(emE >= 0 && emE < uEmitterWindCount)
                        flyE = emitters[emE].emitParams.w;
                    flyE = clamp(flyE, 0.0, 3.0);
                    vE /= max(flyE * (repelS ? (1.0 + 1.2 * fishSteerW) : 1.0), 0.05);
                    maxSpdF = max(maxSpdF, vE);
                    if(repelS) fishCruiseF = 1.0;
                } else {
                    maxSpdF *= mix(1.0, 1.0 + 0.5 * fishEscK, panicS);
                }
                if(fishEscStyle > 2.5 && panicS > 0.02 && fishSteerW < 0.3){
                    float zE = smoothstep(0.05, 0.45, panicS);
                    legPerF *= mix(1.0, 0.32, zE);
                    turnMaxF = min(turnMaxF * mix(1.0, 1.9, zE), 1.25);
                }
            }
            float r8tS = p.extra3.w;
            if(r8tS > 0.0 && time - r8tS < 0.5){
                float kR8S = 1.8 - 0.8 * clamp((time - r8tS) / 0.5, 0.0, 1.0);
                float baseCS = (fishCruiseF > 1.0) ? fishCruiseF : cruiseRef;
                maxSpdF = max(maxSpdF, kR8S * baseCS);
            }
            // (#1993: R14游离状态机随鱼缸双轨删除 — 哨兵fishMouseW3恒false,
            //  全鱼交互统一2D穿掠-回转路径, fishO3由检测端hash块供给)
            if(aliasP)
                p.extra2.z = max(maxSpdF, 1.0);
        }

        // 游速倍率 vfxF: per-emitter (emitParams.w), 无归属回退 uTypeBuoyancy[4].w
        float flyMulF = 1.0;
        {
            int emIdFf = int(p.extra.y);
            float vfxFf = uTypeBuoyancy[4].w;
            if(emIdFf >= 0 && emIdFf < uEmitterWindCount)
                vfxFf = emitters[emIdFf].emitParams.w;
            flyMulF = clamp(vfxFf, 0.0, 3.0);
        }
        // Reynolds转向增益 (飞鸟同款: seekF×0.005, 速率参数不随flyMul/pxS缩放 —
        // 慢动作时转向仍敏捷才是活鱼)
        // #1778R6: 废R5驱离期alignKF×8 — 高刚度把成员瞬间拽向velDes(锚点+
        // 槽位), 与转向偏转打架=驱离期全群挤向锚点一小团根因; 转向全部由
        // 目标/cruiseDir偏转承担(偏转已含在velDes里, 常规刚度自然跟随)。
        // ★#2029(风主#9236): 0.005→0.010 转弯刚度×2(耗时减半) — 常规巡游
        // 转向ω≈alignKF(rad/s)是瓶颈(低于ω物理上限), 内置10种+鱼缸注入
        // (seekFF=b0.y)全鱼同源生效; 交互期×(1+9w)同基放大, kGuard 0.85
        // 守卫保发散安全。
        float alignKF = seekFF * 0.010;
        // 巡航按图片/FBO尺度 (1080 为 1): ImageArea缩小时不相对图面游太快
        float pxS = max(screenScale, 0.05);
        maxSpdF *= flyMulF * pxS;

        // #1784R6(风主): 水波透视游速衰减(上慢下快) — 图片底部正常速度,
        // 图片顶部×(1-T)线性过渡(T=水波slot「透视效果」vfxE, 鱼无独立透视滑条
        // 复用水波)。maxSpdF是全部速度统一源(mode3锚速/前速/seek/钳制/
        // vminF(L2475从maxSpdF派生)全消费它) → 一处乘全链生效。
        // #2007(风主#9113③承接): 全mode通用化 — 删mode3/4门, 全图(0)/顶部(1)/
        // 底部(2)/逆风侧(3)/固定位置(4)/全屏(5)一律同式同门; 语义只适用水面mask
        // 情况(uFishPerspT>0需水波激活, 域=mask矩形优先), 延用#1784R6鱼群已实现
        // 机制零新逻辑, 与VS渲染透视(#1805 fishWaterF单一门 sizeMul上小下大)
        // 观感同向协调。
        // #1786(风主#8390"鱼群鼠标交互失效, 参照飞鸟修复"): 鼠标交互激活期
        // (fishSteerW>0)豁免T衰减 — maxSpdF同时是转向seek的动力源(velDes=
        // seekDir×maxSpdF, 差值控制加速度∝它), 鱼群默认位置图上部(t01≈0.8)
        // ×T后速度仅剩44%~20% → 鼠标驱散/吸引的转向动力同步衰减=几乎无响应
        // 观感; 飞鸟交互力直推accel独立于巡航速度恒生效。交互期恢复全速,
        // 驶出影响域(fishSteerW归零)自然回落透视减速 — 透视观感与交互灵敏兼得。
        if(fishSteerW <= 0.001){
            if(uFishPerspT > 0.001){
                // 域=活动区y范围: mask激活用mask矩形(hw>0.5双保险防默认值0.5误判),
                // 否则emitter盒(posShape.y±sizeDir.y*0.5), 越界兜底全速
                float vTop, vBot;
                if(uWaterMaskActive > 0.5 && uFishMaskRect.z > 0.5){
                    vTop = uFishMaskRect.y + uFishMaskRect.w;   // 鱼域y上(L155)
                    vBot = uFishMaskRect.y - uFishMaskRect.w;
                } else {
                    int emIdPt = int(p.extra.y);
                    if(emIdPt >= 0 && emIdPt < uEmitterWindCount){
                        vTop = emitters[emIdPt].posShape.y + emitters[emIdPt].sizeDir.y*0.5;
                        vBot = emitters[emIdPt].posShape.y - emitters[emIdPt].sizeDir.y*0.5;
                    } else { vTop = 1.0; vBot = 0.0; }
                }
                float t01 = clamp((pos.y - vBot) / max(vTop - vBot, 1.0), 0.0, 1.0);
                // #1805(风主#8422"毫无透视效果"): 参考域改水域纵向范围 — t01
                // (图底0/图顶1)按水域v区间[uFishPerspSpan.y=水底v, .x=水顶v]
                // 重映射为水域内满量程(水顶=1最慢/水底=0全速); 全图水域
                // [0,1]≡旧图片高度语义零变化; 与VS上小下大同一参考域。
                float sT01 = clamp((t01 - (1.0 - uFishPerspSpan.y))
                                 / max(uFishPerspSpan.y - uFishPerspSpan.x,
                                       0.001), 0.0, 1.0);
                maxSpdF *= 1.0 - uFishPerspT * sT01;
            }
        }
        // #9161: 交互强化(下方L2473块×2.2)前的巡航基准 — turnSeekF信任门
        // 消费(交互期速度比被强化稀释=激励磨平); 含flyMul/pxS/透视衰减,
        // 非交互期≡maxSpdF零变化。
        float cruiseBaseF = max(maxSpdF, 1.0);

        // #1786R2b(风主#8390"参照飞鸟, 效果要明显" + "行为驱动, 禁硬推"):
        // 鼠标交互**行为强化** — 期望速度+转向刚度随交互激活度(fishSteerW
        // =falloff 0~1)提升: ①maxSpdF是期望速度/锚速/vmin/上限统一源(seek
        // 平滑趋近=行为目标级, 非速度硬改; 逃逸/绕行最高×1.8巡航=受惊加速
        // 观感立竿见影); ②alignKF转向刚度+100%=快速摆尾掉头(R2直推实测
        // 出水面mask+离心甩散+R3倒退同源, 全废; 行为驱动目标方向经下方
        // 黄金收缩恒在水内=驱散永不推出水面)。驶出影响域steerW归零, 期望
        // 速度/刚度自然回落(行为参数, 非渐涨源)。
        // #1790R4(风主#8396/#8400/#8403): ①驱离/点击散开"100ms内完成摆尾转向
        // 和加速" — 纯行为驱动(seek力): 刚度×(1+9·w)(τ≈36~67ms)+速度: 驱离
        // ×(1+1.2w)≈×2.2巡航(≈飞鸟驱离量级); 吸引穿掠×(1+0.4w)=×1.4巡航
        // (抢食冲刺)。②吸引回转段(orb=1): 速度×0.80+刚度×2.5 = 抢食C-start
        // 爆发急转(0.3~0.5s完成掉头, 快速大幅度摆尾由尾摆链turnNavF→beatE
        // 承载)。③mode3/fsv9洄游恒速豁免速度调制(恒速钳瞬时归一=段切换
        // 一帧急刹)。④dt守卫: 显式欧拉K·dt≤0.85(warmup dt=1/8发散防护)。
        if(fishSteerW > 0.001){
            bool atrF = fishSteerOrbit > 1.5;                  // 吸引语义
            // #2033: 吸引"回转段"=航点状态机③绕行相(extra3.y>2.5) — 旧orbA
            // 连续场转身权重已随目标偏转废除
            float orbF = atrF ? ((p.extra3.y > 2.5) ? 1.0 : 0.0)
                              : fishSteerOrbit;
            if(fishModeF == 3) orbF = 0.0;             // 洄游恒速豁免
            // #1873R9d(风主钦定终版): ①**驱散绝不降速** — 纯加速×(1+1.2w),
            // orbF(转身权重)零参与(旧版喂进0.80端点=驱散反降速, "接近降速
            // →落噪声带→俯仰抖"元凶), 满刚度(1+9w)果断转身逃离;
            // ②**吸引穿掠×(1+0.4w)加速, 回转段×0.80绕行减速保留**(回转=
            // 鱼自身绕行行为, 减速是绕行物理合理性)。
            maxSpdF *= atrF ? mix(1.0 + 0.4 * fishSteerW, 0.80, orbF)
                            : (1.0 + 1.2 * fishSteerW);
            // #1873R11(风主"慢速鱼鼠标交互时也要加速"): 交互速度地板 —
            // 乘法强化对慢鱼(神仙34px/s)只到48px/s仍然慢; 慢速鱼是"不爱
            // 快游"不是"不会快游": 交互期期望速度下限=max(巡航×2.6,
            // 110px/s@1080) — 神仙交互冲至88~110(惊觉逃窜/抢食冲刺量级),
            // 快鱼(蓝枪150×2.2=330)远高于地板不受影响。吸引回转段(orbF
            // ≥0.5绕行展示)豁免 — 绕行求偶本就慢速优雅。fishCruiseF未
            // 设置(内置鱼群)=纯乘法零变化。
            if(fishCruiseF > 1.0 && (!atrF || orbF < 0.5)){
                float spdFloorF = fishCruiseF * flyMulF * pxS;
                maxSpdF = max(maxSpdF, max(spdFloorF * 2.6, 110.0 * pxS));
            }
            // 刚度: 驱散满刚度(1+9w)果断转身逃离(orbF零参与); 吸引回转段
            // #8854R12b(风主#8857 R12复测"无改善+范围变大"): 5.0→3.0 —
            // 高刚度对摆动目标过冲震荡(方向场已重构连续, 3.0果断不过冲)。
            if(atrF) alignKF *= 1.0 + mix(9.0 * fishSteerW, 3.0, orbF);
            else     alignKF *= 1.0 + 9.0 * fishSteerW;
            float kGuard = alignKF * dt;
            if(kGuard > 0.85) alignKF = 0.85 / max(dt, 1e-4);
        }

        // === 特写静态 (auto-test特写API专用, 生产恒0) ===
        // w∈(0.5,1.5]=单鱼静态锁定(速度冻结+头朝屏幕右侧影); w>1.5=群showcase
        // (锚点冻结域心, 编队槽位围绕展示 — 成员可见不堆叠)
        bool fishStatic = false;
        bool schoolShow = false;
        {
            float cvwF = 0.0;
            int emIdCs = int(p.extra.y);
            if(emIdCs >= 0 && emIdCs < uEmitterWindCount)
                cvwF = emitters[emIdCs].viewParams.w;
            fishStatic = (cvwF > 0.5) && (cvwF <= 1.5);
            schoolShow = (cvwF > 1.5);
        }

        // === 目标域 (飞鸟同构) ===
        // #1993(统一世界系): 域=世界系水域盒(x/y=水面, z=水深带), 不按视角/
        // 类型改轴 — z层分布由wpZhabit习性带承载(原#1873鱼缸z域轴向扩展
        // 随双轨删除)。
        vec3 boundsCnF = (uBoundsMin.xyz + uBoundsMax.xyz) * 0.5;
        vec3 boundsExtF = (uBoundsMax.xyz - uBoundsMin.xyz) * 0.4;
        // 顶部/底部: 游动范围=发射盒
        if(fishModeF==1 || fishModeF==2){
            int emIdB = int(p.extra.y);
            if(emIdB >= 0 && emIdB < uEmitterWindCount){
                boundsCnF = emitters[emIdB].posShape.xyz;
                boundsExtF = emitters[emIdB].sizeDir.xyz * 0.5;
            }
        }
        // 固定位置+半径 — 游动活动范围=位置圆盘 (半径==0 → 全图域)
        // #1768R2: z=独立深度带 max(esz.z, 220px) — xy域=水面活动区(小圆盘),
        // z=水下纵深(鱼自由上下游深, 近大远小穿越; 旧60px下限=深度变化不可见)
        // #1778R5(风主#8346-3): 活动域=位置(x,y)+半径的**圆** — sizeX/Y语义
        // 统一为半径(与UI圈/cs_emit出生盘一致, 原各自×0.5=半半径错位);
        // xy取内接方0.7071×r(目标生成恒在圆内, 位置圆钳用全径r见域钳块);
        // r==0(esz全0) → 不覆盖bounds=全局域(出生点(x,y)单点, 活动范围全图)
        if(fishModeF==4){
            int emIdB = int(p.extra.y);
            if(emIdB >= 0 && emIdB < uEmitterWindCount){
                vec3 esz = emitters[emIdB].sizeDir.xyz;
                if(max(esz.x, max(esz.y, esz.z * 2.0)) > 0.5){
                    boundsCnF = emitters[emIdB].posShape.xyz;
                    boundsExtF = vec3(max(esz.x, 60.0*pxS) * 0.7071,
                                      max(esz.y, 60.0*pxS) * 0.7071,
                                      max(esz.z * 0.5, 220.0*pxS));
                }
            }
        }

        // === #1768 水面mask限定 (与飞鸟唯一差异, 需求#8324) ===
        // 发射位置=固定位置(mode4)/逆风侧(mode3) 且 发射点在水面mask内 →
        // 活动范围控制在水内: 目标/群锚点黄金收缩(下方) + 位置软推+法向反弹
        // 兜底; 出生rejection在cs_emit。#1776(#8343): mode3逆风穿越水面时
        // 同样钳制 — 目标落在岸上即黄金收缩回水内=沿水道穿越
        // #1778(风主#8346需求3): 底部(mode2)也须限制在水内; mode3发射器
        // posShape在图外(水面mask=0) → 旧"发射点在水内"判定对mode3恒false
        // =#1776写入形同虚设! 改为行进路径多点采样(图中心/半程/全程)任一在水内
        bool inWaterF = false;
        {
            int emIdWm = int(p.extra.y);
            if(uWaterMaskActive > 0.5 && emIdWm >= 0 && emIdWm < uEmitterWindCount){
                if(fishModeF == 4 || fishModeF == 0 || fishModeF == 1 ||
                   fishModeF == 2 || fishModeF == 5){
                    // #1955(风主"水面mask对鱼群出生/活动范围限制失效"): 全盒域类
                    // 发射器(0全图/1顶/2底/4固定圆盘/5全屏FS)mask激活即水域约束
                    // (inWaterF=true) — 出生端已保证水内出生(盒/盘内rejection+
                    // 全败不出生), 存量鱼必为水内鱼。点采样(旧mode4中心+0.7半径
                    // 5点/mode0/1无探针)无法覆盖任意发射域∩水几何 — w.jpg实测:
                    // 窄水带(水洼21px高/河48px宽)与圆盘交叠恰好避开5采样点→
                    // inWaterF=false→软推/锚点水内化/目标钳制全部旁路=96%鱼水外
                    // 自由游。语义统一"mask存在=约束"(风主#8413-4语义升级);
                    // mode3保留行进线9点探针(横穿语义)。mode5(全屏FS)由
                    // #1955"出生点必须先检测mask"并入(FS侧mask同步后同链生效)。
                    inWaterF = true;
                } else if(fishModeF == 3){
                    // 逆风侧/洄游群: 沿行进向穿水面矩形中心线的9点采样 —
                    // #1778R7(风主#8358"风170°穿mask/出生mask外"根治): 旧3点
                    // (图中心/0.55/1.0×半对角)采样域=uCollision(RT 1024)半对角
                    // 且点稀疏 → 斜风/陡岸线图(水面线在中下)三点全落岸/图外
                    // → inWaterF恒false=整个水域机制(转向/钳制/软推/重生)失效!
                    // 新: 矩形中心±行进向×矩形半对角, 9点均匀, 任一水内即启用。
                    // #1784: fsv9洄游群行进向=粒子风向windEnv(顺风), mode3=逆风dirCone
                    // #1800: fsv9方向链与恒向块同源(windEnv→dirCone=CPU自身风向
                    // 单位), 风力=0时不再水平兜底探错方向(探测/行进脱节)
                    vec2 dwC2 = emitters[emIdWm].dirCone.xy;
                    if(fsv == 9
                       && dot(emitters[emIdWm].windEnv.xy,
                              emitters[emIdWm].windEnv.xy) > 0.01)
                        dwC2 = emitters[emIdWm].windEnv.xy;
                    if(dot(dwC2, dwC2) > 0.01) dwC2 = normalize(dwC2);
                    else dwC2 = vec2(crossDirXF, 0.0);
                    // #1778R19: 矩形鱼域坐标单源(uFishMaskRect) — 旧世界域
                    // center换算在缩放/图心偏移下错位(九点探针采错域=水域
                    // 机制整体失效=游出mask的连带根因之一)
                    vec2 rc3 = uFishMaskRect.xy;
                    float rd3 = length(uFishMaskRect.zw);
                    for(int kS3 = 0; kS3 < 9; kS3++){
                        float tS3 = (float(kS3) / 8.0 * 2.0 - 1.0) * rd3;
                        if(waterMaskAt(rc3 + dwC2 * tS3) > 0.5){
                            inWaterF = true;
                            break;
                        }
                    }
                }
            }
        }

        // === 目标生成 ===
        vec3 targetF;
        vec3 anchorF = vec3(0.0);
        vec3 anchorVelF = vec3(0.0);   // 群锚速(解析导数) — 移动编队控制用
        // #1778R16(风主"出生和活动范围远小于mask范围"根治): 逆风侧=模拟洄游
        // — 撤销编队: 旧群锚+槽位把全种群捆成±3×spacing(~百px)小团, 槽位seek
        // 把任意出生位置的鱼秒拖进编队=出生/活动范围观感塌缩 vs mask全水域。
        // 洄游语义=分布式种群: 每鱼独立恒向巡游(mode3单鱼target=pos+cruise
        // ×10000), 出生全水域均匀采样(cs_emit R12b), 种群沿各自洄游线铺满
        // 水面mask, 触岸切向滑行(R15)。
        // #1784: fsv9洄游群恒走单鱼分布式洄游(fishModeF=3经flock0+恒向块双保证)
        // — 群锚+槽位会把种群捆成小团, 与洄游"铺满水域各自洄游线"语义冲突
        bool isSchool = (flockF > 0.5) && !(fishModeF == 3 && !schoolShow);
        int memberN = 0;
        float memberFF = 0.0;
        float spacing = 26.0 * pxS;
        float flockSeed = float(int(p.extra.y) >= 0 ? int(p.extra.y) : 0);

        // === #1915 生物网格邻域扫描 — 空间管理系统的行为力数据源 ===
        // 单次遍历格子邻域(轴向范围按查询半径自适应: 小鱼3³格/大鱼最多9³格内
        // clamp到4), 同时收集: ①分离力(跨发射器跨物种=防重叠, 替换旧O(N²)扫描)
        // ②同种邻居计数(头鱼选举) ③槽位悬殊判定的捕食者/最近猎物(追逐/躲避)。
        // 网格槽位由迁移块(块尾)增量维护; 死槽(id指向死粒子)按velLife.w跳过。
        // #1929: 体型互判体长连续比(≥uBioGrid.z倍, #2033风主钦定2.0) — bioShapeOf(lenPx)
        // 派生理论槽位, 与len连续比值语义等价但与占用格数解耦(量化稳定)。
        int bioMySlots = 1;                              // #1929: 自身理论总槽位
        int bioThreatSlots = 0;                          // #1929: 最近捕食者槽位
        if(uBioGrid.x > 0.5){
            float spScBg = (fsv == 0 || fsv == 5) ? 1.00
                          : (fsv == 1 || fsv == 6) ? 3.00
                          : (fsv == 4 || fsv == 8 || fsv == 9) ? 4.00 : 5.00;
            bioMyLen = (fishBioLenF > 0.0) ? fishBioLenF
                     : max(size * spScBg * 1.75 * pxS, 1.0);
            bioMySlots = bioTotalOf(bioMyLen);
            bioSpecies = aliasP ? (256u + uint(clamp(shapeParam, 0.0, 255.0)))
                                : uint(fsv);
            bioInGrid = bioCellOf(pos, myCellBg);
            if(bioInGrid){
                vec3 cellSzBg = max((uBioGridMax - uBioGridMin) / 64.0, vec3(1e-4));
                // #1929R3: 本鱼体轴朝向(与迁移块fwdBg同源: heading-first头≡运动方向,
                // 低速fallback +x) — prey前锥判定基准
                vec3 fwdMeBg = (length(vel) > 1.0) ? normalize(vel) : vec3(1.0, 0.0, 0.0);
                float sepRMax = max(bioMyLen * 0.875, 12.0 * pxS);  // 与旧sep同尺度
                float perR = max(2.2 * bioMyLen, sepRMax);          // 捕食感知半径(体长比例)
                // #1929: 威胁感知半径独立放大 — 精确len链后小鱼bioMyLen≈0.5格,
                // 旧2.2×len感知过窄(x向≤2格), 槽位悬殊大鱼常在邻域外=小鱼
                // 逃离失效实测根因(背离率44%≈随机/速度零分化)。侧线预警语义:
                // ≥3×身长且≥90pxS下限。
                // #1991: 240pxS→90pxS — 生态不变式"猎物警觉半径<捕食者突击圈"
                // (trigR=max(2格,2.2×len), 大鱼len52.5: 115px): 否则小鱼永远先
                // 于进锥散开=大鱼前锥真空→hunt"连续1s"永不满足→捕食行为灭绝。
                // 跨尺度: 90pxS<115✓ / 4K 180pxS<231✓。
                float threatR = max(3.0 * bioMyLen, 90.0 * pxS);
                float rQ = max(sepRMax, max(perR, threatR));
                // #1991: nAx上限按轴分离 — 旧三轴同钳1..5在z轴格子薄时
                // (域厚/64实测23.75px) z向覆盖仅±5格=±118px<threat感知半径
                // (90~180pxS): 两群z分离后大鱼在感知圈内却在格子遍历盲区
                // =跨种互判数据饥饿(三症状直接根因)。z放宽到17(±404px),
                // xy保持5。
                ivec3 nAx = clamp(ivec3(vec3(rQ) / cellSzBg) + ivec3(1),
                                  ivec3(1), ivec3(5, 5, 17));
                ivec3 ccBg = ivec3(int(myCellBg & 63u),
                                   int((myCellBg >> 6u) & 63u),
                                   int((myCellBg >> 12u) & 63u));
                for(int dz = -nAx.z; dz <= nAx.z; dz++)
                for(int dy = -nAx.y; dy <= nAx.y; dy++)
                for(int dx = -nAx.x; dx <= nAx.x; dx++){
                    ivec3 ncBg = ccBg + ivec3(dx, dy, dz);
                    if(any(lessThan(ncBg, ivec3(0))) || any(greaterThanEqual(ncBg, ivec3(BIO_DIM))))
                        continue;
                    uint nciBg = uint(ncBg.x) + 64u * (uint(ncBg.y) + 64u * uint(ncBg.z));
                    uvec4 nidsBg = bioCells[nciBg].ids;
                    uvec4 ninfBg = bioCells[nciBg].info;
                    for(int sBg = 0; sBg < 4; sBg++){
                        uint idBg = nidsBg[sBg];
                        if(idBg == 0u || idBg == idx + 1u) continue;
                        Particle qBg = particles[idBg - 1u];
                        if(qBg.velLife.w <= 0.0) continue;
                        float nLenBg = bioInfoLen(ninfBg[sBg]);
                        if(nLenBg < 1.0) nLenBg = max(qBg.posSize.w * 1.75 * pxS, 1.0); // info缺失兜底
                        vec3 dqBg = qBg.posSize.xyz - pos;
                        float dBg = length(dqBg);
                        // ① 分离: 半径=平均体长×0.875 (同尺寸≈旧sepRad; 跨物种按体长比例)
                        // #1991(风主#9103): 全3D各向同性 — 生物网格交互完全由
                        // 网格数据驱动, 与视角无关, 禁止z分量特判。
                        float sepRBg = (bioMyLen + nLenBg) * 0.4375;
                        if(dBg < sepRBg && dBg > 1e-3){
                            bioSepF -= dqBg * ((1.0 - dBg / sepRBg) / max(dBg, 0.5));
                        }
                        // ② 同种邻居计数(头鱼选举连任门; #2011 boids凝聚/对齐
                        // 力已废 — 群游统一走isSchool默认路径)
                        // #1991: 距离门perR保留 — nAx.z扩到17后远z层同种会被计入
                        if(bioInfoSpecies(ninfBg[sBg]) == bioSpecies && dBg < perR){
                            bioNSame++;
                        }
                        // ③ 捕食者/猎物: #1929 槽位悬殊互判(邻居总槽位≥z倍自身
                        //    =捕食者威胁; 反向=合法猎物)
                        //    #1929R3主动捕食: threat记录邻居hunt位+追向程度
                        //    (eat三重判定数据源); prey收集改正前锥语义 —
                        //    计时触发=正前方近距(dot>0.55, 半径=max(2格,
                        //    自身体长) — 纯2格对大鱼(<嘴长)永不触发=永不hunt
                        //    实测根因), hunt期远场锁定=同锥5×自身体长
                        //    #1991: 互判改回连续体长比 — 槽位量化(len/格对角线
                        //    取整)在"鱼体≪格子"尺度(实测pxS=1: 小鱼17.5/大鱼
                        //    52.5px, 格对角线≈39px)把3×物种体长比压成1:1槽位
                        //    =悬殊门(≥1.5×)永不通过, 跨种三行为全灭; 且取整
                        //    阈值沿格对角线漂移(L≥54边缘鱼偶发翻转=prey不定
                        //    时触发)。bio_grid.glsl注释明言槽位比"与len连续比值
                        //    语义等价" — 量化只为阈值附近稳定, 3×物种比远离阈值,
                        //    连续比值恢复语义且任意尺度正确。
                        if(uBioGrid.y > 0.5
                           && bioInfoSpecies(ninfBg[sBg]) != bioSpecies){
                            int nTotBg = bioTotalOf(nLenBg);
                            if(nLenBg >= uBioGrid.z * bioMyLen){
                                if(dBg < bioThreatD){
                                    vec3 dirToMeBg = dqBg / max(dBg, 1e-3);
                                    bioThreatD = dBg;
                                    bioThreatDir = dirToMeBg;
                                    bioThreatLen = nLenBg;
                                    bioThreatSlots = nTotBg;
                                    bioEatD = nLenBg * uBioGrid.w;
                                    // 邻居info零成本读取: 大鱼是否hunt中 +
                                    // 其速度朝向自己的程度(<0=背离/横穿=非追击)
                                    bioThreatHunt = bioInfoHunt(ninfBg[sBg]);
                                    vec3 qVelBg = qBg.velLife.xyz;
                                    bioThreatChase = (length(qVelBg) > 1e-3)
                                                   ? dot(normalize(qVelBg), -dirToMeBg)
                                                   : 0.0;
                                }
                            } else if(bioMyLen >= uBioGrid.z * nLenBg){
                                vec3 dirToBg = dqBg / max(dBg, 1e-3);
                                float coneBg = dot(dirToBg, fwdMeBg);
                                // 近场触发半径: max(2格, 2.2×自身体长) — 小鱼≈2格贴
                                // 脸语义; 大鱼视觉捕食视野~2倍体长。#1991实测:
                                // 旧max(2格,1×len)锥内小鱼密度恒0(小鱼高速机动
                                // 极少驻留)→preyVis恒false→hunt永不触发→eaten
                                // 恒0; 1.8×len(94px@pxS1)实测遭遇窗口计时恒断在
                                // 0.88s<1s钦定阈值(锥占用间隙), 2.2×len(115px)
                                // 延长有效遭遇段>1s可桥接, 且恒>threatR(90px)
                                // 保住"警觉<突击圈"生态不变式。
                                float trigRBg = max(2.0 * bioCellDiag(), 2.2 * bioMyLen);
                                // 近场: 正前方锥(dot>0.55≈±57°) → 触发计时可见
                                if(coneBg > 0.55 && dBg < trigRBg && dBg < bioPreyD){
                                    bioPreyD = dBg;
                                    bioPreyDir = dirToBg;
                                }
                                // 远场: hunt期锁定同锥5×体长(追击目标视野保持)
                                if(coneBg > 0.55 && dBg < 5.0 * bioMyLen
                                   && dBg < bioPreyFarD){
                                    bioPreyFarD = dBg;
                                    bioPreyFarDir = dirToBg;
                                    bioPreyFarSpd = length(qBg.velLife.xyz);
                                }
                            }
                        }
                    }
                }
            }
            // #1929: 威胁激活→压制航路点seek(惊逃最高优先级) — 旧seek力与
            // 逃离力方向相反=「逃-回」循环, 小鱼净位移≈0被大鱼持续逼近
            // (15s轨迹实测距离增大22条vs减小21条=零净逃离)。
            if(bioThreatD < 1e8) seekFF *= 0.25;
        }

        // === #1929R3 捕食状态机 (风主14:13钦定语义) ===
        // "连续1秒正前方2个格子有猎物时, 计算一次5%概率触发, 无论是否触发,
        //  计时清零！(中断也清零)" — hunt期改远场锁定(5×体长前锥)保持追击,
        //  超时3s未捕获回计时态重新累计。
        // condT: 0=未计时(出生哨兵/被吃重生) | >0=前锥猎物连续起点time |
        //        <0=hunt触发时刻(-|condT|); uBioGrid.y=0时preyVis恒false→
        //        condT=time无害旁路(零回归)。
        {
            bool huntBg = condT < 0.0;
            bool preyVis = huntBg ? (bioPreyFarD < 1e8) : (bioPreyD < 1e8);
            if(preyVis){
                if(condT == 0.0){
                    condT = time;                       // 首次看到猎物: 开始计时
                } else if(huntBg){
                    // #1991(风主#9102钦定): 超时3s未捕获回计时态 — 捕食不落
                    // 地(小鱼逃离/大鱼驱离即设计闭环)是原始机制, 超时仅控制
                    // 单次追击时长, 严禁为"吃到"放宽。
                    if(time + condT > 3.0) condT = time; // hunt超时3s→重置回计时态
                } else if(time - condT >= 1.0){
                    // 连续满1秒: 掷一次骰(seed+time混合 — 纯seed骰子是常数,
                    // 每鱼要么恒触发要么永不触发, 违背"每次判定5%"独立语义)
                    float hH = fract(sin(seed * 173.7 + time * 91.7) * 43758.5453);
                    condT = (hH < 0.05) ? -time : time;  // 5%触发hunt; 未触发计时清零
                }
                // else: 继续累计(condT保持)
            } else {
                condT = time;                           // 中断清零(终止hunt, 重新累计)
            }
        }

        // 速度四档, 基准=当前群游速度(0.30×maxSpd). 每鱼±30%固定.
        float wobSp = mix(0.70, 1.30, fract(sin(seed * 78.233) * 43758.5453));
        float baseNow = maxSpdF * 0.30;
        float tierSp = 3.0;
        if(isSchool){
            // 群游鱼不进idle. 只有逃离升档.
            if(bioThreatD < 1e8) tierSp = 6.0;
        } else if(fishIdleK > 0.75) tierSp = 0.0;
        else if(bioThreatD < 1e8) tierSp = 6.0;
        else if(fishIdleK > 0.20) tierSp = 1.5;
        float paceSp = baseNow * tierSp * wobSp;
        // 群游速度=巡游档. 下限=它的30%, 任何情况不许再低.
        // ★#9279(风主钦定"头鱼速度固定在群游速度, 不得更快"): 群速统一
        // 去 wobSp 个体差 — 旧含 per-fish ±30% 使头鱼(或快成员)持续比
        // 群均值快=领跑越甩越远; 全群(头鱼/成员/落群判定/模带匹配)同
        // 速基准, wobSp 个体差只留给非群游场景(单鱼/事件期行为力)。
        float schoolPace = baseNow * 3.0;
        // ★#9280(风主): 入群即更新速度 — isSchool巡游档(tierSp=3.0)期望
        // 速度paceSp(seek velDes/模钳上限消费)也统一到schoolPace; 威胁
        // 6.0档保留(逃命加速)。
        if(isSchool && tierSp < 5.0)
            paceSp = schoolPace;
        float schoolFloor = schoolPace * 0.30;
        float diskWp = 0.0;
        if(fishModeF == 4){
            int emWp = int(p.extra.y);
            if(emWp >= 0 && emWp < uEmitterWindCount)
                diskWp = max(emitters[emWp].sizeDir.x, emitters[emWp].sizeDir.y);
        }
        // === #2033(风主#9267): 行为优先级 逃离 > 夺食 > 捕食 > 群游 ===
        // 威胁在场(bioThreatD有效, 躲避/逃离/驱离激活)时吸引语义让位 —
        // fishSteerW清零(仅orbit>1.5吸引分支; 鼠标驱离/点击散开不受影响,
        // 逃命方向不折中)。冷却期(逃离后10s不夺食, 下方extra2.x=time+10)
        // 的前置门在type6块首L2246(扫描前, 覆盖速度强化等早期消费者);
        // 本门覆盖扫描后全部消费者(航点决策/目标偏转/seek/模锁)。
        if(fishSteerW > 0.001 && fishSteerOrbit > 1.5 && bioThreatD < 1e8)
            fishSteerW = 0.0;
        // #2033: 夺食激活(优先级门后) — 方向变化唯一源=下方航点状态机
        bool attOn = (fishSteerW > 0.001 && fishSteerOrbit > 1.5
                      && fishModeF != 3);
        // #9226/#9231(风主): 航点决策=目标驱动(目标=航点, 到达后重决策) — 3~6s
        // 时间窗口/航向锁定(cruiseLock/cruiseYaw/extra2.w俯仰槽)全部删除;
        // 转向由seek朝航点自然产生, 无窗口换向跳变。
        // 事件(驱离/逃离/躲避/捕食) → 事件驱动的**新航点决策**
        // (最高速度挡位×固定2秒, 方向=远离鼠标/威胁)。
        // #2033(风主#9267钦定): 吸引不走事件航点/不走连续场偏转 — 夺食转向
        // 由四阶段航点状态机(attractWpCell)唯一承载: 旧连续场(穿掠-回转)的
        // 期望方向为**航向相对**(dT=鼠标+航向ĥ旋转偏转), 转向→航向旋转→目标
        // 跟随旋转=正反馈闭环, ×交互刚度10/C-start 32rad/s = 原地自旋根源
        // (俯视Δ=0全在可视平面最明显); 状态机航点全部世界锚定(鼠标投影点/
        // 前方快照/鼠标侧方切向点), 与鱼航向零耦合=无反馈回路。
        bool evtW = (fishSteerW > 0.001 && fishSteerOrbit < 1.5)
                    || (bioThreatD < 1e8);
        // ★#9273(风主): 事件航点时长=逃出影响域所需距离(驱离半径围圈根治)
        // — 旧固定2s(maxSpdF×2≈180~240px)常小于影响半径, 鱼逃到半径
        // 边缘即脱靶回归=在驱离半径处围圈。改: 航点距离=当前鱼位到
        // "影响域外+缓冲"的差额 — 鼠标驱离逃出influenceR+30%; 威胁逃出
        // 感知圈(max(3×体长,90pxS))+50%; 下限2s保底冲刺段(距离=maxSpdF
        // ×dur, bioStepWp内换算格数, 60格上限天然钳)。
        float evtDurW = 2.0;
        if(evtW){
            float needPx = 60.0 * pxS;
            if(bioThreatD < 1e8){
                // 威胁: 逃出感知圈2倍(出圈后航点仍保持远距, 不贴边徘徊)
                needPx += max(max(3.0 * bioMyLen, 90.0 * pxS) * 2.0
                              - min(bioThreatD, 1e6),
                              max(3.0 * bioMyLen, 90.0 * pxS));
            } else {
                // 鼠标驱离: influenceR与检测端同式(|attract|×imgW/2×0.165
                // ×uMouseRadiusScale), 鱼距=屏面视线垂距(#2018同式)。
                // #9276(风主): 逃出**2倍影响半径**且出圈后保持恒定远距
                // (旧1.3×随鱼移动动态收缩=出圈即停=贴圈边徘徊根因)
                float imgW_E = uBoundsMax.x - uBoundsMin.x;
                float inflR_E = abs(fishMouseAttract) * imgW_E * 0.5
                              * ((fishMouseAttract < 0.0) ? 0.165 : 1.0)
                              * uMouseRadiusScale.x;
                vec2 toM_E = vec2(uMouse.x - pos.x,
                                  uMouse.y - (pos.y * fishViewCe
                                              - pos.z * fishViewSe));
                needPx += max(inflR_E * 1.7,
                              inflR_E * 2.0 - length(toM_E));
            }
            evtDurW = max(needPx / max(maxSpdF, 1.0), 2.0);
        }
        vec3 dirWpW = vel;
        if(fishSteerW > 0.001 && fishSteerOrbit < 1.5){
            // #2032: 事件航点方向=3D背离向(#2018视补偿链fishSteerDir2/Z,
            // 与力级/目标偏转同源; 旧xy平面z=0=鼠标驱离航点恒不向纵深逃)
            vec3 away3W = vec3(fishSteerDir2, fishSteerDirZ);
            float aL3W = length(away3W);
            if(aL3W > 1e-3) dirWpW = away3W / aL3W;
        } else if(bioThreatD < 1e8){
            dirWpW = -normalize(bioThreatDir + vec3(1e-5));
        }
        // ★#9270(风主): 吸引(夺食)全过程群游鱼脱离群游 — 走单鱼路径:
        // 每鱼独立四阶段夺食航点状态机(冲鼠标→越过头→绕行→循环)+单鱼
        // arrive-seek速度节奏, 不跟头鱼/不占群档/无编队锚点; 吸引结束后
        // 自动恢复群游(头鱼槽不释放, 成员靠近头鱼即重新入群)。
        // ★#9272R2(风主#9276钦定): 逃离**不解散群** — evtW时保持群游结构
        // (头鱼领航带整群逃, 成员跟随头鱼航点); 头鱼事件航点足够远
        // (evtDurW=逃出影响域+缓冲, 见evtW定义处)。
        if(!isSchool || attOn){
            // #9226(风主): 航点决策 — 目标=航点本身(逐帧seek朝航点), 到达后
            // 重新决策; 无3~6s时间窗口、无航向锁定。转向由seek朝航点自然
            // 产生(航点=速度×3~6s距离的长航段, 换点即长程自然转向)。
            targetF = pos;
            if(uBioGrid.x > 0.5 && bioInGrid){
                bool haveWpS = p.extra3.x < -1.5;
                int ipS = haveWpS ? int(-p.extra3.x - 1.0 + 0.5) : 0;
                int cellS = ipS - (ipS / 262144) * 262144;
                bool cellWpS = haveWpS && cellS >= 0 && cellS < 262144;
                vec3 wpS = cellWpS ? bioCellCenter(cellS) : pos;
                // 到达判定: 距航点 < max(速度×0.6s, 30pxS) → 重新决策
                float reachRS = max(length(vel) * 0.6, 30.0 * pxS);
                if(attOn){
                    // ★#2033: 夺食四阶段航点状态机(冲鼠标→越过头→绕行→循环)
                    // — 目标/转向完全由航点决策承载, 零连续场直改方向
                    vec2 toMA = vec2(uMouse.x - pos.x,
                                     uMouse.y - (pos.y * fishViewCe
                                                 - pos.z * fishViewSe));
                    float phA = clamp(p.extra3.y, 0.0, 3.0);
                    float t0A = (p.extra2.w > 0.0 && p.extra2.w <= time + 1.0)
                              ? p.extra2.w : 0.0;
                    float phN, t0N;
                    int cellA = attractWpCell(pos, vel, wpS, cellWpS, toMA,
                                              fishViewCe, fishViewSe, fishO3,
                                              seed, time, reachRS, phA, t0A,
                                              phN, t0N);
                    p.extra3.y = phN; p.extra2.w = t0N;
                    if(cellA >= 0){
                        p.extra3.x = -(float(cellA) + 1.0);
                        wpS = bioCellCenter(cellA);
                        cellWpS = true;
                    }
                } else {
                    if(p.extra3.y > 0.5) p.extra3.y = 0.0;   // 失活清态
                    if(!cellWpS || length(wpS - pos) < reachRS || evtW){
                        ivec3 ccS = ivec3(int(myCellBg & 63u),
                                          int((myCellBg >> 6u) & 63u),
                                          int((myCellBg >> 12u) & 63u));
                        float saltS = fract(sin((float(idx + 1u) * 17.13
                                                 + time * 1.7321) * 43758.5453))
                                      * 977.0 + seed * 78.233;
                        int pickS = bioStepWp(ccS, dirWpW, saltS, pos, boundsCnF, boundsExtF,
                                              diskWp, evtW ? maxSpdF : 0.0, evtW ? evtDurW : 0.0);
                        // #2032: 事件航点z=方向步进承载(朝鼠标/背离深度不被随机
                        // 稀释); 常规航点z=习性全域抽取
                        if(!evtW)
                            pickS = wpZhabit(pickS, altF, uBioGridMin, uBioGridMax, saltS);
                        // ★#9275: 常规航点避驱离圈(航点引群回圈边对冲根治)
                        pickS = wpAvoidMouse(pickS, fishMouseAttract,
                                             fishViewCe, fishViewSe, pxS);
                        p.extra3.x = -(float(pickS) + 1.0);
                        cellS = pickS;
                        cellWpS = true;
                        wpS = bioCellCenter(pickS);
                    }
                }
                if(cellWpS)
                    targetF = wpS;   // 目标=航点 → seek朝航点自然转向
            }
        } else {
            // === 群 #1749R2同构: 恒速行进锚点 + 锚速解析导数 + 编队槽位 ===
            // #9270: 清夺食相位残留(吸引期成员各自跑状态机会写extra3.y;
            // 恢复群游时归零, 下轮吸引从①重新起步)
            if(p.extra3.y > 0.5) p.extra3.y = 0.0;
            // 群体整体恒速行进不原地停留 — 锚点椭圆恒速(|v|无零点无折返),
            // 成员速度匹配锚速(移动编队控制, 见seek块)
            // #1776(风主#8343): vfxD编队紧凑度已删除 — 群游间距类型物理标定,
            // CPU强制windEnv.w=1.0, packMul恒1.0 (旧0.4~1.8滑条消费移除)
            float packMulF = 1.0;
            // 行进锚点: #1778R6(风主#8346-3"排成一条横线"根治) — 旧xz平面主椭圆
            // (y仅0.30·viewCos微波)→屏幕上锚点=水平线段往返+编队沿x拉长=横线。
            // 改xy双频Lissajous游走(x主频+黄金比0.618非公度副频y, 路径永不重复,
            // 每群按flockSeed异相) + z独立慢波(深度穿越近大远小保留);
            // ω自适应=锚速峰值≈0.55×巡航 ≤ 成员cap(1.12×) → 永不掉队。
            // #1955 v11: mask激活且域心在岸上(如mode0发射盒心在水面外)时,
            // Lissajous中心从域心钳到最近水点 — v17改**最近水点场查询**(CPU
            // BFS预计算, 一次texelFetch精确取深水点; 旧8向径向步进曾增到
            // 28步硬编码1456px, 窄水带45°射线整体漏检+图尺寸/缩放即失效,
            // 风主#8983/#8984)。钳制结果逐帧恒定(场静态)=锚点域零跳变,
            // 并把椭圆xy半径对折(域被拉向水域后收缩游走范围, 减少越岸概率)。
            vec2 ancC11 = boundsCnF.xy;
            float rShr11 = 1.0;
            if(inWaterF && waterAt3(ancC11) < 0.5 && waterFieldOk()){
                ancC11 = waterFieldAt(ancC11, true);   // 深水点(无深水域=任意水点)
                rShr11 = 0.5;
            }
            float RxF = max(boundsExtF.x * 0.55 * rShr11, 40.0*pxS);
            float RyF = max(boundsExtF.y * 0.55 * rShr11, 40.0*pxS);
            float RzF = max(boundsExtF.z * 0.60, 40.0*pxS);
            // 群的目标点. 方向=朝这个点, 由后面的 seek 去游. 侧视目标几乎在同一水深层.
            if(schoolShow){
                anchorF = boundsCnF;
                anchorVelF = vec3(0.0);
            } else {
                // 头鱼: 同种且本届. 死了换. 活着也按物种固定的 3~10 秒换一条.
                // 每物种独立槽[88+slot]: 多种类同时各有头鱼, 互不干扰.
                float termLen = mix(3.0, 10.0, fract(sin(float(bioSpecies) * 12.9898) * 43758.5453));
                uint termNow = uint(floor(time / termLen)) & 2047u;
                int shSlot = (bioSpecies <= 9)
                           ? int(bioSpecies)
                           : (bioSpecies >= 256 && bioSpecies <= 291
                              ? int(bioSpecies - 246) : -1);
                bool headOk = false;
                bool amHead = false;
                uint hid = 0u;
                uint curH = 0u;   // #9269: 提升到块外(成员到达航点夺槽CAS消费; shSlot<0恒0不可达)
                if(shSlot >= 0){
                curH = schoolHeads[shSlot];
                hid = curH & 0x1FFFFFu;
                uint termBits = curH >> 21;
                bool slotAlive = false;
                bool speciesOk = false;
                if(hid > 0u && hid <= uint(uMaxParticlesPhys)){
                    Particle hq = particles[hid - 1u];
                    if(hq.velLife.w > 0.0){
                        slotAlive = true;
                        uint tpQ = uint(hq.typeColor.x + 0.5);
                        bool aliasQ = (uBehaviorAlias[min(tpQ, 63u)] != tpQ);
                        uint spQ = aliasQ ? (256u + uint(clamp(hq.angVel.z, 0.0, 255.0)))
                                         : uint(clamp(int(hq.angVel.z + 0.5), 0, 9));
                        speciesOk = (spQ == bioSpecies);
                        if(speciesOk && termBits == termNow){
                            headOk = true;
                            schoolHeadPos = hq.posSize.xyz;
                            schoolHeadVel = hq.velLife.xyz;
                            schoolHaveHead = true;
                        }
                    }
                }
                bool expired = slotAlive && speciesOk && (termBits != termNow);
                bool stale = slotAlive && !speciesOk;   // 槽被异种占据: 无条件夺回
                if(!headOk && (!slotAlive || expired || stale)){
                    // 有同伴时旧头鱼不连任. 只剩自己才续任.
                    // #9274: 解散冷却期内禁止选举(3秒不组群); 到期槽仍空
                    // → 本门放行, 自然重建头鱼.
                    bool disbandCool = (schoolDisband > 0u)
                                       && (uint(time) < schoolDisband);
                    bool outgoing = (hid == idx + 1u);
                    if(!disbandCool && (!outgoing || bioNSame < 1)){
                        uint mine = (termNow << 21) | (idx + 1u);
                        atomicCompSwap(schoolHeads[shSlot], curH, mine);
                    }
                    curH = schoolHeads[shSlot];
                    hid = curH & 0x1FFFFFu;
                    if(hid > 0u && hid <= uint(uMaxParticlesPhys)){
                        if(hid == idx + 1u){
                            headOk = true;
                            schoolHeadPos = pos;
                            schoolHeadVel = vel;
                            schoolHaveHead = true;
                        } else {
                            Particle hq2 = particles[hid - 1u];
                            if(hq2.velLife.w > 0.0){
                                uint tpQ = uint(hq2.typeColor.x + 0.5);
                                bool aliasQ = (uBehaviorAlias[min(tpQ, 63u)] != tpQ);
                                uint spQ = aliasQ ? (256u + uint(clamp(hq2.angVel.z, 0.0, 255.0)))
                                                 : uint(clamp(int(hq2.angVel.z + 0.5), 0, 9));
                                if(spQ == bioSpecies){
                                    headOk = true;
                                    schoolHeadPos = hq2.posSize.xyz;
                                    schoolHeadVel = hq2.velLife.xyz;
                                    schoolHaveHead = true;
                                }
                            }
                        }
                    }
                }
                // ★#9274(风主): 头鱼速度低于脱群阈值(schoolFloor) → 解散鱼群
                // — 清头鱼槽(全员当帧转无头鱼分支: 自选航点+群游速度巡游)
                // +3秒组群冷却(schoolDisband=截止秒, 冷却期内选举禁止).
                // 全员同读槽头鱼速度→一致检测; CAS清槽多鱼并发仅首者胜
                // (余no-op无害). 头鱼受阻减速(满格/岸线)即失领航能力,
                // 解散各自疏散后3秒再重组.
                if(headOk && length(schoolHeadVel) < schoolFloor){
                    atomicMax(schoolDisband, uint(time + 3.0));
                    atomicCompSwap(schoolHeads[shSlot], curH, 0u);
                    headOk = false;
                    schoolHaveHead = false;
                }
                // #9275: 镜像到块级(迁移块头鱼受阻解散CAS消费)
                disbandSlot = shSlot;
                disbandCurH = curH;
                } // shSlot >= 0
                amHead = headOk && (hid == idx + 1u);
                if(amHead) schoolAmHead = true;
                // ★#9277(风主): 头鱼航点统一读取 — 任何原因脱群的鱼(落群/
                // 未入群)目标=头鱼航点而非头鱼当前位置(追移动靶永远追
                // 不上; 航点=群去向汇合点)。逃离/夺食/解散期除外:
                // attOn单鱼路径/evtW回归追头鱼位置(追赶群体语义)/
                // 解散冷却槽空headOk=false自然旁路。
                if(headOk && !amHead && !evtW && hid > 0u
                   && hid <= uint(uMaxParticlesPhys)){
                    Particle hqW = particles[hid - 1u];
                    if(hqW.extra3.x < -1.5){
                        int ipW = int(-hqW.extra3.x - 1.0 + 0.5);
                        int cellW = ipW - (ipW / 262144) * 262144;
                        if(cellW >= 0 && cellW < 262144)
                            schoolHeadWp = bioCellCenter(cellW);
                    }
                }
                // 邻格同种已入群: 入群判定(仅计数; #9269成员航点统一=头鱼
                // 航点, 旧临近鱼航点/航点拷贝收集已废).
                int nJ = 0;
                if(bioInGrid && !amHead){
                    ivec3 ccJ = ivec3(int(myCellBg & 63u),
                                      int((myCellBg >> 6u) & 63u),
                                      int((myCellBg >> 12u) & 63u));
                    for(int dzJ = -1; dzJ <= 1; dzJ++)
                    for(int dyJ = -1; dyJ <= 1; dyJ++)
                    for(int dxJ = -1; dxJ <= 1; dxJ++){
                        ivec3 ncJ = ccJ + ivec3(dxJ, dyJ, dzJ);
                        if(any(lessThan(ncJ, ivec3(0)))
                           || any(greaterThanEqual(ncJ, ivec3(BIO_DIM))))
                            continue;
                        uint ciJ = uint(ncJ.x) + 64u * (uint(ncJ.y) + 64u * uint(ncJ.z));
                        uvec4 idsJ = bioCells[ciJ].ids;
                        uvec4 infJ = bioCells[ciJ].info;
                        for(int sJ = 0; sJ < 4; sJ++){
                            uint idJ = idsJ[sJ];
                            if(idJ == 0u || idJ == idx + 1u) continue;
                            if(bioInfoSpecies(infJ[sJ]) != bioSpecies) continue;
                            bool jBit = bioInfoJoined(infJ[sJ]) || (headOk && idJ == hid);
                            if(!jBit) continue;
                            Particle qJ = particles[idJ - 1u];
                            if(qJ.velLife.w <= 0.0) continue;
                            nJ++;
                        }
                    }
                }
                vec3 goalP = pos;
                bool haveGoal = false;
                if(amHead){
                    // #9226/#9231(风主): 头鱼航点决策 — 目标=航点, 到达后重新
                    // 决策; 事件(驱离/逃离) → 事件航点(最高速度挡位×2秒)
                    // #2033: 吸引=四阶段航点状态机(同单鱼, 方向唯一源=航点)
                    schoolJoin = true;
                    bool mouseEvtH = (fishSteerW > 0.001 && fishSteerOrbit < 1.5);
                    bool fleeEvtH = (bioThreatD < 1e8);
                    bool evtH = mouseEvtH || fleeEvtH;
                    vec3 dirWpH = vel;
                    if(mouseEvtH){
                        // #2032: 事件航点方向=3D背离向(同单鱼dirWpW, #2018
                        // 视补偿链fishSteerDir2/Z; 旧xy平面z=0同款纵深盲区)
                        vec3 away3H = vec3(fishSteerDir2, fishSteerDirZ);
                        float aL3H = length(away3H);
                        if(aL3H > 1e-3) dirWpH = away3H / aL3H;
                    } else if(fleeEvtH){
                        dirWpH = -normalize(bioThreatDir + vec3(1e-5));
                    }
                    bool haveWp = p.extra3.x < -1.5;
                    int ipH = haveWp ? int(-p.extra3.x - 1.0 + 0.5) : 0;
                    int cellH = ipH - (ipH / 262144) * 262144;
                    vec3 headWp = pos;
                    bool cellWp = haveWp && cellH >= 0 && cellH < 262144;
                    if(cellWp)
                        headWp = bioCellCenter(cellH);
                    float reachRH = max(length(vel) * 0.6, 30.0 * pxS);
                    if(attOn){
                        // ★#2033: 夺食四阶段航点状态机(头鱼决策, 成员跟随)
                        vec2 toMH = vec2(uMouse.x - pos.x,
                                         uMouse.y - (pos.y * fishViewCe
                                                     - pos.z * fishViewSe));
                        float phH = clamp(p.extra3.y, 0.0, 3.0);
                        float t0H = (p.extra2.w > 0.0 && p.extra2.w <= time + 1.0)
                                  ? p.extra2.w : 0.0;
                        float phN, t0N;
                        int cellAh = attractWpCell(pos, vel, headWp, cellWp, toMH,
                                                   fishViewCe, fishViewSe, fishO3,
                                                   seed, time, reachRH, phH, t0H,
                                                   phN, t0N);
                        p.extra3.y = phN; p.extra2.w = t0N;
                        if(cellAh >= 0){
                            p.extra3.x = -(float(cellAh) + 1.0);
                            headWp = bioCellCenter(cellAh);
                            cellWp = true;
                        }
                    } else {
                        if(p.extra3.y > 0.5) p.extra3.y = 0.0;   // 失活清态
                        if(!cellWp || length(headWp - pos) < reachRH || evtH){
                            if(bioInGrid){
                                ivec3 ccH = ivec3(int(myCellBg & 63u),
                                                  int((myCellBg >> 6u) & 63u),
                                                  int((myCellBg >> 12u) & 63u));
                                float saltH = fract(sin((float(idx + 1u) * 17.13
                                                         + time * 1.7321) * 43758.5453))
                                              * 977.0 + seed * 78.233;
                                // 头鱼步进方向=自身3D速度(常规)/事件方向(逃向)
                                int bestCell = bioStepWp(ccH, dirWpH, saltH, pos, boundsCnF, boundsExtF,
                                                         diskWp, evtH ? maxSpdF : 0.0, evtH ? evtDurW : 0.0);
                                // #2032: 事件航点z=方向步进承载; 常规航点z=习性全域抽取
                                if(!evtH)
                                    bestCell = wpZhabit(bestCell, altF, uBioGridMin, uBioGridMax, saltH);
                                // ★#9269(风主): 航点6邻格有同类 → 向前延伸重决策
                                bestCell = wpAvoidSameSpecies(bestCell, ccH, dirWpH, saltH,
                                                              evtH ? maxSpdF : 0.0, evtH ? evtDurW : 0.0,
                                                              bioSpecies, idx + 1u, pos, boundsCnF,
                                                              boundsExtF, diskWp, altF);
                                // ★#9275: 常规航点避驱离圈(避让同类延伸后兜底)
                                if(!evtH)
                                    bestCell = wpAvoidMouse(bestCell, fishMouseAttract,
                                                            fishViewCe, fishViewSe, pxS);
                                cellH = bestCell;
                                p.extra3.x = -(float(bestCell) + 1.0);
                                headWp = bioCellCenter(bestCell);
                                cellWp = true;
                            }
                        }
                    }
                    if(cellWp){
                        goalP = headWp;
                        haveGoal = true;
                    }
                } else if(headOk && length(vel) < schoolFloor){
                    // 低于群游下限=落群: 不跟邻居, 加速追赶群去向。
                    // #9277(风主): 目标=头鱼航点(旧=头鱼当前位置, 追移动
                    // 靶永远追不上; 航点=汇合点)。
                    // #9278(风主): 自己被驱离 → 背离远点(驱离必须对
                    // 所有鱼生效, 头鱼位置可能在圈边=无效)。
                    schoolJoin = false;
                    schoolToHead = true;
                    goalP = (dot(schoolHeadWp, schoolHeadWp) > 1.0)
                          ? schoolHeadWp : schoolHeadPos;
                    if(fishSteerW > 0.001 && fishSteerOrbit < 1.5)
                        goalP = pos + dirWpW * max(maxSpdF * evtDurW, 200.0);
                    haveGoal = true;
                } else if(headOk && nJ > 0){
                    // 入群: 目标=头鱼航点(逐帧跟随, seek自然转向; 无航向锁定)
                    // #9269(风主): 已入群成员跟随航点统一=头鱼航点 — 旧"头鱼
                    // 航点无效时 fallback 临近鱼航点(folWp)"废除(临近鱼航点
                    // =群内目标分裂源); 头鱼暂无有效航点(瞬态)追头鱼当前位置。
                    schoolJoin = true;
                    Particle hqF = particles[hid - 1u];
                    bool gotH = false;
                    if(hqF.extra3.x < -1.5){
                        int ipF = int(-hqF.extra3.x - 1.0 + 0.5);
                        int cellF = ipF - (ipF / 262144) * 262144;
                        if(cellF >= 0 && cellF < 262144){
                            vec3 wpH = bioCellCenter(cellF);
                            if(bioWpInside(wpH, boundsCnF, boundsExtF, diskWp)
                               && !(uWaterMaskActive > 0.5 && waterAt3(wpH.xy) < 0.5)){
                                // ★#9269(风主): 到达头鱼航点 → 夺槽切换为头鱼
                                // + 立即重新决策航点(轮流领航; CAS失败=他人
                                // 先到, 本帧继续跟随)
                                float reachRJ = max(length(vel) * 0.6, 30.0 * pxS);
                                bool takeOver = false;
                                if(length(wpH - pos) < reachRJ && bioInGrid){
                                    uint mineJ = (termNow << 21) | (idx + 1u);
                                    if(atomicCompSwap(schoolHeads[shSlot], curH, mineJ) == curH){
                                        // 新头鱼航点决策: 常规沿自身速度/事件沿
                                        // 逃向(同头鱼链, 含6邻格同类避让延伸)
                                        ivec3 ccJ2 = ivec3(int(myCellBg & 63u),
                                                           int((myCellBg >> 6u) & 63u),
                                                           int((myCellBg >> 12u) & 63u));
                                        float saltJ2 = fract(sin((float(idx + 1u) * 17.13
                                                                  + time * 1.7321) * 43758.5453))
                                                     * 977.0 + seed * 78.233;
                                        int pickJ2 = bioStepWp(ccJ2, dirWpW, saltJ2, pos, boundsCnF,
                                                               boundsExtF, diskWp,
                                                               evtW ? maxSpdF : 0.0, evtW ? evtDurW : 0.0);
                                        if(!evtW)
                                            pickJ2 = wpZhabit(pickJ2, altF, uBioGridMin, uBioGridMax, saltJ2);
                                        pickJ2 = wpAvoidSameSpecies(pickJ2, ccJ2, dirWpW, saltJ2,
                                                                    evtW ? maxSpdF : 0.0, evtW ? evtDurW : 0.0,
                                                                    bioSpecies, idx + 1u, pos, boundsCnF,
                                                                    boundsExtF, diskWp, altF);
                                        // ★#9275: 常规航点避驱离圈
                                        if(!evtW)
                                            pickJ2 = wpAvoidMouse(pickJ2, fishMouseAttract,
                                                                  fishViewCe, fishViewSe, pxS);
                                        p.extra3.x = -(float(pickJ2) + 1.0);
                                        goalP = bioCellCenter(pickJ2);
                                        haveGoal = true;
                                        gotH = true;
                                        takeOver = true;
                                        // 本帧即头鱼状态(下方paceSp锁巡游档/
                                        // 模锁消费schoolAmHead)
                                        amHead = true;
                                        schoolAmHead = true;
                                    }
                                }
                                if(!takeOver){
                                    // ★#9278(风主): 成员自己被驱离(圈内
                                    // fishSteerW>0) → 目标=自己的背离远点
                                    // (evtDurW同款2R距离) — 头鱼在圈外时
                                    // evtH=false其航点不在逃逸向, 傻跟=
                                    // 驱离对成员无效; 各自背离向≈同向
                                    // (背离同一鼠标)=群方向一致不散。
                                    if(fishSteerW > 0.001 && fishSteerOrbit < 1.5){
                                        float needPx8 = max(maxSpdF * evtDurW, 200.0);
                                        goalP = pos + dirWpW * needPx8;
                                    } else {
                                        goalP = wpH;
                                    }
                                    p.extra3.x = hqF.extra3.x;
                                    haveGoal = true;
                                    gotH = true;
                                }
                            }
                        }
                    }
                    if(!gotH){
                        // 头鱼暂无有效航点: 追头鱼当前位置(航点源统一=头鱼)
                        goalP = schoolHeadPos;
                        haveGoal = true;
                    }
                } else if(headOk){
                    // 未入群: 目标=头鱼航点(每帧更新)。
                    // #9277(风主): 旧=头鱼当前位置(追移动靶)。
                    // #9278(风主): 自己被驱离 → 背离远点。
                    schoolJoin = false;
                    schoolToHead = true;
                    goalP = (dot(schoolHeadWp, schoolHeadWp) > 1.0)
                          ? schoolHeadWp : schoolHeadPos;
                    if(fishSteerW > 0.001 && fishSteerOrbit < 1.5)
                        goalP = pos + dirWpW * max(maxSpdF * evtDurW, 200.0);
                    haveGoal = true;
                } else if(uBioGrid.x > 0.5 && bioInGrid){
                    // 本物种暂无头鱼(换届竞争帧): 自选航点巡游, 不站桩.
                    bool haveWpL = p.extra3.x < -1.5;
                    int ipL = haveWpL ? int(-p.extra3.x - 1.0 + 0.5) : 0;
                    int cellL = ipL - (ipL / 262144) * 262144;
                    bool cellWpL = haveWpL && cellL >= 0 && cellL < 262144;
                    vec3 wpL = cellWpL ? bioCellCenter(cellL) : pos;
                    float reachRL = max(length(vel) * 0.6, 30.0 * pxS);
                    if(!cellWpL || length(wpL - pos) < reachRL || evtW){
                        ivec3 ccL = ivec3(int(myCellBg & 63u),
                                          int((myCellBg >> 6u) & 63u),
                                          int((myCellBg >> 12u) & 63u));
                        float saltL = fract(sin((float(idx + 1u) * 17.13
                                                 + time * 1.7321) * 43758.5453))
                                      * 977.0 + seed * 78.233;
                        int pickL = bioStepWp(ccL, dirWpW, saltL, pos, boundsCnF, boundsExtF,
                                              diskWp, evtW ? maxSpdF : 0.0, evtW ? evtDurW : 0.0);
                        // #2032: 事件航点z=方向步进承载; 常规航点z=习性全域抽取
                        if(!evtW)
                            pickL = wpZhabit(pickL, altF, uBioGridMin, uBioGridMax, saltL);
                        // ★#9275: 常规航点避驱离圈(无头鱼自巡游同避)
                        pickL = wpAvoidMouse(pickL, fishMouseAttract,
                                             fishViewCe, fishViewSe, pxS);
                        p.extra3.x = -(float(pickL) + 1.0);
                        cellL = pickL;
                        cellWpL = true;
                        wpL = bioCellCenter(pickL);
                    }
                    if(cellWpL){
                        goalP = wpL;
                        haveGoal = true;
                    }
                }
                if(schoolToHead && haveGoal){
                    vec3 toG = goalP - pos;
                    float dG = length(toG);
                    float spdG = schoolPace * 1.5;
                    vec3 dirS = (dG > 1.0) ? (toG / dG) : vel;
                    float dlS = length(dirS);
                    anchorVelF = (dlS > 0.5) ? (dirS / dlS) * spdG : vec3(0.0);
                    anchorF = goalP;
                } else if(haveGoal){
                    // #9226: 目标=航点(逐帧seek朝航点自然转向; 无航向锁定)
                    vec3 toG = goalP - pos;
                    float dG = length(toG);
                    vec3 dirS = (dG > 1.0) ? (toG / dG) : vel;
                    float dlS = length(dirS);
                    anchorVelF = (dlS > 0.5) ? (dirS / dlS) * schoolPace : vec3(0.0);
                    anchorF = goalP;
                } else {
                    anchorVelF = vec3(0.0);
                    anchorF = pos;
                }
                if(schoolToHead)
                    paceSp = max(paceSp, schoolPace * 1.5);
                // 头鱼: 已入群, 不落群, 速度锁在巡游档.
                // #9279: schoolPace已统一(去wobSp)=头鱼恒群速, 不再领跑脱群
                if(amHead){
                    schoolJoin = true;
                    schoolToHead = false;
                    paceSp = schoolPace;
                }
            }

            // === #1790R4(风主#8400/#8402): 群锚点鼠标统一导向(行为目标级) ===
            // 锚点=群的家基地: 旧版锚点无视鼠标 — 驱散时槽位弹簧把躲开的
            // 成员拉回原锚点=整群缩团对抗驱散; 吸引时锚点仍在发射区游走
            // =偏离鼠标漂移团。改锚点纯函数偏移(全体成员同值=编队一致,
            // 无状态无速度/位置硬改; 下游黄金收缩仍把锚点钳在水内):
            //   吸引: 锚点向鼠标60%滑移(鼠标进入1.6R范围线性渐入)
            //         → 群团以鼠标位置为中心;
            //   驱散: 锚点被推离至1.5R外(线性连续) → 整群让位被驱离。
            // R=|发射器attract|×图宽/2(与per-fish影响半径同式, 负值×0.165同缩#9276,
            // #1867: ×uMouseRadiusScale.x与per-fish影响半径同步缩放)。
            if(isSchool && !schoolShow && abs(fishMouseAttract) > 0.001){
                float RAnc = abs(fishMouseAttract)
                           * (uBoundsMax.x - uBoundsMin.x) * 0.5
                           * ((fishMouseAttract < 0.0) ? 0.165 : 1.0)
                           * uMouseRadiusScale.x;
                vec2 anchP6 = anchorF.xy;
                // #2018(风主#9142): 锚点视补偿 — aDv.y=光标屏y−锚点视投影y
                // (锚点自身y/z经Rx(Δ); 旧fishMouseCpS.y为per-particle补偿值,
                // 混入本粒子z=锚点域错位)。Δ=0时≡旧fishMouseCpS-anchP6零回归。
                vec2 aDv = vec2(fishMouseCpS.x - anchP6.x,
                                uMouse.y - (anchP6.y * fishViewCe
                                            - anchorF.z * fishViewSe));
                float aD = length(aDv);
                if(aD > 1.0){
                    if(fishMouseAttract > 0.0){
                        float pullA = clamp(1.0 - aD / max(RAnc * 1.6, 1.0),
                                            0.0, 1.0);
                        anchorF += vec3(aDv, 0.0) * (0.6 * pullA);
                    } else {
                        float pushA = max(0.0, RAnc * 1.5 - aD);
                        anchorF -= vec3(aDv, 0.0) / aD * pushA;
                    }
                }
            }

            // 编队槽位: seed派生稳定成员编号 (0..31)
            memberFF = fract(sin(seed * 0.7193) * 43758.5453);
            memberN = int(memberFF * 31.0);
            // 体型系数 (鱼mesh全长 = size×spScale×1.75, 编队间距按体型)
            // #1784新表: 群槽=成员物种dup(5小鱼/6大鱼/7锦鲤/8鲑鱼/9洄游鲑)
            float spScaleF;
            {
                float spSF[10] = float[10](1.00,3.00,5.00,5.00,4.00,1.00,3.00,5.00,4.00,4.00);
                spScaleF = spSF[fsv];
            }
            spacing = max(26.0 * pxS, size * 0.5) * packMulF;

            // === #1800(风主#8413-4): 群锚点岸界让行 — 鱼群(非逆风侧洄游模式)
            // 被水岸阻挡时整体转向(行为驱动: 只改锚点目标, 不硬改成员位置/速度) ===
            // 根因: 锚点是无状态Lissajous游走, 游上陆地后各成员目标被黄金收缩
            // 拉向"各自位置方向的首个水点"=全贴在岸线上 → 全群在mask边界排成
            // 一条线。修: 锚点接近/越过岸线(mask值<0.85)时, 沿mask梯度(指向
            // 水内法向)连续偏移锚点 — 锚点沿解析路径滑过岸段期间有效锚位贴水
            // 内侧滑行, 成员seek偏移后锚点=全群整体转向绕岸; 梯度退化(深陆)
            // 时8向探测最近水向; 偏移量钳在活动域内(不把锚点推出鱼域); 锚速
            // 顺带衰减(×(1-0.6·margin))抑制"冲向岸"的解析速度偏置。
            // 平滑性: margin=smoothstep(0.85,0.55,w)在blur mask上是连续场,
            // 偏移随锚点移动连续变化=无逐帧跳变(转向弧线自然)。
            // #1955 v6: 判定从锚点自身mask值→锚点±群半径4向最小值 — 旧版只
            // 保证锚点贴缘(0.85带), 槽位圈(60条约4.4×spacing≈176px)半侧伸出
            // 水界→外围成员seek岸上槽位出界→目标收缩贴边排竖线(实测11/60钉
            // x≈-1195缘线)。Rg=5×spacing≥群散布半径, 4向最小值<0.85=任一侧
            // 岸线进入群圈=提前让行, 为槽位圈留出水内余量; 梯度方向仍用锚点
            // 自身梯度(水内法向)。
            if(inWaterF && !schoolShow && waterAt3(anchorF.xy) < 0.5){
                float RgA4 = spacing * 5.0;
                float wA4 = min(min(waterAt3(anchorF.xy + vec2(RgA4, 0.0)),
                                    waterAt3(anchorF.xy - vec2(RgA4, 0.0))),
                                min(waterAt3(anchorF.xy + vec2(0.0, RgA4)),
                                    waterAt3(anchorF.xy - vec2(0.0, RgA4))));
                float mgn4 = smoothstep(0.85, 0.55, wA4);   // 0=深水, →1=近岸/上岸
                if(mgn4 > 0.001){
                    float dS4 = max(size * 0.875 * spScaleF, 24.0 * pxS);
                    vec2 g4 = vec2(
                        waterAt3(anchorF.xy + vec2( dS4, 0.0))
                      - waterAt3(anchorF.xy + vec2(-dS4, 0.0)),
                        waterAt3(anchorF.xy + vec2(0.0,  dS4))
                      - waterAt3(anchorF.xy + vec2(0.0, -dS4)));
                    vec2 n4 = vec2(0.0);
                    if(dot(g4, g4) > 1e-6){
                        n4 = normalize(g4);                  // 指向水深增大=离岸向
                    } else {
                        // 梯度退化(深陆全0/开阔水域全1不进本分支): 指向最近
                        // 水点(#1955 v17 场查询替代8向径向步进 — 窄水带45°
                        // 射线漏检+52px步长硬编码已根除); 无水场=不偏移
                        // (下游域心收缩+回水兜底)
                        if(waterFieldOk())
                            n4 = normalize(waterFieldAt(anchorF.xy, false)
                                           - anchorF.xy + vec2(1e-4));
                    }
                    if(dot(n4, n4) > 1e-6){
                        // #1955 v10/v11(软边趋势): 偏移=沿离岸向**连续投影**到
                        // 0.85等值线内侧 — 步进24px(≈mask软边半宽: blur软边=
                        // 7/256图宽, RT2560≈70px全宽/35px半宽)×8步=192px近岸带;
                        // 等值点随锚点连续变化=零跳变。步进全<0.85(岸深>192px)
                        // =取最大偏移, 域心级错位由上方v11域心水内化根除, 深陆
                        // 残余由回水块兜底(罕见)。
                        float wRef4 = 0.85;
                        float stp4 = 24.0;
                        float wPr4 = wA4;
                        bool prOk4 = false;
                        for(int kP4 = 1; kP4 <= 8; kP4++){
                            vec2 pT4 = anchorF.xy + n4 * (stp4 * float(kP4));
                            float wT4 = waterAt3(pT4);
                            if(wT4 >= wRef4){
                                float tI4 = (wRef4 - wPr4) / max(wT4 - wPr4, 1e-4);
                                float dI4 = stp4 * (float(kP4 - 1) + clamp(tI4, 0.0, 1.0));
                                anchorF.xy += n4 * dI4;
                                prOk4 = true;
                                break;
                            }
                            wPr4 = wT4;
                        }
                        if(!prOk4) anchorF.xy += n4 * (stp4 * 8.0);
                        // 偏移钳在活动域内 (mode4=位置圆盘内接方, mode1/2=发射盒)
                        anchorF.xy = clamp(anchorF.xy,
                                           boundsCnF.xy - boundsExtF.xy * 0.98,
                                           boundsCnF.xy + boundsExtF.xy * 0.98);
                        anchorVelF.xy *= 1.0 - 0.6 * mgn4;
                    }
                }
                // === #1802(风主#8416"排成V字"根治第二链): 锚点域心黄金收缩 ===
                // 让行push有限(200pxS/6×spacing), 锚点Lissajous游走域(Rx=0.55×
                // boundsExt)常大于水域时让行后仍在岸上(waterAt3<0.5) → 下游
                // 目标黄金收缩逐鱼把成员压在岸线=全群贴岸排成岸线形状(V形湾
                // →V字队形, 模拟实证755×2px)。修: 域心→锚点方向黄金收缩
                // (0.75^k×8步)到水内=锚点恒贴岸内侧游走(沿岸巡游生态), 群槽位
                // 以水内锚点为基散布。全败(域心也深陆/路径无水)保持让行位置
                // (下游目标收缩兜底)。参考点=域心(非旧逐鱼pos版—见下方死代码
                // 删除注记), 全员一致=编队整体绕岸不打架。
                if(waterAt3(anchorF.xy) < 0.5){
                    vec2 toA8 = anchorF.xy - boundsCnF.xy;
                    bool okA8 = false;
                    // #1955 v8: 收缩取路径上水值最大点(非首个≥0.5点) — 首个
                    // 0.5点=水面边界, 锚点恒贴边→群槽位圈半侧出界=成员全方位
                    // 贴边徘徊(RT2560实测82~90%不收敛)。最大值点=路径最深处,
                    // 锚点沉入水内为槽位圈(Rg=5×spacing)留出余量。
                    float bWA8 = -1.0; vec2 bestA8 = anchorF.xy;
                    for(int kA8 = 0; kA8 < 8; kA8++){
                        float tA8 = pow(0.75, float(kA8 + 1));
                        vec2 pA8 = boundsCnF.xy + toA8 * tA8;
                        float wA8 = waterAt3(pA8);
                        if(wA8 > bWA8){ bWA8 = wA8; bestA8 = pA8; }
                    }
                    if(bWA8 >= 0.5){
                        anchorF.xy = bestA8;
                        okA8 = true;
                    }
                    // #1915-R2(风主"鱼群角落/边缘聚集"): 收缩全败(域心深陆, 如
                    // mode0域心=世界域心恰在桥/岛上)→旧版保持让行位置=锚点滞留
                    // 图外岸区=群目标恒在图外=鱼贴边堆积根源(实测mode0 35%贴边,
                    // x=-532精确钳位带)。修: 拉回最近深水点(#1955 v17 场查询
                    // 替代8向径向步进深水优先重走 — 同深水化理由且无漏检)。
                    if(!okA8 && waterFieldOk()){
                        anchorF.xy = waterFieldAt(anchorF.xy, true);
                    }
                }
            }

            // === 分离力 (飞鸟邻域扫描同构; 只防撞不聚拢) ===
            // #1790R3(风主#8400"大鱼群过于集中成团, 平均间距应1/2身长"):
            // 分离半径0.6×size(≈0.34身长)→0.875×size(=0.5×全长size·1.75·
            // spScale)=平衡间距≈半身长; 增益300→340压过槽位弹簧聚拢分量。
            // #1915: 网格开启时分离力由下方统一网格力块承担(跨发射器/跨物种/
            // 含非编队单鱼=防重叠强化); 本O(N²)扫描保留为 uBioGrid.x=0 回退路径。
            if(uBioGrid.x < 0.5){
                float sepRadF = max(size * 0.875 * spScaleF, 10.0 * pxS) * packMulF;
                vec3 sepF = vec3(0.0);
                int nSd = 0;
                int spanS = int(uFrameParams.y);
                if(spanS > 4096) spanS = 4096;
                for(int k = 0; k < spanS; k++){
                    if(k == int(idx)) continue;
                    Particle q = particles[k];
                    if(q.velLife.w <= 0.0) continue;
                    // #1873R3 动态类型: 邻居含行为域6的动态类型(查表, 零硬编码)
                    if(uBehaviorAlias[min(uint(q.typeColor.x), 63u)] != 6u) continue;
                    // #1784: typeColor.y=渲染texIdx(62-66, cs_emit映射)而非shapeParam
                    // — 锦鲤群成员红(64)/金(65)随机混合必须互不分离: 判定放宽为
                    // 渲染物种域62-66内(|diff|<5.5)+同发射器(群归属由发射器区分)
                    // #1873R3: 动态类型own-domain槽段=同类型鱼互相分离(混养合理)
                    if(abs(q.typeColor.y - p.typeColor.y) > 5.5) continue;  // 同群渲染域
                    if(abs(q.extra.y - p.extra.y) > 0.5) continue;          // 同发射器
                    vec3 dqF = q.posSize.xyz - pos;
                    float d2F = dot(dqF, dqF);
                    if(d2F < sepRadF*sepRadF && d2F > 1e-3){
                        float dF = sqrt(d2F);
                        sepF -= dqF * ((1.0 - dF/sepRadF) / max(dF, 0.5));
                        nSd++;
                    }
                    if(nSd > 23) break;   // 飞鸟式截断
                }
                accel += sepF * 340.0;
            }

            // === 编队槽位 (鱼群特有形态: 饵球/纺锤; 飞鸟槽位+锚点架构) ===
            // 行进向=锚速方向(编队长轴恒与群行进一致, 真洄游语义)
            // #1784: 小鱼群(5)=饵球; 大鱼群/锦鲤群/鲑鱼群(6/7/8)=松散纺锤;
            //        洄游群(9)flock0永不入isSchool — 旧海豚侧展分支删除
            // ★#1984: type6侧视带槽位显示面 — 编队前向/横向取锚速显示面
            // 分量(fwd=(vx,vz), lat⊥), 纵深偏移轴换y(原z=显示竖直会撕裂
            // 阵形); 俯视原(x,y)面零回归。
            vec2 fwdF2 = anchorVelF.xy;
            float fwdLenF = length(fwdF2);
            fwdF2 = (fwdLenF > 0.5) ? fwdF2 / fwdLenF : vec2(1.0, 0.0);
            vec2 latF2 = vec2(-fwdF2.y, fwdF2.x);
            // 槽位贴在锚的航向上, 慢漂交换位置. 不绕锚转圈.
            float colF = fract(sin(seed * 12.9898) * 43758.5453);
            float rowF = fract(sin(seed * 78.233) * 24634.634);
            float alongF = (rowF - 0.5) * spacing * (fsv == 5 ? 1.6 : 2.4);
            float wideF = (colF * 2.0 - 1.0) * spacing * (fsv == 5 ? 1.4 : 2.0);
            vec2 driftF = vec2(sin(time * 0.23 + seed * 6.1),
                               cos(time * 0.19 + seed * 4.7)) * spacing * 0.45;
            vec3 slot8 = vec3(fwdF2 * alongF + latF2 * wideF + driftF,
                              (fract(sin(seed * 4.1) * 917.1) - 0.5) * spacing * 0.35);
            targetF = anchorF;
        }

        // === #1915 生物网格统一行为力 (分离/追逐捕食/躲避) ===
        // 消费上方扫描块收集的邻域数据; 全部走accel(行为驱动, 无位置/速度硬改)
        // + maxSpdF期望速度调制(同鼠标交互块L2069先例)。位置硬约束(满格不得
        // 进入)由块尾迁移块承载 — 此处是软性行为层。
        // #2011: ②同种boids凝聚/对齐力废除 — 动态flock种与内置鱼群统一走
        // isSchool默认群游(头鱼领航+成员跟随+编队槽位), 此处仅保留分离。
        if(uBioGrid.x > 0.5 && !fishStatic){
            // ① 分离(防重叠): 全鱼生效 — 旧版仅编队群有分离; 跨发射器/跨物种
            //    (鱼群vs鱼缸混养互不穿透), 半径=平均体长×0.875, 增益340同旧标定。
            accel += bioSepF * 340.0;
            // ② 捕食/躲避 (槽位悬殊互判≥uBioGrid.z倍; 特写展台豁免保构图)
            if(uBioGrid.y > 0.5 && !schoolShow){
                if(bioThreatD < 1e8){
                    // 躲避: 背离捕食者 — 近距(≤4×其体长)全额惊逃力+期望速度冲刺;
                    // #8832/#1929: 小型鱼自动避让大型鱼加速逃离 — 恐慌系数按
                    // 槽位悬殊度加权(威胁槽位/自身槽位比越大=天敌越庞大, 逃逸力
                    // 与冲刺越强, 体型相近的普通竞争仅基础强度)。
                    float urgBg = clamp(1.0 - bioThreatD / max(4.0 * bioThreatLen, 1.0),
                                        0.0, 1.0);
                    // #1991: panic从槽位比改体长比(与F11互判门同源) — 全鱼1槽
                    // 尺度下槽位比恒1=panic恒0; 体长比跨尺度连续(3×物种=0.75)
                    float panicBg = clamp((bioThreatLen / max(bioMyLen, 1.0) - uBioGrid.z)
                                          * 0.5, 0.0, 2.0);
                    // #1991: 恒力420→urg门控 — 恒力在感知圈内(≈480px)持续推离
                    // =逃逸不衰减; urg门控后远距衰减零力, 逃离=近距脉冲+距离
                    // 拉开自然停。方向=网格视线方向全3D(风主#9103: 交互与视角
                    // 无关, 禁止z分量特判)。
                    accel -= bioThreatDir * (260.0 * urgBg + 780.0 * urgBg * urgBg)
                           * (1.0 + 0.6 * panicBg);
                    maxSpdF *= 1.0 + 0.35 * urgBg;
                    // #1929R3(风主"捕食必须主动: 加速游向目标且追上才算,
                    // 被动碰上不算"): eat三重主动确认 — 距离达标 && 威胁hunt中
                    // (info位15) && 威胁速度朝向自己(>0.55=正冲我来, 横穿/背离
                    // 不吃)。被动重叠=分离力推开, 生态数量恒定不受影响。
                    if(bioThreatD < bioEatD && life > 0.5
                       && bioThreatHunt && bioThreatChase > 0.55){
                        // #8875(风主"就算是被捕食消失, 也应该换个地方重生"):
                        // 捕食≠死亡 — 受创逃离重生: 以捕食者为心2.5~4×其体长的
                        // 3D球面随机点(64³网格充分空间)。水域mask场景从当前水内
                        // 位置向目标收缩保水内; 网格域clamp防出域。
                        // #2032(风主钦定): 位置移动/方向变化完全由航点决策承载
                        // — 旧pos=tgt瞬移+vel直写冲刺废除; 重生点写入航点槽
                        // (extra3.x), 逃离转向朝重生点, 冲刺由威胁逃离力
                        // (上方urg门控+panic)+seek行为强化驱动, 块尾迁移块随
                        // 游动自动完成旧格释放/新格claim; life>0.5计数门保留。
                        atomicAdd(bioEaten, 1u);
                        condT = 0.0;                     // 重生重置状态机(重新计时)
                        vec3 thrPos = pos + bioThreatDir * bioThreatD;
                        float aR = fract(sin(seed * 91.7) * 43758.5453) * 6.2831853;
                        float czR = fract(sin(seed * 17.31) * 24634.63) * 2.0 - 1.0;
                        float srR = sqrt(max(1.0 - czR * czR, 0.0));
                        vec3 dirR = vec3(cos(aR) * srR, sin(aR) * srR, czR); // 均匀球面
                        float distR = bioThreatLen * (2.5 + fract(seed * 7.77) * 1.5);
                        vec3 tgt = thrPos + dirR * distR;
                        if(uWaterMaskActive > 0.5){
                            // 收缩到水内: 从当前位置(水内)向tgt按0.55^k收敛(≤6次)
                            for(int k = 0; k < 6 && waterAt3(tgt.xy) < 0.5; k++)
                                tgt = pos + (tgt - pos) * 0.55;
                        }
                        tgt = clamp(tgt, uBioGridMin + bioMyLen, uBioGridMax - bioMyLen);
                        // 重生点→航点格(1..62避rim); 航点重写后本帧seek立即朝
                        // 重生点, 下帧到达判定/重抽接管
                        vec3 relR = (tgt - uBioGridMin) * float(BIO_DIM)
                                  / max(uBioGridMax - uBioGridMin, vec3(1e-4));
                        ivec3 cR = clamp(ivec3(floor(relR)), ivec3(1), ivec3(62));
                        int cellR = cR.x + 64 * (cR.y + 64 * cR.z);
                        p.extra3.x = -(float(cellR) + 1.0);
                    }
                } else if(condT < 0.0 && bioPreyFarD < 1e8){
                    // #1929R3 hunt追击: 状态机5%触发后(condT<0)朝远场锁定猎物
                    // 加速冲刺 — 主动捕食语义(游向+追上才算吃, 由小鱼侧三重
                    // 判定闭环); 旧"猎性个体35%"常驻判定删除(全员可见即追,
                    // 触发门槛由状态机1s+5%承担)。
                    // 期望速度挂钩猎物: max(自身×1.25, 猎物×1.15) — 慢速大鱼
                    // 追快鱼(鲨鱼vs小鱼群)也能压过猎物速度, "追上"物理可行。
                    float urgHBg = clamp(1.0 - bioPreyFarD / max(5.0 * bioMyLen, 1.0),
                                         0.0, 1.0);
                    accel += bioPreyFarDir * (260.0 + 480.0 * urgHBg);
                    maxSpdF = max(maxSpdF * 1.25, bioPreyFarSpd * 1.15);
                }
            }
        }

        // === #1915-R2(风主"鱼群角落/边缘聚集"根治): 图边软域+图外自愈 ===
        // 背景: #8413-5图边放行(waterAt3贴边求值=水面延续, 零梯度)+#8413-7
        // 废除全模式出图销毁(防洄游外群流血失员) → 图外成为"零梯度零推力
        // 零销毁"三不管区: ①密集分离力净外推(窄水带80鱼实测48-55%漂出图,
        // x=-1020→-4842持续左漂) ②mode0/2锚点域大半在图外(收缩失败锚点滞留
        // 岸区) → 鱼群永久滞留图外+贴图边堆积(x=±532精确钳位带)。
        // 方案(软域, 不瞬杀不硬钳=零流血零回归): mask激活的非mode3鱼, 图内
        // 近边带(≤90px)按穿入深度渐强的内向行为力(accel, 过下方游动力二次
        // 积分→heading-first自然转向, 直接改vel会被航向状态机重定向吞掉);
        // 图外向图心回拉+一阶速度阻尼(力语义, 鱼减速折返)。图边穿越自由度
        // 保留(推力温和, 洄游mode3恒向豁免/特写展台豁免)。锚点侧配套: 域心
        // 收缩全败→8向径向探测回水(上方锚点块)。
        // 门控=uWaterMaskActive(场景级, 非inWaterF发射盒关联) — mode2发射盒
        // 整体图外时出生fallback进水域(#1915-R2), 但inWaterF=false → 旧门控
        // 漏掉这批鱼(实测30/30全部y出界无约束)。
        if(uWaterMaskActive > 0.5 && fishModeF != 3 && !schoolShow){
            vec2 rHE2;
            vec2 lE2 = maskLocal19(pos.xy, rHE2);
            float dxE = rHE2.x - abs(lE2.x);   // 距图边带符号(图外<0)
            float dyE = rHE2.y - abs(lE2.y);
            if(dxE < 90.0 || dyE < 90.0){
                float wxE = clamp((90.0 - dxE) / 90.0, 0.0, 1.0);
                float wyE = clamp((90.0 - dyE) / 90.0, 0.0, 1.0);
                // 内法向(mask局部旋转系): 朝图心=-(sign(lx),sign(ly));
                // 逆旋转回鱼域系(maskLocal19逆变换同waterAt3):
                // d=(c*lx−s*ly, s*lx+c*ly), pos.y增=−Δdy
                vec2 nLocE = vec2(-sign(lE2.x) * wxE, -sign(lE2.y) * wyE);
                vec2 nAccE = vec2(
                    uWaterMaskCosSin.x * nLocE.x - uWaterMaskCosSin.y * nLocE.y,
                    -(uWaterMaskCosSin.y * nLocE.x + uWaterMaskCosSin.x * nLocE.y));
                // #1915-R3b: 图外推力随出界深度渐强(每200px+100%, 上限×3) —
                // 恒300时深出界平衡点停在图边外170px(分离力挤出vs回拉均势,
                // 实测左缘-670集群15条); 深度渐强把平衡点压回带内。
                float depE = max(-dxE, -dyE);
                float overE = 1.0 + clamp(depE / 200.0, 0.0, 2.0);
                accel.xy += nAccE * 300.0 * overE;
                if(dxE < 0.0 || dyE < 0.0){
                    // 图外滞留: 水平速度一阶阻尼(力语义0.8/s) — 止漂+折返
                    accel.xy -= vel.xy * 0.8;
                }
            }
        }

        // === #1915-R3: 单鱼目标水域收缩 ===
        // mode0/1/2单鱼目标域=发射盒/世界域 — 盒整体在图外/岸上时目标恒在
        // 水外(mode2发射盒@(0,-800)图外实测: seek持续拉鱼出图底, 30/30全部
        // y出界, 图边软域300回拉被seek盖过)。修: 目标落在岸/图外(waterAt3<
        // 0.5)时从**鱼位置**向目标方向黄金收缩到水内(鱼→目标路径首个水点=
        // 自然巡游目标; 起点鱼在水内保证收敛, 域心版会因域心深陆全败);
        // 全败保持原目标(无水场景零回归)。群成员目标=锚点+槽位(锚点已有
        // 岸界让行+域心收缩+8向回水, 不走本块防双收缩打架)。
        if(fishModeF != 3 && !schoolShow && !isSchool && uWaterMaskActive > 0.5){
            if(waterAt3(targetF.xy) < 0.5){
                vec2 toTE3 = targetF.xy - pos.xy;
                if(dot(toTE3, toTE3) > 1.0){
                    for(int kTE3 = 0; kTE3 < 8; kTE3++){
                        float tTE3 = pow(0.75, float(kTE3 + 1));
                        vec2 pTE3 = pos.xy + toTE3 * tTE3;
                        if(waterAt3(pTE3) >= 0.5){ targetF.xy = pTE3; break; }
                    }
                }
                // #1955 v17: 收缩全败(pos已水外/路径全岸)→最近深水点场兜底 —
                // 旧版保持岸上目标=单鱼seek岸上点滞留水外(w.jpg单鱼模式漏网)
                if(waterAt3(targetF.xy) < 0.5 && waterFieldOk())
                    targetF.xy = waterFieldAt(pos.xy, true);
            }
        }

        // === 单鱼目标=水域3D (水平转向xy + z水深带引导, #1993统一) ===
        // 世界系: 水面=xy, z=水深(负=远/深, 透视近大远小); 水平巡游=xy
        // (物种航向扇区), 浮潜/深浅穿越=z(altF带/zUseF); 视角只属相机
        // (VS端mesh=世界heading+view刚体旋转, #1993), 游动不读视角。
        // 群成员的z由锚点双频游走+槽位散布承载; mode3恒向块在下方重建
        // targetF(pos+cruiseDir×10000)不受影响; 平视(viewCosF=1)恒等。

        // === #1778R3/R6(风主): 鼠标交互转向(非mode3) — 目标方向朝期望行进向
        // 偏转(吸引=穿掠/回转目标方向), seek把鱼体拉转向=头≡vel;
        // 驶出影响域steerW归零回原目标。
        // #1790R3: 吸引混身上限随转身权重插值 — 敏捷段0.88直线冲刺;
        // 回转段0.70=保留30%原向分量=弧线急转不甩头。
        // #1873R9f(#8807风主钦定行为状态机): **检测到驱离=行为切换为逃离**
        // — 逃离不是"原目标偏转88%"(旧mixCap=0.88留12%原向分量: seek仍
        // 拉向鼠标=力对撞减速/卡住/原地横跳), 而是**目标整体改写为背离
        // 鼠标的远点**(行为状态替换: 鱼的全部寻的力都指向逃离方向),
        // 配合vmin保持(下方)与速度强化×(1+1.2w)=果断加速逃离; 域钳兜底
        // 保留(逃离点clamp域内, 防指域外被边界拦截振荡)。
        // #9276(风主钦定): 群游鱼(isSchool)跳过目标改写 — 群逃离时全员
        // 游向**头鱼的远航点**(evtDurW=2倍影响半径外, 同一点=方向一致
        // 不对冲不拥堵); 旧版各自改写背离点=目标分裂=圈边对冲卡住根源。
        // attOn期isSchool鱼走单鱼路径(夺食航点)不经本改写。
        if(fishSteerW > 0.001 && fishModeF != 3 && !schoolShow && !isSchool){
            // #1993: 鼠标转向全鱼统一(世界系水面xy, 内置鱼群原路径) —
            // fishSteerDir2=检测端同系2D期望行进向
            if(fishSteerOrbit < 1.5){
                // — 驱离: 逃离行为状态(目标=背离鼠标600px远点, 整体改写) —
                if(fishSteerW > 0.001){
                    targetF.xy = pos.xy + fishSteerDir2 * max(600.0 * pxS, 400.0);
                    targetF.xy = clamp(targetF.xy,
                                       boundsCnF.xy - boundsExtF.xy * 0.92,
                                       boundsCnF.xy + boundsExtF.xy * 0.92);
                    // #2018(风主#9142): 纵深逃离通道 — 世界z目标=同向背离远点
                    // (fishSteerDir2/Z=单位3D行进向, 侧视下鼠标上方鱼向屏内/下
                    // 方鱼向屏外正确逃离); Δ=0(俯视锚)时Z≡0不触z目标零回归。
                    // #2032: z域钳=生物网格全域(深水/浅水端可达, 旧boundsExtF
                    // ×0.92=中部±0.368全深=鼠标在水面/水底时鱼到不了根源)。
                    if(abs(fishSteerDirZ) > 1e-4)
                        targetF.z = clamp(pos.z + fishSteerDirZ * max(600.0 * pxS, 400.0),
                                          uBioGridMin.z, uBioGridMax.z);
                }
            } else {
                // #2033(风主#9267钦定"方向变化必须完全由航点决策决定"): 吸引
                // 连续场目标偏转**废除** — 旧mix把目标方向每帧朝fishSteerDir2
                // (航向相对场方向)弯折0.70~0.88权重, 转向→航向旋转→场方向
                // 跟随旋转=正反馈闭环(原地自旋根源)。吸引期目标=航点状态机
                // 航点(冲鼠标/前方/侧方切向, 世界锚定), 不经本块。
            }

        }

        // === mode3 逆风侧: 恒向穿越 (#1776风主#8343改向: 逆着水波风向穿过
        // 水面mask, 旧: 水平横穿图片) — dirCone.xy=CPU写入的逆风2D单位向量,
        // 目标/群锚速/出屏wrap全沿此方向。
        // #1784(风主#8384): fsv9洄游群强制本块行为 — 鲑鱼洄游单向游动。
        // #1800(风主#8413-1): 入口条件统一fishModeF(=fsv9||mode3单点); 方向源
        // 见下方: fsv9=windEnv.xy(自身面板风向, 顺风!), mode3=dirCone.xy(逆水波
        // 风向); wind小回退dirCone.xy再回退(1,0)。
        // #1778(风主#8346"鱼横着向下平移"根治): 行进向2D按视角拆分世界Y/Z —
        // 俯视展示下世界Y运动无法被鱼头表达(头屏幕指向=(−cosp·sinyaw,cosp·cosyaw))
        // → 纯vy行进=头保持水平而身体垂直滑=侧身平移。cruiseDir3=屏幕纵向
        // V=dirW3.y 分解为 vy=V·viewCos(平视全额, 保底0.35V维持屏幕移动可见)
        // + vz=−V·sinθ(俯视转纵深: yaw→π头朝屏幕纵向, 头≡移动方向)。
        // 平视(viewCos=1,sinθ=0)退化为旧纯2D行为, 零变化。
        if(fishModeF == 3 && !schoolShow){
            vec2 dirW3 = vec2(crossDirXF, 0.0);
            {
                int emIdW3 = int(p.extra.y);
                if(emIdW3 >= 0 && emIdW3 < uEmitterWindCount){
                    vec2 dwW9 = (fsv==9) ? emitters[emIdW3].windEnv.xy   // 顺风=粒子风向
                              : emitters[emIdW3].dirCone.xy;              // 逆风侧=逆风向
                    if(dot(dwW9, dwW9) > 0.01){
                        dirW3 = normalize(dwW9);
                    } else if(fsv==9){
                        // 洄游群风向缺失(本slot风力=0→windEnv.xy=(0,0))回退:
                        // dirCone=CPU写入的自身风向单位向量(#1800, 任意模式恒
                        // 同语义); 再缺失保持初值crossDirXF(水平)
                        vec2 dc9 = emitters[emIdW3].dirCone.xy;
                        if(dot(dc9, dc9) > 0.01) dirW3 = normalize(dc9);
                    }
                    // 非fsv9且dirCone缺失: 保持初值crossDirXF(旧语义)
                }
            }
            vec2 dCruise = dirW3;
            if(abs(dCruise.y) > 0.01)
                dCruise.y = sign(dCruise.y) * max(abs(dCruise.y), 0.70 * abs(dirW3.y));
            vec3 cruiseDir3F = normalize(vec3(dCruise, 0.0));
            // #1778R3/R6(风主): 鼠标交互转向 — cruiseDir朝期望行进向偏转
            // (驱离=背离鼠标快速摆尾掉头);
            // 下游targetF/锚速/min前速/wrap全部消费转后的行进向 → 头≡移动
            // 方向恒成立, 驶出影响域后steerW归零自然回正(逆风穿越语义保持)。
            // #1778R9a(风主#8366"垂直阻挡头部逆转疯狂抖动"): ①消亡鱼
            // (life≤0.66)不转向(阻挡消散中cruiseDir仍在转=头部逆转观感)
            // ②驱离转向率8→2.5rad/s(8×steerW0.9=7.2rad/s≈412°/s=自旋级
            // 疯狂回头抖动; 2.5rad/s=143°/s仍是敏捷掉头)
            // #2033(风主#9267钦定"方向变化必须完全由航点决策决定"): 吸引
            // 不再弯折洄游恒向 — 连续场方向为航向相对(自旋反馈风险), 且
            // 洄游mission语义不为夺食停留; 仅驱离(逃命)保留弯折。
            if(fishSteerW > 0.001 && fishSteerOrbit < 1.5 && life > 0.66){
                // #2018(风主#9142): flee含世界z纵深分量((fishSteerDir2,Z)=
                // 单位3D行进向; Δ=0俯视锚时Z≡0恒等旧vec3(dir2,0)零回归)
                vec3 flee3 = vec3(fishSteerDir2, fishSteerDirZ);
                float flL = length(flee3);
                if(flL > 1e-4){
                    flee3 /= flL;
                    float dA = acos(clamp(dot(cruiseDir3F, flee3), -1.0, 1.0));
                    if(dA > 1e-4){
                        float rateA = 2.5 + 2.5 * fishSteerW;   // #2033: 仅驱离
                        float tA = min(1.0, rateA * fishSteerW * dt / dA);
                        vec3 mixedD = mix(cruiseDir3F, flee3, tA);
                        float mL = length(mixedD);
                        if(mL > 1e-4) cruiseDir3F = mixedD / mL;
                    }
                }
            }
            // 编队侧向=同一正交变换T(v)=(v.x, v.y·cosθ, −v.y·sinθ)作用perp2,
            // T保内积 → perp3⊥cruiseDir3 (编队长轴恒垂直行进向)
            // ===== #1778R9 统一水域约束状态机(整体重构, 替代R7-R8补丁群) =====
            // 风主#8374"完整搞清楚架构再整体修改": 三态决策替代多层补丁 —
            //   自由: 离岸≥0.5鱼长 → cruiseDir=逆风向直行(恒速洄游)
            //   滑行: ∥风向岸且离岸<0.5鱼长 → 切向主导+离岸分量∝贴岸度
            //         (自然转弯带摆尾, 渲染全身恒在水内=半鱼长安全域)
            //   阻挡: ⊥风向触碰岸(waterAt3<0.5) → vel=0+life=0.66变小变
            //         透明消散(无反弹无掉头无瞬移; 消亡鱼积分拦截见下游)
            // 图边14px带=水面延续放行(waterAt3), 整体出图销毁(oob块)。
            // 删除: wrap位置传送(瞬移源, 见下)/R8v轴向修正/多层离岸补丁。
            float spScaleP3[10] = float[10](1.00,3.00,5.00,5.00,4.00,
                                            1.00,3.00,5.00,4.00,4.00);
            float fishLenPx3 = size * spScaleP3[fsv] * 1.75 * pxS;
            if(inWaterF && life > 0.66){
                // #1778R20(风主#8383"底部横着游/斜边体垂直平移/回头向下游"
                // 根治, 架构级替换R12c 4轴×4步探针): **mask梯度真法向** —
                // 4轴探针的离岸向是轴加权合成, 斜岸上±30~45°误差(轴向量化)
                // →切向歪=蹭岸横移+⊥误判消散+回头摆动; 近⊥岸切向投影退化
                // (0.014,0)→normalize→(1,0)纯水平=底部横着游。改: 中心+±x±y
                // 5采样mask梯度 g=∇waterAt3 → n=g/|g| = **任意岸角真法向**
                // (连续无轴偏); 岸距=沿−n 1D射线0.125鱼长×4步(≤4采样)。
                // g≈0(开阔水域全1/深陆全0)→自由/深岸, 与旧语义一致。
                float dMin4 = 2.0;
                vec2 dAway4 = vec2(0.0);
                float mC4 = waterAt3(pos.xy);
                bool touched4 = (mC4 < 0.5);
                // wT4=触岸推力权重(mask<0.5渐强); gW20=岸法向可信度软门
                float wT4 = smoothstep(0.50, 0.32, mC4);
                float gW20 = 0.0;
                {
                    float dS20 = 0.30 * max(fishLenPx3, 8.0);
                    vec2 g20 = vec2(
                        waterAt3(pos.xy + vec2( dS20, 0.0))
                      - waterAt3(pos.xy + vec2(-dS20, 0.0)),
                        waterAt3(pos.xy + vec2(0.0,  dS20))
                      - waterAt3(pos.xy + vec2(0.0, -dS20)));
                    float gL20 = length(g20);
                    if(gL20 > 0.02){
                        gW20 = smoothstep(0.02, 0.10, gL20);
                        dAway4 = g20 / gL20;    // 指向水深增大=离岸向(真法向)
                        for(int kD4 = 0; kD4 <= 4; kD4++){
                            if(waterAt3(pos.xy - dAway4
                                        * (fishLenPx3 * 0.125 * float(kD4))) < 0.5){
                                dMin4 = 0.125 * float(kD4);
                                break;
                            }
                        }
                    }
                    // g≈0且touched=深陆(全岸)→dAway4零=深岸消散分支(旧语义)
                }
                if(touched4){
                    // === 触碰岸消散判定 (#1778R15/R17) ===
                    // ⊥判据=岸法向vs洄游向(R15: 风主语义"垂直于风向的边界"),
                    // |dot|>0.98(±11.5°, 仅近水平岸); dAway4零=4向全陆深岸。
                    // 倾斜/∥岸触碰不在此消散, 落下方R17统一沿岸修正滑行。
                    if(dAway4.x != 0.0 || dAway4.y != 0.0){
                        float incW3 = dot(dirW3, dAway4);
                        if(incW3 < -0.98){
                            vel *= 0.0;
                            life = min(life, 0.66);
                        }
                    } else {
                        vel *= 0.0;
                        life = min(life, 0.30);
                    }
                }
                // === #1778R17 统一沿岸修正(触碰+安全域同式, 连续无状态翻转) ===
                // R15的"触碰=切向+0.45离岸 / 安全域=纯切向插值"两式在触碰边界
                // 跳变(0.45↔0): 触碰帧推离岸→下帧未触碰→cruiseDir每帧自dirW3
                // 重建回正上行→又触岸→... =风主"光滑斜边爬楼梯样抖游"根因。
                // 新: 单一连续式 — 沿岸向=洄游沿岸切向(归一, 恒与洄游同向:
                // dot(tanW,dirW3)=1−dot²≥0 绝不掉头) + 离岸偏置hug随探得岸距
                // 连续衰减(触岸0.45 → 半鱼长0), 方向场连续无翻转=光滑沿岸滑行;
                // 岸尽处dAway4消失, cruiseDir下帧自dirW3重建=自动归航。
                if(dMin4 < 0.5 && (dAway4.x != 0.0 || dAway4.y != 0.0)
                   && life > 0.66){
                    float incW3 = dot(dirW3, dAway4);
                    // #1778R20: 近⊥岸(|inc|>0.98)安全域**不切向化** — 切向
                    // 投影|tanW|=√(1−inc²)→0, normalize放大噪声=纯水平巡游
                    // (底部横着游根因)。保持洄游向直行, 触碰即由上方⊥消散
                    // 接管 — 与R15"近水平岸消散"语义闭环。
                    // 斜岸(≤0.98)切向化+hug: hug离岸偏置可反转上游性(dV4·
                    // dirW3=upK+hug·inc, inc→−1时0.45|inc|>upK=掉头下游,
                    // R19实测w.jpg斜岸dot≈−0.13<0)。钳hug≤(upK−0.20)/(−inc)
                    // 保dot≥0.20(≈11.5°, 与⊥守卫边界连续: inc=−0.98时
                    // upK=0.199→hug=0, 平滑过渡); 好处: 斜岸滑行向≈真实岸
                    // 切向(不再被hug压平成横移), 贴岸靠vn3动量清除+微hug。
                    if(abs(incW3) <= 0.98){
                        float hugW = clamp(1.0 - dMin4 * 2.0, 0.0, 1.0) * 0.45;
                        if(incW3 < -0.001){
                            float upK20 = sqrt(max(1.0 - incW3 * incW3, 0.0));
                            hugW = min(hugW, max(0.0, (upK20 - 0.20) / (-incW3)));
                        }
                        vec2 tanW15 = dirW3 - dAway4 * incW3;
                        if(dot(tanW15, tanW15) > 0.04){
                            vec2 dV4 = normalize(normalize(tanW15)
                                                 + dAway4 * hugW);
                            // 沿岸切向化按法向可信度软门渐入
                            cruiseDir3F = normalize(mix(cruiseDir3F,
                                                        vec3(dV4, 0.0), gW20));
                            // 触岸离岸力: 恒推+向岸动量阻尼, 按wT4连续加权
                            float vn3 = dot(vel.xy, dAway4);
                            if(vn3 < 0.0 && wT4 > 0.001){
                                accel.xy += dAway4 * (1400.0 + (-vn3) * 6.0)
                                          * pxS * wT4;
                            }
                        }
                    }
                }
                // else: 自由 — cruiseDir=逆风向直行(已构建, 不干预)
                // 消亡鱼(life≤0.66): 本块零干预, 下游积分拦截冻结(R8x)
            }
            // === #1778R8h→R8t: 4向扫描已前置(shoreAhead3块前), 旧块删除 ===
            vec3 perpDir3F = vec3(-dirW3.y, dirW3.x, 0.0);
            // #1778R7: 半对角用世界尺寸(uCollision=RT尺度会让wrap在屏内触发=闪现)
            float halfDiag3 = length(uWorldScreen) * 0.5
                             + 120.0 * pxS;
            if(isSchool){
                // 群: 目标=前方无穷远+编队侧向槽位散布 (行进向编队形态)
                float latOff3 = (memberFF - 0.5) * 2.0 * spacing * 3.0;
                targetF = pos + cruiseDir3F * 10000.0 + perpDir3F * latOff3;
                anchorVelF = cruiseDir3F * maxSpdF;
            } else {
                // 单鱼: 恒向穿越目标=行进向∞远 (#1778: 旧y钳发射盒+|dy|>0.3分支
                // 废除 — 3D cruise已按视角正确承载纵向, y钳会与行进向打架)
                targetF = pos + cruiseDir3F * 10000.0;
            }
            // 最低前游速度: 前向投影不足→沿行进向比例加速度(经转弯限幅平滑)
            {
                // 消亡鱼豁免(速度由消散状态机独占)
                float minFwdF = max(maxSpdF * 0.35, 20.0 * pxS);
                if(life > 0.66){
                    float fwdProjF = dot(vel, cruiseDir3F);
                    if(fwdProjF < minFwdF){
                        float pushF = min((minFwdF - fwdProjF) * 3.0,
                                          maxSpdF * 4.0);
                        accel += cruiseDir3F * pushF;
                    }
                }
            }
            // #1778R9: wrap传送块整体删除 — 岸上跳入水点(L2328)/全域随机
            // 再入(L2355)/上游回传(L2370)三处位置传送=瞬移观感源, 且传送
            // 结果覆盖岸线控制(架构层冲突); 生命周期改由R9状态机(触碰⊥
            // 阻挡消散/∥滑行)+图边放行+整体出图销毁(oob块)统一接管。
            // 图内孤立微水洼(双向miss)场景由状态机触碰分支消散兜底。
            if(!inWaterF){
                // 无水域限定: 对角wrap持续流 —
                // 沿行进向出屏(对角半长)后回卷到上游屏外40px, 穿图连续无瞬移
                // (z同回卷 — 俯视时行进含纵深分量, 只卷xy会让z单调漂出透视带)
                float projW3 = dot(pos, cruiseDir3F);
                if(projW3 > halfDiag3) {
                    pos -= cruiseDir3F * (halfDiag3 * 2.0 + 40.0*pxS);
                    // ★#1984(风主#9090"巨大鱼斜45°穿屏"根因b): wrap回卷纵深轴
                    // 钳域带 — 行进向含纵深分量时回卷把该轴也平移(实测侧视
                    // 洄游每次wrap y单侧-1200px, 6次累计y=-7218域外远征 →
                    // 侧视y=纵深, vs透视viewZ=max(·,8%cd)钳位=persp放大12.5×
                    // =巨鱼斜穿屏); 回卷后纵深轴拉回域带内(自愈存量漂移鱼)。
                    pos.y = clamp(pos.y, boundsCnF.y - boundsExtF.y * 0.9,
                                          boundsCnF.y + boundsExtF.y * 0.9);
                }
            }
            // #1778R14e: R7c 80px缓冲带淡出**整块删除** — 与R13 oob"整鱼
            // 出图销毁"(#8366钦定)冲突: 大鱼渲染半长rF6>80px时R7c先触发=
            // 鱼尾仍在图上就淡出消失(非整鱼离图); 且R7c矩形不旋转(rot≠0
            // 时错位), R13判框=center/disp旋转公式+per-变体rF6几何精确,
            // 全场景覆盖R7c。图边生命周期=放行穿出→整鱼出图oob销毁, 单一
            // 语义单点实现(R13 oob块), 淡出观感由death块deathScale/Alpha
            // 统一承载。
            // z钳(#1778问题2) → #1778R7重做: 深度带±max(|sz.z|,176) + 触边
            // 位置重定向 — 超出深度带的位移折算到屏幕平面**当前行进向**(
            // cruiseDir3F.xy含岸线转向后的方向; 速率守恒); vel.z完整保留
            // (供yaw朝向)。旧版按sign(dirW3.y)固定推=岸线转向后仍沿原风向
            // 推=把横向游的鱼以86px/s顶穿上岸(风170°实测) — 已废。
            {
                // #1778R12(风主#8374"整体修改禁补丁"): z钳反弹语义重构 —
                // 旧"超带位移折算xy(速率守恒重定向)"只钳pos不清vel.z →
                // vz持续积分反复越带, 每帧xy折叠=隐形持续加速(cen实测
                // 150px/s>巡速2.6倍)+T1d一帧瞬移226px+全群持续冲出图外
                // 的统一根因。改为与mode1/2/4 z钳同构反弹: pos钳带+
                // vel.z反弹衰减(∓|vz|×0.5), 纵深动量自然转回屏幕平面
                // (速度守恒由反弹物理承载, 非位置折叠)。
                int emIdZ3 = int(p.extra.y);
                float rzZ3 = 176.0;
                if(emIdZ3 >= 0 && emIdZ3 < uEmitterWindCount)
                    rzZ3 = max(abs(emitters[emIdZ3].sizeDir.z), 176.0);
                if(pos.z > rzZ3){
                    pos.z = rzZ3;
                    vel.z = -abs(vel.z) * 0.5;
                } else if(pos.z < -rzZ3){
                    pos.z = -rzZ3;
                    vel.z = abs(vel.z) * 0.5;
                }
            }
        }

        // === #1768 巡游目标水域钳制 — 黄金收缩 (与飞鸟唯一差异) ===
        // 出生rejection(cs_emit)保证出生在水内; 游出界根因=目标可落在岸上;
        // 沿→当前位置方向黄金收缩(0.6^k×8步)
        // #1778R14f: 谓词统一waterAt3(R14f钳制版) — 图外目标/锚点按"贴边
        // 最近点"求值: 水贴边处=水(放行穿出, 鱼不被拽停✓旧mode3图外豁免
        // 语义保留且精确化); 贴陆处=陆(收缩拉回=图外贴陆目标不再是逃逸
        // 漏洞, 与触碰/探针单一语义源)。mode3图外豁免条件删除(被精确
        // 谓词取代); 收缩试探点同谓词。
        // #1802: 旧"锚点黄金收缩"块(anchorF=pos+toA×0.6^k)删除 — #1800重构
        // 后它在编队槽位targetF=anchorF+slot计算**之后**改anchorF, 后续
        // seek消费targetF/anchorVelF, anchorF再无读取=死代码(逐鱼参考pos
        // 收缩还使成员锚点各不相同=编队内聚力来源混乱)。锚点水域感知已由
        // 上方岸界让行块+域心黄金收缩(参考域心, 全员一致)接管。
        // #1955 v9/v12/v13(风主钦定架构): 位置变化=行为/目标驱动, **目标点必须水内**
        // — 每个targetF消费前做水面mask检测(waterAt3一次采样), 不在水内则钳制。
        // 四级链: ①pos→target黄金收缩(路径首个水点) ②全败→pos→锚点收缩(锚点
        // 已由v11域心水内化保证水内, 路径末段=锚点周围必水内=**窄水带必成**)
        // ③仍败(锚点异常水外)→pos 8向420px+径向步进8×52px密集找水点(窄水带
        // 单点采样会跳过水域, 步进覆盖) ④全无水=流浪者→软推块v7消散兜底。
        // **绝不用几何中心类保底** — 图心/域心可能在岸上, 出水鱼seek岸上点=
        // 永远在水外游动(w.jpg窄水带实测88%水外根因)。
        // v19(风主#8985"每帧都检测, 出水立刻切目标回水"): 门控从inWaterF升级
        // **场景级**(mask激活+非展台即约束) — inWaterF=false的鱼(emitter关联
        // 异常/首帧等)旧门控全链旁路=水外游荡漏网; 每帧对**所有鱼**的targetF
        // 做水面检测, 不在水内立即切换为水内目标。
        // v19i: 目标侧水内判定收紧到**深水0.85**(位置侧仍0.5) — 基础航路点落
        // 在软边带(0.5~0.85)是合法目标但鱼贴岸磨蹭徘徊(实测北岸尖滩9%滞留);
        // 目标恒深水河心, 位置自然随行入深。
        // #1955(风主17:09"水面外部附近"稳态根治): 0.85→0.95 — probe17实测
        // y上限-85=椭圆上缘外19px软边带(0.85~0.95)稳态滞留; 目标收紧到
        // 0.95+与位置侧outWF21 0.95/出生实心0.99三级对齐(软边不留鱼)。
        // #1967 R23(风主实测三症状统一根因: 钳制收缩目标×arrive减速结构性
        // 冲突): ①鼠标驱离移到鱼前方卡住 ②金枪(noIdle恒游种)减速到不动
        // ③边缘仍卡 — 引擎钳制链把指岸远目标收缩成80~300px近妥协点
        // (minDstF=80pxS太小), 而seek块arrive减速带arrRF=0.35·O3+40pxS(金枪
        // 90~108px体长→O3=270~864→arrRF=135~342pxS)恰罩住妥协点; arrive语义
        // 是"接近目的地减速盘旋"但妥协点不是目的地(到达后走廊换新目标又
        // 指岸又收缩→循环)。修: 钳制前记录原始目标距+R22块尾目标延伸(保
        // 巡航推力)+seek块arrive豁免(见下方R23延伸块与arriveF行)。
        float tgtDist0F = length(targetF.xy - pos.xy);   // 钳制前原始目标距
        bool nearTgtF = false;    // 钳制后目标仍贴身(<240pxS)=妥协点, arrive豁免
        if(uWaterMaskActive > 0.5 && !schoolShow && waterAt3(targetF.xy) < 0.95){
            // v19h(风主#8985"出水立刻切目标回水"): **鱼已出水**→直接切目标=
            // 最近深水场点+80pxS延伸(跳过收缩链 — pos→岸上目标的路径收缩只会
            // 给出岸线贴边点0.89=磨蹭徘徊); 深水场点在河心=一次到位。
            if(waterAt3(pos.xy) < 0.5){
                if(waterFieldOk()){
                    vec2 dwP = waterFieldAt(pos.xy, true);
                    float ddP = length(dwP - pos.xy);
                    if(ddP < 80.0 * pxS && ddP > 1e-3){
                        vec2 uP = (dwP - pos.xy) / ddP;
                        vec2 lastP = dwP;
                        for(int kP = 1; kP <= 4; kP++){
                            vec2 qP = pos.xy + uP * (20.0 * pxS * float(kP));
                            if(waterAt3(qP) >= 0.85) lastP = qP;
                        }
                        dwP = lastP;
                    }
                    targetF.xy = dwP;
                }
                // 场不可用: 保持targetF, 软推块消散兜底
            } else {
            vec3 toTgtW = targetF - pos;
            bool clampedF = false;
            // #1955 v15: 目标钳制点须距pos≥80pxS — 收缩点贴pos时arrive减速
            // 盘旋=鱼在边界带低速徘徊不进水(实测19条spd<40滞留); 最小距离
            // 保住巡航推力, 鱼保持游速穿越边界入水。
            float minDstF = 80.0 * pxS;
            // v19c: 深水优先 — 取路径上(距pos>minDst)水值**最大**点。旧"首个≥0.5点"
            // =岸线贴边目标(tgt≈0.89软边带), seek到岸缘又被行为力拉扯=岸边徘徊;
            // v8锚点同lesson(最大值点=路径最深处, 为槽位/游走留余量)。
            float bestWF = -1.0;
            vec3 bestTF = targetF;
            for(int kC = 0; kC < 8; kC++){
                float tShF = pow(0.6, float(kC + 1));
                vec3 tTryF = pos + toTgtW * tShF;
                float wTF = waterAt3(tTryF.xy);
                if(wTF >= 0.85 && length(tTryF.xy - pos.xy) > minDstF
                   && wTF > bestWF){
                    bestWF = wTF;
                    bestTF = tTryF;
                }
            }
            if(bestWF >= 0.85){
                targetF = bestTF; clampedF = true;
            }
            // ② 向锚点(v11保证水内)收缩 — 窄水带(线框宽<采样间距)时
            // pos→target连线可能无水, 但pos→锚点路径末段必在水内
            if(!clampedF){
                vec3 toAnc9 = anchorF - pos;
                for(int kA9 = 0; kA9 < 8; kA9++){
                    float tA9 = pow(0.75, float(kA9 + 1));
                    vec3 pA9 = pos + toAnc9 * tA9;
                    if(waterAt3(pA9.xy) >= 0.5){ targetF = pA9; clampedF = true; break; }
                }
            }
            if(!clampedF && waterFieldOk()){
                // ③ 目标=最近水点场深水点(#1955 v17 场查询替代8向径向步进;
                // 深水点离岸有余量=无v15的arrive贴边徘徊问题; 场静态无逐帧
                // 跳变)。绝不用"方向×距离"外推点(未检测, 窄水带外推即穿出)。
                // v18: 深水点距pos<80pxS时沿(pos→深水点)向延伸到80pxS —
                // 取延伸线上**最后水内采样点**(20pxS×4步, 采样点必检waterAt3)
                // — 深水点贴岸时arrive减速盘旋=岸边低速徘徊根因; 延伸穿过窄
                // 水带时截取最后水内点=目标恒水内且保巡航推力。
                vec2 dwP = waterFieldAt(pos.xy, true);
                float ddP = length(dwP - pos.xy);
                if(ddP < 80.0 * pxS && ddP > 1e-3){
                    vec2 uP = (dwP - pos.xy) / ddP;
                    vec2 lastP = dwP;
                    for(int kP = 1; kP <= 4; kP++){
                        vec2 qP = pos.xy + uP * (20.0 * pxS * float(kP));
                        if(waterAt3(qP) >= 0.85) lastP = qP;
                    }
                    dwP = lastP;
                }
                targetF.xy = dwP;
            }
            // 场不可用(mask整域无水): 保持targetF, 软推块v7消散回收(原④语义)
            }   // v19h 水内鱼收缩链else闭合
        }

        // === #1967(风主#8961准则): 目标连线水内校验+切向绕岸/贴边滑行 ===
        // 准则(风主质询): 目标须在水面mask内且**pos→target连线全程水内**;
        // 贴边鱼目标恒为**沿岸切向远点(arrive减速带外)**→seek∥岸线与软推
        // 不冲突→沿岸巡航不停驻。
        // 病理两段(8620实例60鱼实测): 【段1 连线穿岸】河湾场景target水内但
        // pos→target连线中途穿岸 — 上方钳制链①~④只保证**目标点**水内(≥0.85/
        // 0.95), ②/③场点可落在连线穿岸侧。【段2 贴边停驻(主病理, R22引擎
        // 实测)】贴边鱼速度4~17px/s且xy力≈0(非高速振荡)=目标链收缩退化
        // (钳制①收缩点贴身/深水候选全败)→seek≈0停驻(8620实测贴边带22/60条,
        // 多条4~17px/s) — seek(朝岸/零)与软推(L3851+离岸法向)力平衡/目标失效。
        // 本块(独立于钳制块; 门含targetF水内 — target落岸已由上方钳制块处理):
        // 分支A(穿岸, 优先): 10步mix扫描连线记录最后深水点lastDeep(≥0.85,
        // 无则pos), 中途水值<0.5→在lastDeep取mask梯度n(中心差分, 指水内)+
        // 岸线切向t(⊥n, 与连线方向夹角小侧), target=lastDeep+normalize(t+
        // n·0.35)·extD(切向主导绕岸+法向回水分量防再贴岸, extD=clamp(连线
        // 长,80pxS,240pxS)), 候选须深水≥0.85否则试反侧(-t+n·0.35)。两侧全败/
        // 梯度退化退lastDeep(至少连线水内), 但lastDeep距pos<40pxS(贴身目标=
        // seek≈0停驻)时改用分支B'同款切向目标(120pxS档, 同样水内校验+反侧
        // 回退)防停驻。
        // 分支B'(贴边滑行, 连线水内): pos水值<0.88(软边带)+无鼠标交互
        // (fishSteerW≤0.001 — 交互目标600pxS不可偏折=治鼠标迟钝)+目标非明确
        // 离岸(dot(dir,n)<0.25)或目标贴身(len<240pxS)才偏折(明确离岸的合法
        // 巡游不碰)→n=pos梯度, t=⊥n取与当前水平航向同侧(低速fallback=目标
        // 方向, 与航向连续零掉头), extD=max(len,240pxS)(arrive带外防呆滞),
        // 候选=pos+normalize(t·0.92+n·0.40)·extD, ≥0.85则改写; 失败同方向
        // ×0.6距离重试(窄河适配); 再失败试反侧(-t·0.92+n·0.40)·extD; 全败
        // 保持原target。无违反零改动。每鱼≤10+4+4次waterAt3采样, 与锚点
        // 让行块/钳制链同量级。
        float wPosL67 = waterAt3(pos.xy);
        if(uWaterMaskActive > 0.5 && !schoolShow && waterFieldOk()
           && wPosL67 >= 0.5 && waterAt3(targetF.xy) >= 0.5){
            vec2 dL67 = targetF.xy - pos.xy;
            float lenL67 = length(dL67);
            float eL67 = max(20.0 * pxS, 24.0);
            vec2 lastDL67 = pos.xy;
            bool crossL67 = false;
            for(int kL67 = 1; kL67 <= 10; kL67++){
                vec2 pL67 = mix(pos.xy, targetF.xy, float(kL67) * 0.1);
                float wL67 = waterAt3(pL67);
                if(wL67 < 0.5){ crossL67 = true; break; }
                if(wL67 >= 0.85) lastDL67 = pL67;
            }
            if(crossL67){
                // 分支A: 穿岸绕岸重定向
                vec2 gL67 = vec2(
                    waterAt3(lastDL67 + vec2(eL67, 0.0))
                        - waterAt3(lastDL67 - vec2(eL67, 0.0)),
                    waterAt3(lastDL67 + vec2(0.0, eL67))
                        - waterAt3(lastDL67 - vec2(0.0, eL67)));
                float gl67 = dot(gL67, gL67);
                bool okAL67 = false;
                if(gl67 > 1e-10){
                    vec2 nL67 = gL67 / sqrt(gl67);       // 梯度=指向水内法向
                    vec2 tL67 = vec2(-nL67.y, nL67.x);   // 岸线切向(⊥n)
                    if(dot(tL67, dL67) < 0.0) tL67 = -tL67;  // 与连线夹角小侧
                    float extL67 = clamp(lenL67, 80.0 * pxS, 240.0 * pxS);
                    vec2 c1L67 = lastDL67 + normalize(tL67 + nL67 * 0.35) * extL67;
                    if(waterAt3(c1L67) >= 0.85){
                        targetF.xy = c1L67; okAL67 = true;
                    } else {
                        vec2 c2L67 = lastDL67 + normalize(-tL67 + nL67 * 0.35) * extL67;
                        if(waterAt3(c2L67) >= 0.85){ targetF.xy = c2L67; okAL67 = true; }
                    }
                }
                if(!okAL67){
                    // 全败/梯度退化兜底: lastDeep距pos<40pxS(贴身=seek≈0
                    // 停驻)→B'同款航向同侧切向目标(120pxS档+反侧); 否则保
                    // lastDeep(至少连线水内)
                    if(length(lastDL67 - pos.xy) < 40.0 * pxS){
                        vec2 gPL67 = vec2(
                            waterAt3(pos.xy + vec2(eL67, 0.0))
                                - waterAt3(pos.xy - vec2(eL67, 0.0)),
                            waterAt3(pos.xy + vec2(0.0, eL67))
                                - waterAt3(pos.xy - vec2(0.0, eL67)));
                        float gpl67 = dot(gPL67, gPL67);
                        if(gpl67 > 1e-10){
                            vec2 nPL67 = gPL67 / sqrt(gpl67);
                            vec2 hdL67 = (length(vel.xy) > 1.0)
                                       ? normalize(vel.xy)
                                       : dL67 / max(lenL67, 1e-3);
                            vec2 tPL67 = vec2(-nPL67.y, nPL67.x);
                            if(dot(tPL67, hdL67) < 0.0) tPL67 = -tPL67;
                            vec2 cTL67 = pos.xy
                                       + normalize(tPL67 * 0.92 + nPL67 * 0.40)
                                         * 120.0 * pxS;
                            if(waterAt3(cTL67) < 0.85){
                                cTL67 = pos.xy
                                      + normalize(-tPL67 * 0.92 + nPL67 * 0.40)
                                        * 120.0 * pxS;
                            }
                            if(waterAt3(cTL67) >= 0.85) targetF.xy = cTL67;
                            else targetF.xy = lastDL67;
                        } else {
                            targetF.xy = lastDL67;
                        }
                    } else {
                        targetF.xy = lastDL67;
                    }
                }
            } else if(lenL67 > 1e-3 && wPosL67 < 0.88
                      && fishSteerW <= 0.001){
                // 分支B': 贴边滑行(连线水内但目标链退化=主病理)
                vec2 gPL67 = vec2(
                    waterAt3(pos.xy + vec2(eL67, 0.0))
                        - waterAt3(pos.xy - vec2(eL67, 0.0)),
                    waterAt3(pos.xy + vec2(0.0, eL67))
                        - waterAt3(pos.xy - vec2(0.0, eL67)));
                float gpl67 = dot(gPL67, gPL67);
                if(gpl67 > 1e-10){
                    vec2 nPL67 = gPL67 / sqrt(gpl67);    // pos处指向水内法向
                    vec2 dirL67 = dL67 / lenL67;
                    // 目标非明确离岸(dot<0.25)或目标贴身(<240pxS)才偏折
                    if(dot(dirL67, nPL67) < 0.25 || lenL67 < 240.0 * pxS){
                        vec2 hdL67 = (length(vel.xy) > 1.0)
                                   ? normalize(vel.xy)
                                   : dirL67;
                        vec2 tPL67 = vec2(-nPL67.y, nPL67.x);
                        if(dot(tPL67, hdL67) < 0.0) tPL67 = -tPL67;  // 航向同侧
                        float extL67 = max(lenL67, 240.0 * pxS);   // arrive带外
                        vec2 uTL67 = normalize(tPL67 * 0.92 + nPL67 * 0.40);
                        vec2 c1L67 = pos.xy + uTL67 * extL67;
                        if(waterAt3(c1L67) >= 0.85){
                            targetF.xy = c1L67;
                        } else {
                            vec2 c1rL67 = pos.xy + uTL67 * (extL67 * 0.6);  // 窄河
                            if(waterAt3(c1rL67) >= 0.85){
                                targetF.xy = c1rL67;
                            } else {
                                vec2 c2L67 = pos.xy
                                           + normalize(-tPL67 * 0.92 + nPL67 * 0.40)
                                             * extL67;
                                if(waterAt3(c2L67) >= 0.85) targetF.xy = c2L67;
                                // 全败: 保持原targetF
                            }
                        }
                    }
                }
            }
            // 无穿岸且贴边条件不满足: targetF零改动
            // ── R23 目标延伸(钳制收缩×arrive减速冲突根治, 顺序: 钳制链→
            // R22连线校验(分支A/B')→本延伸→seek) ──
            // 妥协点距离显著缩水(<原始距0.6且<400pxS)→沿目标方向步进延伸
            // (40pxS×10步至400pxS), 记录最后waterAt3≥0.75点(阈值介于水内0.5
            // 与深水0.85之间: 浅水河全域0.5~0.85可用, 又不过度贴岸); 延伸点
            // 距>当前距1.3×才替换(保巡航推力, 到达后走廊自然换新目标, 鱼恒速
            // 巡游/逃离); 延伸后仍<240pxS→nearTgtF=true(seek块arrive豁免)。
            // 对驱离目标(600pxS被钳收缩后)同样生效=无条件快速逃离(风主
            // 钦定), 快速摆尾由turnSeekF(cosSeekF)自动跟随新目标方向。
            {
                float curE23 = length(targetF.xy - pos.xy);
                if(curE23 > 1e-3
                   && curE23 < min(tgtDist0F * 0.6, 400.0 * pxS)){
                    vec2 uE23 = (targetF.xy - pos.xy) / curE23;
                    vec2 extP23 = targetF.xy;
                    float extD23 = curE23;
                    for(int kE23 = 1; kE23 <= 10; kE23++){
                        vec2 qE23 = pos.xy + uE23 * (40.0 * pxS * float(kE23));
                        if(waterAt3(qE23) >= 0.75){
                            extP23 = qE23;
                            extD23 = 40.0 * pxS * float(kE23);
                        }
                    }
                    if(extD23 > curE23 * 1.3) targetF.xy = extP23;
                    if(length(targetF.xy - pos.xy) < 240.0 * pxS) nearTgtF = true;
                }
            }
        }

        // === Reynolds速度匹配转向 (飞鸟核心同构) ===
        // 期望速度=巡航×目标方向(单鱼arrive近目标减速) 或 锚速+槽位恢复(群),
        // 比例控制器alignK收敛 → 转向率有界=平滑弧线, 速度方向恒连续可微
        float yawStepF = 0.0;   // 本帧偏航步进(尾摆beatE转弯响应消费)
        // #1869(风主"转身必须伴随大幅度摆尾")R3: 机动需求=EMA目标与当前头
        // 的角差|dF|(**限幅前**, 转身全程持续高值) — 限幅后yawStep被ω钳制
        // 约束+R2e掉头减速v↓→kinC↓, 旧激励源|yawStep|/dt与频率kinC双崩=
        // 慢速转身时尾鳍几乎不动(最不自然); 摆尾激励与限幅后角速度解耦,
        // 由目标角差驱动=转身必见大幅快摆。⚠须声明于fishStatic块外
        // (航向块else内赋值, 尾摆块消费 — 跨块同层可见)。
        float turnNavF = 0.0;
        // #1873R10(风主"掉头/转身必须大幅摆尾"): 行为级掉头激励 — vel与
        // 期望速度velDes的**真实夹角**(180°掉头cos=-1满档)直通尾摆; 旧激励
        // turnNavF=|dF|/0.8是EMA目标残差(EMA τ0.13s+trust²双重磨平→峰值
        // 仅0.4~0.7且滞后半程)=甩尾疲软根因#1。seek块内更新, 尾摆块消费
        // (跨块同层可见, 同turnNavF声明语义)。
        float turnSeekF = 0.0;
        // 期望航向(3D)与转弯激励(带符号: 3D转向角速度的行为平面法线z投影)
        vec3 turnAim3D = vec3(0.0);
        bool turnAimOn = false;
        float turnPhase = -1.0;
        float turnOmegaF = 0.0;
        if(fishStatic){
            // 特写静态锁定: 位置/速度冻结+头朝屏幕右(侧影展示)
            vel = vec3(0.0);
            yawVel = -1.5707963; pitchVel = 0.0; rollVel = 1.0;
            roll = 0.0; pitch = 0.30;
        } else {
            // #1955(风主17:15钦定最终语义): 鱼每帧检测自身是否在水面内,
            // **不在水面(裸mask<0.5, 图外=0自动含)→立刻自杀淡出**(life快速
            // 衰减~0.4s, 走统一死亡回收) — 终极兜底, 任何漏网(出生异常/游出/
            // 瞬态)都活不过一帧检测; 软边带0.5~0.95不算"水面外"(保留v22b拉回
            // 深水的活动自由度)。特写(fishStatic)/展台(schoolShow)语义豁免。
            // ⚠改本地life变量(L343声明, L6062写回p.velLife=vec4(vel,life)) —
            // 直改p.velLife.w被写回覆盖=死码(v22b阀块同款教训)。
            // #1955(风主17:33 probe23: 贴图底y-350~352各年龄鱼持续自杀): 水面
            // 线框下部画出图外→栅格化图底blur尾<0.5→追到线框下部意图水域的鱼
            // 被误杀。图边带14px内(waterAt3同款dE语义)豁免自杀 — 贴边由v22b
            // 0.95判定拉回深水(不滞留), 线框画入图内的意图水域不误杀。
            {
                vec2 rHSu; vec2 lSu = maskLocal19(pos.xy, rHSu);
                float dESu = min(rHSu.x - abs(lSu.x), rHSu.y - abs(lSu.y));
                bool edgeSu = dESu < 14.0 && waterAt3(pos.xy) > 0.25; // 贴边+非深陆
                // #1955(风主18:19"鱼游出水面过1秒才自杀"): 首试阈值0.8过杀
                // (23→320), 二试v22b 12×力过冲甩对岸(→381)均已回退 — 1秒
                // 视觉延迟的真身=淡出动画时长(8×dt≈0.4s衰减+感知) — 淡出
                // 速率8→20×dt(0.15s衰完), 视觉"游出即消失"。
                if(uWaterMaskActive > 0.5 && !schoolShow && !edgeSu
                   && waterMaskAt(pos.xy) < 0.5){
                    life *= max(0.0, 1.0 - 20.0 * dt);
                    vel *= 0.85;   // 淡出期快速减速
                }
            }
            // #1955 v19g(风主#8985"出水立刻回水"): 出水鱼**全速返水** — arrive
            // 减速使岸上鱼7~30px/s磨蹭(实测), mask场景出水鱼巡航×1.6直到入水
            // (行为级赶回; 配合v19h深水场点目标=一次直线冲刺回河)
            // v21: outWF21布尔下放seek块消费(v21b群游全速回归/单鱼arrive豁免)
            // #1955(风主#8989实拍153807"图底边一排鱼"): waterAt3图外=贴边最近点
            // 求值(#1800图边放行语义, 贴水边=水) → 图外鱼恒判"在水"=outWF21
            // 永false → 游出图的鱼不回水, 滞留图边徘徊。修复: 图外(局部坐标超
            // mask矩形)显式视为水外触发回水 — waterFieldAt的clamp贴边cell场点
            // =图内最近水, 拉回方向正确; 图内判定改裸mask值(waterMaskAt<0.5,
            // 去掉waterAt3的图边14px软边赦免 — 赦免带内鱼被视为"在水"不回水
            // =贴图边徘徊根因之一)。
            // #1955(风主16:41精确定位"2~4s贴水面外+5~10s游到天空, 13s才收敛"):
            // 新生鱼恒向巡游直线四散(实测y上限2s=-29→13s=409图外), 回水收敛
            // 慢5倍于理论 — 出生后即拉回+下限提速。
            vec2 rHW21o; vec2 lW21o = maskLocal19(pos.xy, rHW21o);
            bool outsideImg21 = abs(lW21o.x) > rHW21o.x || abs(lW21o.y) > rHW21o.y;
            // #1955(风主16:52终审probe12: 30%鱼游出椭圆19s不收敛, y到图外162px):
            // ①去掉fishModeF!=3排除 — 洄游鱼(mode3)出水同样回水(风主#8985钦定
            // "每帧检测是否在水里, 出水立刻切换目标回水"适用于全部鱼; 洄游的
            // 顺流穿越由入水后行为恢复, 水域约束优先于物种语义);
            // ②判定阈值0.5→0.95 — blur软带(0.5~0.99)的贴岸/贴缘徘徊鱼
            // (probe17实测y上限-85=椭圆上缘外19px稳态滞留=风主"水面外部
            // 附近"根源)全部纳入回水, 回水目标=场深水点(实心内) — 与出生
            // 实心0.99钦定对齐(出生禁软边, 活动同样不留软边)。
            bool outWF21 = uWaterMaskActive > 0.5 && !schoolShow
                           && (outsideImg21 || waterMaskAt(pos.xy) < 0.75)
                           && waterFieldOk();
            if(outWF21){
                // 回水下限=绝对180px/s(不随pxS缩水, RT≈0.65×时旧78px/s拖13s;
                // 180实测≈1.5s回200px, 视觉"立即回水")
                maxSpdF = max(maxSpdF * 1.6, 180.0);
                // v22b(风主#8989实测3~15px/s滞留根治): 出水期力级替换 — accel=
                // 6×maxSpd向水(场最近深水点)+切向30%保留, 对抗分量丢弃。
                // #1992(风主#9109"边缘方向/弯曲跳变"): 0.95全软带硬替换=力
                // 阶跃根因 → 阈值降至水线0.75且力按水深渐入(0.75→0.35满档,
                // 出图恒满档); 软带(0.75~0.95)由航点水前视提前换向平滑承载。
                float mW21 = waterMaskAt(pos.xy);
                vec2 toWV = waterFieldAt(pos.xy, true) - pos.xy;
                float twV = length(toWV);
                if(twV > 1.0){
                    vec2 dirWV = toWV / twV;
                    vec2 aTanV = accel.xy - dirWV * dot(accel.xy, dirWV);
                    float kW21 = outsideImg21 ? 1.0 : smoothstep(0.75, 0.35, mW21);
                    accel.xy = mix(accel.xy,
                                   dirWV * (maxSpdF * 6.0) + aTanV * 0.3,
                                   kW21);
                }
            }
            // === #1992(风主#9109) 越域目标回返: 目标驱动, 替代硬位钳 ===
            // 出域鱼的目标=域内最近点(0.9×余量), seek行为转向回域; 回域后
            // 航点系统自然接管。mode3洄游恒向穿越/展台豁免; mask场景mode2
            // 的xy由水面域承载(只回z), 同旧位钳豁免语义。
            // #2032(风主钦定"航点决策的深度抑制去除干净"): z(水深)越域判定
            // /回返=生物网格全域(格1..62外才回返) — 旧按boundsExtF(0.4×缩放
            // /发射盒z带)判z越域=单鱼巡游深度钉死中部~40%根因(wpZhabit全域
            // 抽取的航点z被本块目标改写抵消); xy仍按活动域(游动域语义保留)。
            if(fishModeF != 3 && !schoolShow){
                float zCnG = (uBioGridMin.z + uBioGridMax.z) * 0.5;
                float halfZG = max((uBioGridMax.z - uBioGridMin.z) * 0.5, 1.0);
                if(diskWp > 0.5){
                    vec2 relDR = pos.xy - boundsCnF.xy;
                    float rlDR = length(relDR);
                    if(rlDR > diskWp * 0.98){
                        vec2 inDR = (rlDR > 1.0) ? relDR / rlDR : vec2(1.0, 0.0);
                        // #2032: z保持鱼当前深度(旧=boundsCnF.z拉回域心=圆盘
                        // 模式深度抑制), 盘外只回xy盘
                        targetF = vec3(boundsCnF.xy + inDR * diskWp * 0.90, pos.z);
                    }
                } else {
                    vec3 relBR = pos - boundsCnF;
                    vec3 limBR = boundsExtF * 0.98;
                    bool maskXYR = (fishModeF == 2 && inWaterF);
                    bool outBR = (!maskXYR && (abs(relBR.x) > limBR.x
                                              || abs(relBR.y) > limBR.y))
                              || abs(pos.z - zCnG) > halfZG;
                    if(outBR){
                        vec3 tgtTR = clamp(relBR, -limBR * 0.90, limBR * 0.90);
                        if(maskXYR) tgtTR.xy = relBR.xy;
                        targetF = boundsCnF + tgtTR;
                        // z回返目标=网格界内最近点(0.92余量, 保持深度)
                        targetF.z = clamp(pos.z, zCnG - halfZG * 0.92,
                                                zCnG + halfZG * 0.92);
                    }
                }
            }
            vec3 toTgtF = targetF - pos;
            float distF = length(toTgtF);
            // #1869(风主#8621"原地快速旋转/抖动")R2e/f: velDes与vel夹角余弦
            // — 大夹角(掉头中)时R2e减速转身+R2f豁免vmin。dump根因: 驱散交互
            // 高刚度seek(×3.2)+vmin钳(0.55maxSpd恒拉)=鱼被迫恒速小半径
            // (dump实测20px)螺旋打转280°+; 真实鱼掉头=先减速→转身→加速。
            float cosSeekF = 1.0;
            if(distF > 1.0 && maxSpdF > 1.0){
                // 夹角>~72°(cos<0.3)期望速度模长衰减至30~100%线性(cos=-0.5
                // →30%地板): 方向引导保留, 速度期望↓=自然减速入弯转身
                float vlBF = length(vel);
                // #9270(风主): 夺食全过程脱离群游 — attOn走单鱼arrive-seek
                // (夺食四阶段速度节奏: 冲刺/前冲/绕行0.45×慢速游/掉头减速)
                // #9272R2: 逃离(evtW)保持群游seek(头鱼带群, 成员跟随)
                if(isSchool && !attOn){
                    // #1955 v21b(风主#8989"出水鱼没有立刻回归"根治): 群游成员
                    // 出水→期望速度=**全速直指场最近深水点**(z=0) — 旧"锚速+
                    // 1.6×槽位恢复"=比例控制器, 近距槽位/慢锚期velDes仅6~22px/s
                    // =水外磨蹭(实测spd 6~8px/s, dTgt=14px也爬行); 水域约束优先
                    // 于编队, 全速直线回归(maxSpdF已由v19g抬到≥120pxS), 入水后
                    // 槽位恢复自动归队。场查询=水cell中心, 方向恒有效。
                    vec3 velDesF;
                    if(outWF21){
                        vec2 dwR21 = waterFieldAt(pos.xy, true);
                        float dwL21 = max(length(dwR21 - pos.xy), 1.0);
                        velDesF = vec3((dwR21 - pos.xy) / dwL21, 0.0) * maxSpdF;
                    } else {
                        // 群: 移动编队控制 — 期望速度=锚速+槽位恢复项(比例1.6/s);
                        // 成员速度匹配锚点=随群整体游动, 限幅1.12×巡航(短暂超速追槽)
                        // #1790R4(风主#8402"驱散不分群/单鱼"): 群/单鱼统一目标偏转
                        // (mixCap块对所有鱼同构); 群的整体鼠标响应由锚点导向块
                        // 承载(吸引=锚滑向鼠标=以鼠标为中心的团; 驱散=锚保持
                        // 1.5R外=整群让位), 成员不再有交互期特殊分支。
                        if(fishSteerW > 0.001 && fishSteerOrbit > 1.5){
                            velDesF = anchorVelF + toTgtF * 1.6;
                        } else {
                            // 到了点也不把期望速度写成 0, 否则整群被刹在下限上.
                            vec3 dirSeek = (distF > 1.0) ? (toTgtF / distF)
                                         : ((length(anchorVelF) > 1.0) ? normalize(anchorVelF)
                                                                       : vec3(0.0));
                            velDesF = dirSeek * paceSp;
                        }
                    }
                    float capF = (fishSteerW > 0.001 && fishSteerOrbit > 1.5)
                               ? maxSpdF * 1.12 : max(paceSp, 1.0);
                    float vdLenF = length(velDesF);
                    if(vdLenF > capF) velDesF *= capF / vdLenF;
                    // #2032(风主钦定"不应该有任何轴向偏好或压制"): 旧#1909R3
                    // 垂直分量限幅35%巡航(非交互期)整体删除 — 期望速度3D各向
                    // 同性, 深度变化与水平变化同权; 总速上限capF已保证速度预算
                    // 不超支(槽位z恢复的分量也在capF内竞争, 无预算独占)。
                    if(length(velDesF) > 1.0){
                        turnAim3D = normalize(velDesF);
                        turnAimOn = true;
                    }
                    if(vlBF > 1.0 && vdLenF > 1.0){
                        cosSeekF = dot(velDesF, vel) / (vlBF * vdLenF);
                        // #9201: 掉头减速折扣仅吸引语义(回转抢食减速入弯) —
                        // 驱离=逃命, 掉头期期望速度全额(#1873R9g掉头不减速
                        // 延伸): 旧驱离掉头期velDes砍到30%≈当前巡航速=零加速,
                        // 掉头完成后才向2.1×maxSpdF起步, 0.3s达速不达标根因
                        if(cosSeekF < 0.3 && fishSteerW > 0.001
                           && fishSteerOrbit > 1.5)
                            velDesF *= 0.30 + 0.70 * clamp((cosSeekF + 0.5) / 0.8, 0.0, 1.0);
                    }
                    accel += (velDesF - vel) * alignKF;
                } else {
                    // 单鱼: arrive-seek (近目标35%减速盘旋)
                    // #1993: arrive减速带统一120pxS固定(内置鱼群原语义;
                    // 原#8854R11鱼缸O3带随R14双轨删除)
                    float arrRF = 120.0 * pxS;
                    vec3 seekDirF = toTgtF / distF;
                    // #1955 v21b: 出水鱼arrive减速豁免 — 近距目标0.35×减速=
                    // 岸边低速徘徊; 出水期期望速度恒满档(maxSpdF≥120pxS),
                    // 入水后恢复正常arrive语义。
                    // #1967 R23: nearTgtF(钳制妥协点/延伸后仍贴身<240pxS)
                    // 同豁免 — 妥协点不是目的地(到达后走廊换新目标), arrive
                    // 减速盘旋=金枪减速到0.35×不动/贴边徘徊/驱离卡住三症状
                    // 根因; 豁免后恒速巡游/逃离, 快速摆尾由turnSeekF跟随。
                    float arriveF = (outWF21 || nearTgtF) ? 1.0
                                       : smoothstep(0.0, arrRF, distF);
                    float paceF = (fishSteerW > 0.001)
                                ? (0.35 + 0.65 * arriveF) : 1.0;
                    // #2033: 状态机③绕行相=慢速游(extra3.y>2.5, 期望速度钳
                    // 0.45× — 减速转弯绕鼠标慢速游2~3秒)
                    if(fishSteerW > 0.001 && p.extra3.y > 2.5)
                        paceF = min(paceF, 0.45);
                    vec3 velDesiredF = seekDirF * ((fishSteerW > 0.001)
                                      ? maxSpdF * paceF : paceSp);
                    float vdLenBF = length(velDesiredF);
                    if(vlBF > 1.0 && vdLenBF > 1.0){
                        cosSeekF = dot(velDesiredF, vel) / (vlBF * vdLenBF);
                        if(cosSeekF < 0.3 && fishSteerW > 0.001){
                            // #1871: 掉头减速下限按交互回转权重插值 — 非交互
                            // 巡游掉头0.30(#1869 减速入弯转身)。
                            // #8854R11(风主#8857钦定夺食时序"超越3~8身长后
                            // 减速转向掉头"): 吸引回转段0.30→0.45 — 旧0.85
                            // "C-start不减速"+vmin地板=高速小半径绕掠过点
                            // =原地疯狂旋转; 减速掉头=慢速大弧转身(位置上
                            // 不再高速绕圈), 对准后orbA→0加速冲回鼠标。
                            // #9201: 驱离(fishSteerOrbit<1.5)=逃命掉头不减速
                            // (loKF=1.0全额期望速度; 600px远点大半径无小半径
                            // 绕圈风险) — 旧驱离orbit∈[0,1.5)落mix(0.30,0.45)
                            // 同款减速=逃离0.3s达速不达标根因之一
                            float loKF = (fishSteerW > 0.001)
                                       ? (fishSteerOrbit > 1.5
                                          ? mix(0.30, 0.45, fishSteerOrbit - 2.0)
                                          : 1.0)
                                       : 0.30;
                            velDesiredF *= loKF + (1.0 - loKF)
                                         * clamp((cosSeekF + 0.5) / 0.8, 0.0, 1.0);
                        }
                    }
                    accel += (velDesiredF - vel) * alignKF;
                    if(length(velDesiredF) > 1.0){
                        turnAim3D = normalize(velDesiredF);
                        turnAimOn = true;
                    }
                }
                // #1873R10: turnSeekF=行为级掉头甩尾激励 — cosSeekF(vel·velDes
                // 归一)直通: 掉头107°+开始激励(cos=0.30), 180°满档(cos=-0.55
                // 饱和); ×速度信任门(0.35~0.55巡航)。
                // ★#9161: 信任基准cruiseBaseF(强化前巡航, L2458定义) — 旧门
                // 比vl/maxSpdF在交互期被maxSpdF×(1+1.2w)≈2.2稀释(vl≈0.9×
                // 巡航→比值0.41→信任仅30%), C-start初期爆发被磨平; 非交互期
                // cruiseBaseF≡maxSpdF零变化。
                turnSeekF = smoothstep(0.30, -0.55, cosSeekF)
                          * smoothstep(0.35, 0.55, vlBF / cruiseBaseF);
            }

            // 单鱼微扰fbm3每帧噪声力已删除(#9167风主: 方向变化必须行为/目标
            // 驱动, 禁止每帧噪声) — 旧块以30×activity×pxS噪声力持续注入accel,
            // 巡航鱼方向≈43°/s持续摆动源; #9106速度门/#1992只是治标。游动
            // 有机感由航点系统承载(bioStepWp随机偏转±20~72°+2~10格步进+
            // wpZhabit带重抽+3~6s窗口), 群游本就零扰动力。

            // #9231(风主"转向原因只能是航点变化"): 水面mask软推(力级转向)已删
            // — 边界/水域规避由航点决策承载(bioStepWp避边2格/出水域落选/越界
            // 截断至界内)。

            // === 软推回水(积分前力语义): 岸上鱼向水内推+向岸动量阻尼 ===
            // 门控场景级(inWaterF=false的出水鱼同样回推); mode3豁免
            {
                float landChkH = (fishModeF==3 && !schoolShow)
                               ? 1.0 : waterAt3(pos.xy);
                if(uWaterMaskActive > 0.5 && !schoolShow && landChkH < 0.5){
                    vec2 eH = vec2(2.0, 0.0);
                    float gxH = waterAt3(pos.xy + eH) - waterAt3(pos.xy - eH);
                    float gyH = waterAt3(pos.xy + eH.yx) - waterAt3(pos.xy - eH.yx);
                    vec2 nInH = vec2(gxH, gyH);
                    if(dot(nInH, nInH) < 1e-10){
                        // 梯度退化(深陆0区): 指向最近水点; 无水场→流浪者消散
                        if(waterFieldOk()){
                            nInH = waterFieldAt(pos.xy, false) - pos.xy;
                        } else {
                            nInH = vec2(0.0);
                            life = min(life, 0.66);
                        }
                    }
                    if(dot(nInH, nInH) > 1e-12){
                        nInH = normalize(nInH);
                        float vnH = dot(vel.xy, nInH);
                        accel.xy += nInH * 400.0;
                        if(vnH < 0.0) accel.xy += nInH * (-vnH) * 5.0;
                    }
                }
            }
            // === 生物网格行为力(积分前): 逃离/追击/群游追赶, 全力驱动 ===
            if(uBioGrid.x > 0.5 && !fishStatic && length(vel) > 1.0){
                if(bioThreatD < 1e8){
                    float urgN = clamp(1.0 - bioThreatD / max(2.0 * bioThreatLen, 1.0),
                                       0.0, 1.0);
                    if(urgN > 0.001){
                        // #9231(风主): 逃离/躲避=事件驱动**新航点决策**(最高速度
                        // 挡位×固定2秒, 方向=远离威胁, 见航点决策块) — 力级转向
                        // 删除; 仅保留panic状态标记(渲染摆尾/姿态/强化消费)。
                        p.extra2.y = clamp(max(p.extra2.y, urgN), 0.0, 0.98);
                        // #2033(风主#9267): 小鱼加速逃离后10秒内不再夺食
                        // (块首L2246门消费 — 吸引fishSteerW清零)
                        if(urgN > 0.5) p.extra2.x = time + 10.0;
                    }
                } else if(bioMySlots >= 4 && bioPreyD < 2.0 * bioMyLen){
                    float r8PrevN = p.extra3.w;
                    bool coolN = (r8PrevN < -1.0) && (time + r8PrevN < 6.0);
                    if(!coolN && r8PrevN > 0.0 && time - r8PrevN > 2.0){
                        p.extra3.w = -time;
                        coolN = true;
                    }
                    if(!coolN){
                        p.extra3.w = time;
                        accel += normalize(bioPreyDir) * max(maxSpdF, 60.0) * 2.5;
                    }
                }
            }
            // 群游追赶力(方向部分; 模带匹配在积分后)
            // #9270: attOn夺食期跳过 — schoolHeadPos/anchorVelF未维护(群游
            // 决策链已旁路), 朝其加速=朝原点假目标拉扯
            // #9272R2: 逃离(evtW)保持群游(成员追头鱼, 群不散)
            if(isSchool && !attOn && life > 0.7 && schoolPace > 1.0){
                if(schoolAmHead){
                    float sHdL = length(vel);
                    if(sHdL <= 1.0 && length(anchorVelF) > 1.0)
                        accel += normalize(anchorVelF) * schoolPace * 2.0;
                } else {
                    float sNowF = length(vel);
                    if(sNowF < schoolFloor && bioThreatD >= 1e8){
                        // #9277(风主): 追赶方向=头鱼航点(群去向汇合点;
                        // 旧=头鱼当前位置追移动靶); evtW/schoolHeadWp
                        // 无效时回退头鱼当前位置
                        vec2 dirL = (dot(schoolHeadWp.xy, schoolHeadWp.xy) > 1.0)
                                  ? schoolHeadWp.xy - pos.xy
                                  : schoolHeadPos.xy - pos.xy;
                        if(!schoolHaveHead || length(dirL) < 8.0 * pxS){
                            if(length(schoolHeadVel.xy) > 1.0) dirL = schoolHeadVel.xy;
                            else if(length(vel.xy) > 0.5) dirL = vel.xy;
                            else dirL = anchorVelF.xy;
                        }
                        if(length(dirL) > 0.5)
                            accel += vec3(normalize(dirL), 0.0) * schoolPace * 2.0;
                    } else if(sNowF <= 0.5 && length(anchorVelF) > 1.0){
                        accel += normalize(anchorVelF) * schoolPace * 2.0;
                    }
                }
            }

            // idle悬停阻尼(渐停, 方向保持)
            if(fishSteerW <= 0.001 && !isSchool && paceSp < 1.0 && !fishStatic)
                accel -= vel * 8.0;

            // === 游动力二次积分 (飞鸟/昆虫同构) ===
            // #1778R8x(风主#8366"抖动没修好"): mode3消亡鱼(life<0.66)
            // **力拦截** — flightAccelF替换为速度指数衰减(4/s, 0.3s冻结),
            // 覆盖seek/wander/分离/槽位全部力源(单点拦截); 消亡鱼静止
            // 渐隐(⊥)或滑行渐隐(∥), 恒速钳/下限钳已另行豁免
            // #1800: 洄游群(fsv9)经fishModeF同享(旧仅真实mode3=parity缺口)
            vec3 flightAccelF = accel - basicAccelF;
            if(fishModeF==3 && !schoolShow && life < 0.66){
                flightAccelF = -vel * 4.0;
            }
            // === 转弯检测(3D): 速度方向变化=转弯, 与视角/轴向无关 ===
            // 积分前的速度方向: 本帧全部力造成的净转向共用一个角速度上限.
            vec3 velDir0F = vec3(0.0);
            bool velDirOkF = length(vel) > 1.0;
            float spd0F = velDirOkF ? length(vel) : 0.0;
            if(velDirOkF) velDir0F = normalize(vel);
            vel += flightAccelF * dt;
            pos += flightAccelF * dt * dt * 0.5;
             // 角速度与实际游速成正比: 6×(v/慢游基准) — 巡航速π掉头约0.5s,
             // 慢鱼更慢(弧度建立时间与游速匹配; 原2π=0.2s急转变嫌太快).
             // 转弯本身要求至少慢游速度, idle 鱼先提速再转, 不原地转.
             // ★#9161 C-start爆发转向: 行为急转需求(turnSeekF=velDes与vel
             // 大夹角, 行为目标级)时ω上限摆脱"∝当前速度"耦合 — w.jpg实测
             // 大掉头120°需0.78~0.92s(旧3×vl/slowRef=155°/s钳制精确吻合),
             // 钦定0.2s强力摆尾急转; 真实鱼C-start stage1(20~60ms)全身
             // S形发力ω可达2000°/s+, 不依赖前进速度。
             // ★#2029(风主#9236): 全鱼转弯速度×2(耗时减半) — ①常规上限
             // 3→6×(v/slowRef); ②C-start地板3+13=16rad/s(0.2s转180°)→
             // 6+26=32rad/s(0.1s转180°); 掉头完成cosSeekF>0.30→激励归零
             // →ω自然回落。摆尾/身体弯曲自动跟随: turnSeekF→beatE快充
             // τ0.055s+turnOmega→bendTgtB(κ=ω/v随ω×2自动加倍), 既有链路
             // 零新增。
             if(velDirOkF && length(vel) > 1.0){
                 float slowRef = max(baseNow * 1.5 * wobSp, 1.0);
                 float vl = length(vel);
                 float wMax = 6.0 * vl / slowRef;             // #2029: 3→6 转弯速度×2
                 wMax = max(wMax, 6.0 + 26.0 * turnSeekF);   // #2029: 16→32rad/s(180°掉头0.2s→0.1s)
                vec3 vn = vel / vl;
                // 3D航向变化: 轴=axisW(模=sin dAng), 角=dAng∈[0,π]
                vec3 axisW = cross(velDir0F, vn);
                float dAng = atan(length(axisW),
                                  clamp(dot(velDir0F, vn), -1.0, 1.0));
                // 反向奇异兜底: v0≈-v1时axisW→0, 取与世界天顶(z, #1993统一)
                // 垂直方向兜底
                if(dot(axisW, axisW) < 1e-10 && dAng > 1.0){
                    axisW = cross(velDir0F, vec3(0,0,1));
                    if(dot(axisW, axisW) < 1e-10) axisW = vec3(1,0,0);
                }
                float ang = 0.0;
                if(turnAimOn){
                    // 与期望航向的3D夹角(turnPhase判定): 符号取与axisW同侧
                    vec3 crsA = cross(vn, turnAim3D);
                    float angA = atan(length(crsA),
                                      clamp(dot(vn, turnAim3D), -1.0, 1.0));
                    ang = (dot(crsA, axisW) >= 0.0) ? angA : -angA;
                }
                // 转向率随剩余角差衰减(接近对准减速, 防过冲回摆S形)
                wMax *= mix(0.35, 1.0, smoothstep(0.05, 0.50, abs(ang)));
                float lim = wMax * dt;
                // 弯曲激励: 实际执行角位移在行为平面法线(z)的投影/dt(带符号)。
                // 纯俯仰(上浮/下潜)投影恒0=不弯; 水面转弯全额; 直线穿越恒0。
                float execK = min(1.0, lim / max(dAng, 1e-4));
                turnOmegaF = axisW.z * execK / max(dt, 1e-4);
                // 掉头提速仅水平转弯生效(非水平=纯俯仰/深度往返不提速)
                if(turnAimOn && abs(ang) > 0.35 && vl < slowRef
                   && (paceSp > 1.0 || fishSteerW > 0.001)
                   && abs(turnOmegaF) > 0.25)
                    vl = slowRef;
                // 转弯中不减速: 对向分力先抵掉的速度补回来, 走等速弧线.
                if(abs(ang) > 0.20) vl = max(vl, spd0F);
                // 限幅: 超出ω上限时把速度方向绕axisW旋转回lim (Rodrigues)
                if(dAng > lim && dot(axisW, axisW) > 1e-12){
                    vec3 axN = normalize(axisW);
                    float ca = cos(lim), sa = sin(lim);
                    vn = velDir0F * ca + cross(axN, velDir0F) * sa
                       + axN * dot(axN, velDir0F) * (1.0 - ca);
                }
                vel = vn * vl;
                float absAng = abs(ang);
                float startA = p.extra3.z;
                if(startA < 0.0 || startA > 3.2) startA = 0.0;
                if(absAng < 0.20 && startA < 0.20){
                    startA = 0.0;
                    turnPhase = -1.0;
                } else {
                    if(startA < 0.12 || absAng > startA + 0.25)
                        startA = absAng;
                    turnPhase = clamp(1.0 - absAng / max(startA, 0.12), 0.0, 1.0);
                    if(absAng < 0.06){
                        turnPhase = 1.0;
                        startA = 0.0;
                    }
                }
                p.extra3.z = startA;
            }

            // 速度上限 (散开冲量临时boost) + 巡航速度下限 (活鱼不停滞)
            {
                // #1778R8o(风主#8366"点击驱离效果微弱, 参考飞鸟"): 恢复mode3
                // 鼠标boost且系数0.6→1.0=飞鸟同款×2 — R8n误禁boost致点击
                // 驱离只剩转向无加速(效果微弱); "越来越快"根因(槽位恢复渐涨
                // +软推+6.4绕过cap)已另行根治, boost是0.5s瞬发冲量非渐涨源
                float scatterBoostF = clamp(uMouse.w * 2.0, 0.0, 1.0);
                float maxSpdEffF = max(maxSpdF * (1.0 + scatterBoostF), paceSp);
                float spd3F = length(vel);
                // #1790R3: 交互期上限钳**下行软化** — 吸引穿掠→回转段切换
                // 速度目标骤降, 硬钳一帧急刹=瞬移观感; 10/s指数逼近自然减速
                // 入弧。上行钳(防速度渐涨)与非交互期硬钳语义不变。
                if(spd3F > maxSpdEffF){
                    float kCapF = (fishSteerW > 0.001) ? min(1.0, 10.0 * dt) : 1.0;
                    vel *= mix(1.0, maxSpdEffF / spd3F, kCapF);
                }
                // 巡航下限: 群成员0.55(移动编队下槽位跟踪不减速停悬);
                // maxSpdF=0(vfxF=0特写)时下限同为0 → 与上限钳0不冲突
                // #1778R8w(风主#8366"垂直阻挡淡出变疯狂抖动"): 下限钳豁免
                // 消亡中鱼(life<0.7) — ⊥冻结鱼在blur带0.5±翻转, 0.55侧帧
                // 被下限钳唤醒vmin=24px/s, 0.45侧帧再冻结=速度0↔24振荡+
                // 位置两侧抖动根因; 消亡鱼应静止渐隐(⊥)或滑行渐隐(∥)
                // #1909R3(风主#8824"群游效果微弱"): 群成员vmin跟随锚速 —
                // 旧0.55×巡航恒生效: 慢锚期(锚16px/s)成员被迫43~54px/s不停
                // 冲过槽位往返=编队松散嗡嗡作响; 新地板=max(28%巡航, 1.15×
                // 锚速): 群快成员快(移动编队), 群停成员随停(槽位轨道自转维持
                // 活性, 饵球差速旋转=饵球活着); 单鱼0.45原语义不变。
                float vminF = isSchool
                    ? max(maxSpdF * 0.08, length(anchorVelF) * 0.85)
                    : maxSpdF * 0.45;
                // #1873R11(风主"快速鱼任何时候都应该快速, 慢下来就会死"):
                // ram ventilation — 远洋速游鱼(巡航≥115px/s@1080: 蓝枪150/
                // 黄鳍135/蓝旗140/鲣128/银鲨122)呼吸依赖持续游动, 无悬停
                // 行为 → 巡游下限0.72×maxSpd; 慢速鱼0.45悬停巡游语义保持。
                if(fishCruiseF > 115.0) vminF = max(vminF, maxSpdF * 0.72);
                // #1873R9g(风主钦定终版): **掉头一律不减速+大幅摆尾** —
                // vmin恒生效(旧cosSeekF<0.25急转豁免/"减速转身本能"注释
                // 已废, 与钦定对抗): 掉头=速度保持+快速转向(yaw ω上限)+
                // beatE满档大幅摆尾(C-start甩尾), 逃离目标600px远点保证
                // 大半径弧线(无小半径原地螺旋回归风险——旧#8621原地转圈
                // 根因是seek小半径对抗, 已由逃离行为状态机根治)。
                // 豁免仅保留: 消亡鱼(life<0.7)与特写(maxSpdF=0)。
                // #1909R3(风主#8824"小鱼群群游效果微弱"续): 群成员vmin改按
                // 【锚系水平速度】兜底 — 旧按总速length(vel): z速大时(垂直
                // 限幅前258px/s)总速恒过阈=水平面停滞无兜底=俯视成员呆立。
                // 群: 水平分量<地板→只放大水平分量(z保持)。
                // #1967 R24(根因1修复): 单鱼同构改水平分量兜底 — z深度带
                // 重抽→z速大→总速恒过阈=xy停滞无兜底(8620实测19/60卡住,
                // alignDeg 77~103°=yaw⊥3D速度实锤); 水平分量<地板→只放大
                // 水平分量(z保持), z振荡不再掩盖xy停滞。
                // #2032(风主钦定"不应该有任何轴向偏好或压制"): 下限钳改3D
                // 总速地板(方向不变, 纯垂直游同样保活) — 旧#1909R3/#1967R24
                // 水平分量地板(hSpdF<vmin只放大vel.xy)=水平轴向偏好: z全域
                // 漫游后垂直游被强拉水平分量=深度变化的水平陪衬压制。
                if(maxSpdF > 1.0 && life > 0.7){
                    float spdVF = length(vel);
                    if(spdVF < vminF && spdVF > 0.01)
                        vel *= min(vminF / spdVF, 1.25);
                }
                // 非鼠标: 速度停在当前档. 分离不能再往上抬.
                // #9201: 捕食威胁期(bioThreatD<1e8)豁免下行钳 — 威胁逃离
                // 全速(模带地板maxSpdF承载), 旧钳paceSp把威胁逃离压回巡航速
                if(fishSteerW <= 0.001 && bioThreatD >= 1e8 && !isSchool){
                    if(paceSp < 1.0){
                        // idle残余模钳(渐停阻尼在积分前; 方向保留)
                        float sCr = length(vel);
                        if(sCr > 2.0 * pxS) vel *= (2.0 * pxS) / sCr;
                    }
                    else {
                        float sCr = length(vel);
                        if(sCr > paceSp) vel *= paceSp / sCr;
                    }
                }
                if(isSchool && fishSteerW <= 0.001 && bioThreatD >= 1e8){
                    float sCr = length(vel);
                    if(sCr > max(paceSp, 1.0)) vel *= paceSp / sCr;
                }
                // 头鱼先锁巡游速度, 后面朝向跟这个速度走.
                // #9201: 逃离期(鼠标驱离/捕食威胁)豁免模锁 — 模锁双向钳到
                // schoolPace≈0.9maxSpdF, 头鱼被恒压回巡航速=逃离0.3s达速
                // 不达标头号根因; 逃离期头鱼速度由行为力承载(E1驱离velDes
                // 全额+seek刚度, dt守卫钳0.85仍一步85%)
                // #9279: schoolPace已统一(去wobSp)=头鱼恒群速
                if(schoolAmHead && life > 0.7 && schoolPace > 1.0
                   && fishSteerW <= 0.001 && bioThreatD >= 1e8){
                    float sHd = length(vel);
                    if(sHd > 1.0)
                        vel *= schoolPace / sHd;
                    else if(length(anchorVelF) > 1.0)
                        vel = normalize(anchorVelF) * schoolPace;
                }
            }

            // #1790R4(风主#8403"行为驱动, 禁止硬改位置/速度"): 旧C-start逃逸块
            // (速度矢量直转+幅度硬提升)已整体删除 — 100ms级摆尾转向+加速由
            // 行为强化块唯一承载: 刚度×(1+9w)(τ≈40~70ms全转)+期望速度
            // ×(1+1.2w)(seek比例控制器=力, 合法行为驱动); 转身中途惯性减速≈
            // ln2/τ≈25~35ms=真实鱼类C-start急停急转节律。

            // #1992(风主#9109"禁止硬编码改写位置"): 域盒保险位钳(1.15×硬钳
            // pos)已删除 — 越域由上游"越域目标回返"(目标驱动)+航点前视提前
            // 转向承载, 位置变化全部走速度积分。

            // #1778R9: 硬投影块删除 — 触碰∥/⊥分流功能已并入上游统一
            // 状态机(R9三态); 本块位置在cap/积分之后属架构倒挂(速度修改
            // 绕过cap=多层补丁相互覆盖的结构性根因)。


            // 软推回水/威胁/捕食方向修正已移积分前(力语义)

            // === 3D航向状态机 (飞鸟同构: yaw=atan(-vx,-vz)) ===
            // #1778R8n(风主#8366"逆风侧游动速度越来越快"根治): mode3恒速
            // 行进钳放在**所有速度修改源之后**(cap块/硬投影/软推+6.4每帧/
            // R8h加速度) — 实测群形成期meanSpd 40→55渐涨(槽位恢复+分离力
            // 随密度增强)+cap后软推恒定+6.4超速绕过cap; 洄游=严格恒速巡游
            // (生物学正确), maxSpdF=0(vfxF=0特写)不钳。
            // #1778R8x(风主#8366"换姿势疯狂抖动"): 恒速钳**豁免消亡鱼**
            // (life<0.7) — ⊥冻结鱼(vel=0)下帧seek加速到2px/s→恒速钳直接
            // 拉满55px/s→飞出→再撞岸再冻结=抖动换姿势根因; 消亡鱼速度
            // 由冻结(⊥)或滑行(∥)语义决定, 严禁拉起
            if(fishModeF==3 && !schoolShow && maxSpdF > 1.0 && life > 0.7){
                float spd3mF = length(vel);
                if(spd3mF > 1.0) vel *= maxSpdF / spd3mF;
            }
            // 头≡3D速度的水平方向; VS侧pitch=atan(vy,|vxz|)补垂直 → 头≡3D速度。
            // 分量EMA仅作平滑中间量, 权威朝向yawVel用角度最短弧直接平滑;
            // 大角差(>45°)立即贴合(头必须跟速度), 小角差快速平滑;
            // 门限随巡航速度缩放 — 慢鱼(鲸15px/s)巡游时trust不全冻结
            {
                // #1909R3(风主#8824/#8825): trust门水平速度按【锚系水平面】取模 —
                // 旧spdHF=length(vel.xz)是平视锚(0°)的水平面; 锚90°(内置鱼,俯视
                // 水面)的水平面=屏幕xy! R2b锚角化时漏改 → 垂直/斜向游动鱼
                // spdHF≈0 → trust=0 → yaw冻结在出生值 = 头-运动方向失配残留+
                // heading-first后"出生统一方向冲边缘钉死"的直接根因之一。
                float spdHF = length(vel.xy);
                // #1873R7(#8806风主"鱼群/鱼缸都有原地朝向疯狂跳变"彻查):
                // 旧门限min(15pxS,0.55maxSpd)/min(35pxS,1.15maxSpd)=绝对像素值
                // (4K下30~70px/s)恰落速度噪声带 — 行为力平衡残余使vel方向
                // 帧间翻转, yawRaw=atan(-vx,az)满程噪声角以trustF²权重进EMA
                // =朝向疯狂抖动(非行为驱动违规: 瞬时速度噪声≠转向决策)。
                // #1909R3改写: heading-first(#8824头≡运动方向按构造)后速度噪声
                // 不再旋转路径(投影钉到heading, 转向只走EMA+ω物理钳) — 门限
                // 降为噪声地板(6~20pxS)仅滤近停抖动, 巡航全程快速转向(旧35%
                // 巡航以下trust→0=转向冻结, 是"宁可错过鼠标也不把头转向鼠标"
                // 的转向瓶颈); trust²降单次(EMA τ0.13s+ω钳已双重滤噪)。
                float thrLoF = 6.0 * pxS;
                float thrHiF = 20.0 * pxS;
                float trustF = smoothstep(thrLoF, thrHiF, spdHF);
                float yawCurF = yawVel;
                // #1873R7c(左右晃动回归修正): R7b的emaCF=cos(yawVel)每帧从
                // 当前yaw重置→EMA丧失历史记忆(EMA状态=历史yawRaw向量和,
                // 必须跨帧持久)→yawRaw噪声无平均直接进yaw=左右疯狂晃动。
                // 恢复原版: emaCF/emaSF持久槽=base+12/base+11(yaw EMA专用,
                // 槽位已被占→pitch EMA无槽可用, 俯仰改VS端vy死区方案R7d)。
                float emaCF = pitchVel, emaSF = rollVel;
                yawCurF = mod(yawCurF + 3.14159265, 6.2831853) - 3.14159265;
                if(trustF > 0.001){
                    // #1802(风主#8416"出生后几秒平移"根治): 头≡**屏幕**运动方向 —
                    // 渲染是伪3D(pos.xy=屏幕, camPitch只转mesh姿态不转位置投影):
                    // 俯视下头屏幕投影=(-sinYaw·cosP, cosYaw·cosP), 其y分量∝-vz
                    // 而屏幕移动y分量=vy → yaw吃vz时vz≠0即侧身平移(出生z扰动大
                    // =出生后数秒平移; 稳态锚点z波/槽位z带持续注入vz)。按视角把
                    // yaw的z消费连续替换为y消费: 平视(|sinθ|=0)=atan(-vx,-vz)原
                    // 语义零变化; 纯俯视(sinθ=+1)=atan(-vx,vy)头恒贴屏幕运动;
                    // 纯仰视(sinθ=-1)=atan(-vx,-vy)(仰视头投影y'=-cosYaw·cosP)。
                    // 行为驱动: 只改朝向目标方向, 不动速度/位置。
                    // #1805(风主#8423"还会横着平移向上/向下"): mode3豁免废除 —
                    // 旧豁免保"俯视转纵深"(yaw吃vz), 但mode3 vy保底0.70使屏幕
                    // 纵向移动来自vy而z带钳反弹(R12)后vz≈0 → yaw=atan(-vx,~0)
                    // 水平头+纯vy垂直移动=侧身平移(违反行为驱动准则)。纵深语义
                    // 由pitch(全3D速度)承载; 头≡屏幕运动全部模式统一。
                    // (kPitF已在本块顶部#1909R3锚系水平面处计算, 此处直接复用)
                    // 头朝向=速度方向. 不平滑、不限角速度, 避免头和位移分开.
                    float yawRawF = atan(-vel.x, vel.y);
                    float dF = yawRawF - yawCurF;
                    dF = mod(dF + 3.14159265, 6.2831853) - 3.14159265;
                    yawStepF = dF;
                    turnNavF = clamp(abs(dF) / 0.8, 0.0, 1.0);
                    yawCurF = yawRawF;
                    // ★#9163: emaCF/emaSF(yawEMA槽)=真角度EMA(τ≈0.18s, 最短弧)
                    // — 旧逐帧直写cos/sin(yawRaw)使槽≡当帧vel方向, vel水平方向
                    // 瞬变(数值噪声/阀门剪分量/水平过零投影放大)同帧透传=
                    // VS低速头保持门(F5)锚点失效(混合门跟着跳)。EMA滤高频瞬变,
                    // 真实转向(C-start 0.2s级)以τ跟随不滞后观感; 高速渲染头
                    // 仍≡vel(VS conf=1纯yawRaw), EMA仅低速/深潜带生效。
                    // 步进率×trustF: 低速带(6~20pxS渐变)EMA同步冻结 — 实测
                    // hspd≈12pxS鱼trust=0.5时EMA满速5.5/s转动, VS头=EMA主导
                    // (confA≈0.1)=头以280°/s跳变的漏网通道。
                    float emaYawF = atan(emaSF, emaCF);
                    float dYawEF = mod(yawRawF - emaYawF + 3.14159265,
                                       6.2831853) - 3.14159265;
                    emaYawF += dYawEF * min(1.0, dt * 5.5) * trustF;
                    emaCF = cos(emaYawF);
                    emaSF = sin(emaYawF);
                }
                yawVel = yawCurF;
                pitchVel = emaCF;
                rollVel  = emaSF;
            }

            // 速度方向只由行为目标决定. 朝向跟速度, 不把速度钉回朝向.
            // #1873R7d: 旧"pitch=0.0清零"删除 — 它在尾摆beatE EMA之前执行,
            // 把EMA基线(上帧beatE)清零 → EMA退化为beatTgt×dt×2.2≈恒0.05,
            // 摆尾幅度与速度完全脱钩(恒底幅微摆)。rotation.y出生即0
            // (cs_emit case6无initPitch), 鱼块内heading不再写此槽
            // (heading pitch由VS从vel计算) → 清零本就无对象, 删除后
            // EMA从槽值跨帧正确衔接。
        }

        // === 尾摆渲染接口 (鱼mesh消费, 飞鸟无此): swimPhase相位 + beatE能量 ===
        // 相位频率×速度比kinC(慢游慢摆/冲刺快摆); beatE=kinC×(1+转弯响应) —
        // VS摆幅包络: 静止近收鳍, 巡航全幅, 急转/冲刺大幅摆尾
        {
            // #1784物种表: 小鱼3.0/大鱼1.8/锦鲤1.4/鲑鱼2.0/群5-9对应成员
            float swimHzF = (fsv==0) ? 3.0 : (fsv==1) ? 1.8
                          : (fsv==2||fsv==3) ? 1.4 : (fsv==4) ? 2.0
                          : (fsv==5) ? 3.2 : (fsv==6) ? 2.2 : (fsv==7) ? 1.5
                          : (fsv==8) ? 2.2 : 2.0;
            {
                int emIdPh = int(p.extra.y);
                if(emIdPh >= 0 && emIdPh < uEmitterWindCount)
                    if(emitters[emIdPh].extraParams.z > 0.5)
                        swimHzF = emitters[emIdPh].velParams.w;   // vfxA尾摆频率override
            }
            // #1873R11: 鱼缸物种尾摆频率(hook通道) — 与VS effHzV/FS sk1.x
            // 同源(旧CS恒fsv9表2.0Hz, 三端脱钩: 金龙标定1.6/蓝枪2.6/柠檬鲨
            // 1.3全被2.0覆盖)
            if(fishHzF > 0.01) swimHzF = fishHzF;
            // #1778R6(风主#8346-1"鱼不摆尾"根治): 速度度量length(vel.xz)→
            // length(vel) — 平视(viewCos=1)下mode3逆353°风行进几乎全在vel.y
            // (xz≈0.13×spd), kinC=pow(0.12,0.75)≈0.2 → beatE≈0.2 → 摆幅包络
            // ≈0.08=肉眼不摆尾。尾摆频率∝全速度(生物正确), 改全速度量:
            // 平视垂直行进/俯视纵深行进全速计入, 摆尾恒正常。
            float spdHsF = length(vel);
            // #1784物种巡航速度: 与maxSpd基线同源 {90,60,76,76,70,79,95,110,88,75}
            // #1869(风主): fsv5小鱼速度×0.66 → vCr同步缩放, kinC速度比/摆频
            // 节律不变(摆幅衰减另由VS端sway承担, 频率保持灵动)
            // #2019(风主#9150): 锦鲤(fsv2/3/7)游速加倍 → vCr同步×2(38→76, 55→110)
            float vCrF = (fsv==0)?90.0:(fsv==1)?60.0:(fsv==2)?76.0:(fsv==3)?76.0:(fsv==4)?70.0
                       : (fsv==5)?79.0:(fsv==6)?95.0:(fsv==7)?110.0:(fsv==8)?88.0:75.0;
            // #1873R11(风主"大型鱼摆尾幅度、频率和游动速度完全不匹配"):
            // 鱼缸鱼vCr=注入巡航速度 — 恒75基准使神仙(26~34)kinC≈0.5摆幅
            // 频率双欠压、蓝枪(150)kinC顶格1.65包络饱和, 摆动节律与自身
            // 游速完全脱钩; 巡航基准=自身巡航速度 → 巡航kinC≈1(物种标定
            // sway满幅+标定频率), 冲刺增强/悬停减弱语义保序。
            if(fishCruiseF > 1.0) vCrF = fishCruiseF;
            float kinCF = clamp(pow(clamp(spdHsF / max(vCrF * pxS, 1.0), 0.12, 2.0), 0.75), 0.12, 1.65);
            // #1869(风主"转身必须伴随大幅度摆尾")R3: 摆尾频率/幅度与限幅后
            // 角速度解耦 — ①频率: 巡航kinC(慢游慢摆)∪机动满频1.05(掉头减速
            // kinC↓但机动加成拉起=真实鱼机动转身尾鳍全力拍水, 频率不随前进
            // 速度跌落; 静止/直线巡游turnNav=0零影响); ②幅度: beatE=
            // kinC+1.1×max(限幅后turnRF/2.2, 机动需求) — 转身全程(即使ω被
            // 物理上限钳慢)满档1.3×增强段大幅摆尾(0.8=满幅, >1=增强)。
            // #1873R10: 掉头激励合成turnBstF(残差turnNavF∪行为级turnSeekF)
            // — 真实C-start: 转身0.3~0.5s全程满档; 频率加成→满档×2.0×物种
            // 频率(swimPhase为连续累加器, 频率突增不产生相位跳变)。
            // #1873R13/R14: 甩尾激励=行为需求(turnNavF∪turnSeekF)×**转向
            // 执行率**(实际角速度/1.5+0.25启动保底) — 甩尾与转向互为因果,
            // seek慢/目标远时头慢转→激励低=空摆消失; 交互逃离/急转(ω满档)
            // →激励满=真甩尾保持。
            // #1873R17(#8774七改"莫名快速摆尾却不改向"): 执行率保底0.25→
            // 0.05 — ω=0(无转向)时激励=max(nav,seek)×0.25≈0.25×EMA残差
            // 噪声=直游/静止无端快摆根因; 5%保底仅维持极慢seek缓转的可见
            // 微摆。需求∪改加权: seek(行为级掉头)直通, nav(EMA目标残差,
            // 含航向微调噪声)×0.6降权 — 真实掉头seek满档主导不受影响。
            float turnExecF = clamp(abs(yawStepF) / max(dt, 1e-4) / 1.5
                                    + 0.05, 0.0, 1.0);
            float turnBstF = max(turnSeekF, turnNavF * 0.6) * turnExecF;
            // 总频率钳6Hz(60fps下每帧<36°相位步进, 小鱼4.6Hz物种×2.0机动
            // 加成=9.2Hz闪烁; 钳后全物种视觉连续)
            // #1873R17(#8774七改"摆尾频率与游动速度必须匹配"): 机动频率
            // 加成2.0→1.6 — 真实鱼急转频增≤1.6×, 旧2.0×与速度脱钩过强。
            float hzEffF = min(max(kinCF, turnBstF * 1.6),
                               6.0 / max(swimHzF, 0.5));
            p.extra.w = mod(p.extra.w + 6.2831853 * swimHzF * hzEffF
                            * mix(0.85, 1.15, fract(seed*0.031)) * dt, 6.2831853);
            if(fishStatic){
                pitch = 0.30;   // 特写悬停轻摆
            } else {
                // #1873R15: turnEffF=turnBstF(需求∪执行率) — 删除瞬时
                // turnRF(|yawStep|/dt)项: yaw EMA目标噪声尖峰直接进beatTgt=
                // 单帧甩尾爆发(空摆残留根因); 执行率(clamp(ω/1.5+0.25))已
                // 承载ω语义且经需求项门控, 噪声不再直通。
                float turnEffF = turnBstF;
                // #1873R7(#8774复检"背鳍/尾鳍摆动跳变"根治): beatE自EMA低通 —
                // 旧版瞬时值直接写槽: kinCF=速度噪声直接进包络(VS envT/foldT),
                // 低速带(噪声/速度比大)beatET呼吸→整鱼摆幅帧间忽大忽小=摆动
                // 跳变观感。beatE是肌肉能量=慢变量(生物 semantics), τ≈0.45s
                // 指数趋近: 噪声滤除+C-start转身0.4s内63%发力渐强(自然)
                // +转身结束渐止。rotation.y槽自读自写(pitch初值=本帧旧值)。
                // #1873R10(风主#8808"掉头必须大幅摆尾"): EMA改**不对称** —
                // 上升τ≈0.055s(dt×18): 真实C-start stage1仅20~60ms全身发力,
                // 旧对称τ=0.45s把0.3~0.5s掉头全程的能量爬坡磨成弱摆(甩尾
                // 疲软根因#2); 下降τ≈0.45s渐止保持(R7防跳变语义不变)。
                // R10b(#8774二改"周期性突兀跳变"防御): 上升率按机动需求
                // turnBstF插值(2.2→18.0) — 巡航速度噪声带(kinC呼吸)走慢EMA
                // τ=0.45s(R7语义完整保留), 仅真实机动(turnSeekF>0)才爆发
                // 快充, 速度噪声永不透传=跳变零回归。
                // ★#2029(风主#9236): 9.0→18.0 — 转弯速度×2(180°掉头0.2s→
                // 0.1s)配套: 摆尾能量爬坡τ0.11→0.055s同步减半, 急转全程
                // 满能量大幅摆尾; 慢道2.2/噪声防御语义不变。
                float beatTgtF = clamp(kinCF + 1.1 * turnEffF, 0.0, 1.9);
                float kBeatF = (beatTgtF > pitch)
                             ? min(1.0, dt * mix(2.2, 18.0, turnBstF))
                             : min(1.0, dt * 2.2);
                pitch = pitch + (beatTgtF - pitch) * kBeatF;
            }
            // #1873R8(#8806"疯狂点头"+#8807"身体水平不俯仰"双解): **pitch EMA
            // 状态机**——俯仰与yaw同构获得时间常数(风主"yaw有2s冷却pitch为何
            // 没有"架构质问的正解): 目标=平滑速度的垂直分量(头≡游向, 行为
            // 驱动), τ≈0.4s惯性(高频vy噪声±30px/s滤除=点头灭; 行为级上浮
            // 下潜0.4s渐变跟随=自然抬头/低头)。
            // 状态槽: base+18(typeColor.z)编码=pitchEMA-4.0 ∈[-5.05,-2.95]
            // 恒<0 → VS L1806 hue<0本色守卫不受扰(鱼缸colorHue=-1本色语义
            // 保留); 该槽出生后CS不再写(hue是出生快照), v5起hue消费走
            // vColor链(VS/FS均不读本槽调制颜色) — 鱼域确认空闲。
            // 守卫: 仅本色/已编码(<-0.5)的鱼启用(用户自定义色hue≥0的鱼
            // 不碰槽=色相语义保留, 代价=该类鱼俯仰恒水平)。
            // R12(风主"贴图又乱了"): 鱼缸动态鱼(aliasP)**恒编码** — 发射器
            // paramHue=0.0(sidecar实测)使出生typeColor.z=0, 旧守卫<-0.5
            // 永拒编码+VS误入hue≥0染色分支=整鱼错色灾难; aliasP域hue槽
            // 已被R8正式征用(VS端配套恒本色守卫), 首帧编码后自愈。
            // ★#8774v38b(风主"鱼群继承昆虫, 应该原生支持自定义颜色"): R12
            // 无条件恒编码把**合法用户色相**([0,360))也覆盖 → 昆虫同源自定义
            // 色(z=hue+sat)1帧后失效(VS端[167,203)硬排除band-aid同步废除)。
            // 根治: hueHoldB=槽值为合法用户色相域 → 让位(色相语义保留, R8
            // 原注释已认可俯仰恒水平代价); 其余值(本色-1/已编码<-0.5/R12防御
            // 域)恒编码自愈 — 域判定取代无条件侵占, 零槽冲突。
            // ★#8774v39: 上界<360→<361 — 编码值floor(hue)+sat(≤0.99)在hue=
            // 360端点(RPC emitters.add可传360≡0红)时=360.xx, 旧上界误判出域
            // →pitchEMA覆盖=自定义色失效; pitchEMA编码域[-5.05,-2.95]与[0,361)
            // 无交集, 放宽零冲突。
            bool hueHoldB = (p.typeColor.z >= 0.0 && p.typeColor.z < 361.0);
            if(p.typeColor.z < -0.5 || (aliasP && !hueHoldB)){
                float upE = vel.z;
                float plE = length(vel.xy);
                float pitchPrevE = p.typeColor.z + 4.0;   // 解码(首帧-4+4=0)
                float pitchTgtE = atan(upE, max(plE, 1.0));
                // 低速信任门(总速): 悬停期俯仰目标锁零; 机动(总速高)满信任。
                // 门限锚当前期望速度maxSpdF(此处已含pxS/idle缩放/activityF/
                // 交互地板, 与L3677 banking trust同构)而非裸巡航 — idle缓游
                // (25%巡航)的垂直机动同样满信任, 真悬停(v→0)仍锁零。
                // ★#9163: 信任门全鱼生效 — 旧(fishCruiseF>1.0)?:1.0使内置鱼
                // 门恒旁路, 低速vz残值直进俯仰(w.jpg底部带实测82次/12s俯仰
                // 跳变, spd=1.7px/s鱼dp=0.6rad); max(maxSpdF,1)防vfxF=0特写
                // 平滑带退化。交互期maxSpdF抬高门限=鱼速高无感, idle锁零。
                pitchTgtE *= smoothstep(0.12 * max(maxSpdF, 1.0),
                                        0.35 * max(maxSpdF, 1.0), length(vel));
                // 俯仰EMA不对称: 大变化(垂直机动启停)快充τ≈0.15s, 小变化
                // (悬停噪声)慢充τ≈0.4s — 机动瞬态不滞后, 噪声照滤。
                float kPitE2 = (abs(pitchTgtE - pitchPrevE) > 0.15) ? 6.7 : 2.5;
                if(fishSteerW > 0.001 && fishSteerOrbit < 1.5)
                    kPitE2 = max(kPitE2, 16.0);
                pitchPrevE += (pitchTgtE - pitchPrevE) * min(1.0, dt * kPitE2);
                pitchPrevE = clamp(pitchPrevE, -1.30, 1.30);
                // R8c: 软死区校准(风主"只会完全水平活动"纠正) — R8b死区(3.4°~
                // 10.3°)过宽把行为级俯仰也灭了。EMA后残余噪声(±30px/s高频
                // 经τ0.4s低通)≈0.9° → 死区(1.1°,4.6°)只灭噪声级残余;
                // vy=30px/s真实垂直机动pitch=8.5°满幅表达(身体跟随俯仰)。
                pitchPrevE *= smoothstep(0.02, 0.08, abs(pitchPrevE));
                p.typeColor.z = pitchPrevE - 4.0;          // 编码回槽
            }
        }
        // #1873 鱼缸: Lua注入钩子 — 行为扩展入口(打斗/追逐/躲避/觅食等
        // 群间与个体级行为力)。位置=内置seek/banking/尾摆接口全部完成后、
        // type==6块收尾前: accel可追加行为力, roll/pitch(beatE)/yawVel可覆盖,
        // pos/vel只读(积分在下写回块)。作用域: 全部鱼块局部(maxSpdF/targetF/
        // anchorF/boundsCnF/boundsExtF/fsv/fvidx CS侧=shapeParam/flockSeed/
        // fishSteerW/fishMouseAttract/pxS/time/dt/seed/emitters SSBO/pos/vel/
        // accel/roll/pitch/yawVel/yawStepF)。
        // @LUA_INJECT:cs_fish_behavior

        // === 转弯弯曲: 体轴弧角=κ×体长(κ=角速度/游速), EMA时间常数∝体长
        // 通过时间(与游速匹配); turnPhase角度门+软死区滤慢速方向噪声 ===
        {
            float dtB = max(dt, 1e-3);
            float vB = length(vel);
            float swimB = smoothstep(0.15, 0.35, vB / max(maxSpdF, 1.0));
            float ageB = p.extra3.x;
            if(ageB >= 0.0){
                ageB = min(ageB + dtB, 3.0);
                p.extra3.x = ageB;
            } else {
                ageB = 1.0;
            }
            float ageK = smoothstep(0.25, 0.70, ageB);
            float lenB = (fishBioLenF > 1.0) ? fishBioLenF : bioMyLen;
            float bendTgtB = 0.0;
            if(turnPhase >= 0.0 && abs(turnOmegaF) > 1e-3 && vB > 1.0){
                // 体轴弧角=κ×体长(带符号), 尾滞后方向由连续κ符号承载
                float bendEqB = turnOmegaF * lenB / vB;
                float ampB = clamp(-bendEqB, -0.95, 0.95);
                float deadB = smoothstep(0.05, 0.18, abs(ampB));   // 软死区滤残噪
                bendTgtB = ampB * deadB * swimB * ageK;
                // 掉头后半程大幅摆尾激励(beatE地板)
                if(turnPhase >= 0.5)
                    pitch = max(pitch, 1.25 + 0.4 * min(abs(bendEqB), 1.5));
            }
            // 建立时间τ=0.35×体长通过时间; 回正略快(肌肉回弹)。下限0.18s:
            // #9106"到达最大弯曲弧度时间太短"— 慢速小鱼τ不劣化到帧级
            float tauB = clamp(0.35 * lenB / max(vB, 1.0), 0.18, 0.55);
            if(abs(bendTgtB) < abs(roll)) tauB *= 0.8;
            roll = roll + (bendTgtB - roll) * (1.0 - exp(-dtB / tauB));
        }
        // 方向修正已移积分前; 此处为槽位维护与模带匹配

        // === #1915+#8832+#1929 生物网格槽位维护 — 槽位化占用 + 移动约束 + 增量迁移 ===
        // 需求#8831: 粒子移动不得进入槽位已满的立方格; 移动后把自身id+关键信息
        // (体型/种类=info槽)从旧格子槽位迁移到新格子槽位。
        // 需求#1929: 每鱼最多2格(头尾两点pos±fwd×0.30len, 同格去重), 每格占
        // nSlot槽(1~4, 按实际渲染全长bioShapeOf映射 — total=round(len/格对角线)
        // 钳1..8, ≤1为1格1槽否则2格×ceil(total/2)); 体长用fishBioLenF精确渲染
        // 全长(动态类型注入), 大鱼多槽表达体积=同格余量骤减形成空间威慑。
        // 协议: ①格集不变=无操作 ②跨格=claimSet全或无(每格占满nSlot槽, 保留
        // 重叠旧格己方槽)成功后释放不再覆盖的旧格槽。③空槽不足=不得进入(滑行
        // /回退, 速度保留, 分离力疏散后下帧自解)。④整体出域=释放全部槽位转
        // 自由态; 单点出域=该点不占格。
        // 首帧占位失败(出生堆积)的新生儿=gridless(计数bioGridless): 出生拒绝
        // (cs_emit覆盖格空槽不足重投)+分离力疏散后自动补位。
        if(uBioGrid.x > 0.5 && !fishStatic){
            uint pidBg = idx + 1u;
            // #1929: 精确渲染全长优先(动态类型注入通道); 内置鱼回退扫描块的
            // 近似链(spScale×1.75)
            float lenBg = (fishBioLenF > 0.0) ? fishBioLenF : bioMyLen;
            // #1929R3: info带hunt位(bit15) — scan端邻居零成本读取"大鱼是否
            // 捕食中"(小鱼eat三重判定数据源); condT<0=hunt触发态
            if(isSchool && life > 0.7 && schoolPace > 1.0){
                // #9201+#9215(风主重申禁硬改位置/方向): 逃离期头鱼**模锁豁免**
                // (不硬压回巡航速; 逃离加速唯一承载=行为力: E1驱离velDes全额
                // +seek刚度, 低帧率下alignKF×dt守卫钳0.85仍一步85%达标) —
                // 成员仅保留落群判定豁免与既有模带匹配(方向保留, #9167审查
                // 留用机制), 不扩大硬改作用域
                // #9270(风主): 夺食(attOn)同豁免 — 吸引全过程脱离群游,
                // 速度节奏由夺食arrive-seek唯一承载(③绕行慢速不被模带
                // 拉回schoolPace, 落群标记不误触发)
                bool fleeOn = (fishSteerW > 0.001 && fishSteerOrbit < 1.5)
                              || bioThreatD < 1e8 || attOn;
                if(schoolAmHead){
                    schoolJoin = true;
                    if(!fleeOn){
                        float sHd2 = length(vel);
                        if(sHd2 > 1.0)
                            vel *= schoolPace / sHd2;   // 模锁(方向保留; #9279已统一)
                    }
                } else {
                    float sNow = length(vel);
                    float fleeSp = (bioThreatD < 1e8) ? max(paceSp, schoolPace) : schoolPace;
                    if(sNow < schoolFloor && !fleeOn){
                        // 落群标记(追赶力在积分前); 逃离期不落群防误标记
                        schoolJoin = false;
                    } else if(sNow > 0.5 && sNow < fleeSp){
                        vel *= fleeSp / sNow;       // 模带匹配(方向保留)
                    } else if(sNow > fleeSp * 1.05 && !fleeOn){
                        // #9280(风主): 过快余速压回群速(事件冲刺残留
                        // 2.2×maxSpdF在回归群游后立即归位; 5%死带防抖)
                        vel *= fleeSp / sNow;
                    }
                }
            }
            // ★#9163/#9167: 旧"cruiseLock钉头+yawEMA无门直写+pitchEMA直写+
            // xz平面bank覆盖"块整体删除 — 四处直写绕过heading-first状态机
            // (trust门6~20pxS低速冻结)与pitchEMA状态机(τEMA+信任门):
            // ①cruiseLock直写yawVel=cruiseYaw: 换航点(3~6s窗口, 实测跳变
            //   与窗口精确吻合)朝向瞬跳100~176°, 朝向硬改违反#9167行为驱动;
            // ②else支vel.xy>1.0pxS即直写: 低速噪声方向进EMA(lat槽污染);
            // ③pitchEMA直写atan(vz): 绕过τ0.4s EMA=俯仰跳变源;
            // ④atan(-vx,-vz)是平视时代(xz水平面)残留, 世界系水平面=xy。
            // 删除后heading-first(L4878块)唯一权威: yawVel/lat槽EMA=xy平面
            // 速度方向, 低速冻结保持; 渲染头≡vel(VS直取)随ω钳平滑转向,
            // 换点=行为目标变化→seek+ω(含C-start爆发)自然急转, 零瞬跳。
            uint packBg = bioPackInfo(lenBg, bioSpecies, condT < 0.0, schoolJoin);
            int nSlotBg, nCellT;
            bioShapeOf(lenBg, nCellT, nSlotBg);
            // 体轴朝向: heading-first后头≡运动方向; 低速fallback +x
            vec3 fwdBg = (length(vel) > 1.0) ? normalize(vel) : vec3(1.0, 0.0, 0.0);
            uint cellsBg[BIO_SEGS];
            int  nBg = 0;
            if(!bioCoverCells(pos, fwdBg, lenBg, cellsBg, nBg)){
                // 整体出域: 释放全部槽位 (域外自由态: 回域后重新占位)
                bioReleaseOwner(pidBg, idx);
            } else {
                // 读旧owner格集(撕裂自愈: 与ids不一致的槽在release时CAS no-op)
                uint oldBg[BIO_SEGS];
                int  nOldBg = 0;
                for(int k = 0; k < BIO_SEGS; k++){
                    uint ow = bioOwnerN[idx * uint(BIO_SEGS) + uint(k)];
                    if(ow != 0u && nOldBg < BIO_SEGS){
                        // 同格多槽去重(旧表逐槽记录, 格集比对只需格号)
                        uint cO = (ow - 1u) >> 2;
                        bool dupO = false;
                        for(int q = 0; q < nOldBg; q++)
                            if(oldBg[q] == cO){ dupO = true; break; }
                        if(!dupO) oldBg[nOldBg++] = cO;
                    }
                }
                // 格集diff(双向)+槽数匹配(#1929: 大小滑条实时变化→nSlot动态,
                // 格集不变但槽数≠期望也需迁移): 新集中有旧集没有的格(需claim)
                // 或 旧集中有新集没有的格(收缩需释放多余槽 — 漏掉会槽位泄漏)
                // → 需迁移
                int wantBg = nSlotBg * nBg;
                int haveBg = 0;
                for(int k = 0; k < BIO_SEGS; k++)
                    if(bioOwnerN[idx * uint(BIO_SEGS) + uint(k)] != 0u) haveBg++;
                bool needMig = (nOldBg == 0) || (haveBg != wantBg);
                for(int i = 0; i < nBg && !needMig; i++){
                    bool inOld = false;
                    for(int k = 0; k < nOldBg; k++)
                        if(oldBg[k] == cellsBg[i]){ inOld = true; break; }
                    if(!inOld) needMig = true;
                }
                for(int k = 0; k < nOldBg && !needMig; k++){
                    bool inNew = false;
                    for(int i = 0; i < nBg; i++)
                        if(cellsBg[i] == oldBg[k]){ inNew = true; break; }
                    if(!inNew) needMig = true;
                }
                if(!needMig){
                    // 格集与槽数均不变: 槽位与info不动 (体长/物种静态)
                } else {
                    uint ownBg[BIO_SEGS];
                    int  nOwnBg = 0;
                    if(bioClaimSet(cellsBg, nBg, nSlotBg, pidBg, packBg, ownBg, nOwnBg)){
                        // 迁移成功: 释放旧owner中所有不在own集的槽(弃格槽+同格
                        // 多余槽), 写新owner表
                        for(int k = 0; k < BIO_SEGS; k++){
                            uint ow = bioOwnerN[idx * uint(BIO_SEGS) + uint(k)];
                            if(ow == 0u) continue;
                            bool keep = false;
                            for(int i = 0; i < nOwnBg; i++)
                                if(ownBg[i] == ow){ keep = true; break; }
                            if(!keep) bioRelease((ow - 1u) >> 2, int((ow - 1u) & 3u), pidBg);
                        }
                        for(int i = 0; i < nOwnBg; i++)
                            bioOwnerN[idx * uint(BIO_SEGS) + uint(i)] = ownBg[i];
                        for(int i = nOwnBg; i < BIO_SEGS; i++)
                            bioOwnerN[idx * uint(BIO_SEGS) + uint(i)] = 0u;
                        atomicMax(bioSlotsPeak, uint(nSlotBg * nBg));
                    } else if(nOldBg == 0){
                        // gridless占位失败: 新生儿/回域鱼(满格堆积, 出生重投+疏散自愈)
                        atomicAdd(bioGridless, 1u);
                    } else {
                        // 这一帧的游动已经加进 pos. 进不去新格就退回游动前, 槽位仍在那里.
                        vec3 posSafeF = posBegF - velStep * dt;
                        bool slidBg = false;
                        for(int axBg = 0; axBg < 3 && !slidBg; axBg++){
                            vec3 candBg = pos;
                            if(axBg == 0)      candBg.x = posSafeF.x;
                            else if(axBg == 1) candBg.y = posSafeF.y;
                            else               candBg.z = posSafeF.z;
                            uint cTry[BIO_SEGS];
                            int  nTry;
                            if(bioCoverCells(candBg, fwdBg, lenBg, cTry, nTry)){
                                uint ownTry[BIO_SEGS];
                                int  nOwnTry = 0;
                                if(bioClaimSet(cTry, nTry, nSlotBg, pidBg, packBg,
                                               ownTry, nOwnTry)){
                                    for(int k = 0; k < BIO_SEGS; k++){
                                        uint ow = bioOwnerN[idx * uint(BIO_SEGS) + uint(k)];
                                        if(ow == 0u) continue;
                                        bool keep = false;
                                        for(int i = 0; i < nOwnTry; i++)
                                            if(ownTry[i] == ow){ keep = true; break; }
                                        if(!keep) bioRelease((ow - 1u) >> 2, int((ow - 1u) & 3u), pidBg);
                                    }
                                    for(int i = 0; i < nOwnTry; i++)
                                        bioOwnerN[idx * uint(BIO_SEGS) + uint(i)] = ownTry[i];
                                    for(int i = nOwnTry; i < BIO_SEGS; i++)
                                        bioOwnerN[idx * uint(BIO_SEGS) + uint(i)] = 0u;
                                    pos = candBg;
                                    slidBg = true;
                                    atomicMax(bioSlotsPeak, uint(nSlotBg * nTry));
                                }
                            }
                        }
                        if(!slidBg){
                            pos = posSafeF;
                            // ★#9275(风主): 头鱼位移完全被拒(三轴滑行全败
                            // =满格死锁; 此时速度向量仍被模锁/模带匹配拉高,
                            // 速度模长解散检测恒失效=圈边对冲方格堆积
                            // "卡住且不解散"根因) → 当场解散鱼群:
                            // 清头鱼槽+3秒组群冷却, 各自巡游疏散后重组。
                            if(schoolAmHead && disbandSlot >= 0){
                                atomicMax(schoolDisband, uint(time + 3.0));
                                atomicCompSwap(schoolHeads[disbandSlot], disbandCurH, 0u);
                                schoolAmHead = false;
                                schoolJoin = false;
                            }
                            // ★#9275b: 满格死锁自救 — 全回退=三轴滑行全败,
                            // 沿原方向继续撞墙无意义(解散后自巡游也一样撞)。
                            // 6轴向邻格扫描取空槽最多的方向, 航点改到该向
                            // 3格处(行为驱动: 只改航点不硬改速度/方向),
                            // 下帧朝空旷向迁移成功=逐步疏散; 全堵死(6邻全
                            // 满)时不动, 等外围腾格后本门自解。
                            if(bioInGrid){
                                ivec3 ccB9 = ivec3(int(myCellBg & 63u),
                                                   int((myCellBg >> 6u) & 63u),
                                                   int((myCellBg >> 12u) & 63u));
                                int bestFree9 = 0;
                                ivec3 bestDir9 = ivec3(0);
                                for(int a9 = 0; a9 < 6; a9++){
                                    ivec3 n9 = ccB9 + ((a9 == 0) ? ivec3( 1, 0, 0)
                                                     : (a9 == 1) ? ivec3(-1, 0, 0)
                                                     : (a9 == 2) ? ivec3( 0, 1, 0)
                                                     : (a9 == 3) ? ivec3( 0,-1, 0)
                                                     : (a9 == 4) ? ivec3( 0, 0, 1)
                                                                 : ivec3( 0, 0,-1));
                                    if(any(lessThan(n9, ivec3(0)))
                                       || any(greaterThanEqual(n9, ivec3(BIO_DIM))))
                                        continue;
                                    uint ci9 = uint(n9.x) + 64u * (uint(n9.y) + 64u * uint(n9.z));
                                    uvec4 ids9 = bioCells[ci9].ids;
                                    int free9 = 0;
                                    for(int s9 = 0; s9 < 4; s9++)
                                        if(ids9[s9] == 0u) free9++;
                                    if(free9 > bestFree9){
                                        bestFree9 = free9;
                                        bestDir9 = n9 - ccB9;
                                    }
                                }
                                if(bestDir9 != ivec3(0)){
                                    ivec3 wp9 = clamp(ccB9 + bestDir9 * 3,
                                                      ivec3(1), ivec3(62));
                                    p.extra3.x = -(float(wp9.x + 64 * (wp9.y + 64 * wp9.z)) + 1.0);
                                }
                            }
                        }
                    }
                }
            }
            // #1929R3: 统一info刷新 — hunt位(bit15)是动态状态(状态机每帧可
            // 翻转), 格集不变/迁移成功/滑行/回退时info都可能陈旧(claim只写
            // 新占槽)。遍历owner表对己方每槽直接重写(单写者=槽主, 无CAS需求;
            // 出域释放后owner已空=无操作)。
            for(int k = 0; k < BIO_SEGS; k++){
                uint owF = bioOwnerN[idx * uint(BIO_SEGS) + uint(k)];
                if(owF == 0u) continue;
                bioCells[(owF - 1u) >> 2].info[int((owF - 1u) & 3u)] = packBg;
            }
        }
        // #1929R3: 状态机计时槽写回(typeColor.w经L5654整结构落盘; bio网格
        // 关闭时preyVis恒false→condT=time自回idle态, 亦需写回保持一致)
        p.typeColor.w = condT;
        // #1955 v19d/f(风主#8983 100%水内): 水域单向阀 — ①水内鱼: 清除accel与
        // vel的**离水分量**(mask梯度反方向; 分离力/噪声把边界鱼推越岸线=出水
        // 主因; 速度级清除使水边界可入难出); ②水外鱼: 清除accel的**离水远去
        // 分量**(场最近深水点反方向; 出水鱼不再被分离力拖离, seek/软推必胜)。
        // 深水鱼梯度≈0不约束; 切向/向水全保留=沿岸滑行自然。
        if(uWaterMaskActive > 0.5 && !schoolShow && fishModeF != 3){
            if(waterAt3(pos.xy) >= 0.5){
                // v19j: 双尺度梯度 — 尖滩宽软边平台(0.5~0.8宽30px+)6px梯度≈0
                // =剪裁失效分离力照推(实测北岸滞留); 28px大尺度跨平台检出趋势
                vec2 eSD = vec2(6.0, 0.0);
                vec2 gInD = vec2(waterAt3(pos.xy + eSD) - waterAt3(pos.xy - eSD),
                                 waterAt3(pos.xy + eSD.yx) - waterAt3(pos.xy - eSD.yx));
                if(dot(gInD, gInD) <= 1e-6){
                    vec2 eS2 = vec2(28.0, 0.0);
                    gInD = vec2(waterAt3(pos.xy + eS2) - waterAt3(pos.xy - eS2),
                                waterAt3(pos.xy + eS2.yx) - waterAt3(pos.xy - eS2.yx));
                }
                if(dot(gInD, gInD) > 1e-6){
                    vec2 nOutD = -normalize(gInD);   // 指向岸(离水向)
                    float vOutD = dot(accel.xy, nOutD);
                    if(vOutD > 0.0) accel.xy -= nOutD * vOutD;
                    float vVoD = dot(vel.xy, nOutD);
                    if(vVoD > 0.0) vel.xy -= nOutD * vVoD;
                }
                // #1955 v21a(风主#8983/#8989 100%水内): 预测式越界拦截 — 下一帧
                // 预测位移(vel+accel·dt)·dt将出水时, 当帧剪除vel与accel的离水
                // 分量(**速度/加速度级=行为驱动**, 越界发生前拦截; 保留切向分量
                // =沿岸平滑滑行, 零位置回退零抖动)。上方梯度阀门在软边带平滑
                // 有效, 本拦截覆盖其梯度平带(6px/28px双尺度全0)漏剪与离散采样
                // gap — 逐帧检测, 数学上出水不可能(实测R1反弹5.8%根除)。
                if(waterFieldOk()){
                    vec2 dN21 = (vel.xy + accel.xy * dt) * dt;
                    if(dot(dN21, dN21) > 1e-6 && waterAt3(pos.xy + dN21) < 0.5){
                        vec2 pX21 = pos.xy + dN21;
                        vec2 wU21 = waterFieldAt(pX21, false) - pX21;
                        float wL21 = length(wU21);
                        if(wL21 > 1e-3){
                            wU21 /= wL21;    // 越界点→场最近水点(向水向)
                            float vX21 = dot(vel.xy, wU21);
                            if(vX21 < 0.0) vel.xy -= wU21 * vX21;
                            float aX21 = dot(accel.xy, wU21);
                            if(aX21 < 0.0) accel.xy -= wU21 * aX21;
                        }
                    }
                }
            } else if(waterFieldOk()){
                vec2 toWD = waterFieldAt(pos.xy, true) - pos.xy;
                float twD = length(toWD);
                if(twD > 1.0){
                    vec2 dirWD = toWD / twD;         // 向水(场最近深水点方向)
                    // v21a: 速度级"不再远离" — 清除vel离水远去分量, 出水鱼距水
                    // 单调不增(vel修改经存储落盘生效; accel回驱已由积分前
                    // v22b力级全替换承载 — 此处不再动accel, 避免覆盖v22b存力)。
                    float vVwD = dot(vel.xy, dirWD);
                    if(vVwD < 0.0) vel.xy -= dirWD * vVwD;
                }
            }
        }
    }


    // === v49: 昆虫3D飞行物理 — 目标驱动 + 物种特征 ===
    // 需求来源(消息#5518/5620): 
    //   目标驱动飞行! 目标随机且3-20秒变化! 不能原地转圈要绕圈转向!
    //   蝶/蜂/甲虫头部45°朝上朝向飞行方向! 蜻蜓/豆娘身体与xz平面平行!
    //   每种昆虫要符合其独特飞行特征! 不自转不随机翻转!
    //
    // 设计原理: 目标驱动为主(80%), 噪声微扰为辅(20%)
    //   主力 = seek力(朝目标) → 绕圈转向(不会原地转圈, 因为有速度惯性)
    //   辅力 = 微弱噪声(有机颤抖感, 不改变大方向)
    //   物种差异 = 速度/转弯率/翅膀升力/悬停倾向
    //
    // CRITICAL: 积分步骤(vel+=accel*dt)已在上方执行, 此处飞行力需要二次积分
    //           (vel += flightAccel*dt; pos += flightAccel*dt²/2)
    if(type==16u){
        vec3 basicAccel = accel;
        int isv = clamp(int(shapeParam + 0.5), 0, 9);
        float flapPhase = fract(seed * 0.013) * 6.2832;

        float speciesFreq[10] = float[10](
            7.0, 8.0, 9.0, 7.5, 14.0, 6.0, 28.0, 30.0, 6.5, 12.0
        );
        float baseFreq = speciesFreq[isv];
        // #1667: 翅膀频率 per-emitter (velParams.w=vfxA) — 多昆虫发射器不再互串;
        // 无归属(emId越界)回退 per-type uTypeBuoyancy[4].x (旧值)
        float vfxA = uTypeBuoyancy[4].x;
        {
            int emIdF = int(p.extra.y);
            if(emIdF >= 0 && emIdF < uEmitterWindCount){
                vfxA = emitters[emIdF].velParams.w;
            }
        }
        float freqMul = 0.3 + vfxA * 1.4;
        float wingFreq = baseFreq * freqMul;

        // === 每粒子独特参数 ===
        float activity = 0.5 + seedC * 1.0;  // 活跃度 0.5~1.5

        // === 物种飞行特征参数 ===
        // maxSpeed: 最大飞行速度(px/s) — 蜻蜓/豆娘最快, 甲虫最慢
        float maxSpeed;
        // seekForce: seek力度 — 决定转向快慢
        float seekForce;
        // flapLift: 翅膀拍动升力 — 蝶类大(漂浮), 蜻蜓小(高速)
        float flapLiftCoef;
        // hover: 悬停倾向 — 蜻蜓/豆娘高(定点悬停), 其他低
        float hoverTend;

        if(isv <= 3 || isv == 8 || isv == 9){
            // 蝶类(0-3,8,9): 慢速漂浮, 大幅拍翅升力, 螺旋蜿蜒
            maxSpeed = 120.0 + activity * 40.0;
            seekForce = 250.0;
            flapLiftCoef = 70.0;
            hoverTend = 0.0;
        } else if(isv == 4){
            // 蜜蜂: 中速zigzag采蜜, 高频拍翅, 有方向性
            maxSpeed = 180.0 + activity * 50.0;
            seekForce = 400.0;
            flapLiftCoef = 50.0;
            hoverTend = 0.1;
        } else if(isv == 5){
            // 甲虫: 笨重直线, 低速, 弱升力
            maxSpeed = 90.0 + activity * 30.0;
            seekForce = 200.0;
            flapLiftCoef = 30.0;
            hoverTend = 0.0;
        } else {
            // 蜻蜓/豆娘(6,7): 高速悬停+突发冲刺
            maxSpeed = 300.0 + activity * 80.0;
            seekForce = 500.0;
            flapLiftCoef = 35.0;
            hoverTend = 0.7;  // 强悬停倾向
        }

        // #1674: 飞行速度倍率 — per-emitter (emitParams.w=vfxF), 无归属回退 per-type uTypeBuoyancy[4].z
        // 1=各物种原生速度; 0=悬停; 乘 maxSpeed/seekForce/zigzag (悬停导向已含hoverTend)
        float flyMul = 1.0;
        {
            int emIdFly = int(p.extra.y);
            float vfxF = uTypeBuoyancy[4].z;
            if(emIdFly >= 0 && emIdFly < uEmitterWindCount){
                vfxF = emitters[emIdFly].emitParams.w;
            }
            flyMul = clamp(vfxF, 0.0, 3.0);
        }
        maxSpeed *= flyMul;
        seekForce *= flyMul;

        // === 目标驱动飞行 (核心!) ===
        // 目标用seed+floor(time/period)确定性生成, 3-20秒周期
        vec3 boundsCenter = (uBoundsMin.xyz + uBoundsMax.xyz) * 0.5;
        vec3 boundsExtent = (uBoundsMax.xyz - uBoundsMin.xyz) * 0.4;
        // #1696: 固定位置模式 — 飞行活动范围=位置+半径圆盘
        // #1699R9e(风主#8039): 半径==0 → 活动范围=全图 (不覆盖目标域, 目标=uBounds)
        int emitModeI = 0;
        {
            int emIdEI = int(p.extra.y);
            if(emIdEI >= 0 && emIdEI < uEmitterWindCount){
                emitModeI = int(emitters[emIdEI].extraParams.x + 0.5);
                if(emitModeI == 4){
                    // R17a: 全尺寸sizeDir(=出生盘半径) — 旧·0.5同鱼块"出生盘外圈
                    // 首帧被clamp拽回"单帧瞬移bug (轨迹实证164.6→94.5同源)
                    vec3 esz = emitters[emIdEI].sizeDir.xyz;
                    if(max(esz.x, max(esz.y, esz.z)) > 0.5){
                        boundsCenter = emitters[emIdEI].posShape.xyz;
                        boundsExtent = vec3(max(esz.x, 40.0),
                                            max(esz.y, 40.0),
                                            max(esz.z, 40.0));
                    }
                }
            }
        }
        float turnPeriod = 3.0 + fract(seed * 0.371) * 17.0;  // 3-20秒
        float cycleId = floor(time / turnPeriod + seed * 0.01);
        float ts1 = fract(sin(cycleId * 12.9898 + seed * 78.233) * 43758.5453);
        float ts2 = fract(sin(cycleId * 93.989 + seed * 15.781) * 16384.0);
        float ts3 = fract(sin(cycleId * 45.123 + seed * 31.717) * 8192.0);
        vec3 target = boundsCenter + vec3(
            (ts1 - 0.5) * 2.0 * boundsExtent.x,
            (ts2 - 0.5) * 2.0 * boundsExtent.y,
            (ts3 - 0.5) * 1.7 * boundsExtent.z  // Z范围扩大(1.7倍): 更多前后景深飞舞
        );

        // Seek: 朝目标方向施加力 (有速度惯性 → 自动绕圈转向, 不会原地转圈!)
        vec3 toTarget = target - pos;
        float distToTarget = length(toTarget);
        if(distToTarget > 1.0){
            vec3 seekDir = toTarget / distToTarget;
            // 距离>100px全力, 近距离减弱(到达减速)
            float distFactor = smoothstep(0.0, 100.0, distToTarget);
            accel += seekDir * seekForce * distFactor * massInv;
        }

        // === 翅膀拍动升力 ===
        // 蝶类(0-3,8,9): 高频sin产生浮动颠簸效果 (蝴蝶特有飞行姿态)
        // 其他物种(蜜蜂/甲虫/蜻蜓/豆娘): 常数升力, 平稳飞行不颠簸
        // 原因: 非蝶类wingFreq高(甲虫20Hz/蜜蜂30Hz), sin在60fps下严重走样
        //   导致力在帧间剧烈跳变→整个昆虫(含鞘翅)高频抖动
        float flapLift;
        if(isv <= 3 || isv >= 8){
            flapLift = max(0.0, sin(time * wingFreq + flapPhase)) * flapLiftCoef * massInv;
        } else {
            flapLift = flapLiftCoef * massInv * 0.5;  // 常数平均升力, 无振荡
        }
        accel.y += flapLift;

        // === 悬停倾向 (蜻蜓/豆娘) ===
        if(hoverTend > 0.01){
            // 把速度拉回零 → 定点悬停效果
            accel -= vel * hoverTend * 2.0 * massInv;
        }

        // === 有机微扰 (噪声, 占总体力的20%, 只增加自然感不改变大方向) ===
        float tF = time * (0.5 + seedA * 0.5);
        vec3 np = vec3(seed * 0.073, seed * 0.131, seed * 0.271);
        // 低频蜿蜒 (3-8秒周期, 幅度小)
        float wanderX = fbm3(np + vec3(tF * 0.2, 0, 0)) - 0.5;
        float wanderY = fbm3(np + vec3(0, tF * 0.2, 0)) - 0.5;
        float wanderZ = fbm3(np + vec3(0, 0, tF * 0.2)) - 0.5;
        float wanderStrength = 40.0 * activity * massInv;
        accel += vec3(wanderX, wanderY * 0.7, wanderZ * 0.9) * wanderStrength;

        // 蜜蜂(isv==4)特有: 中频zigzag (采蜜飞行标志)
        if(isv == 4){
            float zigzagT = time * (3.0 + seedB * 2.0);
            float zx = sin(zigzagT + seed * 10.0);
            float zy = cos(zigzagT * 1.3 + seed * 5.0);
            accel.xy += vec2(zx, zy) * 50.0 * activity * massInv * flyMul; // #1674: zigzag×飞行速度
        }

        // === 飞行力二次积分 ===
        vec3 flightAccel = accel - basicAccel;
        vel += flightAccel * dt;
        pos += flightAccel * dt * dt * 0.5;

        // 速度上限: per-species
        // #7851: 鼠标点击驱散速度加倍 — 散开冲量期间速度上限临时×2
        //   (scatter峰值0.5 → clamp(uMouse.w*2)=1 → maxSpeed×2), 随冲量衰减平滑回落
        {
            float scatterBoost = clamp(uMouse.w * 2.0, 0.0, 1.0);
            float maxSpeedEff = maxSpeed * (1.0 + scatterBoost);
            float spd3D = length(vel);
            if(spd3D > maxSpeedEff){ vel *= maxSpeedEff / spd3D; }
        }

        // #1696: 固定位置模式 — 钳在位置+半径圆盘内 (软约束: 目标圈已限制,
        // 此处仅兜底硬钳防wander/zigzag把昆虫带出圈外太远)
        if(emitModeI == 4){
            vec2 cLo = boundsCenter.xy - boundsExtent.xy;
            vec2 cHi = boundsCenter.xy + boundsExtent.xy;
            if(pos.x < cLo.x){ pos.x = cLo.x; vel.x = abs(vel.x); }
            if(pos.x > cHi.x){ pos.x = cHi.x; vel.x = -abs(vel.x); }
            if(pos.y < cLo.y){ pos.y = cLo.y; vel.y = abs(vel.y); }
            if(pos.y > cHi.y){ pos.y = cHi.y; vel.y = -abs(vel.y); }
        }

        // === #1668: 朝向yaw状态机 — 悬停自旋根治 (v5, 经数值仿真定稿) ===
        // 根因: VS曾用atan2(vel)逐帧定朝向; 悬停时vel并非≈0而是0~40px/s低频游走
        //   (wander微扰 vs hover拉回的稳态), 方向缓变旋转 → 朝向持续追踪游走 = 自旋。
        // 方案(5组仿真验证: 真实悬停力学10只×60s完美冻结0漂移):
        //   trust = smoothstep(50,90,水平速度) — 悬停谱上限40px/s → trust≡0 → 朝向完全冻结;
        //   真实巡航(>90px/s) → trust=1 全速追踪; 50~90 起飞/减速平滑过渡。
        //   方向先经EMA滤波(τ=0.12s)再最短弧追踪(12rad/s) → 急转无跳变(90°/s绕圈滞后<0.8rad)。
        // 存储: yawCur=持久化朝向(angVel.w); EMA分量复用昆虫恒0的槽位:
        //   emaC=pitchVel(angVel.x, 昆虫pitch恒0), emaS=rollVel(rotation.w, 昆虫rollVel恒0)。
        {
            float spdH = length(vel.xz);
            float yawCur = yawVel;        // 持久化当前朝向
            float emaC = pitchVel;        // angVel.x 复用: 速度方向EMA cos分量
            float emaS = rollVel;         // rotation.w 复用: 速度方向EMA sin分量
            yawCur = mod(yawCur + 3.14159265, 6.2831853) - 3.14159265;
            // 初始哨兵: 发射器写入0 → EMA(0,0)合法(首次trust>0时快速建立)
            float trust = smoothstep(50.0, 90.0, spdH);
            if(trust > 0.001){
                float yawRaw = atan(-vel.x, -vel.z); // 与VS同基准: 头(-Z)对齐vel
                float k = 1.0 - exp(-dt / 0.12);
                emaC += (cos(yawRaw) - emaC) * k;
                emaS += (sin(yawRaw) - emaS) * k;
                float yawTgt = atan(emaS, emaC);
                float d = yawTgt - yawCur;
                d = mod(d + 3.14159265, 6.2831853) - 3.14159265;  // 最短弧
                yawCur += d * min(1.0, 12.0 * dt) * trust;
                yawCur = mod(yawCur + 3.14159265, 6.2831853) - 3.14159265;
                // 归一化EMA防长期漂移
                float emaN = max(length(vec2(emaC, emaS)), 1e-4);
                emaC /= emaN; emaS /= emaN;
            }
            // trust=0(悬停): yaw/EMA全部保持 — 朝向冻结, 自旋根治
            yawVel = yawCur;
            pitchVel = emaC;
            rollVel = emaS;
        }

        // === Banking roll: 转弯倾斜 ===
        // 原理: 向心力方向倾斜 = 转弯内侧
        // 数据来源: vel.xy当前速度方向 vs 上一帧(近似用toTarget方向)
        {
            float bankFactor = 0.0;
            float spdXY2 = length(vel.xy);
            if(spdXY2 > 5.0 && distToTarget > 10.0){
                // #1668: 幅度乘trust(与朝向状态机同参 smoothstep(50,90)) —
                // 悬停时roll严格归0, 消除低速toTarget随机方向导致的banking噪声抖动
                vec2 vDir = vel.xy / spdXY2;
                vec2 tDir = toTarget.xy / max(distToTarget, 1.0);
                float cross = vDir.x * tDir.y - vDir.y * tDir.x;  // >0左转, <0右转
                float trust = smoothstep(50.0, 90.0, spdXY2);
                bankFactor = clamp(cross * 2.0, -0.35, 0.35) * trust;
            }
            // 蝶类叠加翅膀拍动摇摆 (甲虫isv==5除外: 鞘翅不振动, 笨重直线飞行)
            // #1668: 同样乘trust — 悬停时无摇摆(真实悬停昆虫翅膀高频但身体平稳)
            if(isv <= 3 || isv == 4 || isv >= 8){
                float spdF2 = smoothstep(50.0, 90.0, length(vel.xy));
                bankFactor += sin(time * wingFreq * 0.5 + flapPhase) * 0.06 * spdF2;
            }
            roll = bankFactor;
        }
        // pitch=0! heading的pitch由VS从vel计算
        // CS的pitch变量必须清零, 否则发射初始值导致随机翻转!
        pitch = 0.0;
    }

    // ================================================================
    // 旋转力矩 (v4: 大幅增强随机性和混乱度)
    // 加入随机方向突变: 每粒子不同频率+相位的噪声力矩
    // 目标: 每片叶子/花瓣都有独特的翻滚节奏, 时快时慢, 方向随机变化
    // ================================================================
    float flutterFreq = 2.0 + seedA * 3.0 + seedB * 2.0;
    float dynamicPress = speed * speed * 0.0002;
    float pitchNoise = perlin3D(vec3(seed*0.1, time*0.8, pos.y*0.008) + noiseOffset*0.01);
    float gustImpulse = perlin3D(vec3(seed*0.05, time*0.5, seed*0.3) + noiseOffset*0.02);

    float aeroTorquePitch = 0.0;
    float aeroTorqueRoll = 0.0;
    float aeroTorqueYaw = 0.0;
    // 贴地后禁止翻滚扭矩 (雪花等落地仍滚的根因)
    bool grounded = (pos.y <= uGround.x + 0.75);

    if(type<=1u) {
        // === 叶子/花瓣: 翻滚(tumbling) + 随机突变 ===
        float rotDir = pitchVel >= 0.0 ? 1.0 : -1.0;
        if(abs(pitchVel) < 0.1) rotDir = (sin(seed*10.0) >= 0.0) ? 1.0 : -1.0;

        if(aspect < 0.3) {
            // 细长叶(柳/竹): 钟摆式yaw摆动, 像旗帜飘动
            aeroTorqueYaw = sin(time * flutterFreq + seed*10.0) * 40.0
                          + pitchNoise * turbFactor * 30.0
                          + gustImpulse * 25.0;
            aeroTorquePitch = sin(time * flutterFreq * 0.7 + seed*5.0) * 15.0
                            + rotDir * dynamicPress * massInv * 0.3;
            aeroTorqueRoll = perlin3D(vec3(seed*0.3, time*0.5, pos.x*0.01)) * 12.0;
        } else {
            // 宽叶/中等叶: autorotation翻滚 + 阵风扰动
            aeroTorquePitch = rotDir * dynamicPress * massInv * 0.4
                            + sin(time * flutterFreq + seed*8.0) * 35.0
                            + pitchNoise * turbFactor * 25.0
                            + gustImpulse * 30.0; // 阵风冲击: 随机改变翻滚速度
            // yaw自旋 + 阵风
            aeroTorqueYaw = sin(time * 1.5 + seed*8.0) * 12.0
                          + gustImpulse * 8.0;
            aeroTorqueRoll = perlin3D(vec3(seed*0.2, time*0.4, pos.x*0.01)) * 12.0;
        }
    } else if(type==2u) {
        // 蒲公英: 极轻, 缓慢摇摆 + 阵风
        aeroTorquePitch = pitchNoise * turbFactor * 15.0 + sin(time*1.5+seed*5.0)*10.0
                        + gustImpulse * 12.0;
        aeroTorqueYaw = sin(time + seed*15.0) * 10.0 + gustImpulse * 8.0;
        aeroTorqueRoll = perlin3D(vec3(seed*0.2, time*0.3, pos.x*0.01)) * 8.0;
    } else if(type==3u) {
        // 纸片: 翻滚最明显 + 随机突变
        // #1815: per-variant倍率(variantParams, Lua可改):
        //   flutterMul×颤动频率 / tumbleMul×翻滚扭矩(整块) / yawSpin=追加自旋扭矩
        float flutP3 = flutterFreq * max(paperFA.x, 0.05);
        float rotDir = pitchVel >= 0.0 ? 1.0 : -1.0;
        if(abs(pitchVel) < 0.1) rotDir = (sin(seed*10.0) >= 0.0) ? 1.0 : -1.0;
        aeroTorquePitch = (rotDir * dynamicPress * massInv * 0.5
                        + sin(time * flutP3 * 1.5 + seed*8.0) * 45.0
                        + gustImpulse * 35.0) * max(paperFA.y, 0.05);
        aeroTorqueYaw = sin(time * 2.0 + seed*8.0) * 8.0 + paperFA.z * 30.0;
    // #1699: 鱼群(t6)姿态由游泳块+yaw状态机管理 — 删除旧雪花翻滚扭矩分支
    } else if(isFlat && !grounded) {
        // 其他扁平粒子: 随机旋转 + 阵风
        aeroTorquePitch = pitchNoise * turbFactor * 12.0 + gustImpulse * 15.0;
        aeroTorqueRoll = perlin3D(vec3(seed*0.2, time*0.3, pos.x*0.01)) * 8.0;
        aeroTorqueYaw = sin(time * 0.8 + seed*15.0) * 8.0;
    // #1699R3c 雪雹持续翻滚扭矩 — 旧emit随机初速会被0.5强阻尼1秒内衰减殆尽
    // (陨石翻滚中途"冻住"死板); 持续噪声扭矩+面板vfxF旋转倍率(windEnv.w)缩放:
    // hv0-3雪flake轻快摇曳 / hv4-5冰雹钝重滚落 / hv6-9陨石狂暴翻滚
    } else if(type==8u && !grounded) {
        // #1699R6h(风主: 删除flake的"旋转翻滚"参数消费) — flake自然轻快摇曳
        // (spinMul固定1.0, 不再受vfxF滑条控制; 冰雹/陨石保留vfxF倍率)
        float spinMul = 1.0;
        int emIdSm = int(p.extra.y);
        if(hvPhys >= 4u && emIdSm >= 0 && emIdSm < uEmitterWindCount)
            spinMul = clamp(emitters[emIdSm].windEnv.w, 0.0, 3.0);
        // #1699R7 姿态分化: 持续扭矩也按hv分级 — 陨铁狂暴9.5/熔岩核沉缓4.0/
        // 星尘轻摆2.5/焰星0.6(彗星弹道稳定, 头始终指向飞行方向)
        float spinBase = (hvPhys <= 3u) ? 11.0 : (hvPhys <= 5u ? 7.0
                        : (hvPhys==6u ? 9.5 : (hvPhys==7u ? 4.0 : (hvPhys==8u ? 2.5 : 0.6))));
        aeroTorquePitch = pitchNoise * turbFactor * spinBase * spinMul
                        + perlin3D(vec3(seed*0.13, time*0.41, pos.y*0.01)) * 5.0 * spinMul;
        aeroTorqueRoll = perlin3D(vec3(seed*0.2, time*0.33, pos.x*0.01)) * spinBase * spinMul;
        aeroTorqueYaw = sin(time * (0.9 + fract(seed*0.037)*0.5) + seed*15.0) * 8.0 * spinMul;
    }
    // #7926/#7931: 火星发光体自旋 — 星芒(1)/十字(2)/螺旋(3)/六角(4)按形状持续旋转;
    // 不同变体不同转速与方向 (萤火虫5/熔滴6/电弧7/流星8/光斑9不转: 有体态/轨迹语义)
    if(type==4u && svSp4 >= 1u && svSp4 <= 4u){
        float spinDir = (fract(seed * 0.317) > 0.5) ? 1.0 : -1.0;
        aeroTorqueRoll = spinDir * (4.0 + float(svSp4) * 2.0);
    }

    // 旋转积分 (闪电/烟花/昆虫自管旋转, 禁通用阻尼覆盖)
    // #1674: 火焰(10)排除 — angVel.w=喷射方向角由VS按粒子年龄衰减, CS阻尼会吃掉它
    // #1699: 鱼群(6)排除 — roll/pitch/yaw全部由游泳块+yaw EMA状态机管理
    // #1748R4: 飞鸟(5)排除 — R3把angVel.w语义改为"φ航向角"(非角速度), 此块
    //   yawVel*=yawDamp 每帧衰减φ 5-12%(向上飞φ=90°数帧内被拽回0°=侧面飞),
    //   roll+=yawVel*dt*0.3 把φ泄漏进banking, pitch/roll扭矩污染姿态。
    //   鸟的roll(banking)/pitch(恒0)/φ全部由type5块自管 — 与昆虫/鱼群并列排除。
    if(type!=9u && type!=13u && type!=16u && type!=10u && type!=6u && type!=5u){
    // #1699R3c: 雪flake扁平气动轻阻尼(持续摇曳); 冰雹/陨石中阻尼(0.5→0.82 防翻滚瞬衰)
    float pitchDamp = (isFlat || flakeFlat) ? mix(0.86, 0.94, seedB)
                    : ((type==8u) ? 0.82 : 0.5);
    pitchVel += aeroTorquePitch*dt; pitchVel *= pitchDamp;
    // 限制最大角速度
    pitchVel = clamp(pitchVel, -20.0, 20.0);
    pitch += pitchVel*dt; pitch = mod(pitch+3.14159265, 6.2831853)-3.14159265;

    float rollDamp = mix(0.90, 0.96, seedC);
    rollVel += aeroTorqueRoll*dt; rollVel *= rollDamp; roll += rollVel*dt;

    float yawDamp = mix(0.88, 0.95, seedA);
    yawVel += aeroTorqueYaw*dt; yawVel *= yawDamp;
    roll += yawVel*dt * 0.3; // yaw投影到billboard的roll上
    }
    // #7926: 火星流星(sv8) — roll对齐速度反方向 (贴图头朝上, 尾迹拖后):
    // 速度向上飘 → 尾迹朝下; 重力下坠 → 尾迹朝上 (流星划落视觉)
    if(type==4u && svSp4==8u){
        float spdM = length(vel.xy);
        if(spdM > 8.0){
            roll = atan(-vel.x, vel.y);  // 速度方向的"反方向角" (贴图头在上)
            rollVel = 0.0;               // 禁扭矩扰动尾迹朝向
        }
    }
    // #1726 流星烧蚀末期: 生命最后25%速度骤减 — 陨石烧蚀殆尽的熄火减速
    // (配合VS色温白热→橙红, 末期呈暗红慢速余迹后消散)
    if(type==4u && svSp4==8u && initLife > 0.1 && life < initLife*0.25)
        vel *= max(0.0, 1.0 - 2.5*dt);
    // === 寿命 ===
    life -= dt;
    // #1674: 火焰清除脉冲 (发射器销毁/隐藏) — 无限寿命火焰随发射器消亡
    // 走下方统一死亡回收 (写死态+入freeList), 无需单独分支
    if(type==10u && uKillFire == 1){
        life = 0.0;
    }
    // #1675: 指定类型清除脉冲 (参数变更→旧参数粒子即时消亡, 新参数重发)
    // #1873修复(#8729"鱼缸关不掉/坏鱼清不掉"): 动态注册类型本帧type已被
    // uBehaviorAlias重映射(17→行为域6), 与uKillType(原始17)永不相等 =
    // kill_type 对动态类型完全失效(永生鱼27.7h寿命积压成幽灵群)。
    // 改按**原始typeColor.x**匹配 — 内置类型两者恒等, 零回归。
    if(uKillType >= 0 && int(p.typeColor.x) == uKillType){
        life = 0.0;
    }
    // #1818: 指定发射器清除脉冲 (面板删除slot→该slot存量粒子立刻消亡;
    // 走下方统一死亡回收: 写死态+入freeList+counter清账)
    // #1873: 8→64 — 批量移除(生态让位36发射器)全量命中; extra.y=稳定槽位
    // (#1873稳定槽位: ==CPU数组下标, kill脉冲CPU id直接精确命中)
    for(int ke = 0; ke < 64; ke++){
        if(uKillEmitters[ke] >= 0 && int(p.extra.y) == uKillEmitters[ke]){
            life = 0.0;
        }
    }
    // #1766-R8: 烟花撕裂杂交体处决 — 96B撕裂写在killAll后全零背景上的残留
    // "活life×initLife=0×phase<0.5"(fwprobe14 GHOST: trail的posSize/velLife/
    // typeColor落地+rot/angVel/extra保持零)。initLife<1e-4使其进不了下方烟花块
    // (2659行门), 走通用物理以其残留life(实测可达2.4s)渲染成杂点。真烟花粒子
    // initLife恒>0(壳20/拖尾0.06+/配额3.5), 该组合只可能是杂交体 → life=0即死,
    // 本帧compact即不绘制; 死态走type13窄写(rotation.z=1 orphan标记)下帧回收。
    if(type==13u && initLife < 1e-4 && p.extra.w < 0.5){
        life = 0.0;
    }

    // === 地面碰撞 (真实物理响应驱动后续体积相位) ===
    // 雨配套假水花: 非水面区域 FS 绘制; 水面 mask 内避让 (DX 真水波), 可同屏共存
    // mesh 雨丝碰地即灭, 避免错误 mesh 相位
    float groundY = uGround.x;
    // 烟花自管物理/寿命, 禁地面阻尼毁掉 rollVel(gravity)/pitchVel(decay)
    // #1699: 鱼群(t6)禁地面交互 — 域边界由游泳块管理(固定位置水下域)
    if(type!=13u && type!=6u){
    if(type==7u){
        if(pos.y < groundY){
            pos.y = groundY;
            life = 0.0;
            p.extra.w = 0.0;
            vel = vec3(0.0);
        }
    } else if(pos.y < groundY) {
        pos.y = groundY;
        // #1699 雪雹家族分流: hv6-9陨石触地爆裂 / hv0-3雪flake融化着陆
        uint hvG = uint(clamp(p.typeColor.y - 82.0, 0.0, 9.0));
        if(type==8u && hvG >= 6u){
            // === 陨石落地爆炸 (#1699R7 四种爆炸方式完全不同, 风主#8039) ===
            // 6陨铁=金属碎裂: 少量大碎片弹跳 + 白黄火花高速迸射
            // 7熔岩核=岩浆喷溅: 中速熔岩滴高抛 + 长燃残渣
            // 8幽蓝星尘=星尘迸散: 大量细光尘全向放射飘散
            // 9金焰焰星=火焰冲击: 地面冲击波环(低仰角高速环面) + 金焰喷发
            float hueIn = p.typeColor.z;
            float dHueG;
            if      (hvG==6u) dHueG = 48.0;   // 白黄火花
            else if (hvG==7u) dHueG = 22.0;   // 熔岩橙红
            else if (hvG==8u) dHueG = 205.0;  // 幽蓝光尘
            else              dHueG = 45.0;   // 金焰
            float dHueU = (hueIn < 0.0) ? dHueG : hueIn;   // 锁色尊重用户色相
            float hashG = fract(sin(float(idx)*12.9898 + time*3.71)*43758.5453);
            // 每变体独立: 数量/速度域/仰角域/尺寸域/寿命域
            float nExF, spdLo, spdHi, elLo, elHi, szLo, szHi, lifeLo, lifeHi, alG;
            if(hvG==6u){
                nExF=20.0; spdLo=60.0; spdHi=380.0; elLo=0.25; elHi=1.20;
                szLo=10.0; szHi=30.0; lifeLo=0.20; lifeHi=0.45; alG=0.95;
            } else if(hvG==7u){
                nExF=16.0; spdLo=50.0; spdHi=170.0; elLo=0.55; elHi=1.35;
                szLo=14.0; szHi=34.0; lifeLo=0.80; lifeHi=1.50; alG=0.90;
            } else if(hvG==8u){
                nExF=32.0; spdLo=120.0; spdHi=420.0; elLo=0.35; elHi=1.50;
                szLo=6.0;  szHi=14.0; lifeLo=0.50; lifeHi=0.90; alG=0.85;
            } else {
                // 9金焰焰星: 冲击波环+金焰喷发 — #1699R8(vision实测: 尘埃14-40px
                // 渲染成白色小点, 爆裂观感弱于其余3种): 放大金焰粒子+延长喷发窗口
                nExF=30.0; spdLo=90.0; spdHi=380.0; elLo=0.05; elHi=1.10;
                szLo=20.0; szHi=52.0; lifeLo=0.40; lifeHi=1.10; alG=0.92;
            }
            int nEx = int(nExF*0.6) + int(hashG * (nExF*0.4));
            nEx = min(nEx, int(nExF));
            for(int m=0;m<34;m++){
                if(m>=nEx) break;
                uint ciG;
                if(!fwAllocChild(ciG)) break;
                float raG = fract(sin((float(idx)+float(m)*17.31)*91.173)*43758.5453);
                float rbG = fract(sin((float(idx)+float(m)*29.77)*123.456)*43758.5453);
                float rcG = fract(sin((float(idx)+float(m)*41.19)*543.21 )*876.543);
                float angG = raG*6.2831853;
                float elG = mix(elLo, elHi, rbG);
                // #1699R7 hv9冲击波环: 环面粒子(m前2/3)压低仰角→水平扩散环
                if(hvG==9u && m < nEx*2/3) elG = mix(0.04, 0.22, rbG);
                float spdG = mix(spdLo, spdHi, rcG);
                // 尺寸双峰: 陨铁碎片大(m偶数=碎片径)/其余随rc
                float szG = szLo + rbG * (szHi - szLo);
                if(hvG==6u && (m & 1) == 0) szG = szHi * (0.75 + rcG*0.25);  // 大碎片
                float lifeG = mix(lifeLo, lifeHi, rbG);
                Particle mg;
                mg.posSize = vec4(pos.x + cos(angG)*size*0.3,
                                  pos.y + size*0.35,
                                  pos.z + sin(angG)*size*0.3,
                                  szG);
                mg.velLife = vec4(cos(angG)*cos(elG)*spdG,
                                  sin(elG)*spdG,
                                  sin(angG)*cos(elG)*spdG*0.55,
                                  lifeG);
                mg.rotation = vec4(0.0, 0.0, lifeG, raG*1.2);
                mg.angVel   = vec4(0.0, seed + raG*100.0, 0.0, 0.0);
                mg.typeColor = vec4(4.0, 165.0, floor(clamp(dHueU,0.0,360.0)) + 0.96, alG);
                mg.extra = vec4(0.95, 0.0, 0.0, 0.0);           // extra.z=0 不占发射器配额
                mg.extra2 = vec4(0.0); mg.extra3 = vec4(0.0);   // #1940新槽清零
                particles[ciG] = mg;
            }
            life = 0.0;          // 走统一死亡回收
            vel = vec3(0.0);
        } else if(type==3u) {
            // === #1822(风主#8504"纸片落地不应该有反弹"): 纸片柔着陆 ===
            // 纸片本走else弹跳分支(groundBounce=max(typeBounce,uGround.y),
            // uGround.y默认0.3恒>0 → 纸落地弹跳违背轻纸物理)。纸落地=
            // 贴地短滑行静止, 不弹不消亡加速(保持寿命语义, 躺地到寿终淡出)
            vel = vec3(vel.x * 0.25, 0.0, vel.z * 0.25);
            pitchVel *= 0.4; rollVel *= 0.4; yawVel *= 0.4;
        } else if(type==8u && hvG <= 3u){
            // === 雪flake柔着陆融化 (原isLight路径同款) ===
            vel = vec3(vel.x*0.05, 0.0, vel.z*0.05);
            pitchVel = 0.0; rollVel = 0.0; yawVel = 0.0;
            life -= dt * 4.0;
        } else if(type==14u || type==15u) {
            // 独立水花/水波: 保持发射 Y, 仅阻尼水平扩散 (位置模式必须生效)
            vel.y = 0.0;
            vel.xz *= max(0.0, 1.0 - 4.0*dt);
            if(type==15u) vel = vec3(0.0);
        } else if(isLight) {
            // 轻粒子(叶/花瓣/蒲公英): 柔和着陆, 不弹跳
            vel = vec3(vel.x*0.05, 0.0, vel.z*0.05);
            pitchVel = 0.0; rollVel = 0.0; yawVel = 0.0;
            life -= dt * 4.0; // 快速消亡
        } else {
            // 冰雹等: 优先类型 bounce, 否则全局地面 bounce
            float groundBounce = max(typeBounce, uGround.y);
            if(groundBounce > 0.0) {
                vel.y = -vel.y * groundBounce;
                vel.x *= 0.55 + 0.2*groundBounce;
                vel.z *= 0.55 + 0.2*groundBounce;
                pitchVel *= 0.35; rollVel *= 0.35;
                // 撞击强度供体积着色
                shapeParam = max(shapeParam, clamp(abs(vel.y)/300.0, 0.1, 2.0));
            } else {
                vel = vec3(0);
            }
            life -= dt * 2.5;
        }
    }
    } // type!=13u ground
    // === 火焰/蒸汽/烟雾: 轻膨胀 + 严禁冲向镜头 ===
    bool isVolWx = ((type>=7u && type<=12u) && type!=8u && type!=9u) || type==14u || type==15u;
    if(isVolWx){
        vel.z = clamp(vel.z, -22.0, 22.0);
        pos.z = clamp(pos.z, -80.0, 80.0);
    }
    if((type==10u || type==11u || type==12u) && life > 0.0 && initLife > 1e-4){
        float age = clamp(1.0 - life/initLife, 0.0, 1.0);
        float rise = max(vel.y, 0.0);
        if(type==12u){
            // === v58 升腾烟系物理: 3水蒸气/3热雾/4烟 ===
            // uTypeBuoyancy[3].x=「升腾速度」vfxC(0~10), .y=「扩散速度」vfxB(0~3) (CPU ensureUBO传入)
            float riseCtrl = clamp(uTypeBuoyancy[3].x, 0.0, 10.0);
            float growCtrl = clamp(uTypeBuoyancy[3].y, 0.0, 3.0);
            float svS = clamp(p.typeColor.y - float(uTexBase[12]), 0.0, 9.0); // 烟模型variant(#1873R3槽位查表, 旧硬编码122)
            // per-variant 基准升速(px/s): 水蒸气快升, 热雾缓涌, 烟居中
            float vBase = 62.0;
            if(svS < 0.5)       vBase = 88.0; // 沸腾水汽
            else if(svS < 1.5)  vBase = 62.0; // 温泉水汽
            else if(svS < 2.5)  vBase = 96.0; // 蒸汽熨斗
            else if(svS < 3.5)  vBase = 34.0; // 桑拿热雾
            else if(svS < 4.5)  vBase = 28.0; // 温泉热雾
            else if(svS < 5.5)  vBase = 24.0; // 火山酸雾
            else if(svS < 6.5)  vBase = 58.0; // 炊烟袅袅
            else if(svS < 7.5)  vBase = 42.0; // 浓密黑烟
            else if(svS < 8.5)  vBase = 66.0; // 香炉青烟
            else                vBase = 30.0; // 蜡烛余烟
            // 升腾滑条映射: 0→0×, 2.0(默认)→1×, 10→4.6× (幂曲线, 低段细腻)
            // riseMul = (x/2.0)^1.35, x=2→1.0, x=10→4.6
            float riseMul = pow(max(riseCtrl,0.0) / 2.0, 1.35);
            // 上升包络: 年轻直冲, 高空升速衰减(烟团摊开变慢)
            float vProf = mix(1.0, 0.45, smoothstep(0.35, 0.95, age));
            // 一阶惯性趋近目标升速 (时间常数≈0.8s, 拖动滑条平滑变速不跳变)
            vel.y += (vBase * riseMul * vProf - vel.y) * min(dt * 1.25, 1.0);
            vel.y = clamp(vel.y, 0.0, 400.0);
            // v60横向: 风场/微风/声浪/湍流正常作用(积分点已加速); 此处叠加零均值perlin蛇形
            // (真实烟柱S形升腾, 每帧随机方向不累积净漂移), 最终平流有界clamp→风可见但绝失控速飞移
            // #1686: 蛇形幅度随湍流滑条调制 (0→0.5×, 2→1.5×); 固定±85上限已删除
            // (积分点改动态advCap, 风力/微风/声浪全程可感); Y向风也参与平流。
            vel.x += perlin3D(vec3(seed*0.037, time*0.6, 7.7)) * 26.0 * (0.25 + 0.625*clamp(emWindTurb/2.0, 0.0, 1.0)) * dt;
            vel.z = 0.0;
            // 扩散生长 (#1683 二次有界化): 一阶趋近「发射基准尺寸×1.35」。
            // #1671曾用2.2×上限, 但VS端sizeMul=(2/0.58/ext)×(2/2.2)补偿后
            // 满龄quad达5504×5003px(6.7屏) → 10团垂直链重叠5-6层全屏raymarch
            // ×14步 → render耗时20s内2ms爬到76ms, fps崩到22; 1.6×仍有
            // 4580px宽quad(云雾同参数2003px), 稳态178fps但存在21ms尖峰段。
            // 实验对照: 同参数云雾(物理几乎不胀)全程稳定178fps render<2.5ms。
            // 1.35×使满龄quad≈2340px, 与云雾完全同构; 烟团摊开形态主要靠
            // 密度场noise/eRate动态表达, 物理尺寸生长只是辅助。
            float szBase = max(roll, 4.0); // roll槽=t12发射基准尺寸(irv=0→物理不漂移)
            float growRate = mix(0.05, 1.30, growCtrl / 3.0) * (0.45 + 0.55*age);
            float szTarget = szBase * 1.35;
            size = min(mix(size, szTarget, clamp(dt * growRate * 2.0, 0.0, 1.0)), szTarget);
            shapeParam = clamp(age + rise*0.001, 0.0, 1.5);
        } else {
            // 烟/雾尺寸膨胀交给 FS lifeGate/grow; 物理侧只轻微胀
            // #1675: 火焰粒子固定大小 — 禁物理膨胀 (旧0.35速率让无限寿命火焰
            // 持续生长到140上限); 火焰形态/生灭全部由FS内部表达
            float expandRate = (type==10u) ? 0.0 : 0.025; // 云雾几乎不胀, 形态靠噪声
            float sizeMax = (type==10u) ? 160.0 : 1000.0;
            size = (type==10u) ? size : min(size * (1.0 + dt * expandRate * (0.15 + 0.4*age)), sizeMax);
            if(type==11u){
                // v60横向: 风场/微风/声浪/湍流正常作用(积分点已加速); 叠加gentle零均值perlin微摆,
                // 平流有界clamp(慢云被风吹缓移可见, 但绝不会快速飞移)
                // #1686: 微摆幅度随湍流滑条调制 (0→0.5×, 2→1.5×); 固定±60上限已删除
                // (积分点改动态advCap); Y向扩界 — 上下风可平流(缓升保底0.6):
                // 旧clamp(0.8,6.0)把向下风分量吃死且向上也被压到6px/s。
                vel.x += perlin3D(vec3(seed*0.023 + 40.0, time*0.35, 3.3)) * 9.0 * (0.25 + 0.625*clamp(emWindTurb/2.0, 0.0, 1.0)) * dt;
                vel.z = 0.0;
                // Y向: 保留缓升语义(云雾默认缓升), 但允许风平流主导:
                // 上限扩至本类型advCap同级(下限0.6防倒灌下沉假象, 上限随风×30)
                float yCap = 1800.0 * (0.003 + 0.997 * cloudAdvDrive);
                vel.y = clamp(vel.y, 0.6, max(6.0, yCap));
            }
            shapeParam = clamp(age + rise*0.001, 0.0, 1.5);
        }
        if(type==10u){
            // #1675: 根部固定位置和方向 — 所有火焰变体速度硬归零
            // (喷口锚定: 喷枪/火舌/烛火/普通焰一律不移动;
            //  升腾/喷射形态全部由VS弯曲变形+FS内部动画表达)
            vel = vec3(0.0);
            vel.z = clamp(vel.z, -4.0, 4.0);
            roll = 0.0; pitch = 0.0; rollVel = 0.0;
            size = min(size, 140.0);
        }
        vel.z = clamp(vel.z, -20.0, 20.0);
    }

    if(type==13u && life > 0.0 && initLife > 1e-4){
        // #1766-R7(雪崩真源根治, fwprobe13 BADSH×147): pop者96B写分6块乱序落地,
        // 槽主帧首读到中间态(velLife块已落=活 + extra块未落=旧值0) → "extra.w=0×活"
        // 杂交体 → 以壳身份(phase<0.5)进入盘龙分支每帧喷46子×~2s → 147壳≈81万子
        // = 百万crackle雪崩。双读校验: 重读不一致=撕裂中间态, 跳过本帧(下帧块
        // 全落地稳定), 损失1帧更新无害。
        memoryBarrier();
        if(particles[idx].extra.w != p.extra.w
           || particles[idx].velLife.w != p.velLife.w
           || particles[idx].typeColor.x != p.typeColor.x) return;
        // ================================================================
        // fireworks-master: particle.js + fireworks.js (完整层次)
        // phase: 0=shell 1=flair 2=trail/mortar 3=quota-hold(隐形占「烟花个数」)
        // pitchVel=decay  rollVel=gravity  shapeParam=bombSize  yawVel=seed(0-6)
        // 壳弹 pitch=已喷爆星计数; explodeEffect 已删
        // 拖尾/crackle 走 fwAllocChild 环形覆盖 (对齐原版 ParticlePool)
        // fwSfx: 0 mortar / 1 lightBoom / 2 heavyBoom / 3 crackle
        // 「烟花个数」= 壳弹+爆花占位 (extra.z=1); 爆星/曳尾 extra.z=0 不占配额
        // ================================================================
        float phase = p.extra.w;
        int seedT = int(clamp(yawVel, 0.0, 6.0));
        float bombSize = max(shapeParam, 20.0);
        float decay = max(pitchVel, 0.0);
        float pgrav = rollVel;
        float pmass = (phase > 2.5) ? 0.02 : ((phase > 1.5) ? 0.002 : ((phase > 0.5) ? 0.001 : 0.5));

        // 配额占位: 爆开后隐形倒数, 期满 orphan 才归还名额 (避免爆花仍在空又连发新壳)
        if(phase >= 2.9){
            size = 0.0;
            vel = vec3(0.0);
            roll = 0.0; pitch = 0.0;
        } else if(phase < 0.5) size = max(size - dt * decay * 0.25, bombSize * 0.35);
        else size = size - dt * decay;

        float Cd = 0.47, rho = 1.22, A = 3.14159265 / 10000.0;
        float Fx = (abs(vel.x) > 1e-8) ? (-0.5 * Cd * A * rho * vel.x * abs(vel.x)) : 0.0;
        float Fy = (abs(vel.y) > 1e-8) ? (-0.5 * Cd * A * rho * vel.y * abs(vel.y)) : 0.0;
        float Fz = (abs(vel.z) > 1e-8) ? (-0.5 * Cd * A * rho * vel.z * abs(vel.z)) : 0.0;
        vel.x += (Fx / max(pmass, 1e-6)) * dt;
        vel.y += (pgrav + Fy / max(pmass, 1e-6)) * dt;
        vel.z += (Fz / max(pmass, 1e-6)) * dt;
        // 升空高度: 相对可见顶 (≈±H/2), 非带 margin 的 uBoundsMax
        // bound 跨度=1.3H → 可见半高=span/2.6; 禁止再写死超大 moveScale
        float vLaunch = 10.0 + min(bombSize / 30.0, 7.0);
        float peakPhys = (vLaunch * vLaunch) / (2.0 * 9.82); // ~5..15
        float spanY = max(uBoundsMax.y - uBoundsMin.y, 100.0);
        float viewTop = spanY / 2.6 - 40.0; // ≈ H/2 - 40
        float roomUp = max(viewTop - pos.y, 40.0);
        float shellScale = clamp(roomUp / max(peakPhys, 0.5), 4.0, 12.0);
        float moveScale = (phase < 0.5) ? shellScale : 100.0;
        pos.x += vel.x * dt * moveScale;
        pos.y += vel.y * dt * moveScale;
        pos.z += vel.z * dt * moveScale;
        // 触可见顶强制回落 + 硬钳制 (留爆花余量); 仅炮弹, 爆片可略超; 盘龙不回落
        if(phase < 0.5 && seedT != 5){
            if(pos.y > viewTop - 30.0){
                pos.y = viewTop - 30.0;
                if(vel.y > 0.0) vel.y = -0.01;
            }
            pos.y = min(pos.y, viewTop);
        }

        roll = 0.0;
        // 壳弹: pitch 复用「已喷爆星数」, 升空/续喷期间禁止清零
        if(phase >= 0.5) pitch = 0.0;
        rollVel = pgrav;

        // 子粒子: 只在 freeList 真正耗尽时停; 禁人为砍数量/预算
        float trailMul = clamp(typeBounce, 0.15, 1.5);

        // #1766-R7(第二道保险): 喷发逻辑只对真壳开放 — extra.z=1.0=壳弹配额标记
        // (cs_emit出生写1, orphan回收清0); 爆星/拖尾/crackle z=0。撕裂杂交体/伪壳
        // (R7双读漏网的极窄窗口)无配额标记 → 跳过全部喷发(升空拖尾/爆星/盘龙46子每帧)
        // → 沉默物理滑落至死, 乘数链彻底断绝。真壳一生 z 恒1(转配额phase3.0时喷发已完)。
        // 嵌套而非并联: phase<0.5且z≤0.5的杂交体不得落入 else if(phase<1.5) 星分支
        // (盘龙头每帧仍喷4 crackle) — 内层 else 留空=纯沉默。
        if(phase < 0.5){
            if(p.extra.z > 0.5){
            float ageSec = initLife - life;
            if(seedT == 5){
                // 盘龙升天: 无普通升空/无开爆 — 隐形壳螺旋上冲;
                // 主体/拖尾都以零速落在路径上: 头短寿命成密集体, 尾长寿命成跟随尾迹
                size = 0.25;
                float ang = time * 9.5 + seed * 0.07;
                vel.y = max(vel.y, 9.0);
                vel.x = cos(ang) * 1.35;
                vel.z = sin(ang) * 1.35;
                pos.x += cos(ang) * 5.5;
                pos.z += sin(ang) * 5.5;
                int nBody = 10 + int(clamp(trailMul, 0.2, 1.5) * 8.0);
                nBody = min(nBody, 18);
                for(int i = 0; i < 18; i++){
                    if(i >= nBody) break;
                    uint ti;
                    if(!fwAllocChild(ti)) break;
                    float hs = fract(sin((seed + float(i)*19.1 + time)*0.017)*43758.5);
                    float hs2 = fract(sin((seed + float(i)*7.3)*0.029)*24634.1);
                    float phi = ang + float(i) * 0.37 + hs * 0.9;
                    float rad = 1.2 + hs2 * 3.2;
                    float bLife = 0.18 + hs * 0.28; // 短命亮头, 贴路径
                    Particle bd;
                    bd.posSize = vec4(pos.x + cos(phi)*rad, pos.y + (hs-0.5)*4.0, pos.z + sin(phi)*rad,
                                      max(bombSize * 0.22, 28.0) * (0.80 + hs * 0.45));
                    // 零速: 不向上喷, 留在壳当前位置形成主体
                    bd.velLife = vec4(0.0, 0.0, 0.0, bLife);
                    bd.rotation = vec4(0.0, 0.0, bLife, -0.02);
                    bd.angVel = vec4(18.0 + hs * 28.0, seed + float(i)*13.0, bombSize, 5.0);
                    bd.typeColor = p.typeColor;
                    bd.extra = vec4(p.extra.x, p.extra.y, 0.0, 1.0);
                    bd.extra2 = vec4(0.0); bd.extra3 = vec4(0.0); // #1940新槽清零
                    particles[ti] = bd;
                }
                // 盘龙升空 crackle (定制效果): 落在路径后方的密集火星。
                // 60% 白色 + 40% 彩色 (跟主体色), 统一 phase=2.5 (盘龙定制 crackle)
                // 跟普通末期 crackle (phase=2.6) 分开, 避免语义混淆。
                int nTrail = 14 + int(clamp(trailMul, 0.2, 1.5) * 12.0);
                nTrail = min(nTrail, 28);
                int spawnedCrackle = 0;
                for(int i = 0; i < 28; i++){
                    if(i >= nTrail) break;
                    uint ti;
                    if(!fwAllocChild(ti)) break;
                    float hs = fract(sin((seed + float(i)*23.7 + time*1.7)*0.019)*43758.5);
                    float hs2 = fract(sin((seed + float(i)*11.3)*0.031)*24634.1);
                    float hs3 = fract(sin((seed + float(i)*31.9 + time)*0.047)*19283.7);
                    float phi = ang + float(i) * 0.29 + hs * 1.1;
                    float rad = 0.6 + hs2 * 4.5;
                    float back = 2.0 + hs * 10.0;
                    vec3 tp = vec3(pos.x + cos(phi)*rad - vel.x * back * 0.15,
                                   pos.y - back,
                                   pos.z + sin(phi)*rad - vel.z * back * 0.15);
                    float cLife = (hs3 < 0.60) ? (0.12 + hs * 1.6) : (1.6 + hs * 2.8);
                    float cSize = (hs3 < 0.60) ? max(hs2 * 70.0, 4.0)
                                               : max(bombSize * 0.10, 12.0) * (0.55 + hs * 0.70);
                    float decay = (hs3 < 0.60) ? max(hs * 50.0, 1.0) : (12.0 + hs * 22.0);
                    Particle cr;
                    cr.posSize = vec4(tp, cSize);
                    cr.velLife = vec4(1.0-hs*2.0, 1.0-hs2*2.0, 1.0-hs3*2.0, cLife);
                    cr.rotation = vec4(0.0, 0.0, cLife, -0.2);
                    cr.angVel = vec4(decay, seed + float(i)*17.0 + hs * 80.0, bombSize, 5.0);
                    // 60% 白色 (盘龙招牌亮闪) / 40% 彩色 (跟主体色)
                    cr.typeColor = (hs3 < 0.60) ? vec4(13.0, p.typeColor.y, 0.01, 0.97)
                                                : p.typeColor;
                    cr.extra = vec4(max(p.extra.x, 0.95), p.extra.y, 0.0, 2.5); // 盘龙定制 crackle
                    cr.extra2 = vec4(0.0); cr.extra3 = vec4(0.0); // #1940新槽清零
                    particles[ti] = cr;
                    spawnedCrackle++;
                }
                if(spawnedCrackle > 0 && fract(sin((seed+floor(time*8.0))*0.091)*43758.5) < 0.35)
                    atomicAdd(fwSfx[3], 1u);
                if((pos.y >= viewTop - 35.0 && ageSec > 0.20) || ageSec > 4.5){
                    // 盘龙结束: 占配额至尾迹消散
                    life = 3.5; initLife = 3.5; size = 0.0; vel = vec3(0.0);
                    p.extra.w = 3.0; phase = 3.0;
                }
            } else {
                {
                    float maxN = 1.0;
                    float tvx = 0.0, tvz = 0.0;
                    float tick = floor(time * 60.0);
                    if(seedT == 1) maxN = fract(sin((seed+tick)*0.017)*43758.5) * 14.0 * trailMul;
                    else if(seedT == 2){
                        pos.x += cos(6.2831853 * time) * fract(sin(seed*0.019)*43758.5) * 3.0;
                        pos.z += sin(6.2831853 * time) * fract(sin(seed*0.023)*43758.5) * 3.0;
                        maxN = 1.0 * trailMul;
                    } else if(seedT == 3){
                        float hs = fract(sin((seed+floor(time*30.0))*0.029)*24634.1);
                        size = (hs > 0.5) ? max(size, 150.0) : max(size * 0.5, 10.0);
                        maxN = fract(sin((seed+tick)*0.031)*19283.7) * 8.0 * trailMul;
                        tvx = 2.0 - fract(sin(seed*0.031)*19283.7) * 4.0;
                        tvz = 2.0 - fract(sin(seed*0.037)*15247.3) * 4.0;
                    } else if(seedT == 4){
                        maxN = 0.0; // 满天星升空无拖尾
                    } else if(seedT == 6){
                        maxN = 0.0; // 大椰树: 下方单独喷主体色普通拖尾
                    } else {
                        maxN = max(1.0, trailMul);
                    }
                    int nSpawn = int(clamp(maxN, 0.0, 14.0));
                    for(int i = 0; i < 14; i++){
                        if(i >= nSpawn) break;
                        uint ti;
                        if(!fwAllocChild(ti)) break;
                        float hs = fract(sin((seed + float(i)*19.1 + time)*0.017)*43758.5);
                        float tLife = max(hs * 1.8, 0.06);
                        Particle tr;
                        tr.posSize = vec4(pos, 28.0 + hs * 42.0);
                        tr.velLife = vec4(tvx, 0.0, tvz, tLife);
                        tr.rotation = vec4(0.0, 0.0, tLife, -0.2);
                        tr.angVel = vec4(10.0 + hs * 14.0, seed + hs * 80.0, bombSize, float(seedT));
                        tr.typeColor = vec4(13.0, p.typeColor.y, 0.01, 0.97);
                        tr.extra = vec4(p.extra.x, p.extra.y, 0.0, 2.0);
                        tr.extra2 = vec4(0.0); tr.extra3 = vec4(0.0); // #1940新槽清零
                        particles[ti] = tr;
                    }
                    // 大椰树升空: 大量跟随主体色的普通拖尾 (非 crackle)
                    if(seedT == 6){
                        int nTr = 10 + int(clamp(trailMul, 0.2, 1.5) * 12.0);
                        nTr = min(nTr, 24);
                        for(int i = 0; i < 24; i++){
                            if(i >= nTr) break;
                            uint ti;
                            if(!fwAllocChild(ti)) break;
                            float hs = fract(sin((seed + float(i)*21.3 + time)*0.023)*43758.5);
                            float hs2 = fract(sin((seed + float(i)*9.7)*0.037)*24634.1);
                            float tLife = 0.55 + hs * 1.8;
                            Particle tr;
                            tr.posSize = vec4(pos.x + (hs-0.5)*4.0, pos.y - hs * 3.0, pos.z + (hs2-0.5)*4.0,
                                              max(bombSize * 0.14, 22.0) * (0.65 + hs * 0.65));
                            tr.velLife = vec4(0.0, 0.0, 0.0, tLife);
                            tr.rotation = vec4(0.0, 0.0, tLife, -0.05);
                            tr.angVel = vec4(8.0 + hs * 12.0, seed + float(i)*29.0, bombSize, 6.0);
                            tr.typeColor = p.typeColor;
                            tr.extra = vec4(max(p.extra.x, 0.90), p.extra.y, 0.0, 2.0);
                            tr.extra2 = vec4(0.0); tr.extra3 = vec4(0.0); // #1940新槽清零
                            particles[ti] = tr;
                        }
                    }
                }
                // 过顶即爆 — 原版 action; 池不足跨帧续喷, 喷完立刻 Reset
                bool peaked = (vel.y <= 0.0 && ageSec > 0.35)
                           || (ageSec > 3.5)
                           || (pos.y >= viewTop - 50.0 && ageSec > 0.20);
                if(peaked){
                    if(vel.y > 0.0) vel.y = 0.0;
                    vel.x *= 0.5; vel.z *= 0.5;

                    int already = int(max(pitch, 0.0));
                    int nFlair = int(clamp(bombSize, 40.0, 350.0));
                    if(seedT == 4) nFlair = int(clamp(bombSize * 1.55, 80.0, 350.0));
                    else if(seedT == 6) nFlair = int(clamp(bombSize * 1.15, 90.0, 320.0));
                    int spawned = 0;

                    if(already == 0){
                        if(bombSize > 200.0) atomicAdd(fwSfx[2], 1u);
                        else atomicAdd(fwSfx[1], 1u);
                    }

                    float grav = -0.1 - fract(sin(seed*0.053)*43758.5) * 2.0;
                    // 主体爆星寿命相对旧值×0.5, 再乘 UI「大小」系数 (不影响 crackle)
                    float maxLife = 1.0 + fract(sin(seed*0.059)*24634.1) * 6.0;
                    float speed = 2.0 + fract(sin(seed*0.061)*19283.7) * 2.0;
                    // 满天星: 爆炸初速×2 → crackle 覆盖约×2
                    if(seedT == 4) speed *= 1.25 * 2.0;
                    else if(seedT == 6){
                        speed *= 1.35;
                        // 更强重力 → 盘状射出后下垂成椰冠伞形
                        grav = -1.2 - fract(sin(seed*0.053)*43758.5) * 2.2;
                        maxLife = 1.4 + fract(sin(seed*0.059)*24634.1) * 4.5;
                    }
                    float starLifeMul = 0.5 * fwStarLifeScale;
                    // 盘旋喷泉/橙盘旋(seed2)、大椰树(seed6): 主体寿命×1.3
                    if(seedT == 2 || seedT == 6) starLifeMul *= 1.3;
                    float offset = 2.0 / max(bombSize, 1.0);
                    float inc = 3.14159265 * (3.0 - sqrt(5.0));
                    for(int i = 0; i < 350; i++){
                        int idxF = already + i;
                        if(idxF >= nFlair) break;
                        uint ti;
                        // 必须 fwAllocStar(爆星专用): freeList 耗尽时抢拖尾槽不受
                        // 水位门限制 — 爆星必须瞬间齐全, 水位门截流=转圈喷发根因
                        if(!fwAllocStar(ti)) break;
                        float fi = float(idxF);
                        float vx, vy, vz;
                        if(seedT == 1){
                            vy = abs(((fi * offset) - 1.0) + (offset * 0.5));
                            float rr = sqrt(max(1.0 - vy * vy, 0.0));
                            float phi = mod(fi + 1.0, float(nFlair)) * inc;
                            vx = cos(phi) * rr * speed; vz = sin(phi) * rr * speed; vy *= speed;
                        } else if(seedT == 2){
                            float hs = fract(sin((seed + fi)*0.029)*24634.1);
                            vy = 1.0 + hs * 2.0;
                            vx = sin(fi * 6.2831853 * speed) * (2.0 - fract(hs*3.0)*4.0);
                            vz = sin(fi * 6.2831853 * speed) * (2.0 - fract(hs*5.0)*4.0);
                        } else if(seedT == 4){
                            float hs = fract(sin((seed + fi)*0.029)*24634.1);
                            float hs2 = fract(sin((seed + fi)*0.041)*19283.7);
                            float hs3 = fract(sin((seed + fi)*0.053)*15247.3);
                            vy = ((fi * offset) - 1.0) + (offset * 0.5);
                            float rr = sqrt(max(1.0 - vy * vy, 0.0));
                            float phi = mod(fi + 1.0, float(nFlair)) * inc;
                            vx = cos(phi) * rr * speed; vz = sin(phi) * rr * speed; vy *= speed;
                            vx += (hs - 0.5) * speed * 1.4;
                            vy += (hs2 - 0.5) * speed * 1.0;
                            vz += (hs3 - 0.5) * speed * 1.4;
                        } else if(seedT == 6){
                            // 盘状伞形: 近水平径向环 + 轻微仰角; 初速度×0.5
                            float hs = fract(sin((seed + fi)*0.029)*24634.1);
                            float hs2 = fract(sin((seed + fi)*0.041)*19283.7);
                            float phi = fi * 6.2831853 / max(float(nFlair), 1.0) + hs * 0.15;
                            float elev = 0.18 + hs * 0.32;
                            float spd = speed * (1.05 + hs2 * 0.55) * 0.5;
                            float ch = cos(elev), sh = sin(elev);
                            vx = cos(phi) * ch * spd;
                            vz = sin(phi) * ch * spd;
                            vy = sh * spd * (0.85 + hs2 * 0.35);
                        } else {
                            vy = ((fi * offset) - 1.0) + (offset * 0.5);
                            float rr = sqrt(max(1.0 - vy * vy, 0.0));
                            float phi = mod(fi + 1.0, float(nFlair)) * inc;
                            vx = cos(phi) * rr * speed; vz = sin(phi) * rr * speed; vy *= speed;
                        }
                        float hl = fract(sin((seed + fi * 13.7)*0.031)*19283.7);
                        float fLife = (0.5 + hl * maxLife) * starLifeMul;
                        if(seedT == 4) fLife = (0.55 + hl * 0.85) * starLifeMul;
                        else if(seedT == 6) fLife = (0.9 + hl * maxLife) * 0.5 * starLifeMul; // 椰树原已×0.5
                        float fSize = bombSize;
                        if(seedT == 4) fSize = 0.25;
                        else if(seedT == 6) fSize = max(bombSize * 0.75, 36.0);
                        Particle fl;
                        fl.posSize = vec4(pos, fSize);
                        fl.velLife = vec4(vx, vy, vz, fLife);
                        fl.rotation = vec4(0.0, 0.0, fLife, grav);
                        fl.angVel = vec4(max(hl * 100.0, 1.0), seed + fi * 17.0, bombSize, float(seedT));
                        fl.typeColor = p.typeColor;
                        fl.extra = vec4(p.extra.x, p.extra.y, 0.0, 1.0);
                        fl.extra2 = vec4(0.0); fl.extra3 = vec4(0.0); // #1940新槽清零
                        particles[ti] = fl;
                        spawned++;
                    }

                    int total = already + spawned;
                    pitch = float(total);
                    if(total >= nFlair || ageSec > 10.0){
                        // 喷完爆星后不立刻归还配额: 隐形占位至爆花大致消散
                        float hold = clamp(maxLife * 0.85 * starLifeMul, 0.05, 3.25);
                        life = hold; initLife = hold; size = 0.0; vel = vec3(0.0);
                        p.extra.w = 3.0; phase = 3.0;
                    } else {
                        // 跨帧续喷直至爆星齐全 (池紧时靠 fwAllocChild 抢拖尾)
                        life = max(life, 1.0);
                        size = max(size, bombSize * 0.35);
                        vel = vec3(0.0);
                    }
                }
            }
            } // #1766-R7: 真壳配额门闭合 — phase<0.5且z≤0.5杂交体纯沉默
        } else if(phase < 1.5){
            if(seedT == 5){
                // 盘龙主体头: 贴路径零速亮点; 再落长尾迹跟随, 到顶消失
                size = max(size, 22.0);
                vel = vec3(0.0);
                if(pos.y >= viewTop - 40.0){ life = 0.0; size = 0.0; }
                else {
                    // 盘龙主体头部 crackle (定制效果): 60% 白色 + 40% 彩色, 统一 phase=2.5
                    int nWake = 2 + int(clamp(trailMul, 0.2, 1.5) * 2.0);
                    nWake = min(nWake, 4);
                    for(int w = 0; w < 4; w++){
                        if(w >= nWake) break;
                        uint ti;
                        if(!fwAllocChild(ti)) break;
                        float hs = fract(sin((seed + float(w)*9.1 + time)*0.021)*43758.5);
                        float hs2 = fract(sin((seed + float(w)*17.3)*0.037)*24634.1);
                        vec3 tp = vec3(pos.x + (hs-0.5)*3.0, pos.y - hs * 2.5, pos.z + (fract(hs*7.0)-0.5)*3.0);
                        float cLife = (hs2 < 0.60) ? (0.10 + hs * 1.4) : (1.4 + hs * 2.6);
                        float cSize = (hs2 < 0.60) ? max(hs * 60.0, 4.0)
                                                   : max(size * 0.45, 10.0) * (0.50 + hs * 0.55);
                        float decay = (hs2 < 0.60) ? max(hs * 45.0, 1.0) : (10.0 + hs * 20.0);
                        Particle cr;
                        cr.posSize = vec4(tp, cSize);
                        cr.velLife = vec4(1.0-hs*2.0, 1.0-hs2*2.0, 1.0-fract(hs*5.0)*2.0, cLife);
                        cr.rotation = vec4(0.0, 0.0, cLife, -0.2);
                        cr.angVel = vec4(decay, seed + float(w)*19.0, bombSize, 5.0);
                        cr.typeColor = (hs2 < 0.60) ? vec4(13.0, p.typeColor.y, 0.01, 0.97)
                                                    : p.typeColor;
                        cr.extra = vec4(max(p.extra.x, 0.95), p.extra.y, 0.0, 2.5); // 盘龙定制 crackle
                        cr.extra2 = vec4(0.0); cr.extra3 = vec4(0.0); // #1940新槽清零
                        particles[ti] = cr;
                    }
                }
            } else if(seedT == 4){
                size = 0.25; // 满天星: 锁定隐形, 禁 decay 误杀
            } else if(seedT == 1){
                float hs = fract(sin((seed + floor(time*20.0))*0.019)*43758.5);
                size = (hs > 0.5) ? 250.0 : 10.0;
            } else if(seedT == 2 && vel.y < 0.0){
                pos.x += cos(6.2831853 * time) * fract(sin(seed*0.013)*43758.5) * 3.0;
                pos.z += sin(6.2831853 * time) * fract(sin(seed*0.017)*43758.5) * 3.0;
            } else if(seedT == 3){
                float hs = fract(sin((seed + floor(time*15.0))*0.023)*24634.1);
                size = (hs > 0.5) ? 150.0 : 10.0;
            }
            // crackle: 严格对齐原版 fireworks.js 末期随机触发
            //   原版: if(size>250 && particle.life<1.0) if(Math.random()<0.05) {...Reset();}
            //   原版 maxLife=1+rand*6≈1~7s (平均 4s), life<1.0 等价于「最后 ~25% 寿命」。
            //   fcc 短寿命下照搬 1.0 会让粒子出生即在末期 → 改用相对末期 life<initLife*0.25,
            //   即主粒子飞完 75% 寿命后才进入 5%/帧 触发窗口。盘龙 (seedT==5) 无原版对应。
            //   用 phase==1.0 作为「未触发」锁存: 触发后置 1.1, 防止同一主粒子重复爆发。
            //   注意 starLifeMul=0.5 把视觉寿命砍半, 故末期阈值用绝对值 0.5s
            //   (等价于原版 life<1.0 在原版 2× 寿命下的「真正临死前」)。
            //   但需保证已飞过至少 50% 寿命 (initLife*0.5), 否则短寿命粒子一出生即触发。
            bool doCrackle = false;
            const float kCrackleLifeThr = 0.5;
            float ageRatio = (initLife > 1e-4) ? (1.0 - life / initLife) : 1.0;
            // ageRatio>0.8: 不论寿命长短, 必须飞过 80% 寿命才进末期窗口
            // phase==1.0 锁存: 触发后置 1.1, 防止同一主粒子重复爆发
            // 对齐原版: 每粒子每帧独立 5% 概率
            // #1766-R3(风主"满天星空爆"): 满天星(seedT=4)爆星隐形(size=0.25),
            // crackle是其唯一视觉 — bsz均匀抽取[20,上限]仅~30%超250 → 70%整壳全空炮,
            // 故豁免250门(其余种类保持原版fireworks.js size>250对齐)
            if(seedT != 5 && (bombSize > 250.0 || seedT == 4) && life < kCrackleLifeThr && ageRatio > 0.8 && abs(phase - 1.0) < 0.05){
                float r = fract(sin(dot(vec2(float(idx), time), vec2(12.9898, 78.233))) * 43758.5453);
                if(r < 0.05){ doCrackle = true; phase = 1.1; p.extra.w = 1.1; }
            }
            if(doCrackle){
                // 单星数量: 对齐原版 10+rand*150 (上限 160)
                int nCr = 10 + int(fract(sin(seed*0.083)*43758.5) * 150.0);
                nCr = min(nCr, 160);
                int spawnedCr = 0;
                for(int c = 0; c < 160; c++){
                    if(c >= nCr) break;
                    uint ti;
                    if(!fwAllocChild(ti)) break;
                    float hc = fract(sin((seed + float(c)*7.1 + time)*0.027)*24634.1);
                    float hc2 = fract(sin((seed + float(c)*13.3)*0.041)*19283.7);
                    float hc3 = fract(sin((seed + float(c)*19.7)*0.053)*15247.3);
                    float hc4 = fract(sin((seed + float(c)*23.9)*0.067)*31415.9);
                    float cLife = 0.1 + hc * 2.0;
                    float cSize = hc2 * 80.0;             // 对齐原版: 无下限, 多数粒子很小很暗
                    float cDecay = hc3 * 50.0;            // 对齐原版: 可为 0 (粒子靠 life 终结)
                    Particle cr;
                    cr.posSize = vec4(pos, cSize);
                    cr.velLife = vec4(1.0-hc*2.0, 1.0-hc2*2.0, 1.0-hc3*2.0, cLife);
                    cr.rotation = vec4(0.0, 0.0, cLife, -0.2);
                    cr.angVel = vec4(cDecay, seed + float(c)*31.0, bombSize, float(seedT));
                    if(seedT == 6){
                        // 大椰树: 与蓝球同尺寸/速度, 仅改橙色
                        float oHue = 22.0 + hc4 * 16.0;
                        cr.typeColor = vec4(13.0, p.typeColor.y, floor(oHue) + 0.99, 0.50);
                    } else if(seedT == 4){
                        // 满天星: 一半主体色(默认黄/可自定义), 一半白
                        if(hc4 > 0.5) cr.typeColor = p.typeColor;
                        else cr.typeColor = vec4(13.0, p.typeColor.y, 0.01, 0.97);
                    } else if(seedT == 3){
                        cr.typeColor = p.typeColor;
                    } else if(seedT == 2 && hc4 > 0.5){
                        cr.typeColor = p.typeColor;
                    } else {
                        cr.typeColor = vec4(13.0, p.typeColor.y, 0.01, 0.97);
                    }
                    cr.extra = vec4(max(p.extra.x, 0.95), p.extra.y, 0.0, 2.6);
                    cr.extra2 = vec4(0.0); cr.extra3 = vec4(0.0); // #1940新槽清零
                    particles[ti] = cr;
                    spawnedCr++;
                }
                if(spawnedCr > 0){
                    if(seedT == 2) atomicAdd(fwSfx[1], 1u);
                    else if(seedT == 3) atomicAdd(fwSfx[2], 1u);
                    else atomicAdd(fwSfx[3], 1u);
                    life = 0.0; size = 0.0;
                }
            }
            // flair 拖尾: 仅普通尾迹; 大椰树跟主体色; 满天星/盘龙无; 其它白点
            if(seedT != 4 && seedT != 5 && life > 0.0){
                int nTr = (seedT == 6) ? (2 + int(clamp(trailMul, 0.2, 1.5) * 2.0)) : 1;
                nTr = min(nTr, 4);
                for(int t = 0; t < 4; t++){
                    if(t >= nTr) break;
                    uint ti;
                    if(!fwAllocChild(ti)) break;
                    float hs = fract(sin((seed + time * 7.0 + float(t)*13.0)*0.017)*43758.5);
                    float tLife = max(hs * 2.5, 0.08);
                    if(seedT == 6) tLife = 0.9 + hs * 2.2;
                    Particle tr;
                    tr.posSize = vec4(pos, 36.0 + hs * 52.0);
                    tr.velLife = vec4(0.0, 0.0, 0.0, tLife);
                    tr.rotation = vec4(0.0, 0.0, tLife, -0.2);
                    tr.angVel = vec4(10.0 + hs * 14.0, seed + hs * 100.0, bombSize, float(seedT));
                    // 拖尾配色: 多分支 (勿简化为单一主体色)
                    //   大椰树 / 部分爆球 → 主体色; 其它 → 白色 (与 crackle 同色但不走 crackle 渲染路径)
                    if(seedT == 6 || (seedT == 3 && hs > 0.5)) tr.typeColor = p.typeColor;
                    else tr.typeColor = vec4(13.0, p.typeColor.y, 0.01, 0.97);
                    tr.extra = vec4(max(p.extra.x, 0.85), p.extra.y, 0.0, 2.0);
                    tr.extra2 = vec4(0.0); tr.extra3 = vec4(0.0); // #1940新槽清零
                    particles[ti] = tr;
                }
            }
        }

        // hold(phase≥3) 允许 size=0 继续占配额; 其它零尺寸/零寿命才灭
        if(p.extra.w < 2.9 && (life <= 0.0 || size <= 0.0)){ life = 0.0; size = 0.0; }
    }

    // === 闪电: 仅领袖粒子; 整条电弧由 FS SDF 绘制 (禁段粒子铁丝/方边) ===
    if(type==9u && life > 0.0 && initLife > 1e-4){
        float phase = p.extra.w;
        if(phase > 1.5){
            // 遗留段粒子直接灭
            life = 0.0;
        } else {
            vel = vec3(0.0);
            roll = 0.0; pitch = 0.0; rollVel = 0.0;
            if(yawVel < 8.0) yawVel = max(size, 80.0);
            // 大小跟面板: 默认100; 禁强制抬到140+
            float boltScale = clamp(max(yawVel, size), 60.0, 400.0);
            size = boltScale;
            // pitchVel 复用为生长进度 0..1
            float ageL = clamp(1.0 - life/initLife, 0.0, 1.0);
            float growDur = 0.18;
            pitchVel = clamp(ageL / growDur, 0.0, 1.0);
        }
    }

    // === 近地面减速带 (轻粒子柔和接近地面) ===
    if(isLight && type!=7u && pos.y < uGround.x + 40.0 && pos.y > uGround.x) {
        float proximity = 1.0 - (pos.y - uGround.x) / 40.0;
        vel *= mix(1.0, 0.3, proximity);
        pitchVel *= mix(1.0, 0.2, proximity);
    }

    // === 背景像素边界碰撞检测 (v5: 多尺度Sobel+自适应阈值, 参考OpenCV Canny) ===
    // 真实照片多噪点: 1像素Sobel梯度太低无法区分噪声和轮廓
    // v5改进: 1) 多步长采样(3/6/12px)检测不同尺度边缘  2) alpha>0.1才检测(忽略透明区)
    // 3) 自适应: 同时检测亮度梯度和alpha边界(物体轮廓有alpha变化)
    // 像素碰撞: 烟花(type=13)永远禁碰 (否则升空/爆星被弹回并毁掉轨迹)
    // per-type 独立开关: uTypePixelCollision[type/4][type%4] > 0.5
    int ti = int(min(type, 16u));
    float pixelCollisionEnabled = uTypePixelCollision[ti/4][ti%4];
    if(pixelCollisionEnabled > 0.5 && type!=13u) {
        vec2 screenUV = (pos.xy / vec2(uCollision.w, uCollision2.x)) + 0.5;
        screenUV.y = 1.0 - screenUV.y;
        if(screenUV.x>=0.02 && screenUV.x<=0.98 && screenUV.y>=0.02 && screenUV.y<=0.98) {
            vec2 texel = 1.0 / vec2(uCollision.w, uCollision2.x);
            // 多尺度Sobel: 3px, 6px, 12px 间距
            float maxGrad = 0.0;
            vec2 bestNormal = vec2(0.0, 1.0);
            for(int scale = 0; scale < 3; scale++) {
                float stepPx = float(scale * 3 + 3); // 3, 6, 12
                vec2 e = texel * stepPx;
                // alpha通道(物体轮廓): 优先检测alpha边界
                float aTL = texture(uCollisionTex, screenUV + vec2(-e.x,-e.y)).a;
                float aTR = texture(uCollisionTex, screenUV + vec2( e.x,-e.y)).a;
                float aBL = texture(uCollisionTex, screenUV + vec2(-e.x, e.y)).a;
                float aBR = texture(uCollisionTex, screenUV + vec2( e.x, e.y)).a;
                float aML = texture(uCollisionTex, screenUV + vec2(-e.x, 0.0)).a;
                float aMR = texture(uCollisionTex, screenUV + vec2( e.x, 0.0)).a;
                float aTC = texture(uCollisionTex, screenUV + vec2( 0.0,-e.y)).a;
                float aBC = texture(uCollisionTex, screenUV + vec2( 0.0, e.y)).a;
                float sXa = (aTR + 2.0*aMR + aBR) - (aTL + 2.0*aML + aBL);
                float sYa = (aBL + 2.0*aBC + aBR) - (aTL + 2.0*aTC + aTR);
                float gradA = sqrt(sXa*sXa + sYa*sYa);
                // 亮度Sobel
                float lTL = dot(texture(uCollisionTex, screenUV + vec2(-e.x,-e.y)).rgb, vec3(0.299,0.587,0.114));
                float lTR = dot(texture(uCollisionTex, screenUV + vec2( e.x,-e.y)).rgb, vec3(0.299,0.587,0.114));
                float lBL = dot(texture(uCollisionTex, screenUV + vec2(-e.x, e.y)).rgb, vec3(0.299,0.587,0.114));
                float lBR = dot(texture(uCollisionTex, screenUV + vec2( e.x, e.y)).rgb, vec3(0.299,0.587,0.114));
                float lML = dot(texture(uCollisionTex, screenUV + vec2(-e.x, 0.0)).rgb, vec3(0.299,0.587,0.114));
                float lMR = dot(texture(uCollisionTex, screenUV + vec2( e.x, 0.0)).rgb, vec3(0.299,0.587,0.114));
                float lTC = dot(texture(uCollisionTex, screenUV + vec2( 0.0,-e.y)).rgb, vec3(0.299,0.587,0.114));
                float lBC = dot(texture(uCollisionTex, screenUV + vec2( 0.0, e.y)).rgb, vec3(0.299,0.587,0.114));
                float sXl = (lTR + 2.0*lMR + lBR) - (lTL + 2.0*lML + lBL);
                float sYl = (lBL + 2.0*lBC + lBR) - (lTL + 2.0*lTC + lTR);
                float gradL = sqrt(sXl*sXl + sYl*sYl);
                // alpha梯度优先(物体轮廓), 亮度梯度辅助
                float grad = max(gradA * 2.0, gradL);
                if(grad > maxGrad) {
                    maxGrad = grad;
                    // 使用alpha或亮度的法线(哪个梯度大用哪个)
                    if(gradA > gradL)
                        bestNormal = vec2(-sYa, sXa) / max(sqrt(sXa*sXa+sYa*sYa), 0.001);
                    else
                        bestNormal = vec2(-sYl, sXl) / max(gradL, 0.001);
                }
            }
            if(maxGrad > uCollision.x) {
                float vdotn2d = dot(vel.xy, bestNormal);
                if(vdotn2d < 0.0) {
                    vel.xy -= (0.5 + uCollision.y * 0.5) * vdotn2d * bestNormal;
                    vec2 tangent2d = vel.xy - dot(vel.xy, bestNormal)*bestNormal;
                    vel.xy -= tangent2d * (1.0-uCollision.z) * 0.5;
                    // 体积粒子禁止被碰撞大力推入镜头
                    if(isVolWx) vel.z += abs(vdotn2d) * 0.02;
                    else vel.z += abs(vdotn2d) * 0.15;
                    vel.z = clamp(vel.z, isVolWx ? -22.0 : -150.0, isVolWx ? 22.0 : 150.0);
                }
                pos.xy += bestNormal * 1.5;
            }
        }
    }

    // (窗口边界碰撞已移除 — 粒子飞出后由bounds回收)

    // === 回收死亡/越界粒子 ===
    // 烟花: 死亡延迟入栈 (防同帧复用丢槽); 子粒子出图片则 OOB 回收
    bool oob=pos.x<uBoundsMin.x||pos.x>uBoundsMax.x||pos.y<uBoundsMin.y||pos.y>uBoundsMax.y||pos.z<uBoundsMin.z||pos.z>uBoundsMax.z;
    if(type==13u){
        float halfW = uCollision.w * 0.5;
        float halfH = uCollision2.x * 0.5;
        float phaseFw = p.extra.w;
        if(phaseFw < 0.5 || phaseFw >= 2.9){
            // 壳弹/配额占位: 钳在图片内, 不 OOB 杀
            pos.x = clamp(pos.x, -halfW + 2.0, halfW - 2.0);
            pos.y = clamp(pos.y, -halfH + 2.0, halfH - 2.0);
            oob = false;
        } else {
            // 爆星/曳尾/crackle: 飞出图片即回收
            oob = (pos.x < -halfW || pos.x > halfW || pos.y < -halfH || pos.y > halfH);
        }
    }
    // 飞鸟逆风侧: 出生与销毁都在图片外部 (#1749R9风主)
    // 仅查前进方向出口: pos·dir - r > 图片半宽+60px 才杀 (bbox全出图+裕量);
    // 入口侧图外出生的鸟不受误杀(鸟不回头)。图片半宽=出生盒几何反推:
    // 盒心=ox∓(sw/2+band/2), ox=图片中心=粒子原点 → halfW=|posShape.x|-sizeDir.x/2
    // (uCollision.w=窗口宽, ImageArea/缩放下≠图片宽, 曾致图内误杀)。
    if(type==5u){
        int emIdOob = int(p.extra.y);
        int emModeOob = 0;
        if(emIdOob >= 0 && emIdOob < uEmitterWindCount)
            emModeOob = int(emitters[emIdOob].extraParams.x + 0.5);
        if(emModeOob==3){
            float halfW3 = uCollision.w * 0.5;
            float dirXO = 1.0;
            if(emIdOob >= 0 && emIdOob < uEmitterWindCount){
                float hw3 = abs(emitters[emIdOob].posShape.x)
                          - emitters[emIdOob].sizeDir.x * 0.5;
                if(hw3 > 60.0) halfW3 = hw3;            // 出生盒几何反推图片半宽
                float dcx3 = emitters[emIdOob].dirCone.x;
                if(abs(dcx3) > 0.01) dirXO = sign(dcx3);
            }
            float rB = abs(p.posSize.w);
            oob = (pos.x * dirXO - rB > halfW3 + 60.0);
        }
        // #1696: 固定位置模式 — 飞行活动范围=发射圆盘(CS上方已钳制),
        // 禁用屏幕bounds回收(圆盘可能大部分在图外, 否则圆盘边缘的鸟被误杀)
        if(emModeOob==4) oob = false;
    }
    // #1696: 昆虫固定位置模式 — 同飞鸟: 圆盘可能延伸图外, 禁用屏幕bounds回收
    // #1699: 鱼群固定位置(水下域)同理 — 圆盘/水域边界由游泳块钳制, 不按屏幕bounds误杀
    // #1778(风主#8346需求4"图片边界不得阻挡鱼游动"): 鱼群逆风侧(mode3)同样
    // 豁免 — mode3有自身恒向wrap(halfDiag3+120>窗口半宽), 但旧oob窗口边界
    // 先于wrap杀鱼: wrap线恒在窗口外(对角半长≥内接矩形) → wrap是死代码,
    // 鱼出窗口即消失=被边界"阻挡"。豁免后生命周期完全由wrap传送循环接管。
    // #1778R8c(风主#8366钦定"鱼整体出图就应该销毁, 不是触碰边界"): mode3鱼
    // 中心出图片矩形且超出鱼渲染半长=整鱼离开图片 → 立即回收; 贴边/触边鱼
    // 不受影响。出图销毁线恒在wrap传送线内侧 → R7恒向wrap成死代码自然失效
    // (dump实锤: 出图鱼在图外岸区贴图片边缘持续上游y=2→241, 即"游出水面
    // mask"观感成分)。判框与maskLocal19同源(含旋转mask分支)。
    // #1800(风主#8413-5"此逻辑要对所有模式起效果"): mask激活时整鱼出图销毁
    // 扩展到全部鱼模式 — 配套waterAt3图外贴边放行(图边/与图边
    // 重叠的mask边不阻挡, 鱼不改速度方向穿出), 出图即销毁不滞留图外(R16曾以
    // "图外=陆"硬边界防桌面巡游, 现由本销毁根治)。
    // #1800回归修复(风主#8413-7"小鱼群/大鱼群/鲑鱼群群游失效"): 全模式销毁
    // 废除 — mode4固定位置圆盘(默认半径0.5=半域)锚点/编队槽位**合法活动区
    // 本就伸出图外**(#1696豁免语义: 圆盘可大部分在图外), mode0/1/2鱼沿水贴
    // 边穿出即被销毁=群持续流血失员 → 群游观感整体失效。恢复mode3/洄游群
    // 专属销毁(恒向穿越生命周期)与非mode3的原有豁免/屏幕bounds回收; 图边
    // 放行(waterAt3贴边求值)保留 — 鱼不再被图边阻挡, 但不因出图即死。
    if(type==16u || type==6u){
        int emIdOobI = int(p.extra.y);
        int emModeOobI = 0;
        if(emIdOobI >= 0 && emIdOobI < uEmitterWindCount)
            emModeOobI = int(emitters[emIdOobI].extraParams.x + 0.5);
        int fsvOob6 = (type==6u) ? clamp(int(shapeParam + 0.5), 0, 9) : 0;
        // #1800(风主#8413-1): 洄游群(fsv9)有效模式≡mode3 — oob生命周期同源
        // (mask激活=整鱼出图销毁, 无mask=豁免屏幕bounds回收由wrap接管)
        // #1873 鱼缸: 判定用原始shapeParam(变体0-15), 动态变体10-15不误判
        // 洄游群(否则被豁免屏幕bounds回收永不回收); fsvOob6仍钳9供spS6索引
        // #1873R3: 动态类型own-domain v9=真实物种豁免洄游映射 — 否则
        // 水面mask激活时动态鱼被mask oob销毁(违反"鱼缸不受水面mask限制")
        int fishModeOob6 = (int(shapeParam + 0.5) == 9 && !aliasP) ? 3 : emModeOobI;
        if(type==6u && uWaterMaskActive > 0.5 && fishModeOob6==3){
            // #1778R19: 判框=mask矩形鱼域坐标(uFishMaskRect单源, maskLocal19
            // 同源) — 旧世界域fx=pos+W/2换算仅"图居中+RT==AABB"时
            // 成立(R13的"世界域修复"实为center==W/2时±W/2相消的意外成立),
            // 缩放即错位(图心偏移+RT封顶/量化)。
            vec2 rH19;
            vec2 l19 = maskLocal19(pos.xy, rH19);
            float spS6[10] = float[10](1.00,3.00,5.00,5.00,4.00,1.00,
                                       3.00,5.00,4.00,4.00);
            float pxS6 = max(screenScale, 0.05);
            float rF6 = size * spS6[fsvOob6] * 1.75 * pxS6 * 0.5; // 渲染半长
            // #1778R18居中式判框保留: 整鱼出图(中心超出半宽+渲染半长);
            // R19后鱼域恒为矩形心原点 → 两分支统一为居中式(旧uvLocal左上
            // 原点形式随旧fx6换算一并废除)
            oob = (abs(l19.x) > rH19.x + rF6
                || abs(l19.y) > rH19.y + rF6);
            // #1805(风主#8419"跳变"根治): 出图销毁平滑收尾 — 旧"出图即life=0
            // 瞬移消失": 侧缘出口的销毁线(x=图缘+半长)落在图片与屏幕间的桌面
            // 背景带内**可见** → 满尺寸鱼一帧消失=大小跳变。改岸线阻挡消散同款
            // (L2486): 出图鱼life钳0.66随dt衰减 → VS deathScale 0.66s平滑缩没
            // (与出生1px渐入对称), R8x消亡鱼速度衰减(4/s冻结)同步接管; life≤0
            // 走真死路径(配额归还/freeList/alive账目全不变)。衰减期oob持续
            // 成立(鱼继续远离), min幂等; 仅鱼mask销毁路径平滑, 通用bounds回收
            // (图外恒屏外不可见)/烟花/飞鸟路径语义不变。
            if(oob){
                life = min(life, 0.66);
                oob = false;   // 不瞬杀, 由life自然衰减至0回收
            }
        } else if(fishModeOob6==4 || fishModeOob6==3) oob = false;
    }
    if(life<=0.0){
        // (#1778R14: TEMP-DIAG死因码已删 — 标记只改局部life/vel, death分支
        // 无return落空后主写回写的是陈旧p(velLife只在else存活分支更新),
        // 标记永不持久化=仪器失效; oob执行性已由R13判框数学+runw25实测
        // 推翻"鱼在图外"前提(旧outRect判据忘了center偏移+旋转), 恢复真死)
        if(type==13u){
            // #1766-R5(伪壳根治,同orphan/非烟花死亡): 烟花死亡不走主写回整体96B写
            // — velLife.w=0落地瞬间槽变死, 同帧pop者(陈旧条目)96B新粒子写与主写回
            // 剩余字段交错可重组出伪壳(新粒子velLife.w>0×主写回extra.w=0壳phase)。
            // 窄写4B原子分量: 交错极限=新粒子单字段被清(误杀,有界), 无伪壳组合可能。
            // 保留 initLife>0 供 orphan 入栈; 勿清 extra.z (壳弹配额由 orphan 归还)
            if(initLife < 1e-4) initLife = 1.0;
            if(slotEpoch[idx]!=ep0) return; // 被偷取 → 偷取者独占, 放弃死态写
            particles[idx].velLife.w = 0.0;
            particles[idx].posSize.w   = 0.0;
            particles[idx].rotation.z  = initLife; // orphan标记(下帧orphan路径回收入栈)
            return;
        } else {
            // 非烟花: 先写死态再入栈, 与 orphan 同序, 防同帧复用被覆盖丢槽
            // #1915 生物网格: 死亡必释放槽位(先于入freeList — 新生儿首帧读到
            // owner=0, 不会误认旧槽位; 槽位id清零后查询立即不可见)
            // #8832: 多格占用版本(体轴分段多槽全释放)
            if(uBioGrid.x > 0.5){
                bioReleaseOwner(idx + 1u, idx);
            }
            if(p.extra.z>0.5){
                uint emId=uint(p.extra.y);
                if(emId<64u){  // #1873: 32→64 (emitterAlive[64]扩容同步, 36发射器时emId32-35泄漏配额)
                    uint old=atomicAdd(emitterAlive[emId],0xFFFFFFFFu);
                    if(old==0u)atomicAdd(emitterAlive[emId],1u);
                }
                p.extra.z=0.0;
            }
            p.velLife.w=0.0; p.rotation.z=0.0;
            // #1766-R5(伪壳根治,同orphan处): 窄写4B原子分量防与同帧pop者96B写
            // 交错撕裂出伪壳(velLife>0+extra.w=0); 交错极限=误杀新粒子(有界丢失)
            if(slotEpoch[idx]!=ep0) return;
            particles[idx].velLife.w=0.0;
            particles[idx].rotation.z=0.0;
            memoryBarrier();
            if(slotEpoch[idx]!=ep0) return; // 写回中被索取: 不入栈不计alive
            memoryBarrier();
            // #1766: 守卫同orphan处 — uMaxParticlesPhys防泄漏(见上)
            uint slot=atomicAdd(freeCount,1);
            if(slot<uint(uMaxParticlesPhys))freeIndices[slot]=idx;
            atomicAdd(aliveCount,1u);
            return;
        }
    } else {
        // === 虚幻昆虫星尘粒子 ===
        // variant >= 8 (炫彩蝶/小精灵) 飞行时持续散落星尘粒子
        // 参考烟花crackle粒子, 持续少量发射(~10/s), 颜色跟随昆虫自定义颜色
        // uTypeBuoyancy[4].y = 星尘开关 (1.0=开, 0.0=关) — per-type OR 兜底
        // #1667: 星尘 per-emitter — windEnv.w = stardustEnabled (CPU uploadEmitterData 打包),
        // 多昆虫发射器各自开关, 不再互相牵连; 无归属(emId越界)回退per-type OR值
        bool emStardust = uTypeBuoyancy[4].y > 0.5;
        {
            int emIdSd = int(p.extra.y);
            if(emIdSd >= 0 && emIdSd < uEmitterWindCount){
                emStardust = emitters[emIdSd].windEnv.w > 0.5;
            }
        }
        if(type==16u && shapeParam >= 8.0 && emStardust){
            float dustChance = fract(sin(seed * 0.017 + time * 9.7) * 43758.5453);
            if(dustChance > 0.83){ // ~17% per frame ≈ 10/s (v3: 密度加倍, 原0.915/8.5%)
                uint dustSlot;
                if(fwAllocChild(dustSlot)){
                    float insectHue = p.typeColor.z;
                    float ds = fract(sin(seed * 0.043 + time * 13.7) * 16384.0);
                    float ds2 = fract(sin(seed * 0.089 + time * 7.3) * 8192.0);
                    float ds3 = fract(sin(seed * 0.061 + time * 5.1) * 24634.1);
                    vec3 dpos = pos + vec3((ds-0.5)*size*0.8, (ds2-0.5)*size*0.5, (ds3-0.5)*size*0.4);
                    vec3 dvel = vel * 0.15 + vec3((ds-0.5)*8.0, -15.0 - ds2*10.0, (ds3-0.5)*4.0);
                    float dLife = (0.6 + ds * 1.2) * 0.333; // v3: 生命减为1/3
                    // v2: 大小减为1/3 (风主: 4~12px太大)
                    float dSize = (4.0 + ds2 * 8.0) * 0.333;
                    // v2: 颜色完全跟随昆虫自定义色参数 (无随机偏移, 不再±30°/随机色相)
                    // typeColor.z编码: 整数=hue, 小数=sat override → 直接复制昆虫的值
                    float dHue = (insectHue < 0.0) ? 222.0 : insectHue;
                    Particle dust;
                    dust.posSize = vec4(dpos, dSize);
                    dust.velLife = vec4(dvel, dLife);
                    dust.rotation = vec4(0.0, 0.0, dLife, 0.0);
                    dust.angVel = vec4(0.0, seed + ds * 100.0, 0.0, 0.0);
                    dust.typeColor = vec4(4.0, 42.0, dHue, 0.50); // type=4 Spark, texIdx=42, hue完全=昆虫
                    dust.extra = vec4(0.9, 0.0, 0.0, 0.0);
                    dust.extra2 = vec4(0.0); dust.extra3 = vec4(0.0); // #1940新槽清零
                    particles[dustSlot] = dust;
                }
            }
        }
        p.posSize=vec4(pos,size); p.velLife=vec4(vel,life);
        p.rotation=vec4(roll,pitch,initLife,rollVel);
        p.angVel.x=pitchVel; p.angVel.z=shapeParam; p.angVel.w=yawVel;
    }
    // #1766-R3: 帧内epoch被环抢bump → 槽已易主, 放弃本帧写回(丢一帧更新无害;
    // 壳/爆星永不被偷, 撕裂仅存"死拖尾×新子粒子"交错=有界无雪崩链)
    if(slotEpoch[idx]==ep0) particles[idx]=p;
}
// hotreload repro marker 1990 
// hotreload repro marker 1990b
