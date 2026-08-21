// ============================================================================
// webm_selftest_host.cpp — 主体侧 --webm-selftest 入口 (事务#1624)
//
// webm 编解码自测本体已随 webm 插件剥离; 主体职责:
// 1) 懒加载插件并转发 wv_selftest(输出经本文件 console 适配器)
// 2) editor 端到端用例(#1567/#7490): editorSaveToPath(.webm) → facade →
//    插件编码 → 读回验证音轨/帧数(主体管线完整性回归)
// 3) 插件缺失 → 明确报错退出码1(标准方案失败必须可检测)
// ============================================================================
#include "selftest_runner.h"
#include "webm_facade.h"
#include "plugins/fcc_webm_api.h"
#include "image_save.h"          // cliPrint
#include "log.h"
#include "photo_editor/editor.h" // editor 端到端
#include "fcp_format.h"

#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
static std::wstring utf8ToWideStatic2(const std::string& s) {
    int wl = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    if (wl <= 1) return std::wstring();
    std::wstring w(wl - 1, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), wl);
    return w;
}
#endif

// Facade 内部导出: 懒加载后的插件API(webm_player.cpp 同款声明)
const FccWebmApi* webmPluginApi();

// console_write 适配器: 插件输出字节 → cliPrint 管线
static int hostConsoleWrite(const char* data, int len) {
    if (len <= 0) return len;
    std::string s(data, (size_t)len);
    cliPrint("%s", s.c_str());
    return len;
}

int webmSelftestMain(const std::string& workDir) {
    int fails = 0;

    // ---- 0. 插件可用性 ----
    const FccWebmApi* api = webmPluginApi();
    if (!api) {
        cliPrint("[webm-selftest] FAIL: fcc_webm_plugin.dll 未加载 — "
                 "无法执行webm自测\n");
        return 1;
    }

    // ---- 1. 插件内核自测(编码往返/探测/音轨/混音/循环复用) ----
    fails += api->selftest ? api->selftest(workDir.c_str(), hostConsoleWrite) : 1;

    std::string tmp = workDir.empty() ? ".peng_st_" : (workDir + "/.peng_st_");

    // ---- 2. editor 端到端(#1567): 动画模式+帧级音频元数据 → 保存webm → 音轨 ----
    {
        auto& ec = editor::editorCtx();
        const int W = 96, H = 64, N = 3;
        ec.layers.clear();
        ec.sourceImagePath = "";
        ec.canvasW = W; ec.canvasH = H;
        ec.viewScale = 1.f; ec.viewOffsetX = ec.viewOffsetY = 0;
        ec.animMode = true;
        ec.animFps = 5.0;
        ec.globalQuality = 80.f;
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
            if (f == 0) {
                fcp::FcpMetadataItem a;
                a.name = "tone.wav";
                a.type = "audio";
                a.data = makeWav(0.4, 660, 9000);
                a.frame = f;
                l->frameMetadata.push_back(std::move(a));
            }
            ec.layers.push_back(std::move(l));
        }
        ec.activeLayerIdx = 0;

        std::string p = tmp + "editor_av.webm";
        bool ok = editor::editorSaveToPath(p);
        if (!ok) {
            fails++;
            cliPrint("[webm-selftest] FAIL: editor-webm-save — editorSaveToPath(.webm) false\n");
        } else {
            std::vector<uint8_t> bytes;
            FILE* f =
#ifdef _WIN32
                _wfopen(utf8ToWideStatic2(p).c_str(), L"rb");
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
                fails++;
                cliPrint("[webm-selftest] FAIL: editor-webm-read — 保存文件读取失败\n");
            } else if (!webmc::hasAudioTrack(bytes.data(), bytes.size())) {
                fails++;
                cliPrint("[webm-selftest] FAIL: editor-webm-audio — hasAudioTrack false (帧级音频未进webm)\n");
            } else {
                int pw = 0, ph = 0;
                uint32_t fc = 0;
                webmc::probeSize(bytes.data(), bytes.size(), pw, ph, &fc);
                if (pw == W && ph == H && fc == N)
                    cliPrint("[webm-selftest] PASS: editor WebM端到端(帧级音频→A_OPUS音轨)\n");
                else {
                    fails++;
                    cliPrint("[webm-selftest] FAIL: editor-webm-probe — 视频轨尺寸/帧数不符\n");
                }
            }
        }
        ec.layers.clear();
        ec.animMode = false;
        ec.canvasW = ec.canvasH = 0;
        std::remove(p.c_str());
    }

    // ---- 3. editor 循环端到端(#7490): 文件级'*'音频 → 帧序列循环扩展 ----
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
        fcp::FcpMetadataItem a;
        a.name = "*tone.wav";
        a.type = "audio";
        a.data = makeWav(1.0, 440, 9000);
        a.frame = -1;
        ec.metadataItems.push_back(std::move(a));

        std::string p = tmp + "editor_loop.webm";
        bool ok = editor::editorSaveToPath(p);
        if (!ok) {
            fails++;
            cliPrint("[webm-selftest] FAIL: editor-webm-loop — editorSaveToPath(.webm) false\n");
        } else {
            std::vector<uint8_t> bytes;
            FILE* f =
#ifdef _WIN32
                _wfopen(utf8ToWideStatic2(p).c_str(), L"rb");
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
                fails++;
                cliPrint("[webm-selftest] FAIL: editor-webm-loop — 读取失败\n");
            } else if (!webmc::hasAudioTrack(bytes.data(), bytes.size())) {
                fails++;
                cliPrint("[webm-selftest] FAIL: editor-webm-loop — hasAudioTrack false\n");
            } else {
                int pw = 0, ph = 0;
                uint32_t fc = 0;
                webmc::probeSize(bytes.data(), bytes.size(), pw, ph, &fc);
                // 0.6s动画(3帧0.2s)循环到1.0s → 5帧
                if (pw == W && ph == H && fc == 5)
                    cliPrint("[webm-selftest] PASS: editor WebM循环('*'音频→帧序列循环5帧)\n");
                else {
                    fails++;
                    cliPrint("[webm-selftest] FAIL: editor-webm-loop — 帧数应5(循环扩展)\n");
                }
            }
        }
        ec.layers.clear();
        ec.animMode = false;
        ec.metadataItems.clear();
        ec.canvasW = ec.canvasH = 0;
        std::remove(p.c_str());
    }

    cliPrint("[webm-selftest] %s (fails=%d)\n",
             fails == 0 ? "ALL PASS" : "HAS FAILURES", fails);
    return fails;
}
