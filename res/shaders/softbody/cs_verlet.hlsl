
cbuffer CB : register(b0) {
    float4 p0;   // dt2, damping, gravity, springK_eff
    float4 p1;   // dragEff_base, imageVelX, imageVelY, domeHeight
    float4 p2;   // invScale, gridDiv, physDiv, particleCount
    float4 p3;   // fullMeshMode, interactType, interactU, interactV
    float4 p4;   // interactStrength, interactRadius, interactTargetX, interactTargetY
    float4 p5;   // interactDragStr, sbScale, curveSpringK, curveGravity
    float4 p6;   // domeCount, curveDamping, imgAspect, stepIndex(0=first substep)
    float4 p7;   // windForceX, windForceY, windActive, windClothBoost
    float4 p8;   // windWavelength, windFrequency, windTime, windAffectsCloth
    float4 p9;   // clothWindForceX, clothWindForceY, clothWindActive, dt
};
RWStructuredBuffer<float4> bufPos  : register(u0); // xy=pos, z=bf, w=invMass
RWStructuredBuffer<float4> bufPrev : register(u1); // xy=prev, zw=rest
RWStructuredBuffer<float4> bufPz   : register(u2); // x=curZ, y=prevZ (3D Verlet)
StructuredBuffer<float4> bufParticlePhys : register(t2); // springK, dampRate, gravity, active (rebuild烘焙)
StructuredBuffer<float> bufDomeZ  : register(t3);  // per-particle domeZ (rest z)

// ---- Perlin 2D 噪声 (GPU实现, 波峰位置随机化) ----
float2 hash22(float2 p) {
    p = float2(dot(p, float2(127.1, 311.7)),
              dot(p, float2(269.5, 183.3)));
    return -1.0 + 2.0 * frac(sin(p) * 43758.5453123);
}
float perlin2D(float2 p) {
    float2 i = floor(p);
    float2 f = frac(p);
    float2 u = f * f * (3.0 - 2.0 * f);
    float a = dot(hash22(i + float2(0.0, 0.0)), f - float2(0.0, 0.0));
    float b = dot(hash22(i + float2(1.0, 0.0)), f - float2(1.0, 0.0));
    float c = dot(hash22(i + float2(0.0, 1.0)), f - float2(0.0, 1.0));
    float d = dot(hash22(i + float2(1.0, 1.0)), f - float2(1.0, 1.0));
    return lerp(lerp(a, b, u.x), lerp(c, d, u.x), u.y);
}

[numthreads(64,1,1)]
void main(uint3 tid : SV_DispatchThreadID) {
    uint idx = tid.x;
    if (idx >= (uint)p2.w) return; // particleCount
    float4 pos = bufPos[idx];
    if (pos.w <= 0.0) return; // fixed or inactive

    float4 prev = bufPrev[idx];
    float2 restXY = prev.zw;
    float bf = pos.z;
    float invM = pos.w; // invMass直接使用, 不做1/invMass往返
    float scale = p5.y; // sbScale

    // 粒子独立物理参数 (rebuild时按线框烘焙, 不限条数)
    float4 cp = bufParticlePhys[idx]; // x=springK, y=dampRate, z=gravity, w=active
    bool hasCurvePhys = (cp.w > 0.5 && cp.w < 9.5);

    // 混合模式: 曲线和全图布料有各自的damping
    int mode = (int)(p3.x + 0.5);  // 0=curve, 1=cloth-only, 2=hybrid
    float dampFactor = p0.y;  // 默认=全图布料damping
    if (mode == 2 && bf > 0.0) dampFactor = p6.y;  // 曲线damping
    if (hasCurvePhys) dampFactor = exp(-cp.y * p9.w); // bake: dampRate * dt

    // Verlet velocity with damping
    float2 vel = (pos.xy - prev.xy) * dampFactor;

    // Spring restoring force
    float k = p0.w;
    float2 acc;

    if (mode == 2) {
        // 混合模式: bf>0=曲线内, bf<0=全图布料(上传时取负)
        bool isCurve = (bf > 0.0);
        float realBf = abs(bf);
        float dragEff2 = p1.x * realBf;
        if (isCurve) {
            // 曲线内: 3D弹簧+重力 (z坐标参与Verlet积分)
            // 弹簧锚点: (restX, restY, restZ=domeZ)
            // 粒子3D位置: (pos.x, pos.y, curZ)
            // 重力Y方向, 弹簧恢复力3D → XY和Z都积分
            // z高(restZ大)的粒子: 重力Y不变, 弹簧Z分量大→Z被拉回→XY更容易偏移
            float kCurve = hasCurvePhys ? cp.x : p5.z;
            float g = hasCurvePhys ? cp.z : p5.w;
            float restZ = bufDomeZ[idx];
            float curZ = bufPz[idx].x;
            float prevZ = bufPz[idx].y;
            // 3D弹簧力
            float fx = -kCurve * (pos.x - restXY.x) * invM;
            float fy = -kCurve * (pos.y - restXY.y) * invM + g;
            float fz = -kCurve * (curZ - restZ) * invM;
            acc.x = fx - p1.y * dragEff2;
            acc.y = fy - p1.z * dragEff2;
            // z方向Verlet积分 (无外力, 只有弹簧)
            float velZ = (curZ - prevZ) * dampFactor;
            float newZ = curZ + velZ + fz * p0.x;
            bufPz[idx].y = curZ; // prevZ = current
            bufPz[idx].x = newZ; // update current z
        } else {
            // 全图布料: 标准弹簧
            acc.x = -k * (pos.x - restXY.x) * invM - p1.y * dragEff2;
            acc.y = -k * (pos.y - restXY.y) * invM - p1.z * dragEff2;
        }
    } else if (mode == 1) {
        // 纯全图布料: 无重力, 只弹簧+阻尼
        float dragEff2 = p1.x * bf;
        acc.x = -k * (pos.x - restXY.x) * invM - p1.y * dragEff2;
        acc.y = -k * (pos.y - restXY.y) * invM - p1.z * dragEff2;
    } else {
        // 曲线模式: 3D弹簧(同混合模式曲线逻辑)
        float kUse = hasCurvePhys ? cp.x : k;
        float gUse = hasCurvePhys ? cp.z : p0.z;
        float restZ0 = bufDomeZ[idx];
        float curZ0 = bufPz[idx].x;
        float prevZ0 = bufPz[idx].y;
        float fx0 = -kUse * (pos.x - restXY.x) * invM;
        float fy0 = -kUse * (pos.y - restXY.y) * invM + gUse;
        float fz0 = -kUse * (curZ0 - restZ0) * invM;
        acc.x = fx0 - p1.y * (p1.x * bf);
        acc.y = fy0 - p1.z * (p1.x * bf);
        float velZ0 = (curZ0 - prevZ0) * dampFactor;
        float newZ0 = curZ0 + velZ0 + fz0 * p0.x;
        bufPz[idx].y = curZ0;
        bufPz[idx].x = newZ0;
    }
    // ================================================================
    // 微风力 — 持续力, 每个substep都施加
    // 力度方向(p7.xy): 仅作用于曲线柔体粒子
    // 气动方向(p9.xy): 仅作用于全图布料粒子 (p9.z>0.5时激活)
    // windAffectsCloth (p8.w): 0=微风模式(仅曲线), 1=声浪模式(曲线+布料)
    // ================================================================
    float2 rawVel = vel + acc * p0.x;
    if (p7.z > 0.5) {
        bool isCurveParticle = (mode == 0) || (mode == 2 && bf > 0.0);
        
        // ---- 曲线柔体粒子: 使用力度方向 (p7.xy) ----
        // 微风模式: 曲线粒子也受p7影响; 声浪模式: 同样受p7影响
        if (isCurveParticle) {
            float wavelength = max(p8.x, 0.001);
            float freq = max(p8.y, 0.0);
            float timeVal = p8.z;
            float2 noiseUV = restXY / wavelength;
            float2 timeOffset = float2(timeVal * freq * 0.31, timeVal * freq * 0.17);
            float n = perlin2D(noiseUV + timeOffset);
            float2 windDir = float2(p7.x, p7.y);
            float windLen = length(windDir);
            float proj = 0;
            if (windLen > 1e-6) proj = dot(restXY, windDir / windLen);
            float kWave = 6.2831853 / wavelength;
            float omega = 6.2831853 * freq;
            float sineWave = sin(kWave * proj + omega * timeVal);
            float ripple = 0.5 + 0.5 * sineWave * (0.6 + 0.4 * n);
            // 曲线粒子 clothBoost = 1.0
            rawVel.x += p7.x * ripple * pos.w * p0.x;
            rawVel.y += p7.y * ripple * pos.w * p0.x;
        }
        
        // ---- 全图布料粒子: 使用气动方向 (p9.xy) ----
        // 仅在声浪模式(p8.w>0.5)且布料风力激活(p9.z>0.5)时施加
        if (!isCurveParticle && p8.w > 0.5 && p9.z > 0.5) {
            float wavelength = max(p8.x, 0.001);
            float freq = max(p8.y, 0.0);
            float timeVal = p8.z;
            float2 noiseUV = restXY / wavelength;
            float2 timeOffset = float2(timeVal * freq * 0.31, timeVal * freq * 0.17);
            float n = perlin2D(noiseUV + timeOffset);
            float2 windDir = float2(p9.x, p9.y);
            float windLen = length(windDir);
            float proj = 0;
            if (windLen > 1e-6) proj = dot(restXY, windDir / windLen);
            float kWave = 6.2831853 / wavelength;
            float omega = 6.2831853 * freq;
            float sineWave = sin(kWave * proj + omega * timeVal);
            float ripple = 0.5 + 0.5 * sineWave * (0.6 + 0.4 * n);
            // 布料粒子 clothBoost = p7.w (airwaveClothBoost × idleMult)
            rawVel.x += p9.x * p7.w * ripple * pos.w * p0.x;
            rawVel.y += p9.y * p7.w * ripple * pos.w * p0.x;
        }
    }

    // 速度clamp: 限制最大位移/步, 防止数值爆炸导致破面
    // 收紧: scale×0.5过于宽松(0.135m/步=图像50%宽度)
    float maxStep = scale * 0.15; // 单步最大移动=15%物理尺度
    float velLen = length(rawVel);
    if (isnan(velLen) || isinf(velLen)) {
        // NaN/Inf保护: 重置到rest位置
        rawVel = float2(0.0, 0.0);
    } else if (velLen > maxStep) {
        rawVel = rawVel * (maxStep / velLen);
    }

    bufPrev[idx].xy = pos.xy;
    float2 newPos = pos.xy + rawVel;

    // 位移-静止硬钳制: 限制粒子离静止位置的最大距离
    // 防止累积漂移导致乱模(拖拽/风力/声浪等持续力可累积大位移)
    float2 dispFromRest = newPos - restXY;
    float maxDisp = scale * 0.20; // 最大位移=20%物理尺度
    float dispLen2 = dot(dispFromRest, dispFromRest);
    if (dispLen2 > maxDisp * maxDisp) {
        float dispLen = sqrt(dispLen2);
        dispFromRest = dispFromRest * (maxDisp / dispLen);
        newPos = restXY + dispFromRest;
    }

    // NaN保护: 确保位置始终有效
    if (isnan(newPos.x) || isnan(newPos.y)) newPos = restXY;
    bufPos[idx].xy = newPos;

    // ================================================================
    // GPU端交互力 — 在Verlet之后修改bufPrev, 产生速度差影响下一帧
    // impulse/strength参数单位=米(物理位移), 方向用归一化坐标
    // ================================================================
    // GPU端交互力
    // type编码: 1=pokeDepth全图布料, 2=drag全图布料, 3=poke全图布料
    //          11=pokeDepth曲线, 12=drag曲线, 13=poke曲线
    // 混合模式区域隔离:
    //   曲线交互(1x): 只影响曲线粒子(bf>0), 绝不直接影响全图布料(bf<0)
    //   全图布料交互(0x): 影响全图布料(bf<0) + 曲线边缘(absBf<=0.6), 通过PBD单向传播到布料
    //   单向PBD: 全图布料可带动布料, 布料不可带动全图布料
    // ================================================================
    int iType = (int)p3.y;
    bool allowInteract = (iType > 0);
    if (allowInteract && mode == 2) {
        bool isCurveParticle = (bf > 0.0);
        float absBf = abs(bf);
        int areaCode = iType / 10;
        // 曲线交互: 只影响曲线粒子
        if (areaCode == 1 && !isCurveParticle) allowInteract = false;
        // 全图布料交互: 影响全图布料 + 曲线边缘(absBf<=0.6), 跳过曲线内部
        if (areaCode == 0 && isCurveParticle && absBf > 0.6) allowInteract = false;
    }

    if (allowInteract && p6.w < 0.5) { // 只在第一个substep施加冲量
        int baseType = iType % 10;
        float pu = pos.x * p2.x * 0.5 + 0.5;
        float pv = pos.y * p2.x * 0.5 + 0.5;
        float du = pu - p3.z;
        float dv = pv - p3.w;
        // 圆形修正: 按图像长宽比缩放du, 使冲击区域在屏幕上为圆形
        float imgAspect = p6.z;
        float duScaled = du * imgAspect;
        float dist2 = duScaled*duScaled + dv*dv;
        float radius = p4.y;
        float radius2 = radius * radius;

        float distRaw = sqrt(max(du*du + dv*dv, 1e-20));
        float nx = du / distRaw;
        float ny = dv / distRaw;

        if (baseType == 1) {
            // pokeDepth: 向内凹陷, 平顶衰减
            // 用 (1-(d/r)^2) 平顶曲线而非高斯, 中心区域均匀位移→更像手指按压而非针刺
            float dOverR = saturate(sqrt(dist2) / max(radius, 1e-8f));
            float falloff = (1.0f - dOverR * dOverR);
            float disp = p4.x * falloff;
            bufPrev[idx].x = pos.x + nx * disp;
            bufPrev[idx].y = pos.y + ny * disp;
        } else if (baseType == 2) {
            // Drag: 只在drag半径内操作(拖拽有明确范围)
            if (dist2 < radius2) {
                float sc = p5.y;  // sbScale
                float grabX = (p3.z * 2.0 - 1.0) * sc;
                float grabY = (p3.w * 2.0 - 1.0) * sc;
                float dragDX = p4.z - grabX;
                float dragDY = p4.w - grabY;

                // Smoothstep falloff over full drag radius
                float dn = sqrt(dist2);
                float t = 1.0 - dn / radius;
                float weight = t * t * (3.0 - 2.0 * t);

                float goalX = restXY.x + dragDX * weight;
                float goalY = restXY.y + dragDY * weight;

                float maxDrag = scale * 0.05;
                float2 toGoal = float2(goalX - newPos.x, goalY - newPos.y);
                float goalDist = length(toGoal);
                if (goalDist > maxDrag) toGoal *= (maxDrag / goalDist);

                float dragStr = p5.x;
                float2 disp = toGoal * dragStr;
                float physDivF = max(1.0, (float)p2.z);
                float physGridSpacing = sc * 2.0 / physDivF;
                float maxDisp = physGridSpacing * 2.0;
                float dispLen = length(disp);
                if (dispLen > maxDisp) disp *= (maxDisp / dispLen);

                newPos.x += disp.x;
                newPos.y += disp.y;
                bufPos[idx].xy = newPos;

                // Pin center (3 grid cells)
                float physDiv2 = max(1.0, (float)p2.z);
                float physGridSpacing2 = sc * 2.0 / physDiv2;
                float pinR = physGridSpacing2 * 3.0;
                float dxPin = restXY.x - grabX;
                float dyPin = restXY.y - grabY;
                if (dxPin*dxPin + dyPin*dyPin < pinR * pinR) {
                    bufPrev[idx].xy = newPos;
                }
            }
        } else if (baseType == 3) {
            // poke: 向外推开, 平顶衰减(与pokeDepth一致)
            float dOverR3 = saturate(sqrt(dist2) / max(radius, 1e-8f));
            float falloff3 = (1.0f - dOverR3 * dOverR3);
            float disp3 = p4.x * falloff3;
            bufPrev[idx].x = pos.x - nx * disp3;
            bufPrev[idx].y = pos.y - ny * disp3;
        }
    }
}
