// ============================================================================
// (#2345) WARP 首图先行呈现 — 实现见 warp_boot.h 头注释。
// ============================================================================
#include "crt_safe.h"
#include "warp_boot.h"
#include "input_core.h"  // (#3049) 统一事件系统: Shift电平单一真值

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
#include "viewer.h"      // (#2678B) g_viewer.firstFit — 换图口径与主链calcBaseSize同源
#include "input_events.h"   // inputVkToGlfw — WARP期键盘VK→glfw键码(查键位表)
#include "input_handler.h"  // inputEnsureVkMap — VK映射表注册(查表前必须调)
#include "keybind_system.h" // keybinds().findActions — 用户键位表(与主路径同一张)
#include "image_decoder.h"  // decodeFileQuick(#2567 统一解码器: jpg DCT/webp/avif/fcc/tiff/gif)
#include "fcp_format.h"     // (#3036) isFccPath/readEffectiveFccJson — .fcc容器元数据旋转
#include "fcp_crypto.h"     // (#3036) needsPassword — 加密档旁路先行图解码
#include "str_convert.h"    // fcc::utf8ToPath/pathToUtf8 — warpPathKey路径归一
#include "texture_cache.h"  // pixelCacheGet/Put + g_decoding(#2567 跨子系统解码去重)
#include "zoom_step.h"      // 滚轮缩放像素步进(Shift=1显示像素)
#include <mutex>
#include "math_const.h"   // refine4 P1-4: PI 常量单源

// dx11_context 提供(全局命名空间符号, #2354): Intel真GPU默认UPLW立即呈现
// 判定 — UPLW路径禁DComp呈现队列(dx11Init走hwndSwapChain), 先行图用同构
// UpdateLayeredWindow上屏(像素流), 主链UPLW首帧物理覆盖=无缝接管。
extern bool dx11UplwActive();

// platform_win32.cpp 提供(全局命名空间符号, #2560): UPLW上屏**唯一实现** —
// 主链 presentFastUplw 与先行期共用同一 DIB/DC 缓存与同一条 ULW 调用。
extern void platformUplwPresent(HWND hwnd, uint8_t* bgra, int w, int h);

// dx11_context 提供(#2678): 主链UPLW已真实上屏过含图帧 — 先行图直贴守卫
// (主链接管后不再回贴先行图=不覆盖真实内容)。
extern bool dx11UplwContentShown();

namespace warpboot {

// dx11_context 提供(避免头依赖循环): 后台kick NV设备创建
extern void warpbootKickMainDevice();

namespace {

// (#2567) 缓存键归一 — 命令行相对路径展开成绝对路径(weakly_canonical)。
// warpboot 解码用的 path 若与主链(image_list 绝对路径)不同 key,
// pixelCachePut/g_decoding 注册主链都查不到 → 去重失效+同文件重复解码
// (big.fcc 实测: warpboot/preloader 各解一遍)。同 fbx_rpc.cpp fbxCacheKey 款。
std::string warpPathKey(const std::string& path) {
    try {
        std::error_code ec;
        std::filesystem::path canon =
            std::filesystem::weakly_canonical(fcc::utf8ToPath(path), ec);
        if (!ec && !canon.empty()) return fcc::pathToUtf8(canon);
    } catch (const std::exception& e) {
        LOGW("[warpboot] warpPathKey 路径归一失败(%s), 回退原路径: %s\n",
             path.c_str(), e.what());
    } catch (...) {
        LOGW("[warpboot] warpPathKey 路径归一未知异常(%s), 回退原路径\n",
             path.c_str());
    }
    return path;
}

// (#3036) 全加密档待密码判定 — 解码失败日志区分用(加密=非错误, 主链
// showImage gate 弹密码框; needsPassword 带会话戳缓存, 明文档零开销)。
bool fccAwaitingPassword(const std::string& path) {
    std::string doc;
    int pg = -1;
    splitSourcePageKey(path, doc, pg);
    return fcp::crypto::needsPassword(doc);
}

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
    int imgW = 0, imgH = 0;             // 阶段1缓存: 解码像素尺寸(Rgn计算)
    // (#2678B) 原图尺寸 — 先行图显示几何与正式图calcBaseSize(tex.origW/origH)
    // 同源: quick档(≤屏)按自身算firstFit"不放大"(1728居中) vs 正式按原图(7008>屏)
    // 缩小适配(3236x2160) → 切换大小跳变(风主#12722)。几何用orig, 像素双线性
    // 拉伸到该几何 = 仅清晰度渐进、大小/位置零跳变。
    int imgOrigW = 0, imgOrigH = 0;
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
    // (#2678) presentWithHwnd并发护栏 — 阶段1线程直贴与主线程泵补屏可能同帧
    // 竞争(awaitPresent清位窗口), 双贴同像素无视觉问题但platformUplwPresent
    // 的共享DIB/DC缓存非线程安全 → 先占者贴, 后来者直接放弃(presented已true)。
    std::atomic<bool> presentBusy{false};
    // ---- WARP先行期轻量交互(pumpMessage/pumpFrame维护, 主线程=泵线程) ----
    // (#2567) 像素统一来自 decodeFileQuick 的 PixelData(shared_ptr 持有),
    // imgPixelsWic 为唯一所有者(imgPixels 指向其内部)。
    uint8_t* imgPixels = nullptr;        // 解码RGBA保留(交互重合成; teardown释放)
    std::shared_ptr<std::vector<uint8_t>> imgPixelsWic;  // 像素持有者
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
    bool    embedded = false;               // (#2560) 无参启动=内嵌显示(主链calcBaseSize同款分支)
    // 像素代次: switchImage解码竞态防护(旧解码结果晚到直接丢弃)
    std::atomic<uint64_t> imgSeq{0};
    // 阶段1线程(写)/switchImage线程(写)/泵线程(读)对像素+基准几何的互斥。
    // 用户几何(userOff/Scale/Rot/geomDirty)仍泵线程独占(回调在泵内执行)。
    std::mutex pxMutex;
    // ---- (#2785) WARP期延迟操作(右键菜单/键位表不支持动作) ----
    // 泵线程(=主线程)写, 接管点(主线程渲染流程)读 — 同线程无需锁。
    // 单槽覆盖: 多个操作只保留最后一个(风主#13664)。
    PendingOp pending;                 // 当前延迟操作(None=无)
    ULONGLONG rmbDownT = 0;            // 右键按下时刻(GetTickCount64)
    float rmbDownX = 0, rmbDownY = 0;  // 右键按下位置(单击拖动距离判定基准)
};
static State s;

typedef HRESULT(WINAPI* PFN_D3D11CreateDevice_)(void*, D3D_DRIVER_TYPE, HMODULE,
                                                UINT, const D3D_FEATURE_LEVEL*,
                                                UINT, UINT, ID3D11Device**,
                                                D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
typedef HRESULT(WINAPI* PFN_DCompositionCreateDevice_)(IDXGIDevice*, REFIID, void**);

// firstFit(viewer.h calcBaseSize 首帧分支)同款几何:
// (#2560) 无参启动=embeddedDisplay 内嵌显示 → 按 g_config.embeddedDisplayWidth
// 等比缩放(主链 calcBaseSize firstFit 第一分支, 原缺失致出厂图被铺满全屏=风主
// 所见"偏大"); 其余场景: 原尺寸100%(可入屏)/全屏适应。
static void firstFitDisplaySize(int natW, int natH, int screenW, int screenH,
                                float* outW, float* outH) {
    if (s.embedded && g_config.embeddedDisplayWidth > 0) {   // 主链同款分支
        float ratio = (float)g_config.embeddedDisplayWidth / natW;
        *outW = (float)g_config.embeddedDisplayWidth;
        *outH = (float)natH * ratio;
        return;
    }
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

// (#2678B) 导航换图口径几何 — 主链 ViewerState::calcBaseSize 非firstFit分支
// 同源(viewer.h L292-298): fitMargin带边距适配 + ratio≤1.0(不放大)。启动首图
// 已消费firstFit后WARP期导航用此口径, 与主链正式帧零跳变。
static void navFitDisplaySize(int natW, int natH, int screenW, int screenH,
                              float* outW, float* outH) {
    float maxW = (float)screenW * (1.0f - g_config.fitMargin * 2);
    float maxH = (float)screenH * (1.0f - g_config.fitMargin * 2);
    float ratio = std::min(std::min(maxW / (float)natW, maxH / (float)natH), 1.0f);
    *outW = (float)natW * ratio;
    *outH = (float)natH * ratio;
}

// (#2557) 读图片sidecar的基础旋转 — {图片目录}/.fcc_cache/{文件名}.fcc.json
// 的 "rotation" (度, 与showImage/imageRotations同源)。WARP首图与viewer接管帧
// 几何一致(零跳变)的必要条件。轻量文本扫描(dump(2)写的固定格式, 无需JSON库)。
// (#3036) .fcc文件→容器内部元数据条目文本(readEffectiveFccJson)。
static int readSidecarRotation(const std::string& imgPathUtf8) {
    if (imgPathUtf8.empty()) return 0;
    std::string buf;
    if (fcp::isFccPath(imgPathUtf8)) {
        buf = fcp::readEffectiveFccJson(imgPathUtf8);
    } else {
        std::string dir, fname;
        size_t sep = imgPathUtf8.find_last_of("/\\");
        if (sep == std::string::npos) { dir = "."; fname = imgPathUtf8; }
        else { dir = imgPathUtf8.substr(0, sep); fname = imgPathUtf8.substr(sep + 1); }
        std::string jsonPath = dir + "/.fcc_cache/" + fname + ".fcc.json";
        int n = MultiByteToWideChar(CP_UTF8, 0, jsonPath.c_str(), -1, nullptr, 0);
        if (n <= 0) return 0;
        std::wstring wpath(n - 1, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, jsonPath.c_str(), -1, wpath.data(), n);
        FILE* fp = fcc::wfopen(wpath.c_str(), L"rb");
        if (!fp) return 0;
        char tmp[4096];
        size_t r;
        while ((r = fread(tmp, 1, sizeof(tmp), fp)) > 0) buf.append(tmp, r);
        fclose(fp);
    }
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


// (#3383风主令) 快显解码cap = 图片fit屏幕后的**显示长边**(对齐屏幕清晰度的精确口径):
// · 小图(长边≤屏): firstFit=100%原尺寸显示 → cap=原图长边 → 全分辨率解码(不降采样,
//   风主"只有图片分辨率远大于屏幕分辨率才需要降低分辨率到对齐屏幕");
// · 大图: cap=fit显示长边 → jpg DCT档选择"长边≥cap的最大档"结果∈[cap,2cap) ≥显示
//   需求 → GPU下采样显示=清晰; 旧口径"屏幕短边×0.8"(4K=1728)对屏满16:9图恒2.2x
//   放大=糊, 而直接取屏长边又会把7008px级大图撞进DCT 1/1全量(1.66s=#2567痛点)。
// probe: .fcc=probeFcpCanvasSize(stack.xml画布, 定点读毫秒级); 其它=
// probeImageHeaderSize(WIC/stbi头探测)。失败回退旧口径。sidecar旋转已折算。
// navFit=true: WARP期换图口径(navFitDisplaySize, 带fitMargin不放大)。
static int quickCapForFile(const std::string& pathUtf8, int screenW, int screenH,
                           bool navFit) {
    int fallback = std::min(screenW, screenH) * 8 / 10;
    if (fallback < 512) fallback = 512;
    int w = 0, h = 0;
    if (!fcp::probeFcpCanvasSize(pathUtf8, w, h) &&
        !probeImageHeaderSize(pathUtf8, w, h))
        return fallback;
    int rot = readSidecarRotation(pathUtf8);
    if (rot == 90 || rot == 270) std::swap(w, h);
    float dw = 0, dh = 0;
    if (navFit) navFitDisplaySize(w, h, screenW, screenH, &dw, &dh);
    else firstFitDisplaySize(w, h, screenW, screenH, &dw, &dh);
    int cap = (int)std::ceil(std::max(dw, dh));
    if (cap < 512) cap = 512;
    return cap;
}

// src(RGBA top-down) → dst(fbW×fbH 预乘BGRA top-down) 任意目标矩形版:
// 图片双线性缩放到 [x0,y0,x0+dispW,y0+dispH)(自动裁剪到屏内), 矩形外不写
// (调用方负责清底)。rowB/rowE=裁剪后绘制范围内的相对行号(并行条带用, 默认全部)。
// WARP期交互重合成与首帧居中合成共用。
static void compositeAt(const uint8_t* src, int iw, int ih,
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
        const uint8_t* s0 = src + (size_t)y1 * iw * 4;
        const uint8_t* s1 = src + (size_t)y2 * iw * 4;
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
static void compositeRotatedAt(const uint8_t* src, int iw, int ih,
                               uint8_t* dst, size_t dstStride,
                               int fbW, int fbH,
                               float cx, float cy,
                               float dispW, float dispH, float rotRad,
                               int gRowB = -0x7FFFFFFF,
                               int gRowE = 0x7FFFFFFF);
static void compositeFirstFit(const uint8_t* src, int iw, int ih,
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
        float rad = rotDeg * kPi / 180.0f;
        compositeRotatedAt(src, iw, ih, dst, dstStride, fbW, fbH,
                           fbW * 0.5f, fbH * 0.5f, dispW, dispH, rad);
    }
}

// 旋转合成(WARP期交互): 图片缩放到(dispW×dispH)绕中心(cx,cy)旋转rotRad,
// 目标矩形=旋转外接AABB(viewer渲染同款 bbHalf=|c|·hw+|s|·hh), 逐目标像素
// 逆旋转映射回源图双线性采样; AABB外不写(调用方清底)。
// gRowB/gRowE=屏幕全局行范围(并行条带用, 默认全部)。
static void compositeRotatedAt(const uint8_t* src, int iw, int ih,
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
            const uint8_t* s0 = src + (size_t)y1 * iw * 4;
            const uint8_t* s1 = src + (size_t)y2 * iw * 4;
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

// (#2678) UPLW先行缓冲CPU合成(条带并行) — 清底(alpha=0)+目标矩形合成, 直接写
// s.ulwlPixels(fitW×fitH×4 紧凑行)并置 ulwlValid。UPLW机先行全程CPU化: 免WARP
// 设备/staging纹理(创建+Map回读共~40ms), ULW贴屏与D3D设备无关; 阶段1首帧
// (firstFit居中)与pumpFrame交互重合成共用。调用方持pxMutex。
// rect模式(x0,y0,dispW,dispH,rot≈0)=轴对齐矩形; 旋转模式(cx,cy,rotRad)绕
// 屏幕中心(与staging路径pumpFrame几何一致)。
static void compositeUlwlLocked(int x0, int y0, float dispW, float dispH,
                                float cx, float cy, float rotRad) {
    if (s.fitW <= 0 || s.fitH <= 0 || !s.imgPixels) return;
    s.ulwlPixels.resize((size_t)s.fitW * s.fitH * 4);
    s.ulwlValid = true;
    uint8_t* base = s.ulwlPixels.data();
    const size_t stride = (size_t)s.fitW * 4;
    const int fbW = s.fitW, fbH = s.fitH;
    const uint8_t* px = s.imgPixels;
    const int iw = s.imgW, ih = s.imgH;
    const int dw = (int)(dispW + 0.5f), dh = (int)(dispH + 0.5f);
    const int kThreads = 8;
    int rows = (fbH + kThreads - 1) / kThreads;
    auto tComp0 = std::chrono::steady_clock::now();
    std::vector<std::thread> pool;
    pool.reserve(kThreads);
    for (int t = 0; t < kThreads; t++) {
        int yb = t * rows, ye = yb + rows;
        if (yb >= fbH) break;
        if (ye > fbH) ye = fbH;
        pool.emplace_back([=]() {
            memset(base + (size_t)yb * stride, 0, stride * (size_t)(ye - yb));
            if (fabsf(rotRad) < 0.01f) {
                // 条带行与绘制矩形(裁剪后)求交 → compositeAt相对行号
                const int X0 = x0 < 0 ? 0 : x0, Y0 = y0 < 0 ? 0 : y0;
                const int X1 = (x0 + dw > fbW) ? fbW : x0 + dw;
                const int Y1 = (y0 + dh > fbH) ? fbH : y0 + dh;
                if (X1 > X0 && Y1 > Y0) {
                    int rb = yb > Y0 ? yb - Y0 : 0;
                    int re = ye < Y1 ? ye - Y0 : Y1 - Y0;
                    compositeAt(px, iw, ih, base, stride, fbW, fbH,
                                x0, y0, dw, dh, rb, re);
                }
            } else {
                compositeRotatedAt(px, iw, ih, base, stride, fbW, fbH,
                                   cx, cy, dispW, dispH, rotRad, yb, ye);
            }
        });
    }
    for (auto& th : pool) th.join();
    static int s_ulwCompLogN = 0;   // #2678耗时验证(前5次)
    if (s_ulwCompLogN < 5) {
        s_ulwCompLogN++;
        double ms = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - tComp0).count();
        dbgPrint("[warpboot] UPLW CPU并行合成%d线程 %.1fms (%dx%d)\n",
                 (int)pool.size(), ms, fbW, fbH);
    }
}

// 释放当前像素(#2567: 统一 shared_ptr 持有, 引用清零即释放)。
// 调用方持有pxMutex(teardown/换图交换)。
static void freeImgPixelsLocked() {
    s.imgPixelsWic.reset();   // imgPixels 指向 holder 内部, 随持有者失效
    s.imgPixels = nullptr;
}

// (#2560) UPLW 上屏 — 复用平台层唯一实现 platformUplwPresent(主链 presentFastUplw
// 同款 DIB/DC 缓存与同一条 ULW 调用), **调用方持 pxMutex**。缓冲=fitW×fitH
// 紧凑行预乘BGRA(与主链窗口/DIB 同源 SM_CXSCREEN DIP, 零缩放; r6自算监视器物理
// 尺寸+CPU双线性=图被额外放大1.75倍的根因, 已撤销)。
static bool ulwPresentLocked(HWND hwnd) {
    if (!s.ulwlValid || s.ulwlPixels.empty()) {
        dbgPrint("[warpboot] ULW入口: 缓冲未就绪(valid=%d n=%zu)\n",
                 (int)s.ulwlValid, s.ulwlPixels.size());
        return false;
    }
    platformUplwPresent(hwnd, s.ulwlPixels.data(), s.fitW, s.fitH);
    return true;
}
// (#2678) UPLW分支已全程CPU直写 ulwlPixels(compositeUlwlLocked), 原"staging
// Map(READ)回读到紧凑行"的中转不再需要 — 已删除(免一次8MB逐行拷贝)。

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
                      int screenW, int screenH, bool embedded) {
    if (!imgPathUtf8 || !*imgPathUtf8 || fbW <= 0 || fbH <= 0) return;
    bool expect = false;
    if (!s.started.compare_exchange_strong(expect, true)) return;  // 幂等
    if (s.tornDown) return;

    std::string path = warpPathKey(imgPathUtf8);  // #2567: 归一后与主链同key
    std::thread([path, fbW, fbH, screenW, screenH, embedded]() {
        // NV kick 守卫: 本线程任何 return 路径都必须先 kick NV 主设备
        // (WARP成败不影响 — 主设备创建不容遗漏)。
        struct KickGuard {
            bool kicked = false;
            ~KickGuard() {
                if (!kicked) warpbootKickMainDevice();
            }
        } kickGuard;

        s.screenW = screenW; s.screenH = screenH;   // switchImage重算基准用
        s.embedded = embedded;   // (#2560) 内嵌显示标志(主链calcBaseSize同款分支)

        // ---- 1. 设备侧(#2678: UPLW机全程CPU化, 免WARP设备/staging纹理) ----
        // UPLW(Intel集显默认): 先行图=纯CPU合成+UpdateLayeredWindow直贴, 与
        // D3D设备无关 — 不建第二设备(免设备创建~15ms+staging Map回读~25ms,
        // 也免#2345"双WARP设备串行创建"时序), NV kick直接发(无并发D3D创建)。
        // DComp机(NV)维持原序(#2567顺序重排): WARP设备/交换链先建 → 立即kick
        // NV → 之后才解码(解码纯CPU, 慢格式不得推迟主链设备创建; D3D串行
        // 约束只需"WARP设备先建", kick后并发的是设备"使用"与纯CPU解码)。
        const bool uplw = dx11UplwActive();
        int iw = 0, ih = 0;
        int origW = 0, origH = 0;   // (#2678B) 原图尺寸(pd块外捕获, 先行几何用)
        std::shared_ptr<std::vector<uint8_t>> wicHold;
        auto freePx = [&]() {
            wicHold.reset();
        };
        if (uplw) {
            warpbootKickMainDevice();
            kickGuard.kicked = true;
        } else {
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

        // ---- 3.5 (#3494) NV主设备创建 kick 延后到阶段1就绪之后(见本线程末尾) ----
        // xin 实证: WARP staging CreateTexture2D/Map 与同进程硬件 D3D11CreateDevice
        // 并发时被阻塞至后者完成前~30ms(设备632ms→首图601ms; 设备174ms→首图220ms),
        // 首图先行形同虚设。阶段1仅 CPU 解码+WARP 一次合成, 不依赖主设备。

        if (!s.warpSc) { s.dead = true; return; }
        }

        // ---- 4. 解码首图(#2567 统一解码器) ----
        // decodeFileQuick 与主链同口径: jpg 走 WIC DCT 缩放(80MP ~100ms),
        // webp(libwebp)/avif(libavif)/fcc(首帧合成)/tiff/gif 全覆盖 — 旧版
        // stbi 解不了 webp 且 WIC 无 WebP 编解码器, .webp 先行图恒失败。
        // (#2678) 先行图口径(#3383风主令改版) = 图片fit屏幕后的显示长边
        // (quickCapForFile: 头探测毫秒级): 小图不降采样(全分辨率), 大图DCT档
        // 结果长边∈[fit,2×fit) ≥显示需求=GPU下采样显示(清晰); 探测失败回退
        // 旧"屏幕短边×0.8"。先行期交互重合成吃本像素; 主链接管后hi-res升级
        // (缓存<uploadCapDim自动触发enqueueHiResUpgrade)继续补锐。
        bool hiResPending = false;   // (#3494) 阶段1就绪后再入队, 见下
        {
            int cap = quickCapForFile(path, screenW, screenH, false);
            PixelData pd;
            bool dup = false;
            if (!pixelCacheGet(path, pd)) {
                {
                    std::lock_guard<std::mutex> lk(g_decodingMutex);
                    dup = g_decoding.count(path) != 0;
                    if (!dup) g_decoding.insert(path);
                }
                if (!dup) {
                    pd = decodeFileQuick(path, cap, /*standaloneFx=*/true);
                    {
                        std::lock_guard<std::mutex> lk(g_decodingMutex);
                        g_decoding.erase(path);
                    }
                    if (pd.pixels && pd.w > 0 && pd.h > 0)
                        pixelCachePut(path, pd);   // 主链复用: 预加载/quick零重复
                } else {
                    // 他线程在解: 轮询像素缓存至多 3s 共享成果(零重复解码)
                    for (int i = 0; i < 300 && !pixelCacheGet(path, pd); ++i) {
                        if (s.tornDown) break;   // tornDown 为普通 bool(单写多读容忍)
                        std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    }
                }
            }
            // (#3494) hi-res 延后到阶段1就绪之后入队: 入队即启动渐进解码线程,
            // 弱机启动期 CPU 饱和拖慢阶段1合成(xin 实测首图 +604ms); 首图先行优先.
            if (pd.pixels && pd.w > 0 && pd.h > 0) {
                wicHold = pd.pixels;
                iw = pd.w; ih = pd.h;
                origW = pd.origW > 0 ? pd.origW : iw;   // (#2678B) 原图捕获(回退像素)
                origH = pd.origH > 0 ? pd.origH : ih;
                hiResPending = (origW > iw || origH > ih)
                               && path.compare(0, 10, "embedded:/") != 0;
                dbgPrint("[warpboot] 阶段1像素就绪 %dx%d dup=%d\n", iw, ih, (int)dup);
            }
        }
        if (iw <= 0 || ih <= 0) {
            // (#3036) 加密档待密码非错误: 静默跳过先行图(decodeFileQuick已旁路),
            // 主链 showImage gate 弹密码框, 解锁后收割重调走完整解码。
            if (fccAwaitingPassword(path)) {
                dbgPrint("[warpboot] 加密fcc待密码, 跳过先行图: %s\n", path.c_str());
            } else {
                dbgPrint("[warpboot] 首图解码失败: %s\n", path.c_str());
            }
            freePx();
            s.dead = true;
            return;
        }

        // ---- 5. 合成首图(firstFit几何+预乘BGRA; #2557 sidecar旋转一致) ----
        if (uplw) {
            // (#2678) UPLW: CPU直合成进 ulwlPixels(条带并行), 无staging/无Map
            // (#2678B) 几何输入=原图尺寸(与主链calcBaseSize同源, 消除切换跳变)
            float dispW = 0, dispH = 0;
            firstFitDisplaySize(origW, origH, screenW, screenH, &dispW, &dispH);
            if (dispW > (float)fbW) dispW = (float)fbW;
            if (dispH > (float)fbH) dispH = (float)fbH;
            int rotDeg = readSidecarRotation(path);
            {
                std::lock_guard<std::mutex> lk(s.pxMutex);
                s.imgPixels = wicHold->data();
                s.imgPixelsWic = wicHold;
                s.imgW = iw; s.imgH = ih;
                s.imgOrigW = origW; s.imgOrigH = origH;   // (#2678B) 原图口径缓存
                s.fitW = fbW; s.fitH = fbH;
                s.baseDispW = dispW; s.baseDispH = dispH;
                s.baseRotDeg = rotDeg;
                int dw = (int)(dispW + 0.5f), dh = (int)(dispH + 0.5f);
                int x0 = (fbW - dw) / 2, y0 = (fbH - dh) / 2;   // 与MVP居中一致
                compositeUlwlLocked(x0, y0, dispW, dispH,
                                    fbW * 0.5f, fbH * 0.5f,
                                    rotDeg * kPi / 180.0f);
            }
            wicHold.reset();   // 所有权移交State
            s.ready = true;
            dbgPrint("[warpboot] 阶段1就绪(UPLW CPU直合成): %dx%d → %.0fx%.0f居中"
                     ", fb=%dx%d%s\n", iw, ih, dispW, dispH, fbW, fbH,
                     rotDeg ? " (sidecar旋转)" : "");
            // (#2678) 挂起中(解码晚于窗口创建+首次present) → 本线程直接ULW贴屏,
            // 不等NV设备创建(#2233设备已提前到main首行, 但窗口晚于解码完成时仍需
            // 直贴)。UpdateLayeredWindow与线程无关; !dx11UplwContentShown守卫:
            // 主链已上屏真实含图帧后不再回贴(防覆盖)。泵侧pumpDelayedPresent同帧
            // 竞态幂等(两贴同像素, presented单写置位, awaitPending据此早退)。
            if (s.awaitPresent && s.awaitHwnd && !dx11UplwContentShown()) {
                HWND ah = s.awaitHwnd;
                s.awaitPresent = false;
                if (presentWithHwnd(ah))
                    dbgPrint("[warpboot] 阶段1线程ULW直贴先行图(不等NV设备)\n");
            }
            if (hiResPending) enqueueHiResUpgrade(path, true);   // (#3494) 首图就绪后再入队
            freePx();
            return;
        }
        {
            float dispW = 0, dispH = 0;
            // (#2678B) 几何输入=原图尺寸(与主链calcBaseSize同源, 消除切换跳变)
            firstFitDisplaySize(origW, origH, screenW, screenH, &dispW, &dispH);
            if (dispW > (float)fbW) dispW = (float)fbW;   // 兜底钳制
            if (dispH > (float)fbH) dispH = (float)fbH;

            HRESULT hr = E_FAIL;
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
                // (#2557) sidecar基础旋转 — WARP首图与viewer首帧(rotation
                // 已从.fcc.json加载)几何一致, 接管零跳变
                int rotDeg = readSidecarRotation(path);
                compositeFirstFit(wicHold->data(), iw, ih, (uint8_t*)mp.pData, mp.RowPitch,
                                  fbW, fbH, dispW, dispH, rotDeg);
                s.warpCtx->Unmap(s.composed, 0);
                // 像素+基准几何pxMutex内写完才ready发布(switchImage线程/
                // 泵线程此后才能观察到 — happens-before成立)
                {
                    std::lock_guard<std::mutex> lk(s.pxMutex);
                    s.imgPixels = wicHold->data();  // 保留供交互重合成
                    s.imgPixelsWic = wicHold;       // 像素持有(shared_ptr)
                    s.imgW = iw; s.imgH = ih;      // 像素尺寸缓存(Rgn回退基准)
                    s.imgOrigW = origW; s.imgOrigH = origH;   // (#2678B) Rgn原图口径
                    s.fitW = fbW; s.fitH = fbH;
                    s.baseDispW = dispW; s.baseDispH = dispH;
                    s.baseRotDeg = rotDeg;
                }
                wicHold.reset();   // 所有权移交State(下方不再释放)
                s.ready = true;
                dbgPrint("[warpboot] 阶段1就绪: %dx%d → %.0fx%.0f居中, fb=%dx%d"
                         "%s\n", iw, ih, dispW, dispH, fbW, fbH,
                         rotDeg ? " (sidecar旋转)" : "");
            } else {
                dbgPrint("[warpboot] staging合成失败\n");
                if (s.composed) { s.composed->Release(); s.composed = nullptr; }
                s.dead = true;
            }
        }
        // (#3494) 阶段1就绪/失败后才 kick NV 主设备创建(DComp 分支专属, UPLW 分支
        // 已在解码前 kick 并提前 return): 让 WARP 一次合成不被同进程硬件
        // D3D11CreateDevice 阻塞; 首图先行后再建设备(接管延后但首图早).
        warpbootKickMainDevice();
        kickGuard.kicked = true;
        // (#3494) hi-res(force)在阶段1就绪/失败后入队: currentSource 尚未设置
        // (showImage 在设备创建后才跑), 绕过 self-check 让全分辨率解码与设备
        // 创建/首图接管重叠, swap 在设备就绪即发生。
        if (hiResPending) enqueueHiResUpgrade(path, true);
        // (#2345交互) 成功像素已移交State; 失败路径释放
        freePx();
    }).detach();
}

bool started() { return s.started.load(); }

bool presentWithHwnd(HWND hwnd) {
    if (!hwnd || s.tornDown || s.presented) return false;
    // 阶段1从未发起(prepareAsyncKick未调用: glb/fbx模型/视频/音乐等不在
    // WARP静态图白名单的启动) → 无先行图可等, 不挂起。否则 awaitPresent
    // 悬挂且 s.dead 永不置位(无线程), dx11Init #2604 白等满500ms超时。
    if (!s.started.load()) return false;
    // (#2345大图) 阶段1未就绪(大图解码中) — 挂起等泵重试, 不放弃
    // (放弃=WARP图永不上屏, 用户干等NV接管~2s)
    if (!s.ready.load()) {
        s.awaitHwnd = hwnd;
        s.awaitPresent = true;
        dbgPrint("[warpboot] 阶段1未就绪, 挂起重试(大图解码中)\n");
        return false;
    }
    s.hwnd = hwnd;   // (#2345交互) WARP期Rgn放开/交互用
    // (#2678) 并发护栏: 见State::presentBusy注释(占不到=他线程正在贴, 本帧放弃)
    {
        bool busy = false;
        if (!s.presentBusy.compare_exchange_strong(busy, true)) return false;
    }
    struct PresentBusyGuard {
        ~PresentBusyGuard() { s.presentBusy.store(false); }
    } presentBusyGuard;

    // (#2560任务2) UPLW(Intel真GPU默认)先行上屏分支 — DComp呈现队列被
    // UPLW禁用(dx11Init走hwndSwapChain, DComp handoff段不执行), 先行图
    // 用与主链同构的UpdateLayeredWindow直贴: LAYERED窗口即刻显示先行图,
    // 主链UPLW首帧像素流物理覆盖=无缝接管(无需handoff/root切换)。
    // 失败不走DComp兜底(LAYERED窗口CreateTargetForHwnd必败且污染状态)。
    if (dx11UplwActive()) {
        s.ulwMode = true;
        bool okUlw;
        { std::lock_guard<std::mutex> lk(s.pxMutex); okUlw = ulwPresentLocked(hwnd); }
        if (okUlw) {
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
            float rad = rot * kPi / 180.0f;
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

/// 阶段1缓存的首图原图尺寸(presentWithHwnd的Rgn计算用, #2678B与显示几何同源);
/// 未就绪返回0; orig缺失回退像素尺寸。
int warpbootLastImageSize(int* w, int* h) {
    if (s.imgW <= 0 || s.imgH <= 0) return 0;
    if (w) *w = s.imgOrigW > 0 ? s.imgOrigW : s.imgW;
    if (h) *h = s.imgOrigH > 0 ? s.imgOrigH : s.imgH;
    return 1;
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

/// (#2604) 先行图挂起中(presentWithHwnd未完成, 等待补屏)
bool awaitPending() {
    return s.awaitPresent && !s.presented && !s.tornDown;
}

// (#2604) B路径: NV设备创建快于大图解码的时序竞争 — dx11WaitDevice返回
// 后泵(pumpDelayedPresent为唯一补屏路径)死亡, awaitPresent悬挂→presented
// 永远false→先行图永不上屏→dx11Init按"无先行"初始化(DComp裸SetRoot(NV))
// = 启动期窗口透明露桌面直到主链含图帧(冷缓存4K图必现)。dx11Init在呈现
// 初始化前调用本函数有界等待补屏: presented=true→DComp机handoff(root保持
// WARP visual, 打点门含图帧后原子切换)/UPLW机先行图直贴(主链首帧物理
// 覆盖) — B并入A零闪烁。超时(图损坏/解码极慢)走原保底路径; WARP资源
// 悬挂保留不teardown(解码线程可能仍在写staging, 释放=UAF风险, 安全第一,
// 泄漏~几十MB至进程退出)。
bool waitForPresent(int timeoutMs) {
    if (!awaitPending() || s.dead.load()) return s.presented;
    ULONGLONG t0 = GetTickCount64();
    for (;;) {
        pumpDelayedPresent();
        if (!awaitPending() || s.dead.load()) break;
        if (GetTickCount64() - t0 >= (ULONGLONG)timeoutMs) break;
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) return s.presented;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        Sleep(4);
    }
    return s.presented;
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
    // (#2785) NV已接管(root已切/已拆卸) — 一切消息直通主路径: 延迟操作
    // 已消费完毕, 再记录将永无执行点; 且此期间主循环/ImGui已正常工作。
    if (s.rootSwitched) return false;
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
    case WM_RBUTTONDOWN:
        // (#2785) WARP期右键 — 记录按下沿(单击/拖动距离判定基准)。
        // 消费(不dispatch): 主循环起来后ImGui/主路径不得收到右键消息
        // (input_handler对物理右键轮询另有门卫, 消息侧成对吃掉防残留)。
        s.rmbDownT = GetTickCount64();
        s.rmbDownX = (float)(short)LOWORD(msg->lParam);
        s.rmbDownY = (float)(short)HIWORD(msg->lParam);
        return true;
    case WM_RBUTTONUP: {
        // (#2785) 右键单击 → 记录延迟操作, DX正式图接管后弹主右键菜单
        // (ImGui渲染, WARP期不可用)。判定口径与主路径input_handler一致:
        // 快速松开(<0.3s)+无拖动(<dragThreshold); 菜单坐标=释放位置。
        // 单槽覆盖: 后续延迟操作(含新的右键)覆盖本次。
        ULONGLONG now = GetTickCount64();
        ULONGLONG downT = s.rmbDownT;
        float x = (float)(short)LOWORD(msg->lParam);
        float y = (float)(short)HIWORD(msg->lParam);
        float dist = sqrtf((x - s.rmbDownX) * (x - s.rmbDownX) +
                           (y - s.rmbDownY) * (y - s.rmbDownY));
        s.rmbDownT = 0;
        if (downT != 0 && now - downT < 300 && dist < g_config.dragThreshold) {
            s.pending.kind = PendingOp::ContextMenu;
            s.pending.menuX = x;
            s.pending.menuY = y;
            s.pending.action.clear();
            dbgPrint("[warpboot] 右键单击(%.0f,%.0f) — 已记录, 接管后弹菜单\n",
                     x, y);
        }
        return true;
    }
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
        // Shift按下=1显示像素步进(参考边=基准显示长边×userScale, 精确±1px)。
        // 消费(不dispatch): 滞留到主循环会被ImGui二次缩放(双倍)
        float d = (float)(short)HIWORD(msg->wParam);
        const bool shift = (LOWORD(msg->wParam) & MK_SHIFT) != 0 ||
                           inputcore::keyDown(VK_SHIFT);  // (#3049) 统一核心Shift态
        const float baseFactor = powf(1.1f, d / 120.0f);
        {
            std::lock_guard<std::mutex> lk(s.pxMutex);
            float factor = baseFactor;
            if (shift && d != 0.0f) {
                float refPx = std::max(s.baseDispW, s.baseDispH) * s.userScale;
                float stepPx = std::max(1.0f, fabsf(d) / 120.0f);
                factor = wheelPixelStepFactor(refPx, d > 0.0f ? 1 : -1, stepPx,
                                              baseFactor);
            }
            s.userScale *= factor;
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
            auto acts = keybinds().findActions(
                BindInputType::Keyboard, glfwKey, mods);
            for (const std::string& act : acts) {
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
                // (#2785) 其余动作(Ctrl+E编辑图片/开关面板/文件操作等)
                // WARP期无法支持 — 记录延迟操作(单槽覆盖, 只留最后一个),
                // DX正式图接管后经主路径同分发链(executeUIActionNow)执行。
                s.pending.kind = PendingOp::Action;
                s.pending.action = act;
                s.pending.menuX = s.pending.menuY = 0;
            }
            if (!acts.empty())
                return true;   // 整键消费: 滞留主循环会被键绑定二次处理(重复执行)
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
    if (!s.imgPixels || s.baseDispW <= 0 || s.baseDispH <= 0) return;
    // 目标矩形 = viewer渲染同款几何: 中心(屏中+用户偏移), 尺寸(基准×用户缩放)
    float dispW = s.baseDispW * s.userScale;
    float dispH = s.baseDispH * s.userScale;
    float cx = s.fitW * 0.5f + s.userOffX;
    float cy = s.fitH * 0.5f + s.userOffY;
    // (#2557) 总角度=sidecar基础旋转+用户交互累计
    float rotRad = (s.baseRotDeg + s.userRot) * kPi / 180.0f;
    if (s.ulwMode) {
        // (#2678) UPLW: CPU直写 ulwlPixels(条带并行)→ULW直贴, 无staging/Map
        // (旧实现内部曾再锁同一把非递归锁=永久阻塞, 风主"交互完全无效"根因
        // 之一, 现合成+贴屏一体持锁零重入)
        int ix0 = (int)(cx - dispW * 0.5f), iy0 = (int)(cy - dispH * 0.5f);
        compositeUlwlLocked(ix0, iy0, dispW, dispH, cx, cy, rotRad);
        ulwPresentLocked(s.hwnd);
        return;
    }
    if (!s.composed || !s.warpSc || !s.warpCtx) return;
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
        uint8_t* px = s.imgPixels;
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
    std::string path = warpPathKey(pathUtf8);  // #2567: 归一后与主链同key
    // 代次抢占: 快速连按next/prev时只留最后一次的解码结果
    uint64_t mySeq = s.imgSeq.fetch_add(1) + 1;
    std::thread([path, mySeq]() {
        // ---- 解码(#2567 统一解码器, 阶段1同款: decodeFileQuick + 像素缓存共享) ----
        int iw = 0, ih = 0;
        int origW = 0, origH = 0;   // (#2678B) 原图尺寸(pd块外捕获)
        std::shared_ptr<std::vector<uint8_t>> wicHold;
        {
            // (#2678→#3383) 与阶段1同款fit-aware快速档(quickCapForFile navFit
            // 口径: 显示≤屏×(1-2·fitMargin)不放大), 先行期连按next/prev逐张
            // 秒换; hi-res补锐由主链接管路径负责
            int cap = quickCapForFile(path, s.screenW, s.screenH, true);
            PixelData pd;
            if (!pixelCacheGet(path, pd)) {
                bool dup = false;
                {
                    std::lock_guard<std::mutex> lk(g_decodingMutex);
                    dup = g_decoding.count(path) != 0;
                    if (!dup) g_decoding.insert(path);
                }
                if (!dup) {
                    pd = decodeFileQuick(path, cap, /*standaloneFx=*/true);
                    {
                        std::lock_guard<std::mutex> lk(g_decodingMutex);
                        g_decoding.erase(path);
                    }
                    if (pd.pixels && pd.w > 0 && pd.h > 0) pixelCachePut(path, pd);
                } else {
                    for (int i = 0; i < 300 && !pixelCacheGet(path, pd); ++i) {
                        if (s.tornDown) break;
                        std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    }
                }
            }
            if (pd.pixels && pd.w > 0 && pd.h > 0) {
                wicHold = pd.pixels;
                iw = pd.w; ih = pd.h;
                origW = pd.origW > 0 ? pd.origW : iw;   // (#2678B) 原图捕获(回退像素)
                origH = pd.origH > 0 ? pd.origH : ih;
            }
        }
        auto freePx = [&]() { wicHold.reset(); };
        if (iw <= 0 || ih <= 0) {
            // (#3036) 加密档待密码: 保持当前图静默(非错误), 接管后 gate 弹密码框
            if (!fccAwaitingPassword(path))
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
        // (#2678B) 口径与主链calcBaseSize严格同源: firstFit未消费(启动极早期
        // 导航)=全屏适应无margin; 已消费(启动首图加载时置false)=WARP期常规导航
        // 走fitMargin口径 — 旧版恒firstFit口径致接管后跳变(残留根治)。
        if (g_viewer.firstFit)
            firstFitDisplaySize(origW, origH, s.screenW, s.screenH, &dispW, &dispH);
        else
            navFitDisplaySize(origW, origH, s.screenW, s.screenH, &dispW, &dispH);
        if (dispW > (float)s.fitW) dispW = (float)s.fitW;   // 兜底钳制
        if (dispH > (float)s.fitH) dispH = (float)s.fitH;
        {
            std::lock_guard<std::mutex> lk(s.pxMutex);
            if (s.tornDown || mySeq != s.imgSeq.load()) {   // double-check
                freePx();
                return;
            }
            freeImgPixelsLocked();      // 释放旧像素(来源感知)
            s.imgPixels = wicHold->data();
            s.imgPixelsWic = wicHold;
            s.imgW = iw; s.imgH = ih;
            s.imgOrigW = origW; s.imgOrigH = origH;   // (#2678B) 原图口径(Rgn同源)
            s.baseDispW = dispW; s.baseDispH = dispH;   // 新基准
            s.baseRotDeg = readSidecarRotation(path);   // (#2557) 新图sidecar旋转
            s.userOffX = 0; s.userOffY = 0;             // 换图几何清零
            s.userScale = 1.0f;
            s.userRot = 0;
            s.geomDirty = true;   // 泵pumpFrame重合成上屏
            wicHold.reset();      // 所有权移交State
        }
        dbgPrint("[warpboot] WARP期换图: %dx%d → %.0fx%.0f rot=%d (%s)\n",
                 iw, ih, dispW, dispH, s.baseRotDeg, path.c_str());
    }).detach();
}

// (#2785) 交出并清空延迟操作 — main_dx11接管点(含图NV帧稳定前台)调用,
// 右键菜单/键位动作在DX正式图上实际执行。泵与接管点同为主线程, 无需锁。
bool consumePendingOp(PendingOp* out) {
    if (out) *out = PendingOp{};      // 默认空
    if (s.pending.kind == PendingOp::None) return false;
    if (out) *out = std::move(s.pending);
    s.pending = PendingOp{};          // 移出后复位槽位
    return true;
}

// (#2785) WARP先行交互活跃 = 先行图呈现中且NV未接管。root切换(SetRoot+
// Commit)后DX正式图已在前台, 残留的holdsPresentation窗口(等DWM稳定引用
// 的teardown倒数几帧)内一切输入应走主路径 — 延迟操作已消费完毕, 再记录
// 将永无执行点(丢失)。
bool interactionActive() {
    return s.presented && !s.tornDown && !s.rootSwitched;
}

}  // namespace warpboot
