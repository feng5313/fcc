#pragma once
// ============================================================================
// fcc MPV Plugin — 音乐封面图片提取与浏览
// 从音乐文件中提取内嵌图片(ID3v2/FLAC/MP4/Vorbis/APE)，
// 扫描同目录图片文件，管理封面列表导航。
// 图片解码/显示完全由主体(host)提供 API 实现：
//   - 内嵌图片字节 → host decode_image_memory (统一解码管线)
//   - 目录图片文件 → host decode_image_file
// ============================================================================
#include <string>
#include <vector>
#include <cstdint>
#include <mutex>

// Plugin logging via host API (defined in mpv_plugin_impl.cpp)
void pluginLog(const char* fmt, ...);

// Get embedded fcc.jpg data from host (defined in mpv_plugin_impl.cpp)
// Returns true if data available, fills outData/outSize
bool getEmbeddedFccPng(const uint8_t** outData, int* outSize);

// ---- Host-provided image decoders (injected by mpv_plugin_impl at init) ----
// Both must be set before build()/resolveThumbnail() is used.
// decodeMem: host decode_image_memory — decode raw image bytes to RGBA
// decodeFile: host decode_image_file — decode an image file to RGBA
struct MusicCoverHostDecoders {
    bool (*decodeMem)(const uint8_t* data, int size, int maxDim,
                      uint8_t** outBuf, int* outW, int* outH,
                      int* outOrigW, int* outOrigH) = nullptr;
    bool (*decodeFile)(const char* path, int maxDim,
                       uint8_t** outBuf, int* outW, int* outH) = nullptr;
};

// Inject host decoder functions (called once from std_plugin_init)
void setMusicCoverHostDecoders(const MusicCoverHostDecoders& decoders);

/// #3115: 插件卸载/退出前回收封面后台预取线程（std_plugin_shutdown 调用，
/// 必须先于 FreeLibrary — 否则 DLL 静态析构后线程持已析构互斥 = UAF）
void musicCoverJoinBackground(int budgetMs = 3000);

class MusicCover {
public:
    /// 为音乐文件构建封面列表
    /// 返回列表总数（item 0 始终为 MPV 默认封面）
    int build(const std::string& musicPath);

    /// 导航到上/下一张封面，返回新索引
    int navigate(int direction);

    /// 导航到指定标签的封面（用于恢复上次查看的封面），返回是否成功
    bool navigateToLabel(const std::string& label);

    /// 导航到第一张音乐内嵌封面（排除 fcc.jpg），用于切歌时非fcc封面的自动选择
    /// 返回是否成功（无音乐内嵌封面时返回 false，保持当前选中不变）
    bool navigateToFirstMusicEmbedded();

    /// 重置（切歌时调用）
    void reset();

    /// 当前索引
    int index() const { return m_idx; }

    /// 总数
    int count() const { return (int)m_items.size(); }

    /// 当前音乐文件路径
    const std::string& lastPath() const { return m_lastPath; }

    /// Build generation counter (increments on every successful build, not early-return)
    uint32_t buildGen() const { return m_buildGen; }

    /// 当前标签
    const std::string& label() const;

    /// 跳转到指定索引（用于封面弹出框选择）
    bool select(int idx);

    /// 获取指定索引项的来源类型 (0=DEFAULT, 1=EMBEDDED, 2=DIRECTORY_FILE)
    int itemSourceAt(int idx) const;

    /// 获取指定索引项的标签
    const std::string& itemLabelAt(int idx) const;

    /// 加载外部文件作为封面（添加到列表末尾并选中）
    /// 返回 false 表示文件无法解码
    bool loadExternalFile(const std::string& path);

    /// 当前是否为 MPV 默认封面（非覆盖项）
    bool isDefault() const { return m_idx == 0; }

    /// 当前是否为外部目录文件
    bool isDirectoryFile() const;

    /// 当前封面源文件路径（仅 DIRECTORY_FILE 有效，否则返回空）
    const std::string& sourcePath() const;

    /// 访问指定索引项的原始数据/路径（供 resolveThumbnail 主体解码用）
    /// 返回 nullptr 表示索引越界或非 EMBEDDED/DIRECTORY_FILE 项
    const void* itemRawAt(int idx, int* outSize) const;
    const char* itemFilePathAt(int idx) const;

    /// 获取当前封面的 RGBA 像素（已解码）
    /// 返回 false 表示当前为默认项（主程序自行渲染 mpv/fcc.jpg）
    /// 像素数据生命周期：在下一次 navigate/build/reset 之前有效
    bool getPixels(const uint8_t** outPx, int* outW, int* outH);

    /// 获取当前封面的原始编码数据（JPEG/PNG字节）
    /// 仅 EMBEDDED 类型有效，返回指针生命周期同 getPixels
    /// 返回 false 表示当前封面无原始编码数据（如 DIRECTORY_FILE 或 DEFAULT）
    bool getRawData(const uint8_t** outData, int* outSize) const;

    /// 获取当前封面的指纹标识（用于快速判断两张封面是否相同）
    /// 相同图片数据 → 相同指纹；不同图片 → 不同指纹
    const std::string& fingerprint() const;

    /// #2269 当前封面像素是否尚未解码(后台预热判定; DEFAULT项恒false)
    bool currentNeedsDecode() const;

    /// #2269 后台线程预热解码当前封面(host解码器为thread_local单缓冲,线程安全)。
    /// 与 build/navigate/reset/getPixels 互斥(m_itemMtx), 立即返回不阻塞。
    void prefetchCurrentAsync();

    /// 缩略图解析结果（独立于播放态单例）
    struct ThumbResult {
        std::vector<uint8_t> rgba;
        int w = 0, h = 0;
        int origW = 0, origH = 0;
        bool ok = false;
    };

    /// 为任意音乐文件解析缩略图封面（使用临时实例，不触碰播放态）。
    /// 优先级: 音乐内嵌 cover → .fcc.json 保存标签 → 程序内嵌 fcc.jpg
    /// 缩略图解码降采样由主体 decode_image_memory(maxDim) 直接完成
    static ThumbResult resolveThumbnail(const std::string& musicPath,
                                        const std::string& savedLabel,
                                        int maxDim);

private:
    enum class Source { DEFAULT, EMBEDDED, DIRECTORY_FILE };

    struct Item {
        Source source = Source::DEFAULT;
        std::vector<uint8_t> rawData;   // EMBEDDED: 原始图片字节
        std::string filePath;           // DIRECTORY_FILE: 文件路径
        std::string itemLabel;
        // 惰性解码缓存
        std::vector<uint8_t> decodedRGBA;
        int decW = 0, decH = 0;
        bool decoded = false;
    };

    std::vector<Item> m_items;
    int m_idx = 0;
    std::string m_lastPath;
    std::string m_emptyLabel;
    std::string m_fingerprint;       // 缓存当前封面指纹（build/navigate 时更新）
    uint32_t m_buildGen = 0;
    // #2269 后台预解码互斥: 保护 m_items 结构变更(build/navigate/reset)与
    // ensureDecoded 解码写入(主线程getPixels/预热线程)不并发
    mutable std::mutex m_itemMtx;

    void buildEmbedded(const std::string& musicPath);
    void buildDirectory(const std::string& musicPath);
    bool ensureDecoded(Item& item);
    void updateFingerprint();  // 根据 m_idx 计算并缓存 m_fingerprint
    void resetLocked();        // #2269 无锁清空(调用方持有m_itemMtx)
};
