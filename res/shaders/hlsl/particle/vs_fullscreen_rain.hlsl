// vs_fullscreen_rain.glsl → HLSL (DX11 移植, 规范 docs/dx11-glsl2hlsl-spec.md)
// vs_fullscreen_rain — 全屏雨VS (无输入装配, SV_VertexID大三角)
// 寄存器: 无资源绑定 (b1 为 fs_fullscreen_rain 的参数块, VS 不消费)
// b1 C++ struct: 无 (见 fs_fullscreen_rain.hlsl 头注)
float4 VSMain(uint vid : SV_VertexID) : SV_Position
{
  // 覆盖裁剪空间的全屏大三角
  float2 v = float2((vid == 2) ? 3.0 : -1.0, (vid == 1) ? 3.0 : -1.0);
  return float4(v, 0.0, 1.0);
}
