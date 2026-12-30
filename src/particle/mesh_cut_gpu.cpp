// ============================================================================
// mesh_cut_gpu.cpp — GPU mesh任意切割独立模块实现 (#2605风主#12343/#12345)
//
// 数据流(owner线程): setSource上传源三角形流 → cut单次dispatch
// (tid.x=tri, tid.y=cell; 三角形细分半空间裁剪, 原子追加到每cell独立
// 区域) → 结果驻GPU(resultSrv零拷贝渲染绑定 / readback*诊断回读)。
//
// 正确性判据(selfTest): ①单平面2-cell互斥对: 两cell面积和==源mesh总面积
// (切割守恒, 与实现无关的解析不变量); ②5-cell Voronoi: GPU与CPU参考
// (本文件clipTriRef, 与cs_mesh_cut.hlsl算法同构)逐cell
// 顶点数/面积和/统计指纹(count+8分量均值/E²)三重比对。
// ============================================================================
#include "mesh_cut_gpu.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#include "dx11_context.h"      // g_dx11 / dx11CompileShader / SAFE_RELEASE
#include "log.h"               // dbgPrint
#include "shader_manager.h"    // shaderMgr::getSourceCopy
#include "math_const.h"   // refine4 P1-4: PI 常量单源

namespace particles {
namespace meshcut {

namespace {

struct Buf {
    ID3D11Buffer* buf = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    ID3D11UnorderedAccessView* uav = nullptr;
    void release() {
        if (srv) { srv->Release(); srv = nullptr; }
        if (uav) { uav->Release(); uav = nullptr; }
        if (buf) { buf->Release(); buf = nullptr; }
    }
};

struct State {
    ID3D11ComputeShader* cs = nullptr;
    ID3D11Buffer* cb = nullptr;          // (srcTriCount, cellCount, outCap, eps)
    Buf src;                             // t0: 2×float4/顶点
    Buf planes;                          // t1: kMaxCells*8 float4 (DEFAULT+UpdateSubresource;
                                         //     D3D11禁DYNAMIC+STRUCTURED组合)
    Buf out;                             // u0+SRV: cellCount*outCapVerts顶点
    Buf counts;                          // u1: int[kMaxCells]
    int srcTriCount = 0;
    int outCapVerts = 0;                 // 每cell容量(顶点)
    int lastCells = 0;
    std::vector<int> lastCounts;         // readbackCounts后的CPU副本(-1=未回读)
    bool ready = false;
};
State g_st;

// 结构化float4缓冲: buf+(srv/uav按需)成对创建; init空=不初始化
bool ensureFloat4Buf(Buf& b, UINT elemCount, bool uav, bool srv,
                     const void* init) {
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = elemCount * 16;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_SHADER_RESOURCE
                 | (uav ? D3D11_BIND_UNORDERED_ACCESS : 0u);
    bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    bd.StructureByteStride = 16;
    D3D11_SUBRESOURCE_DATA sd{};
    sd.pSysMem = init;
    ID3D11Buffer* buf = nullptr;
    const HRESULT hrb =
        g_dx11.device->CreateBuffer(&bd, init ? &sd : nullptr, &buf);
    if (FAILED(hrb)) {
        dbgPrint("[meshcut] CreateBuffer fail hr=0x%08lX bytes=%u uav=%d\n",
                 (unsigned long)hrb, bd.ByteWidth, (int)uav);
        return false;
    }
    if (srv) {
        // 结构化视图铁律: Format=UNKNOWN(stride由StructureByteStride承载,
        // 写typed格式=E_INVALIDARG); 维度=BUFFER(与生产createStructSrv同源)
        D3D11_SHADER_RESOURCE_VIEW_DESC d{};
        d.Format = DXGI_FORMAT_UNKNOWN;
        d.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        d.Buffer.FirstElement = 0;
        d.Buffer.NumElements = elemCount;
        const HRESULT hrs =
            g_dx11.device->CreateShaderResourceView(buf, &d, &b.srv);
        if (FAILED(hrs)) {
            dbgPrint("[meshcut] SRV fail hr=0x%08lX elems=%u\n",
                     (unsigned long)hrs, elemCount);
            buf->Release();
            return false;
        }
    }
    if (uav) {
        D3D11_UNORDERED_ACCESS_VIEW_DESC d{};
        d.Format = DXGI_FORMAT_UNKNOWN;
        d.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        d.Buffer.FirstElement = 0;
        d.Buffer.NumElements = elemCount;
        d.Buffer.Flags = 0;
        if (FAILED(g_dx11.device->CreateUnorderedAccessView(buf, &d,
                                                            &b.uav))) {
            if (b.srv) { b.srv->Release(); b.srv = nullptr; }
            buf->Release();
            return false;
        }
    }
    b.buf = buf;
    return true;
}

// 结构化int缓冲(u1 counts)
bool ensureIntUavBuf(Buf& b, UINT elemCount, const void* init) {
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = elemCount * 4;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    bd.StructureByteStride = 4;
    D3D11_SUBRESOURCE_DATA sd{};
    sd.pSysMem = init;
    ID3D11Buffer* buf = nullptr;
    if (FAILED(g_dx11.device->CreateBuffer(&bd, init ? &sd : nullptr, &buf)))
        return false;
    D3D11_UNORDERED_ACCESS_VIEW_DESC d{};
    d.Format = DXGI_FORMAT_UNKNOWN;   // 结构化: stride由StructureByteStride承载
    d.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    d.Buffer.FirstElement = 0;
    d.Buffer.NumElements = elemCount;
    d.Buffer.Flags = 0;
    if (FAILED(g_dx11.device->CreateUnorderedAccessView(buf, &d, &b.uav))) {
        buf->Release();
        return false;
    }
    b.buf = buf;
    return true;
}

// staging回读(DEFAULT结构化缓冲→staging→Map有界等待)
// 注意: 与readbackCell的区拷staging分离(counts整拷须尺寸匹配)
static ID3D11Buffer* g_stageRB = nullptr;
static UINT g_stageRBCap = 0;
bool readbackStruct(ID3D11Buffer* src, UINT bytes, void* out) {
    if (!g_stageRB || g_stageRBCap != bytes) {
        if (g_stageRB) { g_stageRB->Release(); g_stageRB = nullptr; }
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = bytes;
        bd.Usage = D3D11_USAGE_STAGING;
        bd.BindFlags = 0;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        bd.MiscFlags = 0;
        if (FAILED(g_dx11.device->CreateBuffer(&bd, nullptr, &g_stageRB)))
            return false;
        g_stageRBCap = bytes;
    }
    g_dx11.context->CopyResource(g_stageRB, src);
    g_dx11.context->Flush();
    D3D11_MAPPED_SUBRESOURCE m{};
    for (int spin = 0; spin < 2000; spin++) {
        if (SUCCEEDED(g_dx11.context->Map(g_stageRB, 0,
                                          D3D11_MAP_READ, 0, &m))) {
            memcpy(out, m.pData, bytes);
            g_dx11.context->Unmap(g_stageRB, 0);
            return true;
        }
        Sleep(0);
    }
    return false;
}

// ---- CPU参考三角形细分(与cs_mesh_cut.hlsl算法逐位同构) ----
// v[8]每顶点8float; 输出该三角形在cell(planes, planeCount)内的子三角
// 顶点流(8float/顶点, 扇形展开); 返回追加顶点数
int clipTriRef(const float* src /*triCount*3*8f 中的本三角3*8f*/,
               const float planes[][4], int planeCount,
               std::vector<float>& out) {
    float P[12][4];   // (x,y,z,u)
    float Q[12][4];   // (v,nx,ny,nz)
    int np = 3;
    for (int k = 0; k < 3; k++) {
        const float* v8 = src + k * 8;
        P[k][0] = v8[0]; P[k][1] = v8[1]; P[k][2] = v8[2]; P[k][3] = v8[3];
        Q[k][0] = v8[4]; Q[k][1] = v8[5]; Q[k][2] = v8[6]; Q[k][3] = v8[7];
    }
    const float eps = 1e-4f;
    for (int pi = 0; pi < planeCount && np >= 3; pi++) {
        const float nx = planes[pi][0], ny = planes[pi][1],
                    nz = planes[pi][2], d = planes[pi][3];
        float ds[12];
        int ss[12];
        bool anyIn = false, anyOut = false;
        for (int i = 0; i < np; i++) {
            ds[i] = P[i][0] * nx + P[i][1] * ny + P[i][2] * nz - d;
            ss[i] = (ds[i] > eps) ? 1 : ((ds[i] < -eps) ? -1 : 0);
            if (ss[i] == 0) {
                P[i][0] -= ds[i] * nx; P[i][1] -= ds[i] * ny;
                P[i][2] -= ds[i] * nz;
                ds[i] = 0.0f;
            }
            if (ss[i] <= 0) anyIn = true; else anyOut = true;
        }
        if (!anyOut) continue;
        if (!anyIn) { np = 0; break; }
        float P2[12][4], Q2[12][4];
        int n2 = 0;
        for (int e = 0; e < np; e++) {
            const int cur = e, nxt = (e + 1 == np) ? 0 : (e + 1);
            const bool cin = ss[cur] <= 0, nin = ss[nxt] <= 0;
            if (cin != nin) {
                const float t = ds[cur] / (ds[cur] - ds[nxt]);
                float ip[4], iq[4];
                for (int c = 0; c < 4; c++) {
                    ip[c] = P[cur][c] + (P[nxt][c] - P[cur][c]) * t;
                    iq[c] = Q[cur][c] + (Q[nxt][c] - Q[cur][c]) * t;
                }
                const float dr = ip[0] * nx + ip[1] * ny + ip[2] * nz - d;
                ip[0] -= dr * nx; ip[1] -= dr * ny; ip[2] -= dr * nz;
                memcpy(P2[n2], ip, 16); memcpy(Q2[n2], iq, 16);
                n2++;
            }
            if (nin) {
                memcpy(P2[n2], P[nxt], 16);
                memcpy(Q2[n2], Q[nxt], 16);
                n2++;
            }
        }
        np = n2;
        memcpy(P, P2, sizeof(P));
        memcpy(Q, Q2, sizeof(Q));
    }
    if (np < 3) return 0;
    int nOut = 0;
    for (int t2 = 0; t2 + 2 < np; t2++) {
        const int idx[3] = {0, t2 + 1, t2 + 2};
        for (int k = 0; k < 3; k++) {
            const int i = idx[k];
            out.push_back(P[i][0]); out.push_back(P[i][1]);
            out.push_back(P[i][2]); out.push_back(P[i][3]);
            out.push_back(Q[i][0]); out.push_back(Q[i][1]);
            out.push_back(Q[i][2]); out.push_back(Q[i][3]);
            nOut++;
        }
    }
    return nOut;
}

// 三角形面积和(顶点流8f/顶点, 3顶点一三角)
double triAreaSum(const std::vector<float>& v) {
    double s = 0;
    for (size_t i = 0; i + 23 < v.size(); i += 24) {
        const float* a = &v[i];
        const float* b = &v[i + 8];
        const float* c = &v[i + 16];
        const double e1x = b[0] - a[0], e1y = b[1] - a[1], e1z = b[2] - a[2];
        const double e2x = c[0] - a[0], e2y = c[1] - a[1], e2z = c[2] - a[2];
        const double cx = e1y * e2z - e1z * e2y;
        const double cy = e1z * e2x - e1x * e2z;
        const double cz = e1x * e2y - e1y * e2x;
        s += 0.5 * sqrt(cx * cx + cy * cy + cz * cz);
    }
    return s;
}

// 顶点流统计指纹(序无关): count+面积+每分量均值/E² — GPU/CPU结果比对用
// (多重集逐项匹配在fp32舍入边界格上有假阴性; 统计指纹+count+面积三重
// 约束在数千顶点尺度上对任何置换/篡改均指数敏感)
struct VertStats {
    size_t count = 0;
    double area = 0;
    double mean[8] = {};
    double meanSq[8] = {};
};
VertStats vertStats(const std::vector<float>& v) {
    VertStats s;
    s.area = triAreaSum(v);
    s.count = v.size() / 8;
    if (!s.count) return s;
    for (size_t i = 0; i < s.count; i++)
        for (int c = 0; c < 8; c++) {
            const double x = v[i * 8 + c];
            s.mean[c] += x;
            s.meanSq[c] += x * x;
        }
    for (int c = 0; c < 8; c++) {
        s.mean[c] /= (double)s.count;
        s.meanSq[c] /= (double)s.count;
    }
    return s;
}
bool vertStatsEq(const VertStats& a, const VertStats& b, double rel) {
    if (a.count != b.count) return false;
    const double sA = a.area + 1e-9, sB = b.area + 1e-9;
    if (fabs(a.area - b.area) > rel * 0.5 * (sA + sB)) return false;
    for (int c = 0; c < 8; c++) {
        const double mA = fabs(a.mean[c]) + 1e-6, mB = fabs(b.mean[c]) + 1e-6;
        if (fabs(a.mean[c] - b.mean[c]) > rel * 0.5 * (mA + mB)) return false;
        const double qA = a.meanSq[c] + 1e-6, qB = b.meanSq[c] + 1e-6;
        if (fabs(a.meanSq[c] - b.meanSq[c]) > rel * 0.5 * (qA + qB))
            return false;
    }
    return true;
}

} // namespace

// ============================================================================
// 公开API
// ============================================================================

bool init() {
    if (g_st.ready) return true;
    if (!g_dx11.device || !g_dx11.context) return false;
    std::string src;
    if (!shaderMgr::getSourceCopy("hlsl/particle/cs_mesh_cut.hlsl",
                                  "meshcut", src)) {
        dbgPrint("[meshcut] shader source missing\n");
        return false;
    }
    // 编译: 主线程同步(启动期/磁盘缓存HIT) → 失败则后台线程纯D3DCompile
    // 产blob(#2217/#2228铁律: 帧循环活后主线程缓存miss被闸拒绝; bg只编译
    // 零设备调用), 主线程等待后Create*(blob→CS毫秒级一次性)
    ID3DBlob* blob = nullptr;
    if (!dx11CompileShader(src.c_str(), "main", "cs_5_0", &blob) || !blob) {
        struct BgJob {
            std::string src;
            ID3DBlob* blob = nullptr;
            std::atomic<bool> done{false};
        } bg;
        bg.src = src;
        dx11RunCompileThread([&bg]() {
            ID3DBlob* b = nullptr;
            if (dx11CompileShader(bg.src.c_str(), "main", "cs_5_0", &b) && b)
                bg.blob = b;
            bg.done = true;
        });
        for (int i = 0; i < 6000 && !bg.done.load(); i++) Sleep(2);
        blob = bg.blob;
        if (!blob) {
            dbgPrint("[meshcut] compile fail: %s\n", dx11LastShaderError());
            return false;
        }
        dbgPrint("[meshcut] compiled via bg thread (main gate #2228)\n");
    }
    const HRESULT hr =
        g_dx11.device->CreateComputeShader(blob->GetBufferPointer(),
                                           blob->GetBufferSize(), nullptr,
                                           &g_st.cs);
    blob->Release();
    if (FAILED(hr) || !g_st.cs) {
        dbgPrint("[meshcut] CreateComputeShader hr=0x%08lX\n", (unsigned long)hr);
        return false;
    }
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = 16;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (FAILED(g_dx11.device->CreateBuffer(&bd, nullptr, &g_st.cb))) {
        dbgPrint("[meshcut] cb create fail\n");
        g_st.cs->Release(); g_st.cs = nullptr;
        return false;
    }
    if (!ensureFloat4Buf(g_st.planes,
                         (UINT)kMaxCells * kMaxPlanesPerCell,
                         false, true, nullptr)) {
        dbgPrint("[meshcut] planes buf fail\n");
        g_st.cs->Release(); g_st.cs = nullptr;
        g_st.cb->Release(); g_st.cb = nullptr;
        return false;
    }
    g_st.ready = true;
    dbgPrint("[meshcut] init ok (cs_mesh_cut)\n");
    return true;
}

void shutdown() {
    if (g_st.cs) { g_st.cs->Release(); g_st.cs = nullptr; }
    if (g_st.cb) { g_st.cb->Release(); g_st.cb = nullptr; }
    g_st.src.release();
    g_st.out.release();
    g_st.counts.release();
    g_st.planes.release();
    if (g_stageRB) { g_stageRB->Release(); g_stageRB = nullptr; }
    g_stageRBCap = 0;
    g_st.ready = false;
    g_st.srcTriCount = 0;
    g_st.outCapVerts = 0;
    g_st.lastCounts.clear();
}

bool ready() { return g_st.ready; }

bool setSource(const float* verts, int triCount) {
    if (!g_st.ready || !verts || triCount <= 0) return false;
    g_st.src.release();
    if (!ensureFloat4Buf(g_st.src, (UINT)triCount * 3 * 2, false, true, verts))
        return false;
    g_st.srcTriCount = triCount;
    return true;
}

bool cut(const CutCell* cells, int cellCount) {
    if (!g_st.ready || !cells || cellCount <= 0 || cellCount > kMaxCells)
        return false;
    if (g_st.srcTriCount <= 0 || !g_st.src.buf || !g_st.src.srv) return false;
    auto* ctx = g_dx11.context;

    // planes重传(DEFAULT+UpdateSubresource; 未用槽=(0,0,1,1e30)恒保留)
    float pf[(size_t)kMaxCells * kMaxPlanesPerCell * 4];
    for (int c = 0; c < kMaxCells; c++) {
        for (int pi = 0; pi < kMaxPlanesPerCell; pi++) {
            float* p = pf + ((size_t)c * kMaxPlanesPerCell + pi) * 4;
            if (c < cellCount && pi < cells[c].planeCount) {
                memcpy(p, cells[c].planes[pi], 16);
            } else {
                p[0] = 0; p[1] = 0; p[2] = 1; p[3] = 1e30f;
            }
        }
    }
    ctx->UpdateSubresource(g_st.planes.buf, 0, nullptr, pf, 0, 0);

    // 输出缓冲按需重建: cellCount × (srcTriCount*27)顶点 × 2 float4
    const int capVerts = g_st.srcTriCount * 27;
    const UINT outF4 = (UINT)cellCount * capVerts * 2;
    if (!g_st.out.buf || !g_st.out.uav || !g_st.out.srv
        || g_st.outCapVerts != capVerts || g_st.lastCells != cellCount) {
        g_st.out.release();
        if (!ensureFloat4Buf(g_st.out, outF4, true, true, nullptr))
            return false;
        g_st.outCapVerts = capVerts;
        g_st.lastCells = cellCount;
    }

    // counts: 重建(零初始化)或清零
    const int zeros[kMaxCells] = {};
    if (!g_st.counts.buf || !g_st.counts.uav) {
        if (!ensureIntUavBuf(g_st.counts, kMaxCells, zeros)) return false;
    } else {
        ctx->UpdateSubresource(g_st.counts.buf, 0, nullptr, zeros, 0, 0);
    }
    g_st.lastCounts.assign(cellCount, -1);

    // cb + 绑定 + dispatch
    struct { int a, b, c; float e; } cbData = {g_st.srcTriCount, cellCount,
                                               capVerts, 1e-4f};
    ctx->UpdateSubresource(g_st.cb, 0, nullptr, &cbData, 0, 0);
    ID3D11ShaderResourceView* srvs[2] = {g_st.src.srv, g_st.planes.srv};
    ctx->CSSetShaderResources(0, 2, srvs);
    ID3D11UnorderedAccessView* uavs[2] = {g_st.out.uav, g_st.counts.uav};
    ctx->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
    ctx->CSSetConstantBuffers(0, 1, &g_st.cb);
    ctx->CSSetShader(g_st.cs, nullptr, 0);
    ctx->Dispatch((UINT)((g_st.srcTriCount + 63) / 64), (UINT)cellCount, 1);
    // 解绑(UAV留绑会阻塞后续SRV同槽绑定)
    ID3D11UnorderedAccessView* nullUav[2] = {};
    ctx->CSSetUnorderedAccessViews(0, 2, nullUav, nullptr);
    ID3D11ShaderResourceView* nullSrv[2] = {};
    ctx->CSSetShaderResources(0, 2, nullSrv);
    ID3D11Buffer* nullCb = nullptr;
    ctx->CSSetConstantBuffers(0, 1, &nullCb);
    ctx->CSSetShader(nullptr, nullptr, 0);
    return true;
}

bool readbackCounts(int* outCounts, int cellCount) {
    // counts缓冲固定kMaxCells×4B — CopyResource要求尺寸全匹配:
    // staging恒按全量64B建(按请求字节数建=20B vs 源64B静默失败读全零,
    // TestB根因), Map后仅交回cellCount槽
    if (!g_st.counts.buf || cellCount <= 0 || cellCount > kMaxCells)
        return false;
    int all[kMaxCells];
    if (!readbackStruct(g_st.counts.buf, kMaxCells * 4, all)) return false;
    memcpy(outCounts, all, (size_t)cellCount * 4);
    const int n = std::min<int>(cellCount, (int)g_st.lastCounts.size());
    for (int i = 0; i < n; i++) g_st.lastCounts[i] = all[i];
    return true;
}

CellRegion cellRegion(int cell) {
    CellRegion r{-1, -1};
    if (cell < 0 || cell >= (int)g_st.lastCounts.size()) return r;
    r.vertBase = cell * g_st.outCapVerts;
    r.vertCount = g_st.lastCounts[cell];
    return r;
}

ID3D11ShaderResourceView* resultSrv() { return g_st.out.srv; }
ID3D11Buffer* countsBuf() { return g_st.counts.buf; }

// (refine3 项18f) 按需 compact: 释放 cut() 产出的大 out 缓冲
// (cellCount×(srcTriCount×27)×2 float4, 大网格×多cell可达数十~上百MB,
// 容量不变不复原=结果用完仍常驻)。counts 小缓冲(kMaxCells×4B)保留。
// 结果已被消费方读取(readbackCell/renderSrv)后调用; 下次 cut() 自动重建。
void compactOutput() {
    if (!g_st.out.buf && !g_st.out.uav && !g_st.out.srv) {
        g_st.outCapVerts = 0;
        g_st.lastCells = 0;
        g_st.lastCounts.clear();
        return;
    }
    g_st.out.release();
    g_st.outCapVerts = 0;
    g_st.lastCells = 0;
    g_st.lastCounts.clear();
}

bool readbackCell(int cell, float* outVerts8f, int capVerts) {
    static ID3D11Buffer* stageCell = nullptr;   // 区拷staging(尺寸精确匹配)
    static UINT stageCellBytes = 0;
    if (!g_st.out.buf || cell < 0 || cell >= g_st.lastCells) return false;
    const int n = (g_st.lastCounts[cell] >= 0)
                      ? g_st.lastCounts[cell] : g_st.outCapVerts;
    const int nv = (n < capVerts) ? n : capVerts;
    if (nv <= 0) return true;
    const UINT bytes = (UINT)nv * 2 * 16;
    if (!stageCell || stageCellBytes != bytes) {
        if (stageCell) { stageCell->Release(); stageCell = nullptr; }
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = bytes;
        bd.Usage = D3D11_USAGE_STAGING;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(g_dx11.device->CreateBuffer(&bd, nullptr, &stageCell)))
            return false;
        stageCellBytes = bytes;
    }
    // CopySubresourceRegion区拷(D3D11_BOX对缓冲=字节单位!)
    D3D11_BOX box{};
    box.left = (UINT)((size_t)cell * g_st.outCapVerts * 2 * 16);
    box.right = box.left + (UINT)((size_t)nv * 2 * 16);
    box.back = 1; box.bottom = 1;   // 深高1 = 1D
    g_dx11.context->CopySubresourceRegion(stageCell, 0, 0, 0, 0,
                                          g_st.out.buf, 0, &box);
    g_dx11.context->Flush();
    D3D11_MAPPED_SUBRESOURCE m{};
    for (int spin = 0; spin < 2000; spin++) {
        if (SUCCEEDED(g_dx11.context->Map(stageCell, 0, D3D11_MAP_READ, 0,
                                          &m))) {
            memcpy(outVerts8f, m.pData, (size_t)nv * 32);
            g_dx11.context->Unmap(stageCell, 0);
            return true;
        }
        Sleep(0);
    }
    return false;
}
// ============================================================================
// selfTest — 自测+基准(FCC_MESH_CUT_TEST=1)
// A) 单平面2-cell互斥对: 面积守恒(解析不变量, 与实现无关)
// B) 5-cell Voronoi: GPU vs CPU参考(clipTriRef)逐cell统计指纹比对
// C) 基准: 5000面单刀×200次(timestamp对/单disjoint窗取中位) vs 0.030ms
// (refine3 项18f) 出口统一 compactOutput: wrapper 收敛所有返回路径,
// 防大 out 缓冲(多cell×大网格数十MB)测试后常驻。
// ============================================================================
static bool selfTestImpl();   // 前置声明(实现体在下)

bool selfTest() {
    bool ok = selfTestImpl();
    compactOutput();   // 全部退出路径统一释放(结果已回读完毕)
    return ok;
}

static bool selfTestImpl() {
    if (!init()) { dbgPrint("MESHCUT FAIL init\n"); return false; }
    auto* ctx = g_dx11.context;

    // --- 5000面UV球(50×50×2): r=1, uv=网格参数, normal=pos ---
    const int NU = 50, NV = 50, nTri = NU * NV * 2;
    std::vector<float> sphere;
    sphere.reserve((size_t)nTri * 24);
    auto pushV = [&](float u, float v) {
        const float th = u * 6.2831853f, ph = v * kPi;
        const float x = sinf(ph) * cosf(th);
        const float y = cosf(ph);
        const float z = sinf(ph) * sinf(th);
        const float vv[8] = {x, y, z, u, v, x, y, z};
        sphere.insert(sphere.end(), vv, vv + 8);
    };
    for (int j = 0; j < NV; j++)
        for (int i = 0; i < NU; i++) {
            const float u0 = i / (float)NU, u1 = (i + 1) / (float)NU;
            const float v0 = j / (float)NV, v1 = (j + 1) / (float)NV;
            pushV(u0, v0); pushV(u1, v0); pushV(u1, v1);
            pushV(u0, v0); pushV(u1, v1); pushV(u0, v1);
        }
    if (!setSource(sphere.data(), nTri)) {
        dbgPrint("MESHCUT FAIL setSource\n");
        return false;
    }
    const double totalArea = triAreaSum(sphere);
    bool ok = true;

    // ===== A. 单平面2-cell互斥对: 面积守恒 =====
    {
        const float n[3] = {0.31623f, -0.44721f, 0.83666f};
        const float d = 0.123f;
        CutCell cc[2];
        cc[0].planes[0][0] = n[0]; cc[0].planes[0][1] = n[1];
        cc[0].planes[0][2] = n[2]; cc[0].planes[0][3] = d;
        cc[0].planeCount = 1;
        cc[1].planes[0][0] = -n[0]; cc[1].planes[0][1] = -n[1];
        cc[1].planes[0][2] = -n[2]; cc[1].planes[0][3] = -d;
        cc[1].planeCount = 1;
        if (!cut(cc, 2)) { dbgPrint("MESHCUT FAIL cut A\n"); return false; }
        int cnt16[kMaxCells] = {};
        if (!readbackCounts(cnt16, kMaxCells)) {
            dbgPrint("MESHCUT FAIL counts A\n");
            return false;
        }
        int cnt[2] = {cnt16[0], cnt16[1]};
        std::vector<float> va((size_t)cnt[0] * 8), vb((size_t)cnt[1] * 8);
        if (!readbackCell(0, va.data(), cnt[0])
            || !readbackCell(1, vb.data(), cnt[1])) {
            dbgPrint("MESHCUT FAIL readback A\n");
            return false;
        }
        const double sum = triAreaSum(va) + triAreaSum(vb);
        const double rel = fabs(sum - totalArea) / totalArea;
        const bool pass = rel < 1e-3 && cnt[0] > 0 && cnt[1] > 0;
        dbgPrint("MESHCUT A conservation: A+B=%.5f total=%.5f rel=%.2e "
                 "verts=%d/%d %s\n",
                 sum, totalArea, rel, cnt[0], cnt[1],
                 pass ? "PASS" : "FAIL");
        ok = ok && pass;
    }

    // ===== B. 5-cell Voronoi: GPU vs CPU参考 =====
    {
        constexpr int NC = 5;
        uint32_t sd = 20261107u;
        auto rnd = [&sd]() {
            sd = sd * 1664525u + 1013904223u;
            return (sd >> 8) / 16777216.0f;
        };
        float sx[NC], sy[NC], sz[NC];
        for (int k = 0; k < NC; k++) {
            for (;;) {
                const float x = rnd() * 2 - 1, y = rnd() * 2 - 1,
                            z = rnd() * 2 - 1;
                if (x * x + y * y + z * z < 0.6f) {
                    sx[k] = x; sy[k] = y; sz[k] = z;
                    break;
                }
            }
        }
        CutCell cc[NC];
        for (int k = 0; k < NC; k++) {
            int pc = 0;
            for (int j = 0; j < NC; j++) {
                if (j == k) continue;
                float vx = sx[j] - sx[k], vy = sy[j] - sy[k],
                      vz = sz[j] - sz[k];
                const float L = sqrtf(vx * vx + vy * vy + vz * vz) + 1e-9f;
                vx /= L; vy /= L; vz /= L;
                cc[k].planes[pc][0] = vx;
                cc[k].planes[pc][1] = vy;
                cc[k].planes[pc][2] = vz;
                cc[k].planes[pc][3] = vx * (sx[j] + sx[k]) * 0.5f
                                    + vy * (sy[j] + sy[k]) * 0.5f
                                    + vz * (sz[j] + sz[k]) * 0.5f;
                pc++;
            }
            cc[k].planeCount = pc;
        }
        if (!cut(cc, NC)) { dbgPrint("MESHCUT FAIL cut B\n"); return false; }
        int cnt[NC] = {};
        if (!readbackCounts(cnt, NC)) {
            dbgPrint("MESHCUT FAIL counts B\n");
            return false;
        }
        std::vector<float> ref[NC];
        for (int t = 0; t < nTri; t++)
            for (int k = 0; k < NC; k++)
                clipTriRef(&sphere[(size_t)t * 24], cc[k].planes,
                           cc[k].planeCount, ref[k]);
        bool pass = true;
        for (int k = 0; k < NC; k++) {
            std::vector<float> gpu((size_t)cnt[k] * 8);
            if (!readbackCell(k, gpu.data(), cnt[k])) {
                dbgPrint("MESHCUT FAIL readback B%d\n", k);
                return false;
            }
            const bool eq = vertStatsEq(vertStats(gpu),
                                        vertStats(ref[k]), 2e-3);
            if (!eq) pass = false;
            dbgPrint("MESHCUT B cell%d: gpu=%d ref=%d verts %s\n", k,
                     cnt[k], (int)(ref[k].size() / 8),
                     eq ? "PASS" : "FAIL");
        }
        ok = ok && pass;
    }

    // ===== C. 基准: 5000面 单刀 / 6-cell 各×200(timestamp对) =====
    auto benchN = [&](int cellCount, double* outMed, double* outMin,
                      double* outMax) -> bool {
        CutCell cc;
        cc.planes[0][0] = 0.26726f;
        cc.planes[0][1] = 0.53452f;
        cc.planes[0][2] = 0.80178f;
        cc.planes[0][3] = 0.0f;
        cc.planeCount = 1;
        if (!cut(&cc, 1)) return false;   // 借cut()完成缓冲重建+cb+planes
        ID3D11ShaderResourceView* srvs[2] = {g_st.src.srv,
                                             g_st.planes.srv};
        ctx->CSSetShaderResources(0, 2, srvs);
        ID3D11UnorderedAccessView* uavs[2] = {g_st.out.uav,
                                              g_st.counts.uav};
        ctx->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
        ctx->CSSetConstantBuffers(0, 1, &g_st.cb);
        ctx->CSSetShader(g_st.cs, nullptr, 0);

        const int reps = 200;
        ID3D11Query* qDis = nullptr;
        std::vector<ID3D11Query*> qT((size_t)reps * 2, nullptr);
        D3D11_QUERY_DESC qd{};
        qd.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;
        if (FAILED(g_dx11.device->CreateQuery(&qd, &qDis))) return false;
        D3D11_QUERY_DESC qt{};
        qt.Query = D3D11_QUERY_TIMESTAMP;
        for (auto& q : qT)
            if (FAILED(g_dx11.device->CreateQuery(&qt, &q))) {
                qDis->Release();
                for (auto& w : qT) if (w) w->Release();
                return false;
            }
        const int zeros[kMaxCells] = {};
        const UINT gx = (UINT)((g_st.srcTriCount + 63) / 64);
        ctx->Begin(qDis);
        for (int r = 0; r < reps; r++) {
            if (r > 0)   // 每对之间清零(位于上一对End之后, 不计入耗时)
                ctx->UpdateSubresource(g_st.counts.buf, 0, nullptr, zeros,
                                       0, 0);
            ctx->End(qT[(size_t)r * 2]);
            ctx->Dispatch(gx, (UINT)cellCount, 1);
            ctx->End(qT[(size_t)r * 2 + 1]);
        }
        ctx->End(qDis);
        // 清CS绑定
        ID3D11UnorderedAccessView* nU[2] = {};
        ctx->CSSetUnorderedAccessViews(0, 2, nU, nullptr);
        ID3D11ShaderResourceView* nS[2] = {};
        ctx->CSSetShaderResources(0, 2, nS);
        ID3D11Buffer* nCb = nullptr;
        ctx->CSSetConstantBuffers(0, 1, &nCb);
        ctx->CSSetShader(nullptr, nullptr, 0);
        ctx->Flush();

        // 收割(生产gpuDbg同款语义: End后隔一段时间再GetData — NVIDIA对
        // 刚结束的disjoint窗存在Frequency未填充竞态, 立即GetData=0)
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
        bool got = false;
        Sleep(50);
        for (int spin = 0; spin < 600 && !got; spin++) {
            got = SUCCEEDED(ctx->GetData(qDis, &dj, sizeof(dj), 0));
            if (!got) Sleep(5);
        }
        if (got && dj.Frequency == 0) {   // freq竞态: 隔10ms再拉一次
            for (int spin = 0; spin < 100; spin++) {
                Sleep(10);
                dj.Frequency = 0;
                got = SUCCEEDED(ctx->GetData(qDis, &dj, sizeof(dj), 0));
                if (got && dj.Frequency) break;
            }
        }
        bool rok = got && !dj.Disjoint && dj.Frequency > 0;
        if (!rok)
            dbgPrint("MESHCUT bench query: got=%d disjoint=%d freq=%llu\n",
                     (int)got, (int)dj.Disjoint,
                     (unsigned long long)dj.Frequency);
        std::vector<double> ms;
        if (rok) {
            UINT64 t0 = 0, t1 = 0;
            for (int r = 0; r < reps && rok; r++) {
                bool g0 = false, g1 = false;
                for (int spin = 0; spin < 600 && !(g0 && g1); spin++) {
                    if (!g0) g0 = SUCCEEDED(ctx->GetData(
                        qT[(size_t)r * 2], &t0, sizeof(t0), 0));
                    if (!g1) g1 = SUCCEEDED(ctx->GetData(
                        qT[(size_t)r * 2 + 1], &t1, sizeof(t1), 0));
                    if (!(g0 && g1)) Sleep(5);
                }
                if (g0 && g1 && t1 >= t0)
                    ms.push_back((double)(t1 - t0) * 1000.0
                                 / (double)dj.Frequency);
                else {
                    rok = false;
                    dbgPrint("MESHCUT bench pair%d bad: g0=%d g1=%d "
                             "t0=%llu t1=%llu\n",
                             r, (int)g0, (int)g1,
                             (unsigned long long)t0,
                             (unsigned long long)t1);
                }
            }
        }
        qDis->Release();
        for (auto& q : qT) q->Release();
        if (!rok || ms.size() < (size_t)reps / 2) return false;
        std::sort(ms.begin(), ms.end());
        *outMed = ms[ms.size() / 2];
        *outMin = ms.front();
        *outMax = ms.back();
        return true;
    };
    {
        double med = 0, mn = 0, mx = 0;
        if (!benchN(1, &med, &mn, &mx)) {
            dbgPrint("MESHCUT FAIL bench1\n");
            return false;
        }
        const bool pass = med <= 0.030;
        dbgPrint("MESHCUT BENCH 5000tris x1cut : med=%.4fms min=%.4f "
                 "max=%.4f (budget 0.030ms) %s\n",
                 med, mn, mx, pass ? "PASS" : "FAIL");
        ok = ok && pass;
        if (!benchN(6, &med, &mn, &mx)) {
            dbgPrint("MESHCUT FAIL bench6\n");
            return false;
        }
        dbgPrint("MESHCUT BENCH 5000tris x6cells: med=%.4fms min=%.4f "
                 "max=%.4f (参考, 无预算线)\n",
                 med, mn, mx);
    }
    dbgPrint("MESHCUT %s\n", ok ? "ALL PASS" : "FAIL");
    return ok;
}


} // namespace meshcut
} // namespace particles
