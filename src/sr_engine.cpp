// ============================================================================
// icc — EDSR 超分辨率引擎实现
// OpenCV DNN 加载 EDSR x4 模型，分块推理，后台异步处理
// ============================================================================
#ifdef ICC_HAS_OPENCV

#include "sr_engine.h"
#include "log.h"

#ifdef _WIN32
#include <windows.h>
#include <psapi.h>
#pragma comment(lib, "psapi.lib")
#else
#include <sys/sysinfo.h>
#endif

#include <algorithm>
#include <cmath>

SREngine& SREngine::instance() {
    static SREngine inst;
    return inst;
}

SREngine::~SREngine() {
    shutdown();
}

size_t SREngine::estimateSystemMemory() {
#ifdef _WIN32
    MEMORYSTATUSEX memInfo;
    memInfo.dwLength = sizeof(MEMORYSTATUSEX);
    GlobalMemoryStatusEx(&memInfo);
    return (size_t)memInfo.ullTotalPhys;
#else
    struct sysinfo info;
    sysinfo(&info);
    return (size_t)info.totalram * info.mem_unit;
#endif
}

void SREngine::setMemoryPct(int pct) {
    m_memoryPct = pct;
    size_t sysMem = estimateSystemMemory();
    m_memoryBudgetBytes = (size_t)((double)sysMem * pct / 100.0);
    dbgPrint("[SR] 内存预算: %.1f GB (%d%% 系统内存)\n",
             m_memoryBudgetBytes / 1073741824.0, pct);
}

bool SREngine::init(const std::string& modelPath, const std::string& gpuDevice,
                    int tileSize, int tileOverlap) {
    if (m_initialized) return true;

    std::lock_guard<std::mutex> lk(m_mutex);

    try {
        // 尝试加载 ONNX 模型
        dbgPrint("[SR] 加载模型: %s\n", modelPath.c_str());
        m_net = cv::dnn::readNetFromONNX(modelPath);
        if (m_net.empty()) {
            dbgPrint("[SR] 模型加载失败\n");
            return false;
        }

        // 设置后端：尝试 CUDA，失败则用 CPU
        // OpenCV DNN CUDA 需要特定编译的OpenCV
        bool cudaOk = false;
        try {
            m_net.setPreferableBackend(cv::dnn::DNN_BACKEND_CUDA);
            m_net.setPreferableTarget(cv::dnn::DNN_TARGET_CUDA);
            // 测试推理确认 CUDA 可用
            cv::Mat testImg(tileSize, tileSize, CV_8UC3, cv::Scalar(128));
            cv::Mat testFloat;
            testImg.convertTo(testFloat, CV_32F, 1.0 / 255.0);
            cv::Mat testBlobInput = cv::dnn::blobFromImage(testFloat);
            m_net.setInput(testBlobInput);
            cv::Mat testOut = m_net.forward();
            cudaOk = true;
            dbgPrint("[SR] CUDA 后端可用 (请求GPU: %s)\n", gpuDevice.c_str());
        } catch (const cv::Exception& e) {
            cudaOk = false;
            dbgPrint("[SR] CUDA 不可用 (GPU '%s')，回退到 CPU: %s\n", gpuDevice.c_str(), e.what());
        }

        if (!cudaOk) {
            m_net.setPreferableBackend(cv::dnn::DNN_BACKEND_OPENCV);
            m_net.setPreferableTarget(cv::dnn::DNN_TARGET_CPU);
        }

        m_tileSize = tileSize;
        m_tileOverlap = tileOverlap;
        m_netReady = true;
        m_initialized = true;

        // 启动工作线程
        m_running = true;
        m_worker = std::thread(&SREngine::workerLoop, this);

        // 初始化内存预算
        setMemoryPct(m_memoryPct);

        dbgPrint("[SR] 引擎初始化成功 (tile=%d overlap=%d)\n", tileSize, tileOverlap);
        return true;
    } catch (const cv::Exception& e) {
        dbgPrint("[SR] 初始化异常: %s\n", e.what());
        return false;
    }
}

void SREngine::shutdown() {
    m_running = false;
    m_cv.notify_all();
    if (m_worker.joinable()) m_worker.join();
    m_netReady = false;
    m_initialized = false;
    clearAllCache();
}

// ---- 分块推理 ----
cv::Mat SREngine::processTile(const cv::Mat& tile) {
    // tile: BGR float32 [0,1]
    // EDSR 输入: [1,3,H,W] float32
    cv::Mat blob = cv::dnn::blobFromImage(tile);
    m_net.setInput(blob);
    cv::Mat out = m_net.forward();

    // out: [1,3,H*4,W*4] → 转回 Mat (HWC float32)
    // 使用 dnn::imagesFromBlob 提取
    std::vector<cv::Mat> outImgs;
    cv::dnn::imagesFromBlob(out, outImgs);
    if (!outImgs.empty()) return outImgs[0];

    // 手动提取 (fallback)
    int outH = out.size[2];
    int outW = out.size[3];
    float* srcData = (float*)out.data;
    cv::Mat outMat(outH, outW, CV_32FC3);
    for (int c = 0; c < 3; c++) {
        cv::Mat channel(outH, outW, CV_32F, srcData + c * outH * outW);
        cv::insertChannel(channel, outMat, c);
    }
    return outMat;
}

cv::Mat SREngine::processRegion(const cv::Mat& inputBGR) {
    // inputBGR: BGR uint8
    // 转为 float32 [0,1]
    cv::Mat inputFloat;
    inputBGR.convertTo(inputFloat, CV_32F, 1.0 / 255.0);

    int inH = inputFloat.rows;
    int inW = inputFloat.cols;

    // 小图直接推理
    if (inH <= m_tileSize && inW <= m_tileSize) {
        cv::Mat result = processTile(inputFloat);
        cv::Mat outUint8;
        result.convertTo(outUint8, CV_8U, 255.0);
        return outUint8;
    }

    // 分块处理
    int ts = m_tileSize;
    int ov = m_tileOverlap;
    int scale = 4; // EDSR x4
    int outH = inH * scale;
    int outW = inW * scale;
    int oov = ov * scale;

    // 累积输出和权重
    cv::Mat outputAcc(outH, outW, CV_32FC3, cv::Scalar(0, 0, 0));
    cv::Mat weightAcc(outH, outW, CV_32F, cv::Scalar(0));

    // 创建 Hann 窗口（用于分块平滑过渡，消除拼接缝）
    auto makeTileWeight = [&](int h, int w) -> cv::Mat {
        cv::Mat w_(h, w, CV_32F, cv::Scalar(1.0f));
        int fade = std::min(oov, std::min(h, w) / 2);
        if (fade > 0) {
            for (int i = 0; i < fade; i++) {
                float t = 0.5f * (1.0f - std::cos((float)(i + 1) / fade * CV_PI));
                for (int y = 0; y < h; y++) {
                    if (i < w) {
                        w_.at<float>(y, i) *= t;
                        w_.at<float>(y, w - 1 - i) *= t;
                    }
                }
                for (int x = 0; x < w; x++) {
                    if (i < h) {
                        w_.at<float>(i, x) *= t;
                        w_.at<float>(h - 1 - i, x) *= t;
                    }
                }
            }
        }
        return w_;
    };

    for (int y = 0; y < inH; y += ts - ov) {
        for (int x = 0; x < inW; x += ts - ov) {
            int tw = std::min(ts, inW - x);
            int th = std::min(ts, inH - y);
            if (tw < 8 || th < 8) break;

            cv::Mat tile = inputFloat(cv::Rect(x, y, tw, th)).clone();
            bool needCrop = false;
            if (tw < ts || th < ts) {
                cv::Mat padded(ts, ts, CV_32FC3, cv::Scalar(0, 0, 0));
                tile.copyTo(padded(cv::Rect(0, 0, tw, th)));
                tile = padded;
                needCrop = true;
            }

            cv::Mat tileOut = processTile(tile);

            if (needCrop) {
                tileOut = tileOut(cv::Rect(0, 0, tw * scale, th * scale)).clone();
            }

            // 输出中的位置
            int ox = x * scale, oy = y * scale;
            int ow = std::min(tw * scale, outW - ox);
            int oh = std::min(th * scale, outH - oy);

            cv::Rect outRoi(ox, oy, ow, oh);
            cv::Mat tileOutCropped = tileOut(cv::Rect(0, 0, ow, oh));
            cv::Mat tileWeight = makeTileWeight(oh, ow);

            // 加权累加: outputAcc += tileOut * weight; weightAcc += weight
            // 使用 split/merge 按通道处理
            cv::Mat weighted;
            cv::merge(std::vector<cv::Mat>{
                tileWeight.clone(), tileWeight.clone(), tileWeight.clone()
            }, weighted);
            cv::multiply(tileOutCropped, weighted, weighted);
            cv::add(outputAcc(outRoi), weighted, outputAcc(outRoi));
            cv::add(weightAcc(outRoi), tileWeight, weightAcc(outRoi));
        }
    }

    // 归一化: output = outputAcc / weightAcc (逐像素)
    // 扩展 weightAcc 到 3 通道
    cv::Mat weight3;
    cv::merge(std::vector<cv::Mat>{weightAcc, weightAcc, weightAcc}, weight3);
    cv::Mat weightSafe;
    cv::max(weight3, 1e-8f, weightSafe);
    cv::divide(outputAcc, weightSafe, outputAcc);

    // 转为 uint8
    cv::Mat outputUint8;
    outputAcc.convertTo(outputUint8, CV_8U, 255.0);
    return outputUint8;
}

// ---- 同步推理 ----
cv::Mat SREngine::upscaleSync(const cv::Mat& inputBGR) {
    if (!m_netReady) return cv::Mat();
    return processRegion(inputBGR);
}

// ---- 工作线程 ----
void SREngine::workerLoop() {
    while (m_running) {
        SRRequest req;
        {
            std::unique_lock<std::mutex> lk(m_mutex);
            m_cv.wait(lk, [&] { return !m_queue.empty() || !m_running; });
            if (!m_running) break;
            req = m_queue.front();
            m_queue.pop();
        }

        m_busy = true;
        auto t0 = std::chrono::steady_clock::now();

        SRResult result;
        result.cacheKey = req.cacheKey;
        result.srLevel = req.srLevel;

        // 检查缓存
        {
            std::lock_guard<std::mutex> ck(m_cacheMutex);
            auto it = m_cache.find(req.cacheKey);
            if (it != m_cache.end()) {
                result.output = it->second.pixels.clone();
                result.outW = result.output.cols;
                result.outH = result.output.rows;
                result.success = true;
                it->second.lastUsed = ++m_cacheCounter;
                m_busy = false;
                std::lock_guard<std::mutex> lk(m_mutex);
                m_results.push(result);
                continue;
            }
        }

        try {
            // 输入是 float32 [0,1] BGR
            // 转回 uint8
            cv::Mat inputUint8;
            req.inputRegion.convertTo(inputUint8, CV_8U, 255.0);
            cv::Mat out = processRegion(inputUint8);
            result.output = out;
            result.outW = out.cols;
            result.outH = out.rows;
            result.success = !out.empty();

            auto t1 = std::chrono::steady_clock::now();
            double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
            dbgPrint("[SR] 推理完成: %s %dx%d → %dx%d (%.0fms)\n",
                     req.cacheKey.c_str(), req.inputRegion.cols, req.inputRegion.rows,
                     result.outW, result.outH, ms);
        } catch (const cv::Exception& e) {
            dbgPrint("[SR] 推理异常: %s\n", e.what());
            result.success = false;
        }

        // 放入缓存
        if (result.success) {
            putCache(req.cacheKey, result.output, req.srLevel);
        }

        m_busy = false;

        // 推送结果
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            m_results.push(result);
        }
    }
}

// ---- 请求管理 ----
void SREngine::submitRequest(const SRRequest& req) {
    std::lock_guard<std::mutex> lk(m_mutex);
    // 去重：队列中已有相同key的请求则跳过
    std::queue<SRRequest> filtered;
    while (!m_queue.empty()) {
        auto& f = m_queue.front();
        if (f.cacheKey != req.cacheKey) filtered.push(f);
        m_queue.pop();
    }
    m_queue = std::move(filtered);
    m_queue.push(req);
    m_cv.notify_one();
}

bool SREngine::hasResult() const {
    std::lock_guard<std::mutex> lk(const_cast<std::mutex&>(m_mutex));
    return !m_results.empty();
}

SRResult SREngine::popResult() {
    std::lock_guard<std::mutex> lk(m_mutex);
    if (m_results.empty()) return SRResult();
    SRResult r = m_results.front();
    m_results.pop();
    return r;
}

bool SREngine::hasPending() const {
    std::lock_guard<std::mutex> lk(const_cast<std::mutex&>(m_mutex));
    return !m_queue.empty();
}

// ---- 缓存管理 ----
bool SREngine::hasCached(const std::string& key) const {
    std::lock_guard<std::mutex> lk(const_cast<std::mutex&>(m_cacheMutex));
    return m_cache.find(key) != m_cache.end();
}

const cv::Mat* SREngine::getCached(const std::string& key) {
    std::lock_guard<std::mutex> lk(m_cacheMutex);
    auto it = m_cache.find(key);
    if (it == m_cache.end()) return nullptr;
    it->second.lastUsed = ++m_cacheCounter;
    return &it->second.pixels;
}

void SREngine::putCache(const std::string& key, const cv::Mat& pixels, int srLevel) {
    std::lock_guard<std::mutex> lk(m_cacheMutex);
    size_t sz = pixels.total() * pixels.elemSize();
    // 如果已存在，更新
    auto it = m_cache.find(key);
    if (it != m_cache.end()) {
        m_cacheBytes -= it->second.sizeBytes;
    }
    SRCacheEntry entry;
    entry.pixels = pixels;
    entry.sizeBytes = sz;
    entry.lastUsed = ++m_cacheCounter;
    entry.srLevel = srLevel;
    m_cache[key] = std::move(entry);
    m_cacheBytes += sz;
    evictIfNeeded();
}

void SREngine::clearCacheForImage(const std::string& imageSource) {
    std::lock_guard<std::mutex> lk(m_cacheMutex);
    for (auto it = m_cache.begin(); it != m_cache.end(); ) {
        // cacheKey 以 imageSource 为前缀
        if (it->first.find(imageSource) == 0) {
            m_cacheBytes -= it->second.sizeBytes;
            it = m_cache.erase(it);
        } else {
            ++it;
        }
    }
    dbgPrint("[SR] 清除缓存: %s (剩余 %.1f MB)\n", imageSource.c_str(), m_cacheBytes / 1048576.0);
}

void SREngine::clearAllCache() {
    std::lock_guard<std::mutex> lk(m_cacheMutex);
    m_cache.clear();
    m_cacheBytes = 0;
}

size_t SREngine::cacheSizeBytes() const {
    std::lock_guard<std::mutex> lk(const_cast<std::mutex&>(m_cacheMutex));
    return m_cacheBytes;
}

void SREngine::evictIfNeeded() {
    // 调用者必须持有 m_cacheMutex
    while (m_cacheBytes > m_memoryBudgetBytes && !m_cache.empty()) {
        // 找到 LRU 条目
        uint64_t minLast = UINT64_MAX;
        std::string minKey;
        for (auto& [k, v] : m_cache) {
            if (v.lastUsed < minLast) {
                minLast = v.lastUsed;
                minKey = k;
            }
        }
        auto it = m_cache.find(minKey);
        if (it != m_cache.end()) {
            m_cacheBytes -= it->second.sizeBytes;
            m_cache.erase(it);
            dbgPrint("[SR] LRU 驱逐: %s\n", minKey.c_str());
        }
    }
}

#endif // ICC_HAS_OPENCV
