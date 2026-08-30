// ============================================================================
// sway_recog_gpu.cpp 鈥?#1694 v10 鏍戞灄/鑽夊湴鐗╃悊鏁版嵁璇嗗埆 (绾?GPU Compute Shader)
//
// CPU 鑱岃矗 (IO, 涓嶅弬涓庤瘑鍒畻娉?: 鍥剧墖涓嬮噰鏍蜂笂浼?/ mask 涓婁紶 / CS 璋冨害 /
//   缁撴灉鍥炶 / 鏁板€间竴鑷存€ф牎楠?(vision 宸ュ叿鍦ㄦ湰鐜琚鐢?鈫?鐢ㄥ彲瀹¤鐨勬暟鍊?
//   璇佹嵁鏇夸唬澶氭ā鎬佹瘮瀵? / JSON+鍙犲姞鍥惧鍑?
// 璇嗗埆绠楁硶鍏ㄩ儴鍦?res/shaders/sway/cs_recog_a.hlsl / cs_recog_b.hlsl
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
#include <map>
#include <mutex>

#ifdef _WIN32
#include <psapi.h>              // r26 鎸傛杩借釜: GetProcessMemoryInfo
#pragma comment(lib, "kernel32.lib")
#endif

// stb_image_write 瀹炵幇浣撳湪 image_save.cpp (PNG 鍙犲姞鍥惧鍑?
extern "C" int stbi_write_png(char const* filename, int w, int h, int comp,
                              const void* data, int stride_in_bytes);

namespace swayrecog {

// 鍓嶇疆澹版槑 (瀹炵幇鍦ㄦ湰鏂囦欢灏鹃儴)
void validateAndBuildLines(Result& out, const uint8_t* maskF,
                           const uint8_t* maskG, int mres,
                           const uint8_t* work = nullptr);
void buildStatsLine(Result& out);

// ============================================================================
// 甯搁噺 / cbuffer (涓?HLSL 涓ユ牸涓€鑷?
// ============================================================================
static constexpr int kMres = 256;                 // mask 鍒嗚鲸鐜?(WORK/4)
static_assert(kWorkRes == kMres * 4, "MSSCL=4");
static constexpr float kMinCells = 120.0f;        // v11 鏍戠骇闈㈢Н涓嬮檺 (鏃?00=
                                                  //  18脳18 鏍戝啝鍥? 绉嶅瓙 40px
                                                  //  NMS 鏀?24px (v11 椋庝富
                                                  //  "鏉炬爲澶氬皯") 鍚庡煙鍙樺皬,
                                                  //  120=11脳11 鏍戝啝鍥?鈥?杩滃潯
                                                  //  灏忔爲 8-20px 鍐犲鍑嗗叆,
                                                  //  纰庢福鍩?(<8px 琛屽) 鐢?
                                                  //  csPinePurge+鍒嗙被闂ㄦ嫆)
static constexpr float kCellSize = 8.0f;           // 绉嶅瓙鏍煎厓 8px (鏍肩綉128虏):
                                                   //   3脳3鏍糔MS=24px 鎶戝埗鍗婂緞,
                                                   //   鏍戠矑搴?(鏃?6px鏍?48px鎶?
                                                   //   鐩搁偦鏍戝苟鎴愬法瀹炰綋 #1694)
static constexpr float kGHiF = 7.0f, kGLoF = 6.0f;     // 妫灄 缁夸紭鍔块槇
                                                    //   (#1694 r8 椋庝富"姣忔５鏍?
                                                    //   閮借鏈夋暟鎹?: 宸﹀潯闃村奖
                                                    //   鏍戝尯缁夸紭鍔?P10=7 P50=12,
                                                    //   鏃ч棬12鎷掑崐鏁版殫鍖哄儚绱犫啋
                                                    //   闃村奖鏍戞紡妫€; 7瑕嗙洊鏆楀尯,
                                                    //   姘撮潰/宀╃煶鐢眘lotBit鎺╃爜
                                                    //   鈭х汗鐞嗛棬鎷? GLO=6<GHI
                                                    //   淇濇寔闂ㄦ帶閾捐嚜娲?
static constexpr float kGHiG = 16.0f, kGLoG = 10.0f;   // 鑽夊湴 缁夸紭鍔块槇
static constexpr float kChainMinRows = 8.0f;       // 閾炬渶鐭鏁?(r27: 12鈫?
                                                   //   鐭崏涓?10-14 琛屽彾鐗?
                                                   //   鍏ㄨ鐭嫆 (1061/2963),
                                                   //   8=瑕嗙洊鐭崏, 浠嶆嫆 1-4px
                                                   //   纰庢福)
static constexpr float kChainStep = 3.0f;
static constexpr float kContourMaxSide = 500.0f;  // 鏍戝啝杞粨鍗曚晶鏈€澶氳鐐?
static constexpr float kTrunkStep = 4.0f;         // 鏍戝共绾胯閲囨牱姝ラ暱
static constexpr float kWillowMaxHW = 20.0f;      // 鏌虫灊鏈€澶у钩鍧囧崐瀹?宸ヤ綔px)
static constexpr float kAmpMinQ = 3.0f;   // 绾圭悊骞呭€奸棬闄愬簳(閲忓寲amp/2): amp鈮?
                                          // +浜害鑷€傚簲 lum*0.07 (slotBit);
                                          // 鏆楁灄(40)鈫? 骞虫粦姘?鈮?)浠嶆嫆
static constexpr int kMaxCand = 32768;            // 鍊欓€変笂闄?(涓?hlsl MAXCAND 涓€鑷?
static constexpr float kGeoLam = 1.5f;   // r27 娴嬪湴 位L: 璺ㄦ殫缂?-2px |螖lum|
                                         //  40-80 鈫?浠ｄ环60-120, 鍐犲唴娓愬彉
                                         //  2.5/px脳20px=50 鈥?缂濇垚澧? 娴佸煙=鍗曟牚
static constexpr float kPineThresh = 0.38f;  // r29i: 妫灄妲?鏉炬爲涓撶敤 (#8180
                                             //  鍙嚭涓夎褰㈠啝) 鈫?闂ㄩ檺鏀惧鎵?
                                             //  鍏ㄥ乏鍧″崟鏍? 瀹炴祴 0.46 鍙
                                             //  鍑?14 妫?鈥?澶ф澗 W鈮?5 鍝嶅簲
                                             //  鈮?.38-0.45 (瀵嗘灄 cover 骞冲彴
                                             //  0.3+灞傜悊) 琚嫆 鈫?0.38/瀵嗘灄
                                             //  灏忓啝骞冲彴 0.31; 閫氱敤閫氶亾宸茬,
                                             //  鍋囦笁瑙掍唬浠?澶氫竴妫典笁瑙掑舰, 涓?
                                             //  鍐嶄骇鐢熼敮榻垮瀮鍦?

struct CBRecog {
    float r0[4];   // imgW imgH mres 0
    float r1[4];   // slot gHi gLo meanL
    float r2[4];   // lumHi lumLo minCells cellSize
    float r3[4];   // candN seedN fillCnt jfaStep(搴熷純)
    float r4[4];   // chainMinRows chainStep contourMaxSide trunkStep
    float r5[4];   // willowMaxHW fillVal fillOff ampQ闂ㄩ檺
    float r6[4];   // x=娴嬪湴LAM yzw=淇濈暀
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

// A 鏂囦欢鏍哥储寮?(r27: csJFA鈫掓祴鍦? r27b +鏉炬爲涓夎閫氶亾 4 鏍? v12j +宸ㄦ爲骞叉壂鎻?
enum CsA {
    A_Features = 0, A_SlotStats, A_Seeds, A_SeedCompact, A_SeedLabel,
    A_GeoInit, A_GeoStep, A_Aggregate, A_RowSpans, A_ConeMatch,
    A_ConePick, A_PineFromSeed, A_PineCompact, A_SeedFilter,
    A_Fill1, A_Fill2, A_Fill3, A_Fill5, A_Fill6, A_Fill7, A_TrunkScan,
    A_Count
};
// B 鏂囦欢鏍哥储寮?(#1694 r25: 琛屽煙娓哥▼ + GPU 鍙跺皷鎻愬彇; r27b +鏉炬爲 2 鏍?
//   r27d +csCrownRay 寰勫悜璐村儚绱犲啝杞粨 鈥?鏇夸唬琛宻pan闃舵鍖呯粶)
enum CsB {
    B_Classify = 0, B_Contour, B_RunCount, B_RowPrefix, B_RunEmit, B_Stitch,
    B_ChainEmit, B_Tips, B_PinePurge, B_PineEmit, B_CrownRay,
    B_Count
};

// ============================================================================
// GPU 璧勬簮 (鎯版€у垱寤? per-device)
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
    ID3D11Texture2D* texCost[2] = {};     // r27: 娴嬪湴浠ｄ环鍦?(float bits)
    ID3D11ShaderResourceView* srvCost[2] = {};
    ID3D11UnorderedAccessView* uavCost[2] = {};
    ID3D11Texture2D* texResp = nullptr;   // r27b: 鏉炬爲涓夎鍝嶅簲 (resp, W)
    ID3D11ShaderResourceView* srvResp = nullptr;
    ID3D11UnorderedAccessView* uavResp = nullptr;
    ID3D11Buffer* stResp = nullptr;       // 鍝嶅簲鍥炶 staging (璇婃柇)
    ID3D11Buffer* bPine = nullptr;        // r27b: 鏉炬爲琛?(鍊欓€?绱у噾鍙屾)
    ID3D11UnorderedAccessView* uavPine = nullptr;
    ID3D11Buffer* bPCell = nullptr;       // 64脳64 16px 鏍煎啝鍐?
    ID3D11UnorderedAccessView* uavPCell = nullptr;
    ID3D11Buffer* bPineSlot = nullptr;    // 鏉炬爲鈫掑疄浣撴Ы浣嶆槧灏?
    ID3D11UnorderedAccessView* uavPineSlot = nullptr;
    ID3D11Texture2D* texMaskF = nullptr;
    ID3D11ShaderResourceView* srvMaskF = nullptr;
    ID3D11Texture2D* texMaskG = nullptr;
    ID3D11ShaderResourceView* srvMaskG = nullptr;
    ID3D11Texture2D* stLabel = nullptr;   // staging: JFA 鏍囩 dump (璇婃柇)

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
    ID3D11Buffer* stRun = nullptr;                   // staging: 娈佃〃鍥炶 (璇婃柇)
    ID3D11Buffer* bRunPrev = nullptr; ID3D11UnorderedAccessView* uRunPrev = nullptr;
    ID3D11ShaderResourceView* srvRunPrev = nullptr;
    ID3D11Buffer* stRunPrev = nullptr;              // staging: 鐖惰〃鍥炶 (璇婃柇)
    ID3D11Buffer* bTips = nullptr;                  // 鍙跺皷娈电储寮?(csTips 鎻愬彇)
    ID3D11UnorderedAccessView* uavTips = nullptr;
    ID3D11ShaderResourceView* srvTips = nullptr;
    ID3D11Buffer* bChildCnt = nullptr;              // r25: 娈靛瓙璁℃暟 (csStitch)
    ID3D11UnorderedAccessView* uavChildCnt = nullptr;
    ID3D11ShaderResourceView* srvChildCnt = nullptr;
    // staging (鍥炶)
    ID3D11Buffer* stMisc = nullptr;  ID3D11Buffer* stEnt = nullptr;
    ID3D11Buffer* stCHdr = nullptr;  ID3D11Buffer* stCPt = nullptr;
    ID3D11Buffer* stRowOff = nullptr;
    ID3D11Buffer* cb = nullptr;

    ID3D11ComputeShader* csA[A_Count] = {};   // A: 8涓绘牳+2娴嬪湴+5fill
    ID3D11ComputeShader* csB[B_Count] = {};   // B: 鍒嗗瀷/杞粨/娓哥▼/鍓嶇紑/娈?閾?鑴?
    unsigned gen = (unsigned)-1;

    void release() {
        // 鏄惧紡閫愰」閲婃斁 (娣峰悎绫诲瀷鏁扮粍鏃犳硶缁熶竴 auto 閬嶅巻)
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
static std::string s_diagLabelPath;   // 璇婃柇: JFA 鏍囩鍩熷浘 dump 璺緞

void setDiagLabelPath(const char* path) {
    s_diagLabelPath = path ? path : "";
}

// ============================================================================
// 鍒涘缓杈呭姪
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
    // UAV 缁戝畾瑕佹眰 buffer 鍒涘缓鏃跺甫 UNORDERED_ACCESS 鏍囧織 (鍚﹀垯 CreateUAV 澶辫触)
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
// CS 缂栬瘧 (甯︾鐩樼紦瀛? dx11CompileShader 鍐呭瀵诲潃)
// ============================================================================
struct CsEntry { const char* name; };
static const CsEntry kEntriesA[] = {
    "csFeatures", "csSlotStats", "csSeeds", "csSeedCompact", "csSeedLabel",
    "csGeoInit", "csGeoStep", "csAggregate", "csRowSpans", "csConeMatch",
    "csConePick", "csPineFromSeed", "csPineCompact", "csSeedFilter",
    "csFill1", "csFill2", "csFill3", "csFill5", "csFill6", "csFill7",
    "csTrunkScan",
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
        printf("[璇嗗埆#1694] shaderMgr婧愮爜缂哄け: A=%p B=%p\n", (const void*)srcA,
               (const void*)srcB);
        return -1;
    }
    int ok = 0;
    int idx = 0;
    for (const auto& e : kEntriesA) {
        ID3DBlob* blob = nullptr;
        bool compiled = dx11CompileShader(srcA, e.name, "cs_5_0", &blob) && blob;
        if (!compiled) {
            printf("[璇嗗埆#1694] CS缂栬瘧澶辫触: A/%s\n", e.name);
            return -1;
        }
        if (SUCCEEDED(dev->CreateComputeShader(blob->GetBufferPointer(),
                                               blob->GetBufferSize(), nullptr,
                                               &s_gpu.csA[idx++])))
            ++ok;
        else
            printf("[璇嗗埆#1694] CreateComputeShader澶辫触: A/%s\n", e.name);
        blob->Release();
    }
    idx = 0;
    for (const auto& e : kEntriesB) {
        ID3DBlob* blob = nullptr;
        bool compiled = dx11CompileShader(srcB, e.name, "cs_5_0", &blob) && blob;
        if (!compiled) {
            printf("[璇嗗埆#1694] CS缂栬瘧澶辫触: B/%s\n", e.name);
            return -1;
        }
        if (SUCCEEDED(dev->CreateComputeShader(blob->GetBufferPointer(),
                                               blob->GetBufferSize(), nullptr,
                                               &s_gpu.csB[idx++])))
            ++ok;
        else
            printf("[璇嗗埆#1694] CreateComputeShader澶辫触: B/%s\n", e.name);
        blob->Release();
    }
    if (ok <= 0) printf("[璇嗗埆#1694] compileAll ok=%d\n", ok);
    return ok;
}

static bool ensureDevice(ID3D11Device* dev) {
    if (s_gpu.dev == dev && s_gpu.csA[0] &&
        s_gpu.gen == shaderMgr::version())
        return true;
    s_gpu.release();
    s_gpu.dev = dev;
    // 澶辫触瀹氫綅: 璧勬簮鍒涘缓澶辫触鎵撳嵃琛屽彿+璁惧绉婚櫎鍘熷洜 (TDR瀹氫綅)
    auto tryStep = [](bool ok, int line) {
        if (!ok) {
            HRESULT rm = s_gpu.dev ? s_gpu.dev->GetDeviceRemovedReason()
                                   : E_POINTER;
            printf("[璇嗗埆#1694] 璧勬簮/CS鍒涘缓澶辫触 @ensureDevice line %d "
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
    for (int i = 0; i < 2; i++)               // r27: 娴嬪湴浠ｄ环鍦?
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
    if (!tryStep(mkStructured(dev, 2560 * 2, 16, &s_gpu.bPine, &s_gpu.uavPine,
                              nullptr, nullptr),
                 __LINE__))
        return false;
    if (!tryStep(mkStructured(dev, 64 * 64, 4, &s_gpu.bPCell,
                              &s_gpu.uavPCell, nullptr, nullptr),
                 __LINE__))
        return false;
    if (!tryStep(mkStructured(dev, 2560, 4, &s_gpu.bPineSlot,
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
    {   // staging: JFA 鏍囩鍩?dump (璇婃柇, 鍒涘缓澶辫触浠呭叧闂瘖鏂笉鑷村懡)
        D3D11_TEXTURE2D_DESC sd = {};
        sd.Width = kWorkRes; sd.Height = kWorkRes;
        sd.MipLevels = 1; sd.ArraySize = 1;
        sd.Format = DXGI_FORMAT_R32_UINT; sd.SampleDesc.Count = 1;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        dev->CreateTexture2D(&sd, nullptr, &s_gpu.stLabel);
    }
    // buffers: misc/cand/cell/statsE/spans/ent/chdr/cpt/rowcnt/rowoff/run
    // v16: misc 32→40 — [32]=同根副本剔 计数 (B期 [16..19][24][26..31] 均占用)
    if (!tryStep(mkStructured(dev, 32, 4, &s_gpu.bMisc, &s_gpu.uMisc, nullptr,
                              &s_gpu.stMisc),
                 __LINE__))
        return false;
    // 鍊欓€?绉嶅瓙鍏辩紦鍐? [0,MAXCAND)=鍊欓€?[MAXCAND,2*MAXCAND)=绉嶅瓙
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
                              &s_gpu.srvTips, nullptr),   // r25: 鍙跺皷绱㈠紩
                 __LINE__))
        return false;
    // r25: 娈靛瓙璁℃暟缂撳啿 (csStitch 鍘熷瓙绱 鈫?csTips 璇? 涓撶敤缂撳啿閬垮紑鑰?
    //   NVIDIA 椹卞姩瀵?uint4 鍒嗛噺鍘熷瓙鐨勫け鏁堝巻鍙?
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
// 璋冨害杈呭姪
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
// staging 鍥炶 (闃诲; 鍏ㄩ噺鎷疯礉鍚庡彇鍓?bytes 瀛楄妭)
static bool readStaging(ID3D11DeviceContext* ctx, ID3D11Buffer* staging,
                        void* dst, size_t bytes) {
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m))) return false;
    memcpy(dst, m.pData, bytes);
    ctx->Unmap(staging, 0);
    return true;
}

// ============================================================================
// 鍥剧墖涓嬮噰鏍?(IO: pw脳ph RGBA 鈫?1024虏 RGBA, box filter)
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
// 璇嗗埆涓诲叆鍙?
// ============================================================================
bool recognize(ID3D11Device* dev, ID3D11DeviceContext* ctx,
               const uint8_t* px, int pw, int ph,
               const uint8_t* maskF, const uint8_t* maskG, int mres,
               Result& out) {
    out = Result{};
    if (!dev || !ctx || !px || pw < 16 || ph < 16) return false;
    if (mres != kMres) {
        dbgPrint("[璇嗗埆#1694] mask鍒嗚鲸鐜囧繀椤?%d (got %d)\n", kMres, mres);
        return false;
    }
    if (!ensureDevice(dev)) {
        dbgPrint("[璇嗗埆#1694] GPU璧勬簮/CS缂栬瘧澶辫触\n");
        return false;
    }
    // r26 鎸傛瀹氫綅杩借釜 (FCC_RECOG_TRACE=1 寮€鍚? fflush 淇?kill 鍚庡彲瑙?
    const double tTrace0 = platformGetTime();
    static const bool s_trace =
        [] { char b[8] = {}; return !!GetEnvironmentVariableA(
                                       "FCC_RECOG_TRACE", b, sizeof(b)) &&
                                 b[0] == '1'; }();
    auto trace = [&](const char* tag) {
        if (!s_trace) return;
        PROCESS_MEMORY_COUNTERS pm = { sizeof(pm) };
        GetProcessMemoryInfo(GetCurrentProcess(), &pm, sizeof(pm));
        printf("[璇嗗埆R26] %s ws=%.0fMB t=%.1fms\n", tag,
               pm.WorkingSetSize / (1024.0 * 1024.0),
               (platformGetTime() - tTrace0) * 1000.0);
        fflush(stdout);
    };

    const double t0 = tTrace0;
    // 鈹€鈹€ 涓婁紶 (IO) 鈹€鈹€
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
        // FCC_MASK_DUMP=1: 杈撳叆 mask 鍙鍖?(temp\mask_forest.png / _grass)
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

    // 鈹€鈹€ 娓呴浂: misc=0(鍏?2椤? r25淇: 鏃?z16[16] 鍙竻鍗? [16..31]璇婃柇/
    //        tip璁℃暟鑴忚), cell=0, statsE=0, spanMin=0xFFFFFFFF, spanMax=0 鈹€鈹€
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
    cbBase.r6[0] = kGeoLam;       // r27: 娴嬪湴浜害宸唬浠锋潈閲?(璺ㄦ殫缂濋珮澧?
    cbBase.r6[1] = kPineThresh;   // r27d: 鏉炬爲涓夎鍝嶅簲闂ㄩ檺 (csConePick)
    setCB(ctx, [&] { CBRecog c = cbBase; c.r3[2] = 128 * 128; c.r5[1] = 0; return c; }());
    runCS(ctx, s_gpu.csA[A_Fill3], (128 * 128 + 255) / 256, 1, 1, {}, { {3, s_gpu.uCell} });
    setCB(ctx, [&] { CBRecog c = cbBase; c.r3[2] = 2048 * 10; c.r5[1] = 0; return c; }());
    runCS(ctx, s_gpu.csA[A_Fill5], (2048 * 10 + 255) / 256, 1, 1, {}, { {5, s_gpu.uStatsE} });
    setCB(ctx, [&] { CBRecog c = cbBase; c.r3[2] = 2048 * kWorkRes; c.r5[1] = 0xFFFFFFFF; return c; }());
    runCS(ctx, s_gpu.csA[A_Fill6], (2048 * kWorkRes + 255) / 256, 1, 1, {}, { {6, s_gpu.uSpMin} });
    setCB(ctx, [&] { CBRecog c = cbBase; c.r3[2] = 2048 * kWorkRes; c.r5[1] = 0; return c; }());
    runCS(ctx, s_gpu.csA[A_Fill7], (2048 * kWorkRes + 255) / 256, 1, 1, {}, { {7, s_gpu.uSpMax} });

    // 鈹€鈹€ 鐗瑰緛绾圭悊 鈹€鈹€
    setCB(ctx, cbBase);
    runCS(ctx, s_gpu.csA[A_Features], kWorkRes / 8, kWorkRes / 8, 1,
          { {0, s_gpu.srvImage}, {1, s_gpu.srvMaskF}, {2, s_gpu.srvMaskG} },
          { {0, s_gpu.uavFeat} });
    trace("features");
    // FCC_FEAT_DUMP=1: slotBit 浣嶅浘 (缁?forest鍙俊 钃?grass鍙俊, 瀹¤鐗瑰緛闂?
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
                    // 绾㈠彔鍔犵豢浼樺娍寮哄害 (璇婃柇寮虹豢鍖?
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
    // FCC_FEAT_DUMP=2: ampQ 绾圭悊骞呭€煎浘 (瀹¤鏆楁灄/姘撮潰绾圭悊鍙垎鎬?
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
                    // R=ampQ脳8 G=缁夸紭鍔棵? B=浜害 (鏆楀缁跨汗鐞嗘槸鍚﹀彲杈?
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
    // FCC_FEAT_DUMP=3: slotBit 瀹屾暣澶嶇畻 (mask鈭х汗鐞嗛棬鈭ф琚害, 鍚眮鍏嶈矾寰?鈥?
    //   涓?HLSL csFeatures/csSlotStats 閫昏緫閫愯涓€鑷? 瀹¤鏆楁灄/姘撮潰杩囬棬鎯呭喌)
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
                    // R=forest鍙俊 G=缁夸紭鍔?B=grass鍙俊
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
    // 鈹€鈹€ 姣忔Ы: 缁熻鈫掔瀛愨啋compact鈫掓澗鏍戦€氶亾鈫掓祴鍦扳啋鑱氬悎鈫掕璺ㄥ害鈫掑垎鍨嬧啋杞粨鈫掗摼 鈹€鈹€
    for (int slot = 0; slot < 2; slot++) {
        const bool isForest = slot == 0;
        CBRecog cb = cbBase;
        cb.r1[0] = (float)slot;
        cb.r1[1] = isForest ? kGHiF : kGHiG;
        cb.r1[2] = isForest ? kGLoF : kGLoG;
        setCB(ctx, cb);
        runCS(ctx, s_gpu.csA[A_SlotStats], kWorkRes / 8, kWorkRes / 8, 1,
              { {3, s_gpu.srvFeat} }, { {1, s_gpu.uMisc} });
        // 鍥炶妲界粺璁?鈫?meanL (鍙楀厜鍒ゆ嵁鍩哄噯)
        uint32_t misc[16] = {};
        ctx->CopyResource(s_gpu.stMisc, s_gpu.bMisc);
        readStaging(ctx, s_gpu.stMisc, misc, sizeof(misc));
        const uint32_t sumL = isForest ? misc[0] : misc[2];
        const uint32_t cntL = isForest ? misc[1] : misc[3];
        const float meanL = cntL ? (float)sumL / (float)cntL : 96.0f;
        cb.r1[3] = meanL;
        cb.r2[0] = meanL + 2.0f;    // lumHi (鍙楀厜绉嶅瓙)
        cb.r2[1] = meanL - 6.0f;    // lumLo (鐢熼暱涓嬮檺)
        // misc 妲芥澶嶇敤娓呴浂: 鍙竻 [6]cand [7]seed (ptCnt[4]/hdrCnt[5] 鍏ㄥ眬绱!)
        setCB(ctx, [&] {
            CBRecog c = cb; c.r3[2] = 2; c.r5[1] = 0; c.r5[2] = 6; return c;
        }());
        runCS(ctx, s_gpu.csA[A_Fill1], 1, 1, 1, {}, { {1, s_gpu.uMisc} });
        // 绉嶅瓙: 娓呮牸鍏冩牸 鈫?灞€閮ㄦ瀬澶у€欓€?
        setCB(ctx, [&] { CBRecog c = cb; c.r3[2] = 128 * 128; c.r5[1] = 0; return c; }());
        runCS(ctx, s_gpu.csA[A_Fill3], (128 * 128 + 255) / 256, 1, 1, {}, { {3, s_gpu.uCell} });
        setCB(ctx, cb);
        runCS(ctx, s_gpu.csA[A_Seeds], kWorkRes / 8, kWorkRes / 8, 1,
              { {3, s_gpu.srvFeat} },
              { {1, s_gpu.uMisc}, {2, s_gpu.uCand}, {3, s_gpu.uCell} });
        ctx->CopyResource(s_gpu.stMisc, s_gpu.bMisc);
        readStaging(ctx, s_gpu.stMisc, misc, sizeof(misc));
        const uint32_t candN = misc[6];
        // misc 娓呴浂 [6][7] 鈫?绱у噾绉嶅瓙 (ptCnt/hdrCnt 璺ㄦЫ绱, 鍕挎竻!)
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

        // 鈹€鈹€ r27b 鏉炬爲閫氶亾 (妫灄妲? 鍏?GPU CS): 涓夎妯℃澘鍖归厤鈫扤MS鈫掔瀛愭墦娲?
        //    鈫?鏉炬爲瀹炰綋/鏇茬嚎鐢?B 鏈?csPineEmit 鏋勯€?(Classify 鍚庤皟搴?銆?鈹€鈹€
        if (slot == 0 && seedN > 0) {
            // 娓?[8]pineCand [9]pineN + [27]婧㈠嚭妲藉垎閰嶅櫒=1024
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
            // 鍖归厤(7灏哄害鍗曢亶) 鈫?鏋佸ぇ鍊欓€?鈫?鏍煎啝鍐?鈫?鏍糔MS绱у噾 鈫?绉嶅瓙鎵撴礊
            runCS(ctx, s_gpu.csA[A_ConeMatch], kWorkRes / 8, kWorkRes / 8, 1,
                  { {3, s_gpu.srvFeat} }, { {6, s_gpu.uavResp} });
            // csConePick 鍓嶆竻 uCell (鏉炬爲鏍煎啝鍐?128虏 澶嶇敤绉嶅瓙鏍肩綉)
            setCB(ctx, [&] {
                CBRecog c = cb; c.r3[2] = 128 * 128; c.r5[1] = 0;
                return c;
            }());
            runCS(ctx, s_gpu.csA[A_Fill3], (128 * 128 + 255) / 256, 1, 1, {},
                  { {3, s_gpu.uCell} });
            setCB(ctx, cb);
            // r29i #8180: 绉嶅瓙椹卞姩鏉炬爲鍊欓€?(鏇夸唬 csConePick 3脳3 灞€閮ㄦ瀬澶?鈥?
            //   瀵嗘灄鍝嶅簲骞冲彴涓€鑳滆€呭彧浜?14-16 妫?; 姣忓彈鍏夌瀛?鈫?鍝嶅簲鍥惧彇
            //   鏈€浣冲昂搴?鈫?鍊欓€?(鍐?uCell 鏍煎啝鍐? csPineCompact 鏃犳敼鍔ㄦ秷璐?
            // v14: 种子通道恢复为候选源 (顶尖通道试验退回诊断态 — rowWAt
            //   盲区未明前数量劣化 194→15)。Compact 已加尺度域守卫: 三角
            //   W/H ≤ 匹配尺度 ~1.3×/2×, 树团级巨三角被尺寸封顶 (复审主诉)
            runCS(ctx, s_gpu.csA[A_PineFromSeed], 1024 / 64 + 1, 1, 1,
                  { {5, s_gpu.srvResp} },
                  { {1, s_gpu.uMisc}, {2, s_gpu.uCand}, {3, s_gpu.uCell},
                    {7, s_gpu.uavPine} });
            // r27d 淇: csPineCompact 姝ゅ墠浠庢湭琚皟搴?鈫?uMisc[9](pineN) 鎭?0
            //   鈫?鏉炬爲閫氶亾鍏ㄦ (鎵撴礊/鍓旈櫎/涓夎鍐犲叏涓嶇敓鏁? 鏃ュ織 pineN=0 瀹炰綋=0),
            //   瀵嗘灄鏉炬爲鍏ㄨ蛋閫氱敤娴佸煙璺緞 鈫?闃舵鍖呯粶鍐犲瀮鍦?(#8150 鏍瑰洜)銆?
            //   缁戝畾: u1=misc u3=鏍煎啝鍐?cell) u7=鏉炬爲琛?(涓?csPineCompact 涓€鑷?
            //   v11: +t3 srvFeat (琛屽鍓栭潰绮句慨璇?vegBit)
            //   v12d: +t5 srvResp (鍝嶅簲宄颁笂婧?鈥?鏍戝皷/鐪熷疄灏哄害)
            runCS(ctx, s_gpu.csA[A_PineCompact], 2560 / 64 + 1, 1, 1,
                  { {3, s_gpu.srvFeat}, {5, s_gpu.srvResp} },
                  { {1, s_gpu.uMisc}, {3, s_gpu.uCell},
                    {7, s_gpu.uavPine} });
            // v12j: 宸ㄦ爲骞叉壂鎻忛€氶亾 (婀栧哺宸ㄦ潐楂?400-600 宸ヤ綔px 鍝嶅簲璺嚎
            //   缁撴瀯鎬ф紡閰? 鏍戝共=鐢ㄦ埛瑕佹眰鍖归厤鐨勫叧閿壒寰?銆傝拷鍔?uPine 灏?
            //   娈?(P.z=W|(H<<8) 鍚?compact), 椤诲湪 SeedFilter 鍓嶈皟搴?鈥?
            //   宸ㄦ爲涓夎鍐呯瀛愬悓鏍锋墦娲炪€傜粦瀹? t3 feat + u1 misc + u3
            //   pineSlot (hlsl 澹版槑 u3, 鍒楃粍鐙崰) + u7 pine
            runCS(ctx, s_gpu.csA[A_TrunkScan], 256, 1, 1,
                  { {3, s_gpu.srvFeat} },
                  { {1, s_gpu.uMisc}, {3, s_gpu.uavPineSlot},
                    {7, s_gpu.uavPine} });
            {   // v12k 璇婃柇: 骞叉鍛戒腑鏁?/ pineN
                uint32_t misc2[32] = {};
                ctx->CopyResource(s_gpu.stMisc, s_gpu.bMisc);
                readStaging(ctx, s_gpu.stMisc, misc2, sizeof(misc2));
                printf("[识别#1694] trunkScan: hit=%u pass=%u pineN=%u v14a aResp=%u apex=%u | in=%u out=%u 非冠=%u 尺寸拒=%u NMS拒=%u\n",
                       misc2[25], misc2[23], misc2[9], misc2[22], misc2[24],
                       misc2[8], misc2[9], misc2[18], misc2[19], misc2[26]);
                fflush(stdout);
            }
            runCS(ctx, s_gpu.csA[A_SeedFilter], seedN / 64 + 1, 1, 1,
                  {}, { {1, s_gpu.uMisc}, {2, s_gpu.uCand},
                        {7, s_gpu.uavPine}, {3, s_gpu.uavPineSlot} });
        }
        // r27 娴嬪湴鍒嗗壊: 绉嶅瓙钀戒綅 鈫?init 鈫?K 娆℃澗寮涜凯浠?(鏇夸唬 JFA 绛夎窛
        //   Voronoi 鈥?瀵嗘灄缃戞牸鍨冨溇鏍瑰洜)銆傝竟鐣?浜害鏆楃紳(娴嬪湴楂樺), 娴佸煙=鍗曟牚銆?
        static constexpr int kGeoIters = 160;   // 浼犳挱鍗婂緞 160宸ヤ綔px (鏍戝啝灏哄害
                                                //   10-30px, 杩滃尯鐣欑┖涓嶅綊灞?
        const UINT z[4] = {};
        ctx->ClearUnorderedAccessViewUint(s_gpu.uavLabel[0], z);
        ctx->ClearUnorderedAccessViewUint(s_gpu.uavLabel[1], z);
        ctx->ClearUnorderedAccessViewUint(s_gpu.uavCost[0], z);
        ctx->ClearUnorderedAccessViewUint(s_gpu.uavCost[1], z);
        int finalLabel = 0;
        if (seedN > 0) {
            runCS(ctx, s_gpu.csA[A_SeedLabel], seedN / 64 + 1, 1, 1,
                  {}, { {2, s_gpu.uCand}, {4, s_gpu.uavLabel[0]} });
            // init: 璇?label[0](绉嶅瓙) 鈫?鍐?label[1] + cost[0]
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
            // 璇婃柇: 娴嬪湴鏍囩鍩熻皟鑹叉澘 dump (slot0, 瀹¤娴佸煙褰㈡€?
            //   FCC_GEO_DUMP=1 寮€鍚?(fb-test 涔熺敓鏁? 鐢熸垚 temp\geo_label.png)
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

        // 鍒嗗瀷+鏍戝共鏇茬嚎 + 鏍戝啝灏侀棴鏇茬嚎 (绠＄嚎B; 妲?渚濊禆妲?瀹炰綋宸插啓 鈫?椤哄簭淇濊瘉)
        runCS(ctx, s_gpu.csB[B_Classify], kMaxEntitiesSlot / 64, 1, 1,
              { {3, s_gpu.srvFeat}, {6, s_gpu.srvSpMin}, {7, s_gpu.srvSpMax},
                {8, s_gpu.srvStatsE} },
              { {0, s_gpu.uMisc}, {1, s_gpu.uEnt}, {2, s_gpu.uCHdr},
                {3, s_gpu.uCPt} });
        // r27b: 鏉炬爲纰庡潡鍓旈櫎 (Contour 涔嬪墠 鈥?keep=0 瀹炰綋鐨勮疆寤撲笉鍐嶅彂鍑?
        if (slot == 0) {
            runCS(ctx, s_gpu.csB[B_PinePurge], kMaxEntitiesSlot / 64, 1, 1,
                  {}, { {0, s_gpu.uMisc}, {1, s_gpu.uEnt},
                        {4, s_gpu.uavPine} });
        }
        // r27d: 鏍戝啝灏侀棴鏇茬嚎 = csCrownRay 寰勫悜璐村儚绱犺疆寤?(鏇夸唬琛宻pan闃舵
        //   鍖呯粶 B_Contour 鈥?闃舵=min/max琛屽寘缁? 鏂滄潯甯︽祦鍩熺殑鍐犺鐩栨按闈?
        //   鏍戦棿澶х┖闅? fb 瀹¤鎵撳洖)銆備粎妫灄妲?(鑽夋棤鍐? 鑽夌墿鐞?鑽夊彾閾?銆?
        //   鑷瀛愬皠绾挎杩涙湰瀹炰綋鏍囩鍩?鈫?椤剁偣 100% 鍦ㄥ疄浣撳儚绱犻泦鍐呫€?
        if (slot == 0) {
            runCS(ctx, s_gpu.csB[B_CrownRay], kMaxEntitiesSlot / 64 + 1, 1, 1,
                  { {3, s_gpu.srvFeat}, {12, s_gpu.srvEnt},
                    {15, s_gpu.srvLabel[finalLabel]} },
                  { {0, s_gpu.uMisc}, {2, s_gpu.uCHdr}, {3, s_gpu.uCPt},
                    {6, s_gpu.uCand} });
        }
        // r27b: 鏉炬爲瀹炰綋/涓夎鍐?骞?(瑕嗙洊琚墧绌烘Ы keep=0)
        //   v12: +t5 srvMaskF (PineEmit 妗嗗唴搴曟敹缂?
        if (slot == 0) {
            runCS(ctx, s_gpu.csB[B_PineEmit], 512 / 64 + 1, 1, 1,
                  { {3, s_gpu.srvFeat}, {5, s_gpu.srvMaskF} },
                  { {0, s_gpu.uMisc}, {1, s_gpu.uEnt}, {2, s_gpu.uCHdr},
                    {3, s_gpu.uCPt}, {4, s_gpu.uavPine},
                    {5, s_gpu.uavPineSlot} });
        }
        // 鑽夊彾 (#1694 r13): 琛屽煙娓哥▼鎷嗗垎 鈫?鍓嶇紑鍜?鈫?娈佃〃 鈫?鐖跺瓙缃?鈫?
        // 瀛愯鏁?鈫?鍙跺皷鍥炴函鏇茬嚎銆?
        // r27: 浠呰崏妲芥墽琛?鈥?妫灄妲借窇鑽夊彾閾炬妸鏍戝啝浜剨绾圭悊褰?鑽夊彾" (瀹炴祴
        //   鍙跺皷F=4814) 杈撳嚭鏁板崈鏉￠粍甯︽洸绾胯鐩栨爲鍐犲尯, 鐩存帴杩濆弽楠屾敹
        //   "姣忔５鏍?1榛勫共+1缁垮啝闂悎" (鏍戞灄鐗╃悊鏁版嵁鏃犺崏鍙?銆傛爲鏋濈骇缁嗚妭
        //   灞炲瀭鏌?kind2 (鏈惎鐢?, 瀵嗘灄鏍戝啝绾圭悊鏄啝鍐呮槑鏆椾笉鏄崏鍙躲€?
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
        if (slot == 1) {                       // r27: 鑽夊彾閾句粎鑽夋Ы
        // 娈佃〃 (姣?RUN 涓€绾跨▼; rowOff 璧?SRV)
        runCS(ctx, s_gpu.csB[B_RunEmit], runN / 64 + 1, 1, 1,
              { {3, s_gpu.srvFeat}, {11, s_gpu.srvRowOff} },
              { {6, s_gpu.uRun} });
        // 鐖跺瓙缃?(鍞竴鐖?鈫?uRunPrev; 娈佃〃缁?UAV 鑷, bRun 涓嶇粦 SRV)
        // r25: 瀛愯鏁板悓姝?GPU 骞惰 鈥?uAux(妲?)=uChildCnt, csStitch 鍘熷瓙绱
        ctx->ClearUnorderedAccessViewUint(s_gpu.uavChildCnt, z);
        setCB(ctx, [&] {
            CBRecog c = cb;
            c.r3[2] = 1;                        // 娓?uMisc[26..26]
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
        // 鍙跺皷鎻愬彇 (GPU 骞惰绱у噾, 璁℃暟鍏?uMisc[26]; #8112 绾?GPU)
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
            // v16: 全量发出草叶链 (每尖一条), 根游程ID随曲线头导出 —
            //   CPU 侧按同根分组做方向聚类 (叶基身份→平行脊合并/发散保留)
            // 叶尖回溯曲线 (每叶尖一线程; t13=叶尖表)
            setCB(ctx, [&] { CBRecog c = cb; c.r5[2] = (float)tipN; return c; }());
            runCS(ctx, s_gpu.csB[B_ChainEmit], tipN / 64 + 1, 1, 1,
                  { {3, s_gpu.srvFeat}, {9, s_gpu.srvRun},
                    {10, s_gpu.srvRunPrev}, {11, s_gpu.srvRowOff},
                    {12, s_gpu.srvEnt}, {13, s_gpu.srvTips} },
                  { {0, s_gpu.uMisc}, {2, s_gpu.uCHdr}, {3, s_gpu.uCPt} });
            setCB(ctx, cb);
        }
        }   // end r27 slot==1 鑽夊彾閾?
        trace(slot == 0 ? "slot0-done" : "slot1-done");
        out.candCount = (int)candN;
    }
    unbindAll(ctx);
    out.msGpu = (float)(platformGetTime() - tGpu0) * 1000.0f;

    // 鈹€鈹€ 鏈€缁堝洖璇? misc(pt/hdr) 鈫?ent/chdr/cpt 鈹€鈹€
    uint32_t misc[32] = {};
    ctx->CopyResource(s_gpu.stMisc, s_gpu.bMisc);
    readStaging(ctx, s_gpu.stMisc, misc, sizeof(misc));
    const uint32_t ptCnt = misc[4] < kMaxCurvePts ? misc[4] : kMaxCurvePts;
    printf("[sway#1694] contour: maxEntArea=%u reach=%u emit=%u cutArea=%u "
           "rowSparse=%u diffuse=%u\n",
           misc[10], misc[13], misc[14], misc[11], misc[12], misc[15]);
    printf("[识别#1694] v14a 顶尖诊断: aResp=%u apex=%u\n",
           misc[22], misc[23]);
    printf("[璇嗗埆#1694] r27b 鏉炬爲: pineN=%u 瀹炰綋=%u 鍐?%u 骞?%u "
           "pineCand=%u hdrCnt=%u ptCnt=%u 棣栨琚?%u np0=%u purge鍓?%u\n",
           misc[9], misc[29], misc[30], misc[31], misc[8], misc[5], ptCnt,
           misc[20], misc[21], misc[28]);
    printf("[sway#1694] v16 chain-walk: tips F/G=%d/%d reach=%u short=%u "
           "pts=%u\n",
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

    // 鈹€鈹€ 瀹炰綋瑙ｆ瀽 鈹€鈹€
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
        printf("[璇嗗埆#1694] uEnt keep=%d (slot0 pine鍨?%d) P妲?[%s]\n",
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
    // 鈹€鈹€ 鏇茬嚎瑙ｆ瀽 鈹€鈹€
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
        // v16: ks = kind*16+species + rootRun<<8 (kindSpecies≤111 占8位,
        //   rootRun≤131071 占高17位) — 同根分组方向聚类的叶基身份
        C.kind = (ks & 255) / 16;
        C.species = (ks & 255) % 16;
        C.rootRun = (int)((unsigned)ks >> 8);
        if (C.kind == 5) {          // r27b: GPU 鏉炬爲涓夎鍐?鈥?鍑犱綍鍏堥獙褰㈢姸
            C.kind = CK_Crown;      //   (杈圭嚎鍏佽绌挎爲闂存殫缂?, 璺?mask 鏍￠獙
            C.fromCpu = true;
        }
        if (C.kind == 6) {          // r27c: GPU 鏉炬爲骞?鈥?鍐犲簳鐭珫绾挎ā鍨?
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
        // r26 瑙ｆ瀽灞傞椄闂? UV 瓒婄晫 (>1.5) = GPU 鐐规暟鎹珵浜?鎹熷潖 (瀹炴祴鍑虹幇
        //   2^18 鍊嶆暟鍧愭爣 鈫?寮ч暱閲嶉噰鏍?5.4 浜挎 鈫?鏁板崄GB鍒嗛厤鎸傛绯荤粺)銆?
        //   鏁存潯涓㈠純, 涓嶈繘鏄剧ず/鏍￠獙銆?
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
                printf("[璇嗗埆R26] 鍨冨溇鏇茬嚎涓㈠純: hdr=%u start=%d n=%d kind=%d "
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
        printf("[璇嗗埆#1694] 鏇茬嚎澶? hdr=%u ptCnt=%u 瑙ｆ瀽=%d skip(start<0)=%d "
               "skip(n<2)=%d skip(瓒婄晫)=%d skip(UV瓒婄晫)=%d\n",
               hdrCnt, ptCnt, (int)out.curves.size(), skipStart, skipN,
               skipRange, skipOob);
    trace("parsed");

    // 鈹€鈹€ 鏁板€间竴鑷存€ф牎楠?(vision 鏇夸唬) + 绾挎潯琛ㄦ瀯寤?鈹€鈹€
    {
        int k5 = 0;
        for (const auto& C : out.curves) if (C.fromCpu) k5++;
        printf("[璇嗗埆#1694] 瑙ｆ瀽鍚?fromCpu=%d curves=%d\n", k5,
               (int)out.curves.size());
    }
    validateAndBuildLines(out, maskF, maskG, kMres, work.data());
    {
        int k5 = 0, k5ok = 0;
        for (const auto& C : out.curves)
            if (C.fromCpu) { k5++; if (C.ok) k5ok++; }
        printf("[璇嗗埆#1694] 鏍￠獙鍚?fromCpu=%d ok=%d curves=%d entities=%d\n",
               k5, k5ok, (int)out.curves.size(), (int)out.entities.size());
    }
    trace("validated");
    const double t1 = platformGetTime();
    out.msTotal = (float)(t1 - t0) * 1000.0f;
    buildStatsLine(out);
    dbgPrint("[璇嗗埆#1694] GPU璇嗗埆: cand=%d 绉嶅瓙F/G=%d/%d 閾綟/G=%d/%d "
             "瀹炰綋=%d 鏇茬嚎=%d gpu=%.1fms 鎬?%.1fms | %s\n",
             out.candCount, out.seedF, out.seedG, out.chainF, out.chainG,
             (int)out.entities.size(), (int)out.curves.size(),
             out.msGpu, out.msTotal, out.statsLine.c_str());
    if (out.validationFails)
        dbgPrint("[璇嗗埆#1694] 鈿?鏍￠獙澶辫触%d鏉?\n%s", out.validationFails,
                 out.failSummary.c_str());
    return true;
}

// ============================================================================
// 鏁板€间竴鑷存€ф牎楠?(vision 绂佺敤鐜涓嬬殑鍙璁¤瘉鎹? + ps_sway 绾挎潯琛ㄦ瀯寤?
//   纭牎楠? 涓績绾跨偣鈭坢ask / 鏍戝啝灏侀棴+鍐呴儴瑕嗙洊鐜?闈㈢Н鍖归厤 / 鏍戝共鏍归敋鍚搁檮
// ============================================================================
static bool maskAt(const uint8_t* m, int mres, float u, float v) {
    if (u < 0.0f || v < 0.0f || u >= 1.0f || v >= 1.0f) return false;
    int x = (int)(u * mres), y = (int)(v * mres);
    x = (std::max)(0, (std::min)(mres - 1, x));
    y = (std::max)(0, (std::min)(mres - 1, y));
    return m[(size_t)y * mres + x] >= 128;
}
// featTex slot-bit 鍥?(TEMP瀵硅处鍥炴煡; kWorkRes虏) 鈥?璇婃柇 off 鐐圭殑 GPU 绔湡鍊?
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

// Chaikin 鍒囪骞虫粦 (鏍戝啝闃舵澶氳竟褰⑩啋鍦嗘鼎杞粨; 闂洸绾? 鍗婂鍚屾鎻掑€?
static void chaikinSmooth(Curve& C, int iter) {
    for (int it = 0; it < iter; it++) {
        size_t n = C.u.size();
        if (n < 3 || C.u.size() > 600) break;   // break鈫掍粛璧版湯灏鹃噸闂悎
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
        if (!C.closed && n >= 2) {   // 寮€鏇茬嚎淇濈暀鏈鐐?
            C.u.push_back(ou.back());
            C.v.push_back(ov.back());
            C.halfW.push_back(oh.back());
        }
    }
    // 闂洸绾? Chaikin 鎶?GPU 闂悎鍓湰鐐瑰彉涓鸿繃娓＄偣 (鏈偣鈮犻鐐? 鈫?鏄惧紡閲嶉棴鍚?
    //   (#1694: 27鏉?鏈棴鍚?鏍￠獙澶辫触鐨勬牴鍥?
    if (C.closed && !C.u.empty()) {
        C.u.push_back(C.u[0]);
        C.v.push_back(C.v[0]);
        C.halfW.push_back(C.halfW[0]);
    }
}

// 涓夋璐濆灏旀眰鍊?(B(t), t鈭圼0,1]) 鈥?overlay 缁樺埗 / bezCheck 閲囨牱鍏辩敤
static float bezEval(float p0, float p1, float p2, float p3, float t) {
    float mt = 1 - t;
    return mt * mt * mt * p0 + 3 * mt * mt * t * p1 + 3 * mt * t * t * p2 +
           t * t * t * p3;
}

// 鎶樼嚎 鈫?涓夋璐濆灏旀牱鏉?(#8104: 鐗╃悊鏁版嵁 = 璐濆灏旀洸绾? 鏇夸唬闃舵鎶樼嚎)
//   寮ч暱鍧囧寑閲嶉噰鏍?(~12宸ヤ綔px) 鈫?Chaikin 鍒囪 x2 鈫?浜屾B鏍锋潯鍗囬樁涓夋璐濆灏?
//   (C1杩炵画; 鎺у埗鐐逛笌褰綋璐村悎, 鏃犳姌绾挎劅/鏃犺繃鍐插皷瑙?銆?
//   m/mres/cx/cy: 绾挎 mask+璐ㄥ績 (鍙€? 鈥?鍑虹晫閲囨牱鐐规部璐ㄥ績鏂瑰悜浜屽垎鎷夊洖
//   绾挎鍐?("绾挎澶栨棤鐗╃悊鏁版嵁"纭繚璇? 璐ㄥ績缂虹渷鐢ㄦ洸绾跨偣鍧囧€?銆?
static void polylineToBezier(Curve& C, const uint8_t* m = nullptr, int mres = 0,
                             float cx = 0.5f, float cy = 0.5f) {
    C.bez.clear();
    size_t n = C.u.size();
    static const bool s_bTrace =
        [] { char b[8] = {}; return !!GetEnvironmentVariableA(
                                       "FCC_RECOG_TRACE", b, sizeof(b)) &&
                                 b[0] == '1'; }();
    if (s_bTrace) {
        printf("[璇嗗埆R26] B:enter n=%d closed=%d\n", (int)n,
               (int)C.closed);
        fflush(stdout);
    }
    if (n < 2) { C.ok = false; if(C.failReason.empty()) C.failReason = "鎶樼嚎鐐?2"; return; }
    if (!m || mres <= 0) {                       // 璐ㄥ績缂虹渷: 鏇茬嚎鐐瑰潎鍊?
        cx = cy = 0;
        for (size_t i = 0; i < n; i++) { cx += C.u[i]; cy += C.v[i]; }
        cx /= (float)n; cy /= (float)n;
    }
    // 鈹€鈹€ 寮ч暱鍧囧寑閲嶉噰鏍?(STEP鈮?2宸ヤ綔px) 鈹€鈹€
    const float STEP = 12.0f / (float)kWorkRes;
    float total = 0;
    for (size_t i = 0; i + 1 < n; i++)
        total += hypotf(C.u[i + 1] - C.u[i], C.v[i + 1] - C.v[i]);
    // r26 闃插尽閽冲埗: 鎶樼嚎鎬婚暱 >4 (鍏ㄥ浘4鍊? = GPU鐐规暟鎹珵浜?鎹熷潖 (瀹炴祴
    //   total=6291456 鈫?steps=5.4浜?鈫?閲嶉噰鏍峰惊鐜垎閰嶆暟鍗丟B 鎸傛绯荤粺)銆?
    //   鐩存帴娣樻卑璇ユ洸绾? 涓嶅啀閲嶉噰鏍枫€?
    if (s_bTrace && total > 2.0f) {
        float mxu = 0, mxv = 0;
        size_t mi = 0;
        for (size_t i = 0; i < n; i++) {
            if (fabsf(C.u[i]) > mxu) { mxu = fabsf(C.u[i]); mi = i; }
            if (fabsf(C.v[i]) > mxv) mxv = fabsf(C.v[i]);
        }
        printf("[璇嗗埆R26] B:GARBAGE total=%.1f n=%d kind=%d closed=%d "
               "maxu=%.4f maxv=%.4f at=%d pts=",
               total, (int)n, (int)C.kind, (int)C.closed, mxu, mxv, (int)mi);
        for (size_t i = 0; i < n && i < 16; i++)
            printf("(%.3f,%.3f)", C.u[i], C.v[i]);
        printf("\n");
        fflush(stdout);
    }
    if (total > 4.0f) {
        C.ok = false;
        if (C.failReason.empty()) C.failReason = "鎶樼嚎寮ч暱寮傚父(鐐规暟鎹崯鍧?";
        C.bez.clear();
        return;
    }
    int steps = (std::max)(C.closed ? 3 : 2,
                           (int)(total / STEP) + 1);
    if (s_bTrace) {
        printf("[璇嗗埆R26] B:resample total=%.4f steps=%d\n", total, steps);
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
    if (C.closed && ru.size() >= 2) {            // 闂悎鏈偣鍥炴 (棣栫偣鍓湰)
        ru.back() = ru.front();
        rv.back() = rv.front();
    } else if (!C.closed) {                      // 寮€鏇茬嚎: 绔偣閽充綅 (鏍?姊㈢簿纭?
        ru.front() = C.u.front();  rv.front() = C.v.front();
        ru.back() = C.u.back();    rv.back() = C.v.back();
    }
    // 鈹€鈹€ Taubin 位|渭 骞虫粦 (绛夎窛閲嶉噰鏍风偣涓? 浠呴棴鍚堝啝 鈥?寮€鏇茬嚎(骞?鍙?鏄?
    //   1-3px 绐勭粨鏋? 骞虫粦浣嶇Щ浼氭暣浣撴帹绂讳腑蹇冪嚎, #8104) 鈹€鈹€
    if (C.closed) {
        const float wl[2] = {0.5f, -0.53f};
        size_t q = ru.size();
        for (int pair = 0; pair < 1 && q >= 3; pair++)   // 1瀵?(杞婚噺鍦嗗寲)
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
    // 鈹€鈹€ Chaikin 鍒囪 x2 (閲嶉噰鏍风偣=瀵嗛泦绛夎窛鐐? 鍒囪鍚庡钩婊戣创鍚? 鈹€鈹€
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
        if (!C.closed) {                         // 寮€鏇茬嚎淇濈鐐?
            su.insert(su.begin(), ru.front());
            sv.insert(sv.begin(), rv.front());
            su.push_back(ru.back());
            sv.push_back(rv.back());
        } else {                                 // 闂悎: 鏈偣鍥炴
            su.back() = su.front();
            sv.back() = sv.front();
        }
        ru.swap(su);
        rv.swap(sv);
    }
    // 鈹€鈹€ 鍑虹晫鐐规媺鍥炵嚎妗嗗唴 (鏈€杩憃n鏍兼悳绱? #8104 纭獙鏀跺墠缃? 鈹€鈹€
    //   鏂圭幆鎵╁睍鎵炬渶杩?on 鏍? 鐐?鏍间腑蹇?鈥?浣嶇Щ鏈€灏忎笖涓庤川蹇冧綅缃棤鍏?
    //   (鏃ц川蹇冩柟鍚戞硶鍦ㄨ川蹇冭惤 mask 澶栨椂鏂瑰悜鍙嶃€佹媺鍥炲け鏁?銆?
    if (m && mres > 0) {
        for (size_t i = 0; i < ru.size(); i++) {
            if (maskAt(m, mres, ru[i], rv[i])) continue;
            int px = (int)(ru[i] * mres), py = (int)(rv[i] * mres);
            px = (std::max)(0, (std::min)(mres - 1, px));
            py = (std::max)(0, (std::min)(mres - 1, py));
            bool found = false;
            for (int rr = 0; rr <= 3 && !found; rr++)    // 鈮?鏍?(=12宸ヤ綔px)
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
    // 鈹€鈹€ 浜屾B鏍锋潯鍗囬樁 鈫?涓夋璐濆灏旀 (C1杩炵画) 鈹€鈹€
    //   B鏍锋潯娈?i: B0=mid(P[i],P[i+1]) B1=P[i+1] B2=mid(P[i+1],P[i+2])
    //   鍗囬樁: C1=B0+2/3(B1-B0) C2=B2+2/3(B1-B2)
    size_t N = ru.size();
    if (N < 3) return;                           // 杩囩煭: 鐣欑┖鎶樼嚎鍥為€€
    if (s_bTrace) {
        printf("[璇嗗埆R26] B:emit N=%d\n", (int)N);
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
        size_t M = N - 1;                        // 鍞竴鐐规暟 (鏈偣=棣栫偣鍓湰)
        for (size_t i = 0; i < M; i++) {
            size_t i1 = (i + 1) % M, i2 = (i + 2) % M;
            emitSeg((ru[i] + ru[i1]) * 0.5f, (rv[i] + rv[i1]) * 0.5f,
                    ru[i1], rv[i1],
                    (ru[i1] + ru[i2]) * 0.5f, (rv[i1] + rv[i2]) * 0.5f);
        }
    } else {
        std::vector<float> qu(ru), qv(rv);       // 琛ラ噸鑺傜偣: 绔偣绮剧‘閽充綅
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

// 鑽夊彾鎶樼嚎绔儴淇壀 (#1694 澶氭ā鎬佺粓瀹? 閾句覆鎺ュ悗涓埆鑽夊彾棣?灏句几鍏ヨ崏涓涢棿
//   鏆楁哗/婀挎矙缂濋殭 鈥?mask 鏍肩骇鍒ゆ嵁鐪嬩笉瑙佹牸鍐呮殫鍍忕礌, 鍙跺皷/鏍?婕?鍦ㄩ潪鑽変笂銆?
//   鍍忕礌绾х豢浼樺娍 2g-r-b: 鑽夊彾鈮?0, 鏆楁哗/娌?10銆備粠涓ょ鍓帀杩炵画鏆楁
//   (鎸夊姬闀? <60%鎬婚暱鎵嶅壀, 闃叉暣鏉℃殫鍙惰鍓? 涓鍒嗘暎鏆楃偣瀹瑰繊 鈥?瑙嗚
//   杩炵画鎬т紭鍏?銆倃ork=nullptr 鏃惰烦杩?(鏃犲儚绱犲彲鏌?銆?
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
    // 棣栫杩炵画鏆楁寮ч暱
    size_t head = 0;
    float headLen = 0;
    while (head < n && greenAt(head) < kDark) {
        if (head + 1 < n)
            headLen += hypotf(C.u[head + 1] - C.u[head],
                              C.v[head + 1] - C.v[head]);
        head++;
    }
    if (head >= n || headLen > 0.60f * total) head = 0;   // 鍏ㄦ殫/杩囬暱 鈫?涓嶅壀
    // 灏剧杩炵画鏆楁寮ч暱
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
    if (head + tail > n - 3) return;                      // 鍓╀綑<3鐐?鈫?涓嶅壀
    if (head < 2 && tail < 2) return;                     // 涓嶈冻2鐐逛笉鍔?
    dbgPrint("[璇嗗埆#1694] 鑽夊彾淇壀: head=%d(%.3f) tail=%d(%.3f) n=%d\n",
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

// 鈹€鈹€ r29h 鑽夊彾閾惧嚑浣曟鎴柇 (椋庝富楠屾敹绾㈢嚎: 绾挎澶栭浂鐗╃悊鏁版嵁) 鈹€鈹€
//   鏍瑰洜閾? fx_curve_mask 鍏夋爡鍖栨湯灏?blurR=1 鐩掓ā绯?鈫?mask 鏌旇竟甯﹀
//   1鏍?(杈圭紭鍊尖増170 鈮?28 浠嶅垽鍐? 鈫?GPU 鑽夐摼娌挎煍杈瑰甫鐢熼暱瓒婂嚭鏄剧ず妗嗙嚎
//   0-3鏍?(fb 瀹¤: 34鏉¤崏鏇茬嚎鍑烘, 14鏉?100% 閲囨牱鐐瑰嚭妗? 鈫?bezCheck
//   鐢ㄥ悓涓€鏌旇竟 mask 鍏ㄦ暟閫氳繃 (onMask 1.000 / fail=0 = 鏍￠獙鐩插尯)銆?
//   淇: 鑽?mask 鑵愯殌 1 鏍?(min 3x3) 寰楀嚑浣曟 maskGe 鈥?鏌旇竟甯﹀綊闆?
//   閾剧偣鎸?maskGe 浠庝袱绔埅鏂?(閮ㄥ垎鍑烘 鈫?淇濇鍐呮; 鍏ㄥ嚭妗?鈫?娓呯┖鐢?
//   璋冪敤鏂规窐姹?; 鎷熷悎/鏍￠獙鍚屾簮 maskGe 鈫?鏇茬嚎 100% 钀藉湪鏄剧ず妗嗗嚑浣曞唴銆?
//   (瑁佸壀鏇夸唬鏁存潯娣樻卑: 妗嗚竟鑽変笡瀵? 鍑烘閾惧鍗婃鍦ㄦ鍐?鈥?鏁存潃浼氬湪妗?
//   杈圭紭鐣欐暟鎹眮鍙? 杩濆弽"鑽夊彾涓€鏍逛竴鏍归摵婊?楠屾敹)
static void clipBladeToMask(Curve& C, const uint8_t* m, int mres) {
    if (!m || C.u.size() < 3) return;
    size_t n = C.u.size();
    size_t head = 0;
    while (head < n && !maskAt(m, mres, C.u[head], C.v[head])) head++;
    if (head >= n) {   // 鍏ㄥ嚭妗? 娓呯┖, 璋冪敤鏂规寜绌烘洸绾挎窐姹?
        C.u.clear();
        C.v.clear();
        C.halfW.clear();
        return;
    }
    size_t tail = 0;
    while (tail + 1 < n && !maskAt(m, mres, C.u[n - 1 - tail], C.v[n - 1 - tail]))
        tail++;
    if (head < 2 && tail < 2) return;        // 绔儴骞插噣/浠?鐐规诞鍔?鈫?涓嶅姩
    if (head + tail > n - 3) return;         // 鎴悗<3鐐?鈫?浜ょ粰 bezCheck 鍏滃簳
    dbgPrint("[璇嗗埆#1694] 鑽夊彾妗嗚: head=%d tail=%d n=%d\n", (int)head,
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
// 鈹€鈹€ r29g3 鑽夊彾鏍规ⅱ瀹氬悜 (缁熶竴鏋舵瀯: 鍒ゅ畾鍦ㄦ暟鎹簮澶撮噸鎺? 鎵€鏈夋秷璐规柟
//    dx11_sway GPU琛?鏄剧ず灞?exportJson 鐩存帴鐢?pts[0]=鏍? 鈹€鈹€
//   鍒ゆ嵁浼樺厛绾?
//   1) 鍦伴潰閿氬畾 (缁濆鐗╃悊): 鏍圭 = 闈犺繎鎵€灞炶崏绨囧疄浣撳湴闈㈢嚎 rootY (绨?
//      mask 鏈€浣庤 = 鍦伴潰鎺ヨЕ鐐? 鐨勪竴绔?
//   2) 褰㈡€佸 tie-break: 鍗曞瓙鍙惰崏鍙舵牴绮楀皷缁?(halfW 閿ュ舰)
//   澶氭ā鎬?diff 瀹炶瘉: 閾炬嫇鎵?鏂逛綅(v澶у皬)鍗曠嫭鍒ゅ畾鍙嶅悜鐜囬珮杈?65%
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
        bool rooted = hwFront >= hwBack;             // 褰㈡€佸 tie-breaker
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
            if (fabsf(dF - dB) > 0.01f)              // 閿氬畾宸紓鏄捐憲鎵嶈鐩?
                rooted = dF < dB;
        }
        if (!rooted) {                                // 閲嶆帓: 绮楃/鍦伴潰绔湪鍓?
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
    printf("[璇嗗埆#1694] r29g3 鏍规ⅱ瀹氬悜: 淇濇寔=%d 鍙嶈浆=%d\n", kept, flipped);
}



void validateAndBuildLines(Result& out, const uint8_t* maskF,
                           const uint8_t* maskG, int mres,
                           const uint8_t* work) {
    // r26 鎸傛瀹氫綅: 鍒嗛樁娈?fflush 杩借釜 (FCC_RECOG_TRACE=1)
    static const bool s_vTrace =
        [] { char b[8] = {}; return !!GetEnvironmentVariableA(
                                       "FCC_RECOG_TRACE", b, sizeof(b)) &&
                                 b[0] == '1'; }();
    auto vtrace = [&](const char* tag) {
        if (!s_vTrace) return;
        printf("[璇嗗埆R26] V:%s\n", tag);
        fflush(stdout);
    };
    vtrace("enter");
    // r29h: 鑽夋Ы鍑犱綍妗?mask 鈥?鍏夋爡鍖?blurR=1 鏌旇竟甯?(1鏍? 鍊尖増170) 浼氳
    //   GPU 閾惧綋 mask 鍐呯敓闀垮嚭妗?(楠屾敹绾㈢嚎)銆俶in 3x3 鑵愯殌 1 鏍?鈫?鏌旇竟甯?
    //   褰掗浂, 鍐呴儴 255 鍖哄唴缂?1 鏍?(= 鏄剧ず妗嗙嚎涓績鍑犱綍)銆?
    // r29j: 闃堝€煎寲鍗囩骇 鈥?maskAt(>=128) 鍒ゅ畾涓嬫煍杈瑰甫 (~170) 绠?鍐?, 浠呰厫
    //   铓€涓嶈冻浠ユ牴闄よ崏閾炬摝杈瑰嚭妗?(瀹炴祴 1-2.4 鏍?銆傚厛闃堝€煎寲 (>=200 鍓旀煍
    //   杈? 鍐嶈厫铓€ 鈫?鍑犱綍 = anchors 鍏夋爡鍖栫‖杈圭晫鍐呯缉 1 鏍笺€?
    //   鏍戞Ы鍚岀悊鐢熸垚 maskFe: r29i csPineFromSeed 涓夎褰?span 鍖呯粶澶栨帹,
    //   鏍戞í璺ㄧ嚎妗嗘椂涓夎褰㈠ぇ闈㈢Н瓒婄晫 (瀹炴祴 0.0106UV=54px, 瑙嗚鍘嬬嚎) 鈥?
    //   "绾挎澶栨棤鏍戠墿鐞嗘暟鎹?纭孩绾胯姹傛爲绾ф鍐呭崰姣斿垽瀹?(crownOK)銆?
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
                uint8_t mn = hard255(r1[x]);           // 闃堝€煎寲鍓旀煍杈?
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
        printf("[璇嗗埆#1694] V:%s curves=%d fromCpu=%d\n", tag,
               (int)out.curves.size(), k5);
        fflush(stdout);
    };
    fpDump("enter");
    std::string& fs = out.failSummary;
    // 鍙爣璁?(fail 璁℃暟/姹囨€诲湪瀹炰綋椹卞姩閲嶅缓灏鹃儴缁熶竴閲嶇畻 鈥?閲嶅缓娣樻卑鐨勬洸绾?
    //   涓嶈 fail, 娣樻卑鏈韩鏄瓫閫夎€岄潪鏁版嵁缂洪櫡; #8104)
    fs.clear();
    auto addFail = [&](Curve& C, const char* why) {
        C.ok = false;
        C.failReason = why;
    };
    for (auto& C : out.curves) {
        // r27b: fromCpu (鏉炬爲涓夎鍐? 涓嶈烦杩囪礉濉炲皵杞崲 (鐗╃悊鏁版嵁瀵煎嚭闇€瑕?,
        //   浣嗚烦 mask 纭牎楠?鈥?涓夎褰㈣竟鏄嚑浣曞厛楠? 鍏佽绌挎爲闂存殫缂?
        // 鏍￠獙鍘熷闃舵瑙掔偣 (mask 绮剧‘杈圭晫), Chaikin 骞虫粦鍦ㄦ牎楠屽悗鎵ц 鈥?
        //   骞虫粦鏄瑙夎繎浼?(卤1-2px), 涓嶅簲鍙備笌 mask 纭牎楠?(#1694)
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
        // 鏍戝啝闃舵澶氳竟褰?鈫?Chaikin 骞虫粦 x2 (瑙嗚鍦嗘鼎璐村悎鏍戝啝褰㈡€?
        //   r27b: fromCpu 鏉炬爲涓夎鍐犺烦杩?鈥?淇濅笁瑙掑舰纭湕杞粨, 闂悎鐐规樉寮?
        if (C.kind == CK_Crown && !C.fromCpu) {
            chaikinSmooth(C, 2);
            if (rawN)
                C.onMaskRatio = (float)rawOn / rawN;   // 鍘熷瑙掔偣 onMask
        }
        const uint8_t* m = C.isForest ? maskF : maskG;
        if (!m) {
            C.ok = false;
            C.failReason = "妲芥湭鍚敤";
            addFail(C, "妲芥湭鍚敤鍗存湁鏇茬嚎");
            continue;
        }
        const int n = (int)C.u.size();
        int on = 0;
        if (C.kind != CK_Crown || rawN == 0) {   // crown 宸叉寜鍘熷瑙掔偣鏍￠獙
            for (int i = 0; i < n; i++) {
                if (maskAt(m, mres, C.u[i], C.v[i])) { on++; continue; }
                // 鍐犻樁姊鐐瑰湪鍍忕礌杈圭紭: 鍙崇紭 x=span 寮€鍖洪棿绔?/ 琛屽甫搴曠晫 y=r+1,
                // 璺ㄦ牸鏃跺彇 卤1 宸ヤ綔鍍忕礌鐨勯偦鏍?(杈圭紭璐撮檮璇箟 + Chaikin 骞虫粦澶栨墿)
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
            // 灏侀棴鎬? 鏈偣=棣栫偣 (GPU 鐢熸垚鏃舵樉寮忛棴鍚?
            //   r27b: fromCpu 鏉炬爲涓夎鍐?鈥?鍑犱綍鍏堥獙褰㈢姸, 杈圭嚎鍏佽绌挎爲闂?
            //   鏆楃紳 (onMask/闂悎/瑕嗙洊鐜囩‖鏍￠獙鍏ㄩ儴璺宠繃, ok 涓嶅弬涓庢窐姹?
            if (n < (C.fromCpu ? 7 : 5)) { C.ok = false; addFail(C, "鐐规暟<5"); }
            float gap = hypotf(C.u[0] - C.u[n - 1], C.v[0] - C.v[n - 1]);
            if (gap > 0.002f && !C.fromCpu) { C.ok = false; addFail(C, "crown not closed"); }
            // 鍐呴儴瑕嗙洊鐜? bbox 缃戞牸 inside鈭ask / inside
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
            // 闈㈢Н姣?/ 婕忓寘鐜? 璁板綍瀛楁 (Voronoi 寮ユ暎瀹炰綋鐨勭┖琛屽甫娣峰叆閭诲疄浣?
            //   鍍忕礌, 浜岃€呬笉鍙綔纭牎楠? JSON 渚涗汉宸ュ璁?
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
            // 纭牎楠? 闃舵瑙掔偣=琛?span 绔偣=鍍忕礌杈圭紭 鈫?鐐圭骇浣嶇疆鍙弗鏍奸獙璇?
            //   (fromCpu 涓夎鍐犺烦杩?鈥?杈圭嚎绌挎殫缂濇槸涓夎褰㈠厛楠岀殑棰勬湡褰㈡€?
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
                addFail(C, ("鍐犺疆寤撶偣onMask<0.90 off鏍锋湰:" + smp).c_str());
            }
        } else {
            // 涓績绾垮繀椤昏惤鍦?mask 鍐?(鏍戝共/鏌虫灊/鑽夊彾)
            //   r27c: fromCpu 鏉炬爲骞?鈥?鍐犲簳鐭珫绾挎ā鍨? 璺充腑蹇冪嚎/鏍归敋鏍￠獙
            if (C.fromCpu) {
                C.onMaskRatio = 1.0f;
                C.rootSnap = 0.0f;
            } else if (C.onMaskRatio < 0.85f) {
                C.ok = false;
                // 鍓?涓?off 鐐规牱鏈?(瀹氫綅 GPU rowOn-on 涓?CPU mask-off 鐨勫樊寮?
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
                addFail(C, ("涓績绾縪nMask<0.85 off鏍锋湰:" + smp).c_str());
            } else if (C.kind == CK_Trunk && C.isForest) {
                // 鏍圭蹇呴』鍚搁檮鍒版煇瀹炰綋鏍归敋 (鈮?.02UV)
                float best = 1e9f;
                for (const auto& E : out.entities) {
                    if (!E.isForest) continue;
                    float d = hypotf(C.u[0] - E.rootX, C.v[0] - E.rootY);
                    best = (std::min)(best, d);
                }
                C.rootSnap = best;
                if (best > 0.02f) addFail(C, "trunk root unattached");
            }
            for (int i = 0; i < n && C.ok; i++)
                if (!(C.halfW[i] >= 0.0f)) { C.ok = false; addFail(C, "negative halfW"); }
        }
        vtrace("curve-loop");
    }
    vtrace("per-curve-done");
    // 鈹€鈹€ 瀹炰綋椹卞姩閲嶅缓 (#8104): 鐗╃悊鏁版嵁褰㈡€?= 璐濆灏旀洸绾?鈹€鈹€
    //   1鏍?= 鏍戝共璐濆灏?+ 鏍戝啝闂悎璐濆灏?(閰嶅杩涘嚭, 鍙屽悎鏍兼墠淇濈暀);
    //   1鐗囪崏 = 鑽夊彾璐濆灏?+ 瀹藉害; 鑽変笡瀹炰綋浠呬綔鎽嗗姩閿氬叏淇濈暀;
    //   鍐?骞蹭换涓€涓嶅悎鏍?鈫?鏁存爲娣樻卑 ("绾挎澶栨棤鐗╃悊鏁版嵁"纭繚璇?銆?
    const int nE = (int)out.entities.size();
    const int nC = (int)out.curves.size();
    // 褰掑睘: 鍐燽box涓績鈫掑煙鍐呮渶杩慺orest瀹炰綋; 骞叉牴绔啋0.02UV鍐呮渶杩慺orest瀹炰綋
    // 鍙屾渶杩?1:1 閰嶅 (#1694: 267 瀵嗘爲鏃跺悓涓€鍐?骞叉洸绾挎槸澶氫釜瀹炰綋鐨勬渶杩?鈫?
    //   閲嶅缓 double-move 浜х敓绌烘洸绾?n=0) 鈫?JSON C.u[0] 宕╂簝 + 寮傚父鍐?
    //   "涓€妫典竴妫?璇箟 = 1瀹炰綋 鈫?1骞?1鍐?鍞竴閰嶅, 璐績鍏ㄥ眬璺濈搴? 纭畾)
    std::vector<int> cOfE((size_t)nE, -1), tOfE((size_t)nE, -1);
    std::vector<int> entOfC((size_t)nC, -1);          // 鍐?骞叉洸绾库啋瀹炰綋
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
                        continue;                    // 鍐犱腑蹇冧笉鍦ㄥ疄浣撳煙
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
        // 璐績 1:1: fromCpu (鏉炬爲涓夎鍐? 浼樺厛 鈥?涓夎褰㈠煙鍐呯殑缂濋殭纰庡潡鍐?
        //   璺濈鏇磋繎浼氭姠鍗犳澗鏍戝疄浣?鈫?鏉炬爲鍐犺疆绌鸿涓?(r27c 瀹炴祴 210鈫? 鏍瑰洜);
        //   鍏朵綑鍏ㄥ眬璺濈鍗囧簭, 鏇茬嚎/瀹炰綋鍧囨湭鍗犵敤鎵嶉厤瀵?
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
            printf("[璇嗗埆#1694] 閰嶅: fp鍊欓€?%d fp閰嶅=%d pine瀹炰綋=%d "
                   "(绀轰緥e=%d)\n",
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
        printf("[璇嗗埆#1694] fp鐘舵€? bez绌?%d notOk=%d notClosed=%d 鍘熷洜=%s\n",
               fpBezEmpty, fpNotOk, fpNotClosed, reasons.c_str());
    }
    // 璐濆灏旈噰鏍风偣璐寸嚎妗嗘牎楠?(姣忔12閲囨牱, mask鍐?鎴?卤1mask鏍?閭诲煙 鈮?.98;
    //   mask 256鏍?vs 宸ヤ綔1024px: 1鏍?4px, 閭诲煙蹇呴』鎸夋牸璁″惁鍒欑粏骞?鍙剁殑
    //   鍗婃牸鍋忓樊鍦眛ol閲囨牱涓嬪瓨鍦ㄧ紳闅?(#8104 bezNear绯荤粺鎬у穿濉屾牴鍥?)
    auto bezCheck = [&](Curve& C, const uint8_t* m, float tolPx) {
        if (C.bez.empty()) return;
        (void)tolPx;
        float gs = 1.0f / mres;                      // 1 mask 鏍?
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
            printf("[璇嗗埆R26] V:bez ci=%d/%d k=%d n=%d hw=%d\n", ci, nC,
                   (int)C.kind, (int)C.u.size(), (int)C.halfW.size());
            fflush(stdout);
        }
        if (s_vTrace && ci >= 256 && ci < 520 && C.kind == CK_Trunk) {
            printf("[璇嗗埆R26] V:trunk ci=%d n=%d hw=%d\n", ci,
                   (int)C.u.size(), (int)C.halfW.size());
            fflush(stdout);
        }
        if (C.kind == CK_WillowBranch) continue;      // 寮冩煶鏋? 涓嶇敓鎴愬嵆娣樻卑
        if (C.isForest && C.kind == CK_Crown) {
            // 鍐?= 琛宻pan闃舵杞粨 (鍍忕礌绮剧‘杈圭晫, 宸插湪鍏ュ彛 Chaikin脳2 鍦嗗寲)
            //   鈫?寮ч暱閲嶉噰鏍?Taubin/Chaikin骞虫粦+鏈€杩憃n鏍兼媺鍥?B鏍锋潯鍗囬樁
            //   闂悎涓夋璐濆灏?(#1694 椋庝富: 妞渾鏄伔鎳?鈥?灏侀棴璐濆灏斿繀椤?
            //   璐村悎鏍戝啝鍍忕礌杞粨鐨勫嚬鍑稿舰鎬? 涓嶆槸濂椾竴涓嚑浣曟き鍦?
            //   r27b: fromCpu 鏉炬爲涓夎鍐?鈥?chaikin 璺宠繃 (淇濅笁瑙掑舰纭湕),
            //   bez 鐓х敓鎴? mask 鏍￠獙璺宠繃
            if (!C.fromCpu) {
                polylineToBezier(C, maskF, mres);
                bezCheck(C, maskF, 2.0f);
                // 鍐犺疆寤撶偣=span杈圭晫(2px鍐呯缉)+骞虫粦, 卤1鏍奸偦鍩熷唴搴斿嚑涔庡叏鍛戒腑;
                //   <0.95 娣樻卑浼稿叆闈炴琚ぇ绌洪殭鐨勫亣闃冲疄浣?
                if (C.bezNearRatio < 0.95f)
                    addFail(C, "鍐犺礉濉炲皵鍋忕绾挎(卤1鏍煎唴<95%)");
            } else {
                polylineToBezier(C, nullptr, 0);
            }
        } else if (C.isForest && C.kind == CK_Trunk) {
            // 骞? 娌挎爲骞蹭腑蹇?+ 鍑虹晫閲囨牱鐐规媺鍥?(B鏍锋潯鍒囪鍋忕Щ缁嗗共涓績绾?
            //   r27c: fromCpu 鏉炬爲骞?鈥?bez 鐓х敓鎴? mask 鏍￠獙璺宠繃
            polylineToBezier(C, C.fromCpu ? nullptr : maskF, mres);
            if (!C.fromCpu) {
                bezCheck(C, maskF, 3.0f);
                if (C.bezNearRatio < 0.98f)
                    addFail(C, "骞茶礉濉炲皵鍋忕绾挎(卤3px鍐?98%)");
            }
        } else if (!C.isForest && C.kind == CK_Blade) {
            trimBladeEnds(C, work);                   // 鍓帀浼稿叆鏆楁哗鐨勭閮?
            // r29h: 鍑犱綍妗嗘埅绔?鈥?鏌旇竟甯﹀唴鐨勫嚭妗嗛摼娈靛壀闄?(鍚叏鍑烘閾炬竻绌?
            clipBladeToMask(C, maskGe, mres);
            if (C.u.size() < 2u) {
                addFail(C, "鑽夊彾鍏ㄥ嚭绾挎鍑犱綍(鏌旇竟甯﹀)");
                continue;
            }
            polylineToBezier(C, maskGe, mres);        // 鑽夊彾: 璐ㄥ績=鏇茬嚎鍧囧€?
            bezCheck(C, maskGe, 2.0f);
            if (C.bezNearRatio < 0.98f)
                addFail(C, "鑽夊彾璐濆灏斿亸绂荤嚎妗?卤2px鍐?98%)");
        }
    }
    // keep 鍒ゅ畾: forest 瀹炰綋闇€ 鍐燨K+骞睴K 鍙屽悎鏍? 鑽夊疄浣撳叏淇濈暀 (鎽嗗姩閿?
    auto crownOK = [&](const Curve& C) {
        if (C.fromCpu) {   // r27b: 鏉炬爲涓夎鍐?鈥?鍑犱綍鍏堥獙褰㈢姸, 涓嶅仛瑕嗙洊/鍋忕鏍￠獙
            if (!C.ok || C.bez.empty()) return false;
            // r29j 鏍戠骇妗嗗唴鍗犳瘮: csPineFromSeed 涓夎褰?span 鍖呯粶澶栨帹, 鏍?
            //   妯法绾挎鏃朵笁瑙掑舰澶ч潰绉秺鐣?(0.0106UV=54px, 瑙嗚鍘嬬嚎纰庣煶
            //   鍧? 鈫?"绾挎澶栨棤鏍戠墿鐞嗘暟鎹?纭孩绾裤€備笁瑙掑舰鍐?24x24 缃戞牸閲?
            //   鏍? maskFe (anchors 纭竟鐣?1鏍? 鍛戒腑鍗犳瘮 <0.60 鈫?鏁存爲鍓?
            //   (璇箟 = 鏍戜富浣?60% 浠ヤ笂闀垮湪绾挎鍐呮墠褰掑睘璇ョ嚎妗嗘．鏋?銆?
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
        if (C.fromCpu)   // r27c: 鏉炬爲骞?鈥?鍐犲簳鐭珫绾挎ā鍨? 璺冲亸绂绘牎楠?
            return C.ok && !C.bez.empty();
        return C.ok && !C.bez.empty() && C.bezNearRatio >= 0.98f;
    };
    std::vector<char> keepEnt((size_t)nE, 0);
    // 璇婃柇: 娣樻卑鍘熷洜鍒嗗竷 (#8104 璋冨弬)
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
            printf("[璇嗗埆#1694] fp瀹炰綋琚墧: e=%d cOfE=%d tOfE=%d cOK=%d "
                   "tOK=%d\n",
                   e, cOfE[e], tOfE[e], (int)cOK, (int)tOK);
        }
    }
    // 閲嶅缓鏇茬嚎琛? 瀛樼暀瀹炰綋鐨?骞?鍐?閰嶅 + 鍚堟牸鑽夊彾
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
    // fail 閲嶇畻 (浠呭瓨鐣欐洸绾? #8104)
    for (const auto& C : out.curves)
        if (!C.ok) {
            fail++;
            if (fail <= 20)
                fs += "  [" + std::string(curveKindName(C.kind)) + "/" +
                      plantTypeName(C.species) + (C.isForest ? "/F" : "/G") +
                      "] " + C.failReason + "\n";
        }
    printf("[璇嗗埆#1694] 娣樻卑璇婃柇: 鍐?bez浣?%d cov浣?%d 鏃犲啝=%d) "
           "骞?bez浣?%d 鏃犲共=%d) 鑽夊彾(鍊欓€?%d bez浣?%d) bezNear min=%.3f "
           "avg=%.3f\n",
           dCrownBez, dCrownCov, dCrownNone, dTrkBez, dTrkNone, dBladeCand,
           dBladeBez, bezNearMin,
           bezNearN ? bezNearSum / bezNearN : 1.0f);

    // ── v16 同根方向聚类 (#1694: 一叶一线; 替代 r29g 全局最近邻合并) ──
    //   同一根游程 (链头游程ID随曲线头导出, 见 appendHdr) 的草叶链 = 同一
    //   叶基发出的链。叶基上的链有两类: ①同叶平行亮脊 (宽叶分裂成2-3条窄
    //   链, 风主"一草尖分叉出N草样"实体) → 应并; ②扇丛多叶共根 → 应各留。
    //   判据 (形态学先验, 非逐图调): 同组内候选对须同时满足 整链走向
    //   dot≥0.7 (r29g 判据)、8点平均中心距 ≤0.006UV (6工作px, 叶内脊距
    //   < 叶间暗缝)、v范围重叠 >0.5 → ①并: 最长链为主脊, halfW 逐点取
    //   并内最大 (宽度=真实叶宽); 不满足 → ②独立叶保留。
    {
        std::map<int, std::vector<int>> groups;
        int nBlade = 0;
        for (int ci = 0; ci < (int)out.curves.size(); ci++) {
            const Curve& C = out.curves[ci];
            if (C.kind != CK_Blade || C.isForest || !C.ok || C.u.size() < 4)
                continue;
            nBlade++;
            groups[C.rootRun >= 0 ? C.rootRun : -1 - ci].push_back(ci);
        }
        const int S = 8;
        int clusters = 0, merged = 0;
        for (auto& kv : groups) {
            std::vector<int>& bi = kv.second;
            const int N = (int)bi.size();
            if (N < 2) { clusters++; continue; }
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
            for (int oi = 0; oi < N; oi++) {
                int a = order[oi];
                if (used[a]) continue;
                used[a] = 1;
                clusters++;
                float dx = px[(size_t)a * S + S - 1] - px[(size_t)a * S];
                float dy = py[(size_t)a * S + S - 1] - py[(size_t)a * S];
                float la = hypotf(dx, dy);
                if (la < 1e-6f) continue;
                float v0a = (std::min)(py[(size_t)a * S],
                                       py[(size_t)a * S + S - 1]);
                float v1a = (std::max)(py[(size_t)a * S],
                                       py[(size_t)a * S + S - 1]);
                for (int oj = oi + 1; oj < N; oj++) {
                    int b = order[oj];
                    if (used[b]) continue;
                    float dsum = 0;
                    for (int s = 0; s < S; s++) {
                        float ddx =
                            px[(size_t)a * S + s] - px[(size_t)b * S + s];
                        float ddy =
                            py[(size_t)a * S + s] - py[(size_t)b * S + s];
                        dsum += ddx * ddx + ddy * ddy;
                    }
                    dsum = sqrtf(dsum / S);
                    if (dsum > 0.006f) continue;      // 6工作px 中心距
                    float ex = px[(size_t)b * S + S - 1] -
                               px[(size_t)b * S];
                    float ey = py[(size_t)b * S + S - 1] -
                               py[(size_t)b * S];
                    float lb = hypotf(ex, ey);
                    if (lb < 1e-6f) continue;
                    if ((dx * ex + dy * ey) / (la * lb) < 0.7f)
                        continue;                     // 走向不平行 → 独立叶
                    float v0b = (std::min)(py[(size_t)b * S],
                                           py[(size_t)b * S + S - 1]);
                    float v1b = (std::max)(py[(size_t)b * S],
                                           py[(size_t)b * S + S - 1]);
                    float spanB = v1b - v0b;
                    if (spanB > 1e-6f &&
                        ((std::min)(v1a, v1b) - (std::max)(v0a, v0b)) /
                                spanB <
                            0.5f)
                        continue;                     // v范围重叠不足
                    // 同叶平行脊: 主脊 halfW 逐点取并内最大, 副链剔除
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
                    out.curves[bi[b]].failReason = "same-root merged";
                    merged++;
                }
            }
        }
        if (merged) {
            std::vector<Curve> nc;
            nc.reserve(out.curves.size() - merged);
            for (auto& C : out.curves)
                if (C.ok || C.kind != CK_Blade || C.isForest)
                    nc.push_back(std::move(C));
            out.curves.swap(nc);
        }
        printf("[sway#1694] v16 root-group merge: blades=%d groups=%d "
               "clusters=%d cut=%d -> %d\n",
               nBlade, (int)groups.size(), clusters, merged, nBlade - merged);
    }

    // 鈹€鈹€ ps_sway 绾挎潯琛? 鏍戝共鏇茬嚎 鈫?SwayLine (鑼庡井寮敮鐐? 鈹€鈹€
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
    // 瓒呭閲忔寜闀垮害鎴柇 (dx11_sway 涓婁紶 kMaxLines=512)
    if (out.lines.size() > 512) {
        std::sort(out.lines.begin(), out.lines.end(),
                  [](const SwayLine& a, const SwayLine& b) {
                      return (a.yRoot - a.yTop) > (b.yRoot - b.yTop);
                  });
        out.lines.resize(512);
    }
    out.validationFails = fail;
    orientBladeRoots(out);   // r29g3: 鏁版嵁婧愬ご缁熶竴鏍规ⅱ瀹氬悜 (pts[0]=鏍?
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
             "鏍?鏉?d鏌?d闃?d鐏?d 鑽?闀?d鐭?d鑺?d鑻?d | 鏇茬嚎:骞?d鍐?d鏌虫灊%d鑽夊彾%d "
             "onMask鍧囧€?.3f 鏍￠獙fail=%d",
             cntF[0], cntF[1], cntF[2], cntF[3],
             cntG[4], cntG[5], cntG[6], cntG[7],
             curv[0], curv[1], curv[2], curv[3],
             out.curves.empty() ? 1.0f : onSum / out.curves.size(),
             out.validationFails);
    out.statsLine = buf;
}

// JSON 瀛楃涓茶浆涔? 鍙嶆枩鏉?寮曞彿 + 闈?ASCII 鈫?\uXXXX (UTF-8 瑙ｇ爜)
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
// JSON 瀵煎嚭 (瀹炰綋+鏇茬嚎+鏍￠獙鎸囨爣 鈥?浜哄伐妫€鏌ョ墿鐞嗘暟鎹悎鐞嗘€?
// ============================================================================
bool exportJson(const Result& r, const char* imagePath, const char* outPath) {
    FILE* fp = fopen(outPath, "wb");
    if (!fp) return false;
    // 璺緞鍙嶆枩鏉犺浆涔?(JSON 鍚堟硶鎬?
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
        if (n <= 0) continue;   // 闃插尽: 绌烘洸绾?(姝ｅ父涓嶅瓨鍦? 1:1閰嶅鍚庝笉鍙兘)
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
        // 璐濆灏旀: [x0,y0, c1x,c1y, c2x,c2y, x1,y1] (UV; #8104 鐗╃悊鏁版嵁)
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
        // 閫愯杈撳嚭 fail 鍘熷洜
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
// 鍙犲姞鍥惧鍑? 鐗╃悊鏁版嵁鏇茬嚎鐢诲湪鍘熷浘涓?(椋庝富 #8086: 鏍戝拰鑽夌殑鐗╃悊鏁版嵁绾挎
//   鍜屽浘鐗囧彔鍔犲鍑? 鈥?鑹叉爣=椋庝富楠屾敹鑹? 鏍戝啝闂悎绾豢, 鏍戝共/鑽夊彾绾粍
// ============================================================================
bool exportOverlay(const Result& r, const uint8_t* px, int pw, int ph,
                   const char* outPath, bool grid) {
    if (!px || pw < 8 || ph < 8) return false;
    std::vector<uint8_t> img(px, px + (size_t)pw * ph * 4);
    // 10% 娣＄綉鏍煎厛鐢?(鏇茬嚎瑕嗙洊鍏朵笂, 瀹¤鍧愭爣鍙傝€冧笉骞叉壈鏁版嵁)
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
        // alpha 娣峰悎 (r14: 2092 鏉″彾鏇茬嚎鍏ㄤ笉閫忔槑浼氱硦姝诲簳鍥?鈥?鍙剁嚎鍗婇€?
        //   鏄? 搴曞浘鑽夊舰閫忓嚭; 鏍戝共/鍐?a=255 淇濇寔閱掔洰)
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
        float th = (a < 255) ? 1.0f : thick;    // 鍗婇€忔槑鍙剁嚎 1px 缁嗙嚎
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
        // 椋庝富楠屾敹鑹叉爣 (#1694): 鏍戝共/鑽夊彾/鑽夎寧=绾粍, 鏍戝啝闂悎=绾豢
        switch (C.kind) {
        case CK_Trunk:  cr = 255; cg = 255; cb2 = 0; break;    // 绾粍 鏍戝共
        case CK_Crown:  cr = 0;   cg = 255; cb2 = 0; break;    // 绾豢 鏍戝啝
        case CK_WillowBranch: cr = 255; cg = 255; cb2 = 0; break; // 绾粍(寮冪敤)
        default:
            cr = 255; cg = 255; cb2 = 0;                       // 绾粍 鑽夊彾/鑼?
            a = 210;   // r29f: 150鈫?10 鍗婇€忔槑榛勫彔杩囨洕浜崏涓嶅彲瑙?(椋庝富"閾烘弧")
            break;
        }
        if (!C.bez.empty()) {
            // 璐濆灏旂墿鐞嗘暟鎹? 姣忔16瀛愭閲囨牱缁樺埗 (涓?GPU 鎽嗗姩涓€鑷寸殑鏇茬嚎)
            //   r14: 3 鐐规粦鍔ㄥ钩鍧囧钩婊戞樉绀?(娈典腑蹇冭闂存姈鍔?卤1-2px 鐨勯敮榻?
            //   鏍规不; 鐗╃悊鏁版嵁 bez 鏈韩涓嶅彉, 浠呮樉绀哄眰骞虫粦)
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
            // 鍥為€€: 鎶樼嚎 (bezier 鏈敓鎴愮殑瀛樼暀鏇茬嚎; 姝ｅ父搴斾负绌?
            int n = (int)C.u.size();
            for (int i = 0; i + 1 < n; i++)
                line(C.u[i], C.v[i], C.u[i + 1], C.v[i + 1], cr, cg, cb2, a);
            if (C.closed && n > 2)
                line(C.u[n - 1], C.v[n - 1], C.u[0], C.v[0], cr, cg, cb2, a);
        }
    }
    // 鏍归敋涓嶅啀鍙︾敾鏍囪 (#1694 椋庝富: 鏍戝共搴曢儴/鑽夊彾鑼庡簳閮ㄧ鐐瑰氨鏄?root,
    //   鐗╃悊鏁版嵁 = 骞?鍐?鍙舵洸绾挎湰韬? 绾㈠崄瀛楁槸澶氫綑鍨冨溇)
    return stbi_write_png(outPath, pw, ph, 4, img.data(), pw * 4) != 0;
}

// ============================================================================
// 棰勭紪璇?(鏃犺澶? 纾佺洏 cache 棰勭儹) / 閲婃斁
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

