
// ============================================================================
// ps_waterline_lut.hlsl — 水线 LUT 预计算 pass (#2795 性能优化)
//
// 每列一次 8 步二分: 在水面 mask 列内找最高 mask>0.5 的 y (水线上缘)。
// 输出 R32F W×1 — OceanBSDFCore SSR 段原为每像素 8 次 mask 采样二分
// (全水域 1M+ 像素 ×8 = 帧率显著成本), 现改查本 LUT 1 次 (waterY 只是
// 列 x 的函数, 二分结果与像素 y 无关 — 单连通水域两式严格等价)。
// LUT pass 每帧全列重算 (W×8 采样 ≈ 8K, 成本可忽略), mask 编辑/变形
// 即时生效, 无需失效管理。
// ============================================================================
Texture2D maskTex : register(t1);   // 水面线框 mask (R8, 图片UV域)
SamplerState sampMask : register(s1);

struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

float4 main(PS_IN i) : SV_Target {
    float x = i.uv.x;
    // 二分 [0,1]: yHi 收敛到列内最高 mask>0.5 的上缘
    float yLo = 0.0, yHi = 1.0;
    [unroll] for (int k = 0; k < 8; k++) {
        float ym = 0.5 * (yLo + yHi);
        if (maskTex.Sample(sampMask, float2(x, ym)).r > 0.5) yHi = ym;
        else yLo = ym;
    }
    return float4(yHi, yHi, yHi, 1.0);
}
