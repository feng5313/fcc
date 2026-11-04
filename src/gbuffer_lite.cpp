// ============================================================================
// GBuffer-lite 实现: MV + 线性深度按需分配 (S3 #2565)
// 风格/纪律参照 scene_snapshot (#2563): ensure 惰性 + 失败置空 + 渲染线程无锁
// ============================================================================
#include "gbuffer_lite.h"
#include "dx11_context.h"

#include <cstdlib>
#include <cstdio>
#include <atomic>

namespace gblite {

namespace {

// 消费者计数: upscaler 注册(+1)/注销(-1) + env 强制位
int s_consumers = 0;                 // 渲染线程维护 (register 在渲染线程)
bool s_envForce = false;             // FCC_GBLITE=1 调试/未来 TAA 消费者
std::atomic<bool> s_haveEnv{false};  // env 只解析一次 (主线程先于渲染)

// 纹理 (MV/Depth 各一: tex + srv + rtv; srv 备调试/TAA 消费者)
ID3D11Texture2D* s_mvTex = nullptr;
ID3D11ShaderResourceView* s_mvSrv = nullptr;
ID3D11RenderTargetView* s_mvRtv = nullptr;
ID3D11Texture2D* s_depthTex = nullptr;
ID3D11ShaderResourceView* s_depthSrv = nullptr;
ID3D11RenderTargetView* s_depthRtv = nullptr;
int s_w = 0, s_h = 0;

// 释放防抖: 消费者归零后保纹理 N 帧 (RPC 开关抖动), 期间不再清零 (内容
// 冻结, query 返回 false 表示"无本帧有效数据", 消费者按全零 MV 处理)
int s_releaseCountdown = 0;
constexpr int kReleaseDelayFrames = 300; // ~5s@60fps

bool shouldHold() { return s_consumers > 0 || s_envForce; }

void releaseTex() {
    SAFE_RELEASE(s_mvRtv);
    SAFE_RELEASE(s_mvSrv);
    SAFE_RELEASE(s_mvTex);
    SAFE_RELEASE(s_depthRtv);
    SAFE_RELEASE(s_depthSrv);
    SAFE_RELEASE(s_depthTex);
    s_w = s_h = 0;
}

// 按需创建/复用 (尺寸变化时重建)。返回 false = 分配失败 (生产者按未活跃处理)
bool ensure(int w, int h) {
    if (s_mvTex && s_w == w && s_h == h) return true;
    if (!g_dx11.device || w <= 0 || h <= 0) return false;
    ID3D11Device* dev = g_dx11.device;
    D3D11_TEXTURE2D_DESC d{};
    d.Width = w; d.Height = h; d.MipLevels = 1; d.ArraySize = 1;
    d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT;

    d.Format = DXGI_FORMAT_R16G16_FLOAT; // MV: 半精度±8192px, <100px/帧精度<0.03px
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    ID3D11Texture2D* mv = nullptr;
    if (FAILED(dev->CreateTexture2D(&d, nullptr, &mv))) return false;

    d.Format = DXGI_FORMAT_R32_FLOAT;    // 深度: 线性[0,1] 近0远1
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    ID3D11Texture2D* dp = nullptr;
    if (FAILED(dev->CreateTexture2D(&d, nullptr, &dp))) { mv->Release(); return false; }

    ID3D11ShaderResourceView* mvSrv = nullptr; ID3D11RenderTargetView* mvRtv = nullptr;
    ID3D11ShaderResourceView* dpSrv = nullptr; ID3D11RenderTargetView* dpRtv = nullptr;
    HRESULT hr = dev->CreateShaderResourceView(mv, nullptr, &mvSrv);
    if (SUCCEEDED(hr)) hr = dev->CreateRenderTargetView(mv, nullptr, &mvRtv);
    if (SUCCEEDED(hr)) hr = dev->CreateShaderResourceView(dp, nullptr, &dpSrv);
    if (SUCCEEDED(hr)) hr = dev->CreateRenderTargetView(dp, nullptr, &dpRtv);
    if (FAILED(hr)) {
        mv->Release(); dp->Release();
        if (mvSrv) mvSrv->Release();
        if (mvRtv) mvRtv->Release();
        if (dpSrv) dpSrv->Release();
        if (dpRtv) dpRtv->Release();
        return false;
    }
    releaseTex();
    s_mvTex = mv; s_mvSrv = mvSrv; s_mvRtv = mvRtv;
    s_depthTex = dp; s_depthSrv = dpSrv; s_depthRtv = dpRtv;
    s_w = w; s_h = h;
    return true;
}

} // anonymous namespace

void activate() {
    if (!s_haveEnv.exchange(true)) {
        const char* e = getenv("FCC_GBLITE");
        s_envForce = e && e[0] == '1';
    }
    ++s_consumers;
    s_releaseCountdown = 0;
}

void deactivate() {
    if (s_consumers > 0) --s_consumers;
    // 消费者归零且有纹理 → 启动防抖倒计时 (frameBegin 递减)
    if (s_consumers == 0 && !s_envForce && s_mvTex)
        s_releaseCountdown = kReleaseDelayFrames;
}

bool active() { return shouldHold() && s_mvTex != nullptr; }

void frameBegin() {
    if (!shouldHold()) {
        // 防抖倒计时: 无消费者后保留 N 帧再释放 (避免 RPC 抖动反复分配)
        if (s_mvTex && s_releaseCountdown > 0 && --s_releaseCountdown == 0)
            releaseTex();
        return;
    }
    if (!ensure(g_dx11.width, g_dx11.height)) return;
    // 清零: MV=0(静态) Depth=1(远/天空)。Clear 为立即模式无需绑 RT;
    // 生产者随后在各自 pass 里以 MRT 覆盖写入。
    ID3D11DeviceContext* ctx = g_dx11.context;
    const float mv0[4] = {0.f, 0.f, 0.f, 0.f};
    const float dp1[4] = {1.f, 0.f, 0.f, 0.f};
    ctx->ClearRenderTargetView(s_mvRtv, mv0);
    ctx->ClearRenderTargetView(s_depthRtv, dp1);
}

ID3D11RenderTargetView* mvRtv() { return s_mvRtv; }
ID3D11RenderTargetView* depthRtv() { return s_depthRtv; }

bool query(void** outMvTex, void** outDepthTex, int* outW, int* outH) {
    if (!outMvTex || !outDepthTex) return false;
    *outMvTex = nullptr; *outDepthTex = nullptr;
    if (outW) *outW = 0;
    if (outH) *outH = 0;
    // 仅在"本帧活跃且已清零"时返回 (防抖冻结期 = 无有效数据)
    if (!active()) return false;
    *outMvTex = (void*)s_mvTex;
    *outDepthTex = (void*)s_depthTex;
    if (outW) *outW = s_w;
    if (outH) *outH = s_h;
    return true;
}

void onResize() { releaseTex(); } // 尺寸变化: 下个 frameBegin 按新尺寸重建

void release() {
    s_consumers = 0; s_envForce = false; s_releaseCountdown = 0;
    releaseTex();
}

char* statusJson() {
    const char* fmt =
        "{\"active\":%s,\"w\":%d,\"h\":%d,\"consumers\":%d,\"envForce\":%s,"
        "\"releaseCountdown\":%d}";
    char* buf = (char*)malloc(256);
    if (!buf) return nullptr;
    _snprintf_s(buf, 256, _TRUNCATE, fmt,
                s_mvTex ? "true" : "false", s_w, s_h, s_consumers,
                s_envForce ? "true" : "false", s_releaseCountdown);
    return buf;
}

} // namespace gblite
