// ============================================================================
// svg_geom.cpp — centripetal Catmull-Rom → SVG path(三次贝塞尔) 精确转换
// (#3037 #15372) 实现口径与 curve.cpp::catmullRomCentripetal 逐位对应:
//   dt0/dt1/dt2=弦距(下限1e-9), m1=(p2-p0)/(dt0+dt1), m2=(p3-p1)/(dt1+dt2),
//   Hermite基 ⇒ 段导数 dP(0)=dt1·m1, dP(1)=dt1·m2 ⇒ B1=p1+d/3, B2=p2-d/3。
// ============================================================================
#include "svg_geom.h"

#include <cmath>
#include <cstdio>
#include <string>

namespace svggeom {

static inline DPt crPoint(const DPt& p0, const DPt& p1, const DPt& p2, const DPt& p3, double t) {
    auto dist = [](const DPt& a, const DPt& b) {
        double dx = b.x - a.x, dy = b.y - a.y;
        return std::sqrt(dx * dx + dy * dy);
    };
    double dt0 = dist(p0, p1), dt1 = dist(p1, p2), dt2 = dist(p2, p3);
    if (dt0 < 1e-9) dt0 = 1e-9;
    if (dt1 < 1e-9) dt1 = 1e-9;
    if (dt2 < 1e-9) dt2 = 1e-9;
    double t20 = dt0 + dt1, t31 = dt1 + dt2;
    DPt m1{ (p2.x - p0.x) / t20, (p2.y - p0.y) / t20 };
    DPt m2{ (p3.x - p1.x) / t31, (p3.y - p1.y) / t31 };
    double tau2 = t * t, tau3 = tau2 * t;
    double h00 = 2.0 * tau3 - 3.0 * tau2 + 1.0;
    double h10 = tau3 - 2.0 * tau2 + t;
    double h01 = -2.0 * tau3 + 3.0 * tau2;
    double h11 = tau3 - tau2;
    return { h00 * p1.x + h10 * dt1 * m1.x + h01 * p2.x + h11 * dt1 * m2.x,
             h00 * p1.y + h10 * dt1 * m1.y + h01 * p2.y + h11 * dt1 * m2.y };
}

void crSegToBezier(const DPt& p0, const DPt& p1, const DPt& p2, const DPt& p3, DPt out[4]) {
    auto dist = [](const DPt& a, const DPt& b) {
        double dx = b.x - a.x, dy = b.y - a.y;
        return std::sqrt(dx * dx + dy * dy);
    };
    double dt0 = dist(p0, p1), dt1 = dist(p1, p2), dt2 = dist(p2, p3);
    if (dt0 < 1e-9) dt0 = 1e-9;
    if (dt1 < 1e-9) dt1 = 1e-9;
    if (dt2 < 1e-9) dt2 = 1e-9;
    double t20 = dt0 + dt1, t31 = dt1 + dt2;
    DPt m1{ (p2.x - p0.x) / t20, (p2.y - p0.y) / t20 };
    DPt m2{ (p3.x - p1.x) / t31, (p3.y - p1.y) / t31 };
    out[0] = p1;
    out[1] = { p1.x + dt1 * m1.x / 3.0, p1.y + dt1 * m1.y / 3.0 };
    out[2] = { p2.x - dt1 * m2.x / 3.0, p2.y - dt1 * m2.y / 3.0 };
    out[3] = p2;
}

// 数字格式化(尾零裁剪, -0→0) — SVG 属性值紧凑口径与 editor svgNum 一致语义。
static std::string num(double v, int precision) {
    if (std::abs(v) < std::pow(10.0, -precision) * 0.5) v = 0.0;
    char buf[64];
    snprintf(buf, sizeof buf, "%.*f", precision, v);
    std::string s(buf);
    if (s.find('.') != std::string::npos) {
        while (!s.empty() && s.back() == '0') s.pop_back();
        if (!s.empty() && s.back() == '.') s.pop_back();
    }
    if (s == "-0") s = "0";
    return s;
}

std::string crAnchorsToSvgPath(const std::vector<DPt>& anchors, bool closed,
                               double scale, int precision) {
    const int n = (int)anchors.size();
    std::string d;
    if (n < 2 || scale <= 0.0) return d;
    auto px = [&](const DPt& p) { DPt r{ p.x * scale, p.y * scale }; return r; };

    for (int i = 0; i + 1 < n; i++) {
        const DPt& a = anchors[i];
        const DPt& b = anchors[i + 1];
        double seg2 = (b.x - a.x) * (b.x - a.x) + (b.y - a.y) * (b.y - a.y);
        if (i == 0) d += "M" + num(a.x * scale, precision) + "," + num(a.y * scale, precision);
        if (seg2 < 1e-18) {
            // 重合锚点(尖角重复结构): 零长段无几何, C 退化=点 — 跳过(下一个
            // 非零段承接), 与渲染采样一致(该段恒=p1)
            continue;
        }
        DPt p0 = (i > 0) ? anchors[i - 1]
                         : (closed ? anchors[(i - 1 + n) % n]
                                   : DPt{ 2.0 * a.x - b.x, 2.0 * a.y - b.y });   // open端镜像(同sampleOpenCurve)
        DPt p3 = (i + 2 < n) ? anchors[i + 2]
                             : (closed ? anchors[(i + 2) % n]
                                       : DPt{ 2.0 * b.x - a.x, 2.0 * b.y - a.y });
        // 首段若为闭合环形起点, M点已按anchors[0]; 开放曲线p0镜像外推。
        DPt bez[4];
        crSegToBezier(p0, a, b, p3, bez);
        d += "C" + num(bez[1].x * scale, precision) + "," + num(bez[1].y * scale, precision)
           + " " + num(bez[2].x * scale, precision) + "," + num(bez[2].y * scale, precision)
           + " " + num(bez[3].x * scale, precision) + "," + num(bez[3].y * scale, precision);
    }
    // 开放末段之外: closed 时补 last→first 环回段(anchors[n-1]→anchors[0])
    if (closed && n >= 3) {
        const DPt& a = anchors[n - 1];
        const DPt& b = anchors[0];
        double seg2 = (b.x - a.x) * (b.x - a.x) + (b.y - a.y) * (b.y - a.y);
        if (seg2 >= 1e-18) {
            DPt p0 = anchors[n - 2], p3 = anchors[1];
            DPt bez[4];
            crSegToBezier(p0, a, b, p3, bez);
            d += "C" + num(bez[1].x * scale, precision) + "," + num(bez[1].y * scale, precision)
               + " " + num(bez[2].x * scale, precision) + "," + num(bez[2].y * scale, precision)
               + " " + num(bez[3].x * scale, precision) + "," + num(bez[3].y * scale, precision);
        }
        d += "Z";
    } else if (!closed) {
        d += "L" + num(anchors[n - 1].x * scale, precision) + "," + num(anchors[n - 1].y * scale, precision);
    }
    return d;
}

double selfTestMaxDeviation(const std::vector<DPt>& anchors, bool closed) {
    const int n = (int)anchors.size();
    if (n < 3 && !closed) return 0.0;
    if (n < 3) return 0.0;
    double worst = 0.0;
    auto checkSeg = [&](const DPt& p0, const DPt& p1, const DPt& p2, const DPt& p3) {
        double seg2 = (p2.x - p1.x) * (p2.x - p1.x) + (p2.y - p1.y) * (p2.y - p1.y);
        if (seg2 < 1e-18) return;                       // 退化段: 恒=p1, 无偏差概念
        DPt b[4];
        crSegToBezier(p0, p1, p2, p3, b);
        for (int j = 0; j <= 16; j++) {
            double t = (double)j / 16.0;
            DPt crv = crPoint(p0, p1, p2, p3, t);
            double u = 1.0 - t, uu = u * u, tt = t * t;
            DPt bz{ uu * u * b[0].x + 3.0 * uu * t * b[1].x + 3.0 * u * tt * b[2].x + tt * t * b[3].x,
                    uu * u * b[0].y + 3.0 * uu * t * b[1].y + 3.0 * u * tt * b[2].y + tt * t * b[3].y };
            double dx = crv.x - bz.x, dy = crv.y - bz.y;
            double dev = std::sqrt(dx * dx + dy * dy);
            if (dev > worst) worst = dev;
        }
    };
    if (closed) {
        for (int i = 0; i < n; i++) {
            checkSeg(anchors[(i - 1 + n) % n], anchors[i], anchors[(i + 1) % n], anchors[(i + 2) % n]);
        }
    } else {
        for (int i = 0; i + 1 < n; i++) {
            const DPt& a = anchors[i];
            const DPt& b = anchors[i + 1];
            DPt p0 = (i > 0) ? anchors[i - 1] : DPt{ 2.0 * a.x - b.x, 2.0 * a.y - b.y };
            DPt p3 = (i + 2 < n) ? anchors[i + 2] : DPt{ 2.0 * b.x - a.x, 2.0 * b.y - a.y };
            checkSeg(p0, a, b, p3);
        }
    }
    return worst;
}

} // namespace svggeom
