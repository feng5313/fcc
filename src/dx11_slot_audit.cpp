// ============================================================================
// (#2948) 着色器槽位审计实现 — 接口与设计说明见 dx11_slot_audit.h
// ============================================================================
#include "crt_safe.h"
#include "dx11_slot_audit.h"

#include "dx11_context.h"   // g_dx11.device/context
#include "log.h"            // dbgPrint

#include <d3d11.h>
#include <d3dcompiler.h>

#include <cstdlib>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace dx11slot {
namespace {

struct Req {
    char name[40] = {};       // 反射出的首个 CB/资源名(日志与 toast 定位用)
    unsigned maskB = 0;       // bit i = 声明了 b<i>
    uint64_t maskT = 0;       // bit i = 声明了 t<i> (0..63, 粒子动态纹理域可达高位)
    unsigned maskS = 0;       // bit i = 声明了 s<i>
    UINT sizeB[16] = {};      // 各 CB 槽声明尺寸(字节, 16字节对齐后)
    char nameB[16][32] = {};  // 各 CB 槽反射名(同名家族共享豁免判定用)
};

std::unordered_map<const void*, Req> s_req;
std::unordered_map<std::string, unsigned> s_hits;   // 节流: shader+stage+kind+slot → 次数
std::unordered_set<std::string> s_warned;           // 已投递过 toast 的 key
std::unordered_set<std::string> s_siteChecked;      // 已打过"首次自检"日志的站点(覆盖证据)
// 同名 cbuffer 家族尺寸表(名→全部登记过的声明尺寸): "CB遗留"豁免判定。
// HLSL 约定同名 cbuffer 布局一致 → 某趟只声明头段(如 fs_light_spot 仅声明
// ParticleBBFS 的 uTypeVfx)而绑定同名完整版 CB(cbBbFS 12624B)是合法共享,
// 不是他趟遗留; 异名大 CB 遗留(#2948 DeformCB 槽上 ParticleMeshVSParams)
// 不在家族表内, 仍照报。
std::unordered_map<std::string, std::unordered_set<UINT>> s_cbFam;

// UI 投递(渲染线程生产, 主线程 takePendingWarning 消费)
std::mutex s_warnMtx;
std::string s_warnText;
bool s_warnReady = false;
unsigned s_warnTotal = 0;
const unsigned kMaxToasts = 3;   // 一次运行最多弹 3 条, 避免刷屏

template <typename M> static int firstBit(M m) { int i = 0; while (!(m & (M)1)) { m >>= 1; i++; } return i; }
template <typename M> static int lastBit(M m) { int i = (int)(sizeof(M) * 8 - 1); while (!(m & ((M)1 << i))) i--; return i; }

bool enabledInner() {
    static const bool on = [] {
        const char* v = fcc::envGet("FCC_SLOT_AUDIT");
        return !(v && v[0] == '0');   // 默认开
    }();
    return on;
}

// key = shader名|stage|kind|slot — 同一槽位同一问题首条必报, 之后节流。
// cbProblem=true: CB 未绑/尺寸不符(真 bug) → LOGW + UI toast; false: 条件资源
// (SRV/Sampler)未绑, 语义合法 → 只 LOGI 提示一次。
void report(const char* shName, const char* stage, const char* kind, int slot,
            const char* detail, const char* site, bool cbProblem) {
    std::string key;
    key.reserve(64);
    key += shName ? shName : "?"; key += '|'; key += stage; key += kind;
    key += '0' + (char)(slot / 10); key += '0' + (char)(slot % 10);
    unsigned n = ++s_hits[key];
    const bool first = (n == 1);
    if (!first && (n % (cbProblem ? 512u : 4096u))) return;   // 节流
    if (cbProblem)
        LOGW("[slotcheck] ✗ %s %s slot%d %s: %s (site=%s 累计%u)",
             shName ? shName : "?", stage, slot, kind,
             detail ? detail : "", site ? site : "?", n);
    else
        LOGI("[slotcheck] ℹ %s %s slot%d %s: %s (site=%s 累计%u)",
             shName ? shName : "?", stage, slot, kind,
             detail ? detail : "", site ? site : "?", n);
    // Release 下日志默认关闭(需 --log/debugLogAlways), toast 是用户唯一可见通道
    // —— #2948 "静默渲染错误"教训: 泄漏必须当场可见, 不能只留在日志里。
    if (cbProblem && first && s_warned.insert(key).second && s_warnTotal < kMaxToasts) {
        ++s_warnTotal;
        std::string msg = "渲染绑定泄漏: ";
        msg += shName ? shName : "?";
        msg += ' '; msg += stage;
        msg += " slot"; msg += std::to_string(slot);
        msg += ' '; msg += kind;
        std::lock_guard<std::mutex> lk(s_warnMtx);
        s_warnText = std::move(msg);
        s_warnReady = true;
    }
}

// 反射登记: b/t/s 槽位 + CB 尺寸 (显式 register 与隐式分配均按反射结果)
void reflectInto(Req& r, ID3D11ShaderReflection* refl) {
    D3D11_SHADER_DESC d = {};
    if (FAILED(refl->GetDesc(&d))) return;
    for (UINT i = 0; i < d.BoundResources; i++) {
        D3D11_SHADER_INPUT_BIND_DESC rb = {};
        if (FAILED(refl->GetResourceBindingDesc(i, &rb))) continue;
        UINT count = rb.BindCount ? rb.BindCount : 1u;
        switch (rb.Type) {
            case D3D_SIT_CBUFFER: {
                UINT sz = 0;
                if (rb.Name) {
                    ID3D11ShaderReflectionConstantBuffer* cb =
                        refl->GetConstantBufferByName(rb.Name);
                    if (cb) {
                        D3D11_SHADER_BUFFER_DESC bd = {};
                        if (SUCCEEDED(cb->GetDesc(&bd))) sz = bd.Size;
                    }
                }
                for (UINT j = 0; j < count && rb.BindPoint + j < 16; j++) {
                    r.maskB |= 1u << (rb.BindPoint + j);
                    r.sizeB[rb.BindPoint + j] = sz;
                    if (rb.Name)
                        strncpy_s(r.nameB[rb.BindPoint + j], sizeof(r.nameB[0]),
                                  rb.Name, _TRUNCATE);
                }
                if (rb.Name) {
                    if (sz) s_cbFam[rb.Name].insert(sz);   // 家族尺寸登记
                    if (!r.name[0]) strncpy_s(r.name, sizeof(r.name), rb.Name, _TRUNCATE);
                }
                break;
            }
            case D3D_SIT_TEXTURE:
            case D3D_SIT_STRUCTURED:
            case D3D_SIT_TBUFFER: {
                for (UINT j = 0; j < count && rb.BindPoint + j < 64; j++)
                    r.maskT |= (uint64_t)1 << (rb.BindPoint + j);
                if (rb.Name && !r.name[0]) strncpy_s(r.name, sizeof(r.name), rb.Name, _TRUNCATE);
                break;
            }
            case D3D_SIT_SAMPLER:
                for (UINT j = 0; j < count && rb.BindPoint + j < 16; j++)
                    r.maskS |= 1u << (rb.BindPoint + j);
                break;
            default:   // UAV/RTV 等: 本审计只覆盖读侧(VS/PS)
                break;
        }
    }
}

void unbindCB(bool pixel, int slot) {
    ID3D11Buffer* nb = nullptr;
    if (pixel) g_dx11.context->PSSetConstantBuffers((UINT)slot, 1, &nb);
    else       g_dx11.context->VSSetConstantBuffers((UINT)slot, 1, &nb);
}

void checkStage(const void* shp, bool pixel, const char* site) {
    auto it = s_req.find(shp);
    if (it == s_req.end()) return;   // 该模块尚未接入登记 → 不判定
    const Req& r = it->second;
    const char* stage = pixel ? "PS" : "VS";
    ID3D11Buffer* cbs[16] = {};
    ID3D11ShaderResourceView* srvs[64] = {};
    ID3D11SamplerState* samp[16] = {};

    // 只按"声明槽位范围"取回绑定(几次 Get*, 免 64 项全表遍历的开销)
    if (r.maskB) {
        int lo = firstBit(r.maskB), hi = lastBit(r.maskB);
        if (pixel) g_dx11.context->PSGetConstantBuffers((UINT)lo, (UINT)(hi - lo + 1), cbs + lo);
        else       g_dx11.context->VSGetConstantBuffers((UINT)lo, (UINT)(hi - lo + 1), cbs + lo);
        for (int s = lo; s <= hi; s++) {
            if (!(r.maskB & (1u << s))) continue;
            ID3D11Buffer* b = cbs[s];
            UINT need = r.sizeB[s];
            if (!b) {
                report(r.name, stage, "CB未绑", s, "该槽位从未绑定(读全0)", site, true);
                continue;   // 屏障语义: 未绑=读0, 不额外改动
            }
            D3D11_BUFFER_DESC bd = {};
            b->GetDesc(&bd);
            if (need && bd.ByteWidth < need) {
                char msg[96];
                snprintf(msg, sizeof(msg), "绑定CB %p 尺寸%u < 声明%u ⇒ 越界读",
                         (void*)b, (unsigned)bd.ByteWidth, need);
                report(r.name, stage, "CB过小", s, msg, site, true);
                unbindCB(pixel, s);   // 兜底: 解绑=读0(原本已是未定义读)
            } else if (need && bd.ByteWidth > need * 2u) {
                // 同名家族豁免: 绑定 CB 尺寸==同名 cbuffer 任一登记声明尺寸 ⇒
                // 本趟部分声明头段共享完整版 CB(合法, 如 fs_light_spot 只声明
                // ParticleBBFS 头段而绑定完整 cbBbFS) → 降 LOGI 不弹 toast;
                // 异名大 CB(#2948 遗留形态)不在家族表内, 仍按遗留报错。
                const char* cbn = r.nameB[s];
                bool famShared = false;
                if (cbn[0]) {
                    auto fam = s_cbFam.find(cbn);
                    if (fam != s_cbFam.end() && fam->second.count(bd.ByteWidth))
                        famShared = true;
                }
                if (famShared) {
                    report(r.name, stage, "CB共享", s,
                           "同名家族部分声明读头段(合法共享)", site, false);
                } else {
                    char msg[120];
                    snprintf(msg, sizeof(msg),
                             "绑定CB %p 尺寸%u ≫ 声明%u ⇒ 疑似他趟遗留",
                             (void*)b, (unsigned)bd.ByteWidth, need);
                    report(r.name, stage, "CB遗留", s, msg, site, true);
                    // 只报不解: 大 CB 也可能是合法共享/偏移复用的 CB, 解绑会误伤
                }
            }
        }
    }
    if (r.maskT) {
        int lo = firstBit(r.maskT), hi = lastBit(r.maskT);
        if (pixel) g_dx11.context->PSGetShaderResources((UINT)lo, (UINT)(hi - lo + 1), srvs + lo);
        else       g_dx11.context->VSGetShaderResources((UINT)lo, (UINT)(hi - lo + 1), srvs + lo);
        for (int s = lo; s <= hi; s++) {
            if (!(r.maskT & ((uint64_t)1 << s))) continue;
            if (!srvs[s]) report(r.name, stage, "SRV未绑", s, "采样返回全0(条件资源可忽略)", site, false);
        }
    }
    if (r.maskS) {
        int lo = firstBit(r.maskS), hi = lastBit(r.maskS);
        if (pixel) g_dx11.context->PSGetSamplers((UINT)lo, (UINT)(hi - lo + 1), samp + lo);
        else       g_dx11.context->VSGetSamplers((UINT)lo, (UINT)(hi - lo + 1), samp + lo);
        for (int s = lo; s <= hi; s++) {
            if (!(r.maskS & (1u << s))) continue;
            if (!samp[s]) report(r.name, stage, "Sampler未绑", s, "取默认采样器", site, false);
        }
    }
}

} // namespace

void registerShader(const void* shader, const void* bytecode, size_t len) {
    if (!enabledInner() || !shader || !bytecode || !len) return;
    ID3D11ShaderReflection* refl = nullptr;
    // __uuidof: IID 符号在 dxguid.lib, 本工程未链(同 lua_pipeline.cpp)
    if (FAILED(D3DReflect(bytecode, len, __uuidof(ID3D11ShaderReflection), (void**)&refl)) || !refl)
        return;   // 旧blob/反射不可用 → 该 shader 不参与审计
    Req r;
    reflectInto(r, refl);
    refl->Release();
    s_req[shader] = r;
}

void unregisterShader(const void* shader) {
    if (shader) s_req.erase(shader);
}

void audit(const char* site) {
    if (!enabledInner() || s_req.empty() || !g_dx11.context) return;
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    unsigned ncb = 0;
    g_dx11.context->VSGetShader(&vs, nullptr, &ncb);   // AddRef, 用毕 Release
    g_dx11.context->PSGetShader(&ps, nullptr, &ncb);
    // 站点首次核对留痕(每站点一条): 证明该 draw 站点确实被审计过, 并给出其 shader
    // 声明的槽位掩码(覆盖证据, 排查"漏接线的 pass"用)
    if (site && s_siteChecked.insert(site).second) {
        auto dsc = [&](const void* shp) {
            auto it = shp ? s_req.find(shp) : s_req.end();
            if (it == s_req.end()) return std::string("(未登记)");
            char buf[96];
            snprintf(buf, sizeof(buf), "%s b:%04x t:%016llx s:%04x", it->second.name,
                     it->second.maskB, (unsigned long long)it->second.maskT, it->second.maskS);
            return std::string(buf);
        };
        LOGI("[slotcheck] 站点 %s 首次核对 VS=%s PS=%s", site, dsc(vs).c_str(), dsc(ps).c_str());
    }
    if (vs) { checkStage(vs, false, site); vs->Release(); }
    if (ps) { checkStage(ps, true, site);  ps->Release(); }
}

bool takePendingWarning(std::string& out) {
    std::lock_guard<std::mutex> lk(s_warnMtx);
    if (!s_warnReady) return false;
    s_warnReady = false;
    out = s_warnText;
    return true;
}

bool enabled() { return enabledInner(); }

} // namespace dx11slot
