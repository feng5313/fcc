// ============================================================================
// 流光·点光 resolve (#2416/#2420 ping-pong absolute 单pass):
// Pass 2c-1(render内): 点光粒子能量additive累积到能量RT(全屏) —
//            (rgb=光色·e, a=e; e=w·k·sN 分摊能量, 光通量守恒)
// 本shader(Pass 2c-2, 主循环overlay合成后): C++先CopyResource场景→
//   快照RT(t1), PS读快照+能量RT(t0), bsNone无blend直写场景RT(absolute):
//   out = scene × pow(1/wl, cov/2.2) × (1+光色·cov) + 光色·s·od
// (#2422) 恢复指数cov/2.2: ps_light压暗=gamma往返 disp·wl^(1/2.2), 精确逆
//   =wl^(-cov/2.2)随光强渐变 — cov=1中心完全恢复原图(旧指数cov过冲
//   wl^(1-1/2.2)≈3.8x夜=夜晚远亮于白天; 恒定1/2.2则cov→0圈边缘不收敛
//   =亮度台阶分界线; cov/2.2双修: 中心精确+边缘平滑衔接压暗场景)。
// 夜晚场景被天空暗化至原图~10%(partLight≈0.087/0.104/0.157) — 旧乘法
//   blend out=dst+src·dst 的src写unorm RT被clamp≤1, 单次上限×2照不亮;
//   且comp顶饱和min(g,1)=(1,1,1)三通道裁平, 光色因子被淹没=夜色失效
//   根因。采样场景原值除回wl(恢复指数clamp1防过冲)=完全恢复原图×光色,
//   与白天(wl≈1退化同旧式)统一点光语义; 边缘cov→0数学恒等回scene原样。
// 3D点光diffuse语义: 原色向光色提亮, 黑像素保持黑(乘性因子);
//   高亮度端(b>0.33)加法向光色推进(b=1中心几乎全白/自定义色, 端点裁定)。
// 负亮度: out=scene×(1-covN)乘法遮暗(b=-1中心全黑对称端点)。
// 全屏VS复用kFxaaVS(GL直通语义vUV) → PS采样坐标同源翻转修正。
// ============================================================================
Texture2D uLight : register(t0);   // 能量RT(全屏, 光照空间分布+光色)
Texture2D uLamp : register(t2);    // RGB=逐灯正光能量 A=阴影能量
Texture2D uScene : register(t1);   // 场景快照RT(resolve前CopyResource)
SamplerState s1 : register(s1);    // point+clamp (RT同尺寸1:1无损)
cbuffer LightResolveParams : register(b1) {
    float uMode;      // 0=正照亮 1=负变暗(C++按vfxD<0填, 与公式分支同源)
    float uB;         // 面板亮度vfxD(-1~1) — 线性映射直入
    float uHasLamp;   // 本帧包含萤火虫点光遍
    float uHdrOut;    // #2564: 1=场景快照线性光 — wrap 法处理(公式零改动)
    float3 uWeatherLight;  // 天空/天气光照色(场景已乘) — 按cov除回抵消
    float _p1;
};
float4 PSMain(float4 pos : SV_Position, float2 vUV : TEXCOORD0) : SV_Target0 {
    vUV = float2(vUV.x, 1.0 - vUV.y);
    float4 e = uLight.SampleLevel(s1, vUV, 0.0);
    float4 lamp = 0.0;
    [branch] if(uHasLamp > 0.5) lamp = uLamp.SampleLevel(s1, vUV, 0.0);
    float b = clamp(uB, -1.0, 1.0);
    float s = e.a >= 0.004 ? saturate(e.a * 0.78) : 0.0;
    float cov = s * abs(b) * 3.0;
    if(cov < 0.004) { cov = 0.0; s = 0.0; }
    // 萤火虫的场景照明和黑影按原强度的30%合成，不影响腹灯与辉光。
    float4 lampEnergy = lamp * (0.78 * 0.30);
    float lampPeak = max(lampEnergy.r, max(lampEnergy.g, lampEnergy.b));
    if(cov == 0.0 && max(lampPeak,lampEnergy.a) == 0.0) discard;

    float4 sc = uScene.SampleLevel(s1, vUV, 0.0);
    bool hdrWrap = uHdrOut > 0.5;
    if(hdrWrap) sc.rgb = exp2(log2(max(sc.rgb,0.0)) * (1.0/2.2));

    // 统一在显示域补偿天气暗化、点光染色和高亮加光，场景alpha保持不变。
    float3 lc = e.rgb / max(e.a, 1e-4);
    float positive = b >= 0.0 ? cov : 0.0;
    float3 tint = lc * positive + lampEnergy.rgb * 3.0;
    float restore = saturate(positive + lampPeak * 3.0);
    float3 comp = exp2(log2(1.0 / max(uWeatherLight,0.06)) * (restore / 2.2));
    float3 lit = sc.rgb * comp * (1.0 + tint);
    lit += (lc * s * saturate((b-0.33)*1.5) + lampEnergy.rgb) * sc.a;
    float shadow = (b < 0.0 ? cov : 0.0) + lampEnergy.a * 3.0;
    lit *= 1.0 - saturate(shadow);
    if(hdrWrap) lit = exp2(log2(saturate(lit)) * 2.2);
    return float4(lit,sc.a);
}
