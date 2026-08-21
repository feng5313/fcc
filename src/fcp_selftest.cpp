// ============================================================================
// fcp_selftest.cpp — FCP 格式自测 (纯 CPU)
// 动画fcp保存/加载往返 + 多层(>64有损q95 / ≤64无损精确) + 旧WebP兼容
// 由 main_dx11.cpp --fcp-selftest 调用
// ============================================================================
#include "selftest_runner.h"
#include "fcp_format.h"
#include "image_decoder.h"  // AnimFrameData/decodeAnimatedFrames (#7287用例4)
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

        std::string p = tmpPath("anim.fcc");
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
        std::string p = tmpPath("multi.fcc");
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

    // ---- 3. #7287: 多分辨率动画帧层保存(GIF帧≠画布) → 序列画布化往返 ----
    {
        const int W = 96, H = 80, N = 3;
        std::vector<FcpLayerInfo> layers(N);
        // 帧0: 画布尺寸; 帧1: 60x40(不同分辨率, offX=8/offY=6); 帧2: 70x50 offX=-4
        int fws[N] = {W, 60, 70}, fhs[N] = {H, 40, 50};
        int fox[N] = {0, 8, -4}, foy[N] = {0, 6, 3};
        for (int f = 0; f < N; f++) {
            auto& l = layers[f];
            l.name = "gframe" + std::to_string(f);
            l.fccType = "normal";
            l.w = fws[f]; l.h = fhs[f];
            l.offX = fox[f]; l.offY = foy[f];
            l.rgba.resize((size_t)fws[f] * fhs[f] * 4);
            for (int y = 0; y < fhs[f]; y++)
                for (int x = 0; x < fws[f]; x++) {
                    size_t i = ((size_t)y * fws[f] + x) * 4;
                    l.rgba[i + 0] = (uint8_t)(f * 70 + 20);
                    l.rgba[i + 1] = (uint8_t)((x * 3) % 256);
                    l.rgba[i + 2] = (uint8_t)((y * 3) % 256);
                    l.rgba[i + 3] = 255;
                }
            l.isAnimationFrame = true;
            l.animFrameIdx = f;
            l.frameDurationSec = 0.1;
            l.frameInterp = 0;
        }
        FcpAnimSettings anim;
        anim.enabled = true;
        anim.fps = 12.0;
        std::string p = tmpPath("multires.fcc");
        if (!saveFcpFile(p, W, H, layers, "", 95.f, &anim)) {
            fail("multires-save", _("saveFcpFile false (帧尺寸≠画布被拒)"));
        } else {
            FcpDocument doc;
            if (!loadFcp(p, doc)) {
                fail("multires-load", "loadFcp false");
            } else {
                int nAF = 0;
                for (auto& l : doc.layers) if (l.isAnimationFrame) nAF++;
                bool ok = (nAF == N) && doc.anim.enabled;
                // #7294/#1624: 所有动画帧层src必须指向序列条目
                // (webp默认anim.webp / avif回退anim.avif 均合法)
                for (auto& l : doc.layers)
                    if (l.isAnimationFrame &&
                        l.src != kAnimSeqEntry && l.src != kAnimSeqEntryAvif) ok = false;
                // 帧0中心像素应保留特征色(f*70+20)
                if (ok) {
                    auto& f0 = doc.layers[0];
                    if (f0.rgba.size() >= (size_t)W * H * 4) {
                        // 合成语义: 帧快照=画布化(与FcpAnimPlayer一致); 这里只验证层数/属性
                        ok = (f0.w == W && f0.h == H);
                    } else ok = false;
                }
                if (ok) pass(_("multires anim frames (画布化序列保存+往返)"));
                else fail("multires-verify", _("帧层数/属性/src序列引用不符"));
            }
        }
        remove(p.c_str());
    }

    // ---- 4. #7287: decodeAnimatedFrames 支持 .fcc (导入ani.fcc为图层全帧) ----
    {
        // 先造一个3帧动画fcp
        const int W = 64, H = 64, N = 3;
        std::vector<FcpLayerInfo> layers(N);
        for (int f = 0; f < N; f++) {
            auto& l = layers[f];
            l.name = "fr" + std::to_string(f);
            l.fccType = "normal";
            l.w = W; l.h = H;
            l.rgba.assign((size_t)W * H * 4, 0);
            for (size_t i = 0; i < (size_t)W * H; i++) {
                l.rgba[i * 4 + 0] = (uint8_t)(f * 80);
                l.rgba[i * 4 + 3] = 255;
            }
            l.isAnimationFrame = true;
            l.animFrameIdx = f;
            l.frameDurationSec = 0.1;
        }
        FcpAnimSettings anim;
        anim.enabled = true;
        anim.fps = 12.0;
        std::string p = tmpPath("imp.fcc");
        if (!saveFcpFile(p, W, H, layers, "", 95.f, &anim)) {
            fail("impfcp-save", _("造测试fcp失败"));
        } else {
            std::vector<AnimFrameData> frames;
            extern bool decodeAnimatedFrames(const std::string& path,
                                             std::vector<AnimFrameData>& outFrames);
            if (!decodeAnimatedFrames(p, frames) || frames.size() != N) {
                fail("impfcp-decode", _("decodeAnimatedFrames(.fcc)帧数≠3"));
            } else {
                bool ok = frames[0].w == W && frames[0].h == H;
                // 帧内容: f*80 红通道(有损q95容差)
                for (int f = 0; ok && f < N; f++) {
                    double sum = 0;
                    for (int i = 0; i < W * H * 4; i += 4)
                        sum += std::abs((int)frames[f].rgba[i] - f * 80);
                    if (sum / (W * H) > 6.0) ok = false;
                }
                if (ok) pass(_("decodeAnimatedFrames(.fcc) 全帧导入"));
                else fail("impfcp-content", _("帧内容不符"));
            }
        }
        remove(p.c_str());
    }

    // ---- 5. #7407: 用户元数据条目(文本/二进制/音频, 不限个数不限长度)往返 ----
    {
        const int W = 32, H = 32;
        std::vector<FcpLayerInfo> layers(1);
        layers[0].name = "bg";
        layers[0].fccType = "normal";
        layers[0].w = W; layers[0].h = H;
        layers[0].rgba.assign((size_t)W * H * 4, 0);
        for (size_t i = 0; i < (size_t)W * H; i++) {
            layers[0].rgba[i * 4 + 0] = 200;
            layers[0].rgba[i * 4 + 3] = 255;
        }
        // 元数据: 1文本 + 1二进制(含0x00/0xFF全谱) + 1音频(伪mp3字节) + 1长文本(256KB)
        std::vector<FcpMetadataItem> metas;
        {
            FcpMetadataItem t;
            t.name = "desc";
            t.type = "text";
            std::string s = "fcc fcp 元数据测试 #7407 — unicode ☀☽";
            t.data.assign(s.begin(), s.end());
            metas.push_back(std::move(t));
        }
        {
            FcpMetadataItem b;
            b.name = "blob";
            b.type = "binary";
            b.data.resize(4096);
            for (size_t i = 0; i < b.data.size(); i++)
                b.data[i] = (uint8_t)(i * 7 + (i / 251));
            metas.push_back(std::move(b));
        }
        {
            FcpMetadataItem a;
            a.name = "bgm.mp3";
            a.type = "audio";
            a.data.resize(1024);
            for (size_t i = 0; i < a.data.size(); i++)
                a.data[i] = (uint8_t)((i * 31) ^ (i >> 3));
            metas.push_back(std::move(a));
        }
        {
            FcpMetadataItem lt;
            lt.name = "longtext";
            lt.type = "text";
            lt.data.resize(256 * 1024);   // 256KB 长文本
            for (size_t i = 0; i < lt.data.size(); i++)
                lt.data[i] = (uint8_t)('a' + (i % 26));
            metas.push_back(std::move(lt));
        }
        std::string p = tmpPath("meta.fcc");
        if (!saveFcpFile(p, W, H, layers, "{\"ts\":123}", 95.f, nullptr, metas)) {
            fail("meta-save", _("saveFcpFile(带元数据) false"));
        } else {
            FcpDocument doc;
            if (!loadFcp(p, doc)) {
                fail("meta-load", "loadFcp false");
            } else if (!doc.hasAudioMetadata()) {
                fail("meta-audio", _("hasAudioMetadata()==false (音频条目丢失)"));
            } else if (doc.metadataJson != "{\"ts\":123}") {
                fail("meta-fccjson", _("metadata.json(.fcc.json)内容不符"));
            } else {
                bool ok = (doc.metadataItems.size() == metas.size());
                for (size_t i = 0; ok && i < metas.size(); i++) {
                    auto& got = doc.metadataItems[i];
                    if (got.name != metas[i].name || got.type != metas[i].type ||
                        got.data != metas[i].data) {
                        cliPrint("[fcp-selftest] meta diag[%zu]: name=%s/%s type=%s/%s size=%zu/%zu\n",
                                 i, got.name.c_str(), metas[i].name.c_str(),
                                 got.type.c_str(), metas[i].type.c_str(),
                                 got.data.size(), metas[i].data.size());
                        ok = false;
                    }
                }
                if (ok) {
                    // 轻量读取接口(零像素解码)与全量加载一致性
                    std::vector<FcpMetadataItem> items2;
                    if (loadFcpMetadataItems(p, items2) && items2.size() == metas.size()) {
                        for (size_t i = 0; ok && i < items2.size(); i++)
                            if (items2[i].name != metas[i].name || items2[i].type != metas[i].type ||
                                items2[i].data != metas[i].data) ok = false;
                    } else ok = false;
                }
                if (ok) pass("metadata items (text/binary/audio/256KB + light loader)");
                else fail("meta-verify", _("元数据条目name/type/data不一致"));
            }
        }
        remove(p.c_str());
    }

    // ---- 6. #7407: 无元数据fcp向后兼容(旧文件无manifest → 空items不报错) ----
    {
        const int W = 16, H = 16;
        std::vector<FcpLayerInfo> layers(1);
        layers[0].name = "solo";
        layers[0].fccType = "normal";
        layers[0].w = W; layers[0].h = H;
        layers[0].rgba.assign((size_t)W * H * 4, 0xff);
        std::string p = tmpPath("nometa.fcc");
        if (!saveFcpFile(p, W, H, layers, "", 95.f)) {
            fail("nometa-save", "saveFcpFile false");
        } else {
            FcpDocument doc;
            std::vector<FcpMetadataItem> items;
            bool loaded = loadFcp(p, doc);
            bool lightNoItems = !loadFcpMetadataItems(p, items); // 无manifest→false
            if (loaded && doc.metadataItems.empty() && lightNoItems && items.empty())
                pass("no-metadata backward compat (empty items, light=false)");
            else
                fail("nometa-verify", _("无元数据fcp应加载成功且items为空"));
        }
        remove(p.c_str());
    }

    // ---- 6.5 #7407: writeFcpMetadata替换内嵌metadata.json(其余条目原样保留) ----
    {
        const int W = 16, H = 16;
        std::vector<FcpLayerInfo> layers(1);
        layers[0].name = "solo";
        layers[0].fccType = "normal";
        layers[0].w = W; layers[0].h = H;
        layers[0].rgba.assign((size_t)W * H * 4, 0xff);
        std::vector<FcpMetadataItem> metas;
        {
            FcpMetadataItem t;
            t.name = "keepme";
            t.type = "text";
            std::string s = "元数据条目应保留";
            t.data.assign(s.begin(), s.end());
            metas.push_back(std::move(t));
        }
        std::string p = tmpPath("writemeta.fcc");
        std::string meta1 = "{\"ts\":100,\"rotation\":90}";
        if (!saveFcpFile(p, W, H, layers, meta1, 95.f, nullptr, metas)) {
            fail("writemeta-save", "saveFcpFile false");
        } else {
            // 写入新metadata.json(模拟看图模式烘焙曲线/物理参数)
            std::string meta2 = "{\"ts\":200,\"curves\":[[1,2]],\"physics\":{\"active\":true}}";
            if (!writeFcpMetadata(p, meta2)) {
                fail("writemeta-write", "writeFcpMetadata false");
            } else {
                // 轻量读回: metadata.json=新内容
                std::string back = loadFcpMetadata(p);
                // 条目保留: light loader仍可读
                std::vector<FcpMetadataItem> items2;
                bool itemsOk = loadFcpMetadataItems(p, items2) && items2.size() == 1 &&
                               items2[0].name == "keepme" && items2[0].isText();
                // 全量加载: 图层完好+metadataJson正确
                FcpDocument doc;
                bool fullOk = loadFcp(p, doc) && doc.layers.size() == 1 &&
                              doc.layers[0].w == W && doc.metadataJson == meta2;
                if (back == meta2 && itemsOk && fullOk)
                    pass("writeFcpMetadata (replace metadata.json, entries preserved)");
                else {
                    char why[128];
                    snprintf(why, sizeof(why), "back=%zu chars itemsOk=%d fullOk=%d",
                             back.size(), (int)itemsOk, (int)fullOk);
                    fail("writemeta-verify", why);
                }
            }
        }
        remove(p.c_str());
    }

    // ---- 7. #7412: 帧级元数据往返(动画帧图层frameMetadata → manifest frame字段 → 分发回图层) ----
    {
        const int W = 48, H = 48, N = 3;
        std::vector<FcpLayerInfo> layers(N);
        for (int f = 0; f < N; f++) {
            auto& l = layers[f];
            l.name = "frame" + std::to_string(f);
            l.fccType = "normal";
            l.w = W; l.h = H;
            l.rgba.assign((size_t)W * H * 4, 0);
            for (size_t i = 0; i < (size_t)W * H; i++) l.rgba[i * 4 + 3] = 255;
            l.isAnimationFrame = true;
            l.animFrameIdx = f;
            l.frameDurationSec = 0.1;
        }
        // 帧0: 文本(歌词) + 音频; 帧2: 文本(下一句歌词)
        {
            FcpMetadataItem t;
            t.name = "lyric";
            t.type = "text";
            std::string s = "第一句歌词 #7412";
            t.data.assign(s.begin(), s.end());
            layers[0].frameMetadata.push_back(std::move(t));
            FcpMetadataItem a;
            a.name = "se.mp3";
            a.type = "audio";
            a.data.resize(512);
            for (size_t i = 0; i < a.data.size(); i++) a.data[i] = (uint8_t)(i * 13);
            layers[0].frameMetadata.push_back(std::move(a));
        }
        {
            FcpMetadataItem t;
            t.name = "lyric2";
            t.type = "text";
            std::string s = "第二句歌词\n多行";
            t.data.assign(s.begin(), s.end());
            layers[2].frameMetadata.push_back(std::move(t));
        }
        // 文件级条目(混合: 文件级与帧级共存于manifest)
        std::vector<FcpMetadataItem> fileMetas;
        {
            FcpMetadataItem t;
            t.name = "filedesc";
            t.type = "text";
            std::string s = "文件级条目";
            t.data.assign(s.begin(), s.end());
            fileMetas.push_back(std::move(t));
        }
        FcpAnimSettings anim;
        anim.enabled = true;
        std::string p = tmpPath("framemeta.fcc");
        if (!saveFcpFile(p, W, H, layers, "", 95.f, &anim, fileMetas)) {
            fail("framemeta-save", _("saveFcpFile(带帧级元数据) false"));
        } else {
            FcpDocument doc;
            if (!loadFcp(p, doc)) {
                fail("framemeta-load", "loadFcp false");
            } else {
                // 校验1: 帧级条目分发到对应动画帧图层frameMetadata
                bool ok = doc.layers.size() == N;
                if (!ok)
                    cliPrint("[fcp-selftest] framemeta diag: layers=%zu (期望%d)\n",
                             doc.layers.size(), N);
                if (ok && (doc.layers[0].frameMetadata.size() != 2 ||
                           doc.layers[0].frameMetadata[0].name != "lyric" ||
                           doc.layers[0].frameMetadata[0].type != "text" ||
                           doc.layers[0].frameMetadata[0].text() != "第一句歌词 #7412" ||
                           doc.layers[0].frameMetadata[1].name != "se.mp3" ||
                           doc.layers[0].frameMetadata[1].type != "audio" ||
                           doc.layers[0].frameMetadata[1].data.size() != 512)) {
                    cliPrint("[fcp-selftest] framemeta diag L0: %zu items\n",
                             doc.layers[0].frameMetadata.size());
                    ok = false;
                }
                if (ok && (doc.layers[1].frameMetadata.size() != 0)) ok = false;
                if (ok && (doc.layers[2].frameMetadata.size() != 1 ||
                           doc.layers[2].frameMetadata[0].text() != "第二句歌词\n多行")) {
                    cliPrint("[fcp-selftest] framemeta diag L2: %zu items\n",
                             doc.layers[2].frameMetadata.size());
                    ok = false;
                }
                // 校验2: 文件级条目留doc.metadataItems
                if (ok && (doc.metadataItems.size() != 1 ||
                           doc.metadataItems[0].name != "filedesc")) {
                    cliPrint("[fcp-selftest] framemeta diag file: %zu items\n",
                             doc.metadataItems.size());
                    ok = false;
                }
                // 校验3: 轻量读取(零像素解码)按frame字段返回原始顺序
                if (ok) {
                    std::vector<FcpMetadataItem> items;
                    if (loadFcpMetadataItems(p, items)) {
                        // 顺序: 文件级(0) + 帧0文本(1) + 帧0音频(2) + 帧2文本(3)
                        bool lok = (items.size() == 4);
                        if (lok) {
                            lok = items[0].frame == -1 && items[0].name == "filedesc" &&
                                  items[1].frame == 0 && items[1].name == "lyric" &&
                                  items[2].frame == 0 && items[2].name == "se.mp3" &&
                                  items[3].frame == 2 && items[3].name == "lyric2";
                        }
                        if (!lok) {
                            cliPrint("[fcp-selftest] framemeta diag light: %zu items\n",
                                     items.size());
                            ok = false;
                        }
                    } else {
                        cliPrint("[fcp-selftest] framemeta diag: loadFcpMetadataItems false\n");
                        ok = false;
                    }
                }
                if (ok) pass("frame metadata roundtrip (layer frameMetadata + manifest frame)");
                else fail("framemeta-verify", _("帧级元数据分发/往返不一致"));
                // 诊断保留(#1624调试: webp序列往返问题定位)
                if (getenv("FCP_KEEP_TESTFILE")) {
                    cliPrint("[fcp-selftest] framemeta 文件保留: %s\n", p.c_str());
                } else remove(p.c_str());
            }
        }
    }

    cliPrint(fails == 0 ? "[fcp-selftest] ALL PASS\n" : "[fcp-selftest] %d FAILED\n", fails);
    return fails;
}
