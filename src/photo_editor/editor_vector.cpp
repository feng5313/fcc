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

// 采样锚点→画布像素折线
static void sampleCurvePx(const std::vector<Layer::CurvePt>& pts, bool isRect, bool open,
                          int W, int H, std::vector<ImVec2>& out) {
    out.clear();
    if (pts.size() < 2 || W <= 0 || H <= 0) return;
    std::vector<ImVec2> norm;
    norm.reserve(pts.size());
    for (const auto& p : pts) norm.push_back({p.x, p.y});
    std::vector<ImVec2> sampled = open ? sampleOpenCurve(norm, kVecSegmentsPerArc, isRect)
                                       : sampleClosedCurve(norm, kVecSegmentsPerArc, isRect);
    out.reserve(sampled.size());
    for (const auto& s : sampled) out.push_back({s.x * W, s.y * H});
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
static void computeEdgeDabs(const std::vector<ImVec2>& px, const Layer::VectorStyle& st,
                            bool open,
                            std::vector<float>& dabX, std::vector<float>& dabY,
                            float& dabOpacity) {
    dabX.clear(); dabY.clear();
    dabOpacity = st.opacity;
    if (px.empty()) return;
    float radius = std::max(st.size, 0.f) * 0.5f;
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
        if (dx2 * dx2 + dy2 * dy2 > 0.25f) {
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
static bool paintEdgeDabs(render::TexHandle dstRT, int canvasW, int canvasH,
                          const std::vector<float>& dabX, const std::vector<float>& dabY,
                          const Layer::VectorStyle& st,
                          float r, float g, float b, float opa) {
    auto* B = render::g_backend;
    if (dabX.empty()) return false;
    float radius = std::max(st.size, 0.f) * 0.5f;
    int blendMode = (st.shape == 2 || st.shape == 3) ? 3 : 0;
    if (!B->beginPaintTarget(dstRT)) return false;
    B->paintDabs(dabX.data(), dabY.data(), (int)dabX.size(), radius, st.hardness,
                 std::clamp(opa, 0.f, 1.f), r, g, b,
                 blendMode, canvasW, canvasH, render::INVALID_TEX, st.shape, 0xF);
    B->endPaintTarget();
    return true;
}

// 曲线集→矢量RT(逐曲线: 填充覆盖→上色, 描边覆盖→上色; alpha-over累加)
bool renderVectorCurvesToRT(int canvasW, int canvasH, const VectorCurveData& data,
                            uint32_t dstRT_) {
    auto* B = render::g_backend;
    if (!B || canvasW <= 0 || canvasH <= 0) return false;
    render::TexHandle dstRT = (render::TexHandle)dstRT_;
    if (dstRT == render::INVALID_TEX) return false;
    render::TexHandle cov = ensureCoverageRT(canvasW, canvasH);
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
        p.gx0 = st.gx1 * canvasW; p.gy0 = st.gy1 * canvasH;
        p.gx1 = st.gx2 * canvasW; p.gy1 = st.gy2 * canvasH;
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
        sampleCurvePx(data.anchors[ci], rect, open, canvasW, canvasH, px);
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
                            std::min(canvasW - 1, (int)std::ceil(ex1) + 1),
                            std::min(canvasH - 1, (int)std::ceil(ey1) + 1) };
            if (bbox[2] < bbox[0] || bbox[3] < bbox[1]) return;
            if (!B->polygonCoveragePass(cov, canvasW, canvasH, e.data(),
                                        (int)(e.size() / 4), bbox)) return;
            if (!B->vectorShadePass(dstRT, cov, canvasW, canvasH, sp, bbox)) return;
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
            computeEdgeDabs(px, st, open, dabX, dabY, dabOpacity);   // (#14072-1) 统一放置
            if (!dabX.empty()) {
                // (#14072-1) 边线承载RT: Krita式dab在透明底自累积(笔迹内
                // 透明度正确), 整体over合成进dstRT — 半透明边线/渐变与填充
                // 正确透明融合(直绘dstRT的RGB=REPLACE会形成不透明硬边界)
                render::TexHandle edgeRT = ensureEdgeRT(canvasW, canvasH);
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
                    float ax = st.gx1 * canvasW, ay = st.gy1 * canvasH;
                    float bx = st.gx2 * canvasW, by = st.gy2 * canvasH;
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
                        if (paintEdgeDabs(eDst, canvasW, canvasH, bX[k], bY[k],
                                          st, r, g, b, a))
                            anyDrawn = true;
                    }
                } else {
                    // (#14072-1) 普通边线: 色RGB+核心输出的有效透明度(=像素笔迹同款)
                    if (paintEdgeDabs(eDst, canvasW, canvasH, dabX, dabY, st,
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

// ============================================================================
// (#14119/#14120风主令) 屏幕空间矢量层渲染 — 显示路径
// 锚点canvas→屏幕变换(buildEditorLayerShowMVP同数学: 矢量层恒画布尺寸/
// 无层变换)后按显示分辨率重采样+重描边: 任意放大倍数矢量不模糊无锯齿;
// dab数∝屏幕可见长度=只渲染可见部分零浪费(屏外整条曲线剔除)。
// 共享单RT; 层序由场景循环内"渲染→立即合成"保持。
// ============================================================================
static render::TexHandle s_vecScreenRT = render::INVALID_TEX;
static int s_vecScreenW = 0, s_vecScreenH = 0;

void releaseVectorScreenRT() {
    if (s_vecScreenRT != render::INVALID_TEX) {
        if (render::g_backend) render::g_backend->destroyTexture(s_vecScreenRT);
        s_vecScreenRT = render::INVALID_TEX;
    }
    s_vecScreenW = s_vecScreenH = 0;
}

// canvas像素→屏幕像素(显示MVP的CPU正向变换; 旋转绕屏幕中心+viewOff;
// flipH=旋转后绕centerX镜像[看图镜像语义, 同normalizedToScreen])
static void vecCanvasToScreen(float px, float py, float canvasW, float canvasH,
                              float edScale, float viewRotDeg,
                              float viewOffX, float viewOffY,
                              int fboW, int fboH, bool flipH,
                              float& sx, float& sy) {
    float x = (px - canvasW * 0.5f) * edScale;
    float y = (py - canvasH * 0.5f) * edScale;
    float vr = viewRotDeg * 3.14159265358979f / 180.f;
    float c = cosf(vr), s = sinf(vr);
    float cx = fboW * 0.5f + viewOffX;
    sx = cx + (x * c - y * s);
    sy = fboH * 0.5f + viewOffY + (x * s + y * c);
    if (flipH) sx = 2.f * cx - sx;
}

uint32_t renderVectorLayerScreenRT(const Layer& l, int canvasW, int canvasH,
                                   float edScale, float viewRotDeg,
                                   float viewOffX, float viewOffY,
                                   int fboW, int fboH, bool flipH) {
    auto* B = render::g_backend;
    if (!B || canvasW <= 0 || canvasH <= 0 || fboW <= 0 || fboH <= 0) return 0;
    if (!l.isVectorLayer || edScale <= 0.f) return 0;
    if (s_vecScreenRT == render::INVALID_TEX || s_vecScreenW != fboW ||
        s_vecScreenH != fboH) {
        if (s_vecScreenRT != render::INVALID_TEX) B->destroyTexture(s_vecScreenRT);
        s_vecScreenRT = B->createStagingTexture(fboW, fboH);
        s_vecScreenW = fboW; s_vecScreenH = fboH;
        if (s_vecScreenRT == render::INVALID_TEX) { s_vecScreenW = 0; s_vecScreenH = 0; return 0; }
    }
    // 指纹缓存: 输入(内容+视图几何+目标)不变→跳过重渲染直接复用共享RT
    // (静止画面零算力; 拖动/缩放/编辑中指纹逐帧变化自然重渲染)
    uint64_t inFp = layerVectorSignature(l);
    {
        uint64_t h = 1469598103934665603ull;
        h = hashBits(h, (uint32_t)(inFp & 0xFFFFFFFFull));
        h = hashBits(h, (uint32_t)(inFp >> 32));
        h = hashF(h, edScale); h = hashF(h, viewRotDeg);
        h = hashF(h, viewOffX); h = hashF(h, viewOffY);
        h = hashBits(h, (uint32_t)fboW); h = hashBits(h, (uint32_t)fboH);
        h = hashBits(h, flipH ? 1u : 0u);
        static uint64_t s_lastFp = 0;
        if (h == s_lastFp) return (uint32_t)s_vecScreenRT;
        s_lastFp = h;
    }
    VectorCurveData data;
    if (!layerVectorData(l, data)) return 0;

    VectorCurveData sd;   // 屏幕空间数据(归一化到fbo)
    sd.isRect = data.isRect; sd.isOpen = data.isOpen;
    sd.anchors.reserve(data.anchors.size());
    sd.styles.reserve(data.styles.size());
    std::vector<ImVec2> scr;
    for (size_t ci = 0; ci < data.anchors.size(); ci++) {
        const bool rect = data.isRect[ci] != 0;
        const bool open = data.isOpen[ci] != 0;
        scr.clear();
        float minX = 1e9f, minY = 1e9f, maxX = -1e9f, maxY = -1e9f;
        for (const auto& a : data.anchors[ci]) {
            float x, y;
            vecCanvasToScreen(a.x * canvasW, a.y * canvasH, canvasW, canvasH,
                              edScale, viewRotDeg, viewOffX, viewOffY, fboW, fboH,
                              flipH, x, y);
            scr.push_back({x, y});
            minX = std::min(minX, x); maxX = std::max(maxX, x);
            minY = std::min(minY, y); maxY = std::max(maxY, y);
        }
        // (#14120) 视口剔除: 整条曲线在屏外(含描边半径余量)不渲染
        const float margin = 64.f;
        if (minX > fboW + margin || maxX < -margin ||
            minY > fboH + margin || maxY < -margin)
            continue;
        // (#14119) 屏幕空间重采样: 锚点间距>16px插入CR采样点(高倍放大无弦差;
        // 直线段无弦差跳过; 采样点即新锚点, CR过CR采样=同曲线)
        std::vector<ImVec2> resampled;
        if (!rect) {
            float maxStep = 0.f;
            const size_t n = scr.size();
            for (size_t i = 0; i < (open ? n - 1 : n); i++) {
                const ImVec2& a = scr[i];
                const ImVec2& b = scr[(i + 1) % n];
                maxStep = std::max(maxStep,
                    std::sqrt((b.x - a.x) * (b.x - a.x) + (b.y - a.y) * (b.y - a.y)));
            }
            int segs = std::clamp((int)std::ceil(maxStep / 16.f), 2, 48);
            resampled = open ? sampleOpenCurve(scr, segs, false)
                             : sampleClosedCurve(scr, segs, false);
        } else {
            resampled = scr;
        }
        std::vector<Layer::CurvePt> na;
        na.reserve(resampled.size());
        for (const auto& p : resampled)
            na.push_back({p.x / (float)fboW, p.y / (float)fboH});
        sd.anchors.push_back(std::move(na));
        // 样式: 边宽×edScale; 渐变控制点canvas→屏幕(归一化到fbo)
        Layer::VectorStyle st = ci < data.styles.size() ? data.styles[ci]
                                                        : Layer::VectorStyle{};
        st.size = std::max(st.size, 0.f) * edScale;
        float gx, gy;
        vecCanvasToScreen(st.gx1 * canvasW, st.gy1 * canvasH, canvasW, canvasH,
                          edScale, viewRotDeg, viewOffX, viewOffY, fboW, fboH,
                          flipH, gx, gy);
        st.gx1 = gx / (float)fboW; st.gy1 = gy / (float)fboH;
        vecCanvasToScreen(st.gx2 * canvasW, st.gy2 * canvasH, canvasW, canvasH,
                          edScale, viewRotDeg, viewOffX, viewOffY, fboW, fboH,
                          flipH, gx, gy);
        st.gx2 = gx / (float)fboW; st.gy2 = gy / (float)fboH;
        sd.styles.push_back(st);
    }
    if (sd.anchors.empty()) return 0;
    if (!renderVectorCurvesToRT(fboW, fboH, sd, (uint32_t)s_vecScreenRT)) return 0;
    return (uint32_t)s_vecScreenRT;
}

} // namespace editor
