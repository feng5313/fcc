
// ============================================================================
// ps_ocean_surface.hlsl — 波面信息图 (SurfaceInfoMap #10284 风主令)
//
// 图片 UV 域任意 2D 点 → 该点海面 3D 状态 (输出 RGBA16F, 图片UV空间):
//   R = waterY   叠加 grid表面(FFT主波+细节级联位移) + 交互波(平流后) 的
//                真实水面高度 m (含岸坡浅水衰减/截断, 与 vs_ocean_grid 同式)
//   G = buoyX    浮力方向(波面法线) x 分量
//   B = buoyZ    浮力方向 z 分量 (y=√(1-x²-z²) 可重建, 波面朝上)
//   A = flowMag  水流速度 m/s (A<0 = 非水面无效; 流向单位向量=全局
//                flowXZ/|flowXZ|, CB r24 — 当前水流为全局均匀场)
// 消费方: 粒子物理 CS (浮叶贴波面起伏/随流漂移, decl_env_water.hlsl);
//   采样域与渲染链严格同源 (flowOff 平流 + fftWavesG + interactionRipple
//   + 岸距场) = 粒子读到的高度即屏幕所见波面。
// 全屏 quad 画到 512² RT (i.uv = RT UV = 图片 UV)。
// ============================================================================
#include "hlsl/ocean/ocean_shared.inc.hlsl"

struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

float4 main(PS_IN i) : SV_Target {
    float2 iuv = i.uv;                       // RT = 图片 UV 域
    float m = maskTex.Sample(sampMask, iuv).r;
    if (m < 0.5) return float4(0.0, 0.0, 0.0, -1.0);   // 非水面: 无效

    // ── 全屏入口同链: 射线 → 水面平面交点 → 平流采样域 ──
    float3 rd = skImageUVToRay(iuv, oceanHorizon, fovV, aspect);
    rd.y = min(rd.y, -0.0015);
    rd = normalize(rd);
    float t = min(camH / (-rd.y), 1600.0);
    float2 xz = rd.xz * t;
    float2 xzS = xz - flowOff;               // #2209 平流 (与渲染同源)

    // ── FFT 位移+法线 (物理直出; 网格几何位移同源, 无视觉增益) ──
    float wy = 0.0;
    float2 nGrad = 0.0;
    if (r18.x > 0.5) {
        [unroll] for (int c = 0; c < 2; c++) {
            float4 sc = (c == 0) ? r16 : r17;
            if (sc.x == 0.0 && sc.y == 0.0) continue;
            float tileLen = 1.0 / max(min(sc.x, sc.y), 1e-6);
            float fade = saturate(1.0 - t / (tileLen * 55.0));
            if (fade <= 0.0) continue;
            // 两级联均平流域 (粒子物理=精确场: 不模糊、mip0 定值)
            float2 uv = xzS * sc.xy;
            float4 d = fftDispTex.SampleLevel(sampW, float3(uv, (float)c), 0.0);
            float4 n4 = fftNormTex.SampleLevel(sampW, float3(uv, (float)c), 0.0);
            wy += d.y * sc.z * fade;
            nGrad += n4.xy * sc.w * fade;
        }
    } else {
        WaveSum ws = gerstnerWaves(xzS, t);  // Gerstner 回退
        wy = ws.h;
        nGrad = ws.grad;
    }

    // ── 交互波 (图像空间, CPU 端已随水流平流; 增益×2.0=细节级联量级
    //    0.13m 字面对齐, 见 dx11_ripples 数值链注释) ──
    float3 rip = interactionRipple(iuv);
    float ripH = rip.z * rippleStr * 2.0;

    // ── 岸坡浅水衰减/截断 (与 vs_ocean_grid 同式) ──
    float shoreM = shoreDistTex.Sample(sampMask, iuv).r;
    float depth = max(shoreM, 0.0) * shoreSlope;
    float cap = waveHeight - shoreSlope * max(shoreM, 0.0);
    float d0 = max(waveHeight / 1.56, 1e-4);
    float k = depth / (depth + d0);
    float wyS = wy * k + ripH * k;
    // 坡线没入水下 (cap≤0, 离岸 > H/slope) 无约束 — 旧 max(cap, 0) 把正
    // 位移削平为 0 = 波面信息图出现 0 平台 (#10434, 浮叶贴面同源修正)
    if (cap > 0.0) wyS = min(wyS, cap);
    wy = wyS;

    // ── 浮力方向 = 波面法线 (FFT 梯度 + 交互波梯度; 与 BSDF 法线链同源) ──
    float3 n = normalize(float3(-(nGrad.x + rip.x * 0.55), 1.0,
                                 -(nGrad.y + rip.y * 0.55)));
    return float4(wy, n.x, n.z, length(flowXZ));
}
