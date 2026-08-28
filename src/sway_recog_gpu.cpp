// ============================================================================
// sway_recog_gpu.cpp — #1694 v10 树林/草地物理数据识别 (纯 GPU Compute Shader)
//
// CPU 职责 (IO, 不参与识别算法): 图片下采样上传 / mask 上传 / CS 调度 /
//   结果回读 / 数值一致性校验 (vision 工具在本环境被禁用 → 用可审计的数值
//   证据替代多模态比对) / JSON+叠加图导出
// 识别算法全部在 res/shaders/sway/cs_recog_a.hlsl / cs_recog_b.hlsl
// ============================================================================
#ifdef FCC_USE_DX11

#include "sway_recog_gpu.h"
#include "dx11_context.h"       // dx11CompileShader / SAFE_RELEASE
#include "shader_manager.h"
#include "log.h"
#include "platform_time.h"      // platformGetTime

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <mutex>

// stb_image_write 实现体在 image_save.cpp (PNG 叠加图导出)
extern "C" int stbi_write_png(char const* filename, int w, int h, int comp,
                              const void* data, int stride_in_bytes);

namespace swayrecog {

// 前置声明 (实现在本文件尾部)
void validateAndBuildLines(Result& out, const uint8_t* maskF,
                           const uint8_t* maskG, int mres);
void buildStatsLine(Result& out);

// ============================================================================
// 常量 / cbuffer (与 HLSL 严格一致)
// ============================================================================
static constexpr int kMres = 256;                 // mask 分辨率 (WORK/4)
static_assert(kWorkRes == kMres * 4, "MSSCL=4");
static constexpr float kMinCells = 120.0f;        // CPU v9.1 离线校准
static constexpr float kCellSize = 16.0f;
static constexpr float kGHiF = 12.0f, kGLoF = 8.0f;    // 森林 绿优势阈
static constexpr float kGHiG = 16.0f, kGLoG = 10.0f;   // 草地 绿优势阈
static constexpr float kChainMinRows = 12.0f;     // 链最短行数 (≈0.012UV)
static constexpr float kChainStep = 3.0f;
static constexpr float kContourMaxSide = 500.0f;  // 树冠轮廓单侧最多角点
static constexpr float kTrunkStep = 4.0f;         // 树干线行采样步长
static constexpr float kWillowMaxHW = 20.0f;      // 柳枝最大平均半宽(工作px)
static constexpr float kAmpMinQ = 3.0f;   // 纹理幅值门限底(量化amp/2): amp≥6
                                          // +亮度自适应 lum*0.07 (slotBit);
                                          // 暗林(40)→6 平滑水(≤4)仍拒
static constexpr int kMaxCand = 32768;            // 候选上限 (与 hlsl MAXCAND 一致)

struct CBRecog {
    float r0[4];   // imgW imgH mres 0
    float r1[4];   // slot gHi gLo meanL
    float r2[4];   // lumHi lumLo minCells cellSize
    float r3[4];   // candN seedN fillCnt jfaStep
    float r4[4];   // chainMinRows chainStep contourMaxSide trunkStep
    float r5[4];   // willowMaxHW fillVal 0 0
};
static_assert(sizeof(CBRecog) == 96, "CBRecog must be 96 bytes");

const char* plantTypeName(int t) {
    static const char* kN[8] = { "pine", "willow", "broadleaf", "shrub",
                                 "grass_long", "grass_short", "reed",
                                 "clover" };
    return (t >= 0 && t < 8) ? kN[t] : "?";
}
const char* curveKindName(int k) {
    static const char* kN[4] = { "trunk", "crown", "willow_branch", "blade" };
    return (k >= 0 && k < 4) ? kN[k] : "?";
}

// ============================================================================
// GPU 资源 (惰性创建, per-device)
// ============================================================================
struct Gpu {
    ID3D11Device* dev = nullptr;
    ID3D11Texture2D* texImage = nullptr;
    ID3D11ShaderResourceView* srvImage = nullptr;
    ID3D11Texture2D* texFeat = nullptr;
    ID3D11ShaderResourceView* srvFeat = nullptr;
    ID3D11UnorderedAccessView* uavFeat = nullptr;
    ID3D11Texture2D* texLabel[2] = {};
    ID3D11ShaderResourceView* srvLabel[2] = {};
    ID3D11UnorderedAccessView* uavLabel[2] = {};
    ID3D11Texture2D* texMaskF = nullptr;
    ID3D11ShaderResourceView* srvMaskF = nullptr;
    ID3D11Texture2D* texMaskG = nullptr;
    ID3D11ShaderResourceView* srvMaskG = nullptr;
    ID3D11Texture2D* stLabel = nullptr;   // staging: JFA 标签 dump (诊断)

    ID3D11Buffer* bMisc = nullptr;   ID3D11UnorderedAccessView* uMisc = nullptr;
    ID3D11Buffer* bCand = nullptr;   ID3D11UnorderedAccessView* uCand = nullptr;
    ID3D11Buffer* bCell = nullptr;   ID3D11UnorderedAccessView* uCell = nullptr;
    ID3D11Buffer* bStatsE = nullptr; ID3D11UnorderedAccessView* uStatsE = nullptr;
    ID3D11ShaderResourceView* srvStatsE = nullptr;
    ID3D11Buffer* bSpMin = nullptr;  ID3D11UnorderedAccessView* uSpMin = nullptr;
    ID3D11ShaderResourceView* srvSpMin = nullptr;
    ID3D11Buffer* bSpMax = nullptr;  ID3D11UnorderedAccessView* uSpMax = nullptr;
    ID3D11ShaderResourceView* srvSpMax = nullptr;
    ID3D11Buffer* bEnt = nullptr;    ID3D11UnorderedAccessView* uEnt = nullptr;
    ID3D11ShaderResourceView* srvEnt = nullptr;
    ID3D11Buffer* bCHdr = nullptr;   ID3D11UnorderedAccessView* uCHdr = nullptr;
    ID3D11Buffer* bCPt = nullptr;    ID3D11UnorderedAccessView* uCPt = nullptr;
    ID3D11Buffer* bRowCnt = nullptr; ID3D11UnorderedAccessView* uRowCnt = nullptr;
    ID3D11Buffer* bRowOff = nullptr; ID3D11UnorderedAccessView* uRowOff = nullptr;
    ID3D11ShaderResourceView* srvRowOff = nullptr;
    ID3D11Buffer* bRun = nullptr;    ID3D11UnorderedAccessView* uRun = nullptr;
    ID3D11ShaderResourceView* srvRun = nullptr;
    ID3D11Buffer* bRunPrev = nullptr; ID3D11UnorderedAccessView* uRunPrev = nullptr;
    ID3D11ShaderResourceView* srvRunPrev = nullptr;
    // staging (回读)
    ID3D11Buffer* stMisc = nullptr;  ID3D11Buffer* stEnt = nullptr;
    ID3D11Buffer* stCHdr = nullptr;  ID3D11Buffer* stCPt = nullptr;
    ID3D11Buffer* stRowOff = nullptr;
    ID3D11Buffer* cb = nullptr;

    ID3D11ComputeShader* csA[13] = {};   // A: 8主核+5fill
    ID3D11ComputeShader* csB[8] = {};    // B: 7主核+1fill
    unsigned gen = (unsigned)-1;

    void release() {
        // 显式逐项释放 (混合类型数组无法统一 auto 遍历)
        SAFE_RELEASE(texImage);   SAFE_RELEASE(srvImage);
        SAFE_RELEASE(texFeat);    SAFE_RELEASE(srvFeat);  SAFE_RELEASE(uavFeat);
        for (int i = 0; i < 2; i++) {
            SAFE_RELEASE(texLabel[i]); SAFE_RELEASE(srvLabel[i]);
            SAFE_RELEASE(uavLabel[i]);
        }
        SAFE_RELEASE(texMaskF);   SAFE_RELEASE(srvMaskF);
        SAFE_RELEASE(texMaskG);   SAFE_RELEASE(srvMaskG);
        SAFE_RELEASE(stLabel);
        SAFE_RELEASE(bMisc);      SAFE_RELEASE(uMisc);
        SAFE_RELEASE(bCand);      SAFE_RELEASE(uCand);
        SAFE_RELEASE(bCell);      SAFE_RELEASE(uCell);
        SAFE_RELEASE(bStatsE);    SAFE_RELEASE(uStatsE); SAFE_RELEASE(srvStatsE);
        SAFE_RELEASE(bSpMin);     SAFE_RELEASE(uSpMin);  SAFE_RELEASE(srvSpMin);
        SAFE_RELEASE(bSpMax);     SAFE_RELEASE(uSpMax);  SAFE_RELEASE(srvSpMax);
        SAFE_RELEASE(bEnt);       SAFE_RELEASE(uEnt);    SAFE_RELEASE(srvEnt);
        SAFE_RELEASE(bCHdr);      SAFE_RELEASE(uCHdr);
        SAFE_RELEASE(bCPt);       SAFE_RELEASE(uCPt);
        SAFE_RELEASE(bRowCnt);    SAFE_RELEASE(uRowCnt);
        SAFE_RELEASE(bRowOff);    SAFE_RELEASE(uRowOff); SAFE_RELEASE(srvRowOff);
        SAFE_RELEASE(bRun);       SAFE_RELEASE(uRun);    SAFE_RELEASE(srvRun);
        SAFE_RELEASE(bRunPrev);   SAFE_RELEASE(uRunPrev); SAFE_RELEASE(srvRunPrev);
        SAFE_RELEASE(stMisc);     SAFE_RELEASE(stEnt);
        SAFE_RELEASE(stCHdr);     SAFE_RELEASE(stCPt);   SAFE_RELEASE(stRowOff);
        SAFE_RELEASE(cb);
        for (auto*& c : csA) SAFE_RELEASE(c);
        for (auto*& c : csB) SAFE_RELEASE(c);
        dev = nullptr;
    }
};
static Gpu s_gpu;
static std::mutex s_gpuMutex;
static std::string s_diagLabelPath;   // 诊断: JFA 标签域图 dump 路径

void setDiagLabelPath(const char* path) {
    s_diagLabelPath = path ? path : "";
}

// ============================================================================
// 创建辅助
// ============================================================================
static bool mkTex(ID3D11Device* dev, int w, int h, DXGI_FORMAT fmt, UINT bind,
                  ID3D11Texture2D** tex, ID3D11ShaderResourceView** srv,
                  ID3D11UnorderedAccessView** uav) {
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = fmt; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = bind;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, tex))) return false;
    if (srv && FAILED(dev->CreateShaderResourceView(*tex, nullptr, srv)))
        return false;
    if (uav) {
        D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
        ud.Format = fmt;
        ud.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
        if (FAILED(dev->CreateUnorderedAccessView(*tex, &ud, uav))) return false;
    }
    return true;
}
static bool mkStructured(ID3D11Device* dev, UINT elems, UINT stride,
                         ID3D11Buffer** buf, ID3D11UnorderedAccessView** uav,
                         ID3D11ShaderResourceView** srv,
                         ID3D11Buffer** staging) {
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = elems * stride;
    bd.Usage = D3D11_USAGE_DEFAULT;
    // UAV 绑定要求 buffer 创建时带 UNORDERED_ACCESS 标志 (否则 CreateUAV 失败)
    bd.BindFlags = D3D11_BIND_SHADER_RESOURCE |
                   (uav ? D3D11_BIND_UNORDERED_ACCESS : 0u);
    bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    bd.StructureByteStride = stride;
    if (FAILED(dev->CreateBuffer(&bd, nullptr, buf))) return false;
    if (uav) {
        D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
        ud.Format = DXGI_FORMAT_UNKNOWN;
        ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        ud.Buffer.NumElements = elems;
        if (FAILED(dev->CreateUnorderedAccessView(*buf, &ud, uav))) return false;
    }
    if (srv) {
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
        sd.Format = DXGI_FORMAT_UNKNOWN;
        sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        sd.Buffer.NumElements = elems;
        if (FAILED(dev->CreateShaderResourceView(*buf, &sd, srv))) return false;
    }
    if (staging) {
        D3D11_BUFFER_DESC sd = *(&bd);
        sd.Usage = D3D11_USAGE_STAGING;
        sd.BindFlags = 0;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        sd.MiscFlags = 0;
        sd.StructureByteStride = 0;
        if (FAILED(dev->CreateBuffer(&sd, nullptr, staging))) return false;
    }
    return true;
}

// ============================================================================
// CS 编译 (带磁盘缓存, dx11CompileShader 内容寻址)
// ============================================================================
struct CsEntry { const char* name; };
static const CsEntry kEntriesA[] = {
    "csFeatures", "csSlotStats", "csSeeds", "csSeedCompact", "csSeedLabel",
    "csJFA", "csAggregate", "csRowSpans",
    "csFill1", "csFill2", "csFill3", "csFill5", "csFill6", "csFill7",
};
static const CsEntry kEntriesB[] = {
    "csClassify", "csContour", "csRunCount", "csRowPrefix", "csRunEmit",
    "csStitch", "csChainEmit", "csFill7",
};
static int compileAll(ID3D11Device* dev) {
    const char* srcA = shaderMgr::getSource("sway/cs_recog_a.hlsl", "sway");
    const char* srcB = shaderMgr::getSource("sway/cs_recog_b.hlsl", "sway");
    if (!srcA || !srcB) {
        printf("[识别#1694] shaderMgr源码缺失: A=%p B=%p\n", (const void*)srcA,
               (const void*)srcB);
        return -1;
    }
    int ok = 0;
    int idx = 0;
    for (const auto& e : kEntriesA) {
        ID3DBlob* blob = nullptr;
        bool compiled = dx11CompileShader(srcA, e.name, "cs_5_0", &blob) && blob;
        if (!compiled) {
            printf("[识别#1694] CS编译失败: A/%s\n", e.name);
            return -1;
        }
        if (SUCCEEDED(dev->CreateComputeShader(blob->GetBufferPointer(),
                                               blob->GetBufferSize(), nullptr,
                                               &s_gpu.csA[idx++])))
            ++ok;
        else
            printf("[识别#1694] CreateComputeShader失败: A/%s\n", e.name);
        blob->Release();
    }
    idx = 0;
    for (const auto& e : kEntriesB) {
        ID3DBlob* blob = nullptr;
        bool compiled = dx11CompileShader(srcB, e.name, "cs_5_0", &blob) && blob;
        if (!compiled) {
            printf("[识别#1694] CS编译失败: B/%s\n", e.name);
            return -1;
        }
        if (SUCCEEDED(dev->CreateComputeShader(blob->GetBufferPointer(),
                                               blob->GetBufferSize(), nullptr,
                                               &s_gpu.csB[idx++])))
            ++ok;
        else
            printf("[识别#1694] CreateComputeShader失败: B/%s\n", e.name);
        blob->Release();
    }
    if (ok <= 0) printf("[识别#1694] compileAll ok=%d\n", ok);
    return ok;
}

// A 文件核索引
enum CsA {
    A_Features = 0, A_SlotStats, A_Seeds, A_SeedCompact, A_SeedLabel,
    A_JFA, A_Aggregate, A_RowSpans, A_Fill1, A_Fill2, A_Fill3, A_Fill5,
    A_Fill6, A_Fill7, A_Count
};
// B 文件核索引
enum CsB {
    B_Classify = 0, B_Contour, B_RunCount, B_RowPrefix, B_RunEmit, B_Stitch,
    B_ChainEmit, B_Fill7, B_Count
};

static bool ensureDevice(ID3D11Device* dev) {
    if (s_gpu.dev == dev && s_gpu.csA[0] &&
        s_gpu.gen == shaderMgr::version())
        return true;
    s_gpu.release();
    s_gpu.dev = dev;
    // 失败定位: 资源创建失败打印行号+设备移除原因 (TDR定位)
    auto tryStep = [](bool ok, int line) {
        if (!ok) {
            HRESULT rm = s_gpu.dev ? s_gpu.dev->GetDeviceRemovedReason()
                                   : E_POINTER;
            printf("[识别#1694] 资源/CS创建失败 @ensureDevice line %d "
                   "(removed=0x%08lX)\n",
                   line, (unsigned long)rm);
        }
        return ok;
    };
    if (!tryStep(mkTex(dev, kWorkRes, kWorkRes, DXGI_FORMAT_R8G8B8A8_UNORM,
                       D3D11_BIND_SHADER_RESOURCE, &s_gpu.texImage,
                       &s_gpu.srvImage, nullptr),
                 __LINE__))
        return false;
    if (!tryStep(mkTex(dev, kWorkRes, kWorkRes, DXGI_FORMAT_R32_UINT,
                       D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
                       &s_gpu.texFeat, &s_gpu.srvFeat, &s_gpu.uavFeat),
                 __LINE__))
        return false;
    for (int i = 0; i < 2; i++)
        if (!tryStep(mkTex(dev, kWorkRes, kWorkRes, DXGI_FORMAT_R32_UINT,
                           D3D11_BIND_SHADER_RESOURCE |
                               D3D11_BIND_UNORDERED_ACCESS,
                           &s_gpu.texLabel[i], &s_gpu.srvLabel[i],
                           &s_gpu.uavLabel[i]),
                     __LINE__))
            return false;
    if (!tryStep(mkTex(dev, kMres, kMres, DXGI_FORMAT_R8_UNORM,
                       D3D11_BIND_SHADER_RESOURCE, &s_gpu.texMaskF,
                       &s_gpu.srvMaskF, nullptr),
                 __LINE__))
        return false;
    if (!tryStep(mkTex(dev, kMres, kMres, DXGI_FORMAT_R8_UNORM,
                       D3D11_BIND_SHADER_RESOURCE, &s_gpu.texMaskG,
                       &s_gpu.srvMaskG, nullptr),
                 __LINE__))
        return false;
    {   // staging: JFA 标签域 dump (诊断, 创建失败仅关闭诊断不致命)
        D3D11_TEXTURE2D_DESC sd = {};
        sd.Width = kWorkRes; sd.Height = kWorkRes;
        sd.MipLevels = 1; sd.ArraySize = 1;
        sd.Format = DXGI_FORMAT_R32_UINT; sd.SampleDesc.Count = 1;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        dev->CreateTexture2D(&sd, nullptr, &s_gpu.stLabel);
    }
    // buffers: misc/cand/cell/statsE/spans/ent/chdr/cpt/rowcnt/rowoff/run
    if (!tryStep(mkStructured(dev, 16, 4, &s_gpu.bMisc, &s_gpu.uMisc, nullptr,
                              &s_gpu.stMisc),
                 __LINE__))
        return false;
    // 候选/种子共缓冲: [0,MAXCAND)=候选 [MAXCAND,2*MAXCAND)=种子
    if (!tryStep(mkStructured(dev, kMaxCand * 2, 16, &s_gpu.bCand,
                              &s_gpu.uCand, nullptr, nullptr),
                 __LINE__))
        return false;
    if (!tryStep(mkStructured(dev, 64 * 64, 4, &s_gpu.bCell, &s_gpu.uCell,
                              nullptr, nullptr),
                 __LINE__))
        return false;
    if (!tryStep(mkStructured(dev, 1024 * 10, 4, &s_gpu.bStatsE, &s_gpu.uStatsE,
                              &s_gpu.srvStatsE, nullptr),
                 __LINE__))
        return false;
    if (!tryStep(mkStructured(dev, 1024 * kWorkRes, 4, &s_gpu.bSpMin,
                              &s_gpu.uSpMin, &s_gpu.srvSpMin, nullptr),
                 __LINE__))
        return false;
    if (!tryStep(mkStructured(dev, 1024 * kWorkRes, 4, &s_gpu.bSpMax,
                              &s_gpu.uSpMax, &s_gpu.srvSpMax, nullptr),
                 __LINE__))
        return false;
    if (!tryStep(mkStructured(dev, 1024 * 4, 16, &s_gpu.bEnt, &s_gpu.uEnt,
                              &s_gpu.srvEnt, &s_gpu.stEnt),
                 __LINE__))
        return false;
    if (!tryStep(mkStructured(dev, kMaxCurves, 16, &s_gpu.bCHdr, &s_gpu.uCHdr,
                              nullptr, &s_gpu.stCHdr),
                 __LINE__))
        return false;
    if (!tryStep(mkStructured(dev, kMaxCurvePts, 16, &s_gpu.bCPt, &s_gpu.uCPt,
                              nullptr, &s_gpu.stCPt),
                 __LINE__))
        return false;
    if (!tryStep(mkStructured(dev, kWorkRes, 4, &s_gpu.bRowCnt, &s_gpu.uRowCnt,
                              nullptr, nullptr),
                 __LINE__))
        return false;
    if (!tryStep(mkStructured(dev, kWorkRes + 1, 4, &s_gpu.bRowOff,
                              &s_gpu.uRowOff, &s_gpu.srvRowOff,
                              &s_gpu.stRowOff),
                 __LINE__))
        return false;
    if (!tryStep(mkStructured(dev, 65536, 16, &s_gpu.bRun, &s_gpu.uRun,
                              &s_gpu.srvRun, nullptr),
                 __LINE__))
        return false;
    if (!tryStep(mkStructured(dev, 65536, 4, &s_gpu.bRunPrev, &s_gpu.uRunPrev,
                              &s_gpu.srvRunPrev, nullptr),
                 __LINE__))
        return false;
    D3D11_BUFFER_DESC cbd = {};
    cbd.ByteWidth = sizeof(CBRecog);
    cbd.Usage = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (!tryStep(SUCCEEDED(dev->CreateBuffer(&cbd, nullptr, &s_gpu.cb)),
                 __LINE__))
        return false;
    if (!tryStep(compileAll(dev) > 0, __LINE__)) return false;
    return true;
}

// ============================================================================
// 调度辅助
// ============================================================================
static void setCB(ID3D11DeviceContext* ctx, const CBRecog& c) {
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(ctx->Map(s_gpu.cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        memcpy(m.pData, &c, sizeof(c));
        ctx->Unmap(s_gpu.cb, 0);
    }
}
struct SRVBind { UINT slot; ID3D11ShaderResourceView* srv; };
struct UAVBind { UINT slot; ID3D11UnorderedAccessView* uav; };
static void runCS(ID3D11DeviceContext* ctx, ID3D11ComputeShader* cs,
                  UINT gx, UINT gy, UINT gz,
                  std::initializer_list<SRVBind> srvs,
                  std::initializer_list<UAVBind> uavs) {
    ctx->CSSetShader(cs, nullptr, 0);
    ctx->CSSetConstantBuffers(0, 1, &s_gpu.cb);
    ID3D11ShaderResourceView* ns[16] = {};
    ctx->CSSetShaderResources(0, 16, ns);
    ID3D11UnorderedAccessView* nu[8] = {};
    ctx->CSSetUnorderedAccessViews(0, 8, nu, nullptr);
    for (const auto& b : srvs) ctx->CSSetShaderResources(b.slot, 1, &b.srv);
    for (const auto& b : uavs)
        ctx->CSSetUnorderedAccessViews(b.slot, 1, &b.uav, nullptr);
    ctx->Dispatch(gx, gy, gz);
}
static void unbindAll(ID3D11DeviceContext* ctx) {
    ID3D11ShaderResourceView* ns[16] = {};
    ctx->CSSetShaderResources(0, 16, ns);
    ID3D11UnorderedAccessView* nu[8] = {};
    ctx->CSSetUnorderedAccessViews(0, 8, nu, nullptr);
    ctx->CSSetShader(nullptr, nullptr, 0);
}
// staging 回读 (阻塞; 全量拷贝后取前 bytes 字节)
static bool readStaging(ID3D11DeviceContext* ctx, ID3D11Buffer* staging,
                        void* dst, size_t bytes) {
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m))) return false;
    memcpy(dst, m.pData, bytes);
    ctx->Unmap(staging, 0);
    return true;
}

// ============================================================================
// 图片下采样 (IO: pw×ph RGBA → 1024² RGBA, box filter)
// ============================================================================
static void downsampleRGBA(const uint8_t* src, int pw, int ph,
                           std::vector<uint8_t>& dst) {
    dst.assign((size_t)kWorkRes * kWorkRes * 4, 0);
    for (int y = 0; y < kWorkRes; y++) {
        int sy0 = (int)((int64_t)y * ph / kWorkRes);
        int sy1 = (std::max)(sy0 + 1,
                             (int)(((int64_t)(y + 1) * ph) / kWorkRes));
        for (int x = 0; x < kWorkRes; x++) {
            int sx0 = (int)((int64_t)x * pw / kWorkRes);
            int sx1 = (std::max)(sx0 + 1,
                                 (int)(((int64_t)(x + 1) * pw) / kWorkRes));
            int s[4] = { 0, 0, 0, 0 };
            int n = 0;
            for (int sy = sy0; sy < sy1 && sy < ph; sy++) {
                const uint8_t* row = src + (size_t)sy * pw * 4;
                for (int sx = sx0; sx < sx1 && sx < pw; sx++) {
                    const uint8_t* p = row + (size_t)sx * 4;
                    s[0] += p[0]; s[1] += p[1]; s[2] += p[2]; s[3] += p[3];
                    n++;
                }
            }
            uint8_t* d = &dst[((size_t)y * kWorkRes + x) * 4];
            if (n) {
                d[0] = (uint8_t)(s[0] / n); d[1] = (uint8_t)(s[1] / n);
                d[2] = (uint8_t)(s[2] / n); d[3] = (uint8_t)(s[3] / n);
            }
        }
    }
}

// ============================================================================
// 识别主入口
// ============================================================================
bool recognize(ID3D11Device* dev, ID3D11DeviceContext* ctx,
               const uint8_t* px, int pw, int ph,
               const uint8_t* maskF, const uint8_t* maskG, int mres,
               Result& out) {
    out = Result{};
    if (!dev || !ctx || !px || pw < 16 || ph < 16) return false;
    if (mres != kMres) {
        dbgPrint("[识别#1694] mask分辨率必须=%d (got %d)\n", kMres, mres);
        return false;
    }
    if (!ensureDevice(dev)) {
        dbgPrint("[识别#1694] GPU资源/CS编译失败\n");
        return false;
    }

    const double t0 = platformGetTime();
    // ── 上传 (IO) ──
    std::vector<uint8_t> work;
    downsampleRGBA(px, pw, ph, work);
    ctx->UpdateSubresource(s_gpu.texImage, 0, nullptr, work.data(),
                           kWorkRes * 4, 0);
    for (int slot = 0; slot < 2; slot++) {
        const uint8_t* m = slot == 0 ? maskF : maskG;
        std::vector<uint8_t> zeros;
        if (!m) { zeros.assign((size_t)kMres * kMres, 0); m = zeros.data(); }
        ctx->UpdateSubresource(slot == 0 ? s_gpu.texMaskF : s_gpu.texMaskG, 0,
                               nullptr, m, kMres, 0);
    }

    // ── 清零: misc=0, cell=0, statsE=0, spanMin=0xFFFFFFFF, spanMax=0 ──
    {
        uint32_t z16[16] = {};
        ctx->UpdateSubresource(s_gpu.bMisc, 0, nullptr, z16, 0, 0);
    }
    CBRecog cbBase = {};
    cbBase.r0[0] = (float)pw; cbBase.r0[1] = (float)ph; cbBase.r0[2] = (float)kMres;
    cbBase.r2[2] = kMinCells; cbBase.r2[3] = kCellSize;
    cbBase.r4[0] = kChainMinRows; cbBase.r4[1] = kChainStep;
    cbBase.r4[2] = kContourMaxSide; cbBase.r4[3] = kTrunkStep;
    cbBase.r5[0] = kWillowMaxHW;
    cbBase.r5[3] = kAmpMinQ;
    setCB(ctx, [&] { CBRecog c = cbBase; c.r3[2] = 64 * 64; c.r5[1] = 0; return c; }());
    runCS(ctx, s_gpu.csA[A_Fill3], (64 * 64 + 255) / 256, 1, 1, {}, { {3, s_gpu.uCell} });
    setCB(ctx, [&] { CBRecog c = cbBase; c.r3[2] = 1024 * 10; c.r5[1] = 0; return c; }());
    runCS(ctx, s_gpu.csA[A_Fill5], (1024 * 10 + 255) / 256, 1, 1, {}, { {5, s_gpu.uStatsE} });
    setCB(ctx, [&] { CBRecog c = cbBase; c.r3[2] = 1024 * kWorkRes; c.r5[1] = 0xFFFFFFFF; return c; }());
    runCS(ctx, s_gpu.csA[A_Fill6], (1024 * kWorkRes + 255) / 256, 1, 1, {}, { {6, s_gpu.uSpMin} });
    setCB(ctx, [&] { CBRecog c = cbBase; c.r3[2] = 1024 * kWorkRes; c.r5[1] = 0; return c; }());
    runCS(ctx, s_gpu.csA[A_Fill7], (1024 * kWorkRes + 255) / 256, 1, 1, {}, { {7, s_gpu.uSpMax} });

    // ── 特征纹理 ──
    setCB(ctx, cbBase);
    runCS(ctx, s_gpu.csA[A_Features], kWorkRes / 8, kWorkRes / 8, 1,
          { {0, s_gpu.srvImage}, {1, s_gpu.srvMaskF}, {2, s_gpu.srvMaskG} },
          { {0, s_gpu.uavFeat} });

    double tGpu0 = platformGetTime();
    // ── 每槽: 统计→种子→compact→JFA→聚合→行跨度→分型→轮廓→链 ──
    for (int slot = 0; slot < 2; slot++) {
        const bool isForest = slot == 0;
        CBRecog cb = cbBase;
        cb.r1[0] = (float)slot;
        cb.r1[1] = isForest ? kGHiF : kGHiG;
        cb.r1[2] = isForest ? kGLoF : kGLoG;
        setCB(ctx, cb);
        runCS(ctx, s_gpu.csA[A_SlotStats], kWorkRes / 8, kWorkRes / 8, 1,
              { {3, s_gpu.srvFeat} }, { {1, s_gpu.uMisc} });
        // 回读槽统计 → meanL (受光判据基准)
        uint32_t misc[16] = {};
        ctx->CopyResource(s_gpu.stMisc, s_gpu.bMisc);
        readStaging(ctx, s_gpu.stMisc, misc, sizeof(misc));
        const uint32_t sumL = isForest ? misc[0] : misc[2];
        const uint32_t cntL = isForest ? misc[1] : misc[3];
        const float meanL = cntL ? (float)sumL / (float)cntL : 96.0f;
        cb.r1[3] = meanL;
        cb.r2[0] = meanL + 2.0f;    // lumHi (受光种子)
        cb.r2[1] = meanL - 6.0f;    // lumLo (生长下限)
        // misc 槽段复用清零: 只清 [6]cand [7]seed (ptCnt[4]/hdrCnt[5] 全局累计!)
        setCB(ctx, [&] {
            CBRecog c = cb; c.r3[2] = 2; c.r5[1] = 0; c.r5[2] = 6; return c;
        }());
        runCS(ctx, s_gpu.csA[A_Fill1], 1, 1, 1, {}, { {1, s_gpu.uMisc} });
        // 种子: 清格元格 → 局部极大候选
        setCB(ctx, [&] { CBRecog c = cb; c.r3[2] = 64 * 64; c.r5[1] = 0; return c; }());
        runCS(ctx, s_gpu.csA[A_Fill3], (64 * 64 + 255) / 256, 1, 1, {}, { {3, s_gpu.uCell} });
        setCB(ctx, cb);
        runCS(ctx, s_gpu.csA[A_Seeds], kWorkRes / 8, kWorkRes / 8, 1,
              { {3, s_gpu.srvFeat} },
              { {1, s_gpu.uMisc}, {2, s_gpu.uCand}, {3, s_gpu.uCell} });
        ctx->CopyResource(s_gpu.stMisc, s_gpu.bMisc);
        readStaging(ctx, s_gpu.stMisc, misc, sizeof(misc));
        const uint32_t candN = misc[6];
        // misc 清零 [6][7] → 紧凑种子 (ptCnt/hdrCnt 跨槽累计, 勿清!)
        setCB(ctx, [&] {
            CBRecog c = cb; c.r3[2] = 2; c.r5[1] = 0; c.r5[2] = 6; return c;
        }());
        runCS(ctx, s_gpu.csA[A_Fill1], 1, 1, 1, {}, { {1, s_gpu.uMisc} });
        cb.r3[0] = (float)candN;
        setCB(ctx, cb);
        runCS(ctx, s_gpu.csA[A_SeedCompact], candN / 64 + 1, 1, 1,
              {}, { {1, s_gpu.uMisc}, {2, s_gpu.uCand}, {3, s_gpu.uCell} });
        ctx->CopyResource(s_gpu.stMisc, s_gpu.bMisc);
        readStaging(ctx, s_gpu.stMisc, misc, sizeof(misc));
        const uint32_t seedN = misc[7];
        cb.r3[1] = (float)seedN;
        setCB(ctx, cb);
        if (slot == 0) out.seedF = (int)seedN; else out.seedG = (int)seedN;

        // JFA: 清标签 → 种子落位 → 10 遍跳步 (512..1)
        const UINT z[4] = {};
        ctx->ClearUnorderedAccessViewUint(s_gpu.uavLabel[0], z);
        ctx->ClearUnorderedAccessViewUint(s_gpu.uavLabel[1], z);
        if (seedN > 0) {
            runCS(ctx, s_gpu.csA[A_SeedLabel], seedN / 64 + 1, 1, 1,
                  {}, { {2, s_gpu.uCand}, {4, s_gpu.uavLabel[0]} });
            int readIdx = 0;
            for (int step = 512; step >= 1; step >>= 1) {
                cb.r3[3] = (float)step;
                setCB(ctx, cb);
                const int writeIdx = 1 - readIdx;
                runCS(ctx, s_gpu.csA[A_JFA], kWorkRes / 8, kWorkRes / 8, 1,
                      { {4, s_gpu.srvLabel[readIdx]} },
                      { {2, s_gpu.uCand}, {4, s_gpu.uavLabel[writeIdx]} });
                readIdx = writeIdx;
            }
            // 10遍后最终标签在 label[0]
            // 诊断: JFA 标签域调色板 dump (slot0, 审计域形态/行稀机制)
            if (slot == 0 && !s_diagLabelPath.empty() && s_gpu.stLabel) {
                ctx->CopyResource(s_gpu.stLabel, s_gpu.texLabel[0]);
                D3D11_MAPPED_SUBRESOURCE m;
                if (SUCCEEDED(ctx->Map(s_gpu.stLabel, 0, D3D11_MAP_READ, 0,
                                       &m))) {
                    std::vector<uint8_t> rgb((size_t)kWorkRes * kWorkRes * 4,
                                             0);
                    const uint32_t* lab = (const uint32_t*)m.pData;
                    for (size_t i = 0; i < (size_t)kWorkRes * kWorkRes; i++) {
                        uint32_t l = lab[i];
                        if (!l) continue;
                        uint32_t h = l * 2654435761u;
                        rgb[i * 4 + 0] = (uint8_t)(h >> 16);
                        rgb[i * 4 + 1] = (uint8_t)(h >> 8);
                        rgb[i * 4 + 2] = (uint8_t)h;
                        rgb[i * 4 + 3] = 255;
                    }
                    ctx->Unmap(s_gpu.stLabel, 0);
                    stbi_write_png(s_diagLabelPath.c_str(), kWorkRes,
                                   kWorkRes, 4, rgb.data(), kWorkRes * 4);
                }
            }
            runCS(ctx, s_gpu.csA[A_Aggregate], kWorkRes / 8, kWorkRes / 8, 1,
                  { {3, s_gpu.srvFeat}, {4, s_gpu.srvLabel[0]} },
                  { {1, s_gpu.uMisc}, {5, s_gpu.uStatsE} });
            runCS(ctx, s_gpu.csA[A_RowSpans], kWorkRes / 8, kWorkRes / 8, 1,
                  { {3, s_gpu.srvFeat}, {4, s_gpu.srvLabel[0]} },
                  { {6, s_gpu.uSpMin}, {7, s_gpu.uSpMax} });
        }

        // 分型+树干曲线 + 树冠封闭曲线 (管线B; 槽1依赖槽0实体已写 → 顺序保证)
        runCS(ctx, s_gpu.csB[B_Classify], kMaxEntitiesSlot / 64, 1, 1,
              { {3, s_gpu.srvFeat}, {6, s_gpu.srvSpMin}, {7, s_gpu.srvSpMax},
                {8, s_gpu.srvStatsE} },
              { {0, s_gpu.uMisc}, {1, s_gpu.uEnt}, {2, s_gpu.uCHdr},
                {3, s_gpu.uCPt} });
        runCS(ctx, s_gpu.csB[B_Contour], kMaxEntitiesSlot / 64, 1, 1,
              { {6, s_gpu.srvSpMin}, {7, s_gpu.srvSpMax}, {8, s_gpu.srvStatsE},
                {12, s_gpu.srvEnt} },
              { {0, s_gpu.uMisc}, {2, s_gpu.uCHdr}, {3, s_gpu.uCPt} });
        // 草叶/柳枝链: 逐行游程 → 前缀和 → 串接 → 曲线
        runCS(ctx, s_gpu.csB[B_RunCount], kWorkRes / 64, 1, 1,
              { {3, s_gpu.srvFeat} }, { {4, s_gpu.uRowCnt} });
        runCS(ctx, s_gpu.csB[B_RowPrefix], 1, 1, 1,
              {}, { {4, s_gpu.uRowCnt}, {5, s_gpu.uRowOff} });
        uint32_t ro[kWorkRes + 1] = {};
        ctx->CopyResource(s_gpu.stRowOff, s_gpu.bRowOff);
        readStaging(ctx, s_gpu.stRowOff, ro, sizeof(ro));
        const uint32_t runN = ro[kWorkRes];
        if (slot == 0) out.chainF = (int)runN; else out.chainG = (int)runN;
        setCB(ctx, [&] { CBRecog c = cb; c.r3[2] = 65536; c.r5[1] = 0xFFFFFFFF; return c; }());
        runCS(ctx, s_gpu.csB[B_Fill7], 65536 / 256, 1, 1, {}, { {7, s_gpu.uRunPrev} });
        setCB(ctx, cb);
        // 每 run 一个线程 (B_RunEmit 存储索引=线程id; rowOff 走 SRV)
        runCS(ctx, s_gpu.csB[B_RunEmit], runN / 64 + 1, 1, 1,
              { {3, s_gpu.srvFeat}, {11, s_gpu.srvRowOff} },
              { {6, s_gpu.uRun} });
        runCS(ctx, s_gpu.csB[B_Stitch], runN / 64 + 1, 1, 1,
              { {9, s_gpu.srvRun}, {11, s_gpu.srvRowOff} },
              { {7, s_gpu.uRunPrev} });
        runCS(ctx, s_gpu.csB[B_ChainEmit], runN / 64 + 1, 1, 1,
              { {3, s_gpu.srvFeat}, {9, s_gpu.srvRun}, {10, s_gpu.srvRunPrev},
                {11, s_gpu.srvRowOff}, {12, s_gpu.srvEnt} },
              { {0, s_gpu.uMisc}, {2, s_gpu.uCHdr}, {3, s_gpu.uCPt} });
        out.candCount = (int)candN;
    }
    unbindAll(ctx);
    out.msGpu = (float)(platformGetTime() - tGpu0) * 1000.0f;

    // ── 最终回读: misc(pt/hdr) → ent/chdr/cpt ──
    uint32_t misc[16] = {};
    ctx->CopyResource(s_gpu.stMisc, s_gpu.bMisc);
    readStaging(ctx, s_gpu.stMisc, misc, sizeof(misc));
    const uint32_t ptCnt = misc[4] < kMaxCurvePts ? misc[4] : kMaxCurvePts;
    printf("[识别#1694] maxEntArea=%u contourReach=%u contourEmit=%u "
           "剔(area=%u 行稀=%u 弥散=%u)\n",
           misc[10], misc[13], misc[14], misc[11], misc[12], misc[15]);
    const uint32_t hdrCnt = misc[5] < kMaxCurves ? misc[5] : kMaxCurves;
    std::vector<uint8_t> entRaw((size_t)1024 * 4 * 16);
    ctx->CopyResource(s_gpu.stEnt, s_gpu.bEnt);
    readStaging(ctx, s_gpu.stEnt, entRaw.data(), entRaw.size());
    std::vector<uint8_t> hdrRaw((size_t)hdrCnt * 16);
    if (hdrCnt) {
        ctx->CopySubresourceRegion(s_gpu.stCHdr, 0, 0, 0, 0, s_gpu.bCHdr, 0, nullptr);
        readStaging(ctx, s_gpu.stCHdr, hdrRaw.data(), hdrRaw.size());
    }
    std::vector<uint8_t> ptRaw((size_t)ptCnt * 16);
    if (ptCnt) {
        D3D11_BOX box = { 0, 0, 0, ptCnt * 16, 1, 1 };
        ctx->CopySubresourceRegion(s_gpu.stCPt, 0, 0, 0, 0, s_gpu.bCPt, 0, &box);
        readStaging(ctx, s_gpu.stCPt, ptRaw.data(), ptRaw.size());
    }

    // ── 实体解析 ──
    struct EG { float v[16]; };
    const EG* ents = (const EG*)entRaw.data();
    for (int slot = 0; slot < 2; slot++) {
        for (int i = 0; i < kMaxEntitiesSlot; i++) {
            const EG& e = ents[slot * kMaxEntitiesSlot + i];
            float keep = e.v[4 * 2 + 3];
            if (keep < 0.5f) continue;
            Entity E;
            E.cx = e.v[0]; E.cy = e.v[1]; E.rootX = e.v[2]; E.rootY = e.v[3];
            E.vTop = e.v[4]; E.crownV = e.v[5]; E.radius = e.v[6];
            E.areaF = e.v[7];
            E.trunkX = e.v[8]; E.trunkTop = e.v[9];
            E.type = (int)e.v[10];
            E.isForest = slot == 0;
            E.coneT = e.v[12]; E.fill = e.v[13];
            E.meanL = e.v[14]; E.meanYell = e.v[15];
            out.entities.push_back(E);
        }
    }
    // ── 曲线解析 ──
    struct HG { int32_t v[4]; };
    const HG* hdrs = (const HG*)hdrRaw.data();
    const float* pts = (const float*)ptRaw.data();
    out.curves.reserve(hdrCnt);
    int skipStart = 0, skipN = 0, skipRange = 0;
    for (uint32_t h = 0; h < hdrCnt; h++) {
        const HG& H = hdrs[h];
        int start = H.v[0], n = H.v[1];
        int ks = H.v[2], slot = H.v[3];
        if (start < 0) { skipStart++; continue; }
        if (n < 2) { skipN++; continue; }
        if (start + n > (int)ptCnt) { skipRange++; continue; }
        Curve C;
        C.kind = ks / 16;
        C.species = ks % 16;
        C.isForest = slot == 0;
        C.closed = C.kind == CK_Crown;
        C.u.resize(n); C.v.resize(n); C.halfW.resize(n);
        for (int k = 0; k < n; k++) {
            C.u[k] = pts[(start + k) * 4 + 0];
            C.v[k] = pts[(start + k) * 4 + 1];
            C.halfW[k] = pts[(start + k) * 4 + 2];
        }
        out.curves.push_back(std::move(C));
    }
    if (skipStart | skipN | skipRange)
        printf("[识别#1694] 曲线头: hdr=%u ptCnt=%u 解析=%d skip(start<0)=%d "
               "skip(n<2)=%d skip(越界)=%d\n",
               hdrCnt, ptCnt, (int)out.curves.size(), skipStart, skipN,
               skipRange);

    // ── 数值一致性校验 (vision 替代) + 线条表构建 ──
    validateAndBuildLines(out, maskF, maskG, kMres);
    const double t1 = platformGetTime();
    out.msTotal = (float)(t1 - t0) * 1000.0f;
    buildStatsLine(out);
    dbgPrint("[识别#1694] GPU识别: cand=%d 种子F/G=%d/%d 链F/G=%d/%d "
             "实体=%d 曲线=%d gpu=%.1fms 总=%.1fms | %s\n",
             out.candCount, out.seedF, out.seedG, out.chainF, out.chainG,
             (int)out.entities.size(), (int)out.curves.size(),
             out.msGpu, out.msTotal, out.statsLine.c_str());
    if (out.validationFails)
        dbgPrint("[识别#1694] ⚠ 校验失败%d条:\n%s", out.validationFails,
                 out.failSummary.c_str());
    return true;
}

// ============================================================================
// 数值一致性校验 (vision 禁用环境下的可审计证据) + ps_sway 线条表构建
//   硬校验: 中心线点∈mask / 树冠封闭+内部覆盖率+面积匹配 / 树干根锚吸附
// ============================================================================
static bool maskAt(const uint8_t* m, int mres, float u, float v) {
    if (u < 0.0f || v < 0.0f || u >= 1.0f || v >= 1.0f) return false;
    int x = (int)(u * mres), y = (int)(v * mres);
    x = (std::max)(0, (std::min)(mres - 1, x));
    y = (std::max)(0, (std::min)(mres - 1, y));
    return m[(size_t)y * mres + x] >= 128;
}
// featTex slot-bit 图 (TEMP对账回查; kWorkRes²) — 诊断 off 点的 GPU 端真值
static float polyArea(const Curve& C) {
    float a = 0;
    int n = (int)C.u.size();
    for (int i = 0; i < n; i++) {
        int j = (i + 1) % n;
        a += C.u[i] * C.v[j] - C.u[j] * C.v[i];
    }
    return fabsf(a) * 0.5f;
}
static bool pointInPoly(const Curve& C, float x, float y) {
    bool in = false;
    int n = (int)C.u.size();
    for (int i = 0, j = n - 1; i < n; j = i++) {
        if (((C.v[i] > y) != (C.v[j] > y)) &&
            (x < (C.u[j] - C.u[i]) * (y - C.v[i]) / (C.v[j] - C.v[i] + 1e-12f) +
                     C.u[i]))
            in = !in;
    }
    return in;
}

// Chaikin 切角平滑 (树冠阶梯多边形→圆润轮廓; 闭曲线; 半宽同步插值)
static void chaikinSmooth(Curve& C, int iter) {
    for (int it = 0; it < iter; it++) {
        size_t n = C.u.size();
        if (n < 3 || C.u.size() > 600) break;   // break→仍走末尾重闭合
        std::vector<float> ou, ov, oh;
        ou.swap(C.u);
        ov.swap(C.v);
        oh.swap(C.halfW);
        size_t m = C.closed ? n : n - 1;
        C.u.reserve(n * 2);
        C.v.reserve(n * 2);
        C.halfW.reserve(n * 2);
        for (size_t i = 0; i < m; i++) {
            size_t j = (i + 1) % n;
            float ax = ou[i], ay = ov[i], aw = oh[i];
            float bx = ou[j], by = ov[j], bw = oh[j];
            C.u.push_back(ax * 0.75f + bx * 0.25f);
            C.v.push_back(ay * 0.75f + by * 0.25f);
            C.halfW.push_back(aw * 0.75f + bw * 0.25f);
            C.u.push_back(ax * 0.25f + bx * 0.75f);
            C.v.push_back(ay * 0.25f + by * 0.75f);
            C.halfW.push_back(aw * 0.25f + bw * 0.75f);
        }
        if (!C.closed && n >= 2) {   // 开曲线保留末端点
            C.u.push_back(ou.back());
            C.v.push_back(ov.back());
            C.halfW.push_back(oh.back());
        }
    }
    // 闭曲线: Chaikin 把 GPU 闭合副本点变为过渡点 (末点≠首点) → 显式重闭合
    //   (#1694: 27条"未闭合"校验失败的根因)
    if (C.closed && !C.u.empty()) {
        C.u.push_back(C.u[0]);
        C.v.push_back(C.v[0]);
        C.halfW.push_back(C.halfW[0]);
    }
}

void validateAndBuildLines(Result& out, const uint8_t* maskF,
                           const uint8_t* maskG, int mres) {
    int fail = 0;
    std::string& fs = out.failSummary;
    auto addFail = [&](const Curve& C, const char* why) {
        fail++;
        if (fail <= 20)
            fs += "  [" + std::string(curveKindName(C.kind)) + "/" +
                  plantTypeName(C.species) + (C.isForest ? "/F" : "/G") + "] " +
                  why + "\n";
    };
    for (auto& C : out.curves) {
        // 校验原始阶梯角点 (mask 精确边界), Chaikin 平滑在校验后执行 —
        //   平滑是视觉近似 (±1-2px), 不应参与 mask 硬校验 (#1694)
        const uint8_t* m0 = C.isForest ? maskF : maskG;
        const int rawN = (int)C.u.size();
        int rawOn = 0;
        if (m0 && C.kind == CK_Crown) {
            for (int i = 0; i < rawN; i++) {
                if (maskAt(m0, mres, C.u[i], C.v[i])) { rawOn++; continue; }
                float uIn = C.u[i] - 1.0f / kWorkRes;
                float vIn = C.v[i] - 1.0f / kWorkRes;
                float uOut = C.u[i] + 1.0f / kWorkRes;
                float vOut = C.v[i] + 1.0f / kWorkRes;
                if (maskAt(m0, mres, uIn, C.v[i]) ||
                    maskAt(m0, mres, C.u[i], vIn) ||
                    maskAt(m0, mres, uIn, vIn) ||
                    maskAt(m0, mres, uOut, C.v[i]) ||
                    maskAt(m0, mres, C.u[i], vOut) ||
                    maskAt(m0, mres, uOut, vOut)) rawOn++;
            }
        }
        // 树冠阶梯多边形 → Chaikin 平滑 x2 (视觉圆润贴合树冠形态)
        if (C.kind == CK_Crown) {
            chaikinSmooth(C, 2);
            if (rawN)
                C.onMaskRatio = (float)rawOn / rawN;   // 原始角点 onMask
        }
        const uint8_t* m = C.isForest ? maskF : maskG;
        if (!m) {
            C.ok = false;
            C.failReason = "槽未启用";
            addFail(C, "槽未启用却有曲线");
            continue;
        }
        const int n = (int)C.u.size();
        int on = 0;
        if (C.kind != CK_Crown || rawN == 0) {   // crown 已按原始角点校验
            for (int i = 0; i < n; i++) {
                if (maskAt(m, mres, C.u[i], C.v[i])) { on++; continue; }
                // 冠阶梯角点在像素边缘: 右缘 x=span 开区间端 / 行带底界 y=r+1,
                // 跨格时取 ±1 工作像素的邻格 (边缘贴附语义 + Chaikin 平滑外扩)
                if (C.kind == CK_Crown) {
                    float uIn = C.u[i] - 1.0f / kWorkRes;
                    float vIn = C.v[i] - 1.0f / kWorkRes;
                    float uOut = C.u[i] + 1.0f / kWorkRes;
                    float vOut = C.v[i] + 1.0f / kWorkRes;
                    if (maskAt(m, mres, uIn, C.v[i]) ||
                        maskAt(m, mres, C.u[i], vIn) ||
                        maskAt(m, mres, uIn, vIn) ||
                        maskAt(m, mres, uOut, C.v[i]) ||
                        maskAt(m, mres, C.u[i], vOut) ||
                        maskAt(m, mres, uOut, vOut)) { on++; continue; }
                }
            }
            C.onMaskRatio = n ? (float)on / n : 0.0f;
        }
        if (C.kind == CK_Crown) {
            // 封闭性: 末点=首点 (GPU 生成时显式闭合)
            if (n < 8) { C.ok = false; addFail(C, "点数<8"); }
            float gap = hypotf(C.u[0] - C.u[n - 1], C.v[0] - C.v[n - 1]);
            if (gap > 0.002f) { C.ok = false; addFail(C, "未闭合"); }
            // 内部覆盖率: bbox 网格 inside∧mask / inside
            float u0 = 1, v0 = 1, u1 = 0, v1 = 0;
            for (int i = 0; i < n; i++) {
                u0 = (std::min)(u0, C.u[i]); v0 = (std::min)(v0, C.v[i]);
                u1 = (std::max)(u1, C.u[i]); v1 = (std::max)(v1, C.v[i]);
            }
            int inside = 0, hit = 0;
            const int N = 24;
            for (int gy = 0; gy < N; gy++)
                for (int gx = 0; gx < N; gx++) {
                    float pu = u0 + (gx + 0.5f) * (u1 - u0) / N;
                    float pv = v0 + (gy + 0.5f) * (v1 - v0) / N;
                    if (!pointInPoly(C, pu, pv)) continue;
                    inside++;
                    if (maskAt(m, mres, pu, pv)) hit++;
                }
            C.coverRatio = inside ? (float)hit / inside : 0.0f;
            // 面积比 / 漏包率: 记录字段 (Voronoi 弥散实体的空行带混入邻实体
            //   像素, 二者不可作硬校验; JSON 供人工审计)
            long long boxCells = 0, maskCells = 0;
            for (int gy = 0; gy < N; gy++)
                for (int gx = 0; gx < N; gx++) {
                    float pu = u0 + (gx + 0.5f) * (u1 - u0) / N;
                    float pv = v0 + (gy + 0.5f) * (v1 - v0) / N;
                    boxCells++;
                    if (maskAt(m, mres, pu, pv)) maskCells++;
                }
            float boxArea = (u1 - u0) * (v1 - v0);
            float maskArea = boxCells
                                 ? boxArea * (float)maskCells / (float)boxCells
                                 : 0.0f;
            C.areaRatio = maskArea > 1e-9f ? polyArea(C) / maskArea : 0.0f;
            int mOn = 0, missed = 0;
            for (int gy = 0; gy < N; gy++)
                for (int gx = 0; gx < N; gx++) {
                    float pu = u0 + (gx + 0.5f) * (u1 - u0) / N;
                    float pv = v0 + (gy + 0.5f) * (v1 - v0) / N;
                    if (!maskAt(m, mres, pu, pv)) continue;
                    mOn++;
                    if (!pointInPoly(C, pu, pv)) missed++;
                }
            C.leakRatio = mOn ? (float)missed / (float)mOn : 0.0f;
            // 硬校验: 阶梯角点=行 span 端点=像素边缘 → 点级位置可严格验证
            if (C.ok && C.onMaskRatio < 0.90f) {
                C.ok = false;
                std::string smp;
                for (int i = 0; i < n && (int)smp.size() < 160; i++) {
                    if (maskAt(m, mres, C.u[i], C.v[i])) continue;
                    int x = (std::max)(0, (std::min)(mres - 1,
                                       (int)(C.u[i] * mres)));
                    int y = (std::max)(0, (std::min)(mres - 1,
                                       (int)(C.v[i] * mres)));
                    smp += "(" + std::to_string(C.u[i]) + "," +
                           std::to_string(C.v[i]) + ")m" +
                           std::to_string(m[(size_t)y * mres + x]) + " ";
                }
                addFail(C, ("冠轮廓点onMask<0.90 off样本:" + smp).c_str());
            }
        } else {
            // 中心线必须落在 mask 内 (树干/柳枝/草叶)
            if (C.onMaskRatio < 0.85f) {
                C.ok = false;
                // 前3个 off 点样本 (定位 GPU rowOn-on 与 CPU mask-off 的差异)
                std::string smp;
                for (int i = 0; i < n && (int)smp.size() < 120; i++) {
                    if (maskAt(m, mres, C.u[i], C.v[i])) continue;
                    int x = (int)(C.u[i] * mres);
                    int y = (int)(C.v[i] * mres);
                    x = (std::max)(0, (std::min)(mres - 1, x));
                    y = (std::max)(0, (std::min)(mres - 1, y));
                    uint8_t mv = m[(size_t)y * mres + x];
                    smp += " (" + std::to_string(C.u[i]) + "," +
                           std::to_string(C.v[i]) + ")m" + std::to_string(mv) +
                           ((C.u[i] < 0 || C.u[i] >= 1 || C.v[i] < 0 ||
                             C.v[i] >= 1) ? "!OOR" : "");
                }
                addFail(C, ("中心线onMask<0.85 off样本:" + smp).c_str());
            } else if (C.kind == CK_Trunk && C.isForest) {
                // 根端必须吸附到某实体根锚 (≤0.02UV)
                float best = 1e9f;
                for (const auto& E : out.entities) {
                    if (!E.isForest) continue;
                    float d = hypotf(C.u[0] - E.rootX, C.v[0] - E.rootY);
                    best = (std::min)(best, d);
                }
                C.rootSnap = best;
                if (best > 0.02f) addFail(C, "树干根端未吸附实体根锚");
            }
            for (int i = 0; i < n && C.ok; i++)
                if (!(C.halfW[i] >= 0.0f)) { C.ok = false; addFail(C, "负宽度"); }
        }
    }
    // ── ps_sway 线条表: 树干曲线 → SwayLine (茎微弯支点) ──
    out.lines.clear();
    for (const auto& C : out.curves) {
        if (C.kind != CK_Trunk) continue;
        float xSum = 0, hwSum = 0;
        float vMin = 1, vMax = 0;
        for (int i = 0; i < (int)C.u.size(); i++) {
            xSum += C.u[i];
            hwSum += C.halfW[i];
            vMin = (std::min)(vMin, C.v[i]);
            vMax = (std::max)(vMax, C.v[i]);
        }
        int n = (int)C.u.size();
        SwayLine L;
        L.x = xSum / n;
        L.yRoot = vMax;
        L.yTop = vMin;
        L.halfW = (std::max)(hwSum / n * 1.2f, 0.002f);
        L.isForest = C.isForest;
        out.lines.push_back(L);
    }
    // 超容量按长度截断 (dx11_sway 上传 kMaxLines=512)
    if (out.lines.size() > 512) {
        std::sort(out.lines.begin(), out.lines.end(),
                  [](const SwayLine& a, const SwayLine& b) {
                      return (a.yRoot - a.yTop) > (b.yRoot - b.yTop);
                  });
        out.lines.resize(512);
    }
    out.validationFails = fail;
}

void buildStatsLine(Result& out) {
    int cntF[8] = {}, cntG[8] = {};
    for (const auto& E : out.entities)
        (E.isForest ? cntF : cntG)[E.type & 7]++;
    int curv[4] = {};
    float onSum = 0;
    for (const auto& C : out.curves) { curv[C.kind & 3]++; onSum += C.onMaskRatio; }
    char buf[256];
    snprintf(buf, sizeof(buf),
             "树:松%d柳%d阔%d灌%d 草:长%d短%d芦%d苜%d | 曲线:干%d冠%d柳枝%d草叶%d "
             "onMask均值%.3f 校验fail=%d",
             cntF[0], cntF[1], cntF[2], cntF[3],
             cntG[4], cntG[5], cntG[6], cntG[7],
             curv[0], curv[1], curv[2], curv[3],
             out.curves.empty() ? 1.0f : onSum / out.curves.size(),
             out.validationFails);
    out.statsLine = buf;
}

// JSON 字符串转义: 反斜杠/引号 + 非 ASCII → \uXXXX (UTF-8 解码)
static std::string jsonUtf(const std::string& s) {
    std::string o;
    o.reserve(s.size() + 16);
    for (size_t i = 0; i < s.size(); ) {
        uint8_t b = (uint8_t)s[i];
        if (b < 0x80) {
            if (b == '"' || b == '\\') o += '\\';
            o += (char)b;
            i++;
            continue;
        }
        uint32_t cp = 0;
        int n = 0;
        if ((b & 0xE0) == 0xC0) { cp = b & 0x1Fu; n = 2; }
        else if ((b & 0xF0) == 0xE0) { cp = b & 0x0Fu; n = 3; }
        else if ((b & 0xF8) == 0xF0) { cp = b & 0x07u; n = 4; }
        else break;
        if (i + n > s.size()) break;
        bool ok = true;
        for (int k = 1; k < n; k++) {
            uint8_t cb = (uint8_t)s[i + k];
            if ((cb & 0xC0) != 0x80) { ok = false; break; }
            cp = (cp << 6) | (cb & 0x3Fu);
        }
        if (!ok) break;
        char buf[16];
        if (cp < 0x10000) {
            snprintf(buf, sizeof(buf), "\\u%04X", cp);
        } else {
            uint32_t v = cp - 0x10000;
            snprintf(buf, sizeof(buf), "\\u%04X\\u%04X",
                     0xD800u + (v >> 10), 0xDC00u + (v & 0x3FFu));
        }
        o += buf;
        i += (size_t)n;
    }
    return o;
}

// ============================================================================
// JSON 导出 (实体+曲线+校验指标 — 人工检查物理数据合理性)
// ============================================================================
bool exportJson(const Result& r, const char* imagePath, const char* outPath) {
    FILE* fp = fopen(outPath, "wb");
    if (!fp) return false;
    // 路径反斜杠转义 (JSON 合法性)
    std::string img;
    if (imagePath)
        for (const char* p = imagePath; *p; p++) {
            if (*p == '\\' || *p == '"') img += '\\';
            img += *p;
        }
    fprintf(fp, "{\n  \"image\": \"%s\",\n  \"stats\": \"%s\",\n"
                "  \"candCount\": %d, \"seedF\": %d, \"seedG\": %d,\n"
                "  \"chainF\": %d, \"chainG\": %d,\n"
                "  \"validationFails\": %d,\n"
                "  \"msGpu\": %.1f, \"msTotal\": %.1f,\n"
                "  \"entities\": [\n",
            imagePath ? img.c_str() : "", jsonUtf(r.statsLine).c_str(),
            r.candCount, r.seedF, r.seedG, r.chainF, r.chainG,
            r.validationFails, r.msGpu, r.msTotal);
    for (size_t i = 0; i < r.entities.size(); i++) {
        const Entity& E = r.entities[i];
        fprintf(fp, "    {\"i\":%zu,\"type\":\"%s\",\"slot\":\"%s\","
                    "\"cx\":%.4f,\"cy\":%.4f,\"rootX\":%.4f,\"rootY\":%.4f,"
                    "\"vTop\":%.4f,\"crownV\":%.4f,\"trunkX\":%.4f,"
                    "\"radius\":%.4f,\"area\":%.0f,\"coneT\":%.2f,"
                    "\"fill\":%.2f,\"meanL\":%.0f,\"yell\":%.0f}%s\n",
                i, plantTypeName(E.type), E.isForest ? "forest" : "grass",
                E.cx, E.cy, E.rootX, E.rootY, E.vTop, E.crownV, E.trunkX,
                E.radius, E.areaF, E.coneT, E.fill, E.meanL, E.meanYell,
                (i + 1 < r.entities.size()) ? "," : "");
    }
    fprintf(fp, "  ],\n  \"curves\": [\n");
    for (size_t i = 0; i < r.curves.size(); i++) {
        const Curve& C = r.curves[i];
        int n = (int)C.u.size();
        int mid = n / 2;
        fprintf(fp, "    {\"i\":%zu,\"kind\":\"%s\",\"species\":\"%s\","
                    "\"slot\":\"%s\",\"closed\":%s,\"n\":%d,"
                    "\"root\":[%.4f,%.4f,%.4f],\"mid\":[%.4f,%.4f,%.4f],"
                    "\"tip\":[%.4f,%.4f,%.4f],"
                    "\"onMask\":%.3f,\"cover\":%.3f,\"areaR\":%.3f,"
                    "\"leak\":%.3f,\"rootSnap\":%.4f,\"ok\":%s}%s\n",
                i, curveKindName(C.kind), plantTypeName(C.species),
                C.isForest ? "forest" : "grass", C.closed ? "true" : "false",
                n, C.u[0], C.v[0], C.halfW[0],
                C.u[mid], C.v[mid], C.halfW[mid],
                C.u[n - 1], C.v[n - 1], C.halfW[n - 1],
                C.onMaskRatio, C.coverRatio, C.areaRatio, C.leakRatio,
                C.rootSnap, C.ok ? "true" : "false",
                (i + 1 < r.curves.size()) ? "," : "");
    }
    fprintf(fp, "  ]%s", r.failSummary.empty() ? "\n}\n" : ",\n  \"fails\": [\n");
    if (!r.failSummary.empty()) {
        // 逐行输出 fail 原因
        size_t pos = 0;
        while (pos < r.failSummary.size()) {
            size_t e = r.failSummary.find('\n', pos);
            if (e == std::string::npos) e = r.failSummary.size();
            std::string line = r.failSummary.substr(pos, e - pos);
            fprintf(fp, "    \"%s\"%s\n", jsonUtf(line).c_str(),
                    (e + 1 < r.failSummary.size()) ? "," : "");
            pos = e + 1;
        }
        fprintf(fp, "  ]\n}\n");
    }
    fclose(fp);
    return true;
}

// ============================================================================
// 叠加图导出: 物理数据曲线画在原图上 (风主 #8086: 树和草的物理数据线框
//   和图片叠加导出) — 树冠=深绿封闭线, 树干=橙色, 柳枝=亮黄绿, 草叶=浅绿
// ============================================================================
bool exportOverlay(const Result& r, const uint8_t* px, int pw, int ph,
                   const char* outPath, bool grid) {
    if (!px || pw < 8 || ph < 8) return false;
    std::vector<uint8_t> img(px, px + (size_t)pw * ph * 4);
    // 10% 淡网格先画 (曲线覆盖其上, 审计坐标参考不干扰数据)
    if (grid) {
        for (int g = 1; g < 10; g++) {
            int gx = pw * g / 10, gy = ph * g / 10;
            for (int y = 0; y < ph; y++)
                for (int o = 0; o < 2; o++) {
                    uint8_t* p = &img[((size_t)y * pw + gx + o) * 4];
                    p[0] = p[0] / 2 + 40; p[1] = p[1] / 2 + 40;
                    p[2] = p[2] / 2 + 50;
                }
            for (int x = 0; x < pw; x++)
                for (int o = 0; o < 2; o++) {
                    uint8_t* p = &img[((size_t)(gy + o) * pw + x) * 4];
                    p[0] = p[0] / 2 + 40; p[1] = p[1] / 2 + 40;
                    p[2] = p[2] / 2 + 50;
                }
        }
    }
    auto putPx = [&](int x, int y, int cr, int cg, int cb2) {
        if (x < 0 || y < 0 || x >= pw || y >= ph) return;
        uint8_t* p = &img[((size_t)y * pw + x) * 4];
        p[0] = (uint8_t)cr; p[1] = (uint8_t)cg; p[2] = (uint8_t)cb2;
    };
    float thick = (std::max)(2.0f, pw / 1024.0f);
    auto line = [&](float u0, float v0, float u1, float v1,
                    int cr, int cg, int cb2) {
        float x0 = u0 * pw, y0 = v0 * ph, x1 = u1 * pw, y1 = v1 * ph;
        float dx = x1 - x0, dy = y1 - y0;
        float len = sqrtf(dx * dx + dy * dy);
        int steps = (std::max)(1, (int)(len / (thick * 0.5f)));
        for (int i = 0; i <= steps; i++) {
            float t = (float)i / steps;
            float cx = x0 + dx * t, cy = y0 + dy * t;
            int r0 = (int)thick / 2;
            for (int oy = -r0; oy <= r0; oy++)
                for (int ox = -r0; ox <= r0; ox++)
                    putPx((int)cx + ox, (int)cy + oy, cr, cg, cb2);
        }
    };
    for (const auto& C : r.curves) {
        int cr, cg, cb2;
        switch (C.kind) {
        case CK_Trunk:  cr = 255; cg = 140; cb2 = 0; break;    // 橙 树干
        case CK_Crown:  cr = 0;   cg = 170; cb2 = 70; break;   // 深绿 树冠
        case CK_WillowBranch: cr = 190; cg = 255; cb2 = 90; break; // 亮黄绿
        default:
            if (C.species == PT_Reed) { cr = 240; cg = 220; cb2 = 90; }
            else if (C.species == PT_Clover) { cr = 110; cg = 255; cb2 = 200; }
            else if (C.species == PT_GrassShort) { cr = 190; cg = 255; cb2 = 150; }
            else { cr = 120; cg = 255; cb2 = 120; }            // 浅绿 草叶
            break;
        }
        int n = (int)C.u.size();
        for (int i = 0; i + 1 < n; i++)
            line(C.u[i], C.v[i], C.u[i + 1], C.v[i + 1], cr, cg, cb2);
        if (C.closed && n > 2)
            line(C.u[n - 1], C.v[n - 1], C.u[0], C.v[0], cr, cg, cb2);
    }
    // 根锚十字 (红)
    for (const auto& E : r.entities) {
        float x = E.rootX * pw, y = E.rootY * ph;
        int s = (std::max)(4, (int)(pw / 400));
        for (int o = -s; o <= s; o++) {
            putPx((int)x + o, (int)y, 255, 60, 60);
            putPx((int)x, (int)y + o, 255, 60, 60);
        }
    }
    return stbi_write_png(outPath, pw, ph, 4, img.data(), pw * 4) != 0;
}

// ============================================================================
// 预编译 (无设备, 磁盘 cache 预热) / 释放
// ============================================================================
int precompileShaders() {
    const char* srcA = shaderMgr::getSource("sway/cs_recog_a.hlsl", "sway");
    const char* srcB = shaderMgr::getSource("sway/cs_recog_b.hlsl", "sway");
    if (!srcA || !srcB) return 0;
    int ok = 0;
    for (const auto& e : kEntriesA) {
        ID3DBlob* blob = nullptr;
        if (dx11CompileShader(srcA, e.name, "cs_5_0", &blob) && blob) {
            ++ok;
            blob->Release();
        }
    }
    for (const auto& e : kEntriesB) {
        ID3DBlob* blob = nullptr;
        if (dx11CompileShader(srcB, e.name, "cs_5_0", &blob) && blob) {
            ++ok;
            blob->Release();
        }
    }
    return ok;
}

void shutdown() {
    std::lock_guard<std::mutex> lk(s_gpuMutex);
    s_gpu.release();
}

} // namespace swayrecog
#endif // FCC_USE_DX11
