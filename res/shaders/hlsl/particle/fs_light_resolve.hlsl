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
Texture2D uScene : register(t1);   // 场景快照RT(resolve前CopyResource)
SamplerState s1 : register(s1);    // point+clamp (RT同尺寸1:1无损)
cbuffer LightResolveParams : register(b1) {
    float uMode;      // 0=正照亮 1=负变暗(C++按vfxD<0填, 与公式分支同源)
    float uB;         // 面板亮度vfxD(-1~1) — 线性映射直入
    float _pass;      // 弃用(旧双pass拆分遗留, cb布局保持)
    float uHdrOut;    // #2564: 1=场景快照线性光 — wrap 法处理(公式零改动)
    float3 uWeatherLight;  // 天空/天气光照色(场景已乘) — 按cov除回抵消
    float _p1;
};
float4 PSMain(float4 pos : SV_Position, float2 vUV : TEXCOORD0) : SV_Target0 {
    vUV = float2(vUV.x, 1.0 - vUV.y);
    float4 e = uLight.SampleLevel(s1, vUV, 0.0);
    if(e.a < 0.004) discard;   // 背景区早退(能量RT清0) — 场景原样保留
    float4 sc = uScene.SampleLevel(s1, vUV, 0.0);  // 当帧场景快照(rgb+alpha)
    // (#2564) HDR wrap: 本shader公式域=显示空间(ps_light的gamma往返逆) —
    // 线性快照先解码显示域, 处理后编码回线性; LDR 域逐字节同旧
    const bool hdrWrap = (uHdrOut > 0.5);
    // 空间分布s=能量归一: e.a=w·k·sN(中心w=1, sN=1.28固定位置分摊), ×(1/1.28)
    // 使中心s=k — 径向s∝w单调无饱和平台; 强度=亮度uB线性直入
    float b = clamp(uB, -1.0, 1.0);
    float s = saturate(e.a * 0.78);
    // absolute直写必须保持场景alpha(DComp PREMULTIPLIED桌面合成语义:
    // alpha=0透桌面 — 旧blend alpha因子(ZERO,ONE)不回写dst的同义等价)
    if(b >= 0.0){
        // 强度映射×3: b=0.5中心→增益≈1.5x满量
        float cov = s * b * 3.0;
        if(cov < 0.004) discard;
        float3 lcN = e.rgb / max(e.a, 1e-4);   // 光色(能量归一)
        // #3113: gamma显式exp2(log2·k)形态(与pow DXBC逐指令等价, 语义自明)
        if (hdrWrap) sc.rgb = exp2(log2(max(sc.rgb, 0.0)) * (1.0 / 2.2));
        // 天空暗化除回: wl下限0.06防0除; 恢复指数=cov/2.2 — ps_light压暗走
        // gamma往返 g=disp·wl^(1/2.2), 精确逆=wl^(-1/2.2), 且撤销比例随光强
        // cov渐变: cov=1(中心)完全恢复原图×光色, cov→0(圈边缘)comp→1平滑
        // 衔接压暗场景(#2422: 旧pow(1/wl,cov)指数过2.2x=夜晚中心过冲3.8x;
        // 恒定1/2.2指数则cov→0处不收敛=圈边缘亮度台阶分界线。cov/2.2双修)
        float3 wlC = max(uWeatherLight, 0.06);
        float3 comp = exp2(log2(1.0 / wlC) * (saturate(cov) / 2.2).xxx);   // #3113 gamma显式exp2(log2·k)
        // 点光照亮=原图×(1+光色·cov): 乘性染色黑像素保持黑
        float3 lit = sc.rgb * comp * (1.0 + lcN * cov);
        // 高亮度端向光色推进(暗背景显色主力; b=1中心几乎全白/自定义色);
        // ×sc.a: 预乘约束 — 透明区(rgb=0)不加光, 光照渐隐于窗口透明边缘
        float od = saturate((b - 0.33) * 1.5);
        lit += lcN * s * od * sc.a;
        if (hdrWrap) lit = exp2(log2(saturate(lit)) * 2.2);   // #3113 gamma显式exp2(log2·k)
        return float4(lit, sc.a);
    }
    // 变暗: scene×(1-covN)乘法遮暗(b=-1中心全黑对称端点)
    float covN = s * (-b) * 3.0;
    if(covN < 0.004) discard;
    if (hdrWrap) sc.rgb = exp2(log2(max(sc.rgb, 0.0)) * (1.0 / 2.2));   // #3113 gamma显式exp2(log2·k)
    float3 dark = sc.rgb * (1.0 - min(covN, 1.0));
    if (hdrWrap) dark = exp2(log2(saturate(dark)) * 2.2);   // #3113 gamma显式exp2(log2·k)
    return float4(dark, sc.a);
}
