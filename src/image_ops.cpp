// ============================================================================
// fcc — 图像显示操作实现
// ============================================================================
#include "crt_safe.h"
#include "image_ops.h"
#include "viewer.h"
#include "viewer_access.h"  // (#3742) vacc::isVideo/isMusic 分域访问器
#include <cstdio>
#include "config.h"
#include "settings_ui.h"
#include "curve.h"
#include "image_bgm.h" // 背景音乐播放/停止(切图触发)
#include "texture_cache.h"
#include "preloader.h"
#include "media_api.h"
#include "image_list.h"
#include "cursor_player.h"
#include "renderer.h"   // releaseVideoDisplayTexture
#include "log.h"
#include "platform_time.h"
#include "plugins/plugin_host.h"
#include "thumb_gen_cli.h"  // (#3742) thumbgen::refreshShellThumbsInDir
#include "i18n.h"
#include "photo_editor/editor.h"
#include "photo_editor/editor_ui.h"  // (#15445) editorMetaPanelFocused: Ctrl+F 让路判定
#include "fcp_format.h"   // loadFcpMetadataItems 音频元数据自动播放
#include "fcp_crypto.h"       // (#3038) 加密.fcc查看gate(needsPassword)
#include "fcp_password_ui.h"  // (#3038) 打开加密文件弹共享密码模态框
#include "fcp_anim_player.h"  // fcp动画播放控制(空格同步暂停动画+音频)
#include "svg_anim.h"         // (#3085 F11) 矢量帧动画统一链时钟登记(切图清除)
#include "webm_player.h"      // (#2567) AV1无音轨webm启动先行预热
#include "desktop_wallpaper.h" // desktopWallpaperIsActive(隐藏互斥场景)

extern "C" uint32_t dx11CreateTexture(const uint8_t* rgba, int w, int h);
extern "C" void dx11DestroyTexture(uint32_t);
#include "dx11_ripples.h"
#include "dx11_context.h"   // dx11HoldFrameInvalidate (#2559 切模型作废hold帧)
#include "warp_boot.h"    // (#2345) WARP先行期交互注入(consumeInteraction)

#include "platform_win32.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>
#endif

#include <algorithm>
#include <chrono>
#include <thread>
#include <cmath>
#include <filesystem>
#include <fstream>    // fcp音频临时文件写入
#include <vector>

namespace fs = std::filesystem;

// 在 main 模块中声明的全局变量
extern render::Backend* g_backend;

static double getTimeNow() { return platformGetTime(); }

// 最近一次方向键/滚轮导航方向，用于优先预读下一文件
static int s_lastNavDir = 1;

static bool isMediaPath(const fs::path& p) {
    if (ImageList::isVideoFile(p) || ImageList::isMusicFile(p)) return true;
    return false;
}

// ============================================================================
// fcp音频元数据自动播放 — 看图模式/编辑器预览模式共用
// 流程: loadFcpMetadataItems(零像素解码) → 首个audio条目字节 →
//       提取到临时文件(扩展名按条目名推断, mpv按内容识别亦可) → media播放
// ============================================================================
static std::string s_fcpAudioTmpPath;   // 当前fcp音频临时文件(切换时清理)

// 音频条目名→临时文件扩展名(未知给.mp3, mpv按内容嗅探不依赖扩展名)
static std::string fcpAudioTempExt(const std::string& name) {
    static const char* kAudioExts[] = {
        ".mp3", ".flac", ".wav", ".ogg", ".oga", ".m4a", ".aac", ".opus",
        ".wma", ".ape", ".mka", ".aiff", ".aif", ".amr", ".mid", ".midi",
        ".ac3", ".dts", ".alac", ".caf", ".cue"
    };
    auto dot = name.find_last_of('.');
    if (dot != std::string::npos) {
        std::string ext = name.substr(dot);
        for (auto& c : ext) c = (char)tolower((unsigned char)c);
        for (const char* e : kAudioExts)
            if (ext == e) return ext;
    }
    return ".mp3";   // mpv内容嗅探兜底
}

// 停止fcp音频并清理临时文件(切图/退出预览时调用)
static void stopFcpAudioPlayback() {
    if (g_viewer.fcpAudioActive && media::available()) {
        media::stop();
        LOGD("[fcp音频] 已停止\n");
    }
    g_viewer.fcpAudioActive = false;
    g_viewer.fcpAudioPausedByUser = false;
    g_viewer.fcpAudioPendingPath.clear();   // 挂起重试一并取消
    if (!s_fcpAudioTmpPath.empty()) {
        std::error_code ec;
        fs::remove(fs::u8path(s_fcpAudioTmpPath), ec);
        s_fcpAudioTmpPath.clear();
    }
}

// 公共导出: image_ops.h
void imageOpsStopFcpAudio() { stopFcpAudioPlayback(); }

// 空格键暂停/恢复内置动画(GIF/WebP/ANI看图模式; 无媒体管线)
// 返回true=已处理(调用方不再触发视频togglePause)
bool imageOpsToggleAnimPause() {
    auto& v = g_viewer;
    if (editor::isEditorActive()) return false;   // 编辑器预览fcp走fcpAudio路径
    if (v.gifPlayer.isLoaded() && v.gifPlayer.isAnimated()) {
        v.gifPlayer.setPaused(!v.gifPlayer.isPaused());
        v.needsUpdate = true;
        return true;
    }
    if (v.webpPlayer.isLoaded() && v.webpPlayer.isAnimated()) {
        v.webpPlayer.setPaused(!v.webpPlayer.isPaused());
        v.needsUpdate = true;
        return true;
    }
    if (v.cursorPlayer.isLoaded() && v.cursorPlayer.isAnimated()) {
        v.cursorPlayer.setPaused(!v.cursorPlayer.isPaused());
        v.needsUpdate = true;
        return true;
    }
    // FBX 骨骼动画（自动旋转不受影响, 仅暂停动画时间）
    if (v.fbxPlayer.isLoaded() && v.fbxPlayer.isAnimated()) {
        v.fbxPlayer.setPaused(!v.fbxPlayer.isPaused());
        v.needsUpdate = true;
        return true;
    }
    // (#3085 F11) .fcc 矢量帧动画统一链(位图播放器被旁路): 空格暂停/恢复文档时钟
    // (与面板 Kind=VecFrame 同一状态源)
    if (svganim::hasFrameAnim()) {
        svganim::setPaused(!svganim::paused());
        v.needsUpdate = true;
        return true;
    }
    return false;
}

// 公共导出: 空格键暂停/恢复fcp音频(返回true=已处理, 调用方不再触发视频togglePause)
// 动画fcp — 空格同时暂停/恢复动画(fcpPlayer看图模式或编辑器预览播放器)
bool imageOpsToggleFcpAudioPause() {
    if (!g_viewer.fcpAudioActive || !media::available()) {
        // 无音频但有动画: 空格仍可暂停/恢复动画(动画优先于视频语义)
        if (g_viewer.fcpAudioAnimMode) {
            FcpAnimPlayer* anim = editor::isEditorActive()
                ? editor::editorPreviewPlayer()
                : ((g_viewer.fcpPlayer.isLoaded() && g_viewer.fcpPlayer.isAnimated())
                    ? &g_viewer.fcpPlayer : nullptr);
            if (anim) {
                anim->setPaused(!anim->isPaused());
                g_viewer.needsUpdate = true;
                return true;
            }
        }
        return false;
    }
    media::togglePause();
    g_viewer.fcpAudioPausedByUser = media::isPaused();
    if (g_viewer.fcpAudioAnimMode) {
        // 动画fcp: 动画同步暂停/恢复(与音频一致)
        FcpAnimPlayer* anim = editor::isEditorActive()
            ? editor::editorPreviewPlayer()
            : ((g_viewer.fcpPlayer.isLoaded() && g_viewer.fcpPlayer.isAnimated())
                ? &g_viewer.fcpPlayer : nullptr);
        if (anim) {
            anim->setPaused(media::isPaused());
            g_viewer.needsUpdate = true;
        }
    }
    return true;
}

// 尝试自动播放fcp内嵌音频元数据(看图模式/预览模式显示fcp后调用)
// mpv插件异步加载中 → 挂到fcpAudioPendingPath由主循环每帧重试(imageOpsPollFcpAudio)
// 返回true=已触发播放或已挂起待重试
// 按fcp动画状态置fcpAudioAnimMode — 动画→视频面板控制, 非动画→音乐面板控制
static bool tryAutoPlayFcpAudio(const std::string& fcpPath) {
    if (fcpPath.empty()) return false;
    // (#3002) 逐页条目 source 含 "#pN": 音频元数据是文档级条目, 按物理路径读取
    std::string docPath;
    int page = -1;
    splitSourcePageKey(fcpPath, docPath, page);
    std::string ext = docPath;
    auto dot = ext.find_last_of('.');
    if (dot == std::string::npos) return false;
    ext = ext.substr(dot);
    for (auto& c : ext) c = (char)tolower((unsigned char)c);
    if (ext != ".fcc") return false;
    // 判定fcp动画模式 — 必须与isAnimatedFile一致(检查<image fcc_anim="1">)
    // 仅检查layer级fcc_anim_frame不够: 单帧静态图也可能带该属性(如bf.fcc),
    // 导致fcpAudioAnimMode误置true→文件级audio被跳过且帧音频永不触发(播放器未启动)
    g_viewer.fcpAudioAnimMode = FcpAnimPlayer::isAnimatedFile(docPath);
    // 零像素解码读取元数据条目(先查有无audio, mpv未就绪也可先判定)
    // 动画fcp不自动播文件级audio — 帧级audio由播放器帧切换触发
    // (imageOpsPlayFrameAudio), 文件级也播会和帧音频双轨冲突; 但fcpAudioAnimMode
    // 已置位(面板分发依赖), 视频面板对帧音频管线照常可控
    std::vector<fcp::FcpMetadataItem> items;
    if (!fcp::loadFcpMetadataItems(docPath, items)) return false;
    const fcp::FcpMetadataItem* audio = nullptr;
    for (auto& it : items) if (it.isAudio()) { audio = &it; break; }
    if (!audio || audio->data.empty()) return false;
    if (g_viewer.fcpAudioAnimMode) {
        // 仅当存在帧级audio时才跳过文件级audio(避免双轨冲突);
        // 纯文件级音频的动画fcp(无帧级audio)仍需播放背景音轨
        bool hasFrameAudio = false;
        for (auto& it : items) {
            if (it.isFrameLevel() && it.isAudio()) { hasFrameAudio = true; break; }
        }
        if (hasFrameAudio) return false;   // 有帧级音频 → 帧切换路径接管,跳过文件级
    }

    // videoReady(funcs+handle均已发布) — mpvAvailable 在加载竞态窗口内
    // (funcs已设/handle未设)为true, 此时 media::init 静默失败且音频丢失
    if (!plugins().videoReady()) {
        // mpv仍在异步加载(首图秒开时常见) → 挂起待重试(不阻塞不放弃)
        if (plugins().mpvFailed()) return false;     // 确认加载失败: 放弃
        g_viewer.fcpAudioPendingPath = fcpPath;      // 就绪后由poll重试
        LOGD("[fcp音频] mpv加载中, 自动播放挂起: %s\n", fcpPath.c_str());
        return true;
    }

    // 提取到临时文件(%TEMP%\fcc_fcp_audio_时间戳.ext)
    // mpv load_file需要真实路径; 音频字节写入临时文件后播放
    stopFcpAudioPlayback();  // 清理上一个
    const char* tmpDir = fcc::envGet("TEMP");
    if (!tmpDir || !*tmpDir) tmpDir = ".";
    s_fcpAudioTmpPath = std::string(tmpDir) + "/fcc_fcp_audio_" +
                        std::to_string((long long)platformGetTime() * 1000) +
                        fcpAudioTempExt(audio->name);
    {
        std::ofstream f(fs::u8path(s_fcpAudioTmpPath), std::ios::binary | std::ios::trunc);
        if (!f) { s_fcpAudioTmpPath.clear(); return false; }
        f.write((const char*)audio->data.data(), audio->data.size());
        f.flush();
        if (!f.good()) {
            f.close();
            std::error_code ec;
            fs::remove(fs::u8path(s_fcpAudioTmpPath), ec);
            s_fcpAudioTmpPath.clear();
            return false;
        }
    }

    // 初始化媒体管线(与视频/音乐播放共用; 已初始化则跳过)
    if (!g_viewer.mediaInitialized) {
        if (!media::init(true)) return false;
        media::setVolume(g_viewer.videoVolume);
        g_viewer.mediaInitialized = true;
    }
    // 播放(自动播放, 循环: fcp是图片, 音频循环播与图片常驻语义一致)
    if (!media::loadFile(s_fcpAudioTmpPath, 0.0, false)) {
        std::error_code ec;
        fs::remove(fs::u8path(s_fcpAudioTmpPath), ec);
        s_fcpAudioTmpPath.clear();
        return false;
    }
    media::setLoop(true);
    g_viewer.fcpAudioActive = true;       // 看图模式空格键可暂停/恢复
    g_viewer.fcpAudioPausedByUser = false;
    LOGI("[fcp音频] 自动播放: %s (%zu字节)\n",
             audio->name.c_str(), audio->data.size());
    return true;
}

// 主循环每帧调用: mpv就绪后重试挂起的fcp音频自动播放
void imageOpsPollFcpAudio() {
    if (g_viewer.fcpAudioPendingPath.empty()) return;
    // 用 videoReady(funcs+handle均已发布) 判断, 避免加载竞态窗口内
    // media::init 静默失败(pending已清空则音频丢失)
    if (!plugins().videoReady()) return;   // 还没就绪
    std::string path = g_viewer.fcpAudioPendingPath;
    g_viewer.fcpAudioPendingPath.clear();
    // 挂起期间用户可能已切到别的文件 → 只对当前源重试
    if (path == g_viewer.currentSource || editor::editorIsPreviewMode())
        tryAutoPlayFcpAudio(path);
}

// 公共导出: image_ops.h
bool imageOpsTryAutoPlayFcpAudio(const std::string& fcpPath) {
    return tryAutoPlayFcpAudio(fcpPath);
}

// 播放帧级音频条目(动画帧切换时的换曲) — 字节→临时文件→media播放
// 与文件级tryAutoPlayFcpAudio的差异: 不再读fcp(条目已由播放器从时间轴取出),
// 循环关闭(帧音频按帧时长播, 下一帧再触发新曲)
bool imageOpsPlayFrameAudio(const fcp::FcpMetadataItem& audio) {
    if (!audio.isAudio() || audio.data.empty()) return false;
    // videoReady 替代 mpvAvailable — 避免加载竞态窗口内 media::init 静默失败
    if (!plugins().videoReady()) return false;
    if (!g_viewer.mediaInitialized) {
        if (!media::init(true)) return false;
        media::setVolume(g_viewer.videoVolume);
        g_viewer.mediaInitialized = true;
    }
    stopFcpAudioPlayback();
    const char* tmpDir = fcc::envGet("TEMP");
    if (!tmpDir || !*tmpDir) tmpDir = ".";
    s_fcpAudioTmpPath = std::string(tmpDir) + "/fcc_fcp_audio_" +
                        std::to_string((long long)platformGetTime() * 1000) +
                        fcpAudioTempExt(audio.name);
    {
        std::ofstream f(fs::u8path(s_fcpAudioTmpPath), std::ios::binary | std::ios::trunc);
        if (!f) { s_fcpAudioTmpPath.clear(); return false; }
        f.write((const char*)audio.data.data(), audio.data.size());
        f.flush();
        if (!f.good()) {
            f.close();
            std::error_code ec;
            fs::remove(fs::u8path(s_fcpAudioTmpPath), ec);
            s_fcpAudioTmpPath.clear();
            return false;
        }
    }
    if (!media::loadFile(s_fcpAudioTmpPath, 0.0, false)) {
        std::error_code ec;
        fs::remove(fs::u8path(s_fcpAudioTmpPath), ec);
        s_fcpAudioTmpPath.clear();
        return false;
    }
    media::setLoop(false);   // 帧音频不循环: 帧时长结束由下一帧条目接替
    g_viewer.fcpAudioActive = true;
    g_viewer.fcpAudioPausedByUser = false;
    g_viewer.fcpAudioAnimMode = true;   // 帧音频=动画fcp → 视频面板控制
    LOGI("[fcp音频] 帧音频播放: %s (%zu字节)\n",
             audio.name.c_str(), audio.data.size());
    return true;
}

// (#2608) 进程首个视频 pending 尚未冷加载完成 — 冷启动期禁止把 pending 主
// 文件喂给预读池(prefetchNeighborMedia/tryCompletePendingVideo 共用): 预读槽
// 装载+promote 实测比 active 槽直装慢 ~850ms; 冷加载完成后置 false(见
// tryCompletePendingVideo 冷加载成功分支), 之后切换恢复预读+promote 机制。
static bool s_pendingFirst = true;
// (#3494) 启动期(预热 gate 放行前)主线程已对首个视频直接装载起播(earlyPromoteBootVideo):
// 预热线程见此标志静默让位(其 paused 装载会覆盖已播放的活跃槽), showImage 媒体段对
// 同文件跳过保存位置/暂停/promote(视频已在播, 再走切换流程=暂停+续播跳帧)。
static std::atomic<bool> s_bootEarlyLoaded{false};

static void prefetchNeighborMedia(int preferDir) {
    auto& v = g_viewer;
    if (!v.mediaInitialized || !media::available() || v.images.empty()) return;
    // (#2608) 冷启动期不预读邻居 — 主文件正走 active 槽冷加载; 此刻邻居
    // 装载若在 active 受理(currentPath 预写)前做 nullAo 决策会保真AO开
    // wasapi → 与主文件双开争用饿死播放时钟(实测画面冻结秒级)。主文件
    // 冷加载完成后由 tryCompletePendingVideo 主动补一次(那时 active 已
    // 受理 → 邻居钉 null 无争用)。
    if (s_pendingFirst) return;
    const int n = (int)v.images.size();
    if (n <= 1) return;
    const int cur = v.images.currentIndex();

    auto enqueue = [&](const std::string& path, const fs::path& fspath) {
        if (path.empty()) return;
        if (!isMediaPath(fspath)) return;
        double startTime = -1.0;
        if (!ImageList::isMusicFile(fspath)) {
            auto it = v.videoPositions.find(path);
            if (it != v.videoPositions.end())
                startTime = it->second;
        }
        media::prefetch(path, startTime);
    };

    // 焦点集合 = {current, current±1}：prefetchDoSync 完成时据此丢弃
    // 已不再相关的过时 load（胶片条远跳前正在加载的远处文件）。
    // 必须在 prefetchFocus 之前算好，因为 prefetchFocus 内部会 enqueue
    // 这些路径——而 enqueue 又必须发生在焦点更新之后，否则刚 enqueue
    // 的请求里命中不到「焦点内」也不会被错丢。
    constexpr int kNear = 1;
    const int dir0 = preferDir >= 0 ? 1 : -1;
    std::vector<std::string> focus;
    focus.reserve(2 * kNear + 2);
    focus.push_back(v.images.source(cur));
    for (int step = 1; step <= kNear && step < n; ++step) {
        const int iBack = ((cur - dir0 * step) % n + n) % n;
        const int iFwd = ((cur + dir0 * step) % n + n) % n;
        focus.push_back(v.images.source(iBack));
        if (iFwd != iBack && iFwd != cur)
            focus.push_back(v.images.source(iFwd));
    }
    // showImage 在 promote 失败时已 prefetch 当前；软清队列会把它丢掉，这里以最高优先补回
    if (v.pendingVideoInit && !v.pendingVideoPath.empty()) {
        const int pidx = v.images.currentIndex();
        if (pidx >= 0 && pidx < n && v.images.source(pidx) == v.pendingVideoPath)
            focus.push_back(v.pendingVideoPath);
    }

    // 原子地：清队列 + 更新焦点集合。这一步必须在 enqueue 之前完成，
    // 保证 worker 处理新请求时焦点集合已是最新。
    media::prefetchFocus(focus);

    // push_front：后入队优先级更高。先背向、再导航方向，最后 pending 当前。
    for (int step = 1; step <= kNear && step < n; ++step) {
        const int iBack = ((cur - dir0 * step) % n + n) % n;
        const int iFwd = ((cur + dir0 * step) % n + n) % n;
        if (iBack != cur)
            enqueue(v.images.source(iBack), v.images.entry(iBack).path);
        if (iFwd != cur && iFwd != iBack)
            enqueue(v.images.source(iFwd), v.images.entry(iFwd).path);
    }
    if (v.pendingVideoInit && !v.pendingVideoPath.empty() && !s_pendingFirst) {
        const int pidx = v.images.currentIndex();
        if (pidx >= 0 && pidx < n && v.images.source(pidx) == v.pendingVideoPath)
            enqueue(v.pendingVideoPath, v.images.entry(pidx).path);
    }
}

void prefetchVideoNeighbors() {
    if (!vacc::isVideo() && !vacc::isMusic()) return;
    prefetchNeighborMedia(s_lastNavDir);
}

// ============================================================================
// 删除（延后到帧头，避免 Del 按键回调里同步 stop/删文件撞 mpv）
// ============================================================================
void requestDeleteCurrentFile() {
    auto& v = g_viewer;
    if (v.images.empty()) return;
    std::string path = v.images.source(v.images.currentIndex());
    if (path.empty()) return;
    // 内置图片(embedded://虚拟路径)非磁盘文件, 不可移入回收站
    // (右键菜单已置灰, 此处防御Del键等其余入口)
    if (path.rfind("embedded://", 0) == 0) return;
    // 重复按 Del：保留首次排队路径
    if (v.pendingDeletePath.empty())
        v.pendingDeletePath = std::move(path);
}

void processPendingDelete() {
    auto& v = g_viewer;
    if (v.pendingDeletePath.empty()) return;
    std::string path = std::move(v.pendingDeletePath);
    v.pendingDeletePath.clear();

    int idx = -1;
    for (int i = 0; i < (int)v.images.size(); ++i) {
        if (v.images.source(i) == path) {
            idx = i;
            break;
        }
    }
    if (idx < 0) return;

    const fs::path& fspath = v.images.entry(idx).path;
    bool isGif = false;
    {
        std::string ext = fspath.extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
        isGif = (ext == ".gif");
    }
    if (ImageList::isVideoFile(fspath) || ImageList::isMusicFile(fspath) || isGif)
        media::releasePath(path);

#ifdef _WIN32
    // 等 mpv 放句柄；与 cb_delete_file 一致
    Sleep(50);
    int wlen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    if (wlen <= 0) {
        v.showToast(_("删除失败"), 3.0);
        return;
    }
    std::wstring wpath(wlen, 0);
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wpath.data(), wlen);
    wpath.push_back(L'\0');
    SHFILEOPSTRUCTW fos = {};
    fos.hwnd = nullptr;
    fos.wFunc = FO_DELETE;
    fos.pFrom = wpath.c_str();
    fos.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI;
    int result = SHFileOperationW(&fos);
#else
    std::error_code ec;
    int result = fs::remove(utf8ToPath(path), ec) ? 0 : 1;
#endif
    if (result != 0) {
        v.showToast(_("删除失败"), 3.0);
        return;
    }
    // (#2746) 文件已删除 → 其图层起效缓存(原始像素+参数数值)失效(回收站还原后按新解码重登记)
    fcp::invalidateFcpLayerCache(path);

    std::string filename;
    {
        size_t slash = path.find_last_of("/\\");
        filename = (slash == std::string::npos) ? path : path.substr(slash + 1);
    }
    v.currentSource.clear();
    v.dimsLoaded = false;
    if (v.pendingVideoPath == path) {
        v.pendingVideoInit = false;
        v.pendingVideoPath.clear();
    }
    v.videoPositions.erase(path);

    int newIdx = v.images.removeAt(idx);
    if (v.images.empty()) {
        v.shouldExit = true;
    } else {
        v.deferredNavigateAbs.store(newIdx, std::memory_order_relaxed);
        // (#2893) filename动态 → 稳定身份键
        v.showToast(std::string(_("已删除: ")) + filename, 3.0,
                    kToastColDefault, "已删除");
    }
    v.needsUpdate = true;
}

// ============================================================================
// 文件操作（右键菜单"文件操作"二级菜单与快捷键共用入口）
// ============================================================================
// 当前文件路径(embedded://虚拟路径/空列表返回空)
static std::string currentFileOpPath() {
    auto& v = g_viewer;
    if (v.images.empty()) return std::string();
    std::string path = v.images.source(v.images.currentIndex());
    if (path.empty() || path.rfind("embedded://", 0) == 0) return std::string();
    return path;
}

void copyCurrentFileToClipboard() {
#ifdef _WIN32
    std::string path = currentFileOpPath();
    if (path.empty()) return;
    if (copyFileToClipboard(path))
        // (#2893) 文件名动态 → 稳定身份键
        g_viewer.showToast(std::string(_("已复制: ")) +
                               fcc::wideToUtf8(utf8ToPath(path).filename().wstring()),
                           3.0, kToastColDefault, "已复制");
#endif
}

void cutCurrentFileToClipboard() {
#ifdef _WIN32
    std::string path = currentFileOpPath();
    if (path.empty()) return;
    if (cutFileToClipboard(path))
        // (#2893) 文件名动态 → 稳定身份键
        g_viewer.showToast(std::string(_("已剪切: ")) +
                               fcc::wideToUtf8(utf8ToPath(path).filename().wstring()),
                           3.0, kToastColDefault, "已剪切");
#endif
}

void copyCurrentFilePathToClipboard() {
#ifdef _WIN32
    std::string path = currentFileOpPath();
    if (path.empty()) return;
    if (copyTextToClipboard(path))
        g_viewer.showToast(_("已复制路径"), 3.0);
#endif
}

void openCurrentFileLocation(bool force) {
#ifdef _WIN32
    // (#15445) Ctrl+F 热键在元数据文本编辑面板内归"查找": 面板持焦时抑制本动作
    // (菜单点击 force=true 不受抑制)。
    if (!force && editor::editorMetaPanelFocused()) return;
    std::string path = currentFileOpPath();
    if (path.empty()) return;
    std::wstring wpath = utf8ToPath(path).wstring();
    // /select 定位到文件并选中(与资源管理器"打开文件位置"一致)
    std::wstring args = L"/select,\"" + wpath + L"\"";
    HINSTANCE h = ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(),
                                nullptr, SW_SHOWNORMAL);
    if (reinterpret_cast<INT_PTR>(h) <= 32)
        g_viewer.showToast(_("打开文件位置失败"), 3.0);
#endif
}

// .fcc_cache sidecar/thumbnail 改名迁移: {old}[.fcc.json|.fcc.history.json|.jpg|.avif]
// 与音乐封面键 {old}#{tag}[...|...]; 磁盘文件存在才改, 目标已存在跳过
static void renameCacheSidecars(const fs::path& oldPath, const fs::path& newPath) {
    std::error_code ec;
    fs::path cacheDir = oldPath.parent_path() / ".fcc_cache";
    if (!fs::is_directory(cacheDir, ec)) return;
    std::string oldName = fcc::pathToUtf8(oldPath.filename());
    std::string newName = fcc::pathToUtf8(newPath.filename());
    auto isKnownSuffix = [](const std::string& s) {
        return s.empty() || s == ".fcc.json" || s == ".fcc.history.json" ||
               s == ".jpg" || s == ".avif";
    };
    // 先收集待改名对再执行(遍历中修改目录项可能跳项, Windows枚举句柄不失效)
    std::vector<std::pair<fs::path, fs::path>> renames;
    for (fs::directory_iterator it(cacheDir, ec), end; it != end && !ec; it.increment(ec)) {
        std::string name = fcc::pathToUtf8(it->path().filename());
        if (name.size() <= oldName.size() || name.compare(0, oldName.size(), oldName) != 0)
            continue;
        std::string rest = name.substr(oldName.size());
        // 主文件附属(以.开头)或内嵌封面键(以#开头)两类
        size_t cut = (rest[0] == '#') ? rest.find('.') : 0;
        std::string head = (rest[0] == '#') ? rest.substr(0, cut) : "";
        std::string tail = (rest[0] == '#') ? rest.substr(cut) : rest;
        if (!isKnownSuffix(tail)) continue;
        fs::path dst = cacheDir / utf8ToPath(newName + head + tail);
        if (!fs::exists(dst, ec))
            renames.push_back({it->path(), dst});
    }
    for (auto& [from, to] : renames)
        fs::rename(from, to, ec);
}

// 通用 map 键迁移(路径改名后保持每图记录: 旋转/VR模式/播放位置等)
template <typename MapT>
static void moveMapKey(MapT& m, const std::string& from, const std::string& to) {
    if (from == to) return;
    auto it = m.find(from);
    if (it == m.end()) return;
    auto val = std::move(it->second);
    m.erase(it);
    m[to] = std::move(val);
}

void processPendingRename() {
    auto& v = g_viewer;
    if (v.pendingRenamePath.empty() || v.pendingRenameStem.empty()) return;
    std::string stem = std::move(v.pendingRenameStem);
    v.pendingRenameStem.clear();
    std::string oldPathU8 = std::move(v.pendingRenamePath);
    v.pendingRenamePath.clear();

    // 非法文件名字符兜底校验(对话框已过滤)
    if (stem.empty() || stem == "." || stem == ".." ||
        stem.find_first_of("\\/:*?\"<>|") != std::string::npos) {
        v.showToast(_("文件名含非法字符"), 3.0);
        return;
    }

    int idx = v.images.indexOfPath(utf8ToPath(oldPathU8));
    if (idx < 0) {   // 对话框打开期间列表重排/文件被移除
        v.showToast(_("重命名失败"), 3.0);
        return;
    }
    fs::path oldPath = v.images.entry(idx).path;
    std::string ext = oldPath.extension().string();
    fs::path newPath = oldPath.parent_path() / utf8ToPath(stem + ext);

    std::error_code ec;
    if (fs::exists(newPath, ec)) {
        // 大小写改名(NTFS合法): exists大小写不敏感命中自身 → equivalent判同一文件放行
        std::error_code ecEq;
        if (!fs::equivalent(oldPath, newPath, ecEq) || ecEq) {
            v.showToast(_("文件已存在"), 3.0);
            return;
        }
    }

    std::string oldSrcU8 = fcc::pathToUtf8(oldPath);
    // 视频/音乐/GIF: mpv持句柄, 先释放(与删除流程一致)
    bool isGif = false;
    {
        std::string e = ext;
        std::transform(e.begin(), e.end(), e.begin(), ::tolower);
        isGif = (e == ".gif");
    }
    if (ImageList::isVideoFile(oldPath) || ImageList::isMusicFile(oldPath) || isGif)
        media::releasePath(oldSrcU8);
#ifdef _WIN32
    Sleep(50);   // 等 mpv 放句柄；与 processPendingDelete 一致
#endif

    fs::rename(oldPath, newPath, ec);
    if (ec) {
        v.showToast(_("重命名失败"), 3.0);
        return;
    }

    renameCacheSidecars(oldPath, newPath);

    v.images.renameAt(idx, newPath);
    std::string newSrcU8 = v.images.source(idx);

    // 每图内存记录键迁移(既有反斜杠原文键, 也有规范化斜杠键)
    auto normSlashes = [](std::string s) {
        for (auto& c : s) if (c == '\\') c = '/';
        return s;
    };
    std::string oldNorm = normSlashes(oldSrcU8), newNorm = normSlashes(newSrcU8);
    moveMapKey(v.imageRotations, oldSrcU8, newSrcU8);
    moveMapKey(v.imageRotations, oldNorm, newNorm);
    moveMapKey(v.videoPositions, oldSrcU8, newSrcU8);
    moveMapKey(v.videoPositions, oldNorm, newNorm);
    // overlay per-path 数据(线框/物理/封面/VR/翻转/粒子/天气/涟漪):
    // 磁盘 sidecar 已改名, 内存键同步迁移(双键形都迁, 不存在即no-op)
    moveMapKey(g_overlay.imageCurves, oldSrcU8, newSrcU8);
    moveMapKey(g_overlay.imageCurves, oldNorm, newNorm);
    moveMapKey(g_overlay.imagePhysics, oldSrcU8, newSrcU8);
    moveMapKey(g_overlay.imagePhysics, oldNorm, newNorm);
    moveMapKey(g_overlay.musicCoverLabels, oldSrcU8, newSrcU8);
    moveMapKey(g_overlay.musicCoverLabels, oldNorm, newNorm);
    moveMapKey(g_overlay.imageVrModes, oldSrcU8, newSrcU8);
    moveMapKey(g_overlay.imageVrModes, oldNorm, newNorm);
    moveMapKey(g_overlay.imageFlipH, oldSrcU8, newSrcU8);
    moveMapKey(g_overlay.imageFlipH, oldNorm, newNorm);
    moveMapKey(g_overlay.imageWeather, oldSrcU8, newSrcU8);
    moveMapKey(g_overlay.imageWeather, oldNorm, newNorm);
    {
        // 粒子/涟漪: GL线程读, 主线程写需持 g_imgPartMtx (递归锁)
        std::lock_guard<std::recursive_mutex> lk(g_imgPartMtx);
        moveMapKey(g_overlay.imageParticles, oldSrcU8, newSrcU8);
        moveMapKey(g_overlay.imageParticles, oldNorm, newNorm);
        moveMapKey(g_overlay.imageRipple, oldSrcU8, newSrcU8);
        moveMapKey(g_overlay.imageRipple, oldNorm, newNorm);
    }

    // overlay 当前键: 图片=路径原文; 音乐封面=路径+"#"+标签(前缀迁移)
    std::string& ci = g_overlay.currentImage;
    if (ci == oldSrcU8) ci = newSrcU8;
    else if (ci == oldNorm) ci = newNorm;
    else if (ci.rfind(oldSrcU8 + "#", 0) == 0) ci = newSrcU8 + ci.substr(oldSrcU8.size());
    else if (ci.rfind(oldNorm + "#", 0) == 0) ci = newNorm + ci.substr(oldNorm.size());

    // 触发从新路径重载(同删除流程: 清源→延迟导航到本索引)
    v.currentSource.clear();
    v.dimsLoaded = false;
    if (v.pendingVideoPath == oldSrcU8) {
        v.pendingVideoInit = false;
        v.pendingVideoPath.clear();
    }
    v.deferredNavigateAbs.store(idx, std::memory_order_relaxed);
    // (#2893) 新文件名动态 → 稳定身份键
    v.showToast(std::string(_("已重命名: ")) +
                    fcc::wideToUtf8(newPath.filename().wstring()), 3.0,
                kToastColDefault, "已重命名");
    v.needsUpdate = true;
}

// ============================================================================
// 导航
// ============================================================================
// (#2606) 邻居预读入队 — 从 showImage 尾部提取成 helper: miss 路径挂
// pending 后早退, 若不在早退前入队则 pending 窗口(解码/分块上传耗时)内
// 邻居永不预读, 慢上传机器(xin UHD620实测)预读饿死→切图全miss。
static void enqueueNeighborPreloads() {
    auto& v = g_viewer;
    auto preload = v.images.preloadOrder(dynPreloadCount());
    for (int pidx : preload) enqueuePreload(v.images.source(pidx));
}

void showImage(int idx) {
    auto& v = g_viewer;
    if (v.images.empty()) return;

    if (!v.pendingImagePath.empty() && idx == v.images.currentIndex()) {
        LOGD("[显示图片] 跳过，后台任务正在进行中 idx=%d\n", idx);
        return;
    }

    // 删除后 removeAt 常使「下标不变、路径已变」；必须比路径，否则会跳过加载 → 仍握已删文件崩溃
    if (idx == v.images.currentIndex() && v.textureId && v.dimsLoaded &&
        v.currentSource == v.images.source(idx)) {
        // 同一动画文件切回但播放器已 unload（如切走时被卸载）→
        // 纹理虽在但动画已死（update循环 isLoaded==false 不再推进）→ 冻结帧。
        // 重置 pending 让主循环 handler 重建纹理+重新激活播放。
        if (v.textureIsAnimOwned &&
            !v.gifPlayer.isLoaded() && !v.webpPlayer.isLoaded() &&
            !v.cursorPlayer.isLoaded() && !v.fcpPlayer.isLoaded() &&
            !v.webmPlayer.isLoaded() && !v.fbxPlayer.isLoaded()) {
            std::string ext = v.images.entry(idx).path.extension().string();
            std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
            if (ext == ".gif" && !v.pendingGifLoad) {
                v.pendingGifLoad = true;
                v.pendingGifPath = v.currentSource;
                v.gifPlayer.loadAsync(v.currentSource);
            } else if (ext == ".webp" && !v.pendingWebpLoad &&
                       WebpPlayer::isAnimatedFile(v.currentSource)) {
                v.pendingWebpLoad = true;
                v.pendingWebpPath = v.currentSource;
                v.webpPlayer.loadAsync(v.currentSource);
            } else if (ext == ".fcc" && !v.pendingFcpLoad &&
                       FcpAnimPlayer::isAnimatedFile(v.currentSource) &&
                       !FcpAnimPlayer::isVectorFrameAnimFile(v.currentSource)) {   // (#3085 统一链旁路)
                v.pendingFcpLoad = true;
                v.pendingFcpPath = v.currentSource;
                v.fcpPlayer.loadAsync(v.currentSource);
            } else if ((ext == ".ani") && !v.pendingCursorLoad &&
                       CursorPlayer::isAnimatedFile(v.currentSource)) {
                v.pendingCursorLoad = true;
                v.pendingCursorPath = v.currentSource;
                v.cursorPlayer.loadAsync(v.currentSource);
            } else if (ext == ".webm" && !v.pendingWebmLoad &&
                       WebmPlayer::isAv1WebMNoAudio(v.currentSource)) {
                v.pendingWebmLoad = true;
                v.pendingWebmPath = v.currentSource;
                v.webmPlayer.loadAsync(v.currentSource);
            } else if ((ext == ".fbx" || ext == ".glb" || ext == ".gltf") &&
                       !v.pendingFbxLoad) {
                v.pendingFbxLoad = true;
                v.pendingFbxPath = v.currentSource;
                v.fbxPlayer.loadAsync(v.currentSource);
            }
        }
        if (v.fixedRotation >= 0) v.rotation = v.fixedRotation;
        else { auto it = v.imageRotations.find(v.images.source(idx)); v.rotation = (it != v.imageRotations.end()) ? it->second : 0; }
        v.flipH = g_overlay.flipHFor(v.images.source(idx));
        v.rotAnimating = false;
        return;
    }

    const int oldIdx = v.images.currentIndex();
    idx = v.images.setCurrentIndex(idx);
    // 推断导航方向，供媒体预读优先下一侧
    if (idx != oldIdx && !v.images.empty()) {
        const int n = (int)v.images.size();
        const int fwd = (idx - oldIdx + n) % n;
        const int back = (oldIdx - idx + n) % n;
        s_lastNavDir = (fwd <= back) ? 1 : -1;
    }

    if (!v.currentSource.empty()) g_prevSource = v.currentSource;
    std::string newSource = v.images.source(idx);

    // (#3038) 加密.fcc查看gate: 全加密档主槽未解锁 → 弹共享密码模态框,
    // 跳过本次显示(保留旧画面); 解锁成功后由 renderPwdDialog 收割方
    // (renderer.cpp) 重调 showImage(idx) 走完整显示路径。
    // (#3036风主令#15427) 密码框不独占: 方向键切到普通图=直接显示并关掉
    // 旧弹框(切图不受密码框阻挡, 弹框目标跟随当前图)。
    {
        std::string docPath; int pgKey = -1;
        splitSourcePageKey(newSource, docPath, pgKey);
        if (fcp::crypto::needsPassword(docPath)) {
            fcpui::openPwdDialog(docPath, _("打开加密的fcc文件"), 0, fcpui::PwdMode::Unlock);
            return;
        }
        if (fcpui::pwdDialogActive())
            fcpui::closePwdDialog();
    }

    g_overlay.setCurrentImage(newSource);  // 先加载元数据(旋转+曲线)到imageRotations

    // 然后再读取旋转（此时已从元数据加载）
    if (v.fixedRotation >= 0) v.rotation = v.fixedRotation;
    else {
        // normalize路径分隔符匹配overlay的key
        std::string normSrc = newSource;
        for (auto& c : normSrc) if (c == '\\') c = '/';
        auto it = v.imageRotations.find(normSrc);
        if (it != v.imageRotations.end()) v.rotation = it->second;
        else v.rotation = 0;
    }
    v.flipH = g_overlay.flipHFor(newSource);
    v.rotAnimating = false;
    LOGD("[显示图片] idx=%d 旋转=%d 映射表大小=%zu\n", idx, v.rotation, v.imageRotations.size());

    // 切换前保存当前视频/音乐播放位置（音乐不保存，始终从头播放）
    // 注意：EOF 状态不保存位置（列表循环切歌时当前文件已播到末尾，
    //       保存末尾位置会导致切回时立即 EOF 无法播放）
    // (#3494) 启动期提前装载的同一视频已在播(earlyPromoteBootVideo): 不是切换旧媒体,
    // 禁止保存位置/暂停 — 否则首帧上屏后被停在原地/续播跳帧
    const bool bootEarlySameVideo =
        s_bootEarlyLoaded.load() && v.isVideo && v.currentSource == newSource;
    if (!bootEarlySameVideo &&
        (v.isVideo || v.isMusic) && media::available() && !v.currentSource.empty()) {
        // 异步预读尚未晋升时 player 仍是上一文件，禁止把旧状态写到新 currentSource
        if (!v.pendingVideoInit) {
            bool isEof = media::eofReached();
            double dur = media::duration();
            double pos = media::position();
            bool atEnd = isEof || (dur > 0 && pos >= dur - 0.1);
            if (pos > 0 && !atEnd) {
                v.videoPositions[v.currentSource] = pos;
                LOGD("[显示图片] 已保存位置 %.2f 至 %s\n", pos, v.currentSource.c_str());
            } else if (atEnd) {
                v.videoPositions.erase(v.currentSource);
                LOGD("[显示图片] 文件已到末尾(eof=%d,pos=%.2f,dur=%.2f)，清除保存位置\n",
                         (int)isEof, pos, dur);
            }
        }
        media::setPaused(true);
        LOGD("[显示图片] 已暂停视频音频 %s\n", v.currentSource.c_str());
    }
    // 音乐模式：暂停旧歌曲但不保存位置（始终从头播放）
    if (v.isMusic && media::available() && !v.currentSource.empty()) {
        media::setPaused(true);
    }

    bool isVideo = ImageList::isVideoFile(v.images.entry(idx).path);
    bool isMusic = ImageList::isMusicFile(v.images.entry(idx).path);
    bool isGif = false;
    bool isWebp = false;
    bool isCursor = false;
    bool isFcp = false;
    bool isWebm = false;
    bool isFbx = false;
    {
        std::string ext = v.images.entry(idx).path.extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
        isGif = (ext == ".gif");
        isWebp = (ext == ".webp");
        isCursor = (ext == ".cur" || ext == ".ani" || ext == ".xcur");
        isFcp = (ext == ".fcc");
        isWebm = (ext == ".webm");
        // FBX 3D 模型/骨骼动画; glb/glTF 走同一 3D 播放器
        isFbx = (ext == ".fbx" || ext == ".glb" || ext == ".gltf");
    }

    // ── 统一作废过期 pending + 释放动画独占纹理 ──
    // 任何离开旧内容的切换都必须：
    //   1) 清掉所有 pendingXxxLoad（异步加载结果只属于旧文件；迟到的结果
    //      会建动画纹理覆盖新内容 / 误标 loadFailed 让 nextIndex 跳过新图）
    //   2) abortLoad 动画播放器（非阻塞：在飞异步解码→置中止标志立即返回，
    //      工作线程在检查点自清理；已加载→等同 unload。主线程绝不
    //      future.wait 卡住 — 否则切换卡顿+mpv音频撕裂破音）
    //   3) textureId 若是动画 handler 创建的独占纹理，销毁之（防泄漏 +
    //      防旧动画纹理继续显示在新内容之下）
    // 各目标分支随后按需重设自己的 pending。
    // (#3085 F11 统一链) 矢量帧动画不接管位图播放器(像素 lerp 双影旧路): 渲染由
    // renderer drawViewerVectorOverlay 统一链(编辑装载轨道求值复用)驱动;
    // isAnimatedFile 仍为真=控制面板"这是动画"判定不受影响
    const bool newFcpAnimRaw = isFcp && FcpAnimPlayer::isAnimatedFile(newSource);
    const bool newIsVecFrameAnim = newFcpAnimRaw && FcpAnimPlayer::isVectorFrameAnimFile(newSource);
    bool newIsFcpAnim = newFcpAnimRaw && !newIsVecFrameAnim;
    // (#3405) 切换文档即从内存销毁矢量帧动画上下文(非矢量帧动画文档不得残留
    // VecFrame 控件态): 面板判定(active||hasFrameAnim)立即失效→动画面板先关闭,
    // s_vfa层集/轨道表+svganim时钟/帧表全销毁→旧帧画面不残留(同文档重载走全新状态)
    if (!newIsVecFrameAnim) clearVectorFrameAnim();
    bool newIsWebpAnim = isWebp && WebpPlayer::isAnimatedFile(newSource);
    bool newIsCursorAnim = false;
    if (isCursor) {
        std::string ext2 = v.images.entry(idx).path.extension().string();
        std::transform(ext2.begin(), ext2.end(), ext2.begin(), ::tolower);
        newIsCursorAnim = (ext2 == ".ani") && CursorPlayer::isAnimatedFile(newSource);
    }
    // WebM智能路由: AV1且无音轨→内置看图播放器(保留布料/粒子);
    // AV1有音轨 或 非AV1(VP8/VP9) → 回退MPV视频路径(完整音视频)
    bool newIsWebmAnim = isWebm && WebmPlayer::isAv1WebMNoAudio(newSource);
    bool newIsFbxAnim = isFbx; // FBX 恒走内置 3D 播放器
    bool gotoAnim = newIsFcpAnim || isGif || newIsWebpAnim || newIsCursorAnim ||
                    newIsWebmAnim || newIsFbxAnim;

    // 背景音乐(循环, 独立通道, 不显示音乐面板) — 切到图片类内容
    // (静止图/gif/webp/光标/fbx/fcp)时按本图“设置”播放; 切到视频/音乐时停止
    // (媒体自带音频)。此处新媒体类型已确定(避免setCurrentImage时isMusic
    // 仍为旧媒体状态的时序问题)。
    if (!isVideo && !isMusic)
        applyImageBgmPlayback(newSource);
    else
        bgm::stop();

    // per-image 隐藏/顶置 — 切图时应用本图“设置”覆盖：
    //   隐藏: settingsActive&&hidden → 隐藏图片与阴影;
    //         无覆盖 → 恢复显示(隐藏态不跨图残留, 隐藏归属每张图)
    //   顶置: applyAlwaysOnTop 内经 imageAlwaysOnTop() 读取本图覆盖,
    //         无覆盖回落全局 g_config.alwaysOnTop(不污染全局持久化)
    {
        auto pit = g_overlay.imagePhysics.find(g_overlay.currentImage);
        bool perHidden = (pit != g_overlay.imagePhysics.end() &&
                          pit->second.settingsActive && pit->second.hidden);
        v.imageHidden = perHidden;
        v.needsUpdate = true;
        if (perHidden) {
            v.showInfoBar(); // 信息栏保持可见，提供恢复入口
            // 隐藏期间设置类窗口不渲染 → 随隐藏关闭, 防自动恢复抵消
            closeSettingsClassWindowsOnHide();
            v.showToast(_("已隐藏图片，点击任务栏图标或信息栏恢复"));
        }
        applyAlwaysOnTop();
    }

    // ── 离开视频时释放视频显示纹理 ──
    // 旧内容是视频(isVideo)且新目标非视频/音乐 → renderVideoFrame 不再运行，
    // s_videoTex 若不释放: 1)被动画纹理覆盖后泄漏 2)切回视频时
    // s_videoTexSource 未变走"同源"路径复用死纹理 → 无画面。
    // 同时视频帧缓存的纹理句柄已在 renderVideoFrame 内部管理，此处接管前释放。
    {
        bool leavingVideo = (v.isVideo || v.isMusic) && !(isVideo || isMusic);
        if (leavingVideo && v.textureId && !v.textureIsAnimOwned) {
            // textureId 指向 renderVideoFrame 的流式纹理: 释放并清引用。
            // (动画独占纹理由下方 gotoAnim 块处理; 音乐封面 override 纹理
            //  由 syncDisplayOverrideToViewer 自管, 不在此碰)
            releaseVideoDisplayTexture();
            v.textureId = (ImTextureID)0;
        }
    }

    // 即将进入动画模式：由该分支自管 pending/播放器，这里只清其它三种
    if (!newIsFcpAnim) {
        if (v.fcpPlayer.isLoaded() || v.pendingFcpLoad) {
            v.fcpPlayer.unload();   // fcp: unload已非阻塞(abort+detach渐进线程)
            v.pendingFcpLoad = false;
            v.pendingFcpPath.clear();
        }
    }
    if (!isGif) {
        if (v.gifPlayer.isLoaded() || v.pendingGifLoad) {
            v.gifPlayer.abortLoad();
            v.pendingGifLoad = false;
            v.pendingGifPath.clear();
        }
    }
    if (!newIsWebpAnim) {
        if (v.webpPlayer.isLoaded() || v.pendingWebpLoad) {
            v.webpPlayer.abortLoad();
            v.pendingWebpLoad = false;
            v.pendingWebpPath.clear();
        }
    }
    if (!newIsCursorAnim) {
        if (v.cursorPlayer.isLoaded() || v.pendingCursorLoad) {
            v.cursorPlayer.abortLoad();
            v.pendingCursorLoad = false;
            v.pendingCursorPath.clear();
        }
    }
    if (!newIsWebmAnim) {
        if (v.webmPlayer.isLoaded() || v.pendingWebmLoad) {
            v.webmPlayer.abortLoad();
            v.pendingWebmLoad = false;
            v.pendingWebmPath.clear();
        }
    }
    // 离开 FBX → 中止加载/卸载播放器
    if (!newIsFbxAnim) {
        if (v.fbxPlayer.isLoaded() || v.pendingFbxLoad) {
            // (#2559) unload会销毁player持有的黑底纹理 — 先摘除挂载引用:
            // 悬空textureId被mediaReady门控(dimsLoaded&&textureId!=0)误判就绪,
            // 新内容就绪前(异步解码/延迟视频init)渲染已销毁纹理=花屏/内容混乱
            unsigned fbxBg = v.fbxPlayer.backgroundTexId();
            v.fbxPlayer.abortLoad();
            v.pendingFbxLoad = false;
            v.pendingFbxPath.clear();
            if (fbxBg && v.textureId == (ImTextureID)(intptr_t)fbxBg) {
                v.textureId = (ImTextureID)0;
                v.needsUpdate = true;
            }
        }
    }
    // 动画独占纹理只在离开动画时销毁（gotoAnim 时新动画 handler 自己处理）
    if (!gotoAnim && v.textureId && v.textureIsAnimOwned) {
        destroyAnimOwnedTexture((unsigned int)(intptr_t)v.textureId);
        v.textureId = (ImTextureID)0;
        v.textureIsAnimOwned = false;
    }

    // FCP 动画 (fcc_anim=1) — 异步加载播放; 静态fcp走下方静态图片路径
    // (静态fcp由 image_decoder 的 compositeFcp 路径合成显示)
    if (newIsFcpAnim) {
        if (media::available()) media::stop();
        // 停止上一个fcp音频(动画加载完成后若本文件有音频条目会重新触发)
        stopFcpAudioPlayback();
        if (v.gifPlayer.isLoaded()) v.gifPlayer.unload();
        if (v.webpPlayer.isLoaded()) v.webpPlayer.unload();
        if (v.cursorPlayer.isLoaded()) v.cursorPlayer.unload();
        // 上一个动画的独占纹理销毁（防泄漏/防旧帧残留）
        if (v.textureId && v.textureIsAnimOwned) {
            destroyAnimOwnedTexture((unsigned int)(intptr_t)v.textureId);
            v.textureId = (ImTextureID)0;
            v.textureIsAnimOwned = false;
        }

        v.pendingFcpLoad = true;
        // fcp动画首帧显示耗时计时起点
        extern double g_fcpAnimOpenT0;
        g_fcpAnimOpenT0 = platformGetTime();
        v.pendingFcpPath = newSource;
        v.pendingGifLoad = false;
        v.pendingWebpLoad = false;
        v.fcpPlayer.loadAsync(newSource);

        v.isVideo = false;
        v.isAnimatedGif = false;
        v.isMusic = false;
        v.pendingVideoInit = false;
        v.currentSource = newSource;
        v.images.entry(idx).loadFailed = false;
        v.videoFullscreen = false;
        v.displayMode = 0;
        v.needsUpdate = true;
        LOGI("[显示图片] FCP 动画异步加载中: %s\n", newSource.c_str());
        goto skipVideoInit;
    }

    // GIF 不再走 mpv 视频管线 — 使用内置 AnimatedGIF 播放器（异步加载）
    if (isGif) {
        if (media::available()) media::stop();
        stopFcpAudioPlayback(); // 清理fcp音频临时文件
        if (v.gifPlayer.isLoaded()) v.gifPlayer.unload();
        if (v.webpPlayer.isLoaded()) v.webpPlayer.unload();
        if (v.cursorPlayer.isLoaded()) v.cursorPlayer.unload();
        // 上一个动画的独占纹理销毁（防泄漏/防旧帧残留）
        if (v.textureId && v.textureIsAnimOwned) {
            destroyAnimOwnedTexture((unsigned int)(intptr_t)v.textureId);
            v.textureId = (ImTextureID)0;
            v.textureIsAnimOwned = false;
        }

        // 异步加载 GIF（后台线程预解码所有帧）
        v.pendingGifLoad = true;
        v.pendingGifPath = newSource;
        v.pendingWebpLoad = false;
        v.gifPlayer.loadAsync(newSource);

        v.isVideo = false;
        v.isAnimatedGif = false;
        v.isMusic = false;
        v.pendingVideoInit = false;
        v.currentSource = newSource;
        v.images.entry(idx).loadFailed = false;
        v.videoFullscreen = false;
        v.displayMode = 0;
        v.needsUpdate = true;
        LOGI("[显示图片] GIF 异步加载中: %s\n", newSource.c_str());
        goto skipVideoInit;
    }

    // Animated WebP — 仅动画 WebP 走异步加载；静态 WebP 直接走静态图片路径
    if (isWebp) {
        if (newIsWebpAnim) {
            if (media::available()) media::stop();
            stopFcpAudioPlayback(); // 清理fcp音频临时文件
            if (v.gifPlayer.isLoaded()) v.gifPlayer.unload();
            if (v.webpPlayer.isLoaded()) v.webpPlayer.unload();
            if (v.cursorPlayer.isLoaded()) v.cursorPlayer.unload();
            // 上一个动画的独占纹理销毁（防泄漏/防旧帧残留）
            if (v.textureId && v.textureIsAnimOwned) {
                destroyAnimOwnedTexture((unsigned int)(intptr_t)v.textureId);
                v.textureId = (ImTextureID)0;
                v.textureIsAnimOwned = false;
            }

            // 异步加载 WebP（后台线程解码）
            v.pendingWebpLoad = true;
            v.pendingWebpPath = newSource;
            v.pendingGifLoad = false;
            v.webpPlayer.loadAsync(newSource);

            v.isVideo = false;
            v.isAnimatedGif = false;
            v.isMusic = false;
            v.pendingVideoInit = false;
            v.currentSource = newSource;
            v.images.entry(idx).loadFailed = false;
            v.videoFullscreen = false;
            v.displayMode = 0;
            v.needsUpdate = true;
            LOGI("[显示图片] Animated WebP 异步加载中: %s\n", newSource.c_str());
            goto skipVideoInit;
        }
        // 静态 WebP — 不进入 WebpPlayer，直接走下方静态图片加载路径
        LOGD("[显示图片] 静态 WebP: %s（走静态图片路径）\n", newSource.c_str());
    }

    // Cursor (.ani/.cur/.xcur) — ANI 动画走异步加载；.cur/.xcur 静态走静态路径
    if (isCursor) {
        // .ani 也可能是单帧（非动画），newIsCursorAnim 已检测
        if (newIsCursorAnim) {
            if (media::available()) media::stop();
            stopFcpAudioPlayback(); // 清理fcp音频临时文件
            if (v.gifPlayer.isLoaded()) v.gifPlayer.unload();
            if (v.webpPlayer.isLoaded()) v.webpPlayer.unload();
            if (v.cursorPlayer.isLoaded()) v.cursorPlayer.unload();
            // 上一个动画的独占纹理销毁（防泄漏/防旧帧残留）
            if (v.textureId && v.textureIsAnimOwned) {
                destroyAnimOwnedTexture((unsigned int)(intptr_t)v.textureId);
                v.textureId = (ImTextureID)0;
                v.textureIsAnimOwned = false;
            }

            v.pendingCursorLoad = true;
            v.pendingCursorPath = newSource;
            v.pendingGifLoad = false;
            v.pendingWebpLoad = false;
            v.cursorPlayer.loadAsync(newSource);

            v.isVideo = false;
            v.isAnimatedGif = false;
            v.isMusic = false;
            v.pendingVideoInit = false;
            v.currentSource = newSource;
            v.images.entry(idx).loadFailed = false;
            v.videoFullscreen = false;
            v.displayMode = 0;
            v.needsUpdate = true;
            LOGI("[显示图片] Animated Cursor 异步加载中: %s\n", newSource.c_str());
            goto skipVideoInit;
        }
        // .cur / .xcur / 单帧 .ani — 走静态图片路径（decodeCursor 首帧）
        LOGD("[显示图片] 静态 Cursor: %s（走静态图片路径）\n", newSource.c_str());
    }

    // WebM智能路由: AV1且无音轨 → 内置解码器异步加载(看图模式,保留布料/粒子);
    // AV1有音轨 或 非AV1(VP8/VP9) → newIsWebmAnim=false, 落入下方 isVideo 走 MPV(完整音视频)
    if (isWebm && newIsWebmAnim) {
        if (media::available()) media::stop();
        stopFcpAudioPlayback();
        if (v.gifPlayer.isLoaded()) v.gifPlayer.unload();
        if (v.webpPlayer.isLoaded()) v.webpPlayer.unload();
        if (v.cursorPlayer.isLoaded()) v.cursorPlayer.unload();
        // 上一个动画的独占纹理销毁（防泄漏/防旧帧残留）
        if (v.textureId && v.textureIsAnimOwned) {
            destroyAnimOwnedTexture((unsigned int)(intptr_t)v.textureId);
            v.textureId = (ImTextureID)0;
            v.textureIsAnimOwned = false;
        }

        v.pendingWebmLoad = true;
        v.pendingWebmPath = newSource;
        v.pendingGifLoad = false;
        v.pendingWebpLoad = false;
        v.webmPlayer.loadAsync(newSource);

        v.isVideo = false;
        v.isAnimatedGif = false;
        v.isMusic = false;
        v.pendingVideoInit = false;
        v.currentSource = newSource;
        v.images.entry(idx).loadFailed = false;
        v.videoFullscreen = false;
        v.displayMode = 0;
        v.needsUpdate = true;
        LOGI("[显示图片] WebM(AV1) 异步加载中: %s\n", newSource.c_str());
        goto skipVideoInit;
    }

    // FBX 3D 模型 — 异步加载播放; 软渲染帧走动画独占纹理管线
    if (isFbx) {
        if (media::available()) media::stop();
        stopFcpAudioPlayback();
        if (v.gifPlayer.isLoaded()) v.gifPlayer.unload();
        if (v.webpPlayer.isLoaded()) v.webpPlayer.unload();
        if (v.cursorPlayer.isLoaded()) v.cursorPlayer.unload();
        // 上一个动画的独占纹理销毁（防泄漏/防旧帧残留）
        if (v.textureId && v.textureIsAnimOwned) {
            destroyAnimOwnedTexture((unsigned int)(intptr_t)v.textureId);
        }
        // (#2559) 切换文件类型到3D模型: 摘除一切旧内容显示并作废hold帧 —
        // 模型异步加载期间旧图片/动画帧/视频帧不得继续铺屏(残留),
        // 与冷启动一致走不透明黑底兜底(模型视图黑底, 视觉无缝)
        v.textureId = (ImTextureID)0;
        v.textureIsAnimOwned = false;
        dx11HoldFrameInvalidate();

        v.pendingFbxLoad = true;
        v.pendingFbxPath = newSource;
        v.pendingGifLoad = false;
        v.pendingWebpLoad = false;
        v.fbxPlayer.loadAsync(newSource);

        v.isVideo = false;
        v.isAnimatedGif = false;
        v.isMusic = false;
        v.pendingVideoInit = false;
        v.currentSource = newSource;
        v.images.entry(idx).loadFailed = false;
        v.videoFullscreen = false;
        v.displayMode = 0;
        v.needsUpdate = true;
        LOGI("[显示图片] FBX 模型异步加载中: %s\n", newSource.c_str());
        goto skipVideoInit;
    }

    if (isVideo || isMusic) {
        // 停止fcp音频+清理临时文件(媒体管线即将被视频/音乐接管)
        stopFcpAudioPlayback();
        // 切换前卸载 GIF/WebP/Cursor 动画播放器（如果之前在播）
        if (v.gifPlayer.isLoaded()) v.gifPlayer.unload();
        if (v.webpPlayer.isLoaded()) v.webpPlayer.unload();
        if (v.cursorPlayer.isLoaded()) v.cursorPlayer.unload();

        double startTime = -1.0;
        // 切换视频恒自动播放：不再记忆/恢复 per-文件暂停状态
        if (!isMusic) {
            auto it = v.videoPositions.find(newSource);
            if (it != v.videoPositions.end()) {
                startTime = it->second;
                LOGD("[显示图片] 续播 %s 从 %.2f\n", newSource.c_str(), startTime);
            }
        }

        // 检查MPV插件是否已加载完成
        // 必须用 videoReady(funcs+handle均已发布) — mpvAvailable 在加载
        // 竞态窗口内(funcs已设/handle未设)为true, 此时 media::init 静默失败且
        // 误标 loadFailed, 视频永久无法播放
        if (!plugins().videoReady()) {
            // MPV插件已确认加载失败（DLL缺失/配置关闭）— 标记失败，不设置pending
            if (plugins().mpvFailed()) {
                v.images.entry(idx).loadFailed = true;
                LOGW("[显示图片] MPV插件不可用，跳过媒体: %s\n", newSource.c_str());
                return;
            }
            // MPV仍在异步加载中 — 延迟初始化，不阻塞主线程
            v.pendingVideoInit = true;
            v.pendingVideoPath = newSource;
            v.pendingVideoStartTime = startTime;
            v.pendingVideoIsVideo = isVideo;
            v.pendingVideoIsGif = isGif;
            v.isVideo = isVideo;
            v.isAnimatedGif = isGif;
            v.isMusic = isMusic;
            v.currentSource = newSource;
            v.videoFullscreen = false;
            v.displayMode = 0;
            v.musicFullscreen = false;   // (#2690) displayMode 重置须同步音乐全屏标志，防残留
            v.needsUpdate = true;
            // 延迟初始化期间也给出占位尺寸，避免歌词短暂出现在正中
            if (isMusic && v.baseH < 1.0f) {
                float maxW = v.musicFullscreen ? (float)v.screenW
                                               : (float)v.screenW * 0.95f;
                int coverW = media::musicCoverDisplayWidth(); // fcc.jpg→embeddedDisplayWidth
                if (maxW < 1.0f) maxW = (float)coverW;
                if (v.baseW < 1.0f)
                    v.baseW = std::min((float)coverW, maxW);
                v.baseH = v.baseW * 9.0f / 16.0f;
            }
            LOGD("[显示图片] MPV插件加载中，媒体初始化已延迟: %s\n", newSource.c_str());
            goto skipVideoInit;
        }

        if (!v.mediaInitialized) {
            // media::init 保持主线程同步 — 异步线程创建 lite-GL ctx 后
            // 线程退出, NVIDIA 驱动把 ctx 永久绑定死线程(渲染线程 makeCurrent
            // 永久 ERROR_INVALID_HANDLE gle=6 → 黑屏/帧错位/双音频), GL ctx
            // 必须由存活线程(主线程/渲染线程)创建。330ms 启动一次可接受,
            // 后续异步化需 "mpv 部分(线程池) + GL ctx 部分(渲染线程)" 拆分。
            if (!media::init(true)) {
                v.images.entry(idx).loadFailed = true;
                LOGW("[显示图片] media::init 失败\n");
                return;
            }
            media::setVolume(v.videoVolume);
            // 从配置应用均衡器和声道平衡
            if (g_config.audioBalance != 0.0f) media::setAudioBalance(g_config.audioBalance);
            bool hasEqGain = false;
            for (int i = 0; i < EQ_BAND_COUNT; i++) if (g_config.eqGains[i] != 0.0f) { hasEqGain = true; break; }
            if (hasEqGain) media::setEqualizer(EQ_BAND_FREQS, g_config.eqGains, EQ_BAND_COUNT);
            // VR立体模式（per-video, 存 .fcc_cache/<名>.fcc.json）
            media::setStereoMode(g_overlay.vrStereoModeFor(newSource));
            v.mediaInitialized = true;
            LOGI("[显示图片] 媒体播放器已初始化（主线程同步）\n");
        }

        // UI 线程禁止 cold loadFile：Ready 则秒切，否则只排队异步预读
        // 切换视频恒自动播放：startPaused 固定 false（不继承旧暂停态）
        // (#3494) 启动期已对同文件提前装载起播(earlyPromoteBootVideo): 跳过
        // promote/pending(同文件已在播, 再 promote=暂停+续播跳帧; 再排队=重复装载), 仅同步立体模式
        const bool bootEarly = s_bootEarlyLoaded.load() && v.currentSource == newSource &&
                               v.isVideo && !v.pendingVideoInit;
        double _tPromoteStart = platformGetTime();
        bool promoted = bootEarly ? true : media::tryPromote(newSource, startTime, /*startPaused=*/false);
        double _tPromoteEnd = platformGetTime();
        LOGD("[showImage] tryPromote: %.1fms promoted=%d bootEarly=%d\n",
                 (_tPromoteEnd - _tPromoteStart) * 1000, (int)promoted, (int)bootEarly);
        if (!promoted) {
            // (#2608) 冷启动首视频不入预读队列(s_pendingFirst 期) — 预读槽
            // 装载+promote 比 active 直装慢 ~850ms; 50ms 后由
            // tryCompletePendingVideo 冷加载兜底接管。
            if (!s_pendingFirst)
                media::prefetch(newSource, startTime);
            v.pendingVideoInit = true;
            v.pendingVideoPath = newSource;
            v.pendingVideoStartTime = startTime;
            v.pendingVideoIsVideo = isVideo;
            v.pendingVideoIsGif = isGif;
            LOGD("[显示图片] 媒体异步预读中: %s\n", newSource.c_str());
        } else {
            v.pendingVideoInit = false;
            v.pendingVideoPath.clear();
            LOGI("[显示图片] 媒体%s: %s\n", bootEarly ? "启动期提前装载已生效" : "秒切(promote)",
                 newSource.c_str());
            // 首视频已就位: 解除冷启动期邻居预读禁令, 本函数尾部的 prefetchNeighborMedia 才能生效
            s_pendingFirst = false;
            // promote 的预读槽是独立 VideoPlayer 实例（其立体模式为默认0）,
            // 必须重新同步该视频的 overlay 模式（pending vf → FILE_LOADED reapply 或即时 set vf）
            media::setStereoMode(g_overlay.vrStereoModeFor(newSource));
        }
        // 保留上一帧画面，等新视频首帧就绪
        v.currentSource = newSource;
        v.images.entry(idx).loadFailed = false;
        v.imageDownsampled = false;
        v.isVideo = isVideo;
        v.isAnimatedGif = isGif;
        v.isMusic = isMusic;
        v.videoFullscreen = false;
        v.displayMode = 0;
        v.musicFullscreen = false;   // (#2690) displayMode 重置须同步音乐全屏标志，防残留
        v.needsUpdate = true;
        if (isMusic && media::musicCoverAvailable()) {
            // 封面提取是纯文件I/O，不依赖MPV播放器加载状态。
            // 无论 promote 成功与否，都立即构建封面。
            double _tCoverStart = platformGetTime();
            media::musicCoverBuild(newSource);
            double _tLyricsStart = platformGetTime();
            media::musicLyricsBuild(newSource);
            double _tOverlayStart = platformGetTime();
            syncMusicOverlayKey();
            double _tCoverEnd = platformGetTime();
            LOGD("[showImage] cover=%.1fms lyrics=%.1fms overlay=%.1fms\n",
                     (_tLyricsStart - _tCoverStart) * 1000,
                     (_tOverlayStart - _tLyricsStart) * 1000,
                     (_tCoverEnd - _tOverlayStart) * 1000);
        }
        if (isMusic && v.baseH < 1.0f) {
            float maxW = v.musicFullscreen ? (float)v.screenW
                                           : (float)v.screenW * 0.95f;
            int coverW = media::musicCoverDisplayWidth(); // fcc.jpg→embeddedDisplayWidth
            if (maxW < 1.0f) maxW = (float)coverW;
            if (v.baseW < 1.0f)
                v.baseW = std::min((float)coverW, maxW);
            v.baseH = v.baseW * 9.0f / 16.0f;
        }
    } else {
        // 切到静止图：先释放 keep-open 文件与 AO（仅 pause 会留下音频设备），
        // 避免再切回视频时 loadFile 解暂停 / AO 重配产生噪音
        // 切图耗时观测 — stop()同步阻塞(join渲染线程+mpv stop+
        // invalidatePublishedSW重分配), 计时输出
        double _tStopStart = platformGetTime();
        if (media::available()) media::stop();
        double _tStopMs = (platformGetTime() - _tStopStart) * 1000.0;
        if (_tStopMs > 5.0)
            LOGD("[显示图片] media::stop 耗时 %.1fms (切图阻塞点)\n", _tStopMs);
        // 停止上一个fcp音频(含临时文件清理)
        stopFcpAudioPlayback();
        // 卸载 GIF/WebP/Cursor 动画播放器（如果之前在播）
        if (v.gifPlayer.isLoaded()) v.gifPlayer.unload();
        if (v.webpPlayer.isLoaded()) v.webpPlayer.unload();
        if (v.cursorPlayer.isLoaded()) v.cursorPlayer.unload();

        // 渐进式加载 - 严格异步, 主线程绝不阻塞:
        // 1. 先尝试缓存命中(loadTexture 只查 GL/像素缓存, 无 IO/解码)
        // 2. cache miss 则入队异步 quick 解码, 期间继续显示旧图让物理正常运行
        // (#2678风主令·交互优先) 先行图口径 = displayQuickDim(屏幕短边×0.8),
        // 不再是 uploadCapDim(屏幕长边×2, xin 4K=4096≈44.7MB): 用户指向的最新
        // 内容必须即时出图, 全高清档交给后台 hi-res 升级补(降采样图自动触发)。
        int quickDim = displayQuickDim();
        if (quickDim < 256) quickDim = 256;

        // (#2678风主令·交互优先) 作废陈旧在飞工作 — 驱动队列/CPU 只服务用户最新
        // 指向的图：连切时上一张的后台分块上传/高清升级立即取消，不再排队。
        abortStaleInteractiveLoads(newSource);

        // 先查缓存（命中 = 零 IO/解码, 即时切图）
        // 缓存查询+同步解码耗时观测
        double _tDecStart = platformGetTime();
        TexCacheEntry tex = loadTexture(newSource);
        // 内嵌图片：缓存 miss 时从内存同步解码（瞬时无 IO）
        if (!tex.id && newSource.size() >= 10 &&
            newSource.substr(0, 10) == "embedded:/") {
            tex = loadTextureSync(newSource, quickDim);
        }
        double _tDecMs = (platformGetTime() - _tDecStart) * 1000.0;
        if (_tDecMs > 5.0)
            LOGD("[显示图片] 纹理加载/解码 %.1fms (%s)\n", _tDecMs, newSource.c_str());
        if (tex.id) {
            v.isVideo = false;
            v.isAnimatedGif = false;
            v.isMusic = false;
            v.pendingVideoInit = false;
            if (v.placeholderTexId) {
                dx11DestroyTexture(v.placeholderTexId);
                v.placeholderTexId = 0;
            }
            v.currentSource = newSource;
            v.images.setDimensions(idx, tex.origW, tex.origH);
            v.images.entry(idx).loadFailed = false;
            v.calcBaseSize(tex.origW, tex.origH);
            v.dimsLoaded = true;
            // (#2345) WARP先行期用户拖动/缩放/旋转注入(启动首图路径) —
            // 首帧渲染即含用户几何, 与屏幕WARP最终视觉一致(NV接管零跳变);
            // consumeInteraction幂等, pendingImage路径(main_dx11)同款兜底
            {
                float ox = 0, oy = 0, sc = 1, rot = 0;
                if (warpboot::consumeInteraction(&ox, &oy, &sc, &rot)) {
                    v.offsetX += ox;
                    v.offsetY += oy;
                    v.targetOffsetX = v.offsetX;
                    v.targetOffsetY = v.offsetY;
                    v.scale *= sc;
                    if (fabsf(rot) > 1e-4f) {
                        v.rotation =
                            ((int)roundf(v.rotation + rot) % 360 + 360) % 360;
                        v.rotAnimTarget = (float)v.rotation;   // 立即到位无动画
                        v.rotAnimating = false;
                        // 同主路径持久化(L517-518语义): showImage同图幂等
                        // 分支(L540)/重开该图时恢复用户旋转而非重置0
                        v.imageRotations[v.images.source(idx)] = (int)v.rotation;
                    }
                    v.needsUpdate = true;   // MVP/几何缓存失效(对齐rotateBy90)
                    warpboot::setInteractionSnapshot(v.offsetX, v.offsetY,
                                                     v.scale, (float)v.rotation);
                    LOGD("[warpboot] 交互注入viewer: offset(%.0f,%.0f) "
                             "scale×%.2f rot=%.0f°\n", ox, oy, sc, rot);
                }
            }
            // 静态纹理接管 — 旧动画独占纹理销毁(离开动画场景已在统一块处理,
            // 此处为到达此路径的防御), 新纹理归 textureCache
            if (v.textureId && v.textureIsAnimOwned) {
                destroyAnimOwnedTexture((unsigned int)(intptr_t)v.textureId);
            }
            v.textureId = (ImTextureID)(intptr_t)tex.id;
            v.textureIsAnimOwned = false;
            v.currentTexW = tex.w;
            v.currentTexH = tex.h;
            v.imageDownsampled = tex.downsampled;
            v.pendingImagePath.clear();
            markQuickShowTime(v.currentTime);
            // 后台排队全分辨率升级（仅当缓存里是降采样过的）
            if (tex.downsampled && (tex.origW > tex.w || tex.origH > tex.h)) {
                enqueueHiResUpgrade(newSource);
            }
            // fcp静态图有音频元数据 → 自动播放(缓存命中路径)
            // (fcp动画走上方FcpAnimPlayer路径, 音频在异步加载完成处触发)
            if (isFcp) tryAutoPlayFcpAudio(newSource);
            // 死小图检测(同步路径) — 合法解码但≤8x8 ≈不可见;
            // 标记loadFailed+沿导航方向自动前进(与主循环pending路径同策略)
            if (tex.origW > 0 && tex.origH > 0 &&
                tex.origW <= 8 && tex.origH <= 8) {
                v.images.entry(idx).loadFailed = true;
                LOGW("[显示图片] 死小图(%dx%d)标记loadFailed: %s\n",
                         tex.origW, tex.origH, newSource.c_str());
                static int s_hop = 0;
                static double s_hopLastT = -100.0;
                if (v.currentTime - s_hopLastT > 3.0) s_hop = 0;
                s_hopLastT = v.currentTime;
                if (s_hop < 3) {
                    s_hop++;
                    LOGI("[显示图片] 死小图自动前进(dir=%d, hop=%d)\n",
                             s_lastNavDir, s_hop);
                    showImageSkipSmall(s_lastNavDir);
                    return;
                }
            }
        } else {
            // cache miss: 异步入队 quick 解码, 期间保留旧画面（不卡主线程）
            // 物理引擎继续基于旧图 step, 出图瞬间 accumulator 不会累积大 dt → 冲击完整
            // 立即清媒体标志 — currentSource 已切但纹理未就绪期间，
            // 残留的 isVideo/isMusic 会让 renderVideoFrame 继续跑旧视频管线
            // （把旧视频纹理/尺寸覆盖到新图片上）；pendingImagePath 冻结物理。
            v.isVideo = false;
            v.isAnimatedGif = false;
            v.isMusic = false;
            v.pendingVideoInit = false;
            v.pendingImagePath = newSource;
            v.pendingImageStartTime = v.currentTime;
            v.images.entry(idx).loadFailed = false;
            v.placeholderTexId = 0;
            // (#2351) 分块上传在飞：像素已在路上，挂 pending 等完成帧
            // texCache 命中切图即可，禁止 quick 重复解码（会以低清覆盖
            // pixelCache 里的高清像素 → 触发又一轮 hi-res 升级浪费）。
            if (!chunkedUploadInFlight(newSource))
                enqueueQuickDecode(newSource, quickDim, true);
            else
                LOGD("[显示图片] 分块上传在飞, 挂pending等完成: %s\n",
                         newSource.c_str());
            // (#2606) miss 早退前仍预读邻居 — 否则 pending 窗口内(quick解码/
            // 分块上传耗时, 慢机器秒级)邻居永不入队, 预读机制失效
            enqueueNeighborPreloads();
            return;
        }
    }

    skipVideoInit:
    // 延迟初始化路径也要构建封面(纯文件I/O, 不依赖MPV播放器加载状态)
    if (v.isMusic && media::musicCoverAvailable()) {
        media::musicCoverBuild(v.currentSource);
        media::musicLyricsBuild(v.currentSource);
        syncMusicOverlayKey();
    }
    if (v.isMusic) {
        // 音乐模式切歌：保持用户的缩放和拖拽位置，面板不跳动。
        // 音乐封面不走calcBaseSize，firstFit无法在那消费；必须在此消费，否则遗留
        // firstFit=true令每次切歌落入下方firstFit分支把offset清零→位置跳回居中。
        if (v.firstFit) {
            // 启动首图：重置缩放和中心（与原firstFit分支口径一致）
            v.scale = 1.0f;
            v.targetScale = 1.0f;
            v.offsetX = 0;
            v.offsetY = 0;
            v.firstFit = false;
        }
        // 软重置水波：衰减速度1.5维持0.3秒后恢复
        dx11ripples::requestSoftReset(0.3f, 1.5f);
    } else if (v.firstFit) {
        // 启动首图：重置缩放和中心
        v.scale = 1.0f;
        v.targetScale = 1.0f;
        v.offsetX = 0;
        v.offsetY = 0;
        // (#3072①) 仅在原图尺寸已就绪时才判定"首帧口径已建立", 否则真尺寸到货后会
        // 改套 fitMargin, DX 正式图小于 WARP 先行图
        if (v.currentNaturalW > 0 && v.currentNaturalH > 0)
            v.firstFit = false;
    } else if (v.displayMode == 1) {
        // 全屏模式切换图片：按旋转后尺寸算ratio，baseW/baseH保持未旋转
        float fbw, fbh;
        v.computeFullscreenSize(fbw, fbh);
        if (fbw > 0) {
          v.baseW = fbw; v.baseH = fbh;
          float dispW = v.isRotated90() ? fbh : fbw;
          v.offsetX = (dispW >= v.screenW * 0.8f) ? 0 : v.savedOffsetX;
        }
        v.scale = 1.0f;
        v.targetScale = 1.0f;
        v.offsetY = 0;
    } else if (v.displayMode == 2) {
        // 原始尺寸模式切换图片：始终 100%（1 像素 = 1 屏幕像素）
        float ow, oh;
        v.computeOriginalSize(ow, oh);
        if (ow > 0) { v.baseW = ow; v.baseH = oh; }
        v.scale = 1.0f;
        v.targetScale = 1.0f;
    }
    v.targetScale = v.scale;
    v.zoomAnimating = false;
    // 延用前一张的缩放比例和中心位置（offset）
    v.targetOffsetX = v.offsetX;
    v.targetOffsetY = v.offsetY;
    v.offsetAnimating = false;
    v.needsUpdate = true;
    v.mouseWasOnImage = false;

    // 后台预加载队列（图片像素；视频由 media::prefetch 多实例池预读）
    enqueueNeighborPreloads();

    if (v.mediaInitialized)
        prefetchNeighborMedia(s_lastNavDir);  // 内部自守卫

    // (#3742) 任意 fcc 进程打开目录时：系统缩略图若被 Explorer 缓存为占位图标则主动更新
    // (仅对已有缩略图缓存的文件检测；每目录每进程一次，更新本身幂等)。
    if (!v.images.empty()) {
        const std::string& curSrc = v.images.source(v.images.currentIndex());
        size_t slash = curSrc.find_last_of("/\\");
        if (slash != std::string::npos && slash > 0)
            thumbgen::refreshShellThumbsInDir(curSrc.substr(0, slash));
    }

    // (#3742) 图片/3D 的紧邻若为视频/音乐同样预读（下一文件不分类型最高优先级）：
    // 媒体管线按需幂等初始化（与各媒体打开入口同模式）。
    if (!v.mediaInitialized && !v.isVideo && !v.isMusic && media::available() &&
        v.images.size() > 1) {
        const int n = (int)v.images.size();
        const int cur = v.images.currentIndex();
        const int dir0 = s_lastNavDir >= 0 ? 1 : -1;
        int iFwd = ((cur + dir0) % n + n) % n, iBack = ((cur - dir0) % n + n) % n;
        if (isMediaPath(fs::u8path(v.images.source(iFwd))) ||
            isMediaPath(fs::u8path(v.images.source(iBack)))) {
            if (media::init(true)) {
                media::setVolume(v.videoVolume);
                v.mediaInitialized = true;
                prefetchNeighborMedia(s_lastNavDir);
            }
        }
    }

    // 音乐文件不显示信息栏
    if (!v.isMusic) v.showInfoBar();

    // 幻灯片运行中切图（自动tick或用户手动导航）→ 统一重新计时。
    // 切到视频/音乐时的停止判定由 updateViewerFrameLogic 的 tick 处理。
    if (v.slideshowActive)
        v.slideshowNextTime = platformGetTime() + g_config.slideshowInterval;
}

void showImageSkipSmall(int direction) {
    // (#2933) 导航事件: 插件(如多页文档)可接管, 返回true=宿主跳过切换
    if (plugins().broadcastInputEvent(
            FCC_EVENT_NAVIGATE, direction >= 0 ? 1 : -1, 0, 0, 0))
        return;
    if (g_viewer.images.empty()) return;
    s_lastNavDir = (direction >= 0) ? 1 : -1;
    int n = (int)g_viewer.images.size();
    int nextIdx = ((g_viewer.images.currentIndex() + direction) % n + n) % n;
    showImage(nextIdx);
}

// 主循环死小图自动前进用 — 读取最近一次导航方向
int imageOpsLastNavDir() { return s_lastNavDir; }

// (#2945) 多页虚拟条目所属文件的页范围 — 同物理路径且 page>=0 的连续段
// (列表展开逐页条目时保证连续)。非页条目返回 (idx, idx)。
static void pageRangeOfEntry(int idx, int& firstOut, int& lastOut) {
    auto& list = g_viewer.images;
    const auto& e = list.entry(idx);
    if (e.page < 0) { firstOut = idx; lastOut = idx; return; }
    int first = idx, last = idx;
    while (first - 1 >= 0 && list.entry(first - 1).page >= 0 &&
           list.entry(first - 1).path == e.path) first--;
    while (last + 1 < (int)list.size() && list.entry(last + 1).page >= 0 &&
           list.entry(last + 1).path == e.path) last++;
    firstOut = first; lastOut = last;
}

void showImageFirst() {
    // (#2933) 导航事件: 插件可接管(如跳到文档首页)
    if (plugins().broadcastInputEvent(FCC_EVENT_NAVIGATE, -3, 0, 0, 0))
        return;
    if (g_viewer.images.empty()) return;
    const int cur = g_viewer.images.currentIndex();
    // (#2945) Home 两段式: 多页文件内先跳到该文件首页, 已在首页才跳列表首项
    int first = cur, last = cur;
    pageRangeOfEntry(cur, first, last);
    if (cur > first) { s_lastNavDir = -1; showImage(first); return; }
    if (cur == 0) return;
    s_lastNavDir = -1;
    showImage(0);
}

void showImageLast() {
    // (#2933) 导航事件: 插件可接管(如跳到文档末页)
    if (plugins().broadcastInputEvent(FCC_EVENT_NAVIGATE, 3, 0, 0, 0))
        return;
    if (g_viewer.images.empty()) return;
    const int cur = g_viewer.images.currentIndex();
    // (#2945) End 两段式: 多页文件内先跳到该文件末页, 已在末页才跳列表末项
    int first = cur, last = cur;
    pageRangeOfEntry(cur, first, last);
    if (cur < last) { s_lastNavDir = 1; showImage(last); return; }
    const int lastIdx = (int)g_viewer.images.size() - 1;
    if (cur == lastIdx) return;
    s_lastNavDir = 1;
    showImage(lastIdx);
}

void showImagePage(int direction) {
    // (#2933) 导航事件: 插件可接管(如文档内大步进翻页)
    if (plugins().broadcastInputEvent(
            FCC_EVENT_NAVIGATE, direction >= 0 ? 2 : -2, 0, 0, 0))
        return;
    if (g_viewer.images.empty()) return;
    const int n = (int)g_viewer.images.size();
    const int step = std::max(1, n / 10);
    const int cur = g_viewer.images.currentIndex();
    int nextIdx = cur + (direction >= 0 ? step : -step);
    if (nextIdx < 0) nextIdx = 0;
    if (nextIdx >= n) nextIdx = n - 1;
    if (nextIdx == cur) return;
    s_lastNavDir = (direction >= 0) ? 1 : -1;
    showImage(nextIdx);
}

// 音乐模式下根据封面类型同步 overlay key：
// - DIRECTORY_FILE (外部图片): 使用图片实际路径 → 线框读写图片元数据，与图片模式一致
// - EMBEDDED (音乐内嵌封面): 使用 musicPath#CoverLabel → 线框存在 .fcc.json
// - DEFAULT (fcc.jpg): 使用 dir/#fcc.jpg → 线框存在 .fcc.json，不绑定音乐文件名
//   （所有同目录的歌曲共享同一份 fcc.jpg 物理参数/旋转/线框数据）
static std::string computeMusicOverlayKey() {
    if (!g_viewer.isMusic || !media::available() || !media::musicCoverAvailable())
        return g_overlay.currentImage;
    // 优先检查是否为外部目录文件
    std::string srcPath = media::musicCoverSourcePath();
    if (!srcPath.empty()) {
        return srcPath;  // 直接用图片路径，与图片模式共享线框数据
    }
    std::string label = media::musicCoverLabel();
    // fcc.jpg (程序内嵌默认图片): 使用 dir/#fcc.jpg，不绑定音乐文件名
    // 这样同一目录的所有歌曲共享 fcc.jpg 的物理参数/旋转/线框数据
    if (label == "fcc.jpg") {
        std::string musicPath = g_viewer.currentSource;
        for (auto& c : musicPath) if (c == '\\') c = '/';
        size_t pos = musicPath.find_last_of('/');
        std::string dir = (pos != std::string::npos) ? musicPath.substr(0, pos) : "";
        if (!dir.empty())
            return dir + "/#fcc.jpg";
        return "#fcc.jpg";
    }
    return g_viewer.currentSource + "#" + label;
}

void syncMusicOverlayKey() {
    std::string newKey = computeMusicOverlayKey();
    // 归一化路径分隔符后比较
    std::string normKey = newKey;
    for (auto& c : normKey) if (c == '\\') c = '/';
    if (g_overlay.currentImage != normKey) {
        g_overlay.setCurrentImage(newKey);
    }
    // 音乐模式下：切换封面后应用旋转状态（每个封面可有独立旋转）
    // overlay key 包含封面标签（如 song.mp3#Cover 1），旋转已从 .fcc.json 加载
    if (g_viewer.isMusic) {
        auto it = g_viewer.imageRotations.find(normKey);
        int rot = (it != g_viewer.imageRotations.end()) ? it->second : 0;
        g_viewer.rotation = rot;
        g_viewer.rotAnimTarget = (float)rot;
        g_viewer.rotAnimStartRot = (float)rot;
        g_viewer.rotAnimating = false;
    }
}

void navigateMusicCover(int direction) {
    // 音乐模式下切换封面图片（右键菜单"上一张/下一张"调用）
    if (!g_viewer.isMusic || !media::available() || !media::musicCoverAvailable())
        return;
    int count = media::musicCoverCount();
    if (count > 1) {
        media::musicCoverNavigate(direction);
        // 不持久化：只有封面按钮弹出框内的主动选择才持久化到 .fcc.json
        syncMusicOverlayKey();
        g_viewer.needsUpdate = true;
    }
}

// ============================================================================
// 缩放操作
// ============================================================================

// 面板最小宽度对应的最低缩放倍率：面板缩到只剩电源按钮（无留白）时不可再缩
static float minPanelScale(const ViewerState& v) {
    if (v.baseW <= 0) return g_config.minScale;
    // 电源按钮宽度 ≈ btnS = panelH - (progH+5) = panelH - 8
    float btnS = dpi((float)g_config.videoPanelHeight) - dpi(8.0f);
    float minPanelW = btnS + dpi(16.0f); // 电源按钮 + 左右各8px边距
    float s = minPanelW / v.baseW;
    return std::max(s, g_config.minScale);
}

// 判断当前显示像素尺寸是否超过全屏，返回应限制的 scale
static float clampZoomTarget(float from, float raw, const ViewerState& v) {
    if (v.baseW <= 0 || v.baseH <= 0) return raw;

    // 显示像素尺寸 = baseW/baseH * scale
    // 全屏高度: dispH >= screenH  →  scale >= screenH / baseH
    // 全屏宽度:  dispW >= screenW  →  scale >= screenW / baseW
    float snapFullH = v.screenH / v.baseH;
    float snapFullW = v.screenW / v.baseW;

    // 整数倍像素
    std::vector<float> pts;
    pts.push_back(snapFullH);
    pts.push_back(snapFullW);
    if (v.currentNaturalW > 0) {
        float px1 = (float)v.currentNaturalW / v.baseW;
        for (int i = 1; i <= 16; i++) pts.push_back(px1 * i);
    }
    std::sort(pts.begin(), pts.end());

    // from 的容差：lerp 动画渐近时 scale 可能略过 snap 点
    auto reached = [](float cur, float p) { return std::abs(cur - p) < p * 0.003f; };

    if (raw > from) {
        for (float p : pts) {
            if (reached(from, p)) continue;   // 已在此点，允许越过
            if (p > from && raw >= p) return p;
        }
    } else if (raw < from) {
        for (int i = (int)pts.size() - 1; i >= 0; i--) {
            if (reached(from, pts[i])) continue;
            if (pts[i] < from && raw <= pts[i]) return pts[i];
        }
    }
    return raw;
}

void smoothZoomTo(float newTarget) {
    // 编辑器模式: 严禁跳过50%整数倍 (actualZoom空间)
    if (editor::isEditorActive()) {
        float ratio = (g_viewer.currentNaturalW>0 && g_viewer.baseW>0) ?
            (float)g_viewer.currentNaturalW / g_viewer.baseW : 1.0f;
        float oldZ = g_viewer.scale / ratio, newZ = newTarget / ratio;
        float lo = std::min(oldZ, newZ), hi = std::max(oldZ, newZ);
        float snapZ = std::ceil(lo * 2.f) * 0.5f;
        if (snapZ > lo + 0.001f && snapZ <= hi) {
            if ((newZ < oldZ && snapZ < oldZ) || (newZ > oldZ && snapZ > oldZ))
                newTarget = snapZ * ratio;
        }
    }
    newTarget = std::max(newTarget, minPanelScale(g_viewer));

    auto& v = g_viewer;
    // (#12736风主令) 低性能硬件/低帧率: 一步到位(本函数名虽"smooth", 该场景禁平滑)
    if (!dx11ZoomSmoothAllowed()) {
        v.scale = newTarget;
        v.targetScale = newTarget;
        v.zoomAnimStartScale = newTarget;
        v.zoomAnimating = false;
        v.needsUpdate = true;
        return;
    }
    v.zoomAnimating = true; v.zoomAnimStartScale = v.scale; v.targetScale = newTarget;
    v.zoomAnimStartTime = (float)getTimeNow();
    v.needsUpdate = true;
}

void applyZoomFactor(float factor) {
    auto& v = g_viewer;
    breakDisplayMode();
    v.zoomAnimMouseX = v.screenW * 0.5 + v.offsetX;
    v.zoomAnimMouseY = v.screenH * 0.5 + v.offsetY;

    // 从实际 scale 出发计算，不用 targetScale（动画可能未到位）
    float raw = v.scale * factor;
    float target = clampZoomTarget(v.scale, raw, v);
    // 编辑器模式: 严禁跳过50%整数倍 (actualZoom空间)
    if (editor::isEditorActive()) {
        float ratio = (v.currentNaturalW>0 && v.baseW>0) ?
            (float)v.currentNaturalW / v.baseW : 1.0f;
        float oldZ = v.scale / ratio, newZ = target / ratio;
        float lo = std::min(oldZ, newZ), hi = std::max(oldZ, newZ);
        float snapZ = std::ceil(lo * 2.f) * 0.5f;
        if (snapZ > lo + 0.001f && snapZ <= hi) {
            if ((newZ < oldZ && snapZ < oldZ) || (newZ > oldZ && snapZ > oldZ))
                target = snapZ * ratio;
        }
    }
    target = std::max(target, minPanelScale(v));

    // (#12736风主令) 低性能硬件/低帧率: 一步到位(锚=图片中心, offset 不动)
    if (!dx11ZoomSmoothAllowed()) {
        v.scale = target;
        v.targetScale = target;
        v.zoomAnimStartScale = target;
        v.zoomAnimating = false;
        v.needsUpdate = true;
        return;
    }
    v.zoomAnimStartScale = v.scale;
    v.targetScale = target;
    v.zoomAnimating = true;
    v.zoomAnimStartTime = (float)getTimeNow();
    v.needsUpdate = true;
}

// 音乐模式封面目标显示宽度（displayMode 感知）— 各封面尺寸自愈点共用：
// main_dx11.cpp syncDisplayOverrideToViewer(静态/动画接管)、covAnimAdoptFrame、
// renderer.cpp applyMusicCoverSize。
// displayMode==2 原始尺寸: 1:1 像素（texW，可超屏，超屏部分拖拽查看）
// displayMode==1 全屏: 等比适配屏幕（contain）
// displayMode==0: 配置宽度（musicCoverDisplayWidth，受屏宽上限约束）
float musicCoverTargetWidth(int texW, int texH) {
    auto& v = g_viewer;
    if (texW <= 0 || texH <= 0) return 0.0f;
    if (v.displayMode == 2)
        return (float)texW;   // 原始尺寸 1:1
    if (v.displayMode == 1) {
        // 全屏等比适配（contain）；旋转由渲染 MVP 处理，此处按纹理原生宽高比
        float ratio = std::min((float)v.screenW / (float)texW,
                               (float)v.screenH / (float)texH);
        return (float)texW * ratio;
    }
    float maxW = v.musicFullscreen ? (float)v.screenW : (float)v.screenW * 0.95f;
    return std::min((float)media::musicCoverDisplayWidth(), maxW);
}

// 原始尺寸显示(100%缩放) — 右键菜单"图片显示"子菜单与
// original_size 快捷键(默认Y, 键鼠设置可自定义)共用入口
void showOriginalSize() {
    auto& v = g_viewer;
    // 缩放 100%：1 像素 = 1 屏幕像素（超屏不缩小）
    if (v.displayMode == 0) {
        v.savedScale = v.scale;
        v.savedOffsetX = v.offsetX;
        v.savedOffsetY = v.offsetY;
    }
    v.videoFullscreen = false;
    v.musicFullscreen = false;
    v.displayMode = 2;
    v.scale = 1.0f;
    v.targetScale = 1.0f;
    float ow, oh;
    v.computeOriginalSize(ow, oh);
    if (ow > 0) { v.baseW = ow; v.baseH = oh; }
    if (v.isMusic) {
        // 音乐模式：当前尺寸模式下封面底部锚定面板（offsetY≠0），沿用到
        // 原始尺寸会导致画面出屏 — 归零居中，与每帧自愈目标(musicCoverTargetWidth)一致
        v.offsetX = 0;
        v.offsetY = 0;
        v.targetOffsetX = 0;
        v.targetOffsetY = 0;
        v.offsetAnimating = false;
    }
    v.needsUpdate = true;
}

// 全屏显示模式三态循环：当前尺寸(0) → 全屏(1) → 原始尺寸(2) → 当前尺寸(0)
// — F键(toggle_fullscreen)、右键菜单"切换全屏"共用入口
void cycleDisplayMode() {
    auto& v = g_viewer;
    // ── 音乐模式：封面 baseW 受每帧宽度自愈管理（musicCoverTargetWidth），
    //    三态切换直接落位到自愈目标，自愈零偏差不触发二次纠偏/offsetY补偿跳变
    if (v.isMusic) {
        if (v.displayMode == 0) {
            v.savedScale = v.scale;
            v.savedOffsetX = v.offsetX;
            v.savedOffsetY = v.offsetY;
        }
        v.displayMode = (v.displayMode + 1) % 3;
        v.videoFullscreen = (v.displayMode == 1);
        // 面板自动隐藏(music_control_panel)等依赖此标志
        v.musicFullscreen = (v.displayMode == 1);
        if (v.displayMode == 0) {
            // 恢复用户缩放与位置（saved* 布局下 baseW 即自愈目标宽，自洽）
            v.scale = v.savedScale;
            v.offsetX = v.savedOffsetX;
            v.offsetY = v.savedOffsetY;
        } else {
            // 全屏/原始尺寸：居中显示（封面底部锚定语义不适用）
            v.scale = 1.0f;
            v.offsetX = 0;
            v.offsetY = 0;
        }
        float wantW = musicCoverTargetWidth(v.currentTexW, v.currentTexH);
        if (wantW > 0) {
            v.baseW = wantW;
            v.baseH = wantW * (float)v.currentTexH / (float)v.currentTexW;
        }
        v.targetScale = v.scale;
        v.targetOffsetX = v.offsetX;
        v.targetOffsetY = v.offsetY;
        v.offsetAnimating = false;
        v.zoomAnimating = false;
        v.needsUpdate = true;
        return;
    }
    // ── 图片/视频
    if (v.displayMode == 0) {
        // 当前尺寸 → 全屏：保存状态
        v.savedScale = v.scale;
        v.savedOffsetX = v.offsetX;
        v.savedOffsetY = v.offsetY;
        v.scale = 1.0f;
        v.offsetY = 0;
        float fbw, fbh;
        v.computeFullscreenSize(fbw, fbh);
        if (fbw > 0) {
            v.baseW = fbw; v.baseH = fbh;
            // 全屏旋转后宽度接近屏幕宽度（≤20%差距）时居中
            float dispW = v.isRotated90() ? fbh : fbw;
            if (dispW >= v.screenW * 0.8f) v.offsetX = 0;
        }
        v.displayMode = 1;
        v.videoFullscreen = true;
    } else if (v.displayMode == 1) {
        // 全屏 → 原始尺寸(100%)：若当前已接近 100% 则直接回到当前尺寸
        float natW, natH;
        v.computeOriginalSize(natW, natH);
        if (natW > 0) {
            // 显示尺寸 = base * scale；与真实原始尺寸差 <5% 则跳过
            float curDispW = (v.isRotated90() ? v.baseH : v.baseW) * v.scale;
            float curDispH = (v.isRotated90() ? v.baseW : v.baseH) * v.scale;
            float natDispW = v.isRotated90() ? natH : natW;
            float natDispH = v.isRotated90() ? natW : natH;
            if (natDispW > 0 && natDispH > 0
                && std::abs(curDispW - natDispW) / natDispW < 0.05f
                && std::abs(curDispH - natDispH) / natDispH < 0.05f) {
                v.scale = v.savedScale;
                v.offsetX = v.savedOffsetX;
                v.offsetY = v.savedOffsetY;
                v.calcBaseSize(v.currentNaturalW, v.currentNaturalH);
                v.displayMode = 0;
                v.videoFullscreen = false;
            } else {
                v.baseW = natW; v.baseH = natH;
                v.scale = 1.0f;
                v.offsetX = v.savedOffsetX;
                v.displayMode = 2;
                v.videoFullscreen = false;
            }
        } else {
            v.scale = 1.0f;
            v.displayMode = 2;
            v.videoFullscreen = false;
        }
    } else {
        // 原始尺寸 → 当前尺寸：恢复保存的状态
        v.scale = v.savedScale;
        v.offsetX = v.savedOffsetX;
        v.offsetY = v.savedOffsetY;
        v.calcBaseSize(v.currentNaturalW, v.currentNaturalH);
        v.displayMode = 0;
        v.videoFullscreen = false;
    }
    v.targetScale = v.scale;
    // 同步音乐全屏状态（面板自动隐藏等功能依赖此标志）
    v.musicFullscreen = (v.displayMode == 1);
    v.needsUpdate = true;
}

void zoomAtMouse(float factor, double mouseX, double mouseY) {
    auto& v = g_viewer;
    breakDisplayMode();

    // 从实际 scale 出发计算，不用 targetScale（动画可能未到位）
    float raw = v.scale * factor;
    float targetScale = clampZoomTarget(v.scale, raw, v);
    // 编辑器模式: 严禁跳过50%整数倍 (actualZoom空间)
    if (editor::isEditorActive()) {
        float ratio = (v.currentNaturalW>0 && v.baseW>0) ?
            (float)v.currentNaturalW / v.baseW : 1.0f;
        float oldZ = v.scale / ratio, newZ = targetScale / ratio;
        float lo = std::min(oldZ, newZ), hi = std::max(oldZ, newZ);
        float snapZ = std::ceil(lo * 2.f) * 0.5f;
        if (snapZ > lo + 0.001f && snapZ <= hi) {
            if ((newZ < oldZ && snapZ < oldZ) || (newZ > oldZ && snapZ > oldZ))
                targetScale = snapZ * ratio;
        }
    }
    targetScale = std::max(targetScale, minPanelScale(v));


    float cx = v.screenW * 0.5f, cy = v.screenH * 0.5f;
    float targetOffsetX = (float)mouseX - cx - ((float)mouseX - cx - v.offsetX) * (targetScale / v.scale);
    float targetOffsetY = (float)mouseY - cy - ((float)mouseY - cy - v.offsetY) * (targetScale / v.scale);
    // (#12736风主令) 低性能硬件/低帧率: 一步到位 — scale 与锚点偏移同帧落定,
    // 插值动画在这种帧率下收敛需数秒(=缩放延迟真凶)。
    if (!dx11ZoomSmoothAllowed()) {
        v.scale = targetScale;
        v.targetScale = targetScale;
        v.zoomAnimStartScale = targetScale;
        v.zoomAnimating = false;
        v.offsetX = targetOffsetX;
        v.offsetY = targetOffsetY;
        v.targetOffsetX = targetOffsetX;
        v.targetOffsetY = targetOffsetY;
        v.zoomAnimMouseX = mouseX;
        v.zoomAnimMouseY = mouseY;
        v.needsUpdate = true;
        v.showInfoBar();
        return;
    }
    v.targetScale = targetScale;
    v.zoomAnimating = true;
    v.needsUpdate = true;
    v.zoomAnimMouseX = mouseX;
    v.zoomAnimMouseY = mouseY;
    v.showInfoBar();
}

void getZoomAnchor(double& outX, double& outY) {
    auto& v = g_viewer;
    if (v.isPointOnImage((float)v.lastMouseX, (float)v.lastMouseY)) {
        outX = v.lastMouseX;
        outY = v.lastMouseY;
    } else {
        float cx, cy;
        v.imageCenter(cx, cy);
        outX = cx;
        outY = cy;
    }
}

// ============================================================================
// 旋转操作
// ============================================================================
void smoothRotateTo(float newRot) {
    auto& v = g_viewer;
    newRot = std::fmod(newRot, 360.0f);
    if (newRot < 0) newRot += 360;
    // (#2665风主令定案) 本libmpv硬解nv12不支持任意角旋转(autorotate报错铁证) →
    // 直通期间任意角旋转**禁用**: 非90°整数倍请求直接忽略(菜单置灰+热键no-op);
    // 正交沿: 直通内mpv着色器直跳终态零代价(实测真转)
    if (v.isVideo && media::widEmbed()) {
        float m90 = std::fmod(newRot, 90.0f);
        if (m90 >= 0.5f && m90 <= 89.5f) return;   // 直通期任意角=禁用
        v.rotation = (int)newRot;
        v.rotAnimTarget = newRot;
        v.rotAnimating = false;
        v.needsUpdate = true;
        media::setVideoTransform(newRot, v.flipH);
        return;
    }
    float diff = newRot - fmodf((float)v.rotation, 360.0f);
    if (diff > 180) diff -= 360;
    else if (diff <= -180) diff += 360;
    v.rotAnimTarget = v.rotation + diff;
    v.rotAnimStartRot = (float)v.rotation;
    v.rotAnimStartTime = (float)getTimeNow();
    v.rotAnimating = true;
    v.needsUpdate = true;
}

void rotateBy90(float delta) {
    auto& v = g_viewer;
    // #2665 P1b: 视频wid模式旋转直通mpv(GPU着色器零帧率代价, 宿主无纹理
    // 可MVP旋转); file-local option重置点(FILE_LOADED)插件自动重发
    if (v.isVideo && media::widEmbed()) {
        v.rotation = (int)(v.rotation + delta);   // 状态同步(hit测试/矩形swap用)
        v.rotAnimTarget = (float)v.rotation;
        v.rotAnimating = false;   // 一步到位: 不做插值动画中间帧
        v.needsUpdate = true;
        LOGD("[#2665x] t=%u rotateBy90 %+g -> %g (wid直通, 命令时刻)\n",
                 GetTickCount(), delta, v.rotation);
        double r = std::fmod(std::fmod(v.rotation, 360.0) + 360.0, 360.0);
        media::setVideoTransform(r, v.flipH);
        return;
    }
    // (#2665风主令) 低性能集显: 旋转一步到位直跳终态, 不做动画插值
    // (插值在低帧率机上龟速爬=风主"做个屁的平滑动画")
    if (dx11LowEndGpu()) {
        float snapped = std::round(v.rotation / 90.0f) * 90.0f;
        int r = (int)std::lround(snapped + delta);   // 整数取模(float 取模非法: C2296)
        v.rotation = ((r % 360) + 360) % 360;
        v.rotAnimTarget = (float)v.rotation;
        v.rotAnimating = false;
        v.needsUpdate = true;
        return;
    }
    // 长按repeat(2次/秒)连发时：先把未完成的动画快进到目标再snap
    // （rotateBy90 的目标恒为90°整数倍，快进后snap基准不变）
    if (v.rotAnimating) v.rotation = (int)v.rotAnimTarget;
    float snapped = std::round(v.rotation / 90.0f) * 90.0f;
    v.rotAnimStartRot = snapped;
    v.rotAnimTarget = snapped + delta;
    v.rotAnimStartTime = (float)getTimeNow();
    v.rotAnimating = true;
    v.needsUpdate = true;
}

void rotateBy(float delta) {
    auto& v = g_viewer;
    // (#2665风主令修正) wid直通任意角支持(同smoothRotateTo): 直跳终态下发mpv
    if (v.isVideo && media::widEmbed()) {
        if (v.rotAnimating) v.rotation = (int)v.rotAnimTarget;
        v.rotation = (int)(v.rotation + delta);   // rotateBy直通分支同2114语义
        v.rotAnimTarget = (float)v.rotation;
        v.rotAnimating = false;
        v.needsUpdate = true;
        double r = std::fmod(std::fmod(v.rotation, 360.0) + 360.0, 360.0);
        media::setVideoTransform(r, v.flipH);
        return;
    }
    // 快速连发（长按repeat 30次/秒）时：先快进到上一动画目标再叠加，
    // 否则动画反复从当前角度重启，慢速段永远走不完 → 视觉上不转
    if (v.rotAnimating) v.rotation = (int)v.rotAnimTarget;
    v.rotAnimStartRot = (float)v.rotation;
    v.rotAnimTarget = v.rotation + delta;
    v.rotAnimStartTime = (float)getTimeNow();
    v.rotAnimating = true;
    v.needsUpdate = true;
}

// 左右翻转切换 — 显示级镜像(图片/动画/视频), 每图持久化到 .fcc.json
void toggleFlipH() {
    auto& v = g_viewer;
    if (editor::isEditorActive()) return;  // 编辑模式暂停翻转(同旋转)
    // (#2665风主令) wid直通期翻转禁用(mpv video-flip-horizontal在wid窗呈现不生效) —
    // flipH状态保持不变, 菜单置灰+热键/滑块忽略
    if (v.isVideo && media::widEmbed()) {
        v.showToast(_("直通模式已禁用左右翻转"));
        return;
    }
    v.flipH = !v.flipH;
    // 音乐模式下翻转存储在 overlay key(含封面标签)，普通模式存储在图片路径(同rotation)
    std::string flipKey = v.isMusic
                              ? g_overlay.currentImage
                              : v.images.source(v.images.currentIndex());
    g_overlay.setFlipHFor(flipKey, v.flipH);
    g_overlay.save(g_overlay.currentImage);
    v.needsUpdate = true;
    v.showInfoBar();
    v.showToast(v.flipH ? _("左右翻转: 开") : _("左右翻转: 关"));
}

// ============================================================================
// 图片隐藏开关 — 看图/音乐模式（菜单/信息栏/右上角按钮/快捷键共用内核）
// ============================================================================
// 看图/音乐模式判定：图片类内容显示上下文（静态图/内置动画/音乐封面）。
// 编辑器画布必须可见、mpv视频隐藏=黑屏无意义、3D模型查看器另有WASD体系、
// 桌面壁纸模式图片即壁纸（renderer自动取消隐藏）— 均归入不可用场景。
bool imageDisplayModeActive() {
    auto& v = g_viewer;
    if (editor::isEditorActive()) return false;
    if (desktopWallpaperIsActive()) return false;
    if (v.isVideo) return false;
    if (v.fbxPlayer.isLoaded() || v.pendingFbxLoad) return false;
    return true;
}

// 设置图片隐藏状态：隐藏图片与图片阴影（全屏粒子overlay不受影响），主窗口
// 该区域命中/渲染一并裁掉（鼠标穿透）；信息栏保持可见提供恢复入口。
// 本图"设置"覆盖(settingsActive)存在时写回覆盖并持久化 — 与图片参数窗口
// "隐藏"勾选框、信息栏开关同源（隐藏归属每张图，切图时按覆盖应用）。
void setImageHidden(bool to) {
    auto& v = g_viewer;
    if (v.imageHidden == to) return;
    v.imageHidden = to;
    auto pit = g_overlay.imagePhysics.find(g_overlay.currentImage);
    if (pit != g_overlay.imagePhysics.end() && pit->second.settingsActive) {
        pit->second.hidden = to;
        g_overlay.save(g_overlay.currentImage);
    }
    v.needsUpdate = true;
    v.showInfoBar();
    if (to) {
        // 隐藏期间设置类窗口不渲染 → 随隐藏关闭，防自动恢复抵消
        closeSettingsClassWindowsOnHide();
        v.showToast(_("已隐藏图片，点击任务栏图标或信息栏恢复"));
    }
}

// 隐藏/显示切换 — 右键菜单"图片显示→隐藏"与 toggle_image_hidden 快捷键(默认H)共用
void toggleImageHidden() { setImageHidden(!g_viewer.imageHidden); }

// ============================================================================
// 退出全屏/原始尺寸模式 — 用户拖拽或缩放时自动切换到"当前尺寸"
// ============================================================================
void breakDisplayMode() {
    auto& v = g_viewer;
    if (v.displayMode != 0) {
        // 保存当前状态（含全屏/原始尺寸下的 baseW/baseH 和 scale/offset）
        v.savedScale = v.scale;
        v.savedOffsetX = v.offsetX;
        v.savedOffsetY = v.offsetY;
        v.displayMode = 0;
        v.videoFullscreen = false;
    }
}

// ============================================================================
// 滚轮模式切换
// ============================================================================
void toggleWheelMode() {
    auto& v = g_viewer;
    // 音乐模式：强制滚轮缩放，禁用切换
    if (v.isMusic) {
        v.wheelMode = WheelMode::Zoom;
        return;
    }
    // 图片列表为空或只有一张时，禁用滚轮切换模式，强制滚轮缩放
    if (v.images.size() <= 1) {
        v.wheelMode = WheelMode::Zoom;
        v.needsUpdate = true;
        return;
    }
    v.wheelMode = (v.wheelMode == WheelMode::Zoom) ? WheelMode::Switch : WheelMode::Zoom;
    v.needsUpdate = true;
    // 持久化到 fcc.json
    g_config.defaultWheelMode = (v.wheelMode == WheelMode::Switch) ? 1 : 0;
    settingsSave();
}

// (#2665风主令) 硬件直通开/关 — 开=mpv在插件vid窗内GPU直呈(硬解d3d11va零拷贝,
// 宿主只在视频矩形挖洞, UI由DWM合成其上); 关=宿主纹理上传路径。低性能硬件默认开
// (settings加载按dx11LowEndGpu定)。直通期只支持90°整数倍旋转、不支持任意角旋转与
// 左右翻转(菜单置灰见settings_ui)。切换需重建vo/hwdec链 → 保播放位置重载。
// (#2665) 直通重建异步慢段pending — toggle快段置位, tryCompletePendingVideo续接
static bool s_directRebuildPend = false;

void toggleHardwareDirect() {
    auto& v = g_viewer;
    // 非视频(图片/音乐/webm/fbx)无mpv直通链可切 → 静默no-op: 菜单项本身只在
    // isVideo时出现, action也不该弹废话提示
    if (!v.isVideo || !media::available()) return;
    g_config.hwDirect = !g_config.hwDirect;
    settingsSave();
    // (#2665风主令定案) 开直通沿: 任意角旋转状态自动吸附最近标准角度(90°整数倍)
    // — 本libmpv硬解不支持任意角; 宿主rotation正交化使vid窗AABB矩形与插件侧
    // (applyWidTransform吸附)同步=切换后画面/矩形一致无黑边
    if (g_config.hwDirect && v.isVideo) {
        float snapped = std::round(v.rotation / 90.0f) * 90.0f;
        int r = ((int)std::lround(snapped) % 360 + 360) % 360;
        v.rotation = r;
        v.rotAnimTarget = (float)v.rotation;
        v.rotAnimating = false;
        v.needsUpdate = true;
    }
    media::setDirectDefault(g_config.hwDirect);
    // (#2665无缝切换) 不提前清视频纹理 — 旧GL末帧保留冻结显示(UPLW照常),
    // wid装载完成帧由dx11Present的widReady门控原子交接(DComp+挖洞+vid窗
    // SHOW同帧)=零空窗; 旧"立即清纹理"=重建~1s黑屏空窗真凶
    v.needsUpdate = true;
    media::rebuildPlayer(g_config.hwDirect);
    s_directRebuildPend = true;   // tryCompletePendingVideo 续接慢段
    v.needsUpdate = true;
    v.showToast(g_config.hwDirect ? _("硬件直通: 开") : _("硬件直通: 关"));
}

// ============================================================================
// 延迟视频初始化 — MPV插件异步加载完成后在主循环中调用
// ============================================================================
// (#2431) 启动媒体先行预热 — 首文件是**音乐/视频**时由main极早期(argv扫描后)
// kick, 与主线程启动段/NV设备创建并行:
// 等插件就绪→守恒点放行(原判定点评估壁纸/嵌入/设备守卫后SetEvent, 拒绝则
// 本线程静默退出)→media::init(幂等)→loadFile
// (startPaused=true 暂停预热, 防音频先行起播导致音画错位)→mpv loadfile+软解
// 首帧。渲染线程在宿主设备未就绪时以 SW rc 非粘滞起步(纯CPU, 见
// createRenderContextInThread), 全程不等NV设备; 设备就绪后主循环
// showImage→tryPromote 命中活跃槽 currentPath==path 秒回 + setPaused(false)
// 从头起播, 出画时间 = max(设备创建, 解码首帧), 不再叠加串行装载。挂起加载的
// rc 后补发常规由主循环 tryCompletePendingVideo 轮询; 启动期主循环未起, 由本
// 线程代劳(flush 对 rc 未完成安全: 原子标志检查即返回)。
static void* s_bootWarmupGate = nullptr;          // 守恒点放行事件(main早期登记)
static const bool* s_bootWarmupAllow = nullptr;   // 允许标志(main判定点写)
void bootMediaWarmupSetGate(void* gateEvent, const bool* allowFlag) {
    s_bootWarmupGate = gateEvent;
    s_bootWarmupAllow = allowFlag;
}
void bootMediaWarmup(const std::string& path, double startTime) {
    if (path.empty()) return;
    // (#2567) WebM(AV1无音轨)先行预热 — 智能路由走内置 WebmPlayer 而非
    // MPV(完整音视频)。渐进解码下首帧即显, 且 webm 插件 DLL 由门面直载
    // (不等 mpv 插件就绪): 与 NV 设备创建并行起播解码, DX 就绪时首帧已在
    // 像素路上 → 出图 = max(设备创建, 首帧解码), 不再串行叠加。
    // showImage 随后的 loadAsync 同路径幂等(不重启解码)。
    {
        auto dot = path.find_last_of('.');
        std::string ext = (dot != std::string::npos) ? path.substr(dot) : "";
        for (auto& c : ext) c = (char)tolower((unsigned char)c);
        if (ext == ".webm") {
            bool av1NoAudio = false;
            try {
                av1NoAudio = WebmPlayer::isAv1WebMNoAudio(path);
            } catch (...) { av1NoAudio = false; }
            if (av1NoAudio) {
#ifdef _WIN32
                if (s_bootWarmupGate) {   // 守恒点: 与 mpv 预热同款放行语义
                    WaitForSingleObject((HANDLE)s_bootWarmupGate, 9000);
                    if (s_bootWarmupAllow && !*s_bootWarmupAllow) return;
                }
#endif
                if (g_fccExiting.load()) return;
                LOGI("[webm] #2567 媒体先行: WebM(AV1)预热(与NV设备创建并行): %s\n",
                         path.c_str());
                g_viewer.webmPlayer.loadAsync(path);   // 幂等: showImage 再触发即no-op
                return;
            }
        }
    }
    for (int i = 0; i < 500; ++i) {   // 等插件载入(通常<150ms), 10s兜底放弃
        if (g_fccExiting.load()) return;
        if (plugins().mpvFailed()) return;   // 插件确认失败 — 主循环常规路径处理
        if (plugins().videoReady()) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    if (!plugins().videoReady()) return;
#ifdef _WIN32
    if (s_bootWarmupGate) {           // 守恒点: 主线程启动段波动不传导到装载起点
        WaitForSingleObject((HANDLE)s_bootWarmupGate, 9000);
        if (s_bootWarmupAllow && !*s_bootWarmupAllow) return;  // 守卫拒绝 — 静默退出
    }
#endif
    // (#3494) 首个视频已由主线程在 gate 放行前直接装载起播(earlyPromoteBootVideo): 预热的 paused
    // 装载会覆盖已播放的活跃槽(视频变暂停黑屏), 故让位; 兜底由下方 loadFile 后恢复播放。
    if (s_bootEarlyLoaded.load()) {
        LOGI("[视频] #2431 媒体先行: 预热跳过(启动期已提前装载): %s\n", path.c_str());
        return;
    }
    if (!media::init(true)) return;          // 幂等(与主循环两阶段init任意先到)
    LOGI("[视频] #2431 媒体先行: 开始预热(与NV设备创建并行): %s\n",
             path.c_str());
    media::loadFile(path, startTime, /*startPaused=*/true);
    if (s_bootEarlyLoaded.load()) media::setPaused(false);   // (#3494) 竞态兜底: 提前装载已起播
    // 代劳挂起补发轮询(语义同 tryCompletePendingVideo 入口段)
    for (int i = 0; i < 500; ++i) {
        if (g_fccExiting.load()) return;
        if (!media::videoHasPendingLoadAfterRc()) break;   // 无挂起(已直发)
        if (media::videoPendingLoadMatches(path.c_str())) {
            media::videoFlushPendingLoadAfterRc();
        } else {
            media::videoDropPendingLoad();   // 已切走(异常时序) — 丢弃
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    LOGI("[视频] #2431 媒体先行: 预热完成(暂停态待起播): %s\n",
             path.c_str());
}

// (#3423/#3452/#3494) 启动期视频提前起播 — 语义见 image_ops.h 声明处注释。
// 与 showImage 媒体段同款链(media::init 幂等), 调用点在 dx11Init(主线程等设备段)
// 之前且在预热 gate 放行之前: 主线程直接 loadFile 起播(确定性), mpv 装载/vo 初始化
// 与随后的宿主设备创建并行; 预热线程见 s_bootEarlyLoaded 让位, 不再与之竞态
// (旧实现 tryPromote 会命中预热 loadFile(paused) 刚登记路径的活跃槽 — 装载远未完成,
// showImage 随后又对同文件保存位置/暂停/续播)。失败返回 false, showImage 照常兜底。
bool earlyPromoteBootVideo(const std::string& path) {
    if (path.empty()) return false;
    auto& v = g_viewer;
    // (#3494) 视频插件由加载线程并行装载, 此处通常已就绪; 未就绪最多泵消息等 400ms 再走常规路径
    for (int w = 0; w < 20 && !plugins().videoReady(); ++w) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) return false;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    if (!plugins().videoReady()) return false;      // 插件未就绪 → 常规路径
    // media::init 幂等(媒体先行线程已做 mpv 核心, 两阶段收尾主线程)
    if (!v.mediaInitialized) {
        if (!media::init(true)) return true;        // init 失败: 标记已完成防重入
        media::setVolume(v.videoVolume);
        if (g_config.audioBalance != 0.0f)
            media::setAudioBalance(g_config.audioBalance);
        bool hasEqGain = false;
        for (int i = 0; i < EQ_BAND_COUNT; i++)
            if (g_config.eqGains[i] != 0.0f) { hasEqGain = true; break; }
        if (hasEqGain)
            media::setEqualizer(EQ_BAND_FREQS, g_config.eqGains, EQ_BAND_COUNT);
        media::setStereoMode(g_overlay.vrStereoModeFor(path));
        v.mediaInitialized = true;
        LOGI("[显示图片] #3423 媒体播放器已初始化（启动期提前, 主线程同步）\n");
    }
    double t0 = platformGetTime();
    // (#3494) 直接装载起播(主线程只提交 loadfile, ~10-30ms); 启动期不存在可晋升的
    // Ready 预读槽, 不做 tryPromote 短窗等待。
    const bool loaded =
        media::loadFile(path, /*startTime=*/-1.0, /*startPaused=*/false);
    if (loaded) s_bootEarlyLoaded.store(true);
    LOGI("[显示图片] #3423 启动期提前装载: %.1fms ok=%d\n",
              (platformGetTime() - t0) * 1000, (int)loaded);
    if (!loaded) return false;
    // active 槽已受理主文件(loadFile 返回) → 解除冷启动期邻居预读禁令(#2608 的
    // wasapi 双开争用前提已不成立), 否则首视频播放全程下一视频零预读、首次切换必冷加载。
    s_pendingFirst = false;
    media::setStereoMode(g_overlay.vrStereoModeFor(path));
    v.pendingVideoInit = false;
    v.pendingVideoPath.clear();
    v.currentSource = path;
    v.isVideo = true;
    v.isAnimatedGif = false;
    v.isMusic = false;
    v.needsUpdate = true;
    return true;
}

void tryCompletePendingVideo() {
    auto& v = g_viewer;
    // (#2665) 直通重建异步慢段续接 — 快段(toggle: shutdown+initBegin)已秒回,
    // 此处每帧轮询后台mpv_initialize完成→initFinish(插件尾部钩子保位置重载)
    if (s_directRebuildPend) {
        if (media::initCoreFailed()) {
            s_directRebuildPend = false;
            LOGW("[视频] #2665 直通重建: mpv_initialize失败\n");
        } else if (media::initCoreDone()) {
            s_directRebuildPend = false;
            media::initFinishTwoPhase();   // 插件initFinish尾部: loadFile保位置
        }
        return;   // 重建期间不进常规装载状态机(防误触发冷加载)
    }
    // #9640: rc完成后的挂起加载补发 — 必须在 pendingVideoInit 早退守卫之前:
    // 冷加载路径 loadFile 受理挂起(rc进行中)即返回 true, 主线程随即清
    // pendingVideoInit(视为加载完成), 之后本函数每帧早退 — 轮询若在守卫后,
    // 挂起的加载永远无人补发(mt.mp4实测: rc完成14s后26s无补发, mediaReady=0
    // 全程无画面)。has_pending_load=原子读ns级; 补发在主线程帧间(泵消息)。
    // 过期挂起(用户已切走)不补发, 直接丢弃(补发会加载旧文件)。
    if (plugins().videoReady()) {
        if (media::videoHasPendingLoadAfterRc()) {
            // fcp内嵌音频自动播放: 挂起加载路径=临时文件(≠currentSource),
            // 仅按currentSource匹配会误判"已切走"丢弃 → 无声。临时文件由
            // stopFcpAudioPlayback随切图清理, 无过期残留风险。
            bool match = media::videoPendingLoadMatches(v.currentSource.c_str()) ||
                (!s_fcpAudioTmpPath.empty() &&
                 media::videoPendingLoadMatches(s_fcpAudioTmpPath.c_str()));
            if (match) {
                media::videoFlushPendingLoadAfterRc();
            } else {
                media::videoDropPendingLoad();
                LOGW("[视频] 丢弃过期挂起加载(已切走): 当前=%s\n",
                     v.currentSource.c_str());
            }
            return;
        }
    }
    if (!v.pendingVideoInit) return;
    // pending 超时计时 — pendingVideoPath 变化时重置。
    // 仅主线程访问（主循环串行），无需原子。
    static std::string s_pendingPath;
    static double s_pendingT0 = 0.0;
    // (#2512) 进程首个视频 pending — 启动场景预读池刚建(worker 串行+lazy-rc),
    // 300ms 窗口内 Ready 概率趋零(实测每轮启动必落超时冷加载=纯白等 300ms);
    // 首个文件用 50ms 短窗(碰运气 Ready 晋升, 否则立即冷加载), 切换场景
    // (预读池已热/预读早已在途)保持原 300ms 完整窗口。
    // s_pendingFirst 为文件级(见 prefetchNeighborMedia 前), 冷启动期主文件
    // 不入预读池(#2608)。
    if (v.pendingVideoPath != s_pendingPath) {
        s_pendingPath = v.pendingVideoPath;
        s_pendingT0 = platformGetTime();
    }
    // 已切到别的文件：丢弃过期 pending，避免死等旧预读
    if (!v.pendingVideoPath.empty() && v.pendingVideoPath != v.currentSource) {
        v.pendingVideoInit = false;
        v.pendingVideoPath.clear();
        return;
    }
    // MPV插件加载失败 — 取消pending，标记失败，退出程序
    if (plugins().mpvFailed()) {
        LOGW("[视频] MPV插件不可用，取消延迟视频初始化，退出程序\n");
        v.pendingVideoInit = false;
        v.pendingVideoPath.clear();
        v.isVideo = false;
        v.isAnimatedGif = false;
        v.isMusic = false;
        v.shouldExit = true;
        return;
    }
    // 必须等 funcs+handle 都发布完成(videoReady), 而非仅 mpvAvailable。
    // mpvAvailable 在加载线程设置 funcs 后立即为 true, 但 handle 稍后才设置;
    // 窗口期内 media::init 因 vh==nullptr 静默失败且永久放弃 pending →
    // 视频管线起不来。
    // ── #2269 封面先行: 封面列表构建是纯文件 I/O(TagReader+目录扫描, 零解码),
    // 只需插件函数表就绪(musicCoverAvailable), 不等 videoReady(handle) 也不等
    // media 两阶段init — 图片/面板与mpv解耦, 插件函数表发布后首帧即构建。
    // 不调 syncMusicOverlayKey: build 默认选中 fcc.jpg, 插件update随即恢复
    // 上次封面(w3.jpg等)并在推送像素时 sync — 避免中间态封面触发两次
    // .fcc.json 元数据+undo 主线程载入(~120ms×2)。原media init后的构建调用
    // 幂等保留(build对同路径早退)。
    static std::string s_coverEarlyPath;
    if (v.isMusic && v.pendingVideoInit && media::musicCoverAvailable() &&
        s_coverEarlyPath != v.currentSource) {
        s_coverEarlyPath = v.currentSource;
        double _tCoverStart = platformGetTime();
        media::musicCoverBuild(v.currentSource);
        media::musicLyricsBuild(v.currentSource);
        LOGI("[封面先行] 构建+歌词完成(不等mpv就绪): %.1fms %s\n",
                 (platformGetTime() - _tCoverStart) * 1000.0,
                 v.currentSource.c_str());
    }
    if (!plugins().videoReady()) return;  // MPV仍在加载中(或handle未就绪)

    if (!v.mediaInitialized) {
        // #9640 两阶段非阻塞初始化 — mpv_initialize 在GPU高负载(AI推理占满)
        // 下可达18~30s, 原主线程同步 media::init = 单帧卡死(实测18378ms) →
        // 窗口忙碌无法操作。改为: stage0 启动 begin(主线程快)+core(后台)本帧
        // 返回; stage1 每帧轮询 core 状态(主循环帧间泵消息, 窗口保持响应);
        // core完成后 stage2 主线程 finish(快) + 轻量属性设置。
        // 表无两阶段函数(回退)或begin失败时退回同步路径(保持原行为)。
        static int s_mediaStage = 0;  // 主线程串行(主循环调用), 无需原子
        if (s_mediaStage == 0) {
            bool began = false;
            began = media::initBeginTwoPhase(true);
            if (began) {
                s_mediaStage = 1;
                LOGI("[视频] 两阶段init: mpv核心后台初始化已启动(主线程不阻塞)\n");
                return;  // 本帧返回 — 关键: 主循环泵消息, 窗口可响应
            }
            // 回退: 同步单阶段(老函数表)
            if (!media::init(true)) {
                v.pendingVideoInit = false;
                LOGW("[视频] 延迟初始化失败: media::init 失败 (vf=%p vh=%p init=%p mpvLoaded=%d)\n",
                         (const void*)plugins().videoFuncs(), (const void*)plugins().videoHandle(),
                         plugins().videoFuncs() ? (const void*)plugins().videoFuncs()->init : nullptr,
                         (int)plugins().mpvAvailable());
                return;
            }
            s_mediaStage = 2;
        } else if (s_mediaStage == 1) {
            if (media::initCoreFailed()) {
                s_mediaStage = 0;
                v.pendingVideoInit = false;
                LOGW("[视频] 两阶段init: 后台mpv_initialize失败, 放弃pending\n");
                return;
            }
            if (!media::initCoreDone()) return;  // 后台进行中 — 帧间等待, 泵消息
            if (!media::initFinishTwoPhase()) {
                s_mediaStage = 0;
                v.pendingVideoInit = false;
                LOGW("[视频] 两阶段init: initFinish失败, 放弃pending\n");
                return;
            }
            s_mediaStage = 2;
        }
        // stage 2: 初始化完成 — 轻量属性设置(主线程, µs级)
        media::setVolume(v.videoVolume);
        // 从配置应用均衡器和声道平衡
        if (g_config.audioBalance != 0.0f) media::setAudioBalance(g_config.audioBalance);
        bool hasEqGain = false;
        for (int i = 0; i < EQ_BAND_COUNT; i++) if (g_config.eqGains[i] != 0.0f) { hasEqGain = true; break; }
        if (hasEqGain) media::setEqualizer(EQ_BAND_FREQS, g_config.eqGains, EQ_BAND_COUNT);
        // VR立体模式（per-video, 存 .fcc_cache/<名>.fcc.json）
        media::setStereoMode(g_overlay.vrStereoModeFor(v.currentSource));
        v.mediaInitialized = true;
        LOGI("[视频] 媒体播放器已初始化（两阶段: mpv核心后台+GL主线程收尾）\n");
        // 计时公平窗口 — init 完成后重新起算, 预读获得完整窗口
        s_pendingT0 = platformGetTime();
    }

    // 诊断: FCC_NO_VPREFETCH=1 跳过预读槽，直接 cold load 到播放实例
    // （播放实例 loadFile 会 enableHardwareDecode → GL 互操作渲染路径）。
    if (fcc::envGet("FCC_NO_VPREFETCH")) {
        if (media::loadFile(v.pendingVideoPath, v.pendingVideoStartTime, /*startPaused=*/false)) {
            LOGD("[视频] FCC_NO_VPREFETCH cold load: %s\n", v.pendingVideoPath.c_str());
            v.isVideo = v.pendingVideoIsVideo;
            v.isAnimatedGif = v.pendingVideoIsGif;
            v.videoFullscreen = false;
            v.displayMode = 0;
            v.needsUpdate = true;
            v.pendingVideoInit = false;
            v.pendingVideoPath.clear();
        } else {
            LOGW("[视频] FCC_NO_VPREFETCH cold load 失败: %s\n", v.pendingVideoPath.c_str());
        }
        return;
    }

    // (#9640 挂起加载轮询已移至函数入口 — 见 tryCompletePendingVideo 开头注释)

    // 只尝试晋升 Ready 槽，绝不在主线程 cold load（避免卡预览条滚动）
    // (#2608) 冷启动首视频不入预读队列 — 预读槽装载+promote 实测比 active 槽
    // 直装慢 ~850ms（Ready 后主线程 promote ~450ms 阻塞 + promote→首帧 ~380ms，
    // 实测 1819-1893ms vs 冷加载 963-977ms）；首视频 50ms 短窗后直接 active 槽
    // 冷加载，邻居照常预读。切换场景（s_pendingFirst=false）保持预读+promote。
    if (!s_pendingFirst)
        media::prefetch(v.pendingVideoPath, v.pendingVideoStartTime);

    // 封面/歌词提取是纯文件I/O，不依赖MPV播放器加载状态。
    // 尽早构建封面，与MPV媒体加载并行，避免面板显示后等待封面1~2秒。
    if (v.isMusic && media::musicCoverAvailable()) {
        media::musicCoverBuild(v.currentSource);
        media::musicLyricsBuild(v.currentSource);
        syncMusicOverlayKey();
    }

    // 切换视频恒自动播放：promote 成功后立即恢复播放（不继承旧暂停态）
    if (!media::tryPromote(v.pendingVideoPath, v.pendingVideoStartTime, /*startPaused=*/false)) {
        // pending 兜底 — 预读未及时 Ready（worker 串行吞吐限制，
        // 首 1-2 次切换必然落此路径）→ 主线程冷加载兜底。新架构 vp_load_file
        // 主线程零 GL（GPU 升级走渲染线程异步请求），提交约 10-30ms；
        // 出画 = 0.3s 等待 + mpv 加载 300-500ms ≈ 0.6-0.8s 上界。
        // loadFile 内部先试 Ready 晋升，与预读完成无缝衔接（超时瞬间恰好
        // Ready 也走 promote 快路径）。
        if (platformGetTime() - s_pendingT0 > (s_pendingFirst ? 0.05 : 0.3)) {
            // (#2608) 预读在途延长耐心 — 池槽正装载本文件，Ready 即 promote
            // 秒切；此刻冷加载会双核并发装载同文件 + 双开 wasapi（慢音频机上
            // 实测播放时钟被饿死 → 首帧冻结数秒）。上限 1.5s：worker 卡死/
            // 装载极慢时兜底冷加载路径仍在。
            static double s_extAbsT0 = 0.0;
            static std::string s_extPath;
            if (s_extPath != v.pendingVideoPath) {
                s_extPath = v.pendingVideoPath;
                s_extAbsT0 = platformGetTime();
            }
            if (media::isPrefetching(v.pendingVideoPath) &&
                platformGetTime() - s_extAbsT0 < 1.5) {
                s_pendingT0 = platformGetTime() -
                              (s_pendingFirst ? 0.04 : 0.29);  // 回拨, 下tick重查
                return;
            }
            LOGW("[视频] #1918 pending超时(%.0fms)→冷加载: %s\n",
                     (platformGetTime() - s_pendingT0) * 1000.0,
                     v.pendingVideoPath.c_str());
            s_pendingFirst = false;
            if (media::loadFile(v.pendingVideoPath, v.pendingVideoStartTime,
                                /*startPaused=*/false)) {
                // 镜像 promote 成功路径收尾（flags/stereo/封面尺寸）
                media::setStereoMode(g_overlay.vrStereoModeFor(v.pendingVideoPath));
                v.isVideo = v.pendingVideoIsVideo;
                v.isAnimatedGif = v.pendingVideoIsGif;
                v.videoFullscreen = false;
                v.displayMode = 0;
                v.musicFullscreen = false;   // (#2690) displayMode 重置须同步音乐全屏标志
                v.needsUpdate = true;
                v.pendingVideoInit = false;
                v.pendingVideoPath.clear();
                // (#2608) 冷启动完成 — 补一次邻居预读（冷启动期被 s_pendingFirst
                // 跳过；此刻 active 已受理，邻居装载钉 null AO 无 wasapi 争用）
                prefetchNeighborMedia(s_lastNavDir);
                LOGI("[视频] #1918 pending超时冷加载完成: %s\n",
                         v.currentSource.c_str());
                if (v.isMusic && v.baseH < 1.0f) {
                    float maxW = v.musicFullscreen ? (float)v.screenW
                                                   : (float)v.screenW * 0.95f;
                    int coverW = media::musicCoverDisplayWidth(); // fcc.jpg→embeddedDisplayWidth
                    if (maxW < 1.0f) maxW = (float)coverW;
                    if (v.baseW < 1.0f)
                        v.baseW = std::min((float)coverW, maxW);
                    v.baseH = v.baseW * 9.0f / 16.0f;
                }
            } else {
                // 冷加载失败（文件坏/实例忙）：重置计时，0.3s 后再试或等预读接管
                s_pendingT0 = platformGetTime();
            }
        }
        return;
    }

    LOGI("[视频] 异步预读完成并晋升: %s\n", v.pendingVideoPath.c_str());
    // promote 的预读槽是独立 VideoPlayer 实例, 重新同步该视频 overlay 模式
    media::setStereoMode(g_overlay.vrStereoModeFor(v.pendingVideoPath));
    v.isVideo = v.pendingVideoIsVideo;
    v.isAnimatedGif = v.pendingVideoIsGif;
    v.videoFullscreen = false;
    v.displayMode = 0;
    v.musicFullscreen = false;   // (#2690) displayMode 重置须同步音乐全屏标志
    v.needsUpdate = true;
    v.pendingVideoInit = false;
    v.pendingVideoPath.clear();
    if (s_pendingFirst) {
        // 防御: 首视频经残余 Ready 槽 promote 接管(入队点已堵, 理论不可达) —
        // 同步冷启动状态并补邻居预读, 避免下一视频仍被当"首视频"跳过预读
        s_pendingFirst = false;
        prefetchNeighborMedia(s_lastNavDir);
    }
    if (v.isMusic) {
        // 封面已在 promote 前构建，这里只补充尺寸
        if (v.baseH < 1.0f) {
            float maxW = v.musicFullscreen ? (float)v.screenW
                                           : (float)v.screenW * 0.95f;
            int coverW = media::musicCoverDisplayWidth(); // fcc.jpg→embeddedDisplayWidth
            if (maxW < 1.0f) maxW = (float)coverW;
            if (v.baseW < 1.0f)
                v.baseW = std::min((float)coverW, maxW);
            v.baseH = v.baseW * 9.0f / 16.0f;
        }
    }
}
