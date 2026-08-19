// ============================================================================
// webm_selftest.cpp — WebM(AV1) 编解码自测 (纯 CPU + 可选硬编)
// 编码往返(软编/硬编路径)、容器探测、尺寸/帧数、关键帧、变长帧时长
// 由 main_dx11.cpp --webm-selftest 调用
// ============================================================================
#include "selftest_runner.h"
#include "webm_codec.h"
#include "audio_codec.h"    // #1567: Opus 音轨自测
#include "image_save.h"   // cliPrint
#include "log.h"
#include "photo_editor/editor.h"  // #1567: 编辑器保存WebM端到端

#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
static std::wstring utf8ToWideStatic(const std::string& s) {
    int wl = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    if (wl <= 1) return std::wstring();
    std::wstring w(wl - 1, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), wl);
    return w;
}
#endif

int webmSelftestMain(const std::string& workDir) {
    int fails = 0;
    auto pass = [&](const char* name) { cliPrint("[webm-selftest] PASS: %s\n", name); };
    auto fail = [&](const char* name, const char* why) {
        fails++;
        cliPrint("[webm-selftest] FAIL: %s — %s\n", name, why);
    };
    std::string tmp = workDir.empty() ? ".peng_st_" : (workDir + "/.peng_st_");
    auto tmpPath = [&](const char* suffix) { return tmp + suffix; };

    // ---- 1. 动画编码往返 (3帧 变长时长) ----
    {
        const int W = 96, H = 64, N = 3;
        std::vector<std::vector<uint8_t>> frames(N);
        std::vector<const uint8_t*> fptrs;
        std::vector<double> durs = {0.05, 0.2, 0.1}; // 变长帧时长
        for (int i = 0; i < N; i++) {
            auto& img = frames[i];
            img.assign((size_t)W * H * 4, 255);
            for (int y = 0; y < H; y++)
                for (int x = 0; x < W; x++) {
                    size_t o = ((size_t)y * W + x) * 4;
                    img[o + 0] = (uint8_t)((x * 2 + i * 40) % 256);
                    img[o + 1] = (uint8_t)((y * 4) % 256);
                    img[o + 2] = (uint8_t)((i * 80) % 256);
                    img[o + 3] = 255;
                }
            fptrs.push_back(img.data());
        }
        std::vector<uint8_t> out;
        std::string err;
        if (!webmc::encodeAnimFramesToWebM(fptrs, durs, W, H, 85, out, &err)) {
            fail("anim-encode", err.c_str());
        } else if (!webmc::isWebMData(out.data(), out.size())) {
            fail("anim-probe", "isWebMData false");
        } else {
            cliPrint(_("[webm-selftest] 编码: %zu字节 (%s)\n"), out.size(),
                     webmc::lastEncoderName());
            // 探测尺寸/帧数
            int pw = 0, ph = 0;
            uint32_t fc = 0;
            if (!webmc::probeSize(out.data(), out.size(), pw, ph, &fc))
                fail("anim-probe-size", "probeSize false");
            else if (pw != W || ph != H)
                fail("anim-probe-size", _("尺寸不符"));
            else if (fc != N)
                fail("anim-probe-count", _("帧数不符"));
            else
                pass("probe size/count");

            // 写文件(mpv/ffprobe人工验证用)
            std::string p = tmpPath("webm_roundtrip.webm");
            FILE* f =
#ifdef _WIN32
                _wfopen(utf8ToWideStatic(p).c_str(), L"wb");
#else
                fopen(p.c_str(), "wb");
#endif
            if (f) { fwrite(out.data(), 1, out.size(), f); fclose(f); }

            // 解码往返
            std::vector<webmc::WebMFrame> dec;
            if (!webmc::decodeWebMFrames(out.data(), out.size(), dec, &err)) {
                fail("anim-decode", err.c_str());
            } else if (dec.size() != N) {
                fail("anim-decode", _("解码帧数不符"));
            } else {
                // 帧时长还原(BlockDuration往返)
                bool durOk = true;
                for (int i = 0; i < N; i++)
                    if (fabs(dec[i].durationSec - durs[i]) > 0.01) durOk = false;
                if (!durOk) fail("anim-duration", _("帧时长不符"));
                else pass("duration roundtrip");
                // 首帧质量(RGB梯度 → avg diff 容忍YUV420色度损失)
                double sum = 0;
                int maxd = 0;
                for (int y = 0; y < H; y++)
                    for (int x = 0; x < W; x++) {
                        size_t o = ((size_t)y * W + x) * 4;
                        for (int c = 0; c < 3; c++) {
                            int d = abs((int)dec[0].rgba[o + c] - (int)frames[0][o + c]);
                            sum += d;
                            maxd = std::max(maxd, d);
                        }
                    }
                double avg = sum / ((double)W * H * 3);
                cliPrint(_("[webm-selftest] 首帧: avgDiff=%.2f maxDiff=%d\n"), avg, maxd);
                if (avg > 16.0) fail("anim-quality", "avgDiff too high");
                else pass("anim roundtrip quality");
            }
        }
    }

    // ---- 2. 单帧(静态)编码 ----
    {
        const int W = 64, H = 48;
        std::vector<uint8_t> img((size_t)W * H * 4, 255);
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++) {
                size_t o = ((size_t)y * W + x) * 4;
                img[o] = (uint8_t)x * 4;
                img[o + 1] = (uint8_t)y * 5;
                img[o + 2] = 128;
            }
        std::vector<uint8_t> out;
        std::string err;
        if (!webmc::encodeStaticToWebM(img.data(), W, H, 90, out, &err)) {
            fail("static-encode", err.c_str());
        } else {
            int pw = 0, ph = 0;
            uint32_t fc = 0;
            webmc::probeSize(out.data(), out.size(), pw, ph, &fc);
            if (pw == W && ph == H && fc == 1) pass("static encode+probe");
            else fail("static-probe", _("尺寸/帧数不符"));
        }
    }

    // ---- 3. 音轨编码 (#1567): 440Hz正弦1s → Opus → 双轨mux → hasAudioTrack ----
    {
        // 生成 1s 440Hz 正弦 48k stereo 16bit PCM
        const int SR = 48000, DUR_N = 48000;
        std::vector<int16_t> pcm((size_t)DUR_N * 2);
        for (int i = 0; i < DUR_N; i++) {
            int16_t v = (int16_t)(std::sin(2.0 * 3.14159265358979 * 440.0 * i / SR) * 12000);
            pcm[(size_t)i * 2] = v;
            pcm[(size_t)i * 2 + 1] = v;
        }
        uint16_t preSkip = 0;
        std::vector<std::vector<uint8_t>> packets;
        std::string aerr;
        if (!audioc::encodePcmToOpus(pcm.data(), DUR_N, 96000, packets, &preSkip, &aerr)) {
            cliPrint(_("[webm-selftest] 音轨编码不可用: %s (跳过)\n"), aerr.c_str());
        } else if (packets.size() != 50 /* 1s / 20ms */) {
            fail("opus-packet-count", _("包数不符(应50)"));
        } else {
            // 视频轨: 10帧x0.1s = 1s (与音频等长)
            const int W = 96, H = 64, N = 10;
            std::vector<std::vector<uint8_t>> frames(N);
            std::vector<const uint8_t*> fptrs;
            std::vector<double> durs(N, 0.1);
            for (int i = 0; i < N; i++) {
                frames[i].assign((size_t)W * H * 4, 255);
                for (int y = 0; y < H; y++)
                    for (int x = 0; x < W; x++) {
                        size_t o = ((size_t)y * W + x) * 4;
                        frames[i][o + 0] = (uint8_t)((x * 2 + i * 20) % 256);
                        frames[i][o + 1] = (uint8_t)((y * 4) % 256);
                        frames[i][o + 2] = (uint8_t)((i * 25) % 256);
                        frames[i][o + 3] = 255;
                    }
                fptrs.push_back(frames[i].data());
            }
            webmc::WebMAudioPackets audio;
            audio.packets = packets;
            audio.opusHead = audioc::buildOpusHead(preSkip);
            audio.startOffsetSec = 0.0;
            std::vector<uint8_t> out;
            std::string err;
            if (!webmc::encodeAnimFramesToWebM(fptrs, durs, W, H, 85, out, &err, &audio)) {
                fail("av-mux", err.c_str());
            } else if (!webmc::hasAudioTrack(out.data(), out.size())) {
                fail("av-mux-audiotrack", "hasAudioTrack false");
            } else {
                pass(_("AV双轨mux + audio track"));
                // 视频轨仍可正常解码
                std::vector<webmc::WebMFrame> dec;
                if (!webmc::decodeWebMFrames(out.data(), out.size(), dec, &err) ||
                    dec.size() != N)
                    fail("av-decode-video", _("视频轨解码异常"));
                else
                    pass(_("AV双轨视频解码"));
                // 写文件(ffprobe人工验证)
                std::string p = tmpPath("webm_av.webm");
                FILE* f =
#ifdef _WIN32
                    _wfopen(utf8ToWideStatic(p).c_str(), L"wb");
#else
                    fopen(p.c_str(), "wb");
#endif
                if (f) { fwrite(out.data(), 1, out.size(), f); fclose(f); }
            }
        }
    }

    // ---- 4. 编辑器端到端 (#1567): 动画模式+帧级音频元数据 → 保存webm → 音轨 ----
    // 链路: editorCtx(animMode+3帧层+frameMetadata audio) → editorSaveToPath(.webm)
    //       → buildWebMAudioTrack(MF解码WAV→mix→Opus) → 双轨mux → hasAudioTrack
    {
        auto& ec = editor::editorCtx();
        const int W = 96, H = 64, N = 3;
        // 注意: 不用initCanvas(依赖ImGui IO, selftest无UI上下文) — 手工设置画布字段

        // 构造动画文档: 3帧 0.2s/帧 (总0.6s)
        ec.layers.clear();
        ec.sourceImagePath = "";
        ec.canvasW = W; ec.canvasH = H;   // 画布尺寸直设(绕过initCanvas的ImGui依赖)
        ec.viewScale = 1.f; ec.viewOffsetX = ec.viewOffsetY = 0;
        ec.animMode = true;
        ec.animFps = 5.0; // 1/0.2
        ec.globalQuality = 80.f; // #1567: 验证动画全局压缩质量传递
        for (int f = 0; f < N; f++) {
            auto l = std::make_unique<editor::Layer>("帧", W, H);
            for (int y = 0; y < H; y++)
                for (int x = 0; x < W; x++) {
                    size_t o = ((size_t)y * W + x) * 4;
                    l->pixels[o + 0] = (uint8_t)((x * 2 + f * 60) % 256);
                    l->pixels[o + 1] = (uint8_t)((y * 4) % 256);
                    l->pixels[o + 2] = (uint8_t)((f * 80) % 256);
                    l->pixels[o + 3] = 255;
                }
            l->isAnimationFrame = true;
            l->frameDelay = 0.2f;
            // 帧0: 内嵌WAV(0.4s 660Hz正弦 → 48k stereo PCM16 + 44字节头)
            if (f == 0) {
                const int SR = 48000;
                const int NS = SR * 2 / 5; // 0.4s
                std::vector<uint8_t> wav;
                auto pushU16 = [&](uint16_t v) {
                    wav.push_back(v & 0xFF); wav.push_back(v >> 8);
                };
                auto pushU32 = [&](uint32_t v) {
                    for (int i = 0; i < 4; i++) wav.push_back((v >> (i * 8)) & 0xFF);
                };
                const char hdr[36] = {'R','I','F','F',0,0,0,0,'W','A','V','E',
                                      'f','m','t',' ',16,0,0,0,1,0,2,0,
                                      (char)(SR&0xFF),(char)((SR>>8)&0xFF),0,0,
                                      (char)((SR*4)&0xFF),(char)(((SR*4)>>8)&0xFF),0,0,
                                      4,0,16,0};
                wav.insert(wav.end(), hdr, hdr + 36);
                uint32_t dataSize = NS * 4;
                wav.push_back('d'); wav.push_back('a'); wav.push_back('t'); wav.push_back('a');
                pushU32(dataSize);
                for (int i = 0; i < NS; i++) {
                    int16_t s = (int16_t)(std::sin(2.0 * 3.14159265 * 660.0 * i / SR) * 9000);
                    pushU16((uint16_t)s);
                    pushU16((uint16_t)s);
                }
                // 修正RIFF长度
                uint32_t riffLen = (uint32_t)(wav.size() - 8);
                for (int i = 0; i < 4; i++) wav[4 + i] = (riffLen >> (i * 8)) & 0xFF;

                fcp::FcpMetadataItem a;
                a.name = "tone.wav";
                a.type = "audio";
                a.data = std::move(wav);
                a.frame = f;
                l->frameMetadata.push_back(std::move(a));
            }
            ec.layers.push_back(std::move(l));
        }
        ec.activeLayerIdx = 0;

        std::string p = tmpPath("editor_av.webm");
        bool ok = editor::editorSaveToPath(p);
        if (!ok) {
            fail("editor-webm-save", "editorSaveToPath(.webm) false");
        } else {
            // 读回验证
            std::vector<uint8_t> bytes;
            {
                FILE* f =
#ifdef _WIN32
                    _wfopen(utf8ToWideStatic(p).c_str(), L"rb");
#else
                    fopen(p.c_str(), "rb");
#endif
                if (f) {
                    fseek(f, 0, SEEK_END);
                    long sz = ftell(f);
                    fseek(f, 0, SEEK_SET);
                    bytes.resize((size_t)sz);
                    if (sz > 0 && fread(bytes.data(), 1, (size_t)sz, f) != (size_t)sz)
                        bytes.clear();
                    fclose(f);
                }
            }
            if (bytes.empty()) {
                fail("editor-webm-read", _("保存文件读取失败"));
            } else if (!webmc::hasAudioTrack(bytes.data(), bytes.size())) {
                fail("editor-webm-audio", _("hasAudioTrack false (帧级音频未进webm)"));
            } else {
                int pw = 0, ph = 0;
                uint32_t fc = 0;
                webmc::probeSize(bytes.data(), bytes.size(), pw, ph, &fc);
                if (pw == W && ph == H && fc == N)
                    pass(_("editor WebM端到端(帧级音频→A_OPUS音轨)"));
                else
                    fail("editor-webm-probe", _("视频轨尺寸/帧数不符"));
            }
        }
        // 清理编辑器状态(测试文档不留残留)
        ec.layers.clear();
        ec.animMode = false;
        ec.canvasW = ec.canvasH = 0;
        std::remove(p.c_str());
    }

    // ---- 5. #7490 时长规则: 混音器循环/截断语义 ----
    // 内嵌WAV构造: 1.0s 440Hz正弦(>动画0.6s) 验证两种模式
    {
        auto makeWav = [](double durSec, int hz, int amp) {
            const int SR = 48000;
            const int NS = (int)(SR * durSec);
            std::vector<uint8_t> wav;
            auto pushU16 = [&](uint16_t v) {
                wav.push_back(v & 0xFF); wav.push_back(v >> 8);
            };
            auto pushU32 = [&](uint32_t v) {
                for (int i = 0; i < 4; i++) wav.push_back((v >> (i * 8)) & 0xFF);
            };
            const char hdr[36] = {'R','I','F','F',0,0,0,0,'W','A','V','E',
                                  'f','m','t',' ',16,0,0,0,1,0,2,0,
                                  (char)(SR&0xFF),(char)((SR>>8)&0xFF),0,0,
                                  (char)((SR*4)&0xFF),(char)(((SR*4)>>8)&0xFF),0,0,
                                  4,0,16,0};
            wav.insert(wav.end(), hdr, hdr + 36);
            wav.push_back('d'); wav.push_back('a'); wav.push_back('t'); wav.push_back('a');
            pushU32((uint32_t)(NS * 4));
            for (int i = 0; i < NS; i++) {
                int16_t s = (int16_t)(std::sin(2.0 * 3.14159265 * hz * i / SR) * amp);
                pushU16((uint16_t)s);
                pushU16((uint16_t)s);
            }
            uint32_t riffLen = (uint32_t)(wav.size() - 8);
            for (int i = 0; i < 4; i++) wav[4 + i] = (riffLen >> (i * 8)) & 0xFF;
            return wav;
        };

        // 5a. 截断模式(默认): '*'前缀无 → 总长=动画0.6s, 音频1.0s截断
        {
            std::vector<audioc::AudioTrig> trigs;
            audioc::AudioTrig t;
            t.startSec = 0.0;
            t.data = makeWav(1.0, 440, 9000);
            t.name = "music.wav";
            t.frameLevel = false;
            t.loopDefining = false;
            trigs.push_back(std::move(t));
            std::vector<std::vector<uint8_t>> pkts;
            std::vector<uint8_t> head;
            double totalSec = 0;
            std::string merr;
            if (!audioc::mixAudioToOpusTrack(trigs, 0.6, pkts, head, totalSec, &merr)) {
                fail("mix-truncate", merr.c_str());
            } else if (std::fabs(totalSec - 0.6) > 0.01) {
                fail("mix-truncate", _("总长应=动画0.6s(截断)"));
            } else if (pkts.size() != 30 /*0.6s/20ms*/) {
                fail("mix-truncate", _("Opus包数应30"));
            } else {
                pass(_("混音器截断模式(音频1.0s→0.6s截断)"));
            }
        }

        // 5b. 循环模式('*'前缀): 总长=音轨1.0s, 动画0.6s循环
        {
            std::vector<audioc::AudioTrig> trigs;
            audioc::AudioTrig t;
            t.startSec = 0.0;
            t.data = makeWav(1.0, 440, 9000);
            t.name = "*music.wav";
            t.frameLevel = false;
            t.loopDefining = true;
            trigs.push_back(std::move(t));
            std::vector<std::vector<uint8_t>> pkts;
            std::vector<uint8_t> head;
            double totalSec = 0;
            std::string merr;
            if (!audioc::mixAudioToOpusTrack(trigs, 0.6, pkts, head, totalSec, &merr)) {
                fail("mix-loop", merr.c_str());
            } else if (std::fabs(totalSec - 1.0) > 0.01) {
                fail("mix-loop", _("总长应=音轨1.0s(循环)"));
            } else if (pkts.size() != 50 /*1.0s/20ms*/) {
                fail("mix-loop", _("Opus包数应50"));
            } else {
                pass(_("混音器循环模式('*'音轨1.0s为准)"));
            }
        }

        // 5c. 循环模式+帧级条目: 帧级0.3s触发 → 第2周期0.9s重触发, 总长1.0s内
        {
            std::vector<audioc::AudioTrig> trigs;
            audioc::AudioTrig tf;
            tf.startSec = 0.3;
            tf.data = makeWav(0.2, 660, 9000);
            tf.name = "fx.wav";
            tf.frameLevel = true;
            tf.loopDefining = false;
            trigs.push_back(std::move(tf));
            audioc::AudioTrig tm;
            tm.startSec = 0.0;
            tm.data = makeWav(1.0, 440, 6000);
            tm.name = "*music.wav";
            tm.frameLevel = false;
            tm.loopDefining = true;
            trigs.push_back(std::move(tm));
            std::vector<std::vector<uint8_t>> pkts;
            std::vector<uint8_t> head;
            double totalSec = 0;
            std::string merr;
            if (!audioc::mixAudioToOpusTrack(trigs, 0.6, pkts, head, totalSec, &merr)) {
                fail("mix-loop-frame", merr.c_str());
            } else if (std::fabs(totalSec - 1.0) > 0.01) {
                fail("mix-loop-frame", _("总长应=音轨1.0s"));
            } else if (pkts.size() != 50) {
                fail("mix-loop-frame", _("Opus包数应50"));
            } else {
                pass(_("混音器循环+帧级重触发"));
            }
        }

        // 5e. #7490 muxer循环复用展开: 3帧0.2s(0.6s)循环展开到1.0s → 5帧
        {
            const int W = 64, H = 48, N = 3;
            std::vector<std::vector<uint8_t>> frames(N);
            std::vector<const uint8_t*> fptrs;
            std::vector<double> durs(N, 0.2);
            for (int i = 0; i < N; i++) {
                frames[i].assign((size_t)W * H * 4, 255);
                for (int y = 0; y < H; y++)
                    for (int x = 0; x < W; x++) {
                        size_t o = ((size_t)y * W + x) * 4;
                        frames[i][o + 0] = (uint8_t)((x * 4 + i * 80) % 256);
                        frames[i][o + 1] = (uint8_t)((y * 5) % 256);
                        frames[i][o + 2] = (uint8_t)((i * 80) % 256);
                        frames[i][o + 3] = 255;
                    }
                fptrs.push_back(frames[i].data());
            }
            // 音轨: 1.0s静音Opus包(50包) — 只为定义总长
            std::vector<int16_t> sil(48000 * 2, 0);
            uint16_t preSkip = 0;
            std::vector<std::vector<uint8_t>> pkts;
            std::string aerr;
            if (audioc::encodePcmToOpus(sil.data(), 48000, 96000, pkts, &preSkip,
                                        &aerr)) {
                webmc::WebMAudioPackets audio;
                audio.packets = pkts;
                audio.opusHead = audioc::buildOpusHead(preSkip);
                webmc::WebMEncodeLoop loop;
                loop.totalDurationSec = 1.0;
                std::vector<uint8_t> out;
                std::string err;
                if (!webmc::encodeAnimFramesToWebM(fptrs, durs, W, H, 80, out, &err,
                                                    &audio, &loop)) {
                    fail("mux-loop", err.c_str());
                } else {
                    int pw = 0, ph = 0;
                    uint32_t fc = 0;
                    webmc::probeSize(out.data(), out.size(), pw, ph, &fc);
                    if (pw == W && ph == H && fc == 5)
                        pass(_("muxer循环复用展开(3帧0.6s→1.0s=5帧, 只编码3帧)"));
                    else
                        fail("mux-loop", _("帧数应5(复用展开)"));
                }
            }
        }

        // 5d. 编辑器端到端循环: 文件级'*'音频 → 保存webm帧序列循环扩展
        {
            auto& ec = editor::editorCtx();
            const int W = 64, H = 48, N = 3;
            ec.layers.clear();
            ec.sourceImagePath = "";
            ec.canvasW = W; ec.canvasH = H;
            ec.viewScale = 1.f; ec.viewOffsetX = ec.viewOffsetY = 0;
            ec.animMode = true;
            ec.animFps = 5.0;
            ec.globalQuality = 75.f;
            ec.metadataItems.clear();
            for (int f = 0; f < N; f++) {
                auto l = std::make_unique<editor::Layer>("帧", W, H);
                for (int y = 0; y < H; y++)
                    for (int x = 0; x < W; x++) {
                        size_t o = ((size_t)y * W + x) * 4;
                        l->pixels[o + 0] = (uint8_t)((x * 4 + f * 80) % 256);
                        l->pixels[o + 1] = (uint8_t)((y * 5) % 256);
                        l->pixels[o + 2] = (uint8_t)((f * 80) % 256);
                        l->pixels[o + 3] = 255;
                    }
                l->isAnimationFrame = true;
                l->frameDelay = 0.2f;
                ec.layers.push_back(std::move(l));
            }
            ec.activeLayerIdx = 0;
            // 文件级'*'音频(1.0s) → 循环: 动画0.6s → 总1.0s
            fcp::FcpMetadataItem a;
            a.name = "*tone.wav";
            a.type = "audio";
            a.data = makeWav(1.0, 440, 9000);
            a.frame = -1;
            ec.metadataItems.push_back(std::move(a));

            std::string p = tmpPath("editor_loop.webm");
            bool ok = editor::editorSaveToPath(p);
            if (!ok) {
                fail("editor-webm-loop", "editorSaveToPath(.webm) false");
            } else {
                std::vector<uint8_t> bytes;
                FILE* f =
#ifdef _WIN32
                    _wfopen(utf8ToWideStatic(p).c_str(), L"rb");
#else
                    fopen(p.c_str(), "rb");
#endif
                if (f) {
                    fseek(f, 0, SEEK_END);
                    long sz = ftell(f);
                    fseek(f, 0, SEEK_SET);
                    bytes.resize((size_t)sz);
                    if (sz > 0 && fread(bytes.data(), 1, (size_t)sz, f) != (size_t)sz)
                        bytes.clear();
                    fclose(f);
                }
                if (bytes.empty()) {
                    fail("editor-webm-loop", _("读取失败"));
                } else if (!webmc::hasAudioTrack(bytes.data(), bytes.size())) {
                    fail("editor-webm-loop", "hasAudioTrack false");
                } else {
                    int pw = 0, ph = 0;
                    uint32_t fc = 0;
                    webmc::probeSize(bytes.data(), bytes.size(), pw, ph, &fc);
                    // 0.6s动画(3帧0.2s)循环到1.0s → 5帧(0.2×5=1.0)
                    if (pw == W && ph == H && fc == 5)
                        pass(_("editor WebM循环('*'音频→帧序列循环5帧)"));
                    else
                        fail("editor-webm-loop", _("帧数应5(循环扩展)"));
                }
            }
            ec.layers.clear();
            ec.animMode = false;
            ec.metadataItems.clear();
            ec.canvasW = ec.canvasH = 0;
            std::remove(p.c_str());
        }
    }

    cliPrint("[webm-selftest] %s (fails=%d)\n", fails == 0 ? "ALL PASS" : "HAS FAILURES", fails);
    return fails;
}
