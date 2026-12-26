
// ============================================================================
// ocean_shared_vs.hlsl — 网格 VS 专用公共声明 (#2180)
//
// VS 不能用 ocean_shared.inc.hlsl (其 Core 含 ddx/ddy 导数指令 = PS-only)。
// cbuffer 布局与 dx11_ocean.cpp CBOcean 严格一致 (27×float4=432B)。
// 采样器: sampWWrap = CPU PSSetSamplers 风格槽位; VS 端 CPU VSSetSamplers(0)
// 绑 WRAP。纹理 t7 = FFT 位移图 (CPU VSSetShaderResources)。
// ============================================================================

cbuffer CB : register(b0) {
    float4 r0;   // xy=imageCenter(DX像素), zw=imageDisp(DX像素)
    float4 r1;   // xy=cosSin, z=horizonV, w=fovV(弧度)
    float4 r2;   // x=aspect, y=time(秒), z=camHeight(m), w=exposure
    float4 r3;   // xy=风Worldxz(单位向量), z=waveHeight(m), w=waveLength(m)
    float4 r4;   // x=choppy, y=waveDetail, z=waveSpeed, w=reflStr
    float4 r5;   // x=refrStr, y=clarity, z=foamAmt, w=sunGlitter
    float4 r6;   // xyz=shallowColor, w=deepMixBias
    float4 r7;   // xyz=deepColor, w=shoreFoamWidth(UV)
    float4 r8;   // xyz=sunDir, w=dayFactor
    float4 r9;   // xyz=moonDir, w=moonIntensity
    float4 r10;  // xyz=sunColor, w=turbidity
    float4 r11;  // xyz=moonColor, w=edgeFade
    float4 r12;  // xy=screenSize, z=rippleRes, w=rippleStr
    float4 r13;  // x=rippleOn, y=fogDensity, z=波数(层), w=云覆盖率
    float4 r14;  // x=闪电亮度, y=障碍mask有效, z=历史帧有效, w=粒子overlay翻转
    float4 r15;  // xy=粒子overlay绘制矩形origin, zw=矩形尺寸
    float4 r16;  // xy=FFT级联0 uvScale(1/tile), z=dispScale, w=normScale
    float4 r17;  // FFT级联1 同上
    float4 r18;  // x=fftOn, y=normalStr, z=skyOn, w=wireOn(#2180 PS线框pass标志, VS不用)
    float4 r19;  // x=云影强度, y=cloudBase, z=cloudThick, w=cloudEvolve
    float4 r20;  // xy=云风m/s世界xz, z=cloudDensity, w=保留
    float4 r21;  // x=oceanHorizon 水面线框bbox顶边
    float4 r22;  // #2180: xy=网格原点世界xz(虚拟眼正下方), z=gridOn, w=保留
    float4 r23;  // #2191 x=deformOn, y=deformDiv (VS不用, 布局占位);
                 // zw=#2218 水流平流累计偏移(CPU积分, vs_ocean_grid 消费)
    float4 r24;  // #2209 水流平流: xy=流速向量(m/s 世界xz); zw=交互波平流
    float4 r25;  // x=级联0水平位移增益(choppy), y=级联1(×0.35),
                 // z=ring0 网格 cell 米 (含画质倍率, VS 位移 mip 低通用),
                 // w=交互波世界盒边长 m
    float4 r26;  // #3028 x=太阳视直径(度), y=月亮视直径(度),
                 // zw=图片 UV 到交互波场 UV 的缩放 (VS不用)
};
#define imageCenter  r0.xy
#define imageDisp    r0.zw
#define cosSin       r1.xy
#define horizonV     r1.z
#define oceanHorizon r21.x   // #10150二轮: 水面线框bbox顶缘 (锚点=海洋自身
                             // 几何地平线 — 不受天气天际线限制, 天池/人工
                             // 水面 mask 可位于天际线上方)
#define fovV         r1.w
#define aspect       r2.x
#define camH         r2.z
#define choppy       r4.x   // #10150 波峰陡度 (网格侧水平位移增益消费)
#define waveHeight   r3.z
#define waveLength   r3.w   // #2201v5 水平软钳上限 (半波长防自交撕裂)
#define shoreSlope   r7.w   // #10150 岸边坡度 tan (vs岸坡截断用)
#define screenSize   r12.xy
#define camXZ        r22.xy

Texture2DArray fftDispTex : register(t7);  // FFT 位移图 xyz (VS 采样)
Texture2D<float> shoreDistTexVS : register(t1);  // #10150 有符号岸距离场 (米,
                                                // 水>0岸<0; CPU EDT 连续场 —
                                                // 替代二值mask采样根治岸带量化)
Texture2D rippleTexVS : register(t2);   // #2209 交互波高度场 (R16G16F, R=height;
                                        // HF 各向异性域 [0,1]², 与 PS t2 同资源)
SamplerState sampWWrap : register(s0);     // WRAP (CPU VSSetSamplers 绑)
SamplerState sampWLin : register(s1);     // WRAP+LINEAR (#10150 根修: 网格
                                            // 顶点≠texel 对齐, POINT 跨 texel
                                            // 跳变=横贯屏幕拉丝; LINEAR 平滑)
SamplerState sampMaskVS : register(s2);    // CLAMP (mask 采样, CPU 绑 sampClamp)

#define rippleOnVS   r13.x   // #2209 交互波有效
#define rippleStrVS  r12.w   // #2209 交互波强度 (高度→米标定)

// 图片UV → 交互波高度场UV (#2209: 与 ps_ocean interactionRipple 的 imageToHf
// 同式 — HF 值域恒落 [0,1]² 内, 竖图 u∈[0,asp] 横图 v∈[0,1/asp])
float2 imageToHfVS(float2 s) {
    if (aspect < 1.0) return float2(s.x * aspect, s.y);
    return float2(s.x, s.y / aspect);
}

// 图片UV → 屏幕UV (与 ps_ocean imageUVToScreenUV 同式)
float2 imageUVToScreenUV(float2 iuv) {
    float2 local = (iuv - 0.5) * imageDisp;
    float2 sp = imageCenter + float2(
        cosSin.x * local.x - cosSin.y * local.y,
        cosSin.y * local.x + cosSin.x * local.y);
    return sp / max(screenSize, float2(1, 1));
}

// 世界点 → 图片UV (#10178 根修: 真针孔透视)
// 原角度线性模型 (u=0.5+yaw/fovH) 把波浪 pitch 等值面压成水平线堆 —
// 近场波峰/波谷顶点 (不同 z 同 pitch) 投影到同一水平线, 三角形退化成
// 横条 = 线框大量长直横线 (GPU 取证 mode2 实锤, 位移场/顶点已证零错乱)。
// 真透视: 成像面 x=f·tan(yaw) → u=0.5+tan(yaw)/(2·tan(fovH/2)), v 同构。
// u∈[0,1] ⇔ yaw∈[-fovH/2,fovH/2] 视场不变; 本函数仅供网格 VS — 全屏版
// skImageUVToRay 保持角度模型 (260~320m 过渡带两模型轻微错位可接受)。
// #10150二轮: v 锚点= oceanHorizon (水面mask bbox顶缘, CPU端按场景定
// 海景/天池语义) — 替代天气天际线 horizonV, 水面网格可铺满任意位置 mask。
float2 worldToImageUV(float3 P) {
    float3 d = P - float3(0.0, camH, 0.0);
    float tY = tan(fovV * 0.5);
    float fovH = 2.0 * atan(tY * max(aspect, 1e-4));
    float tX = tan(fovH * 0.5);
    float len = max(length(d), 1e-6);
    float yaw = atan2(d.x, d.z);
    float pitch = asin(clamp(d.y / len, -1.0, 1.0));
    return float2(0.5 + tan(yaw) / (2.0 * tX),
                  oceanHorizon - tan(pitch) / (2.0 * tY));
}
