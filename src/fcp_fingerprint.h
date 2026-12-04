#pragma once
// ============================================================================
// fcp_fingerprint.h — (#3038风主令#15379) 图片指纹加密 — 预留接口(未实现)
//
// 语义: 在图像**像素内部**嵌入不可见水印指纹(防盗图/版权证明):
//   - embed: 以版权密钥+作品哈希生成鲁棒水印图案, 写入像素低位(空间域
//     DCT/量化嵌入路线)或频域系数, 目视不可辨;
//   - extract: 从(可能被裁剪/缩放/再压缩的)图像提取指纹并用公钥/密钥验证,
//     输出版权声明文本(Proof of Ownership)。
//
// 与 fcc 加密体系的关系(#3038): FCE1条目加密保护"数据不可见", 指纹水印
// 保护"显示后溯源" — 二者互补。未来实现时:
//   - embed 挂入保存管线(图层编码前, 全图合成域或主图层域);
//   - extract 挂入看图右键/校验RPC;
//   - 指纹记录存 security.bin 扩展段或 .fcc.json "fingerprint" 键。
//
// 当前为**接口预留**: 全部函数返回 not-implemented(false), 无调用方依赖。
// ============================================================================
#include <cstdint>
#include <string>
#include <vector>

namespace fcp {
namespace fingerprint {

// 指纹算法档位(实现时扩展; 0=未指定)
enum class Algo : uint8_t {
    None = 0,       // 未实现占位
    DctQim = 1,     // 计划: 8x8块DCT中频量化嵌入(Copyright/DM相关)
    RobustHash = 2, // 计划: perceptual hash + Ed25519签名(版权证明载荷)
};

struct EmbedRequest {
    Algo algo = Algo::None;
    std::string owner;        // 版权所有者标识(进指纹签名载荷)
    std::string secretKey;    // 嵌入密钥(与提取验证配对; 派生策略实现时定)
    float strength = 0.5f;    // 0..1 显著度↔鲁棒度权衡(实现参考)
};

struct ExtractResult {
    bool found = false;
    Algo algo = Algo::None;
    std::string owner;        // 提取到的版权标识(验签通过才填)
    bool signatureValid = false;
    float confidence = 0.f;   // 0..1 匹配置信度(实现参考)
};

// RGBA像素 → 嵌入不可见指纹(就地修改)。未实现返回false。
inline bool embed(const uint8_t* rgba, int w, int h, const EmbedRequest& req) {
    (void)rgba; (void)w; (void)h; (void)req;
    return false;   // TODO(#3038后续): 实现 DCT-QIM / RobustHash 嵌入
}

// RGBA像素 → 提取并验证指纹。未实现返回found=false。
inline ExtractResult extract(const uint8_t* rgba, int w, int h,
                             const std::string& verifyKey) {
    (void)rgba; (void)w; (void)h; (void)verifyKey;
    return ExtractResult{};   // TODO(#3038后续): 实现提取+验签
}

// 图像文件便捷版(解码→extract→释放)。未实现返回found=false。
inline ExtractResult extractFromFile(const std::string& path) {
    (void)path;
    return ExtractResult{};   // TODO(#3038后续): 走decodeFileDownsampled像素
}

}  // namespace fingerprint
}  // namespace fcp
