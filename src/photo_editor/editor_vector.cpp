// ============================================================================
// fcc Photo Editor — 矢量图线框纯GPU渲染 (#2820/#13997, #13999风主令)
//
// 管线(零CPU逐像素): 锚点Catmull-Rom采样(仅几何) → 多边形解析覆盖光栅化
// polygonCoveragePass(每像素闭式积分, 解析AA) → vectorShadePass(样式上色:
// 双端色渐变, alpha premul over 累加写图层矢量RT)。
// 每条曲线独立pass → 曲线次序=图层内遮盖次序(#14000风主令);
// 图层间遮盖由合成栈序决定(上层盖下层)。所有颜色含alpha通道。
//
// (#2830) 边线渲染完全由画笔模式决定(参数结构同画笔): 沿采样折线以画笔
// dab间距放置stamp, paintDabs直绘矢量RT(与笔迹预览同口径: 喷枪6pass颗粒
// 累积)。大小/硬度/透明度任意<=0.01时跳过边线渲染。
// 非闭合曲线只边线不填充(#13998)。
// ============================================================================
#include "editor.h"
#include "editor_ui.h"        // (#14072-1) strokeComputeDabsCore(与像素笔迹同一dab放置核心)
#include "../imgui.h"          // ImVec2(锚点采样接口参数类型)
#include "../curve.h"          // sampleClosedCurve / sampleOpenCurve
#include "../render_backend.h"
#include <chrono>
#include <cmath>
#include <cstring>

namespace editor {

static const int kVecSegmentsPerArc = 8;   // 采样密度(与mask光栅化同口径)

// FNV哈希辅助(float位混入)
static inline uint64_t hashBits(uint64_t h, uint32_t b) {
    h ^= b; return h * 1099511628211ull;
}
static inline uint64_t hashF(uint64_t h, float f) {
    uint32_t b; std::memcpy(&b, &f, 4); return hashBits(h, b);
}

uint64_t layerVectorSignature(const Layer& l) {
    if (!l.isVectorLayer) return 0;
    uint64_t h = 1469598103934665603ull;
    for (size_t ci = 0; ci < l.curveAnchors.size(); ci++) {
        const auto& pts = l.curveAnchors[ci];
        h = hashBits(h, (uint32_t)pts.size());
        bool open  = (ci < l.curveOpen.size()) && (l.curveOpen[ci] != 0);
        bool rect  = (ci < l.curveIsRect.size()) && l.curveIsRect[ci];
        h = hashBits(h, open ? 1u : 0u);
        h = hashBits(h, rect ? 2u : 0u);
        for (const auto& p : pts) { h = hashF(h, p.x); h = hashF(h, p.y); }
        if (ci < l.curveStyles.size()) {
            const auto& s = l.curveStyles[ci];
            // (#2830) 边线=画笔参数(size/hardness/opacity/color/shape)
            h = hashF(h, s.size);
            h = hashF(h, s.hardness);
            h = hashF(h, s.opacity);
            h = hashBits(h, (uint32_t)s.shape);
            for (int k = 0; k < 4; k++) {
                h = hashBits(h, s.color[k]); h = hashBits(h, s.gc1[k]); h = hashBits(h, s.gc2[k]);
            }
            h = hashBits(h, s.gradFill ? 4u : 0u);
            h = hashF(h, s.gx1); h = hashF(h, s.gy1); h = hashF(h, s.gx2); h = hashF(h, s.gy2);
        }
    }
    return h;
}

bool layerVectorData(const Layer& l, VectorCurveData& out) {
    out.anchors.clear(); out.isRect.clear(); out.isOpen.clear(); out.styles.clear();
    for (size_t ci = 0; ci < l.curveAnchors.size(); ci++) {
        bool open  = (ci < l.curveOpen.size()) && (l.curveOpen[ci] != 0);
        bool rect  = (ci < l.curveIsRect.size()) && l.curveIsRect[ci];
        // 有效性(#2820口径): 闭合需≥3锚点, 非闭合≥2
        size_t need = open ? 2 : 3;
        if (l.curveAnchors[ci].size() < need) continue;
        out.anchors.push_back(l.curveAnchors[ci]);
        out.isRect.push_back(rect ? 1 : 0);
        out.isOpen.push_back(open ? 1 : 0);
        out.styles.push_back(ci < l.curveStyles.size() ? l.curveStyles[ci]
                                                       : Layer::VectorStyle{});
    }
    return !out.anchors.empty();
}

// ── 覆盖RT(复用) ──
static render::TexHandle s_covRT = render::INVALID_TEX;
static int s_covW = 0, s_covH = 0;

static render::TexHandle ensureCoverageRT(int w, int h) {
    auto* B = render::g_backend;
    if (!B) return render::INVALID_TEX;
    if (s_covRT != render::INVALID_TEX && s_covW == w && s_covH == h) return s_covRT;
    if (s_covRT != render::INVALID_TEX) B->destroyTexture(s_covRT);
    s_covRT = B->createStagingTexture(w, h);
    s_covW = w; s_covH = h;
    return s_covRT;
}

// ── 边线承载RT(复用): 边线dab先在此透明底自累积(Krita式混合在透明底
// 语义正确=笔迹内透明度正确), 整体over合成进矢量RT — 直绘矢量RT的
// RGB=REPLACE会在填充上方形成不透明硬边界(#14072-1/4风主令) ──
static render::TexHandle s_edgeRT = render::INVALID_TEX;
static int s_edgeW = 0, s_edgeH = 0;

static render::TexHandle ensureEdgeRT(int w, int h) {
    auto* B = render::g_backend;
    if (!B) return render::INVALID_TEX;
    if (s_edgeRT != render::INVALID_TEX && s_edgeW == w && s_edgeH == h) return s_edgeRT;
    if (s_edgeRT != render::INVALID_TEX) B->destroyTexture(s_edgeRT);
    s_edgeRT = B->createStagingTexture(w, h);
    s_edgeW = w; s_edgeH = h;
    return s_edgeRT;
}

// 采样锚点→RT像素折线。(#2847风主令) 显示光栅化按"画布可见区域×显示像素比"
// 定向: px = norm*canvas*scale - origin*scale (origin=区域左上角画布像素)。
// scale=1且origin=0时与旧口径完全一致(保存/缩略图路径不变)。
static void sampleCurvePx(const std::vector<Layer::CurvePt>& pts, bool isRect, bool open,
                          int canvasW, int canvasH, float scale,
                          float originX, float originY, std::vector<ImVec2>& out) {
    out.clear();
    if (pts.size() < 2 || canvasW <= 0 || canvasH <= 0 || scale <= 0.f) return;
    std::vector<ImVec2> norm;
    norm.reserve(pts.size());
    for (const auto& p : pts) norm.push_back({p.x, p.y});
    std::vector<ImVec2> sampled = open ? sampleOpenCurve(norm, kVecSegmentsPerArc, isRect)
                                       : sampleClosedCurve(norm, kVecSegmentsPerArc, isRect);
    const float kx = (float)canvasW * scale, ky = (float)canvasH * scale;
    const float ox = originX * scale, oy = originY * scale;
    out.reserve(sampled.size());
    for (const auto& s : sampled) out.push_back({s.x * kx - ox, s.y * ky - oy});
    if (out.size() < 2) out.clear();
}

// 闭合多边形边集: (px,py,qx,qy)×n
static void polyEdges(const std::vector<ImVec2>& px, std::vector<float>& edges) {
    edges.clear();
    int n = (int)px.size();
    if (n < 3) return;
    edges.reserve((size_t)n * 4);
    for (int i = 0; i < n; i++) {
        const ImVec2& a = px[i];
        const ImVec2& b = px[(i + 1) % n];
        edges.push_back(a.x); edges.push_back(a.y);
        edges.push_back(b.x); edges.push_back(b.y);
    }
}

// (#14072-1) 边线dab放置: 采样折线逐段喂入与像素笔迹**同一**放置核心
// (strokeComputeDabsCore) — 间距/透明度/喷枪语义完全一致(矢量边线=像素
// 笔迹渲染效果); 局部状态不污染进行中笔迹的全局间距状态
// (#2846) ss=超采样系数: 半径/间距×ss(位置已是ss缩放坐标)→同一几何的
// 高分辨率dab放置
static void computeEdgeDabs(const std::vector<ImVec2>& px, const Layer::VectorStyle& st,
                            bool open, float ss,
                            std::vector<float>& dabX, std::vector<float>& dabY,
                            float& dabOpacity) {
    dabX.clear(); dabY.clear();
    dabOpacity = st.opacity;
    if (px.empty()) return;
    float radius = std::max(st.size, 0.f) * 0.5f * ss;
    if (radius <= 0.005f) return;
    // (#14072-8) 纹理形状(喷枪/粉笔)边线加密间距: dab重叠数≈16 → 颗粒保留
    // 概率并集≈1, 配合MAX混合(blendMode=3)彻底消除长段低alpha缝隙
    const bool textured = (st.shape == 2 || st.shape == 3);
    const float spacingOv = textured ? std::max(0.5f, radius * 0.12f) : 0.f;
    StrokeDabState ds;   // 局部残留状态(remDist=0 → 首调用放置初始dab)
    // 初始dab(同笔迹起笔语义)
    strokeComputeDabsCore(px[0].x, px[0].y, px[0].x, px[0].y, radius, st.shape,
                          st.opacity, 1.f, false, &ds, dabX, dabY, dabOpacity,
                          spacingOv);
    for (size_t i = 1; i < px.size(); i++) {
        size_t before = dabX.size();
        strokeComputeDabsCore(px[i-1].x, px[i-1].y, px[i].x, px[i].y, radius, st.shape,
                              st.opacity, 1.f, false, &ds, dabX, dabY, dabOpacity,
                              spacingOv);
        // (#14072-7) 段无dab(间距残差>段长的跳段): 补段起点dab保证采样点全覆盖
        if (dabX.size() == before) {
            dabX.push_back(px[i-1].x); dabY.push_back(px[i-1].y);
        }
    }
    // (#14072-7) 尾段残差不足spacing时终点前无dab=缝隙,
    // 强制补路径终点dab
    if (!dabX.empty()) {
        float ex = px.back().x, ey = px.back().y;
        float dx2 = ex - dabX.back(), dy2 = ey - dabY.back();
        float eps2 = 0.25f * ss * ss;   // (#2846) 0.5画布px阈值×ss(坐标已缩放)
        if (dx2 * dx2 + dy2 * dy2 > eps2) {
            dabX.push_back(ex); dabY.push_back(ey);
        }
    }
    // (#2830) 闭合曲线闭合段补描: sampleClosedCurve每弧只采j=0..segs-1(不含
    // 下一锚点), 采样终点距起点恒为1个采样步长而非重合 — 圆形/椭圆等稀疏
    // 锚点曲线(自动识别N=16/precision个)该步长=周长/(N*8)可达数十px, 端点
    // dab半径盖不住=线框缝隙(此前#14072-7误设终点≈起点未覆盖此段)。
    // 终点dab已保证, 闭合段按同一间距状态补描, 段内间隔≤spacing无可见缝
    if (!open && px.size() >= 3) {
        strokeComputeDabsCore(px.back().x, px.back().y, px[0].x, px[0].y, radius,
                              st.shape, st.opacity, 1.f, false, &ds, dabX, dabY,
                              dabOpacity, spacingOv);
    }
}

// (#14072-1) 边线绘制=像素笔迹同一paintDabs调用。
// (#14072-8) 纹理形状(喷枪/粉笔)用blendMode=3(MAX-alpha语义直绘): 单遍成图,
// 每像素alpha=opacity — ADD累积的随机方差是"闭合线框有缝隙"根因(实测长段
// alpha≈0.4 vs 交叠区≈1), MAX+加密间距(见computeEdgeDabs)覆盖连续且透明度
// 精确; 圆形/斜条仍走普通MAX绘画混合(本就无缝)。
static bool paintEdgeDabs(render::TexHandle dstRT, int W, int H,
                          const std::vector<float>& dabX, const std::vector<float>& dabY,
                          const Layer::VectorStyle& st, float ss,
                          float r, float g, float b, float opa) {
    auto* B = render::g_backend;
    if (dabX.empty()) return false;
    float radius = std::max(st.size, 0.f) * 0.5f * ss;   // (#2846) 半径×ss(超采样texel)
    int blendMode = (st.shape == 2 || st.shape == 3) ? 3 : 0;
    if (!B->beginPaintTarget(dstRT)) return false;
    B->paintDabs(dabX.data(), dabY.data(), (int)dabX.size(), radius, st.hardness,
                 std::clamp(opa, 0.f, 1.f), r, g, b,
                 blendMode, W, H, render::INVALID_TEX, st.shape, 0xF);
    B->endPaintTarget();
    return true;
}

// 曲线集→矢量RT(逐曲线: 填充覆盖→上色, 描边覆盖→上色; alpha-over累加)
// 编辑器与看图模式共用的唯一GPU矢量光栅化入口。(#2847风主令) scale=显示像素/
// 画布像素(可<1), originX/Y=光栅区域画布左上角, rtW/rtH=RT实际像素(0=整画布×scale)
// → RT覆盖画布**可见区域**按显示分辨率光栅化(内存由视口有界, 任意放大都清晰)。
// scale=1且origin=0与旧口径逐字一致(保存/缩略图路径)。
bool renderVectorCurvesToRT(int canvasW, int canvasH, const VectorCurveData& data,
                            uint32_t dstRT_, float scale,
                            float originX, float originY, int rtW, int rtH) {
    auto* B = render::g_backend;
    if (!B || canvasW <= 0 || canvasH <= 0) return false;
    render::TexHandle dstRT = (render::TexHandle)dstRT_;
    if (dstRT == render::INVALID_TEX) return false;
    const float ss = scale >= 1e-4f ? scale : 1.f;
    const int W = rtW > 0 ? rtW : (int)std::lround(canvasW * (double)ss);
    const int H = rtH > 0 ? rtH : (int)std::lround(canvasH * (double)ss);
    if (W <= 0 || H <= 0) return false;
    // 画布归一化坐标 → RT像素(子区域定向)
    auto cx = [&](float nx) { return nx * (float)canvasW * ss - originX * ss; };
    auto cy = [&](float ny) { return ny * (float)canvasH * ss - originY * ss; };
    render::TexHandle cov = ensureCoverageRT(W, H);
    if (cov == render::INVALID_TEX) return false;

    // 目标清空(透明起始), 后续逐曲线over累加
    if (!B->beginPaintTarget(dstRT)) return false;
    B->clearCurrentTarget(0.f, 0.f, 0.f, 0.f);
    B->endPaintTarget();

    std::vector<ImVec2> px;
    std::vector<float> edges;
    bool anyDrawn = false;

    // 样式→上色参数: useGrad=true=双端色线性渐变(控制点为画布归一化坐标);
    // 两端色均带alpha(#14000风主令)。(#2830)渐变仅用于闭合曲线填充
    auto shade = [&](const Layer::VectorStyle& st, float opacity) {
        render::Backend::VectorShadeParams p = {};
        for (int k = 0; k < 4; k++) { p.col0[k] = st.gc1[k] / 255.f; p.col1[k] = st.gc2[k] / 255.f; }
        p.gx0 = cx(st.gx1); p.gy0 = cy(st.gy1);
        p.gx1 = cx(st.gx2); p.gy1 = cy(st.gy2);
        p.mode = 0.f;   // 线性: 两控制点定义渐变轴(需求#13997-4)
        p.hasGrad = 1.f;
        p.opacity = opacity;
        return p;
    };

    for (size_t ci = 0; ci < data.anchors.size(); ci++) {
        static const Layer::VectorStyle kNoStyle{};
        const Layer::VectorStyle& st = (ci < data.styles.size()) ? data.styles[ci] : kNoStyle;
        bool rect = ci < data.isRect.size() && data.isRect[ci];
        bool open = ci < data.isOpen.size() && data.isOpen[ci];
        sampleCurvePx(data.anchors[ci], rect, open, canvasW, canvasH, ss,
                      originX, originY, px);
        if (px.empty()) continue;

        auto runPass = [&](std::vector<float>& e, const render::Backend::VectorShadeParams& sp) {
            if (e.empty()) return;
            if (!B->beginPaintTarget(cov)) return;
            B->clearCurrentTarget(0.f, 0.f, 0.f, 0.f);
            B->endPaintTarget();
            float ex0 = 1e9f, ey0 = 1e9f, ex1 = -1e9f, ey1 = -1e9f;
            for (size_t i = 0; i + 3 < e.size(); i += 4) {
                ex0 = std::min({ex0, e[i], e[i + 2]});   ex1 = std::max({ex1, e[i], e[i + 2]});
                ey0 = std::min({ey0, e[i + 1], e[i + 3]}); ey1 = std::max({ey1, e[i + 1], e[i + 3]});
            }
            if (ex1 < ex0 || ey1 < ey0) return;
            int bbox[4] = { std::max(0, (int)std::floor(ex0) - 1),
                            std::max(0, (int)std::floor(ey0) - 1),
                            std::min(W - 1, (int)std::ceil(ex1) + 1),
                            std::min(H - 1, (int)std::ceil(ey1) + 1) };
            if (bbox[2] < bbox[0] || bbox[3] < bbox[1]) return;
            if (!B->polygonCoveragePass(cov, W, H, e.data(),
                                        (int)(e.size() / 4), bbox)) return;
            if (!B->vectorShadePass(dstRT, cov, W, H, sp, bbox)) return;
            anyDrawn = true;
        };

        // 1) 填充(闭合曲线且启用渐变填充)
        // (#14080) 渐变双色透明度都为0=清除渐变(跳过渲染, 无需任何提示)
        bool gradOn = st.gradFill && (st.gc1[3] > 0 || st.gc2[3] > 0);
        if (!open && gradOn) {
            polyEdges(px, edges);
            render::Backend::VectorShadeParams sp = shade(st, 1.f);
            runPass(edges, sp);
        }
        // 2) 边线(#2830): 完全由画笔参数决定; 大小/硬度/透明度任意<=0.01跳过渲染
        // (#14078-7) 非闭合曲线渐变填充=渐变dab边线(渐变与画笔边线相互可覆盖:
        // 渐变填充置gradFill→渐变边线; 绑定画笔清gradFill→画笔色边线;
        // #14080: 渐变双色全透明=清除渐变→画笔色边线)
        if (st.size > 0.01f && st.hardness > 0.01f && st.opacity > 0.01f) {
            static std::vector<float> dabX, dabY;
            float dabOpacity = st.opacity;
            computeEdgeDabs(px, st, open, ss, dabX, dabY, dabOpacity);   // (#14072-1) 统一放置
            if (!dabX.empty()) {
                // (#14072-1) 边线承载RT: Krita式dab在透明底自累积(笔迹内
                // 透明度正确), 整体over合成进dstRT — 半透明边线/渐变与填充
                // 正确透明融合(直绘dstRT的RGB=REPLACE会形成不透明硬边界)
                render::TexHandle edgeRT = ensureEdgeRT(W, H);
                bool edgeOk = edgeRT != render::INVALID_TEX;
                if (edgeOk) {
                    if (B->beginPaintTarget(edgeRT)) {
                        B->clearCurrentTarget(0.f, 0.f, 0.f, 0.f);
                        B->endPaintTarget();
                    } else edgeOk = false;
                }
                render::TexHandle eDst = edgeOk ? edgeRT : dstRT;
                if (open && gradOn) {
                    // 渐变边线: dab沿渐变轴投影取色, 分桶批量绘制(32桶视觉平滑);
                    // (#14072-4) 桶alpha随双色alpha插值(半透明渐变色→半透明渲染)
                    const int kBuckets = 32;
                    float ax = cx(st.gx1), ay = cy(st.gy1);
                    float bx = cx(st.gx2), by = cy(st.gy2);
                    float dx = bx - ax, dy = by - ay;
                    float len2 = dx * dx + dy * dy;
                    if (len2 < 1e-9f) { dx = 1.f; dy = 0.f; len2 = 1.f; }
                    static std::vector<float> bX[kBuckets], bY[kBuckets];
                    for (int k = 0; k < kBuckets; k++) { bX[k].clear(); bY[k].clear(); }
                    for (size_t i = 0; i < dabX.size(); i++) {
                        float t = ((dabX[i] - ax) * dx + (dabY[i] - ay) * dy) / len2;
                        int k = (int)(std::clamp(t, 0.f, 0.9999f) * kBuckets);
                        bX[k].push_back(dabX[i]); bY[k].push_back(dabY[i]);
                    }
                    for (int k = 0; k < kBuckets; k++) {
                        if (bX[k].empty()) continue;
                        float u = (k + 0.5f) / kBuckets;
                        float r = (st.gc1[0] + (st.gc2[0] - st.gc1[0]) * u) / 255.f;
                        float g = (st.gc1[1] + (st.gc2[1] - st.gc1[1]) * u) / 255.f;
                        float b = (st.gc1[2] + (st.gc2[2] - st.gc1[2]) * u) / 255.f;
                        float a = (st.gc1[3] + (st.gc2[3] - st.gc1[3]) * u) / 255.f;
                        // (#14072-1) 桶透明度=双色alpha插值本身(不乘st.opacity)
                        if (paintEdgeDabs(eDst, W, H, bX[k], bY[k],
                                          st, ss, r, g, b, a))
                            anyDrawn = true;
                    }
                } else {
                    // (#14072-1) 普通边线: 色RGB+核心输出的有效透明度(=像素笔迹同款)
                    if (paintEdgeDabs(eDst, W, H, dabX, dabY, st, ss,
                                      st.color[0] / 255.f, st.color[1] / 255.f,
                                      st.color[2] / 255.f, dabOpacity))
                        anyDrawn = true;
                }
                // 承载RT整体over合成进矢量RT(straight-alpha 1:1)
                // (#14072-7) 半透明边线与渐变填充重叠部分只渲染边线:
                // 先挖除填充在边线覆盖区的alpha(dst.a*=(1-edge.a)), 再合成边线
                if (edgeOk && !open && gradOn)
                    B->eraseTexPass(dstRT, edgeRT);
                if (edgeOk)
                    B->compositeTexPass(dstRT, edgeRT, render::INVALID_TEX, 0, 0, 0xF);
            }
        }
    }
    return anyDrawn || data.anchors.empty();
}

void releaseLayerVectorTexture(Layer& l) {
    if (l.vectorTexHandle && render::g_backend)
        render::g_backend->destroyTexture((render::TexHandle)l.vectorTexHandle);
    l.vectorTexHandle = 0;
    l.vectorTexW = 0; l.vectorTexH = 0; l.vectorSig = 0;
    if (l.vectorDispTexHandle && render::g_backend)
        render::g_backend->destroyTexture((render::TexHandle)l.vectorDispTexHandle);
    l.vectorDispTexHandle = 0;
    l.vectorDispTexW = 0; l.vectorDispTexH = 0; l.vectorDispSig = 0;
}

// (#2847风主令) 矢量显示系数唯一口径(图片编辑/看图共用): targetRatio =
// **目标**显示像素/画布像素(调用方一律以画布尺寸 + v.targetScale为基准, 两
// 模式同参同果)。缩放动画中或未静定(<150ms)时沿用上次系数 → RT只在缩放到位
// 后重建一次; 动画期间沿用旧RT并在premul域插值显示(renderMesh premulSample),
// 故尺寸错位不产生暗边。分槽独立latch(slot 0=看图/1=编辑), 互不串扰(#2846根修)。
// (#2847续) 画布级内存上限已移出本函数: RT=可见区域×显示比(视口有界), 旧
// "画布×ss≤16.7M像素"护栏是"放大到一定比例矢量不再变清晰"的根因。
float vectorDisplaySuperSample(float targetRatio, int canvasW, int canvasH,
                               bool zoomActive, int slot) {
    struct SlotState {
        float latch = 1.f;                      // 当前生效系数(RT已按此构建)
        float pending = -1.f;                   // 待生效系数(目标已变)
        std::chrono::steady_clock::time_point since{};
    };
    static SlotState s_state[2];
    if (slot < 0 || slot > 1) slot = 0;
    SlotState& st = s_state[slot];
    float want = targetRatio;
    if (want > 1.001f) want = std::ceil(want * 8.f) / 8.f;   // 1/8步进量化(RT尺寸稳定)
    if (want > 1024.f) want = 1024.f;
    if (want < 1.f) want = 1.f;   // 缩小于100%: 可见区域=整画布, 按画布分辨率光栅
    (void)canvasW; (void)canvasH;
    if (want == st.latch) return st.latch;
    auto now = std::chrono::steady_clock::now();
    if (st.pending != want) { st.pending = want; st.since = now; }
    if (zoomActive || now - st.since < std::chrono::milliseconds(150))
        return st.latch;                        // 手势中/未静定: 保持现有RT
    st.latch = want;
    return want;
}

// 整幅画布光栅的内存护栏(非画布对齐矢量层回退路径, 区域=全画布): ≤8x、
// 每边≤16384、总像素≤16.7M(#2846原口径)
float clampFullCanvasScale(float want, int canvasW, int canvasH) {
    const double cw = (double)std::max(1, canvasW), ch = (double)std::max(1, canvasH);
    if (want > 1.001f) {
        const double budget = 16777216.0;
        if (cw * want * ch * want > budget) want = (float)std::sqrt(budget / (cw * ch));
        want = std::min(want, 8.f);
        want = std::min(want, 16384.f / (float)cw);
        want = std::min(want, 16384.f / (float)ch);
    }
    return want < 1.f ? 1.f : want;
}

// (#2847风主令) 矢量光栅系数封顶口径(编辑/看图共用): 目标系数ss(缩放静定后=
// 实际显示比)与**当前实际显示比**取小者 → RT像素需求由视口尺寸有界, 缩放动画
// 期不会因"整幅画布×旧高ss"反复分配数十MB级大纹理(#2846露桌面闪烁根因)。
// ≥100%时显示比向上1/8量化保证不低于实际显示比(点对点清晰); <100%取1(画布分辨率)。
float vectorDisplayRasterScale(float ss, float showScale) {
    float want = ss;
    if (showScale > 1.001f) {
        const float q = std::ceil(showScale * 8.f) / 8.f;   // 向上量化=不欠采样
        if (want > q) want = q;
    } else {
        want = 1.f;
    }
    return want < 1.f ? 1.f : want;
}

// (#2847风主令) 矢量显示区域唯一口径(编辑/看图共用): RT = 画布**可见区域**按
// rasterScale(封顶后的光栅比)光栅化 → 任意放大都清晰, 内存由视口尺寸有界。
// 可见范围按 visibleScale(=min(rasterScale, 实际显示比), 取小者保证覆盖当前画面)
// 逆变换(viewer旋转/平移/缩放)的包围盒 + 512显示px边距, 并量化到固定网格 →
// 小幅平移/缩放复用同一RT(零重渲)。护栏: 每边≤16384、总像素≤26M(超限降
// rasterScale, 显示仍按实际比 → premul插值, 不产生暗边)。
bool vectorDisplayRegion(int canvasW, int canvasH, float rasterScale, float visibleScale,
                         float viewRot, float viewOffX, float viewOffY,
                         int fboW, int fboH, VectorDisplayRegion& out) {
    out.x0 = 0.f; out.y0 = 0.f;
    out.x1 = (float)std::max(0, canvasW); out.y1 = (float)std::max(0, canvasH);
    out.rasterScale = rasterScale >= 1e-4f ? rasterScale : 1.f;
    out.W = 0; out.H = 0;
    if (canvasW <= 0 || canvasH <= 0 || out.rasterScale <= 0.f) return false;
    float scVis = visibleScale >= 1e-4f ? visibleScale : out.rasterScale;
    if (fboW > 0 && fboH > 0 && scVis > 0.f) {
        const double rad = (double)viewRot * 3.14159265358979323846 / 180.0;
        const float rc = (float)std::cos(rad), rs = (float)std::sin(rad);
        const float m = 512.f;                 // 显示px边距(平移复用窗口)
        const float cx0 = (float)fboW * 0.5f + viewOffX;
        const float cy0 = (float)fboH * 0.5f + viewOffY;
        const float sx[2] = { -m, (float)fboW + m };
        const float sy[2] = { -m, (float)fboH + m };
        float mnX = 1e30f, mxX = -1e30f, mnY = 1e30f, mxY = -1e30f;
        for (int i = 0; i < 2; i++) for (int j = 0; j < 2; j++) {
            const float dx = sx[i] - cx0, dy = sy[j] - cy0;
            // buildCanvasLayerShowMVP正向旋转 (x,y)→(x*rc-y*rs, x*rs+y*rc), 逆=转置
            const float ix = dx * rc + dy * rs;
            const float iy = -dx * rs + dy * rc;
            const float px = ix / scVis + (float)canvasW * 0.5f;
            const float py = iy / scVis + (float)canvasH * 0.5f;
            mnX = std::min(mnX, px); mxX = std::max(mxX, px);
            mnY = std::min(mnY, py); mxY = std::max(mxY, py);
        }
        const float q = 512.f / out.rasterScale;   // 量化网格(生效比固定→动画期稳定)
        out.x0 = std::max(0.f, std::floor(mnX / q) * q);
        out.y0 = std::max(0.f, std::floor(mnY / q) * q);
        out.x1 = std::min((float)canvasW, std::ceil(mxX / q) * q);
        out.y1 = std::min((float)canvasH, std::ceil(mxY / q) * q);
    }
    const float rw = out.x1 - out.x0, rh = out.y1 - out.y0;
    if (rw <= 0.f || rh <= 0.f) return false;      // 画布完全移出视口
    float sc = out.rasterScale;
    const double budget = 26214400.0;           // RT像素上限(≈100MB, 视口级+边距)
    if (rw * sc > 16384.f) sc = std::min(sc, 16384.f / rw);
    if (rh * sc > 16384.f) sc = std::min(sc, 16384.f / rh);
    if ((double)(rw * sc) * (double)(rh * sc) > budget)
        sc = (float)std::sqrt(budget / ((double)rw * (double)rh));
    out.rasterScale = sc;
    out.W = (int)std::lround(rw * (double)sc);
    out.H = (int)std::lround(rh * (double)sc);
    return out.W > 0 && out.H > 0;
}

// 矢量层是否与画布1:1对齐(可安全按画布子区域光栅化); 否则回退整幅画布RT
bool vectorLayerCanvasAligned(const Layer& l, int canvasW, int canvasH) {
    return l.w == canvasW && l.h == canvasH && std::abs(l.offsetX) < 0.01f &&
           std::abs(l.offsetY) < 0.01f && std::abs(l.rotation) < 0.01f &&
           std::abs(l.scaleX - 1.f) < 0.001f && std::abs(l.scaleY - 1.f) < 0.001f;
}

// (#2847风主令) 矢量显示RT唯一实现(图片编辑/看图共用同一函数): 调用方提供
// 自有槽位(tex/w/h/sig)与内容签名(区域+系数已由调用方混入), 命中即复用(零重建),
// 失效即按 region(画布子区域×rasterScale) 重渲。槽位拥有纹理所有权: 编辑侧=Layer
// 字段(随层释放), 看图侧=按.fcc图层条目键的进程级缓存。纯GPU光栅化, 无CPU中转。
uint32_t ensureVectorDisplayRTSlot(uint32_t& slotTex, int& slotW, int& slotH,
                                   uint64_t& slotSig, uint64_t contentSig,
                                   int canvasW, int canvasH,
                                   const VectorCurveData& data,
                                   const VectorDisplayRegion& region) {
    auto* B = render::g_backend;
    if (!B || canvasW <= 0 || canvasH <= 0 || contentSig == 0) return 0;
    const int W = region.W, H = region.H;
    if (W <= 0 || H <= 0) return 0;
    render::TexHandle rt = (render::TexHandle)slotTex;
    if (rt == render::INVALID_TEX || slotW != W || slotH != H) {
        if (rt != render::INVALID_TEX) B->destroyTexture(rt);
        rt = B->createStagingTexture(W, H);
        if (rt == render::INVALID_TEX) {
            slotTex = 0; slotW = 0; slotH = 0; slotSig = 0;
            return 0;
        }
        slotTex = (uint32_t)rt; slotW = W; slotH = H;
        slotSig = 0;   // 强制重建内容
    }
    if (contentSig == slotSig) return (uint32_t)rt;
    if (data.anchors.empty()) {
        // 无有效曲线: 清空内容并保持缓存有效(避免每帧重建)
        if (B->beginPaintTarget(rt)) { B->clearCurrentTarget(0, 0, 0, 0); B->endPaintTarget(); }
        slotSig = contentSig;
        return (uint32_t)rt;
    }
    if (!renderVectorCurvesToRT(canvasW, canvasH, data, (uint32_t)rt,
                                region.rasterScale, region.x0, region.y0, W, H))
        return 0;
    slotSig = contentSig;
    return (uint32_t)rt;
}

// (#2846/#2847) 显示矢量RT(独立于保存口径vectorTexHandle, 互不干扰): 按共用
// 区域口径(画布可见区域×显示像素比)重渲 → 任意缩放级别都清晰。
uint32_t ensureLayerVectorDisplayTexture(Layer& l, int canvasW, int canvasH,
                                         const VectorDisplayRegion& region) {
    if (!l.isVectorLayer || canvasW <= 0 || canvasH <= 0) return 0;
    uint64_t sig = layerVectorSignature(l);
    if (sig == 0) return 0;
    // 区域+系数混入签名: 缩放到位/平移换区/内容修改 → 重建
    sig = hashF(sig, region.rasterScale);
    sig = hashF(sig, region.x0); sig = hashF(sig, region.y0);
    sig = hashBits(sig, (uint32_t)region.W); sig = hashBits(sig, (uint32_t)region.H);
    VectorCurveData data;
    layerVectorData(l, data);   // 空曲线集 → 槽位函数负责清空内容
    return ensureVectorDisplayRTSlot(l.vectorDispTexHandle, l.vectorDispTexW,
                                     l.vectorDispTexH, l.vectorDispSig, sig,
                                     canvasW, canvasH, data, region);
}

uint32_t ensureLayerVectorTexture(Layer& l, int canvasW, int canvasH) {
    auto* B = render::g_backend;
    if (!B || !l.isVectorLayer || canvasW <= 0 || canvasH <= 0) return 0;
    uint64_t sig = layerVectorSignature(l);
    if (sig == 0) return 0;
    render::TexHandle rt = (render::TexHandle)l.vectorTexHandle;
    bool needCreate = (rt == render::INVALID_TEX || l.vectorTexW != canvasW ||
                       l.vectorTexH != canvasH);
    if (needCreate) {
        if (rt != render::INVALID_TEX) B->destroyTexture(rt);
        rt = B->createStagingTexture(canvasW, canvasH);
        if (rt == render::INVALID_TEX) return 0;
        l.vectorTexHandle = (uint32_t)rt;
        l.vectorTexW = canvasW; l.vectorTexH = canvasH;
        l.vectorSig = 0;   // 强制重建内容
    }
    if (sig == l.vectorSig) return (uint32_t)rt;
    VectorCurveData data;
    if (!layerVectorData(l, data)) {
        // 无有效曲线: 清空内容并保持缓存有效(避免每帧重建)
        if (B->beginPaintTarget(rt)) { B->clearCurrentTarget(0, 0, 0, 0); B->endPaintTarget(); }
        l.vectorSig = sig;
        return (uint32_t)rt;
    }
    if (!renderVectorCurvesToRT(canvasW, canvasH, data, (uint32_t)rt)) return 0;
    l.vectorSig = sig;
    return (uint32_t)rt;
}

} // namespace editor
