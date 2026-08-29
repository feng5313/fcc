#version 430 core
// #1699R6h9: GL水波模拟器 render pass (renderOnly/auto-test 水波验收折射覆盖层)
// 生产全图水波走 DX11 dx11ripples 扭曲场景 RT, 本 pass 仅在 renderOnly
// 注入路径 (lastInjectType==15) 画折射覆盖层供视觉验收。
uniform sampler2D samplerBackground;
uniform sampler2D samplerRipples;
uniform vec2 delta;        // 1/res 邻域步长
uniform float perturbance; // 折射强度
out vec4 fragColor;
void main(){
    vec2 coord = gl_FragCoord.xy / vec2(textureSize(samplerRipples, 0));
    // 大步长对称差分求 ∇h (vs_particle_mesh 鱼折射同语义)
    vec2 dx = vec2(delta.x * 2.0, 0.0);
    vec2 dy = vec2(0.0, delta.y * 2.0);
    float hx = texture(samplerRipples, coord - dx).r - texture(samplerRipples, coord + dx).r;
    float hy = texture(samplerRipples, coord - dy).r - texture(samplerRipples, coord + dy).r;
    // 视线向坡度下坡偏折: 内容位移 = -∇h * 强度 (背景与鱼折射方向一致)
    vec2 offset = -vec2(hx, hy) * perturbance * 40.0;
    fragColor = texture(samplerBackground, clamp(coord + offset, vec2(0.001), vec2(0.999)));
}
