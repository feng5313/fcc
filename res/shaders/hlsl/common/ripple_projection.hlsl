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

// 触水点已投影到图片。以可见水域中线的俯角标定切平面，边缘留出吸收带。
// 注入和采样同用该映射，网格的水平位移不再重复移动波心。
float2 impactFieldUV(float2 uv, float horizon, float vfov, float asp,
                     float eyeH, float boxM, float2 advM) {
    float band = max(1.0 - horizon, 0.01);
    float slope = band * tan(0.5 * vfov);
    float sinPitch = max(slope * rsqrt(1.0 + slope * slope), 0.15);
    float span = min(2.0 * eyeH / band, 0.74 * boxM / max(asp, band / sinPitch));
    float2 p = float2((uv.x - 0.5) * asp, (1.0 - 0.5 * band - uv.y) / sinPitch);
    return 0.5 + (p * span - advM) / boxM;
}
