// ============================================================================
// fcp_anim_selftest.cpp — FCP 动画播放器自测 (纯 CPU, 无 GPU/UI)
// 覆盖:
//   1. 动画fcp往返: 帧数/尺寸/时长/插值属性 + 帧内容(背景+帧合成)
//   2. startFromFrame 起播位置
//   3. setPlaySubset 子集播放 + 循环边界
//   4. 帧插值输出 (linear 混合中间值)
//   5. loadFromSources 内存帧源合成 (编辑器预览路径)
//   6. isAnimatedFile 静态/动画判定
//   7. 非动画模式保存: 动画帧层单独编码(保留属性) + 静态合成不叠帧
// 由 main_dx11.cpp --fcp-anim-selftest 调用
// ============================================================================
#include "selftest_runner.h"
#include "fcp_format.h"
#include "fcp_anim_player.h"
#include "image_save.h"   // cliPrint
#include "log.h"

#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

int fcpAnimSelftestMain(const std::string& workDir) {
    using namespace fcp;
    int fails = 0;
    auto pass = [&](const char* name) { cliPrint("[fcp-anim-selftest] PASS: %s\n", name); };
    auto fail = [&](const char* name, const char* why) {
        fails++;
        cliPrint("[fcp-anim-selftest] FAIL: %s — %s\n", name, why);
    };
    std::string tmp = workDir.empty() ? ".peng_st_" : (workDir + "/.peng_st_");
    auto tmpPath = [&](const char* suffix) { return tmp + suffix; };

    const int W = 96, H = 96, N = 3;
    // 构建动画帧: 帧f纯色R=f*60; 背景层纯蓝(10,20,200)
    std::vector<FcpLayerInfo> layers(N + 1);
    layers[0].name = "bg";
    layers[0].fccType = "normal";
    layers[0].w = W; layers[0].h = H;
    layers[0].rgba.assign((size_t)W * H * 4, 0);
    for (int i = 0; i < W * H; i++) {
        layers[0].rgba[i * 4 + 0] = 10;
        layers[0].rgba[i * 4 + 1] = 20;
        layers[0].rgba[i * 4 + 2] = 200;
        layers[0].rgba[i * 4 + 3] = 255;
    }
    for (int f = 0; f < N; f++) {
        auto& l = layers[f + 1];
        l.name = "frame" + std::to_string(f);
        l.fccType = "normal";
        l.w = W; l.h = H;
        l.rgba.assign((size_t)W * H * 4, 0);
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++) {
                size_t i = ((size_t)y * W + x) * 4;
                l.rgba[i + 0] = (uint8_t)(80 + f * 50); // R 通道区分帧
                l.rgba[i + 1] = (uint8_t)x;
                l.rgba[i + 2] = (uint8_t)y;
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

    // ---- 1. 保存 + isAnimatedFile 判定 ----
    std::string p = tmpPath("anim.fcc");
    if (!saveFcpFile(p, W, H, layers, "", 95.f, &anim)) {
        fail("anim-save", "saveFcpFile false");
        return fails;
    }
    if (!FcpAnimPlayer::isAnimatedFile(p)) {
        fail("isAnimatedFile(anim)", _("应判定为动画"));
    } else {
        pass("isAnimatedFile(anim)");
    }

    // ---- 2. FcpAnimPlayer 加载 + 帧内容 ----
    {
        FcpAnimPlayer player;
        if (!player.load(p)) {
            fail("player-load", "load false");
        } else if (player.getFrameCount() != N) {
            char why[64];
            snprintf(why, sizeof(why), _("帧数%d≠%d"), player.getFrameCount(), N);
            fail("player-framecount", why);
        } else if (player.getWidth() != W || player.getHeight() != H) {
            fail("player-size", _("画布尺寸错误"));
        } else {
            // 首帧内容: 帧层不透明覆盖背景 → R=80, G=x, B=y
            const uint8_t* rgba = player.getFrameRGBA();
            int px = W / 2, py = H / 2;
            size_t i = ((size_t)py * W + px) * 4;
            bool ok = std::abs((int)rgba[i + 0] - 80) <= 6 &&
                      std::abs((int)rgba[i + 1] - px) <= 6 &&
                      std::abs((int)rgba[i + 2] - py) <= 6;
            if (!ok) {
                char why[96];
                snprintf(why, sizeof(why), _("首帧像素(%d,%d,%d)≠帧0"), rgba[i], rgba[i + 1], rgba[i + 2]);
                fail("player-frame0-content", why);
            } else {
                pass("player load/framecount/size/content");
            }
        }
    }

    // ---- 3. startFromFrame + 时长推进 ----
    {
        FcpAnimPlayer player;
        if (!player.load(p)) { fail("sff-load", "load false"); return fails; }
        player.startFromFrame(2);
        const uint8_t* rgba = player.getFrameRGBA();
        size_t i = ((size_t)(H / 2) * W + W / 2) * 4;
        if (std::abs((int)rgba[i + 0] - (80 + 2 * 50)) > 6) {
            char why[96];
            snprintf(why, sizeof(why), _("起播帧R=%d≠帧2(%d)"), rgba[i], 80 + 2 * 50);
            fail("startFromFrame", why);
        } else {
            pass("startFromFrame");
        }
        // 帧时长推进: 帧0 dur=0.1 → 0.12s后应到帧1
        player.startFromFrame(0);
        player.update(0.12);
        rgba = player.getFrameRGBA();
        i = ((size_t)(H / 2) * W + W / 2) * 4;
        if (std::abs((int)rgba[i + 0] - (80 + 50)) > 6) {
            char why[96];
            snprintf(why, sizeof(why), _("0.12s后R=%d应≈帧1(%d)"), rgba[i], 80 + 50);
            fail("frame-duration", why);
        } else {
            pass("frame duration advance");
        }
    }

    // ---- 4. setPlaySubset 子集播放 ----
    {
        FcpAnimPlayer player;
        if (!player.load(p)) { fail("subset-load", "load false"); return fails; }
        player.setPlaySubset({0, 2});
        if (player.getFrameCount() != 2) {
            char why[64];
            snprintf(why, sizeof(why), _("子集帧数%d≠2"), player.getFrameCount());
            fail("subset-count", why);
        } else {
            // 帧0(dur0.1)→帧2; 0.15s后应在帧2
            player.startFromFrame(0);
            player.update(0.15);
            const uint8_t* rgba = player.getFrameRGBA();
            size_t i = ((size_t)(H / 2) * W + W / 2) * 4;
            if (std::abs((int)rgba[i + 0] - (80 + 2 * 50)) > 6) {
                char why[96];
                snprintf(why, sizeof(why), _("子集0.15s后R=%d应≈帧2(%d)"), rgba[i], 80 + 2 * 50);
                fail("subset-advance", why);
            } else {
                // 帧2 dur=0.1 → 再0.12s循环回帧0
                player.update(0.12);
                rgba = player.getFrameRGBA();
                if (std::abs((int)rgba[i + 0] - 80) > 6) {
                    fail("subset-loop", _("子集循环未回帧0"));
                } else {
                    pass("play subset (advance+loop)");
                }
            }
        }
    }

    // ---- 5. 帧插值 (frame1 interp=linear, dur=0.2, 末尾30%混合) ----
    {
        FcpAnimPlayer player;
        if (!player.load(p)) { fail("interp-load", "load false"); return fails; }
        player.startFromFrame(1);
        // 推进到帧1的0.19s (dur 0.2, t=0.95 → 混合窗口 t>0.7)
        player.update(0.0); // 确保状态
        player.update(0.19);
        const uint8_t* rgba = player.getFrameRGBA();
        size_t i = ((size_t)(H / 2) * W + W / 2) * 4;
        int r1 = 80 + 1 * 50, r2 = 80 + 2 * 50;
        // t_norm=(0.19/0.2)=0.95 → 混合系数=(0.95-0.7)/0.3≈0.833
        double expect = r1 + (r2 - r1) * 0.833;
        if (std::abs((int)rgba[i + 0] - expect) > 8) {
            char why[96];
            snprintf(why, sizeof(why), _("插值R=%d 期望≈%.1f"), rgba[i], expect);
            fail("interp-linear", why);
        } else {
            pass("frame interpolation (linear blend)");
        }
    }

    // ---- 6. loadFromSources 内存帧源 ----
    {
        std::vector<uint8_t> bg((size_t)W * H * 4, 0);
        for (int j = 0; j < W * H; j++) {
            bg[j * 4 + 0] = 10; bg[j * 4 + 1] = 20; bg[j * 4 + 2] = 200; bg[j * 4 + 3] = 255;
        }
        // 帧层半透明红色 → 合成结果 R = mix(bg.R, 255, 0.5)
        std::vector<uint8_t> fr((size_t)W * H * 4, 0);
        for (int j = 0; j < W * H; j++) {
            fr[j * 4 + 0] = 255; fr[j * 4 + 1] = 0; fr[j * 4 + 2] = 0; fr[j * 4 + 3] = 128;
        }
        std::vector<FcpAnimPlayer::MemLayer> mfs(1);
        mfs[0].rgba = fr.data();
        mfs[0].durationSec = 0.1;
        mfs[0].interp = 0;
        FcpAnimPlayer player;
        if (!player.loadFromSources(bg.data(), W, H, mfs)) {
            fail("memsrc-load", "loadFromSources false");
        } else {
            const uint8_t* rgba = player.getFrameRGBA();
            size_t i = ((size_t)(H / 2) * W + W / 2) * 4;
            // alpha=128/255≈0.502: R = 255*0.502 + 10*0.498 ≈ 132.5
            int expectR = (int)(255 * (128 / 255.0) + 10 * (1 - 128 / 255.0));
            if (std::abs((int)rgba[i + 0] - expectR) > 3) {
                char why[96];
                snprintf(why, sizeof(why), _("合成R=%d 期望≈%d"), rgba[i], expectR);
                fail("memsrc-blend", why);
            } else {
                pass("loadFromSources blend");
            }
        }
    }

    // ---- 7. 非动画模式保存: 动画帧层单独编码 + 静态合成不叠帧 ----
    {
        std::string p2 = tmpPath("static.fcc");
        // anim=nullptr → 序列不打包, 动画帧层单独编码
        if (!saveFcpFile(p2, W, H, layers, "", 95.f, nullptr)) {
            fail("static-save", _("saveFcpFile(无anim) false"));
        } else if (FcpAnimPlayer::isAnimatedFile(p2)) {
            fail("isAnimatedFile(static)", _("非动画fcp误判为动画"));
        } else {
            FcpDocument doc;
            if (!loadFcp(p2, doc)) {
                fail("static-load", "loadFcp false");
            } else {
                // 动画帧属性保留 + 无共享序列src(各自layerN.webp/avif) #1624
                bool ok = doc.layers.size() == N + 1;
                for (int f = 1; ok && f <= N; f++) {
                    auto& l = doc.layers[f];
                    if (!l.isAnimationFrame) ok = false;
                    if (l.src.find("anim.webp") != std::string::npos) ok = false;
                    if (l.src.find("anim.avif") != std::string::npos) ok = false;
                }
                if (!ok) {
                    fail("static-attr", _("动画帧层属性/单独编码错误"));
                } else {
                    // 静态合成: 只含背景+首个动画帧(frame0), 不叠加frame1/2
                    std::vector<uint8_t> comp;
                    if (!compositeFcp(doc, comp)) {
                        fail("static-comp", "compositeFcp false");
                    } else {
                        size_t i = ((size_t)(H / 2) * W + W / 2) * 4;
                        // 首动画帧(frame0)不透明 → R=80; 若叠帧会变亮(frame1=130/frame2=180)
                        int wantR = 80 + 0 * 50;
                        if (std::abs((int)comp[i + 0] - wantR) > 8) {
                            char why[96];
                            snprintf(why, sizeof(why), _("静态合成R=%d应≈首帧(%d)"), comp[i], wantR);
                            fail("static-comp-content", why);
                        } else {
                            pass("non-anim save (per-frame encode + no stacking)");
                        }
                    }
                }
            }
        }
    }

    // 清理临时文件 (FCC_ST_KEEP=1 保留供看图模式端到端验证)
    if (!getenv("FCC_ST_KEEP")) {
        std::remove(p.c_str());
        std::remove(tmpPath("static.fcc").c_str());
    }

    if (fails == 0)
        cliPrint("[fcp-anim-selftest] ALL PASS\n");
    else
        cliPrint("[fcp-anim-selftest] %d FAIL\n", fails);
    return fails;
}
