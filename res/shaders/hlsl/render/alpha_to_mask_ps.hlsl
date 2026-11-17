// (#2737) alpha提取pass: 提取src的alpha写入单通道dstRT(像素图层→蒙版转换)。
// 无blend(直接替换); src/dst尺寸一致, uv直通采样。
Texture2D srcTex : register(t0);
SamplerState amSamp : register(s0);
struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

float4 main(PS_IN i) : SV_Target {
    float a = srcTex.Sample(amSamp, i.uv).a;
    return float4(a, a, a, a);
}
