// ============================================================================
// webm_selftest.cpp — WebM(AV1) 编解码自测 (纯 CPU + 可选硬编)
// 编码往返(软编/硬编路径)、容器探测、尺寸/帧数、关键帧、变长帧时长
// 由 main_dx11.cpp --webm-selftest 调用
// ============================================================================
#include "selftest_runner.h"
#include "webm_codec.h"
#include "image_save.h"   // cliPrint
#include "log.h"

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
            cliPrint("[webm-selftest] 编码: %zu字节 (%s)\n", out.size(),
                     webmc::lastEncoderName());
            // 探测尺寸/帧数
            int pw = 0, ph = 0;
            uint32_t fc = 0;
            if (!webmc::probeSize(out.data(), out.size(), pw, ph, &fc))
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
            if (f) { fwrite(out.data(), 1, out.size(), f); fclose(f); }

            // 解码往返
            std::vector<webmc::WebMFrame> dec;
            if (!webmc::decodeWebMFrames(out.data(), out.size(), dec, &err)) {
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
                cliPrint("[webm-selftest] 首帧: avgDiff=%.2f maxDiff=%d\n", avg, maxd);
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
            else fail("static-probe", "尺寸/帧数不符");
        }
    }

    cliPrint("[webm-selftest] %s (fails=%d)\n", fails == 0 ? "ALL PASS" : "HAS FAILURES", fails);
    return fails;
}
