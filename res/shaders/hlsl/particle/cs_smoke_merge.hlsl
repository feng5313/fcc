// ============================================================================
// cs_smoke_merge.hlsl — #2669 烟雾3D体积云 S2: 网格场演化(增量合并+平流+扩散+τ+交互)
//
// 每体素一线程: 场 = 旧场平流采样(风/升腾)·扩散·τ衰减 + S1增量×kIn稳态注入
// + 交互画笔stamp(正=驱散吹洞/负=生成增强, 云交互#2663同款语义)。
// 输出写Texture3D UAV(ping-pong), fs_smoke_march消费SRV。
// 稳态: 注入=kIn×增量/(1-衰減)≈驻留稳态密度 — 粒子驻留浓度恒定,
// 粒子离开τ衰减消散(τ语义同天空轨迹云)。
// (#2669实测) 旧场/增量全走UAV链: render阶段CS读SRV异常(PS读同SRV有值/
// CS读0, t49/t0均复现) — S1 u0写acc→S2 u0读acc/u2读旧场/u1写新场,
// 同context顺序dispatch的UAV读写全局内存一致(标准compute管线模式,
// 无需屏障); SRV采样改手动三线性(UAV无采样器)。
// ============================================================================
RWStructuredBuffer<uint4> smokeAcc : register(u0);   // S1增量(定点)
RWTexture3D<float4> srcT : register(u2);             // 旧场(当前ping; UAV读)
SamplerState sampF : register(s0);                 // linear+clamp(3D; 未用保留)

RWTexture3D<float4> dstT : register(u1);           // 新场(pong)

cbuffer SmokeCloudCB : register(b1) {
    float4 uGrid;    // xyz=体素数, w=unused
    float4 uDomain;  // xyz=域半尺寸px, w=dt
    float4 uInject;  // x=kIn注入系数, y=发射器数, z=vfxA密度, w=vfxB扩散
    float4 uEvolve;  // x=风Xpx/s, y=风Ypx/s, z=升腾px/s, w=交互画笔
    float4 uMouse;   // xy=鼠标世界px, z=交互半径px, w=动画钟s
    float4 uSun;     // xyz=太阳方向, w=强度
    float4 uSunCol;  // rgb=太阳色, w=dayF
    float4 uAmb;     // rgb=环境光, w=闪电
    float4 uMarch;   // x=噪声就绪, y=march步数, z=云组szHi(vfxD), w=volRT高
};

// 手动三线性采样(等价SampleLevel linear+clamp; UAV无采样器)
float4 sampleSrc(float3 uvw) {
    float3 g = saturate(uvw) * uGrid.xyz - 0.5;
    int3 N = int3(uGrid.xyz);
    int3 i0 = clamp(int3(floor(g)), int3(0, 0, 0), N - 1);
    int3 i1 = min(i0 + 1, N - 1);
    float3 f = saturate(g - float3(i0));
    float4 c;
    [unroll] for (int bz = 0; bz < 2; bz++) {
        [unroll] for (int by = 0; by < 2; by++) {
            float4 ca = lerp(srcT[int3(i0.x, i0.y + by, i0.z + bz)],
                             srcT[int3(i1.x, i0.y + by, i0.z + bz)], f.x);
            float4 cb = lerp(srcT[int3(i0.x, i1.y + by, i0.z + bz)],
                             srcT[int3(i1.x, i1.y + by, i0.z + bz)], f.x);
            if (bz == 0) c = lerp(ca, cb, f.y);
            else c = lerp(c, lerp(ca, cb, f.y), f.z);
        }
    }
    return c;
}

[numthreads(4, 4, 4)]
void CSMain(uint3 DTid : SV_DispatchThreadID) {
    float3 gridN = uGrid.xyz;
    if (any(DTid >= uint3(gridN))) return;
    float dt = max(uDomain.w, 0.001);
    float3 vox = (uDomain.xyz * 2.0) / gridN;   // 体素尺寸px
    float3 uvw = (float3(DTid) + 0.5) / gridN;
    // ── 平流回退采样(风+升腾; 世界位移→uvw位移, y取反: 世界Y上=RT v负) ──
    float3 flow = float3(uEvolve.x, uEvolve.y + uEvolve.z, 0.0) * dt;
    float3 disp = float3(flow.x, -flow.y, 0.0) / (uDomain.xyz * 2.0);
    float3 uvwB = uvw - disp;
    float4 s0 = sampleSrc(uvwB);
    // ── 扩散: 6邻域低通(3D; 帧率无关k) ──
    float3 texel = 1.0 / gridN;
    float4 nb =
        sampleSrc(uvwB + float3(texel.x, 0, 0)) +
        sampleSrc(uvwB - float3(texel.x, 0, 0)) +
        sampleSrc(uvwB + float3(0, texel.y, 0)) +
        sampleSrc(uvwB - float3(0, texel.y, 0)) +
        sampleSrc(uvwB + float3(0, 0, texel.z)) +
        sampleSrc(uvwB - float3(0, 0, texel.z));
    float4 sm = (s0 * 2.0 + nb / 3.0) / 4.0;
    float dk = 1.0 - exp(-dt * 4.0);
    float4 v = lerp(s0, sm, saturate(dk * 0.30));
    // ── τ衰减(残迹消散; rgb/a同因子=albedo守恒) ──
    v *= exp(-dt / 1.8);
    // ── S1增量合并(kIn稳态注入) ──
    uint idx = (DTid.z * uint(gridN.y) + DTid.y) * uint(gridN.x) + DTid.x;
    uint4 accU = smokeAcc[idx];
    float4 inc = float4(accU.x, accU.y, accU.z, accU.w) * (1.0 / 65535.0);
    v += inc * uInject.x * 8.0;   // ×8=kIn稳态增益标定(τ=1.8s驻留平衡)
    // ── 交互画笔(3D柱: xy距离, z全高; 正驱散负生成) ──
    if (abs(uEvolve.w) > 0.001) {
        float3 wp = (uvw - 0.5) * (uDomain.xyz * 2.0);   // 体素世界坐标
        float2 dpx = wp.xy - uMouse.xy;
        float dd = length(dpx) / max(uMouse.z, 1.0);
        if (dd < 1.0) {
            float g2 = exp(-dd * dd * 3.0);
            float dw = uEvolve.w * dt * 6.0;
            if (dw > 0.0)
                v *= max(1.0 - g2 * dw, 0.0);
            else
                v *= min(1.0 + g2 * (-dw) * 0.8, 4.0);
        }
    }
    if (v.w < 0.002) v = float4(0, 0, 0, 0);   // 残尾清零(收敛确定)
    dstT[DTid] = v;
}
