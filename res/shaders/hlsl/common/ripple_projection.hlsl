// CPU 每帧标定切平面，偏移量已包含当前仿真步的平流。
float2 rippleFieldUV(float2 iuv, float2 fieldScale, float2 fieldOffset) {
    return iuv * fieldScale + fieldOffset;
}
