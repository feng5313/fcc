
// #1844: 扭曲结果缓存 blit — 跳帧(水波节流)时把上次扭曲画面原样铺回 RT,
// 消除"扭曲/干净画面交替闪烁"。纯纹理拷贝, 采样 TEXCOORD0 (vs_top_left 同源)。
Texture2D tex : register(t0);
SamplerState samp : register(s0);
struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
float4 main(PS_IN i) : SV_Target {
    return tex.Sample(samp, i.uv);
}
