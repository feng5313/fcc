// ============================================================================
// 流光·点光 resolve (事务#2416 两遍法deferred lighting):
// Pass 2c-1: 点光/阴影粒子(能量输出) additive累积到能量RT
//            (rgb=光色·e_i, a=覆盖e_i; e_i=tc.a·k·sN·|b| 分摊能量)
// 本shader(Pass 2c-2): 能量RT → 主RT光照合成(全屏大三角, boxVS复用)。
//   正亮度(照亮): final=lerp(scene, col, cov) — 光色调制场景, 山树纹理
//     保留(cov半程=细节可见); 高能量区向白推进(光源本体过曝, 端点
//     亮度1.0全白)。over域多粒子微能量无法达成白端点(light/e恒=lc),
//     E_total域光照函数可做 — 这是两遍法的存在意义。
//   负亮度(变暗): final=scene·(1-cov) — 阴影笼罩, 端点-1.0全黑。
// 输出预乘色, bsOverPremult合成主RT: out=src.rgb+dst·(1-src.a)。
// 全屏VS复用kFxaaVS(GL直通语义vUV) → PS采样坐标同源翻转修正。
// ============================================================================
Texture2D uTex : register(t0);
SamplerState s1 : register(s1);   // point+clamp (RT同尺寸1:1无损)
cbuffer LightResolveParams : register(b1) {
    float uMode;      // 0=正照亮 1=负变暗
    float3 _p0;
};
float4 PSMain(float4 pos : SV_Position, float2 vUV : TEXCOORD0) : SV_Target0 {
    vUV = float2(vUV.x, 1.0 - vUV.y);
    float4 e = uTex.SampleLevel(s1, vUV, 0.0);
    if(e.a < 0.004) discard;   // 背景区早退(能量RT清0)
    float cov = saturate(e.a * 1.15);   // 覆盖度(能量→光照强度)
    if(uMode < 0.5){
        // 照亮: 光色=能量归一(逐粒子lc·e累加/覆盖累加=稳定光色)
        float3 lcN = e.rgb / max(e.a, 1e-4);
        // 能量饱和区向白推进(光源本体过曝, 端点亮度1.0全白) —
        // e.a>0.85启动: 与cov半程分离(b=0.5时光晕纯光色不泛白)
        float wb = saturate((e.a - 0.85) * 6.0);
        float3 col = lerp(lcN, float3(1.0, 1.0, 1.0), wb);
        return float4(col * cov, cov);
    }
    // 变暗: 黑色遮罩(premult over → scene·(1-cov))
    return float4(0.0, 0.0, 0.0, cov);
}
