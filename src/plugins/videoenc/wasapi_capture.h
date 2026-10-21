// ============================================================================
// wasapi_capture.h — 进程音频采集 (WASAPI loopback)
//
// 优先进程 loopback(AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK,
// Win10 2004+): 只采集本进程(mpv 音乐/视频播放)音频, 不混入其他应用。
// 不可用时回退系统 loopback(默认播放设备混音)。
//
// 输出: float32 交错立体声 @ 设备混音采样率, 经回调逐块送出
// (回调在插件音频线程执行, 由宿主会话写入 MP4 音频流)。
// ============================================================================
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <functional>
#include <string>
#include <atomic>

namespace videoenc {

class WasapiCapture {
public:
    // 预查默认渲染端点混音格式(会话初始化sink音频流需先知采样率)
    static bool queryMixRate(int* rate, int* channels);

    // onPcm: stereo 交错 float 块; ts100ns = 相对采集开始的 100ns 时间戳
    using PcmCb = std::function<void(const float* stereo, size_t nFrames,
                                     int64_t ts100ns)>;

    bool start(const PcmCb& cb, std::string* err);
    void stop();
    bool running() const { return running_.load(); }
    int sampleRate() const { return rate_; }
    // 已送出总帧数(统计用, 任意线程读)
    uint64_t framesOut() const { return framesOut_.load(); }
    // 实际模式: "process-loopback" / "system-loopback"
    const std::string& mode() const { return mode_; }

private:
    void threadLoop();

    struct Impl;  // COM 接口细节隔离
    Impl* impl_ = nullptr;
    std::atomic<bool> running_{false};
    std::atomic<uint64_t> framesOut_{0};
    int rate_ = 48000;
    std::string mode_;
    PcmCb cb_;
};

}  // namespace videoenc
