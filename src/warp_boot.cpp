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
#include <vector>

#include "log.h"
#include "config.h"      // shadowBlur/shadowSpread — WARP期间窗口Rgn边距
#include "stb_image.h"
#include "input_events.h"   // inputVkToGlfw — WARP期键盘VK→glfw键码(查键位表)
#include "input_handler.h"  // inputEnsureVkMap — VK映射表注册(查表前必须调)
#include "keybind_system.h" // keybinds().findActions — 用户键位表(与主路径同一张)
#include "image_decoder.h"  // decodeViaWIC — stbi失败时的解码兜底(损坏jpeg)
#include <mutex>

// dx11_context 提供(全局命名空间符号, #2354): Intel真GPU默认UPLW立即呈现
// 判定 — UPLW路径禁DComp呈现队列(dx11Init走hwndSwapChain), 先行图用同构
// UpdateLayeredWindow上屏(像素流), 主链UPLW首帧物理覆盖=无缝接管。
extern bool dx11UplwActive();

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
    // ---- (#2560任务2) Intel UPLW先行上屏 ----
    // UPLW(Intel真GPU默认)=WS_EX_LAYERED窗口UpdateLayeredWindow逐像素
    // alpha像素流, 禁DComp呈现队列 → DComp先行上屏/接管对UPLW无效。
    // 阶段1 CPU合成(compositeFirstFit预乘BGRA+alpha)额外保留一份本缓冲,
    // presentWithHwnd/pumpFrame 走 UpdateLayeredWindow 直贴(与主链UPLW
    // 同一呈现机制, 主链首帧物理覆盖=无缝, 无需handoff)。
    bool ulwMode = false;               // 本进程走UPLW先行路径(presentWithHwnd置位)
    std::vector<uint8_t> ulwlPixels;    // fitW*fitH*4 预乘BGRA+alpha(紧凑行)
    bool ulwlValid = false;
    // ---- WARP先行期轻量交互(pumpMessage/pumpFrame维护, 主线程=泵线程) ----
    stbi_uc* imgPixels = nullptr;       // 解码RGBA保留(交互重合成; teardown释放)
    bool imgPixelsIsStb = true;         // 来源: stbi(stbi_image_free) / WIC(holder持有)
    std::shared_ptr<std::vector<uint8_t>> imgPixelsWic;  // WIC来源生命周期持有
    HWND    hwnd = nullptr;             // presentWithHwnd窗口(Rgn/交互用)
    float   baseDispW = 0, baseDispH = 0; // firstFit基准显示尺寸(无交互几何)
    int     baseRotDeg = 0;             // (#2557) sidecar元数据基础旋转(0/90/180/270)
    float   userOffX = 0, userOffY = 0;   // 用户拖动累计(客户区px)
    float   userScale = 1.0f;             // 用户缩放累计(乘性)
    float   userRot = 0;                  // 用户旋转累计(度, 顺时针正)
    bool    dragging = false;
    float   dragLastX = 0, dragLastY = 0;
    bool    geomDirty = false;          // 几何变化待重合成
    bool    rgnFull = false;            // 拖动/缩放已放开Rgn为整屏(一次性)
    bool    injected = false;           // 交互已交出(consume幂等)
    bool    ctrlHeld = false;           // 自持Ctrl跟踪(注入消息不更新键表)
    // 渲染前对齐快照(注入后viewer几何绝对值; 拦截启动段意外重置)
    bool    hasSnap = false;
    float   snapOffX = 0, snapOffY = 0, snapScale = 1, snapRot = 0;
    // 大图阶段1(解码~300ms+)晚于窗口创建 → 阶段2首次调用未就绪时挂起,
    // 泵每迭代 pumpDelayedPresent() 重试(否则WARP图永不上屏=大图等NV 2s)
    bool    awaitPresent = false;
    HWND    awaitHwnd = nullptr;
    // ---- (#2345) WARP期键盘(沿用用户键位表) + 期内换图 ----
    void (*onExitCb)(void*) = nullptr;      // exit动作回调(main_dx11注册)
    void (*onNavCb)(void*, int) = nullptr;  // 换图动作回调(dir=±1)
    void*   keyNavCtx = nullptr;
    int     screenW = 0, screenH = 0;       // firstFit基准计算入参(switchImage重算用)
    // 像素代次: switchImage解码竞态防护(旧解码结果晚到直接丢弃)
    std::atomic<uint64_t> imgSeq{0};
    // 阶段1线程(写)/switchImage线程(写)/泵线程(读)对像素+基准几何的互斥。
    // 用户几何(userOff/Scale/Rot/geomDirty)仍泵线程独占(回调在泵内执行)。
    std::mutex pxMutex;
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

// (#2557) 读图片sidecar的基础旋转 — {图片目录}/.fcc_cache/{文件名}.fcc.json
// 的 "rotation" (度, 与showImage/imageRotations同源)。WARP首图与viewer接管帧
// 几何一致(零跳变)的必要条件。轻量文本扫描(dump(2)写的固定格式, 无需JSON库)。
static int readSidecarRotation(const std::string& imgPathUtf8) {
    if (imgPathUtf8.empty()) return 0;
    std::string dir, fname;
    size_t sep = imgPathUtf8.find_last_of("/\\");
    if (sep == std::string::npos) { dir = "."; fname = imgPathUtf8; }
    else { dir = imgPathUtf8.substr(0, sep); fname = imgPathUtf8.substr(sep + 1); }
    std::string jsonPath = dir + "/.fcc_cache/" + fname + ".fcc.json";
    int n = MultiByteToWideChar(CP_UTF8, 0, jsonPath.c_str(), -1, nullptr, 0);
    if (n <= 0) return 0;
    std::wstring wpath(n - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, jsonPath.c_str(), -1, wpath.data(), n);
    FILE* fp = _wfopen(wpath.c_str(), L"rb");
    if (!fp) return 0;
    std::string buf;
    char tmp[4096];
    size_t r;
    while ((r = fread(tmp, 1, sizeof(tmp), fp)) > 0) buf.append(tmp, r);
    fclose(fp);
    // 扫描 "rotation": <int>
    size_t p = buf.find("\"rotation\"");
    if (p == std::string::npos) return 0;
    p = buf.find(':', p + 10);
    if (p == std::string::npos) return 0;
    int v = atoi(buf.c_str() + p + 1);
    v = ((v % 360) + 360) % 360;
    if (v != 90 && v != 180 && v != 270) return 0;   // 非法/0 → 不旋转
    return v;
}

// src(RGBA top-down) → dst(fbW×fbH 预乘BGRA top-down) 任意目标矩形版:
// 图片双线性缩放到 [x0,y0,x0+dispW,y0+dispH)(自动裁剪到屏内), 矩形外不写
// (调用方负责清底)。rowB/rowE=裁剪后绘制范围内的相对行号(并行条带用, 默认全部)。
// WARP期交互重合成与首帧居中合成共用。
static void compositeAt(const stbi_uc* src, int iw, int ih,
                         uint8_t* dst, size_t dstStride,
                         int fbW, int fbH, int x0, int y0, int dispW, int dispH,
                         int rowB = 0, int rowE = 0x7FFFFFFF) {
    if (dispW < 1 || dispH < 1) return;
    // 采样步距必须基于原始矩形: 图越屏只缩小绘制范围, 像素映射不变
    // (若用裁剪后尺寸算步距, 出屏时图会被压缩变形)
    const float sx = (float)iw / dispW, sy = (float)ih / dispH;
    // 原始矩形与屏求交 = 实际绘制列/行范围
    const int X0 = x0 < 0 ? 0 : x0, Y0 = y0 < 0 ? 0 : y0;
    const int X1 = (x0 + dispW > fbW) ? fbW : x0 + dispW;
    const int Y1 = (y0 + dispH > fbH) ? fbH : y0 + dispH;
    if (X1 <= X0 || Y1 <= Y0) return;
    const int drawW = X1 - X0, drawH = Y1 - Y0;
    if (rowB < 0) rowB = 0;
    if (rowE > drawH) rowE = drawH;
    for (int y = rowB; y < rowE; y++) {
        // 屏幕行(Y0+y) → 原始矩形内相对行(Y0+y-y0) → 源行
        float fy = (float)(Y0 + y - y0 + 0.5f) * sy - 0.5f;
        int y1 = (int)fy;
        float ty = fy - y1;
        if (y1 < 0) { y1 = 0; ty = 0; }
        if (y1 > ih - 1) y1 = ih - 1;
        int y2 = y1 + 1; if (y2 > ih - 1) y2 = ih - 1;
        const stbi_uc* s0 = src + (size_t)y1 * iw * 4;
        const stbi_uc* s1 = src + (size_t)y2 * iw * 4;
        uint8_t* d = dst + (size_t)(Y0 + y) * dstStride + (size_t)X0 * 4;
        for (int x = 0; x < drawW; x++) {
            float fx = (float)(X0 + x - x0 + 0.5f) * sx - 0.5f;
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

// 首帧居中合成: 全帧清底(alpha=0)+图片缩放居中矩形。firstFit几何+sidecar旋转
// (#2557): rotDeg≠0时绕屏中心旋转(与viewer MVP T·R·S几何一致, baseW/H不换)。
static void compositeRotatedAt(const stbi_uc* src, int iw, int ih,
                               uint8_t* dst, size_t dstStride,
                               int fbW, int fbH,
                               float cx, float cy,
                               float dispW, float dispH, float rotRad,
                               int gRowB = -0x7FFFFFFF,
                               int gRowE = 0x7FFFFFFF);
static void compositeFirstFit(const stbi_uc* src, int iw, int ih,
                              uint8_t* dst, size_t dstStride,
                              int fbW, int fbH, float dispW, float dispH,
                              int rotDeg = 0) {
    memset(dst, 0, dstStride * (size_t)fbH);
    int dw = (int)(dispW + 0.5f), dh = (int)(dispH + 0.5f);
    if (dw < 1 || dh < 1) return;
    if (rotDeg == 0) {
        int x0 = (fbW - dw) / 2, y0 = (fbH - dh) / 2;   // 与MVP居中一致
        compositeAt(src, iw, ih, dst, dstStride, fbW, fbH, x0, y0, dw, dh);
    } else {
        float rad = rotDeg * 3.14159265f / 180.0f;
        compositeRotatedAt(src, iw, ih, dst, dstStride, fbW, fbH,
                           fbW * 0.5f, fbH * 0.5f, dispW, dispH, rad);
    }
}

// 旋转合成(WARP期交互): 图片缩放到(dispW×dispH)绕中心(cx,cy)旋转rotRad,
// 目标矩形=旋转外接AABB(viewer渲染同款 bbHalf=|c|·hw+|s|·hh), 逐目标像素
// 逆旋转映射回源图双线性采样; AABB外不写(调用方清底)。
// gRowB/gRowE=屏幕全局行范围(并行条带用, 默认全部)。
static void compositeRotatedAt(const stbi_uc* src, int iw, int ih,
                               uint8_t* dst, size_t dstStride,
                               int fbW, int fbH,
                               float cx, float cy,
                               float dispW, float dispH, float rotRad,
                               int gRowB,
                               int gRowE) {
    if (dispW < 1 || dispH < 1) return;
    float hw = dispW * 0.5f, hh = dispH * 0.5f;
    float c = cosf(rotRad), s = sinf(rotRad);
    float bbhw = fabsf(c) * hw + fabsf(s) * hh;
    float bbhh = fabsf(s) * hw + fabsf(c) * hh;
    int X0 = (int)(cx - bbhw), Y0 = (int)(cy - bbhh);
    int X1 = (int)(cx + bbhw) + 1, Y1 = (int)(cy + bbhh) + 1;
    if (X0 < 0) X0 = 0;  if (Y0 < 0) Y0 = 0;
    if (X1 > fbW) X1 = fbW;
    if (Y1 > fbH) Y1 = fbH;
    if (gRowB > Y0) Y0 = gRowB;
    if (gRowE < Y1) Y1 = gRowE;
    if (X1 <= X0 || Y1 <= Y0) return;
    // 逆旋转矩阵 R(-rot): [c s; -s c] (y-down顺时针正与viewer渲染一致)
    const float kx = iw / dispW, ky = ih / dispH;
    for (int y = Y0; y < Y1; y++) {
        uint8_t* d = dst + (size_t)y * dstStride;
        float py = y + 0.5f - cy;
        for (int x = X0; x < X1; x++) {
            float px = x + 0.5f - cx;
            float u = px * c + py * s + hw;    // 源局部坐标[0,dispW]
            float v = -px * s + py * c + hh;   // [0,dispH]
            float fx = u * kx - 0.5f;          // 源像素坐标
            float fy = v * ky - 0.5f;
            uint8_t* px4 = d + (size_t)x * 4;
            if (fx < -1.0f || fy < -1.0f || fx > iw || fy > ih) {
                px4[0] = px4[1] = px4[2] = px4[3] = 0;   // AABB角落: 透明
                continue;
            }
            int x1 = (int)fx, y1 = (int)fy;
            float tx = fx - x1, ty = fy - y1;
            if (x1 < 0) { x1 = 0; tx = 0; }
            if (y1 < 0) { y1 = 0; ty = 0; }
            if (x1 > iw - 1) x1 = iw - 1;
            if (y1 > ih - 1) y1 = ih - 1;
            int x2 = x1 + 1; if (x2 > iw - 1) x2 = iw - 1;
            int y2 = y1 + 1; if (y2 > ih - 1) y2 = ih - 1;
            const stbi_uc* s0 = src + (size_t)y1 * iw * 4;
            const stbi_uc* s1 = src + (size_t)y2 * iw * 4;
            uint8_t rgba[4];
            for (int ch = 0; ch < 4; ch++) {
                float top = s0[x1 * 4 + ch] * (1 - tx) + s0[x2 * 4 + ch] * tx;
                float bot = s1[x1 * 4 + ch] * (1 - tx) + s1[x2 * 4 + ch] * tx;
                float val = top * (1 - ty) + bot * ty;
                if (val < 0) val = 0;
                if (val > 255) val = 255;
                rgba[ch] = (uint8_t)(val + 0.5f);
            }
            uint8_t a = rgba[3];
            px4[0] = (uint8_t)((int)rgba[2] * a / 255);
            px4[1] = (uint8_t)((int)rgba[1] * a / 255);
            px4[2] = (uint8_t)((int)rgba[0] * a / 255);
            px4[3] = a;
        }
    }
}

// 释放当前像素(来源感知: stbi=stbi_image_free, WIC=holder引用清零)。
// 调用方持有pxMutex(teardown/换图交换)。
static void freeImgPixelsLocked() {
    if (!s.imgPixels) return;
    if (s.imgPixelsIsStb) stbi_image_free(s.imgPixels);
    s.imgPixelsWic.reset();   // WIC来源: imgPixels指向vector内部, 随持有者失效
    s.imgPixels = nullptr;
}

// (#2560任务2) UpdateLayeredWindow 上屏先行合成图 — UPLW(Intel)路径。
// ulwlPixels=预乘BGRA+alpha(与compositeFirstFit输出同格式), 窗口须已带
// WS_EX_LAYERED(UPLW主链窗口即此形态)。成功=true。
static bool ulwPresent(HWND hwnd) {
    std::vector<uint8_t> px;
    int w = 0, h = 0;
    {
        std::lock_guard<std::mutex> lk(s.pxMutex);
        if (!s.ulwlValid || s.ulwlPixels.empty()) {
            dbgPrint("[warpboot] ULW入口: 缓冲未就绪(valid=%d n=%zu)\n",
                     (int)s.ulwlValid, s.ulwlPixels.size());
            return false;
        }
        px = s.ulwlPixels;            // 一次拷贝(~11MB/4K fb, ~3ms; 先行期低频)
        w = s.fitW;
        h = s.fitH;
    }
    // (#2560#12028) DIB/pSize=窗口所在监视器**物理**尺寸 — 主链UPLW实战即
    // pSize=物理全屏(175% DPI下≠DIP缓冲尺寸, 原传DIP=窗口被缩=未居中根因);
    // ULW把窗口重设到该尺寸, pptDst=NULL不动位置(实战同款)。尺寸不等时
    // CPU双线性(预乘BGRA保alpha, GDI拉伸丢alpha=半透明根因)。
    int dw = w, dh = h;
    HMONITOR hm = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi = {}; mi.cbSize = sizeof(mi);
    if (hm && GetMonitorInfo(hm, &mi) &&
        mi.rcMonitor.right > mi.rcMonitor.left) {
        dw = mi.rcMonitor.right - mi.rcMonitor.left;
        dh = mi.rcMonitor.bottom - mi.rcMonitor.top;
    }
    HDC hdcScreen = GetDC(nullptr);   // 主链同款: ULW的DIB基于屏幕DC创建
    if (!hdcScreen) return false;
    HDC hdcMem = CreateCompatibleDC(hdcScreen);
    bool ok = false;
    if (hdcMem) {
        BITMAPINFO bi = {};           // 主链同款BI_RGB 32bpp top-down(标准BGRA掩码)
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = dw;
        bi.bmiHeader.biHeight = -dh;  // top-down
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        HBITMAP dib = CreateDIBSection(hdcScreen, &bi, DIB_RGB_COLORS,
                                       &bits, nullptr, 0);
        if (dib && bits) {
            // (#2560#12028) 尺寸不同(高DPI: 缓冲=DIP, pSize=物理全屏)→预乘BGRA
            // CPU双线性(GDI StretchDIBits丢alpha=半透明根因); 同尺寸逐行直拷。
            if (w != (int)bi.bmiHeader.biWidth || -h != bi.bmiHeader.biHeight) {
                const int DW = bi.bmiHeader.biWidth, DH = -bi.bmiHeader.biHeight;
                for (int y = 0; y < DH; y++) {
                    float sy = (y + 0.5f) * h / DH - 0.5f;
                    if (sy < 0) sy = 0; if (sy > (float)(h - 1)) sy = (float)(h - 1);
                    int y0 = (int)sy; float fy = sy - y0; int y1 = y0 + 1 < h ? y0 + 1 : y0;
                    for (int x = 0; x < DW; x++) {
                        float sx = (x + 0.5f) * w / DW - 0.5f;
                        if (sx < 0) sx = 0; if (sx > (float)(w - 1)) sx = (float)(w - 1);
                        int x0 = (int)sx; float fx = sx - x0; int x1 = x0 + 1 < w ? x0 + 1 : x0;
                        uint8_t* d = (uint8_t*)bits + ((size_t)y * DW + x) * 4;
                        for (int c = 0; c < 4; c++) {
                            const uint8_t* r0 = px.data() + ((size_t)y0 * w + x0) * 4 + c;
                            const uint8_t* r1 = px.data() + ((size_t)y0 * w + x1) * 4 + c;
                            const uint8_t* r2 = px.data() + ((size_t)y1 * w + x0) * 4 + c;
                            const uint8_t* r3 = px.data() + ((size_t)y1 * w + x1) * 4 + c;
                            float top = *r0 + (*r1 - *r0) * fx;
                            float bot = *r2 + (*r3 - *r2) * fx;
                            d[c] = (uint8_t)(top + (bot - top) * fy + 0.5f);
                        }
                    }
                }
            } else {
                const size_t rowB = (size_t)w * 4;
                for (int y = 0; y < h; y++)
                    memcpy((uint8_t*)bits + (size_t)y * rowB,
                           px.data() + (size_t)y * rowB, rowB);
            }
            HGDIOBJ old = SelectObject(hdcMem, dib);
            POINT ptSrc = {0, 0};
            SIZE  siz = {dw, dh};   // pSize=窗口当前物理尺寸(与DIB 1:1)
            BLENDFUNCTION bf = {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
            // 主链实战形态: hdcDest/pptDst/pSize全NULL或同款(不改窗口位置)
            ok = UpdateLayeredWindow(hwnd, nullptr, nullptr, &siz, hdcMem,
                                     &ptSrc, 0, &bf, ULW_ALPHA);
            if (!ok)
                dbgPrint("[warpboot] ULW失败: err=%lu (%dx%d hwnd=%p)\n",
                         GetLastError(), w, h, (void*)hwnd);
            SelectObject(hdcMem, old);
            DeleteObject(dib);
        } else {
            dbgPrint("[warpboot] ULW DIB创建失败: err=%lu\n", GetLastError());
        }
        DeleteDC(hdcMem);
    } else {
        dbgPrint("[warpboot] ULW 内存DC创建失败: err=%lu\n", GetLastError());
    }
    ReleaseDC(nullptr, hdcScreen);
    return ok;
}

// (#2560) UPLW分支: composed staging 即系统内存(USAGE_STAGING) — Map(READ)
// 零拷贝回读到 ulwlPixels(紧凑行), 供ulwPresent直贴。持有pxMutex调用。
static void ulwRefreshPixelsLocked() {
    if (!s.composed || !s.warpCtx || s.fitW <= 0 || s.fitH <= 0) return;
    D3D11_MAPPED_SUBRESOURCE rr = {};
    if (FAILED(s.warpCtx->Map(s.composed, 0, D3D11_MAP_READ, 0, &rr))) return;
    s.ulwlPixels.resize((size_t)s.fitW * s.fitH * 4);
    const size_t rowB = (size_t)s.fitW * 4;
    for (int y = 0; y < s.fitH; y++)
        memcpy(s.ulwlPixels.data() + (size_t)y * rowB,
               (const uint8_t*)rr.pData + (size_t)y * rr.RowPitch, rowB);
    s.ulwlValid = true;
    s.warpCtx->Unmap(s.composed, 0);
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
    s.ulwlPixels.clear();            // (#2560) UPLW先行缓冲释放
    s.ulwlPixels.shrink_to_fit();
    s.ulwlValid = false;
    {   // switchImage线程可能同时交换像素 — 锁内释放并清空
        std::lock_guard<std::mutex> lk(s.pxMutex);
        freeImgPixelsLocked();
    }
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

        s.screenW = screenW; s.screenH = screenH;   // switchImage重算基准用

        // ---- 1. 解码首图(stb, 4通道; jpg alpha=255; 失败→WIC兜底:
        //      损坏jpeg等stbi解不了的由主路径同款WIC解码) ----
        int iw = 0, ih = 0, ic = 0;
        std::wstring wpath;
        {
            int n = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
            if (n <= 0) { s.dead = true; return; }
            wpath.resize(n - 1);
            MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wpath.data(), n);
        }
        stbi_uc* px = nullptr;
        bool pxIsStb = true;
        std::shared_ptr<std::vector<uint8_t>> wicHold;
        {
            FILE* fp = _wfopen(wpath.c_str(), L"rb");
            if (fp) {
                px = stbi_load_from_file(fp, &iw, &ih, &ic, 4);
                fclose(fp);
            }
            if (!px || iw <= 0 || ih <= 0) {
                if (px) stbi_image_free(px);
                px = nullptr;
                PixelData pd = decodeViaWIC(path);
                if (pd.pixels && pd.w > 0 && pd.h > 0) {
                    wicHold = pd.pixels;
                    px = pd.pixels->data();
                    iw = pd.w; ih = pd.h;
                    pxIsStb = false;
                }
            }
            if (!px || iw <= 0 || ih <= 0) {
                dbgPrint("[warpboot] 首图解码失败: %s\n", path.c_str());
                if (pxIsStb && px) stbi_image_free(px);
                s.dead = true;
                return;
            }
        }
        auto freePx = [&]() {
            if (!px) return;
            if (pxIsStb) stbi_image_free(px);
            wicHold.reset();   // WIC来源随持有者失效
            px = nullptr;
        };

        // ---- 2. WARP 设备(创建~10-20ms, 无驱动初始化成本) ----
        HMODULE d3d11 = GetModuleHandleW(L"d3d11.dll");
        if (!d3d11) d3d11 = LoadLibraryW(L"d3d11.dll");
        if (!d3d11) { freePx(); s.dead = true; return; }
        auto pfnDev = (PFN_D3D11CreateDevice_)GetProcAddress(
            d3d11, "D3D11CreateDevice");
        if (!pfnDev) { freePx(); s.dead = true; return; }

        HRESULT hr = E_FAIL;
        {
            D3D_FEATURE_LEVEL fls[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0};
            hr = pfnDev(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, fls, 2,
                        D3D11_SDK_VERSION, &s.warpDev, nullptr, &s.warpCtx);
        }
        if (FAILED(hr) || !s.warpDev || !s.warpCtx) {
            dbgPrint("[warpboot] WARP设备创建失败: 0x%08lX\n", hr);
            s.warpDev = nullptr; s.warpCtx = nullptr;
            freePx();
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
            // (#2560) READ|WRITE: 合成写入外, UPLW分支需Map(READ)回读(仅WRITE时READ必败)
            td.CPUAccessFlags = D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE;
            hr = s.warpDev->CreateTexture2D(&td, nullptr, &s.composed);
            D3D11_MAPPED_SUBRESOURCE mp = {};
            if (SUCCEEDED(hr) && s.composed &&
                SUCCEEDED(s.warpCtx->Map(s.composed, 0, D3D11_MAP_WRITE, 0, &mp))) {
                // (#2557) sidecar基础旋转 — WARP首图与viewer首帧(rotation
                // 已从.fcc.json加载)几何一致, 接管零跳变
                int rotDeg = readSidecarRotation(path);
                compositeFirstFit(px, iw, ih, (uint8_t*)mp.pData, mp.RowPitch,
                                  fbW, fbH, dispW, dispH, rotDeg);
                s.warpCtx->Unmap(s.composed, 0);
                // 像素+基准几何pxMutex内写完才ready发布(switchImage线程/
                // 泵线程此后才能观察到 — happens-before成立)
                {
                    std::lock_guard<std::mutex> lk(s.pxMutex);
                    s.imgPixels = px;              // 保留供交互重合成
                    s.imgPixelsIsStb = pxIsStb;    // 来源标志(释放语义)
                    s.imgPixelsWic = wicHold;      // WIC来源持有
                    s.imgW = iw; s.imgH = ih;      // Rgn计算缓存
                    s.fitW = fbW; s.fitH = fbH;
                    s.baseDispW = dispW; s.baseDispH = dispH;
                    s.baseRotDeg = rotDeg;
                    // (#2560) UPLW先行缓冲 — staging回读零拷贝(系统内存)
                    if (dx11UplwActive()) ulwRefreshPixelsLocked();
                }
                px = nullptr;    // 所有权移交State(下方不再释放)
                s.ready = true;
                dbgPrint("[warpboot] 阶段1就绪: %dx%d → %.0fx%.0f居中, fb=%dx%d"
                         "%s\n", iw, ih, dispW, dispH, fbW, fbH,
                         rotDeg ? " (sidecar旋转)" : "");
            } else {
                dbgPrint("[warpboot] staging合成失败\n");
                if (s.composed) { s.composed->Release(); s.composed = nullptr; }
                s.dead = true;
            }
        } else {
            s.dead = true;
        }
        // (#2345交互) 成功像素已移交State; 失败路径释放(来源感知)
        freePx();

        // ---- 5. WARP设备已建好 → kick NV主设备创建(此后与NV创建并发的是
        //      WARP设备"使用"(Map/Copy/Present), 非创建, 运行时安全) ----
        warpbootKickMainDevice();
        kickGuard.kicked = true;
    }).detach();
}

bool presentWithHwnd(HWND hwnd) {
    if (!hwnd || s.tornDown || s.presented) return false;
    // (#2345大图) 阶段1未就绪(大图解码中) — 挂起等泵重试, 不放弃
    // (放弃=WARP图永不上屏, 用户干等NV接管~2s)
    if (!s.ready.load()) {
        s.awaitHwnd = hwnd;
        s.awaitPresent = true;
        dbgPrint("[warpboot] 阶段1未就绪, 挂起重试(大图解码中)\n");
        return false;
    }
    s.hwnd = hwnd;   // (#2345交互) WARP期Rgn放开/交互用

    // (#2560任务2) UPLW(Intel真GPU默认)先行上屏分支 — DComp呈现队列被
    // UPLW禁用(dx11Init走hwndSwapChain, DComp handoff段不执行), 先行图
    // 用与主链同构的UpdateLayeredWindow直贴: LAYERED窗口即刻显示先行图,
    // 主链UPLW首帧像素流物理覆盖=无缝接管(无需handoff/root切换)。
    // 失败不走DComp兜底(LAYERED窗口CreateTargetForHwnd必败且污染状态)。
    if (dx11UplwActive()) {
        s.ulwMode = true;
        if (ulwPresent(hwnd)) {
            s.presented = true;
            dbgPrint("[warpboot] 首图先行呈现上屏(UPLW/UpdateLayeredWindow)\n");
        } else {
            dbgPrint("[warpboot] UPLW先行ULW上屏失败(无LAYERED窗口?)\n");
            s.ulwMode = false;
            return false;
        }
        goto bootRgn;
    }

    {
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
    }

bootRgn:
    // (#2345风主令) WARP期间窗口立即裁剪到图片+阴影边距矩形 — 否则全屏
    // 窗口整窗不透明命中(SLWA 255), 点击图片外桌面区域全被拦截=桌面形同
    // 卡死; Rgn=图片+阴影边距与最终updateWindowHitRegion形态一致(NV接管
    // 后被其正常替换), 期间鼠标穿透/命中行为正确可交互。
    // (#2560#12028·参照ee40ddd85) UPLW机跳过启动Rgn — UPLW设计=纯逐像素
    // alpha命中(无SetWindowRgn), 先行期设Rgn会在接管后永久冻结(拖动只显
    // 原矩形内残块=显示缺失); ULW alpha内容本身携带穿透/命中语义。
    if (!s.ulwMode) {
        // firstFit几何同款重算(compositeFirstFit的矩形) + sidecar旋转AABB
        // (#2557) 旋转≠0时Rgn=旋转外接矩形(与updateWindowHitRegion的
        // bbHalf公式同款), 否则90°竖图被未旋转横矩形裁掉
        extern int warpbootLastImageSize(int* w, int* h);   // 见下: 阶段1缓存
        int iw2 = 0, ih2 = 0;
        float dispW = 0, dispH = 0;
        if (warpbootLastImageSize(&iw2, &ih2)) {
            firstFitDisplaySize(iw2, ih2, s.fitW, s.fitH, &dispW, &dispH);
            if (dispW > (float)s.fitW) dispW = (float)s.fitW;
            if (dispH > (float)s.fitH) dispH = (float)s.fitH;
            int rot = s.baseRotDeg;
            float hw = dispW * 0.5f, hh = dispH * 0.5f;
            float rad = rot * 3.14159265f / 180.0f;
            float c = fabsf(cosf(rad)), sn = fabsf(sinf(rad));
            float bbhw = c * hw + sn * hh;
            float bbhh = sn * hw + c * hh;
            float shPx = (float)(g_config.shadowBlur + g_config.shadowSpread);
            float cx = s.fitW * 0.5f, cy = s.fitH * 0.5f;
            float pad = shPx + 0.5f;
            long x0 = (long)floorf(cx - bbhw - pad), y0 = (long)floorf(cy - bbhh - pad);
            long x1 = (long)ceilf(cx + bbhw + pad),  y1 = (long)ceilf(cy + bbhh + pad);
            RECT rc = {x0, y0, x1, y1};
            if (rc.left < 0) rc.left = 0;
            if (rc.top < 0) rc.top = 0;
            if (rc.right > s.fitW) rc.right = s.fitW;
            if (rc.bottom > s.fitH) rc.bottom = s.fitH;
            if (rc.right > rc.left && rc.bottom > rc.top) {
                HRGN rgn = CreateRectRgn(rc.left, rc.top, rc.right, rc.bottom);
                if (rgn) {
                    SetWindowRgn(hwnd, rgn, FALSE);   // 系统持有rgn
                    dbgPrint("[warpboot] 窗口Rgn=图片+阴影边距(%ld,%ld %ldx%ld)"
                             " rot=%d — WARP期间穿透/命中正确\n",
                             rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top,
                             rot);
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

bool rootSwitched() { return s.rootSwitched; }

/// (#2345大图) 泵迭代重试挂起的阶段2 — 阶段1就绪后立即上屏
void pumpDelayedPresent() {
    if (!s.awaitPresent || s.tornDown || s.presented) {
        s.awaitPresent = false;
        return;
    }
    if (!s.ready.load()) return;   // 仍在解码
    s.awaitPresent = false;
    if (presentWithHwnd(s.awaitHwnd))
        dbgPrint("[warpboot] 挂起阶段2补呈现成功(大图)\n");
}

// ---------------------------------------------------------------------------
// (#2345) WARP先行期轻量交互 — 全部主线程(dx11WaitDevice泵)调用。
// ---------------------------------------------------------------------------

// 拖动/缩放开端一次性放开窗口Rgn为整屏: 图形不再被首图Rgn裁剪(拖出原
// 区域被裁=残图), 侧线程调SetWindowRgn(DWM同步~70ms不卡泵); NV接管后主链
// updateWindowHitRegion按注入几何恢复精确Rgn。
static void expandRgnFullscreenOnce() {
    if (s.ulwMode) return;   // (#2560#12028·ee40ddd85同款) UPLW机不做Rgn操作(永久冻结)
    if (s.rgnFull || !s.hwnd) return;
    s.rgnFull = true;
    HWND hwnd = s.hwnd;
    int w = s.fitW, h = s.fitH;
    std::thread([hwnd, w, h]() {
        HRGN rgn = CreateRectRgn(0, 0, w, h);
        if (rgn) SetWindowRgn(hwnd, rgn, FALSE);   // 系统持有
    }).detach();
    dbgPrint("[warpboot] 交互开始: Rgn放开整屏(拖动/缩放不被裁剪)\n");
}

bool pumpMessage(const MSG* msg) {
    if (!s.presented || s.tornDown || !msg) return false;
    switch (msg->message) {
    case WM_LBUTTONDOWN:
        if (!s.dragging) {
            s.dragging = true;
            s.dragLastX = (float)(short)LOWORD(msg->lParam);
            s.dragLastY = (float)(short)HIWORD(msg->lParam);
            expandRgnFullscreenOnce();
        }
        break;
    case WM_LBUTTONUP:
    case WM_CAPTURECHANGED:
        s.dragging = false;
        break;
    case WM_MOUSEMOVE:
        if (s.dragging) {
            float x = (float)(short)LOWORD(msg->lParam);
            float y = (float)(short)HIWORD(msg->lParam);
            {   // userOff/geomDirty与switchImage线程换图清零互斥
                std::lock_guard<std::mutex> lk(s.pxMutex);
                s.userOffX += x - s.dragLastX;
                s.userOffY += y - s.dragLastY;
                s.dragLastX = x; s.dragLastY = y;
                s.geomDirty = true;
            }
        }
        break;
    case WM_MOUSEWHEEL: {
        // 中心缩放步进×1.1^(Δ/120)(主路径锚点缩放/平滑动画由NV接管帧补齐)。
        // 消费(不dispatch): 滞留到主循环会被ImGui二次缩放(双倍)
        float d = (float)(short)HIWORD(msg->wParam);
        {
            std::lock_guard<std::mutex> lk(s.pxMutex);
            s.userScale *= powf(1.1f, d / 120.0f);
            if (s.userScale < 0.02f)  s.userScale = 0.02f;
            if (s.userScale > 30.0f)  s.userScale = 30.0f;
            s.geomDirty = true;
        }
        expandRgnFullscreenOnce();
        return true;
    }
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN: {
        // (#2345) WARP期键盘 — 沿用用户键位表(keybinds, 与主路径同一张表,
        // 用户自定义键位直接生效, 不另搞一套)。VK→glfw键码→查表→WARP期
        // 等价执行。消费(不dispatch): 滞留到主循环会被键绑定二次处理跳变。
        int vk = (int)msg->wParam;
        if (vk == VK_CONTROL || vk == VK_LCONTROL || vk == VK_RCONTROL) {
            s.ctrlHeld = true;   // PostMessage注入的键消息不更新GetKeyState键表
            break;
        }
        int glfwKey = inputVkToGlfw(vk);
        if (glfwKey < 0) {
            // VK映射表可能未注册(主循环processKeyboard才注册, 泵期先于它)
            // — 注册后重查(#2345按键无反应根因)
            inputEnsureVkMap();
            glfwKey = inputVkToGlfw(vk);
        }
        if (glfwKey > 0) {
            int mods = BIND_MOD_NONE;   // 实时采样(主路径getCurrentMods同语义)
            if (GetKeyState(VK_CONTROL) & 0x8000) mods |= BIND_MOD_CTRL;
            if (GetKeyState(VK_SHIFT) & 0x8000)   mods |= BIND_MOD_SHIFT;
            if (GetKeyState(VK_MENU) & 0x8000)    mods |= BIND_MOD_ALT;
            for (const std::string& act :
                 keybinds().findActions(BindInputType::Keyboard, glfwKey, mods)) {
                if (act == "exit") {
                    if (s.onExitCb) s.onExitCb(s.keyNavCtx);
                    return true;   // 主路径exit同语义(main_dx11闭包)
                }
                if (act == "next_image" || act == "prev_image") {
                    if (s.onNavCb) s.onNavCb(s.keyNavCtx, act == "next_image" ? 1 : -1);
                    return true;
                }
                if (act == "zoom_in" || act == "zoom_out") {
                    // 主路径同款步进(input_handler: g_config.keyboardZoomFactor)
                    float step = g_config.keyboardZoomFactor;
                    if (step < 1.0001f) step = 1.2f;
                    {
                        std::lock_guard<std::mutex> lk(s.pxMutex);
                        s.userScale *= (act == "zoom_in") ? step : 1.0f / step;
                        if (s.userScale < 0.02f)  s.userScale = 0.02f;
                        if (s.userScale > 30.0f)  s.userScale = 30.0f;
                        s.geomDirty = true;
                    }
                    expandRgnFullscreenOnce();
                    return true;
                }
                if (act == "rotate_right" || act == "rotate_left") {
                    {
                        std::lock_guard<std::mutex> lk(s.pxMutex);
                        s.userRot += (act == "rotate_right") ? 90.0f : -90.0f;
                        s.geomDirty = true;
                    }
                    expandRgnFullscreenOnce();
                    return true;
                }
                // 其余动作(close_popup等UI类)WARP期无意义 — 不消费不执行
            }
        }
        // 旋转硬编码组合键 — 主路径同款 Ctrl+←/→ ±90°(input_handler
        // L512-531, 不在键位表内), 用户改绑rotate_*键位上面查表已覆盖
        if (s.ctrlHeld && (vk == VK_LEFT || vk == VK_RIGHT)) {
            {
                std::lock_guard<std::mutex> lk(s.pxMutex);
                s.userRot += (vk == VK_RIGHT) ? 90.0f : -90.0f;
                s.geomDirty = true;
            }
            expandRgnFullscreenOnce();
            dbgPrint("[warpboot] 交互旋转→%.0f°\n", s.userRot);
            return true;   // 消费: 主循环键绑定二次rotateBy90=动画从0重转跳变
        }
        break;
    }
    case WM_KEYUP:
    case WM_SYSKEYUP: {
        int vk = (int)msg->wParam;
        if (vk == VK_CONTROL || vk == VK_LCONTROL || vk == VK_RCONTROL)
            s.ctrlHeld = false;
        break;
    }
    default:
        break;
    }
    return false;
}

void pumpFrame() {
    if (!s.presented || s.tornDown) return;
    // pxMutex全程持有(含geomDirty检查+合成+Present): 期间switchImage线程
    // 不可交换/释放像素(否则8条带线程合成中use-after-free), geomDirty/
    // 用户几何读写与switch线程换图清零互斥。
    std::lock_guard<std::mutex> lk(s.pxMutex);
    if (!s.geomDirty) return;
    s.geomDirty = false;
    if (!s.imgPixels || !s.composed || !s.warpSc || !s.warpCtx ||
        s.baseDispW <= 0 || s.baseDispH <= 0) return;
    // 目标矩形 = viewer渲染同款几何: 中心(屏中+用户偏移), 尺寸(基准×用户缩放)
    float dispW = s.baseDispW * s.userScale;
    float dispH = s.baseDispH * s.userScale;
    float cx = s.fitW * 0.5f + s.userOffX;
    float cy = s.fitH * 0.5f + s.userOffY;
    D3D11_MAPPED_SUBRESOURCE mr = {};
    if (FAILED(s.warpCtx->Map(s.composed, 0, D3D11_MAP_WRITE, 0, &mr)))
        return;
    // (#2345闪烁) 并行条带: 4K大图单线程清底+合成80-150ms → 交互跟随
    // ~10fps阶梯跳变(用户感知闪烁)。8条带并行(EPYC) → ~10ms/帧 60fps跟手。
    {
        const int kThreads = 8;
        auto tComp0 = std::chrono::steady_clock::now();   // #2345耗时验证
        int rows = (s.fitH + kThreads - 1) / kThreads;
        int dw = (int)(dispW + 0.5f), dh = (int)(dispH + 0.5f);
        int ix0 = (int)(cx - dispW * 0.5f), iy0 = (int)(cy - dispH * 0.5f);
        // (#2557) 总角度=sidecar基础旋转+用户交互累计
        float rotRad = (s.baseRotDeg + s.userRot) * 3.14159265f / 180.0f;
        stbi_uc* px = s.imgPixels;
        int iw = s.imgW, ih = s.imgH, fbW = s.fitW, fbH = s.fitH;
        size_t stride = mr.RowPitch;
        uint8_t* base = (uint8_t*)mr.pData;
        std::vector<std::thread> pool;
        pool.reserve(kThreads);
        for (int t = 0; t < kThreads; t++) {
            int yb = t * rows, ye = yb + rows;
            if (yb >= fbH) break;
            if (ye > fbH) ye = fbH;
            pool.emplace_back([=]() {
                memset(base + (size_t)yb * stride, 0,
                       stride * (size_t)(ye - yb));       // 条带清底
                if (fabsf(rotRad) < 0.01f) {
                    // 行范围=目标矩形相对行; 基准用clamp后的y0(与
                    // compositeAt内部一致, 否则图越屏时条带错位=变形)
                    int y0c = iy0 < 0 ? 0 : iy0;
                    compositeAt(px, iw, ih, base, stride, fbW, fbH,
                                ix0, iy0, dw, dh, yb - y0c, ye - y0c);
                } else {
                    compositeRotatedAt(px, iw, ih, base, stride, fbW, fbH,
                                       cx, cy, dispW, dispH, rotRad, yb, ye);
                }
            });
        }
        for (auto& th : pool) th.join();
        static int s_compLogN = 0;   // #2345临时: 并行合成耗时验证
        if (s_compLogN < 5) {
            s_compLogN++;
            double ms = std::chrono::duration<double, std::milli>(
                            std::chrono::steady_clock::now() - tComp0).count();
            dbgPrint("[warpboot] 并行重合成%d线程 %.1fms (%dx%d)\n",
                     (int)pool.size(), ms, s.fitW, s.fitH);
        }
    }
    s.warpCtx->Unmap(s.composed, 0);
    if (s.ulwMode) {
        // (#2560) UPLW: 无DComp队列 — staging(系统内存)零拷贝回读→ULW直贴
        ulwRefreshPixelsLocked();
        ulwPresent(s.hwnd);
        return;
    }
    ID3D11Texture2D* bb = nullptr;
    if (SUCCEEDED(s.warpSc->GetBuffer(0, __uuidof(ID3D11Texture2D),
                                      (void**)&bb)) && bb) {
        s.warpCtx->CopyResource(bb, s.composed);
        bb->Release();
    }
    if (SUCCEEDED(s.warpSc->Present(0, 0)) && s.ddev)
        s.ddev->Commit();   // handedOff后ddev归dx11Init, Commit接口线程安全
}

bool consumeInteraction(float* outOffX, float* outOffY, float* outScale,
                        float* outRotDeg) {
    if (outOffX) *outOffX = 0;
    if (outOffY) *outOffY = 0;
    if (outScale) *outScale = 1.0f;
    if (outRotDeg) *outRotDeg = 0;
    if (!s.presented || s.tornDown || s.injected) return false;
    s.injected = true;
    float ox, oy, sc, rot;
    {   // 与switchImage线程换图清零互斥
        std::lock_guard<std::mutex> lk(s.pxMutex);
        ox = s.userOffX; oy = s.userOffY;
        sc = s.userScale; rot = s.userRot;
    }
    if (ox == 0 && oy == 0 && fabsf(sc - 1.0f) < 1e-4f && fabsf(rot) < 1e-4f)
        return false;   // 无交互, viewer首帧几何=WARP图零差异
    if (outOffX) *outOffX = ox;
    if (outOffY) *outOffY = oy;
    if (outScale) *outScale = sc;
    if (outRotDeg) *outRotDeg = rot;
    return true;
}

void setInteractionSnapshot(float offX, float offY, float scale, float rotDeg) {
    s.snapOffX = offX; s.snapOffY = offY;
    s.snapScale = scale; s.snapRot = rotDeg;
    s.hasSnap = true;
}

bool interactionAlignWindow() { return s.presented && !s.tornDown; }

bool interactionSnapshot(float* outOffX, float* outOffY,
                         float* outScale, float* outRotDeg) {
    if (!s.hasSnap) return false;
    if (outOffX) *outOffX = s.snapOffX;
    if (outOffY) *outOffY = s.snapOffY;
    if (outScale) *outScale = s.snapScale;
    if (outRotDeg) *outRotDeg = s.snapRot;
    return true;
}

void setKeyNavCallbacks(void (*onExit)(void*), void (*onNav)(void*, int dir),
                        void* ctx) {
    s.onExitCb = onExit;
    s.onNavCb = onNav;
    s.keyNavCtx = ctx;
}

// (#2345) WARP期内换图 — 后台解码新路径→pxMutex内交换像素+重算firstFit
// 基准+用户几何清零(主路径换图语义: showImage重新calcBaseSize+偏移归零)
// →geomDirty, 泵pumpFrame重合成上屏。onNav回调方(main_dx11)已同步
// g_viewer.images.setCurrentIndex, 接管时L4287 showImage(currentIndex())
// 加载同一张=接管一致。
void switchImage(const char* pathUtf8) {
    if (!pathUtf8 || !*pathUtf8) return;
    if (!s.presented || s.tornDown) return;   // WARP图呈现期才有意义
    std::string path(pathUtf8);
    // 代次抢占: 快速连按next/prev时只留最后一次的解码结果
    uint64_t mySeq = s.imgSeq.fetch_add(1) + 1;
    std::thread([path, mySeq]() {
        // ---- 解码(阶段1同款: stb 4通道; 失败→WIC兜底, 损坏jpeg等) ----
        int iw = 0, ih = 0, ic = 0;
        stbi_uc* px = nullptr;
        bool pxIsStb = true;
        std::shared_ptr<std::vector<uint8_t>> wicHold;
        {
            int n = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
            if (n > 0) {
                std::wstring wpath(n - 1, L'\0');
                MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wpath.data(), n);
                FILE* fp = _wfopen(wpath.c_str(), L"rb");
                if (fp) {
                    px = stbi_load_from_file(fp, &iw, &ih, &ic, 4);
                    fclose(fp);
                }
            }
            if (!px || iw <= 0 || ih <= 0) {
                if (px) stbi_image_free(px);
                px = nullptr;
                PixelData pd = decodeViaWIC(path);   // 主路径同款解码器
                if (pd.pixels && pd.w > 0 && pd.h > 0) {
                    wicHold = pd.pixels;
                    px = pd.pixels->data();
                    iw = pd.w; ih = pd.h;
                    pxIsStb = false;
                }
            }
        }
        auto freePx = [&]() {
            if (!px) return;
            if (pxIsStb) stbi_image_free(px);
            wicHold.reset();
            px = nullptr;
        };
        if (!px || iw <= 0 || ih <= 0) {
            dbgPrint("[warpboot] WARP期换图解码失败: %s\n", path.c_str());
            return;   // 失败保持当前图
        }
        // 大图挂起场景: 阶段1(首图解码)未就绪时等待 — switch交换依赖
        // composed纹理/基准几何已建立
        while (!s.ready.load() && !s.dead.load() && !s.tornDown)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        if (!s.ready.load() || s.tornDown ||
            mySeq != s.imgSeq.load()) {   // 被更新的switch抢占/已拆卸
            freePx();
            return;
        }
        float dispW = 0, dispH = 0;
        firstFitDisplaySize(iw, ih, s.screenW, s.screenH, &dispW, &dispH);
        if (dispW > (float)s.fitW) dispW = (float)s.fitW;   // 兜底钳制
        if (dispH > (float)s.fitH) dispH = (float)s.fitH;
        {
            std::lock_guard<std::mutex> lk(s.pxMutex);
            if (s.tornDown || mySeq != s.imgSeq.load()) {   // double-check
                freePx();
                return;
            }
            freeImgPixelsLocked();      // 释放旧像素(来源感知)
            s.imgPixels = px;
            s.imgPixelsIsStb = pxIsStb;
            s.imgPixelsWic = wicHold;
            s.imgW = iw; s.imgH = ih;
            s.baseDispW = dispW; s.baseDispH = dispH;   // 新基准
            s.baseRotDeg = readSidecarRotation(path);   // (#2557) 新图sidecar旋转
            s.userOffX = 0; s.userOffY = 0;             // 换图几何清零
            s.userScale = 1.0f;
            s.userRot = 0;
            s.geomDirty = true;   // 泵pumpFrame重合成上屏
            px = nullptr;         // 所有权移交State
        }
        dbgPrint("[warpboot] WARP期换图: %dx%d → %.0fx%.0f rot=%d (%s)%s\n",
                 iw, ih, dispW, dispH, s.baseRotDeg, path.c_str(),
                 pxIsStb ? "" : " [WIC]");
    }).detach();
}

}  // namespace warpboot
