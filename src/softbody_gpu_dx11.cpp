// ============================================================================
// softbody_gpu_dx11.cpp — GPU布料物理引擎 (DX11 Compute Shader)
//
// 核心技术:
//   1. 粒子数据全部驻留GPU显存 (RWStructuredBuffer)
//   2. Verlet积分: 1线程/粒子, 完美并行
//   3. PBD约束: 约束图着色(CPU预计算) → 每色组1次dispatch, 组内无冲突
//   4. 碰撞: GPU空间哈希
//   5. 渲染: CS写位移缓冲, VS读取, 零CPU回读
// ============================================================================
#ifdef FCC_USE_DX11

#include "dx11_context.h"
#include "log.h"
#include "softbody_gpu.h"
#include "softbody_render.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <mutex>
#include <vector>

namespace sbgpu {

GPUState g_gpuState;

// 通用float4结构
struct f4 {
  float x, y, z, w;
};

// ============================================================================
// HLSL Compute Shaders
// ============================================================================

// CS1: Verlet积分 — 1线程/活跃粒子 + GPU端交互(poke/drag)
static const char *kCS_Verlet = R"HLSL(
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
)HLSL";

// CS2: PBD距离约束 — 1线程/约束
// 调用者保证同一次dispatch内的约束无共享粒子
static const char *kCS_PBD = R"HLSL(
cbuffer CB : register(b0) {
    float4 p0;   // dt2, damping, gravity, springK_eff
    float4 p1;   // dragEff_base, imageVelX, imageVelY, domeHeight
    float4 p2;   // invScale, gridDiv, physDiv, pad
    float4 p3;   // fullMeshMode, particleCount, sbScale, pad3
};
cbuffer CBPBD : register(b1) {
    float g_kcorr;           // 全图布料 Muller stiffness correction
    float g_kcorrCurve;      // 布料 Muller stiffness correction
    float g_maxStretchSB;    // 布料最大拉伸倍率
    float g_maxStretchCloth; // 全图布料最大拉伸倍率
    uint g_startIdx;         // 起始约束索引
    uint g_count;            // 约束数量
};
StructuredBuffer<float4> bufCon : register(t0); // x=p0, y=p1, z=restLength, w=0
RWStructuredBuffer<float4> bufPos : register(u0); // xy=pos, z=bf, w=invMass

[numthreads(64,1,1)]
void main(uint3 tid : SV_DispatchThreadID) {
    uint ci = g_startIdx + tid.x;
    if (tid.x >= g_count) return;

    float4 con = bufCon[ci];
    uint ia = (uint)con.x;
    uint ib = (uint)con.y;
    float restLen = con.z;

    float4 pa = bufPos[ia];
    float4 pb = bufPos[ib];
    if (pa.w < 0.0 || pb.w < 0.0) return; // inactive
    if (pa.w <= 0.0 && pb.w <= 0.0) return; // both fixed

    float dx = pb.x - pa.x;
    float dy = pb.y - pa.y;
    // 2D距离: PBD只管XY平面网格结构, z由Verlet弹簧独立积分
    float dist = sqrt(dx*dx + dy*dy);
    if (dist < 1e-10) return;

    // 混合模式单向约束: z=0(全图布料,bf<0)永远不被z≠0(布料,bf>0)通过PBD带动
    // 但z≠0可以被z=0带动(拖全图布料→带动布料)
    float wa = pa.w;
    float wb = pb.w;
    int mode = (int)(p3.x + 0.5);
    if (mode == 2) {
        bool aIsCloth = (pa.z < 0.0);
        bool bIsCloth = (pb.z < 0.0);
        if (aIsCloth && !bIsCloth) wa = 0.0;      // 全图布料不被布料带动
        else if (bIsCloth && !aIsCloth) wb = 0.0;  // 全图布料不被布料带动
    }
    float wSumDir = wa + wb;
    if (wSumDir < 1e-10) return;
    wa = wa / wSumDir;
    wb = wb / wSumDir;

    // 最大拉伸限制: 选择对应类型的maxStretch
    float maxStretch = g_maxStretchSB;
    if (mode == 1) {
        maxStretch = g_maxStretchCloth;
    } else if (mode == 2) {
        bool aIsCloth = (pa.z < 0.0);
        bool bIsCloth = (pb.z < 0.0);
        if (aIsCloth && bIsCloth) maxStretch = g_maxStretchCloth;
        else if (aIsCloth || bIsCloth) maxStretch = min(g_maxStretchSB, g_maxStretchCloth);
    }

    // 拉伸超过上限时硬性钳制(而非断开约束)
    float maxLen = restLen * maxStretch;
    if (dist > maxLen) {
        float correction = (dist - maxLen) / dist;
        bufPos[ia].x += dx * correction * wa;
        bufPos[ia].y += dy * correction * wa;
        bufPos[ib].x -= dx * correction * wb;
        bufPos[ib].y -= dy * correction * wb;
        return;
    }

    // PBD刚度: 混合模式下根据粒子类型选择kcorr
    float kEff = g_kcorr;
    if (mode == 2) {
        bool aIsCloth2 = (pa.z < 0.0);
        bool bIsCloth2 = (pb.z < 0.0);
        if (!aIsCloth2 && !bIsCloth2) kEff = g_kcorrCurve;
        else if (aIsCloth2 && bIsCloth2) kEff = g_kcorr;
        else kEff = (g_kcorr + g_kcorrCurve) * 0.25; // 跨类型: 减弱能量传递, 防止布料振荡注入曲线共振
    }

    // 3D PBD correction: 用3D restLength, 但只修正XY (z不积分)
    float correction = (dist - restLen) / dist * kEff;

    bufPos[ia].x += dx * correction * wa;
    bufPos[ia].y += dy * correction * wa;
    bufPos[ib].x -= dx * correction * wb;
    bufPos[ib].y -= dy * correction * wb;
}
)HLSL";

// CS3: 渲染输出 — 物理坐标→NDC, z=预计算domeZ(从bufDomeZ直接读取)
// 重力补偿: 自由质点的稳态下垂 offsetY=g*mass/k 在渲染时减去
static const char *kCS_Render = R"HLSL(
cbuffer CB : register(b0) {
    float4 p0; float4 p1; float4 p2; float4 p3;
};
StructuredBuffer<float4> bufPos  : register(t0);
StructuredBuffer<float4> bufPrev : register(t1);
StructuredBuffer<float>  bufDomeZ : register(t2); // 预计算的z高度, rebuild时上传
RWStructuredBuffer<float4> outPos : register(u0);

[numthreads(64,1,1)]
void main(uint3 tid : SV_DispatchThreadID) {
    uint idx = tid.x;
    uint div = (uint)p2.y;
    if (idx >= div * div) return;

    float4 pos = bufPos[idx];
    float invScale = p2.x;

    // 非活跃质点(pos.w<=0): prev.zw可能为0(inactive填充)，
    // 直接从网格索引计算平坦NDC坐标，避免所有非活跃顶点坍塌到(0,0)导致乱模。
    // 这发生在曲线模式: particleCount(physDiv²) < gridDiv²(meshDiv²)，
    // uploadParticles为超出particleCount的条目填充了inactive数据。
    if (pos.w <= 0.0) {
        uint j = idx / div;
        uint i = idx % div;
        float u = (div > 1) ? (float)i / (float)(div - 1) : 0.0;
        float v = (div > 1) ? (float)j / (float)(div - 1) : 0.0;
        outPos[idx] = float4(u * 2.0 - 1.0, v * 2.0 - 1.0, 0.0, 1.0);
        return;
    }

    float4 prev = bufPrev[idx];
    float bf = pos.z;

    float physNdcX = pos.x * invScale;
    // 不做重力补偿: 让重力下垂在稳态时可见 (果冻/布料自然下垂效果)
    float physNdcY = pos.y * invScale;
    float restNdcX = prev.z * invScale;
    float restNdcY = prev.w * invScale;

    float ndcX = restNdcX + (physNdcX - restNdcX) * bf;
    float ndcY = restNdcY + (physNdcY - restNdcY) * bf;
    outPos[idx] = float4(ndcX, ndcY, bufDomeZ[idx], 1.0);
}
)HLSL";

// CS3b: 全图布料双线性插值输出 (混合模式: physDiv < meshDiv)
static const char *kCS_RenderBilinear = R"HLSL(
cbuffer CB : register(b0) {
    float4 p0; float4 p1; float4 p2; float4 p3;
    float4 p4; float4 p5;
};
StructuredBuffer<float4> bufPos  : register(t0);
StructuredBuffer<float4> bufPrev : register(t1);
StructuredBuffer<float>  bufDomeZ : register(t2); // 预计算z, rebuild时上传
RWStructuredBuffer<float4> outPos : register(u0);

float2 getNDC(float4 pos, float4 prev, float invScale, float gravity, float springK,
              float curveGravity, float curveSpringK) {
    float restNx = prev.z * invScale;
    float restNy = prev.w * invScale;
    if (pos.w <= 0.0) return float2(restNx, restNy);
    // 不做重力补偿: 让重力下垂在稳态时可见
    float physNx = pos.x * invScale;
    float physNy = pos.y * invScale;
    float bf = abs(pos.z);
    return float2(restNx + (physNx - restNx) * bf,
                  restNy + (physNy - restNy) * bf);
}

[numthreads(64,1,1)]
void main(uint3 tid : SV_DispatchThreadID) {
    uint idx = tid.x;
    uint rdiv = (uint)p2.y;
    uint pdiv = (uint)p2.z;
    if (idx >= rdiv * rdiv) return;
    uint j = idx / rdiv;
    uint i = idx % rdiv;

    float invScale = p2.x;
    float scaleF = (float)(pdiv - 1) / (float)(rdiv - 1);
    float fx = (float)i * scaleF;
    float fy = (float)j * scaleF;
    int pix = (int)fx, piy = (int)fy;
    float tx = fx - pix, ty = fy - piy;
    if (pix >= pdiv - 1) { pix = pdiv - 2; tx = 1.0; }
    if (piy >= pdiv - 1) { piy = pdiv - 2; ty = 1.0; }

    uint i00 = piy * pdiv + pix;
    uint i10 = piy * pdiv + (pix + 1);
    uint i01 = (piy + 1) * pdiv + pix;
    uint i11 = (piy + 1) * pdiv + (pix + 1);

    float w00 = (1.0-tx)*(1.0-ty);
    float w10 = tx*(1.0-ty);
    float w01 = (1.0-tx)*ty;
    float w11 = tx*ty;

    float2 n00 = getNDC(bufPos[i00], bufPrev[i00], invScale, p0.z, p0.w, p5.z, p5.w);
    float2 n10 = getNDC(bufPos[i10], bufPrev[i10], invScale, p0.z, p0.w, p5.z, p5.w);
    float2 n01 = getNDC(bufPos[i01], bufPrev[i01], invScale, p0.z, p0.w, p5.z, p5.w);
    float2 n11 = getNDC(bufPos[i11], bufPrev[i11], invScale, p0.z, p0.w, p5.z, p5.w);

    float ndcX = n00.x*w00 + n10.x*w10 + n01.x*w01 + n11.x*w11;
    float ndcY = n00.y*w00 + n10.y*w10 + n01.y*w01 + n11.y*w11;

    // z = 双线性插值预计算的domeZ
    float z00 = bufDomeZ[i00];
    float z10 = bufDomeZ[i10];
    float z01 = bufDomeZ[i01];
    float z11 = bufDomeZ[i11];
    float zout = z00*w00 + z10*w10 + z01*w01 + z11*w11;

    outPos[idx] = float4(ndcX, ndcY, zout, 1.0);
}
)HLSL";

// CS4a/4b: 人脸/静物绑定区刚性投影 — 全区精确平均位移+保留平均速度(惯性)
// physActive>=10 标记绑定粒子 (10+regionId); 固定点缩放 1e6 原子累加
// bufAccum 布局: 每区 5 个 int → [sumDx, sumDy, sumVx, sumVy, count]
static const char *kCS_BindRigidAccum = R"HLSL(
cbuffer CB : register(b0) {
    float4 p0; float4 p1; float4 p2; float4 p3;
    float4 p4; float4 p5; float4 p6; float4 p7; float4 p8; float4 p9;
};
RWStructuredBuffer<float4> bufPos  : register(u0);
RWStructuredBuffer<float4> bufPrev : register(u1);
RWStructuredBuffer<int>    bufAccum : register(u2);
StructuredBuffer<float4> bufParticlePhys : register(t2);

[numthreads(64,1,1)]
void main(uint3 tid : SV_DispatchThreadID) {
    uint idx = tid.x;
    uint count = (uint)p2.w;
    if (idx >= count) return;
    float4 cp = bufParticlePhys[idx];
    if (cp.w < 9.5) return;
    int rid = (int)(cp.w - 10.0 + 0.5);
    if (rid < 0 || rid >= 64) return;
    float4 pos = bufPos[idx];
    if (pos.w <= 0.0) return;
    float4 prev = bufPrev[idx];
    float2 d = pos.xy - prev.zw;
    float2 v = pos.xy - prev.xy;
    uint base = (uint)rid * 5;
    InterlockedAdd(bufAccum[base + 0], (int)(d.x * 1000000.0));
    InterlockedAdd(bufAccum[base + 1], (int)(d.y * 1000000.0));
    InterlockedAdd(bufAccum[base + 2], (int)(v.x * 1000000.0));
    InterlockedAdd(bufAccum[base + 3], (int)(v.y * 1000000.0));
    InterlockedAdd(bufAccum[base + 4], 1);
}
)HLSL";

static const char *kCS_BindRigidApply = R"HLSL(
cbuffer CB : register(b0) {
    float4 p0; float4 p1; float4 p2; float4 p3;
    float4 p4; float4 p5; float4 p6; float4 p7; float4 p8; float4 p9;
};
RWStructuredBuffer<float4> bufPos  : register(u0);
RWStructuredBuffer<float4> bufPrev : register(u1);
RWStructuredBuffer<int>    bufAccum : register(u2);
StructuredBuffer<float4> bufParticlePhys : register(t2);

[numthreads(64,1,1)]
void main(uint3 tid : SV_DispatchThreadID) {
    uint idx = tid.x;
    uint count = (uint)p2.w;
    if (idx >= count) return;
    float4 cp = bufParticlePhys[idx];
    if (cp.w < 9.5) return;
    int rid = (int)(cp.w - 10.0 + 0.5);
    if (rid < 0 || rid >= 64) return;
    float4 pos = bufPos[idx];
    if (pos.w <= 0.0) return;
    uint base = (uint)rid * 5;
    int cnt = bufAccum[base + 4];
    if (cnt <= 0) return;
    float invN = 1.0 / (float)cnt;
    float2 avgD = float2(bufAccum[base + 0], bufAccum[base + 1]) *
                  (invN / 1000000.0);
    float2 avgV = float2(bufAccum[base + 2], bufAccum[base + 3]) *
                  (invN / 1000000.0);
    float4 prev = bufPrev[idx];
    float2 newPos = prev.zw + avgD;
    // 刚性化位置, 保留区平均速度 → 拖动惯性不被每帧清零
    bufPos[idx] = float4(newPos, pos.z, pos.w);
    bufPrev[idx] = float4(newPos - avgV, prev.zw);
}
)HLSL";

// ============================================================================
// DX11 资源
// ============================================================================
static ID3D11ComputeShader *s_csVerlet = nullptr;
static ID3D11ComputeShader *s_csPBD = nullptr;
static ID3D11ComputeShader *s_csRender = nullptr;
static ID3D11ComputeShader *s_csRenderBilinear = nullptr;
static ID3D11ComputeShader *s_csBindRigidAccum = nullptr;
static ID3D11ComputeShader *s_csBindRigidApply = nullptr;

static ID3D11Buffer *s_bufPos = nullptr;
static ID3D11Buffer *s_bufPrev = nullptr;
static ID3D11Buffer *s_bufCon = nullptr;
static ID3D11Buffer *s_bufRender = nullptr;
static ID3D11Buffer *s_bufBindAccum = nullptr; // int4×64 绑定区累加

static ID3D11UnorderedAccessView *s_uavPos = nullptr;
static ID3D11UnorderedAccessView *s_uavPrev = nullptr;
static ID3D11UnorderedAccessView *s_uavRender = nullptr;
static ID3D11UnorderedAccessView *s_uavBindAccum = nullptr;
static ID3D11ShaderResourceView *s_srvPos = nullptr;
static ID3D11ShaderResourceView *s_srvPrev = nullptr;
static ID3D11ShaderResourceView *s_srvCon = nullptr;
static ID3D11ShaderResourceView *s_srvRender = nullptr;
static ID3D11Buffer *s_bufDome = nullptr;
static ID3D11ShaderResourceView *s_srvDome = nullptr;
static int s_domeCount = 0;
static ID3D11Buffer *s_bufDomeZ = nullptr;
static ID3D11ShaderResourceView *s_srvDomeZ = nullptr;
// per-particle baked physics (springK, dampRate, gravity, active)
static ID3D11Buffer *s_bufParticlePhys = nullptr;
static ID3D11ShaderResourceView *s_srvParticlePhys = nullptr;
// per-particle dynamic z buffer (3D Verlet integration)
static ID3D11Buffer *s_bufPz = nullptr;
static ID3D11UnorderedAccessView *s_uavPz = nullptr;
static ID3D11ShaderResourceView *s_srvPz = nullptr;

static ID3D11Buffer *s_cbufParams = nullptr;
static ID3D11Buffer *s_cbufPBD = nullptr;

static int s_maxParticles = 0;
static int s_maxConstraints = 0;
static int s_bufRenderSize = 0;
static const int kMaxBindRegions = 64;

// 原子标志: initGPU可能从后台线程和主线程同时调用
// 用once_flag确保只初始化一次
static std::once_flag s_gpuInitFlag;
static bool s_gpuReady = false;
static ID3D11Buffer *s_stagingBuf = nullptr;
static int s_stagingSize = 0;

// 约束着色信息: colorStarts[c] = 约束缓冲中的起始索引, colorCounts[c] = 数量
static std::vector<uint32_t> s_colorStarts;
static std::vector<uint32_t> s_colorCounts;
static int s_numColors = 0;

// ============================================================================
// 工具函数
// ============================================================================
static ID3D11ComputeShader *compileCS(const char *src, const char *name) {
  ID3DBlob *blob = nullptr;
  if (!dx11CompileShader(src, "main", "cs_5_0", &blob)) {
    dbgPrint("[GPU布料] CS编译失败: %s\n", name);
    return nullptr;
  }
  ID3D11ComputeShader *cs = nullptr;
  g_dx11.device->CreateComputeShader(blob->GetBufferPointer(),
                                     blob->GetBufferSize(), nullptr, &cs);
  blob->Release();
  return cs;
}

static ID3D11Buffer *createSB(UINT count, UINT stride) {
  D3D11_BUFFER_DESC bd = {};
  bd.ByteWidth = count * stride;
  bd.Usage = D3D11_USAGE_DEFAULT;
  bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
  bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
  bd.StructureByteStride = stride;
  ID3D11Buffer *buf = nullptr;
  g_dx11.device->CreateBuffer(&bd, nullptr, &buf);
  return buf;
}

static ID3D11UnorderedAccessView *createUAV(ID3D11Buffer *buf) {
  D3D11_BUFFER_DESC bd;
  buf->GetDesc(&bd);
  D3D11_UNORDERED_ACCESS_VIEW_DESC d = {};
  d.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
  d.Buffer.NumElements = bd.ByteWidth / bd.StructureByteStride;
  ID3D11UnorderedAccessView *uav = nullptr;
  g_dx11.device->CreateUnorderedAccessView(buf, &d, &uav);
  return uav;
}

static ID3D11ShaderResourceView *createSRV(ID3D11Buffer *buf) {
  D3D11_BUFFER_DESC bd;
  buf->GetDesc(&bd);
  D3D11_SHADER_RESOURCE_VIEW_DESC d = {};
  d.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
  d.Buffer.NumElements = bd.ByteWidth / bd.StructureByteStride;
  ID3D11ShaderResourceView *srv = nullptr;
  g_dx11.device->CreateShaderResourceView(buf, &d, &srv);
  return srv;
}

// ============================================================================
// initGPU
// ============================================================================
// initGPU实现（实际初始化逻辑）
static void initGPUImpl() {
  if (!g_dx11.device) {
    dbgPrint("[GPU布料] DX11设备未就绪\n");
    return;
  }

  s_csVerlet = compileCS(kCS_Verlet, "Verlet");
  s_csPBD = compileCS(kCS_PBD, "PBD");
  s_csRender = compileCS(kCS_Render, "Render");
  s_csRenderBilinear = compileCS(kCS_RenderBilinear, "RenderBilinear");
  s_csBindRigidAccum = compileCS(kCS_BindRigidAccum, "BindRigidAccum");
  s_csBindRigidApply = compileCS(kCS_BindRigidApply, "BindRigidApply");
  if (!s_csVerlet || !s_csPBD || !s_csRender || !s_csRenderBilinear ||
      !s_csBindRigidAccum || !s_csBindRigidApply) {
    dbgPrint("[GPU布料] CS编译失败\n");
    return;
  }

  D3D11_BUFFER_DESC cbd = {};
  cbd.Usage = D3D11_USAGE_DYNAMIC;
  cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
  cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
  cbd.ByteWidth = 160; // 10 float4 (p0~p9)
  g_dx11.device->CreateBuffer(&cbd, nullptr, &s_cbufParams);
  cbd.ByteWidth =
      32; // CBPBD: kcorr, maxStretchSB, maxStretchCloth, start, count + pad
  g_dx11.device->CreateBuffer(&cbd, nullptr, &s_cbufPBD);

  // 绑定区累加缓冲 (int × 64区 × 5: dx,dy,vx,vy,count)
  {
    s_bufBindAccum = createSB(kMaxBindRegions * 5, 4);
    s_uavBindAccum = createUAV(s_bufBindAccum);
  }

  s_gpuReady = true;
  dbgPrint("[GPU布料] DX11 Compute Shader 初始化成功\n");
}

bool initGPU() {
  // call_once确保多线程安全：后台线程和uploadParticles不会同时初始化
  std::call_once(s_gpuInitFlag, initGPUImpl);
  return s_gpuReady;
}

int precompileShaders() {
  // 只走 dx11CompileShader 写磁盘缓存，不 CreateComputeShader（安装/编译期可用）
  static const char* kSrcs[] = {kCS_Verlet, kCS_PBD, kCS_Render, kCS_RenderBilinear,
                                kCS_BindRigidAccum, kCS_BindRigidApply};
  int ok = 0;
  for (const char* src : kSrcs) {
    ID3DBlob* blob = nullptr;
    if (dx11CompileShader(src, "main", "cs_5_0", &blob) && blob) {
      ++ok;
      blob->Release();
    }
  }
  return ok;
}

// ============================================================================
// uploadParticles + uploadConstraints
// ============================================================================
void uploadParticles(const GPUParticleInit *particles, int count, int gridDiv,
                     int physDiv, bool fullMeshMode) {
  if (!s_gpuReady && !initGPU())
    return;

  int need = fullMeshMode ? (physDiv * physDiv) : (gridDiv * gridDiv);

  if (need > s_maxParticles) {
    if (s_bufPos) {
      s_bufPos->Release();
      s_bufPos = nullptr;
    }
    if (s_bufPrev) {
      s_bufPrev->Release();
      s_bufPrev = nullptr;
    }
    if (s_uavPos) {
      s_uavPos->Release();
      s_uavPos = nullptr;
    }
    if (s_uavPrev) {
      s_uavPrev->Release();
      s_uavPrev = nullptr;
    }
    if (s_srvPos) {
      s_srvPos->Release();
      s_srvPos = nullptr;
    }
    if (s_srvPrev) {
      s_srvPrev->Release();
      s_srvPrev = nullptr;
    }

    s_bufPos = createSB(need, 16);
    s_bufPrev = createSB(need, 16);
    s_uavPos = createUAV(s_bufPos);
    s_uavPrev = createUAV(s_bufPrev);
    s_srvPos = createSRV(s_bufPos);
    s_srvPrev = createSRV(s_bufPrev);
    s_maxParticles = need;
  }

  int renderCount = gridDiv * gridDiv;
  if (renderCount > s_bufRenderSize) {
    if (s_bufRender) {
      s_bufRender->Release();
      s_bufRender = nullptr;
    }
    if (s_uavRender) {
      s_uavRender->Release();
      s_uavRender = nullptr;
    }
    if (s_srvRender) {
      s_srvRender->Release();
      s_srvRender = nullptr;
    }

    s_bufRender = createSB(renderCount, 16);
    s_uavRender = createUAV(s_bufRender);
    s_srvRender = createSRV(s_bufRender);
    s_bufRenderSize = renderCount;
  }

  // 上传粒子数据 —
  // 必须填充整个GPU缓冲区大小（pDstBox=nullptr时D3D11拷贝整个缓冲区）
  int uploadCount = std::max(need, s_maxParticles);
  std::vector<f4> posData(uploadCount), prevData(uploadCount);
  for (int i = 0; i < uploadCount; i++) {
    if (i < count) {
      auto &p = particles[i];
      posData[i] = {p.px, p.py, p.boundaryFade, p.invMass};
      prevData[i] = {p.prevX, p.prevY, p.restX, p.restY};
    } else {
      posData[i] = {0, 0, 0, -1.0f}; // inactive
      prevData[i] = {0, 0, 0, 0};
    }
  }
  g_dx11.context->UpdateSubresource(s_bufPos, 0, nullptr, posData.data(), 0, 0);
  g_dx11.context->UpdateSubresource(s_bufPrev, 0, nullptr, prevData.data(), 0,
                                    0);

  // 上传per-particle 烘焙物理参数 + dynamic z (bufPz)
  {
    int metaCount = std::max(uploadCount, 1);
    if (!s_bufParticlePhys) {
      s_bufParticlePhys = createSB(metaCount, 16);
      s_srvParticlePhys = createSRV(s_bufParticlePhys);
    } else {
      D3D11_BUFFER_DESC bd;
      s_bufParticlePhys->GetDesc(&bd);
      if ((int)bd.ByteWidth / 16 < metaCount) {
        if (s_bufParticlePhys) { s_bufParticlePhys->Release(); s_bufParticlePhys = nullptr; }
        if (s_srvParticlePhys) { s_srvParticlePhys->Release(); s_srvParticlePhys = nullptr; }
        s_bufParticlePhys = createSB(metaCount, 16);
        s_srvParticlePhys = createSRV(s_bufParticlePhys);
      }
    }
    std::vector<f4> physData(metaCount);
    for (int i = 0; i < metaCount; i++) {
      if (i < count) {
        auto &pt = particles[i];
        physData[i] = {pt.physSpringK, pt.physDampRate, pt.physGravity, pt.physActive};
      } else {
        physData[i] = {0, 0, 0, -1.0f};
      }
    }
    g_dx11.context->UpdateSubresource(s_bufParticlePhys, 0, nullptr,
                                      physData.data(), 0, 0);

    // bufPz: dynamic z-coordinate, initialized to domeZ (rest z)
    if (!s_bufPz || s_maxParticles < metaCount) {
      if (s_bufPz) { s_bufPz->Release(); s_bufPz = nullptr; }
      if (s_uavPz) { s_uavPz->Release(); s_uavPz = nullptr; }
      if (s_srvPz) { s_srvPz->Release(); s_srvPz = nullptr; }
    }
    if (!s_bufPz) {
      s_bufPz = createSB(metaCount, 16); // float4 = 16 bytes (RWStructuredBuffer<float4> in shader)
      s_uavPz = createUAV(s_bufPz);
      s_srvPz = createSRV(s_bufPz);
    }
    // pz data uploaded from uploadDomeZ (called after uploadParticles)
  }

  g_gpuState.gridDiv = gridDiv;
  g_gpuState.physDiv = fullMeshMode ? physDiv : gridDiv;
  g_gpuState.particleCount = need;
  g_gpuState.active = true;
}

// 穹顶数据上传: 每条曲线 = center.x, center.y, radiusX, radiusY (NDC)
void uploadDomeData(const float *domeData, int domeCount) {
  if (!s_gpuReady)
    return;
  s_domeCount = domeCount;

  if (s_bufDome) {
    s_bufDome->Release();
    s_bufDome = nullptr;
  }
  if (s_srvDome) {
    s_srvDome->Release();
    s_srvDome = nullptr;
  }

  if (s_domeCount > 0) {
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = s_domeCount * 16; // 动态大小, 每条曲线 float4
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    bd.StructureByteStride = 16;
    g_dx11.device->CreateBuffer(&bd, nullptr, &s_bufDome);

    // 上传数据
    std::vector<f4> ddata(s_domeCount, {0, 0, 0, 0});
    for (int i = 0; i < s_domeCount; i++)
      ddata[i] = {domeData[i * 4], domeData[i * 4 + 1], domeData[i * 4 + 2],
                  domeData[i * 4 + 3]};
    g_dx11.context->UpdateSubresource(s_bufDome, 0, nullptr, ddata.data(), 0,
                                      0);

    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    sd.Buffer.NumElements = s_domeCount;
    g_dx11.device->CreateShaderResourceView(s_bufDome, &sd, &s_srvDome);
  }
}

// 穹顶z预计算数据上传 (rebuild时调用)
void uploadDomeZ(const float *domeZ, int count) {
  if (!s_gpuReady || count <= 0)
    return;

  if (s_bufDomeZ) {
    s_bufDomeZ->Release();
    s_bufDomeZ = nullptr;
  }
  if (s_srvDomeZ) {
    s_srvDomeZ->Release();
    s_srvDomeZ = nullptr;
  }

  D3D11_BUFFER_DESC bd = {};
  bd.ByteWidth = count * 4; // float per particle
  bd.Usage = D3D11_USAGE_DEFAULT;
  bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
  bd.StructureByteStride = 4;
  g_dx11.device->CreateBuffer(&bd, nullptr, &s_bufDomeZ);
  g_dx11.context->UpdateSubresource(s_bufDomeZ, 0, nullptr, domeZ, 0, 0);

  D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
  sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
  sd.Buffer.NumElements = count;
  g_dx11.device->CreateShaderResourceView(s_bufDomeZ, &sd, &s_srvDomeZ);

  // Initialize bufPz with domeZ values (rest z = initial z position)
  if (s_bufPz) {
    // bufPz 大小 = s_maxParticles (由 uploadParticles 创建)
    // UpdateSubresource(pDstBox=nullptr) 要求源数据 = 目标缓冲区大小
    int pzCount = s_maxParticles;
    if (pzCount < count) pzCount = count;
    std::vector<f4> pzData(pzCount);
    for (int i = 0; i < pzCount; i++) {
      if (i < count)
        pzData[i] = {domeZ[i], domeZ[i], 0.0f, 0.0f}; // x=current z, y=prev z
      else
        pzData[i] = {0, 0, 0, 0};
    }
    g_dx11.context->UpdateSubresource(s_bufPz, 0, nullptr, pzData.data(), 0, 0);
  }
}

// 约束上传 + 图着色
// constraints: 每个元素 = (p0, p1, restLength)
void uploadConstraints(const int *conP0, const int *conP1, const float *conRest,
                       int conCount) {
  if (!s_gpuReady)
    return;

  // 1. 构建约束缓冲
  if (conCount > s_maxConstraints) {
    if (s_bufCon) {
      s_bufCon->Release();
      s_bufCon = nullptr;
    }
    if (s_srvCon) {
      s_srvCon->Release();
      s_srvCon = nullptr;
    }
    s_bufCon = createSB(conCount, 16);
    s_srvCon = createSRV(s_bufCon);
    s_maxConstraints = conCount;
  }

  // 上传约束数据 float4(p0, p1, restLength, 0) — 必须填充整个GPU缓冲区大小
  int uploadConCount = std::max(conCount > 0 ? conCount : 1, s_maxConstraints);
  std::vector<f4> conData(uploadConCount);
  for (int i = 0; i < uploadConCount; i++) {
    if (i < conCount) {
      conData[i] = {(float)conP0[i], (float)conP1[i], conRest[i], 0.0f};
    } else {
      conData[i] = {0, 0, 0, 0}; // dummy
    }
  }
  if (conCount > 0) {
    g_dx11.context->UpdateSubresource(s_bufCon, 0, nullptr, conData.data(), 0,
                                      0);
  }

  // 2. 贪心图着色: 相邻约束(共享粒子)不同色
  // 构建每个粒子的约束列表
  int maxPidx = 0;
  for (int i = 0; i < conCount; i++) {
    maxPidx = std::max(maxPidx, std::max(conP0[i], conP1[i]));
  }
  std::vector<std::vector<int>> particleCons(maxPidx + 1);
  for (int i = 0; i < conCount; i++) {
    particleCons[conP0[i]].push_back(i);
    particleCons[conP1[i]].push_back(i);
  }

  std::vector<int> conColor(conCount, -1);
  int maxColor = 0;
  for (int ci = 0; ci < conCount; ci++) {
    int p0 = conP0[ci], p1 = conP1[ci];
    // 找出已被使用的颜色
    bool used[16] = {};
    for (int cj : particleCons[p0]) {
      if (conColor[cj] >= 0 && conColor[cj] < 16)
        used[conColor[cj]] = true;
    }
    for (int cj : particleCons[p1]) {
      if (conColor[cj] >= 0 && conColor[cj] < 16)
        used[conColor[cj]] = true;
    }
    // 分配最小可用颜色
    int c = 0;
    while (c < 16 && used[c])
      c++;
    conColor[ci] = c;
    maxColor = std::max(maxColor, c);
  }
  s_numColors = maxColor + 1;

  // 3. 按颜色重排约束
  s_colorStarts.assign(s_numColors, 0);
  s_colorCounts.assign(s_numColors, 0);
  for (int c = 0; c < s_numColors; c++)
    s_colorCounts[c] = (int)std::count(conColor.begin(), conColor.end(), c);

  s_colorStarts[0] = 0;
  for (int c = 1; c < s_numColors; c++)
    s_colorStarts[c] = s_colorStarts[c - 1] + s_colorCounts[c - 1];

  std::vector<int> writePos(s_numColors, 0);
  for (int c = 1; c < s_numColors; c++)
    writePos[c] = s_colorStarts[c];

  // 按颜色重排约束 — 同样填充到GPU缓冲区大小
  std::vector<f4> sortedCon(uploadConCount);
  for (int i = 0; i < uploadConCount; i++) {
    sortedCon[i] = {0, 0, 0, 0}; // dummy placeholder
  }
  for (int ci = 0; ci < conCount; ci++) {
    int c = conColor[ci];
    int dst = writePos[c]++;
    sortedCon[dst] = {(float)conP0[ci], (float)conP1[ci], conRest[ci], 0.0f};
  }
  if (conCount > 0) {
    g_dx11.context->UpdateSubresource(s_bufCon, 0, nullptr, sortedCon.data(), 0,
                                      0);
  }
}

// ============================================================================
// stepPhysics
// ============================================================================
void stepPhysics(const GPUPhysicsParams &params) {
  // --cpu 时绝不允许走到这里; 若触发即路径被绕过
  if (isForceCPUSoftBody()) {
    dbgPrint("[FATAL] sbgpu::stepPhysics 在 --cpu 下被调用 — 柔体后端被绕过\n");
    std::abort();
  }
  if (!s_gpuReady || !g_gpuState.active)
    return;
  auto *ctx = g_dx11.context;

  // 上传参数
  struct CB {
    float p0[4], p1[4], p2[4], p3[4], p4[4], p5[4], p6[4], p7[4], p8[4], p9[4];
  } cb;
  cb.p0[0] = params.dt2;
  cb.p0[1] = params.damping;
  cb.p0[2] = params.gravity;
  cb.p0[3] = params.springK;
  cb.p1[0] = params.dragInf;
  cb.p1[1] = params.imageVelX;
  cb.p1[2] = params.imageVelY;
  cb.p1[3] = params.domeHeight;
  cb.p2[0] = params.invScale;
  cb.p2[1] = (float)params.gridDiv;
  cb.p2[2] = (float)params.physDiv;
  cb.p2[3] = (float)params.particleCount;
  cb.p3[0] = (float)params.fullMeshMode;
  cb.p3[1] = (float)params.interactType;
  cb.p3[2] = params.interactU;
  cb.p3[3] = params.interactV;
  cb.p4[0] = params.interactStrength;
  cb.p4[1] = params.interactRadius;
  cb.p4[2] = params.interactTargetX;
  cb.p4[3] = params.interactTargetY;
  cb.p5[0] = params.interactDragStr;
  cb.p5[1] = 1.0f / params.invScale;
  cb.p5[2] = params.curveSpringK;
  cb.p5[3] = params.curveGravity;
  cb.p6[0] = (float)params.domeCount;
  cb.p6[1] = params.curveDamping;
  cb.p6[2] = params.imgAspect;
  cb.p6[3] = 0; // stepIndex, updated per substep
  cb.p7[0] = params.windForceX;
  cb.p7[1] = params.windForceY;
  cb.p7[2] = params.windActive;
  cb.p7[3] = params.windClothBoost;
  cb.p8[0] = params.windWavelength;
  cb.p8[1] = params.windFrequency;
  cb.p8[2] = params.windTime;
  cb.p8[3] = params.windAffectsCloth;
  // 布料专用风力 (气动方向, 仅作用于布料粒子)
  cb.p9[0] = params.windClothForceX;
  cb.p9[1] = params.windClothForceY;
  cb.p9[2] = params.windClothActive;
  cb.p9[3] = params.dt; // 子步dt → 粒子 dampRate 烘焙回放

  float kcorr = 1.0f - powf(1.0f - params.stiffness,
                            1.0f / std::max(1, params.iterations));
  float kcorrCurve = 1.0f - powf(1.0f - params.curveStiffness,
                                 1.0f / std::max(1, params.iterations));

  ID3D11UnorderedAccessView *nullUAVs2[] = {nullptr, nullptr};
  ID3D11UnorderedAccessView *nullUAV1[] = {nullptr};

  D3D11_MAPPED_SUBRESOURCE mp;

  // clothRigid: 跳过所有物理计算, 直接渲染rest位置
  if (!params.clothRigid) {
    for (int step = 0; step < params.substeps; step++) {
      // 更新stepIndex到cbuffer (0=第一个substep, 冲量只在此步施加)
      cb.p6[3] = (float)step;
      if (SUCCEEDED(
              ctx->Map(s_cbufParams, 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) {
        memcpy(mp.pData, &cb, sizeof(cb));
        ctx->Unmap(s_cbufParams, 0);
      }
      // === Verlet ===
      ctx->CSSetShader(s_csVerlet, nullptr, 0);
      ctx->CSSetConstantBuffers(0, 1, &s_cbufParams);
      // UAV: u0=pos, u1=prev, u2=pz
      ID3D11UnorderedAccessView *uavs3[] = {s_uavPos, s_uavPrev, s_uavPz};
      ctx->CSSetUnorderedAccessViews(0, 3, uavs3, nullptr);
      ID3D11ShaderResourceView *srvPhys = s_srvParticlePhys;
      if (srvPhys)
        ctx->CSSetShaderResources(2, 1, &srvPhys);
      ID3D11ShaderResourceView *srvDomeZ = s_srvDomeZ;
      if (srvDomeZ)
        ctx->CSSetShaderResources(3, 1, &srvDomeZ);
      ctx->Dispatch((params.particleCount + 63) / 64, 1, 1);
      ID3D11UnorderedAccessView *nullUAVs3[] = {nullptr, nullptr, nullptr};
      ctx->CSSetUnorderedAccessViews(0, 3, nullUAVs3, nullptr);
      ID3D11ShaderResourceView *nullSRVs2[] = {nullptr, nullptr};

      // === PBD ===
      for (int iter = 0; iter < params.iterations; iter++) {
        for (int c = 0; c < s_numColors; c++) {
          uint32_t cnt = s_colorCounts[c];
          if (cnt == 0)
            continue;

          struct CBPBD {
            float kcorr;
            float kcorrCurve;
            float maxStretchSB;
            float maxStretchCloth;
            uint32_t start;
            uint32_t count;
            float pad[2];
          } pbdc;
          pbdc.kcorr = kcorr;
          pbdc.kcorrCurve = kcorrCurve;
          pbdc.maxStretchSB = params.maxStretchSB;
          pbdc.maxStretchCloth = params.maxStretchCloth;
          pbdc.start = s_colorStarts[c];
          pbdc.count = cnt;
          if (SUCCEEDED(
                  ctx->Map(s_cbufPBD, 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) {
            memcpy(mp.pData, &pbdc, sizeof(pbdc));
            ctx->Unmap(s_cbufPBD, 0);
          }

          ctx->CSSetShader(s_csPBD, nullptr, 0);
          ctx->CSSetConstantBuffers(0, 1, &s_cbufParams);
          ctx->CSSetConstantBuffers(1, 1, &s_cbufPBD);
          ctx->CSSetShaderResources(0, 1, &s_srvCon);
          ID3D11UnorderedAccessView *uav1[] = {s_uavPos};
          ctx->CSSetUnorderedAccessViews(0, 1, uav1, nullptr);
          ctx->Dispatch((cnt + 63) / 64, 1, 1);
          ctx->CSSetUnorderedAccessViews(0, 1, nullUAV1, nullptr);
        }
      }
    }
  } // endif !clothRigid

  // === 人脸/静物绑定区刚性投影 (全区精确平均位移) ===
  if (!params.clothRigid && s_csBindRigidAccum && s_csBindRigidApply &&
      s_srvParticlePhys && s_uavBindAccum) {
    // 清零累加缓冲
    int zeros[kMaxBindRegions * 5] = {};
    g_dx11.context->UpdateSubresource(s_bufBindAccum, 0, nullptr, zeros, 0, 0);

    ID3D11UnorderedAccessView *uavsBind[] = {s_uavPos, s_uavPrev, s_uavBindAccum};
    ID3D11ShaderResourceView *srvPhysBind = s_srvParticlePhys;
    ctx->CSSetConstantBuffers(0, 1, &s_cbufParams);
    ctx->CSSetUnorderedAccessViews(0, 3, uavsBind, nullptr);
    ctx->CSSetShaderResources(2, 1, &srvPhysBind);

    ctx->CSSetShader(s_csBindRigidAccum, nullptr, 0);
    ctx->Dispatch((params.particleCount + 63) / 64, 1, 1);

    ctx->CSSetShader(s_csBindRigidApply, nullptr, 0);
    ctx->Dispatch((params.particleCount + 63) / 64, 1, 1);

    ID3D11UnorderedAccessView *nullUAVsBind[] = {nullptr, nullptr, nullptr};
    ctx->CSSetUnorderedAccessViews(0, 3, nullUAVsBind, nullptr);
    ID3D11ShaderResourceView *nullSRVBind[] = {nullptr};
    ctx->CSSetShaderResources(2, 1, nullSRVBind);
  }

  // === 渲染输出 ===
  // mode 1(纯全图布料) 和 mode 2(混合) 都用Bilinear(physDiv可能<gridDiv)
  bool useBilinear = (params.fullMeshMode > 0);
  ctx->CSSetShader(useBilinear ? s_csRenderBilinear : s_csRender, nullptr, 0);
  ctx->CSSetConstantBuffers(0, 1, &s_cbufParams);
  ctx->CSSetShaderResources(0, 1, &s_srvPos);
  ctx->CSSetShaderResources(1, 1, &s_srvPrev);
  // t2 = 预计算的domeZ (rebuild时上传)
  if (s_srvDomeZ)
    ctx->CSSetShaderResources(2, 1, &s_srvDomeZ);
  ID3D11UnorderedAccessView *outUAV[] = {s_uavRender};
  ctx->CSSetUnorderedAccessViews(0, 1, outUAV, nullptr);

  int rCount = params.gridDiv * params.gridDiv;
  ctx->Dispatch((rCount + 63) / 64, 1, 1);

  // 清理
  ID3D11ShaderResourceView *nullSRVs[] = {nullptr, nullptr, nullptr};
  ctx->CSSetShaderResources(0, 3, nullSRVs);
  ctx->CSSetUnorderedAccessViews(0, 1, nullUAV1, nullptr);
  ctx->CSSetShader(nullptr, nullptr, 0);

}

void shutdownGPU() {
#define REL(x)                                                                 \
  if (x) {                                                                     \
    x->Release();                                                              \
    x = nullptr;                                                               \
  }
  REL(s_csVerlet);
  REL(s_csPBD);
  REL(s_csRender);
  REL(s_csRenderBilinear);
  REL(s_csBindRigidAccum);
  REL(s_csBindRigidApply);
  REL(s_bufPos);
  REL(s_bufPrev);
  REL(s_bufCon);
  REL(s_bufRender);
  REL(s_bufBindAccum);
  REL(s_bufDome);
  REL(s_bufDomeZ);
  REL(s_uavPos);
  REL(s_uavPrev);
  REL(s_uavRender);
  REL(s_uavBindAccum);
  REL(s_srvPos);
  REL(s_srvPrev);
  REL(s_srvCon);
  REL(s_srvRender);
  REL(s_srvDome);
  REL(s_srvDomeZ);
  REL(s_bufParticlePhys);
  REL(s_bufPz);
  REL(s_uavPz);
  REL(s_srvPz);
  REL(s_srvParticlePhys);
  REL(s_cbufParams);
  REL(s_cbufPBD);
  if (s_stagingBuf) {
    s_stagingBuf->Release();
    s_stagingBuf = nullptr;
  }
#undef REL
  s_gpuReady = false;
  s_maxParticles = s_maxConstraints = s_bufRenderSize = 0;
  g_gpuState.active = false;
}

bool isAvailable() { return s_gpuReady; }
void *getRenderSRV() { return (void *)s_srvRender; }

// ============================================================================
// readbackPositions — GPU→CPU回读渲染位置
// ============================================================================
bool readbackPositions(float *outXyz, int maxCount, int startIdx) {
  if (!s_gpuReady || !s_bufRender)
    return false;

  int need = s_bufRenderSize;
  if (need > maxCount)
    need = maxCount;
  UINT byteSize = need * 16; // float4 per vertex

  // 创建/重建staging buffer
  if (!s_stagingBuf || s_stagingSize < (int)(s_bufRenderSize * 16)) {
    if (s_stagingBuf) {
      s_stagingBuf->Release();
      s_stagingBuf = nullptr;
    }
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = s_bufRenderSize * 16;
    bd.Usage = D3D11_USAGE_STAGING;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    bd.MiscFlags = 0;
    g_dx11.device->CreateBuffer(&bd, nullptr, &s_stagingBuf);
    s_stagingSize = s_bufRenderSize * 16;
  }

  // GPU→staging copy
  g_dx11.context->CopyResource(s_stagingBuf, s_bufRender);

  // Map & read
  D3D11_MAPPED_SUBRESOURCE mp;
  if (FAILED(g_dx11.context->Map(s_stagingBuf, 0, D3D11_MAP_READ, 0, &mp))) {
    return false;
  }

  const float *src = (const float *)mp.pData;
  for (int i = 0; i < need; i++) {
    int si = startIdx + i;
    if (si >= s_bufRenderSize)
      break;
    outXyz[i * 3 + 0] = src[si * 4 + 0];
    outXyz[i * 3 + 1] = src[si * 4 + 1];
    outXyz[i * 3 + 2] = src[si * 4 + 2];
  }
  g_dx11.context->Unmap(s_stagingBuf, 0);
  return true;
}

// Debug: read back raw physics particle data (bufPos) for diagnostics
bool readbackParticles(float *outXYZW, int maxCount) {
  if (!s_gpuReady || !s_bufPos)
    return false;
  int count = std::min(maxCount, s_maxParticles);
  if (!s_stagingBuf || s_stagingSize < (int)(s_maxParticles * 16)) {
    if (s_stagingBuf) { s_stagingBuf->Release(); s_stagingBuf = nullptr; }
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = s_maxParticles * 16;
    bd.Usage = D3D11_USAGE_STAGING;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    g_dx11.device->CreateBuffer(&bd, nullptr, &s_stagingBuf);
    s_stagingSize = s_maxParticles * 16;
  }
  g_dx11.context->CopyResource(s_stagingBuf, s_bufPos);
  D3D11_MAPPED_SUBRESOURCE mp;
  if (FAILED(g_dx11.context->Map(s_stagingBuf, 0, D3D11_MAP_READ, 0, &mp)))
    return false;
  const float *src = (const float *)mp.pData;
  for (int i = 0; i < count; i++) {
    outXYZW[i*4+0] = src[i*4+0]; // px
    outXYZW[i*4+1] = src[i*4+1]; // py
    outXYZW[i*4+2] = src[i*4+2]; // boundaryFade
    outXYZW[i*4+3] = src[i*4+3]; // invMass
  }
  g_dx11.context->Unmap(s_stagingBuf, 0);
  return true;
}

// ============================================================================
// updateParticlesGPU — 批量增量更新粒子到GPU (poke/drag后调用)
// 只更新受影响粒子的pos和prev, 不重置其他粒子的GPU物理状态
// ============================================================================
static ID3D11Buffer *s_batchStage = nullptr;
static int s_batchStageSize = 0;

void updateParticlesGPU(const GPUParticleInit *particles, const int *indices,
                        int count) {
  if (!s_gpuReady || !s_bufPos || count <= 0)
    return;

  // 创建/重建staging buffer (够大就行)
  int needSize = s_maxParticles * 16;
  if (!s_batchStage || s_batchStageSize < needSize) {
    if (s_batchStage) {
      s_batchStage->Release();
      s_batchStage = nullptr;
    }
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = needSize;
    bd.Usage = D3D11_USAGE_STAGING;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    g_dx11.device->CreateBuffer(&bd, nullptr, &s_batchStage);
    s_batchStageSize = needSize;
  }

  // 读GPU当前pos
  g_dx11.context->CopyResource(s_batchStage, s_bufPos);
  D3D11_MAPPED_SUBRESOURCE mp;
  if (FAILED(g_dx11.context->Map(s_batchStage, 0, D3D11_MAP_READ, 0, &mp)))
    return;

  // 修改受影响粒子的pos.xy
  f4 *posData = (f4 *)mp.pData;
  for (int i = 0; i < count; i++) {
    int idx = indices[i];
    if (idx < 0 || idx >= s_maxParticles)
      continue;
    posData[idx].x = particles[idx].px;
    posData[idx].y = particles[idx].py;
    // 保留z(boundaryFade)和w(invMass)
  }
  g_dx11.context->Unmap(s_batchStage, 0);

  // 写回GPU pos
  g_dx11.context->CopyResource(s_bufPos, s_batchStage);

  // 同理更新prev
  g_dx11.context->CopyResource(s_batchStage, s_bufPrev);
  if (SUCCEEDED(g_dx11.context->Map(s_batchStage, 0, D3D11_MAP_READ, 0, &mp))) {
    f4 *prevData = (f4 *)mp.pData;
    for (int i = 0; i < count; i++) {
      int idx = indices[i];
      if (idx < 0 || idx >= s_maxParticles)
        continue;
      prevData[idx].x = particles[idx].prevX;
      prevData[idx].y = particles[idx].prevY;
      // 保留zw(restXY)
    }
    g_dx11.context->Unmap(s_batchStage, 0);
  }
  g_dx11.context->CopyResource(s_bufPrev, s_batchStage);
}

} // namespace sbgpu

#endif // FCC_USE_DX11
