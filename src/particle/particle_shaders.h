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
// 数据布局 (每粒子5*vec4=80字节):
//   posSize    xyz=3D pos, w=size
//   velLife    xyz=3D vel, w=life
//   rotation   x=roll, y=pitch, z=initLife, w=rollVel
//   angVel     x=pitchVel, y=seed, z=flatness, w=yawVel
//   typeColor  x=type, y=texIdx, z=hue, w=lightness
// ============================================================================

namespace particles {

// === Compute Shader: 3D空气动力学物理步进 ===
static const char* kCS_Physics = R"GLSL(#version 430 core
layout(local_size_x = 64) in;

struct Particle {
    vec4 posSize; vec4 velLife; vec4 rotation; vec4 angVel; vec4 typeColor;
};
layout(std430, binding = 0) buffer ParticleBuffer { Particle particles[]; };
layout(std430, binding = 1) buffer FreeList { uint freeIndices[]; };
layout(std430, binding = 2) buffer Counters { uint freeCount; uint aliveCount; };

layout(std140) uniform Env {
    vec4 uWindBase, uWindParams, uGround, uBoundsMin, uBoundsMax, uFrameParams;
    vec4 uCollision; // x=luminanceThreshold, y=bounce, z=friction, w=screenW
    vec4 uCollision2; // x=screenH, y=windowX, z=windowY, w=enablePixelCollision
    vec4 uTypePhysics[16]; // per type: x=gravity, y=drag, z=windFactor, w=turbFactor
};
// 背景碰撞纹理 (FBO alpha通道)
uniform sampler2D uCollisionTex;

vec3 hash33(vec3 p){p=vec3(dot(p,vec3(127.1,311.7,74.7)),dot(p,vec3(269.5,183.3,246.1)),dot(p,vec3(113.5,271.9,124.6)));return -1.0+2.0*fract(sin(p)*43758.5453123);}
float perlin3D(vec3 p){vec3 i=floor(p),f=fract(p);vec3 u=f*f*(3.0-2.0*f);return mix(mix(mix(dot(hash33(i),f),dot(hash33(i+vec3(1,0,0)),f-vec3(1,0,0)),u.x),mix(dot(hash33(i+vec3(0,1,0)),f-vec3(0,1,0)),dot(hash33(i+vec3(1,1,0)),f-vec3(1,1,0)),u.x),u.y),mix(mix(dot(hash33(i+vec3(0,0,1)),f-vec3(0,0,1)),dot(hash33(i+vec3(1,0,1)),f-vec3(1,0,1)),u.x),mix(dot(hash33(i+vec3(0,1,1)),f-vec3(0,1,1)),dot(hash33(i+vec3(1,1,1)),f-vec3(1,1,1)),u.x),u.y),u.z);}
float fbm3(vec3 p){float v=0.0,a=0.5;for(int i=0;i<4;i++){v+=a*perlin3D(p);p*=2.0;a*=0.5;}return v;}

void main(){
    uint idx=gl_GlobalInvocationID.x;
    if(idx>=uint(uFrameParams.y))return;
    Particle p=particles[idx];
    if(p.velLife.w<=0.0)return;

    float dt=uFrameParams.x;
    uint type=uint(p.typeColor.x);
    float seed=p.angVel.y;
    float shapeParam=p.angVel.z;  // 叶子=aspect ratio, 其他=flatness
    vec3 pos=p.posSize.xyz; vec3 vel=p.velLife.xyz;
    float life=p.velLife.w, initLife=p.rotation.z, size=p.posSize.w;
    float roll=p.rotation.x, pitch=p.rotation.y;
    float rollVel=p.rotation.w, pitchVel=p.angVel.x, yawVel=p.angVel.w;

    // 类型物理参数
    vec4 tp = uTypePhysics[min(type, 15u)];
    float gravity = tp.x;
    float drag = tp.y;
    float windFactor = tp.z;
    float turbFactor = tp.w;

    // === 每粒子独立随机参数 ===
    float seedA = fract(sin(seed * 0.013) * 43758.5453);
    float seedB = fract(sin(seed * 0.0291) * 16384.0 + 0.5);
    float seedC = fract(sin(seed * 0.0737) * 8192.0 + 0.3);
    vec3 noiseOffset = vec3(seedA*500.0, seedB*500.0, seedC*500.0);
    float flutterFreq = 2.0 + seedA * 5.0 + seedB * 3.0;
    float massInv = 0.5 + seedB * 1.5;
    gravity *= (0.5 + seedA * 1.0);
    drag *= (0.6 + seedB * 0.8);
    windFactor *= (0.4 + seedC * 1.4);
    turbFactor *= (0.5 + seedA * 1.2);

    float speed=length(vel);
    vec3 velDir=speed>0.01?vel/speed:vec3(0,-1,0);

    // === 形状参数化空气动力学 ===
    // shapeParam含义:
    //   type=0(Leaf)/1(Petal): aspect ratio = width/length
    //     <0.3 = 细长叶(柳/竹): 偏航摆动+侧滑, 低翻滚
    //     0.3~0.8 = 中等叶: 混合运动
    //     >0.8 = 宽叶(枫/银杏): 端对端翻滚+螺旋下降
    //   type>=2: flatness (0=非扁平, 1=扁平)
    float aspectOrFlat = shapeParam;
    bool isFlat = aspectOrFlat > 0.1;
    // 对叶子/花瓣: 提取aspect ratio和flatness
    float aspect = (type<=1u) ? aspectOrFlat : 1.0;  // aspect ratio
    float flatNess = (type<=1u) ? 1.0 : aspectOrFlat; // 其他类型用flatness

    float dragCoeff=drag; vec3 aeroForce=vec3(0);
    float aeroTorqueRoll=0.0, aeroTorquePitch=0.0, aeroTorqueYaw=0.0;

    if(isFlat && speed>0.1){
        float sinP=sin(pitch), cosP=cos(pitch);

        // === 阻力: 随迎风面积变化 ===
        float aoa = abs(sinP); // 迎角=|sin(pitch)|
        // 细长叶: 边缘对风时阻力极低(流线型), 正面时阻力中等
        // 宽叶: 边缘对风时阻力低, 正面时阻力高
        float edgeDrag = mix(0.04, 0.15, aspect);   // 细长=0.04, 宽=0.15
        float faceDrag = mix(0.4, 1.2, aspect);     // 细长=0.4, 宽=1.2
        dragCoeff = drag * mix(edgeDrag, faceDrag, aoa);

        // === 升力: 宽叶有显著升力(滑翔), 细长叶升力小 ===
        float cl = sin(2.0*aoa) * mix(0.1, 0.8, aspect);
        vec3 up=vec3(0,1,0);
        vec3 cross1=cross(velDir,up);
        float cross1Len=length(cross1);
        if(cross1Len>0.01){
            vec3 ln=normalize(cross(cross1/cross1Len,velDir));
            aeroForce += ln * cl * speed * speed * 0.03;
        }

        // === 滑翔效应: 宽叶在低速时滑翔, 产生向上力对抗重力 ===
        float glide = mix(0.0, 0.5, aspect) * max(0.0, cosP) * min(speed*0.01, 1.0);
        aeroForce.y += gravity * glide; // 对抗部分重力

        // === 不规则漂移: stall-glide-stall循环 ===
        // 真实落叶: 加速→失速→滑翔→再加速, 周期约2-4秒
        float stallPhase = sin(uWindParams.z * (1.0 + seedA*0.5) + seed*5.0);
        float stallFactor = 0.5 + 0.5 * stallPhase; // 0~1
        // 失速时: 大幅横向漂移(用fbm噪声方向)
        vec3 stallDir = vec3(
            fbm3(pos*0.02 + noiseOffset + uWindParams.z*0.3),
            fbm3(pos*0.02 + noiseOffset + uWindParams.z*0.3 + 30.0),
            fbm3(pos*0.02 + noiseOffset + uWindParams.z*0.3 + 60.0)
        );
        aeroForce += stallDir * stallFactor * speed * turbFactor * 5.0 * massInv;
        // 滑翔时: 小幅修正(回到稳定)
        aeroForce -= stallDir * (1.0-stallFactor) * speed * 0.5;

        // === 湍流推力: 每粒子独立噪声 ===
        vec3 np = pos*0.04 + noiseOffset + uWindParams.z;
        vec3 dn = vec3(fbm3(np), fbm3(np+50.0), fbm3(np+100.0));
        aeroForce += dn * speed * turbFactor * 4.0 * massInv;

        // === 气动扭矩: 形状决定旋转模式 ===
        float sf = min(speed*0.3, 3.0);
        if(type<=1u && aspect < 0.3){
            // === 细长叶(柳/竹): 偏航摆动为主, 像钟摆/旗帜 ===
            // 偏航: 垂直于下落方向的左右摆动
            float yawDrive = sin(uWindParams.z * flutterFreq + seed*10.0) * 3.0;
            float yawNoise = perlin3D(vec3(seed*0.1, uWindParams.z*0.8, pos.y*0.005) + noiseOffset*0.01);
            aeroTorqueYaw = yawDrive + yawNoise * turbFactor * 4.0;
            // 微弱pitch(不翻滚, 只是微微俯仰)
            aeroTorquePitch = cosP * sf * 0.2 + sin(uWindParams.z*flutterFreq*0.5+seed)*0.3;
            // 几乎不roll
            aeroTorqueRoll = perlin3D(vec3(seed*0.3, uWindParams.z*0.2, pos.x*0.01))*0.3;
        } else if(type<=1u && aspect > 0.8){
            // === 宽叶(枫/银杏): 端对端翻滚+螺旋 ===
            // 宽叶fall like coins: pitch翻滚 + yaw自旋 = 螺旋下降
            float tumble = perlin3D(vec3(seed*0.1, uWindParams.z*0.5, pos.y*0.01) + noiseOffset*0.01);
            aeroTorquePitch = (gravity*0.4 - cosP*sf*0.6) + tumble*turbFactor*4.0;
            aeroTorqueYaw = sin(uWindParams.z*2.0 + seed*8.0) * 2.0; // 自旋
            aeroTorqueRoll = perlin3D(vec3(seed*0.2, uWindParams.z*0.3, pos.x*0.01) + noiseOffset*0.02) * sf * 1.0;
            // 颤振
            aeroTorquePitch += sin(uWindParams.z*flutterFreq+seed*10.0)*0.4;
        } else {
            // === 中等叶/花瓣/其他: 混合运动 ===
            float pn = perlin3D(vec3(seed*0.1, uWindParams.z*0.5, pos.y*0.01) + noiseOffset*0.01);
            aeroTorquePitch = (gravity*0.3 - cosP*sf*0.5) + pn*turbFactor*3.0;
            float rn = perlin3D(vec3(seed*0.2, uWindParams.z*0.3, pos.x*0.01) + noiseOffset*0.02);
            aeroTorqueRoll = rn * sf * 1.0;
            aeroTorqueYaw = sin(uWindParams.z*flutterFreq*0.6 + seed*12.0) * 1.5;
            aeroTorquePitch += sin(uWindParams.z*flutterFreq+seed*10.0)*0.4;
        }
    }

    // === 风场(3D Perlin) + 每粒子独立噪声 ===
    vec3 wp = pos*uWindParams.x + vec3(0, uWindParams.z*uWindParams.y, 0) + noiseOffset*0.1;
    vec3 wn = vec3(perlin3D(wp), perlin3D(wp+vec3(100)), perlin3D(wp+vec3(200)));
    vec3 windForce = (uWindBase.xyz*100.0 + wn*uWindBase.w*50.0*turbFactor) * windFactor;

    // === 合力 ===
    vec3 accel=vec3(0);
    accel.y -= gravity;
    accel += windForce * massInv;
    accel += aeroForce;
    accel -= velDir * dragCoeff * speed;
    vec3 turbPos = pos*0.03 + noiseOffset + uWindParams.z;
    vec3 turb = vec3(perlin3D(turbPos), perlin3D(turbPos+30.0), perlin3D(turbPos+60.0)) * turbFactor;
    accel += turb * massInv;

    // 积分
    vel += accel*dt; pos += vel*dt;

    // 视图跟随
    pos.xy += uFrameParams.zw;

    // === 旋转积分: 3轴完整旋转 ===
    float pitchDamp = isFlat ? mix(0.88, 0.96, seedB) : 0.5;
    pitchVel += aeroTorquePitch*dt; pitchVel *= pitchDamp;
    pitch += pitchVel*dt; pitch = mod(pitch+3.14159265, 6.2831853)-3.14159265;

    float rollDamp = mix(0.92, 0.97, seedC);
    rollVel += aeroTorqueRoll*dt; rollVel *= rollDamp; roll += rollVel*dt;

    // Yaw旋转 (独立积分, 投影到billboard的roll上)
    float yawDamp = mix(0.90, 0.96, seedA);
    yawVel += aeroTorqueYaw*dt; yawVel *= yawDamp;
    roll += yawVel*dt * 0.3;  // yaw投影到billboard的roll上 (不修改rollVel, 避免耦合)

    life-=dt;
    if(pos.y<uGround.x){
        pos.y=uGround.x;
        if(uGround.y>0.0){vel.y=-vel.y*uGround.y;vel.x*=0.6;vel.z*=0.6;pitchVel*=0.3;rollVel*=0.3;}
        else vel=vec3(0);
        life-=dt*3.0;
    }

    // === 背景像素边界碰撞检测 (亮度梯度Sobel边缘分析) ===
    // 机制: 类似像素分析识别线框 — 不检测alpha, 而是通过亮度梯度检测图像边界
    // 屏幕平面碰撞只造成阻顿: XY方向减速+向Z方向推开
    // 粒子是3D的, 障碍物是2D的, 所以粒子可以通过Z轴绕过
    if(uCollision2.w>0.5) {
        vec2 screenUV = (pos.xy / vec2(uCollision.w, uCollision2.x)) + 0.5;
        screenUV.y = 1.0 - screenUV.y;
        if(screenUV.x>=0.0 && screenUV.x<=1.0 && screenUV.y>=0.0 && screenUV.y<=1.0) {
            // 采样亮度 (RGBA→Luminance, ITU-R BT.601)
            vec2 eps = 1.0 / vec2(uCollision.w, uCollision2.x);
            vec4 c0 = texture(uCollisionTex, screenUV);
            float lum0 = dot(c0.rgb, vec3(0.299, 0.587, 0.114)) * c0.a;
            // 亮度 > 阈值 = 像素被占据 (有图像内容)
            if(lum0 > uCollision.x) {
                // Sobel梯度: 3x3采样计算亮度梯度方向
                vec4 cR = texture(uCollisionTex, screenUV + vec2(eps.x, 0.0));
                vec4 cL = texture(uCollisionTex, screenUV - vec2(eps.x, 0.0));
                vec4 cU = texture(uCollisionTex, screenUV + vec2(0.0, eps.y));
                vec4 cD = texture(uCollisionTex, screenUV - vec2(0.0, eps.y));
                float lumR = dot(cR.rgb, vec3(0.299,0.587,0.114)) * cR.a;
                float lumL = dot(cL.rgb, vec3(0.299,0.587,0.114)) * cL.a;
                float lumU = dot(cU.rgb, vec3(0.299,0.587,0.114)) * cU.a;
                float lumD = dot(cD.rgb, vec3(0.299,0.587,0.114)) * cD.a;
                // 梯度向量 (指向亮度增加方向)
                vec2 grad = vec2(lumR - lumL, lumU - lumD);
                float glen = length(grad);
                if(glen > 0.005) {
                    // 法线 = 梯度反方向 (指向空白区域)
                    vec2 normal2d = -grad / glen;
                    float vdotn2d = dot(vel.xy, normal2d);
                    if(vdotn2d < 0.0) {
                        // XY方向: 部分反弹(阻顿, 非完全停止)
                        vel.xy -= (0.5+uCollision.y*0.5) * vdotn2d * normal2d;
                        // 切向摩擦
                        vec2 tangent2d = vel.xy - dot(vel.xy, normal2d)*normal2d;
                        vel.xy -= tangent2d * (1.0-uCollision.z) * 0.5;
                        // Z方向: 轻柔推离屏幕平面 (粒子3D绕过2D障碍)
                        // 不用常量+5.0, 改为纯比例推力 + Z阻尼, 避免累积导致粒子飞出Z边界
                        vel.z += abs(vdotn2d) * 0.15;
                        vel.z = clamp(vel.z, -150.0, 150.0); // Z速度上限
                    }
                    // 沿法线推离边界 (微调, 避免振荡)
                    pos.xy += normal2d * 0.8;
                }
            }
        }
    }

    // === 窗口边界碰撞 (CPU GetWindowRect获取, 阻顿非停止) ===
    // 窗口边缘是2D障碍, 粒子3D可绕过 → 只阻顿, 不停止
    {
        vec2 halfScreen = vec2(uCollision.w, uCollision2.x) * 0.5;
        // 左边界
        if(pos.x < -halfScreen.x && vel.x < 0.0) {
            vel.x = -vel.x * (0.3 + uCollision.y * 0.3); // 弱反弹
            vel.z += abs(vel.x) * 0.1; // 轻柔Z推开
            vel.z = clamp(vel.z, -150.0, 150.0);
            pos.x = -halfScreen.x;
        }
        // 右边界
        if(pos.x > halfScreen.x && vel.x > 0.0) {
            vel.x = -vel.x * (0.3 + uCollision.y * 0.3);
            vel.z += abs(vel.x) * 0.1;
            vel.z = clamp(vel.z, -150.0, 150.0);
            pos.x = halfScreen.x;
        }
        // 上边界
        if(pos.y > halfScreen.y && vel.y > 0.0) {
            vel.y = -vel.y * (0.3 + uCollision.y * 0.3);
            vel.z += abs(vel.y) * 0.1;
            vel.z = clamp(vel.z, -150.0, 150.0);
            pos.y = halfScreen.y;
        }
        // 注: 下边界=地面碰撞(uGround), 可完全反弹/停止
    }

    bool oob=pos.x<uBoundsMin.x||pos.x>uBoundsMax.x||pos.y<uBoundsMin.y||pos.y>uBoundsMax.y||pos.z<uBoundsMin.z||pos.z>uBoundsMax.z;
    if(life<=0.0||oob){
        uint slot=atomicAdd(freeCount,1);
        if(slot<uint(uFrameParams.y))freeIndices[slot]=idx;
        atomicAdd(aliveCount,1u); p.velLife.w=0.0;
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
struct Particle{vec4 posSize,velLife,rotation,angVel,typeColor;};
layout(std430,binding=0) buffer ParticleBuffer{Particle particles[];};
layout(std430,binding=1) buffer FreeList{uint freeIndices[];};
layout(std430,binding=2) buffer Counters{uint freeCount;uint aliveCount;};
struct EmitterGPU{vec4 posShape,sizeDir,velParams,typeParams,lifeParams,emitParams,extraParams,dirCone;};
layout(std140) uniform EmitUniform{uint uEmitterCount,uMaxParticles,uPad0,uPad1;};
layout(std430,binding=3) readonly buffer EmitterBuffer{EmitterGPU emitters[];};
uint rngState;
uint xs(){rngState^=rngState<<13;rngState^=rngState>>17;rngState^=rngState<<5;return rngState;}
float rnd(){return float(xs())/4294967296.0;}
void main(){
    uint ei=gl_GlobalInvocationID.x; uint acc=0; int em=-1; uint li=0;
    for(uint i=0;i<uEmitterCount;i++){uint c=uint(emitters[i].emitParams.x);if(ei<acc+c){em=int(i);li=ei-acc;break;}acc+=c;}
    if(em<0)return;
    // 从空闲栈pop: 原子递减freeCount, 取栈顶索引
    // freeCount=空闲粒子数, freeIndices[0..freeCount-1]=可用索引
    uint prevFree=atomicAdd(freeCount,0xFFFFFFFFu); // 原子递减
    if(prevFree==0u||prevFree>uMaxParticles){atomicAdd(freeCount,1u);return;} // 栈空或下溢
    uint pi=freeIndices[prevFree-1u]; if(pi>=uMaxParticles){atomicAdd(freeCount,1u);return;}
    EmitterGPU e=emitters[em];
    rngState=uint(pi*2654435761u+ei*40503u+li*65521u+12345u);
    vec3 pos=e.posShape.xyz; uint sh=uint(e.posShape.w); vec3 sz=e.sizeDir.xyz;
    if(sh==1)pos+=vec3((rnd()-0.5)*sz.x,(rnd()-0.5)*sz.y,(rnd()-0.5)*sz.z);
    else if(sh==2){float t=rnd()*6.2832,ph=acos(2.0*rnd()-1.0),r=pow(rnd(),1.0/3.0);pos+=vec3(r*sin(ph)*cos(t)*sz.x,r*sin(ph)*sin(t)*sz.y,r*cos(ph)*sz.z);}
    else if(sh==3){float a=rnd()*6.2832,r=sqrt(rnd());pos+=vec3(cos(a)*r*sz.x,0,sin(a)*r*sz.z);}
    else if(sh==5){float a=rnd()*e.dirCone.w,az=rnd()*6.2832,r=tan(a)*sz.y;pos+=vec3(cos(az)*r,0,sin(az)*r);}
    vec3 dir=e.dirCone.xyz; float cr=e.dirCone.w;
    if(cr>0.0){float t=rnd()*cr,ph=rnd()*6.2832;dir=normalize(dir+vec3(sin(t)*cos(ph),sin(t)*sin(ph),cos(t))*0.5);}
    float sp=e.emitParams.y+(rnd()-0.5)*2.0*e.emitParams.z;
    vec3 vel=dir*sp;
    float life=e.lifeParams.x+(rnd()-0.5)*2.0*e.lifeParams.y;
    float psize=e.lifeParams.z+(rnd()-0.5)*2.0*e.lifeParams.w;
    uint pt=uint(e.typeParams.x);
    // shapeParam编码: angVel.z
    // 对于叶子/花瓣: shapeParam = aspect ratio (length/width ratio, <1=长条, >1=宽圆)
    // 对于其他类型: shapeParam = flatness (0=非扁平, 1=扁平)
    float shapeParam=0, irv=0, ipv=0, iyv=0;
    // texIdx先计算(需要用于形状参数)
    // Leaf有11种(0-10), Petal有12种(0-11), 其余10种(0-9)
    float numVariants = (pt==0u) ? 11.0 : (pt==1u) ? 12.0 : 10.0;
    float texIdx = e.typeParams.y + floor(rnd()*numVariants);
    uint variant = uint(max(0.0, texIdx - e.typeParams.y));
    switch(pt){
        case 0: { // Leaf — aspect ratio决定空气动力学行为
            // 0=Willow(0.25), 1=Maple(0.85), 2=Camphor(0.65), 3=Bamboo(0.20),
            // 4=Sycamore(0.80), 5=Ivy(0.75), 6=Ginkgo(1.1), 7=Mulberry(0.60),
            // 8=Cherry(0.70), 9=Oak(0.55), 10=Birch(0.50)
            float la[11]=float[11](0.25,0.85,0.65,0.20,0.80,0.75,1.1,0.60,0.70,0.55,0.50);
            shapeParam = la[min(variant,10u)];
            if(shapeParam<0.3){ // 细长叶: 偏航摆动为主, 不翻滚
                irv=(rnd()-0.5)*1.0; ipv=(rnd()-0.5)*0.5; iyv=(rnd()-0.5)*4.0;
            } else { // 宽叶: 翻滚+偏航
                irv=(rnd()-0.5)*5.0; ipv=(rnd()-0.5)*4.0; iyv=(rnd()-0.5)*2.0;
            }
            break;
        }
        case 1: { // Petal — 花瓣aspect ratio
            float pa[12]=float[12](0.45,0.7,0.6,0.9,0.5,0.55,0.35,0.8,0.5,0.7,0.65,0.5);
            shapeParam = pa[min(variant,11u)];
            irv=(rnd()-0.5)*3.0; ipv=(rnd()-0.5)*2.0; iyv=(rnd()-0.5)*3.0;
            break;
        }
        case 2: shapeParam=0.3; irv=(rnd()-0.5)*1.5; ipv=(rnd()-0.5)*1.0; iyv=(rnd()-0.5)*2.0; break;
        case 3: shapeParam=1.0; irv=(rnd()-0.5)*8.0; ipv=(rnd()-0.5)*5.0; iyv=(rnd()-0.5)*3.0; break;
        case 4: shapeParam=0.0; irv=(rnd()-0.5)*2.0; break;
        case 5: shapeParam=0.3; iyv=(rnd()-0.5)*1.0; break;
        case 6: shapeParam=0.9; irv=(rnd()-0.5)*1.0; break;
        case 7: shapeParam=0.0; irv=0.0; break;
        case 8: shapeParam=0.2; break;
        case 9: shapeParam=0.0; irv=0.0; break;
        case 10: shapeParam=0.5; irv=(rnd()-0.5)*2.0; ipv=(rnd()-0.5)*1.0; break;
        case 11: shapeParam=0.6; irv=(rnd()-0.5)*1.0; break;
        case 12: shapeParam=0.7; irv=(rnd()-0.5)*0.5; break;
        case 13: shapeParam=0.0; irv=(rnd()-0.5)*8.0; break;
    }
    Particle p;
    p.posSize=vec4(pos,psize); p.velLife=vec4(vel,life);
    p.rotation=vec4(rnd()*6.2832,rnd()*3.14159,life,irv);
    p.angVel=vec4(ipv,rnd()*1000.0,shapeParam,iyv);  // w=初始yawVel
    p.typeColor=vec4(e.typeParams.x,texIdx,e.typeParams.z,e.typeParams.w);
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
out vec2 vUV; out vec4 vColor; flat out int vTexIdx;
out float vLifeRatio; out float vGlow; out float vFlipScale;
flat out uint vType;
void main(){
    int pi=gl_InstanceID, vi=gl_VertexID;
    int base=pi*20;
    vec3 pos=vec3(particleData[base+0],particleData[base+1],particleData[base+2]);
    float size=particleData[base+3];
    float life=particleData[base+7];
    float roll=particleData[base+8],pitch=particleData[base+9];
    float initLife=particleData[base+10];
    float typeF=particleData[base+16];
    float texIdxF=particleData[base+17];
    float hue=particleData[base+18],lit=particleData[base+19];

    if(life<=0.0){gl_Position=vec4(0,-10,1,1);vUV=vec2(0);vColor=vec4(0);vTexIdx=0;vLifeRatio=0;vGlow=0;vFlipScale=1;vType=99u;return;}
    uint type=uint(typeF);
    vType=type;
    // 禁止billboard fallback: Leaf(0)/Petal(1)/Dandelion(2)/Paper(3) 必须用3D mesh
    // 无条件跳过, 不依赖uSkipMeshTypes标志 — 防止mesh失败时静默回退到billboard
    if(type<=3u){
        gl_Position=vec4(0,-10,1,1);vUV=vec2(0);vColor=vec4(0);vTexIdx=0;vLifeRatio=0;vGlow=0;vFlipScale=1;return;
    }
    // Snow(6)/Rain(7)/Hail(8): 有mesh数据时跳过billboard
    if(uSkipMeshTypes==1&&(type==6u||type==7u||type==8u)){
        gl_Position=vec4(0,-10,1,1);vUV=vec2(0);vColor=vec4(0);vTexIdx=0;vLifeRatio=0;vGlow=0;vFlipScale=1;return;
    }
    float depthF=1.0+pos.z*0.001;
    float rs=max(size,2.0)*depthF;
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
    // Per-type saturation: Snow/Steam/Smoke need S≈0 for white/gray
    float sat=0.8;
    if(type==0u)sat=0.7; else if(type==1u)sat=0.8; else if(type==2u)sat=0.3;
    else if(type==3u)sat=0.2; else if(type==4u)sat=0.8; else if(type==5u)sat=1.0;
    else if(type==6u)sat=0.05; else if(type==7u)sat=0.3; else if(type==8u)sat=0.2;
    else if(type==9u)sat=0.1; else if(type==10u)sat=0.9; else if(type==11u)sat=0.0;
    else if(type==12u)sat=0.0; else if(type==13u)sat=1.0;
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
    vColor=vec4(rgb*(1.0+lit*0.5),1.0);
    vTexIdx=int(texIdxF);
    vGlow=0.0;
    if(type==4u||type==5u)vGlow=1.0;else if(type==9u)vGlow=2.0;
    else if(type==10u)vGlow=0.8;else if(type==13u)vGlow=1.5;
}
)GLSL";

// === 渲染FS ===
static const char* kFS_Particle = R"GLSL(#version 430 core
in vec2 vUV; in vec4 vColor; flat in int vTexIdx;
in float vLifeRatio; in float vGlow; in float vFlipScale;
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
    // 发光类(4=Spark,5=Firefly,9=Lightning,10=Fire,13=Firework): 直接使用纹理RGB颜色
    // 物理类(其他): vColor色调×纹理亮度
    vec3 col;
    if(vGlow>0.0){
        // 发光类型: 纹理自带颜色, 用vColor做轻微色调偏移
        col = tc.rgb * (0.7 + dot(vColor.rgb, vec3(0.299,0.587,0.114)) * 0.3);
        // 闪烁
        float blinkFreq = (vType==5u) ? 8.0 : 25.0;
        float blink = 0.3 + 0.7 * (0.5 + 0.5 * sin(vLifeRatio * blinkFreq * 6.2832));
        col *= (0.5 + blink * 0.5);
        // 发光增强
        col += tc.rgb * vGlow * 0.3;
    } else {
        // 物理类型: vColor提供色调, 纹理提供形态和细节
        // 保留纹理的亮度变化(叶脉、阴影、渐变) + vColor的色调
        float texLum = dot(tc.rgb, vec3(0.299, 0.587, 0.114));
        // 纹理的局部对比度: 提取高频细节
        float texDetail = texLum; // 0~1的亮度值
        // vColor色调 × (纹理亮度 + 环境光), 让纹理细节可见
        col = vColor.rgb * (0.25 + texDetail * 0.75);
        // 叠加纹理自身的颜色偏差 (叶脉偏暗, 边缘偏亮等)
        col = mix(col, tc.rgb * vColor.rgb * 2.0, 0.3);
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
out vec2 vUV; out vec4 vColor; flat out int vTexIdx;
out float vLifeRatio; out float vGlow; out float vLight; out float vRim;
flat out uint vType;
vec3 hsl2rgb(float h,float l,float s){
float C=(1.0-abs(2.0*l-1.0))*s,X=C*(1.0-abs(mod(h*6.0,2.0)-1.0)),M=l-C*0.5;
vec3 rgb;
if(h<1.0/6.0)rgb=vec3(C,X,0);else if(h<2.0/6.0)rgb=vec3(X,C,0);
else if(h<3.0/6.0)rgb=vec3(0,C,X);else if(h<4.0/6.0)rgb=vec3(0,X,C);
else if(h<5.0/6.0)rgb=vec3(X,0,C);else rgb=vec3(C,0,X);
return rgb+M;
}
void main(){
int pi=gl_InstanceID;
int base=pi*20;
float typeF=particleData[base+16];
float life=particleData[base+7];
float initLife=particleData[base+10];
if(life<=0.0||int(typeF)!=uCurrentType){
gl_Position=vec4(0,-10,1,1);vUV=vec2(0);vColor=vec4(0);vTexIdx=0;
vLifeRatio=0;vGlow=0;vLight=0;vRim=0;vType=99u;return;}
int ti=clamp(uCurrentType,0,15);
int sv=meshInfo[ti].x,nv=meshInfo[ti].y;
if(nv<=0){gl_Position=vec4(0,-10,1,1);return;}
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
        // 变体= texIdx - TEX_DAND_BASE(23), 取值0~9
        int variant = clamp(int(texIdxF) - 23, 0, 9);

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

    float cr=cos(roll),sr=sin(roll),cp=cos(pitch),sp=sin(pitch);
    mat3 mx=mat3(1,0,0,0,cp,-sp,0,sp,cp);
    mat3 mz=mat3(cr,-sr,0,sr,cr,0,0,0,1);
    vec3 rp=mz*mx*mpos; vec3 rn=mz*mx*mnor;
    float dF=1.0+pos.z*0.001;
    // 屏幕位置: mesh的Z轻微影响XY (透视收缩模拟)
    float perspShrink = 1.0 - rp.z * 0.03;
    vec2 sp2=pos.xy+rp.xy*size*dF*perspShrink;
    // 深度: 粒子世界Z + mesh顶点Z贡献 → 正确的3D深度排序和z-buffer分析
    float meshZContrib = rp.z * size * 0.08;
    float depthNDC=clamp((pos.z + meshZContrib)*0.0005,0.0,0.99);
    gl_Position=vec4(sp2/(uScreenSize*0.5),depthNDC*2.0-1.0,1.0);
vUV=muv; vTexIdx=int(particleData[base+17]);
float hue=particleData[base+18],lit=particleData[base+19];
float sat=0.8;
if(type==0u)sat=0.7;else if(type==1u)sat=0.8;else if(type==2u)sat=0.3;
else if(type==3u)sat=0.2;else if(type==4u)sat=0.8;else if(type==5u)sat=1.0;
else if(type==6u)sat=0.05;else if(type==7u)sat=0.3;else if(type==8u)sat=0.2;
else if(type==9u)sat=0.1;else if(type==10u)sat=0.9;else if(type==11u)sat=0.0;
else if(type==12u)sat=0.0;else if(type==13u)sat=1.0;
vColor=vec4(hsl2rgb(mod(hue,360.0)/360.0,lit,sat)*(1.0+lit*0.5),1.0);
vec3 L=normalize(vec3(0.3,0.4,0.8));
vLight=0.4+max(0.0,dot(rn,L))*0.6;
vRim=pow(1.0-max(0.0,dot(rn,vec3(0,0,1))),3.0)*0.5;
vGlow=0.0;
if(type==4u||type==5u)vGlow=1.0;else if(type==9u)vGlow=2.0;
else if(type==10u)vGlow=0.8;else if(type==13u)vGlow=1.5;
vType=type;
}
)GLSL";
static const char* kFS_ParticleMesh = R"GLSL(#version 430 core
in vec2 vUV; in vec4 vColor; flat in int vTexIdx;
in float vLifeRatio; in float vGlow; in float vLight; in float vRim;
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
  col=tc.rgb*(0.7+dot(vColor.rgb,vec3(0.299,0.587,0.114))*0.3);
  float bf=(vType==5u)?8.0:25.0;float bl=0.3+0.7*(0.5+0.5*sin(vLifeRatio*bf*6.2832));
  col*=(0.5+bl*0.5);col+=tc.rgb*vGlow*0.3;
 }else{
  // 物理类型: vColor提供色调, 纹理提供形态和细节, 光照提供3D感
  float texLum=dot(tc.rgb,vec3(0.299,0.587,0.114));
  col=vColor.rgb*(0.25+texLum*0.75)*(vLight+vRim);
  col=mix(col,tc.rgb*vColor.rgb*2.0,0.3);
 }
 fragColor=vec4(col*a,a);
}
)GLSL";

} // namespace particles
