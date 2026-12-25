
cbuffer CB : register(b0) {
    float2 delta;       // delta.x=X步长, delta.y=Y步长 (各向异性: p=1时 deltaY=8*deltaX → 波纹8:1)
    float damp;
    float heightDamp;   // 高度耗散 0<hd≤1 (0.999=稳态; 1=关闭)
    float2 absorb;      // (#2514#11780) 边缘吸收层 (带宽HFUV, 每步深度):
                        // CLAMP边界=Neumann反射→真实水面辐射边界, 低中高全去除;
                        // (0,0)=禁用回退原语义. 对齐32B (原advUV槽退役#10288)
};
// #2988 仿真域 mask — 独立 b1 (未绑定 = 全零 = useMask 0 整幅原语义,
// 与 b0 布局解耦: 旧宿主/热重载组合不会读到未初始化垃圾)
cbuffer CBMask : register(b1) {
    float useMask;      // 1=仿真域收缩到水面/地面 mask (非海洋)
    float maskAspect;   // 图片 dw/dh — HF各向异性逆映射 (imageToHf 同族)
    float maskMip;      // 岸吸收带模糊级 (mask texel 域, CPU按带宽换算)
    float _pad;         // 补齐 16B
};
Texture2D tex : register(t0);
Texture2D maskTex : register(t1);   // #2988 水面/地面 mask (二值实心 R8)
SamplerState samp : register(s0);
SamplerState sampMask : register(s1);
struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

// #2988 HF texel UV → 图片UV (imageToHf 逆链): 竖图 asp<1 → iu=hu/asp;
// 横图 asp>1 → iv=hv*asp。出图片域 = 无mask = 全吸收。
float2 hfToImageUV(float2 hu, float asp) {
    if (asp < 1.0) return float2(hu.x / max(asp, 1e-4), hu.y);
    return float2(hu.x, hu.y * asp);
}
float4 main(PS_IN i) : SV_Target {
    // 传播(纯): 9点stencil+中心; #2209 水流平流已移至消费端采样域偏移
    // (半拉格朗日逐步重采样 = 沿流向累积低通 → 环沿流向抹平"波纹残缺"
    // 根因; 静态场+连续偏移采样 = 刚体平移零扩散)
    float4 info = tex.Sample(samp, i.uv);
    float2 dx = float2(delta.x, 0);
    float2 dy = float2(0, delta.y);

    // 9-point isotropic stencil (Mehrstellenverfahren):
    //   cardinal(N,S,E,W) weight 4/20=0.20 each; diagonal(NE,NW,SE,SW) weight 1/20=0.05 each
    //   总和 4×0.20 + 4×0.05 = 1.0 → 正确归一化
    //   对角采样打破方形网格各向异性 → 点脉冲也呈圆形扩散 (非菱形/棋盘)
    // RG=常规波，BA=海洋粒子波；共享邻域采样，各自积分高度和速度。
    float2 cardinal = (
        tex.Sample(samp, i.uv - dx).rb +
        tex.Sample(samp, i.uv - dy).rb +
        tex.Sample(samp, i.uv + dx).rb +
        tex.Sample(samp, i.uv + dy).rb
    );
    float2 diagonal = (
        tex.Sample(samp, i.uv - dx - dy).rb +
        tex.Sample(samp, i.uv + dx - dy).rb +
        tex.Sample(samp, i.uv - dx + dy).rb +
        tex.Sample(samp, i.uv + dx + dy).rb
    );
    float2 average = (4.0 * cardinal + diagonal) / 20.0;

    info.ga += (average - info.rb) * 2.0;
    info.ga *= damp;
    info.rb += info.ga;
    // 高度耗散 — 抑制长时间运行驻波/直流堆积
    // damp 只衰减速度 g, 对"高度偏移"无效(静止高度 v=0 不受 damp 影响)。
    // 雨滴落下为负高斯凹陷(准直流), damp^∞ 无法消除 → 凹坑越积越多 → 满屏密集细小波纹。
    // 每步 h *= heightDamp, 高度以 (1-hd) 指数耗散, 与速度阻尼正交:
    //   动态波纹(交流, h≈0 附近振荡)几乎不受影响 — 波环仅末期衰 ~15%;
    //   准直流/驻波分量按 e^(-(1-hd)t) 消散, 稳态 mean|h|≈注入/耗散 平衡。
    // CPU 端 (dx11_ripples.cpp updateSim) 保证: damp=1(vfxD=0"永不衰减")时 hd 仍有下限。
    info.rb *= heightDamp;
    // #2514#11780 边缘吸收层 (风主令低中高全档去除): CLAMP边界=Neumann反射条件,
    // 真实水面是辐射边界。absorb=(带宽HFUV, 每步深度); 二次ramp防阻抗突变自身反射;
    // r/g双通道同步吸收(能量吸收). absorb.x=0 → kAbs=1 = 禁用回退原语义.
    float dEdge = min(min(i.uv.x, 1.0 - i.uv.x), min(i.uv.y, 1.0 - i.uv.y));
    float tAbs = saturate((absorb.x - dEdge) / max(absorb.x, 1e-6));
    float kAbs = 1.0 - absorb.y * tAbs * tAbs;
    info *= kAbs;
    // #2988: 仿真域 = 水面/地面 mask (风主令: 水波不得超出水面mask范围)。
    // 旧版高度场整幅传播 — 波越过岸线进入陆地/天空区 (渲染层虽有门控, 场内容
    // 仍在外侧存活并在图片边界反射回流 = 二次进入水面的幻影波), 故按 mask
    // 逐像素吸收: mask外恒零, 岸内按融合带渐隐 (宽带上逐步衰减 = 吸收而非反射)。
    // 海洋模式 useMask=0 (HF 供 ps_ocean 采样, WRAP环面语义不变)。
    if (useMask > 0.5) {
        float2 muv = hfToImageUV(i.uv, maskAspect);
        bool inImg = all(muv >= 0.0) && all(muv <= 1.0);
        float cov = inImg ? maskTex.SampleLevel(sampMask, muv, maskMip).r : 0.0;
        float covHard = inImg ? maskTex.SampleLevel(sampMask, muv, 0.0).r : 0.0;
        float kShore = smoothstep(0.0, 1.0, cov) * covHard;
        info *= kShore;
    }
    return info;
}
