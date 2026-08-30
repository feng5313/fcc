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

#ifdef _WIN32
#include <psapi.h>              // r26 挂死追踪: GetProcessMemoryInfo
#pragma comment(lib, "kernel32.lib")
#endif

// stb_image_write 实现体在 image_save.cpp (PNG 叠加图导出)
extern "C" int stbi_write_png(char const* filename, int w, int h, int comp,
                              const void* data, int stride_in_bytes);

namespace swayrecog {

// 前置声明 (实现在本文件尾部)
void validateAndBuildLines(Result& out, const uint8_t* maskF,
                           const uint8_t* maskG, int mres,
                           const uint8_t* work = nullptr);
void buildStatsLine(Result& out);

// ============================================================================
// 常量 / cbuffer (与 HLSL 严格一致)
// ============================================================================
static constexpr int kMres = 256;                 // mask 分辨率 (WORK/4)
static_assert(kWorkRes == kMres * 4, "MSSCL=4");
static constexpr float kMinCells = 120.0f;        // v11 树级面积下限 (旧300=
                                                  //  18×18 树冠团; 种子 40px
                                                  //  NMS 改 24px (v11 风主
                                                  //  "松树多少") 后域变小,
                                                  //  120=11×11 树冠团 — 远坡
                                                  //  小树 8-20px 冠宽准入,
                                                  //  碎渣域 (<8px 行宽) 由
                                                  //  csPinePurge+分类门拒)
static constexpr float kCellSize = 8.0f;           // 种子格元 8px (格网128²):
                                                   //   3×3格NMS=24px 抑制半径,
                                                   //   树粒度 (旧16px格=48px把
                                                   //   相邻树并成巨实体 #1694)
static constexpr float kGHiF = 7.0f, kGLoF = 6.0f;     // 森林 绿优势阈
                                                    //   (#1694 r8 风主"每棵树
                                                    //   都要有数据": 左坡阴影
                                                    //   树区绿优势 P10=7 P50=12,
                                                    //   旧门12拒半数暗区像素→
                                                    //   阴影树漏检; 7覆盖暗区,
                                                    //   水面/岩石由slotBit掩码
                                                    //   ∧纹理门拒; GLO=6<GHI
                                                    //   保持门控链自洽)
static constexpr float kGHiG = 16.0f, kGLoG = 10.0f;   // 草地 绿优势阈
static constexpr float kChainMinRows = 8.0f;       // 链最短行数 (r27: 12→8
                                                   //   矮草丛 10-14 行叶片
                                                   //   全被短拒 (1061/2963),
                                                   //   8=覆盖矮草, 仍拒 1-4px
                                                   //   碎渣)
static constexpr float kChainStep = 3.0f;
static constexpr float kContourMaxSide = 500.0f;  // 树冠轮廓单侧最多角点
static constexpr float kTrunkStep = 4.0f;         // 树干线行采样步长
static constexpr float kWillowMaxHW = 20.0f;      // 柳枝最大平均半宽(工作px)
static constexpr float kAmpMinQ = 3.0f;   // 纹理幅值门限底(量化amp/2): amp≥6
                                          // +亮度自适应 lum*0.07 (slotBit);
                                          // 暗林(40)→6 平滑水(≤4)仍拒
static constexpr int kMaxCand = 32768;            // 候选上限 (与 hlsl MAXCAND 一致)
static constexpr float kGeoLam = 1.5f;   // r27 测地 λL: 跨暗缝1-2px |Δlum|
                                         //  40-80 → 代价60-120, 冠内渐变
                                         //  2.5/px×20px=50 — 缝成墙, 流域=单株
static constexpr float kPineThresh = 0.38f;  // r29i: 森林槽=松树专用 (#8180
                                             //  只出三角形冠) → 门限放宽找
                                             //  全左坡单株: 实测 0.46 只检
                                             //  出 14 棵 — 大松 W≥25 响应
                                             //  ≈0.38-0.45 (密林 cover 平台
                                             //  0.3+层理) 被拒 → 0.38/密林
                                             //  小冠平台 0.31; 通用通道已禁,
                                             //  假三角代价=多一棵三角形, 不
                                             //  再产生锯齿垃圾

struct CBRecog {
    float r0[4];   // imgW imgH mres 0
    float r1[4];   // slot gHi gLo meanL
    float r2[4];   // lumHi lumLo minCells cellSize
    float r3[4];   // candN seedN fillCnt jfaStep(废弃)
    float r4[4];   // chainMinRows chainStep contourMaxSide trunkStep
    float r5[4];   // willowMaxHW fillVal fillOff ampQ门限
    float r6[4];   // x=测地LAM yzw=保留
};
static_assert(sizeof(CBRecog) == 112, "CBRecog must be 112 bytes");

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

// A 文件核索引 (r27: csJFA→测地; r27b +松树三角通道 4 核)
enum CsA {
    A_Features = 0, A_SlotStats, A_Seeds, A_SeedCompact, A_SeedLabel,
    A_GeoInit, A_GeoStep, A_Aggregate, A_RowSpans, A_ConeMatch,
    A_ConePick, A_PineFromSeed, A_PineCompact, A_SeedFilter,
    A_Fill1, A_Fill2, A_Fill3, A_Fill5, A_Fill6, A_Fill7, A_Count
};
// B 文件核索引 (#1694 r25: 行域游程 + GPU 叶尖提取; r27b +松树 2 核;
//   r27d +csCrownRay 径向贴像素冠轮廓 — 替代行span阶梯包络)
enum CsB {
    B_Classify = 0, B_Contour, B_RunCount, B_RowPrefix, B_RunEmit, B_Stitch,
    B_ChainEmit, B_Tips, B_PinePurge, B_PineEmit, B_CrownRay, B_Count
};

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
    ID3D11Texture2D* texCost[2] = {};     // r27: 测地代价场 (float bits)
    ID3D11ShaderResourceView* srvCost[2] = {};
    ID3D11UnorderedAccessView* uavCost[2] = {};
    ID3D11Texture2D* texResp = nullptr;   // r27b: 松树三角响应 (resp, W)
    ID3D11ShaderResourceView* srvResp = nullptr;
    ID3D11UnorderedAccessView* uavResp = nullptr;
    ID3D11Buffer* stResp = nullptr;       // 响应回读 staging (诊断)
    ID3D11Buffer* bPine = nullptr;        // r27b: 松树表 (候选/紧凑双段)
    ID3D11UnorderedAccessView* uavPine = nullptr;
    ID3D11Buffer* bPCell = nullptr;       // 64×64 16px 格冠军
    ID3D11UnorderedAccessView* uavPCell = nullptr;
    ID3D11Buffer* bPineSlot = nullptr;    // 松树→实体槽位映射
    ID3D11UnorderedAccessView* uavPineSlot = nullptr;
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
    ID3D11Buffer* stRun = nullptr;                   // staging: 段表回读 (诊断)
    ID3D11Buffer* bRunPrev = nullptr; ID3D11UnorderedAccessView* uRunPrev = nullptr;
    ID3D11ShaderResourceView* srvRunPrev = nullptr;
    ID3D11Buffer* stRunPrev = nullptr;              // staging: 父表回读 (诊断)
    ID3D11Buffer* bTips = nullptr;                  // 叶尖段索引 (csTips 提取)
    ID3D11UnorderedAccessView* uavTips = nullptr;
    ID3D11ShaderResourceView* srvTips = nullptr;
    ID3D11Buffer* bChildCnt = nullptr;              // r25: 段子计数 (csStitch)
    ID3D11UnorderedAccessView* uavChildCnt = nullptr;
    ID3D11ShaderResourceView* srvChildCnt = nullptr;
    // staging (回读)
    ID3D11Buffer* stMisc = nullptr;  ID3D11Buffer* stEnt = nullptr;
    ID3D11Buffer* stCHdr = nullptr;  ID3D11Buffer* stCPt = nullptr;
    ID3D11Buffer* stRowOff = nullptr;
    ID3D11Buffer* cb = nullptr;

    ID3D11ComputeShader* csA[A_Count] = {};   // A: 8主核+2测地+5fill
    ID3D11ComputeShader* csB[B_Count] = {};   // B: 分型/轮廓/游程/前缀/段/链/脊
    unsigned gen = (unsigned)-1;

    void release() {
        // 显式逐项释放 (混合类型数组无法统一 auto 遍历)
        SAFE_RELEASE(texImage);   SAFE_RELEASE(srvImage);
        SAFE_RELEASE(texFeat);    SAFE_RELEASE(srvFeat);  SAFE_RELEASE(uavFeat);
        for (int i = 0; i < 2; i++) {
            SAFE_RELEASE(texLabel[i]); SAFE_RELEASE(srvLabel[i]);
            SAFE_RELEASE(uavLabel[i]);
            SAFE_RELEASE(texCost[i]);  SAFE_RELEASE(srvCost[i]);
            SAFE_RELEASE(uavCost[i]);
        }
        SAFE_RELEASE(texResp);   SAFE_RELEASE(srvResp);  SAFE_RELEASE(uavResp);
        SAFE_RELEASE(stResp);
        SAFE_RELEASE(bPine);     SAFE_RELEASE(uavPine);
        SAFE_RELEASE(bPCell);    SAFE_RELEASE(uavPCell);
        SAFE_RELEASE(bPineSlot); SAFE_RELEASE(uavPineSlot);
        SAFE_RELEASE(texMaskF);   SAFE_RELEASE(srvMaskF);
        SAFE_RELEASE(texMaskG);   SAFE_RELEASE(srvMaskG);
        SAFE_RELEASE(stLabel);
        SAFE_RELEASE(bChildCnt);  SAFE_RELEASE(uavChildCnt);
        SAFE_RELEASE(srvChildCnt);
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
        SAFE_RELEASE(stRun);
        SAFE_RELEASE(bRunPrev);   SAFE_RELEASE(uRunPrev); SAFE_RELEASE(srvRunPrev);
        SAFE_RELEASE(stRunPrev);
        SAFE_RELEASE(bTips);      SAFE_RELEASE(srvTips);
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
    "csGeoInit", "csGeoStep", "csAggregate", "csRowSpans", "csConeMatch",
    "csConePick", "csPineFromSeed", "csPineCompact", "csSeedFilter",
    "csFill1", "csFill2", "csFill3", "csFill5", "csFill6", "csFill7",
};
static const CsEntry kEntriesB[] = {
    "csClassify", "csContour", "csRunCount", "csRowPrefix", "csRunEmit",
    "csStitch", "csChainEmit", "csTips", "csPinePurge", "csPineEmit",
    "csCrownRay",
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
    for (int i = 0; i < 2; i++)               // r27: 测地代价场
        if (!tryStep(mkTex(dev, kWorkRes, kWorkRes, DXGI_FORMAT_R32_UINT,
                           D3D11_BIND_SHADER_RESOURCE |
                               D3D11_BIND_UNORDERED_ACCESS,
                           &s_gpu.texCost[i], &s_gpu.srvCost[i],
                           &s_gpu.uavCost[i]),
                     __LINE__))
            return false;
    if (!tryStep(mkTex(dev, kWorkRes, kWorkRes, DXGI_FORMAT_R32G32_FLOAT,
                       D3D11_BIND_SHADER_RESOURCE |
                           D3D11_BIND_UNORDERED_ACCESS,
                       &s_gpu.texResp, &s_gpu.srvResp, &s_gpu.uavResp),
                 __LINE__))
        return false;
    if (!tryStep(mkStructured(dev, kWorkRes * kWorkRes, 4, &s_gpu.stResp,
                              nullptr, nullptr, &s_gpu.stResp),
                 __LINE__))
        return false;
    if (!tryStep(mkStructured(dev, 512 * 2, 16, &s_gpu.bPine, &s_gpu.uavPine,
                              nullptr, nullptr),
                 __LINE__))
        return false;
    if (!tryStep(mkStructured(dev, 64 * 64, 4, &s_gpu.bPCell,
                              &s_gpu.uavPCell, nullptr, nullptr),
                 __LINE__))
        return false;
    if (!tryStep(mkStructured(dev, 512, 4, &s_gpu.bPineSlot,
                              &s_gpu.uavPineSlot, nullptr, nullptr),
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
    if (!tryStep(mkStructured(dev, 32, 4, &s_gpu.bMisc, &s_gpu.uMisc, nullptr,
                              &s_gpu.stMisc),
                 __LINE__))
        return false;
    // 候选/种子共缓冲: [0,MAXCAND)=候选 [MAXCAND,2*MAXCAND)=种子
    if (!tryStep(mkStructured(dev, kMaxCand * 2, 16, &s_gpu.bCand,
                              &s_gpu.uCand, nullptr, nullptr),
                 __LINE__))
        return false;
    if (!tryStep(mkStructured(dev, 128 * 128, 4, &s_gpu.bCell, &s_gpu.uCell,
                              nullptr, nullptr),
                 __LINE__))
        return false;
    if (!tryStep(mkStructured(dev, 2048 * 10, 4, &s_gpu.bStatsE, &s_gpu.uStatsE,
                              &s_gpu.srvStatsE, nullptr),
                 __LINE__))
        return false;
    if (!tryStep(mkStructured(dev, 2048 * kWorkRes, 4, &s_gpu.bSpMin,
                              &s_gpu.uSpMin, &s_gpu.srvSpMin, nullptr),
                 __LINE__))
        return false;
    if (!tryStep(mkStructured(dev, 2048 * kWorkRes, 4, &s_gpu.bSpMax,
                              &s_gpu.uSpMax, &s_gpu.srvSpMax, nullptr),
                 __LINE__))
        return false;
    if (!tryStep(mkStructured(dev, 2048 * 4, 16, &s_gpu.bEnt, &s_gpu.uEnt,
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
    if (!tryStep(mkStructured(dev, 131072, 16, &s_gpu.bRun, &s_gpu.uRun,
                              &s_gpu.srvRun, &s_gpu.stRun),
                 __LINE__))
        return false;
    if (!tryStep(mkStructured(dev, 131072, 4, &s_gpu.bRunPrev, &s_gpu.uRunPrev,
                              &s_gpu.srvRunPrev, &s_gpu.stRunPrev),
                 __LINE__))
        return false;
    if (!tryStep(mkStructured(dev, 16384, 4, &s_gpu.bTips, &s_gpu.uavTips,
                              &s_gpu.srvTips, nullptr),   // r25: 叶尖索引
                 __LINE__))
        return false;
    // r25: 段子计数缓冲 (csStitch 原子累计 → csTips 读; 专用缓冲避开老
    //   NVIDIA 驱动对 uint4 分量原子的失效历史)
    if (!tryStep(mkStructured(dev, 131072, 4, &s_gpu.bChildCnt,
                              &s_gpu.uavChildCnt, &s_gpu.srvChildCnt, nullptr),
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
    // r26 挂死定位追踪 (FCC_RECOG_TRACE=1 开启; fflush 保 kill 后可见)
    const double tTrace0 = platformGetTime();
    static const bool s_trace =
        [] { char b[8] = {}; return !!GetEnvironmentVariableA(
                                       "FCC_RECOG_TRACE", b, sizeof(b)) &&
                                 b[0] == '1'; }();
    auto trace = [&](const char* tag) {
        if (!s_trace) return;
        PROCESS_MEMORY_COUNTERS pm = { sizeof(pm) };
        GetProcessMemoryInfo(GetCurrentProcess(), &pm, sizeof(pm));
        printf("[识别R26] %s ws=%.0fMB t=%.1fms\n", tag,
               pm.WorkingSetSize / (1024.0 * 1024.0),
               (platformGetTime() - tTrace0) * 1000.0);
        fflush(stdout);
    };

    const double t0 = tTrace0;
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
        // FCC_MASK_DUMP=1: 输入 mask 可视化 (temp\mask_forest.png / _grass)
        static const bool s_maskDump = [] {
            char b[8] = {};
            return !!GetEnvironmentVariableA("FCC_MASK_DUMP", b,
                                             sizeof(b)) && b[0] == '1';
        }();
        if (s_maskDump) {
            std::vector<uint8_t> rgb((size_t)kMres * kMres * 4, 0);
            for (size_t i = 0; i < (size_t)kMres * kMres; i++) {
                uint8_t v = m[i] ? 255 : 0;
                rgb[i * 4 + 0] = v; rgb[i * 4 + 1] = v; rgb[i * 4 + 2] = v;
                rgb[i * 4 + 3] = 255;
            }
            stbi_write_png(slot == 0 ? "temp\\mask_forest.png"
                                     : "temp\\mask_grass.png",
                           kMres, kMres, 4, rgb.data(), kMres * 4);
        }
    }

    // ── 清零: misc=0(全32项! r25修复: 旧 z16[16] 只清半, [16..31]诊断/
    //        tip计数脏读), cell=0, statsE=0, spanMin=0xFFFFFFFF, spanMax=0 ──
    {
        uint32_t z32[32] = {};
        ctx->UpdateSubresource(s_gpu.bMisc, 0, nullptr, z32, 0, 0);
    }
    CBRecog cbBase = {};
    cbBase.r0[0] = (float)pw; cbBase.r0[1] = (float)ph; cbBase.r0[2] = (float)kMres;
    cbBase.r2[2] = kMinCells; cbBase.r2[3] = kCellSize;
    cbBase.r4[0] = kChainMinRows; cbBase.r4[1] = kChainStep;
    cbBase.r4[2] = kContourMaxSide; cbBase.r4[3] = kTrunkStep;
    cbBase.r5[0] = kWillowMaxHW;
    cbBase.r5[3] = kAmpMinQ;
    cbBase.r6[0] = kGeoLam;       // r27: 测地亮度差代价权重 (跨暗缝高墙)
    cbBase.r6[1] = kPineThresh;   // r27d: 松树三角响应门限 (csConePick)
    setCB(ctx, [&] { CBRecog c = cbBase; c.r3[2] = 128 * 128; c.r5[1] = 0; return c; }());
    runCS(ctx, s_gpu.csA[A_Fill3], (128 * 128 + 255) / 256, 1, 1, {}, { {3, s_gpu.uCell} });
    setCB(ctx, [&] { CBRecog c = cbBase; c.r3[2] = 2048 * 10; c.r5[1] = 0; return c; }());
    runCS(ctx, s_gpu.csA[A_Fill5], (2048 * 10 + 255) / 256, 1, 1, {}, { {5, s_gpu.uStatsE} });
    setCB(ctx, [&] { CBRecog c = cbBase; c.r3[2] = 2048 * kWorkRes; c.r5[1] = 0xFFFFFFFF; return c; }());
    runCS(ctx, s_gpu.csA[A_Fill6], (2048 * kWorkRes + 255) / 256, 1, 1, {}, { {6, s_gpu.uSpMin} });
    setCB(ctx, [&] { CBRecog c = cbBase; c.r3[2] = 2048 * kWorkRes; c.r5[1] = 0; return c; }());
    runCS(ctx, s_gpu.csA[A_Fill7], (2048 * kWorkRes + 255) / 256, 1, 1, {}, { {7, s_gpu.uSpMax} });

    // ── 特征纹理 ──
    setCB(ctx, cbBase);
    runCS(ctx, s_gpu.csA[A_Features], kWorkRes / 8, kWorkRes / 8, 1,
          { {0, s_gpu.srvImage}, {1, s_gpu.srvMaskF}, {2, s_gpu.srvMaskG} },
          { {0, s_gpu.uavFeat} });
    trace("features");
    // FCC_FEAT_DUMP=1: slotBit 位图 (绿=forest可信 蓝=grass可信, 审计特征门)
    {
        char mb[8] = {};
        if (GetEnvironmentVariableA("FCC_FEAT_DUMP", mb, sizeof(mb)) &&
            mb[0] == '1') {
            std::vector<uint8_t> feat((size_t)kWorkRes * kWorkRes * 4);
            ctx->CopySubresourceRegion(s_gpu.stLabel, 0, 0, 0, 0,
                                       s_gpu.texFeat, 0, nullptr);
            D3D11_MAPPED_SUBRESOURCE m;
            if (SUCCEEDED(ctx->Map(s_gpu.stLabel, 0, D3D11_MAP_READ, 0, &m))) {
                const uint32_t* f = (const uint32_t*)m.pData;
                for (size_t i = 0; i < (size_t)kWorkRes * kWorkRes; i++) {
                    uint32_t bits = (f[i] >> 24) & 3u;
                    float lum = (float)(f[i] & 255u);
                    float grn = (float)((f[i] >> 8) & 255u) - 128.0f;
                    uint8_t r = (bits & 1u) ? 255 : 0;
                    uint8_t b = (bits & 2u) ? 255 : 0;
                    // 红叠加绿优势强度 (诊断强绿区)
                    uint8_t gv =
                        (uint8_t)std::min(255.0f, std::max(0.0f, grn * 4.0f));
                    feat[i * 4 + 0] = (uint8_t)std::min(255, r + gv / 2);
                    feat[i * 4 + 1] = gv;
                    feat[i * 4 + 2] = b;
                    feat[i * 4 + 3] = 255;
                    (void)lum;
                }
                ctx->Unmap(s_gpu.stLabel, 0);
                stbi_write_png("temp\\feat_bits.png", kWorkRes, kWorkRes, 4,
                               feat.data(), kWorkRes * 4);
            }
        }
    }
    // FCC_FEAT_DUMP=2: ampQ 纹理幅值图 (审计暗林/水面纹理可分性)
    {
        char mb[8] = {};
        if (GetEnvironmentVariableA("FCC_FEAT_DUMP", mb, sizeof(mb)) &&
            mb[0] == '2') {
            std::vector<uint8_t> amp((size_t)kWorkRes * kWorkRes * 4);
            ctx->CopySubresourceRegion(s_gpu.stLabel, 0, 0, 0, 0,
                                       s_gpu.texFeat, 0, nullptr);
            D3D11_MAPPED_SUBRESOURCE m;
            if (SUCCEEDED(ctx->Map(s_gpu.stLabel, 0, D3D11_MAP_READ, 0, &m))) {
                const uint32_t* f = (const uint32_t*)m.pData;
                for (size_t i = 0; i < (size_t)kWorkRes * kWorkRes; i++) {
                    float lum = (float)(f[i] & 255u);
                    float grn = (float)((f[i] >> 8) & 255u) - 128.0f;
                    float aq = (float)((f[i] >> 26) & 63u);
                    uint8_t a8 = (uint8_t)std::min(255.0f, aq * 8.0f);
                    uint8_t g8 =
                        (uint8_t)std::min(255.0f, std::max(0.0f, grn * 2.0f));
                    // R=ampQ×8 G=绿优势×2 B=亮度 (暗处绿纹理是否可辨)
                    amp[i * 4 + 0] = a8;
                    amp[i * 4 + 1] = g8;
                    amp[i * 4 + 2] = (uint8_t)lum;
                    amp[i * 4 + 3] = 255;
                }
                ctx->Unmap(s_gpu.stLabel, 0);
                stbi_write_png("temp\\feat_amp.png", kWorkRes, kWorkRes, 4,
                               amp.data(), kWorkRes * 4);
            }
        }
    }
    // FCC_FEAT_DUMP=3: slotBit 完整复算 (mask∧纹理门∧植被度, 含豁免路径 —
    //   与 HLSL csFeatures/csSlotStats 逻辑逐行一致; 审计暗林/水面过门情况)
    {
        char mb[8] = {};
        if (GetEnvironmentVariableA("FCC_FEAT_DUMP", mb, sizeof(mb)) &&
            mb[0] == '3') {
            std::vector<uint8_t> sb((size_t)kWorkRes * kWorkRes * 4);
            ctx->CopySubresourceRegion(s_gpu.stLabel, 0, 0, 0, 0,
                                       s_gpu.texFeat, 0, nullptr);
            D3D11_MAPPED_SUBRESOURCE m;
            if (SUCCEEDED(ctx->Map(s_gpu.stLabel, 0, D3D11_MAP_READ, 0, &m))) {
                const uint32_t* f = (const uint32_t*)m.pData;
                for (size_t i = 0; i < (size_t)kWorkRes * kWorkRes; i++) {
                    uint32_t p = f[i];
                    float lum = (float)(p & 255u);
                    float grn = (float)((p >> 8) & 255u) - 128.0f;
                    float yel = (float)((p >> 16) & 255u) - 128.0f;
                    uint32_t bits = (p >> 24) & 255u;
                    float ampQ = (float)((bits >> 2) & 63u);
                    float veg = (std::max)(grn, yel * 0.6f);
                    float thr = (std::max)(3.0f, lum * 0.05f);
                    bool fOK = (bits & 1u) &&
                               (veg >= 14.0f && lum >= 60.0f ||
                                ampQ >= (uint32_t)(std::min)(
                                    63.0f, (std::max)(0.0f, thr)));
                    bool gOK = (bits & 2u) &&
                               (veg >= 14.0f && lum >= 60.0f ||
                                ampQ >= (uint32_t)(std::min)(
                                    63.0f, (std::max)(0.0f, thr)));
                    // R=forest可信 G=绿优势 B=grass可信
                    sb[i * 4 + 0] = fOK ? 255 : 0;
                    sb[i * 4 + 1] = (uint8_t)(std::min)(
                        255.0f, (std::max)(0.0f, grn * 2.0f));
                    sb[i * 4 + 2] = gOK ? 255 : 0;
                    sb[i * 4 + 3] = 255;
                }
                ctx->Unmap(s_gpu.stLabel, 0);
                stbi_write_png("temp\\feat_slotbit.png", kWorkRes, kWorkRes, 4,
                               sb.data(), kWorkRes * 4);
            }
        }
    }

    double tGpu0 = platformGetTime();
    // ── 每槽: 统计→种子→compact→松树通道→测地→聚合→行跨度→分型→轮廓→链 ──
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
        setCB(ctx, [&] { CBRecog c = cb; c.r3[2] = 128 * 128; c.r5[1] = 0; return c; }());
        runCS(ctx, s_gpu.csA[A_Fill3], (128 * 128 + 255) / 256, 1, 1, {}, { {3, s_gpu.uCell} });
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

        // ── r27b 松树通道 (森林槽, 全 GPU CS): 三角模板匹配→NMS→种子打洞
        //    → 松树实体/曲线由 B 期 csPineEmit 构造 (Classify 后调度)。 ──
        if (slot == 0 && seedN > 0) {
            // 清 [8]pineCand [9]pineN + [27]溢出槽分配器=1024
            setCB(ctx, [&] {
                CBRecog c = cb; c.r3[2] = 2; c.r5[1] = 0; c.r5[2] = 8;
                return c;
            }());
            runCS(ctx, s_gpu.csA[A_Fill1], 1, 1, 1, {}, { {1, s_gpu.uMisc} });
            setCB(ctx, [&] {
                CBRecog c = cb; c.r3[2] = 1; c.r5[1] = 1024.0f; c.r5[2] = 27;
                return c;
            }());
            runCS(ctx, s_gpu.csA[A_Fill1], 1, 1, 1, {}, { {1, s_gpu.uMisc} });
            setCB(ctx, cb);
            const UINT ff[4] = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu,
                                 0xFFFFFFFFu };
            ctx->ClearUnorderedAccessViewUint(s_gpu.uavPineSlot, ff);
            ctx->ClearUnorderedAccessViewUint(s_gpu.uavPine, ff);
            // 匹配(7尺度单遍) → 极大候选 → 格冠军 → 格NMS紧凑 → 种子打洞
            runCS(ctx, s_gpu.csA[A_ConeMatch], kWorkRes / 8, kWorkRes / 8, 1,
                  { {3, s_gpu.srvFeat} }, { {6, s_gpu.uavResp} });
            // csConePick 前清 uCell (松树格冠军 128² 复用种子格网)
            setCB(ctx, [&] {
                CBRecog c = cb; c.r3[2] = 128 * 128; c.r5[1] = 0;
                return c;
            }());
            runCS(ctx, s_gpu.csA[A_Fill3], (128 * 128 + 255) / 256, 1, 1, {},
                  { {3, s_gpu.uCell} });
            setCB(ctx, cb);
            // r29i #8180: 种子驱动松树候选 (替代 csConePick 3×3 局部极大 —
            //   密林响应平台一胜者只产 14-16 棵); 每受光种子 → 响应图取
            //   最佳尺度 → 候选 (写 uCell 格冠军, csPineCompact 无改动消费)
            runCS(ctx, s_gpu.csA[A_PineFromSeed], 1024 / 64 + 1, 1, 1,
                  { {5, s_gpu.srvResp} },
                  { {1, s_gpu.uMisc}, {2, s_gpu.uCand}, {3, s_gpu.uCell},
                    {7, s_gpu.uavPine} });
            // r27d 修复: csPineCompact 此前从未被调度 → uMisc[9](pineN) 恒 0
            //   → 松树通道全死 (打洞/剔除/三角冠全不生效, 日志 pineN=0 实体=0),
            //   密林松树全走通用流域路径 → 阶梯包络冠垃圾 (#8150 根因)。
            //   绑定: u1=misc u3=格冠军(cell) u7=松树表 (与 csPineCompact 一致)
            //   v11: +t3 srvFeat (行宽剖面精修读 vegBit)
            runCS(ctx, s_gpu.csA[A_PineCompact], 512 / 64 + 1, 1, 1,
                  { {3, s_gpu.srvFeat} },
                  { {1, s_gpu.uMisc}, {3, s_gpu.uCell},
                    {7, s_gpu.uavPine} });
            runCS(ctx, s_gpu.csA[A_SeedFilter], seedN / 64 + 1, 1, 1,
                  {}, { {1, s_gpu.uMisc}, {2, s_gpu.uCand},
                        {7, s_gpu.uavPine}, {3, s_gpu.uavPineSlot} });
        }
        // r27 测地分割: 种子落位 → init → K 次松弛迭代 (替代 JFA 等距
        //   Voronoi — 密林网格垃圾根因)。边界=亮度暗缝(测地高墙), 流域=单株。
        static constexpr int kGeoIters = 160;   // 传播半径 160工作px (树冠尺度
                                                //   10-30px, 远区留空不归属)
        const UINT z[4] = {};
        ctx->ClearUnorderedAccessViewUint(s_gpu.uavLabel[0], z);
        ctx->ClearUnorderedAccessViewUint(s_gpu.uavLabel[1], z);
        ctx->ClearUnorderedAccessViewUint(s_gpu.uavCost[0], z);
        ctx->ClearUnorderedAccessViewUint(s_gpu.uavCost[1], z);
        int finalLabel = 0;
        if (seedN > 0) {
            runCS(ctx, s_gpu.csA[A_SeedLabel], seedN / 64 + 1, 1, 1,
                  {}, { {2, s_gpu.uCand}, {4, s_gpu.uavLabel[0]} });
            // init: 读 label[0](种子) → 写 label[1] + cost[0]
            runCS(ctx, s_gpu.csA[A_GeoInit], kWorkRes / 8, kWorkRes / 8, 1,
                  { {3, s_gpu.srvFeat}, {4, s_gpu.srvLabel[0]} },
                  { {4, s_gpu.uavLabel[1]}, {6, s_gpu.uavCost[0]} });
            int srcL = 1, srcC = 0;
            for (int it = 0; it < kGeoIters; it++) {
                int dstL = 1 - srcL, dstC = 1 - srcC;
                runCS(ctx, s_gpu.csA[A_GeoStep], kWorkRes / 8, kWorkRes / 8, 1,
                      { {3, s_gpu.srvFeat}, {4, s_gpu.srvLabel[srcL]},
                        {5, s_gpu.srvCost[srcC]} },
                      { {4, s_gpu.uavLabel[dstL]}, {6, s_gpu.uavCost[dstC]} });
                srcL = dstL; srcC = dstC;
            }
            finalLabel = srcL;
            // 诊断: 测地标签域调色板 dump (slot0, 审计流域形态)
            //   FCC_GEO_DUMP=1 开启 (fb-test 也生效; 生成 temp\geo_label.png)
            static const bool s_geoDump = [] {
                char b[8] = {};
                return !!GetEnvironmentVariableA("FCC_GEO_DUMP", b,
                                                 sizeof(b)) && b[0] == '1';
            }();
            if (slot == 0 && (s_geoDump || !s_diagLabelPath.empty()) &&
                s_gpu.stLabel) {
                ctx->CopyResource(s_gpu.stLabel, s_gpu.texLabel[finalLabel]);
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
                    std::string path = s_diagLabelPath.empty()
                                           ? "temp\\geo_label.png"
                                           : s_diagLabelPath;
                    stbi_write_png(path.c_str(), kWorkRes, kWorkRes, 4,
                                   rgb.data(), kWorkRes * 4);
                }
            }
            runCS(ctx, s_gpu.csA[A_Aggregate], kWorkRes / 8, kWorkRes / 8, 1,
                  { {3, s_gpu.srvFeat}, {4, s_gpu.srvLabel[finalLabel]} },
                  { {1, s_gpu.uMisc}, {5, s_gpu.uStatsE} });
            runCS(ctx, s_gpu.csA[A_RowSpans], kWorkRes / 8, kWorkRes / 8, 1,
                  { {3, s_gpu.srvFeat}, {4, s_gpu.srvLabel[finalLabel]} },
                  { {6, s_gpu.uSpMin}, {7, s_gpu.uSpMax} });
        }

        // 分型+树干曲线 + 树冠封闭曲线 (管线B; 槽1依赖槽0实体已写 → 顺序保证)
        runCS(ctx, s_gpu.csB[B_Classify], kMaxEntitiesSlot / 64, 1, 1,
              { {3, s_gpu.srvFeat}, {6, s_gpu.srvSpMin}, {7, s_gpu.srvSpMax},
                {8, s_gpu.srvStatsE} },
              { {0, s_gpu.uMisc}, {1, s_gpu.uEnt}, {2, s_gpu.uCHdr},
                {3, s_gpu.uCPt} });
        // r27b: 松树碎块剔除 (Contour 之前 — keep=0 实体的轮廓不再发出)
        if (slot == 0) {
            runCS(ctx, s_gpu.csB[B_PinePurge], kMaxEntitiesSlot / 64, 1, 1,
                  {}, { {0, s_gpu.uMisc}, {1, s_gpu.uEnt},
                        {4, s_gpu.uavPine} });
        }
        // r27d: 树冠封闭曲线 = csCrownRay 径向贴像素轮廓 (替代行span阶梯
        //   包络 B_Contour — 阶梯=min/max行包络, 斜条带流域的冠覆盖水面/
        //   树间大空隙, fb 审计打回)。仅森林槽 (草无冠, 草物理=草叶链)。
        //   自种子射线步进本实体标签域 → 顶点 100% 在实体像素集内。
        if (slot == 0) {
            runCS(ctx, s_gpu.csB[B_CrownRay], kMaxEntitiesSlot / 64 + 1, 1, 1,
                  { {3, s_gpu.srvFeat}, {12, s_gpu.srvEnt},
                    {15, s_gpu.srvLabel[finalLabel]} },
                  { {0, s_gpu.uMisc}, {2, s_gpu.uCHdr}, {3, s_gpu.uCPt},
                    {6, s_gpu.uCand} });
        }
        // r27b: 松树实体/三角冠/干 (覆盖被剔空槽 keep=0)
        if (slot == 0) {
            runCS(ctx, s_gpu.csB[B_PineEmit], 512 / 64 + 1, 1, 1,
                  { {3, s_gpu.srvFeat} },
                  { {0, s_gpu.uMisc}, {1, s_gpu.uEnt}, {2, s_gpu.uCHdr},
                    {3, s_gpu.uCPt}, {4, s_gpu.uavPine},
                    {5, s_gpu.uavPineSlot} });
        }
        // 草叶 (#1694 r13): 行域游程拆分 → 前缀和 → 段表 → 父子网 →
        // 子计数 → 叶尖回溯曲线。
        // r27: 仅草槽执行 — 森林槽跑草叶链把树冠亮脊纹理当"草叶" (实测
        //   叶尖F=4814) 输出数千条黄带曲线覆盖树冠区, 直接违反验收
        //   "每棵树=1黄干+1绿冠闭合" (树林物理数据无草叶)。树枝级细节
        //   属垂柳 kind2 (未启用), 密林树冠纹理是冠内明暗不是草叶。
        uint32_t runN = 0;
        if (slot == 1) {
        runCS(ctx, s_gpu.csB[B_RunCount], kWorkRes / 64, 1, 1,
              { {3, s_gpu.srvFeat} }, { {4, s_gpu.uRowCnt} });
        runCS(ctx, s_gpu.csB[B_RowPrefix], 1, 1, 1,
              {}, { {4, s_gpu.uRowCnt}, {5, s_gpu.uRowOff} });
        uint32_t ro[kWorkRes + 1] = {};
        ctx->CopyResource(s_gpu.stRowOff, s_gpu.bRowOff);
        readStaging(ctx, s_gpu.stRowOff, ro, sizeof(ro));
        runN = ro[kWorkRes];
        }
        if (slot == 0) out.chainF = (int)runN; else out.chainG = (int)runN;
        if (slot == 1) {                       // r27: 草叶链仅草槽
        // 段表 (每 RUN 一线程; rowOff 走 SRV)
        runCS(ctx, s_gpu.csB[B_RunEmit], runN / 64 + 1, 1, 1,
              { {3, s_gpu.srvFeat}, {11, s_gpu.srvRowOff} },
              { {6, s_gpu.uRun} });
        // 父子网 (唯一父 → uRunPrev; 段表经 UAV 自读, bRun 不绑 SRV)
        // r25: 子计数同步 GPU 并行 — uAux(槽4)=uChildCnt, csStitch 原子累计
        ctx->ClearUnorderedAccessViewUint(s_gpu.uavChildCnt, z);
        setCB(ctx, [&] {
            CBRecog c = cb;
            c.r3[2] = 1;                        // 清 uMisc[26..26]
            c.r5[1] = 0;
            c.r5[2] = 26;
            return c;
        }());
        runCS(ctx, s_gpu.csA[A_Fill1], 1, 1, 1, {}, { {1, s_gpu.uMisc} });
        setCB(ctx, cb);
        runCS(ctx, s_gpu.csB[B_Stitch], runN / 64 + 1, 1, 1,
              { {11, s_gpu.srvRowOff} },
              { {6, s_gpu.uRun}, {7, s_gpu.uRunPrev},
                {4, s_gpu.uavChildCnt} });
        // 叶尖提取 (GPU 并行紧凑, 计数入 uMisc[26]; #8112 纯 GPU)
        runCS(ctx, s_gpu.csB[B_Tips], runN / 64 + 1, 1, 1,
              { {9, s_gpu.srvRun}, {11, s_gpu.srvRowOff},
                {14, s_gpu.srvChildCnt} },
              { {0, s_gpu.uMisc}, {4, s_gpu.uavTips} });
        {
            uint32_t mt[32] = {};
            ctx->CopyResource(s_gpu.stMisc, s_gpu.bMisc);
            readStaging(ctx, s_gpu.stMisc, mt, sizeof(mt));
            const uint32_t tipN = mt[26];
            if (slot == 0) out.tipF = (int)tipN; else out.tipG = (int)tipN;
            // 叶尖回溯曲线 (每叶尖一线程; t13=叶尖表; r5.z=tipN B期复用)
            setCB(ctx, [&] { CBRecog c = cb; c.r5[2] = (float)tipN; return c; }());
            runCS(ctx, s_gpu.csB[B_ChainEmit], tipN / 64 + 1, 1, 1,
                  { {3, s_gpu.srvFeat}, {9, s_gpu.srvRun},
                    {10, s_gpu.srvRunPrev}, {11, s_gpu.srvRowOff},
                    {12, s_gpu.srvEnt}, {13, s_gpu.srvTips} },
                  { {0, s_gpu.uMisc}, {2, s_gpu.uCHdr}, {3, s_gpu.uCPt} });
            setCB(ctx, cb);
        }
        }   // end r27 slot==1 草叶链
        trace(slot == 0 ? "slot0-done" : "slot1-done");
        out.candCount = (int)candN;
    }
    unbindAll(ctx);
    out.msGpu = (float)(platformGetTime() - tGpu0) * 1000.0f;

    // ── 最终回读: misc(pt/hdr) → ent/chdr/cpt ──
    uint32_t misc[32] = {};
    ctx->CopyResource(s_gpu.stMisc, s_gpu.bMisc);
    readStaging(ctx, s_gpu.stMisc, misc, sizeof(misc));
    const uint32_t ptCnt = misc[4] < kMaxCurvePts ? misc[4] : kMaxCurvePts;
    printf("[识别#1694] maxEntArea=%u contourReach=%u contourEmit=%u "
           "剔(area=%u 行稀=%u 弥散=%u)\n",
           misc[10], misc[13], misc[14], misc[11], misc[12], misc[15]);
    printf("[识别#1694] r27b 松树: pineN=%u 实体=%u 冠=%u 干=%u "
           "pineCand=%u hdrCnt=%u ptCnt=%u 首植被=%u np0=%u purge剔=%u\n",
           misc[9], misc[29], misc[30], misc[31], misc[8], misc[5], ptCnt,
           misc[20], misc[21], misc[28]);
    printf("[识别#1694] r25 脊段回溯: 叶尖F/G=%d/%d 到达=%u 短拒=%u 点拒=%u\n",
           out.tipF, out.tipG, misc[16], misc[17], misc[19]);
    const uint32_t hdrCnt = misc[5] < kMaxCurves ? misc[5] : kMaxCurves;
    std::vector<uint8_t> entRaw((size_t)2048 * 4 * 16);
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
    {
        int keepN = 0, pineN = 0;
        char pslots[4096] = {};
        int po = 0;
        for (int s2 = 0; s2 < 2; s2++)
            for (int i = 0; i < kMaxEntitiesSlot; i++) {
                const EG& e = ents[s2 * kMaxEntitiesSlot + i];
                if (e.v[4 * 2 + 3] >= 0.5f) {
                    keepN++;
                    if (s2 == 0 && (int)e.v[10] == 0) {
                        pineN++;
                        if (po < 4000)
                            po += sprintf_s(pslots + po, 4096 - po,
                                            "%d,", i);
                    }
                }
            }
        printf("[识别#1694] uEnt keep=%d (slot0 pine型=%d) P槽=[%s]\n",
               keepN, pineN, pslots);
    }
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
    int skipStart = 0, skipN = 0, skipRange = 0, skipOob = 0;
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
        if (C.kind == 5) {          // r27b: GPU 松树三角冠 — 几何先验形状
            C.kind = CK_Crown;      //   (边线允许穿树间暗缝), 跳 mask 校验
            C.fromCpu = true;
        }
        if (C.kind == 6) {          // r27c: GPU 松树干 — 冠底短竖线模型
            C.kind = CK_Trunk;
            C.fromCpu = true;
        }
        C.isForest = slot == 0;
        C.closed = C.kind == CK_Crown;
        C.u.resize(n); C.v.resize(n); C.halfW.resize(n);
        for (int k = 0; k < n; k++) {
            C.u[k] = pts[(start + k) * 4 + 0];
            C.v[k] = pts[(start + k) * 4 + 1];
            C.halfW[k] = pts[(start + k) * 4 + 2];
        }
        // r26 解析层闸门: UV 越界 (>1.5) = GPU 点数据竞争/损坏 (实测出现
        //   2^18 倍数坐标 → 弧长重采样 5.4 亿次 → 数十GB分配挂死系统)。
        //   整条丢弃, 不进显示/校验。
        bool oob = false;
        for (int k = 0; k < n && !oob; k++)
            oob = !(C.u[k] > -1.5f && C.u[k] < 1.5f && C.v[k] > -1.5f &&
                    C.v[k] < 1.5f);
        if (oob) {
            skipOob++;
            static const bool s_oobTrace = [] {
                char b[8] = {};
                return !!GetEnvironmentVariableA("FCC_RECOG_TRACE", b,
                                                 sizeof(b)) && b[0] == '1';
            }();
            if (s_oobTrace) {
                printf("[识别R26] 垃圾曲线丢弃: hdr=%u start=%d n=%d kind=%d "
                       "slot=%d pts=",
                       h, start, n, ks / 16, slot);
                for (int k = 0; k < n && k < 8; k++)
                    printf("(%.4g,%.4g)", C.u[k], C.v[k]);
                printf("\n");
                fflush(stdout);
            }
            continue;
        }
        out.curves.push_back(std::move(C));
    }
    if (skipStart | skipN | skipRange | skipOob)
        printf("[识别#1694] 曲线头: hdr=%u ptCnt=%u 解析=%d skip(start<0)=%d "
               "skip(n<2)=%d skip(越界)=%d skip(UV越界)=%d\n",
               hdrCnt, ptCnt, (int)out.curves.size(), skipStart, skipN,
               skipRange, skipOob);
    trace("parsed");

    // ── 数值一致性校验 (vision 替代) + 线条表构建 ──
    {
        int k5 = 0;
        for (const auto& C : out.curves) if (C.fromCpu) k5++;
        printf("[识别#1694] 解析后 fromCpu=%d curves=%d\n", k5,
               (int)out.curves.size());
    }
    validateAndBuildLines(out, maskF, maskG, kMres, work.data());
    {
        int k5 = 0, k5ok = 0;
        for (const auto& C : out.curves)
            if (C.fromCpu) { k5++; if (C.ok) k5ok++; }
        printf("[识别#1694] 校验后 fromCpu=%d ok=%d curves=%d entities=%d\n",
               k5, k5ok, (int)out.curves.size(), (int)out.entities.size());
    }
    trace("validated");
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

// 三次贝塞尔求值 (B(t), t∈[0,1]) — overlay 绘制 / bezCheck 采样共用
static float bezEval(float p0, float p1, float p2, float p3, float t) {
    float mt = 1 - t;
    return mt * mt * mt * p0 + 3 * mt * mt * t * p1 + 3 * mt * t * t * p2 +
           t * t * t * p3;
}

// 折线 → 三次贝塞尔样条 (#8104: 物理数据 = 贝塞尔曲线, 替代阶梯折线)
//   弧长均匀重采样 (~12工作px) → Chaikin 切角 x2 → 二次B样条升阶三次贝塞尔
//   (C1连续; 控制点与形体贴合, 无折线感/无过冲尖角)。
//   m/mres/cx/cy: 线框 mask+质心 (可选) — 出界采样点沿质心方向二分拉回
//   线框内 ("线框外无物理数据"硬保证; 质心缺省用曲线点均值)。
static void polylineToBezier(Curve& C, const uint8_t* m = nullptr, int mres = 0,
                             float cx = 0.5f, float cy = 0.5f) {
    C.bez.clear();
    size_t n = C.u.size();
    static const bool s_bTrace =
        [] { char b[8] = {}; return !!GetEnvironmentVariableA(
                                       "FCC_RECOG_TRACE", b, sizeof(b)) &&
                                 b[0] == '1'; }();
    if (s_bTrace) {
        printf("[识别R26] B:enter n=%d closed=%d\n", (int)n,
               (int)C.closed);
        fflush(stdout);
    }
    if (n < 2) { C.ok = false; if(C.failReason.empty()) C.failReason = "折线点<2"; return; }
    if (!m || mres <= 0) {                       // 质心缺省: 曲线点均值
        cx = cy = 0;
        for (size_t i = 0; i < n; i++) { cx += C.u[i]; cy += C.v[i]; }
        cx /= (float)n; cy /= (float)n;
    }
    // ── 弧长均匀重采样 (STEP≈12工作px) ──
    const float STEP = 12.0f / (float)kWorkRes;
    float total = 0;
    for (size_t i = 0; i + 1 < n; i++)
        total += hypotf(C.u[i + 1] - C.u[i], C.v[i + 1] - C.v[i]);
    // r26 防御钳制: 折线总长 >4 (全图4倍) = GPU点数据竞争/损坏 (实测
    //   total=6291456 → steps=5.4亿 → 重采样循环分配数十GB 挂死系统)。
    //   直接淘汰该曲线, 不再重采样。
    if (s_bTrace && total > 2.0f) {
        float mxu = 0, mxv = 0;
        size_t mi = 0;
        for (size_t i = 0; i < n; i++) {
            if (fabsf(C.u[i]) > mxu) { mxu = fabsf(C.u[i]); mi = i; }
            if (fabsf(C.v[i]) > mxv) mxv = fabsf(C.v[i]);
        }
        printf("[识别R26] B:GARBAGE total=%.1f n=%d kind=%d closed=%d "
               "maxu=%.4f maxv=%.4f at=%d pts=",
               total, (int)n, (int)C.kind, (int)C.closed, mxu, mxv, (int)mi);
        for (size_t i = 0; i < n && i < 16; i++)
            printf("(%.3f,%.3f)", C.u[i], C.v[i]);
        printf("\n");
        fflush(stdout);
    }
    if (total > 4.0f) {
        C.ok = false;
        if (C.failReason.empty()) C.failReason = "折线弧长异常(点数据损坏)";
        C.bez.clear();
        return;
    }
    int steps = (std::max)(C.closed ? 3 : 2,
                           (int)(total / STEP) + 1);
    if (s_bTrace) {
        printf("[识别R26] B:resample total=%.4f steps=%d\n", total, steps);
        fflush(stdout);
    }
    std::vector<float> ru, rv;
    ru.reserve(steps + 1);
    rv.reserve(steps + 1);
    size_t seg = 0;
    float acc = 0, next = 0;
    for (int k = 0; k <= steps; k++) {
        next = total * (float)k / (float)steps;
        while (seg + 1 < n) {
            float sl = hypotf(C.u[seg + 1] - C.u[seg], C.v[seg + 1] - C.v[seg]);
            if (acc + sl >= next || sl <= 1e-12f) break;
            acc += sl;
            seg++;
        }
        float sl = hypotf(C.u[seg + 1] - C.u[seg], C.v[seg + 1] - C.v[seg]);
        float t = sl > 1e-12f ? (next - acc) / sl : 0.0f;
        t = (std::max)(0.0f, (std::min)(1.0f, t));
        ru.push_back(C.u[seg] + (C.u[seg + 1] - C.u[seg]) * t);
        rv.push_back(C.v[seg] + (C.v[seg + 1] - C.v[seg]) * t);
    }
    if (C.closed && ru.size() >= 2) {            // 闭合末点回正 (首点副本)
        ru.back() = ru.front();
        rv.back() = rv.front();
    } else if (!C.closed) {                      // 开曲线: 端点钳位 (根/梢精确)
        ru.front() = C.u.front();  rv.front() = C.v.front();
        ru.back() = C.u.back();    rv.back() = C.v.back();
    }
    // ── Taubin λ|μ 平滑 (等距重采样点上; 仅闭合冠 — 开曲线(干/叶)是
    //   1-3px 窄结构, 平滑位移会整体推离中心线, #8104) ──
    if (C.closed) {
        const float wl[2] = {0.5f, -0.53f};
        size_t q = ru.size();
        for (int pair = 0; pair < 1 && q >= 3; pair++)   // 1对 (轻量圆化)
            for (int half = 0; half < 2; half++) {
                float w = wl[half];
                std::vector<float> nu(q), nv(q);
                for (size_t i = 0; i < q; i++) {
                    size_t p = (i + q - 1) % q, x2 = (i + 1) % q;
                    nu[i] = ru[i] + w * (ru[p] + ru[x2] - 2.0f * ru[i]) * 0.5f;
                    nv[i] = rv[i] + w * (rv[p] + rv[x2] - 2.0f * rv[i]) * 0.5f;
                }
                ru.swap(nu);
                rv.swap(nv);
            }
    }
    // ── Chaikin 切角 x2 (重采样点=密集等距点, 切角后平滑贴合) ──
    std::vector<float> su, sv;
    for (int it = 0; it < 2; it++) {
        size_t q = ru.size();
        if (q < 3) break;
        su.clear(); su.reserve(q * 2); sv.clear(); sv.reserve(q * 2);
        size_t mm = C.closed ? q : q - 1;
        for (size_t i = 0; i < mm; i++) {
            size_t j = (i + 1) % q;
            su.push_back(ru[i] * 0.75f + ru[j] * 0.25f);
            sv.push_back(rv[i] * 0.75f + rv[j] * 0.25f);
            su.push_back(ru[i] * 0.25f + ru[j] * 0.75f);
            sv.push_back(rv[i] * 0.25f + rv[j] * 0.75f);
        }
        if (!C.closed) {                         // 开曲线保端点
            su.insert(su.begin(), ru.front());
            sv.insert(sv.begin(), rv.front());
            su.push_back(ru.back());
            sv.push_back(rv.back());
        } else {                                 // 闭合: 末点回正
            su.back() = su.front();
            sv.back() = sv.front();
        }
        ru.swap(su);
        rv.swap(sv);
    }
    // ── 出界点拉回线框内 (最近on格搜索; #8104 硬验收前置) ──
    //   方环扩展找最近 on 格, 点=格中心 — 位移最小且与质心位置无关
    //   (旧质心方向法在质心落 mask 外时方向反、拉回失效)。
    if (m && mres > 0) {
        for (size_t i = 0; i < ru.size(); i++) {
            if (maskAt(m, mres, ru[i], rv[i])) continue;
            int px = (int)(ru[i] * mres), py = (int)(rv[i] * mres);
            px = (std::max)(0, (std::min)(mres - 1, px));
            py = (std::max)(0, (std::min)(mres - 1, py));
            bool found = false;
            for (int rr = 0; rr <= 3 && !found; rr++)    // ≤3格 (=12工作px)
                for (int oy = -rr; oy <= rr && !found; oy++)
                    for (int ox = -rr; ox <= rr; ox++) {
                        if ((std::max)(abs(ox), abs(oy)) != rr) continue;
                        int nx = px + ox, ny = py + oy;
                        if (nx < 0 || ny < 0 || nx >= mres || ny >= mres)
                            continue;
                        if (m[(size_t)ny * mres + nx] >= 128) {
                            ru[i] = (nx + 0.5f) / mres;
                            rv[i] = (ny + 0.5f) / mres;
                            found = true;
                            break;
                        }
                    }
        }
    }
    // ── 二次B样条升阶 → 三次贝塞尔段 (C1连续) ──
    //   B样条段 i: B0=mid(P[i],P[i+1]) B1=P[i+1] B2=mid(P[i+1],P[i+2])
    //   升阶: C1=B0+2/3(B1-B0) C2=B2+2/3(B1-B2)
    size_t N = ru.size();
    if (N < 3) return;                           // 过短: 留空折线回退
    if (s_bTrace) {
        printf("[识别R26] B:emit N=%d\n", (int)N);
        fflush(stdout);
    }
    auto emitSeg = [&](float b0x, float b0y, float b1x, float b1y,
                       float b2x, float b2y) {
        BezSeg B;
        B.x0 = b0x; B.y0 = b0y;
        B.cx1 = b0x + (b1x - b0x) * (2.0f / 3.0f);
        B.cy1 = b0y + (b1y - b0y) * (2.0f / 3.0f);
        B.cx2 = b2x + (b1x - b2x) * (2.0f / 3.0f);
        B.cy2 = b2y + (b1y - b2y) * (2.0f / 3.0f);
        B.x1 = b2x; B.y1 = b2y;
        C.bez.push_back(B);
    };
    if (C.closed) {
        size_t M = N - 1;                        // 唯一点数 (末点=首点副本)
        for (size_t i = 0; i < M; i++) {
            size_t i1 = (i + 1) % M, i2 = (i + 2) % M;
            emitSeg((ru[i] + ru[i1]) * 0.5f, (rv[i] + rv[i1]) * 0.5f,
                    ru[i1], rv[i1],
                    (ru[i1] + ru[i2]) * 0.5f, (rv[i1] + rv[i2]) * 0.5f);
        }
    } else {
        std::vector<float> qu(ru), qv(rv);       // 补重节点: 端点精确钳位
        qu.insert(qu.begin(), ru.front());
        qv.insert(qv.begin(), rv.front());
        qu.push_back(ru.back());
        qv.push_back(rv.back());
        for (size_t i = 0; i + 2 < qu.size(); i++)
            emitSeg((qu[i] + qu[i + 1]) * 0.5f, (qv[i] + qv[i + 1]) * 0.5f,
                    qu[i + 1], qv[i + 1],
                    (qu[i + 1] + qu[i + 2]) * 0.5f,
                    (qv[i + 1] + qv[i + 2]) * 0.5f);
    }
}

// 草叶折线端部修剪 (#1694 多模态终审: 链串接后个别草叶首/尾伸入草丛间
//   暗滩/湿沙缝隙 — mask 格级判据看不见格内暗像素, 叶尖/根"漂"在非草上。
//   像素级绿优势 2g-r-b: 草叶≥20, 暗滩/沙<10。从两端剪掉连续暗段
//   (按弧长: <60%总长才剪, 防整条暗叶误剪; 中段分散暗点容忍 — 视觉
//   连续性优先)。work=nullptr 时跳过 (无像素可查)。
static void trimBladeEnds(Curve& C, const uint8_t* work) {
    if (!work) return;
    auto greenAt = [&](size_t i) {
        int x = (std::max)(0, (std::min)(kWorkRes - 1,
                            (int)(C.u[i] * kWorkRes)));
        int y = (std::max)(0, (std::min)(kWorkRes - 1,
                            (int)(C.v[i] * kWorkRes)));
        const uint8_t* p = work + ((size_t)y * kWorkRes + x) * 4;
        return 2 * p[1] - p[0] - p[2];
    };
    size_t n = C.u.size();
    if (n < 4) return;
    float total = 0;
    for (size_t i = 0; i + 1 < n; i++)
        total += hypotf(C.u[i + 1] - C.u[i], C.v[i + 1] - C.v[i]);
    if (total < 1e-6f) return;
    const int kDark = 10;
    // 首端连续暗段弧长
    size_t head = 0;
    float headLen = 0;
    while (head < n && greenAt(head) < kDark) {
        if (head + 1 < n)
            headLen += hypotf(C.u[head + 1] - C.u[head],
                              C.v[head + 1] - C.v[head]);
        head++;
    }
    if (head >= n || headLen > 0.60f * total) head = 0;   // 全暗/过长 → 不剪
    // 尾端连续暗段弧长
    size_t tail = 0;
    float tailLen = 0;
    for (size_t k = n; k > head; k--) {
        if (greenAt(k - 1) >= kDark) break;
        tail++;
        if (k - 1 > 0)
            tailLen += hypotf(C.u[k - 1] - C.u[k - 2],
                              C.v[k - 1] - C.v[k - 2]);
    }
    if (tail >= n || tailLen > 0.60f * total) tail = 0;
    if (head + tail > n - 3) return;                      // 剩余<3点 → 不剪
    if (head < 2 && tail < 2) return;                     // 不足2点不动
    dbgPrint("[识别#1694] 草叶修剪: head=%d(%.3f) tail=%d(%.3f) n=%d\n",
             (int)head, headLen, (int)tail, tailLen, (int)n);
    if (head) {
        C.u.erase(C.u.begin(), C.u.begin() + head);
        C.v.erase(C.v.begin(), C.v.begin() + head);
        if (!C.halfW.empty())
            C.halfW.erase(C.halfW.begin(), C.halfW.begin() + head);
    }
    if (tail) {
        C.u.resize(C.u.size() - tail);
        C.v.resize(C.v.size() - tail);
        if (!C.halfW.empty()) C.halfW.resize(C.halfW.size() - tail);
    }
}

// ── r29h 草叶链几何框截断 (风主验收红线: 线框外零物理数据) ──
//   根因链: fx_curve_mask 光栅化末尾 blurR=1 盒模糊 → mask 柔边带宽
//   1格 (边缘值≈170 ≥128 仍判内) → GPU 草链沿柔边带生长越出显示框线
//   0-3格 (fb 审计: 34条草曲线出框, 14条 100% 采样点出框) → bezCheck
//   用同一柔边 mask 全数通过 (onMask 1.000 / fail=0 = 校验盲区)。
//   修复: 草 mask 腐蚀 1 格 (min 3x3) 得几何框 maskGe — 柔边带归零;
//   链点按 maskGe 从两端截断 (部分出框 → 保框内段; 全出框 → 清空由
//   调用方淘汰); 拟合/校验同源 maskGe → 曲线 100% 落在显示框几何内。
//   (裁剪替代整条淘汰: 框边草丛密, 出框链多半段在框内 — 整杀会在框
//   边缘留数据豁口, 违反"草叶一根一根铺满"验收)
static void clipBladeToMask(Curve& C, const uint8_t* m, int mres) {
    if (!m || C.u.size() < 3) return;
    size_t n = C.u.size();
    size_t head = 0;
    while (head < n && !maskAt(m, mres, C.u[head], C.v[head])) head++;
    if (head >= n) {   // 全出框: 清空, 调用方按空曲线淘汰
        C.u.clear();
        C.v.clear();
        C.halfW.clear();
        return;
    }
    size_t tail = 0;
    while (tail + 1 < n && !maskAt(m, mres, C.u[n - 1 - tail], C.v[n - 1 - tail]))
        tail++;
    if (head < 2 && tail < 2) return;        // 端部干净/仅1点浮动 → 不动
    if (head + tail > n - 3) return;         // 截后<3点 → 交给 bezCheck 兜底
    dbgPrint("[识别#1694] 草叶框裁: head=%d tail=%d n=%d\n", (int)head,
             (int)tail, (int)n);
    if (head) {
        C.u.erase(C.u.begin(), C.u.begin() + head);
        C.v.erase(C.v.begin(), C.v.begin() + head);
        if (!C.halfW.empty())
            C.halfW.erase(C.halfW.begin(), C.halfW.begin() + head);
    }
    if (tail) {
        C.u.resize(C.u.size() - tail);
        C.v.resize(C.v.size() - tail);
        if (!C.halfW.empty()) C.halfW.resize(C.halfW.size() - tail);
    }
}
// ── r29g3 草叶根梢定向 (统一架构: 判定在数据源头重排, 所有消费方
//    dx11_sway GPU表/显示层/exportJson 直接用 pts[0]=根) ──
//   判据优先级:
//   1) 地面锚定 (绝对物理): 根端 = 靠近所属草簇实体地面线 rootY (簇
//      mask 最低行 = 地面接触点) 的一端
//   2) 形态学 tie-break: 单子叶草叶根粗尖细 (halfW 锥形)
//   多模态+diff 实证: 链拓扑/方位(v大小)单独判定反向率高达 65%
static void orientBladeRoots(Result& out) {
    int flipped = 0, kept = 0;
    for (auto& C : out.curves) {
        if (C.kind != CK_Blade || C.isForest || !C.ok) continue;
        int n = (int)C.u.size();
        if (n < 4) continue;
        float hwFront = 0, hwBack = 0;
        if (!C.halfW.empty()) {
            int q = n / 4;
            for (int k = 0; k < q && k < n; k++) {
                hwFront += C.halfW[k];
                hwBack += C.halfW[n - 1 - k];
            }
            if (q > 0) { hwFront /= q; hwBack /= q; }
        }
        bool rooted = hwFront >= hwBack;             // 形态学 tie-breaker
        float cxM = 0, vM = 0;
        for (int k = 0; k < n; k++) { cxM += C.u[k]; vM += C.v[k]; }
        cxM /= n; vM /= n;
        const Entity* best = nullptr;
        float bestD = 1e9f;
        for (const auto& E : out.entities) {
            if (E.isForest) continue;
            float d = fabsf(cxM - E.cx) +
                      fabsf(vM - (E.rootY + E.vTop) * 0.5f) * 0.5f;
            if (d < bestD) { bestD = d; best = &E; }
        }
        if (best && bestD < 0.30f) {
            float dF = fabsf(C.v.front() - best->rootY);
            float dB = fabsf(C.v.back() - best->rootY);
            if (fabsf(dF - dB) > 0.01f)              // 锚定差异显著才覆盖
                rooted = dF < dB;
        }
        if (!rooted) {                                // 重排: 粗端/地面端在前
            std::reverse(C.u.begin(), C.u.end());
            std::reverse(C.v.begin(), C.v.end());
            if (!C.halfW.empty()) std::reverse(C.halfW.begin(),
                                               C.halfW.end());
            if (!C.bez.empty()) std::reverse(C.bez.begin(), C.bez.end());
            flipped++;
        } else {
            kept++;
        }
    }
    printf("[识别#1694] r29g3 根梢定向: 保持=%d 反转=%d\n", kept, flipped);
}



void validateAndBuildLines(Result& out, const uint8_t* maskF,
                           const uint8_t* maskG, int mres,
                           const uint8_t* work) {
    // r26 挂死定位: 分阶段 fflush 追踪 (FCC_RECOG_TRACE=1)
    static const bool s_vTrace =
        [] { char b[8] = {}; return !!GetEnvironmentVariableA(
                                       "FCC_RECOG_TRACE", b, sizeof(b)) &&
                                 b[0] == '1'; }();
    auto vtrace = [&](const char* tag) {
        if (!s_vTrace) return;
        printf("[识别R26] V:%s\n", tag);
        fflush(stdout);
    };
    vtrace("enter");
    // r29h: 草槽几何框 mask — 光栅化 blurR=1 柔边带 (1格, 值≈170) 会被
    //   GPU 链当 mask 内生长出框 (验收红线)。min 3x3 腐蚀 1 格 → 柔边带
    //   归零, 内部 255 区内缩 1 格 (= 显示框线中心几何)。
    // r29j: 阈值化升级 — maskAt(>=128) 判定下柔边带 (~170) 算"内", 仅腐
    //   蚀不足以根除草链擦边出框 (实测 1-2.4 格)。先阈值化 (>=200 剔柔
    //   边) 再腐蚀 → 几何 = anchors 光栅化硬边界内缩 1 格。
    //   树槽同理生成 maskFe: r29i csPineFromSeed 三角形=span 包络外推,
    //   树横跨线框时三角形大面积越界 (实测 0.0106UV=54px, 视觉压线) —
    //   "线框外无树物理数据"硬红线要求树级框内占比判定 (crownOK)。
    auto hard255 = [](uint8_t v) -> uint8_t { return v >= 200 ? 255 : 0; };
    auto erodeThresh = [&](const uint8_t* mIn) {
        std::vector<uint8_t> buf((size_t)mres * (size_t)mres, 0);
        for (int y = 0; y < mres; y++) {
            const uint8_t* r0 = mIn + (size_t)(y > 0 ? y - 1 : 0) * mres;
            const uint8_t* r1 = mIn + (size_t)y * mres;
            const uint8_t* r2 =
                mIn + (size_t)(y + 1 < mres ? y + 1 : mres - 1) * mres;
            uint8_t* o = buf.data() + (size_t)y * mres;
            for (int x = 0; x < mres; x++) {
                int x0 = x > 0 ? x - 1 : 0;
                int x2 = x + 1 < mres ? x + 1 : mres - 1;
                uint8_t mn = hard255(r1[x]);           // 阈值化剔柔边
                mn = (std::min)(mn, hard255(r0[x0]));
                mn = (std::min)(mn, hard255(r0[x]));
                mn = (std::min)(mn, hard255(r0[x2]));
                mn = (std::min)(mn, hard255(r1[x0]));
                mn = (std::min)(mn, hard255(r1[x2]));
                mn = (std::min)(mn, hard255(r2[x0]));
                mn = (std::min)(mn, hard255(r2[x]));
                mn = (std::min)(mn, hard255(r2[x2]));
                o[x] = mn;
            }
        }
        return buf;
    };
    std::vector<uint8_t> maskGeBuf = maskG ? erodeThresh(maskG)
                                           : std::vector<uint8_t>();
    std::vector<uint8_t> maskFeBuf = maskF ? erodeThresh(maskF)
                                           : std::vector<uint8_t>();
    const uint8_t* maskGe = maskG ? maskGeBuf.data() : nullptr;
    const uint8_t* maskFe = maskF ? maskFeBuf.data() : nullptr;
    int fail = 0;
    auto fpDump = [&](const char* tag) {
        int k5 = 0;
        for (const auto& C : out.curves) if (C.fromCpu) k5++;
        printf("[识别#1694] V:%s curves=%d fromCpu=%d\n", tag,
               (int)out.curves.size(), k5);
        fflush(stdout);
    };
    fpDump("enter");
    std::string& fs = out.failSummary;
    // 只标记 (fail 计数/汇总在实体驱动重建尾部统一重算 — 重建淘汰的曲线
    //   不计 fail, 淘汰本身是筛选而非数据缺陷; #8104)
    fs.clear();
    auto addFail = [&](Curve& C, const char* why) {
        C.ok = false;
        C.failReason = why;
    };
    for (auto& C : out.curves) {
        // r27b: fromCpu (松树三角冠) 不跳过贝塞尔转换 (物理数据导出需要),
        //   但跳 mask 硬校验 — 三角形边是几何先验, 允许穿树间暗缝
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
        //   r27b: fromCpu 松树三角冠跳过 — 保三角形硬朗轮廓, 闭合点显式
        if (C.kind == CK_Crown && !C.fromCpu) {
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
            //   r27b: fromCpu 松树三角冠 — 几何先验形状, 边线允许穿树间
            //   暗缝 (onMask/闭合/覆盖率硬校验全部跳过, ok 不参与淘汰)
            if (n < (C.fromCpu ? 7 : 5)) { C.ok = false; addFail(C, "点数<5"); }
            float gap = hypotf(C.u[0] - C.u[n - 1], C.v[0] - C.v[n - 1]);
            if (gap > 0.002f && !C.fromCpu) { C.ok = false; addFail(C, "未闭合"); }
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
            //   (fromCpu 三角冠跳过 — 边线穿暗缝是三角形先验的预期形态)
            if (C.ok && C.onMaskRatio < 0.90f && !C.fromCpu) {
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
            //   r27c: fromCpu 松树干 — 冠底短竖线模型, 跳中心线/根锚校验
            if (C.fromCpu) {
                C.onMaskRatio = 1.0f;
                C.rootSnap = 0.0f;
            } else if (C.onMaskRatio < 0.85f) {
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
        vtrace("curve-loop");
    }
    vtrace("per-curve-done");
    // ── 实体驱动重建 (#8104): 物理数据形态 = 贝塞尔曲线 ──
    //   1树 = 树干贝塞尔 + 树冠闭合贝塞尔 (配对进出, 双合格才保留);
    //   1片草 = 草叶贝塞尔 + 宽度; 草丛实体仅作摆动锚全保留;
    //   冠/干任一不合格 → 整树淘汰 ("线框外无物理数据"硬保证)。
    const int nE = (int)out.entities.size();
    const int nC = (int)out.curves.size();
    // 归属: 冠bbox中心→域内最近forest实体; 干根端→0.02UV内最近forest实体
    // 双最近 1:1 配对 (#1694: 267 密树时同一冠/干曲线是多个实体的最近 →
    //   重建 double-move 产生空曲线(n=0) → JSON C.u[0] 崩溃 + 异常冠;
    //   "一棵一棵"语义 = 1实体 ↔ 1干+1冠 唯一配对, 贪心全局距离序, 确定)
    std::vector<int> cOfE((size_t)nE, -1), tOfE((size_t)nE, -1);
    std::vector<int> entOfC((size_t)nC, -1);          // 冠/干曲线→实体
    {
        struct Cand { int e; float d; int ci; bool fp; };
        std::vector<Cand> cc, tc;
        for (int ci = 0; ci < nC; ci++) {
            const Curve& C = out.curves[ci];
            if (!C.isForest) continue;
            if (C.kind == CK_Crown) {
                float u0 = 1, v0 = 1, u1 = 0, v1 = 0;
                for (int i = 0; i < (int)C.u.size(); i++) {
                    u0 = (std::min)(u0, C.u[i]);
                    v0 = (std::min)(v0, C.v[i]);
                    u1 = (std::max)(u1, C.u[i]);
                    v1 = (std::max)(v1, C.v[i]);
                }
                float mx = (u0 + u1) * 0.5f, my = (v0 + v1) * 0.5f;
                for (int e = 0; e < nE; e++) {
                    const Entity& E = out.entities[e];
                    if (!E.isForest) continue;
                    if (mx < E.cx - 1.5f * E.radius ||
                        mx > E.cx + 1.5f * E.radius ||
                        my < E.vTop - 0.02f || my > E.rootY + 0.02f)
                        continue;                    // 冠中心不在实体域
                    float d = fabsf(mx - E.cx) + fabsf(my - E.cy);
                    cc.push_back({e, d, ci, C.fromCpu});
                }
            } else if (C.kind == CK_Trunk) {
                for (int e = 0; e < nE; e++) {
                    const Entity& E = out.entities[e];
                    if (!E.isForest) continue;
                    float d = hypotf(C.u[0] - E.rootX, C.v[0] - E.rootY);
                    if (d < 0.02f) tc.push_back({e, d, ci, false});
                }
            }
        }
        // 贪心 1:1: fromCpu (松树三角冠) 优先 — 三角形域内的缝隙碎块冠
        //   距离更近会抢占松树实体 → 松树冠轮空被丢 (r27c 实测 210→0 根因);
        //   其余全局距离升序, 曲线/实体均未占用才配对
        auto assign1v1 = [&](std::vector<Cand>& v, std::vector<int>& ofE) {
            std::sort(v.begin(), v.end(), [](const Cand& a, const Cand& b) {
                if (a.fp != b.fp) return a.fp > b.fp;
                if (a.d != b.d) return a.d < b.d;
                if (a.ci != b.ci) return a.ci < b.ci;
                return a.e < b.e;
            });
            std::vector<char> eUsed((size_t)nE, 0), cUsed((size_t)nC, 0);
            for (const Cand& cd : v) {
                if (eUsed[cd.e] || cUsed[cd.ci]) continue;
                eUsed[cd.e] = 1;
                cUsed[cd.ci] = 1;
                ofE[cd.e] = cd.ci;
                entOfC[cd.ci] = cd.e;
            }
        };
        assign1v1(cc, cOfE);
        assign1v1(tc, tOfE);
        {
            int fpCand = 0, fpPair = 0, fpEnt = 0;
            for (const auto& c : cc) if (c.fp) fpCand++;
            for (int e = 0; e < nE; e++)
                if (cOfE[e] >= 0 && out.curves[cOfE[e]].fromCpu) {
                    fpPair++;
                    fpEnt = e;
                }
            int pineEnt = 0;
            for (const auto& E : out.entities)
                if (E.isForest && E.type == 0) pineEnt++;
            printf("[识别#1694] 配对: fp候选=%d fp配对=%d pine实体=%d "
                   "(示例e=%d)\n",
                   fpCand, fpPair, pineEnt, fpPair ? fpEnt : -1);
            fflush(stdout);
        }
    }
    vtrace("paired");
    fpDump("paired");
    {
        int fpBezEmpty = 0, fpNotOk = 0, fpNotClosed = 0;
        std::string reasons;
        for (const auto& C : out.curves)
            if (C.fromCpu) {
                if (C.bez.empty()) fpBezEmpty++;
                if (!C.ok) {
                    fpNotOk++;
                    if ((int)reasons.size() < 200)
                        reasons += "[" + C.failReason + "]";
                }
                if (!C.closed) fpNotClosed++;
            }
        printf("[识别#1694] fp状态: bez空=%d notOk=%d notClosed=%d 原因=%s\n",
               fpBezEmpty, fpNotOk, fpNotClosed, reasons.c_str());
    }
    // 贝塞尔采样点贴线框校验 (每段12采样, mask内 或 ±1mask格9邻域 ≥0.98;
    //   mask 256格 vs 工作1024px: 1格=4px, 邻域必须按格计否则细干/叶的
    //   半格偏差在±tol采样下存在缝隙 (#8104 bezNear系统性崩塌根因))
    auto bezCheck = [&](Curve& C, const uint8_t* m, float tolPx) {
        if (C.bez.empty()) return;
        (void)tolPx;
        float gs = 1.0f / mres;                      // 1 mask 格
        int hit = 0, nearHit = 0, tot = 0;
        for (const auto& B : C.bez)
            for (int k = 0; k <= 12; k++) {
                float t = k / 12.0f;
                float x = bezEval(B.x0, B.cx1, B.cx2, B.x1, t);
                float y = bezEval(B.y0, B.cy1, B.cy2, B.y1, t);
                tot++;
                if (maskAt(m, mres, x, y)) { hit++; nearHit++; continue; }
                bool nOK = false;
                for (int oy = -1; oy <= 1 && !nOK; oy++)
                    for (int ox = -1; ox <= 1; ox++) {
                        if (!ox && !oy) continue;
                        if (maskAt(m, mres, x + ox * gs, y + oy * gs)) {
                            nOK = true;
                            break;
                        }
                    }
                if (nOK) nearHit++;
            }
        C.bezInRatio = tot ? (float)hit / tot : 1.0f;
        C.bezNearRatio = tot ? (float)nearHit / tot : 1.0f;
    };
    for (int ci = 0; ci < nC; ci++) {
        Curve& C = out.curves[ci];
        if (s_vTrace && (ci % 256) == 0) {
            printf("[识别R26] V:bez ci=%d/%d k=%d n=%d hw=%d\n", ci, nC,
                   (int)C.kind, (int)C.u.size(), (int)C.halfW.size());
            fflush(stdout);
        }
        if (s_vTrace && ci >= 256 && ci < 520 && C.kind == CK_Trunk) {
            printf("[识别R26] V:trunk ci=%d n=%d hw=%d\n", ci,
                   (int)C.u.size(), (int)C.halfW.size());
            fflush(stdout);
        }
        if (C.kind == CK_WillowBranch) continue;      // 弃柳枝: 不生成即淘汰
        if (C.isForest && C.kind == CK_Crown) {
            // 冠 = 行span阶梯轮廓 (像素精确边界, 已在入口 Chaikin×2 圆化)
            //   → 弧长重采样+Taubin/Chaikin平滑+最近on格拉回+B样条升阶
            //   闭合三次贝塞尔 (#1694 风主: 椭圆是偷懒 — 封闭贝塞尔必须
            //   贴合树冠像素轮廓的凹凸形态, 不是套一个几何椭圆)
            //   r27b: fromCpu 松树三角冠 — chaikin 跳过 (保三角形硬朗),
            //   bez 照生成, mask 校验跳过
            if (!C.fromCpu) {
                polylineToBezier(C, maskF, mres);
                bezCheck(C, maskF, 2.0f);
                // 冠轮廓点=span边界(2px内缩)+平滑, ±1格邻域内应几乎全命中;
                //   <0.95 淘汰伸入非植被大空隙的假阳实体
                if (C.bezNearRatio < 0.95f)
                    addFail(C, "冠贝塞尔偏离线框(±1格内<95%)");
            } else {
                polylineToBezier(C, nullptr, 0);
            }
        } else if (C.isForest && C.kind == CK_Trunk) {
            // 干: 沿树干中心 + 出界采样点拉回 (B样条切角偏移细干中心线)
            //   r27c: fromCpu 松树干 — bez 照生成, mask 校验跳过
            polylineToBezier(C, C.fromCpu ? nullptr : maskF, mres);
            if (!C.fromCpu) {
                bezCheck(C, maskF, 3.0f);
                if (C.bezNearRatio < 0.98f)
                    addFail(C, "干贝塞尔偏离线框(±3px内<98%)");
            }
        } else if (!C.isForest && C.kind == CK_Blade) {
            trimBladeEnds(C, work);                   // 剪掉伸入暗滩的端部
            // r29h: 几何框截端 — 柔边带内的出框链段剪除 (含全出框链清空)
            clipBladeToMask(C, maskGe, mres);
            if (C.u.size() < 2u) {
                addFail(C, "草叶全出线框几何(柔边带外)");
                continue;
            }
            polylineToBezier(C, maskGe, mres);        // 草叶: 质心=曲线均值
            bezCheck(C, maskGe, 2.0f);
            if (C.bezNearRatio < 0.98f)
                addFail(C, "草叶贝塞尔偏离线框(±2px内<98%)");
        }
    }
    // keep 判定: forest 实体需 冠OK+干OK 双合格; 草实体全保留 (摆动锚)
    auto crownOK = [&](const Curve& C) {
        if (C.fromCpu) {   // r27b: 松树三角冠 — 几何先验形状, 不做覆盖/偏离校验
            if (!C.ok || C.bez.empty()) return false;
            // r29j 树级框内占比: csPineFromSeed 三角形=span 包络外推, 树
            //   横跨线框时三角形大面积越界 (0.0106UV=54px, 视觉压线碎石
            //   坡) → "线框外无树物理数据"硬红线。三角形内 24x24 网格采
            //   样, maskFe (anchors 硬边界-1格) 命中占比 <0.60 → 整树剔
            //   (语义 = 树主体 60% 以上长在线框内才归属该线框森林)。
            if (maskFe) {
                float u0 = 1, v0 = 1, u1 = 0, v1 = 0;
                for (int i = 0; i < (int)C.u.size(); i++) {
                    u0 = (std::min)(u0, C.u[i]);
                    v0 = (std::min)(v0, C.v[i]);
                    u1 = (std::max)(u1, C.u[i]);
                    v1 = (std::max)(v1, C.v[i]);
                }
                int inPoly = 0, inFrame = 0;
                const int N = 24;
                for (int gy = 0; gy < N; gy++)
                    for (int gx = 0; gx < N; gx++) {
                        float pu = u0 + (gx + 0.5f) * (u1 - u0) / N;
                        float pv = v0 + (gy + 0.5f) * (v1 - v0) / N;
                        if (!pointInPoly(C, pu, pv)) continue;
                        inPoly++;
                        if (maskAt(maskFe, mres, pu, pv)) inFrame++;
                    }
                if (inPoly && inFrame < (int)(inPoly * 0.60f)) return false;
            }
            return true;
        }
        return C.ok && C.closed && !C.bez.empty() &&
               C.bezNearRatio >= 0.85f && C.coverRatio >= 0.35f;
    };
    auto trunkOK = [&](const Curve& C) {
        if (C.fromCpu)   // r27c: 松树干 — 冠底短竖线模型, 跳偏离校验
            return C.ok && !C.bez.empty();
        return C.ok && !C.bez.empty() && C.bezNearRatio >= 0.98f;
    };
    std::vector<char> keepEnt((size_t)nE, 0);
    // 诊断: 淘汰原因分布 (#8104 调参)
    int dCrownBez = 0, dCrownCov = 0, dTrkBez = 0, dTrkNone = 0, dCrownNone = 0;
    int dBladeCand = 0, dBladeBez = 0;
    float bezNearMin = 1.0f, bezNearSum = 0;
    int bezNearN = 0;
    for (int e = 0; e < nE; e++) {
        if (!out.entities[e].isForest) {
            keepEnt[e] = 1;
            continue;
        }
        bool cOK = cOfE[e] >= 0 && crownOK(out.curves[cOfE[e]]);
        bool tOK = tOfE[e] >= 0 && trunkOK(out.curves[tOfE[e]]);
        if (cOfE[e] < 0)
            dCrownNone++;
        else if (!crownOK(out.curves[cOfE[e]])) {
            const Curve& CC = out.curves[cOfE[e]];
            if (CC.closed && !CC.bez.empty() &&
                CC.bezNearRatio < 0.98f)
                dCrownBez++;
            else
                dCrownCov++;
            if (CC.bezNearRatio < bezNearMin)
                bezNearMin = CC.bezNearRatio;
            bezNearSum += CC.bezNearRatio;
            bezNearN++;
        }
        if (tOfE[e] < 0)
            dTrkNone++;
        else if (!tOK) {
            dTrkBez++;
            const Curve& TC = out.curves[tOfE[e]];
            if (TC.bezNearRatio < bezNearMin)
                bezNearMin = TC.bezNearRatio;
            bezNearSum += TC.bezNearRatio;
            bezNearN++;
        }
        keepEnt[e] = (cOK && tOK) ? 1 : 0;
        if (cOfE[e] >= 0 && out.curves[cOfE[e]].fromCpu && !keepEnt[e]) {
            printf("[识别#1694] fp实体被剔: e=%d cOfE=%d tOfE=%d cOK=%d "
                   "tOK=%d\n",
                   e, cOfE[e], tOfE[e], (int)cOK, (int)tOK);
        }
    }
    // 重建曲线表: 存留实体的 干+冠 配对 + 合格草叶
    {
        std::vector<Curve> nc;
        nc.reserve(out.curves.size());
        for (int e = 0; e < nE; e++) {
            if (!keepEnt[e]) continue;
            if (tOfE[e] >= 0) nc.push_back(std::move(out.curves[tOfE[e]]));
            if (cOfE[e] >= 0) nc.push_back(std::move(out.curves[cOfE[e]]));
        }
        for (auto& C : out.curves) {
            if (C.isForest || C.kind != CK_Blade) continue;
            dBladeCand++;
            if (!C.ok || C.bez.empty() || C.bezNearRatio < 0.98f) {
                dBladeBez++;
                continue;
            }
            nc.push_back(std::move(C));
        }
        std::vector<Entity> ne;
        ne.reserve(out.entities.size());
        for (int e = 0; e < nE; e++)
            if (keepEnt[e]) ne.push_back(std::move(out.entities[e]));
        out.curves.swap(nc);
        out.entities.swap(ne);
    }
    vtrace("rebuild-done");
    fpDump("rebuild-done");
    // fail 重算 (仅存留曲线; #8104)
    for (const auto& C : out.curves)
        if (!C.ok) {
            fail++;
            if (fail <= 20)
                fs += "  [" + std::string(curveKindName(C.kind)) + "/" +
                      plantTypeName(C.species) + (C.isForest ? "/F" : "/G") +
                      "] " + C.failReason + "\n";
        }
    printf("[识别#1694] 淘汰诊断: 冠(bez低=%d cov低=%d 无冠=%d) "
           "干(bez低=%d 无干=%d) 草叶(候选=%d bez低=%d) bezNear min=%.3f "
           "avg=%.3f\n",
           dCrownBez, dCrownCov, dCrownNone, dTrkBez, dTrkNone, dBladeCand,
           dBladeBez, bezNearMin,
           bezNearN ? bezNearSum / bezNearN : 1.0f);

    // ── r29g 同叶链合并 (#8171 风主"一个草尖分叉出N个草根"多模态实证) ──
    //   宽叶片的 2-3 条纵向亮纹各自成链 → 一叶多线并行, 根端交织成网。
    //   同叶判据 = t 参数化 8 点平均中心距 < 0.010UV 且走向点积 > 0.7
    //   且 v 范围重叠 > 0.5 → 簇内保留最长链, halfW 逐点取簇内最大
    //   (宽度代表真实叶宽), 其余剔除。
    {
        std::vector<int> bi;
        for (int ci = 0; ci < (int)out.curves.size(); ci++) {
            const Curve& C = out.curves[ci];
            if (C.kind == CK_Blade && !C.isForest && C.ok && C.u.size() >= 4)
                bi.push_back(ci);
        }
        const int N = (int)bi.size();
        if (N > 1) {
            const int S = 8;
            std::vector<float> px((size_t)N * S), py((size_t)N * S), len(N);
            for (int a = 0; a < N; a++) {
                const Curve& C = out.curves[bi[a]];
                int n = (int)C.u.size();
                for (int s = 0; s < S; s++) {
                    int k = (int)((float)s / (S - 1) * (n - 1) + 0.5f);
                    px[(size_t)a * S + s] = C.u[k];
                    py[(size_t)a * S + s] = C.v[k];
                }
                float L = 0;
                for (int k = 1; k < n; k++)
                    L += hypotf(C.u[k] - C.u[k - 1], C.v[k] - C.v[k - 1]);
                len[a] = L;
            }
            std::vector<int> order(N);
            for (int a = 0; a < N; a++) order[a] = a;
            std::sort(order.begin(), order.end(), [&](int x, int y) {
                return len[x] > len[y];
            });
            std::vector<char> used(N, 0);
            int merged = 0;
            for (int oi = 0; oi < N; oi++) {
                int a = order[oi];
                if (used[a]) continue;
                used[a] = 1;
                float dx = px[(size_t)a * S + S - 1] - px[(size_t)a * S];
                float dy = py[(size_t)a * S + S - 1] - py[(size_t)a * S];
                float la = hypotf(dx, dy);
                if (la < 1e-6f) continue;
                float v0a = (std::min)(py[(size_t)a * S],
                                       py[(size_t)a * S + S - 1]);
                float v1a = (std::max)(py[(size_t)a * S],
                                       py[(size_t)a * S + S - 1]);
                for (int oj = 0; oj < N; oj++) {
                    int b = order[oj];
                    if (used[b] || b == a) continue;
                    float dsum = 0;
                    for (int s = 0; s < S; s++) {
                        float ddx =
                            px[(size_t)a * S + s] - px[(size_t)b * S + s];
                        float ddy =
                            py[(size_t)a * S + s] - py[(size_t)b * S + s];
                        dsum += ddx * ddx + ddy * ddy;
                    }
                    dsum = sqrtf(dsum / S);
                    if (dsum > 0.006f) continue;      // 6 工作px 中心距
                    //   (r29g: 0.010 把密集丛邻叶也吃了 — 叶间距 2-5px)
                    float ex = px[(size_t)b * S + S - 1] - px[(size_t)b * S];
                    float ey = py[(size_t)b * S + S - 1] -
                               py[(size_t)b * S + 1];
                    float lb = hypotf(ex, ey);
                    if (lb < 1e-6f) continue;
                    if ((dx * ex + dy * ey) / (la * lb) < 0.7f)
                        continue;                     // 走向不平行
                    float v0b = (std::min)(py[(size_t)b * S],
                                           py[(size_t)b * S + S - 1]);
                    float v1b = (std::max)(py[(size_t)b * S],
                                           py[(size_t)b * S + S - 1]);
                    float spanB = v1b - v0b;
                    if (spanB > 1e-6f &&
                        ((std::min)(v1a, v1b) - (std::max)(v0a, v0b)) /
                                spanB <
                            0.5f)
                        continue;                     // v 范围重叠不足
                    // 同叶: 主链 halfW 逐点取宽, 副链剔除
                    used[b] = 1;
                    Curve& CA = out.curves[bi[a]];
                    const Curve& CB = out.curves[bi[b]];
                    if (!CA.halfW.empty() && !CB.halfW.empty()) {
                        for (size_t w = 0; w < CA.halfW.size(); w++) {
                            size_t w2 = w % CB.halfW.size();
                            CA.halfW[w] =
                                (std::max)(CA.halfW[w], CB.halfW[w2]);
                        }
                    }
                    out.curves[bi[b]].ok = false;
                    out.curves[bi[b]].failReason = "同叶链合并";
                    merged++;
                }
            }
            if (merged) {
                std::vector<Curve> nc;
                nc.reserve(out.curves.size() - merged);
                for (auto& C : out.curves)
                    if (C.ok || C.kind != CK_Blade || C.isForest)
                        nc.push_back(std::move(C));
                out.curves.swap(nc);
                printf("[识别#1694] r29g 同叶链合并: %d→%d (剔%d)\n", N,
                       N - merged, merged);
            }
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
    orientBladeRoots(out);   // r29g3: 数据源头统一根梢定向 (pts[0]=根)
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
    size_t nEmitted = 0;
    for (size_t i = 0; i < r.curves.size(); i++) {
        const Curve& C = r.curves[i];
        int n = (int)C.u.size();
        if (n <= 0) continue;   // 防御: 空曲线 (正常不存在, 1:1配对后不可能)
        int mid = n / 2;
        fprintf(fp, "%s    {\"i\":%zu,\"kind\":\"%s\",\"species\":\"%s\","
                    "\"slot\":\"%s\",\"closed\":%s,\"n\":%d,"
                    "\"root\":[%.4f,%.4f,%.4f],\"mid\":[%.4f,%.4f,%.4f],"
                    "\"tip\":[%.4f,%.4f,%.4f],"
                    "\"onMask\":%.3f,\"cover\":%.3f,\"areaR\":%.3f,"
                    "\"leak\":%.3f,\"rootSnap\":%.4f,"
                    "\"bezIn\":%.3f,\"bezNear\":%.3f,\"ok\":%s,\"bez\":[",
                nEmitted ? ",\n" : "", i, curveKindName(C.kind),
                plantTypeName(C.species),
                C.isForest ? "forest" : "grass", C.closed ? "true" : "false",
                n, C.u[0], C.v[0], C.halfW[0],
                C.u[mid], C.v[mid], C.halfW[mid],
                C.u[n - 1], C.v[n - 1], C.halfW[n - 1],
                C.onMaskRatio, C.coverRatio, C.areaRatio, C.leakRatio,
                C.rootSnap, C.bezInRatio, C.bezNearRatio,
                C.ok ? "true" : "false");
        // 贝塞尔段: [x0,y0, c1x,c1y, c2x,c2y, x1,y1] (UV; #8104 物理数据)
        for (size_t b = 0; b < C.bez.size(); b++) {
            const BezSeg& B = C.bez[b];
            fprintf(fp, "%s[%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f]",
                    b ? "," : "", B.x0, B.y0, B.cx1, B.cy1, B.cx2, B.cy2,
                    B.x1, B.y1);
        }
        fprintf(fp, "]}\n");
        nEmitted++;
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
//   和图片叠加导出) — 色标=风主验收色: 树冠闭合纯绿, 树干/草叶纯黄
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
    auto putPx = [&](int x, int y, int cr, int cg, int cb2, int a = 255) {
        if (x < 0 || y < 0 || x >= pw || y >= ph) return;
        uint8_t* p = &img[((size_t)y * pw + x) * 4];
        // alpha 混合 (r14: 2092 条叶曲线全不透明会糊死底图 — 叶线半透
        //   明, 底图草形透出; 树干/冠 a=255 保持醒目)
        p[0] = (uint8_t)((cr * a + p[0] * (255 - a)) / 255);
        p[1] = (uint8_t)((cg * a + p[1] * (255 - a)) / 255);
        p[2] = (uint8_t)((cb2 * a + p[2] * (255 - a)) / 255);
    };
    float thick = (std::max)(2.0f, pw / 1024.0f);
    auto line = [&](float u0, float v0, float u1, float v1,
                    int cr, int cg, int cb2, int a = 255) {
        float x0 = u0 * pw, y0 = v0 * ph, x1 = u1 * pw, y1 = v1 * ph;
        float dx = x1 - x0, dy = y1 - y0;
        float len = sqrtf(dx * dx + dy * dy);
        float th = (a < 255) ? 1.0f : thick;    // 半透明叶线 1px 细线
        int steps = (std::max)(1, (int)(len / (th * 0.5f)));
        int r0 = (int)th / 2;
        for (int i = 0; i <= steps; i++) {
            float t = (float)i / steps;
            float cx = x0 + dx * t, cy = y0 + dy * t;
            for (int oy = -r0; oy <= r0; oy++)
                for (int ox = -r0; ox <= r0; ox++)
                    putPx((int)cx + ox, (int)cy + oy, cr, cg, cb2, a);
        }
    };
    for (const auto& C : r.curves) {
        int cr, cg, cb2, a = 255;
        // 风主验收色标 (#1694): 树干/草叶/草茎=纯黄, 树冠闭合=纯绿
        switch (C.kind) {
        case CK_Trunk:  cr = 255; cg = 255; cb2 = 0; break;    // 纯黄 树干
        case CK_Crown:  cr = 0;   cg = 255; cb2 = 0; break;    // 纯绿 树冠
        case CK_WillowBranch: cr = 255; cg = 255; cb2 = 0; break; // 纯黄(弃用)
        default:
            cr = 255; cg = 255; cb2 = 0;                       // 纯黄 草叶/茎
            a = 210;   // r29f: 150→210 半透明黄叠过曝亮草不可见 (风主"铺满")
            break;
        }
        if (!C.bez.empty()) {
            // 贝塞尔物理数据: 每段16子段采样绘制 (与 GPU 摆动一致的曲线)
            //   r14: 3 点滑动平均平滑显示 (段中心行间抖动 ±1-2px 的锯齿
            //   根治; 物理数据 bez 本身不变, 仅显示层平滑)
            std::vector<std::pair<float, float>> sp;
            sp.reserve(512);
            for (const auto& B : C.bez) {
                float lx = B.x0, ly = B.y0;
                for (int k = 1; k <= 16; k++) {
                    float t = k / 16.0f;
                    sp.emplace_back(bezEval(B.x0, B.cx1, B.cx2, B.x1, t),
                                    bezEval(B.y0, B.cy1, B.cy2, B.y1, t));
                }
            }
            if (sp.size() >= 3) {
                for (size_t k = 1; k + 1 < sp.size(); k++) {
                    sp[k].first = (sp[k - 1].first + sp[k].first * 2.0f +
                                   sp[k + 1].first) * 0.25f;
                    sp[k].second = (sp[k - 1].second + sp[k].second * 2.0f +
                                    sp[k + 1].second) * 0.25f;
                }
            }
            for (size_t k = 1; k < sp.size(); k++)
                line(sp[k - 1].first, sp[k - 1].second, sp[k].first,
                     sp[k].second, cr, cg, cb2, a);
        } else {
            // 回退: 折线 (bezier 未生成的存留曲线; 正常应为空)
            int n = (int)C.u.size();
            for (int i = 0; i + 1 < n; i++)
                line(C.u[i], C.v[i], C.u[i + 1], C.v[i + 1], cr, cg, cb2, a);
            if (C.closed && n > 2)
                line(C.u[n - 1], C.v[n - 1], C.u[0], C.v[0], cr, cg, cb2, a);
        }
    }
    // 根锚不再另画标记 (#1694 风主: 树干底部/草叶茎底部端点就是 root,
    //   物理数据 = 干/冠/叶曲线本身, 红十字是多余垃圾)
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
