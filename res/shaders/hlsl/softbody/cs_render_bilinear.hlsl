
cbuffer CB : register(b0) {
    float4 p0; float4 p1; float4 p2; float4 p3;
    float4 p4; float4 p5;
};
StructuredBuffer<float4> bufPos  : register(t0);
StructuredBuffer<float4> bufPrev : register(t1);
StructuredBuffer<float>  bufDomeZ : register(t2); // 预计算z, rebuild时上传
RWStructuredBuffer<float4> outPos : register(u0);

float2 getNDC(float4 pos, float4 prev, float invScale, float gravity, float springK,
              float curveGravity, float curveSpringK) {
    float restNx = prev.z * invScale;
    float restNy = prev.w * invScale;
    if (pos.w <= 0.0) return float2(restNx, restNy);
    // 不做重力补偿: 让重力下垂在稳态时可见
    float physNx = pos.x * invScale;
    float physNy = pos.y * invScale;
    float bf = abs(pos.z);
    return float2(restNx + (physNx - restNx) * bf,
                  restNy + (physNy - restNy) * bf);
}

[numthreads(64,1,1)]
void main(uint3 tid : SV_DispatchThreadID) {
    uint idx = tid.x;
    uint rdiv = (uint)p2.y;
    uint pdiv = (uint)p2.z;
    if (idx >= rdiv * rdiv) return;
    uint j = idx / rdiv;
    uint i = idx % rdiv;

    float invScale = p2.x;
    float scaleF = (float)(pdiv - 1) / (float)(rdiv - 1);
    float fx = (float)i * scaleF;
    float fy = (float)j * scaleF;
    int pix = (int)fx, piy = (int)fy;
    float tx = fx - pix, ty = fy - piy;
    if (pix >= pdiv - 1) { pix = pdiv - 2; tx = 1.0; }
    if (piy >= pdiv - 1) { piy = pdiv - 2; ty = 1.0; }

    uint i00 = piy * pdiv + pix;
    uint i10 = piy * pdiv + (pix + 1);
    uint i01 = (piy + 1) * pdiv + pix;
    uint i11 = (piy + 1) * pdiv + (pix + 1);

    float w00 = (1.0-tx)*(1.0-ty);
    float w10 = tx*(1.0-ty);
    float w01 = (1.0-tx)*ty;
    float w11 = tx*ty;

    float2 n00 = getNDC(bufPos[i00], bufPrev[i00], invScale, p0.z, p0.w, p5.z, p5.w);
    float2 n10 = getNDC(bufPos[i10], bufPrev[i10], invScale, p0.z, p0.w, p5.z, p5.w);
    float2 n01 = getNDC(bufPos[i01], bufPrev[i01], invScale, p0.z, p0.w, p5.z, p5.w);
    float2 n11 = getNDC(bufPos[i11], bufPrev[i11], invScale, p0.z, p0.w, p5.z, p5.w);

    float ndcX = n00.x*w00 + n10.x*w10 + n01.x*w01 + n11.x*w11;
    float ndcY = n00.y*w00 + n10.y*w10 + n01.y*w01 + n11.y*w11;

    // z = 双线性插值预计算的domeZ
    float z00 = bufDomeZ[i00];
    float z10 = bufDomeZ[i10];
    float z01 = bufDomeZ[i01];
    float z11 = bufDomeZ[i11];
    float zout = z00*w00 + z10*w10 + z01*w01 + z11*w11;

    // #1683: 输出clamp到NDC[-1,1] — 布料初始冲量振荡期边缘粒子可短暂
    // 越过±1(底/顶行三角形越过图片边界) → 屏幕底/顶边1~4行露DComp黑背景
    // =用户看到的"每几秒闪现贯穿全图窄横条"。clamp后边缘恒贴边, 物理照常。
    outPos[idx] = float4(clamp(ndcX, -1.0, 1.0), clamp(ndcY, -1.0, 1.0), zout, 1.0);
}
