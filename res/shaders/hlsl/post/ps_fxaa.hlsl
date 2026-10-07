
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
    float4 rcpM;       // xy = 1/w, 1/h; zw = 保留
    // #2100 抗锯齿级别 (0=关在CPU端走直拷, 不进本shader):
    //   1=标准(span8/rM1/8/rMin1/128/sub0=旧观感字节等价)
    //   2=高(span5/rM1/10/rMin1/256/sub0.25)
    //   3=超高(span3/rM1/12/rMin1/384/sub0.5)
    float4 quality;    // x=SPAN_MAX y=REDUCE_MUL z=REDUCE_MIN w=子像素混合
};

// #9656三改: 保留源alpha — 交换链 PREMULTIPLIED 逐像素透明(图片周边软阴影/
// 桌面透出)依赖 sceneTex 的 alpha; 旧版钉死 alpha=1 = 整窗不透明 → "图片周边
// 阴影全黑"根因。alpha 与 rgb 同混合路径(边缘/平坦分支同参)。
float4 fxaaTex(float2 uv) { return sceneTex.SampleLevel(samp, uv, 0); }

// luma 估算 (显示空间 sRGB 近似)
float fxaaLuma(float3 rgb) { return dot(rgb, float3(0.299, 0.587, 0.114)); }

struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

float4 main(PS_IN i) : SV_Target {
    float2 rcp = rcpM.xy;
    float2 uv = i.uv;

    float4 rgbaNW = fxaaTex(uv + float2(-1.0, -1.0) * rcp);
    float4 rgbaNE = fxaaTex(uv + float2( 1.0, -1.0) * rcp);
    float4 rgbaSW = fxaaTex(uv + float2(-1.0,  1.0) * rcp);
    float4 rgbaSE = fxaaTex(uv + float2( 1.0,  1.0) * rcp);
    float4 rgbaM  = fxaaTex(uv);
    float3 rgbNW = rgbaNW.rgb;
    float3 rgbNE = rgbaNE.rgb;
    float3 rgbSW = rgbaSW.rgb;
    float3 rgbSE = rgbaSE.rgb;
    float3 rgbM = rgbaM.rgb;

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

    // #2100 平坦早退 (FXAA 3.11 reference early-exit, PRESET39 绝对阈
    // 1/128≈2/255): 局部 luma+alpha 双平坦 = 无边缘无透明梯度 → 跳过
    // 4 次方向采样 (屏幕大像素主体是平坦区; 旧版全像素付 9 tap)。
    // alpha 守卫: 图片周边 PREMULTIPLIED 软阴影 luma 可能平坦但 alpha
    // 有梯度 — 只查 luma 会跳过方向平滑导致透明边锯齿, 故双条件。
    // 早退输出=rgbaM(±dither噪声差≤1/255, 与旧5tap噪声均值不可分辨);
    // 高/超高档仍做子像素混合 (5tap已加载零额外成本)
    {
        float aMin = min(min(rgbaNW.a, rgbaNE.a), min(rgbaSW.a, rgbaSE.a));
        float aMax = max(max(rgbaNW.a, rgbaNE.a), max(rgbaSW.a, rgbaSE.a));
        if (lumaMax - lumaMin < 2.0 / 255.0 && aMax - aMin < 2.0 / 255.0) {
            float4 outF = rgbaM;
            if (quality.w > 0.0) {
                float4 avgF = (rgbaNW + rgbaNE + rgbaSW + rgbaSE
                               + rgbaM * 2.0) / 6.0;
                outF = lerp(outF, avgF, saturate(quality.w));
            }
            return float4(outF.rgb, outF.a);
        }
    }

    float2 dir;
    dir.x = -((lumaNW + lumaNE) - (lumaSW + lumaSE));
    dir.y =  ((lumaNW + lumaSW) - (lumaNE + lumaSE));

    float dirReduce = max((lumaMaxNS + lumaMaxSWSE + lumaM) * quality.y * 0.25,
                          quality.z);
    float rcpDirMin = 1.0 / (min(abs(dir.x), abs(dir.y)) + dirReduce);
    dir = clamp(dir * rcpDirMin, -quality.x, quality.x) * rcp;

    // 3 向采样 (1/3, 2/3 处两侧 + 中点)
    float4 rgbA = 0.5 * (fxaaTex(uv + dir * (1.0/3.0 - 0.5)) +
                         fxaaTex(uv + dir * (2.0/3.0 - 0.5)));
    float4 rgbB = rgbA * 0.5 + 0.25 * (fxaaTex(uv + dir * -0.5) +
                                       fxaaTex(uv + dir *  0.5));
    float lumaB = fxaaLuma(rgbB.rgb);
    float4 out4;
    if ((lumaB < lumaMin) || (lumaB > lumaMax)) {
        out4 = rgbA;   // 边缘: 用两端平均 (更保守)
    } else {
        out4 = rgbB;   // 平坦: 5 tap 平均
    }
    // 子像素混合 (#2100 高/超高档): FXAA 3.11 subpixelQuality — 与局部
    // 5tap 均值 (NW+NE+SW+SE+2M)/6 按权重混合, 细纹理更平滑不过锐;
    // 标准档 w=0 = 与旧观感字节等价
    float sub = saturate(quality.w);
    if (sub > 0.0) {
        // 5tap 均值含各自源alpha (中心双权, FXAA 3.11 公式) — 透明链不破坏
        float4 avg4 = (rgbaNW + rgbaNE + rgbaSW + rgbaSE + rgbaM * 2.0) / 6.0;
        out4 = lerp(out4, avg4, sub);
    }
    return float4(out4.rgb, out4.a);   // alpha 随分支同参混合 (#9656三改)
}
