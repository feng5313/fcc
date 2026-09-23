
cbuffer CB : register(b0) {
    float4 p0; float4 p1; float4 p2; float4 p3;
    float4 p4; float4 p5; float4 p6; float4 p7; float4 p8; float4 p9;
};
RWStructuredBuffer<float4> bufPos  : register(u0);
RWStructuredBuffer<float4> bufPrev : register(u1);
RWStructuredBuffer<int>    bufAccum : register(u2);
StructuredBuffer<float4> bufParticlePhys : register(t2);

[numthreads(64,1,1)]
void main(uint3 tid : SV_DispatchThreadID) {
    uint idx = tid.x;
    uint count = (uint)p2.w;
    if (idx >= count) return;
    float4 cp = bufParticlePhys[idx];
    if (cp.w < 9.5) return;
    int rid = (int)(cp.w - 10.0 + 0.5);
    if (rid < 0 || rid >= 64) return;
    float4 pos = bufPos[idx];
    if (pos.w <= 0.0) return;
    uint base = (uint)rid * 5;
    int cnt = bufAccum[base + 4];
    if (cnt <= 0) return;
    float invN = 1.0 / (float)cnt;
    float2 avgD = float2(bufAccum[base + 0], bufAccum[base + 1]) *
                  (invN / 1000000.0);
    float2 avgV = float2(bufAccum[base + 2], bufAccum[base + 3]) *
                  (invN / 1000000.0);
    float4 prev = bufPrev[idx];
    float2 newPos = prev.zw + avgD;
    // 刚性化位置, 保留区平均速度 → 拖动惯性不被每帧清零
    bufPos[idx] = float4(newPos, pos.z, pos.w);
    bufPrev[idx] = float4(newPos - avgV, prev.zw);
}
