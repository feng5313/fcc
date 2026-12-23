// ============================================================================
// thumb_gen_cli.cpp — 主程序无头缩略图生成 CLI 实现
// ============================================================================
// 详见 thumb_gen_cli.h。设计要点:
// - 精简无头路径: 3D(fbx/glb/gltf)走 renderFbxThumbnail(主程序内, gpuscene
//   GPU 渲染, 无需插件宿主); 普通图像走 decodeFileDownsampled(CPU), CLI 进程
//   先装载插件宿主并等扫描完成(插件注册的解码器装载后才可查);
//   视频/音乐加载 mpv 插件走 PluginHost::getThumbnailRaw(内部自带磁盘缓存读写)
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
#include <set>
#include <string>
#include <thread>
#include <deque>
#include <condition_variable>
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
#include <shellapi.h>
#include <shlobj.h>  // (#13686) SHChangeNotify: 触碰源文件后通知 shell 失效缩略图缓存(同 plugin_host 惯例)
#include <shlguid.h>
#include <thumbcache.h>  // (#3742) IThumbnailCache: 检测系统缩略图是否被缓存为占位图标
#pragma comment(lib, "uuid.lib")
#endif

#include "cache_paths.h" // fccEnsureHiddenDir: .fcc_cache 目录隐藏
#include "config.h"
#include "fbx_player.h"  // renderFbxThumbnail
#include "fx_cpu.h"      // (#13677) sidecar 未烘焙调色参数的 CPU 效果链
#include "image_decoder.h"
#include "image_list.h"
#include "image_save.h"  // cliPrint
#include "log.h"
#include "plugins/plugin_host.h"
#include "settings_ui.h"
#include "str_convert.h"
#include "thumb_guard.h"  // (#15378) 加密fcc缩略图占位/加密层排除
#include "platform_win32.h"  // (#3355) fccGenThumbMarkSelf 单实例保护标记

#include "vendored_stb_write.h"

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

// mtime(cache) >= max(mtime(源), mtime(sidecar)) 才视为有效。
// (#13683) sidecar(.fcc_cache/{文件名}.fcc.json: adjust/particles/physics/weather…)
// 落盘不改源文件 mtime，但它决定画面 → 必须一并判定，否则旧缩略图被当成有效。
static bool cacheFileValid(const std::string& cachePathUtf8,
                           const std::string& srcPathUtf8) {
    std::error_code ec;
    fs::path cacheP = fcc::utf8ToPath(cachePathUtf8);
    fs::path srcP = fcc::utf8ToPath(srcPathUtf8);
    if (!fs::exists(cacheP, ec) || !fs::exists(srcP, ec)) return false;
    auto srcTime = fs::last_write_time(srcP, ec);
    if (ec) return false;
    size_t slash = srcPathUtf8.find_last_of("/\\");
    std::string dir = (slash != std::string::npos) ? srcPathUtf8.substr(0, slash) : ".";
    std::string fn = (slash != std::string::npos) ? srcPathUtf8.substr(slash + 1) : srcPathUtf8;
    fs::path sideP = fcc::utf8ToPath(dir + "\\.fcc_cache\\" + fn + ".fcc.json");
    auto sideTime = fs::last_write_time(sideP, ec);
    if (!ec && sideTime > srcTime) srcTime = sideTime;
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

// (#3412) 解码失败占位缓存: 纯色灰 jpg — explorer 重取命中稳定显示, 防反复派生 gen
static void writePlaceholderJpg(const std::string& jpgPath, int maxDim) {
    int d = maxDim > 0 ? maxDim : 256;
    std::vector<uint8_t> rgba((size_t)d * d * 4, 0x80);  // 灰色(128,128,128,255)
    writeJpgCache(jpgPath, rgba.data(), d, d);
}

// 等插件宿主扫描完成: 插件(含其注册的解码器)在扫描线程装载,
// 未完成时查表必空 — 与 PluginHost::waitForMPV 同语义的通用等待
static bool waitPluginScanDone(int timeoutMs) {
    if (plugins().pluginsScanned()) return true;
    int waited = 0;
    while (!plugins().pluginsScanned() && waited < timeoutMs) {
        Sleep(10);
        waited += 10;
    }
    return plugins().pluginsScanned();
}

static bool genThumbImpl(const std::string& pathUtf8, int maxDim, int timeoutMs,
                         bool force, bool cliMode, int argc, char** argv, int* rc);

bool tryGenThumbCli(int argc, char** argv, int* rc) {
    // ---- 解析 --gen-thumb <path> [--thumb-size N] [--thumb-timeout-ms N] ----
    // 宽字符命令行解析: 路径可含非 ASCII（ANSI argv 是本机码页, 直当 UTF-8
    // 用会乱码; CommandLineToArgvW + utf8 转换保真）
    std::string pathUtf8;
    std::string invalidatePath;   // --invalidate-thumb <path>: 只失效缓存，不生成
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
            } else if (a == L"--invalidate-thumb") {
                if (i + 1 < nW && argvW[i + 1][0])
                    invalidatePath = fcc::pathToUtf8(fs::path(argvW[++i]));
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
    // (#3355) 单实例保护: 无头生成进程无窗口属性, killExistingInstance 会误杀 →
    // 尽早标记自身(命名事件, 进程退出自动销毁, 保护自动解除)
    if (!pathUtf8.empty() || !invalidatePath.empty()) fccGenThumbMarkSelf();
    if (!invalidatePath.empty()) {
        // (#13677) 特效参数持久化后失效磁盘缩略图缓存（源文件 mtime 不变时唯一手段）
        invalidateThumbFile(invalidatePath);
        dbgPrint("[gen-thumb] cache invalidated: %s\n", invalidatePath.c_str());
        if (rc) *rc = 0;
        return true;
    }
    if (pathUtf8.empty()) return false;  // 非 --gen-thumb 调用

    if (rc) *rc = 1;
    if (maxDim < 32) maxDim = 32;
    if (maxDim > 512) maxDim = 512;
    if (timeoutMs < 2000) timeoutMs = 2000;
    return genThumbImpl(pathUtf8, maxDim, timeoutMs, false, true, argc, argv, rc);
}

// (#13686) 把缓存 jpg 的 mtime 抬到 >= max(源, sidecar)：touchSourceFile 重写源文件产生
// 写事件后，若缓存比源旧，Shell 扩展会判 miss 并派生 CPU --gen-thumb 重建 → 覆盖掉 GPU
// 合成帧采集的缩略图（粒子/线框等只在渲染帧里，CPU 解码看不到）。抬代际后读取侧命中。
// (#2797) 导出: "设为封面"链(touch 后 stamp 封面)复用。
void stampCacheNotOlderThan(const std::string& srcPathUtf8,
                            const std::string& cachePathUtf8) {
    fs::path src = fcc::utf8ToPath(srcPathUtf8);
    fs::path cache = fcc::utf8ToPath(cachePathUtf8);
    WIN32_FILE_ATTRIBUTE_DATA faSrc = {}, faSide = {}, faCache = {};
    if (!GetFileAttributesExW(src.c_str(), GetFileExInfoStandard, &faSrc)) return;
    if (!GetFileAttributesExW(cache.c_str(), GetFileExInfoStandard, &faCache)) return;
    ULONGLONG best = ((ULONGLONG)faSrc.ftLastWriteTime.dwHighDateTime << 32) |
                     faSrc.ftLastWriteTime.dwLowDateTime;
    size_t slash = srcPathUtf8.find_last_of("/\\");
    std::string side = (slash != std::string::npos ? srcPathUtf8.substr(0, slash) : "") +
                       "\\.fcc_cache\\" +
                       srcPathUtf8.substr(slash == std::string::npos ? 0 : slash + 1) +
                       ".fcc.json";
    if (GetFileAttributesExW(fcc::utf8ToPath(side).c_str(), GetFileExInfoStandard, &faSide)) {
        ULONGLONG t = ((ULONGLONG)faSide.ftLastWriteTime.dwHighDateTime << 32) |
                      faSide.ftLastWriteTime.dwLowDateTime;
        if (t > best) best = t;
    }
    ULONGLONG mtCache = ((ULONGLONG)faCache.ftLastWriteTime.dwHighDateTime << 32) |
                        faCache.ftLastWriteTime.dwLowDateTime;
    if (mtCache >= best) return;
    best += 10;   // +1μs: cacheFresh 判定为 >=，严格更新即可命中
    FILETIME ft = {};
    ft.dwLowDateTime = (DWORD)(best & 0xFFFFFFFFull);
    ft.dwHighDateTime = (DWORD)(best >> 32);
    HANDLE h = CreateFileW(cache.c_str(), GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    SetFileTime(h, nullptr, nullptr, &ft);
    CloseHandle(h);
}

// 生成实现(CLI --gen-thumb 与保存后主动重建 regenThumbFile 共用)
// force=true: 忽略"缓存已有效"快路径, 重算并写缓存(#13677 保存后强制更新缩略图)
// cliMode=true: 独立进程，需自行 settingsInit + 插件装载；false=应用内调用(已装载)
// argc/argv: 插件 DLL has_arg 查询(--log/--debug #2438)，应用内传 0/nullptr
static bool genThumbImpl(const std::string& pathUtf8, int maxDim, int timeoutMs,
                         bool force, bool cliMode, int argc, char** argv, int* rc) {
    {
        std::error_code ec;
        if (!fs::exists(fcc::utf8ToPath(pathUtf8), ec)) {
            cliPrint("Error: --gen-thumb source not found: %s\n", pathUtf8.c_str());
            return true;
        }
    }

    std::string cacheDir, jpgPath;
    cachePathsFor(pathUtf8, cacheDir, jpgPath);

    // (#15378) 加密档探测(缓存命中判定与插件装载分支共用):
    // 1=整档加密(占位图) 2=图层加密(合成排除加密层)
    const int encKind = thumbguard::fccEncKind(pathUtf8);

    // ---- 快路径: .jpg 缓存已有效 → 退出 0 (资源管理器直接读) ----
    // (#15378) 加密档缓存不可信(旧版可能含解密内容) → 跳过命中快路径强制重建
    if (!force && encKind == 0 && cacheFileValid(jpgPath, pathUtf8)) {
        fccEnsureHiddenDir(fcc::utf8ToPath(cacheDir));  // 老目录幂等补隐藏
        dbgPrint("[gen-thumb] cache hit (jpg): %s\n", jpgPath.c_str());
        refreshShellThumbIfPlaceholder(pathUtf8, jpgPath.c_str());  // (#3742) 占位 → 主动刷新
        if (rc) *rc = 0;
        return true;
    }

    // ---- 配置加载 (mpv 开关/封面模式等; 失败容忍用默认值) ----
    // 应用内(保存后重建)已在主程序装载配置，重复 settingsInit 会用磁盘 fcc.json
    // 覆盖内存中未保存的设置 → 跳过
    if (cliMode) {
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
    int origW = 0, origH = 0;   // 原始尺寸(折算 sidecar blur 半径用)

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
        if (cliMode) {
            plugins().setCommandLine(argc, argv);
            plugins().load(true);
            if (!plugins().waitForMPV(8000))
                dbgPrint("[gen-thumb] mpv not ready, media thumb may fail\n");
        } else {
            // 应用内重建: 插件宿主已由主程序装载，只等 mpv 门面指针就绪
            if (!plugins().waitForMPV(3000))
                dbgPrint("[gen-thumb] mpv not ready (app), media thumb may fail\n");
        }
        bool ok = plugins().getThumbnailRaw(pathUtf8.c_str(), maxDim, rgba, w, h,
                                            timeoutMs);
        dbgPrint("[gen-thumb] media pipeline %s: %s (%dx%d)\n",
                 ok ? "ok" : "fail", pathUtf8.c_str(), w, h);
        if (!ok) return true;
    } else {
        // ---- 普通图像: CPU 解码 (tga/pcx/cur/ani/xcur/avif/webp/svg/ora/fcc...) ----
        // CLI 进程自行装载插件宿主(与视频/音乐分支同模式): 插件注册的解码器
        // 在宿主扫描线程装载, 不装载则 decodeViaPlugin 查表必空; 应用内已由
        // 主程序装载, 只等扫描完成。存命令行供插件 DLL has_arg 查询(#2438)。
        // (#15378) 整档加密fcc: 占位图(图标+锁)零解码零插件 → 跳过插件装载
        // 等待立刻出图(#15441); decodeFileDownsampled 内部同口径 guard
        if (encKind != 1) {
            if (cliMode) {
                plugins().setCommandLine(argc, argv);
                plugins().load(false);
                if (!waitPluginScanDone(8000))
                    dbgPrint("[gen-thumb] plugin scan not ready, image thumb may fail\n");
            } else if (!waitPluginScanDone(3000)) {
                dbgPrint("[gen-thumb] plugin scan not ready (app), image thumb may fail\n");
            }
        }
        // (#2790) .fcc/.ora 图层调光调色/滤镜/美颜必须在缩略图里起效:
        // 无 GPU 路径走 CPU 效果链 + 调色范围链接混合(fcpEffects=true)
        PixelData pd = decodeFileDownsampled(pathUtf8, maxDim, true);
        if (!pd.pixels || pd.w <= 0 || pd.h <= 0) {
            dbgPrint("[gen-thumb] image decode fail: %s\n", pathUtf8.c_str());
            // (#3412) 解码失败写占位缓存+touch: explorer 重取命中占位(稳定显示),
            // 不再反复派生 gen(防占位固化循环浪费)
            writePlaceholderJpg(jpgPath, maxDim);
            touchSourceFile(pathUtf8);
            stampCacheNotOlderThan(pathUtf8, jpgPath);
            return true;
        }
        w = pd.w;
        h = pd.h;
        origW = pd.origW > 0 ? pd.origW : pd.w;
        origH = pd.origH > 0 ? pd.origH : pd.h;
        rgba.assign(pd.pixels->data(), pd.pixels->data() + (size_t)w * h * 4);
    }

    if (w <= 0 || h <= 0 || rgba.size() != (size_t)w * h * 4) return true;

    // (#13677/#13686) sidecar(.fcc_cache/{名}.fcc.json)里未起效的显示状态必须在缩略图里
    // 起效：adjust(调色/滤镜/美颜，与看图侧 renderer 整图 pass 同语义，全图作用域) +
    // rotation(看图旋转，正值顺时针) + flipH(左右翻转)。范围链接属 fcc 图层数据已在上处理
    // (#15378) 整档加密占位图(图标+锁)不适用视觉状态: 免调色/旋转扭曲占位画面
    if (encKind != 1) {
        fxcpu::SidecarVisual vis;
        if (fxcpu::sidecarVisualState(pathUtf8, vis)) {
            float s = (origW > 0 && w < origW) ? (float)w / (float)origW : 1.f;
            if (s > 0.f && s < 1.f) vis.adj.br *= s;   // 模糊半径按缩略比例折算(视觉等价)
            if (vis.adj.any()) {
                std::vector<uint8_t> eff((size_t)w * h * 4);
                fxcpu::applyEffectChain(rgba.data(), eff.data(), w, h, vis.adj);
                rgba = std::move(eff);
                dbgPrint("[gen-thumb] sidecar 调色起效: %s (%dx%d, blurScale=%.2f)\n",
                         pathUtf8.c_str(), w, h, s);
            }
            if (fxcpu::rotateFlipRGBA(rgba, w, h, vis.rotationDeg, vis.flipH)) {
                dbgPrint("[gen-thumb] sidecar 旋转/翻转起效: %s rot=%.1f flipH=%d → %dx%d\n",
                         pathUtf8.c_str(), vis.rotationDeg, vis.flipH ? 1 : 0, w, h);
            }
        }
    }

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
                touchSourceFile(pathUtf8);   // (#13686) 真实写事件 → 系统缩略图失效重取
                stampCacheNotOlderThan(pathUtf8, fallback);   // (#13686) 缓存代际 ≥ 源，读取侧命中不被 CPU 派生覆盖
                if (rc) *rc = 0;
                return true;
            }
        }
        cliPrint("Error: --gen-thumb failed to write cache jpg\n");
        return true;
    }
    dbgPrint("[gen-thumb] wrote %s (%dx%d)\n", jpgPath.c_str(), w, h);
    touchSourceFile(pathUtf8);   // (#13686) 真实写事件 → 系统缩略图立即失效重取(无需 F5)
    stampCacheNotOlderThan(pathUtf8, jpgPath);   // (#13686) 缓存代际 ≥ max(源,sidecar) → 读取侧命中
    if (rc) *rc = 0;
    return true;
}

// (#13677) 保存/持久化后强制重建磁盘缩略图缓存(force=忽略旧缓存命中)
// 调用方: 编辑器保存成功路径等; 同步执行(在保存线程内, 不阻塞 UI)
bool regenThumbFile(const std::string& pathUtf8, int maxDim, int timeoutMs) {
    if (pathUtf8.empty()) return false;
    if (maxDim < 32) maxDim = 32;
    if (maxDim > 512) maxDim = 512;
    if (timeoutMs < 2000) timeoutMs = 2000;
    int rc = 1;
    genThumbImpl(pathUtf8, maxDim, timeoutMs, true, false, 0, nullptr, &rc);
    return rc == 0;
}

// (#13686) 让系统缩略图失效重取：重写源文件末字节（内容/大小不变）产生真实写事件 +
// SHChangeNotify。特效/旋转只写 sidecar 时源文件无写事件 → Explorer 一直复用旧位图(#13683)。
void touchSourceFile(const std::string& pathUtf8) {
    if (pathUtf8.empty()) return;
    fs::path p = fcc::utf8ToPath(pathUtf8);
    std::error_code ec;
    if (!fs::exists(p, ec)) return;

    DWORD attrs = GetFileAttributesW(p.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) return;

    HANDLE h = CreateFileW(p.c_str(), GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        // 只读/占用 → 退化为仅改 mtime
        HANDLE ho = CreateFileW(p.c_str(), GENERIC_WRITE,
                                FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (ho != INVALID_HANDLE_VALUE) {
            FILETIME ft;
            GetSystemTimeAsFileTime(&ft);
            SetFileTime(ho, nullptr, nullptr, &ft);
            CloseHandle(ho);
        }
        SHChangeNotify(SHCNE_UPDATEITEM, SHCNF_PATHW, p.c_str(), nullptr);
        return;
    }

    // ★关键（实测）：Explorer 只对“真实写入事件”失效缩略图条目；SetFileTime 改 mtime
    //   不产生写事件 → 系统缩略图一直显示旧位图。重写末字节（内容/大小不变）产生
    //   FILE_NOTIFY_CHANGE_LAST_WRITE，打开中的文件夹会立即重新向 provider 取图。
    LARGE_INTEGER sz = {};
    bool wrote = false;
    if (GetFileSizeEx(h, &sz) && sz.QuadPart > 0) {
        BYTE b = 0;
        DWORD rd = 0, wr = 0;
        LARGE_INTEGER off = {};
        off.QuadPart = sz.QuadPart - 1;
        if (SetFilePointerEx(h, off, nullptr, FILE_BEGIN) &&
            ReadFile(h, &b, 1, &rd, nullptr) && rd == 1 &&
            SetFilePointerEx(h, off, nullptr, FILE_BEGIN) &&
            WriteFile(h, &b, 1, &wr, nullptr) && wr == 1) {
            FlushFileBuffers(h);
            wrote = true;
        }
    }
    if (!wrote) {
        FILETIME ft;
        GetSystemTimeAsFileTime(&ft);
        SetFileTime(h, nullptr, nullptr, &ft);
    }
    CloseHandle(h);

    // 属性复原（只读/隐藏等不被写入操作意外改变）
    SetFileAttributesW(p.c_str(), attrs);
    SHChangeNotify(SHCNE_UPDATEITEM, SHCNF_PATHW, p.c_str(), nullptr);
}


// ---- (#3742) 系统缩略图占位图标自愈 ----
// Explorer 把缩略图提供者返回的位图缓存进 thumbcache 后不再询问该文件；历史上 miss 时
// 返回过 fcc 图标占位，生成失败的文件就永久停在图标。检测法：只读系统缓存
// (WTS_INCACHEONLY) 取出 Explorer 实际缓存的位图，与本程序图标做感知哈希比对；
// 是占位则触碰源文件产生真实写事件令缓存条目失效，Explorer 下次显示重新向提供者取图。
// 更新后缓存条目即消失（检测为"无条目"），因此不会反复重复更新。

// COM 初始化: 本线程自己成功初始化(S_OK/S_FALSE)才需要配对 CoUninitialize；
// RPC_E_CHANGED_MODE(线程已按其它模式初始化)直接使用、不配对。返回 true=已就绪。
static bool thumbProbeInitCom(bool* ownUninit) {
    *ownUninit = false;
    HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    if (SUCCEEDED(hr)) {
        *ownUninit = true;
        return true;
    }
    return hr == RPC_E_CHANGED_MODE;
}

// 16x16 均值哈希：位图居中裁方后灰度均值阈值
static uint32_t thumbProbeAHash(HBITMAP hb) {
    BITMAP bm{};
    if (!hb || !GetObjectW(hb, sizeof(bm), &bm) || bm.bmWidth <= 0 || bm.bmHeight <= 0)
        return 0;
    int side = (std::min)(bm.bmWidth, bm.bmHeight);
    int ox = (bm.bmWidth - side) / 2, oy = (bm.bmHeight - side) / 2;
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = side;
    bi.bmiHeader.biHeight = -side;  // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    std::vector<uint8_t> px((size_t)side * side * 4);
    HDC dc = GetDC(nullptr);
    // GetDIBits 的起始行按 bottom-up 计：top-down 请求时读取的是 [height-oy-side, height-oy) 行
    int startLine = bm.bmHeight - oy - side;
    int got = GetDIBits(dc, hb, startLine, side, px.data(), &bi, DIB_RGB_COLORS);
    ReleaseDC(nullptr, dc);
    if (got != side) return 0;
    (void)ox;
    double cell = double(side) / 16.0;
    double lum[256];
    for (int cy = 0; cy < 16; cy++) {
        for (int cx = 0; cx < 16; cx++) {
            double acc = 0;
            int cnt = 0;
            int x0 = (int)(cx * cell), x1 = (int)((cx + 1) * cell);
            int y0 = (int)(cy * cell), y1 = (int)((cy + 1) * cell);
            if (x1 <= x0) x1 = x0 + 1;
            if (y1 <= y0) y1 = y0 + 1;
            for (int y = y0; y < y1; y++)
                for (int x = x0; x < x1; x++) {
                    const uint8_t* p = px.data() + ((size_t)y * side + x) * 4;
                    acc += 0.299 * p[2] + 0.587 * p[1] + 0.114 * p[0];
                    cnt++;
                }
            lum[cy * 16 + cx] = cnt ? acc / cnt : 0;
        }
    }
    double mean = 0;
    for (double v : lum) mean += v;
    mean /= 256.0;
    uint32_t h = 0;
    for (int i = 0; i < 256; i++)
        if (lum[i] > mean) h |= 1u << i;
    return h;
}

static uint32_t thumbProbeIconHash(int cx) {
    static std::mutex mu;
    static int cachedCx = 0;
    static uint32_t cached = 0;
    std::lock_guard<std::mutex> lk(mu);
    if (cachedCx == cx && cached) return cached;
    wchar_t exe[MAX_PATH * 2]{};
    GetModuleFileNameW(nullptr, exe, (DWORD)(sizeof(exe) / sizeof(exe[0])));
    HICON large = nullptr;
    uint32_t h = 0;
    BITMAPINFOHEADER bih{};
    bih.biSize = sizeof(bih);
    bih.biWidth = cx;
    bih.biHeight = -cx;
    bih.biPlanes = 1;
    bih.biBitCount = 32;
    bih.biCompression = BI_RGB;
    void* bits = nullptr;
    HDC dc = GetDC(nullptr);
    HBITMAP dib = CreateDIBSection(dc, (BITMAPINFO*)&bih, DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, dc);
    if (dib && ExtractIconExW(exe, 0, &large, nullptr, 1) && large) {
        memset(bits, 0xFF, (size_t)cx * cx * 4);  // 与 Shell 扩展占位同款：纯白底
        HDC mdc = CreateCompatibleDC(nullptr);
        HGDIOBJ old = SelectObject(mdc, dib);
        DrawIconEx(mdc, 0, 0, large, cx, cx, 0, nullptr, DI_NORMAL);
        SelectObject(mdc, old);
        DeleteDC(mdc);
        h = thumbProbeAHash(dib);
    }
    if (large) DestroyIcon(large);
    if (dib) DeleteObject(dib);
    cachedCx = cx;
    cached = h;
    return h;
}

bool shellThumbIsPlaceholder(const std::string& pathUtf8) {
    if (pathUtf8.empty()) return false;
    bool ownCom = false;
    if (!thumbProbeInitCom(&ownCom)) return false;
    bool result = false;
    IShellItem* item = nullptr;
    IThumbnailCache* tc = nullptr;
    ISharedBitmap* sb = nullptr;
    if (SUCCEEDED(SHCreateItemFromParsingName(fcc::utf8ToPath(pathUtf8).c_str(), nullptr,
                                              IID_PPV_ARGS(&item))) &&
        SUCCEEDED(CoCreateInstance(CLSID_LocalThumbnailCache, nullptr, CLSCTX_INPROC_SERVER,
                                   IID_PPV_ARGS(&tc)))) {
        WTS_CACHEFLAGS fl = WTS_DEFAULT;
        WTS_THUMBNAILID tid{};
        if (SUCCEEDED(tc->GetThumbnail(item, 256, WTS_INCACHEONLY | WTS_SCALETOREQUESTEDSIZE,
                                       &sb, &fl, &tid)) && sb) {
            HBITMAP hb = nullptr;
            if (SUCCEEDED(sb->Detach(&hb)) && hb) {
                BITMAP bm{};
                int cx = (GetObjectW(hb, sizeof(bm), &bm) && bm.bmWidth > 0)
                             ? bm.bmWidth : 256;
                uint32_t a = thumbProbeAHash(hb), b = thumbProbeIconHash(cx);
                uint32_t diff = a ^ b;
                int dist = 0;
                for (; diff; diff &= diff - 1) dist++;
                result = a && b && dist <= 16;
            }
            if (hb) DeleteObject(hb);
        }
    }
    if (sb) sb->Release();
    if (tc) tc->Release();
    if (item) item->Release();
    if (ownCom) CoUninitialize();
    return result;
}

void refreshShellThumbIfPlaceholder(const std::string& srcPathUtf8, const char* cachePathUtf8) {
    if (srcPathUtf8.empty()) return;
    if (!shellThumbIsPlaceholder(srcPathUtf8)) return;
    touchSourceFile(srcPathUtf8);  // 真实写事件 → 缓存条目失效
    if (cachePathUtf8 && cachePathUtf8[0])
        stampCacheNotOlderThan(srcPathUtf8, cachePathUtf8);
}

// (#17388) 目录级检测/更新完全异步: 单一后台线程 + 最低优先级 + 空闲节流, 不占主界面线程。
static std::mutex s_shellThumbMu;
static std::condition_variable s_shellThumbCV;
static std::deque<std::string> s_shellThumbDirs;
static bool s_shellThumbStop = false;
static std::thread s_shellThumbThread;

static void shellThumbWorker() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_IDLE);
    SetThreadPriorityBoost(GetCurrentThread(), TRUE);  // 禁止优先级提升, 始终让路
    for (;;) {
        std::string dir;
        {
            std::unique_lock<std::mutex> lk(s_shellThumbMu);
            s_shellThumbCV.wait(lk, [] { return s_shellThumbStop || !s_shellThumbDirs.empty(); });
            if (s_shellThumbStop && s_shellThumbDirs.empty()) return;
            dir = std::move(s_shellThumbDirs.front());
            s_shellThumbDirs.pop_front();
        }
        std::error_code ec;
        for (fs::directory_iterator it(fcc::utf8ToPath(dir), ec), end; !ec && it != end;
             it.increment(ec)) {
            {
                std::lock_guard<std::mutex> lk(s_shellThumbMu);
                if (s_shellThumbStop) break;
            }
            if (!it->is_regular_file(ec)) continue;
            // 仅处理本程序注册了缩略图提供者的文件类型（Explorer 才会缓存我们的占位）
            if (!ImageList::isVideoFile(it->path()) && !ImageList::isImageFile(it->path()) &&
                !ImageList::isMusicFile(it->path()) && !ImageList::isFbxFile(it->path()))
                continue;
            std::string src = fcc::pathToUtf8(it->path());
            std::string cacheDir, jpg;
            cachePathsFor(src, cacheDir, jpg);
            // 占位条目存于 Explorer thumbcache，与 .fcc_cache 是否存在无关：
            // 无缓存时 touch 后 Explorer 询问 → 扩展 miss 派生 gen-thumb → 生成后再通知重取。
            refreshShellThumbIfPlaceholder(src, jpg.c_str());
            Sleep(15);  // 节流: 每文件间让出时间片, 不与显示/解码争用 CPU 与磁盘
        }
    }
}

void refreshShellThumbsInDir(const std::string& dirUtf8) {
    if (dirUtf8.empty()) return;
    std::string key = dirUtf8;
    for (auto& c : key) c = (c >= 'A' && c <= 'Z') ? char(c - 'A' + 'a') : c;
    std::lock_guard<std::mutex> lk(s_shellThumbMu);
    static std::set<std::string> done;  // 每目录每进程一次
    if (!done.insert(key).second) return;
    s_shellThumbDirs.push_back(dirUtf8);
    if (!s_shellThumbThread.joinable()) s_shellThumbThread = std::thread(shellThumbWorker);
    else s_shellThumbCV.notify_all();
}

void stopShellThumbWorker() {
    {
        std::lock_guard<std::mutex> lk(s_shellThumbMu);
        s_shellThumbStop = true;
    }
    s_shellThumbCV.notify_all();
    if (s_shellThumbThread.joinable()) s_shellThumbThread.join();
}




// (#13677) 失效磁盘缩略图缓存：源目录 .fcc_cache 与 %TEMP% 回退处的 jpg/avif 全删
void invalidateThumbFile(const std::string& pathUtf8) {
    if (pathUtf8.empty()) return;
    std::string cacheDir, jpgPath;
    cachePathsFor(pathUtf8, cacheDir, jpgPath);

    std::string avifPath = jpgPath;
    size_t dot = avifPath.find_last_of('.');
    if (dot != std::string::npos) avifPath = avifPath.substr(0, dot) + ".avif";

    std::error_code ec;
    fs::remove(fcc::utf8ToPath(jpgPath), ec);
    fs::remove(fcc::utf8ToPath(avifPath), ec);

    // 无写权限源目录时 gen 侧写在 %TEMP%\.fcc_cache（同名的 jpg/avif）
    wchar_t td[MAX_PATH] = {};
    if (GetTempPathW(MAX_PATH, td)) {
        fs::path tmpDir = fs::path(td) / L".fcc_cache";
        fs::remove(tmpDir / fcc::utf8ToPath(jpgPath).filename(), ec);
        fs::remove(tmpDir / fcc::utf8ToPath(avifPath).filename(), ec);
    }
    // (#13686) 缓存删除后触碰源文件 → Explorer 失效旧位图并重新向 provider 取图
    touchSourceFile(pathUtf8);
}

// (#13677) 现成 RGBA 像素直写缩略图缓存（应用内 GPU 合成帧采集：滤镜/调色/粒子/线框）
bool writeThumbCache(const std::string& pathUtf8, const uint8_t* rgba, int w, int h) {
    if (pathUtf8.empty() || !rgba || w <= 0 || h <= 0) return false;
    std::string cacheDir, jpgPath;
    cachePathsFor(pathUtf8, cacheDir, jpgPath);
    recordPathIndexUtf8(pathUtf8);

    fccEnsureHiddenDir(fcc::utf8ToPath(cacheDir));
    if (writeJpgCache(jpgPath, rgba, w, h)) {
        dbgPrint("[gen-thumb] GPU 缩略图写入 %s (%dx%d)\n", jpgPath.c_str(), w, h);
        touchSourceFile(pathUtf8);   // (#13686) 特效/旋转持久化后系统缩略图立即失效重取
        stampCacheNotOlderThan(pathUtf8, jpgPath);   // (#13686) GPU 采集缓存代际 ≥ 源 → 读取侧命中
        return true;
    }
    wchar_t td[MAX_PATH] = {};
    if (GetTempPathW(MAX_PATH, td)) {
        fs::path fbDir = fs::path(td) / L".fcc_cache";
        fccEnsureHiddenDir(fbDir);
        std::string fbPath = fcc::pathToUtf8(fbDir) + "\\" +
                             fcc::pathToUtf8(fcc::utf8ToPath(jpgPath).filename());
        if (writeJpgCache(fbPath, rgba, w, h)) {
            dbgPrint("[gen-thumb] GPU 缩略图 src dir unwritable → %s (%dx%d)\n",
                     fbPath.c_str(), w, h);
            touchSourceFile(pathUtf8);   // (#13686) 同上：真实写事件令系统缩略图失效
            stampCacheNotOlderThan(pathUtf8, fbPath);   // (#13686) %TEMP% 回退缓存同样抬代际
            return true;
        }
    }
    dbgPrint("[gen-thumb] GPU 缩略图写入失败: %s\n", jpgPath.c_str());
    return false;
}

}  // namespace thumbgen
