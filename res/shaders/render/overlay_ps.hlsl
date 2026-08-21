
cbuffer CB : register(b0) {
    float useMask;
    float _pad0;
    float2 imageCenter;
    float2 imageDisp;
    float2 cosSin;
};
Texture2D uTex : register(t0);
Texture2D uMask : register(t1);
SamplerState uSamp : register(s0);
struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
float4 main(PS_IN i) : SV_Target {
    float4 c = uTex.Sample(uSamp, i.uv);
    if (useMask > 0.5) {
        float2 d = i.pos.xy - imageCenter;
        float lx = cosSin.x * d.x + cosSin.y * d.y;
        float ly = -cosSin.y * d.x + cosSin.x * d.y;
        float2 iuv = float2(lx / max(imageDisp.x, 1e-3) + 0.5,
                            ly / max(imageDisp.y, 1e-3) + 0.5);
        float m = 0.0;
        if (all(iuv >= 0.0) && all(iuv <= 1.0))
            m = uMask.Sample(uSamp, iuv).r;
        c *= m; // 预乘 alpha: 曲线外完全透明
    }
    return c;
}
