// PSD/PSB 解码器 — 基于 3rd/psd_sdk (MolecularMatters, BSD-2-Clause)
// 提供: 扁平合成图解码(优先PS内嵌合成图) / 图层级解析 / PSD图层→FCP图层转换
// 支持: RGB/灰度/CMYK, 8/16/32位深, 图层透明度/可见性/像素蒙版, PSB大文档
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace fcp {
struct FcpDocument;
}

namespace psdc {

// 探测 PSD/PSB 文件签名 "8BPS"
bool isPsdData(const uint8_t* data, size_t size);

// 扁平解码: 优先内嵌合成图(含PS混合模式渲染结果), 无合成图时由图层正常合成
bool decodePsdRGBA(const uint8_t* data, size_t size,
                   std::vector<uint8_t>& outRGBA, int& outW, int& outH,
                   std::string* err = nullptr);

// 单个图层(RGBA8, 已应用像素蒙版; opacity/visible为图层属性)
struct PsdLayerData {
    std::string name;        // UTF-8 图层名
    float opacity = 1.0f;    // 0..1
    bool visible = true;     // 含父组链可见性
    int offX = 0, offY = 0;  // 图层左上角在画布中的位置(可为负/越界)
    int w = 0, h = 0;
    std::vector<uint8_t> rgba;  // w*h*4
};

// 图层文档(图层列表 bottom-up, 与 FcpDocument 一致)
struct PsdLayerDocument {
    int canvasW = 0, canvasH = 0;
    std::vector<PsdLayerData> layers;
    std::string sourceName;  // 源文件名(无路径, 可空)
};

// 图层级完整解析(.psd/.psb); 无图层的扁平PSD返回true但layers为空
bool loadPsdLayers(const uint8_t* data, size_t size,
                   PsdLayerDocument& outDoc, std::string* err = nullptr);

// PSD图层文档 → FCP图层文档(小图层+offX/offY模式, 供fcc保真转码)
// 无图层时返回false
bool psdToFcpDocument(const PsdLayerDocument& psd, fcp::FcpDocument& outDoc);

} // namespace psdc
