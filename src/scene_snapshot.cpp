// ============================================================================
// 统一场景快照服务 (#2563 优化②) — 实现, 接口协议见 scene_snapshot.h
// ============================================================================
#include "scene_snapshot.h"

#include "dx11_context.h"

namespace scenesnap {

namespace {

ID3D11Texture2D*          s_tex     = nullptr; // 共享快照 (SRV only)
ID3D11ShaderResourceView* s_srv     = nullptr;
int                       s_w       = 0;
int                       s_h       = 0;
DXGI_FORMAT               s_fmt     = DXGI_FORMAT_B8G8R8A8_UNORM;
bool                      s_synced  = false;   // 快照 == 主 RT 当前内容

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

void dirtyAll() { s_synced = false; }

void dirty(const int* box) {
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
    if (!g_dx11.device || !g_dx11.context) return nullptr;
    int srcW = 0, srcH = 0;
    ID3D11Texture2D* src = acquireSrc(&srcW, &srcH);
    if (!src) return nullptr;
    const bool owned = (src != g_dx11.sceneTex);
    if (s_tex && s_synced && s_w == srcW && s_h == srcH) {
        if (owned) src->Release();
        return s_srv; // 零拷贝复用
    }
    if (!ensure(src, srcW, srcH)) {
        if (owned) src->Release();
        return nullptr;
    }
    if (!copyFrom(src, owned, nullptr)) return nullptr;
    s_synced = true;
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
    return s_srv;
}

void release() {
    SAFE_RELEASE(s_srv);
    SAFE_RELEASE(s_tex);
    s_w = s_h = 0;
    s_fmt = DXGI_FORMAT_B8G8R8A8_UNORM;
    s_synced = false;
}

} // namespace scenesnap
