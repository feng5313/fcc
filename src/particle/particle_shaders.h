#pragma once
// ============================================================================
// particle_shaders.h — GPU粒子系统GLSL着色器 (v2: 3D空气动力学)
//
// v2核心改进:
//   - 粒子数据扩展为5×vec4=80字节 (增加3D旋转+角速度)
//   - 扁平粒子(树叶/花瓣/纸片)的完整空气动力学:
//     * 迎风角(AOA): pitch角定义叶片倾角
//     * 变阻力: 刀刃切风(低阻) → 钝体(高阻)
//     * 升力: 倾斜叶片产生侧向力
//     * 气动扭矩 → 颤振(tumbling) → 螺旋下降
//   - 3D Perlin风场+湍流
//   - 地面碰撞反弹
//
// 数据布局 (每粒子6*vec4=96字节):
//   posSize    xyz=3D pos, w=size
//   velLife    xyz=3D vel, w=life
//   rotation   x=roll, y=pitch, z=initLife, w=rollVel
//   angVel     x=pitchVel, y=seed, z=flatness, w=yawVel
//   typeColor  x=type, y=texIdx, z=hue, w=lightness
//   extra      x=alpha(用户透明度), yzw=unused
// ============================================================================

namespace particles {

// === Compute Shader: 3D空气动力学物理步进 (v3: 真实落叶物理) ===
// v3核心改进:
//   1. 朝向相关阻力: pitch决定迎风面积, 平展=高阻(慢), 竖立=低阻(快) →
//   间歇性下落
//   2. 动态压力驱动力矩: torque∝v², 旋转随下落加速 → 自动翻滚(autorotation)
//   3. 翻滚升力: 旋转产生侧向力 → 滑翔/飘移
//   4. 快湍流: 时间频率提高10x → 可见飘动
//   5. 地面柔和消亡: 近地面减速+淡出, 不弹跳
static const char *kCS_Physics = R"GLSL(#version 430 core
layout(local_size_x = 64) in;

struct Particle {
    vec4 posSize; vec4 velLife; vec4 rotation; vec4 angVel; vec4 typeColor; vec4 extra;
};
layout(std430, binding = 0) coherent buffer ParticleBuffer { Particle particles[]; };
layout(std430, binding = 1) coherent buffer FreeList { uint freeIndices[]; };
layout(std430, binding = 2) coherent buffer Counters {
    uint freeCount; uint aliveCount; uint emitterAlive[32]; uint fwSfx[4]; uint fwRing;
    uint fwKindAlive[10]; // 烟花随机: 各模型变体(0..9)当前壳/占位场数
    uint dbgDustTry;   // DEBUG: 星尘尝试次数
    uint dbgDustOk;    // DEBUG: 星尘成功次数
    uint dbgDustFail;  // DEBUG: 星尘fwAllocChild失败次数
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
};
uniform int uMaxParticlesPhys; // 粒子池真实大小 (用于fwAllocChild边界检查, ≠ csRange)
uniform int uTestFlags;        // auto-test调试标志: bit1=关闭身体(仅翅膀)

// 烟花子粒子 — 对齐 fireworks-master ParticlePool 环形覆盖:
// 1) freeList (陈旧活槽丢弃清堵, 不回滚 freeCount); 2) 覆盖 1.5<phase<2.9 拖尾/crackle。
// 禁抢壳弹/爆星/配额占位(phase≥3); 禁占已在 freeList 的死槽 (双重分配会瞬灭)。
// 环抢范围=span(=物理CS扫描窗口): 保证活粒子索引恒<span → 渲染/物理无需满池实例化
// (满池1M实例×昆虫mesh数千顶点会GPU饱和; 见 csRange 计算)
bool fwAllocChild(out uint ti){
    uint maxP = uint(uMaxParticlesPhys);
    uint span = max(uint(uFrameParams.y), 512u); // 物理CS窗口=本帧csRange
    for(int t = 0; t < 8; t++){
        uint pf = atomicAdd(freeCount, 0xFFFFFFFFu);
        if(pf == 0u || pf > maxP){ atomicAdd(freeCount, 1u); break; }
        uint cand = freeIndices[pf - 1u];
        if(cand < span && particles[cand].velLife.w <= 0.0){ ti = cand; return true; }
        // 陈旧条目: 已消耗, 不 restore (清堵)
    }
    uint base = atomicAdd(fwRing, 1u);
    for(int k = 0; k < 64; k++){
        uint cand = (base + uint(k) * 40503u + base * 2654435761u) % span;
        float lf = particles[cand].velLife.w;
        if(lf <= 0.0) continue;
        // 仅抢拖尾/crackle; 绝抢 phase≥3 配额占位 (否则 emitterAlive 泄漏→停发)
        if(uint(particles[cand].typeColor.x) == 13u){
            float pw = particles[cand].extra.w;
            if(pw > 1.5 && pw < 2.9){ ti = cand; return true; }
        }
    }
    return false;
}
uniform sampler2D uCollisionTex;
uniform float uHasSceneBg; // 1=背景已上传, 可供暗部亮度采样
// per-type 像素碰撞标志: 17 types packed in 5 vec4 (4 types each)
// uTypePixelCollision[type/4][type%4]: 1.0=启用像素碰撞, 0.0=禁用
uniform vec4 uTypePixelCollision[5];

vec3 hash33(vec3 p){p=vec3(dot(p,vec3(127.1,311.7,74.7)),dot(p,vec3(269.5,183.3,246.1)),dot(p,vec3(113.5,271.9,124.6)));return -1.0+2.0*fract(sin(p)*43758.5453123);}
float perlin3D(vec3 p){vec3 i=floor(p),f=fract(p);vec3 u=f*f*(3.0-2.0*f);return mix(mix(mix(dot(hash33(i),f),dot(hash33(i+vec3(1,0,0)),f-vec3(1,0,0)),u.x),mix(dot(hash33(i+vec3(0,1,0)),f-vec3(0,1,0)),dot(hash33(i+vec3(1,1,0)),f-vec3(1,1,0)),u.x),u.y),mix(mix(dot(hash33(i+vec3(0,0,1)),f-vec3(0,0,1)),dot(hash33(i+vec3(1,0,1)),f-vec3(1,0,1)),u.x),mix(dot(hash33(i+vec3(0,1,1)),f-vec3(0,1,1)),dot(hash33(i+vec3(1,1,1)),f-vec3(1,1,1)),u.x),u.y),u.z);}
float fbm3(vec3 p){float v=0.0,a=0.5;for(int i=0;i<4;i++){v+=a*perlin3D(p);p*=2.0;a*=0.5;}return v;}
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
    if(p.velLife.w<=0.0){
        // === 孤儿粒子回收 (self-healing) ===
        // rotation.z(initLife) > 0 表示待回收。必须先写回清空标记, 再入 freeList —
        // 若先入栈再写回, 同帧 spawn 复用后会被本线程死态覆盖并丢槽。
        if(p.rotation.z>0.0){
            if(p.extra.z>0.5){
                uint emId=uint(p.extra.y);
                if(emId<32u){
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
            particles[idx]=p;
            memoryBarrier();
            uint slot=atomicAdd(freeCount,1);
            if(slot<uint(uFrameParams.y))freeIndices[slot]=idx;
        }
        return;
    }

    float dt=uFrameParams.x;
    float time=uWindParams.z;
    uint type=uint(p.typeColor.x);
    float seed=p.angVel.y;
    float shapeParam=p.angVel.z;
    vec3 pos=p.posSize.xyz; vec3 vel=p.velLife.xyz;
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
    // 火焰: 禁风场平移 (歪斜=VS×风感度; 分离=发射域∝风感度)
    if(type==10u){
        windFactor = 0.0;
        turbFactor *= 0.15;
    }
    // 昆虫: 漂浮飞行 (mass=0 → 无重力, 自由飞舞)
    if(type==16u){
        gravity = 0.0;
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
    // 空气阻力系数: 从质量推导
    // 质量为0的粒子(萤火虫/蒲公英): 极低阻力, 保持灵动飞舞
    float drag;
    if (absMass < 0.01) {
        drag = 0.005;  // 萤火虫/蒲公英: 极低阻力→高速漂移→灵动飞舞
    } else {
        drag = 0.03 / max(absMass, 0.3);
    }
    // 冰雹/雨: turb 槽位已被 CPU 写成目标下落速度(px/s), 先取出再随机化真实湍流
    float fallTargetPx = 0.0;
    if(type==7u || type==8u){
        fallTargetPx = clamp(turbFactor, 80.0, 3000.0);
        turbFactor = (type==8u) ? 0.10 : 0.06;
    }
    gravity *= (0.8 + seedA * 0.4);
    if(type!=7u && type!=8u && type!=9u)
        turbFactor *= (0.6 + seedC * 0.8);

    float speed=length(vel);
    vec3 velDir=speed>0.01?vel/speed:vec3(0,-1,0);

    // === 形状分类 ===
    float aspectOrFlat = shapeParam;
    bool isFlat = (type<=3u || type==6u) && aspectOrFlat > 0.1; // 仅叶/纸/雪; 冰雹实体禁止叶气动
    bool isLight = (type<=2u || type==6u || type==7u); // Leaf/Petal/Dandelion/Snow/Rain: no bounce on ground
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
    vec3 wp = pos*uWindParams.x + vec3(0, time*uWindParams.y, 0) + noiseOffset*0.1;
    vec3 wn = vec3(perlin3D(wp), perlin3D(wp+vec3(100)), perlin3D(wp+vec3(200)));
    vec3 windForce = (uWindBase.xyz*100.0 + wn*uWindBase.w*50.0*turbFactor) * windFactor;
    // 微风/声浪风力: per-type系数(uTypeWindScale)控制各emitter的响应倍率
    // 所有粒子类型都受微风/声浪影响 (系数为0时自然不受力)
    // 注意: 不乘windFactor — windFactor只控制基础Perlin风场;
    //       微风/声浪系数本身就是per-type的独立控制, 不应被windFactor=0的类型(火/闪电/烟花)屏蔽
    // 注意2: 外部风力(微风/声浪)不乘massInv, 用与风力值匹配的固定系数;
    //        质量0的昆虫(massInv=5)不能被放大, 质量5的落叶(massInv=0.2)也不能被缩小
    {
        // uTypeWindScale: 2 types per vec4, [breezeScale, airwaveScale, ...]
        uint pairIdx = (type % 2u) * 2u;
        float breezeScale = uTypeWindScale[type/2u][pairIdx];
        float airwaveScale = uTypeWindScale[type/2u][pairIdx + 1u];
        // 微风力: 直接施加, 不经massInv, 系数含100放大
        windForce += uBreezeWind.xyz * breezeScale * 100.0;
        // 声浪力: 直接施加, 不经massInv, 系数含100放大
        windForce += uAirwaveWind.xyz * airwaveScale * 100.0;
    }
    accel += windForce;

    // --- 3. 多尺度湍流飘移 (v4: 大幅增强, 加入阵风和多层频率) ---
    // 三层频率叠加:
    //   低频: 阵风事件(2-5s周期), 改变整体飘移方向 → 大幅S形轨迹
    //   中频: 可见飘动(0.5-1s周期), 产生曲线飘落路径
    //   高频: 细微抖动(0.1-0.2s周期), 翅膀般颤动
    float turbUI = max(uWindBase.w, 0.2);
    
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
    // 萤火虫与落叶同套 2D 飘移 (压 Y); 仅略抬 Z 分量做前后景深, 禁止另写 wander/dart
    totalDrift.y *= 0.2;
    if(type==5u) totalDrift.z *= 1.35;
    // 昆虫: Z飘移增强(更多前后景深飞舞感)
    if(type==16u) totalDrift.z *= 1.4;
    accel += totalDrift * driftMag;

    // --- 3.5 昆虫鼠标交互力 ---
    // attract参数: 正=吸引绕飞, 负=驱散; 绝对值0~1对应影响半径=图片宽度×|attract|/2
    // 昆虫是活体自行飞行, 鼠标交互力与质量无关
    if(type==16u){
        vec2 mousePos = uMouse.xy;
        float attract = uMouse.z;       // -1~1: 正=吸引绕飞, 负=驱散
        float scatter = uMouse.w;       // 瞬时散开冲量
        vec2 toMouse = mousePos - pos.xy;
        float dist = length(toMouse);

        // 影响半径: |attract| × 图片宽度/2
        float imgW = uBoundsMax.x - uBoundsMin.x;
        float influenceR = abs(attract) * imgW * 0.5;

        if(dist > 1.0 && abs(attract) > 0.001 && dist < influenceR){
            vec2 dir = toMouse / dist;  // 指向鼠标的单位向量
            // falloff: 线性衰减(中心=1, 边缘=0), 不平方避免过度衰减
            float falloff = 1.0 - dist / influenceR;

            if(attract > 0.0){
                // === 吸引(正值): 绕鼠标附近飞行, 不聚点 ===
                float orbitR = mix(influenceR * 0.4, influenceR * 0.08, attract);
                float radialError = dist - orbitR;
                float radialForce = sign(radialError) * min(abs(radialError), 200.0) * 50.0 * attract * falloff;
                vec2 tangent = vec2(-dir.y, dir.x);
                float orbitSign = (fract(seed * 0.137) > 0.5) ? 1.0 : -1.0;
                float tangentForce = attract * 8000.0 * falloff * orbitSign;
                accel.xy += dir * radialForce + tangent * tangentForce;
                accel.z += sin(time * 2.0 + seed * 0.1) * attract * 300.0 * falloff;
            } else {
                // === 驱散(负值): 远离鼠标 ===
                float repelForce = attract * 15000.0 * falloff;
                accel.xy += dir * repelForce;
                accel.z += cos(time * 2.5 + seed * 0.2) * attract * 300.0 * falloff;
            }
        }

        // === 散开冲量 (鼠标点击/声浪低音) ===
        if(scatter > 0.01){
            vec2 toM = mousePos - pos.xy;
            float dist2 = length(toM);
            float falloff2 = (dist2 > 1.0) ? 1.0 / (1.0 + dist2 * dist2 * 0.000002) : 1.0;
            vec2 dir2 = (dist2 > 1.0) ? toM / dist2 : vec2(cos(seed*6.28), sin(seed*6.28));
            accel.xy -= dir2 * scatter * 12000.0 * falloff2;
            float zScatter = fract(seed * 0.731) * 2.0 - 1.0;
            accel.z += zScatter * scatter * 6000.0 * falloff2;
        }
    }

    // --- 4. 朝向相关阻力 (v3核心改进!) ---
    // 对扁平粒子: pitch≈0(平展) → 迎风面积最大 → 高阻力 → 慢速下落
    //             pitch≈π/2(竖立) → 迎风面积最小 → 低阻力 → 快速下落
    // 这个振荡产生落叶特有的"快-慢-快-慢"间歇性下落模式
    float dragK;
    if(isFlat) {
        float projArea = abs(cos(pitch)); // 投影面积: 1=平展, 0=竖立
        // drag倍率: 平展=1.0, 竖立=0.12 → 终端速度比≈3:1
        float dragMul = mix(1.0, 0.12, 1.0 - projArea*projArea);
        dragK = drag * dragMul;
    } else {
        dragK = drag;
    }
    // 冰雹/雨: 速度滑条 = 终端下落速度 (v_t=sqrt(g/dragK))
    if((type==7u || type==8u) && fallTargetPx > 1.0){
        float gAbs = max(abs(gravity), 1.0);
        dragK = gAbs / max(fallTargetPx * fallTargetPx, 100.0);
        // 压横向飘移, 冰雹要砸下来不是飘
        if(type==8u){ windFactor *= 0.25; }
    }
    // v46: 昆虫靠翅膀飞行, 不受空气阻力影响(活物自有动力)
    if(type!=16u)
        accel -= velDir * dragK * speed * speed;

    // --- 5. 翻滚升力 (v4: 大幅增强!) ---
    // 翻转的叶片产生侧向气动力 → 滑翔/蛇形轨迹效果
    if(isFlat && speed > 5.0) {
        float liftC = sin(pitch) * cos(pitch) * 2.0; // [-1,1], 45°时最大
        vec2 perp = vec2(-velDir.y, velDir.x);
        // 升力系数从0.15提高到0.5, 轻粒子升力更显著
        float liftMag = speed * abs(liftC) * massInv * 0.5 * screenScale;
        liftMag *= (0.5 + min(abs(pitchVel) * 0.1, 1.0));
        accel.x += perp.x * liftMag * sign(liftC);
        accel.y += perp.y * liftMag * sign(liftC);
    }

    // === 积分 ===
    // 烟花走 fireworks-master 物理 (下方专用块), 跳过统一积分
    if(type!=13u){
        vel += accel*dt;
        // v60: 云雾(11)/烟雾(12)风场/湍流/微风/声浪全部正常作用(统一积分);
        //      失控漂移的根治在下方type块: vel.x有界clamp(平流封顶), 而非禁风力。
        if(type==11u || type==12u){ vel.x = clamp(vel.x, -90.0, 90.0); }
        // 冰雹/雨: 强力对齐到目标下落速度 (滑条即时可见, 非只改初速)
        if((type==7u || type==8u) && fallTargetPx > 1.0){
            float vyT = -fallTargetPx * (0.92 + 0.16*seedA);
            vel.y = mix(vel.y, vyT, clamp(6.0*dt, 0.0, 1.0));
            vel.xz *= max(0.0, 1.0 - 2.5*dt);
        }
        // 速度上限(防止异常)
        float maxSpeed = 2000.0;
        if(dot(vel,vel) > maxSpeed*maxSpeed) vel = normalize(vel)*maxSpeed;
        pos += vel*dt;
    }

    // 视图跟随: 平移 + 绕图片中心缩放 (缩放漏跟会导致水花/水波相对画面偏移)
    float viewScale = uWindParams.w;
    if(abs(viewScale - 1.0) > 1e-4){
        vec2 pivot = vec2(uBoundsMin.w, uBoundsMax.w);
        pos.xy = pivot + (pos.xy - pivot) * viewScale;
        // 贴地水体尺寸随图片等比, 避免位置对齐后外观脱节
        if(type==14u || type==15u || (type==7u && p.extra.w > 0.5))
            size = clamp(size * viewScale, 2.0, 400.0);
    }
    pos.xy += uFrameParams.zw;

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
        float speedXY = length(vel.xy);
        float speed3Dval = length(vel);
        int isv = clamp(int(shapeParam + 0.5), 0, 9);
        float flapPhase = fract(seed * 0.013) * 6.2832;

        float speciesFreq[10] = float[10](
            7.0, 8.0, 9.0, 7.5, 14.0, 6.0, 28.0, 30.0, 6.5, 12.0
        );
        float baseFreq = speciesFreq[isv];
        float vfxA = uTypeBuoyancy[4].x;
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

        // === 目标驱动飞行 (核心!) ===
        // 目标用seed+floor(time/period)确定性生成, 3-20秒周期
        vec3 boundsCenter = (uBoundsMin.xyz + uBoundsMax.xyz) * 0.5;
        vec3 boundsExtent = (uBoundsMax.xyz - uBoundsMin.xyz) * 0.4;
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
            accel.xy += vec2(zx, zy) * 50.0 * activity * massInv;
        }

        // === 飞行力二次积分 ===
        vec3 flightAccel = accel - basicAccel;
        vel += flightAccel * dt;
        pos += flightAccel * dt * dt * 0.5;

        // 速度上限: per-species
        float spd3D = length(vel);
        if(spd3D > maxSpeed){ vel *= maxSpeed / spd3D; }

        // === Banking roll: 转弯倾斜 ===
        // 原理: 向心力方向倾斜 = 转弯内侧
        // 数据来源: vel.xy当前速度方向 vs 上一帧(近似用toTarget方向)
        {
            float bankFactor = 0.0;
            if(speedXY > 5.0 && distToTarget > 10.0){
                // banking = 横向加速度方向 → 用toTarget与vel的叉积判断转弯方向
                vec2 vDir = vel.xy / speedXY;
                vec2 tDir = toTarget.xy / max(distToTarget, 1.0);
                float cross = vDir.x * tDir.y - vDir.y * tDir.x;  // >0左转, <0右转
                bankFactor = clamp(cross * 2.0, -0.35, 0.35);
            }
            // 蝶类叠加翅膀拍动摇摆 (甲虫isv==5除外: 鞘翅不振动, 笨重直线飞行)
            if(isv <= 3 || isv == 4 || isv >= 8){
                bankFactor += sin(time * wingFreq * 0.5 + flapPhase) * 0.06;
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
        float rotDir = pitchVel >= 0.0 ? 1.0 : -1.0;
        if(abs(pitchVel) < 0.1) rotDir = (sin(seed*10.0) >= 0.0) ? 1.0 : -1.0;
        aeroTorquePitch = rotDir * dynamicPress * massInv * 0.5
                        + sin(time * flutterFreq * 1.5 + seed*8.0) * 45.0
                        + gustImpulse * 35.0;
        aeroTorqueYaw = sin(time * 2.0 + seed*8.0) * 8.0;
    } else if(type==6u && !grounded) {
        // 雪花翻滚: typeBounce 槽位复用为 vfxC (CPU写入); 贴地后停转
        float tumble = clamp(typeBounce, 0.0, 1.5);
        float tMul = 0.2 + tumble * 3.2;
        float spinFreq = 0.6 + tumble * 5.0;
        aeroTorquePitch = (pitchNoise * turbFactor * 10.0
                         + sin(time * spinFreq + seed*8.0) * 28.0 * tumble
                         + gustImpulse * (8.0 + 22.0 * tumble)) * tMul;
        aeroTorqueRoll = (perlin3D(vec3(seed*0.2, time*(0.4+tumble), pos.x*0.01)) * (6.0+18.0*tumble)) * tMul;
        aeroTorqueYaw = (sin(time * (0.5+tumble*3.0) + seed*15.0) * (6.0+16.0*tumble)) * tMul;
    } else if(isFlat && !grounded) {
        // 其他扁平粒子: 随机旋转 + 阵风
        aeroTorquePitch = pitchNoise * turbFactor * 12.0 + gustImpulse * 15.0;
        aeroTorqueRoll = perlin3D(vec3(seed*0.2, time*0.3, pos.x*0.01)) * 8.0;
        aeroTorqueYaw = sin(time * 0.8 + seed*15.0) * 8.0;
    }

    // 旋转积分 (闪电/烟花/昆虫自管旋转, 禁通用阻尼覆盖)
    if(type!=9u && type!=13u && type!=16u){
    if(type==6u && grounded){
        // 雪花落地: 角速度清零 + 姿态冻结 (禁继续滚)
        pitchVel = 0.0; rollVel = 0.0; yawVel = 0.0;
    } else {
    float pitchDamp = isFlat ? mix(0.86, 0.94, seedB) : 0.5;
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
    }
    // === 寿命 ===
    life -= dt;

    // === 地面碰撞 (真实物理响应驱动后续体积相位) ===
    // 雨配套假水花: 非水面区域 FS 绘制; 水面 mask 内避让 (DX 真水波), 可同屏共存
    // mesh 雨丝碰地即灭, 避免错误 mesh 相位
    float groundY = uGround.x;
    // 烟花自管物理/寿命, 禁地面阻尼毁掉 rollVel(gravity)/pitchVel(decay)
    if(type!=13u){
    if(type==7u){
        if(pos.y < groundY){
            pos.y = groundY;
            life = 0.0;
            p.extra.w = 0.0;
            vel = vec3(0.0);
        }
    } else if(pos.y < groundY) {
        pos.y = groundY;
        if(type==14u || type==15u) {
            // 独立水花/水波: 保持发射 Y, 仅阻尼水平扩散 (位置模式必须生效)
            vel.y = 0.0;
            vel.xz *= max(0.0, 1.0 - 4.0*dt);
            if(type==15u) vel = vec3(0.0);
        } else if(isLight) {
            // 轻粒子(叶/花瓣/蒲公英/雪): 柔和着陆, 不弹跳; 雪花彻底停转
            vel = vec3(vel.x*0.05, 0.0, vel.z*0.05);
            pitchVel = 0.0; rollVel = 0.0; yawVel = 0.0;
            if(type==6u) vel = vec3(0.0);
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
            float svS = clamp(p.typeColor.y - 122.0, 0.0, 9.0); // 烟模型variant(TEX_SMOKE_BASE=122)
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
            vel.x += perlin3D(vec3(seed*0.037, time*0.6, 7.7)) * 26.0 * dt;
            vel.x = clamp(vel.x, -85.0, 85.0);
            vel.z = 0.0;
            // 扩散生长: 滑条 0→5%/s, 3→130%/s; 随年龄加速 (烟囱口窄, 高处摊开)
            float growRate = mix(0.05, 1.30, growCtrl / 3.0) * (0.45 + 0.55*age);
            size = min(size * (1.0 + dt * growRate), 1000.0);
            shapeParam = clamp(age + rise*0.001, 0.0, 1.5);
        } else {
            // 烟/雾尺寸膨胀交给 FS lifeGate/grow; 物理侧只轻微胀
            float expandRate = (type==10u) ? 0.35 : 0.025; // 云雾几乎不胀, 形态靠噪声
            float sizeMax = (type==10u) ? 160.0 : 1000.0;
            size = min(size * (1.0 + dt * expandRate * (0.15 + 0.4*age)), sizeMax);
            if(type==11u){
                // v60横向: 风场/微风/声浪/湍流正常作用(积分点已加速); 叠加gentle零均值perlin微摆,
                // 平流有界clamp(慢云被风吹缓移可见, 但绝不会快速飞移)
                vel.x += perlin3D(vec3(seed*0.023 + 40.0, time*0.35, 3.3)) * 9.0 * dt;
                vel.x = clamp(vel.x, -60.0, 60.0);
                vel.z = 0.0;
                vel.y = clamp(vel.y, 0.8, 6.0); // 缓升, 禁止快冲造成「变化太快」假象
            }
            shapeParam = clamp(age + rise*0.001, 0.0, 1.5);
        }
        if(type==10u){
            // 质量0不上升; 禁风场平移 (歪斜在 FS 体积内做); 分离靠发射域
            vel.x *= max(0.0, 1.0 - 3.5*dt);
            vel.y *= max(0.0, 1.0 - 1.2*dt); // 轻微阻尼, 不主动抬升
            vel.z *= max(0.0, 1.0 - 6.0*dt);
            vel.z = clamp(vel.z, -4.0, 4.0);
            roll = 0.0; pitch = 0.0; rollVel = 0.0;
            size = min(size, 140.0);
        }
        vel.z = clamp(vel.z, -20.0, 20.0);
    }

    if(type==13u && life > 0.0 && initLife > 1e-4){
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

        if(phase < 0.5){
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
                        // 必须 fwAllocChild: freeList 耗尽时抢拖尾槽, 避免爆星残缺
                        if(!fwAllocChild(ti)) break;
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
            if(seedT != 5 && bombSize > 250.0 && life < kCrackleLifeThr && ageRatio > 0.8 && abs(phase - 1.0) < 0.05){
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
    if(life<=0.0||oob){
        if(type==13u){
            p.velLife.w = 0.0;
            p.posSize.w = 0.0;
            // 保留 initLife>0 供 orphan 入栈; 勿清 extra.z (壳弹配额由 orphan 归还)
            if(initLife < 1e-4) initLife = 1.0;
            p.rotation = vec4(0.0, 0.0, initLife, 0.0);
        } else {
            // 非烟花: 先写死态再入栈, 与 orphan 同序, 防同帧复用被覆盖丢槽
            if(p.extra.z>0.5){
                uint emId=uint(p.extra.y);
                if(emId<32u){
                    uint old=atomicAdd(emitterAlive[emId],0xFFFFFFFFu);
                    if(old==0u)atomicAdd(emitterAlive[emId],1u);
                }
                p.extra.z=0.0;
            }
            p.velLife.w=0.0; p.rotation.z=0.0;
            particles[idx]=p;
            memoryBarrier();
            uint slot=atomicAdd(freeCount,1);
            if(slot<uint(uFrameParams.y))freeIndices[slot]=idx;
            atomicAdd(aliveCount,1u);
            return;
        }
    } else {
        // === 虚幻昆虫星尘粒子 ===
        // variant >= 8 (炫彩蝶/小精灵) 飞行时持续散落星尘粒子
        // 参考烟花crackle粒子, 持续少量发射(~10/s), 颜色跟随昆虫自定义颜色
        // uTypeBuoyancy[4].y = 星尘开关 (1.0=开, 0.0=关)
        if(type==16u && shapeParam >= 8.0 && uTypeBuoyancy[4].y > 0.5){
            float dustChance = fract(sin(seed * 0.017 + time * 9.7) * 43758.5453);
            if(dustChance > 0.83){ // ~17% per frame ≈ 10/s (v3: 密度加倍, 原0.915/8.5%)
                atomicAdd(dbgDustTry, 1u);
                uint dustSlot;
                if(fwAllocChild(dustSlot)){
                    atomicAdd(dbgDustOk, 1u);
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
                    particles[dustSlot] = dust;
                } else {
                    atomicAdd(dbgDustFail, 1u);
                }
            }
        }
        p.posSize=vec4(pos,size); p.velLife=vec4(vel,life);
        p.rotation=vec4(roll,pitch,initLife,rollVel);
        p.angVel.x=pitchVel; p.angVel.z=shapeParam; p.angVel.w=yawVel;
    }
    particles[idx]=p;
}
)GLSL";

// === Compute Shader: 粒子发射 (v2: 3D旋转初始化) ===
static const char *kCS_Emit = R"GLSL(#version 430 core
layout(local_size_x=64) in;
struct Particle{vec4 posSize,velLife,rotation,angVel,typeColor,extra;};
layout(std430,binding=0) buffer ParticleBuffer{Particle particles[];};
layout(std430,binding=1) buffer FreeList{uint freeIndices[];};
layout(std430,binding=2) buffer Counters{
    uint freeCount;uint aliveCount;uint emitterAlive[32];uint fwSfx[4];uint fwRing;
    uint fwKindAlive[10];
    uint dbgDustTry; uint dbgDustOk; uint dbgDustFail; // DEBUG: 与Physics CS一致
};
struct EmitterGPU{vec4 posShape,sizeDir,velParams,typeParams,lifeParams,emitParams,extraParams,dirCone;};
layout(std140) uniform EmitUniform{uint uEmitterCount,uMaxParticles,uAliveLimit,uTimeSeed; float uElapsedTime;};
layout(std430,binding=3) readonly buffer EmitterBuffer{EmitterGPU emitters[];};
uint rngState;
uint xs(){rngState^=rngState<<13;rngState^=rngState>>17;rngState^=rngState<<5;return rngState;}
float rnd(){return float(xs())/4294967296.0;}
uniform int uPhysRange; // 物理CS扫描窗口 (=csRange): 环抢范围, 保证活粒子索引恒<窗口
bool fwAllocChild(out uint ti){
    uint span = max(uint(uPhysRange), 512u);
    for(int t=0;t<8;t++){
        uint pf=atomicAdd(freeCount,0xFFFFFFFFu);
        if(pf==0u||pf>uMaxParticles){atomicAdd(freeCount,1u);break;}
        uint cand=freeIndices[pf-1u];
        if(cand<span&&particles[cand].velLife.w<=0.0){ti=cand;return true;}
        // 陈旧条目丢弃, 不 restore
    }
    uint base=atomicAdd(fwRing,1u);
    for(int k=0;k<64;k++){
        uint cand=(base+uint(k)*40503u+base*2654435761u)%span;
        float lf=particles[cand].velLife.w;
        if(lf<=0.0)continue;
        // 仅抢普通拖尾 (phase 1.5~2.4); 绝不抢 crackle (phase≥2.5) 让其完整活到 life 终结,
        // 也绝不抢 phase≥3 配额占位 (否则 emitterAlive 泄漏→停发)
        if(uint(particles[cand].typeColor.x)==13u){
            float pw=particles[cand].extra.w;
            if(pw>1.5&&pw<2.4){ti=cand;return true;}
        }
    }
    return false;
}
// spanE: 主粒子/子粒子共用的窗口限制 (与fwAllocChild同一不变量)
void main(){
    uint ei=gl_GlobalInvocationID.x; uint acc=0; int em=-1; uint li=0;
    for(uint i=0;i<uEmitterCount;i++){uint c=uint(emitters[i].emitParams.x);if(ei<acc+c){em=int(i);li=ei-acc;break;}acc+=c;}
    if(em<0)return;
    EmitterGPU e=emitters[em];
    // === 每发射器配额 (先于freeList, 避免全局aliveLimit回退破坏空闲栈) ===
    // velParams.x = maxParticles; 无全局和时第一个发射器会占满配额导致后续"停止发射"
    uint emMax=uint(max(e.velParams.x,0.0));
    if(emMax>0u){
        uint prevAlive=atomicAdd(emitterAlive[em],1u);
        if(prevAlive>=emMax){atomicAdd(emitterAlive[em],0xFFFFFFFFu);return;}
    }
    uint pi=0xFFFFFFFFu;
    // 主粒子也限制在物理CS窗口内 (与fwAllocChild同一不变量: 活粒子索引恒<窗口)
    // freeList 逆序初始化 → 窗口内死槽天然被优先弹出, 仅陈旧高索引条目被跳过
    uint spanE = max(uint(uPhysRange), 512u);
    for(int t=0;t<8;t++){
        uint prevFree=atomicAdd(freeCount,0xFFFFFFFFu);
        if(prevFree==0u||prevFree>uMaxParticles){
            atomicAdd(freeCount,1u);
            break;
        }
        uint cand=freeIndices[prevFree-1u];
        if(cand<spanE && particles[cand].velLife.w<=0.0){ pi=cand; break; }
        // 陈旧活槽: 丢弃不清 count, 继续找下一个
    }
    if(pi>=uMaxParticles){
        if(emMax>0u)atomicAdd(emitterAlive[em],0xFFFFFFFFu);
        return;
    }
    rngState=uint(pi*2654435761u+ei*40503u+li*65521u+uTimeSeed);
    vec3 pos=e.posShape.xyz; uint sh=uint(e.posShape.w); vec3 sz=e.sizeDir.xyz;
    if(sh==1)pos+=vec3((rnd()-0.5)*sz.x,(rnd()-0.5)*sz.y,(rnd()-0.5)*sz.z);
    else if(sh==2){float t=rnd()*6.2832,ph=acos(2.0*rnd()-1.0),r=pow(rnd(),1.0/3.0);pos+=vec3(r*sin(ph)*cos(t)*sz.x,r*sin(ph)*sin(t)*sz.y,r*cos(ph)*sz.z);}
    else if(sh==3){float a=rnd()*6.2832,r=sqrt(rnd());pos+=vec3(cos(a)*r*sz.x,0,sin(a)*r*sz.z);}
    else if(sh==5){float a=rnd()*e.dirCone.w,az=rnd()*6.2832,r=tan(a)*sz.y;pos+=vec3(cos(az)*r,0,sin(az)*r);}
    vec3 dir=e.dirCone.xyz; float cr=e.dirCone.w;
    if(cr>0.0){float t=rnd()*cr,ph=rnd()*6.2832;dir=normalize(dir+vec3(sin(t)*cos(ph),sin(t)*sin(ph),cos(t))*0.5);}
    float sp=e.emitParams.y+(rnd()-0.5)*2.0*e.emitParams.z;
    vec3 vel=dir*sp;
    float life=max(e.lifeParams.x+(rnd()-0.5)*2.0*e.lifeParams.y,0.1);
    float initLife=life;
    // (原initialFill首批寿命截断已移除: 它让前80%配额的粒子寿命被随机缩短,
    //  与后继粒子参数不一致; 死亡时间随机化已由 lifeVariance 提供)
    float psize=e.lifeParams.z+(rnd()-0.5)*2.0*e.lifeParams.w;
    uint pt=uint(e.typeParams.x);
    float shapeParam=0.0, irv=0.0, ipv=0.0, iyv=0.0;
    float initPitch=0.0;
    // shapeParam编码: angVel.z
    // 对于叶子/花瓣: shapeParam = aspect ratio (length/width ratio, <1=长条, >1=宽圆)
    // texIdx先计算(需要用于形状参数)
    // 每种类型的实际变体数 (与纹理生成一致)
    // Leaf 10种, Petal 12种, Spark/Firefly/Rain 各1种, 其余10种
    float numVariants = (pt==0u) ? 10.0 : (pt==1u) ? 12.0
                   : (pt==4u||pt==5u||pt==7u) ? 1.0 : 10.0;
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
            if (fwKindAlive[k] > 0u) { activeMask |= (1u << k); nActive++; }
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
    }
    uint variant = uint(max(0.0, texIdx - typeBase));
    switch(pt){
        case 0: { // Leaf — aspect ratio决定空气动力学行为
            float la[10]=float[10](0.35,1.08,0.40,1.05,1.28,1.05,1.14,0.59,0.55,0.65);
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
            float pa[12]=float[12](1.05,0.78,0.78,0.42,0.88,0.18,0.22,0.48,0.68,1.05,0.95,0.82);
            float psz[12]=float[12](0.736,0.65,0.78,1.344,0.42,1.55,0.95,0.52,0.85,0.736,0.55,0.40);
            uint vi=min(variant,11u);
            shapeParam = pa[vi];
            psize *= psz[vi];
            initPitch=rnd()*3.14159;
            irv=(rnd()-0.5)*3.0; ipv=(rnd()-0.5)*2.0; iyv=(rnd()-0.5)*3.0;
            break;
        }
        case 2: shapeParam=0.3; initPitch=rnd()*3.14159; irv=(rnd()-0.5)*1.5; ipv=(rnd()-0.5)*1.0; iyv=(rnd()-0.5)*2.0; break;
        case 3: { // Paper: shapeParam varies by variant for mesh VS deformation
            float pa[10]=float[10](1.4,0.7,1.0,0.5,1.2,0.9,0.3,1.5,0.6,0.25);
            shapeParam = pa[min(variant,9u)];
            initPitch=rnd()*3.14159; // 扁平粒子: 随机初始倾角
            irv=(rnd()-0.5)*8.0; ipv=(rnd()-0.5)*5.0; iyv=(rnd()-0.5)*3.0;
            break;
        }
        case 4: shapeParam=0.0; break;                  // Spark: 圆形billboard
        case 5: shapeParam=0.0; iyv=(rnd()-0.5)*1.0; break; // Firefly: 圆形发光billboard (移动同落叶飘移+Z)
        case 6: // Snow: 双面 billboard; shapeParam>0.1 → 扁平气动翻滚
            shapeParam=0.9; initPitch=rnd()*3.14159;
            irv=(rnd()-0.5)*2.0; ipv=(rnd()-0.5)*1.5; iyv=(rnd()-0.5)*1.5;
            break;
        case 7: shapeParam=0.0; break;                  // Rain: 条状billboard
        case 8: { // Hail: 10种相对大小
            float hsz[10]=float[10](1.00,0.72,1.18,0.88,1.35,0.52,1.50,0.78,1.10,0.95);
            psize *= hsz[min(variant,9u)];
            shapeParam=0.15+rnd()*0.35; initPitch=rnd()*3.14159;
            irv=(rnd()-0.5)*6.0; ipv=(rnd()-0.5)*5.0; iyv=(rnd()-0.5)*4.0; break;
        }
        case 9: {
            // 闪电领袖: 大 billboard 画整条折线电弧
            shapeParam=float(min(variant,9u));
            psize = clamp(psize, 140.0, 520.0);
            life = mix(0.40, 0.70, rnd());
            initLife = life;
            vel = vec3(0.0);
            iyv = psize;
            ipv = 0.0;
            irv = 0.0;
            break;
        }
        case 10: {
            float fsz[10]=float[10](1.35,0.55,0.95,1.55,0.70,0.85,0.80,1.10,0.42,1.70);
            psize *= fsz[min(variant,9u)];
            shapeParam=float(min(variant,9u)); irv=(rnd()-0.5)*0.3; break;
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
            float maxSizeCur = min(maxS, 20.0 + floor(launchCount) * 20.0);
            float bsz = 20.0 + rnd() * maxSizeCur;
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
            vel = vec3(0.0, 10.0 + min(bsz / 30.0, 7.0), 0.0);
            life = 20.0; initLife = 20.0;
            // 盘龙: 隐形引导壳, 持续螺旋上冲 (无迫击炮火星/无开爆)
            if(abs(seedF - 5.0) < 0.5){
                psize = 0.25;
                irv = -0.5;
                vel = vec3(0.0, 12.0 + min(bsz / 40.0, 5.0), 0.0);
            }
            break;
        }
        case 14: shapeParam=0.75+rnd()*0.7; break; // Splash: 撞击强度
        case 15: shapeParam=0.65+rnd()*0.55; break; // Ripple: 扩散强度
        case 16: {
            // 昆虫: 飞行模式 — 漂浮 + 随机方向 + 翅膀扇动
            shapeParam = float(variant); // 记录变体索引供VS/FS使用
            irv = (rnd()-0.5)*1.0;
            ipv = 0.0;  // 不翻滚
            iyv = (rnd()-0.5)*1.0; // 轻微偏航
            break;
        }
    }
    // 体积天气: 严格限制冲向镜头的 Z 速度/尺寸 (防遮蔽+掉帧); 雪花/闪电走 billboard
    bool isVolType = ((pt>=7u && pt<=12u) && pt!=8u && pt!=9u) || pt==14u || pt==15u;
    if(pt==6u){
        // 雪花: size=半宽px@1080, 与 UI 滑条一致 (禁旧体积路径 6~36 硬钳谎报)
        psize = clamp(psize, 4.0, 150.0);
    }
    if(isVolType){
        vel.z = clamp(vel.z + (rnd()-0.5)*sp*0.04, -18.0, 18.0);
        if(pt==7u) psize = clamp(psize, 4.0, 16.0);
        else if(pt==10u) psize = clamp(psize, 60.0, 220.0);
        else if(pt==11u || pt==12u){
            // 语义: paramSize = 云絮团块半宽(像素)
            // v58烟雾: 发射时随机30%~100%体量(此后CS按年龄扩散生长, VS不重算)
            // 云雾(11): VS 每帧用 uTypeVfx[11].w 重算(保留原逻辑)
            if(pt==12u){
                float D=max(e.lifeParams.z, 0.0);
                psize = mix(D*0.30, D, rnd());
                psize = clamp(psize, 4.0, 1500.0);
            } else {
                float D=max(e.lifeParams.z, 0.0);
                psize=D;
                psize=clamp(psize, 0.0, 1500.0);
            }
         }
         else if(pt==14u) psize = clamp(psize, 36.0, 88.0);
        else if(pt==15u) psize = clamp(psize, 42.0, 100.0);
        else if(pt==8u) psize = clamp(psize, 5.0, 24.0);
        else psize = clamp(psize, 6.0, 36.0);
        if(pt==10u) life = min(life, 1.8);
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
                if(sv<=2u){                // 水蒸气(0-2): 大团蓬松
                    psize *= mix(0.85, 1.20, rnd());
                    life = clamp(life*0.95, 2.0, 30.0);
                } else if(sv<=5u){         // 热雾(3-5): 宽展薄纱
                    psize *= mix(1.05, 1.35, rnd());
                    life = clamp(life*1.15, 2.0, 30.0);
                } else if(sv==6u || sv==8u || sv==9u){ // 炊烟/青烟/蜡烛: 细瘦
                    psize *= mix(0.42, 0.68, rnd());
                    life = clamp(life*0.90, 2.0, 30.0);
                } else {                   // 黑烟(7): 粗大浓重
                    psize *= mix(1.00, 1.40, rnd());
                    life = clamp(life*1.20, 2.0, 30.0);
                }
            } else {
                vel.y = max(abs(vel.y), 6.0) * 0.35;
            }
            if(pt==11u){
                uint sv=min(variant, 9u);
                if(sv<=1u){ // 水蒸气: 更快上升、略瘦
                    vel.y = max(abs(vel.y), 9.0) * 0.55;
                    psize *= mix(0.70, 0.95, rnd());
                } else if(sv==4u || sv==5u){ // 白云: 慢漂、更大更蓬
                    vel.y = max(abs(vel.y), 2.5) * 0.16;
                    vel.x *= 0.35;
                    psize *= (sv==4u) ? mix(1.05, 1.35, rnd()) : mix(1.20, 1.55, rnd());
                    psize=clamp(psize, 0.0, 1500.0);
                } else if(sv>=8u){ // 雾气: 几乎不升、很散
                    vel.y = max(abs(vel.y), 1.5) * 0.12;
                    psize *= mix(1.10, 1.40, rnd());
                    psize=clamp(psize, 0.0, 1500.0);
                }
            }
        }
        initLife = life;
    } else {
        if(pt!=9u) vel.z += (rnd()-0.5)*sp*0.3;
        if(pt==9u){ vel=vec3(0.0); psize=clamp(psize, 140.0, 520.0); iyv=psize; initPitch=0.0; irv=0.0; life=min(life, 0.90); initLife=life; }
    }
    Particle p;
    p.posSize=vec4(pos,psize); p.velLife=vec4(vel,life);
    // 闪电/烟花/火焰: 禁止随机 roll (否则带状/电弧绕心拧转、方边外露)
    float initRoll = (pt==9u || pt==10u || pt==13u) ? 0.0 : rnd()*6.2832;
    if(pt==9u || pt==10u){ initPitch=0.0; irv=0.0; }
    if(pt==13u){ initPitch=0.0; } // 保留 irv=gravity (fireworks-master)
    p.rotation=vec4(initRoll,initPitch,life,irv); // pitch: 扁平粒子随机倾角, billboard类型=0
    p.angVel=vec4(ipv,rnd()*1000.0,shapeParam,iyv);  // w=初始yawVel; 烟花=seed
    p.typeColor=vec4(e.typeParams.x,texIdx,e.typeParams.z,e.typeParams.w);
    // 烟花随机色: 禁止白色主粒子 — 仅彩色 (S=0.99 L=0.5)
    if(pt==13u && e.typeParams.z < 0.0){
        const int N = 13;
        float fH[13] = float[13](
            2.0, 8.0, 28.0, 32.0, 48.0, 55.0,
            128.0, 135.0,
            215.0, 222.0,
            290.0, 300.0,
            330.0
        );
        int ci = int(floor(rnd() * float(N)));
        ci = clamp(ci, 0, N - 1);
        // 彩色: S=0.99 L=0.5
        p.typeColor = vec4(13.0, texIdx, floor(fH[ci]) + 0.99, 0.50);
        // 特殊模型在随机池中保留经典主体色, 便于辨认效果
        if(abs(iyv - 4.0) < 0.5) p.typeColor = vec4(13.0, texIdx, 55.99, 0.50);      // 满天星 黄
        else if(abs(iyv - 5.0) < 0.5) p.typeColor = vec4(13.0, texIdx, 55.99, 0.50); // 盘龙 黄
        else if(abs(iyv - 6.0) < 0.5) p.typeColor = vec4(13.0, texIdx, 128.99, 0.50); // 大椰树 绿
    } else if(pt==13u){
        // 非随机模型: 完整尊重自定义主体色 (H/S/L), 不强制冲成 S=1 L=0.5
        float hInt = floor(e.typeParams.z);
        float sIn = fract(e.typeParams.z);
        if(sIn < 0.001) sIn = 0.0;
        float sUse = clamp(sIn, 0.0, 0.99);
        float L = clamp(e.typeParams.w, 0.0, 1.0);
        // 禁止白色主粒子: 低饱和+高亮度 → 提升饱和度并限制亮度
        if(sUse < 0.15 && L > 0.82){
            sUse = max(sUse, 0.15);
            L = min(L, 0.80);
        }
        if(sUse < 0.01) sUse = 0.01; // 避免 VS 着色当成无色崩掉
        p.typeColor = vec4(13.0, texIdx, hInt + sUse, L);
    }
    float phaseW = 0.0;
    if(uint(e.typeParams.x)==14u) phaseW = 1.0; // Splash
    if(uint(e.typeParams.x)==15u) phaseW = 2.0; // Ripple
    p.extra=vec4(e.sizeDir.w,float(em),1.0,phaseW); // x=alpha, y=发射器索引, z=1已计入配额, w=水花/水波相位
    particles[pi]=p;
    // 烟花壳占配额: 计入随机种类存活数 (与 orphan 归还成对)
    if(pt==13u){
        uint vk=min(variant,9u);
        atomicAdd(fwKindAlive[vk],1u);
    }
    // fireworks-master mortarEffect: 升空音 + 少量地面火星 (禁 80 颗抽干 freeList)
    // 盘龙升天无普通升空/迫击炮火星
    if(pt==13u && abs(iyv - 5.0) > 0.5){
        atomicAdd(fwSfx[0], 1u);
        int nM = 12 + int(rnd()*12.0);
        nM = min(nM, 24);
        for(int m=0;m<24;m++){
            if(m>=nM) break;
            uint mi;
            if(!fwAllocChild(mi)) break;
            float hm=rnd();
            float mLife=max(hm*2.5,0.12);
            Particle mp;
            mp.posSize=vec4(pos.x+(rnd()-0.5)*16.0, pos.y+rnd()*6.0, pos.z+(rnd()-0.5)*16.0, 10.0+hm*22.0);
            mp.velLife=vec4(0.0,0.0,0.0,mLife);
            mp.rotation=vec4(0.0,0.0,mLife,rnd()*0.6);
            mp.angVel=vec4(20.0+rnd()*20.0, rnd()*1000.0, psize, iyv);
            mp.typeColor=vec4(13.0, texIdx, 30.05, 0.35);
            mp.extra=vec4(e.sizeDir.w,float(em),0.0,2.0);
            particles[mi]=mp;
        }
    }
}

)GLSL";

// === Compute Shader: 活粒子压缩分类 (GPU-driven 渲染前置pass) ===
// 扫描 [0, uScanRange) 窗口, life>0 的粒子按渲染pass分类压缩到双索引列表:
//   meshIdx(binding=6): t0,1,2,3,8,11,12,16 → 合并mesh pass (VS按type选mesh范围)
//   bbIdx  (binding=8): t4,5,6,9,10,13     → billboard pass
//   t7雨/t14水花/t15水波走独立fullscreen pass, 不入列表 (零实例开销)
// 计数: meshAlive[0]/bbAlive[1]/hailAlive[2], CPU帧首回读→下帧各pass实例数。
// 分类的必要性: 烟花(t13)爆发2万+活粒子时, 若mesh pass仍按总活数实例化,
// 2880顶点×6.4万实例=1.8亿VS顶点(halo再×2) → 30fps。分流后mesh pass实例数
// 与烟花无关, FPS稳定。
static const char *kCS_Compact = R"GLSL(#version 430 core
layout(local_size_x = 64) in;
struct Particle { vec4 posSize; vec4 velLife; vec4 rotation; vec4 angVel; vec4 typeColor; vec4 extra; };
layout(std430, binding=0) readonly buffer ParticleBuffer { Particle particles[]; };
layout(std430, binding=6) buffer MeshDrawIndices { uint meshIdx[]; };
layout(std430, binding=8) buffer BbDrawIndices { uint bbIdx[]; };
layout(std430, binding=9) buffer HailDrawIndices { uint hailIdx[]; }; // v58: t8专属(排序后meshIdx顺序≠分类顺序, 冰雹深度pass需专属列表)
layout(std430, binding=7) buffer AliveCounter {
    uint meshAlive;   // [0] 合并mesh pass实例数 (t0,1,2,3,11,12,16)
    uint bbAlive;     // [1] billboard pass实例数 (t4,5,6,9,10,13)
    uint hailAlive;   // [2] 冰雹写深度pass实例数 (t8, 同时计入meshAlive)
};
uniform int uScanRange;
void main() {
    uint idx = gl_GlobalInvocationID.x;
    if (idx >= uint(uScanRange)) return;
    float life = particles[idx].velLife.w;
    if (life <= 0.0) return;
    uint t = uint(particles[idx].typeColor.x);
    if (t==0u||t==1u||t==2u||t==3u||t==8u||t==11u||t==12u||t==16u) {
        uint slot = atomicAdd(meshAlive, 1u);
        meshIdx[slot] = idx;
        if (t == 8u) {
            uint hslot = atomicAdd(hailAlive, 1u);
            hailIdx[hslot] = idx;
        }
    } else if (t==4u||t==5u||t==6u||t==9u||t==10u||t==13u) {
        uint slot = atomicAdd(bbAlive, 1u);
        bbIdx[slot] = idx;
    }
}
)GLSL";

// === v58b: 索引列表哨兵填充 CS — 排序前置pass ===
// 物理把 [meshAlive(本帧GPU活数), uPadded) 槽写入 0xffffffff 哨兵(key=+inf)。
// 必须物理填: bitonic网络含降序中间run, +inf哨兵会暂时上浮进有效区; 若只在
// 读侧虚拟化, swap会把有效条目挤入stale区永久丢失 → 粒子"消失又闪现"。
// 物理填+纯排序: 条目只在数组内重排, 最终升序把哨兵沉到尾部, 零丢失。
static const char *kCS_FillSentinel = R"GLSL(#version 430 core
layout(local_size_x = 256) in;
layout(std430, binding=6) buffer MeshDrawIndices { uint meshIdx[]; };
layout(std430, binding=8) buffer BbDrawIndices { uint bbIdx[]; };
layout(std430, binding=7) readonly buffer AliveCounter { uint meshAlive; uint bbAlive; uint hailAlive; };
uniform int uPadded;   // 2的幂排序范围
uniform int uMode;     // 0=填meshIdx, 1=填bbIdx
void main() {
    uint i = gl_GlobalInvocationID.x;
    if (i >= uint(uPadded)) return;
    if (uMode == 0) {
        if (i >= meshAlive) meshIdx[i] = 0xffffffffu;
    } else {
        if (i >= bbAlive) bbIdx[i] = 0xffffffffu;
    }
}
)GLSL";

// === v58b: mesh pass 深度排序 (bitonic) — 透明粒子绘制顺序稳定, 消除交叠闪烁 ===
// 键 = -pos.z → 升序 = z降序 = 远(z大)在前 → 实例0先画远处, over混合正确
// (引擎深度: z大=远; 透明over要求远先画近后画)
// 前置: kCS_FillSentinel 已把 [meshAlive, uPadded) 物理填哨兵 → 本CS纯排序,
// 有效条目永不出数组(中间降序run里哨兵上浮无害, 最终升序必沉尾), VS过滤哨兵
static const char *kCS_MeshSort = R"GLSL(#version 430 core
layout(local_size_x = 256) in;
struct Particle { vec4 posSize; vec4 velLife; vec4 rotation; vec4 angVel; vec4 typeColor; vec4 extra; };
layout(std430, binding=0) readonly buffer ParticleBuffer { Particle particles[]; };
layout(std430, binding=6) buffer MeshDrawIndices { uint meshIdx[]; };
uniform int uCount;      // 排序范围 (2的幂, 含哨兵)
uniform int uStage;      // bitonic 阶段 k (外层)
uniform int uPass;       // bitonic 子步 j (内层)
void main() {
    uint i = gl_GlobalInvocationID.x;
    if (i >= uint(uCount)) return;
    uint k = uint(uStage);
    uint j = uint(uPass);
    uint l = i ^ j;
    if (l <= i) return;
    bool ascending = (i & k) == 0u;
    uint ai = meshIdx[i];
    uint al = meshIdx[l];
    float ka = (ai == 0xffffffffu) ? 1e30 : -particles[ai].posSize.z;  // 负z升序=z降序=远→近
    float kl = (al == 0xffffffffu) ? 1e30 : -particles[al].posSize.z;
    if ((ka > kl) == ascending) {
        meshIdx[i] = al;
        meshIdx[l] = ai;
    }
}
)GLSL";

// === v58b: billboard pass 深度排序 (bitonic) — 纯排序(哨兵由fill CS物理填) ===
// 键 = 渲染深度: billboard VS 先把 pos 绕X旋转(视角俯仰) → z2 = y*sa + z*ca,
// NDC深度用 z2 → 排序键必须同键; 取-z2升序 = z2降序 = 远→近(over正确)
static const char *kCS_BbSort = R"GLSL(#version 430 core
layout(local_size_x = 256) in;
struct Particle { vec4 posSize; vec4 velLife; vec4 rotation; vec4 angVel; vec4 typeColor; vec4 extra; };
layout(std430, binding=0) readonly buffer ParticleBuffer { Particle particles[]; };
layout(std430, binding=8) buffer BbDrawIndices { uint bbIdx[]; };
uniform int uCount;
uniform int uStage;
uniform int uPass;
uniform float uViewAngle; // 与 billboard VS 相同的视角俯仰
float bbDepth(uint ai) {
    vec3 p = particles[ai].posSize.xyz;
    float t = clamp(uViewAngle, 0.0, 1.0);
    float pitchCam = (t < 0.5) ? mix(1.10, 0.0, t*2.0) : mix(0.0, -0.50, (t-0.5)*2.0);
    return -(p.y * sin(pitchCam) + p.z * cos(pitchCam));  // 负z2升序=z2降序=远→近
}
void main() {
    uint i = gl_GlobalInvocationID.x;
    if (i >= uint(uCount)) return;
    uint k = uint(uStage);
    uint j = uint(uPass);
    uint l = i ^ j;
    if (l <= i) return;
    bool ascending = (i & k) == 0u;
    uint ai = bbIdx[i];
    uint al = bbIdx[l];
    float ka = (ai == 0xffffffffu) ? 1e30 : bbDepth(ai);
    float kl = (al == 0xffffffffu) ? 1e30 : bbDepth(al);
    if ((ka > kl) == ascending) {
        bbIdx[i] = al;
        bbIdx[l] = ai;
    }
}
)GLSL";

// === 渲染VS: 3D billboard + 翻转效果 ===
static const char *kVS_Particle = R"GLSL(#version 430 core
layout(std430, binding=0) readonly buffer ParticleBuffer{ float particleData[]; };
layout(std430, binding=8) readonly buffer BbDrawIndices { uint bbIdx[]; };
vec2 qo[4]=vec2[4](vec2(-0.5,-0.5),vec2(0.5,-0.5),vec2(0.5,0.5),vec2(-0.5,0.5));
vec2 qu[4]=vec2[4](vec2(0,0),vec2(1,0),vec2(1,1),vec2(0,1));
uniform vec2 uScreenSize;
uniform int uSkipMeshTypes;
uniform float uTime;
uniform float uFwTrail; // 烟花曳尾长度 (vfxB)
uniform vec2 uEnvWind; // 火焰 VS 顶点风偏剪切
uniform float uFireWindFactor; // 火焰风感度 0~1 (乘歪斜幅度)
uniform vec4 uTypeVfx[17]; // 雪花蓬松→尺寸等 (含type16昆虫)
uniform float uViewAngle; // 0=俯视 … 0.5=平视 … 1=仰视
out vec2 vUV; out vec4 vColor; flat out int vTexIdx;
out float vLifeRatio; out float vGlow; out float vFlipScale;
out float vBlink;
out float vSeed;
out float vSplash;
flat out uint vType;
flat out int vAtlasColor; // 1=随机模型: 用贴图色, 禁止伪青色哨兵
flat out float vBillRs; // billboard 半宽(像素), 供闪电 3px 热芯
vec3 typeClassicRGB(uint type){
    if(type==4u) return vec3(1.00, 0.72, 0.12); // 火星橙黄
    if(type==5u) return vec3(1.00, 0.90, 0.22); // 萤火虫暖黄
    if(type==6u) return vec3(0.96, 0.97, 0.98); // 雪白
    if(type==7u) return vec3(0.90, 0.92, 0.94); // 近无色水
    if(type==8u) return vec3(0.93, 0.94, 0.95);
    if(type==9u) return vec3(1.00, 0.97, 0.88); // 暖白电
    if(type==10u) return vec3(1.00, 0.42, 0.06); // 火橙
    if(type==11u) return vec3(0.96, 0.98, 1.00); // 洁白汽 (非脏灰)
    if(type==12u) return vec3(0.22, 0.20, 0.18); // 暖灰烟
    if(type==13u) return vec3(1.00, 0.82, 0.35); // 烟花 (随机时由 emit 烘焙每发独立色)
    if(type==14u) return vec3(0.22, 0.42, 0.58); // 水花青玻璃
    if(type==15u) return vec3(0.18, 0.38, 0.54); // 水波青玻璃
    if(type==0u) return vec3(0.35, 0.55, 0.12);
    if(type==1u) return vec3(0.95, 0.45, 0.55);
    return vec3(1.0);
}
void main(){
    // GPU-driven: 实例→压缩后的活粒子索引 (compact CS 每帧生成)
    int vi=gl_VertexID;
    int pi=int(bbIdx[gl_InstanceID]);
    // v58: bitonic排序填充槽哨兵=0xffffffff → 剔除 (防particleData越界读)
    if(pi==int(0xffffffff)){
        gl_Position=vec4(0,-10,1,1);vUV=vec2(0);vColor=vec4(0);vTexIdx=0;vLifeRatio=0;vGlow=0;vFlipScale=1;vBlink=1.0;vType=99u;vAtlasColor=0;vBillRs=1.0;return;
    }
    int base=pi*24;
    vec3 pos=vec3(particleData[base+0],particleData[base+1],particleData[base+2]);
    // 视角: 绕 X 旋转 Y/Z — 俯视把高度压进景深, 仰视抬升画面高度感
    {
        float t=clamp(uViewAngle,0.0,1.0);
        float pitchCam=(t<0.5)?mix(1.10,0.0,t*2.0):mix(0.0,-0.50,(t-0.5)*2.0);
        float ca=cos(pitchCam), sa=sin(pitchCam);
        float y2=pos.y*ca - pos.z*sa;
        float z2=pos.y*sa + pos.z*ca;
        pos=vec3(pos.x, y2, z2);
    }
    float size=particleData[base+3];
    float life=particleData[base+7];
    float roll=particleData[base+8],pitch=particleData[base+9];
    float initLife=particleData[base+10];
    float typeF=particleData[base+16];
    float texIdxF=particleData[base+17];
    float hue=particleData[base+18],lit=particleData[base+19];
    float alpha=particleData[base+20];
    float seed=particleData[base+13];
    vSeed=seed;
    vSplash=particleData[base+23]; // extra.w: rain splash phase

    if(life<=0.0){gl_Position=vec4(0,-10,1,1);vUV=vec2(0);vColor=vec4(0);vTexIdx=0;vLifeRatio=0;vGlow=0;vFlipScale=1;vBlink=1.0;vType=99u;vAtlasColor=0;vBillRs=1.0;return;}
    uint type=uint(typeF);
    vType=type;
    vAtlasColor=0;
    // 烟花零尺寸: 不画
    if(type==13u && size < 0.5){
        gl_Position=vec4(0,-10,1,1);vUV=vec2(0);vColor=vec4(0);vTexIdx=0;vLifeRatio=0;vGlow=0;vFlipScale=1;vBlink=1.0;vBillRs=1.0;return;
    }
    // 禁止billboard: 叶/瓣/纸 + 体积天气 + 昆虫(mesh路径); 雪花6/闪电9/火焰10 走 billboard
    if(type<=3u || (type>=7u && type<=12u && type!=9u && type!=10u) || type==14u || type==15u || type==16u){
        gl_Position=vec4(0,-10,1,1);vUV=vec2(0);vColor=vec4(0);vTexIdx=0;vLifeRatio=0;vGlow=0;vFlipScale=1;vBlink=1.0;vBillRs=1.0;return;
    }
    // additive 仅火星/萤火虫; 闪电/烟花走预乘 (禁 additive 激光/铁丝过曝)
    // 昆虫(type=16)走mesh路径, 不渲染billboard (含Pass 2b additive)
    if(uSkipMeshTypes==2 && !(type==4u||type==5u||type==13u)){
        gl_Position=vec4(0,-10,1,1);vUV=vec2(0);vColor=vec4(0);vTexIdx=0;vLifeRatio=0;vGlow=0;vFlipScale=1;vBlink=1.0;vBillRs=1.0;return;
    }
    if(uSkipMeshTypes!=2 && (type==4u||type==5u||type==13u||type==16u)){
        gl_Position=vec4(0,-10,1,1);vUV=vec2(0);vColor=vec4(0);vTexIdx=0;vLifeRatio=0;vGlow=0;vFlipScale=1;vBlink=1.0;vBillRs=1.0;return;
    }
    float depthF=1.0+pos.z*0.001;
    float screenScale = uScreenSize.y / 1080.0;
    float rs=max(size,2.0)*depthF*screenScale;
    // 星尘粒子(texIdx=42): 随z变化大小 (近=9px, 远=5px)
    if(type==4u && int(texIdxF)==42){
        float zNorm = clamp(pos.z * 0.001 + 0.5, 0.0, 1.0);
        rs = mix(2.5, 4.5, zNorm);
    }
    // 火焰: 固定画布倍率; 风偏改 VS 顶点剪切 (禁放大空画布→竖直面片/裁切乱模)
    if(type==10u) rs *= 2.4;
    if(type==11u||type==12u) rs *= 2.35;
    // 闪电段: 可见粗细 (大小由 CS boltScale 决定)
    if(type==9u) rs *= 1.05;
    if(type==6u){
        // 雪花 billboard: size = 1080p 下半宽像素 (与 UI「大小」1:1)
        // 蓬松度轻微改尺寸 — 与旧 mesh 路径 sizeMul 一致; 禁止额外 1.85 放大
        float fluff=clamp(uTypeVfx[6].x,0.0,1.5);
        rs *= mix(0.85,1.25,fluff/1.5);
    }
    if(type==8u) rs *= 1.55;
    if(type==7u && vSplash > 0.5) rs *= 2.4;
    if(type==14u) rs *= 0.69; // 原 2.3, 减小70%
    if(type==15u) rs *= 2.6;
    float flipSY=max(abs(cos(pitch)),0.05);
    float flipS=cos(pitch);
    vec2 off=qo[vi];
    float c=cos(roll),s=sin(roll);
    vec2 rot=vec2(off.x*c-off.y*s,off.x*s+off.y*c);
    // 雨滴: 沿速度方向拉长 (UE Niagara 式 streak)
    if(type==7u && vSplash < 0.5){
        vec2 vel2 = vec2(particleData[base+4], particleData[base+5]);
        float vlen = length(vel2);
        if(vlen > 1.0){
            vec2 dir = vel2 / vlen;
            vec2 perp = vec2(-dir.y, dir.x);
            float streak = 2.2 + 3.5 * clamp(vlen / 200.0, 0.0, 1.0);
            rot = off.x * perp * 0.62 + off.y * dir * streak * 0.5;
        }
    }
    if(type==13u){
        // 原版 Points: size 驱动点径; 头部(flair)再 ×1.5
        float phase = vSplash;
        flipSY = 1.0;
        rot = vec2(off.x, off.y);
        float mul = 0.22;
        if(phase < 0.5) mul = 0.24 * 0.6;       // shell 主体×0.6
        else if(phase < 1.5) mul = 0.30 * 0.6;  // flair 主体×0.6
        else if(phase > 2.4) mul = 0.28;        // crackle (含末期 2.6 和盘龙定制 2.5)
        else {
            // 普通拖尾×0.5; 曳尾滑条仍影响点径
            float tw = clamp(uFwTrail, 0.0, 1.5);
            mul = 0.28 * (0.70 + tw * 0.55) * 0.5;
        }
        float szMin = (phase > 1.5 && phase < 2.4) ? 2.5 : 2.5;
        float szPx = max(size * mul * screenScale, szMin);
        rs = clamp(szPx, szMin, 63.0);
    }
    if(type==9u){
        // 正方形画布: 电弧外形 100% 由 FS SDF 决定, 禁拉成长条面片拼接
        rot = vec2(off.x, off.y);
        flipSY = 1.0;
        rs *= 3.2; // 正方形画布容纳整弧, 外形纯 FS
    }
    if(type==10u){
        // 火舌: UV 保持直立; 顶点按 tipW 剪切成平行四边形 (根不动、顶随风)
        // 歪斜幅度 ∝ 环境风 × 风感度 (CS 禁平移, 视觉歪斜全在此)
        rot = vec2(off.x, off.y);
        flipSY = 1.0;
        float tipT = clamp((off.y + 1.0) * 0.5, 0.0, 1.0);
        float tipW = tipT * tipT;
        // wind=16 时 tip 侧移约 2.4 半宽 (~50°); 再乘风感度 0~1
        // 顺风倾斜: 9点风(-X)→左偏, 3点风(+X)→右偏 (禁对 X 取反)
        float leanK = 2.4 * clamp(uFireWindFactor, 0.0, 1.0);
        rot.x += (uEnvWind.x / 16.0) * leanK * tipW;
        rot.y += (uEnvWind.y / 16.0) * leanK * tipW;
    }
    vec2 po=rot*vec2(rs,rs*flipSY);
    vec2 ndc=(pos.xy+po)/(uScreenSize*0.5);
    float depthNDC=clamp(pos.z*0.0005,0.0,0.99);
    gl_Position=vec4(ndc,depthNDC*2.0-1.0,1.0);
    vBillRs = max(rs, 1.0);
    vUV=qu[vi];
    vLifeRatio=life/max(initLife,0.001); vFlipScale=flipS;
    if(hue < 0.0){
        // 随机模型: 经典色 + 标记用贴图色 (绝不用 (-1,1,1) 伪青蓝!)
        // 烟花随机色已在 Emit 按 fireworks-master 烘焙进 typeColor (正 hue), 不应再走此分支
        vAtlasColor = 1;
        vColor = vec4(typeClassicRGB(type), alpha);
    } else {
    float satOverride = fract(hue);
    float hueInt = floor(hue);
    hue = hueInt;
    float sat=0.8;
    if(type==0u)sat=0.7; else if(type==1u)sat=0.8; else if(type==2u)sat=0.22;
    else if(type==3u)sat=0.12; else if(type==4u)sat=0.95; else if(type==5u)sat=0.95;
    else if(type==6u)sat=0.0; else if(type==7u)sat=0.04; else if(type==8u)sat=0.03;
    else if(type==9u)sat=0.85; else if(type==10u)sat=0.95; else if(type==11u)sat=0.04;
    else if(type==12u)sat=0.08; else if(type==13u)sat=0.99;
    if(satOverride > 0.001) sat = satOverride;
    float litUse=lit;
    if((type==11u||type==12u) && sat>0.04) litUse=min(lit, 0.78);
    // 烟花: 银白保留; 彩色完整尊重粒子 H/S/L (非随机自定义主体色)
    if(type==13u){
        bool isSilver = (satOverride < 0.22 && lit > 0.82) || (sat < 0.22 && lit > 0.82);
        if(isSilver){ sat = 0.0; litUse = max(lit, 0.94); }
    }
    float h=hue/360.0;
    float C=(1.0-abs(2.0*litUse-1.0))*sat;
    float X=C*(1.0-abs(mod(h*6.0,2.0)-1.0));
    float M=litUse-C*0.5;
    vec3 rgb;
    if(h<1.0/6.0)rgb=vec3(C,X,0);else if(h<2.0/6.0)rgb=vec3(X,C,0);
    else if(h<3.0/6.0)rgb=vec3(0,C,X);else if(h<4.0/6.0)rgb=vec3(0,X,C);
    else if(h<5.0/6.0)rgb=vec3(X,0,C);else rgb=vec3(C,0,X);
    rgb+=M;
    if(type==13u){
        // 彩色归一保色相; 银白保持近白 RGB (勿 /peak 改变)
        bool isSilver = (max(rgb.r,max(rgb.g,rgb.b)) - min(rgb.r,min(rgb.g,rgb.b))) < 0.12;
        if(!isSilver){
            float peak = max(rgb.r, max(rgb.g, rgb.b));
            if(peak > 1e-4) rgb = rgb / peak;
        } else {
            rgb = vec3(1.0); // 原版 r||1 银星
        }
        vColor = vec4(rgb, alpha);
    } else {
        vColor=vec4(rgb*(1.0+litUse*0.35),alpha);
    }
    }
    vTexIdx=int(texIdxF);
    vGlow=0.0;
    if(type==4u||type==5u)vGlow=1.0;else if(type==9u)vGlow=0.0;
    else if(type==10u)vGlow=0.0;else if(type==13u)vGlow=1.0;
    float blinkFreq = 0.0;
    if(type==4u) blinkFreq=3.0;
    else if(type==5u) blinkFreq=1.5;
    else if(type==9u) blinkFreq=5.5;
    // Fire: 体积噪声自带闪烁, 不再用硬闪
    else if(type==13u) blinkFreq=4.0;
    if(blinkFreq > 0.5) {
        float phase = fract(sin(seed * 0.013) * 43758.5453) * 6.2831853;
        float t = uTime * 6.2831853;
        float blinkRaw = sin(blinkFreq * t + phase) * 0.6 + sin(blinkFreq * 2.7 * t + phase * 1.3) * 0.4;
        vBlink = 0.3 + 0.7 * (0.5 + 0.5 * blinkRaw);
    } else {
        vBlink = 1.0;
    }
}
)GLSL";

// === 渲染FS — Fire/Steam/Smoke: UE5风格本地体积光步进 ===
static const char *kFS_Particle = R"GLSL(#version 430 core
in vec2 vUV; in vec4 vColor; flat in int vTexIdx;
in float vLifeRatio; in float vGlow; in float vFlipScale;
in float vBlink;
in float vSeed;
in float vSplash;
flat in uint vType;
flat in int vAtlasColor;
flat in float vBillRs;
uniform sampler2D uTextureAtlas;
uniform vec4 uAtlasUVs[256]; uniform int uAtlasCount;
uniform float uTime;
uniform vec4 uTypeVfx[17]; // per-type A/B/C (含type16昆虫)
// per-type 光照/各向异性/法线/风力参数 (替代全局uniform, 实现per-emitter独立性)
uniform vec4 uTypeLight[17];      // [lightDirRoll, lightDirPitch, lightDirStr, envAmbientCoef]
uniform vec4 uTypeAniso[17];    // [anisoR, anisoG, anisoB, anisoStrength]
uniform vec4 uTypeNormalWind[17]; // [normalMapEnabled(0/1), normalStrength, breezeScale, airwaveScale]
uniform vec2 uEnvWind; // 环境风向量 (风力滑条×风向), 火焰顺风歪斜
uniform vec3 uLtGlow;  // 闪电光晕色 (fl.html glowColor)
uniform vec2 uScreenSize;
uniform sampler2D uAtmosMask;
uniform int uAtmosMode; // 0=off 1=sky 2=obstacle
uniform int uMaskUvLocal; // 1=FBO即图片矩形 (ImageArea)
uniform vec2 uAtmosCenter;
uniform vec2 uAtmosDisp;
uniform vec2 uAtmosCosSin;
out vec4 fragColor;

vec2 fragToImageUv(){
  if(uMaskUvLocal != 0){
    // ImageArea: 粒子 FBO 与图片显示矩形 1:1; 图片 v=0 在顶
    return vec2(gl_FragCoord.x / max(uScreenSize.x, 1.0),
                1.0 - gl_FragCoord.y / max(uScreenSize.y, 1.0));
  }
  float sx = gl_FragCoord.x;
  float sy = uScreenSize.y - gl_FragCoord.y;
  float dx = sx - uAtmosCenter.x, dy = sy - uAtmosCenter.y;
  float lx = uAtmosCosSin.x * dx + uAtmosCosSin.y * dy;
  float ly = -uAtmosCosSin.y * dx + uAtmosCosSin.x * dy;
  return vec2(lx / max(uAtmosDisp.x, 1.0) + 0.5, ly / max(uAtmosDisp.y, 1.0) + 0.5);
}

// GL frag → 图片 UV; mode1=天空仅云雾内可见; mode2=障碍内天气不可见
// 返回连续覆盖率 [0,1], 供柔边淡出 (禁止硬 discard 锯齿)
float atmosCoverage(uint pType){
  if(uAtmosMode == 0) return 1.0;
  vec2 iu = fragToImageUv();
  bool inImg = iu.x >= 0.0 && iu.x <= 1.0 && iu.y >= 0.0 && iu.y <= 1.0;
  float m = inImg ? texture(uAtmosMask, clamp(iu, 0.0, 1.0)).r : 0.0;
  if(uAtmosMode == 1){
    if(pType != 11u) return 1.0;
    return m;
  }
  // obstacle: 雪/雨/雹/电/云雾/烟花
  if(pType!=6u && pType!=7u && pType!=8u && pType!=9u && pType!=11u && pType!=13u) return 1.0;
  return 1.0 - m;
}

vec4 sampleAtlas(vec2 uv){
    if(vFlipScale<0.0) uv.x=1.0-uv.x;
    if(vTexIdx>=0 && vTexIdx<uAtlasCount){
        vec4 a=uAtlasUVs[vTexIdx];
        uv=mix(a.xy,a.zw,uv);
        return texture(uTextureAtlas,uv);
    }
    return vec4(1.0);
}
vec3 tintCol(){
    // 随机模型用经典色(已是正值); 用户色直接用 vColor
    return max(vColor.rgb, vec3(0.0));
}
// 非随机模型: 自定义色主导 (参考树叶); 随机模型保留程序化/贴图色
vec3 applyUserColor(vec3 baseCol){
    if(vAtlasColor != 0) return baseCol;
    if(vType==11u || vType==12u) return max(tintCol(), vec3(0.02));
    // 火焰锁定模型: 自定义色主导 (含不透明度走 vColor.a)
    if(vType==10u){
        vec3 t = max(tintCol(), vec3(0.02));
        float tm = max(max(t.r, t.g), t.b);
        vec3 tinted = t / max(tm, 1e-3) * max(dot(baseCol, vec3(0.299,0.587,0.114)), 0.15);
        return mix(baseCol, tinted, 0.78);
    }
    float lum = max(dot(baseCol, vec3(0.299, 0.587, 0.114)), 0.12);
    return mix(baseCol, tintCol() * (0.40 + 0.90 * lum), 0.90);
}

vec3 hash33(vec3 p){
    p=vec3(dot(p,vec3(127.1,311.7,74.7)),dot(p,vec3(269.5,183.3,246.1)),dot(p,vec3(113.5,271.9,124.6)));
    return -1.0+2.0*fract(sin(p)*43758.5453123);
}
float perlin3D(vec3 p){
    vec3 i=floor(p),f=fract(p);vec3 u=f*f*(3.0-2.0*f);
    return mix(mix(mix(dot(hash33(i),f),dot(hash33(i+vec3(1,0,0)),f-vec3(1,0,0)),u.x),
                   mix(dot(hash33(i+vec3(0,1,0)),f-vec3(0,1,0)),dot(hash33(i+vec3(1,1,0)),f-vec3(1,1,0)),u.x),u.y),
               mix(mix(dot(hash33(i+vec3(0,0,1)),f-vec3(0,0,1)),dot(hash33(i+vec3(1,0,1)),f-vec3(1,0,1)),u.x),
                   mix(dot(hash33(i+vec3(0,1,1)),f-vec3(0,1,1)),dot(hash33(i+vec3(1,1,1)),f-vec3(1,1,1)),u.x),u.y),u.z);
}
float fbm3(vec3 p){
    float v=0.0,a=0.5;
    for(int i=0;i<4;i++){v+=a*perlin3D(p);p=p*2.11+vec3(1.7,9.2,2.3);a*=0.5;}
    return v;
}
// 近似 curl / 域扭曲 (Niagara Fluids 风格涡度扰动)
vec3 domainWarp(vec3 p, float str){
    float n1=fbm3(p);
    float n2=fbm3(p+vec3(17.1,31.4,5.2));
    float n3=fbm3(p+vec3(7.3,13.9,41.2));
    return p + str * vec3(n1,n2,n3);
}
// 近似黑体辐射: t=0 暗红 → 1 亮黄白 (Niagara Temperature→Blackbody)
vec3 blackbodyApprox(float t){
    t=clamp(t,0.0,1.0);
    vec3 c=mix(vec3(0.05,0.0,0.0), vec3(0.85,0.08,0.0), smoothstep(0.0,0.28,t));
    c=mix(c, vec3(1.0,0.35,0.02), smoothstep(0.18,0.48,t));
    c=mix(c, vec3(1.0,0.82,0.25), smoothstep(0.40,0.72,t));
    c=mix(c, vec3(1.0,0.97,0.88), smoothstep(0.65,1.0,t));
    return c;
}
float sdSegment2(vec2 p, vec2 a, vec2 b){
    vec2 pa=p-a, ba=b-a;
    float h=clamp(dot(pa,ba)/max(dot(ba,ba),1e-6),0.0,1.0);
    return length(pa-ba*h);
}
// 锥形段: 起点半径 ra → 终点 rb (分支末端必须尖灭, 禁末端更粗/硬切)
float sdSegmentTaper(vec2 p, vec2 a, vec2 b, float ra, float rb){
    vec2 pa=p-a, ba=b-a;
    float h=clamp(dot(pa,ba)/max(dot(ba,ba),1e-6),0.0,1.0);
    float r=mix(ra, rb, h);
    return length(pa-ba*h) / max(r, 1e-4);
}
float smin2(float a, float b, float k){
    float h=clamp(0.5+0.5*(b-a)/max(k,1e-4), 0.0, 1.0);
    return mix(b, a, h) - k*h*(1.0-h);
}
float ltHash(float n){ return fract(sin(n)*43758.5453123); }
// 六芒星 (两正三角形并), IQ 风格
float sdEqTriangle(vec2 p, float r){
    const float k = 1.73205080757;
    p.x = abs(p.x) - r;
    p.y = p.y + r / k;
    if(p.x + k * p.y > 0.0) p = vec2(p.x - k * p.y, -k * p.x - p.y) * 0.5;
    p.x -= clamp(p.x, -2.0 * r, 0.0);
    return -length(p) * sign(p.y);
}
float sdHexagramStar(vec2 p, float r){
    return min(sdEqTriangle(p, r), sdEqTriangle(-p, r));
}


// ---- 水花: 经典玻璃折射 (通透暗体 + 稀疏尖端高光) ----
void renderSplash(inout vec3 rgb, inout float alpha, float va, float vb, float vc){
    vec2 p = vUV * 2.0 - 1.0;
    float t = clamp(1.0 - vLifeRatio, 0.0, 1.0);
    float fade = (1.0 - t); fade *= fade;
    float crownR = 0.12 + t * (0.42 + 0.28 * vc);
    float rad = length(p);
    float crown = exp(-pow(abs(rad - crownR) * (18.0 + 14.0 * va), 1.6)) * fade;
    float crownLift = exp(-abs(p.y - crownR * 0.35) * 6.0) * crown;
    float foam = 0.0;
    float ang = atan(p.y, p.x);
    float spokes = 0.0;
    float tipHi = 0.0;
    for(int s=0;s<14;s++){
        float sa = float(s)*0.4488 + vSeed*0.11;
        float dAng = abs(atan(sin(ang-sa), cos(ang-sa)));
        float dropR = 0.18 + t*(0.62+0.28*vb) * (0.5+0.5*fract(vSeed*0.07+float(s)*0.17));
        float bead = exp(-dAng*dAng*(90.0+40.0*vb)) * exp(-abs(rad-dropR)*26.0);
        float elev = exp(-max(0.0, -(p.y - dropR*0.2))*5.0);
        spokes += bead * (0.55 + 0.45 * elev);
        tipHi += pow(bead, 3.5) * elev;
        float fr = fract(sin((vSeed+float(s)*19.1)*0.013)*43758.5);
        vec2 fp = vec2(cos(sa),sin(sa)) * (crownR*(0.7+0.3*fr));
        foam += exp(-dot(p-fp,p-fp)*180.0) * fade * vb;
    }
    spokes *= fade * (0.7 + 1.1 * vb);
    float centerHole = smoothstep(0.08, 0.22 + 0.1*vc, rad);
    float aAcc = clamp((crown*1.4 + crownLift + spokes*1.9 + foam*0.8) * centerHole, 0.0, 1.0);
    float aniso = pow(clamp(1.0 - abs(p.y)*0.55, 0.0, 1.0), 3.5);
    float rimEdge = exp(-pow(abs(rad - crownR)*22.0, 2.0)) * fade;
    // billboard 兜底: 深色玻璃体 + 极稀刀口 (禁止 tipHi 刷白面片)
    float spec = (pow(tipHi, 4.5)*0.55 + pow(rimEdge, 5.0)*aniso*0.8);
    vec3 body = vec3(0.05,0.12,0.20)*(0.55+0.45*aniso);
    float bodyA = clamp(aAcc*0.28, 0.0, 0.42) * vColor.a * smoothstep(0.0, 0.05, vLifeRatio);
    float specA = clamp(spec, 0.0, 0.28) * vColor.a;
    float outA = clamp(bodyA + specA, 0.0, 0.55);
    rgb = body*bodyA + vec3(0.9,0.95,1.0)*specA;
    alpha = outA;
}

// ---- 水波: 通透暗环 + 仅脊线刀口高光 ----
void renderRipple(inout vec3 rgb, inout float alpha, float va, float vb, float vc){
    vec2 p = vUV * 2.0 - 1.0;
    float t = clamp(1.0 - vLifeRatio, 0.0, 1.0);
    float fade = (1.0 - t);
    fade = fade * fade * (3.0 - 2.0 * fade);
    float rad = length(p);
    float aAcc = 0.0;
    float crest = 0.0;
    int rings = 2 + int(clamp(va * 2.5, 0.0, 3.0));
    for(int k=0;k<5;k++){
        if(k >= rings) break;
        float kk = float(k);
        float ringR = 0.08 + t * (0.48 + 0.38*vc + kk*0.13);
        float ring = abs(rad - ringR);
        float sharp = 110.0 + 90.0 * vb - kk*16.0;
        float w = exp(-ring*ring*sharp) * fade * (1.0 - kk*0.18);
        w *= 0.75 + 0.45 * pow(1.0 - clamp(ring*8.0,0.0,1.0), 2.0);
        aAcc += w;
        crest += exp(-ring*ring*sharp*2.4) * fade * (1.0 - kk*0.18);
    }
    float hollow = smoothstep(0.04, 0.18 + 0.1*t, rad);
    aAcc *= hollow;
    crest *= hollow;
    float aniso = pow(clamp(1.0 - abs(p.y)*0.4, 0.0, 1.0), 3.5);
    float spec = pow(clamp(crest, 0.0, 1.0), 10.0) * aniso * 1.2;
    vec3 body = vec3(0.05,0.12,0.20)*(0.5+0.5*aniso);
    float bodyA = clamp(aAcc*0.26, 0.0, 0.40) * vColor.a * smoothstep(0.0, 0.04, vLifeRatio);
    float specA = clamp(spec, 0.0, 0.28) * vColor.a;
    float outA = clamp(bodyA + specA, 0.0, 0.55);
    rgb = body*bodyA + vec3(0.9,0.95,1.0)*specA;
    alpha = outA;
}

// ---- 雨: Niagara 速度拉伸胶囊雨痕 (纯 SDF, 禁止贴图) ----
void renderRain(inout vec3 rgb, inout float alpha){
    float va = uTypeVfx[7].x, vb = uTypeVfx[7].y, vc = uTypeVfx[7].z;
    if(vSplash > 1.5){ renderRipple(rgb, alpha, va, vb, vc); return; }
    if(vSplash > 0.5){ renderSplash(rgb, alpha, va, vb, vc); return; }
    vec2 p = vUV * 2.0 - 1.0;
    // 速度拉伸胶囊: 细长雨痕
    float stretch = 2.2 + 1.6 * va;
    vec2 q = vec2(p.x * stretch, p.y);
    // capsule along Y
    float halfLen = 0.70;
    vec2 pa = vec2(q.x, clamp(q.y, -halfLen, halfLen));
    float dCap = length(q - vec2(0.0, pa.y)) - (0.16 + 0.06*va);
    float body = 1.0 - smoothstep(0.0, 0.10, dCap);
    // 头端水珠
    float head = 1.0 - smoothstep(0.0, 0.14, length(vec2(p.x*stretch, p.y + halfLen*0.92)) - 0.13);
    // 尾迹
    float tail = exp(-max(0.0, -p.y)*2.5) * (1.0 - abs(p.x)*stretch*0.75);
    float dens = max(max(body, head*0.95), clamp(tail*0.6,0.0,1.0));
    // 高光条 (假折射)
    float hl = exp(-length(vec2(p.x*stretch*1.8, (p.y+0.15)*0.7))*22.0);
    float rim = pow(clamp(1.0 - abs(dCap)*6.0, 0.0, 1.0), 2.0) * body;
    vec3 water = applyUserColor(vec3(0.91,0.93,0.95));
    vec3 col = water * dens;
    col += hl * vec3(1.0) * 0.95;
    col += rim * water * 0.4;
    float a = dens * dens * vColor.a * smoothstep(0.0, 0.05, vLifeRatio);
    rgb = col;
    alpha = clamp(a, 0.0, 1.0);
}

// ---- 雪晶: 10种程序化风格 (真实4/卡通3/玄幻3) 纯SDF ----
float snowFold60(float ang){
    float a=mod(ang,6.2831853); if(a<0.0)a+=6.2831853;
    a=mod(a,1.0471976);
    if(a>0.5235988)a=1.0471976-a;
    return a;
}
float snowHexR(float ang){
    float a=snowFold60(ang);
    return 0.8660254/max(0.2,cos(a));
}
float snowSoft(float d, float hw){ return clamp(1.0-d/max(0.001,hw),0.0,1.0); }
float snowSeg(vec2 p, vec2 a, vec2 b, float hw){
    vec2 pa=p-a, ba=b-a;
    float h=clamp(dot(pa,ba)/max(dot(ba,ba),1e-6),0.0,1.0);
    return snowSoft(length(pa-ba*h), hw);
}
float snowDendriteArms(float r, float a6, float armW){
    float ax=r*cos(a6), ay=r*sin(a6);
    vec2 p=vec2(ax,ay);
    float d=snowSoft(ay,armW)*clamp(1.0-ax/0.90,0.0,1.0)*smoothstep(0.0,0.04,ax);
    for(int k=0;k<5;k++){
        float along=0.16+float(k)*0.13;
        float sLen=0.11+float(k)*0.012;
        float hw1=armW*(0.72-float(k)*0.04);
        vec2 o=vec2(along,0.0);
        vec2 tip=o+vec2(0.50,0.866)*sLen;
        d=max(d, snowSeg(p,o,tip,hw1));
        vec2 mid=mix(o,tip,0.55);
        float s2=sLen*0.42;
        d=max(d, snowSeg(p, mid, mid+vec2(0.87,0.50)*s2, hw1*0.65));
        d=max(d, snowSeg(p, mid, mid+vec2(0.00,1.00)*s2*0.85, hw1*0.55));
    }
    vec2 tip0=vec2(0.78,0.0);
    d=max(d, snowSeg(p, tip0, tip0+vec2(0.45,0.78)*0.14, armW*0.55));
    d=max(d, clamp(1.0-r/0.10,0.0,1.0)); // 实心芯, 禁止圆环框
    return d;
}

void renderSnowFlake(inout vec3 rgb, inout float alpha){
    vec2 p = vUV * 2.0 - 1.0;
    float va = clamp(uTypeVfx[6].x,0.0,1.5), vb = clamp(uTypeVfx[6].y,0.0,1.5), vc = clamp(uTypeVfx[6].z,0.0,1.5);
    float r = length(p);
    if(r > 1.05){ alpha=0.0; return; }
    float ang = atan(p.y, p.x) + uTime*(0.15+2.8*vc);
    int sv = clamp(vTexIdx - 62, 0, 9);
    float dens = 0.0;
    vec3 col = vec3(0.97,0.98,0.99);
    float a6 = snowFold60(ang);
    float hr = snowHexR(ang);
    float armW = 0.028 + 0.06*va;

    if(sv==0){ // 枝状晶
        dens=snowDendriteArms(r,a6,armW);
        dens*=1.0-smoothstep(0.88,0.98,r);
        col=vec3(0.96,0.975,1.0);
    } else if(sv==1){ // 扇形板 — 无外框
        float plate=pow(max(0.0,1.0-r/(0.78*hr)),0.55)*(0.5+0.35*va);
        dens=max(plate*0.55, snowDendriteArms(r,a6,armW*0.7)*plate);
        dens=max(dens,clamp(1.0-r/0.12,0.0,1.0));
        dens*=1.0-smoothstep(0.92,0.98,r);
        col=vec3(0.95,0.97,1.0);
    } else if(sv==2){ // 针柱晶
        vec2 q=p*vec2(2.6,0.95); float pr=length(q); float pang=atan(q.y,q.x);
        float phr=snowHexR(pang);
        float body=pow(max(0.0,1.0-pr/(0.72*phr)),0.7)*(0.7+0.3*va);
        body*=clamp(1.0-(abs(p.y)-0.72)/0.22,0.0,1.0);
        dens=max(body, snowSoft(snowFold60(pang)*pr,0.04+0.03*va)*body);
        dens*=1.0-smoothstep(0.95,1.03,pr);
        col=vec3(0.94,0.96,0.99);
    } else if(sv==3){ // 星状板 — 多重分枝, 无六角框
        dens=snowDendriteArms(r,a6,armW+0.02);
        dens=max(dens,snowSoft(a6*r,0.12)*clamp(1.0-abs(r-0.72)/0.10,0.0,1.0)*0.65);
        dens*=1.0-smoothstep(0.90,0.98,r);
        col=vec3(0.97,0.98,1.0);
    } else if(sv==4){ // 卡通星 — 多重分枝, 无圆框
        dens=snowDendriteArms(r,a6,0.070+0.05*va);
        dens=dens>0.28?clamp(dens*1.35,0.0,1.0):dens*0.35;
        dens*=1.0-smoothstep(0.88,0.93,r);
        col=vec3(1.0);
    } else if(sv==5){ // 蓬松雪
        float fluff=pow(clamp(1.0-r/(0.42+0.22*va),0.0,1.0),1.3);
        float stub=pow(snowSoft(a6*r,0.12+0.08*va)*clamp(1.0-r/0.82,0.0,1.0),1.15)*0.85;
        dens=max(fluff,stub);
        float n=fbm3(vec3(p*3.5,vSeed*0.01))*0.5+0.5;
        dens*=clamp(1.0-(r-0.05-0.08*(n-0.5))/0.85,0.0,1.0);
        dens=pow(clamp(dens,0.0,1.0),0.85);
        dens*=1.0-smoothstep(0.92,0.98,r);
        col=vec3(0.98,0.99,1.0);
    } else if(sv==6){ // 几何晶 — 粗分枝, 禁止描边框
        dens=snowDendriteArms(r,a6,0.040+0.025*va);
        dens=dens>0.20?clamp(dens*1.30,0.0,1.0):dens*0.35;
        dens*=1.0-smoothstep(0.95,0.99,r);
        col=vec3(1.0);
    } else if(sv==7){ // 符文晶 — 无外框/符环
        dens=snowDendriteArms(r,a6,armW);
        float glow=exp(-r*r*6.0)*(0.55+0.4*vb);
        dens=max(dens,max(clamp(1.0-r/0.14,0.0,1.0),glow));
        dens*=1.0-smoothstep(0.88,0.96,r);
        col=mix(vec3(0.75,0.92,1.0),vec3(0.55,0.95,1.0),clamp(glow,0.0,1.0));
    } else if(sv==8){ // 螺旋冰
        for(int i=0;i<6;i++){
            float a0=float(i)*1.0471976;
            float sa=ang-a0-r*2.8;
            sa=mod(sa+3.14159265,6.2831853)-3.14159265;
            dens=max(dens,snowSoft(abs(sa)*r,armW+0.02)*clamp(1.0-r/0.90,0.0,1.0));
        }
        dens=max(dens,snowDendriteArms(r,snowFold60(ang+r*2.8),armW*0.55)*0.55);
        dens=max(dens,clamp(1.0-r/0.16,0.0,1.0));
        dens*=1.0-smoothstep(0.92,0.98,r);
        float hs=0.5+0.5*sin(ang*3.0+r*4.0);
        col=mix(vec3(0.55,0.75,1.0),vec3(0.85,0.55,1.0),hs);
        dens=clamp(dens*1.1,0.0,1.0);
    } else { // 棱光莲 — 分枝花瓣, 无圆环框
        for(int layer=0;layer<3;layer++){
            float pa=snowFold60(ang+float(layer)*0.15);
            dens=max(dens,snowDendriteArms(r,pa,0.040-float(layer)*0.008)*(1.0-float(layer)*0.12));
        }
        dens=max(dens,clamp(1.0-r/0.12,0.0,1.0));
        dens*=1.0-smoothstep(0.94,0.99,r);
        float hue=fract(ang/6.2831853+r*0.22+0.55);
        vec3 prism=0.5+0.5*cos(6.2831853*(hue+vec3(0.0,0.33,0.67)));
        col=mix(vec3(0.95,0.97,1.0),prism,0.40);
        dens=clamp(dens*1.15,0.0,1.0);
    }

    float n = fbm3(vec3(p * 5.0, vSeed * 0.01 + uTime * 0.35)) * 0.5 + 0.5;
    float sparkle = pow(n, mix(8.0,3.5,clamp(vb/1.5,0.0,1.0))) * (0.35 + 1.1*vb) * (0.5 + 0.5 * sin(uTime * 11.0 + vSeed));
    dens = clamp(dens * (0.75 + 1.0*va) + sparkle, 0.0, 1.0);
    dens *= (1.0 - smoothstep(0.82, 1.0, r));
    col = applyUserColor(col);
    col += sparkle * vec3(1.0) * (0.6+0.8*vb);
    rgb = col * dens * (1.2 + 0.8*vb);
    alpha = clamp(dens * dens * vColor.a * smoothstep(0.0, 0.1, vLifeRatio) * (0.85+0.5*va), 0.0, 1.0);
}

// ---- 冰雹: 不规则冰砾 + 晶面高光 ----
void renderHail(inout vec3 rgb, inout float alpha){
    vec2 p = vUV * 2.0 - 1.0;
    float va = uTypeVfx[8].x, vb = uTypeVfx[8].y;
    // 轻微形变椭圆
    vec2 q = p * vec2(1.0 + 0.15*sin(vSeed), 1.0 - 0.1*cos(vSeed*1.7));
    float r = length(q);
    if(r > 1.0){ alpha=0.0; return; }
    float body = 1.0 - smoothstep(0.55, 0.92, r);
    // 晶面: 几个平面切面
    float facets = 0.0;
    for(int i=0;i<5;i++){
        float a0 = float(i)*1.2566 + vSeed*0.05;
        vec2 nrm = vec2(cos(a0), sin(a0));
        float d = abs(dot(q, nrm) - (0.25 + 0.15*fract(vSeed*0.03+float(i))));
        facets += exp(-d*d*(40.0+50.0*va)) * body;
    }
    float hl = exp(-length(q - vec2(-0.2,0.25))*8.0) * body;
    float n = fbm3(vec3(q*3.5, vSeed*0.02))*0.5+0.5;
    float dens = clamp(body * (0.55 + 0.35*n) + facets*0.45 + hl*0.5, 0.0, 1.0);
    dens *= (1.0 - smoothstep(0.85, 1.0, r));
    vec3 ice = applyUserColor(vec3(0.93,0.94,0.96));
    rgb = ice * dens + hl * vec3(1.0) * 0.6 * vb;
    alpha = dens * vColor.a * smoothstep(0.0, 0.08, vLifeRatio);
}

// ---- 闪电: 主干锥变+裂隙; 分支从节点长出且末端尖灭 ----
void renderLightning(inout vec3 rgb, inout float alpha){
    // 分形闪电: 中点位移 (Midpoint Displacement) + 分支 — 参考 fl.html
    vec2 p = vUV * 2.0 - 1.0;
    float va = uTypeVfx[9].x, vb = uTypeVfx[9].y, vc = uTypeVfx[9].z;
    int sv = clamp(vTexIdx - 92, 0, 9);
    float seedN = fract(vSeed * 0.013);
    float strokeId = (sv==8) ? floor(uTime * 5.0 + seedN * 3.0) : 0.0;
    float pathSeed = vSeed * 0.017 + strokeId * 19.7;
    float grow = clamp((1.0 - vLifeRatio) / 0.18, 0.0, 1.0);
    float flash = 0.72 + 0.28 * vBlink;
    vec3 colCore = max(vColor.rgb, vec3(0.05)); // 主颜色 = 中心热芯
    vec3 colGlow = (length(uLtGlow) > 0.01) ? uLtGlow : vec3(0.40, 0.58, 1.0); // 光晕颜色
    if(sv==5){ colCore=mix(colCore, vec3(0.92,0.78,1.0), 0.35); colGlow=mix(colGlow, vec3(0.55,0.25,0.95), 0.5); }
    else if(sv==6){ colCore=mix(colCore, vec3(0.75,1.0,0.95), 0.35); colGlow=mix(colGlow, vec3(0.15,0.85,0.75), 0.5); }
    if(sv==7){
        float r=length(p);
        float dens=exp(-r*r*9.0)*1.2+exp(-r*r*2.5)*0.22;
        dens*=(1.0-smoothstep(0.65,0.95,r))*flash;
        dens*=smoothstep(0.0,0.04,vLifeRatio)*mix(1.0,0.1,pow(1.0-vLifeRatio,1.2));
        rgb=min(colCore * 1.15, vec3(1.5));
        alpha=clamp(dens*0.75,0.0,0.95)*vColor.a; return;
    }
    if(sv==4){
        float densS=0.0;
        for(int k=0;k<5;k++){
            float fk=float(k);
            float hx=ltHash(pathSeed+fk*13.1);
            vec2 aa=vec2((hx-0.5)*1.4, 0.85-fk*0.28);
            vec2 bb=aa+vec2((ltHash(hx*5.0)-0.5)*0.55, -0.35-0.1*hx);
            densS+=exp(-sdSegment2(p,aa,bb)*sdSegment2(p,aa,bb)*80.0)*0.85;
        }
        densS*=flash*(1.0-smoothstep(0.85,1.0,max(abs(p.x),abs(p.y))));
        densS*=smoothstep(0.0,0.04,vLifeRatio)*mix(1.0,0.1,pow(1.0-vLifeRatio,1.2));
        rgb=min(colGlow*0.70+colCore*0.45, vec3(1.15));
        alpha=clamp(densS*0.68,0.0,0.92)*vColor.a; return;
    }

    vec2 startPt = (sv==2) ? vec2(-0.92, 0.0) : vec2(0.0, 0.96);
    vec2 endPt   = (sv==2) ? vec2( 0.92, 0.0) : vec2(0.0,-0.96);
    // fl.html 参数: A=粗细(1-10) B=抖动(10-300) C=分支(0-1) W=深度(1-8)
    // 主干固定 32 段(深度5)以保证 FS 可编译; UI 深度只放大抖动/分支数
    float lineW = clamp(va, 1.0, 10.0);
    float uiDepth = clamp(uTypeVfx[9].w, 1.0, 8.0);
    float displace0 = (clamp(vb, 10.0, 300.0) / 150.0) * 0.55 * ((sv==3) ? 0.35 : 1.0);
    displace0 *= mix(0.55, 1.35, clamp((uiDepth - 1.0) / 7.0, 0.0, 1.0));
    float branchProb = clamp(vc, 0.0, 1.0);
    if(sv==1 || sv==9) branchProb = max(branchProb, min(branchProb + 0.25, 1.0));

    // ---- 主干: 中点位移 深度5 → 32 段 (常量循环, 禁动态大数组) ----
    const int N = 32;
    vec2 pts[33];
    pts[0] = startPt; pts[N] = endPt;
    float disp = displace0;
    for(int level=0; level<5; level++){
        int step = N >> level;
        int halfStep = step >> 1;
        for(int i=0; i<N; i+=step){
            vec2 a = pts[i], b = pts[i+step];
            vec2 mid = 0.5 * (a + b);
            vec2 d = b - a;
            float len = max(length(d), 1e-5);
            vec2 nrm = vec2(-d.y, d.x) / len;
            float h = ltHash(pathSeed + float(level) * 17.13 + float(i) * 3.71);
            pts[i+halfStep] = mid + nrm * ((h - 0.5) * 2.0 * disp);
        }
        disp *= 0.5;
    }

    float dRaw = 1e5;
    float dNorm = 1e5;
    int nShow = max(int(grow * float(N) + 0.5), 1);
    float thickMul = lineW / 2.0;
    for(int i=0; i<N; i++){
        if(i >= nShow) break;
        float along = float(i) / float(N);
        float thick = mix(0.028, 0.008, pow(along, 0.75)) * thickMul;
        float d = sdSegment2(p, pts[i], pts[i+1]);
        dRaw = min(dRaw, d);
        dNorm = smin2(dNorm, d / max(thick, 1e-4), 0.12);
    }

    // ---- 分支: 最多5条, 各 8 段 ----
    int nBranch = clamp(int(branchProb * 6.0 + 0.5), 0, 5);
    const int BN = 8;
    for(int b=0; b<5; b++){
        if(b >= nBranch) break;
        float hb = ltHash(pathSeed + 71.0 + float(b) * 13.7);
        if(hb > branchProb) continue;
        int idx = 2 + int(ltHash(pathSeed + 5.0 + float(b) * 9.1) * 28.0);
        idx = clamp(idx, 1, N - 1);
        if(float(idx) > float(nShow)) continue;
        vec2 bStart = pts[idx];
        vec2 tang = normalize(pts[min(idx+1, N)] - pts[max(idx-1, 0)] + vec2(1e-4));
        float ang = (ltHash(pathSeed + 21.0 + float(b) * 7.3) - 0.5) * 1.55;
        float ca = cos(ang), sa = sin(ang);
        vec2 bDir = vec2(tang.x * ca - tang.y * sa, tang.x * sa + tang.y * ca);
        float trunkLen = length(endPt - startPt);
        float bLen = trunkLen * (0.28 + 0.42 * ltHash(pathSeed + 33.0 + float(b)));
        vec2 bEnd = bStart + bDir * bLen;

        vec2 bp[9];
        bp[0] = bStart; bp[BN] = bEnd;
        float bdisp = displace0 * 0.8;
        for(int level=0; level<3; level++){
            int step = BN >> level;
            int halfStep = step >> 1;
            for(int i=0; i<BN; i+=step){
                vec2 a = bp[i], bb = bp[i+step];
                vec2 mid = 0.5 * (a + bb);
                vec2 d = bb - a;
                float len = max(length(d), 1e-5);
                vec2 nrm = vec2(-d.y, d.x) / len;
                float h = ltHash(pathSeed + 100.0 + float(b) * 20.0 + float(level) * 8.0 + float(i));
                bp[i+halfStep] = mid + nrm * ((h - 0.5) * 2.0 * bdisp);
            }
            bdisp *= 0.5;
        }
        float bGrow = clamp((grow * float(N) - float(idx)) / max(float(N) * 0.2, 1.0), 0.0, 1.0);
        int bShow = max(int(bGrow * float(BN) + 0.5), 0);
        for(int i=0; i<BN; i++){
            if(i >= bShow) break;
            float along = float(i) / float(BN);
            float thick = mix(0.016, 0.0025, pow(along, 0.65)) * thickMul * 0.65;
            float d = sdSegment2(p, bp[i], bp[i+1]);
            dRaw = min(dRaw, d);
            dNorm = smin2(dNorm, d / max(thick, 1e-4), 0.10);
        }
    }

    // 热芯宽度 = 3 像素 (直径); UV 半宽 = 1.5 / billboardPx
    float pxUV = 1.5 / max(vBillRs, 1.0);
    float hot = 1.0 - smoothstep(0.0, pxUV, dRaw);
    float core = exp(-dNorm * dNorm * 3.5) * 1.40;
    float glow = exp(-dNorm * 0.90) * 0.55;
    float dens = (core * 1.35 + glow) * flash;
    dens = max(dens, hot * 1.85);
    float edge = 1.0 - smoothstep(0.82, 0.995, max(abs(p.x), abs(p.y)));
    dens *= edge * edge;
    dens *= smoothstep(0.0, 0.03, vLifeRatio) * mix(1.0, 0.12, pow(1.0 - vLifeRatio, 1.15));
    if(dens < 0.008){ alpha = 0.0; return; }
    // 芯=主颜色, 晕=光晕颜色 (禁 applyUserColor 把芯洗成白/把晕染成主色)
    vec3 col = mix(colGlow, colCore, clamp(core / (core + glow + 1e-4), 0.0, 1.0));
    col = mix(col, colCore * 1.25, hot * 0.65);
    rgb = min(col * flash * (1.0 + 0.35 * hot), vec3(1.55));
    alpha = clamp(dens * 0.96, 0.0, 1.0) * vColor.a;
}

// ---- 火焰: 2D 泪滴火舌 (风偏在 VS 顶点剪切; FS 只画直立 UV, 禁空画布逆剪切) ----
void renderFire(inout vec3 rgb, inout float alpha){
    vec2 q = vUV * 2.0 - 1.0;
    if(vFlipScale<0.0) q.x = -q.x;
    int sv = clamp(vTexIdx - 102, 0, 9);
    float fInt = 0.65 + 0.90 * uTypeVfx[10].x;
    float fTurb = 0.45 + 1.20 * uTypeVfx[10].y;
    float fHeat = 0.55 + 0.90 * uTypeVfx[10].z;
    float tAnim = uTime * (1.6 + 0.9*fTurb) + vSeed * 0.01;
    float fat=1.0, tip=0.12, lean=0.0, lobes=1.0, baseW=1.0;
    if(sv==0){ fat=1.55; tip=0.18; baseW=1.35; }
    else if(sv==1){ fat=0.42; tip=0.06; lean=0.08; }
    else if(sv==2){ fat=0.95; tip=0.14; baseW=1.1; }
    else if(sv==3){ fat=1.85; tip=0.22; lobes=2.2; }
    else if(sv==4){ fat=0.55; tip=0.08; }
    else if(sv==5){ fat=0.90; tip=0.16; lobes=1.6; }
    else if(sv==6){ fat=0.70; tip=0.10; }
    else if(sv==7){ fat=1.40; tip=0.35; baseW=1.5; }
    else if(sv==8){ fat=0.28; tip=0.04; lean=0.04; }
    else { fat=2.10; tip=0.28; baseW=1.8; lobes=2.5; }

    // 种差微倾 (非环境风); 环境风已由 VS 平行四边形承担
    q.x += lean * q.y;
    float yRoot = clamp((q.y + 1.0) * 0.5, 0.0, 1.0);
    float nW = perlin3D(vec3(q.x*2.2, q.y*1.4 - tAnim, vSeed*0.01));
    float nW2 = perlin3D(vec3(q.x*3.1+4.0, q.y*2.0 - tAnim*1.3, vSeed*0.02));
    q.x += nW * (0.10 + 0.12*fTurb) * (0.4+0.6*yRoot);
    q.y += nW2 * 0.04 * fTurb;

    float yN = clamp((q.y + 1.0) * 0.5, 0.0, 1.0);
    float halfW = mix(0.55 * fat * baseW, tip, pow(yN, 0.62));
    if(lobes > 1.1){
        float lobe = 0.55 + 0.45*sin(q.x * (3.0+lobes) + vSeed*0.1 + tAnim*0.7);
        halfW *= mix(0.75, 1.25, lobe);
    }
    float xd = abs(q.x) / max(halfW, 1e-3);
    float body = 1.0 - smoothstep(0.55, 1.05, xd);
    body *= smoothstep(-1.05, -0.55, q.y);
    body *= (1.0 - smoothstep(0.08 + tip*0.75, 1.02, q.y));

    float n = fbm3(vec3(q.x*(2.4/max(fat,0.2)), q.y*1.8 - tAnim*(1.8+0.6*fTurb), vSeed*0.03))*0.5+0.5;
    float n2 = perlin3D(vec3(q.x*3.5, q.y*2.5 - tAnim*2.2, 9.0))*0.5+0.5;
    float gas = mix(0.08, 1.15, pow(smoothstep(0.20, 0.72, n), 1.25)) * mix(0.50, 1.15, n2);
    if(sv==7) gas *= mix(0.15, 1.0, smoothstep(0.35, 0.80, n2));
    if(sv==8) gas = mix(0.35, 1.2, smoothstep(0.25, 0.65, n));
    float dens = body * gas;
    // UV 圆角淡出 (几何已随风剪切, 无空域竖条)
    vec2 uvEdge = vUV * 2.0 - 1.0;
    dens *= 1.0 - smoothstep(0.92, 1.0, length(uvEdge * vec2(1.0, 0.92)));
    // 寿命前 1/4 淡入、后 1/4 淡出 (线性; 禁短 smoothstep 闪现/闪灭)
    {
        float ageN = clamp(1.0 - vLifeRatio, 0.0, 1.0);
        dens *= clamp(ageN / 0.25, 0.0, 1.0) * clamp(vLifeRatio / 0.25, 0.0, 1.0);
    }
    dens = max(dens, 0.0);

    float axis = exp(-(xd*xd)*1.8);
    float temp = clamp((0.10+dens*0.85)*(0.50+0.55*(-q.y+0.1)+0.30*axis)*fHeat, 0.0, 0.92);
    vec3 bb = blackbodyApprox(temp);
    if(sv==4) bb=mix(vec3(0.04,0.15,0.80), vec3(0.45,0.80,1.0), temp);
    else if(sv==5) bb=mix(vec3(0.03,0.28,0.05), vec3(0.35,0.95,0.28), temp);
    else if(sv==6) bb=mix(vec3(0.9,0.35,0.05), vec3(1.0,0.97,0.88), temp);
    else if(sv==7) bb=mix(vec3(0.45,0.10,0.02), vec3(1.0,0.40,0.06), temp);

    vec3 col = bb * (1.10 + 0.90*fInt);
    if(sv==4) col = min(col, vec3(0.55, 0.85, 1.15));
    else if(sv==5) col = min(col, vec3(0.45, 1.05, 0.40));
    else col = min(col, vec3(1.05, 0.72, 0.28) * (0.85+0.35*fInt));
    if(vAtlasColor==0) col = applyUserColor(col);
    rgb = col;
    alpha = clamp(dens * 1.25 * vColor.a, 0.0, 0.99);
}

// ---- 体积火/汽/烟: 纯 FBM 射线步进 (禁止 2D 贴图遮罩) ----
void volumetricRaymarch(inout vec3 rgb, inout float alpha){
    vec2 p = vUV * 2.0 - 1.0;
    if(vFlipScale<0.0) p.x = -p.x;
    if(vType==10u){ renderFire(rgb, alpha); return; }

    // 蒸汽体积域 (v58: type12烟雾不走billboard, 无需分支)
    vec3 scale = (vType==10u) ? vec3(1.55, 0.78, 1.55) :
                 vec3(1.05, 0.85, 1.05);
    if(vType==10u){
        int fsv=clamp(vTexIdx-102,0,9);
        if(fsv==1||fsv==8) scale=vec3(2.10,0.70,2.10);
        else if(fsv==0||fsv==3) scale=vec3(1.35,0.82,1.35);
        else if(fsv==9||fsv==7) scale=vec3(1.20,0.90,1.20);
    }
    vec2 pe = p * scale.xy;
    float rr = length(pe);
    // 火: 软边界, 绝不硬 return 出椭圆剪影
    float edgeCut = (vType==10u) ? 1.05 : 1.08;
    if(vType!=10u && rr > edgeCut){ alpha=0.0; return; }
    float zHalf = (vType==10u)
        ? mix(0.55, 1.0, smoothstep(1.0, 0.15, rr)) * 0.95
        : sqrt(max(0.0, 1.0 - min(rr*rr/(edgeCut*edgeCut), 1.0)));
    vec3 seedOff = vec3(fract(vSeed*0.013)*50.0, fract(vSeed*0.029)*50.0, fract(vSeed*0.071)*50.0);
    float lifeFade = smoothstep(0.0,0.07,vLifeRatio)*smoothstep(0.0,0.18,1.0-vLifeRatio*0.08);
    if(vType==11u||vType==12u){
        // 寿命前25%淡入 / 后25%淡出 (线性; 与 mesh FS 一致)
        float ageN=clamp(1.0-vLifeRatio,0.0,1.0);
        lifeFade=clamp(ageN/0.25,0.0,1.0)*clamp(vLifeRatio/0.25,0.0,1.0);
    }

    const int STEPS = 16;
    const int LSTEPS = 4;
    float stepLen = (2.0 * zHalf) / float(STEPS);
    vec3 pos = vec3(pe, zHalf);
    vec3 accum = vec3(0.0);
    float transm = 1.0;
    float tAnim = uTime;
    vec3 Ldir = normalize(vec3(0.35, 0.85, 0.4));
    float lStep = 0.11;

    for(int i=0;i<STEPS;i++){
        if(transm < 0.008) break;
        float shell = 1.0 - length(vec3(pos.x*scale.x, pos.y*scale.y, pos.z*scale.z));
        shell = clamp(shell, 0.0, 1.0);
        shell = shell*shell*(3.0-2.0*shell);
        // 火: 不靠椭球 shell 剪影 (那是实心椭圆球的根因); 烟/汽仍用 shell
        if(vType!=10u && shell < 0.001){ pos.z -= stepLen; continue; }

        float dens = 0.0;
        vec3 emit = vec3(0.0);
        float absorb = 0.0;
        vec3 albedo = vec3(1.0);

        if(vType==10u){
            // 泪滴火舌: 底宽顶尖 + 强噪声镂空 (禁实心椭圆/平头棍)
            int sv = clamp(vTexIdx-102, 0, 9);
            float fInt = 0.7 + 1.15 * uTypeVfx[10].x;
            float fTurb = 0.5 + 1.5 * uTypeVfx[10].y;
            float fHeat = 0.6 + 1.0 * uTypeVfx[10].z;
            float fat=1.0, tip=0.10, warp=0.14;
            if(sv==0){ fat=1.25; tip=0.12; warp=0.16; }
            else if(sv==1){ fat=0.55; tip=0.06; warp=0.08; }
            else if(sv==2){ fat=0.90; tip=0.10; warp=0.12; }
            else if(sv==3){ fat=1.45; tip=0.14; warp=0.18; }
            else if(sv==4){ fat=0.70; tip=0.08; warp=0.10; }
            else if(sv==5){ fat=0.85; tip=0.10; warp=0.15; }
            else if(sv==6){ fat=0.75; tip=0.09; warp=0.08; }
            else if(sv==7){ fat=1.15; tip=0.18; warp=0.16; }
            else if(sv==8){ fat=0.40; tip=0.05; warp=0.06; }
            else { fat=1.55; tip=0.16; warp=0.14; }
            float yN = clamp((pos.y+1.0)*0.5, 0.0, 1.0);
            // 底宽→顶尖 (火焰轮廓), 非上下等宽椭圆
            float rad = mix(0.62*fat, tip, pow(yN, 0.55));
            vec3 np = vec3(pos.x/fat*2.1, pos.y*1.55 - tAnim*(2.2+0.8*fTurb), pos.z/fat*2.1) + seedOff*0.05;
            np = domainWarp(np, warp*fTurb);
            float n = fbm3(np)*0.5+0.5;
            float n2 = perlin3D(np*2.6)*0.5+0.5;
            float rXZ = length(vec2(pos.x/fat, pos.z/fat));
            float axis = exp(-(rXZ*rXZ)/(max(rad*rad,1e-4)*1.15));
            float edge = 1.0 - smoothstep(rad*0.35, rad*1.05, rXZ);
            float env = axis * edge;
            // 底部柔入 / 顶部尖灭 — 禁止上下平直硬切
            env *= smoothstep(-1.05, -0.55, pos.y) * smoothstep(1.05, 0.15, pos.y);
            // 气态: 强镂空, 保留连通火核
            float gas = mix(0.05, 1.2, pow(smoothstep(0.22,0.72,n), 1.35)) * mix(0.45,1.2,n2);
            dens = env * gas;
            // UV 软灭: 远早于面片边界归零
            float uvR = length(vec2(p.x*1.35, p.y*0.95));
            dens *= pow(1.0 - smoothstep(0.25, 0.82, uvR), 1.6);
            dens = max(dens, 0.0);
            if(sv==7) dens *= mix(0.15, 1.0, smoothstep(0.35, 0.75, n2));
            float temp = clamp((0.12+dens*0.85)*(0.55+0.55*(-pos.y+0.15)+0.35*axis)*fHeat, 0.0, 0.90);
            vec3 bb = blackbodyApprox(temp);
            if(sv==4) bb=mix(vec3(0.05,0.18,0.85),vec3(0.55,0.85,1.0),temp);
            else if(sv==5) bb=mix(vec3(0.04,0.30,0.06),vec3(0.40,0.95,0.30),temp);
            else if(sv==6) bb=mix(vec3(0.85,0.30,0.05),vec3(1.0,0.95,0.85),temp);
            emit = bb * dens * (2.8+1.2*fInt);
            emit = min(emit, vec3(1.25, 0.80, 0.35)*fInt);
            if(vAtlasColor==0) emit = applyUserColor(emit);
            absorb = dens * 0.28;
            albedo = bb;
        } else if(vType==11u){
            // 蒸汽: +100% dens/对比
            float sDens = 1.2 + 2.8 * uTypeVfx[11].x;
            float sSoft = mix(0.08, 0.28, uTypeVfx[11].y);
            float eCtrl = clamp(uTypeVfx[11].z, 0.0, 1.0);
            float eRate = eCtrl * eCtrl * 0.02;
            vec3 np = vec3(pos.x*1.7, pos.y*1.5 - tAnim*0.85*eRate, pos.z*1.7) + seedOff*0.035;
            np = domainWarp(np, 0.45*max(eRate*20.0, 0.05));
            float n = fbm3(np)*0.5+0.5;
            float n2 = fbm3(np*1.9+21.0)*0.5+0.5;
            dens = shell * pow(smoothstep(sSoft, 0.78, n), 0.85) * (0.5+0.5*n2) * sDens * 1.6;
            albedo = applyUserColor(vec3(0.90,0.92,0.94));
            emit = albedo * dens * 1.35;
            absorb = dens * mix(0.40, 0.90, uTypeVfx[11].y);
        } else {
            // v58: 烟雾(type12)不走billboard路径(VS已剔除) — 此分支不可达, 保留壳防语法错误
            dens = 0.0;
            emit = vec3(0.0);
            absorb = 0.0;
        }


        float shadow = 1.0;
        if(dens > 0.002){
            vec3 lp = pos;
            float shE = 1.0;
            if(vType==11u || vType==12u){
                float zc = (vType==11u) ? uTypeVfx[11].z : uTypeVfx[12].z;
                zc = clamp(zc, 0.0, 1.0);
                shE = zc * zc * 0.02;
            }
            for(int j=0;j<LSTEPS;j++){
                lp += Ldir * lStep;
                float shShell = 1.0 - length(vec3(lp.x*scale.x, lp.y*scale.y, lp.z*scale.z));
                if(shShell <= 0.0) break;
                shShell = clamp(shShell,0.0,1.0);
                vec3 snp = domainWarp(vec3(lp.x*2.1, lp.y*1.5 - tAnim*1.7*shE, lp.z*2.1)+seedOff*0.04, 0.35);
                float sn = fbm3(snp)*0.5+0.5;
                float sd = shShell * smoothstep(0.18, 0.74, sn);
                shadow *= exp(-sd * lStep * (vType==10u ? 1.7 : 2.2));
            }
        }

        float phase = (vType==11u || vType==12u) ? 0.95 : ((vType==10u) ? 0.5 : 0.7);
        float ambient = (vType!=10u) ? 0.22 : 0.22;
        if(vType!=10u){
            emit = albedo * dens * (ambient + shadow * phase);
        } else {
            emit *= (0.5 + 0.6 * shadow);
        }

        float stepAbsorb = absorb * stepLen * 2.9;
        float stepTrans = exp(-stepAbsorb);
        accum += transm * emit * stepLen * (vType==10u ? 2.0 : 2.5);
        transm *= stepTrans;
        pos.z -= stepLen;
    }

    float a = (1.0 - transm) * vColor.a * lifeFade;
    if(vType==10u){
        float e = dot(accum, vec3(0.299,0.587,0.114));
        a = clamp(e * 0.70 * vColor.a * lifeFade, 0.0, 0.88);
        rgb = min(accum * lifeFade, vec3(1.15, 0.75, 0.32));
        // 强制软灭到面片外缘透明
        float er = length(vec2(p.x*1.25, p.y*0.9));
        a *= pow(1.0 - smoothstep(0.35, 0.88, er), 1.4);
    } else {
        rgb = accum * lifeFade;
        a = clamp(a, 0.0, 1.0);
    }
    alpha = a;
}

void renderFirework(inout vec3 rgb, inout float alpha){
    // 原版: gl_FragColor = vColor * spark; Additive
    vec4 tc = sampleAtlas(vUV);
    if(tc.a < 0.08){ alpha = 0.0; return; }
    vec3 colUse = applyUserColor(vColor.rgb);
    float phase = vSplash;
    float inten = 1.5;
    if(phase < 0.5) inten = 1.25;
    else if(phase < 1.5) inten = 2.0;            // 头部
    else if(phase > 2.55) inten = 1.7;           // 末期 crackle (phase=2.6)
    else if(phase > 2.45) inten = 1.5;           // 盘龙定制 crackle (phase=2.5, 持续喷不末期)
    else inten = 1.9 * 0.66;                     // 普通拖尾亮度×0.66
    float boom = 1.0 + 0.35 * clamp(uTypeVfx[13].x, 0.0, 1.5);
    float trailBoost = (phase > 1.5 && phase < 2.4) ? (0.85 + 0.45 * clamp(uTypeVfx[13].y, 0.0, 1.5)) : 1.0;
    rgb = colUse * inten * boom * trailBoost * max(tc.rgb, vec3(0.55));
    alpha = tc.a * max(vColor.a, 0.85);
}


void main(){
    if(vLifeRatio<=0.0) discard;
    float atmosW = atmosCoverage(vType);
    if(atmosW < 0.002) discard;


    if(vType==13u){
        vec3 rgb; float a; renderFirework(rgb, a);
        a *= atmosW;
        if(a < 0.004) discard;
        fragColor = vec4(rgb * atmosW, a); // additive SRC_ALPHA,ONE
        return;
    }

    // 天气/体积: 纯 GPU 程序化 (雪花改 atlas 双面面片, 不走此支)
    if(vType==7u || vType==9u || vType==10u || vType==11u || vType==12u || vType==14u || vType==15u){
        vec3 rgb; float a;
        if(vType==7u) renderRain(rgb, a);
        else if(vType==14u) renderSplash(rgb, a, uTypeVfx[14].x, uTypeVfx[14].y, uTypeVfx[14].z);
        else if(vType==15u) renderRipple(rgb, a, uTypeVfx[15].x, uTypeVfx[15].y, uTypeVfx[15].z);
        else if(vType==9u) renderLightning(rgb, a);
        else if(vType==10u) renderFire(rgb, a);
        else volumetricRaymarch(rgb, a);
        a *= atmosW;
        if(a < 0.004) discard;
        // 预乘 over (与蒸汽/烟 mesh 一致); 禁非预乘倾倒亮 rgb
        fragColor = vec4(rgb * a, a);
        return;
    }

    // 雪花: 翻滚时 pitch 负值翻转 UV, 体现双面面片
    vec4 tc = sampleAtlas(vUV);
    float lifeAlpha=smoothstep(0.0,0.1,vLifeRatio);
    float a=tc.a*vColor.a*lifeAlpha*atmosW;
    if(vType==6u){
        // 闪光特效: 轻微提亮 (不改外形)
        float sparkle = clamp(uTypeVfx[6].y, 0.0, 1.5);
        float tw = 0.85 + 0.15 * sin(uTime * (4.0 + 6.0 * sparkle) + vSeed * 0.02);
        a *= mix(1.0, tw, clamp(sparkle / 1.5, 0.0, 1.0) * 0.55);
    }
    if(a<0.005) discard;
    vec3 col;
    if(vGlow>0.0){
        // 火星/萤火虫/烟花: 随机模型必须用贴图色, 禁止 vColor 染色成青蓝
        if(vAtlasColor != 0){
            col = tc.rgb;
            col *= (0.75 + vBlink * 0.25);
            col += tc.rgb * vGlow * 0.35;
        } else {
            // 自定义色: 形状=alpha, 颜色=用户色 (亮度随 alpha, 禁止满亮铺方块)
            col = tintCol();
            if(vTexIdx == 42){
                // 星尘粒子: 颜色完全=昆虫自定义色, 不冲白不掺白 (风主指示)
                col = tintCol();
                col *= (0.85 + vBlink * 0.15);
            } else {
                // 降低冲白保持自定义颜色 (Spark纹理alpha高, 默认0.55冲白会把颜色冲成白色)
                float coreWhite = clamp(tc.a * 0.30, 0.0, 0.30);
                col = mix(col, vec3(1.0), coreWhite);
                col *= (0.75 + vBlink * 0.25);
                col += tintCol() * vGlow * 0.30;
            }
        }
        // additive SRC_ALPHA,ONE: 直通色×形状alpha; 贴图边必须已归零
        fragColor=vec4(col * atmosW, a);
        return;
    } else {
        if(vAtlasColor != 0){
            col = tc.rgb;
        } else if(vType==1u){
            // 花瓣非随机: 与树叶同强度用自定义色
            float texLum = dot(tc.rgb, vec3(0.299, 0.587, 0.114));
            col = tintCol() * (0.25 + texLum * 0.75);
            col = mix(col, tc.rgb * tintCol() * 2.0, 0.3);
        } else {
            float texLum = dot(tc.rgb, vec3(0.299, 0.587, 0.114));
            col = tintCol() * (0.25 + texLum * 0.75);
            col = mix(col, tc.rgb * tintCol() * 2.0, 0.3);
        }
    }
    fragColor=vec4(col*a,a);
}

)GLSL";

// ============================================================================
// Mesh渲染: 使用3D网格顶点 (SSBO binding=4,5)
// ============================================================================
static const char *kVS_ParticleMesh = R"GLSL(#version 430 core
layout(std430,binding=0) readonly buffer ParticleBuffer{ float particleData[]; };
layout(std430,binding=6) readonly buffer MeshDrawIndices { uint meshIdx[]; };
layout(std430,binding=4) readonly buffer MeshData{vec4 meshVerts[];};
layout(std430,binding=5) readonly buffer MeshInfo{ivec4 meshInfo[17];};
uniform vec2 uScreenSize;
uniform int uCurrentType;
uniform float uTime;
uniform float uViewAngle; // 0=俯视 … 0.5=平视 … 1=仰视
uniform float uInsectDisplayMode; // 1=单粒子展示模式(头向上翅膀展平居中), 0=正式飞行(无影响)
uniform int uHaloPass; // 1=光晕溢出pass(mesh放大1.6x), 0=正常翅膀渲染
uniform vec4 uTypeVfx[17]; // 雪花等: 蓬松/闪光/翻滚 → 尺寸与外观 (含type16昆虫)
// per-type 光照参数 (替代全局uLightDir)
uniform vec4 uTypeLight[17]; // [lightDirRoll, lightDirPitch, lightDirStr, envAmbientCoef]
out vec2 vUV; out vec4 vColor; flat out int vTexIdx;
out float vLifeRatio; out float vGlow; out float vLight; out float vRim;
out float vBlink;
out float vNearFade;   // v51: 接近镜头淡出因子 (1=正常, 0=完全淡出)
flat out uint vType;
flat out int vAtlasColor;
out vec3 vLocalPos;
out vec3 vNormalVS;     // v50: 顶点法线(视图空间, 已含roll/pitch/camPitch)
out vec3 vTangentVS;    // 切线(视图空间) — mesh X方向经旋转
out vec3 vBitangentVS;  // 副切线(视图空间) — mesh Y方向经旋转
out float vSplash;
out vec3 vVel;          // 物理速度 → 体积平流
out float vSeed;
out float vAge;         // 1-lifeRatio
out float vInitLife;    // initLife(秒) — 供FS计算固定时间淡入淡出
out vec2 vImpact;       // 撞击方向 (雨飞溅偏置)
out float vImpactStr;   // 撞击/羽流强度 (shapeParam)
vec3 hsl2rgb(float h,float l,float s){
float C=(1.0-abs(2.0*l-1.0))*s,X=C*(1.0-abs(mod(h*6.0,2.0)-1.0)),M=l-C*0.5;
vec3 rgb;
if(h<1.0/6.0)rgb=vec3(C,X,0);else if(h<2.0/6.0)rgb=vec3(X,C,0);
else if(h<3.0/6.0)rgb=vec3(0,C,X);else if(h<4.0/6.0)rgb=vec3(0,X,C);
else if(h<5.0/6.0)rgb=vec3(X,0,C);else rgb=vec3(C,0,X);
return rgb+M;
}
vec3 meshClassicRGB(uint type){
if(type==6u)return vec3(0.96,0.97,0.98);
if(type==7u)return vec3(0.90,0.92,0.94);
if(type==8u)return vec3(0.93,0.94,0.95);
if(type==9u)return vec3(0.98,0.96,0.88);
if(type==10u)return vec3(1.0,0.45,0.08);
if(type==11u)return vec3(1.0);
if(type==12u)return vec3(0.25,0.24,0.22);
if(type==14u)return vec3(0.22,0.42,0.58);
 if(type==15u)return vec3(0.18,0.38,0.54);
 if(type==16u)return vec3(0.40,0.60,0.95); // 昆虫默认蓝 (随机模型时由贴图主导)
 return vec3(1.0);
}
vec3 hash33(vec3 p){p=vec3(dot(p,vec3(127.1,311.7,74.7)),dot(p,vec3(269.5,183.3,246.1)),dot(p,vec3(113.5,271.9,124.6)));return -1.0+2.0*fract(sin(p)*43758.5453123);}
float perlin3D(vec3 p){vec3 i=floor(p),f=fract(p);vec3 u=f*f*(3.0-2.0*f);return mix(mix(mix(dot(hash33(i),f),dot(hash33(i+vec3(1,0,0)),f-vec3(1,0,0)),u.x),mix(dot(hash33(i+vec3(0,1,0)),f-vec3(0,1,0)),dot(hash33(i+vec3(1,1,0)),f-vec3(1,1,0)),u.x),u.y),mix(mix(dot(hash33(i+vec3(0,0,1)),f-vec3(0,0,1)),dot(hash33(i+vec3(1,0,1)),f-vec3(1,0,1)),u.x),mix(dot(hash33(i+vec3(0,1,1)),f-vec3(0,1,1)),dot(hash33(i+vec3(1,1,1)),f-vec3(1,1,1)),u.x),u.y),u.z);}
void main(){
// GPU-driven: 实例→压缩后的活粒子索引 (compact CS 每帧生成)
int pi=int(meshIdx[gl_InstanceID]);
// v58: bitonic排序填充槽哨兵=0xffffffff → 剔除 (防particleData越界读)
if(pi==int(0xffffffff)){
gl_Position=vec4(0,-10,1,1);vUV=vec2(0);vColor=vec4(0);vTexIdx=0;vLifeRatio=0;vGlow=0;vLight=0;vRim=0;vBlink=1.0;vType=99u;vAtlasColor=0;vVel=vec3(0);vSeed=0.0;vAge=0.0;vImpact=vec2(0);vImpactStr=0.0;return;
}
int base=pi*24;
float typeF=particleData[base+16];
float life=particleData[base+7];
float initLife=particleData[base+10];
vLocalPos=vec3(0); vSplash=0.0;
int ft=int(typeF);
if(life<=0.0||(uCurrentType>=0&&ft!=uCurrentType)||(uCurrentType<0&&(ft==6||ft==8||ft==9||ft==10||ft==13||ft==14||ft==15))){
gl_Position=vec4(0,-10,1,1);vUV=vec2(0);vColor=vec4(0);vTexIdx=0;vLifeRatio=0;vGlow=0;vLight=0;vRim=0;vBlink=1.0;vType=99u;vAtlasColor=0;vVel=vec3(0);vSeed=0.0;vAge=0.0;vImpact=vec2(0);vImpactStr=0.0;return;
}
int ti=clamp(uCurrentType>=0?uCurrentType:int(typeF),0,16);
 int sv=meshInfo[ti].x,nv=meshInfo[ti].y;
 if(nv<=0){gl_Position=vec4(0,-10,1,1);vBlink=1.0;return;}
 // 单draw-call: 顶点超出该type的mesh范围时跳过
 if(gl_VertexID>=nv){gl_Position=vec4(0,-10,1,1);vUV=vec2(0);vColor=vec4(0);vTexIdx=0;vLifeRatio=0;vGlow=0;vLight=0;vRim=0;vBlink=1.0;vType=99u;vAtlasColor=0;vVel=vec3(0);vSeed=0.0;vAge=0.0;vImpact=vec2(0);vImpactStr=0.0;return;}
    float texIdxF_early = particleData[base+17];
    // 蝴蝶mega-texture去重: variant 1/2/3共用同一纹理slot(149)
    if(int(texIdxF_early)==150||int(texIdxF_early)==151) texIdxF_early=149.0;
    if(ti==16){ sv += clamp(int(texIdxF_early)-148,0,9) * meshInfo[16].z; }
    int vi=gl_VertexID;
    vec4 d0=meshVerts[(sv+vi)*2];
    vec4 d1=meshVerts[(sv+vi)*2+1];
    vec3 mpos=d0.xyz; vec2 muv=vec2(d0.w,d1.x); vec3 mnor=d1.yzw;
    vec3 pos=vec3(particleData[base+0],particleData[base+1],particleData[base+2]);
    // === 视角俯仰 (v52: 以平视为基准, 只旋转mesh不旋转粒子位置) ===
    // 需求来源: 风主要求视角参数 0=俯视(从上往下看), 0.5=平视(水平观察), 1=仰视(从下往上看)
    //           以0.5平视为基准对齐昆虫渲染和飞行的坐标系
    // 数据来源: uViewAngle(float uniform), CPU从particle_ui.cpp的viewAngle_传入
    // 原理: camPitchAng是绕X轴的旋转角度, 只应用于mesh顶点(Step3), 不旋转粒子位置pos.xy
    //       → 飞行方向在任何视角下都一致(屏幕上方=远, 下方=近)
    // 正确性: t=0→ang=+π/2(绕X轴+90°=俯视), t=0.5→ang=0(不旋转=平视), t=1→ang=-π/2(仰视)
    float camPitchAng = 0.0;
    {
        float t=clamp(uViewAngle,0.0,1.0);
        // 分段线性插值: [0,0.5)→[+90°,0°], [0.5,1]→[0°,-90°]
        camPitchAng=(t<0.5)?mix(1.5708,0.0,t*2.0):mix(0.0,-1.5708,(t-0.5)*2.0);
        // 深度透视偏移: Z方向运动→屏幕Y偏移
        // 原理: 俯视时sin(ang)=+1 → pos.z>0(远处)的昆虫屏幕Y偏上(模拟高处更远)
        //       仰视时sin(ang)=-1 → pos.z>0的昆虫屏幕Y偏下
        //       平视时sin(ang)=0 → 仅靠透视投影自然缩放
        // 系数0.3: 控制深度透视强度(不宜过大, 否则远处昆虫飞出屏幕)
        float ca=cos(camPitchAng), sa=sin(camPitchAng);
        float depthShift = pos.z * sa * 0.3;
        pos.y += depthShift;
    }
    float size=particleData[base+3];
    float roll=particleData[base+8],pitch=particleData[base+9];
    float shapeParam=particleData[base+14]; // angVel.z = aspect ratio or flatness
    float seed=particleData[base+13];       // angVel.y = seed
    vLifeRatio=life/initLife;
    vAge=1.0-vLifeRatio;
    vSeed=seed;
    vVel=vec3(particleData[base+4],particleData[base+5],particleData[base+6]);
    // === Per-particle shape deformation ===
    uint type=uint(typeF);
    // 烟/雾: w=随机上限; 每粒子用 seed 映射到 [30%,100%], 滑条立刻生效
    if(type==11u || type==12u){
        if(type==12u){
            // v58烟雾: size=CS物理累积值(含按年龄扩散生长); VS只做临终微胀
            // (禁用 szHi 重算覆盖 — 那会丢弃「扩散速度」按存续时间的生长)
        } else {
            float szHi=max(uTypeVfx[type].w, 0.0);
            float tSz=fract(seed*0.01713+seed*0.00137);
            size=mix(szHi*0.30, szHi, tSz);
            size=clamp(size, 0.0, 1000.0);
        }
        // 临终微胀: 消散时略散开, 配合 alpha 缓出, 避免「啪」灭
        // 与寿命后25%淡出对齐的微胀
        float fadeOut=smoothstep(0.0, 0.25, vLifeRatio);
        fadeOut=fadeOut*fadeOut*(3.0-2.0*fadeOut);
        size *= mix(1.22, 1.0, fadeOut);
    }
    float texIdxF = particleData[base+17];
    float seedN = fract(sin(seed*0.013)*43758.5453);

    if(type<=1u){
        // 叶子/花瓣: shapeParam=aspect ratio(width/length)
        float aspect = clamp(shapeParam, 0.1, 1.5);
        mpos.x *= aspect;
        // 卷曲随seed变化: 每个粒子有不同的卷曲度 (0.5~1.8倍)
        float curlVar = 0.5 + seedN * 1.3;
        mpos.z *= curlVar;
        // 纵向弯曲: 叶尖更明显下垂 (宽叶比细长叶下垂更显著)
        float bendV = muv.y*2.0-1.0;
        float longBend = bendV*bendV * (0.3 + seedN*0.5) * mix(0.4, 1.0, smoothstep(0.2, 0.8, aspect));
        mpos.z += longBend;
        // 横向不对称卷曲 (模拟叶子自然一侧弯曲更多)
        float asymCurl = (seedN-0.5) * 0.15;
        mpos.z += muv.x * asymCurl * 2.0;
        // 扭曲: 沿长度方向轻微扭转 (真实落叶特征)
        float twist = sin(muv.y*3.14 + seedN*6.28) * 0.05;
        mpos.x += twist * (1.0-aspect*0.5);
        mnor = normalize(vec3(mnor.xy * curlVar, mnor.z + longBend*0.3));
        // 细长叶增加纵向波浪
        if(aspect < 0.35){
            float wave = sin(muv.y*6.28 + seedN*6.28) * 0.10;
            mpos.z += wave * (1.0-aspect/0.35);
        }
    }

    if(type==2u){
        // === 蒲公英: 8+种形态, 根据texIdx变体变形 ===
        // 变体= texIdx - TEX_DAND_BASE(22), 取值0~9
        int variant = clamp(int(texIdxF) - 22, 0, 9);

        // 变体配置:
        // 0: 球形中等绒毛+柄  1: 半球长绒毛+柄  2: 盘形稀疏长绒毛+柄
        // 3: 伞形稀疏+种子     4: 球形稀疏      5: 团状杂乱
        // 6: 密绒毛            7: 宽伞无种子    8: 中伞无种子  9: 窄伞无种子
        int showStemArr[10] = int[10](1,1,1,0,0,0,0,0,0,0);
        int showSeedArr[10] = int[10](0,0,0,1,0,0,0,0,0,0);
        int modeArr[10]     = int[10](0,1,2,3,0,0,0,3,3,3);
        float fanAngArr[10] = float[10](3.14,3.14,3.14,1.2,3.14,3.14,3.14,1.4,0.9,0.5);
        float skipArr[10]   = float[10](0.0,0.0,0.3,0.3,0.4,0.0,0.0,0.3,0.3,0.3);
        float lenArr[10]    = float[10](0.8,1.0,1.0,0.9,1.0,0.7,0.6,0.9,0.9,0.9);
        float bendArr[10]   = float[10](0.05,0.08,0.03,0.03,0.04,0.2,0.08,0.04,0.03,0.03);

        bool vis = true;
        float utag = muv.x;

        if(utag <= 1.0){
            // === 绒毛顶点 (u=0基部 ~ u=1末端) ===
            vec3 ndir = normalize(mnor);
            int mode = modeArr[variant];

            if(mode==1){ // hemisphere: 仅上半球
                if(ndir.y < -0.1) vis=false;
            } else if(mode==2){ // disc: 赤道带
                if(abs(ndir.y) > 0.35) vis=false;
            } else if(mode==3){ // fan: 锥形
                if(ndir.y < cos(fanAngArr[variant])) vis=false;
            }

            // 稀疏过滤: 使用确定性hash
            if(vis && skipArr[variant] > 0.01){
                float fh = fract(sin(dot(ndir, vec3(127.1,311.7,74.7))) * 43758.5453);
                if(fh < skipArr[variant]) vis=false;
            }

            if(vis){
                // 长度缩放: 沿径向方向缩放, 保持绒毛宽度不变
                // 分解mpos为径向分量和切向分量(宽度)
                vec3 radial = ndir * dot(mpos, ndir);  // 径向(沿绒毛长度方向)
                vec3 tangent = mpos - radial;           // 切向(绒毛宽度方向)
                mpos = radial * lenArr[variant] + tangent;
                // 弯曲: 末端横向偏移
                float bendN = sin(muv.x*4.0 + seedN*8.0) * bendArr[variant];
                vec3 perp = normalize(cross(ndir, vec3(0.01,1.0,0.01)));
                mpos += perp * bendN * muv.x;
                mnor = normalize(mpos + vec3(0.001));
            }
        } else if(utag >= 2.0 && utag < 3.0){
            // === 柄 ===
            if(showStemArr[variant] == 0) vis=false;
        } else if(utag >= 3.0){
            // === 种子 ===
            if(showSeedArr[variant] == 0) vis=false;
        }
        // 核心(utag~1.5): 始终可见

        if(!vis){
            gl_Position = vec4(0,-10,1,1);
            vUV=vec2(0); vColor=vec4(0); vTexIdx=0;
            vLifeRatio=0; vGlow=0; vLight=0; vRim=0; vType=99u;
            return;
        }
    }

    if(type==3u){
        // === Paper: 10种形状变体, 从报纸到小纸屑 ===
        // variant = texIdx - TEX_PAPER_BASE(32), range 0~9
        int pvariant = clamp(int(texIdxF) - 32, 0, 9);
        // per-variant aspect ratio + shape mode
        // mode 0=rectangle, 1=triangle, 2=torn, 3=small scrap
        int pmode[10] = int[10](0,0,1,1,2,0,3,2,1,3);       // shape modes
        float paspect[10] = float[10](1.4,0.7,1.0,0.5,1.2,0.9,0.3,1.5,0.6,0.25);
        float pscale[10] = float[10](1.0,0.85,0.95,0.7,1.1,0.8,0.35,1.0,0.55,0.25);
        
        float asp = paspect[pvariant];
        float scl = pscale[pvariant];
        int mode = pmode[pvariant];
        
        mpos.x *= asp;
        mpos.xy *= scl;
        mpos.z *= (0.3 + seedN * 0.5);
        
        if(mode==1){
            // Triangle: cut one corner
            float cutDir = mod(float(pvariant), 2.0) > 0.5 ? 1.0 : -1.0;
            if(muv.y > 0.7 && muv.x * cutDir > 0.0){
                // clip upper-right or upper-left corner
                float t = (muv.y - 0.7) / 0.3;
                mpos.x -= sign(mpos.x) * t * scl * 0.5;
            }
        } else if(mode==2){
            // Torn edges: irregular boundary
            float tear = perlin3D(vec3(muv.x*8.0, muv.y*8.0, seed*0.1)) * 0.15;
            mpos.x += tear;
            mpos.y += perlin3D(vec3(muv.x*6.0+17.0, muv.y*6.0, seed*0.1)) * 0.1;
        } else if(mode==3){
            // Small scrap: crumpled
            mpos.z += perlin3D(vec3(muv.x*12.0, muv.y*12.0, seed*0.2)) * 0.2;
            mpos.x += perlin3D(vec3(muv.x*10.0+5.0, muv.y*10.0, seed*0.2)) * 0.08;
        }
        // Slight random bend for all
        float bendV = muv.y*2.0-1.0;
        mpos.z += bendV*bendV * (0.1 + seedN*0.2);
        mnor = normalize(vec3(mnor.xy, mnor.z + 0.3));
    }

    if(type==8u){
        // 冰雹实体封闭 mesh: 按变体拉伸 (无体积洞)
        int hv=clamp(int(texIdxF)-82,0,9);
        float irreg=clamp(uTypeVfx[8].z,0.0,1.5);
        float sx[10]=float[10](1.00,0.82,1.05,0.92,1.12,0.70,1.20,0.78,0.90,1.00);
        float sy[10]=float[10](1.00,0.70,1.15,1.05,0.95,0.70,1.10,1.25,0.95,0.95);
        float sz[10]=float[10](1.00,0.85,1.05,0.92,1.10,0.70,1.15,0.78,0.90,0.88);
        mpos *= vec3(sx[hv], sy[hv], sz[hv]);
        float bump = perlin3D(mpos*2.8+vec3(seed*0.01))*(0.02+0.18*irreg);
        mpos += mnor * bump;
        float squash = clamp(shapeParam*0.25, 0.0, 0.45);
        mpos.y *= (1.0 - squash*0.5);
        mpos.xz *= (1.0 + squash*0.3);
        mnor = normalize(mnor);
    }

    if(type==16u){
        // === v21: 昆虫翅膀扇动 — 大幅3D运动+强扭转+强身体颠簸 ===
        float utag = muv.x;
        int isv = clamp(int(texIdxF) - 148, 0, 9);
        float phase = fract(seed * 0.013) * 6.2832;
        // v38: wingFreq = 每秒振动次数(Hz), 乘2π转为角频率
        float wingFreq = max(uTypeVfx[16].x, 0.01) * 6.2831853;
        // 非对称beat: 下扇猛烈(power stroke), 上扇优雅(recovery)
        float sinPhase = sin(uTime * wingFreq + phase);
        // 统一线性映射: sinPhase∈[-1,1] → flap01∈[0,1], 保证连续无停顿
        float flap01 = sinPhase * 0.5 + 0.5;
        // 身体颠簸: 仅蝶类(0-3,8,9)大幅颠簸, 其他物种不颠簸
        if(utag >= 2.25){
            float bobAmp;
            if(isv <= 3 || isv >= 8) bobAmp = 0.10;  // 蝶类/炫彩蝶/小精灵: 大幅颠簸
            else bobAmp = 0.0;  // 蜜蜂/甲虫/蜻蜓/豆娘: 不颠簸
            // 下扇时身体被推升 (用abs(sin)同步正向力)
            float beatForce = max(0.0, sin(uTime * wingFreq + phase));
            mpos.y += beatForce * bobAmp;
            mpos.y -= (1.0 - beatForce) * bobAmp * 0.3; // 上扇时微下沉
            // 横向摇摆 (蝶类特有 — 随beat左右晃)
            if(isv <= 3 || isv >= 8)
                mpos.x += sin(uTime * wingFreq * 0.5 + phase + 1.5) * bobAmp * 0.5;
        }
        if(utag < 2.25){
            bool isHind = (utag >= 1.0);
            bool isLeft = (mpos.x < 0.0);
            // v21: 扇翅角度范围 — 从水平下方到竖直上方
            // flap01=0 → 翅膀略低于水平(下扇终点), flap01=1 → 翅膀竖直(上扇终点)
            // 映射: ang = flap01 * range + minAng
            float flapRange, flapMin;
            if(isv == 5){
                // 甲虫: 前翅(鞘翅)完全不振动(ang=0); 后翅(翅膜)以展平为基准小幅振动
                if(!isHind){
                    flapRange = 0.0f; flapMin = 0.0f;  // 鞘翅: 静止覆盖背部
                } else {
                    flapRange = 0.70f; flapMin = -0.20f;  // 翅膜: 展平基准±20°
                }
            } else if(isv == 4){
                flapRange = 0.50f; flapMin = -0.24f;  // 蜜蜂: 展平状态振动 (~-14°~+14°)
            } else if(isv == 6){
                // 蜻蜓: 展平基准振动, 振幅中等(前后翅反相)
                flapRange = 1.00f; flapMin = -0.30f;  // 展平±30°
            } else if(isv == 7){
                // 豆娘: 展平基准振动, 振幅较小
                flapRange = 0.70f; flapMin = -0.20f;  // 展平±20°
            } else if(isv == 8){
                if(uInsectDisplayMode > 0.5){
                    // 单粒子展示模式: 翅膀固定在近水平展开 (展示翅面渲染效果)
                    flapRange = 0.34f; flapMin = -0.07f;
                    flap01 = 0.28 + sin(uTime * 2.0 + phase) * 0.06;
                } else {
                    // 正式飞行: 大幅扇翅 (振幅加倍)
                    flapRange = 3.0f; flapMin = -0.50f;
                }
            } else {
                flapRange = 3.0f; flapMin = -0.50f;  // 蝶类: 大幅扇翅 (振幅加倍)
            }
            // 蜻蜓/豆娘后翅: 与前翅反相振动(更真实的飞行姿态)
            if((isv == 6 || isv == 7) && isHind){
                flap01 = sin(sinPhase + 3.14159) * 0.5 + 0.5;
            }
            // 映射flap01到角度: 水平下方→竖直上方
            // 原理: flap01∈[0,1]线性映射到[flapMin, flapMin+flapRange]弧度范围
            float ang = flap01 * flapRange + flapMin;
            if(isHind && isv != 6 && isv != 7) ang *= 0.82; // 后翅幅度为前翅82%(空气动力学耦合)
            if(isLeft) ang = -ang;                           // 左翅反向(对称扇动)
            // === 3D翅膀运动: 绕Z轴旋转(身体纵轴) + 沿翅长轴扭转 ===
            // 需求来源: 翅膀扇动动画 — 翅尖上下运动+扭转
            // 数据来源: ang(扇动角度), mpos(Mesh空间顶点, 已Y↔Z交换), muv(UV)
            // 原理: 新坐标系 — X=翅长(左右), Y=翅法线(上下), Z=身体纵轴(前后)
            //       翅膀在XZ平面展开, 法线=(0,1,0)
            //       绕Z轴(身体轴)旋转ang: X→Y方向位移, 翅尖(x最大)Y方向位移最大 → 上下扇动
            // 正确性: 绕Z轴旋转矩阵 RZ(ang)作用于:
            //         x'=cos*x-sin*y, y'=sin*x+cos*y (z不变)
            //         翅膀初始y=0 → x'=cos*x, y'=sin*x (y'>0=翅尖抬起, <0=下压)
            float wingU_val = fract(utag);
            float wingDist = wingU_val;  // 0=翅根, 1=翅尖
            float ca = cos(ang), sa = sin(ang);
            float px = mpos.x;
            // 基础旋转: 绕Z轴 — X→Y (翅膀上下拍动)
            mpos.x = ca * px - sa * mpos.y;  // x' = cos*x - sin*y (y初始=0 → cos*x)
            mpos.y = sa * px + ca * mpos.y;  // y' = sin*x + cos*y → 翅尖(x大)上下扇动
            // mpos.z不变(翅宽方向=身体前后, 不参与扇动)
            // 风主要求: 翅膀平坦! 删除扭转(twist) — 扭转造成翅尖弯曲
            // 法线同步旋转 — 绕Z轴(与位置相同的旋转矩阵)
            // 数据来源: mnor(Mesh空间法线, 翅膀初始=(0,1,0))
            // 原理: 绕Z轴旋转: N'=(Nx*cos-Ny*sin, Nx*sin+Ny*cos, Nz)
            // 正确性: 初始法线(0,1,0) → (-sin(ang), cos(ang), 0)
            //         法线随扇动从正Y(背部朝天)倾斜 → 光照随扇动变化 ✓
            float norX_old = mnor.x, norY_old = mnor.y;
            mnor.x = norX_old * ca - norY_old * sa;
            mnor.y = norX_old * sa + norY_old * ca;
            mnor = normalize(mnor);
            // v35b: Z-sort纯靠mesh顶点顺序(后翅先画,前翅后画), VS不做z偏移
        }
    }

    // ===== 体积粒子: 单位盒仅作 raymarch 包围盒, 外观完全由物理驱动密度场 =====
    float splashW = particleData[base+23];
    vec3 pVel = vec3(particleData[base+4], particleData[base+5], particleData[base+6]);
    float impactStr = shapeParam;
    vec2 impactDir = vec2(particleData[base+12], particleData[base+15]); // pitchVel, yawVel 复用为撞击方向
    float volExtX = 1.0; // 保存云雾ext.x供VS size补偿
    if(type==6u||type==7u||type==9u||type==10u||type==11u||type==12u||type==14u||type==15u){
        vec3 ext = vec3(1.0);
        float vlen = length(pVel.xy);
        float ageLoc = clamp(1.0 - vLifeRatio, 0.0, 1.0);
        if(type==7u && splashW < 0.5){
            // 雨丝: mesh 必须是宽松 AABB (禁止极细盒破坏 raymarch 归一化)
            // 细丝外形 100% 由 FS dens 决定
            float stretch = 1.55 + clamp(vlen/200.0, 0.0, 1.6);
            ext = vec3(0.42, stretch, 0.42);
        } else if(type==7u && splashW < 1.5){
            // 雨落地水花: 与独立水花同 AABB
            float s = 1.15 + 0.35*ageLoc;
            ext = vec3(s*1.45, s*1.35, s*0.75);
            pitch = 0.0; roll = 0.0;
        } else if(type==7u){
            // 雨落地水波: 与独立水波同 AABB
            float s = 1.25 + 0.55*ageLoc;
            ext = vec3(s, 0.55 + 0.12*ageLoc, s);
            pitch = 0.0; roll = 0.0;
        } else if(type==14u){
            // 水花皇冠域: 更宽更高, 容纳冠环+飞沫
            float s = 1.15 + 0.35*ageLoc;
            ext = vec3(s*1.45, s*1.35, s*0.75);
            pitch = 0.0; roll = 0.0;
        } else if(type==15u){
            // 独立水波: 扁盘但仍需厚度命中 raymarch (形状不变)
            float s = 1.25 + 0.55*ageLoc;
            ext = vec3(s, 0.55 + 0.12*ageLoc, s);
            pitch = 0.0; roll = 0.0;
        } else if(type==9u){
            float lenMul = 0.85 + 0.50*clamp(uTypeVfx[9].x,0.0,1.5);
            float jagMul = 0.90 + 0.40*clamp(uTypeVfx[9].y,0.0,1.5);
            ext = vec3(1.15*jagMul, 2.50*lenMul, 1.15*jagMul);
            pitch = 0.0; roll = 0.0;
        } else if(type==10u){
            // 按火焰种差改 AABB: 火炬瘦高 / 地火扁宽 / 喷射细长
            int fsv=clamp(int(texIdxF)-102,0,9);
            float rise = clamp(max(pVel.y,0.0)/140.0, 0.0, 1.0);
            float fat=1.0, tall=1.15;
            if(fsv==0){ fat=1.45; tall=0.85; }
            else if(fsv==1){ fat=0.55; tall=1.70; }
            else if(fsv==2){ fat=1.00; tall=1.00; }
            else if(fsv==3){ fat=1.70; tall=1.15; }
            else if(fsv==4){ fat=0.75; tall=1.35; }
            else if(fsv==5){ fat=0.95; tall=1.05; }
            else if(fsv==6){ fat=0.80; tall=1.15; }
            else if(fsv==7){ fat=1.40; tall=0.70; }
            else if(fsv==8){ fat=0.40; tall=1.95; }
            else { fat=1.95; tall=0.55; }
            float turb = 0.08*clamp(uTypeVfx[10].y,0.0,1.5);
            ext = vec3(fat*(1.0+0.12*ageLoc+turb), tall*(1.05+0.30*rise), fat*(1.0+0.12*ageLoc+turb));
            pitch = 0.0; roll = 0.0;
        } else if(type==11u || type==12u){
            // v??云雾/烟雾分流包围盒: typeSteam(蒸汽/云雾)=扁盒横向铺展(保留原逻辑); typeSmoke(升腾烟)=竖直高盒烟柱(新)
            int cloudSV = int(clamp(texIdxF - (type==11u ? 112.0 : 122.0), 0.0, 9.0));
            if(type==12u){
                // v58 升腾烟系: 方形bbox(XZ=Y等宽, 非竖直拉高); 宽窄按variant
                // 3水蒸气(0-2) 3热雾(3-5) 4烟(6-9)
                float smkFat = 1.0;
                if(cloudSV==0)      smkFat = 1.10; // 沸腾水汽: 大团
                else if(cloudSV==1) smkFat = 1.05; // 温泉水汽: 中大团
                else if(cloudSV==2) smkFat = 0.72; // 蒸汽熨斗: 细束
                else if(cloudSV==3) smkFat = 1.15; // 桑拿热雾: 宽团
                else if(cloudSV==4) smkFat = 1.35; // 温泉热雾: 最宽薄展
                else if(cloudSV==5) smkFat = 1.15; // 火山酸雾: 宽团
                else if(cloudSV==6) smkFat = 0.66; // 炊烟袅袅: 细瘦
                else if(cloudSV==7) smkFat = 1.10; // 浓密黑烟: 粗浓
                else if(cloudSV==8) smkFat = 0.60; // 香炉青烟: 更细
                else                smkFat = 0.44; // 蜡烛余烟: 最细
                ext = vec3(smkFat, 1.0, smkFat); // 方形bbox: X=Y=Z等比例(雾/烟横向铺展)
            } else {
                // typeSteam(蒸汽/云雾): 保留原扁盒逻辑(横向铺展)
                if(cloudSV==5) ext = vec3(1.60, 0.40, 1.60);   // 棉花白云: 宽厚比4:1
                else if(cloudSV==4) ext = vec3(2.00, 0.50, 2.00); // 水汽白云: 宽厚比4:1
                else ext = vec3(2.00, 0.50, 2.00);              // 蒸汽/雾气: 扁平, 宽厚比4:1
            }
            volExtX = ext.x;
            pitch = 0.0; roll = 0.0;
        } else if(type==6u){
            ext = vec3(1.15, 1.05, 1.15); // snow enlarged AABB avoid clipping
        } else {
            float squash = clamp(impactStr*0.12, 0.0, 0.25);
            ext = vec3(0.85+squash, 0.85-squash*0.35, 0.85+squash);
        }
        // 先保存单位局部位 (供 FS raymarch 一致归一化), 再施 ext 到裁剪空间
        vec3 localUnit = mpos;
        mpos *= ext;
        // 雨丝体积域对齐速度方向
        if(type==7u && splashW < 0.5){
            if(vlen > 1.0){
                vec2 dir = pVel.xy / vlen;
                float ang = atan(dir.x, -dir.y);
                float ca=cos(ang), sa=sin(ang);
                vec3 p0 = mpos;
                mpos = vec3(ca*p0.x + sa*p0.y, -sa*p0.x + ca*p0.y, p0.z);
                localUnit = vec3(ca*localUnit.x + sa*localUnit.y, -sa*localUnit.x + ca*localUnit.y, localUnit.z);
            }
        }
        // FS 在稳定单位盒 [-1,1] raymarch; 投影仍用 ext 后的 mpos
        vLocalPos = localUnit * 2.0;
    }

    // === Roll/Pitch旋转 — 全类型通用 ===
    // 需求来源: 粒子姿态旋转 — 叶子翻滚, 花瓣飘旋, 昆虫banking
    // 数据来源: roll=p.rotation.x(绕Z轴=banking), pitch=p.rotation.y(绕X轴=俯仰)
    // 原理: 先做pitch(绕X轴), 再做roll(绕Z轴)
    //   昆虫: pitch和roll由CS计算为微弱banking值, 主要朝向由heading旋转处理
    float cr=cos(roll),sr=sin(roll),cp=cos(pitch),sp=sin(pitch);
    mat3 mx=mat3(1,0,0,0,cp,-sp,0,sp,cp);  // Rx(pitch)
    mat3 mz=mat3(cr,-sr,0,sr,cr,0,0,0,1);  // Rz(roll)
    vec3 rp=mz*mx*mpos; vec3 rn=mz*mx*mnor;
    vec3 rtan = mz*mx*vec3(1,0,0);
    vec3 rbit = mz*mx*vec3(0,1,0);
    // === 昆虫heading: 从速度方向计算身体朝向 ===
    // 需求来源(消息#5518): 蝶/蜂/甲虫身体朝向飞行方向+头部45°朝上; 蜻蜓/豆娘身体与xz平面平行
    //
    // Mesh坐标系(particle_mesh.cpp行1089-1100确认): 
    //   X=翅长(左右), Y=翅法线(上下/背), Z=身体纵轴
    //   头 = -Z (远方), 尾 = +Z (近处)
    //   (交换代码: old(x,y,z)→new(x,z,-y), old头=+Y→new z=-Y=-bodyLen→头=-Z)
    //
    // 目标: 将头(-Z)旋转到pVel(飞行速度方向)
    //
    // Step1 绕Y轴(yawH): 旋转XZ平面, 使头(-Z)对齐vel.xz水平投影方向
    //   Ry(θ): x'=x*cos+z*sin, z'=-x*sin+z*cos
    //   头(0,0,-1)经Ry(θ): x'=-sin(θ), z'=-cos(θ)
    //   要使(-sin(θ),-cos(θ))方向=normalize(fwd.x,fwd.z)
    //   → sin(θ)=-fwd.x/|fwd.xz|, cos(θ)=-fwd.z/|fwd.xz|
    //   → θ=atan(-fwd.x, -fwd.z)
    //   验证: fwd=(1,0,0)向右飞→θ=atan(-1,0)=-π/2→头: x'=-sin(-π/2)=1=+X ✓头朝右
    //         fwd=(0,0,-1)向远处飞→θ=atan(0,1)=0→头保持-Z ✓
    //
    // Step2 绕X轴(pitchH): 旋转YZ平面, 抬高/降低头部
    //   Rx(θ): y'=y*cos-z*sin, z'=y*sin+z*cos
    //   头(0,0,-1)经Rx(θ): y'=sin(θ), z'=-cos(θ)
    //   要头朝上(y'>0)→sin(θ)>0→θ>0
    //   蝶/蜂/甲虫: pitchH = +0.7854(45°朝上) + velPitch(跟随垂直速度)
    //   蜻蜓/豆娘: pitchH = velPitch (与xz平面平行, 无偏置)
    if(type==16u){
        vec3 fwd = pVel;
        float fwdXZ = length(fwd.xz);
        float fwdLen3D = length(fwd);
        // 速度太小时使用默认方向(头朝-Z远方), 避免数值不稳定
        // 注意: 蜻蜓悬停时速度小但不会完全为零(有微弱速度), heading仍能工作
        if(fwdLen3D < 1.0){
            // 低速时混合默认方向, 越慢越偏向默认(防抖动)
            float blend = fwdLen3D / 1.0;  // 0→默认方向, 1→真实方向
            fwd = mix(vec3(0.0, 0.0, -1.0), fwd / max(fwdLen3D, 0.001), blend);
            fwdXZ = length(fwd.xz);
            if(fwdXZ < 0.001) fwdXZ = 1.0;
        }

        int isv = clamp(int(texIdxF_early) - 148, 0, 9);

        // 变换顺序: 先Pitch(局部俯仰)后Yaw(世界转向)!
        // 原因: Pitch绕X轴旋转YZ分量, 对头(0,0,-1)产生Y分量(头朝上);
        //       然后Yaw绕Y轴旋转XZ分量, 把头转到飞行水平方向.
        //       如果先Yaw后Pitch, yaw后头的Y/Z=0, Rx不再产生Y偏移→头部不会朝上!

        // Step1: Pitch — 绕X轴旋转, 抬高头部 (在yaw之前, 局部空间)
        // 头(0,0,-1)经Rx(θ): y'=sin(θ), z'=-cos(θ)
        // pitchH>0→y'>0→头朝上 ✓
        float velPitch = atan(fwd.y, max(fwdXZ, 0.001));
        float pitchH = velPitch;  // 基础: 跟随垂直速度
        // 蝶/蜂/甲虫(isv!=6,7): 头部45°朝上偏置
        // 炫彩蝶展示模式: 头不抬起, 俯视正对(头向上翅膀展平)
        if(isv == 8 && uInsectDisplayMode > 0.5){
            pitchH = 0.0;  // 展示: 头正对相机 (强制0, 不随速度俯仰 — 翅膀展平)
        } else if(isv != 6 && isv != 7){
            pitchH += 0.7854;  // +45°: 头朝上
        }
        // 限制俯仰范围: ±60°(防止翻转)
        pitchH = clamp(pitchH, -1.0472, 1.0472);
        float pca = cos(pitchH), psa = sin(pitchH);
        // Rx(pitchH): y'=y*cos-z*sin, z'=y*sin+z*cos
        float rpy_x = rp.y*pca - rp.z*psa;
        float rpz_x = rp.y*psa + rp.z*pca;
        rp = vec3(rp.x, rpy_x, rpz_x);
        float rny_x = rn.y*pca - rn.z*psa;
        float rnz_x = rn.y*psa + rn.z*pca;
        rn = vec3(rn.x, rny_x, rnz_x);
        float rty_x = rtan.y*pca - rtan.z*psa;
        float rtz_x = rtan.y*psa + rtan.z*pca;
        rtan = vec3(rtan.x, rty_x, rtz_x);
        float rby_x = rbit.y*pca - rbit.z*psa;
        float rbz_x = rbit.y*psa + rbit.z*pca;
        rbit = vec3(rbit.x, rby_x, rbz_x);

        // Step2: Yaw — 绕Y轴旋转, 头对齐vel.xz水平方向 (在世界空间)
        // 头现在是(sin(pitchH), 0, -cos(pitchH)) (pitch后), Y不变
        // Ry(θ): x'=x*cos+z*sin, z'=-x*sin+z*cos
        // 要头水平投影方向=normalize(fwd.x,fwd.z) → θ=atan(-fwd.x, -fwd.z)
        // 验证: 向右飞fwd=(1,0,0)→θ=atan(-1,0)=-π/2→头x'方向=+X ✓
        float yawH = atan(-fwd.x, -fwd.z);
        if(isv == 8 && uInsectDisplayMode > 0.5){
            yawH = 0.0;  // 展示: 头朝-Z(相机), 不随速度转向 — 翅膀左右对称展开
        }
        float yca = cos(yawH), ysa = sin(yawH);
        // Ry(yawH): x'=x*cos+z*sin, z'=-x*sin+z*cos
        float rpx_y = rp.x*yca + rp.z*ysa;
        float rpz_y = -rp.x*ysa + rp.z*yca;
        rp = vec3(rpx_y, rp.y, rpz_y);
        float rnx_y = rn.x*yca + rn.z*ysa;
        float rnz_y = -rn.x*ysa + rn.z*yca;
        rn = vec3(rnx_y, rn.y, rnz_y);
        float rtx_y = rtan.x*yca + rtan.z*ysa;
        float rtz_y = -rtan.x*ysa + rtan.z*yca;
        rtan = vec3(rtx_y, rtan.y, rtz_y);
        float rbx_y = rbit.x*yca + rbit.z*ysa;
        float rbz_y = -rbit.x*ysa + rbit.z*yca;
        rbit = vec3(rbx_y, rbit.y, rbz_y);
    }

    // === 相机俯仰旋转(camPitch): 绕X轴旋转Y/Z ===
    // 需求来源: 视角参数(uViewAngle)控制俯视/平视/仰视 — camPitchAng在行3018-3027计算
    // 数据来源: camPitchAng(float, 0=平视, ±π/2=俯/仰视)
    // 原理: 绕X轴旋转矩阵 Rx(camPitchAng)作用于Y/Z分量:
    //   y' = y*cos - z*sin, z' = y*sin + z*cos
    //   新坐标系下(翅膀XZ平面, 法线+Y, 身体轴+Z):
    //   平视(0°): 不旋转 → 翅膀水平(XZ平面), 从侧面看到上下扇动
    //   俯视(+90°): +Y(翅法线)→+Z(朝相机), +Z(头)→-Y(朝下) → 看到背部展开面
    //   仰视(-90°): +Y(翅法线)→-Z(远离), +Z(头)→+Y(朝上) → 看到腹部
    // 正确性: rp/rn/rtan/rbit全部用同一旋转矩阵, 保持空间一致性
    {
        float cca=cos(camPitchAng), csa=sin(camPitchAng);
        // 位置
        float ry = rp.y*cca - rp.z*csa;
        float rz = rp.y*csa + rp.z*cca;
        rp = vec3(rp.x, ry, rz);
        // 法线
        float rny = rn.y*cca - rn.z*csa;
        float rnz = rn.y*csa + rn.z*cca;
        rn = vec3(rn.x, rny, rnz);
        // 切线
        float t_y = rtan.y*cca - rtan.z*csa;
        float t_z = rtan.y*csa + rtan.z*cca;
        rtan = vec3(rtan.x, t_y, t_z);
        // 副切线
        float b_y = rbit.y*cca - rbit.z*csa;
        float b_z = rbit.y*csa + rbit.z*cca;
        rbit = vec3(rbit.x, b_y, b_z);
    }
    // 炫彩蝶展示模式(uInsectDisplayMode=1): mesh质心居中补偿, 正式飞行(0)不受影响
    // (头向上展平姿态下质心偏上偏右, 实测 mesh偏移 +0.28,+1.33)
    if(uInsectDisplayMode > 0.5 && type == 16u){
        int isvDisp = clamp(int(texIdxF_early) - 148, 0, 9);
        if(isvDisp == 8){
            rp.xy += vec2(0.28, 1.33);
        }
    }
    vNormalVS = rn;
    vTangentVS = rtan;
    vBitangentVS = rbit;
    vInitLife = initLife;
    vImpact = length(impactDir) > 0.01 ? normalize(impactDir) : vec2(0.0);
    vImpactStr = impactStr;
    // 体积粒子禁止随 Z 放大冲镜 (旧 depthF 会让靠近镜头的团块遮满屏)
    bool isVol=(type==6u||type==7u||type==9u||type==10u||type==11u||type==12u||type==14u||type==15u);
    float dF=isVol ? 1.0 : (1.0+pos.z*0.001);
    float screenScale = uScreenSize.y / 1080.0;
    if(isVol) screenScale = mix(1.0, screenScale, 0.35);
    float sizeMul = 1.0;
    if(type==7u){
        if(splashW >= 1.5) sizeMul = 1.2;       // 同独立水波
        else if(splashW >= 0.5) sizeMul = 0.345; // 同独立水花(缩小后)
        else sizeMul = 1.15;
    }
    if(type==9u) sizeMul = 1.35;
    if(type==10u) sizeMul = 1.55;
    if(type==11u){
        // 云雾: 补偿 volCloudCore 可见半径 (~0.58) 和 ext.x
        // 目标: 可见云宽 = 2 * paramSize
        // 可见全宽 ≈ 0.58 * volExtX * size = 2 * paramSize → sizeMul = 2/(0.58*volExtX)
        sizeMul = 2.0 / (0.58 * volExtX);
    }
    if(type==12u){
        // v58烟雾: 统一按云雾基准补偿(ext=1.0), per-variant宽窄由volCloudCore scl控制
        // (旧公式ext=0.44时sizeMul=7.85→粒子3447px巨淡不可见; ext=1.35时反而小)
        sizeMul = 2.0 / 0.58;
    }
    if(type==14u) sizeMul = 0.345; // 原 1.15, 减小70%
    if(type==15u) sizeMul = 1.2;
    if(type==6u){
        // 蓬松度轻微影响尺寸; 默认 sizeBase=60
        float fluff=clamp(uTypeVfx[6].x,0.0,1.5);
        sizeMul=mix(0.85,1.25,fluff/1.5);
    }
    if(type==8u){
        int hv=clamp(int(texIdxF)-82,0,9);
        float hs[10]=float[10](1.00,0.85,1.10,0.95,1.25,0.55,1.40,0.80,1.05,1.00);
        sizeMul = 0.29 * hs[hv]; // 缩小80% (原1.45)
    }
    if(type==16u){
        // 昆虫: 每种variant有独立mesh, 不需要额外缩放
        sizeMul = 1.0;
        // 出生scale-up + 死亡scale-down: 固定0.66秒
        // 淡入: 从0.3倍→1.0倍(0.66秒), 淡出: 从1.0倍→0.3倍(最后0.66秒)
        float ageSecVS = (1.0 - vLifeRatio) * initLife;
        float remainSecVS = vLifeRatio * initLife;
        float birthScale = smoothstep(0.0, 0.66, ageSecVS);
        float deathScale = smoothstep(0.0, 0.66, remainSecVS);
        float fadeScale = birthScale * deathScale;
        sizeMul *= mix(0.3, 1.0, fadeScale);
    }
    if(isVol){
        float cap=64.0;
        if(type==7u){
            if(splashW < 0.5) cap=28.0;
            else if(splashW < 1.5) cap=32.0; // 雨配套水花可见 (size~70*0.345)
            else cap=130.0; // 同独立水波
        }
        else if(type==9u) cap=150.0;
        else if(type==10u) cap=160.0;
        else if(type==11u||type==12u) cap=2500.0; // 允许 sizeMul 补偿后的大尺寸
        else if(type==15u) cap=130.0;
        else if(type==14u) cap=26.0; // 原 88, 减小70%
        else if(type==6u) cap=120.0;
        size = min(size * sizeMul, cap);
    } else size *= sizeMul;
    // === Phase1: 真正的3D透视投影 ===
    // 需求来源: 昆虫3D模型需要透视效果(近大远小), 不是正交投影
    // 数据来源: pos(粒子位置, 已含camPitch深度偏移), rp(mesh顶点偏移, 已含flap+roll/pitch+camPitch旋转)
    //           size(粒子尺寸), screenScale(屏幕缩放, 基准1080p)
    // 原理: 世界空间合成 worldPos = pos + rp*size, 然后透视除法
    //   cameraDist = screenH*2: 相机距离(像素), 提供有效透视(Z=±500时persp=0.81~1.30, 近大远小明显)
    //   viewZ = cameraDist - worldPos.z: 视图空间深度(正值=在相机前方)
    //   persp = focalLen / viewZ: 透视缩放因子(近大远小)
    //   screenPos = worldPos.xy * persp: 透视投影后的屏幕坐标
    // 正确性: pos和rp均已含camPitch旋转 → worldPos在"相机对齐空间" → 透视投影正确
    if(!isVol){
        // === 光晕溢出pass: isv>=8发光昆虫放大mesh (uHaloPass=1) ===
        // mesh顶点向外扩展1.4倍, 产生mesh外光晕像素 (非additive, over blend)
        // v3: 1.8→1.4 (风主: 溢出太多需减半)
        vec3 rpHalo = rp;
        if(uHaloPass == 1 && type == 16u){
            int isvH = clamp(int(texIdxF) - 148, 0, 9);
            if(isvH >= 8){
                // 只放大翅膀(X/Y平面), 不放大Z避免前后穿透
                rpHalo.xy *= 1.4;
                rpHalo.z *= 0.9;
            }
        }
        // 世界空间顶点: 粒子位置 + mesh偏移 * size
        vec3 worldPos = vec3(pos.x + rpHalo.x * size * screenScale,
                             pos.y + rpHalo.y * size * screenScale,
                             pos.z + rpHalo.z * size * screenScale);
        float cameraDist = uScreenSize.y * 2.0;  // 相机距离(像素) — 较近以增强Z方向透视感
        float focalLen   = uScreenSize.y * 2.0;  // 焦距(像素)
        // 视图空间Z (正值=在相机前方, 负值=在相机后方应被裁剪)
        float viewZ = cameraDist - worldPos.z;
        // 接近镜头淡出: viewZ太小时(靠近相机)平滑淡出, 避免突然消失
        vNearFade = smoothstep(cameraDist * 0.05, cameraDist * 0.15, viewZ);
        viewZ = max(viewZ, cameraDist * 0.08);  // 防止除零和透视反转
        // 视图空间位置 (供FS dFdx/dFdy计算真实面法线和透视校正)
        vec3 viewPos = vec3(worldPos.x, worldPos.y, viewZ);
        vLocalPos = viewPos;
        // 透视除法: 屏幕坐标 = 世界XY × (焦距/深度)
        float persp = focalLen / viewZ;
        vec2 screenPos = worldPos.xy * persp;
        // NDC深度: 映射viewZ到[0,1], 用于深度排序
        float depthNDC = clamp(1.0 - viewZ / (cameraDist * 2.0), 0.0, 0.99);
        gl_Position = vec4(screenPos / (uScreenSize * 0.5), depthNDC * 2.0 - 1.0, 1.0);
    } else {
    // === 体积粒子: raymarch投影 (保持旧逻辑) ===
    vNearFade = 1.0;  // 体积粒子不做接近镜头淡出
    float perspStrength = 0.05;
    float worldZPersp = pos.z * 0.0005f;
    float perspFactor = 1.0 / (1.0 + worldZPersp + rp.z * perspStrength);
    vec2 sp2 = pos.xy + rp.xy * size * dF * perspFactor * screenScale;
    float meshZContrib = rp.z * size * 0.08;
    float depthNDC=clamp((pos.z + meshZContrib)*0.0005,0.0,0.99);
    gl_Position=vec4(sp2/(uScreenSize*0.5),depthNDC*2.0-1.0,1.0);
    }
vUV=muv; vTexIdx=int(particleData[base+17]);
 float hue=particleData[base+18],lit=particleData[base+19];
float alpha=particleData[base+20];
// hue<0: 随机模型 → 贴图经典色 (禁止 (-1,1,1) 伪青蓝)
if(hue < 0.0){
vAtlasColor=1;
// 风主钦定: 炫彩蝶(isv==8, vTexIdx==156)默认初始颜色 = 紫色 C834F5
// (meshClassicRGB(16) 是通用昆虫蓝, 不适合炫彩蝶; 小精灵isv9默认走纹理黄色)
if(type==16u && vTexIdx==156){
    vColor=vec4(200.0/255.0, 52.0/255.0, 245.0/255.0, alpha);
}else{
    vColor=vec4(meshClassicRGB(type),alpha);
}
}else{
vAtlasColor=0;
// typeColor.z 编码: 整数部分=hue, 小数部分=saturation override
float satOverride = fract(hue);
hue = floor(hue);
float sat=0.8;
if(type==0u)sat=0.7;else if(type==1u)sat=0.8;else if(type==2u)sat=0.22;
else if(type==3u)sat=0.12;else if(type==4u)sat=0.95;else if(type==5u)sat=0.95;
else if(type==6u)sat=0.0;else if(type==7u)sat=0.04;else if(type==8u)sat=0.03;
else if(type==9u)sat=0.85;else if(type==10u)sat=0.95;else if(type==11u)sat=0.04;
else if(type==12u)sat=0.08;else if(type==13u)sat=0.95;
 else if(type==14u||type==15u)sat=0.45;
 else if(type==16u)sat=0.80;
 if(satOverride > 0.001) sat = satOverride;
 // 云雾: L=1 时 HSL 无色相; 有饱和度时压低 L 让自定义色可见
 float litUse=lit;
 if((type==11u||type==12u) && sat>0.04) litUse=min(lit, 0.78);
 vColor=vec4(hsl2rgb(mod(hue,360.0)/360.0,litUse,sat)*(1.0+litUse*0.35),alpha);
}
// v40: 方向光照 — 从per-type uTypeLight读取(roll°,pitch°,strength)
// 默认(0,0,1)→ L=normalize(0.3,0.4,0.8) 保持原始look
{
    vec4 lightParams = uTypeLight[min(type, 16u)];
    float rollRad  = radians(lightParams.x);
    float pitchRad = radians(lightParams.y);
    float lStr     = clamp(lightParams.z, 0.0, 2.0);
    vec3 Lbase = vec3(0.3, 0.4, 0.8);
    float cr = cos(rollRad), sr = sin(rollRad);
    vec3 Lr = vec3(cr*Lbase.x - sr*Lbase.y, sr*Lbase.x + cr*Lbase.y, Lbase.z);
    float cp = cos(pitchRad), sp = sin(pitchRad);
    vec3 L = normalize(vec3(Lr.x, Lr.y*cp - Lr.z*sp, Lr.y*sp + Lr.z*cp));
    // 光照强度: 0=几乎纯黑(0.08环境光), 1=默认(0.30环境+0.70方向), 2=强光
    float ambient = mix(0.08, 0.30, clamp(lStr, 0.0, 1.0));
    float dirAmt = lStr * 0.70;
    vLight = ambient + max(0.0, dot(rn, L)) * dirAmt;
}
// vRim: 掠射角因子 — 供FS各向异性和复眼高光使用
// 需求来源: 各向异性需要掠射角信息; 复眼需要边缘高光
// 数据来源: rn(VS中已含flap+roll/pitch+camPitch旋转的法线), V=(0,0,1)(视线方向)
// 原理: 法线正对相机(法线z≈1)→dot≈1→rim≈0(正面无散射);
//       法线侧对相机(法线z≈0)→dot≈0→rim≈1(掠射角散射强)
// 正确性: rn已含camPitch旋转 → 平视时翅法线≈(0,0,1)→rim≈0;
//         俯视时camPitch把翅法线旋转→z减小→rim增大 → 掠射角散射增强 ✓
vRim=pow(1.0-max(0.0,dot(rn,vec3(0,0,1))),2.0);
// v41: 各向异性改用屏幕空间面法线, 不再需要VS传法线
// vNormal = rn; // (removed)
 vGlow=0.0;
 if(type==4u||type==5u)vGlow=1.0;else if(type==9u)vGlow=0.0;
 else if(type==10u)vGlow=0.0;else if(type==13u)vGlow=0.0;
 // 昆虫: vfxB控制所有种类发光强度. 虚幻种类(isv>=8)默认1.0, 其他种类默认0
 else if(type==16u){
   int isv=clamp(int(texIdxF)-148,0,9);
   float userGlow = clamp(uTypeVfx[16].y, 0.0, 1.5);
   if(userGlow > 0.001) vGlow = userGlow;  // 用户设置了发光强度 → 所有种类都发光
   else if(isv >= 8) vGlow = 1.0;          // 无设置时, 仅虚幻种类默认发光
 }
 vType=type;
 // === 闪烁: 只对发光类型生效 ===
 float blinkFreq=0.0;
 if(type==4u)blinkFreq=3.0;else if(type==5u)blinkFreq=1.5;
 else if(type==9u)blinkFreq=3.5; // 轻闪, 禁止整段灭灯
 // Fire: 体积噪声自带闪烁, 禁止硬 blink 导致狂闪/验收抓黑帧
 else if(type==13u)blinkFreq=4.0;
 if(blinkFreq>0.5){
 float phase=fract(sin(seed*0.013)*43758.5453)*6.2831853;
 float bt=uTime*6.2831853;
 float blinkRaw=sin(blinkFreq*bt+phase)*0.6+sin(blinkFreq*2.7*bt+phase*1.3)*0.4;
 vBlink=0.3+0.7*(0.5+0.5*blinkRaw);
 }else{
 vBlink=1.0;
 }
}
)GLSL";
static const char *kFS_ParticleMesh = R"GLSL(#version 430 core
in vec2 vUV; in vec4 vColor; flat in int vTexIdx;
in float vLifeRatio; in float vGlow; in float vLight; in float vRim;
in float vBlink;
in float vNearFade;   // v51: 接近镜头淡出因子
flat in uint vType;
flat in int vAtlasColor;
in vec3 vLocalPos;
in vec3 vNormalVS;     // v50: 顶点法线(视图空间)
in vec3 vTangentVS;    // 切线(视图空间)
in vec3 vBitangentVS;  // 副切线(视图空间)
in float vSplash;
in vec3 vVel;
in float vSeed;
in float vAge;
in float vInitLife;
in vec2 vImpact;
in float vImpactStr;
// (v41: vNormal已移除, 各向异性用屏幕空间面法线)
uniform sampler2D uTextureAtlas;
uniform vec4 uAtlasUVs[256]; uniform int uAtlasCount;
uniform float uTime;
uniform vec4 uTypeVfx[17]; // 含type16昆虫
// per-type 光照/各向异性/法线/风力参数 (替代全局uniform, 实现per-emitter独立性)
uniform vec4 uTypeLight[17];      // [lightDirRoll, lightDirPitch, lightDirStr, envAmbientCoef]
uniform vec4 uTypeAniso[17];    // [anisoR, anisoG, anisoB, anisoStrength]
uniform vec4 uTypeNormalWind[17]; // [normalMapEnabled(0/1), normalStrength, breezeScale, airwaveScale]
uniform vec2 uScreenSize;
uniform vec4 uAniso; // v37: 各向异性 (xyz=颜色, w=强度, 0=关)
uniform int uUseNormalMap = 1; // 法线贴图开关: 1=开(默认), 0=关
uniform float uNormalStrength = 0.3; // 法线贴图强度: 0~1, 默认0.3
uniform int uDebugMode = 0; // 0=正常, 1=只输出diffuse, 2=只输出specular, 3=只输出normal_rgb, 4=只输出aniso
uniform int uTestFlags = 0; // auto-test调试标志: bit1=关闭身体(仅翅膀)
uniform int uHaloPass = 0; // 1=光晕溢出pass(放大mesh输出halo色), 0=正常翅膀
// 全局方向光照: x=roll角(0-360), y=pitch角(0-360), z=强度(0=无, 1=默认, 2=强)
uniform vec3 uLightDir = vec3(0.0, 0.0, 1.0);
uniform vec3 uEnvAmbient = vec3(0.15, 0.15, 0.15); // 全局环境光颜色(图片平均色)
uniform float uEnvAmbientCoef = 1.0; // 环境光系数(0~2, 用户控制)
uniform vec3 uLtGlow;
uniform sampler2D uSceneTex;
uniform int uHasScene; // 1=可采样背景做真折射
uniform int uSceneUVMode; // 0=全屏UV, 1=图片UV(uImgRect)
uniform vec4 uImgRect; // FBO 像素: left, bottom, width, height (gl_FragCoord 空间)
uniform sampler2D uAtmosMask;
uniform int uAtmosMode;
uniform int uMaskUvLocal;
uniform vec2 uAtmosCenter;
uniform vec2 uAtmosDisp;
uniform vec2 uAtmosCosSin;
uniform sampler2D uWorleyCycleTex; // 独立Worley循环纹理 (128x16384, 128帧)
uniform sampler2D uPerlinNormalTex; // 预生成Perlin法线贴图 (256x256, RGBA: R=height, G=dhdx, B=dhdy)
out vec4 fragColor;
vec3 fshsl(float h,float l,float s){
 float C=(1.0-abs(2.0*l-1.0))*s,X=C*(1.0-abs(mod(h*6.0,2.0)-1.0)),M=l-C*0.5;
 vec3 rgb;
 if(h<1.0/6.0)rgb=vec3(C,X,0);else if(h<2.0/6.0)rgb=vec3(X,C,0);
 else if(h<3.0/6.0)rgb=vec3(0,C,X);else if(h<4.0/6.0)rgb=vec3(0,X,C);
 else if(h<5.0/6.0)rgb=vec3(X,0,C);else rgb=vec3(C,0,X);
 return rgb+M;
}

// === Worley 2D noise (GPU程序化纹理: 鳞片/斑点/细胞结构) ===
// 返回 vec2(F1, F2): F1=最近特征点距离, F2=第二近
vec3 worleyPermute(vec3 x){ return mod((34.0*x+1.0)*x, 289.0); }
vec2 worley2D(vec2 P, float jitter){
  float K=0.142857142857, Ko=0.428571428571;
  vec2 Pi=mod(floor(P),289.0);
  vec2 Pf=fract(P);
  vec3 oi=vec3(-1.0,0.0,1.0);
  vec3 of=vec3(-0.5,0.5,1.5);
  vec3 px=worleyPermute(Pi.x+oi);
  vec3 p=worleyPermute(px.x+Pi.y+oi);
  vec3 ox=fract(p*K)-Ko; vec3 oy=mod(floor(p*K),7.0)*K-Ko;
  vec3 dx=Pf.x+0.5+jitter*ox; vec3 dy=Pf.y-of+jitter*oy;
  vec3 d1=dx*dx+dy*dy;
  p=worleyPermute(px.y+Pi.y+oi);
  ox=fract(p*K)-Ko; oy=mod(floor(p*K),7.0)*K-Ko;
  dx=Pf.x-0.5+jitter*ox; dy=Pf.y-of+jitter*oy;
  vec3 d2=dx*dx+dy*dy;
  p=worleyPermute(px.z+Pi.y+oi);
  ox=fract(p*K)-Ko; oy=mod(floor(p*K),7.0)*K-Ko;
  dx=Pf.x-1.5+jitter*ox; dy=Pf.y-of+jitter*oy;
  vec3 d3=dx*dx+dy*dy;
  vec3 d1a=min(d1,d2); d2=max(d1,d2);
  d2=min(d2,d3); d1=min(d1a,d2); d2=max(d1a,d2);
  d1.xy=(d1.x<d1.y)?d1.xy:d1.yx;
  d1.xz=(d1.x<d1.z)?d1.xz:d1.zx;
  d1.yz=min(d1.yz,d2.yz); d1.y=min(d1.y,d1.z); d1.y=min(d1.y,d2.x);
  return sqrt(d1.xy);
}

// === Worley 3D noise (体积噪声: 烟雾/云层扰动) ===
vec2 worley3D(vec3 P, float jitter){
  float K=0.142857142857, Ko=0.428571428571;
  float K2=0.020408163265306, Kz=0.166666666667, Kzo=0.416666666667;
  vec3 Pi=mod(floor(P),289.0);
  vec3 Pf=fract(P)-0.5;
  vec3 Pfx=Pf.x+vec3(1.0,0.0,-1.0);
  vec3 Pfy=Pf.y+vec3(1.0,0.0,-1.0);
  vec3 Pfz=Pf.z+vec3(1.0,0.0,-1.0);
  vec3 p=worleyPermute(Pi.x+vec3(-1.0,0.0,1.0));
  vec3 p1=worleyPermute(p+Pi.y-1.0); vec3 p2=worleyPermute(p+Pi.y);
  vec3 p3=worleyPermute(p+Pi.y+1.0);
  vec3 p11=worleyPermute(p1+Pi.z-1.0); vec3 p12=worleyPermute(p1+Pi.z);
  vec3 p13=worleyPermute(p1+Pi.z+1.0);
  vec3 p21=worleyPermute(p2+Pi.z-1.0); vec3 p22=worleyPermute(p2+Pi.z);
  vec3 p23=worleyPermute(p2+Pi.z+1.0);
  vec3 p31=worleyPermute(p3+Pi.z-1.0); vec3 p32=worleyPermute(p3+Pi.z);
  vec3 p33=worleyPermute(p3+Pi.z+1.0);
  vec3 ox11=fract(p11*K)-Ko; vec3 oy11=mod(floor(p11*K),7.0)*K-Ko; vec3 oz11=floor(p11*K2)*Kz-Kzo;
  vec3 ox12=fract(p12*K)-Ko; vec3 oy12=mod(floor(p12*K),7.0)*K-Ko; vec3 oz12=floor(p12*K2)*Kz-Kzo;
  vec3 ox13=fract(p13*K)-Ko; vec3 oy13=mod(floor(p13*K),7.0)*K-Ko; vec3 oz13=floor(p13*K2)*Kz-Kzo;
  vec3 ox21=fract(p21*K)-Ko; vec3 oy21=mod(floor(p21*K),7.0)*K-Ko; vec3 oz21=floor(p21*K2)*Kz-Kzo;
  vec3 ox22=fract(p22*K)-Ko; vec3 oy22=mod(floor(p22*K),7.0)*K-Ko; vec3 oz22=floor(p22*K2)*Kz-Kzo;
  vec3 ox23=fract(p23*K)-Ko; vec3 oy23=mod(floor(p23*K),7.0)*K-Ko; vec3 oz23=floor(p23*K2)*Kz-Kzo;
  vec3 ox31=fract(p31*K)-Ko; vec3 oy31=mod(floor(p31*K),7.0)*K-Ko; vec3 oz31=floor(p31*K2)*Kz-Kzo;
  vec3 ox32=fract(p32*K)-Ko; vec3 oy32=mod(floor(p32*K),7.0)*K-Ko; vec3 oz32=floor(p32*K2)*Kz-Kzo;
  vec3 ox33=fract(p33*K)-Ko; vec3 oy33=mod(floor(p33*K),7.0)*K-Ko; vec3 oz33=floor(p33*K2)*Kz-Kzo;
  #define WDIST(a,b,c) (a*a+b*b+c*c)
  vec3 d11=vec3(WDIST(Pfx+jitter*ox11,Pfy.x+jitter*oy11,Pfz.x+jitter*oz11));
  vec3 d12=vec3(WDIST(Pfx+jitter*ox12,Pfy.x+jitter*oy12,Pfz.y+jitter*oz12));
  vec3 d13=vec3(WDIST(Pfx+jitter*ox13,Pfy.x+jitter*oy13,Pfz.z+jitter*oz13));
  vec3 d21=vec3(WDIST(Pfx+jitter*ox21,Pfy.y+jitter*oy21,Pfz.x+jitter*oz21));
  vec3 d22=vec3(WDIST(Pfx+jitter*ox22,Pfy.y+jitter*oy22,Pfz.y+jitter*oz22));
  vec3 d23=vec3(WDIST(Pfx+jitter*ox23,Pfy.y+jitter*oy23,Pfz.z+jitter*oz23));
  vec3 d31=vec3(WDIST(Pfx+jitter*ox31,Pfy.z+jitter*oy31,Pfz.x+jitter*oz31));
  vec3 d32=vec3(WDIST(Pfx+jitter*ox32,Pfy.y+jitter*oy32,Pfz.y+jitter*oz32));
  vec3 d33=vec3(WDIST(Pfx+jitter*ox33,Pfy.z+jitter*oy33,Pfz.z+jitter*oz33));
  #undef WDIST
  vec3 d1a=min(d11,d12); d12=max(d11,d12);
  d11=min(d1a,d13); d13=max(d1a,d13); d12=min(d12,d13);
  vec3 d2a=min(d21,d22); d22=max(d21,d22);
  d21=min(d2a,d23); d23=max(d2a,d23); d22=min(d22,d23);
  vec3 d3a=min(d31,d32); d32=max(d31,d32);
  d31=min(d3a,d33); d33=max(d3a,d33); d32=min(d32,d33);
  vec3 da=min(d11,d21); d21=max(d11,d21);
  d11=min(da,d31); d31=max(da,d31);
  d11.xy=(d11.x<d11.y)?d11.xy:d11.yx;
  d11.xz=(d11.x<d11.z)?d11.xz:d11.zx;
  d12=min(d12,d21); d12=min(d12,d22); d12=min(d12,d31); d12=min(d12,d32);
  d11.yz=min(d11.yz,d12.xy); d11.y=min(d11.y,d12.z); d11.y=min(d11.y,d11.z);
  return sqrt(d11.xy);
}

// === 参数化循环Worley: 用于炫彩发光蝶等动态效果 ===
// density: 细胞密度(越大越密)
// time: 时间(秒)
// period: 循环周期(秒), 0=不循环
// speed: 变化速度倍率
// 返回 vec2(F1, F2)
// 无缝循环实现: 4相位偏移+双线性混合 (cross-fade) —
//   在周期内取4个等距相位点的worley值, 按循环位置加权混合,
//   保证 t=0 与 t=period 结果完全一致 (无缝循环)
vec2 worleyAnim2D(vec2 uv, float density, float time, float period){
  float jit = 1.0;
  if(period > 0.01){
    float phase = fract(time / period);  // 0~1 循环位置
    // 4个相位点的偏移 (等距分布在周期内)
    float off[4] = float[4](0.0, 0.25, 0.5, 0.75);
    // 每个相位点的UV偏移: 沿圆形轨迹 (连续变化)
    vec2 offs[4];
    for(int i=0;i<4;i++){
      float a = off[i] * 6.2831853;
      offs[i] = vec2(cos(a), sin(a)) * 0.35 + vec2(off[i], off[i]*0.5) * 0.25;
    }
    // 计算4个相位点的worley值
    vec2 w0 = worley2D((uv + offs[0]) * density, jit);
    vec2 w1 = worley2D((uv + offs[1]) * density, jit);
    vec2 w2 = worley2D((uv + offs[2]) * density, jit);
    vec2 w3 = worley2D((uv + offs[3]) * density, jit);
    // 双线性混合: 相邻两个相位点按距离加权
    float fp = phase * 4.0;  // 0~4
    int i0 = int(floor(fp)) % 4;
    int i1 = (i0 + 1) % 4;
    float t = fract(fp);
    vec2 wi0 = (i0==0?w0:(i0==1?w1:(i0==2?w2:w3)));
    vec2 wi1 = (i1==0?w0:(i1==1?w1:(i1==2?w2:w3)));
    // 平滑插值: 用smoothstep避免线性拐点
    float st = t * t * (3.0 - 2.0 * t);
    return mix(wi0, wi1, st);
  }
  // 非循环: 线性偏移
  vec2 offset = vec2(time*0.1, time*0.08);
  return worley2D((uv + offset) * density, jit);
}

// === FBM Worley: 多频段叠加, 产生更丰富纹理 ===
// 返回FBM叠加后的F1值 (范围近似[0,1.5])
float worleyFBM(vec2 uv, float density, int octaves){
  float sum = 0.0;
  float amp = 1.0, freq = 1.0, norm = 0.0;
  float jit = 1.0;
  for(int i=0;i<octaves;i++){
    vec2 w = worley2D(uv * freq * density, jit);
    sum += amp * w.x;
    norm += amp;
    amp *= 0.5;
    freq *= 2.0;
  }
  return sum / norm;
}


// === 预生成循环Worley采样 (独立纹理128x16384, 128帧×128px) ===
// 零实时worley开销, 仅一次纹理采样
// uv: 采样坐标, time: 时间(秒), period: 循环周期(秒)
// 返回 F1 值 (0~1, 已归一化)
float worleyCycleSample(vec2 uv, float time, float period, float speed){
  float phase = fract(time / max(period, 0.001) * speed);
  // 纹理: 128宽 x 16384高 (128帧竖直排列, 每帧128px)
  // y_uv: 0~1 循环 (GPU GL_REPEAT + 线性滤波自动插值帧间)
  vec2 suv = vec2(uv.x, phase);
  return texture(uWorleyCycleTex, suv).r;
}

// === 参数化连续Worley: jitter可控, 连续变化 ===
// density: 细胞密度, jitter: 特征点抖动(0=规则网格, 1=完全随机)
// returns vec2(F1, F2)
vec2 worleyParam(vec2 uv, float density, float jitter){
  return worley2D(uv * density, clamp(jitter, 0.0, 1.0));
}

vec2 fragToImageUv(){
  if(uMaskUvLocal != 0){
    return vec2(gl_FragCoord.x / max(uScreenSize.x, 1.0),
                1.0 - gl_FragCoord.y / max(uScreenSize.y, 1.0));
  }
  float sx = gl_FragCoord.x;
  float sy = uScreenSize.y - gl_FragCoord.y;
  float dx = sx - uAtmosCenter.x, dy = sy - uAtmosCenter.y;
  float lx = uAtmosCosSin.x * dx + uAtmosCosSin.y * dy;
  float ly = -uAtmosCosSin.y * dx + uAtmosCosSin.x * dy;
  return vec2(lx / max(uAtmosDisp.x, 1.0) + 0.5, ly / max(uAtmosDisp.y, 1.0) + 0.5);
}

float atmosCoverage(uint pType){
  if(uAtmosMode == 0) return 1.0;
  vec2 iu = fragToImageUv();
  bool inImg = iu.x >= 0.0 && iu.x <= 1.0 && iu.y >= 0.0 && iu.y <= 1.0;
  float m = inImg ? texture(uAtmosMask, clamp(iu, 0.0, 1.0)).r : 0.0;
  if(uAtmosMode == 1){
    if(pType != 11u) return 1.0;
    return m;
  }
  if(pType!=6u && pType!=7u && pType!=8u && pType!=9u && pType!=11u && pType!=13u) return 1.0;
  return 1.0 - m;
}

// ============================================================================
// hash33: 3D哈希函数 — 将整数坐标映射到 [-1,1]³ 的伪随机梯度向量
// ============================================================================
// 需求来源: Perlin噪声(1985, Ken Perlin)的核心组件 — 每个整数网格角点需要一个
//           确定性的伪随机梯度方向, 用于后续的梯度投影插值
// 数据来源: 输入p=整数坐标(floor后的网格角点位置), 来自perlin3D的调用链
//           (perlin3D ← ue5ShadeMesh的法线贴图height field梯度计算)
// 原理: 3组不同质数(127.1,311.7,74.7 / 269.5,183.3,246.1 / 113.5,271.9,124.6)
//        做点积将3D坐标投影到3个独立轴, sin+fract×大质数构造均匀分布的伪随机值
//        输出[-1,1]³方向向量, 作为该网格点的梯度方向
// 意图: 为Perlin噪声提供确定性随机梯度 — 同一坐标永远返回同一梯度(可复现)
// 合理性: 这是最经典的GPU Perlin噪声哈希方案, 性能好(无分支)且分布均匀
//         质数选择经过Perlin本人验证, 避免了周期性伪影
// ============================================================================
vec3 hash33(vec3 p){
    // 3组质数点积: 将(x,y,z)混合到3个独立标量 — 不同质数确保3个分量统计独立
    p=vec3(dot(p,vec3(127.1,311.7,74.7)),    // X: 第一组质数 → p.x的哈希分量
           dot(p,vec3(269.5,183.3,246.1)),   // Y: 第二组质数 → p.y的哈希分量(与X独立)
           dot(p,vec3(113.5,271.9,124.6)));  // Z: 第三组质数 → p.z的哈希分量(与X,Y独立)
    // sin×43758.5453123: 经典伪随机映射常量; fract取小数部分→[0,1]; ×2-1→[-1,1]
    return -1.0+2.0*fract(sin(p)*43758.5453123); // 输出: [-1,1]³ 范围的伪随机梯度向量
}
// ============================================================================
// perlin3D: 3D Perlin梯度噪声 — C1连续的平滑伪随机函数
// ============================================================================
// 需求来源: 法线贴图(ue5ShadeMesh)需要程序化生成连续的高度场(翅脉/鳞片纹理)
//           要求C1连续(导数连续)→法线扰动无跳变; 不能用dFdx(GPU硬件微分,
//           在三角形边界产生离散跳变→棋盘格纹路!)
// 数据来源: 输入p=3D噪声坐标, 由ue5ShadeMesh构建: vec3(uv×freq, seed)
//           uv来自翅膀/身体mesh顶点的纹理坐标, seed来自每粒子的随机种子
// 原理: Perlin噪声(Improved Noise, 2002版)三步走:
//   1. 量化: i=floor(p)定位到8个整数网格角点, f=fract(p)是小数偏移[0,1)
//   2. 梯度投影: 每个角点用hash33获得伪随机梯度, dot(梯度, f-角点)得到该角点对当前点的贡献
//   3. 平滑插值: u=f²×(3-2f)是三次Hermite曲线, 保证在角点处导数=0(C1连续)
//      先沿X插值4条棱→再沿Y插值2个面→最后沿Z插值1个体
// 意图: 为法线贴图提供空间连续的随机高度值 — 相邻像素采样连续过渡, 无网格纹
// 合理性: Perlin噪声是图形学标准方案(Oscar技术成就奖), C1连续性保证法线导数连续
// ============================================================================
float perlin3D(vec3 p){
    vec3 i=floor(p),f=fract(p);
    vec3 u=f*f*(3.0-2.0*f);
    // 三轴嵌套mix: 8角点梯度投影, 先X→Y→Z逐层插值. dot(hash33(角点),f-角点)=梯度投影
    return mix(
        mix(mix(dot(hash33(i),f),                   dot(hash33(i+vec3(1,0,0)),f-vec3(1,0,0)),u.x),
            mix(dot(hash33(i+vec3(0,1,0)),f-vec3(0,1,0)), dot(hash33(i+vec3(1,1,0)),f-vec3(1,1,0)),u.x),u.y),
        mix(mix(dot(hash33(i+vec3(0,0,1)),f-vec3(0,0,1)), dot(hash33(i+vec3(1,0,1)),f-vec3(1,0,1)),u.x),
            mix(dot(hash33(i+vec3(0,1,1)),f-vec3(0,1,1)), dot(hash33(i+vec3(1,1,1)),f-vec3(1,1,1)),u.x),u.y),
        u.z);
}
// ============================================================================
// fsLightDir: 从UI参数(roll°,pitch°,强度)重建归一化光源方向L
// ============================================================================
// 需求来源: 用户通过UI"光照方向"滑条实时调整光照角度, 验证normal map高光和各向异性效果
// 数据来源: uLightDir(vec3 uniform): x=roll°, y=pitch°, z=强度(0~2). CPU从lightDirRoll_/Pitch_/Str_传入
// 原理: L0=(0.3,0.4,0.8)默认光 → 绕Z旋转(roll)改水平方位 → 绕X旋转(pitch)改俯仰 → 归一化
// 合理性: 双轴旋转覆盖完整球面方向; 与VS中vLight的光照计算保持一致
// ============================================================================
vec3 fsLightDir(){
    // per-type 光照: 从uTypeLight[vType]读取 (替代全局uLightDir)
    vec4 lightParams = uTypeLight[min(vType, 16u)];
    float rr=radians(lightParams.x);            // roll角度→弧度
    float pr=radians(lightParams.y);            // pitch角度→弧度
    vec3 L0=vec3(0.3,0.4,0.8);                // 默认光向: 右上前方(朝相机略偏)
    float cr=cos(rr),sr=sin(rr);
    vec3 Lr=vec3(cr*L0.x-sr*L0.y,             // 绕Z旋转: X'=X cos - Y sin
                 sr*L0.x+cr*L0.y,             // Y'=X sin + Y cos
                 L0.z);
    float cp=cos(pr),sp=sin(pr);
    return normalize(vec3(Lr.x,
                          Lr.y*cp-Lr.z*sp,     // 绕X旋转: Y'=Y cos - Z sin
                          Lr.y*sp+Lr.z*cp));   // Z'=Y sin + Z cos
}

// ============================================================================
// GGX法线分布函数 D(NdotH, α) — Trowbridge-Reitz分布
// ============================================================================
// 需求来源: PBR微表面BRDF(Cook-Torrance 1981/UE5实现)的核心组件 — 计算镜面高光
//           的强度分布. 法线贴图扰动N后, 只有N接近H的像素D值大→产生可见高光斑
// 数据来源: NdotH由ue5ShadeMesh计算: dot(N, normalize(L+V)), N是扰动后的法线;
//           a由ue5ShadeMesh传入: roughness²(GGX标准参数化, 每物种不同)
// 原理: 微表面理论假设表面由无数微小镜面组成, D描述法线指向H方向的微面密度
//        公式: D = a²/π / (NdotH²×(a²-1)+1)², 省略π(由Vis中的0.5系数补偿)
//        当NdotH=1(法线正对H): D=a²(高光峰); NdotH→0(偏离): D→a²(无高光)
// 意图: 法线贴图使N在像素间变化→D在像素间变化→高光只出现在N≈H的像素→可见高光斑!
// 合理性: GGX是当前最先进的NDF(比Blinn-Phong更真实的拖尾高光), UE5/Unity标准
// ============================================================================
float ggxNDF(float NdotH, float a){
    float a2=a*a;                            // a²=roughness⁴: GGX的alpha平方参数
    // 核心分母项: NdotH²×(a²-1)+1 的化简展开
    //   原始: NdotH²×a² - NdotH² + 1 = (NdotH×a2 - NdotH)×NdotH + 1
    float f=(NdotH*a2-NdotH)*NdotH+1.0;      // 分母核心: NdotH越大(法线越对准H)→f越大→D越小(高光集中在峰值)
    return a2/max(f*f, 1e-8);                // D=a²/f²; max(,1e-8)防爆零(当NdotH=0,a=0时)
}

// ============================================================================
// Smith联合遮蔽-阴影函数 Vis(NdotV, NdotL, a²) — UE5 height-correlated版本
// ============================================================================
// 需求来源: PBR BRDF的几何项 — 模拟微表面之间的相互遮挡(掠射角时微面互相挡住)
//           没有此项, 法线贴图在掠射角处会产生过亮的虚假高光环
// 数据来源: NdotV/NdotL由ue5ShadeMesh计算: dot(N,V)/dot(N,L)
//           a2=roughness⁴ 由ue5ShadeMesh传入(注意是a²即roughness⁴, 非roughness²)
// 原理: Smith G函数分别计算光源视角(阴影)和相机视角(遮蔽)的遮挡,
//        UE5优化: 将G/(4×NdotV×NdotL)合并为0.5/(gv+gl), 省去两次除法
// 意图: 保证高光在掠射角(NdotV或NdotL→0)时自然衰减, 符合物理
// 合理性: height-correlated Smith是UE5 4.27+使用的精确版本, 比分离的Smith更真实
// ============================================================================
float smithVis(float NdotV, float NdotL, float a2){
    float gv=NdotL*sqrt(NdotV*NdotV*(1.0-a2)+a2);  // 光源侧遮蔽: NdotL×sqrt(NdotV²×(1-a²)+a²)
    float gl=NdotV*sqrt(NdotL*NdotL*(1.0-a2)+a2);  // 相机侧遮蔽: NdotV×sqrt(NdotL²×(1-a²)+a²)
    return 0.5/max(gv+gl, 1e-8);                     // UE5优化合并: 含1/(4×NdotV×NdotL)系数; max防爆零
}

// ============================================================================
// Schlick各向异性近似 F(V·H, F0) — 用于specular高光的反射率角度依赖
// ============================================================================
// 需求来源: PBR BRDF的各向异性项 — 所有材质在掠射角时反射率趋近100%(像镜子)
//           使高光在掠射角处自然增强, 正面保持低反射率
// 数据来源: VH=dot(V,H)由ue5ShadeMesh计算: 视线与半程向量的夹角余弦
//           F0由ue5ShadeMesh计算: mix(vec3(0.04), baseColor, metallic)
// 原理: Schlick(1994)近似公式 F=F0+(1-F0)(1-VH)^5, 5次幂近似真实各向异性曲线
//        VH=1(正面): F=F0(反射率最低); VH→0(掠射): F→1(全反射)
// 意图: 此F用于specular高光( Cook-Torrance的一部分); 注意与各向异性anisoGlow不同
// 合理性: Schlick近似是图形学最广泛使用的各向异性近似, 误差<1%, UE5/Unity标准
// ============================================================================
vec3 schlickF(float VH, vec3 F0){
    return F0+(1.0-F0)*pow(1.0-VH, 5.0);    // F0: 正面反射率; (1-F0)×(1-VH)^5: 掠射角增量
}

// ============================================================================
// ============================================================================
// ue5ShadeMesh: 完整的逐像素UE5风格PBR着色 (Normal Map + GGX Specular + Aniso)
// ============================================================================
// 需求来源:
//   - 风主要求: normal map必须有可见的高光效果; 各向异性必须有各向异性;
//     光照参数改变必须对效果有影响; normal map绝不能污染纹理颜色
//   - 参考标准: UE5 ShadingModel(Default Lit)的Cook-Torrance PBR BRDF
//
// 数据来源(所有输入):
//   baseColor    — 调用方从纹理采样/程序化着色获得的原始颜色(FS 5478行等)
//   uv           — 翅膀UV(wingUV=vec2(fract(utag), vUV.y))或身体UV(vec2(bodyPos,vUV.y))
//   seed         — 粒子随机种子(particleData[base+13]), 使每只昆虫鳞片纹理不同
//   normalFreq   — 每物种翅脉密度: 蝶类35-40, 蜻蜓55, 蜜蜂50 (调用方5470行设置)
//   normalStrength— 法线扰动幅度: 调用方传入0.8-1.0
//   roughness    — PBR粗糙度: Morpho 0.30(光滑虹彩), Bee 0.50(粗糙), 调用方按物种设置
//   metallic     — 金属度: Morpho/Beetle 0.5(半金属虹彩), 其他 0.0
//   specScale    — 高光强度: 蝶类0.3-0.5, 自定义色0.15
//   vNormalVS/vTangentVS/vBitangentVS — VS输出的视图空间法线/切线/副切线(含flap+camPitch)
//   vRim — VS输出的掠射角因子(含flap+roll/pitch+camPitch旋转)
//   uAniso — CPU传入的各向异性颜色(xyz)+强度(w), 来自UI面板
//   uLightDir — CPU传入的光照方向(roll°/pitch°/强度), 来自UI面板
//   uUseNormalMap — CPU传入的法线贴图开关, 来自UI面板复选框
//
// 输出: 最终颜色 = 漫反射(diffuse) + 镜面反射(specular) + 各向异性(aniso)
//
// 核心原则(不可违反!):
//   1. 法线贴图(normal map)只影响光照计算(N→NdotL/NdotV/NdotH/Aniso)
//      绝不直接修改baseColor! baseColor是纹理/程序化着色的结果, 法线贴图只做光照修饰!
//   2. 法线扰动用Perlin噪声(C1连续)而非dFdx(离散跳变)→ 消除棋盘格纹路
//   3. 各向异性 = 掠射角效应 + 各向异性方向调制 → 模拟鳞片角度依赖散射
// ============================================================================
// rgb2hsv / hsv2rgb — 色相空间转换
// 需求来源: 各向异性需要色相偏移, 必须在HSV空间操作
// 原理: 标准RGB→HSV转换(6段线性模型), HSV→RGB逆变换
// 正确性: 经典算法, 已验证对天蓝(0.529,0.808,0.922)→H≈0.547(197°)✓
vec3 rgb2hsv(vec3 c){
    float cmax = max(c.r, max(c.g, c.b));
    float cmin = min(c.r, min(c.g, c.b));
    float delta = cmax - cmin;
    // 黑色保护: 无色相
    if(cmax < 1e-6) return vec3(0.0, 0.0, 0.0);
    float h = 0.0;
    if(delta > 1e-6){
        if(cmax == c.r){
            h = 60.0 * mod((c.g - c.b) / delta, 6.0);
        } else if(cmax == c.g){
            h = 60.0 * ((c.b - c.r) / delta + 2.0);
        } else {
            h = 60.0 * ((c.r - c.g) / delta + 4.0);
        }
        h = h / 360.0;  // 归一化到[0,1]
    }
    float s = (cmax > 1e-6) ? delta / cmax : 0.0;
    return vec3(h, s, cmax);
}
vec3 hsv2rgb(vec3 hsv){
    float h = hsv.x * 360.0;
    float s = hsv.y, v = hsv.z;
    float c = v * s;
    float x = c * (1.0 - abs(mod(h / 60.0, 2.0) - 1.0));
    float m = v - c;
    vec3 rgb;
    if(h < 60.0)       rgb = vec3(c, x, 0.0);
    else if(h < 120.0) rgb = vec3(x, c, 0.0);
    else if(h < 180.0) rgb = vec3(0.0, c, x);
    else if(h < 240.0) rgb = vec3(0.0, x, c);
    else if(h < 300.0) rgb = vec3(x, 0.0, c);
    else               rgb = vec3(c, 0.0, x);
    return rgb + m;
}
// ============================================================================
vec3 ue5ShadeMesh(vec3 baseColor, vec2 uv, float seed,
                  float normalFreq, float normalStrength,
                  float roughness, float metallic, float specScale){

    // === 开关: UI关闭法线贴图时, 强制normalStrength=0 ===
    // per-type: 从uTypeNormalWind[vType]读取
    vec4 normalWind = uTypeNormalWind[min(vType, 16u)];
    float useNormalMap = normalWind.x;   // 0 or 1
    float normalStrengthUI = normalWind.y;
    if(useNormalMap < 0.5) normalStrength = 0.0;
    else normalStrength = normalStrengthUI;  // 用UI滑块的值覆盖调用方传入的值

    // === 光照参数 ===
    vec4 lightParams = uTypeLight[min(vType, 16u)];
    vec3 L = fsLightDir();                             // 归一化光源方向(视图空间), 由fsLightDir()从per-type角度重建
    float lStr = clamp(lightParams.z, 0.0, 2.0);        // per-type 光照强度
    // === 全局环境光: 图片平均色 ===
    // 需求来源(消息#5536): 把全图整体平均颜色作为全局环境光
    // 数据来源: uEnvAmbient(vec3 uniform), CPU端在上传背景纹理时计算图片平均RGB
    // 原理: 环境光不再是无色灰色, 而是带有图片主色调的有色环境光
    //       昆虫颜色=baseColor×(环境光色 + 方向光照), 环境光色影响阴影区域的色调
    float ambientStrength = mix(0.08, 0.30, clamp(lStr, 0.0, 1.0)); // 环境光强度: lStr=0→8%, lStr≥1→30%
    // 环境光强度: uEnvAmbient(0~1) × ambientStrength(0.08~0.30) × uEnvAmbientCoef(用户控制)
    // 系数>1部分无视全图亮度(纯白基底): coef=2+全黑图 → 环境光整体≥1
    float ambCoef = max(lightParams.w, 0.0);
    vec3 ambientColor = uEnvAmbient * (ambientStrength + min(ambCoef, 1.0))
                      + vec3(max(ambCoef - 1.0, 0.0));

    // === 视线方向 V ===
    // 需求来源: BRDF计算需要视线方向 — 用于NdotV(掠射角), NdotH(高光), VdotH(各向异性)
    // 数据来源: 视图空间约定 — 相机在原点看-Z, mesh面向相机 → V恒为(0,0,1)
    // 合理性: 因为mesh顶点已经在VS中经过camPitch旋转投影到视图空间, FS中V=(0,0,1)正确
    vec3 V = vec3(0.0, 0.0, 1.0);

    // ========================================================================
    // ========================================================================
    // === 法线: 直接使用mesh顶点的几何法线 ===
    // ========================================================================
    // 需求来源: 风主要求 — 法线贴图有自己的法线! 3D旋转位移都是平滑的!
    //   新坐标系: 翅膀面片法线=(0,1,0)(背部朝天), 经flap(绕Z轴)/roll(绕Z轴)/camPitch(绕X轴)旋转
    //   得到vNormalVS — 这就是几何法线, 平滑无噪声!
    //
    // 数据来源: vNormalVS(VS输出的视图空间法线, 已含flap+roll/pitch+camPitch旋转)
    //           vTangentVS(=mesh X轴=翅长方向, 经旋转)
    //           vBitangentVS(=mesh Y轴=翅法线方向, 经旋转)
    // ========================================================================
    vec3 N = normalize(vNormalVS);          // 几何法线: mesh法线(0,1,0)经旋转, 平滑
    vec3 geoN = N;                           // 几何法线(用于各向异性, 完全平滑无噪声)
    vec3 T = normalize(vTangentVS);          // 切线T: 翅长方向(mesh X轴经旋转)
    vec3 B = normalize(vBitangentVS);        // 副切线B: 翅法线方向(mesh Y轴经旋转)

    // === 程序化法线贴图: Perlin噪声生成微观凹凸细节(只用于高光!) ===
    // 需求来源: 风主要求 — 程序化法线贴图当然要根据噪声生成凹凸细节感!
    //   但这只是凹凸细节, 各向异性不用法线贴图(避免棋盘纹)!
    // 原理: 用Perlin噪声height field梯度扰动法线 → 微观凹凸 → 影响specular高光分布
    // 关键: 扰动后的N_spec只用于specular GGX计算; 各向异性用geoN(平滑)
    vec3 N_spec = N;  // 默认=几何法线
    if(useNormalMap != 0 && normalStrength > 0.001){
        // 预生成Perlin法线贴图查找: 替代3次perlin3D调用
        // 纹理256x256, 在UV空间tiling(normalFreq个周期/UV单位, 纹理每轴8个周期)
        // seed偏移在V方向(REPEAT wrap), 每个粒子seed不同→不同凹凸模式
        float tileScale = normalFreq / 8.0;
        vec2 perlinUV = uv * tileScale + vec2(seed * 0.7, seed * 0.3);
        vec3 normalSample = texture(uPerlinNormalTex, perlinUV).rgb;
        float dhdx = normalSample.g * 4.0 - 2.0;  // 解码梯度dx (CPU端/4编码)
        float dhdy = normalSample.b * 4.0 - 2.0;  // 解码梯度dy
        N_spec = normalize(geoN + (T * dhdx + B * dhdy) * normalStrength * 0.8);
    }
    // ========================================================================
    // === BRDF向量计算 ===
    // ========================================================================
    // 高光用N_spec(法线贴图扰动后的法线, 有微观凹凸细节)
    // 漫反射和各向异性用N(几何法线, 平滑无噪声 → 无棋盘纹)
    vec3 H = normalize(L + V);              // 半程向量: L和V的角平分线

    // 有符号NdotV: 判断当前看到正面(背部)还是反面(腹部)
    // dot(N,V)>0=正面, <0=反面
    float facingDot = dot(N, V);
    float facingMul = facingDot >= 0.0 ? 1.0 : 0.35;  // 正面全亮, 反面35%暗

    // 漫反射: wrap-around双面光照, 正反面亮度不同
    float NdotL = max(abs(dot(N, L)) * 0.5 + 0.5 * max(dot(N, L), 0.0), 0.0);

    // 高光NdotV: 双面可见
    float NdotV = max(abs(dot(N, V)), 0.001);

    // 高光: 用N_spec(法线贴图扰动后的法线, 有凹凸细节 → 高光斑随细节分布)
    float NdotH = max(dot(N_spec, H), 0.0);

    float VdotH = max(dot(V, H), 0.001);

    // ========================================================================
    // === GGX镜面高光 Specular — 用N_spec(法线贴图扰动后的法线) ===
    // ========================================================================
    // 需求来源: 风主要求法线贴图产生凹凸细节感 — Perlin噪声扰动法线→微观凹凸→高光分布随细节变化
    //           高光产生效果的光照角度范围太窄, 至少50%角度内应有效果, 弱-强-弱线性过渡
    // 数据来源: NdotH(用N_spec计算, 有凹凸细节), N_spec(法线贴图扰动后)
    //           roughness/metallic/specScale(调用方按物种传入)
    //
    // 双叶高光(Dual-lobe)方案 — 业界标准(UE5/Unity高品质角色着色常用):
    //   1. 窄叶(Narrow lobe): 用原始roughness的GGX, 提供锐利高光峰(细节感)
    //   2. 宽叶(Wide lobe): 用高roughness(0.75)的GGX, 提供宽角度柔和高光(可见性范围)
    //   两者都用N_spec计算 → 法线贴图凹凸细节在宽角度范围内都可见
    //   宽叶确保光源旋转50%+角度时法线贴图高光效果持续可见, 弱-强-弱过渡
    vec3 F0 = mix(vec3(0.04), baseColor, metallic);

    // --- 窄叶: 原始roughness GGX (锐利细节) ---
    float a = roughness * roughness;
    float a2 = a * a;

    float specNdotL = max(abs(dot(N_spec, L)) * 0.5 + 0.5 * max(dot(N_spec, L), 0.0), 0.0);
    float specNdotV = max(abs(dot(N_spec, V)), 0.001);

    float D = ggxNDF(NdotH, a);
    float Vis = smithVis(specNdotV, specNdotL, a2);
    vec3 F = schlickF(VdotH, F0);

    vec3 specular = D * Vis * F * specNdotL * specScale * 3.0;

    // --- 宽叶: 高roughness GGX (宽角度柔和高光, 拓宽可见角度范围至50%+) ---
    // roughness=0.75 → GGX分布在NdotH=0.5处仍有峰值的~23%, 确保光源旋转时
    // 法线贴图凹凸产生的高光在宽范围内持续可见
    float roughWide = 0.75;
    float aWide = roughWide * roughWide;
    float a2Wide = aWide * aWide;
    float D_wide = ggxNDF(NdotH, aWide);
    float Vis_wide = smithVis(specNdotV, specNdotL, a2Wide);
    // 宽叶强度: 约为窄叶的1/3, 不喧宾夺主但确保持续可见
    specular += D_wide * Vis_wide * F * specNdotL * specScale * 1.0;

    // ========================================================================
    // === 漫反射 Diffuse (能量守恒 Lambertian) ===
    // ========================================================================
    // 需求来源: PBR要求能量守恒 — 反射(specular)和漫反射(diffuse)的能量之和不超过入射光
    //           kd=(1-F)(1-metallic): 反射带走的能量不再用于漫反射
    // 数据来源: F(上方Schlick计算)/metallic(调用方传入)/baseColor(纹理颜色, 不受法线贴图影响!)
    //           ambient(光照强度推导)/NdotL(法线贴图扰动的法线)/lStr(用户光照强度)
    // 原理: Lambert漫反射 × 能量守恒修正
    //   - (1-F): 各向异性反射带走的光能量(高反射角→少漫反射)
    //   - (1-metallic): 金属没有漫反射(所有光要么反射要么吸收)
    // 意图: baseColor×光照 = 受normal map影响的漫反射(通过NdotL), 但baseColor本身不被修改!
    // 合理性: UE5 Default Lit的diffuse项标准实现
    vec3 kd = (1.0 - F) * (1.0 - metallic);
    // 漫反射: 有色环境光 + 方向光照
    // 关键1: 环境光(ambientColor)是弥散光, 不受kd(微表面能量守恒)影响!
    // 关键2: 环境光是无方向漫反射, 对正反面有同样影响 → 不受facingMul影响!
    //        只有方向光照(NdotL*lStr)受facingMul影响(正反面接收的方向光不同)
    vec3 diffuse = baseColor * (ambientColor + facingMul * kd * NdotL * lStr * 0.70);
    // ========================================================================
    // === 各向异性 Aniso Scattering — 与方向光照关联 ===
    // ========================================================================
    // 需求来源: 风主要求各向异性必须根据方向光照计算! 变色范围收窄!
    //
    // 原理: 蝴蝶翅膀鳞片的structural color(结构色)是光学散射现象:
    //   - 光线以掠射角入射半透明薄膜时产生干涉散射
    //   - 散射强度同时取决于: 光源角度(NdotL)和观察角度(NdotV)
    //   - 只在掠射角(光源和视线都接近与表面平行)时才显著
    //
    // 数据来源:
    //   geoN — 几何法线(平滑), L — 方向光照(来自uLightDir), V — 视线(0,0,1)
    //   uAniso — CPU传入的用户颜色(xyz)+强度(w)
    //   T/B — 切线/副切线, 用于各向异性方向调制
    // ========================================================================

    // ========================================================================
    // === 各向异性 Aniso Scattering — 掠射角色相偏移 ===
    // ========================================================================
    // 需求来源: 风主要求 —
    //   各向异性应该只改变色相! 不是叠加颜色!
    //   各向异性完全平坦看不出法线贴图影响(用平滑geoN, 不用N_spec)
    //
    // 原理: 蝴蝶翅膀鳞片的结构色(structural color)是光学干涉散射:
    //   不同角度入射/反射的光路径长度不同 → 干涉颜色随角度变化(色相偏移)
    //   这不是"在原色上加一层颜色", 而是"原色在掠射角时色相发生偏移"!
    //
    // 数据来源:
    //   geoN — 几何法线(平滑), L — 方向光照(来自uLightDir), V — 视线(0,0,1)
    //   uAniso — CPU传入的用户颜色(xyz: 色相偏移目标色)+强度(w)
    //   baseColor — 纹理/程序化的原始颜色
    // ========================================================================

    // === 各向异性色相偏移 ===
    // 需求来源: 风主要求 — 各向异性只改变色相, 且改变的色相必须与设置的颜色(uAniso.xyz)关联
    //
    // 根因修复: 之前用rgb2hsv(diffuse)提取色相, 但diffuse=baseColor*kd*(ambient+NdotL*lStr)*facingMul,
    //   在掠射角处kd→0(各向异性反射带走能量)→diffuse→黑色→rgb2hsv(黑色)返回H=0(红色)!
    //   这导致掠射角处色相瞬间变为红色, 与设置颜色毫无关联!
    // 修复: 用baseColor(原始纹理颜色, 未受光照修正)提取HSV色相, 绝不用diffuse!
    //
    // 原理: 蝴蝶翅膀鳞片的结构色(structural color)是光学干涉散射:
    //   不同角度入射/反射的光路径长度不同 → 干涉颜色随角度变化(色相偏移)
    //   这不是"在原色上叠加颜色", 而是"原色在掠射角时色相发生偏移"!

    // 掠射角因子: geoN(平滑几何法线)与V(视线)的夹角
    // 需求: 光照旋转时, 至少50%角度内应有效果, 按照 弱-强-弱 线性过渡
    // 
    // 核心分析:
    //   各向异性效果取决于两个角度的配合:
    //   1. 视线角 (geoN·V): 观察者与表面的夹角
    //   2. 光源角 (geoN·L): 光源与表面的夹角 — 用户旋转UI光照角度时此值变化
    //
    //   旧代码 anisoFactor=pow(1-|signedNdotV|,2) 完全不依赖L → 旋转光照角度时各向异性不变!
    //   旧代码 lightMod=1-|geoNdotL|*0.3 范围仅[0.7,1.0] → 几乎看不出光照角度影响
    //
    // 新方案: 以 geoNdotL (光源-法线夹角) 为主驱动变量做 弱-强-弱 窗
    //   geoNdotL=1 (光正对表面)→弱, geoNdotL=0 (光从侧面来)→强, geoNdotL=-1 (背光)→弱
    //   抛物线: 1-geoNdotL² → 在 geoNdotL=0 时=1(最强), 在 ±1 时=0(最弱)
    //   这覆盖了从光源正对到背光的完整180°范围的50%+ (geoNdotL∈[-0.7,0.7]区间因子>0.5)
    float signedNdotV = dot(geoN, V);
    float geoNdotL = dot(geoN, L);
    // 主因子: 光源角度的弱-强-弱窗 (以侧光最强)
    float anisoFactor = 1.0 - geoNdotL * geoNdotL;
    // 观察角度调制: 掠射角观察时散射增强 (但不为0时也有效果, 用线性而非平方)
    float viewMod = 0.4 + 0.6 * (1.0 - abs(signedNdotV));  // 正对=0.4, 掠射=1.0
    anisoFactor *= viewMod;

    // 色相偏移: 只在per-type anisoStrength>0时生效
    // 关键: 用baseColor(原始颜色)提取HSV, 不用diffuse(光照后颜色)!
    vec4 anisoParam = uTypeAniso[min(vType, 16u)];
    vec3 finalDiffuse = diffuse;
    if(anisoParam.w > 0.001 && anisoFactor > 0.001){
        // 基于baseColor提取色相 — baseColor不受光照/能量守恒影响, HSV稳定
        vec3 baseHSV = rgb2hsv(baseColor);
        vec3 anisoHSV = rgb2hsv(anisoParam.xyz);
        // 色相环形最短路径插值: 找到baseColor色相→anisoParam色相的最短旋转方向
        float hueDiff = anisoHSV.x - baseHSV.x;
        if(hueDiff > 0.5) hueDiff -= 1.0;
        if(hueDiff < -0.5) hueDiff += 1.0;
        // blend: 0(正面)→1(掠射角), 平滑过渡
        float blend = anisoFactor * clamp(anisoParam.w, 0.0, 1.0);
        // 偏移后的色相: 从baseColor色相→anisoParam色相
        float shiftedHue = fract(baseHSV.x + hueDiff * blend + 1.0);
        // 用baseColor的S和V(原始饱和度和明度)重建偏移后的颜色
        // — baseColor未受光照影响, S和V稳定, 不会像diffuse那样在掠射角变黑
        vec3 shiftedColor = hsv2rgb(vec3(shiftedHue, baseHSV.y, baseHSV.z));
        // 各向异性结构色是掠射角散射的"额外光":
        //   正面(blend=0): 用原diffuse
        //   掠射角(blend=1): 用shiftedColor(色相偏移后的原始色)
        //   混合方式: linear interpolation — 掠射角处diffuse已经很暗(kd→0),
        //             shiftedColor接管显示, 模拟结构色在掠射角发光!
        finalDiffuse = mix(diffuse, shiftedColor, blend);
    }
    // debug modes
    if(uDebugMode == 1) return diffuse;
    if(uDebugMode == 2) return clamp(specular, 0.0, 1.0);
    if(uDebugMode == 3) return N_spec * 0.5 + 0.5;
    if(uDebugMode == 4) return finalDiffuse;

    return finalDiffuse + specular;
}
vec3 blackbodyApprox(float t){
 t=clamp(t,0.0,1.0);
 vec3 c=mix(vec3(0.05,0.0,0.0),vec3(0.85,0.08,0.0),smoothstep(0.0,0.28,t));
 c=mix(c,vec3(1.0,0.35,0.02),smoothstep(0.18,0.48,t));
 c=mix(c,vec3(1.0,0.82,0.25),smoothstep(0.40,0.72,t));
 return mix(c,vec3(1.0,0.97,0.88),smoothstep(0.65,1.0,t));
}
float sdSegment(vec3 p, vec3 a, vec3 b){
 vec3 pa=p-a, ba=b-a;
 float h=clamp(dot(pa,ba)/max(dot(ba,ba),1e-6),0.0,1.0);
 return length(pa-ba*h);
}
// 3D 动态闪电 — 控制点连续扰动 (禁止固定折线棍)
vec3 lightningPtWarp(vec3 pt, float along, float tAnim, float seedN, float jag, int sv){
 float crawl=sin(tAnim*18.0-along*12.0+seedN*6.283);
 float crawl2=cos(tAnim*22.0+along*9.0-seedN*4.0);
 float wx=perlin3D(vec3(along*5.0,tAnim*1.05,seedN*4.0))*2.0-1.0;
 float wy=perlin3D(vec3(along*4.0+1.3,tAnim*1.25,seedN*2.0))*2.0-1.0;
 float wz=perlin3D(vec3(along*6.0+2.7,tAnim*1.45,seedN*3.0))*2.0-1.0;
 float amp=jag*(0.40+0.60*along);
 vec3 off=vec3(wx*amp+crawl*jag*0.14, wy*amp*0.40+crawl2*jag*0.08, wz*amp*0.90+crawl*jag*0.22);
 if(sv==2) off=vec3(off.x*1.35, off.y*0.55, off.z*1.05);
 else if(sv==9) off=vec3(off.x*0.95, off.y*0.65, off.z*1.25);
 else if(sv==4) off=vec3(off.x*1.1, off.y*1.2, off.z*1.4);
 return pt+off;
}
vec3 lightningSampleWarp(vec3 p, float tAnim, float seedN, float jag){
 return p+vec3(
  perlin3D(p*vec3(2.6,3.1,2.4)+vec3(tAnim*0.55,seedN,0.0)),
  perlin3D(p*vec3(2.3,2.7,3.2)+vec3(0.0,tAnim*0.65,seedN)),
  perlin3D(p*vec3(3.1,2.2,2.6)+vec3(seedN,tAnim*0.45,0.0))
 )*jag*0.048-jag*0.024;
}

// 盒壁软衰减 — 密度必须在包围盒边缘归零, 消灭面片剪影
// 云雾生消: 寿命比例前25%淡入、后25%淡出 (线性; 禁止二次Hermite把有效过渡压成一瞬)
// age=已过寿命比例(0→1), lifeR=剩余寿命比例(1→0)
float volCloudLifeFade(float age, float lifeR){
 float tin=clamp(age/0.25, 0.0, 1.0);
 float tout=clamp(lifeR/0.25, 0.0, 1.0);
 return tin*tout;
}
float volSoftBound(vec3 p){
 float b=max(abs(p.x),max(abs(p.y),abs(p.z)));
 return smoothstep(0.92, 0.28, b);
}
// 云雾: 盒只防 raymarch 漏边; 外形严禁吃盒 (否则方块洋葱)
// 注意: 必须 edge0<edge1; 降序 smoothstep 在部分驱动上恒为0 → 整团消失
float volSoftBoundCloud(vec3 p){
 float b=max(abs(p.x),max(abs(p.y),abs(p.z)));
 return 1.0 - smoothstep(0.96, 1.05, b);
}
float volSoftEllipsoid(vec3 p, vec3 scale){
 float r=length(p*scale);
 return 1.0 - smoothstep(0.12, 0.82, r);
}
// 球形包络: fallK 越大越收成小团、边越硬
// v58b: volCloudCore内已改用warped r直接计算exp(-r²fallK), 此函数无调用者, 保留注释存档
// float volSoftEllipsoidCloud(vec3 p, vec3 scale, float fallK){
//  float r2=dot(p*scale, p*scale);
//  return exp(-r2*fallK);
// }
float volFbm3(vec3 p){
 float n=perlin3D(p)*0.5+0.5;
 n=0.50*n + 0.28*(perlin3D(p*2.07+3.1)*0.5+0.5)
         + 0.14*(perlin3D(p*4.2+7.7)*0.5+0.5)
         + 0.08*(perlin3D(p*8.1+13.0)*0.5+0.5);
 return n;
}
vec3 volNoiseP(vec3 p, float seed, vec3 adv, float tSlow){
 float s=fract(seed*0.00137);
 return p*1.4 + vec3(s*17.1, s*31.7, s*9.3) + adv + vec3(0.0, tSlow, 0.0);
}
float volFbm2(vec3 p){
 float n=perlin3D(p)*0.5+0.5;
 return 0.55*n + 0.30*(perlin3D(p*2.03+3.1)*0.5+0.5) + 0.15*(perlin3D(p*4.1+7.7)*0.5+0.5);
}
// 云雾核心: 球形收光必须在 |p|<~0.75 内结束 — 禁止吃到单位盒竖直面
// rKill 只用升序 smoothstep; 盒衰减只防漏边不参与外形
float volCloudCore(vec3 p, vec3 scl, float densAmt, float soft, float eRate, float seed,
                   float edgeWiden, float wispy, int style, out float nOut){
 // 性能 early-out: raymarch 进入盒面时 boxR≈1.0, 前几步 dens 必然为 0
 // boxKill 在 boxR>0.88 时 = 0; rKill 在 r>rHi 时 = 0
 // 这些区域跳过全部 perlin3D (6次/fragment×无效步数), 只做 1 次距离判断
 float boxR0=length(p);
 if(boxR0 > 0.88){ nOut=0.0; return 0.0; }
 float softN=clamp(soft/1.5, 0.0, 1.0);
 float softEff=clamp(softN+(edgeWiden-1.0)*0.08, 0.0, 1.0);
 // 用近球形度量, 避免 scl 把某一轴拉到盒壁
 float r=length(p*scl);
 // v58b洋葱纹根治: style5烟雾scl等轴 → r纯径向 → raymarch定步长采样陡峭径向
 // exp(-r²fallK)时产生同心环带混叠(=洋葱层次感); 云雾靠扁scl各向异性+更低fallK掩盖
 // 修法: 位置低频perlin扰动半径 r'=r*(1+0.38*wn(p)) — 沿任何射线wn都在变化,
 // r'非单调 → 径向环带彻底破碎; wn频率≈整粒尺度(凹坑不是麻点), seed隔离粒子
 // (方向基warp不可用: 过中心射线dir恒定→中心区仍纯径向)
  if(style==5){
   // v59洋葱纹根治: 旧低频warp(频率1.15)在单粒内近似常数 → r'仍近单调径向 → 同心环带残留(所有烟雾洋葱感明显)。
   // 提高频率至中频(3.2)+高频(6.5)双八度叠加: r'沿任意射线快速非单调变化, 彻底破碎径向环带。
   // perlin均值≈0 → 平均倍率≈1.0, 不改变整体覆盖/密度(仅局部破碎), 避免引入稀疏/闪烁。
   // 频率3.2/6.5匹配raymarch步长(~直径2单位/STEPS≈0.14步)的混叠尺度, 有效打散环带。
   float wn  = perlin3D(p*scl*3.2 + vec3(seed*0.013, seed*0.007, seed*0.017));
   float wn2 = perlin3D(p*scl*6.5 + vec3(seed*0.029, seed*0.023, seed*0.041));
   r *= 1.0 + wn*0.24 + wn2*0.14;
   if(r > 0.84){ nOut=0.0; return 0.0; }
  } else if(r > 0.78){ nOut=0.0; return 0.0; }  // rKill 二级 early-out (非style5路径不变)
  // 最软也要 fallK≥3.2 / rHi≤0.78, 否则填满盒子 → 左右竖切边
  float fallK=mix(9.0, 3.4, softEff);
  if(style==1) fallK=mix(8.2, 3.8, softEff);
  if(style==0) fallK=mix(8.5, 3.6, softEff);
   if(style==4) fallK=mix(10.5, 6.0, softEff);   // 棉花白云: 适度 fallK → 边缘清晰但体积充实
   if(style==5) fallK=mix(9.5, 5.5, softEff);   // v58b烟雾: 降fallK壳层更厚更柔, 配合warp压制残余环带
  float rLo=mix(0.26, 0.42, softEff);
  float rHi=mix(0.58, 0.76, softEff);
  if(style==1){ rLo=mix(0.22, 0.38, softEff); rHi=mix(0.52, 0.72, softEff); }
   if(style==4){ rLo=mix(0.30, 0.38, softEff); rHi=mix(0.60, 0.74, softEff); } // 棉花: 宽体积+锐过渡(比style1略窄)
    if(style==5){ rLo=mix(0.26, 0.36, softEff); rHi=mix(0.58, 0.74, softEff); } // v59: 高频warp把边缘样本外推→放宽rHi补偿, 保持覆盖稳定不引入稀疏闪烁
  float rKill=1.0-smoothstep(rLo, rHi, r);
  rKill=pow(rKill, (style==4)?1.15:1.0);  // 棉花: 轻微锐化外缘
 // 额外保险: 靠近盒壁强制灭 dens
 float boxKill=1.0-smoothstep(0.72, 0.88, boxR0);
 // v58b: 直接用(warped)r计算 — 与volSoftEllipsoidCloud(p,scl,fallK)=exp(-r²fallK)数学等价
 // style5的r已含噪声warp → env等值面非球面, 同心壳破碎
 float env=exp(-r*r*fallK)*rKill*boxKill;
 float t=(eRate<=1e-5)?0.0:(uTime*eRate);
 float freq=(style==0)?2.00:((style==1)?1.50:((style==2)?1.55:((style==4)?1.25:1.35)));
 vec3 q=p*scl*freq + vec3(seed*0.011, seed*0.006, seed*0.015);
 vec3 q2=p*scl*(freq*2.10) + vec3(seed*0.019, 0.0, seed*0.010);
 vec3 q3=p*scl*(freq*3.40) + vec3(seed*0.027, seed*0.013, 0.0);
 if(t>0.0){
  float rise=(style==0)?1.20:((style==1)?0.50:0.85);
  float tScale=(style==4)?1.6:1.0;  // 棉花白云: 更大时间偏移系数
  q+=vec3(t*0.40*tScale, -t*rise*tScale, t*0.30*tScale);
  q2+=vec3(-t*0.28*tScale, -t*rise*0.65*tScale, t*0.50*tScale);
  q3+=vec3(t*0.20*tScale, -t*rise*0.40*tScale, -t*0.28*tScale);
  float tw=t*((style==0)?0.50:0.26);
  if(style==4) tw=t*0.55;  // 棉花: 增强空间域调制
  vec3 w=vec3(perlin3D(q*0.40+vec3(tw,0.0,0.0)),
             perlin3D(q*0.40+vec3(0.0,tw+19.0,0.0)),
             perlin3D(q*0.40+vec3(0.0,0.0,tw+37.0)));
  float wAmp=(style==4)?0.90:0.55;  // 棉花: 更大涡流偏移幅度
  q+=w*(0.20+wAmp*clamp(eRate,0.0,1.5));
 }
 float n=perlin3D(q)*0.5+0.5;
 float n2=perlin3D(q2)*0.5+0.5;
 float n3=perlin3D(q3)*0.5+0.5;
 nOut=clamp(n*0.50+n2*0.35+n3*0.15, 0.0, 1.0);
 // 絮状镂空 — 谷底接近 0, 禁止填成实心椭圆
 float body=mix(0.02, 1.20, n)*mix(0.05, 1.0, n2)*mix(0.30, 1.0, n3);
 if(style==0){
  // 水蒸气: 细丝可见 (勿动 style1 白云)
  float strand=smoothstep(0.22, 0.68, n)*smoothstep(0.20, 0.64, n2);
  body=mix(body*0.22, body, strand);
  body*=mix(0.70, 1.0, 1.0-wispy*0.35);
 } else if(style==1){
  // 水汽云: 柔和半透明水汽感 (低对比 fluff, 边缘柔, 与棉花白云 style4 形成对比)
  float fluff=n*0.45+n2*0.38+n3*0.17;
  body=mix(0.02, 1.20, smoothstep(0.30, 0.70, fluff))*mix(0.30, 1.0, n2);
  } else if(style==4){
   // 棉花白云: 大团块聚合 — 用大尺度perlin做"雕刻"而非"镂空"
   // 关键: body大部分区域保持可见, 但在perlin低值区域显著压暗→创造密度谷
   vec3 cp1 = q*0.40 + vec3(0.0);
   vec3 cp2 = q*0.50 + vec3(5.1, -3.3, 1.4);
   // 大尺度perlin: 决定哪里有团块(高值)哪里有谷(低值)
   float g1 = perlin3D(cp1)*0.5+0.5;
   float g2 = perlin3D(cp2)*0.5+0.5;
   // carving: 低值区压暗但不归零 → 保持可见但有密度变化
   float carve1 = smoothstep(0.15, 0.65, g1);  // g1<0.15→carve=0(暗谷), g1>0.65→carve=1
   float carve2 = smoothstep(0.20, 0.70, g2);
   // OR逻辑: 只要一个perlin高就保留 → 保持大面积可见
   float cloudCarve = max(carve1, carve2*0.8);
   // 额外乘法: 两层都中等时加亮 (创造峰)
   float lumpBoost = carve1 * carve2;
   // 基础fluff
   float fluff = n*0.35 + n2*0.35 + n3*0.30;
   float baseFluff = mix(0.15, 0.90, smoothstep(0.25, 0.75, fluff));
   body = baseFluff * cloudCarve + lumpBoost * 0.30;
   body = clamp(body, 0.0, 1.35);
   } else if(style==2){
    // 雾气: 薄纱仍可见
    body=mix(0.14, 1.00, n)*mix(0.28, 1.0, n2)*mix(0.50, 1.0, n3);
   } else if(style==5){
    // v58烟雾: 大尺度噪声雕块(参照棉花白云style4) — 团块聚合无洋葱壳
    // 与style4区别: 无lumpBoost尖峰, 雕谷更深(smoothstep 0.12起), 保持烟的连续丝缕
    vec3 cp1 = q*0.45 + vec3(0.0);
    vec3 cp2 = q*0.55 + vec3(5.1, -3.3, 1.4);
    float g1 = perlin3D(cp1)*0.5+0.5;
    float g2 = perlin3D(cp2)*0.5+0.5;
    float carve1 = smoothstep(0.12, 0.60, g1);
    float carve2 = smoothstep(0.16, 0.64, g2);
    float cloudCarve = max(carve1, carve2*0.85);
    float fluff = n*0.40 + n2*0.35 + n3*0.25;
    float baseFluff = mix(0.20, 1.00, smoothstep(0.22, 0.72, fluff));
    body = baseFluff * cloudCarve;
    body = clamp(body, 0.0, 1.30);
   } else {
   // 毒气等
   float carve=smoothstep(0.20, 0.68, n2);
   body=mix(0.16, 1.20, n)*mix(0.30, 1.0, carve)*mix(0.50, 1.0, n3);
  }
  body*=mix(1.0, mix(0.45, 1.0, n2), clamp(wispy,0.0,1.0)*0.55);
  body=clamp(body, 0.0, 1.30);
  // 移除 max(densAmt, 0.25) 下限 — 否则体积参数(densMul)无法将密度降到0
  // 其他style的densMul均>1.0, 移除下限不影响它们
  return env*body*densAmt;
 }
// 雪花SDF辅助 (10种风格共用)
float snowFold60(float ang){
 float a=mod(ang,6.2831853); if(a<0.0)a+=6.2831853;
 a=mod(a,1.0471976);
 if(a>0.5235988)a=1.0471976-a;
 return a;
}
float snowHexR(float ang){
 float a=snowFold60(ang);
 return 0.8660254/max(0.2,cos(a));
}
float snowSoft(float d, float hw){ return clamp(1.0-d/max(0.001,hw),0.0,1.0); }
// 线段软距离 — 多重分支用
float snowSeg(vec2 p, vec2 a, vec2 b, float hw){
 vec2 pa=p-a, ba=b-a;
 float h=clamp(dot(pa,ba)/max(dot(ba,ba),1e-6),0.0,1.0);
 return snowSoft(length(pa-ba*h), hw);
}
// 六臂多重分枝 (L1侧枝+L2细叉+末端开叉) — fold60对称域内只需画一侧
float snowDendriteArms(float r, float a6, float armW){
 float ax=r*cos(a6), ay=r*sin(a6);
 vec2 p=vec2(ax,ay);
 float d=snowSoft(ay,armW)*clamp(1.0-ax/0.90,0.0,1.0)*smoothstep(0.0,0.04,ax);
 // L1: 沿主臂多站 ±60° 侧枝 (fold后画+侧即可)
 for(int k=0;k<5;k++){
  float along=0.16+float(k)*0.13;
  float sLen=0.11+float(k)*0.012;
  float hw1=armW*(0.72-float(k)*0.04);
  vec2 o=vec2(along,0.0);
  vec2 tip=o+vec2(0.50,0.866)*sLen;
  d=max(d, snowSeg(p,o,tip,hw1));
  // L2: 侧枝中段再分小叉
  vec2 mid=mix(o,tip,0.55);
  float s2=sLen*0.42;
  d=max(d, snowSeg(p, mid, mid+vec2(0.87,0.50)*s2, hw1*0.65));
  d=max(d, snowSeg(p, mid, mid+vec2(0.00,1.00)*s2*0.85, hw1*0.55));
 }
 // 末端开叉
 vec2 tip0=vec2(0.78,0.0);
 d=max(d, snowSeg(p, tip0, tip0+vec2(0.45,0.78)*0.14, armW*0.55));
 d=max(d, clamp(1.0-r/0.10,0.0,1.0)); // 实心芯, 禁止圆环框
 return d;
}
// 火焰黑体: 深红→橙→黄, 严禁冲白
vec3 fireBody(float t){
 t=clamp(t,0.0,1.0);
 vec3 c=mix(vec3(0.12,0.01,0.0), vec3(0.95,0.18,0.02), smoothstep(0.0,0.35,t));
 c=mix(c, vec3(1.0,0.45,0.04), smoothstep(0.28,0.62,t));
 return mix(c, vec3(1.0,0.78,0.18), smoothstep(0.55,0.92,t));
}
// 非随机模型: 自定义色主导 (参考树叶); 随机模型保留程序化色
vec3 applyUserColor(vec3 baseCol){
 if(vAtlasColor != 0) return baseCol;
 if(vType==11u || vType==12u) return max(vColor.rgb, vec3(0.02));
 if(vType==10u){
  vec3 t=max(vColor.rgb, vec3(0.02));
  float tm=max(max(t.r,t.g),t.b);
  return mix(baseCol, baseCol*(0.55+0.45*t/max(tm,1e-3)), 0.22);
 }
 float lum = max(dot(baseCol, vec3(0.299, 0.587, 0.114)), 0.12);
 return mix(baseCol, max(vColor.rgb, vec3(0.0)) * (0.40 + 0.90 * lum), 0.90);
}

// 体积密度 — 纯程序化, 无贴图; 外观完全由物理状态 + 柏林噪声驱动
float volDensity(vec3 p, uint type, float splash, out vec3 emitCol, out float absorb){
 emitCol=vec3(0.0); absorb=1.0;
 float dens=0.0;
 float age=clamp(vAge,0.0,1.0);
 float lifeT=clamp(1.0-vLifeRatio,0.0,1.0);
 // 寿命生消: 新生即可见(≥0.4), 中段满开, 临终淡出 — 禁止 lifeT=0 整团灭灯
 // 寿命门: 末端消隐; 烟/火用 age 做 FS 生消 (出生即可见)
 float death=smoothstep(0.0,0.22,vLifeRatio);
 float lifeGate=death;
 if(type==11u||type==12u){
  // 生消改乘最终 alpha (见 volumetricRaymarchAll); dens 不乘, 避免 raymarch 早饱和只剩~1s观感
  lifeGate=1.0;
 } else if(type==10u){
  // 火焰 billboard 主路径自管 25%/25%; mesh 备用也用同规则
  float tin=clamp(age/0.25,0.0,1.0);
  float tout=clamp(vLifeRatio/0.25,0.0,1.0);
  lifeGate=tin*tout;
 }
 vec3 adv=-vVel*(0.0015+0.001*age);
 float tSlow=uTime*0.15;

 if(type==7u && splash<0.5){
  // 雨丝: 速度对齐的极细软胶囊 (非冰柱面片)
  float va=uTypeVfx[7].x;
  float spd=max(length(vVel.xy),40.0);
  // 软胶囊要有 ≥3px 屏宽, 同时保持细长感 (非冰柱)
  float thin=38.0+22.0*va+clamp(spd*0.05,0.0,22.0);
  float r=length(p.xz);
  float body=exp(-r*r*thin);
  float along=smoothstep(1.1,0.3,abs(p.y));
  float tip=exp(-r*r*(thin*1.6))*exp(-pow(abs(abs(p.y)-0.7)*2.8,2.0));
  dens=(body*along*1.6+tip*0.9)*lifeGate;
  dens*=0.88+0.12*volFbm2(volNoiseP(p*vec3(7.0,1.6,7.0),vSeed,adv,tSlow*0.25));
  emitCol=applyUserColor(vec3(0.85,0.88,0.93))*3.0;
  absorb=dens*0.18;
 } else if((type==7u && splash<1.5) || type==14u){
  // 水花: 皇冠溅射 — 雨落地用雨 VFX; 独立水花用 type14
  float va=(type==7u)?clamp(uTypeVfx[7].z,0.0,1.5):uTypeVfx[14].x;
  float vb=(type==7u)?mix(0.65,1.1,clamp(uTypeVfx[7].y,0.0,1.5)/1.5):uTypeVfx[14].y;
  float vc=(type==7u)?0.55:uTypeVfx[14].z;
  float t=max(lifeT,0.05);
  float imp=max(clamp(vImpactStr,0.0,2.0), 0.95);
  float scale=1.0;
  float rainAmp=(type==7u)?clamp(0.55+0.7*uTypeVfx[7].z,0.0,1.6):1.0;
  vec2 bias=vImpact*(0.10+0.14*imp)*scale;
  vec2 pq=vec2(p.x, p.z)-bias*t;
  float rad=length(pq);
  float h=p.y;
  float ang=atan(pq.y, pq.x);
  // 贴地薄垫 (撞击坑)
  float pad=exp(-rad*rad*(5.5/max(scale,0.2)))*exp(-abs(h)*14.0)*0.55*(1.0-t*0.7);
  // 升起的冠环 (Milk crown)
  float crownR=(0.10+t*(0.38+0.28*vc)*imp)*scale;
  float crownH=(0.08+(0.42+0.28*va)*imp*(1.0-t*0.85))*scale;
  float crown=exp(-pow((rad-crownR)*(16.0+10.0*vb)/max(scale,0.2), 2.0));
  crown*=exp(-pow((h-crownH)*7.5, 2.0));
  crown*=smoothstep(-0.05, 0.04, h);
  // 径向溅射柱 (spokes)
  float spokes=0.0;
  int nSp=12;
  for(int s=0;s<12;s++){
   if(s>=nSp)break;
   float a0=float(s)*6.2831853/float(nSp)+vSeed*0.013;
   float dAng=abs(atan(sin(ang-a0), cos(ang-a0)));
   float spokeR=(0.12+t*(0.55+0.25*vb)*imp)*scale*(0.75+0.25*fract(float(s)*0.17+vSeed*0.001));
   float spokeH=(0.10+0.55*imp*(1.0-t)*fract(float(s)*0.29+0.11))*scale;
   float wall=exp(-dAng*dAng*(70.0+40.0*vb))*exp(-pow((rad-spokeR)*9.0,2.0));
   wall*=exp(-pow((h-spokeH)*5.5,2.0))*smoothstep(-0.02,0.06,h);
   spokes+=wall;
  }
  // 尖端飞沫珠
  float beads=0.0;
  int nBead=14;
  for(int s=0;s<14;s++){
   if(s>=nBead)break;
   float a0=float(s)*0.4488+vSeed*0.019;
   vec2 dir=normalize(vec2(cos(a0),sin(a0))+bias*0.35);
   float dropR=(0.18+t*(0.62+0.28*vb)*imp)*scale*(0.55+0.45*fract(float(s)*0.23+vSeed*0.001));
   float hz=(0.12+0.55*imp*(1.0-t)*fract(float(s)*0.31+0.07))*scale;
   float beadR=0.045*scale*(0.7+0.5*fract(float(s)*0.41));
   float bd=exp(-length(vec3(pq-dir*dropR, h-hz))/max(beadR,0.02));
   beads+=pow(bd, 1.6);
  }
  float shape=(pad*0.9 + crown*(1.6+0.8*va) + spokes*(1.3+1.1*vb) + beads*(1.1+0.9*vb))*lifeGate;
  // 仅轻软边, 禁止大椭圆抹成水滴团
  shape*=mix(0.55, 1.0, volSoftBound(p));
  dens=clamp(shape, 0.0, 4.0)*0.42*rainAmp;
  float ndv=clamp(1.0-abs(p.z)*1.05,0.0,1.0);
  float aniso=pow(ndv, 4.0);
  emitCol=applyUserColor(vec3(0.03,0.08,0.14)*(0.45+0.55*aniso));
  absorb=dens*0.36;
 } else if(type==15u || (type==7u && splash>=1.5)){
  // 水波: 雨落地相位与独立水波(type15)同 dens / 同 VFX — 形状禁止另改
  float va=uTypeVfx[15].x, vb=uTypeVfx[15].y, vc=uTypeVfx[15].z;
  float rad=length(p.xy);
  float te=max(lifeT,0.08);
  float imp=max(clamp(vImpactStr,0.0,2.0),0.8);
  float rainScale=1.0;
  float rainAmp=(type==7u)?clamp(uTypeVfx[7].z,0.0,1.5):1.0;
  float aAcc=0.0;
  float crest=0.0;
  int rings=2+int(clamp(va*2.0,0.0,2.0));
  for(int k=0;k<3;k++){
   if(k>=rings)break;
   float ringR=(0.05+te*(0.58+0.32*vc+float(k)*0.13)*imp)*rainScale;
   float atten=exp(-float(k)*0.5)*exp(-te*0.4)*lifeGate;
   float softW=(1.85+1.25*vb)/max(rainScale,0.2);
   float dR=rad-ringR;
   float w=exp(-pow(dR*softW, 2.0));
   float rippleN=0.5+0.5*perlin3D(vec3(p.xy*3.2+float(k)*1.7, vSeed*0.01+te*1.8));
   w*=mix(0.85, 1.1, rippleN);
   aAcc+=w*atten;
   // 脊线更尖: softW*2.8 → 高光带宽远小于水体环 (形状参数勿改, 只靠 STEPS/网格提分辨率)
   crest+=exp(-pow(dR*(softW*2.8), 2.0))*atten*(0.7+0.3*rippleN);
  }
  float hollow=smoothstep(0.012*rainScale, (0.09+0.05*te)*rainScale, rad);
  float zSoft=exp(-abs(p.z)*4.5);
  float shape=aAcc*zSoft*hollow*2.4;
  shape*=volSoftBound(p)*volSoftEllipsoid(p,vec3(0.9,0.9,1.55));
  float n=volFbm2(volNoiseP(vec3(p.xy*2.0,p.z*1.6),vSeed,vec3(0.0),tSlow*0.1));
  shape*=0.72+0.28*n;
  dens=shape*0.48*rainAmp;
  float aniso=pow(clamp(1.0-abs(p.z)*1.2,0.0,1.0), 3.5);
  // 仅暗体密度; 白高光只在最终折射 pass (crest 只影响吸收厚薄)
  emitCol=applyUserColor(vec3(0.03,0.08,0.13)*(0.45+0.55*aniso));
  absorb=dens*(0.28+0.10*clamp(crest,0.0,1.0));
 } else if(type==9u){
  // ========== 闪电种类 — 3D 动态体积电弧 (禁止固定折线棍) ==========
  // 0云地直闪 1分叉云地 2云间横闪 3珠闪 4面闪
  // 5紫电 6青电 7球闪 8多回击 9蛛网闪
  int sv=clamp(vTexIdx-92, 0, 9);
  float lenCtrl=clamp(uTypeVfx[9].x,0.0,1.5);
  float jagCtrl=clamp(uTypeVfx[9].y,0.0,1.5);
  float forkCtrl=clamp(uTypeVfx[9].z,0.0,1.5);
  float seedN=fract(vSeed*0.013);
  float epoch=floor(uTime*(5.5+float(sv)*1.2)+seedN*17.0);
  float tAnim=uTime*(9.0+float(sv)*2.5)+seedN*40.0+lifeT*4.0;
  float lifePulse=smoothstep(0.0,0.015,vLifeRatio)*smoothstep(0.0,0.18,1.0-vLifeRatio*0.25);
  float flash=mix(0.72,1.0,vBlink)*lifePulse;
  float jag=(0.12+0.58*jagCtrl)*mix(0.75,1.35,float(sv%3)*0.45);
  float thick=(0.022+0.034*lenCtrl)*mix(0.88,1.28,float((sv/3)%3)*0.4);
  if(sv==3) thick*=0.68;
  if(sv==4) thick*=1.85;
  if(sv==7) thick*=1.55;
  int forks=0;
  if(sv==1||sv==9) forks=2+int(clamp(forkCtrl*3.0,0.0,4.0));
  else if(sv==0) forks=int(clamp(forkCtrl*1.5,0.0,2.0));
  else if(sv==5||sv==6) forks=1+int(clamp(forkCtrl*2.0,0.0,3.0));
  else if(sv==8) forks=3+int(clamp(forkCtrl*2.0,0.0,3.0));
  vec3 colCore=max(vColor.rgb, vec3(0.05));
  vec3 colGlow=(length(uLtGlow)>0.01)?uLtGlow:vec3(0.55,0.78,1.0);
  if(sv==5){ colCore=mix(colCore,vec3(0.95,0.85,1.0),0.35); colGlow=mix(colGlow,vec3(0.72,0.40,1.0),0.5); }
  else if(sv==6){ colCore=mix(colCore,vec3(0.85,1.0,0.98),0.35); colGlow=mix(colGlow,vec3(0.25,0.95,0.85),0.5); }
  else if(sv==4){ colCore=mix(colCore,vec3(1.0,0.97,0.90),0.25); }
  else if(sv==7){ colCore=mix(colCore,vec3(1.0,0.95,0.75),0.25); }
  dens=0.0; emitCol=vec3(0.0); absorb=0.0;
  vec3 pAnim=lightningSampleWarp(p, tAnim, seedN, jag);
  if(sv==7){
   // 球闪: 漂移核心 + 旋转螺旋弧 (3D)
   vec3 cCenter=vec3(sin(tAnim*1.7)*0.10, cos(tAnim*2.1)*0.08, sin(tAnim*1.4)*0.09);
   float dBall=length(pAnim-cCenter)-0.20;
   float coreB=exp(-max(dBall,0.0)*max(dBall,0.0)/(thick*thick*1.1));
   float glowB=exp(-max(dBall+0.14,0.0)/(thick*3.8))*0.58;
   float arcCore=0.0;
   for(int k=0;k<5;k++){
    float ang=tAnim*3.8+float(k)*1.256+seedN*2.0;
    float rr=0.26+0.07*sin(tAnim*4.5+float(k)*1.9);
    vec3 prev=cCenter+vec3(cos(ang)*rr, -0.22, sin(ang)*rr);
    prev=lightningPtWarp(prev, 0.0, tAnim, seedN, jag*0.7, sv);
    for(int s=1;s<7;s++){
     float u=float(s)/6.0;
     float a2=ang+u*3.14159*1.35;
     vec3 cur=cCenter+vec3(cos(a2)*rr*(1.0-u*0.25), (u-0.5)*0.55, sin(a2)*rr*(1.0-u*0.25));
     cur=lightningPtWarp(cur, u, tAnim+float(k)*0.4, seedN, jag*0.65, sv);
     float seg=sdSegment(pAnim, prev, cur);
     float pulse=0.55+0.45*sin(tAnim*24.0-u*10.0+float(k));
     arcCore=max(arcCore, exp(-seg*seg/(thick*thick*pulse*0.48)));
     prev=cur;
    }
   }
   dens=(coreB*1.9+glowB+arcCore*1.25)*lifeGate;
   emitCol=(applyUserColor(colCore)*(coreB*10.0+arcCore*6.0)+applyUserColor(colGlow)*glowB*2.4)*flash;
   absorb=dens*0.03;
  } else if(sv==4){
   // 面闪: 3D 湍流弧网 (非固定 Z 薄片)
   float coreS=0.0, glowS=0.0;
   for(int k=0;k<6;k++){
    float ph=tAnim*1.35+float(k)*1.05+seedN*3.0;
    vec3 a=vec3(sin(ph)*0.55, 0.35+0.38*sin(ph*0.65), cos(ph*0.85)*0.42);
    vec3 b=vec3(sin(ph+1.35)*0.72, -0.42+0.12*sin(ph*1.2), cos(ph*0.7+0.8)*0.55);
    a=lightningPtWarp(a, fract(ph*0.2), tAnim, seedN, jag*1.1, sv);
    b=lightningPtWarp(b, fract(ph*0.2+0.5), tAnim+0.6, seedN, jag*1.1, sv);
    float seg=sdSegment(pAnim, a, b);
    float pulse=0.50+0.50*sin(tAnim*19.0+float(k)*2.3);
    coreS=max(coreS, exp(-seg*seg/(thick*thick*pulse*0.62)));
    glowS=max(glowS, exp(-seg/(thick*4.5))*0.50);
   }
   float n=perlin3D(pAnim*3.2+vec3(tAnim*0.4,seedN,0.0))*0.5+0.5;
   dens=(coreS*1.6+glowS*0.55)*(0.42+0.58*n)*lifeGate;
   emitCol=applyUserColor(mix(colGlow,colCore,n))*dens*(5.5+2.0*lenCtrl)*flash;
   absorb=dens*0.02;
  } else {
   const int SEGS=12;
   float coreMax=0.0, glowMax=0.0;
   int strokeCount=(sv==8)?3:1;
   for(int stroke=0;stroke<3;stroke++){
    if(stroke>=strokeCount) break;
    float stOff=float(stroke)*0.41+seedN;
    float stAnim=tAnim+stOff*11.0;
    float stEpoch=epoch+float(stroke)*3.0;
    float stFlash=(sv==8)?smoothstep(0.0,0.12,fract(stAnim*0.65+stOff))*smoothstep(0.55,0.08,fract(stAnim*0.65+stOff)):1.0;
    vec3 pts[13];
    if(sv==2){
     pts[0]=vec3(-0.95, (seedN-0.5)*0.35, sin(stAnim*0.9)*0.12);
     pts[SEGS]=vec3(0.95, (fract(seedN*3.1)-0.5)*0.35, sin(stAnim*1.1+1.0)*0.22);
    } else {
     pts[0]=vec3(sin(stAnim*0.35)*0.06, 0.98, cos(stAnim*0.42)*0.05);
     pts[SEGS]=vec3((fract(seedN*7.1+stEpoch*0.03)-0.5)*jag*0.38, -0.98, (fract(seedN*3.3+stEpoch*0.05)-0.5)*jag*0.28);
    }
    for(int i=1;i<SEGS;i++) pts[i]=mix(pts[0],pts[SEGS],float(i)/float(SEGS));
    for(int iter=0;iter<3;iter++){
     int step=SEGS>>iter; if(step<1)break;
     for(int i=step;i<SEGS;i+=step){
      float h=fract(sin((19.0+float(i)*23.1+seedN*110.0+stEpoch*2.9+float(iter)*9.0)*0.017)*43758.5);
      float h2=fract(sin((7.0+float(i)*41.0+seedN*50.0+stEpoch)*0.023)*24634.1);
      float amp=jag*(0.55/float(iter+1))*(0.25+0.75*float(i)/float(SEGS));
      if(sv==2){ pts[i].y+=(h-0.5)*2.0*amp; pts[i].z+=(h2-0.5)*2.0*amp*0.75; }
      else { pts[i].x+=(h-0.5)*2.0*amp; pts[i].z+=(h2-0.5)*2.0*amp*0.65; }
     }
    }
    for(int i=0;i<=SEGS;i++){
     float along=float(i)/float(SEGS);
     pts[i]=lightningPtWarp(pts[i], along, stAnim, seedN+stOff*0.17, jag, sv);
    }
    if(sv==3){
     // 珠闪: 光珠沿路径奔跑 (3D 球体, 非静态断线)
     float travel=fract(stAnim*0.38+seedN);
     for(int b=0;b<8;b++){
      if(b>=8) break;
      float bt=fract(float(b)*0.125+travel);
      int bi=min(int(bt*float(SEGS)), SEGS-1);
      float segT=fract(bt*float(SEGS));
      vec3 bp=mix(pts[bi], pts[bi+1], segT);
      bp=lightningPtWarp(bp, bt, stAnim+float(b)*0.3, seedN, jag*0.85, sv);
      float bd=length(pAnim-bp);
      float pulse=0.65+0.35*sin(stAnim*28.0-float(b)*1.7);
      coreMax=max(coreMax, exp(-bd*bd/(thick*thick*0.42*pulse))*1.35);
      glowMax=max(glowMax, exp(-bd/(thick*3.5))*0.45);
     }
     for(int i=0;i<SEGS;i++){
      float along=(float(i)+0.5)/float(SEGS);
      float beadVis=smoothstep(0.28,0.72,0.5+0.5*sin(along*18.0-stAnim*6.0+seedN*8.0));
      float seg=sdSegment(pAnim, pts[i], pts[i+1]);
      float pulse=0.45+0.55*sin(stAnim*20.0-along*11.0);
      coreMax=max(coreMax, exp(-seg*seg/(thick*thick*pulse*0.55))*beadVis*0.35);
     }
    } else {
     for(int i=0;i<SEGS;i++){
      float along=(float(i)+0.5)/float(SEGS);
      float pulse=0.48+0.52*sin(stAnim*22.0-along*13.0+seedN*2.0);
      float seg=sdSegment(pAnim, pts[i], pts[i+1]);
      coreMax=max(coreMax, exp(-seg*seg/(thick*thick*pulse*0.52))*stFlash);
      glowMax=max(glowMax, exp(-seg/(thick*4.8))*0.52*stFlash);
     }
    }
    if(sv==8 && stroke==0){
     for(int k=0;k<3;k++){
      if(k>=strokeCount) break;
      float ox=(float(k)-1.0)*(0.10+0.04*sin(stAnim*2.0+float(k)));
      for(int i=0;i<SEGS;i++){
       vec3 a2=pts[i]+vec3(ox, sin(stAnim*3.5+float(i)*0.4)*0.04, ox*0.45);
       vec3 b2=pts[i+1]+vec3(ox, sin(stAnim*3.5+float(i+1)*0.4)*0.04, ox*0.45);
       float seg=sdSegment(pAnim, a2, b2);
       float stF=smoothstep(0.0,0.15,fract(stAnim*0.55+float(k)*0.33));
       coreMax=max(coreMax, exp(-seg*seg/(thick*thick*0.58))*stF*0.85);
      }
     }
    }
    float dFork=1e5;
    for(int f=0;f<6;f++){
     if(f>=forks) break;
     float ff=float(f);
     float h0=fract(sin((41.0+ff*17.0+seedN*70.0+stEpoch)*0.019)*23421.1);
     int bi=clamp(2+int(h0*float(SEGS-4)),1,SEGS-2);
     vec3 fa=pts[bi];
     float side=sign(h0-0.5); if(abs(side)<0.1) side=1.0;
     int fjMax=(sv==9)?5:3;
     for(int j=0;j<5;j++){
      if(j>=fjMax) break;
      float fj=float(j+1);
      float hj=fract(sin((55.0+ff*13.0+fj*29.0+seedN*40.0+stEpoch)*0.021)*19283.7);
      float forkPulse=0.55+0.45*sin(stAnim*16.0+ff*2.5+fj*1.1);
      vec3 fb;
      if(sv==9)
       fb=fa+vec3(side*(0.16+0.38*forkCtrl*forkPulse)*(0.5+0.5*hj), -0.04-0.03*fj+sin(stAnim*5.0+fj)*0.03, (hj-0.5)*jag*0.75);
      else
       fb=fa+vec3(side*(0.14+0.32*forkCtrl*forkPulse)*(0.55+0.45*hj), -0.10-0.08*fj, (hj-0.5)*jag*0.45);
      fb=lightningPtWarp(fb, float(bi)/float(SEGS)+fj*0.07, stAnim+ff, seedN, jag*0.9, sv);
      dFork=min(dFork, sdSegment(pAnim, fa, fb));
      fa=fb;
     }
    }
    if(dFork<1e4){
     glowMax=max(glowMax, exp(-dFork/(thick*4.2))*0.48*stFlash);
     coreMax=max(coreMax, exp(-dFork*dFork/(thick*thick*0.62))*0.75*stFlash);
    }
   }
   dens=(coreMax*1.75+glowMax*0.50)*lifeGate;
   emitCol=(applyUserColor(colCore)*coreMax*11.5 + applyUserColor(colGlow)*glowMax*2.5)*flash;
   absorb=dens*0.02;
  }
 } else if(type==10u){
  // ========== 火焰 — 软体积气柱 (禁止角向十字瓣 / 盒面片感) ==========
  // 0篝火 1火炬 2炉火 3野火 4蓝焰 5绿磷 6白热 7余烬 8喷射 9地火丛
  int sv=clamp(vTexIdx-102, 0, 9);
  float fInt=0.55+0.95*uTypeVfx[10].x;
  float fTurb=0.65+1.55*uTypeVfx[10].y;
  float fHeat=0.50+0.80*uTypeVfx[10].z;
  float rise=clamp(max(vVel.y,0.0)/100.0,0.0,1.4);
  float tAnim=uTime*(1.25+0.85*fTurb)+vSeed*0.01;
  float fat=1.0, tall=1.0, coreK=4.5, warp=0.10, tipSoft=0.0, baseSoft=0.0, hollow=0.0, sparse=0.0;
  if(sv==0){ fat=1.55; tall=0.78; coreK=3.2; warp=0.12; }              // 篝火
  else if(sv==1){ fat=0.48; tall=1.70; coreK=11.0; warp=0.05; tipSoft=0.1; } // 火炬
  else if(sv==2){ fat=1.05; tall=0.92; coreK=6.5; warp=0.07; hollow=0.22; tipSoft=0.2; } // 炉
  else if(sv==3){ fat=1.90; tall=1.10; coreK=2.2; warp=0.18; }              // 野火
  else if(sv==4){ fat=0.72; tall=1.30; coreK=7.5; warp=0.08; }              // 蓝
  else if(sv==5){ fat=0.95; tall=1.00; coreK=4.0; warp=0.14; sparse=0.28; } // 绿磷
  else if(sv==6){ fat=0.78; tall=1.10; coreK=7.0; warp=0.05; hollow=0.30; } // 白热
  else if(sv==7){ fat=1.40; tall=0.58; coreK=2.8; warp=0.16; sparse=0.48; baseSoft=0.12; } // 余烬
  else if(sv==8){ fat=0.36; tall=1.95; coreK=18.0; warp=0.03; }             // 喷射
  else { fat=2.15; tall=0.50; coreK=1.9; warp=0.14; tipSoft=0.30; }         // 地火
  warp *= (0.55+0.70*fTurb/2.2);
  vec3 pF=p;
  // 上升平流扭曲 — 连续噪声, 禁止 sin(n*ang) 十字瓣
  vec3 wp=pF*vec3(1.8/fat, 1.2/tall, 1.8/fat)+vec3(0.0,-tAnim*0.70,0.0);
  pF.x += (perlin3D(wp+vec3(0,3,0))-0.0)*warp*1.1;
  pF.z += (perlin3D(wp+vec3(5,0,2))-0.0)*warp*1.1;
  pF.y += (perlin3D(wp+vec3(1,7,3))-0.0)*warp*0.35;
  float yN=clamp((pF.y+1.0)*0.5, 0.0, 1.0);
  float rXZ=length(pF.xz);
  // 半径随高度收束的软椭圆柱
  float rad = mix(0.55*fat, 0.12*fat, pow(yN, 0.75));
  float core = exp(-(rXZ*rXZ)/(max(rad*rad,1e-4)*2.2/max(coreK*0.25,0.5)));
  float body = smoothstep(rad*1.55, rad*0.35, rXZ);
  float env = mix(body, core, 0.55);
  env *= smoothstep(-0.98+baseSoft, -0.20, pF.y);
  env *= smoothstep(1.08-tipSoft, 0.12+tipSoft*0.4, pF.y);
  // 盒边强衰减 — 消灭立方体面片剪影
  float boxSoft = volSoftBound(p);
  env *= pow(clamp(boxSoft,0.0,1.0), 1.35);
  vec3 np=volNoiseP(pF*vec3(2.2,1.5,2.2)+vec3(0.0,-tAnim*0.55,0.0), vSeed, adv*0.7, 0.0);
  float n=volFbm2(np);
  float n2=perlin3D(np*2.1)*0.5+0.5;
  // 气态明暗: 下限保留连通, 禁止挖成碎十字
  float billow=mix(0.40, 1.20, pow(smoothstep(0.10,0.75,n), 1.05))*mix(0.75,1.15,n2);
  if(sparse>0.01) billow*=mix(1.0-sparse*0.7, 1.0, smoothstep(sparse*0.4, sparse+0.2, n2));
  dens=env*billow*lifeGate;
  dens=clamp(dens*(0.90+0.40*fInt),0.0,1.65);
  dens*=(1.0-hollow*smoothstep(0.08,0.38,length(pF*vec3(1.15,0.65,1.15))));
  float temp=clamp((0.20+dens*0.70)*(0.72+0.38*(-pF.y+0.15)+0.18*rise+0.22*core)*fHeat,0.0,0.93);
  vec3 bb=fireBody(temp);
  if(sv==4) bb=mix(vec3(0.05,0.18,0.85),vec3(0.55,0.85,1.0),temp);
  else if(sv==5) bb=mix(vec3(0.04,0.30,0.06),vec3(0.40,0.95,0.30),temp);
  else if(sv==6) bb=mix(vec3(0.9,0.35,0.05),vec3(1.0,0.98,0.90),temp);
  else if(sv==7) bb=mix(vec3(0.55,0.12,0.02),vec3(1.0,0.45,0.08),temp);
  emitCol=applyUserColor(bb)*(1.6+1.2*fInt);
  absorb=dens*0.12; // 低吸收 → 半透气团, 非实心砖/面片
 } else if(type==11u){
  // 蒸汽/云雾: 各模型形态必须可辨 — 蒸汽细丝 ≠ 白云积云 ≠ 雾气薄纱
  int sv=clamp(vTexIdx-112, 0, 9);
  float sDens=clamp(uTypeVfx[11].x,0.0,1.5);
  float sSoft=clamp(uTypeVfx[11].y,0.0,1.5);
  float eCtrl=clamp(uTypeVfx[11].z,0.0,1.5);
  float eRate=(eCtrl<0.01)?0.0:(eCtrl*eCtrl*1.50);
  float densMul=1.0, absMul=0.55;
  float edgeW=1.0, wispy=0.45;
  int style=3;
  vec3 scl=vec3(1.0);
  vec3 albedo=vec3(1.0);
  bool brightCloud=true;
  // 水汽白云(sv4)/棉花白云(sv5)
  if(sv==0){ // 水蒸气01 — 可见但弱于白云
   densMul=1.30; absMul=0.72; scl=vec3(1.12,0.98,1.12);
   edgeW=0.95; wispy=0.60; style=0;
  } else if(sv==1){ // 水蒸气02
   densMul=1.35; absMul=0.74; scl=vec3(1.06,1.00,1.06);
   edgeW=1.05; wispy=0.55; style=0;
  } else if(sv==2){ // 毒气01
   densMul=1.40; absMul=0.75; brightCloud=false; albedo=vec3(0.55,0.85,0.20);
   edgeW=1.10; wispy=0.40; style=3; scl=vec3(1.05,1.00,1.05);
  } else if(sv==3){ // 毒气02
   densMul=1.35; absMul=0.75; brightCloud=false; albedo=vec3(0.55,0.30,0.75);
   edgeW=1.15; wispy=0.35; style=3; scl=vec3(1.02,1.02,1.02);
   } else if(sv==4){ // 水汽白云 — 饱满圆润棉絮
    densMul=1.25; absMul=1.00; scl=vec3(1.05,1.05,1.05);
    edgeW=0.95; wispy=0.60; style=1;
    } else if(sv==5){ // 棉花白云 — 凝实/锐边/立体光照 (style4 专用)
     // densMul 跟随 sSoft(体积滑条): vfxB=0→几乎无云, vfxB=默认(0.85)→正常, vfxB=1.5→浓密
     // 幂曲线 pow(volK,0.4): 低值区快速衰减, 默认值附近保持高密度
     float volK = clamp(sSoft/1.5, 0.0, 1.0);
     densMul = mix(0.02, 1.40, pow(volK, 0.4));
     absMul=1.05; scl=vec3(0.98,1.10,0.98);
     edgeW=0.80; wispy=0.30; style=4;
  } else if(sv==6){ // 乌云01 — 扁平厚重, 水平铺展 (与白云形态对比)
   densMul=1.40; absMul=1.10; brightCloud=false; albedo=vec3(0.28,0.30,0.34);
   edgeW=1.25; wispy=0.30; style=1; scl=vec3(1.35,0.72,1.35);
  } else if(sv==7){ // 乌云02 — 更扁更厚, 垂落感
   densMul=1.45; absMul=1.15; brightCloud=false; albedo=vec3(0.18,0.20,0.24);
   edgeW=1.30; wispy=0.25; style=1; scl=vec3(1.40,0.65,1.40);
  } else if(sv==8){ // 雾气01 — 薄于蒸汽, 弱于白云
   densMul=1.15; absMul=0.52; scl=vec3(1.00,1.12,1.00);
   edgeW=1.15; wispy=0.40; style=2;
  } else { // 雾气02
   densMul=1.10; absMul=0.48; scl=vec3(0.98,1.15,0.98);
   edgeW=1.20; wispy=0.35; style=2;
  }
  float n=0.0;
  // sDens(密度滑条)只影响透明度(absorb), 不碰 densAmt → 禁止滑条改变云团大小
  // densAmt 用固定值, 保证云絮形状/体积不变; sDens 只调 absorb = 更浓/更淡
  dens=volCloudCore(p, scl, densMul, sSoft, eRate, vSeed, edgeW, wispy, style, n)*lifeGate;
  dens=clamp(dens, 0.0, 1.35);
  // 亮云固有色恒定 — 絮状只改 dens/alpha, 禁止边缘把 emit 压黑
   if(brightCloud){
       if(sv==5){
        // 棉花白云: raymarch emitCol 用纯白固有色
        // 自定义颜色(vColor.rgb)已在后处理中作为光照色使用, 这里不重复应用
        emitCol=vec3(1.0);
       } else {
         emitCol=applyUserColor(vec3(1.0));
       }
   }
  else emitCol=applyUserColor(albedo);
   // sDens(密度滑条)只影响最终alpha透明度, 不碰 absorb/raymarch深度
   // absorb固定 → 云团形状/大小完全不变; sDens只控制整体稀薄/浓密
   absorb=dens*absMul;
   } else if(type==12u){
   // === v58 升腾烟系(mesh体积): 完全参照云雾type11 volCloudCore ===
   // 唯一区别: scl改方形bbox(等轴); eRate由「升腾速度」vfxC(0~10)驱动上升平流
   // 3水蒸气(sv0-2) / 3热雾(sv3-5) / 4烟(sv6-9)
   int sv=clamp(vTexIdx-122, 0, 9);
   float sDens=clamp(uTypeVfx[12].x,0.0,1.5);
   float sSoft=clamp(uTypeVfx[12].y,0.0,1.5);
   // 升腾速度(vfxC 0~10)映射云雾eRate: 0=冻结, 2.0(默认)=缓升, 10=急涌
   float eCtrl=clamp(uTypeVfx[12].z,0.0,10.0);
   float eRate=(eCtrl<0.01)?0.0:(eCtrl*eCtrl*0.05);
   float densMul=1.0, absMul=0.55;
   float edgeW=1.0, wispy=0.45;
   int style=0;
   vec3 scl=vec3(1.0);       // 方形bbox: 等轴 (云雾是扁盒scl.y<1)
   vec3 albedo=vec3(1.0);
    bool brightCloud=true;
    if(sv==0){        // 沸腾水汽: 大团翻滚
     densMul=1.30; absMul=0.72; edgeW=0.95; wispy=0.60; style=5;
     scl=vec3(1.10,1.10,1.10);
    } else if(sv==1){ // 温泉水汽: 柔和半透
     densMul=1.35; absMul=0.74; edgeW=1.05; wispy=0.55; style=5;
     scl=vec3(1.06,1.06,1.06);
    } else if(sv==2){ // 蒸汽熨斗: 细束
     densMul=1.10; absMul=0.50; edgeW=1.0; wispy=0.60; style=5;
     scl=vec3(0.72,0.72,0.72);
    } else if(sv==3){ // 桑拿热雾: 白浊浓密
     densMul=1.25; absMul=1.00; edgeW=0.95; wispy=0.60; style=5;
     scl=vec3(1.05,1.05,1.05);
    } else if(sv==4){ // 温泉热雾: 宽展薄层
     densMul=1.25; absMul=1.00; edgeW=0.95; wispy=0.60; style=5;
     scl=vec3(1.35,1.35,1.35);
    } else if(sv==5){ // 火山酸雾: 黄绿浓密
     densMul=1.40; absMul=0.75; brightCloud=false; albedo=vec3(0.55,0.85,0.20);
     edgeW=1.10; wispy=0.40; style=5;
     scl=vec3(1.05,1.05,1.05);
    } else if(sv==6){ // 炊烟袅袅: 细瘦暖灰
     densMul=1.20; absMul=0.50; edgeW=1.0; wispy=0.55; style=5;
     scl=vec3(0.66,0.66,0.66); brightCloud=false; albedo=vec3(0.75,0.73,0.70);
    } else if(sv==7){ // 浓密黑烟: 粗浓炭黑 (乌云style3同构: 高absorb显暗)
     densMul=1.40; absMul=1.10; brightCloud=false; albedo=vec3(0.13,0.12,0.11);
     edgeW=1.10; wispy=0.30; style=5;
     scl=vec3(1.10,1.10,1.10);
    } else if(sv==8){ // 香炉青烟: 细瘦青灰
     densMul=1.15; absMul=0.50; edgeW=1.0; wispy=0.55; style=5;
     scl=vec3(0.60,0.60,0.60); brightCloud=false; albedo=vec3(0.62,0.68,0.64);
    } else {          // 蜡烛余烟: 极细丝缕
     densMul=1.00; absMul=0.42; edgeW=1.0; wispy=0.60; style=5;
     scl=vec3(0.44,0.44,0.44); brightCloud=false; albedo=vec3(0.72,0.71,0.70);
    }
    float n=0.0;
    dens=volCloudCore(p, scl, densMul, sSoft, eRate, vSeed, edgeW, wispy, style, n)*lifeGate;
   dens=clamp(dens, 0.0, 1.35);
   if(brightCloud){
    emitCol=applyUserColor(vec3(1.0));
   } else {
    emitCol=applyUserColor(albedo);
   }
   absorb=dens*absMul;

 } else if(type==6u){
  // 雪花: 10种风格 + 特效三轴强驱动
  // va蓬松=臂粗/填充/不透明  vb闪光=亮斑/发光  vc翻滚=图案自旋+Z厚度
  float va=clamp(uTypeVfx[6].x,0.0,1.5);
  float vb=clamp(uTypeVfx[6].y,0.0,1.5);
  float vc=clamp(uTypeVfx[6].z,0.0,1.5);
  int sv=clamp(vTexIdx-62,0,9);
  float r=length(p.xy);
  float ang=atan(p.y,p.x)+vSeed*0.01 + uTime*(0.15+2.8*vc);
  float a6=snowFold60(ang);
  float hr=snowHexR(ang);
  // 蓬松→更厚; 翻滚→侧视更可见
  float zK=mix(14.0,4.5,clamp(va/1.5,0.0,1.0))*mix(1.0,0.55,clamp(vc/1.5,0.0,1.0));
  float zFlat=exp(-abs(p.z)*zK);
  float armW=0.022+0.055*va; // 臂宽随蓬松明显变粗
  float d=0.0;
  vec3 snowCol=vec3(0.95,0.96,0.98);
  if(sv==0){
   d=snowDendriteArms(r,a6,armW);
   d=max(d,exp(-r*r*(4.0+3.0*va)));
   snowCol=vec3(0.96,0.975,0.99);
  } else if(sv==1){
   // 扇形板: 实心板+内部分枝, 无外轮廓亮边
   float plate=pow(max(0.0,1.0-r/(0.78*hr)),0.5)*(0.50+0.35*va);
   d=max(plate*0.55, snowDendriteArms(r,a6,armW*0.7)*plate);
   d=max(d,exp(-r*r*6.0));
   snowCol=vec3(0.95,0.97,1.0);
  } else if(sv==2){
   vec2 q=p.xy*vec2(2.2,0.95); float pr=length(q); float pang=atan(q.y,q.x);
   float body=pow(max(0.0,1.0-pr/(0.70*snowHexR(pang))),0.65)*(0.7+0.3*va);
   d=max(body,snowSoft(snowFold60(pang)*pr,0.045+0.03*va)*body);
   snowCol=vec3(0.94,0.96,0.99);
  } else if(sv==3){
   d=snowDendriteArms(r,a6,armW+0.02);
   float tip=snowSoft(a6*r,0.12)*clamp(1.0-abs(r-0.72)/0.10,0.0,1.0)*0.65;
   d=max(d,tip);
   snowCol=vec3(0.97,0.98,1.0);
  } else if(sv==4){
   float aw=0.055+0.04*va;
   d=snowDendriteArms(r,a6,aw);
   d=d>0.22?clamp(d*1.35,0.0,1.0):d*0.4;
   snowCol=vec3(1.0);
  } else if(sv==5){
   float fluff=pow(clamp(1.0-r/(0.42+0.22*va),0.0,1.0),1.15);
   float stub=pow(snowSoft(a6*r,0.12+0.08*va)*clamp(1.0-r/0.82,0.0,1.0),1.05);
   d=max(fluff,stub);
   snowCol=vec3(0.98,0.99,1.0);
  } else if(sv==6){
   // 几何晶: 粗分枝星, 禁止描边六边形框
   d=snowDendriteArms(r,a6,0.040+0.025*va);
   d=d>0.20?clamp(d*1.30,0.0,1.0):d*0.35;
   snowCol=vec3(1.0);
  } else if(sv==7){
   // 符文晶: 辉光分枝+芯, 无外框/符环
   d=snowDendriteArms(r,a6,armW);
   float glow=exp(-r*r*5.0)*(0.55+0.3*vb);
   d=max(d,max(clamp(1.0-r/0.14,0.0,1.0),glow));
   snowCol=mix(vec3(0.75,0.92,1.0),vec3(0.55,0.95,1.0),clamp(glow+vb*0.3,0.0,1.0));
  } else if(sv==8){
   for(int i=0;i<6;i++){
    float a0=float(i)*1.0471976;
    float sa=ang-a0-r*2.6; sa=mod(sa+3.14159265,6.2831853)-3.14159265;
    d=max(d,snowSoft(abs(sa)*r,armW+0.02)*clamp(1.0-r/0.88,0.0,1.0));
   }
   d=max(d,snowDendriteArms(r,snowFold60(ang+r*2.6),armW*0.55)*0.55);
   d=max(d,exp(-r*r*6.0));
   float hs=0.5+0.5*sin(ang*3.0+r*4.0);
   snowCol=mix(vec3(0.55,0.75,1.0),vec3(0.85,0.55,1.0),hs);
  } else {
   for(int layer=0;layer<3;layer++){
    float pa=snowFold60(ang+float(layer)*0.15);
    d=max(d,snowDendriteArms(r,pa,0.040-float(layer)*0.008)*(1.0-float(layer)*0.12));
   }
   d=max(d,exp(-r*r*6.5));
   float hue=fract(ang/6.2831853+r*0.2+0.55);
   vec3 prism=0.5+0.5*cos(6.2831853*(hue+vec3(0.0,0.33,0.67)));
   snowCol=mix(vec3(0.95,0.97,1.0),prism,0.35+0.25*vb);
  }
  // 蓬松 → 整体密度/不透明; 闪光 → 亮斑
  float densMul=0.85+1.1*va;
  dens=d*zFlat*(1.0-smoothstep(0.55,0.92,r))*volSoftBound(p)*lifeGate*densMul;
  float n=volFbm2(volNoiseP(p*4.5,vSeed,vec3(0.0),tSlow*(0.1+0.5*vc)));
  float spark=pow(max(n,0.0),mix(8.0,3.5,clamp(vb/1.5,0.0,1.0)))*vb*(0.55+0.9*vb)*zFlat*volSoftBound(p);
  dens=clamp(dens+spark,0.0,1.8);
  emitCol=applyUserColor(snowCol)*(1.4+1.2*vb+0.35*va);
  absorb=dens*(0.22+0.18*va); // 更易积不透明
 } else {
  float softE=volSoftEllipsoid(p,vec3(1.2))*volSoftBound(p);
  float n=volFbm2(volNoiseP(p*3.0,vSeed,vec3(0.0),0.0));
  dens=softE*(0.5+0.5*n)*lifeGate;
  emitCol=applyUserColor(vec3(0.9,0.92,0.95))*1.5;
  absorb=dens*0.45;
 }
 return dens;
}

// 仅取密度 (供法线有限差分)
float densOnly(vec3 p, uint type, float splash){
 vec3 e; float a;
 return volDensity(p, type, splash, e, a);
}

// 密度等值面法线 — 正确折射法线, 禁止用位置向量冒充
vec3 densNormal(vec3 p, uint type, float splash){
 float e=0.035;
 float gx=densOnly(p+vec3(e,0,0),type,splash)-densOnly(p-vec3(e,0,0),type,splash);
 float gy=densOnly(p+vec3(0,e,0),type,splash)-densOnly(p-vec3(0,e,0),type,splash);
 float gz=densOnly(p+vec3(0,0,e),type,splash)-densOnly(p-vec3(0,0,e),type,splash);
 vec3 g=vec3(gx,gy,gz);
 float gl=length(g);
 if(gl<1e-6) return vec3(0.0,0.0,1.0);
 return g/gl;
}

bool rayBox(vec3 ro, vec3 rd, out float t0, out float t1){
 vec3 ird=1.0/rd;
 vec3 t0s=(-1.1-ro)*ird; vec3 t1s=(1.1-ro)*ird;
 vec3 tminv=min(t0s,t1s); vec3 tmaxv=max(t0s,t1s);
 t0=max(max(tminv.x,tminv.y),tminv.z);
 t1=min(min(tmaxv.x,tmaxv.y),tmaxv.z);
 return t1>max(t0,0.0);
}

void volumetricRaymarchAll(inout vec3 rgb, inout float alpha){
 vec3 lp=vLocalPos;
 float maxC=max(abs(lp.x),max(abs(lp.y),abs(lp.z)));
 if(maxC<1e-4){alpha=0.0;return;}
 vec3 pn=lp/(maxC+1e-4);
 // 从当前盒面射入内部 — 禁止写死 rd.z=-1 (翻到背面会射穿盒子导致消失)
 // 配合 main 里 FrontFacing 只画近侧壳体 → 双面可见且非双层叠绘
 vec3 faceN;
 if(abs(pn.x)>=abs(pn.y) && abs(pn.x)>=abs(pn.z)) faceN=vec3(sign(pn.x),0.0,0.0);
 else if(abs(pn.y)>=abs(pn.z)) faceN=vec3(0.0,sign(pn.y),0.0);
 else faceN=vec3(0.0,0.0,sign(pn.z));
 if(dot(faceN,faceN)<1e-6) faceN=vec3(0.0,0.0,1.0);
 vec3 rd=normalize(-faceN + vec3(pn.xy*0.05, 0.0));
 vec3 ro=pn - rd*2.2;
 float tEnter,tExit;
 if(!rayBox(ro, rd, tEnter, tExit)){alpha=0.0;return;}
 tEnter=max(tEnter,0.0);
 float path=max(tExit-tEnter,0.04);
 // 性能 early-out (云雾 type 11/12): 射线与有效云絮球(半径0.92)是否相交
 // 有效云絮在 boxR<0.88 内 (boxKill); 半径0.92保守包含全部有效区
 // 若射线最近点到原点距离>0.92, 整条射线 dens 必为0 → 跳过全部 STEPS×perlin3D
 if(vType==11u||vType==12u){
  // 射线点 p(t)=ro+rd*t; |p|^2 最小处 t*=-dot(ro,rd) (rd 单位向量)
  float tStar=-dot(ro,rd);
  float dMin=1e9;
  if(tStar<=tEnter) dMin=length(ro+rd*tEnter);
  else if(tStar>=tExit) dMin=length(ro+rd*tExit);
  else dMin=length(ro+rd*tStar);
  if(dMin>0.92){alpha=0.0;return;}
 }
 int STEPS=9;
 if(vType==7u && vSplash<0.5) STEPS=7;
 else if(vType==9u) STEPS=20; // 电弧防断线
 else if(vType==10u) STEPS=16;
  else if(vType==11u) STEPS=12;
  else if(vType==12u) STEPS=14; // 升腾烟柱细长, 需更多步防断柱
 else if(vType==15u || (vType==7u && vSplash>=1.5)) STEPS=18;
 else if(vType==14u || (vType==7u && vSplash>=0.5 && vSplash<1.5)) STEPS=14;
 float stepLen=path/float(STEPS);
 vec3 accum=vec3(0.0); float transm=1.0;
 float peakDens=0.0; float softAccum=0.0;
 vec3 Ldir=normalize(vec3(0.3,0.85,0.35));
 float emitGain=2.4;
 if(vType==11u){
  int svG=clamp(vTexIdx-112, 0, 9);
  // 白云再×1.5; 蒸汽×3; 雾气×2
  if(svG==5) emitGain=2.475*1.8;        // 棉花白云: 更亮更凝实
  else if(svG==4) emitGain=2.475*1.2;   // 水汽白云: 柔和
  else if(svG==2||svG==3) emitGain=2.20;
  else if(svG>=8) emitGain=1.35*2.0; // 雾气
  else emitGain=1.45*3.0; // 水蒸气
 }
   if(vType==12u){
    int svG=clamp(vTexIdx-122, 0, 9);
    if(svG<=2) emitGain=2.9;              // 水蒸气(0-2): 明亮通透
    else if(svG<=4) emitGain=2.5;         // 热雾(3-4): 柔白明亮
    else if(svG==5) emitGain=2.0;         // 火山酸雾: 浓重偏暗
    else if(svG==7) emitGain=2.0;         // 浓密黑烟: 低albedo靠高absorb显暗
    else emitGain=1.9;                    // 炊烟/青烟/蜡烛: 中等通透
   }
 if(vType==9u) emitGain=3.2;
 if(vType==10u) emitGain=2.2;
 if(vType==6u) emitGain=3.6+1.4*clamp(uTypeVfx[6].y,0.0,1.5); // 闪光→更亮
 if(vType==7u && vSplash<0.5) emitGain=3.4;
 if(vType==14u || (vType==7u && vSplash>=0.5 && vSplash<1.5)) emitGain=2.1;
 if(vType==15u || (vType==7u && vSplash>=1.5)) emitGain=1.45;
 for(int i=0;i<24;i++){
  if(i>=STEPS)break;
  if(transm<0.02)break;
  // 云雾禁像素抖动 (那就是砂粒噪点); 其它类型保留抗环抖动
  float j=(vType==11u||vType==12u)?0.5
   :fract(sin(dot(gl_FragCoord.xy,vec2(12.9898,78.233))+float(i)*47.13+vSeed*0.017)*43758.5453);
  float t=tEnter+(float(i)+j)*stepLen;
  vec3 pos=ro+rd*t;
  if(max(abs(pos.x),max(abs(pos.y),abs(pos.z)))>1.1) continue;
  float sb=(vType==11u||vType==12u)?volSoftBoundCloud(pos):volSoftBound(pos);
  bool slim=(vType==7u&&vSplash<0.5)||vType==9u||vType==6u;
  if(!slim && sb<0.001) continue;
  vec3 emitCol; float absorb;
  float dens=volDensity(pos, vType, vSplash, emitCol, absorb);
  if(dens<0.0006) continue;
  peakDens=max(peakDens, dens);
  softAccum=max(softAccum, slim?1.0:sb);
  float shadow=1.0;
  if(vType==10u){
   shadow=mix(0.50,1.0,clamp(0.35+pos.y*0.55,0.0,1.0));
  }
  float edgeW=slim?1.0:((vType==11u||vType==12u)?1.0:smoothstep(0.0,0.5,sb));
  float eg=emitGain;
  if(vType==9u) eg=3.4;
  if(vType==10u) eg=2.6;
  accum+=transm*emitCol*dens*stepLen*eg*shadow*edgeW;
  float absMul=(vType==11u||vType==12u)?1.0:1.7;
  transm*=exp(-absorb*stepLen*absMul*edgeW);
 }
 float lifeFade=smoothstep(0.0,0.05,vLifeRatio)*smoothstep(0.0,0.12,1.0-vLifeRatio*0.04);
 // 云雾/烟雾: dens 不乘寿命门; 在最终 alpha 上按寿命 25%/25% 线性淡入淡出
 if(vType==11u||vType==12u) lifeFade=volCloudLifeFade(clamp(vAge,0.0,1.0), clamp(vLifeRatio,0.0,1.0));
 float d0=(vType==7u&&vSplash<0.5)?0.0008:((vType==11u||vType==12u)?0.0010:0.0025);
 float d1=(vType==7u&&vSplash<0.5)?0.018:((vType==11u||vType==12u)?0.018:0.03);
 // 云雾 bodyFade 只看 dens (透明度), 不用盒 softAccum (那会造暗边/方边)
 float bodyFade=(vType==11u||vType==12u||vType==10u||vType==9u)
  ? smoothstep(d0,d1,peakDens)
  : smoothstep(d0,d1,peakDens)*smoothstep(0.01,0.25,softAccum);
 float rgbCap=(vType==11u)?1.65:1.8;
 rgb=min(accum*lifeFade, vec3(rgbCap));
 // 火焰额外色帽: 禁止通道顶到白
 if(vType==10u){
  // 保留黑体色阶, 只防冲白; 禁止强行压成统一橙
  float mx=max(rgb.r,max(rgb.g,rgb.b));
  if(mx>1.35) rgb*=1.35/mx;
  rgb=min(rgb, vec3(1.25,1.05,0.75));
 }
  alpha=clamp((1.0-transm)*vColor.a*lifeFade*bodyFade,0.0,1.0);
 // 水花/水波: 屏幕折射 — 适度像素位移 (过大则光影来源错乱)
 bool isWater=(vType==14u||vType==15u||(vType==7u&&vSplash>=0.5));
 if(isWater){
  float cover=clamp(max(alpha, peakDens*8.0), 0.0, 1.0);
  vec2 lp=vLocalPos.xy;
  float rad=length(lp);
  vec2 dir=rad>1e-4 ? lp/rad : vec2(1.0, 0.0);
  // 高度场跟形状走: 水花用冠环/飞沫, 水波用环脊 (勿用水滴穹顶)
  float h=cover*(1.0-clamp(rad*rad,0.0,1.0));
  if(vType==14u || (vType==7u && vSplash>=0.5 && vSplash<1.5)){
   float crownR=0.18+0.35*vAge;
   h=cover*(exp(-pow((rad-crownR)*10.0,2.0))*0.85 + exp(-rad*rad*3.0)*0.25);
  } else if(vType==15u || (vType==7u && vSplash>=1.5))
   h=cover*(0.5+0.5*sin(rad*12.0 - vAge*5.0))*smoothstep(0.02,0.15,rad);
  vec2 dh=vec2(dFdx(h), dFdy(h));
  float gLen=length(dh);
  // 法线: N=normalize(-∇h, 1); 位移只取 XY, 强度克制
  vec3 N=normalize(vec3(-dh*uScreenSize*0.35, 1.0));
  float pxBend=mix(3.5, 10.0, clamp(cover,0.0,1.0)); // 原 28–64 过大
  vec2 offsetPx=N.xy*pxBend;
  // 极弱形状辅助, 禁止 lp*大常数把远处像素扯过来
  offsetPx+=lp*pxBend*0.12;
  if(vType==15u || (vType==7u && vSplash>=1.5))
   offsetPx+=dir*(pxBend*0.25*sin(rad*12.0 - vAge*5.0))*cover;
  // 场景采样: ImageArea 用图片 UV (原图已在 GPU/像素缓存), 禁止依赖全屏回读
  vec2 baseUV, sampleUV;
  if(uSceneUVMode==1){
   vec2 local=vec2(gl_FragCoord.x-uImgRect.x, gl_FragCoord.y-uImgRect.y);
   vec2 imgSz=max(uImgRect.zw, vec2(1.0));
   baseUV=vec2(local.x/imgSz.x, 1.0-local.y/imgSz.y);
   vec2 dlt=offsetPx/imgSz; dlt.y=-dlt.y;
   sampleUV=clamp(baseUV+dlt, 0.0, 1.0);
   baseUV=clamp(baseUV, 0.0, 1.0);
  } else {
   baseUV=vec2(gl_FragCoord.x/max(uScreenSize.x,1.0), 1.0-gl_FragCoord.y/max(uScreenSize.y,1.0));
   sampleUV=clamp(baseUV+offsetPx/max(uScreenSize,vec2(1.0)), 0.0, 1.0);
  }
  vec3 c0=vec3(0.0), c1=vec3(0.0);
  if(uHasScene!=0){
   c0=texture(uSceneTex, baseUV).rgb;
   c1=texture(uSceneTex, sampleUV).rgb;
  }
  float sceneLum=dot(c1,vec3(0.299,0.587,0.114));
  if(uHasScene==0 || sceneLum<0.02){
   vec2 q=sampleUV*3.0;
   float w=0.5+0.5*sin(q.x*72.0+q.y*10.0)*sin(q.y*56.0);
   c1=vec3(0.22,0.28,0.32)*(0.55+0.90*w);
   c0=vec3(0.18,0.20,0.22);
  }
  // 轻量明暗差, 勿把位移亮度差放大成假光源
  float delta=clamp(abs(dot(c1-c0,vec3(0.299,0.587,0.114)))*1.2, 0.0, 1.0);
  vec3 refr=mix(c1, c1*(0.92+0.12*delta), 0.65);
  refr*=exp(-0.08*cover);
  float aniso=pow(clamp(1.0-abs(N.z),0.0,1.0), 2.4);
  float crest=pow(smoothstep(0.02, 0.12, gLen), 6.0)*aniso;
  if(vType==15u || (vType==7u && vSplash>=1.5))
   crest=max(crest, pow(abs(sin(rad*12.0 - vAge*5.0)), 10.0)*0.35*cover);
  float bodyA=clamp(cover*0.85, 0.0, 0.88);
  float crestA=clamp(crest*0.40, 0.0, 0.32);
  // 水花缩小后 dFdx 爆炸 → 白脊盖死折射; 只压 crest, 不改 dens/尺寸
  if(vType==14u || (vType==7u && vSplash>=0.5 && vSplash<1.5)){
   float pixSpan=max(fwidth(rad), 1e-5);
   float sizeSafe=clamp(0.025/pixSpan, 0.0, 1.0);
   crest*=sizeSafe;
   crestA=clamp(crest*0.22, 0.0, 0.10);
   crestA=min(crestA, bodyA*0.18);
   bodyA=clamp(cover*0.72, 0.0, 0.78);
  }
  // 水波缩小后 dFdx 爆炸 → 白脊盖死折射; 只压 crest, dens 形状不动
  if(vType==15u || (vType==7u && vSplash>=1.5)){
   float pixSpan=max(fwidth(rad), 1e-5);
   float sizeSafe=clamp(0.025/pixSpan, 0.0, 1.0); // 屏上越大越接近1
   crest*=sizeSafe;
   // 梯度仍可能爆: 钳制 N 用的 gLen 已发生, 再硬帽 crestA
   crestA=clamp(crest*0.22, 0.0, 0.10);
   crestA=min(crestA, bodyA*0.18); // 白高光不得超过折射体
   bodyA=clamp(cover*0.72, 0.0, 0.78); // 略透, 显折射
  }
  vec3 premul=refr*bodyA + vec3(0.95,0.97,1.0)*crestA;
  float outA=clamp(bodyA+crestA, 0.0, 0.92);
  rgb=premul/max(outA,1e-4);
  alpha=outA;
 }
 if(vType==11u||vType==12u){
  if(vType==11u){
   int sv=clamp(vTexIdx-112, 0, 9);
       if(sv==5){
         // 棉花白云: 屏幕空间方向光照 + 团块alpha调制
         // 自定义颜色 = 光照颜色: vColor.rgb 作为光色tint
         vec3 lightColor = max(vColor.rgb, vec3(0.15));
         float cloudCover=clamp(alpha, 0.0, 1.0);
           alpha=smoothstep(0.06, 0.50, cloudCover);
          // ── 团块亮度调制: perlin在屏幕空间创造角度方向亮度差异 ──
          // 角度方差高的云被分类为"正常棉花白云", 而非椭球
          vec2 sp = vLocalPos.xy * 3.0;
          float lumpN1 = perlin3D(vec3(sp, vSeed*0.01))*0.5+0.5;
          float lumpN2 = perlin3D(vec3(sp*1.7+3.0, vSeed*0.01+7.0))*0.5+0.5;
          float lumpField = lumpN1*0.60 + lumpN2*0.40;
          // carving: 低perlin区域压暗RGB → 角度方向有明暗变化(团块感)
          float lumpCarve = smoothstep(0.20, 0.65, lumpField);
          float lumpMul = mix(0.30, 1.0, lumpCarve);
          // ── 方向光照 (屏幕空间, roll/pitch完全解耦) ──
          // uLightDir.xy = (roll, pitch) 度数
          //
          // === roll (水平角度): 光源绕图片旋转, 控制亮面方位 ===
          //   0°=左亮, 90°=上亮, 180°=右亮, 270°=下亮, 360°线性过渡
          //   光照方向向量: roll=0°→(-1,0), 90°→(0,1), 180°→(1,0), 270°→(0,-1)
          //
          // === pitch (仰角度): 光照模式, 4个关键角度间线性过渡 ===
          //   0°=正面光: 全亮(均匀照亮, 无方向差异)
          //   90°=侧光: roll控制方向(上方/侧面/下方等)
          //   180°=逆光: 边缘亮(各向异性, 中心暗)
          //   270°=无光: 全暗
          //   原理: 用cos/sin正交分解为4个权重
          //     A=cos(pitch): 正→前亮, 负→逆光
          //     B=sin(pitch): 正→方向光, 负→全暗
           vec4 cloudLightParams = uTypeLight[min(vType, 16u)];
           float rollRad = cloudLightParams.x * 0.0174533;
           float pitchRad = cloudLightParams.y * 0.0174533;
           float lStr = clamp(cloudLightParams.z, 0.0, 2.0);
           // vLocalPos: 云粒子在单位盒[-2,2]内的屏幕空间坐标 (X右Y上)
           // lp2: Y方向适当拉伸使光照效果更明显
           vec2 lp2 = vec2(vLocalPos.x, vLocalPos.y * 2.0);
           // ── roll: 2D方向光照向量 ──
           // roll=0°: lightVec=(-1,0)→光源在左→左亮
           // roll=90°: lightVec=(0,1)→光源在上→上亮
           // roll=180°: lightVec=(1,0)→光源在右→右亮
           // roll=270°: lightVec=(0,-1)→光源在下→下亮
           vec2 lightVec = vec2(-cos(rollRad), sin(rollRad));
           // 方向亮度: 朝光源的像素亮, 背光源的像素暗
           float dirNdl = clamp(dot(lp2, lightVec) * 0.5 + 0.5, 0.0, 1.0);
           // ── pitch: 4状态权重 (cos/sin正交分解) ──
           float pA = cos(pitchRad);
           float pB = sin(pitchRad);
           float frontW = max(0.0, pA);   // 正面光强度: 0°=1(全亮)
           float dirW   = max(0.0, pB);   // 方向光强度: 90°=1(roll控制)
           float rimW   = max(0.0, -pA);  // 逆光边缘强度: 180°=1(边缘亮)
           float darkW  = max(0.0, -pB);  // 全暗强度: 270°=1(全暗)
           // ── 边缘亮度: 离中心越远越亮 (各向异性效应) ──
           float rimFactor = clamp(length(lp2) / 2.8, 0.0, 1.0);
           // ── 综合亮度 [0,1] ──
           // frontW: 全亮 → brightness贡献1.0
           // dirW: 方向光 → brightness贡献dirNdl (0~1, roll控制)
           // rimW: 逆光 → brightness贡献rimFactor (中心暗边缘亮)
           // darkW: 全暗 → 贡献0
           float brightness = frontW * 1.0
                            + dirW * dirNdl
                            + rimW * rimFactor;
           // darkW降低整体亮度: 270°时darkW=1→brightness归零
           brightness *= (1.0 - darkW);
           brightness = clamp(brightness, 0.0, 1.0);
           // ── 亮度→颜色映射 (方向光照) ──
           vec3 shadowCol = lightColor * vec3(0.50, 0.52, 0.58);
           vec3 hiCol = min(lightColor * vec3(1.25, 1.20, 1.12), vec3(1.35));
           float litW = smoothstep(0.10, 0.75, brightness);
           float hiW = pow(smoothstep(0.55, 1.0, brightness), 1.5);
           vec3 dirLit = mix(shadowCol, lightColor, litW);
           dirLit = mix(dirLit, hiCol, hiW * 0.50);
            // ── 环境光: 全图亮度×环境光系数 ──
            // per-type 环境光系数: 从cloudLightParams.w读取 (= uTypeLight[vType].w)
            // 系数>1部分无视全图亮度(纯白基底): coef=2+全黑图 → 环境光整体≥1
            float ambCoefC = max(cloudLightParams.w, 0.0);
            vec3 ambientLit = lightColor * (0.45 + uEnvAmbient * 1.5 * min(ambCoefC, 1.0)
                                            + max(ambCoefC - 1.0, 0.0));
           // ── 最终颜色: 方向光照 × lStr + 环境光 × (1-lStr) ──
           // lStr=0: 纯环境光(均匀照亮, 无方向差异)
           // lStr=1: 方向光照+50%环境光(立体感+底色)
           // lStr=2: 强方向光照(浓烈明暗对比)
           float lMix = clamp(lStr * 0.5, 0.0, 1.0); // lStr 0→0, 1→0.5, 2→1.0
           rgb = mix(ambientLit, dirLit, lMix);
           rgb *= mix(0.65, 1.0, lumpMul); // lumpMul: 团块亮度调制
       } else if(sv==4){
     vec3 albedo=applyUserColor(vec3(1.0));
     float cover=clamp(alpha, 0.0, 1.0);
     alpha=smoothstep(0.10, 0.55, cover);
     rgb=albedo;
   } else if(sv==0 || sv==1 || sv>=8){
    // 水蒸气/雾气: 可见但比白云淡 (alpha/亮度双压)
    vec3 albedo=applyUserColor(vec3(1.0));
    float energy=clamp(dot(accum, vec3(0.333))*lifeFade, 0.0, 2.0);
    float cover=clamp(max(alpha*1.05, energy*0.45), 0.0, 1.0);
    float aGate=(sv>=8)?0.12:0.08;
    alpha=smoothstep(aGate, 0.42, cover)*((sv>=8)?0.55:0.68);
    rgb=albedo;
     } else {
      // 毒气/乌云: 参照白云消除洋葱颜色层次 — rgb 取固有色, alpha 随密度
      // v58修复: 随机模型用 per-variant 色 (乌云深灰/毒气色), 不再强制白色
      vec3 albedo;
      if(vAtlasColor!=0){
       if(sv==2)      albedo=vec3(0.55,0.85,0.20); // 毒气01
       else if(sv==3) albedo=vec3(0.55,0.30,0.75); // 毒气02
       else if(sv==6) albedo=vec3(0.28,0.30,0.34); // 乌云01
       else if(sv==7) albedo=vec3(0.18,0.20,0.24); // 乌云02
       else           albedo=vec3(1.0);
      } else {
       albedo=applyUserColor(vec3(1.0));
      }
      float cover=clamp(alpha, 0.0, 1.0);
      float aBoost=(sv==2||sv==3)?1.45:1.25;
      alpha=clamp(smoothstep(0.08, 0.52, cover)*aBoost, 0.0, 0.92);
      rgb=albedo;
     }
   } else {
    // === v58 烟雾后处理: 完全照抄云雾水蒸气(sv0/1)路径 ===
    // rgb=固有色(亮), alpha=smoothstep(密度门) — 无0.52压暗/cap黑帽
    // 固有色: 随机模型(vAtlasColor)用 per-variant 色(黑烟炭黑/酸雾黄绿),
    //         自定义色走 applyUserColor → vColor (与 volDensity 的 emitCol 同源)
    int sv=clamp(vTexIdx-122, 0, 9);
    vec3 albedo;
    if(vAtlasColor!=0){
     // 随机模型: per-variant 固有色表 (与 volDensity emitCol 同值)
     if(sv==5)       albedo=vec3(0.55,0.85,0.20); // 火山酸雾
     else if(sv==6)  albedo=vec3(0.75,0.73,0.70); // 炊烟袅袅
     else if(sv==7)  albedo=vec3(0.13,0.12,0.11); // 浓密黑烟
     else if(sv==8)  albedo=vec3(0.62,0.68,0.64); // 香炉青烟
     else if(sv==9)  albedo=vec3(0.72,0.71,0.70); // 蜡烛余烟
     else            albedo=vec3(1.0);            // 水蒸气/热雾: 白
    } else {
     albedo=applyUserColor(vec3(1.0));
    }
    if(sv<=2){
     // 水蒸气(sv0-2): 云雾水蒸气同款 — energy+cover双门
     float energy=clamp(dot(accum, vec3(0.333))*lifeFade, 0.0, 2.0);
     float cover=clamp(max(alpha*1.05, energy*0.45), 0.0, 1.0);
     alpha=smoothstep(0.08, 0.42, cover)*0.68;
    } else {
     // 热雾(sv3-5)/烟(sv6-9): 云雾乌云/毒气同款 — 陡门消洋葱纹
     float cover=clamp(alpha, 0.0, 1.0);
     alpha=clamp(smoothstep(0.08, 0.52, cover)*1.25, 0.0, 0.92);
    }
    rgb=albedo;
   }
  }
 // 云雾/烟雾: 密度滑条统一影响alpha透明度(低=稀薄, 高=浓密), 不碰rgb亮度
 // 放在所有变体后处理之后, 确保不被覆盖
 if(vType==11u||vType==12u){
  float sDensFinal=clamp((vType==11u?uTypeVfx[11].x:uTypeVfx[12].x),0.0,1.5);
  alpha*=mix(0.30, 1.0, sDensFinal/1.5);
 }
 if(vType==9u){
  alpha=clamp(max(alpha, length(accum)*0.55*vColor.a*lifeFade*bodyFade),0.0,1.4);
  rgb*=mix(0.55,1.0,clamp(alpha*1.2,0.0,1.0));
 }
 if(vType==10u)
  alpha=clamp(max(alpha, dot(accum,vec3(0.4,0.35,0.1))*0.45*vColor.a*lifeFade*bodyFade),0.0,1.2);
}

void main(){
 if(vLifeRatio<=0.0)discard;
 float atmosW = atmosCoverage(vType);
 if(atmosW < 0.002) discard;
    // v53: 固定0.66秒淡入/淡出 — 风主要求
    // 淡入: 从透明+小→正常, 持续0.66秒
    // 淡出: 从正常→透明+小, 持续0.66秒
    // 数据来源: vLifeRatio(1=出生→0=死亡), vInitLife(秒), ageT=1-vLifeRatio
    // 原理: ageSec = ageT * initLife, 用0.66秒做smoothstep
    float ageT31 = 1.0 - vLifeRatio;
    float ageSec = ageT31 * max(vInitLife, 0.001);
    float remainSec = vLifeRatio * max(vInitLife, 0.001);
    float birthFade = smoothstep(0.0, 0.66, ageSec);       // 0.66秒淡入
    float deathFade = smoothstep(0.0, 0.66, remainSec);     // 最后0.66秒淡出
    float endFade = birthFade * deathFade * vNearFade;
 // 体积: 靠 dens 软边界消盒轮廓
 // 雪/雹/雾烟火: 只画朝向相机的壳体(防双层), 射线已从该面射入 → 翻面仍可见
 if(vType==6u||vType==7u||vType==9u||vType==10u||vType==11u||vType==12u||vType==14u||vType==15u){
  if((vType==6u||vType==11u||vType==12u||vType==10u) && !gl_FrontFacing) discard;
  // fix: volBox side faces (+-X/+-Y) project as thin strips under flat ext due to perspFactor
  // gl_FrontFacing=true for these tris so they bypass discard above -> band artifacts
  // Only allow raymarch on +-Z faces where |vLocalPos.z| is dominant component
  if(vType==11u||vType==12u){
   float ax=abs(vLocalPos.x), ay=abs(vLocalPos.y), az=abs(vLocalPos.z);
   if(az < 0.99 || ax >= az || ay >= az) discard;
  }
  vec3 rgb; float a;
  volumetricRaymarchAll(rgb,a);
  if(vType==14u||(vType==7u&&vSplash>=0.5&&vSplash<1.5)){
   a*=0.85;
   if(!gl_FrontFacing) a*=0.5;
  } else if(vType==15u || (vType==7u && vSplash>=1.5)){
   a *= gl_FrontFacing ? 0.78 : 0.35;
  }
  a *= atmosW;
  // 云雾/烟雾: 预乘 over — 亮云 rgb 已是固有色, *a 得白软边 (禁止边缘灰 rgb 造成黑圈)
  if(vType==11u||vType==12u){
   vec3 col=clamp(rgb, 0.0, 1.0);
   float aOut=clamp(a, 0.0, 1.0);
   if(aOut<0.002)discard;
   fragColor=vec4(col*aOut, aOut);
  } else {
   if(a<0.004)discard;
   // 闪电: 非预乘, 配合 SRC_ALPHA,ONE 只乘一次 a
   if(vType==9u) fragColor=vec4(rgb * atmosW, clamp(a,0.0,1.0));
   else fragColor=vec4(rgb*a, a);
  }
  return;
 }

   // 昆虫: 翅膀采样贴图, 身体程序化着色
   if(vType==16u){
    float utag = vUV.x;
    int isv = clamp(vTexIdx - 148, 0, 9);

    // === 光晕溢出pass: isv>=8 输出halo色 (放大mesh已在VS处理) ===
    if(uHaloPass == 1){
        if(isv >= 8 && utag < 2.25){
            float wingFu = fract(utag);
            // halo色: 跟随昆虫自定义色 (保持饱和度)
            vec3 haloC = (length(vColor.rgb) > 0.01) ? vColor.rgb : vec3(0.5, 0.3, 0.9);
            // 到mesh边缘的衰减: mesh放大1.4x, 新边缘在UV中心距离dc≈1.4处
            // 光晕从中心向四周柔和扩散到mesh外 (smoothstep上界必须≥放大倍数)
            float dc = length(vec2(wingFu - 0.5, vUV.y - 0.5) * 2.0);
            // 宽衰减曲线: 中心亮, 向边缘平滑淡出到mesh外 (覆盖放大后整个范围)
            float haloF = exp(-dc * dc * 0.5) * smoothstep(1.6, 0.05, dc);
            // 时间呼吸
            haloF *= (0.75 + 0.25 * sin(uTime * 2.0 + vSeed * 0.3));
            // 光晕亮度受vGlow控制
            float gs = clamp(vGlow, 0.0, 1.5);
            vec3 rgb = haloC * haloF * (0.55 + gs * 0.45);
            // v3: alpha提高50% (风主: 透明度太低需提升)
            float a = haloF * (0.25 + gs * 0.18) * 1.5;
            if(a < 0.005) discard;
            fragColor = vec4(rgb * a, a); // premultiplied over blend
            return;
        }
        // 非发光昆虫或身体部分: halo pass跳过
        discard;
        return;
    }

     if(utag < 2.25){
      // 甲虫后翅: 透明膜翅, 不采样鞘翅贴图
      bool isBeetleHind = (isv == 5 && utag >= 1.0);
      if(isBeetleHind){
       // 程序化膜翅: 透明+翅脉+翅膀轮廓
       float wingU = fract(utag);
       float wingV = vUV.y;
       // 翅膀轮廓: 椭圆形收窄(翅根窄→中段宽→翅尖窄), 雕刻掉矩形边角
       float peakUx = 0.25;
       float halfWidth;
       if(wingU <= peakUx){
            float t = wingU / peakUx;
            float omt = 1.0 - t;
            halfWidth = sqrt(max(0.0, 1.0 - omt*omt));
       } else {
            float t = (wingU - peakUx) / (1.0 - peakUx);
            halfWidth = sqrt(max(0.0, 1.0 - t*t));
       }
       halfWidth *= 0.40; // 甲虫膜翅较窄
       float mid = 0.5;
        float upperEdge = mid + halfWidth * 0.30;  // 上缘(朝头): 平直
        float lowerEdge = mid - halfWidth * 0.70;  // 下缘(朝尾): 凸出
       float shapeA = 1.0;
       if(wingV > upperEdge || wingV < lowerEdge) shapeA = 0.0;
       else {
            float dEdge = min(wingV - lowerEdge, upperEdge - wingV);
            shapeA = smoothstep(0.0, 0.04, dEdge);
       }
       // 翅脉: 从翅根放射状
       float vein = 0.0;
       for(int k=0;k<10;k++){
            float frac = float(k)/9.0;
            float rootY = mid + (frac-0.5)*0.12;
            float tipY = 0.02 + frac*0.96;
            float bend = sin(float(k)*1.7) * 0.05;
            float veinY = mix(rootY, tipY, wingU) + bend*wingU;
            float d = abs(wingV - veinY);
            float thick = 0.008 * (1.0 - wingU*0.4);
            if(d < thick) vein = max(vein, 1.0 - d/thick);
       }
       // 横脉
       for(int k=0;k<4;k++){
            float crossX = 0.2 + float(k)*0.18;
            float dx = abs(wingU - crossX);
            if(dx < 0.006) vein = max(vein, (1.0 - dx/0.006)*0.5);
       }
       float a = shapeA * (0.35 + 0.10*wingU) * vColor.a * endFade * atmosW;
       vec3 col = vec3(0.80, 0.82, 0.75) * (1.0 - vein*0.5);
        col = ue5ShadeMesh(col, vec2(wingU, wingV), vSeed, 30.0, 1.0, 0.35, 0.0, 0.4);
        if(vAtlasColor == 0) col = mix(col, vColor.rgb*0.8, 0.3);
        a *= (1.0 - vein*0.15);
        if(a < 0.005) discard;
        fragColor = vec4(col*a, a);
       return;
       }
        // === 翅膀: v30 mega-texture (6张PNG原样拼接256x512) ===
        float wingFu = fract(utag);
        bool isHindWing = (utag >= 1.0);
        // isv 0/1/2/3/8 都用mega-texture (闪蝶/炫彩蝶共用粉蝶贴图区域)
        bool useEmbeddedLayout = (isv==0 || isv==1 || isv==2 || isv==3 || isv==8);
        vec2 wingUV = vec2(wingFu, vUV.y);
        vec4 tc = vec4(1.0);
        // 闪蝶(148)/粉蝶(150)/斑蝶(151)/炫彩蝶(156)都从凤蝶(149)的mega-texture采样
        int sampleTexIdx = (vTexIdx==148||vTexIdx==150||vTexIdx==151||vTexIdx==156) ? 149 : vTexIdx;
        if(useEmbeddedLayout) {
            // mega-texture UV rects
            float hpx = 0.5/256.0, hpy = 0.5/512.0;
            vec4 wr;
            // isv 0(闪蝶)和8(炫彩蝶)使用粉蝶(isv==2)的贴图区域
            int uvSv = (isv==0 || isv==8) ? 2 : isv;
            if(uvSv==1) { // swallow
                if(isHindWing) wr = vec4(0.0+hpx, 0.0+hpy, 117.0/256.0-hpx, 170.0/512.0-hpy);
                else           wr = vec4(117.0/256.0+hpx, 0.0+hpy, 241.0/256.0-hpx, 120.0/512.0-hpy);
            } else if(uvSv==2) { // pierid (also morpho/glowWing)
                if(isHindWing) wr = vec4(128.0/256.0+hpx, 170.0/512.0+hpy, 1.0-hpx, 279.0/512.0-hpy);
                else           wr = vec4(128.0/256.0+hpx, 285.0/512.0+hpy, 1.0-hpx, 365.0/512.0-hpy);
            } else { // monarch
                if(isHindWing) wr = vec4(0.0+hpx, 170.0/512.0+hpy, 128.0/256.0-hpx, 285.0/512.0-hpy);
                else           wr = vec4(0.0+hpx, 285.0/512.0+hpy, 128.0/256.0-hpx, 385.0/512.0-hpy);
            }
            if(sampleTexIdx>=0 && sampleTexIdx<uAtlasCount){
             vec4 aa = uAtlasUVs[sampleTexIdx];
             vec2 megaUV = mix(wr.xy, wr.zw, wingUV);
             vec2 auv = mix(aa.xy, aa.zw, megaUV);
             tc = texture(uTextureAtlas, auv);
            }
        } else if(sampleTexIdx>=0 && sampleTexIdx<uAtlasCount){
         vec4 aa = uAtlasUVs[sampleTexIdx];
         vec2 auv = mix(aa.xy, aa.zw, wingUV);
         tc = texture(uTextureAtlas, auv);
        }
        // ====================================================================
        // 豆娘(isv==7): 翅膀与身体同色, 默认50%透明度, 支持自定义颜色+透明度
        // 需求来源(消息#5723): 豆娘翅膀应该和身体同色, 50%透明度
        // vAtlasColor==1(默认/随机模型): 用身体金属色, alpha=0.5
        // vAtlasColor==0(自定义颜色): 用vColor.rgb作翅膀色, alpha=vColor.a(用户控制)
        // ====================================================================
        float wingU = wingFu;
        vec3 col;
        float a;
        float customTexLum = 1.0; // 自定义颜色模式: ue5ShadeMesh后乘的纹理亮度
        if(isv == 7){
            float texLum = dot(tc.rgb, vec3(0.299, 0.587, 0.114));
            // 翅膀形状: 程序化椭圆形轮廓(与甲虫膜翅类似), 避免依赖低alpha贴图
            // 椭圆形: 翅根窄→0.25处最宽→翅尖收窄
            float peakUx = 0.25;
            float hw;
            if(wingFu <= peakUx){
                float t = wingFu / peakUx;
                float omt = 1.0 - t;
                hw = sqrt(max(0.0, 1.0 - omt*omt));
            } else {
                float t = (wingFu - peakUx) / (1.0 - peakUx);
                hw = sqrt(max(0.0, 1.0 - t*t));
            }
            hw *= 0.20; // 豆娘: 极窄长翅
            float wmid = 0.5;
            float wUpper = wmid + hw * 0.50;
            float wLower = wmid - hw * 0.50;
            float shapeA = 1.0;
            if(vUV.y > wUpper || vUV.y < wLower) { discard; }
            else {
                float dEdge = min(vUV.y - wLower, wUpper - vUV.y);
                shapeA = smoothstep(0.0, 0.05, dEdge);
            }
            // 翅脉: 从翅根放射状 (与甲虫类似但更密集)
            float vein = 0.0;
            for(int k=0;k<12;k++){
                float frac = float(k)/11.0;
                float rootY = wmid + (frac-0.5)*0.06;
                float tipY = 0.02 + frac*0.96;
                float veinY = mix(rootY, tipY, wingFu);
                float d = abs(vUV.y - veinY);
                float thick = 0.006 * (1.0 - wingFu*0.3);
                if(d < thick) vein = max(vein, 1.0 - d/thick);
            }
            if(vAtlasColor != 0){
                // 默认模式: 身体色 (与body FS一致 bh=195°+bodyPos*30°)
                float bodyHue = (195.0 + wingFu * 30.0) / 360.0;
                col = fshsl(bodyHue, 0.65, 0.30 + texLum * 0.25);
                col *= (0.75 + texLum * 0.45);
                col *= (1.0 - vein*0.4);
                // 默认50%透明度 × 翅膀形状
                a = 0.50 * shapeA * endFade * atmosW;
            } else {
                // 自定义颜色模式: 与其他昆虫一致 — vColor.rgb经过ue5ShadeMesh后乘纹理亮度×2
                customTexLum = texLum;
                col = vColor.rgb;
                col *= (1.0 - vein*0.4);
                a = vColor.a * shapeA * endFade * atmosW;
            }
            if(a < 0.005) discard;
        } else {
        a = tc.a * vColor.a * endFade * atmosW;
        if(a < 0.005) discard;
        // DEBUG: uDebugMode==14 输出贴图alpha灰度 (验证翅膀形状是否来自贴图)
        if(uDebugMode == 14){ fragColor = vec4(vec3(tc.a), tc.a); return; }
        // ====================================================================
        // 闪蝶(isv==0): 蓝色金属结构色 + 强绿色各向异性
        // ====================================================================
        if(isv == 0 && vAtlasColor != 0){
            float lum = dot(tc.rgb, vec3(0.299, 0.587, 0.114));
            float aniso = pow(abs(vUV.y - 0.5) * 2.0, 2.5);
            float centerHi = pow(1.0 - abs(vUV.y - 0.5) * 2.0, 1.5);
            float tipGlow = smoothstep(0.3, 0.9, wingU);
            // 默认模式: 蓝色金属结构色 + 绿色各向异性高光
            vec3 morphoBase = vec3(0.08, 0.32, 0.62) * (0.6 + lum * 0.8);
            vec3 anisoColor = vec3(0.10, 0.85, 0.45);
            morphoBase += anisoColor * aniso * 0.7;
            morphoBase += vec3(0.05, 0.15, 0.35) * centerHi * 0.5;
            morphoBase += vec3(0.02, 0.08, 0.15) * tipGlow * centerHi * 0.4;
            col = morphoBase;
        }
        // ====================================================================
        // 炫彩蝶(isv==8): 2D worley流光 + 细胞噪声时间动画 + 光晕溢出
        // atlas slot 158 提供2D空间细胞纹理, worleyCycleSample 提供时间循环动画调制
        // ====================================================================
        else if(isv == 8){
            // 炫彩蝶默认颜色(紫色C834F5)已在 mesh VS 中写入 vColor(vTexIdx==156 且 hue<0),
            // 此处 userCol 直接取 vColor, 后续 worley 眩光/光晕自动继承紫色
            // === 用户颜色: 精确提取色相/饱和度 (跟随自定义色, 不偏移) ===
            vec3 userCol = vColor.rgb;
            float userMax = max(userCol.r, max(userCol.g, userCol.b));
            float userMin = min(userCol.r, min(userCol.g, userCol.b));
            float userH = 0.0;
            float userSat = 0.0;
            if(userMax - userMin > 0.001){
                float d = userMax - userMin;
                if(userMax == userCol.r) userH = mod((userCol.g-userCol.b)/d, 6.0);
                else if(userMax == userCol.g) userH = (userCol.b-userCol.r)/d + 2.0;
                else userH = (userCol.r-userCol.g)/d + 4.0;
                userH /= 6.0;
                userSat = d / max(userMax, 0.001);
            }
            float span = abs(vUV.y - 0.5) * 2.0;

            // === worley基础色: 直接用userCol, 不做乘法压暗 ===
            col = userCol;

            // DEBUG: uDebugMode==10 直接输出PBR前颜色
            if(uDebugMode == 10){ fragColor = vec4(col*a, a); return; }

            // === 光晕在ue5ShadeMesh之后统一处理 (见下方 specialGlowHalo) ===
        }
        // ====================================================================
        // 小精灵(isv==9): 柔光翅面 + 光晕发光溢出
        // ====================================================================
        else if(isv == 9){
            vec3 texCol = tc.rgb;
            float lum = dot(texCol, vec3(0.299, 0.587, 0.114));
            float texDetail = lum;
            float span9 = abs(vUV.y - 0.5) * 2.0;
            float glowStr9 = max(vGlow, 0.0);

            if(vAtlasColor != 0){
                // 默认模式: 纹理直通 + 增强亮度
                col = texCol;
                col = mix(vec3(lum), col, 1.03);
                col = (col - 0.5) * 1.02 + 0.5;
                col = clamp(col, 0.0, 1.0);
                float rootDark = smoothstep(0.0, 0.15, wingU);
                col *= (0.75 + rootDark * 0.25);
                float lit = mix(0.95, 1.05, (1.0 - span9) * (0.5 + wingU * 0.5));
                col *= lit;
            } else {
                customTexLum = lum;
                col = vColor.rgb;
            }

            // 纹理细节叠加
            col *= (0.82 + texDetail * 0.36);

            // === 光晕在ue5ShadeMesh之后统一处理 (见下方 specialGlowHalo) ===
        }
        // ====================================================================
        // 其他昆虫: 原有逻辑 (贴图直通 或 自定义颜色)
        // ====================================================================
        else if(vAtlasColor != 0){
            col = tc.rgb;
            float lum = dot(col, vec3(0.299, 0.587, 0.114));
            col = mix(vec3(lum), col, 1.03);
            col = (col - 0.5) * 1.02 + 0.5;
            col = clamp(col, 0.0, 1.0);
            float rootDark = smoothstep(0.0, 0.15, wingU);
            col *= (0.75 + rootDark * 0.25);
            float lit = mix(0.95, 1.05, (1.0 - abs(vUV.y - 0.5)) * (0.5 + wingU * 0.5));
            col *= lit;
            bool isTransparent = (isv==4 || isv==6 || isv==7);
            if(isTransparent){
                float edgeFade = pow(abs(vUV.y - 0.5) * 2.0, 3.0);
                col += vec3(0.20, 0.25, 0.30) * edgeFade * 0.15;
            }
            if(isv == 5){ // 甲虫金属光泽
                float metalGloss = pow(1.0 - abs(vUV.y - 0.5) * 2.0, 3.0);
                col += vec3(0.15, 0.20, 0.12) * metalGloss * 0.4;
            }
        } else {
            // 自定义颜色模式 — 每像素乘以纹理亮度
            // 先保存texLum, ue5ShadeMesh后再乘(避免双重压暗)
            customTexLum = dot(tc.rgb, vec3(0.299, 0.587, 0.114));
            col = vColor.rgb;
        }
        } // end else (非豆娘)
        // === Per-pixel normal map params ===
        float nFreq=120.0, nStr=1.0, rough=0.45, metal=0.0, spec=0.3;
        if(isv==0){ rough=0.20; metal=0.7; spec=0.7; nFreq=160.0; }
        else if(isv==5){ rough=0.22; metal=0.6; spec=0.6; nFreq=100.0; }
        else if(isv==6||isv==7){ rough=0.30; spec=0.5; nFreq=140.0; }
        else if(isv==4){ rough=0.45; spec=0.25; nFreq=110.0; }
        else if(isv==8){ rough=0.15; metal=0.3; spec=0.8; nFreq=150.0; }
        else if(isv==9){ rough=0.35; nFreq=150.0; }
        else if(vAtlasColor != 0) { nFreq=140.0; }
        else { spec=0.15; rough=0.55; nFreq=120.0; }
        // 自定义颜色模式: 翅膀用与身体一致的ue5ShadeMesh参数, 避免亮度过低
        // 炫彩蝶/小精灵(isv>=8)例外: 已各自设置了正确的材质参数
        if(vAtlasColor == 0 && isv < 8){ nFreq=35.0; nStr=0.8; rough=0.50; metal=0.0; spec=0.15; }
        // isv>=8: 回到ue5ShadeMesh (完整法线贴图+各向异性+PBR)
        // worley眩光在shading之后用mix叠加
        col = ue5ShadeMesh(col, wingUV, vSeed, nFreq, nStr, rough, metal, spec);

        // worley眩光流动: mix叠加在PBR着色之后
        if(isv == 8){
            vec2 wingPos = vec2(wingU, vUV.y) * 5.0;
            vec2 wor1 = worley2D(wingPos + vec2(uTime * 2.0, uTime * 1.2), 1.0);
            vec2 wor2 = worley2D(wingPos * 1.6 + vec2(-uTime * 1.5, uTime * 2.0) + 7.0, 1.0);
            float worFlow = pow(smoothstep(0.50, 0.0, wor1.x), 1.5) * 0.6
                          + pow(smoothstep(0.50, 0.0, wor2.x), 1.5) * 0.4;
            // mix: 眩光处向更亮的vColor混合, 非眩光处保持PBR着色结果
            vec3 glowCol = vColor.rgb * 1.5;  // 眩光色: 基础色提亮50%
            col = mix(col, glowCol, worFlow * 0.6);
            // 全局呼吸
            col *= (0.95 + 0.05 * sin(uTime * 3.0));
        }
        // 自定义颜色模式: ue5ShadeMesh后再乘纹理亮度(翅脉/鳞片图案), ×2提亮
        // 炫彩蝶/小精灵(isv>=8)例外: 颜色由worley流光计算, 不能被customTexLum覆盖
        if(vAtlasColor == 0 && isv < 8) col *= customTexLum * 2.0;
        // 发光: 只对非闪蝶(默认)/非炫彩蝶/非小精灵在此统一处理 (它们已各自处理发光)
        // 自定义颜色模式的闪蝶(isv==0, vAtlasColor==0)走通用路径, 允许发光
        bool isSpecialGlow = (isv==8) || (isv==9) || (isv==0 && vAtlasColor != 0);
        if(vGlow > 0.01 && !isSpecialGlow){
            col *= (1.0 + vGlow * 0.5); // 乘法提亮, 保持色相
        }
        // === 炫彩蝶/小精灵光晕 (在shading之后) ===
        // 关键: 用乘法提亮保持色相, 绝不加法推向白色
        if(isv >= 8 && vGlow > 0.01){
            float gs = max(vGlow, 0.0);
            float spanAll = abs(vUV.y - 0.5) * 2.0;
            // 光晕色: 用户自定义颜色
            vec3 haloC = (length(vColor.rgb) > 0.01) ? vColor.rgb : col;

            // 整体发光: 适度乘法提亮, 保持色相 (不推向白色/不偏青)
            col *= (1.0 + gs * 0.18);

            // 翅尖+外缘: 混合halo色 (mix保持饱和度, 不用加法)
            float eGlow = smoothstep(0.10, 1.0, wingU) * smoothstep(0.05, 1.0, spanAll);
            col = mix(col, haloC * 1.4, eGlow * gs * 0.35);

            // 外缘描边: 混合halo色
            float rHalo = smoothstep(0.50, 1.0, spanAll) * smoothstep(0.05, 1.0, wingU);
            col = mix(col, haloC * 1.5, rHalo * gs * 0.35);

            // 翅尖脉冲: 乘法调制
            float tip = smoothstep(0.4, 1.0, wingU) * (0.5 + 0.5 * sin(uTime * 3.0 + vSeed * 0.5));
            col *= (1.0 + tip * gs * 0.30);

            // 时间呼吸: 乘法脉动
            float pulse = 1.0 + 0.15 * sin(uTime * 2.0 + vSeed * 0.3);
            col *= pulse;

            // worley流光斑点: 非均匀发光 — GPU worley2D, 与主着色一致的动画速度
            // 仅炫彩蝶(isv==8): 小精灵(isv==9)已去除worley眩光
            if(isv == 8){
                vec2 cycW = worley2D(vec2(wingU, vUV.y) * 5.0 + vec2(uTime * 2.0, -uTime * 1.2), 1.0);
                float cycGlow = smoothstep(0.50, 0.02, cycW.x);
                col *= (0.85 + pow(cycGlow, 1.5) * gs * 0.50);
            }
        }
        if(vGlow > 0.01) col *= (0.85 + vBlink * 0.15);
        // isv>=8: 不做等比归一化 — worley眩光需要HDR值保留明暗差异
        // 归一化会把增亮的眩光斑点压回1.0, 抹掉明暗对比
        col = clamp(col, 0.0, 4.0);
        // DEBUG: uDebugMode==13 直接输出col(不乘alpha)看真实颜色
        if(uDebugMode == 13){ fragColor = vec4(col, 1.0); return; }
        // DEBUG: uDebugMode==12 输出PBR+光晕后颜色(光晕前)
        if(uDebugMode == 12 && isv == 8){ fragColor = vec4(col*a, a); return; }
        fragColor = vec4(col*a, a);
        return;
      } else if(utag >= 5.0) {
       // === 身体: 程序化着色 (深色+体节+毛绒+头胸腹区分+高光) ===
       // auto-test: uTestFlags bit1=关闭身体, 只渲染翅膀便于调试
       if((uTestFlags & 2) != 0){ discard; return; }
       float bodyPos = clamp(utag - 5.0, 0.0, 1.0); // 0=头部, 0.5=胸部, 1=尾端
       float bodyA = vColor.a * endFade * atmosW;
       if(bodyA < 0.005) discard;
       vec3 bodyCol;
       float bodyGirth = abs(vUV.y - 0.5) * 2.0;
       float bodyMid = 1.0 - bodyGirth;
       // 毛绒noise: 用预生成纹理替代2次perlin3D
       vec2 furUV1 = vec2(bodyPos * 4.0 + vSeed * 0.7, vUV.y * 4.0 + vSeed * 0.3);
       vec2 furUV2 = vec2(bodyPos * 6.0 + vSeed * 1.3, vUV.y * 6.0 + vSeed * 0.5);
       float furN1 = texture(uPerlinNormalTex, furUV1).r;
       float furN2 = texture(uPerlinNormalTex, furUV2).r;
       // 胸部高光带 (显示体积感)
       float thoraxHi = smoothstep(0.15, 0.35, bodyPos) * (1.0 - smoothstep(0.35, 0.55, bodyPos));
       if(vAtlasColor != 0){
        bool isBee=(isv==4),isBeetle=(isv==5),isDragon=(isv==6),isDamsel=(isv==7),isFantasy=(isv>=8);
        if(isBee){
         // 蜜蜂: 黄黑条纹 (增亮)
         if(bodyPos<0.12) bodyCol=vec3(0.35,0.25,0.15);
         else if(bodyPos<0.38){
          bodyCol=vec3(0.92,0.70,0.12);
          bodyCol = mix(bodyCol, vec3(1.0,0.85,0.25), furN1*0.4);
         } else {
          float stripe=fract(bodyPos*11.0);
          if(stripe>0.5) bodyCol=vec3(0.92,0.68,0.10);
          else bodyCol=vec3(0.15,0.10,0.05);
         }
         } else if(isBeetle){
          // 甲虫: 金属虹彩 (v14: 不用bodyMid避免棱面)
          float bh=155.0+bodyPos*45.0;
          bodyCol=fshsl(bh/360.0,0.55,0.50);
          bodyCol+=vec3(0.15,0.20,0.10)*furN1;
          bodyCol*=0.75+furN2*0.20;
         } else if(isDragon||isDamsel){
          // 蜻蜓/豆娘: 金属色+条纹 (v16: 变深V=0.35)
          float segStripe=fract(bodyPos*16.0);
          float bh=isDragon?(155.0+bodyPos*40.0):(195.0+bodyPos*30.0);
          bodyCol=fshsl(bh/360.0,0.65,0.35);
          if(segStripe>0.7) bodyCol*=0.30;
          bodyCol*=0.80+furN1*0.15;
         } else if(isFantasy){
          // 风主钦定: 炫彩蝶(isv8)紫色C834F5(hue≈286), 小精灵(isv9)黄色FFDF07(hue≈52)
          // 身体色相跟随各自翅膀初始颜色, 保持整体一致
          if(isv == 9){
           float hue=52.0+bodyPos*14.0+sin(uTime*3.0+vSeed*0.1)*6.0;
           bodyCol=fshsl(hue/360.0,0.85,0.50);
           bodyCol+=vec3(0.20,0.16,0.02)*vGlow;
          } else {
           float hue=280.0+bodyPos*60.0+sin(uTime*3.0+vSeed*0.1)*20.0;
           bodyCol=fshsl(hue/360.0,0.60,0.55);
           bodyCol+=vec3(0.15,0.10,0.20)*vGlow;
          }
           } else {
              // 蝴蝶身体: 深棕色 (v21: 更暗更细, 减少视觉干扰)
              bodyCol = vec3(0.10, 0.07, 0.05);
              float seg = fract(bodyPos * 18.0);
              if(seg > 0.85) bodyCol = vec3(0.13, 0.09, 0.06);
              float furMask = furN1*0.6 + furN2*0.4;
              bodyCol = mix(bodyCol, vec3(0.16, 0.12, 0.08), furMask*0.20);
            }
            // UE5 per-pixel BRDF统一应用于所有贴图颜色物种
            bodyCol = ue5ShadeMesh(bodyCol, vec2(bodyPos, vUV.y), vSeed, 35.0, 0.8, 0.45, 0.0, 0.2);
            if(vGlow>0.01) bodyCol += vec3(0.1,0.06,0.15) * vGlow * 1.5;
          } else {
          // 自定义颜色模式
          bodyCol = ue5ShadeMesh(vColor.rgb * 0.5, vec2(bodyPos, vUV.y), vSeed, 35.0, 0.8, 0.50, 0.0, 0.15);
          float seg=fract(bodyPos*14.0);
          if(seg>0.8) bodyCol*=0.65;
          bodyCol += vColor.rgb * vRim * 0.3;
          if(vGlow>0.01) bodyCol += vColor.rgb * vGlow * 0.5;
         }
        fragColor=vec4(bodyCol*bodyA,bodyA);
        return;
      } else if(utag >= 4.0) {
       // === 复眼: 光泽球体 (增亮+强高光) ===
       float bodyA = vColor.a * endFade * atmosW;
       if(bodyA < 0.005) discard;
       vec3 eyeCol;
       if(vAtlasColor != 0) {
        // 眼睛固定为黑色, 保留微弱高光
        eyeCol = vec3(0.02, 0.02, 0.02);
        float eyeHi = pow(vRim, 0.4);
        eyeCol += vec3(0.15, 0.15, 0.15) * eyeHi;
        eyeCol *= (0.8 + vLight * 0.20);
       } else {
        eyeCol = vColor.rgb * (0.7 + vLight * 0.35);
       }
       if(vGlow > 0.01) eyeCol += vColor.rgb * vGlow * 0.3;
       fragColor = vec4(eyeCol * bodyA, bodyA);
       return;
      } else if(utag >= 2.55) {
       // === 腿 (增亮+分节高光) ===
       float bodyA = vColor.a * endFade * atmosW;
       if(bodyA < 0.005) discard;
       vec3 legCol;
       if(vAtlasColor != 0) {
        bool isBee=(isv==4),isBeetle=(isv==5),isDragon=(isv==6),isDamsel=(isv==7),isFantasy=(isv>=8);
        if(isBee) legCol = vec3(0.22, 0.16, 0.08);
        else if(isBeetle) {
         float bh = 150.0 + vUV.y*45.0;
         legCol = fshsl(bh/360.0, 0.35, 0.35);
         } else if(isDragon||isDamsel) legCol = vec3(0.15, 0.13, 0.10);
         else if(isv == 9) legCol = fshsl(52.0/360.0, 0.80, 0.42); // 小精灵: 黄色FFDF07(腿)
         else if(isFantasy) {
          float hue = 280.0 + sin(uTime*3.0)*20.0;
          legCol = fshsl(hue/360.0, 0.5, 0.45);
         } else legCol = vec3(0.15, 0.12, 0.08);
        float seg = fract(vUV.y * 8.0);
        if(seg > 0.7) legCol *= 0.6;
        legCol *= (0.8 + vLight * 0.25);
        // Rim光: 腿轮廓可见
        legCol += vec3(0.15, 0.12, 0.10) * vRim;
       } else {
        legCol = vColor.rgb * (0.5 + vLight * 0.5);
       }
       fragColor = vec4(legCol * bodyA, bodyA);
       return;
      } else {
       // === 触角 (增亮+末端球杆) ===
       float bodyA = vColor.a * endFade * atmosW;
       if(bodyA < 0.005) discard;
       vec3 antCol;
       if(vAtlasColor != 0) {
        bool isBee=(isv==4),isBeetle=(isv==5),isDragon=(isv==6),isDamsel=(isv==7),isFantasy=(isv>=8);
         if(isBee) antCol = vec3(0.20, 0.15, 0.08);
         else if(isBeetle) antCol = vec3(0.15, 0.12, 0.06);
         else if(isDragon||isDamsel) antCol = vec3(0.10, 0.09, 0.07);
         else if(isv == 9) antCol = fshsl(52.0/360.0, 0.80, 0.42); // 小精灵: 黄色FFDF07(触角)
         else if(isFantasy) {
          float hue = 280.0 + sin(uTime*3.0)*20.0;
          antCol = fshsl(hue/360.0, 0.5, 0.45);
         } else antCol = vec3(0.12, 0.10, 0.07);
        // 末端球杆 (凤蝶特征: 触角末端膨大)
        float antTip = smoothstep(0.6, 1.0, vUV.y);
        antCol = mix(antCol, vec3(0.30,0.22,0.16), antTip * 0.6);
        antCol *= (0.75 + vLight * 0.30);
        // Rim光
        antCol += vec3(0.12, 0.10, 0.08) * vRim;
       } else {
        antCol = vColor.rgb * (0.5 + vLight * 0.5);
       }
       fragColor = vec4(antCol * bodyA, bodyA);
       return;
      }
   }

 vec2 uv = vUV;  // 初始化为 mesh 原始 UV, 有 atlas 时重映射
 // 叶/瓣/冰雹等实体 atlas mesh
  if(vType==8u){
   // 冰雹: 冰晶透感+菲涅尔高光 (默认即有透明感/高光, 非平白)
   // 所有变体共用 slot 82 (TEX_HAIL_BASE) 纹理, 变体差异在程序化颜色/大小
   int hailTexSlot = 82;
   if(hailTexSlot>=0&&hailTexSlot<uAtlasCount){
    vec4 aa=uAtlasUVs[hailTexSlot];
    vec2 uvi=clamp(vUV,0.06,0.94);
    uv=mix(aa.xy,aa.zw,uvi);
   }
  vec4 tc=texture(uTextureAtlas,uv);
  float clarity=clamp(uTypeVfx[8].x,0.0,1.5);
  float facet=clamp(uTypeVfx[8].y,0.0,1.5);
  float irreg=clamp(uTypeVfx[8].z,0.0,1.5);
  float NdV=clamp(vRim,0.0,1.0);
  float NdL=clamp(vLight,0.0,1.0);
  // 菲涅尔: 边缘透亮 (晶透)
  float aniso=pow(1.0-NdV, mix(1.8, 0.45, clarity/1.5));
  float trans=mix(0.15, 0.72, clarity/1.5)*aniso;
  // 切面高光 (锐度)
  float spec=pow(NdL, mix(6.0, 64.0, facet/1.5))*(0.20+1.4*facet);
  float faceBand=abs(dot(normalize(vLocalPos+1e-4), vec3(0.577)));
  float facetBand=pow(faceBand, mix(0.8, 6.0, facet/1.5));
  float crack=pow(1.0-faceBand, mix(1.2, 4.0, irreg/1.5))*irreg*0.40;
  vec3 iceBody=vec3(0.72,0.84,0.95); // 冰蓝底, 非死白
  if(vAtlasColor!=0){
   int hv=clamp(vTexIdx-82,0,9);
   if(hv==2||hv==8) iceBody=vec3(0.65,0.80,1.00);
   else if(hv==5) iceBody=vec3(0.88,0.90,0.92);
   else if(hv==6) iceBody=vec3(0.70,0.82,0.92);
   iceBody=mix(iceBody, tc.rgb, 0.35);
  }else{
   iceBody=mix(iceBody, vColor.rgb, 0.80);
   iceBody=mix(iceBody, tc.rgb*vColor.rgb, 0.20);
  }
  float lit=mix(0.35, 0.95, NdL);
  vec3 col=iceBody*(lit*0.55+0.25+0.35*facetBand);
  col+=iceBody*trans*1.1; // 透亮
  col+=vec3(0.92,0.97,1.0)*spec; // 高光
  col=mix(col, col*vec3(0.70,0.78,0.92), crack);
  // 半透明感: alpha 随透光略降, 仍可挡
  float a=clamp(vColor.a*endFade*(0.78+0.18*(1.0-trans*0.5))*atmosW,0.0,1.0);
  if(a<0.005)discard;
  fragColor=vec4(col*a,a);
  return;
 }
 if(vTexIdx>=0&&vTexIdx<uAtlasCount){vec4 aa=uAtlasUVs[vTexIdx];uv=mix(aa.xy,aa.zw,uv);}
 vec4 tc=texture(uTextureAtlas,uv);
 float a=tc.a*vColor.a*endFade*atmosW;
  if(a<0.005)discard;
  vec3 col;
  if(vAtlasColor!=0){
      col=tc.rgb;
  }else{
      float texLum=dot(tc.rgb,vec3(0.299,0.587,0.114));
      col=vColor.rgb*(0.3+texLum*0.7);
      col=mix(col,tc.rgb*vColor.rgb*1.8,0.25);
  }
   // 叶/瓣等非昆虫实体mesh: 简单光照(master分支方式), 不走PBR
   if(vAtlasColor!=0){ col=tc.rgb*(vLight+vRim)*1.15; }
   else{ float tl=dot(tc.rgb,vec3(0.299,0.587,0.114)); col=vColor.rgb*(0.25+tl*0.75)*(vLight+vRim); col=mix(col,tc.rgb*vColor.rgb*2.0,0.3); }
   if(vGlow>0.0){col+=tc.rgb*vGlow*0.5;col*=(0.85+vBlink*0.15);}
   fragColor=vec4(col*a,a);
  }
)GLSL";

// === 全屏程序化雨丝 — 零 mesh / 零 billboard / 纯 FS ===
// 多层 hash 雨帘 + 风速倾斜 + 软胶囊剖面 (业界大气雨标准做法)
static const char *kVS_FullscreenRain = R"GLSL(#version 430 core
void main(){
  // 覆盖裁剪空间的全屏大三角
  vec2 v = vec2((gl_VertexID == 2) ? 3.0 : -1.0, (gl_VertexID == 1) ? 3.0 : -1.0);
  gl_Position = vec4(v, 0.0, 1.0);
}
)GLSL";

static const char *kFS_FullscreenRain = R"GLSL(#version 430 core
uniform vec2 uScreenSize;
uniform float uTime;
uniform float uIntensity;
uniform vec2 uWind;
uniform float uWindFactor;
uniform float uFallSpeed;
uniform float uOpacity;
uniform float uDensity;
uniform float uStreak;
uniform float uSplash; // 水花强度 vfxC
uniform int uTestMode;
uniform sampler2D uSceneTex;
uniform int uHasScene;
uniform sampler2D uGroundMask;
uniform int uUseGroundMask; // 1=落点仅在地面 mask 内
uniform vec2 uImgCenter;    // DX 像素
uniform vec2 uImgDisp;
uniform vec2 uImgCosSin;    // cos, sin
uniform sampler2D uWaterMask;
uniform int uUseWaterMask;  // 1=假水花避开水面 (DX 真水波区域)
uniform vec2 uWaterCenter;
uniform vec2 uWaterDisp;
uniform vec2 uWaterCosSin;
uniform sampler2D uAtmosMask;
uniform int uAtmosMode;
uniform int uMaskUvLocal;
uniform vec2 uAtmosCenter;
uniform vec2 uAtmosDisp;
uniform vec2 uAtmosCosSin;
uniform vec3 uRainColor;
uniform int uUseCustomColor; // 1=非随机模型用自定义色
out vec4 fragColor;

float hash21(vec2 p){
  return fract(sin(dot(p, vec2(127.1, 311.7))) * 43758.5453123);
}

vec2 fragToImageUv(){
  if(uMaskUvLocal != 0){
    return vec2(gl_FragCoord.x / max(uScreenSize.x, 1.0),
                1.0 - gl_FragCoord.y / max(uScreenSize.y, 1.0));
  }
  float sx = gl_FragCoord.x;
  float sy = uScreenSize.y - gl_FragCoord.y;
  float dx = sx - uAtmosCenter.x, dy = sy - uAtmosCenter.y;
  float lx = uAtmosCosSin.x * dx + uAtmosCosSin.y * dy;
  float ly = -uAtmosCosSin.y * dx + uAtmosCosSin.x * dy;
  return vec2(lx / max(uAtmosDisp.x, 1.0) + 0.5, ly / max(uAtmosDisp.y, 1.0) + 0.5);
}

float atmosObstacleWeight(){
  if(uAtmosMode != 2) return 1.0;
  vec2 iu = fragToImageUv();
  if(iu.x < 0.0 || iu.x > 1.0 || iu.y < 0.0 || iu.y > 1.0) return 1.0;
  return 1.0 - texture(uAtmosMask, clamp(iu, 0.0, 1.0)).r;
}

// 图片 UV → GL 屏幕 UV (y=0 底)
vec2 imageUvToScreenUv(vec2 iu){
  if(uMaskUvLocal != 0)
    return vec2(iu.x, 1.0 - iu.y);
  float lx = (iu.x - 0.5) * uImgDisp.x;
  float ly = (iu.y - 0.5) * uImgDisp.y;
  float dx = uImgCosSin.x * lx - uImgCosSin.y * ly;
  float dy = uImgCosSin.y * lx + uImgCosSin.x * ly;
  float sx = uImgCenter.x + dx;
  float sy = uImgCenter.y + dy;
  return vec2(sx / max(uScreenSize.x, 1.0), 1.0 - sy / max(uScreenSize.y, 1.0));
}

float groundMaskCoverage(vec2 imageUv){
  if(uUseGroundMask == 0) return 1.0;
  return texture(uGroundMask, clamp(imageUv, 0.0, 1.0)).r;
}

float waterMaskCoverage(vec2 imageUv){
  if(uUseWaterMask == 0) return 0.0;
  if(imageUv.x < 0.0 || imageUv.x > 1.0 || imageUv.y < 0.0 || imageUv.y > 1.0) return 0.0;
  return texture(uWaterMask, clamp(imageUv, 0.0, 1.0)).r;
}

// GL 屏幕 UV (y=0 底) → 图片 UV; 优先水面变换 (避让用水面 map)
vec2 screenGlUvToImageUv(vec2 suv){
  if(uMaskUvLocal != 0)
    return vec2(suv.x, 1.0 - suv.y);
  vec2 ctr = (uUseWaterMask != 0) ? uWaterCenter : uImgCenter;
  vec2 disp = (uUseWaterMask != 0) ? uWaterDisp : uImgDisp;
  vec2 cs = (uUseWaterMask != 0) ? uWaterCosSin : uImgCosSin;
  float sx = suv.x * uScreenSize.x;
  float sy = (1.0 - suv.y) * uScreenSize.y;
  float dx = sx - ctr.x, dy = sy - ctr.y;
  float lx = cs.x * dx + cs.y * dy;
  float ly = -cs.y * dx + cs.x * dy;
  return vec2(lx / max(disp.x, 1.0) + 0.5, ly / max(disp.y, 1.0) + 0.5);
}

// 无网格雨帘: 3x3 邻域软采样 + 大抖动中心, 禁止一格一丝瓷砖感
float rainLayer(vec2 uv, float densX, float densY, float speed, float lean, float thick, float thresh, float seed){
  if(thick < 1e-4 || thresh <= 0.0) return 0.0;
  vec2 u = uv;
  u.x += u.y * lean;
  vec2 g = u * vec2(densX, densY);
  float acc = 0.0;
  for(int j=-1;j<=1;j++){
    for(int i=-1;i<=1;i++){
      vec2 gid = floor(g) + vec2(float(i), float(j));
      float rnd = hash21(gid + seed);
      if(rnd > thresh) continue;
      vec2 f = g - gid;
      vec2 ctr = 0.5 + (vec2(hash21(gid+1.7+seed), hash21(gid+4.3+seed)) - 0.5) * 1.15;
      float tw = thick * (0.55 + 0.7 * hash21(gid + 8.1 + seed));
      float x = (f.x - ctr.x) / max(tw, 1e-4);
      float ph = hash21(gid + 11.0 + seed);
      float fall = fract(u.y * (0.35 + 0.9 * densY * 0.02) + uTime * speed * (0.75 + 0.5 * rnd) + ph * 4.7);
      float len = 0.18 + 0.55 * hash21(gid + 15.0 + seed);
      float along = smoothstep(0.0, 0.05, fall) * smoothstep(len, len * 0.55, fall);
      float cellFade = exp(-0.35 * float(i*i + j*j));
      float body = exp(-x * x * 8.5) * along * cellFade;
      float tip = exp(-x * x * 16.0) * exp(-pow((fall - len * 0.85) * 10.0, 2.0)) * cellFade;
      acc += (body * 0.9 + tip * 0.45) * (0.45 + 0.55 * hash21(gid + 19.0 + seed));
    }
  }
  return acc;
}

// 返回: x=暗玻璃水体(含水花), y=脊线高光
// 无地面 mask: 底部10%暗部假水花; 有地面 mask: 仅地面内
// 水面 mask 内永不落假水花 (留给 DX 真水波, 可与非水面假水花同屏共存)
// 「水花大小」控空间尺寸: 0=关, 默认0.65≈标准可见, 1.5=最大; 「雨丝粗细」±25%
vec2 groundImpacts(vec2 uv, float lean, float inten, float splashStr, float streak){
  if(splashStr < 0.001) return vec2(0.0);
  float splashN = clamp(splashStr / 1.5, 0.0, 1.0);
  float streakN = clamp(streak / 1.5, 0.0, 1.0);
  // 默认 splash=0.65 → sizeMul≈1.0 (可见基准); 可调到约 0.3~1.7
  float sizeMul = mix(0.30, 1.70, splashN) * mix(0.75, 1.25, streakN);
  float sm = sizeMul * 0.95;    // 水波环
  float smSpl = sizeMul * 0.28; // 水花冠
  float body = 0.0;
  float crestAcc = 0.0;
  float rate = mix(2.2, 7.0, clamp(inten * 0.65, 0.0, 1.0)) * 2.0 / 3.0;
  float str = clamp(splashStr, 0.0, 1.5);
  bool useGnd = (uUseGroundMask != 0);
  for(int k=0;k<16;k++){
    float fk = float(k);
    float phase = uTime * rate * (0.38 + 0.07 * fk) + fk * 0.37;
    float id = floor(phase);
    float age = fract(phase);
    float envelope = smoothstep(0.0, 0.06, age) * smoothstep(1.0, 0.40, age);
    float rnd = hash21(vec2(id, fk * 3.7));
    if(rnd > mix(0.55, 0.22, clamp(inten * 0.5, 0.0, 1.0))) continue;
    float px = 0.0;
    float gY = 0.0;
    bool okPos = false;
    if(useGnd){
      // 地面 mask 内采样, 且避开水面
      for(int attempt=0; attempt<12; attempt++){
        float au = fract(hash21(vec2(id + 2.1 + float(attempt)*1.7, fk)));
        float av = fract(hash21(vec2(id + 5.3 + float(attempt)*2.3, fk + 1.9)));
        if(groundMaskCoverage(vec2(au, av)) < 0.15) continue;
        if(waterMaskCoverage(vec2(au, av)) > 0.5) continue;
        vec2 suv = imageUvToScreenUv(vec2(au, av));
        px = suv.x;
        gY = suv.y;
        okPos = true;
        break;
      }
      if(!okPos) continue;
    } else {
      px = fract(hash21(vec2(id + 2.1, fk)) + lean * 0.08);
      gY = hash21(vec2(id + 5.3, fk + 1.9)) * 0.10;
      // 水面区域内不画假水花
      if(waterMaskCoverage(screenGlUvToImageUv(vec2(px, gY))) > 0.5) continue;
      // 暗部: 落点亮度<50% (与折射同一 top-down UV)
      if(uHasScene != 0){
        vec2 sUV = clamp(vec2(px, 1.0 - gY), 0.0, 1.0);
        float lum = dot(texture(uSceneTex, sUV).rgb, vec3(0.299, 0.587, 0.114));
        if(lum >= 0.5) continue;
      }
      okPos = true;
    }
    vec2 p = (uv - vec2(px, gY)) * vec2(1.0, uScreenSize.y / max(uScreenSize.x, 1.0));
    float rad = length(vec2(p.x * 0.5, p.y)); // 横椭圆 2:1
    // ---- 水花: 大小×0.3 ----
    float splFade = smoothstep(0.38, 0.10, age);
    float crownR = (0.004 + age * 0.018 * str) * smSpl;
    float crown = exp(-pow((rad - crownR) * (220.0 / max(smSpl, 0.05)), 2.0));
    float up = max(0.0, p.y);
    float lift = exp(-pow((up - crownR * 0.55) * (140.0 / max(smSpl, 0.05)), 2.0));
    float ang = atan(p.y, p.x * 2.0);
    float tips = 0.0;
    for(int s=0;s<5;s++){
      float sa = float(s) * 1.2566371 + rnd * 6.2831853;
      float dA = abs(atan(sin(ang - sa), cos(ang - sa)));
      float beadR = crownR * (1.02 + 0.08 * fract(rnd * 17.0 + float(s) * 0.13));
      tips += exp(-dA * dA * 70.0) * exp(-pow((rad - beadR) * (180.0 / max(smSpl, 0.05)), 2.0));
    }
    float splash = (crown * (0.50 + 0.50 * lift) + tips * 0.70) * splFade * exp(-age * 2.2);
    // ---- 水波: 扩散速度×0.3; 生命周期随 rate÷3 ----
    float ripFade = smoothstep(0.08, 0.22, age);
    float ripR = (0.004 + age * 0.020 * 0.3 * str) * sm;
    float rip = exp(-pow((rad - ripR) * (200.0 / max(sm, 0.15)), 2.0)) * exp(-age * 1.9) * 0.75;
    rip *= smoothstep(0.0008, 0.005, rad) * ripFade;
    float crest = exp(-pow((rad - ripR) * (420.0 / max(sm, 0.15)), 2.0)) * exp(-age * 2.1) * ripFade;
    float tip = pow(clamp(tips * splFade, 0.0, 1.0), 2.4);
    body += (splash * 0.45 + rip * 0.38) * envelope * str;
    crestAcc += (crest * 0.80 + tip * 0.70 + crown * splFade * 0.25) * envelope * str;
  }
  float gate = useGnd ? 1.0 : smoothstep(0.14, 0.0, uv.y); // 有地面 mask 时不限底部带
  return vec2(body * gate, crestAcc * gate);
}

void main(){
  float atmosW = atmosObstacleWeight();
  if(atmosW < 0.002) discard;
  vec2 frag = gl_FragCoord.xy;
  vec2 uv = frag / max(uScreenSize, vec2(1.0));
  float H = max(uScreenSize.y, 1.0);
  float fallPx = max(uFallSpeed, 40.0);
  float wF = max(uWindFactor, 0.0);
  float vWindX = uWind.x * 100.0 * wF;
  float lean = clamp(vWindX / fallPx, -0.55, 0.55);
  float fallBoost = 1.0 + clamp((-uWind.y) * wF * 0.015, -0.25, 0.45);
  float inten = clamp(uIntensity, 0.0, 2.5);
  float densMul = clamp(uDensity, 0.0, 1.5);
  float streak01 = clamp(uStreak / 1.5, 0.0, 1.0);
  // 密度×2 (滑条值按标准公式放大后参与 dens01 / splashStr)
  float dens01 = clamp(densMul * 2.0 / 1.5, 0.0, 1.0);
  // 粗细=0 → 无线宽; 密度=0 → 不出丝 (禁止下限钳制)
  float thick = 0.088 * streak01;
  float thresh = dens01 * 0.92;

  float a = 0.0;
  if(uTestMode != 0){
    vec2 c = (frag - 0.5 * uScreenSize) / H;
    float sx = c.x + c.y * lean * 0.35;
    float core = exp(-pow(sx * 48.0, 2.0));
    float along = smoothstep(-0.48, -0.32, c.y) * smoothstep(0.48, 0.32, c.y);
    float micro = 0.82 + 0.18 * sin(c.y * 70.0 + uTime * 12.0);
    float edgeSoft = mix(0.35, 1.0, core);
    a = core * along * micro * edgeSoft * 1.25;
  } else {
    float sBase = fallPx * fallBoost / H;
    // 密度/粗细任一为 0: 雨丝层全关 (水花仍可由 uSplash 控制)
    if(dens01 > 0.001 && streak01 > 0.001){
      float dScale = mix(0.55, 1.4, dens01);
      a += rainLayer(uv,            52.0*dScale, 14.0, sBase*14.0*1.05, lean,       thick,       thresh, 0.0) * 0.65;
      a += rainLayer(uv*1.31+3.7,   78.0*dScale, 18.0, sBase*18.0*1.15, lean*1.1,   thick*0.72, max(thresh-0.08, 0.0), 17.0) * 0.42;
      a += rainLayer(uv*0.68-1.9,   34.0*dScale, 10.0, sBase*10.0*0.92, lean*0.85,  thick*1.2,  min(thresh+0.06, 0.95), 41.0) * 0.38;
      a += rainLayer(uv*2.05+9.2,  110.0*dScale, 22.0, sBase*22.0*1.22, lean*1.18,  thick*0.5,  max(thresh-0.12, 0.0), 73.0) * 0.26;
      a *= mix(0.5, 1.3, clamp(inten * 0.5, 0.0, 1.0));
    }
    // === 假水花: 非水面; 水面由 DX 真水波负责 ===
    // uSplash=0 → 关; 否则尺寸跟「水花大小」, 密度略抬强度不抬尺寸
    float splashN = clamp(uSplash / 1.5, 0.0, 1.0);
    float splashStr = (uSplash < 0.001) ? 0.0
      : clamp(uSplash * 0.90 + densMul * 0.20, 0.0, 1.5);
    float intenEff = clamp(inten * mix(1.0, 2.0, clamp(densMul/1.5, 0.0, 1.0)), 0.0, 2.5);
    vec2 gi = groundImpacts(uv, lean, intenEff, splashStr, uStreak);
    if(uUseWaterMask != 0){
      vec2 fuv = (uMaskUvLocal != 0)
        ? vec2(uv.x, 1.0 - uv.y)
        : screenGlUvToImageUv(uv);
      gi *= (1.0 - waterMaskCoverage(fuv)); // 柔边淡出, 非硬切
    }
    float rainA = a;
    // 对比度: 默认约×2.4 (旧硬×4过大); 随水花大小可调
    float contrast = mix(1.6, 3.6, splashN);
    float bodyW = clamp(gi.x * 0.85 * contrast, 0.0, 0.90);
    float crestW = clamp(gi.y * 0.90 * contrast, 0.0, 0.98);
    vec3 waterRgb = vec3(0.0);
    float waterA = 0.0;
    if(bodyW + crestW > 0.01){
      float cover = clamp(bodyW + crestW * 0.20, 0.0, 1.0);
      vec2 gN = vec2(dFdx(bodyW), dFdy(bodyW));
      float gLen = length(gN);
      vec2 n2 = gLen > 1e-6 ? gN / gLen : vec2(0.0, 1.0);
      float pxBend = mix(4.0, 11.0, cover);
      vec2 offset = n2 * pxBend / max(uScreenSize, vec2(1.0));
      vec2 baseUV = vec2(uv.x, 1.0 - uv.y);
      vec3 sc;
      if(uHasScene != 0){
        sc = texture(uSceneTex, clamp(baseUV + offset, 0.0, 1.0)).rgb;
      } else {
        sc = vec3(0.0);
      }
      float sceneLum = dot(sc, vec3(0.299,0.587,0.114));
      if(uHasScene == 0 || sceneLum < 0.02){
        vec2 q = baseUV + offset * 3.0;
        float w = 0.5 + 0.5 * sin(q.x * 72.0) * sin(q.y * 56.0);
        sc = vec3(0.22, 0.28, 0.32) * (0.55 + 0.90 * w);
      }
      // 片元暗部门控: 当前像素场景亮度≥50% 一律不画水花/水波 (解决椭圆扩进亮部)
      // 有地面 mask 时落点已由 mask 约束, 不再按亮度裁切
      float baseLum = dot(texture(uSceneTex, clamp(baseUV, 0.0, 1.0)).rgb, vec3(0.299,0.587,0.114));
      bool pixelDark = (uUseGroundMask != 0) || (uHasScene == 0) || (baseLum < 0.5);
      if(pixelDark){
        vec3 refr = sc * exp(-0.08 * cover);
        float crest = pow(smoothstep(0.04, 0.16, gLen), 7.0) + pow(crestW, 6.0) * 0.30;
        float bodyA = clamp(cover * 0.70, 0.0, 0.75);
        float crestA = clamp(crest * 0.50, 0.0, 0.38);
        waterA = clamp(bodyA + crestA, 0.0, 0.85);
        waterRgb = (refr * bodyA + vec3(0.95, 0.97, 1.0) * crestA) / max(waterA, 1e-4);
      }
    }
    a = rainA + waterA;
    a *= clamp(uOpacity, 0.0, 1.0) * atmosW;
    a = clamp(a, 0.0, 1.0);
    if(a < 0.01) discard;
    vec3 rainCol = (uUseCustomColor != 0) ? uRainColor : vec3(0.72, 0.80, 0.90);
    float op = max(uOpacity, 0.001) * atmosW;
    vec3 premul = rainCol * (rainA * op) + waterRgb * (waterA * op);
    fragColor = vec4(premul, a);
    return;
  }
  a *= clamp(uOpacity, 0.0, 1.0) * atmosW;
  a = clamp(a, 0.0, 1.0);
  if(a < 0.01) discard;
  vec3 col = (uUseCustomColor != 0) ? uRainColor : vec3(0.78, 0.84, 0.92);
  fragColor = vec4(col * a, a);
}
)GLSL";

} // namespace particles
