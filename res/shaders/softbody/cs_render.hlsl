
cbuffer CB : register(b0) {
    float4 p0; float4 p1; float4 p2; float4 p3;
};
StructuredBuffer<float4> bufPos  : register(t0);
StructuredBuffer<float4> bufPrev : register(t1);
StructuredBuffer<float>  bufDomeZ : register(t2); // 预计算的z高度, rebuild时上传
RWStructuredBuffer<float4> outPos : register(u0);

[numthreads(64,1,1)]
void main(uint3 tid : SV_DispatchThreadID) {
    uint idx = tid.x;
    uint div = (uint)p2.y;
    if (idx >= div * div) return;

    float4 pos = bufPos[idx];
    float invScale = p2.x;

    // 非活跃质点(pos.w<=0): prev.zw可能为0(inactive填充)，
    // 直接从网格索引计算平坦NDC坐标，避免所有非活跃顶点坍塌到(0,0)导致乱模。
    // 这发生在曲线模式: particleCount(physDiv²) < gridDiv²(meshDiv²)，
    // uploadParticles为超出particleCount的条目填充了inactive数据。
    if (pos.w <= 0.0) {
        uint j = idx / div;
        uint i = idx % div;
        float u = (div > 1) ? (float)i / (float)(div - 1) : 0.0;
        float v = (div > 1) ? (float)j / (float)(div - 1) : 0.0;
        outPos[idx] = float4(u * 2.0 - 1.0, v * 2.0 - 1.0, 0.0, 1.0);
        return;
    }

    float4 prev = bufPrev[idx];
    float bf = pos.z;

    float physNdcX = pos.x * invScale;
    // 不做重力补偿: 让重力下垂在稳态时可见 (果冻/布料自然下垂效果)
    float physNdcY = pos.y * invScale;
    float restNdcX = prev.z * invScale;
    float restNdcY = prev.w * invScale;

    float ndcX = restNdcX + (physNdcX - restNdcX) * bf;
    float ndcY = restNdcY + (physNdcY - restNdcY) * bf;
    outPos[idx] = float4(ndcX, ndcY, bufDomeZ[idx], 1.0);
}
