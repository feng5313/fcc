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

    // === 类型物理参数 ===
    vec4 tp = uTypePhysics[min(type, 15u)];
    float gravity = tp.x;       // 980 px/s² (统一常量, CPU端 9.8×100)
    float windFactor = tp.z;
    float turbFactor = tp.w;
    // drag不再从tp.y读取 → 从mass推导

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

    // === 地面碰撞 ===
    if(pos.y < uGround.x) {
        pos.y = uGround.x;
        if(type==7u) {
            // 雨: 碰地立即消失 (溅起水花由CPU端splash发射器处理)
            life = 0.0;
        } else if(isLight) {
            // 轻粒子(叶/花瓣/蒲公英/雪): 柔和着陆, 不弹跳
            vel = vec3(vel.x*0.05, 0.0, vel.z*0.05);
            pitchVel *= 0.1; rollVel *= 0.1;
            life -= dt * 4.0; // 快速消亡
        } else {
            float groundBounce = uGround.y;
            if(groundBounce > 0.0) {
                vel.y = -vel.y * groundBounce; vel.x *= 0.6; vel.z *= 0.6;
                pitchVel *= 0.3; rollVel *= 0.3;
            } else {
                vel = vec3(0);
            }
            life -= dt * 3.0;
        }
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
                    vel.z += abs(vdotn2d) * 0.15;
                    vel.z = clamp(vel.z, -150.0, 150.0);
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
        p.angVel.x=pitchVel; p.angVel.w=yawVel;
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
    }
    // F4: 3D粒子发射初速度添加随机z分量 (粒子获得深度运动, 避免全部在z=0平面)
    vel.z += (rnd()-0.5)*sp*0.3;
    Particle p;
    p.posSize=vec4(pos,psize); p.velLife=vec4(vel,life);
    p.rotation=vec4(rnd()*6.2832,initPitch,life,irv); // pitch: 扁平粒子随机倾角, billboard类型=0
    p.angVel=vec4(ipv,rnd()*1000.0,shapeParam,iyv);  // w=初始yawVel
    p.typeColor=vec4(e.typeParams.x,texIdx,e.typeParams.z,e.typeParams.w);
    p.extra=vec4(e.sizeDir.w,float(em),1.0,0.0); // x=alpha, y=发射器索引, z=1已计入配额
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
flat out uint vType;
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

    if(life<=0.0){gl_Position=vec4(0,-10,1,1);vUV=vec2(0);vColor=vec4(0);vTexIdx=0;vLifeRatio=0;vGlow=0;vFlipScale=1;vBlink=1.0;vType=99u;return;}
    uint type=uint(typeF);
    vType=type;
    // 禁止billboard fallback: Leaf(0)/Petal(1)/Dandelion(2)/Paper(3) 必须用3D mesh
    // 无条件跳过, 不依赖uSkipMeshTypes标志 — 防止mesh失败时静默回退到billboard
    if(type<=3u){
        gl_Position=vec4(0,-10,1,1);vUV=vec2(0);vColor=vec4(0);vTexIdx=0;vLifeRatio=0;vGlow=0;vFlipScale=1;vBlink=1.0;return;
    }
    // Snow(6)/Hail(8): 有mesh数据时跳过billboard (Rain=7无mesh, 始终走billboard)
    if(uSkipMeshTypes==1&&(type==6u||type==8u)){
        gl_Position=vec4(0,-10,1,1);vUV=vec2(0);vColor=vec4(0);vTexIdx=0;vLifeRatio=0;vGlow=0;vFlipScale=1;vBlink=1.0;return;
    }
    // uSkipMeshTypes==2: 只渲染发光类型(Spark=4/Firefly=5/Lightning=9/Fire=10/Firework=13)
    if(uSkipMeshTypes==2 && !(type==4u||type==5u||type==9u||type==10u||type==13u)){
        gl_Position=vec4(0,-10,1,1);vUV=vec2(0);vColor=vec4(0);vTexIdx=0;vLifeRatio=0;vGlow=0;vFlipScale=1;vBlink=1.0;return;
    }
    // uSkipMeshTypes==0或1: 非发光pass — 跳过发光类型(它们在additive pass渲染)
    if(uSkipMeshTypes!=2 && (type==4u||type==5u||type==9u||type==10u||type==13u)){
        gl_Position=vec4(0,-10,1,1);vUV=vec2(0);vColor=vec4(0);vTexIdx=0;vLifeRatio=0;vGlow=0;vFlipScale=1;vBlink=1.0;return;
    }
    float depthF=1.0+pos.z*0.001;
    // 屏幕尺度补偿: 粒子size按1080p设计, 在4K上需要放大
    float screenScale = uScreenSize.y / 1080.0;
    float rs=max(size,2.0)*depthF*screenScale;
    float flipSY=max(abs(cos(pitch)),0.05);
    float flipS=cos(pitch);
    vec2 off=qo[vi];
    float c=cos(roll),s=sin(roll);
    vec2 rot=vec2(off.x*c-off.y*s,off.x*s+off.y*c);
    vec2 po=rot*vec2(rs,rs*flipSY);
    vec2 ndc=(pos.xy+po)/(uScreenSize*0.5);
    float depthNDC=clamp(pos.z*0.0005,0.0,0.99);
    gl_Position=vec4(ndc,depthNDC*2.0-1.0,1.0);
    vUV=qu[vi];  // 设置纹理坐标! (之前缺失导致billboard纹理采样全部失败)
    vLifeRatio=life/max(initLife,0.001); vFlipScale=flipS;
    // hue<0: 随机模型哨兵 → 使用贴图自带经典色 (vColor.r<0 通知FS)
    if(hue < 0.0){
        vColor=vec4(-1.0,1.0,1.0,alpha);
    } else {
    // Per-type saturation: Snow/Steam/Smoke need S≈0 for white/gray
    // typeColor.z 编码: 整数部分=hue(0-360), 小数部分=saturation override(0-0.99)
    // satOverride>0 时使用自定义饱和度, 否则使用类型默认
    float satOverride = fract(hue);
    float hueInt = floor(hue);
    hue = hueInt;
    float sat=0.8;
    if(type==0u)sat=0.7; else if(type==1u)sat=0.8; else if(type==2u)sat=0.3;
    else if(type==3u)sat=0.2; else if(type==4u)sat=0.8; else if(type==5u)sat=1.0;
    else if(type==6u)sat=0.05; else if(type==7u)sat=0.3; else if(type==8u)sat=0.2;
    else if(type==9u)sat=0.1; else if(type==10u)sat=0.9; else if(type==11u)sat=0.0;
    else if(type==12u)sat=0.0; else if(type==13u)sat=1.0;
    if(satOverride > 0.001) sat = satOverride;
    // HSL→RGB with variable saturation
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
    // === 闪烁: 只对发光类型生效, 非发光类型vBlink=1.0 ===
    float blinkFreq = 0.0; // 0=不闪烁
    if(type==4u) blinkFreq=3.0;        // Spark
    else if(type==5u) blinkFreq=1.5;   // Firefly
    else if(type==9u) blinkFreq=12.0;  // Lightning
    else if(type==10u) blinkFreq=6.0;  // Fire
    else if(type==13u) blinkFreq=4.0;  // Firework
    if(blinkFreq > 0.5) {
        float seed = particleData[base+13];
        float phase = fract(sin(seed * 0.013) * 43758.5453) * 6.2831853;
        float t = uTime * 6.2831853;
        float blinkRaw = sin(blinkFreq * t + phase) * 0.6 + sin(blinkFreq * 2.7 * t + phase * 1.3) * 0.4;
        vBlink = 0.3 + 0.7 * (0.5 + 0.5 * blinkRaw);
    } else {
        vBlink = 1.0;
    }
}
)GLSL";

// === 渲染FS ===
static const char* kFS_Particle = R"GLSL(#version 430 core
in vec2 vUV; in vec4 vColor; flat in int vTexIdx;
in float vLifeRatio; in float vGlow; in float vFlipScale;
in float vBlink;
flat in uint vType;
uniform sampler2D uTextureAtlas;
uniform vec4 uAtlasUVs[256]; uniform int uAtlasCount;
out vec4 fragColor;
void main(){
    if(vLifeRatio<=0.0) discard;
    vec2 uv=vUV;
    if(vFlipScale<0.0) uv.x=1.0-uv.x;
    // 采样纹理图集
    vec4 tc=vec4(1.0);
    if(vTexIdx>=0 && vTexIdx<uAtlasCount){
        vec4 a=uAtlasUVs[vTexIdx];
        uv=mix(a.xy,a.zw,uv);
        tc=texture(uTextureAtlas,uv);
    }
    float lifeAlpha=smoothstep(0.0,0.1,vLifeRatio);
    float a=tc.a*vColor.a*lifeAlpha;
    if(a<0.005) discard;
    // 颜色策略:
    // 发光类(4=Spark,5=Firefly,9=Lightning,10=Fire,13=Firework): vColor提供颜色, 纹理提供发光形态
    // 物理类(其他): vColor色调×纹理亮度
    vec3 col;
    if(vGlow>0.0){
        // 发光类型: vColor(用户设置的Hue/Sat/Lit)提供颜色, 纹理亮度提供发光形态(径向渐变等)
        float texLum = dot(tc.rgb, vec3(0.299, 0.587, 0.114));
        col = vColor.rgb * texLum;
        // 保留少量纹理自身色调(如火焰的橙黄渐变), 使效果更自然
        col = mix(col, col * tc.rgb * 1.5, 0.25);
        // 闪烁由VS基于绝对时间+per-particle相位计算, 通过vBlink传入
        col *= (0.5 + vBlink * 0.5);
        // 发光增强 (使用vColor颜色, 非纹理颜色)
        col += vColor.rgb * vGlow * 0.3;
    } else {
        // 物理类型: vColor提供色调, 纹理提供形态和细节
        // hue<0哨兵(vColor.r<0): 随机模型 → 直接使用贴图经典色
        if(vColor.r < 0.0){
            col = tc.rgb;
        } else if(vType==1u){
            // 花瓣: 贴图经典色/渐变为主 (茶花粉心白边等)
            col = tc.rgb;
            col = mix(col, col * vColor.rgb * 1.5, 0.25);
        } else {
        float texLum = dot(tc.rgb, vec3(0.299, 0.587, 0.114));
        // 纹理的局部对比度: 提取高频细节
        float texDetail = texLum; // 0~1的亮度值
        // vColor色调 × (纹理亮度 + 环境光), 让纹理细节可见
        col = vColor.rgb * (0.25 + texDetail * 0.75);
        // 叠加纹理自身的颜色偏差 (叶脉偏暗, 边缘偏亮等)
        col = mix(col, tc.rgb * vColor.rgb * 2.0, 0.3);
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
vec3 hsl2rgb(float h,float l,float s){
float C=(1.0-abs(2.0*l-1.0))*s,X=C*(1.0-abs(mod(h*6.0,2.0)-1.0)),M=l-C*0.5;
vec3 rgb;
if(h<1.0/6.0)rgb=vec3(C,X,0);else if(h<2.0/6.0)rgb=vec3(X,C,0);
else if(h<3.0/6.0)rgb=vec3(0,C,X);else if(h<4.0/6.0)rgb=vec3(0,X,C);
else if(h<5.0/6.0)rgb=vec3(X,0,C);else rgb=vec3(C,0,X);
return rgb+M;
}
vec3 hash33(vec3 p){p=vec3(dot(p,vec3(127.1,311.7,74.7)),dot(p,vec3(269.5,183.3,246.1)),dot(p,vec3(113.5,271.9,124.6)));return -1.0+2.0*fract(sin(p)*43758.5453123);}
float perlin3D(vec3 p){vec3 i=floor(p),f=fract(p);vec3 u=f*f*(3.0-2.0*f);return mix(mix(mix(dot(hash33(i),f),dot(hash33(i+vec3(1,0,0)),f-vec3(1,0,0)),u.x),mix(dot(hash33(i+vec3(0,1,0)),f-vec3(0,1,0)),dot(hash33(i+vec3(1,1,0)),f-vec3(1,1,0)),u.x),u.y),mix(mix(dot(hash33(i+vec3(0,0,1)),f-vec3(0,0,1)),dot(hash33(i+vec3(1,0,1)),f-vec3(1,0,1)),u.x),mix(dot(hash33(i+vec3(0,1,1)),f-vec3(0,1,1)),dot(hash33(i+vec3(1,1,1)),f-vec3(1,1,1)),u.x),u.y),u.z);}
void main(){
int pi=gl_InstanceID;
int base=pi*24;
float typeF=particleData[base+16];
float life=particleData[base+7];
float initLife=particleData[base+10];
if(life<=0.0||int(typeF)!=uCurrentType){
gl_Position=vec4(0,-10,1,1);vUV=vec2(0);vColor=vec4(0);vTexIdx=0;
vLifeRatio=0;vGlow=0;vLight=0;vRim=0;vBlink=1.0;vType=99u;return;}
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
        // variant = texIdx - TEX_PAPER_BASE(33), range 0~9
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

    float cr=cos(roll),sr=sin(roll),cp=cos(pitch),sp=sin(pitch);
    mat3 mx=mat3(1,0,0,0,cp,-sp,0,sp,cp);
    mat3 mz=mat3(cr,-sr,0,sr,cr,0,0,0,1);
    vec3 rp=mz*mx*mpos; vec3 rn=mz*mx*mnor;
    float dF=1.0+pos.z*0.001;
    // 屏幕尺度补偿: 粒子size按1080p设计, 在4K上需要放大
    float screenScale = uScreenSize.y / 1080.0;
    // 屏幕位置: mesh的Z轻微影响XY (透视收缩模拟)
    float perspShrink = 1.0 - rp.z * 0.03;
    vec2 sp2=pos.xy+rp.xy*size*dF*perspShrink*screenScale;
    // 深度: 粒子世界Z + mesh顶点Z贡献 → 正确的3D深度排序和z-buffer分析
    float meshZContrib = rp.z * size * 0.08;
    float depthNDC=clamp((pos.z + meshZContrib)*0.0005,0.0,0.99);
    gl_Position=vec4(sp2/(uScreenSize*0.5),depthNDC*2.0-1.0,1.0);
vUV=muv; vTexIdx=int(particleData[base+17]);
float hue=particleData[base+18],lit=particleData[base+19];
float alpha=particleData[base+20];
// hue<0: 随机模型哨兵 → 使用贴图自带经典色
if(hue < 0.0){
vColor=vec4(-1.0,1.0,1.0,alpha);
}else{
// typeColor.z 编码: 整数部分=hue, 小数部分=saturation override
float satOverride = fract(hue);
hue = floor(hue);
float sat=0.8;
if(type==0u)sat=0.7;else if(type==1u)sat=0.8;else if(type==2u)sat=0.3;
else if(type==3u)sat=0.2;else if(type==4u)sat=0.8;else if(type==5u)sat=1.0;
else if(type==6u)sat=0.05;else if(type==7u)sat=0.3;else if(type==8u)sat=0.2;
else if(type==9u)sat=0.1;else if(type==10u)sat=0.9;else if(type==11u)sat=0.0;
else if(type==12u)sat=0.0;else if(type==13u)sat=1.0;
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
 else if(type==9u)blinkFreq=12.0;else if(type==10u)blinkFreq=6.0;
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
uniform sampler2D uTextureAtlas;
uniform vec4 uAtlasUVs[256]; uniform int uAtlasCount;
out vec4 fragColor;
void main(){
if(vLifeRatio<=0.0)discard;
vec2 uv=vUV;
if(vTexIdx>=0&&vTexIdx<uAtlasCount){vec4 a=uAtlasUVs[vTexIdx];uv=mix(a.xy,a.zw,uv);}
vec4 tc=texture(uTextureAtlas,uv);
 float endFade=smoothstep(0.0,0.1,vLifeRatio);
 float a=tc.a*vColor.a*endFade;
 if(a<0.005)discard;
 vec3 col;
 if(vGlow>0.0){
  // 发光类型: vColor(用户设置的Hue/Sat/Lit)提供颜色, 纹理亮度提供发光形态
  float texLum=dot(tc.rgb,vec3(0.299,0.587,0.114));
  col=vColor.rgb*texLum;
  col=mix(col,col*tc.rgb*1.5,0.25);
  col*=(0.5+vBlink*0.5);col+=vColor.rgb*vGlow*0.3;
 }else{
  // 物理类型: 纹理提供色调和形态, vColor做色调偏移, 光照提供3D感
  // hue<0哨兵(vColor.r<0): 随机模型 → 贴图经典色
  if(vColor.r < 0.0){
   col=tc.rgb*(vLight+vRim)*1.15;
  }else{
  float texLum=dot(tc.rgb,vec3(0.299,0.587,0.114));
  // Paper(3)/Petal(1): 贴图自带经典色与渐变(如茶花粉心白边), 以纹理色为主
  if(vType==3u || vType==1u){
   col=tc.rgb*(vLight+vRim)*1.2;
   col=mix(col,col*vColor.rgb*1.5,0.25);
  }else{
   col=vColor.rgb*(0.25+texLum*0.75)*(vLight+vRim);
   col=mix(col,tc.rgb*vColor.rgb*2.0,0.3);
  }
  }
 }
 fragColor=vec4(col*a,a);
}
)GLSL";

} // namespace particles
