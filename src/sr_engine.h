#pragma once
// ============================================================================
// icc — EDSR 超分辨率引擎
// OpenCV DNN 加载 EDSR x4 模型，分块推理，后台异步处理
// 支持 CPU 和 CUDA 后端
// ============================================================================
#ifdef ICC_HAS_OPENCV

#include <opencv2/core.hpp>
#include <opencv2/dnn.hpp>
#include <string>
#include <atomic>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <queue>
#include <unordered_map>
#include <cstdint>

// ---- SR 请求 ----
struct SRRequest {
    std::string cacheKey;       // 唯一键: imagePath + region + level
    cv::Mat inputRegion;        // 输入图像区域 (BGR, float32 [0,1])
    int srLevel = 0;            // 当前SR级别 (0=原始)
    int srcX = 0, srcY = 0;     // 区域在源图中的位置 (像素)
    int srcW = 0, srcH = 0;     // 区域在源图中的大小 (像素)
    std::string imageSource;    // 源图路径
};

// ---- SR 结果 ----
struct SRResult {
    std::string cacheKey;
    cv::Mat output;             // 放大后的图像 (BGR, uint8)
    int srLevel = 0;
    int outW = 0, outH = 0;
    bool success = false;
};

// ---- SR 缓存条目 ----
struct SRCacheEntry {
    cv::Mat pixels;             // BGR uint8
    size_t sizeBytes = 0;
    uint64_t lastUsed = 0;
    int srLevel = 0;
};

// ============================================================================
// 超分辨率引擎
// ============================================================================
class SREngine {
public:
    static SREngine& instance();

    // 初始化：加载模型
    bool init(const std::string& modelPath, const std::string& gpuDevice,
              int tileSize, int tileOverlap);

    // 关闭
    void shutdown();

    // 提交异步SR请求（非阻塞）
    void submitRequest(const SRRequest& req);

    // 检查是否有完成的结果
    bool hasResult() const;

    // 取出结果（主线程调用，创建GL纹理）
    SRResult popResult();

    // 同步推理（测试用）
    cv::Mat upscaleSync(const cv::Mat& inputBGR);

    bool isReady() const { return m_netReady; }
    bool isBusy() const { return m_busy.load(); }
    bool hasPending() const;

    // ---- 缓存管理 ----
    // 查找缓存中是否已有结果
    bool hasCached(const std::string& key) const;
    // 获取缓存结果（返回引用，不拷贝）
    const cv::Mat* getCached(const std::string& key);
    // 添加到缓存
    void putCache(const std::string& key, const cv::Mat& pixels, int srLevel);
    // 清空当前图片的缓存
    void clearCacheForImage(const std::string& imageSource);
    // 清空所有缓存
    void clearAllCache();
    // 获取缓存大小（字节）
    size_t cacheSizeBytes() const;
    // 获取内存预算（字节）
    size_t memoryBudgetBytes() const;
    // 设置内存预算百分比
    void setMemoryPct(int pct);
    // LRU 驱逐
    void evictIfNeeded();

private:
    SREngine() = default;
    ~SREngine();

    cv::dnn::Net m_net;
    bool m_netReady = false;
    bool m_initialized = false;
    std::atomic<bool> m_busy{false};

    // 工作线程
    std::thread m_worker;
    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::queue<SRRequest> m_queue;
    std::queue<SRResult> m_results;
    std::atomic<bool> m_running{false};

    // 分块参数
    int m_tileSize = 128;
    int m_tileOverlap = 16;

    // 缓存
    std::unordered_map<std::string, SRCacheEntry> m_cache;
    mutable std::mutex m_cacheMutex;
    size_t m_cacheBytes = 0;
    size_t m_memoryBudgetBytes = 0;
    int m_memoryPct = 80;
    uint64_t m_cacheCounter = 0;

    // 内部方法
    void workerLoop();
    cv::Mat processRegion(const cv::Mat& inputBGR);
    cv::Mat processTile(const cv::Mat& tile);
    size_t estimateSystemMemory();
};

#endif // ICC_HAS_OPENCV
