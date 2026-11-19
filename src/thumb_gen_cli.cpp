// ============================================================================
// thumb_gen_cli.cpp — fcc.exe 无头缩略图生成 CLI 实现
// ============================================================================
// 详见 thumb_gen_cli.h。设计要点:
// - 精简无头路径: 3D(fbx/glb/gltf)走 renderFbxThumbnail(主程序内, gpuscene
//   GPU 渲染), 普通图像走 decodeFileDownsampled(CPU) — 均不加载插件宿主
//   (避免 lua/mpv/webm 伴随加载拖慢与干扰); 仅视频/音乐才加载 mpv 插件走
//   PluginHost::getThumbnailRaw(内部自带磁盘缓存读写)
// - 统一写 .jpg 缓存 (缩略图缓存统一 JPEG):
//   WIC/资源管理器 Shell 扩展与 fcc 应用内预览条均直读 jpg
// - 文件名清洗/缓存路径规则与 plugin_host.cpp thumbWorker 逐字一致:
//   {parentDir}\.fcc_cache\{stem 去扩展名, :*?"<>| → _}.jpg
// ============================================================================
#include "thumb_gen_cli.h"

#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "cache_paths.h" // fccEnsureHiddenDir: .fcc_cache 目录隐藏
#include "config.h"
#include "fbx_player.h"  // renderFbxThumbnail
#include "image_decoder.h"
#include "image_list.h"
#include "image_save.h"  // cliPrint
#include "log.h"
#include "plugins/plugin_host.h"
#include "settings_ui.h"
#include "str_convert.h"

#include "stb_image_write.h"

namespace fs = std::filesystem;

namespace thumbgen {

// ---- 缓存路径规则 (与 plugin_host.cpp thumbWorker 保持一致) ----
static std::string sanitizeStem(const std::string& fn) {
    std::string s = fn;
    for (auto& c : s)
        if (c == ':' || c == '*' || c == '?' || c == '"' || c == '<' ||
            c == '>' || c == '|')
            c = '_';
    return s;
}

static void cachePathsFor(const std::string& pathUtf8, std::string& cacheDir,
                          std::string& jpgPath) {
    size_t slash = pathUtf8.find_last_of("/\\");
    std::string parentDir = (slash != std::string::npos) ? pathUtf8.substr(0, slash) : ".";
    std::string fn = (slash != std::string::npos) ? pathUtf8.substr(slash + 1) : pathUtf8;
    // (#2608) 缓存键=完整文件名(含扩展名): <stem>.jpg 会与同 stem 的源目录
    // 真实图片及其 sidecar(.fcc.json)碰撞(test.mp4 封面 ↔ test.jpg 图片)
    cacheDir = parentDir + "\\.fcc_cache";
    jpgPath = cacheDir + "\\" + sanitizeStem(fn) + ".jpg";
}

// mtime(cache) >= mtime(源) 才视为有效 (同 thumbWorker 缓存校验)
static bool cacheFileValid(const std::string& cachePathUtf8,
                           const std::string& srcPathUtf8) {
    std::error_code ec;
    fs::path cacheP = fcc::utf8ToPath(cachePathUtf8);
    fs::path srcP = fcc::utf8ToPath(srcPathUtf8);
    if (!fs::exists(cacheP, ec) || !fs::exists(srcP, ec)) return false;
    auto srcTime = fs::last_write_time(srcP, ec);
    if (ec) return false;
    auto cacheTime = fs::last_write_time(cacheP, ec);
    if (ec) return false;
    return cacheTime >= srcTime;
}

// 路径索引记录 — ShellExt 只拿到裸文件名(shell 不给目录),
// 靠本索引还原完整路径 → 源目录 .fcc_cache 与应用共用。
// %TEMP%\.fcc_cache\paths.idx, 行: size\tname\tfullpath(UTF-8)\n;
// 键去重(新值覆盖旧值), 超限紧凑重写(留最新 65536 条)。
static void recordPathIndex(const fs::path& src) {
    std::error_code ec;
    uintmax_t sz = fs::file_size(src, ec);
    if (ec || sz == 0) return;
    wchar_t td[MAX_PATH] = {};
    if (!GetTempPathW(MAX_PATH, td)) return;
    fs::path idx = fs::path(td) / L".fcc_cache" / L"paths.idx";
    fccEnsureHiddenDir(idx.parent_path());
    std::string key = std::to_string((unsigned long long)sz) + "\t" +
                      fcc::pathToUtf8(src.filename());
    std::string newline = key + "\t" + fcc::pathToUtf8(src) + "\n";
    // 读旧索引 → 按 key 去重(保序, 新值覆盖) → 追加/重写
    std::vector<std::string> kept;
    std::unordered_map<std::string, size_t> slot;
    {
        std::ifstream in(idx, std::ios::binary);
        if (in) {
            std::string line;
            while (std::getline(in, line)) {
                if (line.empty() || line.back() == '\r') {
                    if (!line.empty() && line.back() == '\r') line.pop_back();
                    if (line.empty()) continue;
                }
                size_t t1 = line.find('\t');
                size_t t2 = (t1 == std::string::npos) ? std::string::npos
                                                      : line.find('\t', t1 + 1);
                if (t1 == std::string::npos || t2 == std::string::npos) continue;
                std::string k = line.substr(0, t2);
                if (k == key) continue;  // 旧行丢弃, 由新行取代
                auto it = slot.find(k);
                if (it != slot.end())
                    kept[it->second].clear();  // 同键旧行清空占位
                else
                    slot[k] = kept.size();
                kept.push_back(std::move(line));
            }
        }
    }
    // 追加新行 + 超限裁剪(留最新)
    slot.clear();
    if (kept.size() > 65536) kept.erase(kept.begin(), kept.begin() + (kept.size() - 65536));
    std::string outBuf;
    for (auto& l : kept)
        if (!l.empty()) {
            outBuf += l;
            outBuf += '\n';
        }
    outBuf += newline;
    std::ofstream outf(idx, std::ios::binary | std::ios::trunc);
    if (outf) outf.write(outBuf.data(), (std::streamsize)outBuf.size());
}

void recordPathIndexUtf8(const std::string& pathUtf8) {
    if (pathUtf8.empty()) return;
    static std::mutex s_idxMutex;
    std::lock_guard<std::mutex> lk(s_idxMutex);
    recordPathIndex(fcc::utf8ToPath(pathUtf8));
}

static bool writeFileBytesW(const fs::path& p, const uint8_t* data, size_t n) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f.write((const char*)data, (std::streamsize)n);
    return f.good();
}

// 写 .jpg(WIC 万能可解) — 成功返回 true
static bool writeJpgCache(const std::string& jpgPath, const uint8_t* rgba,
                          int w, int h) {
    std::vector<uint8_t> jpg;
    auto capture = [](void* ctx, void* data, int size) {
        auto* p = (std::vector<uint8_t>*)ctx;
        p->insert(p->end(), (uint8_t*)data, (uint8_t*)data + size);
    };
    stbi_write_jpg_to_func(capture, &jpg, w, h, 4, rgba, 90);
    if (jpg.empty()) return false;
    return writeFileBytesW(fcc::utf8ToPath(jpgPath), jpg.data(), jpg.size());
}

bool tryGenThumbCli(int argc, char** argv, int* rc) {
    // ---- 解析 --gen-thumb <path> [--thumb-size N] [--thumb-timeout-ms N] ----
    // 宽字符命令行解析: 路径可含非 ASCII（ANSI argv 是本机码页, 直当 UTF-8
    // 用会乱码; CommandLineToArgvW + utf8 转换保真）
    std::string pathUtf8;
    int maxDim = 256;
    int timeoutMs = 30000;
    {
        int nW = 0;
        LPWSTR* argvW = nullptr;
        if (HMODULE sh32 = GetModuleHandleW(L"shell32.dll")) {
            auto pC2A = (LPWSTR* (WINAPI*)(LPCWSTR, int*))GetProcAddress(
                sh32, "CommandLineToArgvW");
            if (pC2A) argvW = pC2A(GetCommandLineW(), &nW);
        }
        for (int i = 1; argvW && i < nW; ++i) {
            if (!argvW[i]) continue;
            std::wstring a = argvW[i];
            if (a == L"--gen-thumb") {
                if (i + 1 < nW && argvW[i + 1][0])
                    pathUtf8 = fcc::pathToUtf8(fs::path(argvW[++i]));
            } else if (a.rfind(L"--gen-thumb=", 0) == 0 && a.size() > 12) {
                pathUtf8 = fcc::pathToUtf8(fs::path(a.substr(12)));
            } else if (a == L"--thumb-size" && i + 1 < nW) {
                maxDim = _wtoi(argvW[++i]);
            } else if (a.rfind(L"--thumb-size=", 0) == 0) {
                maxDim = _wtoi(a.c_str() + 13);
            } else if (a == L"--thumb-timeout-ms" && i + 1 < nW) {
                timeoutMs = _wtoi(argvW[++i]);
            } else if (a.rfind(L"--thumb-timeout-ms=", 0) == 0) {
                timeoutMs = _wtoi(a.c_str() + 19);
            }
        }
        if (argvW) LocalFree(argvW);
    }
    (void)argc;
    (void)argv;
    if (pathUtf8.empty()) return false;  // 非 --gen-thumb 调用

    if (rc) *rc = 1;
    if (maxDim < 32) maxDim = 32;
    if (maxDim > 512) maxDim = 512;
    if (timeoutMs < 2000) timeoutMs = 2000;

    {
        std::error_code ec;
        if (!fs::exists(fcc::utf8ToPath(pathUtf8), ec)) {
            cliPrint("Error: --gen-thumb source not found: %s\n", pathUtf8.c_str());
            return true;
        }
    }

    std::string cacheDir, jpgPath;
    cachePathsFor(pathUtf8, cacheDir, jpgPath);

    // ---- 快路径: .jpg 缓存已有效 → 退出 0 (资源管理器直接读) ----
    if (cacheFileValid(jpgPath, pathUtf8)) {
        fccEnsureHiddenDir(fcc::utf8ToPath(cacheDir));  // 老目录幂等补隐藏
        dbgPrint("[gen-thumb] cache hit (jpg): %s\n", jpgPath.c_str());
        if (rc) *rc = 0;
        return true;
    }

    // ---- 配置加载 (mpv 开关/封面模式等; 失败容忍用默认值) ----
    {
        wchar_t exePathBufW[1024];
        if (GetModuleFileNameW(nullptr, exePathBufW, 1024) > 0) {
            fs::path exeDir = fs::path(exePathBufW).parent_path();
            settingsInit(fcc::pathToUtf8(exeDir));
        }
    }

    fs::path srcPathFs = fcc::utf8ToPath(pathUtf8);
    recordPathIndex(srcPathFs);  // 真实路径入库 → ShellExt 裸名还原
    std::vector<uint8_t> rgba;
    int w = 0, h = 0;

    if (ImageList::isFbxFile(srcPathFs)) {
        // ---- 3D 模型: 主程序内 gpuscene GPU 渲染 (无需插件宿主) ----
        bool ok = renderFbxThumbnail(pathUtf8, maxDim, rgba, w, h, nullptr);
        dbgPrint("[gen-thumb] fbx render %s: %s (%dx%d)\n", ok ? "ok" : "fail",
                 pathUtf8.c_str(), w, h);
        if (!ok) return true;
    } else if (ImageList::isVideoFile(srcPathFs) ||
               ImageList::isMusicFile(srcPathFs)) {
        // ---- 视频/音乐: 需 mpv 插件 → 完整缩略图管线(含磁盘缓存) ----
        // 存命令行供插件 DLL has_arg 查询(--log/--debug 日志开关; CLI 自行
        // 解析未走主路径 setCommandLine, 否则插件日志永远静默 #2438)
        plugins().setCommandLine(argc, argv);
        plugins().load(true);
        if (!plugins().waitForMPV(8000))
            dbgPrint("[gen-thumb] mpv not ready, media thumb may fail\n");
        bool ok = plugins().getThumbnailRaw(pathUtf8.c_str(), maxDim, rgba, w, h,
                                            timeoutMs);
        dbgPrint("[gen-thumb] media pipeline %s: %s (%dx%d)\n",
                 ok ? "ok" : "fail", pathUtf8.c_str(), w, h);
        if (!ok) return true;
    } else {
        // ---- 普通图像: CPU 解码 (tga/pcx/cur/ani/xcur/avif/webp/svg/ora/fcc...) ----
        // (#2790) .fcc/.ora 图层调光调色/滤镜/美颜必须在缩略图里起效:
        // 无 GPU 路径走 CPU 效果链 + 调色范围链接混合(fcpEffects=true)
        PixelData pd = decodeFileDownsampled(pathUtf8, maxDim, true);
        if (!pd.pixels || pd.w <= 0 || pd.h <= 0) {
            dbgPrint("[gen-thumb] image decode fail: %s\n", pathUtf8.c_str());
            return true;
        }
        w = pd.w;
        h = pd.h;
        rgba.assign(pd.pixels->data(), pd.pixels->data() + (size_t)w * h * 4);
    }

    if (w <= 0 || h <= 0 || rgba.size() != (size_t)w * h * 4) return true;

    // ---- 写缓存: 统一 JPEG (.jpg WIC/Shell 扩展/应用内均可直读) ----
    // 源目录 .fcc_cache 优先; 无写权限(网络共享/只读卷) → 回退 %TEMP%\.fcc_cache
    // (Shell 扩展读取侧同规则: 先源目录后 %TEMP%)
    fccEnsureHiddenDir(fcc::utf8ToPath(cacheDir));
    if (!writeJpgCache(jpgPath, rgba.data(), w, h)) {
        wchar_t td[MAX_PATH] = {};
        std::string fallback = GetTempPathW(MAX_PATH, td)
                                   ? (fcc::pathToUtf8(fs::path(td)) +
                                      ".fcc_cache\\" +
                                      fs::path(fcc::utf8ToPath(jpgPath))
                                          .filename()
                                          .string())
                                   : std::string();
        if (!fallback.empty()) {
            fs::path fbP = fcc::utf8ToPath(fallback);
            fccEnsureHiddenDir(fbP.parent_path());
            if (writeJpgCache(fallback, rgba.data(), w, h)) {
                dbgPrint("[gen-thumb] src dir unwritable → wrote %s (%dx%d)\n",
                         fallback.c_str(), w, h);
                if (rc) *rc = 0;
                return true;
            }
        }
        cliPrint("Error: --gen-thumb failed to write cache jpg\n");
        return true;
    }
    dbgPrint("[gen-thumb] wrote %s (%dx%d)\n", jpgPath.c_str(), w, h);
    if (rc) *rc = 0;
    return true;
}

}  // namespace thumbgen
