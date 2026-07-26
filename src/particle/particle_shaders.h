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
//   1. 朝向相关阻力: pitch决定迎风面积, 平展=高阻(慢), 竖立=低阻(快) → 间歇性下落
//   2. 动态压力驱动力矩: torque∝v², 旋转随下落加速 → 自动翻滚(autorotation)
//   3. 翻滚升力: 旋转产生侧向力 → 滑翔/飘移
//   4. 快湍流: 时间频率提高10x → 可见飘动
//   5. 地面柔和消亡: 近地面减速+淡出, 不弹跳
static const char* kCS_Physics = R"GLSL(#version 430 core
layout(local_size_x = 64) in;

struct Particle {
    vec4 posSize; vec4 velLife; vec4 rotation; vec4 angVel; vec4 typeColor; vec4 extra;
};
layout(std430, binding = 0) buffer ParticleBuffer { Particle particles[]; };
layout(std430, binding = 1) buffer FreeList { uint freeIndices[]; };
layout(std430, binding = 2) buffer Counters { uint freeCount; uint aliveCount; uint emitterAlive[32]; };

layout(std140) uniform Env {
    vec4 uWindBase, uWindParams, uGround, uBoundsMin, uBoundsMax, uFrameParams;
    vec4 uCollision;
    vec4 uCollision2;
    vec4 uTypePhysics[16];
    vec4 uTypeMass[4]; // per-type mass: uTypeMass[type/4][type%4], 0=极轻(高阻力悬浮)
    vec4 uTypeBuoyancy[4]; // per-type buoyancy: 正=上升(px/s²)
};
uniform sampler2D uCollisionTex;

vec3 hash33(vec3 p){p=vec3(dot(p,vec3(127.1,311.7,74.7)),dot(p,vec3(269.5,183.3,246.1)),dot(p,vec3(113.5,271.9,124.6)));return -1.0+2.0*fract(sin(p)*43758.5453123);}
float perlin3D(vec3 p){vec3 i=floor(p),f=fract(p);vec3 u=f*f*(3.0-2.0*f);return mix(mix(mix(dot(hash33(i),f),dot(hash33(i+vec3(1,0,0)),f-vec3(1,0,0)),u.x),mix(dot(hash33(i+vec3(0,1,0)),f-vec3(0,1,0)),dot(hash33(i+vec3(1,1,0)),f-vec3(1,1,0)),u.x),u.y),mix(mix(dot(hash33(i+vec3(0,0,1)),f-vec3(0,0,1)),dot(hash33(i+vec3(1,0,1)),f-vec3(1,0,1)),u.x),mix(dot(hash33(i+vec3(0,1,1)),f-vec3(0,1,1)),dot(hash33(i+vec3(1,1,1)),f-vec3(1,1,1)),u.x),u.y),u.z);}
float fbm3(vec3 p){float v=0.0,a=0.5;for(int i=0;i<4;i++){v+=a*perlin3D(p);p*=2.0;a*=0.5;}return v;}

void main(){
    uint idx=gl_GlobalInvocationID.x;
    if(idx>=uint(uFrameParams.y))return;
    Particle p=particles[idx];
    if(p.velLife.w<=0.0){
        // === 孤儿粒子回收 (self-healing) ===
        // rotation.z(initLife) > 0 表示该粒子曾经存活但未被正常回收
        // (可能因life≤0被发射、或GPU竞态导致), 在此自动回收到freeList
        if(p.rotation.z>0.0){
            uint slot=atomicAdd(freeCount,1);
            if(slot<uint(uFrameParams.y))freeIndices[slot]=idx;
            // extra.z=1 表示该粒子曾计入emitterAlive
            if(p.extra.z>0.5){
                uint emId=uint(p.extra.y);
                if(emId<32u){
                    uint old=atomicAdd(emitterAlive[emId],0xFFFFFFFFu);
                    if(old==0u)atomicAdd(emitterAlive[emId],1u); // 防止下溢
                }
                p.extra.z=0.0;
            }
            p.rotation.z=0.0; // 标记为已回收, 防止重复回收
            particles[idx]=p;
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
    vec4 tp = uTypePhysics[min(type, 15u)];
    float gravity = tp.x;       // 980 px/s² (统一常量, CPU端 9.8×100)
    float typeBounce = tp.y;    // 类型反弹系数 (冰雹等)
    float windFactor = tp.z;
    float turbFactor = tp.w;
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
    uint tIdx = min(type, 15u);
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
    gravity *= (0.8 + seedA * 0.4);
    turbFactor *= (0.6 + seedC * 0.8);

    float speed=length(vel);
    vec3 velDir=speed>0.01?vel/speed:vec3(0,-1,0);

    // === 形状分类 ===
    float aspectOrFlat = shapeParam;
    bool isFlat = aspectOrFlat > 0.1;  // Leaf/Petal/Dandelion/Paper/Snow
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
    accel += windForce * massInv;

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
    totalDrift.y *= 0.2; // 飘移主要是横向+Z深度
    accel += totalDrift * driftMag;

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
    vel += accel*dt;
    // 速度上限(防止异常)
    float maxSpeed = 2000.0;
    if(dot(vel,vel) > maxSpeed*maxSpeed) vel = normalize(vel)*maxSpeed;
    pos += vel*dt;

    // 视图跟随
    pos.xy += uFrameParams.zw;

    // ================================================================
    // 旋转力矩 (v4: 大幅增强随机性和混乱度)
    // 加入随机方向突变: 每粒子不同频率+相位的噪声力矩
    // 目标: 每片叶子/花瓣都有独特的翻滚节奏, 时快时慢, 方向随机变化
    // ================================================================
    float flutterFreq = 2.0 + seedA * 3.0 + seedB * 2.0;
    float dynamicPress = speed * speed * 0.0002;
    float pitchNoise = perlin3D(vec3(seed*0.1, time*0.8, pos.y*0.008) + noiseOffset*0.01);
    // 随机扰动: 周期性力矩突变 (模拟阵风冲击)
    float gustImpulse = perlin3D(vec3(seed*0.05, time*0.5, seed*0.3) + noiseOffset*0.02);

    float aeroTorquePitch = 0.0;
    float aeroTorqueRoll = 0.0;
    float aeroTorqueYaw = 0.0;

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
    } else if(isFlat) {
        // 雪/其他扁平粒子: 随机旋转 + 阵风
        aeroTorquePitch = pitchNoise * turbFactor * 12.0 + gustImpulse * 15.0;
        aeroTorqueRoll = perlin3D(vec3(seed*0.2, time*0.3, pos.x*0.01)) * 8.0;
        aeroTorqueYaw = sin(time * 0.8 + seed*15.0) * 8.0;
    }

    // 旋转积分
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

    // === 寿命 ===
    life -= dt;

    // === 地面碰撞 (真实物理响应驱动后续体积相位) ===
    if(pos.y < uGround.x) {
        pos.y = uGround.x;
        if(type==7u) {
            // 雨: 碰地 → 水花(extra.w=1) → 水波(extra.w=2)
            // 撞击速度写入 angVel.xw, 供体积着色偏置飞溅方向
            if(p.extra.w < 0.5){
                float impactSpd = length(vel);
                vec2 impactXZ = length(vel.xz) > 1.0 ? normalize(vel.xz) : vec2(seedA*2.0-1.0, seedB*2.0-1.0);
                pitchVel = impactXZ.x;          // 复用: 撞击方向 X
                yawVel = impactXZ.y;            // 复用: 撞击方向 Z
                shapeParam = clamp(impactSpd / 400.0, 0.15, 2.5); // 撞击强度
                p.extra.w = 1.0;
                // 雨配套落地水花: 可见微溅 (约原尺寸 45%, 禁止缩到看不见)
                size = clamp(size * (1.1 + 0.5 * clamp(uGround.z, 0.0, 1.5)), 18.0, 36.0);
                float splashDur = 0.16 + 0.18 * clamp(uGround.z, 0.0, 1.5);
                splashDur *= mix(0.9, 1.1, clamp(impactSpd/500.0, 0.0, 1.0));
                life = splashDur;
                initLife = life;
                float spray = impactSpd * (0.07 + 0.08 * clamp(uGround.z, 0.0, 1.5));
                vel = vec3(impactXZ.x * spray, max(impactSpd * 0.035, 10.0), impactXZ.y * spray);
            } else if(p.extra.w < 1.5){
                // 水花阶段贴地阻尼, 保留径向扩散
                vel.y = 0.0;
                vel.xz *= max(0.0, 1.0 - 6.0*dt);
            } else {
                vel = vec3(0.0);
            }
        } else if(type==14u || type==15u) {
            // 独立水花/水波: 保持发射 Y, 仅阻尼水平扩散 (位置模式必须生效)
            vel.y = 0.0;
            vel.xz *= max(0.0, 1.0 - 4.0*dt);
            if(type==15u) vel = vec3(0.0);
        } else if(isLight) {
            // 轻粒子(叶/花瓣/蒲公英/雪): 柔和着陆, 不弹跳
            vel = vec3(vel.x*0.05, 0.0, vel.z*0.05);
            pitchVel *= 0.1; rollVel *= 0.1;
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
    // 雨的水花阶段将尽时切换为水波 — 环半径继承撞击强度
    if(type==7u && p.extra.w > 0.5 && p.extra.w < 1.5 && life > 0.0 && life < initLife * 0.42){
        p.extra.w = 2.0;
        float ripDur = 0.35 + 0.45 * clamp(uGround.w, 0.0, 1.5);
        ripDur *= mix(0.9, 1.4, clamp(shapeParam*0.5, 0.0, 1.0));
        life = ripDur;
        initLife = life;
        size *= 1.2 + 0.25 * clamp(shapeParam, 0.0, 1.5);
        size = clamp(size, 22.0, 48.0); // 雨配套涟漪可见
        vel = vec3(0.0);
    }

    // === 火焰/蒸汽/烟雾: 轻膨胀 + 严禁冲向镜头 ===
    bool isVolWx = (type>=6u && type<=12u) || type==14u || type==15u;
    if(isVolWx){
        vel.z = clamp(vel.z, -22.0, 22.0);
        pos.z = clamp(pos.z, -80.0, 80.0);
    }
    if((type==10u || type==11u || type==12u) && life > 0.0 && initLife > 1e-4){
        float age = clamp(1.0 - life/initLife, 0.0, 1.0);
        float rise = max(vel.y, 0.0);
        // 烟/雾尺寸膨胀交给 FS lifeGate/grow; 物理侧只轻微胀
        float expandRate = (type==10u) ? 0.35 : 0.025; // 烟/雾几乎不胀, 形态靠噪声
        float sizeMax = (type==10u) ? 72.0 : ((type==11u||type==12u) ? 560.0 : 56.0);
        size = min(size * (1.0 + dt * expandRate * (0.15 + 0.4*age)), sizeMax);
        if(type==11u || type==12u){
            vel.x *= max(0.0, 1.0 - 2.5*dt);
            vel.z = 0.0;
            vel.y = clamp(vel.y, 0.8, 6.0); // 缓升, 禁止快冲造成「变化太快」假象
        }
        shapeParam = clamp(age + rise*0.001, 0.0, 1.5);
        if(type==10u){
            vec3 heatN = vec3(perlin3D(pos*0.02+vec3(0,time*1.2,0)),
                              perlin3D(pos*0.02+vec3(40,time*1.0,0)),
                              perlin3D(pos*0.02+vec3(80,time*1.3,0))*0.25); // Z 扰动极弱
            vel.xy += heatN.xy * (22.0 + 35.0*age) * dt;
            vel.z += heatN.z * 8.0 * dt;
        }
        vel.z = clamp(vel.z, -20.0, 20.0);
    }

    // === 近地面减速带 (轻粒子柔和接近地面) ===
    if(isLight && pos.y < uGround.x + 40.0 && pos.y > uGround.x) {
        float proximity = 1.0 - (pos.y - uGround.x) / 40.0;
        vel *= mix(1.0, 0.3, proximity);
        pitchVel *= mix(1.0, 0.2, proximity);
    }

    // === 背景像素边界碰撞检测 (v5: 多尺度Sobel+自适应阈值, 参考OpenCV Canny) ===
    // 真实照片多噪点: 1像素Sobel梯度太低无法区分噪声和轮廓
    // v5改进: 1) 多步长采样(3/6/12px)检测不同尺度边缘  2) alpha>0.1才检测(忽略透明区)
    // 3) 自适应: 同时检测亮度梯度和alpha边界(物体轮廓有alpha变化)
    if(uCollision2.w > 0.5) {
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
    bool oob=pos.x<uBoundsMin.x||pos.x>uBoundsMax.x||pos.y<uBoundsMin.y||pos.y>uBoundsMax.y||pos.z<uBoundsMin.z||pos.z>uBoundsMax.z;
    if(life<=0.0||oob){
        uint slot=atomicAdd(freeCount,1);
        if(slot<uint(uFrameParams.y))freeIndices[slot]=idx;
        atomicAdd(aliveCount,1u);
        if(p.extra.z>0.5){
            uint emId=uint(p.extra.y);
            if(emId<32u){
                uint old=atomicAdd(emitterAlive[emId],0xFFFFFFFFu);
                if(old==0u)atomicAdd(emitterAlive[emId],1u);
            }
            p.extra.z=0.0;
        }
        p.velLife.w=0.0; p.rotation.z=0.0;
    } else {
        p.posSize=vec4(pos,size); p.velLife=vec4(vel,life);
        p.rotation=vec4(roll,pitch,initLife,rollVel);
        p.angVel.x=pitchVel; p.angVel.z=shapeParam; p.angVel.w=yawVel;
    }
    particles[idx]=p;
}
)GLSL";

// === Compute Shader: 粒子发射 (v2: 3D旋转初始化) ===
static const char* kCS_Emit = R"GLSL(#version 430 core
layout(local_size_x=64) in;
struct Particle{vec4 posSize,velLife,rotation,angVel,typeColor,extra;};
layout(std430,binding=0) buffer ParticleBuffer{Particle particles[];};
layout(std430,binding=1) buffer FreeList{uint freeIndices[];};
layout(std430,binding=2) buffer Counters{uint freeCount;uint aliveCount;uint emitterAlive[32];};
struct EmitterGPU{vec4 posShape,sizeDir,velParams,typeParams,lifeParams,emitParams,extraParams,dirCone;};
layout(std140) uniform EmitUniform{uint uEmitterCount,uMaxParticles,uAliveLimit,uTimeSeed;};
layout(std430,binding=3) readonly buffer EmitterBuffer{EmitterGPU emitters[];};
uint rngState;
uint xs(){rngState^=rngState<<13;rngState^=rngState>>17;rngState^=rngState<<5;return rngState;}
float rnd(){return float(xs())/4294967296.0;}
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
    uint prevFree=atomicAdd(freeCount,0xFFFFFFFFu); // 原子递减
    if(prevFree==0u||prevFree>uMaxParticles){
        atomicAdd(freeCount,1u);
        if(emMax>0u)atomicAdd(emitterAlive[em],0xFFFFFFFFu);
        return;
    }
    uint pi=freeIndices[prevFree-1u];
    if(pi>=uMaxParticles){
        atomicAdd(freeCount,1u);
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
    // 初始寿命随机化: 首批粒子在不同时间死亡, 避免集中涌现/集中消亡
    // emitParams.w用作"是否初始填充阶段"标志(CPU端设置)
    // 0=正常发射(完整寿命), 1=初始填充(寿命在[lifeMin, life]内随机)
    if(e.emitParams.w>0.5){
        float lifeMin=life*0.1;
        initLife=lifeMin+rnd()*(life-lifeMin);
        life=initLife;
    }
    float psize=e.lifeParams.z+(rnd()-0.5)*2.0*e.lifeParams.w;
    uint pt=uint(e.typeParams.x);
    float shapeParam=0.0, irv=0.0, ipv=0.0, iyv=0.0;
    float initPitch=0.0;
    // shapeParam编码: angVel.z
    // 对于叶子/花瓣: shapeParam = aspect ratio (length/width ratio, <1=长条, >1=宽圆)
    // texIdx先计算(需要用于形状参数)
    // Leaf有10种(0-9), Petal有12种(0-11), 其余10种(0-9)
    float numVariants = (pt==0u) ? 10.0 : (pt==1u) ? 12.0 : 10.0;
    // typeBase从CPU端传入(e.extraParams.w = tp.textureIndex = TEX_xxx_BASE)
    // 不再在shader中硬编码, 避免删/增粒子类型时遗漏
    float typeBase = e.extraParams.w;
    float texIdx;
    // extraParams.z: CPU端设置 — 1=锁定变体(textureIndex>=0), 0=随机选择
    if (e.extraParams.z > 0.5) {
        // 锁定变体: 使用精确值
        texIdx = e.typeParams.y;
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
        case 5: shapeParam=0.0; iyv=(rnd()-0.5)*1.0; break; // Firefly: 圆形发光billboard
        case 6: shapeParam=0.9; initPitch=rnd()*3.14159; irv=(rnd()-0.5)*1.0; break; // Snow: 扁平mesh
        case 7: shapeParam=0.0; break;                  // Rain: 条状billboard
        case 8: shapeParam=0.2; initPitch=rnd()*3.14159; break; // Hail: 扁平mesh
        case 9: shapeParam=0.0; break;                  // Lightning: 条状billboard
        case 10: shapeParam=0.0; irv=(rnd()-0.5)*0.3; break;  // Fire: 体积billboard
        case 11: shapeParam=0.0; irv=(rnd()-0.5)*0.2; break;  // Steam: 体积billboard
        case 12: shapeParam=0.0; irv=(rnd()-0.5)*0.15; break; // Smoke: 体积billboard
        case 13: shapeParam=0.0; irv=(rnd()-0.5)*8.0; break;  // Firework: 点状billboard
        case 14: shapeParam=0.75+rnd()*0.7; break; // Splash: 撞击强度
        case 15: shapeParam=0.65+rnd()*0.55; break; // Ripple: 扩散强度
    }
    // 体积天气: 严格限制冲向镜头的 Z 速度/尺寸 (防遮蔽+掉帧)
    bool isVolType = (pt>=6u && pt<=12u) || pt==14u || pt==15u;
    if(isVolType){
        vel.z = clamp(vel.z + (rnd()-0.5)*sp*0.04, -18.0, 18.0);
        if(pt==7u) psize = clamp(psize, 4.0, 16.0);
        else if(pt==10u) psize = clamp(psize, 18.0, 72.0);
        else if(pt==11u || pt==12u) psize = clamp(psize, 140.0, 280.0); // ~256 大团, 少数量
        else if(pt==14u) psize = clamp(psize, 36.0, 88.0);
        else if(pt==15u) psize = clamp(psize, 42.0, 100.0);
        else if(pt==9u) psize = clamp(psize, 80.0, 200.0);
        else if(pt==8u) psize = clamp(psize, 8.0, 36.0);
        else psize = clamp(psize, 6.0, 36.0);
        if(pt==10u) life = min(life, 1.8);
        if(pt==11u || pt==12u) life = min(life, 1.6); // 短寿命, 生消靠 FS
        if(pt==7u) life = min(life, 2.8);
        if(pt==9u) life = min(life, 0.35);
        // 烟/雾: 质量0 → 发射后几乎不横向乱晃, 仅缓缓上升
        if(pt==11u || pt==12u){
            vel.x *= 0.15; vel.z = 0.0;
            vel.y = max(abs(vel.y), 6.0) * 0.35;
        }
        initLife = life;
    } else {
        vel.z += (rnd()-0.5)*sp*0.3;
    }
    Particle p;
    p.posSize=vec4(pos,psize); p.velLife=vec4(vel,life);
    p.rotation=vec4(rnd()*6.2832,initPitch,life,irv); // pitch: 扁平粒子随机倾角, billboard类型=0
    p.angVel=vec4(ipv,rnd()*1000.0,shapeParam,iyv);  // w=初始yawVel
    p.typeColor=vec4(e.typeParams.x,texIdx,e.typeParams.z,e.typeParams.w);
    float phaseW = 0.0;
    if(uint(e.typeParams.x)==14u) phaseW = 1.0; // Splash
    if(uint(e.typeParams.x)==15u) phaseW = 2.0; // Ripple
    p.extra=vec4(e.sizeDir.w,float(em),1.0,phaseW); // x=alpha, y=发射器索引, z=1已计入配额, w=水花/水波相位
    particles[pi]=p;
}
)GLSL";

// === 渲染VS: 3D billboard + 翻转效果 ===
static const char* kVS_Particle = R"GLSL(#version 430 core
layout(std430, binding=0) readonly buffer ParticleBuffer{ float particleData[]; };
vec2 qo[4]=vec2[4](vec2(-0.5,-0.5),vec2(0.5,-0.5),vec2(0.5,0.5),vec2(-0.5,0.5));
vec2 qu[4]=vec2[4](vec2(0,0),vec2(1,0),vec2(1,1),vec2(0,1));
uniform vec2 uScreenSize;
uniform int uSkipMeshTypes;
uniform float uTime;
out vec2 vUV; out vec4 vColor; flat out int vTexIdx;
out float vLifeRatio; out float vGlow; out float vFlipScale;
out float vBlink;
out float vSeed;
out float vSplash;
flat out uint vType;
flat out int vAtlasColor; // 1=随机模型: 用贴图色, 禁止伪青色哨兵
vec3 typeClassicRGB(uint type){
    if(type==4u) return vec3(1.00, 0.72, 0.12); // 火星橙黄
    if(type==5u) return vec3(0.65, 1.00, 0.22); // 萤火虫黄绿
    if(type==6u) return vec3(0.96, 0.97, 0.98); // 雪白
    if(type==7u) return vec3(0.90, 0.92, 0.94); // 近无色水
    if(type==8u) return vec3(0.93, 0.94, 0.95);
    if(type==9u) return vec3(1.00, 0.97, 0.88); // 暖白电
    if(type==10u) return vec3(1.00, 0.42, 0.06); // 火橙
    if(type==11u) return vec3(0.94, 0.94, 0.93); // 暖白汽
    if(type==12u) return vec3(0.22, 0.20, 0.18); // 暖灰烟
    if(type==13u) return vec3(1.00, 0.32, 0.08); // 烟花
    if(type==14u) return vec3(0.22, 0.42, 0.58); // 水花青玻璃
    if(type==15u) return vec3(0.18, 0.38, 0.54); // 水波青玻璃
    if(type==0u) return vec3(0.35, 0.55, 0.12);
    if(type==1u) return vec3(0.95, 0.45, 0.55);
    return vec3(1.0);
}
void main(){
    int pi=gl_InstanceID, vi=gl_VertexID;
    int base=pi*24;
    vec3 pos=vec3(particleData[base+0],particleData[base+1],particleData[base+2]);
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

    if(life<=0.0){gl_Position=vec4(0,-10,1,1);vUV=vec2(0);vColor=vec4(0);vTexIdx=0;vLifeRatio=0;vGlow=0;vFlipScale=1;vBlink=1.0;vType=99u;vAtlasColor=0;return;}
    uint type=uint(typeF);
    vType=type;
    vAtlasColor=0;
    // 禁止billboard: 叶/瓣/纸 + 天气/体积全部走真3D mesh (VS+FS+CS)
    if(type<=3u || (type>=6u && type<=12u) || type==14u || type==15u){
        gl_Position=vec4(0,-10,1,1);vUV=vec2(0);vColor=vec4(0);vTexIdx=0;vLifeRatio=0;vGlow=0;vFlipScale=1;vBlink=1.0;return;
    }
    // uSkipMeshTypes==2: 只渲染发光类型(Spark=4/Firefly=5/Lightning=9/Fire=10/Firework=13)
    if(uSkipMeshTypes==2 && !(type==4u||type==5u||type==9u||type==10u||type==13u)){
        gl_Position=vec4(0,-10,1,1);vUV=vec2(0);vColor=vec4(0);vTexIdx=0;vLifeRatio=0;vGlow=0;vFlipScale=1;vBlink=1.0;return;
    }
    if(uSkipMeshTypes!=2 && (type==4u||type==5u||type==9u||type==10u||type==13u)){
        gl_Position=vec4(0,-10,1,1);vUV=vec2(0);vColor=vec4(0);vTexIdx=0;vLifeRatio=0;vGlow=0;vFlipScale=1;vBlink=1.0;return;
    }
    float depthF=1.0+pos.z*0.001;
    float screenScale = uScreenSize.y / 1080.0;
    float rs=max(size,2.0)*depthF*screenScale;
    // 体积云/雾/火: 放大 billboard 以容纳球体体积域
    if(type==10u||type==11u||type==12u) rs *= 2.35;
    // 闪电/雨水花/水波/雪晶: 放大覆盖范围
    if(type==9u) rs *= 2.2;
    if(type==6u) rs *= 1.85;
    if(type==8u) rs *= 1.55;
    if(type==7u && vSplash > 0.5) rs *= 2.4;
    if(type==14u) rs *= 2.3;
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
    // 闪电: 竖长 ribbon (禁止方形 glow blob)
    if(type==9u){
        rot = vec2(off.x * 0.42, off.y * 1.85);
    }
    vec2 po=rot*vec2(rs,rs*flipSY);
    vec2 ndc=(pos.xy+po)/(uScreenSize*0.5);
    float depthNDC=clamp(pos.z*0.0005,0.0,0.99);
    gl_Position=vec4(ndc,depthNDC*2.0-1.0,1.0);
    vUV=qu[vi];
    vLifeRatio=life/max(initLife,0.001); vFlipScale=flipS;
    if(hue < 0.0){
        // 随机模型: 经典色 + 标记用贴图色 (绝不用 (-1,1,1) 伪青蓝!)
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
    else if(type==9u)sat=0.10; else if(type==10u)sat=0.95; else if(type==11u)sat=0.04;
    else if(type==12u)sat=0.08; else if(type==13u)sat=0.95;
    if(satOverride > 0.001) sat = satOverride;
    float h=hue/360.0;
    float C=(1.0-abs(2.0*lit-1.0))*sat;
    float X=C*(1.0-abs(mod(h*6.0,2.0)-1.0));
    float M=lit-C*0.5;
    vec3 rgb;
    if(h<1.0/6.0)rgb=vec3(C,X,0);else if(h<2.0/6.0)rgb=vec3(X,C,0);
    else if(h<3.0/6.0)rgb=vec3(0,C,X);else if(h<4.0/6.0)rgb=vec3(0,X,C);
    else if(h<5.0/6.0)rgb=vec3(X,0,C);else rgb=vec3(C,0,X);
    rgb+=M;
    vColor=vec4(rgb*(1.0+lit*0.5),alpha);
    }
    vTexIdx=int(texIdxF);
    vGlow=0.0;
    if(type==4u||type==5u)vGlow=1.0;else if(type==9u)vGlow=2.0;
    else if(type==10u)vGlow=0.8;else if(type==13u)vGlow=1.5;
    float blinkFreq = 0.0;
    if(type==4u) blinkFreq=3.0;
    else if(type==5u) blinkFreq=1.5;
    else if(type==9u) blinkFreq=12.0;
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
static const char* kFS_Particle = R"GLSL(#version 430 core
in vec2 vUV; in vec4 vColor; flat in int vTexIdx;
in float vLifeRatio; in float vGlow; in float vFlipScale;
in float vBlink;
in float vSeed;
in float vSplash;
flat in uint vType;
flat in int vAtlasColor;
uniform sampler2D uTextureAtlas;
uniform vec4 uAtlasUVs[256]; uniform int uAtlasCount;
uniform float uTime;
uniform vec4 uTypeVfx[16]; // per-type A/B/C
out vec4 fragColor;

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
    float fres = pow(clamp(1.0 - abs(p.y)*0.55, 0.0, 1.0), 3.5);
    float rimEdge = exp(-pow(abs(rad - crownR)*22.0, 2.0)) * fade;
    // billboard 兜底: 深色玻璃体 + 极稀刀口 (禁止 tipHi 刷白面片)
    float spec = (pow(tipHi, 4.5)*0.55 + pow(rimEdge, 5.0)*fres*0.8);
    vec3 body = vec3(0.05,0.12,0.20)*(0.55+0.45*fres);
    float bodyA = clamp(aAcc*0.28, 0.0, 0.42) * vColor.a * smoothstep(0.0, 0.05, vLifeRatio);
    float specA = clamp(spec, 0.0, 0.28) * vColor.a;
    float outA = clamp(bodyA + specA, 0.0, 0.55);
    rgb = body*bodyA + vec3(0.9,0.95,1.0)*specA;
    alpha = outA;
}

// ---- 水波: 软高斯环兜底 (中等带宽抗锯齿) ----
void renderRipple(inout vec3 rgb, inout float alpha, float va, float vb, float vc){
    vec2 p = vUV * 2.0 - 1.0;
    float t = clamp(1.0 - vLifeRatio, 0.0, 1.0);
    float fade = (1.0 - t);
    fade = fade * fade * (3.0 - 2.0 * fade);
    float rad = length(p);
    float aAcc = 0.0;
    float crest = 0.0;
    int rings = 2 + int(clamp(va * 2.0, 0.0, 2.0));
    for(int k=0;k<3;k++){
        if(k >= rings) break;
        float kk = float(k);
        float ringR = 0.08 + t * (0.48 + 0.38*vc + kk*0.13);
        float softW = 5.5 + 4.0 * vb;
        float dR = rad - ringR;
        float w = exp(-pow(dR * softW, 2.0)) * fade * exp(-kk * 0.4);
        aAcc += w;
        crest += exp(-pow(dR * (softW * 1.7), 2.0)) * fade * exp(-kk * 0.4);
    }
    float hollow = smoothstep(0.02, 0.12 + 0.08*t, rad);
    aAcc *= hollow;
    crest *= hollow;
    float fres = pow(clamp(1.0 - abs(p.y)*0.4, 0.0, 1.0), 3.5);
    float spec = pow(clamp(crest, 0.0, 1.0), 5.5) * fres * 0.80;
    vec3 body = vec3(0.05,0.12,0.20)*(0.5+0.5*fres);
    float bodyA = clamp(aAcc*0.28, 0.0, 0.40) * vColor.a * smoothstep(0.0, 0.04, vLifeRatio);
    float specA = clamp(spec, 0.0, 0.20) * vColor.a;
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
    vec3 water = mix(vec3(0.91,0.93,0.95), tintCol(), vAtlasColor!=0 ? 0.15 : 0.4);
    vec3 col = water * dens;
    col += hl * vec3(1.0) * 0.95;
    col += rim * water * 0.4;
    float a = dens * dens * vColor.a * smoothstep(0.0, 0.05, vLifeRatio);
    rgb = col;
    alpha = clamp(a, 0.0, 1.0);
}

// ---- 雪晶: 六臂晶体 + 侧枝 + 闪光 (纯程序化) ----
void renderSnowFlake(inout vec3 rgb, inout float alpha){
    vec2 p = vUV * 2.0 - 1.0;
    float va = uTypeVfx[6].x, vb = uTypeVfx[6].y, vc = uTypeVfx[6].z;
    float r = length(p);
    if(r > 1.0){ alpha=0.0; return; }
    float ang = atan(p.y, p.x);
    float arms = 0.0;
    for(int i=0;i<6;i++){
        float a0 = float(i) * 1.0471976 + vSeed * 0.017;
        float d = abs(sin(ang - a0));
        arms += exp(-d * d * (55.0 + 40.0 * va)) * exp(-r * 2.1);
        // 侧枝 (Koch-ish)
        float d2 = abs(sin((ang - a0)*3.0));
        arms += 0.45 * exp(-d2*d2*(80.0+30.0*vc)) * exp(-r*3.2) * smoothstep(0.12,0.62,r);
        float d3 = abs(sin((ang - a0)*6.0));
        arms += 0.22 * exp(-d3*d3*120.0) * exp(-r*4.0) * smoothstep(0.25,0.7,r);
    }
    float core = exp(-r * r * (8.0 + 6.0 * va));
    float hex = exp(-abs(cos(ang*3.0))*12.0) * exp(-r*2.5) * 0.35;
    float n = fbm3(vec3(p * 5.0, vSeed * 0.01 + uTime * 0.35)) * 0.5 + 0.5;
    float sparkle = pow(n, 7.0) * (0.4 + 0.9*vb) * (0.5 + 0.5 * sin(uTime * 11.0 + vSeed));
    float dens = clamp(core * 0.85 + arms * 1.15 + hex + sparkle, 0.0, 1.0) * (1.0 - smoothstep(0.78, 1.0, r));
    vec3 col = mix(vec3(0.97,0.98,0.99), tintCol(), 0.18);
    col += sparkle * vec3(1.0);
    rgb = col * dens;
    alpha = dens * vColor.a * smoothstep(0.0, 0.1, vLifeRatio);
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
    vec3 ice = mix(vec3(0.93,0.94,0.96), tintCol(), 0.2);
    rgb = ice * dens + hl * vec3(1.0) * 0.6 * vb;
    alpha = dens * vColor.a * smoothstep(0.0, 0.08, vLifeRatio);
}

// ---- 闪电: 纯 SDF 折线主弧 + 分叉电晕 (禁止贴图) ----
void renderLightning(inout vec3 rgb, inout float alpha){
    vec2 p = vUV * 2.0 - 1.0;
    float va = uTypeVfx[9].x, vb = uTypeVfx[9].y, vc = uTypeVfx[9].z;
    float jag = 0.18 + 0.45 * vb;
    float thick = 0.010 + 0.032 * va;
    float dMain = 1e5;
    vec2 a = vec2(0.0, 0.98);
    for(int i=0;i<10;i++){
        float fi = float(i+1);
        float h = fract(sin((vSeed + fi*19.7)*0.013)*43758.5453);
        float h2 = fract(sin((vSeed + fi*47.1)*0.029)*24634.123);
        vec2 b = vec2((h-0.5)*2.0*jag*(0.18+0.55*fi/10.0), 0.98 - fi*(1.96/10.0));
        b.x += sin(uTime*62.0 + h2*6.28)*0.02*vb;
        dMain = min(dMain, sdSegment2(p, a, b));
        a = b;
    }
    float dBranch = 1e5;
    for(int i=0;i<5;i++){
        float fi = float(i);
        float h = fract(sin((vSeed + 100.0 + fi*31.3)*0.017)*43758.5453);
        float y0 = 0.62 - fi*0.26;
        vec2 ba = vec2((h-0.5)*jag*0.35, y0);
        vec2 bb = ba + vec2(sign(h-0.5)*(0.16+0.22*vc), -0.30-0.18*h);
        dBranch = min(dBranch, sdSegment2(p, ba, bb));
        vec2 bc = bb + vec2(sign(h-0.5)*(-0.08), -0.16);
        dBranch = min(dBranch, sdSegment2(p, bb, bc));
    }
    float core = exp(-dMain*dMain/(thick*thick*0.18));
    float glow = exp(-dMain/(thick*4.2)) * 0.45;
    float br = exp(-dBranch*dBranch/(thick*thick*0.45)) * vc * 0.75;
    float flash = 0.55 + 0.45 * vBlink;
    float bolt = core + br * 0.7;
    float corona = glow + br * 0.22;
    // 裁掉过宽电晕尾巴, 保持竖条轮廓
    float xClip = 1.0 - smoothstep(0.35, 0.72, abs(p.x));
    bolt *= xClip; corona *= xClip;
    vec3 coreCol = mix(vec3(1.0, 0.98, 0.92), tintCol(), vAtlasColor!=0 ? 0.1 : 0.25);
    vec3 glowCol = mix(vec3(0.96, 0.92, 0.82), tintCol(), 0.2);
    rgb = coreCol * bolt * 3.0 * flash + glowCol * corona * flash;
    alpha = clamp((bolt * 1.4 + corona * 0.55) * flash, 0.0, 1.0) * vColor.a
          * smoothstep(0.0, 0.03, vLifeRatio);
}

// ---- 体积火/汽/烟: 纯 FBM 射线步进 (禁止 2D 贴图遮罩) ----
void volumetricRaymarch(inout vec3 rgb, inout float alpha){
    vec2 p = vUV * 2.0 - 1.0;
    if(vFlipScale<0.0) p.x = -p.x;

    // 火: 竖长柱; 汽/烟: 近椭球
    vec3 scale = (vType==10u) ? vec3(1.55, 0.48, 1.55) :
                 (vType==11u) ? vec3(1.05, 0.85, 1.05) : vec3(1.15, 0.88, 1.15);
    vec2 pe = p * scale.xy;
    float rr = length(pe);
    if(rr > 1.08){ alpha=0.0; return; }
    float zHalf = sqrt(max(0.0, 1.0 - min(rr*rr, 1.0)));
    vec3 seedOff = vec3(fract(vSeed*0.013)*50.0, fract(vSeed*0.029)*50.0, fract(vSeed*0.071)*50.0);
    float lifeFade = smoothstep(0.0,0.07,vLifeRatio)*smoothstep(0.0,0.18,1.0-vLifeRatio*0.08);
    if(vType==11u||vType==12u){
        float softOut=smoothstep(0.0,0.55,vLifeRatio);
        softOut=softOut*softOut*(3.0-2.0*softOut);
        lifeFade=smoothstep(0.0,0.12,vLifeRatio)*softOut;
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
    vec3 userTint = tintCol();

    for(int i=0;i<STEPS;i++){
        if(transm < 0.008) break;
        float shell = 1.0 - length(vec3(pos.x*scale.x, pos.y*scale.y, pos.z*scale.z));
        shell = clamp(shell, 0.0, 1.0);
        shell = shell*shell*(3.0-2.0*shell);
        if(shell < 0.001){ pos.z -= stepLen; continue; }

        float dens = 0.0;
        vec3 emit = vec3(0.0);
        float absorb = 0.0;
        vec3 albedo = vec3(1.0);

        if(vType==10u){
            float fInt = 0.7 + 1.15 * uTypeVfx[10].x;
            float fTurb = 0.5 + 1.5 * uTypeVfx[10].y;
            float fHeat = 0.6 + 1.0 * uTypeVfx[10].z;
            vec3 np = vec3(pos.x*2.8, pos.y*1.85 - tAnim*2.8, pos.z*2.8) + seedOff*0.04;
            np = domainWarp(np, 0.65 * fTurb);
            float n = fbm3(np)*0.5+0.5;
            float nFine = perlin3D(np*3.2+9.0)*0.5+0.5;
            float rad = pos.x*pos.x + pos.z*pos.z;
            // 上升火柱 + 底部宽顶部尖
            float taper = mix(1.8, 6.5, clamp(0.35+0.65*pos.y,0.0,1.0));
            float pillar = exp(-rad * taper);
            pillar *= (1.0 - smoothstep(-0.25, 1.05, pos.y));
            // 底部燃料盘
            float base = exp(-(pos.x*pos.x+pos.z*pos.z)*3.5) * exp(-abs(pos.y+0.55)*4.0);
            dens = shell * (pillar * pow(smoothstep(0.12, 0.82, n), 1.45) * (0.45+0.55*nFine) * fTurb + base*0.55);
            dens = max(dens, 0.0);
            float temp = clamp(dens * (0.9 + 0.85*(0.15 - pos.y)) * fHeat * (0.5+0.65*nFine), 0.0, 1.0);
            vec3 bb = blackbodyApprox(temp);
            emit = bb * dens * 5.0 * fInt;
            if(vAtlasColor==0) emit *= mix(vec3(1.0), userTint, 0.2);
            absorb = dens * 1.35;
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
            albedo = mix(vec3(0.90,0.92,0.94), userTint, vAtlasColor!=0 ? 0.08 : 0.2);
            emit = albedo * dens * 1.35;
            absorb = dens * mix(0.40, 0.90, uTypeVfx[11].y);
        } else {
            // 烟: +浓度/对比, 保持暗
            float smD = 1.3 + 2.7 * uTypeVfx[12].x;
            float smDark = uTypeVfx[12].y;
            float eCtrl = clamp(uTypeVfx[12].z, 0.0, 1.0);
            float eRate = eCtrl * eCtrl * 0.02;
            vec3 np = vec3(pos.x*1.85, pos.y*1.35 - tAnim*0.38*eRate, pos.z*1.85) + seedOff*0.05;
            np = domainWarp(np, 0.5*max(eRate*20.0, 0.05));
            float n = fbm3(np)*0.5+0.5;
            float n2 = perlin3D(np*2.5+11.0)*0.5+0.5;
            dens = shell * pow(smoothstep(0.10, 0.70, n), 0.95) * (0.5+0.5*n2) * smD * 1.6;
            vec3 dark = mix(vec3(0.28,0.26,0.24), vec3(0.08,0.07,0.06), smDark);
            albedo = mix(dark, userTint, vAtlasColor!=0 ? 0.10 : 0.20);
            emit = albedo * dens * 1.2;
            absorb = dens * (2.4 + 1.6 * smDark);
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
                shadow *= exp(-sd * lStep * (vType==12u ? 3.8 : (vType==10u ? 1.7 : 2.2)));
            }
        }

        float phase = (vType==11u) ? 0.95 : ((vType==10u) ? 0.5 : 0.7);
        float ambient = (vType==12u) ? 0.08 : 0.22;
        if(vType!=10u){
            emit = albedo * dens * (ambient + shadow * phase);
        } else {
            emit *= (0.5 + 0.6 * shadow);
        }

        float stepAbsorb = absorb * stepLen * 2.9;
        float stepTrans = exp(-stepAbsorb);
        accum += transm * emit * stepLen * (vType==10u ? 3.2 : 2.5);
        transm *= stepTrans;
        pos.z -= stepLen;
    }

    float a = (1.0 - transm) * vColor.a * lifeFade;
    if(vType==10u){
        a = clamp(dot(accum, vec3(0.299,0.587,0.114)) * 0.85 * vColor.a * lifeFade, 0.0, 1.8);
        rgb = accum * lifeFade;
    } else {
        rgb = accum * lifeFade;
        a = clamp(a, 0.0, 1.0);
    }
    alpha = a;
}

void main(){
    if(vLifeRatio<=0.0) discard;

    // 天气/体积: 全部纯 GPU 程序化, 禁止 sampleAtlas
    if(vType==6u || vType==7u || vType==8u || vType==9u || vType==10u || vType==11u || vType==12u || vType==14u || vType==15u){
        vec3 rgb; float a;
        if(vType==7u) renderRain(rgb, a);
        else if(vType==14u) renderSplash(rgb, a, uTypeVfx[14].x, uTypeVfx[14].y, uTypeVfx[14].z);
        else if(vType==15u) renderRipple(rgb, a, uTypeVfx[15].x, uTypeVfx[15].y, uTypeVfx[15].z);
        else if(vType==6u) renderSnowFlake(rgb, a);
        else if(vType==8u) renderHail(rgb, a);
        else if(vType==9u) renderLightning(rgb, a);
        else volumetricRaymarch(rgb, a);
        if(a < 0.004) discard;
        fragColor = vec4(rgb, a);
        return;
    }

    vec4 tc = sampleAtlas(vUV);
    float lifeAlpha=smoothstep(0.0,0.1,vLifeRatio);
    float a=tc.a*vColor.a*lifeAlpha;
    if(a<0.005) discard;
    vec3 col;
    if(vGlow>0.0){
        // 火星/萤火虫/烟花: 随机模型必须用贴图色, 禁止 vColor 染色成青蓝
        if(vAtlasColor != 0){
            col = tc.rgb;
            col *= (0.45 + vBlink * 0.55);
            col += tc.rgb * vGlow * 0.35;
        } else {
            float texLum = dot(tc.rgb, vec3(0.299, 0.587, 0.114));
            col = tintCol() * texLum;
            col = mix(col, col * tc.rgb * 1.5, 0.25);
            col *= (0.5 + vBlink * 0.5);
            col += tintCol() * vGlow * 0.3;
        }
    } else {
        if(vAtlasColor != 0){
            col = tc.rgb;
        } else if(vType==1u){
            col = tc.rgb;
            col = mix(col, col * tintCol() * 1.5, 0.25);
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
static const char* kVS_ParticleMesh = R"GLSL(#version 430 core
layout(std430,binding=0) readonly buffer ParticleBuffer{ float particleData[]; };
layout(std430,binding=4) readonly buffer MeshData{vec4 meshVerts[];};
layout(std430,binding=5) readonly buffer MeshInfo{ivec4 meshInfo[16];};
uniform vec2 uScreenSize;
uniform int uCurrentType;
uniform float uTime;
out vec2 vUV; out vec4 vColor; flat out int vTexIdx;
out float vLifeRatio; out float vGlow; out float vLight; out float vRim;
out float vBlink;
flat out uint vType;
flat out int vAtlasColor;
out vec3 vLocalPos;
out float vSplash;
out vec3 vVel;          // 物理速度 → 体积平流
out float vSeed;
out float vAge;         // 1-lifeRatio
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
if(type==11u)return vec3(0.92,0.93,0.92);
if(type==12u)return vec3(0.25,0.24,0.22);
if(type==14u)return vec3(0.22,0.42,0.58);
if(type==15u)return vec3(0.18,0.38,0.54);
return vec3(1.0);
}
vec3 hash33(vec3 p){p=vec3(dot(p,vec3(127.1,311.7,74.7)),dot(p,vec3(269.5,183.3,246.1)),dot(p,vec3(113.5,271.9,124.6)));return -1.0+2.0*fract(sin(p)*43758.5453123);}
float perlin3D(vec3 p){vec3 i=floor(p),f=fract(p);vec3 u=f*f*(3.0-2.0*f);return mix(mix(mix(dot(hash33(i),f),dot(hash33(i+vec3(1,0,0)),f-vec3(1,0,0)),u.x),mix(dot(hash33(i+vec3(0,1,0)),f-vec3(0,1,0)),dot(hash33(i+vec3(1,1,0)),f-vec3(1,1,0)),u.x),u.y),mix(mix(dot(hash33(i+vec3(0,0,1)),f-vec3(0,0,1)),dot(hash33(i+vec3(1,0,1)),f-vec3(1,0,1)),u.x),mix(dot(hash33(i+vec3(0,1,1)),f-vec3(0,1,1)),dot(hash33(i+vec3(1,1,1)),f-vec3(1,1,1)),u.x),u.y),u.z);}
void main(){
int pi=gl_InstanceID;
int base=pi*24;
float typeF=particleData[base+16];
float life=particleData[base+7];
float initLife=particleData[base+10];
vLocalPos=vec3(0); vSplash=0.0;
if(life<=0.0||int(typeF)!=uCurrentType){
gl_Position=vec4(0,-10,1,1);vUV=vec2(0);vColor=vec4(0);vTexIdx=0;vLifeRatio=0;vGlow=0;vLight=0;vRim=0;vBlink=1.0;vType=99u;vAtlasColor=0;vVel=vec3(0);vSeed=0.0;vAge=0.0;vImpact=vec2(0);vImpactStr=0.0;return;
}
int ti=clamp(uCurrentType,0,15);
int sv=meshInfo[ti].x,nv=meshInfo[ti].y;
if(nv<=0){gl_Position=vec4(0,-10,1,1);vBlink=1.0;return;}
    int vi=gl_VertexID;
    vec4 d0=meshVerts[(sv+vi)*2];
    vec4 d1=meshVerts[(sv+vi)*2+1];
    vec3 mpos=d0.xyz; vec2 muv=vec2(d0.w,d1.x); vec3 mnor=d1.yzw;
    vec3 pos=vec3(particleData[base+0],particleData[base+1],particleData[base+2]);
    float size=particleData[base+3];
    float roll=particleData[base+8],pitch=particleData[base+9];
    float shapeParam=particleData[base+14]; // angVel.z = aspect ratio or flatness
    float seed=particleData[base+13];       // angVel.y = seed
    vLifeRatio=life/initLife;
    // === Per-particle shape deformation ===
    uint type=uint(typeF);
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

    // ===== 体积粒子: 单位盒仅作 raymarch 包围盒, 外观完全由物理驱动密度场 =====
    float splashW = particleData[base+23];
    vec3 pVel = vec3(particleData[base+4], particleData[base+5], particleData[base+6]);
    float impactStr = shapeParam;
    vec2 impactDir = vec2(particleData[base+12], particleData[base+15]); // pitchVel, yawVel 复用为撞击方向
    if(type==6u||type==7u||type==8u||type==9u||type==10u||type==11u||type==12u||type==14u||type==15u){
        vec3 ext = vec3(1.0);
        float vlen = length(pVel.xy);
        float ageLoc = clamp(1.0 - vLifeRatio, 0.0, 1.0);
        if(type==7u && splashW < 0.5){
            // 雨丝: mesh 必须是宽松 AABB (禁止极细盒破坏 raymarch 归一化)
            // 细丝外形 100% 由 FS dens 决定
            float stretch = 1.55 + clamp(vlen/200.0, 0.0, 1.6);
            ext = vec3(0.42, stretch, 0.42);
        } else if(type==7u && splashW < 1.5){
            // 雨落地微水花 AABB
            float s = 0.55 + 0.12*clamp(impactStr,0.0,1.0);
            ext = vec3(s, 0.7 + 0.2*ageLoc, s*0.7);
            pitch = 0.0; roll = 0.0;
        } else if(type==7u){
            float s = 0.65 + 0.2*ageLoc;
            ext = vec3(s, 0.28, s);
            pitch = 0.0; roll = 0.0;
        } else if(type==14u){
            // 独立水花: XZ 铺开 + Y 抬高容纳水柱/飞珠
            float s = 1.25 + 0.40*ageLoc;
            ext = vec3(s*1.35, s*1.55, s*1.35);
            pitch = 0.0; roll = 0.0;
        } else if(type==15u){
            // 独立水波: 面朝相机的圆盘 (XY 大, Z 薄)
            float s = 1.55 + 0.75*ageLoc;
            ext = vec3(s, s * 0.92, 0.38 + 0.08*ageLoc);
            pitch = 0.0; roll = 0.0;
        } else if(type==9u){
            // 宽辉光域包细核 — Niagara 电弧需要横向空间
            ext = vec3(1.15, 2.5, 1.15);
            pitch = 0.0; roll = 0.0;
        } else if(type==10u){
            float rise = clamp(max(pVel.y,0.0)/140.0, 0.0, 1.2);
            // 略不规则竖长域 (非正圆柱桶)
            ext = vec3(0.7+0.2*ageLoc, 1.9+0.45*rise, 0.65+0.18*ageLoc);
            pitch = 0.0; roll = 0.0;
        } else if(type==11u){
            float billow = 0.35*ageLoc;
            // 包围盒随尺寸走, 勿再叠乘 2× (屏上放大靠 size)
            ext = vec3(1.35+billow, 1.25+billow*0.5, 1.35+billow);
            pitch = 0.0; roll = 0.0;
        } else if(type==12u){
            float billow = 0.4*ageLoc;
            ext = vec3(1.4+billow, 1.3+billow*0.55, 1.4+billow);
            pitch = 0.0; roll = 0.0;
        } else if(type==6u){
            ext = vec3(0.9, 0.7, 0.9); // 近方晶包围盒 (aspect 验收)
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

    float cr=cos(roll),sr=sin(roll),cp=cos(pitch),sp=sin(pitch);
    mat3 mx=mat3(1,0,0,0,cp,-sp,0,sp,cp);
    mat3 mz=mat3(cr,-sr,0,sr,cr,0,0,0,1);
    vec3 rp=mz*mx*mpos; vec3 rn=mz*mx*mnor;
    if(!(type==6u||type==7u||type==8u||type==9u||type==10u||type==11u||type==12u||type==14u||type==15u))
        vLocalPos = mpos;
    vSplash = splashW;
    vVel = pVel;
    vSeed = seed;
    vAge = clamp(1.0 - vLifeRatio, 0.0, 1.0);
    vImpact = length(impactDir) > 0.01 ? normalize(impactDir) : vec2(0.0);
    vImpactStr = impactStr;
    // 体积粒子禁止随 Z 放大冲镜 (旧 depthF 会让靠近镜头的团块遮满屏)
    bool isVol=(type==6u||type==7u||type==8u||type==9u||type==10u||type==11u||type==12u||type==14u||type==15u);
    float dF=isVol ? 1.0 : (1.0+pos.z*0.001);
    float screenScale = uScreenSize.y / 1080.0;
    if(isVol) screenScale = mix(1.0, screenScale, 0.35);
    float sizeMul = 1.0;
    if(type==7u) sizeMul = (splashW >= 0.5) ? 1.15 : 1.15;
    if(type==9u) sizeMul = 1.4;
    if(type==10u) sizeMul = 1.35;
    if(type==11u || type==12u) sizeMul = 2.0; // 屏上尺寸 +100%
    if(type==14u) sizeMul = 1.15;
    if(type==15u) sizeMul = 1.2;
    if(type==6u) sizeMul = 1.2;
    if(type==8u) sizeMul = 1.4;
    if(isVol){
        float cap=64.0;
        if(type==7u){
            if(splashW < 0.5) cap=28.0;
            else if(splashW < 1.5) cap=40.0; // 雨配套可见水花
            else cap=52.0;
        }
        else if(type==9u) cap=160.0;
        else if(type==10u) cap=96.0;
        else if(type==11u||type==12u) cap=480.0; // +100% vs 原 256
        else if(type==15u) cap=130.0;
        else if(type==14u) cap=88.0;
        else if(type==8u) cap=42.0;
        size = min(size * sizeMul, cap);
    } else size *= sizeMul;
    float perspShrink = isVol ? 1.0 : (1.0 - rp.z * 0.03);
    vec2 sp2=pos.xy+rp.xy*size*dF*perspShrink*screenScale;
    // 深度: 粒子世界Z + mesh顶点Z贡献 → 正确的3D深度排序和z-buffer分析
    float meshZContrib = rp.z * size * 0.08;
    float depthNDC=clamp((pos.z + meshZContrib)*0.0005,0.0,0.99);
    gl_Position=vec4(sp2/(uScreenSize*0.5),depthNDC*2.0-1.0,1.0);
vUV=muv; vTexIdx=int(particleData[base+17]);
float hue=particleData[base+18],lit=particleData[base+19];
float alpha=particleData[base+20];
// hue<0: 随机模型 → 贴图经典色 (禁止 (-1,1,1) 伪青蓝)
if(hue < 0.0){
vAtlasColor=1;
vColor=vec4(meshClassicRGB(type),alpha);
}else{
vAtlasColor=0;
// typeColor.z 编码: 整数部分=hue, 小数部分=saturation override
float satOverride = fract(hue);
hue = floor(hue);
float sat=0.8;
if(type==0u)sat=0.7;else if(type==1u)sat=0.8;else if(type==2u)sat=0.22;
else if(type==3u)sat=0.12;else if(type==4u)sat=0.95;else if(type==5u)sat=0.95;
else if(type==6u)sat=0.0;else if(type==7u)sat=0.04;else if(type==8u)sat=0.03;
else if(type==9u)sat=0.10;else if(type==10u)sat=0.95;else if(type==11u)sat=0.04;
else if(type==12u)sat=0.08;else if(type==13u)sat=0.95;
else if(type==14u||type==15u)sat=0.45;
if(satOverride > 0.001) sat = satOverride;
vColor=vec4(hsl2rgb(mod(hue,360.0)/360.0,lit,sat)*(1.0+lit*0.5),alpha);
}
vec3 L=normalize(vec3(0.3,0.4,0.8));
vLight=0.4+max(0.0,dot(rn,L))*0.6;
vRim=pow(1.0-max(0.0,dot(rn,vec3(0,0,1))),3.0)*0.5;
vGlow=0.0;
if(type==4u||type==5u)vGlow=1.0;else if(type==9u)vGlow=2.0;
else if(type==10u)vGlow=0.8;else if(type==13u)vGlow=1.5;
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
static const char* kFS_ParticleMesh = R"GLSL(#version 430 core
in vec2 vUV; in vec4 vColor; flat in int vTexIdx;
in float vLifeRatio; in float vGlow; in float vLight; in float vRim;
in float vBlink;
flat in uint vType;
flat in int vAtlasColor;
in vec3 vLocalPos;
in float vSplash;
in vec3 vVel;
in float vSeed;
in float vAge;
in vec2 vImpact;
in float vImpactStr;
uniform sampler2D uTextureAtlas;
uniform vec4 uAtlasUVs[256]; uniform int uAtlasCount;
uniform float uTime;
uniform vec4 uTypeVfx[16];
uniform vec2 uScreenSize;
uniform sampler2D uSceneTex;
uniform int uHasScene; // 1=可采样背景做真折射
out vec4 fragColor;

vec3 hash33(vec3 p){p=fract(p*vec3(0.1031,0.1030,0.0973));p+=dot(p,p.yxz+19.19);return fract((p.xxy+p.yxx)*p.zyx)*2.0-1.0;}
float perlin3D(vec3 p){
 vec3 i=floor(p),f=fract(p);vec3 u=f*f*(3.0-2.0*f);
 return mix(mix(mix(dot(hash33(i),f),dot(hash33(i+vec3(1,0,0)),f-vec3(1,0,0)),u.x),
 mix(dot(hash33(i+vec3(0,1,0)),f-vec3(0,1,0)),dot(hash33(i+vec3(1,1,0)),f-vec3(1,1,0)),u.x),u.y),
 mix(mix(dot(hash33(i+vec3(0,0,1)),f-vec3(0,0,1)),dot(hash33(i+vec3(1,0,1)),f-vec3(1,0,1)),u.x),
 mix(dot(hash33(i+vec3(0,1,1)),f-vec3(0,1,1)),dot(hash33(i+vec3(1,1,1)),f-vec3(1,1,1)),u.x),u.y),u.z);
}
float fbm3(vec3 p){float v=0.0,a=0.5;for(int i=0;i<4;i++){v+=a*perlin3D(p);p=p*2.11+vec3(1.7,9.2,2.3);a*=0.5;}return v;}
vec3 domainWarp(vec3 p,float s){return p+s*vec3(fbm3(p),fbm3(p+17.1),fbm3(p+31.4));}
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

// 盒壁软衰减 — 密度必须在包围盒边缘归零, 消灭面片剪影
float volSoftBound(vec3 p){
 float b=max(abs(p.x),max(abs(p.y),abs(p.z)));
 return smoothstep(0.92, 0.28, b);
}
float volSoftEllipsoid(vec3 p, vec3 scale){
 float r=length(p*scale);
 return 1.0 - smoothstep(0.12, 0.82, r);
}
vec3 volNoiseP(vec3 p, float seed, vec3 adv, float tSlow){
 float s=fract(seed*0.00137);
 return p*1.4 + vec3(s*17.1, s*31.7, s*9.3) + adv + vec3(0.0, tSlow, 0.0);
}
float volFbm2(vec3 p){
 float n=perlin3D(p)*0.5+0.5;
 return 0.55*n + 0.30*(perlin3D(p*2.03+3.1)*0.5+0.5) + 0.15*(perlin3D(p*4.1+7.7)*0.5+0.5);
}
// 火焰黑体: 深红→橙→黄, 严禁冲白
vec3 fireBody(float t){
 t=clamp(t,0.0,1.0);
 vec3 c=mix(vec3(0.12,0.01,0.0), vec3(0.95,0.18,0.02), smoothstep(0.0,0.35,t));
 c=mix(c, vec3(1.0,0.45,0.04), smoothstep(0.28,0.62,t));
 return mix(c, vec3(1.0,0.78,0.18), smoothstep(0.55,0.92,t));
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
  // 云雾/烟雾: 超长柔和消散 (剩余寿命后半段渐隐), 禁止 death² 突兀掐灭
  float softOut=smoothstep(0.0, 0.55, vLifeRatio);
  softOut=softOut*softOut*(3.0-2.0*softOut); // smoothstep 再 smooth
  float softIn=mix(0.55,1.0,smoothstep(0.0,0.35,age));
  lifeGate=softIn*softOut;
 } else if(type==10u){
  lifeGate*=mix(0.65,1.0,smoothstep(0.0,0.3,age))*death;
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
  emitCol=mix(vec3(0.85,0.88,0.93),vColor.rgb,0.12)*3.0;
  absorb=dens*0.18;
 } else if((type==7u && splash<1.5) || type==14u){
  // 水花: 撞击冠 + 放射溅射珠/水柱 (非玻璃水滴贴片)
  float va=uTypeVfx[14].x, vb=uTypeVfx[14].y, vc=uTypeVfx[14].z;
  if(type!=14u){ va=uTypeVfx[7].x; vb=uTypeVfx[7].y; vc=uTypeVfx[7].z; }
  float t=max(lifeT,0.04);
  float imp=max(clamp(vImpactStr,0.0,2.0), type==14u ? 0.95 : 0.65);
  float scale = (type==14u) ? 1.0 : 0.50;
  vec2 bias=vImpact*(0.10+0.14*imp)*scale;
  vec2 pq=vec2(p.x, p.z)-bias*t;
  float rad=length(pq);
  float h=p.y;
  // 1) 升起水冠环 (中空)
  float crownR=(0.10+t*(0.48+0.28*vc)*imp)*scale;
  float crownH=(0.08+(0.42+0.22*vc)*imp*(1.0-t)*scale);
  float crown=exp(-pow((rad-crownR)*(14.0+8.0*va),2.0));
  crown*=exp(-pow((h-crownH)*4.0,2.0));
  crown*=smoothstep(-0.15,0.04,h)*smoothstep(1.1,0.25,h);
  // 2) 放射水柱 / 溅射舌 (多瓣外甩 — 溅射感主体)
  float jets=0.0;
  int nJet=(type==14u)?12:7;
  for(int s=0;s<12;s++){
   if(s>=nJet)break;
   float a0=float(s)*6.2831853/float(nJet)+vSeed*0.019;
   vec2 jdir=normalize(vec2(cos(a0),sin(a0))+bias*0.55);
   float along=dot(pq, jdir);
   float side=length(pq-jdir*along);
   float reach=(0.22+t*(0.85+0.32*vb)*imp)*scale*(0.50+0.50*fract(float(s)*0.27+vSeed*0.0013));
   float tipY=(0.18+0.72*imp*(1.0-t)*fract(float(s)*0.33+0.11))*scale;
   float jetCore=exp(-side*side*(70.0+40.0*va));
   jetCore*=exp(-pow((along-reach)*3.2,2.0));
   jetCore*=exp(-pow((h-tipY*(along/max(reach,1e-3)))*2.8,2.0));
   jetCore*=smoothstep(-0.06,0.04,h)*smoothstep(reach*1.2, reach*0.08, along);
   jets+=jetCore;
  }
  // 3) 飞溅小珠 (离散水滴)
  float beads=0.0;
  int nBead=(type==14u)?14:8;
  for(int s=0;s<14;s++){
   if(s>=nBead)break;
   float a0=float(s)*0.4488+vSeed*0.023;
   vec2 dir=normalize(vec2(cos(a0),sin(a0))+bias*0.5);
   float dropR=(0.18+t*(0.70+0.30*vb)*imp)*scale*(0.40+0.60*fract(float(s)*0.19+vSeed*0.0017));
   float hz=(0.20+0.78*imp*(1.0-t)*fract(float(s)*0.29+0.09))*scale;
   float bd=exp(-length(vec3(pq-dir*dropR, h-hz))*(13.0+4.0*va));
   beads+=bd;
  }
  // 4) 极薄落地湿斑 (弱, 禁止实心玻璃水滴)
  float pad=exp(-rad*rad*11.0/max(scale,0.2))*exp(-abs(h)*11.0)*0.045*(1.0-t);
  // 中心挖空: 强制冠/柱/珠主导, 杜绝穹顶水滴感
  float hollowC=smoothstep(0.02*scale, (0.10+0.06*t)*scale, rad);
  float shape=(crown*1.25+jets*(1.85+1.25*vb)+beads*(1.35+1.0*vb)+pad)*lifeGate*hollowC;
  // 竖向空间留给水柱, 勿压扁 Y
  shape*=volSoftBound(p)*volSoftEllipsoid(p,vec3(0.88,0.55,0.88));
  float n=volFbm2(volNoiseP(vec3(p.x*3.2,p.y*2.4,p.z*3.2),vSeed,vec3(0.0),tSlow*0.15));
  shape*=0.78+0.22*n;
  dens=shape*0.95;
  float ndv=clamp(1.0-abs(p.z)*1.05,0.0,1.0);
  float fres=pow(ndv, 3.5);
  float tipBoost=pow(clamp(beads*0.70+jets*0.55,0.0,1.0), 1.6);
  emitCol=vec3(0.04,0.09,0.15)*(0.35+0.65*fres) + vec3(0.60,0.68,0.76)*tipBoost*0.50;
  absorb=dens*0.26;
 } else if(type==15u || (type==7u && splash>=1.5)){
  // 水波: 面朝相机的 XY 软高斯环 (侧视贴地 XZ 会塌成细条=假像素)
  float va=uTypeVfx[15].x, vb=uTypeVfx[15].y, vc=uTypeVfx[15].z;
  if(type==7u){ va=uTypeVfx[7].x; vb=uTypeVfx[7].y; vc=uTypeVfx[7].z; }
  vec2 pq=p.xy;
  float rad=length(pq);
  float te=max(lifeT,0.08);
  float imp=max(clamp(vImpactStr,0.0,2.0),0.8);
  float rainScale=(type==7u)?0.45:1.0;
  float aAcc=0.0;
  float crest=0.0;
  int rings=2+int(clamp(va*2.0,0.0,2.0));
  for(int k=0;k<3;k++){
   if(k>=rings)break;
   float ringR=(0.06+te*(0.55+0.30*vc+float(k)*0.14)*imp)*rainScale;
   float atten=exp(-float(k)*0.42)*exp(-te*0.32)*lifeGate;
   // 中等带宽: 抗锯齿但保持环清晰
   float softW=(2.6+1.7*vb)/max(rainScale,0.2);
   float dR=rad-ringR;
   float w=exp(-pow(dR*softW, 2.0));
   float rippleN=0.5+0.5*perlin3D(vec3(pq*2.2+float(k)*1.1, vSeed*0.01+te*0.7));
   w*=mix(0.92, 1.06, rippleN);
   aAcc+=w*atten;
   crest+=exp(-pow(dR*(softW*1.85), 2.0))*atten*(0.75+0.25*rippleN);
  }
  float hollow=smoothstep(0.012*rainScale, (0.10+0.05*te)*rainScale, rad);
  float zSoft=exp(-abs(p.z)*4.8); // 薄层深度
  float shape=aAcc*zSoft*hollow*2.5;
  shape*=volSoftBound(p)*volSoftEllipsoid(p,vec3(0.78,0.78,1.65));
  float n=volFbm2(volNoiseP(vec3(pq*1.8,p.z*1.5),vSeed,vec3(0.0),tSlow*0.05));
  shape*=0.84+0.16*n;
  dens=shape*0.60;
  float fres=pow(clamp(1.0-abs(p.z)*1.3,0.0,1.0), 3.5);
  emitCol=vec3(0.03,0.08,0.13)*(0.45+0.55*fres);
  absorb=dens*(0.24+0.08*clamp(crest,0.0,1.0));
 } else if(type==9u){
  // Niagara 式闪电: 细蓝白核 + 分叉 + 宽冷色辉光 (禁止白棍面片)
  float va=uTypeVfx[9].x, vb=uTypeVfx[9].y, vc=uTypeVfx[9].z;
  float jag=0.12+0.55*vb;
  float thick=0.012+0.022*va; // 极细核
  float seedN=fract(vSeed*0.013);
  float flash=pow(0.55+0.45*vBlink, 2.2); // 电闪脉冲
  // 主螺栓: 折段 + 微抖 (seed 稳定结构)
  float dMain=1e5;
  vec3 a=vec3(0.0,0.95,0.0);
  for(int i=0;i<8;i++){
   float fi=float(i+1);
   float h=fract(sin((19.0+fi*23.1+seedN*110.0)*0.017)*43758.5);
   float wob=0.03*sin(uTime*14.0+fi*2.1+seedN*6.0);
   vec3 b=vec3((h-0.5)*2.0*jag*(0.15+0.85*fi/8.0)+wob,
               0.95-fi*(1.9/8.0),
               (fract(h*9.3)-0.5)*jag*0.35);
   dMain=min(dMain, sdSegment(p,a,b));
   a=b;
  }
  // 分叉 (最多 2)
  float dFork=1e5;
  int forks=1+int(clamp(vc*2.0,0.0,1.0));
  for(int f=0;f<2;f++){
   if(f>=forks)break;
   float ff=float(f);
   float h0=fract(sin((41.0+ff*17.0+seedN*70.0)*0.019)*23421.1);
   float y0=mix(0.5,-0.1,h0);
   vec3 fa=vec3((h0-0.5)*jag*0.8, y0, (fract(h0*5.1)-0.5)*jag*0.3);
   for(int j=0;j<3;j++){
    float fj=float(j+1);
    float hj=fract(sin((55.0+ff*13.0+fj*29.0+seedN*40.0)*0.021)*19283.7);
    vec3 fb=fa+vec3((hj-0.5)*jag*0.85, -0.2-0.05*fj, (fract(hj*3.7)-0.5)*jag*0.35);
    dFork=min(dFork, sdSegment(p,fa,fb));
    fa=fb;
   }
  }
  float dMin=min(dMain, dFork*1.15);
  float core=exp(-dMin*dMin/(thick*thick*0.28));
  float glow=exp(-dMin*dMin/(thick*thick*18.0));
  float halo=exp(-dMin*dMin/(thick*thick*55.0));
  dens=(core*0.55 + glow*0.35 + halo*0.2)*lifeGate;
  // 冷蓝白核 + 淡紫外晕 — 绝非均匀白棍
  vec3 colCore=vec3(0.75,0.88,1.0);
  vec3 colGlow=vec3(0.35,0.55,1.0);
  vec3 colHalo=vec3(0.22,0.28,0.75);
  emitCol=(colCore*core*2.8 + colGlow*glow*1.1 + colHalo*halo*0.45)*flash;
  absorb=dens*0.08;
 } else if(type==10u){
  // 火焰: 噪声羽流/舌焰 — 禁止白桶实心柱
  float fInt=0.55+0.9*uTypeVfx[10].x;
  float fTurb=0.7+1.4*uTypeVfx[10].y;
  float fHeat=0.55+0.7*uTypeVfx[10].z;
  float rise=clamp(max(vVel.y,0.0)/100.0,0.0,1.4);
  vec3 pF=p+vec3(adv.x,adv.y*0.5,adv.z*0.15);
  // 强域扭曲 → 舌状/破碎火焰, 非圆柱
  vec3 np=volNoiseP(vec3(pF.x*2.4, pF.y*1.35, pF.z*2.4), vSeed, adv*3.5, tSlow*(1.8+rise));
  // 廉价域扭曲 (避免每样本 12 次 fbm)
  np+=0.35*fTurb*vec3(perlin3D(np),perlin3D(np+11.0),perlin3D(np+23.0));
  float n=volFbm2(np);
  float n2=perlin3D(np*1.7+5.0)*0.5+0.5;
  float rad=pF.x*pF.x+pF.z*pF.z;
  // 底部宽、顶部碎裂尖 — 用噪声切碎边缘
  float taper=mix(1.1, 4.5+2.0*n2, clamp(0.1+0.9*pF.y,0.0,1.0));
  float shape=exp(-rad*taper);
  shape*=smoothstep(-0.55,0.05,pF.y)*smoothstep(1.15,0.15,pF.y);
  // 噪声切碎边缘 → 舌焰/破碎羽流 (非实心白桶)
  float carve=pow(smoothstep(0.16,0.88,n), 1.45)*mix(0.45,1.0,smoothstep(0.15,0.7,n2));
  float softE=volSoftEllipsoid(pF,vec3(1.55,0.5,1.55))*volSoftBound(pF);
  dens=softE*shape*carve*fTurb*lifeGate;
  // 温度封顶 0.72: 橙黄, 严禁冲白
  float temp=clamp((0.3+dens*0.85)*(1.0+0.5*(0.4-pF.y)+0.1*rise)*fHeat, 0.0, 0.72);
  emitCol=fireBody(temp)*(1.8+1.0*fInt);
  absorb=dens*0.65;
 } else if(type==11u){
  // 蒸汽/云雾: +100% 尺寸配套 +100% dens/对比
  float sDens=1.1+2.0*uTypeVfx[11].x;
  float sSoft=mix(0.08,0.28,uTypeVfx[11].y);
  float eCtrl=clamp(uTypeVfx[11].z,0.0,1.0);
  float eRate=eCtrl*eCtrl*0.02;
  float billow=0.25+0.55*age*mix(0.05,1.0,eCtrl);
  float grow=mix(1.0, mix(0.85, 1.3, smoothstep(0.0,0.55,age))*(0.55+0.45*lifeGate), eCtrl);
  vec3 pS=p/max(grow,0.5) + vec3(adv.x, adv.y*0.6, adv.z)*0.5*eRate;
  vec3 np=volNoiseP(pS*1.1, vSeed, adv*eRate, tSlow*0.35*eRate);
  np+=0.18*eRate*vec3(perlin3D(np),perlin3D(np+9.0),perlin3D(np+19.0));
  float n=volFbm2(np);
  float softE=volSoftEllipsoid(pS,vec3(0.85,0.90,0.85))*volSoftBound(pS);
   dens=softE*pow(smoothstep(sSoft,0.82,n),1.05)*sDens*(0.75+0.35*billow)*lifeGate;
  dens*=1.55;
  // 第二层镂空 → 软中带 + 不满填 bbox
  float hole=smoothstep(0.15,0.65,perlin3D(np*2.2+5.0)*0.5+0.5);
  dens*=mix(0.45, 1.0, hole);
  emitCol=mix(vec3(0.88,0.90,0.92), vColor.rgb, 0.06)*(1.7+0.35*billow);
  absorb=dens*0.24;
 } else if(type==12u){
  // 烟雾: +100% dens/对比
  float smD=1.0+1.8*uTypeVfx[12].x;
  float smDark=clamp(uTypeVfx[12].y,0.0,0.9);
  float eCtrl=clamp(uTypeVfx[12].z,0.0,1.0);
  float eRate=eCtrl*eCtrl*0.02;
  float billow=0.3+0.5*age*mix(0.05,1.0,eCtrl);
  float grow=mix(1.0, mix(0.85, 1.3, smoothstep(0.0,0.55,age))*(0.55+0.45*lifeGate), eCtrl);
  vec3 pS=p/max(grow,0.5) + vec3(adv.x, adv.y*0.5, adv.z)*0.4*eRate;
  vec3 np=volNoiseP(pS*1.05, vSeed, adv*eRate, tSlow*0.28*eRate);
  np+=0.22*eRate*vec3(perlin3D(np),perlin3D(np+9.0),perlin3D(np+19.0));
  float n=volFbm2(np);
  float n2=perlin3D(np*1.6+4.0)*0.5+0.5;
  float softE=volSoftEllipsoid(pS,vec3(0.88,0.92,0.88))*volSoftBound(pS);
  float carve=pow(smoothstep(0.14,0.78,n),1.05)*smoothstep(0.12,0.72,n2);
  dens=softE*carve*smD*(0.75+0.35*billow)*lifeGate;
  dens*=1.55;
  vec3 albedo=mix(vec3(0.26,0.25,0.23), vec3(0.07,0.06,0.05), smDark*0.85*smoothstep(0.0,0.45,dens));
  albedo=mix(albedo,vColor.rgb,0.05);
  emitCol=albedo*(1.55+0.3*billow);
  absorb=dens*(0.38+0.30*smDark);
 } else if(type==6u){
  float va=uTypeVfx[6].x, vb=uTypeVfx[6].y;
  float r=length(p.xy);
  float ang=atan(p.y,p.x)+vSeed*0.01;
  float arms=0.0;
  for(int i=0;i<6;i++){
   float a0=float(i)*1.0472;
   float d=abs(sin(ang-a0));
   arms+=exp(-d*d*(48.0+30.0*va))*exp(-r*2.0);
  }
  float core=exp(-r*r*(5.5+4.0*va));
  float zFlat=exp(-abs(p.z)*11.0);
  dens=(core*0.65+arms*0.9)*zFlat*(1.0-smoothstep(0.5,0.82,r))*volSoftBound(p)*lifeGate;
  float n=volFbm2(volNoiseP(p*4.5,vSeed,vec3(0.0),tSlow*0.15));
  dens+=pow(n,7.0)*vb*zFlat*0.35*volSoftBound(p);
  emitCol=mix(vec3(0.95,0.96,0.98),vColor.rgb,0.1)*1.6;
  absorb=dens*0.35;
 } else {
  float softE=volSoftEllipsoid(p,vec3(1.2))*volSoftBound(p);
  float n=volFbm2(volNoiseP(p*3.0,vSeed,vec3(0.0),0.0));
  dens=softE*(0.5+0.5*n)*lifeGate;
  emitCol=mix(vec3(0.9,0.92,0.95),vColor.rgb,0.1)*1.5;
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
 vec3 rd=normalize(vec3(pn.xy*0.06, -1.0));
 vec3 ro=pn - rd*2.2;
 float tEnter,tExit;
 if(!rayBox(ro, rd, tEnter, tExit)){alpha=0.0;return;}
 tEnter=max(tEnter,0.0);
 float path=max(tExit-tEnter,0.04);
 int STEPS=9;
 if(vType==7u && vSplash<0.5) STEPS=7;
 else if(vType==9u) STEPS=9;
 else if(vType==10u) STEPS=10;
 else if(vType==11u||vType==12u) STEPS=8;
 else if(vType==15u) STEPS=10;
 else if(vType==14u) STEPS=10;
 float stepLen=path/float(STEPS);
 vec3 accum=vec3(0.0); float transm=1.0;
 float peakDens=0.0; float softAccum=0.0;
 vec3 Ldir=normalize(vec3(0.3,0.85,0.35));
 float emitGain=2.4;
 if(vType==11u) emitGain=3.4;   // 浓但非冲白
 if(vType==12u) emitGain=2.9;
 if(vType==9u) emitGain=2.0;
 if(vType==10u) emitGain=2.2;
 if(vType==7u && vSplash<0.5) emitGain=3.4;
 if(vType==14u || (vType==7u && vSplash>=0.5 && vSplash<1.5)) emitGain=1.35;
 if(vType==15u || (vType==7u && vSplash>=1.5)) emitGain=1.45;
 for(int i=0;i<12;i++){
  if(i>=STEPS)break;
  if(transm<0.02)break;
  float t=tEnter+(float(i)+0.5)*stepLen;
  vec3 pos=ro+rd*t;
  if(max(abs(pos.x),max(abs(pos.y),abs(pos.z)))>1.1) continue;
  float sb=volSoftBound(pos);
  bool slim=(vType==7u&&vSplash<0.5)||vType==9u||vType==6u;
  if(!slim && sb<0.001) continue;
  vec3 emitCol; float absorb;
  float dens=volDensity(pos, vType, vSplash, emitCol, absorb);
  if(dens<0.0006) continue;
  peakDens=max(peakDens, dens);
  softAccum=max(softAccum, slim?1.0:sb);
  float shadow=1.0;
  if(vType==10u){
   // 单次廉价阴影估计 (禁止二次完整 dens)
   shadow=mix(0.55,1.0,clamp(0.4+pos.y*0.5,0.0,1.0));
  } else if(vType==11u||vType==12u){
   shadow=mix(0.75,1.0,clamp(0.5+pos.y*0.4,0.0,1.0));
  }
  float edgeW=slim?1.0:smoothstep(0.0,0.5,sb);
  accum+=transm*emitCol*dens*stepLen*emitGain*shadow*edgeW;
  transm*=exp(-absorb*stepLen*1.7*edgeW);
 }
 float lifeFade=smoothstep(0.0,0.05,vLifeRatio)*smoothstep(0.0,0.12,1.0-vLifeRatio*0.04);
 // 云雾/烟雾: 尾段长淡出, 与 dens softOut 对齐, 禁止粒子死亡瞬间黑切
 if(vType==11u||vType==12u){
  float softOut=smoothstep(0.0, 0.55, vLifeRatio);
  softOut=softOut*softOut*(3.0-2.0*softOut);
  lifeFade=smoothstep(0.0,0.12,vLifeRatio)*softOut;
 }
 float d0=(vType==7u&&vSplash<0.5)?0.0008:0.0025;
 float d1=(vType==7u&&vSplash<0.5)?0.018:0.03;
 float bodyFade=smoothstep(d0,d1,peakDens)*smoothstep(0.01,0.25,softAccum);
 rgb=min(accum*lifeFade, vec3(1.8)); // 硬顶: 防冲白
 // 火焰额外色帽: 禁止通道顶到白
 if(vType==10u){
  float mx=max(rgb.r,max(rgb.g,rgb.b));
  if(mx>1.0) rgb*=1.0/mx;
  rgb=min(rgb, vec3(1.0,0.82,0.35));
 }
 alpha=clamp((1.0-transm)*vColor.a*lifeFade*bodyFade,0.0,1.0);
 // 水花/水波: 形状高度场 → 屏幕折射
 // 水花用贴地 XZ(冠+溅射); 水波用面朝相机 XY(环可见)
 bool isWater=(vType==14u||vType==15u||(vType==7u&&vSplash>=0.5));
 if(isWater){
  float cover=clamp(max(alpha, peakDens*8.0), 0.0, 1.0);
  bool isRipple=(vType==15u || (vType==7u && vSplash>=1.5));
  vec2 lp=isRipple ? vLocalPos.xy : vLocalPos.xz;
  float rad=max(length(lp), 1e-4);
  vec2 dir=lp/rad;
  float h=0.0;
  float dhdr=0.0;
  float lobes=1.0;
  if(isRipple){
   float te=max(vAge,0.08);
   float ringR=0.10+te*0.52;
   float k1=4.6;
   float dR=rad-ringR;
   float w1=exp(-pow(dR*k1,2.0))*smoothstep(0.012,0.10,rad);
   h=cover*w1;
   dhdr=cover*w1*(-2.0*dR*k1*k1);
   float ringR2=ringR*0.58;
   float k2=5.0;
   float dR2=rad-ringR2;
   float w2=exp(-pow(dR2*k2,2.0))*smoothstep(0.01,0.08,rad);
   h+=cover*0.48*w2;
   dhdr+=cover*0.48*w2*(-2.0*dR2*k2*k2);
  } else {
   // 冠缘+放射瓣 — 禁止中心穹顶(玻璃水滴)
   float crownR=0.14+0.40*vAge;
   float kC=6.5;
   float dC=rad-crownR;
   float wC=exp(-pow(dC*kC,2.0))*smoothstep(0.04,0.14,rad);
   float ang=atan(lp.y,lp.x);
   lobes=0.40+0.70*pow(0.5+0.5*cos(ang*7.0+vSeed*0.7), 2.2);
   float jetR=crownR*(1.08+0.28*fract(ang*1.1+vSeed));
   float wJ=exp(-pow((rad-jetR)*4.8,2.0))*smoothstep(crownR*0.55, crownR*1.45, rad);
   h=cover*(wC*1.05*lobes + wJ*1.15*lobes);
   dhdr=cover*((wC*(-2.0*dC*kC*kC))*1.05*lobes + wJ*(-2.0*(rad-jetR)*4.8*4.8)*1.15*lobes);
  }
  // 解析 ∂h/∂lp 经链法则投到屏幕 — 比裸 dFdx(h) 平滑
  vec2 gradH=dir*dhdr;
  vec2 dhPx=vec2(
    dFdx(lp.x)*gradH.x + dFdx(lp.y)*gradH.y,
    dFdy(lp.x)*gradH.x + dFdy(lp.y)*gradH.y);
  float gLen=length(dhPx);
  vec3 N=normalize(vec3(-dhPx*0.85, 1.0));
  float pxBend=mix(2.5, 7.0, clamp(cover,0.0,1.0));
  vec2 offsetPx=N.xy*pxBend;
  vec2 dirPx=vec2(dFdx(lp.x)*dir.x+dFdx(lp.y)*dir.y,
                  dFdy(lp.x)*dir.x+dFdy(lp.y)*dir.y);
  float dpl=length(dirPx);
  vec2 dirS=dpl>1e-6 ? dirPx/dpl : vec2(1.0,0.0);
  if(isRipple) offsetPx+=dirS*(pxBend*0.12)*smoothstep(0.04,0.30,rad)*cover;
  else offsetPx+=dirS*(pxBend*0.32)*cover*lobes;
  vec2 offset=offsetPx/max(uScreenSize,vec2(1.0));
  vec2 baseUV=vec2(gl_FragCoord.x/max(uScreenSize.x,1.0), 1.0-gl_FragCoord.y/max(uScreenSize.y,1.0));
  vec3 c0=vec3(0.0), c1=vec3(0.0);
  if(uHasScene!=0){
   c0=texture(uSceneTex, clamp(baseUV,0.0,1.0)).rgb;
   c1 =texture(uSceneTex, clamp(baseUV+offset,0.0,1.0)).rgb;
   vec2 px=1.0/max(uScreenSize,vec2(1.0));
   c1+=texture(uSceneTex, clamp(baseUV+offset+vec2( px.x, 0.0),0.0,1.0)).rgb;
   c1+=texture(uSceneTex, clamp(baseUV+offset+vec2(-px.x, 0.0),0.0,1.0)).rgb;
   c1+=texture(uSceneTex, clamp(baseUV+offset+vec2( 0.0, px.y),0.0,1.0)).rgb;
   c1+=texture(uSceneTex, clamp(baseUV+offset+vec2( 0.0,-px.y),0.0,1.0)).rgb;
   c1*=0.2;
  }
  float sceneLum=dot(c1,vec3(0.299,0.587,0.114));
  if(uHasScene==0 || sceneLum<0.02){
   vec2 q=baseUV+offset*2.0;
   float w=0.5+0.5*sin(q.x*24.0)*sin(q.y*20.0);
   c1=vec3(0.22,0.28,0.32)*(0.55+0.90*w);
   c0=vec3(0.18,0.20,0.22);
  }
  float delta=clamp(abs(dot(c1-c0,vec3(0.299,0.587,0.114)))*1.0, 0.0, 1.0);
  vec3 refr=mix(c1, c1*(0.94+0.10*delta), 0.5);
  refr*=exp(-0.06*cover);
  float fres=pow(clamp(1.0-abs(N.z),0.0,1.0), 2.6);
  float crest=pow(smoothstep(0.015, 0.12, gLen), 5.0)*fres;
  if(isRipple) crest=max(crest, pow(clamp(h*1.3,0.0,1.0), 3.2)*0.20);
  else crest=max(crest, pow(clamp(h*1.15,0.0,1.0), 2.8)*0.22);
  float bodyA=clamp(cover*(isRipple?0.74:0.78), 0.0, 0.82);
  float crestA=clamp(crest*0.30, 0.0, 0.24);
  vec3 premul=refr*bodyA + vec3(0.95,0.97,1.0)*crestA;
  float outA=clamp(bodyA+crestA, 0.0, 0.86);
  rgb=premul/max(outA,1e-4);
  alpha=outA;
 }
 if(vType==11u||vType==12u){
  alpha=clamp(alpha*1.40, 0.0, 0.95);
  if(vType==11u){
   // 蒸汽: 亮灰体积但保留中灰带 (softMid), 禁止冲到硬白
   float mx=max(rgb.r,max(rgb.g,rgb.b));
   if(mx>0.70) rgb*=0.70/mx;
   rgb=min(rgb, vec3(0.70));
   // 压暗外缘拉出 softMid
   rgb*=mix(0.42, 1.0, clamp(softAccum*1.35,0.0,1.0));
  } else {
   rgb*=0.48;
   float mx=max(rgb.r,max(rgb.g,rgb.b));
   if(mx>0.42) rgb*=0.42/mx;
  }
  rgb=max(rgb, vec3(0.05)*alpha);
 }
 if(vType==9u){
  alpha=clamp(max(alpha, length(accum)*0.35*vColor.a*lifeFade*bodyFade),0.0,1.2);
  rgb*=mix(0.15,1.0,clamp(alpha*1.6,0.0,1.0));
 }
 if(vType==10u)
  alpha=clamp(max(alpha, dot(accum,vec3(0.4,0.35,0.1))*0.45*vColor.a*lifeFade*bodyFade),0.0,1.2);
}

void main(){
 if(vLifeRatio<=0.0)discard;
 // 雨丝走全屏 FS; mesh 只画落地水花/水波相位
 if(vType==7u && vSplash<0.5) discard;
 float endFade=smoothstep(0.0,0.1,vLifeRatio);
 // 体积: 靠 dens 软边界消盒轮廓; 大团雾烟只画正面防双绘硬边
 if(vType==6u||vType==7u||vType==8u||vType==9u||vType==10u||vType==11u||vType==12u||vType==14u||vType==15u){
  if((vType==11u||vType==12u||vType==10u) && !gl_FrontFacing) discard;
  vec3 rgb; float a;
  volumetricRaymarchAll(rgb,a);
  if(vType==14u||(vType==7u&&vSplash>=0.5&&vSplash<1.5)){
   a*=0.85;
   if(!gl_FrontFacing) a*=0.5;
  } else if(vType==15u || (vType==7u && vSplash>=1.5)){
   a *= gl_FrontFacing ? 0.78 : 0.35;
  }
  if(a<0.004)discard;
  if(vType==9u) fragColor=vec4(rgb*min(a,1.0), a);
  else fragColor=vec4(rgb*a, a);
  return;
}

 // 叶/瓣等实体 atlas mesh
 vec2 uv=vUV;
 if(vTexIdx>=0&&vTexIdx<uAtlasCount){vec4 aa=uAtlasUVs[vTexIdx];uv=mix(aa.xy,aa.zw,uv);}
 vec4 tc=texture(uTextureAtlas,uv);
 float a=tc.a*vColor.a*endFade;
 if(a<0.005)discard;
 vec3 col;
 if(vGlow>0.0){
  if(vAtlasColor!=0){col=tc.rgb;col*=(0.5+vBlink*0.5);col+=tc.rgb*vGlow*0.3;}
  else{float texLum=dot(tc.rgb,vec3(0.299,0.587,0.114));col=vColor.rgb*texLum;col=mix(col,col*tc.rgb*1.5,0.25);col*=(0.5+vBlink*0.5);col+=vColor.rgb*vGlow*0.3;}
 }else{
  if(vAtlasColor!=0){col=tc.rgb*(vLight+vRim)*1.15;}
  else if(vType==1u){col=tc.rgb*(vLight+vRim)*1.2;col=mix(col,col*vColor.rgb*1.5,0.25);}
  else{float texLum=dot(tc.rgb,vec3(0.299,0.587,0.114));col=vColor.rgb*(0.25+texLum*0.75)*(vLight+vRim);col=mix(col,tc.rgb*vColor.rgb*2.0,0.3);}
 }
 fragColor=vec4(col*a,a);
}
)GLSL";

// === 全屏程序化雨丝 — 零 mesh / 零 billboard / 纯 FS ===
// 多层 hash 雨帘 + 风速倾斜 + 软胶囊剖面 (业界大气雨标准做法)
static const char* kVS_FullscreenRain = R"GLSL(#version 430 core
void main(){
  // 覆盖裁剪空间的全屏大三角
  vec2 v = vec2((gl_VertexID == 2) ? 3.0 : -1.0, (gl_VertexID == 1) ? 3.0 : -1.0);
  gl_Position = vec4(v, 0.0, 1.0);
}
)GLSL";

static const char* kFS_FullscreenRain = R"GLSL(#version 430 core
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
out vec4 fragColor;

float hash21(vec2 p){
  return fract(sin(dot(p, vec2(127.1, 311.7))) * 43758.5453123);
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

// 返回: x=暗玻璃水体, y=脊线高光 (白色只走 y)
vec2 groundImpacts(vec2 uv, float lean, float inten, float splashStr){
  // 雨配套落地: 可见微溅羽流 + 软高斯涟漪 (禁止硬尖脊像素块)
  if(splashStr < 0.001) return vec2(0.0);
  float gY = 0.08;
  float body = 0.0;
  float crestAcc = 0.0;
  float rate = mix(2.2, 7.0, clamp(inten * 0.65, 0.0, 1.0));
  float str = clamp(splashStr, 0.0, 1.5);
  for(int k=0;k<8;k++){
    float fk = float(k);
    float phase = uTime * rate * (0.38 + 0.07 * fk) + fk * 0.37;
    float id = floor(phase);
    float age = fract(phase);
    float envelope = smoothstep(0.0, 0.08, age) * smoothstep(1.0, 0.45, age);
    float rnd = hash21(vec2(id, fk * 3.7));
    if(rnd > mix(0.50, 0.18, clamp(inten * 0.5, 0.0, 1.0))) continue;
    float px = fract(hash21(vec2(id + 2.1, fk)) + lean * 0.08);
    vec2 p = (uv - vec2(px, gY)) * vec2(1.0, uScreenSize.y / max(uScreenSize.x, 1.0));
    float rad = length(p);
    // 微溅羽流 (冠缘感, 非实心水滴穹顶)
    float crownR = age * 0.010 * str;
    float splash = exp(-pow((rad - crownR) * 180.0, 2.0)) * exp(-age * 2.8);
    splash *= exp(-pow(max(0.0, (uv.y - gY) - age * 0.020 * str) * 120.0, 2.0));
    splash *= (0.55 + 0.45 * pow(0.5 + 0.5 * cos(atan(p.y, p.x) * 5.0 + id), 2.0));
    // 软扩散涟漪
    float ripR = 0.004 + age * 0.024 * str;
    float softW = 95.0;
    float rip = exp(-pow((rad - ripR) * softW, 2.0)) * exp(-age * 2.0) * 0.75;
    rip *= smoothstep(0.001, 0.010, rad);
    float crest = exp(-pow((rad - ripR) * (softW * 1.6), 2.0)) * exp(-age * 2.2);
    float tip = pow(splash, 2.2);
    body += (splash * 0.40 + rip * 0.42) * envelope * str;
    crestAcc += (crest * 0.70 + tip * 0.50) * envelope * str;
  }
  float wet = smoothstep(0.10, 0.0, abs(uv.y - gY)) * 0.04 * clamp(inten, 0.0, 1.2) * clamp(str,0.0,1.0);
  float gate = smoothstep(0.42, 0.0, uv.y);
  return vec2((body + wet) * gate, crestAcc * gate);
}

void main(){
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
  float dens01 = clamp(densMul / 1.5, 0.0, 1.0);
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
    float splashStr = clamp(uSplash * 0.85 + densMul * 0.35, 0.0, 1.5);
    vec2 gi = groundImpacts(uv, lean, inten, splashStr * mix(0.7, 1.3, clamp(inten,0.0,1.0)));
    float rainA = a;
    float bodyW = clamp(gi.x * 0.85, 0.0, 0.75);
    float crestW = clamp(gi.y * 0.90, 0.0, 0.95);
    // 落地水花: 屏幕空间折射 — 位移场景色 + 轻 Beer (非黑/白面片)
    vec3 waterRgb = vec3(0.0);
    float waterA = 0.0;
    if(bodyW + crestW > 0.01){
      float cover = clamp(bodyW + crestW * 0.20, 0.0, 1.0);
      // 解析梯度近似: 用邻域差分代替裸 dFdx, 降像素台阶
      float bx = dFdx(bodyW);
      float by = dFdy(bodyW);
      vec2 gN = vec2(bx, by);
      float gLen = length(gN);
      vec2 n2 = gLen > 1e-6 ? gN / gLen : vec2(0.0, 1.0);
      float pxBend = mix(3.0, 8.0, cover);
      vec2 offset = n2 * pxBend / max(uScreenSize, vec2(1.0));
      vec2 baseUV = vec2(uv.x, 1.0 - uv.y);
      vec3 sc;
      if(uHasScene != 0){
        vec2 px = 1.0 / max(uScreenSize, vec2(1.0));
        sc  = texture(uSceneTex, clamp(baseUV + offset, 0.0, 1.0)).rgb;
        sc += texture(uSceneTex, clamp(baseUV + offset + vec2( px.x, 0.0), 0.0, 1.0)).rgb;
        sc += texture(uSceneTex, clamp(baseUV + offset + vec2(-px.x, 0.0), 0.0, 1.0)).rgb;
        sc += texture(uSceneTex, clamp(baseUV + offset + vec2( 0.0, px.y), 0.0, 1.0)).rgb;
        sc += texture(uSceneTex, clamp(baseUV + offset + vec2( 0.0,-px.y), 0.0, 1.0)).rgb;
        sc *= 0.2;
      } else {
        sc = vec3(0.0);
      }
      float sceneLum = dot(sc, vec3(0.299,0.587,0.114));
      if(uHasScene == 0 || sceneLum < 0.02){
        vec2 q = baseUV + offset * 2.0;
        float w = 0.5 + 0.5 * sin(q.x * 28.0) * sin(q.y * 22.0);
        sc = vec3(0.22, 0.28, 0.32) * (0.55 + 0.90 * w);
      }
      vec3 refr = sc * exp(-0.08 * cover);
      float crest = pow(smoothstep(0.03, 0.14, gLen), 5.5) + pow(crestW, 5.0) * 0.25;
      float bodyA = clamp(cover * 0.68, 0.0, 0.72);
      float crestA = clamp(crest * 0.42, 0.0, 0.32);
      waterA = clamp(bodyA + crestA, 0.0, 0.82);
      waterRgb = (refr * bodyA + vec3(0.95, 0.97, 1.0) * crestA) / max(waterA, 1e-4);
    }
    a = rainA + waterA;
    a *= clamp(uOpacity, 0.0, 1.0);
    a = clamp(a, 0.0, 1.0);
    if(a < 0.01) discard;
    vec3 rainCol = vec3(0.72, 0.80, 0.90);
    float op = max(uOpacity, 0.001);
    vec3 premul = rainCol * (rainA * op) + waterRgb * (waterA * op);
    fragColor = vec4(premul, a);
    return;
  }
  a *= clamp(uOpacity, 0.0, 1.0);
  a = clamp(a, 0.0, 1.0);
  if(a < 0.01) discard;
  vec3 col = vec3(0.78, 0.84, 0.92);
  fragColor = vec4(col * a, a);
}
)GLSL";

} // namespace particles
