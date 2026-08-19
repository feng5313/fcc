#pragma once
// ============================================================================
// avif_codec.h — AVIF/AV1 编解码封装 (libavif + libaom 本地静态库)
//
// 功能:
// - RGBA 静态图解码/编码 (quality 1-100; 100+losslessQP0 = 无损)
// - AVIF 序列(动画)解码: 逐帧 RGBA + 帧时长
// - AVIF 序列(动画)编码: 跨帧压缩 (AV1 inter-frame, keyframeInterval)
// - AV1 硬件编解码自适应检测 (Windows: MF AV1 MFT / D3D11VA)
//   libavif+libaom 为软件路径; 硬件路径用于 libavif 不可用/系统硬解更快场景
// ============================================================================
#include <cstdint>
#include <string>
#include <vector>

namespace avifc {

// ============================================================================
// 硬件能力检测 (惰性一次性检测, 线程安全)
// ============================================================================
enum class HwAvail { Unknown = 0, Yes, No };

// 系统存在 AV1 硬件解码器 (D3D11VA/MF)
HwAvail hwDecodeAvail();
// 系统存在 AV1 硬件编码器 (MF: Intel/AMD/NVIDIA AV1 MFT)
HwAvail hwEncodeAvail();
// 最近一次硬件检测的描述 (诊断日志用)
const char* hwDetectorName();
// 强制重新检测 (仅测试用)
void hwDetectRefresh();
// #7285: 后台预热硬件检测 — MFTEnumEx加载驱动耗时~2s, 不能挡首帧解码;
// 启动早期调用一次, 检测就绪前 hwDecode/hwEncodeAvail()=Unknown(调用方按无硬解处理)
void hwDetectPrewarmAsync();

// #7291: "AV1硬件能力具备但AV1 Video Extension未装"检测(保存fcp提示安装用)
// true = GPU有AV1硬件能力(检测到AV1硬件编码MFT)但无可用AV1解码MFT(扩展未装)
// → 安装扩展后可激活硬解; false = 不需要提示(已装/无硬件能力/检测未就绪)
bool hwAv1ExtMissing();

// ============================================================================
// 探测: 字节是否为 AVIF/HEIF 容器 (ftyp box + avif/avis 品牌)
// ============================================================================
bool isAvifData(const uint8_t* data, size_t size);
// #1586: 检测AVIF/HEIF容器是否含alpha辅助项("alph"4CC标识)
// 用于硬解前判别: MF AV1 MFT无alpha通道, 含alpha必须走软解
bool avifHasAlphaTag(const uint8_t* data, size_t size);
// 静态+序列通用探测: 返回 false 表示不是 AVIF
bool probeSize(const uint8_t* data, size_t size, int& outW, int& outH, uint32_t* outFrameCount = nullptr);

// ============================================================================
// 静态图解码: AVIF → RGBA8
// 返回 false = 失败 (err 填充诊断信息)
// ============================================================================
bool decodeRGBA(const uint8_t* data, size_t size,
                std::vector<uint8_t>& outRGBA, int& outW, int& outH,
                std::string* err = nullptr);

// ============================================================================
// 动画解码: AVIF 序列 → 所有帧 RGBA (按解码序, 已含 alpha 合成帧快照)
// ============================================================================
struct AnimFrame {
    std::vector<uint8_t> rgba;
    int w = 0, h = 0;
    double durationSec = 0.1; // 本帧时长
};
bool decodeAnimFrames(const uint8_t* data, size_t size,
                      std::vector<AnimFrame>& outFrames,
                      std::string* err = nullptr);

// 限定帧数解码(#7272渐进式秒开): 只解码前 maxFrames 帧
// (maxFrames<=0 或超过实际帧数 = 全部解码, 等价 decodeAnimFrames)
// onFrame: 逐帧回调(可选; 硬解路径每帧完成即回调, 渐进播放即时交付;
//   回调返回false=中止解码)
bool decodeAnimFramesLimited(const uint8_t* data, size_t size, int maxFrames,
                             std::vector<AnimFrame>& outFrames,
                             std::string* err = nullptr,
                             bool (*onFrame)(int, const AnimFrame&, void*) = nullptr,
                             void* userData = nullptr);

// ============================================================================
// #7314: 流式动画解码器 — 解码器实例驻留, 逐帧取像(渐进播放管线用)
// 硬解可用走MF AV1 MFT驻留(逐样本喂), 否则libavif逐帧NextImage
// 每帧返回立即交付, 不等全序列解码完 → 动画即刻开播
// ============================================================================
class AnimFrameStream {
public:
    AnimFrameStream();
    ~AnimFrameStream();
    // 打开字节流(解析容器); 返回false=失败
    // forceSoftware: true=强制libavif软解驻留(渐进播放管线用; MF MFT硬解
    // 流式受dav1d DRAIN限制不可逐帧驻留, 由调用方按场景选择)
    bool open(const uint8_t* data, size_t size, std::string* err = nullptr,
              bool forceSoftware = false);
    // 顺序取下一帧; false=结束或失败(不再可用)
    bool next(AnimFrame& out);
    // 总帧数(open后可知; 0=未知)
    int frameCount() const;
private:
    struct Impl;
    Impl* m_impl = nullptr;
};

// ============================================================================
// 序列解码缓存(跨模块共享, fcp动画秒开): 定义在fcp_anim_player.cpp
// 同一条目数据(zip缓冲内指针+大小+哈希判别)只解码一次
// ============================================================================
bool seqDecodeCached(const uint8_t* data, size_t size,
                     std::vector<AnimFrame>& out);
void seqCachePut(const uint8_t* data, size_t size,
                 const std::vector<AnimFrame>& frames);

// ============================================================================
// 静态图编码: RGBA8 → AVIF
// quality: 1-100 (libavif quality); lossless=true 时 quality=100 且 QP=0
// speed: 1-10 (10=最快; 默认 6 平衡)
// ============================================================================
std::vector<uint8_t> encodeRGBA(const uint8_t* rgba, int w, int h,
                                int quality = 90, bool lossless = false,
                                int speed = 6);

// ============================================================================
// 动画编码: 多帧 RGBA → AVIF 序列 (跨帧压缩)
// frames/durations 帧数必须一致; durations 单位秒
// quality/lossless/speed 同静态编码; keyframeInterval: 关键帧最大间隔
// 返回空 vector = 失败
// ============================================================================
std::vector<uint8_t> encodeAnimFrames(const std::vector<const uint8_t*>& frames,
                                      const std::vector<double>& durationsSec,
                                      int w, int h,
                                      int quality = 90, bool lossless = false,
                                      int speed = 6, int keyframeInterval = 1);

// libavif 版本串 (诊断/测试)
const char* versionString();

} // namespace avifc
