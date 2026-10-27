// ============================================================================
// 流光·点光 resolve (#2416/#2420 两遍法deferred lighting):
// Pass 2c-1(render内): 点光粒子能量additive累积到能量RT(全屏) —
//            (rgb=光色·e, a=e; e=w·k·sN 分摊能量, 光通量守恒)
// 本shader(Pass 2c-2, 主循环overlay合成后): 能量RT → 场景RT乘法光照
//   合成(全屏大三角)。blend直接以dst=当帧场景做乘法(DEST_COLOR系),
//   无scene快照依赖/无ImageArea域裁剪/无16ms滞后:
//   正亮度 bsLightMul:  out=dst+src·dst=scene×(1+增益因子) —
//     src=comp×(1+光色·cov)-1, 乘法照亮(3D点光diffuse=albedo×light,
//     原色提亮黑像素保持黑), comp=pow(1/wl,cov)按cov抵消天空/天气暗化
//   负亮度 bsLightSub(REV_SUBTRACT): out=dst-src·dst=scene×(1-cov)遮暗
// 强度映射×3: 亮度b线性, 1.0→中心增益≈3x强光(-1对称全黑端点)
// alpha=(ZERO,ONE)不回写(场景RT alpha语义保持)
// 全屏VS复用kFxaaVS(GL直通语义vUV) → PS采样坐标同源翻转修正。
// ============================================================================
Texture2D uTex : register(t0);       // 能量RT(全屏, 光照空间分布+光色)
SamplerState s1 : register(s1);   // point+clamp (RT同尺寸1:1无损)
cbuffer LightResolveParams : register(b1) {
    float uMode;      // 0=正照亮 1=负变暗(C++按vfxD<0填, 与blend选择同源)
    float uB;         // 面板亮度vfxD(-1~1) — 线性映射直入
    float2 _p0;
    float3 uWeatherLight;  // 天空/天气光照色(场景已乘) — 光照区按cov除回抵消
    float _p1;
};
float4 PSMain(float4 pos : SV_Position, float2 vUV : TEXCOORD0) : SV_Target0 {
    vUV = float2(vUV.x, 1.0 - vUV.y);
    float4 e = uTex.SampleLevel(s1, vUV, 0.0);
    if(e.a < 0.004) discard;   // 背景区早退(能量RT清0)
    // 空间分布s=能量归一: e.a=w·k·sN(中心w=1, sN=1.28固定位置分摊), ×(1/1.28)
    // 使中心s=k — 径向s∝w单调无饱和平台; 强度=亮度uB线性直入
    float b = clamp(uB, -1.0, 1.0);
    float s = saturate(e.a * 0.78);
    if(b >= 0.0){
        // 强度映射×3: b满端点=强光(1.0→中心增益≈3x), 不放大则≤1+k不明显
        float cov = s * b * 3.0;
        if(cov < 0.004) discard;
        float3 lcN = e.rgb / max(e.a, 1e-4);   // 光色(能量归一, 淡黄默认)
        // 天空光照抵消: 场景已含weatherLight暗化, 按cov幂除回 —
        // 中心(cov→1)完全恢复原色(不被天空变暗), 边缘无补偿平滑衔接;
        // 下限0.35防深夜全补偿过曝
        float3 wlC = max(uWeatherLight, 0.35);
        float3 comp = pow(1.0 / wlC, cov.xxx);
        // blend(bsLightMul: out=dst+dst×src) → src=总增益因子-1:
        // out=scene×comp×(1+光色·cov) 乘法照亮
        float3 g = comp * (1.0 + lcN * cov) - 1.0;
        return float4(max(g, 0.0), 0.0);
    }
    // 变暗 bsLightSub(REV_SUBTRACT: out=dst-src·dst): src=covN
    // → out=scene×(1-covN) 乘法遮暗(-1.0端点全黑)
    float covN = s * (-b) * 3.0;
    if(covN < 0.004) discard;
    return float4(covN.xxx, 0.0);
}
