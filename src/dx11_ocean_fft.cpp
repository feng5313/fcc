// ============================================================================
// dx11_ocean_fft.cpp — FFT 海洋波场: 双分辨率 bank facade (#2281 I4c)
//
// #10737 风主令: 中档特效海洋 1/4 分辨率。FFT 波场 compute 在 epyc 实测
// 1.1~1.3ms/帧恒定(与渲染分辨率无关), 是中档帧率主瓶颈 — 本 facade 把
// 实现体(dx11_ocean_fft_impl.inc, 与单实例版逐字一致)实例化两次:
//   fft512: MAP_SIZE=512 (高/低档; 低档海洋禁用仅备档) — #2215 视觉完整
//   fft256: MAP_SIZE=256 (中档) — compute 成本÷4 (~0.3ms)
// 按档位转发; 切档瞬间级联物理状态(模拟钟/谱参数)同步 = 波形相位连续
// (谱按新分辨率重写, evolve 平滑趋近, 无整幅跳变)。
// 频率节流被明确排除 (#2218 果冻晃动根修: 每帧全量更新是一等公民语义)。
// ============================================================================

#include "dx11_ocean_fft.h"
#include "dx11_context.h"
#include "weather_system.h"
#include "adaptive_quality.h"   // aq::mode (中档 bank 选择)
#include "log.h"
#include "platform_time.h"
#include "shader_manager.h"
#include "main_dispatch.h"      // fcc::mainThreadPost

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <algorithm>
#include <vector>
#include <d3dcompiler.h>

namespace fccfft512 {
#define FFT_NS fccfft512
#define FFT_MAP_SIZE 512
#include "dx11_ocean_fft_impl.inc"
#undef FFT_MAP_SIZE
#undef FFT_NS
}

namespace fccfft256 {
#define FFT_NS fccfft256
#define FFT_MAP_SIZE 256
#include "dx11_ocean_fft_impl.inc"
#undef FFT_MAP_SIZE
#undef FFT_NS
}

namespace dx11oceanfft {

void ShaderBuild::release() {
    if (spectrum) spectrum->Release();
    if (modulate) modulate->Release();
    if (butterfly) butterfly->Release();
    if (fft) fft->Release();
    if (transpose) transpose->Release();
    if (unpack) unpack->Release();
    if (evolve) evolve->Release();
    if (foamInject) foamInject->Release();
    *this = ShaderBuild{};
}

namespace {

constexpr int kBankHi = 0;   // 512
constexpr int kBankMid = 1;  // 256 (#10737 中档)
int s_curBank = kBankHi;

int wantBank() {
    return aq::effectiveMode() == (int)aq::Mode::Mid ? kBankMid : kBankHi;
}

void switchBank(int to) {
    if (to == s_curBank) return;
    using S512 = fccfft512::CascadeSync;
    using S256 = fccfft256::CascadeSync;
    S512 st512[2];
    S256 st256[2];
    if (s_curBank == kBankHi && to == kBankMid) {
        fccfft512::exportCascades(st512);
        for (int i = 0; i < 2; ++i) {
            // 字段布局逐字相同 (同源 impl), POD 拷贝
            memcpy(&st256[i], &st512[i], sizeof(S512));
        }
        fccfft256::importCascades(st256);
    } else {
        fccfft256::exportCascades(st256);
        for (int i = 0; i < 2; ++i)
            memcpy(&st512[i], &st256[i], sizeof(S256));
        fccfft512::importCascades(st512);
    }
    s_curBank = to;
    dbgPrint("[oceanfft] bank 切换 -> %s (级联状态已同步)\n",
             to == kBankMid ? "256(中档)" : "512");
}

// 256 bank 后台编译 blob 槽 (compileShadersBg 签名只带一个 ShaderBuild,
// 第二 bank 挂此槽, adopt 时一并换装)
ShaderBuild* s_bgMid = nullptr;

} // namespace

void frameUpdate(bool enabled) {
    if (enabled) switchBank(wantBank());
    if (s_curBank == kBankMid) fccfft256::frameUpdate(enabled);
    else fccfft512::frameUpdate(enabled);
}

void* displacementSrv() {
    return s_curBank == kBankMid ? fccfft256::displacementSrv()
                                 : fccfft512::displacementSrv();
}
void* normalSrv() {
    return s_curBank == kBankMid ? fccfft256::normalSrv()
                                 : fccfft512::normalSrv();
}
bool ready() {
    return s_curBank == kBankMid ? fccfft256::ready() : fccfft512::ready();
}
CascadeInfo cascadeInfo(int i) {
    return s_curBank == kBankMid ? fccfft256::cascadeInfo(i)
                                 : fccfft512::cascadeInfo(i);
}

// #2990 沫源注入 (uv 域 staging, bank 无关): 主线程 drain 消费 kind=4
// 浮体水线接触事件后调用 (图片uv→ray→xz−flowOff→·uvScale 已在调用端完成);
// flushFoamInjections 由 ocean frame 派发到当前 bank 的 foamBuf (级联0)。
namespace {
std::vector<float> s_foamInjStaging;   // 每事件 4 floats (u,v,σuv,str)
}
void injectFoamGrid(float u, float v, float sigmaUV, float strength) {
    if (s_foamInjStaging.size() / 4 >= 64) return;   // 容量=单帧派发批
    s_foamInjStaging.push_back(u);
    s_foamInjStaging.push_back(v);
    s_foamInjStaging.push_back(sigmaUV);
    s_foamInjStaging.push_back(strength);
}
void flushFoamInjections() {
    if (s_foamInjStaging.empty()) return;
    int count = (int)(s_foamInjStaging.size() / 4);
    if (s_curBank == kBankMid)
        fccfft256::flushFoamInjections(s_foamInjStaging.data(), count);
    else
        fccfft512::flushFoamInjections(s_foamInjStaging.data(), count);
    s_foamInjStaging.clear();
}

// ── 热重载链 (hot_reload dispatchFxGroup): 两 bank 一轮全编全换 ──
bool tryBeginBgCompile() { return fccfft512::tryBeginBgCompile(); }
void endBgCompile() {
    fccfft512::endBgCompile();
    fccfft256::endBgCompile();
}
bool compileShadersBg(ShaderBuild& b) {
    auto* mid = new ShaderBuild();
    // (#2349) 双bank并行(各7条并行编译; 原串行14条)
    bool okMid = false;
    std::thread thMid([&] { okMid = fccfft256::compileShadersBg(*mid); });
    bool okHi = fccfft512::compileShadersBg(b);
    thMid.join();
    if (!okHi || !okMid) {
        if (okHi) b.release();
        mid->release();
        delete mid;
        dbgPrint("[oceanfft] 双bank bg编译失败 (%d/%d)\n", (int)okHi,
                 (int)okMid);
        return false;
    }
    delete s_bgMid;
    s_bgMid = mid;
    return true;
}
void adoptShaders(ShaderBuild& b) {
    fccfft512::adoptShaders(b);   // 内部消费释放 b (512 bank)
    if (s_bgMid) {
        fccfft256::adoptShaders(*s_bgMid);
        delete s_bgMid;
        s_bgMid = nullptr;
    }
}
void kickBgCompile() {
    fccfft512::kickBgCompile();
    fccfft256::kickBgCompile();
}

int precompileShaders() {
    // 两 bank 全预编 (512×7 + 256×7 = 14)
    return fccfft512::precompileShaders() + fccfft256::precompileShaders();
}

// ── #2218 调试导出 (RPC) ──
int debugMapSize() {
    return s_curBank == kBankMid ? 256 : 512;
}
int debugCascadeCount() { return 2; }
float debugDepth() { return 20.0f; }
void cascadeDebug(int i, CascadeDebug& out) {
    if (s_curBank == kBankMid) fccfft256::cascadeDebug(i, out);
    else fccfft512::cascadeDebug(i, out);
}
bool readbackFields(std::vector<float>& disp, std::vector<float>& norm) {
    return s_curBank == kBankMid ? fccfft256::readbackFields(disp, norm)
                                 : fccfft512::readbackFields(disp, norm);
}
bool readbackSpectrumF32(int which, std::vector<float>& out) {
    return s_curBank == kBankMid
               ? fccfft256::readbackSpectrumF32(which, out)
               : fccfft512::readbackSpectrumF32(which, out);
}
bool readbackDispMips(int mip0, int mip1, std::vector<float>& out,
                      int& mapSize) {
    return s_curBank == kBankMid
               ? fccfft256::readbackDispMips(mip0, mip1, out, mapSize)
               : fccfft512::readbackDispMips(mip0, mip1, out, mapSize);
}

void shutdown() {
    if (s_bgMid) {
        s_bgMid->release();
        delete s_bgMid;
        s_bgMid = nullptr;
    }
    fccfft512::shutdown();
    fccfft256::shutdown();
    s_curBank = kBankHi;
}

} // namespace dx11oceanfft

