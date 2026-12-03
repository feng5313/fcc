#pragma once

#include <atomic>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

// 宽窄/路径编码转换（含 utf8ToPath）— 全局唯一定义。
// 原「fs::path utf8ToPath(const std::string&)」声明删除，调用点经此 using 无感迁移。
#include "str_convert.h"
using fcc::utf8ToPath;

namespace fs = std::filesystem;

struct ImageEntry {
    fs::path path;
    int naturalW = 0;
    int naturalH = 0;
    bool loaded = false;       // 尺寸已知
    bool loadFailed = false;
    // 多页文件(插件格式)的逐页虚拟条目: >=0=该文件第 page 页(0-based);
    // -1=普通物理文件条目。path 恒为物理文件路径(不带页后缀), 解码/
    // 纹理缓存键由调用方以 "#pN" 后缀唯一化(同文件不同页不共用缓存)。
    int page = -1;
};

// (#3002风主令) source 串 → (物理路径, 页号): 多页虚拟条目的 source = 物理路径 +
// "#pN"(N=0-based真实页号)。凡用 source 做文件IO/扩展名分派/文档探测(解码、动画
// 探测、元数据读取、画布标记读取)必须先剥离页键, 否则路径打不开/扩展名误判。
// 返回 true=含页键(page>=0); false=普通条目(realPath=source, page=-1)。
bool splitSourcePageKey(const std::string& source, std::string& realPath, int& page);

class ImageList {
public:
    ImageList();
    ~ImageList();
    ImageList(const ImageList&) = delete;
    ImageList& operator=(const ImageList&) = delete;

    // 主线程只放入输入文件（或目录里立刻找到的一张）以便尽快显示；
    // 同目录全量枚举 + 名称逻辑排序在后台完成，经 pollAsyncSort 应用。
    void build(const fs::path& inputPath);

    // 仅加载单个文件，不扫描同目录（用于无参数启动内嵌图片）
    void buildSingle(const fs::path& inputPath);

    /// 主线程每帧调用：若后台扫描/排序完成则替换列表（按路径保持当前项与已加载尺寸）
    /// @return true 表示列表已更新
    bool pollAsyncSort();

    bool empty() const { return entries.empty(); }
    size_t size() const { return entries.size(); }

    static bool isImageFile(const fs::path& p);
    static bool isVideoFile(const fs::path& p);
    static bool isMusicFile(const fs::path& p);
    /// FBX 3D 模型（缩略图管线走 renderFbxThumbnail 软渲染, 非图像解码）
    static bool isFbxFile(const fs::path& p);

    /// 控制视频文件是否视为"图片"加入列表
    /// MPV插件不可用时应设为 false
    static void setIncludeVideos(bool v) { s_includeVideos = v; }
    static bool includeVideos() { return s_includeVideos; }

    /// 控制音乐文件是否加入列表
    /// 根据命令行参数类型决定
    static void setIncludeMusic(bool v) { s_includeMusic = v; }
    static bool includeMusic() { return s_includeMusic; }

    /// 音乐独占模式：仅音乐文件加入列表（不包含图片/视频）
    /// 命令行参数为音乐文件时启用
    static void setMusicOnly(bool v) { s_musicOnly = v; }
    static bool musicOnly() { return s_musicOnly; }

    /// --always-clothes: 列表只收静止图（排除视频/音乐/动图 GIF）
    static void setClothOnlyImages(bool v) { s_clothOnlyImages = v; }
    static bool clothOnlyImages() { return s_clothOnlyImages; }

    /// 是否可作为全图布料展示（静止图；非视频/音乐/GIF）
    static bool isClothEligible(const fs::path& p);

    int currentIndex() const { return currentIdx; }
    int setCurrentIndex(int idx);

    // ── 条目快照 (#2923 多页格式预览条通用数据源) ──
    // 拷贝当前全部条目的 (source 串, 页号) + 当前索引。source 含 "#pN"
    // 页键(多页虚拟条目)或物理路径(普通条目, page=-1)。主线程同步执行
    // (宿主 v49 get_viewer_entries 经 mainThreadSync 路由后调用本方法)。
    struct EntryInfo {
        std::string source;
        int page = -1;
    };
    std::vector<EntryInfo> snapshotEntries(int* outCurrentIdx) const;

    // ── 文件列表排序模式（#12470 预览条右键「排序」菜单）──
    // 列表条目的物理顺序即胶片条/预读(图片 preloadOrder、视频
    // prefetchNeighborMedia 的 cur±1)/导航的顺序 — 重排 entries 后
    // 一切"邻近文件"判断自动跟随新序。
    enum class SortMode { Name = 0, Time = 1, Type = 2, Size = 3 };
    int  sortMode() const { return m_sortMode; }
    bool sortAscending() const { return m_sortAscending; }
    /// 设置排序模式并按新模式重排（当前项按路径锚定，同文件新下标）。
    /// 主线程调用即刻生效；其他线程调用转为请求，由主线程 pollAsyncSort
    /// 下一帧应用（同 navigate_to 的 deferredNavigateAbs 模式）。
    /// 模式同时持久化到该目录的 .fcc_cache/fcc.json（下次打开同目录沿用）。
    void setSortMode(int mode, bool ascending);

    // 获取上一张/下一张索引（循环环绕），跳过小图
    int nextIndex(int direction) const;

    // 越界安全访问 — 空列表/后台重排切图瞬态 + currentIdx 残留旧值时
    //   entries[idx] 无检查越界会解引用垃圾 rep 指针(→SEH AV, 帧中止
    //   画面停留旧帧)。无效 idx 返回空条目不崩溃,
    //   并经 entryOobDiag 限流打印定位调用方。
    const ImageEntry& entry(int idx) const {
        if (idx >= 0 && idx < (int)entries.size())
            return entries[idx];
        entryOobDiag(idx);
        static const ImageEntry kEmptyEntry{};
        return kEmptyEntry;
    }
    ImageEntry& entry(int idx) {
        if (idx >= 0 && idx < (int)entries.size())
            return entries[idx];
        entryOobDiag(idx);
        // thread_local 哑条目: 各线程并发无效写互不干扰; 无效索引的写入直接丢弃
        static thread_local ImageEntry kDummyEntry{};
        return kDummyEntry;
    }

    const std::string& source(int idx) const {
        if (idx >= 0 && idx < (int)sources.size())
            return sources[idx];
        entryOobDiag(idx);
        static const std::string kEmptySource;
        return kEmptySource;
    }

    // 加载后设置图像尺寸
    void setDimensions(int idx, int w, int h);

    // 检查 idx 处图片相对于参考像素数是否为"小图"
    bool isSmall(int idx, long long refPixels) const;

    // 预加载优先级列表：按从 currentIdx 循环距离排序的索引
    std::vector<int> preloadOrder(int maxCount) const;

    // 删除指定索引的条目，返回新的当前索引
    // 如果删除的是当前项，当前索引指向下一项（或回绕）
    int removeAt(int idx);

    /// 文件改名（磁盘文件已重命名后调用）：原位更新条目 path 与 source
    /// 字符串，索引/尺寸等状态保持不变（不触发列表重排）
    void renameAt(int idx, const fs::path& newPath);

    /// 增量添加目录中匹配插件扩展名的文件（v4）
    /// extraExts: 额外支持的扩展名列表（如 ".heic", ".avif"）
    /// inputDir: 要扫描的目录
    /// 按 isImageFile 当前模式校验（尊重 musicOnly / clothOnly / MPV 开关，
    /// 同 addFile）——音乐模式不收插件图片/视频格式（如 .webm）
    /// 返回新增的文件数
    int addPluginFiles(const fs::path& inputDir, const std::vector<std::string>& extraExts);

    /// 检查是否已包含某个路径（去重用）
    bool contains(const fs::path& p) const;

    /// 运行期添加单个媒体文件到列表（如编辑器「另存为」产出的新文件）。
    /// 按 isImageFile 当前模式校验（尊重 musicOnly / clothOnly / MPV 开关），
    /// 去重后追加并按 Explorer 逻辑序重排（快速 provisional 排序立即生效，
    /// 与 addPluginFiles 相同的 startAsyncSortOnly 后台精排）。必须主线程调用。
    /// @return true 表示新条目已加入
    bool addFile(const fs::path& p);

    /// 按路径定位列表索引(与contains/applyPaths同一normPathKey归一化:
    /// weakly_canonical+小写+分隔符统一), 正/反斜杠/相对路径均可匹配。
    /// 找不到返回-1。主线程调用(列表可能被异步排序重排)。
    int indexOfPath(const fs::path& p) const;

private:
    void cancelAsyncList();
    /// entry()/source() 越界访问诊断 — 限流打印(仅前8次), 定位越界调用方
    void entryOobDiag(int idx) const;
    /// 后台：枚举 dir 内媒体 + Explorer/逻辑排序
    void startAsyncScanAndSort(fs::path dir);
    /// 后台：仅对已有 paths 做 Explorer/逻辑排序（不重新枚举）
    void startAsyncSortOnly(fs::path dir, std::vector<fs::path> files);
    /// 用 paths 重建列表；复用同路径条目的尺寸等状态；按路径保持 current
    bool applyPaths(const std::vector<fs::path>& paths);
    /// setSortMode 的属主线程执行体（更新状态并按需触发后台重排）
    void applySortMode(int mode, bool ascending);
    /// 目录级排序持久化 {dir}/.fcc_cache/fcc.json（sortMode/sortAscending）：
    /// build/buildSingle 载入（同目录再开沿用上次排序），applySortMode 落盘。
    /// 均主线程调用；文件缺失/损坏回退默认（名称升序），只读卷写入失败仅记日志。
    void loadDirSortSpec(const fs::path& dir);
    void saveDirSortSpec() const;

    std::vector<ImageEntry> entries;
    std::vector<std::string> sources;  // EUI-NEO 图像源的绝对路径字符串
    int currentIdx = 0;
    fs::path m_dir;           // 列表所属目录（embedded/虚拟路径为空=不持久化）
    int m_sortMode = 0;           // SortMode::Name — 主线程读写
    bool m_sortAscending = true;  // 主线程读写
    std::thread::id m_ownerTid{}; // 构造线程=属主线程（主线程）
    // 非属主线程（lua worker等）发起的排序请求：主线程 pollAsyncSort 消费
    std::atomic<int> m_reqSortMode{-1};
    std::atomic<bool> m_reqSortAsc{true};
    static bool s_includeVideos;  // 默认 true（向后兼容）
    static bool s_includeMusic;   // 默认 false，按命令行参数类型决定
    static bool s_musicOnly;      // 默认 false，音乐独占模式
    static bool s_clothOnlyImages; // --always-clothes：仅静止图

    // 后台扫描/排序结果（shared_ptr 可安全 detach）
    struct AsyncListState {
        std::atomic<uint64_t> gen{0};
        std::mutex mu;
        std::vector<fs::path> pending;
        std::atomic<bool> ready{false};
        // 排序 spec（主线程写，后台线程排序时读 → 扫描中改排序即刻生效）
        std::atomic<int> sortMode{0};   // ImageList::SortMode
        std::atomic<bool> sortAsc{true};
        // 目录扫描（发现文件的线程）运行中：避免 sort-only 重排打断它
        // （gen bump 会丢弃扫描线程尚未发布的文件发现）
        std::atomic<bool> scanning{false};
    };
    std::shared_ptr<AsyncListState> m_list = std::make_shared<AsyncListState>();
    std::thread m_listThread;
};
