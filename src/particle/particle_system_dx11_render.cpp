// ============================================================================
// particle_system_dx11_render.cpp — ParticleSystem DX11渲染管线 (FCC_USE_DX11,
// 子任务E #2171)。GL参考= src/particle/particle_system_opengl.cpp:
//   render() 5221-5970 / 全屏雨 4619-4787 / 水波sim 4789-5212 /
//   FXAA 5982-6128 / 诊断回读 6130-6508 / 热重载渲染域。
//
// 语义铁律: pass顺序/混合态/深度态/实例数/均匀量与GL逐行对应, 注释保留
// (GL措辞按规范§4修正)。计算侧(compact/sort/分类计数回读)已在
// particle_system_dx11.cpp 的 update() 内完成 — render()只做draw部分。
//
// 关键裁定(附录A + bindings.h「§编译flag裁定」):
//   #2 绕向: FrontCCW=FALSE + CULL_NONE(粒子全双面, glDisable(GL_CULL_FACE))
//   #11 粒子VS直写NDC z: HLSL o.pos.z=depthNDC(窗口深度与GL逐位一致)
//   #12 cs_physics/fs_particle/fs_particle_mesh 必须 SKIP_OPTIMIZATION(0x4)
//       编译(dx11CompileShaderEx, flags混入缓存hash)
//   - bb quad: GL TRIANGLE_FAN 4顶点 → DX TRIANGLESTRIP(全部FAN-pass四边形
//     均为平行四边形(rot线性变换off), 仿射varying→逐像素等价; CULL_NONE下
//     绕向无关)
//   - 粒子RT=自持透明overlay(D规范§5): 帧首清全透(0,0,0,0)+清深1.0 —
//     GL render只清深(GL颜色缓冲含场景), DX RT只含粒子须清颜色,
//     合成语义等价(GL同FBO叠画 vs DX分层合成)。
//   - 纹理桥: GL句柄(uint32)在DX域不可用 — F经 setAtlasSrvDX/
//     setCollisionSrvDX/setPerlinNormalSrvDX 挂SRV到GPUResources桥接位,
//     render()的textureAtlas参数仅为接口兼容被忽略。
// ============================================================================
#include "particle_system.h"

#ifdef FCC_USE_DX11

#include "particle_textures.h"   // TEX_DYN_BASE(动态域槽位起点)
#include "particle_registry.h"   // behaviorOf/meshDepthModeOf/variantDomainCount/version
#include "particle_scene_models.h"  // #2772: sceneModelOf(统一管线资产)
#include "shader_manager.h"      // shaderMgr::getSourceCopy(rel,"particles",out)
#include "log.h"
#include "../dx11_context.h"     // g_dx11 / dx11CompileShaderEx / dx11LastShaderError
#include "../platform_time.h"    // platformGetTime (#2655 FAILED日志节流)
#include "../adaptive_quality.h"  // #2669 aq::effectiveMode(烟雾体积云分辨率/步数分级)
#include "../dx11_sky.h"          // #2669 noise3DSrvLazy/noise3DSampler(云噪声3D桥接)
#include <windows.h>             // #12635-2 GetAsyncKeyState(烟雾交互Shift反转, 云交互#2663同源)
#include "../scene_snapshot.h"   // (#2563) lightScene 快照改共享场景快照服务 /*[S1#2563]*/
#include "../main_dispatch.h"    // fcc::mainThreadPost(#2343 kick后台编译换装)
#include "../softbody_render.h" // getDeformFieldForPostFX (#2191 光心布料跟随)
#include "../model_ibl.h"        // #2566 模型IBL环境bake(主设备单例)
#include "../weather_system.h"   // #2566 天空状态(太阳/浑浊度/月光)

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <chrono>
#include <thread>
#include <vector>
#include <string>
#include <algorithm>

namespace particles {

namespace {
// ============================================================================
// 本地小工具 — 与 particle_system_dx11.cpp 匿名ns同源(匿名ns跨TU不可见,
// 此处为逐行同源副本; 修改须双侧同步)
// ============================================================================
constexpr int PARTICLE_FLOATS = kParticleSlotFloats;  // 32f/粒子

// cbuffer上传(DYNAMIC+MAP_DISCARD)
static void uploadCb(ID3D11Buffer* cb, const void* data, size_t bytes) {
    if (!cb || !g_dx11.context) return;
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(g_dx11.context->Map(cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        memcpy(m.pData, data, bytes);
        g_dx11.context->Unmap(cb, 0);
    }
}
// DEFAULT堆buffer局部写入(GL glBufferSubData等价)
static void updSub(ID3D11Buffer* buf, UINT offBytes, const void* data, size_t bytes) {
    if (!buf || !g_dx11.context || bytes == 0) return;
    D3D11_BOX box;
    box.left = offBytes; box.right = offBytes + (UINT)bytes;
    box.top = 0; box.bottom = 1; box.front = 0; box.back = 1;
    g_dx11.context->UpdateSubresource(buf, 0, &box, data, (UINT)bytes, 0);
}
// staging读回: CopySubresourceRegion→Map(阻塞) — GL GetBufferSubData同步点等价
static bool readRangeDX(ID3D11Buffer* scratch, ID3D11Buffer* src,
                        UINT srcOff, void* out, size_t bytes) {
    if (!scratch || !src || !g_dx11.context || bytes == 0) return false;
    D3D11_BOX box;
    box.left = srcOff; box.right = srcOff + (UINT)bytes;
    box.top = 0; box.bottom = 1; box.front = 0; box.back = 1;
    g_dx11.context->CopySubresourceRegion(scratch, 0, 0, 0, 0, src, 0, &box);
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(g_dx11.context->Map(scratch, 0, D3D11_MAP_READ, 0, &m))) return false;
    memcpy(out, m.pData, bytes);
    g_dx11.context->Unmap(scratch, 0);
    return true;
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
// 火焰风感度(首Fire emitter的windFactorOverride, 默认1.0, clamp0~2)
// — 与dx11.cpp匿名ns同源副本(那边被update消费, 这边被bb pass消费)
// #2902: VS歪斜端×0.2折算 → wf1.0=旧默认0.2观感
static float fireWindFactorFromEmitters(const std::vector<EmitterConfig>& emitters) {
    float wf = 1.0f;
    for (const auto& em : emitters) {
        if (em.type != (int)ParticleType::Fire) continue;
        if (em.windFactorOverride >= 0.0f) wf = em.windFactorOverride;
        break;
    }
    return std::clamp(wf, 0.0f, 2.0f);
}
// hlsl源获取(锁内拷贝, 与热重载无指针竞争)
static bool psrcCopy(const char* relPath, std::string& out) {
    return shaderMgr::getSourceCopy(relPath, "particles", out);
}
// ---- per-type uniform公共表(uTexBase/uBehaviorAlias/uTypeVariantCount/
//      uTypeDepthMode/uTypeDensity; GL uploadTypeUniforms的render域部分 — 版本缓存失效) ----
struct TypeTablesE {
    int texBase[kMaxParticleTypes];
    unsigned int behaviorAlias[kMaxParticleTypes];
    int variantCount[kMaxParticleTypes];
    int depthMode[kMaxParticleTypes];
    float density[kMaxParticleTypes];   // #2412 水中密度(0=禁用浮力)
};
static void fillTypeTablesE(TypeTablesE& t) {
    static uint32_t s_ver = 0xFFFFFFFFu;
    static TypeTablesE s_cache;
    uint32_t v = ParticleRegistry::instance().version();
    if (s_ver != v) {
        s_ver = v;
        auto& reg = ParticleRegistry::instance();
        for (int i = 0; i < kMaxParticleTypes; i++) {
            s_cache.texBase[i] = particleTypeTexBase(i);
            s_cache.behaviorAlias[i] = (unsigned int)reg.behaviorOf(i);
            s_cache.variantCount[i] = reg.variantDomainCount(i);
            s_cache.depthMode[i] = reg.meshDepthModeOf(i);
            s_cache.density[i] = reg.densityOf(i);   // #2412
        }
    }
    t = s_cache;
}
// ---- 渲染域VS/PS编译(源经getSourceCopy; flags=bindings.h「§编译flag裁定」) ----
static bool compileVSFrom(const char* relPath, ID3D11VertexShader** out) {
    std::string src;
    if (!psrcCopy(relPath, src)) return false;
    ID3DBlob* blob = nullptr;
    if (!dx11CompileShaderEx(src.c_str(), "VSMain", "vs_5_0",
                             dxb::compileFlagsFor(relPath), &blob) || !blob)
        return false;
    HRESULT hr = g_dx11.device
        ? g_dx11.device->CreateVertexShader(blob->GetBufferPointer(),
                                            blob->GetBufferSize(), nullptr, out)
        : E_FAIL;
    blob->Release();
    return SUCCEEDED(hr) && *out;
}
static bool compilePSFrom(const char* relPath, ID3D11PixelShader** out) {
    std::string src;
    if (!psrcCopy(relPath, src)) return false;
    ID3DBlob* blob = nullptr;
    if (!dx11CompileShaderEx(src.c_str(), "PSMain", "ps_5_0",
                             dxb::compileFlagsFor(relPath), &blob) || !blob)
        return false;
    HRESULT hr = g_dx11.device
        ? g_dx11.device->CreatePixelShader(blob->GetBufferPointer(),
                                           blob->GetBufferSize(), nullptr, out)
        : E_FAIL;
    blob->Release();
    return SUCCEEDED(hr) && *out;
}
// (#2904) 渲染域CS编译(dx11.cpp compileCSFrom为static不可见, 本域同构;
// 懒加载主线程路径)
static bool compileCSFrom(const char* relPath, ID3D11ComputeShader** out) {
    std::string src;
    if (!psrcCopy(relPath, src)) return false;
    ID3DBlob* blob = nullptr;
    if (!dx11CompileShaderEx(src.c_str(), "CSMain", "cs_5_0",
                             dxb::compileFlagsFor(relPath), &blob) || !blob)
        return false;
    HRESULT hr = g_dx11.device
        ? g_dx11.device->CreateComputeShader(blob->GetBufferPointer(),
                                             blob->GetBufferSize(), nullptr, out)
        : E_FAIL;
    blob->Release();
    return SUCCEEDED(hr) && *out;
}
// 纯编译版(#2217/#2228铁律): 任意线程安全 — 只D3DCompile产blob,
// 零设备Create*调用; blob→Create*Shader归owner线程adopt。
// 热重载bg/init线程用; compileVS/PSFrom仅保留给主线程懒加载路径
// (ensureRenderProgramsDX/ensureRippleSim)。
static bool compileVSBlobFrom(const char* relPath, ID3DBlob** out) {
    std::string src;
    if (!psrcCopy(relPath, src)) return false;
    ID3DBlob* blob = nullptr;
    if (!dx11CompileShaderEx(src.c_str(), "VSMain", "vs_5_0",
                             dxb::compileFlagsFor(relPath), &blob) || !blob)
        return false;
    *out = blob;
    return true;
}
static bool compilePSBlobFrom(const char* relPath, ID3DBlob** out) {
    std::string src;
    if (!psrcCopy(relPath, src)) return false;
    ID3DBlob* blob = nullptr;
    if (!dx11CompileShaderEx(src.c_str(), "PSMain", "ps_5_0",
                             dxb::compileFlagsFor(relPath), &blob) || !blob)
        return false;
    *out = blob;
    return true;
}
// 渲染域选择(ensureRenderProgramsDX)
constexpr int kDomAll = 0, kDomRender = 1, kDomMesh = 2, kDomRain = 3;
// 渲染域SRV解绑(帧尾: 防下帧CS UAV同资源hazard — SRV残留绑定与UAV互斥)
static void unbindRenderSrvsDX(ID3D11DeviceContext* ctx) {
    static ID3D11ShaderResourceView* nulls[17] = {};
    if (!ctx) return;
    ctx->VSSetShaderResources(0, 16, nulls);      // t0..t15 (缓冲)
    ctx->VSSetShaderResources(32, 17, nulls);     // t32..t48 (纹理+水波读)
    ctx->PSSetShaderResources(0, 16, nulls);
    ctx->PSSetShaderResources(32, 17, nulls);
}

// ============================================================================
// FXAA内嵌HLSL(GL 5982-6028 kFxaaVS/kFxaaFS/kFxaaCopyFS逐行翻译;
// 内嵌非磁盘文件, flags=0默认全优化 — bindings.h「§编译flag裁定」)
// ============================================================================
static const char kFxaaVS[] = R"(// GL kFxaaVS: 属性化无关全屏大三角, 3顶点(0,0)(2,0)(0,2), 屏内uv∈[0,1]
struct VsOut { float4 pos : SV_Position; float2 vUV : TEXCOORD0; };
VsOut VSMain(uint vid : SV_VertexID) {
    VsOut o;
    float2 p = float2((float)((vid << 1) & 2), (float)(vid & 2));
    o.vUV = p;
    o.pos = float4(p * 2.0 - 1.0, 0.0, 1.0);
    return o;
}
)";
static const char kFxaaPS[] = R"(// FXAA 3.11 console定向边滤波(预乘RGBA整vec4滤波, 平坦区直通)
Texture2D uTex : register(t0);
SamplerState s0 : register(s0);
cbuffer FxaaParams : register(b1) { float2 uInvSize; float2 _pad0; };
float fxLuma(float3 c) { return dot(c, float3(0.299, 0.587, 0.114)); }
float4 PSMain(float4 pos : SV_Position, float2 vUV : TEXCOORD0) : SV_Target0 {
    // 附录A#0裁定: GL直通语义vUV(p)在D3D坐标系下垂直翻转 → 采样坐标局部修正
    vUV = float2(vUV.x, 1.0 - vUV.y);
    float4 cM = uTex.Sample(s0, vUV);
    float3 rgbNW = uTex.Sample(s0, vUV + float2(-1.0, -1.0) * uInvSize).rgb;
    float3 rgbNE = uTex.Sample(s0, vUV + float2( 1.0, -1.0) * uInvSize).rgb;
    float3 rgbSW = uTex.Sample(s0, vUV + float2(-1.0,  1.0) * uInvSize).rgb;
    float3 rgbSE = uTex.Sample(s0, vUV + float2( 1.0,  1.0) * uInvSize).rgb;
    float lNW = fxLuma(rgbNW), lNE = fxLuma(rgbNE);
    float lSW = fxLuma(rgbSW), lSE = fxLuma(rgbSE);
    float lM  = fxLuma(cM.rgb);
    float lMin = min(lM, min(min(lNW, lNE), min(lSW, lSE)));
    float lMax = max(lM, max(max(lNW, lNE), max(lSW, lSE)));
    // 平坦区直通(保alpha/颜色精确零损耗)
    if (lMax - lMin < max(0.0625 * lMax, 1.0 / 384.0)) return cM;
    float2 dir = float2(-((lNW + lNE) - (lSW + lSE)),
                         ((lNW + lSW) - (lNE + lSE)));
    float dirReduce = max((lNW + lNE + lSW + lSE) * 0.03125, 1.0 / 128.0);
    float rcpDirMin = 1.0 / (min(abs(dir.x), abs(dir.y)) + dirReduce);
    dir = clamp(dir * rcpDirMin, float2(-8.0, -8.0), float2(8.0, 8.0)) * uInvSize;
    float4 rgbA = 0.5 * (uTex.Sample(s0, vUV + dir * (1.0 / 3.0 - 0.5))
                       + uTex.Sample(s0, vUV + dir * (2.0 / 3.0 - 0.5)));
    float4 rgbB = rgbA * 0.5 + 0.25 * (uTex.Sample(s0, vUV + dir * -0.5)
                                     + uTex.Sample(s0, vUV + dir *  0.5));
    float lB = fxLuma(rgbB.rgb);
    return (lB < lMin || lB > lMax) ? rgbA : rgbB;
}
)";
static const char kFxaaCopyPS[] = R"(// scratch→原RT拷回
Texture2D uTex : register(t0);
SamplerState s0 : register(s0);
float4 PSMain(float4 pos : SV_Position, float2 vUV : TEXCOORD0) : SV_Target0 {
    // 附录A#0裁定: 全屏blit类内嵌VS(GL直通语义)在D3D坐标系下垂直翻转
    // → 采样坐标局部修正(与kFxaaPS同源修正; 两pass修正一致=往返还原,
    //   FXAA滤波核上下对称, 数学上与GL逐像素一致)
    vUV = float2(vUV.x, 1.0 - vUV.y);
    return uTex.Sample(s0, vUV);
}
)";

// #2343: 查看器面板AA(2x/4x) — beh17静态mesh域超采样离屏 → box平均回合成
// (旧GL gpuscene "渲染ss倍后box下采样"语义迁移; 全屏VS复用kFxaaVS)
static const char kBoxPS[] = R"(// N² tap box平均(整数倍率精确落在texel中心=纯box filter; uN=2/4)
// 全屏VS复用kFxaaVS(GL直通语义vUV) → PS采样坐标同源翻转修正(与kFxaaPS/kFxaaCopyPS一致)
Texture2D uTex : register(t0);
SamplerState s1 : register(s1);   // point+clamp (bindings kSmpPointClamp)
cbuffer BoxResolveParams : register(b1) { int uN; int _p0; float2 uSrcSize; };
float4 PSMain(float4 pos : SV_Position, float2 vUV : TEXCOORD0) : SV_Target0 {
    vUV = float2(vUV.x, 1.0 - vUV.y);
    float2 c = vUV * uSrcSize;                      // 目的像素中心在源纹理的连续px坐标
    float h = (float(uN) - 1.0) * 0.5;
    float4 acc = float4(0.0, 0.0, 0.0, 0.0);
    for (int y = 0; y < uN; y++) {
        for (int x = 0; x < uN; x++) {
            float2 tapPx = c + float2(float(x) - h, float(y) - h);
            acc += uTex.SampleLevel(s1, tapPx / uSrcSize, 0);
        }
    }
    return acc / float(uN * uN);
}
)";
// box resolve cbuffer CPU镜像 (16B)
struct BoxResolveCB { int uN; int p0; float uSrcSize[2]; };

// #2343 内嵌程序族(fxaa三段+box)后台编译kick — #2228/#10138标准模式:
// 主线程帧循环运行期cache-miss被编译闸门直接拒绝(须走后台), 同步编译在
// render路径=编译失败+每帧重试刷屏双坑。后台线程纯D3DCompile产blob
// (+磁盘缓存落盘), mainThreadPost回主线程Create*Shader换装(#2217铁律:
// 设备对象创建与Present串行)。每进程kick一次(幂等防刷屏); 缓存命中时
// 调用方同步路径立即生效, kick仅新键/清缓存场景自愈。
static std::atomic<bool> s_embedProgInflight{false};
static void kickBgCompileEmbeddedProgs() {
    // inflight守卫(非单次): 档位切换RT重建/adopt意外失败后可再次自愈;
    // 重复kick走磁盘缓存HIT=零编译成本, 调用方程序就位后自然不再kick
    bool idle = false;
    if (!s_embedProgInflight.compare_exchange_strong(idle, true)) return;
    std::thread([] {
        dx11ApplyBgCompilePriority();   // (#11678后续令) bg编译线程降优先级
        ID3DBlob* vsB = nullptr;   // kFxaaVS全屏大三角(box resolve复用同源)
        ID3DBlob* fxB = nullptr;   // kFxaaPS
        ID3DBlob* cpB = nullptr;   // kFxaaCopyPS
        ID3DBlob* bxB = nullptr;   // kBoxPS
        int nOk = 0, nAll = 0;
        auto tryC = [&](const char* src, const char* entry, const char* target,
                        ID3DBlob** out) {
            nAll++;
            if (dx11CompileShaderEx(src, entry, target, 0, out) && *out) nOk++;
            else *out = nullptr;
        };
        tryC(kFxaaVS, "VSMain", "vs_5_0", &vsB);
        tryC(kFxaaPS, "PSMain", "ps_5_0", &fxB);
        tryC(kFxaaCopyPS, "PSMain", "ps_5_0", &cpB);
        tryC(kBoxPS, "PSMain", "ps_5_0", &bxB);
        if (nOk < nAll)
            dbgPrint("[particles] #2343 内嵌fxaa/box编译: %d/%d失败: %s\n",
                     nAll - nOk, nAll, dx11LastShaderError());
        fcc::mainThreadPost([vsB, fxB, cpB, bxB] {
            if (particles::g_particleSystem) {
                particles::g_particleSystem->adoptEmbeddedProgs(vsB, fxB, cpB, bxB);
            } else {
                if (vsB) vsB->Release();
                if (fxB) fxB->Release();
                if (cpB) cpB->Release();
                if (bxB) bxB->Release();
            }
            s_embedProgInflight.store(false);   // adopt完成后才放行下次kick
        });
    }).detach();
}

// F4 赋值辅助(避免聚合初始化的版本差异)
static dxb::F4 mkF4(float x, float y, float z, float w) {
    dxb::F4 v; v.x = x; v.y = y; v.z = z; v.w = w;
    return v;
}
} // namespace

// ----------------------------------------------------------------------------
// dxb::compileFlagsFor — 编译flag裁定单一实现(bindings.h「§编译flag裁定」;
// dx11.cpp的CS编译路径与本文件渲染域编译路径共同消费)
// ----------------------------------------------------------------------------
namespace dxb {
uint32_t compileFlagsFor(const char* hlslRelPath) {
    if (!hlslRelPath) return 0;
    // d3dcompiler_47 优化器内部bug/非确定性栈溢出的shader必须跳过优化
    // (cs_physics.hlsl旧单体已退役#2587, 其SKIP裁定随之移除)
    if (strcmp(hlslRelPath, "hlsl/particle/fs_particle.hlsl") == 0 ||
        strcmp(hlslRelPath, "hlsl/particle/fs_particle_mesh.hlsl") == 0)
        return 0x4;   // D3DCOMPILE_SKIP_OPTIMIZATION
    // (#2595拆分§5.1→#2596 Phase4 O1复测裁定) 物理9单元: 8单元全优化放开
    // (o1_retest 2026-11-06矩阵: pre6.2s/bird11.9s/insect0.3s/mid1.7s/vol0.1s/
    // fw5.6s/light0.05s/post0.5s全过, 产物-28%~-55%);
    // **fish独保SKIP** — 优化器深递归栈溢出64MB栈下仍崩(rc=0x80000001,
    // SKIP路径25s/1188KB稳定), d3dcompiler_47非确定缺陷单元
    if (strcmp(hlslRelPath, "hlsl/particle/cs_phys_fish.hlsl") == 0)
        return 0x4;   // D3DCOMPILE_SKIP_OPTIMIZATION
    // (#2597 B2裁定) PS宿主6单元全保SKIP — fxc实测OPT全触发#2162优化器
    // internal error(b2_fxc 2026-11-06矩阵: SKIP全绿0.16-1.65s/19-98KB,
    // OPT 6/6崩0x80004005; 非巨函数而是fs_particle_mesh特定代码模式,
    // 拆分不消解) — 与uber现状同flag零回退; VS宿主6单元全优化全绿
    // (0.82-1.99s, 35-56KB=折叠生效)。
    // ⚠前缀恰22字符: n=23时strncmp第23字节比'\0' vs 'f'永不等→SKIP
    // 静默失效(gen实测6宿主全走OPT崩"argument pulled into unrelated
    // predicate"), 切勿改回23!
    if (strncmp(hlslRelPath, "hlsl/particle/fs_mesh_", 22) == 0)
        return 0x4;   // D3DCOMPILE_SKIP_OPTIMIZATION
    return 0;         // 其余全部默认(全优化)
}
} // namespace dxb

// ============================================================================
// GPUResources E域渲染资源生命周期
// ============================================================================
void ParticleSystem::GPUResources::releaseRenderState() {
    // 渲染域VS/PS(热重载/懒编译产物)
    SAFE_RELEASE(renderVS);   SAFE_RELEASE(renderPS);
    SAFE_RELEASE(meshVS);     SAFE_RELEASE(meshPS);
    for (int i = 0; i < kMaxParticleTypes; i++) {   // #2597 B2: per-type宿主
        SAFE_RELEASE(meshVSByType[i]);
        SAFE_RELEASE(meshPSByType[i]);
    }
    SAFE_RELEASE(rainVS);     SAFE_RELEASE(rainPS);
    SAFE_RELEASE(rainbowPS);  // #2622独立彩虹(VS共用rainVS)
    SAFE_RELEASE(rippleDropVS);   SAFE_RELEASE(rippleDropPS);
    SAFE_RELEASE(rippleUpdateVS); SAFE_RELEASE(rippleUpdatePS);
    SAFE_RELEASE(rippleRenderVS); SAFE_RELEASE(rippleRenderPS);
    // (#2904) 镜头水滴5-pass族+GPU资源(池/counter/wetMask/微滴折射图)
    SAFE_RELEASE(csLensDecay);   SAFE_RELEASE(csLensSim);
    SAFE_RELEASE(lensQuadVS);    SAFE_RELEASE(lensQuadPS);
    SAFE_RELEASE(lensTrailPS);   SAFE_RELEASE(lensLayerPS);
    SAFE_RELEASE(lensPool);      SAFE_RELEASE(lensPoolUav);
    SAFE_RELEASE(lensPoolSrv);   SAFE_RELEASE(lensCounter);
    SAFE_RELEASE(lensCounterUav); SAFE_RELEASE(lensCounterSrv);
    SAFE_RELEASE(lensWetTex);    SAFE_RELEASE(lensWetUav);
    SAFE_RELEASE(lensWetRtv);    SAFE_RELEASE(lensWetSrv);
    lensWetW = lensWetH = 0;
    SAFE_RELEASE(lensMicroTex);  SAFE_RELEASE(lensMicroSrv);
    // 渲染域cbuffer
    SAFE_RELEASE(cbBbVS); SAFE_RELEASE(cbBbFS);
    SAFE_RELEASE(cbMeshVS); SAFE_RELEASE(cbMeshFS);
    SAFE_RELEASE(cbRain);
    SAFE_RELEASE(cbRainbow);   // #2622独立彩虹
    SAFE_RELEASE(cbLensSim); SAFE_RELEASE(cbLensRender);   // #2904镜头水滴
    SAFE_RELEASE(cbRippleDrop); SAFE_RELEASE(cbRippleUpdate);
    SAFE_RELEASE(cbRippleRender); SAFE_RELEASE(cbFxaa);
    SAFE_RELEASE(cbBox);   // #2343: 查看器AA box resolve
    // 固定功能状态对象
    SAFE_RELEASE(rsCullNone);
    SAFE_RELEASE(bsOverPremult); SAFE_RELEASE(bsAdditive); SAFE_RELEASE(bsGlowAdd); SAFE_RELEASE(bsNone);
    SAFE_RELEASE(dsTestLequalNoWrite); SAFE_RELEASE(dsTestLequalWrite);
    SAFE_RELEASE(dsTestOffNoWrite); SAFE_RELEASE(dsTestOffWrite);
    // FXAA
    SAFE_RELEASE(fxaaVS); SAFE_RELEASE(fxaaPS); SAFE_RELEASE(fxaaCopyPS);
    SAFE_RELEASE(fxaaTex); SAFE_RELEASE(fxaaRtv); SAFE_RELEASE(fxaaSrv);
    fxaaW = fxaaH = 0;
    fxaaBroken = false;   // 对象已释放, 重试有意义
    // #2343: 查看器AA超采样 — box程序族(尺寸无关)+RT族(尺寸绑定)
    SAFE_RELEASE(boxVS); SAFE_RELEASE(boxPS); SAFE_RELEASE(cbBox);
    releaseSupersampleRT();
    // 流光点光能量RT族(尺寸绑定)+resolve程序族(尺寸无关)
    SAFE_RELEASE(lightPS); SAFE_RELEASE(lightSpotPS);
    SAFE_RELEASE(lightResolveVS); SAFE_RELEASE(cbLight);
    releaseLightRT();
    // 水波sim乒乓
    for (int i = 0; i < 2; i++) {
        SAFE_RELEASE(rippleTexD[i]);
        SAFE_RELEASE(rippleRtv[i]);
        SAFE_RELEASE(rippleSrv[i]);
    }
    // #2566 模型方向光阴影
    SAFE_RELEASE(modelShadowTex); SAFE_RELEASE(modelShadowDsv);
    SAFE_RELEASE(modelShadowSrv); SAFE_RELEASE(rsShadowCull);
    // 诊断staging
    SAFE_RELEASE(diagStaging);
    diagStagingBytes = 0;
    renderStateReady = false;
    // 注: 桥接SRV(extAtlasSrv/extCollisionSrv/extPerlinNormalSrv/
    // extRippleHfPhySrv)非本结构所有 — releaseAll只置null不Release。
}

// #2566 模型方向光阴影深度图幂等懒建 — 1024² R32_TYPELESS(D32)+SRV(R32F)
// + 正面剔除光栅态(收端自阴影减acne)。仅在模型在场且shadowOn时被调用。
bool ParticleSystem::GPUResources::ensureModelShadow() {
    if (modelShadowDsv && modelShadowSrv) return true;
    if (!g_dx11.device) return false;
    SAFE_RELEASE(modelShadowTex);
    SAFE_RELEASE(modelShadowDsv);
    SAFE_RELEASE(modelShadowSrv);
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = td.Height = 1024;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R32_TYPELESS;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr, &modelShadowTex)) ||
        !modelShadowTex)
        return false;
    D3D11_DEPTH_STENCIL_VIEW_DESC dd = {};
    dd.Format = DXGI_FORMAT_D32_FLOAT;
    dd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
    g_dx11.device->CreateDepthStencilView(modelShadowTex, &dd, &modelShadowDsv);
    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = DXGI_FORMAT_R32_FLOAT;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MostDetailedMip = 0;
    sd.Texture2D.MipLevels = 1;
    g_dx11.device->CreateShaderResourceView(modelShadowTex, &sd, &modelShadowSrv);
    if (!modelShadowDsv || !modelShadowSrv) return false;
    if (!rsShadowCull) {
        // 正面剔除(深度pass画背面) — 封闭模型收端acne减半; 模型域全双面
        // (rsCullNone语义)由caster沿用cullFront不致漏光(背面仍入深度图)
        D3D11_RASTERIZER_DESC rd = {};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_FRONT;
        rd.FrontCounterClockwise = TRUE;   // 与主链路CCW=正面一致
        rd.DepthClipEnable = TRUE;
        g_dx11.device->CreateRasterizerState(&rd, &rsShadowCull);
    }
    return rsShadowCull != nullptr;
}

// ============================================================================
// DX11域纹理桥挂载(F/integration调用; 桥接SRV非本系统所有, 不Release前值)
// ============================================================================
void ParticleSystem::setAtlasSrvDX(ID3D11ShaderResourceView* srv) {
    if (!gpu_) return;
    gpu_->extAtlasSrv = srv;
}
void ParticleSystem::setCollisionSrvDX(ID3D11ShaderResourceView* srv) {
    if (!gpu_) return;
    gpu_->extCollisionSrv = srv;
}
void ParticleSystem::setPerlinNormalSrvDX(ID3D11ShaderResourceView* srv) {
    if (!gpu_) return;
    gpu_->extPerlinNormalSrv = srv;
}

// ============================================================================
// 渲染域状态惰性创建 — cb+固定功能状态对象(帧首幂等; GL渲染状态序列的DX镜像)
// ============================================================================
void ParticleSystem::ensureRenderStateDX() {
    if (!gpu_ || !g_dx11.device) return;
    if (gpu_->renderStateReady) return;
    // 渲染域cbuffer(结构=bindings.h §2C-E, 反射实测布局)
    gpu_->cbBbVS = createCb(sizeof(dxb::ParticleBBVSParams));
    gpu_->cbBbFS = createCb(sizeof(dxb::ParticleBBFSParams));
    gpu_->cbMeshVS = createCb(sizeof(dxb::ParticleMeshVSParams));
    gpu_->cbMeshFS = createCb(sizeof(dxb::ParticleMeshFSParams));
    gpu_->cbRain = createCb(sizeof(dxb::FullscreenRainParams));
    gpu_->cbRainbow = createCb(sizeof(dxb::RainbowParams));   // #2622独立彩虹
    gpu_->cbLensSim = createCb(sizeof(dxb::LensDropSimParams));     // #2904 CS b0
    gpu_->cbLensRender = createCb(sizeof(dxb::LensDropRenderParams)); // #2904渲染b1
    gpu_->cbRippleDrop = createCb(sizeof(dxb::RippleDropParams));
    gpu_->cbRippleUpdate = createCb(sizeof(dxb::RippleUpdateParams));
    gpu_->cbRippleRender = createCb(sizeof(dxb::RippleRenderParams));
    gpu_->cbFxaa = createCb(sizeof(dxb::FxaaParams));
    // #2343: cbBox归超采样域(ensureSupersampleRT创建/releaseSupersampleRT释放)
    // 光栅化: glDisable(GL_CULL_FACE) → CULL_NONE。
    // ⚠FrontCounterClockwise必须=TRUE: D3D11绕序判定在NDC(y向上)语义下进行,
    // 视口Y翻转(Yp=(1-Yndc)*H/2)不反转绕序语义 → vs_particle_mesh输出XY直通
    // GL clip的GL-CCW三角形在D3D仍判CCW → TRUE(CCW=正面)与GL gl_FrontFacing
    // 逐三角形等价。实证(P7/P8探针, #2159): FALSE下体积壳97%像素判背面→
    // fs_particle_mesh L1782 `体积类型&&!front→discard`整体灭灯(烟雾/云雾
    // /火焰mesh隐形); VS clip.y取反(绕序翻转)后front 3%→97%翻转, 机理闭环。
    // ⚠TRUE时雨/水花双面alpha(L1793-1796)与体积壳面向语义才与GL一致;
    // bb pass(fs_particle.hlsl)不消费SV_IsFrontFace不受影响。
    {
        D3D11_RASTERIZER_DESC rd = {};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.FrontCounterClockwise = TRUE;   // #2159 复审重编(绕序语义链详见上方注释)
        rd.DepthClipEnable = TRUE;
        g_dx11.device->CreateRasterizerState(&rd, &gpu_->rsCullNone);
    }
    // 混合: GL(ONE, ONE_MINUS_SRC_ALPHA)预乘over — RGB与A同式, MRT两槽同态
    {
        D3D11_BLEND_DESC bd = {};
        bd.IndependentBlendEnable = FALSE;
        for (int i = 0; i < 2; i++) {
            bd.RenderTarget[i].BlendEnable = TRUE;
            bd.RenderTarget[i].SrcBlend = D3D11_BLEND_ONE;
            bd.RenderTarget[i].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
            bd.RenderTarget[i].BlendOp = D3D11_BLEND_OP_ADD;
            bd.RenderTarget[i].SrcBlendAlpha = D3D11_BLEND_ONE;
            bd.RenderTarget[i].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
            bd.RenderTarget[i].BlendOpAlpha = D3D11_BLEND_OP_ADD;
            bd.RenderTarget[i].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        }
        g_dx11.device->CreateBlendState(&bd, &gpu_->bsOverPremult);
        // GL(SRC_ALPHA, ONE) additive(流光/烟花发光) — RGB与A同式
        D3D11_BLEND_DESC ba = bd;
        for (int i = 0; i < 2; i++) {
            ba.RenderTarget[i].SrcBlend = D3D11_BLEND_SRC_ALPHA;
            ba.RenderTarget[i].DestBlend = D3D11_BLEND_ONE;
            ba.RenderTarget[i].SrcBlendAlpha = D3D11_BLEND_SRC_ALPHA;
            ba.RenderTarget[i].DestBlendAlpha = D3D11_BLEND_ONE;
        }
        g_dx11.device->CreateBlendState(&ba, &gpu_->bsAdditive);
        // 光晕glow加色: RGB=(SRC_ALPHA,ONE)只加亮, alpha=(ZERO,ONE)不回写 —
        // 粒子RT合成(ONE,INV_SRC_ALPHA)按RT alpha遮背景, halo若抬alpha
        // 则(1-a)遮蔽背景=暗块(#10188); alpha零回写=光晕纯加光永不压暗
        D3D11_BLEND_DESC bg2 = bd;
        for (int i = 0; i < 2; i++) {
            bg2.RenderTarget[i].SrcBlend = D3D11_BLEND_SRC_ALPHA;
            bg2.RenderTarget[i].DestBlend = D3D11_BLEND_ONE;
            bg2.RenderTarget[i].SrcBlendAlpha = D3D11_BLEND_ZERO;
            bg2.RenderTarget[i].DestBlendAlpha = D3D11_BLEND_ONE;
        }
        g_dx11.device->CreateBlendState(&bg2, &gpu_->bsGlowAdd);
        // 流光点光能量RT累加: RGB与A均(ONE,ONE)线性直加 — FS输出已是
        // 最终增量(光色·e, e), 8bit饱和在1.0自然截断(能量域deferred)
        D3D11_BLEND_DESC be = bd;
        for (int i = 0; i < 2; i++) {
            be.RenderTarget[i].SrcBlend = D3D11_BLEND_ONE;
            be.RenderTarget[i].DestBlend = D3D11_BLEND_ONE;
            be.RenderTarget[i].SrcBlendAlpha = D3D11_BLEND_ONE;
            be.RenderTarget[i].DestBlendAlpha = D3D11_BLEND_ONE;
        }
        g_dx11.device->CreateBlendState(&be, &gpu_->bsEnergyAdd);
        // #2420 点光resolve改ping-pong absolute(bsNone直写): 旧乘法blend
        // (bsLightMul/Sub/Add) src写unorm RT被clamp≤1上限×2, 夜景(暗化
        // ~10%)照不亮且comp顶饱和min(g,1)=(1,1,1)光色全灭 — 已废弃
        // glDisable(GL_BLEND)
        D3D11_BLEND_DESC bn = {};
        bn.IndependentBlendEnable = FALSE;
        for (int i = 0; i < 2; i++)
            bn.RenderTarget[i].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        g_dx11.device->CreateBlendState(&bn, &gpu_->bsNone);
    }
    // 深度: LEQUAL测试+按pass写开关(鱼/纸片/不透明/雹子pass族)
    {
        D3D11_DEPTH_STENCIL_DESC dd = {};
        dd.DepthEnable = TRUE;
        dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;   // 透明粒子不写深度仅测试
        dd.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
        dd.StencilEnable = FALSE;
        g_dx11.device->CreateDepthStencilState(&dd, &gpu_->dsTestLequalNoWrite);
        dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
        g_dx11.device->CreateDepthStencilState(&dd, &gpu_->dsTestLequalWrite);
        dd.DepthEnable = FALSE;
        dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
        g_dx11.device->CreateDepthStencilState(&dd, &gpu_->dsTestOffNoWrite);
        dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;    // 雹子passB: 不测但写深
        g_dx11.device->CreateDepthStencilState(&dd, &gpu_->dsTestOffWrite);
    }
    if (!gpu_->cbBbVS || !gpu_->cbBbFS || !gpu_->cbMeshVS || !gpu_->cbMeshFS ||
        !gpu_->cbRain || !gpu_->cbRainbow || !gpu_->cbRippleDrop ||
        !gpu_->cbRippleUpdate ||
        !gpu_->cbRippleRender || !gpu_->cbFxaa || !gpu_->rsCullNone ||
        !gpu_->bsOverPremult || !gpu_->bsAdditive || !gpu_->bsGlowAdd ||
        !gpu_->bsEnergyAdd || !gpu_->bsNone ||
        !gpu_->dsTestLequalNoWrite || !gpu_->dsTestLequalWrite ||
        !gpu_->dsTestOffNoWrite || !gpu_->dsTestOffWrite) {
        dbgPrint("[particles] render state: 创建失败(cb/状态对象不完整)\n");
        gpu_->releaseRenderState();   // 部分产物回收, 下帧重试
        return;
    }
    gpu_->renderStateReady = true;
}

// ============================================================================
// 渲染域VS/PS懒编译(域选择kDom*; 失败熔断renderProgFailCnt_≥3,
// adoptReloadProgs成功复位) — GL renderProgram/rainProgram懒加载的DX等价
// ============================================================================
// #2482 渲染域程序族(bb/mesh/rain)后台编译kick — #2228/#10138标准模式
// (与#2343 kickBgCompileEmbeddedProgs同构): 运行期主线程cache-miss被编译
// 闸门直接拒绝(如shader源码修改后磁盘缓存失效)→懒编译失败+熔断≥3后
// 永不重试→mesh/bb粒子永久隐形(#2481实测MESH PIPELINE BROKEN vs=0 ps=0,
// 仅热重载偶发恢复)。修复: 失败即kick后台线程纯D3DCompile产blob+落盘,
// mainThreadPost回主线程对主/FS双系统adoptRenderProgs换装(#2217铁律:
// 设备对象创建与Present串行)+熔断复位。inflight守卫幂等; 全六blob齐备
// 才复位熔断(源码真错保持熔断, 热重载链负责报错/恢复)。
static std::atomic<bool> s_renderProgKickInflight{false};
static void kickBgCompileRenderProgs() {
    bool idle = false;
    if (!s_renderProgKickInflight.compare_exchange_strong(idle, true)) return;
    std::thread([] {
        dx11ApplyBgCompilePriority();   // (#11678后续令) bg编译线程降优先级
        static const char* kVsRel[3] = {
            "hlsl/particle/vs_particle.hlsl",
            "hlsl/particle/vs_particle_mesh.hlsl",
            "hlsl/particle/vs_fullscreen_rain.hlsl",
        };
        static const char* kFsRel[3] = {
            "hlsl/particle/fs_particle.hlsl",
            "hlsl/particle/fs_particle_mesh.hlsl",
            "hlsl/particle/fs_fullscreen_rain.hlsl",
        };
        ID3DBlob* b[6] = {};
        int nOk = 0;
        for (int i = 0; i < 3; i++) {
            if (compileVSBlobFrom(kVsRel[i], &b[i * 2])) nOk++;
            if (compilePSBlobFrom(kFsRel[i], &b[i * 2 + 1])) nOk++;
        }
        if (nOk < 6)
            dbgPrint("[particles] #2482 渲染程序后台编译: %d/6失败: %s\n",
                     6 - nOk, dx11LastShaderError());
        fcc::mainThreadPost([b] {
            void* pv[6];
            for (int i = 0; i < 6; i++) pv[i] = b[i];
            if (particles::g_particleSystem)
                particles::g_particleSystem->adoptRenderProgs(pv);
            if (particles::g_particleSystemFS)
                particles::g_particleSystemFS->adoptRenderProgs(pv);
            for (int i = 0; i < 6; i++)
                if (b[i]) b[i]->Release();
            s_renderProgKickInflight.store(false);   // adopt完成后才放行下次kick
        });
    }).detach();
}
void ParticleSystem::adoptRenderProgs(void* blobs[6]) {
    if (!gpu_ || !g_dx11.device || !blobs) return;
    struct Pair {
        ID3D11VertexShader** vs;
        ID3D11PixelShader** ps;
    };
    Pair pairs[3] = {
        {&gpu_->renderVS, &gpu_->renderPS},
        {&gpu_->meshVS, &gpu_->meshPS},
        {&gpu_->rainVS, &gpu_->rainPS},
    };
    bool allOk = true;
    for (int i = 0; i < 3; i++) {
        auto* vsB = static_cast<ID3DBlob*>(blobs[i * 2]);
        auto* psB = static_cast<ID3DBlob*>(blobs[i * 2 + 1]);
        if (!vsB || !psB) {   // 后台编译失败槽: 保持现状(熔断防刷屏)
            allOk = false;
            continue;
        }
        // 仅补空槽(已有程序=reload链管辖, 不覆盖撕裂在用对象)
        if (!*pairs[i].vs)
            g_dx11.device->CreateVertexShader(vsB->GetBufferPointer(),
                                              vsB->GetBufferSize(), nullptr,
                                              pairs[i].vs);
        if (!*pairs[i].ps)
            g_dx11.device->CreatePixelShader(psB->GetBufferPointer(),
                                             psB->GetBufferSize(), nullptr,
                                             pairs[i].ps);
    }
    if (allOk)
        renderProgFailCnt_ = 0;   // 自愈成功: 解除熔断, 懒编译恢复常规路径
}
void ParticleSystem::ensureRenderProgramsDX(int domain) {
    if (!gpu_ || !g_dx11.device) return;
    if (renderProgFailCnt_ >= 3) return;   // 熔断: 后台kick自愈中(adopt复位)
    ensureRenderStateDX();
    struct Pair { const char* vsRel; const char* fsRel;
                  ID3D11VertexShader** vs; ID3D11PixelShader** ps; };
    Pair pairs[3] = {
        {"hlsl/particle/vs_particle.hlsl", "hlsl/particle/fs_particle.hlsl",
         &gpu_->renderVS, &gpu_->renderPS},
        {"hlsl/particle/vs_particle_mesh.hlsl", "hlsl/particle/fs_particle_mesh.hlsl",
         &gpu_->meshVS, &gpu_->meshPS},
        {"hlsl/particle/vs_fullscreen_rain.hlsl", "hlsl/particle/fs_fullscreen_rain.hlsl",
         &gpu_->rainVS, &gpu_->rainPS},
    };
    // domain是1基域号(kDomRender=1..kDomRain=3), pairs表下标0基(0=bb,1=mesh,2=rain)
    // → 区间[domain-1, domain); kDomAll(0)编译全表[0,3)。
    // (修复前from=domain越界: kDomRain读pairs[3]未初始化栈内存→*p.vs空指针崩溃
    //  (E2E run27雨emitters.add即崩0xC0000005实锤); kDomRender误编mesh对/
    //  kDomMesh误编rain对 → renderVS冷启动永不编译=bb族(火/闪电/烟花/流光)不可见)
    const int from = (domain == kDomAll) ? 0 : domain - 1;
    const int to = (domain == kDomAll) ? 3 : domain;
    for (int i = from; i < to; i++) {
        Pair& p = pairs[i];
        if (*p.vs && *p.ps) continue;                        // 已编
        if (!compileVSFrom(p.vsRel, p.vs) || !compilePSFrom(p.fsRel, p.ps)) {
            dbgPrint("[particles] render program build FAILED (%s): %s\n",
                     p.vsRel, dx11LastShaderError());
            if (*p.vs) { (*p.vs)->Release(); *p.vs = nullptr; }
            if (*p.ps) { (*p.ps)->Release(); *p.ps = nullptr; }
            ++renderProgFailCnt_;
            kickBgCompileRenderProgs();   // #2482: 后台编译自愈(拒绝≠永久熔断)
            return;
        }
        dbgPrint("[particles] render program lazy build OK: %s\n", p.vsRel);
    }
}

// #2597 B2: 宿主渲染开关(回滚通道) — FCC_MESH_HOST=0恒uber(不bind不编译);
// 默认开。金标准像素diff双链对照=本开关(宿主=常量折叠, 与uber逐位等价)。
static bool meshHostOn() {
    static const bool on = [] {
        const char* e = getenv("FCC_MESH_HOST");
        return !(e && e[0] == '0');
    }();
    return on;
}

// #2597 B2: per-type mesh宿主懒编译 — 专批首用即编(vs_mesh_X/fs_mesh_X,
// 单源特化恒全量; 失败置null=draw回退uber不阻断渲染)
void ParticleSystem::ensureMeshHostDX(int type) {
    if (!gpu_ || !g_dx11.device) return;
    if (type < 0 || type >= kMaxParticleTypes) return;
    if (gpu_->meshVSByType[type] && gpu_->meshPSByType[type]) return;   // 已编
    if (hostKickBg_) return;   // 后台已kick本类型未就绪: 等adopt换装(防每帧重试主线程被#2228拒)
    struct HostName { int type; const char* name; };
    static const HostName kHosts[] = {
        {3, "paper"}, {5, "bird"}, {6, "fish"},
        {8, "snow"}, {12, "smoke"}, {16, "insect"},
    };
    const char* name = nullptr;
    for (auto& h : kHosts)
        if (h.type == type) { name = h.name; break; }
    if (!name) return;   // 非宿主域(残余mega类型)
    char vrel[64], frel[64];
    snprintf(vrel, sizeof(vrel), "hlsl/particle/vs_mesh_%s.hlsl", name);
    snprintf(frel, sizeof(frel), "hlsl/particle/fs_mesh_%s.hlsl", name);
    if (!compileVSFrom(vrel, &gpu_->meshVSByType[type]) ||
        !compilePSFrom(frel, &gpu_->meshPSByType[type])) {
        dbgPrint("[particles] mesh host build FAILED (%s): %s — 回退uber+后台自愈\n",
                 vrel, dx11LastShaderError());
        if (gpu_->meshVSByType[type]) { gpu_->meshVSByType[type]->Release(); gpu_->meshVSByType[type] = nullptr; }
        if (gpu_->meshPSByType[type]) { gpu_->meshPSByType[type]->Release(); gpu_->meshPSByType[type] = nullptr; }
        // #2228闸门: 冷缓存主线程runtime编译被拒 — 走#2260异步全量重建
        // (sig门控幂等), 后台编kDxRsRel全条目(含12宿主)→adopt换装
        // meshVSByType(槽位已挂); 期间本会话回退uber渲染不断流
        reloadProgramsAsync();
        hostKickBg_ = true;   // 提交过后不再每帧重kick(adopt成功即清)
        return;   // 不熔断: uber兜底渲染继续
    }
    dbgPrint("[particles] mesh host lazy build OK: %s\n", vrel);
    hostKickBg_ = false;   // 主线程可编即恢复正常懒编译
}

// 预编译全屏雨shader(--gen-shader-cache等离线场景; D域stub的E接力实现)
void ParticleSystem::ensureRainShader() {
    ensureRenderProgramsDX(kDomRain);
}
// billboard pass渲染程序预编译(离线gen场景无bb类型发射器, render()内
// 懒加载不会触发 → 首跑现场编译; 与ensureRainShader同模式幂等)
void ParticleSystem::ensureRenderProgram() {
    ensureRenderProgramsDX(kDomRender);
}
// 全屏FS雨丝程序(drawFullscreenRain入口幂等)
void ParticleSystem::ensureRainProgram() {
    ensureRenderProgramsDX(kDomRain);
}

// (#2622) 独立全屏彩虹FS程序(VS共用vs_fullscreen_rain大三角; fs_rainbow
// 不进kDom三对族表 — ripple族同款独立懒编译, 幂等; 热重载走reload链5156区)
void ParticleSystem::ensureRainbowProgram() {
    if (gpu_ && gpu_->rainbowPS) return;   // VS共用rainVS(ensureRainProgram域)
    if (!gpu_ || !g_dx11.device) return;
    ensureRenderStateDX();
    if (!gpu_->renderStateReady) return;
    ID3D11PixelShader* ps = nullptr;
    if (compilePSFrom("hlsl/particle/fs_rainbow.hlsl", &ps) && ps) {
        if (gpu_->rainbowPS) gpu_->rainbowPS->Release();
        gpu_->rainbowPS = ps;
    }
}

// ============================================================================
// (#2904) 镜头水滴5-pass程序族+GPU资源 — 3A级重写
// CS×2(cs_lens_decay衰减/cs_lens_sim状态机) + 实例quad(vs_lens_quad)
// + FS×3(fs_lens_quad大滴/fs_lens_trail尾迹/fs_lens_layer微滴层;
// 微滴层VS=rainVS大三角)。池=StructuredBuffer<LensDrop>256×40B
// UAV+SRV双视图; counter=uint[1+256]([0]spawn预算+[1+i]被吞体积);
// wetMask=半分辨率R32G32F(衰减UAV/尾迹RTV+add/微滴SRV三视图);
// 微滴折射图=512²RGBA8(R=高度/GB=折射偏移)C++生成一次。幂等;
// 热重载走dx11.cpp换装槽(cs×2/vs×1/ps×3)。风主量级令(#14754/#14772):
// 平均spawn≤3滴/s, 寿命≤30s, 大雨大滴/小雨细碎。
// ============================================================================
void ParticleSystem::ensureLensDropsProgram() {
    if (gpu_ && gpu_->csLensDecay && gpu_->csLensSim && gpu_->lensQuadVS &&
        gpu_->lensQuadPS && gpu_->lensTrailPS && gpu_->lensLayerPS &&
        gpu_->lensPool && gpu_->lensCounter && gpu_->lensWetTex &&
        gpu_->lensMicroTex)
        return;
    if (!gpu_ || !g_dx11.device) return;
    ensureRenderStateDX();
    if (!gpu_->renderStateReady) return;
    bool ok = true;
    if (!gpu_->csLensDecay &&
        !compileCSFrom("hlsl/particle/cs_lens_decay.hlsl", &gpu_->csLensDecay))
        ok = false;
    if (!gpu_->csLensSim &&
        !compileCSFrom("hlsl/particle/cs_lens_sim.hlsl", &gpu_->csLensSim))
        ok = false;
    if (!gpu_->lensQuadVS &&
        !compileVSFrom("hlsl/particle/vs_lens_quad.hlsl", &gpu_->lensQuadVS))
        ok = false;
    if (!gpu_->lensQuadPS &&
        !compilePSFrom("hlsl/particle/fs_lens_quad.hlsl", &gpu_->lensQuadPS))
        ok = false;
    if (!gpu_->lensTrailPS &&
        !compilePSFrom("hlsl/particle/fs_lens_trail.hlsl", &gpu_->lensTrailPS))
        ok = false;
    if (!gpu_->lensLayerPS &&
        !compilePSFrom("hlsl/particle/fs_lens_layer.hlsl", &gpu_->lensLayerPS))
        ok = false;
    if (ok && !gpu_->lensPool) {
        // 对象池: 256×40B(全零=state FREE全空闲), UAV+SRV双视图
        D3D11_BUFFER_DESC bd = {};
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
        bd.ByteWidth = kLensDropMax * 40;
        bd.StructureByteStride = 40;
        bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
        std::vector<unsigned char> zeros(bd.ByteWidth, 0);
        D3D11_SUBRESOURCE_DATA init = {zeros.data(), 0, 0};
        if (SUCCEEDED(g_dx11.device->CreateBuffer(&bd, &init, &gpu_->lensPool))) {
            D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
            ud.Format = DXGI_FORMAT_UNKNOWN;
            ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
            ud.Buffer.FirstElement = 0;
            ud.Buffer.NumElements = kLensDropMax;
            g_dx11.device->CreateUnorderedAccessView(gpu_->lensPool, &ud,
                                                     &gpu_->lensPoolUav);
            D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
            sd.Format = DXGI_FORMAT_UNKNOWN;
            sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
            sd.Buffer.FirstElement = 0;
            sd.Buffer.NumElements = kLensDropMax;
            g_dx11.device->CreateShaderResourceView(gpu_->lensPool, &sd,
                                                    &gpu_->lensPoolSrv);
        }
        // counter: [0]spawn预算 + [1+i]被吞体积(量化1e-8)
        bd.ByteWidth = (1 + kLensDropMax) * 4;
        bd.StructureByteStride = 4;
        if (SUCCEEDED(g_dx11.device->CreateBuffer(&bd, &init,
                                                  &gpu_->lensCounter))) {
            D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
            ud.Format = DXGI_FORMAT_UNKNOWN;
            ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
            ud.Buffer.FirstElement = 0;
            ud.Buffer.NumElements = 1 + kLensDropMax;
            g_dx11.device->CreateUnorderedAccessView(gpu_->lensCounter, &ud,
                                                     &gpu_->lensCounterUav);
            D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
            sd.Format = DXGI_FORMAT_UNKNOWN;
            sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
            sd.Buffer.FirstElement = 0;
            sd.Buffer.NumElements = 1 + kLensDropMax;
            g_dx11.device->CreateShaderResourceView(gpu_->lensCounter, &sd,
                                                    &gpu_->lensCounterSrv);
        }
        if (!gpu_->lensPoolUav || !gpu_->lensPoolSrv || !gpu_->lensCounterUav ||
            !gpu_->lensCounterSrv)
            ok = false;
    }
    if (ok && !gpu_->lensWetTex) {
        // wetMask: 半分辨率R32G32F(R=微滴清除量 G=尾迹水量)三视图
        // (衰减UAV/尾迹RTV+add blend/微滴层SRV) — 尺寸跟随RT在draw时幂等重建
        ok = ensureLensWetMask(gpu_->rtW / 2, gpu_->rtH / 2);
    }
    if (ok && !gpu_->lensMicroTex) {
        // 微滴折射图: 512²RGBA8(R=高度/GB=折射偏移xy×2-1)
        // CPU生成一次: 泊松撒~420微滴(高斯球冠+8%双滴聚合形态),
        // 偏移=径向×(1-h)凸透镜边缘折射(3A wet-lens预烘焙法)
        struct Rng { unsigned s; float operator()() {
            s ^= s << 13; s ^= s >> 17; s ^= s << 5;
            return float(s & 0xFFFFFFu) / 16777216.0f; } };
        Rng rng{12345u};
        const int W = 512, H = 512;
        std::vector<unsigned char> px(W * H * 4, 0);
        for (int n = 0; n < 420; n++) {
            float cx = rng() * W, cy = rng() * H;
            // 微滴半径1.5~5px(纹理域; 平铺后屏幕上=微滴层小水珠)
            float rad = 1.5f + rng() * rng() * 3.5f;
            // 8%双滴: 邻近聚合形态(真实玻璃微滴常呈哑铃/聚合状)
            float c2x = cx, c2y = cy, r2 = rad;
            if (rng() < 0.08f) {
                c2x = cx + (rng() - 0.5f) * rad * 4;
                c2y = cy + (rng() - 0.5f) * rad * 4;
                r2 = rad * (0.55f + 0.45f * rng());
            }
            int x0 = (int)std::max(cx - rad - 2, 0.0f);
            int x1 = (int)std::min(cx + rad + 2, (float)W - 1);
            int y0 = (int)std::max(cy - rad - 2, 0.0f);
            int y1 = (int)std::min(cy + rad + 2, (float)H - 1);
            for (int y = y0; y <= y1; y++) {
                for (int x = x0; x <= x1; x++) {
                    float dx = x + 0.5f - cx, dy = y + 0.5f - cy;
                    float d = std::sqrt(dx * dx + dy * dy) / rad;
                    float h = 0;
                    if (d < 1) h = std::sqrt(std::max(0.0f, 1 - d * d));
                    // 双滴聚合
                    if (r2 > 0) {
                        float ex = x + 0.5f - c2x, ey = y + 0.5f - c2y;
                        float ed = std::sqrt(ex * ex + ey * ey) / r2;
                        if (ed < 1)
                            h = std::max(h, std::sqrt(std::max(0.0f, 1 - ed * ed)) * 0.9f);
                    }
                    if (h <= 0.001f) continue;
                    unsigned char* p = &px[(y * W + x) * 4];
                    // R=高度(高光/遮蔽); GB=折射偏移[-1,1]=径向×(1-h)
                    float inv = 1.0f / std::max(std::sqrt(dx * dx + dy * dy), 0.5f);
                    float off = (1.0f - h) * 0.9f;
                    p[0] = (unsigned char)(std::max((int)p[0], (int)(h * 255.0f)));
                    p[1] = (unsigned char)(std::clamp(dx * inv * off * 127.0f + 127.0f, 0.0f, 255.0f));
                    p[2] = (unsigned char)(std::clamp(dy * inv * off * 127.0f + 127.0f, 0.0f, 255.0f));
                    p[3] = 255;
                }
            }
        }
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = W; td.Height = H;
        td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_IMMUTABLE;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA sd = {px.data(), (UINT)(W * 4), 0};
        if (SUCCEEDED(g_dx11.device->CreateTexture2D(&td, &sd, &gpu_->lensMicroTex))) {
            D3D11_SHADER_RESOURCE_VIEW_DESC sv = {};
            sv.Format = td.Format;
            sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            sv.Texture2D.MostDetailedMip = 0;
            sv.Texture2D.MipLevels = 1;
            g_dx11.device->CreateShaderResourceView(gpu_->lensMicroTex, &sv,
                                                    &gpu_->lensMicroSrv);
        }
        if (!gpu_->lensMicroSrv) ok = false;
    }
    if (!ok) {
        // 失败30s节流(防每帧重试刷屏; 源码修复热重载自动恢复)
        static double s_lastLensFail = -100.0;
        double nowT = platformGetTime();
        if (nowT - s_lastLensFail >= 30.0) {
            s_lastLensFail = nowT;
            dbgPrint("[particles] lens drops program/pool build FAILED: %s\n",
                     dx11LastShaderError());
        }
    }
}

// ============================================================================
// 全屏程序化雨丝 [GL drawFullscreenRain 4619-4787 逐行对应]
// Pass 0(零mesh, 含配套水花); b1=FullscreenRainParams; t33/t34/t35/t39
// ============================================================================
// (#2361) 返回true=本帧实际绘制(FXAA内容门控消费); uScreenSize=RT物理
// 尺寸(gl_FragCoord域 — fs全程像素域计算雨丝形状, RT按档缩放时必须跟随)
// (#2622) 彩虹已剥离至独立drawRainbow/fs_rainbow — 本pass回归纯雨
bool ParticleSystem::drawFullscreenRain(bool testMode) {
    // #2276: 无活跃雨发射器且非验收testMode → 本pass无权威参数可画, 直接早退
    // (掩码位7仍可能来自sticky粒子消亡窗口/lua spawn — queryRainDrawParams零发射器给0强度)
    if (!testMode) {
        bool hasRainEmitter = false;
        for (const auto& e : emitters_) {
            if (e.type == (int)ParticleType::Rain && e.emitRate > 0.0f) {
                hasRainEmitter = true;
                break;
            }
        }
        if (!hasRainEmitter) return false;
    }
    ensureRainProgram();
    if (!gpu_ || !gpu_->rainVS || !gpu_->rainPS || !g_dx11.context) return false;
    auto* ctx = g_dx11.context;
    float inten = 0.0f, fallPx = 500.0f, opac = 1.0f, wF = 0.25f, dens = 0.85f, streak = 0.7f, splash = 0.65f;
    queryRainDrawParams(inten, fallPx, opac, wF, dens, streak, splash);
    if (testMode) {
        inten = 1.0f;
        opac = 1.0f;
        dens = 0.85f;
    }
    dxb::FullscreenRainParams rp = {};   // 全零初值(未用彩虹槽=0, 与GL myUniform1fv全4上传同构)
    rp.uScreenSize[0] = (float)gpu_->rtW;
    rp.uScreenSize[1] = (float)gpu_->rtH;
    rp.uTime = env_.time;
    rp.uIntensity = inten;
    // 全屏雨风 = 全局风等效向量(微风+声浪×标准消费者系数, 与雪雹billboard
    // 受力同源同域) — 雨/雪/雹倾斜方向与量级全链一致 (#2441)。
    // (旧=globalWind tanh合成域: 默认微风下 lean<0.2° 不可见 — 面板风废除
    //  后"雨帘自带倾斜"前提失效, 雨恒直落)
    {
        const float kB = particles::getDefaultBreeze(particles::ParticleType::SnowHail);
        const float kA = particles::getDefaultAirwave(particles::ParticleType::SnowHail);
        // 3D风(#11549): Z=北(深处)分量投影=旧Y字段(世界+Y=上)全角度数值恒等, 直传
        rp.uWind[0] = env_.breezeWindX * kB + env_.airwaveWindX * kA;
        rp.uWind[1] = env_.breezeWindZ * kB + env_.airwaveWindZ * kA;
    }
    // #2902风主令: 雨帘倾斜×0.2折算 — wf1.0=旧默认0.2观感(fs_fullscreen_rain
    // 内wF直接乘风横速/坠速增益, 0~2线性), 不改#2903正在编辑的shader本体
    rp.uWindFactor = wF * 0.2f;
    rp.uFallSpeed = fallPx;
    rp.uOpacity = opac;
    rp.uDensity = dens;
    rp.uStreak = streak;
    // 直接用发射器「水花强度」; 允许0; 禁止回落到0.65
    rp.uSplash = splash;
    rp.uTestMode = testMode ? 1 : 0;
    // (#2622) 彩虹弧收集已剥离至独立drawRainbow — 本pass纯雨丝+水花
    // 非随机模型: 雨丝用自定义色(参考向量); 简易HSL→RGB(与shader hsl2rgb一致)
    {
        float rR = 0.72f, rG = 0.80f, rB = 0.90f;
        int useCustom = 0;
        for (const auto& e : emitters_) {
            if ((int)e.type != 7 || e.emitRate <= 0.0f) continue;
            if (e.textureIndex < 0 || e.colorHue < 0.0f) continue;
            float hue = e.colorHue;
            float sat = e.colorSaturation >= 0.0f ? e.colorSaturation : 0.45f;
            float lit = e.colorLightness >= 0.0f ? e.colorLightness : 0.55f;
            float h = std::fmod(hue, 360.0f) / 360.0f;
            if (h < 0.0f) h += 1.0f;
            float C = (1.0f - std::fabs(2.0f * lit - 1.0f)) * sat;
            float X = C * (1.0f - std::fabs(std::fmod(h * 6.0f, 2.0f) - 1.0f));
            float M = lit - C * 0.5f;
            float rr = 0, gg = 0, bb = 0;
            float H6 = h * 6.0f;
            if (H6 < 1.0f)      { rr = C; gg = X; bb = 0; }
            else if (H6 < 2.0f) { rr = X; gg = C; bb = 0; }
            else if (H6 < 3.0f) { rr = 0; gg = C; bb = X; }
            else if (H6 < 4.0f) { rr = 0; gg = X; bb = C; }
            else if (H6 < 5.0f) { rr = X; gg = 0; bb = C; }
            else                { rr = C; gg = 0; bb = X; }
            float boost = 1.0f + lit * 0.5f;
            rR = (rr + M) * boost; rG = (gg + M) * boost; rB = (bb + M) * boost;
            useCustom = 1;
            break;
        }
        rp.uRainColor[0] = rR;
        rp.uRainColor[1] = rG;
        rp.uRainColor[2] = rB;
        rp.uUseCustomColor = useCustom;
    }
    // 昼夜/天气光照色 (#10077): 雨丝/水花受光, FS 出口相乘
    rp.uWeatherLight[0] = weatherLightR_;
    rp.uWeatherLight[1] = weatherLightG_;
    rp.uWeatherLight[2] = weatherLightB_;
    // 场景背景 → 落地水花真折射; 仅真实上传的场景图启用暗部过滤(纯黑纹理不算)
    rp.uHasScene = (collisionTexture_ && hasSceneBg_) ? 1 : 0;
    // 地面 mask → 落地水花/水波落点
    rp.uUseGroundMask = (groundMaskActive_ && groundMaskTex_) ? 1 : 0;
    // (#2361) mask中心/半径=逻辑屏幕像素域, fs_fullscreen_rain内与RT域
    // gl_FragCoord直接加减(fragToImageUv L82/imageUvToScreenUv L103/
    // screenGlUvToImageUv L126) → ×RT缩放比换算; 角度(cs)不变;
    // maskUvLocal分支全程UV域无感
    const float maskRtS = (float)gpu_->rtW / (float)std::max(screenW_, 1);
    rp.uImgCenter[0] = groundMaskCenterX_ * maskRtS; rp.uImgCenter[1] = groundMaskCenterY_ * maskRtS;
    rp.uImgDisp[0] = groundMaskDispW_ * maskRtS; rp.uImgDisp[1] = groundMaskDispH_ * maskRtS;
    rp.uImgCosSin[0] = groundMaskCosR_; rp.uImgCosSin[1] = groundMaskSinR_;
    // 水面mask → 假水花避让 (DX真水波区域)
    rp.uUseWaterMask = (waterMaskActive_ && waterMaskTex_) ? 1 : 0;
    rp.uWaterCenter[0] = waterMaskCenterX_ * maskRtS; rp.uWaterCenter[1] = waterMaskCenterY_ * maskRtS;
    rp.uWaterDisp[0] = waterMaskDispW_ * maskRtS; rp.uWaterDisp[1] = waterMaskDispH_ * maskRtS;
    rp.uWaterCosSin[0] = waterMaskCosR_; rp.uWaterCosSin[1] = waterMaskSinR_;
    // atmos mask(bindAtmosMaskUniforms→cbuffer字段; bindMaskUvUniforms同源)
    rp.uAtmosMode = atmosMaskMode_;
    rp.uMaskUvLocal = maskUvLocal_ ? 1 : 0;
    rp.uAtmosCenter[0] = atmosMaskCenterX_ * maskRtS; rp.uAtmosCenter[1] = atmosMaskCenterY_ * maskRtS;
    rp.uAtmosDisp[0] = atmosMaskDispW_ * maskRtS; rp.uAtmosDisp[1] = atmosMaskDispH_ * maskRtS;
    rp.uAtmosCosSin[0] = atmosMaskCosR_; rp.uAtmosCosSin[1] = atmosMaskSinR_;
    // mask纹理须在本上下文上传后再绑定(GL 4751 flushMaskTextures同位置)
    flushMaskTextures();
    uploadCb(gpu_->cbRain, &rp, sizeof(rp));
    ctx->VSSetShader(gpu_->rainVS, nullptr, 0);
    ctx->PSSetShader(gpu_->rainPS, nullptr, 0);
    ctx->PSSetConstantBuffers(1, 1, &gpu_->cbRain);   // b1(PS消费; VS无cb)
    ctx->PSSetSamplers(0, dxb::kSamplerCount, gpu_->samplers);
    // PS SRV: t33场景/t35地面mask/t39水面mask/t34 atmos
    ID3D11ShaderResourceView* srv33 =
        collisionTexture_ ? gpu_->extCollisionSrv : nullptr;
    ID3D11ShaderResourceView* srv35 =
        (groundMaskActive_ && groundMaskTex_) ? gpu_->groundMaskSrv : nullptr;
    ID3D11ShaderResourceView* srv39 =
        (waterMaskActive_ && waterMaskTex_) ? gpu_->waterMaskSrv : nullptr;
    ID3D11ShaderResourceView* srv34 =
        (atmosMaskMode_ > 0 && atmosMaskTex_) ? gpu_->atmosMaskSrv : nullptr;
    ctx->PSSetShaderResources(dxb::kTSceneBg, 1, &srv33);
    ctx->PSSetShaderResources(dxb::kTGroundMask, 1, &srv35);
    ctx->PSSetShaderResources(dxb::kTWaterMask, 1, &srv39);
    ctx->PSSetShaderResources(dxb::kTAtmosMask, 1, &srv34);
    // GL myDrawArraysInstanced(GL_TRIANGLES, 0, 3, 1) ≡ Draw(3) — 全屏大三角z=0
    ctx->OMSetBlendState(gpu_->bsOverPremult, nullptr, 0xFFFFFFFF);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->Draw(3, 0);
    return true;
}

// ============================================================================
// (#2622) 独立全屏彩虹 — VS=vs_fullscreen_rain大三角(共用); PS=fs_rainbow;
// b1=RainbowParams; t34=atmos遮蔽. 与雨pass完全解耦(彩虹发射器不置位7,
// 不进雨FS). 返回true=本帧实际绘制(FXAA内容门控消费)
// ============================================================================
// 几何域=显示参考域(归一化): RT→显示为X/Y独立仿射(RT 256x64块量化, kx≠ky),
// RT域正圆会变显示椭圆弧 → 圆心/半径以归一化参数由FS换算到显示像素域,
// 与UI十字参考圆(emitIconScreenPosRad: 圆心=面板ex/ey, 半径=er×max(显示W,H))
// 像素级对齐:
//   弧来源(≤4): 雨「固定位置」mode4 + 流光·彩虹(sv9锁定textureIndex==9)mode4
//   圆心=(0.5+posX/rtW, 0.5+posY/rtH) ≡ 面板(emitPosX, emitPosY) —
//     (UI: posX=(ex-0.5)×scopeW, scopeW=screenW_=RT域, 同源恒等)
//   半径=sizeX/max(rtW,rtH) ≡ er — FS内×max(显示W,H)与十字圆同式
//   弧占比=sizeOverride%/100; 清晰度: 雨=0.5*(1-不透明度), 流光=vfxD;
//   光照系数f(L)=max(0,1-|L-1|); 视角=弧中心方位(v≤0.5经左半圆, v≥0.5经右)
bool ParticleSystem::drawRainbow() {
    ensureRainbowProgram();
    if (!gpu_ || !gpu_->rainVS || !gpu_->rainbowPS || !gpu_->cbRainbow ||
        !g_dx11.context)
        return false;
    // 门控: 无mode4彩虹发射器(雨/流光)→本pass无内容, 早退
    int rbCount = 0;
    {
        float arcs[4][4] = {}, alphas[4] = {}, thetas[4] = {};
        const float rtW = (float)gpu_->rtW;
        const float rtH = (float)gpu_->rtH;
        const float rtMaxDim = (std::max)(rtW, rtH);
        for (const auto& e : emitters_) {
            const bool rbSrc = (e.type == (int)ParticleType::Rain ||
                                (e.type == (int)ParticleType::Spark &&
                                 e.textureIndex == 9));
            if (!rbSrc || e.emitRate <= 0.0f) continue;
            if (e.emitPositionMode != 4 || rbCount >= 4) continue;
            arcs[rbCount][0] = 0.5f + (float)e.posX / rtW;          // =面板ex
            arcs[rbCount][1] = 0.5f + (float)e.posY / rtH;          // =面板ey(y上)
            arcs[rbCount][2] = (std::max)(e.sizeX, 0.0f) / rtMaxDim; // =er
            arcs[rbCount][3] = std::clamp(e.sizeOverride, 0.0f, 100.0f) / 100.0f;
            float lightK = (std::max)(0.0f, 1.0f - std::fabs(e.lightDirStr - 1.0f));
            float aRb = (e.type == (int)ParticleType::Rain)
                            ? 0.5f * (1.0f - std::clamp(e.colorAlpha, 0.0f, 1.0f))
                            : std::clamp(e.vfxD, 0.0f, 1.0f);
            alphas[rbCount] = aRb * lightK;
            float v = std::clamp(e.viewAngle, 0.0f, 1.0f);
            thetas[rbCount] = (v <= 0.5f)
                ? (-1.5707964f - v * 6.2831853f)
                : (1.5707964f - (v - 0.5f) * 6.2831853f);
            rbCount++;
        }
        if (rbCount <= 0) return false;
        dxb::RainbowParams rp = {};   // 全零初值(未用弧槽=0, count门控)
        rp.uScreenSize[0] = rtW;
        rp.uScreenSize[1] = rtH;
        // 显示参考域尺寸 = 光照域仿射比(#2420 setLightDomain每帧推:
        // k=AABB显示px/RTpx, RT量化/cap/降采样拉伸还原)×RT
        rp.uDispSize[0] = (lightScaleX_ > 0.0f) ? lightScaleX_ * rtW : rtW;
        rp.uDispSize[1] = (lightScaleY_ > 0.0f) ? lightScaleY_ * rtH : rtH;
        rp.uAtmosMode = atmosMaskMode_;
        rp.uMaskUvLocal = maskUvLocal_ ? 1 : 0;
        const float maskRtS = rtW / (float)std::max(screenW_, 1);
        rp.uAtmosCenter[0] = atmosMaskCenterX_ * maskRtS;
        rp.uAtmosCenter[1] = atmosMaskCenterY_ * maskRtS;
        rp.uAtmosDisp[0] = atmosMaskDispW_ * maskRtS;
        rp.uAtmosDisp[1] = atmosMaskDispH_ * maskRtS;
        rp.uAtmosCosSin[0] = atmosMaskCosR_;
        rp.uAtmosCosSin[1] = atmosMaskSinR_;
        rp.uRainbowCount = rbCount;
        memcpy(rp.uRainbowArc, arcs, sizeof(arcs));
        memcpy(rp.uRainbowAlpha, alphas, sizeof(alphas));
        memcpy(rp.uRainbowTheta, thetas, sizeof(thetas));
        flushMaskTextures();
        auto* ctx = g_dx11.context;
        uploadCb(gpu_->cbRainbow, &rp, sizeof(rp));
        ctx->VSSetShader(gpu_->rainVS, nullptr, 0);
        ctx->PSSetShader(gpu_->rainbowPS, nullptr, 0);
        ctx->PSSetConstantBuffers(1, 1, &gpu_->cbRainbow);  // b1(PS消费; VS无cb)
        ctx->PSSetSamplers(0, dxb::kSamplerCount, gpu_->samplers);
        ID3D11ShaderResourceView* srv34 =
            (atmosMaskMode_ > 0 && atmosMaskTex_) ? gpu_->atmosMaskSrv : nullptr;
        ctx->PSSetShaderResources(dxb::kTAtmosMask, 1, &srv34);
        ctx->OMSetBlendState(gpu_->bsOverPremult, nullptr, 0xFFFFFFFF);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->Draw(3, 0);   // 全屏大三角
    }
    return true;
}

// (#2904) wetMask半分辨率R32G32F三视图(UAV衰减/RTV尾迹add/SRV微滴层)
// — 尺寸幂等重建(RT尺寸变化时; 重建即清零=镜头"擦干"重淋, 观感无害)
bool ParticleSystem::ensureLensWetMask(int w, int h) {
    if (w <= 0 || h <= 0 || !gpu_ || !g_dx11.device) return false;
    if (gpu_->lensWetTex && gpu_->lensWetW == w && gpu_->lensWetH == h &&
        gpu_->lensWetUav && gpu_->lensWetRtv && gpu_->lensWetSrv)
        return true;
    SAFE_RELEASE(gpu_->lensWetTex);
    SAFE_RELEASE(gpu_->lensWetUav);
    SAFE_RELEASE(gpu_->lensWetRtv);
    SAFE_RELEASE(gpu_->lensWetSrv);
    gpu_->lensWetW = gpu_->lensWetH = 0;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = (UINT)w; td.Height = (UINT)h;
    td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R32G32_FLOAT;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE |
                   D3D11_BIND_UNORDERED_ACCESS;
    if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr, &gpu_->lensWetTex)))
        return false;
    D3D11_RENDER_TARGET_VIEW_DESC rd = {};
    rd.Format = td.Format;
    rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    g_dx11.device->CreateRenderTargetView(gpu_->lensWetTex, &rd, &gpu_->lensWetRtv);
    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = td.Format;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MostDetailedMip = 0;
    sd.Texture2D.MipLevels = 1;
    g_dx11.device->CreateShaderResourceView(gpu_->lensWetTex, &sd, &gpu_->lensWetSrv);
    D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
    ud.Format = td.Format;
    ud.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
    g_dx11.device->CreateUnorderedAccessView(gpu_->lensWetTex, &ud, &gpu_->lensWetUav);
    // 初始清零(静止湿玻璃; ClearRenderTargetView对R32G32F有效)
    if (gpu_->lensWetRtv && g_dx11.context) {
        float zero[4] = {0, 0, 0, 0};
        g_dx11.context->ClearRenderTargetView(gpu_->lensWetRtv, zero);
    }
    gpu_->lensWetW = w;
    gpu_->lensWetH = h;
    return gpu_->lensWetUav && gpu_->lensWetRtv && gpu_->lensWetSrv;
}

// ============================================================================
// (#2904) 镜头水滴5-pass渲染序列(3A级重写) — 全屏雨开启时雨滴溅上
// 「镜头」+滑落。风主量级令: 平均spawn≤3滴/s(泊松预算), 寿命≤30s,
// 大雨大滴/小雨细碎, 滑落姿态受风力风向(轨迹倾斜+风加速度)。
// L1 cs_lens_decay: wetMask衰减/恢复(清除回填∝湿度, 尾迹蒸发)
// L2 cs_lens_sim:   256槽对象池状态机(每线程一滴)
// L3 fs_lens_trail: SLIDE滴尾迹→wetMask RTV(bsAdditive顺序无关+uDt帧率无关)
// L4 fs_lens_layer: 全屏微滴层(预烘焙折射图×3层×(1-清除))+湿痕(rainVS大三角)
// L5 fs_lens_quad:  大滴实例quad(凸透镜折射/色散/球面高光/泪滴形/出生环)
// 画在mesh/bb之后(贴镜头=最顶层), FXAA之前。OM/viewport自保存自恢复。
// 返回true=本帧实际演算+绘制(FXAA内容门控消费)。
// ============================================================================
bool ParticleSystem::drawLensDrops() {
    // 门控: 活跃雨发射器存在且镜头水滴强度>0(雨发射器不存在→强度无权威=不画)
    float lensS = 0.0f;
    int nRain = 0;
    for (const auto& e : emitters_) {
        if (e.type != (int)ParticleType::Rain || e.emitRate <= 0.0f) continue;
        lensS += e.vfxD;
        nRain++;
    }
    if (nRain <= 0 || lensS < 0.005f) return false;
    lensS = std::clamp(lensS / (float)nRain, 0.0f, 1.5f);
    ensureLensDropsProgram();
    if (!gpu_ || !gpu_->csLensDecay || !gpu_->csLensSim || !gpu_->lensQuadVS ||
        !gpu_->lensQuadPS || !gpu_->lensTrailPS || !gpu_->lensLayerPS ||
        !gpu_->lensPoolUav || !gpu_->lensPoolSrv || !gpu_->lensCounterUav ||
        !gpu_->cbLensSim || !gpu_->cbLensRender || !gpu_->lensMicroSrv ||
        !gpu_->rainVS ||   // L4微滴层VS=rainVS大三角(雨开则必在)
        !g_dx11.context)
        return false;
    auto* ctx = g_dx11.context;
    if (!ensureLensWetMask(std::max(gpu_->rtW / 2, 1), std::max(gpu_->rtH / 2, 1)))
        return false;
    if (!gpu_->lensWetUav || !gpu_->lensWetRtv || !gpu_->lensWetSrv) return false;

    // 雨帘权威参数(降雨量) — 与drawFullscreenRain同源; 风=SnowHail标准
    // 消费者系数通道(与雨帘倾斜同域, 滑落轨迹恒与雨帘倾斜一致#2441链)
    float inten = 0.0f, fallPx = 500.0f, opac = 1.0f, wF = 0.25f;
    float dens = 0.85f, streak = 0.7f, splash = 0.65f;
    queryRainDrawParams(inten, fallPx, opac, wF, dens, streak, splash);
    float windX = 0.0f, windZ = 0.0f;
    {
        const float kB = particles::getDefaultBreeze(particles::ParticleType::SnowHail);
        const float kA = particles::getDefaultAirwave(particles::ParticleType::SnowHail);
        windX = env_.breezeWindX * kB + env_.airwaveWindX * kA;
        windZ = env_.breezeWindZ * kB + env_.airwaveWindZ * kA;
    }
    const float lens01 = lensS / 1.5f;
    const float inten01 = std::clamp((inten - 0.35f) / 1.85f, 0.0f, 1.0f);
    const float wind01 = std::clamp(std::sqrt(windX * windX + windZ * windZ) / 3.0f, 0.0f, 1.0f);
    const float dt = std::clamp(env_.deltaTime, 0.0f, 0.05f);

    // 湿度平滑(微滴层渐显渐隐, τ=2.5s): 雨大→满屏细密水珠, 雨小→稀疏
    {
        float target = inten01 * lens01;
        float wa = 1.0f - expf(-dt / 2.5f);
        lensHumidity_ += (target - lensHumidity_) * wa;
    }

    // ===== Pass L1: wetMask衰减/恢复 CS =====
    {
        dxb::LensDropSimParams sp = {};
        sp.uScreenSize[0] = (float)gpu_->rtW;
        sp.uScreenSize[1] = (float)gpu_->rtH;
        sp.uDt = dt;
        sp.uTime = env_.time;
        sp.uIntensity = inten;
        sp.uWind[0] = windX;
        sp.uWind[1] = windZ;
        sp.uLensStrength = lensS;
        // 蒸发标度: 小雨快干(镜头干得快)/大雨持续湿润
        sp.uEvapScale = 1.6f - 0.9f * inten01;
        sp.uWetSize[0] = (float)gpu_->lensWetW;
        sp.uWetSize[1] = (float)gpu_->lensWetH;
        sp.uHumidity = lensHumidity_;
        uploadCb(gpu_->cbLensSim, &sp, sizeof(sp));
        ctx->CSSetShader(gpu_->csLensDecay, nullptr, 0);
        ctx->CSSetConstantBuffers(0, 1, &gpu_->cbLensSim);
        ctx->CSSetUnorderedAccessViews(0, 1, &gpu_->lensWetUav, nullptr);
        ctx->Dispatch((gpu_->lensWetW + 7) / 8, (gpu_->lensWetH + 7) / 8, 1);
        ID3D11UnorderedAccessView* nullUav = nullptr;
        ctx->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
        ctx->CSSetShader(nullptr, nullptr, 0);
    }

    // ===== Pass L2: 对象池状态机 CS =====
    {
        // spawn率(满雨满风=3滴/s #14754; 小雨~0.8): 平方感雨量
        float rate = (0.8f + 2.2f * std::pow(inten01, 1.5f)) * lens01 *
                     (0.75f + 0.25f * wind01);
        lensSpawnAcc_ += rate * dt;
        int nSpawn = (int)lensSpawnAcc_;
        lensSpawnAcc_ -= (float)nSpawn;
        if (nSpawn > kLensDropMax) nSpawn = kLensDropMax;
        // 帧首仅写counter[0]=预算([1..]被吞登记CS自管理, 勿清)
        unsigned int cnt0 = (unsigned int)nSpawn;
        updSub(gpu_->lensCounter, 0, &cnt0, 4);
        // 参数块复用b0(状态机与衰减同参数; wetSize/humidity它不消费)
        ctx->CSSetShader(gpu_->csLensSim, nullptr, 0);
        ctx->CSSetConstantBuffers(0, 1, &gpu_->cbLensSim);
        ID3D11UnorderedAccessView* uavs[2] = {gpu_->lensPoolUav, gpu_->lensCounterUav};
        ctx->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
        ctx->Dispatch(4, 1, 1);   // 256线程=4组×64
        ID3D11UnorderedAccessView* nullUavs[2] = {nullptr, nullptr};
        ctx->CSSetUnorderedAccessViews(0, 2, nullUavs, nullptr);
        ctx->CSSetShader(nullptr, nullptr, 0);
        // 自测诊断(FCC_LENS_RAIN_TEST验收): 5s节流报spawn率/预算/湿度
        static double s_lastLensDbg = -100.0;
        static double s_rateAvg = 0.0;
        static double s_rateAcc = 0.0;
        static double s_rateT = 0.0;
        double nowT = platformGetTime();
        s_rateAcc += rate * dt;   // 累积滴数(率×步长), 除以时间窗=均值
        s_rateT += dt;
        if (s_rateT > 0.5) { s_rateAvg = s_rateAcc / s_rateT; s_rateAcc = 0; s_rateT = 0; }
        if (nowT - s_lastLensDbg >= 5.0) {
            s_lastLensDbg = nowT;
            dbgPrint("[lensrain] spawn=%.2f滴/s(峰值令≤3) 本帧预算=%d 湿度=%.2f "
                     "inten=%.2f 风01=%.2f 池=%d槽 wetMask=%dx%d\n",
                     s_rateAvg, nSpawn, lensHumidity_, inten, wind01,
                     kLensDropMax, gpu_->lensWetW, gpu_->lensWetH);
        }
    }

    // ===== 渲染参数块b1(VS+PS共享) =====
    dxb::LensDropRenderParams rp = {};
    rp.uScreenSize[0] = (float)gpu_->rtW;
    rp.uScreenSize[1] = (float)gpu_->rtH;
    rp.uTime = env_.time;
    rp.uIntensity = inten;
    rp.uWind[0] = windX;
    rp.uWind[1] = windZ;
    rp.uLensStrength = lensS;
    rp.uOpacity = std::clamp(opac, 0.1f, 1.0f);
    rp.uWeatherLight[0] = weatherLightR_;
    rp.uWeatherLight[1] = weatherLightG_;
    rp.uWeatherLight[2] = weatherLightB_;
    rp.uHasScene = (collisionTexture_ && hasSceneBg_) ? 1.0f : 0.0f;
    rp.uMicroDens = lensHumidity_ * (0.55f + 0.45f * inten01);
    rp.uTrailRefr = 0.85f + 0.30f * wind01;
    rp.uDt = dt;

    // ===== Pass L3: 尾迹写wetMask(RTV+add blend; 顺序无关, uDt帧率无关) =====
    {
        // 切OM到wetMask半分辨率viewport(自保存调用方OM)
        ID3D11RenderTargetView* prevRtv[2] = {};
        ID3D11DepthStencilView* prevDsv = nullptr;
        ctx->OMGetRenderTargets(2, prevRtv, &prevDsv);
        UINT prevVpN = 1;
        D3D11_VIEWPORT prevVp = {};
        ctx->RSGetViewports(&prevVpN, &prevVp);
        ctx->OMSetRenderTargets(1, &gpu_->lensWetRtv, nullptr);
        D3D11_VIEWPORT vpW = {0, 0, (FLOAT)gpu_->lensWetW, (FLOAT)gpu_->lensWetH, 0.0f, 1.0f};
        ctx->RSSetViewports(1, &vpW);
        uploadCb(gpu_->cbLensRender, &rp, sizeof(rp));
        ctx->VSSetShader(gpu_->lensQuadVS, nullptr, 0);
        ctx->PSSetShader(gpu_->lensTrailPS, nullptr, 0);
        ctx->VSSetConstantBuffers(1, 1, &gpu_->cbLensRender);
        ID3D11ShaderResourceView* vsSrv = gpu_->lensPoolSrv;
        ctx->VSSetShaderResources(0, 1, &vsSrv);
        ctx->OMSetBlendState(gpu_->bsAdditive, nullptr, 0xFFFFFFFF);
        ctx->OMSetDepthStencilState(gpu_->dsTestOffNoWrite, 0);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        ctx->DrawInstanced(4, kLensDropMax, 0, 0);
        // 解绑VS SRV(池) — 后续pass不再读
        ID3D11ShaderResourceView* nullSrv = nullptr;
        ctx->VSSetShaderResources(0, 1, &nullSrv);
        // 恢复调用方OM+viewport(L4/L5画主RT)
        ctx->OMSetRenderTargets(2, prevRtv, prevDsv);
        if (prevRtv[0]) prevRtv[0]->Release();
        if (prevRtv[1]) prevRtv[1]->Release();
        if (prevDsv) prevDsv->Release();
        ctx->RSSetViewports(1, &prevVp);
    }

    // ===== Pass L4: 全屏微滴层+湿痕(rainVS大三角; 贴镜头底层质感) =====
    {
        ctx->VSSetShader(gpu_->rainVS, nullptr, 0);
        ctx->PSSetShader(gpu_->lensLayerPS, nullptr, 0);
        ctx->PSSetConstantBuffers(1, 1, &gpu_->cbLensRender);
        ctx->PSSetSamplers(0, dxb::kSamplerCount, gpu_->samplers);
        ID3D11ShaderResourceView* srvs[3] = {
            (rp.uHasScene > 0.5f) ? gpu_->extCollisionSrv : nullptr,
            gpu_->lensMicroSrv, gpu_->lensWetSrv};
        ctx->PSSetShaderResources(dxb::kTSceneBg, 1, &srvs[0]);
        ctx->PSSetShaderResources(dxb::kTLensMicro, 2, &srvs[1]);
        ctx->OMSetBlendState(gpu_->bsOverPremult, nullptr, 0xFFFFFFFF);
        ctx->OMSetDepthStencilState(gpu_->dsTestOffNoWrite, 0);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->Draw(3, 0);
    }

    // ===== Pass L5: 大滴实例quad(透镜折射; 顶层) =====
    {
        ctx->VSSetShader(gpu_->lensQuadVS, nullptr, 0);
        ctx->PSSetShader(gpu_->lensQuadPS, nullptr, 0);
        ctx->VSSetConstantBuffers(1, 1, &gpu_->cbLensRender);
        ctx->PSSetConstantBuffers(1, 1, &gpu_->cbLensRender);
        ID3D11ShaderResourceView* vsSrv = gpu_->lensPoolSrv;
        ctx->VSSetShaderResources(0, 1, &vsSrv);
        ID3D11ShaderResourceView* srv33 =
            (rp.uHasScene > 0.5f) ? gpu_->extCollisionSrv : nullptr;
        ctx->PSSetShaderResources(dxb::kTSceneBg, 1, &srv33);
        ctx->OMSetBlendState(gpu_->bsOverPremult, nullptr, 0xFFFFFFFF);
        ctx->OMSetDepthStencilState(gpu_->dsTestOffNoWrite, 0);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        ctx->DrawInstanced(4, kLensDropMax, 0, 0);
        // 解绑: 池SRV(VS)+t50/t51/t33(防残留绑定被后续pass误读)
        ID3D11ShaderResourceView* nullSrv = nullptr;
        ctx->VSSetShaderResources(0, 1, &nullSrv);
        ctx->PSSetShaderResources(dxb::kTSceneBg, 1, &nullSrv);
        ctx->PSSetShaderResources(dxb::kTLensMicro, 2, &nullSrv);
    }
    return true;
}

// ============================================================================
// 水波sim族 [GL 4789-5212 逐行对应] — RG32F乒乓RTV + PS draw(非CS)
// t48=乒乓读SRV(s0); fs_ripple_render另采t33场景背景
// ============================================================================
void ParticleSystem::destroyRippleSim() {
    if (gpu_) {
        SAFE_RELEASE(gpu_->rippleDropVS);   SAFE_RELEASE(gpu_->rippleDropPS);
        SAFE_RELEASE(gpu_->rippleUpdateVS); SAFE_RELEASE(gpu_->rippleUpdatePS);
        SAFE_RELEASE(gpu_->rippleRenderVS); SAFE_RELEASE(gpu_->rippleRenderPS);
        for (int i = 0; i < 2; i++) {
            SAFE_RELEASE(gpu_->rippleTexD[i]);
            SAFE_RELEASE(gpu_->rippleRtv[i]);
            SAFE_RELEASE(gpu_->rippleSrv[i]);
        }
    }
    rippleSimReady_ = false;
    rippleDropAccum_ = 0.0f;
    rippleWrite_ = 0;
    rippleRead_ = 1;
    // cbRipple*(renderState域)保留复用
}

void ParticleSystem::ensureRippleSim() {
    // GL自有水波模拟器 (jquery.ripples 语义移植, 256² RG32F 双FBO乒乓)。
    // 鱼群折射 (vs_particle_mesh mode4) 直采 sim 纹理, 零CPU回读上传。
    // 落点由 dx11ripples 转发钩子排队注入 (雨/雹/微风/鼠标/声浪全事件统一)。
    if (rippleSimReady_) return;
    if (!gpu_ || !g_dx11.device || !g_dx11.context) return;
    // 失败冷却: 连续失败3次后停止重试 (防每帧重试刷屏+白付创建开销; 热重载时destroy清零)
    if (rippleSimFailCnt_ >= 3) return;
    ensureRenderStateDX();
    if (!gpu_->renderStateReady) return;
    // 3对 VS/PS (VS复用全屏雨大三角; PS=fs_ripple_drop/update/render)
    if (!compileVSFrom("hlsl/particle/vs_fullscreen_rain.hlsl", &gpu_->rippleDropVS) ||
        !compilePSFrom("hlsl/particle/fs_ripple_drop.hlsl", &gpu_->rippleDropPS) ||
        !compileVSFrom("hlsl/particle/vs_fullscreen_rain.hlsl", &gpu_->rippleUpdateVS) ||
        !compilePSFrom("hlsl/particle/fs_ripple_update.hlsl", &gpu_->rippleUpdatePS) ||
        !compileVSFrom("hlsl/particle/vs_fullscreen_rain.hlsl", &gpu_->rippleRenderVS) ||
        !compilePSFrom("hlsl/particle/fs_ripple_render.hlsl", &gpu_->rippleRenderPS)) {
        // (#2655) 30s节流: bg kick落盘前的每帧重试会反复打这条(冷机器
        // 曾8min刷4.5万条); kick落盘后下一帧重试即HIT恢复
        static double s_lastFailLog = -100.0;
        double nowT = platformGetTime();
        if (nowT - s_lastFailLog >= 30.0) {
            s_lastFailLog = nowT;
            dbgPrint("[particles] ripple sim: program build FAILED (dropVS=%d dropPS=%d updVS=%d updPS=%d rndVS=%d rndPS=%d): %s\n",
                     gpu_->rippleDropVS != nullptr, gpu_->rippleDropPS != nullptr,
                     gpu_->rippleUpdateVS != nullptr, gpu_->rippleUpdatePS != nullptr,
                     gpu_->rippleRenderVS != nullptr, gpu_->rippleRenderPS != nullptr,
                     dx11LastShaderError());
        }
        destroyRippleSim();
        return;   // 程序失败不计failCnt(GL同构: 热重载可修复)
    }
    // RG32F 256²×2 (RTV+SRV双视图; LINEAR+CLAMP由s0承载)
    bool ok = true;
    for (int i = 0; i < 2 && ok; i++) {
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = (UINT)rippleResolution_;
        td.Height = (UINT)rippleResolution_;
        td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R32G32_FLOAT;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr, &gpu_->rippleTexD[i]))) {
            ok = false; break;
        }
        D3D11_RENDER_TARGET_VIEW_DESC rd = {};
        rd.Format = td.Format;
        rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        if (FAILED(g_dx11.device->CreateRenderTargetView(gpu_->rippleTexD[i], &rd,
                                                         &gpu_->rippleRtv[i]))) {
            ok = false; break;
        }
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
        sd.Format = td.Format;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MostDetailedMip = 0;
        sd.Texture2D.MipLevels = 1;
        if (FAILED(g_dx11.device->CreateShaderResourceView(gpu_->rippleTexD[i], &sd,
                                                           &gpu_->rippleSrv[i]))) {
            ok = false; break;
        }
        // 初始静止水面 h=0,v=0
        float black[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        g_dx11.context->ClearRenderTargetView(gpu_->rippleRtv[i], black);
    }
    if (!ok) {
        dbgPrint("[particles] ripple sim: FBO/tex create FAILED\n");
        destroyRippleSim();
        ++rippleSimFailCnt_;
        return;
    }
    rippleWrite_ = 0;
    rippleRead_ = 1;
    rippleSimReady_ = true;
    rippleSimFailCnt_ = 0;
    dbgPrint("[particles] ripple sim ready: res=%d RG32F ping-pong (DX自持波场, PS draw零CPU上传)\n",
             rippleResolution_);
}

// 忠实移植 Ripples.prototype.drop(x, y, radius, strength)
void ParticleSystem::rippleDrop(float x, float y, float elW, float elH,
                                float radiusPx, float strength) {
    if (!rippleSimReady_ || !gpu_ || !g_dx11.context) return;
    if (!gpu_->rippleDropVS || !gpu_->rippleDropPS ||
        !gpu_->rippleRtv[rippleWrite_] || !gpu_->rippleSrv[rippleRead_]) return;
    if (elW < 1.0f || elH < 1.0f) return;
    auto* ctx = g_dx11.context;

    const float longestSide = std::max(elW, elH);
    const float radius = radiusPx / longestSide;
    // center=[0,1]域 (fs_ripple_drop: coord=fragCoord/res);
    // y 原点在元素顶部; 半径长边归一 (纹理空间圆, 与 DX dropSegAtImageUV 同语义)
    // ⚠附录A#0: GL版cy=1-y/elH基于GL fragCoord左下原点(顶行=高v); D3D
    //   SV_Position左上原点(顶行=低v) — DX运行时无翻转变直除(全链drop/
    //   update/render与D3D光栅同域自洽, 全链垂直镜像对径向波逐像素等价)
    const float cx = x / elW;
    const float cy = y / elH;

    // 保存OM/viewport (GL prevFbo/prevVp; COM引用需Release)
    ID3D11RenderTargetView* prevRtv[2] = {};
    ID3D11DepthStencilView* prevDsv = nullptr;
    ctx->OMGetRenderTargets(2, prevRtv, &prevDsv);
    UINT prevVpN = 1;
    D3D11_VIEWPORT prevVp = {};
    ctx->RSGetViewports(&prevVpN, &prevVp);

    ctx->OMSetRenderTargets(1, &gpu_->rippleRtv[rippleWrite_], nullptr);
    D3D11_VIEWPORT vp = {0, 0, (FLOAT)rippleResolution_, (FLOAT)rippleResolution_,
                         0.0f, 1.0f};
    ctx->RSSetViewports(1, &vp);
    // ⚠ SRV绑定在OM之后: runtime自动解绑与RTV冲突的旧SRV(read纹理≠write目标, 无冲突)
    ID3D11ShaderResourceView* srvRead = gpu_->rippleSrv[rippleRead_];
    ctx->PSSetShaderResources(48, 1, &srvRead);   // t48=水波乒乓读
    // ⚠父事务裁定: 显式设GL继承态(ONE,INV_SRC_ALPHA)等价态bsOverPremult
    // (GL版未显式设blend=继承render()入口态; RG32F采样展开a=1下两态逐位同)
    ctx->OMSetBlendState(gpu_->bsOverPremult, nullptr, 0xFFFFFFFF);
    ctx->OMSetDepthStencilState(gpu_->dsTestOffNoWrite, 0);
    dxb::RippleDropParams dp = {};
    dp.center[0] = cx;
    dp.center[1] = cy;
    dp.radius = radius;
    dp.strength = strength;
    uploadCb(gpu_->cbRippleDrop, &dp, sizeof(dp));
    ctx->VSSetShader(gpu_->rippleDropVS, nullptr, 0);
    ctx->PSSetShader(gpu_->rippleDropPS, nullptr, 0);
    ctx->PSSetConstantBuffers(1, 1, &gpu_->cbRippleDrop);
    ctx->PSSetSamplers(0, dxb::kSamplerCount, gpu_->samplers);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->Draw(3, 0);
    // swapBufferIndices
    std::swap(rippleWrite_, rippleRead_);

    // 恢复OM/viewport (GL 4971-4972)
    ctx->OMSetRenderTargets(prevRtv[1] ? 2 : (prevRtv[0] ? 1 : 0), prevRtv, prevDsv);
    if (prevVpN > 0) ctx->RSSetViewports(1, &prevVp);
    if (prevRtv[0]) prevRtv[0]->Release();
    if (prevRtv[1]) prevRtv[1]->Release();
    if (prevDsv) prevDsv->Release();
}

void ParticleSystem::rippleUpdateSim() {
    if (!rippleSimReady_ || !gpu_ || !g_dx11.context) return;
    if (!gpu_->rippleUpdateVS || !gpu_->rippleUpdatePS ||
        !gpu_->rippleRtv[rippleWrite_] || !gpu_->rippleSrv[rippleRead_]) return;
    auto* ctx = g_dx11.context;

    ID3D11RenderTargetView* prevRtv[2] = {};
    ID3D11DepthStencilView* prevDsv = nullptr;
    ctx->OMGetRenderTargets(2, prevRtv, &prevDsv);
    UINT prevVpN = 1;
    D3D11_VIEWPORT prevVp = {};
    ctx->RSGetViewports(&prevVpN, &prevVp);

    const float delta = 1.0f / (float)rippleResolution_;
    ctx->OMSetRenderTargets(1, &gpu_->rippleRtv[rippleWrite_], nullptr);
    D3D11_VIEWPORT vp = {0, 0, (FLOAT)rippleResolution_, (FLOAT)rippleResolution_,
                         0.0f, 1.0f};
    ctx->RSSetViewports(1, &vp);
    ID3D11ShaderResourceView* srvRead = gpu_->rippleSrv[rippleRead_];
    ctx->PSSetShaderResources(48, 1, &srvRead);   // t48
    ctx->OMSetBlendState(gpu_->bsNone, nullptr, 0xFFFFFFFF);   // 恒等混合(同rippleDrop注释)
    ctx->OMSetDepthStencilState(gpu_->dsTestOffNoWrite, 0);
    dxb::RippleUpdateParams up = {};
    up.delta[0] = delta;
    up.delta[1] = delta;
    uploadCb(gpu_->cbRippleUpdate, &up, sizeof(up));
    ctx->VSSetShader(gpu_->rippleUpdateVS, nullptr, 0);
    ctx->PSSetShader(gpu_->rippleUpdatePS, nullptr, 0);
    ctx->PSSetConstantBuffers(1, 1, &gpu_->cbRippleUpdate);
    ctx->PSSetSamplers(0, dxb::kSamplerCount, gpu_->samplers);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    // ⚠父事务裁定: GL继承态(ONE,INV_SRC_ALPHA)等价态bsOverPremult
    ctx->OMSetBlendState(gpu_->bsOverPremult, nullptr, 0xFFFFFFFF);
    ctx->OMSetDepthStencilState(gpu_->dsTestOffNoWrite, 0);   // 无DVS draw(GL无深度附件≡恒通过)
    ctx->Draw(3, 0);
    std::swap(rippleWrite_, rippleRead_);

    ctx->OMSetRenderTargets(prevRtv[1] ? 2 : (prevRtv[0] ? 1 : 0), prevRtv, prevDsv);
    if (prevVpN > 0) ctx->RSSetViewports(1, &prevVp);
    if (prevRtv[0]) prevRtv[0]->Release();
    if (prevRtv[1]) prevRtv[1]->Release();
    if (prevDsv) prevDsv->Release();
}

// 模拟驱动 (render() mesh pass内调用 [GL 5024-5123]):
//   - queryRippleActive() 门控: 无水波emitter零开销 (sim停步, uRippleE.z=0鱼折射关)
//   - 消费DX转发落点队列 → 多点drop (线段插值, 连续线状) + 每帧 updateSim×1
//   - testOn (testFlags 0x100 / testMode): 验收注入固定3 drops+12 update
void ParticleSystem::rippleStepSim() {
    // (#2354/#2361) GPU段计时slot3: 水面波纹模拟全段(drop消费+updateSim)
    static bool s_gpuDbgReg3 = (gpuDbgRegister(kGpuDbgWaterSim, "water_sim"), true);
    (void)s_gpuDbgReg3;
    GPU_DBG_SCOPE(kGpuDbgWaterSim);
    // 首帧跳过水面sim初始化(3程序编译+FBO ~50ms移出关键路径) —
    // part2的ensureRippleSim再启; queryRippleActive也免(避免早探)
    if (rippleSimDeferred_) return;
    const bool active = queryRippleActive();
    if (!active) {
        if (rippleSimWasActive_) rippleSimWasActive_ = false; // 下降沿: 下次激活清残留波场
        return;
    }
    ensureRippleSim();
    if (!rippleSimReady_ || !gpu_ || !g_dx11.context) return;
    // 无场景图不跑 (避免无背景时浪费)
    if (!(collisionTexture_ && hasSceneBg_)) return;

    // 水波更新频率节流 — 高帧率(>maxHz)时 updateSim/落点消费降频。
    // sim 是持久乒乓 FBO 状态: 跳步仅延迟波场推进(渲染继续采旧波场), 无闪烁。
    // Env FCC_RIPPLE_MAX_HZ: 默认 120; >0=更新频率上限(封顶1000防呆); ≤0=禁用(波场冻结)。
    static float s_maxHz = -1.0f;
    if (s_maxHz < 0.0f) {
        s_maxHz = 120.0f;
        const char* e = getenv("FCC_RIPPLE_MAX_HZ");
        if (e && e[0]) {
            float v = (float)atof(e);
            s_maxHz = (v > 0.0f) ? (std::min)(v, 1000.0f) : 0.0f;
        }
    }
    if (s_maxHz <= 0.0f) return;
    static double s_lastStepT = -1.0;
    const double nowS = std::chrono::duration<double>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    if (s_lastStepT >= 0.0 && (nowS - s_lastStepT) < 1.0 / (double)s_maxHz) return;
    s_lastStepT = nowS;

    // 保存OM/viewport + 当前VS/PS(GL保存prevProg — ripple sim内部drop/update
    // 会切换着色器, 出口必须恢复mesh管线绑定, 否则随后的mesh draw用错shader)
    auto* ctx = g_dx11.context;
    ID3D11RenderTargetView* prevRtv[2] = {};
    ID3D11DepthStencilView* prevDsv = nullptr;
    ctx->OMGetRenderTargets(2, prevRtv, &prevDsv);
    UINT prevVpN = 1;
    D3D11_VIEWPORT prevVp = {};
    ctx->RSGetViewports(&prevVpN, &prevVp);
    ID3D11VertexShader* prevVs = nullptr;
    ID3D11PixelShader* prevPs = nullptr;
    ctx->VSGetShader(&prevVs, nullptr, nullptr);
    ctx->PSGetShader(&prevPs, nullptr, nullptr);

    // active上升沿: 清残留波场 (停机期间波场冻结, 重启时旧波闪现)
    if (!rippleSimWasActive_) {
        float black[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        for (int i = 0; i < 2; i++)
            ctx->ClearRenderTargetView(gpu_->rippleRtv[i], black);
        rippleSimWasActive_ = true;
    }

    const float elW = (float)screenW_, elH = (float)screenH_;
    {
        // 消费DX转发落点: 图片UV(v=0顶)→FBO fragcoord px(y向上)→元素内px(y向下)
        std::vector<RippleDropSeg> segs;
        {
            std::lock_guard<std::mutex> lk(rippleDropMtx_);
            segs.swap(pendingGlDrops_);
        }
        for (const auto& s : segs) {
            if (imgRectFbo_[2] < 1.0f || imgRectFbo_[3] < 1.0f) break; // 无图片矩形
            const float fx0 = imgRectFbo_[0] + s.iu0 * imgRectFbo_[2];
            const float fy0 = imgRectFbo_[1] + (1.0f - s.iv0) * imgRectFbo_[3]; // fragcoord y向上
            const float fx1 = imgRectFbo_[0] + s.iu1 * imgRectFbo_[2];
            const float fy1 = imgRectFbo_[1] + (1.0f - s.iv1) * imgRectFbo_[3];
            // 线段插值多点drop (步长≈半径一半, 快速鼠标移动仍连续线状)
            const float segLen = std::sqrt((fx1 - fx0) * (fx1 - fx0) + (fy1 - fy0) * (fy1 - fy0));
            int nSteps = (int)(segLen / (std::max)(s.radiusPx * 0.5f, 1.0f)) + 1;
            if (nSteps > 64) nSteps = 64;
            if (nSteps < 1) nSteps = 1;
            for (int k = 0; k < nSteps; k++) {
                const float t = (nSteps > 1) ? (float)k / (float)(nSteps - 1) : 0.0f;
                const float fx = fx0 + (fx1 - fx0) * t;
                const float fy = fy0 + (fy1 - fy0) * t;
                rippleDrop(fx, elH - fy, elW, elH, s.radiusPx, s.strength); // 元素内y向下
            }
        }
        rippleUpdateSim();
    }

    // 恢复OM/viewport/VS/PS (rippleDrop/Update内部各自成对保存恢复OM,
    // 着色器由本层恢复 — GL 5117-5122对称)
    ctx->OMSetRenderTargets(prevRtv[1] ? 2 : (prevRtv[0] ? 1 : 0), prevRtv, prevDsv);
    if (prevVpN > 0) ctx->RSSetViewports(1, &prevVp);
    ctx->VSSetShader(prevVs, nullptr, 0);
    ctx->PSSetShader(prevPs, nullptr, 0);
    if (prevVs) prevVs->Release();
    if (prevPs) prevPs->Release();
    if (prevRtv[0]) prevRtv[0]->Release();
    if (prevRtv[1]) prevRtv[1]->Release();
    if (prevDsv) prevDsv->Release();
}

// 水波折射覆盖层渲染(renderOnly/auto-test验收注入路径) [GL 5125-5212]
void ParticleSystem::drawFullscreenRipples(bool testMode) {
    if (!rippleSimDeferred_) ensureRippleSim(); // 首帧延后(同rippleStepSim)
    if (!rippleSimReady_ || !gpu_ || !g_dx11.context) return;
    auto* ctx = g_dx11.context;

    // 无场景图: 绝不用(避免黑不透明盖住萤火虫/布料/其它粒子)
    if (!testMode && !(collisionTexture_ && hasSceneBg_)) return;

    float elW = (float)screenW_, elH = (float)screenH_;

    float dropRate = 12.0f, strength = 1.0f, perturbance = 0.03f, radiusPx = 20.0f;
    queryRippleDrawParams(dropRate, strength, perturbance, radiusPx);

    ID3D11RenderTargetView* prevRtv[2] = {};
    ID3D11DepthStencilView* prevDsv = nullptr;
    ctx->OMGetRenderTargets(2, prevRtv, &prevDsv);
    UINT prevVpN = 1;
    D3D11_VIEWPORT prevVp = {};
    ctx->RSGetViewports(&prevVpN, &prevVp);
    ID3D11VertexShader* prevVs = nullptr;
    ID3D11PixelShader* prevPs = nullptr;
    ctx->VSGetShader(&prevVs, nullptr, nullptr);
    ctx->PSGetShader(&prevPs, nullptr, nullptr);

    if (testMode) {
        strength = 1.0f;
        perturbance = 0.03f;
        radiusPx = 20.0f;
        rippleDrop(elW * 0.50f, elH * 0.50f, elW, elH, radiusPx, 0.14f);
        rippleDrop(elW * 0.35f, elH * 0.40f, elW, elH, radiusPx * 0.8f, 0.01f);
        rippleDrop(elW * 0.65f, elH * 0.55f, elW, elH, radiusPx * 1.2f, 0.01f);
        for (int i = 0; i < 12; i++) rippleUpdateSim();
    } else {
        // jquery.ripples interactive: 鼠标轨迹
        if (ripplePtrInside_ && ripplePtrX_ >= 0.0f && ripplePtrY_ >= 0.0f) {
            const bool moved = (ripplePrevX_ < 0.0f) ||
                (std::fabs(ripplePtrX_ - ripplePrevX_) + std::fabs(ripplePtrY_ - ripplePrevY_) > 0.5f);
            if (ripplePtrDown_ && !ripplePrevDown_) {
                rippleDrop(ripplePtrX_, ripplePtrY_, elW, elH, radiusPx * 1.5f, 0.14f * strength);
            } else if (moved) {
                rippleDrop(ripplePtrX_, ripplePtrY_, elW, elH, radiusPx, 0.01f * strength);
            }
        }
        ripplePrevX_ = ripplePtrX_;
        ripplePrevY_ = ripplePtrY_;
        ripplePrevDown_ = ripplePtrDown_;
        rippleUpdateSim();
    }

    // 回到调用方FBO/视口(粒子overlay), 再画折射层
    ctx->OMSetRenderTargets(prevRtv[1] ? 2 : (prevRtv[0] ? 1 : 0), prevRtv, prevDsv);
    if (prevVpN > 0) ctx->RSSetViewports(1, &prevVp);

    // GL containerRatio/uHasScene uniform在GLSL未声明(loc<0跳过) — HLSL亦无, 不传
    const float delta = 1.0f / (float)rippleResolution_;
    dxb::RippleRenderParams rp = {};
    rp.delta[0] = delta;
    rp.delta[1] = delta;
    rp.perturbance = perturbance;
    uploadCb(gpu_->cbRippleRender, &rp, sizeof(rp));
    ID3D11ShaderResourceView* srv33 =
        collisionTexture_ ? gpu_->extCollisionSrv : nullptr;
    ID3D11ShaderResourceView* srv48 = gpu_->rippleSrv[rippleRead_];
    ctx->PSSetShaderResources(dxb::kTSceneBg, 1, &srv33);   // t33背景
    ctx->PSSetShaderResources(48, 1, &srv48);               // t48波场读
    ctx->VSSetShader(gpu_->rippleRenderVS, nullptr, 0);
    ctx->PSSetShader(gpu_->rippleRenderPS, nullptr, 0);
    ctx->PSSetConstantBuffers(1, 1, &gpu_->cbRippleRender);
    ctx->PSSetSamplers(0, dxb::kSamplerCount, gpu_->samplers);
    ctx->OMSetBlendState(gpu_->bsOverPremult, nullptr, 0xFFFFFFFF);   // GL 5201-5202
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->Draw(3, 0);

    // 恢复着色器+保存的引用(GL 5207-5211; OM已在上方重设)
    ctx->VSSetShader(prevVs, nullptr, 0);
    ctx->PSSetShader(prevPs, nullptr, 0);
    if (prevVs) prevVs->Release();
    if (prevPs) prevPs->Release();
    if (prevRtv[0]) prevRtv[0]->Release();
    if (prevRtv[1]) prevRtv[1]->Release();
    if (prevDsv) prevDsv->Release();
}

// ============================================================================
// (#2669) 烟雾3D体积云资源幂等重建 — aq::effectiveMode分档(分级比例同云层
// qualityFor: Low/Mid 25% High 58%): volRT百分比/march步数6/8/10/体素32/28/24px/
// nz 32/40/48。域=世界域(screenW_/screenH_, 与粒子VS NDC换算同源, 非RT尺寸);
// volRT=粒子RT×pct(march输出, S3b上采样回主RT)。档位/尺寸变化→释放重建;
// 重建即清场(Texture3D/Buffer初始内容未定义→CreateUAV后ClearUAV归零);
// 任一创建失败→smokeCloudBroken本运行禁用。主线程render内调用(#2217铁律)。
// ============================================================================
bool ParticleSystem::ensureSmokeCloudRT() {
    if (gpu_->smokeCloudBroken) return false;
    if (!g_dx11.device || !g_dx11.context) return false;
    const int m = aq::effectiveMode();
    // (#2807 P0画质: 风主令#13769 烟雾云"模糊"根因) High 85→100: volRT=
    // 粒子RT 同分辨率, S3b 上采样 1:1 零结构性模糊; 成本×1.39 由 march 端
    // 光 od 隔步更新 (fs_smoke_march) 补回。vox 20px 体素/nz 48 层数不变。
    int pct = 100, vox = 20, nz = 48;
    if (m == (int)aq::Mode::Low)      { pct = 25; vox = 32; nz = 32; }
    else if (m == (int)aq::Mode::Mid) { pct = 50; vox = 26; nz = 40; }
    // (#12623⑤)域外扩10%余量: RT=图片AABB仅~12px padding, 场体素在图片
    // 边缘即被域边界截断=烟靠近四边消失根因; 与render端uDomain同系数
    const float kDomM = 1.10f;
    const float ww = (float)std::max(screenW_, 2) * kDomM;
    const float wh = (float)std::max(screenH_, 2) * kDomM;
    const int nx = std::clamp((int)(ww * 2.0f / (float)vox + 0.5f), 64, 512);
    const int ny = std::clamp((int)(wh * 2.0f / (float)vox + 0.5f), 48, 320);
    int vw = std::max(gpu_->rtW, 8) * pct / 100;
    int vh = std::max(gpu_->rtH, 8) * pct / 100;
    if (vw < 8) vw = 8;
    if (vh < 8) vh = 8;
    auto& g = *gpu_;
    if (g.cbSmokeCloud && g.smokeAccBuf && g.smokeAccUav && g.smokeAccSrv &&
        g.smokeAccLoBuf && g.smokeAccLoUav &&
        g.smokeFieldTex[0] && g.smokeFieldTex[1] && g.smokeFieldUav[0] &&
        g.smokeFieldUav[1] && g.smokeFieldSrv[0] && g.smokeFieldSrv[1] &&
        g.smokeVolTex && g.smokeVolRtv && g.smokeVolSrv &&
        g.smokeGN[0] == nx && g.smokeGN[1] == ny && g.smokeGN[2] == nz &&
        g.smokeVolW == vw && g.smokeVolH == vh)
        return true;   // 就绪快路径
    // ---- 释放重建 ----
    SAFE_RELEASE(g.cbSmokeCloud);
    SAFE_RELEASE(g.smokeAccUav); SAFE_RELEASE(g.smokeAccSrv);
    SAFE_RELEASE(g.smokeAccBuf);
    SAFE_RELEASE(g.smokeAccLoUav);
    SAFE_RELEASE(g.smokeAccLoBuf);
    for (int i = 0; i < 2; i++) {
        SAFE_RELEASE(g.smokeFieldUav[i]);
        SAFE_RELEASE(g.smokeFieldSrv[i]);
        SAFE_RELEASE(g.smokeFieldTex[i]);
    }
    SAFE_RELEASE(g.smokeVolRtv); SAFE_RELEASE(g.smokeVolSrv);
    SAFE_RELEASE(g.smokeVolTex);
    g.smokeFieldCur = 0;
    g.smokeGN[0] = nx; g.smokeGN[1] = ny; g.smokeGN[2] = nz;
    g.smokeVolW = vw; g.smokeVolH = vh;
    // CB 144B(SmokeCloudCB, S1/S2/S3共用b1)
    if (!(g.cbSmokeCloud = createCb(sizeof(dxb::SmokeCloudCB))))
        goto smoke_fail;
    // S1增量 StructuredBuffer<uint4>(定点累加, BioGrid同款原子通路)
    const UINT accN = (UINT)nx * ny * nz;
    {
        D3D11_BUFFER_DESC d = {};
        d.Usage = D3D11_USAGE_DEFAULT;
        d.ByteWidth = accN * 16;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        d.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
        d.StructureByteStride = 16;
        if (FAILED(g_dx11.device->CreateBuffer(&d, nullptr, &g.smokeAccBuf)) ||
            !g.smokeAccBuf) {
            dbgPrint("[smoke3d] fail@accBuf %ux%ux%d=%uB\n", nx, ny, nz, d.ByteWidth);
            goto smoke_fail;
        }
        D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
        ud.Format = DXGI_FORMAT_UNKNOWN;   // structured buffer必须UNKNOWN(结构由shader stride定义)
        ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        ud.Buffer.NumElements = accN;
        if (FAILED(g_dx11.device->CreateUnorderedAccessView(
                g.smokeAccBuf, &ud, &g.smokeAccUav))) {
            dbgPrint("[smoke3d] fail@accUav\n");
            goto smoke_fail;
        }
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
        sd.Format = DXGI_FORMAT_UNKNOWN;   // 同上(structured SRV)
        sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        sd.Buffer.NumElements = accN;
        if (FAILED(g_dx11.device->CreateShaderResourceView(
                g.smokeAccBuf, &sd, &g.smokeAccSrv))) {
            dbgPrint("[smoke3d] fail@accSrv\n");
            goto smoke_fail;
        }
    }
    // (#12902十①)L1半分辨率增量网格: 大核splat(纯平滑高斯无细节, 半分辨率
    // 采样零损失)低网格逐体素写入+merge三线性上采样=平滑无点阵 — 八期⑤
    // stride跳采×stride³补偿=棋盘点阵纹样根因(九期①改阈值未根治), 彻底
    // 废除。尺寸=ceil(n/2)(与shader ceil(uGrid*0.5)同式)
    {
        const UINT nxL = (UINT)((nx + 1) / 2), nyL = (UINT)((ny + 1) / 2),
                   nzL = (UINT)((nz + 1) / 2);
        const UINT accLoN = nxL * nyL * nzL;
        D3D11_BUFFER_DESC d = {};
        d.Usage = D3D11_USAGE_DEFAULT;
        d.ByteWidth = accLoN * 16;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        d.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
        d.StructureByteStride = 16;
        if (FAILED(g_dx11.device->CreateBuffer(&d, nullptr, &g.smokeAccLoBuf)) ||
            !g.smokeAccLoBuf) {
            dbgPrint("[smoke3d] fail@accLoBuf %ux%ux%u=%uB\n",
                     nxL, nyL, nzL, d.ByteWidth);
            goto smoke_fail;
        }
        D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
        ud.Format = DXGI_FORMAT_UNKNOWN;
        ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        ud.Buffer.NumElements = accLoN;
        if (FAILED(g_dx11.device->CreateUnorderedAccessView(
                g.smokeAccLoBuf, &ud, &g.smokeAccLoUav))) {
            dbgPrint("[smoke3d] fail@accLoUav\n");
            goto smoke_fail;
        }
    }
    // 3D密度场 ping-pong(RGBA16F: rgb=色加权和, a=密度)
    for (int i = 0; i < 2; i++) {
        D3D11_TEXTURE3D_DESC d = {};
        d.Width = (UINT)nx; d.Height = (UINT)ny; d.Depth = (UINT)nz;
        d.MipLevels = 1; d.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        if (FAILED(g_dx11.device->CreateTexture3D(&d, nullptr, &g.smokeFieldTex[i])) ||
            !g.smokeFieldTex[i]) {
            dbgPrint("[smoke3d] fail@fieldTex%d %dx%dx%d\n", i, nx, ny, nz);
            goto smoke_fail;
        }
        if (FAILED(g_dx11.device->CreateUnorderedAccessView(
                g.smokeFieldTex[i], nullptr, &g.smokeFieldUav[i])) ||
            FAILED(g_dx11.device->CreateShaderResourceView(
                g.smokeFieldTex[i], nullptr, &g.smokeFieldSrv[i]))) {
            dbgPrint("[smoke3d] fail@fieldView%d\n", i);
            goto smoke_fail;
        }
        const float fz[4] = {0.0f, 0.0f, 0.0f, 0.0f};   // 清场(初始内容未定义)
        g_dx11.context->ClearUnorderedAccessViewFloat(g.smokeFieldUav[i], fz);
    }
    // volRT(S3 march输出/S3b采样)
    {
        D3D11_TEXTURE2D_DESC d = {};
        d.Width = (UINT)vw; d.Height = (UINT)vh;
        d.MipLevels = 1; d.ArraySize = 1;
        d.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        d.SampleDesc.Count = 1;
        d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(g_dx11.device->CreateTexture2D(&d, nullptr, &g.smokeVolTex)) ||
            !g.smokeVolTex ||
            FAILED(g_dx11.device->CreateRenderTargetView(
                g.smokeVolTex, nullptr, &g.smokeVolRtv)) ||
            FAILED(g_dx11.device->CreateShaderResourceView(
                g.smokeVolTex, nullptr, &g.smokeVolSrv))) {
            dbgPrint("[smoke3d] fail@volRT %dx%d\n", vw, vh);
            goto smoke_fail;
        }
        const float fz[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        g_dx11.context->ClearRenderTargetView(g.smokeVolRtv, fz);
    }
    dbgPrint("[smoke3d] 资源就绪: 网格%dx%dx%d(vox=%dpx) volRT=%dx%d(pct=%d) acc=%.1fMB\n",
             nx, ny, nz, vox, vw, vh, pct, accN * 16.0f / 1048576.0f);
    return true;
smoke_fail:
    SAFE_RELEASE(g.cbSmokeCloud);
    SAFE_RELEASE(g.smokeAccUav); SAFE_RELEASE(g.smokeAccSrv);
    SAFE_RELEASE(g.smokeAccBuf);
    SAFE_RELEASE(g.smokeAccLoUav);
    SAFE_RELEASE(g.smokeAccLoBuf);
    for (int i = 0; i < 2; i++) {
        SAFE_RELEASE(g.smokeFieldUav[i]);
        SAFE_RELEASE(g.smokeFieldSrv[i]);
        SAFE_RELEASE(g.smokeFieldTex[i]);
    }
    SAFE_RELEASE(g.smokeVolRtv); SAFE_RELEASE(g.smokeVolSrv);
    SAFE_RELEASE(g.smokeVolTex);
    g.smokeGN[0] = g.smokeGN[1] = g.smokeGN[2] = 0;
    g.smokeVolW = g.smokeVolH = 0;
    g.smokeCloudBroken = true;
    dbgPrint("[smoke3d] !!! 资源创建失败 — 本运行禁用烟雾3D体积云\n");
    return false;
}

// ============================================================================
// 渲染粒子 — 全部draw pass [GL render() 5221-5970 逐行对应]
// 计算侧(compact/sort/分类计数回读)已在update()内完成。
// textureAtlas参数: GL句柄在DX域不可用(接口兼容保留), 实际图集SRV由
// F经setAtlasSrvDX挂载到gpu_->extAtlasSrv(t32)。
// ============================================================================
void ParticleSystem::render(uint32_t textureAtlas) {
    (void)textureAtlas;   // DX域: 图集SRV经setAtlasSrvDX桥接挂载
    if (!initialized_ || !gpu_ || !g_dx11.context) return;
    // (#2354/#2361) GPU段计时slot0: 整个render() consume段(雨+mesh+bb+lua,
    // 嵌套含slot1 FXAA — 纯粒子段口径=slot0-slot1)
    static bool s_gpuDbgReg0 =
        (gpuDbgRegister(kGpuDbgParticleRender, "particle_render"), true);
    (void)s_gpuDbgReg0;
    GPU_DBG_SCOPE(kGpuDbgParticleRender);
    auto* ctx = g_dx11.context;
    // render()首3帧分段计时(head/mesh/bb) — 简化版保留GL探针(head含状态+雨)
    static int s_rN2 = 0;
    static double s_rT2[4] = {0, 0, 0, 0};
    int rIdx = ++s_rN2;
    auto rMark2 = [&](int k) {
        s_rT2[k] = std::chrono::duration<double, std::milli>(
                       std::chrono::steady_clock::now().time_since_epoch())
                       .count();
    };
    rMark2(0);

    ensureRenderStateDX();
    if (!gpu_->renderStateReady) return;
    // 渲染目标(自持RGBA8+D24+鱼MRT; 尺寸变化幂等重建) — 恒全分辨率。
    // #10813 风主令: 粒子RT全分保soft-alpha锐利(半分RT+合成上采样=4K下
    // 粒子明显模糊)。#2492 风主令: 废除#2361中低档RT×0.5缩放 — 特效档位
    // 代价只减粒子数量(降级链L2..L4=1/2..1/8), 分辨率不再参与降档。
    // VS cb恒逻辑屏幕尺寸(数据域NDC换算), FS cb传RT物理尺寸(gl_FragCoord
    // 域, 全分时两者相等)。
    gpu_->ensureRenderTarget(std::max(screenW_, 1), std::max(screenH_, 1));
    if (!gpu_->rtv || !gpu_->rtDsv) return;

    // 保存调用方OM/viewport(GL render不切FBO, DX切自持RT须还)
    ID3D11RenderTargetView* prevRtv[2] = {};
    ID3D11DepthStencilView* prevDsv = nullptr;
    ctx->OMGetRenderTargets(2, prevRtv, &prevDsv);
    UINT prevVpN = 1;
    D3D11_VIEWPORT prevVp = {};
    ctx->RSGetViewports(&prevVpN, &prevVp);

    // 帧首OM: 主RT+鱼MRT(SV_Target1)+深度; viewport(GL glViewport同位置)
    ID3D11RenderTargetView* rtvs[2] = {gpu_->rtv, gpu_->rtFishRtv};
    ctx->OMSetRenderTargets(2, rtvs, gpu_->rtDsv);
    D3D11_VIEWPORT vp = {0, 0, (FLOAT)gpu_->rtW, (FLOAT)gpu_->rtH, 0.0f, 1.0f};
    ctx->RSSetViewports(1, &vp);
    // 无输入装配(全部VS=SV_VertexID/SV_InstanceID直读; GL dummyVAO等价)
    ctx->IASetInputLayout(nullptr);
    ID3D11Buffer* nullVb = nullptr;
    UINT zero = 0;
    ctx->IASetVertexBuffers(0, 1, &nullVb, &zero, &zero);
    ctx->IASetIndexBuffer(nullptr, DXGI_FORMAT_R16_UINT, 0);
    // 帧首清屏(粒子RT=透明overlay, 合成语义等价GL同FBO叠画): 清全透+清深1.0
    // (GL只清深—其颜色缓冲含场景; DX RT只含粒子须清颜色; 鱼MRT同清)
    float k0[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    ctx->ClearRenderTargetView(gpu_->rtv, k0);
    if (gpu_->rtFishRtv) ctx->ClearRenderTargetView(gpu_->rtFishRtv, k0);
    ctx->ClearDepthStencilView(gpu_->rtDsv,
                               D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.0f, 0);

    // 设置渲染状态(GL 5432-5446): over预乘+LEQUAL测不写+CULL_NONE+采样器
    ctx->OMSetBlendState(gpu_->bsOverPremult, nullptr, 0xFFFFFFFF);
    ctx->OMSetDepthStencilState(gpu_->dsTestLequalNoWrite, 0);
    ctx->RSSetState(gpu_->rsCullNone);
    ctx->VSSetSamplers(0, dxb::kSamplerCount, gpu_->samplers);   // vs_particle_mesh VS采样uRippleHF(s0)
    ctx->PSSetSamplers(0, dxb::kSamplerCount, gpu_->samplers);
    // 曲线mask纹理必须在本上下文上传(GL 5430)
    flushMaskTextures();
    // 槽→页号表SSBO(binding14, FS读uAtlasPages[])每帧SubData [GL 5455-5465]
    updSub(gpu_->atlasPages.buf, 0, atlasPages_, 512 * sizeof(int));
    // #2662: 槽→器物法线槽链接表(t22, FS读uSlotNormal[]) — 锁内快照防worker并发写撕裂
    {
        int snap[512];
        {
            std::lock_guard<std::mutex> lk(slotNormalMtx_);
            memcpy(snap, slotNormal_.data(), sizeof(snap));
        }
        updSub(gpu_->slotNormal.buf, 0, snap, 512 * sizeof(int));
    }

    // ===== Pass 0: 全屏程序化雨丝(零mesh, 含配套水花/水波) =====
    // (#2361) rtContent: FXAA内容门控 — 空转帧(雨未画+0活粒子)RT全透明,
    // FXAA三pass纯浪费(4K实测空转-20fps构成之一), 跳过
    bool rtContent = false;
    if ((drawTypeMask_ & (1ull << 7)) != 0)
        rtContent = drawFullscreenRain(false);
    // ===== Pass 0.5: (#2622) 独立全屏彩虹 — 与雨pass解耦 =====
    // 位4(Spark流光彩虹sv9)/位7(Rain mode4彩虹雨)任一在场即尝试; 内部
    // 自扫mode4彩虹发射器, 无弧早退(位来自普通流光/普通雨时零成本)
    if ((drawTypeMask_ & ((1ull << 4) | (1ull << 7))) != 0)
        rtContent = drawRainbow() || rtContent;

    // ===== Pass 1: 3D Mesh渲染 (有mesh数据的类型) =====
    // 严格模式: Leaf/Petal/Dandelion/Paper 必须走mesh路径, 不允许billboard fallback
    if (meshTotalVerts_ > 0 && (!gpu_->meshVS || !gpu_->meshPS))
        ensureRenderProgramsDX(kDomMesh);
    if (!gpu_->meshVS || !gpu_->meshPS || !gpu_->meshVerts.buf || meshTotalVerts_ <= 0) {
        // mesh渲染管线未就绪 → 这是严重错误! 不回退到billboard → 让问题暴露
        static int s_meshErrReported = 0;
        if (s_meshErrReported < 3) {
            s_meshErrReported++;
            dbgPrint("[particle_render] !!! MESH PIPELINE BROKEN: vs=%d ps=%d ssbo=%d verts=%d — Leaf/Petal/Paper will be INVISIBLE!\n",
                     gpu_->meshVS != nullptr, gpu_->meshPS != nullptr,
                     gpu_->meshVerts.buf != nullptr, meshTotalVerts_);
        }
    } else {
        dxb::ParticleMeshVSParams mp = {};
        dxb::ParticleMeshFSParams mf = {};
        // per-type四组数组(VS/FS两份各自cbuffer; GL同一program两stage)
        memcpy(mp.uTypeVfx, typeVfx_, sizeof(mp.uTypeVfx));
        memcpy(mp.uTypeLight, typeLight_, sizeof(mp.uTypeLight));
        memcpy(mp.uTypeAniso, typeAniso_, sizeof(mp.uTypeAniso));
        memcpy(mp.uTypeNormalWind, typeNormalWind_, sizeof(mp.uTypeNormalWind));
        memcpy(mf.uTypeVfx, typeVfx_, sizeof(mf.uTypeVfx));
        memcpy(mf.uTypeLight, typeLight_, sizeof(mf.uTypeLight));
        memcpy(mf.uTypeAniso, typeAniso_, sizeof(mf.uTypeAniso));
        memcpy(mf.uTypeNormalWind, typeNormalWind_, sizeof(mf.uTypeNormalWind));
        // 海洋3D对齐 (#9888): VS水下判定 uniforms
        memcpy(&mp.uOceanAlignA, oceanAlignA_, sizeof(float) * 4);
        memcpy(&mp.uOceanAlignB, oceanAlignB_, sizeof(float) * 4);
        memcpy(&mp.uOceanAlignC, oceanAlignC_, sizeof(float) * 4);
        // 世界域尺寸 — VS鱼群透视cameraDist/focalLen消费
        // (pos是世界域坐标, RT尺寸≠世界尺寸时persp跳变; worldW_≤0回退RT)
        mp.uScreenSize[0] = (float)screenW_;
        mp.uScreenSize[1] = (float)screenH_;
        mp.uWorldScreen[0] = (float)(worldW_ > 0 ? worldW_ : screenW_);
        mp.uWorldScreen[1] = (float)(worldH_ > 0 ? worldH_ : screenH_);
        // ⚠ GL meshProgram_从不设置uEnvWindExt(GLSL声明了但render没传→默认0)
        mp.uEnvWindExt[0] = 0.0f;
        mp.uEnvWindExt[1] = 0.0f;
        // 鱼群水波折射mask矩形+旋转(bindFishMaskRectUniforms同源)
        mp.uWaterMaskCosSin[0] = waterMaskCosR_;
        mp.uWaterMaskCosSin[1] = waterMaskSinR_;
        {
            float rcx, rcy, rhw, rhh;
            computeFishMaskRect(rcx, rcy, rhw, rhh);
            mp.uFishMaskRect = mkF4(rcx, rcy, rhw, rhh);
        }
        // 水域纵向范围(mask局部v域[0,1], row0=图顶) — 鱼透视上小下大参考域
        mp.uFishPerspSpan[0] = waterSpanTop_;
        mp.uFishPerspSpan[1] = waterSpanBot_;
        mp.uTime = env_.time;
        mp.uViewAngle = viewAngle_;
        mp.uInsectDisplayMode = insectDisplayMode_;
        // #2073: 鱼域取景相机后移量 — VS鱼群全图/全屏1:1平面推至域z最近端
        mp.uFishCamBack = fishCamBack_;
        mp.uCurrentType = -1;
        mp.uHaloPass = 0;
        mp.uHailPassMode = 0;
        mp.uEmitterWindCount = emitterWindCount_;
        mp.uDynTexBase = TEX_DYN_BASE;
        // 云雾/烟雾 per-emitter 风致平流 — 仅补传 per-type 风感度回退表(无归属粒子用)
        {
            float wfTable[kMaxParticleTypes];
            for (int i = 0; i < kMaxParticleTypes; i++) {
                TypeParams tp = getDefaultParams((ParticleType)i);
                wfTable[i] = tp.windFactor;
            }
            for (const auto& em : emitters_) {
                int ti = (int)em.type;
                if (ti < 0 || ti >= kMaxParticleTypes) continue;
                if (em.windFactorOverride >= 0.0f)
                    wfTable[ti] = em.windFactorOverride;
            }
            memcpy(mp.uTypeWindFactorArr, wfTable, sizeof(wfTable));
        }
        // per-type公共表(uTexBase/uBehaviorAlias/uTypeVariantCount/uTypeDepthMode
        // /uTypeDensity #2412浮力物体vUnder分层判定)
        {
            TypeTablesE tt;
            fillTypeTablesE(tt);
            memcpy(mp.uTexBaseArr, tt.texBase, sizeof(mp.uTexBaseArr));
            memcpy(mp.uBehaviorAliasArr, tt.behaviorAlias, sizeof(mp.uBehaviorAliasArr));
            memcpy(mp.uTypeDepthModeArr, tt.depthMode, sizeof(mp.uTypeDepthModeArr));
            memcpy(mp.uTypeVariantCountArr, tt.variantCount, sizeof(mp.uTypeVariantCountArr));
            memcpy(mp.uTypeDensityArr, tt.density, sizeof(mp.uTypeDensityArr));
            // 全局风等效向量(纸折态风驱动注入体vs_type_deform消费;
            // 粒子面板风已废除, 纸折叠受风=全局微风/声浪)
            mp.uGlobalWind[0] = env_.globalWindX;
            mp.uGlobalWind[1] = env_.globalWindY;
            memcpy(mf.uTexBaseArr, tt.texBase, sizeof(mf.uTexBaseArr));
        }
        // FS侧
        mf.uAtlasCount = atlasCount_ > 0 ? atlasCount_ : 1;
        {
            int auN = atlasCount_ > 0 ? atlasCount_ : 0;
            if (auN > 512) auN = 512;
            if (auN > 0) memcpy(mf.uAtlasUVs, atlasUVs_, (size_t)auN * 16);
        }
        // 各向异性参数 (从第一个emitter读取)
        {
            float fR = 0, fG = 0, fB = 0, fS = 0;
            bool nme = true;
            float nS = 0.3f;
            if (!emitters_.empty()) {
                const auto& e0 = emitters_[0];
                fR = e0.anisoR; fG = e0.anisoG; fB = e0.anisoB; fS = e0.anisoStrength;
                nme = e0.normalMapEnabled; nS = e0.normalStrength;
            }
            mf.uAniso = mkF4(fR, fG, fB, fS);
            mf.uUseNormalMap = nme ? 1 : 0;
            mf.uNormalStrength = nS;
        }
        // (#2361) uImgRect: imgRectFbo_=逻辑屏幕域(CPU指针判定/雨落点消费),
        // mesh FS uImgRect=RT gl_FragCoord域(fs_particle_mesh L976) → ×RT缩放比
        {
            const float imgToRt =
                (float)gpu_->rtW / (float)std::max(screenW_, 1);
            mf.uImgRect = mkF4(imgRectFbo_[0] * imgToRt, imgRectFbo_[1] * imgToRt,
                               imgRectFbo_[2] * imgToRt, imgRectFbo_[3] * imgToRt);
        }
        // 方向光照 (棉花白云后处理用)
        mf.uLightDir[0] = lightDirRoll_;
        mf.uLightDir[1] = lightDirPitch_;
        mf.uLightDir[2] = lightDirStr_;
        // 全局环境光颜色(图片平均色) + 环境光系数
        mf.uEnvAmbient[0] = envAmbientR_;
        mf.uEnvAmbient[1] = envAmbientG_;
        mf.uEnvAmbient[2] = envAmbientB_;
        mf.uEnvAmbientCoef = envAmbientCoef_;
        // 昼夜/天气光照色 (#10077): 方向光强度×亮度(VS) + 受光出口×色调(FS)
        mf.uWeatherLight[0] = weatherLightR_;
        mf.uWeatherLight[1] = weatherLightG_;
        mf.uWeatherLight[2] = weatherLightB_;
        {
            // 闪电光晕: 直接用emitter RGB (禁色相往返)
            float gr = 0.2196f, gg = 0.7412f, gb = 0.9725f;
            for (auto& em : emitters_) {
                if (em.type != (int)ParticleType::Lightning) continue;
                gr = em.glowR; gg = em.glowG; gb = em.glowB;
                break;
            }
            mf.uLtGlow[0] = gr; mf.uLtGlow[1] = gg; mf.uLtGlow[2] = gb;
        }
        // (#2361) mesh FS uScreenSize=RT物理尺寸(gl_FragCoord域: fragToImageUv/
        // 折射UV/y翻转, fs_particle_mesh头注"xy=RT尺寸"本语义) — RT按档缩放时
        // 与VS(数据域逻辑屏幕尺寸)分离
        mf.uScreenSize[0] = (float)gpu_->rtW;
        mf.uScreenSize[1] = (float)gpu_->rtH;
        mf.uTime = env_.time;
        // (#2361) atmos中心/半径=逻辑屏幕像素域, fs_particle_mesh的
        // fragToImageUv非local分支与RT域gl_FragCoord直接加减 → ×RT缩放比
        {
            const float atRtS = (float)gpu_->rtW / (float)std::max(screenW_, 1);
            mf.uAtmosCenter[0] = atmosMaskCenterX_ * atRtS;
            mf.uAtmosCenter[1] = atmosMaskCenterY_ * atRtS;
            mf.uAtmosDisp[0] = atmosMaskDispW_ * atRtS;
            mf.uAtmosDisp[1] = atmosMaskDispH_ * atRtS;
        }
        mf.uAtmosCosSin[0] = atmosMaskCosR_;
        mf.uAtmosCosSin[1] = atmosMaskSinR_;
        mf.uAtmosMode = atmosMaskMode_;
        mf.uMaskUvLocal = maskUvLocal_ ? 1 : 0;
        // 场景背景 → 水花/水波屏幕空间折射(⚠ mesh与雨不同: 雨是&&hasSceneBg_, GL 5587)
        mf.uHasScene = collisionTexture_ ? 1 : 0;
        mf.uSceneUVMode = sceneUVMode_;
        mf.uDynTexBase = TEX_DYN_BASE;
        mf.uHaloPass = 0;
        mf.uPaperDepthPass = 0;

        // 绑定mesh管线: VS/PS + cb(b1=VS/b2=FS)
        ctx->VSSetShader(gpu_->meshVS, nullptr, 0);
        ctx->PSSetShader(gpu_->meshPS, nullptr, 0);
        ctx->VSSetConstantBuffers(1, 1, &gpu_->cbMeshVS);
        ctx->PSSetConstantBuffers(2, 1, &gpu_->cbMeshFS);
        // VS SRV: t0=粒子池(float视图) / t4=meshVerts / t5=meshInfo /
        // t11=meshVarOff / t13=varParams / t3=emitters (t6按下述pass切换)
        ctx->VSSetShaderResources(dxb::kTParticles, 1, &gpu_->particleSrvFloat);
        ctx->VSSetShaderResources(dxb::kTMeshVerts, 1, &gpu_->meshVerts.srv);
        ctx->VSSetShaderResources(dxb::kTMeshInfo, 1, &gpu_->meshInfo.srv);
        ctx->VSSetShaderResources(dxb::kTMeshVarOff, 1, &gpu_->meshVarOff.srv);
        ctx->VSSetShaderResources(dxb::kTVarParams, 1, &gpu_->varParams.srv);
        ctx->VSSetShaderResources(dxb::kTEmitters, 1, &gpu_->emitters.srv);
        ctx->VSSetShaderResources(dxb::kTMeshIdx, 1, &gpu_->meshIdx.srv);
        // #2605 morph模块: t20增量流/t21声明表(未声明常驻全-1哨兵)
        ctx->VSSetShaderResources(dxb::kTMorphVB, 1, &gpu_->morphVB.srv);
        ctx->VSSetShaderResources(dxb::kTMorphInfo, 1, &gpu_->morphInfo.srv);
        dispatchGpuSkin();
        // PS SRV: t32图集(桥接, 可null=GL绑0纹理同态) / t33场景 / t34 atmos /
        // t36 Perlin法线 / t14页号表
        {
            ID3D11ShaderResourceView* srv33 =
                collisionTexture_ ? gpu_->extCollisionSrv : nullptr;
            ID3D11ShaderResourceView* srv34 =
                (atmosMaskMode_ > 0 && atmosMaskTex_) ? gpu_->atmosMaskSrv : nullptr;
            ID3D11ShaderResourceView* srv36 =
                perlinNormalTex_ ? gpu_->extPerlinNormalSrv : nullptr;
            ctx->PSSetShaderResources(dxb::kTAtlas, 1, &gpu_->extAtlasSrv);
            ctx->PSSetShaderResources(dxb::kTSceneBg, 1, &srv33);
            ctx->PSSetShaderResources(dxb::kTAtmosMask, 1, &srv34);
            ctx->PSSetShaderResources(dxb::kTCollisionTex, 1, &srv36);
            ctx->PSSetShaderResources(dxb::kTAtlasPages, 1, &gpu_->atlasPages.srv);
            // #2662: 器物法线槽链接表(uSlotNormal) — 常驻绑定(未声明着色器零成本)
            ctx->PSSetShaderResources(dxb::kTSlotNormal, 1,
                                      &gpu_->slotNormal.srv);
        }
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        const uint64_t mask = drawTypeMask_;  // 64类型位域

        // ===== #2566 模型IBL环境bake + 方向光阴影caster pass =====
        // 门控: 静态mesh域(beh17/18)模型在场才激活; 关闭时全跳过
        // (mf/mp零初始化字段=0 → shader侧早退, 逐像素零回归)。
        // #2772: sceneModel类型(统一管线资产)同样参与门控与光照代表;
        // caster绘制分流 — 旧mesh域走meshVS, sceneModel走drawInstances。
        // 注: modelibl::maybeBake内部改OM/RS/viewport/topology — 本块尾统一
        // 重建主链路状态(vSsN及后续pass依赖)。
        bool smIblActive = false;      // #2772 (提升作用域: 场景实例pass消费)
        bool smShadowActive = false;
        float smLvp[16] = {};          // 光空间VP行主序
        ID3D11ShaderResourceView* smEnvSrv = nullptr;   // IBL天空SRV
        ID3D11ShaderResourceView* smShadowSrv = nullptr;// 阴影深度SRV
        {
            int modelType = -1;         // 首个在场的模型类型(光照/阴影代表)
            int modelMaxVerts = 0;      // caster pass顶点数上限(旧mesh域)
            bool anySceneModel = false; // #2772 sceneModel在场
            {
                auto& regMI = ParticleRegistry::instance();
                for (int t = 0; t < kMaxParticleTypes; ++t) {
                    if ((mask & (1ull << t)) == 0) continue;
                    // #2772: 统一管线类型(meshCounts_=0)也参与检测
                    const bool sm = regMI.sceneModelOf(t) &&
                                    !!particles::sceneModelOf(t);
                    if (meshCounts_[t] <= 0 && !sm) continue;
                    const uint32_t beh = regMI.behaviorOf(t);
                    if (beh != 17u && beh != 18u) continue;
                    if (modelType < 0) modelType = t;
                    if (sm) { anySceneModel = true; continue; }
                    int dc = (meshVarMaxVerts_[t] > 0) ? meshVarMaxVerts_[t]
                                                       : meshCounts_[t];
                    if (dc > modelMaxVerts) modelMaxVerts = dc;
                }
            }
            bool iblActive = false;
            bool shadowActive = false;
            float lvp[16] = {};         // 光空间VP行主序
            float sunView[3] = {0, 0, 0};
            bool sunOverride = false;
            if (modelType >= 0 && (modelMaxVerts > 0 || anySceneModel)) {
                const modelibl::Settings& mset = modelibl::settings();
                // ---- IBL: 全局开 → bake环境cubemap (天空环境光随天气模型,
                //      不依赖云彩线框#9750; 关闭/失败→纯色ambient回退) ----
                ID3D11ShaderResourceView* envSrv = nullptr;
                if (mset.iblEnabled.load()) {
                    static long long s_iblFrame = 0;
                    const weather::State& st = weather::state();
                    if (modelibl::main().maybeBake(
                            g_dx11.device, ctx, st.sunDir,
                            weather::params().turbidity, st.moonColor,
                            st.moonI, ++s_iblFrame)) {
                        envSrv = modelibl::main().srv();
                        iblActive = true;
                    }
                }
                // ---- 光源方向(视空间=世界px域轴向一致): ----
                // 默认=模型首类型typeLight(roll/pitch, 与VS/FS同构A/B公式);
                // sunFromWeather开=weather太阳(世界→视=Z翻转)
                float Lv[3];
                sunOverride = mset.sunFromWeather.load() != 0;
                if (sunOverride) {
                    const float* sd = weather::state().sunDir;
                    Lv[0] = sd[0]; Lv[1] = sd[1]; Lv[2] = -sd[2];
                    sunView[0] = Lv[0]; sunView[1] = Lv[1]; sunView[2] = Lv[2];
                } else {
                    const float roll = typeLight_[modelType][0];
                    const float pitch = typeLight_[modelType][1];
                    const float rr = roll * (3.14159265358979f / 180.0f);
                    const float pr = pitch * (3.14159265358979f / 180.0f);
                    const float cr = std::cos(rr), sr = std::sin(rr);
                    const float A[3] = {cr * 0.3f - sr * 0.4f,
                                        sr * 0.3f + cr * 0.4f, 0.8f};
                    const float B[3] = {-cr, sr, 0.0f};
                    const float cp = std::cos(pr), sp2 = std::sin(pr);
                    Lv[0] = cp * A[0] + sp2 * B[0];
                    Lv[1] = cp * A[1] + sp2 * B[1];
                    Lv[2] = cp * A[2] + sp2 * B[2];
                }
                float ll = std::sqrt(Lv[0] * Lv[0] + Lv[1] * Lv[1] +
                                     Lv[2] * Lv[2]);
                if (ll > 1e-5f) {
                    Lv[0] /= ll; Lv[1] /= ll; Lv[2] /= ll;
                } else {
                    Lv[0] = 0.3f; Lv[1] = 0.4f; Lv[2] = 0.8f;
                }
                if (sunOverride) {
                    sunView[0] = Lv[0]; sunView[1] = Lv[1]; sunView[2] = Lv[2];
                }
                // ---- 光空间正交箱(世界px域: 原点=屏心, y上, z朝相机) ----
                // xy半幅=屏对角/2(覆盖任意光向旋转), z半幅=camH(模型mesh
                // z向偏移裕量; cameraDist=camH*2与VS同式)
                const float worldH = (worldH_ > 0) ? worldH_ : (float)screenH_;
                const float worldW = (worldW_ > 0) ? worldW_ : (float)screenW_;
                const float camH = std::max(worldH, (float)screenH_);
                const float halfR =
                    0.5f * std::sqrt(worldW * worldW + worldH * worldH);
                {
                    float up[3] = {0.0f, 1.0f, 0.0f};
                    if (std::fabs(Lv[1]) > 0.99f) { up[0] = 1.0f; up[1] = 0.0f; }
                    float rx = up[1] * Lv[2] - up[2] * Lv[1];
                    float ry = up[2] * Lv[0] - up[0] * Lv[2];
                    float rz = up[0] * Lv[1] - up[1] * Lv[0];
                    float rl = std::sqrt(rx * rx + ry * ry + rz * rz);
                    if (rl < 1e-5f) { rx = 1; ry = 0; rz = 0; rl = 1; }
                    rx /= rl; ry /= rl; rz /= rl;
                    float ux = Lv[1] * rz - Lv[2] * ry;
                    float uy = Lv[2] * rx - Lv[0] * rz;
                    float uz = Lv[0] * ry - Lv[1] * rx;
                    const float ir = 1.0f / halfR;
                    const float iz = 1.0f / (2.0f * camH);
                    lvp[0] = rx * ir; lvp[1] = ry * ir; lvp[2] = rz * ir; lvp[3] = 0.0f;
                    lvp[4] = ux * ir; lvp[5] = uy * ir; lvp[6] = uz * ir; lvp[7] = 0.0f;
                    lvp[8] = -Lv[0] * iz; lvp[9] = -Lv[1] * iz; lvp[10] = -Lv[2] * iz;
                    lvp[11] = 0.5f;
                    lvp[12] = 0.0f; lvp[13] = 0.0f; lvp[14] = 0.0f; lvp[15] = 1.0f;
                }
                // ---- 阴影caster pass(全局开+资源就绪) ----
                if (mset.shadowEnabled.load() &&
                    gpu_->ensureModelShadow()) {
                    ctx->ClearDepthStencilView(gpu_->modelShadowDsv,
                                               D3D11_CLEAR_DEPTH, 1.0f, 0);
                    D3D11_VIEWPORT svp1024 = {0, 0, 1024.0f, 1024.0f, 0.0f, 1.0f};
                    ctx->RSSetViewports(1, &svp1024);
                    ctx->OMSetRenderTargets(0, nullptr, gpu_->modelShadowDsv);
                    ctx->OMSetDepthStencilState(gpu_->dsTestLequalWrite, 0);
                    ctx->OMSetBlendState(gpu_->bsNone, nullptr, 0xFFFFFFFF);
                    ctx->RSSetState(gpu_->rsShadowCull);
                    ctx->PSSetShader(nullptr, nullptr, 0);   // depth-only无FS
                    if (modelMaxVerts > 0) {     // 旧mesh域模型(meshVS caster)
                        memcpy(mp.uShadowVP, lvp, sizeof(lvp));
                        mp.uCurrentType = -4;                // caster模式(VS过滤beh17/18)
                        uploadCb(gpu_->cbMeshVS, &mp, sizeof(mp));
                        ctx->DrawInstanced(modelMaxVerts, drawMeshPad_, 0, 0);
                    }
                    // #2772: sceneModel类型 caster — drawInstances(uPass=3,
                    // 光空间VP=帧常量b0, 每实例=活粒子, VS过滤类型/变体)
                    if (anySceneModel && drawMeshPad_ > 0 &&
                        gpu_->particleSrvFloat && gpu_->emitters.srv &&
                        gpu_->meshIdx.srv && gpu_->cbSkinVS) {
                        gpuscene::SceneGpu::FrameData b0c = {};
                        b0c.camDir[2] = 1.0f;
                        memcpy(b0c.lightVP, lvp, sizeof(lvp));
                        gpuscene::SceneGpu::InstanceExternal extc = {};
                        extc.instIdxSrv = gpu_->meshIdx.srv;
                        extc.instPoolSrv = gpu_->particleSrvFloat;
                        extc.emittersSrv = gpu_->emitters.srv;
                        extc.boneSrv = gpu_->boneSrv;
                        extc.cbSkin = gpu_->cbSkinVS;
                        TypeTablesE ttC;
                        fillTypeTablesE(ttC);
                        const float camDistC = camH * 2.0f;
                        for (int t = 0; t < kMaxParticleTypes; ++t) {
                            if ((mask & (1ull << t)) == 0) continue;
                            auto* asset = particles::sceneModelOf(t);
                            if (!asset || !asset->gpu) continue;
                            for (size_t vi = 0; vi < asset->variants.size();
                                 ++vi) {
                                if (asset->variants[vi].subs.empty()) continue;
                                gpuscene::SceneGpu::InstCB b2c = {};
                                b2c.type = t;
                                b2c.variant = (int)vi;
                                b2c.texBase = ttC.texBase[t];
                                b2c.emCount = emitterWindCount_;
                                b2c.screenW = (float)screenW_;
                                b2c.screenH = (float)screenH_;
                                b2c.camDist = camDistC;
                                b2c.scale = asset->variants[vi].scale;
                                b2c.center[0] = asset->variants[vi].center[0];
                                b2c.center[1] = asset->variants[vi].center[1];
                                b2c.center[2] = asset->variants[vi].center[2];
                                b2c.skeletal = asset->skeletal ? 1 : 0;
                                asset->gpu->drawInstances(
                                    ctx, b0c, b2c, extc,
                                    asset->variants[vi].subs.data(),
                                    (int)asset->variants[vi].subs.size(),
                                    drawMeshPad_, gpu_->modelShadowDsv);
                            }
                        }
                    }
                    shadowActive = true;
                }
                // ---- 恢复主链路状态(bake/caster改过VS/PS/OM/RS/viewport/拓扑) ----
                ctx->VSSetShader(gpu_->meshVS, nullptr, 0);
                ctx->PSSetShader(gpu_->meshPS, nullptr, 0);
                ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                ctx->RSSetState(gpu_->rsCullNone);
                ctx->OMSetRenderTargets(2, rtvs, gpu_->rtDsv);
                ctx->RSSetViewports(1, &vp);
                ctx->OMSetBlendState(gpu_->bsOverPremult, nullptr, 0xFFFFFFFF);
                ctx->OMSetDepthStencilState(gpu_->dsTestLequalNoWrite, 0);
                // ---- FS常量 + SRV(t45环境/t46深度) ----
                const float iblStr = mset.iblStrength.load();
                mf.uModelIbl = mkF4(iblActive ? 1.0f : 0.0f,
                                    iblActive ? (iblStr < 0.0f ? 0.0f : iblStr)
                                              : 0.0f,
                                    0.0f, 0.0f);
                mf.uShadowCtl = mkF4(shadowActive ? 1.0f : 0.0f,
                                     mset.shadowStrength.load(), camH * 2.0f,
                                     0.0f);
                memcpy(mf.uShadowVP, lvp, sizeof(lvp));
                mf.uSunOverride = mkF4(sunView[0], sunView[1], sunView[2],
                                       sunOverride ? 1.0f : 0.0f);
                memcpy(mp.uShadowVP, lvp, sizeof(mp.uShadowVP));
                mp.uCurrentType = -1;    // 后续pass自设, 复位安全值
                ctx->PSSetShaderResources(dxb::kTModelEnvRad, 1, &envSrv);
                ID3D11ShaderResourceView* shSrv =
                    shadowActive ? gpu_->modelShadowSrv : nullptr;
                ctx->PSSetShaderResources(dxb::kTModelShadow, 1, &shSrv);
                // #2772: 暴露给场景实例pass(作用域提升)
                smIblActive = iblActive;
                smShadowActive = shadowActive;
                memcpy(smLvp, lvp, sizeof(smLvp));
                smEnvSrv = envSrv;   // 主链路t45同绑(场景pass ext传引用)
                smShadowSrv = shSrv;
            }
        }

        // ===== #2772 Pass 1aSM: 场景实例pass — 统一管线模型彩色绘制 =====
        // sceneModel类型(vs/fs_scene_mesh粒子实例模式, gpu_scene查看器管线):
        // 每类型每变体一次drawInstances(实例=meshIdx紧凑表中的活粒子,
        // VS按类型/变体过滤; pass0不透明写深→pass1透明硬texel写深→
        // pass2软alpha只测)。深度域=粒子RT标准zNdc(zn=0.08·D/zf=2·D,
        // 与鱼/雹真深度pass同域)。清深度: 模型自遮挡像素级正确(与鱼pass
        // 同语义), 此前pass颜色已入色缓冲不受影响, 后续透明pass不测深度。
        {
            bool anySM = false;
            auto& regSM = ParticleRegistry::instance();
            for (int t = 0; t < kMaxParticleTypes; ++t) {
                if ((mask & (1ull << t)) == 0) continue;
                if (regSM.sceneModelOf(t) && particles::sceneModelOf(t)) {
                    anySM = true;
                    break;
                }
            }
            if (anySM && drawMeshPad_ > 0 && gpu_->particleSrvFloat &&
                gpu_->emitters.srv && gpu_->meshIdx.srv && gpu_->cbSkinVS &&
                gpu_->rtDsv) {
                // 帧常量b0(实例模式): uVP不消费; camDir=(0,0,1)(视空间);
                // 光参数per-instance覆盖(帧级默认=首类型typeLight出厂值)
                int smType0 = -1;
                for (int t = 0; t < kMaxParticleTypes; ++t) {
                    if ((mask & (1ull << t)) == 0) continue;
                    if (regSM.sceneModelOf(t) && particles::sceneModelOf(t)) {
                        smType0 = t;
                        break;
                    }
                }
                gpuscene::SceneGpu::FrameData b0 = {};
                b0.camDir[0] = 0.0f; b0.camDir[1] = 0.0f; b0.camDir[2] = 1.0f;
                b0.light[0] = typeLight_[smType0][0];
                b0.light[1] = typeLight_[smType0][1];
                b0.light[2] = typeLight_[smType0][2];
                b0.light[3] = envAmbientCoef_;
                b0.env[0] = envAmbientR_;
                b0.env[1] = envAmbientG_;
                b0.env[2] = envAmbientB_;
                b0.norm[2] = 40.0f;    // normalFreq出厂(fs法线扰动频率)
                b0.norm[3] = 0.06f;    // specScale出厂(pbr_core高光)
                b0.pbr2[0] = 0.0f;     // metallic=0(材质表原生roughness)
                b0.pbr2[1] = 0.5f;     // alphaCutoff
                b0.pbr3[3] = 1.0f;     // instanceMode=1(实例分支开关)
                memcpy(b0.lightVP, smLvp, sizeof(smLvp));
                const modelibl::Settings& msetSM = modelibl::settings();
                b0.ibl[0] = smIblActive ? 1.0f : 0.0f;
                b0.ibl[1] = smIblActive ? msetSM.iblStrength.load() : 0.0f;
                b0.ibl[2] = smShadowActive ? 1.0f : 0.0f;
                b0.ibl[3] = msetSM.shadowStrength.load();
                gpuscene::SceneGpu::InstanceExternal ext = {};
                ext.instIdxSrv = gpu_->meshIdx.srv;
                ext.instPoolSrv = gpu_->particleSrvFloat;
                ext.emittersSrv = gpu_->emitters.srv;
                ext.boneSrv = gpu_->boneSrv;
                ext.cbSkin = gpu_->cbSkinVS;
                ext.envRadSrv = smEnvSrv;
                ext.shadowSrv = smShadowSrv;
                TypeTablesE ttSM;
                fillTypeTablesE(ttSM);
                const float worldHsm =
                    (worldH_ > 0) ? (float)worldH_ : (float)screenH_;
                const float camHsm =
                    std::max(worldHsm, (float)screenH_);
                const float camDistSM = camHsm * 2.0f;
                // 深度: 清stale跨帧深度(模型自遮挡LEQUAL语义, 鱼pass同源)
                ctx->ClearDepthStencilView(gpu_->rtDsv,
                                           D3D11_CLEAR_DEPTH |
                                               D3D11_CLEAR_STENCIL,
                                           1.0f, 0);
                // OM/viewport保持主链路(rtvs+rtDsv+vp, bsOverPremult);
                // 深度状态由drawInstances内部按pass切换(写深LEQUAL/只测)
                ctx->OMSetDepthStencilState(gpu_->dsTestLequalNoWrite, 0);
                for (int t = 0; t < kMaxParticleTypes; ++t) {
                    if ((mask & (1ull << t)) == 0) continue;
                    auto* asset = particles::sceneModelOf(t);
                    if (!asset || !asset->gpu) continue;
                    for (size_t vi = 0; vi < asset->variants.size(); ++vi) {
                        if (asset->variants[vi].subs.empty()) continue;
                        gpuscene::SceneGpu::InstCB b2 = {};
                        b2.type = t;
                        b2.variant = (int)vi;
                        b2.texBase = ttSM.texBase[t];
                        b2.emCount = emitterWindCount_;
                        b2.screenW = (float)screenW_;
                        b2.screenH = (float)screenH_;
                        b2.camDist = camDistSM;
                        b2.scale = asset->variants[vi].scale;
                        b2.center[0] = asset->variants[vi].center[0];
                        b2.center[1] = asset->variants[vi].center[1];
                        b2.center[2] = asset->variants[vi].center[2];
                        b2.skeletal = asset->skeletal ? 1 : 0;
                        asset->gpu->drawInstances(
                            ctx, b0, b2, ext,
                            asset->variants[vi].subs.data(),
                            (int)asset->variants[vi].subs.size(),
                            drawMeshPad_, nullptr);
                    }
                }
                // 归位主链路深度状态(后续pass期望不测不写)
                ctx->OMSetDepthStencilState(gpu_->dsTestOffNoWrite, 0);
                ctx->VSSetShader(gpu_->meshVS, nullptr, 0);
                ctx->PSSetShader(gpu_->meshPS, nullptr, 0);
                ctx->IASetPrimitiveTopology(
                    D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            }
        }

        // ===== Pass 1a0S: #2343 查看器AA — 静态mesh域(行为域17)在场时opq族超采样 =====
        // 语义对齐AA=关路径: 超采样RT内以opq pass同款uCurrentType=-3(alpha≥0.5
        // 分流+清深+LEQUAL写深)绘制**全部depthMode类型**(仅beh17在场才激活),
        // box resolve回主RT后常规opq pass整体跳过(防双绘); merged pass保持
        // 原样 — VS -1模式对opqMesh天然剔除, 半透明部分仍走无深度over
        // =AA关时语义零漂移(旧gpuscene #2055"渲染ss倍后box下采样"语义迁移)。
        bool vSsActive = false;
        {
            int vSsN = 1, opqMax = 0;
            bool hasBeh17 = false;
            const int ssReq = viewerAaScale_.load(std::memory_order_relaxed);
            if (ssReq > 1) {
                auto& regSs = ParticleRegistry::instance();
                for (int t = 0; t < kMaxParticleTypes; t++) {
                    if (meshCounts_[t] <= 0 || (mask & (1ull << t)) == 0) continue;
                    // #2597 B1防御: t5/12/16已移出meshIdx(per-type专批),
                    // 本pass画meshIdx — 即使未来开depthMode也不在此绘
                    if (t == 3 || t == 5 || t == 8 || t == 9 || t == 10 ||
                        t == 12 || t == 13 || t == 14 || t == 15 || t == 16) continue;
                    if (regSs.behaviorOf(t) == 6) continue;
                    if (!regSs.meshDepthModeOf(t)) continue;
                    if (regSs.behaviorOf(t) == kBehaviorStaticMesh) hasBeh17 = true;
                    int dc = (meshVarMaxVerts_[t] > 0) ? meshVarMaxVerts_[t]
                                                       : meshCounts_[t];
                    if (dc > opqMax) opqMax = dc;
                }
                // D3D11纹理尺寸上限把关 — 超限回落常规通道(不超采样)
                if (hasBeh17 && opqMax > 0) {
                    if ((long long)gpu_->rtW * ssReq <= 16384LL &&
                        (long long)gpu_->rtH * ssReq <= 16384LL)
                        vSsN = ssReq;
                }
                if (vSsN > 1) {
                    gpu_->ensureSupersampleRT(gpu_->rtW * vSsN, gpu_->rtH * vSsN, vSsN);
                    if (!gpu_->ssBroken && gpu_->ssRtv && gpu_->ssDsv && gpu_->ssSrv &&
                        gpu_->boxVS && gpu_->boxPS && gpu_->cbBox) {
                        vSsActive = true;
                        const int bw = gpu_->rtW * vSsN, bh = gpu_->rtH * vSsN;
                        ID3D11RenderTargetView* ssRtvs[1] = {gpu_->ssRtv};
                        ctx->OMSetRenderTargets(1, ssRtvs, gpu_->ssDsv);
                        D3D11_VIEWPORT vpS = {0, 0, (FLOAT)bw, (FLOAT)bh, 0.0f, 1.0f};
                        ctx->RSSetViewports(1, &vpS);
                        float kc[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                        ctx->ClearRenderTargetView(gpu_->ssRtv, kc);
                        ctx->ClearDepthStencilView(gpu_->ssDsv,
                                D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.0f, 0);
                        // opq同款: 预乘over + LEQUAL写深(材质组间像素级遮挡)
                        ctx->OMSetBlendState(gpu_->bsOverPremult, nullptr, 0xFFFFFFFF);
                        ctx->OMSetDepthStencilState(gpu_->dsTestLequalWrite, 0);
                        mp.uCurrentType = -3;
                        mf.uPaperDepthPass = 2;
                        uploadCb(gpu_->cbMeshVS, &mp, sizeof(mp));   // uScreenSize=主RT尺寸(数据域) — 映射不变
                        uploadCb(gpu_->cbMeshFS, &mf, sizeof(mf));
                        // #2485: 实例数=drawMeshPad_(哨兵范围) — 快照滞后帧不截断
                        ctx->DrawInstanced(opqMax, drawMeshPad_, 0, 0);
                        mf.uPaperDepthPass = 0;
                        uploadCb(gpu_->cbMeshFS, &mf, sizeof(mf));
                        // box resolve → 主RT(premult over; 离屏透明区dst直通)
                        BoxResolveCB bcb = {};
                        bcb.uN = vSsN;
                        bcb.uSrcSize[0] = (float)bw; bcb.uSrcSize[1] = (float)bh;
                        uploadCb(gpu_->cbBox, &bcb, sizeof(bcb));
                        ctx->OMSetRenderTargets(1, &gpu_->rtv, nullptr);
                        D3D11_VIEWPORT vpR = {0, 0, (FLOAT)gpu_->rtW, (FLOAT)gpu_->rtH, 0.0f, 1.0f};
                        ctx->RSSetViewports(1, &vpR);
                        ctx->OMSetDepthStencilState(gpu_->dsTestOffNoWrite, 0);
                        ctx->VSSetShader(gpu_->boxVS, nullptr, 0);
                        ctx->PSSetShader(gpu_->boxPS, nullptr, 0);
                        ctx->PSSetConstantBuffers(1, 1, &gpu_->cbBox);
                        ID3D11ShaderResourceView* t0s = gpu_->ssSrv;
                        ctx->PSSetShaderResources(0, 1, &t0s);
                        ctx->Draw(3, 0);
                        // 恢复主链路状态(mesh程序/cb/OM/viewport — 后续pass依赖)
                        ID3D11ShaderResourceView* nullSrv = nullptr;
                        ctx->PSSetShaderResources(0, 1, &nullSrv);
                        uploadCb(gpu_->cbMeshVS, &mp, sizeof(mp));
                        uploadCb(gpu_->cbMeshFS, &mf, sizeof(mf));
                        ctx->OMSetRenderTargets(2, rtvs, gpu_->rtDsv);
                        ctx->RSSetViewports(1, &vp);
                        ctx->OMSetDepthStencilState(gpu_->dsTestLequalNoWrite, 0);
                        ctx->VSSetShader(gpu_->meshVS, nullptr, 0);
                        ctx->PSSetShader(gpu_->meshPS, nullptr, 0);
                    }
                }
            }
        }

        // 鱼群水波折射 (mode4固定位置) — 直采自有水波sim纹理 (零CPU上传)
        // 驱动模拟: 消费DX转发落点 + updateSim×1 (无水波emitter时零开销跳过)
        rippleStepSim();
        {
        const bool rAct = rippleSimReady_ && queryRippleActive();
        ID3D11ShaderResourceView* srv37 = rAct ? gpu_->rippleSrv[rippleRead_] : nullptr;
        ctx->VSSetShaderResources(dxb::kTRippleHF, 1, &srv37);
        // #11328 波面信息图(VS): 浮力物体波峰遮挡判定 (FFT结果直读)
        ID3D11ShaderResourceView* srvOcM = gpu_->extOceanSurfSrv;
        ctx->VSSetShaderResources(dxb::kTVsOceanSurf, 1, &srvOcM);
            // ⚠父事务裁定#3: GL program级绑定VS/PS共享 — fs_particle_mesh.hlsl
            //   亦声明t37 uRippleHF(鱼折射), PS侧须同绑(GL单绑双消费等价)
            ctx->PSSetShaderResources(dxb::kTRippleHF, 1, &srv37);
            // B=[水波透视vfxE, 折射幅度perturbance, 0, 0] (main_dx11同源传入)
            dxb::F4 rB = mkF4(ripplePersp_, ripplePerturbance_, 0.0f, 0.0f);
            // C=[windDirX, windDirY, windAmp, 0] (风生微波, dx11ripples同源)
            dxb::F4 rC = mkF4(rippleWindDirX_, rippleWindDirY_, rippleWindAmp_, 0.0f);
            dxb::F4 rD = mkF4(rippleTurbAmp_, rippleWindPhase_, rippleTurbPhase_, rippleGustAmp_);
            // E=[0,0,active,0] (sim域=全FBO, VS直接由uScreenSize换算UV)
            dxb::F4 rE = mkF4(0.0f, 0.0f, rAct ? 1.0f : 0.0f, 0.0f);
            mp.uRippleB = rB; mp.uRippleC = rC; mp.uRippleD = rD; mp.uRippleE = rE;
            mf.uRippleB = rB; mf.uRippleC = rC; mf.uRippleD = rD; mf.uRippleE = rE;
        }
        uploadCb(gpu_->cbMeshVS, &mp, sizeof(mp));
        uploadCb(gpu_->cbMeshFS, &mf, sizeof(mf));

        // Pass 1a0: 雪雹(t8)专属通道 — flake/hail两独立列表两draw
        // (#2527性能根修: 旧实现两sub-pass各画 435顶点×全t8 pad —
        //   雪flake只需6顶点(billboard quad), mesh子pass对纯雪场景100%浪费,
        //   且每个被丢弃顶点仍跑哨兵/寿命/变体表寻址早退链(~12次SSBO加载);
        //   雪 I=1.0 ~15K活时≈7M次VS调用/帧=帧率暴跌根因。拆分后:
        //   flake=6顶点/实例×drawFlakePad_, hail=meshVarMaxVerts_[8]/实例×
        //   drawHailPad_, 雪/雹混合场景互不交叉)
        //   flake是平面billboard无立体遮挡语义 → 独立无深度通道;
        //   冰雹/陨石mesh(hv4-9)保留写深度(立体遮挡fish语义不变)。
        ctx->OMSetBlendState(gpu_->bsOverPremult, nullptr, 0xFFFFFFFF);
        // #2597 B2: per-type宿主绑定helper — 专批换宿主VS/PS(单源特化),
        // null回退uber; restore归位(mega残/caster等后续pass依赖uber)
        // FCC_MESH_HOST=0回滚通道(同FCC_EMIT_SPLIT模式): 不bind不编译=恒uber
        auto meshHostBind = [&](int t) {
            if (!meshHostOn()) return;
            ensureMeshHostDX(t);
            ID3D11VertexShader* vs =
                gpu_->meshVSByType[t] ? gpu_->meshVSByType[t] : gpu_->meshVS;
            ID3D11PixelShader* ps =
                gpu_->meshPSByType[t] ? gpu_->meshPSByType[t] : gpu_->meshPS;
            if (vs && ps) {
                ctx->VSSetShader(vs, nullptr, 0);
                ctx->PSSetShader(ps, nullptr, 0);
            }
        };
        auto meshHostRestore = [&]() {
            ctx->VSSetShader(gpu_->meshVS, nullptr, 0);
            ctx->PSSetShader(gpu_->meshPS, nullptr, 0);
        };
        if (meshCounts_[8] > 0 && (mask & (1ull << 8)) != 0) {
            const int hailDV = (meshVarMaxVerts_[8] > 0) ? meshVarMaxVerts_[8]
                                                         : meshCounts_[8] / 10;
            meshHostBind(8);   // #2597 B2: 雪雹宿主(vs_mesh_snow)

            // ── 子pass A: 雪flake billboard (flakeIdx专属列表) — 无深度测试/写入 ──
            if (drawFlakePad_ > 0) {
                ctx->VSSetShaderResources(dxb::kTMeshIdx, 1, &gpu_->flakeIdx.srv);
                mp.uCurrentType = 8;
                mp.uHailPassMode = 1;
                uploadCb(gpu_->cbMeshVS, &mp, sizeof(mp));
                ctx->OMSetDepthStencilState(gpu_->dsTestOffNoWrite, 0);
                ctx->DrawInstanced(6, drawFlakePad_, 0, 0);
                mp.uHailPassMode = 0;
                uploadCb(gpu_->cbMeshVS, &mp, sizeof(mp));
            }

            // ── 子pass B: 冰雹/陨石mesh (hailIdx专属列表) — 关深度测试
            //    (stale深度毒害同源) 但保留深度写入 → 后续fish pass深度测试
            //    仍被球体遮挡 ──
            if (drawHailPad_ > 0) {
                ctx->VSSetShaderResources(dxb::kTMeshIdx, 1, &gpu_->hailIdx.srv);
                mp.uCurrentType = 8;
                mp.uHailPassMode = 2;
                uploadCb(gpu_->cbMeshVS, &mp, sizeof(mp));
                ctx->OMSetDepthStencilState(gpu_->dsTestOffWrite, 0);
                ctx->DrawInstanced(hailDV, drawHailPad_, 0, 0);
                mp.uHailPassMode = 0;
                uploadCb(gpu_->cbMeshVS, &mp, sizeof(mp));
            }
            ctx->OMSetDepthStencilState(gpu_->dsTestLequalNoWrite, 0); // 恢复给fish pass深度测试(GL depthWasOn=true)
            ctx->VSSetShaderResources(dxb::kTMeshIdx, 1, &gpu_->meshIdx.srv);
            meshHostRestore();   // #2597 B2: 归位uber
        }

        // Pass 1a00: 鱼群(t6)专属通道 — 复刻冰雹机制: meshIdx共享链(sort/sentinel)
        // 对新类型在部分帧序下不稳定导致整鱼不可见; fishIdx由compact直写不受
        // sort影响, 直绘最稳。守卫=行为域6的全部类型(registry查表: 内置鱼群+
        // 动态注册鱼类别); draw=max(各鱼类单变体展开顶点数);
        // 动态鱼已在VS合并pass剔除(防双绘)
        bool anyFishPass = false;
        int fishDrawVerts = 0;
        {
            auto& fishReg = ParticleRegistry::instance();
            for (int t = 0; t < kMaxParticleTypes; t++) {
                if (t != 6 && fishReg.behaviorOf(t) != 6) continue;
                if (meshCounts_[t] > 0 && (mask & (1ull << t)) != 0) {
                    anyFishPass = true;
                    int dc = (meshVarMaxVerts_[t] > 0) ? meshVarMaxVerts_[t]
                                                       : meshCounts_[t] / 10;
                    if (dc > fishDrawVerts) fishDrawVerts = dc;
                }
            }
        }
        if (anyFishPass) {
            // 临时把鱼群专属列表fishIdx(t10)绑到t6供VS读取, 画完恢复
            ctx->VSSetShaderResources(dxb::kTMeshIdx, 1, &gpu_->fishIdx.srv);
            meshHostBind(6);   // #2597 B2: 鱼宿主(VS_HOST_FISH保动态鱼ti)
            mp.uCurrentType = -2;   // -2=鱼类专属pass混合模式(VS按粒子type寻址, 豁免动态鱼剔除)
            uploadCb(gpu_->cbMeshVS, &mp, sizeof(mp));
            ctx->OMSetBlendState(gpu_->bsOverPremult, nullptr, 0xFFFFFFFF);
            // ── 鱼pass真z-test ──
            // ①清深度: 消stale跨帧深度毒害(旧帧鱼位置≠新帧, LEQUAL下边缘残迹闪烁;
            //   冰雹跨类型遮挡语义让位于鱼自身像素级正确遮挡)
            // ②显式enable test+LEQUAL+写深度: 背腹片投影重叠/鳍根埋入/眼球嵌体的
            //   真实像素遮挡, 配合FS背面剔除双保险
            ctx->ClearDepthStencilView(gpu_->rtDsv,
                                       D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.0f, 0);
            ctx->OMSetDepthStencilState(gpu_->dsTestLequalWrite, 0);
            // 绘制范围=各鱼类最大单变体展开顶点数 (VS按粒子type+texIdxF偏移+nv裁剪)
            // #2485: 实例数=drawFishPad_(哨兵范围) — 快照滞后帧不截断
            ctx->DrawInstanced(fishDrawVerts, drawFishPad_, 0, 0);
            ctx->OMSetDepthStencilState(gpu_->dsTestOffNoWrite, 0); // 恢复透明pass默认(不测不写)
            ctx->VSSetShaderResources(dxb::kTMeshIdx, 1, &gpu_->meshIdx.srv);
            meshHostRestore();   // #2597 B2: 归位uber
        }
        // ===== Pass 1a00c: 不透明mesh类型真深度通道 (per-type数据驱动,
        // registry set_mesh_depth_mode=1; 先例=鱼pass/纸片Pass 1a01) =====
        // 场景: 静态布局粒子(如棋盘格)排序键(-z)全等 → bitonic结果随compact
        // 顺序逐帧翻转 → 粒子间交替覆盖遮挡错乱。本pass对该类类型的不透明
        // 粒子(VS按alpha≥0.5分流, uCurrentType=-3)清深度+LEQUAL+写深度
        // 硬遮挡=顺序无关像素级正确; 半透明粒子(玻璃等)仍走Pass 1a透明
        // 混合(材质透明度自动分流, 材质切换零同步)。放在合并pass前: 透明
        // 粒子(云雾/fx)后画恒浮于不透明块上, 层序语义与既有pass一致。
        {
            // #2343: Pass1a0S超采样激活时opq族已整体画入离屏RT并box合成,
            // 本pass整体跳过(防双绘); 未激活时(AA=关/程序未就位)原样直绘
            if (vSsActive) {
                mp.uCurrentType = -1;
                uploadCb(gpu_->cbMeshVS, &mp, sizeof(mp));
            } else {
            int opqDraw = 0;
            bool anyOpq = false;
            auto& regOpq = ParticleRegistry::instance();
            for (int t = 0; t < kMaxParticleTypes; t++) {
                if (meshCounts_[t] <= 0 || (mask & (1ull << t)) == 0) continue;
                // 专属pass类型/行为域6鱼不参与(自有深度通道);
                // #2597 B1防御: t5/12/16已移出meshIdx(per-type专批)
                if (t == 3 || t == 5 || t == 8 || t == 9 || t == 10 || t == 12 ||
                    t == 13 || t == 14 || t == 15 || t == 16) continue;
                if (regOpq.behaviorOf(t) == 6) continue;
                // #2600: t2轻飘物在场即激活 — VS端按变体域(v6-8气球,
                // texIdx 28-30)分流, 蒲公英/羽毛/泡泡/碎片仍走透明pass
                if (!regOpq.meshDepthModeOf(t) && t != 2) continue;
                anyOpq = true;
                int dc = (meshVarMaxVerts_[t] > 0) ? meshVarMaxVerts_[t]
                                                   : meshCounts_[t];
                if (dc > opqDraw) opqDraw = dc;
            }
            if (anyOpq) {
                mp.uCurrentType = -3;
                mf.uPaperDepthPass = 2;
                uploadCb(gpu_->cbMeshVS, &mp, sizeof(mp));
                uploadCb(gpu_->cbMeshFS, &mf, sizeof(mf));
                ctx->OMSetBlendState(gpu_->bsOverPremult, nullptr, 0xFFFFFFFF);
                ctx->ClearDepthStencilView(gpu_->rtDsv,
                                           D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.0f, 0);
                ctx->OMSetDepthStencilState(gpu_->dsTestLequalWrite, 0);
                // GPU-driven: 实例数=drawMeshPad_(#2485哨兵范围, 快照滞后帧不截断), VS按-3+alpha分流裁剪
                ctx->DrawInstanced(opqDraw, drawMeshPad_, 0, 0);
                ctx->OMSetDepthStencilState(gpu_->dsTestOffNoWrite, 0);
                mp.uCurrentType = -1;
                mf.uPaperDepthPass = 0;
                uploadCb(gpu_->cbMeshVS, &mp, sizeof(mp));
                uploadCb(gpu_->cbMeshFS, &mf, sizeof(mf));
            }
            }
        }
        // Pass 1a: 单draw-call渲染所有mesh类型 (shader中按粒子type自动选择mesh范围)
        // 合并前: 每种type一个draw call (最多9个), 合并后: 1个 draw call
        ctx->OMSetBlendState(gpu_->bsOverPremult, nullptr, 0xFFFFFFFF);
        // 透明面Z-sort — 关闭深度写入(避免透明面闪烁)
        // 昆虫翅膀绘制顺序由mesh顶点顺序保证: 后翅先画→前翅后画→前翅覆盖
        ctx->OMSetDepthStencilState(gpu_->dsTestOffNoWrite, 0);
        {
            // 计算Pass 1a需要渲染的最大顶点数 (合并变体type取单variant数)
            int maxDraw = 0;
            auto& regMerge = ParticleRegistry::instance();
            for (int t = 0; t < kMaxParticleTypes; t++) {
                if (meshCounts_[t] <= 0) continue;
                // t6鱼群改走mesh pass, 从排他列表移除 (t8仍由深度pass专属绘制)
                // t3纸片移出合并pass → 下方Pass 1a01真深度通道(防排序翻转闪烁)
                // #2597 B1: t5鸟/t16虫移出合并pass → Pass 1a02 per-type
                //   专批(typeIdx四域并置列表+排序+专属draw)
                // #2641: t12烟雾拆两组 — 云组(texIdx<127)落meshIdx参与本pass;
                //   烟组(>=127)仍在Pass 1a02烟雾专批, VS -1模式只画meshIdx实例
                //   → 烟组零双绘, t12不再整体跳过(否则纯云场景maxDraw=0隐形)
                if (t == 3 || t == 5 || t == 8 || t == 9 || t == 10 ||
                    t == 13 || t == 14 || t == 15 || t == 16) continue;
                // 行为域6(内置t6+动态鱼类别)全由鱼类专属pass(真z-test)绘制,
                // 合并pass(无深度)再画一遍=远侧胸鳍/尾盖回身体上方(深度错乱) → 统一排除
                // (动态bh5/12/16不排除: B1分类键=内置id, 动态域类型仍走本pass)
                if (regMerge.behaviorOf(t) == 6) continue;
                if ((mask & (1ull << t)) == 0) continue;
                // #2343: beh17半透明部分(alpha<0.5)仍走本pass(VS -1模式对
                // opqMesh天然剔除, 与AA=关时语义一致零漂移)
                // (#2540) 变体表模式通用判定: draw count=最大单变体顶点数
                // (VS按粒子variant剔除超界顶点)。旧代码仅特判Insect/Bird/
                // Fish/SnowHail四类, 蒲公英(t2, 9变体合并148878顶点)等变体表
                // 类型被漏 → 用了全家族总顶点 → UHD620上每实例148878次VS
                // 调用×250实例×2遍=7440万VS/帧 → pull-model Load慢路径
                // 400ms/帧, fps=3(2080Ti硬件快路径无感)。降7倍+。
                int dc = (meshVarMaxVerts_[t] > 0) ? meshVarMaxVerts_[t]
                                                   : meshCounts_[t];
                if (dc > maxDraw) maxDraw = dc;
            }
            if (maxDraw > 0) {
                // uCurrentType=-1: shader按粒子自身type选择mesh范围
                mp.uCurrentType = -1;
                uploadCb(gpu_->cbMeshVS, &mp, sizeof(mp));

                // === 发光昆虫(isv>=8)光晕溢出: halo遍移Pass 1a02昆虫专批 ===
                // (#2597 B1: 昆虫移出meshIdx — 旧halo遍画全mesh池×maxDraw
                // =蒲公英/羽毛等非发光mesh白付, 现insect域专批天然只含虫)
                // 正常pass (uHaloPass=0): 预乘over绘制
                ctx->OMSetBlendState(gpu_->bsOverPremult, nullptr, 0xFFFFFFFF);
                ctx->DrawInstanced(maxDraw, drawMeshPad_, 0, 0);
            }
        }

        // ===== Pass 1a02: per-mesh-type专批 (#2597 B1) =====
        // bird/insect/smoke独立索引列表(compact分类直写+bitonic排序,
        // band量化+槽位id决胜=输出与初始序无关 → 与旧mega混排输出逐元素
        // 一致)+VS uCurrentType=t专批语义(裁剪ft!=t+寻址ti=t, 纸片t3/雪t8
        // 先例, VS零改动)。顶点数=该类型变体表宽(不再取全池maxDraw),
        // 实例数=专属pad — mega-draw残余实例数与顶点宽双缩减。
        // 绘制序: mega残→bird→insect(halo+正常)→smoke→paper(1a01)
        // =不透明→半透明递增; 烟雾云组变体(#2641旧云雾并入, texIdx<127)沉底键
        // (-z-1e6)恒沉mega残最前先画, 与云团相关层序保持。
        {
            // ── 鸟(t5)专批: 正常遍(预乘over, 无深度测试同旧mega语义) ──
            if (meshCounts_[5] > 0 && (mask & (1ull << 5)) != 0 &&
                drawBirdPad_ > 0) {
                ctx->VSSetShaderResources(dxb::kTMeshIdx, 1,
                                          &gpu_->typeIdxSrv[0]);   // bird域段视图
                meshHostBind(5);   // #2597 B2: 鸟宿主
                mp.uCurrentType = 5;
                uploadCb(gpu_->cbMeshVS, &mp, sizeof(mp));
                // GPU-driven: 实例数=drawBirdPad_(哨兵范围), 顶点=鸟变体表宽
                const int bd = (meshVarMaxVerts_[5] > 0) ? meshVarMaxVerts_[5]
                                                        : meshCounts_[5] / 10;
                ctx->DrawInstanced(bd, drawBirdPad_, 0, 0);
                mp.uCurrentType = -1;
                uploadCb(gpu_->cbMeshVS, &mp, sizeof(mp));
                ctx->VSSetShaderResources(dxb::kTMeshIdx, 1, &gpu_->meshIdx.srv);
                meshHostRestore();   // #2597 B2: 归位uber
            }

            // ── 昆虫(t16)专批: halo遍(glow加色,顶点放大1.4x,仅isv>=8发光
            //    变体)+正常遍 — #10188光晕纯加光不抬RT alpha语义原样迁移 ──
            if (meshCounts_[16] > 0 && (mask & (1ull << 16)) != 0 &&
                drawInsectPad_ > 0) {
                ctx->VSSetShaderResources(dxb::kTMeshIdx, 1,
                                          &gpu_->typeIdxSrv[1]);   // insect域段视图
                meshHostBind(16);   // #2597 B2: 昆虫宿主(含halo遍)
                const int idv = (meshVarMaxVerts_[16] > 0) ? meshVarMaxVerts_[16]
                                                           : meshCounts_[16] / 10;
                mp.uCurrentType = 16;
                // halo遍: uHaloPass=1 → mesh顶点放大1.4x, FS输出halo色;
                // blend=glow加色(RGB加亮+alpha零回写) — 背景全透出=柔亮光晕
                ctx->OMSetBlendState(gpu_->bsGlowAdd, nullptr, 0xFFFFFFFF);
                mp.uHaloPass = 1;
                mf.uHaloPass = 1;
                uploadCb(gpu_->cbMeshVS, &mp, sizeof(mp));
                uploadCb(gpu_->cbMeshFS, &mf, sizeof(mf));
                ctx->DrawInstanced(idv, drawInsectPad_, 0, 0);
                // 正常遍 (uHaloPass=0): 恢复预乘over
                mp.uHaloPass = 0;
                mf.uHaloPass = 0;
                ctx->OMSetBlendState(gpu_->bsOverPremult, nullptr, 0xFFFFFFFF);
                uploadCb(gpu_->cbMeshVS, &mp, sizeof(mp));
                uploadCb(gpu_->cbMeshFS, &mf, sizeof(mf));
                ctx->DrawInstanced(idv, drawInsectPad_, 0, 0);
                mp.uCurrentType = -1;
                uploadCb(gpu_->cbMeshVS, &mp, sizeof(mp));
                ctx->VSSetShaderResources(dxb::kTMeshIdx, 1, &gpu_->meshIdx.srv);
                meshHostRestore();   // #2597 B2: 归位uber
            }

            // ── 烟雾(t12)专批 — (#2669)退役: 旧volBox mesh路径(vs/fs_mesh_smoke)
            // 已删除, t12全变体改走全屏3D体积云管线(S1 splat→S2演化→S3 march
            // →S3b上采样), 见Pass 1a03(纸片pass后); 本块保留位置注释防回退 ──
        }

        // ===== Pass 1a01: 纸片(t3)真深度通道 (防z-fighting) =====
        // 合并pass纯画家算法(cs_mesh_sort键=-z), 深折V形纸片间z接近→排序键
        // 几乎相等→bitonic结果随compact顺序每帧翻转→交替覆盖闪烁。
        // 纸片材质不透明→FS cutout(uPaperDepthPass=1, a<0.5 discard)+写深度
        // 硬遮挡=顺序无关帧间稳定。放合并pass后: 云雾(键-1e6沉底先画)仍在纸片
        // 颜色之下, 层序不变; 叶/瓣(不测深度)被纸片覆盖(罕见同场景, 记录)。
        // draw count=meshCounts_[3]全量: 纸片=单quad+VS shape变换架构(非10变体合并流)
        // #2597 B1: 画typeIdx paper域列表+drawPaperPad_(旧画meshIdx全池×
        // drawMeshPad_, VS按uCurrentType=3裁剪非纸片=白付全池VS调用)
        if (meshCounts_[3] > 0 && (mask & (1ull << 3)) != 0 && drawPaperPad_ > 0) {
            ctx->VSSetShaderResources(dxb::kTMeshIdx, 1,
                                      &gpu_->typeIdxSrv[2]);   // paper域段视图(#2597 B1)
            meshHostBind(3);   // #2597 B2: 纸片宿主
            mp.uCurrentType = 3;
            mf.uPaperDepthPass = 1;
            uploadCb(gpu_->cbMeshVS, &mp, sizeof(mp));
            uploadCb(gpu_->cbMeshFS, &mf, sizeof(mf));
            // 清stale跨帧深度(纸片翻滚每帧位置变, LEQUAL对旧帧深度失败→残迹
            // 丢失, 雪flake同因); 雹/鱼像素已画入颜色缓冲, 清深度不影响
            ctx->ClearDepthStencilView(gpu_->rtDsv,
                                       D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.0f, 0);
            ctx->OMSetDepthStencilState(gpu_->dsTestLequalWrite, 0);
            // GPU-driven: 实例数=drawPaperPad_(哨兵范围), VS按uCurrentType=3寻址
            // draw count: 变体表模式取max变体宽(未来set_mesh), 均匀模式=单quad全量
            const int pd = (meshVarMaxVerts_[3] > 0) ? meshVarMaxVerts_[3] : meshCounts_[3];
            ctx->DrawInstanced(pd, drawPaperPad_, 0, 0);
            ctx->OMSetDepthStencilState(gpu_->dsTestOffNoWrite, 0);
            mf.uPaperDepthPass = 0;
            mp.uCurrentType = -1;
            uploadCb(gpu_->cbMeshVS, &mp, sizeof(mp));
            uploadCb(gpu_->cbMeshFS, &mf, sizeof(mf));
            ctx->VSSetShaderResources(dxb::kTMeshIdx, 1, &gpu_->meshIdx.srv);
            meshHostRestore();   // #2597 B2: 归位uber
        }
        ctx->OMSetBlendState(gpu_->bsOverPremult, nullptr, 0xFFFFFFFF);
    }

    // ===== Pass 1a03: (#2669) 烟雾(t12)全屏3D体积云 =====
    // S1 cs_smoke_splat: 粒子→3D密度网格原子累加(BioGrid同款uint4定点;
    //   单粒子=3D影响范围+渲染属性代理)
    // S2 cs_smoke_merge: 场演化(增量kIn稳态/6邻域扩散/τ=1.8s衰减/交互画笔;
    //   全UAV链 u0=acc读/u1=新场写/u2=旧场读 — 实测render阶段CS读SRV异常,
    //   UAV链顺序dispatch一致=标准compute管线模式)
    // S3 fs_smoke_march: volRT全屏体积raymarch(ps_clouds技术栈: coverage门/
    //   3D噪声雕刻/高度pow/6向锥太阳od/Beer·Powder/能量守恒)
    // S3b fs_smoke_up: 半分volRT→主RT上采样(acc直接over=acc+bg·T)
    // 放mesh pass后: S3/S3b切换VS/PS, 纸片块"沿用meshVS绑定"假设不受影响;
    // 烟雾体积介质覆盖不透明mesh=物理正确。bb pass自持设置不受影响。
    if (!gpu_->smokeCloudBroken &&
        gpu_->csSmokeSplat && gpu_->csSmokeMerge && gpu_->vsSmokeTri &&
        gpu_->psSmokeMarch && gpu_->psSmokeUp &&
        (drawSmokePad_ > 0 || smokeFadeTimer_ > 0.0f) &&
        ensureSmokeCloudRT()) {
        const float sdt = std::max(env_.deltaTime, 0.001f);
        // 余烟衰减窗: 有活粒子刷新6s; 无活粒子后场继续τ渐散(τ=1.8s, 6s≈3.3τ归零)
        smokeFadeTimer_ = (drawSmokePad_ > 0) ? 6.0f : (smokeFadeTimer_ - sdt);
        const int mLv = aq::effectiveMode();
        const float marchK =
            (mLv == (int)aq::Mode::Low) ? 10.0f :
            (mLv == (int)aq::Mode::Mid) ? 16.0f : 24.0f;   // High近景24步(dz≈6.7px→噪声mip0.7; 旧14步dz11.4→mip1.5把60px细胞模糊掉=光滑泡沫球根因, 云层dt<texel时mip≈0保持crisp)
        // 天空云噪声3D桥接(lazy后台烘焙; null=march端均匀降级)
        ID3D11ShaderResourceView* noiseSrv = dx11sky::noise3DSrvLazy();
        // ---- CB组装(SmokeCloudCB 144B; S1/S2/S3共用b1) ----
        dxb::SmokeCloudCB sc = {};
        sc.uGrid[0] = (float)gpu_->smokeGN[0];
        sc.uGrid[1] = (float)gpu_->smokeGN[1];
        sc.uGrid[2] = (float)gpu_->smokeGN[2];
        sc.uGrid[3] = (float)std::max(drawSmokePad_, 0);   // S1实例数上限
        // (#12623⑤)域外扩10%(与ensureSmokeCloudRT网格同系数): 场覆盖超
        // 出图片边缘, 靠边烟雾不再被域边界截断; 世界坐标系不变
        sc.uDomain[0] = (float)std::max(screenW_, 2) * 0.5f * 1.10f;
        sc.uDomain[1] = (float)std::max(screenH_, 2) * 0.5f * 1.10f;
        sc.uDomain[2] = 80.0f;   // 深度半域px=粒子z物理钳制域(fire_smoke_cloud clamp±80)
        sc.uDomain[3] = sdt;
        {
            int emN = (int)emitters_.size();
            if (emN > 64) emN = 64;
            sc.uInject[0] = 1.0f - expf(-sdt / 0.5f);   // kIn稳态注入
            sc.uInject[1] = (float)emN;
            // (#12811)UI直写优先(多emitter共存时typeVfx_后写覆盖=滑条失效根因)
            // (#12902②)钳域0~1.5: 旧烟组升腾vfxC(0~10)/扩散vfxB(0~3)存档
            // 残值经typeVfx_回落路径恢复时统一到新语义域
            sc.uInject[2] = smokeVfx_[0] >= 0.0f ? smokeVfx_[0]
                          : std::clamp(typeVfx_[12][0], 0.0f, 1.5f);   // vfxA密度
            sc.uInject[3] = smokeVfx_[1] >= 0.0f ? smokeVfx_[1]
                          : std::clamp(typeVfx_[12][1], 0.0f, 1.5f);   // vfxB覆盖率
        }
        // (#12811)vfxC/vfxD同源直写(升腾/变化速度/szHi)
        const float smokeVfxC_ = smokeVfx_[2] >= 0.0f ? smokeVfx_[2]
                               : std::clamp(typeVfx_[12][2], 0.0f, 1.5f);
        const float smokeVfxD_ = smokeVfx_[3] >= 0.0f ? smokeVfx_[3] : typeVfx_[12][3];
        // (#2669)当前烟雾变体: UI直写优先(#12811: 扫描首emitter会被共存
        // RPC/其他槽emitter劫持); 兼容emitter.textureIndex=0-based变体索引
        int svSel = smokeVariantSel_;
        float stampHue = -1.0f, stampSat = 0.0f, stampLit = 0.0f;
        if (svSel < 0) {
            for (const auto& em : emitters_) {
                if (em.type == (int)ParticleType::Smoke) {
                    int ti = em.textureIndex;
                    if (ti >= 122 && ti <= 131) ti -= 122;
                    svSel = (ti >= 0 && ti <= 9) ? ti : 0;
                    if (em.colorHue >= 0.0f) {   // ④轨迹生成色=当前变体自定义色
                        stampHue = em.colorHue;
                        stampSat = em.colorSaturation;
                        stampLit = em.colorLightness;
                    }
                    break;
                }
            }
        } else {
            // UI变体已知: 取该变体当前面板色(自定义色拾取)
            for (const auto& em : emitters_) {
                if (em.type == (int)ParticleType::Smoke && em.colorHue >= 0.0f) {
                    stampHue = em.colorHue;
                    stampSat = em.colorSaturation;
                    stampLit = em.colorLightness;
                    break;
                }
            }
        }
        if (svSel < 0) svSel = 0;
        // (#12902②)全10变体固定场升腾表(×8px/s): 升腾速度参数废除后
        // per-variant语义基准 — 云组{白云悬浮/乌云悬浮/蒸气8/雾贴地0/毒气
        // 微沉-6.4}; 烟组=原kVfxC默认值{热汽6.4/酸雾4/炊烟44/黑烟36/燃香56}
        static const float kRiseK[10] = {0.05f, 0.03f, 1.0f, 0.0f, -0.8f,
                                         0.8f, 0.5f, 5.5f, 4.5f, 7.0f};
        // 风: xy=全局风吹场平流(风主#12708令: 必须计算风力效果; v系y向上与
        // env_.globalWind同系) z=升腾(vfxC烟组0~10→0~80px/s)
        float bk = std::clamp(smokeBrushK_, -1.0f, 1.0f);
        if (GetAsyncKeyState(VK_SHIFT) & 0x8000) bk = -bk * 2.0f;   // Shift=驱散加倍(云交互#2663二十三轮同款)
        // (#12902七⑥风主令)烟雾场平流=**恒定风only**(间歇风脉动=烟体拉扯
        // 漂移+边界堆积根因; 声浪同不进 — 涟漪#2518R3同语义先例):
        // getBreezeSteadyForce*=纯恒定分量(s_steady, 不含阵风sine包络),
        // 线性化同updateGlobalWindEnv量纲(tanh(mag*10)*6), ×4=原globalWind倍率
        {
            float sx = getBreezeSteadyForceX(), sz = getBreezeSteadyForceZ();
            float sMag = std::sqrt(sx * sx + sz * sz);
            float sN = (sMag > 1e-7f) ? std::tanh(sMag * 10.0f) * 6.0f : 0.0f;
            float wx = (sMag > 1e-7f) ? sx / sMag * sN : 0.0f;
            float wy = (sMag > 1e-7f) ? -sz / sMag * sN : 0.0f;  // Y=-Z投影(同updateGlobalWindEnv)
            sc.uEvolve[0] = wx * 4.0f;
            sc.uEvolve[1] = wy * 4.0f;
        }
        // 云组=固定升腾表(sv2蒸气3.5×8=28px/s竖团上升/其余近零悬浮贴地);
        // 烟组=固定升腾表(原滑条默认值语义)
        sc.uEvolve[2] = kRiseK[svSel] * 8.0f;
        sc.uEvolve[3] = bk;
        // ── #2669轨迹stamp稠密化(云交互#2663同款: 沿鼠标轨迹段按间距插值;
        //    带半径=|滑条|·图宽/8 px(下限细线14px); 间距0.2r=4×冗余并集连续;
        //    沉积∝spacing/2r=速度/帧率无关(快划一层/慢划累加到上限);
        //    跨屏瞬移单点满量; 正=生成幅恒1, 负=驱散幅2完全穿透; n≤32) ──
        const float sw = (float)std::max(screenW_, 2);
        int nSt = 0;
        if (std::fabs(bk) > 0.001f && smokeMouseOn_) {
            const float sgn = bk > 0.0f ? 1.0f : -1.0f;   // 正=生成, 负=驱散
            const float amp = (sgn > 0.0f) ? 1.0f : 2.0f;
            const float rPx = std::max(std::fabs(bk) * 0.125f * sw, 14.0f);
            const float spcT = rPx * 0.2f;
            const float mx = smokeMouseX_, my = smokeMouseY_;
            auto addStamp = [&](float x, float y, float spacing) {
                if (nSt >= 32) return;
                sc.splats[nSt][0] = x;
                sc.splats[nSt][1] = y;
                sc.splats[nSt][2] = 0.0f;   // ④球心z=域中层(棍体居中)
                sc.splats[nSt][3] = rPx;    // w=半径px
                // 幅∝划过间距(速度无关沉积); 正生成/负驱散×2完全穿透
                sc.uStampAmp[nSt >> 2][nSt & 3] =
                    sgn * amp * std::min(1.0f, spacing / (2.0f * rPx));
                nSt++;
            };
            if (!smokeTrailValid_) {
                addStamp(mx, my, spcT);   // 首点起手(半核量)
                smokeTrailValid_ = true;
            } else {
                const float dx = mx - smokeTrailX_, dy = my - smokeTrailY_;
                const float segPx = std::sqrt(dx * dx + dy * dy);
                if (segPx > 0.45f * sw) {
                    addStamp(mx, my, 2.0f * spcT);   // 跨屏瞬移: 单点满量
                } else {
                    int n = (int)(segPx / spcT + 0.5f);
                    if (n < 1) n = 1;
                    if (n > 32) n = 32;
                    const float spacing = segPx / (float)n;
                    for (int k = 1; k <= n; k++)
                        addStamp(smokeTrailX_ + dx * (float)k / n,
                                 smokeTrailY_ + dy * (float)k / n, spacing);
                }
            }
            smokeTrailX_ = mx; smokeTrailY_ = my;
        } else {
            smokeTrailValid_ = false;   // 滑条关/光标离场: 段断开
        }
        // 变化速度×0.5(#12811: 云层0.15标定在19s/轮=肉眼不可感; 0.5→
        // vfxC=1.5时1.3s/轮=形态演化清晰可见)
        // (#12902②)全10变体统一变化速度(旧烟组uMouse[0]=0=morph冻结已废)
        sc.uMouse[0] = 0.5f * smokeVfxC_;
        sc.uMouse[1] = (float)svSel;   // 变体索引0-9(march端per-variant分支: 乌云密实/雾气贴地带…; merge端<5=云组扩散分档)
        sc.uMouse[2] = (float)nSt;   // merge端消费=本帧stamp数
        sc.uMouse[3] = env_.time;
        sc.uSun[0] = smokeSunDir_[0]; sc.uSun[1] = smokeSunDir_[1];
        sc.uSun[2] = smokeSunDir_[2]; sc.uSun[3] = smokeSunI_;
        sc.uSunCol[0] = smokeSunCol_[0]; sc.uSunCol[1] = smokeSunCol_[1];
        sc.uSunCol[2] = smokeSunCol_[2]; sc.uSunCol[3] = smokeDayF_;
        // #2905 烟雾环境光独立通道: 有天空=partLight(天空整体光照)/无天空=
        // 图片平均色×环境光系数(main_dx11派生写入smokeAmb_; 旧weatherLight_
        // 无天空恒等(1,1,1)=环境光过亮淹没直射明暗=立体感弱根因之一)
        sc.uAmb[0] = smokeAmb_[0]; sc.uAmb[1] = smokeAmb_[1];
        sc.uAmb[2] = smokeAmb_[2]; sc.uAmb[3] = smokeFlash_;
        sc.uMarch[0] = noiseSrv ? 1.0f : 0.0f;
        sc.uMarch[1] = marchK;
        sc.uMarch[2] = smokeVfxD_;   // (#12902①)遗留槽: 云组szHi重映射已删, 无消费
        sc.uMarch[3] = (float)gpu_->smokeVolH;
        // ④轨迹生成色: 自定义色优先, 否则变体经典色(HSL→RGB与splat端
        // splatHsl同构: 饱和色亮帽0.78+亮度增益×(1+0.35lit))
        {
            float cH = stampHue, cS = stampSat, cL = stampLit;
            if (cH < 0.0f) getSmokeClassicColor(svSel < 0 ? 0 : svSel, cH, cS, cL);
            float litU = (cS > 0.041f) ? std::min(cL, 0.78f) : cL;
            auto hslPx = [litU](float hDeg, float s) {
                float c = (1.0f - std::fabs(2.0f * litU - 1.0f)) * s;
                float hp = std::fmod(hDeg, 360.0f) / 60.0f;
                if (hp < 0.0f) hp += 6.0f;
                float x = c * (1.0f - std::fabs(std::fmod(hp, 2.0f) - 1.0f));
                float r, g, b;
                if (hp < 1)      { r = c; g = x; b = 0; }
                else if (hp < 2) { r = x; g = c; b = 0; }
                else if (hp < 3) { r = 0; g = c; b = x; }
                else if (hp < 4) { r = 0; g = x; b = c; }
                else if (hp < 5) { r = x; g = 0; b = c; }
                else             { r = c; g = 0; b = x; }
                float m = litU - c * 0.5f;
                float k = 1.0f + litU * 0.35f;
                return std::make_tuple((r + m) * k, (g + m) * k, (b + m) * k);
            };
            auto [cr, cg, cb] = hslPx(cH, cS);
            sc.uStampCol[0] = std::max(cr, 0.02f);
            sc.uStampCol[1] = std::max(cg, 0.02f);
            sc.uStampCol[2] = std::max(cb, 0.02f);
        }
        // (#12623⑤)RT半宽(uWaterRect[1].w/uStampCol.w): march像素映射按
        // 图片AABB, 场域已外扩10%
        // (旧#12902七⑩水面下2D高度裁烟已删: uWaterRect[0].x=RT半高×(1-2×
        // 水面顶v)的2D平线≠3D FFT波面, mask图高范围内烟全灭根因)
        sc.uWaterRect[1][3] = (float)std::max(screenW_, 2) * 0.5f;
        sc.uStampCol[3] = (float)std::max(screenH_, 2) * 0.5f;
        uploadCb(gpu_->cbSmokeCloud, &sc, sizeof(sc));
        // ---- S1: 粒子→3D网格原子累加(活粒子在场才dispatch) ----
        // acc无条件先清零: 衰减窗路径(无活粒子)S1不跑, 残留acc会让S2重复注入
        // (#12902十①)L1同清: 大核splat写入的半分辨率增量(u0全分辨率/u1半分辨率)
        const UINT accZero[4] = {0, 0, 0, 0};
        ctx->ClearUnorderedAccessViewUint(gpu_->smokeAccUav, accZero);
        ctx->ClearUnorderedAccessViewUint(gpu_->smokeAccLoUav, accZero);
        if (drawSmokePad_ > 0) {
            ctx->CSSetShader(gpu_->csSmokeSplat, nullptr, 0);
            ID3D11ShaderResourceView* s1P = gpu_->particles.srv;   // t0粒子池
            ID3D11ShaderResourceView* s1E = gpu_->emitters.srv;    // t3发射器表
            ID3D11ShaderResourceView* s1T = gpu_->typeIdxSrv[3];   // t6域3列表
            ctx->CSSetShaderResources(0, 1, &s1P);
            ctx->CSSetShaderResources(3, 1, &s1E);
            ctx->CSSetShaderResources(6, 1, &s1T);
            ID3D11UnorderedAccessView* s1Uav[2] = {gpu_->smokeAccUav,
                                                   gpu_->smokeAccLoUav};
            ctx->CSSetUnorderedAccessViews(0, 2, s1Uav, nullptr);
            ctx->CSSetConstantBuffers(1, 1, &gpu_->cbSmokeCloud);
            ctx->Dispatch((drawSmokePad_ + 63) / 64, 1, 1);
        }
        // ---- S2: 场演化(平流/扩散/τ/画笔; ping-pong) ----
        // 全UAV链: u0=acc读(S1写)/u1=新场写/u2=旧场读(手动三线性)/
        // u3=accLo读(十期L1半分辨率增量三线性上采样) — 实测render阶段
        // CS读SRV断(PS读有值/CS读0), UAV链顺序dispatch一致
        const int dst = 1 - gpu_->smokeFieldCur;
        ctx->CSSetShader(gpu_->csSmokeMerge, nullptr, 0);
        ID3D11UnorderedAccessView* s2Uavs[4] = {
            gpu_->smokeAccUav, gpu_->smokeFieldUav[dst],
            gpu_->smokeFieldUav[gpu_->smokeFieldCur], gpu_->smokeAccLoUav};
        ctx->CSSetUnorderedAccessViews(0, 4, s2Uavs, nullptr);
        ID3D11SamplerState* s2Smp = gpu_->samplers[dxb::kSmpLinearClamp];
        ctx->CSSetSamplers(0, 1, &s2Smp);
        ctx->Dispatch((gpu_->smokeGN[0] + 3) / 4, (gpu_->smokeGN[1] + 3) / 4,
                      (gpu_->smokeGN[2] + 3) / 4);
        ID3D11UnorderedAccessView* nullUav4[4] = {nullptr, nullptr, nullptr,
                                                  nullptr};
        ctx->CSSetUnorderedAccessViews(0, 4, nullUav4, nullptr);   // u0-u3
        ID3D11ShaderResourceView* nullSrv1 = nullptr;
        ctx->CSSetShaderResources(dxb::kCSmokeFieldSrc, 1, &nullSrv1);
        gpu_->smokeFieldCur = dst;
        // ---- S3: volRT全屏march(bsNone直写, 无深度) ----
        D3D11_VIEWPORT vpV = {0, 0, (FLOAT)gpu_->smokeVolW,
                              (FLOAT)gpu_->smokeVolH, 0.0f, 1.0f};
        ctx->OMSetRenderTargets(1, &gpu_->smokeVolRtv, nullptr);
        ctx->RSSetViewports(1, &vpV);
        ctx->OMSetBlendState(gpu_->bsNone, nullptr, 0xFFFFFFFF);
        ctx->OMSetDepthStencilState(gpu_->dsTestOffNoWrite, 0);
        ctx->VSSetShader(gpu_->vsSmokeTri, nullptr, 0);
        ctx->PSSetShader(gpu_->psSmokeMarch, nullptr, 0);
        ID3D11ShaderResourceView* s3Srv[2] = {
            gpu_->smokeFieldSrv[gpu_->smokeFieldCur], noiseSrv};
        ctx->PSSetShaderResources(dxb::kTSmokeField, 2, s3Srv);   // t47场/t48噪声
        // (#12795)水面mask→t49(march水下裁剪采样)
        ID3D11ShaderResourceView* s3Water =
            (waterMaskActive_ && waterMaskTex_) ? gpu_->waterMaskSrv : nullptr;
        ctx->PSSetShaderResources(49, 1, &s3Water);
        ID3D11SamplerState* s3Smp[2] = {
            gpu_->samplers[dxb::kSmpLinearClamp],
            gpu_->samplers[dxb::kSmpLinearWrap]};   // s1=3D噪声wrap(表内s2)
        ctx->PSSetSamplers(0, 2, s3Smp);
        ctx->PSSetConstantBuffers(1, 1, &gpu_->cbSmokeCloud);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->Draw(3, 0);
        ID3D11ShaderResourceView* nullSrv47[2] = {nullptr, nullptr};
        ctx->PSSetShaderResources(dxb::kTSmokeField, 2, nullSrv47);
        // ---- S3b: 上采样over回主粒子RT ----
        // volRT.rgb=acc(T加权辐射=视线最终色,预乘语义) → over: acc+bg·T
        ctx->OMSetRenderTargets(2, rtvs, gpu_->rtDsv);
        ctx->RSSetViewports(1, &vp);
        ctx->OMSetBlendState(gpu_->bsOverPremult, nullptr, 0xFFFFFFFF);
        ctx->OMSetDepthStencilState(gpu_->dsTestLequalNoWrite, 0);
        ctx->PSSetShader(gpu_->psSmokeUp, nullptr, 0);
        ID3D11ShaderResourceView* s3bSrv[1] = {gpu_->smokeVolSrv};
        ctx->PSSetShaderResources(0, 1, s3bSrv);   // t0=volRT
        ID3D11SamplerState* s1Restore = gpu_->samplers[dxb::kSmpPointClamp];
        ctx->PSSetSamplers(1, 1, &s1Restore);   // 恢复表s1(S3污染成wrap)
        ctx->Draw(3, 0);
        ID3D11ShaderResourceView* nullSrv0[1] = {nullptr};
        ctx->PSSetShaderResources(0, 1, nullSrv0);
        rtContent = true;   // FXAA内容门控
    }
    rMark2(1);   // mesh pass完成(含t15体积raymarch+#2669烟雾3D体积云)

    // ===== Pass 2: Billboard (Spark/Lightning/Fire/Firework; 飞鸟/鱼群走mesh pass) =====
    const uint64_t bbMask = (1ull << 4) | (1ull << 9) | (1ull << 10) | (1ull << 13);
    // 昆虫(type=16)的星尘粒子是type=4 Spark，由compute shader动态生成
    // 当有昆虫emitter时，即使没有独立的Spark emitter，也需要渲染Pass 2的Spark粒子
    // 飞鸟(type=5)同理走mesh pass, 不触发bbPass (除非并存流光/雪花等)
    // 雪雹(t8)的飞行拖尾/落地爆炸子粒子是type4(由cs_physics动态
    // fwAllocChild spawn) — 纯陨石场景drawTypeMask只有bit8, 不开bb pass →
    // 拖尾/爆炸流光永不渲染!
    const bool needBoltFx = (drawTypeMask_ & (1ull << 8)) != 0;
    const bool needBillboard = (drawTypeMask_ & bbMask) != 0 || (drawTypeMask_ & (1ull << 16)) != 0 || needBoltFx;
    // renderProgram懒加载(首用即载, 非启动关键路径)
    if (needBillboard && (!gpu_->renderVS || !gpu_->renderPS))
        ensureRenderProgramsDX(kDomRender);
    if (needBillboard && gpu_->renderVS && gpu_->renderPS) {
        dxb::ParticleBBVSParams bv = {};
        dxb::ParticleBBFSParams bf = {};
        memcpy(bv.uTypeVfx, typeVfx_, sizeof(bv.uTypeVfx));
        memcpy(&bv.uOceanAlignA, oceanAlignA_, sizeof(float) * 4);
        memcpy(&bv.uOceanAlignB, oceanAlignB_, sizeof(float) * 4);
        memcpy(&bv.uOceanAlignC, oceanAlignC_, sizeof(float) * 4);
        bv.uScreenSize[0] = (float)screenW_;
        bv.uScreenSize[1] = (float)screenH_;
        bv.uTime = env_.time;
        bv.uFwTrail = typeVfx_[13][1];   // 烟花曳尾长度 (vfxB)
        // 面板风已per-emitter(VS读emitters[em].windEnv); uEnvWind仅传
        // 外部风(越界兜底=纯外部风)。env_.windBase恒0 — 粒子面板没有全局参数
        const float extWindX = env_.breezeWindX + env_.airwaveWindX;
        // 3D风(#11549): Z=北(深处)投影=旧Y字段数值恒等, 直传
        const float extWindZ = env_.breezeWindZ + env_.airwaveWindZ;
        bv.uEnvWind[0] = extWindX;
        bv.uEnvWind[1] = extWindZ;
        // per-emitter 风: VS火焰歪斜按粒子所属emitter取面板风; 外部风(微风+声浪)全局叠加
        bv.uEnvWindExt[0] = extWindX;   // GL 5893/5896: 两处同值
        bv.uEnvWindExt[1] = extWindZ;
        bv.uViewAngle = viewAngle_;
        bv.uFireWindFactor = fireWindFactorFromEmitters(emitters_);
        bv.uSkipMeshTypes = meshTotalVerts_ > 0 ? 1 : 0;
        bv.uEmitterWindCount = emitterWindCount_;
        // #2420/#2422 全屏光照域: 能量RT=全屏, 光照quad NDC按此域换算
        // (光照全屏后处理语义, 勿被ImageArea粒子RT/overlay矩形裁剪)
        // off=图片域→屏幕域仿射平移 + k=缩放(RT量化拉伸还原): 光照圈贴图片
        bv.uLightDomain.x = (float)lightFullW_;
        bv.uLightDomain.y = (float)lightFullH_;
        bv.uLightDomain.z = lightOffX_;
        bv.uLightDomain.w = lightOffY_;
        bv.uLightScale.x = lightScaleX_;
        bv.uLightScale.y = lightScaleY_;
        // 布料形变场(#2191跟随): 光影点光光心warp — 全图布料激活帧
        // deformSrv有效(uDeformParams.x=1); imgRectFbo_=RT域图片内容矩形
        {
            int deformDivRt = 0;
            ID3D11ShaderResourceView* deformSrv =
                (ID3D11ShaderResourceView*)getDeformFieldForPostFX(deformDivRt);
            bv.uDeformParams.x =
                (deformSrv && deformDivRt >= 2) ? 1.0f : 0.0f;
            bv.uDeformParams.y = (float)deformDivRt;
            // imgRectFbo_: left,bottom,w,h 逻辑屏幕像素域(bottom基准) —
            // vs 消费端 rN=pos/uScreenSize+0.5 为归一[0,1]域, 必须同域换算:
            // 除以屏幕尺寸归一化(y翻转到顶基准)。旧代码直传像素值 →
            // iuvR≈(0,1) 恒采样图片左下角自由顶点的布料位移(摆幅最大) =
            // 光照圈抖动剧烈且与光心处布料不对齐的根因(#2422)
            const float swF = (float)(screenW_ > 0 ? screenW_ : 1);
            const float shF = (float)(screenH_ > 0 ? screenH_ : 1);
            bv.uDeformImgRect.x = imgRectFbo_[0] / swF;
            bv.uDeformImgRect.y = 1.0f - (imgRectFbo_[1] + imgRectFbo_[3]) / shF;
            bv.uDeformImgRect.z = imgRectFbo_[2] / swF;
            bv.uDeformImgRect.w = imgRectFbo_[3] / shF;
            ID3D11ShaderResourceView* dSrvs[1] = {deformSrv};
            ctx->VSSetShaderResources(45, 1, dSrvs);   // t45(布料场, null安全)
        }
        // FS参数
        memcpy(bf.uTypeVfx, typeVfx_, sizeof(bf.uTypeVfx));
        memcpy(bf.uTypeLight, typeLight_, sizeof(bf.uTypeLight));
        memcpy(bf.uTypeAniso, typeAniso_, sizeof(bf.uTypeAniso));
        memcpy(bf.uTypeNormalWind, typeNormalWind_, sizeof(bf.uTypeNormalWind));
        bf.uAtlasCount = atlasCount_ > 0 ? atlasCount_ : 1;
        {
            int auN = atlasCount_ > 0 ? atlasCount_ : 0;
            if (auN > 512) auN = 512;
            if (auN > 0) memcpy(bf.uAtlasUVs, atlasUVs_, (size_t)auN * 16);
        }
        {
            // 闪电光晕: 直接用emitter RGB (禁色相往返)
            float gr = 0.2196f, gg = 0.7412f, gb = 0.9725f;
            for (auto& em : emitters_) {
                if (em.type != (int)ParticleType::Lightning) continue;
                gr = em.glowR; gg = em.glowG; gb = em.glowB;
                break;
            }
            bf.uLtGlow[0] = gr; bf.uLtGlow[1] = gg; bf.uLtGlow[2] = gb;
        }
        // (#2361) bb FS uScreenSize=RT物理尺寸(fragToImageUv/y翻转消费
        // gl_FragCoord, fs_particle.hlsl) — 与VS(逻辑屏幕域NDC换算)分离
        bf.uScreenSize[0] = (float)gpu_->rtW;
        bf.uScreenSize[1] = (float)gpu_->rtH;
        bf.uTime = env_.time;
        bf.uEnvWind[0] = extWindX;
        bf.uEnvWind[1] = extWindZ;
        // (#2361) atmos中心/半径×RT缩放比(同mesh FS — fs_particle的
        // fragToImageUv非local分支RT域gl_FragCoord直接加减)
        {
            const float atRtS = (float)gpu_->rtW / (float)std::max(screenW_, 1);
            bf.uAtmosCenter[0] = atmosMaskCenterX_ * atRtS;
            bf.uAtmosCenter[1] = atmosMaskCenterY_ * atRtS;
            bf.uAtmosDisp[0] = atmosMaskDispW_ * atRtS;
            bf.uAtmosDisp[1] = atmosMaskDispH_ * atRtS;
        }
        bf.uAtmosCosSin[0] = atmosMaskCosR_;
        bf.uAtmosCosSin[1] = atmosMaskSinR_;
        bf.uAtmosMode = atmosMaskMode_;
        bf.uMaskUvLocal = maskUvLocal_ ? 1 : 0;
        // uTexBase per-type表(fs变体槽位查表零硬编码)
        {
            TypeTablesE tt;
            fillTypeTablesE(tt);
            memcpy(bf.uTexBaseArr, tt.texBase, sizeof(bf.uTexBaseArr));
        }
        // 注: GL防御性上传的uLightDir/uEnvAmbient/uEnvAmbientCoef/uWeatherLight
        // 在fs_particle.hlsl未声明(loc<0跳过) — HLSL cbuffer无此字段, 不传
        uploadCb(gpu_->cbBbVS, &bv, sizeof(bv));
        uploadCb(gpu_->cbBbFS, &bf, sizeof(bf));
        ctx->VSSetShader(gpu_->renderVS, nullptr, 0);
        ctx->PSSetShader(gpu_->renderPS, nullptr, 0);
        ctx->VSSetConstantBuffers(1, 1, &gpu_->cbBbVS);
        ctx->PSSetConstantBuffers(2, 1, &gpu_->cbBbFS);
        // VS SRV: t0粒子池(float视图) / t8=bbIdx / t3=emitters
        ctx->VSSetShaderResources(dxb::kTParticles, 1, &gpu_->particleSrvFloat);
        ctx->VSSetShaderResources(dxb::kTBbIdx, 1, &gpu_->bbIdx.srv);
        ctx->VSSetShaderResources(dxb::kTEmitters, 1, &gpu_->emitters.srv);
        // #11328 波面信息图(VS)+采样器: 漂浮叶族波峰遮挡 (FFT结果直读)
        ID3D11ShaderResourceView* srvOcBb = gpu_->extOceanSurfSrv;
        ctx->VSSetShaderResources(dxb::kTVsOceanSurf, 1, &srvOcBb);
        ctx->VSSetSamplers(0, dxb::kSamplerCount, gpu_->samplers);
        // PS SRV: t32图集 / t34 atmos / t14页号表
        {
            ID3D11ShaderResourceView* srv34 =
                (atmosMaskMode_ > 0 && atmosMaskTex_) ? gpu_->atmosMaskSrv : nullptr;
            ctx->PSSetShaderResources(dxb::kTAtlas, 1, &gpu_->extAtlasSrv);
            ctx->PSSetShaderResources(dxb::kTAtmosMask, 1, &srv34);
            ctx->PSSetShaderResources(dxb::kTAtlasPages, 1, &gpu_->atlasPages.srv);
        }

        // Pass 2a: 非发光 billboard
        ctx->OMSetBlendState(gpu_->bsOverPremult, nullptr, 0xFFFFFFFF);
        // GL TRIANGLE_FAN 4顶点 → DX TRIANGLESTRIP(平行四边形+仿射varying逐像素等价)
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        // GPU-driven: 实例数=lastBbAlive_ (compact分类索引+VS cull)
        ctx->DrawInstanced(4, drawBbPad_, 0, 0);
        // 火焰细分网格pass — 单列×48行=288顶点 TRIANGLES, 弧线弯曲逐顶点求值
        // (单列禁中缝劈裂; 单quad对角线折角 → 多三角形平滑过渡)
        bv.uSkipMeshTypes = 3;
        uploadCb(gpu_->cbBbVS, &bv, sizeof(bv));
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->DrawInstanced(1 * 48 * 6, drawBbPad_, 0, 0);
        bv.uSkipMeshTypes = 1;
        uploadCb(gpu_->cbBbVS, &bv, sizeof(bv));

        // Pass 2c-1: 流光·点光/阴影能量累积(#2416/#2420) —
        // 能量RT=全屏尺寸(光照是全屏后处理语义, 勿被ImageArea粒子RT/
        // overlay矩形裁剪 — 天空线框scope上扩时光照圈跨界即被裁);
        // FS输出(光色·e, e), e=tc.a·k·sN 分摊能量(光通量守恒);
        // VS lightSpot分支按uLightDomain把quad映射到全屏NDC。
        // 2c-2(resolve乘法合成)移至resolveLightToSceneDX — 主循环
        // overlay合成后直乘sceneTex当帧场景(无快照依赖)。
        // 放2b(additive)前: 能量链路与billboard渲染同帧完成
        if (drawTypeMask_ & (1ull << 4)) {   // Spark粒子在场才走能量链路
            gpu_->ensureLightRT(lightFullW_, lightFullH_);
            // resolve程序族懒编译(gen预热磁盘HIT后主线程Create合法; miss被
            // #2228闸门拒=下帧重试, 不置broken)
            if (!gpu_->lightBroken) {
                if (!gpu_->lightResolveVS &&
                    !compileVSFrom("hlsl/particle/vs_light_resolve.hlsl",
                                   &gpu_->lightResolveVS)) {
                    dbgPrint("[particles] 流光点光resolve VS构建失败: %s\n",
                             dx11LastShaderError());
                    gpu_->lightResolveVS = nullptr;
                }
                if (!gpu_->lightPS &&
                    !compilePSFrom("hlsl/particle/fs_light_resolve.hlsl",
                                   &gpu_->lightPS)) {
                    dbgPrint("[particles] 流光点光resolve PS构建失败: %s\n",
                             dx11LastShaderError());
                    gpu_->lightPS = nullptr;
                }
                // 光影粒子PS完全独立实现(风主令: 不套用其他变体路径)
                if (!gpu_->lightSpotPS &&
                    !compilePSFrom("hlsl/particle/fs_light_spot.hlsl",
                                   &gpu_->lightSpotPS)) {
                    dbgPrint("[particles] 光影点光粒子PS构建失败: %s\n",
                             dx11LastShaderError());
                    gpu_->lightSpotPS = nullptr;
                }
            }
            if (gpu_->lightRtv && gpu_->lightResolveVS && gpu_->lightPS &&
                gpu_->lightSpotPS && gpu_->lightSrv && gpu_->cbLight) {
                ID3D11RenderTargetView* lRtv = gpu_->lightRtv;
                ctx->OMSetRenderTargets(1, &lRtv, nullptr);
                // viewport切全屏能量RT域(quad NDC按uLightDomain换算)
                D3D11_VIEWPORT vpL = {0, 0, (FLOAT)lightFullW_,
                                      (FLOAT)lightFullH_, 0.0f, 1.0f};
                ctx->RSSetViewports(1, &vpL);
                float lc0[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                ctx->ClearRenderTargetView(gpu_->lightRtv, lc0);
                ctx->OMSetBlendState(gpu_->bsEnergyAdd, nullptr, 0xFFFFFFFF);
                ctx->OMSetDepthStencilState(gpu_->dsTestOffNoWrite, 0);
                bv.uSkipMeshTypes = 4;
                uploadCb(gpu_->cbBbVS, &bv, sizeof(bv));
                // 光影粒子PS独立实现(fs_light_spot — 风主令: 不套用变体
                // 路径); VS仍共用renderVS(mode4剔除+sN能量标度)
                ctx->PSSetShader(gpu_->lightSpotPS, nullptr, 0);
                ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
                // GPU-driven: 实例数=lastBbAlive_ (compact分类索引+VS cull)
                ctx->DrawInstanced(4, drawBbPad_, 0, 0);
                // 恢复粒子RT域+bb pass链路状态(2b additive继续)
                ctx->OMSetRenderTargets(2, rtvs, gpu_->rtDsv);
                D3D11_VIEWPORT vpP = {0, 0, (FLOAT)gpu_->rtW,
                                      (FLOAT)gpu_->rtH, 0.0f, 1.0f};
                ctx->RSSetViewports(1, &vpP);
                ctx->OMSetBlendState(gpu_->bsOverPremult, nullptr, 0xFFFFFFFF);
                ctx->VSSetShader(gpu_->renderVS, nullptr, 0);
                ctx->PSSetShader(gpu_->renderPS, nullptr, 0);
                ctx->VSSetConstantBuffers(1, 1, &gpu_->cbBbVS);
                ctx->PSSetConstantBuffers(2, 1, &gpu_->cbBbFS);
                ctx->OMSetDepthStencilState(gpu_->dsTestLequalNoWrite, 0);
                ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
            }
        }


        // Pass 2b: 发光 billboard additive
        bv.uSkipMeshTypes = 2;
        uploadCb(gpu_->cbBbVS, &bv, sizeof(bv));
        ctx->OMSetBlendState(gpu_->bsAdditive, nullptr, 0xFFFFFFFF);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        // GPU-driven: 实例数=lastBbAlive_ (compact分类索引+VS cull)
        ctx->DrawInstanced(4, drawBbPad_, 0, 0);
    }

    rMark2(2);
    ctx->OMSetBlendState(gpu_->bsNone, nullptr, 0xFFFFFFFF);
    ctx->VSSetShader(nullptr, nullptr, 0);
    ctx->PSSetShader(nullptr, nullptr, 0);
    // Lua自注册管线渲染(render末 — mesh/bb pass后; 各管线自管状态,
    // count[0]实例化绘制)。dummyVAO=0 → F的DX分支renderVSFS内部早退,
    // 接口不变。
    if (!luaPipelines_.empty())
        luaPipelines_.renderVSFS(0, screenW_, screenH_, env_.time);

    // ===== Pass 2.5: (#2904) 镜头水滴(3A级对象池+微滴层) — 贴镜头=
    // 一切粒子之上(屏幕空间特效), FXAA之前 =====
    // 门控=活跃雨emitter(位7同源; drawLensDrops内部自扫vfxD强度)
    if ((drawTypeMask_ & (1ull << 7)) != 0)
        rtContent = drawLensDrops() || rtContent;

    // FXAA后处理(3D渲染抗锯齿, 默认开启) — 全部pass完成后对粒子RT
    // 颜色附件定向边滤波(mesh硬边/方块棱线锯齿), RT内乒乓+拷回
    // (#2361) 内容门控: 空转帧(雨未画+mesh/bb零活+无lua管线)RT全透明,
    // FXAA三pass纯浪费(4K空转-20fps构成之一) — 跳过
    // 专属域pass活数(#2527/#2597/#2641: t8雪flake/雹hail、t5鸟、t16虫、
    // t3纸、t12烟分流专属列表, 不计入meshAlive/bbAlive) — 任一>0即RT有
    // 绘制内容, 必须参与内容门控(漏算=纯专属类型场景lastRenderHadContent_
    // 恒false → overlay合成被跳过 → 粒子完全不显示)
    const bool domAlive = lastHailAlive_ > 0 || lastFlakeAlive_ > 0 ||
                          lastFishAlive_ > 0 || lastBirdAlive_ > 0 ||
                          lastInsectAlive_ > 0 || lastPaperAlive_ > 0 ||
                          lastSmokeAlive_ > 0;
    const bool meshDrawn =
        (meshTotalVerts_ > 0) && (lastMeshAlive_ > 0 || domAlive);
    const bool bbDrawn = needBillboard && (lastBbAlive_ > 0);
    if (fxaaEnabled_.load(std::memory_order_relaxed) &&
        (rtContent || meshDrawn || bbDrawn || !luaPipelines_.empty()))
        applyFxaaPass(gpu_->rtW, gpu_->rtH);
    // (#2804) 记录RT内容标志 — overlay合成端(涟漪后/海洋后blit)空载帧跳过
    // 全屏合成(全透明纹理blend=视觉零差异); 跳帧时纹理保帧, 标志同样保帧
    lastRenderHadContent_ =
        rtContent || meshDrawn || bbDrawn || !luaPipelines_.empty();
    rMark2(3);
    // 解绑渲染域SRV(防下帧CS UAV同资源hazard — update的CS dispatch绑
    // particles等UAV, 与残留SRV互斥)
    unbindRenderSrvsDX(ctx);
    // 恢复调用方OM/viewport(GL render不切FBO, DX必须还)
    ctx->OMSetRenderTargets(prevRtv[1] ? 2 : (prevRtv[0] ? 1 : 0), prevRtv, prevDsv);
    if (prevVpN > 0) ctx->RSSetViewports(1, &prevVp);
    if (prevRtv[0]) prevRtv[0]->Release();
    if (prevRtv[1]) prevRtv[1]->Release();
    if (prevDsv) prevDsv->Release();
    if (rIdx <= 3 || (s_rT2[3] - s_rT2[0]) > 50.0 ||
        (rIdx % 120) == 0)   // #2343诊断: 周期打实例数(查回读滞后)
        dbgPrint("[rndr#%d] mesh=%.1f bb=%.1f total=%.1f (meshAlive=%d bbAlive=%d fishAlive=%d hailAlive=%d flakeAlive=%d birdAlive=%d insectAlive=%d paperAlive=%d smokeAlive=%d)\n",
                 rIdx, s_rT2[1] - s_rT2[0], s_rT2[2] - s_rT2[1],
                 s_rT2[3] - s_rT2[0], lastMeshAlive_, lastBbAlive_,
                 lastFishAlive_, lastHailAlive_, lastFlakeAlive_,
                 lastBirdAlive_, lastInsectAlive_, lastPaperAlive_,
                 lastSmokeAlive_);
}

// ============================================================================
// FXAA后处理 [GL 6030-6128 逐行对应; 内嵌HLSL翻译(上方kFxaa*三段)]
//   Pass1: 粒子RT →(fxaa)→ scratch纹理
//   Pass2: scratch →(拷回)→ 粒子RT(只写SV_Target0, 鱼层不动)
// interop路径已死(GL版自识别FBO), DX域恒为自持RT内乒乓。
// ============================================================================
void ParticleSystem::applyFxaaPass(int w, int h) {
    // (#2354/#2361) GPU段计时slot1: FXAA三pass(RT→scratch→RT)
    static bool s_gpuDbgReg1 = (gpuDbgRegister(kGpuDbgFxaa, "fxaa"), true);
    (void)s_gpuDbgReg1;
    GPU_DBG_SCOPE(kGpuDbgFxaa);
    if (!gpu_ || gpu_->fxaaBroken || !g_dx11.device || !g_dx11.context) return;
    if (w < 128 || h < 128) return;
    auto* ctx = g_dx11.context;
    ensureRenderStateDX();
    if (!gpu_->renderStateReady) return;
    // 程序惰性构建(失败一次永久停用, 防每帧报错刷屏)
    if (!gpu_->fxaaVS || !gpu_->fxaaPS || !gpu_->fxaaCopyPS) {
        ID3DBlob* vsB = nullptr;
        ID3DBlob* psB = nullptr;
        ID3DBlob* csB = nullptr;
        bool ok = dx11CompileShaderEx(kFxaaVS, "VSMain", "vs_5_0", 0, &vsB) && vsB
               && dx11CompileShaderEx(kFxaaPS, "PSMain", "ps_5_0", 0, &psB) && psB
               && dx11CompileShaderEx(kFxaaCopyPS, "PSMain", "ps_5_0", 0, &csB) && csB
               && SUCCEEDED(g_dx11.device->CreateVertexShader(
                     vsB->GetBufferPointer(), vsB->GetBufferSize(), nullptr, &gpu_->fxaaVS))
               && SUCCEEDED(g_dx11.device->CreatePixelShader(
                     psB->GetBufferPointer(), psB->GetBufferSize(), nullptr, &gpu_->fxaaPS))
               && SUCCEEDED(g_dx11.device->CreatePixelShader(
                     csB->GetBufferPointer(), csB->GetBufferSize(), nullptr, &gpu_->fxaaCopyPS));
        if (vsB) vsB->Release();
        if (psB) psB->Release();
        if (csB) csB->Release();
        if (!ok || !gpu_->fxaaVS || !gpu_->fxaaPS || !gpu_->fxaaCopyPS) {
            // #2343: 失败不再fxaaBroken永久停用 — 主线程运行期cache-miss被
            // #2228闸门拒绝属瞬态(磁盘HIT时上方同步路径已生效), kick后台
            // 编译自愈(真HLSL错误=后台一次日志, 本帧起fxaa静默跳过)
            kickBgCompileEmbeddedProgs();
            return;
        }
        static bool s_fxaaEnvInit = false;
        if (!s_fxaaEnvInit) {
            s_fxaaEnvInit = true;
            const char* e = getenv("FCC_FXAA");
            if (e && e[0] == '0') fxaaEnabled_.store(false);
        }
    }
    // scratch纹理惰性重建(RT尺寸变化; RGBA8 RT|SRV)
    if (gpu_->fxaaW != w || gpu_->fxaaH != h || !gpu_->fxaaTex) {
        if (gpu_->fxaaTex) gpu_->fxaaTex->Release();
        if (gpu_->fxaaRtv) gpu_->fxaaRtv->Release();
        if (gpu_->fxaaSrv) gpu_->fxaaSrv->Release();
        gpu_->fxaaTex = nullptr;
        gpu_->fxaaRtv = nullptr;
        gpu_->fxaaSrv = nullptr;
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = (UINT)w; td.Height = (UINT)h;
        td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (SUCCEEDED(g_dx11.device->CreateTexture2D(&td, nullptr, &gpu_->fxaaTex))) {
            D3D11_RENDER_TARGET_VIEW_DESC rd = {};
            rd.Format = td.Format;
            rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
            g_dx11.device->CreateRenderTargetView(gpu_->fxaaTex, &rd, &gpu_->fxaaRtv);
            D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
            sd.Format = td.Format;
            sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            sd.Texture2D.MostDetailedMip = 0;
            sd.Texture2D.MipLevels = 1;
            g_dx11.device->CreateShaderResourceView(gpu_->fxaaTex, &sd, &gpu_->fxaaSrv);
        }
        gpu_->fxaaW = w;
        gpu_->fxaaH = h;
    }
    if (!gpu_->fxaaRtv || !gpu_->fxaaSrv || !gpu_->rtSrv) return;
    // 无混合/无深度(GL 6095-6097状态保存段的等价终态)
    ctx->OMSetBlendState(gpu_->bsNone, nullptr, 0xFFFFFFFF);
    ctx->OMSetDepthStencilState(gpu_->dsTestOffNoWrite, 0);
    D3D11_VIEWPORT vp = {0, 0, (FLOAT)w, (FLOAT)h, 0.0f, 1.0f};
    ctx->RSSetViewports(1, &vp);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->PSSetSamplers(0, dxb::kSamplerCount, gpu_->samplers);
    dxb::FxaaParams fp = {};
    fp.uInvSize[0] = 1.0f / (float)w;
    fp.uInvSize[1] = 1.0f / (float)h;
    // Pass1: 粒子RT →(FXAA)→ scratch
    ctx->OMSetRenderTargets(1, &gpu_->fxaaRtv, nullptr);
    ctx->VSSetShader(gpu_->fxaaVS, nullptr, 0);
    ctx->PSSetShader(gpu_->fxaaPS, nullptr, 0);
    ctx->PSSetConstantBuffers(1, 1, &gpu_->cbFxaa);
    uploadCb(gpu_->cbFxaa, &fp, sizeof(fp));
    ctx->PSSetShaderResources(0, 1, &gpu_->rtSrv);   // t0=粒子RT
    ctx->Draw(3, 0);
    // Pass2: scratch →(拷回)→ 粒子RT(带DSV挂接=GL原FBO有深度附件; 不写)
    ID3D11ShaderResourceView* nullSrv = nullptr;
    ctx->PSSetShaderResources(0, 1, &nullSrv);        // 先解绑RT的SRV(防与RTV同资源hazard)
    ctx->OMSetRenderTargets(1, &gpu_->rtv, gpu_->rtDsv);
    ctx->VSSetShader(gpu_->fxaaVS, nullptr, 0);
    ctx->PSSetShader(gpu_->fxaaCopyPS, nullptr, 0);
    ctx->PSSetShaderResources(0, 1, &gpu_->fxaaSrv);  // t0=scratch
    ctx->Draw(3, 0);
    // 混合/深度/viewport由render()收尾统一恢复(调用方OM还原)
}

// ============================================================================
// #2343: 查看器面板AA — 静态mesh域超采样 (旧gpuscene #2055"渲染ss倍后box下采样"
// 语义迁移)。setViewerAaScale主线程直调(面板/RPC)=owner模式同snapshotBatch;
// render() Pass1a0S专属通道消费(离屏对+box程序本文件惰性构建)。
// ============================================================================
void ParticleSystem::setViewerAaScale(int ss) {
    if (ss < 1) ss = 1;
    if (ss > 4) ss = 4;   // 关/2x/4x (#9297风主档位保留)
    viewerAaScale_.store(ss);
}

void ParticleSystem::GPUResources::releaseSupersampleRT() {
    // #2343: 仅RT族(尺寸绑定资源); boxVS/boxPS/cbBox与尺寸无关,
    // 由releaseRenderState显式释放(设备重建域) — 档位切换(2x→4x)只
    // 重建RT不动程序, 避免kick单次守卫下程序被销毁后不可再生
    SAFE_RELEASE(ssSrv);    SAFE_RELEASE(ssRtv);    SAFE_RELEASE(ssTex);
    SAFE_RELEASE(ssDsv);    SAFE_RELEASE(ssDepthTex);
    ssW = ssH = 0; ssScale = 0;
    ssBroken = false;   // 对象已释放, 重试有意义(releaseRenderState设备重建路径)
}

// ============================================================================
// #2343 内嵌程序族换装/预热 — kick(见上方匿名ns)的回调落地:
// adopt=主线程blob→Create*Shader换装; precompile=F#2173 gen预热。
// ============================================================================
// kick回调主线程换装: blob→Create*Shader→gpu_; 已有对象跳过(幂等)。
// boxVS/boxPS与fxaa程序同族同源码各自Create持有(release路径统一)。
void ParticleSystem::adoptEmbeddedProgs(void* vsB, void* fxB, void* cpB, void* bxB) {
    ID3DBlob* vs = (ID3DBlob*)vsB;
    ID3DBlob* fx = (ID3DBlob*)fxB;
    ID3DBlob* cp = (ID3DBlob*)cpB;
    ID3DBlob* bx = (ID3DBlob*)bxB;
    auto rel = [&]() {
        if (vs) vs->Release();
        if (fx) fx->Release();
        if (cp) cp->Release();
        if (bx) bx->Release();
    };
    if (!gpu_ || !g_dx11.device) { rel(); return; }
    if (vs) {
        if (!gpu_->fxaaVS)
            g_dx11.device->CreateVertexShader(vs->GetBufferPointer(),
                vs->GetBufferSize(), nullptr, &gpu_->fxaaVS);
        if (!gpu_->boxVS)
            g_dx11.device->CreateVertexShader(vs->GetBufferPointer(),
                vs->GetBufferSize(), nullptr, &gpu_->boxVS);
    }
    if (fx && !gpu_->fxaaPS)
        g_dx11.device->CreatePixelShader(fx->GetBufferPointer(),
            fx->GetBufferSize(), nullptr, &gpu_->fxaaPS);
    if (cp && !gpu_->fxaaCopyPS)
        g_dx11.device->CreatePixelShader(cp->GetBufferPointer(),
            cp->GetBufferSize(), nullptr, &gpu_->fxaaCopyPS);
    if (bx && !gpu_->boxPS)
        g_dx11.device->CreatePixelShader(bx->GetBufferPointer(),
            bx->GetBufferSize(), nullptr, &gpu_->boxPS);
    rel();
}

// F#2173 gen预热: 内嵌fxaa/box四段同批编译落盘(与运行期kick/惰性路径
// 同源同entry同target同flags=0 → 同hash键, 首跑/新键磁盘HIT零闸门触碰)。
bool ParticleSystem::precompileEmbeddedProgs() {
    struct E { const char* src; const char* entry; const char* target; const char* rel; };
    const E es[] = {
        {kFxaaVS, "VSMain", "vs_5_0", "embed:fxaaVS"},
        {kFxaaPS, "PSMain", "ps_5_0", "embed:fxaaPS"},
        {kFxaaCopyPS, "PSMain", "ps_5_0", "embed:fxaaCopyPS"},
        {kBoxPS, "PSMain", "ps_5_0", "embed:boxPS"},
    };
    bool ok = true;
    for (const auto& e : es) {
        dx11SetCompileLabel(e.rel);   // (#2424) 内嵌源合成标签(GENFILE 上报)
        ID3DBlob* b = nullptr;
        if (dx11CompileShaderEx(e.src, e.entry, e.target, 0, &b) && b) {
            b->Release();
        } else {
            ok = false;
            dbgPrint("[particles] precompile: %s 失败: %s\n", e.rel,
                     dx11LastShaderError());
        }
    }
    dx11SetCompileLabel(nullptr);
    return ok;
}

void ParticleSystem::GPUResources::ensureSupersampleRT(int w, int h, int ss) {
    if (ssBroken) return;   // 真错误一次停用(防每帧重试风暴); releaseRenderState重置后可重试
    if (!g_dx11.device || w < 1 || h < 1) return;
    if (ssTex && ssW == w && ssH == h && ssScale == ss &&
        ssRtv && ssSrv && ssDsv) return;   // RT域就绪幂等(shader换装与否不影响)
    releaseSupersampleRT();
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = (UINT)w; td.Height = (UINT)h;
    td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr, &ssTex)) || !ssTex) {
        dbgPrint("[particles] #2343 supersample RT创建失败\n"); ssBroken = true; return;
    }
    D3D11_RENDER_TARGET_VIEW_DESC rd = {};
    rd.Format = td.Format;
    rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    g_dx11.device->CreateRenderTargetView(ssTex, &rd, &ssRtv);
    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = td.Format;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = 1;
    g_dx11.device->CreateShaderResourceView(ssTex, &sd, &ssSrv);
    D3D11_TEXTURE2D_DESC dd = td;
    dd.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;   // 与主RT深度同格式
    dd.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    if (FAILED(g_dx11.device->CreateTexture2D(&dd, nullptr, &ssDepthTex)) || !ssDepthTex) {
        dbgPrint("[particles] #2343 supersample深度创建失败\n"); ssBroken = true; return;
    }
    D3D11_DEPTH_STENCIL_VIEW_DESC dsd = {};
    dsd.Format = dd.Format;
    dsd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
    g_dx11.device->CreateDepthStencilView(ssDepthTex, &dsd, &ssDsv);
    ssW = w; ssH = h; ssScale = ss;   // RT域记账(下帧幂等快路径)
    if (!cbBox) cbBox = createCb(sizeof(BoxResolveCB));
    // box程序: 主线程运行期禁同步编译(#2228闸门cache-miss即拒) —
    // kick后台编译产blob, mainThreadPost回主线程换装(见下方kick函数);
    // 未就位期间本帧AA跳过(模型走常规通道), 换装后自动生效
    if (!boxVS || !boxPS) { kickBgCompileEmbeddedProgs(); return; }
    if (!cbBox || !ssRtv || !ssSrv || !ssDsv) { ssBroken = true; return; }
    dbgPrint("[particles] #2343 supersample RT %dx%d (ss=%d) built\n", w, h, ss);
}

// ============================================================================
// 流光点光能量RT(#2416两遍法deferred) — RT族与ssRT同模式(无深度面);
// lightPS=文件编译(gen预热磁盘HIT后主线程Create合法, #2228闸门语义)
// ============================================================================
void ParticleSystem::GPUResources::releaseLightRT() {  /*[S1#2563]*/
    SAFE_RELEASE(lightSrv); SAFE_RELEASE(lightRtv); SAFE_RELEASE(lightTex);
    lightW = lightH = 0;
    lightBroken = false;   // 对象已释放, 重试有意义(releaseRenderState设备重建路径)
    // (#2563) lightSceneTex 快照族已删 — 共享 scenesnap (dx11Shutdown 统一释放)
}

void ParticleSystem::GPUResources::ensureLightRT(int w, int h) {
    if (lightBroken) return;
    if (!g_dx11.device || w < 1 || h < 1) return;
    if (lightTex && lightW == w && lightH == h && lightRtv && lightSrv)
        return;   // RT域就绪幂等
    releaseLightRT();
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = (UINT)w; td.Height = (UINT)h;
    td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr, &lightTex)) || !lightTex) {
        dbgPrint("[particles] 流光点光能量RT创建失败\n"); lightBroken = true; return;
    }
    D3D11_RENDER_TARGET_VIEW_DESC rd = {};
    rd.Format = td.Format;
    rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    g_dx11.device->CreateRenderTargetView(lightTex, &rd, &lightRtv);
    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = td.Format;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = 1;
    g_dx11.device->CreateShaderResourceView(lightTex, &sd, &lightSrv);
    lightW = w; lightH = h;
    // 32B: uMode+uB+weatherLight(#2420 resolve乘法blend因子, 无sceneRect)
    if (!cbLight) cbLight = createCb(32);
    if (!cbLight || !lightRtv || !lightSrv) { lightBroken = true; return; }
}

// #2420 主循环粒子overlay合成后调用: 点光resolve ping-pong合成到场景RT —
// CopyResource场景→快照RT, PS读快照(t1)+能量RT(t0)以bsNone无blend直写
// 场景RT(absolute): 夜晚场景被天空暗化至~10%, 旧乘法blend src≤1上限×2
// 照不亮且comp顶饱和(1,1,1)光色全灭(夜自定义色失效根因); 采样场景原值
// 除回wl=完全恢复原图×光色, 昼夜统一(白天wl≈1退化同旧式)。
// 保存/恢复全部管线状态, 不污染主循环渲染状态。
void ParticleSystem::resolveLightToSceneDX() {
    if (!initialized_ || !gpu_ || gpu_->lightBroken || !g_dx11.context)
        return;
    if ((drawTypeMask_ & (1ull << 4)) == 0)
        return;   // 无流光点光链路(能量RT未画)
    if (!gpu_->lightResolveVS || !gpu_->lightPS || !gpu_->lightSrv ||
        !gpu_->cbLight || !gpu_->bsNone)
        return;
    auto* ctx = g_dx11.context;
    // 当前绑定RT(=场景RT, overlay合成后的最终目标)
    ID3D11RenderTargetView* dstRtv = nullptr;
    ID3D11DepthStencilView* dstDsv = nullptr;
    ctx->OMGetRenderTargets(1, &dstRtv, &dstDsv);
    if (!dstRtv) return;
    // 场景RT底层纹理(desc动态适配: sceneTex=B8G8R8A8无MSAA, #9656;
    // backbuffer直渲回退路径亦兼容) → CopyResource快照
    ID3D11Resource* dstRes = nullptr;
    dstRtv->GetResource(&dstRes);
    ID3D11Texture2D* sceneTex = static_cast<ID3D11Texture2D*>(dstRes);
    D3D11_TEXTURE2D_DESC sd = {};
    sceneTex->GetDesc(&sd);
    // 能量RT域(uLightDomain)=g_dx11.width/height — 与场景RT同尺寸1:1,
    // 不一致则UV归一域错位(防御: 跳过并打印, 正常不会发生)
    if ((int)sd.Width != lightFullW_ || (int)sd.Height != lightFullH_) {
        dbgPrint("[particles] #2420 resolve: 场景RT %ux%u != 光域 %dx%d, 跳过\n",
                 sd.Width, sd.Height, lightFullW_, lightFullH_);
        sceneTex->Release();
        dstRtv->Release();
        if (dstDsv) dstDsv->Release();
        return;
    }
    // (#2563) 私有 lightSceneTex 快照族已删 — 共享 scenesnap 服务:  /*[S1#2563]*/
    // srv() 取当帧场景内容 (前序粒子 overlay 已按区域 dirty 同步,
    // SYNCED 时零拷贝; STALE 时全屏重建, 内容等价原 CopyResource)
    ID3D11ShaderResourceView* lightSceneSrv = scenesnap::srv();
    if (!lightSceneSrv) {
        sceneTex->Release();
        dstRtv->Release();
        if (dstDsv) dstDsv->Release();
        return;
    }
    sceneTex->Release();
    // 保存管线状态
    ID3D11VertexShader* pvVS = nullptr;
    ID3D11PixelShader* pvPS = nullptr;
    ctx->VSGetShader(&pvVS, nullptr, nullptr);
    ctx->PSGetShader(&pvPS, nullptr, nullptr);
    ID3D11BlendState* pvBS = nullptr;
    UINT pvBSMask = 0xFFFFFFFF;
    ctx->OMGetBlendState(&pvBS, nullptr, &pvBSMask);
    ID3D11DepthStencilState* pvDS = nullptr;
    UINT pvDSRef = 0;
    ctx->OMGetDepthStencilState(&pvDS, &pvDSRef);
    UINT pvVpN = 1;
    D3D11_VIEWPORT pvVp = {};
    ctx->RSGetViewports(&pvVpN, &pvVp);
    // 保存RS+scissor(主循环调用点rs=天空pass残留的bbox scissor — 全屏三角
    // 被裁到天际线以上=提亮区呈扇形拱; 切rsCullNone无scissor全屏执行)
    ID3D11RasterizerState* pvRS = nullptr;
    ctx->RSGetState(&pvRS);
    D3D11_RECT pvSc[16] = {};
    UINT pvScN = 16;
    ctx->RSGetScissorRects(&pvScN, pvSc);
    ctx->RSSetState(gpu_->rsCullNone);
    ctx->RSSetScissorRects(0, nullptr);
    // 保存PS samplers(主循环调用点未绑粒子sampler族, s1未绑=采样恒0=光照全灭)
    ID3D11SamplerState* pvSam[dxb::kSamplerCount] = {};
    ctx->PSGetSamplers(0, dxb::kSamplerCount, pvSam);
    ctx->PSSetSamplers(0, dxb::kSamplerCount, gpu_->samplers);
    // cbLight: uMode(按亮度符号)+uB+天气光照色(恢复抵消天空暗化)
    // (#2564) 槽3 _p0=hdrOut: 1=场景快照线性光 — resolve 切线性 wrap 分支
    // (入口 pow1/2.2 解码显示域 → 原公式 → 出口 pow2.2 回线性, 公式零改动)
    float lcb[8] = {(sparkVfxD_ < 0.0f) ? 1.0f : 0.0f,
                    sparkVfxD_, 0.0f /*uPass弃用*/,
                    dx11HdrOut() ? 1.0f : 0.0f,
                    weatherLightR_, weatherLightG_, weatherLightB_, 0.0f};
    uploadCb(gpu_->cbLight, lcb, sizeof(lcb));
    D3D11_VIEWPORT vp = {0, 0, (FLOAT)lightFullW_, (FLOAT)lightFullH_,
                         0.0f, 1.0f};
    ctx->RSSetViewports(1, &vp);
    ctx->OMSetBlendState(gpu_->bsNone, nullptr, 0xFFFFFFFF);
    ctx->OMSetDepthStencilState(gpu_->dsTestOffNoWrite, 0);
    ctx->VSSetShader(gpu_->lightResolveVS, nullptr, 0);
    ctx->PSSetShader(gpu_->lightPS, nullptr, 0);
    ctx->PSSetConstantBuffers(1, 1, &gpu_->cbLight);
    // t0=能量RT(分布+光色) t1=场景快照(PS直读恢复+染色absolute写出)
    ID3D11ShaderResourceView* lSrvs[2] = {gpu_->lightSrv, lightSceneSrv};  /*[S1#2563]*/
    ctx->PSSetShaderResources(0, 2, lSrvs);
    ctx->IASetInputLayout(nullptr);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    // 单draw: PS内完成 恢复×光色×(1+光色·cov)+光色加成(正亮度)/遮暗(负亮度)
    ctx->Draw(3, 0);
    // 恢复主循环管线状态
    ID3D11ShaderResourceView* nullSrv[2] = {nullptr, nullptr};
    ctx->PSSetShaderResources(0, 2, nullSrv);
    ctx->PSSetSamplers(0, dxb::kSamplerCount, pvSam);
    for (int i = 0; i < dxb::kSamplerCount; i++)
        if (pvSam[i]) pvSam[i]->Release();
    if (pvRS) { ctx->RSSetState(pvRS); pvRS->Release(); }
    if (pvScN > 0 && pvScN < 16)
        ctx->RSSetScissorRects(pvScN, pvSc);
    ctx->OMSetRenderTargets(1, &dstRtv, dstDsv);
    if (pvVpN > 0) ctx->RSSetViewports(pvVpN, &pvVp);
    if (pvBS) { ctx->OMSetBlendState(pvBS, nullptr, pvBSMask); pvBS->Release(); }
    if (pvDS) { ctx->OMSetDepthStencilState(pvDS, pvDSRef); pvDS->Release(); }
    if (pvVS) { ctx->VSSetShader(pvVS, nullptr, 0); pvVS->Release(); }
    if (pvPS) { ctx->PSSetShader(pvPS, nullptr, 0); pvPS->Release(); }
    dstRtv->Release();
    if (dstDsv) dstDsv->Release();
    // (#2563) resolve 光照直写主 RT (光斑域 absolute 重写, 域外 discard) —  /*[S1#2563]*/
    // 写域无精确 CPU 侧跟踪, 保守全屏失效 (后续 ocean/快照消费者 srv() 全屏
    // 重建, 成本与原私有快照 CopyResource 相当)
    scenesnap::dirtyAll();
}



// ============================================================================
// (#2421) 渲染域热重载任务收集/签名已删除 — 数据驱动重构:
// buildReloadProgs 直接遍历 shaderMgr::groupSourcePaths("particles")
// (getSource登记即跟踪, 使用即纳入), 按文件名前缀推导 entry/target。
// 原 particleRenderDomainSig/collectReloadRenderDomainTasks 硬编码清单
// 漏掉光照三件套(vs/fs_light_resolve, fs_light_spot) = 热重载盲区根因。
// ============================================================================

// ============================================================================
// GPU缓冲回读诊断 [GL 1027-1043 逐行对应; 仅owner线程(上下文)可调]
// meshVarOff[type*258..+18] int / meshVerts[offset*32..+32] float —
// readRangeDX(staging拷贝+Map, GL glGetBufferSubData同步点等价)
// ============================================================================
void ParticleSystem::debugMeshReadback(int type, int* varOff18, float* sample8) {
    for (int i = 0; i < 18; i++) varOff18[i] = -777;
    for (int i = 0; i < 8; i++) sample8[i] = -777.0f;
    if (type < 0 || type >= 64) return;
    if (!gpu_ || !g_dx11.device || !g_dx11.context) return;
    // 窗口≤readScratch容量(2KB, dxb::kReadScratchBytes)
    if (gpu_->meshVarOff.buf)
        readRangeDX(gpu_->readScratch, gpu_->meshVarOff.buf,
                    (UINT)(type * 258 * 4), varOff18, 18 * 4);
    if (gpu_->meshVerts.buf && meshOffsets_[type] >= 0)
        readRangeDX(gpu_->readScratch, gpu_->meshVerts.buf,
                    (UINT)(meshOffsets_[type] * 2 * 16), sample8, 2 * 16);
}

// ============================================================================
// 诊断回读基建 — 粒子池staging整拷/窗口拷+Map(GL GetBufferSubData同构)
// ============================================================================
bool ParticleSystem::readParticlePoolDX(float* out, int nParticles) const {
    if (!out || nParticles <= 0 || !gpu_ || !gpu_->particles.buf ||
        !g_dx11.device || !g_dx11.context)
        return false;
    if (nParticles > gpu_->maxParticles) nParticles = gpu_->maxParticles;
    if (nParticles <= 0) return false;
    const size_t bytes = (size_t)nParticles * kParticleSlotBytes;
    // staging懒创建(容量=maxParticles×128B; 容量不足时释放重建)
    if (gpu_->diagStagingBytes < (int)bytes || !gpu_->diagStaging) {
        if (gpu_->diagStaging) {
            gpu_->diagStaging->Release();
            gpu_->diagStaging = nullptr;
            gpu_->diagStagingBytes = 0;
        }
        D3D11_BUFFER_DESC d = {};
        d.Usage = D3D11_USAGE_STAGING;
        d.ByteWidth = (UINT)((size_t)gpu_->maxParticles * kParticleSlotBytes);
        d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(g_dx11.device->CreateBuffer(&d, nullptr, &gpu_->diagStaging)))
            return false;
        gpu_->diagStagingBytes = (int)d.ByteWidth;
    }
    if (nParticles == gpu_->maxParticles)
        g_dx11.context->CopyResource(gpu_->diagStaging, gpu_->particles.buf);
    else {
        D3D11_BOX box;
        box.left = 0; box.right = (UINT)bytes;
        box.top = 0; box.bottom = 1; box.front = 0; box.back = 1;
        g_dx11.context->CopySubresourceRegion(gpu_->diagStaging, 0, 0, 0, 0,
                                              gpu_->particles.buf, 0, &box);
    }
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(g_dx11.context->Map(gpu_->diagStaging, 0, D3D11_MAP_READ, 0, &m)))
        return false;
    memcpy(out, m.pData, bytes);
    g_dx11.context->Unmap(gpu_->diagStaging, 0);
    return true;
}

// ============================================================================
// 诊断回读族 [GL 6130-6508 逐行对应]
// ============================================================================
// 回读type6鱼状态 — 每粒子8 floats
// (px,py,pz, vx,vy,vz, yaw, beatE); 全池拷贝后按type过滤
int ParticleSystem::readFishStates(std::vector<float>& out, int maxN) const {
    out.clear();
    if (!gpu_ || !initialized_) return 0;
    const int cnt = maxParticles_;
    std::vector<float> buf((size_t)cnt * PARTICLE_FLOATS, 0.0f);
    if (!readParticlePoolDX(buf.data(), cnt)) return 0;
    for (int i = 0; i < cnt && (int)out.size() / 8 < maxN; i++) {
        const float* pf = &buf[(size_t)i * PARTICLE_FLOATS];   // 32f/粒子
        if (pf[7] > 0.0f && pf[16] == 6.0f) {
            out.push_back(pf[0]);
            out.push_back(pf[1]);
            out.push_back(pf[2]);
            out.push_back(pf[4]);
            out.push_back(pf[5]);
            out.push_back(pf[6]);
            out.push_back(pf[15]);
            out.push_back(pf[9]);   // beatE(rotation.y)
        }
    }
    return (int)out.size() / 8;
}

// 行为域6粒子状态dump: 过滤behaviorOf(type)==6(内置鱼群+动态鱼缸),
// 回读pos/vel/size/type/texIdx — 邻近感知/逃离/群游行为诊断(RPC fish_dump)。
// 布局32f/粒子([0..23]主数据+[24..27]extra2+[28..31]extra3):
// [0..3]=posSize [4..7]=velLife [16]=typeColor.x [17]=typeColor.y
// maxScan=回读窗口上限(粒子数) — 活鱼集中在池前段(defrag有序), 8192窗口
// =1MB回读<1ms; 全池1M=128MB既慢又易撞rpcOnOwnerSync 10s超时。
int ParticleSystem::readFishDump(std::vector<FishDumpRow>& out, int maxN,
                                 int maxScan) const {
    out.clear();
    if (!gpu_ || !initialized_) return 0;
    int cnt = maxParticles_;
    if (maxScan > 0 && maxScan < cnt) {
        // 窗口精确化: 回读counter[81]=maxLiveSlot(活/待回收粒子索引上界,
        // defrag帧首收集) — 活鱼集中在[0,maxLive], 回读窗口=maxLive+1与
        // maxScan取大; 池1M全量=128MB回读既慢又易撞rpcOnOwnerSync 10s超时
        uint32_t ml = 0;
        if (!readRangeDX(gpu_->readScratch, gpu_->counters.buf,
                         81 * sizeof(uint32_t), &ml, sizeof(uint32_t)))
            return 0;
        int win = (int)ml + 1 + 1024;   // +1024: defrag帧首与本帧emit出生的余量
        cnt = win < maxScan ? win : maxScan;
        if (cnt < 8192) cnt = 8192;
        if (cnt > maxParticles_) cnt = maxParticles_;
    }
    std::vector<float> buf((size_t)cnt * PARTICLE_FLOATS, 0.0f);
    if (!readParticlePoolDX(buf.data(), cnt)) return 0;
    auto& reg = ParticleRegistry::instance();
    for (int i = 0; i < cnt && (int)out.size() < maxN; i++) {
        float* pf = &buf[(size_t)i * PARTICLE_FLOATS];   // 32f/粒子
        if (pf[7] <= 0.0f) continue;                       // velLife.w=死亡
        if (pf[16] < 0.0f || pf[16] >= (float)kMaxParticleTypes) continue;
        int t = (int)pf[16];
        if (reg.behaviorOf(t) != (int)ParticleType::Fish) continue;   // 行为域6
        FishDumpRow r;
        r.x = pf[0]; r.y = pf[1]; r.z = pf[2];
        r.vx = pf[4]; r.vy = pf[5]; r.vz = pf[6];
        r.sz = pf[3];
        r.type = t;
        r.tex = pf[17];
        r.idx = i;          // 槽位号
        r.life = pf[7];     // 寿命
        r.extra3x = pf[28]; // 航点(负)/年龄槽
        r.extra3y = pf[29]; // #2212 航段节律(4=idle/5=慢游; 0-3=夺食相位)
        r.extra2w = pf[27]; // #2212 航点持有到期time(负)/事件航点0
        out.push_back(r);
    }
    return (int)out.size();
}

// VS鱼尺寸公式全部输入单源快照(诊断用) [GL 6273-6376]
int ParticleSystem::dumpFishDiagnostics(std::vector<float>& out, int typeFilter,
                                        int maxFish, int* nTotal) const {
    out.clear();
    if (!gpu_ || !initialized_) return 0;
    if (maxFish < 1) maxFish = 1;
    if (maxFish > 20000) maxFish = 20000;
    const int cnt = maxParticles_;
    std::vector<float> buf((size_t)cnt * PARTICLE_FLOATS, 0.0f);
    if (!readParticlePoolDX(buf.data(), cnt)) return 0;
    // 活粒子槽: velLife.w>0, typeFilter>=0只留该type(测量无截断假象,
    // nTotal=过滤后总数不受maxFish截断), 每粒子原样拷32f(含尾部
    // extra2/extra3自定义状态槽, RPC报stride=32)
    int nFish = 0;
    int nAll = 0;
    for (int i = 0; i < cnt; i++) {
        if (buf[(size_t)i * PARTICLE_FLOATS + 7] > 0.0f) {
            if (typeFilter >= 0) {
                int ty = (int)(buf[(size_t)i * PARTICLE_FLOATS + 16] + 0.5f);
                if (ty != typeFilter) continue;
            }
            nAll++;
            if (nFish >= maxFish) continue;
            for (int k = 0; k < PARTICLE_FLOATS; k++)
                out.push_back(buf[(size_t)i * PARTICLE_FLOATS + k]);
            nFish++;
        }
    }
    if (nTotal) *nTotal = nAll;
    // env/uniform块(19): time, dt, ripplePersp, perturb, rAct, maskActive,
    // cx, cy, dw, dh, cosR, sinR, rtW, rtH, worldW, worldH, uvLocal, imgRectW, imgRectH
    out.push_back((float)env_.time);
    out.push_back(env_.deltaTime);
    out.push_back(ripplePersp_);
    out.push_back(ripplePerturbance_);
    out.push_back((rippleSimReady_ && queryRippleActive()) ? 1.0f : 0.0f);
    out.push_back(waterMaskActive_ ? 1.0f : 0.0f);
    out.push_back(waterMaskCenterX_);
    out.push_back(waterMaskCenterY_);
    out.push_back(waterMaskDispW_);
    out.push_back(waterMaskDispH_);
    out.push_back(waterMaskCosR_);
    out.push_back(waterMaskSinR_);
    out.push_back((float)screenW_);
    out.push_back((float)screenH_);
    out.push_back((float)worldW_);
    out.push_back((float)worldH_);
    out.push_back(maskUvLocal_ ? 1.0f : 0.0f);
    out.push_back(imgRectFbo_[2] > 1.0f ? imgRectFbo_[2] : 0.0f);
    out.push_back(imgRectFbo_[3] > 1.0f ? imgRectFbo_[3] : 0.0f);
    out.push_back(waterSpanTop_);   // env块19..20: 水域v区间
    out.push_back(waterSpanBot_);
    // env块21..32: 海洋3D对齐参数 (#9888 — CPU侧复算期望水线验证用)
    // A=(enable,camH,k,cPx) B=(horizonV,fovV,aspect,waveH) C=RT→图片UV仿射
    for (int i = 0; i < 4; i++) out.push_back(oceanAlignA_[i]);
    for (int i = 0; i < 4; i++) out.push_back(oceanAlignB_[i]);
    for (int i = 0; i < 4; i++) out.push_back(oceanAlignC_[i]);
    // Fish emitter块: [nEm] + 每emitter 12f(idx,mode,px,py,pz,sx,sy,sz,
    // view,rate,vfxE,waterFish) — 过滤门与uploadEmitterData waterFish判定
    // 同源(behaviorOf==6含动态鱼类型)
    int nEm = 0;
    std::vector<float> emBlock;
    for (size_t ei = 0; ei < emitters_.size(); ei++) {
        const auto& em = emitters_[ei];
        if (em.type != (int)ParticleType::Fish &&
            !((int)em.type >= (int)ParticleType::Count &&
              ParticleRegistry::instance().behaviorOf((int)em.type) == 6))
            continue;
        emBlock.push_back((float)ei);
        emBlock.push_back((float)em.emitPositionMode);
        emBlock.push_back(em.posX); emBlock.push_back(em.posY); emBlock.push_back(em.posZ);
        emBlock.push_back(em.sizeX); emBlock.push_back(em.sizeY); emBlock.push_back(em.sizeZ);
        emBlock.push_back(em.viewAngle);
        emBlock.push_back(em.emitRate);
        emBlock.push_back(em.vfxE);
        emBlock.push_back(computeEmitterWaterFish(em.posX, em.posY, em.sizeX, em.sizeY));
        nEm++;
    }
    out.push_back((float)nEm);
    out.insert(out.end(), emBlock.begin(), emBlock.end());
    // 全发射器紧凑尾块(#9888视投影验证): [nEmAll] + 每emitter 3f
    // (idx, type, viewAngle) — 非鱼类发射器(叶/鸟/雹等)视角滑条离线
    // 复算Rx(Δ)渲染屏幕位置(粒子槽extra.y→emitter映射)
    out.push_back((float)emitters_.size());
    for (size_t ei = 0; ei < emitters_.size(); ei++) {
        out.push_back((float)ei);
        out.push_back((float)emitters_[ei].type);
        out.push_back(emitters_[ei].viewAngle);
    }
    return nFish;
}

// update()尾部分隔采样 — 粒子池回读+25f/粒子帧流拼装 [GL 6415-6508]
void ParticleSystem::trackSample() {
    if (!trackActive_ || !gpu_ || !initialized_) return;
    const int cnt = maxParticles_;
    std::vector<float> buf((size_t)cnt * PARTICLE_FLOATS, 0.0f);
    if (!readParticlePoolDX(buf.data(), cnt)) return;

    const size_t kStride = 25;
    std::vector<float> frame;
    frame.reserve(2 + (size_t)cnt * kStride);
    frame.push_back((float)trackElapsed_);
    frame.push_back(0.0f);                              // n占位(frame[1]回填)
    int n = 0;
    for (int i = 0; i < cnt; i++) {
        const float* b = &buf[(size_t)i * PARTICLE_FLOATS];  // 32f/粒子
        if (b[7] <= 0.0f) continue;                       // velLife.w=life
        int type = (int)b[16];                            // typeColor.x
        if (trackTypeFilter_ >= 0 && type != trackTypeFilter_) continue;
        frame.push_back(b[0]);  frame.push_back(b[1]);  frame.push_back(b[2]);
        frame.push_back(b[4]);  frame.push_back(b[5]);  frame.push_back(b[6]);
        frame.push_back(b[15]);                          // yaw = angVel.w
        frame.push_back(b[9]);                           // rotation.y(鱼=beatE尾摆能量)
        frame.push_back(b[8]);                           // roll = rotation.x
        frame.push_back(b[3]);                           // size = posSize.w
        frame.push_back(b[7]);                           // life
        frame.push_back(b[13]);                          // seed = angVel.y
        frame.push_back(b[17]);                          // variant = typeColor.y
        frame.push_back(b[16]);                          // type
        frame.push_back((float)i);                       // slot
        frame.push_back(b[12]);                          // angVel.x = yawEMA cos
        frame.push_back(b[14]);                          // shapeParam = angVel.z
        frame.push_back(b[11]);                          // rotation.w = yawEMA sin
        frame.push_back(b[10]);                          // initLife = rotation.z
        frame.push_back(b[18]);                          // typeColor.z(鱼=pitchEMA-4编码)
        // 速度与头部朝向水平夹角(带符号°): 头=(−sin yaw,−cos yaw),
        // cos=点积, sin=叉积符号; 速度水平分量过小时记0°
        {
            float vx = b[4], vz = b[6], yaw = b[15];
            float hx = -std::sin(yaw), hz = -std::cos(yaw);
            float sxz = std::sqrt(vx * vx + vz * vz);
            float aDeg = 0.0f;
            if (sxz > 1e-4f) {
                float cs = (vx * hx + vz * hz) / sxz;
                float sn = (vx * hz - vz * hx) / sxz;
                aDeg = std::atan2(sn, cs) * (180.0f / 3.14159265f);
            }
            frame.push_back(aDeg);
        }
        float spd3 = std::sqrt(b[4] * b[4] + b[5] * b[5] + b[6] * b[6]);
        frame.push_back(spd3);
        // 状态机状态: yawEMA=atan2(sin槽,cos槽)(权威朝向, f4航向块唯一
        // 写+出生锚角, b11/b12原槽位恢复), pitchEMA=typeColor.z+4
        frame.push_back(std::atan2(b[11], b[12]) * (180.0f / 3.14159265f));
        frame.push_back(b[18] + 4.0f);
        // 真实渲染朝向与速度的3D夹角: 渲染头=Ry(yaw)Rx(pEMA)(0,0,-1)
        //   =(−cosP·sinYaw, sinP, −cosP·cosYaw), pEMA编码域守卫与VS一致
        {
            float rawH = b[18];
            float pE = (rawH > -6.0f && rawH < -2.6f)
                     ? std::max(-1.30f, std::min(1.30f, rawH + 4.0f)) : 0.0f;
            float spE = std::sin(pE), cpE = std::cos(pE);
            float yawH = b[15];
            float nx = -cpE * std::sin(yawH);
            float ny = spE;
            float nz = -cpE * std::cos(yawH);
            float rDeg = 0.0f;
            if (spd3 > 1e-4f) {
                float dot = (b[4] * nx + b[5] * ny + b[6] * nz) / spd3;
                dot = std::max(-1.0f, std::min(1.0f, dot));
                rDeg = std::acos(dot) * (180.0f / 3.14159265f);
            }
            frame.push_back(rDeg);
        }
        n++;
    }
    frame[1] = (float)n;
    trackData_.insert(trackData_.end(), frame.begin(), frame.end());
    trackFrames_++;
    if (trackFrames_ >= trackMaxFrames_ || trackElapsed_ >= trackMaxSec_)
        trackActive_ = false;
}

} // namespace particles

#endif // FCC_USE_DX11
