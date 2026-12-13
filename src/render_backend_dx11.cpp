// ============================================================================
// fcc DX11 渲染后端 — render::Backend 实现
// D3D11 HLSL 着色器, 纹理/网格管理, 预乘 Alpha 混合
// ============================================================================
#include "crt_safe.h"
#include "render_backend.h"


#include "dx11_context.h"
#include "scene_snapshot.h" // (#2563) 主RT矩形合成→共享快照区域失效
#include "dx11_slot_audit.h" // (#2948) 着色器槽位审计(状态泄漏自动检测报错)
#include "log.h"
#include "shader_manager.h"  // shader 外部化+热重载
#include "main_dispatch.h"   // #2228 fcc::mainThreadPost (bg编译→主线程换装)
#include "shader_build_boilerplate.h"   // #3112 五件套样板
#include "dx11_texture_api.h"           // #3168 项12: extern C 纹理接口单一声明源(定义在本文件尾部)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <dxgi.h>      // IDXGIResource/GetSharedHandle (#2351 worker共享句柄)
#include <d3d11.h>
#include <d3d11_3.h>
#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <cstdio>
#include <cstring>
#include <vector>
#include <unordered_map>
#include <atomic>    // #2228 render组bg编译原子闸
#include <memory>    // std::make_shared
#include <thread>    // #2228 后台编译派发
#include <mutex>     // std::once_flag(上传微基准一次性派发)
#include <string>
#include <chrono>    // #2351 staging探针分段计时
#include <algorithm> // std::min (#2351 分带上传)



namespace render {


Backend* g_backend = nullptr;

// HLSL 着色器源码
// 顶点着色器: 支持从compute shader输出缓冲读取变形位置
// 当g_DeformEnabled=1时, 使用StructuredBuffer中的位置替换原始位置
// shader 外部化 — 源码见 res/shaders/hlsl/render/vs.hlsl (shaderMgr 加载+热重载)
static const char* kVS() { return shaderMgr::getSource("hlsl/render/vs.hlsl", "render"); }
// shader 外部化 — 源码见 res/shaders/hlsl/render/ps.hlsl (shaderMgr 加载+热重载)
static const char* kPS() { return shaderMgr::getSource("hlsl/render/ps.hlsl", "render"); }
// DX11 纹理池
struct DX11Tex { ID3D11Texture2D* tex=nullptr; ID3D11ShaderResourceView* srv=nullptr; int w=0,h=0; bool dynamic=false;
                 bool external=false; };   // F#2173: external=外部SRV直挂条目(纹理/SRV归owner, 本池只登记)
std::unordered_map<uint32_t, DX11Tex> g_dx11Textures;
uint32_t g_nextTexId = 1;

// (#2351) worker 上传专属设备（同 adapter、worker 线程专属使用=无跨线程；
// 私有提交队列使 Map+DMA 不占主线程/runtime 锁 — mpv/gpu_scene worker 同构）。
static ID3D11Device* g_uploadDev = nullptr;
static ID3D11DeviceContext* g_uploadCtx = nullptr;

// 懒建 worker 专属设备（仅 worker 线程调用；adapter 与主设备一致）
static ID3D11Device* ensureUploadDevice() {
    if (g_uploadDev) return g_uploadDev;
    if (!g_dx11.device) return nullptr;
    IDXGIDevice* dxgiDev = nullptr;
    IDXGIAdapter* ad = nullptr;
    if (SUCCEEDED(g_dx11.device->QueryInterface(__uuidof(IDXGIDevice),
                                                (void**)&dxgiDev)) && dxgiDev) {
        dxgiDev->GetAdapter(&ad);
        dxgiDev->Release();
    }
    if (!ad) return nullptr;   // 主设备拿不到 adapter = 无 worker 路径(调用方回退)
    D3D_FEATURE_LEVEL fls[] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0 };
    D3D_FEATURE_LEVEL fl;
    // (#2354) 诊断: 入口+失败hr打印 — xin铁证此调用在Intel上永不返回,
    // 静默nullptr无从判读"卡死vs失败vs未启动"
    LOGD("[上传] worker专属设备创建中(首job)...\n");
    HRESULT hr = D3D11CreateDevice(ad, D3D_DRIVER_TYPE_UNKNOWN, nullptr,
        D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        fls, 2, D3D11_SDK_VERSION, &g_uploadDev, &fl, &g_uploadCtx);
    ad->Release();
    if (FAILED(hr) || !g_uploadDev) {
        g_uploadDev = nullptr;
        LOGW("[上传] worker专属设备创建失败 hr=0x%08X → 回退同步\n", (unsigned)hr);
        return nullptr;
    }
    LOGI("[上传] worker专属设备已建(私有DMA队列)\n");
    return g_uploadDev;
}

// ── 延迟纹理销毁(帧内安全) ──
// ImGui draw data 本帧录制后引用SRV裸指针; 在ImGui frame内(UI回调/插件render)
// 销毁纹理时, Present前驱动仍会解引用这些SRV → NVIDIA驱动AV(nvwgf2umx 0x300fba)。
// 方案: destroyTexture将对象移入retire队列, 下一帧beginFrame(上一帧已Present
// 完毕, 所有GPU引用已解除)再真正Release。两代队列保证至少隔一帧。
// external条目不进retire(SRV生命周期归owner, 摘map即完事 — 指针仍有效)。
static std::vector<DX11Tex> g_texRetireNow;   // 待释放(下一帧flush)
static std::vector<DX11Tex> g_texRetirePrev;  // 上一代(本帧flush后清空)
// 纹理实际字节(GetDesc 取真实格式/尺寸 — 统计取证用, 不依赖创建点记账)
static size_t dx11TexBytes(ID3D11Texture2D* t) {
    if (!t) return 0;
    D3D11_TEXTURE2D_DESC d;
    t->GetDesc(&d);
    size_t bpp = 4;
    switch (d.Format) {
        case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_R8G8_UNORM: bpp = 1; break;
        case DXGI_FORMAT_R16G16B16A16_FLOAT: bpp = 8; break;
        case DXGI_FORMAT_R32G32B32A32_FLOAT: bpp = 16; break;
        default: break;   // RGBA8 等按4字节
    }
    return (size_t)d.Width * d.Height * bpp * d.ArraySize * d.MipLevels;
}

void dx11FlushRetiredTextures() {
    // 字节预算排空: Release 是驱动调用, 成本与纹理字节成正比(#2351 Intel核显
    // 批量爆发=100-200ms spike)。旧"每帧固定4条"在逐层光栅风暴下(编辑器全页
    // 工程数百条/帧创建+销毁)积压无界 → RSS 线性暴涨(实测21GB/min, 193GB)。
    // 改为每帧至多释放 kBytesPerFlush; 积压超 kHighWater 时按比例加速排空。
    constexpr size_t kBytesPerFlush = 48u << 20;   // 每帧上限48MB
    constexpr size_t kHighWater = 512u << 20;      // 积压>512MB → 排空提速
    size_t backlog = 0;
    for (auto& e : g_texRetirePrev) backlog += dx11TexBytes(e.tex);
    size_t budget = backlog > kHighWater ? std::max(kBytesPerFlush, backlog / 8)
                                         : kBytesPerFlush;
    size_t n = 0, released = 0;
    while (n < g_texRetirePrev.size() && released < budget) {
        released += dx11TexBytes(g_texRetirePrev[n].tex);
        n++;
    }
    for (size_t i = 0; i < n; i++) {
        SAFE_RELEASE(g_texRetirePrev[i].srv);
        SAFE_RELEASE(g_texRetirePrev[i].tex);
    }
    if (n < g_texRetirePrev.size())
        g_texRetirePrev.erase(g_texRetirePrev.begin(), g_texRetirePrev.begin() + (long)n);
    else
        g_texRetirePrev.clear();
    g_texRetirePrev.swap(g_texRetireNow);

}

// Krita-style dab brush shaders
// shader 外部化 — 源码见 res/shaders/hlsl/render/brush_vs.hlsl (shaderMgr 加载+热重载)
static const char* kBrushVSSrc() { return shaderMgr::getSource("hlsl/render/brush_vs.hlsl", "render"); }
// shader 外部化 — 源码见 res/shaders/hlsl/render/brush_ps.hlsl (shaderMgr 加载+热重载)
static const char* kBrushPSSrc() { return shaderMgr::getSource("hlsl/render/brush_ps.hlsl", "render"); }
// ============================================================================
// GPU 调光调色/滤镜 Shaders
// ============================================================================

// 全屏quad顶点着色器: 4顶点覆盖整个NDC空间
// shader 外部化 — 源码见 res/shaders/hlsl/render/adjust_vs.hlsl (shaderMgr 加载+热重载)
static const char* kAdjustVSSrc() { return shaderMgr::getSource("hlsl/render/adjust_vs.hlsl", "render"); }
// 调光调色像素着色器: HDR/亮度对比度/HSL/色阶/色彩平衡/锐化/噪点/暗角
// 所有操作按顺序应用，单pass完成 (模糊除外)
// shader 外部化 — 源码见 res/shaders/hlsl/render/adjust_ps.hlsl (shaderMgr 加载+热重载)
static const char* kAdjustPSSrc() { return shaderMgr::getSource("hlsl/render/adjust_ps.hlsl", "render"); }
// Separable高斯模糊像素着色器
// direction: 0=水平, 1=垂直; radius通过cbuffer传入
// shader 外部化 — 源码见 res/shaders/hlsl/render/blur_ps.hlsl (shaderMgr 加载+热重载)
static const char* kBlurPSSrc() { return shaderMgr::getSource("hlsl/render/blur_ps.hlsl", "render"); }
// GPU高质量重采样像素着色器 (#2531 画布缩放原图)
// Lanczos3可分离单轴pass: 缩放核宽度+预乘alpha+抗振铃钳制
// shader 外部化 — 源码见 res/shaders/hlsl/render/resize_ps.hlsl (shaderMgr 加载+热重载)
static const char* kResizePSSrc() { return shaderMgr::getSource("hlsl/render/resize_ps.hlsl", "render"); }
// ============================================================================
// GPU 美颜 Shaders
// ============================================================================

// 美颜 bilateral 磨皮: 边缘保持平滑 (单pass, 5x5邻域)
// 不同于高斯模糊, bilateral考虑颜色差异: 颜色相近的像素权重高, 颜色差异大的权重低
// 这样可以平滑皮肤纹理而保留五官边缘
// shader 外部化 — 源码见 res/shaders/hlsl/render/beauty_smooth_ps.hlsl (shaderMgr 加载+热重载)
static const char* kBeautySmoothPSSrc() { return shaderMgr::getSource("hlsl/render/beauty_smooth_ps.hlsl", "render"); }
// 美颜调色: 美白/红润/锐化/亮眼 (在磨皮后应用)
// shader 外部化 — 源码见 res/shaders/hlsl/render/beauty_adjust_ps.hlsl (shaderMgr 加载+热重载)
static const char* kBeautyAdjustPSSrc() { return shaderMgr::getSource("hlsl/render/beauty_adjust_ps.hlsl", "render"); }
// GPU反色光标 shader源码 (在namespace render内, 供DX11Backend和precompile使用)
// shader 外部化 — 源码见 res/shaders/hlsl/render/cursor_vs.hlsl (shaderMgr 加载+热重载)
static const char* kCursorVSSrc() { return shaderMgr::getSource("hlsl/render/cursor_vs.hlsl", "render"); }
// shader 外部化 — 源码见 res/shaders/hlsl/render/cursor_ps.hlsl (shaderMgr 加载+热重载)
static const char* kCursorPSSrc() { return shaderMgr::getSource("hlsl/render/cursor_ps.hlsl", "render"); }

// (#2737) 编辑器pass族 blob — Dx11RenderShaderBuild(dx11_context.h)为公共结构
// 不便扩字段, 文件内静态持有; 复用render组同一原子闸(s_renderBgGate)
// 保证同时至多一批编译在飞: bg编译线程写入 → 主线程adopt消费(经
// mainThreadPost/dispatchFxGroup建立happens-before)。
struct EditorPassBlobs {
    ID3DBlob* eraseClipB = nullptr;   // hlsl/render/erase_clip_ps.hlsl
    ID3DBlob* compositeB = nullptr;   // hlsl/render/composite_tex_ps.hlsl
    ID3DBlob* eraseTexB = nullptr;    // hlsl/render/erase_tex_ps.hlsl (#14072-7)
    ID3DBlob* eraseCovB = nullptr;    // hlsl/render/erase_cov_ps.hlsl (#2852)
    ID3DBlob* maskUnionB = nullptr;   // hlsl/render/mask_union_ps.hlsl
    ID3DBlob* maskCombineB = nullptr; // hlsl/render/mask_combine_ps.hlsl (#2849)
    ID3DBlob* alphaMaskB = nullptr;   // hlsl/render/alpha_to_mask_ps.hlsl
    ID3DBlob* floodCsB = nullptr;     // hlsl/render/flood_fill_cs.hlsl (#2741①)
    ID3DBlob* floodPsB = nullptr;     // hlsl/render/flood_fill_ps.hlsl (#2741①)
    ID3DBlob* textPsB = nullptr;      // hlsl/render/text_glyph_ps.hlsl  (#2741②)
    ID3DBlob* polyPsB = nullptr;      // hlsl/render/poly_coverage_ps.hlsl (#2741④)
    ID3DBlob* polyCsB = nullptr;      // hlsl/render/poly_coverage_cs.hlsl (#3191逐行精确)
    ID3DBlob* filterMiscB = nullptr;  // hlsl/render/filter_misc_ps.hlsl (#2741④)
    ID3DBlob* pasteApplyB = nullptr;  // hlsl/render/paste_apply_ps.hlsl (#2743)
    ID3DBlob* maskBlendB = nullptr;   // hlsl/render/adjust_mask_blend_ps.hlsl (#2749)
    ID3DBlob* vectorShadeB = nullptr; // hlsl/render/vector_shade_ps.hlsl (#2820)
    ID3DBlob* displaceB = nullptr;    // hlsl/render/svg_displace_ps.hlsl (#3199)
    void release() {
        if (eraseClipB) eraseClipB->Release();
        if (compositeB) compositeB->Release();
        if (eraseTexB) eraseTexB->Release();   // (#2849) 补漏: 热重载残留泄漏
        if (eraseCovB) eraseCovB->Release();
        if (maskUnionB) maskUnionB->Release();
        if (maskCombineB) maskCombineB->Release();
        if (alphaMaskB) alphaMaskB->Release();
        if (floodCsB) floodCsB->Release();
        if (floodPsB) floodPsB->Release();
        if (textPsB) textPsB->Release();
        if (polyPsB) polyPsB->Release();
        if (polyCsB) polyCsB->Release();
        if (filterMiscB) filterMiscB->Release();
        if (pasteApplyB) pasteApplyB->Release();
        if (maskBlendB) maskBlendB->Release();
        if (vectorShadeB) vectorShadeB->Release();   // (#2820)

        *this = EditorPassBlobs{};
    }
};
static EditorPassBlobs s_editorPassBlobs;

// 全屏 alpha-blend 叠加渲染 shader 对象 (声明提前, 热重载释放用;
// 实际创建/绘制在文件后部 dx11DrawTexturedRectMasked)
static ID3D11VertexShader* s_overlayVS = nullptr;
static ID3D11VertexShader* s_overlayVSFlip = nullptr;
static ID3D11PixelShader* s_overlayPS = nullptr;

class DX11Backend : public Backend {
public:
    bool init(void*, const BackendConfig& cfg) override {
        m_cfg = cfg;
        if (!g_dx11.device) { LOGW("[DX11后端] DX11 设备未初始化\n"); return false; }
        if (!compileShaders()) return false;
        D3D11_BLEND_DESC bd = {};
        bd.RenderTarget[0].BlendEnable = TRUE;
        bd.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
        bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        g_dx11.device->CreateBlendState(&bd, &m_blendState);

        // 橡皮擦混合: dst *= (1 - srcAlpha), src贡献为0
        // SrcBlend=ZERO, DestBlend=INV_SRC_ALPHA → dst = 0*src + dst*(1-srcA)
        D3D11_BLEND_DESC ebd = {};
        ebd.RenderTarget[0].BlendEnable = TRUE;
        ebd.RenderTarget[0].SrcBlend = D3D11_BLEND_ZERO;
        ebd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        ebd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        ebd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
        ebd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        ebd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        ebd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        g_dx11.device->CreateBlendState(&ebd, &m_eraseBlendState);

        // (#2738) 擦除裁剪straight变体: 只调制A, RGB保持原值(straight存储的
        // 层纹理; 上面的rgb同乘版供预乘RT——renderMesh管线产物空间)
        D3D11_BLEND_DESC eabd = ebd;
        eabd.RenderTarget[0].DestBlend = D3D11_BLEND_ONE;   // rgb: dst不变
        g_dx11.device->CreateBlendState(&eabd, &m_eraseClipAlphaBlend);

        D3D11_SAMPLER_DESC sd = {};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        g_dx11.device->CreateSamplerState(&sd, &m_samplerState);
        // WRAP采样器 (棋盘格平铺)
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
        g_dx11.device->CreateSamplerState(&sd, &m_samplerWrap);
        // POINT采样器 (像素点对点, 编辑器>=100%缩放)
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
        g_dx11.device->CreateSamplerState(&sd, &m_samplerPoint);

        D3D11_RASTERIZER_DESC rd = {};
        rd.FillMode = D3D11_FILL_SOLID; rd.CullMode = D3D11_CULL_NONE; rd.DepthClipEnable = FALSE;
        g_dx11.device->CreateRasterizerState(&rd, &m_rasterizerState);
        // (#2678) scissor变体: 保留模式脏矩形渲染(编辑器画笔只重画改动区域)
        rd.ScissorEnable = TRUE;
        g_dx11.device->CreateRasterizerState(&rd, &m_rasterizerStateScissor);
        return true;
    }

    void shutdown() override {
        for (auto& [id, m] : m_meshes) { SAFE_RELEASE(m.vb); SAFE_RELEASE(m.ib); }
        m_meshes.clear();
        for (auto& [id, t] : g_dx11Textures) { SAFE_RELEASE(t.srv); SAFE_RELEASE(t.tex); }
        g_dx11Textures.clear();
        // retire队列一并释放(进程关闭路径, 无需隔帧)
        for (auto& t : g_texRetireNow) { SAFE_RELEASE(t.srv); SAFE_RELEASE(t.tex); }
        g_texRetireNow.clear();
        for (auto& t : g_texRetirePrev) { SAFE_RELEASE(t.srv); SAFE_RELEASE(t.tex); }
        g_texRetirePrev.clear();
        dx11slot::unregisterShader(m_vs);   // (#2948) 设备/后端关闭: 清登记
        dx11slot::unregisterShader(m_ps);
        SAFE_RELEASE(m_vs); SAFE_RELEASE(m_ps);
        SAFE_RELEASE(m_inputLayout);
        SAFE_RELEASE(m_vsBlob);
        SAFE_RELEASE(m_blendState); SAFE_RELEASE(m_eraseBlendState); SAFE_RELEASE(m_samplerState); SAFE_RELEASE(m_rasterizerState); SAFE_RELEASE(m_rasterizerStateScissor); SAFE_RELEASE(m_samplerWrap); SAFE_RELEASE(m_samplerPoint);
        SAFE_RELEASE(m_eraseClipAlphaBlend);   // (#2738)
        SAFE_RELEASE(m_cbufVS); SAFE_RELEASE(m_cbufPS);
        if (m_deformCB) { m_deformCB->Release(); m_deformCB = nullptr; }
        // GPU画笔资源
        SAFE_RELEASE(m_brushVS); SAFE_RELEASE(m_brushPS);
        SAFE_RELEASE(m_brushCB);
        SAFE_RELEASE(m_brushVB);
        SAFE_RELEASE(m_brushIL);
        for (int i = 0; i < 16; i++) {
            SAFE_RELEASE(m_brushPaintBlend[i]);
            SAFE_RELEASE(m_brushAirbrushBlend[i]);
            SAFE_RELEASE(m_brushEraseBlend[i]);
            SAFE_RELEASE(m_gradBlend[i]);
        }
        SAFE_RELEASE(m_brushRS); SAFE_RELEASE(m_brushRSNoScissor);
        SAFE_RELEASE(m_warpPS); SAFE_RELEASE(m_premulPS); SAFE_RELEASE(m_warpCB);
        SAFE_RELEASE(m_premulCB);
        for (auto& [id, rtv] : g_brushRTVs) { SAFE_RELEASE(rtv); }
        g_brushRTVs.clear();
        // GPU调光调色资源
        SAFE_RELEASE(m_adjustVS); SAFE_RELEASE(m_adjustPS); SAFE_RELEASE(m_blurPS);
        SAFE_RELEASE(m_adjustCB); SAFE_RELEASE(m_blurCB);
        SAFE_RELEASE(m_resizePS); SAFE_RELEASE(m_resizeCB);
        SAFE_RELEASE(m_fullscreenVB); SAFE_RELEASE(m_adjustIL);
        SAFE_RELEASE(m_adjustBlend);
        // GPU美颜资源
        SAFE_RELEASE(m_beautySmoothPS); SAFE_RELEASE(m_beautyAdjustPS);
        SAFE_RELEASE(m_beautySmoothCB); SAFE_RELEASE(m_beautyAdjustCB);
        // (#2737) 编辑器pass族
        SAFE_RELEASE(m_eraseClipPS); SAFE_RELEASE(m_compositePS);
        SAFE_RELEASE(m_eraseTexPS); SAFE_RELEASE(m_eraseTexCB);
        SAFE_RELEASE(m_eraseCovPS); SAFE_RELEASE(m_eraseCovCB);   // (#2852)
        SAFE_RELEASE(m_maskUnionPS); SAFE_RELEASE(m_alphaMaskPS);
        SAFE_RELEASE(m_eraseClipCB); SAFE_RELEASE(m_compositeCB);
        SAFE_RELEASE(m_maskUnionCB);
        SAFE_RELEASE(m_maskCombinePS); SAFE_RELEASE(m_maskCombineCB);   // (#2849)
        SAFE_RELEASE(m_maskCarveBlend);
        SAFE_RELEASE(m_pasteApplyPS); SAFE_RELEASE(m_pasteApplyCB);   // (#2743)
        SAFE_RELEASE(m_maskBlendPS); SAFE_RELEASE(m_maskBlendCB);     // (#2749)
        for (int i = 0; i < 16; i++) SAFE_RELEASE(m_compositeBlend[i]);
        for (int i = 0; i < 2; i++) SAFE_RELEASE(m_maskUnionBlend[i]);
        // (#2741) Wave3
        SAFE_RELEASE(m_floodCS); SAFE_RELEASE(m_floodApplyPS);
        SAFE_RELEASE(m_textPS); SAFE_RELEASE(m_polyPS);
        SAFE_RELEASE(m_filterMiscPS); SAFE_RELEASE(m_filterMiscCB);
        SAFE_RELEASE(m_floodCB); SAFE_RELEASE(m_floodApplyCB);
        SAFE_RELEASE(m_textCB); SAFE_RELEASE(m_textVB); m_textVBCap = 0;
        SAFE_RELEASE(m_polyCB);
        SAFE_RELEASE(m_vectorPS); SAFE_RELEASE(m_vectorCB);   // (#2820) 矢量上色pass
        SAFE_RELEASE(m_displacePS); SAFE_RELEASE(m_displaceCB);   // (#3199) fur像素域位移
        SAFE_RELEASE(m_vectorStopsCB);   // (#3040①) SVG多stop表CB
        SAFE_RELEASE(m_vectorShadeBlend);   // (#2878) straight over
        for (int i = 0; i < kPolyEdgeSlots; i++) {
            SAFE_RELEASE(m_polyEdgeBuf[i]); SAFE_RELEASE(m_polyEdgeSRV[i]);
            m_polyEdgeCap[i] = 0;
        }
        m_polyEdgeSlot = 0;
        for (int i = 0; i < 4; i++) {
            SAFE_RELEASE(m_warpArrBuf[i]); SAFE_RELEASE(m_warpArrSRV[i]);
            m_warpArrCap[i] = 0;
        }
        releaseFloodBuffers();
    }
    void resize(int w, int h) override { dx11Resize(w, h); }
    void beginFrame() override { dx11BeginFrame(); }
    void endFrame() override {}
    void clear(float r, float g, float b, float a) override { dx11Clear(r, g, b, a); }
    void clearCurrentTarget(float r, float g, float b, float a) override {
        // 清除当前OMSetRenderTargets绑定的RTV (用于beginPaintTarget后的清除)
        ID3D11RenderTargetView* rtv = nullptr;
        g_dx11.context->OMGetRenderTargets(1, &rtv, nullptr);
        if (rtv) {
            float color[4] = { r, g, b, a };
            g_dx11.context->ClearRenderTargetView(rtv, color);
            rtv->Release();
        }
    }
    void setForceOpaque(bool v) override { m_forceOpaque = v ? 1.0f : 0.0f; }
    void setTexFlipY(bool v) override { (void)v; }
    void setNearestFilter(bool v) override { m_nearestFilter = v; }
    void setTileMode(bool v) override { m_tileMode = v; }
    void setCheckerMode(bool v, float sx, float sy) override { m_checkerMode = v ? 1.0f : 0.0f; m_checkerScaleX = sx; m_checkerScaleY = sy; }
    void setBlendMode(int mode) override { m_blendMode = mode; }
    int getBlendMode() override { return m_blendMode; }

    // VR 立体重投影参数（equirect 贴球 + 透视相机）, renderMesh 时写入 PS cbuffer
    void setVrViewParams(int projMode, float yawDeg, float pitchDeg,
                         float tanHalfFov, float eyeHalfRad, float winAspect,
                         float outProj) override {
        m_vrProjMode = projMode;
        m_vrYaw = yawDeg;
        m_vrPitch = pitchDeg;
        m_vrTanHalf = tanHalfFov;
        m_vrEyeHalf = eyeHalfRad;
        m_vrAspect = winAspect;
        m_vrOutProj = outProj;
    }

    TexHandle createTexture(const uint8_t* rgba, int w, int h) override {
        if (!rgba || w <= 0 || h <= 0) return INVALID_TEX;
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA srd = {}; srd.pSysMem = rgba; srd.SysMemPitch = w * 4;
        DX11Tex e;
        // (#2345) 分段计时 — 本路径应为ms级快路径(实测3840直写13~33ms本底);
        // >100ms = 驱动被并发线程(粒子init/atlas上传/字体扫描)或他进程占满。
        auto tC0 = std::chrono::steady_clock::now();
        if (FAILED(g_dx11.device->CreateTexture2D(&td, &srd, &e.tex))) return INVALID_TEX;
        auto tC1 = std::chrono::steady_clock::now();
        D3D11_SHADER_RESOURCE_VIEW_DESC svd = {};
        svd.Format = td.Format; svd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; svd.Texture2D.MipLevels = 1;
        if (FAILED(g_dx11.device->CreateShaderResourceView(e.tex, &svd, &e.srv))) { e.tex->Release(); return INVALID_TEX; }
        auto tC2 = std::chrono::steady_clock::now();
        double msTot = std::chrono::duration<double, std::milli>(tC2 - tC0).count();
        if (msTot > 100.0) {
            double msTex = std::chrono::duration<double, std::milli>(tC1 - tC0).count();
            double msSrv = std::chrono::duration<double, std::milli>(tC2 - tC1).count();
            LOGW("[纹理上传] 主线程CreateTexture慢: %dx%d 总%.0fms "
                     "(CreateTex2D=%.0fms SRV=%.0fms)\n", w, h, msTot, msTex, msSrv);
        }
        e.w = w; e.h = h;
        uint32_t id = g_nextTexId++;
        g_dx11Textures[id] = e;
        return (TexHandle)id;
    }
    TexHandle createStreamingTexture(int w, int h) override {
        // 创建DYNAMIC纹理用于高频更新（视频帧）
        // Map(DISCARD) 比 UpdateSubresource 更快：省去内部staging buffer拷贝
        if (w <= 0 || h <= 0) return INVALID_TEX;
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DYNAMIC; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        DX11Tex e;
        if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr, &e.tex))) return INVALID_TEX;
        D3D11_SHADER_RESOURCE_VIEW_DESC svd = {};
        svd.Format = td.Format; svd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; svd.Texture2D.MipLevels = 1;
        if (FAILED(g_dx11.device->CreateShaderResourceView(e.tex, &svd, &e.srv))) { e.tex->Release(); return INVALID_TEX; }
        e.w = w; e.h = h; e.dynamic = true;
        uint32_t id = g_nextTexId++;
        g_dx11Textures[id] = e;
        return (TexHandle)id;
    }
    TexHandle createStagingTexture(int w, int h) override {
        // 创建DEFAULT纹理, 支持UpdateSubresource(box)局部更新
        // 用于编辑器图层: 避免DYNAMIC纹理DISCARD导致的全量重写
        // 同时支持RENDER_TARGET (GPU画笔render-to-texture)
        // (#2678/xin铁证) Intel UM驱动对**带初始数据**的CreateTexture2D做同步
        // staging拷贝: 画布尺寸(7008x4672=131MB)时主线程冻结并把核显打死
        // (DXGI_ERROR_DEVICE_REMOVED→deviceGuard自重启)。大纹理不预置初始内容,
        // 由调用方立即上传全量数据或RT绘制填充(所有调用点均如此)。
        if (w <= 0 || h <= 0) return INVALID_TEX;
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        const size_t bytes = (size_t)w * h * 4;
        // ≤8MB 才预置全0(小纹理同步拷贝开销可忽略, 保持确定初始值)
        std::vector<uint8_t> zeros;
        D3D11_SUBRESOURCE_DATA srd = {};
        const D3D11_SUBRESOURCE_DATA* psrd = nullptr;
        if (bytes <= (8u << 20)) {
            zeros.assign(bytes, 0);
            srd.pSysMem = zeros.data(); srd.SysMemPitch = w * 4;
            psrd = &srd;
        }
        DX11Tex e;
        if (FAILED(g_dx11.device->CreateTexture2D(&td, psrd, &e.tex))) return INVALID_TEX;
        D3D11_SHADER_RESOURCE_VIEW_DESC svd = {};
        svd.Format = td.Format; svd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; svd.Texture2D.MipLevels = 1;
        if (FAILED(g_dx11.device->CreateShaderResourceView(e.tex, &svd, &e.srv))) { e.tex->Release(); return INVALID_TEX; }
        e.w = w; e.h = h; e.dynamic = false;
        uint32_t id = g_nextTexId++;
        g_dx11Textures[id] = e;
        return (TexHandle)id;
    }
    // (#2743) F16半精度合成RT: premul合成链专用(接口说明见render_backend.h)。
    // 同Intel冻结规避规则: 不预置初始数据, 调用方clear/绘制填充。
    TexHandle createStagingTextureF16(int w, int h) override {
        if (w <= 0 || h <= 0) return INVALID_TEX;
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        DX11Tex e;
        if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr, &e.tex))) return INVALID_TEX;
        D3D11_SHADER_RESOURCE_VIEW_DESC svd = {};
        svd.Format = td.Format; svd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; svd.Texture2D.MipLevels = 1;
        if (FAILED(g_dx11.device->CreateShaderResourceView(e.tex, &svd, &e.srv))) { e.tex->Release(); return INVALID_TEX; }
        e.w = w; e.h = h; e.dynamic = false;
        uint32_t id = g_nextTexId++;
        g_dx11Textures[id] = e;
        return (TexHandle)id;
    }
    // (#2737) 单通道蒙版RT纹理: R8_UNORM(SRV+RTV)。选型理由见render_backend.h
    // 声明处 — 8bit源零精度损失、MAX并集幂等、带宽减半。同staging规则:
    // ≤8MB预置全0保持确定初始值, 大纹理不预置(调用方clear/RT填充)。
    TexHandle createMaskTexture(int w, int h) override {
        if (w <= 0 || h <= 0) return INVALID_TEX;
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8_UNORM; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        const size_t bytes = (size_t)w * h;
        std::vector<uint8_t> zeros;
        D3D11_SUBRESOURCE_DATA srd = {};
        D3D11_SUBRESOURCE_DATA* psrd = nullptr;
        if (bytes <= (8u << 20)) {
            zeros.assign(bytes, 0);
            srd.pSysMem = zeros.data(); srd.SysMemPitch = w;
            psrd = &srd;
        }
        DX11Tex e;
        if (FAILED(g_dx11.device->CreateTexture2D(&td, psrd, &e.tex))) return INVALID_TEX;
        D3D11_SHADER_RESOURCE_VIEW_DESC svd = {};
        svd.Format = td.Format; svd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; svd.Texture2D.MipLevels = 1;
        if (FAILED(g_dx11.device->CreateShaderResourceView(e.tex, &svd, &e.srv))) { e.tex->Release(); return INVALID_TEX; }
        e.w = w; e.h = h; e.dynamic = false;
        uint32_t id = g_nextTexId++;
        g_dx11Textures[id] = e;
        return (TexHandle)id;
    }
    // (#3191) 单通道float覆盖RT: R32_FLOAT(SRV+UAV, 无RTV) — polygonCoveragePass
    // compute逐行精确光栅化的UAV输出目标。同Intel冻结规避规则: 不预置初始数据
    // (调用方每次coverage先ClearUAV, vectorShadePass只采样R通道)。
    TexHandle createStagingTextureR32F(int w, int h) override {
        if (w <= 0 || h <= 0) return INVALID_TEX;
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R32_FLOAT; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        DX11Tex e;
        if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr, &e.tex))) return INVALID_TEX;
        D3D11_SHADER_RESOURCE_VIEW_DESC svd = {};
        svd.Format = td.Format; svd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; svd.Texture2D.MipLevels = 1;
        if (FAILED(g_dx11.device->CreateShaderResourceView(e.tex, &svd, &e.srv))) { e.tex->Release(); return INVALID_TEX; }
        e.w = w; e.h = h; e.dynamic = false;
        uint32_t id = g_nextTexId++;
        g_dx11Textures[id] = e;
        return (TexHandle)id;
    }
    TexHandle createEmptyTexture(int w, int h) override {
        // 无初始数据创建（跳过全量清0+首次上传）：分块上传的目标纹理。
        // Intel 核显驱动对带初始数据的 CreateTexture2D 做同步 staging 拷贝，
        // 40MB 纹理实测阻塞主线程数百 ms；分块(每帧数MB)后单帧开销降到 ms 级。
        if (w <= 0 || h <= 0) return INVALID_TEX;
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        DX11Tex e;
        if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr, &e.tex))) return INVALID_TEX;
        D3D11_SHADER_RESOURCE_VIEW_DESC svd = {};
        svd.Format = td.Format; svd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; svd.Texture2D.MipLevels = 1;
        if (FAILED(g_dx11.device->CreateShaderResourceView(e.tex, &svd, &e.srv))) { e.tex->Release(); return INVALID_TEX; }
        e.w = w; e.h = h; e.dynamic = false;
        uint32_t id = g_nextTexId++;
        g_dx11Textures[id] = e;
        return (TexHandle)id;
    }
    // ---- (#2351) worker 线程上传实现（见 render_backend.h 声明处说明）----
    // (#2351) worker 专属设备的私有提交队列只对硬件 adapter 真并行; WARP/
    // 软件驱动多设备共享驱动线程池 = 死锁区, 必须回退同步上传路径。
    // (#2354/xin铁证) Intel(0x8086) UM驱动同进程第二设备从 worker 线程创建
    // =无应答(现场: 专属设备日志永不出声, 上传 job 卡死→每帧重查风暴);
    // 历史 igc64.dll 崩溃链同源(注释原话"Intel 多设备在 driver 内可能互等")。
    // 白名单只放已实证的驱动: NVIDIA(0x10DE, dev bench+直通机实证)。
    // (2026-11-01 事务#2544) 其余厂商(AMD/国产卡)不再一刀切: 一次性后台
    // 微基准实证(设备创建+4MB上传+DMA+内容校验+跨设备收养)通过即放行
    // worker 路径 — AMD KEYEDMUTEX 跨设备共享是 D3D11 标准机制; 失败/
    // 挂死(线程无果而终)维持同步上传, 行为与旧版一致。
    // -1=未定(保守:同步) 0=否 1=是; atomic 供多线程(load acquire/store release)
    // (类外定义见 DX11Backend::s_uploadWorkerOk — atomic 初始化器非 constexpr,
    //  类内初始化不合法(C2864))
    static std::atomic<int> s_uploadWorkerOk;
    static void probeUploadWorkerPath() {
        // 探测线程(detach): 任一步失败/超时→0; 全过→1。
        // Intel 挂死模式(D3D11CreateDevice 无应答)下本线程无果而终,
        // s_uploadWorkerOk 保持 -1 → 永远保守路径(等同旧版行为)。
        auto setVerdict = [](int v) {
            int expect = -1;
            s_uploadWorkerOk.compare_exchange_strong(expect, v);
        };
        ID3D11Device* dev = ensureUploadDevice();
        if (!dev) { setVerdict(0); return; }
        const int pw = 1024, ph = 1024;               // 4MB, 对齐实证截断场景
        std::vector<uint8_t> pat((size_t)pw * ph * 4);
        uint32_t lcg = 0x12345678u;                   // 可复现伪随机 pattern
        for (size_t i = 0; i < pat.size(); i += 4) {
            lcg = lcg * 1664525u + 1013904223u;
            pat[i] = (uint8_t)(lcg >> 24); pat[i + 1] = (uint8_t)(lcg >> 16);
            pat[i + 2] = (uint8_t)(lcg >> 8);  pat[i + 3] = (uint8_t)lcg;
        }
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = pw; td.Height = ph; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
        ID3D11Texture2D* tex = nullptr;
        if (FAILED(dev->CreateTexture2D(&td, nullptr, &tex)) || !tex) {
            LOGW("[上传探针] CreateTexture2D(KEYEDMUTEX)失败 → 维持同步上传\n");
            setVerdict(0); return;
        }
        IDXGIKeyedMutex* km = nullptr;
        if (FAILED(tex->QueryInterface(__uuidof(IDXGIKeyedMutex), (void**)&km)) ||
            !km || FAILED(km->AcquireSync(0, 1000))) {
            if (km) km->Release();
            tex->Release();
            LOGW("[上传探针] KEYEDMUTEX Acquire失败 → 维持同步上传\n");
            setVerdict(0); return;
        }
        g_uploadCtx->UpdateSubresource(tex, 0, nullptr, pat.data(), pw * 4, 0);
        g_uploadCtx->Flush();
        // EVENT query 等 DMA(限时5s; 驱动挂死保护)
        D3D11_QUERY_DESC qd = {};
        qd.Query = D3D11_QUERY_EVENT;
        ID3D11Query* q = nullptr;
        bool dmaOk = false;
        if (SUCCEEDED(dev->CreateQuery(&qd, &q)) && q) {
            auto t0 = std::chrono::steady_clock::now();
            g_uploadCtx->End(q);
            g_uploadCtx->Flush();
            dmaOk = true;
            while (g_uploadCtx->GetData(q, nullptr, 0, 0) == S_FALSE) {
                std::this_thread::sleep_for(std::chrono::microseconds(200));
                if (std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - t0).count() > 5000.0) {
                    dmaOk = false; break;
                }
            }
            q->Release();
        }
        if (!dmaOk) {
            km->ReleaseSync(0); km->Release(); tex->Release();
            LOGW("[上传探针] DMA等待超时5s → 维持同步上传\n");
            setVerdict(0); return;
        }
        // worker 设备内 staging 读回全量比对(截断/错乱检测 — epyc 实证
        // 4MiB/页分页截断类驱动缺陷在此现形; 全程探测线程私有设备, 线程安全)
        D3D11_TEXTURE2D_DESC sd = td;
        sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0;
        sd.MiscFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ID3D11Texture2D* stg = nullptr;
        bool contentOk = false;
        if (SUCCEEDED(dev->CreateTexture2D(&sd, nullptr, &stg)) && stg) {
            g_uploadCtx->CopyResource(stg, tex);
            D3D11_MAPPED_SUBRESOURCE mp = {};
            if (SUCCEEDED(g_uploadCtx->Map(stg, 0, D3D11_MAP_READ, 0, &mp))) {
                contentOk = true;
                for (int row = 0; row < ph && contentOk; row++) {
                    const uint8_t* src = (const uint8_t*)mp.pData + (size_t)row * mp.RowPitch;
                    if (memcmp(src, pat.data() + (size_t)row * pw * 4, (size_t)pw * 4) != 0)
                        contentOk = false;
                }
                g_uploadCtx->Unmap(stg, 0);
            }
            stg->Release();
        }
        if (!contentOk) {
            km->ReleaseSync(0); km->Release(); tex->Release();
            LOGW("[上传探针] 读回内容校验失败(截断/错乱) → 维持同步上传\n");
            setVerdict(0); return;
        }
        // 跨设备收养冒烟(主设备 OpenSharedResource+有限超时 AcquireSync;
        // 不建SRV不CopyResource主设备 — 避开后台 Create*/context 与主线程
        // Present 并发的驱动崩溃路径)。收养失败=驱动共享实现缺陷 → 回退。
        IDXGIResource* res = nullptr; HANDLE shared = nullptr;
        bool adoptOk = false;
        if (SUCCEEDED(tex->QueryInterface(__uuidof(IDXGIResource), (void**)&res)) &&
            res) {
            if (SUCCEEDED(res->GetSharedHandle(&shared)) && shared) {
                ID3D11Resource* opened = nullptr;
                if (SUCCEEDED(g_dx11.device->OpenSharedResource(
                        shared, __uuidof(ID3D11Texture2D), (void**)&opened)) &&
                    opened) {
                    IDXGIKeyedMutex* okm = nullptr;
                    if (SUCCEEDED(opened->QueryInterface(
                            __uuidof(IDXGIKeyedMutex), (void**)&okm)) && okm) {
                        adoptOk = SUCCEEDED(okm->AcquireSync(0, 100));
                        if (adoptOk) okm->ReleaseSync(0);
                        okm->Release();
                    }
                    opened->Release();
                }
            }
            res->Release();
        }
        km->ReleaseSync(0);
        km->Release();
        tex->Release();
        if (!adoptOk) {
            LOGW("[上传探针] 主设备收养(OpenShared/AcquireSync)失败 → 维持同步上传\n");
            setVerdict(0); return;
        }
        LOGI("[上传探针] 微基准通过: 非NVIDIA厂商 worker上传路径实证启用\n");
        setVerdict(1);
    }
    bool uploadSupportsWorkerThread() override {
        static std::once_flag probeOnce;
        IDXGIDevice* dxgiDev = nullptr;
        IDXGIAdapter1* ad = nullptr;
        ID3D11Device* dev = g_dx11.device;   // paced 包装器 QI 转发 real
        if (dev && SUCCEEDED(dev->QueryInterface(__uuidof(IDXGIDevice),
                                                 (void**)&dxgiDev)) && dxgiDev) {
            if (SUCCEEDED(dxgiDev->GetParent(__uuidof(IDXGIAdapter1),
                                             (void**)&ad)) && ad) {
                DXGI_ADAPTER_DESC1 d = {};
                if (SUCCEEDED(ad->GetDesc1(&d))) {
                    if (d.VendorId == 0x10DE) {   // NVIDIA: 已实证直通
                        ad->Release(); dxgiDev->Release();
                        return true;
                    }
                    if (d.VendorId == 0x8086) {   // Intel: 恒主线程分块
                        // (#2678 xin铁证) UM驱动同进程第二设备在真实连切burst下
                        // worker卡死在UpdateSubresource/Flush驱动调用内(无超时
                        // 保护, 10s EVENT超时在其后永不触发): 微基准probe通过
                        // 但多job并发+主设备同时渲染时永久无应答, 8个job永挂,
                        // pending画面永久冻结。回退state6主线程有界分块
                        // (#2606为Intel调优的本命路径)。
                        ad->Release(); dxgiDev->Release();
                        return false;
                    }
                    if (d.VendorId == 0x1414) {   // 微软软件适配器(WARP/
                        // BasicRender): 多设备共享驱动线程池=死锁区, 恒同步
                        ad->Release(); dxgiDev->Release();
                        return false;
                    }
                }
                ad->Release();
            }
            dxgiDev->Release();
        }
        // AMD/国产卡等未实证厂商: 后台微基准(一次性), 通过前保守同步上传
        int v = s_uploadWorkerOk.load(std::memory_order_acquire);
        if (v == 1) return true;
        if (v == -1) {
            std::call_once(probeOnce, [] {
                std::thread([] { probeUploadWorkerPath(); }).detach();
            });
        }
        return false;
    }
    void* workerUploadCreate(const uint8_t* rgba, int w, int h) override {
        // worker 线程专属设备（无 runtime 锁=真并行）显式 UpdateSubresource
        // 全量上传 + EVENT query 等待 DMA 完成后交权。
        // (#2363) 禁用 CreateTexture2D(初始数据)：其 DMA 走驱动内部 residency
        // 分页路径（非 ctx 命令队列，NVIDIA 实测 4MiB/页），KEYEDMUTEX fence
        // 覆盖不到；ReleaseSync(0) 是 CPU 侧 key 交接不等 DMA → 主设备
        // AcquireSync(0,0) 立即成功采样到部分分页，worker 剩余分页被 key
        // 归属变化阻断 = 图片永久截断（epyc 实测：JPG 1000x1500 只显示前
        // 1024 行=4.0MB，BMP 3451x2061 只显示 25.2/28.4MB，其余全黑）。
        // 显式 UpdateSubresource 走 worker ctx 队列，EVENT query 可精确
        // 追踪完成时机；等待在 worker 线程自旋（不占主线程）。
        if (!rgba || w <= 0 || h <= 0) return nullptr;
        ID3D11Device* dev = ensureUploadDevice();
        if (!dev) return nullptr;
        const UINT rowPitch = (UINT)(w * 4);
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = (UINT)w; td.Height = (UINT)h; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        // KEYEDMUTEX: worker 建+DMA 确认完成后 ReleaseSync 交权, 主设备收养
        // 时 AcquireSync 一次长期持有(此后该纹理只归主设备访问) — 无锁共享
        // (MISC_SHARED)会让 Intel 驱动对跨设备资源每次访问强制同步串行
        // (实测 150-235ms/帧)。
        td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
        ID3D11Texture2D* tex = nullptr;
        HRESULT hrTex = dev->CreateTexture2D(&td, nullptr, &tex);
        if (FAILED(hrTex) || !tex) {
            LOGW("[上传worker] CreateTexture2D失败 hr=0x%08lX (%dx%d KEYEDMUTEX)\n",
                     (unsigned long)hrTex, w, h);
            return nullptr;
        }
        // creator 写前持 key（KEYEDMUTEX 创建后 key=0 未被持有, 写前必须 Acquire）
        IDXGIKeyedMutex* km = nullptr;
        if (FAILED(tex->QueryInterface(__uuidof(IDXGIKeyedMutex), (void**)&km)) || !km) {
            tex->Release();
            return nullptr;
        }
        if (FAILED(km->AcquireSync(0, 0))) {
            LOGW("[上传worker] creator AcquireSync失败 (%dx%d)\n", w, h);
            km->Release();
            tex->Release();
            return nullptr;
        }
        auto t0 = std::chrono::steady_clock::now();
        g_uploadCtx->UpdateSubresource(tex, 0, nullptr, rgba, rowPitch, 0);
        g_uploadCtx->Flush();
        // EVENT query 等 DMA 真正完成（GetData=S_OK 前 GPU 命令仍在飞行）。
        // 10s 超时放弃 → 返回 nullptr → job state=4 → 主线程 state=6 分块
        // 接力兜底（texture_cache 已有回退），防驱动挂死卡死 worker。
        bool dmaOk = true;
        D3D11_QUERY_DESC qd = {};
        qd.Query = D3D11_QUERY_EVENT;
        ID3D11Query* q = nullptr;
        if (SUCCEEDED(dev->CreateQuery(&qd, &q)) && q) {
            g_uploadCtx->End(q);
            g_uploadCtx->Flush();
            while (g_uploadCtx->GetData(q, nullptr, 0, 0) == S_FALSE) {
                std::this_thread::sleep_for(std::chrono::microseconds(100));
                if (std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - t0).count() > 10000.0) {
                    dmaOk = false;
                    break;
                }
            }
            q->Release();
        }
        if (!dmaOk) {
            LOGW("[上传worker] DMA等待超时10s %dx%d → 回退主线程分块\n", w, h);
            km->ReleaseSync(0);
            km->Release();
            tex->Release();
            return nullptr;
        }
        // 交权给主设备（key=0；此时 DMA 已确认完成，主设备 Acquire 到手即完整）
        km->ReleaseSync(0);
        km->Release();
        auto t1 = std::chrono::steady_clock::now();
        IDXGIResource* res = nullptr;
        HANDLE shared = nullptr;
        if (SUCCEEDED(tex->QueryInterface(__uuidof(IDXGIResource), (void**)&res)) && res) {
            if (FAILED(res->GetSharedHandle(&shared)) || !shared)
                LOGW("[上传worker] GetSharedHandle失败 (%dx%d)\n", w, h);
            res->Release();
        } else {
            LOGW("[上传worker] QI IDXGIResource失败 (%dx%d)\n", w, h);
        }
        tex->Release();   // worker 设备侧引用释放, 内存由共享管理器随主设备收养存活
        double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        if (ms > 20.0)
            LOGI("[上传worker] 全量Update+DMA确认 %dx%d %.1fms (私有设备队列)\n",
                     w, h, ms);
        return (void*)shared;
    }
    TexHandle adoptWorkerTexture(void* sharedHandle) override {
        // 主线程收养：OpenSharedResource+AcquireSync(拿回所有权, 此后纹理只归
        // 主设备访问=无跨设备锁竞争)+建 SRV 入池（µs 级）。
        if (!sharedHandle) return INVALID_TEX;
        ID3D11Resource* res = nullptr;
        if (FAILED(g_dx11.device->OpenSharedResource(
                (HANDLE)sharedHandle, __uuidof(ID3D11Texture2D), (void**)&res)) || !res)
            return INVALID_TEX;
        {
            IDXGIKeyedMutex* km = nullptr;
            if (SUCCEEDED(res->QueryInterface(__uuidof(IDXGIKeyedMutex),
                                              (void**)&km)) && km) {
                // 试拿 key（worker 队列未排空则超时失败=下帧重试；绝不定长
                // 等待——Intel 多设备在 driver 内可能互等）
                HRESULT hrAcq = km->AcquireSync(0, 0);
                if (FAILED(hrAcq)) {
                    km->Release();
                    res->Release();
                    return INVALID_TEX;   // 未到手：调用方下帧重试
                }
                // 到手=长期持有(此后该纹理只归主设备访问), 只放 COM 引用
                km->Release();
            }
        }
        DX11Tex e;
        e.tex = (ID3D11Texture2D*)res;   // 池持有引用
        D3D11_TEXTURE2D_DESC td = {};
        e.tex->GetDesc(&td);
        e.w = (int)td.Width; e.h = (int)td.Height;
        D3D11_SHADER_RESOURCE_VIEW_DESC svd = {};
        svd.Format = td.Format;
        svd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; svd.Texture2D.MipLevels = 1;
        if (FAILED(g_dx11.device->CreateShaderResourceView(e.tex, &svd, &e.srv))) {
            e.tex->Release();
            return INVALID_TEX;
        }
        e.dynamic = false;   // 主设备侧 DEFAULT, 只读采样(内容不再变更)
        uint32_t id = g_nextTexId++;
        g_dx11Textures[id] = e;
        return (TexHandle)id;
    }
    void releaseWorkerHandle(void* sharedHandle) override {
        // legacy shared handle 随设备生命周期, 无独立释放语义。
        (void)sharedHandle;
    }
    void destroyTexture(TexHandle id) override {
        auto it = g_dx11Textures.find(id);
        if (it != g_dx11Textures.end()) {
            if (it->second.external) {
                // 外部SRV条目: 对象归owner(粒子RT等), 摘map即完事 —
                // SRV指针仍有效(owner保证存活), 不进retire不Release。
                g_dx11Textures.erase(it);
            } else {
                // 帧内可能仍被draw data引用 → 延迟到隔帧释放(见dx11FlushRetiredTextures)
                g_texRetireNow.push_back(it->second);
                g_dx11Textures.erase(it);
            }
        }
        // 清理缓存的RTV
        auto rit = g_brushRTVs.find(id);
        if (rit != g_brushRTVs.end()) { if (rit->second) rit->second->Release(); g_brushRTVs.erase(rit); }
        // (#3191) 清理缓存的UAV(polygonCoveragePass R32F覆盖RT)
        auto uit = g_polyUAVs.find(id);
        if (uit != g_polyUAVs.end()) { if (uit->second) uit->second->Release(); g_polyUAVs.erase(uit); }
    }
    void getTextureSize(TexHandle id, int& w, int& h) override {
        auto it = g_dx11Textures.find(id);
        if (it != g_dx11Textures.end()) { w = it->second.w; h = it->second.h; } else { w = h = 0; }
    }
    void updateTextureData(TexHandle id, const uint8_t* rgba, int w, int h) override {
        auto it = g_dx11Textures.find(id);
        if (it == g_dx11Textures.end() || !it->second.tex) return;
        auto& entry = it->second;
        // 动态纹理: Map(DISCARD)直接写入GPU可见内存，无staging buffer拷贝
        if (entry.dynamic && entry.w == w && entry.h == h) {
            // (#2351) VRAM 预算外 spill 时本调用会地狱化(实测>10ms 打点)。
            auto tMap0 = std::chrono::steady_clock::now();
            D3D11_MAPPED_SUBRESOURCE mp = {};
            if (SUCCEEDED(g_dx11.context->Map(entry.tex, 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) {
                // mp.RowPitch可能与 w*4 不同（对齐），需逐行拷贝
                if ((int)mp.RowPitch == w * 4) {
                    memcpy(mp.pData, rgba, (size_t)w * h * 4);
                } else {
                    for (int row = 0; row < h; row++)
                        memcpy((uint8_t*)mp.pData + (size_t)row * mp.RowPitch,
                               rgba + (size_t)row * w * 4, w * 4);
                }
                g_dx11.context->Unmap(entry.tex, 0);
            }
            double msMap = std::chrono::duration<double, std::milli>(
                               std::chrono::steady_clock::now() - tMap0).count();
            if (msMap > 10.0)
                LOGD("[上传探针] DYNAMIC Map %dx%d %.1fms\n", w, h, msMap);
            return;
        }
        // 静态纹理: 尺寸匹配时直接更新子资源
        if (entry.w == w && entry.h == h) {
            g_dx11.context->UpdateSubresource(it->second.tex, 0, nullptr, rgba, w * 4, 0);
        } else {
            // 尺寸不匹配: 重建纹理
            SAFE_RELEASE(it->second.srv);
            SAFE_RELEASE(it->second.tex);
            D3D11_TEXTURE2D_DESC td = {};
            td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
            td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            D3D11_SUBRESOURCE_DATA srd = {}; srd.pSysMem = rgba; srd.SysMemPitch = w * 4;
            if (FAILED(g_dx11.device->CreateTexture2D(&td, &srd, &it->second.tex))) return;
            D3D11_SHADER_RESOURCE_VIEW_DESC svd = {};
            svd.Format = td.Format; svd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; svd.Texture2D.MipLevels = 1;
            g_dx11.device->CreateShaderResourceView(it->second.tex, &svd, &it->second.srv);
            it->second.w = w; it->second.h = h;
        }
    }
    void updateTextureSubData(TexHandle id, const uint8_t* rgba,
                              int offsetX, int offsetY, int subW, int subH) override {
        auto it = g_dx11Textures.find(id);
        if (it == g_dx11Textures.end() || !it->second.tex) return;
        auto& entry = it->second;
        if (offsetX < 0 || offsetY < 0 || subW <= 0 || subH <= 0) return;
        if (offsetX + subW > entry.w || offsetY + subH > entry.h) return;
        // 动态纹理: Map(WRITE_NO_OVERWRITE) + partial copy
        // 注意: DYNAMIC纹理不支持Map_NO_OVERWRITE, 用DISCARD会丢弃整张, 因此仍全量Map+局部写
        if (entry.dynamic) {
            D3D11_MAPPED_SUBRESOURCE mp = {};
            if (SUCCEEDED(g_dx11.context->Map(entry.tex, 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) {
                for (int row = 0; row < subH; row++)
                    memcpy((uint8_t*)mp.pData + (size_t)(row + offsetY) * mp.RowPitch + (size_t)offsetX * 4,
                           rgba + (size_t)row * subW * 4, (size_t)subW * 4);
                g_dx11.context->Unmap(entry.tex, 0);
            }
            return;
        }
        // 静态纹理: UpdateSubresource with box (GPU driver uses staging internally)
        D3D11_BOX box;
        box.left = offsetX; box.top = offsetY; box.front = 0;
        box.right = offsetX + subW; box.bottom = offsetY + subH; box.back = 1;
        g_dx11.context->UpdateSubresource(entry.tex, 0, &box, rgba, subW * 4, 0);
    }

    MeshHandle createMesh() override { return buildMesh(m_cfg.meshDivisions); }
    MeshHandle createMeshDiv(int div) override {
        return buildMesh(div > 1 ? div : m_cfg.meshDivisions);
    }

    MeshHandle createQuadMesh() override {
        // 4顶点 stride=5: x,y,z,u,v (与主网格格式完全一致, 使用m_inputLayout)
        float verts[] = {
            -1.f, -1.f, 0.f,  0.f, 0.f,
             1.f, -1.f, 0.f,  1.f, 0.f,
             1.f,  1.f, 0.f,  1.f, 1.f,
            -1.f,  1.f, 0.f,  0.f, 1.f,
        };
        unsigned int indices[] = { 0, 1, 2, 0, 2, 3 };
        D3D11_BUFFER_DESC vbd = {}; vbd.Usage = D3D11_USAGE_DYNAMIC;
        vbd.ByteWidth = 4 * 5 * sizeof(float); vbd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        vbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        D3D11_SUBRESOURCE_DATA vsd = {}; vsd.pSysMem = verts;
        ID3D11Buffer* vb = nullptr; g_dx11.device->CreateBuffer(&vbd, &vsd, &vb);
        D3D11_BUFFER_DESC ibd = {}; ibd.ByteWidth = 6 * sizeof(unsigned int); ibd.BindFlags = D3D11_BIND_INDEX_BUFFER;
        D3D11_SUBRESOURCE_DATA isd = {}; isd.pSysMem = indices;
        ID3D11Buffer* ib = nullptr; g_dx11.device->CreateBuffer(&ibd, &isd, &ib);
        MeshHandle h = m_nextMeshId++; m_meshes[h] = {vb, ib, 6, 4, 5*(UINT)sizeof(float)}; m_meshDiv[h]=2;
        return h;
    }

    void updateMeshVertices(MeshHandle mesh, const float* vertices, int vc) override {
        auto it = m_meshes.find(mesh); if (it == m_meshes.end()) return;
        D3D11_MAPPED_SUBRESOURCE mp = {};
        if (SUCCEEDED(g_dx11.context->Map(it->second.vb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) {
            memcpy(mp.pData, vertices, vc * 5 * sizeof(float));
            g_dx11.context->Unmap(it->second.vb, 0);
        }
    }
    int getMeshVertexCount(MeshHandle mesh) override { auto it=m_meshes.find(mesh); return it!=m_meshes.end()?it->second.vertexCount:0; }
    int getMeshDivisions(MeshHandle mesh) override { auto it=m_meshDiv.find(mesh); return it!=m_meshDiv.end()?it->second:0; }
    void setSoftBodyCurves(const float*,int,float,float,float) override {}
    void setSoftBodyParams(float,float,float,float,float,float) override {}

    ID3D11ShaderResourceView* m_deformSRV = nullptr;
    int m_deformVertexCount = 0;
    ID3D11Buffer* m_deformCB = nullptr;

    void setDeformBuffer(void* srv, int vertexCount) override {
        m_deformSRV = (ID3D11ShaderResourceView*)srv;
        m_deformVertexCount = vertexCount;
        // (#2948) DeformCB 无条件建(与有无 deform 无关) — renderMesh 每趟都要绑
        // b1 覆盖他趟遗留, 见 renderMesh 内说明。
        if (!m_deformCB) {
            D3D11_BUFFER_DESC cbd = {};
            cbd.Usage = D3D11_USAGE_DYNAMIC;
            cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            cbd.ByteWidth = 16;
            g_dx11.device->CreateBuffer(&cbd, nullptr, &m_deformCB);
        }
    }

    void destroyMesh(MeshHandle id) override { auto it=m_meshes.find(id); if(it!=m_meshes.end()){SAFE_RELEASE(it->second.vb);SAFE_RELEASE(it->second.ib);m_meshes.erase(it);} }

    void renderMesh(MeshHandle mesh, TexHandle tex, const Mat4& mvp, float alpha,
                    float shadowPadX, float shadowPadY, float shadowOpacity,
                    int premulSample = 0, const float* uvRect = nullptr) override {
        auto mit = m_meshes.find(mesh); if (mit == m_meshes.end()) return;
        auto tit = g_dx11Textures.find(tex); if (tit == g_dx11Textures.end()) return;
        auto& m = mit->second; auto* ctx = g_dx11.context;

        // (#2878) uUvRect: 顶点UV仿射变换(恒等默认=逐位原语义); 见vs.hlsl
        struct VsData { float mvp[16]; float uvRect[4]; } vsData;
        memcpy(vsData.mvp, mvp, 64);
        if (uvRect) { vsData.uvRect[0] = uvRect[0]; vsData.uvRect[1] = uvRect[1];
                      vsData.uvRect[2] = uvRect[2]; vsData.uvRect[3] = uvRect[3]; }
        else { vsData.uvRect[0] = 1.f; vsData.uvRect[1] = 1.f;
               vsData.uvRect[2] = 0.f; vsData.uvRect[3] = 0.f; }
        D3D11_MAPPED_SUBRESOURCE mp = {};
        if (SUCCEEDED(ctx->Map(m_cbufVS, 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) { memcpy(mp.pData, &vsData, sizeof(vsData)); ctx->Unmap(m_cbufVS, 0); }
        // 17 floats = 80B — 前8个为原有参数, 中8个为 VR 立体重投影参数,
        // (projMode 0=关 1=equirect180(VR180) 2=equirect360全景; yaw/pitch 度;
        // tanHalfFov=tan(输出水平FOV/2); eyeHalfRad=占位;
        // winAspect=窗口高/宽; outProj 0=透视rectilinear 1=圆柱cylindrical)
        // (#2564) hdrLin 占用末位 vrPad2: 1=sceneTex 线性光(HDR) — 图片
        // 纹理为 sRGB 显示域, 写入前 pow2.2 解码 (出口统一 ACES/PQ)
        struct PSData { float a,padX,padY,so,forceOpaque,checkerMode,checkerScaleX,checkerScaleY;
                        float vrMode,vrYaw,vrPitch,vrTanHalf,vrEyeHalf,vrAspect,vrOutProj,hdrLin;
                        float premulSample; }
            psData = { alpha, shadowPadX, shadowPadY, shadowOpacity, m_forceOpaque, m_checkerMode, m_checkerScaleX, m_checkerScaleY,
                       (float)m_vrProjMode, m_vrYaw, m_vrPitch, m_vrTanHalf, m_vrEyeHalf, m_vrAspect, m_vrOutProj,
                       dx11HdrOut() ? 1.f : 0.f,
                        (float)premulSample };
        if (SUCCEEDED(ctx->Map(m_cbufPS, 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) { memcpy(mp.pData, &psData, sizeof(psData)); ctx->Unmap(m_cbufPS, 0); }

        ctx->VSSetShader(m_vs, nullptr, 0); ctx->PSSetShader(m_ps, nullptr, 0);
        ctx->IASetInputLayout(m_inputLayout);
        UINT stride = m.stride, off = 0;
        ctx->IASetVertexBuffers(0, 1, &m.vb, &stride, &off);
        ctx->IASetIndexBuffer(m.ib, DXGI_FORMAT_R32_UINT, 0);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetConstantBuffers(0, 1, &m_cbufVS);
        ctx->PSSetConstantBuffers(0, 1, &m_cbufPS);

        // (#2948根修) vs.hlsl 无条件声明 b1=DeformCB(g_DeformEnabled/g_VertexCount) 与
        // t0=DeformBuffer。旧版仅在"曾经设过 deform SRV"时才绑 b1 → 无布料图片(多数
        // 场景)CB 从未创建, b1 保留上一帧他趟遗留 —— 粒子 Mesh VS 的
        // ParticleMeshVSParams(5920B, 首字 float 0.7)落在 b1 时 g_DeformEnabled≠0 且
        // g_VertexCount≫网格顶点数 → VS 走 deform 分支采样未绑的 t0 → 全部顶点 xy
        // 崩掉 → 底图一个像素都不写 → sceneTex alpha 恒0 → DComp PREMULTIPLIED
        // 加性透出桌面 = "天空渲染后全图变半透明"(特效档必现; 特效禁用档不跑粒子故无)。
        // 本趟用到的每个槽位都显式绑定: b1=自建 DeformCB(建失败则解绑, 未绑CB读0),
        // t0=deform SRV 或 null。
        if (!m_deformCB) {
            D3D11_BUFFER_DESC cbd = {};
            cbd.Usage = D3D11_USAGE_DYNAMIC;
            cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            cbd.ByteWidth = 16;
            g_dx11.device->CreateBuffer(&cbd, nullptr, &m_deformCB);
        }
        const bool deformOn = (m_deformSRV && m_deformVertexCount > 0 && m_deformCB);
        struct DeformCBData { uint32_t enabled; uint32_t count; float pad[2]; } dcb;
        dcb.enabled = deformOn ? 1u : 0u;
        dcb.count = deformOn ? (uint32_t)m_deformVertexCount : 0u;
        dcb.pad[0] = dcb.pad[1] = 0.f;
        if (m_deformCB) {
            if (SUCCEEDED(ctx->Map(m_deformCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) {
                memcpy(mp.pData, &dcb, sizeof(dcb)); ctx->Unmap(m_deformCB, 0);
            }
            ctx->VSSetConstantBuffers(1, 1, &m_deformCB);
        } else {
            ID3D11Buffer* nullCb = nullptr;   // 解绑=读0(deform关)
            ctx->VSSetConstantBuffers(1, 1, &nullCb);
        }
        ID3D11ShaderResourceView* srvs[] = { deformOn ? m_deformSRV : nullptr };
        ctx->VSSetShaderResources(0, 1, srvs);

        // (#2948) 检测器自测开关: FCC_SLOT_SABOTAGE=1 时故意把本趟别的 CB 塞进 VS b1
        // (模拟"他趟遗留"), 复现原缺陷形态 ⇒ dx11_slot_audit 必须当场点名并弹 toast。
        static const bool s_slotSabotage = [] {
            const char* e = fcc::envGet("FCC_SLOT_SABOTAGE");
            return e && e[0] && e[0] != '0';
        }();
        if (s_slotSabotage) ctx->VSSetConstantBuffers(1, 1, &m_cbufVS);

        ctx->PSSetShaderResources(0, 1, &tit->second.srv);
        // 采样器选择: nearestFilter优先 > tileMode > 默认线性
        ID3D11SamplerState* samp = m_samplerState;
        if (m_nearestFilter && m_samplerPoint) samp = m_samplerPoint;
        else if (m_tileMode) samp = m_samplerWrap;
        ctx->PSSetSamplers(0, 1, &samp);
        // 根据混合模式选择blend state
        ID3D11BlendState* bs = (m_blendMode == 1 && m_eraseBlendState) ? m_eraseBlendState : m_blendState;
        ctx->OMSetBlendState(bs, nullptr, 0xFFFFFFFF);
        applyRasterState(ctx);
        dx11slot::audit("renderMesh");   // (#2948) 本趟声明槽位自检: 未绑/尺寸不符→[slotcheck]报错
        ctx->DrawIndexed(m.indexCount, 0, 0);

        // 清理VS SRV绑定
        ID3D11ShaderResourceView* nullSRV[] = { nullptr };
        ctx->VSSetShaderResources(0, 1, nullSRV);
    }

    void readPixels(uint8_t* buf, int w, int h) override { dx11Readback(buf, w, h); }
    void getFramebufferSize(int& w, int& h) override { w = g_dx11.width; h = g_dx11.height; }
    void imguiNewFrame() override {}
    void imguiRenderDrawData() override {}

    // ==================== GPU画笔 (render-to-texture) ====================
    ID3D11RenderTargetView* getOrCreateRTV(TexHandle tex) {
        auto it = g_dx11Textures.find(tex);
        if (it == g_dx11Textures.end() || !it->second.tex) return nullptr;
        // 检查是否已有RTV
        auto rit = g_brushRTVs.find(tex);
        if (rit != g_brushRTVs.end() && rit->second) return rit->second;
        // 创建RTV — 需要纹理有RENDER_TARGET bind flag
        // 正常情况下createStagingTexture已带RT flag, 此处为安全后备
        D3D11_TEXTURE2D_DESC desc;
        it->second.tex->GetDesc(&desc);
        if (!(desc.BindFlags & D3D11_BIND_RENDER_TARGET)) {
            // 备份当前像素数据 (通过staging copy)
            D3D11_TEXTURE2D_DESC copyDesc = desc;
            copyDesc.Usage = D3D11_USAGE_STAGING;
            copyDesc.BindFlags = 0;
            copyDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            copyDesc.MiscFlags = 0;
            ID3D11Texture2D* copyTex = nullptr;
            std::vector<uint8_t> savedData;
            int savedW = (int)desc.Width, savedH = (int)desc.Height;
            if (SUCCEEDED(g_dx11.device->CreateTexture2D(&copyDesc, nullptr, &copyTex))) {
                g_dx11.context->CopyResource(copyTex, it->second.tex);
                D3D11_MAPPED_SUBRESOURCE mp = {};
                if (SUCCEEDED(g_dx11.context->Map(copyTex, 0, D3D11_MAP_READ, 0, &mp))) {
                    savedData.resize((size_t)savedW * savedH * 4);
                    for (int row = 0; row < savedH; row++)
                        memcpy(savedData.data() + (size_t)row * savedW * 4,
                               (uint8_t*)mp.pData + (size_t)row * mp.RowPitch, savedW * 4);
                    g_dx11.context->Unmap(copyTex, 0);
                }
                copyTex->Release();
            }
            // 重建纹理同时支持SRV+RT, 保留原有像素数据
            SAFE_RELEASE(it->second.srv);
            SAFE_RELEASE(it->second.tex);
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            D3D11_SUBRESOURCE_DATA srd = {};
            if (!savedData.empty()) {
                srd.pSysMem = savedData.data(); srd.SysMemPitch = desc.Width * 4;
            } else {
                static std::vector<uint8_t> zeros;
                zeros.assign((size_t)desc.Width * desc.Height * 4, 0);
                srd.pSysMem = zeros.data(); srd.SysMemPitch = desc.Width * 4;
            }
            if (FAILED(g_dx11.device->CreateTexture2D(&desc, &srd, &it->second.tex))) return nullptr;
            D3D11_SHADER_RESOURCE_VIEW_DESC svd = {};
            svd.Format = desc.Format; svd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; svd.Texture2D.MipLevels = 1;
            if (FAILED(g_dx11.device->CreateShaderResourceView(it->second.tex, &svd, &it->second.srv))) return nullptr;
        }
        ID3D11RenderTargetView* rtv = nullptr;
        if (SUCCEEDED(g_dx11.device->CreateRenderTargetView(it->second.tex, nullptr, &rtv))) {
            g_brushRTVs[tex] = rtv;
        }
        return rtv;
    }

    bool beginPaintTarget(TexHandle tex) override {
        // 解绑PS SRV, 避免纹理同时绑定为SRV和RTV (resource hazard)
        ID3D11ShaderResourceView* nullSRV[1] = { nullptr };
        g_dx11.context->PSSetShaderResources(0, 1, nullSRV);
        
        ID3D11RenderTargetView* rtv = getOrCreateRTV(tex);
        if (!rtv) return false;
        // 保存当前RT和viewport
        ID3D11RenderTargetView* prevRTV = nullptr;
        ID3D11DepthStencilView* prevDSV = nullptr;
        g_dx11.context->OMGetRenderTargets(1, &prevRTV, &prevDSV);
        m_savedRTV = prevRTV;
        m_savedDSV = prevDSV;
        // 保存当前viewport
        UINT numVp = 1;
        g_dx11.context->RSGetViewports(&numVp, &m_savedViewport);
        m_hasSavedViewport = (numVp > 0);
        // 设置画笔RT
        g_dx11.context->OMSetRenderTargets(1, &rtv, nullptr);
        m_paintTexId = tex;
        // 视口必须对齐RT纹理尺寸: 调用方MVP按fboW/fboH=RT尺寸构建,
        // viewport若继承backbuffer(尺寸≠RT), 光栅化只覆盖RT左下角
        // backbuffer大小区域 — 编辑器进入blit显示档到画布纹理
        // (7008x4672)时只画进左下1920x1080块 = "先显示缩小版图片"
        // (补齐分块上传后才全幅) 的根因
        {
            auto it = g_dx11Textures.find(tex);
            if (it != g_dx11Textures.end() && it->second.tex) {
                D3D11_TEXTURE2D_DESC d = {};
                it->second.tex->GetDesc(&d);
                if (d.Width > 0 && d.Height > 0) {
                    D3D11_VIEWPORT vp = {0, 0, (FLOAT)d.Width, (FLOAT)d.Height, 0.f, 1.f};
                    g_dx11.context->RSSetViewports(1, &vp);
                }
            }
        }
        // #2228 主线程零编译: 缺对象→kick后台(paintDabs有完整守卫)
        if (!m_brushVS || !m_brushPS || !m_brushIL) dx11KickRenderShadersBg();
        return true;
    }

    void endPaintTarget() override {
        // 恢复后台缓冲
        ID3D11RenderTargetView* rtv = m_savedRTV;
        g_dx11.context->OMSetRenderTargets(1, &rtv, m_savedDSV);
        if (m_savedRTV) { m_savedRTV->Release(); m_savedRTV = nullptr; }
        if (m_savedDSV) { m_savedDSV->Release(); m_savedDSV = nullptr; }
        // 恢复viewport
        if (m_hasSavedViewport) {
            g_dx11.context->RSSetViewports(1, &m_savedViewport);
            m_hasSavedViewport = false;
        }
        // 恢复默认rasterizer (按当前scissor状态选变体)
        applyRasterState(g_dx11.context);
        m_paintTexId = 0;
    }

    void paintDabs(const float* dabX, const float* dabY, int dabCount,
                   float radius, float hardness, float opacity,
                   float r, float g, float b,
                   int blendMode, int texW, int texH,
                   TexHandle selTex = INVALID_TEX,
                   int shape = 0,
                   int channelMask = 0xF,
                   bool deterministicSeed = false,
                   float strokeSeed = -1.f) override {
        if (dabCount <= 0 || texW <= 0 || texH <= 0) return;
        if ((channelMask & 0xF) == 0) return; // 通道过滤: 无可写通道, 跳过绘制
        // #2228 主线程零编译: 缺对象(后台编译中/失败)→kick+跳过本批dab
        if (!m_brushVS || !m_brushPS || !m_brushIL) {
            dx11KickRenderShadersBg();
            return;
        }
        // DEBUG: airbrush trace
        if (shape == 2) {
            static int s_airbrushCalls = 0;
            s_airbrushCalls++;
            if (s_airbrushCalls <= 3) LOGD("[AIRBRUSH] paintDabs: count=%d shape=%d blendMode=%d opacity=%.3f radius=%.1f\n", dabCount, shape, blendMode, opacity, radius);
        }

        auto* ctx = g_dx11.context;

        // 通道模式: 0=正常 1=仅勾A(亮度转A) 2=A不勾(强制不透明,写所有通道) — 仅paint模式
        float aMode = 0.f;
        if (blendMode == 0) {
            if (channelMask == 0x8) aMode = 1.f;
            else if ((channelMask & 0x8) == 0) aMode = 2.f;
        }

        // 更新constant buffer — 必须与HLSL cbuffer布局完全一致
        // HLSL: float4 brushParams, brushColor, brushDim, brushPad, brushGrad, brushGrad2
        struct BrushCB {
            float radius, hardness, opacity, blendMode;   // brushParams
            float colorR, colorG, colorB, colorA;         // brushColor (a=渐变c1.a)
            float texW, texH, invTexW, invTexH;           // brushDim
            float hasSelection, shape, frameSeed, pad3;   // brushPad (hasSelection>0.5=有选区, shape=笔刷形状, frameSeed=喷枪每帧随机种子)
            float gradX0, gradY0, gradX1, gradY1;         // brushGrad (#2678渐变)
            float gradC2R, gradC2G, gradC2B, gradC2A;     // brushGrad2
            float gradType, gradPad0, gradPad1, gradPad2; // brushGrad3
        };
        BrushCB cbData = {};
        cbData.radius = radius; cbData.hardness = hardness;
        cbData.opacity = opacity; cbData.blendMode = (float)blendMode;
        cbData.colorR = r; cbData.colorG = g; cbData.colorB = b;
        cbData.texW = (float)texW; cbData.texH = (float)texH;
        cbData.invTexW = 1.f / texW; cbData.invTexH = 1.f / texH;
        cbData.hasSelection = (selTex != INVALID_TEX) ? 1.f : 0.f;
        cbData.shape = (float)shape;
        cbData.pad3 = aMode;
        // 喷枪需要每帧变化的随机种子 — 用静态计数器
        static uint32_t s_frameSeed = 0;
        if (shape == 2 || shape == 3) s_frameSeed++;
        cbData.frameSeed = (float)s_frameSeed;

        if (!m_brushCB) {
            D3D11_BUFFER_DESC cbd = {};
            cbd.Usage = D3D11_USAGE_DYNAMIC;
            cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            cbd.ByteWidth = sizeof(BrushCB);
            cbd.ByteWidth = (cbd.ByteWidth + 15) & ~15; // 16字节对齐
            g_dx11.device->CreateBuffer(&cbd, nullptr, &m_brushCB);
        }
        D3D11_MAPPED_SUBRESOURCE mp = {};
        if (SUCCEEDED(ctx->Map(m_brushCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) {
            memcpy(mp.pData, &cbData, sizeof(cbData));
            ctx->Unmap(m_brushCB, 0);
        }

        // 构建顶点数据: 每个dab = 4顶点quad (triangle strip)
        // 顶点格式: float2 pos (像素坐标), float2 cornerOffset (-1..1), float dabSeed (per-dab随机种子)
        int totalVerts = dabCount * 4;
        std::vector<float> verts(totalVerts * 5);
        float r2 = radius * 2.f; // quad half-size = 2*radius (放大一倍, 供边缘平滑过渡)
        int vi = 0;
        // 种子策略:
        // - 喷枪(shape==2): per-dab种子(frameSeed*1000+d), 重叠dab颗粒互补 → 连续笔迹
        // - 粉笔(shape==3): per-stroke种子(frameSeed), 同一笔画所有dab共用 → 重叠不互补 → 颗粒感
        //   不同笔画/图层的frameSeed递增 → 颗粒图案不同 → 合并时自然叠加
        // - deterministicSeed(#2878): 确定性种子 — 矢量渲染全量重渲与增量渲染恒等:
        //   喷枪=per-dab位置哈希(重叠互补=连续喷涂语义);
        //   粉笔=strokeSeed(>=0)整笔画共用(调用方按笔画身份传入, 如首锚点
        //   坐标哈希; 重叠不互补=颗粒感+露填充色, 同像素模式per-stroke语义
        //   #14490) — strokeSeed<0回退位置哈希(每dab图案独立互补填平颗粒)
        for (int d = 0; d < dabCount; d++) {
            float dx = dabX[d], dy = dabY[d];
            float dabSeed;
            if (deterministicSeed) {
                if (shape == 3 && strokeSeed >= 0.f) {
                    dabSeed = strokeSeed;   // 粉笔笔画级恒定种子
                } else {
                    // 位置哈希: 量化0.125纹素防浮点噪声; 混合后均匀映射[0,1000)
                    uint32_t hx = (uint32_t)(dx * 8.f), hy = (uint32_t)(dy * 8.f);
                    uint32_t h = hx * 73856093u ^ hy * 19349663u;
                    h ^= h >> 13; h *= 0x5bd1e995u; h ^= h >> 15;
                    dabSeed = (float)(h & 0xFFFFFFu) * (1000.f / 16777216.f);
                }
            } else {
                dabSeed = (shape == 3) ? (float)s_frameSeed
                                       : (float)(s_frameSeed * 1000 + (uint32_t)d);
            }
            verts[vi++] = dx - r2; verts[vi++] = dy - r2; verts[vi++] = -1; verts[vi++] = -1; verts[vi++] = dabSeed;
            verts[vi++] = dx + r2; verts[vi++] = dy - r2; verts[vi++] =  1; verts[vi++] = -1; verts[vi++] = dabSeed;
            verts[vi++] = dx - r2; verts[vi++] = dy + r2; verts[vi++] = -1; verts[vi++] =  1; verts[vi++] = dabSeed;
            verts[vi++] = dx + r2; verts[vi++] = dy + r2; verts[vi++] =  1; verts[vi++] =  1; verts[vi++] = dabSeed;
        }

        // 创建/更新动态顶点缓冲
        UINT stride = 5 * sizeof(float);
        if (!m_brushVB || m_brushVBCap < (size_t)totalVerts * stride) {
            SAFE_RELEASE(m_brushVB);
            D3D11_BUFFER_DESC vbd = {};
            vbd.Usage = D3D11_USAGE_DYNAMIC;
            vbd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
            vbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            vbd.ByteWidth = totalVerts * stride;
            g_dx11.device->CreateBuffer(&vbd, nullptr, &m_brushVB);
            m_brushVBCap = totalVerts * stride;
        }
        if (m_brushVB) {
            D3D11_MAPPED_SUBRESOURCE vmp = {};
            if (SUCCEEDED(ctx->Map(m_brushVB, 0, D3D11_MAP_WRITE_DISCARD, 0, &vmp))) {
                memcpy(vmp.pData, verts.data(), totalVerts * stride);
                ctx->Unmap(m_brushVB, 0);
            }
        }

        // 设置viewport到整个纹理
        D3D11_VIEWPORT vp = {};
        vp.Width = (float)texW; vp.Height = (float)texH;
        vp.MaxDepth = 1.0f;
        ctx->RSSetViewports(1, &vp);

        // 关闭scissor (dab可能在纹理任意位置)
        if (!m_brushRSNoScissor) {
            D3D11_RASTERIZER_DESC rd = {};
            rd.FillMode = D3D11_FILL_SOLID;
            rd.CullMode = D3D11_CULL_NONE;
            rd.DepthClipEnable = FALSE;
            rd.ScissorEnable = FALSE;
            g_dx11.device->CreateRasterizerState(&rd, &m_brushRSNoScissor);
        }

        // 设置着色器
        ctx->PSSetShader(m_brushPS, nullptr, 0);
        ctx->PSSetConstantBuffers(0, 1, &m_brushCB);
        ctx->VSSetShader(m_brushVS, nullptr, 0);
        ctx->VSSetConstantBuffers(0, 1, &m_brushCB);

        // 输入布局: m_brushIL 由后台编译adopt链创建(#2228 主线程零编译;
        // 顶部守卫已确保非空, 此处仅防御)
        if (m_brushIL) {
            ctx->IASetInputLayout(m_brushIL);
            UINT off = 0;
            ctx->IASetVertexBuffers(0, 1, &m_brushVB, &stride, &off);
            ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        }

        // 混合模式 + 通道写入过滤 (RenderTargetWriteMask 只写勾选通道)
        // aMode已在上方计算: 0=正常 1=仅勾A(shader内亮度转A) 2=A不勾(强制不透明,写所有通道)
        int mi = channelMask & 0xF;
        UINT wm = 0;
        if (mi & 1) wm |= D3D11_COLOR_WRITE_ENABLE_RED;
        if (mi & 2) wm |= D3D11_COLOR_WRITE_ENABLE_GREEN;
        if (mi & 4) wm |= D3D11_COLOR_WRITE_ENABLE_BLUE;
        if (mi & 8) wm |= D3D11_COLOR_WRITE_ENABLE_ALPHA;
        if (aMode > 1.5f) wm |= D3D11_COLOR_WRITE_ENABLE_ALPHA; // 强制不透明: A必须写入
        if (blendMode == 1) {
            // 擦除(straight层纹理): dst.a *= (1 - srcAlpha), RGB保持原值
            // (#2734黑边修复: dst=straight存储的图层纹理, RGB和A同乘(1-s)
            // 是预乘思维 → straight像素rgb被缩小, 合成时边缘变黑)
            if (!m_brushEraseBlend[mi]) {
                D3D11_BLEND_DESC ebd = {};
                ebd.RenderTarget[0].BlendEnable = TRUE;
                ebd.RenderTarget[0].SrcBlend = D3D11_BLEND_ZERO;
                ebd.RenderTarget[0].DestBlend = D3D11_BLEND_ONE;   // rgb: dst不变
                ebd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
                ebd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
                ebd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;   // a *= (1-s)
                ebd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
                ebd.RenderTarget[0].RenderTargetWriteMask = wm;
                g_dx11.device->CreateBlendState(&ebd, &m_brushEraseBlend[mi]);
            }
            ctx->OMSetBlendState(m_brushEraseBlend[mi], nullptr, 0xFFFFFFFF);
        } else if (shape == 2 && blendMode != 3) {
            // 喷枪: 颗粒喷洒, RGB=REPLACE(保持非预乘), Alpha=ADD累积
            // 重叠dab通过ADD累积填补颗粒间隙 → 连续笔迹
            // blendMode==3(#14072-8): 矢量边线纹理形状用MAX语义 — ADD累积的
            // 随机方差产生长段低alpha"缝隙", MAX下每个被保留像素alpha=opacity
            // (shader同blendMode对喷枪改用满基alpha), 覆盖连续且透明度精确
            if (!m_brushAirbrushBlend[mi]) {
                D3D11_BLEND_DESC abd = {};
                abd.RenderTarget[0].BlendEnable = TRUE;
                abd.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;          // src.rgb 直接写入(非预乘)
                abd.RenderTarget[0].DestBlend = D3D11_BLEND_ZERO;        // 忽略dst.rgb → RGB=REPLACE
                abd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
                abd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;     // src.a
                abd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;    // dst.a
                abd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;   // result.a = min(1, src.a + dst.a)
                abd.RenderTarget[0].RenderTargetWriteMask = wm;
                g_dx11.device->CreateBlendState(&abd, &m_brushAirbrushBlend[mi]);
            }
            ctx->OMSetBlendState(m_brushAirbrushBlend[mi], nullptr, 0xFFFFFFFF);
        } else {
            // 绘画 (Krita-style): RGB=REPLACE, Alpha=MAX
            // 每个dab写入笔刷颜色和dab mask alpha
            // 重叠dab取alpha最大值 → 同一笔画不会累积超过opacity → 真正的半透明笔迹
            // 柔软边缘: alpha从center(=opacity) smoothstep falloff到edge(=0)
            // aMode==2(强制不透明): shader输出alpha=1 → RGB=笔刷色, dst.a=MAX(1,dst)=不透明
            if (!m_brushPaintBlend[mi]) {
                D3D11_BLEND_DESC bd = {};
                bd.RenderTarget[0].BlendEnable = TRUE;
                bd.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;      // src.rgb直接写入
                bd.RenderTarget[0].DestBlend = D3D11_BLEND_ZERO;    // 忽略dst.rgb
                bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;    // result.rgb = src.rgb
                bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
                bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
                bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_MAX; // result.a = max(src.a, dst.a)
                bd.RenderTarget[0].RenderTargetWriteMask = wm;
                g_dx11.device->CreateBlendState(&bd, &m_brushPaintBlend[mi]);
            }
            ctx->OMSetBlendState(m_brushPaintBlend[mi], nullptr, 0xFFFFFFFF);
        }

        ctx->RSSetState(m_brushRSNoScissor);

        // 绑定selection纹理SRV到PS slot 0 (无选区时绑nullptr)
        if (selTex != INVALID_TEX) {
            auto selIt = g_dx11Textures.find(selTex);
            if (selIt != g_dx11Textures.end() && selIt->second.srv) {
                ctx->PSSetShaderResources(0, 1, &selIt->second.srv);
                ctx->PSSetSamplers(0, 1, &m_samplerState);
            } else {
                ID3D11ShaderResourceView* nullSRV[1] = { nullptr };
                ctx->PSSetShaderResources(0, 1, nullSRV);
            }
        } else {
            ID3D11ShaderResourceView* nullSRV[1] = { nullptr };
            ctx->PSSetShaderResources(0, 1, nullSRV);
        }

        // 绘制: 每个dab 4顶点triangle strip
        for (int d = 0; d < dabCount; d++) {
            ctx->Draw(4, d * 4);
        }
    }

    // (#2678) 渐变填充: 复用brush着色器族(blendMode==2分支), 单quad全图层
    // 预乘src-over混合(ONE/INV_SRC_ALPHA); 着色器未就绪返回false回退CPU
    bool paintGradient(float x0, float y0, float x1, float y1,
                       float c1r, float c1g, float c1b, float c1a,
                       float c2r, float c2g, float c2b, float c2a,
                       int type, int texW, int texH,
                       TexHandle selTex = INVALID_TEX,
                       int channelMask = 0xF) override {
        if (texW <= 0 || texH <= 0) return false;
        if ((channelMask & 0xF) == 0) return false;
        if (!m_brushVS || !m_brushPS || !m_brushIL) {
            dx11KickRenderShadersBg();
            return false;
        }
        auto* ctx = g_dx11.context;

        // aMode与paintDabs一致: 0=正常 1=仅勾A(亮度转A) 2=A不勾(强制不透明)
        float aMode = 0.f;
        if (channelMask == 0x8) aMode = 1.f;
        else if ((channelMask & 0x8) == 0) aMode = 2.f;

        struct BrushCB {
            float radius, hardness, opacity, blendMode;
            float colorR, colorG, colorB, colorA;
            float texW, texH, invTexW, invTexH;
            float hasSelection, shape, frameSeed, pad3;
            float gradX0, gradY0, gradX1, gradY1;
            float gradC2R, gradC2G, gradC2B, gradC2A;
            float gradType, gradPad0, gradPad1, gradPad2;
        };
        BrushCB cbData = {};
        cbData.blendMode = 2.f;   // PS渐变分支
        cbData.colorR = c1r; cbData.colorG = c1g; cbData.colorB = c1b; cbData.colorA = c1a;
        cbData.texW = (float)texW; cbData.texH = (float)texH;
        cbData.invTexW = 1.f / texW; cbData.invTexH = 1.f / texH;
        cbData.hasSelection = (selTex != INVALID_TEX) ? 1.f : 0.f;
        cbData.pad3 = aMode;
        cbData.gradX0 = x0; cbData.gradY0 = y0; cbData.gradX1 = x1; cbData.gradY1 = y1;
        cbData.gradC2R = c2r; cbData.gradC2G = c2g; cbData.gradC2B = c2b; cbData.gradC2A = c2a;
        cbData.gradType = (float)type;

        if (!m_brushCB) {
            D3D11_BUFFER_DESC cbd = {};
            cbd.Usage = D3D11_USAGE_DYNAMIC;
            cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            cbd.ByteWidth = sizeof(BrushCB);
            cbd.ByteWidth = (cbd.ByteWidth + 15) & ~15;
            g_dx11.device->CreateBuffer(&cbd, nullptr, &m_brushCB);
        }
        D3D11_MAPPED_SUBRESOURCE mp = {};
        if (SUCCEEDED(ctx->Map(m_brushCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) {
            memcpy(mp.pData, &cbData, sizeof(cbData));
            ctx->Unmap(m_brushCB, 0);
        }

        // 单quad覆盖整个纹理
        float verts[] = {
            0.f,      0.f,      -1.f, -1.f, 0.f,
            (float)texW, 0.f,       1.f, -1.f, 0.f,
            0.f,      (float)texH, -1.f,  1.f, 0.f,
            (float)texW, (float)texH, 1.f,  1.f, 0.f,
        };
        UINT stride = 5 * sizeof(float);
        if (!m_brushVB || m_brushVBCap < sizeof(verts)) {
            SAFE_RELEASE(m_brushVB);
            D3D11_BUFFER_DESC vbd = {};
            vbd.Usage = D3D11_USAGE_DYNAMIC;
            vbd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
            vbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            vbd.ByteWidth = sizeof(verts);
            g_dx11.device->CreateBuffer(&vbd, nullptr, &m_brushVB);
            m_brushVBCap = sizeof(verts);
        }
        if (m_brushVB) {
            D3D11_MAPPED_SUBRESOURCE vmp = {};
            if (SUCCEEDED(ctx->Map(m_brushVB, 0, D3D11_MAP_WRITE_DISCARD, 0, &vmp))) {
                memcpy(vmp.pData, verts, sizeof(verts));
                ctx->Unmap(m_brushVB, 0);
            }
        }

        D3D11_VIEWPORT vp = {};
        vp.Width = (float)texW; vp.Height = (float)texH;
        vp.MaxDepth = 1.0f;
        ctx->RSSetViewports(1, &vp);

        if (!m_brushRSNoScissor) {
            D3D11_RASTERIZER_DESC rd = {};
            rd.FillMode = D3D11_FILL_SOLID;
            rd.CullMode = D3D11_CULL_NONE;
            rd.DepthClipEnable = FALSE;
            rd.ScissorEnable = FALSE;
            g_dx11.device->CreateRasterizerState(&rd, &m_brushRSNoScissor);
        }

        ctx->PSSetShader(m_brushPS, nullptr, 0);
        ctx->PSSetConstantBuffers(0, 1, &m_brushCB);
        ctx->VSSetShader(m_brushVS, nullptr, 0);
        ctx->VSSetConstantBuffers(0, 1, &m_brushCB);
        ctx->IASetInputLayout(m_brushIL);
        UINT off = 0;
        ctx->IASetVertexBuffers(0, 1, &m_brushVB, &stride, &off);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);

        // 通道写入掩码
        int mi = channelMask & 0xF;
        UINT wm = 0;
        if (mi & 1) wm |= D3D11_COLOR_WRITE_ENABLE_RED;
        if (mi & 2) wm |= D3D11_COLOR_WRITE_ENABLE_GREEN;
        if (mi & 4) wm |= D3D11_COLOR_WRITE_ENABLE_BLUE;
        if (mi & 8) wm |= D3D11_COLOR_WRITE_ENABLE_ALPHA;
        if (aMode > 1.5f) wm |= D3D11_COLOR_WRITE_ENABLE_ALPHA;
        // 预乘src-over: shader输出(rgb*a, a)
        if (!m_gradBlend[mi]) {
            D3D11_BLEND_DESC bd = {};
            bd.RenderTarget[0].BlendEnable = TRUE;
            bd.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
            bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
            bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
            bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
            bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
            bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
            bd.RenderTarget[0].RenderTargetWriteMask = wm;
            g_dx11.device->CreateBlendState(&bd, &m_gradBlend[mi]);
        }
        ctx->OMSetBlendState(m_gradBlend[mi], nullptr, 0xFFFFFFFF);
        ctx->RSSetState(m_brushRSNoScissor);

        // 选区纹理
        if (selTex != INVALID_TEX) {
            auto selIt = g_dx11Textures.find(selTex);
            if (selIt != g_dx11Textures.end() && selIt->second.srv) {
                ctx->PSSetShaderResources(0, 1, &selIt->second.srv);
                ctx->PSSetSamplers(0, 1, &m_samplerState);
            } else {
                ID3D11ShaderResourceView* nullSRV[1] = { nullptr };
                ctx->PSSetShaderResources(0, 1, nullSRV);
            }
        } else {
            ID3D11ShaderResourceView* nullSRV[1] = { nullptr };
            ctx->PSSetShaderResources(0, 1, nullSRV);
        }

        ctx->Draw(4, 0);

        ID3D11ShaderResourceView* nullSRV[1] = { nullptr };
        ctx->PSSetShaderResources(0, 1, nullSRV);
        return true;
    }

    // (#2735任务4) 线框像素变形: 单quad全图层, PS内MLS相似逆映射+多边形SDF蒙版
    // 采样快照重采样+premult over合成直写RT(无blend)。scissor由调用方设置
    // (m_brushRS=ScissorEnable)。着色器未就绪kick后台编译返回false(无CPU回退)。
    bool paintWarp(TexHandle dstTex, TexHandle snapTex,
                   const WarpParams &p) override {
        if (p.texW <= 0 || p.texH <= 0) {
            return false;
        }
        if (p.anchorCount < 3 || p.polyCount < 3) {
            return false;
        }
        if (!m_brushVS || !m_brushIL || !m_warpPS) {
            // 主线程同步加载warp PS: 磁盘cache安装期已预热(cache-hit路径
            // 主线程合法µs级); 异步kick链(编译→mainThreadPost→adopt)实测
            // 未生效, 同步兜底消除对异步链的依赖
            if (!m_warpPS && g_dx11.device) {
                const char* wsrc = shaderMgr::getSource(
                    "hlsl/render/warp_ps.hlsl", "render");
                if (wsrc) {
                    ID3DBlob* wblob = nullptr;
                    if (dx11CompileShaderEx(wsrc, "main", "ps_5_0", 0, &wblob) &&
                        wblob) {
                        ID3D11PixelShader* wps = nullptr;
                        if (SUCCEEDED(g_dx11.device->CreatePixelShader(
                                wblob->GetBufferPointer(),
                                wblob->GetBufferSize(), nullptr, &wps)) && wps) {
                            m_warpPS = wps;
                        }
                        wblob->Release();
                    }
                }
            }
            if (!m_brushVS || !m_brushIL || !m_warpPS) {
                dx11KickRenderShadersBg();
                return false;
            }
        }
        auto itD = g_dx11Textures.find(dstTex);
        auto itS = g_dx11Textures.find(snapTex);
        if (itD == g_dx11Textures.end() || !itD->second.tex ||
            itS == g_dx11Textures.end() || !itS->second.srv) {
            return false;
        }
        if (!beginPaintTarget(dstTex)) {
            return false;
        }
        auto *ctx = g_dx11.context;

        // cb布局: 前7个float4与BrushCB对齐(brush_vs只读wpDim.zw), 后为warp标量
        // 变长数组(旧/新多边形+新/旧锚点)走StructuredBuffer(t1..t4), 无数量上限
        struct F4 { float x, y, z, w; };
        struct WarpCBData {
            F4 meta; F4 pad0, dim, pad1, pad2, pad3, pad4;
            F4 sim, sim2, l2ca, l2cb, c2la, c2lb;
        };
        static_assert(sizeof(WarpCBData) == 13 * 16, "cb layout");
        WarpCBData cb = {};
        cb.meta = { (float)p.anchorCount, (float)p.useSim, p.feather, (float)p.polyCount };
        cb.pad0 = { (float)p.mode, 0.f, 0.f, 0.f };
        cb.dim  = { (float)p.texW, (float)p.texH, 1.f / p.texW, 1.f / p.texH };
        cb.sim  = { p.simCSx, p.simCSy, p.simCDx, p.simCDy };
        cb.sim2 = { p.simK, p.simCosA, p.simSinA, 0.f };
        cb.l2ca = { p.l2c[0], p.l2c[1], p.l2c[2], 0.f };
        cb.l2cb = { p.l2c[3], p.l2c[4], p.l2c[5], 0.f };
        cb.c2la = { p.c2l[0], p.c2l[1], p.c2l[2], 0.f };
        cb.c2lb = { p.c2l[3], p.c2l[4], p.c2l[5], 0.f };
        // t1..t4: 旧多边形/新多边形/新锚点(D)/旧锚点(S) — float4流(画布像素xy)
        static thread_local std::vector<F4> arrTmp;
        const float* arrSrc[4] = { p.polyOld, p.polyNew, p.dstAnchors,
                                   p.srcAnchors };
        int arrCnt[4] = { p.polyCount, p.polyCount, p.anchorCount,
                          p.anchorCount };
        for (int a = 0; a < 4; a++) {
            if (!ensureDynStructBuf(&m_warpArrBuf[a], &m_warpArrSRV[a],
                                    &m_warpArrCap[a], (UINT)arrCnt[a])) {
                endPaintTarget();
                return false;
            }
            arrTmp.resize((size_t)arrCnt[a]);
            for (int i = 0; i < arrCnt[a]; i++)
                arrTmp[i] = { arrSrc[a][i * 2], arrSrc[a][i * 2 + 1], 0.f, 0.f };
            if (!writeDynStructBuf(m_warpArrBuf[a], arrTmp.data(),
                                   arrTmp.size() * 16)) {
                endPaintTarget();
                return false;
            }
        }
        if (!m_warpCB) {
            D3D11_BUFFER_DESC cbd = {};
            cbd.Usage = D3D11_USAGE_DYNAMIC;
            cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            cbd.ByteWidth = sizeof(WarpCBData);
            g_dx11.device->CreateBuffer(&cbd, nullptr, &m_warpCB);
        }
        if (!m_warpCB) { endPaintTarget(); return false; }
        D3D11_MAPPED_SUBRESOURCE mp = {};
        if (SUCCEEDED(ctx->Map(m_warpCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) {
            memcpy(mp.pData, &cb, sizeof(cb));
            ctx->Unmap(m_warpCB, 0);
        }

        float verts[] = {
            0.f,        0.f,        -1.f, -1.f, 0.f,
            (float)p.texW, 0.f,       1.f, -1.f, 0.f,
            0.f,        (float)p.texH, -1.f,  1.f, 0.f,
            (float)p.texW, (float)p.texH, 1.f, 1.f, 0.f,
        };
        UINT stride = 5 * sizeof(float);
        if (!m_brushVB || m_brushVBCap < sizeof(verts)) {
            SAFE_RELEASE(m_brushVB);
            D3D11_BUFFER_DESC vbd = {};
            vbd.Usage = D3D11_USAGE_DYNAMIC;
            vbd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
            vbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            vbd.ByteWidth = sizeof(verts);
            g_dx11.device->CreateBuffer(&vbd, nullptr, &m_brushVB);
            m_brushVBCap = sizeof(verts);
        }
        D3D11_MAPPED_SUBRESOURCE vmp = {};
        if (SUCCEEDED(ctx->Map(m_brushVB, 0, D3D11_MAP_WRITE_DISCARD, 0, &vmp)))
            memcpy(vmp.pData, verts, sizeof(verts));
        ctx->Unmap(m_brushVB, 0);

        D3D11_VIEWPORT vp = {};
        vp.Width = (float)p.texW; vp.Height = (float)p.texH;
        vp.MaxDepth = 1.0f;
        ctx->RSSetViewports(1, &vp);
        if (!m_brushRS) {   // scissor-enabled RS(惰性创建; 画笔族只建过NoScissor版)
            D3D11_RASTERIZER_DESC rd = {};
            rd.FillMode = D3D11_FILL_SOLID;
            rd.CullMode = D3D11_CULL_NONE;
            rd.DepthClipEnable = FALSE;
            rd.ScissorEnable = TRUE;
            g_dx11.device->CreateRasterizerState(&rd, &m_brushRS);
        }
        if (!m_brushRS) {
            endPaintTarget();
            return false;
        }

        ID3D11ShaderResourceView *srvs[5] = { itS->second.srv, m_warpArrSRV[0],
                                              m_warpArrSRV[1], m_warpArrSRV[2],
                                              m_warpArrSRV[3] };
        ctx->PSSetShader(m_warpPS, nullptr, 0);
        ctx->PSSetConstantBuffers(0, 1, &m_warpCB);
        ctx->PSSetShaderResources(0, 5, srvs);
        ctx->PSSetSamplers(0, 1, &m_samplerState);
        ctx->VSSetShader(m_brushVS, nullptr, 0);
        ctx->VSSetConstantBuffers(0, 1, &m_warpCB);
        ctx->IASetInputLayout(m_brushIL);
        UINT off = 0;
        ctx->IASetVertexBuffers(0, 1, &m_brushVB, &stride, &off);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF); // 覆盖写, 无blend
        ctx->RSSetState(m_brushRS);
        // 变形区域scissor(图层本地): 排除残留scissor状态影响, 只跑bbox
        if (p.sw > 0 && p.sh > 0)
            setScissorRect(std::max(0, p.sx), std::max(0, p.sy),
                           std::min(p.sw, p.texW - std::max(0, p.sx)),
                           std::min(p.sh, p.texH - std::max(0, p.sy)));
        ctx->Draw(4, 0);
        setScissorRect(0, 0, 0, 0); // 关闭, 防残留吞后续draw

        ID3D11ShaderResourceView *nullSRV[5] = {};
        ctx->PSSetShaderResources(0, 5, nullSRV);
        endPaintTarget();
        return true;
    }

    // (#2735任务4) 快照预乘化: dst := src的预乘alpha版(直乘→预乘, 一次性)。
    // 预乘域bilinear重采样颜色纯净(AA只衰减alpha)。全quad无scissor无blend。
    bool premulTexture(TexHandle dstTex, TexHandle srcTex, int w, int h) override {
        if (w <= 0 || h <= 0) return false;
        auto itD = g_dx11Textures.find(dstTex);
        auto itS = g_dx11Textures.find(srcTex);
        if (itD == g_dx11Textures.end() || !itD->second.tex ||
            itS == g_dx11Textures.end() || !itS->second.srv)
            return false;
        if (!m_premulPS) {   // 主线程同步加载(同warp PS策略, cache-hit µs级)
            if (g_dx11.device) {
                const char* psrc = shaderMgr::getSource(
                    "hlsl/render/premul_ps.hlsl", "render");
                if (psrc) {
                    ID3DBlob* pb = nullptr;
                    if (dx11CompileShaderEx(psrc, "main", "ps_5_0", 0, &pb) && pb) {
                        ID3D11PixelShader* pps = nullptr;
                        if (SUCCEEDED(g_dx11.device->CreatePixelShader(
                                pb->GetBufferPointer(), pb->GetBufferSize(),
                                nullptr, &pps)) && pps)
                            m_premulPS = pps;
                        pb->Release();
                    }
                }
            }
            if (!m_premulPS) { dx11KickRenderShadersBg(); return false; }
        }
        if (!m_brushVS || !m_brushIL) { dx11KickRenderShadersBg(); return false; }
        if (!beginPaintTarget(dstTex)) return false;
        auto *ctx = g_dx11.context;
        // CB布局对齐BrushCB: dim在第3个float4(brush_vs读zw做NDC)
        struct F4 { float x, y, z, w; };
        struct PremulCBData { F4 pad0, pad1, dim; };
        PremulCBData cb = {};
        cb.dim = { (float)w, (float)h, 1.f / w, 1.f / h };
        if (!m_premulCB) {
            D3D11_BUFFER_DESC cbd = {};
            cbd.Usage = D3D11_USAGE_DYNAMIC;
            cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            cbd.ByteWidth = sizeof(PremulCBData);
            g_dx11.device->CreateBuffer(&cbd, nullptr, &m_premulCB);
        }
        if (!m_premulCB) { endPaintTarget(); return false; }
        D3D11_MAPPED_SUBRESOURCE mp = {};
        if (SUCCEEDED(ctx->Map(m_premulCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) {
            memcpy(mp.pData, &cb, sizeof(cb));
            ctx->Unmap(m_premulCB, 0);
        }
        float verts[] = {
            0.f,        0.f,        -1.f, -1.f, 0.f,
            (float)w,   0.f,         1.f, -1.f, 0.f,
            0.f,        (float)h,   -1.f,  1.f, 0.f,
            (float)w,   (float)h,    1.f,  1.f, 0.f,
        };
        UINT stride = 5 * sizeof(float);
        if (!m_brushVB || m_brushVBCap < sizeof(verts)) {
            SAFE_RELEASE(m_brushVB);
            D3D11_BUFFER_DESC vbd = {};
            vbd.Usage = D3D11_USAGE_DYNAMIC;
            vbd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
            vbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            vbd.ByteWidth = sizeof(verts);
            g_dx11.device->CreateBuffer(&vbd, nullptr, &m_brushVB);
            m_brushVBCap = sizeof(verts);
        }
        D3D11_MAPPED_SUBRESOURCE vmp = {};
        if (SUCCEEDED(ctx->Map(m_brushVB, 0, D3D11_MAP_WRITE_DISCARD, 0, &vmp)))
            memcpy(vmp.pData, verts, sizeof(verts));
        ctx->Unmap(m_brushVB, 0);
        D3D11_VIEWPORT vp = {};
        vp.Width = (float)w; vp.Height = (float)h;
        vp.MaxDepth = 1.0f;
        ctx->RSSetViewports(1, &vp);
        if (!m_brushRSNoScissor) {
            D3D11_RASTERIZER_DESC rd = {};
            rd.FillMode = D3D11_FILL_SOLID;
            rd.CullMode = D3D11_CULL_NONE;
            rd.DepthClipEnable = FALSE;
            g_dx11.device->CreateRasterizerState(&rd, &m_brushRSNoScissor);
        }
        if (!m_brushRSNoScissor) { endPaintTarget(); return false; }
        ctx->PSSetShader(m_premulPS, nullptr, 0);
        ctx->PSSetConstantBuffers(0, 1, &m_premulCB);
        ctx->PSSetShaderResources(0, 1, &itS->second.srv);
        ctx->PSSetSamplers(0, 1, &m_samplerState);
        ctx->VSSetShader(m_brushVS, nullptr, 0);
        ctx->VSSetConstantBuffers(0, 1, &m_premulCB);
        ctx->IASetInputLayout(m_brushIL);
        UINT off = 0;
        ctx->IASetVertexBuffers(0, 1, &m_brushVB, &stride, &off);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);   // 覆盖写, 无blend
        ctx->RSSetState(m_brushRSNoScissor);
        ctx->Draw(4, 0);
        ID3D11ShaderResourceView *nullSRV[1] = { nullptr };
        ctx->PSSetShaderResources(0, 1, nullSRV);
        endPaintTarget();
        return true;
    }

    void readbackTexture(TexHandle tex, uint8_t* out, int offsetX, int offsetY, int subW, int subH) override {
        auto it = g_dx11Textures.find(tex);
        if (it == g_dx11Textures.end() || !it->second.tex) return;
        auto& entry = it->second;
        // 创建staging纹理
        D3D11_TEXTURE2D_DESC desc;
        entry.tex->GetDesc(&desc);
        int readW = subW > 0 ? subW : (int)desc.Width;
        int readH = subH > 0 ? subH : (int)desc.Height;
        int ox = std::max(0, offsetX);
        int oy = std::max(0, offsetY);

        D3D11_TEXTURE2D_DESC sd = desc;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.BindFlags = 0;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        sd.MiscFlags = 0;
        sd.Width = readW; sd.Height = readH;
        ID3D11Texture2D* staging = nullptr;
        if (FAILED(g_dx11.device->CreateTexture2D(&sd, nullptr, &staging))) return;

        D3D11_BOX box;
        box.left = ox; box.top = oy; box.front = 0;
        box.right = ox + readW; box.bottom = oy + readH; box.back = 1;
        g_dx11.context->CopySubresourceRegion(staging, 0, 0, 0, 0, entry.tex, 0, &box);

        D3D11_MAPPED_SUBRESOURCE mp = {};
        if (SUCCEEDED(g_dx11.context->Map(staging, 0, D3D11_MAP_READ, 0, &mp))) {
            int srcPitch = (int)mp.RowPitch;
            // (#2740) 按源格式决定像素宽度: R8_UNORM=1字节(单通道蒙版),
            // 其余(RGBA8)=4字节。staging与源同格式(CopySubresourceRegion)。
            int bpp = (desc.Format == DXGI_FORMAT_R8_UNORM) ? 1 : 4;
            int dstPitch = readW * bpp;
            if (srcPitch == dstPitch) {
                memcpy(out, mp.pData, (size_t)readW * readH * bpp);
            } else {
                for (int row = 0; row < readH; row++)
                    memcpy(out + (size_t)row * dstPitch, (uint8_t*)mp.pData + (size_t)row * srcPitch, dstPitch);
            }
            g_dx11.context->Unmap(staging, 0);
        }
        staging->Release();
    }

    // (#2743) IEEE754 binary16 → binary32。合成RT的premul值域[0,1]内
    // normal精度足够; subnormal(a≈0, byte回读后=0)用精确常数2^-24保正确。
    static float f16ToFloat(uint16_t h) {
        uint32_t sign = (uint32_t)(h >> 15) & 1u;
        uint32_t exp = (uint32_t)(h >> 10) & 0x1Fu;
        uint32_t man = h & 0x3FFu;
        uint32_t bits;
        if (exp == 0) {
            float v = (float)man * 5.9604644775390625e-08f;   // man * 2^-24
            memcpy(&bits, &v, 4);
            bits |= sign << 31;
        } else if (exp == 0x1Fu) {
            bits = (sign << 31) | 0x7F800000u | (man << 13);  // ±inf/nan
        } else {
            bits = (sign << 31) | ((exp - 15u + 127u) << 23) | (man << 13);
        }
        float v; memcpy(&v, &bits, 4);
        return v;
    }

    // (#2743) F16 premul合成RT回读+float域精确unpremul→straight RGBA8
    // (接口说明见render_backend.h; 数学: rgb_out=round8(rgb_premul/a*255))
    void readbackTextureF16Unpremul(TexHandle tex, uint8_t* out,
                                    int offsetX, int offsetY,
                                    int subW, int subH) override {
        auto it = g_dx11Textures.find(tex);
        if (it == g_dx11Textures.end() || !it->second.tex) return;
        auto& entry = it->second;
        D3D11_TEXTURE2D_DESC desc;
        entry.tex->GetDesc(&desc);
        if (desc.Format != DXGI_FORMAT_R16G16B16A16_FLOAT) return;
        int readW = subW > 0 ? subW : (int)desc.Width;
        int readH = subH > 0 ? subH : (int)desc.Height;
        int ox = std::max(0, offsetX);
        int oy = std::max(0, offsetY);
        D3D11_TEXTURE2D_DESC sd = desc;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.BindFlags = 0;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        sd.MiscFlags = 0;
        sd.Width = readW; sd.Height = readH;
        ID3D11Texture2D* staging = nullptr;
        if (FAILED(g_dx11.device->CreateTexture2D(&sd, nullptr, &staging))) return;
        D3D11_BOX box;
        box.left = ox; box.top = oy; box.front = 0;
        box.right = ox + readW; box.bottom = oy + readH; box.back = 1;
        g_dx11.context->CopySubresourceRegion(staging, 0, 0, 0, 0, entry.tex, 0, &box);
        D3D11_MAPPED_SUBRESOURCE mp = {};
        if (SUCCEEDED(g_dx11.context->Map(staging, 0, D3D11_MAP_READ, 0, &mp))) {
            const uint16_t* src = (const uint16_t*)mp.pData;
            int srcPitchElems = (int)mp.RowPitch / 2;   // 每行half元素数
            for (int row = 0; row < readH; row++) {
                const uint16_t* s = src + (size_t)row * srcPitchElems;
                uint8_t* d = out + (size_t)row * readW * 4;
                for (int x = 0; x < readW; x++, s += 4, d += 4) {
                    float a = f16ToFloat(s[3]);
                    if (a <= 0.f) {   // 全透明: rgb无意义, 输出0
                        d[0] = d[1] = d[2] = d[3] = 0;
                        continue;
                    }
                    float inv = a >= 1.f ? 1.f : 1.f / a;   // a=1直通免除法误差
                    float r = f16ToFloat(s[0]) * inv * 255.f + 0.5f;
                    float g = f16ToFloat(s[1]) * inv * 255.f + 0.5f;
                    float b = f16ToFloat(s[2]) * inv * 255.f + 0.5f;
                    float ao = a * 255.f + 0.5f;
                    d[0] = (uint8_t)(r < 0.f ? 0.f : r > 255.f ? 255.f : r);
                    d[1] = (uint8_t)(g < 0.f ? 0.f : g > 255.f ? 255.f : g);
                    d[2] = (uint8_t)(b < 0.f ? 0.f : b > 255.f ? 255.f : b);
                    d[3] = (uint8_t)(ao > 255.f ? 255.f : ao);
                }
            }
            g_dx11.context->Unmap(staging, 0);
        }
        staging->Release();
    }

    // (#2678) 统一raster状态: scissor激活时用带ScissorEnable的变体
    void applyRasterState(ID3D11DeviceContext* ctx) {
        if (m_scissorOn && m_rasterizerStateScissor) {
            D3D11_RECT r = {(LONG)m_scissorX, (LONG)m_scissorY,
                            (LONG)(m_scissorX + m_scissorW), (LONG)(m_scissorY + m_scissorH)};
            ctx->RSSetScissorRects(1, &r);
            ctx->RSSetState(m_rasterizerStateScissor);
        } else {
            ctx->RSSetState(m_rasterizerState);
        }
    }
    void setScissorRect(int x, int y, int w, int h) override {
        if (w <= 0 || h <= 0) {
            m_scissorOn = false;
        } else {
            m_scissorOn = true;
            m_scissorX = x; m_scissorY = y; m_scissorW = w; m_scissorH = h;
        }
        if (g_dx11.context) applyRasterState(g_dx11.context);
    }

    // (#2678) ---- 异步回读实现 ----
    // begin: 主线程发GPU命令(CopySubresourceRegion+event query), 立即返回。
    // poll: 非阻塞GetData(query); 完成时Map(此时无GPU等待)并保持映射。
    // end: 消费者读完像素后Unmap+释放。Map期间GPU管线照常执行(staging不参与)。
    struct Dx11AsyncReadback final : AsyncReadback {
        ID3D11Texture2D* staging = nullptr;
        ID3D11Query* query = nullptr;
        int w = 0, h = 0;
        bool mapped = false;
        bool failed = false;
        D3D11_MAPPED_SUBRESOURCE mapInfo = {};
    };
    AsyncReadback* beginAsyncReadback(TexHandle tex, int x, int y, int w, int h) override {
        auto it = g_dx11Textures.find(tex);
        if (it == g_dx11Textures.end() || !it->second.tex) return nullptr;
        if (w <= 0 || h <= 0) return nullptr;
        D3D11_TEXTURE2D_DESC desc;
        it->second.tex->GetDesc(&desc);
        if (x < 0 || y < 0 || x + w > (int)desc.Width || y + h > (int)desc.Height)
            return nullptr;
        D3D11_TEXTURE2D_DESC sd = desc;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.BindFlags = 0;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        sd.MiscFlags = 0;
        sd.Width = w; sd.Height = h;
        sd.MipLevels = 1; sd.ArraySize = 1; sd.SampleDesc.Count = 1; sd.SampleDesc.Quality = 0;
        ID3D11Texture2D* staging = nullptr;
        if (FAILED(g_dx11.device->CreateTexture2D(&sd, nullptr, &staging)) || !staging)
            return nullptr;
        D3D11_QUERY_DESC qd = {};
        qd.Query = D3D11_QUERY_EVENT;
        ID3D11Query* query = nullptr;
        if (FAILED(g_dx11.device->CreateQuery(&qd, &query)) || !query) {
            staging->Release();
            return nullptr;
        }
        D3D11_BOX box;
        box.left = x; box.top = y; box.front = 0;
        box.right = x + w; box.bottom = y + h; box.back = 1;
        g_dx11.context->CopySubresourceRegion(staging, 0, 0, 0, 0, it->second.tex, 0, &box);
        g_dx11.context->End(query);
        auto* rb = new Dx11AsyncReadback();
        rb->staging = staging; rb->query = query; rb->w = w; rb->h = h;
        return rb;
    }
    bool pollAsyncReadback(AsyncReadback* handle, const uint8_t*& outPtr, int& outRowPitch) override {
        outPtr = nullptr; outRowPitch = 0;
        auto* rb = dynamic_cast<Dx11AsyncReadback*>(handle);
        if (!rb) return true;
        if (rb->failed) return true;
        if (!rb->mapped) {
            BOOL done = FALSE;
            HRESULT hr = g_dx11.context->GetData(rb->query, &done, sizeof(done), 0);
            if (FAILED(hr) || hr == S_FALSE) return false;   // 仍在飞
            if (!done) return false;
            D3D11_MAPPED_SUBRESOURCE mp = {};
            if (FAILED(g_dx11.context->Map(rb->staging, 0, D3D11_MAP_READ, 0, &mp))) {
                rb->failed = true;
                return true;
            }
            rb->mapInfo = mp;
            rb->mapped = true;
        }
        outPtr = (const uint8_t*)rb->mapInfo.pData;
        outRowPitch = (int)rb->mapInfo.RowPitch;
        return true;
    }
    void endAsyncReadback(AsyncReadback* handle) override {
        auto* rb = dynamic_cast<Dx11AsyncReadback*>(handle);
        if (!rb) return;
        if (rb->mapped && rb->staging) g_dx11.context->Unmap(rb->staging, 0);
        if (rb->staging) rb->staging->Release();
        if (rb->query) rb->query->Release();
        delete rb;
    }

    // ---- GPU 调光调色/滤镜 ----
    void copyTexture(TexHandle dstTex, TexHandle srcTex) override {
        auto dit = g_dx11Textures.find(dstTex);
        auto sit = g_dx11Textures.find(srcTex);
        if (dit == g_dx11Textures.end() || sit == g_dx11Textures.end()) return;
        if (!dit->second.tex || !sit->second.tex) return;
        if (dit->second.w != sit->second.w || dit->second.h != sit->second.h) return;
        g_dx11.context->CopyResource(dit->second.tex, sit->second.tex);
    }

    void applyAdjustments(TexHandle srcTex, TexHandle dstTex,
                          int w, int h, const AdjustParams& params) override {
        // #2228 主线程零编译: 缺对象→kick后台+跳过本次(编辑器下帧重试)
        if (!m_adjustVS || !m_adjustPS || !m_adjustIL || !m_fullscreenVB) {
            dx11KickRenderShadersBg();
            return;
        }

        auto sit = g_dx11Textures.find(srcTex);
        if (sit == g_dx11Textures.end() || !sit->second.srv) return;
        auto dit = g_dx11Textures.find(dstTex);
        if (dit == g_dx11Textures.end() || !dit->second.tex) return;

        ID3D11RenderTargetView* rtv = getOrCreateRTV(dstTex);
        if (!rtv) return;

        auto* ctx = g_dx11.context;

        // 更新constant buffer
        struct AdjCB {
            float p0[4], p1[4], p2[4], p3[4], p4[4], p5[4];
            float scrA[84][4]; // sa.xy, (sb-sa).xy
            float scrB[84][4]; // bright, invLen2(项16遗留外提#3343b)
            float spotA[5][4]; // cx, cy, rad, ct
        };
        AdjCB cbData = {};
        cbData.p0[0]=params.hdrExposure; cbData.p0[1]=params.hdrHighlight; cbData.p0[2]=params.hdrShadow; cbData.p0[3]=params.bcBrightness;
        cbData.p1[0]=params.bcContrast; cbData.p1[1]=params.hslHue; cbData.p1[2]=params.hslSaturation; cbData.p1[3]=params.hslLightness;
        cbData.p2[0]=params.levelsBlack; cbData.p2[1]=params.levelsWhite; cbData.p2[2]=params.levelsGamma; cbData.p2[3]=params.cbTemp;
        cbData.p3[0]=params.cbTint; cbData.p3[1]=params.sharpenAmount; cbData.p3[2]=params.noiseAmount; cbData.p3[3]=params.vignetteAmount;
        cbData.p4[0]=params.vignetteSize; cbData.p4[1]=(float)w; cbData.p4[2]=(float)h; cbData.p4[3]=params.filmAmount;
        cbData.p5[0]=params.vintageAmount; cbData.p5[1]=params.scratchSeed;
        // refine3 项16c: 复古损伤 uniform 哈希 CPU 预计算(与 adjust_ps.hlsl iqhash 逐位一致)
        if (params.vintageAmount > 0.001f && params.scratchSeed > 0.0f) {
            auto iq = [](float x, float y) {
                float px = std::fmod(x, 1024.f), py = std::fmod(y, 1024.f);
                float s = std::sin(px * 127.1f + py * 311.7f) +
                          std::sin(py * 269.5f + px * 183.3f) * 0.5f;
                float v = s * 43758.5453f;
                return v - std::floor(v);
            };
            float imgW = (float)w, imgH = (float)h;
            float amt = std::min(std::max(params.vintageAmount, 0.f), 1.f);
            for (int i = 0; i < 84; i++) {
                float fi = (float)i;
                float hx = iq(params.scratchSeed + fi * 17.31f, 3.7f);
                float hy = iq(params.scratchSeed + fi * 29.7f, 8.1f);
                float hl = iq(params.scratchSeed + fi * 41.9f, 5.3f);
                float ha = iq(params.scratchSeed + fi * 57.1f, 9.7f);
                float hb = iq(params.scratchSeed + fi * 73.3f, 2.9f);
                float ang = ha * 6.2832f;
                float len = (0.03f + 0.15f * hl) * imgH * amt;
                cbData.scrA[i][0] = hx * imgW; cbData.scrA[i][1] = hy * imgH;
                cbData.scrA[i][2] = std::cos(ang) * len; cbData.scrA[i][3] = std::sin(ang) * len;
                cbData.scrB[i][0] = 0.06f + 0.16f * hb;
                // 项16遗留收尾(#3343b): 原GPU循环内uniform常量 dot(ba,ba)/max/div
                // 逐像素重算 → pad槽存invLen2(1/max(len2,1), 与adjust_ps.hlsl原式逐位一致)
                float len2 = cbData.scrA[i][2] * cbData.scrA[i][2]
                           + cbData.scrA[i][3] * cbData.scrA[i][3];
                cbData.scrB[i][1] = 1.0f / std::max(len2, 1.0f);
            }
            for (int j = 0; j < 5; j++) {
                float fj = (float)j;
                cbData.spotA[j][0] = iq(params.scratchSeed * 1.13f + fj * 23.7f, 41.3f) * imgW;
                cbData.spotA[j][1] = iq(params.scratchSeed * 1.13f + fj * 37.9f, 47.1f) * imgH;
                cbData.spotA[j][2] = 1.5f + 4.5f * iq(params.scratchSeed * 1.13f + fj * 51.1f, 13.9f);
                cbData.spotA[j][3] = iq(params.scratchSeed * 1.13f + fj * 67.3f, 19.3f);
            }
        }

        if (!m_adjustCB) {
            D3D11_BUFFER_DESC cbd = {};
            cbd.Usage = D3D11_USAGE_DYNAMIC;
            cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            cbd.ByteWidth = sizeof(AdjCB);
            cbd.ByteWidth = (cbd.ByteWidth + 15) & ~15;
            g_dx11.device->CreateBuffer(&cbd, nullptr, &m_adjustCB);
        }
        D3D11_MAPPED_SUBRESOURCE mp = {};
        if (SUCCEEDED(ctx->Map(m_adjustCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) {
            memcpy(mp.pData, &cbData, sizeof(cbData));
            ctx->Unmap(m_adjustCB, 0);
        }

        // 设置RT
        ID3D11RenderTargetView* prevRTV = nullptr;
        ID3D11DepthStencilView* prevDSV = nullptr;
        ctx->OMGetRenderTargets(1, &prevRTV, &prevDSV);
        UINT numVp = 1;
        D3D11_VIEWPORT prevVP;
        ctx->RSGetViewports(&numVp, &prevVP);

        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        D3D11_VIEWPORT vp = {};
        vp.Width = (float)w; vp.Height = (float)h; vp.MaxDepth = 1.f;
        ctx->RSSetViewports(1, &vp);

        drawFullscreenQuad(m_adjustVS, m_adjustPS, m_adjustIL, m_fullscreenVB,
                           m_adjustCB, sizeof(AdjCB), sit->second.srv);

        // 恢复
        ctx->OMSetRenderTargets(1, &prevRTV, prevDSV);
        if (prevRTV) prevRTV->Release();
        if (prevDSV) prevDSV->Release();
        ctx->RSSetViewports(1, &prevVP);
    }

    void applyBlurPass(TexHandle srcTex, TexHandle dstTex,
                       int w, int h, float radius, int direction,
                       const int bbox[4] = nullptr,
                       bool premulIn = false) override {
        // #2228 主线程零编译: 缺对象→kick后台+跳过本次
        if (!m_blurPS || !m_adjustVS || !m_adjustIL || !m_fullscreenVB) {
            dx11KickRenderShadersBg();
            return;
        }

        auto sit = g_dx11Textures.find(srcTex);
        if (sit == g_dx11Textures.end() || !sit->second.srv) return;
        ID3D11RenderTargetView* rtv = getOrCreateRTV(dstTex);
        if (!rtv) return;

        auto* ctx = g_dx11.context;

        // 更新blur constant buffer (#3208) p1.x=premulIn(preult域输入分支)
        struct BlurCB { float p0[4], p1[4]; };
        BlurCB bcb = {{radius, (float)direction, (float)w, (float)h},
                      {premulIn ? 1.f : 0.f, 0.f, 0.f, 0.f}};
        if (!m_blurCB) {
            D3D11_BUFFER_DESC cbd = {};
            cbd.Usage = D3D11_USAGE_DYNAMIC;
            cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            cbd.ByteWidth = sizeof(BlurCB);
            cbd.ByteWidth = (cbd.ByteWidth + 15) & ~15;
            g_dx11.device->CreateBuffer(&cbd, nullptr, &m_blurCB);
        }
        D3D11_MAPPED_SUBRESOURCE mp = {};
        if (SUCCEEDED(ctx->Map(m_blurCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) {
            memcpy(mp.pData, &bcb, sizeof(bcb));
            ctx->Unmap(m_blurCB, 0);
        }

        // 设置RT
        ID3D11RenderTargetView* prevRTV = nullptr;
        ID3D11DepthStencilView* prevDSV = nullptr;
        ctx->OMGetRenderTargets(1, &prevRTV, &prevDSV);
        UINT numVp = 1;
        D3D11_VIEWPORT prevVP;
        ctx->RSGetViewports(&numVp, &prevVP);
        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        D3D11_VIEWPORT vp = {};
        vp.Width = (float)w; vp.Height = (float)h; vp.MaxDepth = 1.f;
        ctx->RSSetViewports(1, &vp);
        if (bbox) {
            // (#3204) 限域: shadow/glow的blur只写bbox域(GPU只跑该域);
            // (#3208) bbox外必须透明(第二次blur会clamp采样bbox±radius域,
            // 旧版域外=上帧残留脏数据污染阴影/辉光边缘带) → 先全清再scissor
            const float cz[4] = { 0.f, 0.f, 0.f, 0.f };
            ctx->ClearRenderTargetView(rtv, cz);
            setScissorRect(std::max(0, bbox[0]), std::max(0, bbox[1]),
                           std::min(w, bbox[2] + 1) - std::max(0, bbox[0]),
                           std::min(h, bbox[3] + 1) - std::max(0, bbox[1]));
        }

        drawFullscreenQuad(m_adjustVS, m_blurPS, m_adjustIL, m_fullscreenVB,
                           m_blurCB, sizeof(BlurCB), sit->second.srv);

        if (bbox) {
            setScissorRect(0, 0, 0, 0);   // 关闭scissor(恢复applyRasterState)
        }
        // 恢复
        ctx->OMSetRenderTargets(1, &prevRTV, prevDSV);
        if (prevRTV) prevRTV->Release();
        if (prevDSV) prevDSV->Release();
        ctx->RSSetViewports(1, &prevVP);
    }

    // (#3199) SVG feDisplacementMap 像素域位移pass: fur形状位图按噪声场重采样
    bool svgDisplacePass(TexHandle srcTex, TexHandle dstTex,
                         int w, int h, const SvgDisplaceParams& p,
                         const int bbox[4] = nullptr) override {
        // 主线程零编译: 缺对象→kick后台+返回false(调用方当帧几何兜底)
        if (!m_displacePS || !m_adjustVS || !m_adjustIL || !m_fullscreenVB) {
            dx11KickRenderShadersBg();
            return false;
        }
        auto sit = g_dx11Textures.find(srcTex);
        if (sit == g_dx11Textures.end() || !sit->second.srv) return false;
        ID3D11RenderTargetView* rtv = getOrCreateRTV(dstTex);
        if (!rtv) return false;

        auto* ctx = g_dx11.context;
        struct DisplaceCB { float dP0[4], dP1[4], dP2[4], dP3[4]; };
        DisplaceCB dcb = {
            {p.freqOverSs, p.amp, p.seed, (float)p.octaves},
            {p.invA0, p.invA1, p.invA2, p.invA3},
            {p.invBiasX, p.invBiasY, (float)w, (float)h},
            {bbox ? (float)bbox[0] : 0.f, bbox ? (float)bbox[1] : 0.f,
             bbox ? (float)bbox[2] : -1.f, bbox ? (float)bbox[3] : -1.f}};
        if (!m_displaceCB) {
            D3D11_BUFFER_DESC cbd = {};
            cbd.Usage = D3D11_USAGE_DYNAMIC;
            cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            cbd.ByteWidth = sizeof(DisplaceCB);
            cbd.ByteWidth = (cbd.ByteWidth + 15) & ~15;
            g_dx11.device->CreateBuffer(&cbd, nullptr, &m_displaceCB);
        }
        D3D11_MAPPED_SUBRESOURCE mp = {};
        if (SUCCEEDED(ctx->Map(m_displaceCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) {
            memcpy(mp.pData, &dcb, sizeof(dcb));
            ctx->Unmap(m_displaceCB, 0);
        }

        ID3D11RenderTargetView* prevRTV = nullptr;
        ID3D11DepthStencilView* prevDSV = nullptr;
        ctx->OMGetRenderTargets(1, &prevRTV, &prevDSV);
        UINT numVp = 1;
        D3D11_VIEWPORT prevVP;
        ctx->RSGetViewports(&numVp, &prevVP);
        ID3D11RasterizerState* prevRS = nullptr;
        ctx->RSGetState(&prevRS);

        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        D3D11_VIEWPORT vp = {};
        vp.Width = (float)w; vp.Height = (float)h; vp.MaxDepth = 1.f;
        ctx->RSSetViewports(1, &vp);
        if (bbox) {
            // (#3204) 限域: 先全清(Replace语义下scissor外必须透明底)再scissor绘制
            const float cz[4] = { 0.f, 0.f, 0.f, 0.f };
            ctx->ClearRenderTargetView(rtv, cz);
            setScissorRect(std::max(0, bbox[0]), std::max(0, bbox[1]),
                           std::min(w, bbox[2] + 1) - std::max(0, bbox[0]),
                           std::min(h, bbox[3] + 1) - std::max(0, bbox[1]));
        }

        drawFullscreenQuad(m_adjustVS, m_displacePS, m_adjustIL, m_fullscreenVB,
                           m_displaceCB, sizeof(DisplaceCB), sit->second.srv);

        if (bbox) setScissorRect(0, 0, 0, 0);   // 关闭scissor(恢复applyRasterState)
        if (prevRS) ctx->RSSetState(prevRS);    // 恢复原raster状态
        ctx->OMSetRenderTargets(1, &prevRTV, prevDSV);
        if (prevRTV) prevRTV->Release();
        if (prevDSV) prevDSV->Release();
        ctx->RSSetViewports(1, &prevVP);
        if (prevRS) prevRS->Release();
        return true;
    }

    // ---- GPU高质量重采样 (#2531): Lanczos3可分离单轴pass ----
    // 视口=dstTex自身尺寸(g_dx11Textures登记的w/h); dir: 0=水平 1=垂直
    bool applyResizePass(TexHandle srcTex, TexHandle dstTex,
                         int srcLen, int dstLen, int dir,
                         bool premulIn, bool unpremulOut) override {
        // 主线程零编译: 缺对象→kick后台+返回false(调用方pending重试)
        if (!m_resizePS || !m_adjustVS || !m_adjustIL || !m_fullscreenVB) {
            dx11KickRenderShadersBg();
            return false;
        }
        if (srcLen <= 0 || dstLen <= 0 || (dir != 0 && dir != 1)) return false;

        auto sit = g_dx11Textures.find(srcTex);
        if (sit == g_dx11Textures.end() || !sit->second.srv) return false;
        auto dit = g_dx11Textures.find(dstTex);
        if (dit == g_dx11Textures.end() || !dit->second.tex) return false;
        // 尺寸校验: dir轴 dstLen 必须=dstTex对应边, 另一轴=源纹理对应边
        if (dir == 0) {
            if ((int)dit->second.w != dstLen ||
                (int)dit->second.h != (int)sit->second.h) return false;
            if ((int)sit->second.w != srcLen) return false;
        } else {
            if ((int)dit->second.h != dstLen ||
                (int)dit->second.w != (int)sit->second.w) return false;
            if ((int)sit->second.h != srcLen) return false;
        }
        ID3D11RenderTargetView* rtv = getOrCreateRTV(dstTex);
        if (!rtv) return false;

        auto* ctx = g_dx11.context;

        // constant buffer: {srcLen,dstLen,isVertical,premulIn} {unpremulOut,...}
        struct ResizeCB { float p0[4], p1[4]; };
        ResizeCB rcb = {{(float)srcLen, (float)dstLen, dir ? 1.f : 0.f,
                         premulIn ? 1.f : 0.f},
                        {unpremulOut ? 1.f : 0.f, 0.f, 0.f, 0.f}};
        if (!m_resizeCB) {
            D3D11_BUFFER_DESC cbd = {};
            cbd.Usage = D3D11_USAGE_DYNAMIC;
            cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            cbd.ByteWidth = sizeof(ResizeCB);
            cbd.ByteWidth = (cbd.ByteWidth + 15) & ~15;
            g_dx11.device->CreateBuffer(&cbd, nullptr, &m_resizeCB);
        }
        D3D11_MAPPED_SUBRESOURCE mp = {};
        if (SUCCEEDED(ctx->Map(m_resizeCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) {
            memcpy(mp.pData, &rcb, sizeof(rcb));
            ctx->Unmap(m_resizeCB, 0);
        }

        // 设置RT (保存/恢复, 同applyBlurPass)
        ID3D11RenderTargetView* prevRTV = nullptr;
        ID3D11DepthStencilView* prevDSV = nullptr;
        ctx->OMGetRenderTargets(1, &prevRTV, &prevDSV);
        UINT numVp = 1;
        D3D11_VIEWPORT prevVP;
        ctx->RSGetViewports(&numVp, &prevVP);

        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        D3D11_VIEWPORT vp = {};
        vp.Width = (float)dit->second.w;
        vp.Height = (float)dit->second.h;
        vp.MaxDepth = 1.f;
        ctx->RSSetViewports(1, &vp);

        drawFullscreenQuad(m_adjustVS, m_resizePS, m_adjustIL, m_fullscreenVB,
                           m_resizeCB, sizeof(ResizeCB), sit->second.srv);

        // 恢复
        ctx->OMSetRenderTargets(1, &prevRTV, prevDSV);
        if (prevRTV) prevRTV->Release();
        if (prevDSV) prevDSV->Release();
        ctx->RSSetViewports(1, &prevVP);
        return true;
    }

    void applyBeautySmooth(TexHandle srcTex, TexHandle dstTex,
                            int w, int h, float strength) override {
        // #2228 主线程零编译: 缺对象→kick后台+跳过本次(beauty复用adjust族VB/IL)
        if (!m_beautySmoothPS || !m_adjustVS || !m_adjustIL || !m_fullscreenVB) {
            dx11KickRenderShadersBg();
            return;
        }

        auto sit = g_dx11Textures.find(srcTex);
        if (sit == g_dx11Textures.end() || !sit->second.srv) return;
        ID3D11RenderTargetView* rtv = getOrCreateRTV(dstTex);
        if (!rtv) return;

        auto* ctx = g_dx11.context;

        // 更新constant buffer
        struct BeautySmoothCB { float strength, texW, texH, radius; };
        BeautySmoothCB cbData = { strength, (float)w, (float)h, 4.0f }; // radius=4 (9x9 kernel)
        if (!m_beautySmoothCB) {
            D3D11_BUFFER_DESC cbd = {};
            cbd.Usage = D3D11_USAGE_DYNAMIC;
            cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            cbd.ByteWidth = sizeof(BeautySmoothCB);
            cbd.ByteWidth = (cbd.ByteWidth + 15) & ~15;
            g_dx11.device->CreateBuffer(&cbd, nullptr, &m_beautySmoothCB);
        }
        D3D11_MAPPED_SUBRESOURCE mp = {};
        if (SUCCEEDED(ctx->Map(m_beautySmoothCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) {
            memcpy(mp.pData, &cbData, sizeof(cbData));
            ctx->Unmap(m_beautySmoothCB, 0);
        }

        // 设置RT
        ID3D11RenderTargetView* prevRTV = nullptr;
        ID3D11DepthStencilView* prevDSV = nullptr;
        ctx->OMGetRenderTargets(1, &prevRTV, &prevDSV);
        UINT numVp = 1;
        D3D11_VIEWPORT prevVP;
        ctx->RSGetViewports(&numVp, &prevVP);

        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        D3D11_VIEWPORT vp = {};
        vp.Width = (float)w; vp.Height = (float)h; vp.MaxDepth = 1.f;
        ctx->RSSetViewports(1, &vp);

        drawFullscreenQuad(m_adjustVS, m_beautySmoothPS, m_adjustIL, m_fullscreenVB,
                           m_beautySmoothCB, sizeof(BeautySmoothCB), sit->second.srv);

        // 恢复
        ctx->OMSetRenderTargets(1, &prevRTV, prevDSV);
        if (prevRTV) prevRTV->Release();
        if (prevDSV) prevDSV->Release();
        ctx->RSSetViewports(1, &prevVP);
    }

    void applyBeautyAdjust(TexHandle srcTex, TexHandle dstTex,
                            int w, int h, const BeautyParams& params) override {
        // #2228 主线程零编译: 缺对象→kick后台+跳过本次
        if (!m_beautyAdjustPS || !m_adjustVS || !m_adjustIL || !m_fullscreenVB) {
            dx11KickRenderShadersBg();
            return;
        }

        auto sit = g_dx11Textures.find(srcTex);
        if (sit == g_dx11Textures.end() || !sit->second.srv) return;
        ID3D11RenderTargetView* rtv = getOrCreateRTV(dstTex);
        if (!rtv) return;

        auto* ctx = g_dx11.context;

        // 更新constant buffer
        struct BeautyCB { float b0[4], b1[4]; };
        BeautyCB cbData = {};
        cbData.b0[0] = params.smooth;    // unused in adjust pass, kept for consistency
        cbData.b0[1] = params.whiten;
        cbData.b0[2] = params.redden;
        cbData.b0[3] = params.sharpen;
        cbData.b1[0] = params.eyeBrighten;
        cbData.b1[1] = params.imgW;
        cbData.b1[2] = params.imgH;
        cbData.b1[3] = 0.f;
        if (!m_beautyAdjustCB) {
            D3D11_BUFFER_DESC cbd = {};
            cbd.Usage = D3D11_USAGE_DYNAMIC;
            cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            cbd.ByteWidth = sizeof(BeautyCB);
            cbd.ByteWidth = (cbd.ByteWidth + 15) & ~15;
            g_dx11.device->CreateBuffer(&cbd, nullptr, &m_beautyAdjustCB);
        }
        D3D11_MAPPED_SUBRESOURCE mp = {};
        if (SUCCEEDED(ctx->Map(m_beautyAdjustCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) {
            memcpy(mp.pData, &cbData, sizeof(cbData));
            ctx->Unmap(m_beautyAdjustCB, 0);
        }

        // 设置RT
        ID3D11RenderTargetView* prevRTV = nullptr;
        ID3D11DepthStencilView* prevDSV = nullptr;
        ctx->OMGetRenderTargets(1, &prevRTV, &prevDSV);
        UINT numVp = 1;
        D3D11_VIEWPORT prevVP;
        ctx->RSGetViewports(&numVp, &prevVP);

        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        D3D11_VIEWPORT vp = {};
        vp.Width = (float)w; vp.Height = (float)h; vp.MaxDepth = 1.f;
        ctx->RSSetViewports(1, &vp);

        drawFullscreenQuad(m_adjustVS, m_beautyAdjustPS, m_adjustIL, m_fullscreenVB,
                           m_beautyAdjustCB, sizeof(BeautyCB), sit->second.srv);

        // 恢复
        ctx->OMSetRenderTargets(1, &prevRTV, prevDSV);
        if (prevRTV) prevRTV->Release();
        if (prevDSV) prevDSV->Release();
        ctx->RSSetViewports(1, &prevVP);
    }

    // ==================== (#2737) 编辑器GPU pass基础 ====================
    // DYNAMIC CB幂等建+WRITE_DISCARD写入
    // (#2778) 容量不足时销毁重建: CB按首次调用尺寸创建后曾被永久复用,
    // 后续更大请求(如polygonCoveragePass边数组: 首个曲线192边3088B→
    // 合并曲线336边5392B)会memcpy越界且shader只读到旧容量内的前缀边
    // =残缺多边形光栅化出错误形状蒙版。GetDesc查现有容量, 不足即重建。
    bool writeCB(ID3D11Buffer** slot, UINT bytes, const void* data) {
        if (*slot) {
            D3D11_BUFFER_DESC cur = {};
            (*slot)->GetDesc(&cur);
            if (cur.ByteWidth < bytes) {   // 旧容量装不下: 重建(所有CB按最大请求幂等升容)
                (*slot)->Release();
                *slot = nullptr;
            }
        }
        if (!*slot) {
            D3D11_BUFFER_DESC cbd = {};
            cbd.Usage = D3D11_USAGE_DYNAMIC;
            cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            cbd.ByteWidth = (bytes + 15) & ~15;   // 16字节对齐
            if (FAILED(g_dx11.device->CreateBuffer(&cbd, nullptr, slot)) || !*slot)
                return false;
        }
        D3D11_MAPPED_SUBRESOURCE mp = {};
        if (SUCCEEDED(g_dx11.context->Map(*slot, 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) {
            memcpy(mp.pData, data, bytes);
            g_dx11.context->Unmap(*slot, 0);
        }
        return true;
    }
    // 蒙版纹理通道判定: 单通道(R8/R16F)→0=取.r; RGBA→1=取.a(选区约定)
    int maskChannelOf(TexHandle tex) {
        auto it = g_dx11Textures.find(tex);
        if (it == g_dx11Textures.end() || !it->second.tex) return 0;
        D3D11_TEXTURE2D_DESC d = {};
        it->second.tex->GetDesc(&d);
        return (d.Format == DXGI_FORMAT_R8_UNORM || d.Format == DXGI_FORMAT_R16_FLOAT) ? 0 : 1;
    }

    // ① 擦除裁剪: PS只输出alpha=clip强度, blend做调制 —
    // straightAlpha(默认): dst.a*=(1-clip), RGB不动(straight层纹理)
    // false: dst.rgb/a同乘(1-clip)(预乘RT, 复用橡皮擦blend)
    void applyEraseClipPass(TexHandle dst, TexHandle clipTex,
                            const Mat4* mvp = nullptr,
                            bool straightAlpha = true) override {
        // 主线程零编译: 缺对象→kick后台+跳过(调用方下帧重试)
        if (!m_eraseClipPS || !m_adjustVS || !m_adjustIL || !m_fullscreenVB) {
            dx11KickRenderShadersBg();
            return;
        }
        auto cit = g_dx11Textures.find(clipTex);
        if (cit == g_dx11Textures.end() || !cit->second.srv) return;

        // CB: {hasMvp, clipChannel} + mvp(列主序; 空时单位阵)
        struct EraseClipCB { float p0[4]; float m[16]; };
        EraseClipCB cb = {};
        cb.p0[0] = mvp ? 1.f : 0.f;
        cb.p0[1] = (float)maskChannelOf(clipTex);
        if (mvp) memcpy(cb.m, mvp, sizeof(cb.m));
        else { cb.m[0] = cb.m[5] = cb.m[10] = cb.m[15] = 1.f; }
        if (!writeCB(&m_eraseClipCB, sizeof(cb), &cb)) return;

        ID3D11BlendState* bs = straightAlpha ? m_eraseClipAlphaBlend
                                             : m_eraseBlendState;
        if (!bs) bs = m_eraseBlendState;
        if (!beginPaintTarget(dst)) return;
        drawEditorPassQuad(m_eraseClipPS, m_eraseClipCB, cit->second.srv,
                           nullptr, bs);
        endPaintTarget();
    }

    // ② 纹理合成: src以over到dstRT(ox,oy)偏移, clip调制alpha
    // (#14072-1) straight over含除法在shader内完成(dst取快照srv, 读写同纹理
    // 禁止) — 旧blend实现rgb=src.rgb*srcA+dst.rgb*(1-srcA)把straight dst当
    // premul混, 半透明RGB被预乘=层内容显示变暗(笔迹抬起后变暗根因)
    // (#3208) srcPremul=true: src为矢量链premul域RT(shader内premul over直出)
    void compositeTexPass(TexHandle dstRT, TexHandle srcTex, TexHandle clipTex,
                          int ox, int oy, int channelMask = 0xF,
                          const int bbox[4] = nullptr,
                          int srcPremul = 0) override {
        if ((channelMask & 0xF) == 0) return;   // 无可写通道, 跳过
        if (!m_compositePS || !m_adjustVS || !m_adjustIL || !m_fullscreenVB) {
            dx11KickRenderShadersBg();
            return;
        }
        auto sit = g_dx11Textures.find(srcTex);
        if (sit == g_dx11Textures.end() || !sit->second.srv) return;
        auto dit = g_dx11Textures.find(dstRT);
        if (dit == g_dx11Textures.end() || !dit->second.tex) return;
        // dst快照(straight): shader采样dst计算over(Replace直写回dstRT)
        // (#2847) 快照复用缓存: 超采样矢量RT(画布×ss)逐曲线全尺寸快照, 每次
        // 分配/销毁大staging纹理既慢又易分配失败(失败=边线静默丢失), 改为按
        // 尺寸复用的进程级缓存
        static TexHandle s_snapCache = INVALID_TEX;
        static int s_snapW = 0, s_snapH = 0;
        if (s_snapCache == INVALID_TEX || s_snapW != dit->second.w ||
            s_snapH != dit->second.h) {
            if (s_snapCache != INVALID_TEX) destroyTexture(s_snapCache);
            s_snapCache = createStagingTexture(dit->second.w, dit->second.h);
            s_snapW = dit->second.w; s_snapH = dit->second.h;
        }
        TexHandle snap = s_snapCache;
        if (snap == INVALID_TEX) return;
        copyTexture(snap, dstRT);
        auto qit = g_dx11Textures.find(snap);
        if (qit == g_dx11Textures.end() || !qit->second.srv) {
            destroyTexture(s_snapCache);
            s_snapCache = INVALID_TEX; s_snapW = 0; s_snapH = 0;
            return;
        }
        ID3D11ShaderResourceView* clipSrv = nullptr;
        if (clipTex != INVALID_TEX) {
            auto cit = g_dx11Textures.find(clipTex);
            if (cit != g_dx11Textures.end() && cit->second.srv) clipSrv = cit->second.srv;
        }

        struct CompositeCB { float p0[4], p1[4], p2[4]; };
        CompositeCB cb = {};
        cb.p0[0] = (float)sit->second.w; cb.p0[1] = (float)sit->second.h;
        cb.p0[2] = 1.f / sit->second.w;  cb.p0[3] = 1.f / sit->second.h;
        cb.p1[0] = (float)dit->second.w; cb.p1[1] = (float)dit->second.h;
        cb.p1[2] = (float)ox;            cb.p1[3] = (float)oy;
        cb.p2[0] = clipSrv ? 1.f : 0.f;
        cb.p2[1] = (float)maskChannelOf(clipTex);
        cb.p2[2] = (float)(channelMask & 0xF);   // shader内复刻旧写掩码语义
        cb.p2[3] = (float)srcPremul;             // (#3208/#3383) 0=straight 1=premul直出 2=premul源→straight出

        if (!writeCB(&m_compositeCB, sizeof(cb), &cb)) return;   // 快照留在缓存
        if (!beginPaintTarget(dstRT)) return;                    // 快照留在缓存
        // (#3204) bbox限域: over pass GPU只跑bbox区域(fur/shadow/glow等限域合成,
        // src越界discard语义不变; nullptr=全槽旧口径)
        if (bbox) {
            int bw = dit->second.w, bh = dit->second.h;
            int x0 = std::max(0, bbox[0]), y0 = std::max(0, bbox[1]);
            int x1 = std::min(bw, bbox[2] + 1), y1 = std::min(bh, bbox[3] + 1);
            if (x1 > x0 && y1 > y0)
                setScissorRect(x0, y0, x1 - x0, y1 - y0);
        }
        drawEditorPassQuad3(m_compositePS, m_compositeCB, sit->second.srv,
                            qit->second.srv, clipSrv, nullptr);   // Replace直写
        if (bbox) setScissorRect(0, 0, 0, 0);   // 关闭scissor
        endPaintTarget();
    }

    // (#2878九轮·黑缝根修) 边线与填充的**premul加法合成**(挖除+合成一步):
    // 旧链=erase(a×(1-M))→composite(over (1-s.a)二次衰减)→AA过渡带alpha谷
    // (黑底图透黑=风主令"边线和填充区的AA区露出黑色底色"); 新链=加法让位
    // (out.a=d.a×(1-M)+s.a, 填充满时AA恒满零谷), 见erase_tex_ps.hlsl。
    // dst取快照(读写同纹理禁止), Replace直写
    void eraseTexPass(TexHandle dstRT, TexHandle srcTex, float opacity,
                      bool doErase) override {
        if (!m_eraseTexPS || !m_adjustVS || !m_adjustIL || !m_fullscreenVB) {
            dx11KickRenderShadersBg();
            return;
        }
        auto sit = g_dx11Textures.find(srcTex);
        if (sit == g_dx11Textures.end() || !sit->second.srv) return;
        auto dit = g_dx11Textures.find(dstRT);
        if (dit == g_dx11Textures.end() || !dit->second.tex) return;
        // (#2847) dst快照按尺寸复用(与compositeTexPass同策略): 逐曲线全尺寸
        // 分配大staging纹理既慢又易失败(失败=填充挖除静默丢失)
        static TexHandle s_snapCache = INVALID_TEX;
        static int s_snapW = 0, s_snapH = 0;
        if (s_snapCache == INVALID_TEX || s_snapW != dit->second.w ||
            s_snapH != dit->second.h) {
            if (s_snapCache != INVALID_TEX) destroyTexture(s_snapCache);
            s_snapCache = createStagingTexture(dit->second.w, dit->second.h);
            s_snapW = dit->second.w; s_snapH = dit->second.h;
        }
        TexHandle snap = s_snapCache;
        if (snap == INVALID_TEX) return;
        copyTexture(snap, dstRT);
        auto qit = g_dx11Textures.find(snap);
        if (qit == g_dx11Textures.end() || !qit->second.srv) {
            destroyTexture(s_snapCache);
            s_snapCache = INVALID_TEX; s_snapW = 0; s_snapH = 0;
            return;
        }
        struct EraseTexCB { float p0[4]; };
        EraseTexCB cb = {};
        cb.p0[0] = 1.f / std::max(opacity, 1e-3f);   // (#2878) invOpacity=覆盖mask分母
        cb.p0[1] = doErase ? 1.f : 0.f;               // (#2878九轮) 闭合填充挖除标志
        if (!writeCB(&m_eraseTexCB, sizeof(cb), &cb)) return;   // 快照留在缓存
        if (!beginPaintTarget(dstRT)) return;                   // 快照留在缓存
        drawEditorPassQuad(m_eraseTexPS, m_eraseTexCB, qit->second.srv,
                           sit->second.srv, nullptr);   // t0=dst快照 t1=src; Replace直写
        endPaintTarget();
    }

    // ②a2 (#2852) 矢量反相线框挖孔: dst(premul RGBA)整体×(1-cov.r) —
    // covTex=polygonCoveragePass产物(R=解析AA覆盖, A恒1); 与eraseTexPass
    // (src.a=边线承载RT的dab覆盖alpha)通道语义不同。premul整体缩放(含RGB)
    // =挖孔区域完全透明, 与位图模式maskCombine(…,2)差集挖孔同语义。
    void eraseCovTexPass(TexHandle dstRT, TexHandle covTex) override {
        if (!m_eraseCovPS || !m_adjustVS || !m_adjustIL || !m_fullscreenVB) {
            dx11KickRenderShadersBg();
            return;
        }
        auto sit = g_dx11Textures.find(covTex);
        if (sit == g_dx11Textures.end() || !sit->second.srv) return;
        auto dit = g_dx11Textures.find(dstRT);
        if (dit == g_dx11Textures.end() || !dit->second.tex) return;
        // (#2847) dst快照按尺寸复用(与eraseTexPass同策略)
        static TexHandle s_covSnapCache = INVALID_TEX;
        static int s_covSnapW = 0, s_covSnapH = 0;
        if (s_covSnapCache == INVALID_TEX || s_covSnapW != dit->second.w ||
            s_covSnapH != dit->second.h) {
            if (s_covSnapCache != INVALID_TEX) destroyTexture(s_covSnapCache);
            s_covSnapCache = createStagingTexture(dit->second.w, dit->second.h);
            s_covSnapW = dit->second.w; s_covSnapH = dit->second.h;
        }
        TexHandle snap = s_covSnapCache;
        if (snap == INVALID_TEX) return;
        copyTexture(snap, dstRT);
        auto qit = g_dx11Textures.find(snap);
        if (qit == g_dx11Textures.end() || !qit->second.srv) {
            destroyTexture(s_covSnapCache);
            s_covSnapCache = INVALID_TEX; s_covSnapW = 0; s_covSnapH = 0;
            return;
        }
        struct EraseCovCB { float p0[4]; };
        EraseCovCB cb = {};   // 预留(shader无常量), 保持CB管线一致
        if (!writeCB(&m_eraseCovCB, sizeof(cb), &cb)) return;   // 快照留在缓存
        if (!beginPaintTarget(dstRT)) return;                   // 快照留在缓存
        drawEditorPassQuad(m_eraseCovPS, m_eraseCovCB, qit->second.srv,
                           sit->second.srv, nullptr);   // t0=dst快照 t1=cov; Replace直写
        endPaintTarget();
    }

    // ②b (#2743) 粘贴apply: 画布空间premul srcRT(F16)按mvp重采样(premul域
    // bilinear无黑边)→float域精确unpremul→blendOver公式(straight over含除法,
    // 与老CPU粘贴editor.h blendOver(strength=1)同语义)→Replace直写层RT
    // (straight约定)。dst层RT快照snapTex由调用方copyTexture提供(读写同
    // 纹理禁止)。mvp=层像素uv→画布uv(同applyEraseClipPass的buildLocalEraseMVP)。
    bool pasteApplyPass(TexHandle dstRT, TexHandle snapTex,
                        TexHandle srcRT, const Mat4& mvp,
                        int channelMask = 0xF) override {
        if ((channelMask & 0xF) == 0) return false;
        if (!m_pasteApplyPS || !m_adjustVS || !m_adjustIL || !m_fullscreenVB) {
            dx11KickRenderShadersBg();
            return false;
        }
        auto dit = g_dx11Textures.find(dstRT);
        auto qit = g_dx11Textures.find(snapTex);
        auto sit = g_dx11Textures.find(srcRT);
        if (dit == g_dx11Textures.end() || !dit->second.tex ||
            qit == g_dx11Textures.end() || !qit->second.srv ||
            sit == g_dx11Textures.end() || !sit->second.srv) return false;
        struct PasteApplyCB { float ctrl[4]; float mvp[16]; };
        PasteApplyCB cb = {};
        cb.ctrl[0] = (float)(channelMask & 0xF);
        memcpy(cb.mvp, mvp, 64);
        if (!writeCB(&m_pasteApplyCB, sizeof(cb), &cb)) return false;
        if (!beginPaintTarget(dstRT)) return false;
        drawEditorPassQuad(m_pasteApplyPS, m_pasteApplyCB, sit->second.srv,
                           qit->second.srv, nullptr);   // 无blend=Replace直写
        endPaintTarget();
        return true;
    }

    // ③ 蒙版并集: dst = max(dst, invert?1-src:src) — BLEND_OP_MAX硬件混合,
    // 幂等可重复调用累积并集
    // (#2740) mvp非空: dst像素NDC经矩阵映射src采样uv(变换感知, shader出界返回0)
    void maskUnionPass(TexHandle dstRT, TexHandle srcMaskTex,
                       bool invert = false,
                       const Mat4* mvp = nullptr) override {
        if (!m_maskUnionPS || !m_adjustVS || !m_adjustIL || !m_fullscreenVB) {
            dx11KickRenderShadersBg();
            return;
        }
        auto sit = g_dx11Textures.find(srcMaskTex);
        if (sit == g_dx11Textures.end() || !sit->second.srv) return;

        // CB: {hasMvp, invert, srcChannel} + mvp(列主序; 空时单位阵, shader按
        // hasMvp=0直通采样)
        struct MaskUnionCB { float p0[4]; float m[16]; };
        MaskUnionCB cb = {};
        cb.p0[0] = mvp ? 1.f : 0.f;
        cb.p0[1] = invert ? 1.f : 0.f;
        cb.p0[2] = (float)maskChannelOf(srcMaskTex);
        if (mvp) memcpy(cb.m, mvp, sizeof(cb.m));
        else { cb.m[0] = cb.m[5] = cb.m[10] = cb.m[15] = 1.f; }
        if (!writeCB(&m_maskUnionCB, sizeof(cb), &cb)) return;

        // dst写掩码: 单通道RT全通道(实际只R存在); RGBA仅A(选区.a约定)
        int bi = maskChannelOf(dstRT);
        if (!m_maskUnionBlend[bi]) {
            D3D11_BLEND_DESC bd = {};
            bd.RenderTarget[0].BlendEnable = TRUE;
            bd.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;         // dst = max(src, dst)
            bd.RenderTarget[0].DestBlend = D3D11_BLEND_ONE;
            bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_MAX;
            bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
            bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
            bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_MAX;
            bd.RenderTarget[0].RenderTargetWriteMask = (bi == 0)
                ? D3D11_COLOR_WRITE_ENABLE_ALL : D3D11_COLOR_WRITE_ENABLE_ALPHA;
            g_dx11.device->CreateBlendState(&bd, &m_maskUnionBlend[bi]);
        }

        if (!beginPaintTarget(dstRT)) return;
        drawEditorPassQuad(m_maskUnionPS, m_maskUnionCB, sit->second.srv,
                           nullptr, m_maskUnionBlend[bi]);
        endPaintTarget();
    }

    // (#2849) 蒙版组合: mode 1=并集(dst=max(dst,v), 复用m_maskUnionBlend硬件MAX)
    // 2=挖孔(dst*=(1-v), SrcBlend=DEST_COLOR: PSOut(1-v)×dst)。返回false=shader
    // 未就绪(已kick后台, 调用方下帧重试) — 与maskUnionPass的差异: 不静默丢内容。
    bool maskCombinePass(TexHandle dstRT, TexHandle srcTex, int mode,
                         bool invert = false) override {
        if (mode != 1 && mode != 2) return false;
        if (!m_maskCombinePS || !m_adjustVS || !m_adjustIL || !m_fullscreenVB) {
            dx11KickRenderShadersBg();
            return false;
        }
        auto sit = g_dx11Textures.find(srcTex);
        if (sit == g_dx11Textures.end() || !sit->second.srv) return false;
        float cb[4] = { (float)mode, invert ? 1.f : 0.f,
                        (float)maskChannelOf(srcTex), 0.f };
        if (!writeCB(&m_maskCombineCB, sizeof(cb), cb)) return false;
        int bi = maskChannelOf(dstRT);
        ID3D11BlendState* bs = nullptr;
        if (mode == 1) {
            if (!m_maskUnionBlend[bi]) {
                D3D11_BLEND_DESC bd = {};
                bd.RenderTarget[0].BlendEnable = TRUE;
                bd.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;      // dst = max(src, dst)
                bd.RenderTarget[0].DestBlend = D3D11_BLEND_ONE;
                bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_MAX;
                bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
                bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
                bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_MAX;
                bd.RenderTarget[0].RenderTargetWriteMask = (bi == 0)
                    ? D3D11_COLOR_WRITE_ENABLE_ALL : D3D11_COLOR_WRITE_ENABLE_ALPHA;
                g_dx11.device->CreateBlendState(&bd, &m_maskUnionBlend[bi]);
            }
            bs = m_maskUnionBlend[bi];
        } else {
            if (bi != 0) return false;   // 挖孔仅支持单通道R8 dst(alpha混合语义不含)
            if (!m_maskCarveBlend) {
                D3D11_BLEND_DESC bd = {};
                bd.RenderTarget[0].BlendEnable = TRUE;
                bd.RenderTarget[0].SrcBlend = D3D11_BLEND_DEST_COLOR;   // dst=(1-v)×dst
                bd.RenderTarget[0].DestBlend = D3D11_BLEND_ZERO;
                bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
                bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_DEST_ALPHA;
                bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
                bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
                bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
                g_dx11.device->CreateBlendState(&bd, &m_maskCarveBlend);
            }
            bs = m_maskCarveBlend;
        }
        if (!bs) return false;
        if (!beginPaintTarget(dstRT)) return false;
        drawEditorPassQuad(m_maskCombinePS, m_maskCombineCB, sit->second.srv,
                           nullptr, bs);
        endPaintTarget();
        return true;
    }

    // ④ alpha提取: src.a → 单通道dstRT(无blend直写)
    void alphaToMaskPass(TexHandle srcTex, TexHandle dstRT) override {
        if (!m_alphaMaskPS || !m_adjustVS || !m_adjustIL || !m_fullscreenVB) {
            dx11KickRenderShadersBg();
            return;
        }
        auto sit = g_dx11Textures.find(srcTex);
        if (sit == g_dx11Textures.end() || !sit->second.srv) return;
        if (!beginPaintTarget(dstRT)) return;
        drawEditorPassQuad(m_alphaMaskPS, nullptr, sit->second.srv,
                           nullptr, m_adjustBlend);
        endPaintTarget();
    }

    // ⑤ (#2749) 调色范围合成: dst = lerp(base, filtered, mask强度) — 全屏quad三SRV,
    // Replace直写(无blend)。mask=画布空间蒙版RT(createMaskTexture产物取.r / RGBA取.a),
    // mvp=dst(层像素)uv→画布uv采样矩阵(null=直通, 画布对齐层)。dst与base/filtered须为
    // 不同纹理(读写无竞争)。返回false=shader未就绪(已kick后台编译)/资源失败。
    bool adjustMaskBlendPass(TexHandle dstRT, TexHandle baseTex, TexHandle filteredTex,
                             TexHandle maskTex, const Mat4* mvp = nullptr) override {
        if (!m_maskBlendPS || !m_adjustVS || !m_adjustIL || !m_fullscreenVB) {
            dx11KickRenderShadersBg();
            return false;
        }
        auto dit = g_dx11Textures.find(dstRT);
        auto bit = g_dx11Textures.find(baseTex);
        auto fit = g_dx11Textures.find(filteredTex);
        auto mit = g_dx11Textures.find(maskTex);
        if (dit == g_dx11Textures.end() || !dit->second.tex ||
            bit == g_dx11Textures.end() || !bit->second.srv ||
            fit == g_dx11Textures.end() || !fit->second.srv ||
            mit == g_dx11Textures.end() || !mit->second.srv) return false;
        struct MaskBlendCB { float p0[4]; float m[16]; };
        MaskBlendCB cb = {};
        cb.p0[0] = mvp ? 1.f : 0.f;
        cb.p0[1] = (float)maskChannelOf(maskTex);
        if (mvp) memcpy(cb.m, mvp, sizeof(cb.m));
        else { cb.m[0] = cb.m[5] = cb.m[10] = cb.m[15] = 1.f; }
        if (!writeCB(&m_maskBlendCB, sizeof(cb), &cb)) return false;
        if (!beginPaintTarget(dstRT)) return false;
        drawEditorPassQuad3(m_maskBlendPS, m_maskBlendCB, bit->second.srv,
                            fit->second.srv, mit->second.srv, nullptr);   // Replace直写
        endPaintTarget();
        return true;
    }

    // (#2741①) flood中间buffer: vis(w*h) + span队列ping-pong + state(32B)
    // + staging回读; 按尺寸缓存复用(热重载换shader不影响buffer)。
    void ensureFloodBuffers(int w, int h) {
        if (m_floodBufW == w && m_floodBufH == h && m_floodVis &&
            m_floodQ[0] && m_floodQ[1] && m_floodState && m_floodStaging)
            return;
        releaseFloodBuffers();
        if (!g_dx11.device) return;
        m_floodQCap = std::min<size_t>((size_t)w * h / 2 + 16, (size_t)4 << 20);
        auto mkStructured = [&](UINT byteWidth, UINT stride,
                                ID3D11Buffer** buf,
                                ID3D11UnorderedAccessView** uav,
                                ID3D11ShaderResourceView** srv,
                                UINT elems) -> bool {
            D3D11_BUFFER_DESC bd = {};
            bd.Usage = D3D11_USAGE_DEFAULT;
            bd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
            bd.StructureByteStride = stride;
            bd.ByteWidth = byteWidth;
            if (FAILED(g_dx11.device->CreateBuffer(&bd, nullptr, buf)) || !*buf)
                return false;
            if (uav) {
                D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
                ud.Format = DXGI_FORMAT_UNKNOWN;   // structured: 元素类型由shader声明
                ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
                ud.Buffer.FirstElement = 0;
                ud.Buffer.NumElements = elems;
                ud.Buffer.Flags = 0;
                if (FAILED(g_dx11.device->CreateUnorderedAccessView(*buf, &ud, uav)))
                    return false;
            }
            if (srv) {
                D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
                sd.Format = DXGI_FORMAT_UNKNOWN;   // structured: 同上
                sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
                sd.Buffer.FirstElement = 0;
                sd.Buffer.NumElements = elems;
                if (FAILED(g_dx11.device->CreateShaderResourceView(*buf, &sd, srv)))
                    return false;
            }
            return true;
        };
        bool ok = mkStructured((UINT)((size_t)w * h * 4), 4, &m_floodVis,
                               &m_floodVisUAV, &m_floodVisSRV, (UINT)((size_t)w * h));
        for (int i = 0; i < 2 && ok; i++)
            ok = mkStructured((UINT)(m_floodQCap * 12), 12, &m_floodQ[i],
                              &m_floodQUAV[i], nullptr, (UINT)m_floodQCap);
        if (ok) ok = mkStructured(32, 16, &m_floodState, &m_floodStateUAV,
                                  nullptr, 2);
        if (ok) {
            D3D11_BUFFER_DESC sd = {};
            sd.Usage = D3D11_USAGE_STAGING;
            sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            sd.ByteWidth = 32;
            ok = SUCCEEDED(g_dx11.device->CreateBuffer(&sd, nullptr, &m_floodStaging));
        }
        if (!ok) { releaseFloodBuffers(); return; }
        m_floodBufW = w; m_floodBufH = h;
    }

    // (#2741①) 洪水填充GPU pass: CS span队列传播(容差匹配+claim原子) +
    // bbox原子归约 + PS apply直写(blendOver公式, dst取自srcCopy)。
    // 循环驱动=每轮32B state同步回读(典型<30轮); 溢出/超限=报错false(层未动)。
    bool floodFillPass(TexHandle layerTex, int w, int h,
                       int sx, int sy, float tol, bool contig,
                       const uint8_t fill[4], int channelMask,
                       TexHandle clipTex, int outBBox[4]) override {
        outBBox[0] = outBBox[1] = 0;
        outBBox[2] = outBBox[3] = -1;
        if (w <= 0 || h <= 0 || (channelMask & 0xF) == 0) return false;
        if (!m_floodCS || !m_floodApplyPS || !m_adjustVS || !m_adjustIL ||
            !m_fullscreenVB) {
            dx11KickRenderShadersBg();
            return false;
        }
        auto lit = g_dx11Textures.find(layerTex);
        if (lit == g_dx11Textures.end() || !lit->second.tex) return false;
        if (sx < 0 || sx >= w || sy < 0 || sy >= h) return false;
        auto* ctx = g_dx11.context;

        // 种子色: GPU纹理权威, 单像素同步回读
        uint8_t seed[4] = {0, 0, 0, 0};
        readbackTexture(layerTex, seed, sx, sy, 1, 1);

        // srcCopy=层旧值副本(apply的dst读+非contig匹配源; RT/SRV同纹理禁令分离)
        TexHandle srcCopy = createStagingTexture(w, h);
        if (!srcCopy) return false;
        copyTexture(srcCopy, layerTex);
        auto sit = g_dx11Textures.find(srcCopy);
        ensureFloodBuffers(w, h);
        if (!sit->second.srv || !m_floodVis || !m_floodQ[0] || !m_floodQ[1] ||
            !m_floodState || !m_floodStaging) {
            destroyTexture(srcCopy);
            return false;
        }
        ID3D11ShaderResourceView* clipSrv = nullptr;
        if (clipTex != INVALID_TEX) {
            auto cit = g_dx11Textures.find(clipTex);
            if (cit != g_dx11Textures.end() && cit->second.srv) clipSrv = cit->second.srv;
        }

        struct FloodCBData {
            float mode, w, h, tol2;
            float seedX, seedY, qcap, bboxMode;
            float seedR, seedG, seedB, seedA;
            float hasClip, pad1, pad2, pad3;
        };
        FloodCBData cb = {};
        cb.w = (float)w; cb.h = (float)h;
        cb.tol2 = (float)(int)(tol * tol * 4);
        cb.seedX = (float)sx; cb.seedY = (float)sy;
        cb.qcap = (float)m_floodQCap;
        cb.seedR = seed[0]; cb.seedG = seed[1];
        cb.seedB = seed[2]; cb.seedA = seed[3];
        cb.hasClip = clipSrv ? 1.f : 0.f;

        uint32_t st[8] = {};
        auto readState = [&]() -> bool {
            ctx->CopyResource(m_floodStaging, m_floodState);
            D3D11_MAPPED_SUBRESOURCE mp = {};
            if (FAILED(ctx->Map(m_floodStaging, 0, D3D11_MAP_READ, 0, &mp)))
                return false;
            memcpy(st, mp.pData, 32);
            ctx->Unmap(m_floodStaging, 0);
            return true;
        };
        auto clearUAVs = [&]() {
            ID3D11UnorderedAccessView* nulls[4] = {};
            ctx->CSSetUnorderedAccessViews(0, 4, nulls, nullptr);
        };
        // 邻接模式: init(种子行扩展入队) → span ping-pong循环至队列空
        if (contig) {
            uint32_t zeros[4] = {0, 0, 0, 0};
            ctx->ClearUnorderedAccessViewUint(m_floodVisUAV, zeros);
            cb.mode = 0.f; cb.bboxMode = 0.f;
            if (!writeCB(&m_floodCB, sizeof(cb), &cb)) {
                destroyTexture(srcCopy);
                return false;
            }
            ID3D11UnorderedAccessView* uavs[4] =
                {m_floodStateUAV, m_floodVisUAV, nullptr, m_floodQUAV[0]};
            ctx->CSSetShader(m_floodCS, nullptr, 0);
            ctx->CSSetConstantBuffers(0, 1, &m_floodCB);
            ID3D11ShaderResourceView* csSrvs[2] = {sit->second.srv, clipSrv};
            ctx->CSSetShaderResources(0, 2, csSrvs);
            ctx->CSSetSamplers(0, 1, &m_samplerState);
            ctx->CSSetUnorderedAccessViews(0, 4, uavs, nullptr);
            ctx->Dispatch(1, 1, 1);
            clearUAVs();
            if (!readState()) { destroyTexture(srcCopy); return false; }
            uint32_t cnt = st[1];           // nextCount=init入队数
            uint32_t bboxInit[4] = {st[4], st[5], st[6], st[7]};
            int readSlot = 0;
            const int kMaxIters = std::min(w * h, 1 << 20) + 64;
            bool ovf = (st[2] != 0);
            for (int it = 0; it < kMaxIters && cnt != 0 && !ovf; it++) {
                // state={cur=cnt, next=0, ovf=0, 0} + bbox初值(保留)
                uint32_t stw[8] = {cnt, 0, 0, 0,
                                   bboxInit[0], bboxInit[1], bboxInit[2], bboxInit[3]};
                ctx->UpdateSubresource(m_floodState, 0, nullptr, stw, 0, 0);
                cb.mode = 1.f;
                if (!writeCB(&m_floodCB, sizeof(cb), &cb)) break;
                int writeSlot = 1 - readSlot;
                ID3D11UnorderedAccessView* u2[4] =
                    {m_floodStateUAV, m_floodVisUAV,
                     m_floodQUAV[readSlot], m_floodQUAV[writeSlot]};
                ctx->CSSetShader(m_floodCS, nullptr, 0);
                ctx->CSSetConstantBuffers(0, 1, &m_floodCB);
                ctx->CSSetShaderResources(0, 2, csSrvs);
                ctx->CSSetSamplers(0, 1, &m_samplerState);
                ctx->CSSetUnorderedAccessViews(0, 4, u2, nullptr);
                ctx->Dispatch((cnt + 63) / 64, 1, 1);
                clearUAVs();
                if (!readState()) break;
                cnt = st[1];
                ovf = (st[2] != 0);
                readSlot = writeSlot;
            }
            if (ovf || cnt != 0) {
                LOGW("[floodFill] GPU传播%s(w=%d h=%d), 放弃本次填充\n",
                         ovf ? "队列溢出" : "迭代超限", w, h);
                destroyTexture(srcCopy);
                return false;
            }
        }
        // bbox: 原子min/max归约(vis或match模式, clip>0门控)
        {
            uint32_t init2[8] = {0, 0, 0, 0, 0x7fffffffu, 0x7fffffffu, 0u, 0u};
            ctx->UpdateSubresource(m_floodState, 0, nullptr, init2, 0, 0);
            cb.mode = 2.f;
            cb.bboxMode = contig ? 0.f : 1.f;
            if (!writeCB(&m_floodCB, sizeof(cb), &cb)) {
                destroyTexture(srcCopy);
                return false;
            }
            ID3D11UnorderedAccessView* u3[4] =
                {m_floodStateUAV, m_floodVisUAV, nullptr, nullptr};
            ctx->CSSetShader(m_floodCS, nullptr, 0);
            ctx->CSSetConstantBuffers(0, 1, &m_floodCB);
            ID3D11ShaderResourceView* csSrvs[2] = {sit->second.srv, clipSrv};
            ctx->CSSetShaderResources(0, 2, csSrvs);
            ctx->CSSetSamplers(0, 1, &m_samplerState);
            ctx->CSSetUnorderedAccessViews(0, 4, u3, nullptr);
            ctx->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
            clearUAVs();
            if (!readState()) { destroyTexture(srcCopy); return false; }
            outBBox[0] = (int)st[4]; outBBox[1] = (int)st[5];
            outBBox[2] = (int)st[6]; outBBox[3] = (int)st[7];
            if (outBBox[0] == 0x7fffffff)   // 空(seed失配/无匹配)
                outBBox[2] = -1;
        }
        if (outBBox[2] >= outBBox[0]) {
            struct FloodApplyCBData {
                float fill[4];
                float contig, hasClip, channelMask, clipChannel;
                float w, h, tol2, pad;
                float seed[4];
            };
            FloodApplyCBData acb = {};
            acb.fill[0] = fill[0] / 255.f; acb.fill[1] = fill[1] / 255.f;
            acb.fill[2] = fill[2] / 255.f; acb.fill[3] = fill[3] / 255.f;
            acb.contig = contig ? 1.f : 0.f;
            acb.hasClip = clipSrv ? 1.f : 0.f;
            acb.channelMask = (float)(channelMask & 0xF);
            acb.clipChannel = (float)maskChannelOf(clipTex);
            acb.w = (float)w; acb.h = (float)h; acb.tol2 = cb.tol2;
            acb.seed[0] = seed[0]; acb.seed[1] = seed[1];
            acb.seed[2] = seed[2]; acb.seed[3] = seed[3];
            if (!writeCB(&m_floodApplyCB, sizeof(acb), &acb)) {
                destroyTexture(srcCopy);
                return false;
            }
            if (beginPaintTarget(layerTex)) {
                setScissorRect(outBBox[0], outBBox[1],
                               outBBox[2] - outBBox[0] + 1,
                               outBBox[3] - outBBox[1] + 1);
                drawEditorPassQuad3(m_floodApplyPS, m_floodApplyCB,
                                    sit->second.srv, m_floodVisSRV, clipSrv,
                                    m_adjustBlend);
                setScissorRect(0, 0, 0, 0);   // 关闭scissor
                endPaintTarget();
            } else {
                destroyTexture(srcCopy);
                return false;
            }
        }
        destroyTexture(srcCopy);
        return true;
    }

    // (#2741②) 文字字形GPU pass: brush族VS(pos=层像素坐标)+动态VB每字形
    // 4顶点strip逐个Draw(paintDabs模式), PS直写blendOver完整公式
    // (dst取自srcTex采样, channelMask特殊语义; 无硬件blend)。
    void textGlyphPass(TexHandle dstRT, TexHandle srcTex, TexHandle atlasTex,
                       TexHandle clipTex, const float* verts, int quadCount,
                       int layerW, int layerH,
                       float cr, float cg, float cb, float ca,
                       int channelMask) override {
        if (quadCount <= 0 || layerW <= 0 || layerH <= 0) return;
        if ((channelMask & 0xF) == 0) return;
        if (!m_textPS || !m_brushVS || !m_brushIL) {
            dx11KickRenderShadersBg();
            return;
        }
        auto ait = g_dx11Textures.find(atlasTex);
        if (ait == g_dx11Textures.end() || !ait->second.srv) return;
        auto sit = g_dx11Textures.find(srcTex);
        if (sit == g_dx11Textures.end() || !sit->second.srv) return;
        auto* ctx = g_dx11.context;

        // VS CB: brush族布局(VS只读brushDim.zw=invW/H, 其余域无效)
        struct BrushCB {
            float radius, hardness, opacity, blendMode;
            float colorR, colorG, colorB, colorA;
            float texW, texH, invTexW, invTexH;
            float hasSelection, shape, frameSeed, pad3;
            float gradX0, gradY0, gradX1, gradY1;
            float gradC2R, gradC2G, gradC2B, gradC2A;
            float gradType, gradPad0, gradPad1, gradPad2;
        };
        BrushCB vcb = {};
        vcb.texW = (float)layerW; vcb.texH = (float)layerH;
        vcb.invTexW = 1.f / layerW; vcb.invTexH = 1.f / layerH;
        if (!writeCB(&m_brushCB, sizeof(vcb), &vcb)) return;

        // PS CB: 颜色+tint控制(aMode同paintDabs: 0=正常 1=仅A亮度 2=forceOpaque)
        float aMode = 0.f;
        if (channelMask == 0x8) aMode = 1.f;
        else if ((channelMask & 0x8) == 0) aMode = 2.f;
        ID3D11ShaderResourceView* clipSrv = nullptr;
        if (clipTex != INVALID_TEX) {
            auto cit = g_dx11Textures.find(clipTex);
            if (cit != g_dx11Textures.end() && cit->second.srv) clipSrv = cit->second.srv;
        }
        struct TextCBData {
            float color[4];
            float aMode, hasClip, clipChannel, pad0;
            float w, h, channelMask, pad1;
        };
        TextCBData pcb = {};
        pcb.color[0] = cr; pcb.color[1] = cg; pcb.color[2] = cb; pcb.color[3] = ca;
        pcb.aMode = aMode;
        pcb.hasClip = clipSrv ? 1.f : 0.f;
        pcb.clipChannel = (float)maskChannelOf(clipTex);
        pcb.w = (float)layerW; pcb.h = (float)layerH;
        pcb.channelMask = (float)(channelMask & 0xF);
        if (!writeCB(&m_textCB, sizeof(pcb), &pcb)) return;

        // 动态VB(brush IL布局: stride 5 float)
        size_t bytes = (size_t)quadCount * 4 * 5 * sizeof(float);
        if (!m_textVB || m_textVBCap < bytes) {
            SAFE_RELEASE(m_textVB);
            D3D11_BUFFER_DESC vbd = {};
            vbd.Usage = D3D11_USAGE_DYNAMIC;
            vbd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
            vbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            vbd.ByteWidth = (UINT)bytes;
            if (FAILED(g_dx11.device->CreateBuffer(&vbd, nullptr, &m_textVB))) {
                m_textVB = nullptr; m_textVBCap = 0;
                return;
            }
            m_textVBCap = bytes;
        }
        D3D11_MAPPED_SUBRESOURCE vmp = {};
        if (FAILED(ctx->Map(m_textVB, 0, D3D11_MAP_WRITE_DISCARD, 0, &vmp))) return;
        memcpy(vmp.pData, verts, bytes);
        ctx->Unmap(m_textVB, 0);

        if (!beginPaintTarget(dstRT)) return;
        auto* ctx2 = g_dx11.context;
        // 解绑SRV再绑(atlas/clip/src三槽)
        ID3D11ShaderResourceView* nullSRV[3] = { nullptr, nullptr, nullptr };
        ctx2->PSSetShaderResources(0, 3, nullSRV);
        ctx2->VSSetShader(m_brushVS, nullptr, 0);
        ctx2->VSSetConstantBuffers(0, 1, &m_brushCB);
        ctx2->PSSetShader(m_textPS, nullptr, 0);
        ctx2->PSSetConstantBuffers(0, 1, &m_textCB);
        UINT stride = 5 * sizeof(float);
        UINT off = 0;
        ctx2->IASetInputLayout(m_brushIL);
        ctx2->IASetVertexBuffers(0, 1, &m_textVB, &stride, &off);
        ctx2->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        ID3D11ShaderResourceView* srvs[3] = { ait->second.srv, clipSrv, sit->second.srv };
        ctx2->PSSetShaderResources(0, 3, srvs);
        ID3D11SamplerState* samps[2] = { m_samplerPoint, m_samplerState };
        ctx2->PSSetSamplers(0, 2, samps);
        if (m_brushRSNoScissor) ctx2->RSSetState(m_brushRSNoScissor);
        ctx2->OMSetBlendState(m_adjustBlend, nullptr, 0xFFFFFFFF);   // 直写
        for (int q = 0; q < quadCount; q++)
            ctx2->Draw(4, q * 4);
        ctx2->PSSetShaderResources(0, 3, nullSRV);
        endPaintTarget();
    }

    // (#2741④) 多边形解析覆盖光栅化: 每像素全边闭式积分(数学上恒等于CPU
    // 差分前缀+穿越列积分), 边数据经StructuredBuffer(t0)上传(无边数上限),
    // scissor=bbox限制光栅。
    // (#3040③) fillRule: 0=nonzero(|winding|, 旧口径) 1=evenodd(mod2奇偶)。
    // (#3191) dstRT=R32F(createStagingTextureR32F产物)→CS逐行精确路径
    // (poly_coverage_cs: O(bbox行×边数+bbox像素), 含fillRule resolve输出
    // 最终coverage); RGBA8 dstRT→旧PS逐像素路径(O(bbox像素×边数), 兜底
    // 超宽RT/CS未就绪场景)。两路数学逐项同式(±½LSB定点量化)。
    static constexpr int kPolyCsMaxW = 3840;   // 与poly_coverage_cs KMAXW一致
    bool polygonCoveragePass(TexHandle dstRT, int w, int h,
                             const float* edges, int edgeCount,
                             const int bbox[4], int fillRule = 0,
                             const float* xform = nullptr) override {
        if (edgeCount <= 0 || w <= 0 || h <= 0) return false;
        auto dit = g_dx11Textures.find(dstRT);
        if (dit == g_dx11Textures.end() || !dit->second.tex) return false;
        D3D11_TEXTURE2D_DESC td = {};
        dit->second.tex->GetDesc(&td);
        bool csPath = m_polyCS && td.Format == DXGI_FORMAT_R32_FLOAT &&
                      w <= kPolyCsMaxW;
        if (!csPath && (!m_polyPS || !m_adjustVS || !m_adjustIL || !m_fullscreenVB)) {
            dx11KickRenderShadersBg();
            return false;
        }
        // CB: control(4B×4) + (#3092)仿射3×float4(useXf=0/magic=0xFC5A时恒等)
        // + (#3191)CS路径bbox第4组float4(PS只声明3组, 大CB对小声明无害)
        float ctrl[16] = {};
        ctrl[0] = (float)w; ctrl[1] = (float)h;
        ctrl[2] = (float)edgeCount; ctrl[3] = (float)fillRule;
        if (xform) {
            ctrl[4] = xform[0]; ctrl[5] = xform[1];
            ctrl[6] = xform[2]; ctrl[7] = xform[3];
            ctrl[8] = xform[4]; ctrl[9] = xform[5];
            ctrl[10] = 1.f; ctrl[11] = 64602.f;   // useXf + magic(0xFC5A)
        }
        if (csPath) {
            ctrl[12] = (float)bbox[0]; ctrl[13] = (float)bbox[1];
            ctrl[14] = (float)bbox[2]; ctrl[15] = (float)bbox[3];
        }
        if (!writeCB(&m_polyCB, csPath ? sizeof(ctrl) : 12 * sizeof(float), ctrl))
            return false;
        // 边数组 → DYNAMIC StructuredBuffer(t0), 无边数上限 — 绕组填充须
        // 单pass全边求和, 旧CB路径容量上限曾静默拒绝数千边复杂线框=eraseMask全0。
        // (#3204) 8槽轮换(成员声明处注释), 消同帧数十次DISCARD Map的rename阻塞。
        m_polyEdgeSlot = (m_polyEdgeSlot + 1) % kPolyEdgeSlots;
        int es = m_polyEdgeSlot;
        if (!ensureDynStructBuf(&m_polyEdgeBuf[es], &m_polyEdgeSRV[es],
                                &m_polyEdgeCap[es], (UINT)edgeCount))
            return false;
        if (!writeDynStructBuf(m_polyEdgeBuf[es], edges, (size_t)edgeCount * 16))
            return false;
        if (csPath) {
            // CS逐行精确路径: Dispatch(bbox行) — 无RT/viewport/scissor; 覆盖RT
            // 同帧被shade绑SRV, 绑UAV前本纹SRV须已解绑(前一shade end时已解绑)。
            // (#3204) 去掉全纹ClearUAV: 47次/帧×全RT清零=75MB/帧纯清零带宽
            // (svgcov段~1-2ms); CS内已按bbox列清行缓冲+resolve只写bbox列,
            // shade严格按bbox scissor读取 → bbox外残留数据永不被消费。
            ID3D11UnorderedAccessView* uav = getOrCreateUAV(dstRT);
            if (!uav) return false;
            auto* ctx = g_dx11.context;
            ID3D11ShaderResourceView* nullSRV[1] = { nullptr };
            ctx->CSSetShaderResources(0, 1, nullSRV);
            ctx->CSSetConstantBuffers(0, 1, &m_polyCB);
            ctx->CSSetShaderResources(0, 1, &m_polyEdgeSRV[es]);
            ctx->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
            ctx->CSSetShader(m_polyCS, nullptr, 0);
            UINT bh = (UINT)std::max(1, bbox[3] - bbox[1] + 1);
            ctx->Dispatch(1, bh, 1);
            // 解绑: 同纹随后绑SRV(vectorShadePass), UAV/SRV共存禁令
            ID3D11UnorderedAccessView* nullUAV[1] = { nullptr };
            ctx->CSSetUnorderedAccessViews(0, 1, nullUAV, nullptr);
            ctx->CSSetShaderResources(0, 1, nullSRV);
            ctx->CSSetShader(nullptr, nullptr, 0);
            return true;
        }
        if (!beginPaintTarget(dstRT)) return false;
        // (#3191) 清零并入本pass(接口语义升级: dstRT内容无需调用方预清零) —
        // 动画每帧重放路径调用方前置begin+clear对R32F dstRT必失败(R32F无
        // RTV bind), 且40+次/帧的全屏clear是独立开销源。
        clearCurrentTarget(0.f, 0.f, 0.f, 0.f);
        setScissorRect(bbox[0], bbox[1], bbox[2] - bbox[0] + 1,
                       bbox[3] - bbox[1] + 1);
        drawEditorPassQuad(m_polyPS, m_polyCB, m_polyEdgeSRV[es], nullptr,
                           m_adjustBlend);
        setScissorRect(0, 0, 0, 0);   // 关闭scissor
        endPaintTarget();
        return true;
    }

    // (#2820/#13997) 矢量线框上色pass: covRT(R=polygonCoveragePass覆盖率, 解析AA)
    // → 样式颜色(纯色/线性/径向/角度渐变, 两端色各带alpha)premul over 累加写dstRT。
    // 逐曲线调用 → 调用次序=遮盖次序; scissor=bbox限制光栅区域。
    bool vectorShadePass(TexHandle dstRT, TexHandle covTex, int w, int h,
                         const VectorShadeParams& p, const int bbox[4]) override {
        if (w <= 0 || h <= 0) return false;
        if (!m_vectorPS || !m_adjustVS || !m_adjustIL || !m_fullscreenVB) {
            dx11KickRenderShadersBg();
            return false;
        }
        auto dit = g_dx11Textures.find(dstRT);
        if (dit == g_dx11Textures.end() || !dit->second.tex) return false;
        auto cit = g_dx11Textures.find(covTex);
        if (cit == g_dx11Textures.end() || !cit->second.srv) return false;
        // CB布局与vector_shade_ps.hlsl一致: col0/col1/geom/ctrl/focus 各float4
        // (#3040①) ctrl.w=spread; focus=(fx,fy,hasFocus,nstops)
        float cb[24];
        cb[0] = p.col0[0]; cb[1] = p.col0[1]; cb[2] = p.col0[2]; cb[3] = p.col0[3];
        cb[4] = p.col1[0]; cb[5] = p.col1[1]; cb[6] = p.col1[2]; cb[7] = p.col1[3];
        cb[8] = p.gx0; cb[9] = p.gy0; cb[10] = p.gx1; cb[11] = p.gy1;
        cb[12] = p.mode; cb[13] = p.hasGrad; cb[14] = p.opacity; cb[15] = (float)p.spread;
        cb[16] = p.fx; cb[17] = p.fy; cb[18] = (float)p.hasFocus; cb[19] = (float)p.nstops;
        cb[20] = p.covXf[0]; cb[21] = p.covXf[1]; cb[22] = p.covXf[2]; cb[23] = p.covXf[3];
        if (!writeCB(&m_vectorCB, sizeof(cb), cb)) return false;
        // (#3040①) stop表cbuffer(b1): pos[16](.x)+col[16](rgba), 表域外=端stop色
        if (p.nstops >= 2) {
            float stops[32 * 4] = {};
            for (int s = 0; s < p.nstops && s < 16; ++s) {
                stops[s * 4 + 0] = p.stopPos[s];
                for (int k = 0; k < 4; ++k) stops[16 * 4 + s * 4 + k] = p.stopCol[s * 4 + k];
            }
            if (!writeCB(&m_vectorStopsCB, sizeof(stops), stops)) return false;
        }
        // (#3191 v5取证) 径向渐变CB值/viewport dump(太阳中心偏移定位), 2s节流
        if ((int)p.mode == 1) {
            static auto s_lastSh = std::chrono::steady_clock::now();
            if (std::chrono::steady_clock::now() - s_lastSh > std::chrono::seconds(2)) {
                s_lastSh = std::chrono::steady_clock::now();
                float vp[4] = {-1, -1, -1, -1};
                UINT nvp = 1;
                g_dx11.context->RSGetViewports(&nvp, (D3D11_VIEWPORT*)vp);
                LOGD("[geodbg] shade CB: g0=(%.2f,%.2f) g1=(%.2f,%.2f) mode=%d nstops=%d "
                     "focus=%d(%.2f,%.2f) rt=%dx%d vp=(%.1f,%.1f,%.1f,%.1f) bb=[%d,%d,%d,%d]\n",
                     cb[8], cb[9], cb[10], cb[11], (int)cb[12], (int)cb[19],
                     (int)cb[18], cb[16], cb[17], w, h, vp[0], vp[1], vp[2], vp[3],
                     bbox[0], bbox[1], bbox[2], bbox[3]);
            }
        }
        if (!beginPaintTarget(dstRT)) return false;
        setScissorRect(bbox[0], bbox[1], bbox[2] - bbox[0] + 1,
                       bbox[3] - bbox[1] + 1);
        // (#2878) straight over(SRC_ALPHA/INV_SRC_ALPHA): 矢量RT约定=straight
        // (ps.hlsl premulSample逐texel rgb*a采样)。旧premul over(ONE/INV_SRC_
        // ALPHA)+premul输出被straight采样二次乘a=半透明边界cov²暗化(边线
        // 与填充交界黑线根因)
        if (!m_vectorShadeBlend) {
            D3D11_BLEND_DESC bd = {};
            bd.RenderTarget[0].BlendEnable = TRUE;
            bd.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
            bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
            bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
            // (#3158 P1根修) alpha通道over需SrcBlendAlpha=ONE: dstA=srcA+dstA_old*(1-srcA)。
            // 旧SRC_ALPHA→dstA=srcA²+dstA_old*(1-srcA): 半透明区/AA边缘过度透明
            // (云opacity0.6 over不透明天空dstA=0.36+0.4=0.76应1.0; AA边缘coverage0.5→0.25+0.5=0.75)
            // →透系统桌面(P1)/边缘透白底显白边。不透明srcA=1两种口径均dstA=1零回归。
            bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
            bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
            bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
            bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
            g_dx11.device->CreateBlendState(&bd, &m_vectorShadeBlend);
        }
        // b1=stop表(仅nstops>=2时写入; drawEditorPassQuad只绑b0, b1需手动绑)
        if (p.nstops >= 2 && m_vectorStopsCB) {
            ID3D11Buffer* stopBuf = m_vectorStopsCB;
            g_dx11.context->PSSetConstantBuffers(1, 1, &stopBuf);
        } else {
            ID3D11Buffer* nullBuf = nullptr;
            g_dx11.context->PSSetConstantBuffers(1, 1, &nullBuf);
        }
        drawEditorPassQuad(m_vectorPS, m_vectorCB, cit->second.srv, nullptr,
                           m_vectorShadeBlend);
        setScissorRect(0, 0, 0, 0);
        endPaintTarget();
        return true;
    }

    // (#2741④) 通用滤镜pass: src(层旧值副本)→filtered→选区mix直写dstRT。
    void filterMiscPass(TexHandle dstRT, TexHandle srcTex, TexHandle clipTex,
                        int w, int h, int mode, float p0, float p1) override {
        if (w <= 0 || h <= 0 || mode < 0 || mode > 5) return;
        if (!m_filterMiscPS || !m_adjustVS || !m_adjustIL || !m_fullscreenVB) {
            dx11KickRenderShadersBg();
            return;
        }
        auto sit = g_dx11Textures.find(srcTex);
        if (sit == g_dx11Textures.end() || !sit->second.srv) return;
        auto dit = g_dx11Textures.find(dstRT);
        if (dit == g_dx11Textures.end() || !dit->second.tex) return;
        ID3D11ShaderResourceView* clipSrv = nullptr;
        if (clipTex != INVALID_TEX) {
            auto cit = g_dx11Textures.find(clipTex);
            if (cit != g_dx11Textures.end() && cit->second.srv) clipSrv = cit->second.srv;
        }
        struct FilterCBData {
            float mode, w, h, pad0;
            float p0, p1, hasClip, pad1;
        };
        FilterCBData cb = {};
        cb.mode = (float)mode; cb.w = (float)w; cb.h = (float)h;
        cb.p0 = p0; cb.p1 = p1;
        cb.hasClip = clipSrv ? 1.f : 0.f;
        if (!writeCB(&m_filterMiscCB, sizeof(cb), &cb)) return;
        if (!beginPaintTarget(dstRT)) return;
        drawEditorPassQuad(m_filterMiscPS, m_filterMiscCB, sit->second.srv,
                           clipSrv, m_adjustBlend);
        endPaintTarget();
    }

    bool drawInvertCursor(float sx, float sy, float radius, int shape) override {
        if (radius < 1.0f) return false;
        if (!g_dx11.context) return false;
        // #2228 主线程零编译: 缺对象→kick后台+跳过本帧(反色光标短暂缺席)
        if (!m_cursorVS || !m_cursorPS || !m_cursorVB || !m_cursorIL ||
            !m_cursorCB || !m_cursorInvertBlend) {
            dx11KickRenderShadersBg();
            return false;
        }

        auto* ctx = g_dx11.context;
        int fbW = g_dx11.width, fbH = g_dx11.height;

        // 更新constant buffer
        struct CursorCBData {
            float sx, sy, invW, invH;  // cursorPos
            float radius, shape, pad1, pad2; // cursorParam
        };
        CursorCBData cbData = { sx, sy, 1.0f/fbW, 1.0f/fbH, radius, (float)shape, 0, 0 };
        D3D11_MAPPED_SUBRESOURCE mp = {};
        if (SUCCEEDED(ctx->Map(m_cursorCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) {
            memcpy(mp.pData, &cbData, sizeof(cbData));
            ctx->Unmap(m_cursorCB, 0);
        }

        // #2571: 光标落点 = present 真正上屏的 RT (dx11CursorTargetRtv 权威
        // 判定)。#9656 的 "Present 经 upscaler/直拷到 backbuffer" 路径在合成
        // 出口 blit 架构下已不存在, g_dx11.rtv(=sceneTex) 在 composite 之后
        // 无人消费 — 画它不上屏。颗粒hash逐像素一致仍成立(目标均为无MSAA RT)
        // 保存当前RT/viewport
        ID3D11RenderTargetView* prevRTV = nullptr;
        ID3D11DepthStencilView* prevDSV = nullptr;
        ctx->OMGetRenderTargets(1, &prevRTV, &prevDSV);
        UINT numVp = 1; D3D11_VIEWPORT prevVP;
        ctx->RSGetViewports(&numVp, &prevVP);

        // 绑定光标落点 RT (UPLW/WARP→sceneTex; HDR→uiTex; 其余→backbuffer)
        ID3D11RenderTargetView* rtv = dx11CursorTargetRtv();
        if (!rtv) { if (prevRTV) prevRTV->Release(); if (prevDSV) prevDSV->Release(); return false; }
        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        D3D11_VIEWPORT vp = {};
        vp.Width = (float)fbW; vp.Height = (float)fbH; vp.MaxDepth = 1.f;
        ctx->RSSetViewports(1, &vp);

        // 设置shader
        ctx->VSSetShader(m_cursorVS, nullptr, 0);
        ctx->PSSetShader(m_cursorPS, nullptr, 0);
        ctx->VSSetConstantBuffers(0, 1, &m_cursorCB);
        ctx->PSSetConstantBuffers(0, 1, &m_cursorCB);

        // 设置顶点缓冲
        UINT stride = 2 * sizeof(float), off = 0;
        ctx->IASetInputLayout(m_cursorIL);
        ctx->IASetVertexBuffers(0, 1, &m_cursorVB, &stride, &off);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);

        // 关闭depth/cull
        if (m_rasterizerState) applyRasterState(ctx);

        // 反色blend
        float blendFactor[4] = {0,0,0,0};
        ctx->OMSetBlendState(m_cursorInvertBlend, blendFactor, 0xFFFFFFFF);

        // 绘制4顶点quad
        ctx->Draw(4, 0);

        // 恢复
        ctx->OMSetRenderTargets(1, &prevRTV, prevDSV);
        if (prevRTV) prevRTV->Release();
        if (prevDSV) prevDSV->Release();
        ctx->RSSetViewports(1, &prevVP);

        // (#2569/#2571) 写主 RT(反色光标) → 纳入 scenesnap dirty 协议。
        // #2571 起光标落点由 dx11CursorTargetRtv 决定, 仅 UPLW/WARP 回读
        // 路径真正写 sceneTex(快照源); uiTex/backbuffer 非快照源无需声明。
        // (当前时序在全部快照消费者之后属防御性同步; 未来若有消费者排到
        // 编辑器UI之后, 无声明即读到旧内容)
        if (rtv == g_dx11.rtv) {
            int x0 = (int)(sx - radius) - 1, y0 = (int)(sy - radius) - 1;
            int x1 = (int)(sx + radius) + 2, y1 = (int)(sy + radius) + 2;
            if (x0 < 0) x0 = 0;
            if (y0 < 0) y0 = 0;
            if (x1 > g_dx11.width)  x1 = g_dx11.width;
            if (y1 > g_dx11.height) y1 = g_dx11.height;
            if (x1 > x0 && y1 > y0) {
                const int box[4] = { x0, y0, x1, y1 };
                scenesnap::dirty(box);
            }
            scenesnap::dbgNoteMainRtWrite("cursor");
        }
        return true;   // 已绘制到呈现目标(是否上屏由调用方按Present结果确认)
    }

private:
    struct MeshInfo { ID3D11Buffer* vb=nullptr; ID3D11Buffer* ib=nullptr; int indexCount=0,vertexCount=0; UINT stride=0; };
    BackendConfig m_cfg;
    ID3D11VertexShader* m_vs=nullptr; ID3D11PixelShader* m_ps=nullptr;
    ID3D11InputLayout* m_inputLayout=nullptr;
    ID3DBlob* m_vsBlob=nullptr;
    ID3D11BlendState* m_blendState=nullptr; ID3D11BlendState* m_eraseBlendState=nullptr;
    ID3D11BlendState* m_eraseClipAlphaBlend = nullptr;   // (#2738) straight擦除: 只调制A
    ID3D11SamplerState* m_samplerState=nullptr;
    ID3D11RasterizerState* m_rasterizerState=nullptr;
    ID3D11RasterizerState* m_rasterizerStateScissor=nullptr; // (#2678)scissor变体
    bool m_scissorOn=false;                       // (#2678)scissor激活标志
    int m_scissorX=0, m_scissorY=0, m_scissorW=0, m_scissorH=0;
    int m_blendMode = 0; // 0=Normal, 1=Erase
    ID3D11Buffer* m_cbufVS=nullptr; ID3D11Buffer* m_cbufPS=nullptr;
    float m_forceOpaque = 0.0f;  // 0=alpha 1=视频强制不透明
    float m_checkerMode = 0.0f;  // shader标志：棋盘格模式
    float m_checkerScaleX = 64.0f, m_checkerScaleY = 64.0f; // 棋盘格密度(每轴)
    bool m_tileMode = false; // WRAP寻址模式
    bool m_nearestFilter = false; // 最近邻过滤(像素点对点)
    // VR 立体重投影参数（setVrViewParams 写入, renderMesh 送上 PS cbuffer）
    int m_vrProjMode = 0;      // 0=关 1=equirect180(VR180) 2=equirect(360°全景)
    float m_vrYaw = 0.f, m_vrPitch = 0.f;   // 视角(度)
    float m_vrTanHalf = 1.f;   // tan(输出水平FOV/2), 90°FOV=1.0
    float m_vrEyeHalf = 1.5707964f; // (占位; cbuffer布局不动)
    float m_vrAspect = 1.f;    // 输出窗口 高/宽
    float m_vrOutProj = 0.f;   // 输出投影: 0=透视rectilinear 1=圆柱cylindrical
    ID3D11SamplerState* m_samplerWrap = nullptr;
    ID3D11SamplerState* m_samplerPoint = nullptr; // POINT过滤(像素点对点)
    std::unordered_map<MeshHandle, MeshInfo> m_meshes;
    std::unordered_map<MeshHandle, int> m_meshDiv;
    MeshHandle m_nextMeshId = 1;

    // GPU画笔
    ID3D11VertexShader* m_brushVS = nullptr;
    ID3D11PixelShader* m_brushPS = nullptr;
    ID3D11Buffer* m_brushCB = nullptr;
    ID3D11Buffer* m_brushVB = nullptr;
    size_t m_brushVBCap = 0;
    ID3D11InputLayout* m_brushIL = nullptr;
    // [channelMask]索引惰性缓存(位掩码bit0=R bit1=G bit2=B bit3=A), 通道写入过滤
    ID3D11BlendState* m_brushPaintBlend[16] = {};   // MAX alpha (圆形/斜条/扁平)
    ID3D11BlendState* m_brushAirbrushBlend[16] = {}; // ADD alpha (喷枪: 累积)
    ID3D11BlendState* m_brushEraseBlend[16] = {};
    ID3D11BlendState* m_gradBlend[16] = {};          // (#2678渐变) 预乘src-over
    ID3D11RasterizerState* m_brushRS = nullptr;
    ID3D11RasterizerState* m_brushRSNoScissor = nullptr;
    // (#2735任务4) 线框像素变形: 独立PS+大CB(锚点/多边形数组), VS/IL复用brush族
    ID3D11PixelShader* m_warpPS = nullptr;
    ID3D11PixelShader* m_premulPS = nullptr;   // (#2735) 快照预乘化pass
    ID3D11Buffer* m_warpCB = nullptr;
    ID3D11Buffer* m_premulCB = nullptr;   // (#2735) 快照预乘化pass CB
    ID3D11RenderTargetView* m_savedRTV = nullptr;
    ID3D11DepthStencilView* m_savedDSV = nullptr;
    D3D11_VIEWPORT m_savedViewport = {};
    bool m_hasSavedViewport = false;
    TexHandle m_paintTexId = 0;
    std::unordered_map<TexHandle, ID3D11RenderTargetView*> g_brushRTVs;
    // (#3191) polygonCoveragePass CS路径的R32F覆盖RT UAV缓存(destroyTexture清理)
    std::unordered_map<TexHandle, ID3D11UnorderedAccessView*> g_polyUAVs;
    ID3D11UnorderedAccessView* getOrCreateUAV(TexHandle tex) {
        auto uit = g_polyUAVs.find(tex);
        if (uit != g_polyUAVs.end() && uit->second) return uit->second;
        auto it = g_dx11Textures.find(tex);
        if (it == g_dx11Textures.end() || !it->second.tex) return nullptr;
        D3D11_TEXTURE2D_DESC d = {};
        it->second.tex->GetDesc(&d);
        if (!(d.BindFlags & D3D11_BIND_UNORDERED_ACCESS)) return nullptr;
        ID3D11UnorderedAccessView* uav = nullptr;
        if (FAILED(g_dx11.device->CreateUnorderedAccessView(it->second.tex,
                                                            nullptr, &uav)))
            return nullptr;
        g_polyUAVs[tex] = uav;
        return uav;
    }

    // GPU调光调色/模糊
    ID3D11VertexShader* m_adjustVS = nullptr;
    ID3D11PixelShader* m_adjustPS = nullptr;
    ID3D11PixelShader* m_blurPS = nullptr;
    ID3D11Buffer* m_adjustCB = nullptr;
    ID3D11Buffer* m_blurCB = nullptr;
    ID3D11PixelShader* m_resizePS = nullptr;   // #2531 GPU重采样
    ID3D11Buffer* m_resizeCB = nullptr;
    ID3D11Buffer* m_fullscreenVB = nullptr;

    // GPU反色光标
    ID3D11VertexShader* m_cursorVS = nullptr;
    ID3D11PixelShader* m_cursorPS = nullptr;
    ID3D11Buffer* m_cursorCB = nullptr;
    ID3D11Buffer* m_cursorVB = nullptr;  // 4顶点quad: [-1,-1] ~ [1,1]
    ID3D11InputLayout* m_cursorIL = nullptr;
    ID3D11BlendState* m_cursorInvertBlend = nullptr;  // dst = src*(1-dst) → 反色
    ID3D11InputLayout* m_adjustIL = nullptr;
    ID3D11BlendState* m_adjustBlend = nullptr;

    // Beauty shaders
    ID3D11PixelShader* m_beautySmoothPS = nullptr;
    ID3D11PixelShader* m_beautyAdjustPS = nullptr;
    ID3D11Buffer* m_beautySmoothCB = nullptr;
    ID3D11Buffer* m_beautyAdjustCB = nullptr;

    // (#2737) 编辑器pass族: 4个PS(复用adjust族VS/IL/VB)
    ID3D11PixelShader* m_eraseClipPS = nullptr;
    ID3D11PixelShader* m_compositePS = nullptr;
    ID3D11PixelShader* m_eraseTexPS = nullptr;   // (#14072-7) 边线区域挖除填充alpha
    ID3D11Buffer* m_eraseTexCB = nullptr;
    ID3D11PixelShader* m_eraseCovPS = nullptr;   // (#2852) 矢量反相挖孔(cov R通道)
    ID3D11Buffer* m_eraseCovCB = nullptr;
    ID3D11PixelShader* m_maskUnionPS = nullptr;
    ID3D11PixelShader* m_alphaMaskPS = nullptr;
    ID3D11Buffer* m_eraseClipCB = nullptr;
    ID3D11Buffer* m_compositeCB = nullptr;
    ID3D11Buffer* m_maskUnionCB = nullptr;
    ID3D11PixelShader* m_pasteApplyPS = nullptr;   // (#2743) 粘贴apply(premul重采样+blendOver直写)
    ID3D11Buffer* m_pasteApplyCB = nullptr;
    ID3D11BlendState* m_compositeBlend[16] = {};  // [channelMask] straight-over+写掩码
    ID3D11BlendState* m_maskUnionBlend[2] = {};   // [0]=单通道RT全掩码 [1]=RGBA仅A
    ID3D11PixelShader* m_maskCombinePS = nullptr; // (#2849) 蒙版组合(并集MAX/挖孔)
    ID3D11Buffer* m_maskCombineCB = nullptr;
    ID3D11BlendState* m_maskCarveBlend = nullptr; // (#2849) 挖孔: PSOut(1-v)×dst(DEST_COLOR)

    // (#2741) Wave3: 洪水填充(CS+PS)/文字字形/多边形覆盖 PS族(复用brush VS/IL
    // 与adjust族VS/IL/VB), flood中间buffer按尺寸缓存复用(与shader换装解耦)
    ID3D11ComputeShader* m_floodCS = nullptr;
    ID3D11PixelShader* m_floodApplyPS = nullptr;
    ID3D11PixelShader* m_textPS = nullptr;
    ID3D11PixelShader* m_polyPS = nullptr;
    ID3D11ComputeShader* m_polyCS = nullptr;   // (#3191) poly_coverage_cs(R32F dstRT)
    ID3D11PixelShader* m_filterMiscPS = nullptr;   // (#2741④) 通用滤镜PS
    ID3D11Buffer* m_filterMiscCB = nullptr;
    // (#2749) 调色范围合成: dst=lerp(base,filtered,画布空间蒙版) (全屏quad+本PS)
    ID3D11PixelShader* m_maskBlendPS = nullptr;
    ID3D11Buffer* m_maskBlendCB = nullptr;
    ID3D11Buffer* m_floodCB = nullptr;      // flood CS/PS共用CB布局(5 float4)
    ID3D11Buffer* m_floodApplyCB = nullptr; // flood apply PS CB
    ID3D11Buffer* m_floodVis = nullptr;     // w*h uint(claim/vis状态)
    ID3D11UnorderedAccessView* m_floodVisUAV = nullptr;
    ID3D11ShaderResourceView* m_floodVisSRV = nullptr;
    ID3D11Buffer* m_floodQ[2] = {nullptr, nullptr};   // span队列ping-pong
    ID3D11UnorderedAccessView* m_floodQUAV[2] = {nullptr, nullptr};
    ID3D11Buffer* m_floodState = nullptr;   // uint4[2]: 计数/溢出 + bbox
    ID3D11UnorderedAccessView* m_floodStateUAV = nullptr;
    ID3D11Buffer* m_floodStaging = nullptr; // state回读staging(32B)
    int m_floodBufW = 0, m_floodBufH = 0;   // 缓存键(尺寸变→重建)
    size_t m_floodQCap = 0;
    ID3D11Buffer* m_textCB = nullptr;       // (#2741②) 文字glyph PS CB
    ID3D11Buffer* m_textVB = nullptr;       // 动态VB(brush IL布局, glyph quads)
    size_t m_textVBCap = 0;                 // 字节容量
    ID3D11Buffer* m_polyCB = nullptr;       // (#2741④) 多边形覆盖 PS CB(ctrl)
    ID3D11PixelShader* m_vectorPS = nullptr;  // (#2820) 矢量线框上色pass
    ID3D11PixelShader* m_displacePS = nullptr;  // (#3199) fur像素域位移pass
    ID3D11Buffer* m_displaceCB = nullptr;
    ID3D11Buffer* m_vectorCB = nullptr;       // (#2820) 矢量上色 PS CB
    ID3D11Buffer* m_vectorStopsCB = nullptr; // (#3040①) SVG多stop表 PS CB(b1)
    ID3D11BlendState* m_vectorShadeBlend = nullptr;   // (#2878) straight over
    // (#3204) 边数组StructuredBuffer(t0) — 8槽轮换: 每帧数十次polygonCoverage
    // Pass对同一DYNAMIC buffer连续Map DISCARD会耗尽驱动rename池→Map阻塞等待
    // GPU(CPU-GPU串行化=svg动画70fps根因之一); 手动多物理副本恢复无阻塞上传。
    static constexpr int kPolyEdgeSlots = 8;
    ID3D11Buffer* m_polyEdgeBuf[kPolyEdgeSlots] = {};
    ID3D11ShaderResourceView* m_polyEdgeSRV[kPolyEdgeSlots] = {};
    UINT m_polyEdgeCap[kPolyEdgeSlots] = {};   // 边元素容量(幂等升容)
    int m_polyEdgeSlot = 0;
    // (#2735任务4) warp变长数组(旧/新多边形+新/旧锚点, t1..t4)
    ID3D11Buffer* m_warpArrBuf[4] = {};
    ID3D11ShaderResourceView* m_warpArrSRV[4] = {};
    UINT m_warpArrCap[4] = {};

    // DYNAMIC StructuredBuffer(float4元素)幂等升容 — 变长GPU数组通用通道
    // (多边形边/warp锚点等), 容量倍增防频繁重建, 无人为上限。
    bool ensureDynStructBuf(ID3D11Buffer** buf, ID3D11ShaderResourceView** srv,
                            UINT* cap, UINT needElems) {
        if (needElems <= *cap && *srv && *buf) return true;
        SAFE_RELEASE(*srv);
        SAFE_RELEASE(*buf);
        UINT c = *cap ? *cap * 2 : 4096;
        if (c < needElems) c = needElems;
        D3D11_BUFFER_DESC bd = {};
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        bd.ByteWidth = c * 16;
        bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
        bd.StructureByteStride = 16;
        if (FAILED(g_dx11.device->CreateBuffer(&bd, nullptr, buf)) || !*buf)
            return false;
        D3D11_SHADER_RESOURCE_VIEW_DESC rv = {};
        rv.Format = DXGI_FORMAT_UNKNOWN;
        rv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        rv.Buffer.FirstElement = 0;
        rv.Buffer.NumElements = c;
        if (FAILED(g_dx11.device->CreateShaderResourceView(*buf, &rv, srv)) ||
            !*srv) {
            SAFE_RELEASE(*buf);
            return false;
        }
        *cap = c;
        return true;
    }
    static bool writeDynStructBuf(ID3D11Buffer* buf, const void* data,
                                  size_t bytes) {
        D3D11_MAPPED_SUBRESOURCE mp = {};
        if (FAILED(g_dx11.context->Map(buf, 0, D3D11_MAP_WRITE_DISCARD, 0, &mp)))
            return false;
        memcpy(mp.pData, data, bytes);
        g_dx11.context->Unmap(buf, 0);
        return true;
    }

    // flood中间buffer清理(尺寸重建/热重载/shutdown共用)
    void releaseFloodBuffers() {
        SAFE_RELEASE(m_floodVisUAV); SAFE_RELEASE(m_floodVisSRV);
        SAFE_RELEASE(m_floodVis);
        for (int i = 0; i < 2; i++) { SAFE_RELEASE(m_floodQUAV[i]); SAFE_RELEASE(m_floodQ[i]); }
        SAFE_RELEASE(m_floodStateUAV); SAFE_RELEASE(m_floodState);
        SAFE_RELEASE(m_floodStaging);
        m_floodBufW = m_floodBufH = 0; m_floodQCap = 0;
    }

    void drawFullscreenQuad(ID3D11VertexShader* vs, ID3D11PixelShader* ps,
                            ID3D11InputLayout* il, ID3D11Buffer* vb,
                            ID3D11Buffer* cb, int cbSize,
                            ID3D11ShaderResourceView* srv);
    // (#2737) 编辑器pass quad绘制: 复用adjust族VS/IL/fullscreenVB, 双SRV+自定义blend
    void drawEditorPassQuad(ID3D11PixelShader* ps, ID3D11Buffer* cb,
                            ID3D11ShaderResourceView* srv0,
                            ID3D11ShaderResourceView* srv1,
                            ID3D11BlendState* blend);
    // (#2741①) 三SRV变体: flood apply(src旧值+visBuf+clip)
    void drawEditorPassQuad3(ID3D11PixelShader* ps, ID3D11Buffer* cb,
                             ID3D11ShaderResourceView* srv0,
                             ID3D11ShaderResourceView* srv1,
                             ID3D11ShaderResourceView* srv2,
                             ID3D11BlendState* blend);

public:
    // 热重载重建入口 (dx11ReloadRenderShaders 调用)
    bool compileShaders() {
        if (!dx11CompileShader(kVS(), "main", "vs_5_0", &m_vsBlob)) return false;
        if (FAILED(g_dx11.device->CreateVertexShader(m_vsBlob->GetBufferPointer(), m_vsBlob->GetBufferSize(), nullptr, &m_vs))) return false;
        ID3DBlob* psBlob=nullptr;
        if (!dx11CompileShader(kPS(), "main", "ps_5_0", &psBlob)) return false;
        if (FAILED(g_dx11.device->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &m_ps))) { psBlob->Release(); return false; }
        // (#2948) 登记槽位期望(vs.hlsl: b0/b1/t0, ps.hlsl: b0/t0/s0) — renderMesh
        // 的 dx11slot::audit 据此检测"声明未绑/他趟遗留"并报错。
        dx11slot::registerShader(m_vs, m_vsBlob->GetBufferPointer(), m_vsBlob->GetBufferSize());
        dx11slot::registerShader(m_ps, psBlob->GetBufferPointer(), psBlob->GetBufferSize());
        psBlob->Release();

        D3D11_INPUT_ELEMENT_DESC lay5f[] = {
            {"POSITION",0,DXGI_FORMAT_R32G32B32_FLOAT,0,0,D3D11_INPUT_PER_VERTEX_DATA,0},
            {"TEXCOORD",0,DXGI_FORMAT_R32G32_FLOAT,0,12,D3D11_INPUT_PER_VERTEX_DATA,0},
        };
        if (FAILED(g_dx11.device->CreateInputLayout(lay5f, 2, m_vsBlob->GetBufferPointer(), m_vsBlob->GetBufferSize(), &m_inputLayout))) return false;

        D3D11_BUFFER_DESC cbd = {};
        cbd.Usage = D3D11_USAGE_DYNAMIC; cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        // (#2878) VS CB=mvp(64B)+uUvRect(16B)=80B (与renderMesh VsData/vs.hlsl一致)
        cbd.ByteWidth = 80; g_dx11.device->CreateBuffer(&cbd, nullptr, &m_cbufVS);
        cbd.ByteWidth = 80; g_dx11.device->CreateBuffer(&cbd, nullptr, &m_cbufPS);   // 17 floats(68B)→对齐80
        return true;
    }

public:
    // 热重载 — 全部 render 组 shader 先用新源码编译验证, 全部成功后
    // 原子替换; 任一失败保留旧对象继续渲染 (改错shader不会黑屏)。
    // 资源热重载: 热重载拆分 — bg编译(dx11CompileRenderShadersBg)
    // + 本换装; legacy同步路径 = 两者串联(pollHotReload/GL-backend diag)。
    void reloadShadersForHotReload() {
        Dx11RenderShaderBuild b;
        if (!dx11CompileRenderShadersBg(b)) return;
        adoptRenderShaderBuild(b);
        adoptEditorPassBlobs();   // (#2737) 编辑器pass族同批换装
    }

    // 主线程换装 — blob→设备对象+逐族原子换装 (#2228: 全族后台重建,
    // 不再"释放lazy族留给主线程重编" — 旧机制撞后台编译风暴的 ShBuild
    // 锁每帧等10s = UI卡死根因)。族失败(缺blob/创建失败)保留旧族继续渲染;
    // 主管线失败整体保留旧; 配套VB/CB/blend幂等补建(不随族重建)。
    void adoptRenderShaderBuild(Dx11RenderShaderBuild& b) {
        if (!g_dx11.device || !b.vsBlob || !b.psBlob) {
            LOGW("[DX11] 热重载: 换装产物不完整, 保留旧shader\n");
            b.release();
            return;
        }
        // ---- 1. 主管线 (必成组: VS/PS/IL5 全部创建成功才替换) ----
        ID3D11VertexShader* newVS = nullptr;
        ID3D11PixelShader* newPS = nullptr;
        ID3D11InputLayout* newIL5 = nullptr;
        bool ok = SUCCEEDED(g_dx11.device->CreateVertexShader(
                                b.vsBlob->GetBufferPointer(), b.vsBlob->GetBufferSize(), nullptr, &newVS)) && newVS &&
                  SUCCEEDED(g_dx11.device->CreatePixelShader(
                                b.psBlob->GetBufferPointer(), b.psBlob->GetBufferSize(), nullptr, &newPS)) && newPS;
        D3D11_INPUT_ELEMENT_DESC lay5f[] = {
            {"POSITION",0,DXGI_FORMAT_R32G32B32_FLOAT,0,0,D3D11_INPUT_PER_VERTEX_DATA,0},
            {"TEXCOORD",0,DXGI_FORMAT_R32G32_FLOAT,0,12,D3D11_INPUT_PER_VERTEX_DATA,0},
        };
        if (ok)
            ok = SUCCEEDED(g_dx11.device->CreateInputLayout(
                    lay5f, 2, b.vsBlob->GetBufferPointer(), b.vsBlob->GetBufferSize(), &newIL5)) && newIL5;
        if (!ok) {
            LOGW("[DX11] 热重载: image shader 对象创建失败, 保留旧shader\n");
            if (newVS) newVS->Release();
            if (newPS) newPS->Release();
            if (newIL5) newIL5->Release();
            b.release();
            return;
        }
        dx11slot::unregisterShader(m_vs);   // (#2948) 防指针复用产生错误期望
        dx11slot::unregisterShader(m_ps);
        SAFE_RELEASE(m_vs); SAFE_RELEASE(m_ps);
        SAFE_RELEASE(m_inputLayout);
        SAFE_RELEASE(m_vsBlob);
        m_vs = newVS; m_ps = newPS;
        dx11slot::registerShader(m_vs, b.vsBlob->GetBufferPointer(), b.vsBlob->GetBufferSize());
        dx11slot::registerShader(m_ps, b.psBlob->GetBufferPointer(), b.psBlob->GetBufferSize());
        m_inputLayout = newIL5;
        m_vsBlob = b.vsBlob;               // 所有权转移(mesh deform 复用)
        b.vsBlob = nullptr;
        b.psBlob->Release(); b.psBlob = nullptr;

        // ---- 2. overlay 族 (粒子/视频/FS overlay 每帧消费; 无IL) ----
        if (b.ovVsB && b.ovVsFlipB && b.ovPsB) {
            ID3D11VertexShader* vs = nullptr;
            ID3D11VertexShader* vsF = nullptr;
            ID3D11PixelShader* ps = nullptr;
            if (SUCCEEDED(g_dx11.device->CreateVertexShader(
                    b.ovVsB->GetBufferPointer(), b.ovVsB->GetBufferSize(), nullptr, &vs)) && vs &&
                SUCCEEDED(g_dx11.device->CreateVertexShader(
                    b.ovVsFlipB->GetBufferPointer(), b.ovVsFlipB->GetBufferSize(), nullptr, &vsF)) && vsF &&
                SUCCEEDED(g_dx11.device->CreatePixelShader(
                    b.ovPsB->GetBufferPointer(), b.ovPsB->GetBufferSize(), nullptr, &ps)) && ps) {
                dx11slot::unregisterShader(s_overlayVS);      // (#2948) 清旧登记
                dx11slot::unregisterShader(s_overlayVSFlip);
                dx11slot::unregisterShader(s_overlayPS);
                SAFE_RELEASE(s_overlayVS); SAFE_RELEASE(s_overlayVSFlip);
                SAFE_RELEASE(s_overlayPS);
                s_overlayVS = vs; s_overlayVSFlip = vsF; s_overlayPS = ps;
                dx11slot::registerShader(vs, b.ovVsB->GetBufferPointer(), b.ovVsB->GetBufferSize());
                dx11slot::registerShader(vsF, b.ovVsFlipB->GetBufferPointer(), b.ovVsFlipB->GetBufferSize());
                dx11slot::registerShader(ps, b.ovPsB->GetBufferPointer(), b.ovPsB->GetBufferSize());
            } else {
                if (vs) vs->Release();
                if (vsF) vsF->Release();
                if (ps) ps->Release();
                LOGW("[DX11] 热重载: overlay 族对象创建失败, 保留旧族\n");
            }
        }

        // ---- 3. cursor 族 (反色光标; VS blob 建1元素IL; VB/CB/blend幂等) ----
        if (b.curVsB && b.curPsB) {
            ID3D11VertexShader* vs = nullptr;
            ID3D11PixelShader* ps = nullptr;
            ID3D11InputLayout* il = nullptr;
            if (SUCCEEDED(g_dx11.device->CreateVertexShader(
                    b.curVsB->GetBufferPointer(), b.curVsB->GetBufferSize(), nullptr, &vs)) && vs &&
                SUCCEEDED(g_dx11.device->CreatePixelShader(
                    b.curPsB->GetBufferPointer(), b.curPsB->GetBufferSize(), nullptr, &ps)) && ps) {
                D3D11_INPUT_ELEMENT_DESC lay1f[] = {
                    {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
                };
                if (SUCCEEDED(g_dx11.device->CreateInputLayout(
                        lay1f, 1, b.curVsB->GetBufferPointer(),
                        b.curVsB->GetBufferSize(), &il)) &&
                    il) {
                    SAFE_RELEASE(m_cursorVS); SAFE_RELEASE(m_cursorPS);
                    SAFE_RELEASE(m_cursorIL);
                    m_cursorVS = vs; m_cursorPS = ps; m_cursorIL = il;
                    if (!m_cursorVB) {   // 4顶点triangle strip quad
                        float verts[] = {-1.f,-1.f, 1.f,-1.f, -1.f,1.f, 1.f,1.f};
                        D3D11_BUFFER_DESC vbd = {};
                        vbd.Usage = D3D11_USAGE_IMMUTABLE;
                        vbd.ByteWidth = sizeof(verts);
                        vbd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
                        D3D11_SUBRESOURCE_DATA vsd = {};
                        vsd.pSysMem = verts;
                        g_dx11.device->CreateBuffer(&vbd, &vsd, &m_cursorVB);
                    }
                    if (!m_cursorCB) {
                        D3D11_BUFFER_DESC cbd = {};
                        cbd.Usage = D3D11_USAGE_DYNAMIC;
                        cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
                        cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
                        cbd.ByteWidth = 32;
                        g_dx11.device->CreateBuffer(&cbd, nullptr, &m_cursorCB);
                    }
                    if (!m_cursorInvertBlend) {   // result = 1-dst (反色)
                        D3D11_BLEND_DESC bd = {};
                        bd.RenderTarget[0].BlendEnable = TRUE;
                        bd.RenderTarget[0].SrcBlend = D3D11_BLEND_INV_DEST_COLOR;
                        bd.RenderTarget[0].DestBlend = D3D11_BLEND_ZERO;
                        bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
                        bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
                        bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
                        bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
                        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
                        g_dx11.device->CreateBlendState(&bd, &m_cursorInvertBlend);
                    }
                } else {
                    if (vs) vs->Release();
                    if (ps) ps->Release();
                    LOGW("[DX11] 热重载: cursor IL 创建失败, 保留旧族\n");
                }
            } else {
                if (vs) vs->Release();
                if (ps) ps->Release();
                LOGW("[DX11] 热重载: cursor 族对象创建失败, 保留旧族\n");
            }
        }

        // ---- 4. brush 族 (画笔; VS blob 建3元素IL) ----
        if (b.brVsB && b.brPsB) {
            ID3D11VertexShader* vs = nullptr;
            ID3D11PixelShader* ps = nullptr;
            ID3D11InputLayout* il = nullptr;
            if (SUCCEEDED(g_dx11.device->CreateVertexShader(
                    b.brVsB->GetBufferPointer(), b.brVsB->GetBufferSize(), nullptr, &vs)) && vs &&
                SUCCEEDED(g_dx11.device->CreatePixelShader(
                    b.brPsB->GetBufferPointer(), b.brPsB->GetBufferSize(), nullptr, &ps)) && ps) {
                D3D11_INPUT_ELEMENT_DESC layBr[] = {
                    {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
                    {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0},
                    {"TEXCOORD", 1, DXGI_FORMAT_R32_FLOAT, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0},
                };
                if (SUCCEEDED(g_dx11.device->CreateInputLayout(
                        layBr, 3, b.brVsB->GetBufferPointer(),
                        b.brVsB->GetBufferSize(), &il)) &&
                    il) {
                    SAFE_RELEASE(m_brushVS); SAFE_RELEASE(m_brushPS);
                    SAFE_RELEASE(m_brushIL);
                    m_brushVS = vs; m_brushPS = ps; m_brushIL = il;
                } else {
                    if (vs) vs->Release();
                    if (ps) ps->Release();
                    LOGW("[DX11] 热重载: brush IL 创建失败, 保留旧族\n");
                }
            } else {
                if (vs) vs->Release();
                if (ps) ps->Release();
                LOGW("[DX11] 热重载: brush 族对象创建失败, 保留旧族\n");
            }
        }

        // ---- 4.5 warp 族 (#2735任务4: 线框像素变形PS; VS/IL复用brush族blob) ----
        if (b.brVsB && b.warpPsB) {
            ID3D11PixelShader* ps = nullptr;
            if (SUCCEEDED(g_dx11.device->CreatePixelShader(
                    b.warpPsB->GetBufferPointer(), b.warpPsB->GetBufferSize(), nullptr, &ps)) && ps) {
                SAFE_RELEASE(m_warpPS);
                m_warpPS = ps;
            } else {
                if (ps) ps->Release();
                LOGW("[DX11] 热重载: warp 族对象创建失败, 保留旧族\n");
            }
        }
        // ---- 4.6 premul 族 (#2735任务4: 快照预乘化PS; VS/IL复用brush族blob) ----
        if (b.brVsB && b.premulPsB) {
            ID3D11PixelShader* ps = nullptr;
            if (SUCCEEDED(g_dx11.device->CreatePixelShader(
                    b.premulPsB->GetBufferPointer(), b.premulPsB->GetBufferSize(), nullptr, &ps)) && ps) {
                SAFE_RELEASE(m_premulPS);
                m_premulPS = ps;
            } else {
                if (ps) ps->Release();
                LOGW("[DX11] 热重载: premul 族对象创建失败, 保留旧族\n");
            }
        }

        // ---- 5. adjust 族 (调光调色; VS/PS/IL) + blur PS 独立换装 ----
        if (b.adjVsB && b.adjPsB) {
            ID3D11VertexShader* vs = nullptr;
            ID3D11PixelShader* ps = nullptr;
            ID3D11InputLayout* il = nullptr;
            if (SUCCEEDED(g_dx11.device->CreateVertexShader(
                    b.adjVsB->GetBufferPointer(), b.adjVsB->GetBufferSize(), nullptr, &vs)) && vs &&
                SUCCEEDED(g_dx11.device->CreatePixelShader(
                    b.adjPsB->GetBufferPointer(), b.adjPsB->GetBufferSize(), nullptr, &ps)) && ps) {
                D3D11_INPUT_ELEMENT_DESC layAd[] = {
                    {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
                    {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0},
                };
                if (SUCCEEDED(g_dx11.device->CreateInputLayout(
                        layAd, 2, b.adjVsB->GetBufferPointer(),
                        b.adjVsB->GetBufferSize(), &il)) &&
                    il) {
                    SAFE_RELEASE(m_adjustVS); SAFE_RELEASE(m_adjustPS);
                    SAFE_RELEASE(m_adjustIL);
                    m_adjustVS = vs; m_adjustPS = ps; m_adjustIL = il;
                    if (!m_fullscreenVB) {   // 全屏quad: pos(xy)+uv
                        float verts[] = {
                            -1.f, -1.f, 0.f, 1.f,
                             1.f, -1.f, 1.f, 1.f,
                            -1.f,  1.f, 0.f, 0.f,
                             1.f,  1.f, 1.f, 0.f,
                        };
                        D3D11_BUFFER_DESC vbd = {};
                        vbd.Usage = D3D11_USAGE_IMMUTABLE;
                        vbd.ByteWidth = sizeof(verts);
                        vbd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
                        D3D11_SUBRESOURCE_DATA vsd = {};
                        vsd.pSysMem = verts;
                        g_dx11.device->CreateBuffer(&vbd, &vsd, &m_fullscreenVB);
                    }
                    if (!m_adjustBlend) {   // 不透明替换
                        D3D11_BLEND_DESC bd = {};
                        bd.RenderTarget[0].BlendEnable = FALSE;
                        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
                        g_dx11.device->CreateBlendState(&bd, &m_adjustBlend);
                    }
                } else {
                    if (vs) vs->Release();
                    if (ps) ps->Release();
                    LOGW("[DX11] 热重载: adjust IL 创建失败, 保留旧族\n");
                }
            } else {
                if (vs) vs->Release();
                if (ps) ps->Release();
                LOGW("[DX11] 热重载: adjust 族对象创建失败, 保留旧族\n");
            }
        }
        if (b.blurB) {
            ID3D11PixelShader* ps = nullptr;
            if (SUCCEEDED(g_dx11.device->CreatePixelShader(
                    b.blurB->GetBufferPointer(), b.blurB->GetBufferSize(), nullptr, &ps)) && ps) {
                SAFE_RELEASE(m_blurPS);
                m_blurPS = ps;
            } else {
                LOGW("[DX11] 热重载: blur PS 创建失败, 保留旧\n");
            }
        }
        if (b.resizeB) {
            ID3D11PixelShader* ps = nullptr;
            if (SUCCEEDED(g_dx11.device->CreatePixelShader(
                    b.resizeB->GetBufferPointer(), b.resizeB->GetBufferSize(), nullptr, &ps)) && ps) {
                SAFE_RELEASE(m_resizePS);
                m_resizePS = ps;
            } else {
                LOGW("[DX11] 热重载: resize PS 创建失败, 保留旧\n");
            }
        }

        // ---- 6. beauty 族 (smooth/adjust 两个 PS 独立换装) ----
        if (b.beSmoothB) {
            ID3D11PixelShader* ps = nullptr;
            if (SUCCEEDED(g_dx11.device->CreatePixelShader(
                    b.beSmoothB->GetBufferPointer(), b.beSmoothB->GetBufferSize(), nullptr, &ps)) && ps) {
                SAFE_RELEASE(m_beautySmoothPS);
                m_beautySmoothPS = ps;
            } else {
                LOGW("[DX11] 热重载: beauty smooth PS 创建失败, 保留旧\n");
            }
        }
        if (b.beAdjustB) {
            ID3D11PixelShader* ps = nullptr;
            if (SUCCEEDED(g_dx11.device->CreatePixelShader(
                    b.beAdjustB->GetBufferPointer(), b.beAdjustB->GetBufferSize(), nullptr, &ps)) && ps) {
                SAFE_RELEASE(m_beautyAdjustPS);
                m_beautyAdjustPS = ps;
            } else {
                LOGW("[DX11] 热重载: beauty adjust PS 创建失败, 保留旧\n");
            }
        }

        b.release();   // 剩余 blob(含失败族)清理
        LOGI("[DX11] 热重载: render shader 重建成功(全族)\n");
    }

    // (#2737) 编辑器pass族换装 — 主线程: 文件内s_editorPassBlobs→PS对象
    // 逐个独立换装(缺blob=编译失败族保留旧; 创建失败保留旧)。
    void adoptEditorPassBlobs() {
        if (!g_dx11.device) { s_editorPassBlobs.release(); return; }
        auto adoptOne = [&](ID3DBlob* blob, ID3D11PixelShader** slot, const char* name) {
            if (!blob) return;
            ID3D11PixelShader* ps = nullptr;
            if (SUCCEEDED(g_dx11.device->CreatePixelShader(
                    blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &ps)) && ps) {
                SAFE_RELEASE(*slot);
                *slot = ps;
            } else {
                LOGW("[DX11] 热重载: %s PS创建失败, 保留旧\n", name);
            }
        };
        adoptOne(s_editorPassBlobs.eraseClipB, &m_eraseClipPS, "eraseClip");
        adoptOne(s_editorPassBlobs.compositeB, &m_compositePS, "composite");
        adoptOne(s_editorPassBlobs.eraseTexB, &m_eraseTexPS, "erase_tex");   // (#14072-7)
        adoptOne(s_editorPassBlobs.eraseCovB, &m_eraseCovPS, "erase_cov");   // (#2852)
        adoptOne(s_editorPassBlobs.maskUnionB, &m_maskUnionPS, "maskUnion");
        adoptOne(s_editorPassBlobs.maskCombineB, &m_maskCombinePS, "maskCombine");   // (#2849)
        adoptOne(s_editorPassBlobs.alphaMaskB, &m_alphaMaskPS, "alphaToMask");
        adoptOne(s_editorPassBlobs.pasteApplyB, &m_pasteApplyPS, "pasteApply");   // (#2743)
        // (#2741) Wave3: CS用CreateComputeShader, PS同adoptOne
        if (s_editorPassBlobs.floodCsB) {
            ID3D11ComputeShader* cs = nullptr;
            if (SUCCEEDED(g_dx11.device->CreateComputeShader(
                    s_editorPassBlobs.floodCsB->GetBufferPointer(),
                    s_editorPassBlobs.floodCsB->GetBufferSize(), nullptr, &cs)) && cs) {
                SAFE_RELEASE(m_floodCS);
                m_floodCS = cs;
            } else {
                if (cs) cs->Release();
                LOGW("[DX11] 热重载: flood CS创建失败, 保留旧\n");
            }
        }
        adoptOne(s_editorPassBlobs.floodPsB, &m_floodApplyPS, "floodApply");
        adoptOne(s_editorPassBlobs.textPsB, &m_textPS, "textGlyph");
        adoptOne(s_editorPassBlobs.polyPsB, &m_polyPS, "polyCoverage");
        // (#3191) poly_coverage_cs: CS覆盖光栅化(R32F dstRT专用, 失败回退旧PS)
        if (s_editorPassBlobs.polyCsB) {
            ID3D11ComputeShader* cs = nullptr;
            if (SUCCEEDED(g_dx11.device->CreateComputeShader(
                    s_editorPassBlobs.polyCsB->GetBufferPointer(),
                    s_editorPassBlobs.polyCsB->GetBufferSize(), nullptr, &cs)) && cs) {
                SAFE_RELEASE(m_polyCS);
                m_polyCS = cs;
            } else {
                if (cs) cs->Release();
                LOGW("[DX11] 热重载: polyCoverage CS创建失败, 保留旧\n");
            }
        }
        adoptOne(s_editorPassBlobs.vectorShadeB, &m_vectorPS, "vectorShade");  // (#2820)
        adoptOne(s_editorPassBlobs.displaceB, &m_displacePS, "svgDisplace");   // (#3199)
        adoptOne(s_editorPassBlobs.filterMiscB, &m_filterMiscPS, "filterMisc");
        adoptOne(s_editorPassBlobs.maskBlendB, &m_maskBlendPS, "adjustMaskBlend");   // (#2749)
        s_editorPassBlobs.release();
    }

private:

    MeshHandle buildMesh(int div) {
        int vc = div*div, ic = (div-1)*(div-1)*6;
        std::vector<float> verts(vc*5);
        for (int j=0;j<div;++j) for(int i=0;i<div;++i){int o=(j*div+i)*5;verts[o]=(float)i/(div-1)*2-1;verts[o+1]=(float)j/(div-1)*2-1;verts[o+2]=0;verts[o+3]=(float)i/(div-1);verts[o+4]=(float)j/(div-1);}
        std::vector<unsigned int> idx(ic); int n=0;
        for(int j=0;j<div-1;++j) for(int i=0;i<div-1;++i){unsigned int tl=j*div+i,tr=tl+1,bl=(j+1)*div+i,br=bl+1;idx[n++]=tl;idx[n++]=bl;idx[n++]=tr;idx[n++]=tr;idx[n++]=bl;idx[n++]=br;}
        D3D11_BUFFER_DESC vbd={}; vbd.Usage=D3D11_USAGE_DYNAMIC; vbd.ByteWidth=(UINT)(verts.size()*sizeof(float)); vbd.BindFlags=D3D11_BIND_VERTEX_BUFFER; vbd.CPUAccessFlags=D3D11_CPU_ACCESS_WRITE;
        D3D11_SUBRESOURCE_DATA vsd={}; vsd.pSysMem=verts.data();
        ID3D11Buffer* vb=nullptr; g_dx11.device->CreateBuffer(&vbd,&vsd,&vb);
        D3D11_BUFFER_DESC ibd={}; ibd.ByteWidth=(UINT)(idx.size()*sizeof(unsigned int)); ibd.BindFlags=D3D11_BIND_INDEX_BUFFER;
        D3D11_SUBRESOURCE_DATA isd={}; isd.pSysMem=idx.data();
        ID3D11Buffer* ib=nullptr; g_dx11.device->CreateBuffer(&ibd,&isd,&ib);
        MeshHandle h=m_nextMeshId++; m_meshes[h]={vb,ib,ic,vc,5*(UINT)sizeof(float)}; m_meshDiv[h]=div; return h;
    }
};
// (事务#2544) 上传微基准判定类外定义 — atomic 初始化器非 constexpr,
// 类内初始化非法(C2864); -1=未定 0=否 1=是(atomic: load acquire/store release)
std::atomic<int> DX11Backend::s_uploadWorkerOk{-1};


void DX11Backend::drawFullscreenQuad(ID3D11VertexShader* vs, ID3D11PixelShader* ps,
                                      ID3D11InputLayout* il, ID3D11Buffer* vb,
                                      ID3D11Buffer* cb, int cbSize,
                                      ID3D11ShaderResourceView* srv) {
    auto* ctx = g_dx11.context;

    // 解绑PS SRV避免resource hazard
    ID3D11ShaderResourceView* nullSRV[1] = { nullptr };

    // 设置shader
    ctx->VSSetShader(vs, nullptr, 0);
    ctx->PSSetShader(ps, nullptr, 0);
    ctx->VSSetConstantBuffers(0, 1, &cb);
    ctx->PSSetConstantBuffers(0, 1, &cb);

    // 设置顶点缓冲
    UINT stride = 4 * sizeof(float);
    UINT off = 0;
    ctx->IASetInputLayout(il);
    ctx->IASetVertexBuffers(0, 1, &vb, &stride, &off);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);

    // 绑定src texture
    ctx->PSSetShaderResources(0, 1, &srv);
    ctx->PSSetSamplers(0, 1, &m_samplerState);

    // 关闭depth, 关闭culling
    if (m_rasterizerState) applyRasterState(ctx);
    // 不透明blend
    float blendFactor[4] = {0,0,0,0};
    ctx->OMSetBlendState(m_adjustBlend, blendFactor, 0xFFFFFFFF);

    // 绘制4顶点triangle strip
    ctx->Draw(4, 0);

    // 解绑SRV
    ctx->PSSetShaderResources(0, 1, nullSRV);
}

// (#2737) 编辑器pass quad绘制: 复用adjust族VS/IL/fullscreenVB(全屏quad,
// uv按RT尺寸内插), 双SRV槽+自定义blend(编辑器pass无公共blend可复用)。
void DX11Backend::drawEditorPassQuad(ID3D11PixelShader* ps, ID3D11Buffer* cb,
                                     ID3D11ShaderResourceView* srv0,
                                     ID3D11ShaderResourceView* srv1,
                                     ID3D11BlendState* blend) {
    auto* ctx = g_dx11.context;
    // 解绑PS SRV避免resource hazard (slot0/1)
    ID3D11ShaderResourceView* nullSRV[2] = { nullptr, nullptr };
    ctx->PSSetShaderResources(0, 2, nullSRV);
    ctx->VSSetShader(m_adjustVS, nullptr, 0);
    ctx->PSSetShader(ps, nullptr, 0);
    ctx->VSSetConstantBuffers(0, 1, &cb);   // cb可空=解绑(shader不读)
    ctx->PSSetConstantBuffers(0, 1, &cb);
    UINT stride = 4 * sizeof(float);
    UINT off = 0;
    ctx->IASetInputLayout(m_adjustIL);
    ctx->IASetVertexBuffers(0, 1, &m_fullscreenVB, &stride, &off);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    ID3D11ShaderResourceView* srvs[2] = { srv0, srv1 };
    ctx->PSSetShaderResources(0, 2, srvs);
    ctx->PSSetSamplers(0, 1, &m_samplerState);
    if (m_rasterizerState) applyRasterState(ctx);
    ctx->OMSetBlendState(blend, nullptr, 0xFFFFFFFF);
    ctx->Draw(4, 0);
    ctx->PSSetShaderResources(0, 2, nullSRV);
}

// (#2741①) 三SRV槽变体: flood apply(src旧值+visBuf+clip)
void DX11Backend::drawEditorPassQuad3(ID3D11PixelShader* ps, ID3D11Buffer* cb,
                                      ID3D11ShaderResourceView* srv0,
                                      ID3D11ShaderResourceView* srv1,
                                      ID3D11ShaderResourceView* srv2,
                                      ID3D11BlendState* blend) {
    auto* ctx = g_dx11.context;
    ID3D11ShaderResourceView* nullSRV[3] = { nullptr, nullptr, nullptr };
    ctx->PSSetShaderResources(0, 3, nullSRV);
    ctx->VSSetShader(m_adjustVS, nullptr, 0);
    ctx->PSSetShader(ps, nullptr, 0);
    ctx->VSSetConstantBuffers(0, 1, &cb);
    ctx->PSSetConstantBuffers(0, 1, &cb);
    UINT stride = 4 * sizeof(float);
    UINT off = 0;
    ctx->IASetInputLayout(m_adjustIL);
    ctx->IASetVertexBuffers(0, 1, &m_fullscreenVB, &stride, &off);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    ID3D11ShaderResourceView* srvs[3] = { srv0, srv1, srv2 };
    ctx->PSSetShaderResources(0, 3, srvs);
    ctx->PSSetSamplers(0, 1, &m_samplerState);
    if (m_rasterizerState) applyRasterState(ctx);
    ctx->OMSetBlendState(blend, nullptr, 0xFFFFFFFF);
    ctx->Draw(4, 0);
    ctx->PSSetShaderResources(0, 3, nullSRV);
}

Backend* createBackend() { return new DX11Backend(); }
void destroyBackend(Backend* b) { delete b; }

// render 组热重载入口 — 先验证编译再原子替换 (失败保留旧shader)
void dx11ReloadRenderShaders() {
    DX11Backend* b = dynamic_cast<DX11Backend*>(g_backend);
    if (!b) return;
    b->reloadShadersForHotReload();
}

// ---- 资源热重载: render组 后台编译/主线程换装 (#2228 全族化+纯blob) ----
void Dx11RenderShaderBuild::release() {
    if (vsBlob) vsBlob->Release();
    if (psBlob) psBlob->Release();
    if (ovVsB) ovVsB->Release();
    if (ovVsFlipB) ovVsFlipB->Release();
    if (ovPsB) ovPsB->Release();
    if (curVsB) curVsB->Release();
    if (curPsB) curPsB->Release();
    if (brVsB) brVsB->Release();
    if (brPsB) brPsB->Release();
    if (adjVsB) adjVsB->Release();
    if (adjPsB) adjPsB->Release();
    if (blurB) blurB->Release();
    if (resizeB) resizeB->Release();
    if (beSmoothB) beSmoothB->Release();
    if (beAdjustB) beAdjustB->Release();
    if (warpPsB) warpPsB->Release();
    if (premulPsB) premulPsB->Release();
    *this = Dx11RenderShaderBuild{};
}

// 任意线程: 纯 D3DCompile 产全族 blob (#2228起 bg 零设备调用, blob 模式
// 同 ocean #2180); 主管线(vs/ps)失败返回 false 保留旧; lazy族(overlay/
// cursor/brush/adjust/blur/beauty)独立成败 — 族失败仅缺 blob, adopt 保留
// 旧族继续渲染(源码经 getSourceCopy 锁内拷贝, 并发热重载无指针悬挂)。
// (#2349) 全族14条并行编译(原逐条串行=热重载耗时主体之一)。
bool dx11CompileRenderShadersBg(Dx11RenderShaderBuild& b) {
    if (!g_dx11.device) return false;
    s_editorPassBlobs.release();   // (#2737) 上一批残留清理(闸内单飞安全)
    // 阶段1: 串行收集源码快照 + 目标槽位/名映射(源缺失族不入表=保留旧)
    struct Fam { const char* rel; const char* target; ID3DBlob** out; };
    const Fam fams[] = {
        {"hlsl/render/overlay_vs.hlsl",        "vs_5_0", &b.ovVsB},
        {"hlsl/render/overlay_vs_flip.hlsl",   "vs_5_0", &b.ovVsFlipB},
        {"hlsl/render/overlay_ps.hlsl",        "ps_5_0", &b.ovPsB},
        {"hlsl/render/cursor_vs.hlsl",         "vs_5_0", &b.curVsB},
        {"hlsl/render/cursor_ps.hlsl",         "ps_5_0", &b.curPsB},
        {"hlsl/render/brush_vs.hlsl",          "vs_5_0", &b.brVsB},
        {"hlsl/render/brush_ps.hlsl",          "ps_5_0", &b.brPsB},
        {"hlsl/render/adjust_vs.hlsl",         "vs_5_0", &b.adjVsB},
        {"hlsl/render/adjust_ps.hlsl",         "ps_5_0", &b.adjPsB},
        {"hlsl/render/blur_ps.hlsl",           "ps_5_0", &b.blurB},
        {"hlsl/render/resize_ps.hlsl",         "ps_5_0", &b.resizeB},
        {"hlsl/render/beauty_smooth_ps.hlsl",  "ps_5_0", &b.beSmoothB},
        {"hlsl/render/beauty_adjust_ps.hlsl",  "ps_5_0", &b.beAdjustB},
        {"hlsl/render/warp_ps.hlsl",           "ps_5_0", &b.warpPsB},
        {"hlsl/render/premul_ps.hlsl",         "ps_5_0", &b.premulPsB},
        // (#2737) 编辑器pass族(blob在文件内s_editorPassBlobs, 同闸单飞)
        {"hlsl/render/erase_clip_ps.hlsl",     "ps_5_0", &s_editorPassBlobs.eraseClipB},
        {"hlsl/render/composite_tex_ps.hlsl",  "ps_5_0", &s_editorPassBlobs.compositeB},
        {"hlsl/render/erase_tex_ps.hlsl",      "ps_5_0", &s_editorPassBlobs.eraseTexB},   // (#14072-7)
        {"hlsl/render/erase_cov_ps.hlsl",      "ps_5_0", &s_editorPassBlobs.eraseCovB},   // (#2852)
        {"hlsl/render/mask_union_ps.hlsl",     "ps_5_0", &s_editorPassBlobs.maskUnionB},
        {"hlsl/render/mask_combine_ps.hlsl",   "ps_5_0", &s_editorPassBlobs.maskCombineB},  // (#2849)
        {"hlsl/render/alpha_to_mask_ps.hlsl",  "ps_5_0", &s_editorPassBlobs.alphaMaskB},
        {"hlsl/render/paste_apply_ps.hlsl",    "ps_5_0", &s_editorPassBlobs.pasteApplyB},   // (#2743)
        // (#2741) Wave3: 洪水填充(CS传播+PS应用)/文字字形/多边形覆盖光栅化
        {"hlsl/render/flood_fill_cs.hlsl",     "cs_5_0", &s_editorPassBlobs.floodCsB},
        {"hlsl/render/flood_fill_ps.hlsl",     "ps_5_0", &s_editorPassBlobs.floodPsB},
        {"hlsl/render/text_glyph_ps.hlsl",     "ps_5_0", &s_editorPassBlobs.textPsB},
        {"hlsl/render/poly_coverage_ps.hlsl",  "ps_5_0", &s_editorPassBlobs.polyPsB},
        {"hlsl/render/poly_coverage_cs.hlsl",  "cs_5_0", &s_editorPassBlobs.polyCsB},
        {"hlsl/render/filter_misc_ps.hlsl",    "ps_5_0", &s_editorPassBlobs.filterMiscB},
        {"hlsl/render/adjust_mask_blend_ps.hlsl", "ps_5_0", &s_editorPassBlobs.maskBlendB},  // (#2749)
        {"hlsl/render/vector_shade_ps.hlsl", "ps_5_0", &s_editorPassBlobs.vectorShadeB},     // (#2820)
        {"hlsl/render/svg_displace_ps.hlsl", "ps_5_0", &s_editorPassBlobs.displaceB},        // (#3199)
    };
    std::vector<Dx11ShTask> tasks;
    std::vector<ID3DBlob**> dst;
    std::vector<const char*> names;
    tasks.reserve(2 + 20);
    dst.reserve(2 + 20);
    names.reserve(2 + 20);
    std::string vsSrc, psSrc;
    if (!shaderMgr::getSourceCopy("hlsl/render/vs.hlsl", "render", vsSrc) ||
        !shaderMgr::getSourceCopy("hlsl/render/ps.hlsl", "render", psSrc)) {
        LOGW("[DX11] 热重载bg: image shader 源文件缺失\n");
        return false;
    }
    Dx11ShTask t;
    t.entry = "main"; t.target = "vs_5_0"; t.flags = 0;
    t.src = std::move(vsSrc);
    dst.push_back(&b.vsBlob); names.push_back("main-vs"); tasks.push_back(std::move(t));
    t.src = std::move(psSrc);
    t.target = "ps_5_0";
    dst.push_back(&b.psBlob); names.push_back("main-ps"); tasks.push_back(std::move(t));
    for (const auto& f : fams) {
        Dx11ShTask ft;
        if (!shaderMgr::getSourceCopy(f.rel, "render", ft.src)) {
            LOGW("[DX11] 热重载bg: %s 源缺失(保留旧族)\n", f.rel);
            continue;
        }
        ft.entry = "main"; ft.target = f.target; ft.flags = 0;
        dst.push_back(f.out); names.push_back(f.rel);
        tasks.push_back(std::move(ft));
    }
    // 阶段2: 并行编译(#2349)
    std::vector<ID3DBlob*> blobs;
    dx11CompileShadersParallel(tasks, blobs);
    // 主管线(槽0/1)失败 → 全弃保留旧; lazy族失败留空该族(保留旧族)
    if (!blobs[0] || !blobs[1]) {
        LOGW("[DX11] 热重载bg: image shader 编译失败, 保留旧shader\n");
        for (auto* p : blobs) if (p) p->Release();
        return false;
    }
    b.release();
    b.vsBlob = blobs[0];
    b.psBlob = blobs[1];
    for (size_t i = 2; i < tasks.size(); i++) {
        if (blobs[i])
            *dst[i] = blobs[i];
        else
            LOGW("[DX11] 热重载bg: %s 编译失败(保留旧族)\n", names[i]);
    }
    return true;
}

// 主线程: blob→设备对象+换装 (bg编译产物所有权吸收; 失败/不完整产物自清,
// 旧对象未动=保留旧shader)。
void dx11AdoptRenderShaders(Dx11RenderShaderBuild& b) {
    DX11Backend* be = dynamic_cast<DX11Backend*>(g_backend);
    if (be) {
        be->adoptRenderShaderBuild(b);
        be->adoptEditorPassBlobs();   // (#2737) 编辑器pass族同批换装
    } else {
        b.release();
        s_editorPassBlobs.release();
    }
}

// #2228 组级原子闸(防 watcher 连续派发重叠编译) + 首编/缺失后台派发
// (启动预热/帧路径 lazy ensure 发现对象缺失时调用 — 主线程零编译)。
static fcc::shaderbg::Gate s_renderBgGate;   // #3112 五件套样板闸
bool dx11RenderTryBeginBgCompile() { return s_renderBgGate.tryBegin(); }
void dx11RenderEndBgCompile() { s_renderBgGate.end(); }
void dx11KickRenderShadersBg() {
    if (!g_dx11.device) return;
    fcc::shaderbg::kickOnDemand<Dx11RenderShaderBuild>(
        s_renderBgGate, dx11CompileRenderShadersBg, dx11AdoptRenderShaders);
}

int precompileBuiltinShaders() {
    // (#2424) getSourceCopy 锁内拷贝 — getSource 裸指针跨调用可被并发
    // 热重载悬挂(gen 期 lua worker 同活)。
    struct Item { const char* rel; const char* target; };
    static const Item items[] = {
        {"hlsl/render/vs.hlsl", "vs_5_0"},
        {"hlsl/render/ps.hlsl", "ps_5_0"},
    };
    int ok = 0;
    for (const auto& it : items) {
        std::string src;
        if (!shaderMgr::getSourceCopy(it.rel, "render", src)) continue;
        ID3DBlob* blob = nullptr;
        if (dx11CompileShader(src.c_str(), "main", it.target, &blob) && blob) {
            ++ok;
            blob->Release();
        }
    }
    return ok;
}

} // namespace render

extern "C" void* dx11GetTextureSRV(uint32_t handle) {
    auto it = render::g_dx11Textures.find(handle);
    return it != render::g_dx11Textures.end() ? (void*)it->second.srv : nullptr;
}

// F#2173: 外部SRV直挂 — 粒子系统RT(D/E自持ID3D11Texture2D+SRV)经此登记进
// texId池, 主循环合成(dx11DrawTexturedRect*/FsOverlayPresent)按texId统一消费,
// 零CopyResource零CPU通道(附录A#0: DX原生纹理直通, 无GL-interop/PBO的flipY)。
// SRV/纹理生命周期归owner(粒子系统); 摘除用dx11DestroyTexture(external路径)。
extern "C" uint32_t dx11AdoptExternalSrv(void* srv, int w, int h) {
    if (!srv || w <= 0 || h <= 0) return 0;
    render::DX11Tex e;
    e.srv = (ID3D11ShaderResourceView*)srv;
    e.w = w;
    e.h = h;
    e.external = true;   // tex=nullptr; SRV归owner
    uint32_t id = render::g_nextTexId++;
    render::g_dx11Textures[id] = e;
    return id;
}

extern "C" uint32_t dx11CreateTexture(const uint8_t* rgba, int w, int h) {
    return render::g_backend ? (uint32_t)render::g_backend->createTexture(rgba, w, h) : 0;
}
extern "C" void dx11DestroyTexture(uint32_t h) {
    if (render::g_backend) render::g_backend->destroyTexture((render::TexHandle)h);
}
extern "C" void dx11UpdateTexture(uint32_t handle, const uint8_t* rgba, int w, int h) {
    if (render::g_backend) render::g_backend->updateTextureData((render::TexHandle)handle, rgba, w, h);
}

extern "C" uint32_t dx11CreateSharedColorTexture(int w, int h, void** outTex2D) {
    if (outTex2D) *outTex2D = nullptr;
    if (!g_dx11.device || w <= 0 || h <= 0) return 0;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = (UINT)w;
    td.Height = (UINT)h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    td.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
    render::DX11Tex e;
    if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr, &e.tex)))
        return 0;
    D3D11_SHADER_RESOURCE_VIEW_DESC svd = {};
    svd.Format = td.Format;
    svd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    svd.Texture2D.MipLevels = 1;
    if (FAILED(g_dx11.device->CreateShaderResourceView(e.tex, &svd, &e.srv))) {
        e.tex->Release();
        return 0;
    }
    e.w = w;
    e.h = h;
    uint32_t id = render::g_nextTexId++;
    render::g_dx11Textures[id] = e;
    if (outTex2D)
        *outTex2D = e.tex;
    return id;
}

// 粒子/视频展示用非共享 DEFAULT 纹理（CopyResource 目标，禁止直接采 interop 共享纹理）
extern "C" uint32_t dx11CreateColorTexture(int w, int h) {
    if (!g_dx11.device || w <= 0 || h <= 0) return 0;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = (UINT)w;
    td.Height = (UINT)h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    render::DX11Tex e;
    if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr, &e.tex)))
        return 0;
    D3D11_SHADER_RESOURCE_VIEW_DESC svd = {};
    svd.Format = td.Format;
    svd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    svd.Texture2D.MipLevels = 1;
    if (FAILED(g_dx11.device->CreateShaderResourceView(e.tex, &svd, &e.srv))) {
        e.tex->Release();
        return 0;
    }
    e.w = w;
    e.h = h;
    uint32_t id = render::g_nextTexId++;
    render::g_dx11Textures[id] = e;
    return id;
}

// (#2678) 手势冻结帧快照纹理 — B8G8R8A8(backbuffer同格式, CopyResource免转换)
// DEFAULT+SRV注册进 g_dx11Textures(renderMesh 可采样); outTex2D 返回裸指针
// 供 CopyResource 目标使用(所有权仍归句柄, 调用方不Release)。
extern "C" uint32_t dx11CreateSnapshotTexture(int w, int h, void** outTex2D) {
    if (outTex2D) *outTex2D = nullptr;
    if (!g_dx11.device || w <= 0 || h <= 0) return 0;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = (UINT)w;
    td.Height = (UINT)h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    render::DX11Tex e;
    if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr, &e.tex)))
        return 0;
    D3D11_SHADER_RESOURCE_VIEW_DESC svd = {};
    svd.Format = td.Format;
    svd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    svd.Texture2D.MipLevels = 1;
    if (FAILED(g_dx11.device->CreateShaderResourceView(e.tex, &svd, &e.srv))) {
        e.tex->Release();
        return 0;
    }
    e.w = w;
    e.h = h;
    uint32_t id = render::g_nextTexId++;
    render::g_dx11Textures[id] = e;
    if (outTex2D)
        *outTex2D = e.tex;
    return id;
}

static HANDLE fccNvDxMutex() {
    static HANDLE h = CreateMutexW(nullptr, FALSE, L"Local\\fccNvDxLock");
    return h;
}
// 限时获取(#2299): 原无限等待在锁持有方变慢时卡死主线程 — 本机LLM推理/
// 粒子着色器重编译共卡GPU时视频渲染线程持锁秒级, 主线程每帧的视频/封面
// 纹理复制无限等 → 主线程5~10s无心跳 → watchdog判死弹窗"意外退出"。
// 100ms拿不到=跳过本帧复制(调用方本就设计为失败保持旧画面, 无缝下帧重试)。
static bool fccNvDxEnter(DWORD timeoutMs = 100) {
    HANDLE h = fccNvDxMutex();
    if (!h) return true;   // 锁创建失败: 无锁直跑(原语义)
    return WaitForSingleObject(h, timeoutMs) == WAIT_OBJECT_0;
}
static void fccNvDxLeave() {
    HANDLE h = fccNvDxMutex();
    if (h) ReleaseMutex(h);   // 仅持锁线程调用(成对)
}
static void dx11WaitGpu() {
    static ID3D11Query* q = nullptr;
    if (!q) {
        D3D11_QUERY_DESC d{};
        d.Query = D3D11_QUERY_EVENT;
        if (!g_dx11.device || FAILED(g_dx11.device->CreateQuery(&d, &q)) || !q)
            return;
    }
    g_dx11.context->Flush();
    g_dx11.context->End(q);
    while (g_dx11.context->GetData(q, nullptr, 0, 0) == S_FALSE)
        Sleep(0);
}
static void dx11UnbindSrvs() {
    ID3D11ShaderResourceView* nulls[4] = {};
    g_dx11.context->PSSetShaderResources(0, 4, nulls);
    g_dx11.context->CSSetShaderResources(0, 4, nulls);
}

extern "C" void dx11WaitGpuIdle() {
    dx11WaitGpu();
}

static ID3D11Fence* s_copyFence = nullptr;
static ID3D11DeviceContext4* s_ctx4 = nullptr;
static uint64_t s_copyIssued = 0;

static void dx11SignalCopyFence() {
    if (!s_copyFence) {
        if (!g_dx11.device || !g_dx11.context) return;
        ID3D11Device5* d5 = nullptr;
        if (FAILED(g_dx11.device->QueryInterface(__uuidof(ID3D11Device5), (void**)&d5)) || !d5) {
            static bool logged = false;
            if (!logged) {
                logged = true;
                LOGW("[视频] Copy fence: 无 ID3D11Device5，Copy 与 GL 无法 GPU 同步\n");
            }
            return;
        }
        HRESULT hr = d5->CreateFence(0, D3D11_FENCE_FLAG_NONE, __uuidof(ID3D11Fence), (void**)&s_copyFence);
        d5->Release();
        g_dx11.context->QueryInterface(__uuidof(ID3D11DeviceContext4), (void**)&s_ctx4);
        if (!s_copyFence || !s_ctx4) {
            LOGW("[视频] Copy fence 创建失败 hr=0x%08lx\n", (unsigned long)hr);
            return;
        }
        LOGI("[视频] Copy fence 已启用\n");
    }
    s_ctx4->Signal(s_copyFence, ++s_copyIssued);
}

extern "C" uint64_t dx11CopyIssued() { return s_copyIssued; }
extern "C" uint64_t dx11CopyCompleted() {
    return s_copyFence ? s_copyFence->GetCompletedValue() : s_copyIssued;
}

extern "C" bool dx11CopyTexture(uint32_t dstId, uint32_t srcId) {
    if (!g_dx11.context || !dstId || !srcId) return false;
    auto dit = render::g_dx11Textures.find(dstId);
    auto sit = render::g_dx11Textures.find(srcId);
    if (dit == render::g_dx11Textures.end() || sit == render::g_dx11Textures.end())
        return false;
    if (!dit->second.tex || !sit->second.tex) return false;
    if (dit->second.w != sit->second.w || dit->second.h != sit->second.h)
        return false;
    dx11UnbindSrvs();
    if (!fccNvDxEnter()) return false;   // 锁争用: 跳过本帧(下帧重试)
    g_dx11.context->CopyResource(dit->second.tex, sit->second.tex);
    g_dx11.context->Flush();
    dx11SignalCopyFence();
    fccNvDxLeave();
    return true;
}

extern "C" bool dx11CopyFromRawTexture(uint32_t dstId, void* srcTex2d) {
    if (!g_dx11.context || !dstId || !srcTex2d) return false;
    auto dit = render::g_dx11Textures.find(dstId);
    if (dit == render::g_dx11Textures.end() || !dit->second.tex) return false;
    D3D11_TEXTURE2D_DESC sd{};
    ((ID3D11Texture2D*)srcTex2d)->GetDesc(&sd);
    const UINT dw = (UINT)dit->second.w;
    const UINT dh = (UINT)dit->second.h;
    if (sd.Width < dw || sd.Height < dh) {
        LOGW("[视频] CopyResource 尺寸不符 dst=%dx%d src=%ux%u\n",
                 dit->second.w, dit->second.h, sd.Width, sd.Height);
        return false;
    }
    dx11UnbindSrvs();
    if (!fccNvDxEnter()) return false;   // 锁争用: 跳过本帧(下帧重试)
    bool ok = true;
    if (sd.Width == dw && sd.Height == dh) {
        g_dx11.context->CopyResource(dit->second.tex, (ID3D11Texture2D*)srcTex2d);
    } else {
        D3D11_BOX box{};
        box.left = 0;
        box.top = 0;
        box.front = 0;
        box.right = dw;
        box.bottom = dh;
        box.back = 1;
        g_dx11.context->CopySubresourceRegion(dit->second.tex, 0, 0, 0, 0,
                                              (ID3D11Texture2D*)srcTex2d, 0, &box);
    }
    g_dx11.context->Flush();
    dx11SignalCopyFence();
    fccNvDxLeave();
    return ok;
}

extern "C" bool dx11ReadTextureRGBA(uint32_t id, uint8_t* out, int w, int h) {
    if (!g_dx11.device || !g_dx11.context || !out || w <= 0 || h <= 0) return false;
    auto it = render::g_dx11Textures.find(id);
    if (it == render::g_dx11Textures.end() || !it->second.tex) return false;
    if (it->second.w != w || it->second.h != h) return false;
    D3D11_TEXTURE2D_DESC desc{};
    it->second.tex->GetDesc(&desc);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    desc.MiscFlags = 0;
    ID3D11Texture2D* staging = nullptr;
    if (FAILED(g_dx11.device->CreateTexture2D(&desc, nullptr, &staging)) || !staging)
        return false;
    g_dx11.context->CopyResource(staging, it->second.tex);
    D3D11_MAPPED_SUBRESOURCE mp{};
    bool ok = false;
    if (SUCCEEDED(g_dx11.context->Map(staging, 0, D3D11_MAP_READ, 0, &mp))) {
        for (int row = 0; row < h; ++row)
            memcpy(out + (size_t)row * w * 4, (uint8_t*)mp.pData + (size_t)row * mp.RowPitch, (size_t)w * 4);
        g_dx11.context->Unmap(staging, 0);
        ok = true;
    }
    staging->Release();
    return ok;
}

extern "C" uint32_t dx11CreateStreamingTexture(int w, int h) {
    return render::g_backend
               ? (uint32_t)render::g_backend->createStreamingTexture(w, h)
               : 0;
}

// ============================================================================
// 全屏 alpha-blend 叠加渲染（粒子系统用）
// ============================================================================
// (overlay VS/PS 对象声明在 namespace render 内 DX11Backend 之前 — 热重载
// 统一释放; 本区域在 namespace render 外 → 经 render:: 前缀访问)
static ID3D11InputLayout* s_overlayIL = nullptr;

// shader 外部化 — 源码见 res/shaders/hlsl/render/overlay_vs.hlsl (shaderMgr 加载+热重载)
static const char* kOverlayVS() { return shaderMgr::getSource("hlsl/render/overlay_vs.hlsl", "render"); }
// shader 外部化 — 源码见 res/shaders/hlsl/render/overlay_vs_flip.hlsl (shaderMgr 加载+热重载)
static const char* kOverlayVSFlip() { return shaderMgr::getSource("hlsl/render/overlay_vs_flip.hlsl", "render"); }
// shader 外部化 — 源码见 res/shaders/hlsl/render/overlay_ps.hlsl (shaderMgr 加载+热重载)
static const char* kOverlayPS() { return shaderMgr::getSource("hlsl/render/overlay_ps.hlsl", "render"); }
// 本区域在 namespace render 外 — overlay shader 对象经 render:: 前缀访问
// (声明在 DX11Backend 之前统一热重载释放)
#define s_overlayVS      render::s_overlayVS
#define s_overlayVSFlip  render::s_overlayVSFlip
#define s_overlayPS      render::s_overlayPS

struct OverlayCB {
    float useMask;
    float hdrLin;    // (#2564) 1=写入目标为线性光(粒子纹理8bit显示域→pow2.2解码)
    float imageCenter[2];
    float imageDisp[2];
    float cosSin[2];
};
static ID3D11Buffer* s_overlayCB = nullptr;

void dx11DrawTexturedRect(uint32_t texId, int x, int y, int w, int h, bool alphaBlend, bool flipY);
void dx11DrawTexturedRectMasked(uint32_t texId, int x, int y, int w, int h, bool alphaBlend, bool flipY,
                                ID3D11ShaderResourceView* maskSrv, const float* imageMap8);

void dx11DrawFullscreen(uint32_t texId, bool alphaBlend, bool flipY) {
    dx11DrawTexturedRect(texId, 0, 0, g_dx11.width, g_dx11.height, alphaBlend, flipY);
}

// imageMap8: useMask, pad, centerX, centerY, dispW, dispH, cosR, sinR (可空)
// 内部: 在指定RTV上绘制纹理矩形 (供FS overlay交换链复用)
static void drawTexturedRectMaskedInternal(ID3D11RenderTargetView *rtv,
                                           int vpRestoreW, int vpRestoreH,
                                           uint32_t texId, int x, int y, int w,
                                           int h, bool alphaBlend, bool flipY,
                                           ID3D11ShaderResourceView *maskSrv,
                                           const float *imageMap8) {
    if (!g_dx11.context || !rtv || w <= 0 || h <= 0) return;

    g_dx11.context->OMSetRenderTargets(1, &rtv, nullptr);

    // #2228 主线程/worker零编译: overlay族缺失(后台编译中/失败)→kick后台
    // +跳过本帧绘制(旧机制首次用/热重载后在此同步编译, 撞后台编译风暴
    // ShBuild锁每帧等10s = UI卡死根因; 本函数主线程与FS粒子worker均调用)
    if (!s_overlayVS || !s_overlayVSFlip || !s_overlayPS)
        render::dx11KickRenderShadersBg();
    ID3D11VertexShader* vs = (flipY && s_overlayVSFlip) ? s_overlayVSFlip : s_overlayVS;
    if (!vs || !s_overlayPS) return;

    ID3D11ShaderResourceView* srv = (ID3D11ShaderResourceView*)dx11GetTextureSRV(texId);
    if (!srv) return;

    if (!s_overlayCB) {
        D3D11_BUFFER_DESC cbd = {};
        cbd.ByteWidth = 32;
        cbd.Usage = D3D11_USAGE_DYNAMIC;
        cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        g_dx11.device->CreateBuffer(&cbd, nullptr, &s_overlayCB);
    }

    OverlayCB cb = {};
    // (#2564) HDR 感知: 仅当写入目标为 16F 线性 sceneTex 时解码粒子纹理
    // (sRGB 显示域 → pow2.2); FS overlay 8bit SDR 交换链目标恒直通。
    // 本函数双目标复用 (主RT粒子overlay / FS层合成), 不能用全局标志。
    {
        ID3D11Resource* tgtRes = nullptr;
        rtv->GetResource(&tgtRes);
        if (tgtRes) {
            ID3D11Texture2D* t = nullptr;
            if (SUCCEEDED(tgtRes->QueryInterface(
                    __uuidof(ID3D11Texture2D), (void**)&t)) && t) {
                D3D11_TEXTURE2D_DESC td2 = {};
                t->GetDesc(&td2);
                cb.hdrLin = (dx11HdrOut() &&
                             td2.Format == DXGI_FORMAT_R16G16B16A16_FLOAT)
                                ? 1.0f : 0.0f;
                t->Release();
            }
            tgtRes->Release();
        }
    }
    if (maskSrv && imageMap8) {
        cb.useMask = imageMap8[0];
        cb.imageCenter[0] = imageMap8[2];
        cb.imageCenter[1] = imageMap8[3];
        cb.imageDisp[0] = imageMap8[4];
        cb.imageDisp[1] = imageMap8[5];
        cb.cosSin[0] = imageMap8[6];
        cb.cosSin[1] = imageMap8[7];
    }
    if (s_overlayCB) {
        D3D11_MAPPED_SUBRESOURCE mapped;
        if (SUCCEEDED(g_dx11.context->Map(s_overlayCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            memcpy(mapped.pData, &cb, sizeof(cb));
            g_dx11.context->Unmap(s_overlayCB, 0);
        }
        g_dx11.context->PSSetConstantBuffers(0, 1, &s_overlayCB);
    }

    D3D11_VIEWPORT vp = {};
    vp.TopLeftX = (float)x;
    vp.TopLeftY = (float)y;
    vp.Width = (float)w;
    vp.Height = (float)h;
    vp.MaxDepth = 1.0f;
    g_dx11.context->RSSetViewports(1, &vp);

    // (#2426) 自持RS: ScissorEnable=FALSE — 天空pass(s_rs常开scissor+bbox矩形)等
    // 残留状态会裁剪本合成draw到bbox内, 粒子全图合成须全域可见(参照m_brushRSNoScissor)
    static ID3D11RasterizerState* s_overlayRS = nullptr;
    if (!s_overlayRS) {
        D3D11_RASTERIZER_DESC rd = {};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.DepthClipEnable = FALSE;
        rd.ScissorEnable = FALSE;
        g_dx11.device->CreateRasterizerState(&rd, &s_overlayRS);
    }
    if (s_overlayRS) g_dx11.context->RSSetState(s_overlayRS);

    g_dx11.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    g_dx11.context->IASetInputLayout(nullptr);
    g_dx11.context->VSSetShader(vs, nullptr, 0);
    g_dx11.context->PSSetShader(s_overlayPS, nullptr, 0);
    ID3D11ShaderResourceView* srvs[2] = { srv, maskSrv };
    g_dx11.context->PSSetShaderResources(0, 2, srvs);

    static ID3D11SamplerState* s_overlaySamp = nullptr;
    if (!s_overlaySamp) {
        D3D11_SAMPLER_DESC sd = {};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        g_dx11.device->CreateSamplerState(&sd, &s_overlaySamp);
    }
    g_dx11.context->PSSetSamplers(0, 1, &s_overlaySamp);

    static ID3D11BlendState* s_overlayBlend = nullptr;
    if (alphaBlend && !s_overlayBlend) {
        D3D11_BLEND_DESC bd = {};
        bd.RenderTarget[0].BlendEnable = TRUE;
        bd.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
        bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        g_dx11.device->CreateBlendState(&bd, &s_overlayBlend);
    }
    if (s_overlayBlend) {
        g_dx11.context->OMSetBlendState(s_overlayBlend, nullptr, 0xFFFFFFFF);
    }

    dx11slot::audit("overlay");   // (#2948) overlay 趟(粒子/视频/FS合成共用)声明槽位自检
    g_dx11.context->Draw(4, 0);

    ID3D11ShaderResourceView* nullSrv[2] = {};
    g_dx11.context->PSSetShaderResources(0, 2, nullSrv);

    D3D11_VIEWPORT full = {};
    full.Width = (float)vpRestoreW;
    full.Height = (float)vpRestoreH;
    full.MaxDepth = 1.0f;
    g_dx11.context->RSSetViewports(1, &full);
}

void dx11DrawTexturedRectMasked(uint32_t texId, int x, int y, int w, int h, bool alphaBlend, bool flipY,
                                ID3D11ShaderResourceView* maskSrv, const float* imageMap8) {
    if (!g_dx11.rtv) return;
    // #9656: MSAA 已移除 — 统一离屏场景 RT
    ID3D11RenderTargetView* rtv = g_dx11.rtv;
    drawTexturedRectMaskedInternal(rtv, g_dx11.width, g_dx11.height, texId, x, y,
                                   w, h, alphaBlend, flipY, maskSrv, imageMap8);
    // (#2563) 主 RT 矩形合成(粒子 overlay 等) — 目标区域写入共享场景快照须
    // 失效同步, 否则后续消费者(rip/ocean/resolveLight)读到旧内容
    const int snapBox[4] = { x, y, x + w, y + h };
    scenesnap::dirty(snapBox);
    scenesnap::dbgNoteMainRtWrite("texrect");   // (#2569) 漏标探测
}

// 在FS overlay交换链RTV上绘制 (dx11_context.cpp dx11FsOverlayPresent调用)
extern "C" void dx11DrawTexturedRectMaskedOnRTV(void *rtv, uint32_t texId, int x,
                                                int y, int w, int h,
                                                bool alphaBlend, bool flipY) {
    drawTexturedRectMaskedInternal((ID3D11RenderTargetView *)rtv, w, h, texId, x,
                                   y, w, h, alphaBlend, flipY, nullptr, nullptr);
}

// 仅在目标矩形内混合 — ImageArea 小图粒子勿全屏 4K blend (否则帧率锁死 ~100)
void dx11DrawTexturedRect(uint32_t texId, int x, int y, int w, int h, bool alphaBlend, bool flipY) {
    dx11DrawTexturedRectMasked(texId, x, y, w, h, alphaBlend, flipY, nullptr, nullptr);
}

void dx11DrawFullscreen(uint32_t texId, bool alphaBlend) {
    dx11DrawFullscreen(texId, alphaBlend, false);
}

int dx11PrecompileRenderShaders(bool coreOnly) {
    int ok = render::precompileBuiltinShaders();
    // (#2424) 组内并行: 串行收集任务(getSourceCopy 锁内拷贝 — getSource
    // 裸指针跨调用可被并发热重载悬挂)→并行编译。键(源/entry/target)与旧
    // 串行版逐位一致。标签=rel 路径。
    struct Item { const char* rel; const char* target; const char* group; };
    static const Item items[] = {
        {"hlsl/render/overlay_vs.hlsl", "vs_5_0", "render"},
        {"hlsl/render/overlay_vs_flip.hlsl", "vs_5_0", "render"},
        {"hlsl/render/overlay_ps.hlsl", "ps_5_0", "render"},
        {"hlsl/render/cursor_vs.hlsl", "vs_5_0", "render"},
        {"hlsl/render/cursor_ps.hlsl", "ps_5_0", "render"},
        // (#2235) hold/镜像blit管线(hlsl/backend/, 运行期 dx11HoldCompileBg
        // 惰性后台编译) — 不预编则镜像开启/hold首帧现场编译(实测首跑4个
        // 冷编残留项之一); 与运行期同文件同entry, FNV键一致命中。
        {"hlsl/backend/hold_vs.hlsl", "vs_5_0", "dx11-hold"},
        {"hlsl/backend/hold_ps.hlsl", "ps_5_0", "dx11-hold"},
        {"hlsl/backend/composite_exit_ps.hlsl", "ps_5_0", "dx11-hold"},   // (#2564 出口合成)
        {"hlsl/backend/hold_vs_flip.hlsl", "vs_5_0", "dx11-hold"},
        // 照片编辑器懒编译集(#2126: 首次编辑才编译 → 安装期预编):
        // 笔刷/调光调色/模糊/美颜 — 与 dx11CompileRenderShadersBg 后台
        // 编译链等
        // 运行期路径同源同 entry, FNV 键一致命中。
        {"hlsl/render/brush_vs.hlsl", "vs_5_0", "render"},
        {"hlsl/render/brush_ps.hlsl", "ps_5_0", "render"},
        {"hlsl/render/adjust_vs.hlsl", "vs_5_0", "render"},
        {"hlsl/render/adjust_ps.hlsl", "ps_5_0", "render"},
        {"hlsl/render/blur_ps.hlsl", "ps_5_0", "render"},
        {"hlsl/render/resize_ps.hlsl", "ps_5_0", "render"},
        {"hlsl/render/beauty_smooth_ps.hlsl", "ps_5_0", "render"},
        {"hlsl/render/beauty_adjust_ps.hlsl", "ps_5_0", "render"},
        {"hlsl/render/warp_ps.hlsl", "ps_5_0", "render"},
        {"hlsl/render/premul_ps.hlsl", "ps_5_0", "render"},
        // (#2737) 编辑器GPU pass族 — 与 dx11CompileRenderShadersBg 后台
        // 编译链同源同entry, FNV键一致命中(安装期预编, 首用零现场编译)
        {"hlsl/render/erase_clip_ps.hlsl", "ps_5_0", "render"},
        {"hlsl/render/composite_tex_ps.hlsl", "ps_5_0", "render"},
        {"hlsl/render/erase_tex_ps.hlsl", "ps_5_0", "render"},   // (#14072-7)
        {"hlsl/render/erase_cov_ps.hlsl", "ps_5_0", "render"},   // (#2852) 矢量反相挖孔
        {"hlsl/render/mask_union_ps.hlsl", "ps_5_0", "render"},
        {"hlsl/render/alpha_to_mask_ps.hlsl", "ps_5_0", "render"},
        {"hlsl/render/paste_apply_ps.hlsl",   "ps_5_0", "render"},
        // (#2741) Wave3编辑器pass — 同上: 安装期预编, 首用零现场编译
        {"hlsl/render/flood_fill_cs.hlsl", "cs_5_0", "render"},
        {"hlsl/render/flood_fill_ps.hlsl", "ps_5_0", "render"},
        {"hlsl/render/text_glyph_ps.hlsl", "ps_5_0", "render"},
        {"hlsl/render/poly_coverage_ps.hlsl", "ps_5_0", "render"},
        {"hlsl/render/poly_coverage_cs.hlsl", "cs_5_0", "render"},
        {"hlsl/render/vector_shade_ps.hlsl", "ps_5_0", "render"},   // (#2820) 矢量上色
        {"hlsl/render/svg_displace_ps.hlsl", "ps_5_0", "render"},   // (#3199) fur像素域位移
        {"hlsl/render/filter_misc_ps.hlsl", "ps_5_0", "render"},
        {"hlsl/render/adjust_mask_blend_ps.hlsl", "ps_5_0", "render"},   // (#2749)
        {"hlsl/render/mask_combine_ps.hlsl", "ps_5_0", "render"},       // (#2849) 蒙版组合
        // 截屏录屏 GPU 合成管线 (#10886 GPU直通, 运行期 capNv12Ensure 用):
        // 不预编则录屏首帧主线程编译被 #2228 闸拒绝(实测), 须磁盘缓存命中。
        {"hlsl/backend/capture_compose_vs.hlsl", "vs_5_0", "dx11-capture"},
        {"hlsl/backend/capture_compose_ps.hlsl", "ps_5_0", "dx11-capture"},
    };
    // 核心条数: 内置2(precompileBuiltinShaders) + overlay3 + cursor2 = 7;
    // coreOnly 安装最小集只编到 cursorPS(第5项), hold/编辑器留给运行期。
    const int kCoreItems = 5;
    const int n = coreOnly ? kCoreItems : (int)(sizeof(items) / sizeof(items[0]));
    std::vector<Dx11ShTask> tasks;
    tasks.reserve(n);
    for (int i = 0; i < n; i++) {
        const auto& it = items[i];
        Dx11ShTask t;
        if (!shaderMgr::getSourceCopy(it.rel, it.group, t.src)) continue;
        t.entry = "main";
        t.target = it.target;
        t.label = it.rel;
        tasks.push_back(std::move(t));
    }
    return ok + dx11PrecompileTasksParallel(tasks);
}

