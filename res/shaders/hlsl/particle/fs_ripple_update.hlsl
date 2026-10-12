// fs_ripple_update.glsl → HLSL (DX11 移植, 规范 docs/dx11-glsl2hlsl-spec.md §2B尾注)
// GL水波模拟器 update pass (jquery.ripples update shader 语义移植)
// 经典二维波动方程: 邻域平均水位驱动速度, 速度阻尼防永久驻波
// 纹理: RG32F 乒乓 (r=height, g=velocity)
// 寄存器: t48=水波乒乓读纹理(texture0, s0=linear+clamp 同GL侧LINEAR/CLAMP_TO_EDGE)
//         输出 oHeight:SV_Target0 = 水波乒乓写纹理(RG32F RTV)
cbuffer RippleUpdateParams : register(b1)
{
    float2 delta;      // 1/res 邻域步长
    float2 _pad0;
}
// 等价 C++ struct (particle_dx11_bindings.h 收录):
// struct alignas(16) RippleUpdateParams {
//     float delta[2]; float pad[2];                      // 16B
// };
Texture2D texture0 : register(t48);
SamplerState s0 : register(s0); // linear + clamp

void PSMain(float4 fragCoord : SV_Position, out float4 oHeight : SV_Target0)
{
    uint tw, th;
    texture0.GetDimensions(tw, th);
    float2 coord = fragCoord.xy / float2(tw, th);
    float2 dx = float2(delta.x, 0.0);
    float2 dy = float2(0.0, delta.y);
    float4 info = texture0.SampleLevel(s0, coord, 0.0);
    // 邻域平均水位
    float average = (
        texture0.SampleLevel(s0, coord - dx, 0.0).r +
        texture0.SampleLevel(s0, coord - dy, 0.0).r +
        texture0.SampleLevel(s0, coord + dx, 0.0).r +
        texture0.SampleLevel(s0, coord + dy, 0.0).r) * 0.25;
    // 速度向平均值收敛, 衰减防驻波 (jquery.ripples 原版系数)
    info.g += (average - info.r) * 2.0;
    info.g *= 0.995;
    // 高度沿速度推进
    info.r += info.g;
    // #9656十六轮: 高度显式耗散 3s 归零 (60Hz 下 0.9760^180 ≈ 1.3%, 与
    // dx11_ripples dampToHeightDamp 同标定 — 风主: 交互波需3秒内衰减为0)
    info.r *= 0.9760;
    oHeight = info;
}
