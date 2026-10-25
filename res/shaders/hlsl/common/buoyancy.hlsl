// ============================================================================
// [common/buoyancy.hlsl] 真实浮力物理库 (#2412)
//
// 基于 #10284 波面信息图(海洋grid网格+FFT+交互波叠加的真实水面场)与
// 海洋对齐参数(uOceanAlignA/B/C/D)的浮力求解。消费方:
//   - cs_physics/c2_life_ground.hlsl 叶族(落叶/花瓣/蒲公英/纸片)漂浮重构
//   - cs_physics/c2_life_ground.hlsl 3D物体(动态注册mesh类型)块体浮沉
//
// 物理模型 (行业标准: 船舶垂荡线性化 + 球冠排水):
//   薄片(叶/纸): 水线面面积 A、吃水线性化 → 垂荡弹簧 ω=√(ρ_w·g·A/m)
//     (柳叶实测 A=2000mm² m=0.36g → ω≈7.4rad/s≈1.2Hz, 阻尼比ζ≈0.45)
//   块体(3D物体): 球近似排水 V_sub=πh²(3r-h)/3 (h=球冠高) →
//     a_buoy = g·(V_sub/V_full)/ρ_obj 沿波面法线 (ρ_obj=g/cm³相对水)
//   波浪激励: 行波精确式 ∂h/∂t = -c·∂h/∂s (c=相速, s=传播方向);
//     波面坡度由信息图法线重建 slope=(-n.x/n.y, -n.z/n.y)
//   水阻力: 线性+二次 (浸没比加权) + 水流拖拽 (v_rel 对 v_flow 一阶追踪)
//   附加质量: 入水瞬间有效惯性 ×(1+0.5·浸没比) (流体伴随加速, 抗冲击振荡)
//
// 数值稳定: 显式欧拉弹簧要求 ω·dt≤0.45 — 大dt(掉帧)时ω_eff钳制。
// 寄存器压力: 纯函数库无局部数组, 标量/vec2/vec3 内联 (粒子CS寄存器敏感)。
// 依赖(声明于decl_env_water.hlsl, 本文件被其尾部include):
//   uOceanSurfTex(t40)/s0/uOceanAlignD/uOceanHorizon
// ============================================================================
#ifndef FCC_BUOYANCY_HLSL
#define FCC_BUOYANCY_HLSL

// ── 浮力常量 (px域标定; g_px=980 与 b2 gravity 同量级) ──
static const float kBuoyG        = 980.0;   // 重力 px/s² (px=cm 换算域)
// #11328 风主令: 叶/瓣/蒲薄片浮力=绑定海洋grid**严格跟随**波浪起伏
// (准静态贴浪 — 物理ω≈233rad/s超帧率, 取视觉准静态ω=45: 波浪周期2~6s
// 一阶滞后2ζ/ω≈44ms(波速×0.044≈8px内)传递比≈1.0; 入水冲击经阻尼
// 2ζω=90/s在~0.1s内制动贴面, 临界阻尼ζ=1零过冲不掉队)
static const float kBuoyLeafOmega = 45.0;   // 垂荡固有频率 rad/s (严格跟随)
static const float kBuoyLeafZeta  = 1.0;    // 阻尼比 (临界=无过冲直接贴)
static const float kBuoyMaxA      = 4800.0; // 加速度饱和 (4.9g — 急浪可追)

// 波面信息图采样 → 水面状态 (px域):
//   out: (waterY_px=波高px, nX, nZ 法线xz分量, valid)
// pxPerM: 当前深度 px/m; 无效(非水面/无图) 返回 valid=0 且 waterY_px=0
float4 buoySurfState(float2 iuv, float pxPerM) {
    float4 sInfo = oceanSurfAt(iuv);
    if (sInfo.w >= 0.0)
        return float4(sInfo.r * pxPerM, sInfo.g, sInfo.b, 1.0);
    return float4(0.0, 0.0, 0.0, 0.0);
}

// 波面垂直速度 (px/s): 行波 ∂h/∂t = -c·(∂h/∂x·dirX + ∂h/∂z·dirZ);
// 坡度由法线重建 slope=(-n.x/n.y, -n.z/n.y); c=uOceanAlignD.z (相速/流速m/s)
// n.y=√(1-x²-z²) (波面朝上恒正)。px 域: v_px = v_m · pxPerM。
float buoyWaveVelY(float2 n_xz, float pxPerM) {
    float nY = sqrt(max(1.0 - dot(n_xz, n_xz), 1e-6));
    // 坡度钳±1.2 (tan50°): 近岸截断/远场量化法线可病态, 防速度爆炸
    float2 slope = clamp(float2(-n_xz.x / nY, -n_xz.y / nY), -1.2, 1.2);
    float cM = max(uOceanAlignD.z, 0.0);
    // 传播方向=流向 (D.xy 单位向量); 坡度在传播方向上的投影
    float dHdt_m = -cM * dot(slope, normalize(max(uOceanAlignD.xy,
                                                  float2(0.0, 1.0))));
    return dHdt_m * pxPerM;
}

// ── 薄片浮力垂荡 (叶/瓣/蒲/纸; 弹簧-阻尼线性化) ──
// pos.y 已含本帧 b4 积分; 本函数产出本帧 y 加速度 (调用方积分覆盖漂浮态):
//   a = ω²·(waterY - objY) - 2ζω·(vY - vWaveY)   [饱和 ±kBuoyMaxA]
// 入: waterY_px=目标水线(平滑后), vWaveY_px=波面垂直速度, vY=物体当前vy
float buoyLeafAccelY(float objY, float waterY, float vY, float vWaveY,
                     float dt, float seed) {
    float omega = kBuoyLeafOmega * (0.9 + seed * 0.20);  // 每叶微差(±10%)
    // 半隐式欧拉(symplectic)稳定域 ω·dt<2 — 留0.2裕量钳(掉帧软化)
    omega = min(omega, 1.8 / max(dt, 1e-4));
    float zeta = kBuoyLeafZeta;
    float a = omega * omega * (waterY - objY)
            - 2.0 * zeta * omega * (vY - vWaveY);
    return clamp(a, -kBuoyMaxA, kBuoyMaxA);
}

// ── 块体浮力 (3D物体球近似; 返回加速度px/s² + 浸没比) ──
// in: sub_m=中心在水下深度m(>0浸没), r_m=球半径, rho=密度(g/cm³, 水=1),
//     vRel_px=相对水速度(v - v_water, px域), nUp=浮力方向(波面法线)
// out: float4(xyz=加速度px/s², w=浸没比Vs/Vf 0~1)
float4 buoyBodyForce(float sub_m, float r_m, float rho,
                     float3 vRel_px, float3 nUp) {
    // #11328 远场量纲防护: pxPerM远处→1, 15px物体会被当15m球(排水/浮力
    // 量纲崩坏困水底); 真实物体米尺寸有界 → 半径钳[0.02, 2.0]m
    r_m = clamp(r_m, 0.02, 2.0);
    // 球冠高 h: 中心在水面上(sub<0) h=r+sub (0..r); 水下 h=r+sub (r..2r)
    float h = clamp(r_m + sub_m, 0.0, 2.0 * r_m);
    float Vf = (4.0 / 3.0) * 3.14159265 * r_m * r_m * r_m;
    float Vs = 3.14159265 * h * h * (3.0 * r_m - h) / 3.0;
    float sFrac = clamp(Vs / max(Vf, 1e-9), 0.0, 1.0);   // 浸没比
    if (sFrac <= 0.0) return float4(0.0, 0.0, 0.0, 0.0);
    // 浮力: F/m = g·(Vs/Vf)/ρ 沿法线向上 (ρ相对水, g px域)
    float aB = kBuoyG * sFrac / max(rho, 0.05);
    // 水阻力 (浸没比加权; 线性 1.2/s + 二次 0.002/px) + 附加质量
    float vRelMag = length(vRel_px);
    float3 aDrag = -(vRel_px * (1.2 * sFrac)
                   + vRel_px * vRelMag * (0.002 * sFrac));
    float3 a = nUp * aB + aDrag;
    a /= (1.0 + 0.5 * sFrac);   // 附加质量 (流体伴随加速)
    return float4(a, sFrac);
}

#endif // FCC_BUOYANCY_HLSL
