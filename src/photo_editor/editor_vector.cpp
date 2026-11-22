// ============================================================================
// fcc Photo Editor — 矢量图线框纯GPU渲染 (#2820/#13997, #13999风主令)
//
// 管线(零CPU逐像素): 锚点Catmull-Rom采样(仅几何) → 多边形解析覆盖光栅化
// polygonCoveragePass(每像素闭式积分, 解析AA) → vectorShadePass(样式上色:
// 纯色或双端色渐变, alpha premul over 累加写图层矢量RT)。
// 每条曲线独立2个pass(填充/描边) → 曲线次序=图层内遮盖次序(#14000风主令);
// 图层间遮盖由合成栈序决定(上层盖下层)。所有颜色含alpha通道。
//
// 描边=等距偏移环带多边形(outer正序+inner逆序), 凹侧自交由绕组abs+saturate
// 归一为填充(粗线常见形态, 无空洞)。非闭合曲线只描边不填充(#13998)。
// ============================================================================
#include "editor.h"
#include "../imgui.h"          // ImVec2(锚点采样接口参数类型)
#include "../curve.h"          // sampleClosedCurve / sampleOpenCurve
#include "../render_backend.h"
#include "clipper2/clipper.h"  // (#14061-5) InflatePaths: 等距偏移正确处理自交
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
            h = hashF(h, s.width);
            h = hashBits(h, s.gradFill ? 4u : 0u);
            for (int k = 0; k < 4; k++) {
                h = hashBits(h, s.line[k]); h = hashBits(h, s.gc1[k]); h = hashBits(h, s.gc2[k]);
            }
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

// 等距偏移环带边集 — Clipper2 InflatePaths(#14061-5根治):
// 旧手搓outer+inner环带在急转处自交, poly_coverage的abs(winding)把外侧
// 绕组-1区域误填=无锚点的渲染横线(#14062风主实锤)。
// (#回归修复) 闭合路径不可直接EndType::Polygon正偏移 — 那输出的是外扩hw
// 的整域单环, coverage填其内部=整个线框内部被描边色填满(线宽>0即全黑)。
// 正确描边带 = 外扩hw环 差集 内缩hw环(标准stroke); 开放路径Butt端帽
// 本身即单侧带(正确)。
static void ringEdges(const std::vector<ImVec2>& px, bool closed, float hw,
                      std::vector<float>& edges, float bbox[4]) {
    edges.clear();
    int n = (int)px.size();
    if (n < 2 || hw <= 0.f) return;
    bbox[0] = 1e9f; bbox[1] = 1e9f; bbox[2] = -1e9f; bbox[3] = -1e9f;
    // px→Clipper整数域(×256 ≈ 0.004px精度; 4K画布+偏移仍在int64安全域)
    const double kS = 256.0;
    Clipper2Lib::Path64 line;
    line.reserve((size_t)n);
    for (const auto& p : px)
        line.push_back({(int64_t)std::llround((double)p.x * kS),
                        (int64_t)std::llround((double)p.y * kS)});
    Clipper2Lib::Paths64 sol;
    if (closed) {
        Clipper2Lib::Paths64 outer = Clipper2Lib::InflatePaths(
            Clipper2Lib::Paths64{line}, (double)hw * kS,
            Clipper2Lib::JoinType::Miter,
            Clipper2Lib::EndType::Polygon);
        Clipper2Lib::Paths64 inner = Clipper2Lib::InflatePaths(
            Clipper2Lib::Paths64{line}, -(double)hw * kS,
            Clipper2Lib::JoinType::Miter,
            Clipper2Lib::EndType::Polygon);
        sol = Clipper2Lib::Difference(outer, inner,
                                      Clipper2Lib::FillRule::Positive);
    } else {
        sol = Clipper2Lib::InflatePaths(
            Clipper2Lib::Paths64{line}, (double)hw * kS,
            Clipper2Lib::JoinType::Miter,
            Clipper2Lib::EndType::Butt);
    }
    edges.reserve(sol.size() * 8);
    for (const auto& path : sol) {
        const int m = (int)path.size();
        if (m < 3) continue;
        for (int i = 0; i < m; i++) {
            const auto& a = path[i];
            const auto& b = path[(i + 1) % m];
            float ax = (float)(a.x / kS), ay = (float)(a.y / kS);
            float bx = (float)(b.x / kS), by = (float)(b.y / kS);
            edges.push_back(ax); edges.push_back(ay);
            edges.push_back(bx); edges.push_back(by);
            bbox[0] = std::min(bbox[0], std::min(ax, bx));
            bbox[1] = std::min(bbox[1], std::min(ay, by));
            bbox[2] = std::max(bbox[2], std::max(ax, bx));
            bbox[3] = std::max(bbox[3], std::max(ay, by));
        }
    }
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

    // 样式→上色参数: useGrad=true=双端色线性渐变(控制点为画布归一化坐标),
    // 否则单一线色; 两端色/线色均带alpha(#14000风主令)
    // (#2820/#14009-3) useGrad语义: 填充pass=闭合曲线渐变填充; 描边pass=仅非闭合
    // 曲线启用渐变时以渐变替代单一线色 — 闭合线框线色不受填充影响
    auto shade = [&](const Layer::VectorStyle& st, float opacity, bool useGrad) {
        render::Backend::VectorShadeParams p = {};
        if (st.gradFill && useGrad) {
            for (int k = 0; k < 4; k++) { p.col0[k] = st.gc1[k] / 255.f; p.col1[k] = st.gc2[k] / 255.f; }
            p.gx0 = st.gx1 * canvasW; p.gy0 = st.gy1 * canvasH;
            p.gx1 = st.gx2 * canvasW; p.gy1 = st.gy2 * canvasH;
            p.mode = 0.f;   // 线性: 两控制点定义渐变轴(需求#13997-4)
            p.hasGrad = 1.f;
        } else {
            for (int k = 0; k < 4; k++) { p.col0[k] = st.line[k] / 255.f; p.col1[k] = st.line[k] / 255.f; }
            p.hasGrad = 0.f;
        }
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
        // 曲线包围盒(画布像素) + 外接圆半径(线宽1.0=该半径)
        float bminx = 1e9f, bminy = 1e9f, bmaxx = -1e9f, bmaxy = -1e9f;
        for (const auto& q : px) {
            bminx = std::min(bminx, q.x); bminy = std::min(bminy, q.y);
            bmaxx = std::max(bmaxx, q.x); bmaxy = std::max(bmaxy, q.y);
        }
        float circR = 0.5f * std::sqrt((bmaxx - bminx) * (bmaxx - bminx) +
                                       (bmaxy - bminy) * (bmaxy - bminy));
        // (#2820/#14017) 描边半宽 = width×外接圆半径×0.5 → 全宽=width×circR,
        // 严格对应滑条数值(1.0=描边宽度恰为外接圆半径); width=0 → hw=0 无描边
        float hw = 0.5f * std::max(st.width, 0.f) * std::max(circR, 1.f);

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
        if (!open && st.gradFill) {
            polyEdges(px, edges);
            render::Backend::VectorShadeParams sp = shade(st, 1.f, true);
            runPass(edges, sp);
        }
        // 2) 描边(线宽>0); 非闭合曲线启用渐变时以渐变替代单一线色(#13997-5),
        //    闭合线框线色不受渐变填充影响(#14009-3)
        if (hw > 0.f) {
            float rbb[4];
            ringEdges(px, !open, hw, edges, rbb);
            render::Backend::VectorShadeParams sp = shade(st, 1.f, open);
            runPass(edges, sp);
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

} // namespace editor
