// ============================================================================
// webm_selftest.cpp — WebM(AV1) 编解码自测 (插件版, 事务#1624)
// 编码往返(软编/硬编路径)、容器探测、尺寸/帧数、关键帧、变长帧时长、
// Opus 音轨、#7490 混音时长规则、muxer 循环复用。
// editor 端到端用例保留在主体(--webm-selftest 经 facade 回放插件)。
// 输出经 host console_write 回调(主体 CLI 管线)。
// ============================================================================
#include "webm_codec.h"
#include "audio_codec.h"    // #1567: Opus 音轨自测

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

namespace {

int (*g_out)(const char*, int) = nullptr;
void out(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > 0 && g_out) g_out(buf, n);
}

} // namespace

int webmSelftestCore(const std::string& workDir, int (*consoleWrite)(const char*, int)) {
    g_out = consoleWrite;
    int fails = 0;
    auto pass = [&](const char* name) { out("[webm-selftest] PASS: %s\n", name); };
    auto fail = [&](const char* name, const char* why) {
        fails++;
        out("[webm-selftest] FAIL: %s — %s\n", name, why);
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
        std::vector<uint8_t> outBytes;
        std::string err;
        if (!webmc::encodeAnimFramesToWebM(fptrs, durs, W, H, 85, outBytes, &err)) {
            fail("anim-encode", err.c_str());
        } else if (!webmc::isWebMData(outBytes.data(), outBytes.size())) {
            fail("anim-probe", "isWebMData false");
        } else {
            out("[webm-selftest] 编码: %zu字节 (%s)\n", outBytes.size(),
                webmc::lastEncoderName());
            // 探测尺寸/帧数
            int pw = 0, ph = 0;
            uint32_t fc = 0;
            if (!webmc::probeSize(outBytes.data(), outBytes.size(), pw, ph, &fc))
                fail("anim-probe-size", "probeSize false");
            else if (pw != W || ph != H)
                fail("anim-probe-size", "尺寸不符");
            else if (fc != N)
                fail("anim-probe-count", "帧数不符");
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
            if (f) { fwrite(outBytes.data(), 1, outBytes.size(), f); fclose(f); }

            // 解码往返
            std::vector<webmc::WebMFrame> dec;
            if (!webmc::decodeWebMFrames(outBytes.data(), outBytes.size(), dec, &err)) {
                fail("anim-decode", err.c_str());
            } else if (dec.size() != N) {
                fail("anim-decode", "解码帧数不符");
            } else {
                // 帧时长还原(BlockDuration往返)
                bool durOk = true;
                for (int i = 0; i < N; i++)
                    if (fabs(dec[i].durationSec - durs[i]) > 0.01) durOk = false;
                if (!durOk) fail("anim-duration", "帧时长不符");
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
                out("[webm-selftest] 首帧: avgDiff=%.2f maxDiff=%d\n", avg, maxd);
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
        std::vector<uint8_t> outBytes;
        std::string err;
        std::vector<const uint8_t*> one{img.data()};
        std::vector<double> oneDur{0.04};
        if (!webmc::encodeAnimFramesToWebM(one, oneDur, W, H, 90, outBytes, &err)) {
            fail("static-encode", err.c_str());
        } else {
            int pw = 0, ph = 0;
            uint32_t fc = 0;
            webmc::probeSize(outBytes.data(), outBytes.size(), pw, ph, &fc);
            if (pw == W && ph == H && fc == 1) pass("static encode+probe");
            else fail("static-probe", "尺寸/帧数不符");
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
            out("[webm-selftest] 音轨编码不可用: %s (跳过)\n", aerr.c_str());
        } else if (packets.size() != 50 /* 1s / 20ms */) {
            fail("opus-packet-count", "包数不符(应50)");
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
            std::vector<uint8_t> outBytes;
            std::string err;
            if (!webmc::encodeAnimFramesToWebM(fptrs, durs, W, H, 85, outBytes, &err, &audio)) {
                fail("av-mux", err.c_str());
            } else if (!webmc::hasAudioTrack(outBytes.data(), outBytes.size())) {
                fail("av-mux-audiotrack", "hasAudioTrack false");
            } else {
                pass("AV双轨mux + audio track");
                // 视频轨仍可正常解码
                std::vector<webmc::WebMFrame> dec;
                if (!webmc::decodeWebMFrames(outBytes.data(), outBytes.size(), dec, &err) ||
                    dec.size() != N)
                    fail("av-decode-video", "视频轨解码异常");
                else
                    pass("AV双轨视频解码");
                // 写文件(ffprobe人工验证)
                std::string p = tmpPath("webm_av.webm");
                FILE* f =
#ifdef _WIN32
                    _wfopen(utf8ToWideStatic(p).c_str(), L"wb");
#else
                    fopen(p.c_str(), "wb");
#endif
                if (f) { fwrite(outBytes.data(), 1, outBytes.size(), f); fclose(f); }
            }
        }
    }

    // ---- 4. #7490 时长规则: 混音器循环/截断语义 ----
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

        // 4a. 截断模式(默认): '*'前缀无 → 总长=动画0.6s, 音频1.0s截断
        {
            std::vector<audioc::AudioTrig> trigs;
            audioc::AudioTrig t;
            t.startSec = 0.0;
            t.data = makeWav(1.0, 440, 9000);
            t.name = "music.wav";
            trigs.push_back(std::move(t));
            std::vector<std::vector<uint8_t>> pkts;
            std::vector<uint8_t> head;
            double totalSec = 0;
            std::string merr;
            if (!audioc::mixAudioToOpusTrack(trigs, 0.6, pkts, head, totalSec, &merr)) {
                fail("mix-truncate", merr.c_str());
            } else if (std::fabs(totalSec - 0.6) > 0.01) {
                fail("mix-truncate", "总长应=动画0.6s(截断)");
            } else if (pkts.size() != 30 /*0.6s/20ms*/) {
                fail("mix-truncate", "Opus包数应30");
            } else {
                pass("混音器截断模式(音频1.0s→0.6s截断)");
            }
        }

        // 4b. 循环模式('*'前缀): 总长=音轨1.0s, 动画0.6s循环
        {
            std::vector<audioc::AudioTrig> trigs;
            audioc::AudioTrig t;
            t.startSec = 0.0;
            t.data = makeWav(1.0, 440, 9000);
            t.name = "*music.wav";
            t.loopDefining = true;
            trigs.push_back(std::move(t));
            std::vector<std::vector<uint8_t>> pkts;
            std::vector<uint8_t> head;
            double totalSec = 0;
            std::string merr;
            if (!audioc::mixAudioToOpusTrack(trigs, 0.6, pkts, head, totalSec, &merr)) {
                fail("mix-loop", merr.c_str());
            } else if (std::fabs(totalSec - 1.0) > 0.01) {
                fail("mix-loop", "总长应=音轨1.0s(循环)");
            } else if (pkts.size() != 50 /*1.0s/20ms*/) {
                fail("mix-loop", "Opus包数应50");
            } else {
                pass("混音器循环模式('*'音轨1.0s为准)");
            }
        }

        // 4c. 循环模式+帧级条目: 帧级0.3s触发 → 第2周期0.9s重触发
        {
            std::vector<audioc::AudioTrig> trigs;
            audioc::AudioTrig tf;
            tf.startSec = 0.3;
            tf.data = makeWav(0.2, 660, 9000);
            tf.name = "fx.wav";
            tf.frameLevel = true;
            trigs.push_back(std::move(tf));
            audioc::AudioTrig tm;
            tm.startSec = 0.0;
            tm.data = makeWav(1.0, 440, 6000);
            tm.name = "*music.wav";
            tm.loopDefining = true;
            trigs.push_back(std::move(tm));
            std::vector<std::vector<uint8_t>> pkts;
            std::vector<uint8_t> head;
            double totalSec = 0;
            std::string merr;
            if (!audioc::mixAudioToOpusTrack(trigs, 0.6, pkts, head, totalSec, &merr)) {
                fail("mix-loop-frame", merr.c_str());
            } else if (std::fabs(totalSec - 1.0) > 0.01) {
                fail("mix-loop-frame", "总长应=音轨1.0s");
            } else if (pkts.size() != 50) {
                fail("mix-loop-frame", "Opus包数应50");
            } else {
                pass("混音器循环+帧级重触发");
            }
        }

        // 4d. #7490 muxer循环复用展开: 3帧0.2s(0.6s)循环展开到1.0s → 5帧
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
            if (audioc::encodePcmToOpus(sil.data(), 48000, 96000, pkts, &preSkip, &aerr)) {
                webmc::WebMAudioPackets audio;
                audio.packets = pkts;
                audio.opusHead = audioc::buildOpusHead(preSkip);
                webmc::WebMEncodeLoop loop;
                loop.totalDurationSec = 1.0;
                std::vector<uint8_t> outBytes;
                std::string err;
                if (!webmc::encodeAnimFramesToWebM(fptrs, durs, W, H, 80, outBytes, &err,
                                                   &audio, &loop)) {
                    fail("mux-loop", err.c_str());
                } else {
                    int pw = 0, ph = 0;
                    uint32_t fc = 0;
                    webmc::probeSize(outBytes.data(), outBytes.size(), pw, ph, &fc);
                    if (pw == W && ph == H && fc == 5)
                        pass("muxer循环复用展开(3帧0.6s→1.0s=5帧, 只编码3帧)");
                    else
                        fail("mux-loop", "帧数应5(复用展开)");
                }
            }
        }
    }

    out("[webm-selftest] %s (fails=%d)\n", fails == 0 ? "ALL PASS" : "HAS FAILURES", fails);
    return fails;
}
