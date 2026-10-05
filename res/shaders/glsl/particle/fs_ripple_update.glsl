#version 430 core
// GL水波模拟器 update pass (jquery.ripples update shader 语义移植)
// 经典二维波动方程: 邻域平均水位驱动速度, 速度阻尼防永久驻波
// 纹理: RG32F 乒乓 (r=height, g=velocity)
uniform sampler2D texture0;
uniform vec2 delta;     // 1/res 邻域步长
out vec4 fragColor;
void main(){
    vec2 coord = gl_FragCoord.xy / vec2(textureSize(texture0, 0));
    vec2 dx = vec2(delta.x, 0.0);
    vec2 dy = vec2(0.0, delta.y);
    vec4 info = texture(texture0, coord);
    // 邻域平均水位
    float average = (
        texture(texture0, coord - dx).r +
        texture(texture0, coord - dy).r +
        texture(texture0, coord + dx).r +
        texture(texture0, coord + dy).r) * 0.25;
    // 速度向平均值收敛, 衰减防驻波 (jquery.ripples 原版系数)
    info.g += (average - info.r) * 2.0;
    info.g *= 0.995;
    // 高度沿速度推进
    info.r += info.g;
    // #9656十六轮: 高度显式耗散 3s 归零 (60Hz 下 0.9760^180 ≈ 1.3%, 与
    // dx11_ripples dampToHeightDamp 同标定 — 风主: 交互波需3秒内衰减为0)
    info.r *= 0.9760;
    fragColor = info;
}
