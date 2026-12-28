// ============================================================================
// particle_system_dx11.cpp — 纯GPU 3D粒子系统 DX11实现 (FCC_USE_DX11)
//
// 与 particle_system_opengl.cpp (GL参考实现) 逐pass对应:
//   init/shutdown/ensureUBO / 资源创建 / masks / lua队列 / kill系列 /
//   update()计算管线(defrag→lua spawn/clear/setstate→physics→emit→compact
//   →fill_sentinel→mesh_sort→bb_sort) / 热重载(D3DCompile后台+主线程换装) /
//   GPU清零CS(=glClearBufferSubData等价) / RT(RGBA8+D24+鱼MRT)创建。
//
// 语义铁律: 全部计算公式/组数/阈值/原子语义与GL版逐行对应; 注释保留并
// 修正GL措辞(见 docs/dx11-glsl2hlsl-spec.md §4)。
//   - glMemoryBarrier → 不需要(D3D11 同 context 命令流隐式顺序保证);
//     但 SRV/UAV 同缓冲交替绑定前必须显式解绑(防resource hazard)。
//   - 线程模型(规范§5): update/init的buffer资源创建在主/init线程 g_dx11
//     immediate context 归主线程; buildReloadProgs后台线程**只D3DCompile
//     产blob**(#2228铁律: Create*Shader与主线程Present并发在NVIDIA驱动
//     有崩溃路径, 实锤nvwgf2umx驱动线程C0000005) — blob→Create*Shader
//     统一在adoptReloadProgs(owner主线程)执行, 同render::blob模式。
//
// 子任务E挂载点(particle_system_dx11_render.cpp 接力): render()各pass/
// 全屏雨/水波sim/FXAA/track采样/GPU回读诊断/图集页号表上传 — 见文内
// [E-挂载点] 注释与 GPUResources 渲染域段落。
// ============================================================================
#include "crt_safe.h"
#include "particle_system.h"
#include "platform_time.h"       // platformGetTime (#3119 phase GPU探针窗计时)


#include "particle_mesh.h"
#include "particle_textures.h"
#include "particle_registry.h"   // per-variant参数registry快照/typeTexBase
#include "shader_manager.h"      // shaderMgr::getSourceCopy/getSourceCopyBase/injectGen
#include "firework_sfx.h"
#include "log.h"
#include "../mouse_sampler.h"  // #2483 统一鼠标采样层轨迹环(mousesample::get)
#include "../weather_system.h"     // #2210 水流源头出生: flowSpeed/flowDir
#include "../dx11_context.h"     // g_dx11 / dx11CompileShader / dx11LastShaderError
#include "../dx11_slot_audit.h"  // (#2948) 换装产物registerShader纳入槽位审计
#include "../adaptive_quality.h" // #2529 aq::scaleParticleMax 档位缩放(上传侧)
#include "../fpk.h"              // (#2661) collectPrecEnum fullSet 全集枚举
#include "../plugins/plugin_host.h"
#include "../softbody_render.h" // getBreezeEmitMult
#include "../viewer.h"          // #2595 harness: g_viewer.shouldExit(快照后无人值守退出)
#include "../media_gate.h"      // #2654 媒体前台期GPU物化让路判定

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <climits>
#include <chrono>
#include <vector>
#include <string>
#include <algorithm>
#include <thread>      // (#2260) runPrecTasksParallel 并行预编译
#include <functional>  // (#2595) 编译池8MB线程 std::function任务
#include <atomic>
#include <map>       // (#2354) range UAV缓存 — 真GPU驱动partial CPU box写静默丢弃
#include <set>       // (#2661) collectPrecEnum fullSet 枚举去重

namespace particles {

namespace {
// ============================================================================
// 公共CPU辅助 (与GL版逐行同源 — 基本与GL无关, 直接搬)
// ============================================================================
bool isWindEmitBoostType(ParticleType t) {
    // 落叶/花瓣/纸片/流光的boost豁免统一在uploadEmitterData的
    // emitFidelity 处理(与云雾/烟雾/流星同类), 此处保留判定供其余类型使用
    return t == ParticleType::Leaf || t == ParticleType::Petal
        || t == ParticleType::Dandelion || t == ParticleType::Paper
        || t == ParticleType::Spark;
}
// 「最大粒子数」是硬上限 — 所有类型(含落叶/花瓣/蒲公英/纸片/
// 流光五大加速类)活粒子数恒 ≤ em.maxParticles, 任何情况不得膨胀。
// boost只加速发射率(补员速度, 发射率<1严格不加速/流星不加速),
// 数量上限严格=参数值。
float particleEmitBoost() {
    float bass = plugins().bassBurstEmitMult();
    float breeze = getBreezeEmitMult();
    return (bass > breeze) ? bass : breeze;
}
// 发射随机数 (xorshift32; 主线程 uploadEmitterData 单点调用)
static uint32_t s_emitRng = 0x9E3779B9u;
float s_emitRand01() {
    s_emitRng ^= s_emitRng << 13; s_emitRng ^= s_emitRng >> 17; s_emitRng ^= s_emitRng << 5;
    return (float)(s_emitRng >> 8) / 16777216.0f;
}
float fireWindFactorFromEmitters(const std::vector<EmitterConfig>& emitters) {
    // #2902风主令: 火焰风感度0~2线性, 默认1.0(VS歪斜端×0.2折算=旧0.2观感)
    float wf = 1.0f;
    for (const auto& em : emitters) {
        if (em.type != (int)ParticleType::Fire) continue;
        if (em.windFactorOverride >= 0.0f) wf = em.windFactorOverride;
        break;
    }
    return std::clamp(wf, 0.0f, 2.0f);
}
// 弹体数会话上限 — 成长按活跃发射时间+20/s(对齐~1发/s的maxSize+=20节奏);
// 无烟花发射器时回落160, 重开烟花/切图重新渐进。
static float s_fwMaxSize = 160.0f; // 勿从过低起步爬出劣质头几发

// ---- DX11 小工具 ----
// FNV-1a 内容签名(与 dx11CompileShader 磁盘缓存内容寻址同哲学)
static uint64_t fnv1a(const char* s, size_t n) {
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; i++) { h ^= (uint8_t)s[i]; h *= 1099511628211ull; }
    return h;
}
// #2595 Phase3 金标准harness — splitmix64(确定性派生) + dt钉定 + 发射RNG重播原点
// (env未设置时全部零影响; 设置后CPU侧输入序列跨进程逐帧可比)
static uint64_t harnessSplitMix64(uint64_t x) {
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}
static float harnessDtPin() {
    static float v = [] {
        float r = 0.0f;
        if (const char* e = fcc::envGet("FCC_PARTICLE_DT")) r = (float)atof(e);
        return r > 0.0f ? r : 0.0f;
    }();
    return v;
}
static void harnessReseedEmitRng() { s_emitRng = 0x9E3779B9u; }

// cbuffer上传(DYNAMIC+MAP_DISCARD — GL orphan式重分配的等价零同步语义)
static void uploadCb(ID3D11Buffer* cb, const void* data, size_t bytes) {
    if (!cb || !g_dx11.context) return;
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(g_dx11.context->Map(cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        memcpy(m.pData, data, bytes);
        g_dx11.context->Unmap(cb, 0);
    }
}
// DEFAULT堆buffer CPU写入(GL glBufferSubData等价)。全量(off0&&bytes==ByteWidth)=
// UpdateSubresource(box=NULL); 部分更新=真GPU驱动实测CPU box整条蒸发(探针三卡一致,
// waterEvents帧首清零从不落地=事件洪水根因) → 走STAGING(同stride布局)读回+CPU补丁+
// CopyResource整块写回(两方向均实测落地; WARP全CPU侧平凡故win10无症)。
struct UpdStageSlot { UINT stride; size_t bytes; ID3D11Buffer* buf; };
static UpdStageSlot g_updStage[8] = {};   // 按(stride,bytes)惰性创建
static ID3D11Buffer* getUpdStage(UINT stride, size_t bytes) {
    if (!g_dx11.device || !stride) return nullptr;
    for (auto& x : g_updStage) if (x.buf && x.stride == stride && x.bytes == bytes)
        return x.buf;
    ID3D11Buffer* slotBuf = nullptr;
    UpdStageSlot* s = nullptr;
    for (auto& x : g_updStage) if (!x.buf) { s = &x; break; }
    if (!s) return nullptr;
    D3D11_BUFFER_DESC d = {};
    d.Usage = D3D11_USAGE_STAGING;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE;
    d.ByteWidth = (UINT)bytes;
    d.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    d.StructureByteStride = stride;
    if (FAILED(g_dx11.device->CreateBuffer(&d, nullptr, &slotBuf))) return nullptr;
    s->stride = stride; s->bytes = bytes; s->buf = slotBuf;
    return slotBuf;
}
// (#2540) range-clear CS — counters局部清零的驱动无关原语。
// 根因: Intel UHD驱动ClearUnorderedAccessViewUint对structured buffer UAV的
// FirstElement按16B向下对齐(独立探针drv_clearuav_test实测: 清[81..83)落
// [80..82), 清[83..87)落[80..86)) → defrag帧clear(maxLiveSlot/liveCount)错位
// → liveCount[82]永不清零每帧累加 → active虚高 → csRange=alive×2暴涨 →
// dispatch组数暴涨 → UHD620上fps崩至1-2(NVIDIA实测正常)。CS在shader内做
// 偏移, 单一全量UAV视图(FirstElement=0全驱动语义一致), 免疫view偏移怪癖。
static const char kCSClearRangeSrc[] =
    "RWStructuredBuffer<uint> cbuf : register(u0);\n"
    "cbuffer b0 { uint gFirst; uint gNum; float2 _pad; }\n"
    "[numthreads(64,1,1)] void CSMain(uint3 id : SV_DispatchThreadID) {\n"
    "    if (id.x < gNum) cbuf[gFirst + id.x] = 0u;\n"
    "}\n";
// 全量UAV缓存(FirstElement=0 — #2540: 非零FirstElement在Intel驱动上
// 16B对齐错位, 唯一全驱动一致的安全视图形态; 偏移由shader常量承载)
static void updSub(ID3D11Buffer* buf, UINT offBytes, const void* data, size_t bytes);   // 前置声明(定义于下方)
static std::map<ID3D11Buffer*, ID3D11UnorderedAccessView*> g_fullUavCache;
static ID3D11UnorderedAccessView* fullUavFor(ID3D11Buffer* buf, UINT stride) {
    auto it = g_fullUavCache.find(buf);
    if (it != g_fullUavCache.end()) return it->second;
    D3D11_BUFFER_DESC bd = {};
    buf->GetDesc(&bd);
    D3D11_UNORDERED_ACCESS_VIEW_DESC d = {};
    d.Format = DXGI_FORMAT_UNKNOWN;
    d.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    d.Buffer.FirstElement = 0;
    d.Buffer.NumElements = stride ? (bd.ByteWidth / stride) : 0;
    ID3D11UnorderedAccessView* uav = nullptr;
    if (FAILED(g_dx11.device->CreateUnorderedAccessView(buf, &d, &uav)))
        return nullptr;
    g_fullUavCache[buf] = uav;
    return uav;
}
// (#2540) clear-range CS后台编译kick — #2343/kickBgZeroFillCS同构: 无预建点
// (init线程禁Create*Shader #2217铁律) → 运行期主线程冷缓存被#2228闸门拒 →
// blob从未落盘=磁盘永远冷 → 每帧重试(磁盘miss+拒绝+CPU回退staging Map
// 同步UHD620上实测85ms×3次/帧=255ms → fps=2)。后台线程纯D3DCompile落盘
// (不建对象), 下次调用磁盘HIT主线程自建CS对象。
static std::atomic<bool> s_clearRangeBgInflight{false};
static void kickBgClearRangeCS(const char* src) {
    bool idle = false;
    if (!s_clearRangeBgInflight.compare_exchange_strong(idle, true)) return;
    std::thread([src] {
        dx11ApplyBgCompilePriority();   // bg编译线程降优先级(#11678后续令)
        ID3DBlob* b = nullptr;
        if (dx11CompileShaderEx(src, "CSMain", "cs_5_0", 0, &b) &&
            b) {
            b->Release();   // 仅编译+落盘, 产物不持有
        } else {
            LOGW("[particles] clear-range CS后台编译失败: %s\n",
                     dx11LastShaderError());
        }
        s_clearRangeBgInflight.store(false);
    }).detach();
}
// #2540: clearUavRangeDX — range清零唯一实现(旧ClearUnorderedAccessViewUint
// 路径在Intel驱动上FirstElement左移1位=计数器清零错位根因, 已整体替换;
// 见kCSClearRangeSrc头注)。CS未就绪时CPU清零(等价语义)+后台编译自愈。
static void clearUavRangeDX(ID3D11Buffer* buf, UINT stride, UINT firstElem, UINT numElem) {
    if (!buf || !g_dx11.context || !g_dx11.device || stride == 0 || numElem == 0)
        return;
    static ID3D11ComputeShader* s_cs = nullptr;
    static ID3D11Buffer* s_cb = nullptr;
    static ID3D11Device* s_dev = nullptr;   // 设备重建防御: 失配即重置
    if (s_dev != g_dx11.device) {
        if (s_cs) { s_cs->Release(); s_cs = nullptr; }
        if (s_cb) { s_cb->Release(); s_cb = nullptr; }
        for (auto& kv : g_fullUavCache) kv.second->Release();
        g_fullUavCache.clear();
        s_dev = g_dx11.device;
    }
    if (!s_cs) {
        ID3DBlob* blob = nullptr;
        if (dx11CompileShader(kCSClearRangeSrc, "CSMain", "cs_5_0", &blob) &&
            blob) {
            g_dx11.device->CreateComputeShader(blob->GetBufferPointer(),
                                               blob->GetBufferSize(), nullptr,
                                               &s_cs);
            blob->Release();
        }
        if (!s_cs) {
            static std::atomic<bool> s_crFailLogged{false};
            if (!s_crFailLogged.exchange(true))
                LOGW("[particles] clear-range CS未就绪: %s — CPU清零回退\n",
                         dx11LastShaderError());
            kickBgClearRangeCS(kCSClearRangeSrc);   // 后台编译落盘, 下次调用磁盘HIT自建(#2343同构)
            // CPU等价清零(counters为DEFAULT堆, updSub走STAGING补丁路径);
            // counters≤416B读改写代价微小, 仅CS冷启动首帧
            D3D11_BUFFER_DESC bd = {};
            buf->GetDesc(&bd);
            UINT total = bd.ByteWidth / stride;
            UINT n = (firstElem < total) ? std::min(numElem, total - firstElem) : 0;
            if (n) {
                std::vector<uint32_t> zeros(n, 0);
                updSub(buf, firstElem * stride, zeros.data(), (size_t)n * stride);
            }
            return;
        }
    }
    if (!s_cb) {
        D3D11_BUFFER_DESC cbd = {};
        cbd.Usage = D3D11_USAGE_DYNAMIC;
        cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        cbd.ByteWidth = 16;
        if (FAILED(g_dx11.device->CreateBuffer(&cbd, nullptr, &s_cb))) {
            s_cs->Release(); s_cs = nullptr;
            return;
        }
    }
    struct { uint32_t first, num; float pad[2]; } p = {firstElem, numElem, {0.f, 0.f}};
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(g_dx11.context->Map(s_cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
        return;
    memcpy(m.pData, &p, sizeof(p));
    g_dx11.context->Unmap(s_cb, 0);
    ID3D11UnorderedAccessView* uav = fullUavFor(buf, stride);
    if (!uav) return;
    g_dx11.context->CSSetShader(s_cs, nullptr, 0);
    g_dx11.context->CSSetConstantBuffers(0, 1, &s_cb);
    g_dx11.context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
    g_dx11.context->Dispatch((numElem + 63) / 64, 1, 1);
    ID3D11UnorderedAccessView* nullUav = nullptr;
    g_dx11.context->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
    g_dx11.context->CSSetShader(nullptr, nullptr, 0);
}
// (#3323) 多段清零CS — 一次dispatch清≤4段(同族kCSClearRangeSrc单段版):
// 帧首counters三段清零/逐发射器alive清零合并为单dispatch, 减少Map+dispatch
// 序列(与#2540同构: 全量UAV视图FirstElement=0, 偏移由shader常量承载)。
// 线程内t按段长度递减寻址, 落空段=直接退出(段数≤4硬编码unroll)。
static const char kCSClearRangesSrc[] =
    "RWStructuredBuffer<uint> cbuf : register(u0);\n"
    "cbuffer b0 { uint4 gR0; uint4 gR1; uint4 gR2; uint4 gR3; }\n"
    "[numthreads(64,1,1)] void CSMain(uint3 id : SV_DispatchThreadID) {\n"
    "    uint t = id.x;\n"
    "    if (t < gR0.y) { cbuf[gR0.x + t] = 0u; return; }\n"
    "    t -= gR0.y;\n"
    "    if (t < gR1.y) { cbuf[gR1.x + t] = 0u; return; }\n"
    "    t -= gR1.y;\n"
    "    if (t < gR2.y) { cbuf[gR2.x + t] = 0u; return; }\n"
    "    t -= gR2.y;\n"
    "    if (t < gR3.y) { cbuf[gR3.x + t] = 0u; return; }\n"
    "}\n";
// ranges[i]={firstElem,numElem}(≤4段, num=0段自动跳过) — 同缓冲多段单dispatch
static void clearUavRangesDX(ID3D11Buffer* buf, UINT stride,
                             const UINT (*ranges)[2], int nRanges) {
    if (!buf || !g_dx11.context || !g_dx11.device || stride == 0) return;
    if (nRanges <= 0 || nRanges > 4) return;
    static ID3D11ComputeShader* s_cs = nullptr;
    static ID3D11Buffer* s_cb = nullptr;
    static ID3D11Device* s_dev = nullptr;   // 设备重建防御: 失配即重置
    if (s_dev != g_dx11.device) {
        if (s_cs) { s_cs->Release(); s_cs = nullptr; }
        if (s_cb) { s_cb->Release(); s_cb = nullptr; }
        s_dev = g_dx11.device;
    }
    if (!s_cs) {
        ID3DBlob* blob = nullptr;
        if (dx11CompileShader(kCSClearRangesSrc, "CSMain", "cs_5_0", &blob) &&
            blob) {
            g_dx11.device->CreateComputeShader(blob->GetBufferPointer(),
                                               blob->GetBufferSize(), nullptr,
                                               &s_cs);
            blob->Release();
        }
        if (!s_cs) {
            static std::atomic<bool> s_crFailLogged{false};
            if (!s_crFailLogged.exchange(true))
                LOGW("[particles] clear-ranges CS未就绪: %s — CPU清零回退\n",
                         dx11LastShaderError());
            kickBgClearRangeCS(kCSClearRangesSrc);
            // CPU等价清零(逐段updSub, 仅CS冷启动首帧)
            for (int i = 0; i < nRanges; i++) {
                D3D11_BUFFER_DESC bd = {};
                buf->GetDesc(&bd);
                UINT total = bd.ByteWidth / stride;
                UINT first = ranges[i][0], n = ranges[i][1];
                n = (first < total) ? std::min(n, total - first) : 0;
                if (n) {
                    std::vector<uint32_t> zeros(n, 0);
                    updSub(buf, first * stride, zeros.data(), (size_t)n * stride);
                }
            }
            return;
        }
    }
    if (!s_cb) {
        D3D11_BUFFER_DESC cbd = {};
        cbd.Usage = D3D11_USAGE_DYNAMIC;
        cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        cbd.ByteWidth = 64;   // 4×uint4(段first/num)
        if (FAILED(g_dx11.device->CreateBuffer(&cbd, nullptr, &s_cb))) {
            s_cs->Release(); s_cs = nullptr;
            return;
        }
    }
    struct { uint32_t r[4][4]; } p = {};   // r[i]={first,num,0,0} ↔ shader gR0..gR3
    uint32_t total = 0;
    for (int i = 0; i < nRanges; i++) {
        p.r[i][0] = ranges[i][0];
        p.r[i][1] = ranges[i][1];
        total += ranges[i][1];
    }
    if (!total) return;
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(g_dx11.context->Map(s_cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
        return;
    memcpy(m.pData, &p, sizeof(p));
    g_dx11.context->Unmap(s_cb, 0);
    ID3D11UnorderedAccessView* uav = fullUavFor(buf, stride);
    if (!uav) return;
    g_dx11.context->CSSetShader(s_cs, nullptr, 0);
    g_dx11.context->CSSetConstantBuffers(0, 1, &s_cb);
    g_dx11.context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
    g_dx11.context->Dispatch((total + 63) / 64, 1, 1);
    ID3D11UnorderedAccessView* nullUav = nullptr;
    g_dx11.context->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
    g_dx11.context->CSSetShader(nullptr, nullptr, 0);
}
static void releaseUpdStages() {   // shutdown时释放(主线程)
    for (auto& x : g_updStage) if (x.buf) { x.buf->Release(); x.buf = nullptr; }
    for (auto& kv : g_fullUavCache) kv.second->Release();
    g_fullUavCache.clear();
}
static void updSub(ID3D11Buffer* buf, UINT offBytes, const void* data, size_t bytes) {
    if (!buf || !g_dx11.context || bytes == 0) return;
    D3D11_BUFFER_DESC bd;
    buf->GetDesc(&bd);
    if (offBytes == 0 && bytes == bd.ByteWidth) {
        g_dx11.context->UpdateSubresource(buf, 0, nullptr, data, (UINT)bytes, 0);
        return;
    }
    UINT stride = bd.StructureByteStride;
    ID3D11Buffer* stage = stride ? getUpdStage(stride, bd.ByteWidth) : nullptr;
    if (!stage) {   // 非结构化/无staging: 只能box直写(实测真GPU会丢, 调用方应避免)
        D3D11_BOX box;
        box.left = offBytes; box.right = offBytes + (UINT)bytes;
        box.top = 0; box.bottom = 1; box.front = 0; box.back = 1;
        g_dx11.context->UpdateSubresource(buf, 0, &box, data, (UINT)bytes, 0);
        return;
    }
    // RMW: GPU→staging读回(生产验证方向) → CPU补丁 → staging→GPU整块写回(v6-D实测落地)
    g_dx11.context->CopyResource(stage, buf);
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(g_dx11.context->Map(stage, 0, D3D11_MAP_WRITE, 0, &m))) return;
    memcpy((char*)m.pData + offBytes, data, bytes);
    g_dx11.context->Unmap(stage, 0);
    g_dx11.context->CopyResource(buf, stage);
}
// staging读回: CopySubresourceRegion→Map — GL GetBufferSubData同步点等价。
// (#2354防冻结) 有界等待: Map(READ|DO_NOT_WAIT)自旋≤2s — 队列楔死(驱动级
// 冻结, xin/epyc实测主循环永久卡死无日志)时放弃本次读回(返回false),
// 主线程永不阻塞; 正常GPU队列拷贝毫秒级完成零行为变化。
static bool readRangeDX(ID3D11Buffer* scratch, ID3D11Buffer* src,
                        UINT srcOff, void* out, size_t bytes) {
    if (!scratch || !src || !g_dx11.context || bytes == 0) return false;
    D3D11_BOX box;
    box.left = srcOff; box.right = srcOff + (UINT)bytes;
    box.top = 0; box.bottom = 1; box.front = 0; box.back = 1;
    g_dx11.context->CopySubresourceRegion(scratch, 0, 0, 0, 0, src, 0, &box);
    D3D11_MAPPED_SUBRESOURCE m;
    HRESULT hr;
    int spins = 0;
    while ((hr = g_dx11.context->Map(scratch, 0,
                D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m))
               == DXGI_ERROR_WAS_STILL_DRAWING) {
        if (++spins > 2000) {   // ~2s 上界: 楔死队列放弃, 防主线程冻结
            LOGW("[readback] staging回读2s未就绪, 放弃(队列积压/楔死)\n");
            return false;
        }
        Sleep(1);
    }
    if (FAILED(hr)) return false;
    memcpy(out, m.pData, bytes);
    g_dx11.context->Unmap(scratch, 0);
    return true;
}
// CS SRV/UAV 解绑(同缓冲SRV↔UAV交替前的hazard防御; 规范§5)
static void clearCsSrvs(int first, int count) {
    ID3D11ShaderResourceView* nulls[16] = {};
    if (count > 16) count = 16;
    if (count > 0) g_dx11.context->CSSetShaderResources(first, count, nulls);
}
static void clearCsUavs(int first, int count) {
    // #2597 B1: 上限8→16 (cs_compact现绑u0..u10=11槽, 清残留防
    // UAV/SRV同资源绑定冲突)
    ID3D11UnorderedAccessView* nulls[16] = {};
    UINT zeros[16] = {};
    if (count > 16) count = 16;
    if (count > 0) g_dx11.context->CSSetUnorderedAccessViews(first, count, nulls, zeros);
}
static void bindUav(int slot, ID3D11UnorderedAccessView* uav) {
    UINT zero = 0;   // initialCount(仅append/consume消费, 结构化缓冲忽略)
    g_dx11.context->CSSetUnorderedAccessViews(slot, 1, &uav, &zero);
}
// DYNAMIC cbuffer创建(ByteWidth向上取整到16B倍数)
static ID3D11Buffer* createCb(size_t bytes) {
    D3D11_BUFFER_DESC d = {};
    d.Usage = D3D11_USAGE_DYNAMIC;
    d.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    d.ByteWidth = (UINT)((bytes + 15) & ~(size_t)15);
    ID3D11Buffer* b = nullptr;
    if (FAILED(g_dx11.device->CreateBuffer(&d, nullptr, &b))) return nullptr;
    return b;
}
// 结构化缓冲创建(DEFAULT + SRV/UAV按需; stride=元素字节数)
// ⚠ 结构化视图(BUFFER维度+Format=UNKNOWN)要求MISC_BUFFER_STRUCTURED标志,
//   缺失=CreateShaderResourceView/CreateUnorderedAccessView恒E_INVALIDARG
//   (0x80070057)。
// ⚠ D3D11铁律(实测0x80070057, temp/h_d3d11_pool_test*.py): MISC_BUFFER_STRUCTURED
//   与MISC_BUFFER_ALLOW_RAW_VIEWS互斥 — 单buffer不能同时出结构化+RAW视图;
//   RAW视图落在结构化buffer上同样E_INVALIDARG。混合布局缓冲须整块化stride
//   (如luaSpawn=16B float4, waterEvents=1296B WaterEventsBuf)。
static ID3D11Buffer* createStructBuf(size_t elemBytes, size_t elemCount,
                                     const void* initData,
                                     bool wantSrv, bool wantUav) {
    D3D11_BUFFER_DESC d = {};
    d.Usage = D3D11_USAGE_DEFAULT;
    d.ByteWidth = (UINT)(elemBytes * elemCount);
    d.BindFlags = (wantSrv ? D3D11_BIND_SHADER_RESOURCE : 0)
                | (wantUav ? D3D11_BIND_UNORDERED_ACCESS : 0);
    if (wantSrv || wantUav) {
        // 结构化视图要求: MISC_BUFFER_STRUCTURED + StructureByteStride=元素
        // 字节数(MSDN: 必须设置; ByteWidth须为其倍数) — 缺失=E_INVALIDARG
        d.MiscFlags |= D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
        d.StructureByteStride = (UINT)elemBytes;
    }
    D3D11_SUBRESOURCE_DATA sd = {};
    sd.pSysMem = initData;
    ID3D11Buffer* b = nullptr;
    HRESULT hr = g_dx11.device->CreateBuffer(&d, initData ? &sd : nullptr, &b);
    if (FAILED(hr)) {
        LOGW("[particles] createStructBuf FAIL hr=0x%08X %zuB srv=%d uav=%d\n",
                 (unsigned)hr, (size_t)d.ByteWidth, wantSrv ? 1 : 0,
                 wantUav ? 1 : 0);
        return nullptr;
    }
    return b;
}
// 结构化缓冲视图 — stride由shader声明(StructuredBuffer<T>)承载, 视图仅
// 划定元素数(Format=UNKNOWN + BUFFER/BUFFER_UAV维度; stride仅用于元素计数)
static ID3D11ShaderResourceView* createStructSrv(ID3D11Buffer* buf, UINT stride) {
    if (!stride || !buf) return nullptr;
    D3D11_BUFFER_DESC bd;
    buf->GetDesc(&bd);
    D3D11_SHADER_RESOURCE_VIEW_DESC d = {};
    d.Format = DXGI_FORMAT_UNKNOWN;
    d.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    d.Buffer.FirstElement = 0;
    d.Buffer.NumElements = bd.ByteWidth / stride;
    ID3D11ShaderResourceView* srv = nullptr;
    HRESULT hr = g_dx11.device->CreateShaderResourceView(buf, &d, &srv);
    if (FAILED(hr)) {
        LOGW("[particles] createStructSrv FAIL hr=0x%08X stride=%u bytes=%u\n",
                 (unsigned)hr, stride, bd.ByteWidth);
        return nullptr;
    }
    return srv;
}
static ID3D11UnorderedAccessView* createStructUav(ID3D11Buffer* buf, UINT stride) {
    if (!stride || !buf) return nullptr;
    D3D11_BUFFER_DESC bd;
    buf->GetDesc(&bd);
    D3D11_UNORDERED_ACCESS_VIEW_DESC d = {};
    d.Format = DXGI_FORMAT_UNKNOWN;
    d.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    d.Buffer.FirstElement = 0;
    d.Buffer.NumElements = bd.ByteWidth / stride;
    d.Buffer.Flags = 0;
    ID3D11UnorderedAccessView* uav = nullptr;
    HRESULT hr = g_dx11.device->CreateUnorderedAccessView(buf, &d, &uav);
    if (FAILED(hr)) {
        LOGW("[particles] createStructUav FAIL hr=0x%08X stride=%u bytes=%u\n",
                 (unsigned)hr, stride, bd.ByteWidth);
        return nullptr;
    }
    return uav;
}
// #2597 B1: 段视图 — typeIdx[4N]四域并置buffer的per-domain子区间视图
// (FirstElement偏移; D3D11 CS 5_0 UAV上限8个 → 4列表不能各自独立UAV,
// 合并单buffer+段视图: compact绑整buf u7, draw/sort绑段视图)
static ID3D11ShaderResourceView* createStructSrvRange(ID3D11Buffer* buf, UINT stride,
                                                      UINT first, UINT count) {
    if (!stride || !buf) return nullptr;
    D3D11_SHADER_RESOURCE_VIEW_DESC d = {};
    d.Format = DXGI_FORMAT_UNKNOWN;
    d.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    d.Buffer.FirstElement = first;
    d.Buffer.NumElements = count;
    ID3D11ShaderResourceView* srv = nullptr;
    HRESULT hr = g_dx11.device->CreateShaderResourceView(buf, &d, &srv);
    if (FAILED(hr)) {
        LOGW("[particles] createStructSrvRange FAIL hr=0x%08X first=%u count=%u\n",
                 (unsigned)hr, first, count);
        return nullptr;
    }
    return srv;
}
static ID3D11UnorderedAccessView* createStructUavRange(ID3D11Buffer* buf, UINT stride,
                                                       UINT first, UINT count) {
    if (!stride || !buf) return nullptr;
    D3D11_UNORDERED_ACCESS_VIEW_DESC d = {};
    d.Format = DXGI_FORMAT_UNKNOWN;
    d.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    d.Buffer.FirstElement = first;
    d.Buffer.NumElements = count;
    d.Buffer.Flags = 0;
    ID3D11UnorderedAccessView* uav = nullptr;
    HRESULT hr = g_dx11.device->CreateUnorderedAccessView(buf, &d, &uav);
    if (FAILED(hr)) {
        LOGW("[particles] createStructUavRange FAIL hr=0x%08X first=%u count=%u\n",
                 (unsigned)hr, first, count);
        return nullptr;
    }
    return uav;
}
// ---- per-type uniform公共表TypeTables定义已迁particle_system.h(#3320) ----
static void buildTypeTablesDX(TypeTables& t) {
    static uint32_t s_ver = 0xFFFFFFFFu;
    static TypeTables s_cache;
    uint32_t v = ParticleRegistry::instance().version();
    if (s_ver != v) {
        s_ver = v;
        auto& reg = ParticleRegistry::instance();
        for (int i = 0; i < kMaxParticleTypes; i++) {
            s_cache.texBase[i] = particleTypeTexBase(i);
            s_cache.behaviorAlias[i] = (unsigned int)reg.behaviorOf(i);
            s_cache.variantCount[i] = reg.variantDomainCount(i);
            s_cache.density[i] = reg.densityOf(i);   // #2412
            s_cache.sizeScale[i] = reg.sizeScaleOf(i); // #12296
        }
    }
    t = s_cache;
}

// ---- hlsl CS编译(源经getSourceCopy锁内拷贝, 与热重载无指针竞争;
//      flags=bindings.h「§编译flag裁定」— cs_physics必须SKIP_OPTIMIZATION) ----
static bool psrcCopy(const char* relPath, std::string& out) {
    return shaderMgr::getSourceCopy(relPath, "particles", out);
}

// ============================================================================
// (#2595拆分Phase2/#2587收官) 物理8单元架构: dispatch链/单元表 (§4.1/§4.2)
// ============================================================================
// 旧单体cs_physics.hlsl已退役(#2587: 金标准2026-11-06通过后拆除回退通道 —
// 其include全部物种f段, 改任一f段→旧单体巨无霸(1.2MB级SKIP产物)×过滤/全量
// ×注入版重编=热重载"几分钟"根因; 拆分架构的编译收益被双宿主完全抵消)。
// (#2919)闪电独立类别删除 → cs_phys_light单元(物种闪电领袖t9)随之移除;
// 电场(流光sv7)电离模拟并入 cs_phys_post(species/field.hlsl)。
// 单元表(顺序=每帧dispatch序§4.2: pre→bird→fish→insect→mid→vol→fw→post)
static const char* const kPhysUnitRel[8] = {
    "hlsl/particle/cs_phys_pre.hlsl",
    "hlsl/particle/cs_phys_bird.hlsl",
    "hlsl/particle/cs_phys_fish.hlsl",
    "hlsl/particle/cs_phys_insect.hlsl",
    "hlsl/particle/cs_phys_mid.hlsl",
    "hlsl/particle/cs_phys_vol.hlsl",
    "hlsl/particle/cs_phys_fw.hlsl",
    "hlsl/particle/cs_phys_post.hlsl",
};
// 类型过滤码(§4.3.3重映射后type; -1=无过滤恒dispatch — insect/vol/fw体积小
// 无#2349历史§5.2; 物种激活=运行时决策零permutation, 缓存键恒定)
static const int kPhysUnitTypeFilter[8] = { -1, 5, 6, -1, -1, -1, -1, -1 };
// 单元dispatch必要性(运行时决策; bird/fish=激活集判定结果传入, 其余恒dispatch)
static bool physUnitActive(int unit, bool fishOn, bool birdOn) {
    if (kPhysUnitTypeFilter[unit] == 5)  return birdOn;
    if (kPhysUnitTypeFilter[unit] == 6)  return fishOn;
    return true;
}
// 就绪判定(§5.2: 8单元非空; 单元素失败=仅跳过该单元dispatch+dbgPrint D3区)
static bool physUnitsReady(ID3D11ComputeShader* const* csPhys) {
    for (int u = 0; u < 8; u++) if (!csPhys[u]) return false;
    return true;
}
// rel→单元序号(adopt换装表D5用; -1=非物理单元)
static int physUnitIndexFor(const char* rel) {
    for (int u = 0; u < 8; u++)
        if (std::strcmp(kPhysUnitRel[u], rel) == 0) return u;
    return -1;
}

// ============================================================================
// (#2597拆分§3.1/#2587收官) 发射7单元架构: 分组dispatch链/单元表
// ============================================================================
// 旧单体cs_emit.hlsl已退役(#2587: 回退通道拆除 — 其include全部发射type段,
// 双宿主重编同cs_physics; 见上方物理区退役说明)。
// 单元表(dispatch序=固定; gen在前=通用域兜底位)
static const char* const kEmitUnitRel[7] = {
    "hlsl/particle/cs_emit_gen.hlsl",    // 0: 通用域(无type/片段类型+own-domain)
    "hlsl/particle/cs_emit_spark.hlsl",  // 1: 流光(行为域4)
    "hlsl/particle/cs_emit_bird.hlsl",   // 2: 飞鸟(行为域5)
    "hlsl/particle/cs_emit_fish.hlsl",   // 3: 鱼群+fishspawn(行为域6)
    "hlsl/particle/cs_emit_snow.hlsl",   // 4: 雪雹(行为域8)
    "hlsl/particle/cs_emit_fire.hlsl",   // 5: 火焰(行为域10)
    "hlsl/particle/cs_emit_fw.hlsl",     // 6: 烟花(行为域13)
};
// 行为域(bh=behaviorAlias重映射后)→单元序号; 其余(含≥18动态域)=gen
static int emitUnitForBehavior(int bh) {
    switch (bh) {
    case 4: return 1;   // Spark
    case 5: return 2;   // Bird
    case 6: return 3;   // Fish
    case 8: return 4;   // SnowHail
    case 10: return 5;  // Fire
    case 13: return 6;  // Firework
    default: return 0;  // gen(叶/瓣/轻飘/纸/雨/闪电/云/烟/水花/水波/虫/泡泡/18+)
    }
}
// rel→发射单元序号(adopt换装表用; -1=非发射单元)
static int emitUnitIndexFor(const char* rel) {
    for (int u = 0; u < 7; u++)
        if (std::strcmp(kEmitUnitRel[u], rel) == 0) return u;
    return -1;
}
// 就绪判定: 7单元全非空才发射(行为完整性: emit漏单元=该类型本帧不出生=
// 明显回归; 编译失败时懒加载兜底持续重试, 本帧不发射保守安全)。
static bool emitUnitsAllReady(const ID3D11ComputeShader* const* units) {
    for (int u = 0; u < 7; u++) if (!units[u]) return false;
    return true;
}



// (#11678→#2595保留) 激活集变体回退 — 服务#10646渲染域过滤展开的bb族
// (fs_particle/vs_particle; (#2597 A3) cs_emit域退役宿主恒全量→退出名单;
// (#2597 B4) mesh族退役: uber(vs/fs_particle_mesh)恒全量单一版本+宿主
// (vs_mesh_*/fs_mesh_*)恒全量 → 无过滤变体可回退, 退出名单)。
// 回退逻辑原样: ①过滤版已缓存→用; ②全量版已缓存(gen恒编)→回退,
// 首跑任意组合零现场编译; ③都miss→过滤版。任意线程。
static void pickActiveVariant(const char* rel, const char* entry, const char* target,
                              UINT flags, bool baseFlavor, std::string& src,
                              std::vector<Dx11ShMacro>& macros) {
    // (#2597 B4) mesh族恒全量单一版本: 无变体回退语义(前缀恰22字符,
    // n=23会比'\0'vs'f'永不等→豁免失效, 同compileFlagsFor教训)
    if (strncmp(rel, "hlsl/particle/vs_mesh_", 22) == 0 ||
        strncmp(rel, "hlsl/particle/fs_mesh_", 22) == 0)
        return;
    if (strcmp(rel, "hlsl/particle/vs_particle_mesh.hlsl") == 0 ||
        strcmp(rel, "hlsl/particle/fs_particle_mesh.hlsl") == 0)
        return;
    if (shaderMgr::activeTypeFilesEmpty()) return;   // 空集: 过滤版==全量版
    if (dx11ShaderCachePeek(src.c_str(), entry, target, flags,
                            macros.empty() ? nullptr : &macros[0], macros.size()))
        return;                                      // ① 过滤版已缓存
    std::string full;
    bool ok = baseFlavor ? shaderMgr::getSourceCopyBaseFull(rel, full)
                         : shaderMgr::getSourceCopyFull(rel, "particles", full);
    if (!ok) return;                                 // 全量展开失败: 走过滤版
    // ② 全量版探测(宏=无): 命中则回退 — gen 预热键
    if (!dx11ShaderCachePeek(full.c_str(), entry, target, flags, nullptr, 0))
        return;                                      // ③ 都 miss: 过滤版
    src = std::move(full);
    macros.clear();
    LOGW("[particles] #11678 激活集变体回退: %s → 全量版(缓存命中)\n", rel);
}

static bool compileCSFrom(const char* relPath, ID3D11ComputeShader** out) {
    std::string src;
    if (!psrcCopy(relPath, src)) return false;
    std::vector<Dx11ShMacro> macros;   // (#2595) 物理链零宏(#2349/#11678退役, §5.2)
    ID3DBlob* blob = nullptr;
    if (!dx11CompileShaderEx(src.c_str(), "CSMain", "cs_5_0",
                             dxb::compileFlagsFor(relPath), &blob,
                             macros.empty() ? nullptr : &macros[0],
                             macros.size()) || !blob)
        return false;
    HRESULT hr = g_dx11.device
        ? g_dx11.device->CreateComputeShader(blob->GetBufferPointer(),
                                             blob->GetBufferSize(), nullptr, out)
        : E_FAIL;
    blob->Release();
    return SUCCEEDED(hr) && *out;
}
// 纯编译版(#2228铁律): 任意线程安全 — 只D3DCompile产blob写磁盘缓存,
// 零设备Create*调用; blob→Create*Shader归owner线程adopt。热重载bg/init
// 线程用; compileCSFrom仅保留给主线程懒加载兜底路径(update防御重建)。
// (#2349) buildReloadProgs已改统一并行编译, 本函数无调用方, 移除。
// 当前程序集内容签名(#2421数据驱动: FNV-1a over 组内已使用各hlsl源码,
// groupSourcePaths字典序; 空串=源缺失) — buildReloadProgs与init共用
// (GL progsSigFor的DX等价; mesh/rain/ripple/light渲染域懒编译登记即纳入)。
static std::string progsSigForDX();   // 定义于热重载段(前置声明供init)
// 内嵌zero-fill CS — glClearBufferSubData的D3D11等价(GPU端清零,
// 128MB粒子池/40MB bioGrid零CPU带宽; 编译一次owner线程缓存)
static const char kCSZeroSrc[] =
    "RWStructuredBuffer<uint> zbuf : register(u0);\n"
    "[numthreads(256,1,1)] void CSMain(uint3 id : SV_DispatchThreadID) {\n"
    "    zbuf[id.x] = 0u;\n"
    "}\n";
// (#2345) 128B槽版 — 粒子池(stride128结构化缓冲)专用: UAV的
// FirstElement/NumElements单位=128B块序号, uint版对其按uint单位分段
// =越界E_INVALIDARG尾段漏清+前段驱动宽容语义错乱。每线程清一个槽。
static const char kCSZero128Src[] =
    "struct ZSlot { uint4 v[8]; };   // 128B = 粒子槽\n"
    "RWStructuredBuffer<ZSlot> zbuf : register(u0);\n"
    "[numthreads(256,1,1)] void CSMain(uint3 id : SV_DispatchThreadID) {\n"
    "    zbuf[id.x] = (ZSlot)0;\n"
    "}\n";
// (#2345) zero-fill CS后台编译kick — #2343 kickBgCompileEmbeddedProgs同构:
// csZeroFill历史无预建点(init线程禁Create*Shader #2217铁律) → 运行期主线程
// 冷缓存被#2228闸门拒 → blob从未落盘=磁盘永远冷。后台线程纯D3DCompile
// 落盘(不建对象#2217; 不post换装 — 下次dispatch的ensureZeroFillCS磁盘
// HIT自建)。inflight守卫(非单次): 失败后下次冷dispatch可再kick自愈。
static std::atomic<bool> s_zeroFillBgInflight{false};
static void kickBgZeroFillCS() {
    bool idle = false;
    if (!s_zeroFillBgInflight.compare_exchange_strong(idle, true)) return;
    std::thread([] {
        dx11ApplyBgCompilePriority();   // (#11678后续令) bg编译线程降优先级
        ID3DBlob* b = nullptr;
        bool ok = true;
        if (dx11CompileShaderEx(kCSZeroSrc, "CSMain", "cs_5_0", 0, &b) && b) {
            b->Release();   // 仅编译+落盘, 产物不持有
        } else ok = false;
        b = nullptr;
        if (dx11CompileShaderEx(kCSZero128Src, "CSMain", "cs_5_0", 0, &b) &&
            b) {
            b->Release();
        } else ok = false;
        if (!ok)
            LOGW("[particles] zero-fill CS后台编译失败: %s\n",
                     dx11LastShaderError());
        s_zeroFillBgInflight.store(false);
    }).detach();
}
} // namespace

// (#2349→#2597 A3数据源改造) cs_physics 物种物理启用态 — 原依赖#10646
// 激活集(cs_emit_fish/bird片段名), cs_emit域退役后单源化: 本实例发射器
// 直扫(behaviorOf解析行为域; 动态类型registry注册即激活) ∪ registry动态
// 注册兜底(无发射器也备好 — spawn_batch出生路径)。
// 语义对齐原activeTypeFilesForEmitters口径: 无该域emitter=停dispatch
// (长寿命鱼群场景emitter常驻无感; 原全局激活集跨实例并集→实例自治=更
// 精确, 各自粒子池独立判定正确)。任意线程(owner)。
// (#2597) C2888: 成员函数定义须在匿名namespace外。
void ParticleSystem::csPhysSpeciesEnabled(bool& fish, bool& bird) const {
    fish = false;
    bird = false;
    auto& reg = ParticleRegistry::instance();
    for (const auto& em : emitters_) {
        int t = (int)em.type;
        if (t < 0) continue;
        if (t >= (int)ParticleType::Count) t = reg.behaviorOf(t);
        if (t == 6) fish = true;
        if (t == 5) bird = true;
    }
    if (!fish || !bird) {
        for (int t : reg.dynamicTypes()) {
            if (t < (int)ParticleType::Count) continue;  // 内置段由发射器扫描覆盖
            int b = reg.behaviorOf(t);
            if (b == 6) fish = true;
            if (b == 5) bird = true;
        }
    }
}

// ============================================================================
// GPUResources — D3D对象生命周期
// ============================================================================
void ParticleSystem::GPUResources::Buf::release() {
    if (buf) buf->Release();
    if (srv) srv->Release();
    if (uav) uav->Release();
    buf = nullptr; srv = nullptr; uav = nullptr;
}
void ParticleSystem::GPUResources::releaseMaskTextures() {
    if (groundMaskTexD) groundMaskTexD->Release();
    if (groundMaskSrv) groundMaskSrv->Release();
    if (waterMaskTexD) waterMaskTexD->Release();
    if (waterMaskSrv) waterMaskSrv->Release();
    if (waterFieldTexD) waterFieldTexD->Release();
    if (waterFieldSrv) waterFieldSrv->Release();
    if (atmosMaskTexD) atmosMaskTexD->Release();
    if (atmosMaskSrv) atmosMaskSrv->Release();
    groundMaskTexD = waterMaskTexD = waterFieldTexD = atmosMaskTexD = nullptr;
    groundMaskSrv = waterMaskSrv = waterFieldSrv = atmosMaskSrv = nullptr;
    groundMaskRes = waterMaskRes = atmosMaskRes = 0;
}
void ParticleSystem::GPUResources::releaseRenderTarget() {
    if (rtTex) rtTex->Release();
    if (rtv) rtv->Release();
    if (rtSrv) rtSrv->Release();
    if (rtDepthTex) rtDepthTex->Release();
    if (rtDsv) rtDsv->Release();
    if (rtFishTex) rtFishTex->Release();
    if (rtFishRtv) rtFishRtv->Release();
    if (rtFishSrv) rtFishSrv->Release();
    rtTex = nullptr; rtv = nullptr; rtSrv = nullptr;
    rtDepthTex = nullptr; rtDsv = nullptr;
    rtFishTex = nullptr; rtFishRtv = nullptr; rtFishSrv = nullptr;
    rtW = rtH = 0;
}
// 粒子渲染目标(规范§5: RGBA8_UNORM + 可选D24 + 鱼MRT层RGBA8) — 子任务E
// 的render()消费; init按当前屏幕尺寸创建, 尺寸变化幂等重建。
void ParticleSystem::GPUResources::ensureRenderTarget(int w, int h) {
    if (w < 1 || h < 1) return;
    if (!g_dx11.device) return;
    if (rtTex && rtW == w && rtH == h) return;
    releaseRenderTarget();
    // 主色RT(RGBA8, 预乘alpha合成链路)
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = (UINT)w; td.Height = (UINT)h;
    td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (SUCCEEDED(g_dx11.device->CreateTexture2D(&td, nullptr, &rtTex))) {
        D3D11_RENDER_TARGET_VIEW_DESC rd = {};
        rd.Format = td.Format;
        rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        g_dx11.device->CreateRenderTargetView(rtTex, &rd, &rtv);
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
        sd.Format = td.Format;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MipLevels = 1;
        g_dx11.device->CreateShaderResourceView(rtTex, &sd, &rtSrv);
    }
    // 深度D24 (鱼/纸片/不透明mesh真深度pass)
    D3D11_TEXTURE2D_DESC dd = td;
    dd.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    dd.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    if (SUCCEEDED(g_dx11.device->CreateTexture2D(&dd, nullptr, &rtDepthTex))) {
        D3D11_DEPTH_STENCIL_VIEW_DESC dsd = {};
        dsd.Format = dd.Format;
        dsd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
        g_dx11.device->CreateDepthStencilView(rtDepthTex, &dsd, &rtDsv);
    }
    // 鱼水下层MRT(SV_Target1, RGBA8)
    if (SUCCEEDED(g_dx11.device->CreateTexture2D(&td, nullptr, &rtFishTex))) {
        D3D11_RENDER_TARGET_VIEW_DESC rd = {};
        rd.Format = td.Format;
        rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        g_dx11.device->CreateRenderTargetView(rtFishTex, &rd, &rtFishRtv);
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
        sd.Format = td.Format;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MipLevels = 1;
        g_dx11.device->CreateShaderResourceView(rtFishTex, &sd, &rtFishSrv);
    }
    rtW = w; rtH = h;
}
void ParticleSystem::GPUResources::releaseAll() {
    particles.release();
    if (particleSrvFloat) { particleSrvFloat->Release(); particleSrvFloat = nullptr; }
    freeList.release();
    counters.release();
    emitters.release();
    slotEpochs.release();
    varParams.release();
    meshIdx.release();
    bbIdx.release();
    hailIdx.release();
    fishIdx.release();
    flakeIdx.release();
    typeIdx.release();    // #2597 B1: per-mesh-type四域并置整buf
    for (int i = 0; i < 4; i++) {   // 段视图(独立于整buf引用)
        SAFE_RELEASE(typeIdxSrv[i]);
        SAFE_RELEASE(typeIdxUav[i]);
    }
    aliveCounter.release();
    waterEvents.release();
    luaSpawnStage.release();
    luaSetStateStage.release();
    bioGrid.release();
    physState.release();   // (#2595拆分) 跨单元scratch PhysStateGpu[N]
    meshVerts.release();
    meshInfo.release();
    meshVarOff.release();
    hullParams.release();   // #2990 变体船体包围盒 t23
    fieldList.release();    // (#3298 refine3项15) 电场索引表
    fieldListCount.release();
    for (int i = 0; i < kMaxParticleTypes; ++i) {
        skinGpu[i].nodes.release();
        skinGpu[i].meshes.release();
        skinGpu[i].keys.release();
    }
    skinVB.release();
    skinWorlds.release();
    skinWorldCap = 0;
    SAFE_RELEASE(boneUav);
    SAFE_RELEASE(boneSrv);
    SAFE_RELEASE(boneTex);
    boneTexW = 0;
    SAFE_RELEASE(cbSkinVS);
    SAFE_RELEASE(cbSkinCS);
    SAFE_RELEASE(csSkin);
    csSkinTried = false;
    atlasPages.release();
    slotNormal.release();   // #2662 器物法线槽链接表t22
    SAFE_RELEASE(cbEnv); SAFE_RELEASE(cbPhysics); SAFE_RELEASE(cbEmit);
    SAFE_RELEASE(cbDefrag); SAFE_RELEASE(cbLuaClear); SAFE_RELEASE(cbLuaSpawn);
    SAFE_RELEASE(cbLuaSetState); SAFE_RELEASE(cbCompact); SAFE_RELEASE(cbSort);
    SAFE_RELEASE(cbFillSentinel);
    SAFE_RELEASE(cbFieldList);   // (#3298 refine3项15) 电场索引表容量CB
    SAFE_RELEASE(csDefrag);
    for (int i = 0; i < 8; i++) SAFE_RELEASE(csPhys[i]);   // (#2595拆分)物理8单元(#2919删light)
    SAFE_RELEASE(csFieldList);   // (#3298 refine3项15) 电场索引表构建CS
    for (int i = 0; i < 7; i++) SAFE_RELEASE(csEmitUnit[i]);  // (#2597拆分)发射7单元
    SAFE_RELEASE(csLuaSpawn); SAFE_RELEASE(csLuaClear);
    SAFE_RELEASE(csLuaSetState); SAFE_RELEASE(csCompact);
    SAFE_RELEASE(csMeshSort); SAFE_RELEASE(csBbSort);
    SAFE_RELEASE(csFillSentinel); SAFE_RELEASE(csZeroFill);
    SAFE_RELEASE(csZeroFill128);
    // #2669 烟雾3D体积云资源
    SAFE_RELEASE(csSmokeSplat); SAFE_RELEASE(csSmokeMerge);
    SAFE_RELEASE(vsSmokeTri); SAFE_RELEASE(psSmokeMarch); SAFE_RELEASE(psSmokeUp);
    SAFE_RELEASE(cbSmokeCloud);
    SAFE_RELEASE(smokeAccUav); SAFE_RELEASE(smokeAccSrv); SAFE_RELEASE(smokeAccBuf);
    SAFE_RELEASE(smokeAccLoUav); SAFE_RELEASE(smokeAccLoBuf);   // 十期L1半分辨率增量
    for (int i = 0; i < 2; i++) {
        SAFE_RELEASE(smokeFieldUav[i]);
        SAFE_RELEASE(smokeFieldSrv[i]);
        SAFE_RELEASE(smokeFieldTex[i]);
    }
    smokeFieldCur = 0;
    smokeGN[0] = smokeGN[1] = smokeGN[2] = 0;
    SAFE_RELEASE(smokeVolRtv); SAFE_RELEASE(smokeVolSrv); SAFE_RELEASE(smokeVolTex);
    smokeVolW = smokeVolH = 0;
    smokeCloudBroken = false;
    for (int i = 0; i < dxb::kSamplerCount; i++) SAFE_RELEASE(samplers[i]);
    SAFE_RELEASE(readScratch);
    SAFE_RELEASE(frameQuery);   // GPU积压探针(#2269)
    frameQueryPending = false;
    for (int i = 0; i < 3; i++) {   // #2328 异步回读ring
        SAFE_RELEASE(asyncRb[i].staging);
        SAFE_RELEASE(asyncRb[i].query);
        asyncRb[i].pending = false;
    }
    rbHead = 0;
    releaseRenderState();          // E域渲染资源(句柄/cb/状态对象/FXAA/ripple/diag)统一释放
    releaseMaskTextures();
    releaseRenderTarget();
    extCollisionSrv = nullptr;      // 外部挂载SRV(E桥接), 非本结构所有
    extRippleHfPhySrv = nullptr;
    extOceanSurfSrv = nullptr;      // #10284 波面信息图(非所有)
    initialized = false;
}

// ============================================================================
// 生命周期
// ============================================================================
ParticleSystem::~ParticleSystem() {
    shutdown();
}

bool ParticleSystem::init(int maxParticles) {
    if (initialized_) return true;
    // D3D11结构化缓冲字节宽度上限=2^27(134217728B); GL版1M×128B恰好等值,
    // NV驱动在恰好等值处拒绝(CreateBuffer/视图均E_INVALIDARG, 实测
    // 20261012 run6/7) — 钳到2^27-128=1048575槽(全链无2^N依赖, 容量损失1槽)。
    if (maxParticles > 1048575) maxParticles = 1048575;
    // DX11设备必须就绪(主循环 dx11WaitDevice 之后调用; 无设备=init失败
    // 由调用方重试 — GL版loadGLFuncs失败的等价物)
    if (!g_dx11.device || !g_dx11.context) {
        LOGW("[particles] init: D3D11设备未就绪\n");
        return false;
    }
    // 快照注入代数 — lua插件加载(提交注入)与粒子系统init的时序竞争:
    // init尾部比对代数补一次reload(与GL版同构, 见下方)
    unsigned initInjectGen = shaderMgr::injectGen();

    maxParticles_ = maxParticles;
    // kill脉冲槽位清空 (-1=无; 默认零初始化的0是合法发射器ID, 禁当空槽)
    for (int &k : pendingKillEmitters_)
        k = -1;
    gpu_ = new GPUResources();
    gpu_->maxParticles = maxParticles;
    // (#2595诊断) init阶段检查点计时基准(ms)
    auto dbgNowMs = [] {
        return std::chrono::duration<double, std::milli>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    };
    double tDbg0 = dbgNowMs();

    // ---- 创建粒子池(每粒子128B=32f, 规范§3; 全零=死亡态life0) ----
    // ⚠ init线程创建: 全零经CPU initData上传(CreateBuffer线程安全),
    // 禁用zero-fill CS dispatch — immediate context归主线程, init线程
    // 与主循环并发使用=未定义行为(实测崩溃根因)。
    {
        std::vector<uint8_t> zeroPool((size_t)maxParticles * 128, 0);
        // t0(VS)=同缓冲结构化SRV(stride128 Pool128块Load, D3D11禁structured+RAW
        // 双视图 — VS侧pdF按128B块内取分量, 见vs_particle*.hlsl)
        gpu_->particles.buf = createStructBuf(128, (size_t)maxParticles,
                                              zeroPool.data(), true, true);
        if (!gpu_->particles.buf) {
            LOGW("[particles] init: 粒子池buffer创建失败\n");
            shutdown(); return false;
        }
        // 三视图: UAV=stride128(CS写Particle) / SRV=stride128(CS读) /
        // SRV=stride128(VS的t0, 块Load取分量)
        gpu_->particles.uav = createStructUav(gpu_->particles.buf, 128);
        gpu_->particles.srv = createStructSrv(gpu_->particles.buf, 128);
        gpu_->particleSrvFloat = createStructSrv(gpu_->particles.buf, 128);
        if (!gpu_->particles.uav || !gpu_->particles.srv ||
            !gpu_->particleSrvFloat) {
            LOGW("[particles] init: 粒子池视图创建失败 "
                     "(uav=%p srv=%p srvRaw=%p)\n",
                     (void*)gpu_->particles.uav, (void*)gpu_->particles.srv,
                     (void*)gpu_->particleSrvFloat);
            shutdown(); return false;
        }
    }
    // ---- 创建空闲列表(uint[N]) ----
    // 初始空闲列表包含所有粒子索引
    // 逆序初始化: freeIndices[0]=N-1, ..., freeIndices[N-1]=0
    // emit从栈末尾pop → 第一个分配的是freeIndices[N-1]=0 (索引0)
    //     这样活跃粒子聚集在低索引, 提高遍历效率(test_runner/render)
    {
        std::vector<uint32_t> freeIndices((size_t)maxParticles);
        for (int i = 0; i < maxParticles; i++)
            freeIndices[(size_t)i] = (uint32_t)(maxParticles - 1 - i);
        gpu_->freeList.buf = createStructBuf(4, (size_t)maxParticles,
                                             freeIndices.data(), true, true);
        gpu_->freeList.uav = createStructUav(gpu_->freeList.buf, 4);
        gpu_->freeList.srv = createStructSrv(gpu_->freeList.buf, 4);
    }
    // ---- (#3298 refine3项15) 电场槽位紧凑索引表: RW列表+计数缓冲 ----
    // cs_phys_field_list构建(物理8单元前dispatch, InterlockedAdd计数),
    // species/field.hlsl经SRV消费; 计数每帧ClearUAV重置。
    {
        gpu_->fieldList.buf = createStructBuf(4, (size_t)maxParticles, nullptr, true, true);
        gpu_->fieldList.uav = createStructUav(gpu_->fieldList.buf, 4);
        gpu_->fieldList.srv = createStructSrv(gpu_->fieldList.buf, 4);
        uint32_t zeroCnt[1] = {0};
        gpu_->fieldListCount.buf = createStructBuf(4, 1, zeroCnt, true, true);
        gpu_->fieldListCount.uav = createStructUav(gpu_->fieldListCount.buf, 4);
        gpu_->fieldListCount.srv = createStructSrv(gpu_->fieldListCount.buf, 4);
        gpu_->cbFieldList = createCb(16);
        if (gpu_->cbFieldList) {
            float fl[4] = {(float)maxParticles, 0, 0, 0};
            uploadCb(gpu_->cbFieldList, fl, sizeof(fl));
        }
    }
    // ---- 创建计数器(uint[506]) ----
    // [0]=freeCount, [1]=aliveCount(累计死亡), [2..65]=emitterAlive[64], [66..69]=fwSfx[4],
    // [70]=fwRing, [71..80]=fwKindAlive[10], [81]=maxLiveSlot, [82]=liveCount
    // [83..86]=bio统计, [87]=schoolDisband, [88..501]=头鱼槽: 物种×9空间zone
    // (#2100多群), [502]=freeCursor(#2540头弹游标), [503..505]留余量.
    // emitterAlive 64槽与发射器缓冲容量同步(否则动态类型36变体分组
    // 发射器 em≥32 越界写踩 fwSfx/fwRing = 配额门控失效超发)。
    {
        std::vector<uint32_t> counters(dxb::kCounterU32, 0);
        counters[0] = (uint32_t)maxParticles; // freeCount
        gpu_->counters.buf = createStructBuf(4, dxb::kCounterU32,
                                             counters.data(), true, true);
        gpu_->counters.uav = createStructUav(gpu_->counters.buf, 4);
        gpu_->counters.srv = createStructSrv(gpu_->counters.buf, 4);
    }
    // ---- 每槽epoch(uint[N], 全零, 单调递增永不清零) ----
    {
        std::vector<uint32_t> zeroEpoch((size_t)maxParticles, 0);
        gpu_->slotEpochs.buf = createStructBuf(4, (size_t)maxParticles,
                                               zeroEpoch.data(), true, true);
        gpu_->slotEpochs.uav = createStructUav(gpu_->slotEpochs.buf, 4);
        gpu_->slotEpochs.srv = createStructSrv(gpu_->slotEpochs.buf, 4);
    }
    // ---- (#2595拆分§4.3) 物理单元间scratch PhysState[N] stride200(fxc实测布局) ----
    // 全零初始化=首帧alive全0(非pre单元早退; pre窗口覆盖全部dispatch线程§4.3.3);
    // 仅UAV+SRV(§5.2); u3槽绑定, FS双实例由init(maxParticles)参数化天然覆盖.
    {
        std::vector<uint8_t> zeroPhys((size_t)maxParticles * sizeof(dxb::PhysStateGpu), 0);
        gpu_->physState.buf = createStructBuf(sizeof(dxb::PhysStateGpu),
                                              (size_t)maxParticles,
                                              zeroPhys.data(), true, true);
        gpu_->physState.uav = createStructUav(gpu_->physState.buf, sizeof(dxb::PhysStateGpu));
        gpu_->physState.srv = createStructSrv(gpu_->physState.buf, sizeof(dxb::PhysStateGpu));
    }
    // ---- 生物粒子空间网格(A/B定稿: 单缓冲uint[262144*8 + N*8]) ----
    // 布局与GL binding15单SSBO逐字节同构: bioCells区 cell[c] = u32[8]
    // (0..3=ids, 4..7=info), owner区 BIO_OWNER_BASE=262144*8。
    // 全零=全部槽位空+全部owner无 — 粒子出生后由物理CS首帧claim。
    // v10p追加鸟群住户网格区(#2327 v11): [鱼cells][鱼owner][鸟cells][鸟owner]
    // (鸟cells=262144格×4槽=4MB, 槽存粒子idx+1; 鸟owner=pool×2{cell,slot+1};
    //  鸟cells基址=鱼owner区尾经uBirdGridB.w传shader, 鸟owner基址=+1048576)
    {
        const size_t nU32 = (size_t)262144 * 8 + (size_t)maxParticles * 8
                          + (size_t)262144 * 4 + (size_t)maxParticles * 2;
        // 同上: CPU initData清零(线程安全), 不走context dispatch
        std::vector<uint32_t> zeroBio(nU32, 0);
        gpu_->bioGrid.buf = createStructBuf(4, nU32, zeroBio.data(), false, true);
        gpu_->bioGrid.uav = createStructUav(gpu_->bioGrid.buf, 4);
        if (!gpu_->bioGrid.uav) {
            LOGW("[particles] init: bioGrid UAV创建失败\n");
            shutdown(); return false;
        }
    }
    // ---- Lua出生staging(structured float4 stride16, 与cs_lua_spawn的
    //      RWStructuredBuffer<float4> luaSpawn声明一致; 16B头+2048项×80B,
    //      条目访问luaSpawn[5i+1..5]) ----
    {
        std::vector<uint32_t> initZ((16 + (size_t)2048 * 80) / 4, 0);
        gpu_->luaSpawnStage.buf = createStructBuf(16, (16 + (size_t)2048 * 80) / 16,
                                                  initZ.data(), true, true);
        gpu_->luaSpawnStage.srv = createStructSrv(gpu_->luaSpawnStage.buf, 16);
        gpu_->luaSpawnStage.uav = createStructUav(gpu_->luaSpawnStage.buf, 16);
        if (!gpu_->luaSpawnStage.uav || !gpu_->luaSpawnStage.srv) {
            LOGW("[particles] init: luaSpawnStage 视图创建失败\n");
            shutdown(); return false;
        }
    }
    // ---- Lua set_state staging(structured float4 stride16; 16B头+2048项×48B) ----
    {
        std::vector<uint32_t> initZ((16 + (size_t)2048 * 48) / 4, 0);
        gpu_->luaSetStateStage.buf = createStructBuf(16, (16 + (size_t)2048 * 48) / 16,
                                                     initZ.data(), true, true);
        gpu_->luaSetStateStage.srv = createStructSrv(gpu_->luaSetStateStage.buf, 16);
        gpu_->luaSetStateStage.uav = createStructUav(gpu_->luaSetStateStage.buf, 16);
        if (!gpu_->luaSetStateStage.uav || !gpu_->luaSetStateStage.srv) {
            LOGW("[particles] init: luaSetStateStage 视图创建失败\n");
            shutdown(); return false;
        }
    }
    // ---- 创建发射器缓冲(EmitterGPU[64], 每个224字节: 14×float4) ----
    // 预分配最大64个发射器(含风场+光照/各向异性/法线+emitShift+视角/水面标志)
    // 稳定槽位: GPU下标恒==CPU数组下标, 记录数=数组大小(增删不移位);
    // 槽只增不减(freelist复用), 上限=会话内并发发射器峰值。
    {
        gpu_->emitters.buf = createStructBuf(224, dxb::kMaxEmittersGpu,
                                             nullptr, true, true);
        gpu_->emitters.uav = createStructUav(gpu_->emitters.buf, 224);
        gpu_->emitters.srv = createStructSrv(gpu_->emitters.buf, 224);
    }
    // ---- drawIndices: 双列表各=窗口最大值(maxParticles, 安全侧) ----
    auto createIdxBuf = [this](ParticleSystem::GPUResources::Buf& b) {
        b.buf = createStructBuf(4, (size_t)maxParticles_, nullptr, true, true);
        b.uav = createStructUav(b.buf, 4);
        b.srv = createStructSrv(b.buf, 4);
    };
    createIdxBuf(gpu_->meshIdx);   // mesh pass活粒子索引
    createIdxBuf(gpu_->bbIdx);     // billboard pass索引
    createIdxBuf(gpu_->hailIdx);   // 冰雹专属(#2527: t8实心变体雹/陨石mesh)
    createIdxBuf(gpu_->fishIdx);   // 鱼群(t6)专属(compact直写→直绘)
    createIdxBuf(gpu_->flakeIdx);  // 雪flake专属(#2527: t8 hv0-3 billboard, 6顶点/实例)
    // #2597 B1: per-mesh-type四域并置typeIdx(uint[4N]) — 单buffer+段视图
    // (域序: [0]=bird(t5)/[1]=insect(t16)/[2]=paper(t3)/[3]=smoke(t12),
    //  与cs_compact.hlsl/fill_sentinel的dom编码同源; D3D11 CS 5_0 UAV
    //  上限8个 → 合并是硬约束而非风格选择)
    {
        gpu_->typeIdx.buf = createStructBuf(4, (size_t)maxParticles_ * 4,
                                            nullptr, true, true);
        gpu_->typeIdx.uav = createStructUav(gpu_->typeIdx.buf, 4);   // 整buf(compact/fill)
        for (int dom = 0; dom < 4; dom++) {
            gpu_->typeIdxSrv[dom] = createStructSrvRange(
                gpu_->typeIdx.buf, 4, (UINT)maxParticles_ * dom, (UINT)maxParticles_);
            gpu_->typeIdxUav[dom] = createStructUavRange(
                gpu_->typeIdx.buf, 4, (UINT)maxParticles_ * dom, (UINT)maxParticles_);
        }
        if (!gpu_->typeIdx.uav || !gpu_->typeIdxSrv[0] || !gpu_->typeIdxUav[0]) {
            LOGW("[particles] init: typeIdx视图创建失败\n");
            shutdown(); return false;
        }
    }
    // 分类活数计数(uint[16]≥9成员36B: mesh/bb/hail/fish/flake/bird/insect/
    // paper/smoke alive, 帧首清零compact累加;
    // stride4视图按成员字节偏移访问, [0].birdAlive=byte20 等)
    {
        uint32_t initAlive[16] = {};   // 全零(≥shader块64B, GL同构)
        gpu_->aliveCounter.buf = createStructBuf(4, 16, initAlive, true, true);
        gpu_->aliveCounter.uav = createStructUav(gpu_->aliveCounter.buf, 4);
        gpu_->aliveCounter.srv = createStructSrv(gpu_->aliveCounter.buf, 4);
    }
    // 水面事件: uint[4+256*4], [0]=计数, 其后每事件 4 个 uint 位型 float。
    // 物理CS触水事件原子append; dx11ripples::cs_drop_events 以 SRV 直读展开。
    {
        gpu_->waterEvents.buf = createStructBuf(4, 4 + 256 * 4, nullptr, true, true);
        gpu_->waterEvents.uav = createStructUav(gpu_->waterEvents.buf, 4);
        gpu_->waterEvents.srv = createStructSrv(gpu_->waterEvents.buf, 4);
        if (!gpu_->waterEvents.uav || !gpu_->waterEvents.srv) {
            LOGW("[particles] init: waterEvents UAV/SRV创建失败\n");
            shutdown(); return false;
        }
    }
    // ---- CPU回读中转(STAGING 2KB: 计数器小片读/compact计数/事件头) ----
    {
        D3D11_BUFFER_DESC d = {};
        d.Usage = D3D11_USAGE_STAGING;
        d.ByteWidth = 2048;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        g_dx11.device->CreateBuffer(&d, nullptr, &gpu_->readScratch);
    }
    // GPU积压探针(#2269): EVENT查询, update()帧首End/下帧首轮询。
    // 只Create不End — immediate context归主线程使用(#2217/#2228同源),
    // 首个update帧发标记并跳过1帧, 即可覆盖init线程排入的GPU风暴。
    {
        D3D11_QUERY_DESC qd = {};
        qd.Query = D3D11_QUERY_EVENT;
        g_dx11.device->CreateQuery(&qd, &gpu_->frameQuery);
    }
    // 异步回读ring(#2328): 3槽×432B — 快照包布局(见submitAsyncReadbacks):
    // off0=counters[80..87](32B) off32=counters[0..87](352B)
    // off384=aliveCounter(36B, 9分类活数#2597 B1)
    // (#3016) waterEvents 不再回读 — 由 dx11ripples cs_drop_events GPU 直读
    {
        D3D11_BUFFER_DESC d = {};
        d.Usage = D3D11_USAGE_STAGING;
        d.ByteWidth = 432;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        D3D11_QUERY_DESC qd = {};
        qd.Query = D3D11_QUERY_EVENT;
        for (int i = 0; i < 3; i++) {
            g_dx11.device->CreateBuffer(&d, nullptr, &gpu_->asyncRb[i].staging);
            g_dx11.device->CreateQuery(&qd, &gpu_->asyncRb[i].query);
        }
    }
    LOGD("[pinit#2595] buffers OK (+%.0fms)\n", dbgNowMs() - tDbg0);
    // ---- cbuffer(b0=Env; b1=各CS Params, 结构见particle_dx11_bindings.h) ----
    gpu_->cbEnv = createCb(sizeof(dxb::EnvParams));
    gpu_->cbPhysics = createCb(sizeof(dxb::PhysicsParams));
    gpu_->cbEmit = createCb(sizeof(dxb::EmitParams));
    gpu_->cbDefrag = createCb(sizeof(dxb::DefragParams));
    gpu_->cbLuaClear = createCb(sizeof(dxb::LuaClearParams));
    gpu_->cbLuaSpawn = createCb(sizeof(dxb::LuaSpawnParams));
    gpu_->cbLuaSetState = createCb(sizeof(dxb::LuaSetStateParams));
    gpu_->cbCompact = createCb(sizeof(dxb::CompactParams));
    gpu_->cbSort = createCb(sizeof(dxb::MeshSortParams)); // mesh288B/bb32B共用(取大)
    gpu_->cbFillSentinel = createCb(sizeof(dxb::FillSentinelParams));
    // ---- 采样器(表2D: s0 linear+clamp / s1 point+clamp / s2 linear+wrap /
    //      s3 linear+mirror; 启动创建4个静态sampler) ----
    {
        D3D11_SAMPLER_DESC sd = {};
        sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
        sd.MinLOD = 0; sd.MaxLOD = D3D11_FLOAT32_MAX;
        auto mk = [&](D3D11_FILTER f, D3D11_TEXTURE_ADDRESS_MODE a) {
            sd.Filter = f;
            sd.AddressU = sd.AddressV = sd.AddressW = a;
            ID3D11SamplerState* s = nullptr;
            g_dx11.device->CreateSamplerState(&sd, &s);
            return s;
        };
        gpu_->samplers[dxb::kSmpLinearClamp] = mk(D3D11_FILTER_MIN_MAG_MIP_LINEAR,
                                                  D3D11_TEXTURE_ADDRESS_CLAMP);
        gpu_->samplers[dxb::kSmpPointClamp] = mk(D3D11_FILTER_MIN_MAG_MIP_POINT,
                                                 D3D11_TEXTURE_ADDRESS_CLAMP);
        gpu_->samplers[dxb::kSmpLinearWrap] = mk(D3D11_FILTER_MIN_MAG_MIP_LINEAR,
                                                 D3D11_TEXTURE_ADDRESS_WRAP);
        gpu_->samplers[dxb::kSmpLinearMirror] = mk(D3D11_FILTER_MIN_MAG_MIP_LINEAR,
                                                   D3D11_TEXTURE_ADDRESS_MIRROR);
    }
    // ---- per-variant参数buffer(registry快照=内置默认/零回归基准) ----
    LOGD("[pinit#2595] cb/sampler OK (+%.0fms)\n", dbgNowMs() - tDbg0);
    initVariantParamsFromRegistry();
    ensureVariantBuffer();
    // buffer刚以initData=最新快照创建, 无需再上传(且init线程禁碰context
    // — uploadVariantParamsDX走updSub, 仅owner主线程可用); 直接清脏标。
    variantDirty_.exchange(false);
    // ---- #2990 变体船体包围盒buffer(t23; mesh展平时填充, 此处只建空表) ----
    ensureHullBuffer();
    hullDirty_.exchange(false);
    // ---- 渲染目标(RGBA8+D24+鱼MRT; 子任务E消费) — 全分辨率(#10813 风主令
    // 恢复; P3半分已否决, 与render()处同规则, 详见该处注释) ----
    gpu_->ensureRenderTarget(std::max(screenW_, 1), std::max(screenH_, 1));
    LOGD("[pinit#2595] variant/RT OK (+%.0fms)\n", dbgNowMs() - tDbg0);
    // ---- 程序集构建(#2217/#2228铁律: init线程只D3DCompile产blob,
    //      Create*Shader归主线程首帧ensureAdoptInitProgs换装 —
    //      Create*Shader与主线程Present并发在NVIDIA驱动有崩溃路径,
    //      实锤nvwgf2umx驱动线程C0000005; blob编译经磁盘缓存,
    //      内容寻址自动失效) ----
    // injectGen收敛循环: lua注入在编译期间再前进时重编(旧"补跑
    // reloadPrograms"的等价, 但init线程不再adopt=不再Create*)。
    for (;;) {
        LOGD("[pinit#2595] progs build begin (+%.0fms injectGen=%u)\n",
                 dbgNowMs() - tDbg0, shaderMgr::injectGen());
        if (!buildReloadProgs(pendingAdoptInit_)) {
            LOGW("[particles] init: 程序集编译失败: %s\n",
                     dx11LastShaderError());
            shutdown();
            return false;
        }
        LOGD("[pinit#2595] progs build done (+%.0fms)\n", dbgNowMs() - tDbg0);
        if (shaderMgr::injectGen() == initInjectGen) break;
        LOGD("[particles] init: injectGen %u→%u 前进, 重编pending\n",
                 initInjectGen, shaderMgr::injectGen());
        initInjectGen = shaderMgr::injectGen();
        pendingAdoptInit_.release();   // 上轮产物丢弃, 按新注入重编
    }
    // ---- 统计缓冲/页号表(E域render期上传; 预创建挂载) ----
    {
        gpu_->atlasPages.buf = createStructBuf(4, dxb::kAtlasPageSlots,
                                               nullptr, true, false);
        gpu_->atlasPages.srv = createStructSrv(gpu_->atlasPages.buf, 4);
        // #2662: 器物法线槽链接表(t22; 初值-1全表由render帧首SubData上传)
        gpu_->slotNormal.buf = createStructBuf(4, dxb::kAtlasPageSlots,
                                               nullptr, true, false);
        gpu_->slotNormal.srv = createStructSrv(gpu_->slotNormal.buf, 4);
    }

    gpu_->initialized = true;
    initialized_ = true;
    stats_.maxParticles = maxParticles;
    // pending blob就绪标记(release序): 主线程ensureAdoptInitProgs首帧
    // 消费换装(blob→Create*Shader×N+swap, 毫秒级一次性); 换装前CS未
    // 就绪, 粒子帧由ensure门控跳过。progsSig_基准由adopt成功推进
    // (旧init直设基准段删除)。
    pendingInitReady_.store(true, std::memory_order_release);
    LOGI("[particles] DX11 init OK (maxP=%d, 池=%.1fMB bioGrid=%.1fMB, "
             "程序集blob待主线程换装)\n",
             maxParticles, maxParticles * 128.0 / 1048576.0,
             ((double)262144 * 8 * 4 + (double)maxParticles * 32.0) / 1048576.0);
    return true;
}

void ParticleSystem::shutdown() {
    // #2260: 热重载后台编译线程先回收(join)再清资源 — 线程可能仍持
    // buildReloadProgs 局部产物(与gpu_释放无竞争, 但join保证析构安全)。
    if (reloadWorker_.joinable()) reloadWorker_.join();
    reloadBusy_.store(false, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lk(reloadMtx_);
        pendingReload_.release();   // 未消费产物残留清理(防泄漏)
    }
    pendingReloadReady_.store(false, std::memory_order_relaxed);
    // #2217: init pending blob残留清理(早退路径也须清, 防泄漏)
    pendingAdoptInit_.release();
    pendingInitReady_.store(false, std::memory_order_relaxed);
    // (#2517) WARP后台Create线程先回收(join) — 线程持adopt_引用, 必须先join
    adoptBgJoin();
    // #2233: adopt分帧半成品清理(此刻adopt_必inactive — pending未就绪时
    // 主线程无从begin; 就绪后init线程不再shutdown; 析构时主线程已停)
    if (adopt_.active) {
        for (auto* p : adopt_.created) if (p) p->Release();
        adopt_.n.release();
        adopt_ = AdoptState{};
    }
    if (!initialized_) return;
    releaseUpdStages();   // (#2354) RMW staging + range UAV缓存释放(主线程)
    if (gpu_) {
        gpu_->releaseAll();
        delete gpu_;
        gpu_ = nullptr;
    }
    luaPipelines_.shutdown();   // xgl管线清场(CPU状态; GL对象由其内部自管)
    clearGroundMask();
    clearWaterMask();
    clearAtmosMask();
    // GL水波sim销毁 → DX域: rippleSimReady_复位(E的sim状态机随之复位)
    rippleSimReady_ = false;
    initialized_ = false;
    for (int i = 0; i < kMaxParticleTypes; ++i) skinClock_[i] = SkinClock{};
    emitters_.clear();
    emitterFreeList_.clear();
    ++emittersEpoch_;   // (#2281 I8) 集合整体重建代际(shutdown/reset)
    LOGD("[aqDiag] shutdown epoch→%u\n", emittersEpoch_);
}

// 复用常量缓冲(GL ensureUBO等价 — 预创建避免每帧alloc)
void ParticleSystem::ensureUBO() {
    // DX11域: 全部cbuffer已在init创建(见GPUResources), 此处保留调用点
    // 与GL同构; 缺失时兜底重建(防御)。
    if (!gpu_ || !g_dx11.device) return;
    if (!gpu_->cbEnv) gpu_->cbEnv = createCb(sizeof(dxb::EnvParams));
    if (!gpu_->cbPhysics) gpu_->cbPhysics = createCb(sizeof(dxb::PhysicsParams));
    if (!gpu_->cbEmit) gpu_->cbEmit = createCb(sizeof(dxb::EmitParams));
}

// F#2173: RT产出查询 — 主循环合成直通消费(SRV生命周期归本系统)
bool ParticleSystem::queryRenderTargetDX(ID3D11ShaderResourceView** outMain,
                                         ID3D11ShaderResourceView** outFish,
                                         int* w, int* h) {
    if (!gpu_ || !gpu_->rtSrv || gpu_->rtW <= 0) {
        if (outMain) *outMain = nullptr;
        if (outFish) *outFish = nullptr;
        if (w) *w = 0;
        if (h) *h = 0;
        return false;
    }
    if (outMain) *outMain = gpu_->rtSrv;
    if (outFish) *outFish = gpu_->rtFishSrv;
    if (w) *w = gpu_->rtW;
    if (h) *h = gpu_->rtH;
    return true;
}

// ============================================================================
// zero-fill CS(glClearBufferSubData等价) — GPU端清零零CPU带宽
// ============================================================================
void ParticleSystem::ensureZeroFillCS() {
    if (!g_dx11.device || !gpu_) return;
    if (gpu_->csZeroFill && gpu_->csZeroFill128) return;
    // (#2345) 运行期常见=冷缓存被#2228闸门拒(主线程禁同步编译),
    // 非shader错误; 调用方(dispatchZeroFillDX)负责CPU回退+kick自愈。
    // ⚠禁static: 数组持有&gpu_->csZeroFill, 而粒子系统会shutdown→init
    // 重建(档位切换1048575↔262144实测两代), static捕获首代指针=悬垂写
    // (第二代CS永远null=每轮"CS未就绪"死循环, #2345 diag实测)。
    const struct { const char* src; ID3D11ComputeShader** dst;
                   const char* tag; } kZf[] = {
        { kCSZeroSrc, &gpu_->csZeroFill, "uint(stride4)" },
        { kCSZero128Src, &gpu_->csZeroFill128, "ZSlot(stride128)" },
    };
    for (const auto& e : kZf) {
        if (*e.dst) continue;
        ID3DBlob* blob = nullptr;
        if (!dx11CompileShader(e.src, "CSMain", "cs_5_0", &blob) || !blob) {
            LOGW("[particles] zero-fill CS(%s)同步建未成: %s\n", e.tag,
                     dx11LastShaderError());
            continue;
        }
        HRESULT chr = g_dx11.device->CreateComputeShader(
            blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, e.dst);
        if (FAILED(chr) || !*e.dst)   // (#2345诊断) 缓存DXBC无效/设备态
            LOGW("[particles] zero-fill CS(%s) Create失败 hr=0x%08X "
                     "blobSize=%zu\n",
                     e.tag, (unsigned)chr, blob->GetBufferSize());
        blob->Release();
    }
}
void ParticleSystem::dispatchZeroFillDX(ID3D11Buffer* buf, UINT byteLen) {
    if (!gpu_ || !buf || !g_dx11.context || byteLen < 4) return;
    // (#2361四轮) WARP软件设备: GPU zero-fill链路致命(win10 VM实测铁证×3) —
    // ①运行期kick后全链路成功(UAV OK+dispatch执行)→设备移除0x887A0005
    //   呈现链冻结黑屏(2/2稳定复现) ②启动期热缓存UAV创建即E_OUTOFMEMORY
    //   黑屏(09:31:54 removed=0但present死) ③07:39"52鱼成功"实为CS编译失败
    //   侥幸跳过(垃圾池数据无害: freeList/counters由killAll的CPU updSub权威
    //   重建, 未分配槽不参与模拟/渲染)。WARP=系统内存软件光栅, CPU清零
    //   语义完全等价零设备风险: 低档池+bioGrid≈33.5MB一次性(killAll本为重
    //   操作); 高档128MB≈数百ms可接受(卡顿代价换不死设备)。
    if (dx11IsWarpSoftwareAdapter()) {
        std::vector<unsigned char> zeros(byteLen, 0);
        updSub(buf, 0, zeros.data(), byteLen);
        return;
    }
    // #10112残留根因修复(#2345): csZeroFill历史无预建点, 运行期冷缓存被
    // #2228拒 → 旧代码此处静默return = killAll清零从未执行(旧粒子残留/
    // 新旧同槽互踩)。现: 热缓存HIT即建(主线程Create*合规); 冷缓存回退
    // CPU清零(#2361四轮实证语义等价)+kick后台落盘自愈(下次GPU路径恢复)。
    ensureZeroFillCS();
    if (!gpu_->csZeroFill || !gpu_->csZeroFill128) {
        static std::atomic<bool> s_zfCpuFallbackLogged{false};
        if (!s_zfCpuFallbackLogged.exchange(true))
            LOGW("[particles] zero-fill CS未就绪(uint=%d slot128=%d),"
                     " 本轮CPU清零回退+后台编译自愈\n",
                     gpu_->csZeroFill ? 1 : 0,
                     gpu_->csZeroFill128 ? 1 : 0);
        kickBgZeroFillCS();
        std::vector<unsigned char> zeros(byteLen, 0);
        updSub(buf, 0, zeros.data(), byteLen);
        return;
    }
    // (#2345) UAV元素单位=资源StructureByteStride — 粒子池stride128的
    // FirstElement/NumElements是128B块序号(旧代码按uint单位分段: 尾段
    // 越界E_INVALIDARG=尾32MB漏清, 前段超元素总数为驱动宽容假象语义
    // 错乱); bioGrid stride4单位恰好=uint与旧逻辑同。CS按stride选用。
    D3D11_BUFFER_DESC bd = {};
    buf->GetDesc(&bd);
    const UINT stride = bd.StructureByteStride;
    if ((stride != 4 && stride != 128) || bd.ByteWidth < byteLen) {
        // 防御: 未预期stride/长度不符 → CPU清零保语义
        static std::atomic<bool> s_zfStrideWarned{false};
        if (!s_zfStrideWarned.exchange(true))
            LOGW("[zero-fill] 未预期缓冲 stride=%u bw=%u len=%u,"
                     " CPU清零回退\n",
                     stride, bd.ByteWidth, byteLen);
        std::vector<unsigned char> zeros(byteLen, 0);
        updSub(buf, 0, zeros.data(), byteLen);
        return;
    }
    // 分段清零: Dispatch x维度上限65535(D3D11硬限制) — 留一半余量取
    // 32768组/段(实测恰为65535组的段也被丢)。每段独立UAV视图
    // (FirstElement=段起点**元素序号**, RWStructuredBuffer在视图内从0
    // 重编号); 尾组越界写被NumElements边界丢弃(安全)。
    ID3D11ComputeShader* cs = (stride == 4) ? gpu_->csZeroFill
                                            : gpu_->csZeroFill128;
    const UINT totalElems = byteLen / stride;        // 元素单位(uint或128B块)
    const UINT kMaxGroups = 32768u;                  // Dispatch x上限65535的一半
    const UINT elemsPerSeg = kMaxGroups * 256u;      // 每段元素数
    g_dx11.context->CSSetShader(cs, nullptr, 0);
    UINT done = 0;
    while (done < totalElems) {
        UINT n = (totalElems - done < elemsPerSeg) ? (totalElems - done)
                                                   : elemsPerSeg;
        D3D11_UNORDERED_ACCESS_VIEW_DESC d = {};
        d.Format = DXGI_FORMAT_UNKNOWN;
        d.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        d.Buffer.FirstElement = done;               // 段起点(元素单位)
        d.Buffer.NumElements = n;
        d.Buffer.Flags = 0;
        ID3D11UnorderedAccessView* uav = nullptr;
        HRESULT uhr = g_dx11.device->CreateUnorderedAccessView(buf, &d, &uav);
        if (FAILED(uhr) || !uav) {
            // (#2354) 附设备移除原因 — 区分真OOM与设备已移除的衍生失败
            LOGW("[zero-fill] UAV FAIL hr=0x%08X removed=0x%08X "
                     "first=%u n=%u stride=%u bytes=%u\n",
                      (unsigned)uhr,
                      g_dx11.device
                          ? (unsigned)g_dx11.device->GetDeviceRemovedReason()
                          : 0u,
                      done, n, stride, byteLen);
            break;
        }
        bindUav(0, uav);
        g_dx11.context->Dispatch((n + 255) / 256, 1, 1);
        uav->Release();   // 临时视图即刻释放(引用计数安全)
        done += n;
    }
    clearCsUavs(0, 8);
}

// ============================================================================
// 图集/变体参数
// ============================================================================
void ParticleSystem::setAtlasUVs(const float* uvs, int count) {
    if (count > 512) count = 512;   // 512槽(TEX_SLOT_CAPACITY)
    memcpy(atlasUVs_, uvs, (size_t)count * 4 * sizeof(float));
    atlasCount_ = count;
}

void ParticleSystem::setAtlasPages(const int* pages, int count) {
    // 页号表同步(单页全0无害 — 层0); render期上传到gpu_->atlasPages(E)
    if (count > 512) count = 512;
    if (count > 0) memcpy(atlasPages_, pages, (size_t)count * sizeof(int));
}

// #2662: 槽→器物法线槽链接(worker线程写; render帧锁内快照上传t22)
void ParticleSystem::setSlotNormalLink(int slot, int normalSlot) {
    if (slot < 0 || slot >= 512) return;
    std::lock_guard<std::mutex> lk(slotNormalMtx_);
    slotNormal_[slot] = normalSlot;
}

// ============================================================================
// per-variant Shader参数(动态注册/修改; t13/u5缓冲)
// ============================================================================
void ParticleSystem::setVariantParams(int type, int variantIdx,
                                      const float shape[4], const float fallA[4],
                                      const float fallB[4], const float user[4]) {
    if (type < 0 || type >= kMaxParticleTypes || variantIdx < 0 ||
        variantIdx >= kMaxVariantsPerType) return;
    int off = (type * kMaxVariantsPerType + variantIdx) * 4 * 4;   // 4×vec4/变体(+user通道)
    {
        std::lock_guard<std::mutex> lk(variantMtx_);
        if (shape) memcpy(&variantParams_[off + 0],  shape,  4 * sizeof(float));
        if (fallA) memcpy(&variantParams_[off + 4],  fallA,  4 * sizeof(float));
        if (fallB) memcpy(&variantParams_[off + 8],  fallB,  4 * sizeof(float));
        if (user)  memcpy(&variantParams_[off + 12], user,   4 * sizeof(float));
    }
    variantDirty_.store(true);
}

void ParticleSystem::initVariantParamsFromRegistry() {
    auto& reg = ParticleRegistry::instance();
    std::lock_guard<std::mutex> lk(variantMtx_);
    for (int t = 0; t < kMaxParticleTypes; t++) {
        VariantParams snap[kMaxVariantsPerType];
        reg.snapshotParams(t, snap);
        // 未注册类型 snapshot 填默认 VariantParams{} = 零回归基准
        // (shape=(0,1,1,0) / fallA=(1,1,0,0) / fallB=(0,0,1,1) / user=(0,0,0,0))
        int off = t * kMaxVariantsPerType * 4 * 4;   // 4×vec4/变体
        for (int v = 0; v < kMaxVariantsPerType; v++) {
            memcpy(&variantParams_[off + v * 16 + 0],  snap[v].shape,  16);
            memcpy(&variantParams_[off + v * 16 + 4],  snap[v].fallA,  16);
            memcpy(&variantParams_[off + v * 16 + 8],  snap[v].fallB,  16);
            memcpy(&variantParams_[off + v * 16 + 12], snap[v].user,   16);
        }
    }
    variantDirty_.store(true);
}

void ParticleSystem::ensureVariantBuffer() {
    if (gpu_->varParams.buf || !g_dx11.device) return;
    std::lock_guard<std::mutex> lk(variantMtx_);
    if (gpu_->varParams.buf) return;   // 双检
    // float4[type*1024 + variant*4 + i] — 64类型×256变体×4vec4 = 1MB
    gpu_->varParams.buf = createStructBuf(16,
        (size_t)kMaxParticleTypes * kMaxVariantsPerType * 4,
        variantParams_, true, true);
    gpu_->varParams.srv = createStructSrv(gpu_->varParams.buf, 16);
    gpu_->varParams.uav = createStructUav(gpu_->varParams.buf, 16);
}

void ParticleSystem::uploadVariantParamsDX() {
    if (!gpu_->varParams.buf) return;
    std::lock_guard<std::mutex> lk(variantMtx_);
    updSub(gpu_->varParams.buf, 0, variantParams_, sizeof(variantParams_));
}

// #2990 变体浮力船体包围盒 (t23; float4[type*256+variant]=(rx,yMin,yMax,rz)
// 局部单位域) — setMeshData展平时按变体区间计算, 块体浮力按真实几何吃水/排水。
void ParticleSystem::ensureHullBuffer() {
    if (gpu_->hullParams.buf || !g_dx11.device) return;
    gpu_->hullParams.buf = createStructBuf(16,
        (size_t)kMaxParticleTypes * kMaxVariantsPerType, hullParams_, true, false);
    if (gpu_->hullParams.buf)
        gpu_->hullParams.srv = createStructSrv(gpu_->hullParams.buf, 16);
}

void ParticleSystem::uploadHullParamsDX() {
    if (!gpu_->hullParams.buf) return;
    updSub(gpu_->hullParams.buf, 0, hullParams_, sizeof(hullParams_));
}

// GPU缓冲回读诊断 — 实现于 particle_system_dx11_render.cpp (readRangeDX
// staging基建旁, GL 1027-1043逐行对应: meshVarOff窗口72B/meshVerts窗口32B)

void ParticleSystem::collectAtlasSlots(std::vector<int>& out) const {
    TypeTables tt;
    buildTypeTablesDX(tt);
    for (const auto& e : emitters_) {
        if (e.type < 0 || e.type >= kMaxParticleTypes) continue;   // 死槽不算
        const int base = tt.texBase[e.type];
        if (base < 0) continue;
        if (e.textureIndex >= 0) {   // 锁变体: 单槽
            out.push_back(variantAtlasSlot(base, e.textureIndex));
            continue;
        }
        int n = tt.variantCount[e.type];   // 随机模式: GPU按变体域选槽
        if (n <= 0) n = builtinAtlasVariants(base);
        for (int v = 0; v < n; v++) out.push_back(variantAtlasSlot(base, v));
    }
}

void ParticleSystem::setMeshData(const ParticleMesh* meshes, int count) {
    if (!meshes || count <= 0) return;
    // #2654: 媒体前台期(视频/动图)让路 — CPU mesh库数据已由调用方更新,
    // GPU VB/表重建排队(requestMeshLibraryUpload), 退出媒体后每帧泵统一付账。
    if (mediaForegroundBusy()) { requestMeshLibraryUpload(); return; }
    // 展平所有mesh顶点到一个大缓冲
    // 每顶点 2个vec4 = [xyz, u] [v, nx, ny, nz]
    std::vector<float> flatData;
    std::vector<float> skinFlat;
    int totalVerts = 0;
    bool anySkin = false;
    for (int i = 0; i < count && i < kMaxParticleTypes; i++) {
        const auto& m = meshes[i];
        if (!m.skinIdx.empty() && m.skinIdx.size() == m.vertices.size() * 4 &&
            m.skinW.size() == m.skinIdx.size())
            anySkin = true;
    }
    auto pushSkin = [&](const ParticleMesh& mesh, size_t idx) {
        bool ok = anySkin && mesh.skinIdx.size() == mesh.vertices.size() * 4 &&
                  mesh.skinW.size() == mesh.skinIdx.size() &&
                  idx * 4 + 3 < mesh.skinIdx.size();
        if (!ok) {
            for (int k = 0; k < 8; ++k) skinFlat.push_back(0.f);
            return;
        }
        for (int k = 0; k < 4; ++k)
            skinFlat.push_back((float)mesh.skinIdx[idx * 4 + k]);
        for (int k = 0; k < 4; ++k)
            skinFlat.push_back(mesh.skinW[idx * 4 + k]);
    };

    for (int i = 0; i < count && i < kMaxParticleTypes; i++) {
        meshOffsets_[i] = totalVerts;
        // 按索引展开为flat non-indexed顶点(实例化绘制需要)
        const auto& mesh = meshes[i];
        if (!mesh.indices.empty()) {
            meshCounts_[i] = (int)mesh.indices.size();
            // type内全局索引(uint32域, 97K+顶点fbx来源) —
            // 展开流=按索引顺序重排的顶点(直通索引时=顶点原序)
            for (uint32_t idx : mesh.indices) {
                if (idx < mesh.vertices.size()) {
                    auto& v = mesh.vertices[idx];
                    flatData.push_back(v.x); flatData.push_back(v.y); flatData.push_back(v.z);
                    flatData.push_back(v.u);
                    flatData.push_back(v.v); flatData.push_back(v.nx); flatData.push_back(v.ny);
                    flatData.push_back(v.nz);
                    if (anySkin) pushSkin(mesh, idx);
                }
            }
        } else {
            // 无索引, 直接按顶点顺序
            meshCounts_[i] = (int)mesh.vertices.size();
            for (size_t vi = 0; vi < mesh.vertices.size(); ++vi) {
                auto& v = mesh.vertices[vi];
                flatData.push_back(v.x); flatData.push_back(v.y); flatData.push_back(v.z);
                flatData.push_back(v.u);
                flatData.push_back(v.v); flatData.push_back(v.nx); flatData.push_back(v.ny);
                flatData.push_back(v.nz);
                if (anySkin) pushSkin(mesh, vi);
            }
        }
        totalVerts += meshCounts_[i];
    }
    meshTotalVerts_ = totalVerts;

    if (!g_dx11.device) return;
    // 创建/更新顶点缓冲(float4流, t4)
    gpu_->meshVerts.release();
    gpu_->meshVerts.buf = flatData.empty()
        ? nullptr
        : createStructBuf(16, flatData.size() / 4, flatData.data(), true, false);
    if (gpu_->meshVerts.buf)
        gpu_->meshVerts.srv = createStructSrv(gpu_->meshVerts.buf, 16);
    if (!anySkin || skinFlat.size() < 8) skinFlat.assign(8, 0.f);
    gpu_->skinVB.release();
    gpu_->skinVB.buf = createStructBuf(16, skinFlat.size() / 4, skinFlat.data(),
                                       true, false);
    if (gpu_->skinVB.buf)
        gpu_->skinVB.srv = createStructSrv(gpu_->skinVB.buf, 16);

    // 创建/更新meshInfo缓冲(int4[64] — 动态类型) + 非均匀变体偏移表(t11)
    int info[kMaxParticleTypes * 4] = {};
    // 非均匀变体偏移表 — 各变体tri数自由, 不要求一致!
    //   表布局 18项/变体×16变体 → 变体域256(动态类型大变体域):
    //   [type*258+v](v=0..255) + [256]=总数 + [257]=max; VS寻址*258
    int vOff[kMaxParticleTypes * 258];
    for (int i = 0; i < kMaxParticleTypes * 258; i++) vOff[i] = 0;
    for (int i = 0; i < count && i < kMaxParticleTypes; i++) {
        const auto& mesh = meshes[i];
        if (mesh.variantOffsets.size() >= 2) {
            int nVar = (int)mesh.variantOffsets.size() - 1;   // 末项=总数
            if (nVar > kMaxVariantsPerType) nVar = kMaxVariantsPerType;
            int maxV = 0;
            for (int v = 0; v <= nVar; v++) {
                int start = mesh.variantOffsets[v];
                int end = (v < nVar) ? mesh.variantOffsets[v + 1]
                                     : mesh.variantOffsets[nVar];
                if (v < kMaxVariantsPerType) vOff[i * 258 + v] = start;
                int span = end - start;
                if (span > maxV) maxV = span;
            }
            vOff[i * 258 + 256] = mesh.variantOffsets[nVar];
            vOff[i * 258 + 257] = maxV;
            meshVarMaxVerts_[i] = maxV;                      // draw count上限
            if (i >= 17 && logDebugEnabled()) {   // #2077诊断: 动态类型表上传
                std::string os;
                for (int k = 0; k <= nVar && k < 8; ++k)
                    os += std::to_string(mesh.variantOffsets[k]) + ",";
                LOGD("[pmesh] smd t=%d idx=%d nvo=%d offs=%s varMax=%d\n",
                         i, meshCounts_[i], (int)mesh.variantOffsets.size(),
                         os.c_str(), maxV);
            }
            // 负值=VS偏移表模式+mesh变体数(VS钳mvidx防越表) —
            // 鱼群=单chunk基础mesh(1变体)而粒子携带物种texIdx62-66,
            // fvidx=texIdx-base须钳界, 否则fvidx≥1查零宽偏移(nv≤0)
            // 只有小鱼显示; z≤0表模式门控语义(0=无表默认)
            info[i * 4 + 2] = -nVar;
        } else {
            meshVarMaxVerts_[i] = 0;                          // 均匀模式
        }
    }
    // #2990 变体船体包围盒 (t23): 声明水中密度的类型按真实mesh几何计算
    // hull=(rx,yMin,yMax,rz) 局部单位域 — 块体浮力据此定吃水线/排水量,
    // 取代 size/2 球近似(瓶子/木箱/球同浮态=漂浮观感根因)。展开流每顶点
    // 8float=[x,y,z,u][v,nx,ny,nz]; 变体区间=偏移表(动态类型)或均匀步长。
    for (int i = 0; i < count && i < kMaxParticleTypes; i++) {
        const auto& hm = meshes[i];
        int cnt = meshCounts_[i];
        int base = meshOffsets_[i];
        if (cnt <= 0) continue;
        if (ParticleRegistry::instance().densityOf(i) <= 0.0f) continue;
        bool offMode = hm.variantOffsets.size() >= 2;
        int nVar = offMode ? (int)hm.variantOffsets.size() - 1
                           : ParticleRegistry::instance().variantDomainCount(i);
        if (nVar <= 0) nVar = 1;
        if (nVar > kMaxVariantsPerType) nVar = kMaxVariantsPerType;
        int span = offMode ? 0 : (cnt + nVar - 1) / nVar;
        for (int v = 0; v < nVar; v++) {
            int s = offMode ? hm.variantOffsets[v] : v * span;
            int e = offMode ? hm.variantOffsets[v + 1]
                            : (std::min)(cnt, (v + 1) * span);
            if (e <= s) continue;
            float mnx = 1e9f, mxx = -1e9f, mny = 1e9f, mxy = -1e9f;
            float mnz = 1e9f, mxz = -1e9f;
            for (int k = s; k < e; k++) {
                size_t o = ((size_t)base + (size_t)k) * 8;
                if (o + 2 >= flatData.size()) break;
                float x = flatData[o], y = flatData[o + 1], z = flatData[o + 2];
                if (x < mnx) mnx = x;
                if (x > mxx) mxx = x;
                if (y < mny) mny = y;
                if (y > mxy) mxy = y;
                if (z < mnz) mnz = z;
                if (z > mxz) mxz = z;
            }
            if (mxy <= mny) continue;
            float* h = &hullParams_[(i * kMaxVariantsPerType + v) * 4];
            h[0] = (std::max)(std::abs(mnx), std::abs(mxx));
            h[1] = mny;
            h[2] = mxy;
            h[3] = (std::max)(std::abs(mnz), std::abs(mxz));
        }
    }
    hullDirty_.store(true);

    gpu_->meshVarOff.release();
    gpu_->meshVarOff.buf = createStructBuf(4, kMaxParticleTypes * 258,
                                           vOff, true, false);
    gpu_->meshVarOff.srv = createStructSrv(gpu_->meshVarOff.buf, 4);
    for (int i = 0; i < kMaxParticleTypes; i++) {
        info[i * 4]     = meshOffsets_[i];
        info[i * 4 + 1] = meshCounts_[i];
        // .w = uvRaw标志(1=来源原生UV, VS/FS跳过内置UV分区动画/
        // 皮肤路径, 由注入代码按原生UV自绘) — 上传端单源写, 渲染端只读。
        if (i < count) info[i * 4 + 3] = meshes[i].sceneContact ? 2 : (meshes[i].uvRaw ? 1 : 0);
    }
    // 昆虫type=16: .z = 每variant展开顶点数 (meshVerts按indices展开, 必须用indices数而非顶点数!)
    // variantOffsets非空时.z=0 (VS走偏移表模式, 上方已置0)
    if (meshVarMaxVerts_[5]  == 0) info[5 * 4 + 2]  = meshCounts_[5] / 10;   // 飞鸟: 10种独立mesh
    if (meshVarMaxVerts_[16] == 0) info[16 * 4 + 2] = meshCounts_[16] / 10;
    // 雪雹(t8)/鱼群(t6) 同构十变体合并mesh
    if (meshVarMaxVerts_[8]  == 0) info[8 * 4 + 2]  = meshCounts_[8] / 10;
    if (meshVarMaxVerts_[6]  == 0) info[6 * 4 + 2]  = meshCounts_[6] / 10;
    gpu_->meshInfo.release();
    gpu_->meshInfo.buf = createStructBuf(16, kMaxParticleTypes, info, true, false);
    gpu_->meshInfo.srv = createStructSrv(gpu_->meshInfo.buf, 16);
    // [E-挂载点] mesh/rain渲染程序(vs/fs_particle_mesh等)由子任务E在
    // particle_system_dx11_render.cpp懒编译(render()消费)
    // 打印mesh数据统计
    for (int i = 0; i < kMaxParticleTypes; i++) {
        if (meshCounts_[i] > 0)
            LOGD("[particles] mesh[%d]: offset=%d count=%d\n", i, meshOffsets_[i], meshCounts_[i]);
    }
    LOGI("[particles] mesh total verts=%d\n", meshTotalVerts_);
}

// ---- (#3082 P0 开图卡顿根除) mesh库上传两阶段化 ----
// 阶段1(工作线程): flatData/skinFlat/vOff/info/hull 纯CPU构建(29MB级, ~200-400ms)
// 阶段2(主线程帧泵): createStructBuf×4+状态表交换(~20ms) — SLOW帧 982ms→≤50ms。
// 拷贝入参在发起线程(与mesh库更新同线程=顺序安全); Registry查询(densityOf/
// variantDomainCount)仅在开图注册稳定后发起(build期间无注册写)。
void ParticleSystem::kickMeshBlobBuild(std::vector<ParticleMesh> meshes) {
    if (meshes.empty()) return;
    // 防重入: 上一轮build中→丢弃本次(调用方下次数据变化重发)
    if (meshBlobBuilding_.load(std::memory_order_acquire)) return;
    meshBlobBuilding_.store(true, std::memory_order_release);
    meshBlobReady_.store(false, std::memory_order_release);
    meshBlobPending_.reset();
    std::thread([this, m = std::move(meshes)]() {
        std::unique_ptr<MeshUploadBlob> blob(new MeshUploadBlob());
        const int count = (int)m.size();
        // --- 以下照搬 setMeshData 的CPU段(1576-1751), 输出全写blob(值语义) ---
        std::vector<float>& flatData = blob->flatData;
        std::vector<float>& skinFlat = blob->skinFlat;
        int totalVerts = 0;
        bool anySkin = false;
        for (int i = 0; i < count && i < kMaxParticleTypes; i++) {
            const auto& mm = m[i];
            if (!mm.skinIdx.empty() && mm.skinIdx.size() == mm.vertices.size() * 4 &&
                mm.skinW.size() == mm.skinIdx.size())
                anySkin = true;
        }
        auto pushSkin = [&](const ParticleMesh& mesh, size_t idx) {
            bool ok = anySkin && mesh.skinIdx.size() == mesh.vertices.size() * 4 &&
                      mesh.skinW.size() == mesh.skinIdx.size() &&
                      idx * 4 + 3 < mesh.skinIdx.size();
            if (!ok) {
                for (int k = 0; k < 8; ++k) skinFlat.push_back(0.f);
                return;
            }
            for (int k = 0; k < 4; ++k)
                skinFlat.push_back((float)mesh.skinIdx[idx * 4 + k]);
            for (int k = 0; k < 4; ++k)
                skinFlat.push_back(mesh.skinW[idx * 4 + k]);
        };
        for (int i = 0; i < count && i < kMaxParticleTypes; i++) {
            blob->meshOffsets[i] = totalVerts;
            const auto& mesh = m[i];
            if (!mesh.indices.empty()) {
                blob->meshCounts[i] = (int)mesh.indices.size();
                for (uint32_t idx : mesh.indices) {
                    if (idx < mesh.vertices.size()) {
                        auto& v = mesh.vertices[idx];
                        flatData.push_back(v.x); flatData.push_back(v.y); flatData.push_back(v.z);
                        flatData.push_back(v.u);
                        flatData.push_back(v.v); flatData.push_back(v.nx); flatData.push_back(v.ny);
                        flatData.push_back(v.nz);
                        if (anySkin) pushSkin(mesh, idx);
                    }
                }
            } else {
                blob->meshCounts[i] = (int)mesh.vertices.size();
                for (size_t vi = 0; vi < mesh.vertices.size(); ++vi) {
                    auto& v = mesh.vertices[vi];
                    flatData.push_back(v.x); flatData.push_back(v.y); flatData.push_back(v.z);
                    flatData.push_back(v.u);
                    flatData.push_back(v.v); flatData.push_back(v.nx); flatData.push_back(v.ny);
                    flatData.push_back(v.nz);
                    if (anySkin) pushSkin(mesh, vi);
                }
            }
            totalVerts += blob->meshCounts[i];
        }
        blob->totalVerts = totalVerts;
        if (!anySkin || skinFlat.size() < 8) skinFlat.assign(8, 0.f);
        // vOff变体偏移表 + info
        blob->info.assign(kMaxParticleTypes * 4, 0);
        blob->vOff.assign(kMaxParticleTypes * 258, 0);
        for (int i = 0; i < count && i < kMaxParticleTypes; i++) {
            const auto& mesh = m[i];
            if (mesh.variantOffsets.size() >= 2) {
                int nVar = (int)mesh.variantOffsets.size() - 1;
                if (nVar > kMaxVariantsPerType) nVar = kMaxVariantsPerType;
                int maxV = 0;
                for (int v = 0; v <= nVar; v++) {
                    int start = mesh.variantOffsets[v];
                    int end = (v < nVar) ? mesh.variantOffsets[v + 1]
                                         : mesh.variantOffsets[nVar];
                    if (v < kMaxVariantsPerType) blob->vOff[i * 258 + v] = start;
                    int span = end - start;
                    if (span > maxV) maxV = span;
                }
                blob->vOff[i * 258 + 256] = mesh.variantOffsets[nVar];
                blob->vOff[i * 258 + 257] = maxV;
                blob->meshVarMaxVerts[i] = maxV;
                if (i >= 17 && logDebugEnabled()) {
                    std::string os;
                    for (int k = 0; k <= nVar && k < 8; ++k)
                        os += std::to_string(mesh.variantOffsets[k]) + ",";
                    LOGD("[pmesh] smd t=%d idx=%d nvo=%d offs=%s varMax=%d\n",
                             i, blob->meshCounts[i], (int)mesh.variantOffsets.size(),
                             os.c_str(), maxV);
                }
                blob->info[i * 4 + 2] = -nVar;
            } else {
                blob->meshVarMaxVerts[i] = 0;
            }
        }
        // hull变体船体包围盒(读flatData)
        blob->hull.assign((size_t)kMaxParticleTypes * kMaxVariantsPerType * 4, 0.f);
        for (int i = 0; i < count && i < kMaxParticleTypes; i++) {
            const auto& hm = m[i];
            int cnt = blob->meshCounts[i];
            int base = blob->meshOffsets[i];
            if (cnt <= 0) continue;
            if (ParticleRegistry::instance().densityOf(i) <= 0.0f) continue;
            bool offMode = hm.variantOffsets.size() >= 2;
            int nVar = offMode ? (int)hm.variantOffsets.size() - 1
                               : ParticleRegistry::instance().variantDomainCount(i);
            if (nVar <= 0) nVar = 1;
            if (nVar > kMaxVariantsPerType) nVar = kMaxVariantsPerType;
            int span = offMode ? 0 : (cnt + nVar - 1) / nVar;
            for (int v = 0; v < nVar; v++) {
                int s = offMode ? hm.variantOffsets[v] : v * span;
                int e = offMode ? hm.variantOffsets[v + 1]
                                : (std::min)(cnt, (v + 1) * span);
                if (e <= s) continue;
                float mnx = 1e9f, mxx = -1e9f, mny = 1e9f, mxy = -1e9f;
                float mnz = 1e9f, mxz = -1e9f;
                for (int k = s; k < e; k++) {
                    size_t o = ((size_t)base + (size_t)k) * 8;
                    if (o + 2 >= flatData.size()) break;
                    float x = flatData[o], y = flatData[o + 1], z = flatData[o + 2];
                    if (x < mnx) mnx = x;
                    if (x > mxx) mxx = x;
                    if (y < mny) mny = y;
                    if (y > mxy) mxy = y;
                    if (z < mnz) mnz = z;
                    if (z > mxz) mxz = z;
                }
                if (mxy <= mny) continue;
                float* h = &blob->hull[(i * kMaxVariantsPerType + v) * 4];
                h[0] = (std::max)(std::abs(mnx), std::abs(mxx));
                h[1] = mny;
                h[2] = mxy;
                h[3] = (std::max)(std::abs(mnz), std::abs(mxz));
            }
        }
        // info表尾段(1738-1751同源)
        for (int i = 0; i < kMaxParticleTypes; i++) {
            blob->info[i * 4]     = blob->meshOffsets[i];
            blob->info[i * 4 + 1] = blob->meshCounts[i];
            if (i < count) blob->info[i * 4 + 3] = m[i].sceneContact ? 2 : (m[i].uvRaw ? 1 : 0);
        }
        if (blob->meshVarMaxVerts[5]  == 0) blob->info[5 * 4 + 2]  = blob->meshCounts[5] / 10;
        if (blob->meshVarMaxVerts[16] == 0) blob->info[16 * 4 + 2] = blob->meshCounts[16] / 10;
        if (blob->meshVarMaxVerts[8]  == 0) blob->info[8 * 4 + 2]  = blob->meshCounts[8] / 10;
        if (blob->meshVarMaxVerts[6]  == 0) blob->info[6 * 4 + 2]  = blob->meshCounts[6] / 10;
        // --- 移交主线程(release/acquire栅栏) ---
        meshBlobPending_ = std::move(blob);
        meshBlobReady_.store(true, std::memory_order_release);
        meshBlobBuilding_.store(false, std::memory_order_release);
    }).detach();
}

ParticleSystem::MeshUploadBlob* ParticleSystem::takeMeshBlobIfReady() {
    if (!meshBlobReady_.load(std::memory_order_acquire)) return nullptr;
    return meshBlobPending_.release();   // 所有权移交主线程(调用方delete)
}

void ParticleSystem::applyMeshUploadBlob(const MeshUploadBlob& blob) {
    if (!g_dx11.device) return;
    // 状态表交换(主线程独占写)
    memcpy(meshOffsets_, blob.meshOffsets, sizeof(meshOffsets_));
    memcpy(meshCounts_, blob.meshCounts, sizeof(meshCounts_));
    memcpy(meshVarMaxVerts_, blob.meshVarMaxVerts, sizeof(meshVarMaxVerts_));
    meshTotalVerts_ = blob.totalVerts;
    memcpy(hullParams_, blob.hull.data(), sizeof(hullParams_));
    hullDirty_.store(true);
    // GPU对象快提交(4 buffer+SRV, ~10-20ms)
    gpu_->meshVerts.release();
    gpu_->meshVerts.buf = blob.flatData.empty()
        ? nullptr
        : createStructBuf(16, blob.flatData.size() / 4, blob.flatData.data(), true, false);
    if (gpu_->meshVerts.buf)
        gpu_->meshVerts.srv = createStructSrv(gpu_->meshVerts.buf, 16);
    gpu_->skinVB.release();
    gpu_->skinVB.buf = createStructBuf(16, blob.skinFlat.size() / 4,
                                       blob.skinFlat.data(), true, false);
    if (gpu_->skinVB.buf)
        gpu_->skinVB.srv = createStructSrv(gpu_->skinVB.buf, 16);
    gpu_->meshVarOff.release();
    gpu_->meshVarOff.buf = createStructBuf(4, kMaxParticleTypes * 258,
                                           blob.vOff.data(), true, false);
    gpu_->meshVarOff.srv = createStructSrv(gpu_->meshVarOff.buf, 4);
    gpu_->meshInfo.release();
    gpu_->meshInfo.buf = createStructBuf(16, kMaxParticleTypes, blob.info.data(),
                                         true, false);
    gpu_->meshInfo.srv = createStructSrv(gpu_->meshInfo.buf, 16);
    for (int i = 0; i < kMaxParticleTypes; i++) {
        if (meshCounts_[i] > 0)
            LOGD("[particles] mesh[%d]: offset=%d count=%d\n",
                     i, meshOffsets_[i], meshCounts_[i]);
    }
    LOGI("[particles] mesh total verts=%d\n", meshTotalVerts_);
}

bool ParticleSystem::applyMeshUploadBlobIfReady() {
    std::unique_ptr<MeshUploadBlob> b(takeMeshBlobIfReady());
    if (!b) return false;
    applyMeshUploadBlob(*b);
    return true;
}

// ---- #2605 morph target模块(vs_morph): 声明表→t20增量流/t21元数据 ----
void ParticleSystem::setMorphData(int type, uint32_t variantMask,
                                  int wMinMilli,
                                  const std::vector<std::vector<float>>& targets) {
    if (type < 0 || type >= kMaxParticleTypes) return;
    if (variantMask == 0 || targets.empty()) return;
    {
        std::lock_guard<std::mutex> lk(morphMtx_);
        morphDecl_[type].mask = variantMask;
        morphDecl_[type].wMin = wMinMilli;
        morphDecl_[type].deltas = targets;
    }
    // #2654按需门: 媒体前台期(粒子不渲染)或无活发射器 → GPU重建排队,
    // 粒子真要渲染时才付账(多次声明合并为一次重建)。CPU声明表已落, 语义不变。
    if (mediaForegroundBusy() || !hasLiveEmitters()) { morphRebuildPending_.store(true); return; }
    rebuildMorphGpu();
}

void ParticleSystem::flushDeferredMorph() {
    if (!morphRebuildPending_.load()) return;
    if (mediaForegroundBusy() || !hasLiveEmitters()) return;   // 仍未需要 → 继续让路
    morphRebuildPending_.store(false);   // 多次声明合并为一次重建
    rebuildMorphGpu();
}

void ParticleSystem::rebuildMorphGpu() {
    if (!gpu_) return;
    std::vector<int> info(kMaxParticleTypes * 8);
    std::vector<float> vb;
    {
        std::lock_guard<std::mutex> lk(morphMtx_);
        for (int t = 0; t < kMaxParticleTypes; t++) {
            const MorphDecl& d = morphDecl_[t];
            // A行: x=vbBase顶点(-1=未声明) y=位图 z=target数 w=wMin‰
            info[t * 8 + 0] = -1;
            if (!d.valid()) continue;
            int tc = std::min((int)d.deltas.size(), 4);
            int base = (int)(vb.size() / 8);
            info[t * 8 + 0] = base;
            info[t * 8 + 1] = (int)(d.mask & 0xFFFF);
            info[t * 8 + 2] = tc;
            info[t * 8 + 3] = d.wMin;
            // B行: 各target域起始顶点偏移(位图升序)
            int off = 0;
            for (int k = 0; k < 4; k++) {
                info[t * 8 + 4 + k] = (k < tc) ? off : 0;
                if (k < tc) off += (int)d.deltas[k].size() / 8;
            }
            for (int k = 0; k < tc; k++)
                vb.insert(vb.end(), d.deltas[k].begin(), d.deltas[k].end());
        }
    }
    if (!g_dx11.device) return;
    gpu_->morphVB.release();
    if (!vb.empty()) {
        gpu_->morphVB.buf = createStructBuf(16, vb.size() / 4, vb.data(),
                                            true, false);
        if (gpu_->morphVB.buf)
            gpu_->morphVB.srv = createStructSrv(gpu_->morphVB.buf, 16);
    }
    gpu_->morphInfo.release();
    gpu_->morphInfo.buf = createStructBuf(16, kMaxParticleTypes * 2,
                                          info.data(), true, false);
    if (gpu_->morphInfo.buf)
        gpu_->morphInfo.srv = createStructSrv(gpu_->morphInfo.buf, 16);
    LOGI("[particles] morph rebuilt: vb=%d float4, decls active\n",
             (int)(vb.size() / 4));
}

void ParticleSystem::setGpuSkin(int type, const GpuSkinAsset* asset,
                                const float* rootColMajor, bool autoPlay) {
    if (!gpu_ || type < 0 || type >= kMaxParticleTypes) return;
    // 鱼群/鱼类扩展的动画在 vs_fish_*。骨骼数据写进来会占掉绑定顶点。
    if (ParticleRegistry::instance().behaviorOf(type) == 6)
        asset = nullptr;
    auto& slot = gpu_->skinGpu[type];
    slot.nodes.release();
    slot.meshes.release();
    slot.keys.release();
    skinClock_[type] = SkinClock{};
    if (!asset || !asset->valid() || !g_dx11.device) return;
    auto upload = [](ID3D11Buffer*& buf, ID3D11ShaderResourceView*& srv,
                     size_t stride, size_t count, const void* data) {
        buf = createStructBuf(stride, count, data, true, false);
        if (buf) srv = createStructSrv(buf, (UINT)stride);
        return buf && srv;
    };
    if (!upload(slot.nodes.buf, slot.nodes.srv, sizeof(SkinNodeGpu),
                asset->nodes.size(), asset->nodes.data()))
        return;
    SkinMeshGpu dummyMesh{};
    const void* meshPtr = asset->meshes.empty() ? (const void*)&dummyMesh
                                                 : asset->meshes.data();
    size_t meshN = asset->meshes.empty() ? 1 : asset->meshes.size();
    if (!upload(slot.meshes.buf, slot.meshes.srv, sizeof(SkinMeshGpu), meshN, meshPtr)) {
        slot.nodes.release();
        return;
    }
    float z4[4] = {};
    const void* keyPtr = asset->keys.size() >= 4 ? asset->keys.data() : (const void*)z4;
    size_t keyN = asset->keys.size() >= 4 ? asset->keys.size() / 4 : 1;
    if (!upload(slot.keys.buf, slot.keys.srv, 16, keyN, keyPtr)) {
        slot.nodes.release();
        slot.meshes.release();
        return;
    }
    SkinClock& c = skinClock_[type];
    c.active = true;
    c.autoPlay = autoPlay;
    c.loop = true;
    c.nodeCount = asset->nodeCount;
    c.meshCount = asset->meshCount;
    c.matrixCount = asset->matrixCount;
    c.clips.resize(asset->clips.size());
    for (size_t i = 0; i < asset->clips.size(); ++i) {
        c.clips[i].frame0 = asset->clips[i].frame0;
        c.clips[i].frameCount = asset->clips[i].frameCount;
        c.clips[i].duration = asset->clips[i].duration;
        c.clips[i].fps = asset->clips[i].fps;
    }
    if (rootColMajor) memcpy(c.root, rootColMajor, sizeof(c.root));
}

void ParticleSystem::setGpuSkinTime(int type, int clip, float timeSec, bool loop) {
    if (type < 0 || type >= kMaxParticleTypes) return;
    SkinClock& c = skinClock_[type];
    if (!c.active || c.clips.empty()) return;
    if (clip < 0) clip = 0;
    if (clip >= (int)c.clips.size()) clip = (int)c.clips.size() - 1;
    c.clip = clip;
    c.loop = loop;
    float dur = c.clips[(size_t)c.clip].duration;
    if (dur > 1e-6f) {
        if (loop) {
            timeSec = std::fmod(timeSec, dur);
            if (timeSec < 0) timeSec += dur;
        } else {
            if (timeSec < 0) timeSec = 0;
            if (timeSec > dur) timeSec = dur;
        }
    } else {
        timeSec = 0;
    }
    c.time = timeSec;
}

void ParticleSystem::tickGpuSkin(float dt) {
    for (int t = 0; t < kMaxParticleTypes; ++t) {
        SkinClock& c = skinClock_[t];
        if (!c.active || !c.autoPlay || c.clips.empty()) continue;
        if (c.clip < 0 || c.clip >= (int)c.clips.size()) continue;
        float dur = c.clips[(size_t)c.clip].duration;
        if (dur <= 1e-6f) continue;
        c.time += dt;
        if (c.loop) {
            c.time = std::fmod(c.time, dur);
            if (c.time < 0) c.time += dur;
        } else if (c.time > dur) {
            c.time = dur;
        } else if (c.time < 0) {
            c.time = 0;
        }
    }
}

void ParticleSystem::dispatchGpuSkin() {
    if (!gpu_ || !g_dx11.device || !g_dx11.context) return;
    auto* ctx = g_dx11.context;
    ID3D11ShaderResourceView* unbindSrv = nullptr;
    ctx->VSSetShaderResources(dxb::kTMeshSkin, 1, &unbindSrv);
    ctx->VSSetShaderResources(dxb::kTBonePalette, 1, &unbindSrv);

    struct SkinPoseCB {
        int32_t nodeCount, meshCount, frame0, frameCount;
        float time, fps, duration, pad0;
        int32_t row, doLoop, matrixCount, pad2;
        float r0[4], r1[4], r2[4], r3[4];
    };
    static_assert(sizeof(SkinPoseCB) == 112, "SkinPoseCB");

    auto ensureBone = [&](int matrixCount) {
        int needW = std::max(4, matrixCount * 4);
        if (gpu_->boneTex && gpu_->boneTexW >= needW && gpu_->boneSrv && gpu_->boneUav)
            return true;
        SAFE_RELEASE(gpu_->boneUav);
        SAFE_RELEASE(gpu_->boneSrv);
        SAFE_RELEASE(gpu_->boneTex);
        gpu_->boneTexW = 0;
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = (UINT)needW;
        td.Height = (UINT)kMaxParticleTypes;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr, &gpu_->boneTex)))
            return false;
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
        sd.Format = td.Format;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MipLevels = 1;
        D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
        ud.Format = td.Format;
        ud.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
        if (FAILED(g_dx11.device->CreateShaderResourceView(gpu_->boneTex, &sd, &gpu_->boneSrv)) ||
            FAILED(g_dx11.device->CreateUnorderedAccessView(gpu_->boneTex, &ud, &gpu_->boneUav))) {
            SAFE_RELEASE(gpu_->boneUav);
            SAFE_RELEASE(gpu_->boneSrv);
            SAFE_RELEASE(gpu_->boneTex);
            return false;
        }
        gpu_->boneTexW = needW;
        float zero[4] = {};
        ctx->ClearUnorderedAccessViewFloat(gpu_->boneUav, zero);
        return true;
    };
    auto ensureWorlds = [&](int nodeCount) {
        int need = std::max(4, nodeCount * 4);
        if (gpu_->skinWorlds.uav && gpu_->skinWorldCap >= need) return true;
        gpu_->skinWorlds.release();
        gpu_->skinWorldCap = 0;
        gpu_->skinWorlds.buf = createStructBuf(16, (size_t)need, nullptr, false, true);
        if (!gpu_->skinWorlds.buf) return false;
        gpu_->skinWorlds.uav = createStructUav(gpu_->skinWorlds.buf, 16);
        if (!gpu_->skinWorlds.uav) {
            gpu_->skinWorlds.release();
            return false;
        }
        gpu_->skinWorldCap = need;
        return true;
    };

    if (!gpu_->cbSkinVS) gpu_->cbSkinVS = createCb(sizeof(int32_t) * kMaxParticleTypes * 4);

    int32_t info[kMaxParticleTypes * 4] = {};
    int maxM = 1;
    bool any = false;
    for (int t = 0; t < kMaxParticleTypes; ++t) {
        if (!skinClock_[t].active) continue;
        // 行为域6是 VS 体轴动画, 不进骨骼调色板
        if (ParticleRegistry::instance().behaviorOf(t) == 6) continue;
        any = true;
        if (skinClock_[t].matrixCount > maxM) maxM = skinClock_[t].matrixCount;
    }
    // 没有骨骼类型(纯鱼群/jpg)时不编译姿态CS、不建骨骼纹理、不绑 t19/t38。
    // 鱼pass的 VS 只读 mesh 绑定顶点。b3 仍上传全零, 避免未绑定常量是垃圾值。
    if (any) {
        if (!gpu_->csSkin && !gpu_->csSkinTried) {
            gpu_->csSkinTried = true;
            if (!compileCSFrom("hlsl/particle/cs_skin_pose.hlsl", &gpu_->csSkin))
                LOGW("[particles] cs_skin_pose 编译失败\n");
        }
        if (!gpu_->cbSkinCS) gpu_->cbSkinCS = createCb(sizeof(SkinPoseCB));
        if (gpu_->csSkin && gpu_->cbSkinCS && ensureBone(maxM)) {
            for (int t = 0; t < kMaxParticleTypes; ++t) {
                SkinClock& c = skinClock_[t];
                auto& slot = gpu_->skinGpu[t];
                if (!c.active || c.clips.empty() || !slot.nodes.srv || !slot.meshes.srv ||
                    !slot.keys.srv)
                    continue;
                if (ParticleRegistry::instance().behaviorOf(t) == 6) continue;
                if (c.clip < 0 || c.clip >= (int)c.clips.size()) c.clip = 0;
                if (!ensureWorlds(c.nodeCount)) continue;
                const SkinClipClock& cl = c.clips[(size_t)c.clip];
                SkinPoseCB cb{};
                cb.nodeCount = c.nodeCount;
                cb.meshCount = c.meshCount;
                cb.frame0 = cl.frame0;
                cb.frameCount = cl.frameCount;
                cb.time = c.time;
                cb.fps = cl.fps;
                cb.duration = cl.duration;
                cb.row = t;
                cb.doLoop = c.loop ? 1 : 0;
                cb.matrixCount = c.matrixCount;
                memcpy(cb.r0, c.root + 0, 16);
                memcpy(cb.r1, c.root + 4, 16);
                memcpy(cb.r2, c.root + 8, 16);
                memcpy(cb.r3, c.root + 12, 16);
                uploadCb(gpu_->cbSkinCS, &cb, sizeof(cb));
                ctx->CSSetShader(gpu_->csSkin, nullptr, 0);
                ctx->CSSetConstantBuffers(0, 1, &gpu_->cbSkinCS);
                ID3D11ShaderResourceView* srvs[3] = {slot.nodes.srv, slot.meshes.srv, slot.keys.srv};
                ctx->CSSetShaderResources(0, 3, srvs);
                ID3D11UnorderedAccessView* uavs[2] = {gpu_->boneUav, gpu_->skinWorlds.uav};
                UINT counts[2] = {0, 0};
                ctx->CSSetUnorderedAccessViews(0, 2, uavs, counts);
                ctx->Dispatch(1, 1, 1);
                info[t * 4 + 0] = 1;
                info[t * 4 + 1] = c.matrixCount;
                info[t * 4 + 2] = t;
                info[t * 4 + 3] = 1;
            }
            ID3D11UnorderedAccessView* noUav[2] = {};
            UINT counts[2] = {0, 0};
            ctx->CSSetUnorderedAccessViews(0, 2, noUav, counts);
            ID3D11ShaderResourceView* noSrv[3] = {};
            ctx->CSSetShaderResources(0, 3, noSrv);
            ID3D11Buffer* noCb = nullptr;
            ctx->CSSetConstantBuffers(0, 1, &noCb);
            ctx->CSSetShader(nullptr, nullptr, 0);
        }
    }
    if (gpu_->cbSkinVS) {
        uploadCb(gpu_->cbSkinVS, info, sizeof(info));
        ctx->VSSetConstantBuffers(3, 1, &gpu_->cbSkinVS);
    }
    if (any) {
        if (!gpu_->skinVB.srv) {
            float z[8] = {};
            gpu_->skinVB.buf = createStructBuf(16, 2, z, true, false);
            if (gpu_->skinVB.buf)
                gpu_->skinVB.srv = createStructSrv(gpu_->skinVB.buf, 16);
        }
        if (gpu_->skinVB.srv)
            ctx->VSSetShaderResources(dxb::kTMeshSkin, 1, &gpu_->skinVB.srv);
        if (gpu_->boneSrv)
            ctx->VSSetShaderResources(dxb::kTBonePalette, 1, &gpu_->boneSrv);
    }
}

// ============================================================================
// 发射器管理 (CPU侧逻辑与GL无关 — 直接搬)
// ============================================================================
int ParticleSystem::addEmitter(const EmitterConfig& config) {
    int id;
    if (!emitterFreeList_.empty()) {
        id = emitterFreeList_.back();
        emitterFreeList_.pop_back();
        emitters_[id] = config;
        // 稳定槽位: 槽复用 → 残留emitterAlive[id]计数清零登记
        // (uploadEmitterData消费; GPU侧出生/死亡同槽加减恒配平, 复用时旧计数
        // 属于已消亡配置, 不清零会让新发射器继承幽灵配额=莫名停发)
        pendingAliveReset_.push_back(id);
    } else {
        id = (int)emitters_.size();
        emitters_.push_back(config);
    }
    // (#2281 I8) 注: 单个 add/remove 不递增 emittersEpoch_ — 用户面板
    // 操作不该触发档位全量重应用(清场闪烁); 仅集合整体重建
    // (clearEmitters/setEmitters/shutdown)递增 = sidecar重载语义。
    // 发射器ID被复用 → 撤销该ID的待清除脉冲 (防误杀新发射器的粒子)
    for (int &k : pendingKillEmitters_) {
        if (k == id)
            k = -1;
    }
    return id;
}

void ParticleSystem::removeEmitter(int id) {
    if (id >= 0 && id < (int)emitters_.size()) {
        // 火焰发射器销毁 → 无限寿命火焰粒子须随之消亡 (下一帧CS清除)
        if (emitters_[id].type == (int)ParticleType::Fire)
            pendingKillFire_ = true;
        // 鸟顶格30=无限寿命同理 — 销毁鸟发射器时清除鸟粒子(火焰同语义,
        // 防孤儿永生鸟; killTypeParticles排队清除, 存量鸟发射器按配额即时重发)
        if (emitters_[id].type == (int)ParticleType::Bird)
            killTypeParticles((int)ParticleType::Bird);
        emitters_[id].type = -1; // 标记为无效(禁用Count当哨兵: 与动态类型17冲突)
        emitters_[id].emitRate = 0;
        emitterFreeList_.push_back(id);
    }
}

// 清除火焰粒子 (发射器销毁/隐藏) — 置标志, 下一帧物理CS执行
void ParticleSystem::killFireParticles() {
    pendingKillFire_ = true;
}

// 清除指定类型所有粒子 — 参数变更时旧参数粒子即时消亡, 新参数重发
// (水波15/雨7 无需清除: 水波无持久粒子, 雨是全屏程序化)
void ParticleSystem::killTypeParticles(int typeIdx) {
    // 动态类型合法(kill_type 经此路径)
    if (typeIdx < 0 || typeIdx >= kMaxParticleTypes) return;
    if (typeIdx == (int)ParticleType::Ripple || typeIdx == (int)ParticleType::Splash ||
        typeIdx == (int)ParticleType::Rain)
        return;
    {
        std::lock_guard<std::mutex> lk(killTypeMtx_);
        // 当前槽命中: 重置重发窗口(持续spawn的兜杀窗口延长)
        if (pendingKillType_ == typeIdx) {
            pendingKillRepeat_ = 3;
        } else {
            // 已排队同type: 重置其重发窗口; 否则队尾入队 — 连发多type
            // 不再互相覆盖(每帧消费一个type, 依次清场)
            bool queued = false;
            for (auto& k : pendingKillQueue_) {
                if (k.first == typeIdx) { k.second = 3; queued = true; break; }
            }
            if (!queued) pendingKillQueue_.push_back({typeIdx, 3});
        }
    }
    // 同步清spawn出生类型渲染位(该类全灭后不再参与渲染pass)
    luaSpawnTypeMask_ &= ~(1ull << typeIdx);
}

// 清除指定发射器所有存量粒子 — 面板删除slot时立刻清除该slot粒子显示
// (发射器移除只停发射; 已发射粒子会存活到自然消亡, 鱼/鸟等长寿命类型残留明显)
// 置pendingKillEmitters_空槽; 下一帧物理CS对extra.y=命中ID的粒子置life=0,
// 走统一死亡回收(写死态+入freeList+counter清账)。
void ParticleSystem::killEmitterParticles(const std::vector<int> &ids) {
    for (int id : ids) {
        if (id < 0)
            continue;
        bool already = false;
        for (int &k : pendingKillEmitters_) {
            if (k == id) { already = true; break; }
            if (k < 0) { k = id; already = true; break; }
        }
        // 64槽=emitterAlive槽位上界, 唯一id恒容纳
        // (语义见cs_physics uKillEmitters)
        (void)already;
    }
}

// ============================================================================
// Lua精确出生staging / 标签击杀 / 生物网格信息 (CPU侧 — 直接搬)
// ============================================================================
int ParticleSystem::setLuaSpawnBatch(const std::vector<float>& items) {
    if (items.empty()) return 0;
    static constexpr int kItemFloats = 20;
    int n = (int)(items.size() / kItemFloats);
    int queued = 0, dropped = 0;
    // spawn_batch出生的类型并入渲染typeMask — typeMask按emitters构建,
    // 无emitter的出生类型不在掩码→渲染pass跳过="粒子在但不显示"。
    // 置位保持到killAll/killType。
    {
        int maskN = std::min(n, (int)items.size() / kItemFloats);
        for (int i = 0; i < maskN; i++) {
            int ty = (int)items[(size_t)i * kItemFloats + 8];
            if (ty >= 0 && ty < 64) luaSpawnTypeMask_ |= (1ull << ty);
        }
    }
    std::lock_guard<std::mutex> lk(luaSpawnMtx_);
    for (int i = 0; i < n; i += 2048) {
        int cnt = std::min(2048, n - i);
        // 排队上限16批(32768项): 防owner停滞无限堆积(调用方按负数感知丢弃)
        if ((int)luaSpawnPending_.size() >= 16) { dropped += cnt; continue; }
        LuaSpawnEntry e;
        e.items.assign(items.begin() + (size_t)i * kItemFloats,
                       items.begin() + (size_t)(i + cnt) * kItemFloats);
        luaSpawnPending_.push_back(std::move(e));
        queued += cnt;
    }
    return dropped ? -dropped : queued;
}

int ParticleSystem::snapshotBatch(const std::vector<float>& items,
                                  const std::vector<int>& clearTypes) {
    static constexpr int kItemFloats = 20;
    if (items.size() / kItemFloats > 2048) return 0;   // 快照必须单批原子
    // 快照type渲染掩码置位(同spawn) + 清staging/kill队列旧项 + 取消
    // kill重发 — 全部在锁内原子完成, 防旧快照项/旧kill与新快照交错
    {
        std::lock_guard<std::mutex> klk(luaKillMtx_);
        for (int ty : clearTypes) {
            if (ty < 0 || ty >= 64) continue;
            // 1. kill队列同type项剔除(tag kill会杀新快照块)
            luaKillPending_.erase(
                std::remove_if(luaKillPending_.begin(), luaKillPending_.end(),
                               [ty](const LuaKillTag& k) {
                                   return (int)k.type == ty;
                               }),
                luaKillPending_.end());
            // 2. kill_type重发取消(重发兜杀会误杀新快照块) — 当前槽+排队项
            // (锁序: luaKillMtx_→killTypeMtx_, 与消费端单锁无环)
            {
                std::lock_guard<std::mutex> klk2(killTypeMtx_);
                if (pendingKillType_ == ty) { pendingKillRepeat_ = 0; }
                pendingKillQueue_.erase(
                    std::remove_if(pendingKillQueue_.begin(),
                                   pendingKillQueue_.end(),
                                   [ty](const std::pair<int, int>& k) {
                                       return k.first == ty;
                                   }),
                    pendingKillQueue_.end());
            }
        }
    }
    {
        std::lock_guard<std::mutex> lk(luaSpawnMtx_);
        for (int ty : clearTypes) {
            if (ty < 0 || ty >= 64) continue;
            // 3. staging旧批同type项剔除(旧快照/普通项晚出生=残留)
            for (auto& ent : luaSpawnPending_) {
                if (ent.clearTypes.empty()) continue;   // 普通批fx等: 剔除同type项
                std::vector<float> keep;
                keep.reserve(ent.items.size());
                for (size_t i = 0; i + kItemFloats <= ent.items.size();
                     i += kItemFloats) {
                    if ((int)ent.items[i + 8] == ty) continue;
                    keep.insert(keep.end(), ent.items.begin() + i,
                                ent.items.begin() + i + kItemFloats);
                }
                // 快照批整体丢弃(被更新的快照取代, 清场由新批负责)
                ent.items.swap(keep);
            }
            // 旧快照批(含同clearType)整体移除
            luaSpawnPending_.erase(
                std::remove_if(luaSpawnPending_.begin(), luaSpawnPending_.end(),
                               [ty](const LuaSpawnEntry& e) {
                                   for (int ct : e.clearTypes)
                                       if (ct == ty) return true;
                                   return false;
                               }),
                luaSpawnPending_.end());
            luaSpawnTypeMask_ |= (1ull << ty);
        }
        // 4. 前插(优先消费, 下一Pass0b即生效)
        LuaSpawnEntry e;
        e.items = items;
        e.clearTypes = clearTypes;
        luaSpawnPending_.insert(luaSpawnPending_.begin(), std::move(e));
        // (#2517诊断) 查看器批次入队追踪 — 初始批丢失(win10特有)定位
        LOGD("[spawnDiag] snapshotBatch type=%d count=%d queue=%d csReady=%d\n",
                 clearTypes.empty() ? -1 : clearTypes[0],
                 (int)(items.size() / kItemFloats),
                 (int)luaSpawnPending_.size(),
                 (gpu_->csLuaSpawn && gpu_->luaSpawnStage.buf) ? 1 : 0);
    }
    return (int)(items.size() / kItemFloats);
}

int ParticleSystem::killTagged(int type, uint32_t tag, uint32_t mask,
                               int exGen, float spawnSeq) {
    if (type < 0 || type >= kMaxParticleTypes) return 0;
    std::lock_guard<std::mutex> lk(luaKillMtx_);
    // 队列上限64: 每帧消费kLuaKillBatch条(480/s), 正常需求远低于此;
    // 溢出丢弃由返回0感知(调用方降级/重试)
    if (luaKillPending_.size() >= 64) return 0;
    // 重发3帧: 兜杀spawn出生落在窗口外的高位槽(窗口下帧才扩展)
    luaKillPending_.push_back({(float)type, (float)tag, (float)mask, 1.0f,
                                3, exGen & 0xFF, spawnSeq});
    return (int)luaKillPending_.size();
}

int ParticleSystem::moveTagged(int type, uint32_t tag, uint32_t mask,
                               float dx, float dy, float scale,
                               float px, float py, float sizeScale,
                               float spawnSeq) {
    if (type < 0 || type >= kMaxParticleTypes) return 0;
    std::lock_guard<std::mutex> lk(luaMoveMtx_);
    // 与kill同容量; 每帧消费4条(240/s); spawnSeq=出生批水位门栏
    if (luaMovePending_.size() >= 64) return 0;
    luaMovePending_.push_back({(float)type, (float)tag, (float)mask, 1.0f,
                                dx, dy, scale, px, py, sizeScale, spawnSeq});
    return (int)luaMovePending_.size();
}

int ParticleSystem::setStateBatch(const std::vector<float>& items) {
    if (items.empty() || items.size() % 12 != 0) return 0;
    std::lock_guard<std::mutex> lk(luaSetStateMtx_);
    // 队列上限16批: 每帧消费一批(2048条); 溢出整批丢弃由返回0感知
    if (luaSetStatePending_.size() >= 16) return 0;
    int n = (int)(items.size() / 12);
    if (n > 2048) n = 2048;
    luaSetStatePending_.push_back(std::vector<float>(
        items.begin(), items.begin() + (size_t)n * 12));
    return n;
}

ParticleSystem::BioGridInfo ParticleSystem::getBioGridInfo() const {
    BioGridInfo b;
    b.enabled = false;
    auto& reg = ParticleRegistry::instance();
    for (const auto& em : emitters_) {
        if (em.type < 0) continue;
        if (reg.behaviorOf(em.type) == (int)ParticleType::Fish) {
            b.enabled = true;
            break;
        }
    }
    for (int i = 0; i < 3; i++) {
        b.dim[i] = bioDim_[i];
        b.min[i] = bioDomMin_[i];
        b.max[i] = bioDomMax_[i];
        b.cell[i] = (bioDomMax_[i] - bioDomMin_[i]) /
                    std::max(b.dim[i], 1.0f);
    }
    b.cellDiag = std::sqrt(b.cell[0] * b.cell[0] + b.cell[1] * b.cell[1] +
                           b.cell[2] * b.cell[2]);
    return b;
}

void ParticleSystem::clearEmitters() {
    // 含火焰发射器时, 无限寿命火焰粒子须随之消亡
    // 鸟顶格30=无限寿命同理 — 含鸟发射器时鸟粒子须随之消亡
    for (const auto& em : emitters_) {
        if (em.type == (int)ParticleType::Fire) pendingKillFire_ = true;
        if (em.type == (int)ParticleType::Bird)
            killTypeParticles((int)ParticleType::Bird);
    }
    emitters_.clear();
    emitterFreeList_.clear();
    ++emittersEpoch_;   // (#2281 I8) 集合变更代际
    LOGD("[aqDiag] clearEmitters epoch→%u\n", emittersEpoch_);
    // 稳定槽位: 槽位体系整体复位 — 冻结快照/待清计数随槽一起消亡
    lastLiveEmitter_.clear();
    pendingAliveReset_.clear();
}

void ParticleSystem::killAllParticles() {
    if (!gpu_) return;
    luaSpawnTypeMask_ = 0;   // 全灭清spawn出生渲染位
    // 重建空闲列表: 所有粒子都可用
    // 逆序初始化, 与init()一致; 第一个分配的是索引0
    std::vector<uint32_t> freeIndices((size_t)maxParticles_);
    for (int i = 0; i < maxParticles_; i++)
        freeIndices[(size_t)i] = (uint32_t)(maxParticles_ - 1 - i);
    updSub(gpu_->freeList.buf, 0, freeIndices.data(),
           (size_t)maxParticles_ * sizeof(uint32_t));

    // 重置计数器: freeCount=maxParticles, 其余清零(含头鱼槽[88..501])
    std::vector<uint32_t> counters(dxb::kCounterU32, 0);
    counters[0] = (uint32_t)maxParticles_;
    updSub(gpu_->counters.buf, 0, counters.data(),
           dxb::kCounterU32 * sizeof(uint32_t));

    // 清零粒子数据 (life=0 → 死亡状态) — GPU端zero-fill CS
    // (避免 CPU 分配+memset+上传 128MB 大块传输卡顿)
    dispatchZeroFillDX(gpu_->particles.buf,
                       (UINT)((size_t)maxParticles_ * kParticleSlotBytes));

    // 生物网格整块清零: 全粒子即灭 → 槽位(ids)+归属表(owner)全部归空。
    // 槽位id是粒子idx+1, 槽位复用时idx会被重新分配 → 不清零=幽灵槽位指向
    // 新生粒子(其首帧读到非零owner误认旧槽=错格迁移)。GPU端清零(含
    // bioOwnerN 8段表 40MB@1M池)。
    clearBioGridLocked();

    stats_.activeParticles = 0;
    stats_.emitAccumulator = 0;
    // 切图/重建后禁止沿用旧累积, 否则首帧按 maxParticles 打光
    for (auto& em : emitters_)
        em.emitAccumulator = 0.0f;
    fwEmitSoftStart_ = true;
    // 全池清零后无任何活粒子 → 窗口下限同步归零, 恢复按需扩窗
    csRangeFloor_ = 0;
    fwMaxLiveSlot_ = 0; // 窗口安全下限同步归零 (counters[81]/[82]已被上方全量重置覆盖)
    csRangeShrinkHold_ = 0;     // #2328 缩窗观测期归零(全灭=窗外确认无粒子)
    renderInstShrinkHold_ = 0;
    renderInstanceCount_ = 0;   // 窗口同步归零(compact扫描/实例下限)
    // 全灭(清空/切图/重开) → 烟花弹体会话上限同步回落
    s_fwMaxSize = 160.0f;
    // 渲染实例数同步归零 (否则下帧仍按旧值 draw 死槽)
    lastMeshAlive_ = 0;
    lastBbAlive_ = 0;
    lastHailAlive_ = 0;
    lastFishAlive_ = 0;
    lastFlakeAlive_ = 0;
    lastBirdAlive_ = 0;   // #2597 B1: per-type专批同源归零
    lastInsectAlive_ = 0;
    lastPaperAlive_ = 0;
    lastSmokeAlive_ = 0;
    drawMeshPad_ = 0;   // #2485 draw实例数同源归零(哨兵范围一致性)
    drawBbPad_ = 0;
    drawHailPad_ = 0;
    drawFishPad_ = 0;
    drawFlakePad_ = 0;
    drawBirdPad_ = 0;   // #2597 B1
    drawInsectPad_ = 0;
    drawPaperPad_ = 0;
    drawSmokePad_ = 0;
}

// === #2073/#9361: 生物网格整块清零(格槽ids+归属表owner) ===
// killAll(全粒子即灭)与维度跳变(旧owner索引按旧布局编码=错格)共用。
void ParticleSystem::clearBioGridLocked() {
    if (!gpu_ || !gpu_->bioGrid.buf) return;
    // v10p: 含尾部鸟群住户网格区(整缓冲清零=布局跳变后槽/户籍全净)
    const size_t nU32 = (size_t)262144 * 8 + (size_t)maxParticles_ * 8
                      + (size_t)262144 * 4 + (size_t)maxParticles_ * 2;
    dispatchZeroFillDX(gpu_->bioGrid.buf, (UINT)(nU32 * 4));
}

// === #2073/#9361: 鱼群取景域+生物网格维度计算(每帧bio上传前, 纯CPU) ===
// ①内置鱼群(type=Fish槽)且发射位置=全图(0)/全屏(5)在场 → 网格x/y域收紧
//   (细节语义见GL版同名函数注释 — 逐行同源)
// ②维度xy按域长宽比、z=min(nx,ny); 总格数守恒≤64³=262144
// ③维度跳变 → clearBioGridLocked(布局编码变化); 域min/max微变不清零
void ParticleSystem::computeFishDomain() {
    bool fullFish = false;
    for (const auto& em : emitters_) {
        if (em.type != (int)ParticleType::Fish) continue;   // 仅内置鱼群槽
        if (em.emitPositionMode == 0 || em.emitPositionMode == 5) {
            fullFish = true;
            break;
        }
    }
    float mn[3] = {env_.boundMinX, env_.boundMinY, env_.boundMinZ};
    float mx[3] = {env_.boundMaxX, env_.boundMaxY, env_.boundMaxZ};
    if (fullFish) {
        // 域x/y=±0.56×RT — persp中位内缩补偿+半条出界裕量(详见GL版注释)
        const float hx = screenW_ * 0.56f, hy = screenH_ * 0.56f;
        mn[0] = std::max(mn[0], -hx); mx[0] = std::min(mx[0], hx);
        mn[1] = std::max(mn[1], -hy); mx[1] = std::min(mx[1], hy);
        // z域=min(W,H)全幅; 水下深度带[8%·hz, hz](#9936/#9938)
        const float hz = std::min(screenW_, screenH_) * 0.50f;
        mn[2] = std::max(mn[2], hz * 0.08f); mx[2] = std::min(mx[2], hz);
        // === #9951 海洋斜视域扩展 — 深度带上移补偿(详见GL版注释) ===
        float yLoE = 0.0f, yHiE = 0.0f;
        bool yExt = false;
        const float hhY = screenH_ * 0.5f;
        const float margY = hhY * 0.12f;   // 与0.56(=1.12×hh)出界裕量同源
        const float scrTopY = (waterMaskActive_ && waterMaskRes_ >= 8)
                            ? (0.5f - waterSpanTop_) * screenH_ : hhY;
        for (const auto& em : emitters_) {
            if (em.type != (int)ParticleType::Fish) continue;
            if (em.closeupStatic > 0.5f) continue;   // 特写展台静态, 域无关
            const float wf = computeEmitterWaterFish(em.posX, em.posY,
                                                     em.sizeX, em.sizeY);
            if (wf < 0.5f) continue;
            float tV = std::clamp(em.viewAngle, 0.0f, 1.0f);
            if (std::fabs(tV - 0.5f) < 0.001f) tV = 0.0f; // 未动滑条=俯视(同b3)
            const float angV = (tV < 0.5f)
                ? (1.5708f * (1.0f - tV * 2.0f))
                : (-1.5708f * ((tV - 0.5f) * 2.0f));
            const float dVc = angV - 1.5708f;          // 鱼=环绕相机(b3同源)
            const float aSe = std::fabs(std::sinf(dVc));
            if (aSe < 1e-4f) continue;                 // 无倾斜: 旧域已覆盖
            const float aCe = std::max(std::fabs(std::cosf(dVc)), 0.15f);
            // 屏y=py·ce−pz·se(se<0) → py=(屏y−pz·|se|)/ce
            float loE = (-hhY - margY - aSe * mx[2]) / aCe;
            float hiE = (scrTopY + margY - aSe * mn[2]) / aCe;
            // 近侧视(ce→0)域爆炸防御: |py|≤2.2·hh(0.15钳=shader vCeC同源)
            loE = std::max(loE, -2.2f * hhY);
            hiE = std::min(hiE, 2.2f * hhY);
            if (!yExt || loE < yLoE) yLoE = loE;
            if (!yExt || hiE > yHiE) yHiE = hiE;
            yExt = true;
        }
        if (yExt) {
            mn[1] = std::min(mn[1], yLoE);   // 下探扩出env界(图底水带可达)
            mx[1] = std::min(mx[1], yHiE);   // 上界收到水顶线(省死格)
        }
    }
    fishCamBack_ = fullFish ? mx[2] : 0.0f;   // 1:1平面推至收紧后域z最近端
    // #9361 维度 — 上限245760(#2327 v10历史遗留): 鸟群网格已迁独立追加区
    // (common/bird_grid.hlsl, 262144格×4槽), 鱼格数维持收缩≤245760不变
    // (改262144只触发维度跳变清零重建, 无收益)。
    const float wDom = std::max(mx[0] - mn[0], 1.0f);
    const float hDom = std::max(mx[1] - mn[1], 1.0f);
    const float aspect = wDom / hDom;
    const float amax = std::max(aspect, 1.0f / aspect);
    float k = std::cbrt(245760.0f / amax);
    k = std::clamp(k, 24.0f, 64.0f);
    float nx = std::round(k * std::max(aspect, 1.0f));
    float ny = std::round(k * std::max(1.0f / aspect, 1.0f));
    float nz = std::min(nx, ny);
    double total = (double)nx * (double)ny * (double)nz;   // 取整溢出防御
    if (total > 245760.0) {
        const float shrink = (float)(245760.0 / total);
        const float c3 = std::cbrt(shrink);
        nx = std::max(std::floor(nx * c3), 24.0f);
        ny = std::max(std::floor(ny * c3), 24.0f);
        nz = std::min(nx, ny);
    }
    const bool dimChanged = (int)nx != (int)bioDim_[0]
                         || (int)ny != (int)bioDim_[1]
                         || (int)nz != (int)bioDim_[2];
    bioDim_[0] = nx; bioDim_[1] = ny; bioDim_[2] = nz;
    bioDomMin_[0] = mn[0]; bioDomMin_[1] = mn[1]; bioDomMin_[2] = mn[2];
    bioDomMax_[0] = mx[0]; bioDomMax_[1] = mx[1]; bioDomMax_[2] = mx[2];
    if (dimChanged) clearBioGridLocked();
}

int ParticleSystem::recommendedCapacity() const {
    // 按发射器峰值估算; 烟花爆炸子粒子远大于「烟花个数」配额
    long long need = 8192;
    for (const auto& em : emitters_) {
        if (em.type < 0) continue;
        int n = std::max(em.maxParticles, 1);
        if (em.type == (int)ParticleType::Firework) {
            // 每壳: 爆星+拖尾高峰远大于壳配额; 拉满时按 ~2500/壳预留
            need = std::max(need, (long long)n * 2500LL);
        } else {
            need += (long long)n * 3LL;
        }
    }
    need += need / 4; // 25% headroom
    if (need < 8192) need = 8192;
    if (need > INT_MAX / 2) need = INT_MAX / 2;
    return (int)need;
}

bool ParticleSystem::ensureCapacity(int minParticles) {
    // 动态扩容已禁用: 保持init容量, 避免拉满后帧环无法回收
    (void)minParticles;
    return initialized_ && gpu_ && maxParticles_ > 0;
}

bool ParticleSystem::shrinkCapacity(int targetParticles) {
    (void)targetParticles;
    return true;
}

// 统一兜底: 未初始化的 typeVfx_[i] 槽位填权威默认值
// 唯一默认值来源 = getDefaultVfx*/getDefaultParams (particle_system.h)
// — 统一为"仅空槽填充"
void ParticleSystem::fillDefaultTypeVfx() {
    // 动态类型槽也填默认(getDefaultVfx default分支; 注册后由
    // uploadEmitterData 按行为域写槽覆盖)
    for (int i = 0; i < kMaxParticleTypes; i++) {
        if (typeVfx_[i][3] >= 0.5f) continue; // 已初始化
        float a, b, c;
        getDefaultVfx((ParticleType)i, a, b, c);
        typeVfx_[i][0] = a; typeVfx_[i][1] = b; typeVfx_[i][2] = c;
        // w槽: 雪雹/流光=vfxD(自发光/亮度), 其余=sizeBase
        // (#2919)闪电槽退役: 原闪电w=递归深度分支已删除
        typeVfx_[i][3] = (i == (int)ParticleType::SnowHail ||
                          i == (int)ParticleType::Spark)
            ? getDefaultVfxD((ParticleType)i)
            : getDefaultParams((ParticleType)i).sizeBase;
    }
}

// ── 发射器水面范围判定(纯CPU — 与GL逐行同源; 判定优先级注释见GL版) ──
float ParticleSystem::computeEmitterWaterFish(float posX, float posY, float halfW, float halfH) const {
    // 世界域尺寸(渲染路径把screenW_覆写成RT尺寸, 发射器坐标是世界域)
    const float ewW = (float)(worldW_ > 0 ? worldW_ : screenW_);
    const float ewH = (float)(worldH_ > 0 ? worldH_ : screenH_);
    if (ewW < 1.0f || ewH < 1.0f) return 0.0f;
    // 图片显示矩形(桌面系y下): 中心(centerX,centerY)+disp — mask纹理域
    const float hwImg = waterMaskDispW_ * 0.5f, hhImg = waterMaskDispH_ * 0.5f;
    // 单点采样: frag坐标(y向下) → 水内1 / 岸或域外0 / 无mask体系-1
    const bool imgRectOk = (waterMaskDispW_ >= 8.0f && waterMaskDispH_ >= 8.0f);
    auto maskSample = [&](float fx, float fy) -> int {
        if (waterMaskActive_ && waterMaskRes_ >= 8 && !waterMaskCpu_.empty()) {
            float u, v;
            if (imgRectOk) {
                // 图片局部坐标(含旋转) + 贴边钳入矩形(图外发射域采样最近图边)
                float dx = fx - waterMaskCenterX_, dy = fy - waterMaskCenterY_;
                float lx = waterMaskCosR_ * dx + waterMaskSinR_ * dy;
                float ly = -waterMaskSinR_ * dx + waterMaskCosR_ * dy;
                lx = std::clamp(lx, -hwImg, hwImg);
                ly = std::clamp(ly, -hhImg, hhImg);
                u = lx / (2.0f * hwImg) + 0.5f;
                v = ly / (2.0f * hhImg) + 0.5f;
            } else {
                // 旧uvLocal世界全域语义(mask矩形=全屏)
                u = fx / std::max(ewW, 1.0f);
                v = fy / std::max(ewH, 1.0f);
            }
            if (u < 0.0f || u > 1.0f || v < 0.0f || v > 1.0f) return 0;
            int mx = std::min((int)(u * waterMaskRes_), waterMaskRes_ - 1);
            int my = std::min((int)(v * waterMaskRes_), waterMaskRes_ - 1);
            return waterMaskCpu_[(size_t)my * waterMaskRes_ + mx] > 127 ? 1 : 0;
        }
        // 无线框但水波sim激活 → 图片显示矩形=水面(DX域: sim由E接管,
        // rippleSimReady_在E就绪前恒false — 语义同GL)
        if (rippleSimReady_ && queryRippleActive() &&
            imgRectFbo_[2] > 1.0f && imgRectFbo_[3] > 1.0f) {
            const float fyUp = ewH - fy;
            return (fx >= imgRectFbo_[0] && fx <= imgRectFbo_[0] + imgRectFbo_[2] &&
                    fyUp >= imgRectFbo_[1] && fyUp <= imgRectFbo_[1] + imgRectFbo_[3]) ? 1 : 0;
        }
        return -1;
    };
    // 锚点+发射域5×5采样 (halfW/H=发射域半宽高; 详见GL版注释)
    int water = 0, unknown = 0;
    for (int sy = -2; sy <= 2; sy++) {
        for (int sx = -2; sx <= 2; sx++) {
            float fx = posX + ewW * 0.5f + (float)sx * halfW * 0.5f;
            float fy = ewH * 0.5f - (posY + (float)sy * halfH * 0.5f);
            int r = maskSample(fx, fy);
            if (r > 0) water++;
            else if (r < 0) unknown++;
        }
    }
    if (unknown == 25) return 0.0f; // 无任何水面mask体系 → 非水面鱼
    return water > 0 ? 1.0f : 0.0f;
}

// (#2919) 电场空气湿度 — 天空天气云覆盖率/云层密度 + 全屏雨强度(仅降水类型=雨)
// 单源合成; 无天气模块时回退0(干燥空气)。
float ParticleSystem::computeAirHumidity() const {
    const weather::Params& wp = weather::params();
    float rain = (wp.precipKind == 1) ? std::clamp(wp.precipIntensity, 0.0f, 1.0f) : 0.0f;
    return fieldHumidity(std::clamp(wp.cloudCoverage, 0.0f, 1.0f),
                         std::clamp(wp.cloudDensity, 0.0f, 1.0f), rain);
}

void ParticleSystem::uploadEmitterData() {
    if (!gpu_ || emitters_.empty()) return;

    // 构建发射器GPU数据 (每个发射器 14*float4=224字节)
    // 结构: posShape, sizeDir, velParams, typeParams, lifeParams, emitParams,
    //       extraParams, dirCone, windEnv, lightParams, anisoParams,
    //       normalWind, emitShift, viewParams
    // ⚠ HLSL端 struct EmitterGPU 必须与本文严格一致 (14×float4; 勿加占位成员!)
    // 稳定槽位映射 — 死槽(type<0)上传"冻结占位记录"而非跳过,
    // GPU数组下标恒==CPU emitters_下标(语义见GL版同名函数注释)。
    struct EmitterGPUData {
        float posShape[4];     // xyz=center, w=shape
        float sizeDir[4];      // xyz=size, w=alpha
        float velParams[4];    // x=effMaxP(发射CS), y=vfxB(发光), z=vfxC(鼠标吸引), w=vfxA(翅膀频率) — 昆虫per-emitter
        float typeParams[4];   // x=type, y=texIdx, z=hue, w=lightness
        float lifeParams[4];   // x=lifeBase, y=lifeVar, z=sizeBase, w=sizeVar
        float emitParams[4];   // x=emitThisFrame, y=speedBase, z=speedVar, w=vfxF(昆虫飞行速度倍率/火焰喷射方向角)
        float extraParams[4];  // x=rotSpeed(飞鸟=emitPositionMode), y=windFactor, z=锁变体, w=typeBase
        float dirCone[4];      // xyz=dir, w=coneAngleRad
        float windEnv[4];      // per-emitter 风: x=extWindX, y=extWindY(外部注入), z=全局湍流, w=复用槽
        float lightParams[4];  // per-emitter 光照: x=roll, y=pitch, z=strength, w=ambientCoef
        float anisoParams[4];  // per-emitter 各向异性: x=R, y=G, z=B, w=strength
        float normalWind[4];   // per-emitter 法线+风: x=normalMapOn, y=normalStrength, z=breeze, w=airwave
        float emitShift[4];    // 一次性平移增量: xy=shift, 已有粒子GPU端pos+=shift后CPU清零
        float viewParams[4];   // x=视角(0俯视~0.5平视~1仰视), y=水面鱼标志, z=水面线y, w=特写静态
    };

    std::vector<EmitterGPUData> gpuEmitters;
    float totalEmit = 0;
    int burstEmitted = 0;      // #3082: 本帧burst实际发射数(分帧预算闸)
    // 升档即时补满(#2281): 消费一次性标志(见requestRefillBurst注释)
    const bool doBurst = refillBurst_.exchange(false);
    const float emitBoost = particleEmitBoost(); // 微风1..16 / 低音6..32, 取大
    const bool emitBoosting = emitBoost > 1.001f;

    // 重置 per-type 像素碰撞标志 (由 emitter 循环中按需置 1)
    memset(typePixelCollision_, 0, sizeof(typePixelCollision_));
    // 重置 per-type 星尘开关
    memset(typeStardust_, 0, sizeof(typeStardust_));

    anyWaterFish_ = false; // 每帧重算水面鱼存在标志

    bool sawFireworkEmitter = false; // 无烟花发射器→s_fwMaxSize回落重渐进

    const int emSlotCount = (int)emitters_.size();
    if ((int)lastLiveEmitter_.size() < emSlotCount)
        lastLiveEmitter_.resize(emSlotCount);
    // (#2597拆分§3.1) 发射单元分组配额清零(循环内按行为域累计)
    for (int u = 0; u < 7; u++) emitQuotaByUnit_[u] = 0;
    TypeTables ttEmit;
    buildTypeTablesDX(ttEmit);   // 与Pass 2 ep.uBehaviorAlias上传同源快照
    for (int ei = 0; ei < emSlotCount; ++ei) {
        const bool dead = emitters_[ei].type < 0;
        EmitterConfig emLocal;
        if (dead) {
            emLocal = lastLiveEmitter_[ei];
            if (emLocal.type < 0) { // 从未活过的槽(防御; freelist只含曾活槽)
                gpuEmitters.push_back(EmitterGPUData{});
                continue;
            }
            emLocal.emitRate = 0.0f; // 占位不发射 (emitParams.x=0)
        } else {
            emLocal = emitters_[ei];
        }
        EmitterConfig& em = emLocal;

        TypeParams tp = getDefaultParams((ParticleType)em.type);

        // 覆盖参数 (gravity不再受override → 统一9.8常量)
        if (em.windFactorOverride >= 0) tp.windFactor = em.windFactorOverride;
        if (em.sizeOverride >= 0) {
            // 叶瓣的默认个体差随滑条等比变化，显式方差仍按绝对值覆盖。
            if (em.type == (int)ParticleType::Leaf || em.type == (int)ParticleType::Petal)
                tp.sizeVariance *= em.sizeOverride / tp.sizeBase;
            tp.sizeBase = em.sizeOverride;
        }
        if (em.sizeVariance >= 0) tp.sizeVariance = em.sizeVariance; // 按物种体长派生的方差
        if (em.lifeOverride >= 0) tp.lifeBase = em.lifeOverride;

        // 发射率保真(语义见GL版注释): 落叶/花瓣/纸片/烟雾(含云组, #2641合并)/流光不加速
        const bool emitFidelity =
            em.type == (int)ParticleType::Leaf || em.type == (int)ParticleType::Petal ||
            em.type == (int)ParticleType::Paper ||
            em.type == (int)ParticleType::CloudMist ||  // 旧云雾槽(不可达, 归一化12)
            em.type == (int)ParticleType::Smoke || em.type == (int)ParticleType::Spark;
        // typeBoost只加速发射率(见下方emitExpected), 不膨胀配额
        const float typeBoost =
            (emitBoosting && isWindEmitBoostType((ParticleType)em.type) && !emitFidelity && em.emitRate >= 1.0f)
                ? emitBoost : 1.0f;
        // 「最大粒子数」=活粒子数硬上限(语义见GL版注释) — #2529 期望值×
        // 档位缩放(em.maxParticles恒为期望值, 面板/天气可随时写不冲档位)
        const int effMaxP = std::max(aq::scaleParticleMax(em.maxParticles), 1);

        EmitterGPUData g = {};
        // 鱼与昆虫/渲染同原生语义 pos.xy=屏幕/z=纵深, 全链无特殊轴
        g.posShape[0] = em.posX; g.posShape[1] = em.posY; g.posShape[2] = em.posZ;
        g.sizeDir[0] = em.sizeX; g.sizeDir[1] = em.sizeY; g.sizeDir[2] = em.sizeZ;
        g.posShape[3] = (float)em.shape;
        g.sizeDir[3] = em.colorAlpha; // alpha传到发射CS的sizeDir.w
        g.velParams[0] = (float)effMaxP; // 每发射器活跃上限 (发射 CS)
        g.typeParams[0] = (float)em.type;
        // textureIndex: emitter中存储的是相对变体索引(0=第一种..),
        // tp.textureIndex是该类型的atlas基地址; 绝对槽位=基地址+相对索引
        g.typeParams[1] = (float)(em.textureIndex >= 0
            ? variantAtlasSlot(tp.textureIndex, em.textureIndex)
            : tp.textureIndex);
        // 每种类型的默认颜色(hue/sat/lightness) → 树叶/花瓣外走经典色表
        float defHue = 90.0f, defSat = 0.5f, defLit = 0.5f;
        if (em.type == (int)ParticleType::Leaf) {
            defHue = 90.0f; defSat = 0.70f; defLit = 0.45f;
        } else if (em.type == (int)ParticleType::Petal) {
            defHue = 340.0f; defSat = 0.80f; defLit = 0.70f;
        } else {
            getParticleClassicColor((ParticleType)em.type, defHue, defSat, defLit);
        }
        // textureIndex<0(随机) 或 colorHue<0(关闭自定义颜色) → 使用贴图自带颜色
        // #2432风主令: 动态导入类型随机模式允许整组染色(与面板colorEnabled/
        // applyCustomParamsToEmitters同口径豁免 — 对照昆虫凤蝶"改色相"路径)
        {
            const bool dynImpHue =
                em.type >= (int)ParticleType::Count &&
                em.type < kMaxParticleTypes &&
                ParticleRegistry::instance().getTypeMeta(em.type) != nullptr;
            if ((em.textureIndex < 0 && !dynImpHue) || em.colorHue < 0.0f) {
                g.typeParams[2] = -1.0f;
                g.typeParams[3] = 1.0f;
            } else {
                float hue = em.colorHue >= 0 ? em.colorHue : defHue;
                float sat = em.colorSaturation >= 0 ? em.colorSaturation : defSat;
                // 饱和度编码到hue的小数部分: typeColor.z = hue(int) + saturation(0-0.99)
                g.typeParams[2] = floorf(hue) + std::min(std::max(sat, 0.0f), 0.99f);
                g.typeParams[3] = em.colorLightness >= 0 ? em.colorLightness : defLit;
            }
        }

        g.lifeParams[0] = tp.lifeBase;
        g.lifeParams[1] = tp.lifeVariance;
        g.lifeParams[2] = tp.sizeBase;
        g.lifeParams[3] = tp.sizeVariance;

        // 本帧发射数量 = 泊松薄化(随机时间间隔, 禁固定间隔; 详见GL版注释)
        const bool fullscreenWater = (em.type == (int)ParticleType::Ripple || em.type == (int)ParticleType::Splash);
        const bool isFirework = (em.type == (int)ParticleType::Firework);
        // 烟花: 切图/卡顿后dt可達0.25s — 按满dt累积会一次打光整份壳配额
        float emitDt = env_.deltaTime;
        if (emitDt < 0.0f) emitDt = 0.0f;
        if (isFirework && emitDt > (1.0f / 30.0f))
            emitDt = 1.0f / 30.0f;
        float emitExpected = em.emitRate * typeBoost * emitDt;
        if (fullscreenWater) emitExpected = 0.0f;
        int emitThisFrame = (int)emitExpected;
        float emitFrac = emitExpected - (float)emitThisFrame;
        if (emitFrac > 1e-6f && s_emitRand01() < emitFrac)
            emitThisFrame += 1;
        // 未注册动态类型的发射器禁发(语义见GL版注释) — 注册后下帧自动开闸
        if (em.type >= (int)ParticleType::Count &&
            !ParticleRegistry::instance().getTypeMeta(em.type)) {
            emitThisFrame = 0;
            emitFrac = 0.0f;
        }
        em.emitAccumulator = 0.0f; // 泊松薄化不再使用累加器 (字段保留兼容存档)
        // 烟花: 弹体数走会话上限(与UI「大小」无关); 「大小」→爆星寿命系数
        if (isFirework) {
            if (!dead) sawFireworkEmitter = true; // 死槽占位不算活烟花发射器
            // 单帧按发射率×本帧dt封顶(至少1), 禁止用maxParticles当作单帧上限
            int rateCap = (int)std::ceil((double)em.emitRate * (double)emitDt + 1e-9);
            if (rateCap < 1) rateCap = 1;
            emitThisFrame = std::min(emitThisFrame, rateCap);
            if (fwEmitSoftStart_)
                emitThisFrame = std::min(emitThisFrame, 1);
            emitThisFrame = std::min(emitThisFrame, effMaxP);
            float maxS = std::min(350.0f, s_fwMaxSize);
            g.lifeParams[2] = maxS;
            // lifeParams.w: 随机同时种类上限 (原sizeVariance对烟花无用)
            int maxKinds = em.fwMaxRandomKinds;
            if (maxKinds < 1) maxKinds = 1;
            if (maxKinds > 10) maxKinds = 10;
            g.lifeParams[3] = (float)maxKinds;
        }
        // GPU鱼群burst — CPU只调度本帧发射数量(语义见GL版注释)
        bool fishLikeBurst =
            em.type == (int)ParticleType::Fish ||
            ((int)em.type >= (int)ParticleType::Count &&
             ParticleRegistry::instance().behaviorOf((int)em.type) == 6);
        // 场景水面mask在路上但未激活 → 冻结鱼类出生(详见GL版注释)
        const bool maskWaitBirth =
            fishLikeBurst &&
            waterMaskExpected_.load(std::memory_order_relaxed) && !waterMaskActive_;
        if (maskWaitBirth) emitThisFrame = 0;
        if (!dead && fishLikeBurst && gpuBurstPending_ > 0 && !maskWaitBirth &&
            ParticleRegistry::instance().variantDomainCount((int)em.type) > 0 &&
            (!gpuBurstWaitMask_ || waterMaskActive_)) {
            int burstN = std::min(gpuBurstPending_, effMaxP);
            // #3082 burst分帧预算闸: 开图过渡期(粒子GPU刚就绪+atlas上传+
            // ripple sim追赶, 队列高压)单帧出生全量集中cs_emit → 52.9ms
            // present积压; 单帧上限8条, 余量滚动后续帧(鱼群分批涌入更自然)
            const int kBurstPerFrame = 8;
            const int burstDone = std::min(burstN, kBurstPerFrame);
            if (emitThisFrame < burstDone) emitThisFrame = burstDone;
            burstEmitted += burstDone;   // 累加: 多鱼发射器各发各扣(扣减=实际请求量)
        }
        // 升档即时补满(#2281): 一次性把本帧发射数提到cap, GPU配额截断到
        // 缺口(只补缺)。豁免同killType(水波/水花/雨=程序化无持久粒子未清场)
        // +烟花(会话节奏语义, 高发射率自然快速回位)+mask未就绪的鱼
        // +降水类雨/雪雹(#2529: 顶部出生带一帧满员=天降爆弹, 高发射率
        // 自然回位; 天气系统按降水强度算的配额大, burst补缺=冰雹爆炸一波)。
        const bool isPrecip =
            em.type == (int)ParticleType::Rain ||
            em.type == (int)ParticleType::SnowHail;
        if (doBurst && !dead && !maskWaitBirth && !fullscreenWater && !isFirework &&
            !isPrecip)
            emitThisFrame = std::max(emitThisFrame, effMaxP);
        // #12675 风主令: 浊度拉满=浓雾 → 流星(地外天象)停发 ( Beer-Lambert
        // 能见度 exp(-8·τM·am45°), 与 ps_sky 星空消光/CPU moonI 同源;
        // 萤火虫/光影等其余流光变体不受影响 — 只有 texIdx50 真实流星)
        if (em.type == (int)ParticleType::Spark && em.textureIndex == 50)
            emitThisFrame = (int)((float)emitThisFrame *
                weather::astroVisibility(weather::params().turbidity, 0.7f));
        // 极光在渲染阶段直接积分光幕，不分配粒子槽。
        if (em.type == (int)ParticleType::Spark && em.textureIndex == kSparkAuroraVariant)
            emitThisFrame = 0;
        g.emitParams[0] = (float)emitThisFrame;
        // (#2540诊断) 发射参数链每2s一采样(原180帧阈值在低帧率机上=分钟级, 失去诊断价值)
        {
            static double s_emDiagT = -10.0;
            if (env_.time - s_emDiagT >= 2.0) {
                s_emDiagT = env_.time;
                LOGD("[emDiag] em=%d type=%d rate=%.1f dt=%.4f boost=%.2f emitThis=%d emMax=%d effMaxP=%d dead=%d\n",
                         ei, em.type, em.emitRate, emitDt, typeBoost, emitThisFrame,
                         em.maxParticles, effMaxP, (int)dead);
            }
        }
        g.emitParams[1] = (em.speedOverride >= 0.0f) ? em.speedOverride : tp.speedBase;
        g.emitParams[2] = tp.speedVariance;
        // emitParams.w 复用 — 昆虫=飞行速度倍率vfxF; 火焰=喷射方向vfxE
        if (em.type == (int)ParticleType::Fire)
            g.emitParams[3] = em.vfxE;
        else
            g.emitParams[3] = em.vfxF;

        // 昆虫per-emitter特效参数: velParams.yzw = vfxB/vfxC/vfxA
        g.velParams[1] = em.vfxB;
        g.velParams[2] = em.vfxC;
        g.velParams[3] = em.vfxA;

        // 动态鱼类别(行为域6)同Fish转发emitPositionMode(CS出生模式消费)
        bool fishLikeEm = (em.type == (int)ParticleType::Bird ||
                           em.type == (int)ParticleType::Insect ||
                           em.type == (int)ParticleType::Fish ||
                           ((int)em.type >= (int)ParticleType::Count &&
                            ParticleRegistry::instance().behaviorOf((int)em.type) == 6));
        g.extraParams[0] = fishLikeEm
                               ? (float)em.emitPositionMode
                               : tp.rotationSpeed;
        g.extraParams[1] = tp.windFactor;
        g.extraParams[2] = (em.textureIndex >= 0) ? 1.0f : 0.0f; // 锁定纹理变体标志
        g.extraParams[3] = (float)tp.textureIndex; // atlas基础索引(typeBase)

        // 特效参数 → 每类型表(死槽占位不聚合per-type表 — 语义见GL版注释)
        int ti = (int)em.type;
        if (!dead && ti >= 0 && ti < kMaxParticleTypes) {
            int tiEff = (ti >= (int)ParticleType::Count)
                          ? ParticleRegistry::instance().behaviorOf(ti) : ti;
            ti = tiEff;
            typeVfx_[ti][0] = em.vfxA;
            typeVfx_[ti][1] = em.vfxB;
            typeVfx_[ti][2] = em.vfxC;
            // 萤火虫逐发射器读取 emitShift.z，不覆盖同屏光影的亮度。
            const bool firefly = ti == (int)ParticleType::Spark && em.textureIndex == 5;
            if (!firefly) typeVfx_[ti][3] = tp.sizeBase;
            // 烟花: w=「已初始化」哨兵; 雪雹: w=自发光强度;
            // 流光: w=亮度vfxD(-1~1, FS点光分支读uTypeVfx[4].w)
            // (#2919)闪电槽退役 — 原 w=递归深度分支已删除
            if (ti == (int)ParticleType::Firework)
                typeVfx_[ti][3] = 1.0f;
            if (ti == (int)ParticleType::SnowHail)
                typeVfx_[ti][3] = em.vfxD;
            if (ti == (int)ParticleType::Spark && !firefly) {
                // 彩虹锁定变体(sv9): vfxD重语义=彩虹透明度(render弧alpha
                // 直读e.vfxD, 0=无1=最亮) — 点光域写0(不照亮), resolve
                // 聚合跳过(不覆盖其他流光发射器的亮度值)
                bool rbEm = (em.textureIndex == 9 || em.textureIndex == kSparkAuroraVariant);
                typeVfx_[ti][3] = rbEm ? 0.0f : em.vfxD;
                if (!rbEm)
                    sparkVfxD_ = em.vfxD;   // resolve uMode正负判定(存活发射器最新值)
            }
            // per-type 光照/各向异性/法线+风/像素碰撞/星尘(见GL版注释)
            typeLight_[ti][0] = em.lightDirRoll;
            typeLight_[ti][1] = em.lightDirPitch;
            typeLight_[ti][2] = em.lightDirStr;
            typeLight_[ti][3] = em.envAmbientCoef;
            typeAniso_[ti][0] = em.anisoR;
            typeAniso_[ti][1] = em.anisoG;
            typeAniso_[ti][2] = em.anisoB;
            typeAniso_[ti][3] = em.anisoStrength;
            typeNormalWind_[ti][0] = em.normalMapEnabled ? 1.0f : 0.0f;
            typeNormalWind_[ti][1] = em.normalStrength;
            typeNormalWind_[ti][2] = em.breezeScale;
            typeNormalWind_[ti][3] = em.airwaveScale;
            if (em.pixelCollision) typePixelCollision_[ti] = 1.0f;
            if (em.stardustEnabled) typeStardust_[ti] = 1.0f;
        }

        // #12295 摆放模式冻结标志: 叶族(0-3) + 动态mesh域(behaviorOf≥18:
        // 器物/导入模型/碎片)在固定位置(mode4)+半径0(Box0点发射) →
        // emitShift.z=1 — 物理pin块(b1q)钉死位置/姿态/尺寸, 免一切物理;
        // dirCone.xy改载摆放姿态(yaw/pitch弧度, 速度恒0=方向语义空置复用,
        // 跳过下方归一化)。emitShift.z/w现有消费者=流光(4)/雪雹(8)域,
        // 与摆放类型不相交。非冻结发射器恒0零影响。
        int bevPl = ParticleRegistry::instance().behaviorOf((int)em.type);
        bool placeTy = ((int)ParticleType::Leaf <= bevPl &&
                        bevPl <= (int)ParticleType::Paper) ||
                       bevPl >= (int)ParticleType::Count;
        bool placeFrozen = placeTy && em.emitPositionMode == 4 &&
                           em.shape == EmitterShape::Box &&
                           fabsf(em.sizeX) < 0.5f && fabsf(em.sizeY) < 0.5f &&
                           fabsf(em.sizeZ) < 0.5f;
        if (placeFrozen) {
            g.emitShift[2] = 1.0f;
            g.dirCone[0] = em.placeYaw;
            g.dirCone[1] = em.placePitch;
            g.dirCone[2] = 0.0f;
            g.dirCone[3] = 0.0f;
        } else {
        // 方向归一化
        float dlen = sqrtf(em.dirX*em.dirX + em.dirY*em.dirY + em.dirZ*em.dirZ);
        if (dlen > 0.001f) {
            g.dirCone[0] = em.dirX / dlen;
            g.dirCone[1] = em.dirY / dlen;
            g.dirCone[2] = em.dirZ / dlen;
        } else {
            // 方向为零时 球形扩散 (如花瓣分点): (0,1,0)+大coneAngle
            g.dirCone[0] = 0.0f;
            g.dirCone[1] = 1.0f;
            g.dirCone[2] = 0.0f;
        }
        // coneAngle始终上传 — shape控制发射位置分布, coneAngle控制速度方向扩散
        g.dirCone[3] = em.coneAngle * 3.14159265f / 180.0f;
        }
        // (#2919)流光·电场(sv7): dirCone.z=影响半径px(单源直传, 不经方向归一化) —
        // cs_emit出生写入粒子extra3.z, cs_phys_post电场块按强度/湿度算有效半径存extra3.w
        if ((int)em.type == (int)ParticleType::Spark &&
            em.textureIndex == particles::kSparkFieldVariant)
            g.dirCone[2] = em.fieldRangePx;

        // windEnv槽: xy=外部注入风(天气云风/RPC; 普通粒子恒0 — 粒子面板风
        // 已废除, 受风统一=全局微风/声浪通道), z=全局湍流(微风面板参数)
        g.windEnv[0] = em.extWindX;
        g.windEnv[1] = em.extWindY;
        g.windEnv[2] = env_.globalTurb;
        // windEnv.w 按类型复用(鱼群=编队1.0 / 雪雹=翻滚1.0 / 叶族=出生模式 /
        // 其他=星尘开关; 详见GL版注释)
        if (em.type == (int)ParticleType::Fish)
            g.windEnv[3] = 1.0f; // 编队紧凑度已标定恒1.0
        else if (em.type == (int)ParticleType::SnowHail)
            g.windEnv[3] = 1.0f; // 旋转翻滚已标定恒1.0
        else {
            int bevL = ParticleRegistry::instance().behaviorOf((int)em.type);
            if ((int)ParticleType::Leaf <= bevL &&
                bevL <= (int)ParticleType::Paper)
                g.windEnv[3] = (float)em.emitPositionMode; // 叶族出生区域模式转发
            else if (bevL >= (int)ParticleType::Count) {
                // #2432 动态域(18+, 导入模型): w=per-emitter质量(面板"质量"
                // 滑条) — 星尘开关对这些域无意义, 槽位安全复用; b2按域18块消费
                g.windEnv[3] = (em.massOverride > -999.0f) ? em.massOverride
                                                           : 1.0f;
            } else
                g.windEnv[3] = em.stardustEnabled ? 1.0f : 0.0f; // w=星尘开关
        }

        // per-emitter 光照/各向异性/法线+风系数 (逐项打包 — 语义见GL版注释)
        g.lightParams[0] = em.lightDirRoll;
        g.lightParams[1] = em.lightDirPitch;
        g.lightParams[2] = em.lightDirStr;
        g.lightParams[3] = em.envAmbientCoef;
        g.anisoParams[0] = em.anisoR;
        g.anisoParams[1] = em.anisoG;
        g.anisoParams[2] = em.anisoB;
        g.anisoParams[3] = em.anisoStrength;
        g.normalWind[0] = em.normalMapEnabled ? 1.0f : 0.0f;
        g.normalWind[1] = em.normalStrength;
        g.normalWind[2] = em.breezeScale;
        g.normalWind[3] = em.airwaveScale;
        // 一次性平移增量 — GPU应用后CPU清零
        g.emitShift[0] = em.shiftX;
        g.emitShift[1] = em.shiftY;
        // 鱼群: emitShift.z 复用 = 水波透视(已停用恒0);
        // 流光: emitShift.z 复用 = 亮度vfxD(VS点光/阴影域分流判定读);
        //        w 复用 = 出生位置模式(固定位置=同位重叠能量分摊, 分散=独立光源)
        // w=雪雹终端坠速px/s (#10251: 天气米制绝对坠速; 0=滑条famK路径)
        // #12295 摆放冻结标志优先(spark/雪雹与摆放类型域不相交): z=1保持
        g.emitShift[2] = placeFrozen ? 1.0f
                       : (em.type == (int)ParticleType::Spark) ? em.vfxD : 0.0f;
        g.emitShift[3] = (em.type == (int)ParticleType::SnowHail ||
                          em.type == (int)ParticleType::Rain)
                             ? std::max(em.fallSpeedPx, 0.0f)
                         : (em.type == (int)ParticleType::Spark ||
                            em.type == (int)ParticleType::Fire)
                             ? (float)em.emitPositionMode : 0.0f;
        // (#14817) 火焰同流光转发出生位置模式: VS实时旋转/基底对准需判
        // mode4(emitShift.w); 全部既有消费者按类型门控(流光/雪雹/器物18),
        // 火焰type10与其互不相交零干扰
        // per-emitter 视角+水面鱼标志(水面鱼判定通用化到鱼行为域, 见GL版注释)
        const bool fishWaterType =
            (em.type == (int)ParticleType::Fish ||
             ((int)em.type >= (int)ParticleType::Count &&
              ParticleRegistry::instance().behaviorOf((int)em.type) == 6));
        const float waterFish = (!dead && fishWaterType)
            ? computeEmitterWaterFish(em.posX, em.posY, em.sizeX, em.sizeY) : 0.0f;
        if (waterFish > 0.5f) anyWaterFish_ = true; // 本帧存在水面鱼 (诊断/聚合)
        g.viewParams[0] = em.viewAngle;
        g.viewParams[1] = waterFish;
        g.viewParams[2] = em.posY;
        g.viewParams[3] = em.closeupStatic; // 特写静态展台标志(生产恒0)
        // 稳定槽位: shift清零作用于真身; 快照在清零后保存(见GL版注释)
        if (!dead) {
            emitters_[ei].shiftX = 0.0f; // 本帧已打包进GPU数据, 立即清零防下帧重复平移
            emitters_[ei].shiftY = 0.0f;
            em.shiftX = 0.0f; em.shiftY = 0.0f;
            lastLiveEmitter_[ei] = emitters_[ei];
        } else {
            g.emitShift[0] = 0.0f; // 占位防御: 快照shift恒0, 双保险
            g.emitShift[1] = 0.0f;
        }

        gpuEmitters.push_back(g);
        totalEmit += emitThisFrame;
        // (#2597拆分§3.1) 按行为域(bh=uBehaviorAlias重映射后, GPU宿主门同源
        // 同帧)累计单元配额 — 非本帧类型=0, Pass 2跳过该单元dispatch
        if (em.type >= 0 && em.type < kMaxParticleTypes && emitThisFrame > 0)
            emitQuotaByUnit_[emitUnitForBehavior(
                (int)ttEmit.behaviorAlias[em.type])] += emitThisFrame;
    }
    fwEmitSoftStart_ = false;
    // #3082: burst pending 扣减延迟到发射链完整 dispatch 后(见 Pass2) —
    // 单元未就绪(emitNewChain=false)或JIT预算跳帧时本帧配额未被GPU消费,
    // 在此扣减=发了0扣了8, 数帧后pending归零鱼群出生配额空转全丢(#15650
    // 不显示根因; 原"一次性清零"语义同样有此风险, 一次性只暴露单帧窗口)。
    burstPendingDefer_ = burstEmitted;
    // 烟花弹体会话上限成长(⚠必须按每帧累加 — 语义见GL版注释)
    if (sawFireworkEmitter) {
        float gdt = env_.deltaTime;
        if (gdt < 0.0f) gdt = 0.0f;
        if (gdt > 1.0f / 30.0f) gdt = 1.0f / 30.0f;
        s_fwMaxSize = std::min(350.0f, s_fwMaxSize + 20.0f * gdt);
    } else {
        s_fwMaxSize = 160.0f;
    }

    stats_.emitAccumulator = (int)totalEmit;

    // 上传发射器数据 (上限64个, 与预分配缓冲区匹配; 稳定槽位记录数=槽位数)
    // 真GPU铁律(探针实测): partial box写静默丢弃 → 恒整buffer写(全槽数组, box=NULL)
    int emitCount = (int)gpuEmitters.size();
    if (emitCount > 64) emitCount = 64;
    emitterWindCount_ = emitCount; // physics CS per-emitter 风场有效上界
    {
        // (#2354) static残留防御: emitters_槽收缩后fullEmit尾部残留旧发射器
        // 数据=幽灵发射源, 每帧整块清零再填(64×~100B, 可忽略)
        static EmitterGPUData fullEmit[dxb::kMaxEmittersGpu] = {};
        memset(fullEmit, 0, sizeof(fullEmit));
        if (emitCount > 0)
            memcpy(fullEmit, gpuEmitters.data(),
                   (size_t)emitCount * sizeof(EmitterGPUData));
        updSub(gpu_->emitters.buf, 0, fullEmit,
               (size_t)dxb::kMaxEmittersGpu * sizeof(EmitterGPUData));
    }

    // 稳定槽位: 槽复用 → 残留emitterAlive计数清零(计数布局[2+id]与
    // cs_physics一致)。在本帧任何dispatch前写, 无竞态。
    // 真GPU铁律: 单元素box写静默丢弃 → GPU侧range ClearUAV;
    // (#3323)≤4段合并单dispatch, >4段溢出逐个回退(槽复用为离散事件, 常态≤4)
    if (!pendingAliveReset_.empty() && gpu_->counters.buf) {
        UINT aliveZeros[4][2];
        int nz = 0;
        for (int id : pendingAliveReset_) {
            if (id < 0 || id >= 64) continue;
            if (nz < 4) {
                aliveZeros[nz][0] = (UINT)(2 + id);
                aliveZeros[nz][1] = 1;
                nz++;
            } else {
                clearUavRangeDX(gpu_->counters.buf, 4, (UINT)(2 + id), 1);
            }
        }
        if (nz > 0) clearUavRangesDX(gpu_->counters.buf, 4, aliveZeros, nz);
        pendingAliveReset_.clear();
    }
}

// ============================================================================
// #2328 异步回读ring — 快照包布局(与submitAsyncReadbacks/init容量互为镜像):
//   off 0  = counters[80..87] (32B: maxLiveSlot[81]/liveCount[82]窗口治理)
//   off 32 = counters[0..87]  (352B: emitterAlive粘滞/fwSfx事件/fwKindAlive)
//   off 384= aliveCounter[0..8](36B: mesh/bb/hail/fish/flake/bird/insect/paper/smoke分类活数 #2597 B1)
//   off 420= waterEvents      (1296B: 头16B+64事件+64kind #2530) — #2597 B1随4新计数后移16B
// ============================================================================
// 消费一个已完成槽: Map(即时,GPU已追平)+解包刷新CPU快照成员。
void ParticleSystem::consumeAsyncRbSlot(GPUResources::AsyncRbSlot& slot) {
    auto* ctx = g_dx11.context;
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ctx->Map(slot.staging, 0, D3D11_MAP_READ, 0, &m))) {
        slot.pending = false;
        return;
    }
    const uint8_t* base = (const uint8_t*)m.pData;
    const uint32_t* cnt = (const uint32_t*)(base + 32);   // counters[0..87]
    // (#2354诊断) freeList余量/真活数/发射器0活数
    // #2540修正: gpuAlive改读[82]liveCount(defrag真活数) — 旧读[1]aliveCount
    // =累计死亡数(d3死亡时+1), 诊断误导出"粒子永生泄漏"假象
    lastGpuFreeCount_ = (int)cnt[0];
    lastGpuAliveCount_ = (cnt[82] <= (uint32_t)maxParticles_) ? (int)cnt[82] : 0;
    lastGpuEmAlive0_ = (int)cnt[2];
    // R1: 窗口安全下限+真活数 (快照帧defrag产出+该帧emit新分配atomicMax)
    fwMaxLiveSlot_ = cnt[81];
    stats_.activeParticles =
        (cnt[82] <= (uint32_t)maxParticles_) ? (int)cnt[82] : 0;
    // R3: 分类活数 — draw实例数/排序padded/compact窗口消费同源, 一致性天然
    const uint32_t* alv = (const uint32_t*)(base + 384);
    lastMeshAlive_ = (alv[0] <= (uint32_t)maxParticles_) ? (int)alv[0] : 0;
    lastBbAlive_   = (alv[1] <= (uint32_t)maxParticles_) ? (int)alv[1] : 0;
    lastHailAlive_ = (alv[2] <= (uint32_t)maxParticles_) ? (int)alv[2] : 0;
    lastFishAlive_ = (alv[3] <= (uint32_t)maxParticles_) ? (int)alv[3] : 0;
    lastFlakeAlive_ = (alv[4] <= (uint32_t)maxParticles_) ? (int)alv[4] : 0;
    // #2597 B1: per-mesh-type专批活数(bird/insect/paper/smoke)
    lastBirdAlive_   = (alv[5] <= (uint32_t)maxParticles_) ? (int)alv[5] : 0;
    lastInsectAlive_ = (alv[6] <= (uint32_t)maxParticles_) ? (int)alv[6] : 0;
    lastPaperAlive_  = (alv[7] <= (uint32_t)maxParticles_) ? (int)alv[7] : 0;
    lastSmokeAlive_  = (alv[8] <= (uint32_t)maxParticles_) ? (int)alv[8] : 0;
    // R2a: 类型粘滞掩码 (最近快照直接覆盖; 发射器在场位由cpuActiveTypeMask并)
    stickyTypes_ = 0;
    for (size_t ei = 0; ei < emitters_.size() && ei < 64; ++ei) {
        uint32_t aliveCnt = cnt[2 + ei];
        if (aliveCnt == 0) continue;
        const auto& em = emitters_[ei];
        if (em.type < 0) continue;
        int ti = (int)em.type;
        if (ti >= 0 && ti < kMaxParticleTypes) stickyTypes_ |= (1ull << ti);
    }
    if (stats_.activeParticles <= 0) {
        stickyTypes_ = 0;
    } else if (!(stickyTypes_ & (1ull << 13))) {
        // 残弹音画同步: 壳/hold占位计数 = "烟花演出未结束"精确信号
        uint32_t kindAlive = 0;
        for (int k = 0; k < 10; ++k) kindAlive |= cnt[71 + k];
        if (kindAlive) stickyTypes_ |= (1ull << 13);
    }
    // R2b: fwSfx事件消费 — needSfx按当前帧发射器状态判定(事件=快照时点,
    // 延迟1~2帧≈16-33ms, 爆竹声听感无差); 残留事件清零由提交点紧随Copy发出
    bool needSfx = (drawTypeMask_ & (1ull << 13)) != 0;
    for (auto& em : emitters_) {
        if (em.type == (int)ParticleType::Firework && em.emitRate > 0.0f) {
            needSfx = true;
            break;
        }
    }
    if (needSfx) {
        fireworkSfxEnsureAsync();   // 有烟花发射器即预热
        unsigned mortar = cnt[66], lightB = cnt[67],
                 heavyB = cnt[68], crackle = cnt[69];
        if (mortar | lightB | heavyB | crackle) {
            // 大slot: 取活跃烟花发射器最大音量+其位置(3D声源#2077)
            float vol = 1.0f;
            float fx = 0.f, fy = 0.f;
            bool gotVol = false;
            for (size_t ei = 0; ei < emitters_.size(); ++ei) {
                const auto& em = emitters_[ei];
                if (em.type != (int)ParticleType::Firework ||
                    em.emitRate <= 0.0f)
                    continue;
                float v = em.sfxVolume;
                if (v < 0.0f) v = 0.0f;
                if (v > 1.0f) v = 1.0f;
                if (!gotVol || v > vol) {
                    vol = v; gotVol = true;
                    fx = em.posX; fy = em.posY;
                }
            }
            fireworkSfxSetMasterVolume(vol);
            fireworkSfxConsumeEvents(mortar, lightB, heavyB, crackle, fx, fy);
        }
    }
    // (#3016) R4 水面事件不再回读: waterEvents 由 dx11ripples::cs_drop_events
    // 在 GPU 上直读展开为水波落点槽 (免 staging/Map/CPU队列/drain, 器物浮力
    // 交互波消耗降到单次批注入)
    ctx->Unmap(slot.staging, 0);
    slot.pending = false;
}

// 帧首轮询: 已完成槽即时消费, 未完成零阻塞沿用旧快照
void ParticleSystem::pollAsyncReadbacks() {
    if (!gpu_ || !g_dx11.context) return;
    // (#2540诊断) FCC_PQ=1全关异步回读链 / FCC_PQ_POLL=1只关轮询
    static const bool s_pqOff = [] { const char* e = fcc::envGet("FCC_PQ"); return e && e[0] == '1'; }();
    static const bool s_pqPollOff = [] { const char* e = fcc::envGet("FCC_PQ_POLL"); return e && e[0] == '1'; }();
    if (s_pqOff || s_pqPollOff) return;
    for (int i = 0; i < 3; i++) {
        auto& slot = gpu_->asyncRb[i];
        if (!slot.pending) continue;
        HRESULT hr = g_dx11.context->GetData(
            slot.query, nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH);
        if (hr != S_OK) continue;
        consumeAsyncRbSlot(slot);
    }
}

// 帧末提交: 快照Copy×4 + fwSfx清零 + End标记 (全异步零阻塞)
void ParticleSystem::submitAsyncReadbacks() {
    if (!gpu_ || !g_dx11.context) return;
    // (#2540诊断) 分层开关: FCC_PQ=1全关 / FCC_PQ_COPY=1只关Copy / FCC_PQ_EVENT=1只关EVENT标记
    static const bool s_pqOff = [] { const char* e = fcc::envGet("FCC_PQ"); return e && e[0] == '1'; }();
    static const bool s_pqCopyOff = [] { const char* e = fcc::envGet("FCC_PQ_COPY"); return e && e[0] == '1'; }();
    static const bool s_pqEventOff = [] { const char* e = fcc::envGet("FCC_PQ_EVENT"); return e && e[0] == '1'; }();
    if (s_pqOff) return;
    auto* ctx = g_dx11.context;
    auto& slot = gpu_->asyncRb[gpu_->rbHead];
    if (slot.pending) {
        // 槽满: GPU积压≥3帧(罕见, 积压门控通常先早退) — 轮询腾槽;
        // 未完成则放弃本帧提交(不清零fwSfx → 事件在GPU counter累积,
        // 下次快照全量捕获零丢失; 其余数据沿用更旧快照)
        HRESULT hr = ctx->GetData(slot.query, nullptr, 0,
                                  D3D11_ASYNC_GETDATA_DONOTFLUSH);
        if (hr != S_OK) {
            return;
        }
        consumeAsyncRbSlot(slot);
    }
    D3D11_BOX bx;
    auto copyRange = [&](ID3D11Buffer* src, UINT srcOff, UINT dstOff,
                         UINT bytes) {
        bx.left = srcOff; bx.right = srcOff + bytes;
        bx.top = 0; bx.bottom = 1; bx.front = 0; bx.back = 1;
        ctx->CopySubresourceRegion(slot.staging, 0, dstOff, 0, 0, src, 0, &bx);
    };
    if (!s_pqCopyOff) {
        copyRange(gpu_->counters.buf, 80 * 4, 0, 32);    // [80..87]
        copyRange(gpu_->counters.buf, 0, 32, 352);       // [0..87]全量
        copyRange(gpu_->aliveCounter.buf, 0, 384, 36);   // 9分类活数(mesh/bb/hail/fish/flake/bird/insect/paper/smoke #2597 B1)
        // (#3016) waterEvents 不再进回读包 — GPU 侧 cs_drop_events 直读展开
    }
    // fwSfx事件清零 — 紧随Copy(提交序: 快照捕获旧值后重置, 零丢失零重复)
    // 真GPU铁律: partial box写静默丢弃 → GPU侧range ClearUAV(命令流内同序)
    clearUavRangeDX(gpu_->counters.buf, 4, 66, 4);
    if (!s_pqEventOff) {
        ctx->End(slot.query);
        slot.pending = true;
    }
    gpu_->rbHead = (gpu_->rbHead + 1) % 3;
}

// 空转早退判定: 全部满足才true (保守方向 — 任一不确定即跑全链)
bool ParticleSystem::idleNoWork() {
    if (stats_.activeParticles > 0) return false;      // 有活粒子
    // 发射器在场且emitRate>0 → 本帧会有发射请求(必须跑uploadEmitterData/
    // 全链 — ⚠不能用stats_.emitAccumulator判定: 它由被跳过的
    // uploadEmitterData计算, 用它会死锁于"首帧0值永不清除", 与
    // renderToPixels头注警告的同款首帧死锁同源)
    for (const auto& em : emitters_) {
        if (em.type >= 0 && em.emitRate > 0.0f) return false;
    }
    if (gpuBurstPending_ > 0) return false;            // GPU burst待发
    if (trackActive_) return false;                    // 轨迹记录在录
    if (pendingKillFire_) return false;                // kill脉冲在途
    if (pendingKillType_ >= 0) return false;
    {
        std::lock_guard<std::mutex> lk(killTypeMtx_);
        if (!pendingKillQueue_.empty()) return false;
    }
    for (int k : pendingKillEmitters_)
        if (k >= 0) return false;
    {
        std::lock_guard<std::mutex> lk(luaSpawnMtx_);
        if (!luaSpawnPending_.empty()) return false;
    }
    {
        std::lock_guard<std::mutex> lk(luaSetStateMtx_);
        if (!luaSetStatePending_.empty()) return false;
    }
    {
        std::lock_guard<std::mutex> lk(luaKillMtx_);
        if (!luaKillPending_.empty()) return false;
    }
    {
        std::lock_guard<std::mutex> lk(luaMoveMtx_);
        if (!luaMovePending_.empty()) return false;
    }
    return true;
}

// ============================================================================
// #2503 调试可视化: 轨迹环快照 — 与update()内上传uMouseTrail严格同序
// (时间序[0]最老→[7]最新, z=1有效/2链头, w=绝对墙钟age秒; owner线程调用)
// ============================================================================
void ParticleSystem::getSweepRing(float out[8][4], double t) const {
    for (int i = 0; i < 8; i++) {
        int slot = (sweepHead_ + i) & 7;   // head=最新写入的下一槽
        const SweepSample& s = sweepRing_[slot];
        double age = (s.t > 0.0) ? (t - s.t) : 1e9;
        float valid = (s.t > 0.0) ? 1.0f : 0.0f;
        out[i][0] = s.x;
        out[i][1] = s.y;
        out[i][2] = s.chainHead ? 2.0f : valid;
        out[i][3] = (float)age;
    }
}

// ============================================================================
// update() — GPU物理步进完整计算管线
//   GL update()(2202-3262) + GL render()头部compact/排序块(5236-5425)的
//   DX11移植: defrag→lua spawn/clear/setstate消费→physics→emit→
//   compact→fill_sentinel→mesh_sort→bb_sort (计算pass全部在update内,
//   render()(E)只做draw — 主线程immediate context顺序一致)。
// ============================================================================
// #2595 Phase3 金标准harness — 种子钉定读取器(声明于particle_system.h, textures侧共用)
long long particleRngSeedPin() {
    static long long v = [] {
        long long r = -1;
        if (const char* e = fcc::envGet("FCC_PARTICLE_SEED")) {
            long long x = atoll(e);
            if (x) r = x;
        }
        return r;
    }();
    return v;
}

// 确定性回放原点: CPU两处RNG(全局srand+xorshift32发射RNG)+env_.time+simEpoch_归零
// 钉定 → 从此每物理帧CPU侧输入跨进程逐帧可比(配合FCC_PARTICLE_SEED/DT使用)。
// 仅owner线程调用(RPC particle.sim_snapshot路由)。
void ParticleSystem::resetSimEpoch() {
    simEpoch_ = 0;
    env_.time = 0.0f;
    long long ps = particleRngSeedPin();
    if (ps >= 0) srand((unsigned int)(uint32_t)ps);
    harnessReseedEmitRng();
    LOGI("[physSnap] 回放原点重置: seedPin=%lld dtPin=%.6f epoch=0\n", ps,
             (double)harnessDtPin());
}

bool ParticleSystem::scheduleSimSnapshot(long long atEpoch, const std::string& pathOut) {
    if (!initialized_ || !gpu_ || !gpu_->particles.buf) return false;
    snapAtEpoch_ = atEpoch;
    snapPath_ = pathOut;
    LOGI("[physSnap] 预约快照 epoch=%lld -> %s\n", atEpoch, pathOut.c_str());
    return true;
}

// ============================================================================
// (#3119) update()各phase GPU耗时探针 — 与[updP]CPU分段同界(phMark(k)=段k-1
// 终点)。真值铁律: 每次测量新建query对(独立DISJOINT+ts对)读后即弃, 免疫
// 跨帧复用陈旧数据(gpuprof/GPU_DBG ring混叠教训)。FCC_UPDPDBG=1启用,
// 2s窗打印[updPG]九段GPU ms。
// ============================================================================
namespace {
struct PgProbe {
    ID3D11Query* dj = nullptr;
    ID3D11Query* tb = nullptr;
    ID3D11Query* te = nullptr;
    bool issued = false;
    void release() {
        if (dj) dj->Release();
        if (tb) tb->Release();
        if (te) te->Release();
        dj = tb = te = nullptr;
        issued = false;
    }
    ~PgProbe() { release(); }
    void begin() {
        release();   // 覆盖未收割旧探针
        if (!g_dx11.device || !g_dx11.context) return;
        D3D11_QUERY_DESC ts = {};
        ts.Query = D3D11_QUERY_TIMESTAMP;
        D3D11_QUERY_DESC dd = {};
        dd.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;
        if (FAILED(g_dx11.device->CreateQuery(&dd, &dj)) ||
            FAILED(g_dx11.device->CreateQuery(&ts, &tb)) ||
            FAILED(g_dx11.device->CreateQuery(&ts, &te))) {
            release();
            return;
        }
        g_dx11.context->Begin(dj);
        g_dx11.context->End(tb);
    }
    void end() {
        if (!dj || !te) return;
        g_dx11.context->End(te);
        g_dx11.context->End(dj);
        issued = true;
    }
    double pollMs() {   // 就绪返回ms并释放query; 未就绪-1保留原query
        if (!issued || !dj || !tb || !te || !g_dx11.context) return -1.0;
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT d = {};
        if (g_dx11.context->GetData(dj, &d, sizeof d, 0) != S_OK) return -1.0;
        issued = false;
        UINT64 b = 0, t = 0;
        double ms = -1.0;
        if (!d.Disjoint && d.Frequency &&
            g_dx11.context->GetData(tb, &b, sizeof b, 0) == S_OK &&
            g_dx11.context->GetData(te, &t, sizeof t, 0) == S_OK && t >= b)
            ms = (double)(__int64)(t - b) * 1000.0 / (double)d.Frequency;
        release();
        return ms;
    }
};
constexpr int kPgPhases = 9;    // 与s_updPh同界: gates..tail
constexpr int kPgRing = 16;     // 16 update帧轮换(≈0.3s回读延迟)
struct PgSet { PgProbe p[kPgPhases]; };
PgSet g_pgSet[kPgRing];
int g_pgWr = 0;
double g_pgSum[kPgPhases] = {};
int g_pgCnt[kPgPhases] = {};
double g_pgWinT = 0;
bool g_pgWinStarted = false;
const char* kPgNames[kPgPhases] = {"gates", "prep",  "defrag", "phys", "emit",
                                   "pemit",  "compact", "sorts", "tail"};
}  // namespace

// (#3320) JIT预算闸跳帧日志节流(phys/emit两段共用, 原update局部static迁移)
static double s_jitSkipLogT = -10.0;

void ParticleSystem::update(float dt) {
    if (!initialized_ || !gpu_ || !g_dx11.context) return;
    // 慢帧探针: dispatch序列(含帧末回读同步)>200ms即打印 —
    // 出图后卡死监控
    auto updClock0 = std::chrono::steady_clock::now();
    // 首帧分段计时(一次性, 每系统一次) — 出鱼关键路径构成定位
    const bool tFirst = !firstFrameTimed_;
    auto tMs = [&]() {
        return std::chrono::duration<double, std::milli>(
                   std::chrono::steady_clock::now() - updClock0)
            .count();
    };
    auto tTag = [&](const char* tag) {
        if (tFirst) LOGD("[updT] %s %.0fms\n", tag, tMs());
    };
    // (#3074) dispatch时间预算闸: 换装后的新 shader 首次 Dispatch 在驱动
    // 内同步 JIT (NV 无异步 PSO API; 实测 0.50.206 首跑 r.jpg 注入集 53 条
    // CS JIT 串行 = upd-slow 12899ms 单帧冻结, 风主"卡死十几秒"本体)。
    // 预算 6ms(150fps 帧预算) — 超 budget 跳过本帧剩余 dispatch 单元, 下帧
    // 重试("单元缺失=本帧不跑"为 alive 协议既有安全语义, physDeferred 跳帧
    // 同源先例); JIT 总量分摊到多帧(仅版本首跑发生, nvph JIT 缓存持久,
    // 二次运行命中秒就绪), 帧率恒 >150fps。稳态序列实测 <5ms 不受影响。
    static constexpr double kDispatchBudgetMs = 6.0;
    auto dispatchBudgetLeft = [&]() {
        return kDispatchBudgetMs - tMs();
    };
    auto* ctx = g_dx11.context;

    // (#3119诊断) update()阶段CPU耗时分解 — FCC_UPDPDBG=1每30帧打印
    // (env关闭=零影响; 数组静态累计, 打印后清零)
    static double s_updPh[9] = {};
    static int s_updPhN = 0;
    static const bool s_updDbgOn = [] {
        const char* e = getenv("FCC_UPDPDBG");
        return e && e[0] == '1';
    }();
    auto phNow = [] {
        return std::chrono::duration<double, std::milli>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    };
    double s_updPhT0 = phNow();
    if (s_updDbgOn) g_pgSet[g_pgWr].p[0].begin();   // #3119 GPU段0(gates)起
    auto phMark = [&](int k) {
        if (!s_updDbgOn || k <= 0) return;
        double now = phNow();
        s_updPh[k - 1] += now - s_updPhT0;
        s_updPhT0 = now;
        // #3119 GPU段探针: phMark(k)=段k-1终点(段k-1自phMark(k-1)起)
        g_pgSet[g_pgWr].p[k - 1].end();
        if (k < kPgPhases) g_pgSet[g_pgWr].p[k].begin();
    };


    // 固定容量: 禁用运行时动态扩/缩(否则拉高后池永久变大, 帧率不回降)
    // #2595 harness: FCC_PARTICLE_DT钉定物理帧dt(跨进程逐帧可比; 未设置=零影响)
    if (float dp = harnessDtPin(); dp > 0.0f) dt = dp;
    env_.deltaTime = dt;
    env_.time += dt;
    tickGpuSkin(dt);

    // ---- #2328 异步回读消费: 已完成槽即时Map刷新CPU快照(零阻塞;
    //      积压帧query未完成自然空过, 快照数据不冻结) ----
    pollAsyncReadbacks();

    // ---- GPU积压门控(#2269) ----
    // 帧首轮询上帧帧首EVENT标记: 未完成=GPU仍在消化≥上帧提交的队列
    // (启动风暴=shader热重载adopt+atlas/mesh上传+水面prebake+柔体重建,
    // 或外部实例GPU争抢)。此时任何同步回读(readRangeDX Copy+Map)都会
    // 等整个积压队列排空=主线程秒级冻结(实测3s, flac出图延迟根因;
    // minidump栈=update→d3d11→nvwgf2umx→WaitForSingleObject)。
    // 积压帧整体早退: 零dispatch零回读→GPU全速清队; meshIdx/bbIdx与
    // last*Alive_保持上一完成帧的快照对(render绘制一致性保持, 死粒子
    // VS life<=0 cull兜底); fwMaxLiveSlot_/窗口下限仅在新鲜帧更新, 无
    // 陈旧缩窗风险。首个update帧只发标记跳过1帧(覆盖init风暴)。
    // DONOTFLUSH: 轮询不隐式Flush(等价GL fence轮询不冲命令流)。
    // (#2540诊断) FCC_PQ_FQ=1跳过frameQuery的End+轮询(整个门控块旁路)
    static const bool s_pqFqOff = [] { const char* e = fcc::envGet("FCC_PQ_FQ"); return e && e[0] == '1'; }();
    if (gpu_->frameQuery && !s_pqFqOff) {
        bool firstMark = !gpu_->frameQueryPending;
        bool backlogged = false;
        if (gpu_->frameQueryPending) {
            HRESULT hr = ctx->GetData(gpu_->frameQuery, nullptr, 0,
                                      D3D11_ASYNC_GETDATA_DONOTFLUSH);
            // (#2354) 容差窗口: pending轮询超kProbeTolerance才算积压门控 —
            // 真GPU+DWM深管道query合法2-8帧完成, 旧"下帧首轮询未完成即积压"
            // 在Intel核显上恒门控=精灵粒子永不发射(xin实测连续600帧铁证);
            // 真冻结/启动风暴(#2269本意)pending数百帧, 仍被拦, 保护语义不损
            if (hr != S_OK) ++probePending_;
            else probePending_ = 0;
            backlogged = probePending_ > kProbeTolerance;
            // (#2354) GPU活着判据: presentedFps>5=帧真实上屏 — DComp管线
            // EVENT query可滞后数千帧而GPU正常出帧(xin UHD620实锤lag 5400帧
            // 与51fps真上屏并存)。上屏活着=队列流动=dispatch零死锁风险,
            // 积压判定解除(门控本意只防GPU真死锁冻结主线程, #2269)。
            if (backlogged && g_dx11.presentedFps > 5.0) {
                probePending_ = 0;
                backlogged = false;
            }
            // (#2354诊断) probe采样: hr错误码/连续pending数(定位query挂死类型)
            if (probePending_ == 13 || probePending_ == 60 ||
                (probePending_ > 0 && probePending_ % 600 == 0))
                LOGD("[probeDiag] hr=0x%08lX pending=%d tol=%d presFps=%.1f\n",
                         (unsigned long)hr, probePending_, kProbeTolerance,
                         g_dx11.presentedFps);
        }
        ctx->End(gpu_->frameQuery);       // 本帧标记(下帧首轮询)
        gpu_->frameQueryPending = true;
        if (backlogged || firstMark) {
            gpuBacklogSkips_++;
            // #2276: 早退帧(启动首帧必早退)也要把CPU可见的新激活类型并入掩码 —
            // 否则render()按陈旧/初值掩码在零发射器下照画全屏雨/水波pass
            // (粘滞位禁回读, 保留上次快照不丢)
            drawTypeMask_ |= cpuActiveTypeMask();
            if (gpuBacklogSkips_ == 1 || gpuBacklogSkips_ % 600 == 0)
                LOGW("[particles] GPU积压: 连续%d帧暂停dispatch+回读(防主线程冻结)\n",
                         gpuBacklogSkips_);
            return;
        }
        if (gpuBacklogSkips_) {
            LOGI("[particles] GPU积压解除: 暂停%d帧后恢复\n", gpuBacklogSkips_);
            gpuBacklogSkips_ = 0;
        }
    }

    // #2595 harness: 实际推进的物理帧计数(积压早退帧不到达此处; 快照锚定按此计)
    simEpoch_++;

    // ---- #2328 空转早退: 0活粒子+0发射+无任何pending操作 ----
    // 发射器在场但无粒子无发射(面板配置rate=0/演出间隙)时, defrag/physics/
    // compact大窗口CS与快照回读全是纯浪费 — 全链跳过, 本帧成本≈0。
    // render()照常(RT清屏+雨丝等程序化pass=真实渲染内容保留);
    // 自愈: 发射恢复/批到达 → idleNoWork=false下帧自动回全链。
    // 早退帧不submit快照(无新状态可拷), drawTypeMask_并入CPU可见激活类型
    // (与GPU积压早退分支同款, 防陈旧掩码漏画/误画)。
    if (idleNoWork()) {
        drawTypeMask_ |= cpuActiveTypeMask();
        drawTypeMask_ |= luaSpawnTypeMask_;
        return;
    }

    // 雨落地复用type14/15 dens: 无独立水花/水波发射器时也要有默认VFX
    phMark(1);   // #3119诊断: gates段(frameQuery/idleNoWork)
    fillDefaultTypeVfx(); // 统一兜底: 未初始化槽位填权威默认值

    ensureUBO();
    uploadEmitterData();
    // #2073/#9361: 鱼域收紧+网格维度计算(emit/physics上传共用单源;
    // 维度跳变清零bio grid)。emit可独立于physics dispatch执行,
    // 必须先于两者计算。
    computeFishDomain();

    // ---- per-variant参数缓冲 懒创建+脏标记上传(物理/发射/渲染全消费方前置) ----
    ensureVariantBuffer();
    if (gpu_->varParams.buf && variantDirty_.exchange(false))
        uploadVariantParamsDX();

    // ---- #2990 变体船体包围盒(t23) 懒创建+脏标上传 (cs_physics浮力消费) ----
    ensureHullBuffer();
    if (gpu_->hullParams.buf && hullDirty_.exchange(false))
        uploadHullParamsDX();

    // ---- emit常量(EmitUniform并入cbEmit r0) ----
    // GL版提前到所有dispatch之前上传是为规避GL驱动deferred验证(纯GL优化);
    // D3D11无此账 — 整块在emit dispatch前单次上传, 值同源等价。
    uint32_t emitEmitterCount = 0, emitMaxP = 0, emitAliveLimit = 0, emitTimeSeed = 0;
    float emitElapsed = 0.0f;
    {
        int recN = (int)emitters_.size();
        if (recN > 64) recN = 64;
        emitEmitterCount = (uint32_t)recN;   // 稳定槽位: 记录数含死槽占位
        emitMaxP = (uint32_t)maxParticles_;
        uint32_t aliveLimitPre = 0;
        for (auto& em : emitters_) {
            if (em.type < 0) continue;
            // #2529: uAliveLimit=Σ档位缩放后配额(与GPU per-emitter配额同源,
            // 低/中档全局上限同步下降)
            aliveLimitPre += (uint32_t)std::max(aq::scaleParticleMax(em.maxParticles), 0);
        }
        emitAliveLimit = aliveLimitPre;
        static uint32_t s_frameSeedPre = 0;
        s_frameSeedPre++;
        if (long long ps = particleRngSeedPin(); ps >= 0) {
            // #2595 harness: 钉seed → 每帧seed=f(回放原点epoch)(零rand消费, 跨进程可比)
            emitTimeSeed = (uint32_t)harnessSplitMix64((uint64_t)ps ^ (uint64_t)simEpoch_) | 1u;
        } else {
            emitTimeSeed = s_frameSeedPre * 2654435761u + (uint32_t)(rand() << 8) + 1u;
        }
        emitElapsed = (float)env_.time;
    }

    phMark(2);   // #3119诊断: prep段(vfx/UBO/emitter/fishDomain/variant/emit常量)
    // 生物网格活跃判定(#3323提前到帧首: bioGrid计数器[83..86]清零并入下方
    // counters多段单dispatch; 判定为纯读(emitters_+registry), update内无变异点)
    bool anyFishBio = false;
    {
        auto& regBioPre = ParticleRegistry::instance();
        for (const auto& em : emitters_) {
            if (em.type < 0) continue;
            if (regBioPre.behaviorOf(em.type) == (int)ParticleType::Fish) {
                anyFishBio = true;
                break;
            }
        }
    }
    // ---- Pass 0: freeList 重建 + 窗口安全下限收集 (详见cs_defrag) ----
    // 上一帧 emit/physics 已完成 = 粒子数据静态快照: CPU清零
    // freeCount/maxLiveSlot[81]/liveCount[82] → defrag CS 扫描窗口
    // (语义见GL版注释: liveCount替代伪active, maxLiveSlot作窗口回落硬下限)
    tTag("pre-defrag");
    physDefragPass(anyFishBio);

    luaSpawnPass();

    luaSetStatePass();

    // ---- Pass 1: 物理步进 ----
    // (DX版init已全量编译含physics — 无GL懒加载账; 保留懒加载守卫做
    // 热重载失败后的防御重建路径)
    tTag("post-defrag");
    // (#2595拆分D3) 8单元懒加载兜底: 单单元失败仅跳过该单元dispatch+dbgPrint不阻塞
    for (int u = 0; u < 8; u++) {
        if (!gpu_->csPhys[u]) {
            if (!compileCSFrom(kPhysUnitRel[u], &gpu_->csPhys[u]))
                LOGW("[particles] #2595 懒加载失败: %s (跳过该单元dispatch)\n",
                         kPhysUnitRel[u]);
            tTag("phys-load");
        }
    }
    if (!physUnitsReady(gpu_->csPhys)) return;
    // (#3298 refine3项15) 电场索引表构建CS懒加载兜底(失败=field全扫退化)
    if (!gpu_->csFieldList)
        compileCSFrom("hlsl/particle/cs_phys_field_list.hlsl", &gpu_->csFieldList);

    int totalEmit = stats_.emitAccumulator;
    int fwBurstCap = 0;
    int csRange = physWindowCalc(fwBurstCap);
    dxb::EnvParams envU = physEnvFill(dt, csRange);
    // b0上传(DYNAMIC+MAP_DISCARD — GL orphan式重分配同义零同步)
    uploadCb(gpu_->cbEnv, &envU, sizeof(envU));

    // ---- physics b1(PhysicsParams) + 绑定/dispatch ----
    TypeTables tt;
    buildTypeTablesDX(tt);
    // 生物网格: 域=鱼域收紧值(#2073); 无鱼发射器时uBioGrid.x=0全路径旁路
    // (#3323)anyFishBio判定已提前到帧首(清零合并), 此处直接复用
    bool wmActivePhy = false;
    dxb::PhysicsParams pp = physParamsFill(tt, wmActivePhy, anyFishBio);
    uploadCb(gpu_->cbPhysics, &pp, sizeof(pp));

    // (#3323) 生物网格计数器[83..86]清零已并入帧首physDefragPass的counters
    // 多段单dispatch(defrag门关闭时其内独立补清) — 原独立clearUavRangeDX删除
    // 每次物理更新独占一批触水事件，渲染帧可能比物理帧更频繁。
    if (gpu_->waterEvents.uav) {
        const UINT weZero[4] = {};
        ctx->ClearUnorderedAccessViewUint(gpu_->waterEvents.uav, weZero);
    }
    physDispatchPass(csRange, wmActivePhy, dispatchBudgetLeft, phMark, tTag, tMs);
    phMark(4);   // #3119诊断: phys段(8单元dispatch, deferred时≈0)
    if (logDebugEnabled() && gpu_->waterEvents.buf && gpu_->readScratch) {
        const double nw = platformGetTime();
        D3D11_BOX box = {0, 0, 0, 16 + 32 * 16, 1, 1};
        ctx->CopySubresourceRegion(gpu_->readScratch, 0, 0, 0, 0,
                                   gpu_->waterEvents.buf, 0, &box);
        D3D11_MAPPED_SUBRESOURCE mapped = {};
        if (SUCCEEDED(ctx->Map(gpu_->readScratch, 0, D3D11_MAP_READ, 0, &mapped))) {
            const uint32_t* u = (const uint32_t*)mapped.pData;
            const uint32_t nEv = u[0];
            if (nEv > 0) {
                LOGD("[weDiag] t=%.3f n=%u align=%.2f mask=%d C=(%.6f,%.6f,%.4f,%.4f)\n",
                     nw, nEv, oceanAlignA_[0], wmActivePhy ? 1 : 0,
                     oceanAlignC_[0], oceanAlignC_[1], oceanAlignC_[2], oceanAlignC_[3]);
                const uint32_t nLog = nEv < 32u ? nEv : 32u;
                for (uint32_t i = 0; i < nLog; i++) {
                    float ev[4] = {};
                    memcpy(ev, u + 4 + i * 4, sizeof(ev));
                    LOGD("[weDiag] i=%u iuv=(%.3f,%.3f) sig=%.5f amp=%.6g\n",
                         i, ev[0], ev[1], ev[2], ev[3]);
                }
            }
            ctx->Unmap(gpu_->readScratch, 0);
        }
    }
    clearCsUavs(0, 8);
    clearCsSrvs(dxb::kTMeshVerts, 2);   // t4/t5 物理触水网格
    clearCsSrvs(dxb::kTMeshVarOff, 1);
    clearCsSrvs(dxb::kTAtlas, 16);   // t32..t47
    clearCsSrvs(dxb::kTFieldList, 2);   // (#3298) t51/t52电场索引表SRV解绑

    emitPass(totalEmit, csRange, anyFishBio, wmActivePhy, tt,
             emitEmitterCount, emitMaxP, emitAliveLimit, emitTimeSeed, emitElapsed,
             dispatchBudgetLeft, tMs);

    // ---- #2328 帧末回读已异步化: 下方原R1(counters[81..82]窗口下限/真活数)
    // + R2(counters全量352B统计/fwSfx事件)同步读(Copy+Map阻塞=每帧CPU↔GPU
    // 同步点, M档实测把GPU管线延迟折叠为part=50ms)全部删除 —
    // 改由帧末submitAsyncReadbacks()提交staging快照+EVENT标记,
    // 下帧pollAsyncReadbacks()零阻塞消费(数据滞后1~2帧, 实例数/统计
    // 滞后语义与"渲染实例数=上帧分类活数"既有设计同向)。
    tTag("post-emit");
    phMark(5);   // #3119诊断: emit段(Pass2发射dispatch)

    // 活跃类型掩码: 有发射器的类型必画; stickyTypes_(异步快照刷新的
    // emitterAlive粘滞位)并住仍在消亡的粒子类型
    // (满池全类型实例化会把FPS拖到个位数, 故按掩码跳过无发射器/无存活类型)
    uint64_t typeMask = cpuActiveTypeMask();   // 发射器(emitRate>0) ∪ lua spawn批
    typeMask |= stickyTypes_;
    // 流光随机域也能生出萤火虫；绘制按压缩后的昆虫实例数调度。
    if (lastInsectAlive_ > 0) typeMask |= 1ull << (int)ParticleType::Insect;
    // spawn_batch出生类型并入(无emitter的类型渲染掩码缺口)
    typeMask |= luaSpawnTypeMask_;
    // #2491 泡泡(v9)/气球(v6-8)破裂直生子粒子(t8水滴/t3碎片)无发射器:
    // 渲染pass按drawTypeMask_调度, 场景无t8/t3发射器时雪雹/纸片pass整体
    // 跳过 → 破裂飞溅0绘制=特效完全不可见(风主#11608)。t2类型在场即预置
    // 子粒子类型位; 无活粒子时相应pass实例数=0, 零开销。
    if (typeMask & (1ull << 2)) typeMask |= (1ull << 3) | (1ull << 8);
    // 鱼、程序雨和水面特效不写触水事件。保留上帧类型，覆盖触水当帧消亡的粒子。
    constexpr uint64_t noImpact = (1ull << (int)ParticleType::Fish) |
                                  (1ull << (int)ParticleType::Rain) |
                                  (1ull << (int)ParticleType::Splash) |
                                  (1ull << (int)ParticleType::Ripple);
    gpu_->waterEventsReady = gpu_->waterEvents.uav && oceanAlignA_[0] > 0.5f &&
                             ((drawTypeMask_ | typeMask) & ~noImpact) != 0;
    drawTypeMask_ = typeMask ? typeMask : 0ull;
    // 慢帧探针输出 (">200ms=卡死级冻结, 正常稳态<5ms)
    {
        double updMs = std::chrono::duration<double, std::milli>(
                           std::chrono::steady_clock::now() - updClock0).count();
        if (updMs > 200.0)
            LOGW("[upd-slow] dispatch序列=%.0fms (alive=%d em=%d)\n",
                     updMs, stats_.activeParticles, (int)emitters_.size());
    }
    // 渲染实例数 ≥ 本帧物理CS窗口 (csRangeFloor_): fwAllocChild分配限制在窗口内,
    // 活粒子索引恒 < csRange → 烟花/昆虫星尘不再触发满池1M实例化 (满池=2fps)
    // #2328: emCap全量预置 → 活数+烟花爆发预置渐进(同csRange改造, 依据①~④)
    {
        int aliveR = std::max(stats_.activeParticles, 0);
        int extra = 64;
        int need = std::max(aliveR, totalEmit) + fwBurstCap / 8 + extra;
        if (need < 32) need = 32;
        if (need < csRangeFloor_) need = csRangeFloor_;
        if (need > maxParticles_) need = maxParticles_;
        // 快升慢降(同csRange; compact扫描窗口缩错会切活粒子=渲染闪烁)
        if (need >= renderInstanceCount_) {
            renderInstanceCount_ = need;
            renderInstShrinkHold_ = 5;
        } else if (renderInstShrinkHold_ > 0) {
            renderInstShrinkHold_--;
            need = renderInstanceCount_;
        } else {
            renderInstanceCount_ = need;
            renderInstShrinkHold_ = 5;
        }
    }

    phMark(6);   // #3119诊断: pemit段(typeMask/renderInstanceCount CPU)
    compactSortPass(tt, phMark, tTag);

    // 轨迹记录: 分隔采样(owner线程)
    if (trackActive_) {
        trackAccum_ += dt;
        trackElapsed_ += dt;
        if (trackAccum_ >= trackInterval_) {
            trackAccum_ = 0.0f;
            trackSample();   // [E-挂载点] DX回读采样在render侧实现
        }
    }

    if (tFirst) {
        tTag("update-end");
        firstFrameTimed_ = true;
    }
    // Lua自注册管线(F#2173接入): 帧首排空跨线程上传队列 + CS dispatch
    // (与GL版particle_system_opengl.cpp update末尾同位置语义)。
    // dispatchCS内部对无注册管线/编译失败零开销早退; D3D11 immediate context
    // 上执行(主线程直跑模型, 规范§5)。
    if (!luaPipelines_.empty()) {
        luaPipelines_.drainUploads();
        luaPipelines_.dispatchCS(env_.time);
    }
    // #2595 Phase3 金标准harness: 到达预约帧 → 全池回读写盘(一次性阻塞Map+Copy,
    // 诊断专用非常态路径); 数据=本帧全部dispatch完成后的粒子池终态。
    // hands-off触发: env FCC_PHYS_SNAPSHOT=<执行帧> + FCC_PHYS_SNAPSHOT_OUT=<路径前缀>
    // (+FCC_PHYS_SNAPSHOT_EXIT=落盘后走正常退出链 — 无人值守跑批)
    // (进程内零RPC交互=跨进程逐帧可比; main/fs后缀区分双池实例)
    static const long long s_envSnapAt = [] {
        long long r = -1;
        if (const char* e = fcc::envGet("FCC_PHYS_SNAPSHOT")) {
            long long v = atoll(e);
            if (v > 0) r = v;
        }
        return r;
    }();
    static const std::string s_envSnapOut = [] {
        std::string s;
        if (const char* e = fcc::envGet("FCC_PHYS_SNAPSHOT_OUT")) s = e ? e : "";
        return s;
    }();
    static const bool s_envSnapExit = fcc::envGet("FCC_PHYS_SNAPSHOT_EXIT") != nullptr;
    if (snapAtEpoch_ < 0 && s_envSnapAt > 0 && !s_envSnapOut.empty()) {
        snapAtEpoch_ = s_envSnapAt;
        snapPath_ = s_envSnapOut + (this == g_particleSystemFS ? ".fs.bin" : ".main.bin");
    }
    if (snapAtEpoch_ >= 0 && simEpoch_ >= snapAtEpoch_) {
        snapAtEpoch_ = -1;
        bool wrote = false;
        size_t bytes = (size_t)maxParticles_ * kParticleSlotBytes;
        std::vector<uint8_t> buf(bytes);
        if (!readParticlePoolDX(reinterpret_cast<float*>(buf.data()), maxParticles_)) {
            LOGW("[physSnap] 回读失败 epoch=%lld pool=%d\n", simEpoch_, maxParticles_);
        } else if (FILE* fp = fcc::fileOpen(snapPath_.c_str(), "wb")) {
            fwrite(buf.data(), 1, bytes, fp);
            fclose(fp);
            wrote = true;
            LOGI("[physSnap] epoch=%lld pool=%d written %s (%lluB)\n", simEpoch_,
                     maxParticles_, snapPath_.c_str(), (unsigned long long)bytes);
        } else {
            LOGW("[physSnap] 无法打开 %s\n", snapPath_.c_str());
        }
        if (wrote && s_envSnapExit) g_viewer.shouldExit = true;
    }
    phMark(9);   // #3119诊断: tail段(track/lua/physSnap)
    if (s_updDbgOn && ++s_updPhN >= 30) {
        LOGD("[updP] frames=%d gates=%.2f prep=%.2f defrag=%.2f phys=%.2f "
                 "emit=%.2f pemit=%.2f compact=%.2f sorts=%.2f tail=%.2f\n",
                 s_updPhN, s_updPh[0], s_updPh[1], s_updPh[2], s_updPh[3],
                 s_updPh[4], s_updPh[5], s_updPh[6], s_updPh[7], s_updPh[8]);
        memset(s_updPh, 0, sizeof(s_updPh));
        s_updPhN = 0;
    }
    if (s_updDbgOn) {   // #3119: 轮换GPU探针环+收割最老帧+2s窗打印
        g_pgWr = (g_pgWr + 1) % kPgRing;
        PgSet& old = g_pgSet[(g_pgWr + 1) % kPgRing];
        for (int i = 0; i < kPgPhases; i++) {
            double ms = old.p[i].pollMs();
            if (ms >= 0.0) {
                g_pgSum[i] += ms;
                g_pgCnt[i]++;
            }
        }
        if (!g_pgWinStarted) {
            g_pgWinStarted = true;
            g_pgWinT = platformGetTime();
        }
        if (platformGetTime() - g_pgWinT >= 2.0) {
            LOGD("[updPG] gates=%.2f prep=%.2f defrag=%.2f phys=%.2f "
                     "emit=%.2f pemit=%.2f compact=%.2f sorts=%.2f tail=%.2f "
                     "(n=%d)\n",
                     g_pgCnt[0] ? g_pgSum[0] / g_pgCnt[0] : -1.0,
                     g_pgCnt[1] ? g_pgSum[1] / g_pgCnt[1] : -1.0,
                     g_pgCnt[2] ? g_pgSum[2] / g_pgCnt[2] : -1.0,
                     g_pgCnt[3] ? g_pgSum[3] / g_pgCnt[3] : -1.0,
                     g_pgCnt[4] ? g_pgSum[4] / g_pgCnt[4] : -1.0,
                     g_pgCnt[5] ? g_pgSum[5] / g_pgCnt[5] : -1.0,
                     g_pgCnt[6] ? g_pgSum[6] / g_pgCnt[6] : -1.0,
                     g_pgCnt[7] ? g_pgSum[7] / g_pgCnt[7] : -1.0,
                     g_pgCnt[8] ? g_pgSum[8] / g_pgCnt[8] : -1.0, g_pgCnt[0]);
            memset(g_pgSum, 0, sizeof(g_pgSum));
            memset(g_pgCnt, 0, sizeof(g_pgCnt));
            g_pgWinT = platformGetTime();
        }
    }
    // ---- #2328 帧末提交异步回读快照(全链dispatch已入队, 快照=帧末终态;
    //      Copy×4+fwSfx清零+End标记全异步零阻塞, 下帧起零阻塞消费) ----
    submitAsyncReadbacks();
    ctx->CSSetShader(nullptr, nullptr, 0);
}

// ============================================================================
// (#3320 refine3项19) update()按物理管线域拆分 — 以下各Pass段纯搬运自update
// (行为零变更; 计时探针phMark/tTag/预算闸budgetLeft/tMs由update经参数注入)
// ============================================================================

// Pass 0: freeList 重建 + 窗口安全下限收集 (详见cs_defrag)
// 上一帧 emit/physics 已完成 = 粒子数据静态快照: CPU清零
// freeCount/maxLiveSlot[81]/liveCount[82] → defrag CS 扫描窗口
// (语义见GL版注释: liveCount替代伪active, maxLiveSlot作窗口回落硬下限)
void ParticleSystem::physDefragPass(bool anyFishBio) {
    auto* ctx = g_dx11.context;
    // (#3323) 同缓冲清零合并: counters三段(defrag基线)+bioGrid段(fish时)
    // 单dispatch; defrag门关闭时bioGrid段独立补清(清零语义不变, 两清零点间
    // [83..86]无任何读写: defrag只碰[0]/[81..82]/[502], emit只碰[2+id])
    const bool clearBioGrid = anyFishBio && gpu_->bioGrid.buf;
    if (gpu_->csDefrag && csRangeFloor_ > 0) {
        // 真GPU铁律: partial box写静默丢弃 → GPU侧range ClearUAV(命令流内
        // 先于defrag dispatch, 与原CPU写同序同语义)
        const UINT defragZeros[4][2] = {
            {0, 1},     // freeCount
            {81, 2},    // maxLiveSlot/liveCount
            {502, 1},   // freeCursor(#2540头弹游标归零)
            {83, 4},    // 生物网格计数器[83..86]帧首清零(供本帧统计)
        };
        clearUavRangesDX(gpu_->counters.buf, 4, defragZeros,
                         clearBioGrid ? 4 : 3);
    } else if (clearBioGrid) {
        clearUavRangeDX(gpu_->counters.buf, 4, 83, 4);
    }
    if (gpu_->csDefrag && csRangeFloor_ > 0) {
        dxb::DefragParams dp = {};
        dp.uDefragRange = csRangeFloor_;
        // 预算: 真活数×3+2048 (下限4096, 上限窗口) — 分配聚集低索引 → 窗口可回落;
        // 爆发期饥饿由环抢(偷活拖尾)兜底
        int aliveEst = std::max(stats_.activeParticles, 0);
        int budget = aliveEst * 3 + 2048;
        if (budget < 4096) budget = 4096;
        if (budget > csRangeFloor_) budget = csRangeFloor_;
        dp.uDefragBudget = budget;
        uploadCb(gpu_->cbDefrag, &dp, sizeof(dp));
        ctx->CSSetShader(gpu_->csDefrag, nullptr, 0);
        ctx->CSSetConstantBuffers(1, 1, &gpu_->cbDefrag);
        bindUav(dxb::kUDefragParticles, gpu_->particles.uav);
        bindUav(dxb::kUDefragFreeList, gpu_->freeList.uav);
        bindUav(dxb::kUDefragCounters, gpu_->counters.uav);
        int defragGroups = (csRangeFloor_ + 63) / 64;
        ctx->Dispatch(defragGroups, 1, 1);
        clearCsUavs(0, 8);
    }
}

// Pass 0b: Lua精确批出生 (defrag重建freeList后/物理前)
// 消费staging队列一批/帧(2048项); 快照批先cs_lua_clear逐type清场
// (死态+orphan标记→同帧physics的b1_recycle统一回收)再出生 —
// 同帧原子"清+写", 渲染层数据纯函数快照。
void ParticleSystem::luaSpawnPass() {
    auto* ctx = g_dx11.context;
    {
        LuaSpawnEntry entry;
        {
            std::lock_guard<std::mutex> lk(luaSpawnMtx_);
            if (!luaSpawnPending_.empty()) {
                entry = std::move(luaSpawnPending_.front());
                luaSpawnPending_.erase(luaSpawnPending_.begin());
                luaSpawnConsumed_++;   // 水位: move脉冲消费的门栏
            }
        }
        TypeTables tt;
        buildTypeTablesDX(tt);
        if (!entry.clearTypes.empty() && gpu_->csLuaClear) {
            for (int ct : entry.clearTypes) {
                dxb::LuaClearParams lp = {};
                lp.uMaxParticles = maxParticles_;
                lp.uClearType = ct;
                uploadCb(gpu_->cbLuaClear, &lp, sizeof(lp));
                ctx->CSSetShader(gpu_->csLuaClear, nullptr, 0);
                ctx->CSSetConstantBuffers(1, 1, &gpu_->cbLuaClear);
                bindUav(dxb::kULuaClrParticles, gpu_->particles.uav);
                int clearGroups = (maxParticles_ + 63) / 64;
                ctx->Dispatch(clearGroups, 1, 1);
                clearCsUavs(0, 8);
            }
            ctx->CSSetShader(nullptr, nullptr, 0);
        }
        const std::vector<float>& batch = entry.items;
        if (!batch.empty() && (!gpu_->csLuaSpawn || !gpu_->luaSpawnStage.buf)) {
            // (#2517诊断) CS未就绪回插 — 观察回插是否发生后丢失
            LOGD("[spawnDiag] Pass0b 回插 cs=%p stage=%p type=%d count=%d\n",
                     (void*)gpu_->csLuaSpawn, (void*)gpu_->luaSpawnStage.buf,
                     entry.clearTypes.empty() ? -1 : entry.clearTypes[0],
                     (int)(batch.size() / 20));
            std::lock_guard<std::mutex> lk(luaSpawnMtx_);
            luaSpawnPending_.insert(luaSpawnPending_.begin(), std::move(entry));
        } else if (!batch.empty() && gpu_->csLuaSpawn && gpu_->luaSpawnStage.buf) {
            int cnt = (int)(batch.size() / 20);
            if (cnt > 2048) cnt = 2048;
            // (#2517诊断) 批次实际dispatch — 与snapshotBatch成对核销
            LOGD("[spawnDiag] Pass0b dispatch type=%d count=%d\n",
                     entry.clearTypes.empty() ? -1 : entry.clearTypes[0], cnt);
            // 真GPU铁律: partial box写静默丢弃 → hdr+batch合并整buffer单写
            // (CS按count门控读取, 尾部陈旧数据无害)
            static std::vector<uint8_t> spawnStageFull(16 + 2048 * 80, 0);
            uint32_t hdr[4] = {(uint32_t)cnt, 0, 0, 0};
            memcpy(spawnStageFull.data(), hdr, 16);
            memcpy(spawnStageFull.data() + 16, batch.data(), (size_t)cnt * 80);
            updSub(gpu_->luaSpawnStage.buf, 0, spawnStageFull.data(),
                   spawnStageFull.size());

            dxb::LuaSpawnParams lp = {};
            lp.uMaxParticles = maxParticles_;
            lp.uPhysRange = std::max(csRangeFloor_, 512);
            lp.uTimeSeedLS = (int)(uint32_t)((uint32_t)(env_.time * 1000.0) ^ 0x9E3779B9u);
            lp.uImgContent = {imgContentRect_[0], imgContentRect_[1],
                              imgContentRect_[2], imgContentRect_[3]};
            lp.uScreenRT = {(float)screenW_, (float)screenH_, 0.0f, 0.0f};
            memcpy(lp.uTexBase, tt.texBase, sizeof(lp.uTexBase));
            memcpy(lp.uTypeVariantCount, tt.variantCount,
                   sizeof(lp.uTypeVariantCount));
            uploadCb(gpu_->cbLuaSpawn, &lp, sizeof(lp));
            ctx->CSSetShader(gpu_->csLuaSpawn, nullptr, 0);
            ctx->CSSetConstantBuffers(1, 1, &gpu_->cbLuaSpawn);
            bindUav(dxb::kULuaSpawnParticles, gpu_->particles.uav);
            bindUav(dxb::kULuaSpawnFreeList, gpu_->freeList.uav);
            bindUav(dxb::kULuaSpawnCounters, gpu_->counters.uav);
            bindUav(dxb::kULuaSpawnStaging, gpu_->luaSpawnStage.uav);
            bindUav(dxb::kULuaSpawnSlotEpochs, gpu_->slotEpochs.uav);
            int lsGroups = (cnt + 63) / 64;
            ctx->Dispatch(lsGroups, 1, 1);
            clearCsUavs(0, 8);
            ctx->CSSetShader(nullptr, nullptr, 0);
        }
    }
}

// Pass 0c: Lua活粒子属性批更新 (set_state, 出生后/物理前)
// 消费staging一批/帧(2048条): 全池扫描dispatch→命中窄写。
void ParticleSystem::luaSetStatePass() {
    auto* ctx = g_dx11.context;
    {
        std::vector<float> batch;
        {
            std::lock_guard<std::mutex> lk(luaSetStateMtx_);
            if (!luaSetStatePending_.empty()) {
                batch = std::move(luaSetStatePending_.front());
                luaSetStatePending_.erase(luaSetStatePending_.begin());
            }
        }
        if (!batch.empty() && gpu_->csLuaSetState && gpu_->luaSetStateStage.buf) {
            int cnt = (int)(batch.size() / 12);
            if (cnt > 2048) cnt = 2048;
            if (cnt > 0) {
                // 真GPU铁律: partial box写静默丢弃 → hdr+batch合并整buffer单写
                static std::vector<uint8_t> setStateFull(16 + 2048 * 48, 0);
                uint32_t hdr[4] = {(uint32_t)cnt, 0, 0, 0};
                memcpy(setStateFull.data(), hdr, 16);
                memcpy(setStateFull.data() + 16, batch.data(),
                       (size_t)cnt * 48);
                updSub(gpu_->luaSetStateStage.buf, 0, setStateFull.data(),
                       setStateFull.size());
                TypeTables tt;
                buildTypeTablesDX(tt);
                dxb::LuaSetStateParams sp = {};
                sp.uMaxParticles = maxParticles_;
                memcpy(sp.uTexBase, tt.texBase, sizeof(sp.uTexBase));
                memcpy(sp.uTypeVariantCount, tt.variantCount,
                       sizeof(sp.uTypeVariantCount));
                uploadCb(gpu_->cbLuaSetState, &sp, sizeof(sp));
                ctx->CSSetShader(gpu_->csLuaSetState, nullptr, 0);
                ctx->CSSetConstantBuffers(1, 1, &gpu_->cbLuaSetState);
                bindUav(dxb::kULuaSetParticles, gpu_->particles.uav);
                bindUav(dxb::kULuaSetStaging, gpu_->luaSetStateStage.uav);
                int ssGroups = (maxParticles_ + 63) / 64;
                ctx->Dispatch(ssGroups, 1, 1);
                clearCsUavs(0, 8);
                ctx->CSSetShader(nullptr, nullptr, 0);
            }
        }
    }
}

// CS 处理范围: 活跃粒子按需扩窗(fwAllocChild环抢/候选限制在
// [0, csRange)内 → 活粒子索引恒 < csRange; 详见GL版注释)
// 出参fwBurstCap=烟花爆发预置容量(update后续renderInstanceCount消费)
int ParticleSystem::physWindowCalc(int& fwBurstCap) {
    int totalEmit = stats_.emitAccumulator;
    // #2328 窗口活数化: 旧公式 max(emCap,alive)×2+512 (emCap=全发射器
    // maxParticles之和)使0~百粒子场景也扫数千~数万槽(实测100粒子60ms/帧,
    // GPU端defrag/physics/compact三大CS全按窗口跑)。新公式按活数+本帧
    // 发射请求渐进扩窗 — 依据(安全性论证):
    //  ① alive含全部子粒子(拖尾/水花/死亡尘/爆星), 每帧增量≤trailHz×dt
    //    ×alive远小于窗口余量, 渐进扩窗恒领先需求;
    //  ② 出生槽位>窗口时 cs_emit/cs_lua_spawn 经 atomicMax(maxLiveSlot)
    //    自动扩窗下帧覆盖(lua路径既有语义, cs_lua_spawn.hlsl头注);
    //  ③ 烟花爆星单帧需求=壳数×~300 超出渐进量 — 保留烟花容量×8爆发预置
    //    (首帧爆~8×壳, 剩余跨帧续喷=池紧既有语义, fireworks.hlsl
    //    "跨帧续喷直至爆星齐全"); 纯烟花场景预置≥旧公式, 无行为倒退。
    //  ④ 缩窗需连续K帧观测确认(异步快照滞后≤2帧, 防陈旧快照缩窗切活
    //    粒子); 升窗立即生效。
    for (const auto& em : emitters_) {
        if (em.type < 0) continue;
        int bt = (int)em.type;
        if (bt >= (int)ParticleType::Count)   // 动态类型按行为域查表
            bt = ParticleRegistry::instance().behaviorOf(bt);
        if (bt == (int)ParticleType::Firework)
            fwBurstCap += std::max(aq::scaleParticleMax(em.maxParticles), 0);
    }
    if (fwBurstCap > 0) fwBurstCap = std::min(fwBurstCap * 8, maxParticles_);
    int alive = std::max(stats_.activeParticles, 0);
    // fwMaxLiveSlot_(defrag帧首收集的最大活/待回收索引∪emit新分配索引)
    // 作硬下限(语义见GL版注释)
    // (#2354闪烁根修) 恢复×2余量公式: alive来自异步快照, 设计滞后2-3帧,
    // 但GPU队列积压时(EVENT query pending数百帧, xin实测600=容差打满)快照
    // 滞后达数百帧 — 精确上界(alive+totalEmit+256)在该场景把增长期活粒子
    // 切出窗外(物理不更新+渲染不画=消失又闪现)。×2+512余量自#2328起
    // 覆盖发射增长期, 久经考验; 物理扫描量微增(≤2×)换窗口不变量不破。
    int csRange = std::max(alive * 2, totalEmit * 2) + 512 + fwBurstCap;
    // (#2354闪烁根修②) CPU侧确定性上界: 活粒子数≤活跃发射器容量和 —
    // 这是CPU每帧实值(零滞后), 彻底消除窗口对滞后GPU快照的依赖: 积压
    // 数百帧时按陈旧alive算的窗口无论×几都可能不足(burst增长期), 容量
    // 下界在数学上恒覆盖全部可能活粒子。封顶maxParticles_防容量虚高。
    // (#3124) 出生账本(liveBound=alive+pendingBirths_)替代方案已实测放弃:
    // 窗口变小→defrag预算/freeList范围变化→槽位索引分配重排, 池快照内容
    // 改变(风主#15830严禁改变粒子运动行为, 且索引重排有#2354闪烁语义风险);
    // phys实测亦与窗口大小基本无关(CSFORCE 64 vs 2048只差≈13%), 过扫描
    // 不是成本主因 → 保留emCap原语义, 削减改走shader逐位等价访存优化。
    {
        int emCap = 0;
        for (const auto& em : emitters_)
            if (em.type >= 0) emCap += std::max(aq::scaleParticleMax(em.maxParticles), 1);
        emCap = std::min(emCap, maxParticles_);
        if (csRange < emCap) csRange = emCap;
    }
    if (csRange < 512) csRange = 512;
    {
        int mlFloor = (int)fwMaxLiveSlot_ + 64;
        if (csRange < mlFloor) csRange = mlFloor;
    }
    if (csRange > maxParticles_) csRange = maxParticles_;
    // 快升慢降: 缩窗需连续K帧确认(K=3+异步滞后2帧=5帧≈83ms)
    // (#2540) 积压期(probePending_>8)禁缩窗逻辑移除: 旧尾弹分配无聚集
    // 保证, 陈旧快照缩窗有切窗外活粒子风险; 头弹改造后新分配恒聚集
    // 低索引(活槽max≤fwMaxLiveSlot_快照+64恒安全, 陈旧快照只高不低),
    // 且积压禁缩曾形成死锁(窗口大→GPU忙→禁缩窗→窗口大), xin实测窗口
    // 钉1662+不回落。5帧确认期足以吸收2-3帧快照滞后。
    if (csRange >= csRangeFloor_) {
        csRangeFloor_ = csRange;
        csRangeShrinkHold_ = 5;
    } else if (csRangeShrinkHold_ > 0) {
        csRangeShrinkHold_--;
        csRange = csRangeFloor_;    // 观测期保持现窗(快照不可信)
    } else {
        csRangeFloor_ = csRange;    // 确认缩窗
        csRangeShrinkHold_ = 5;
    }
    // (#3124诊断) FCC_CSFORCE=<n> 强制物理CS窗口(覆盖快升慢降结果, 封顶池容量)
    // — 决定性A/B: 窗口64 vs 容量级下 phys段GPU ms是否变化, 判定成本是否线程数驱动。
    // env未设置=零影响(生产路径不变)。
    {
        static const int s_csForce = [] {
            const char* e = getenv("FCC_CSFORCE");
            return e ? std::max(atoi(e), 0) : 0;
        }();
        if (s_csForce > 0) csRange = std::min(s_csForce, maxParticles_);
    }
    return csRange;
}


// cbEnv(b0)填充: 全局风/世界尺度/每类型物理表/鼠标交互+扫掠轨迹环/风系数
// (纯CPU填充, 无GPU调用; 副作用=smoke鼠标快照/env_.scatterImpulse衰减)
dxb::EnvParams ParticleSystem::physEnvFill(float dt, int csRange) {
    dxb::EnvParams envU = {};
    // 全局风消灭旧面板风 — uWindBase恒0 (越界/无归属粒子回退=无风),
    // w=全局湍流(越界粒子湍流噪声同全局);
    // 正常粒子走per-emitter emitters[em].windEnv(外部注入+全局湍流)
    envU.uWindBase = {0, 0, 0, env_.globalTurb};
    // 全局风: xy=等效向量(形态学消费: 纸折态等), z=全局湍流
    envU.uGlobalWind = {env_.globalWindX, env_.globalWindY, env_.globalTurb, 0};
    envU.uWindParams = {env_.windScale, env_.windTimeScale, env_.time,
                        env_.viewScale};   // 图片缩放比 → CS 绕pivot变换粒子
    envU.uViewScale2 = {env_.viewScaleY, 0, 0, 0};   // RT高比例独立跟随
    envU.uImgContent = {imgContentRect_[0], imgContentRect_[1],
                        imgContentRect_[2], imgContentRect_[3]};
    envU.uScreenRT = {(float)screenW_, (float)screenH_, 0.0f, 0.0f};
    envU.uGround = {env_.groundY, env_.groundBounce,
                    typeVfx_[7][2], typeVfx_[7][2]};  // z=水花强度vfxC; w=水波时长参考
    envU.uBoundsMin = {env_.boundMinX, env_.boundMinY, env_.boundMinZ,
                       env_.viewPivotX};   // 缩放枢轴 X
    envU.uBoundsMax = {env_.boundMaxX, env_.boundMaxY, env_.boundMaxZ,
                       env_.viewPivotY};   // 缩放枢轴 Y
    envU.uFrameParams = {dt, (float)csRange,   // CS只处理[0,csRange)范围的粒子
                         env_.viewDeltaX,      // 视图偏移增量X (图片拖动)
                         env_.viewDeltaY};
    envU.uCollision = {0.25f,   // 像素碰撞alpha阈值(v5)
                       0.3f,    // bounce factor
                       0.7f,    // friction
                       (float)screenW_};
    envU.uCollision2 = {(float)screenH_,
                        typeVfx_[7][0],   // 雨密度(vfxA) → CS 水花生成环
                        typeVfx_[7][1],   // 雨丝粗细(vfxB) → 水波尺寸
                        0.0f};
    // uCollision2.w: 已废弃的全局像素碰撞开关 — 保留为"任一类型启用"标志
    bool anyPixelCollision = false;
    for (int i = 0; i < kMaxParticleTypes; i++) {
        if (typePixelCollision_[i] > 0.5f) { anyPixelCollision = true; break; }
    }
    envU.uCollision2.w =
        (anyPixelCollision && collisionTexture_) ? 1.0f : 0.0f;
    // === 每类型物理参数 → 直接填充 (重力按世界尺度: 图片渲染高=100m) ===
    // #2720: 旧固定980px/s² → 图片渲染越小相对坠速越快。
    // k=图片渲染高/1000(实时, main_dx11每帧推worldImgH_; imgContentRect_受RT量化
    // 滞回污染不可用): 重力×k + shader端二次阻力÷k → 终端坠速∝k(轨迹形状相似),
    // 落叶/雪花/花瓣/纸片/轻飘物/器物全类型穿越图片时间与渲染尺寸无关。
    // 滑条坠速通道(turbFactor槽)在shader侧同×k; 天气绝对坠速(fallAbs)CPU已
    // 按图片高换算不缩放。无图/未推→回退屏幕高。
    const float worldH = (worldImgH_ > 1.0f ? worldImgH_
                        : ((float)(worldH_ > 0 ? worldH_ : screenH_)));
    const float worldK = worldH / 1000.0f;
    envU.uWorldScale = {worldK, worldH, 0.0f, 0.0f};
    // 收集emitter的per-type override (windFactor/mass)
    float overrideWind[17] = {};
    bool hasWindOverride[17] = {};
    float overrideMass[17] = {};
    bool hasMassOverride[17] = {};
    for (auto& em : emitters_) {
        if (em.type < 0) continue;
        int ti = (int)em.type;
        if (ti < 0 || ti >= (int)ParticleType::Count) continue;
        // #2434: override数组仅17槽(0-16), type17(Bubble)越界 → 跳过记录
        // (Bubble UI类别已删#2439并入轻飘物v9, 枚举槽保留; GPU物理由
        // type2统一参数驱动, #2475起轻飘物变体质量=面板uTypeMass[2])
        if (ti >= 17) continue;
        if (em.windFactorOverride >= 0) { overrideWind[ti] = em.windFactorOverride; hasWindOverride[ti] = true; }
        if (em.massOverride > -999.0f)  { overrideMass[ti] = em.massOverride;       hasMassOverride[ti] = true; }
    }
    for (int i = 0; i < (int)ParticleType::Count; i++) {
        {
            TypeParams tp = getDefaultParams((ParticleType)i);
            // #2434: uTypePhysics GPU布局仅17槽(+128起), i=17写入会踩uTypeMass[0]
            // (落叶质量被泡泡gravity踩成980) — physics表写入封顶i<17
            if (i < 17) {
            envU.uTypePhysics[i].x = tp.gravity * 100.0f * worldK; // 9.8m/s²×k(图片渲染高/1000→渲染高=100m)
            envU.uTypePhysics[i].y = tp.bounceFactor;       // 地面/碰撞反弹 (冰雹等)
            envU.uTypePhysics[i].z = hasWindOverride[i] ? overrideWind[i] : tp.windFactor;
            envU.uTypePhysics[i].w = tp.turbulenceFactor;
            // 鱼: bounce槽位空闲 → 复用透传per-type vfxC(见GL版注释)
            if (i == (int)ParticleType::Fish && typeVfx_[i][3] >= 0.5f)
                envU.uTypePhysics[i].y = typeVfx_[i][2];
            // 烟花: bounce→曳尾密度, turb→爆星寿命系数(UI「大小」0~3)
            if (i == (int)ParticleType::Firework && typeVfx_[i][3] >= 0.5f) {
                envU.uTypePhysics[i].y = typeVfx_[i][1];
                float lifeScale = getDefaultParams(ParticleType::Firework).sizeBase;
                for (auto& em : emitters_) {
                    if ((int)em.type != i) continue;
                    if (em.sizeOverride >= 0.0f) lifeScale = em.sizeOverride;
                }
                envU.uTypePhysics[i].w = std::clamp(lifeScale, 0.0f, 3.0f);
            }
            // 冰雹/雪 turb槽位 → 下落速度(px/s) (速度滑条真正生效)
            if ((i == (int)ParticleType::SnowHail || i == (int)ParticleType::Rain)) {
                float fallSpd = tp.speedBase;
                for (auto& em : emitters_) {
                    if ((int)em.type != i) continue;
                    if (em.speedOverride >= 0.0f) fallSpd = em.speedOverride;
                }
                envU.uTypePhysics[i].w = fallSpd;
            }
            envU.uTypeMass[i] =
                hasMassOverride[i] ? overrideMass[i] : getDefaultMass((ParticleType)i);
            } else {
            // type17(Bubble): physics走GPU b2硬编码; mass表扁平[20]槽17合法直写
            envU.uTypeMass[i] = getDefaultMass((ParticleType)i);
            }
        }
        envU.uTypeBuoyancy[i] = 0.0f;
        // 昆虫(16): 复用废弃的 buoyancy 槽位传递 vfxA (翅膀频率) 到 CS 物理
        if (i == (int)ParticleType::Insect) {
            envU.uTypeBuoyancy[i] = typeVfx_[i][0];
            // 星尘开关: 存入 uTypeBuoyancy[17] (=GL vec4[4].y, 仅昆虫用)
            envU.uTypeBuoyancy[17] = typeStardust_[16];
            // 飞行速度倍率 vfxF → uTypeBuoyancy[18] (=GL vec4[4].z; per-type
            // 回退: 第一个昆虫emitter的vfxF)
            {
                float f19 = 1.0f;
                for (auto& em : emitters_) {
                    if ((int)em.type != i) continue;
                    f19 = std::clamp(em.vfxF, 0.0f, 3.0f);
                    break;
                }
                envU.uTypeBuoyancy[18] = f19;
            }
        }
        // 飞鸟(5): vfxA(扇翅频率Hz) → typeBuoyancy[5] (CS物理回退槽;
        // per-emitter vfxA 由 emitters[].velParams.w 直读)
        if (i == (int)ParticleType::Bird) {
            envU.uTypeBuoyancy[i] =
                std::clamp(typeVfx_[i][0], 0.0f, 30.0f);
            // 飞行速度倍率 vfxF → uTypeBuoyancy[19] (=GL vec4[4].w; 鸟群共享
            // 回退: 第一个鸟emitter的vfxF — CS锚点速度随面板滑条缩放#10931v8,
            // 共享值保证多鸟全群同相位不漂移)
            {
                float f19b = 1.0f;
                for (auto& em : emitters_) {
                    if ((int)em.type != i) continue;
                    f19b = std::clamp(em.vfxF, 0.0f, 3.0f);
                    break;
                }
                envU.uTypeBuoyancy[19] = f19b;
            }
        }
    }
    // (#12902②)烟雾vfxC/vfxB→buoyancy传递已删: 扩散速度/升腾速度参数废除,
    // 统一密度/覆盖率/变化速度(物理端fire_smoke_cloud升腾/生长固定档;
    // 场平流升腾=render端kRiseK per-variant固定表)
    // 火焰: 「火焰强度」vfxA(0~1.5) → typeBuoyancy[10]
    envU.uTypeBuoyancy[10] =
        std::clamp(typeVfx_[10][0], 0.0f, 1.5f);

    // 微风风力: 仅breeze力, CS端按uTypeWindScale[type].breezeScale放大
    // 3D水平风(#11549): (X=右, 0, Z=画面深处), Y槽恒0=无垂直风
    envU.uBreezeWind = {env_.breezeWindX, 0.0f, env_.breezeWindZ, 0};
    // 声浪风力: directWind + clothWind (同上3D语义, Z=深处)
    envU.uAirwaveWind = {env_.airwaveWindX, 0.0f, env_.airwaveWindZ, 0};
    // 声浪事件驱动(节律/大音量重低音): 事件脉冲 + 事件序号 + 群飞偏航 + 力度方向
    envU.uSoundEvents = {env_.soundRhythmPulse, env_.soundDispersePulse,
                         env_.soundRhythmIdx, env_.soundDisperseIdx};
    envU.uSoundEvents2 = {env_.soundTurnX, env_.soundTurnZ, env_.soundTurnY, env_.soundTurnHold};
    envU.uSoundDir = {env_.soundDirX, 0.0f, env_.soundDirZ, env_.soundRhythmLive};
    // per-type 风力系数: [type*2]=breeze, [type*2+1]=airwave (GL 2types/vec4同字节)
    for (int i = 0; i < 17; i++) {
        envU.uTypeWindScale[i * 2]     = typeNormalWind_[i][2]; // breezeScale
        envU.uTypeWindScale[i * 2 + 1] = typeNormalWind_[i][3]; // airwaveScale
    }
    // (#12902七⑥风主令)烟雾不受间歇风: breeze通道=间歇阵风sine包络+恒定风
    // 并入(softbody L1177), 粒子物理侧per-type归零(间歇脉动=烟体拉扯漂移;
    // 恒定风效果由场平流uEvolve专供, 涟漪#2518R3同语义); 声浪同豁免
    envU.uTypeWindScale[(int)ParticleType::Smoke * 2] = 0.0f;
    envU.uTypeWindScale[(int)ParticleType::Smoke * 2 + 1] = 0.0f;

    // 昆虫鼠标交互(uMouse语义见GL版注释)
    envU.uMouse = {env_.mouseWorldX, env_.mouseWorldY, 0.0f, env_.scatterImpulse};
    float mouseAttractNorm = env_.attractStrength;
    {
        // 除数=面板当前slot的|vfxC|(mouseAttractBase) — 单发射器时激活度≈原语义
        float vfxCMag = fabsf(env_.mouseAttractBase);
        if (vfxCMag > 0.001f && fabsf(env_.attractStrength) > 0.001f)
            mouseAttractNorm = copysignf(fminf(fabsf(env_.attractStrength) / vfxCMag, 1.0f), env_.attractStrength);
    }
    envU.uMouse.z = env_.mouseInside ? mouseAttractNorm : 0.0f;
    envU.uMouse.w = env_.scatterImpulse;
    // 鼠标吸引/驱离影响半径倍率 (主系统1.0; FS全屏2.0)
    // .y=鼠标在域标志(旧#2483破裂命中门控; #2503重写后b2b_pop只消费
    // 轨迹环, 本分量已无消费方 — 保留上传兼容)
    // uMouse调试覆盖(#1964)消费 — 提前于轨迹环: E2E注入点须同帧进环
    // (顺序颠倒会在mouseInside=false时被清零路径冲掉注入轨迹)
    MouseDebugOverride md;
    bool mdActive = particleConsumeMouseDebug(md);
    if (mdActive && env_.mouseFlipH)
        md.x = 2.0f * env_.mouseFlipAxisWorldX - md.x;   // 翻转显示同轴镜像
    // #2669 烟雾3D体积云交互鼠标快照(md优先=E2E测试通道; render端CB消费)
    smokeMouseX_ = mdActive ? md.x : env_.mouseWorldX;
    smokeMouseY_ = mdActive ? md.y : env_.mouseWorldY;
    smokeMouseOn_ = env_.mouseInside || mdActive;
    envU.uMouseRadiusScale = {env_.mouseRadiusScale,
                              (env_.mouseInside || mdActive) ? 1.0f : 0.0f, 0, 0};
    // #2503 鼠标扫掠轨迹环 (泡泡/气球b2b_pop破裂判定, #2483/#2491旧环彻底重写) —
    // 采样=raw光标(env_.cursorRawX/Y, 物理路径1:1, 无平滑滞后); 记录域=粒子
    // 物理边界矩形(±pad) — 边界外飘浮粒子(海洋/±15%margin)同样可命中; 跳变/
    // 中断 → 链头标记(GPU不跨链连线); 老化=绝对墙钟(早退帧不脏数据)。
    // md(E2E调试注入)优先: 每帧一点照常进环(真实环共存, 注入期间md点即
    // 本帧采样 — 注入序列相邻帧连续, GPU正常连线)。
    {
        auto nowS = []() {
            return std::chrono::duration<double>(
                       std::chrono::steady_clock::now().time_since_epoch())
                .count();
        };
        double nowT = nowS();
        bool recorded = false;
        float recX = 0.0f, recY = 0.0f;
        bool recChain = true;
        if (mdActive) {
            // E2E注入点=本帧采样(翻转镜像已在上方完成); md激活首点与
            // 真实光标链断开(位置无连续性, 连线=幻影扫段), md序列内部连续
            recX = md.x;
            recY = md.y;
            recorded = true;
            recChain = !sweepHadPrev_ || !sweepLastMd_;
        } else {
            // raw光标落在本系统粒子物理边界内(±32px pad)即记录 —
            // 不再用scope严格门控(旧版图缘/边界margin粒子漏判根因)
            const float padPx = 32.0f;
            float rx = env_.cursorRawX, ry = env_.cursorRawY;
            bool inBounds = rx >= env_.boundMinX - padPx &&
                            rx <= env_.boundMaxX + padPx &&
                            ry >= env_.boundMinY - padPx &&
                            ry <= env_.boundMaxY + padPx;
            if (inBounds) {
                // 帧内去重(同一帧多次update不重复记点)。
                // 链断条件(#2503真鼠标快扫漏判根因修复): 旧版跳变>220px/帧
                // 即断链 — 硬甩光标15000px/s@60fps=250px/帧, 每帧断链→扫掠
                // 段全灭只剩孤立点=快扫漏判严重。真实连续位移(任意速度)属于
                // 合法扫掠, 不得断链; 仅两种情况断:
                //   ① 时间间隙>0.25s(掉帧/出界停留/瞬移后归来 — 位置无连续性)
                //   ② 跳变>2500px(绝对瞬移安全帽: 多屏切换/坐标钳跳变)
                bool fresh = (nowT - sweepLastRecT_) > 0.002;
                bool gap = sweepHadPrev_ && (nowT - sweepLastRecT_) > 0.25;
                bool jump = sweepHadPrev_ &&
                            std::hypot((double)(rx - sweepLastX_),
                                       (double)(ry - sweepLastY_)) > 2500.0;
                if (fresh) {
                    recX = rx;
                    recY = ry;
                    recorded = true;
                    recChain = !sweepHadPrev_ || sweepLastMd_ || gap || jump;
                }
            }
        }
        if (recorded) {
            int wslot = sweepHead_;
            sweepRing_[wslot].x = recX;
            sweepRing_[wslot].y = recY;
            sweepRing_[wslot].chainHead = recChain;
            sweepRing_[wslot].t = nowT;
            sweepHead_ = (sweepHead_ + 1) & 7;
            sweepLastRecT_ = nowT;
            sweepLastX_ = recX;
            sweepLastY_ = recY;
            sweepHadPrev_ = true;
            sweepLastMd_ = mdActive;
        }
        // 时间序上传: [0]=最老 … [7]=最新 — z=1有效/2链头, w=age秒
        // (绝对墙钟差, update早退帧不推进也不脏; GPU新鲜期0.35s)
        for (int i = 0; i < 8; i++) {
            int slot = (sweepHead_ + i) & 7;   // head=最新写入的下一槽
            const SweepSample& s = sweepRing_[slot];
            double age = (s.t > 0.0) ? (nowT - s.t) : 1e9;
            float valid = (s.t > 0.0) ? 1.0f : 0.0f;
            envU.uMouseTrail[i] = {s.x, s.y,
                                  s.chainHead ? 2.0f : valid,
                                  (float)age};
        }
    }
    if (mdActive) {
        // 调试覆盖四分量(z绕过mouseInside门控, w与真实散开冲量取大)
        envU.uMouse = {md.x, md.y, md.attract,
                       std::max(envU.uMouse.w, md.scatter)};
    }
    // 散开冲量衰减 (CPU端每帧×0.92 — GL注释写0.85, 实码0.92, 以实码为准)
    env_.scatterImpulse *= 0.92f;
    if (env_.scatterImpulse < 0.01f) env_.scatterImpulse = 0.0f;
    return envU;
}


// cbPhysics(b1)填充: kill队列消费/Lua标签脉冲/生物鸟格/水面mask/海洋对齐
// (出参wmActivePhy在flushMaskTextures()后赋值 — 与原update内时序严格一致)
dxb::PhysicsParams ParticleSystem::physParamsFill(const TypeTables& tt, bool& wmActivePhy,
                                                  bool anyFishBio) {
    dxb::PhysicsParams pp = {};
    // #2412 3D物体浮力: per-type水中密度上传(原始类型id寻址, 0=禁用)
    memcpy(pp.uTypeDensity, tt.density, sizeof(pp.uTypeDensity));
    // #12296 per-type渲染尺寸缩放上传(动态mesh域出生/摆放pin乘数)
    memcpy(pp.uTypeSizeScale, tt.sizeScale, sizeof(pp.uTypeSizeScale));
    pp.uMaxParticlesPhys = maxParticles_;   // fwAllocChild边界
    pp.uOceanHorizon = oceanHorizon_;       // #10287 浮叶贴面锚(-1=回退B.x)
    pp.uHumidity = computeAirHumidity();    // (#2919)电场电离: 天气合成空气湿度
    pp.uEmitterWindCount = emitterWindCount_;
    pp.uKillFire = pendingKillFire_ ? 1 : 0;
    // 清除指定类型粒子 (队列: 当前槽空闲时出队一个type — 语义见GL版注释)
    if (pendingKillType_ < 0) {
        std::lock_guard<std::mutex> lk(killTypeMtx_);
        if (!pendingKillQueue_.empty()) {
            pendingKillType_ = pendingKillQueue_.front().first;
            pendingKillRepeat_ = pendingKillQueue_.front().second;
            pendingKillQueue_.erase(pendingKillQueue_.begin());
        }
    }
    pp.uKillType = pendingKillType_;
    // killType(烟花)参数变更即时重发 — 残留fwSfx事件在dispatch前清零丢弃
    // (命令序: 清零→physics杀粒子, 无合法事件丢失; 详见GL版注释)
    // 真GPU铁律: partial box写静默丢弃 → GPU侧range ClearUAV(命令流内同序)
    if (pendingKillType_ == (int)ParticleType::Firework && gpu_->counters.buf)
        clearUavRangeDX(gpu_->counters.buf, 4, 66, 4);
    // 仅在phys dispatch实际执行时消费(physDeferred帧保留到实际dispatch消费)
    if (!physDeferred_) {
        if (pendingKillRepeat_ > 1) {
            pendingKillRepeat_--;     // 重发帧: 窗口扩展后兜杀高位槽
        } else {
            pendingKillType_ = -1;    // 本帧已消费(或重发次数用尽)
        }
    }
    pendingKillFire_ = false;   // 本帧已消费
    // 清除指定发射器存量粒子 (uKillEmitters[64]; 消费语义见GL版注释)
    {
        bool kePending = false;
        for (int i = 0; i < kMaxKillEmitters; i++) {
            pp.uKillEmitters4[i] = pendingKillEmitters_[i];
            if (pp.uKillEmitters4[i] >= 0) kePending = true;
        }
        if (!physDeferred_ && kePending) {
            for (int &k : pendingKillEmitters_)
                k = -1;
        }
    }
    // Lua标签击杀脉冲批量(每帧最多kLuaKillBatch=8条; 消费语义见GL版注释)
    {
        float killTag[8][4] = {};
        int nKill = 0;
        {
            std::lock_guard<std::mutex> lk(luaKillMtx_);
            std::vector<LuaKillTag> repush;   // 帧后回队=跨帧重发
            while (nKill < kLuaKillBatch && !luaKillPending_.empty()) {
                const LuaKillTag k = luaKillPending_.front();
                // 水位门栏: 队头spawnSeq>已消费出生批数→保留到下帧
                if (physDeferred_
                    || k.spawnSeq > (float)luaSpawnConsumed_ + 0.5f)
                    break;
                luaKillPending_.erase(luaKillPending_.begin());
                // 重发仅在队列空闲时(机会主义)+跨帧(详见GL版注释)
                if (k.repeat > 1 && luaKillPending_.empty())
                    repush.push_back(
                        {(float)k.type, (float)k.tag, (float)k.mask,
                         1.0f, k.repeat - 1, k.exGen, k.spawnSeq});
                killTag[nKill][0] = k.type;
                killTag[nKill][1] = k.tag;
                killTag[nKill][2] = k.mask;
                // w=1+排除代/256: shader解析(floor((w-1)*256+0.5))
                killTag[nKill][3] = 1.0f + (float)(k.exGen & 0xFF) / 256.0f;
                nKill++;
            }
            for (const auto& rk : repush)
                luaKillPending_.push_back(rk);
        }
        memcpy(pp.uLuaKillTag, killTag, sizeof(killTag));
        // move_tagged脉冲批量(4槽×3vec4, 每帧drain 4条=240/s; 见GL版注释)
        {
            float moveTag[48] = {};
            int nMove = 0;
            {
                std::lock_guard<std::mutex> lk(luaMoveMtx_);
                while (nMove < 4 && !luaMovePending_.empty()) {
                    const LuaMoveTag& m = luaMovePending_.front();
                    if (physDeferred_
                        || m.spawnSeq > (float)luaSpawnConsumed_ + 0.5f)
                        break;
                    float* dst = moveTag + nMove * 12;
                    dst[0] = m.type;  dst[1] = m.tag;
                    dst[2] = m.mask;  dst[3] = m.enable;
                    dst[4] = m.dx;    dst[5] = m.dy;
                    dst[6] = m.scale; dst[7] = m.px;
                    dst[8] = m.py;    dst[9] = m.sizeScale;
                    luaMovePending_.erase(luaMovePending_.begin());
                    nMove++;
                }
            }
            memcpy(pp.uLuaMove, moveTag, sizeof(moveTag));
        }
    }
    // per-type 像素碰撞标志(64类型扁平, shader按[type/4][type%4]解包)
    for (int i = 0; i < kMaxParticleTypes; i++)
        pp.uTypePixelCollision[i] = typePixelCollision_[i];
    pp.uContactDynBase = TEX_DYN_BASE;
    pp.uPaperVariantCount = tt.variantCount[3];
    memcpy(pp.uTexBase4, tt.texBase, sizeof(pp.uTexBase4));
    memcpy(pp.uBehaviorAlias4, tt.behaviorAlias, sizeof(pp.uBehaviorAlias4));
    // 生物网格: 域=鱼域收紧值(#2073); 无鱼发射器时uBioGrid.x=0全路径旁路
    // (#3323)anyFishBio判定已提前到帧首(清零合并), 此处直接复用
    // z=悬殊体长倍率(2.0); w=eatScale捕食判定距离系数(0.35, 见GL版注释)
    pp.uBioGrid = {anyFishBio ? 1.0f : 0.0f, 1.0f, 2.0f, 0.35f};
    pp.uBioGridMin[0] = bioDomMin_[0]; pp.uBioGridMin[1] = bioDomMin_[1];
    pp.uBioGridMin[2] = bioDomMin_[2];
    pp.uBioGridMax[0] = bioDomMax_[0]; pp.uBioGridMax[1] = bioDomMax_[1];
    pp.uBioGridMax[2] = bioDomMax_[2];
    pp.uBioDim[0] = bioDim_[0]; pp.uBioDim[1] = bioDim_[1];
    pp.uBioDim[2] = bioDim_[2];
    // 鸟群住户网格(#2327 v11, 风主钦定照鱼群架构去哈希):
    // 域=图片内容域×z深度带, 格步24px, 每格4槽(容量=密度硬约束)+
    // 鸟owner表pool×2; dim等比钳总格≤262144。基址=鱼owner区尾
    // (2097152+池×8), float精确域2^24内(鸟owner尾≈13.6M@1M池)。
    {
        const float cellPx = 24.0f;
        // v17: 无图片内容域(FS第二系统从不收imgContentRect)→用env边界域回退,
        // 否则鸟格退化最小盒(域未铺满=全屏聚点根因); origin=世界盒下角
        const bool rectOK = imgContentRect_[2] > 1.0f && imgContentRect_[3] > 1.0f;
        float bsW = std::max(rectOK ? imgContentRect_[2]
                                    : (env_.boundMaxX - env_.boundMinX), 240.0f);
        float bsH = std::max(rectOK ? imgContentRect_[3]
                                    : (env_.boundMaxY - env_.boundMinY), 240.0f);
        float bsZ = std::max(env_.boundMaxZ - env_.boundMinZ, 240.0f);
        float nx = std::clamp(bsW / cellPx, 8.0f, 192.0f);
        float ny = std::clamp(bsH / cellPx, 8.0f, 120.0f);
        float nz = std::clamp(bsZ / cellPx, 6.0f, 64.0f);
        double total = (double)nx * (double)ny * (double)nz;
        float stepPx = cellPx;
        if (total > 262144.0) {
            // v17: 超预算时格步放大保覆盖(旧版缩dims=域覆盖缩水, 边缘脱网)
            stepPx = (float)(cellPx * std::pow(total / 262144.0, 1.0f / 3.0f));
            nx = bsW / stepPx; ny = bsH / stepPx; nz = bsZ / stepPx;
        }
        pp.uBirdGridA = {nx, ny, nz, stepPx};
        pp.uBirdGridB = {rectOK ? imgContentRect_[0] : env_.boundMinX,
                         rectOK ? imgContentRect_[1] : env_.boundMinY,
                         std::min(env_.boundMinZ, -120.0f),
                         (float)((size_t)262144 * 8 + (size_t)maxParticles_ * 8)};
    }
    // 海洋3D对齐(#9888/#9964) + 视角全局回退
    pp.uOceanAlignA = {oceanAlignA_[0], oceanAlignA_[1], oceanAlignA_[2], oceanAlignA_[3]};
    pp.uOceanAlignB = {oceanAlignB_[0], oceanAlignB_[1], oceanAlignB_[2], oceanAlignB_[3]};
    pp.uOceanAlignC = {oceanAlignC_[0], oceanAlignC_[1], oceanAlignC_[2], oceanAlignC_[3]};
    pp.uOceanAlignD = {oceanAlignD_[0], oceanAlignD_[1], oceanAlignD_[2], oceanAlignD_[3]};
    pp.uViewAngle = viewAngle_;
    // 场景背景(雨配套水花暗部检测): 仅真实上传的场景图启用 — DX域
    // collisionTexture_桥接SRV由E挂gpu_->extCollisionSrv
    pp.uHasSceneBg = (collisionTexture_ && hasSceneBg_) ? 1.0f : 0.0f;
    // 水面线框mask字段(bindWaterMaskUniforms等价) + 波高场开关
    flushMaskTextures();
    wmActivePhy = waterMaskActive_ && waterMaskTex_ != 0 && waterMaskRes_ >= 8;
    {
        float rcx = 0, rcy = 0, rhw = 0, rhh = 0;
        computeFishMaskRect(rcx, rcy, rhw, rhh);
        int mw = (worldW_ > 0 && worldH_ > 0) ? worldW_ : screenW_;
        int mh = (worldW_ > 0 && worldH_ > 0) ? worldH_ : screenH_;
        pp.uWaterMaskActive = wmActivePhy ? 1.0f : 0.0f;
        pp.uWaterMaskUvLocal = maskUvLocal_ ? 1 : 0;
        pp.uWaterMaskScreen[0] = (float)mw;
        pp.uWaterMaskScreen[1] = (float)mh;
        pp.uWaterMaskCenter[0] = waterMaskCenterX_;
        pp.uWaterMaskCenter[1] = waterMaskCenterY_;
        pp.uWaterMaskDisp[0] = waterMaskDispW_;
        pp.uWaterMaskDisp[1] = waterMaskDispH_;
        pp.uWaterMaskCosSin[0] = waterMaskCosR_;
        pp.uWaterMaskCosSin[1] = waterMaskSinR_;
        pp.uFishMaskRect = {rcx, rcy, rhw, rhh};
        // 水波透视T: 权威生产链见GL版注释; rAct门控(水波未激活→0)
        const bool rActPhy = rippleSimReady_ && queryRippleActive();
        pp.uFishPerspT = rActPhy ? ripplePersp_ : 0.0f;
        pp.uFishPerspSpan[0] = waterSpanTop_;
        pp.uFishPerspSpan[1] = waterSpanBot_;
        pp.uWorldScreen[0] = (float)(worldW_ > 0 ? worldW_ : screenW_);
        pp.uWorldScreen[1] = (float)(worldH_ > 0 ? worldH_ : screenH_);
        pp.uWaterFieldInfo[0] =
            (float)((wmActivePhy && waterFieldHasWater_) ? waterMaskRes_ : 0);
        pp.uWaterFieldInfo[1] =
            (wmActivePhy && waterFieldHasWater_) ? 1.0f : 0.0f;
        // #9888 浮叶随波起伏采样波高场(uRippleHFPhy, t42) — DX域sim由E
        // 接管前恒关(uRippleHFOn=0+null SRV, GL无sim时同态)
        pp.uRippleHFOn = (rActPhy && gpu_->extRippleHfPhySrv) ? 1.0f : 0.0f;
    }
    return pp;
}




// (#2595拆分D4) 物理绑定+8单元dispatch(含电场索引表构建CS; JIT预算闸分帧)
void ParticleSystem::physDispatchPass(int csRange, bool wmActivePhy,
                                      const std::function<double()>& budgetLeft,
                                      const std::function<void(int)>& phMark,
                                      const std::function<void(const char*)>& tTag,
                                      const std::function<double()>& tMs) {
    auto* ctx = g_dx11.context;
    // emitters声明已迁t3(decl_core共用), t3←emitters.srv;
    // slotEpoch/varParams保持RW-u4/u5(活跃CAS点, 偏离①)
    bool fishOn = false, birdOn = false;   // 运行时dispatch判定(物种启停零permutation)
    csPhysSpeciesEnabled(fishOn, birdOn);
    ctx->CSSetConstantBuffers(0, 1, &gpu_->cbEnv);
    ctx->CSSetConstantBuffers(1, 1, &gpu_->cbPhysics);
    bindUav(dxb::kUPhyParticles, gpu_->particles.uav);
    bindUav(dxb::kUPhyFreeList, gpu_->freeList.uav);
    bindUav(dxb::kUPhyCounters, gpu_->counters.uav);
    bindUav(dxb::kUPhyPhysState, gpu_->physState.uav);
    bindUav(dxb::kUPhySlotEpochs, gpu_->slotEpochs.uav);
    bindUav(dxb::kUPhyVarParams, gpu_->varParams.uav);
    bindUav(dxb::kUPhyWaterEvents, gpu_->waterEvents.uav);
    bindUav(dxb::kUPhyBioGrid, gpu_->bioGrid.uav);
    { ID3D11ShaderResourceView* srvT3 = gpu_->emitters.srv;   // t3 ← emitters SRV
      ctx->CSSetShaderResources(dxb::kTEmitters, 1, &srvT3); }
    // 纹理SRV: t36碰撞(E桥接) / t39水mask / t41水点场 / t42波高(E)
    {
        ID3D11ShaderResourceView* srv36 =
            (collisionTexture_ && gpu_->extCollisionSrv) ? gpu_->extCollisionSrv
                                                         : nullptr;
        ctx->CSSetShaderResources(dxb::kTCollisionTex, 1, &srv36);
        ID3D11ShaderResourceView* srv39 = wmActivePhy ? gpu_->waterMaskSrv : nullptr;
        ctx->CSSetShaderResources(dxb::kTWaterMask, 1, &srv39);
        ID3D11ShaderResourceView* srv41 =
            (wmActivePhy && waterFieldHasWater_) ? gpu_->waterFieldSrv : nullptr;
        ctx->CSSetShaderResources(dxb::kTWaterField, 1, &srv41);
        ID3D11ShaderResourceView* srv42 = gpu_->extRippleHfPhySrv;
        ctx->CSSetShaderResources(dxb::kTRippleHFPhy, 1, &srv42);
        // #10284 波面信息图 (uOceanAlignD.w>0.5 门控采样; null=回退解析bob)
        ID3D11ShaderResourceView* srv40 = gpu_->extOceanSurfSrv;
        ctx->CSSetShaderResources(dxb::kTOceanSurf, 1, &srv40);
        // #2990 变体船体包围盒 (t23; 密度类型块体浮力按真实几何吃水/排水)
        ID3D11ShaderResourceView* srv23 = gpu_->hullParams.srv;
        ctx->CSSetShaderResources(dxb::kTHullParams, 1, &srv23);
        ID3D11ShaderResourceView* srv4 = gpu_->meshVerts.srv;
        ctx->CSSetShaderResources(dxb::kTMeshVerts, 1, &srv4);
        ID3D11ShaderResourceView* srv5 = gpu_->meshInfo.srv;
        ctx->CSSetShaderResources(dxb::kTMeshInfo, 1, &srv5);
        ID3D11ShaderResourceView* srv11 = gpu_->meshVarOff.srv;
        ctx->CSSetShaderResources(dxb::kTMeshVarOff, 1, &srv11);
    }
    phMark(3);   // #3119诊断: defrag+lua出生段
    // physDeferred(收尾job首帧先出窗口) — 跳过phys dispatch,
    // 常量/绑定照常(零成本); 仅启动收尾几秒内使用
    if (!physDeferred_) {
        tTag("pre-phys-dispatch");
        int numGroups = (csRange + 63) / 64;
        // (#3124诊断) FCC_PHYS_SKIP=<bitmask> 跳过对应物理单元dispatch(0..7位,
        // 255=全跳) — 决定性A/B: 全跳后phys段GPU ms是否归零, 判定成本是
        // dispatch执行还是段内固定开销(绑定/测量语义)。env未设置=零影响。
        static const int s_physSkip = [] {
            const char* e = getenv("FCC_PHYS_SKIP");
            return e ? std::max(atoi(e), 0) : 0;
        }();
        // (§4.2 dispatch序 pre→bird→fish→insect→mid→vol→fw→post;
        //  未激活/编译失败单元=跳过, alive协议§4.3.3保证语义不变)
        // (#2919)light单元随闪电类别删除; 电场模拟在post(species/field.hlsl)
        // (#3074) 预算闸: 首个新shader Dispatch JIT(可>200ms/条)后剩余单元
        // 跳到下帧 — 保持帧率, JIT分帧补齐(见 kDispatchBudgetMs 注释)
        bool jitSkippedPhys = false;
        // (#3298 refine3项15) 电场索引表构建: 物理8单元前独立dispatch, 临时占
        // u6/u7(waterEvents/bioGrid槽)+b2(容量CB), 计数ClearUAV重置; 消费SRV
        // t51/t52绑定供cs_phys_post(species/field.hlsl)扫描。
        if (gpu_->csFieldList && gpu_->fieldList.uav && gpu_->fieldListCount.uav) {
            const UINT zero1[1] = {0};
            ctx->ClearUnorderedAccessViewUint(gpu_->fieldListCount.uav, zero1);
            ID3D11UnorderedAccessView* u67[] = {gpu_->fieldListCount.uav, gpu_->fieldList.uav};
            ctx->CSSetUnorderedAccessViews(6, 2, u67, nullptr);
            ID3D11Buffer* cbFL = gpu_->cbFieldList;
            ctx->CSSetConstantBuffers(2, 1, &cbFL);
            ctx->CSSetShader(gpu_->csFieldList, nullptr, 0);
            ctx->Dispatch(numGroups, 1, 1);
            // 恢复u6/u7(waterEvents/bioGrid)供物理单元
            ID3D11UnorderedAccessView* u67r[] = {gpu_->waterEvents.uav, gpu_->bioGrid.uav};
            ctx->CSSetUnorderedAccessViews(6, 2, u67r, nullptr);
            // 消费方SRV(t51/t52)
            ctx->CSSetShaderResources(dxb::kTFieldList, 1, &gpu_->fieldList.srv);
            ctx->CSSetShaderResources(dxb::kTFieldCount, 1, &gpu_->fieldListCount.srv);
        }
        for (int u = 0; u < 8; u++) {
            if (!gpu_->csPhys[u] || !physUnitActive(u, fishOn, birdOn)) continue;
            if (s_physSkip & (1 << u)) continue;
            if (budgetLeft() <= 0.0) { jitSkippedPhys = true; break; }
            ctx->CSSetShader(gpu_->csPhys[u], nullptr, 0);
            ctx->Dispatch(numGroups, 1, 1);
        }
        if (jitSkippedPhys && env_.time - s_jitSkipLogT > 2.0) {
            s_jitSkipLogT = env_.time;
            LOGW("[particles] (#3074) 物理dispatch预算闸触发(JIT分帧): t=%.0fms\n",
                     tMs());
        }
        tTag("post-phys-dispatch");
    }
}

// ---- Pass 2: 粒子发射 ----
// 出生由GPU cs_emit单源(单源保证出生与水域判定同步)
// (#2597拆分§3.1) 7单元链; 单元缺失=本帧不发射(懒加载兜底持续重试)
void ParticleSystem::emitPass(int totalEmit, int csRange, bool anyFishBio, bool wmActivePhy,
                              const TypeTables& tt, uint32_t emitEmitterCount, uint32_t emitMaxP,
                              uint32_t emitAliveLimit, uint32_t emitTimeSeed, float emitElapsed,
                              const std::function<double()>& budgetLeft,
                              const std::function<double()>& tMs) {
    auto* ctx = g_dx11.context;
    const bool emitNewChain = emitUnitsAllReady(gpu_->csEmitUnit);
    if (totalEmit > 0 && emitNewChain) {
        dxb::EmitParams ep = {};
        ep.uEmitterCount = emitEmitterCount;
        ep.uMaxParticles = emitMaxP;
        ep.uAliveLimit = emitAliveLimit;
        ep.uTimeSeed = emitTimeSeed;
        ep.uElapsedTime = emitElapsed;
        ep.uWaterMaskActive = wmActivePhy ? 1.0f : 0.0f;
        ep.uWaterMaskUvLocal = maskUvLocal_ ? 1 : 0;
        ep.uPhysRange = csRange;
        ep.uDynTexBase = TEX_DYN_BASE;   // 动态域槽位起点(CPU单源)
        {   // #2336 图片内容域中心xy/半宽高zw(世界px, imgContentRect_单源) —
            // cs_emit飞鸟上半部出生 (物理域≫图片, 用它会出生在图顶上空)
            ep.uEmitImgBounds = {imgContentRect_[0] + imgContentRect_[2] * 0.5f,
                                 imgContentRect_[1] + imgContentRect_[3] * 0.5f,
                                 imgContentRect_[2] * 0.5f,
                                 imgContentRect_[3] * 0.5f};
        }
        // #2720 世界尺度镜像(cs_emit雪雹出生坠速×k; 与cs_physics envU.uWorldScale同源)
        {
            const float whE = (worldImgH_ > 1.0f ? worldImgH_
                              : (float)(worldH_ > 0 ? worldH_ : screenH_));
            ep.uWorldScaleE = {whE / 1000.0f, whE, 0.0f, 0.0f};
        }
        {
            int mw = (worldW_ > 0 && worldH_ > 0) ? worldW_ : screenW_;
            int mh = (worldH_ > 0 && worldH_ > 0) ? worldH_ : screenH_;
            ep.uWaterMaskScreen[0] = (float)mw;
            ep.uWaterMaskScreen[1] = (float)mh;
        }
        ep.uWaterMaskCosSin[0] = waterMaskCosR_;
        ep.uWaterMaskCosSin[1] = waterMaskSinR_;
        ep.uWaterMaskCenter[0] = waterMaskCenterX_;
        ep.uWaterMaskCenter[1] = waterMaskCenterY_;
        ep.uWaterMaskDisp[0] = waterMaskDispW_;
        ep.uWaterMaskDisp[1] = waterMaskDispH_;
        {
            float rcx = 0, rcy = 0, rhw = 0, rhh = 0;
            computeFishMaskRect(rcx, rcy, rhw, rhh);
            ep.uFishMaskRect = {rcx, rcy, rhw, rhh};
            // #2210 水流源头出生: 海洋模式+水流>0 时新鱼从mask矩形逆流向
            // 边中点进入(生态循环: 顺流出图销毁→源头补发)。源点=矩形中心
            // 沿逆流向到边×0.9内缩; 屏幕流向=世界(x,z)投影(x→屏x, z→屏y,
            // 鱼域y上, 与f1 flowPx3同源)。静水/非海洋/无mask传零(GPU按模0门控)。
            ep.uFlowSpawn = {0.0f, 0.0f, 0.0f, 0.0f};
            if (wmActivePhy && oceanAlignA_[0] > 0.5f) {
                const weather::Params& fwp = weather::params();
                if (fwp.flowSpeed > 0.001f) {
                    float fd = fwp.flowDir * 3.14159265f / 180.0f;
                    float fx = sinf(fd), fz = cosf(fd);
                    float fl = sqrtf(fx * fx + fz * fz);
                    if (fl > 1e-4f) {
                        float sx = fx / fl, sy = fz / fl;
                        float tX = (fabsf(sx) > 1e-4f) ? rhw / fabsf(sx) : 1e9f;
                        float tY = (fabsf(sy) > 1e-4f) ? rhh / fabsf(sy) : 1e9f;
                        float t = (std::min)(tX, tY) * 0.9f;
                        ep.uFlowSpawn = {rcx - sx * t, rcy - sy * t, sx, sy};
                    }
                }
            }
        }
        ep.uFishPerspSpan[0] = waterSpanTop_;
        ep.uFishPerspSpan[1] = waterSpanBot_;
        ep.uWaterFieldInfo[0] =
            (float)((wmActivePhy && waterFieldHasWater_) ? waterMaskRes_ : 0);
        ep.uWaterFieldInfo[1] =
            (wmActivePhy && waterFieldHasWater_) ? 1.0f : 0.0f;
        ep.uBioGrid = {anyFishBio ? 1.0f : 0.0f, 1.0f, 2.0f, 0.35f};
        ep.uBioGridMin[0] = bioDomMin_[0]; ep.uBioGridMin[1] = bioDomMin_[1];
        ep.uBioGridMin[2] = bioDomMin_[2];
        ep.uBioGridMax[0] = bioDomMax_[0]; ep.uBioGridMax[1] = bioDomMax_[1];
        ep.uBioGridMax[2] = bioDomMax_[2];
        ep.uBioDim[0] = bioDim_[0]; ep.uBioDim[1] = bioDim_[1];
        ep.uBioDim[2] = bioDim_[2];
        {   // #2327 v13 鸟格出生检查: dims/基址与physics uBirdGridA/B同源公式
            // (uBirdGridB.w基址=262144*8+池*8; 域=图片内容域×z深度带, 格24px;
            //  v17: 无rect→env回退+超预算格步放大 — 须与physics块严格同式)
            const float cellPxE = 24.0f;
            const bool rectOKE = imgContentRect_[2] > 1.0f && imgContentRect_[3] > 1.0f;
            float bsWe = std::max(rectOKE ? imgContentRect_[2]
                                          : (env_.boundMaxX - env_.boundMinX), 240.0f);
            float bsHe = std::max(rectOKE ? imgContentRect_[3]
                                          : (env_.boundMaxY - env_.boundMinY), 240.0f);
            float bsZe = std::max(env_.boundMaxZ - env_.boundMinZ, 240.0f);
            float nxe = std::clamp(bsWe / cellPxE, 8.0f, 192.0f);
            float nye = std::clamp(bsHe / cellPxE, 8.0f, 120.0f);
            float nze = std::clamp(bsZe / cellPxE, 6.0f, 64.0f);
            double totale = (double)nxe * (double)nye * (double)nze;
            float stepPxE = cellPxE;
            if (totale > 262144.0) {
                stepPxE = (float)(cellPxE * std::pow(totale / 262144.0, 1.0f / 3.0f));
                nxe = bsWe / stepPxE; nye = bsHe / stepPxE; nze = bsZe / stepPxE;
            }
            ep.uBirdGridEm = {nxe, nye, nze,
                              (float)((size_t)262144 * 8 + (size_t)maxParticles_ * 8)};
            ep.uBirdGridEmOrg = {rectOKE ? imgContentRect_[0] + imgContentRect_[2] * 0.5f - bsWe * 0.5f
                                        : env_.boundMinX,
                                 rectOKE ? imgContentRect_[1] + imgContentRect_[3] * 0.5f - bsHe * 0.5f
                                        : env_.boundMinY,
                                 std::min(env_.boundMinZ, -120.0f),
                                 stepPxE};
        }
        ep.uOceanAlignA = {oceanAlignA_[0], oceanAlignA_[1], oceanAlignA_[2], oceanAlignA_[3]};
        ep.uOceanAlignB = {oceanAlignB_[0], oceanAlignB_[1], oceanAlignB_[2], oceanAlignB_[3]};
        // 全局风(叶族出生漂移/逆风侧图外出生方向源; 粒子面板风已废除)
        ep.uGlobalWind = {env_.globalWindX, env_.globalWindY, env_.globalTurb, 0};
        memcpy(ep.uTexBase, tt.texBase, sizeof(ep.uTexBase));
        memcpy(ep.uBehaviorAlias, tt.behaviorAlias, sizeof(ep.uBehaviorAlias));
        memcpy(ep.uTypeVariantCount, tt.variantCount, sizeof(ep.uTypeVariantCount));
        // #12296 per-type渲染尺寸缩放(动态mesh域出生psize乘数)
        memcpy(ep.uTypeSizeScale, tt.sizeScale, sizeof(ep.uTypeSizeScale));
        // #3483 3D物体浮力密度表镜像(器物出生落点反推门控, 同cs_physics单源)
        memcpy(ep.uTypeDensity, tt.density, sizeof(ep.uTypeDensity));
        uploadCb(gpu_->cbEmit, &ep, sizeof(ep));

        ctx->CSSetConstantBuffers(1, 1, &gpu_->cbEmit);
        bindUav(dxb::kUEmitParticles, gpu_->particles.uav);
        bindUav(dxb::kUEmitFreeList, gpu_->freeList.uav);
        bindUav(dxb::kUEmitCounters, gpu_->counters.uav);
        bindUav(dxb::kUEmitEmitters, gpu_->emitters.uav);
        bindUav(dxb::kUEmitSlotEpochs, gpu_->slotEpochs.uav);
        bindUav(dxb::kUEmitVarParams, gpu_->varParams.uav);
        bindUav(dxb::kUEmitBioGrid, gpu_->bioGrid.uav);
        ID3D11ShaderResourceView* srv39 = wmActivePhy ? gpu_->waterMaskSrv : nullptr;
        ctx->CSSetShaderResources(dxb::kTWaterMask, 1, &srv39);
        ID3D11ShaderResourceView* srv41 =
            (wmActivePhy && waterFieldHasWater_) ? gpu_->waterFieldSrv : nullptr;
        ctx->CSSetShaderResources(dxb::kTWaterField, 1, &srv41);
        int emitGroups = (totalEmit + 63) / 64;
        // (#2597拆分§3.1) 分组dispatch: 每单元按**全局总组数**发射 — ei=全局
        // 发射序号(rngState种子公式消费), 与旧单体bit级一致; 非本类型线程在
        // 宿主门(gate bhG判定)让出, 冗余线程数≤7×totalEmit可忽略。GPU队列内
        // dispatch顺序执行, emitterAlive/freeList/freeCursor/maxLiveSlot全原子
        // — 多次dispatch与单dispatch多线程竞争语义完全一致(方案§3.1交互面
        // 核查)。本帧零配额单元跳过(按激活类型子集, 典型1~3次dispatch)。
        if (emitNewChain) {
            // (#3074) 预算闸同物理链: emit CS 首次 Dispatch 的驱动 JIT 分帧
            // (超预算跳过本帧剩余发射单元, "单元缺失=本帧不发射"既有安全语义)
            bool jitSkippedEmit = false;
            for (int u = 0; u < 7; u++) {
                if (emitQuotaByUnit_[u] <= 0) continue;
                if (budgetLeft() <= 0.0) { jitSkippedEmit = true; break; }
                ctx->CSSetShader(gpu_->csEmitUnit[u], nullptr, 0);
                ctx->Dispatch(emitGroups, 1, 1);
            }
            // #3082: burst pending 扣减=发射链完整执行后(发了才扣)。emitNewChain
            // =false(单元未就绪)整帧配额跳过 / jitSkippedEmit=预算跳时本帧burst
            // 未被GPU消费 → 不扣pending, 下帧重新请求出生重试(burst语义幂等,
            // 重复候选受 emitter max/水域rejection 约束无害)。此前在
            // uploadEmitterData 循环尾无条件扣减=发了0扣了8, 开图期数帧内
            // pending 归零鱼群出生配额空转全丢(#15650 小鱼群不显示根因)。
            if (!jitSkippedEmit && burstPendingDefer_ > 0)
                gpuBurstPending_ = gpuBurstPending_ > burstPendingDefer_
                                       ? gpuBurstPending_ - burstPendingDefer_ : 0;
            burstPendingDefer_ = 0;
            if (jitSkippedEmit && env_.time - s_jitSkipLogT > 2.0) {
                s_jitSkipLogT = env_.time;
                LOGW("[particles] (#3074) 发射dispatch预算闸触发(JIT分帧): t=%.0fms\n",
                         tMs());
            }
        }
        clearCsUavs(0, 8);
        clearCsSrvs(dxb::kTAtlas, 16);
        // (#2540诊断) emit dispatch后GPU侧状态每2s一采样 + counters核心字段
        // (csRangeFloor/maxP/liveCount核对 — 弱GPU驱动ClearUAV不落地会致计数虚高)
        {
            static double s_emitDiagT = -10.0;
            if (env_.time - s_emitDiagT >= 2.0) {
                s_emitDiagT = env_.time;
                LOGD("[emitDiag] totalEmit=%d groups=%d chain=%s quota[gen=%d spk=%d bird=%d fish=%d snow=%d fire=%d fw=%d] gpuFree=%d gpuAlive=%d gpuEmAlive0=%d csRange=%d statsAlive=%d rangeFloor=%d maxP=%d\n",
                         totalEmit, emitGroups, emitNewChain ? "7u" : "none",
                         emitQuotaByUnit_[0], emitQuotaByUnit_[1], emitQuotaByUnit_[2],
                         emitQuotaByUnit_[3], emitQuotaByUnit_[4], emitQuotaByUnit_[5],
                         emitQuotaByUnit_[6],
                         lastGpuFreeCount_, lastGpuAliveCount_, lastGpuEmAlive0_,
                         csRange, stats_.activeParticles, csRangeFloor_, maxParticles_);
            }
        }
    }
}


// ========================================================================
// GPU-driven compact + 排序 (GL render()头部块的DX移植 — draw走E)
// 渲染实例数=上一帧分类活数, draw 走普通 instanced; GPU 负载与 indirect
// 完全相同: 实例数=活粒子数零死槽, 死粒子由 VS life<=0 cull;
// 爆发帧 1 帧滞后(下帧补上)。
// ========================================================================
void ParticleSystem::compactSortPass(const TypeTables& tt,
                                     const std::function<void(int)>& phMark,
                                     const std::function<void(const char*)>& tTag) {
    auto* ctx = g_dx11.context;
    // === 本帧compact后回读本帧真实分类活数 ===
    // draw实例数/排序范围基址/compact计数/有效条目必须同帧一致
    // (语义见GL版注释: 沿用上一帧值会读到stale→"消失又闪现")。
    // A) CPU清零计数(compact atomicAdd从0起累加本帧计数)
    uint32_t zeros16[16] = {};   // ≥shader块64B
    updSub(gpu_->aliveCounter.buf, 0, zeros16, sizeof(zeros16));

    // B) compact: 窗口扫描→分类压缩索引+计数(写入aliveCounter供本帧回读)
    if (gpu_->csCompact) {
        dxb::CompactParams cp = {};
        cp.uScanRange = renderInstanceCount_;
        cp.uTypeDomStride = maxParticles_;   // #2597 B1: typeIdx四域并置域宽
        // #2527: t8变体拆分参数(与VS flakeBB同式; CPU单源)
        cp.uFlakeTexBase = TEX_SNOWHAIL_BASE;   // 82
        cp.uFlakeVarMax = 3;                    // hv0-3=flake
        // #2527: t8视域剔除 — 粒子RT=图片AABB, 发射带随风外扩(driftW)
        // 的带外粒子恒不可见; 边距128px平滑回流(compact每帧重建,
        // 回流1帧内重现, 降水瞬态粒子无感)
        {
            const float* icr = imgContentRect();
            if (icr[2] > 1.0f && icr[3] > 1.0f) {
                const float cm = 128.0f;
                cp.uCullRect[0] = icr[0] - cm;
                cp.uCullRect[1] = icr[1] - cm;
                cp.uCullRect[2] = icr[0] + icr[2] + cm;
                cp.uCullRect[3] = icr[1] + icr[3] + cm;
                cp.uCullOn = 1;
            }
        }
        memcpy(cp.uBehaviorAlias, tt.behaviorAlias, sizeof(cp.uBehaviorAlias));
        uploadCb(gpu_->cbCompact, &cp, sizeof(cp));
        ctx->CSSetShader(gpu_->csCompact, nullptr, 0);
        ctx->CSSetConstantBuffers(1, 1, &gpu_->cbCompact);
        bindUav(dxb::kUCmpParticles, gpu_->particles.uav);
        bindUav(dxb::kUCmpMeshIdx, gpu_->meshIdx.uav);
        bindUav(dxb::kUCmpAliveCounter, gpu_->aliveCounter.uav);
        bindUav(dxb::kUCmpBbIdx, gpu_->bbIdx.uav);
        bindUav(dxb::kUCmpHailIdx, gpu_->hailIdx.uav);
        bindUav(dxb::kUCmpFishIdx, gpu_->fishIdx.uav);
        bindUav(dxb::kUCmpFlakeIdx, gpu_->flakeIdx.uav);
        bindUav(dxb::kUCmpTypeIdx, gpu_->typeIdx.uav);   // #2597 B1 四域并置
        int compactGroups = (renderInstanceCount_ + 63) / 64;
        ctx->Dispatch(compactGroups, 1, 1);
        clearCsUavs(0, 8);   // u0..u7 (#2597 B1: typeIdx合并后仍8槽)
    }

    // C) #2328 compact计数回读已异步化 — 原Copy+Map每帧CPU↔GPU同步点
    // 删除(M档实测同步等待≈50ms/帧)。last*Alive_由帧首pollAsyncReadbacks
    // 从快照刷新(滞后1~2帧): draw实例数/排序padded/compact窗口消费同一
    // 快照成员=天然同帧一致; 爆发帧实例数滞后1~2帧渐进显现(与原
    // "渲染实例数=上一帧分类活数, 爆发帧1帧滞后"既有语义同向)。
    // 水面事件(#9888)同点并入快照包(延迟1~2帧, 涟漪视觉无感, 事件
    // 计数累积零丢失)。
    // 每60帧打印活数趋势 (env FCC_PARTDBG=1启用)
    static int s_partDbgAge = 0;
    static bool s_partDbgInit = false;
    static bool s_partDbgOn = false;
    if (!s_partDbgInit) { s_partDbgInit = true; const char* e = fcc::envGet("FCC_PARTDBG"); s_partDbgOn = (e && e[0] == '1'); }
    if (s_partDbgOn && ++s_partDbgAge >= 60) {
        s_partDbgAge = 0;
        printf("[partCountDiag] statsActive=%d meshAlive=%d bbAlive=%d hailAlive=%d flakeAlive=%d fishAlive=%d birdAlive=%d insectAlive=%d paperAlive=%d smokeAlive=%d inst=%d csRangeFloor=%d emit=%d\n",
               (int)stats_.activeParticles, lastMeshAlive_, lastBbAlive_, lastHailAlive_,
               lastFlakeAlive_, lastFishAlive_,
               lastBirdAlive_, lastInsectAlive_, lastPaperAlive_, lastSmokeAlive_,
               renderInstanceCount_, csRangeFloor_, stats_.emitAccumulator);
        fflush(stdout);
    }

    // 3a2) #2485 哨兵填充无条件化×四列表 — draw实例数=padded(与哨兵/
    //   排序范围同值同帧), 索引列表[本帧真实活数, padded)恒为哨兵
    //   (VS剔除); last*Alive_快照滞后1~2帧期间计数波动不再截断排序
    //   尾部(最近相机)粒子 = 淡入淡出"消失一帧又出现"闪烁根治。
    //   hail/fish无排序但同样哨兵化(draw padded防读旧帧残留索引
    //   =指向活粒子重复绘制透明加亮)。即使本帧不排序也要填。
    tTag("compact-done");
    phMark(7);   // #3119诊断: compact段(含aliveCounter updSub)
    {
        auto padPow2 = [](int n) {
            int p = 0;
            while (p < n) p = (p == 0) ? 1 : (p << 1);
            return p;
        };
        drawMeshPad_ = padPow2(lastMeshAlive_);
        drawBbPad_ = padPow2(lastBbAlive_);
        // #2597 B1: bird/insect/smoke参与bitonic排序 → padPow2硬约束;
        // paper真深度pass顺序无关 → padSlack
        drawBirdPad_ = padPow2(lastBirdAlive_);
        drawInsectPad_ = padPow2(lastInsectAlive_);
        drawSmokePad_ = padPow2(lastSmokeAlive_);
        // #2527: hail/flake列表不参与bitonic排序(专属pass直绘) — 无需
        // 2的幂对齐; pow2在上取整界浪费最多2×VS调用(4570活→8192实例,
        // 44%哨兵浪费=每帧百万级无效VS早退链)。改活数+固定余量
        // (256≥快照滞后2帧×最大发射率~50/帧×5倍安全)。
        auto padSlack = [](int n) { return n > 0 ? (n + 256) : 0; };
        drawHailPad_ = padSlack(lastHailAlive_);
        drawFishPad_ = padSlack(lastFishAlive_);
        drawFlakePad_ = padSlack(lastFlakeAlive_);
        drawPaperPad_ = padSlack(lastPaperAlive_);
        if (!gpu_->csFillSentinel) {   // 构建失败兜底: 退回旧计数截断语义
            drawMeshPad_ = lastMeshAlive_;
            drawBbPad_ = lastBbAlive_;
            drawHailPad_ = lastHailAlive_;
            drawFishPad_ = lastFishAlive_;
            drawFlakePad_ = lastFlakeAlive_;
            drawBirdPad_ = lastBirdAlive_;
            drawInsectPad_ = lastInsectAlive_;
            drawPaperPad_ = lastPaperAlive_;
            drawSmokePad_ = lastSmokeAlive_;
        }
        // (#3119)无损削减: 9域哨兵填充公共绑定一次提升 — shader/常量槽/
        // 7个UAV跨域不变(原每域全量重绑+填后清绑; 每次dispatch的绑定态
        // 与原逐域重绑逐字节相同), 仅cbParams逐域更新(DYNAMIC Map=纯CPU)。
        // 全域空=零GPU命令(与原逐域早退语义一致, 不留绑定残留)。
        auto fillSentinel = [&](int mode, int padded) {
            if (padded <= 0) return;
            dxb::FillSentinelParams fp = {};
            fp.uPadded = padded;
            fp.uMode = mode;
            fp.uTypeDomStride = maxParticles_;   // #2597 B1: typeIdx域宽
            uploadCb(gpu_->cbFillSentinel, &fp, sizeof(fp));
            int fillGroups = (padded + 255) / 256;
            ctx->Dispatch(fillGroups, 1, 1);
        };
        bool anyFill = drawMeshPad_ > 0 || drawBbPad_ > 0 || drawHailPad_ > 0 ||
                       drawFishPad_ > 0 || drawFlakePad_ > 0 || drawBirdPad_ > 0 ||
                       drawInsectPad_ > 0 || drawPaperPad_ > 0 || drawSmokePad_ > 0;
        if (anyFill) {
            ctx->CSSetShader(gpu_->csFillSentinel, nullptr, 0);
            ctx->CSSetConstantBuffers(1, 1, &gpu_->cbFillSentinel);
            bindUav(dxb::kUFillMeshIdx, gpu_->meshIdx.uav);
            bindUav(dxb::kUFillBbIdx, gpu_->bbIdx.uav);
            bindUav(dxb::kUFillAliveCounter, gpu_->aliveCounter.uav);
            bindUav(dxb::kUFillHailIdx, gpu_->hailIdx.uav);
            bindUav(dxb::kUFillFishIdx, gpu_->fishIdx.uav);
            bindUav(dxb::kUFillFlakeIdx, gpu_->flakeIdx.uav);
            bindUav(dxb::kUFillTypeIdx, gpu_->typeIdx.uav);   // #2597 B1 四域并置
            fillSentinel(0, drawMeshPad_);   // uMode: 0=填meshIdx
            fillSentinel(1, drawBbPad_);     // uMode: 1=填bbIdx
            fillSentinel(2, drawHailPad_);   // uMode: 2=填hailIdx
            fillSentinel(3, drawFishPad_);   // uMode: 3=填fishIdx
            fillSentinel(4, drawFlakePad_);  // uMode: 4=填flakeIdx (#2527)
            fillSentinel(5, drawBirdPad_);   // uMode: 5..8=typeIdx四域
            fillSentinel(6, drawInsectPad_); //   bird/insect/paper/smoke(#2597 B1)
            fillSentinel(7, drawPaperPad_);
            fillSentinel(8, drawSmokePad_);
            clearCsUavs(0, 7);
        }
    }

    // 3b) meshIdx 深度排序 (bitonic) — 消除透明粒子交叠闪烁
    //   (流程约束/家族A键/排序范围语义详见GL版注释:
    //   ①fill CS物理填哨兵(上方无条件先行) ②纯排序条目只在数组内重排, 零丢失)
    // #2597 B1: bird/insect/smoke三专属列表同款排序 — 复用cs_mesh_sort
    //   (键=shader内按粒子域自动分支: 鸟5/虫16=家族A旋转键, 烟12=-z键;
    //   band量化+槽位id决胜=输出与初始序无关 → 专批层序与旧mega-draw
    //   混排输出逐元素一致); paper真深度pass顺序无关不排。
    //   跨类型层序=拆批固定序(render侧bird→insect→smoke), 云雾t11沉底
    //   键(-z-1e6)恒沉mega残列表最前先画, 层序保持。
    if (gpu_->csMeshSort && gpu_->csFillSentinel) {
        // (#3119)无损削减①: 四列表公共绑定一次提升 — shader/常量槽/
        // particles/emitters UAV跨列表不变(原每列表全量重绑+排后清绑),
        // 每次dispatch的绑定态与原逐表重绑逐字节相同;
        // 无损削减②: 单组(padded<=256)bitonic链内全排序 — uStage=-1,
        // shader内(k,j)网络组内shared memory推进, 1次dispatch替代
        // log2(padded)(log2+1)/2次pass dispatch(每次仅1组×256线程且
        // pass间同UAV读写=串行依赖, 纯launch/屏障开销, 慢速regime下
        // 每pass实测~90μs×51次=排序链主导update段GPU时间)。
        // 比较交换序列逐元素相同 → meshIdx输出位相同(构造性无损, 见
        // cs_mesh_sort.hlsl头注); 多组(>256)仍走逐pass路径。
        dxb::MeshSortParams sp = {};
        sp.uEmitterWindCount = emitterWindCount_;
        sp.uViewAngle = viewAngle_;
        memcpy(sp.uBehaviorAlias, tt.behaviorAlias, sizeof(sp.uBehaviorAlias));
        auto sortMeshList = [&](ID3D11UnorderedAccessView* listUav,
                                int alive, int padded) {
            if (alive <= 1 || padded < 2) return;
            bindUav(dxb::kUMshSortMeshIdx, listUav);
            sp.uCount = padded;
            int sortGroups = (padded + 255) / 256;
            if (sortGroups == 1) {
                sp.uStage = -1;   // 单组链内全排序模式(shader内判)
                sp.uPass = 0;
                uploadCb(gpu_->cbSort, &sp, sizeof(sp));
                ctx->Dispatch(1, 1, 1);
                return;
            }
            for (int k = 2; k <= padded; k <<= 1) {
                for (int j = k >> 1; j > 0; j >>= 1) {
                    sp.uStage = k;
                    sp.uPass = j;
                    uploadCb(gpu_->cbSort, &sp, sizeof(sp));
                    ctx->Dispatch(sortGroups, 1, 1);
                }
            }
        };
        // 全列表空=零GPU命令(与原逐表早退语义一致, 不留绑定残留)
        bool anyMeshSort =
            (lastMeshAlive_ > 1 && drawMeshPad_ >= 2) ||
            (lastBirdAlive_ > 1 && drawBirdPad_ >= 2) ||
            (lastInsectAlive_ > 1 && drawInsectPad_ >= 2) ||
            (lastSmokeAlive_ > 1 && drawSmokePad_ >= 2);
        if (anyMeshSort) {
            // 纯 bitonic 排序全范围(家族A键=相机旋转后深度, 与bbSort同源:
            //   绑emitter缓冲 + uViewAngle/uEmitterWindCount/uBehaviorAlias)
            ctx->CSSetShader(gpu_->csMeshSort, nullptr, 0);
            ctx->CSSetConstantBuffers(1, 1, &gpu_->cbSort);
            bindUav(dxb::kUMshSortParticles, gpu_->particles.uav);
            bindUav(dxb::kUMshSortEmitters, gpu_->emitters.uav);
            sortMeshList(gpu_->meshIdx.uav, lastMeshAlive_, drawMeshPad_);
            // #2597 B1: 三域段UAV视图(FirstElement=dom*N) — 与独立列表等价
            sortMeshList(gpu_->typeIdxUav[0], lastBirdAlive_, drawBirdPad_);
            sortMeshList(gpu_->typeIdxUav[1], lastInsectAlive_, drawInsectPad_);
            sortMeshList(gpu_->typeIdxUav[3], lastSmokeAlive_, drawSmokePad_);
            clearCsUavs(0, 3);
        }
    }

    // 3c) bbIdx 深度排序 (bitonic) — 雪花/火焰/烟花/萤火虫交叠闪烁同理
    //   键 = 视角俯仰旋转后 -z2 升序 = z2降序 = 远→近 (与绘制深度同键)
    //   哨兵已在上方无条件先行填充(padded=drawBbPad_)
    if (gpu_->csBbSort && gpu_->csFillSentinel && lastBbAlive_ > 1) {
        int padded = drawBbPad_;      // 与哨兵范围同值(帧内一致)
        // 纯 bitonic 排序全范围(per-emitter视角 — 排序CS按粒子归属
        // emitter读viewParams.x; bb族无behavior别名表=反射布局32B)
        ctx->CSSetShader(gpu_->csBbSort, nullptr, 0);
        ctx->CSSetConstantBuffers(1, 1, &gpu_->cbSort);
        bindUav(dxb::kUBbSortParticles, gpu_->particles.uav);
        bindUav(dxb::kUBbSortBbIdx, gpu_->bbIdx.uav);
        bindUav(dxb::kUBbSortEmitters, gpu_->emitters.uav);
        dxb::BbSortParams sp = {};
        sp.uEmitterWindCount = emitterWindCount_;
        sp.uCount = padded;
        sp.uViewAngle = viewAngle_;
        int sortGroups = (padded + 255) / 256;
        if (sortGroups == 1) {
            // (#3119) 单组链内全排序: 比较交换序列逐元素相同=输出位相同
            // (构造性无损, 见cs_bb_sort.hlsl头注)
            sp.uStage = -1;
            sp.uPass = 0;
            uploadCb(gpu_->cbSort, &sp, sizeof(sp));
            ctx->Dispatch(1, 1, 1);
        } else {
            for (int k = 2; k <= padded; k <<= 1) {
                for (int j = k >> 1; j > 0; j >>= 1) {
                    sp.uStage = k;
                    sp.uPass = j;
                    uploadCb(gpu_->cbSort, &sp, sizeof(sp));
                    ctx->Dispatch(sortGroups, 1, 1);
                }
            }
        }
        clearCsUavs(0, 8);
    }
    tTag("sorts-done");
    phMark(8);   // #3119诊断: sorts段(pad哨兵+bitonic排序)
    // [E-挂载点] render(): VS读取分类索引 SRV — t6=meshIdx / t8=bbIdx /
    // t0=particles(stride4 float) / t4/t5/t11=mesh流 / t13=varParams /
    // t14=atlasPages + 图集t32/场景t33/atmos t34/Perlin t36/波高t37 —
    // 子任务E在particle_system_dx11_render.cpp执行全部draw pass。
}


// ============================================================================
// warmup系列 — DX11域轻实现
// ============================================================================
// GL版warmup收取驱动SASS JIT账(per-thread lazy, 见头文件注释); D3D11域
// CS在编译期已生成最终字节码(dx11CompileShader), 驱动无GL式JIT概念 →
// 各接口保留调用点空/轻实现(main_dx11 stage泵时序零变更)。
void ParticleSystem::warmupCompute() {
    LOGD("[particles] warmupCompute: DX11域CS编译期已完成, 无驱动JIT预热账\n");
}
void ParticleSystem::warmupComputeAsync() {
    // GL Z3异步方案(phys提交后立即return+计时gate)在DX域无对应成本
}
void ParticleSystem::warmupComputePrePhys() {
    // GL分段warmup(出鱼优先)在DX域无对应成本
}
void ParticleSystem::warmupComputePhysOnly() {
    // GL phys首dispatch specialization ~2.2s在DX域无对应成本
}

// ============================================================================
// 热重载 — ReloadProgs生命周期/DX版
// (#2217/#2228铁律: 后台线程纯D3DCompile产blob零设备调用; blob→
//  Create*Shader+换装统一在owner主线程adopt — Create*Shader与Present
//  并发在NVIDIA驱动有崩溃路径, "设备无线程标志=安全"已被#2228实证推翻)
// ============================================================================
void ParticleSystem::ReloadProgs::release() {
    for (auto& it : items)
        if (it.blob) {
            it.blob->Release();
            it.blob = nullptr;
        }
    items.clear();
    sig.clear();
}

namespace {
// 核心CS清单(10个) — buildReloadProgs种子登记(#2421)与离线gen预热
// (buildBaseProgramSet/precompileInjectedSet: 离线场景无运行期getSource
// 登记, 预热须显式清单)共用。运行期跟踪为数据驱动(groupSourcePaths,
// 渲染域mesh/rain/ripple/light懒编译登记即纳入)。
const char* const kDxCsRel[] = {
    // (#2597拆分§3.1) 发射7单元(dispatch序=gen→特化); gen预热清单自动纳入
    "hlsl/particle/cs_emit_gen.hlsl",
    "hlsl/particle/cs_emit_spark.hlsl",
    "hlsl/particle/cs_emit_bird.hlsl",
    "hlsl/particle/cs_emit_fish.hlsl",
    "hlsl/particle/cs_emit_snow.hlsl",
    "hlsl/particle/cs_emit_fire.hlsl",
    "hlsl/particle/cs_emit_fw.hlsl",
    "hlsl/particle/cs_lua_spawn.hlsl",
    "hlsl/particle/cs_lua_clear.hlsl",
    "hlsl/particle/cs_lua_setstate.hlsl",
    "hlsl/particle/cs_defrag.hlsl",
    "hlsl/particle/cs_compact.hlsl",
    "hlsl/particle/cs_mesh_sort.hlsl",
    "hlsl/particle/cs_bb_sort.hlsl",
    "hlsl/particle/cs_fill_sentinel.hlsl",
    // (#2595拆分§4.1) 物理8单元(dispatch序§4.2; #2919删cs_phys_light); gen预热清单自动纳入(§6)
    "hlsl/particle/cs_phys_pre.hlsl",
    "hlsl/particle/cs_phys_bird.hlsl",
    "hlsl/particle/cs_phys_fish.hlsl",
    "hlsl/particle/cs_phys_insect.hlsl",
    "hlsl/particle/cs_phys_mid.hlsl",
    "hlsl/particle/cs_phys_vol.hlsl",
    "hlsl/particle/cs_phys_fw.hlsl",
    "hlsl/particle/cs_phys_post.hlsl",
    // #2515: 查看器/GPU蒙皮姿态CS入预编清单 — 曾缺席致首跑必走主线程懒编译,
    // 被#2228闸门拒绝后 csSkinTried 一次性标志=本进程永久无蒙皮(骨骼动画消失)
    "hlsl/particle/cs_skin_pose.hlsl",
    // #2669 烟雾3D体积云: S1 splat/S2 merge CS + S3/S3b渲染对(核心必建)
    "hlsl/particle/cs_smoke_splat.hlsl",
    "hlsl/particle/cs_smoke_merge.hlsl",
    "hlsl/particle/vs_smoke_tri.hlsl",
    "hlsl/particle/fs_smoke_march.hlsl",
    "hlsl/particle/fs_smoke_up.hlsl",
};
constexpr int kDxCsCount = (int)(sizeof(kDxCsRel) / sizeof(kDxCsRel[0]));

// init必建核心源(10 CS + render对) — 数据驱动跟踪的种子集: buildReloadProgs
// 首跑时 g_entries 可能尚空(getSource未发生), 显式登记(幂等; 已加载entry
// 零读盘)。其余渲染域(mesh/rain/ripple/light)由懒编译getSourceCopy自动
// 登记 — 使用即跟踪(#2421)。缺文件=部署错误, 返回false令init失败暴露。
bool seedCoreParticleSources() {
    static const char* const kRenderPair[] = {
        "hlsl/particle/vs_particle.hlsl",
        "hlsl/particle/fs_particle.hlsl",
    };
    std::string s;
    for (const char* rel : kDxCsRel)
        if (!psrcCopy(rel, s)) {
            LOGW("[particles] buildReloadProgs: 核心源缺失: %s\n", rel);
            return false;
        }
    for (const char* rel : kRenderPair)
        if (!psrcCopy(rel, s)) {
            LOGW("[particles] buildReloadProgs: 核心源缺失: %s\n", rel);
            return false;
        }
    return true;
}

// 粒子组源文件编译形态推导(#2421数据驱动) — 组内已使用文件
// (groupSourcePaths)按文件名前缀分类; type/=#include片段(变化经宿主
// 展开内容反映)、inject/=Lua注入snippet载体, 不独立编译。未匹配前缀
// (未来新增形态)警告跳过 — 命中cs_/vs_/fs_命名规约即自动纳入热重载
// (sig与编译任务同源同覆盖)。
static bool particleShKind(const std::string& rel,
                           ParticleSystem::ReloadProgs::ShKind& kind) {
    if (rel.rfind("hlsl/particle/type/", 0) == 0 ||
        rel.rfind("hlsl/particle/inject/", 0) == 0)
        return false;
    size_t sl = rel.find_last_of('/');
    std::string base = (sl == std::string::npos) ? rel : rel.substr(sl + 1);
    if (base.rfind("cs_", 0) == 0) {
        kind = ParticleSystem::ReloadProgs::kCs;
        return true;
    }
    if (base.rfind("vs_", 0) == 0) {
        kind = ParticleSystem::ReloadProgs::kVs;
        return true;
    }
    if (base.rfind("fs_", 0) == 0) {
        kind = ParticleSystem::ReloadProgs::kPs;
        return true;
    }
    LOGW("[particles] 热重载: 未识别shader形态跳过(需cs_/vs_/fs_前缀): %s",
         rel.c_str());
    return false;
}

// 当前程序集内容签名(#2421数据驱动) — FNV-1a over 组内已使用各hlsl源码
// (字典序, ':'分隔); 任一源缺失返回空串(调用方不跳过)。GL progsSigFor的
// DX等价(glShaderCache::keyFor → FNV-1a内容寻址, 与dx11CompileShader磁盘
// 缓存同哲学)。#include依赖(common/type模块)经宿主展开内容反映;
// (#2349→#2595退役) species宏态尾部混入已废止 — sig只依赖源内容(见函数尾)。
// 任意线程(源码经getSourceCopy锁内拷贝)。
static std::string progsSigForDX() {
    if (!seedCoreParticleSources())   // 核心源缺失=部署错误, 空串令调用方失败
        return std::string();
    std::string acc, s;
    char h[24];
    for (auto& rel : shaderMgr::groupSourcePaths("particles")) {
        ParticleSystem::ReloadProgs::ShKind kind;
        if (!particleShKind(rel, kind)) continue;
        if (!psrcCopy(rel.c_str(), s)) return std::string();
        snprintf(h, sizeof(h), "%016llx:",
                 (unsigned long long)fnv1a(s.data(), s.size()));
        acc += h;
    }
    if (acc.empty()) return std::string();
    // (#2595§5.2) "|sF/B"物种宏尾缀退役 — sig只依赖源内容; 物种启停=运行时
    // dispatch决策零permutation(#2349机制废止, csPhysSpeciesEnabled转dispatch判定)
    return acc;
}

// mask纹理(R8/RGBA32F)整体重建+SRV — GL版dirty路径每次glTexImage2D
// 全量重指定(驱动内重分配)的DX等价: 释放旧对象按INIT数据重建。
// 采样行为由shader侧声明承载(mask=Sample(s0线性clamp)/waterField=
// Load(texelFetch), 表2D); D3D纹理对象不携带过滤状态。
void createMaskTex2DDX(ID3D11Texture2D*& tex, ID3D11ShaderResourceView*& srv,
                       const void* cpu, int res, DXGI_FORMAT fmt, UINT pitch) {
    if (tex) { tex->Release(); tex = nullptr; }
    if (srv) { srv->Release(); srv = nullptr; }
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = (UINT)res; td.Height = (UINT)res;
    td.MipLevels = 1; td.ArraySize = 1;
    td.Format = fmt;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA sd = {};
    sd.pSysMem = cpu;
    sd.SysMemPitch = pitch;
    if (FAILED(g_dx11.device->CreateTexture2D(&td, &sd, &tex))) return;
    D3D11_SHADER_RESOURCE_VIEW_DESC sv = {};
    sv.Format = fmt;
    sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sv.Texture2D.MostDetailedMip = 0;
    sv.Texture2D.MipLevels = 1;
    g_dx11.device->CreateShaderResourceView(tex, &sv, &srv);
}
} // namespace

// 编译全部程序 — 任意线程(后台热重载线程/init线程): **纯D3DCompile产
// blob, 零设备Create\*调用**(#2217/#2228铁律)。失败返回false, n内产物
// 自清; 成功所有权转移给adopt(owner线程Create*+换装)。
// #2421数据驱动: 程序集=粒子组内已使用文件集(groupSourcePaths, sig与
// 编译任务同源同覆盖 — 杜绝"文件变了sig不含→恒跳过"的热重载盲区)。
bool ParticleSystem::buildReloadProgs(ReloadProgs& n) {
    // 内容签名先行比对 — 与已采纳集一致(源码未变)时跳过全部构建
    // (内容寻址磁盘缓存HIT亚毫秒), 启动期init泵/stage泵/热重载派发等
    // 冗余触发收敛为no-op; items空+sig=skip标记。
    std::string sig = progsSigForDX();
    if (sig.empty()) {
        LOGW("[particles] buildReloadProgs: shader 源文件缺失\n");
        n.release();
        return false;
    }
    {
        std::lock_guard<std::mutex> lk(progsSigMtx_);
        if (sig == progsSig_) {
            n.sig = std::move(sig);
            LOGD("[particles] 热重载: 程序内容未变, 跳过重建\n");
            return true;
        }
    }
    // (#2349) 阶段1: 串行收集(源码快照锁内拷贝, 注入拼接缓存读取线程
    // 安全) — entry/target按文件前缀推导, flags/物种宏按文件名。
    // 阶段2: 并行编译(D3DCompile纯CPU并发安全, 零设备Create*铁律不变)。
    std::vector<Dx11ShTask> tasks;
    std::vector<std::string> rels;
    std::vector<ReloadProgs::ShKind> kinds;
    for (auto& rel : shaderMgr::groupSourcePaths("particles")) {
        ReloadProgs::ShKind kind;
        if (!particleShKind(rel, kind)) continue;
        Dx11ShTask t;
        if (!psrcCopy(rel.c_str(), t.src)) {
            LOGW("[particles] buildReloadProgs: shader 源文件缺失: %s\n",
                     rel.c_str());
            n.release();
            return false;
        }
        switch (kind) {
        case ReloadProgs::kCs: t.entry = "CSMain"; t.target = "cs_5_0"; break;
        case ReloadProgs::kVs: t.entry = "VSMain"; t.target = "vs_5_0"; break;
        case ReloadProgs::kPs: t.entry = "PSMain"; t.target = "ps_5_0"; break;
        }
        t.flags = dxb::compileFlagsFor(rel.c_str());
        t.label = rel.c_str();   // (#2424) 源文件标签(GENFILE 上报)
        // (#11678) 激活集变体回退 — init/热重载/换场景的程序集构建咽喉点:
        // 过滤版 miss → 全量版(gen 预热键) → 首跑任意场景零现场编译
        pickActiveVariant(rel.c_str(), t.entry, t.target, t.flags,
                          /*baseFlavor=*/false, t.src, t.macros);
        rels.push_back(rel);
        kinds.push_back(kind);
        tasks.push_back(std::move(t));
    }
    std::vector<ID3DBlob*> blobs;
    if (!dx11CompileShadersParallel(tasks, blobs)) {
        for (size_t i = 0; i < tasks.size(); i++)
            if (!blobs[i])
                LOGW("[particles] buildReloadProgs: %s 编译失败: %s\n",
                         rels[i].c_str(), dx11LastShaderError());
        for (auto* p : blobs) if (p) p->Release();
        n.release();
        return false;
    }
    for (size_t i = 0; i < tasks.size(); i++)
        n.items.push_back(ReloadProgs::Item{rels[i], kinds[i], blobs[i]});
    n.sig = std::move(sig);
    return true;
}

// 换装 — 主线程粒子owner调用(hot_reload经particleRunOnOwner路由;
// reloadPrograms主线程直调); 校验→blob→Create*Shader→采纳新→释放旧,
// 失败保留旧。#2217/#2228铁律: Create*Shader只在owner线程(与Present
// 并发在NVIDIA驱动有崩溃路径)。
void ParticleSystem::adoptReloadProgs(ReloadProgs& n) {
    // 防御: 系统已回收/设备未建(Create*需要设备; sig-skip路径无需设备
    // —先走skip判定再挡, 保持"内容未变确认"在无设备场景仍可用)。
    // buildReloadProgs"内容未变"跳过产物(items空)且签名与当前已采纳集
    // 一致 — 无对象可换装, 直接确认(内容即生效版本)。
    if (!n.sig.empty() && n.items.empty()) {
        std::lock_guard<std::mutex> lk(progsSigMtx_);
        if (n.sig == progsSig_) {
            lastReloadOk_.store(true);   // 编译状态回报(lua注入验证)
            setReloadError("");          // 成功清空编译错误
            return;
        }
    }
    // build失败空产物(sig/items双空): 无可换装内容 — 失败上报保留旧
    // (hot_reload编译失败分支投递空ReloadProgs走到这里; 勿走adoptBegin
    // 空转 — 那会打出误导性"重建成功(0个程序)")。
    if (n.sig.empty() && n.items.empty()) {
        lastReloadOk_.store(false);
        setReloadError(dx11LastShaderError());
        return;
    }
    // 程序集完整性: 并行编译失败已在build拦截(整体false), 此处防御性
    // 兜底(任一blob空=异常, 整体放弃保留旧)。
    for (auto& it : n.items) {
        if (!it.blob) {
            lastReloadOk_.store(false);
            setReloadError(dx11LastShaderError());
            LOGW("[particles] 热重载: 程序集不完整, 保留旧 shader\n");
            n.release();
            return;
        }
    }
    // Phase1前置防御: 系统已回收/设备未建 → 静默放弃(产物自清; 极端
    // 场景, watcher下轮重派自愈)
    if (!gpu_ || !g_dx11.device) {
        n.release();
        return;
    }
    // 全部校验通过 → 两阶段采纳(#2217/#2228铁律: blob→Create*Shader只在
    // 本owner线程执行): Phase1全部Create(任一失败=设备异常, 整体放弃保留
    // 旧); Phase2纯指针换装(全成功才动gpu_, 保持旧版全有或全无语义)。
    // #2233 分帧: N×Create*(NVIDIA驱动~11ms/个)启动期一次性挤单帧实测
    // 240ms(出图后卡顿主源) — Phase1经adoptBegin/adoptStep状态机可分步;
    // Create推进由调用方驱动: 同步路径reloadPrograms一次跑完(gen暖机
    // 线程, watchdog完成计数依赖job尾部语义), 异步路径ensureAdoptReload
    // Progs每帧限额推进(#2260编译期间旧程序服役画面不冻结)。
    adoptBegin(std::move(n));
}

// ---- #2233 adopt分帧状态机(均在owner线程; #2421数据驱动items向量) ----

static constexpr int kAdoptCreatePerFrame = 3;    // #2233 启动init路径每帧Create限额(~33ms)

// 校验通过的产物入列(上轮未完成半成品丢弃自清) — 所有权转移(源归零)
void ParticleSystem::adoptBegin(ReloadProgs&& n) {
    adoptBgJoin();   // (#2517) 上轮bg Create若在飞, 先join再动adopt_
    if (adopt_.active) {
        for (auto* p : adopt_.created) if (p) p->Release();
        adopt_.n.release();
        adopt_ = AdoptState{};
    }
    adopt_.n = n;                 // 裸指针聚合浅拷贝 + 源归零 = 所有权转移
    n = ReloadProgs{};
    adopt_.created.assign(adopt_.n.items.size(), nullptr);
    adopt_.done = 0;
    adopt_.active = true;
}

// (#2517) WARP后台Create收尾: join线程+复位标志(幂等, owner线程)
void ParticleSystem::adoptBgJoin() {
    if (adoptBgLive_) {
        if (adoptBgThread_.joinable()) adoptBgThread_.join();
        adoptBgLive_ = false;
    }
}

// Create失败/中途回收: 半成品自清, 保留旧shader + 错误上报
void ParticleSystem::adoptAbortCreate() {
    for (auto* p : adopt_.created) if (p) p->Release();
    adopt_.n.release();
    adopt_ = AdoptState{};
    lastReloadOk_.store(false);   // 编译状态回报(lua注入验证)
    setReloadError(dx11LastShaderError());
    LOGW("[particles] 热重载: blob→Create*Shader失败(设备移除?), 保留旧 shader\n");
}

// 推进≤budget个Create。返回true=全部完成且Phase2换装已执行(或本就无
// active); false=进行中/失败放弃(内部已上报)。进行中旧程序集仍在役,
// 调用方按physUnitsReady(旧集)决定是否跑粒子帧, 不以本返回值门控。
// (#2517) WARP软件适配器: Create阶段(DXBC→WARP内部软表示JIT, 单个秒级)
// 挪后台线程全量执行, 主线程零阻塞轮询 — 分帧限额(真GPU~11ms/个)对WARP
// 无意义(3个/帧×秒级=每帧长卡)。budget=INT_MAX(gen暖机同步语义)保持同步。
bool ParticleSystem::adoptStep(int budget) {
    if (!adopt_.active) return true;
    if (!gpu_ || !g_dx11.device) {   // 中途回收(极端) — 半成品自清
        adoptBgJoin();
        adoptAbortCreate();
        return false;
    }
    const int total = (int)adopt_.n.items.size();
    if (adoptBgLive_) {
        // WARP后台Create在飞: 完成→join+失败判定; 未完→本帧跳过
        if (!adoptBgDone_.load(std::memory_order_acquire)) return false;
        adoptBgJoin();
        if (adoptBgFailed_.load(std::memory_order_relaxed)) {
            adoptAbortCreate();
            return false;
        }
    } else if (budget != INT_MAX && dx11IsWarpSoftwareAdapter()) {
        // WARP分帧路径首见: 全量Create派后台线程
        adoptBgDone_.store(false, std::memory_order_relaxed);
        adoptBgFailed_.store(false, std::memory_order_relaxed);
        adoptBgLive_ = true;
        AdoptState* st = &adopt_;
        ID3D11Device* dev = g_dx11.device;
        adoptBgThread_ = std::thread([this, st, dev]() {
            const int tot = (int)st->n.items.size();
            while (st->done < tot) {
                const int d = st->done++;
                ID3DBlob* b = st->n.items[d].blob;
                if (!b) continue;   // 防御(adoptReloadProgs已校验非空)
                HRESULT hr;
                if (st->n.items[d].kind == ReloadProgs::kCs)
                    hr = dev->CreateComputeShader(
                        b->GetBufferPointer(), b->GetBufferSize(), nullptr,
                        (ID3D11ComputeShader**)&st->created[d]);
                else if (st->n.items[d].kind == ReloadProgs::kVs)
                    hr = dev->CreateVertexShader(
                        b->GetBufferPointer(), b->GetBufferSize(), nullptr,
                        (ID3D11VertexShader**)&st->created[d]);
                else
                    hr = dev->CreatePixelShader(
                        b->GetBufferPointer(), b->GetBufferSize(), nullptr,
                        (ID3D11PixelShader**)&st->created[d]);
                if (FAILED(hr)) {   // 全有或全无(与同步路径同语义)
                    this->adoptBgFailed_.store(true, std::memory_order_relaxed);
                    break;
                }
            }
            adoptBgDone_.store(true, std::memory_order_release);
        });
        return false;
    } else {
        while (adopt_.done < total && budget-- > 0) {
            const int d = adopt_.done++;
            ID3DBlob* b = adopt_.n.items[d].blob;
            if (!b) continue;   // 防御(adoptReloadProgs已校验非空)
            HRESULT hr;
            if (adopt_.n.items[d].kind == ReloadProgs::kCs)
                hr = g_dx11.device->CreateComputeShader(
                    b->GetBufferPointer(), b->GetBufferSize(), nullptr,
                    (ID3D11ComputeShader**)&adopt_.created[d]);
            else if (adopt_.n.items[d].kind == ReloadProgs::kVs)
                hr = g_dx11.device->CreateVertexShader(
                    b->GetBufferPointer(), b->GetBufferSize(), nullptr,
                    (ID3D11VertexShader**)&adopt_.created[d]);
            else
                hr = g_dx11.device->CreatePixelShader(
                    b->GetBufferPointer(), b->GetBufferSize(), nullptr,
                    (ID3D11PixelShader**)&adopt_.created[d]);
            if (FAILED(hr)) {
                adoptAbortCreate();
                return false;
            }
        }
    }
    if (adopt_.done < total) return false;
    adoptFinishPhase2();
    return true;
}

// Phase2: 换装(所有权: adopt_→gpu_; blob由n.release()统一释放)。
// 换装槽位映射 — relPath→gpu_程序字段(渲染端具名绑定点; 唯一清单,
// 新增shader在此挂一行, 遗漏=产物释放+LOGW警告不静默)。
// vs_fullscreen_rain被rain+ripple×3共用: 单Create产物AddRef共享多槽
// (各槽独立SAFE_RELEASE, COM引用计数制安全)。
void ParticleSystem::adoptFinishPhase2() {
    // #2597 B2: mesh宿主rel→类型id(vs_mesh_fish.hlsl→6等; vs/fs同构名)
    auto meshHostTypeFor = [](const char* rel) -> int {
        struct HostMap { const char* base; int type; };
        static const HostMap kMap[] = {
            {"mesh_fish.hlsl", 6},   {"mesh_bird.hlsl", 5},
            {"mesh_insect.hlsl", 16}, {"mesh_snow.hlsl", 8},
            {"mesh_paper.hlsl", 3},
            // #2669 mesh_smoke退役: t12走3D体积云专批(cs_splat/cs_merge/
            // fs_smoke_march), 不再是mesh宿主
        };
        const char* base = strrchr(rel, '/');
        base = base ? base + 1 : rel;
        // 前缀剥vs_/fs_后精确匹配(vs_mesh_X/fs_mesh_X共用mesh_X名)
        for (auto& m : kMap) {
            size_t bl = strlen(base);
            if (strlen(m.base) + 3 == bl && memcmp(base + 3, m.base, strlen(m.base)) == 0)
                return m.type;
        }
        return -1;
    };
    int unbound = 0;
    for (size_t i = 0; i < adopt_.n.items.size(); i++) {
        const std::string& rel = adopt_.n.items[i].rel;
        ID3D11DeviceChild* o = adopt_.created[i];
        if (!o) continue;
        bool bound = true;
        if (adopt_.n.items[i].kind == ReloadProgs::kCs) {
            ID3D11ComputeShader* s = (ID3D11ComputeShader*)o;
            auto sw = [&](ID3D11ComputeShader*& cur) {
                if (cur) cur->Release();
                cur = s;
            };
            if (emitUnitIndexFor(rel.c_str()) >= 0)   // (#2597拆分§3.1) 7单元换装
                sw(gpu_->csEmitUnit[emitUnitIndexFor(rel.c_str())]);
            else if (rel == "hlsl/particle/cs_lua_spawn.hlsl") sw(gpu_->csLuaSpawn);
            else if (rel == "hlsl/particle/cs_lua_clear.hlsl") sw(gpu_->csLuaClear);
            else if (rel == "hlsl/particle/cs_lua_setstate.hlsl") sw(gpu_->csLuaSetState);
            else if (rel == "hlsl/particle/cs_defrag.hlsl") sw(gpu_->csDefrag);
            else if (rel == "hlsl/particle/cs_compact.hlsl") sw(gpu_->csCompact);
            else if (rel == "hlsl/particle/cs_mesh_sort.hlsl") sw(gpu_->csMeshSort);
            // #2669 烟雾3D体积云换装
            else if (rel == "hlsl/particle/cs_smoke_splat.hlsl") sw(gpu_->csSmokeSplat);
            else if (rel == "hlsl/particle/cs_smoke_merge.hlsl") sw(gpu_->csSmokeMerge);
            else if (rel == "hlsl/particle/cs_bb_sort.hlsl") sw(gpu_->csBbSort);
            else if (rel == "hlsl/particle/cs_fill_sentinel.hlsl") sw(gpu_->csFillSentinel);
            else if (physUnitIndexFor(rel.c_str()) >= 0)      // (#2595 D5) 9单元换装
                sw(gpu_->csPhys[physUnitIndexFor(rel.c_str())]);
            // #2515: cs_skin_pose 挂槽 — dispatchGpuSkin 首编在主线程被#2228
            // 闸门拒绝(cache miss)时, 热重载线程编译产物经此换装恢复, 不再
            // "无换装槽位丢弃"致本进程永久无蒙皮(查看器骨骼动画消失根因)
            else if (rel == "hlsl/particle/cs_skin_pose.hlsl") sw(gpu_->csSkin);
            else bound = false;
        } else if (adopt_.n.items[i].kind == ReloadProgs::kVs) {
            ID3D11VertexShader* s = (ID3D11VertexShader*)o;
            auto sw = [&](ID3D11VertexShader*& cur) {
                if (cur) cur->Release();
                cur = s;
            };
            if (rel == "hlsl/particle/vs_particle.hlsl") sw(gpu_->renderVS);
            else if (rel == "hlsl/particle/vs_particle_mesh.hlsl") sw(gpu_->meshVS);
            else if (rel == "hlsl/particle/vs_smoke_tri.hlsl")   // #2669 全屏三角
                sw(gpu_->vsSmokeTri);
            else if (meshHostTypeFor(rel.c_str()) >= 0)   // #2597 B2: 宿主槽表
                sw(gpu_->meshVSByType[meshHostTypeFor(rel.c_str())]);
            else if (rel == "hlsl/particle/vs_light_resolve.hlsl") sw(gpu_->lightResolveVS);
            else if (rel == "hlsl/particle/vs_fullscreen_rain.hlsl") {
                // rain+ripple×3共用源: 产物AddRef共享四槽
                sw(gpu_->rainVS);
                ID3D11VertexShader** slots[3] = {
                    &gpu_->rippleDropVS, &gpu_->rippleUpdateVS,
                    &gpu_->rippleRenderVS};
                for (auto** slot : slots) {
                    s->AddRef();
                    if (*slot) (*slot)->Release();
                    *slot = s;
                }
            }
            else bound = false;
        } else {
            ID3D11PixelShader* s = (ID3D11PixelShader*)o;
            auto sw = [&](ID3D11PixelShader*& cur) {
                if (cur) cur->Release();
                cur = s;
            };
            if (rel == "hlsl/particle/fs_particle.hlsl") sw(gpu_->renderPS);
            else if (rel == "hlsl/particle/fs_particle_mesh.hlsl") sw(gpu_->meshPS);
            else if (meshHostTypeFor(rel.c_str()) >= 0)   // #2597 B2: 宿主槽表
                sw(gpu_->meshPSByType[meshHostTypeFor(rel.c_str())]);
            else if (rel == "hlsl/particle/fs_fullscreen_rain.hlsl") sw(gpu_->rainPS);
            else if (rel == "hlsl/particle/fs_aurora.hlsl") sw(gpu_->auroraPS);
            else if (rel == "hlsl/particle/fs_rainbow.hlsl") sw(gpu_->rainbowPS);   // #2622独立彩虹
            else if (rel == "hlsl/particle/fs_ripple_drop.hlsl") sw(gpu_->rippleDropPS);
            else if (rel == "hlsl/particle/fs_ripple_update.hlsl") sw(gpu_->rippleUpdatePS);
            else if (rel == "hlsl/particle/fs_ripple_render.hlsl") sw(gpu_->rippleRenderPS);
            else if (rel == "hlsl/particle/fs_light_resolve.hlsl") sw(gpu_->lightPS);
            else if (rel == "hlsl/particle/fs_light_spot.hlsl") sw(gpu_->lightSpotPS);
            // #2669 烟雾3D体积云: S3 march + S3b上采样
            else if (rel == "hlsl/particle/fs_smoke_march.hlsl") sw(gpu_->psSmokeMarch);
            else if (rel == "hlsl/particle/fs_smoke_up.hlsl") sw(gpu_->psSmokeUp);
            else bound = false;
        }
        if (!bound) {
            o->Release();
            adopt_.created[i] = nullptr;
            unbound++;
            LOGW("[particles] 热重载: %s 已编译但无换装槽位(渲染端未绑定), "
                 "产物丢弃\n",
                 rel.c_str());
        } else if (adopt_.n.items[i].kind != ReloadProgs::kCs) {
            // (#2948) 换装产物纳入槽位审计: 此前仅 compile*From 懒编译路径
            // register, 热重载换装的 renderVS/renderPS 等全程"未登记"逃逸
            // audit(防线覆盖缺口); 且 fs_particle 不登记 ⇒ 同名 CB 家族豁免
            // 缺 12624 基准 → fs_light_spot 部分声明共享 cbBbFS 被误报
            // "CB遗留"(#3019)。CS 不参与 VS/PS 审计, 与 compileCSFrom 一致不登记。
            ID3DBlob* b = adopt_.n.items[i].blob;
            if (b)
                dx11slot::registerShader(o, b->GetBufferPointer(), b->GetBufferSize());
        }
    }
    std::string sigAdopt = std::move(adopt_.n.sig);   // 采纳签名(先取, 下方重置)
    const int nProg = (int)adopt_.n.items.size();
    adopt_.n.release();   // blob已全部Create消费, 统一释放+防调用方重复Release
    adopt_ = AdoptState{};
    renderProgFailCnt_ = 0;   // 渲染域编译成功复位懒编译熔断
    hostKickBg_ = false;      // #2597 B2: 后台产物已换装, mesh宿主恢复正常懒编译
    lastReloadOk_.store(true);   // 编译状态回报(lua注入验证)
    setReloadError("");          // 成功清空编译错误
    if (!sigAdopt.empty()) {     // 采纳签名(此后冗余触发零成本跳过)
        std::lock_guard<std::mutex> lk(progsSigMtx_);
        progsSig_ = std::move(sigAdopt);
    }
    // 注意: 此处不推进 last-good快照 — 与GL版同因(adopt构建的是注入版
    // 变体, 快照唯一推进点=init成功的base编译不变式)。
    LOGI("[particles] 热重载: 全部 CS+渲染程序 重建成功 (%d个程序, 未绑定%d)\n",
             nProg, unbound);
}

// 热重载入口(同步版) — 用新源码重建全部CS(SSBO/UAV/纹理等全部D3D资源保留)。
// gen暖机线程调用(gen_warmup_dx11: gen线程=owner, 离线场景无发射器→激活集
// 空=全包含); 运行期主线程一律走异步版reloadProgramsAsync(#2260)。
void ParticleSystem::reloadPrograms() {
    if (!gpu_ || !initialized_) return;
    // 激活集推导+全局设置(owner线程读emitters_安全; 幂等, sig门控自动
    // 驱动增量重编)
    {
        ActiveTypeSet act = activeTypeFilesForEmitters();
        shaderMgr::setActiveTypeFiles(act.forceAll ? std::set<std::string>{}
                                                   : act.files);
    }
    ReloadProgs n;
    if (!buildReloadProgs(n)) {
        lastReloadOk_.store(false);   // 编译状态回报(lua注入验证)
        setReloadError(dx11LastShaderError());   // 失败原因(RPC可查)
        return;
    }
    adoptReloadProgs(n);
    while (!adoptStep(INT_MAX)) {}   // 同步路径Create一次跑完(gen暖机语义)
}

// ---------------------------------------------------------------------------
// #2260 热重载后台编译 — 编译移出主线程: 前台每帧只做毫秒级
// ensureAdoptReloadProgs(消费产物+分帧Create), 编译期间旧程序服役画面
// 不冻结; 编译失败不自动重试(提交时injectDirty已清, 天然退避, 避免编译
// 风暴卡死UI)。
// ---------------------------------------------------------------------------

// 发射器类型 → type/模块激活集映射(与 res/shaders/hlsl/particle/type/
// 拆分模块一一对应; 新拆模块必须同步维护此表 — fs_particle_mesh的
// #include "type/fs_*.hlsl"与vs_particle_mesh.hlsl的"type/vs_*.hlsl"。
// (#2597 A3) cs_emit域退役: cs_emit_*片段随发射宿主化恒全量编译
// (cs_emit_{gen,spark,bird,fish,snow,fire,fw}.hlsl include自有片段,
// 宿主豁免type/过滤), 不再注册激活集)。
static void typeFilesFor(int t, std::set<std::string>& out) {
    switch (t) {
    case 2:  out.insert("vs_type2.hlsl");           // 轻飘物家族(mesh形变)
             out.insert("fs_type2_family.hlsl");     // 气球家族FS材质(#2434补注册 — 漏注册被type模块过滤=气球永远走默认路径灰白)
             out.insert("vs_type17.hlsl");           // 泡泡VS风变形(#2439并入家族v9; case缺失=VS风变形+FS薄膜虹彩全被过滤)
             out.insert("fs_type17_bubble.hlsl"); break;  // 泡泡FS薄膜虹彩(#2439并入家族v9)
    case 3:  out.insert("vs_type3.hlsl"); break;        // 纸片(mesh形变)
    case 4:  // Spark 流光(#2597 cs_emit_spark宿主恒全量) + (#2919)电场sv7渲染模块
             out.insert("bb_fn_efield.hlsl"); out.insert("bb_call_efield.hlsl");
             [[fallthrough]]; // 萤火虫与昆虫共享网格模块
    case 16:
             out.insert("fs_insect.hlsl");
             out.insert("vs_insect_a.hlsl"); out.insert("vs_insect_b.hlsl"); break;
    case 5:  // Bird 飞鸟(mesh: 昆虫/飞鸟共用翅膀/身体模块)
             out.insert("fs_insect.hlsl");
             out.insert("vs_bird_a.hlsl"); out.insert("vs_bird_b.hlsl"); break;
    case 6:  break;   // Fish (#2597 B4: 鱼族渲染全宿主化(fs_mesh_fish恒全量,
                      // uber剔除鱼族死片段)→激活集注册退役; emit随cs_emit_fish
                      // 宿主恒全量#2597; 动态bh6鱼缸同走鱼批宿主)
    case 7:  // Rain 雨(雨丝+落地水花+水波; rain内部分段调ripple/splash →
             // fn 连带激活; call 片段同生共死连带)
             out.insert("fs_rain.hlsl"); out.insert("fs_splash.hlsl");
             out.insert("fs_water.hlsl");
             out.insert("bb_fn_rain.hlsl"); out.insert("bb_call_rain.hlsl");
             out.insert("bb_fn_ripple.hlsl"); out.insert("bb_call_ripple.hlsl");
             out.insert("bb_fn_splash.hlsl"); out.insert("bb_call_splash.hlsl");
             break;
    case 8:  // SnowHail 雪雹(雪flake/冰雹/陨石 + VS mesh形变)
             out.insert("fs_snow.hlsl");
             out.insert("vs_snowmesh.hlsl"); break;
    case 10: // Fire 火焰(强度坍缩; emit随cs_emit_fire宿主#2597)
             out.insert("fs_fire.hlsl");
             out.insert("bb_fn_fire.hlsl"); out.insert("bb_call_fire.hlsl");
             break;   // (#3292)缺注册=vType10走fs_particle分支无调用→a=0全透明
    case 11: // CloudMist 旧云雾(#2641已并入烟雾) — 入口归一化12后不可达;
             // 防御同款模块(fs_cloud.hlsl已删, fs_smoke分支12共用)
    case 12: // Smoke 烟雾 (vol→fire 连带; +VS尺寸段; 含云组变体sv0-4)
             out.insert("fs_smoke.hlsl"); out.insert("vs_smoke_size.hlsl");
             out.insert("bb_fn_vol.hlsl"); out.insert("bb_call_vol.hlsl");
             out.insert("bb_fn_fire.hlsl"); out.insert("bb_call_fire.hlsl");
             break;   // (#3292) bb_fn_fire激活须连带bb_call_fire(同生共死)
    case 13: break;  // Firework 烟花(#2597 cs_emit_fw宿主恒全量)
    case 14: out.insert("fs_splash.hlsl"); break;      // Splash 旧独立水花
    case 15: out.insert("fs_water.hlsl"); break;       // Ripple 全图水波
    default: break;   // 0-3 billboard基础类型(叶/瓣/蒲公英/纸)=主文件骨架
    }
}

// (#3292 refine3项1) bb_fn_x(定义)⇔bb_call_x(调用)同生共死校验:
// 激活集内仅一侧出现=LOGW断链告警。firework豁免: 宿主fs_particle.hlsl
// 恒include bb_call_firework不走激活集过滤, 不豁免则误报。
static void verifyBbCallFnSymmetry(const std::set<std::string>& files) {
    static const char* const kNames[] = {
        "rain", "splash", "ripple", "fire", "vol", "efield"};
    for (const char* n : kNames) {
        std::string fn = std::string("bb_fn_") + n + ".hlsl";
        std::string call = std::string("bb_call_") + n + ".hlsl";
        bool hasFn = files.count(fn) != 0, hasCall = files.count(call) != 0;
        if (hasFn != hasCall)
            LOGW("[particles] bb同生共死断链: %s/%s 仅%s激活\n",
                 fn.c_str(), call.c_str(), hasFn ? "fn" : "call");
    }
}

// 发射器类型并集 → 激活type模块集。动态注册类型(id≥Count, registry
// 分配)经 behaviorOf 解析到内置行为域(#2349: 原"未知即forceAll全编"对
// behavior已知的动态类型(如鱼缸 behavior=6)是过度保守 — 动态类型粒子
// 物理/渲染走行为域, 模块需求=行为域模块, 裁剪正确且宏版hash与
// registry推导一致); behavior=-1(自身语义, 未映射内置域)仍 forceAll。
ActiveTypeSet ParticleSystem::activeTypeFilesForEmitters() const {
    ActiveTypeSet out;
    auto& reg = ParticleRegistry::instance();
    for (const auto& em : emitters_) {
        int t = em.type;
        if (t >= (int)ParticleType::Count)
            t = reg.behaviorOf(t);   // 动态类型 → 行为域别名
        if (t < 0 || t >= (int)ParticleType::Count) {
            out.forceAll = true;
            out.files.clear();
            break;
        }
        typeFilesFor(t, out.files);
    }
    if (!out.forceAll) verifyBbCallFnSymmetry(out.files);   // (#3292)同生共死校验
    return out;
}

// 异步提交 — owner线程(主线程)调用。推导激活集→启动后台编译线程。
// busy=立即false(调用方保留injectDirty, watchdog下轮重试)。
bool ParticleSystem::reloadProgramsAsync() {
    if (!gpu_ || !initialized_) return true;   // 未就绪: 无事可做(非忙)
    bool expect = false;
    if (!reloadBusy_.compare_exchange_strong(expect, true))
        return false;   // 上轮编译未完: dirty保留退避
    // 回收上轮线程 + 丢弃未消费旧产物(新提交替代; blob防泄漏)
    if (reloadWorker_.joinable()) reloadWorker_.join();
    if (pendingReloadReady_.exchange(false, std::memory_order_acq_rel)) {
        std::lock_guard<std::mutex> lk(reloadMtx_);
        pendingReload_.release();
    }
    // ⚠ 激活集推导不在此处: 多系统场景各推各的会交替覆盖全局激活集,
    // 后台build getSourceCopy展开所用gen中途切换=源码撕裂。统一由调用方
    // (fccParticlesHotReloadImpl)做主+FS并集后 setActiveTypeFiles 一次;
    // 单系统场景用同步版reloadPrograms(内置推导)。激活集变化→展开源码
    // 变→内容sig变→buildReloadProgs自然重编, 无需显式触发。
    reloadWorker_ = std::thread([this]() {
        ReloadProgs n;
        bool ok = buildReloadProgs(n);   // 纯D3DCompile零Create*(#2217)
        {
            std::lock_guard<std::mutex> lk(reloadMtx_);
            pendingReload_ = ok ? std::move(n) : ReloadProgs{};   // 失败=空产物
        }
        pendingReloadReady_.store(true, std::memory_order_release);
        reloadBusy_.store(false, std::memory_order_release);
    });
    return true;
}

// 帧驱动消费 — 主线程: 后台产物就绪→校验+入列adopt状态机(后续帧
// ensureAdoptInitProgs同路径分帧推进Create, 编译期间旧程序已服役)。
void ParticleSystem::ensureAdoptReloadProgs() {
    if (!pendingReloadReady_.load(std::memory_order_acquire)) return;
    pendingReloadReady_.store(false, std::memory_order_relaxed);
    ReloadProgs n;
    {
        std::lock_guard<std::mutex> lk(reloadMtx_);
        n = std::move(pendingReload_);
        pendingReload_ = ReloadProgs{};
    }
    // 校验失败=保留旧+错误上报(内部处理); 通过=adoptBegin入列,
    // 之后adopt_.active由ensureAdoptInitProgs每帧限额推进。
    adoptReloadProgs(n);
}

// init线程产出的程序集blob在主线程换装(#2217: Create*Shader归owner线程;
// init线程只D3DCompile)。主线程帧驱动入口每帧调用: pending就绪→入列
// adopt分帧状态机(#2233: 22×Create*每帧限额推进, 不再一次性挤单帧240ms);
// 未就绪/已消费零成本查询。
// 返回true=有就绪程序集可跑粒子帧(换装期=仍在役的旧集); false=无就绪集
// (首次init换装中, 调用方本帧跳过粒子)。
bool ParticleSystem::ensureAdoptInitProgs() {
    if (!gpu_) return false;
    if (pendingInitReady_.load(std::memory_order_acquire)) {
        pendingInitReady_.store(false, std::memory_order_relaxed);   // 先清(单主线程无重入)
        // 热重载已抢先换装同内容(sig一致+CS在场) → pending直接丢弃
        // (防progsSig_回拨+冗余Create; 首帧前热重载极少, 防御性)
        {
            std::lock_guard<std::mutex> lk(progsSigMtx_);
            if (!pendingAdoptInit_.sig.empty() &&
                pendingAdoptInit_.sig == progsSig_ && physUnitsReady(gpu_->csPhys)) {   // (#2595 D6)
                LOGD("[particles] init pending与已采纳集同内容, 丢弃\n");
                pendingAdoptInit_.release();
                return true;
            }
        }
        adoptBegin(std::move(pendingAdoptInit_));   // 入列分帧(#2233)
    }
    // 换装推进(Phase1逐帧≤3个Create / WARP后台Create)不门控粒子帧: 换装期
    // 旧程序集仍在役(Phase2全成才指针换装), 已就绪系统本帧照跑 — 若按
    // adoptStep进行中false整帧跳过, runParticleFrameDX早退 → FS全屏层consume
    // 判fsRendered=false即隐藏overlay = 启动后热重载换装时全屏粒子闪烁消失
    // 一次(#3522)。首次init无旧集: physUnitsReady=false照旧门控。
    if (adopt_.active)
        adoptStep(kAdoptCreatePerFrame);   // 每帧限额3个Create
    // (#2517风主令) 出图速度优先: 粒子帧绝不等待任何预热 — 预热线程
    // 独立device后台付费, 主线程该跑就跑(JIT HIT多少算多少), 图片/UI
    // 出图路径完全不受影响。
    return physUnitsReady(gpu_->csPhys);   // (#2595 D6) 8单元就绪判定(换装期=旧集)
}

// 本系统是否正持有该program对象 — GL版供热重载adopt/cleanup互查
// (glShaderCache MEM去重后主/FS两系统可能共享同一program对象)。
// DX域每系统独立编译独占COM对象 → 恒false(保留接口兼容)。
bool ParticleSystem::holdsProgram(unsigned int prog) const {
    (void)prog;
    return false;
}

// base形态CS集构建 — 用getSourceCopyBase的源码(无注入拼接)把D域10个CS
// + E域9个渲染源(vs_particle/fs_particle, vs_particle_mesh/fs_particle_mesh,
// vs/fs_fullscreen_rain, fs_ripple_drop/update/render)全部dx11CompileShader
// 一遍(内容寻址磁盘缓存落盘; 编译器自动加载, 无需D3D设备 —
// --gen-shader-cache离线场景同模式)。已编内容缓存全HIT零成本。
// 成功⇒快照可安全推进; 失败返回false(快照不推进, 下次自动重试)。
// (离线gen场景无发射器时render内懒加载不会触发 → 首跑现场编译, 此处
// 预编消除 — GL版同构)
// (#2613) E域渲染入口清单(kDxRsRel静态表)已退役 — gen/探测枚举全部改为
// collectPrecEnum() 组文件全自动扫描(groupSourcePaths×前缀形态推导, 与
// 运行期 buildReloadProgs 同构), 新增 shader 文件自动纳入安装期预编译。
// coreOnly 最小集过滤: mesh 渲染对跳过(预览无 FBX 粒子; 运行期 wantMesh
// 现编, 内容寻址缓存兜底)
static bool rsSkipCoreOnly(const char* rel) {
    if (!strcmp(rel, "hlsl/particle/vs_particle_mesh.hlsl") ||
        !strcmp(rel, "hlsl/particle/fs_particle_mesh.hlsl"))
        return true;
    // #2597 B2: mesh宿主12单元同跳(coreOnly无FBX粒子; 前缀恰22字符,
    // n=23会比'\0' vs 'f'永不等→豁免失效, 同compileFlagsFor教训)
    return strncmp(rel, "hlsl/particle/vs_mesh_", 22) == 0 ||
           strncmp(rel, "hlsl/particle/fs_mesh_", 22) == 0;
}

// (#2260) 预编译条目(源码已串行收集, 编译可并行)
struct PrecTask {
    std::string src;
    const char* entry;
    const char* target;
    UINT flags;
    std::string rel;   // (#2613) 组扫描枚举持有文件名所有权
    std::vector<Dx11ShMacro> macros;   // (#2595) 物理链零宏后恒空 — 编译框架通用传参保留
    bool optional = false;   // (#2661) fullSet 预编增益条目: 失败仅警告不 fail
    bool probeOnly = false;  // (#3928) 盲试副候选: 缓存探测跳过(见 PrecEnumItem)
};

// (#2661) optional 可编译性预检 — 入口函数定义/引用存在性(词首+后随'('):
// include 库(cs_emit_base/fish_lib/mid/post)无任何入口 → 在此拦截, 不发起
// 注定失败的 D3DCompile(X3501 会毒化进程 err 统计 → gen 出口 errors>0 误判
// "HLSL 语法错误" → 安装中止, build_2661e 实测 err=69)。懒登记条目不做预检
// (运行期真实编译过的入口必然存在)。
static bool precHasEntryDef(const std::string& src, const char* entry) {
    const size_t el = strlen(entry);
    size_t pos = 0;
    while ((pos = src.find(entry, pos)) != std::string::npos) {
        if (pos > 0 && (isalnum((unsigned char)src[pos - 1]) || src[pos - 1] == '_')) {
            pos += el;
            continue;   // 词中匹配(xxx_entry): 非独立标识符
        }
        size_t q = pos + el;
        while (q < src.size() && (src[q] == ' ' || src[q] == '\t')) q++;
        if (q < src.size() && src[q] == '(') return true;   // entry( = 定义/调用
        pos += el;
    }
    return false;
}

// 并行执行编译任务(原子索引分发), 返回失败条数 — 复用 dx11_context
// 的 dx11CompileShadersParallel(#2349 编译无锁路径; gen 预热段调用)
// (#2424) PrecTask.rel → Dx11ShTask.label(GENFILE 文件级上报)
static int runPrecTasksParallel(std::vector<PrecTask>& tasks) {
    std::atomic<size_t> next{0};
    std::atomic<int> failed{0};
    unsigned hw = std::thread::hardware_concurrency();
    int nThreads = (int)std::min<size_t>(
        tasks.size(),
        std::max<unsigned>(2, std::min<unsigned>(8, hw ? hw - 1 : 3)));
    // (#2517) WARP: 单线程串行(vCPU配额虚机多线程抢占饿死主线程, 同
    // dx11CompileShadersParallel处修)
    if (dx11IsWarpSoftwareAdapter()) nThreads = 1;
    auto worker = [&]() {
        for (;;) {
            size_t i = next.fetch_add(1, std::memory_order_relaxed);
            if (i >= tasks.size()) return;
            auto& t = tasks[i];
            dx11SetCompileLabel(t.rel.c_str());   // (#2424) 当前编译源文件标签
            ID3DBlob* blob = nullptr;
            if (!dx11CompileShaderEx(t.src.c_str(), t.entry, t.target, t.flags,
                                     &blob,
                                     t.macros.empty() ? nullptr : &t.macros[0],
                                     t.macros.size()) ||
                !blob) {
                // (#2661) optional(fullSet 预编增益): 文件存在≠可编译入口
                // (include库/异组入口), 警告跳过不计失败 — 懒登记条目失败仍
                // 是程序集真缺口(计数暴露)。err 回滚: dx11CompileShaderEx 已
                // +1 的失败计数属"预编尝试"非真错误(gen 出口 errors>0 会误判
                // HLSL 真错误 → 安装中止)。
                if (t.optional) {
                    dx11CompileErrRetract();
                    LOGD("[particles] precompile(optional) skip %s/%s: %s\n",
                             t.rel.c_str(), t.entry, dx11LastShaderError());
                    continue;
                }
                failed.fetch_add(1, std::memory_order_relaxed);
                LOGW("[particles] precompile: %s 失败: %s\n", t.rel.c_str(),
                         dx11LastShaderError());
                continue;   // 继续预热其余条目(多落盘一个是一个)
            }
            blob->Release();   // 产物不持有: 仅编译+缓存落盘
        }
    };
    // (#11678后续令) spawn 子线程低于正常优先级(满核编译争抢防饿死交互
    // 主线程); 调用线程不降(可能是主线程, 或优先级语义归调用方)。
    auto spawned = [&]() {
        dx11ApplyBgCompilePriority();
        worker();
    };
    // (#2595) spawn 子线程栈=64MB(std::thread默认1MB=d3dcompiler编cs_phys_fish
    // 深递归溢出C00000FD实测; helper见dx11_context.h)
    // (#2595 P3补口) 全部任务派64MB编译线程, 调用线程只等(调用方=gen驱动/主线程
    // 8MB栈, fish深递归会崩; 与dx11CompileShadersParallel同款修法); 全失败才回退
    std::function<void()> spawnedFn(spawned);
    std::vector<HANDLE> hs;
    for (int i = 0; i < nThreads; i++) {
        auto* fnp = new std::function<void()>(spawnedFn);
        HANDLE h = dx11SpawnCompileThread(&dx11CompileThunk, fnp);
        if (!h) { delete fnp; continue; }   // spawn失败: 任务由其余线程接手(防御兜底)
        hs.push_back(h);
    }
    if (hs.empty()) worker();   // 一个都没起来: 调用线程兜底执行(现状语义)
    for (auto h : hs) { WaitForSingleObject(h, INFINITE); CloseHandle(h); }
    dx11SetCompileLabel(nullptr);   // (#2424) 清标签防线程复用串扰
    return failed.load(std::memory_order_relaxed);
}

// 单条编译(串行路径共用)
static bool precOne(const PrecTask& t, const char* who) {
    dx11SetCompileLabel(t.rel.c_str());   // (#2424) 当前编译源文件标签
    ID3DBlob* blob = nullptr;
    if (!dx11CompileShaderEx(t.src.c_str(), t.entry, t.target, t.flags,
                             &blob,
                             t.macros.empty() ? nullptr : &t.macros[0],
                             t.macros.size()) ||
        !blob) {
        if (t.optional) {   // (#2661) fullSet 预编增益: 警告跳过+err回滚(runPrecTasksParallel 同语义)
            dx11CompileErrRetract();
            LOGD("[particles] %s(optional) skip %s/%s: %s\n", who, t.rel.c_str(),
                     t.entry, dx11LastShaderError());
            return true;
        }
        LOGW("[particles] %s: %s 失败: %s\n", who, t.rel.c_str(),
                 dx11LastShaderError());
        return false;
    }
    blob->Release();
    return true;
}

// (#2613) 全自动识别枚举 — 与运行期 buildReloadProgs 同构: 粒子组文件
// 全集(groupSourcePaths) × 前缀形态推导(particleShKind)。新 shader 文件
// 命名规约即自动纳入安装期预编译, 杜绝人肉维护静态清单(kDxCsRel/kDxRsRel
// 退役为运行期槽位绑定描述)漏编新文件 → 首跑现场冷编译。rsSkipCoreOnly
// 仅作 coreOnly(调试最小集)裁剪。
// (#2661) fullSet=true: 枚举升级为 fpk VFS 文件全集 ∪ 懒登记 — groupSourcePaths
// 是"运行期 getSource* 用过才登记"的子集, gen 暖机链的 render 帧驱动无法触发
// mesh 渲染族(uber vs/fs_particle_mesh + mesh 宿主对)懒加载(mesh 粒子异步
// 就绪, 12 帧内未实际 draw) → 懒登记缺 mesh 族 → buildBase/
// precompileInjected/group_sweep 三层全漏(xin 实测: 安装后首启主线程现场编
// 150~210KB 大源 4 条 MISS; 冷 D3DSCache 时驱动 ISA 编译分钟级=首启卡顿主体
// 之一)。Auto sweep 对粒子组全域跳过(假设组扫描全覆盖)自此假设成立。
// fpk 枚举含包内全集(安装版), 懒登记兜底开发树磁盘源(未打包) — 并集后
// 字典序稳定(签名/任务序)。gen 编译段/inject_full/group_sweep/arm 空闲
// 补编传 true; 运行期 init/热重载(buildReloadProgs)不传=懒登记最小重建。
// (#2661) optional 标记: fullSet 从 fpk 全集新增的条目(懒登记之外的预编增益)
// — 文件存在≠可编译入口(实测根级 cs_emit_base/fish_lib/mid/post=include 库
// 无入口, cs_mesh_cut=main 特殊入口且属 meshcut 组): 懒登记条目=运行期真实
// 编译过的(失败=程序集真缺口须暴露); optional 条目编译失败仅警告不 fail
// (buildBase/precompileInjected 的 ok 语义不被预编尝试破坏), cs_ 形态附
// main 副候选(cs_mesh_cut 真实入口, CSMain X3501 时兜底落盘正确键)。
struct PrecEnumItem {
    std::string rel;
    const char* entry;
    const char* target;
    bool optional = false;
    // (#3928) 盲试副候选(optional cs 的 main 入口探测): 真实入口可能是
    // main(cs_mesh_cut), 也可能必败(include 库/CSMain 文件源中恰含
    // "main(" 字样使 precHasEntryDef 误通过, 如 cs_phys_bird 展开后)。
    // 预编=尝试编译失败即跳过; 缓存探测必须跳过 — 否则恒 miss 恒冷启。
    bool probeOnly = false;
};
static std::vector<PrecEnumItem> collectPrecEnum(bool coreOnly, bool fullSet = false) {
    std::vector<PrecEnumItem> out;
    std::vector<std::string> rels = shaderMgr::groupSourcePaths("particles");
    std::vector<std::string> extra;   // fullSet fpk 增量(optional 语义)
    if (fullSet) {
        std::set<std::string> seen(rels.begin(), rels.end());
        fpk::forEachFile([&](const fpk::FileInfo& fi) {
            static const char kPfx[] = "res/shaders/hlsl/particle/";
            if (fi.virt.size() < sizeof(kPfx) + 6 ||
                fi.virt.compare(0, sizeof(kPfx) - 1, kPfx) != 0 ||
                fi.virt.compare(fi.virt.size() - 5, 5, ".hlsl") != 0)
                return;
            // "res/shaders/" 12字符 → rel="hlsl/particle/..."
            std::string rel = fi.virt.substr(12);
            while (!rel.empty() && rel[0] == '/') rel.erase(0, 1);
            for (size_t dd; (dd = rel.find("//")) != std::string::npos;)
                rel.erase(dd, 1);
            // 子目录片段(common/inject/physics/type)是 #include 域非编译入口
            // — 懒登记天然只含根入口(getSource* 只对入口调用), fpk 全集须同
            // 样排除(实测含 type/ 片段则编译必败 → buildBaseProgramSet false
            // → gen 暖机 init 容错失败)。"hlsl/particle/"=14字符。
            if (rel.find('/', 14) != std::string::npos) return;
            if (seen.insert(rel).second) extra.push_back(rel);
        });
        std::sort(extra.begin(), extra.end());
    }
    auto pushItem = [&out](const std::string& rel, bool opt) {
        ParticleSystem::ReloadProgs::ShKind kind;
        if (!particleShKind(rel, kind)) return false;
        PrecEnumItem it;
        it.rel = rel;
        it.optional = opt;
        switch (kind) {
        case ParticleSystem::ReloadProgs::kCs: it.entry = "CSMain"; it.target = "cs_5_0"; break;
        case ParticleSystem::ReloadProgs::kVs: it.entry = "VSMain"; it.target = "vs_5_0"; break;
        default:                              it.entry = "PSMain"; it.target = "ps_5_0"; break;
        }
        out.push_back(std::move(it));
        return true;
    };
    for (auto& rel : rels) {
        if (coreOnly && rsSkipCoreOnly(rel.c_str())) continue;
        pushItem(rel, /*opt=*/false);
    }
    for (auto& rel : extra) {
        if (coreOnly && rsSkipCoreOnly(rel.c_str())) continue;
        if (pushItem(rel, /*opt=*/true)) {
            // (#2661) optional cs_ 形态附 main 副候选(先peek已缓存则零任务):
            // cs_mesh_cut(真实入口 main, meshcut 组但物理在粒子目录)等;
            // include 库(cs_emit_base 等)两候选都 X3501 → optional 警告跳过。
            ParticleSystem::ReloadProgs::ShKind kind;
            if (particleShKind(rel, kind) &&
                kind == ParticleSystem::ReloadProgs::kCs) {
                PrecEnumItem it;
                it.rel = rel;
                it.entry = "main";
                it.target = "cs_5_0";
                it.optional = true;
                it.probeOnly = true;   // (#3928) 盲试副候选: 探测跳过
                out.push_back(std::move(it));
            }
        }
    }
    return out;
}

bool ParticleSystem::buildBaseProgramSet(bool coreOnly, bool parallel, bool fullSet) {
    // 阶段1: 串行收集源码快照(shaderMgr 锁内拷贝)
    std::vector<PrecTask> tasks;
    auto enumItems = collectPrecEnum(coreOnly, fullSet);
    tasks.reserve(enumItems.size());
    for (auto& it : enumItems) {
        PrecTask t;
        if (!shaderMgr::getSourceCopyBase(it.rel.c_str(), t.src,
                                          // (#2661) optional 条目组隔离: cs_mesh_cut
                                          // (meshcut组)/emit库等非 particles 编译域文件
                                          // 若以 particles 组登记 → 运行期 buildReloadProgs
                                          // 按组枚举编译必败(X3501) → init failed(实测)。
                                          // gen-sweep 组无重建回调 = 零热重载零污染。
                                          it.optional ? "gen-sweep" : "particles")) {
            LOGW("[particles] buildBaseProgramSet: shader 源文件缺失: %s\n",
                     it.rel.c_str());
            if (it.optional) continue;   // (#2661) fullSet 增量: 警告跳过
            return false;
        }
        t.entry = it.entry;
        t.target = it.target;
        t.flags = dxb::compileFlagsFor(it.rel.c_str());
        t.rel = it.rel;
        t.optional = it.optional;
        if (it.optional && !precHasEntryDef(t.src, it.entry)) {
            LOGD("[particles] buildBaseProgramSet: %s 无 %s 入口(片段库?), 跳过预编\n",
                     it.rel.c_str(), it.entry);
            continue;
        }
        // (#11678) 变体回退(base形态): 运行期空闲窗口补编/热重载预编在
        // 激活集非空时收集的是过滤版 → 回退全量版缓存键(gen 恒编 base 全量)
        pickActiveVariant(it.rel.c_str(), it.entry, it.target, t.flags,
                          /*baseFlavor=*/true, t.src, t.macros);
        tasks.push_back(std::move(t));
    }
    // 阶段2: 编译(并行或串行) — 失败继续编其余(多落盘一个是一个)
    bool ok;
    if (parallel) {
        LOGD("[particles] buildBaseProgramSet: %d 条并行编译%s\n",
                 (int)tasks.size(), coreOnly ? " (core-only)" : "");
        ok = runPrecTasksParallel(tasks) == 0;
    } else {
        ok = true;
        for (const auto& t : tasks)
            if (!precOne(t, "buildBaseProgramSet")) ok = false;
    }
    // #2343: 内嵌HLSL(fxaa三段+box)同批预热 — 运行期主线程cache-miss被
    // #2228闸门拒绝(kick后台自愈兜底), 预热落盘后首跑磁盘HIT零等待
    if (!precompileEmbeddedProgs()) ok = false;
    // (#2345) 内嵌zero-fill CS同批预热 — 同模式(冷缓存killAll路径回退
    // CPU清零虽有语义兜底, 预热落盘后首跑即HIT建CS走GPU零CPU带宽);
    // uint版(stride4/bioGrid) + ZSlot版(stride128/粒子池) 两个键
    {
        const char* const kZfSrcs[] = { kCSZeroSrc, kCSZero128Src };
        const char* const kZfTags[] = { "embed:zeroFillCS", "embed:zeroFillCS128" };
        for (int i = 0; i < 2; i++) {
            dx11SetCompileLabel(kZfTags[i]);   // (#2424) 内嵌源合成标签
            ID3DBlob* b = nullptr;
            if (dx11CompileShaderEx(kZfSrcs[i], "CSMain", "cs_5_0", 0, &b) &&
                b) {
                b->Release();
            } else {
                ok = false;
                LOGW("[particles] precompile: %s 失败: %s\n", kZfTags[i],
                         dx11LastShaderError());
            }
        }
        dx11SetCompileLabel(nullptr);
    }
    return ok;
}

// F#2173: 注入版预编(gen预热) — 与buildReloadProgs的psrcCopy同键
// (getSourceCopy注入拼接); snippet注入已注册时产出注入版缓存条目,
// 未注册时与base版同键幂等零新增。任意线程; 无D3D设备需求。
// (#3928) 注入形态预编任务收集 — precompileInjectedSet 与 injectedSetCacheHot
// 的唯一收集源(同 psrcCopy/optional 预检/宏/变体回退), 结构性保证"探测键 ==
// 编译键"(两处各写一份必漂移: 漂移=探测恒 false 失去直达, 或恒 true 误直达)。
// 返回 false = 必需条目源缺失(部署异常)。
static bool collectInjectedPrecTasks(bool coreOnly, bool fullSet,
                                     std::vector<PrecTask>& tasks) {
    auto enumItems = collectPrecEnum(coreOnly, fullSet);
    tasks.clear();
    tasks.reserve(enumItems.size());
    for (auto& it : enumItems) {
        PrecTask t;
        // (#2661) optional 条目组隔离(buildBase 同源根因): psrcCopy 固定
        // "particles" 组会把非本域文件拉进热重载组 → init/重建必败。
        if (it.optional) {
            if (!shaderMgr::getSourceCopy(it.rel.c_str(), "gen-sweep", t.src)) {
                LOGW("[particles] inject precompile: 源文件缺失: %s\n",
                     it.rel.c_str());
                continue;
            }
        } else if (!psrcCopy(it.rel.c_str(), t.src)) {
            LOGW("[particles] inject precompile: 源文件缺失: %s\n",
                 it.rel.c_str());
            return false;
        }
        t.entry = it.entry;
        t.target = it.target;
        t.flags = dxb::compileFlagsFor(it.rel.c_str());
        t.rel = it.rel;
        t.optional = it.optional;
        t.probeOnly = it.probeOnly;
        if (it.optional && !precHasEntryDef(t.src, it.entry)) {
            LOGD("[particles] inject precompile: %s 无 %s 入口(片段库?), 跳过\n",
                 it.rel.c_str(), it.entry);
            continue;
        }
        // (#11678) 变体回退(注入形态) — gen 端此处激活集恒空=直通;
        // 无GPU VM 路径同空集; 语义兜底保持一致
        pickActiveVariant(it.rel.c_str(), it.entry, it.target, t.flags,
                          /*baseFlavor=*/false, t.src, t.macros);
        tasks.push_back(std::move(t));
    }
    return true;
}

bool ParticleSystem::precompileInjectedSet(bool coreOnly, bool parallel, bool fullSet) {
    // 阶段1: 串行收集注入拼接源码快照 — (#2613) 枚举全自动扫描化
    std::vector<PrecTask> tasks;
    if (!collectInjectedPrecTasks(coreOnly, fullSet, tasks)) return false;
    // 阶段2: 编译(并行或串行) — 失败继续编其余
    if (parallel) {
        LOGD("[particles] precompileInjectedSet: %d 条并行编译%s\n",
                 (int)tasks.size(), coreOnly ? " (core-only)" : "");
        return runPrecTasksParallel(tasks) == 0;
    }
    bool ok = true;
    for (const auto& t : tasks)
        if (!precOne(t, "precompileInjectedSet")) ok = false;
    return ok;
}

// (#2547) 注入版程序集缓存探测 — 收集逻辑与 precompileInjectedSet 严格
// 同源(同 psrcCopy/宏/变体回退), 保证探测键=未来编译键(pickActiveVariant
// 内部亦按缓存实存选键, 两处同状态同选择)。全命中才允许 init 直达注入版。
bool ParticleSystem::injectedSetCacheHot(bool coreOnly) {
    // (#3928) 枚举必须与 gen precompileInjectedSet 同构(fullSet=true: fpk 全集
    // ∪ 懒登记)。旧版 fullSet=false 只取懒登记集, 而本函数是启动期首个
    // getSourceCopy 调用方 — g_entries 为空 → 枚举空 → 空集恒 true → 误判
    // "全热"直达注入版, init 现场冷编全部粒子 shader(安装版首启编译风暴根因)。
    std::vector<PrecTask> tasks;
    if (!collectInjectedPrecTasks(coreOnly, /*fullSet=*/true, tasks)) return false;
    int probed = 0;
    for (const auto& t : tasks) {
        if (t.probeOnly) continue;   // 盲试副候选非运行期真实键(失败无 bin 属预期)
        ++probed;
        if (!dx11ShaderCachePeek(t.src.c_str(), t.entry, t.target, t.flags,
                                 t.macros.empty() ? nullptr : &t.macros[0],
                                 t.macros.size())) {
            LOGD("[particles] #2547 inject cache cold: %s %s/%s (len %zu)\n",
                 t.rel.c_str(), t.entry, t.target, t.src.size());
            return false;
        }
    }
    return probed > 0;   // 全部为盲试条目=无可探测真实键, 保守冷启
}

// ============================================================================
// render域入口 (实现迁移至 particle_system_dx11_render.cpp — 子任务E交付:
// ensureRainShader/ensureRenderProgram/ensureRippleSim/render + 全屏雨/水波
// sim族/FXAA/诊断回读/热重载渲染域构建; D域已交付基建: 分类索引SRV
// (t6/t8/t9/t10)+alive计数(last*Alive_)+RT(RGBA8+D24+鱼MRT)+atlasPages+
// 粒子池三视图+渲染域cb/状态对象字段(GPUResources E段))
// ============================================================================

// ============================================================================
// 雨帘/水波参数查询 (纯CPU, 与GL逐行同源)
// ============================================================================

// #2276 CPU端活跃类型位 — 发射器(emitRate>0) ∪ lua spawn批; update()常规路径与
// GPU积压早退帧共用: 掩码任何一帧都须反映CPU已知的新激活类型 (防陈旧/初值误画全屏pass)
uint64_t ParticleSystem::cpuActiveTypeMask() const {
    uint64_t m = 0;
    for (const auto& em : emitters_) {
        if (em.type < 0) continue;
        int ti = (int)em.type;
        if (ti >= kMaxParticleTypes) continue;
        if (em.emitRate > 0.0f) m |= (1ull << ti);
        // (#2622) 流光·彩虹(sv9)不再借用位7(Rain) — 彩虹走独立drawRainbow
        // pass(门控=位4 Spark自身+内部mode4自扫), 与全屏雨彻底断开关联
    }
    return m | luaSpawnTypeMask_;
}
float ParticleSystem::queryRainIntensity() const {
    float inten = 0.0f, fall = 0.0f, opac = 0.0f, wf = 0.0f, dens = 0.0f, streak = 0.0f, splash = 0.0f;
    queryRainDrawParams(inten, fall, opac, wf, dens, streak, splash);
    return inten;
}

void ParticleSystem::queryRainDrawParams(float& intensity, float& fallSpeedPx, float& opacity,
                                         float& windFactor, float& density, float& streak,
                                         float& splash) const {
    float rate = 0.0f;
    float alphaSum = 0.0f;
    float densSum = 0.0f;
    float streakSum = 0.0f;
    float splashSum = 0.0f;
    float speedSum = 0.0f;
    float windSum = 0.0f;
    int n = 0;
    TypeParams rainDef = getDefaultParams(ParticleType::Rain);
    for (const auto& e : emitters_) {
        if ((int)e.type != 7 || e.emitRate <= 0.0f) continue;
        rate += e.emitRate;
        alphaSum += std::clamp(e.colorAlpha, 0.0f, 1.0f);
        densSum += e.vfxA;
        streakSum += e.vfxB;
        splashSum += e.vfxC;
        float sp = (e.speedOverride >= 0.0f) ? e.speedOverride : rainDef.speedBase;
        speedSum += sp;
        float wf = (e.windFactorOverride >= 0.0f) ? e.windFactorOverride : rainDef.windFactor;
        windSum += wf;
        n++;
    }
    if (n <= 0) {
        // #2276: 无活跃雨发射器 → 程序化雨层没有权威参数可画, 强度/不透明度=0
        // (shader出口alpha×opacity→0全discard); 旧版按掩码sticky给1.0, 掩码初值全1
        // +首帧早退时零配置图闪全屏雨 (billboard消亡窗口不受影响)
        intensity = 0.0f;
        fallSpeedPx = rainDef.speedBase;
        opacity = 0.0f;
        windFactor = rainDef.windFactor;
// 允许0: 禁止用>0.01回落默认, 否则面板拉到0仍可见
        if (typeVfx_[7][3] >= 0.5f) {
            density = typeVfx_[7][0];
            streak = typeVfx_[7][1];
            splash = typeVfx_[7][2];
        } else {
            density = 0.85f;
            streak = 0.70f;
            splash = 0.65f;
        }
        return;
    }
    intensity = std::clamp(rate / 40.0f, 0.35f, 2.2f);
    fallSpeedPx = std::clamp(speedSum / (float)n, 40.0f, 1200.0f);
    opacity = std::clamp(alphaSum / (float)n, 0.05f, 1.0f);
    windFactor = std::clamp(windSum / (float)n, 0.0f, 2.0f);
    density = std::clamp(densSum / (float)n, 0.0f, 1.5f);
    streak = std::clamp(streakSum / (float)n, 0.0f, 1.5f);
    splash = std::clamp(splashSum / (float)n, 0.0f, 1.5f);
}

bool ParticleSystem::queryRippleActive() const {
// 仅「水波」发射器激活时才画 → 禁止误染萤火虫/其它粒子
    if ((drawTypeMask_ & (1ull << 15)) != 0) return true;
    for (const auto& e : emitters_) {
        if (e.type == (int)ParticleType::Ripple && e.emitRate > 0.0f)
            return true;
    }
    return false;
}

void ParticleSystem::queryRippleDrawParams(float& dropRate, float& strength, float& perturbance,
                                           float& radiusPx) const {
    // jquery.ripples DEFAULTS: dropRadius=20, perturbance=0.03
    // mousemove strength=0.01, mousedown=0.14
    // UI: vfxA=水面远近, vfxB=折射幅度, vfxC=涟漪强度
    float rateSum = 0.0f, aSum = 0.0f, bSum = 0.0f, cSum = 0.0f;
    int n = 0;
    for (const auto& e : emitters_) {
        if (e.type != (int)ParticleType::Ripple && e.type != (int)ParticleType::Splash) continue;
        if (e.emitRate <= 0.0f) continue;
        rateSum += e.emitRate;
        aSum += e.vfxA; bSum += e.vfxB; cSum += e.vfxC;
        n++;
    }
    float va = 0.30f, vb = 0.30f, vc = 0.30f;
    if (n > 0) {
        dropRate = std::clamp(rateSum / (float)n, 1.0f, 80.0f);
        va = aSum / (float)n; vb = bSum / (float)n; vc = cSum / (float)n;
    } else if (typeVfx_[15][3] >= 0.5f) {
        dropRate = 12.0f;
        va = typeVfx_[15][0]; vb = typeVfx_[15][1]; vc = typeVfx_[15][2];
    } else {
        getDefaultVfx(ParticleType::Ripple, va, vb, vc);
        dropRate = 12.0f;
    }
    float a01 = std::clamp(va / 1.5f, 0.0f, 1.0f);
    float b01 = std::clamp(vb / 1.5f, 0.0f, 1.0f);
    float c01 = std::clamp(vc / 1.5f, 0.0f, 1.0f);
    auto lerp = [](float a, float b, float t) { return a + (b - a) * t; };
    radiusPx = lerp(12.0f, 36.0f, a01);          // 默认 ~20
    perturbance = lerp(0.01f, 0.06f, b01);       // 默认 ~0.03
    strength = lerp(0.5f, 2.0f, c01);            // 鼠标落点强度倍率
}

// ============================================================================
// mask体系 (纯CPU状态+几何 — 与GL逐行同源; D3D纹理上传见flushMaskTextures)
// ============================================================================
void ParticleSystem::clearGroundMask() {
    groundMaskActive_ = false;
    groundMaskCpu_.clear();
    groundMaskRes_ = 0;
    groundMaskDirty_ = true; // flush 时删 D3D 纹理
}

void ParticleSystem::clearWaterMask() {
    waterMaskActive_ = false;
    waterMaskCpu_.clear();
    waterMaskRes_ = 0;
    waterMaskDirty_ = true;
    // 水点场随mask一起失效
    waterFieldHasWater_ = false;
    waterFieldCpu_.clear();
    waterFieldDirty_ = true;
}

void ParticleSystem::setGroundMask(const uint8_t* r8, int res,
                                   float centerX, float centerY, float dispW, float dispH,
                                   float cosR, float sinR, bool uvLocal) {
    if (!r8 || res < 8) {
        clearGroundMask();
        return;
    }
// 变换每帧更新; 像素仅变化时拷贝/标记脏(避免显示后每帧纹理上传卡顿)
    groundMaskCenterX_ = centerX;
    groundMaskCenterY_ = centerY;
    groundMaskDispW_ = dispW > 1.0f ? dispW : 1.0f;
    groundMaskDispH_ = dispH > 1.0f ? dispH : 1.0f;
    groundMaskCosR_ = cosR;
    groundMaskSinR_ = sinR;
    maskUvLocal_ = uvLocal;
    size_t n = (size_t)res * (size_t)res;
    bool same = groundMaskActive_ && groundMaskRes_ == res &&
                groundMaskCpu_.size() == n &&
                std::memcmp(groundMaskCpu_.data(), r8, n) == 0;
    if (!same) {
        groundMaskCpu_.assign(r8, r8 + n);
        groundMaskRes_ = res;
        groundMaskDirty_ = true;
    }
    groundMaskActive_ = true;
}

// 最近水点场重建 — 多源BFS(8连通)对mask全域求"每cell最近水点"。
// 两源集: any=raw>127(水内判定与全代码一致), deep=raw≥217(0.85深水, 锚点
// 0.85/回水0.75双阈值统一为场查询参数); 无深水源时deep别名any。BFS FIFO队列
// 次序=Chebyshev距离环递增 → 首达源即最近水点。输出RGBA32F(每cell:
// xy=any水点uv, zw=deep水点uv, uv=cell中心/res) — uv存储使场与显示缩放/平移/
// 旋转解耦(shader查询时经maskLocal19正逆变换), 任意图尺寸/缩放零失效。
// 纯CPU(仅像素变更时调用, O(N)≈65k cell亚毫秒), 无GPU调用(任意线程协议安全)。
// 无任何水cell → waterFieldHasWater_=false(shader侧waterFieldOk()禁用, 消费
// 路径退回各自兜底/流浪者消散)。
void ParticleSystem::rebuildWaterFieldLocked_() {
    const int res = waterMaskRes_;
    waterFieldHasWater_ = false;
    waterFieldDirty_ = true;
    if (res < 8 || waterMaskCpu_.size() != (size_t)res * (size_t)res) {
        waterFieldCpu_.clear();
        return;
    }
    const int n = res * res;
    const uint8_t* m = waterMaskCpu_.data();
    std::vector<int> srcAny, srcDeep;
    srcAny.reserve(n / 4);
    srcDeep.reserve(n / 8);
    for (int i = 0; i < n; i++) {
        if (m[i] > 127) srcAny.push_back(i);
        if (m[i] >= 217) srcDeep.push_back(i);
    }
    if (srcAny.empty()) {          // mask激活但无水: 场禁用(shader退回自身兜底)
        waterFieldCpu_.clear();
        return;
    }
    if (srcDeep.empty()) srcDeep = srcAny;
    waterFieldHasWater_ = true;
    waterFieldCpu_.assign((size_t)n * 4, 0.0f);
    float* out = waterFieldCpu_.data();
    // bfs: from[cell]=首达源cell(-1=未访问); 8连通FIFO=Chebyshev环序
    auto bfs = [&](const std::vector<int>& src, float* xy) {
        std::vector<int> q;
        q.reserve(n);
        std::vector<int> from(n, -1);
        for (int s : src) {
            from[s] = s;
            q.push_back(s);
        }
        for (size_t h = 0; h < q.size(); h++) {
            const int c = q[h];
            const int cx = c % res, cy = c / res;
            for (int dy = -1; dy <= 1; dy++) {
                for (int dx = -1; dx <= 1; dx++) {
                    if (!dx && !dy) continue;
                    const int nx = cx + dx, ny = cy + dy;
                    if (nx < 0 || ny < 0 || nx >= res || ny >= res) continue;
                    const int nc = ny * res + nx;
                    if (from[nc] >= 0) continue;
                    from[nc] = from[c];
                    q.push_back(nc);
                }
            }
        }
        for (int i = 0; i < n; i++) {
            const int s2 = from[i];
            xy[(size_t)4 * i] = ((float)(s2 % res) + 0.5f) / (float)res;
            xy[(size_t)4 * i + 1] = ((float)(s2 / res) + 0.5f) / (float)res;
        }
    };
    bfs(srcAny, out);
    bfs(srcDeep, out + 2);
}

void ParticleSystem::setWaterMask(const uint8_t* r8, int res,
                                  float centerX, float centerY, float dispW, float dispH,
                                  float cosR, float sinR, bool uvLocal) {
    if (!r8 || res < 8) {
        clearWaterMask();
        return;
    }
    waterMaskCenterX_ = centerX;
    waterMaskCenterY_ = centerY;
    waterMaskDispW_ = dispW > 1.0f ? dispW : 1.0f;
    waterMaskDispH_ = dispH > 1.0f ? dispH : 1.0f;
    waterMaskCosR_ = cosR;
    waterMaskSinR_ = sinR;
    maskUvLocal_ = uvLocal;
    size_t n = (size_t)res * (size_t)res;
    bool same = waterMaskActive_ && waterMaskRes_ == res &&
                waterMaskCpu_.size() == n &&
                std::memcmp(waterMaskCpu_.data(), r8, n) == 0;
    if (!same) {
        waterMaskCpu_.assign(r8, r8 + n);
        waterMaskRes_ = res;
        waterMaskDirty_ = true;
        // 水域纵向范围扫描(行=mask局部v, row0=图顶) — 首末含水行
        // 归一化为v∈[0,1]区间; 无水行兜底[0,1](全图透视, 消费端clamp安全)
        int rowTop = -1, rowBot = -1;
        for (int y = 0; y < res; y++) {
            const uint8_t* row = waterMaskCpu_.data() + (size_t)y * res;
            for (int x = 0; x < res; x++) {
                if (row[x] > 127) { if (rowTop < 0) rowTop = y; rowBot = y; break; }
            }
        }
        if (rowTop >= 0) {
            waterSpanTop_ = std::clamp((float)rowTop / (float)res, 0.0f, 0.95f);
            waterSpanBot_ = std::clamp((float)(rowBot + 1) / (float)res,
                                       waterSpanTop_ + 0.05f, 1.0f);
        } else {
            waterSpanTop_ = 0.0f;
            waterSpanBot_ = 1.0f;
        }
        // 像素变更(线框编辑/重栅格化) → 重建最近水点场
        rebuildWaterFieldLocked_();
    }
    waterMaskActive_ = true;
}

void ParticleSystem::clearAtmosMask() {
    atmosMaskMode_ = 0;
    atmosMaskCpu_.clear();
    atmosMaskCpuRes_ = 0;
    atmosMaskDirty_ = true; // flush 时删 D3D 纹理
}

void ParticleSystem::setAtmosMask(const uint8_t* r8, int res, int mode,
                                  float centerX, float centerY, float dispW, float dispH,
                                  float cosR, float sinR, bool uvLocal) {
    if (!r8 || res < 8 || mode <= 0) {
        clearAtmosMask();
        return;
    }
    atmosMaskCenterX_ = centerX;
    atmosMaskCenterY_ = centerY;
    atmosMaskDispW_ = dispW > 1.0f ? dispW : 1.0f;
    atmosMaskDispH_ = dispH > 1.0f ? dispH : 1.0f;
    atmosMaskCosR_ = cosR;
    atmosMaskSinR_ = sinR;
    maskUvLocal_ = uvLocal;
    size_t n = (size_t)res * (size_t)res;
    bool same = atmosMaskMode_ == mode && atmosMaskCpuRes_ == res &&
                atmosMaskCpu_.size() == n &&
                std::memcmp(atmosMaskCpu_.data(), r8, n) == 0;
    if (!same) {
        atmosMaskCpu_.assign(r8, r8 + n);
        atmosMaskCpuRes_ = res;
        atmosMaskDirty_ = true;
    }
    atmosMaskMode_ = mode;
}

// mask纹理上传 — GL版flushMaskTextures的D3D11等价(owner线程, update帧首):
//   - 失效: 释放D3D纹理+SRV, uint32标志(*MaskTex_)清0(waterMaskActive()
//     等消费判据归false), gpu_->*Res镜像清0;
//   - dirty: ground/water(R8)与waterField(RGBA32F)整体重建(GL版每次
//     glTexImage2D全量重指定同语义); atmos(R8)res未变时UpdateSubresource
//     (GL版glTexSubImage2D同语义)。
// 纹理首行=v0布局与GL texImage2D一致(CPU r8行序=图顶)。
void ParticleSystem::flushMaskTextures() {
    if (!g_dx11.device || !g_dx11.context) return;

    if (!groundMaskActive_ || groundMaskCpu_.empty() || groundMaskRes_ < 1) {
        if (gpu_) {
            if (gpu_->groundMaskTexD) gpu_->groundMaskTexD->Release();
            if (gpu_->groundMaskSrv) gpu_->groundMaskSrv->Release();
            gpu_->groundMaskTexD = nullptr;
            gpu_->groundMaskSrv = nullptr;
            gpu_->groundMaskRes = 0;
        }
        groundMaskTex_ = 0;
        groundMaskDirty_ = false;
    } else if (groundMaskDirty_ && gpu_) {
        createMaskTex2DDX(gpu_->groundMaskTexD, gpu_->groundMaskSrv,
                          groundMaskCpu_.data(), groundMaskRes_,
                          DXGI_FORMAT_R8_UNORM, (UINT)groundMaskRes_);
        gpu_->groundMaskRes = groundMaskRes_;
        groundMaskTex_ = gpu_->groundMaskTexD ? 1 : 0;   // 非0=纹理已创建
        groundMaskDirty_ = false;
    }

    if (!waterMaskActive_ || waterMaskCpu_.empty() || waterMaskRes_ < 1) {
        if (gpu_) {
            if (gpu_->waterMaskTexD) gpu_->waterMaskTexD->Release();
            if (gpu_->waterMaskSrv) gpu_->waterMaskSrv->Release();
            gpu_->waterMaskTexD = nullptr;
            gpu_->waterMaskSrv = nullptr;
            gpu_->waterMaskRes = 0;
        }
        waterMaskTex_ = 0;
        waterMaskDirty_ = false;
        // #3467: !waterMaskTex_纹理缺失即重试创建 — 防CreateTexture2D瞬时失败清dirty后
        // same=true不再置dirty致tex=0&&dirty=0死锁(纹理永不创建→wmActivePhy=0→叶族反推失效落中央)。
    } else if ((waterMaskDirty_ || !waterMaskTex_) && gpu_) {
        createMaskTex2DDX(gpu_->waterMaskTexD, gpu_->waterMaskSrv,
                          waterMaskCpu_.data(), waterMaskRes_,
                          DXGI_FORMAT_R8_UNORM, (UINT)waterMaskRes_);
        gpu_->waterMaskRes = waterMaskRes_;
        waterMaskTex_ = gpu_->waterMaskTexD ? 1 : 0;
        waterMaskDirty_ = false;
    }

    // 最近水点场上传(与mask同dirty协议; Load(texelFetch)精确取cell)。
    // 消费=cs_physics/cs_emit水域钳制/出生域(water_mask.hlsl waterFieldAt)。
    if (!waterFieldHasWater_ || waterFieldCpu_.empty() || waterMaskRes_ < 1) {
        if (gpu_) {
            if (gpu_->waterFieldTexD) gpu_->waterFieldTexD->Release();
            if (gpu_->waterFieldSrv) gpu_->waterFieldSrv->Release();
            gpu_->waterFieldTexD = nullptr;
            gpu_->waterFieldSrv = nullptr;
        }
        waterFieldTex_ = 0;
        waterFieldDirty_ = false;
    } else if (waterFieldDirty_ && gpu_) {
        // res与waterMask同源(rebuildWaterFieldLocked_按waterMaskRes_生成)
        createMaskTex2DDX(gpu_->waterFieldTexD, gpu_->waterFieldSrv,
                          waterFieldCpu_.data(), waterMaskRes_,
                          DXGI_FORMAT_R32G32B32A32_FLOAT,
                          (UINT)waterMaskRes_ * 16u);
        waterFieldTex_ = gpu_->waterFieldTexD ? 1 : 0;
        waterFieldDirty_ = false;
    }

    if (atmosMaskMode_ <= 0 || atmosMaskCpu_.empty() || atmosMaskCpuRes_ < 1) {
        if (gpu_) {
            if (gpu_->atmosMaskTexD) gpu_->atmosMaskTexD->Release();
            if (gpu_->atmosMaskSrv) gpu_->atmosMaskSrv->Release();
            gpu_->atmosMaskTexD = nullptr;
            gpu_->atmosMaskSrv = nullptr;
            gpu_->atmosMaskRes = 0;
        }
        atmosMaskTex_ = 0;
        atmosMaskRes_ = 0;
        atmosMaskDirty_ = false;
    } else if (atmosMaskDirty_ && gpu_) {
        if (!gpu_->atmosMaskTexD || gpu_->atmosMaskRes != atmosMaskCpuRes_) {
            createMaskTex2DDX(gpu_->atmosMaskTexD, gpu_->atmosMaskSrv,
                              atmosMaskCpu_.data(), atmosMaskCpuRes_,
                              DXGI_FORMAT_R8_UNORM, (UINT)atmosMaskCpuRes_);
            gpu_->atmosMaskRes = atmosMaskCpuRes_;
        } else {
            // res未变: 局部更新(GL glTexSubImage2D同语义)
            g_dx11.context->UpdateSubresource(gpu_->atmosMaskTexD, 0, nullptr,
                                              atmosMaskCpu_.data(),
                                              (UINT)atmosMaskCpuRes_, 0);
        }
        atmosMaskTex_ = gpu_->atmosMaskTexD ? 1 : 0;
        atmosMaskRes_ = atmosMaskCpuRes_;
        atmosMaskDirty_ = false;
    }
}

// 水面线框mask → 鱼域矩形(与GL逐行同源) —
// 语义与fs_fullscreen_rain的screenGlUvToImageUv严格一致:
//   粒子中心化px(y向上) → fx=posX+W/2, fy=H/2-posY(y向下);
//   uvLocal(ImageArea): uv=(fx/W, 1-fy/H); 常规: 旋转(R = [[c,s],[-s,c]])+中心+dW/dH+0.5
//   v=0=纹理首行=图顶 (CPU waterMaskCpu_[row*res+col]同序)
// mask矩形用鱼模拟域坐标单源 — 鱼域=VS渲染域(ndc=pos/(uScreenSize/2)):
// ImageArea=图片AABB RT局部(原点图心, RT有2x屏像素封顶+256x64块量化滞回),
// FullScreen=全屏RT局部(原点屏心)。所有mask消费点
// (waterMaskAt/maskRectIn/waterAt3/oob/rc3/cs_emit出生域/VS鱼透视)
// 统一消费本矩形。ImageArea: 矩形=RT边界本身(0,0,RT/2) — 天然免疫封顶/
// 量化/图心偏移; FullScreen: center/disp转鱼域坐标(鱼域==世界)。
void ParticleSystem::computeFishMaskRect(float &rcx, float &rcy,
                                         float &rhw, float &rhh) const {
    const float fw = (screenW_ > 0) ? (float)screenW_
                    : (float)((worldW_ > 0) ? worldW_ : 1);
    const float fh = (screenH_ > 0) ? (float)screenH_
                    : (float)((worldH_ > 0) ? worldH_ : 1);
    if (maskUvLocal_) {
        rcx = 0.0f; rcy = 0.0f;
        rhw = fw * 0.5f; rhh = fh * 0.5f;
    } else {
        const float W = (worldW_ > 0) ? (float)worldW_ : fw;
        const float H = (worldH_ > 0) ? (float)worldH_ : fh;
        rcx = waterMaskCenterX_ - W * 0.5f;
        rcy = H * 0.5f - waterMaskCenterY_;
        rhw = waterMaskDispW_ * 0.5f;
        rhh = waterMaskDispH_ * 0.5f;
    }
}

// mesh VS消费的矩形+旋转绑定 — DX域无per-program uniform概念; 鱼透视
// 矩形参数由子任务E在render()的b1 cbuffer组装(vs_particle_mesh头部
// 注释同登记)。
void ParticleSystem::bindFishMaskRectUniforms(uint32_t program) {
    (void)program;
}

// compact分类计数异步消费 — 已废弃恒返回false(保留接口防外部引用)。
// GL fence异步方案在无限帧率/auto-test场景CPU大幅超前GPU时fence永不到达,
// draw=0全黑; 其他每帧同步点消除后同步回读已不构成帧率瓶颈。
// DX注: update()内已在compact后经readScratch同步读取curAlive[4]刷新
// last*Alive_(D3D11 CopySubresourceRegion+Map同步读, 帧内一次μs级);
// 若未来需要真异步: staging CopyResource + Map(READ|DO_NOT_WAIT)轮询,
// 与GL fence语义同构。
bool ParticleSystem::tryConsumeCompactCounters() {
    return false;
}

// ============================================================================
// 诊断回读 (RPC路由既有) — readFishStates/readFishDump/dumpFishDiagnostics/
// trackSample 实现于 particle_system_dx11_render.cpp (readParticlePoolDX
// staging基建, GL glGetBufferSubData语义等价)。
// ============================================================================

// 生物网格统计回读: counters[83..86](CPU帧首清零, 本帧GPU累计) —
// D域counters缓冲小片直读(readScratch同步拷贝, GL 6170段同构)。
int ParticleSystem::readBioStats(uint32_t outStats[4]) const {
    outStats[0] = outStats[1] = outStats[2] = outStats[3] = 0;
    if (!gpu_ || !initialized_ || !g_dx11.context) return 0;
    uint32_t cnt[4] = {0, 0, 0, 0};
    if (!readRangeDX(gpu_->readScratch, gpu_->counters.buf,
                     83 * sizeof(uint32_t), cnt, sizeof(cnt)))
        return 0;
    outStats[0] = cnt[0];   // gridless: 占位失败(满格新生儿)
    outStats[1] = cnt[1];   // blocked: 满格移动拒绝(滑动/回退)
    outStats[2] = cnt[2];   // eaten: 被捕食消亡
    outStats[3] = cnt[3];   // slotsPeak: 最大单鱼占用格数(大鱼分段指标)
    return 4;
}

// readFishDump / dumpFishDiagnostics — 全池扫描回读实现于render.cpp。

bool ParticleSystem::hasExternalWindConsumers() const {
    if (!initialized_) return false;
    for (const auto& em : emitters_) {
        if (em.type < 0) continue;
        // 火焰(type10)在外部风路径被豁免(仅VS歪斜), 不算消费者
        if (em.type == (int)ParticleType::Fire) continue;
        if (em.breezeScale > 0.0f || em.airwaveScale > 0.0f) return true;
        // 活跃雨发射器: 全屏程序化雨帘消费 globalWind(fs_fullscreen_rain
        // uWind) — 纯雨场景微风/声浪源保持激活, 否则雨帘风向倾斜恒直落
        // (#2441)
        if (em.type == (int)ParticleType::Rain && em.emitRate > 0.0f) return true;
    }
    return false;
}

// ============================================================================
// 粒子轨迹记录器 (CPU状态机与GL逐行同源; 采样=GPU回读[E-挂载点])
// ============================================================================
bool ParticleSystem::trackStart(float intervalSec, float maxSec,
                                int typeFilter, int maxFrames) {
    if (!gpu_ || !initialized_) return false;
    trackInterval_ = std::max(intervalSec, 0.016f);
    trackMaxSec_ = maxSec > 0.0f ? maxSec : 60.0f;
    trackTypeFilter_ = typeFilter;
    trackMaxFrames_ = maxFrames > 0 ? maxFrames : 600;
    trackData_.clear();
    trackFrames_ = 0;
    trackAccum_ = 0.0f;
    trackElapsed_ = 0.0;
    trackActive_ = true;
    return true;
}

bool ParticleSystem::trackStop() {
    trackActive_ = false;
    return true;
}

bool ParticleSystem::trackStatus(int& frames, float& elapsedSec, bool& active) const {
    frames = trackFrames_;
    elapsedSec = (float)trackElapsed_;
    active = trackActive_;
    return true;
}

bool ParticleSystem::trackExport(std::vector<float>& out, int& frames) const {
    out = trackData_;
    frames = trackFrames_;
    return true;
}

// update()尾部分隔采样 — 粒子池回读+28f/粒子帧流拼装(GL 6415-6508段)
// 实现于 particle_system_dx11_render.cpp; D域间隔计时照常推进。

// ============================================================================
// 水波交互状态 (纯CPU, 与GL逐行同源)
// ============================================================================
void ParticleSystem::setRipplePointer(float x, float y, bool inside, bool buttonDown) {
    ripplePtrX_ = x;
    ripplePtrY_ = y;
    ripplePtrInside_ = inside;
    ripplePtrDown_ = buttonDown;
}

// DX落点桥队列 (dx11ripples::dropSegAtImageUV 转发钩子调用, 任意线程安全)
// iu/iv: 图片UV (v=0顶, 与 DX imageUVToHf 同域); radiusPx/strength: DX 透视衰减后值
void ParticleSystem::rippleQueueDrop(float iu0, float iv0, float iu1, float iv1,
                                     float radiusPx, float strength) {
    if (radiusPx < 0.05f || strength < 1e-6f) return;
    std::lock_guard<std::mutex> lk(rippleDropMtx_);
    // 队列上限 (DX每帧≤~2落点, 正常远小于此; 溢出丢弃最旧防无界增长)
    if (pendingGlDrops_.size() > 64)
        pendingGlDrops_.erase(pendingGlDrops_.begin());
    pendingGlDrops_.push_back({ iu0, iv0, iu1, iv1, radiusPx, strength });
}

} // namespace particles

