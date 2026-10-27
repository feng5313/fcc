// ============================================================================
// 流光·光影点光粒子PS (#2416 完全独立实现 — 风主令)
// = 简单的Pixel Shader 2D像素亮度/颜色变化: 解析径向衰减(零纹理采样,
// 零洋葱纹, 极高性能 — length+smoothstep数条指令)。
// quad=光照半径区域: d=length(uv-0.5)*2 ∈[0,1], w=(1-smoothstep)^2
// 中心1→边缘0平滑过渡; 多粒子/多光源在能量RT线性叠加(E=Σw)天然平滑。
// 输出能量(rgb=光色·e, a=e) → resolve(fs_light_resolve)合成光照。
// cbuffer仅声明uTypeVfx头段(b2槽offset对齐, 读[4].w=亮度)。
// ============================================================================
cbuffer ParticleBBFS : register(b2) {
    float4 uTypeVfx[64];       // [4].w=流光亮度vfxD(-1~1)
};

// VS输出签名完整声明(与fs_particle.hlsl PsoIn逐字段一致 — 子集签名在
// 部分驱动JIT下varying链接未定义, 完整签名零歧义; 多余成员编译器自裁)
struct PsoIn {
    float4 pos : SV_POSITION;
    float2 vUV : TEXCOORD0;
    float4 vColor : TEXCOORD1;               // rgb=自定义色(hue路径); a=k因子
    nointerpolation int vTexIdx : TEXCOORD2;
    float vLifeRatio : TEXCOORD3;
    float vGlow : TEXCOORD4;                 // VS复用传能量标度sN
    float vFlipScale : TEXCOORD5;
    float vBlink : TEXCOORD6;
    float vSeed : TEXCOORD7;
    float vSplash : TEXCOORD8;
    nointerpolation uint vType : TEXCOORD9;
    nointerpolation int vAtlasColor : TEXCOORD10;  // 0=自定义色; 1=默认淡黄
    nointerpolation float vBillRs : TEXCOORD11;
    float vUnder : TEXCOORD12;
    nointerpolation float vDust : TEXCOORD13;
};

float4 PSMain(PsoIn i) : SV_Target0 {
    float bL = clamp(uTypeVfx[4].w, -1.0, 1.0);
    float lifeAlpha = smoothstep(0.0, 0.1, i.vLifeRatio);
    // 径向衰减: quad归一距离d[0光源点,1=半径边界(整个billboard=照明区)]
    // pow(1-d,1.3)近线性缓衰减 — 中心最强边缘归零, 全区域有效照亮
    // saturate: quad四角d∈(1,1.414], 负底数pow非整数幂=NaN(比较/blend
    // 全false→NaN能量直写RT=亮斑脏块), 必须钳0
    float2 pc = i.vUV - 0.5;
    float d = length(pc) * 2.0;
    float w = pow(saturate(1.0 - d), 1.3);
    // 能量=径向形状×k×分摊标度(纯空间分布; 亮度强度全权归resolve端
    // uB直入 — 风主裁定: 亮度线性映射, 1.0=满)
    float eL = w * i.vColor.a * lifeAlpha * i.vGlow;
    if (eL < 0.004) discard;
    if (bL >= 0.0) {
        // 光色: 默认=淡黄; 自定义色=vColor.rgb(VS hue路径已算)
        float3 lc = (i.vAtlasColor == 0) ? i.vColor.rgb
                                         : float3(1.0, 0.95, 0.80);
        float lcM = max(max(lc.r, lc.g), lc.b);
        if (lcM > 0.001) lc /= lcM;   // 亮度归一(能量全权由eL承载)
        return float4(lc * eL, eL);
    }
    return float4(0.0, 0.0, 0.0, eL);  // 阴影能量(rgb=0)
}
