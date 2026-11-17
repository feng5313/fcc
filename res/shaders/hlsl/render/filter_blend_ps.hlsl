
    // (#2733滤镜画笔) 三纹理蒙版混合: dst = lerp(base, filtered, mask.a)
    // base=原始底图(s_adjBaseGpuTex), filtered=调光调色+滤镜+美颜全管线结果,
    // mask=滤镜蒙版图层maskTexHandle(A通道=覆盖强度0~1, 255=全效)。
    // 采样uv与adjust族一致(全屏quad直通), 三纹理同画布尺寸画布对齐。
    Texture2D baseTex : register(t0);
    Texture2D filteredTex : register(t1);
    Texture2D maskTex : register(t2);
    SamplerState samp : register(s0);

    struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

    float4 main(PS_IN i) : SV_Target {
        float4 b = baseTex.Sample(samp, i.uv);
        float4 f = filteredTex.Sample(samp, i.uv);
        float m = maskTex.Sample(samp, i.uv).a;
        return lerp(b, f, saturate(m));
    }
