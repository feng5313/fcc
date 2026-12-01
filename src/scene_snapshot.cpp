// ============================================================================
// 统一场景快照服务 (#2563 优化②) — 实现, 接口协议见 scene_snapshot.h
// ============================================================================
#include "scene_snapshot.h"

#include "dx11_context.h"
#include "log.h"     // (#2569) dbgPrint — 漏标探测警告输出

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

} // namespace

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
