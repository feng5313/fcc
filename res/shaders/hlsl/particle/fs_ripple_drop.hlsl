// fs_ripple_drop.glsl → HLSL (DX11 移植, 规范 docs/dx11-glsl2hlsl-spec.md §2B尾注)
// GL水波模拟器 drop pass (jquery.ripples drop shader 语义移植)
// 域: [0,1]² 粒子FBO (gl_FragCoord 原点左下, v向上 — 与 CPU rippleDrop 换算一致)
// 纹理: RG32F 乒乓 (r=height, g=velocity)
// 寄存器: t48=水波乒乓读纹理(texture0, s0=linear+clamp 同GL侧LINEAR/CLAMP_TO_EDGE)
//         输出 oHeight:SV_Target0 = 水波乒乓写纹理(RG32F RTV)
cbuffer RippleDropParams : register(b1)
{
    float2 center;    // drop中心, [0,1]域 (v向上)
    float radius;     // 半径, [0,1]域 (FBO长边归一)
    float strength;
}
// 等价 C++ struct (particle_dx11_bindings.h 收录):
// struct alignas(16) RippleDropParams {
//     float center[2]; float radius; float strength;   // 16B
// };
Texture2D texture0 : register(t48);
SamplerState s0 : register(s0); // linear + clamp

void PSMain(float4 fragCoord : SV_Position, out float4 oHeight : SV_Target0)
{
    uint tw, th;
    texture0.GetDimensions(tw, th);
    // sim域=GL v向上(文件头/CPU rippleDrop契约): SV_Position顶起→y翻转,
    // cone落在与CPU center同域texel (vs_particle_mesh鱼折射/c2物理bob的
    // v向上采样才不镜像)
    float2 coord = float2(fragCoord.x, float(th) - fragCoord.y) / float2(tw, th);
    float4 info = texture0.SampleLevel(s0, coord, 0.0);
    // 圆锥形水位注入, sqrt 让波前更锐利 (jquery.ripples 原版行为)
    float drop = max(0.0, 1.0 - length(center - coord) / max(radius, 1e-5));
    drop = sqrt(drop);
    info.r += drop * strength;
    oHeight = info;
}
