// 图片 UV → 静水面 XZ，取网格 worldToImageUV 的逆。
bool ripplePlaneXZ(float2 uv, float horizon, float vfov, float asp, float eyeH,
                   out float2 xz) {
    float k = 2.0 * tan(vfov * 0.5);
    float tanYaw = (uv.x - 0.5) * k * max(asp, 1e-4);
    float slope = (uv.y - horizon) * k;
    xz = 0.0;
    if (slope <= 0.001) return false;
    float range = min(eyeH / slope, 1600.0 * rsqrt(1.0 + slope * slope));
    xz = float2(tanYaw, 1.0) * (range * rsqrt(1.0 + tanYaw * tanYaw));
    return true;
}

// 网格横向按 yaw、纵向按 pitch 独立投影。横向采样乘 cos(pitch)，
// 使中线小波环的屏幕高宽比从 tan(|pitch|) 变为 sin(|pitch|)。
float2 rippleFieldXZ(float2 xz, float eyeH) {
    float r2 = dot(xz, xz);
    return float2(xz.x * sqrt(r2 / (r2 + eyeH * eyeH)), xz.y);
}
