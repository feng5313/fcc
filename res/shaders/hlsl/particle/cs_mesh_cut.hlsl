// ============================================================================
// hlsl/particle/cs_mesh_cut.hlsl — GPU mesh任意切割独立模块 (#2605风主
// #12343/#12345: GPU实现, 三角形细分任意切割, mesh切成任意个独立mesh)
//
// 一次dispatch: 源mesh(triCount个三角形) × cellCount个cell(每cell≤8个
// 任意半空间) → cellCount个独立mesh(每cell独占输出区域, 原子计数追加)。
// 三角形细分: Sutherland-Hodgman半空间裁剪 — 穿越三角形的每条边与平面
// 求交生成新顶点(位置/UV/法线插值+精确吸附切割面), 三角→(0~4)子三角扇,
// 与CPU参考实现(mesh_cut_gpu.cpp)逐算法同构(浮点顺序无关系, 语义一致)。
//
// 绑定:
//   t0 StructuredBuffer<float4> srcV   — 源mesh展开三角形流, 2×float4/顶点:
//        [0]=(x,y,z,u) [1]=(v,nx,ny,nz) — 与粒子meshVerts(t4)打包同构
//   t1 StructuredBuffer<float4> cells  — cellCount×8×float4: 每面(nx,ny,nz,d)
//        半空间 dot(n,x)<d 保留; planeCount后的槽位w=1e30恒保留(禁用)
//   b0 cbuffer MeshCutCB
//   u0 RWStructuredBuffer<float4> outV — 输出: 每cell区域起始
//        [cell*outCapVerts*2, +counts[cell]*2) float4 (2×float4/顶点, 同t0布局)
//   u1 RWStructuredBuffer<int> counts  — counts[cell]=本cell已追加顶点数
//        (dispatch前CPU清零; 原子追加, 区域内顶点序=线程竞争序不定)
//
// 线程: tid.x=三角形号, tid.y=cell号 — 各cell互不干扰(独立区域独立计数),
// 同cell内InterlockedAdd原子串行化追加, 无锁无同步依赖。
// ============================================================================
StructuredBuffer<float4> srcV : register(t0);
StructuredBuffer<float4> cells : register(t1);

cbuffer MeshCutCB : register(b0) {
    int srcTriCount;    // 源三角形数
    int cellCount;      // cell数(=输出独立mesh数)
    int outCapVerts;    // 每cell输出顶点容量(顶点数); base+need超容量丢弃该
                        // 三角(容量=triCount*27绝对最坏, 实际永不触顶)
    float cutEps;       // 贴面判定距离(1e-4)
};

RWStructuredBuffer<float4> outV : register(u0);
RWStructuredBuffer<int> counts : register(u1);

#define MC_MAXV 12   // 3 + 8平面 裁剪后最大顶点数(11, 取整12)

[numthreads(64, 1, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= (uint)srcTriCount || tid.y >= (uint)cellCount) return;
    const uint cell = tid.y;

    // 载入三角形(3顶点×2 float4)
    float4 P[MC_MAXV];   // (x,y,z,u)
    float4 Q[MC_MAXV];   // (v,nx,ny,nz)
    int np = 3;
    [unroll]
    for (int k = 0; k < 3; k++) {
        uint vi = tid.x * 6u + (uint)k * 2u;
        P[k] = srcV[vi];
        Q[k] = srcV[vi + 1u];
    }

    // 逐半空间Sutherland-Hodgman裁剪(保持绕序)
    [unroll]
    for (int pi = 0; pi < 8; pi++) {
        const float4 pl = cells[cell * 8u + (uint)pi];
        const float3 n = pl.xyz;
        const float d = pl.w;
        // 顶点分类: dist>eps外侧 / |dist|<=eps贴面(吸附保留) / 内侧
        float ds[MC_MAXV];
        int ss[MC_MAXV];
        [unroll]
        for (int i = 0; i < MC_MAXV; i++) {
            ds[i] = 1e30f; ss[i] = -1;
        }
        for (int i = 0; i < np; i++) {
            ds[i] = dot(P[i].xyz, n) - d;
            ss[i] = (ds[i] > cutEps) ? 1 : ((ds[i] < -cutEps) ? -1 : 0);
            if (ss[i] == 0) {   // 贴面顶点吸附到切割面(与CPU参考一致)
                P[i].xyz -= ds[i] * n;
                ds[i] = 0.0f;
            }
        }
        bool anyIn = false, anyOut = false;
        for (int i = 0; i < np; i++) {
            if (ss[i] <= 0) anyIn = true; else anyOut = true;
        }
        if (!anyOut) continue;         // 全保留(含全贴面)
        if (!anyIn) { np = 0; break; } // 全外侧: cell空贡献
        // 边遍历: cur→nxt, 交点插值+吸附, 内侧顶点直通(绕序保持)
        float4 P2[MC_MAXV];
        float4 Q2[MC_MAXV];
        int n2 = 0;
        for (int e = 0; e < np; e++) {
            const int cur = e, nxt = (e + 1 == np) ? 0 : (e + 1);
            const bool cin = ss[cur] <= 0, nin = ss[nxt] <= 0;
            if (cin != nin) {
                const float t = ds[cur] / (ds[cur] - ds[nxt]);
                float4 ip = lerp(P[cur], P[nxt], t);
                float4 iq = lerp(Q[cur], Q[nxt], t);
                const float dr = dot(ip.xyz, n) - d;
                ip.xyz -= dr * n;      // 交点精确吸附到切割面
                P2[n2] = ip; Q2[n2] = iq; n2++;
            }
            if (nin) {
                P2[n2] = P[nxt]; Q2[n2] = Q[nxt]; n2++;
            }
        }
        np = n2;
        if (np < 3) break;
        [unroll]
        for (int i = 0; i < MC_MAXV; i++) { P[i] = P2[i]; Q[i] = Q2[i]; }
    }

    if (np < 3) return;   // 该三角形在本cell无内侧部分

    // 原子追加: 扇形展开(np-2子三角 = 3*(np-2)顶点)
    const int nOut = (np - 2) * 3;
    int base = 0;
    InterlockedAdd(counts[cell], nOut, base);
    if (base + nOut > outCapVerts) {
        // 超容量回退计数(保持counts一致性: 下一三角仍可用剩余容量)
        int dummy = 0;
        InterlockedAdd(counts[cell], -nOut, dummy);
        return;
    }
    int dst = (int)cell * outCapVerts + base;
    for (int t2 = 0; t2 + 2 < np; t2++) {
        const int tri3[3] = {0, t2 + 1, t2 + 2};
        [unroll]
        for (int k = 0; k < 3; k++) {
            const int vi = tri3[k];
            outV[(dst + t2 * 3 + k) * 2] = P[vi];
            outV[(dst + t2 * 3 + k) * 2 + 1] = Q[vi];
        }
    }
}
