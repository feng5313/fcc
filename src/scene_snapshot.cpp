// ============================================================================
// 统一场景快照服务 (#2563 优化②) — 实现, 接口协议见 scene_snapshot.h
// ============================================================================
#include "scene_snapshot.h"

#include "dx11_context.h"
#include "log.h"     // (#2569) dbgPrint — 漏标探测警告输出
#include <cstdlib>   // (#2948 临时诊断) getenv
#include <cstdio>    // (#2948 临时诊断) snprintf
#include <cmath>     // (#2948 临时诊断) fabs

namespace scenesnap {

namespace {

ID3D11Texture2D*          s_tex     = nullptr; // 共享快照 (SRV only)
ID3D11ShaderResourceView* s_srv     = nullptr;
int                       s_w       = 0;
int                       s_h       = 0;
DXGI_FORMAT               s_fmt     = DXGI_FORMAT_B8G8R8A8_UNORM;
bool                      s_synced  = false;   // 快照 == 主 RT 当前内容

// (#2569) 漏标探测计数 (渲染线程内, 无锁): 两次消费(srv/srvRegion)之间
// 的"实际写次数" vs "dirty 声明次数"。writes>declares = 有写点漏标 →
// 消费时警告一次。dirtyAll 时清零 (全屏失效=对既往一切写的兜底声明)。
int         s_dbgWrites   = 0;
int         s_dbgDeclares = 0;
const char* s_dbgLastTag  = "";
bool        s_dbgWarned   = false;   // 本消费间隔内已报过(防刷屏)

void dbgConsumeCheck() {
    if (s_dbgWrites > s_dbgDeclares && !s_dbgWarned) {
        s_dbgWarned = true;
        dbgPrint("[scenesnap] ⚠ 漏标检测: 消费前存在未声明的主RT写 "
                 "(writes=%d declared=%d last=%s) — 某写点缺 dirty() 声明, "
                 "快照消费者将读到旧内容(残影/滞后一帧), 请补 dirty/note\n",
                 s_dbgWrites, s_dbgDeclares, s_dbgLastTag);
    }
    s_dbgWrites = 0;
    s_dbgDeclares = 0;
    s_dbgWarned = false;
}

// clamp box 到 RT 内; 相交为空返回 false
bool clampBox(const int* box, D3D11_BOX* out) {
    if (!box) return false;
    int x0 = box[0] < 0 ? 0 : box[0];
    int y0 = box[1] < 0 ? 0 : box[1];
    int x1 = box[2] > s_w ? s_w : box[2];
    int y1 = box[3] > s_h ? s_h : box[3];
    if (x1 <= x0 || y1 <= y0) return false;
    out->left = (UINT)x0;  out->top = (UINT)y0;
    out->right = (UINT)x1; out->bottom = (UINT)y1;
    out->front = 0;        out->back = 1;
    return true;
}

// 取拷贝源 (主 RT): g_dx11.sceneTex 优先, 回退 backbuffer (调用方 Release)。
// 与各模块原 captureScene 的源选择一致。返回 nullptr = 不可用。
ID3D11Texture2D* acquireSrc(int* srcW, int* srcH) {
    if (g_dx11.sceneTex) {
        D3D11_TEXTURE2D_DESC d = {};
        g_dx11.sceneTex->GetDesc(&d);
        *srcW = (int)d.Width;
        *srcH = (int)d.Height;
        return g_dx11.sceneTex; // 引用归 g_dx11, 不加不减
    }
    if (!g_dx11.swapChain) return nullptr;
    ID3D11Texture2D* bb = nullptr;
    if (FAILED(g_dx11.swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D),
                                           (void**)&bb)) || !bb)
        return nullptr;
    D3D11_TEXTURE2D_DESC d = {};
    bb->GetDesc(&d);
    *srcW = (int)d.Width;
    *srcH = (int)d.Height;
    return bb; // 调用方 Release
}

// (重)建快照纹理 (与主 RT 同尺寸/格式, SRV only — 纯读快照,
// CopyResource 目标无需 bind flag)。失败返回 false (纹理置空)。
// (#2564) 格式跟源 desc: 主 sceneTex 升 R16G16B16A16_FLOAT 后快照族
// 同步升 (跨格式 CopyResource 非法); 语义随源 (显示空间/线性光)。
bool ensure(ID3D11Texture2D* src, int w, int h) {
    DXGI_FORMAT fmt = DXGI_FORMAT_B8G8R8A8_UNORM;   // 回退源=backbuffer 保持现格式
    if (src) {
        D3D11_TEXTURE2D_DESC sd = {};
        src->GetDesc(&sd);
        fmt = sd.Format;
    }
    if (s_tex && s_w == w && s_h == h && s_fmt == fmt) return true;
    SAFE_RELEASE(s_srv);
    SAFE_RELEASE(s_tex);
    s_w = w; s_h = h;
    s_fmt = fmt;
    s_synced = false;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = (UINT)w;
    td.Height = (UINT)h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = fmt;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (!g_dx11.device ||
        FAILED(g_dx11.device->CreateTexture2D(&td, nullptr, &s_tex)))
        return false;
    g_dx11.device->CreateShaderResourceView(s_tex, nullptr, &s_srv);
    return s_srv != nullptr;
}

// 拷贝: box=nullptr 全屏 CopyResource; 否则 CopySubresourceRegion。
// owned=src 是否为临时引用 (backbuffer) — 无论成败由本函数统一释放。
bool copyFrom(ID3D11Texture2D* src, bool owned, const int* box) {
    if (!src || !s_tex || !g_dx11.context) {
        if (owned && src) src->Release();
        return false;
    }
    if (box) {
        D3D11_BOX reg = {};
        if (!clampBox(box, &reg)) { if (owned) src->Release(); return true; }
        g_dx11.context->CopySubresourceRegion(
            s_tex, 0, reg.left, reg.top, 0, src, 0, &reg);
    } else {
        g_dx11.context->CopyResource(s_tex, src);
    }
    if (owned) src->Release();
    return true;
}

// ── (#2948 临时诊断) FCC_ALPHA_PROBE=1: 主RT alpha 抽样日志 ──────────────
// 每个快照取源点抽样主RT alpha 统计, 定位把场景写成全屏透明(alpha=0 →
// DComp PREMULTIPLIED 加性透出桌面)的写点。节流: 每30次调用采1次。
ID3D11Texture2D* apStag = nullptr;
int apCalls = 0;

float apHalf(unsigned short h) {
    unsigned int exp = (h >> 10) & 0x1F, man = h & 0x3FF;
    float v;
    if (exp == 0) v = (float)man * 6.103515625e-5f;
    else if (exp == 31) v = man ? NAN : 1e30f;
    else {
        union { unsigned int i; float f; } u;
        u.i = ((exp + 112u) << 23) | (man << 13);
        v = u.f;
    }
    return (h & 0x8000u) ? -v : v;
}

bool apOn() {
    static const bool on = getenv("FCC_ALPHA_PROBE") != nullptr;
    return on;
}

// 抽样纹理 RGB+alpha 统计 (staging 回读中心 64x48 窗)。只在状态变化时打日志,
// 每站点每256次采样补一条心跳 — 覆盖整场会话且日志量可控。
struct ApSite { const char* name; double a = -1, r = -1; int n = 0; };
ApSite s_sites[24];
int s_siteN = 0;
ApSite* siteOf(const char* name) {
    for (int i = 0; i < s_siteN; i++) if (s_sites[i].name == name) return &s_sites[i];
    if (s_siteN < 24) { s_sites[s_siteN].name = name; return &s_sites[s_siteN++]; }
    return &s_sites[0];
}

void apSample(ID3D11Texture2D* src, const char* site, const int* box, int c) {
    D3D11_TEXTURE2D_DESC d = {};
    src->GetDesc(&d);
    const UINT W = 64, H = 48;
    const UINT x0 = (d.Width > W ? d.Width / 2 - W / 2 : 0);
    const UINT y0 = (d.Height > H ? d.Height / 2 - H / 2 : 0);
    D3D11_TEXTURE2D_DESC sd = {};
    sd.Width = W; sd.Height = H; sd.MipLevels = 1; sd.ArraySize = 1;
    sd.Format = d.Format; sd.SampleDesc.Count = 1;
    sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    bool same = apStag != nullptr;
    if (same) {
        D3D11_TEXTURE2D_DESC od = {};
        apStag->GetDesc(&od);
        same = (od.Width == W && od.Height == H && od.Format == sd.Format);
    }
    if (!same) {
        SAFE_RELEASE(apStag);
        if (FAILED(g_dx11.device->CreateTexture2D(&sd, nullptr, &apStag))) return;
    }
    // 拷贝前解绑管线: 源纹理若仍绑定为RT/SRV时 CopySubresourceRegion 会被驱动忽略
    // (读数变成陈旧/全零假象), 必须先摘掉再拷, 拷完原样恢复。
    ID3D11RenderTargetView* pRTV = nullptr;
    ID3D11DepthStencilView* pDSV = nullptr;
    g_dx11.context->OMGetRenderTargets(1, &pRTV, &pDSV);   // AddRef
    ID3D11ShaderResourceView* pSrv[4] = {};
    g_dx11.context->PSGetShaderResources(0, 4, pSrv);      // 无AddRef
    g_dx11.context->OMSetRenderTargets(0, nullptr, nullptr);
    ID3D11ShaderResourceView* nullSrv[4] = {nullptr, nullptr, nullptr, nullptr};
    g_dx11.context->PSSetShaderResources(0, 4, nullSrv);
    D3D11_BOX reg = {};
    reg.left = x0; reg.top = y0; reg.front = 0;
    reg.right = x0 + W; reg.bottom = y0 + H; reg.back = 1;
    g_dx11.context->CopySubresourceRegion(apStag, 0, 0, 0, 0, src, 0, &reg);
    D3D11_MAPPED_SUBRESOURCE mp = {};
    bool mapOk = SUCCEEDED(g_dx11.context->Map(apStag, 0, D3D11_MAP_READ, 0, &mp));
    g_dx11.context->OMSetRenderTargets(1, &pRTV, pDSV);
    g_dx11.context->PSSetShaderResources(0, 4, pSrv);
    if (pRTV) pRTV->Release();
    if (pDSV) pDSV->Release();
    if (!mapOk) return;
    double sa = 0, sr = 0, sgc = 0, sb = 0, mnA = 1e9, mxA = -1e9;
    int n = 0, zeroCnt = 0;
    double ca = 0, cr = 0, cgc = 0, cb = 0;
    for (uint32_t y = 0; y < H; y++) {
        const uint8_t* row = static_cast<const uint8_t*>(mp.pData) + (size_t)y * mp.RowPitch;
        for (uint32_t x = 0; x < W; x++) {
            float r, g, b, a;
            if (d.Format == DXGI_FORMAT_B8G8R8A8_UNORM ||
                d.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) {
                b = row[x * 4 + 0] / 255.0f; g = row[x * 4 + 1] / 255.0f;
                r = row[x * 4 + 2] / 255.0f; a = row[x * 4 + 3] / 255.0f;
            } else if (d.Format == DXGI_FORMAT_R8G8B8A8_UNORM ||
                       d.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) {
                r = row[x * 4 + 0] / 255.0f; g = row[x * 4 + 1] / 255.0f;
                b = row[x * 4 + 2] / 255.0f; a = row[x * 4 + 3] / 255.0f;
            } else if (d.Format == DXGI_FORMAT_R16G16B16A16_FLOAT) {
                r = apHalf(*reinterpret_cast<const unsigned short*>(row + x * 8 + 0));
                g = apHalf(*reinterpret_cast<const unsigned short*>(row + x * 8 + 2));
                b = apHalf(*reinterpret_cast<const unsigned short*>(row + x * 8 + 4));
                a = apHalf(*reinterpret_cast<const unsigned short*>(row + x * 8 + 6));
            } else if (d.Format == DXGI_FORMAT_R32G32B32A32_FLOAT) {
                const float* p = reinterpret_cast<const float*>(row) + x * 4;
                r = p[0]; g = p[1]; b = p[2]; a = p[3];
            } else if (d.Format == DXGI_FORMAT_R10G10B10A2_UNORM) {
                unsigned int v = reinterpret_cast<const unsigned int*>(row)[x];
                r = (float)((v >> 20) & 0x3FF) / 1023.0f;
                g = (float)((v >> 10) & 0x3FF) / 1023.0f;
                b = (float)(v & 0x3FF) / 1023.0f;
                a = (float)((v >> 30) & 3) / 3.0f;
            } else { r = g = b = a = -1.0f; }
            if (a < 0.0f || a != a || r != r) continue;
            sa += a; sr += r; sgc += g; sb += b;
            if (a < mnA) mnA = a;
            if (a > mxA) mxA = a;
            if (a < 0.05f) zeroCnt++;
            n++;
            if ((int)x == (int)W / 2 && (int)y == (int)H / 2) { ca = a; cr = r; cgc = g; cb = b; }
        }
    }
    g_dx11.context->Unmap(apStag, 0);
    ApSite* st = siteOf(site);
    bool changed = (st->a < 0 || fabs(sa / (n ? n : 1) - st->a) > 0.05 ||
                    fabs(sr / (n ? n : 1) - st->r) > 0.05);
    st->a = sa / (n ? n : 1); st->r = sr / (n ? n : 1); st->n++;
    if (!changed && (st->n % 256)) return;   // 稳定态仅心跳
    char bstr[48];
    if (box) snprintf(bstr, sizeof(bstr), "[%d,%d,%d,%d]", box[0], box[1], box[2], box[3]);
    else     snprintf(bstr, sizeof(bstr), "full");
    dbgPrint("[alpha2948] #%d %-11s%s fmt=%d %dx%d box=%s A=%.3f/%.3f/%.3f f0=%.3f "
             "RGB=(%.3f,%.3f,%.3f) cpx=(%.3f,%.3f,%.3f,%.3f) n=%d\n",
             c, site, changed ? "" : " [hb]", (int)d.Format, (int)d.Width, (int)d.Height, bstr,
             n ? sa / n : -1.0, n ? mnA : -1.0, n ? mxA : -1.0,
             n ? (double)zeroCnt / n : -1.0,
             n ? sr / n : -1.0, n ? sgc / n : -1.0, n ? sb / n : -1.0,
             ca, cr, cgc, cb, n);
}

void apProbe(const char* site, const int* box) {
    if (!apOn() || !g_dx11.device || !g_dx11.context) return;
    int c = apCalls++;
    if (c >= 60000 || (c % 3)) return;   // 3次采1次(覆盖全会话)
    int srcW = 0, srcH = 0;
    ID3D11Texture2D* src = acquireSrc(&srcW, &srcH);
    if (!src) return;
    const bool owned = (src != g_dx11.sceneTex);
    apSample(src, site, box, c);
    if (owned) src->Release();
}

int apCallsExt = 0;
void apProbeTex(ID3D11Resource* res, const char* site) {
    if (!apOn() || !g_dx11.device || !g_dx11.context || !res) return;
    int c = apCallsExt++;
    if (c >= 60000 || (c % 2)) return;   // 2次采1次
    ID3D11Texture2D* tex = nullptr;
    if (FAILED(res->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&tex)) || !tex) return;
    apSample(tex, site, nullptr, c);
    tex->Release();
}


} // namespace

bool dbgProbeEnabled() { return apOn(); }
void dbgProbeRes(ID3D11Resource* res, const char* site) { apProbeTex(res, site); }

void dirtyAll() {
    s_synced = false;
    // (#2569) 全屏失效 = 对既往一切写(含未声明)的兜底声明 → 探测计数清零
    s_dbgWrites = 0;
    s_dbgDeclares = 0;
    s_dbgWarned = false;
}

void dbgNoteMainRtWrite(const char* tag) {
    ++s_dbgWrites;
    s_dbgLastTag = tag ? tag : "?";
}

// (#2804) 帧内 dirty 声明域累积 — img3d pfx 回放帧按域恢复快照(替代整
// imgBox 重拷): 快照只在上帧特效写域(海面bbox/天空bbox/sway域...)偏离
// 底图, 恢复=对这些域重拷主RT; 其余域快照≡主RT(底图)零拷贝。
constexpr int kRecentDirtyN = 16;
int s_recentDirty[kRecentDirtyN][4] = {};
int s_recentDirtyN = 0;
bool s_recentDirtyAll = false;

void dirty(const int* box) {
    apProbe("dirty", box);   // (#2948 临时诊断) 取源时主RT alpha 抽样
    ++s_dbgDeclares;   // (#2569) 声明计数 (STALE 下无拷贝也是有效声明)
    // (#2804) 污染域累积 (dirtyAll 哨兵优先)
    if (!box) {
        s_recentDirtyAll = true;
    } else if (!s_recentDirtyAll && s_recentDirtyN < kRecentDirtyN) {
        s_recentDirty[s_recentDirtyN][0] = box[0];
        s_recentDirty[s_recentDirtyN][1] = box[1];
        s_recentDirty[s_recentDirtyN][2] = box[2];
        s_recentDirty[s_recentDirtyN][3] = box[3];
        ++s_recentDirtyN;
    } else if (!s_recentDirtyAll) {
        // 环满: 保守退化全屏哨兵 (8+域并集≈全图的场景下逐域恢复无增益)
        s_recentDirtyAll = true;
    }
    if (!box || !s_synced || !s_tex || !g_dx11.context) {
        if (!box) s_synced = false;
        return; // STALE 下区域声明无意义 (srv() 全屏刷新覆盖)
    }
    int srcW = 0, srcH = 0;
    ID3D11Texture2D* src = acquireSrc(&srcW, &srcH);
    if (!src) return;
    const bool owned = (src != g_dx11.sceneTex);
    // 源尺寸/格式变化 (resize 中 / 源切换) → 快照重建交给下次 srv();
    // 这里只标失效 (#2564: 跨格式 CopySubresourceRegion 同样非法)
    D3D11_TEXTURE2D_DESC dd = {};
    src->GetDesc(&dd);
    if (srcW != s_w || srcH != s_h || dd.Format != s_fmt) {
        if (owned) src->Release();
        s_synced = false;
        return;
    }
    D3D11_BOX reg = {};
    if (!clampBox(box, &reg)) { if (owned) src->Release(); return; }
    g_dx11.context->CopySubresourceRegion(
        s_tex, 0, reg.left, reg.top, 0, src, 0, &reg);
    if (owned) src->Release();
}

ID3D11ShaderResourceView* srv() {
    apProbe("srv", nullptr);   // (#2948 临时诊断) 取源时主RT alpha 抽样
    // (#2804) 消费即清污染累积 — srv()=STALE 全屏重建, 快照≡主RT,
    // 后续恢复域追踪从零开始
    s_recentDirtyN = 0;
    s_recentDirtyAll = false;
    if (!g_dx11.device || !g_dx11.context) return nullptr;
    int srcW = 0, srcH = 0;
    ID3D11Texture2D* src = acquireSrc(&srcW, &srcH);
    if (!src) return nullptr;
    const bool owned = (src != g_dx11.sceneTex);
    if (s_tex && s_synced && s_w == srcW && s_h == srcH) {
        if (owned) src->Release();
        dbgConsumeCheck();   // (#2569) 消费点: 校验并重置漏标探测
        return s_srv; // 零拷贝复用
    }
    if (!ensure(src, srcW, srcH)) {
        if (owned) src->Release();
        return nullptr;
    }
    if (!copyFrom(src, owned, nullptr)) return nullptr;
    s_synced = true;
    dbgConsumeCheck();       // (#2569) 全屏重建同样校验(更严格的协议检查)
    return s_srv;
}

ID3D11ShaderResourceView* srvRegion(const int* box) {
    apProbe("srvRegion", box);   // (#2948 临时诊断) 取源时主RT alpha 抽样
    if (!box) return srv();
    if (!g_dx11.device || !g_dx11.context) return nullptr;
    int srcW = 0, srcH = 0;
    ID3D11Texture2D* src = acquireSrc(&srcW, &srcH);
    if (!src) return nullptr;
    const bool owned = (src != g_dx11.sceneTex);
    if (!s_tex || s_w != srcW || s_h != srcH) {
        if (!ensure(src, srcW, srcH)) {
            if (owned) src->Release();
            return nullptr;
        }
    }
    if (!copyFrom(src, owned, box)) return nullptr;
    // 区域拷贝后: SYNCED 保持 (内容=主 RT 当前值); STALE 保持 (仅该区域可靠)
    dbgConsumeCheck();       // (#2569) 消费点: 校验并重置漏标探测
    return s_srv;
}

void release() {
    SAFE_RELEASE(s_srv);
    SAFE_RELEASE(s_tex);
    s_w = s_h = 0;
    s_fmt = DXGI_FORMAT_B8G8R8A8_UNORM;
    s_synced = false;
    // (#2569) 探测计数随快照资源一并复位
    s_dbgWrites = 0;
    s_dbgDeclares = 0;
    s_dbgWarned = false;
    // (#2804) 污染域累积复位
    s_recentDirtyN = 0;
    s_recentDirtyAll = false;
}

int takeRecentDirty(int out[][4], int cap) {
    if (s_recentDirtyAll) {
        if (cap < 1) return 0;
        out[0][0] = 0; out[0][1] = 0;
        out[0][2] = -1; out[0][3] = -1;   // 全屏哨兵
        s_recentDirtyN = 0;
        s_recentDirtyAll = false;
        return 1;
    }
    int n = s_recentDirtyN < cap ? s_recentDirtyN : cap;
    for (int i = 0; i < n; i++) {
        out[i][0] = s_recentDirty[i][0];
        out[i][1] = s_recentDirty[i][1];
        out[i][2] = s_recentDirty[i][2];
        out[i][3] = s_recentDirty[i][3];
    }
    s_recentDirtyN = 0;
    return n;
}

} // namespace scenesnap
