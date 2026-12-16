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
    // 水阻力 (浸没比加权; 线性 2.4/s + 二次 0.005/px) + 附加质量
    // #12359 阻力×2(风主令: 碎片落水在水面弹跳过高) — 低密度物(木0.2)
    // 全浸浮力a=g/ρ=4900px/s², 旧阻力(1.2/0.002)耗散不足→出水速度≈入水
    // 速度=蹦床; ×2后上浮段600px/s时阻力≈3900px/s², 动能大部分耗散,
    // 冒头即稳(真实木板入水扑通贴面, 冒头<~30px)。
    float vRelMag = length(vRel_px);
    float3 aDrag = -(vRel_px * (2.4 * sFrac)
                   + vRel_px * vRelMag * (0.005 * sFrac));
    float3 a = nUp * aB + aDrag;
    a /= (1.0 + 0.5 * sFrac);   // 附加质量 (流体伴随加速)
    return float4(a, sFrac);
}

// ── #2990 船体几何浮力 (3D物体按真实mesh包围盒排水/吃水) ──
// hull=(rx,yMin,yMax,rz) 局部单位域; scalePx = 粒子size×screenScale (mesh→屏幕px)。
// 旋转链与VS beh17/18同源: Rx(pitch) → Ry(yaw)(不改竖直) → Rz(roll屏幕面)。
// 出参: (竖直中心偏移px, 竖直半高px, 全高px) — 吃水线由物体实际底部/顶部决定。
float3 hullVertBox(float4 hull, float scalePx, float pitR, float rollR) {
    float hy = 0.5 * (hull.z - hull.y);
    float yc = 0.5 * (hull.z + hull.y);
    float ca = abs(cos(pitR)), sa = abs(sin(pitR));
    float cr = abs(cos(rollR)), sr = abs(sin(rollR));
    // VS序: v·Rx(pitch) → Ry(yaw,不改y) → Rz(roll屏幕面)
    //   |y| ≤ (hy·|cp| + rz·|sp|)·|cr| + rx·|sr|
    float halfV = (hy * ca + hull.w * sa) * cr + hull.x * sr;
    // 盒中心像: Rx/Rz后的y = cp·cr·yc (带符号, 与VS mx/mz逐位同构; yaw不改y)
    return float3(cos(pitR) * cos(rollR) * yc * scalePx,
                  halfV * scalePx, 2.0 * halfV * scalePx);
}

// 跨船体足迹平均波面 (px域; 5 tap: 中心+四向±offUv)。
// 物理: 浮体响应足迹上的平均水面 — 波长小于船体的毛细波/涟漪被空间低通滤除
// (单点采样让大木箱忠实跟随FFT细节级联 = 漂浮乱跳根因)。
// 出参: (波高px, 法线x, 法线z, valid)
float4 buoyHullSurf(float2 iuv, float2 offUv, float pxPerM) {
    float4 s0 = oceanSurfAt(iuv);
    float4 s1 = oceanSurfAt(iuv + float2(offUv.x, 0.0));
    float4 s2 = oceanSurfAt(iuv - float2(offUv.x, 0.0));
    float4 s3 = oceanSurfAt(iuv + float2(0.0, offUv.y));
    float4 s4 = oceanSurfAt(iuv - float2(0.0, offUv.y));
    float h = 0.0, nx = 0.0, nz = 0.0, n = 0.0;
    if (s0.w >= 0.0) { h += s0.r; nx += s0.g; nz += s0.b; n += 1.0; }
    if (s1.w >= 0.0) { h += s1.r * 0.75; nx += s1.g * 0.75; nz += s1.b * 0.75; n += 0.75; }
    if (s2.w >= 0.0) { h += s2.r * 0.75; nx += s2.g * 0.75; nz += s2.b * 0.75; n += 0.75; }
    if (s3.w >= 0.0) { h += s3.r * 0.6; nx += s3.g * 0.6; nz += s3.b * 0.6; n += 0.6; }
    if (s4.w >= 0.0) { h += s4.r * 0.6; nx += s4.g * 0.6; nz += s4.b * 0.6; n += 0.6; }
    if (n <= 0.0) return float4(0.0, 0.0, 0.0, 0.0);
    return float4(h / n * pxPerM, nx / n, nz / n, 1.0);
}

// 船体浮力加速度 (px/s²) + 浸没比 u。
// u=水下体积分数(棱柱近似 V=u·V_full; 器物以箱/桶形态为主, 收尖体ρ>1自沉),
// 平衡: a_buoy = gPx·u/ρ 沿**反重力轴(0,1,0)** ⇒ 终态 u=ρ ⇒ 吃水 = ρ×船高(木半浸/瓷全沉)。
// #3483 阿基米德方向修正: F_buoy=-ρw·g·V_sub, 方向恒与重力反向共线, **非波面法线**。
// 旧版沿 nUp=(nB.x,nUpY,nB.y) 施力(兼含两处域错误): ①波面法线斜率分量×低密度
// 放大(ρ=0.05: aB=20·gPx, 诊断实测持续~2700px/s²水平力)把漂浮器物以~1000px/s
// 推向相机/近场, 水线随深度跌破屏底 → overWater翻false → 陆地链钉图片底部
// (风主#16960/#16964 "器物下落到图片底部/2D屏幕重力"根因); ②nB.y是世界z法线
// 分量, 粒子z轴(大=近)与世界z(+z=远)反号, 直接作粒子z力=方向反。
// 波面倾斜的物理表达=姿态随波(调用方tgtR/tgtP独立消费nB), 非力方向。
// gPx **必须与 b3 施加的重力同源** (#2720: gravity=980×worldK, worldK=图片渲染高/1000)
// — 用固定 kBuoyG 会让平衡吃水 u=ρ×worldK, 放大图片沉水/缩小图片上浮(#2990风主#15218)。
// hullHpx=船体竖直全高px, dt=帧步长。垂荡线性化 da/ddraft=-gPx/(ρ·H·am) ⇒
// ω=√(gPx/(ρ·H·am))。**阻尼只作用于竖直分量**(2ζω, ζ=0.9 近临界): 旧固定
// 4.8u(ρ=0.2时≈1/s ⇒ ζ≈0.07)欠阻尼=落水反复弹跳(风主#15218-2); 而把强阻尼
// 加到全分量会砍掉水平随流漂移。二次项保留=高速入水冲击(slamming)耗散。
float4 buoyHullAccel(float uSub, float rho, float3 vRel_px,
                     float gPx, float hullHpx, float dt) {
    if (uSub <= 0.0) return float4(0.0, 0.0, 0.0, 0.0);
    float am = 1.0 + 0.6 * uSub;   // 附加质量 (m+m_a)a = F_buoy − W + drag
    float aB = gPx * uSub / max(rho, 0.05);
    float vM = length(vRel_px);
    float omega = sqrt(gPx / max(max(rho, 0.05) * max(hullHpx, 4.0) * am, 1e-3));
    float dY = min(2.0 * 0.9 * omega, 1.2 / max(dt, 1e-4)) * am;
    float dXZ = 2.4 * uSub;        // 水平: 温和拖拽(保留随流漂移)
    // "重力补偿项"(gPx·0.6u)与阻力同除 am ⇒ u=ρ 时竖直合力恒为0(吃水精确),
    // 恢复力被 am 抑制(低密度物不会猛地弹出水面)。
    float3 aDrag = -float3(vRel_px.xz * dXZ, vRel_px.y * dY)
                   - vRel_px * vM * (0.012 * uSub * am);
    float3 a = (float3(0.0, aB + gPx * (am - 1.0), 0.0) + aDrag) / am;
    return float4(a, uSub);
}

#endif // FCC_BUOYANCY_HLSL
