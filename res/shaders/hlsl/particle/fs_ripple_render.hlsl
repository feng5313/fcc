// fs_ripple_render.glsl → HLSL (DX11 移植, 规范 docs/dx11-glsl2hlsl-spec.md §2B尾注)
// GL水波模拟器 render pass (renderOnly/auto-test 水波验收折射覆盖层)
// 生产全图水波走 DX11 dx11ripples 扭曲场景 RT, 本 pass 仅在 renderOnly
// 注入路径 (lastInjectType==15) 画折射覆盖层供视觉验收。
// 寄存器: t48=水波乒乓读纹理(samplerRipples, s0=linear+clamp)
//         t33=场景背景RT(samplerBackground, 规范2A unit1→t33)
//         输出 oHeight:SV_Target0 = 覆盖层RTV
cbuffer RippleRenderParams : register(b1)
{
    float2 delta;        // 1/res 邻域步长
    float perturbance;   // 折射强度
    float _pad0;
}
// 等价 C++ struct (particle_dx11_bindings.h 收录):
// struct alignas(16) RippleRenderParams {
//     float delta[2]; float perturbance; float pad;      // 16B
// };
Texture2D samplerBackground : register(t33);
Texture2D samplerRipples : register(t48);
SamplerState s0 : register(s0); // linear + clamp

void PSMain(float4 fragCoord : SV_Position, out float4 oHeight : SV_Target0)
{
    uint tw, th;
    samplerRipples.GetDimensions(tw, th);
    // sim域=GL v向上(fs_ripple_drop同约定): y翻转采样;
    // 背景RT=DX顶起存储 → bgUV.y=1-coord.y, offset.y随之取反(∇h的v向上
    // 分量作用于顶起域), 与GL折射方向逐位一致
    float2 coord = float2(fragCoord.x, float(th) - fragCoord.y) / float2(tw, th);
    // 大步长对称差分求 ∇h (vs_particle_mesh 鱼折射同语义)
    float2 dx = float2(delta.x * 2.0, 0.0);
    float2 dy = float2(0.0, delta.y * 2.0);
    float hx = samplerRipples.SampleLevel(s0, coord - dx, 0.0).r - samplerRipples.SampleLevel(s0, coord + dx, 0.0).r;
    float hy = samplerRipples.SampleLevel(s0, coord - dy, 0.0).r - samplerRipples.SampleLevel(s0, coord + dy, 0.0).r;
    // 视线向坡度下坡偏折: 内容位移 = -∇h * 强度 (背景与鱼折射方向一致)
    float2 offset = -float2(hx, hy) * perturbance * 40.0;
    float2 bgUV = float2(coord.x + offset.x, 1.0 - coord.y - offset.y);
    oHeight = samplerBackground.SampleLevel(s0, clamp(bgUV, float2(0.001, 0.001), float2(0.999, 0.999)), 0.0);
}
