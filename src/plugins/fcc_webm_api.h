// ============================================================================
// fcc_webm_api.h — fcc_webm_plugin.dll 专属 ABI
//
// webm/AVIF 编解码、webm 播放、音轨混音均由本插件提供。
// 主体通过 WebmFacade 懒加载本 DLL, GetProcAddress("fcc_webm_get_api")
// 取得本结构。C ABI, 与编译器内部类型无耦合(全部 POD/裸指针)。
//
// 生命周期:
//   - DLL 卸载(exe退出)前不得再调用任何函数
//   - Player 句柄: player_create/destroy 配对; 所有 player_* 可跨线程
//     调用同一句柄是未定义行为(约束: 仅主线程)
//   - encode/mix/probe 均线程安全(无共享状态)
// ============================================================================
#pragma once
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define FCC_WEBM_API_VERSION 3

// ---- 探测 ----
// WebM容器探测(EBML+DocType); 返回1=是
int  wv_is_webm(const uint8_t* data, size_t size);
// 探测视频轨尺寸/帧数; 返回1=成功
int  wv_probe_size(const uint8_t* data, size_t size,
                   int* outW, int* outH, uint32_t* outFrameCount);
// 是否含音频轨(1=有, 智能路由: 有音轨→MPV)
int  wv_has_audio_track(const uint8_t* data, size_t size);

// ---- 编码 ----
// 帧指针+时长数组 → WebM(AV1) 字节。out 为插件 malloc 的缓冲, 由
// wv_free_buffer 释放。quality 1-100。
// audioOpus/audioCount/opusHead: 可选 A_OPUS 音轨(NULL=无音轨);
//   每包字节 {ptr,len}, opusHeadLen 必须 19。
// loopTotalSec>0: 循环展开(只编码基础周期, muxer 周期复用)。
// 返回1=成功(err填诊断)。
int  wv_encode_anim(const uint8_t* const* frames, const double* durs,
                    uint32_t frameCount, int w, int h, int quality,
                    const uint8_t* const* audioPkts, const size_t* audioLens,
                    uint32_t audioCount,
                    const uint8_t* opusHead, size_t opusHeadLen,
                    double audioStartSec, double loopTotalSec,
                    void (*progress)(float, void*), void* progressUser,
                    uint8_t** out, size_t* outSize, char* err, int errBufSize);
void wv_free_buffer(uint8_t* buf);
// 最近一次编码后端描述("hw-mf-av1"/"aom-sw")
const char* wv_last_encoder();

// ---- 音频混音 ----
// AudioTrig 的 C 投影; data 字节由调用方持有(函数内只读)。
typedef struct WvAudioTrig {
    double startSec;
    const uint8_t* data;
    size_t dataSize;
    const char* name;        // UTF-8 可空
    int frameLevel;          // 帧级条目(循环时每周期重触发)
    int loopDefining;        // '*'前缀(定义总时长)
} WvAudioTrig;
// trigs 数组(内容只读, 但 pcm48k 缓存写入需要可写 → 传拷贝)
// 输出 opus 包数组: *outPkts=插件malloc的 uint8_t* 数组(outCount个, 每个
// 由 wv_free_buffer 释放), *outArr=该数组本身的缓冲(wv_free_buffer)。
// opusHead 出参19字节。返回1=成功。
int  wv_mix_audio(const WvAudioTrig* trigs, uint32_t trigCount,
                  double animEndSec,
                  uint8_t*** outPkts, size_t** outLens, uint32_t* outCount,
                  uint8_t* outOpusHead19, double* outTotalSec,
                  char* err, int errBufSize);
// 同一时间轴规则混音, 直出 48kHz/2ch/16bit 交织 PCM(不编码) — MP4(AAC)导出用。
// *outPcm = 插件 malloc(outFrames*2) 缓冲(wv_free_buffer 释放);
// outFrames = 立体声帧数。无有效音频 → 返回1且 *outFrames=0(主体降级纯视频)。
int  wv_mix_audio_pcm(const WvAudioTrig* trigs, uint32_t trigCount,
                      double animEndSec, uint8_t** outPcm, size_t* outFrames,
                      double* outTotalSec, char* err, int errBufSize);

// ---- 全帧解码(静态图/转换用) ----
// WebM(AV1) → 帧序列。输出平铺: 每帧 w*h*4 RGBA。
// *outFrames = malloc 的 uint8_t* 数组(frameCount个), 每个由 wv_free_buffer
// 释放; 数组本身也 wv_free_buffer。durs 出参 malloc 的 double 数组(随数组
// 缓冲一起释放: 帧数组的第 frameCount 个槽位存 durs 缓冲, 语义见实现注释)。
int  wv_decode_frames(const uint8_t* data, size_t size,
                      uint8_t*** outFrames, double** outDurs,
                      uint32_t* outCount, int* outW, int* outH,
                      char* err, int errBufSize);

// ---- 播放器句柄(预解码内存播放) ----
typedef void* WvPlayer;
WvPlayer wv_player_create();
void     wv_player_destroy(WvPlayer p);
// 异步加载(立即返回; 完成后 wv_player_is_loading()=0)
int      wv_player_load_async(WvPlayer p, const char* pathUtf8);
int      wv_player_is_loading(WvPlayer p);
int      wv_player_is_loaded(WvPlayer p);
void     wv_player_abort_load(WvPlayer p);
void     wv_player_unload(WvPlayer p);
// update(dt): 返回1=有新帧(需重新上传纹理)
int      wv_player_update(WvPlayer p, double dtSec);
const uint8_t* wv_player_frame_rgba(WvPlayer p);
int      wv_player_width(WvPlayer p);
int      wv_player_height(WvPlayer p);
int      wv_player_is_animated(WvPlayer p);
void     wv_player_reset(WvPlayer p);
void     wv_player_set_paused(WvPlayer p, int paused);
int      wv_player_is_paused(WvPlayer p);
void     wv_player_set_speed(WvPlayer p, double s);
double   wv_player_get_speed(WvPlayer p);
void     wv_player_set_loop(WvPlayer p, int loop);
int      wv_player_is_looped(WvPlayer p);
double   wv_player_duration(WvPlayer p);
double   wv_player_position(WvPlayer p);
void     wv_player_seek(WvPlayer p, double sec);
void     wv_player_step_frame(WvPlayer p, int dir);
int      wv_player_current_frame(WvPlayer p);
int      wv_player_total_frames(WvPlayer p);
// 静态探测(读文件头): AV1且无音轨=1(内置看图播放器路由)
int      wv_is_av1_no_audio_file(const char* pathUtf8);

// ============================================================================
// AVIF/AV1 编解码组 (avif_static/libaom 一并由本插件提供)
// 命名前缀 av_; C ABI; 内存约定同上(输出缓冲 wv_free_buffer 释放)
// ============================================================================
// 字节是否AVIF容器(ftyp+avif/avis品牌; 纯字节逻辑, 插件导出保语义一致)
int  av_is_avif_data(const uint8_t* data, size_t size);
// 容器是否含alpha辅助项("alph" 4CC)
int  av_has_alpha_tag(const uint8_t* data, size_t size);
// 探测尺寸/帧数; 返回1=成功
int  av_probe_size(const uint8_t* data, size_t size,
                   int* outW, int* outH, uint32_t* outFrameCount);
// 静态图解码 AVIF→RGBA8 (out/outSize 为插件malloc缓冲)
int  av_decode_rgba(const uint8_t* data, size_t size,
                    uint8_t** out, size_t* outSize, int* outW, int* outH,
                    char* err, int errBufSize);
// 帧回调: 返回0=中止解码 (C ABI, 主体可桥 std::function)
typedef int (*AvFrameCb)(int idx, const uint8_t* rgba, int w, int h,
                         double durSec, void* user);
// 动画解码(可限定帧数+逐帧回调); 输出平铺帧数组(每帧 w*h*4):
// *outFrames=malloc的uint8_t*数组(frameCount个, 各自wv_free_buffer),
// 数组本身也 wv_free_buffer; *outDurs=malloc的double数组(wv_free_buffer)
int  av_decode_anim(const uint8_t* data, size_t size, int maxFrames,
                    uint8_t*** outFrames, double** outDurs, uint32_t* outCount,
                    int* outW, int* outH,
                    AvFrameCb onFrame, void* onFrameUser,
                    char* err, int errBufSize);
// 静态编码 RGBA8→AVIF (quality 1-100; lossless非0=无损; speed 1-10)
int  av_encode_rgba(const uint8_t* rgba, int w, int h, int quality,
                    int lossless, int speed,
                    uint8_t** out, size_t* outSize);
// 动画编码 多帧RGBA→AVIF序列(跨帧压缩; keyframeInterval<=0=0)
int  av_encode_anim(const uint8_t* const* frames, const double* durs,
                    uint32_t frameCount, int w, int h, int quality,
                    int lossless, int speed, int keyframeInterval,
                    uint8_t** out, size_t* outSize);
// libavif版本串
const char* av_version_string();

// ---- AV1 硬件能力 (值: 0=Unknown 1=Yes 2=No) ----
// 后台预热检测(MFTEnumEx加载驱动~2s, 不阻塞; 就绪前查询=Unknown)
void av_hw_prewarm_async(void);
// 强制同步重新检测(CLI convert路径用)
void av_hw_detect_refresh(void);
int  av_hw_decode_avail(void);
int  av_hw_encode_avail(void);
// GPU有AV1硬件编码能力但解码扩展未装(提示安装AV1 Video Extension)
int  av_hw_av1_ext_missing(void);
// 最近检测描述(诊断)
const char* av_hw_detector_name(void);

// ---- 流式动画解码器句柄(驻留解码器实例, 渐进播放管线) ----
// open: 解析容器+选路径(硬解可用且未强制软解→MF MFT驻留; 否则libavif驻留)
//   forceSoftware非0=强制软解驻留
typedef void* AvStream;
AvStream av_stream_open(const uint8_t* data, size_t size,
                        int forceSoftware, char* err, int errBufSize);
int     av_stream_next(AvStream s, uint8_t** outRgba, int* outW, int* outH,
                       double* outDurSec); // 0=结束/失败
int     av_stream_frame_count(AvStream s);
void    av_stream_close(AvStream s);


// ABI 版本入口
typedef struct FccWebmApi {
    uint32_t version;
    int  (*is_webm)(const uint8_t*, size_t);
    int  (*probe_size)(const uint8_t*, size_t, int*, int*, uint32_t*);
    int  (*has_audio_track)(const uint8_t*, size_t);
    int  (*encode_anim)(const uint8_t* const*, const double*, uint32_t,
                        int, int, int,
                        const uint8_t* const*, const size_t*, uint32_t,
                        const uint8_t*, size_t, double, double,
                        void(*)(float, void*), void*,
                        uint8_t**, size_t*, char*, int);
    void (*free_buffer)(uint8_t*);
    const char* (*last_encoder)();
    int  (*mix_audio)(const WvAudioTrig*, uint32_t, double,
                      uint8_t***, size_t**, uint32_t*,
                      uint8_t*, double*, char*, int);
    int  (*decode_frames)(const uint8_t*, size_t,
                          uint8_t***, double**, uint32_t*, int*, int*,
                          char*, int);
    WvPlayer (*player_create)();
    void     (*player_destroy)(WvPlayer);
    int      (*player_load_async)(WvPlayer, const char*);
    int      (*player_is_loading)(WvPlayer);
    int      (*player_is_loaded)(WvPlayer);
    void     (*player_abort_load)(WvPlayer);
    void     (*player_unload)(WvPlayer);
    int      (*player_update)(WvPlayer, double);
    const uint8_t* (*player_frame_rgba)(WvPlayer);
    int      (*player_width)(WvPlayer);
    int      (*player_height)(WvPlayer);
    int      (*player_is_animated)(WvPlayer);
    void     (*player_reset)(WvPlayer);
    void     (*player_set_paused)(WvPlayer, int);
    int      (*player_is_paused)(WvPlayer);
    void     (*player_set_speed)(WvPlayer, double);
    double   (*player_get_speed)(WvPlayer);
    void     (*player_set_loop)(WvPlayer, int);
    int      (*player_is_looped)(WvPlayer);
    double   (*player_duration)(WvPlayer);
    double   (*player_position)(WvPlayer);
    void     (*player_seek)(WvPlayer, double);
    void     (*player_step_frame)(WvPlayer, int);
    int      (*player_current_frame)(WvPlayer);
    int      (*player_total_frames)(WvPlayer);
    int      (*is_av1_no_audio_file)(const char*);
    // ---- v2: AVIF/AV1 编解码组 ----
    int  (*av_is_avif_data)(const uint8_t*, size_t);
    int  (*av_has_alpha_tag)(const uint8_t*, size_t);
    int  (*av_probe_size)(const uint8_t*, size_t, int*, int*, uint32_t*);
    int  (*av_decode_rgba)(const uint8_t*, size_t,
                           uint8_t**, size_t*, int*, int*, char*, int);
    int  (*av_decode_anim)(const uint8_t*, size_t, int,
                           uint8_t***, double**, uint32_t*, int*, int*,
                           AvFrameCb, void*, char*, int);
    int  (*av_encode_rgba)(const uint8_t*, int, int, int, int, int,
                           uint8_t**, size_t*);
    int  (*av_encode_anim)(const uint8_t* const*, const double*, uint32_t,
                           int, int, int, int, int, int, uint8_t**, size_t*);
    const char* (*av_version_string)();
    void (*av_hw_prewarm_async)();
    void (*av_hw_detect_refresh)();
    int  (*av_hw_decode_avail)();
    int  (*av_hw_encode_avail)();
    int  (*av_hw_av1_ext_missing)();
    const char* (*av_hw_detector_name)();
    AvStream (*av_stream_open)(const uint8_t*, size_t, int, char*, int);
    int  (*av_stream_next)(AvStream, uint8_t**, int*, int*, double*);
    int  (*av_stream_frame_count)(AvStream);
    void (*av_stream_close)(AvStream);
    // ---- v3 追加 #3001: 混音直出 PCM(48k/2ch/16bit, MP4 AAC 音轨) ----
    int  (*mix_audio_pcm)(const WvAudioTrig*, uint32_t, double,
                          uint8_t**, size_t*, double*, char*, int);
} FccWebmApi;

// 插件DLL侧: 定义带 __declspec(dllexport); 主体侧仅声明消费。
// 用宏统一: 构建插件DLL时定义 FCC_WEBM_PLUGIN_BUILD。
#ifdef FCC_WEBM_PLUGIN_BUILD
#define FCC_WEBM_EXPORT __declspec(dllexport)
#else
#define FCC_WEBM_EXPORT
#endif
FCC_WEBM_EXPORT const FccWebmApi* fcc_webm_get_api(void);

#ifdef __cplusplus
}
#endif
