// ============================================================================
// dx11_ocean_fft_impl.inc — FFT 海洋波场 compute 管线实现体 (#2100 移植)
//
// #2281 I4c 双分辨率实例: 本文件被宿主 dx11_ocean_fft.cpp 包含两次
// (FFT_NS/FFT_MAP_SIZE 宏区分): 512 主 bank(高/低档) + 256 中档 bank
// (#10737 中档1/4分辨率, compute 成本÷4)。系统 include 由宿主提供一次。
// 内部逻辑与单实例版逐字一致 (仅 namespace/分辨率宏化)。
// ============================================================================

// (宿主已位于 FFT_NS namespace 内 — impl 不再自包 namespace, 避免双重嵌套)
// 头文件公共类型 (dx11_ocean_fft.h 的 dx11oceanfft ns; 宿主已 include)
using dx11oceanfft::ShaderBuild;
using dx11oceanfft::CascadeInfo;
using dx11oceanfft::CascadeDebug;

// 前向声明 (定义在文件尾; 匿名 ns 内 ensureShaders 前置引用)
void kickBgCompile();

namespace {

struct F4 {
    float x = 0, y = 0, z = 0, w = 0;
    F4() {}
    F4(float a, float b, float c, float d) : x(a), y(b), z(c), w(d) {}
};
struct I2 { int x, y; };

#ifndef FFT_MAP_SIZE
#error "dx11_ocean_fft_impl.inc: FFT_MAP_SIZE 宏未定义 (宿主必须定义)"
#endif
const int kMapSize = FFT_MAP_SIZE;  // FFT 分辨率 (双bank: 512高/256中 #2215)
const int kCascades = 2;       // 级联数 (主波 + 细节)
const float kDepth = 20.0f;    // 水深 m (Godot DEPTH)
const float kSwell = 0.8f;     // 涌浪整形
const float kSpread = 0.2f;    // 方向扩展混合
// (#2218 终修: 每帧更新, 无频率上限 — 参考 updates_per_second=0 语义)
const float kPi = 3.14159265358979f;
const float kG = 9.81f;

// ── 着色器 (8 个 entry, PASS_* 宏选择; MAP_SIZE 编译期注入) ──
struct CsProg { ID3D11ComputeShader* cs = nullptr; };
CsProg s_spectrum, s_modulate, s_butterfly, s_fft, s_transpose, s_unpack,
    s_evolve, s_foamInject;
int s_shaderGen = -1;

ID3D11Buffer* s_cb = nullptr;

// 谱: 当前谱 ping-pong A/B (evolve 读写交替) + 目标谱 (spectrum 写)
ID3D11Texture2D* s_specTex[2] = {nullptr, nullptr};
ID3D11ShaderResourceView* s_specSrv[2] = {nullptr, nullptr};
ID3D11UnorderedAccessView* s_specUav[2] = {nullptr, nullptr};
ID3D11Texture2D* s_specTgtTex = nullptr;
ID3D11ShaderResourceView* s_specTgtSrv = nullptr;
ID3D11UnorderedAccessView* s_specTgtUav = nullptr;

ID3D11Buffer* s_butterflyBuf = nullptr;
ID3D11ShaderResourceView* s_butterflySrv = nullptr;
ID3D11UnorderedAccessView* s_butterflyUav = nullptr;

ID3D11Buffer* s_fftBuf = nullptr;
ID3D11UnorderedAccessView* s_fftUav = nullptr;

ID3D11Texture2D* s_dispTex = nullptr;
ID3D11ShaderResourceView* s_dispSrv = nullptr;
ID3D11UnorderedAccessView* s_dispUav = nullptr;
ID3D11Texture2D* s_normTex = nullptr;
ID3D11ShaderResourceView* s_normSrv = nullptr;
ID3D11UnorderedAccessView* s_normUav = nullptr;

ID3D11Buffer* s_foamBuf = nullptr;
ID3D11UnorderedAccessView* s_foamUav = nullptr;

// #2990 沫源注入 staging SRV (DYNAMIC structured 64×float4, 主线程 Map)
ID3D11Buffer* s_foamInjBuf = nullptr;
ID3D11ShaderResourceView* s_foamInjSrv = nullptr;

bool s_butterflyDone = false;   // 蝴蝶表初始化一次
bool s_unpackedOnce = false;    // 至少一个完整帧场 (ready 判据)

// ── 级联状态 ──
struct Cascade {
    float tile = 0;              // tile 边长 m
    float windSpeed = 10;        // 风速 m/s
    float angle = 0;             // 风向 rad (世界xz)
    float alpha = 0.01f, wp = 1; // JONSWAP α / 峰频
    float whitecap = 0.5f;
    float foamAmount = 5;        // Godot 0-10
    float dispScale = 1, normScale = 1;
    float sigmaF = 0;             // 纹理谱长时平均σ (标定 dispS, 参数变化时重算)
    float time = 120.0f;         // 模拟钟 (Godot: 120+π·i 起始错相)
    float acc = 0;               // 更新累计
    bool dirty = true;           // 谱需重算
    int evolveLeft = 0;          // 谱演化剩余步 (参数过渡平滑)
    bool specInit = false;       // 该层 cur 已初始化 (首谱直拷)
    // #2409 per-cascade ping-pong 读侧: 旧全局 s_specRead 被两级联各自
    // evolve 翻转 (c0:0→1, c1:1→0), 帧末恒回0 → c0 每帧恒读 tex[0]
    // (specInit 直拷的启动谱) 恒写 tex[1] → lerp 链每帧从同一旧起点重混
    // 25%, 永不收敛 (调 flowDir 只有 25% 微弱混入 = 风主实测"无变化")
    int specRead = 0;            // 本级联 cur 读侧 (modulate 采样)
};
Cascade s_c[kCascades];
const I2 kSeeds[kCascades] = { {0, 0}, {1237, 3719} };
float s_waveSpeedMul = 1.0f;
const int kEvolveSteps = 16;     // evolve 收敛步数 (0.25^16≈1%, 50Hz≈0.32s)

// ── cbuffer (单 256B, 每 dispatch WRITE_DISCARD) ──
struct FftCB { F4 q[16]; };

void setCB(const void* data) {
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(g_dx11.context->Map(s_cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        memcpy(m.pData, data, 256);
        g_dx11.context->Unmap(s_cb, 0);
    }
    ID3D11Buffer* cb = s_cb;
    g_dx11.context->CSSetConstantBuffers(0, 1, &cb);
}

void clearCsBindings() {
    ID3D11UnorderedAccessView* nullUav[4] = {};
    g_dx11.context->CSSetUnorderedAccessViews(0, 4, nullUav, nullptr);
    // 清 t0+t1: EVOLVE 绑双 SRV, t1 残留指向 tgt 会使下帧 spectrum
    // 的 tgt UAV 与之同资源并发 (SRV+UAV 同绑 = D3D11 UB)
    ID3D11ShaderResourceView* nullSrv[2] = {};
    g_dx11.context->CSSetShaderResources(0, 2, nullSrv);
    g_dx11.context->CSSetShader(nullptr, nullptr, 0);
}

// (#2349) compileEntry/compileEntryCopy 已随 7 条并行化改造移除
// (precompileShaders 内联同构前缀循环; compileShadersBg 走
// dx11CompileShadersParallel)。

bool ensureShaders() {
    // #10138 查询化: 主线程不做 D3DCompile。有CS→继续跑波场(后台重建期间
    // 旧版继续); 无→派发后台首编, 完成前 frameUpdate 走资源早退。
    if (s_spectrum.cs) return true;
    kickBgCompile();
    return false;
}

bool createTexArray(DXGI_FORMAT fmt, UINT bindUav, int fullMips,
                    ID3D11Texture2D** tex, ID3D11ShaderResourceView** srv,
                    ID3D11UnorderedAccessView** uav) {
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = td.Height = (UINT)kMapSize;
    td.MipLevels = fullMips ? 0 : 1;   // 0 = 完整链 (GenerateMips 用)
    td.ArraySize = kCascades;
    td.Format = fmt;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE |
                   (fullMips ? D3D11_BIND_RENDER_TARGET : 0) |   // mip生成所需
                   (bindUav ? D3D11_BIND_UNORDERED_ACCESS : 0);
    // GenerateMips 必需标志 — 缺失时静默不生成 (mip1..9全零, #2218实测实锤)
    td.MiscFlags = fullMips ? D3D11_RESOURCE_MISC_GENERATE_MIPS : 0;
    HRESULT hr = g_dx11.device->CreateTexture2D(&td, nullptr, tex);
    if (FAILED(hr)) {
        dbgPrint("[oceanfft] CreateTexture2D FAIL hr=0x%08lx fmt=%d\n",
                 (unsigned long)hr, (int)fmt);
        return false;
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC sv = {};
    sv.Format = fmt;
    sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
    sv.Texture2DArray.MostDetailedMip = 0;
    sv.Texture2DArray.MipLevels = fullMips ? -1 : 1;   // -1 = 全链
    sv.Texture2DArray.ArraySize = kCascades;
    hr = g_dx11.device->CreateShaderResourceView(*tex, &sv, srv);
    if (FAILED(hr)) {
        dbgPrint("[oceanfft] tex SRV FAIL hr=0x%08lx fmt=%d\n",
                 (unsigned long)hr, (int)fmt);
        return false;
    }
    D3D11_UNORDERED_ACCESS_VIEW_DESC uv = {};
    uv.Format = fmt;
    uv.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
    uv.Texture2DArray.ArraySize = kCascades;
    if (bindUav) {
        hr = g_dx11.device->CreateUnorderedAccessView(*tex, &uv, uav);
        if (FAILED(hr)) {
            dbgPrint("[oceanfft] tex UAV FAIL hr=0x%08lx fmt=%d\n",
                     (unsigned long)hr, (int)fmt);
            return false;
        }
    }
    return true;
}

bool createBuffer(UINT byteWidth, UINT bindFlags, UINT cpuAccess, UINT stride,
                  ID3D11Buffer** buf, ID3D11ShaderResourceView** srv,
                  ID3D11UnorderedAccessView** uav) {
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = byteWidth;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = bindFlags;
    bd.StructureByteStride = stride;
    // 结构化 buffer 必须带 MISC_BUFFER_STRUCTURED, 否则 CreateBuffer
    // 直接 E_INVALIDARG (stride 单独设置不构成结构化语义)
    bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    HRESULT hr = g_dx11.device->CreateBuffer(&bd, nullptr, buf);
    if (FAILED(hr)) {
        dbgPrint("[oceanfft] CreateBuffer FAIL hr=0x%08lx bytes=%u\n",
                 (unsigned long)hr, byteWidth);
        return false;
    }
    if (srv && (bindFlags & D3D11_BIND_SHADER_RESOURCE)) {
        D3D11_SHADER_RESOURCE_VIEW_DESC sv = {};
        sv.Format = DXGI_FORMAT_UNKNOWN;
        sv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        sv.Buffer.NumElements = stride > 0 ? byteWidth / stride : 0;
        hr = g_dx11.device->CreateShaderResourceView(*buf, &sv, srv);
        if (FAILED(hr)) {
            dbgPrint("[oceanfft] butterfly SRV FAIL hr=0x%08lx\n",
                     (unsigned long)hr);
            return false;
        }
    }
    if (uav && (bindFlags & D3D11_BIND_UNORDERED_ACCESS)) {
        D3D11_UNORDERED_ACCESS_VIEW_DESC uv = {};
        uv.Format = DXGI_FORMAT_UNKNOWN;   // structured buffer: 格式必须 UNKNOWN
        uv.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        uv.Buffer.NumElements = stride > 0 ? byteWidth / stride : 0;
        hr = g_dx11.device->CreateUnorderedAccessView(*buf, &uv, uav);
        if (FAILED(hr)) {
            dbgPrint("[oceanfft] buffer UAV FAIL hr=0x%08lx\n",
                     (unsigned long)hr);
            return false;
        }
    }
    return true;
}

// 创建失败时释放所有半成品资源 (view 成员残留非空会让
// `s_specTex[0] && s_cb` 快路径跳过重试, 带着空 SRV/UAV 跑出全零波场)
void releaseResources() {
    for (int i = 0; i < 2; ++i) {
        SAFE_RELEASE(s_specSrv[i]); SAFE_RELEASE(s_specUav[i]);
        SAFE_RELEASE(s_specTex[i]);
    }
    SAFE_RELEASE(s_specTgtSrv); SAFE_RELEASE(s_specTgtUav);
    SAFE_RELEASE(s_specTgtTex);
    SAFE_RELEASE(s_butterflySrv); SAFE_RELEASE(s_butterflyUav);
    SAFE_RELEASE(s_butterflyBuf);
    SAFE_RELEASE(s_fftUav); SAFE_RELEASE(s_fftBuf);
    SAFE_RELEASE(s_dispSrv); SAFE_RELEASE(s_dispUav); SAFE_RELEASE(s_dispTex);
    SAFE_RELEASE(s_normSrv); SAFE_RELEASE(s_normUav); SAFE_RELEASE(s_normTex);
    SAFE_RELEASE(s_foamUav); SAFE_RELEASE(s_foamBuf);
    SAFE_RELEASE(s_foamInjSrv); SAFE_RELEASE(s_foamInjBuf);
}

bool ensureResources() {
    // #2100 热重载: CS 重建须独立于资源快路径 — 旧序 (先查资源后 ensure-
    // Shaders) 资源存在时永不重建 CS, cs_ocean_fft.hlsl 热重载不生效。
    // ensureShaders 自带 gen 快路径, 稳态每帧仅一次整数比较。
    if (!ensureShaders()) return false;
    if (s_specTex[0] && s_cb) return true;
    if (!s_cb) {
        D3D11_BUFFER_DESC bd = {};
        bd.ByteWidth = 256;
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(g_dx11.device->CreateBuffer(&bd, nullptr, &s_cb))) {
            dbgPrint("[oceanfft] CB CreateBuffer FAIL\n");
            return false;
        }
    }
    if (!s_specTex[0]) {
        int stages = 0;
        { int n = kMapSize; while (n > 1) { n >>= 1; stages++; } }
        bool ok =
            createTexArray(DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 0, &s_specTex[0],
                           &s_specSrv[0], &s_specUav[0]) &&
            createTexArray(DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 0, &s_specTex[1],
                           &s_specSrv[1], &s_specUav[1]) &&
            createTexArray(DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 0, &s_specTgtTex,
                           &s_specTgtSrv, &s_specTgtUav) &&
            createBuffer((UINT)(stages * kMapSize) * 16,
                          D3D11_BIND_SHADER_RESOURCE |
                              D3D11_BIND_UNORDERED_ACCESS,
                          0, 16, &s_butterflyBuf, &s_butterflySrv,
                          &s_butterflyUav) &&
            // N²·4谱·2半·C 个 float2 (8B)
            createBuffer(
                (UINT64)kMapSize * kMapSize * 4 * 2 * kCascades * 8,
                D3D11_BIND_UNORDERED_ACCESS, 0, 8, &s_fftBuf, nullptr,
                &s_fftUav) &&
            createTexArray(DXGI_FORMAT_R16G16B16A16_FLOAT, 1, 1, &s_dispTex,
                           &s_dispSrv, &s_dispUav) &&
            createTexArray(DXGI_FORMAT_R16G16B16A16_FLOAT, 1, 1, &s_normTex,
                           &s_normSrv, &s_normUav) &&
            createBuffer((UINT64)kMapSize * kMapSize * kCascades * 4,
                          D3D11_BIND_UNORDERED_ACCESS, 0, 4, &s_foamBuf,
                          nullptr, &s_foamUav);
        if (!ok) {
            releaseResources();
            return false;   // 下一帧从头干净重试
        }
    }
    return true;
}

void dispatchButterfly() {
    g_dx11.context->CSSetShader(s_butterfly.cs, nullptr, 0);
    ID3D11UnorderedAccessView* uav = s_butterflyUav;
    g_dx11.context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
    FftCB cb = {};
    cb.q[0].x = (float)kMapSize;
    setCB(&cb);
    int stages = 0;
    { int n = kMapSize; while (n > 1) { n >>= 1; stages++; } }
    g_dx11.context->Dispatch(kMapSize / 128, stages, 1);
    clearCsBindings();
    s_butterflyDone = true;
}

void updateCascade(int c, float dtStep) {
    Cascade& C = s_c[c];
    // ① 谱重算 (参数变化) → 目标谱
    if (C.dirty) {
        g_dx11.context->CSSetShader(s_spectrum.cs, nullptr, 0);
        ID3D11UnorderedAccessView* uav = s_specTgtUav;
        g_dx11.context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
        FftCB cb = {};
        cb.q[0] = F4((float)kSeeds[c].x, (float)kSeeds[c].y, C.tile, C.tile);
        cb.q[1] = F4(C.alpha, C.wp, C.windSpeed, C.angle);
        cb.q[2] = F4(kDepth, kSwell, 1.0f, kSpread);   // detail=1 (FFT谱自带高频)
        cb.q[3] = F4((float)c, (float)kMapSize, 0, 0);
        setCB(&cb);
        g_dx11.context->Dispatch(kMapSize / 16, kMapSize / 16, 1);
        clearCsBindings();
        s_c[c].dirty = false;
        // 演化中不重置步数: 连续 lerp 追赶新目标, 参数快速变化时波面更平滑
        if (s_c[c].evolveLeft <= 0)
            s_c[c].evolveLeft = kEvolveSteps;
        // 层首谱: cur 直拷 target (未初始化显存垃圾 lerp 会进 FFT)。
        // CopySubresourceRegion 只拷本 cascade 层 (mip0, slice=c)
        if (!C.specInit) {
            g_dx11.context->CopySubresourceRegion(s_specTex[0], (UINT)c,
                                                  0, 0, 0, s_specTgtTex,
                                                  (UINT)c, nullptr);
            g_dx11.context->CopySubresourceRegion(s_specTex[1], (UINT)c,
                                                  0, 0, 0, s_specTgtTex,
                                                  (UINT)c, nullptr);
            s_c[c].evolveLeft = 0;
            s_c[c].specInit = true;
            s_c[c].specRead = 0;   // 两份同谱, 读侧归零
        }
    }
    // ①b 谱平滑演化: cur ← lerp(cur, target) 指数趋近。
    // seed 固定 → 相位结构不变, 波面连续变形; 替代旧版 time 重置的整幅跳变
    if (C.evolveLeft > 0) {
        // #2409 per-cascade 翻转 (修复: 全局翻转被另一级联抵消 → 链断裂)
        int w = 1 - C.specRead;
        g_dx11.context->CSSetShader(s_evolve.cs, nullptr, 0);
        ID3D11ShaderResourceView* srvs[2] = { s_specSrv[C.specRead],
                                              s_specTgtSrv };
        g_dx11.context->CSSetShaderResources(0, 2, srvs);
        ID3D11UnorderedAccessView* uav = s_specUav[w];
        g_dx11.context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
        FftCB cb = {};
        cb.q[0] = F4((float)c, 0, 0, 0);
        setCB(&cb);
        g_dx11.context->Dispatch(kMapSize / 16, kMapSize / 16, 1);
        clearCsBindings();
        C.specRead = w;
        --C.evolveLeft;
    }
    // ② 时间调制 → fftBuffer 前半
    {
        g_dx11.context->CSSetShader(s_modulate.cs, nullptr, 0);
        ID3D11ShaderResourceView* srv = s_specSrv[C.specRead];  // #2409 per-cascade
        g_dx11.context->CSSetShaderResources(0, 1, &srv);
        ID3D11UnorderedAccessView* uav = s_fftUav;
        g_dx11.context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
        FftCB cb = {};
        cb.q[0] = F4(C.tile, C.tile, kDepth, C.time);
        cb.q[1] = F4((float)c, (float)kMapSize, 0, 0);
        setCB(&cb);
        g_dx11.context->Dispatch(kMapSize / 16, kMapSize / 16, 1);
        clearCsBindings();
    }
    // ③④ 行 FFT → 转置 → 列 FFT
    {
        FftCB cb = {};
        cb.q[0] = F4((float)c, (float)kMapSize, 0, 0);
        ID3D11ShaderResourceView* bsrv = s_butterflySrv;
        ID3D11UnorderedAccessView* fuav = s_fftUav;
        g_dx11.context->CSSetShaderResources(0, 1, &bsrv);
        g_dx11.context->CSSetUnorderedAccessViews(0, 1, &fuav, nullptr);
        setCB(&cb);
        g_dx11.context->CSSetShader(s_fft.cs, nullptr, 0);
        g_dx11.context->Dispatch(1, kMapSize, 4);
        g_dx11.context->CSSetShader(s_transpose.cs, nullptr, 0);
        g_dx11.context->Dispatch(kMapSize / 32, kMapSize / 32, 4);
        g_dx11.context->CSSetShader(s_fft.cs, nullptr, 0);
        g_dx11.context->Dispatch(1, kMapSize, 4);
        clearCsBindings();
    }
    // ⑤ 拆包: 位移/法线/泡沫 (泡沫率 = dt·Godot公式)
    {
        g_dx11.context->CSSetShader(s_unpack.cs, nullptr, 0);
        ID3D11UnorderedAccessView* uavs[4] = { s_fftUav, s_dispUav, s_normUav,
                                               s_foamUav };
        g_dx11.context->CSSetUnorderedAccessViews(0, 4, uavs, nullptr);
        FftCB cb = {};
        float foamGrow = dtStep * C.foamAmount * 7.5f;
        float foamDecay = dtStep * (std::max)(0.5f, 10.0f - C.foamAmount) * 1.15f;
        cb.q[0] = F4((float)c, (float)kMapSize, C.whitecap, 0);
        cb.q[1] = F4(foamGrow, foamDecay, 0, 0);
        setCB(&cb);
        // numthreads(16,16,2): z=0 写位移图, z=1 写法线+泡沫 — dispatch z 组数=1!
        // (Godot wave_generator.gd:49 z=1组×numthreads z=2=2个z线程;
        //  z=2组→4个z线程: tile4[4..7]越界写LDS别名污染tile4[0..3] +
        //  cascade1读layer6/7越界→NaN写进norm/disp + foamBuf竞态)
        g_dx11.context->Dispatch(kMapSize / 16, kMapSize / 16, 1);
        clearCsBindings();
        if (!s_unpackedOnce) {
            s_unpackedOnce = true;
            dbgPrint("[oceanfft] READY N=%d cascades=%d\n", kMapSize,
                     kCascades);
        }
    }
}

} // namespace

// JONSWAP α / 峰频 (GodotOceanWaves wave_generator.gd 同源), F=米
float jonswapAlpha(float u, float fetchM) {
    return 0.076f * powf(u * u / (fetchM * kG), 0.22f);
}
float jonswapPeakOmega(float u, float fetchM) {
    return 22.0f * powf(kG * kG / (u * fetchM), 1.0f / 3.0f);
}

// 场σ标定 — 复刻 cs_ocean_fft getSpectrumAmp 全链的"本种子长时平均σ"。
// h0(k) = g(hashU2(id+seed)) · sqrt(2·s·d(θ)·lp·wNorm)  (Box-Muller);
// h(k,t) = h0(k)e^{iωt} + conj(h0(-k))e^{-iωt}  (h0(-k) 独立随机数);
// σ²(t)=Σ|h(k,t)|² 随 t 呼吸 (窄带谱峰环仅数 bin → ±10% 群性, 物理正确);
// 长时平均 σ² = 2·Σ_k m_k·|g_k|²  (交叉项时均→0, |g|²=-2·ln(u0))。
// 与 GPU 全链仿真 (hash 逐位+BM+无归一化IFFT) 对照:
//   sim 0.62729 vs grid_export 实测 0.62706 (+0.04%); 长时 0.64342 =
//   600s 时序均值 0.64306 (0.06%)。实测 1.6ms/次 — 仅参数变化时调用。
static float calcFieldSigma(float tile, float alpha, float wp, float wind,
                            float angle, uint32_t seedX, uint32_t seedY,
                            bool c0Lp) {
    const int N = kMapSize;
    const float dk = 2.0f * (float)kPi / tile;
    const float kCut = 2.0f * (float)kPi / 2.0f;
    const float lnG = 1.19392f;               // ln(3.3)
    const float sqDH = sqrtf(kDepth / kG);
    // ω窗 [wp/6, 8wp]: 种子σ口径实测损耗 c0 +0.00%/c1 −0.03% (旧窄窗
    // [wp/2.2, 3wp] 漏掉 w>3wp 尾巴 c1 −1.58% var — w^-5 谱在多 bin 上积累)
    const float wLo = wp / 6.0f, wHi = wp * 8.0f;
    const float dirMix = 1.0f - kSpread;      // lerp(1/2π, hasselmann, dirMix)
    double var = 0.0;
    for (int j = 0; j < N; ++j) {
        const float kz = ((float)j - N * 0.5f) * dk;
        const float kz2 = kz * kz;
        const uint32_t Y = (uint32_t)j + seedY;
        for (int i = 0; i < N; ++i) {
            const float kx = ((float)i - N * 0.5f) * dk;
            const float k = sqrtf(kx * kx + kz2) + 1e-6f;
            const float a = k * kDepth;
            float th = tanhf(a);
            if (th > 0.99999997f) th = 0.99999997f;   // tanhSat 饱和
            const float w = sqrtf(kG * k * th);
            if (w < wLo || w > wHi) continue;
            const float wm = (std::max)(w, 1e-4f);
            // ── tmaSpectrum(w, wp, alpha) — γ^r 用 exp(r·lnγ) ──
            const float sig = (w <= wp) ? 0.07f : 0.09f;
            const float dw0 = w - wp;
            const float r = expf(-dw0 * dw0 / (2.0f * sig * sig * wp * wp));
            const float w2 = wm * wm, w4 = w2 * w2;
            const float q = wp / wm, q2 = q * q;
            const float js = alpha * kG * kG / w4 / wm
                           * expf(-1.25f * q2 * q2) * expf(r * lnG);
            const float whf = (std::min)(w * sqDH, 2.0f);
            const float kita = (whf <= 1.0f)
                ? 0.5f * whf * whf
                : 1.0f - 0.5f * (2.0f - whf) * (2.0f - whf);
            const float s = js * kita;
            float lp = 1.0f;
            if (c0Lp) {
                const float kr = k / kCut, kr2 = kr * kr;
                lp = expf(-kr2 * kr2);
            }
            // ── 方向扩展 d(θ) = hasselmannSpread × lp (shader 同式) ──
            const float p = w / wp, pr = fabsf(p) + 1e-6f;
            const float sd = (w <= wp)
                ? 6.97f * powf(pr, 4.06f)
                : 9.77f * powf(pr, -2.33f - 1.45f * (wind * wp / kG - 1.17f));
            const float sXi = 16.0f * tanhf((std::min)(wp / wm, 9.0f))
                            * kSwell * kSwell;
            const float st = (std::max)(sd + sXi, 0.0f);
            const float sa = sqrtf(st);
            const float lhn = (st < 0.4f)
                ? 0.5f / kPi + st * (0.220636f + st * (-0.109f + st * 0.090f))
                : (1.0f / sqrtf(kPi)) * (sa * 0.5f + 0.0625f / sa);
            const float ch = fabsf(cosf((atan2f(kx, kz) - angle) * 0.5f));
            const float d = (kSpread * (0.5f / kPi) + dirMix * lhn
                             * powf(ch, 2.0f * st)) * lp;
            // ── wNorm=dω/dk/k·dk²; m=2·s·d·wNorm → 长时平均贡献 2·m·|g|² ──
            const float dwk = 0.5f * kG * (th + a * (1.0f - th * th)) / wm;
            const float m = 2.0f * s * d * (dwk / k * dk * dk);
            if (m <= 0.0f) continue;
            // hashU2((id+seed)) 逐位复刻: |g|² = -2·ln(u0)
            const uint32_t X = (uint32_t)i + seedX;
            uint32_t h32 = Y + 374761393u + X * 3266489917u;
            h32 = 2246822519u * (h32 ^ (h32 >> 15));
            h32 = 3266489917u * (h32 ^ (h32 >> 13));
            const uint32_t n = h32 ^ (h32 >> 16);
            const float u0 = (float)((n >> 1) & 0x7FFFFFFFu) / 2147483647.0f;
            var += 2.0 * (double)m * (-2.0 * (double)logf((std::max)(u0, 1e-9f)));
        }
    }
    return sqrtf((float)var);
}

void frameUpdate(bool enabled) {
    if (!enabled) return;
    if (!g_dx11.device || !g_dx11.context) return;
    if (!ensureResources()) return;

    // 参数派生 (fcc UI → 级联谱参数)
    const weather::Params& p = weather::params();
    const weather::State& st = weather::state();
    // #2293 风主令: 主波涌向 = 水流方向 flowDir (0°=+Z画面深处 90°=+X右,
    // 与旧云风向 atan2(x,z) 同语义); 云风仅供谱能量 (JONSWAP 风速)。
    // 谱端 |cos((θ-angle)/2)| 周期 2π → [0,2π) 值域直接可用
    float ang = p.flowDir * 3.14159265f / 180.0f;
    float wl = sqrtf(st.cloudWindX * st.cloudWindX + st.cloudWindZ * st.cloudWindZ);
    // 静风 (<0.5m/s): 谱能量兜底 6m/s (波向恒由 flowDir 定义, 无旧零向量
    // atan2 ±π 乱跳问题)
    if (wl <= 0.5f) wl = 6.0f;
    wl = (std::min)(wl, 28.0f);

    static double s_lastT = -1.0;
    double now = platformGetTime();
    float dt = (float)(now - (s_lastT > 0 ? s_lastT : now));
    s_lastT = now;
    if (dt < 0.0f || dt > 0.5f) dt = 0.016f;

    float c0DispS = 0.85f;   // c1 细节级联取 c0 的 dispS ×0.353
    for (int c = 0; c < kCascades; ++c) {
        Cascade& C = s_c[c];
        // 级联0: 谱峰=waveLength (UI语义), tile 2.2× 容纳峰+长波尾巴;
        //         谱生成端加 2m 低通 (cs fft) — 短于 2m 的细节带全归级联1
        // #2215 级联1 恒比例 0.28 (tile1=tile0×0.28): ①频谱连续覆盖 —
        //         旧恒 4m 在主波长拉大时 4m~tile0 间出现谱洞(中尺度波缺
        //         失); ②两级联周期非公度错开 — 同向网格对齐叠加=平铺
        //         棋盘感 (风主 #10341 实锤), 恒比例 3.6:1≈参考 88/57/16
        //         的 57/16 比例, 网格永不对齐; ③细节总量仍由 normScale
        //         (waveDetail) 独立控制。默认主波 8m 时 tile1≈4.9m 与旧
        //         4m 观感连续。
        float peakLen = (std::max)(p.waveLength, 4.0f);
        float tile = (c == 0) ? peakLen * 2.2f : peakLen * 2.2f * 0.28f;
        float wind = (c == 0) ? wl : (std::min)(wl * 1.4f, 34.0f);
        // auto-fetch: 把 JONSWAP 峰放进 tile (k_p=2π/peakLen; ω_p=深水色散)。
        // 系数 266700 → fetch≈550km (Godot 默认域, α≈0.008): 旧 10648 反推
        // fetch≈22km → α=0.017 (2.5× 能量密度), 26m 峰波长带内高能 → 波陡
        // Jacobian 全域折叠 (J<0.5 遍地) → 白帽泡沫饱和铺满全水面 (实测)
        float kp = 2.0f * kPi / peakLen;
        float wp = sqrtf(kG * kp * tanhf(kp * kDepth));
        float fetch = 266700.0f * kG * kG / (std::max)(wind * wp * wp * wp, 1e-3f);
        float alpha = jonswapAlpha(wind, fetch);
        float foamAmtG = (c == 0)
            ? (std::min)((std::max)(p.foamAmount, 0.0f) * 4.0f, 10.0f)
            // #2215 细节级联起沫 (对齐参考 main.tscn cascade2 foam=3):
            // 浪尖细碎白沫主力 — 级联1 细波折叠只在最陡处 (whitecap 0.75
            // 高门槛) = 浪尖细节; #9766 删除时级联1=52m 中尺度波折叠散布
            // 全水面雪花斑, 现为 0.28×tile 细波语义已变。
            // 量级 0.35×: 泡沫量拉满(foamAmtG=8)时细节沫=2.8 ≈ 参考 3.0。
            : (std::min)((std::max)(p.foamAmount, 0.0f) * 4.0f, 10.0f) * 0.35f;
        // 参数变化 → 谱重算 (幅度/泡沫类只影响 modulate/unpack, 不触发)。
        // ε比较: 云风矢量在静风时抖动 (日志 wind=±0.0001) → ang 每帧跳变,
        // 精确比较会每帧重谱+GPU 满载 (实测 fps 100-300)。
        // time 不重置: 谱经 EVOLVE 平滑演化 (相位结构不变), time 连续
        // → 波面连续变形; 旧版 time=120+πc 重置会让拖动滑条时波面冻结
        // + 松手整幅换波 (跳变)
        auto eps = [](float a, float b, float e) { return fabsf(a - b) <= e; };
        bool paramChg = !eps(tile, C.tile, tile * 0.005f) ||
                        !eps(wind, C.windSpeed, wind * 0.02f + 0.05f) ||
                        !eps(ang, C.angle, 0.03f) ||
                        !eps(alpha, C.alpha, alpha * 0.02f + 1e-5f) ||
                        !eps(wp, C.wp, wp * 0.005f);
        if (paramChg) C.dirty = true;
        // #2218 dispScale 归一化: 几何有效波高 Hs=4σ=waveHeight (滑条语义)。
        // 纹理谱幅度由风/fetch/λ 决定与 wh 无关 — 旧 wh×0.85 固定系数使
        // 实际波高漂移 (λ20/风25 旧实测 Hs=10.7m, 风主 #10436/#10437 实锤)。
        // σF=本种子长时平均σ (calcFieldSigma 全链复刻, ~1ms, 仅参数变化时
        // 重算 — 拖波高滑条只线性缩放不触发); dispS 标定场到 4σ=wh:
        // 长时平均 Hs=wh 精确, 瞬时 ±7% 窄带群性呼吸 (物理正确)。
        // c1 保持 c0×0.353 (原 0.30/0.85 细节比例)。
        float dispS;
        if (c == 0) {
            if (paramChg || C.sigmaF <= 1e-4f)
                C.sigmaF = calcFieldSigma(tile, alpha, wp, wind, ang,
                                          (uint32_t)kSeeds[0].x,
                                          (uint32_t)kSeeds[0].y, true);
            dispS = (std::max)(p.waveHeight, 0.05f) * 0.25f
                  / (std::max)(C.sigmaF, 1e-3f);
        } else {
            dispS = c0DispS * (0.30f / 0.85f);
        }
        // #10150 风主令: 级联0(主波) 法线增益随波高同步 — FFT 谱能量由
        // 风速/fetch 决定 (与 waveHeight 无关), 旧恒 1.0 → 波高0时位移平坦
        // 但主波光影照常汹涌 ("平静水面仍有明显波浪"根因); 归一锚点
        // 0.45m=旧观感 (slopeGain 2.4 配套)。
        // 级联1(细节波) 独立由 waveDetail 控制 (不乘波高 — 波高0+细节2
        // 仍有细碎波纹, 波高0+细节0 全平静): 法线=光影细节, 位移幅度
        // 仍随波高 (细节波不改变水面起伏量级)。
        // #2218: normS 与 dispS 同比例 (normS=dispS/0.3825, 0.3825=0.85×0.45
        // 旧锚) — 位移归一化后法线增益同步缩放, 保持几何坡度/光影一致。
        float normS = (c == 0)
            ? dispS / 0.3825f
            : (std::min)((std::max)(p.waveDetail, 0.0f) * 0.6f, 1.2f);
        if (c == 0) c0DispS = dispS;
        C.tile = tile; C.windSpeed = wind; C.angle = ang;
        C.alpha = alpha; C.wp = wp;
        // 级联1 whitecap 0.75 高门槛: 4m 毛细波只在最陡折叠处起沫
        // (#2215 浪尖细节沫, 防全水面散布雪花斑)
        C.whitecap = (c == 0) ? 0.5f : 0.75f;
        C.foamAmount = foamAmtG;
        C.dispScale = dispS; C.normScale = normS;
        C.acc += dt;
    }

    if (!s_butterflyDone) dispatchButterfly();

    // 调度: 每帧同步更新全部级联, 不设频率上限 (#2218 果冻晃动根修·终)。
    // 旧三层问题逐个实锤: ①"每帧只更1个级联"→两级联交替相位错位; ②50Hz
    // tick 上限 → 本机 600~900fps 渲染下 12~18 帧平台期后单帧瞬跳 20ms
    // 相位 (λ17 峰波≈3.4cm/跳, 短波更大, 每秒 50 次) — 波峰线 50Hz 粘滑
    // 振荡 = "果冻样快速晃动", 且与位移链完全无关 (v2~v5 四次重写不变,
    // 时间采样问题); ③该伪影在 60fps 下不可见 (每帧本就有新内容), 高帧
    // 率下才爆发 — 与参考同机对比差异的根源。参考 water.gd L77:
    // updates_per_second==0 → 每帧更新 是其一等公民语义; fcc 抄 50Hz
    // 上限当默认 = 高帧率时间混叠。step=各自 acc (=dt, clamp 0.1s),
    // 两级联同步推进; GPU 成本 ~1ms/帧×2级联 (GPU Prof ocean≤1.3ms 有
    // 裕量); 泡沫 grow/decay 按 dtStep 累积, 总速率不变。
    for (int c = 0; c < kCascades; ++c) {
        float step = (std::min)(s_c[c].acc, 0.1f);
        if (step <= 0.0f) continue;
        s_c[c].time += step * p.waveSpeed;
        updateCascade(c, step);
        s_c[c].acc = 0.0f;
    }
    // 位移/法线图 mip 链: VS 按网格 cell 选 LOD (欠采样带不进几何),
    // PS 按像素足迹选 LOD (远场反走样)。RGBA16F + RT bind 可自动生成。
    if (s_unpackedOnce && s_dispSrv && s_normSrv) {
        // (#2550第五幕) Intel Gen9: 同批"CS-UAV写这两张纹理→GenerateMips"驱动内部
        // 竞态挂死(GPU watchdog TDR, 判别矩阵n≥16: 仅CS跳GM稳/仅GM跳CS稳/合跑必挂,
        // NVIDIA正确)。Flush断开CS与GM的命令缓冲相邻。
        if (dx11HasIntelAdapter()) g_dx11.context->Flush();
        g_dx11.context->GenerateMips(s_dispSrv);
        g_dx11.context->GenerateMips(s_normSrv);
    }
}

void* displacementSrv() { return s_dispSrv; }
void* normalSrv() { return s_normSrv; }
bool ready() { return s_unpackedOnce; }

CascadeInfo cascadeInfo(int i) {
    CascadeInfo ci;
    if (i < 0 || i >= kCascades) return ci;
    ci.uvScaleX = ci.uvScaleY = 1.0f / (std::max)(s_c[i].tile, 1e-3f);
    ci.dispScale = s_c[i].dispScale;
    ci.normScale = s_c[i].normScale;
    return ci;
}

// #2990 沫源注入派发 (主线程, ocean frame 每帧调; 数据=uv 域, bank 无关
// — texel 换算由 shader 内 MAP_SIZE 承担, 切 bank 注入点不漂移)。
// inj4=count×4 floats (u, v, σuv, str); count≤64 (staging 容量)。
void flushFoamInjections(const float* inj4, int count) {
    if (count <= 0) return;
    if (!g_dx11.device || !g_dx11.context) return;
    if (!s_foamInject.cs || !ensureResources()) return;
    if (!s_foamInjBuf) {
        D3D11_BUFFER_DESC bd = {};
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.ByteWidth = 64 * 16;
        bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
        bd.StructureByteStride = 16;
        if (FAILED(g_dx11.device->CreateBuffer(&bd, nullptr, &s_foamInjBuf)))
            return;
        D3D11_SHADER_RESOURCE_VIEW_DESC rv = {};
        rv.Format = DXGI_FORMAT_UNKNOWN;
        rv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        rv.Buffer.FirstElement = 0;
        rv.Buffer.NumElements = 64;
        if (FAILED(g_dx11.device->CreateShaderResourceView(
                s_foamInjBuf, &rv, &s_foamInjSrv))) {
            SAFE_RELEASE(s_foamInjBuf);
            return;
        }
    }
    D3D11_MAPPED_SUBRESOURCE mr = {};
    if (FAILED(g_dx11.context->Map(s_foamInjBuf, 0, D3D11_MAP_WRITE_DISCARD,
                                   0, &mr)))
        return;
    memcpy(mr.pData, inj4, (size_t)count * 16);
    if (count < 64)   // 清余量防上帧残留事件污染
        memset((char*)mr.pData + (size_t)count * 16, 0,
               (size_t)(64 - count) * 16);
    g_dx11.context->Unmap(s_foamInjBuf, 0);
    g_dx11.context->CSSetShader(s_foamInject.cs, nullptr, 0);
    ID3D11ShaderResourceView* srv = s_foamInjSrv;
    g_dx11.context->CSSetShaderResources(0, 1, &srv);
    ID3D11UnorderedAccessView* uav = s_foamUav;
    g_dx11.context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
    FftCB cb = {};
    cb.q[0] = F4((float)count, 0.0f, 0.0f, 0.0f);   // 级联0 (细节层)
    setCB(&cb);
    g_dx11.context->Dispatch((count + 63) / 64, 1, 1);
    clearCsBindings();
}

// ---- #2218 调试导出 ----
int debugMapSize() { return kMapSize; }
int debugCascadeCount() { return kCascades; }
float debugDepth() { return kDepth; }
void cascadeDebug(int i, CascadeDebug& out) {
    out = {};
    if (i < 0 || i >= kCascades) return;
    const Cascade& C = s_c[i];
    out.tile = C.tile; out.windSpeed = C.windSpeed; out.angle = C.angle;
    out.alpha = C.alpha; out.wp = C.wp;
    out.whitecap = C.whitecap; out.foamAmount = C.foamAmount;
    out.dispScale = C.dispScale; out.normScale = C.normScale;
    out.time = C.time; out.acc = C.acc; out.dirty = C.dirty;
}

// half(float16) → float 标准位变换 (RGBA16F 回读解码)
static float halfToFloat(uint16_t h) {
    uint32_t sign = (uint32_t)(h >> 15) & 1u;
    uint32_t exp = (uint32_t)(h >> 10) & 0x1Fu;
    uint32_t man = (uint32_t)h & 0x3FFu;
    uint32_t bits;
    if (exp == 0) {
        if (man == 0) {
            bits = sign << 31;                       // ±0
        } else {                                     // 次正规数 → 规格化
            int e = 0;
            while (!(man & 0x400u)) { man <<= 1; e++; }
            man &= 0x3FFu;
            uint32_t fe = (uint32_t)(127 - 15 + 1 - e);
            bits = (sign << 31) | (fe << 23) | (man << 13);
        }
    } else if (exp == 0x1Fu) {
        bits = (sign << 31) | 0x7F800000u | (man << 13);   // inf/NaN
    } else {
        bits = (sign << 31) | ((exp - 15 + 127) << 23) | (man << 13);
    }
    float f;
    memcpy(&f, &bits, 4);
    return f;
}

// 纹理数组(2切片 RGBA16F)整资源回读; 输出 float[N*N*4*C] (z外层)
static bool readbackTexArray(ID3D11Texture2D* tex, int slices,
                             std::vector<float>& outFloat) {
    if (!tex || !g_dx11.device || !g_dx11.context) return false;
    D3D11_TEXTURE2D_DESC td;
    tex->GetDesc(&td);
    D3D11_TEXTURE2D_DESC sd = td;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    sd.MiscFlags = 0;
    ID3D11Texture2D* staging = nullptr;
    if (FAILED(g_dx11.device->CreateTexture2D(&sd, nullptr, &staging)) || !staging)
        return false;
    g_dx11.context->CopyResource(staging, tex);
    const int N = (int)td.Width;
    outFloat.resize((size_t)N * N * 4 * slices);
    bool ok = true;
    for (int s = 0; s < slices && ok; ++s) {
        D3D11_MAPPED_SUBRESOURCE m = {};
        UINT sub = D3D11CalcSubresource(0, (UINT)s, td.MipLevels);
        if (SUCCEEDED(g_dx11.context->Map(staging, sub, D3D11_MAP_READ, 0, &m))) {
            const uint16_t* row = (const uint16_t*)m.pData;
            const size_t rowHalfs = (size_t)N * 4;
            for (int y = 0; y < N; ++y) {
                const uint16_t* src = row + (size_t)y * (m.RowPitch / 2);
                float* dst = &outFloat[((size_t)s * N + y) * N * 4];
                for (size_t x = 0; x < rowHalfs; ++x) dst[x] = halfToFloat(src[x]);
            }
            g_dx11.context->Unmap(staging, sub);
        } else {
            ok = false;
        }
    }
    staging->Release();
    return ok;
}

bool readbackFields(std::vector<float>& disp, std::vector<float>& norm) {
    if (!ready() || !s_dispTex || !s_normTex) return false;
    disp.clear(); norm.clear();
    if (!readbackTexArray(s_dispTex, kCascades, disp)) return false;
    return readbackTexArray(s_normTex, kCascades, norm);
}

// #2409 谱纹理回读 (R32G32B32A32, float32 直拷)。
// which: 0=cur[s_c[0].specRead] (级联0 modulate 实际采样), 1=tgt。
// 输出 float[N*N*4] (slice 0 层)。
bool readbackSpectrumF32(int which, std::vector<float>& out) {
    ID3D11Texture2D* tex =
        (which == 1) ? s_specTgtTex : s_specTex[s_c[0].specRead];
    if (!tex || !g_dx11.device || !g_dx11.context) return false;
    D3D11_TEXTURE2D_DESC td;
    tex->GetDesc(&td);
    D3D11_TEXTURE2D_DESC sd = td;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    sd.MiscFlags = 0;
    sd.ArraySize = 1;
    ID3D11Texture2D* staging = nullptr;
    if (FAILED(g_dx11.device->CreateTexture2D(&sd, nullptr, &staging)) ||
        !staging)
        return false;
    // 只拷 slice 0 (级联0 主波)
    D3D11_BOX box = {0, 0, 0, td.Width, td.Height, 1};
    g_dx11.context->CopySubresourceRegion(staging, 0, 0, 0, 0, tex, 0, &box);
    const int N = (int)td.Width;
    out.resize((size_t)N * N * 4);
    bool ok = false;
    D3D11_MAPPED_SUBRESOURCE m = {};
    if (SUCCEEDED(g_dx11.context->Map(staging, 0, D3D11_MAP_READ, 0, &m))) {
        const size_t rowF = (size_t)N * 4;
        for (int y = 0; y < N; ++y)
            memcpy(&out[(size_t)y * rowF], (const char*)m.pData + (size_t)y * m.RowPitch,
                   rowF * sizeof(float));
        g_dx11.context->Unmap(staging, 0);
        ok = true;
    }
    staging->Release();
    return ok;
}

// #2218 burst: 位移图 mip 范围回读 — staging 整资源拷贝后逐 (mip,slice) Map
bool readbackDispMips(int mip0, int mip1, std::vector<float>& out,
                      int& mapSize) {
    out.clear();
    if (!ready() || !s_dispTex || !g_dx11.device || !g_dx11.context)
        return false;
    D3D11_TEXTURE2D_DESC td;
    s_dispTex->GetDesc(&td);
    if (mip0 < 0 || mip1 < mip0 || mip1 >= (int)td.MipLevels) return false;
    mapSize = (int)(td.Width >> mip0);
    D3D11_TEXTURE2D_DESC sd = td;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    sd.MiscFlags = 0;
    ID3D11Texture2D* staging = nullptr;
    if (FAILED(g_dx11.device->CreateTexture2D(&sd, nullptr, &staging)) || !staging)
        return false;
    g_dx11.context->CopyResource(staging, s_dispTex);
    // 尺寸预算: 每级联 Σ (N>>m)² ·4ch
    size_t total = 0;
    for (int m = mip0; m <= mip1; ++m) {
        size_t w = (size_t)td.Width >> m;
        total += w * w * 4 * td.ArraySize;
    }
    out.resize(total);
    float* dst = out.data();
    bool ok = true;
    for (UINT s = 0; s < td.ArraySize && ok; ++s) {
        for (int m = mip0; m <= mip1 && ok; ++m) {
            UINT sub = D3D11CalcSubresource((UINT)m, s, td.MipLevels);
            D3D11_MAPPED_SUBRESOURCE mp = {};
            if (SUCCEEDED(g_dx11.context->Map(staging, sub, D3D11_MAP_READ,
                                              0, &mp))) {
                const int w = (int)td.Width >> m;
                const uint16_t* base = (const uint16_t*)mp.pData;
                for (int y = 0; y < w; ++y) {
                    const uint16_t* src = base + (size_t)y * (mp.RowPitch / 2);
                    float* d = dst + (size_t)y * w * 4;
                    for (int x = 0; x < w * 4; ++x) d[x] = halfToFloat(src[x]);
                }
                dst += (size_t)w * w * 4;
                g_dx11.context->Unmap(staging, sub);
            } else {
                ok = false;
            }
        }
    }
    staging->Release();
    return ok;
}

void shutdown() {
    SAFE_RELEASE(s_spectrum.cs); SAFE_RELEASE(s_modulate.cs);
    SAFE_RELEASE(s_butterfly.cs); SAFE_RELEASE(s_fft.cs);
    SAFE_RELEASE(s_transpose.cs); SAFE_RELEASE(s_unpack.cs);
    SAFE_RELEASE(s_evolve.cs); SAFE_RELEASE(s_foamInject.cs);
    s_shaderGen = -1;
    SAFE_RELEASE(s_cb);
    for (int i = 0; i < 2; ++i) {
        SAFE_RELEASE(s_specSrv[i]); SAFE_RELEASE(s_specUav[i]);
        SAFE_RELEASE(s_specTex[i]);
    }
    SAFE_RELEASE(s_specTgtSrv); SAFE_RELEASE(s_specTgtUav);
    SAFE_RELEASE(s_specTgtTex);
    SAFE_RELEASE(s_butterflySrv); SAFE_RELEASE(s_butterflyUav);
    SAFE_RELEASE(s_butterflyBuf);
    SAFE_RELEASE(s_fftUav); SAFE_RELEASE(s_fftBuf);
    SAFE_RELEASE(s_dispSrv); SAFE_RELEASE(s_dispUav); SAFE_RELEASE(s_dispTex);
    SAFE_RELEASE(s_normSrv); SAFE_RELEASE(s_normUav); SAFE_RELEASE(s_normTex);
    SAFE_RELEASE(s_foamUav); SAFE_RELEASE(s_foamBuf);
    SAFE_RELEASE(s_foamInjSrv); SAFE_RELEASE(s_foamInjBuf);
    s_butterflyDone = false;
    s_unpackedOnce = false;
    for (auto& c : s_c) {
        c.acc = 0; c.dirty = true; c.time = 120.0f;
        c.evolveLeft = 0; c.specInit = false;
        c.specRead = 0;
    }
}

// ---- 资源热重载: 后台编译 + 主线程换装 (#10138) ----
static std::atomic<bool> s_bgInflight{false};
static int s_bgTriedGen = -1;

bool tryBeginBgCompile() {
    bool idle = false;
    return s_bgInflight.compare_exchange_strong(idle, true);
}
void endBgCompile() { s_bgInflight.store(false); }

// ShaderBuild::release() 由宿主 facade 定义一次 (双实例包含下此处定义
// 会重定义; blob 字段结构同源, 释放逻辑与字段一一对应)

// 任意线程: 纯 D3DCompile 产 blob (零设备调用, #2180 崩溃根修推广 —
// 设备 Create* 与主线程 Present 并发在 NVIDIA 驱动有崩溃路径);
// 源码 getSourceCopy 锁内拷贝。失败保留旧 CS。
// (#2349) 7条并行编译(同源不同PASS前缀; 原逐条串行)。
bool compileShadersBg(ShaderBuild& b) {
    std::string src;
    if (!shaderMgr::getSourceCopy("hlsl/ocean/cs_ocean_fft.hlsl", "oceanfft",
                                  src)) {
        dbgPrint("[oceanfft] 热重载bg: CS 源文件缺失\n");
        return false;
    }
    auto prefixed = [&](const char* passDefine) {
        char buf[64];
        snprintf(buf, sizeof(buf), "#define %s\n#define MAP_SIZE %d\n",
                 passDefine, kMapSize);
        return buf + src;
    };
    struct Ent { const char* pass; ID3DBlob** out; };
    Ent ents[] = {
        {"PASS_SPECTRUM", &b.spectrum}, {"PASS_MODULATE", &b.modulate},
        {"PASS_BUTTERFLY", &b.butterfly}, {"PASS_FFT", &b.fft},
        {"PASS_TRANSPOSE", &b.transpose}, {"PASS_UNPACK", &b.unpack},
        {"PASS_EVOLVE", &b.evolve}, {"PASS_FOAM_INJECT", &b.foamInject},
    };
    std::vector<Dx11ShTask> tasks;
    std::vector<ID3DBlob**> dst;
    tasks.reserve(8);
    dst.reserve(8);
    for (auto& e : ents) {
        Dx11ShTask t;
        t.src = prefixed(e.pass);
        t.entry = "main"; t.target = "cs_5_0"; t.flags = 0;
        dst.push_back(e.out);
        tasks.push_back(std::move(t));
    }
    std::vector<ID3DBlob*> blobs;
    if (!dx11CompileShadersParallel(tasks, blobs)) {
        for (auto* p : blobs) if (p) p->Release();
        b.release();
        dbgPrint("[oceanfft] 热重载bg: CS 编译失败, 保留旧shader\n");
        return false;
    }
    for (size_t i = 0; i < tasks.size(); i++) *dst[i] = blobs[i];
    return true;
}

// 主线程: blob → CS 对象 + 换装 (全部 Create 成功才替换; 失败自清保留旧)
void adoptShaders(ShaderBuild& b) {
    if (!g_dx11.device || !b.spectrum || !b.modulate || !b.butterfly ||
        !b.fft || !b.transpose || !b.unpack || !b.evolve || !b.foamInject) {
        b.release();
        return;
    }
    auto mkCs = [](ID3DBlob* blob) -> ID3D11ComputeShader* {
        ID3D11ComputeShader* cs = nullptr;
        if (FAILED(g_dx11.device->CreateComputeShader(blob->GetBufferPointer(),
                                                      blob->GetBufferSize(),
                                                      nullptr, &cs)) || !cs)
            return nullptr;
        return cs;
    };
    ID3D11ComputeShader* nSpec = mkCs(b.spectrum);
    ID3D11ComputeShader* nMod = mkCs(b.modulate);
    ID3D11ComputeShader* nBfy = mkCs(b.butterfly);
    ID3D11ComputeShader* nFft = mkCs(b.fft);
    ID3D11ComputeShader* nTr = mkCs(b.transpose);
    ID3D11ComputeShader* nUn = mkCs(b.unpack);
    ID3D11ComputeShader* nEv = mkCs(b.evolve);
    ID3D11ComputeShader* nFoamInj = mkCs(b.foamInject);
    if (!nSpec || !nMod || !nBfy || !nFft || !nTr || !nUn || !nEv
        || !nFoamInj) {
        // 部分失败: 弃新留旧 (blob 已消费释放)
        if (nSpec) nSpec->Release();
        if (nMod) nMod->Release();
        if (nBfy) nBfy->Release();
        if (nFft) nFft->Release();
        if (nTr) nTr->Release();
        if (nUn) nUn->Release();
        if (nEv) nEv->Release();
        if (nFoamInj) nFoamInj->Release();
        b.release();
        dbgPrint("[oceanfft] 主线程 CS Create 失败, 保留旧shader\n");
        return;
    }
    SAFE_RELEASE(s_spectrum.cs); SAFE_RELEASE(s_modulate.cs);
    SAFE_RELEASE(s_butterfly.cs); SAFE_RELEASE(s_fft.cs);
    SAFE_RELEASE(s_transpose.cs); SAFE_RELEASE(s_unpack.cs);
    SAFE_RELEASE(s_evolve.cs);
    s_spectrum.cs = nSpec; s_modulate.cs = nMod;
    s_butterfly.cs = nBfy; s_fft.cs = nFft;
    s_transpose.cs = nTr; s_unpack.cs = nUn; s_evolve.cs = nEv;
    s_foamInject.cs = nFoamInj;
    b.release();
    s_shaderGen = (int)shaderMgr::version();
    s_butterflyDone = false;   // 着色器重建 → 蝴蝶表重算 (buffer 若还在也无害)
    dbgPrint("[oceanfft] 热重载: CS 重建成功\n");
}

// 首编后台派发: 主线程 ensureShaders 发现无可用 CS 时调用。
void kickBgCompile() {
    unsigned v = shaderMgr::version();
    if (s_bgTriedGen == (int)v) return;
    if (!tryBeginBgCompile()) return;
    s_bgTriedGen = (int)v;
    std::thread([] {
        auto b = std::make_shared<ShaderBuild>();
        // 显式限定: 参数 ShaderBuild (using 自 dx11oceanfft) 触发 ADL 会把
        // facade 的同名转发拉进候选集 → 二义
        bool ok = FFT_NS::compileShadersBg(*b);
        fcc::mainThreadPost([b, ok] {
            if (ok) FFT_NS::adoptShaders(*b);
            else b->release();
            endBgCompile();
        });
    }).detach();
}

// 安装期(--gen-shader-cache)预编译全部 7 个 CS 变体(#2126): 运行期
// compileShadersBg 冷编译 → 宏前缀串严格同构(同 FNV 键命中)。
// 仅 D3DCompile+落盘, 不创建设备/CS 对象。
// (#2424) 组内并行: 7 条宏变体任务(getSourceCopy 锁内拷贝)→并行编译
// (标签=源文件#PASS@bank)。
int precompileShaders() {
    std::string src;
    if (!shaderMgr::getSourceCopy("hlsl/ocean/cs_ocean_fft.hlsl", "oceanfft", src))
        return 0;
    static const char* const passes[] = {
        "PASS_SPECTRUM", "PASS_MODULATE", "PASS_BUTTERFLY", "PASS_FFT",
        "PASS_TRANSPOSE", "PASS_UNPACK", "PASS_EVOLVE", "PASS_FOAM_INJECT",
    };
    std::vector<Dx11ShTask> tasks;
    std::vector<std::string> labelStore;   // (#2424) 标签随任务列表存活
    tasks.reserve(8);
    labelStore.reserve(8);
    for (const char* p : passes) {
        char def[64];
        snprintf(def, sizeof(def), "#define %s\n#define MAP_SIZE %d\n", p,
                 kMapSize);
        Dx11ShTask t;
        t.src = def + src;
        t.entry = "main";
        t.target = "cs_5_0";
        char lb[96];
        snprintf(lb, sizeof(lb), "hlsl/ocean/cs_ocean_fft.hlsl#%s@%d", p,
                 kMapSize);
        labelStore.push_back(lb);
        t.label = labelStore.back().c_str();
        tasks.push_back(std::move(t));
    }
    return dx11PrecompileTasksParallel(tasks);
}

// ── #2281 I4c 双bank级联状态同步 (切档波形相位连续) ──
// 宿主 facade 在 512↔256 bank 切换时 export(旧)→import(新):
// 物理状态(模拟钟/参数/标定)延续, dirty=true 触发目标 bank 重写谱,
// evolve 从目标 bank 当前谱平滑趋近 (无整幅跳变)。
struct CascadeSync {
    float time, acc;
    float tile, windSpeed, angle;
    float alpha, wp;
    float dispScale, normScale, sigmaF;
    bool dirty;
    int evolveLeft;
};
void exportCascades(CascadeSync out[kCascades]) {
    for (int i = 0; i < kCascades; ++i) {
        const Cascade& C = s_c[i];
        out[i] = { C.time, C.acc, C.tile, C.windSpeed, C.angle,
                   C.alpha, C.wp, C.dispScale, C.normScale, C.sigmaF,
                   C.dirty, C.evolveLeft };
    }
}
void importCascades(const CascadeSync in[kCascades]) {
    for (int i = 0; i < kCascades; ++i) {
        Cascade& C = s_c[i];
        C.time = in[i].time; C.acc = in[i].acc;
        C.tile = in[i].tile; C.windSpeed = in[i].windSpeed;
        C.angle = in[i].angle;
        C.alpha = in[i].alpha; C.wp = in[i].wp;
        C.dispScale = in[i].dispScale; C.normScale = in[i].normScale;
        C.sigmaF = in[i].sigmaF;
        C.dirty = true;            // 目标 bank 重写谱 (分辨率不同, 谱域重采)
        C.evolveLeft = in[i].evolveLeft;
    }
}

// (FFT_NS namespace 由宿主开闭 — impl 直接展开在宿主 ns 内)

