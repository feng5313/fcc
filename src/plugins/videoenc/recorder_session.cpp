// ============================================================================
// recorder_session.cpp — 录制会话编排实现
//
// 管线: [主线程] BGRA 帧入队 → [编码线程(MTA)] 信箱式缩放 → BGRA→NV12
// (BT.709 limited) → 硬件编码(GPU MFT) → 封装器视频流(MP4: H.264/HEVC;
// WebM: AV1, #2978) ; [音频线程] WASAPI loopback 立体声 float →
// (可选线性重采样) → 封装器音频流(MP4: MF 内建 AAC / WebM: libopus A_OPUS)。
//
// MF/COM 约束: 宿主主线程是 STA, MFStartup/编码器/sink 创建放编码线程
// (MTA); MF 对象皆 agile, 跨线程 WriteSample 安全。
// ============================================================================
#include "mf_video_encoder.h"   // 含 d3d11.h (#10886 GPU直通)
#include "recorder_session.h"
#include "webm_sink.h"          // #2978: WEBM(AV1+Opus)封装路径

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mfapi.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

#include "../../log.h"

namespace videoenc {

// ── MFStartup 进程级引用计数(离线编码 offline_encode.cpp 共用) ──
static std::atomic<int> g_mfRefs{0};
static std::string g_lastCreateError;

bool mfAddRef() {
    if (g_mfRefs.fetch_add(1) == 0) {
        // MFSTARTUP_FULL: 异步硬件 MFT 需事件工作线程 + DXGI 支持
        // (AV1/NVIDIA MFT 在 LITE 启动下 SetOutputType 报
        //  MF_E_UNSUPPORTED_D3D_TYPE 0xC00D6D76 — avif_hw_mf 同源结论, #2978)
        HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_FULL);
        if (FAILED(hr)) {
            g_mfRefs.store(0);
            g_lastCreateError = "MFStartup failed";
            return false;
        }
    }
    return true;
}
void mfRelease() {
    if (g_mfRefs.fetch_sub(1) == 1) MFShutdown();
}

const char* fcc_videoenc_last_error(void) { return g_lastCreateError.c_str(); }

// ── 质量→码率(bpp 对数映射): q50≈0.022bpp, q80≈0.063, q100≈0.13 ──
// (离线编码 offline_encode.cpp 共用同一映射)
int bitrateFromQuality(int q, int w, int h, int fps) {
    double bpp = 0.022 * std::pow(2.0, (std::clamp(q, 1, 100) - 50) / 25.0);
    double kbps = (double)w * h * fps * bpp / 1000.0;
    return (int)std::clamp(kbps, 300.0, 200000.0);
}

// ── 运行时入帧尺寸回缩放(#10869): 录制期间 FB 可能被缩放, 全幅双线性回到
//    启动锁定分辨率(srcW_×srcH_)再走原信箱→NV12 链路; 表按尺寸缓存 ──
bool RecorderSession::rescaleToLock(const uint8_t* src, int sw, int sh) {
    if (!src || sw <= 0 || sh <= 0) return false;
    if (rsSw_ != sw || rsSh_ != sh) {
        rsTx_.build(sw, srcW_);
        rsTy_.build(sh, srcH_);
        rsSw_ = sw;
        rsSh_ = sh;
        rescaleBuf_.assign((size_t)srcW_ * srcH_ * 4, 0);
    }
    for (int dy = 0; dy < srcH_; dy++) {
        int yi = rsTy_.x0[dy], wy = rsTy_.fx[dy];
        const uint8_t* r0 = src + (size_t)yi * sw * 4;
        const uint8_t* r1 = r0 + (size_t)sw * 4;  // wy>0 ⇒ yi<sh-1 不越界
        uint8_t* out = rescaleBuf_.data() + (size_t)dy * srcW_ * 4;
        for (int dx = 0; dx < srcW_; dx++) {
            int xi = rsTx_.x0[dx], wx = rsTx_.fx[dx];
            const uint8_t* p00 = r0 + (size_t)xi * 4;
            const uint8_t* p10 = p00 + 4;
            const uint8_t* p01 = r1 + (size_t)xi * 4;
            const uint8_t* p11 = p01 + 4;
            uint8_t* o = out + (size_t)dx * 4;
            for (int c = 0; c < 3; c++) {
                int top = p00[c] + (((p10[c] - p00[c]) * wx) >> 8);
                int bot = p01[c] + (((p11[c] - p01[c]) * wx) >> 8);
                o[c] = (uint8_t)(top + (((bot - top) * wy) >> 8));
            }
            o[3] = 255;
        }
    }
    return true;
}

// ── BGRA → NV12 (BT.709 limited 16-235, 标量定点, 编码线程专用) ──
// 系数 Y=(47R+157G+16B)/256+16, U=(-26R-87G+113B)/256+128,
// V=(113R-103G-10B)/256+128 — 与编码器输入类型声明(MF_MT_YUV_MATRIX=BT709,
// MFNominalRange_16_235)及 Mp4Sink 容器色彩声明一致(旧 66/129/25 是 BT.601
// 系数, 与声明的 709 口径不符 → 中间调色偏; #3001 统一为 709)
static void bgraToNv12(const uint8_t* bgra, int w, int h, uint8_t* nv12) {
    uint8_t* yPlane = nv12;
    uint8_t* uvPlane = nv12 + (size_t)w * h;
    for (int yy = 0; yy < h; yy++) {
        const uint8_t* row = bgra + (size_t)yy * w * 4;
        uint8_t* yRow = yPlane + (size_t)yy * w;
        for (int x = 0; x < w; x++) {
            int b = row[x * 4 + 0], g = row[x * 4 + 1], r = row[x * 4 + 2];
            yRow[x] = (uint8_t)(((47 * r + 157 * g + 16 * b + 128) >> 8) + 16);
        }
    }
    for (int uy = 0; uy < h / 2; uy++) {
        const uint8_t* r0 = bgra + (size_t)(uy * 2) * w * 4;
        const uint8_t* r1 = r0 + (size_t)w * 4;
        uint8_t* uvRow = uvPlane + (size_t)uy * w;
        for (int ux = 0; ux < w / 2; ux++) {
            int x = ux * 2;
            int b = r0[x * 4] + r0[x * 4 + 4] + r1[x * 4] + r1[x * 4 + 4];
            int g = r0[x * 4 + 1] + r0[x * 4 + 5] + r1[x * 4 + 1] +
                    r1[x * 4 + 5];
            int r = r0[x * 4 + 2] + r0[x * 4 + 6] + r1[x * 4 + 2] +
                    r1[x * 4 + 6];
            int u = ((-26 * r - 87 * g + 113 * b + 512) >> 10) + 128;
            int v = ((113 * r - 103 * g - 10 * b + 512) >> 10) + 128;
            uvRow[ux * 2] = (uint8_t)std::clamp(u, 0, 255);
            uvRow[ux * 2 + 1] = (uint8_t)std::clamp(v, 0, 255);
        }
    }
}

// ── 缩放坐标表 ──
void ScaleTables::build(int sw, int fw) {
    x0.assign(fw, 0);
    fx.assign(fw, 0);
    for (int dx = 0; dx < fw; dx++) {
        int64_t s = (((int64_t)dx * sw) << 8) / fw;
        int xi = (int)(s >> 8);
        if (xi >= sw - 1) {
            xi = sw - 1;
            fx[dx] = 0;
        } else {
            fx[dx] = (int)(s & 0xFF);
        }
        x0[dx] = xi;
    }
}

// ── BGRA 信箱式缩放(双线性; 活动区写入, 区域外保持画布黑) ──
static void scaleBgraBilinear(const uint8_t* src, int sw, int sh,
                              uint8_t* dstCanvas, int canvasW, int dx0,
                              int dy0, int fw, int fh,
                              const ScaleTables& tx) {
    for (int dy = 0; dy < fh; dy++) {
        int64_t sy = (((int64_t)dy * sh) << 8) / fh;
        int yi = (int)(sy >> 8);
        int fy = 0;
        if (yi >= sh - 1) {
            yi = sh - 1;
            fy = 0;
        } else {
            fy = (int)(sy & 0xFF);
        }
        const uint8_t* r0 = src + (size_t)yi * sw * 4;
        const uint8_t* r1 = r0 + (size_t)sw * 4;  // fy>0 ⇒ yi<sh-1 不越界
        uint8_t* out = dstCanvas + ((size_t)(dy0 + dy) * canvasW + dx0) * 4;
        for (int dx = 0; dx < fw; dx++) {
            int xi = tx.x0[dx], wx = tx.fx[dx];
            const uint8_t* p00 = r0 + (size_t)xi * 4;
            const uint8_t* p10 = p00 + 4;
            const uint8_t* p01 = r1 + (size_t)xi * 4;
            const uint8_t* p11 = p01 + 4;
            uint8_t* o = out + (size_t)dx * 4;
            for (int c = 0; c < 3; c++) {
                int top = p00[c] + (((p10[c] - p00[c]) * wx) >> 8);
                int bot = p01[c] + (((p11[c] - p01[c]) * wx) >> 8);
                o[c] = (uint8_t)(top + (((bot - top) * fy) >> 8));
            }
            o[3] = 255;
        }
    }
}

// ── 立体声线性重采样(块间连续) ──
void StereoResampler::process(const float* in, size_t nIn, double ratio,
                              std::vector<float>& out) {
    if (nIn == 0) return;
    for (;;) {
        if (pos >= (double)nIn) {
            pos -= (double)nIn;  // 剩余位置累计到下一块
            break;
        }
        size_t i = (size_t)pos;
        float t = (float)(pos - (double)i);
        const float* c = in + i * 2;
        const float* nx = (i + 1 < nIn) ? c + 2 : c;
        out.push_back(c[0] + (nx[0] - c[0]) * t);
        out.push_back(c[1] + (nx[1] - c[1]) * t);
        pos += ratio;
    }
}

// ============================================================================
// RecorderSession
// ============================================================================
namespace {
bool validateCfg(const FccVideoEncConfig* cfg, std::string* err) {
    if (cfg->codec < FCC_VCODEC_H264 || cfg->codec > FCC_VCODEC_AV1) {
        *err = "unsupported codec";
        return false;
    }
    if ((cfg->outW & 1) || (cfg->outH & 1) || cfg->outW < 16 ||
        cfg->outH < 16 || cfg->outW > 7680 || cfg->outH > 4320) {
        *err = "output size must be even 16..7680x4320";
        return false;
    }
    if (cfg->srcW <= 0 || cfg->srcH <= 0) {
        *err = "bad source size";
        return false;
    }
    if (cfg->fps < 1 || cfg->fps > 240) {
        *err = "fps out of range";
        return false;
    }
    if (!cfg->outputPath[0]) {
        *err = "empty output path";
        return false;
    }
    return true;
}
}  // namespace

RecorderSession* RecorderSession::create(const FccVideoEncConfig* cfg) {
    g_lastCreateError.clear();
    if (!cfg || cfg->structSize != sizeof(FccVideoEncConfig)) {
        g_lastCreateError = "bad config";
        return nullptr;
    }
    std::string verr;
    if (!validateCfg(cfg, &verr)) {
        g_lastCreateError = verr;
        return nullptr;
    }
    auto* s = new RecorderSession();
    // 配置拷贝(会话期固定)
    s->codec_ = cfg->codec == FCC_VCODEC_HEVC
                    ? 1
                    : (cfg->codec == FCC_VCODEC_AV1 ? 2 : 0);
    s->srcW_ = cfg->srcW;
    s->srcH_ = cfg->srcH;
    s->outW_ = cfg->outW;
    s->outH_ = cfg->outH;
    s->fps_ = cfg->fps;
    s->audioBitrate_ = std::clamp(cfg->audioBitrateKbps, 32, 320);
    s->bitrate_ = cfg->bitrateKbps > 0
                      ? std::clamp(cfg->bitrateKbps, 300, 200000)
                      : bitrateFromQuality(cfg->quality, cfg->outW, cfg->outH,
                                           cfg->fps);
    s->quality_ = std::clamp(cfg->quality, 1, 100);  // AV1 质量模式等级(#2978)
    s->gopFrames_ = cfg->gopFrames > 0 ? cfg->gopFrames : cfg->fps * 2;
    s->audioEnabled_ = cfg->audioEnabled != 0;
    s->audioSinkRate_ =
        cfg->audioSampleRate > 0 ? cfg->audioSampleRate : 48000;
    if (s->codec_ == 2) s->audioSinkRate_ = 48000;  // Opus 固定采样率族(#2978)
    s->outPath_ = cfg->outputPath;
    // 信箱式缩放几何(偶数对齐)
    if (s->srcW_ != s->outW_ || s->srcH_ != s->outH_) {
        s->scaleNeeded_ = true;
        double rSrc = (double)s->srcW_ / s->srcH_;
        double rOut = (double)s->outW_ / s->outH_;
        int fw, fh;
        if (rSrc > rOut) {
            fw = s->outW_;
            fh = (int)((double)fw / rSrc + 0.5);
        } else {
            fh = s->outH_;
            fw = (int)((double)fh * rSrc + 0.5);
        }
        fw = std::clamp(fw & ~1, 2, s->outW_);
        fh = std::clamp(fh & ~1, 2, s->outH_);
        s->fitW_ = fw;
        s->fitH_ = fh;
        s->dx0_ = ((s->outW_ - fw) / 2) & ~1;
        s->dy0_ = ((s->outH_ - fh) / 2) & ~1;
        s->scaleTx_.build(s->srcW_, fw);
        s->scaled_.assign((size_t)s->outW_ * s->outH_ * 4, 0);  // 黑底画布
    }
    s->nv12_.assign((size_t)s->outW_ * s->outH_ * 3 / 2, 0);
    dbgPrint("[videoenc] 会话创建 codec=%d %dx%d→%dx%d@%d %dkbps audio=%d(%d)\n",
             s->codec_, s->srcW_, s->srcH_, s->outW_, s->outH_, s->fps_,
             s->bitrate_, s->audioEnabled_ ? 1 : 0, s->audioSinkRate_);

    // 编码线程(MTA): MFStartup + 编码器 + sink 初始化, 完成置 initOk_
    // 握手不设超时: 硬件 MFT 首次激活可达数秒, 超时会删除线程仍在使用的对象
    s->encThread_ = std::thread(&RecorderSession::encoderThread, s);
    {
        std::unique_lock<std::mutex> lk(s->initMtx_);
        s->initCv_.wait(lk, [&s] { return s->initDone_.load(); });
    }
    if (!s->initOk_.load()) {
        g_lastCreateError = s->err_.empty() ? "encoder/sink init failed"
                                            : s->err_;
        // 交由此处 delete → 析构统一 join/收尾(勿先 join, 否则析构二次 join terminate)
        delete s;
        return nullptr;
    }
    // 音频(初始化成功后启动; 回调线程写入 sink AAC 流)
    if (s->audioEnabled_) {
        std::string aerr;
        if (!s->audio_.start(
                [s](const float* p, size_t n, int64_t) {
                    s->onAudioPcm(p, n);
                },
                &aerr)) {
            dbgPrint("[videoenc] 音频启动失败(无音轨继续): %s\n",
                     aerr.c_str());
        } else {
            s->captureRate_ = s->audio_.sampleRate();
        }
    }
    return s;
}

RecorderSession::~RecorderSession() {
    stopping_ = true;
    qCv_.notify_all();
    if (encThread_.joinable()) encThread_.join();
    audio_.stop();
    enc_.close();
    if (sink_) sink_->close();
    if (rdStaging_) {
        rdStaging_->Release();
        rdStaging_ = nullptr;
    }
    if (mfHeld_) mfRelease();  // 最后释放(stop 已 finalize; MF 对象存活至此)
}

void RecorderSession::encoderThread() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool ok = mfAddRef();
    if (ok) mfHeld_ = true;  // 引用归会话持有(析构末尾释放)
    std::string e;
    if (ok)
        ok = enc_.init(codec_, outW_, outH_, fps_, bitrate_, gopFrames_, quality_,
                       &e);
    // 封装器按 codec 选择(#2978): AV1 → WebM(V_AV1 + A_OPUS), 其余 MP4
    if (ok) {
        sink_ = codec_ == 2 ? std::unique_ptr<RecorderSink>(new WebmSink())
                            : std::unique_ptr<RecorderSink>(new Mp4Sink());
        ok = sink_->init(outPath_.c_str(), codec_, outW_, outH_, fps_, bitrate_,
                         audioEnabled_ ? audioSinkRate_ : 0, 2, audioBitrate_,
                         &e);
    }
    {
        std::lock_guard<std::mutex> lk(initMtx_);
        initOk_ = ok;
        initDone_ = true;
        if (!ok) err_ = e;
    }
    initCv_.notify_all();
    if (!ok) {
        CoUninitialize();  // mfRelease 交会话析构(finalize 之后), 线程不得释放
        return;
    }

    // 帧消费主循环(NV12直通帧与BGRA帧同队列)
    for (;;) {
        QueuedFrame f;
        {
            std::unique_lock<std::mutex> lk(qMtx_);
            qCv_.wait(lk, [this] {
                return stopping_.load() || !queue_.empty();
            });
            if (!queue_.empty()) {
                f = std::move(queue_.front());
                queue_.pop_front();
            } else if (stopping_.load()) {
                break;
            } else {
                continue;
            }
        }
        if (!encodeOne(f)) break;
    }
    // 收尾: 剩余队列帧 + 编码器排空
    if (!failed_.load()) {
        while (!queue_.empty()) {
            QueuedFrame f = std::move(queue_.front());
            queue_.pop_front();
            if (!encodeOne(f)) break;
        }
        if (!failed_.load() && enc_.ok()) {
            if (!enc_.drain(
                    [this](IMFSample* s2) { return onEncodedSample(s2); })) {
                if (err_.empty()) err_ = "encode drain: " + enc_.error();
                failed_ = true;
            }
        }
    }
    CoUninitialize();  // MF 引用由会话析构释放(须晚于 finalize)
}

// (#2311) NV12 staging回读能力自检: RTV向NV12双平面清已知值(Y=62,
// UV=103,239) → 整帧CopyResource到NV12 staging → Map(0)按规范偏移
// (base+pitchY*H, 色度pitch=pitchY)读回验证。RTX 2080Ti实测: Map(1)平面
// 独立映射E_INVALIDARG、plane→R8拷贝静默no-op, 但Map(0)覆盖整分配可
// 偏移直读色度; 异常驱动上此假设可能不成立 → canary失败自动降级BGRA路径。
bool RecorderSession::probeNv12Readback(ID3D11Device* dev) {
    if (!dev) return false;
    ID3D11DeviceContext* ctx = nullptr;
    dev->GetImmediateContext(&ctx);
    if (!ctx) return false;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = 64; td.Height = 64; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_NV12; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_RENDER_TARGET;
    ID3D11Texture2D* def = nullptr;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &def)) || !def) {
        ctx->Release();
        return false;
    }
    D3D11_RENDER_TARGET_VIEW_DESC rd = {};
    rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    rd.Format = DXGI_FORMAT_R8_UNORM;
    ID3D11RenderTargetView* yRtv = nullptr;
    bool ok = SUCCEEDED(dev->CreateRenderTargetView(def, &rd, &yRtv)) && yRtv;
    ID3D11RenderTargetView* uvRtv = nullptr;
    if (ok) {
        rd.Format = DXGI_FORMAT_R8G8_UNORM;
        ok = SUCCEEDED(dev->CreateRenderTargetView(def, &rd, &uvRtv)) && uvRtv;
    }
    if (ok) {
        float cy[4] = {62.f / 255.f, 0, 0, 0};
        float cuv[4] = {103.f / 255.f, 239.f / 255.f, 0, 0};
        ctx->ClearRenderTargetView(yRtv, cy);
        ctx->ClearRenderTargetView(uvRtv, cuv);
        D3D11_TEXTURE2D_DESC sd = td;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.BindFlags = 0;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ID3D11Texture2D* st = nullptr;
        if (SUCCEEDED(dev->CreateTexture2D(&sd, nullptr, &st)) && st) {
            ctx->CopyResource(st, def);
            D3D11_MAPPED_SUBRESOURCE m = {};
            if (SUCCEEDED(ctx->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
                const uint8_t* base = (const uint8_t*)m.pData;
                // 多点采样: 首行/中间行 Y 与对应色度
                const uint8_t* cb = base + (size_t)m.RowPitch * 64;
                ok = base[10 * m.RowPitch + 10] == 62 &&
                     cb[5 * m.RowPitch + 10] == 103 &&
                     cb[5 * m.RowPitch + 11] == 239 &&
                     cb[0] == 103 && cb[1] == 239;
                ctx->Unmap(st, 0);
            } else {
                ok = false;
            }
            st->Release();
        } else {
            ok = false;
        }
    }
    if (yRtv) yRtv->Release();
    if (uvRtv) uvRtv->Release();
    def->Release();
    ctx->Release();
    dbgPrint("[videoenc] NV12回读canary %s\n", ok ? "通过" : "失败(BGRA降级)");
    return ok;
}

// (#2311) 静态成员: 设备级NV12回读能力(setD3dDevice自检一次)
bool RecorderSession::s_nv12ReadbackOk = false;
bool RecorderSession::s_nv12ReadbackChecked = false;

bool RecorderSession::encodeOne(const QueuedFrame& f) {    if (failed_.load() || enc_.failed()) {
        // 编码器内部错误(ProcessInput等)需提升到会话级, 否则诊断串丢失
        if (err_.empty() && !enc_.error().empty()) err_ = enc_.error();
        failed_ = true;
        return false;
    }
    auto sampleCb = [this](IMFSample* s2) { return onEncodedSample(s2); };
    // 同步 MFT(系统软件编码回退): 投帧前先取空可用输出, 否则 ProcessInput
    // 返回 MF_E_NOTACCEPTING(#3001: 软编MFT声明异步却无事件发生器→按同步运行)
    if (!enc_.isAsync() && !enc_.drainAvailable(sampleCb)) {
        if (err_.empty() && !enc_.error().empty()) err_ = enc_.error();
        failed_ = true;
        return false;
    }
    // (#2311) NV12直通帧: GPU合成已信箱缩放+BT.709编码, 直接投编码器
    if (f.nv12) {
        if (!enc_.waitInput(3000, sampleCb)) {
            if (!enc_.error().empty()) err_ = enc_.error();
            failed_ = true;
            return false;
        }
        if (!enc_.submitNV12(f.px.data(), f.px.size(), f.ts100ns)) {
            if (!enc_.error().empty()) err_ = enc_.error();
            failed_ = true;
            return false;
        }
        pendingTs_.push_back(f.ts100ns);
        if (!enc_.pump(sampleCb)) {
            if (!enc_.error().empty()) err_ = enc_.error();
            failed_ = true;
            return false;
        }
        return true;
    }
    const uint8_t* src = f.px.data();
    if ((f.w > 0 && f.w != srcW_) || (f.h > 0 && f.h != srcH_)) {
        // #10869: 录制期间 FB 被缩放 → 先回缩放至启动锁定分辨率
        if (!rescaleToLock(src, f.w, f.h)) return false;
        src = rescaleBuf_.data();
    }
    if (scaleNeeded_) {
        scaleBgraBilinear(src, srcW_, srcH_, scaled_.data(), outW_, dx0_,
                          dy0_, fitW_, fitH_, scaleTx_);
        src = scaled_.data();
    }
    bgraToNv12(src, outW_, outH_, nv12_.data());
    // 事件驱动(对齐已验证实现): 等 NeedInput 许可 → 投帧 → 泵取输出
    // (sampleCb 已在函数头声明, NV12直通分支共用)
    if (!enc_.waitInput(3000, sampleCb)) {
        if (!enc_.error().empty()) err_ = enc_.error();
        failed_ = true;
        return false;
    }
    if (!enc_.submitNV12(nv12_.data(), nv12_.size(), f.ts100ns)) {
        if (!enc_.error().empty()) err_ = enc_.error();
        failed_ = true;
        return false;
    }
    pendingTs_.push_back(f.ts100ns);  // 兜底时间戳(输出侧弹出)
    if (!enc_.pump(sampleCb)) {
        if (!enc_.error().empty()) err_ = enc_.error();  // 空则保留回调设置的错误
        failed_ = true;
        return false;
    }
    return true;
}

bool RecorderSession::onEncodedSample(IMFSample* s) {
    int64_t ts = -1;
    s->GetSampleTime(&ts);
    if (!pendingTs_.empty()) {
        if (ts < 0) ts = pendingTs_.front();  // MFT 未传播时间戳→FIFO 兜底
        pendingTs_.pop_front();
    } else if (ts < 0) {
        ts = (lastOutTs_ < 0) ? 0 : lastOutTs_ + 10000000 / fps_;
    }
    int64_t dur = (lastOutTs_ < 0) ? 10000000 / fps_ : (ts - lastOutTs_);
    if (dur <= 0 || dur > 10000000) dur = 10000000 / fps_;
    s->SetSampleTime(ts);
    s->SetSampleDuration(dur);
    lastOutTs_ = ts;
    encoded_++;
    if (!sink_ || !sink_->writeVideoSample(s)) {
        err_ = "write video: " + (sink_ ? sink_->error() : std::string("no sink"));
        return false;
    }
    return true;
}

void RecorderSession::onAudioPcm(const float* stereo, size_t nFrames) {
    if (failed_.load()) return;
    const float* src = stereo;
    size_t n = nFrames;
    if (captureRate_ != audioSinkRate_) {
        resampBuf_.clear();
        rs_.process(stereo, nFrames, (double)captureRate_ / audioSinkRate_,
                    resampBuf_);
        if (resampBuf_.empty()) return;
        src = resampBuf_.data();
        n = resampBuf_.size() / 2;
    }
    int64_t ts =
        (int64_t)((double)audioFramesWritten_ * 10000000.0 / audioSinkRate_);
    if (!sink_ || !sink_->writeAudioPcm(src, n, ts))
        dbgPrint("[videoenc] 音频样本写入失败\n");
    audioFramesWritten_ += n;
}

bool RecorderSession::submitVideo(const uint8_t* bgra, int w, int h,
                                  double tsSec) {
    // 入帧尺寸可变(#10869: FB 可能被缩放), 编码线程回缩放至锁定分辨率
    if (!bgra || w <= 0 || h <= 0) return false;
    if (stopping_.load() || failed_.load() || !initOk_.load()) return false;
    QueuedFrame f;
    f.px.assign(bgra, bgra + (size_t)w * h * 4);
    f.w = w;
    f.h = h;
    f.ts100ns = (int64_t)(tsSec * 10000000.0);
    {
        std::lock_guard<std::mutex> lk(qMtx_);
        if (queue_.size() >= kMaxQueue) {  // 编码慢于采集 → 丢最旧帧
            queue_.pop_front();
            dropped_++;
        }
        queue_.push_back(std::move(f));
    }
    submitted_++;
    qCv_.notify_one();
    return true;
}

// (#2311) 宿主D3D11设备传入 + NV12回读能力canary自检(首次)
bool RecorderSession::setD3dDevice(void* device) {
    MfVideoEncoder::s_d3dDevice = (ID3D11Device*)device;
    if (device && !s_nv12ReadbackChecked) {
        s_nv12ReadbackChecked = true;
        s_nv12ReadbackOk = probeNv12Readback((ID3D11Device*)device);
    }
    return device != nullptr;
}

// (#2311修复) NV12纹理主线程staging回读→内存帧入队。
// ⚠ 须主线程调用(宿主exe于tickRecording主线程同步调用): GPU操作与宿主
// 渲染同线程串行无死锁(编码线程GPU操作会与渲染线程驱动级互锁, 禁止)。
// 回读布局: Map(0)覆盖整分配, Y紧排行拷贝; 色度在 base+pitchY*H,
// 色度pitch=pitchY(canary已验证), 拷贝为紧凑交错UV行。
bool RecorderSession::submitVideoTexture(ID3D11Texture2D* tex, int subresource,
                                         int w, int h, double tsSec) {
    if (!tex || w <= 0 || h <= 0) return false;
    if (stopping_.load() || failed_.load() || !initOk_.load()) return false;
    if (!s_nv12ReadbackOk || !MfVideoEncoder::s_d3dDevice) return false;
    ID3D11Device* dev = MfVideoEncoder::s_d3dDevice;
    // staging按尺寸重建(w/h与纹理一致; 独立纹理subresource=0)
    if (!rdStaging_ || rdW_ != w || rdH_ != h) {
        if (rdStaging_) rdStaging_->Release();
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = (UINT)w; td.Height = (UINT)h;
        td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_NV12;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_STAGING;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(dev->CreateTexture2D(&td, nullptr, &rdStaging_))) {
            rdStaging_ = nullptr;
            return false;
        }
        rdW_ = w; rdH_ = h;
    }
    ID3D11DeviceContext* ctx = nullptr;
    dev->GetImmediateContext(&ctx);
    if (!ctx) return false;
    ctx->CopyResource(rdStaging_, tex);
    D3D11_MAPPED_SUBRESOURCE m = {};
    bool ok = SUCCEEDED(ctx->Map(rdStaging_, 0, D3D11_MAP_READ, 0, &m));
    if (ok) {
        const uint8_t* base = (const uint8_t*)m.pData;
        const uint8_t* chroma = base + (size_t)m.RowPitch * h;
        QueuedFrame f;
        f.px.resize((size_t)w * h * 3 / 2);
        uint8_t* dstY = f.px.data();
        uint8_t* dstUV = f.px.data() + (size_t)w * h;
        for (int r = 0; r < h; r++)
            memcpy(dstY + (size_t)r * w, base + (size_t)r * m.RowPitch, w);
        for (int r = 0; r < h / 2; r++)
            memcpy(dstUV + (size_t)r * w,
                   chroma + (size_t)r * m.RowPitch, w);
        ctx->Unmap(rdStaging_, 0);
        f.w = f.h = 0;  // 已是输出尺寸, 跳过回缩放
        f.nv12 = true;
        f.ts100ns = (int64_t)(tsSec * 10000000.0);
        {
            std::lock_guard<std::mutex> lk(qMtx_);
            if (queue_.size() >= kMaxQueue) {  // 编码慢于采集 → 丢最旧帧
                queue_.pop_front();
                dropped_++;
            }
            queue_.push_back(std::move(f));
        }
        qCv_.notify_one();
        submitted_++;
    }
    ctx->Release();
    return ok;
}

bool RecorderSession::stop() {
    // 线程仍在初始化: 等握手完成再停
    if (!initDone_.load()) {
        std::unique_lock<std::mutex> lk(initMtx_);
        initCv_.wait_for(lk, std::chrono::seconds(3),
                         [this] { return initDone_.load(); });
    }
    dbgPrint("[videoenc] stop: 握手完成(sub=%lld enc=%lld)\n",
             (long long)submitted_.load(), (long long)encoded_.load());
    stopping_ = true;
    qCv_.notify_all();
    if (encThread_.joinable()) encThread_.join();
    dbgPrint("[videoenc] stop: 编码线程已加入\n");
    audio_.stop();
    dbgPrint("[videoenc] stop: 音频已停\n");
    bool ok = initOk_.load() && !failed_.load() && err_.empty();
    std::string ferr;
    dbgPrint("[videoenc] stop: 开始封装 finalize...\n");
    if (!sink_) {
        err_ = "finalize: no sink";
        ok = false;
    } else if (!sink_->finalize(&ferr)) {
        err_ = "finalize: " + ferr;
        ok = false;
    }
    dbgPrint("[videoenc] stop: finalize 完成 ok=%d\n", ok ? 1 : 0);
    dbgPrint("[videoenc] 会话停止: submitted=%lld encoded=%lld dropped=%lld "
             "audio=%.1fs ok=%d%s%s\n",
             (long long)submitted_.load(), (long long)encoded_.load(),
             (long long)dropped_.load(),
             (double)audio_.framesOut() / std::max(1, audio_.sampleRate()),
             ok ? 1 : 0, err_.empty() ? "" : " err=", err_.c_str());
    return ok;
}

int64_t RecorderSession::stats(int which) const {
    switch (which) {
    case FCC_VSTAT_SUBMITTED: return submitted_.load();
    case FCC_VSTAT_ENCODED: return encoded_.load();
    case FCC_VSTAT_DROPPED: return dropped_.load();
    case FCC_VSTAT_AUDIO_MS:
        return (int64_t)((double)audio_.framesOut() * 1000.0 /
                         std::max(1, audio_.sampleRate()));
    }
    return -1;
}

}  // namespace videoenc

