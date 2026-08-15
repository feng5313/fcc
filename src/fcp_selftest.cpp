// ============================================================================
// fcp_selftest.cpp — FCP 格式自测 (纯 CPU)
// 动画fcp保存/加载往返 + 多层(>64有损q95 / ≤64无损精确) + 旧WebP兼容
// 由 main_dx11.cpp --fcp-selftest 调用
// ============================================================================
#include "selftest_runner.h"
#include "fcp_format.h"
#include "image_save.h"   // cliPrint
#include "log.h"

#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

int fcpSelftestMain(const std::string& workDir) {
    using namespace fcp;
    int fails = 0;
    auto pass = [&](const char* name) { cliPrint("[fcp-selftest] PASS: %s\n", name); };
    auto fail = [&](const char* name, const char* why) {
        fails++;
        cliPrint("[fcp-selftest] FAIL: %s — %s\n", name, why);
    };
    std::string tmp = workDir.empty() ? ".peng_st_" : (workDir + "/.peng_st_");
    auto tmpPath = [&](const char* suffix) { return tmp + suffix; };

    // ---- 1. 动画fcp往返 ----
    {
        const int W = 96, H = 96, N = 3;
        std::vector<FcpLayerInfo> layers(N);
        for (int f = 0; f < N; f++) {
            auto& l = layers[f];
            l.name = "frame" + std::to_string(f);
            l.fccType = "normal";
            l.w = W; l.h = H;
            l.rgba.resize((size_t)W * H * 4);
            for (int y = 0; y < H; y++)
                for (int x = 0; x < W; x++) {
                    size_t i = ((size_t)y * W + x) * 4;
                    l.rgba[i + 0] = (uint8_t)(f * 60);
                    l.rgba[i + 1] = (uint8_t)((x * 2) % 256);
                    l.rgba[i + 2] = (uint8_t)((y * 2) % 256);
                    l.rgba[i + 3] = 255;
                }
            l.isAnimationFrame = true;
            l.animFrameIdx = f;
            l.frameDurationSec = (f == 1) ? 0.2 : 0.1;
            l.frameInterp = (f == 1) ? 1 : 0;
        }
        FcpAnimSettings anim;
        anim.enabled = true;
        anim.fps = 12.0;
        anim.interpolation = 1;

        std::string p = tmpPath("anim.fcp");
        if (!saveFcpFile(p, W, H, layers, "", 95.f, &anim)) {
            fail("anim-save", "saveFcpFile false");
        } else {
            FcpDocument doc;
            if (!loadFcp(p, doc)) {
                fail("anim-load", "loadFcp false");
            } else {
                bool ok = doc.anim.enabled &&
                          std::abs(doc.anim.fps - 12.0) < 0.01 &&
                          doc.anim.interpolation == 1 &&
                          doc.layers.size() == N;
                if (!ok)
                    cliPrint("[fcp-selftest] anim diag: enabled=%d fps=%.3f interp=%d layers=%zu\n",
                             doc.anim.enabled ? 1 : 0, doc.anim.fps, doc.anim.interpolation,
                             doc.layers.size());
                double worstAvg = 0;
                for (int f = 0; ok && f < N; f++) {
                    auto& l = doc.layers[f];
                    double wantDur = (f == 1) ? 0.2 : 0.1;
                    if (!l.isAnimationFrame || l.animFrameIdx != f ||
                        std::abs(l.frameDurationSec - wantDur) > 0.005 ||
                        l.w != W || l.h != H) {
                        cliPrint("[fcp-selftest] anim diag L%d: animFrame=%d idx=%d dur=%.3f size=%dx%d\n",
                                 f, l.isAnimationFrame ? 1 : 0, l.animFrameIdx,
                                 l.frameDurationSec, l.w, l.h);
                        ok = false; break;
                    }
                    double sum = 0;
                    for (int i = 0; i < W * H * 4; i += 4)
                        sum += std::abs((int)l.rgba[i] - f * 60) +
                               std::abs((int)l.rgba[i + 1] - (int)(((i / 4) % W) * 2));
                    double avg = sum / ((double)W * H * 2);
                    worstAvg = std::max(worstAvg, avg);
                    if (avg > 8.0) {
                        cliPrint("[fcp-selftest] anim diag L%d: avgDiff=%.2f\n", f, avg);
                        ok = false; break;
                    }
                }
                (void)worstAvg;
                if (ok) pass("anim fcp roundtrip (seq/fps/interp/dur/content)");
                else fail("anim-verify", "anim attributes or content mismatch");
            }
        }
        remove(p.c_str());
    }

    // ---- 2. 多层fcp: >64 有损 + ≤64 无损 ----
    {
        const int W = 100, H = 100;
        std::vector<FcpLayerInfo> layers(2);
        layers[0].name = "big";
        layers[0].fccType = "normal";
        layers[0].w = W; layers[0].h = H;
        layers[0].rgba.resize((size_t)W * H * 4);
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++) {
                size_t i = ((size_t)y * W + x) * 4;
                layers[0].rgba[i + 0] = (uint8_t)((x * 2) % 256);
                layers[0].rgba[i + 1] = (uint8_t)((y * 2) % 256);
                layers[0].rgba[i + 2] = 100;
                layers[0].rgba[i + 3] = 255;
            }
        const int SW = 48, SH = 48; // ≤64: 必须无损
        layers[1].name = "small";
        layers[1].fccType = "normal";
        layers[1].w = SW; layers[1].h = SH;
        layers[1].rgba.resize((size_t)SW * SH * 4);
        for (int y = 0; y < SH; y++)
            for (int x = 0; x < SW; x++) {
                size_t i = ((size_t)y * SW + x) * 4;
                layers[1].rgba[i + 0] = (uint8_t)(x * 5);
                layers[1].rgba[i + 1] = (uint8_t)(y * 5);
                layers[1].rgba[i + 2] = (uint8_t)((x ^ y) * 5);
                layers[1].rgba[i + 3] = 255;
            }
        std::string p = tmpPath("multi.fcp");
        if (!saveFcpFile(p, W, H, layers, "", 95.f)) {
            fail("multi-save", "saveFcpFile false");
        } else {
            FcpDocument doc;
            if (!loadFcp(p, doc) || doc.layers.size() != 2) {
                fail("multi-load", "loadFcp false or layer count");
            } else {
                auto& big = doc.layers[0];
                double sum = 0;
                for (int i = 0; i < W * H * 4; i += 4)
                    for (int c = 0; c < 3; c++)
                        sum += std::abs((int)big.rgba[i + c] - (int)layers[0].rgba[i + c]);
                double avg = sum / ((double)W * H * 3);
                // 小层(≤64)在保存时保持原尺寸48x48; 加载端Krita画布化
                // (fcp_format.cpp parseLayeredImpl)会铺到画布100x100(透明填充)。
                // 无损语义断言: 左上48x48区域逐字节一致, 其余全透明
                auto& smallL = doc.layers[1];
                bool exact = (smallL.w == W && smallL.h == H);
                if (exact) {
                    for (int y = 0; y < SH && exact; y++)
                        for (int x = 0; x < SW; x++) {
                            size_t si = ((size_t)y * SW + x) * 4;
                            size_t di = ((size_t)y * W + x) * 4;
                            if (smallL.rgba[di] != layers[1].rgba[si] ||
                                smallL.rgba[di + 1] != layers[1].rgba[si + 1] ||
                                smallL.rgba[di + 2] != layers[1].rgba[si + 2] ||
                                smallL.rgba[di + 3] != layers[1].rgba[si + 3]) {
                                exact = false; break;
                            }
                        }
                    // 48x48 之外必须全透明(0,0,0,0)
                    for (int y = 0; y < H && exact; y++)
                        for (int x = 0; x < W; x++) {
                            if (x < SW && y < SH) continue;
                            size_t di = ((size_t)y * W + x) * 4;
                            if (smallL.rgba[di] || smallL.rgba[di + 1] ||
                                smallL.rgba[di + 2] || smallL.rgba[di + 3]) {
                                exact = false; break;
                            }
                        }
                }
                cliPrint("[fcp-selftest] multi: big avgDiff=%.3f, small exact=%d\n",
                         avg, exact ? 1 : 0);
                if (avg > 4.0) fail("multi-big", "lossy q95 avgDiff too high");
                else if (!exact) fail("multi-small", "small layer NOT lossless");
                else pass("multi-layer fcp (q95 lossy + <=64 lossless exact)");
            }
        }
        remove(p.c_str());
    }

    cliPrint(fails == 0 ? "[fcp-selftest] ALL PASS\n" : "[fcp-selftest] %d FAILED\n", fails);
    return fails;
}
