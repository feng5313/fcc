// (#2749) 调色范围合成pass: dst = lerp(base, filtered, mask强度)
// base=调色前基线像素(层空间), filtered=调光调色/滤镜/美颜管线结果(层空间),
// mask=画布空间单通道蒙版RT(线框/蒙版图层并集, R8 或 RGBA-A 自动判定)。
// mvp非空: dst(层像素)uv经矩阵映射画布uv采样蒙版(已变换图层对齐画布范围);
// 映射出画布[0,1]外的像素强度=0(保持基线)。Replace直写(无blend)。
cbuffer MaskBlendCB : register(b0) {
    float4 mbCtrl;      // hasMvp(0/1), maskChannel(0=r 1=a), stroke, pad
    float4x4 mbMvp;     // 列主序(与render::Mat4内存布局一致)
};
Texture2D baseTex : register(t0);
Texture2D filteredTex : register(t1);
Texture2D maskTex : register(t2);
SamplerState mbSamp : register(s0);
struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

float4 main(PS_IN i) : SV_Target {
    bool stroke = mbCtrl.z > 0.5;
    float4 b = stroke ? 0.0 : baseTex.Sample(mbSamp, i.uv);
    float4 f = filteredTex.Sample(mbSamp, i.uv);
    float2 cuv = i.uv;
    if (mbCtrl.x > 0.5) {
        float4 ndc = float4(i.uv.x * 2.0 - 1.0, 1.0 - i.uv.y * 2.0, 0.0, 1.0);
        float4 p = mul(mbMvp, ndc);
        cuv = (p.xy / p.w) * 0.5 + 0.5;
    }
    float m = 0.0;
    if (cuv.x >= 0.0 && cuv.x <= 1.0 && cuv.y >= 0.0 && cuv.y <= 1.0) {
        // 同一画布像素内的笔迹子采样使用相同选区强度，不向选区外插值。
        float4 c;
        if (stroke) {
            uint w, h;
            maskTex.GetDimensions(w, h);
            uint2 px = min(uint2(cuv * float2(w, h)), uint2(w - 1, h - 1));
            c = maskTex.Load(int3(px, 0));
        } else {
            c = maskTex.Sample(mbSamp, cuv);
        }
        m = mbCtrl.y > 0.5 ? c.a : c.r;
    }
    return lerp(b, f, saturate(m));
}
