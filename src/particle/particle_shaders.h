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
uniform float uHasSceneBg; // 1=背景已上传, 可供暗部亮度采样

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
    // 萤火虫与落叶同套 2D 飘移 (压 Y); 仅略抬 Z 分量做前后景深, 禁止另写 wander/dart
    totalDrift.y *= 0.2;
    if(type==5u) totalDrift.z *= 1.35;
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
    } else if(type==6u) {
        // 雪花翻滚: typeBounce 槽位复用为 vfxC (CPU写入)
        float tumble = clamp(typeBounce, 0.0, 1.5);
        float tMul = 0.2 + tumble * 3.2;
        float spinFreq = 0.6 + tumble * 5.0;
        aeroTorquePitch = (pitchNoise * turbFactor * 10.0
                         + sin(time * spinFreq + seed*8.0) * 28.0 * tumble
                         + gustImpulse * (8.0 + 22.0 * tumble)) * tMul;
        aeroTorqueRoll = (perlin3D(vec3(seed*0.2, time*(0.4+tumble), pos.x*0.01)) * (6.0+18.0*tumble)) * tMul;
        aeroTorqueYaw = (sin(time * (0.5+tumble*3.0) + seed*15.0) * (6.0+16.0*tumble)) * tMul;
    } else if(isFlat) {
        // 其他扁平粒子: 随机旋转 + 阵风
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
    // 雨配套水花/水波改由全屏雨帘 FS groundImpacts 绘制 (暗部/密度/底部10%带)
    // mesh 雨丝碰地即灭, 避免错误 mesh 相位
    float groundY = uGround.x;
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
        float sizeMax = (type==10u) ? 72.0 : ((type==11u||type==12u) ? 1000.0 : 56.0);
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
    if(isLight && type!=7u && pos.y < uGround.x + 40.0 && pos.y > uGround.x) {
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
        case 5: shapeParam=0.0; iyv=(rnd()-0.5)*1.0; break; // Firefly: 圆形发光billboard (移动同落叶飘移+Z)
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
        else if(pt==11u || pt==12u){
            // 大小参数=随机上限; 实际 = [上限×30%, 上限]
            float szHi=max(e.lifeParams.z, 0.0);
            psize=mix(szHi*0.30, szHi, rnd());
            psize=clamp(psize, 0.0, 1000.0);
        }
        else if(pt==14u) psize = clamp(psize, 36.0, 88.0);
        else if(pt==15u) psize = clamp(psize, 42.0, 100.0);
        else if(pt==9u) psize = clamp(psize, 80.0, 200.0);
        else if(pt==8u) psize = clamp(psize, 8.0, 36.0);
        else psize = clamp(psize, 6.0, 36.0);
        if(pt==10u) life = min(life, 1.8);
        if(pt==11u || pt==12u) life = clamp(life, 2.0, 30.0); // 与UI寿命上限一致; 生消按比例25%/25%
        if(pt==7u) life = min(life, 2.8);
        if(pt==9u) life = min(life, 0.35);
        // 烟/雾: 几乎不横向乱晃; 蒸汽快升细丝, 白云慢漂大团
        if(pt==11u || pt==12u){
            vel.x *= 0.15; vel.z = 0.0;
            vel.y = max(abs(vel.y), 6.0) * 0.35;
            if(pt==11u){
                uint sv=min(variant, 9u);
                if(sv<=1u){ // 水蒸气: 更快上升、略瘦
                    vel.y = max(abs(vel.y), 9.0) * 0.55;
                    psize *= mix(0.70, 0.95, rnd());
                } else if(sv==4u || sv==5u){ // 白云: 慢漂、更大更蓬
                    vel.y = max(abs(vel.y), 2.5) * 0.16;
                    vel.x *= 0.35;
                    psize *= (sv==4u) ? mix(1.05, 1.35, rnd()) : mix(1.20, 1.55, rnd());
                    psize=clamp(psize, 0.0, 1000.0);
                } else if(sv>=8u){ // 雾气: 几乎不升、很散
                    vel.y = max(abs(vel.y), 1.5) * 0.12;
                    psize *= mix(1.10, 1.40, rnd());
                    psize=clamp(psize, 0.0, 1000.0);
                }
            }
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
    if(type==5u) return vec3(1.00, 0.90, 0.22); // 萤火虫暖黄
    if(type==6u) return vec3(0.96, 0.97, 0.98); // 雪白
    if(type==7u) return vec3(0.90, 0.92, 0.94); // 近无色水
    if(type==8u) return vec3(0.93, 0.94, 0.95);
    if(type==9u) return vec3(1.00, 0.97, 0.88); // 暖白电
    if(type==10u) return vec3(1.00, 0.42, 0.06); // 火橙
    if(type==11u) return vec3(0.96, 0.98, 1.00); // 洁白汽 (非脏灰)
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
    float litUse=lit;
    if((type==11u||type==12u) && sat>0.04) litUse=min(lit, 0.78);
    float h=hue/360.0;
    float C=(1.0-abs(2.0*litUse-1.0))*sat;
    float X=C*(1.0-abs(mod(h*6.0,2.0)-1.0));
    float M=litUse-C*0.5;
    vec3 rgb;
    if(h<1.0/6.0)rgb=vec3(C,X,0);else if(h<2.0/6.0)rgb=vec3(X,C,0);
    else if(h<3.0/6.0)rgb=vec3(0,C,X);else if(h<4.0/6.0)rgb=vec3(0,X,C);
    else if(h<5.0/6.0)rgb=vec3(X,0,C);else rgb=vec3(C,0,X);
    rgb+=M;
    vColor=vec4(rgb*(1.0+litUse*0.35),alpha);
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
// 非随机模型: 自定义色主导 (参考树叶); 随机模型保留程序化/贴图色
vec3 applyUserColor(vec3 baseCol){
    if(vAtlasColor != 0) return baseCol;
    if(vType==11u || vType==12u) return max(tintCol(), vec3(0.02));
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
    float fres = pow(clamp(1.0 - abs(p.y)*0.4, 0.0, 1.0), 3.5);
    float spec = pow(clamp(crest, 0.0, 1.0), 10.0) * fres * 1.2;
    vec3 body = vec3(0.05,0.12,0.20)*(0.5+0.5*fres);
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
    vec3 coreCol = applyUserColor(vec3(1.0, 0.98, 0.92));
    vec3 glowCol = applyUserColor(vec3(0.96, 0.92, 0.82));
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
            if(vAtlasColor==0) emit = applyUserColor(emit);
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
            albedo = applyUserColor(vec3(0.90,0.92,0.94));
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
            albedo = applyUserColor(dark);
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
            col *= (0.75 + vBlink * 0.25);
            col += tc.rgb * vGlow * 0.35;
        } else {
            // 自定义色: 形状=alpha, 颜色=用户色 (亮度随 alpha, 禁止满亮铺方块)
            col = tintCol();
            col = mix(col, vec3(1.0), clamp(tc.a * 0.55, 0.0, 0.55)); // 芯冲白
            col *= (0.75 + vBlink * 0.25);
            col += tintCol() * vGlow * 0.30;
        }
        // additive SRC_ALPHA,ONE: 直通色×形状alpha; 贴图边必须已归零
        fragColor=vec4(col, a);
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
static const char* kVS_ParticleMesh = R"GLSL(#version 430 core
layout(std430,binding=0) readonly buffer ParticleBuffer{ float particleData[]; };
layout(std430,binding=4) readonly buffer MeshData{vec4 meshVerts[];};
layout(std430,binding=5) readonly buffer MeshInfo{ivec4 meshInfo[16];};
uniform vec2 uScreenSize;
uniform int uCurrentType;
uniform float uTime;
uniform vec4 uTypeVfx[16]; // 雪花等: 蓬松/闪光/翻滚 → 尺寸与外观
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
if(type==11u)return vec3(1.0);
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
    // 烟/雾: w=随机上限; 每粒子用 seed 映射到 [30%,100%], 滑条立刻生效
    if(type==11u || type==12u){
        float szHi=max(uTypeVfx[type].w, 0.0);
        float tSz=fract(seed*0.01713+seed*0.00137);
        size=mix(szHi*0.30, szHi, tSz);
        size=clamp(size, 0.0, 1000.0);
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
            // 宽辉光域包细核 — Niagara 电弧需要横向空间
            ext = vec3(1.15, 2.5, 1.15);
            pitch = 0.0; roll = 0.0;
        } else if(type==10u){
            float rise = clamp(max(pVel.y,0.0)/140.0, 0.0, 1.2);
            // 略不规则竖长域 (非正圆柱桶)
            ext = vec3(0.7+0.2*ageLoc, 1.9+0.45*rise, 0.65+0.18*ageLoc);
            pitch = 0.0; roll = 0.0;
        } else if(type==11u || type==12u){
            // 盒略放大作 raymarch 容器; 云外形必须在盒内收光, 禁止吃到 ±1 竖切边
            ext = vec3(1.22, 1.22, 1.22);
            pitch = 0.0; roll = 0.0;
        } else if(type==6u){
            ext = vec3(1.15, 1.05, 1.15); // 加大雪晶包围盒, 避免裁切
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
    if(type==7u){
        if(splashW >= 1.5) sizeMul = 1.2;       // 同独立水波
        else if(splashW >= 0.5) sizeMul = 0.345; // 同独立水花(缩小后)
        else sizeMul = 1.15;
    }
    if(type==9u) sizeMul = 1.4;
    if(type==10u) sizeMul = 1.35;
    if(type==11u || type==12u) sizeMul = 1.0; // 尺寸只听「大小」/sizeBase, 勿被柔软度劫持
    if(type==14u) sizeMul = 0.345; // 原 1.15, 减小70%
    if(type==15u) sizeMul = 1.2;
    if(type==6u){
        // 蓬松度轻微影响尺寸; 默认 sizeBase=60
        float fluff=clamp(uTypeVfx[6].x,0.0,1.5);
        sizeMul=mix(0.85,1.25,fluff/1.5);
    }
    if(type==8u) sizeMul = 1.4;
    if(isVol){
        float cap=64.0;
        if(type==7u){
            if(splashW < 0.5) cap=28.0;
            else if(splashW < 1.5) cap=32.0; // 雨配套水花可见 (size~70*0.345)
            else cap=130.0; // 同独立水波
        }
        else if(type==9u) cap=160.0;
        else if(type==10u) cap=96.0;
        else if(type==11u||type==12u) cap=1000.0; // 与UI大小上限一致
        else if(type==15u) cap=130.0;
        else if(type==14u) cap=26.0; // 原 88, 减小70%
        else if(type==8u) cap=42.0;
        else if(type==6u) cap=120.0;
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
 // 云雾: L=1 时 HSL 无色相; 有饱和度时压低 L 让自定义色可见
 float litUse=lit;
 if((type==11u||type==12u) && sat>0.04) litUse=min(lit, 0.78);
 vColor=vec4(hsl2rgb(mod(hue,360.0)/360.0,litUse,sat)*(1.0+litUse*0.35),alpha);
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
uniform int uSceneUVMode; // 0=全屏UV, 1=图片UV(uImgRect)
uniform vec4 uImgRect; // FBO 像素: left, bottom, width, height (gl_FragCoord 空间)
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
float volSoftEllipsoidCloud(vec3 p, vec3 scale, float fallK){
 float r2=dot(p*scale, p*scale);
 return exp(-r2*fallK);
}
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
 float softN=clamp(soft/1.5, 0.0, 1.0);
 float softEff=clamp(softN+(edgeWiden-1.0)*0.08, 0.0, 1.0);
 // 用近球形度量, 避免 scl 把某一轴拉到盒壁
 float r=length(p*scl);
 // 最软也要 fallK≥3.2 / rHi≤0.78, 否则填满盒子 → 左右竖切边
 float fallK=mix(9.0, 3.4, softEff);
 if(style==1) fallK=mix(8.2, 3.8, softEff);
 if(style==0) fallK=mix(8.5, 3.6, softEff);
 float rLo=mix(0.26, 0.42, softEff);
 float rHi=mix(0.58, 0.76, softEff);
 if(style==1){ rLo=mix(0.22, 0.38, softEff); rHi=mix(0.52, 0.72, softEff); }
 float rKill=1.0-smoothstep(rLo, rHi, r);
 // 额外保险: 靠近盒壁强制灭 dens
 float boxR=length(p);
 float boxKill=1.0-smoothstep(0.72, 0.88, boxR);
 float env=volSoftEllipsoidCloud(p, scl, fallK)*rKill*boxKill;
 float t=(eRate<=1e-5)?0.0:(uTime*eRate);
 float freq=(style==0)?2.00:((style==1)?1.50:((style==2)?1.55:1.35));
 vec3 q=p*scl*freq + vec3(seed*0.011, seed*0.006, seed*0.015);
 vec3 q2=p*scl*(freq*2.10) + vec3(seed*0.019, 0.0, seed*0.010);
 vec3 q3=p*scl*(freq*3.40) + vec3(seed*0.027, seed*0.013, 0.0);
 if(t>0.0){
  float rise=(style==0)?1.20:((style==1)?0.50:0.85);
  q+=vec3(t*0.40, -t*rise, t*0.30);
  q2+=vec3(-t*0.28, -t*rise*0.65, t*0.50);
  q3+=vec3(t*0.20, -t*rise*0.40, -t*0.28);
  float tw=t*((style==0)?0.50:0.26);
  vec3 w=vec3(perlin3D(q*0.40+vec3(tw,0.0,0.0)),
              perlin3D(q*0.40+vec3(0.0,tw+19.0,0.0)),
              perlin3D(q*0.40+vec3(0.0,0.0,tw+37.0)));
  q+=w*(0.20+0.55*clamp(eRate,0.0,1.5));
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
  // 白云 — 锁定现状, 禁止改动
  float fluff=n*0.42+n2*0.40+n3*0.18;
  body=mix(0.02, 1.25, smoothstep(0.28, 0.68, fluff))*mix(0.25, 1.0, n2);
 } else if(style==2){
  // 雾气: 薄纱仍可见
  body=mix(0.14, 1.00, n)*mix(0.28, 1.0, n2)*mix(0.50, 1.0, n3);
 } else {
  // 毒气等
  float carve=smoothstep(0.20, 0.68, n2);
  body=mix(0.16, 1.20, n)*mix(0.30, 1.0, carve)*mix(0.50, 1.0, n3);
 }
 body*=mix(1.0, mix(0.45, 1.0, n2), clamp(wispy,0.0,1.0)*0.55);
 body=clamp(body, 0.0, 1.30);
 return env*body*max(densAmt, 0.25);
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
 // 云雾/烟雾等: 非随机时 100% 用面板色, 禁止再跟白基底互混导致「调色无效」
 if(vType==11u || vType==12u) return max(vColor.rgb, vec3(0.02));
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
  float fres=pow(ndv, 4.0);
  emitCol=applyUserColor(vec3(0.03,0.08,0.14)*(0.45+0.55*fres));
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
  float fres=pow(clamp(1.0-abs(p.z)*1.2,0.0,1.0), 3.5);
  // 仅暗体密度; 白高光只在最终折射 pass (crest 只影响吸收厚薄)
  emitCol=applyUserColor(vec3(0.03,0.08,0.13)*(0.45+0.55*fres));
  absorb=dens*(0.28+0.10*clamp(crest,0.0,1.0));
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
  vec3 colCore=applyUserColor(vec3(0.75,0.88,1.0));
  vec3 colGlow=applyUserColor(vec3(0.35,0.55,1.0));
  vec3 colHalo=applyUserColor(vec3(0.22,0.28,0.75));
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
  emitCol=applyUserColor(fireBody(temp)*(1.8+1.0*fInt));
  absorb=dens*0.65;
 } else if(type==11u){
  // 蒸汽/云雾: 各模型形态必须可辨 — 蒸汽细丝 ≠ 白云积云 ≠ 雾气薄纱
  int sv=clamp(vTexIdx-112, 0, 9);
  float sDens=clamp(uTypeVfx[11].x,0.0,1.5);
  float sSoft=clamp(uTypeVfx[11].y,0.0,1.5);
  float eCtrl=clamp(uTypeVfx[11].z,0.0,1.5);
  float eRate=(eCtrl<0.01)?0.0:(eCtrl*eCtrl*0.35);
  float densMul=1.0, absMul=0.55;
  float edgeW=1.0, wispy=0.45;
  int style=3;
  vec3 scl=vec3(1.0);
  vec3 albedo=vec3(1.0);
  bool brightCloud=true;
  // 白云01/02 (sv4/5) 参数锁定不动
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
  } else if(sv==4){ // 白云01 — 锁定
   densMul=1.25; absMul=1.00; scl=vec3(1.05,1.05,1.05);
   edgeW=0.95; wispy=0.60; style=1;
  } else if(sv==5){ // 白云02 — 锁定
   densMul=1.20; absMul=0.95; scl=vec3(0.98,1.12,0.98);
   edgeW=1.05; wispy=0.55; style=1;
  } else if(sv==6){ // 乌云01
   densMul=1.25; absMul=0.95; brightCloud=false; albedo=vec3(0.28,0.30,0.34);
   edgeW=1.10; wispy=0.40; style=1; scl=vec3(1.05,1.02,1.05);
  } else if(sv==7){ // 乌云02
   densMul=1.20; absMul=0.98; brightCloud=false; albedo=vec3(0.18,0.20,0.24);
   edgeW=1.05; wispy=0.45; style=1; scl=vec3(1.02,1.00,1.02);
  } else if(sv==8){ // 雾气01 — 薄于蒸汽, 弱于白云
   densMul=1.15; absMul=0.52; scl=vec3(1.00,1.12,1.00);
   edgeW=1.15; wispy=0.40; style=2;
  } else { // 雾气02
   densMul=1.10; absMul=0.48; scl=vec3(0.98,1.15,0.98);
   edgeW=1.20; wispy=0.35; style=2;
  }
  float n=0.0;
  dens=volCloudCore(p, scl, max(sDens,0.35)*densMul, sSoft, eRate, vSeed, edgeW, wispy, style, n)*lifeGate;
  dens=clamp(dens, 0.0, 1.35);
  // 亮云固有色恒定 — 絮状只改 dens/alpha, 禁止边缘把 emit 压黑
  if(brightCloud) emitCol=applyUserColor(vec3(1.0));
  else emitCol=applyUserColor(albedo);
  absorb=dens*absMul;
 } else if(type==12u){
  // 烟雾: dens 管透明与结构; 固有色恒定亮度, 暗度滑条只定固有色
  int sv=clamp(vTexIdx-122, 0, 9);
  float smD=clamp(uTypeVfx[12].x,0.0,1.5);
  float smDark=clamp(uTypeVfx[12].y,0.0,1.5)/1.5;
  float eCtrl=clamp(uTypeVfx[12].z,0.0,1.5);
  float eRate=(eCtrl<0.01)?0.0:(eCtrl*eCtrl*0.35);
  float sSoft=0.90;
  float densMul=1.0, absBase=0.70;
  vec3 scl=vec3(1.0);
  vec3 lightSm=vec3(0.55,0.52,0.48), darkSm=vec3(0.04,0.035,0.03);
  if(sv==0){ densMul=1.15; absBase=0.90; lightSm=vec3(0.28,0.26,0.24); darkSm=vec3(0.02,0.018,0.015); }
  else if(sv==1){ densMul=1.30; absBase=1.05; lightSm=vec3(0.20,0.18,0.16); darkSm=vec3(0.01,0.01,0.008); }
  else if(sv==2){ densMul=1.00; absBase=0.65; lightSm=vec3(0.58); darkSm=vec3(0.14); }
  else if(sv==3){ densMul=0.95; absBase=0.60; scl=vec3(0.88,1.06,0.88); lightSm=vec3(0.52,0.54,0.58); darkSm=vec3(0.12,0.13,0.16); }
  else if(sv==4){ densMul=0.78; absBase=0.40; lightSm=vec3(0.90,0.90,0.88); darkSm=vec3(0.42); }
  else if(sv==5){ densMul=0.60; absBase=0.32; scl=vec3(0.82,1.10,0.82); lightSm=vec3(0.94); darkSm=vec3(0.52); }
  else if(sv==6){ densMul=1.12; absBase=0.80; lightSm=vec3(0.48,0.34,0.16); darkSm=vec3(0.08,0.05,0.02); }
  else if(sv==7){ densMul=1.20; absBase=0.78; lightSm=vec3(0.58,0.34,0.12); darkSm=vec3(0.10,0.04,0.02); }
  else if(sv==8){ densMul=1.00; absBase=0.72; lightSm=vec3(0.42,0.64,0.24); darkSm=vec3(0.08,0.16,0.04); }
  else { densMul=1.25; absBase=0.95; lightSm=vec3(0.42,0.24,0.14); darkSm=vec3(0.06,0.03,0.02); }
  float n=0.0;
  // 烟雾: 中等柔边+略碎絮, 与蒸汽细丝/白云积云区分
  dens=volCloudCore(p, scl, smD*densMul*1.20, sSoft, eRate, vSeed+3.0, 1.25, 0.55, 3, n)*lifeGate;
  dens=clamp(dens, 0.0, 1.45);
  float darkW=smDark;
  if(sv==4||sv==5) darkW*=0.40;
  // 固有色由暗度滑条决定, 不随边缘 n 变黑
  vec3 albedo=mix(lightSm, darkSm, darkW);
  if(sv==7) albedo=mix(albedo, vec3(0.70,0.28,0.06), 0.08);
  if(sv==9) albedo=mix(albedo, vec3(0.55,0.18,0.05), 0.10);
  emitCol=applyUserColor(albedo);
  absorb=dens*(absBase+0.35*darkW);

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
 int STEPS=9;
 if(vType==7u && vSplash<0.5) STEPS=7;
 else if(vType==9u) STEPS=9;
 else if(vType==10u) STEPS=10;
 else if(vType==11u||vType==12u) STEPS=12; // 雕刻软团: 够采样见内部, 不堆到洋葱环
 else if(vType==15u || (vType==7u && vSplash>=1.5)) STEPS=18; // 水波: 只提采样分辨率
 else if(vType==14u || (vType==7u && vSplash>=0.5 && vSplash<1.5)) STEPS=14;
 float stepLen=path/float(STEPS);
 vec3 accum=vec3(0.0); float transm=1.0;
 float peakDens=0.0; float softAccum=0.0;
 vec3 Ldir=normalize(vec3(0.3,0.85,0.35));
 float emitGain=2.4;
 if(vType==11u){
  int svG=clamp(vTexIdx-112, 0, 9);
  // 白云再×1.5; 蒸汽×3; 雾气×2
  if(svG==4||svG==5) emitGain=2.475*1.5;
  else if(svG==2||svG==3) emitGain=2.20;
  else if(svG>=8) emitGain=1.35*2.0; // 雾气
  else emitGain=1.45*3.0; // 水蒸气
 }
 if(vType==12u) emitGain=1.45;
 if(vType==9u) emitGain=2.0;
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
   // 单次廉价阴影估计 (禁止二次完整 dens)
   shadow=mix(0.55,1.0,clamp(0.4+pos.y*0.5,0.0,1.0));
  }
  // 云雾/烟雾: 边缘只靠 dens→alpha; 禁止 edgeW/阴影再乘暗颜色
  float edgeW=slim?1.0:((vType==11u||vType==12u)?1.0:smoothstep(0.0,0.5,sb));
  accum+=transm*emitCol*dens*stepLen*emitGain*shadow*edgeW;
  float absMul=(vType==11u||vType==12u)?1.0:1.7;
  transm*=exp(-absorb*stepLen*absMul*edgeW);
 }
 float lifeFade=smoothstep(0.0,0.05,vLifeRatio)*smoothstep(0.0,0.12,1.0-vLifeRatio*0.04);
 // 云雾/烟雾: dens 不乘寿命门; 在最终 alpha 上按寿命 25%/25% 线性淡入淡出
 if(vType==11u||vType==12u) lifeFade=volCloudLifeFade(clamp(vAge,0.0,1.0), clamp(vLifeRatio,0.0,1.0));
 float d0=(vType==7u&&vSplash<0.5)?0.0008:((vType==11u||vType==12u)?0.0010:0.0025);
 float d1=(vType==7u&&vSplash<0.5)?0.018:((vType==11u||vType==12u)?0.018:0.03);
 // 云雾 bodyFade 只看 dens (透明度), 不用盒 softAccum (那会造暗边/方边)
 float bodyFade=(vType==11u||vType==12u)
  ? smoothstep(d0,d1,peakDens)
  : smoothstep(d0,d1,peakDens)*smoothstep(0.01,0.25,softAccum);
 float rgbCap=(vType==11u)?1.65:1.8;
 rgb=min(accum*lifeFade, vec3(rgbCap));
 // 火焰额外色帽: 禁止通道顶到白
 if(vType==10u){
  float mx=max(rgb.r,max(rgb.g,rgb.b));
  if(mx>1.0) rgb*=1.0/mx;
  rgb=min(rgb, vec3(1.0,0.82,0.35));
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
  float fres=pow(clamp(1.0-abs(N.z),0.0,1.0), 2.4);
  float crest=pow(smoothstep(0.02, 0.12, gLen), 6.0)*fres;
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
   if(sv==4 || sv==5){
    // 白云 — 效果锁定, 禁止改动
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
    // 毒气/乌云
    float cap=(sv==6||sv==7)?0.48:0.90;
    float mx=max(rgb.r,max(rgb.g,rgb.b));
    if(mx>cap) rgb*=cap/mx;
    rgb=min(rgb, vec3(cap));
    float aBoost=(sv==2||sv==3)?1.45:1.25;
    alpha=clamp(alpha*aBoost, 0.0, 0.92);
   }
  } else {
   int sv=clamp(vTexIdx-122, 0, 9);
   float cap=0.42;
   if(sv==4 || sv==5) cap=0.82;
   else if(sv==2 || sv==3) cap=0.55;
   else if(sv==8) cap=0.58;
   else if(sv==6 || sv==7 || sv==9) cap=0.48;
   else cap=0.32;
   rgb*=(sv==4 || sv==5) ? 0.72 : 0.52;
   float mx=max(rgb.r,max(rgb.g,rgb.b));
   if(mx>cap) rgb*=cap/mx;
   alpha=clamp(alpha*1.35, 0.0, 0.95);
  }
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
 // 雨丝走全屏 FS; mesh 雨不画 (落地水花/水波也由全屏 rain FS 负责)
 if(vType==7u) discard;
 float endFade=smoothstep(0.0,0.1,vLifeRatio);
 // 体积: 靠 dens 软边界消盒轮廓
 // 雪/雹/雾烟火: 只画朝向相机的壳体(防双层), 射线已从该面射入 → 翻面仍可见
 if(vType==6u||vType==7u||vType==8u||vType==9u||vType==10u||vType==11u||vType==12u||vType==14u||vType==15u){
  if((vType==6u||vType==8u||vType==11u||vType==12u||vType==10u) && !gl_FrontFacing) discard;
  vec3 rgb; float a;
  volumetricRaymarchAll(rgb,a);
  if(vType==14u||(vType==7u&&vSplash>=0.5&&vSplash<1.5)){
   a*=0.85;
   if(!gl_FrontFacing) a*=0.5;
  } else if(vType==15u || (vType==7u && vSplash>=1.5)){
   a *= gl_FrontFacing ? 0.78 : 0.35;
  }
  // 云雾/烟雾: 预乘 over — 亮云 rgb 已是固有色, *a 得白软边 (禁止边缘灰 rgb 造成黑圈)
  if(vType==11u||vType==12u){
   vec3 col=clamp(rgb, 0.0, 1.0);
   float aOut=clamp(a, 0.0, 1.0);
   if(aOut<0.002)discard;
   fragColor=vec4(col*aOut, aOut);
  } else {
   if(a<0.004)discard;
   if(vType==9u) fragColor=vec4(rgb*min(a,1.0), a);
   else fragColor=vec4(rgb*a, a);
  }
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
uniform vec3 uRainColor;
uniform int uUseCustomColor; // 1=非随机模型用自定义色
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

// 返回: x=暗玻璃水体(含水花), y=脊线高光
// 水花=早期冠溅; 水波=后期环(密度×2, 大小×0.5); 底部10%; 暗部亮度<50%; 粗细最多+50%尺寸
vec2 groundImpacts(vec2 uv, float lean, float inten, float splashStr, float streak){
  if(splashStr < 0.001) return vec2(0.0);
  float streakN = clamp(streak / 1.5, 0.0, 1.0);
  float sizeMul = 1.0 + 0.5 * streakN; // 雨丝粗细 → 尺寸最多 +50%
  float sm = sizeMul * 0.5 * 2.0;      // 水波基准尺度 ×2
  float smSpl = (sizeMul * 0.5) * 0.3; // 水花大小 ×0.3 (不跟水波放大)
  float body = 0.0;
  float crestAcc = 0.0;
  // 密度×2; 生命周期×3 → rate÷3
  float rate = mix(2.2, 7.0, clamp(inten * 0.65, 0.0, 1.0)) * 2.0 / 3.0;
  float str = clamp(splashStr, 0.0, 1.5);
  for(int k=0;k<16;k++){
    float fk = float(k);
    float phase = uTime * rate * (0.38 + 0.07 * fk) + fk * 0.37;
    float id = floor(phase);
    float age = fract(phase);
    float envelope = smoothstep(0.0, 0.06, age) * smoothstep(1.0, 0.40, age);
    float rnd = hash21(vec2(id, fk * 3.7));
    if(rnd > mix(0.55, 0.22, clamp(inten * 0.5, 0.0, 1.0))) continue;
    float px = fract(hash21(vec2(id + 2.1, fk)) + lean * 0.08);
    float gY = hash21(vec2(id + 5.3, fk + 1.9)) * 0.10;
    // 暗部: 落点亮度<50% (与折射同一 top-down UV)
    if(uHasScene != 0){
      vec2 sUV = clamp(vec2(px, 1.0 - gY), 0.0, 1.0);
      float lum = dot(texture(uSceneTex, sUV).rgb, vec3(0.299, 0.587, 0.114));
      if(lum >= 0.5) continue;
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
  float gate = smoothstep(0.14, 0.0, uv.y); // 底部带
  return vec2(body * gate, crestAcc * gate);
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
    // === 标准 splashStr 公式; 密度项×2 ===
    float splashStr = clamp(uSplash * 0.85 + densMul * 0.35 * 2.0, 0.0, 1.5);
    // 生成率跟 inten, 密度×2 同步抬升有效强度驱动
    float intenEff = clamp(inten * mix(1.0, 2.0, clamp(densMul/1.5, 0.0, 1.0)), 0.0, 2.5);
    vec2 gi = groundImpacts(uv, lean, intenEff, splashStr * mix(0.7, 1.3, clamp(intenEff,0.0,1.0)), uStreak);
    float rainA = a;
    // 对比度再×2 → 相对原版共×4
    float bodyW = clamp(gi.x * 0.85 * 4.0, 0.0, 0.90);
    float crestW = clamp(gi.y * 0.90 * 4.0, 0.0, 0.98);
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
      float baseLum = dot(texture(uSceneTex, clamp(baseUV, 0.0, 1.0)).rgb, vec3(0.299,0.587,0.114));
      bool pixelDark = (uHasScene == 0) || (baseLum < 0.5);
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
    a *= clamp(uOpacity, 0.0, 1.0);
    a = clamp(a, 0.0, 1.0);
    if(a < 0.01) discard;
    vec3 rainCol = (uUseCustomColor != 0) ? uRainColor : vec3(0.72, 0.80, 0.90);
    float op = max(uOpacity, 0.001);
    vec3 premul = rainCol * (rainA * op) + waterRgb * (waterA * op);
    fragColor = vec4(premul, a);
    return;
  }
  a *= clamp(uOpacity, 0.0, 1.0);
  a = clamp(a, 0.0, 1.0);
  if(a < 0.01) discard;
  vec3 col = (uUseCustomColor != 0) ? uRainColor : vec3(0.78, 0.84, 0.92);
  fragColor = vec4(col * a, a);
}
)GLSL";

} // namespace particles
