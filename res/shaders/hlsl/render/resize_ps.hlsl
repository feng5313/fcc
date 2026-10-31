// ============================================================================
// resize_ps.hlsl — GPU高质量重采样单轴pass (Lanczos3, 可分离)
//
// 业内标准高质量重采样核(libvips/ImageMagick 默认):
//   L(t) = sinc(t)·sinc(t/3), |t| < 3 (sinc(x) = sin(πx)/(πx))
// 配合C++驱动(editorGpuResizeRGBA/Mask):
//   - 缩小方向先渐进减半 → 单pass缩小比≤2(核半径≤6, ≤13 taps), 放大7 taps
//   - fs = max(1, 1/scale) 核宽度缩放: 缩小时展宽核, 正确低通防混叠
//   - 预乘alpha: premulIn=首pass(RGB×A后滤波, 边缘不发黑);
//     unpremulOut=末pass(滤波后反预乘, 输出straight alpha)
//   - 抗振铃钳制: 结果钳制到本像素全部tap的最小/最大值域(madVR/MPV AR同款),
//     消除Lanczos负瓣在高对比边缘的振铃过冲
//   - 边界钳制 + wsum重归一化: 等价clamp寻址, 无边缘暗边
// 采样用 Load(整数texel, 精确无过滤); 像素坐标取 SV_Position。
// ============================================================================

    cbuffer ResizeCB : register(b0) {
        float4 rp0; // x=srcLen, y=dstLen, z=isVertical, w=premulIn
        float4 rp1; // x=unpremulOut, yzw=pad
    };
    Texture2D srcTex : register(t0);
    struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

static const float PI_ = 3.14159265358979323846;

float sincFn(float x) {
    if (abs(x) < 1e-6) return 1.0;
    return sin(PI_ * x) / (PI_ * x);
}

// Lanczos3窗: |t|>=3 → 0
float lanczos3(float t) {
    float at = abs(t);
    if (at >= 3.0) return 0.0;
    return sincFn(t) * sincFn(t * (1.0 / 3.0));
}

float4 main(PS_IN i) : SV_Target {
    int srcLen = (int)rp0.x;
    int dstLen = (int)rp0.y;
    bool vertical = rp0.z > 0.5;
    bool premulIn = rp0.w > 0.5;
    bool unpremulOut = rp1.x > 0.5;

    uint2 pc = (uint2)i.pos.xy;   // 目标像素坐标(视口=dstTex尺寸)
    int d = vertical ? (int)pc.y : (int)pc.x;

    float scale = (float)dstLen / (float)srcLen;   // <1 = 缩小
    float fs = max(1.0, 1.0 / scale);              // 核宽度缩放(缩小→展宽)
    float support = 3.0 * fs;
    float center = ((float)d + 0.5) / scale - 0.5; // 源坐标(源-中心对齐)

    int i0 = max((int)floor(center - support) - 1, 0);
    int i1 = min((int)ceil(center + support) + 1, srcLen - 1);

    float4 acc = float4(0, 0, 0, 0);
    float4 mn = float4(1e9, 1e9, 1e9, 1e9);
    float4 mx = float4(-1e9, -1e9, -1e9, -1e9);
    float wsum = 0.0;

    [loop] for (int k = i0; k <= i1; ++k) {
        float t = ((float)k - center) / fs;
        float w = lanczos3(t);
        float4 s = vertical ? srcTex.Load(int3((int)pc.x, k, 0))
                            : srcTex.Load(int3(k, (int)pc.y, 0));
        if (premulIn) s.rgb *= s.a;
        acc += s * w;
        wsum += w;
        mn = min(mn, s);
        mx = max(mx, s);
    }

    float invW = 1.0 / (abs(wsum) > 1e-4 ? wsum : 1.0);
    float4 res = acc * invW;
    res = clamp(res, mn, mx);   // 抗振铃: 钳制到tap值域
    if (unpremulOut) {
        if (res.a > 1.0 / 255.0) res.rgb /= res.a;
        else res.rgb = float3(0, 0, 0);
    }
    return res;
}
