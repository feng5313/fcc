// ============================================================================
// vector_cpu_raster.cpp — (#3389) 矢量线框层CPU重光栅化(看图快显域)
//
// 背景: 旧档保存的矢量线框层烘焙像素(layer.rgba)烧录于#3383前渲染语义 —
// 多条开放曲线重叠时erase_tex旧加法把RGB逐通道相加(绿+橙=钳位黄=假混色色)。
// GPU显示链(fp就绪后overlay)实时重渲染已修复, 但快显底图(compositeFcp
// includeVecPix)消费的是保存时像素 → WARP先行图显示第3种颜色。
//
// 根修: 无GPU可用场景(后台解码线程快显/缩略图合成)按当前显示语义CPU重光栅
// 化整层像素。采样/放置/调制复用editor_vector公共链(sampleCurveWithPress/
// computeEdgeDabs/bucketEdgeDabs — 与GPU显示链同一实现零漂移); dab形状alpha/
// blend/erase让位公式与brush_ps.hlsl/erase_tex_ps.hlsl逐式对齐。
//
// 适用边界: 仅纯dab链样式(非SVG/无辉光/毛绒/投影 — 这些复杂样式语义路径
// 未受#3383混色影响, 烘焙像素可信); 含复杂样式返回false由调用方回退烘焙像素。
// 性能: 画布尺寸线性+曲线dab足迹, 千px画布毫秒~几十ms级, 后台解码线程可承受。
// ============================================================================
#include "editor.h"
#include "editor_vector_chain.h"   // 采样/放置/调制公共链(同GPU显示链实现)
#include "../fcp_format.h"         // fcp::FcpLayerInfo
#include "../fcp_str.h"            // parseFccCurvesAttr / parseFccVStyleAttr / decodeVStyleToken
#include "../fx_cpu.h"             // polygonCoverage(解析AA扫描线)
#include "../log.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>
#include "math_const.h"   // refine4 P1-4: PI 常量单源

namespace {

// (#3389) brush_ps.hlsl smoothFade逐式对齐(硬边衰减)
float smoothFade(float m, float innerR, float r) {
    if (m <= innerR) return 1.f;
    if (m >= r) return 0.f;
    float invSoft = 1.f / std::max(r - innerR, 0.1f);
    float t = (m - innerR) * invSoft;
    return std::max(0.f, 1.f - t * t * (3.f - 2.f * t));
}

// (#3389) brush_ps.hlsl颗粒hash逐式对齐(喷枪/粉笔per像素discard)
inline float dabPixRnd(uint32_t ix, uint32_t iy, float dabSeed) {
    uint32_t seed = (uint32_t)dabSeed;
    uint32_t h = ix * 374761393u + iy * 668265263u + seed * 1442695040u;
    h = (h ^ (h >> 13)) * 1274126177u;
    return (float)(h & 0xFFFFu) / 65535.f;
}

// (#3389) paintDabs deterministicSeed位置哈希逐式对齐(dx11:1366-1371)
inline float dabPosSeed(float dx, float dy) {
    uint32_t hx = (uint32_t)(dx * 8.f), hy = (uint32_t)(dy * 8.f);
    uint32_t h = hx * 73856093u ^ hy * 19349663u;
    h ^= h >> 13; h *= 0x5bd1e995u; h ^= h >> 15;
    return (float)(h & 0xFFFFFFu) * (1000.f / 16777216.f);
}

// (#3389) 单桶dab批绘制到straight float承载层(对齐paintDabs blendMode=0:
// shape0/1/3=RGB REPLACE+Alpha MAX; shape2喷枪=RGB REPLACE+Alpha ADD;
// alpha=shape强度*桶opacity, shapeAlpha<0.003=discard)。
// edge布局: [y*W+x]*4 (r,g,b,a) straight域。
void paintDabBatchCPU(std::vector<float>& edge, int W, int H,
                      const std::vector<float>& xs, const std::vector<float>& ys,
                      float radius, float hardness, float bucketOpa,
                      int shape, float r, float g, float b, float strokeSeed) {
    if (xs.empty() || radius <= 0.005f) return;
    const float r2 = radius * 2.f;   // quad半宽(brush顶点±2r, 喷枪衰减域)
    for (size_t d = 0; d < xs.size(); d++) {
        float dx = xs[d], dy = ys[d];
        float dabSeed = (shape == 3 && strokeSeed >= 0.f)
                            ? strokeSeed : dabPosSeed(dx, dy);
        int px0 = std::max(0, (int)std::floor(dx - r2));
        int px1 = std::min(W - 1, (int)std::ceil(dx + r2));
        int py0 = std::max(0, (int)std::floor(dy - r2));
        int py1 = std::min(H - 1, (int)std::ceil(dy + r2));
        if (px0 > px1 || py0 > py1) continue;
        const float innerR = radius * hardness;
        for (int py = py0; py <= py1; py++) {
            float* row = edge.data() + (size_t)py * W * 4;
            float pdy = (float)py + 0.5f - dy;   // 像素中心(GPU光栅pos=中心+0.5)
            for (int px = px0; px <= px1; px++) {
                float pdx = (float)px + 0.5f - dx;
                float alpha;
                if (shape == 0) {
                    alpha = smoothFade(std::sqrt(pdx * pdx + pdy * pdy), innerR, radius);
                } else if (shape == 1) {
                    // 斜条: 45°旋转矩形 长轴r 短轴0.35r
                    float c45 = 0.7071f, s45 = 0.7071f;
                    float lx = -pdx * c45 + pdy * s45;
                    float ly = pdx * s45 + pdy * c45;
                    float nx = std::fabs(lx) / radius;
                    float ny = std::fabs(ly) / (radius * 0.35f);
                    float m = std::max(nx, ny) * radius;
                    alpha = smoothFade(m, innerR, radius);
                } else if (shape == 2) {
                    // 喷枪: 高斯密度+hash颗粒+边缘衰减; alpha=0.12(ADD累积)
                    float dist = std::sqrt(pdx * pdx + pdy * pdy);
                    if (dist > radius * 2.f) continue;
                    float sigma = radius * 0.4f;
                    float nd = dist / sigma;
                    float gauss = std::exp(-0.5f * nd * nd);
                    float density = gauss * (0.15f + (0.7f - 0.15f) * hardness);
                    float edgeFade = std::clamp(1.f - (dist - radius) / radius, 0.f, 1.f);
                    density *= edgeFade;
                    if (dabPixRnd((uint32_t)px, (uint32_t)py, dabSeed) > density) continue;
                    alpha = 0.12f;
                } else if (shape == 3) {
                    // 粉笔: per-stroke种子discard+密度=hardness
                    float dist = std::sqrt(pdx * pdx + pdy * pdy);
                    if (dist > radius) continue;
                    if (dabPixRnd((uint32_t)px, (uint32_t)py, dabSeed) > hardness) continue;
                    alpha = smoothFade(dist, innerR, radius);
                } else {
                    alpha = smoothFade(std::sqrt(pdx * pdx + pdy * pdy), innerR, radius);
                }
                alpha *= bucketOpa;   // (#brush_ps:130)
                if (alpha < 0.003f) continue;   // discard判(shapeAlpha)
                float* p = row + (size_t)px * 4;
                p[0] = r; p[1] = g; p[2] = b;   // RGB=REPLACE(桶色)
                if (shape == 2) p[3] = std::min(1.f, p[3] + alpha);   // Alpha=ADD(喷枪)
                else p[3] = std::max(p[3], alpha);                    // Alpha=MAX(其余)
            }
        }
    }
}

// (#3389) erase_tex_ps.hlsl逐式对齐(#3383修复后语义):
// 边线承载straight(src) → dst premul 合成; doErase=闭合填充让位(加法互补
// 零黑缝), 否则=premul over(后画曲线正确遮盖前画内容=跨曲线混色根修)。
void eraseTexOverCPU(std::vector<float>& dst, int W, int H,
                     const std::vector<float>& edge, float opacity, bool doErase) {
    const float invOpa = 1.f / std::max(opacity, 1e-3f);   // dx11:2801 invOpacity
    const size_t n = (size_t)W * H;
    for (size_t i = 0; i < n; i++) {
        const float* s = edge.data() + i * 4;
        float* d = dst.data() + i * 4;
        float sa = s[3];
        if (sa <= 0.f) continue;
        float M = doErase ? std::min(1.f, sa * invOpa) : 0.f;
        float da = d[3];
        float outA, o0, o1, o2;
        if (doErase) {
            // 填充让位: da*(1-M)+s.a; rgb=d.rgb*(1-M)+s.rgb*s.a(premul残量)
            outA = da * (1.f - M) + sa;
            o0 = d[0] * (1.f - M) + s[0] * sa;
            o1 = d[1] * (1.f - M) + s[1] * sa;
            o2 = d[2] * (1.f - M) + s[2] * sa;
        } else {
            // (#3383) 非闭合独立边线: premul over(跨曲线遮盖, 旧加法=混色根因)
            outA = sa + da * (1.f - sa);
            o0 = s[0] * sa + d[0] * (1.f - sa);
            o1 = s[1] * sa + d[1] * (1.f - sa);
            o2 = s[2] * sa + d[2] * (1.f - sa);
        }
        if (outA < 1e-4f) { o0 = o1 = o2 = 0.f; }   // 双空像素
        d[0] = o0; d[1] = o1; d[2] = o2; d[3] = outA;
    }
}

// (#3389) vector_shade_ps.hlsl逐式对齐: coverage+渐变/纯色上色straight→
// SRC_ALPHA blend写入=premul over(a=srcA+da*(1-srcA))。op=调用层opacity
// (runPass恒传1)。控制点画布域(归一化×画布尺寸, ss=1)。
void fillShadeOverCPU(std::vector<float>& dst, int W, int H,
                      const std::vector<uint8_t>& cov,
                      const editor::Layer::VectorStyle& st, float op) {
    const float c0[4] = {st.gc1[0] / 255.f, st.gc1[1] / 255.f, st.gc1[2] / 255.f,
                         st.gc1[3] / 255.f};
    const float c1[4] = {st.gc2[0] / 255.f, st.gc2[1] / 255.f, st.gc2[2] / 255.f,
                         st.gc2[3] / 255.f};
    const float ax = st.gx1 * (float)W, ay = st.gy1 * (float)H;
    const float bx = st.gx2 * (float)W, by = st.gy2 * (float)H;
    float dx = bx - ax, dy = by - ay;
    float len2 = dx * dx + dy * dy;
    if (len2 < 1e-9f) { dx = 1.f; dy = 0.f; len2 = 1.f; }
    const float len = std::sqrt(len2);
    const int gmode = std::clamp(st.gradMode, 0, 2);
    const size_t n = (size_t)W * H;
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            size_t i = (size_t)y * W + x;
            float cv = cov[i] / 255.f;
            float alpha = cv * op;
            if (alpha <= 0.f) continue;
            // 渐变t(0~1): 线性=轴向投影 / 径向=距离比 / 角度=绕g0方位角归一
            float t = 0.f;
            if (gmode == 0) {
                t = ((float)x - ax) * dx + ((float)y - ay) * dy;
                t = (len2 > 1e-6f) ? t / len2 : 0.f;
                t = std::clamp(t, 0.f, 1.f);   // pad(纯dab链无stops/spread)
            } else if (gmode == 1) {
                float ddx = (float)x - ax, ddy = (float)y - ay;
                t = (len > 1e-6f) ? std::sqrt(ddx * ddx + ddy * ddy) / len : 0.f;
                t = std::clamp(t, 0.f, 1.f);
            } else {
                float rel = std::atan2((float)y - ay, (float)x - ax) -
                            std::atan2(dy, dx);
                rel = std::atan2(std::sin(rel), std::cos(rel));
                t = (rel + kPi) / 6.28318531f;
                t = std::clamp(t, 0.f, 1.f);
            }
            float c[4];
            for (int k = 0; k < 4; k++) c[k] = c0[k] + (c1[k] - c0[k]) * t;
            float srcA = std::clamp(c[3] * alpha, 0.f, 1.f);
            float* d = dst.data() + i * 4;
            d[0] = c[0] * srcA + d[0] * (1.f - srcA);   // SRC_ALPHA blend
            d[1] = c[1] * srcA + d[1] * (1.f - srcA);
            d[2] = c[2] * srcA + d[2] * (1.f - srcA);
            d[3] = srcA + d[3] * (1.f - srcA);          // SrcBlendAlpha=ONE
        }
    }
}

// (#3389) erase_cov_ps.hlsl逐式对齐: 反相线框挖孔 dst.a*=(1-cov), RGB保持
void eraseCovCPU(std::vector<float>& dst, int W, int H,
                 const std::vector<uint8_t>& cov) {
    const size_t n = (size_t)W * H;
    for (size_t i = 0; i < n; i++)
        dst[i * 4 + 3] *= (1.f - cov[i] / 255.f);
}

// (#3389) 纯dab链样式判定(复杂样式回退烘焙像素: SVG/辉光/毛绒/投影语义
// 路径未受#3383混色影响, 保存像素可信)
bool isPlainDabStyle(const editor::Layer::VectorStyle& st) {
    return st.svg == 0 && st.glowSigma <= 0.01f &&
           !(st.furScale > 0.01f && st.furFreq > 1e-4f) &&
           st.shadowSigma <= 0.01f;
}

} // anonymous namespace

namespace editor {

// (#3389) fcc层曲线/样式串→VectorCurveData(与renderer.cpp viewerVectorData
// 同一映射口径: token优先→位置配对回退; 闭合≥3/非闭合≥2有效性; sibling链
// 断防御; 全旁路字段透传)
bool buildVectorCurveAttrs(const std::string& curvesStr, const std::string& vstylesStr,
                           VectorCurveData& vd) {
    std::vector<std::vector<std::pair<float, float>>> pa;
    std::vector<char> pr, pi, po;
    std::vector<std::string> ptoks;   // A2(#2859): 内嵌样式token
    std::vector<std::vector<float>> ppress;   // (#14519) 锚点压力
    std::vector<std::string> psrc;            // (#3042) D token SVG原文
    fcp::parseFccCurvesAttr(curvesStr, pa, pr, pi, &po, &ptoks, &ppress, &psrc);
    if (pa.empty()) return false;
    std::vector<fcp::FcpVectorStyle> vs;
    fcp::parseFccVStyleAttr(vstylesStr, vs);
    vd = VectorCurveData{};
    size_t lastKept = (size_t)-1;   // (#3182⑤) sibling链断防御
    for (size_t ci = 0; ci < pa.size(); ci++) {
        bool opc = (ci < po.size()) && po[ci];
        if (pa[ci].size() < (opc ? 2 : 3)) continue;   // 闭合≥3 / 非闭合≥2
        std::vector<Layer::CurvePt> cps;
        cps.reserve(pa[ci].size());
        for (size_t k = 0; k < pa[ci].size(); k++) {
            float ppr = (ci < ppress.size() && k < ppress[ci].size())
                            ? ppress[ci][k] : 1.f;
            cps.push_back({pa[ci][k].first, pa[ci][k].second, ppr});
        }
        vd.anchors.push_back(std::move(cps));
        vd.isRect.push_back(ci < pr.size() ? pr[ci] : 0);
        vd.isOpen.push_back(opc);
        vd.isInverted.push_back(ci < pi.size() ? pi[ci] : 0);   // (#2852) 反相线框
        // A2(#2859): token优先(每曲线携带自己的样式), 无token/解码失败回退
        // fcc_vstyle位置配对(旧档)
        fcp::FcpVectorStyle fv;
        bool tokOk = ci < ptoks.size() && !ptoks[ci].empty() &&
                     fcp::decodeVStyleToken(ptoks[ci], fv);
        if (!tokOk && ci < vs.size()) fv = vs[ci];
        Layer::VectorStyle st;
        st.size = fv.size; st.hardness = fv.hardness; st.opacity = fv.opacity;
        st.shape = fv.shape; st.gradFill = (fv.fill != 0);
        memcpy(st.color, fv.line, 4);
        memcpy(st.gc1, fv.c1, 4); memcpy(st.gc2, fv.c2, 4);
        st.gx1 = fv.p[0]; st.gy1 = fv.p[1]; st.gx2 = fv.p[2]; st.gy2 = fv.p[3];
        st.gradMode = fv.mode;   // (#2858) 渐变模式
        st.prSz = fv.prSz != 0;  // (#14519) 压感调制(与编辑器加载同口径)
        st.prOp = fv.prOp != 0;
        // (#3040) SVG旁路字段透传
        st.svg = fv.svg; st.sibling = fv.sibling;
        if (st.sibling == 1 && lastKept != (size_t)-1 && lastKept + 1 != ci)
            st.sibling = 0;
        st.fillRule = fv.fillRule; st.cap = fv.cap; st.join = fv.join;
        st.miter = fv.miter; st.paintOrder = fv.paintOrder; st.spread = fv.spread;
        st.fx = fv.fx; st.fy = fv.fy;
        st.nstops = fv.nstops;
        memcpy(st.stopPos, fv.stopPos, sizeof(st.stopPos));
        memcpy(st.stopCol, fv.stopCol, sizeof(st.stopCol));
        st.snstops = fv.snstops;
        memcpy(st.sstopPos, fv.sstopPos, sizeof(st.sstopPos));
        memcpy(st.sstopCol, fv.sstopCol, sizeof(st.sstopCol));
        memcpy(st.sgx, fv.sgx, sizeof(st.sgx));
        st.smode = fv.smode;
        st.dashCount = fv.dashCount; st.dashOff = fv.dashOff;
        memcpy(st.dash, fv.dash, sizeof(st.dash));
        st.glowSigma = fv.glowSigma;
        st.furScale = fv.furScale; st.furFreq = fv.furFreq;
        st.furOct = fv.furOct; st.furSeed = fv.furSeed;
        st.shadowSigma = fv.shadowSigma;
        st.shadowDx = fv.shadowDx; st.shadowDy = fv.shadowDy;
        memcpy(st.shadowCol, fv.shadowCol, 4);
        st.shadowGroup = fv.shadowGroup;
        if (ci < psrc.size() && !psrc[ci].empty()) {
            std::string sx;
            if (fcp::decodeSvgSrcToken(psrc[ci], sx)) st.srcXml = std::move(sx);
        }
        vd.styles.push_back(st);
        lastKept = ci;
    }
    return !vd.anchors.empty();
}

// (#3389) 矢量线框层CPU重光栅化主体(与renderVectorCurvesToRT逐段对齐:
// 正相遍历→反相第二轮; 填充/挖孔/边线/erase让位语义同款; ss=1画布域)
bool rasterizeVectorLayerCPU(const fcp::FcpLayerInfo& l, int canvasW, int canvasH,
                             std::vector<uint8_t>& outRGBA) {
    if (canvasW <= 0 || canvasH <= 0 || !l.vectorMode || l.curves.empty()) return false;
    VectorCurveData vd;
    if (!buildVectorCurveAttrs(l.curves, l.vstyles, vd)) return false;
    for (const auto& st : vd.styles)
        if (!isPlainDabStyle(st)) return false;   // 复杂样式回退烘焙像素
    const int W = canvasW, H = canvasH;
    const float ss = 1.f;
    std::vector<float> dst((size_t)W * H * 4, 0.f);   // 矢量层premul域
    std::vector<float> edge;                          // 边线承载straight域(复用清零)
    std::vector<uint8_t> cov;
    std::vector<ImVec2> px;
    std::vector<float> pxP, dabX, dabY, dabP, edges;
    std::vector<EdgeDabBatch> batches;

    auto processCurveCPU = [&](size_t ci) {
        static const Layer::VectorStyle kNoStyle{};
        const Layer::VectorStyle& st = (ci < vd.styles.size()) ? vd.styles[ci] : kNoStyle;
        bool rect = ci < vd.isRect.size() && vd.isRect[ci];
        bool open = ci < vd.isOpen.size() && vd.isOpen[ci];
        bool inv = ci < vd.isInverted.size() && vd.isInverted[ci];
        sampleCurveWithPress(vd.anchors[ci], rect, open, W, H, ss, 0.f, 0.f,
                             false, st.shape, px, pxP);
        if (px.empty()) return;
        // 1) 填充(闭合曲线且启用渐变填充) / 反相挖孔
        bool gradOn = st.gradFill && (st.gc1[3] > 0 || st.gc2[3] > 0);
        if (!open && inv) {
            polyEdges(px, edges);
            if (!edges.empty()) {
                fxcpu::polygonCoverage(edges, W, H, cov);
                eraseCovCPU(dst, W, H, cov);
            }
        } else if (!open && gradOn) {
            polyEdges(px, edges);
            if (!edges.empty()) {
                fxcpu::polygonCoverage(edges, W, H, cov);
                fillShadeOverCPU(dst, W, H, cov, st, 1.f);
            }
        }
        // 2) 边线(完全由画笔参数决定)
        if (st.size > 0.01f && st.hardness > 0.01f && st.opacity > 0.01f) {
            float dabOpacity = st.opacity;
            computeEdgeDabs(px, pxP, st, open, ss, dabX, dabY, dabP, dabOpacity);
            // (#2847) 区域光栅剔除越界dab(与GPU同式: pad=0.75×宽+2)
            {
                const float pad = std::max(st.size, 0.f) * ss * 0.75f + 2.f;
                size_t keep = 0;
                for (size_t i = 0; i < dabX.size(); i++)
                    if (dabX[i] >= -pad && dabX[i] <= (float)W + pad &&
                        dabY[i] >= -pad && dabY[i] <= (float)H + pad) {
                        dabX[keep] = dabX[i]; dabY[keep] = dabY[i];
                        dabP[keep] = (i < dabP.size()) ? dabP[i] : 1.f;
                        keep++;
                    }
                dabX.resize(keep); dabY.resize(keep); dabP.resize(keep);
            }
            if (!dabX.empty()) {
                edge.assign((size_t)W * H * 4, 0.f);   // 透明底自累积
                float chalkSeed = -1.f;
                if (st.shape == 3 && ci < vd.anchors.size() && !vd.anchors[ci].empty()) {
                    const auto& a0 = vd.anchors[ci][0];
                    chalkSeed = vectorStrokeSeed(a0.x, a0.y);
                }
                if (open && gradOn) {
                    // 渐变边线: dab按渐变模式取t分32桶(与GPU同口径; 压力恒1=
                    // 桶半径调制恒等, 桶alpha=双色alpha插值不乘st.opacity)
                    const int kBuckets = 32;
                    float ax = st.gx1 * (float)W, ay = st.gy1 * (float)H;
                    float bx = st.gx2 * (float)W, by = st.gy2 * (float)H;
                    float dx = bx - ax, dy = by - ay;
                    float len2 = dx * dx + dy * dy;
                    if (len2 < 1e-9f) { dx = 1.f; dy = 0.f; len2 = 1.f; }
                    float len = std::sqrt(len2);
                    int gmode = std::clamp(st.gradMode, 0, 2);
                    auto gradT = [&](float px_, float py_) {
                        float t;
                        if (gmode == 0)
                            t = ((px_ - ax) * dx + (py_ - ay) * dy) / len2;
                        else if (gmode == 1)
                            t = std::sqrt((px_ - ax) * (px_ - ax) +
                                          (py_ - ay) * (py_ - ay)) / len;
                        else {
                            float rel = std::atan2(py_ - ay, px_ - ax) -
                                        std::atan2(dy, dx);
                            rel = std::atan2(std::sin(rel), std::cos(rel));
                            t = (rel + kPi) / 6.28318531f;
                        }
                        return std::clamp(t, 0.f, 0.9999f);
                    };
                    static std::vector<float> bX[kBuckets], bY[kBuckets];
                    for (int k = 0; k < kBuckets; k++) { bX[k].clear(); bY[k].clear(); }
                    for (size_t i = 0; i < dabX.size(); i++) {
                        int k = (int)(gradT(dabX[i], dabY[i]) * kBuckets);
                        bX[k].push_back(dabX[i]); bY[k].push_back(dabY[i]);
                    }
                    float baseR = std::max(st.size, 0.f) * 0.5f * ss;
                    for (int k = 0; k < kBuckets; k++) {
                        if (bX[k].empty()) continue;
                        float u = (k + 0.5f) / kBuckets;
                        float r = (st.gc1[0] + (st.gc2[0] - st.gc1[0]) * u) / 255.f;
                        float g = (st.gc1[1] + (st.gc2[1] - st.gc1[1]) * u) / 255.f;
                        float b = (st.gc1[2] + (st.gc2[2] - st.gc1[2]) * u) / 255.f;
                        float a = (st.gc1[3] + (st.gc2[3] - st.gc1[3]) * u) / 255.f;
                        paintDabBatchCPU(edge, W, H, bX[k], bY[k], baseR,
                                         st.hardness, a, st.shape, r, g, b, chalkSeed);
                    }
                } else {
                    // 普通边线: 压力分桶调制(桶半径×pow(p,0.75(1-h))/
                    // 桶alpha×pow(p,h), #3383顶桶压力取1.0)与GPU同链
                    float r = st.color[0] / 255.f, g = st.color[1] / 255.f,
                          b = st.color[2] / 255.f;
                    bucketEdgeDabs(dabX, dabY, dabP, st,
                                   std::max(st.size, 0.f) * 0.5f * ss, dabOpacity, batches);
                    for (const auto& bat : batches) {
                        if (bat.x.empty()) continue;
                        paintDabBatchCPU(edge, W, H, bat.x, bat.y, bat.radius,
                                         st.hardness, bat.opacity, st.shape,
                                         r, g, b, chalkSeed);
                    }
                }
                // 挖除+合成(#3383语义: 闭合=让位加法; 开放=premul over修跨曲线混色)
                eraseTexOverCPU(dst, W, H, edge, st.opacity,
                                !open && (gradOn || inv));
            }
        }
    };
    // 遍历: 正相按曲线序(遮盖次序)先渲染; 反相曲线后统一挖孔(GPU主循环同款)
    const size_t total = vd.anchors.size();
    for (size_t ci = 0; ci < total; ci++)
        if (!(ci < vd.isInverted.size() && vd.isInverted[ci])) processCurveCPU(ci);
    for (size_t ci = 0; ci < total; ci++)
        if (ci < vd.isInverted.size() && vd.isInverted[ci]) processCurveCPU(ci);
    // premul→straight输出(composite mode2同款归一)
    outRGBA.assign((size_t)W * H * 4, 0);
    for (size_t i = 0; i < (size_t)W * H; i++) {
        float a = dst[i * 4 + 3];
        uint8_t* o = outRGBA.data() + i * 4;
        o[3] = (uint8_t)std::clamp(a * 255.f + 0.5f, 0.f, 255.f);
        if (a > 1e-4f) {
            for (int c = 0; c < 3; c++)
                o[c] = (uint8_t)std::clamp(dst[i * 4 + c] / a * 255.f + 0.5f, 0.f, 255.f);
        }
    }
    return true;
}

} // namespace editor

// (#3389) fcp域钩子静态注入(早于任何解析线程启动, 无注册竞争;
// fcp_format.h已经由editor.h引入)
namespace {
struct FcpVectorRebakeReg {
    FcpVectorRebakeReg() {
        fcp::fcpSetVectorRebakeHook(
            [](const fcp::FcpLayerInfo& l, int w, int h,
               std::vector<uint8_t>& out) -> bool {
                return editor::rasterizeVectorLayerCPU(l, w, h, out);
            });
    }
};
const FcpVectorRebakeReg s_fcpVectorRebakeReg;
} // anonymous namespace

