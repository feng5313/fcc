// ============================================================================
// sway_recog_gpu_selftest.cpp — #1694 v10 GPU识别离线自测 (--sway-recog-selftest)
//
// 无窗口 headless D3D11 设备上跑 GPU Compute Shader 识别管线:
//   1) 解码测试图 (temp/03529_marronbells_5120x3200.jpg 或参数指定)
//   2) 从图像内容生成 森林/草地 mask (绿优势植被分割 — 替代手绘线框)
//   3) recognize() → 实体/物理数据曲线 (树干/树冠封闭/柳枝/草叶 带宽度)
//   4) 数值一致性校验 (vision 禁用 → 曲线∈mask/封闭性/覆盖率/面积比/根锚)
//   5) 导出 temp/trees-grasses.png (曲线叠加图) + temp/sway_recog.json
// 返回失败数 (0=全通过)
// ============================================================================
#ifdef FCC_USE_DX11

#include "selftest_runner.h"
#include "sway_recog_gpu.h"
#include "image_decoder.h"
#include "i18n.h"
#include "log.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <d3d11.h>

namespace {

/// headless D3D11 设备 (硬件优先, WARP 兜底)
bool createHeadlessDevice(ID3D11Device** dev, ID3D11DeviceContext** ctx) {
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    D3D_FEATURE_LEVEL fls[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    D3D_FEATURE_LEVEL got = D3D_FEATURE_LEVEL_11_0;
    for (int type = 0; type < 2; type++) {
        D3D_DRIVER_TYPE dt = type == 0 ? D3D_DRIVER_TYPE_HARDWARE
                                       : D3D_DRIVER_TYPE_WARP;
        if (SUCCEEDED(D3D11CreateDevice(nullptr, dt, nullptr, flags, fls, 2,
                                        D3D11_SDK_VERSION, dev, &got, ctx)))
            return true;
    }
    return false;
}

/// 从图像内容生成植被 mask (自测夹具, 替代手绘线框):
///   植被 = 绿优势 g-max(r,b) > 阈 且 亮度不高天
///   forest = 暗绿 (树冠阴影绿), grass = 亮绿 (受光草)
void buildVegetationMasks(const uint8_t* px, int pw, int ph,
                          std::vector<uint8_t>& maskF,
                          std::vector<uint8_t>& maskG, int mres) {
    maskF.assign((size_t)mres * mres, 0);
    maskG.assign((size_t)mres * mres, 0);
    std::vector<int> accF((size_t)mres * mres, 0), accG((size_t)mres * mres, 0),
        accN((size_t)mres * mres, 0);
    for (int y = 0; y < ph; y++) {
        const uint8_t* row = px + (size_t)y * pw * 4;
        int my = y * mres / ph;
        for (int x = 0; x < pw; x++) {
            int r = row[x * 4 + 0], g = row[x * 4 + 1], b = row[x * 4 + 2];
            float dom = (float)g - 0.5f * (r + b);
            if (dom < 14.0f) continue;                     // 非植被
            float lum = 0.299f * r + 0.587f * g + 0.114f * b;
            if (lum > 246.0f) continue;                    // 过曝天空
            int mx = x * mres / pw;
            size_t idx = (size_t)my * mres + mx;
            accN[idx]++;
            if (lum < 150.0f) accF[idx]++; else accG[idx]++;
        }
    }
    // 宿主格判定: 该格内植被采样多者胜 (至少3样本)
    for (size_t i = 0; i < (size_t)mres * mres; i++) {
        if (accN[i] < 3) continue;
        if (accF[i] > accG[i]) maskF[i] = 255;
        else maskG[i] = 255;
    }
    // 收缩噪点: 孤立格清除 (4邻全空 → 删)
    std::vector<uint8_t> f2 = maskF, g2 = maskG;
    for (int y = 1; y < mres - 1; y++)
        for (int x = 1; x < mres - 1; x++) {
            size_t i = (size_t)y * mres + x;
            auto isolated = [&](const std::vector<uint8_t>& m) {
                return m[i] && !m[i - 1] && !m[i + 1] && !m[i - mres] &&
                       !m[i + mres];
            };
            if (isolated(f2)) maskF[i] = 0;
            if (isolated(g2)) maskG[i] = 0;
        }
}

} // namespace

int swayRecogGpuSelftestMain(const std::string& workDir) {
    int fails = 0;
    setvbuf(stdout, nullptr, _IONBF, 0);   // GUI子系统无flush → 强制无缓冲
    printf("%s\n", _("sway-recog-selftest: GPU Compute Shader 识别管线 v10\n"));

    // ── 设备 ──
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    if (!createHeadlessDevice(&dev, &ctx)) {
        printf(_("  [FAIL] 无法创建 headless D3D11 设备\n"));
        return 1;
    }
    D3D_FEATURE_LEVEL fl = dev->GetFeatureLevel();
    printf(_("  设备: feature level 0x%04X\n"), (unsigned)fl);

    // ── 测试图 ──
    std::string imgPath = workDir + "\\temp\\03529_marronbells_5120x3200.jpg";
    PixelData img = decodeFileDownsampled(imgPath, 2048);
    if (!img.pixels || img.w < 64) {
        printf(_("  [FAIL] 测试图解码失败: %s\n"), imgPath.c_str());
        dev->Release(); ctx->Release();
        return 1;
    }
    printf(_("  测试图: %dx%d\n"), img.w, img.h);

    // ── 夹具 mask (内容生成) ──
    std::vector<uint8_t> maskF, maskG;
    buildVegetationMasks(img.pixels->data(), img.w, img.h, maskF, maskG,
                         256);
    size_t cf = 0, cg = 0;
    for (size_t i = 0; i < maskF.size(); i++) {
        cf += maskF[i] ? 1 : 0;
        cg += maskG[i] ? 1 : 0;
    }
    printf(_("  夹具mask: forest=%.1f%% grass=%.1f%%\n"),
           100.0 * cf / maskF.size(), 100.0 * cg / maskG.size());
    if (cf < 100 || cg < 100) {
        printf(_("  [FAIL] 夹具mask过小 (forest=%zu grass=%zu 格)\n"), cf, cg);
        fails++;
    }

    // ── GPU 识别 ──
    swayrecog::Result res;
    if (!swayrecog::recognize(dev, ctx, img.pixels->data(), img.w, img.h,
                              cf ? maskF.data() : nullptr,
                              cg ? maskG.data() : nullptr, 256, res)) {
        printf(_("  [FAIL] recognize() 失败\n"));
        dev->Release(); ctx->Release();
        return 1;
    }
    printf(_("  %s\n"), res.statsLine.c_str());
    printf(_("  中间计数: cand=%d seedF=%d seedG=%d chainF=%d chainG=%d "
             "实体=%d 曲线=%d\n"),
           res.candCount, res.seedF, res.seedG, res.chainF, res.chainG,
           (int)res.entities.size(), (int)res.curves.size());

    // ── 物理数据形态断言 (风主 #8086 模型) ──
    //   树: 每实体 树干1曲线 + 树冠封闭1曲线; 草: 叶曲线带宽度
    int trunkCrownF = 0, trunkNoCrown = 0;
    for (const auto& E : res.entities) {
        if (!E.isForest) continue;
        bool hasTrunk = false, hasCrown = false;
        for (const auto& C : res.curves) {
            if (!C.isForest) continue;
            // 归属: 曲线根/中心落在实体 bbox 内
            float cx = 0, cy = 0;
            for (size_t k = 0; k < C.u.size(); k++) { cx += C.u[k]; cy += C.v[k]; }
            cx /= C.u.size(); cy /= C.u.size();
            bool mine = fabsf(cx - E.cx) < (std::max)(E.radius * 2.0f, 0.02f) &&
                        cy > E.vTop - 0.01f && cy < E.rootY + 0.01f;
            if (!mine) continue;
            if (C.kind == swayrecog::CK_Trunk) hasTrunk = true;
            if (C.kind == swayrecog::CK_Crown) hasCrown = true;
        }
        if (hasTrunk) trunkCrownF++;
        if (!hasCrown) trunkNoCrown++;
    }
    printf(_("  树实体=%d 有干曲线=%d 无冠曲线=%d\n"),
           (int)res.entities.size(), trunkCrownF, trunkNoCrown);
    if (trunkNoCrown > 0) {
        printf(_("  [FAIL] %d 个树实体缺少树冠封闭曲线 (物理数据不完整)\n"),
               trunkNoCrown);
        fails++;
    }
    int blades = 0, branches = 0;
    for (const auto& C : res.curves) {
        if (C.kind == swayrecog::CK_Blade) blades++;
        if (C.kind == swayrecog::CK_WillowBranch) branches++;
    }
    printf(_("  草叶曲线=%d 柳枝曲线=%d\n"), blades, branches);
    if (blades == 0 && cg > 400) {
        printf(_("  [FAIL] 草地无草叶曲线\n"));
        fails++;
    }
    if (res.validationFails > 0) {
        printf(_("  [FAIL] 数值校验失败 %d 条:\n%s"), res.validationFails,
               res.failSummary.c_str());
        fails += res.validationFails > 20 ? 20 : res.validationFails;
    }

    // ── 导出 ──
    std::string pngPath = workDir + "\\temp\\trees-grasses.png";
    std::string jsonPath = workDir + "\\temp\\sway_recog.json";
    if (swayrecog::exportOverlay(res, img.pixels->data(), img.w, img.h,
                                 pngPath.c_str()))
        printf(_("  叠加图: %s\n"), pngPath.c_str());
    else {
        printf(_("  [FAIL] 叠加图导出失败\n"));
        fails++;
    }
    if (swayrecog::exportJson(res, imgPath.c_str(), jsonPath.c_str()))
        printf(_("  JSON: %s\n"), jsonPath.c_str());

    printf(fails == 0 ? _("  == PASS ==\n") : _("  == FAIL (%d) ==\n"), fails);
    dev->Release();
    ctx->Release();
    swayrecog::shutdown();
    return fails;
}

#endif // FCC_USE_DX11
