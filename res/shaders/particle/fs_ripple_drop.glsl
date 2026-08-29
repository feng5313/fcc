#version 430 core
// #1699R6h9: GL水波模拟器 drop pass (jquery.ripples drop shader 语义移植)
// 域: [0,1]² 粒子FBO (gl_FragCoord 原点左下, v向上 — 与 CPU rippleDrop 换算一致)
// 纹理: RG32F 乒乓 (r=height, g=velocity)
uniform sampler2D texture0;
uniform vec2 center;    // drop中心, [0,1]域 (v向上)
uniform float radius;   // 半径, [0,1]域 (FBO长边归一)
uniform float strength;
out vec4 fragColor;
void main(){
    vec2 coord = gl_FragCoord.xy / vec2(textureSize(texture0, 0));
    vec4 info = texture(texture0, coord);
    // 圆锥形水位注入, sqrt 让波前更锐利 (jquery.ripples 原版行为)
    float drop = max(0.0, 1.0 - length(center - coord) / max(radius, 1e-5));
    drop = sqrt(drop);
    info.r += drop * strength;
    fragColor = info;
}
