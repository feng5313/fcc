#pragma once
// ============================================================================
// fx_cpu.h — 调光调色/滤镜/美颜 + 线框覆盖光栅化的 CPU 实现
//
// GPU shader(adjust_ps / blur_ps / beauty_smooth_ps / beauty_adjust_ps /
// poly_coverage_ps)的逐像素等价移植, 供无 GPU 场景(缩略图生成、FCP 内嵌缩略图)
// 产出与看图/编辑侧一致的最终画面。语义以 shader 为准, 不做近似简化。
// (哈希类效果噪声值不逐位相同 — 本就随机, 视觉等价)
// ============================================================================
#include <cstdint>
#include <vector>
#include <utility>

#include "fcp_format.h"  // fcp::FcpAdjustVals

namespace fxcpu {

// 调色范围来源层(线框/蒙版)描述: 画布空间光栅化与 alpha 强度直通共用
// 数据指针指向调用方持有的图层缓冲(本次调用期内有效)
struct RangeSource {
    std::string fccType;                 // normal|mask|curve|curve-text
    int w = 0, h = 0;                    // 层像素尺寸(蒙版内容)
    int offX = 0, offY = 0;              // 层在画布上的放置坐标(左上角)
    bool inverted = false;               // 层级反相(fcc_mask_invert, 仅线框层)
    std::string curves;                  // fcc_curves锚点串(线框层优先)
    const std::vector<uint8_t>* eraseMask = nullptr;  // 线框层回退位图(1字节/像素)
    const std::vector<uint8_t>* rgba = nullptr;       // 蒙版层内容(alpha=强度)
    // (#2921) 矢量图线框层: 隐式像素蒙版=rgba(保存的矢量渲像素)alpha直通,
    // 无rgba回退eraseMask; 不走锚点光栅化(渲染语义已含反相/挖孔/非闭合)
    bool vectorMode = false;
};

// 效果链(顺序同 renderer.cpp fcpGpuCompositeLayers): blur → adjust → beautySmooth → beautyAdjust
// src/dst = w*h*4 RGBA, src!=dst; a 全默认时只把 src 原样写入 dst
void applyEffectChain(const uint8_t* src, uint8_t* dst, int w, int h,
                      const fcp::FcpAdjustVals& a);

// 多边形解析覆盖光栅化(poly_coverage_ps.hlsl 闭式梯形积分+绕组累积)
// pts = 扁平像素坐标(x,y)*n; out = cw*ch 覆盖字节(0..255)
void polygonCoverage(const std::vector<float>& pts, int cw, int ch,
                     std::vector<uint8_t>& out);

// 线框锚点集 → 画布空间覆盖(语义同 editor::rasterizeCurveAnchorsToRT 的GPU产物:
// CR采样8段/弧 + isRect直角化 + 面积降序组合, I组=挖孔) — 无GPU缩略图烘焙用
// anchors = 归一化锚点组; out = canvasW*canvasH 覆盖字节; 全无效返回 false
bool curveAnchorsCoverage(const std::vector<std::vector<std::pair<float, float>>>& anchors,
                          const std::vector<char>& isRect,
                          const std::vector<char>& isInverted,
                          int canvasW, int canvasH, std::vector<uint8_t>& out);

// 调色范围并集蒙版(画布空间, 语义同 buildMaskUnionRTFromData + maskUnionPass MAX):
// 线框层=锚点实时光栅化(无锚点回退eraseMask) + 层级反相; 蒙版层=RGBA alpha直通;
// 层放置范围外不贡献(取0)。out = canvasW*canvasH; 无任何有效来源返回 false
bool buildRangeMask(const std::vector<RangeSource>& refs, int canvasW, int canvasH,
                    std::vector<uint8_t>& out);

// (#13677) 单文件待起效调色参数: 读 {dir}/.fcc_cache/{文件名}.fcc.json 的 "adjust"
// (键表同 editor::adjustDataToJson) → FcpAdjustVals。返回 false=无参数/文件不存在
bool adjustFromSidecar(const std::string& imagePath, fcp::FcpAdjustVals& out);

// (#13683/#13686) sidecar 决定画面的显示状态全集: "adjust"(调色/滤镜/美颜) +
// "rotation"(看图旋转, 度, 正值顺时针同 renderer/image_ops) + "flipH"(左右翻转)。
// out.any=任一存在 → 缩略图必须按这些状态出图，不能直解原始像素
struct SidecarVisual {
    fcp::FcpAdjustVals adj;
    float rotationDeg = 0.f;
    bool flipH = false;
    bool any = false;
};
bool sidecarVisualState(const std::string& imagePath, SidecarVisual& out);

// (#13686) 按看图侧语义烘焙旋转+水平翻转进 RGBA 缓冲(同 curve.cpp normalizedToScreen:
// 先绕中心顺时针 rotDeg，再镜像屏幕 x；y 向下)。输出画布=旋转包围盒，画外填黑。
// 返回 false=无需变换(rotDeg==0 且 !flipH)，buf 不变
bool rotateFlipRGBA(std::vector<uint8_t>& buf, int& w, int& h, float rotDeg, bool flipH);

}  // namespace fxcpu
