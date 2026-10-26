// ============================================================================
// 流光·点光 resolve (事务#2416 两遍法deferred lighting):
// Pass 2c-1: 点光/阴影粒子(能量输出) additive累积到能量RT
//            (rgb=光色·e_i, a=覆盖e_i; e_i=tc.a·k·sN·|b| 分摊能量)
// 本shader(Pass 2c-2): 能量RT → 主RT光照合成(全屏大三角, boxVS复用)。
//   标准点光 = 覆盖整个半径区域: 能量场给空间分布(全billboard有效),
//   亮度uB线性直驱强度 — 1.0=满(最亮, 端点), 0无效果, -1对称变暗全黑。
//   正亮度: final=lerp(scene, 光色, cov); 负亮度: scene·(1-cov)。
// 输出预乘色, bsOverPremult合成主RT: out=src.rgb+dst·(1-src.a)。
// 全屏VS复用kFxaaVS(GL直通语义vUV) → PS采样坐标同源翻转修正。
// ============================================================================
Texture2D uTex : register(t0);
SamplerState s1 : register(s1);   // point+clamp (RT同尺寸1:1无损)
cbuffer LightResolveParams : register(b1) {
    float uMode;      // 0=正照亮 1=负变暗(C++按vfxD<0填)
    float uB;         // 面板亮度vfxD(-1~1) — lcb[1]每帧已传, 线性映射直入
    float2 _p0;
    float4 uSceneRect;   // (保留布局, 本版未用)
};
float4 PSMain(float4 pos : SV_Position, float2 vUV : TEXCOORD0) : SV_Target0 {
    vUV = float2(vUV.x, 1.0 - vUV.y);
    float4 e = uTex.SampleLevel(s1, vUV, 0.0);
    if(e.a < 0.004) discard;   // 背景区早退(能量RT清0)
    // 空间分布s=能量归一(满亮度单粒子s≈1); 强度=亮度uB线性直入
    float b = clamp(uB, -1.0, 1.0);
    float s = saturate(e.a * 1.55);
    if(b >= 0.0){
        float cov = s * b;                 // 线性映射满量程(0无效果/1.0满)
        if(cov < 0.004) discard;
        float3 lcN = e.rgb / max(e.a, 1e-4);   // 光色(能量归一, 淡黄默认)
        return float4(lcN * cov, cov);
    }
    // 变暗: 黑色遮罩(premult over → scene·(1-cov)), -1.0端点满强度
    float covN = s * (-b);
    if(covN < 0.004) discard;
    return float4(0.0, 0.0, 0.0, covN);
}
