// ============================================================================
// (#2345) WARP 首图先行呈现 — 实现见 warp_boot.h 头注释。
// ============================================================================
#include "warp_boot.h"

#include <d3d11.h>
#include <dxgi1_2.h>
#include <dcomp.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <atomic>

#include "log.h"
#include "config.h"      // shadowBlur/shadowSpread — WARP期间窗口Rgn边距
#include "stb_image.h"

namespace warpboot {

// dx11_context 提供(避免头依赖循环): 后台kick NV设备创建
extern void warpbootKickMainDevice();

namespace {

struct State {
    // WARP 渲染侧(先行期间拥有像素流; teardown 释放)
    ID3D11Device*        warpDev   = nullptr;
    ID3D11DeviceContext* warpCtx   = nullptr;
    IDXGISwapChain1*     warpSc    = nullptr;
    ID3D11Texture2D*     composed  = nullptr;   // staging(已合成首图, 阶段2上传)
    // DComp 合成侧(handoff 后 ddev/target 所有权归 dx11Init)
    IDCompositionDevice* ddev      = nullptr;
    IDCompositionTarget* target    = nullptr;
    IDCompositionVisual* visual    = nullptr;  // teardown 释放(内容被换走)
    std::atomic<bool> started{false};   // prepareAsyncKick 已发起
    std::atomic<bool> ready{false};     // 阶段1完成(合成就绪)
    std::atomic<bool> dead{false};      // 阶段1失败(不再尝试)
    int imgW = 0, imgH = 0;             // 阶段1缓存: 首图原始尺寸(Rgn计算)
    int fitW = 0, fitH = 0;             // 呈现目标尺寸(fbW/fbH)
    bool presented = false;
    bool handedOff = false;
    bool rootSwitched = false;          // (#2345) NV visual已接管root
    bool tornDown  = false;
};
static State s;

typedef HRESULT(WINAPI* PFN_D3D11CreateDevice_)(void*, D3D_DRIVER_TYPE, HMODULE,
                                                UINT, const D3D_FEATURE_LEVEL*,
                                                UINT, UINT, ID3D11Device**,
                                                D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
typedef HRESULT(WINAPI* PFN_DCompositionCreateDevice_)(IDXGIDevice*, REFIID, void**);

// firstFit(viewer.h calcBaseSize 首帧分支)同款几何:
// 图片显示尺寸(物理px, 未旋转) — 原尺寸100%(可入屏)/全屏适应。
static void firstFitDisplaySize(int natW, int natH, int screenW, int screenH,
                                float* outW, float* outH) {
    if (natW <= screenW && natH <= screenH) {   // 原始尺寸 100%
        *outW = (float)natW;
        *outH = (float)natH;
        return;
    }
    float ratio = (float)screenW / natW;
    float r2    = (float)screenH / natH;
    if (r2 < ratio) ratio = r2;
    *outW = (float)natW * ratio;
    *outH = (float)natH * ratio;
}

// src(RGBA top-down) → dst(fbW×fbH 预乘BGRA top-down):
// 图片双线性缩放到 (dispW×dispH) 居中矩形, 矩形外 alpha=0(全透明)。
static void compositeFirstFit(const stbi_uc* src, int iw, int ih,
                              uint8_t* dst, size_t dstStride,
                              int fbW, int fbH, float dispW, float dispH) {
    memset(dst, 0, dstStride * (size_t)fbH);
    int dw = (int)(dispW + 0.5f), dh = (int)(dispH + 0.5f);
    if (dw < 1 || dh < 1) return;
    int x0 = (fbW - dw) / 2, y0 = (fbH - dh) / 2;   // 与MVP居中一致
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x0 + dw > fbW)  dw = fbW - x0;
    if (y0 + dh > fbH)  dh = fbH - y0;
    if (dw < 1 || dh < 1) return;
    const float sx = (float)iw / dw, sy = (float)ih / dh;
    for (int y = 0; y < dh; y++) {
        float fy = (y + 0.5f) * sy - 0.5f;
        int y1 = (int)fy;
        float ty = fy - y1;
        if (y1 < 0) { y1 = 0; ty = 0; }
        if (y1 > ih - 1) y1 = ih - 1;
        int y2 = y1 + 1; if (y2 > ih - 1) y2 = ih - 1;
        const stbi_uc* s0 = src + (size_t)y1 * iw * 4;
        const stbi_uc* s1 = src + (size_t)y2 * iw * 4;
        uint8_t* d = dst + (size_t)(y0 + y) * dstStride + (size_t)x0 * 4;
        for (int x = 0; x < dw; x++) {
            float fx = (x + 0.5f) * sx - 0.5f;
            int x1 = (int)fx;
            float tx = fx - x1;
            if (x1 < 0) { x1 = 0; tx = 0; }
            if (x1 > iw - 1) x1 = iw - 1;
            int x2 = x1 + 1; if (x2 > iw - 1) x2 = iw - 1;
            uint8_t rgba[4];
            for (int c = 0; c < 4; c++) {
                float top = s0[x1 * 4 + c] * (1 - tx) + s0[x2 * 4 + c] * tx;
                float bot = s1[x1 * 4 + c] * (1 - tx) + s1[x2 * 4 + c] * tx;
                float v  = top * (1 - ty) + bot * ty;
                if (v < 0) v = 0;
                if (v > 255) v = 255;
                rgba[c] = (uint8_t)(v + 0.5f);
            }
            // RGBA → 预乘BGRA (DComp PREMULTIPLIED)
            uint8_t a = rgba[3];
            d[x * 4 + 0] = (uint8_t)((int)rgba[2] * a / 255);  // B
            d[x * 4 + 1] = (uint8_t)((int)rgba[1] * a / 255);  // G
            d[x * 4 + 2] = (uint8_t)((int)rgba[0] * a / 255);  // R
            d[x * 4 + 3] = a;                                   // A
        }
    }
}

void releaseAll() {
    if (s.visual)  { s.visual->Release();  s.visual = nullptr; }
    if (!s.handedOff) {
        if (s.target)  { s.target->Release();  s.target = nullptr; }
        if (s.ddev)    { s.ddev->Release();    s.ddev = nullptr; }
    }
    if (s.composed) { s.composed->Release(); s.composed = nullptr; }
    if (s.warpSc)  { s.warpSc->Release();  s.warpSc = nullptr; }
    if (s.warpCtx) { s.warpCtx->Release(); s.warpCtx = nullptr; }
    if (s.warpDev) { s.warpDev->Release(); s.warpDev = nullptr; }
}

}  // namespace

void prepareAsyncKick(const char* imgPathUtf8, int fbW, int fbH,
                      int screenW, int screenH) {
    if (!imgPathUtf8 || !*imgPathUtf8 || fbW <= 0 || fbH <= 0) return;
    bool expect = false;
    if (!s.started.compare_exchange_strong(expect, true)) return;  // 幂等
    if (s.tornDown) return;

    std::string path(imgPathUtf8);
    std::thread([path, fbW, fbH, screenW, screenH]() {
        // NV kick 守卫: 本线程任何 return 路径都必须先 kick NV 主设备
        // (WARP成败不影响 — 主设备创建不容遗漏)。
        struct KickGuard {
            bool kicked = false;
            ~KickGuard() {
                if (!kicked) warpbootKickMainDevice();
            }
        } kickGuard;

        // ---- 1. 解码首图(stb, 4通道; jpg alpha=255) ----
        int iw = 0, ih = 0, ic = 0;
        std::wstring wpath;
        {
            int n = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
            if (n <= 0) { s.dead = true; return; }
            wpath.resize(n - 1);
            MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wpath.data(), n);
        }
        FILE* fp = _wfopen(wpath.c_str(), L"rb");
        if (!fp) { s.dead = true; return; }
        stbi_uc* px = stbi_load_from_file(fp, &iw, &ih, &ic, 4);
        fclose(fp);
        if (!px || iw <= 0 || ih <= 0) {
            dbgPrint("[warpboot] 首图解码失败: %s\n", path.c_str());
            if (px) stbi_image_free(px);
            s.dead = true;
            return;
        }

        // ---- 2. WARP 设备(创建~10-20ms, 无驱动初始化成本) ----
        HMODULE d3d11 = GetModuleHandleW(L"d3d11.dll");
        if (!d3d11) d3d11 = LoadLibraryW(L"d3d11.dll");
        if (!d3d11) { stbi_image_free(px); s.dead = true; return; }
        auto pfnDev = (PFN_D3D11CreateDevice_)GetProcAddress(
            d3d11, "D3D11CreateDevice");
        if (!pfnDev) { stbi_image_free(px); s.dead = true; return; }

        HRESULT hr = E_FAIL;
        {
            D3D_FEATURE_LEVEL fls[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0};
            hr = pfnDev(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, fls, 2,
                        D3D11_SDK_VERSION, &s.warpDev, nullptr, &s.warpCtx);
        }
        if (FAILED(hr) || !s.warpDev || !s.warpCtx) {
            dbgPrint("[warpboot] WARP设备创建失败: 0x%08lX\n", hr);
            s.warpDev = nullptr; s.warpCtx = nullptr;
            stbi_image_free(px);
            s.dead = true;
            return;
        }

        // ---- 3. 合成交换链(阶段2挂DComp; WARP设备独占创建窗口内完成,
        //      NV kick 在本函数尾部才发起 — 进程内并发D3D创建互相阻塞,
        //      顺序: WARP先建, NV后发) ----
        do {
            // 独立工厂(WARP设备GetParent实测偶发失败; 交换链与设备关联
            // 由D3D层保证, 工厂实例无关紧要)
            typedef HRESULT(WINAPI* PFN_CreateDXGIFactory1_)(REFIID, void**);
            HMODULE dxgi = GetModuleHandleW(L"dxgi.dll");
            if (!dxgi) dxgi = LoadLibraryW(L"dxgi.dll");
            auto pfnFac = dxgi
                ? (PFN_CreateDXGIFactory1_)GetProcAddress(dxgi, "CreateDXGIFactory1")
                : nullptr;
            IDXGIFactory2* factory = nullptr;
            if (!pfnFac ||
                FAILED(pfnFac(__uuidof(IDXGIFactory2), (void**)&factory)) || !factory) {
                dbgPrint("[warpboot] DXGI工厂创建失败\n");
                break;
            }

            DXGI_SWAP_CHAIN_DESC1 scd = {};
            scd.Width = fbW; scd.Height = fbH;
            scd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            scd.SampleDesc.Count = 1;
            scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            scd.BufferCount = 2;
            scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;   // composition 必须 flip
            scd.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;    // DWM 原生合成
            hr = factory->CreateSwapChainForComposition(
                (IUnknown*)s.warpDev, &scd, nullptr, &s.warpSc);
            factory->Release();
            if (FAILED(hr) || !s.warpSc) {
                dbgPrint("[warpboot] WARP合成交换链失败: 0x%08lX\n", hr);
                s.warpSc = nullptr;
                break;
            }
        } while (false);

        // ---- 4. CPU合成首图到staging(firstFit几何+预乘BGRA) ----
        if (s.warpSc) {
            float dispW = 0, dispH = 0;
            firstFitDisplaySize(iw, ih, screenW, screenH, &dispW, &dispH);
            if (dispW > (float)fbW) dispW = (float)fbW;   // 兜底钳制
            if (dispH > (float)fbH) dispH = (float)fbH;

            D3D11_TEXTURE2D_DESC td = {};
            td.Width = fbW; td.Height = fbH;
            td.MipLevels = 1; td.ArraySize = 1;
            td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_STAGING;
            td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            hr = s.warpDev->CreateTexture2D(&td, nullptr, &s.composed);
            D3D11_MAPPED_SUBRESOURCE mp = {};
            if (SUCCEEDED(hr) && s.composed &&
                SUCCEEDED(s.warpCtx->Map(s.composed, 0, D3D11_MAP_WRITE, 0, &mp))) {
                compositeFirstFit(px, iw, ih, (uint8_t*)mp.pData, mp.RowPitch,
                                  fbW, fbH, dispW, dispH);
                s.warpCtx->Unmap(s.composed, 0);
                s.imgW = iw; s.imgH = ih;       // Rgn计算缓存
                s.fitW = fbW; s.fitH = fbH;
                s.ready = true;
                dbgPrint("[warpboot] 阶段1就绪: %dx%d → %.0fx%.0f居中, fb=%dx%d\n",
                         iw, ih, dispW, dispH, fbW, fbH);
            } else {
                dbgPrint("[warpboot] staging合成失败\n");
                if (s.composed) { s.composed->Release(); s.composed = nullptr; }
                s.dead = true;
            }
        } else {
            s.dead = true;
        }
        stbi_image_free(px);

        // ---- 5. WARP设备已建好 → kick NV主设备创建(此后与NV创建并发的是
        //      WARP设备"使用"(Map/Copy/Present), 非创建, 运行时安全) ----
        warpbootKickMainDevice();
        kickGuard.kicked = true;
    }).detach();
}

bool presentWithHwnd(HWND hwnd) {
    if (!hwnd || !s.ready.load() || s.tornDown || s.presented) return false;

    HMODULE dcompDll = GetModuleHandleW(L"dcomp.dll");
    if (!dcompDll) dcompDll = LoadLibraryW(L"dcomp.dll");
    if (!dcompDll) return false;
    auto pfnDc = (PFN_DCompositionCreateDevice_)GetProcAddress(
        dcompDll, "DCompositionCreateDevice");
    if (!pfnDc) return false;

    HRESULT hr = pfnDc(nullptr, __uuidof(IDCompositionDevice), (void**)&s.ddev);
    if (FAILED(hr) || !s.ddev) { s.ddev = nullptr; goto fail; }
    hr = s.ddev->CreateTargetForHwnd(hwnd, TRUE, &s.target);
    if (FAILED(hr) || !s.target) {
        dbgPrint("[warpboot] DComp target失败: 0x%08lX(已被占用?)\n", hr);
        s.target = nullptr;
        goto fail;
    }
    hr = s.ddev->CreateVisual(&s.visual);
    if (FAILED(hr) || !s.visual) { s.visual = nullptr; goto fail; }
    hr = s.visual->SetContent((IUnknown*)s.warpSc);
    if (FAILED(hr)) goto fail;
    hr = s.target->SetRoot(s.visual);
    if (FAILED(hr)) goto fail;

    // 首帧: staging→backbuffer→Present+Commit 上屏
    {
        ID3D11Texture2D* bb = nullptr;
        hr = s.warpSc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb);
        if (SUCCEEDED(hr) && bb) {
            s.warpCtx->CopyResource(bb, s.composed);
            bb->Release();
        }
        if (FAILED(s.warpSc->Present(0, 0)) || FAILED(s.ddev->Commit()))
            goto fail;
    }
    s.presented = true;
    dbgPrint("[warpboot] 首图先行呈现上屏\n");

    // (#2345风主令) WARP期间窗口立即裁剪到图片+阴影边距矩形 — 否则全屏
    // 窗口整窗不透明命中(SLWA 255), 点击图片外桌面区域全被拦截=桌面形同
    // 卡死; Rgn=图片+阴影边距与最终updateWindowHitRegion形态一致(NV接管
    // 后被其正常替换), 期间鼠标穿透/命中行为正确可交互。
    {
        // firstFit几何同款重算(compositeFirstFit的矩形)
        extern int warpbootLastImageSize(int* w, int* h);   // 见下: 阶段1缓存
        int iw2 = 0, ih2 = 0;
        float dispW = 0, dispH = 0;
        if (warpbootLastImageSize(&iw2, &ih2)) {
            firstFitDisplaySize(iw2, ih2, s.fitW, s.fitH, &dispW, &dispH);
            if (dispW > (float)s.fitW) dispW = (float)s.fitW;
            if (dispH > (float)s.fitH) dispH = (float)s.fitH;
            int dw = (int)(dispW + 0.5f), dh = (int)(dispH + 0.5f);
            if (dw > 0 && dh > 0) {
                float shPx = (float)(g_config.shadowBlur + g_config.shadowSpread);
                int x0 = (s.fitW - dw) / 2, y0 = (s.fitH - dh) / 2;
                int pad = (int)(shPx + 0.5f);
                RECT rc = {x0 - pad, y0 - pad, x0 + dw + pad, y0 + dh + pad};
                if (rc.left < 0) rc.left = 0;
                if (rc.top < 0) rc.top = 0;
                if (rc.right > s.fitW) rc.right = s.fitW;
                if (rc.bottom > s.fitH) rc.bottom = s.fitH;
                HRGN rgn = CreateRectRgn(rc.left, rc.top, rc.right, rc.bottom);
                if (rgn) {
                    SetWindowRgn(hwnd, rgn, FALSE);   // 系统持有rgn
                    dbgPrint("[warpboot] 窗口Rgn=图片+阴影边距(%ld,%ld %ldx%ld)"
                             " — WARP期间穿透/命中正确\n",
                             rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top);
                }
            }
        }
    }
    return true;

fail:
    if (s.visual)  { s.visual->Release();  s.visual = nullptr; }
    if (s.target)  { s.target->Release();  s.target = nullptr; }
    if (s.ddev)    { s.ddev->Release();    s.ddev = nullptr; }
    return false;
}

bool holdsPresentation() { return s.presented && !s.tornDown; }

void handoffComposition(void** outDcompDevice, void** outDcompTarget) {
    if (outDcompDevice) *outDcompDevice = s.handedOff ? nullptr : (void*)s.ddev;
    if (outDcompTarget) *outDcompTarget = s.handedOff ? nullptr : (void*)s.target;
    // 所有权移交: teardown 不再 Release 这两个
    s.handedOff = true;
}

void switchRootAndTeardown(void* nvVisual) {
    if (!s.presented || s.tornDown || s.rootSwitched) return;
    s.rootSwitched = true;
    IDCompositionVisual* nv = (IDCompositionVisual*)nvVisual;
    if (!nv || !s.target || !s.ddev) { teardown(); return; }
    // 原子切换: root换NV visual+Commit — 与NV首帧present同一DWM合成
    // 周期生效, WARP图被同几何NV帧直接替换(零闪烁/零空帧)
    HRESULT hr = s.target->SetRoot(nv);
    if (SUCCEEDED(hr)) hr = s.ddev->Commit();
    // (#2345风主令) WARP资源**不立即拆卸** — SetRoot/Commit后DWM仍可能
    // 引用WARP交换链buffer一个合成周期, 立即销毁=抽走DWM正在用的buffer
    // =闪空帧。staging(CPU侧, DWM不引用)可释放; sc/dev保留供重叠期,
    // 由调用方稳定运行数帧后调 teardown() 真正拆卸。
    if (s.composed) { s.composed->Release(); s.composed = nullptr; }
    dbgPrint("[warpboot] 无缝接管: root已切NV visual %s (WARP资源重叠保留, "
             "稍后teardown)\n", SUCCEEDED(hr) ? "OK" : "失败(维持WARP图)");
}

void teardown() {
    if (s.tornDown) return;
    s.tornDown = true;
    releaseAll();   // handedOff 时 ddev/target 跳过
    dbgPrint("[warpboot] 重叠期结束: WARP资源拆卸(root切换3帧后, DWM已稳定"
             "引用NV帧)\n");
}

/// 阶段1缓存的首图原始尺寸(presentWithHwnd的Rgn计算用); 未就绪返回0
int warpbootLastImageSize(int* w, int* h) {
    if (w) *w = s.imgW;
    if (h) *h = s.imgH;
    return (s.imgW > 0 && s.imgH > 0) ? 1 : 0;
}

bool everPresented() { return s.presented; }

}  // namespace warpboot
