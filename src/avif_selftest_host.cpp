// ============================================================================
// avif_selftest_host.cpp — 主体侧 --avif-selftest 入口 (#1624 avif剥离)
//
// avif 编解码自测本体已随 webm 插件剥离; 主体职责:
// 1) 懒加载插件并转发 av_selftest(输出经 console 适配器 → cliPrint)
// 2) 门面回归: 主体 avifc:: 接口(经facade→插件)快速探针
// 3) 插件缺失 → 明确报错退出码1(标准方案失败必须可检测)
// ============================================================================
#include "selftest_runner.h"
#include "avif_codec.h"
#include "plugins/fcc_webm_api.h"
#include "image_save.h"   // cliPrint
#include "log.h"

// webm_facade.cpp: 懒加载后的插件API(webm_player.cpp 同款声明)
const FccWebmApi* webmPluginApi();

static int hostConsoleWrite(const char* data, int len) {
    if (len <= 0) return len;
    std::string s(data, (size_t)len);
    cliPrint("%s", s.c_str());
    return len;
}

int avifSelftestHostMain(const std::string& workDir) {
    // ---- 0. 插件可用性 ----
    const FccWebmApi* api = webmPluginApi();
    if (!api || !api->av_selftest) {
        cliPrint("[avif-selftest] FAIL: fcc_webm_plugin.dll 未加载 — "
                 "AVIF功能已剥离为可选插件, 无法执行avif自测\n");
        return 1;
    }

    // ---- 1. 插件内核自测(静态有损/无损、动画跨帧、硬件管线) ----
    int fails = api->av_selftest(workDir.c_str(), hostConsoleWrite);

    // ---- 2. 门面回归: 主体 avifc:: 接口(facade→插件)快速探针 ----
    {
        // isAvifData 纯字节逻辑(主体本地实现)
        const uint8_t ftyp[16] = {0,0,0,16,'f','t','y','p','a','v','i','f',
                                  0,0,0,0};
        if (!avifc::isAvifData(ftyp, sizeof(ftyp))) {
            fails++;
            cliPrint("[avif-selftest] FAIL: facade-isAvifData — ftyp/avif探测失败\n");
        }
        // 编解码往返(经门面全链路)
        const int W = 48, H = 48;
        std::vector<uint8_t> img((size_t)W * H * 4, 255);
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++) {
                size_t i = ((size_t)y * W + x) * 4;
                img[i] = (uint8_t)((x * 5) % 256);
                img[i + 1] = (uint8_t)((y * 5) % 256);
            }
        auto enc = avifc::encodeRGBA(img.data(), W, H, 90, false, 8);
        if (enc.empty()) {
            fails++;
            cliPrint("[avif-selftest] FAIL: facade-encode — 门面编码失败\n");
        } else {
            std::vector<uint8_t> dec;
            int dw = 0, dh = 0;
            std::string err;
            if (!avifc::decodeRGBA(enc.data(), enc.size(), dec, dw, dh, &err) ||
                dw != W || dh != H) {
                fails++;
                cliPrint("[avif-selftest] FAIL: facade-decode — %s\n",
                         err.c_str());
            } else {
                cliPrint("[avif-selftest] PASS: 门面往返(facade→插件)\n");
            }
        }
        // 流式解码器句柄(AnimFrameStream→av_stream_*)
        std::vector<const uint8_t*> fp = { img.data(), img.data() };
        std::vector<double> fd = { 0.1, 0.1 };
        auto anim = avifc::encodeAnimFrames(fp, fd, W, H, 90, false, 8, 1);
        if (anim.empty()) {
            fails++;
            cliPrint("[avif-selftest] FAIL: facade-anim-encode — 空\n");
        } else {
            avifc::AnimFrameStream st;
            std::string serr;
            if (!st.open(anim.data(), anim.size(), &serr, true)) {
                fails++;
                cliPrint("[avif-selftest] FAIL: facade-stream-open — %s\n",
                         serr.c_str());
            } else {
                avifc::AnimFrame af;
                int n = 0;
                while (st.next(af) && n < 8) n++;
                if (n == 2 && st.frameCount() == 2)
                    cliPrint("[avif-selftest] PASS: 门面流式解码器(2帧)\n");
                else {
                    fails++;
                    cliPrint("[avif-selftest] FAIL: facade-stream — got=%d frames=%d\n",
                             n, st.frameCount());
                }
            }
        }
    }

    cliPrint("[avif-selftest] %s (fails=%d)\n",
             fails == 0 ? "ALL PASS" : "HAS FAILURES", fails);
    return fails;
}
