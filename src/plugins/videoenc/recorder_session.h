// ============================================================================
// recorder_session.h — 录制会话编排
//
// 宿主(主线程): create → setD3dDevice(canary自检) →
//   submit_video_texture(NV12纹理, 主线程staging回读→内存NV12入队) × N → stop
//   或 submit_video_frame(BGRA, ts) × N → stop (回读不可用/BGRA路径)
// 内部: 帧队列(drop-oldest, 不阻塞主线程) + 编码线程(MTA: MFStartup/
//        编码器/sink 初始化 + 缩放→NV12→硬件编码→MP4)
//        + 音频线程(WASAPI loopback → 可选重采样 → MP4 AAC 流)
// ⚠ MFT 永不注入 D3D manager(#2311根因: 注入致 NVIDIA MFT 色度损坏)。
// ============================================================================
#pragma once
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "mp4_sink.h"
#include "mf_video_encoder.h"
#include "recorder_sink.h"
#include "wasapi_capture.h"
#include "../fcc_videoenc_api.h"

namespace videoenc {

// MFStartup 进程级引用计数(录制会话与离线编码共用, 见 recorder_session.cpp)
bool mfAddRef();
void mfRelease();

// 质量→码率映射(kbps; bpp 对数映射, 会话与离线编码共用同一口径)
int bitrateFromQuality(int q, int w, int h, int fps);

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
    int w = 0, h = 0;      // 入帧尺寸(录制期间可能被缩放, ≠锁定值时回缩放)
    int64_t ts100ns = 0;
    // (#2311修复) NV12直通帧(GPU合成帧主线程staging回读所得, 已是输出尺寸,
    // 编码线程跳过信箱缩放与BGRA→NV12转换直接submitNV12)
    bool nv12 = false;
};

class RecorderSession {
public:
    // 校验配置→启动编码线程(MF/编码器/sink 初始化)→启动音频。
    // 失败返回 nullptr(错误串在 fcc_videoenc_last_error)。
    static RecorderSession* create(const FccVideoEncConfig* cfg);
    ~RecorderSession();

    // #2311: 宿主D3D11设备(set_d3d_device传入; NV12 staging回读用;
    // 首次调用时做回读能力canary自检)。MFT永不注入manager(色度损坏根因)。
    static bool setD3dDevice(void* device);

    bool submitVideo(const uint8_t* bgra, int w, int h, double tsSec);
    // #2311修复: NV12纹理主线程staging回读→内存帧入队(须主线程调用,
    // 宿主exe在tickRecording主线程同步调用本接口)。纹理引用调用方持有,
    // 本方CopyResource+Map同步消费完成即返回。
    bool submitVideoTexture(struct ID3D11Texture2D* tex, int subresource,
                            int w, int h, double tsSec);
    // true=NV12 staging回读不可用(canary失败), 宿主应走BGRA CPU回读路径
    // (encoder_cross_adapter=1, exe侧既有降级分支)
    bool crossAdapter() const { return !s_nv12ReadbackOk; }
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
    // (#2311) NV12 staging回读能力自检: RTV清已知UV→staging拷贝→Map(0)
    // 按规范偏移(pitchY*H)读色度验证。失败→crossAdapter()=1宿主走BGRA路径。
    static bool probeNv12Readback(ID3D11Device* dev);

    // 配置(会话期固定)
    int codec_ = 0, srcW_ = 0, srcH_ = 0, outW_ = 0, outH_ = 0, fps_ = 30;
    int bitrate_ = 0, gopFrames_ = 0, audioBitrate_ = 192;
    int quality_ = 88;  // 面板「视频质量」1..100(AV1 质量模式等级, #2978)
    bool scaleNeeded_ = false;
    int fitW_ = 0, fitH_ = 0, dx0_ = 0, dy0_ = 0;  // 信箱式活动区
    bool audioEnabled_ = false;
    int audioSinkRate_ = 48000, captureRate_ = 48000;
    std::string outPath_;

    // 组件
    MfVideoEncoder enc_;
    // 封装器按 codec 选择: H.264/HEVC→Mp4Sink, AV1→WebmSink(#2978 WEBM)
    std::unique_ptr<RecorderSink> sink_;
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

    // (#2311) NV12 staging回读状态(静态: 设备级能力, setD3dDevice时自检一次)
    static bool s_nv12ReadbackOk;
    static bool s_nv12ReadbackChecked;
    // 回读staging纹理(主线程私有; 尺寸变化时重建)
    struct ID3D11Texture2D* rdStaging_ = nullptr;
    int rdW_ = 0, rdH_ = 0;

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
