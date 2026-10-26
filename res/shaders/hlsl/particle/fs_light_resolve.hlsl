// ============================================================================
// 流光·光影点光 resolve (事务#2416 两遍法deferred lighting):
// Pass 2c-1: 点光/阴影粒子(能量输出) additive累积到能量RT
//            (rgb=光色·e_i, a=覆盖e_i; e_i=tc.a·k·sN·|b| 分摊能量)
// 本shader(Pass 2c-2): 能量RT → 主RT光照合成(全屏大三角, boxVS复用)。
//   架构 = 标准点光: 空间分布(能量场归一s) × 强度(面板亮度uB线性直入)。
//   正亮度(照亮): final=lerp(scene, col, cov), cov=s×b — 1.0档满强度=
//     全白端点(col→白); 中间档按比例; 0无效果。
//   负亮度(变暗): final=scene·(1-cov), cov=s×|b| — -1.0端点全黑。
// 输出预乘色, bsOverPremult合成主RT: out=src.rgb+dst·(1-src.a)。
// 全屏VS复用kFxaaVS(GL直通语义vUV) → PS采样坐标同源翻转修正。
// ============================================================================
Texture2D uTex : register(t0);
SamplerState s1 : register(s1);   // point+clamp (RT同尺寸1:1无损)
cbuffer LightResolveParams : register(b1) {
    float uMode;      // 0=正照亮 1=负变暗(C++按vfxD<0填 — 本shader统一读uB)
    float uB;         // 面板亮度vfxD(-1~1) — CPU每帧已传(lcb[1]既有槽位)
    float2 _p0;
    float4 uSceneRect;   // (保留布局, 本版未用)
};
float4 PSMain(float4 pos : SV_Position, float2 vUV : TEXCOORD0) : SV_Target0 {
    vUV = float2(vUV.x, 1.0 - vUV.y);
    float4 e = uTex.SampleLevel(s1, vUV, 0.0);
    if(e.a < 0.004) discard;   // 背景区早退(能量RT清0)
    float b = clamp(uB, -1.0, 1.0);
    float s = saturate(e.a * 1.55);   // 能量场→空间分布归一(单粒子满b≈1)
    if(b >= 0.0){
        // 强度线性映射×0.5(风主钦定: 1.0档=此效果, 非纯白) —
        // 光色=能量归一(逐粒子lc·e累加/覆盖累加=稳定光色)
        float cov = s * b * 0.5;
        if(cov < 0.004) discard;
        float3 lcN = e.rgb / max(e.a, 1e-4);
        return float4(lcN * cov, cov);
    }
    // 变暗: 黑色遮罩(premult over → scene·(1-cov)), 映射同侧对称×0.5
    float covN = s * (-b) * 0.5;
    if(covN < 0.004) discard;
    return float4(0.0, 0.0, 0.0, covN);
}
