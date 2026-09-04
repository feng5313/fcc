#pragma once
// ============================================================================
// selftest_runner.h — CLI 自测入口 (纯 CPU, 无 UI/GPU 依赖)
// 供 main_dx11.cpp --avif-selftest / --fcp-selftest 调用
// ============================================================================
#include <string>
#include "i18n.h"  // 自测输出i18n: _() 包装 (selftest文件共用此头, 单点引入)

// AVIF 编解码自测: 静态有损/无损、动画序列(跨帧)、探测、硬件检测
// #1624: 本体已剥离进 webm 插件; 主体经门面转发(缺插件=明确失败)
int avifSelftestHostMain(const std::string& workDir);

// FCP 格式自测: 动画fcp往返 + 多层(>64有损q95 / ≤64无损精确)
// 返回失败数 (0=全通过)
int fcpSelftestMain(const std::string& workDir);

// FCP 动画播放器自测: 帧序列/起播/子集/插值/内存帧源/静态判定
// 返回失败数 (0=全通过)
int fcpAnimSelftestMain(const std::string& workDir);

// WebM(AV1) 编解码自测: 编码往返(硬编优先回退软编)/探测/变长帧时长
// 返回失败数 (0=全通过)
int webmSelftestMain(const std::string& workDir);

// 文本编码自动检测自测 (#1603): BOM/UTF-8验证/系统ANSI转换/DBCS校验/清洗/磁盘往返
// 返回失败数 (0=全通过)
int encodingSelftestMain(const std::string& workDir);

// 自动匹配轮廓算法自测 (#1695): 合成图像边缘吸附精度/属性继承/失败路径
// 返回失败数 (0=全通过)
int contourFitSelftestMain(const std::string& workDir);

// 线框合并/去重布尔运算自测 (#1702): 并集/差集/类型过滤/覆盖删除/分裂
// 返回失败数 (0=全通过)
int curveBoolSelftestMain(const std::string& workDir);

// 手绘复杂曲线精确拟合自测 (#8262): 拐点计数/精确匹配偏差/尖角4锚结构/
// 乱线≤256收敛/addCurveFromFreehand分支集成
// 返回失败数 (0=全通过)
int curveFitSelftestMain(const std::string& workDir);

// 水面mask排除其他线框自测 (#1717/#8125): 正片并集/挖除/反相挖孔/签名失效
// 纯CPU (复用 collectSlotPolys/rasterizePolys, 跳过DX11纹理); 实现位于
// fx_curve_mask.cpp (FCC_USE_DX11 保护) — 仅 DX11 构建可调用
// 返回失败数 (0=全通过)
namespace fxcurvemask {
int fxMaskSelftestMain(const std::string& workDir);
}

// #1694 v10 树林/草地 GPU Compute Shader 识别自测: headless D3D11 跑
// cs_recog_a/b 全管线, 物理数据曲线数值校验 + trees-grasses.png 叠加导出
// 返回失败数 (0=全通过)
int swayRecogGpuSelftestMain(const std::string& workDir);

// FBX 加载/蒙皮/骨骼动画/软渲染自测 (#1773): ufbx解析/权重归一/动画帧差异/
// 裁剪稳定/性能/材质/错误处理+播放器端到端
// 返回失败数 (0=全通过)
int fbxSelftestMain(const std::string& workDir);
