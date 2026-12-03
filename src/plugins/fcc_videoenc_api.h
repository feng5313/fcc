// ============================================================================
// fcc_videoenc_api.h — 视频编码插件专属 C ABI (fcc_videoenc_plugin.dll)
//
// 主体通过 VideoencFacade(见 src/capture_recorder.cpp) 懒加载本 DLL,
// GetProcAddress("fcc_videoenc_get_api") 取得 FccVideoEncApi 函数表。
//
// 职责: 硬件视频编码(H.264/HEVC/AV1, Media Foundation 硬件 MFT) + 进程音频
// 采集(WASAPI process loopback) + 音频编码(AAC for MP4 / Opus for WebM) +
// 封装(MP4: IMFSinkWriter; WebM: libwebm mkvmuxer, #2978)。
// 视频只走硬件编码器(MFT_ENUM_FLAG_HARDWARE); H.264 无硬编时回退系统软编 MFT,
// HEVC/AV1 仅硬件。
//
// 生命周期:
//   session_create()   — 启动音频采集线程, 打开输出文件(sink writer)
//   submit_video_frame() × N — 宿主主线程按设定帧率提交 BGRA 帧
//                        (内部队列拷贝, 满则丢最旧帧, 不阻塞)
//   stop_session()     — 停止采集, 排空编码器, 封装收尾(阻塞至完成)
//   session_destroy()  — 释放会话
//
// 线程: create/submit/stop/destroy 均由宿主主线程调用; 编码与音频采集
// 在插件内部线程。submit 返回后 bgra 缓冲可立即复用(内部已完成拷贝)。
// ============================================================================
#pragma once
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define FCC_VIDEOENC_API_VERSION 3

// 视频编码器选择(codec 值不变即 ABI 兼容; 旧插件对未知 codec 探测返回 0)
#define FCC_VCODEC_H264 0
#define FCC_VCODEC_HEVC 1
#define FCC_VCODEC_AV1 2  // #2978: AV1 编码 + WebM 容器(V_AV1 + A_OPUS 音轨)

// (#3001) 离线帧序列编码配置 — 宿主动画导出(编辑模式图层作为帧 → MP4/WebM)。
// 与录制会话的区别: 无实时队列(不丢帧)、无 WASAPI(音轨由宿主混音后传入)、
// 阻塞一次性完成、逐帧时长可变(时间轴由 durationsSec 累计)。
struct FccVideoEncOfflineCfg {
    uint32_t structSize;        // = sizeof(FccVideoEncOfflineCfg)
    int32_t codec;              // FCC_VCODEC_H264/HEVC(MP4) / AV1(WebM)
    int32_t srcW, srcH;         // 帧像素尺寸(>0)
    int32_t outW, outH;         // 0=按 srcW/srcH 取偶; 须偶数 16..7680x4320
                                // (src≠out 时信箱式缩放, 区域外补黑)
    int32_t fps;                // 名义帧率(码率/媒体类型); <=0=由帧序列时长推导
    int32_t quality;            // 1-100(bitrateKbps=0 时按质量推码率)
    int32_t bitrateKbps;        // 视频码率; 0=由 quality 推导
    int32_t gopFrames;          // 0 = 2 秒 GOP
    const float* pcmFloat;      // 音轨: float 立体声交织(NULL=无音轨)
    size_t pcmFrames;           // 音轨帧数(每帧=2样本)
    int32_t sampleRate;         // pcmFloat 采样率(pcmFloat==0 时忽略)
    int32_t audioBitrateKbps;   // AAC 码率; 0=192
    const char* outputPath;     // UTF-8 输出路径(.mp4 / .webm, 按 codec)
};

// session_stats 查询项
#define FCC_VSTAT_SUBMITTED 0  // 已提交视频帧数
#define FCC_VSTAT_ENCODED 1    // 已编码视频帧数
#define FCC_VSTAT_DROPPED 2    // 队列满丢弃帧数
#define FCC_VSTAT_AUDIO_MS 3   // 已采集音频毫秒数

struct FccVideoEncConfig {
    uint32_t structSize;        // = sizeof(FccVideoEncConfig)
    int32_t codec;              // FCC_VCODEC_H264 / HEVC / AV1(WebM)
    int32_t srcW, srcH;         // 启动锁定尺寸(提交的更大/更小尺寸会被回缩放至此)
    int32_t outW, outH;         // 目标输出尺寸(偶数; 源按信箱式适配)
    int32_t fps;                // 名义帧率(媒体类型用; 实际按提交时间戳)
    int32_t quality;            // 1-100 (bitrateKbps=0 时按质量推码率)
    int32_t bitrateKbps;        // 视频码率; 0=由 quality 推导
    int32_t gopFrames;          // 0 = 2 秒 GOP
    int32_t audioEnabled;       // 1 = 采集本进程音频(MP4→AAC / WebM→Opus A_OPUS)
    int32_t audioSampleRate;    // 0 = 设备混音格式采样率(通常 48000); AV1/WebM 固定 48000
    int32_t audioChannels;      // 2
    int32_t audioBitrateKbps;   // AAC / Opus 码率
    char outputPath[520];       // UTF-8 输出路径(.mp4 或 .webm, 按 codec)
};

struct FccVideoEncApi {
    int32_t version;

    // 硬件编码器探测(不创建会话): 1=可用 0=不可用
    int32_t (*hw_available)(int codec);
    // 硬件编码器友好名称(静态缓冲, 如 "NVIDIA GeForce RTX H.264 Encoder
    // MFT"); 不可用返回空串
    const char* (*hw_encoder_name)(int codec);

    // 创建录制会话(启动音频采集+打开文件)。失败返回 NULL,
    // 错误串经 session_error 不可得(无句柄), 见 hw_available 预检。
    void* (*session_create)(const struct FccVideoEncConfig* cfg);

    // 提交一帧 BGRA(内存序 B,G,R,A, 紧凑 stride=w*4)。
    // tsSec: 相对录制开始的秒数(首帧≈0)。返回 1=入队 0=失败(会话错误态)
    int32_t (*submit_video_frame)(void* session, const uint8_t* bgra,
                                  int32_t w, int32_t h, double tsSec);

    // 停止并封装收尾(阻塞; 排空队列+编码器+音频)。1=成功 0=失败
    int32_t (*stop_session)(void* session);

    // 最近一次错误(静态缓冲, UTF-8); 无错误返回空串
    const char* (*session_error)(void* session);

    // 会话统计: 视频提交/编码/丢弃帧数, 音频毫秒数(-1=无效)
    int64_t (*session_stats)(void* session, int32_t which);

    // 释放会话(须先 stop_session; 未停止则内部强制停止)
    void (*session_destroy)(void* session);

    // ── v2: GPU直通(#10886) — 零CPU回读, 纹理直投MF硬件编码器 ──
    // 传递宿主D3D11设备(session_create前调用一次): MF经IMFDXGIDeviceManager
    // 共享设备, MFT以D3D纹理输入; 设备开启多线程保护(编码线程并发用)。
    // 返回1=成功 0=失败(后续submit_video_texture不可用)
    int32_t (*set_d3d_device)(void* device);
    // 提交一帧NV12纹理(D3D11_USAGE_DEFAULT, 顶行序, 须创建于set_d3d_device
    // 同一设备; 纹理数组用subresourceIndex指定切片)。tex引用宿主持有,
    // submit返回后宿主在纹理重新写入前须保证编码器已消费(ring深度≥8)。
    // tsSec: 相对录制开始的秒数。返回 1=入队 0=失败
    int32_t (*submit_video_texture)(void* session, void* tex,
                                    int32_t subresourceIndex, int32_t w,
                                    int32_t h, double tsSec);
    // ── v2 追加 #10886 多GPU自动利用 ──
    // 1 = 硬件编码器在另一GPU(与set_d3d_device设备不同adapter, 按MFT实例
    // LUID自动选择): 跨adapter无法零拷贝(NV驱动实测拒绝NV12共享纹理创建,
    // D3D11规则opened资源仅可copy), 插件不注入device manager→MFT系统内存
    // 输入, 宿主走 submit_video_frame(BGRA CPU回读)路径;
    // 0 = 同GPU(零拷贝直投, submit_video_texture 路径)
    int32_t (*encoder_cross_adapter)(void* session);

    // ── v3 追加 #3001: 离线帧序列编码(宿主动画导出, 无实时队列) ──
    // frames: RGBA 紧凑帧(stride=w*4, 顶行序), durationsSec: 每帧时长。
    // 阻塞直至封装完成; progress 逐帧回报(0~1)。内部自成 MTA 线程跑 MF。
    // 返回 1=成功; 0=失败(err 填诊断, errBufSize≥256)。
    int32_t (*encode_frames)(const struct FccVideoEncOfflineCfg* cfg,
                             const uint8_t* const* frames, uint32_t frameCount,
                             const double* durationsSec,
                             void (*progress)(float, void*), void* progressUser,
                             char* err, int errBufSize);
};

// 插件DLL侧: 定义带 __declspec(dllexport); 主体侧仅声明消费。
#ifdef FCC_VIDEOENC_PLUGIN_BUILD
#define FCC_VIDEOENC_EXPORT __declspec(dllexport)
#else
#define FCC_VIDEOENC_EXPORT
#endif
FCC_VIDEOENC_EXPORT const struct FccVideoEncApi* fcc_videoenc_get_api(void);

#ifdef __cplusplus
}
#endif
