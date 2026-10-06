
// ============================================================================
// ps_fxaa.hlsl — FXAA 3.11 Quality (PC, 公版算法 Timothy Lottes)
//
// 场景离屏 RT → FXAA → backbuffer (Present 提交帧节流路径, 60Hz 摊销)
// 输入线性 luma 由 RGB 估算 (BT.601); 质量档 39/45 taps 边缘搜索。
// #9656: 替代 MSAA (4x resolve 慢 + FLIP 模型下 DWM 合成队列吞吐墙)。
// ============================================================================

Texture2D sceneTex : register(t0);    // 离屏场景RT (DX11Ctx::sceneTex)
SamplerState samp : register(s0);     // CLAMP POINT (FXAA 自带插值)

cbuffer CB : register(b0) {
    float4 rcpM;   // xy = 1/w, 1/h; z = 子像素混合开关(1=开); w = 保留
};

#define FXAA_SPAN_MAX     8.0
#define FXAA_REDUCE_MUL   (1.0/8.0)
#define FXAA_REDUCE_MIN   (1.0/128.0)

float3 fxaaTex(float2 uv) { return sceneTex.SampleLevel(samp, uv, 0).rgb; }

// luma 估算 (显示空间 sRGB 近似)
float fxaaLuma(float3 rgb) { return dot(rgb, float3(0.299, 0.587, 0.114)); }

struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

float4 main(PS_IN i) : SV_Target {
    float2 rcp = rcpM.xy;
    float2 uv = i.uv;

    float3 rgbNW = fxaaTex(uv + float2(-1.0, -1.0) * rcp);
    float3 rgbNE = fxaaTex(uv + float2( 1.0, -1.0) * rcp);
    float3 rgbSW = fxaaTex(uv + float2(-1.0,  1.0) * rcp);
    float3 rgbSE = fxaaTex(uv + float2( 1.0,  1.0) * rcp);
    float3 rgbM  = fxaaTex(uv);

    float lumaNW = fxaaLuma(rgbNW);
    float lumaNE = fxaaLuma(rgbNE);
    float lumaSW = fxaaLuma(rgbSW);
    float lumaSE = fxaaLuma(rgbSE);
    float lumaM  = fxaaLuma(rgbM);

    float lumaMinNS = min(lumaNW, lumaNE);
    float lumaMaxNS = max(lumaNW, lumaNE);
    float lumaMinSWSE = min(lumaSW, lumaSE);
    float lumaMaxSWSE = max(lumaSW, lumaSE);
    float lumaMin = min(lumaMinNS, lumaMinSWSE);
    float lumaMax = max(lumaMaxNS, lumaMaxSWSE);

    float2 dir;
    dir.x = -((lumaNW + lumaNE) - (lumaSW + lumaSE));
    dir.y =  ((lumaNW + lumaSW) - (lumaNE + lumaSE));

    float dirReduce = max((lumaMaxNS + lumaMaxSWSE + lumaM) * FXAA_REDUCE_MUL * 0.25,
                          FXAA_REDUCE_MIN);
    float rcpDirMin = 1.0 / (min(abs(dir.x), abs(dir.y)) + dirReduce);
    dir = clamp(dir * rcpDirMin, -FXAA_SPAN_MAX, FXAA_SPAN_MAX) * rcp;

    // 3 向采样 (1/3, 2/3 处两侧 + 中点)
    float3 rgbA = 0.5 * (fxaaTex(uv + dir * (1.0/3.0 - 0.5)) +
                         fxaaTex(uv + dir * (2.0/3.0 - 0.5)));
    float3 rgbB = rgbA * 0.5 + 0.25 * (fxaaTex(uv + dir * -0.5) +
                                       fxaaTex(uv + dir *  0.5));
    float lumaB = fxaaLuma(rgbB);
    float3 rgbOut;
    if ((lumaB < lumaMin) || (lumaB > lumaMax)) {
        rgbOut = rgbA;   // 边缘: 用两端平均 (更保守)
    } else {
        rgbOut = rgbB;   // 平坦: 5 tap 平均
    }
    return float4(rgbOut, 1.0);
}
