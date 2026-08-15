// avif_selftest.inc — --avif-selftest 内嵌实现 (include 在 main_dx11.cpp 函数体内)
// 测试项:
//   1. 硬件检测报告 (MF AV1 MFT)
//   2. 静态有损 q90 往返 (120x120 渐变, avgDiff 容差)
//   3. 静态无损往返 (32x32, 逐字节一致)
//   4. 动画序列 3帧 往返 (帧数/时长/内容)
//   5. isAvifData/probeSize 探测
// 输出: cliPrint + 退出码 (0=全部通过)
{
    using namespace avifc;
    int fails = 0;
    auto pass = [&](const char* name) { cliPrint("[avif-selftest] PASS: %s\n", name); };
    auto fail = [&](const char* name, const char* why) {
        fails++;
        cliPrint("[avif-selftest] FAIL: %s — %s\n", name, why);
    };

    cliPrint("[avif-selftest] libavif %s\n", avifc::versionString());
    cliPrint("[avif-selftest] AV1 hw decode: %s, encode: %s (%s)\n",
             hwDecodeAvail() == HwAvail::Yes ? "YES" : "no",
             hwEncodeAvail() == HwAvail::Yes ? "YES" : "no",
             hwDetectorName());

    // ---- 1. 静态有损 q90 ----
    {
        const int W = 120, H = 120;
        std::vector<uint8_t> img((size_t)W * H * 4);
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++) {
                size_t i = ((size_t)y * W + x) * 4;
                img[i + 0] = (uint8_t)((x * 2) % 256);
                img[i + 1] = (uint8_t)((y * 2) % 256);
                img[i + 2] = 128;
                img[i + 3] = 255;
            }
        auto enc = avifc::encodeRGBA(img.data(), W, H, 90, false, 8);
        if (enc.empty()) { fail("lossy90-encode", "encodeRGBA returned empty"); }
        else if (!avifc::isAvifData(enc.data(), enc.size())) { fail("lossy90-encode", "isAvifData false"); }
        else {
            int pw = 0, ph = 0;
            uint32_t fc = 0;
            if (!avifc::probeSize(enc.data(), enc.size(), pw, ph, &fc) || pw != W || ph != H || fc != 1)
                fail("lossy90-probe", "probeSize mismatch");
            std::vector<uint8_t> dec;
            int dw = 0, dh = 0;
            std::string err;
            if (!avifc::decodeRGBA(enc.data(), enc.size(), dec, dw, dh, &err) || dw != W || dh != H) {
                fail("lossy90-decode", err.c_str());
            } else {
                double sum = 0; int maxd = 0;
                for (size_t i = 0; i < (size_t)W * H * 4; i += 4)
                    for (int c = 0; c < 3; c++) {
                        int d = abs((int)dec[i + c] - (int)img[i + c]);
                        sum += d; maxd = std::max(maxd, d);
                    }
                double avg = sum / ((double)W * H * 3);
                cliPrint("[avif-selftest] lossy90: %zu bytes, avgDiff=%.3f maxDiff=%d\n",
                         enc.size(), avg, maxd);
                if (avg > 4.0) fail("lossy90-quality", "avgDiff too high");
                else pass("lossy90 roundtrip");
            }
        }
    }

    // ---- 2. 静态无损 (≤64 小图层语义) ----
    {
        const int W = 32, H = 32;
        std::vector<uint8_t> img((size_t)W * H * 4);
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++) {
                size_t i = ((size_t)y * W + x) * 4;
                img[i + 0] = (uint8_t)(x * 8);
                img[i + 1] = (uint8_t)(y * 8);
                img[i + 2] = (uint8_t)((x ^ y) * 8);
                img[i + 3] = (uint8_t)(255 - x * 4);
            }
        auto enc = avifc::encodeRGBA(img.data(), W, H, 100, true, 8);
        if (enc.empty()) { fail("lossless-encode", "empty"); }
        else {
            std::vector<uint8_t> dec;
            int dw = 0, dh = 0;
            std::string err;
            if (!avifc::decodeRGBA(enc.data(), enc.size(), dec, dw, dh, &err) || dw != W || dh != H)
                fail("lossless-decode", err.c_str());
            else if (dec != img)
                fail("lossless-exact", "pixels differ (YUV444+IDENTITY should be exact)");
            else {
                pass("lossless roundtrip exact");
                cliPrint("[avif-selftest] lossless: %zu bytes (raw %zu)\n", enc.size(), img.size());
            }
        }
    }

    // ---- 3. 动画序列 (3帧, 跨帧压缩) ----
    {
        const int W = 96, H = 96;
        const int N = 3;
        std::vector<std::vector<uint8_t>> imgs(N);
        for (int f = 0; f < N; f++) {
            imgs[f].resize((size_t)W * H * 4);
            for (int y = 0; y < H; y++)
                for (int x = 0; x < W; x++) {
                    size_t i = ((size_t)y * W + x) * 4;
                    imgs[f][i + 0] = (uint8_t)(f * 80);
                    imgs[f][i + 1] = (uint8_t)((x * 2) % 256);
                    imgs[f][i + 2] = (uint8_t)((y * 2) % 256);
                    imgs[f][i + 3] = 255;
                }
        }
        std::vector<const uint8_t*> ptrs;
        std::vector<double> durs = {0.1, 0.2, 0.1};
        for (auto& im : imgs) ptrs.push_back(im.data());
        auto enc = avifc::encodeAnimFrames(ptrs, durs, W, H, 90, false, 8, 1);
        if (enc.empty()) { fail("anim-encode", "empty"); }
        else {
            uint32_t fc = 0;
            int pw = 0, ph = 0;
            avifc::probeSize(enc.data(), enc.size(), pw, ph, &fc);
            std::vector<avifc::AnimFrame> frames;
            std::string err;
            if (!avifc::decodeAnimFrames(enc.data(), enc.size(), frames, &err)) {
                fail("anim-decode", err.c_str());
            } else if (frames.size() != N) {
                fail("anim-frames", "frame count mismatch");
            } else {
                bool durOk = std::abs(frames[1].durationSec - 0.2) < 0.03;
                // 帧内容: 帧间只有 R 通道差异(跨帧压缩应保留)
                bool contentOk = true;
                for (int f = 0; f < N && contentOk; f++)
                    for (int i = 0; i < W * H * 4; i += 4)
                        if (std::abs((int)frames[f].rgba[i] - (int)imgs[f][i]) > 16 ||
                            std::abs((int)frames[f].rgba[i + 1] - (int)imgs[f][i + 1]) > 16) {
                            contentOk = false; break;
                        }
                cliPrint("[avif-selftest] anim: %zu bytes, %d frames, dur1=%.3f, probeFC=%u\n",
                         enc.size(), (int)frames.size(), frames[1].durationSec, fc);
                if (!durOk) fail("anim-duration", "frame2 duration != 0.2s");
                else if (!contentOk) fail("anim-content", "frame pixels drift > 16");
                else pass("anim sequence roundtrip");
            }
        }
    }

    // ---- 4. 非法输入防御 ----
    {
        std::vector<uint8_t> junk(256, 0xAB);
        std::vector<uint8_t> dec;
        int w = 0, h = 0;
        if (avifc::decodeRGBA(junk.data(), junk.size(), dec, w, h))
            fail("junk-reject", "decoded garbage");
        else if (avifc::isAvifData(junk.data(), junk.size()))
            fail("junk-reject", "isAvifData true for junk");
        else
            pass("junk input rejected");
    }

    cliPrint(fails == 0 ? "[avif-selftest] ALL PASS\n" : "[avif-selftest] %d FAILED\n", fails);
    fccForceExitNow(fails == 0 ? 0 : 1);
}
