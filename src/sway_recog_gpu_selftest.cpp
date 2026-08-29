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

// stb_image_write 实现体在 image_save.cpp (诊断 mask 可视化导出)
extern "C" int stbi_write_png(char const* filename, int w, int h, int comp,
                              const void* data, int stride_in_bytes);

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

/// 从图像内容生成植被 mask (自测夹具, 模拟高质量手绘线框):
/// 像素级 色度+纹理 双判据 (#1694 fb审计: 湖面绿褐水/远山青雾色度与植被
/// 不可分 — dom>14 会把湖面/雾霭全收进 mask → forest 54.6% 垃圾):
///   色度: 绿优势 g-0.5(r+b)>14 且 g≥b-4 (排除青色水/天/雪影) 且 lum<246
///   纹理: 3×3 绿优势 range>8 (水面倒影/雾霭平滑渐变 vs 树冠/草斑驳纹理)
/// 格级: 可信植被像素占比≥20% 且≥8样本才置位 (旧版≥3像素太宽松)
///   F/G 分类: 格内可信像素平均亮度<150=森林(暗冠) 否则草地(受光)
void buildVegetationMasks(const uint8_t* px, int pw, int ph,
                          std::vector<uint8_t>& maskF,
                          std::vector<uint8_t>& maskG, int mres) {
    maskF.assign((size_t)mres * mres, 0);
    maskG.assign((size_t)mres * mres, 0);
    // ── 像素级可信判定 ──
    std::vector<int16_t> grn((size_t)pw * ph), gmb((size_t)pw * ph);
    for (int y = 0; y < ph; y++) {
        const uint8_t* row = px + (size_t)y * pw * 4;
        for (int x = 0; x < pw; x++) {
            int r = row[x * 4 + 0], g = row[x * 4 + 1], b = row[x * 4 + 2];
            grn[(size_t)y * pw + x] = (int16_t)(2 * g - r - b);  // 2×绿优势
            gmb[(size_t)y * pw + x] = (int16_t)(g - b);
        }
    }
    std::vector<uint8_t> veg((size_t)pw * ph, 0), lumV((size_t)pw * ph, 0),
        lumAll((size_t)pw * ph, 0);
    std::vector<std::vector<long long>> gisHist(4);   // 绿强度直方图 (校准诊断)
    for (int y = 0; y < ph; y++) {
        const uint8_t* row = px + (size_t)y * pw * 4;
        for (int x = 0; x < pw; x++) {
            size_t i = (size_t)y * pw + x;
            int r = row[x * 4 + 0], g = row[x * 4 + 1], b = row[x * 4 + 2];
            int lum = (r * 77 + g * 150 + b * 29) >> 8;
            lumAll[i] = (uint8_t)lum;
            // 陆地盒判定 (#1694: 夹具=用户线框 — 盒内=用户画的线框, 植被判据
            //   放宽, 远处偏蓝暗针叶林 (绿优势 10-22, 纹理弱) 也要入格, 否则
            //   线框内大片林区无任何物理数据; 盒外=水面/天空, 保持严格门防
            //   倒影/雾霭/浪花误检)
            float fu = (float)x / pw * 100.0f, fv = (float)y / ph * 100.0f;
            bool inLandBox =
                (fu < 34.0f && fv >= 15.0f && fv < 49.5f) ||   // 左坡林
                (fu >= 28.0f && fu < 88.0f && fv >= 30.0f &&
                 fv < 49.0f) ||                                // 对岸带
                (fu >= 62.0f && fv >= 5.0f && fv < 49.0f) ||   // 右坡林
                (fu >= 18.0f &&
                 fv >= (fu < 40.0f ? 92.0f
                                    : (fu < 73.0f ? 87.0f : 76.5f)));
            int grnNeed = inLandBox ? 14 : 28;       // 绿优势 (半值)
            int texBase = inLandBox ? 8 : 12;        // 纹理基础阈
            if (grn[i] < grnNeed) continue;
            // 青色/青相门仅盒外需要 (水/绿松石保护): 陆地盒内远林被大气透视
            //   蓝移 (g-b 中位 -17, 实测右坡远带) — 盒多边形已排除水面, 蓝调
            //   暗林冠必须放行 (#1694 右坡远带 0% 覆盖根因)
            if (!inLandBox) {
                if (gmb[i] < 12) continue;           // 青色主导 (水/绿松石浅滩)
                if (b > r && 2 * b > r + g) continue;    // 青绿色相 (浅滩绿水)
            }
            // 绿强度分布统计 (区域校准: 直方图 bin=5, 范围 0..49)
            {
                float u = (float)x / pw, v = (float)y / ph;
                int reg = -1;
                if (u < 0.35f && v >= 0.55f && v < 0.75f) reg = 0;      // 左倒影
                else if (u < 0.30f && v >= 0.25f && v < 0.45f) reg = 1; // 左坡真林
                else if (u >= 0.55f && v >= 0.78f) reg = 2;             // 前景草
                else if (u >= 0.40f && u < 0.80f && v >= 0.40f &&
                         v < 0.48f) reg = 3;                            // 对岸
                if (reg >= 0 && gisHist[reg].size() < 4000000) {
                    int mx2 = (std::max)(r, (std::max)(g, b));
                    int mn2 = (std::min)(r, (std::min)(g, b));
                    float sat = mx2 > 0 ? (float)(mx2 - mn2) / mx2 : 0.0f;
                    int gs = (int)(grn[i] * 0.5f * sat);
                    if (gs < 0) gs = 0;
                    if (gs > 49) gs = 49;
                    if ((int)gisHist[reg].size() <= gs / 5)
                        gisHist[reg].resize(gs / 5 + 1, 0);
                    gisHist[reg][gs / 5]++;
                }
            }
            if (lum > 246) continue;                 // 过曝天空
            int mn = 32767, mxv = -32768;            // 3×3 绿优势 range (纹理)
            for (int dy = -1; dy <= 1; dy++)
                for (int dx = -1; dx <= 1; dx++) {
                    int xx = x + dx, yy = y + dy;
                    xx = xx < 0 ? 0 : (xx >= pw ? pw - 1 : xx);
                    yy = yy < 0 ? 0 : (yy >= ph ? ph - 1 : yy);
                    int gv = grn[(size_t)yy * pw + xx];
                    mn = gv < mn ? gv : mn;
                    mxv = gv > mxv ? gv : mxv;
                }
            // 纹理阈亮度自适应 (与 GPU slotBit 同步, 阈略宽保 ⊇GPU):
            //   暗森林(40)→range≥6; 亮草(150)→range≥15; 云雪(240)→range≥24
            int ampNeed = (std::max)(texBase, lum * 14 / 100);
            if (mxv - mn < ampNeed) continue;        // 平滑 (水面/雾霭) → 非植被
            veg[i] = 1;
            lumV[i] = (uint8_t)lum;
        }
    }
    // ── 格级判定: 可信像素占比 (每格 ≈ 8×5 原图采样) ──
    std::vector<int> accN((size_t)mres * mres, 0), accV((size_t)mres * mres, 0),
        accL((size_t)mres * mres, 0), accD((size_t)mres * mres, 0),
        accAllL((size_t)mres * mres, 0);
    for (int y = 0; y < ph; y++)
        for (int x = 0; x < pw; x++) {
            size_t i = (size_t)y * pw + x;
            int my = y * mres / ph, mx = x * mres / pw;
            size_t g = (size_t)my * mres + mx;
            accN[g]++;
            accAllL[g] += lumAll[(size_t)y * pw + x];
            if (!veg[i]) continue;
            accV[g]++;
            accL[g] += lumV[i];
            accD[g] += grn[i];                       // 2×绿优势 (绿度条件用)
        }
    // ── 草甸上缘 (格坐标, 与"用户线框先验"块共用) ──
    auto vTopMeadow = [](int gx, int mres) {
        float u = 100.0f * gx / mres;
        if (u < 18.0f) return 100.0f;            // 水下 — 不入线框
        if (u < 40.0f) return 92.0f;
        if (u < 73.0f) return 87.0f;
        return 76.5f;
    };
    for (size_t i = 0; i < (size_t)mres * mres; i++) {
        // 格级占比不设硬门 (#1694: 像素级已4重过滤 — dom/青色/teal/纹理;
        // 格门过严会让 GPU slotBit 像素落在未置位格 → 轮廓校验落空);
        // ≥5样本 + 孤立格清除兜底
        if (accV[i] < 5) continue;
        int gx = (int)(i % mres), gy = (int)(i / mres);
        float gu = 100.0f * gx / mres, gv = 100.0f * gy / mres;
        // F/G 分槽 = 用户线框先验 (#1694 风主: "严格在线框范围内识别";
        //   亮度判据 mL<150 是内容猜测, 会把 亮冠→G(森林里长草) 暗草甸→F
        //   (草甸里长树) — 语义全错)。夹具=认真用户: 森林盒画树林线框,
        //   草甸多边形画草地线框, 线框外不画。
        bool forestBox =
            (gu < 34.0f && gv >= 15.0f && gv < 49.5f) ||   // 左坡林
            (gu >= 28.0f && gu < 88.0f && gv >= 30.0f &&
             gv < 49.0f) ||                                // 对岸带
            (gu >= 62.0f && gv >= 5.0f && gv < 49.0f);     // 右坡林
        bool meadowBox = gu >= 18.0f && gv >= vTopMeadow(gx, mres);
        if (forestBox)
            maskF[i] = 255;
        else if (meadowBox)
            maskG[i] = 255;
    }
    // ── 倒影/水体带抑制 (#1694 三轮: 水中倒影/水下植被物理上不摆动 — 线框
    //   只标真实植被)。像素级行统计: 行内暗非植被像素>35% 且 veg<50% = 水体
    //   行 (前景草带/真林带 veg 高自然豁免); 连续 ≥10 水体行 = 水体带 →
    //   带内 mask 全清 ──
    {
        std::vector<int> rowDark(mres, 0), rowVeg(mres, 0), rowTot(mres, 0);
        for (int y = 0; y < ph; y++) {
            int my = y * mres / ph;
            for (int x = 0; x < pw; x++) {
                size_t i = (size_t)y * pw + x;
                rowTot[my]++;
                if (veg[i]) rowVeg[my]++;
                else if (lumAll[i] < 130) rowDark[my]++;
            }
        }
        std::vector<uint8_t> waterRow(mres, 0);
        for (int my = 0; my < mres; my++)
            if (rowTot[my] && rowVeg[my] * 2 < rowTot[my] &&
                rowDark[my] * 20 > rowTot[my] * 7)
                waterRow[my] = 1;
        // 水线以下深度清 (#1694: 纯水锚带(dark>65%)下方 56 行 = 倒影/近岸
        //   滩涂区 — 线框外区域, 水中物不摆动; 前景植被带距锚 >60 行不受影响)
        int wTop = -1, wBot = -1;
        for (int my = 0; my < mres; my++) {
            bool anchor = rowTot[my] && rowDark[my] * 20 > rowTot[my] * 13;
            if (anchor && wTop < 0) {
                wTop = my;
                wBot = my;
            } else if (anchor && my == wBot + 1) {
                wBot = my;                                   // 连续锚带扩展
            }
        }
        if (wBot >= 0) {
            int yEnd = (std::min)(mres, wBot + 57);
            for (int my = wBot; my < yEnd; my++)
                for (int xx = 0; xx < mres; xx++) {
                    size_t j = (size_t)my * mres + xx;
                    maskF[j] = 0;
                    maskG[j] = 0;
                }
        }
    }
    // ── 碎块清除 (#8104: 线框=用户意图 — 用户不会在滩涂碎草上画零散小块;
    //   碎格上的实体轮廓必然跨线框空隙, 违反"线框外无物理数据") ──
    {
        std::vector<uint8_t> alive((size_t)mres * mres, 0);
        std::vector<int> queue;
        queue.reserve((size_t)mres * mres);
        for (size_t s = 0; s < (size_t)mres * mres; s++) {
            if (alive[s] || !(maskF[s] || maskG[s])) continue;
            queue.clear();
            queue.push_back((int)s);
            alive[s] = 1;
            std::vector<int> comp;
            comp.push_back((int)s);
            for (size_t qi = 0; qi < queue.size(); qi++) {
                int c = queue[qi];
                int cx = c % mres, cy = c / mres;
                const int dx4[4] = {1, -1, 0, 0};
                const int dy4[4] = {0, 0, 1, -1};
                for (int d = 0; d < 4; d++) {
                    int nx = cx + dx4[d], ny = cy + dy4[d];
                    if (nx < 0 || ny < 0 || nx >= mres || ny >= mres) continue;
                    int ni = ny * mres + nx;
                    if (alive[ni] || !(maskF[ni] || maskG[ni])) continue;
                    alive[ni] = 1;
                    queue.push_back(ni);
                    comp.push_back(ni);
                }
            }
            if (comp.size() < 14)                    // 碎块: <14 格
                for (int ci : comp) {
                    maskF[ci] = 0;
                    maskG[ci] = 0;
                }
        }
    }
    // ── 用户线框先验 (#8104 复审: 内容判据对 斜水线倒影带/浅水焦散/水下草滩
    //   失效 — 行级水体抑制只能处理水平水带)。夹具=模拟认真用户画线框: 线框只
    //   框 真实陆生植被 (风中摆动物理才有意义), 湖面/倒影/水下水草不入线框。
    //   陆地布局 = 原图多模态勘察 (03529 Maroon Bells, u,v %):
    //     左坡林 u0-34/v15-49.5 (左水线 v≈49.2-50)
    //     对岸带 u28-88/v30-49  (远岸水线 v≈43-48)
    //     右坡林 u62-100/v5-49  (右水线 v≈43-48, 上部裸岩仅稀疏灌丛)
    //     前景草甸 下缘斜线: u18-40→v92起 (露滩), u40-73→v87, u73-100→v76.5
    //     u<18 左下角 = 水下草滩+浅水焦散 → 全排除
    {
        for (int gy = 0; gy < mres; gy++)
            for (int gx = 0; gx < mres; gx++) {
                size_t i = (size_t)gy * mres + gx;
                if (!maskF[i] && !maskG[i]) continue;
                float u = 100.0f * gx / mres;
                float v = 100.0f * gy / mres;
                bool land =
                    (u < 34.0f && v >= 15.0f && v < 49.5f) ||   // 左坡林
                    (u >= 28.0f && u < 88.0f && v >= 30.0f &&
                     v < 49.0f) ||                              // 对岸带
                    (u >= 62.0f && v >= 5.0f && v < 49.0f) ||   // 右坡林
                    (u >= 18.0f && v >= vTopMeadow(gx, mres));  // 前景草甸
                if (!land) {
                    maskF[i] = 0;
                    maskG[i] = 0;
                }
            }
    }
    // 绿强度分布 (校准: 各区域 P10/P50/P90)
    for (int reg = 0; reg < 4; reg++) {
        static const char* rn[4] = { "左倒影", "左坡真林", "前景草", "对岸" };
        long long tot = 0;
        for (int b = 0; b < (int)gisHist[reg].size(); b++) tot += gisHist[reg][b];
        if (!tot) continue;
        long long c10 = tot * 10 / 100, c50 = tot * 50 / 100,
                  c90 = tot * 90 / 100;
        int p10 = 0, p50 = 0, p90 = 0;
        long long acc = 0;
        for (int b = 0; b < (int)gisHist[reg].size(); b++) {
            acc += gisHist[reg][b];
            if (!p10 && acc >= c10) p10 = b * 5 + 2;
            if (!p50 && acc >= c50) p50 = b * 5 + 2;
            if (acc >= c90) { p90 = b * 5 + 2; break; }
        }
        printf(_("  绿强度[%s]: P10=%d P50=%d P90=%d (n=%lld)\n"), rn[reg], p10,
               p50, p90, tot);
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

/// 夹具 mask 诊断可视化 (暗化原图 + F深绿/G亮绿半透明覆盖) — 审计夹具质量
void exportMaskDiag(const PixelData& img, const std::vector<uint8_t>& maskF,
                    const std::vector<uint8_t>& maskG, int mres,
                    const std::string& path) {
    std::vector<uint8_t> out(img.pixels->data(),
                             img.pixels->data() + (size_t)img.w * img.h * 4);
    for (size_t i = 0; i < out.size(); i += 4)
        for (int k = 0; k < 3; k++) out[i + k] = (uint8_t)(out[i + k] * 35 / 100);
    for (int y = 0; y < img.h; y++)
        for (int x = 0; x < img.w; x++) {
            int mf = maskF[(size_t)(y * mres / img.h) * mres + x * mres / img.w];
            int mg = maskG[(size_t)(y * mres / img.h) * mres + x * mres / img.w];
            if (!mf && !mg) continue;
            uint8_t* p = &out[((size_t)y * img.w + x) * 4];
            p[0] = (uint8_t)(p[0] * 0.5f + (mf ? 0 : 100) * 0.5f);
            p[1] = (uint8_t)(p[1] * 0.5f + (mf ? 190 : 255) * 0.5f);
            p[2] = (uint8_t)(p[2] * 0.5f + (mf ? 70 : 130) * 0.5f);
        }
    stbi_write_png(path.c_str(), img.w, img.h, 4, out.data(), img.w * 4);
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
    // 夹具诊断可视化 (审计误检: 天空/湖面不应有覆盖)
    std::string diagPath = workDir + "\\temp\\diag_sway_mask.png";
    exportMaskDiag(img, maskF, maskG, 256, diagPath);
    printf(_("  夹具诊断图: %s\n"), diagPath.c_str());
    // 区域覆盖诊断 (百分比 u,v): 精确定位倒影/水面泄漏
    auto regionCnt = [&](const char* name, int u0, int v0, int u1, int v1) {
        const int MR = 256;
        int f = 0, g = 0, n = 0;
        for (int y = v0 * MR / 100; y < v1 * MR / 100; y++)
            for (int x = u0 * MR / 100; x < u1 * MR / 100; x++) {
                size_t i = (size_t)y * MR + x;
                n++;
                f += maskF[i] ? 1 : 0;
                g += maskG[i] ? 1 : 0;
            }
        printf(_("  区域[%s]: F=%.1f%% G=%.1f%%\n"), name, 100.0 * f / n,
               100.0 * g / n);
    };
    regionCnt("左倒影u0-35/v55-75", 0, 55, 35, 75);
    regionCnt("湖心u40-70/v52-72", 40, 52, 70, 72);
    regionCnt("前景草u55-100/v78-100", 55, 78, 100, 100);
    regionCnt("左坡真林u0-30/v25-45", 0, 25, 30, 45);
    regionCnt("对岸带u40-80/v40-48", 40, 40, 80, 48);
    regionCnt("左滩u0-30/v55-90", 0, 55, 30, 90);

    // ── GPU 识别 ──
    swayrecog::setDiagLabelPath(
        (workDir + "\\temp\\diag_sway_label.png").c_str());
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
    int trunkCrownF = 0, trunkNoCrown = 0, entF = 0, entG = 0;
    for (const auto& E : res.entities) (E.isForest ? entF : entG)++;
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
    printf(_("  树实体=%d 草实体=%d 有干曲线=%d 无冠曲线=%d\n"),
           entF, entG, trunkCrownF, trunkNoCrown);
    if (trunkNoCrown > 0) {
        printf(_("  [FAIL] %d 个树实体缺少树冠封闭曲线 (物理数据不完整)\n"),
               trunkNoCrown);
        fails++;
    }
    int blades = 0, branches = 0, crownBez = 0, crownBadBez = 0;
    for (const auto& C : res.curves) {
        if (C.kind == swayrecog::CK_Blade) {
            blades++;
            if (C.halfW.empty()) crownBadBez++;       // 草必须有宽度数据
        }
        if (C.kind == swayrecog::CK_WillowBranch) branches++;
        if (C.kind == swayrecog::CK_Crown) {
            // #8104: 树冠 = 1条闭合贝塞尔曲线 (PCA椭圆; 0.85=冠空腔容差)
            if (C.closed && !C.bez.empty() && C.bezNearRatio >= 0.85f)
                crownBez++;
            else
                crownBadBez++;
        }
    }
    printf(_("  草叶曲线=%d 柳枝曲线=%d 冠闭合贝塞尔=%d 异常=%d\n"), blades,
           branches, crownBez, crownBadBez);
    if (branches != 0) {
        printf(_("  [FAIL] 柳枝识别应已放弃 (残留 %d 条)\n"), branches);
        fails++;
    }
    if (crownBadBez > 0) {
        printf(_("  [FAIL] %d 条树冠非闭合贝塞尔/草叶缺宽度\n"), crownBadBez);
        fails++;
    }
    if (blades == 0 && cg > 400) {
        printf(_("  [FAIL] 草地无草叶曲线\n"));
        fails++;
    }

    // ── 区域语义断言 (#1694 风主: 严格在线框范围内 一根一根草/一棵一棵树) ──
    //   夹具=用户线框: 森林盒=树林线框 (只许树), 草甸多边形=草地线框 (只许草)
    auto inMeadow = [](float u100, float v100) {
        if (u100 < 18.0f) return false;
        float vt = u100 < 40.0f ? 92.0f : (u100 < 73.0f ? 87.0f : 76.5f);
        return v100 >= vt - 0.5f;                // 0.5% 容差 (边缘格)
    };
    int grassOut = 0;
    for (const auto& E : res.entities) {
        if (E.isForest) continue;
        if (!inMeadow(E.cx * 100.0f, E.rootY * 100.0f)) grassOut++;
    }
    int meadowBlades = 0;
    for (const auto& C : res.curves) {
        if (C.kind != swayrecog::CK_Blade) continue;
        float cmx = 0, cmy = 0;
        for (size_t k = 0; k < C.u.size(); k++) {
            cmx += C.u[k];
            cmy += C.v[k];
        }
        if (inMeadow(cmx / C.u.size() * 100.0f,
                     cmy / C.u.size() * 100.0f))
            meadowBlades++;
    }
    printf(_("  草甸外草实体=%d 草甸内草叶=%d 树实体=%d (一棵一棵验收)\n"),
           grassOut, meadowBlades, entF);
    if (grassOut > 0) {
        printf(_("  [FAIL] %d 个草实体落在草地线框外 (森林/水面长草)\n"),
               grassOut);
        fails++;
    }
    if (meadowBlades < 30) {
        printf(_("  [FAIL] 草甸仅 %d 条草叶曲线 (<30 = 整片识别回归)\n"),
               meadowBlades);
        fails++;
    }
    if (entF > 0 && entF < 80) {
        printf(_("  [FAIL] 树实体仅 %d 棵 (<80 = 多棵并一实体回归)\n"), entF);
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
    // 审计版 (10% 网格坐标参考, 供多模态审计定位)
    std::string gridPath = workDir + "\\temp\\trees-grasses_grid.png";
    swayrecog::exportOverlay(res, img.pixels->data(), img.w, img.h,
                             gridPath.c_str(), true);
    printf(_("  审计图(带网格): %s\n"), gridPath.c_str());
    if (swayrecog::exportJson(res, imgPath.c_str(), jsonPath.c_str()))
        printf(_("  JSON: %s\n"), jsonPath.c_str());

    printf(fails == 0 ? _("  == PASS ==\n") : _("  == FAIL (%d) ==\n"), fails);
    dev->Release();
    ctx->Release();
    swayrecog::shutdown();
    return fails;
}

#endif // FCC_USE_DX11
