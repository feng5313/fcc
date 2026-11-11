// ============================================================================
// fs_smoke_march.hlsl — #2669 烟雾3D体积云 S3: 全屏体积raymarch(真3D网格采样)
//
// 参照天空云层ps_clouds技术栈, 屏幕空间近景版 — 视线沿世界Z轴步进穿3D
// 密度网格(结合BioGrid式3D网格), 立体感三重来源:
//   ① 3D密度场z向结构(粒子posZ分布+椭球) ② 噪声雕刻域随z变化(3D噪声)
//   ③ 太阳向光od=6向锥采样(ps_clouds lightOpticalDepth同构, 真三维)
// 密度链(ps_clouds cloudShape语义): 网格密度→coverage门(浓度=实心度)
// →3D噪声雕刻(天空云128³共享资产, 域=世界px/尺度)→高度pow(下密上絮)
// 光照(ps_clouds直译): 太阳Beer·Powder(beersT=2e^-od(1-e^-2od): 薄缘亮环/
// 厚体自暗)×HG相位 + 环境; 直射主导(≈2:1); 能量守恒 acc+=T·L·(1-dT)
// 步数=uMarchP.y(#12635-4 特效级别分级6/8/10)。
// ============================================================================
Texture3D<float4> fieldT : register(t47);  // 烟雾3D密度场(kTSmokeField; 演化后ping)
Texture3D<float4> noiseT : register(t48);   // 天空云噪声3D 128³+mip(kTSmokeNoise桥接共享)
SamplerState sampF : register(s0);          // linear+clamp
SamplerState sampN : register(s1);          // linear+wrap

cbuffer SmokeCloudCB : register(b1) {
    float4 uGrid;    // xyz=体素数, w=unused
    float4 uDomain;  // xyz=域半尺寸px, w=dt
    float4 uInject;  // x=kIn, y=发射器数, z=vfxA密度滑条, w=vfxB
    float4 uEvolve;  // x=风X, y=风Y, z=升腾, w=交互画笔
    float4 uMouse;   // xy=鼠标世界px, z=交互半径, w=动画钟s
    float4 uSun;     // xyz=太阳方向(Y上), w=太阳强度
    float4 uSunCol;  // rgb=太阳色, w=dayF
    float4 uAmb;     // rgb=环境光, w=闪电加成
    float4 uMarch;   // x=噪声就绪, y=march步数(分级), z=云组szHi(vfxD), w=volRT高
};

struct PS_IN {
    float4 pos : SV_POSITION;
    float2 uv : TEXCOORD0;
};

// HG相位(ps_clouds同式)
float phaseHG(float c, float g) {
    float g2 = g * g;
    return (1.0 - g2) / (4.0 * 3.14159265 * pow(1.0 + g2 - 2.0 * g * c, 1.5));
}

// 网格密度采样(世界px→uvw); 域外=0
float4 fieldAt(float3 wp) {
    float3 uvw = (wp + uDomain.xyz) / (uDomain.xyz * 2.0);
    if (any(uvw < 0.0) || any(uvw > 1.0)) return 0;
    return fieldT.SampleLevel(sampF, uvw, 0);
}

// 太阳向光od(ps_clouds lightOpticalDepth同构: 6向锥形采样网格3D密度)
float sunOD(float3 wp, float3 L, float ls) {
    static const float3 kRV[6] = {
        float3(0.0, 0.0, 0.0),
        float3(-0.506, -0.036, -0.862), float3(-0.325, -0.946, 0.014),
        float3(0.090, -0.274, 0.958),   float3(0.281, 0.424, -0.861),
        float3(-0.169, 0.147, 0.975) };
    float od = 0.0;
    [loop] for (int j = 1; j < 6; j++) {
        float3 sp = wp + (L + kRV[j] * 0.35) * ls * (float)j;
        od += fieldAt(sp).w;
    }
    return od * ls * 0.010;
}

float4 PSMain(PS_IN i) : SV_Target {   // 粒子管线入口=PSMain
    // 视线march: uv→世界(x,y), z∈[-wz,+wz] K步(正交域, 粒子世界2.5D)
    // 世界→RT uv映射(vs_particle_mesh同源): uv.x=0.5+pos.x/W, uv.y=0.5-pos.y/H
    // (RT v=0=顶行=世界+Y上) → 逆映射 y须翻转, 否则上下镜像
    float2 wxy = float2(i.uv.x - 0.5, 0.5 - i.uv.y) * (uDomain.xy * 2.0);
    float wz = uDomain.z;
    const int K = clamp((int)uMarch.y, 4, 16);
    float t = uMouse.w;   // 动画钟
    float dz = (wz * 2.0) / (float)K;
    float3 sunDir = normalize(uSun.xyz + float3(1e-5, 1e-5, 0.0));
    float cosT = sunDir.z;   // dot(view(0,0,1), sun)
    float ph = phaseHG(cosT, 0.55) * 4.0 + 0.35;
    float ls = 26.0;   // 向光采样步长px(锥形6步≈160px光程=域深量级)
    float T = 1.0;
    float3 acc = 0;
    [loop] for (int k = 0; k < K; k++) {
        float zk = -wz + ((k + 0.5) / (float)K) * wz * 2.0;
        float3 wp = float3(wxy, zk);
        float4 f = fieldAt(wp);
        float dens0 = min(f.w, 1.35);   // 密度钳(合并叠加封顶)
        if (dens0 < 0.02) continue;
        float3 albedo = f.rgb / max(f.w, 1e-4);
        float cov = saturate((dens0 - 0.10) / 0.60);   // coverage门
        // 3D噪声雕刻(域=世界px/220 团块尺度; z+时间流动; 升腾=域y下移)
        float n = 0.75;
        if (uMarch.x > 0.5) {
            float3 nq = wp / 220.0;
            nq.z += t * 0.005;
            nq.y -= t * uEvolve.z * 0.003;
            n = noiseT.SampleLevel(sampN, nq, 1.0).r;
        }
        // 高度pow(ps_clouds同式: 底致密顶絮; hf=竖向0..1)
        float hf = (zk + wz) / (wz * 2.0);
        float hp = pow(0.75, (1.0 - hf) * 0.8 + 0.5);
        float d = dens0 * cov * hp * saturate(n * 2.2 - 0.65);
        if (d < 0.008) continue;
        // 太阳od(真3D锥采样)→Beer·Powder
        float od = sunOD(wp, sunDir, ls);
        float beersT = 2.0 * exp(-od) * (1.0 - exp(-2.0 * od));
        // 入射: 太阳(直射主导2:1) + 环境 + 闪电 — UI合成域无tone mapping, L≤1.2
        float3 L = uSunCol.rgb * (uSun.w * beersT * ph * 2.0) +
                   uAmb.rgb * (0.30 + 0.25 * uSunCol.w) +
                   uAmb.www * 0.6;
        float st = d * 2.4;
        float dT = exp(-st * dz * 0.018);
        acc += T * albedo * L * (1.0 - dT);
        T *= dT;
        if (T < 0.02) break;
    }
    float alpha = 1.0 - T;
    if (alpha < 0.004) return 0;
    alpha = smoothstep(0.04, 0.60, alpha) * 0.96;   // 陡门(缓=防帧间震荡闪烁)
    alpha *= lerp(0.30, 1.0, clamp(uInject.z, 0.0, 1.5) / 1.5);
    acc = acc / (1.0 + 0.25 * acc);   // Reinhard软限(显示域收敛)
    return float4(acc, alpha);   // rgb=acc(T加权辐射; S3b直接over: acc+bg·T)
    // [diag#2669] 探针: 到达此行=管线通(红屏); 早退全透=密度链断
    // return float4(1.0, 0.0, 0.0, 1.0);
}
