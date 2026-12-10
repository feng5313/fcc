// (#3191) 多边形解析覆盖光栅化 — compute逐行精确版
// 替代 poly_coverage_ps.hlsl 的逐像素×全边[loop]闭式积分:
//   旧成本 O(bbox像素×边数) → 新成本 O(bbox行×边数 + bbox像素)
// 数学恒等(与旧PS逐项同公式): 每像素覆盖 cov(k) = Σ_e d·h·avg_e(k)。
// 按列分解每边的贡献(梯形积分对像素列的分段):
//   · 前缀区 k < c_e:      avg=1("边在像素右侧"恒贡献) → 行前缀和(delta)
//   · AA区  c_e ≤ k < k1_e: 逐像素闭式积分(H差商/近垂直中点clamp, 与旧PS同式)
//   · 零区  k ≥ k1_e:      avg=0
// 前缀区经行内 delta 前缀和恢复: P(k)=Σ_{c_e>k} qdh_e = delta[0]+Σ_{k'≤k}delta[k']
// 行内以 1/65536 定点累加 — 整数加法可结合交换 = 并行原子累加与顺序无关,
// 与CPU版rasterizePolygonCoverage/旧PS同数学(±½LSB量化, 8bit输出域内无损)。
// fillRule(#3040③): ctrl.w 0=nonzero |w| / 1=evenodd 三角波(定点域 mod 2)。
// 输出: R32F UAV(u0) R=最终coverage, vectorShadePass直读(零resolve pass)。
// 仿射(#3092): pXf2 magic=0xFC5A 同poly_coverage_ps语义, 边端点PS侧施加。
// 共享内存 2×3840×4B+256×4B=31744B ≤ 32KB — W>3840 的超宽RT由调用方
// 回退旧PS路径(polygonCoveragePass内部判定)。
#define KMAXW 3840
#define QUANT 65536.0

cbuffer PolyCB : register(b0) {
    float4 pCtrl;         // x=canvasW, y=canvasH, z=edgeCount, w=fillRule(0nonzero/1evenodd)
    float4 pXf0;          // 仿射 (a, b, c, d): x' = a*x + c*y + e; y' = b*x + d*y + f
    float4 pXf1;          // (e, f, useXf, magic=0xFC5A)
    float4 pBB;           // (#3191) scissor bbox RT像素(x0,y0,x1,y1) — 行偏移=dispatch映射
};
StructuredBuffer<float4> pEdges : register(t0);
RWTexture2D<float> covOut : register(u0);

groupshared int g_delta[KMAXW];
groupshared int g_aa[KMAXW];
groupshared int g_chunk[256];

// clamp(z,0,1)的原函数: v<=0→0, 0<v<1→v²/2, v>=1→v-1/2 (同旧PS)
float hInt(float v) {
    if (v <= 0.0) return 0.0;
    if (v >= 1.0) return v - 0.5;
    return 0.5 * v * v;
}

[numthreads(256, 1, 1)]
void main(uint3 gid : SV_GroupID, uint tid : SV_GroupThreadID) {
    int row = (int)gid.y + (int)pBB.y;   // dispatch(1, bboxH, 1) → 行=bbox顶+gid.y
    int w = (int)pCtrl.x;
    int n = (int)pCtrl.z;
    // (#3204) 工作宽度限bbox列: 清零/resolve只跑[bbx0, bbx1) — bbox窄于全宽时
    // 省同量级行缓冲写带宽(bbox=组形状域, 全宽清零是纯浪费)。
    int bx0 = max(0, (int)pBB.x);
    int bx1 = min((int)pBB.z + 1, w);
    int bw = max(0, bx1 - bx0);
    // 1) 协作清零(行缓冲, 仅bbox列)
    for (int k = bx0 + (int)tid; k < bx1; k += 256) {
        g_delta[k - bx0] = 0; g_aa[k - bx0] = 0;
    }
    GroupMemoryBarrierWithGroupSync();
    // 2) 边循环: 线程条带 e = tid, tid+256, ...
    const bool xfOn = (pXf1.z > 0.5) && (abs(pXf1.w - 64602.0) < 0.5);   // 0xFC5A
    float rowTop = (float)row, rowBot = rowTop + 1.0;
    for (int e = (int)tid; e < n; e += 256) {
        float py = pEdges[e].y, qy = pEdges[e].w;
        float px = pEdges[e].x, qx = pEdges[e].z;
        if (xfOn) {
            float tx = px * pXf0.x + py * pXf0.z + pXf1.x;
            float ty = px * pXf0.y + py * pXf0.w + pXf1.y;
            px = tx; py = ty;
            tx = qx * pXf0.x + qy * pXf0.z + pXf1.x;
            ty = qx * pXf0.y + qy * pXf0.w + pXf1.y;
            qx = tx; qy = ty;
        }
        if (py == qy) continue;
        float d = (qy > py) ? 1.0 : -1.0;
        // 边段与该行的交(裁剪), 方向无关取[segTop,segBot] — 同旧PS
        float segTop = max(min(py, qy), rowTop);
        float segBot = min(max(py, qy), rowBot);
        if (segBot <= segTop) continue;
        float invDy = 1.0 / (qy - py);
        float x0 = px + (qx - px) * (segTop - py) * invDy;
        float x1 = px + (qx - px) * (segBot - py) * invDy;
        float h = segBot - segTop;
        float dh = d * h;                          // |dh| ≤ 1
        int qdh = (int)round(dh * QUANT);
        float dv = x1 - x0;
        if (abs(dv) < 1e-6) {
            // 近垂直: 旧PS mid-clamp分支 — avg(k)=clamp(mid-k,0,1)
            // 前缀区 k<floor(mid), AA区 [floor(mid), ceil(mid))
            // (#3204) 行缓冲下标=k-bx0(bbox列本地); bbox外域恒0/1无需缓冲
            float mid = (x0 + x1) * 0.5;
            int c = (int)floor(mid);
            int k1 = (int)ceil(mid);
            if (c >= 1) {
                InterlockedAdd(g_delta[0], qdh);
                if (c < bx1) InterlockedAdd(g_delta[max(c - bx0, 0)], -qdh);
            }
            for (int k = max(max(c, bx0), 0); k < min(k1, bx1); k++)
                InterlockedAdd(g_aa[k - bx0], (int)round(dh * clamp(mid - (float)k, 0.0, 1.0) * QUANT));
        } else {
            // 斜边: 前缀区 k<floor(xmin)(该域v端≥1→avg=1), AA区 [floor(xmin), ceil(xmax))
            float xmin = min(x0, x1), xmax = max(x0, x1);
            int c = (int)floor(xmin);
            int k1 = (int)ceil(xmax);
            if (c >= 1) {
                InterlockedAdd(g_delta[0], qdh);
                if (c < bx1) InterlockedAdd(g_delta[max(c - bx0, 0)], -qdh);
            }
            for (int k = max(max(c, bx0), 0); k < min(k1, bx1); k++) {
                float v0 = x0 - (float)k, v1 = x1 - (float)k;
                float avg = (hInt(v1) - hInt(v0)) / dv;   // 与旧PS同式(方向无关差商)
                InterlockedAdd(g_aa[k - bx0], (int)round(dh * avg * QUANT));
            }
        }
    }
    GroupMemoryBarrierWithGroupSync();
    // 3) resolve: 分块delta前缀和 + aa合并 + fillRule定点resolve → R32F
    // 3a) 每线程求自己chunk的delta局部和(chunk=线程均分bbox列, 下标减bx0)
    int cw = (bw + 255) / 256;
    int beg = (int)tid * cw, end = min(beg + cw, bw);
    int loc = 0;
    for (int k = beg; k < end; k++) loc += g_delta[k];
    g_chunk[tid] = loc;
    GroupMemoryBarrierWithGroupSync();
    // 3b) thread 0 顺序exclusive scan(256项, 每行一次, 开销可忽略)
    if (tid == 0) {
        int acc = 0;
        for (int t = 0; t < 256; t++) { int v = g_chunk[t]; g_chunk[t] = acc; acc += v; }
    }
    GroupMemoryBarrierWithGroupSync();
    // 3c) 逐像素: running = chunk起点 + 行内delta前缀; +aa → 绕组(定点)
    int run = g_chunk[tid];
    for (int k = beg; k < end; k++) {
        run += g_delta[k];
        int wq = run + g_aa[k];
        float cover;
        if (pCtrl.w > 0.5) {
            // evenodd: 缠绕数奇偶三角波(定点域 mod 2×QUANT, 同旧PS float fmod口径)
            int a = abs(wq);
            int m = a % (int)(2.0 * QUANT);
            int tri = min(m, (int)(2.0 * QUANT) - m);
            cover = (float)tri / (float)QUANT;
        } else {
            cover = saturate((float)abs(wq) / (float)QUANT);
        }
        covOut[uint2((uint)(bx0 + k), (uint)row)] = cover;
    }
}
