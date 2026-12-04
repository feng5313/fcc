#pragma once
// ============================================================================
// svg_geom.h — fcc 矢量曲线 → SVG path 几何转换（#3037 #15372 SVG对等转换）
//
// 纯数学零依赖（不依赖 curve.cpp/render backend），供 editorBuildSvgDocument
// 导出链与单测直用。核心: centripetal Catmull-Rom(fcc 采样口径, curve.cpp::
// catmullRomCentripetal)每段是三次 Hermite 曲线 ⇒ 与三次贝塞尔**精确等价**:
//   dP(0)/dt = dt1·m1, dP(1)/dt = dt1·m2  (dt1=|p2-p1|, m=对侧弦/(节点距和))
//   B1 = P1 + dt1·m1/3,  B2 = P2 - dt1·m2/3
// 导出 C 命令与 fcc GPU 渲染逐位同几何(重采样无损), 替代旧版 M/L 折线化。
// ============================================================================
#include <string>
#include <vector>

namespace svggeom {

struct DPt { double x = 0.0, y = 0.0; };

// 一段 centripetal CR(p0→p1→[p2]→p3, 参数 t∈[0,1] 过 p1..p2) → 三次贝塞尔
// 控制点 b0..b3(精确)。退化保护同 curve.cpp: 重合锚点弦距下限 1e-9。
void crSegToBezier(const DPt& p0, const DPt& p1, const DPt& p2, const DPt& p3,
                   DPt out[4]);

// 锚点序列(归一化或任意坐标) → SVG path d 命令串(M..C..Z / M..L..) 或控制点表。
// closed: 环形段(同 sampleClosedCurve); open: 端点镜像外推虚拟控制点(同
// sampleOpenCurve)。直线退化段(相邻重合锚点=尖角结构)输出 L(保零偏差)。
// scale=坐标→SVG px 乘数(归一化×画布)。precision: 小数位。
std::string crAnchorsToSvgPath(const std::vector<DPt>& anchors, bool closed,
                               double scale, int precision = 2);

// 自测: 锚点集经 crAnchorsToSvgPath 的贝塞尔控制点表与逐段 crSegToBezier
// 一致性 + 与 centripetal CR 采样最大偏差(理论=0, float容差内)。返回最大偏差。
double selfTestMaxDeviation(const std::vector<DPt>& anchors, bool closed);

} // namespace svggeom
