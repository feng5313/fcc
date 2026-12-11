
cbuffer CB : register(b0) {
    float4 p0;   // dt2, damping, gravity, springK_eff
    float4 p1;   // dragEff_base, imageVelX, imageVelY, domeHeight
    float4 p2;   // invScale, gridDiv, physDiv, pad
    float4 p3;   // fullMeshMode, particleCount, sbScale, pad3
};
// (#3298 refine3项14) CBPBD cbuffer→StructuredBuffer批量化: 每色描述符一次上传,
// 宿主按色绑FirstElement视图, shader恒读[0] — 消除每(iter×color)一次Map
struct PBDDesc {
    float kcorr;           // 全图布料 Muller stiffness correction
    float kcorrCurve;      // 布料 Muller stiffness correction
    float maxStretchSB;    // 布料最大拉伸倍率
    float maxStretchCloth; // 全图布料最大拉伸倍率
    uint startIdx;         // 起始约束索引
    uint count;            // 约束数量
    uint pad0, pad1;
};
StructuredBuffer<PBDDesc> g_pbdColors : register(t1);
StructuredBuffer<float4> bufCon : register(t0); // x=p0, y=p1, z=restLength, w=0
RWStructuredBuffer<float4> bufPos : register(u0); // xy=pos, z=bf, w=invMass

[numthreads(256,1,1)]
void main(uint3 tid : SV_DispatchThreadID) {
    PBDDesc pd = g_pbdColors[0];
    uint ci = pd.startIdx + tid.x;
    if (tid.x >= pd.count) return;
    float g_kcorr = pd.kcorr;
    float g_kcorrCurve = pd.kcorrCurve;
    float g_maxStretchSB = pd.maxStretchSB;
    float g_maxStretchCloth = pd.maxStretchCloth;

    float4 con = bufCon[ci];
    uint ia = (uint)con.x;
    uint ib = (uint)con.y;
    float restLen = con.z;

    float4 pa = bufPos[ia];
    float4 pb = bufPos[ib];
    if (pa.w < 0.0 || pb.w < 0.0) return; // inactive
    if (pa.w <= 0.0 && pb.w <= 0.0) return; // both fixed

    float dx = pb.x - pa.x;
    float dy = pb.y - pa.y;
    // 2D距离: PBD只管XY平面网格结构, z由Verlet弹簧独立积分
    float dist = sqrt(dx*dx + dy*dy);
    if (dist < 1e-10) return;

    // 混合模式单向约束: z=0(全图布料,bf<0)永远不被z≠0(布料,bf>0)通过PBD带动
    // 但z≠0可以被z=0带动(拖全图布料→带动布料)
    float wa = pa.w;
    float wb = pb.w;
    int mode = (int)(p3.x + 0.5);
    if (mode == 2) {
        bool aIsCloth = (pa.z < 0.0);
        bool bIsCloth = (pb.z < 0.0);
        if (aIsCloth && !bIsCloth) wa = 0.0;      // 全图布料不被布料带动
        else if (bIsCloth && !aIsCloth) wb = 0.0;  // 全图布料不被布料带动
    }
    float wSumDir = wa + wb;
    if (wSumDir < 1e-10) return;
    wa = wa / wSumDir;
    wb = wb / wSumDir;

    // 最大拉伸限制: 选择对应类型的maxStretch
    float maxStretch = g_maxStretchSB;
    if (mode == 1) {
        maxStretch = g_maxStretchCloth;
    } else if (mode == 2) {
        bool aIsCloth = (pa.z < 0.0);
        bool bIsCloth = (pb.z < 0.0);
        if (aIsCloth && bIsCloth) maxStretch = g_maxStretchCloth;
        else if (aIsCloth || bIsCloth) maxStretch = min(g_maxStretchSB, g_maxStretchCloth);
    }

    // 拉伸超过上限时硬性钳制(而非断开约束)
    float maxLen = restLen * maxStretch;
    if (dist > maxLen) {
        float correction = (dist - maxLen) / dist;
        bufPos[ia].x += dx * correction * wa;
        bufPos[ia].y += dy * correction * wa;
        bufPos[ib].x -= dx * correction * wb;
        bufPos[ib].y -= dy * correction * wb;
        return;
    }

    // PBD刚度: 混合模式下根据粒子类型选择kcorr
    float kEff = g_kcorr;
    if (mode == 2) {
        bool aIsCloth2 = (pa.z < 0.0);
        bool bIsCloth2 = (pb.z < 0.0);
        if (!aIsCloth2 && !bIsCloth2) kEff = g_kcorrCurve;
        else if (aIsCloth2 && bIsCloth2) kEff = g_kcorr;
        else kEff = (g_kcorr + g_kcorrCurve) * 0.25; // 跨类型: 减弱能量传递, 防止布料振荡注入曲线共振
    }

    // 3D PBD correction: 用3D restLength, 但只修正XY (z不积分)
    float correction = (dist - restLen) / dist * kEff;

    bufPos[ia].x += dx * correction * wa;
    bufPos[ia].y += dy * correction * wa;
    bufPos[ib].x -= dx * correction * wb;
    bufPos[ib].y -= dy * correction * wb;
}
