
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
    float4 prev = bufPrev[idx];
    float2 d = pos.xy - prev.zw;
    float2 v = pos.xy - prev.xy;
    uint base = (uint)rid * 5;
    InterlockedAdd(bufAccum[base + 0], (int)(d.x * 1000000.0));
    InterlockedAdd(bufAccum[base + 1], (int)(d.y * 1000000.0));
    InterlockedAdd(bufAccum[base + 2], (int)(v.x * 1000000.0));
    InterlockedAdd(bufAccum[base + 3], (int)(v.y * 1000000.0));
    InterlockedAdd(bufAccum[base + 4], 1);
}
