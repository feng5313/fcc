// ============================================================================
// recorder_session.h — 录制会话编排
//
// 宿主(主线程): create → submit_video_frame(BGRA, ts) × N → stop
// 内部: 帧队列(drop-oldest, 不阻塞主线程) + 编码线程(MTA: MFStartup/
//        编码器/sink 初始化 + 缩放→NV12→硬件编码→MP4)
//        + 音频线程(WASAPI loopback → 可选重采样 → MP4 AAC 流)
// ============================================================================
#pragma once
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "mp4_sink.h"
#include "mf_video_encoder.h"
#include "wasapi_capture.h"
#include "../fcc_videoenc_api.h"

namespace videoenc {

// 双线性缩放坐标表(会话期固定)
struct ScaleTables {
    std::vector<int> x0, fx;  // 每目标列: 源列索引 + 权重(0-255)
    void build(int sw, int fw);
};

// 立体声 float 线性重采样(块间连续)
struct StereoResampler {
    double pos = 0;  // 下一输出样本的输入分数位置
    void reset() { pos = 0; }
    void process(const float* in, size_t nIn, double ratio,
                 std::vector<float>& out);
};

// 队列元素: BGRA 紧凑帧 + 入帧实际尺寸 + 100ns 时间戳(命名空间级)
struct QueuedFrame {
    std::vector<uint8_t> px;
    int w = 0, h = 0;  // 入帧尺寸(录制期间可能被缩放, ≠锁定值时回缩放)
    int64_t ts100ns = 0;
};

class RecorderSession {
public:
    // 校验配置→启动编码线程(MF/编码器/sink 初始化)→启动音频。
    // 失败返回 nullptr(错误串在 fcc_videoenc_last_error)。
    static RecorderSession* create(const FccVideoEncConfig* cfg);
    ~RecorderSession();

    bool submitVideo(const uint8_t* bgra, int w, int h, double tsSec);
    bool stop();  // 阻塞: 排空队列+编码器, 停音频, 封装收尾
    const std::string& error() const { return err_; }
    int64_t stats(int which) const;

private:
    RecorderSession() = default;
    void encoderThread();
    bool encodeOne(const struct QueuedFrame& f);
    // 入帧尺寸≠启动锁定值时全幅双线性回缩放(#10869; 编码线程专用, 表按尺寸缓存)
    bool rescaleToLock(const uint8_t* src, int sw, int sh);
    bool onEncodedSample(struct IMFSample* s);
    void onAudioPcm(const float* stereo, size_t nFrames);

    // 配置(会话期固定)
    int codec_ = 0, srcW_ = 0, srcH_ = 0, outW_ = 0, outH_ = 0, fps_ = 30;
    int bitrate_ = 0, gopFrames_ = 0, audioBitrate_ = 192;
    bool scaleNeeded_ = false;
    int fitW_ = 0, fitH_ = 0, dx0_ = 0, dy0_ = 0;  // 信箱式活动区
    bool audioEnabled_ = false;
    int audioSinkRate_ = 48000, captureRate_ = 48000;
    std::string outPath_;

    // 组件
    MfVideoEncoder enc_;
    Mp4Sink sink_;
    WasapiCapture audio_;
    ScaleTables scaleTx_;
    StereoResampler rs_;
    std::vector<float> resampBuf_;
    uint64_t audioFramesWritten_ = 0;

    // 帧队列(drop-oldest)
    std::mutex qMtx_;
    std::condition_variable qCv_;
    std::deque<QueuedFrame> queue_;
    static constexpr size_t kMaxQueue = 8;  // drop-oldest 上限

    // 编码线程与初始化握手
    std::thread encThread_;
    std::mutex initMtx_;
    std::condition_variable initCv_;
    std::atomic<bool> initDone_{false}, initOk_{false};
    std::atomic<bool> stopping_{false};
    std::atomic<bool> failed_{false};
    // MF 引用由会话持有(编码线程 Startup, 析构末尾 Shutdown) — 线程退出不得
    // 释放, 否则 MFShutdown 早于 sink finalize(MF_E_SHUTDOWN)
    bool mfHeld_ = false;

    // 中间缓冲(编码线程私有)
    std::vector<uint8_t> scaled_;  // 信箱画布(BGRA, 初始黑)
    std::vector<uint8_t> nv12_;

    // 运行时入帧尺寸回缩放(#10869): 目标=启动锁定 srcW_×srcH_
    int rsSw_ = 0, rsSh_ = 0;   // 表缓存对应入帧尺寸(变化时重建)
    ScaleTables rsTx_, rsTy_;   // X/Y 双线性坐标表
    std::vector<uint8_t> rescaleBuf_;

    // 统计与时间戳链
    std::atomic<int64_t> submitted_{0}, encoded_{0}, dropped_{0};
    std::deque<int64_t> pendingTs_;  // 已投帧时间戳 FIFO(输出样本兜底)
    int64_t lastOutTs_ = -1;

    std::string err_;
};

}  // namespace videoenc
