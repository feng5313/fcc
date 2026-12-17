// ============================================================================
// fcc Photo Editor — 矢量图线框纯GPU渲染 (#2820/#13997, #13999风主令)
//
// 管线(零CPU逐像素): 锚点Catmull-Rom采样(仅几何) → 多边形解析覆盖光栅化
// polygonCoveragePass(每像素闭式积分, 解析AA) → vectorShadePass(样式上色:
// 双端色渐变, straight over 累加写图层矢量RT)。
// (#2878) 矢量RT约定=straight(全链统一: vectorShade/eraseCov/eraseTex/
// compositeTex写入消费+ps.hlsl premulSample逐texel rgb*a采样; 旧写入端
// premul被straight消费端二次乘a=半透明AA边界暗化=边线与填充交界黑线根因,
// 退出编辑的F16烘焙合成链按premul消费恰好正常=三模式表现分裂根源)。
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
#include "editor_vector_chain.h"  // (#3389) 采样/放置/调制公共链导出声明(与定义同TU)
#include "../imgui.h"          // ImVec2(锚点采样接口参数类型)
#include "../curve.h"          // sampleClosedCurve / sampleOpenCurve
#include "../render_backend.h"
#include "../gpu_profiler.h"   // (#3191) gpuprof::mark — svg动画渲染分段GPU计时
#include "../env.h"            // (#3191) svg.proflog 诊断开关(Env集中注册)
#include <chrono>
#include <cmath>
#include <cstring>
#include <list>             // (#3363) AnimVecSlot::ownedSynth — JS活性同步节点稳定
#include <unordered_set>   // (#3363) miss建槽 live 指针过滤
#include <deque>           // (#3385) s_animVecSlots 容器: push_back分段存储不迁移元素

namespace editor {

static const int kVecSegmentsPerArc = 8;   // 采样密度(与mask光栅化同口径)

// FNV哈希辅助(float位混入)
static inline uint64_t hashBits(uint64_t h, uint32_t b) {
    h ^= b; return h * 1099511628211ull;
}
static inline uint64_t hashF(uint64_t h, float f) {
    uint32_t b; std::memcpy(&b, &f, 4); return hashBits(h, b);
}
// (#15136) 字节流FNV: 大数据整块哈希(吞吐GB/s)。CurvePt=12B平凡布局无padding,
// 锚点数组整块哈希替代逐点3×hashF(千点矢量层×每帧2处对账调用=62ms/帧→13fps根因)。
// 位级敏感与原hashF一致(浮点memcpy位), 任意坐标/压力位变化即签名变化。
static inline uint64_t hashBytes(uint64_t h, const void* data, size_t bytes) {
    const uint8_t* p = (const uint8_t*)data;
    for (size_t i = 0; i < bytes; i++) { h ^= (uint64_t)p[i]; h *= 1099511628211ull; }
    return h;
}

// (#3040) SVG旁路显示字段混入签名(fillRule/cap/join/miter/paintOrder/spread/焦点/
// stops表/sgx/smode/dash/sibling): 旁路变更→矢量RT重渲(此前未入签名=改这些属性
// 显示缓存不刷新)。svg=0自绘曲线不混入(旧哈希逐位不变)。FNV-1a与既有签名同式。
static void hashSvgBypass(uint64_t& h, const Layer::VectorStyle& s) {
    auto mixb = [&h](uint32_t b) { h ^= (uint64_t)b; h *= 1099511628211ull; };
    auto mixf = [&mixb](float f) { uint32_t b; memcpy(&b, &f, 4); mixb(b); };
    if (!s.svg) return;
    mixb(0x535647u);                        // 'SVG'块标记
    mixb((uint32_t)s.sibling); mixb((uint32_t)s.fillRule);
    mixb((uint32_t)s.cap); mixb((uint32_t)s.join); mixf(s.miter);
    mixb((uint32_t)s.paintOrder); mixb((uint32_t)s.spread);
    mixf(s.fx); mixf(s.fy);
    mixb((uint32_t)s.smode);
    for (int i = 0; i < 4; i++) mixf(s.sgx[i]);
    int ns = s.nstops > Layer::VectorStyle::kMaxStops ? Layer::VectorStyle::kMaxStops : s.nstops;
    mixb((uint32_t)ns);
    for (int i = 0; i < ns; i++) {
        mixf(s.stopPos[i]);
        for (int k = 0; k < 4; k++) mixb(s.stopCol[i * 4 + k]);
    }
    int sn = s.snstops > Layer::VectorStyle::kMaxStops ? Layer::VectorStyle::kMaxStops : s.snstops;
    mixb((uint32_t)sn);
    for (int i = 0; i < sn; i++) {
        mixf(s.sstopPos[i]);
        for (int k = 0; k < 4; k++) mixb(s.sstopCol[i * 4 + k]);
    }
    int dc = s.dashCount > 8 ? 8 : s.dashCount;
    mixb((uint32_t)dc); mixf(s.dashOff);
    for (int i = 0; i < dc; i++) mixf(s.dash[i]);
    // (#3199) 滤镜族参数入签名(fur/shadow变化→RT重渲; glow此前遗漏一并补)
    mixf(s.glowSigma);
    mixf(s.furScale); mixf(s.furFreq);
    mixb((uint32_t)s.furOct); mixb((uint32_t)s.furSeed);
    mixf(s.shadowSigma); mixf(s.shadowDx); mixf(s.shadowDy);
    for (int k = 0; k < 4; k++) mixb(s.shadowCol[k]);
    mixb((uint32_t)s.shadowGroup);
}

uint64_t layerVectorSignature(const Layer& l) {
    if (!l.isVectorLayer) return 0;    // (#15136) 整块哈希前提: 平凡布局无padding(结构演化引入padding需改回逐字段)
    static_assert(sizeof(Layer::CurvePt) == 3 * sizeof(float),
                  "CurvePt layout changed: update vector signature hashing");
    uint64_t h = 1469598103934665603ull;
    for (size_t ci = 0; ci < l.curveAnchors.size(); ci++) {
        const auto& pts = l.curveAnchors[ci];
        h = hashBits(h, (uint32_t)pts.size());
        bool open  = (ci < l.curveOpen.size()) && (l.curveOpen[ci] != 0);
        bool rect  = (ci < l.curveIsRect.size()) && l.curveIsRect[ci];
        bool inv   = (ci < l.curveInverted.size()) && (l.curveInverted[ci] != 0);
        h = hashBits(h, open ? 1u : 0u);
        h = hashBits(h, rect ? 2u : 0u);
        h = hashBits(h, inv ? 8u : 0u);   // (#2852) 反相标志参与签名(变化→RT重渲)
        // (#15136) 锚点整块字节哈希(CurvePt平凡布局, 语义=逐点位敏感不变)
        h = hashBytes(h, pts.data(), pts.size() * sizeof(pts[0]));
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
            h = hashBits(h, (uint32_t)s.gradMode);   // (#2858) 渐变模式参与签名(变化→RT重渲)
            h = hashF(h, s.gx1); h = hashF(h, s.gy1); h = hashF(h, s.gx2); h = hashF(h, s.gy2);
            hashSvgBypass(h, s);                     // (#3040) SVG旁路字段入签名(变化→RT重渲)
        }
    }
    return h;
}

bool layerVectorData(const Layer& l, VectorCurveData& out) {
    out.anchors.clear(); out.isRect.clear(); out.isOpen.clear();
    out.isInverted.clear(); out.styles.clear();
    for (size_t ci = 0; ci < l.curveAnchors.size(); ci++) {
        bool open  = (ci < l.curveOpen.size()) && (l.curveOpen[ci] != 0);
        bool rect  = (ci < l.curveIsRect.size()) && l.curveIsRect[ci];
        bool inv   = (ci < l.curveInverted.size()) && (l.curveInverted[ci] != 0);
        // 有效性(#2820口径): 闭合需≥3锚点, 非闭合≥2
        size_t need = open ? 2 : 3;
        if (l.curveAnchors[ci].size() < need) continue;
        out.anchors.push_back(l.curveAnchors[ci]);
        out.isRect.push_back(rect ? 1 : 0);
        out.isOpen.push_back(open ? 1 : 0);
        out.isInverted.push_back(inv ? 1 : 0);   // (#2852) 反相线框数据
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

// (#3191) R32F覆盖RT: polygonCoveragePass CS逐行精确光栅化输出(含fillRule
// resolve), vectorShadePass直读R通道 — 与RGBA8版互为回退(后端不支持R32F时
// 调用方退ensureCoverageRT走旧PS逐像素路径)。
static render::TexHandle s_covRTF = render::INVALID_TEX;
static int s_covFW = 0, s_covFH = 0;
static render::TexHandle ensureCoverageRTF(int w, int h) {
    auto* B = render::g_backend;
    if (!B) return render::INVALID_TEX;
    if (s_covRTF != render::INVALID_TEX && s_covFW == w && s_covFH == h)
        return s_covRTF;
    if (s_covRTF != render::INVALID_TEX) B->destroyTexture(s_covRTF);
    s_covRTF = B->createStagingTextureR32F(w, h);
    s_covFW = w; s_covFH = h;
    return s_covRTF;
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

// (#3182④) 辉光承载RT(复用): glowSigma>0曲线先画此透明底→separable gaussian
// blur(feGaussianBlur近似)→over合成矢量RT(柔和衰减光环, 替代硬边界实心圆)。
static render::TexHandle s_glowRT = render::INVALID_TEX;
static int s_glowW = 0, s_glowH = 0;
static render::TexHandle ensureGlowRT(int w, int h) {
    auto* B = render::g_backend;
    if (!B) return render::INVALID_TEX;
    if (s_glowRT != render::INVALID_TEX && s_glowW == w && s_glowH == h) return s_glowRT;
    if (s_glowRT != render::INVALID_TEX) B->destroyTexture(s_glowRT);
    s_glowRT = B->createStagingTexture(w, h);
    s_glowW = w; s_glowH = h;
    return s_glowRT;
}
static render::TexHandle s_glowTmpRT = render::INVALID_TEX;
static int s_glowTmpW = 0, s_glowTmpH = 0;
static render::TexHandle ensureGlowTmpRT(int w, int h) {
    auto* B = render::g_backend;
    if (!B) return render::INVALID_TEX;
    if (s_glowTmpRT != render::INVALID_TEX && s_glowTmpW == w && s_glowTmpH == h) return s_glowTmpRT;
    if (s_glowTmpRT != render::INVALID_TEX) B->destroyTexture(s_glowTmpRT);
    s_glowTmpRT = B->createStagingTexture(w, h);
    s_glowTmpW = w; s_glowTmpH = h;
    return s_glowTmpRT;
}

// (#3199) fur像素域位移承载RT(乒乓×2): 带fur形状先shade到RT[0](无几何扰动,
// 保真源位图)→svgDisplacePass位移重采样到RT[1]→over合成矢量RT。
// feDisplacementMap规范语义=源位图逐像素位移(浏览器同机制), 旧几何域近似
// 受cov边数预算约束欠采样=毛刺折线化稀疏根因; 像素域毛绒密度不受采样点
// 数限制且cov边数零增长(#3191红线安全)。blur/shadow复用glowTmpRT。
// (#3204根修) 旧实现单尺寸跟踪: fillPass先ensure(0)后ensure(1)两连调,
// ensure(1)的销毁循环必杀刚建的RT[0]→fur0悬空→beginPaintTarget失败→
// fur分支每帧恒fallthrough直shade=fur完全消失铁根因(播放态TV 2.07 vs
// 静态3.53的播放弱化主因)。改乒乓独立尺寸跟踪, 任何取用序零自毁。
static render::TexHandle s_furRT[2] = {render::INVALID_TEX, render::INVALID_TEX};
static int s_furW[2] = {0, 0}, s_furH[2] = {0, 0};
static render::TexHandle ensureFurRT(int idx, int w, int h) {
    auto* B = render::g_backend;
    if (!B || idx < 0 || idx > 1) return render::INVALID_TEX;
    if (s_furRT[idx] != render::INVALID_TEX && s_furW[idx] == w && s_furH[idx] == h)
        return s_furRT[idx];
    if (s_furRT[idx] != render::INVALID_TEX) {
        B->destroyTexture(s_furRT[idx]);
        s_furRT[idx] = render::INVALID_TEX;
    }
    s_furRT[idx] = B->createStagingTexture(w, h);
    s_furW[idx] = w; s_furH[idx] = h;
    return s_furRT[idx];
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

// (#2878统一链) 曲线采样+采样点压力回查(renderVectorCurvesToRT边线与
// vectorEdgeDabBatches同一条链): 采样点压力=最近锚点压力(样条过锚点,
// 容差内最近锚点≈真实参数位置)。fastNearestPress=滑窗O(N+M)实时链专用,
// false=全量扫描(显示/保存口径), 两者结果一致。
// (#14713) 非喷枪(shape!=2): 采样点压力=锚点压力**沿弧参数线性插值** —
// 最近锚点=弧粒度阶梯(两锚点间连线压力跳变无渐变, 合并稀疏锚点后粗阶梯
// 显性); 每弧S采样点(8段采样, rect非4角直角多边形=直线2点采样), 开放
// 末点=尾锚点压力, 闭合环形(k+1)%n。喷枪保持最近锚点(浓度=格分段语义,
// #14710等分打包守恒已仿真验证)。
void sampleCurveWithPress(const std::vector<Layer::CurvePt>& src, bool rect, bool open,
                          int canvasW, int canvasH, float ss,
                          float originX, float originY, bool fastNearestPress,
                          int shape,
                          std::vector<ImVec2>& px, std::vector<float>& pxP) {
    pxP.clear();
    sampleCurvePx(src, rect, open, canvasW, canvasH, ss, originX, originY, px);
    // (#14519) 仅当锚点存在非满压(压感<1或喷枪停留浓度>1)时回查(纯鼠标
    // 非停留笔画=全1跳过); 无此步压力数组空=重渲恒满压, 压感笔画收尾跳变
    bool hasPress = false;
    for (const auto& a : src)
        if (a.pressure < 0.999f || a.pressure > 1.001f) { hasPress = true; break; }
    if (hasPress && !px.empty() && !src.empty()) {
        pxP.resize(px.size());
        if (shape != 2) {
            // (#14713) 非喷枪=锚点压力沿弧参数线性插值
            const int n = (int)src.size();
            const int S = (rect && n != 4) ? 2 : 8;
            for (size_t i = 0; i < px.size(); i++) {
                size_t k = i / (size_t)S;
                const int j = (int)(i % (size_t)S);
                const float u = (float)j / (float)S;
                if (!open) k %= (size_t)n;              // 闭合环形
                size_t k2 = open ? (k + 1) : ((k + 1) % (size_t)n);
                if (k2 >= (size_t)n) k2 = (size_t)n - 1; // 开放末点
                pxP[i] = src[k].pressure +
                         (src[k2].pressure - src[k].pressure) * u;
            }
            return;
        }
        // 逆变换: px = norm*canvas*ss - origin*ss → norm=(px/ss+origin)/canvas
        const float invW = 1.f / (float)canvasW;
        const float invH = 1.f / (float)canvasH;
        if (fastNearestPress) {
            // (#14591/#14597) 实时渲染快速路径: 采样沿锚点序单调推进,
            // 最近锚点逐采样推进≤1(±8窗口兜自交回退), O(采样+锚点);
            // 全量扫描O(采样×锚点)=长笔画每次全量重渲数百ms卡死UI
            // (#14597实测)。仅实时链启用, 显示/保存口径逐位不变。
            size_t k = 0;
            for (size_t i = 0; i < px.size(); i++) {
                float nx = (px[i].x / ss + originX) * invW;
                float ny = (px[i].y / ss + originY) * invH;
                size_t lo = k > 8 ? k - 8 : 0;
                size_t hi = std::min(src.size(), k + 9);
                float best = 1e30f, pr = 1.f;
                for (size_t j = lo; j < hi; j++) {
                    float ddx = src[j].x - nx, ddy = src[j].y - ny;
                    float d2 = ddx * ddx + ddy * ddy;
                    if (d2 < best) { best = d2; pr = src[j].pressure; k = j; }
                }
                pxP[i] = pr;
            }
        } else {
            for (size_t i = 0; i < px.size(); i++) {
                float nx = (px[i].x / ss + originX) * invW;
                float ny = (px[i].y / ss + originY) * invH;
                float best = 1e30f, pr = 1.f;
                for (const auto& a : src) {
                    float ddx = a.x - nx, ddy = a.y - ny;
                    float d2 = ddx * ddx + ddy * ddy;
                    if (d2 < best) { best = d2; pr = a.pressure; }
                }
                pxP[i] = pr;
            }
        }
    }
}

// 闭合多边形边集: (px,py,qx,qy)×n
void polyEdges(const std::vector<ImVec2>& px, std::vector<float>& edges) {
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
// 笔迹渲染效果, #2878风主令: 矢量与像素零差异); 局部状态不污染进行中笔迹
// 的全局间距状态
// (#2846) ss=超采样系数: 半径/间距×ss(位置已是ss缩放坐标)→同一几何的
// 高分辨率dab放置
// (#14519) pxP=控制点压力(与px折线一一对应): 段内dab压力=段首压力
// (像素笔迹每段调用单压力的段阶梯语义); 输出dabP供paintEdgeDabs调制
void computeEdgeDabs(const std::vector<ImVec2>& px, const std::vector<float>& pxP,
                     const Layer::VectorStyle& st,
                     bool open, float ss,
                     std::vector<float>& dabX, std::vector<float>& dabY,
                     std::vector<float>& dabP, float& dabOpacity) {
    dabX.clear(); dabY.clear(); dabP.clear();
    dabOpacity = st.opacity;
    if (px.empty()) return;
    float radius = std::max(st.size, 0.f) * 0.5f * ss;
    if (radius <= 0.005f) return;
    // (#2878) 间距不再加密(旧textured加密+MAX被废除): 像素笔迹同款间距 —
    // 喷枪0.25r(ADD累积浓度∝速度/密度, #14519喷枪叠加)+粉笔/圆形0.1r(MAX)
    // (#14703风主令, 仅喷枪有浓度概念) 喷枪压力=浓度→**沉积密度**: 段内间距
    // =spacingBase/max(1,round(p)), 每枚dab单位压力(alpha=opacity, 不再把压力
    // 转换为大小/透明度)。旧"同位置round(p)枚副本"共享paintDabs位置哈希seed
    // (render_backend_dx11.cpp:1307) → brush_ps.hlsl:99-106颗粒discard同一图案
    // 重复ADD: 存留像素饱和、间隙永空 → 平均浓度≈density(仿真实测缓慢直线
    // -40%, 独立位置最少的直线丢最严重#14701); 加密间距恢复颗粒互补=与密集
    // 实时基线逐位同密度。零长段/补描点按round(p)枚沿局部方向黄金散布±spacingBase
    // (破同seed, 偏移≪笔宽不可见)。
    const bool spray = (st.shape == 2);
    const float spacingBase = std::max(1.f, radius * 0.25f);   // radius已含ss
    auto repOf = [](float p) { return p > 1.5f ? std::max(1, (int)std::lround(p)) : 1; };
    float dirX = 1.f, dirY = 0.f;   // 最近有效路径方向(零长段散布用)
    auto setDir = [&](float ax, float ay) {
        float l = std::sqrt(ax * ax + ay * ay);
        if (l > 1e-6f) { dirX = ax / l; dirY = ay / l; }
    };
    auto sprayCopies = [&](float x, float y, float p) {
        int rep = repOf(p);
        for (int c = 0; c < rep; c++) {
            float t = rep > 1 ? ((float)c + 0.5f) / (float)rep - 0.5f : 0.f;
            dabX.push_back(x + dirX * t * spacingBase);
            dabY.push_back(y + dirY * t * spacingBase);
            dabP.push_back(1.f);
        }
    };
    StrokeDabState ds;   // 局部残留状态(remDist=0 → 首调用放置初始dab)
    size_t before, beforeP;
    auto dabsOf = [&](float lx, float ly, float cx, float cy, float spOv) {
        before = dabX.size();
        strokeComputeDabsCore(lx, ly, cx, cy, radius, st.shape,
                              st.opacity, 1.f, false, &ds, dabX, dabY,
                              dabOpacity, spOv);
        beforeP = dabP.size();
    };
    if (px.size() > 1) setDir(px[1].x - px[0].x, px[1].y - px[0].y);
    // 初始dab(同笔迹起笔语义)
    if (spray) {
        sprayCopies(px[0].x, px[0].y, pxP.empty() ? 1.f : pxP[0]);
        ds.remDist = 0.f;
    } else {
        dabsOf(px[0].x, px[0].y, px[0].x, px[0].y, 0.f);
        for (size_t i = 0; i < dabX.size() - beforeP; i++)
            dabP.push_back(pxP.empty() ? 1.f : pxP[0]);
    }
    for (size_t i = 1; i < px.size(); i++) {
        float p0 = pxP.empty() ? 1.f : (i - 1 < pxP.size() ? pxP[i-1] : 1.f);
        float p1 = pxP.empty() ? 1.f : (i < pxP.size() ? pxP[i] : 1.f);
        const float sdx = px[i].x - px[i-1].x, sdy = px[i].y - px[i-1].y;
        const float segLen2 = sdx * sdx + sdy * sdy;
        setDir(sdx, sdy);
        // 喷枪: 压力→本段间距**连续**调制(#14710: repOf round量化把dens∈[1,1.5)
        // 抹成1=快画段浓度补偿丢失; 连续=守恒精确; 段内压力渐变用中值近似,
        // 采样段=弧/8粒度; dens<1(滚轮调低浓度)→间距更宽=更淡)
        float dens = std::max(0.05f, 0.5f * (p0 + p1));
        dabsOf(px[i-1].x, px[i-1].y, px[i].x, px[i].y,
               spray ? spacingBase / dens : 0.f);
        // (#14524) 段内dab压力=两端锚点压力**线性插值**(按dab在段内位置t) —
        // 相邻控制点压力不同时连线渲染平滑过渡(粗细渐变), 非段首阶梯突变;
        // 像素笔迹每段单压力为实时采样粒度, 矢量锚点级压力→插值=正确语义
        // (喷枪压力已折算为间距密度, dabP恒1不进alpha调制)
        for (size_t k = 0, n = dabX.size() - before; k < n; k++) {
            if (spray) { dabP.push_back(1.f); continue; }
            float t = 0.f;
            if (segLen2 > 1e-12f) {
                float ddx = dabX[before + k] - px[i-1].x, ddy = dabY[before + k] - px[i-1].y;
                t = std::clamp((ddx * sdx + ddy * sdy) / segLen2, 0.f, 1.f);
            }
            dabP.push_back(p0 + (p1 - p0) * t);
        }
        // (#14072-7/#2878) 段无dab(间距残差>段长的跳段): 补段起点dab并
        // 重置间距残差 — 旧版只补点不重置remDist, 连续跳段时残差继续
        // 累积(段起点间出现>spacing空隙=边线带内竖向绿缝根因)
        if (dabX.size() == before) {
            if (spray) sprayCopies(px[i-1].x, px[i-1].y, p0);
            else { dabX.push_back(px[i-1].x); dabY.push_back(px[i-1].y); dabP.push_back(p0); }
            ds.remDist = 0.f;
        }
    }
    // (#14072-7) 尾段残差不足spacing时终点前无dab=缝隙,
    // 强制补路径终点dab
    if (!dabX.empty()) {
        float ex = px.back().x, ey = px.back().y;
        float dx2 = ex - dabX.back(), dy2 = ey - dabY.back();
        float eps2 = 0.25f * ss * ss;   // (#2846) 0.5画布px阈值×ss(坐标已缩放)
        if (dx2 * dx2 + dy2 * dy2 > eps2) {
            if (spray) sprayCopies(ex, ey, pxP.empty() ? 1.f : pxP.back());
            else { dabX.push_back(ex); dabY.push_back(ey); dabP.push_back(pxP.empty() ? 1.f : pxP.back()); }
        }
    }
    // (#2830) 闭合曲线闭合段补描: sampleClosedCurve每弧只采j=0..segs-1(不含
    // 下一锚点), 采样终点距起点恒为1个采样步长而非重合 — 圆形/椭圆等稀疏
    // 锚点曲线(自动识别N=16/precision个)该步长=周长/(N*8)可达数十px, 端点
    // dab半径盖不住=线框缝隙(此前#14072-7误设终点≈起点未覆盖此段)。
    // 终点dab已保证, 闭合段按同一间距状态补描, 段内间隔≤spacing无可见缝
    if (!open && px.size() >= 3) {
        float p0 = pxP.empty() ? 1.f : pxP.back();
        float p1 = pxP.empty() ? 1.f : pxP[0];
        const float sdx = px[0].x - px.back().x, sdy = px[0].y - px.back().y;
        const float segLen2 = sdx * sdx + sdy * sdy;
        setDir(sdx, sdy);
        float dens = std::max(0.05f, 0.5f * (p0 + p1));
        dabsOf(px.back().x, px.back().y, px[0].x, px[0].y,
               spray ? spacingBase / dens : 0.f);
        // (#14524) 闭合段dab压力=尾→首线性插值(平滑过渡; 喷枪已折算间距密度)
        for (size_t k = 0, n = dabX.size() - before; k < n; k++) {
            if (spray) { dabP.push_back(1.f); continue; }
            float t = 0.f;
            if (segLen2 > 1e-12f) {
                float ddx = dabX[before + k] - px.back().x, ddy = dabY[before + k] - px.back().y;
                t = std::clamp((ddx * sdx + ddy * sdy) / segLen2, 0.f, 1.f);
            }
            dabP.push_back(p0 + (p1 - p0) * t);
        }
    }
}

// (#2878统一链) dab分桶+桶级调制(喷枪桶压力=叠加量→alpha×clamp(p,1,8.3);
// 其他形状=压感硬度线性插值: 半径×pow(p,0.75(1-h))+alpha×pow(p,h)):
// renderVectorCurvesToRT边线(paintEdgeDabs)与像素收尾变换层烧录
// (vectorEdgeDabBatches)共用同一条调制链 — 两模式透明度/粗细逐位一致。
void bucketEdgeDabs(const std::vector<float>& dabX, const std::vector<float>& dabY,
                    const std::vector<float>& dabP, const Layer::VectorStyle& st,
                    float baseRadius, float opa,
                    std::vector<EdgeDabBatch>& out) {
    out.clear();
    if (dabX.empty()) return;
    const int kBuckets = 32;
    // (#14526) 喷枪压力域[0,8.3](合并组叠加量), 其他形状[0,1](压感)
    const bool spray = (st.shape == 2);
    const float kSprayMax = 8.3f;
    static std::vector<int> bIdx[kBuckets];
    for (int k = 0; k < kBuckets; k++) bIdx[k].clear();
    for (size_t i = 0; i < dabX.size(); i++) {
        float p = (i < dabP.size()) ? dabP[i] : 1.f;
        if (!spray) p = std::clamp(p, 0.f, 1.f);
        int k = spray
            ? std::min(kBuckets - 1, (int)(std::min(p, kSprayMax) / kSprayMax * kBuckets))
            : std::min(kBuckets - 1, (int)(p * kBuckets));
        bIdx[k].push_back((int)i);
    }
    // (#14524) 压感调制参数(硬度线性插值; 喷枪shape==2不受压感)
    const float modH = (st.shape == 2) ? -1.f : std::clamp(st.hardness, 0.f, 1.f);
    for (int k = 0; k < kBuckets; k++) {
        if (bIdx[k].empty()) continue;
        float radius = baseRadius;
        float bucketOpa = std::clamp(opa, 0.f, 1.f);
        if (spray) {
            // (#14526) 喷枪: 桶压力=叠加量→alpha×clamp(p,1,8.3)
            float p = (k + 0.5f) * (kSprayMax / kBuckets);
            bucketOpa *= std::clamp(p, 1.f, kSprayMax);
        } else {
            // (#3383) 顶桶代表压力取1.0: 鼠标满压p=1落桶31, 旧中心31.5/32=0.984
            // →opa=pow(0.984,hardness)<1→"透明=1仍半透明"根因; 其余桶保持中心
            // (压感笔stroke近似不变)。
            float p = (k == kBuckets - 1) ? 1.f : (k + 0.5f) / kBuckets;
            if (modH >= 0.f) {
                radius *= std::max(0.05f, std::pow(p, 0.75f * (1.f - modH)));
                bucketOpa *= std::max(0.02f, std::pow(p, modH));
            }
        }
        EdgeDabBatch& b = out.emplace_back();
        b.radius = radius;
        b.opacity = bucketOpa;
        for (int idx : bIdx[k]) { b.x.push_back(dabX[idx]); b.y.push_back(dabY[idx]); }
    }
}

// (#2878) 边线绘制=像素笔迹同一paintDabs调用(blendMode=0: 喷枪shape==2
// 自动走ADD累积/粉笔·圆形·斜条走MAX — 与像素模式混合语义逐位一致;
// 旧blendMode=3(MAX+满基alpha)被废除: 风主令矢量与像素零差异)。
// (#14524风主令) 压力分桶: dab压力→桶内同压力, 压感调制=大小+透明度由
// **硬度**线性插值(硬度0=毛笔只控大小pow(p,0.75), 硬度1=金刚石只控透明
// 度p, 中间线性分配; 与实时调制同式; 喷枪完全不受压感—叠加纯由时间
// 决定); prSz/prOp字段废弃; 桶数32视觉平滑。
// (#14526风主令) 喷枪压力=同位置合并组的**叠加次数**(可>1, 不clamp):
// computeEdgeDabs停留等效展开为N枚单位dab(ADD线性=像素链停留语义,
// 透明度=累积速率); 相邻组压力段内线性插值=浓度沿连线渐变; 压感笔
// 喷枪实时压力恒1不受影响。
// (#2878) deterministicSeed=true: 颗粒种子确定性 — 喷枪per-dab位置哈希
// (互补=连续喷涂); 粉笔strokeSeed=首锚点归一化坐标哈希(editor::vectorStrokeSeed,
// 调用方传入)整笔画共用(重叠不互补=颗粒感+露填充色#14490, 像素模式per-stroke
// 语义) → 增量渲染(起笔点同式)与全量重渲恒等。
// (#2878统一链) selTex/cmask=像素模式选区/通道掩码(渲染链统一后像素模式
// 实时渲染复用本函数; 矢量口径INVALID/0xF)
static bool paintEdgeDabs(render::TexHandle dstRT, int W, int H,
                          const std::vector<float>& dabX, const std::vector<float>& dabY,
                          const std::vector<float>& dabP,
                          const Layer::VectorStyle& st, float ss,
                          float r, float g, float b, float opa,
                          float strokeSeed,
                          render::TexHandle selTex = render::INVALID_TEX,
                          int cmask = 0xF) {
    auto* B = render::g_backend;
    if (dabX.empty() || !B) return false;
    const float baseRadius = std::max(st.size, 0.f) * 0.5f * ss;   // (#2846) 半径×ss
    // (#3404) AA渐变带下限: smoothFade渐变带=radius*(1-hardness), 高硬度
    // (hardness≈1)笔迹1px硬边=100%显示锯齿根因。显示RT渲染链保证渐变带
    // ≥min(2px, 半径/2)画布域(屏幕域2px×show; 数学与渲染密度ss无关, ss
    // 放大半径同时等比放大渐变带)。仅软化显示: 保存像素/实时笔刷/CPU烘焙
    // (rasterizeVectorLayerCPU)语义不动。
    float hEff = st.hardness;
    const float radiusCanvas = std::max(st.size, 0.f) * 0.5f;
    if (radiusCanvas > 1e-3f) {
        const float fadeMin = std::min(2.f, radiusCanvas * 0.5f);
        hEff = std::min(hEff, 1.f - fadeMin / radiusCanvas);
    }
    static std::vector<EdgeDabBatch> batches;
    bucketEdgeDabs(dabX, dabY, dabP, st, baseRadius, opa, batches);
    for (const auto& bat : batches) {
        if (bat.x.empty()) continue;
        if (!B->beginPaintTarget(dstRT)) return false;
        B->paintDabs(bat.x.data(), bat.y.data(), (int)bat.x.size(), bat.radius, hEff,
                     bat.opacity, r, g, b,
                     0, W, H, selTex, st.shape, cmask, true,
                     st.shape == 3 ? strokeSeed : -1.f);
        B->endPaintTarget();
    }
    return true;
}

// ── (#3040④⑤ S2a) SVG描边带多边形构造 ────────────────────────────────
// SVG stroke=恒宽折线偏移带(段矩形+外角join补形+端cap), dash=弧长参数化通断
// 状态机(SVG1.1 §11.4: 图案位置u=(s+dashOff) mod P, 偶数索引段=on)。带多边形
// 喂polygonCoveragePass(同向并集|winding|≥1解析AA)+vectorShadePass按像素t上色
// → butt平端/square外延r/round扇形/miter尖/bevel弦/miterlimit截断/dash端点
// 全部解析精确(替代dab链圆头双端近似)。仅SVG曲线(st.svg=1)走本链;
// fcc自绘曲线保持dab链压感语义零回归。
static const float kBandPi = 3.14159265358979f;

static inline ImVec2 bandPerp(const ImVec2& d) { return ImVec2(-d.y, d.x); }
static inline ImVec2 bandDir(const ImVec2& a, const ImVec2& b) {
    float dx = b.x - a.x, dy = b.y - a.y;
    float l = std::sqrt(dx * dx + dy * dy);
    return (l > 1e-6f) ? ImVec2{ dx / l, dy / l } : ImVec2{ 0.f, 0.f };
}

// 顶点i的前向(backward=true)/后向入射方向: 跳过重合采样点(Catmull-Rom尖角
// 重复锚点产生零长段, 直接取相邻点会误判无转角而跳过join补形), cyclic=闭合环绕。
static bool bandDirScan(const std::vector<ImVec2>& q, int i, bool backward, bool cyclic, ImVec2& d) {
    const int n = (int)q.size();
    for (int step = 1; step < n; step++) {
        int k = backward ? i - step : i + step;
        if (cyclic) k = ((k % n) + n) % n;
        else if (k < 0 || k >= n) return false;
        d = backward ? bandDir(q[(size_t)k], q[(size_t)i]) : bandDir(q[(size_t)i], q[(size_t)k]);
        if (d.x != 0.f || d.y != 0.f) return true;
    }
    return false;
}

// 多边形追加(统一CCW绕向: shoelace<0反转顶点序 — 带并集要求同向, 异向重叠区
// 绕组相消=空洞)。逐边输出(px,py,qx,qy)。
static void bandAppendPoly(std::vector<float>& edges, const ImVec2* pts, int cnt) {
    if (cnt < 3) return;
    double area = 0.0;
    for (int i = 0; i < cnt; i++) {
        const ImVec2& a = pts[i], &b = pts[(i + 1) % cnt];
        area += (double)a.x * b.y - (double)b.x * a.y;
    }
    auto putEdge = [&](const ImVec2& p, const ImVec2& q) {
        edges.insert(edges.end(), { p.x, p.y, q.x, q.y });
    };
    if (area >= 0.0) {
        for (int i = 0; i < cnt; i++) putEdge(pts[i], pts[(i + 1) % cnt]);
    } else {
        for (int i = cnt - 1; i >= 0; i--) putEdge(pts[i], pts[(i - 1 + cnt) % cnt]);
    }
}

// 转角外侧补形: d1入向/d2出向单位向量, r=半宽。cross(d1,d2)>0=左转, 外侧=右
// (法线取负)。P1/P2=两外缘端点。miter点M=外缘射线交点(P1+t·d1=P2+u·d2)。
// join: 0=miter(|M-V|≤r·miterLimit→四边形(V,P1,M,P2), 超限→bevel)
//       1=round(V圆心r扇形短弧P1→P2=外角) 2=bevel(三角形(V,P1,P2)弦截断)
static void bandJoinWedge(std::vector<float>& edges, const ImVec2& V,
                          const ImVec2& d1, const ImVec2& d2, float r,
                          int join, float miterLimit) {
    float cr = d1.x * d2.y - d1.y * d2.x;
    float dt = d1.x * d2.x + d1.y * d2.y;
    if (cr > -1e-4f && cr < 1e-4f) return;   // 共线/反折: 无外角缺口
    if (dt > 0.9998f) return;                // 几乎同向: 缺口可忽略
    float sgn = (cr > 0) ? -1.f : 1.f;
    ImVec2 n1 = bandPerp(d1), n2 = bandPerp(d2);
    ImVec2 P1{ V.x + sgn * n1.x * r, V.y + sgn * n1.y * r };
    ImVec2 P2{ V.x + sgn * n2.x * r, V.y + sgn * n2.y * r };
    if (join == 1) {                         // round: 短弧扇形(两外法线夹角=转角≤π, 短弧即外角)
        float a1 = std::atan2(P1.y - V.y, P1.x - V.x);
        float a2 = std::atan2(P2.y - V.y, P2.x - V.x);
        float sweep = a2 - a1;
        while (sweep > kBandPi) sweep -= 2.f * kBandPi;
        while (sweep < -kBandPi) sweep += 2.f * kBandPi;
        int steps = std::min(48, std::max(3, (int)std::ceil(std::fabs(sweep) / 0.25f)));
        std::vector<ImVec2> fan; fan.reserve((size_t)steps + 2);
        fan.push_back(V);
        for (int i = 0; i <= steps; i++) {
            float a = a1 + sweep * (float)i / (float)steps;
            fan.push_back(ImVec2{ V.x + cosf(a) * r, V.y + sinf(a) * r });
        }
        bandAppendPoly(edges, fan.data(), (int)fan.size());
        return;
    }
    // miter交点: t = cross(P2-P1, d2)/cross(d1, d2)
    ImVec2 w{ P2.x - P1.x, P2.y - P1.y };
    float t = (w.x * d2.y - w.y * d2.x) / cr;
    ImVec2 M{ P1.x + d1.x * t, P1.y + d1.y * t };
    float miterLen = std::sqrt((M.x - V.x) * (M.x - V.x) + (M.y - V.y) * (M.y - V.y));
    if (join == 0 && miterLen <= r * miterLimit) {
        ImVec2 quad[4] = { V, P1, M, P2 };
        bandAppendPoly(edges, quad, 4);
    } else {                                 // bevel(含miter超限截断)
        ImVec2 tri[3] = { V, P1, P2 };
        bandAppendPoly(edges, tri, 3);
    }
}

// 端cap: dirOut=外侧单位向量(离开路径)。butt=平端(段矩形端边自带), square=
// 沿dirOut外延r方形(SVG: 延伸长度=半宽), round=圆心E半径r经dirOut的π半圆扇形。
static void bandCap(std::vector<float>& edges, const ImVec2& E, const ImVec2& dirOut,
                    float r, int cap) {
    if (cap == 0) return;
    ImVec2 n = bandPerp(dirOut);
    if (cap == 2) {
        ImVec2 quad[4] = {
            ImVec2{ E.x + n.x * r, E.y + n.y * r },
            ImVec2{ E.x + n.x * r + dirOut.x * r, E.y + n.y * r + dirOut.y * r },
            ImVec2{ E.x - n.x * r + dirOut.x * r, E.y - n.y * r + dirOut.y * r },
            ImVec2{ E.x - n.x * r, E.y - n.y * r }
        };
        bandAppendPoly(edges, quad, 4);
        return;
    }
    float a0 = std::atan2(n.y, n.x);
    // 外半圆恒从+n沿CW经dirOut到-n(perp=+90° ⇒ a0-π=a(-n), 途中过dirOut) —
    // 与atan2环绕无关, 无需归一。
    float sweep = -kBandPi;
    int steps = std::min(32, std::max(4, (int)std::ceil(sweep / -0.25f)));
    std::vector<ImVec2> fan; fan.reserve((size_t)steps + 2);
    fan.push_back(E);
    for (int i = 0; i <= steps; i++) {
        float a = a0 + sweep * (float)i / (float)steps;
        fan.push_back(ImVec2{ E.x + cosf(a) * r, E.y + sinf(a) * r });
    }
    bandAppendPoly(edges, fan.data(), (int)fan.size());
}

// dash通断区间(弧长参数化状态机): on段列表∩[0,total]升序。全零/无dash=整条。
static void svgDashOnRanges(float total, const float* dash, int cnt, float off,
                            std::vector<std::pair<float, float>>& ons) {
    ons.clear();
    if (cnt <= 0 || total <= 0.f) { ons.push_back({ 0.f, total }); return; }
    float pat[16]; int m = cnt > 16 ? 16 : cnt;
    float P = 0.f;
    for (int i = 0; i < m; i++) { pat[i] = dash[i] > 0.f ? dash[i] : 0.f; P += pat[i]; }
    if (P <= 1e-6f) { ons.push_back({ 0.f, total }); return; }   // 全零=实线兜底
    if (m & 1) { for (int i = 0; i < m; i++) pat[m + i] = pat[i]; m *= 2; P *= 2.f; }  // 奇数翻倍
    float acc = 0.f;
    for (int k = 0; k < m && (int)ons.size() <= 4096; k += 2) {
        float onA = acc, onB = acc + pat[k];
        acc += pat[k]; if (k + 1 < m) acc += pat[k + 1];
        if (onB - onA <= 1e-6f) continue;                        // 零长on段跳过
        float base = onA - off;                                  // u=(s+off) mod P ⇔ s=onA-off+jP
        for (float j = std::floor((0.f - base) / P); ; j += 1.f) {
            float a = base + j * P, b = onB - off + j * P;
            if (a >= total) break;
            if (b > 0.f) ons.push_back({ std::max(a, 0.f), std::min(b, total) });
            if ((int)ons.size() > 4096) break;                   // 病态微dash护栏(退化为已生成区间)
        }
    }
    std::sort(ons.begin(), ons.end());
}

// 主构造: 采样折线→描边带边集。px=RT像素, closed含尾→首闭合段(sampleClosedCurve
// 不含末点重复, 环走模n)。dash值须已×ss(RT像素)。
static void svgStrokeBandEdges(const std::vector<ImVec2>& pxIn, bool closed, float r,
                               int cap, int join, float miterLimit,
                               const float* dash, int dashCount, float dashOff,
                               std::vector<float>& edges) {
    // (#3353根修) 近重合采样点去重: CR参数化退化(高拐角)与动画变换烘焙浮点抖动
    // 产生近重复点(间距<eps)→退化段矩形(零面积边)+bandDirScan噪声方向→join楔形
    // 位移/退化=描边拐角破面根因。eps=0.05px远小于任何描边半宽, 不丢真实拐角;
    // 静态路径精确重合点(≤1e-6)同被清理。
    const float kDedupEpsSq = 0.05f * 0.05f;
    std::vector<ImVec2> px;
    px.reserve(pxIn.size());
    for (const ImVec2& p : pxIn) {
        if (px.empty()) { px.push_back(p); continue; }
        float dx = p.x - px.back().x, dy = p.y - px.back().y;
        if (dx * dx + dy * dy >= kDedupEpsSq) px.push_back(p);
    }
    if (closed && px.size() >= 2) {   // 闭合环尾首近重合去重(避免零长闭合段)
        float dx = px.front().x - px.back().x, dy = px.front().y - px.back().y;
        if (dx * dx + dy * dy < kDedupEpsSq) px.pop_back();
    }
    const int n = (int)px.size();
    if (n < 2 || r <= 0.01f) return;
    const int segs = closed ? n : n - 1;
    std::vector<float> segLen((size_t)segs), cum((size_t)segs + 1, 0.f);
    for (int i = 0; i < segs; i++) {
        const ImVec2& a = px[(size_t)i % (size_t)n], &b = px[(size_t)(i + 1) % (size_t)n];
        segLen[(size_t)i] = std::hypotf(b.x - a.x, b.y - a.y);
        cum[(size_t)i + 1] = cum[(size_t)i] + segLen[(size_t)i];
    }
    float total = cum[(size_t)segs];
    if (total <= 1e-6f) return;

    // 段矩形+端件生成器(子折线q, interiorJoins=内部顶点转角补形, capEnds=两端cap)
    auto emitRun = [&](const std::vector<ImVec2>& q, bool capEnds) {
        const int m = (int)q.size();
        if (m < 2) return;
        for (int i = 0; i < m - 1; i++) {
            ImVec2 d = bandDir(q[(size_t)i], q[(size_t)i + 1]);
            if (d.x == 0.f && d.y == 0.f) continue;
            ImVec2 nn = bandPerp(d);
            ImVec2 quad[4] = {
                ImVec2{ q[(size_t)i].x + nn.x * r, q[(size_t)i].y + nn.y * r },
                ImVec2{ q[(size_t)i + 1].x + nn.x * r, q[(size_t)i + 1].y + nn.y * r },
                ImVec2{ q[(size_t)i + 1].x - nn.x * r, q[(size_t)i + 1].y - nn.y * r },
                ImVec2{ q[(size_t)i].x - nn.x * r, q[(size_t)i].y - nn.y * r }
            };
            bandAppendPoly(edges, quad, 4);
        }
        for (int i = 1; i < m - 1; i++) {                       // 内部顶点join补形
            ImVec2 din, dout;                                    // (方向扫描跳过重复锚点零长段)
            if (!bandDirScan(q, i, true, false, din)) continue;
            if (!bandDirScan(q, i, false, false, dout)) continue;
            bandJoinWedge(edges, q[(size_t)i], din, dout, r, join, miterLimit);
        }
        if (capEnds) {
            ImVec2 d0, dL;
            if (bandDirScan(q, 0, false, false, d0)) bandCap(edges, q[0], ImVec2{ -d0.x, -d0.y }, r, cap);
            if (bandDirScan(q, m - 1, true, false, dL)) bandCap(edges, q[(size_t)m - 1], dL, r, cap);
        }
    };

    if (dashCount <= 0) {
        if (closed) {                                           // 闭合环: 无端cap, 全顶点join(含首顶点环闭合角)
            std::vector<ImVec2> loop = px;
            loop.push_back(px[0]);                              // 尾→首闭合段矩形
            emitRun(loop, false);
            ImVec2 din, dout;                                   // 首顶点环接合角(cyclic扫描抗重复锚点)
            if (bandDirScan(loop, 0, true, true, din) && bandDirScan(loop, 0, false, true, dout))
                bandJoinWedge(edges, px[0], din, dout, r, join, miterLimit);
        } else {
            emitRun(px, true);
        }
        return;
    }

    std::vector<std::pair<float, float>> ons;
    svgDashOnRanges(total, dash, dashCount, dashOff, ons);
    auto pointAt = [&](float s) -> ImVec2 {
        int i = 0; while (i < segs - 1 && cum[(size_t)i + 1] <= s) i++;
        float t = (s - cum[(size_t)i]) / std::max(segLen[(size_t)i], 1e-6f);
        const ImVec2& a = px[(size_t)i % (size_t)n], &b = px[(size_t)(i + 1) % (size_t)n];
        return ImVec2{ a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t };
    };
    for (const auto& rg : ons) {
        if (rg.second - rg.first <= 1e-4f) continue;
        int i0 = 0; while (i0 < segs - 1 && cum[(size_t)i0 + 1] <= rg.first) i0++;
        std::vector<ImVec2> q; q.push_back(pointAt(rg.first));
        for (int k = i0 + 1; k <= segs - 1 && cum[(size_t)k] < rg.second; k++)
            q.push_back(px[(size_t)k % (size_t)n]);
        q.push_back(pointAt(rg.second));
        emitRun(q, true);                                       // dash端点按linecap通断补形
    }
}

// (#3040②) nanosvg paintOrder(3槽×2bit: 槽i(bits 2i..2i+1)=第i位绘制的paint类型,
// 0=fill/1=markers/2=stroke; 默认encode(fill,stroke,markers)): stroke槽位在fill
// 槽位之前 ⇒ 描边先画被填充盖住内半(paint-order="stroke"观感修复)。markers未渲染
// 跳过; 异常编码→默认fill先。
static bool svgStrokePaintFirst(int paintOrder) {
    int fillSlot = -1, strokeSlot = -1;
    for (int s = 0; s < 3; s++) {
        int v = (paintOrder >> (2 * s)) & 3;
        if (v == 0 && fillSlot < 0) fillSlot = s;
        else if (v == 2 && strokeSlot < 0) strokeSlot = s;
    }
    if (fillSlot < 0 || strokeSlot < 0) return false;
    return strokeSlot < fillSlot;
}

// (#3278) sibling 组渲染(边合并+组首样式统一 shade)的连锁兼容判定:
// 组内**双方都有有效填充**且填充渲染参数不一致 → 拆组 — 异源组(如 use
// 展开副本: 树干rect褐+树冠path绿)整组被首条样式染色(路边小树全褐根因)。
// 一方无填充(fill=none, fill+stroke 拆分对)不拆: 无填充曲线不进 fillEdges,
// fst 取组内首个有效填充曲线; 描边侧同口径。fillRule 随组首 cov 消费也须一致。
static bool svgFillPaintOn(const Layer::VectorStyle& s) {
    return s.gradFill && (s.gc1[3] > 0 || s.gc2[3] > 0);
}
static bool svgStrokePaintOn(const Layer::VectorStyle& s) {
    return s.size > 0.01f && s.opacity > 0.01f && s.color[3] > 0;
}
static bool svgFillStyleEq(const Layer::VectorStyle& a, const Layer::VectorStyle& b) {
    if (a.gradFill != b.gradFill || a.gradMode != b.gradMode ||
        a.spread != b.spread || a.fillRule != b.fillRule) return false;
    if (memcmp(a.gc1, b.gc1, 4) != 0 || memcmp(a.gc2, b.gc2, 4) != 0) return false;
    if (a.gx1 != b.gx1 || a.gy1 != b.gy1 || a.gx2 != b.gx2 || a.gy2 != b.gy2 ||
        a.fx != b.fx || a.fy != b.fy) return false;
    if (a.nstops != b.nstops) return false;
    if (a.nstops > 0 && (memcmp(a.stopPos, b.stopPos, sizeof(float) * a.nstops) != 0 ||
                         memcmp(a.stopCol, b.stopCol, 4 * a.nstops) != 0)) return false;
    return true;
}
static bool svgStrokeStyleEq(const Layer::VectorStyle& a, const Layer::VectorStyle& b) {
    if (a.snstops != b.snstops || a.smode != b.smode) return false;
    if (a.snstops > 0) {
        if (memcmp(a.sstopPos, b.sstopPos, sizeof(float) * a.snstops) != 0 ||
            memcmp(a.sstopCol, b.sstopCol, 4 * a.snstops) != 0 ||
            memcmp(a.sgx, b.sgx, sizeof(float) * 4) != 0) return false;
    } else if (memcmp(a.color, b.color, 4) != 0) return false;
    if (a.size != b.size || a.opacity != b.opacity) return false;
    if (a.cap != b.cap || a.join != b.join || a.miter != b.miter) return false;
    if (a.dashCount != b.dashCount || a.dashOff != b.dashOff) return false;
    if (a.dashCount > 0 && memcmp(a.dash, b.dash, sizeof(float) * a.dashCount) != 0)
        return false;
    return true;
}
// 组首 a 与候选 b 是否可并入同组渲染
static bool svgStyleChainable(const Layer::VectorStyle& a, const Layer::VectorStyle& b) {
    if (svgFillPaintOn(a) && svgFillPaintOn(b) && !svgFillStyleEq(a, b)) return false;
    if (svgStrokePaintOn(a) && svgStrokePaintOn(b) && !svgStrokeStyleEq(a, b)) return false;
    return true;
}

// (#3182①/#3192①根修) fur毛绒扰动: feTurbulence(fractalNoise)+feDisplacementMap近似 —
// SVG语义(feDisplacementMap规范)=以噪声场重映射源图形坐标
// p' = p + scale·(noise(p·baseFrequency) - 0.5); 噪声通道∈[0,1]→(通道-0.5)∈[-0.5,0.5]
// → 振幅±scale/2(X/Y各取噪声R/G通道)。旧#3182误乘2→振幅=scale(2倍过大,毛呈夸张尖刺)。
// (#3196 v9) 毛刺密度根修: ①噪声场改2D各向同性(feTurbulence为2D分形噪声, 旧1D
// 斜投影噪声沿投影线相关→毛边斜条纹/形状偏波浪而非随机毛刺); ②位移前按噪声
// 半周期细分采样点(旧固定8段/arc步长~12px ≫ 噪声周期1.8px, 欠采样≈7×把毛刺
// 折线化=风主"fur效果太稀疏"根因); 细分上限4×/段护住cov边数(#3191性能红线)。
// 双octave(0.6/0.4)≈fractalNoise numOctaves=2; freq=baseFrequency×ss→RT像素域;
// 振幅=scale/2×ss。同一2D噪声场(固定seed)跨曲线连续(空间相邻→相位衔接,
// feTurbulence同文档同seed语义)。闭合多边形安全: 细分保首尾, 首尾点位移独立但
// polyEdges闭合边仍闭合(扰动后端点间)。
static float furHash2(float xi, float yi, float seed) {
    float s = sinf(xi * 127.1f + yi * 311.7f + seed * 74.7f) * 43758.5453f;
    return s - floorf(s);
}
static float furValueNoise2(float x, float y, float seed) {
    float xi = floorf(x), yi = floorf(y), xf = x - xi, yf = y - yi;
    xf = xf * xf * (3.f - 2.f * xf);   // smoothstep
    yf = yf * yf * (3.f - 2.f * yf);
    float a = furHash2(xi, yi, seed),       b = furHash2(xi + 1.f, yi, seed);
    float c = furHash2(xi, yi + 1.f, seed), d = furHash2(xi + 1.f, yi + 1.f, seed);
    return a + (b - a) * xf + (c - a) * yf + (a - b - c + d) * xf * yf;
}
// (#3199) seed 参数化(feTurbulence seed数据驱动, s2 fur=7/furFine=11);
// 几何域近似现在仅作 svgDisplacePass 未就绪期当帧兜底(主流渲染走像素域)。
static void furDisplace(std::vector<ImVec2>& px, float freq, float scale, float ss, int oct = 2,
                        float seed = 0.f) {
    if (px.size() < 2 || scale <= 0.01f || freq <= 1e-4f) return;
    const float amp = scale * ss;
    if (oct < 1) oct = 1;
    if (oct > 5) oct = 5;     // (#3196) numOctaves护性能(1..5, SVG规范常用≤4)
    // (#3196) 密度根修: 噪声半周期步长细分(≤4×/原始段, 护cov边数性能)
    const float halfPeriod = 0.5f / (freq * ss);
    const float step = halfPeriod < 0.75f ? 0.75f : halfPeriod;
    std::vector<ImVec2> dense;
    dense.reserve(px.size() * 4 + 8);
    for (size_t i = 0; i + 1 < px.size(); i++) {
        const ImVec2 a = px[i], b = px[i + 1];
        dense.push_back(a);
        float dx = b.x - a.x, dy = b.y - a.y;
        float len = sqrtf(dx * dx + dy * dy);
        int nseg = (int)(len / step);
        if (nseg > 4) nseg = 4;               // 上限: 单原始段最多4子段
        for (int k = 1; k <= nseg; k++) {
            float t = (float)k / (nseg + 1);
            dense.push_back({a.x + dx * t, a.y + dy * t});
        }
    }
    dense.push_back(px.back());
    px.swap(dense);
    // 2D各向同性噪声位移(X/Y通道独立seed=feTurbulence R/G通道语义);
    // oct 层分形叠加(频率×2 振幅×0.5, 归一)≈feTurbulence fractalNoise numOctaves
    for (auto& p : px) {
        float fx = p.x * freq * ss, fy = p.y * freq * ss;
        float n1 = 0.f, n2 = 0.f, wSum = 0.f, fMul = 1.f;
        for (int o = 0; o < oct; o++) {
            float w = (o == 0) ? 1.f : 0.5f;
            n1 += furValueNoise2(fx * fMul + o * 7.7f, fy * fMul + o * 3.1f, seed) * w;
            n2 += furValueNoise2(fx * fMul + o * 3.3f, fy * fMul + o * 9.7f, seed + 19.19f) * w;
            wSum += w;
            fMul *= 2.f;
        }
        n1 /= wSum;
        n2 /= wSum;
        p.x += amp * (n1 - 0.5f);
        p.y += amp * (n2 - 0.5f);
    }
}

// 曲线集→矢量RT(逐曲线: 填充覆盖→上色, 描边覆盖→上色; alpha-over累加)
// 编辑器与看图模式共用的唯一GPU矢量光栅化入口。(#2847风主令) scale=显示像素/
// 画布像素(可<1), originX/Y=光栅区域画布左上角, rtW/rtH=RT实际像素(0=整画布×scale)
// → RT覆盖画布**可见区域**按显示分辨率光栅化(内存由视口有界, 任意放大都清晰)。
// scale=1且origin=0与旧口径逐字一致(保存/缩略图路径)。
bool renderVectorCurvesToRT(int canvasW, int canvasH, const VectorCurveData& data,
                            uint32_t dstRT_, float scale,
                            float originX, float originY, int rtW, int rtH,
                            bool fastNearestPress,
                            render::TexHandle selTex, int cmask) {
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
    bool cleared = false;
    if (B->beginPaintTarget(dstRT)) {
        B->clearCurrentTarget(0.f, 0.f, 0.f, 0.f);
        B->endPaintTarget();
        cleared = true;
    } else {
        return false;
    }

    std::vector<ImVec2> px;
    std::vector<float> edges;

    // 样式→上色参数: useGrad=true=双端色渐变(控制点为画布归一化坐标);
    // 两端色均带alpha(#14000风主令)。(#2830)渐变仅用于闭合曲线填充
    // (#2858) 渐变模式随样式: 0=线性 1=径向 2=角度(渐变填充工具下拉选择)
    auto shade = [&](const Layer::VectorStyle& st, float opacity) {
        render::Backend::VectorShadeParams p = {};
        for (int k = 0; k < 4; k++) { p.col0[k] = st.gc1[k] / 255.f; p.col1[k] = st.gc2[k] / 255.f; }
        p.gx0 = cx(st.gx1); p.gy0 = cy(st.gy1);
        p.gx1 = cx(st.gx2); p.gy1 = cy(st.gy2);
        p.mode = (float)std::clamp(st.gradMode, 0, 2);   // 线性/径向/角度(需求#2858, shader同枚举)
        p.hasGrad = 1.f;
        p.opacity = opacity;
        // (#3040①) SVG旁路: spreadMethod折叠+多stop表+径向焦点(归一化→RT像素;
        // SVG1.1焦点须在圆内, 出圆钳制到0.95r沿f-c方向)。自绘曲线(st.svg=0)不
        // 触碰 → nstops=0/spread=0/shader回退双端lerp逐位旧口径零回归。
        if (st.svg) {
            p.spread = std::clamp(st.spread, 0, 2);
            if (st.nstops >= 2 && st.nstops <= Layer::VectorStyle::kMaxStops) {
                p.nstops = st.nstops;
                for (int i = 0; i < st.nstops; i++) {
                    p.stopPos[i] = st.stopPos[i];
                    for (int k = 0; k < 4; k++) p.stopCol[i * 4 + k] = st.stopCol[i * 4 + k] / 255.f;
                }
            }
            if ((int)p.mode == 1 && st.fx > -1e29f && st.fy > -1e29f) {
                float rx = p.gx1 - p.gx0, ry = p.gy1 - p.gy0;
                float rad = std::sqrt(rx * rx + ry * ry);
                float fxr = cx(st.fx), fyr = cy(st.fy);
                float ddx = fxr - p.gx0, ddy = fyr - p.gy0;
                float fl = std::sqrt(ddx * ddx + ddy * ddy);
                if (rad > 1e-6f && fl > rad * 0.95f) {
                    float kk = rad * 0.95f / std::max(fl, 1e-6f);
                    fxr = p.gx0 + ddx * kk; fyr = p.gy0 + ddy * kk;
                }
                p.hasFocus = 1; p.fx = fxr; p.fy = fyr;
            }
        }
        return p;
    };

    // (#3040①) SVG描边上色参数: 纯色=st.color(hasGrad=0); snstops≥2=描边渐变
    // (sgx端点归一化→RT像素+smode 0线性/1径向+stop表, spread共用填充口径——
    // 提取侧无独立描边spread字段, report注明)。透明度口径与dab链旧一致。
    auto strokeShade = [&](const Layer::VectorStyle& st) {
        render::Backend::VectorShadeParams p = {};
        for (int k = 0; k < 4; k++) {
            p.col0[k] = st.color[k] / 255.f; p.col1[k] = st.color[k] / 255.f;
        }
        p.opacity = st.opacity;
        if (st.svg && st.snstops >= 2 && st.snstops <= Layer::VectorStyle::kMaxStops) {
            p.gx0 = cx(st.sgx[0]); p.gy0 = cy(st.sgx[1]);
            p.gx1 = cx(st.sgx[2]); p.gy1 = cy(st.sgx[3]);
            p.mode = (float)std::clamp(st.smode, 0, 1);
            p.hasGrad = 1.f;
            p.nstops = st.snstops;
            p.spread = std::clamp(st.spread, 0, 2);
            for (int i = 0; i < st.snstops; i++) {
                p.stopPos[i] = st.sstopPos[i];
                for (int k = 0; k < 4; k++) p.stopCol[i * 4 + k] = st.sstopCol[i * 4 + k] / 255.f;
            }
            for (int k = 0; k < 4; k++) {
                p.col0[k] = st.sstopCol[k] / 255.f;
                p.col1[k] = st.sstopCol[(st.snstops - 1) * 4 + k] / 255.f;
            }
        } else {
            p.hasGrad = 0.f;
        }
        return p;
    };

    // 覆盖pass(covRT清零→polygonCoveragePass→挖孔erase 或 vectorShadePass上色)。
    // (#3040③) fillRule透传: 0=nonzero(|winding|旧口径)/1=evenodd(mod2奇偶)。
    auto runPass = [&](std::vector<float>& e, const render::Backend::VectorShadeParams& sp,
                       bool eraseMode, int fillRule = 0) {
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
        if (!B->polygonCoveragePass(cov, W, H, e.data(), (int)(e.size() / 4), bbox, fillRule)) return;
        if (eraseMode) { B->eraseCovTexPass(dstRT, cov); return; }   // (#2852) 挖孔: dst×(1-cov.r)
        B->vectorShadePass(dstRT, cov, W, H, sp, bbox);
    };

    // (#3199) fur像素域pass(feDisplacementMap精确语义): cov→shade到furRT0
    // (保真位图, 无几何扰动)→svgDisplacePass噪声场位移重采样到furRT1→
    // over合成dst。噪声坐标=filter userSpace: (p/ss+origin)×freq。静态路径
    // 无动画=仿射恒等。(#3204) displace/composite按bbox+amp余量限域(全槽
    // pass省成形状域pass)。返回false=shader未就绪(已kick后台)→调用方当帧
    // 直shade(毛绒缺失一帧, 形状不丢)。
    auto furOverPass = [&](const std::vector<float>& es,
                           const render::Backend::VectorShadeParams& sp,
                           const Layer::VectorStyle& st, int fillRule) -> bool {
        if (es.empty()) return true;
        float ex0 = 1e9f, ey0 = 1e9f, ex1 = -1e9f, ey1 = -1e9f;
        for (size_t i = 0; i + 3 < es.size(); i += 4) {
            ex0 = std::min({ex0, es[i], es[i + 2]});   ex1 = std::max({ex1, es[i], es[i + 2]});
            ey0 = std::min({ey0, es[i + 1], es[i + 3]}); ey1 = std::max({ey1, es[i + 1], es[i + 3]});
        }
        if (ex1 < ex0 || ey1 < ey0) return true;
        const float ampPx = st.furScale * ss;
        int fpad = std::max(2, (int)std::ceil(ampPx) + 2);   // 位移扩散余量(±amp/2)
        int fbbox[4] = { std::max(0, (int)std::floor(ex0) - fpad),
                         std::max(0, (int)std::floor(ey0) - fpad),
                         std::min(W - 1, (int)std::ceil(ex1) + fpad),
                         std::min(H - 1, (int)std::ceil(ey1) + fpad) };
        if (fbbox[2] < fbbox[0] || fbbox[3] < fbbox[1]) return true;
        render::TexHandle fur0 = ensureFurRT(0, W, H);
        render::TexHandle fur1 = ensureFurRT(1, W, H);
        if (fur0 == render::INVALID_TEX || fur1 == render::INVALID_TEX) return false;
        if (!B->polygonCoveragePass(cov, W, H, es.data(), (int)(es.size() / 4), fbbox, fillRule))
            return false;
        if (!B->beginPaintTarget(fur0)) return false;
        B->clearCurrentTarget(0.f, 0.f, 0.f, 0.f);
        B->endPaintTarget();
        if (!B->vectorShadePass(fur0, cov, W, H, sp, fbbox)) return false;
        render::Backend::SvgDisplaceParams dp;
        dp.freqOverSs = st.furFreq / ss;         // user×freq = p×freq/ss + origin×freq
        dp.amp = ampPx;                          // scale用户px→RT px
        dp.seed = (float)st.furSeed;
        dp.octaves = std::clamp(st.furOct, 1, 5);
        // (#3359根修) 动画帧CPU物化(svgAnimApplyToVectorData烘焙路径): 噪声场
        // 锚定形状局部空间——animXf=该曲线动画仿射(画布px域), 噪声采样
        // q = invA·(p/ss+origin)+t ·freq, 与GPU路径furPixelPass同数学。旧恒等
        // 口径下CPU兜底帧毛绒随形状移动采样静态噪声场=GPU/CPU帧交替闪烁
        // (风主#16279 s6.svg晃动闪烁; 静态文档animXfSet=false=逐位旧口径零回归)。
        if (st.animXfSet) {
            const float* m = st.animXf;
            float det = m[0] * m[3] - m[1] * m[2];
            if (std::fabs(det) >= 1e-12f) {   // 非奇异: 动画逆映射锚定
                float i0 = m[3] / det, i1 = -m[2] / det;
                float i2 = -m[1] / det, i3 = m[0] / det;
                float tx = (m[2] * m[5] - m[3] * m[4]) / det;
                float ty = (m[1] * m[4] - m[0] * m[5]) / det;
                dp.invA0 = i0; dp.invA1 = i1; dp.invA2 = i2; dp.invA3 = i3;
                dp.invBiasX = (i0 * originX + i1 * originY + tx) * st.furFreq;
                dp.invBiasY = (i2 * originX + i3 * originY + ty) * st.furFreq;
            } else {   // 奇异仿射=退化: 退恒等旧口径(invA默认I)
                dp.noiseBiasX = dp.invBiasX = originX * ss * dp.freqOverSs;
                dp.noiseBiasY = dp.invBiasY = originY * ss * dp.freqOverSs;
            }
        } else {   // 静态路径: 恒等=旧口径逐位(invA默认I, bias=origin×freq)
            dp.noiseBiasX = dp.invBiasX = originX * ss * dp.freqOverSs;
            dp.noiseBiasY = dp.invBiasY = originY * ss * dp.freqOverSs;
        }
        if (!B->svgDisplacePass(fur0, fur1, W, H, dp, fbbox)) return false;
        B->compositeTexPass(dstRT, fur1, render::INVALID_TEX, 0, 0, 0xF, fbbox, true);   // (#3208) fur1=premul域
        return true;
    };
    auto isFur = [](const Layer::VectorStyle& st) {
        return st.furScale > 0.01f && st.furFreq > 1e-4f;
    };

    // (#3040②③④⑤) SVG同shape曲线组(siblingOfPrev链=同一<path>元素全部子路径的
    // 填充+描边拆分曲线)按SVG语义整组渲染:
    //  · fill=全部填充子路径边集合并单pass — 锚点序保留nsvg子路径绕向,
    //    nonzero=绕组abs / evenodd=奇偶(poly_coverage_ps fillRule)数学自然处理
    //    挖孔(SVG提取的inverted=嵌套深度奇偶仅导出参考, 显示不再走擦除链 →
    //    修复nonzero同向嵌套误挖孔/evenodd同向不挖孔两类观感错);
    //  · stroke=全部描边子路径带多边形合并单pass(dash通断+cap/join精确+多stop
    //    渐变按像素t, 替代dab链圆头双端近似);
    //  · fill/stroke先后按paint-order(默认fill先; stroke槽在前→stroke先被盖内半)。
    auto renderSvgGroup = [&](size_t a, size_t b) {
        const Layer::VectorStyle& gp = data.styles[a];   // shape级旁路组内一致(提取共享)
        std::vector<float> fillEdges, bandEdges;
        const Layer::VectorStyle* fst = nullptr;
        const Layer::VectorStyle* sst = nullptr;
        static std::vector<float> pxPg;                  // SVG无压感, 采样接口占位
        for (size_t ci = a; ci < b; ci++) {
            const Layer::VectorStyle& st = data.styles[ci];
            if (st.dispNone && !st.animDispOn) continue;   // (#3363) display:none 隐藏态跳过
            bool rect = ci < data.isRect.size() && data.isRect[ci];
            bool open = ci < data.isOpen.size() && data.isOpen[ci];
            sampleCurveWithPress(data.anchors[ci], rect, open, canvasW, canvasH, ss,
                                 originX, originY, fastNearestPress, st.shape, px, pxPg);
            if (px.empty()) continue;
            // (#3199) fur形状不做几何扰动(旧#3182①/#3196几何域近似): 像素域
            // furOverPass对shade位图按feDisplacementMap精确位移, 采样密度不受
            // cov边数预算限制(#3196细分cap 4×欠采样3.3×=毛刺折线化稀疏根因)。
            bool gradOn = st.gradFill && (st.gc1[3] > 0 || st.gc2[3] > 0);
            if (!open && gradOn) {                       // 填充子路径(提取侧恒closed含隐式闭合)
                polyEdges(px, edges);
                fillEdges.insert(fillEdges.end(), edges.begin(), edges.end());
                if (!fst) fst = &st;
            }
            if (st.size > 0.01f && st.opacity > 0.01f) { // 描边子路径→偏移带多边形
                float dashRT[8]; int dc = st.dashCount > 8 ? 8 : st.dashCount;
                for (int i = 0; i < dc; i++) dashRT[i] = st.dash[i] * ss;   // 画布px→RT px
                svgStrokeBandEdges(px, !open, std::max(st.size, 0.f) * 0.5f * ss,
                                   std::clamp(st.cap, 0, 2), std::clamp(st.join, 0, 2),
                                   st.miter >= 1.f ? st.miter : 4.f,
                                   dc > 0 ? dashRT : nullptr, dc, st.dashOff * ss, bandEdges);
                if (!sst) sst = &st;
            }
        }
        // (#3199) shape级fur(filter在path上→fill/stroke同fur): 像素域位移pass;
        // shader未就绪→退回直shade(毛绒缺失一帧, 下一帧displace恢复)。
        bool furG = isFur(gp) || (fst && isFur(*fst));
        auto doFill = [&]() {
            if (!fst || fillEdges.empty()) return;
            if (furG && furOverPass(fillEdges, shade(*fst, 1.f), *fst, gp.fillRule ? 1 : 0))
                return;
            runPass(fillEdges, shade(*fst, 1.f), false, gp.fillRule ? 1 : 0);
        };
        auto doStroke = [&]() {
            if (!sst || bandEdges.empty()) return;
            if (furG && furOverPass(bandEdges, strokeShade(*sst), *sst, 0))
                return;
            runPass(bandEdges, strokeShade(*sst), false, 0);   // 带并集=同向nonzero口径
        };
        if (svgStrokePaintFirst(gp.paintOrder)) { doStroke(); doFill(); }
        else { doFill(); doStroke(); }
    };

    // (#2852) 单条曲线渲染(填充/挖孔+边线), 两遍调用: 正相曲线按图层序(遮盖
    // 次序)先渲染; 反相曲线后统一挖孔 — 挖孔作用不依赖绘制先后(对齐非矢量图
    // 模式的mask差集语义): 反相闭合线框内部不渲染渐变填充, 其边线照常渲染并
    // 覆盖外部线框的渐变填充区域。
    auto processCurve = [&](size_t ci) {
        static const Layer::VectorStyle kNoStyle{};
        const Layer::VectorStyle& st = (ci < data.styles.size()) ? data.styles[ci] : kNoStyle;
        if (st.dispNone && !st.animDispOn) return;   // (#3363) display:none 隐藏态跳过
        bool rect = ci < data.isRect.size() && data.isRect[ci];
        bool open = ci < data.isOpen.size() && data.isOpen[ci];
        bool inv = ci < data.isInverted.size() && data.isInverted[ci];
        // (#14572/#14573风主令) 喷枪(shape==2)统一样条采样链: 贝塞尔锚点
        // (editorFinishVectorStroke删除重写#14568: 停留峰强制锚点+RDP段拟合,
        // 曲线控制点保留/共线直线合并)经CR样条恢复曲线形状 — 旧"喷枪锚点
        // 直连折线+自造合并"一并废除(自造合并短弦判定恒共线→快速画曲线塌
        // 直线#14572); 停留叠加浓度=锚点压力>1(采样点取最近锚点压力+
        // computeEdgeDabs段内线性插值)。
        // pxP=采样点压力(与px一一对应, 段内dab线性插值)。
        // (#2878统一链) 采样+压力回查提取为sampleCurveWithPress(与
        // vectorEdgeDabBatches收尾烧录同一条链)。
        static std::vector<float> pxP;
        sampleCurveWithPress(data.anchors[ci], rect, open, canvasW, canvasH, ss,
                             originX, originY, fastNearestPress, st.shape, px, pxP);
        if (px.empty()) return;
        // (#3182①) fur毛绒扰动(feDisplacementMap坐标重映射近似)
        if (st.furScale > 0.01f && st.furFreq > 1e-4f)
            furDisplace(px, st.furFreq, st.furScale, ss, st.furOct, (float)st.furSeed);

        // 1) 填充(闭合曲线且启用渐变填充)
        // (#14080) 渐变双色透明度都为0=清除渐变(跳过渲染, 无需任何提示)
        bool gradOn = st.gradFill && (st.gc1[3] > 0 || st.gc2[3] > 0);
        // (#2852) 反相闭合线框=挖孔(与gradOn无关): 内部不渲染渐变填充,
        // 直接挖除已渲染内容(与非矢量图模式maskCombinePass差集一致)
        if (!open && inv) {
            polyEdges(px, edges);
            runPass(edges, render::Backend::VectorShadeParams{}, true);
        } else if (!open && gradOn) {
            polyEdges(px, edges);
            render::Backend::VectorShadeParams sp = shade(st, 1.f);
            runPass(edges, sp, false);
        }
        // 2) 边线(#2830): 完全由画笔参数决定; 大小/硬度/透明度任意<=0.01跳过渲染
        // (#14078-7) 非闭合曲线渐变填充=渐变dab边线(渐变与画笔边线相互可覆盖:
        // 渐变填充置gradFill→渐变边线; 绑定画笔清gradFill→画笔色边线;
        // #14080: 渐变双色全透明=清除渐变→画笔色边线)
        if (st.size > 0.01f && st.hardness > 0.01f && st.opacity > 0.01f) {
            static std::vector<float> dabX, dabY, dabP;
            float dabOpacity = st.opacity;
            computeEdgeDabs(px, pxP, st, open, ss, dabX, dabY, dabP, dabOpacity);   // (#14072-1) 统一放置
            // (#2878) 粉笔笔画种子: 首锚点归一化坐标哈希(与增量渲染起笔点
            // 同式=恒等; 喷枪/其他形状=-1不用)
            float chalkSeed = -1.f;
            if (st.shape == 3 && ci < data.anchors.size() && !data.anchors[ci].empty()) {
                const auto& a0 = data.anchors[ci][0];
                chalkSeed = editor::vectorStrokeSeed(a0.x, a0.y);
            }
            // (#2847风主令) 区域光栅剔除越界dab: RT只覆盖画布可见区域, 高倍缩放
            // 时整条曲线的dab足迹可达数万枚×半径(=size×ss/2)数百px → GPU开销
            // 随放大平方级膨胀, 矢量当帧画不完=风主实测"矢量来不及显示, 露底色
            // 闪烁"。剔除后开销由视口尺寸有界(可见弧长×dab足迹)。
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
                    // 渐变边线: dab按渐变模式取t(与vector_shade_ps.hlsl同口径:
                    // 线性=轴向投影/径向=距离/角度=绕g0方位角), 分桶批量绘制
                    // (32桶视觉平滑); (#14072-4) 桶alpha随双色alpha插值(半透明渐变色→半透明渲染)
                    const int kBuckets = 32;
                    float ax = cx(st.gx1), ay = cy(st.gy1);
                    float bx = cx(st.gx2), by = cy(st.gy2);
                    float dx = bx - ax, dy = by - ay;
                    float len2 = dx * dx + dy * dy;
                    if (len2 < 1e-9f) { dx = 1.f; dy = 0.f; len2 = 1.f; }
                    float len = std::sqrt(len2);
                    int gmode = std::clamp(st.gradMode, 0, 2);
                    auto gradT = [&](float px_, float py_) {
                        float t;
                        if (gmode == 0)      // 线性: 点在g0→g1轴上的投影
                            t = ((px_ - ax) * dx + (py_ - ay) * dy) / len2;
                        else if (gmode == 1) // 径向: 到g0距离 / |g1-g0|
                            t = std::sqrt((px_ - ax) * (px_ - ax) + (py_ - ay) * (py_ - ay)) / len;
                        else {               // 角度: g0为心, g0→g1为0°, 顺时针归一化
                            // (#2858) 相对角环绕归一到(-π,π](与shader同口径,
                            // 消除atan2分支线处的水平硬接缝)
                            float rel = std::atan2(py_ - ay, px_ - ax) - std::atan2(dy, dx);
                            rel = std::atan2(std::sin(rel), std::cos(rel));
                            t = (rel + 3.14159265f) / 6.28318531f;
                        }
                        return std::clamp(t, 0.f, 0.9999f);
                    };
                    static std::vector<float> bX[kBuckets], bY[kBuckets];
                    static std::vector<float> bDummyP;
                    for (int k = 0; k < kBuckets; k++) { bX[k].clear(); bY[k].clear(); }
                    bDummyP.clear();
                    for (size_t i = 0; i < dabX.size(); i++) {
                        float t = gradT(dabX[i], dabY[i]);
                        int k = (int)(t * kBuckets);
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
                        // (#2878) 渐变边线非喷枪主流场景: 压力数组随主列表(桶内
                        // 取对应压力); 渐变+喷枪组合罕见, 压力并桶用dabP均值
                        bDummyP.assign(bX[k].size(), 1.f);
                        paintEdgeDabs(eDst, W, H, bX[k], bY[k], bDummyP, st, ss, r, g, b, a,
                                      chalkSeed, selTex, cmask);
                    }
                } else {
                    // (#2878) 普通边线: dab透明度=st.opacity(与像素笔迹完全
                    // 同款, 风主令#14517矢量=像素零差异; 旧"不透明贴纸opa=1"
                    // 废除); 压力调制见paintEdgeDabs分桶(prSz/prOp)
                    paintEdgeDabs(eDst, W, H, dabX, dabY, dabP, st, ss,
                                  st.color[0] / 255.f, st.color[1] / 255.f,
                                  st.color[2] / 255.f, dabOpacity, chalkSeed,
                                  selTex, cmask);
                }
                // (#2878九轮·黑缝根修) 挖除+合成一步(premul加法, erase_tex_ps):
                // 旧链=erase(a×(1-M))→composite(over (1-s.a)二次衰减)→AA过渡
                // 带alpha谷(黑底图透黑=风主令"边线和填充区的AA区露出黑色底
                // 色"); 新链=out.a=d.a×(1-M)+s.a(挖除让位量=边线补回量, 加法)
                // — 填充不透明时AA过渡带总alpha恒满零谷零黑缝, 颜色=边线渐
                // 入填充; 主体(s.a≥op)填充全让位=纯边线色(#14489); 颗粒间隙
                // (s.a=0, 喷枪/粉笔)填充保留露出填充色(#14490)。
                // doErase=闭合填充曲线(挖除让位); 非闭合=纯加法(边线独立叠加)
                // (#2852) 反相闭合线框同样挖除让位: 边线覆盖外部线框的渐变填充
                if (edgeOk)
                    B->eraseTexPass(dstRT, edgeRT, st.opacity,
                                    !open && (gradOn || inv));
            }
        }
    };   // processCurve
    // (#3040/#2852) 渲染遍历: SVG同shape连续曲线(sibling链)按组SVG语义渲染
    // (fill绕组合并/stroke带/paint-order), 其余按图层序逐曲线; 反相挖孔遍仅
    // fcc自绘曲线(SVG挖孔已由绕组/奇偶数学在组内处理, 不再擦除)。
    const size_t total = data.anchors.size();
    // (#3182④重构) 辉光渲染lambda: glowSigma>0曲线→独立RT→separable gaussian
    // blur(feGaussianBlur近似)→over合成dstRT。在主循环glow组位置调用=SVG文档序
    // (辉光画在已渲染内容之上、被后续内容遮盖)。旧"前置composite"先于主循环
    // 执行, 随后天空rect fill alpha=1整片覆盖辉光区域=辉光不可见根因(风主④)。
    auto renderGlowCurve = [&](size_t ci) {
        auto* Bg = render::g_backend;
        if (!Bg) return;
        if (ci >= data.styles.size()) return;
        const auto& st = data.styles[ci];
        if (st.glowSigma <= 0.01f) return;
        if (ci < data.isInverted.size() && data.isInverted[ci]) return;
        std::vector<ImVec2> gpx; std::vector<float> gpxP;
        bool rect = ci < data.isRect.size() && data.isRect[ci];
        bool open = ci < data.isOpen.size() && data.isOpen[ci];
        sampleCurveWithPress(data.anchors[ci], rect, open, canvasW, canvasH, ss,
                             originX, originY, false, st.shape, gpx, gpxP);
        if (gpx.empty()) return;
        // (#3182①) fur毛绒扰动(辉光轮廓随样式扰动)
        if (st.furScale > 0.01f && st.furFreq > 1e-4f)
            furDisplace(gpx, st.furFreq, st.furScale, ss, st.furOct, (float)st.furSeed);
        std::vector<float> gedges;
        polyEdges(gpx, gedges);
        if (gedges.empty()) return;
        render::TexHandle glowRT = ensureGlowRT(W, H);
        render::TexHandle gcov = ensureCoverageRT(W, H);
        if (glowRT == render::INVALID_TEX || gcov == render::INVALID_TEX) return;
        if (!Bg->beginPaintTarget(glowRT)) return;
        Bg->clearCurrentTarget(0.f, 0.f, 0.f, 0.f);
        Bg->endPaintTarget();
        float ex0 = 1e9f, ey0 = 1e9f, ex1 = -1e9f, ey1 = -1e9f;
        for (size_t i = 0; i + 3 < gedges.size(); i += 4) {
            ex0 = std::min({ex0, gedges[i], gedges[i + 2]});
            ex1 = std::max({ex1, gedges[i], gedges[i + 2]});
            ey0 = std::min({ey0, gedges[i + 1], gedges[i + 3]});
            ey1 = std::max({ey1, gedges[i + 1], gedges[i + 3]});
        }
        if (ex1 < ex0 || ey1 < ey0) return;
        // blur扩散余量: 2σ半径纳入bbox(羽化带不被scissor裁剪)
        int gpad = std::max(2, (int)std::ceil(st.glowSigma * 2.f * ss));
        int bbox[4] = { std::max(0, (int)std::floor(ex0) - gpad),
                        std::max(0, (int)std::floor(ey0) - gpad),
                        std::min(W - 1, (int)std::ceil(ex1) + gpad),
                        std::min(H - 1, (int)std::ceil(ey1) + gpad) };
        if (bbox[2] < bbox[0] || bbox[3] < bbox[1]) return;
        if (!Bg->beginPaintTarget(gcov)) return;
        Bg->clearCurrentTarget(0.f, 0.f, 0.f, 0.f);
        Bg->endPaintTarget();
        if (!Bg->polygonCoveragePass(gcov, W, H, gedges.data(), (int)(gedges.size() / 4), bbox, 0)) return;
        render::Backend::VectorShadeParams gsp = shade(st, 1.f);
        Bg->vectorShadePass(glowRT, gcov, W, H, gsp, bbox);
        // (#3182④) radius→shader σ语义换算: blur_ps取σ=radius/2, 而
        // feGaussianBlur stdDeviation=σ本体 — 传radius=2σ使实际σ=feGaussian
        // σ(σ=10→采样±20px=2σ截断, 与浏览器羽化带宽一致)。
        float radius = st.glowSigma * 2.f * ss;
        render::TexHandle tmp = ensureGlowTmpRT(W, H);
        if (tmp == render::INVALID_TEX) return;
        // (#3204) blur/composite限域bbox+blur扩散(2σ) — 辉光带只在bbox周边
        int gpad2 = std::max(2, (int)std::ceil(st.glowSigma * 2.f * ss));
        int gbbox[4] = { std::max(0, bbox[0] - gpad2), std::max(0, bbox[1] - gpad2),
                         std::min(W - 1, bbox[2] + gpad2), std::min(H - 1, bbox[3] + gpad2) };
        Bg->applyBlurPass(glowRT, tmp, W, H, radius, 0, gbbox, true);    // (#3208) glowRT=premul域
        Bg->applyBlurPass(tmp, glowRT, W, H, radius, 1, gbbox, true);
        Bg->compositeTexPass(dstRT, glowRT, render::INVALID_TEX, 0, 0, 0xF, gbbox, true);
    };
    // (#3199) feDropShadow组投影渲染: 同shadowGroup的连续shape组区间成员
    // fill+band边合并→单次coverage(flood并集=SourceAlpha近似, 组内成员均有
    // 不透明底层支撑, 部分透明成员的露出差<1/σ量级)→flood色×floodOpacity
    // shade→separable blur(radius=2σ同blur_ps σ=radius/2语义)→偏移(dx,dy)
    // 合成dst(先于组内容=阴影垫下, SVG feMergeNode shadow under SourceGraphic)。
    // 成员fur走几何兜底扰动(blur σ≥2掩盖像素域细节差)。glowRT对复用(时序
    // 在glow曲线后不冲突)。
    auto renderShadowGroup = [&](size_t a, size_t b) {
        auto* Bs = render::g_backend;
        if (!Bs) return;
        // (#3204) 组级参数区间扫描(同renderShadowLayerGpu: 首曲线可能stroke-only
        // 无shadow参数字段的样式兜底, 遍历区间取首个携带者)
        const Layer::VectorStyle* st0p = nullptr;
        for (size_t ci = a; ci < b && !st0p; ci++)
            if (ci < data.styles.size() && data.styles[ci].shadowSigma > 0.01f)
                st0p = &data.styles[ci];
        if (!st0p) return;
        const Layer::VectorStyle& st0 = *st0p;
        std::vector<float> sEdges, sPxP;
        for (size_t ci = a; ci < b; ci++) {
            const Layer::VectorStyle& st = data.styles[ci];
            bool rect = ci < data.isRect.size() && data.isRect[ci];
            bool open = ci < data.isOpen.size() && data.isOpen[ci];
            sampleCurveWithPress(data.anchors[ci], rect, open, canvasW, canvasH, ss,
                                 originX, originY, fastNearestPress, st.shape, px, sPxP);
            if (px.empty()) continue;
            if (st.furScale > 0.01f && st.furFreq > 1e-4f)
                furDisplace(px, st.furFreq, st.furScale, ss, st.furOct, (float)st.furSeed);
            bool gradOn = st.gradFill && (st.gc1[3] > 0 || st.gc2[3] > 0);
            if (!open && gradOn) {
                polyEdges(px, edges);
                sEdges.insert(sEdges.end(), edges.begin(), edges.end());
            }
            if (st.size > 0.01f && st.opacity > 0.01f) {
                float dashRT[8]; int dc = st.dashCount > 8 ? 8 : st.dashCount;
                for (int i = 0; i < dc; i++) dashRT[i] = st.dash[i] * ss;
                svgStrokeBandEdges(px, !open, std::max(st.size, 0.f) * 0.5f * ss,
                                   std::clamp(st.cap, 0, 2), std::clamp(st.join, 0, 2),
                                   st.miter >= 1.f ? st.miter : 4.f,
                                   dc > 0 ? dashRT : nullptr, dc, st.dashOff * ss, sEdges);
            }
        }
        if (sEdges.empty()) return;
        float ex0 = 1e9f, ey0 = 1e9f, ex1 = -1e9f, ey1 = -1e9f;
        for (size_t i = 0; i + 3 < sEdges.size(); i += 4) {
            ex0 = std::min({ex0, sEdges[i], sEdges[i + 2]});
            ex1 = std::max({ex1, sEdges[i], sEdges[i + 2]});
            ey0 = std::min({ey0, sEdges[i + 1], sEdges[i + 3]});
            ey1 = std::max({ey1, sEdges[i + 1], sEdges[i + 3]});
        }
        if (ex1 < ex0 || ey1 < ey0) return;
        // pad = blur 2σ + 阴影偏移量(羽化带与偏移区不被scissor裁剪)
        int spad = std::max(2, (int)std::ceil(st0.shadowSigma * 2.f * ss +
            std::max(std::abs(st0.shadowDx), std::abs(st0.shadowDy)) * ss));
        int sbox[4] = { std::max(0, (int)std::floor(ex0) - spad),
                        std::max(0, (int)std::floor(ey0) - spad),
                        std::min(W - 1, (int)std::ceil(ex1) + spad),
                        std::min(H - 1, (int)std::ceil(ey1) + spad) };
        if (sbox[2] < sbox[0] || sbox[3] < sbox[1]) return;
        render::TexHandle sRT = ensureGlowRT(W, H);
        render::TexHandle sTmp = ensureGlowTmpRT(W, H);
        // (#3204) cov=R32F CS路径(O(bbox行×边)), RGBA8 PS逐像素兜底
        render::TexHandle sCov = ensureCoverageRTF(W, H);
        if (sCov == render::INVALID_TEX) sCov = ensureCoverageRT(W, H);
        if (sRT == render::INVALID_TEX || sTmp == render::INVALID_TEX ||
            sCov == render::INVALID_TEX) return;
        if (!Bs->beginPaintTarget(sRT)) return;
        Bs->clearCurrentTarget(0.f, 0.f, 0.f, 0.f);
        Bs->endPaintTarget();
        // (#3204) R32F cov路径内部自清零(RGBA8兜底才需前置begin+clear)
        if (!Bs->polygonCoveragePass(sCov, W, H, sEdges.data(), (int)(sEdges.size() / 4), sbox, 0))
            return;
        render::Backend::VectorShadeParams ssp = {};
        ssp.col0[0] = st0.shadowCol[0] / 255.f;
        ssp.col0[1] = st0.shadowCol[1] / 255.f;
        ssp.col0[2] = st0.shadowCol[2] / 255.f;
        ssp.col0[3] = 1.f;
        memcpy(ssp.col1, ssp.col0, sizeof ssp.col0);
        ssp.opacity = st0.shadowCol[3] / 255.f;   // flood-opacity
        Bs->vectorShadePass(sRT, sCov, W, H, ssp, sbox);
        float srad = st0.shadowSigma * 2.f * ss;
        Bs->applyBlurPass(sRT, sTmp, W, H, srad, 0, sbox, true);   // (#3208) sRT=premul域
        Bs->applyBlurPass(sTmp, sRT, W, H, srad, 1, sbox, true);
        // (#3204) composite限域: 写域=sbox+(dx,dy) → scissor扩|dx|,|dy|
        int adx = std::abs((int)std::lround(st0.shadowDx * ss));
        int ady = std::abs((int)std::lround(st0.shadowDy * ss));
        int obbox[4] = { std::max(0, sbox[0] - adx), std::max(0, sbox[1] - ady),
                         std::min(W - 1, sbox[2] + adx), std::min(H - 1, sbox[3] + ady) };
        Bs->compositeTexPass(dstRT, sRT, render::INVALID_TEX,
                             (int)std::lround(st0.shadowDx * ss),
                             (int)std::lround(st0.shadowDy * ss), 0xF, obbox, true);
    };
    {
        size_t ci = 0;
        while (ci < total) {
            bool svgCi = ci < data.styles.size() && data.styles[ci].svg;
            // (#3182④) glow曲线走辉光路径(文档序位置; 避免实心重复绘制)
            bool glowCi = ci < data.styles.size() && data.styles[ci].glowSigma > 0.01f;
            if (svgCi && data.styles[ci].sibling == 0) {          // shape组起点(首曲线带srcXml)
                size_t j = ci + 1;
                // (#3278) 连锁条件加渲染样式一致性(异色组拆分, 见 svgStyleChainable):
                // renderSvgGroup 同样 fill/stroke 边合并+组首样式统一 shade。
                while (j < total && j < data.styles.size() && data.styles[j].svg &&
                       data.styles[j].sibling == 1 &&
                       svgStyleChainable(data.styles[ci], data.styles[j])) j++;
                // (#3199) feDropShadow组区间(同shadowGroup连续shape组): 组内容
                // 渲染前垫阴影层(feMergeNode shadow在SourceGraphic下)
                // (#3357根修) 仅阴影区间首组渲染一次: 旧版对区间内每个shape组首ci都调
                // renderShadowGroup(ci, j2=区间末)→同帧嵌套重叠区间(松鼠车体[20,37),
                // [21,37)...[36,37)共17次+腿2次)各自独立合成阴影层→重叠区最多合成N次
                // 严重加黑。GPU路径renderShadowLayerGpu仅区间首组触发一次(正确), CPU
                // 兜底帧嵌套加黑 vs GPU正常浅阴影随组47 skewX非刚体间歇兜底交替=加黑
                // 闪烁。守卫对齐GPU首组判定: 前曲线shadowGroup异于当前=区间首组, 渲染
                // 整区间[ci,j2)一次。
                if (data.styles[ci].shadowGroup > 0 &&
                    (ci == 0 || data.styles[ci - 1].shadowGroup != data.styles[ci].shadowGroup)) {
                    int grp = data.styles[ci].shadowGroup;
                    size_t j2 = j;
                    while (j2 < total && j2 < data.styles.size() && data.styles[j2].svg &&
                           data.styles[j2].sibling == 0 &&
                           data.styles[j2].shadowGroup == grp) {
                        size_t k2 = j2 + 1;
                        while (k2 < total && k2 < data.styles.size() && data.styles[k2].svg &&
                               data.styles[k2].sibling == 1) k2++;
                        j2 = k2;
                    }
                    renderShadowGroup(ci, j2);
                }
                if (glowCi) renderGlowCurve(ci);
                else renderSvgGroup(ci, j);
                ci = j;
            } else {
                if (glowCi) renderGlowCurve(ci);
                else if (svgCi) renderSvgGroup(ci, ci + 1);   // 孤立SVG曲线(组断链兜底)
                else if (!(ci < data.isInverted.size() && data.isInverted[ci])) processCurve(ci);
                ci++;
            }
        }
    }
    for (size_t ci = 0; ci < total; ci++) {
        if (ci < data.styles.size() && data.styles[ci].svg) continue;   // SVG组已渲染
        if (ci < data.isInverted.size() && data.isInverted[ci]) processCurve(ci);
    }
    // (#2847风主令) 成功语义=目标已按该区域清空并绘制; 区域内无曲线=合法空内容
    // (旧口径 anyDrawn=false 被调用方当作失败→保留旧区域内容按新区域quad绘制
    //  →矢量错位/闪烁, 且每帧重复重渲)
    return cleared;
}

// (#2878统一链) 组序列(归一化锚点+压力)→样条采样+computeEdgeDabs+
// bucketEdgeDabs分桶调制→桶批次dab列表(画布坐标): 与renderVector
// CurvesToRT边线渲染同一条链(采样/放置/停留展开/调制逐位一致)。
// editorFinishPixelStroke变换层兜底逐桶喂paintDabsToLayer(canvas
// ToLayerLocal层变换落笔)=收尾烧录与实时渲染同图案。scale=1口径
// (editorRenderLiveGrp实时渲染同参); chalkSeedOut=粉笔笔画种子(首
// 锚点归一化哈希, 与链内同式, 仅shape==3生效)。
bool vectorEdgeDabBatches(const std::vector<Layer::CurvePt>& anchors, bool open,
                          const Layer::VectorStyle& st, int canvasW, int canvasH,
                          std::vector<EdgeDabBatch>& out, float& chalkSeedOut) {
    out.clear();
    chalkSeedOut = -1.f;
    if (anchors.size() < 2 || canvasW <= 0 || canvasH <= 0) return false;
    if (st.size <= 0.01f || st.hardness <= 0.01f || st.opacity <= 0.01f) return false;
    // 采样+压力回查(滑窗路径, 与实时渲染同口径)
    static std::vector<ImVec2> px;
    static std::vector<float> pxP;
    sampleCurveWithPress(anchors, false, open, canvasW, canvasH, 1.f, 0.f, 0.f,
                         true, st.shape, px, pxP);
    if (px.empty()) return false;
    static std::vector<float> dabX, dabY, dabP;
    float dabOpacity = st.opacity;
    computeEdgeDabs(px, pxP, st, open, 1.f, dabX, dabY, dabP, dabOpacity);
    if (dabX.empty()) return false;
    chalkSeedOut = editor::vectorStrokeSeed(anchors[0].x, anchors[0].y);
    bucketEdgeDabs(dabX, dabY, dabP, st, std::max(st.size, 0.f) * 0.5f,
                   st.opacity, out);
    return !out.empty();
}

void releaseLayerVectorTexture(Layer& l) {
    if (l.vectorTexHandle && render::g_backend)
        render::g_backend->destroyTexture((render::TexHandle)l.vectorTexHandle);
    l.vectorTexHandle = 0;
    l.vectorTexW = 0; l.vectorTexH = 0; l.vectorSig = 0;
    // (#2878) vectorDispTex=进程级共享缓存弱引用(所有模式共用RT): 不在此
    // 销毁(缓存LRU/文档换代统一管理; Layer析构后RT仍可被其他模式命中复用)
    l.vectorDispTexHandle = 0;
    l.vectorDispTexW = 0; l.vectorDispTexH = 0; l.vectorDispSig = 0;
}

// (#2847风主令) 矢量显示系数唯一口径(图片编辑/看图共用): targetRatio =
// **目标**显示像素/画布像素(调用方一律以画布尺寸 + v.targetScale为基准, 两
// 模式同参同果)。缩放动画中或未静定(<150ms)时沿用上次系数 → RT只在缩放到位
// 后重建一次; 动画期间沿用旧RT并在premul域插值显示(renderMesh premulSample),
// 故尺寸错位不产生暗边。
// (#2878风主令·四模式渲染统一) 分槽废除: 编辑/看图/WARP/退出交接共用**单槽**
// latch — 同一画布同一系数 → 同一RT分辨率 → 所有模式AA质量逐位一致(旧分槽
// 使编辑与看图各自量化系数, 同屏两套RT口径=五种渲染效果差异的根因之一;
// 编辑与看图本就用同一g_viewer几何, 切换时系数连续=退出编辑零跳变)。
// (#14550/#14551风主令·所见即所得) 废除1/8向上量化: 静定后系数=精确目标
// 显示比(RT texel 1:1对齐屏幕=编辑所见即所得); 旧量化使show非1/8整数倍时
// RT按show/rs≈1.03拉伸=风主实测"看图模式矢量图被小幅放大"。RT重建频率由
// 150ms静定门槛约束(手势动画期latch保持旧值), 静定后show本身稳定不变。
// (#2847续) 画布级内存上限已移出本函数: RT=可见区域×显示比(视口有界), 旧
// "画布×ss≤16.7M像素"护栏是"放大到一定比例矢量不再变清晰"的根因。
float vectorDisplaySuperSample(float targetRatio, int canvasW, int canvasH,
                               bool zoomActive, int slot) {
    struct SlotState {
        float latch = 1.f;                      // 当前生效系数(RT已按此构建)
        float pending = -1.f;                   // 待生效系数(目标已变)
        std::chrono::steady_clock::time_point since{};
    };
    static SlotState s_state;
    (void)slot;   // (#2878) 历史分槽参数保留兼容, 一律共槽
    SlotState& st = s_state;
    float want = targetRatio;
    if (want > 1024.f) want = 1024.f;
    if (want < 1.f) want = 1.f;   // 缩小于100%: 可见区域=整画布, 按画布分辨率光栅
    (void)canvasW; (void)canvasH;
    if (want == st.latch) return st.latch;
    if (zoomActive) return st.latch;   // 手势中保持现有RT(零churn语义不变;
                                       // 结束帧needsUpdate保证补渲染)
    // (#3383风主令) 非手势=目标即真值: 立即精确latch — 旧150ms静定窗在DX接管
    // 首帧(目标已稳定)仍按初始latch=1.0建RT, 场景转静态后渲染门控跳帧, latch
    // 到期也无人重渲 → 低分辨率糊RT滞留直到用户缩放(风主"出DX图后矢量笔迹边
    // 缘模糊, 缩放重绘才改善"根因)。
    st.pending = want;
    st.since = std::chrono::steady_clock::now();
    st.latch = want;
    return want;
}

// 整幅画布光栅的内存护栏(非画布对齐矢量层回退路径, 区域=全画布): ≤8x、
// 每边≤16384、总像素≤16.7M(#2846原口径)
float clampFullCanvasScale(float want, int canvasW, int canvasH) {
    const double cw = (double)std::max(1, canvasW), ch = (double)std::max(1, canvasH);
    // (#3404) 静态清屏AA: 全画布RT密度下限2×(边缘过渡带≥2px+线性下采样);
    // 大画布由预算护栏降档(物理极限, 非门控)
    if (want < 2.f) want = 2.f;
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
// (#14550/#14551风主令·所见即所得) 废除向下1/8量化: 静定后rs=精确min(ss,show)
// → RT texel 1:1对齐屏幕像素(编辑所见即所得, 零拉伸); 旧floor量化在show非
// 1/8整数倍时RT按show/rs≈1.03倍拉伸显示=风主实测"看图模式矢量图被小幅放大
// +四模式渲染效果不同"。手势动画期ss latch滞后 → rs<show=旧RT临时拉伸过渡
// (premul域插值显示无暗边, 150ms静定即精确重建一次; 动画期逐帧重建RT是GPU
// 成本不可行); gestureActive时vectorDisplayRegion按固定网格+视口约束给出
// 稳定rasterScale → sig稳定零重渲。
float vectorDisplayRasterScale(float ss, float showScale) {
    float want = std::min(ss, showScale);
    return want < 1.f ? 1.f : want;
}

// (#2847风主令) 矢量显示区域唯一口径(编辑/看图共用):
// · 区域 = 视口四角按**实际显示比showScale**逆变换(与显示quad buildCanvasLayerShowMVP
//   同一数学)并裁剪到画布 → 恒完整覆盖可见画布范围。旧口径按光栅系数rs逆变换, 而
//   rs=min(ss,show)向下量化且缩放动画期ss被latch滞后(实测show=2.0时rs=1.125) →
//   区域与quad映射不一致, 缩放中矢量错位/缺席 = 露白底闪烁(#14265根因)。
// · RT像素 = 区域×rasterScale ≤ 视口尺寸(开销由视口有界; 静定时rasterScale=显示比
//   =1:1texel, 任意放大清晰)。
// · gestureActive(手势进行中): 区域向外量化到网格 → 区域值稳定→签名不变→**零重渲**
//   (旧口径每帧重渲视口级矢量RT=刷新不及时根因); 该帧既有RT按其自身区域正确映射显示
//   (轻度放大=模糊但不闪白/不错位)。静定后精确区域一次性清晰重渲。
// · showScale≤1: 区域=整幅画布, rasterScale=rs(≥1)。护栏: 每边≤16384、总像素≤26M。
bool vectorDisplayRegion(int canvasW, int canvasH, float rs,
                         float viewRot, float viewOffX, float viewOffY,
                         int fboW, int fboH, VectorDisplayRegion& out,
                         float showScale, bool gestureActive) {
    out.x0 = 0.f; out.y0 = 0.f; out.W = 0; out.H = 0;
    out.rasterScale = rs >= 1e-4f ? rs : 1.f;
    out.x1 = (float)std::max(0, canvasW); out.y1 = (float)std::max(0, canvasH);
    if (canvasW <= 0 || canvasH <= 0) return false;
    const float show = showScale > 1e-4f ? showScale : out.rasterScale;
    float target = out.rasterScale;
    if (fboW > 0 && fboH > 0 && show > 1.f) {
        // 视口四角 → 画布坐标(逆 buildCanvasLayerShowMVP: p=c+Rinv(s-fbo/2-off)/show)
        const double rad = (double)viewRot * 3.14159265358979323846 / 180.0;
        const float rc = (float)std::cos(rad), rsin = (float)std::sin(rad);
        const float cx0 = (float)fboW * 0.5f + viewOffX;
        const float cy0 = (float)fboH * 0.5f + viewOffY;
        const float sx[2] = { 0.f, (float)fboW };
        const float sy[2] = { 0.f, (float)fboH };
        float mnX = 1e30f, mxX = -1e30f, mnY = 1e30f, mxY = -1e30f;
        for (int i = 0; i < 2; i++) for (int j = 0; j < 2; j++) {
            const float dx = sx[i] - cx0, dy = sy[j] - cy0;
            // buildCanvasLayerShowMVP正向旋转 (x,y)→(x*rc-y*rs, x*rs+y*rc), 逆=转置
            const float ix = dx * rc + dy * rsin;
            const float iy = -dx * rsin + dy * rc;
            const float px = ix / show + (float)canvasW * 0.5f;
            const float py = iy / show + (float)canvasH * 0.5f;
            mnX = std::min(mnX, px); mxX = std::max(mxX, px);
            mnY = std::min(mnY, py); mxY = std::max(mxY, py);
        }
        // 裁剪到画布(画布外无曲线=透明): 缩小RT尺寸与光栅开销
        mnX = std::max(mnX, 0.f); mnY = std::max(mnY, 0.f);
        mxX = std::min(mxX, (float)canvasW); mxY = std::min(mxY, (float)canvasH);
        if (mxX - mnX <= 0.f || mxY - mnY <= 0.f)
            return false;                       // 画布完全移出视口: 无可见矢量
        if (gestureActive) {
            // 固定网格(与当前可见跨度无关→手势期内区域值稳定→零重渲)
            const float gx = std::max(4.f, (float)canvasW / 16.f);
            const float gy = std::max(4.f, (float)canvasH / 16.f);
            mnX = std::max(0.f, std::floor(mnX / gx) * gx);
            mnY = std::max(0.f, std::floor(mnY / gy) * gy);
            mxX = std::min((float)canvasW, std::ceil(mxX / gx) * gx);
            mxY = std::min((float)canvasH, std::ceil(mxY / gy) * gy);
            // RT尺寸有界(≤视口): 手势期允许欠采样(覆盖完整优先于清晰)
            target = std::min(target, (float)fboW / std::max(1.f, mxX - mnX));
        } else {
            target = std::min(std::max(target, show),
                              (float)fboW / std::max(1.f, mxX - mnX));
        }
        out.x0 = mnX; out.y0 = mnY; out.x1 = mxX; out.y1 = mxY;
    }
    const float rw = out.x1 - out.x0, rh = out.y1 - out.y0;
    if (rw <= 0.f || rh <= 0.f) return false;
    float sc = target >= 1e-4f ? target : 1.f;
    // (#3404) 静态清屏AA: RT密度下限2×(RT域边缘过渡带≥2px + 上屏线性下采样
    // =真AA); 手势期保持覆盖优先(量化区零重渲, 轻度糊可接受)。大画布由下方
    // 预算护栏自动降档(物理极限, 非缩放/分辨率门控)。
    if (!gestureActive) sc = std::max(sc, 2.f);
    const double budget = 26214400.0;           // RT像素上限(≈100MB)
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
    return l.w == canvasW && l.h == canvasH && std::abs(l.effOffX()) < 0.01f &&   // (#3046) 有效偏移
           std::abs(l.effOffY()) < 0.01f && std::abs(l.rotation) < 0.01f &&
           std::abs(l.scaleX - 1.f) < 0.001f && std::abs(l.scaleY - 1.f) < 0.001f;
}

// (#2878十轮·风主令"所有模式共用渲染代码") 矢量显示**唯一上屏函数**: 任何
// 模式(看图/编辑/WARP/退出交接)的矢量内容上屏都经此 — MVP数学唯一
// (buildCanvasLayerShowMVP, 子区域RT口径或整层口径含层旋转/缩放; WARP传主图
// mvp=变形载体与图内容逐位对齐) + premul域插值采样唯一(renderMesh第8参=true)
// + RT唯一(共享缓存同sig同张)。uvRect=(scaleU,scaleV,offU,offV): WARP变形
// 网格经VS UV仿射采样同一张画布子区域RT(含主图阴影pad复合映射, PS pad传0),
// 旧版"整画布独立RT+主图mvp阴影拉伸"=第4种效果的根源, 已废除。
void drawVectorLayerQuad(render::TexHandle tex, int canvasW, int canvasH,
                         const VectorDisplayRegion& region, bool regionQuad,
                         int fboW, int fboH, float showScale,
                         float viewRot, float viewOffX, float viewOffY,
                         float layerW, float layerH, float layerOffX, float layerOffY,
                         float layerRot, float layerSX, float layerSY,
                         render::MeshHandle mesh, const render::Mat4* warpMvp,
                         const float* uvRect, float opacity,
                         bool flipH, bool flipV) {
    auto* B = render::g_backend;
    if (!B || tex == render::INVALID_TEX || mesh == render::INVALID_MESH) return;
    render::Mat4 mvp;
    // (#3318) 图层有旋转/缩放变换时恒走整层口径buildCanvasLayerShowMVP(含变换):
    // warpMvp/regionQuad快路径丢弃layerRot/layerSX/layerSY — 看图mesh载体
    // (warpMvp非空)亦应用图层变换, 与编辑模式共用同一变换数学。
    const bool hasLayerXf = std::abs(layerRot) > 0.01f ||
                            std::abs(layerSX - 1.f) > 0.001f ||
                            std::abs(layerSY - 1.f) > 0.001f;
    if (warpMvp && !hasLayerXf) {
        // WARP/mesh载体: 主图mvp(含阴影缩放, 变形位移与图内容同一映射);
        // UV映射由uvRect完成(顶点UV→RT子区域texel, pad已复合)
        memcpy(mvp, *warpMvp, sizeof(mvp));
    } else if (regionQuad && !hasLayerXf) {
        // 子区域RT: quad覆盖该画布子区域(画布对齐层内容=画布坐标)
        buildCanvasLayerShowMVP(mvp, region.x1 - region.x0, region.y1 - region.y0,
                                region.x0, region.y0, 0.0f, 1.0f, 1.0f,
                                canvasW, canvasH, fboW, fboH, showScale,
                                viewRot, viewOffX, viewOffY);
    } else {
        // 整层口径(非对齐层/进行中笔迹vectorTex画布1:1): 层自身几何含旋转/缩放
        buildCanvasLayerShowMVP(mvp, layerW, layerH, layerOffX, layerOffY,
                                layerRot, layerSX, layerSY,
                                canvasW, canvasH, fboW, fboH, showScale,
                                viewRot, viewOffX, viewOffY);
    }
    // (#2957) 画布翻转镜像: MVP右乘(模型空间绕画布中心) — 显示链最内层,
    // 与编辑器坐标三函数同一数学
    if (flipH || flipV) {
        render::Mat4 F;
        render::mat4Identity(F);
        if (flipH) F[0] = -1.f;
        if (flipV) F[5] = -1.f;
        render::Mat4 tmp;
        render::mat4Mul(tmp, mvp, F);
        memcpy(mvp, tmp, sizeof(mvp));
    }
    // 矢量RT=premul域(vectorShadePass SRC_ALPHA混合写入), 显示按premul直出采样
    // (premulSample=2, #3003): 旧true按straight逐texel rgb*a二次乘alpha →
    // AA带cov²暗化 = 透明底上填充边界显出灰/黑线框(风主令#15276/#15290);
    // uvRect=nullptr恒等(quad/编辑), =region映射(WARP变形网格采样同一RT)
    B->renderMesh(mesh, tex, mvp, opacity, 0, 0, 0, 2, uvRect);
}

// (#2878风主令·四模式渲染统一) 矢量显示RT**进程级唯一缓存**: 所有模式
// (编辑/看图/WARP/退出交接)共用 — 键=内容签名sig(调用方已混入区域), LRU
// 上限kMax; 文档指纹/画布换代全清。层身份不入键: 同内容同区域=同一RT
// (内容签名含全部锚点/样式, 不同层内容不同则键必不同; 复制层同内容共享
// 同一张RT无害) → 跨模式命中同一张RT = 渲染结果逐位一致:
// · 进编辑=复用看图渲好的RT(零重建零跳变)
// · 退出编辑=看图首帧命中编辑最后渲染的RT(交接帧与看图帧一致)
// 纹理所有权归缓存; Layer.vectorDispTexHandle=弱引用(显示/回读, 不销毁)。
// LRU: 每帧显示中的层touch=不被淘汰; 被淘汰层下次请求按sig幂等重渲(无害)。
struct SharedVecRTSlot { uint32_t tex = 0; int W = 0; int H = 0;
                         uint64_t sig = 0; uint64_t use = 0;
                         bool aa = false; };   // (#3389AA) 本RT是否过AA链
static std::vector<SharedVecRTSlot> s_sharedVecRT;
static uint64_t s_sharedVecClock = 0, s_sharedVecFp = 0;
static int s_sharedVecCW = 0, s_sharedVecCH = 0;

namespace {
constexpr size_t kAnimVecSlotMax = 8;   // 动画层槽位上限(LRU; 槽=1持久RT+静态几何)

struct AnimVecGroup {                   // SVG同shape组(sibling链)静态几何+基样式
    std::vector<float> fillEdges;       // 填充子路径边(画布px域, 仿射在PS应用)
    std::vector<float> bandEdges;       // 描边带边(画布px域)
    float bbox[4] = {0.f, 0.f, 0.f, 0.f};   // 静态边并集bbox(画布px)
    int fillRule = 0;
    int paintStrokeFirst = 0;           // svgStrokePaintFirst(paint-order)
    bool hasFill = false, hasStroke = false;
    bool bandedDash = false;            // 带dash图案(仿射缩放下图案长度语义分歧→CPU)
    Layer::VectorStyle fillSt;          // 组填充基样式(fst口径)
    Layer::VectorStyle strokeSt;        // 组描边基样式(sst口径)
    svganim::Base fillBase, strokeBase; // 对应fst/sst曲线的op系基值(srcXml)
    std::vector<const svganim::Track*> tracks;   // 组内曲线轨道并集(指入槽ownedTracks)
    // (#3181) 动态重建: 组曲线域[vd索引begin,end) + 含几何轨道标记。
    // geo轨活跃/dash带+几何动画组每帧重建边(animVecRebuildDynEdges)走GPU,
    // 不退化CPU物化。
    size_t curveBegin = 0, curveEnd = 0;
    bool hasGeo = false;
    // (#3406) coverage缓存(输出恒定组): covCacheOk=无轨道且无阴影/辉光/毛绒/
    // dispNone → fill/stroke coverage(纯边函数, 组恒定)首帧光栅化入组级R32F
    // RT(covFill/covStroke), 后续帧跳过polygonCoveragePass(边上传+CS dispatch
    // +GPU光栅化=4K下svgcov主导项)直用缓存。shade照常每帧(序依赖不变, 输出
    // 与无缓存逐位一致)。全局字节预算kCovCacheBudget超限→放弃缓存走原路径。
    bool covCacheOk = false;
    render::TexHandle covFill = render::INVALID_TEX;
    render::TexHandle covStroke = render::INVALID_TEX;
    bool covFillDone = false, covStrokeDone = false;
    // (#3406) cov缓存域(bbox级): covBB=组bbox(RT像素, 光栅化时快照), covBytes=
    // 本组缓存纹理字节数记账(分配配对减记, 免口径漂移)。fill/stroke共用组bb。
    int covBB[4] = {0, 0, 0, 0};
    // (#3406) 每纹理独立记账: cov=bbox域, fur=槽全RT(域不同须分记)
    size_t covFillBytes = 0, covStrokeBytes = 0;
    size_t furFillBytes = 0, furStrokeBytes = 0;
    // (#3406) fur链缓存: 无轨道fur组(feTurbulence噪声=静态种子非时变)整链
    // (cov+shade+svgDisplace)输出恒定 → 位移结果缓存furFill/furStroke(premul域,
    // 同共享furRT语义), 每帧仅重发链终点compositeTexPass(同参同z序, 与逐帧
    // 重算输出逐位一致)。预算共用kCovCacheBudget, 超限回退共享furRT逐帧链。
    render::TexHandle furFill = render::INVALID_TEX;
    render::TexHandle furStroke = render::INVALID_TEX;
    bool furFillDone = false, furStrokeDone = false;
};

struct AnimVecSlot {
    uint64_t key = 0;                   // contentKey ^ regionMixKey
    uint32_t tex = 0;
    int W = 0, H = 0;
    int canvasW = 0, canvasH = 0;
    float ss = 1.f, ox = 0.f, oy = 0.f; // 区域快照(键已含, GPU复合矩阵基)
    std::vector<AnimVecGroup> groups;   // 空=CPU兜底专用槽
    // 轨道深拷贝归槽所有(调用方轨道表生命周期不随槽 — 编辑暂停卸载播放装载
    // 轨道重建后同层槽命中, 外部指针悬垂=UAF)
    std::vector<svganim::Track> ownedTracks;
    // (#3363) JS合成轨道活性同步: 宿主 jsSynth 表值非时间函数(脚本任意改),
    // 深拷贝隔离=槽渲染旧值(sr1.svg画面静止根因)。ownedSynth=槽内活拷贝
    // (std::list 节点地址稳定: 追加/摘除不使 perCurve/groups.tracks 指针悬垂,
    // 与 vector growth 不同); synthReg=已登记节点地址表(注销摘引用);
    // jsGen=已同步宿主代(调用方任一变更递增, ≠即同步)。
    std::list<svganim::Track> ownedSynth;
    std::vector<const svganim::Track*> synthReg;
    uint64_t jsGen = 0;
    // CPU兜底数据(静态基数据: 播放期锚点/基础样式不变)
    VectorCurveData baseVd;
    std::vector<std::vector<const svganim::Track*>> perCurve;   // 指针指入ownedTracks/ownedSynth
    std::vector<svganim::Base> baseArr;
    std::vector<int> curveDom;          // (#3158) 曲线序→轨道targetCurves域索引(空=恒等)
    double lastT = -1e18;
    uint64_t use = 0;
    // (#3406) dyn槽(JS动态层)结构签名: 几何域哈希(anchors/flags/sibling, 不含
    // styles)。纯样式帧(渐变stop色变)签名不变→组零重建+组级cov缓存命中, 仅
    // 样式通道更新+shade重跑; 主槽恒0(不参与比较)。
    uint64_t dynStructSig = 0;
    // (#3426) 分层: domSplit>0时texB=曲线DOM序>=domSplit组的渲染目标(主subject
    // 之上层), tex=其下背景层。逐组路由dstRT, texB每帧清零防半透明累积。
    uint32_t texB = 0;
    int domSplit = 0;
};
// (#3385) 容器必须是deque(分段存储): push_back永不迁移既有槽元素 —
// 槽内 perCurve/groups[].tracks/synthReg 指针与 ownedTracks/ownedSynth 缓冲
// 恒一致。禁止改回 std::vector: AnimVecSlot 含 std::list 成员(ownedSynth,
// MSVC list move-ctor非noexcept) → 隐式move非noexcept → vector扩容迁移
// 经move_if_noexcept退化copy → ownedTracks深拷贝换缓冲而指针表保留旧地址
// = 悬垂UAF(ride.svg F×2全屏切换崩溃根因, static_assert已实测复现)。
// LRU淘汰用swap-and-pop(见svgAnimVectorDisplayFrame): move-assign纯指针
// 转移, 缓冲地址不变。
std::deque<AnimVecSlot> s_animVecSlots;
uint64_t s_animVecClock = 0;
// (#3406) 组级coverage缓存(R32F)全局字节预算: 4K单RT=33MB, 超限组放弃缓存
// 走原共享cov路径(优雅回退)。槽销毁/vectorDisplayCacheReset时减记。
size_t s_covCacheBytes = 0;
constexpr size_t kCovCacheBudget = 1024ull * 1024ull * 1024ull;
// (#3406) 组coverage缓存纹理销毁(字节减记)。backend失效时仅清零计数。
// (#3406v2) bbox级缓存: 记账按组covBytes精确配对(旧口径freed*W*H在域尺寸≠
// slot尺寸时漂移→账面虚低→预算失效→无限分配)。
static void animVecFreeGroupCov(AnimVecSlot& s) {
    auto* B = render::g_backend;
    size_t freed = 0;
    auto drop = [&](render::TexHandle& h, bool& done, size_t& bytes) {
        if (h != render::INVALID_TEX) {
            if (B) B->destroyTexture(h);
            h = render::INVALID_TEX; done = false;
            freed += bytes; bytes = 0;
        }
    };
    for (auto& g : s.groups) {
        drop(g.covFill, g.covFillDone, g.covFillBytes);
        drop(g.covStroke, g.covStrokeDone, g.covStrokeBytes);
        drop(g.furFill, g.furFillDone, g.furFillBytes);   // (#3406) fur链缓存同预算同记账
        drop(g.furStroke, g.furStrokeDone, g.furStrokeBytes);
        g.covBB[0] = g.covBB[1] = g.covBB[2] = g.covBB[3] = 0;
    }
    if (freed > 0) s_covCacheBytes -= freed;
}
// (#3406) 组获得JS合成轨(输出不再恒定)→就地失效并释放该组cov/fur缓存
// (构建期covCacheOk=tracks.empty()在JS轨注入后过期, 不失效=JS动画冻结)。
static void animVecInvalidateGroupCov(AnimVecSlot& slot, AnimVecGroup& g) {
    auto* B = render::g_backend;
    size_t freed = 0;
    auto drop = [&](render::TexHandle& h, bool& done, size_t& bytes) {
        if (h != render::INVALID_TEX) {
            if (B) B->destroyTexture(h);
            h = render::INVALID_TEX; done = false;
            freed += bytes; bytes = 0;
        }
    };
    drop(g.covFill, g.covFillDone, g.covFillBytes);
    drop(g.covStroke, g.covStrokeDone, g.covStrokeBytes);
    drop(g.furFill, g.furFillDone, g.furFillBytes);
    drop(g.furStroke, g.furStrokeDone, g.furStrokeBytes);
    g.covCacheOk = false;
    g.covBB[0] = g.covBB[1] = g.covBB[2] = g.covBB[3] = 0;
    if (freed > 0) s_covCacheBytes -= freed;
}
}   // namespace

// 文档/画布换代清理(幂等; backend存活才销毁纹理, 否则等进程退出统一回收)
void vectorDisplayCacheReset(uint64_t docFp, int canvasW, int canvasH) {
    auto* B = render::g_backend;
    if (s_sharedVecCW == canvasW && s_sharedVecCH == canvasH &&
        s_sharedVecFp == docFp) return;
    if (B) {
        for (auto& e : s_sharedVecRT)
            if (e.tex) B->destroyTexture((render::TexHandle)e.tex);
        // (#3092) 动画矢量持久槽同步清理(文档换代=轨道/几何/RT全部失效)
        for (auto& s : s_animVecSlots) {
            if (s.tex) B->destroyTexture((render::TexHandle)s.tex);
            animVecFreeGroupCov(s);   // (#3406) 组coverage缓存同步销毁
        }
    }
    s_sharedVecRT.clear();
    s_animVecSlots.clear();
    s_sharedVecFp = docFp;
    s_sharedVecCW = canvasW; s_sharedVecCH = canvasH;
}

// (#2878) 共享缓存版ensure: sig含内容+区域(调用方混入), 命中touch返回,
// 未命中建RT→renderVectorCurvesToRT→登记→LRU淘汰超限
// (#3389AA) supersample链中间RT复用(尺寸跟踪, 渲染RT/水平中间/直渲兜底,
// 无churn): 与ensureCoverageRT同款复用模式 — 每次重建零分配
static render::TexHandle s_vecSsRT = render::INVALID_TEX;
static int s_vecSsW = 0, s_vecSsH = 0;
static render::TexHandle s_vecSsMid = render::INVALID_TEX;
static int s_vecSsMidW = 0, s_vecSsMidH = 0;
static render::TexHandle s_vecSsDirect = render::INVALID_TEX;   // 直渲兜底(不入缓存)
static int s_vecSsDirW = 0, s_vecSsDirH = 0;
static render::TexHandle ensureVecSsRT(render::TexHandle* slot, int* sw, int* sh,
                                       int w, int h) {
    auto* B = render::g_backend;
    if (!B) return render::INVALID_TEX;
    if (*slot != render::INVALID_TEX && *sw == w && *sh == h) return *slot;
    if (*slot != render::INVALID_TEX) B->destroyTexture(*slot);
    *slot = B->createStagingTexture(w, h);
    *sw = w; *sh = h;
    return *slot;
}

uint32_t ensureVectorDisplayRTShared(uint64_t contentSig, int canvasW, int canvasH,
                                     const VectorCurveData& data,
                                     const VectorDisplayRegion& region,
                                     uint32_t reuseTex) {
    auto* B = render::g_backend;
    if (!B || canvasW <= 0 || canvasH <= 0 || contentSig == 0) return 0;
    const int W = region.W, H = region.H;
    if (W <= 0 || H <= 0) return 0;
    // (#3492) 笔迹进行中复用: reuseTex=层现有dispTex, 命中同尺寸缓存槽则原地重渲
    // +更新签名(零新建RT零LRU驱逐=消除绘画期每帧churn闪烁); 未命中退新建路径
    SharedVecRTSlot* reuseSlot = nullptr;
    if (reuseTex) {
        for (auto& e : s_sharedVecRT)
            if (e.tex == reuseTex && e.W == W && e.H == H) { reuseSlot = &e; break; }
    }
    if (!reuseSlot) {
        for (auto& e : s_sharedVecRT)
            if (e.sig == contentSig) {
                e.use = ++s_sharedVecClock;
                return e.tex;   // 命中: 同内容同区域=同一RT(跨模式共享; 仅AA版入缓存)
            }
    }
    // 未命中: 先建新RT并成功光栅化才动缓存(分配/光栅化失败保旧态)
    render::TexHandle fresh = reuseSlot ? (render::TexHandle)reuseTex
                                        : B->createStagingTexture(W, H);
    if (fresh == render::INVALID_TEX) return 0;
    // (#3389风主令·AA) 矢量显示RT超采样渲染→Lanczos3两轴下采样→1:1显示RT:
    // dab链边线hardness1=smoothFade(m,r,r)阶跃(RT texel 1:1直出=锯齿根因),
    // polygonCoverage解析AA已在; 超采样从像素密度根治(渲染数学零改动, 像素
    // 笔迹链零影响); premul域端到端(resize premulIn=false直滤波, 输出premul
    // 与上屏premulSample=2同口径)。缩比≤2=Lanczos单pass正确低通(fs展宽核)
    // +抗振铃钳制(负瓣过冲无)。k=min(2, 渲染预算26M/W*H)(超预算自适应降档)。
    // resize未就绪(启动后台编译窗口)返回0: 本层本帧缺席, 毫秒级就绪后正常
    // (无缓存污染: sig键恒定, AA版成功即缓存)。
    bool rasterOk = false;
    bool aaCapable = true;   // 预算内AA可行(超大RT降档k=1=预算性不可用→直渲入缓存)
    {
        constexpr double kVecSsBudget = 26214400.0;   // 渲染RT像素预算(同region口径)
        float k = (float)std::min(2.0, std::sqrt(kVecSsBudget /
                                                 ((double)W * (double)H)));
        if (k < 1.f) k = 1.f;
        int W2 = (int)std::lround(W * (double)k), H2 = (int)std::lround(H * (double)k);
        if (W2 < W) W2 = W;
        if (H2 < H) H2 = H;
        aaCapable = (k > 1.01f && W2 > W && H2 > H);
        if (aaCapable) {
            render::TexHandle ssRT = ensureVecSsRT(&s_vecSsRT, &s_vecSsW, &s_vecSsH, W2, H2);
            bool renderOk = ssRT != render::INVALID_TEX &&
                renderVectorCurvesToRT(canvasW, canvasH, data, (uint32_t)ssRT,
                                        region.rasterScale * k, region.x0, region.y0,
                                       W2, H2);
            if (renderOk) {
                render::TexHandle midRT = ensureVecSsRT(&s_vecSsMid, &s_vecSsMidW,
                                                        &s_vecSsMidH, W, H2);
                bool r1 = midRT != render::INVALID_TEX &&
                    B->applyResizePass(ssRT, midRT, W2, W, 0, false, false);
                bool r2 = r1 && B->applyResizePass(midRT, fresh, H2, H, 1, false, false);
                rasterOk = r2;   // AA链成功
            }
        }
    }
    if (!rasterOk && aaCapable) {
        // 此处重试全链(shader后台编译窗口百ms级后AA成功入缓存; 若兜底入缓存
        // =同sig命中永不重试恒无AA死锁)。temp复用零churn; 兜底期每帧1x重渲
        // =视口级成本(启动窗口可承受)。
        render::TexHandle tmp = ensureVecSsRT(&s_vecSsDirect, &s_vecSsDirW,
                                              &s_vecSsDirH, W, H);
        if (!reuseSlot) B->destroyTexture(fresh);   // fresh弃用(新建路径; 复用槽保留)
        if (tmp == render::INVALID_TEX) return 0;
        if (!renderVectorCurvesToRT(canvasW, canvasH, data, (uint32_t)tmp,
                                    region.rasterScale, region.x0, region.y0, W, H))
            return 0;
        return (uint32_t)tmp;   // 不入缓存: 下帧重试AA链直至成功
    }
    if (!rasterOk) {
        // 预算性AA不可用(超大RT降档): 直渲入缓存(同旧口径, sig稳定命中零重渲)
        if (!renderVectorCurvesToRT(canvasW, canvasH, data, (uint32_t)fresh,
                                    region.rasterScale, region.x0, region.y0, W, H)) {
            if (!reuseSlot) B->destroyTexture(fresh);
            return 0;
        }
    }
    // (#3492) 复用槽命中: 原地更新签名/use即返回(零新建零LRU驱逐)
    if (reuseSlot) {
        reuseSlot->sig = contentSig;
        reuseSlot->use = ++s_sharedVecClock;
        reuseSlot->aa = rasterOk;
        return (uint32_t)fresh;
    }
    // (#15136) LRU上限 6→24: 当前页 11 矢量层>6 = 每帧 ensure 逐层驱逐重建
    // (LRU抖动=每帧全部矢量RT重光栅化, test3.pdf 实测 63ms/帧/13fps 根因);
    // 静止期 ensure 由渲染层门控跳过。(#3404) RT密度下限2×后单张字节×4:
    // 加总字节上限512MB兜底(大画布多页最坏场景驱逐最旧, 物理预算非门控)。
    constexpr size_t kMax = 24;   // LRU槽数上限(编辑显示中多页同显+看图当前+WARP)
    constexpr size_t kMaxBytes = 512ull * 1024 * 1024;   // RT总字节上限
    size_t totalBytes = (size_t)W * H * 4;
    for (const auto& s : s_sharedVecRT) totalBytes += (size_t)s.W * s.H * 4;
    while (s_sharedVecRT.size() >= kMax || (totalBytes > kMaxBytes && !s_sharedVecRT.empty())) {
        size_t victim = 0;
        for (size_t i = 1; i < s_sharedVecRT.size(); i++)
            if (s_sharedVecRT[i].use < s_sharedVecRT[victim].use) victim = i;
        totalBytes -= (size_t)s_sharedVecRT[victim].W * s_sharedVecRT[victim].H * 4;
        if (s_sharedVecRT[victim].tex)
            B->destroyTexture((render::TexHandle)s_sharedVecRT[victim].tex);
        s_sharedVecRT.erase(s_sharedVecRT.begin() + (long)victim);
    }
    s_sharedVecRT.push_back(SharedVecRTSlot{(uint32_t)fresh, W, H, contentSig,
                                            ++s_sharedVecClock, rasterOk});
    return (uint32_t)fresh;
}

// (#2878) 区域混入共享键(编辑/看图/WARP三链同式调用): rasterScale+x0/y0+W/H
// — 与内容规范签名异或构成共享缓存完整键(同内容同区域=同一RT)
uint64_t regionMixKey(const VectorDisplayRegion& region) {
    uint64_t h = 1469598103934665603ull;
    auto mixb = [&h](uint32_t b) { h ^= (uint64_t)b; h *= 1099511628211ull; };
    auto mixf = [&mixb](float f) { uint32_t b; memcpy(&b, &f, 4); mixb(b); };
    mixf(region.rasterScale);
    mixf(region.x0); mixf(region.y0);
    mixb((uint32_t)region.W); mixb((uint32_t)region.H);
    return h;
}

// (#2878风主令·四模式渲染统一) VectorCurveData**内容规范签名**: 编辑(Layer)
// 与看图(fcp层)两链数据源不同, 但渲染输入同为VectorCurveData → 对渲染输入
// 本身哈希 = 跨模式同内容同键(共享缓存命中 → 编辑/看图/WARP/退出交接渲染
// 结果逐位一致)。锚点(x,y,pressure float位)+样式全字段+开/矩形/反相标记。
uint64_t vectorCurveDataSignature(const VectorCurveData& vd) {
    uint64_t h = 1469598103934665603ull;
    auto mixb = [&h](uint32_t b) { h ^= (uint64_t)b; h *= 1099511628211ull; };
    auto mixf = [&mixb](float f) { uint32_t b; memcpy(&b, &f, 4); mixb(b); };
    for (size_t ci = 0; ci < vd.anchors.size(); ci++) {
        // (#15136) 锚点整块字节哈希(CurvePt平凡布局12B, 位敏感语义不变;
        // 逐点3×mixf在千点层×每帧ensureLayerVectorDisplayTexture=62ms/帧)
        h = hashBytes(h, vd.anchors[ci].data(),
                      vd.anchors[ci].size() * sizeof(Layer::CurvePt));
        mixb((uint32_t)vd.anchors[ci].size());
        if (ci < vd.isRect.size()) mixb(vd.isRect[ci] ? 1u : 0u);
        if (ci < vd.isOpen.size()) mixb(vd.isOpen[ci] ? 1u : 0u);
        if (ci < vd.isInverted.size()) mixb(vd.isInverted[ci] ? 1u : 0u);
        if (ci < vd.styles.size()) {
            const auto& st = vd.styles[ci];
            mixf(st.size); mixf(st.hardness); mixf(st.opacity);
            mixb((uint32_t)st.shape);
            mixb(st.gradFill ? 1u : 0u);
            for (int k = 0; k < 4; k++) mixb(st.color[k]);
            for (int k = 0; k < 4; k++) mixb(st.gc1[k]);
            for (int k = 0; k < 4; k++) mixb(st.gc2[k]);
            mixf(st.gx1); mixf(st.gy1); mixf(st.gx2); mixf(st.gy2);
            mixb((uint32_t)st.gradMode);
            hashSvgBypass(h, st);                   // (#3040) SVG旁路字段入显示缓存键
        }
    }
    return h ? h : 1ull;
}

// (#2846/#2847) 显示矢量RT(独立于保存口径vectorTexHandle, 互不干扰): 按共用
// 区域口径(画布可见区域×显示像素比)重渲 → 任意缩放级别都清晰。
// (#2878) 改挂进程级共享缓存(所有模式唯一RT源): Layer字段=弱引用(不拥有
// 纹理, 显示链quad判断/锚点hover回读继续用), 释放由缓存LRU/文档换代统一管理。
// 编辑器侧不调cacheReset: 画布尺寸变化由sig含W/H自然失效; 文档换代清空只由
// 看图侧(fp档位)驱动 — 退出编辑重渲按渲染幂等性逐位复原(无视觉跳变)。
// (#2878) 签名=vectorCurveDataSignature(渲染输入规范哈希, 与看图侧同键) —
// 旧layerVectorSignature编辑/看图两套键值域不同=跨模式永不命中(统一缺口)。
uint32_t ensureLayerVectorDisplayTexture(Layer& l, int canvasW, int canvasH,
                                         const VectorDisplayRegion& region) {
    if (!l.isVectorLayer || canvasW <= 0 || canvasH <= 0) return 0;
    uint64_t lsig = layerVectorSignature(l);
    if (lsig == 0) return 0;   // 内容空(无有效曲线)
    VectorCurveData data;
    layerVectorData(l, data);
    // 内容规范签名 + 区域混入(区域/系数变化→重建)
    uint64_t sig = vectorCurveDataSignature(data);
    sig ^= regionMixKey(region);   // 区域/系数入键(与看图侧同式)
    if (sig == 0) sig = 1;
    // (#3492) 笔迹进行中: 传层现有dispTex原地重渲(签名逐帧变=每帧cache miss,
    // 复用槽消除新建RT/LRU驱逐churn=绘画期闪烁根因); 非进行中正常sig查找
    uint32_t tex = ensureVectorDisplayRTShared(sig, canvasW, canvasH, data, region,
                                               l.vectorStrokeLive ? l.vectorDispTexHandle : 0);
    // 弱引用登记(显示quad判断/锚点hover回读用; 不销毁)
    l.vectorDispTexHandle = tex;
    l.vectorDispTexW = tex ? region.W : 0;
    l.vectorDispTexH = tex ? region.H : 0;
    l.vectorDispSig = tex ? sig : 0;
    return tex;
}

// (#3042 S3) SVG 动画轨道按文档时间 t 求值并覆盖 vd — 编辑/看图共用唯一实现
// (原 renderer applyViewerSvgAnims 主体迁移): 样式覆盖经 svganim 共享
// applyOverridesToStyle(alpha 链除权还原/paint 覆盖/stroke 系/宽度/dashoffset),
// transform → 锚点画布px域仿射 + 边线宽随缩放(additive/accumulate 在 svganim
// 仿射域累积)。base 参数只消费 op 系(fillOp/strokeOp/op), 其余从 vd 当前样式取。
void svgAnimApplyToVectorData(const std::vector<std::vector<const svganim::Track*>>& perCurve,
                              const std::vector<svganim::Base>& base, double t,
                              VectorCurveData& vd, int canvasW, int canvasH,
                              const std::vector<int>* curveDom) {
    // (#3359) 每帧重置动画仿射标记(scratch拷贝源为静态快照, 防御性清零)
    for (auto& st0 : vd.styles) { st0.animXfSet = false; st0.animDispOn = false; }
    for (size_t i = 0; i < vd.styles.size() && i < perCurve.size(); i++) {
        if (perCurve[i].empty()) continue;
        auto& st = vd.styles[i];
        // (#3158) 几何轨道(d/r/x1…): 锚点表替换(画布 px → 归一化)。多几何
        // 轨道取首个生效。curveDom=该曲线在轨道 targetCurves 域中的索引
        // (编辑链 vd序≠Layer序; 空缺=恒等, i 即目标域索引)。
        if (i < vd.anchors.size()) {
            for (const svganim::Track* tr : perCurve[i]) {
                if (tr->geoKeys.empty()) continue;
                int dom = (curveDom && i < curveDom->size()) ? (*curveDom)[i] : (int)i;
                std::vector<float> gpts;
                if (svganim::evalTrackGeo(*tr, t, dom, gpts) && gpts.size() >= 4) {
                    std::vector<Layer::CurvePt> cps;
                    cps.reserve(gpts.size() / 2);
                    for (size_t q = 0; q + 1 < gpts.size(); q += 2)
                        cps.push_back({gpts[q] / canvasW, gpts[q + 1] / canvasH, 1.f});
                    vd.anchors[i] = std::move(cps);
                    break;
                }
            }
        }
        svganim::Base bs;
        memcpy(bs.fill, st.gc1, 4);
        memcpy(bs.stroke, st.color, 4);
        bs.width = st.size; bs.dashOff = st.dashOff;
        bs.furFreq = st.furFreq;  // (#3358) 毛绒噪声频率基准(to/additive相对)
        if (i < base.size()) {
            bs.fillOp = base[i].fillOp;
            bs.strokeOp = base[i].strokeOp;
            bs.op = base[i].op;
        }
        svganim::Overrides ovr;
        svganim::applyTarget(perCurve[i], t, bs, ovr);
        if (ovr.displaySet) st.animDispOn = ovr.display;   // (#3363) display 显隐轨
        // StyleIO 双向映射(共享 applyOverridesToStyle: alpha链除权/paint覆盖/stroke系/宽度)
        svganim::StyleIO io;
        memcpy(io.gc1, st.gc1, 4); memcpy(io.gc2, st.gc2, 4);
        io.lineRGB[0] = st.color[0]; io.lineRGB[1] = st.color[1]; io.lineRGB[2] = st.color[2];
        io.strokeOp = st.opacity; io.size = st.size; io.dashOff = st.dashOff;
        io.nstops = st.nstops; io.snstops = st.snstops; io.gradFill = st.gradFill;
        memcpy(io.stopCol, st.stopCol, sizeof(io.stopCol));
        for (int k = 0; k < st.nstops && k < 16; k++) io.stopPos[k] = st.stopPos[k];
        io.gpos[0] = st.gx1; io.gpos[1] = st.gy1; io.gpos[2] = st.gx2; io.gpos[3] = st.gy2;
        io.furFreq = st.furFreq;  // (#3358) 静态值载入, furFreqSet轨覆盖后回读
        io.furScale = st.furScale; // (#3390) 静态值载入, furScaleSet轨覆盖后回读
        svganim::applyOverridesToStyle(ovr, bs, io);
        memcpy(st.gc1, io.gc1, 4); memcpy(st.gc2, io.gc2, 4);
        st.color[0] = io.lineRGB[0]; st.color[1] = io.lineRGB[1]; st.color[2] = io.lineRGB[2];
        st.opacity = io.strokeOp; st.size = io.size; st.dashOff = io.dashOff;
        st.nstops = io.nstops; st.snstops = io.snstops; st.gradFill = io.gradFill;
        memcpy(st.stopCol, io.stopCol, sizeof(st.stopCol));
        for (int k = 0; k < st.nstops && k < 16; k++) st.stopPos[k] = io.stopPos[k];
        st.gx1 = io.gpos[0]; st.gy1 = io.gpos[1]; st.gx2 = io.gpos[2]; st.gy2 = io.gpos[3];
        st.furFreq = io.furFreq;  // (#3358) 时变毛绒噪声频率(baseFrequency动画轨)
        st.furScale = io.furScale; // (#3390) 时变位移强度(scale动画轨)
        if (ovr.xformSet && i < vd.anchors.size()) {   // transform→锚点仿射(画布px域)+线宽随缩放
            const float* m = ovr.xform;
            // (#3359) 存动画仿射(画布px域)供furOverPass噪声锚定(毛绒相对形状刚性)
            memcpy(st.animXf, m, sizeof(st.animXf));
            st.animXfSet = true;
            for (auto& pt : vd.anchors[i]) {
                float px = pt.x * canvasW, py = pt.y * canvasH;
                pt.x = (m[0]*px + m[2]*py + m[4]) / canvasW;
                pt.y = (m[1]*px + m[3]*py + m[5]) / canvasH;
            }
            float sx = std::sqrt(m[0]*m[0] + m[1]*m[1]);
            float sy = std::sqrt(m[2]*m[2] + m[3]*m[3]);
            st.size = std::clamp(st.size * (sx + sy) * 0.5f, 0.f, 100.f);
        }
    }
}

// ============================================================================
// (#3092风主令) 动画矢量显示统一渲染器 — 看图/编辑完全共用, 纯GPU
//
// 旧链(看图t2.svg/编辑播放/看图s_vfa三路)每帧全量CPU物化: 字符串解析+
// 轨道求值+全锚点重写+全内容签名哈希+RT创建(≤8MB零填)/光栅化/LRU淘汰销毁
// = 看图模式叠加看图独有管线负载后边际超帧预算 → 丢vblank → 播放不平滑
// (风主#15673铁证: 编辑模式同物化代码流畅)。本渲染器:
//   · 槽=静态内容身份键^区域键 → 持久RT(零每帧纹理创建/销毁/LRU churn);
//   · 静态几何(edges)缓存于画布px域, 构建一次(样条采样+边生成零每帧CPU);
//   · 仿射动画: polygonCoveragePass xform在PS积分前应用(复合矩阵=动画×
//     区域映射, GPU侧端点变换); 颜色/渐变/透明度动画: vectorShadePass
//     每帧uniform(渐变端点/stop表天然uniform驱动);
//   · 每帧CPU仅轨道求值(applyTarget, µs级)+uniform组装;
//   · 仿射安全(刚体+均匀缩放, 带宽缩放语义=当前锚点仿射链逐位等价)走GPU;
//     非安全(非刚体仿射作用于带/stroke-width动画/dash动画/非SVG曲线)整帧
//     退化CPU物化(svgAnimApplyToVectorData+renderVectorCurvesToRT, 仍持久RT)。
// (槽结构AnimVecGroup/AnimVecSlot/存储与上限kAnimVecSlotMax已前移至
//  vectorDisplayCacheReset之前 — reset需清理动画槽)
namespace {

// 组样式+轨道求值 → 动画后样式与覆盖量(与svgAnimApplyToVectorData单曲线段
// 逐位同口径: applyTarget→StyleIO映射→applyOverridesToStyle)
// ovr按次全量重置(applyTarget只重置xform不清Set标志 — 复用会残留前次状态)
void animVecApplyStyle(const Layer::VectorStyle& baseSt, const svganim::Base& base,
                       const std::vector<const svganim::Track*>& tracks, double t,
                       Layer::VectorStyle& outSt, svganim::Overrides& ovr) {
    outSt = baseSt;
    ovr = svganim::Overrides{};
    svganim::Base bs;
    memcpy(bs.fill, baseSt.gc1, 4);
    memcpy(bs.stroke, baseSt.color, 4);
    bs.width = baseSt.size; bs.dashOff = baseSt.dashOff;
    bs.fillOp = base.fillOp; bs.strokeOp = base.strokeOp; bs.op = base.op;
    bs.furFreq = baseSt.furFreq;  // (#3358) 毛绒噪声频率基准(to/additive相对)
    bs.furScale = baseSt.furScale; // (#3390) 位移强度基准(scale轨相对基准)
    svganim::applyTarget(tracks, t, bs, ovr);
    svganim::StyleIO io;
    memcpy(io.gc1, baseSt.gc1, 4); memcpy(io.gc2, baseSt.gc2, 4);
    io.lineRGB[0] = baseSt.color[0]; io.lineRGB[1] = baseSt.color[1];
    io.lineRGB[2] = baseSt.color[2];
    io.strokeOp = baseSt.opacity; io.size = baseSt.size; io.dashOff = baseSt.dashOff;
    io.nstops = baseSt.nstops; io.snstops = baseSt.snstops; io.gradFill = baseSt.gradFill;
    memcpy(io.stopCol, baseSt.stopCol, sizeof(io.stopCol));
    for (int k = 0; k < baseSt.nstops && k < 16; k++) io.stopPos[k] = baseSt.stopPos[k];
    io.gpos[0] = baseSt.gx1; io.gpos[1] = baseSt.gy1;
    io.gpos[2] = baseSt.gx2; io.gpos[3] = baseSt.gy2;
    io.furFreq = baseSt.furFreq;  // (#3358) 静态值载入, furFreqSet轨覆盖后回读
    io.furScale = baseSt.furScale; // (#3390) 静态值载入, furScaleSet轨覆盖后回读
    svganim::applyOverridesToStyle(ovr, bs, io);
    memcpy(outSt.gc1, io.gc1, 4); memcpy(outSt.gc2, io.gc2, 4);
    outSt.color[0] = io.lineRGB[0]; outSt.color[1] = io.lineRGB[1];
    outSt.color[2] = io.lineRGB[2];
    outSt.opacity = io.strokeOp; outSt.size = io.size; outSt.dashOff = io.dashOff;
    outSt.nstops = io.nstops; outSt.snstops = io.snstops; outSt.gradFill = io.gradFill;
    memcpy(outSt.stopCol, io.stopCol, sizeof(outSt.stopCol));
    for (int k = 0; k < io.nstops && k < 16; k++) outSt.stopPos[k] = io.stopPos[k];
    outSt.gx1 = io.gpos[0]; outSt.gy1 = io.gpos[1];
    outSt.gx2 = io.gpos[2]; outSt.gy2 = io.gpos[3];
    outSt.furFreq = io.furFreq;  // (#3358) 时变毛绒噪声频率(baseFrequency动画轨)
    outSt.furScale = io.furScale; // (#3390) 时变位移强度(scale动画轨)
}

// 填充上色参数(与renderVectorCurvesToRT的shade lambda逐位同数学)
// (#3191转交修复) 渐变端点/径向焦点施加动画xform: 端点定义在动画前用户空间,
// 几何经mfull=xform×区域映射变换时端点必须同仿射(否则旋转/平移动画渐变不
// 随动=上喙beakGrad高光错位根因); useDyn路径transform已烘焙入锚点但端点
// 未烘焙, 同样需要。映射=画布归一→画布px→xform仿射→区域映射(×ss−o×ss),
// 与mfull逐位同式。
void animVecFillShade(const Layer::VectorStyle& st, int canvasW, int canvasH,
                      float ss, float ox, float oy, const float* xform,
                      render::Backend::VectorShadeParams& p) {
    auto mapEnd = [&](float nx, float ny, float& rx, float& ry) {
        float px = nx * (float)canvasW, py = ny * (float)canvasH;
        if (xform) {
            float tx = xform[0] * px + xform[2] * py + xform[4];
            float ty = xform[1] * px + xform[3] * py + xform[5];
            px = tx; py = ty;
        }
        rx = px * ss - ox * ss;
        ry = py * ss - oy * ss;
    };
    for (int k = 0; k < 4; k++) { p.col0[k] = st.gc1[k] / 255.f; p.col1[k] = st.gc2[k] / 255.f; }
    mapEnd(st.gx1, st.gy1, p.gx0, p.gy0);
    mapEnd(st.gx2, st.gy2, p.gx1, p.gy1);
    p.mode = (float)std::clamp(st.gradMode, 0, 2);
    p.hasGrad = 1.f;
    p.opacity = 1.f;
    if (st.svg) {
        p.spread = std::clamp(st.spread, 0, 2);
        if (st.nstops >= 2 && st.nstops <= Layer::VectorStyle::kMaxStops) {
            p.nstops = st.nstops;
            for (int i = 0; i < st.nstops; i++) {
                p.stopPos[i] = st.stopPos[i];
                for (int k = 0; k < 4; k++) p.stopCol[i * 4 + k] = st.stopCol[i * 4 + k] / 255.f;
            }
        }
        if ((int)p.mode == 1 && st.fx > -1e29f && st.fy > -1e29f) {
            float gxc, gyc;
            mapEnd(st.gx1, st.gy1, gxc, gyc);
            float rx = p.gx1 - gxc, ry = p.gy1 - gyc;
            float rad = std::sqrt(rx * rx + ry * ry);
            float fxr, fyr;
            mapEnd(st.fx, st.fy, fxr, fyr);
            float ddx = fxr - gxc, ddy = fyr - gyc;
            float fl = std::sqrt(ddx * ddx + ddy * ddy);
            if (rad > 1e-6f && fl > rad * 0.95f) {
                float kk = rad * 0.95f / std::max(fl, 1e-6f);
                fxr = gxc + ddx * kk; fyr = gyc + ddy * kk;
            }
            p.hasFocus = 1; p.fx = fxr; p.fy = fyr;
        }
    }
}

// 描边上色参数(与strokeShade lambda同数学; 渐变端点=描边渐变sgx;
// #3191转交修复: 端点同animVecFillShade施加动画xform)
void animVecStrokeShade(const Layer::VectorStyle& st, int canvasW, int canvasH,
                        float ss, float ox, float oy, const float* xform,
                        render::Backend::VectorShadeParams& p) {
    auto mapEnd = [&](float nx, float ny, float& rx, float& ry) {
        float px = nx * (float)canvasW, py = ny * (float)canvasH;
        if (xform) {
            float tx = xform[0] * px + xform[2] * py + xform[4];
            float ty = xform[1] * px + xform[3] * py + xform[5];
            px = tx; py = ty;
        }
        rx = px * ss - ox * ss;
        ry = py * ss - oy * ss;
    };
    for (int k = 0; k < 4; k++) {
        p.col0[k] = st.color[k] / 255.f; p.col1[k] = st.color[k] / 255.f;
    }
    p.opacity = st.opacity;
    if (st.svg && st.snstops >= 2 && st.snstops <= Layer::VectorStyle::kMaxStops) {
        mapEnd(st.sgx[0], st.sgx[1], p.gx0, p.gy0);
        mapEnd(st.sgx[2], st.sgx[3], p.gx1, p.gy1);
        p.mode = (float)std::clamp(st.smode, 0, 1);
        p.hasGrad = 1.f;
        p.nstops = st.snstops;
        p.spread = std::clamp(st.spread, 0, 2);
        for (int i = 0; i < st.snstops; i++) {
            p.stopPos[i] = st.sstopPos[i];
            for (int k = 0; k < 4; k++) p.stopCol[i * 4 + k] = st.sstopCol[i * 4 + k] / 255.f;
        }
        for (int k = 0; k < 4; k++) {
            p.col0[k] = st.sstopCol[k] / 255.f;
            p.col1[k] = st.sstopCol[(st.snstops - 1) * 4 + k] / 255.f;
        }
    } else {
        p.hasGrad = 0.f;
    }
}

// 静态bbox(画布px)×复合仿射 → RT像素bbox(scissor; 外扩1px)
void animVecBboxRT(const float bbox[4], const float m[6], int W, int H, int out[4]) {
    float xs[4] = { bbox[0], bbox[2], bbox[0], bbox[2] };
    float ys[4] = { bbox[1], bbox[1], bbox[3], bbox[3] };
    float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
    for (int i = 0; i < 4; i++) {
        float px = m[0] * xs[i] + m[2] * ys[i] + m[4];
        float py = m[1] * xs[i] + m[3] * ys[i] + m[5];
        x0 = std::min(x0, px); x1 = std::max(x1, px);
        y0 = std::min(y0, py); y1 = std::max(y1, py);
    }
    out[0] = std::max(0, (int)std::floor(x0) - 1);
    out[1] = std::max(0, (int)std::floor(y0) - 1);
    out[2] = std::min(W - 1, (int)std::ceil(x1) + 1);
    out[3] = std::min(H - 1, (int)std::ceil(y1) + 1);
}

// 槽构建: baseVd SVG组结构(sibling链)→静态几何(画布px域采样ss=1/origin=0)
// 仿射安全组; 任一非SVG曲线/dash带 → groups空(CPU兜底专用槽)
bool animVecBuildSlot(AnimVecSlot& slot, const VectorCurveData& vd,
                      const std::vector<std::vector<const svganim::Track*>>& perCurve,
                      const std::vector<svganim::Base>& base) {
    const size_t total = vd.anchors.size();
    slot.groups.clear();
    std::vector<ImVec2> px;
    std::vector<float> edges, pxPg;
    size_t ci = 0;
    while (ci < total) {
        bool svgCi = ci < vd.styles.size() && vd.styles[ci].svg;
        if (!svgCi) { slot.groups.clear(); return false; }   // 非SVG曲线(dab链): CPU兜底槽
        size_t ci0 = ci;
        size_t j = ci + 1;   // 组首(孤立sibling=单曲线组, 同renderSvgGroup兜底口径)
        // (#3278) 连锁条件加渲染样式一致性(异色组拆分, 见 svgStyleChainable)
        while (j < total && j < vd.styles.size() && vd.styles[j].svg &&
               vd.styles[j].sibling == 1 &&
               svgStyleChainable(vd.styles[ci0], vd.styles[j])) j++;
        AnimVecGroup g;
        const Layer::VectorStyle* fst = nullptr;
        const Layer::VectorStyle* sst = nullptr;
        for (size_t k = ci; k < j; k++) {
            const Layer::VectorStyle& st = vd.styles[k];
            bool rect = k < vd.isRect.size() && vd.isRect[k];
            bool open = k < vd.isOpen.size() && vd.isOpen[k];
            sampleCurveWithPress(vd.anchors[k], rect, open, slot.canvasW, slot.canvasH,
                                 1.f, 0.f, 0.f, false, st.shape, px, pxPg);
            if (px.empty()) continue;
            // (#3199) fur不做几何扰动: 静态缓存边保真几何, 主渲染走像素域
            // svgDisplacePass(feDisplacementMap精确语义); 阴影层用未扰动轮廓
            // (σ5 blur下毛刺轮廓差不可辨)。旧几何域近似=双重位移根因已除。
            bool gradOn = st.gradFill && (st.gc1[3] > 0 || st.gc2[3] > 0);
            if (!open && gradOn) {
                polyEdges(px, edges);
                g.fillEdges.insert(g.fillEdges.end(), edges.begin(), edges.end());
                if (!fst) {
                    fst = &st;
                    if (k < base.size()) g.fillBase = base[k];
                }
            }
            if (st.size > 0.01f && st.opacity > 0.01f) {
                svgStrokeBandEdges(px, !open, std::max(st.size, 0.f) * 0.5f,
                                   std::clamp(st.cap, 0, 2), std::clamp(st.join, 0, 2),
                                   st.miter >= 1.f ? st.miter : 4.f,
                                   st.dashCount > 0 ? st.dash : nullptr,
                                   st.dashCount > 8 ? 8 : st.dashCount, st.dashOff,
                                   g.bandEdges);
                if (!sst) {
                    sst = &st;
                    if (k < base.size()) g.strokeBase = base[k];
                }
                if (st.dashCount > 0) g.bandedDash = true;
            }
            if (k < perCurve.size())
                for (const svganim::Track* tr : perCurve[k]) {
                    // (#3195) 组轨道去重: 同 shape 拆分曲线(fill+stroke 对/多子路径)
                    // 共享 docShapeIdx/groups → 同一轨道命中组内全部曲线, 逐曲线无去重
                    // 拼接使 g.tracks 含同轨道 N 次 → applyTarget 对 transform 复合 N
                    // 次(位移/旋转×N): 近侧脚蹼(对)×2 位移脱离腿/头部 fill 对×2 颠簸
                    // vs 纯线条单曲线×1 错位/上喙 fill 对×2 旋转 vs 高光×1 错位(geodbg
                    // 实测对组 ty=3.97 vs 单组 1.99 精确 2 倍)。SMIL 语义=每动画元素
                    // 对宿主贡献一次; CPU 物化路径(svgAnimApplyToVectorData 逐曲线)
                    // 与导入侧(#3065 hostElem 精确配对)同口径。首现序=文档序(组内各
                    // 曲线同 shape 身份 → 目标规则命中集合恒同, 梯度 stop 轨仅命中首
                    // 条 fill 曲线=组首)。
                    if (std::find(g.tracks.begin(), g.tracks.end(), tr) !=
                        g.tracks.end())
                        continue;
                    g.tracks.push_back(tr);
                    if (tr && !tr->geoKeys.empty()) g.hasGeo = true;   // (#3181) 几何轨道标记
                }
        }
        g.curveBegin = ci; g.curveEnd = j;   // (#3181) 组曲线域(geo重建定位)
        g.hasFill = fst != nullptr && !g.fillEdges.empty();
        g.hasStroke = sst != nullptr && !g.bandEdges.empty();
        if (fst) g.fillSt = *fst;
        if (sst) g.strokeSt = *sst;
        if (g.hasFill || g.hasStroke) {
            // 静态bbox=fill+band边并集
            g.bbox[0] = 1e30f; g.bbox[1] = 1e30f; g.bbox[2] = -1e30f; g.bbox[3] = -1e30f;
            auto acc = [&](const std::vector<float>& es) {
                for (size_t i = 0; i + 3 < es.size(); i += 4) {
                    g.bbox[0] = std::min({g.bbox[0], es[i], es[i + 2]});
                    g.bbox[1] = std::min({g.bbox[1], es[i + 1], es[i + 3]});
                    g.bbox[2] = std::max({g.bbox[2], es[i], es[i + 2]});
                    g.bbox[3] = std::max({g.bbox[3], es[i + 1], es[i + 3]});
                }
            };
            acc(g.fillEdges); acc(g.bandEdges);
            g.fillRule = (ci < vd.styles.size() && vd.styles[ci].fillRule) ? 1 : 0;
            g.paintStrokeFirst =
                svgStrokePaintFirst(ci < vd.styles.size() ? vd.styles[ci].paintOrder : 0) ? 1 : 0;
            // (#3406) coverage缓存资格: coverage=纯几何函数(边×bbox×fillRule×xform),
            // 几何域随t变的轨道(geo锚点morph/transform·motion域映射/dash带)排除;
            // 渐变stop/opacity等纯样式轨不改变coverage → 可缓存(修正旧判
            // tracks.empty()过严: 样式轨组被误排除→每帧重光栅=4K全屏svgcov
            // 4.4ms的组成)。阴影/辉光/毛绒/dispNone均为shade/像素域特效, 不改变
            // coverage本身 → 不排除。JS合成轨后期加轨由animVecSyncJsTracks
            // 就地失效本标记。
            // (#3426根修) animateTransform轨attribute=类型名(translate/rotate/
            // scale/skewX/skewY), 旧判仅"transform"漏类型名→旋转/平移组被误缓存,
            // coverage冻结首帧角度(太阳光线/车轮辐条静止根因)。几何变轨全排除:
            // xform族+motion+stroke-width(带宽动画改带几何)。
            bool covBlock = g.hasGeo || g.bandedDash;
            if (!covBlock)
                for (const svganim::Track* tr : g.tracks) {
                    if (!tr) continue;
                    const std::string& a = tr->attribute;
                    if (tr->isMotion || a == "transform" || a == "css-transform" ||
                        a == "translate" || a == "scale" || a == "rotate" ||
                        a == "skewX" || a == "skewY" || a == "stroke-width") {
                        covBlock = true;
                        break;
                    }
                }
            g.covCacheOk = !covBlock;
            slot.groups.push_back(std::move(g));
        }
        ci = j;
    }
    // (#3181) geo轨(d morphing)与dash带+动画轨组都不再整帧退化CPU物化 — 二者走
    // 每帧边重建GPU路径(animVecRebuildDynEdges: morphed锚点/dash带几何动画
    // dashOff/width/transform烘焙→CR采样→边→polygonCoveragePass区域映射xform+
    // vectorShadePass), 精确还原动画语义。仅非SVG曲线(dab链)仍CPU兜底。
    return true;
}

// (#3363) JS合成轨道活性同步: 宿主 jsSynth 表(值非时间函数, 脚本任意改) →
// 槽 ownedSynth 对齐。身份=(targetId, attribute); 三种操作:
//   ①注销: 槽已登记但 live 不再有(宿主上下文换血) → perCurve/groups 摘指针+删节点
//   ②值更新: 命中槽内拷贝 → keys[0].value 原位改(单键离散轨, 求值链当帧即取新值)
//   ③新轨: 整拷贝入 ownedSynth(list 追加=节点地址稳定) + perCurve[目标曲线]
//     + 覆盖目标曲线的组 g.tracks(GPU求值链=animVecApplyStyle(g.tracks);
//     CPU兜底链=slot.perCurve; 组内多目标曲线经 break 去重=元素级一次应用)
// 合成轨无 geoKeys → 组 hasGeo 不变; dash组动画 dashOff 经 ovr.dashOffSet 由
// animVecRebuildDynEdges bandDyn 分支承接。gen=宿主代(槽记录值相等=零开销直返)。
// 返回=本次是否改槽(新轨/值变更/注销; true=调用方须重物化)。
static bool animVecSyncJsTracks(AnimVecSlot& slot,
                                const std::list<svganim::Track>& live, uint64_t gen) {
    if (slot.jsGen == gen) return false;   // 本帧无变更
    slot.jsGen = gen;
    auto findOwned = [&slot](const std::string& id,
                             const std::string& attr) -> svganim::Track* {
        for (auto& tr : slot.ownedSynth)
            if (tr.targetId == id && tr.attribute == attr) return &tr;
        return nullptr;
    };
    // ①注销 live 不再含有的槽内合成轨
    int nDel = 0;
    for (size_t i = slot.synthReg.size(); i-- > 0; ) {
        const svganim::Track* tr = slot.synthReg[i];
        bool found = false;
        for (const auto& lt : live)
            if (lt.targetId == tr->targetId && lt.attribute == tr->attribute) {
                found = true; break;
            }
        if (found) continue;
        for (auto& pc : slot.perCurve) {
            for (size_t j = pc.size(); j-- > 0; )
                if (pc[j] == tr) pc.erase(pc.begin() + (long)j);
        }
        for (auto& g : slot.groups) {
            for (size_t j = g.tracks.size(); j-- > 0; )
                if (g.tracks[j] == tr) g.tracks.erase(g.tracks.begin() + (long)j);
        }
        for (auto it = slot.ownedSynth.begin(); it != slot.ownedSynth.end(); ++it)
            if (&*it == tr) { slot.ownedSynth.erase(it); break; }
        slot.synthReg.erase(slot.synthReg.begin() + (long)i);
        nDel++;
    }
    // ②③值更新/新轨登记
    int nNew = 0, nUpd = 0;
    for (const auto& lt : live) {
        svganim::Track* owned = findOwned(lt.targetId, lt.attribute);
        if (owned) {
            if (owned->keys.size() == 1 && lt.keys.size() == 1 &&
                owned->keys[0].value != lt.keys[0].value) {
                owned->keys[0].value = lt.keys[0].value;
                nUpd++;
            }
            // (#3363) line 几何轨 geoKeys 同步(值+锚点表成对更新, 旧注释
            // "合成轨无 geoKeys"已失效 — line x1/y1/x2/y2 合成轨携带单帧锚点表)
            if (owned->geoKeys != lt.geoKeys) {
                owned->geoKeys = lt.geoKeys;
                owned->geoSubOf = lt.geoSubOf;
                nUpd++;
            }
            continue;
        }
        slot.ownedSynth.push_back(lt);
        svganim::Track* nt = &slot.ownedSynth.back();
        slot.synthReg.push_back(nt);
        for (int ci : nt->targetCurves)
            if (ci >= 0 && ci < (int)slot.perCurve.size()) {
                if (nt->jsGroupXf)   // (#3363) 组级transform: 求值序先于叶轨(DOM层级)
                    slot.perCurve[ci].insert(slot.perCurve[ci].begin(), nt);
                else
                    slot.perCurve[ci].push_back(nt);
            }
        for (auto& g : slot.groups)
            for (int ci : nt->targetCurves)
                if (ci >= (int)g.curveBegin && ci < (int)g.curveEnd) {
                    g.tracks.push_back(nt);
                    if (!nt->geoKeys.empty()) g.hasGeo = true;   // (#3363) line几何轨→动态边重建
                    animVecInvalidateGroupCov(slot, g);   // (#3406) 加轨=输出不再恒定, 失效组缓存
                    break;
                }
        nNew++;
    }
    static int s_syncLog = 0;
    if (s_syncLog < 5 || (s_syncLog % 300) == 0)
        LOGD("[svgjs] 槽同步: gen=%llu 值更新=%d 新轨=%d 注销=%d 槽内合成轨=%zu\n",
             (unsigned long long)gen, nUpd, nNew, nDel, slot.ownedSynth.size());
    s_syncLog++;
    return (nNew | nUpd | nDel) != 0;
}

// (#3363) 组级 display:none 透明化: 组含隐藏曲线且无激活 display 轨 → 组样式
// alpha 清零(GPU shade 链输出透明=不可见, edges 照常画=零结构变更); display 轨
// 激活(ovr.displaySet&&ovr.display)后恢复。CPU 链曲线级由 svgAnimApplyToVectorData
// (animDispOn)+renderVectorCurvesToRT 跳过承接; 此处=GPU 链(animVecRenderGpu/
// 动态组链共用)。
static bool svgGrpHasDispNone(const AnimVecSlot& slot, const AnimVecGroup& g) {
    for (size_t k = g.curveBegin; k < g.curveEnd; k++)
        if (k < slot.baseVd.styles.size() && slot.baseVd.styles[k].dispNone)
            return true;
    return false;
}
static void svgGrpDispFade(const AnimVecSlot& slot, const AnimVecGroup& g,
                           const svganim::Overrides& ovr,
                           Layer::VectorStyle& fst, Layer::VectorStyle& sst) {
    if (!svgGrpHasDispNone(slot, g)) return;
    if (ovr.displaySet && ovr.display) return;
    fst.gc1[3] = 0; fst.gc2[3] = 0; fst.opacity = 0.f;
    sst.gc1[3] = 0; sst.gc2[3] = 0; sst.opacity = 0.f;
}

// (#3191) 定向profiling: animVecRenderGpu各段CPU耗时累计+gpuprof GPU分段
// (svga/svgcov/svgshd/svgend)。累计恒开(段级QPC~20ns), 汇总日志需Env
// svg.proflog=1(默认0, debug-server env.set可开) — 稳态零输出零日志。
static bool s_svgProfLog = false;
static bool s_svgGeoDbg = false;
// (#3406) 静态组coverage缓存运行时开关(默认开): 关=全部组逐帧重光栅化走
// 共享cov原路径 — 同实例开/关对照验证正确性(同t消除跨实例时序偏移)与性能。
static bool s_svgCovCache = true;
static const bool s_svgProfReg = [] {
    Env::instance().registerBool(
        "svg.proflog", [] { return s_svgProfLog; },
        [](bool v) { s_svgProfLog = v; return true; },
        "svg动画渲染profiling日志(每2s汇总各段CPU耗时/组数/边数)");
    Env::instance().registerBool(
        "svg.geodbg", [] { return s_svgGeoDbg; },
        [](bool v) { s_svgGeoDbg = v; return true; },
        "svg动画几何取证: 星形/自交检测+组样式/xform域dump(#3191缺陷A/B/C)");
    Env::instance().registerBool(
        "svg.covcache", [] { return s_svgCovCache; },
        [](bool v) { s_svgCovCache = v; return true; },
        "svg动画静态组coverage缓存(#3406): 关=逐帧重光栅化(对照/验证用)");
    return true;
}();
struct AnimVecProfAcc {
    double styleNs = 0, rebuildNs = 0, covNs = 0, shadeNs = 0, totalNs = 0;
    int frames = 0, groups = 0, dynGroups = 0, covCalls = 0, shadeCalls = 0;
    long long covEdges = 0;         // coverage pass提交的边数合计
    long long covEdgeRowPairs = 0;  // Σ(边数×bbox高) — 逐像素PS成本模型系数
    double bboxPx = 0;              // Σ bbox面积(px)
    std::chrono::steady_clock::time_point lastLog =
        std::chrono::steady_clock::now();
    void reset() { *this = AnimVecProfAcc{}; }
};
AnimVecProfAcc s_animVecProf;
inline double profMs(double ns) { return ns * 1e-6; }

// (#3191) GPU动画路径中途失败(return false→整帧CPU兜底)原因诊断 —
// svg.geodbg门控, 命中≥2s节流打印分类计数(定位CPU兜底根因)。
static void gpFailHit(int kind, size_t grpBegin, double t) {
    static const char* kNames[] = { "非刚体仿射", "线宽动画+stroke",
                                    "dash带+stroke+轨", "covPass失败",
                                    "shadePass失败", "covRT创建失败" };
    static int s_cnt[8] = {};
    static double s_lastT = -1;
    static std::chrono::steady_clock::time_point s_last;
    if (kind >= 0 && kind < 8) s_cnt[kind]++;
    s_cnt[7]++;   // 总帧数(帧级调用: kind<0)
    auto now = std::chrono::steady_clock::now();
    if (std::chrono::steady_clock::now() - s_last > std::chrono::seconds(2)) {
        s_last = now;
        LOGD("[geodbg] GPU路径失败计数: 非刚体=%d 线宽动画=%d dash带=%d "
             "cov失败=%d shade失败=%d covRT失败=%d (组%zu t=%.3f 最近原因=%s)\n",
             s_cnt[0], s_cnt[1], s_cnt[2], s_cnt[3], s_cnt[4], s_cnt[5],
             grpBegin, t, kind >= 0 ? kNames[kind] : "帧级");
        memset(s_cnt, 0, sizeof(s_cnt));
    }
}

// (#3191取证) 星形/自交检测: 采样折线绕质心的角度序列应单调(质心在内的
// 简单多边形), 回摆=星形/自交几何。env svg.geodbg门控, 命中≥2s节流。
static void geodbgStarCheck(int curveIdx, double t,
                            const std::vector<ImVec2>& px) {
    static std::chrono::steady_clock::time_point s_last;
    size_t n = px.size();
    if (n < 16) return;
    double cx = 0, cy = 0;
    for (const auto& p : px) { cx += p.x; cy += p.y; }
    cx /= (double)n; cy /= (double)n;
    int viol = 0, firstIdx = -1, back = 0;
    float firstRev = 0.f, prevA = 0.f;
    for (size_t i = 0; i < n; i++) {
        float a = std::atan2((float)((double)px[i].y - cy),
                             (float)((double)px[i].x - cx));
        if (i) {
            float d = a - prevA;
            while (d > 3.14159265f) d -= 6.28318531f;
            while (d < -3.14159265f) d += 6.28318531f;
            if (d < -0.02f) {
                viol++;
                if (firstIdx < 0) { firstIdx = (int)i; firstRev = d; }
            } else if (d > 0.02f) back++;
        }
        prevA = a;
    }
    // 简单凸/凹多边形=单方向回摆0; 交织振荡(回摆>总推进1/3)=星形特征
    if (viol > 4 && viol > back / 2 &&
        std::chrono::steady_clock::now() - s_last > std::chrono::seconds(2)) {
        s_last = std::chrono::steady_clock::now();
        int ci0 = firstIdx >= 0 ? (firstIdx + n - 2) % (int)n : 0;
        LOGD("[geodbg] 曲线%d t=%.3f 点%zu 质心(%.1f,%.1f) 回摆%d次/推进%d"
             "(首%.3frad@%d) p0=(%.1f,%.1f) p%d=(%.1f,%.1f) pN-1=(%.1f,%.1f)"
             " — 疑星形/自交几何(眼睛星爆/阴影白圈取证)\n",
             curveIdx, t, n, cx, cy, viol, back, firstRev, firstIdx,
             px[0].x, px[0].y, ci0, px[ci0].x, px[ci0].y,
             px[n - 1].x, px[n - 1].y);
    }
}

// (#3181) 动态组边每帧重建: geo morphing锚点(evalTrackGeo首生效轨, 与
// svgAnimApplyToVectorData同口径) + dash带几何动画(dashOff/width/transform) →
// transform烘焙入锚点(画布px域仿射+线宽随缩放, 同svgAnimApplyToVectorData数学)
// → CR采样(ss=1/origin=0画布px域, 与静态构建animVecBuildSlot同管线) →
// fill边(polyEdges)+描边带边(svgStrokeBandEdges, 动画线宽sst.size/dashOff)。
// 返回false=无需动态重建(geo轨非活跃且dash带无几何动画)→调用方用静态缓存边。
// bbox=重建边并集(画布px)。CR centripetal对控制点非线性→不预计算关键帧表,
// 每帧标准采样保与CPU物化路径逐位同语义(精确还原动画数据含义)。
bool animVecRebuildDynEdges(AnimVecSlot& slot, const AnimVecGroup& g, double t,
                            const svganim::Overrides& ovr, const Layer::VectorStyle& sst,
                            std::vector<float>& fillEdges, std::vector<float>& bandEdges,
                            float bbox[4]) {
    // 需动态重建判定: (a) geo轨活跃(锚点morphing改变几何) 或 (b) dash带组有
    // 几何相关动画(dashOff图案位移/width带宽/transform变换改变带几何)。
    // 否则静态缓存边足够(零每帧重建)。
    bool geoActive = false;
    if (g.hasGeo) {
        for (size_t k = g.curveBegin; k < g.curveEnd && k < slot.baseVd.anchors.size() && !geoActive; k++) {
            if (k >= slot.perCurve.size()) continue;
            int dom = (slot.curveDom.empty() || k >= slot.curveDom.size()) ? (int)k : slot.curveDom[k];
            for (const svganim::Track* tr : slot.perCurve[k]) {
                if (!tr || tr->geoKeys.empty()) continue;
                std::vector<float> tmp;
                if (svganim::evalTrackGeo(*tr, t, dom, tmp) && tmp.size() >= 4) { geoActive = true; break; }
            }
        }
    }
    bool bandDyn = g.bandedDash && (ovr.dashOffSet || ovr.widthSet || ovr.xformSet);
    if (!geoActive && !bandDyn) return false;   // 静态缓存边足够
    fillEdges.clear(); bandEdges.clear();
    std::vector<ImVec2> px;
    std::vector<float> pxPg;
    std::vector<float> edges;
    float tScale = 1.f;   // 线宽随transform缩放(同svgAnimApplyToVectorData)
    if (ovr.xformSet) {
        float sx = std::sqrt(ovr.xform[0] * ovr.xform[0] + ovr.xform[1] * ovr.xform[1]);
        float sy = std::sqrt(ovr.xform[2] * ovr.xform[2] + ovr.xform[3] * ovr.xform[3]);
        tScale = (sx + sy) * 0.5f;
    }
    for (size_t k = g.curveBegin; k < g.curveEnd && k < slot.baseVd.anchors.size(); k++) {
        const Layer::VectorStyle& st = slot.baseVd.styles[k];
        bool rect = k < slot.baseVd.isRect.size() && slot.baseVd.isRect[k];
        bool open = k < slot.baseVd.isOpen.size() && slot.baseVd.isOpen[k];
        std::vector<Layer::CurvePt> anchors = slot.baseVd.anchors[k];
        if (k < slot.perCurve.size()) {
            int dom = (slot.curveDom.empty() || k >= slot.curveDom.size()) ? (int)k : slot.curveDom[k];
            for (const svganim::Track* tr : slot.perCurve[k]) {
                if (!tr || tr->geoKeys.empty()) continue;
                std::vector<float> gpts;
                if (svganim::evalTrackGeo(*tr, t, dom, gpts) && gpts.size() >= 4) {
                    anchors.clear(); anchors.reserve(gpts.size() / 2);
                    for (size_t q = 0; q + 1 < gpts.size(); q += 2)
                        anchors.push_back({gpts[q] / slot.canvasW, gpts[q + 1] / slot.canvasH, 1.f});
                    break;   // 首生效轨(同svgAnimApplyToVectorData)
                }
            }
        }
        if (ovr.xformSet) {   // transform烘焙入锚点(画布px域仿射)
            const float* m = ovr.xform;
            for (auto& pt : anchors) {
                float ax = pt.x * slot.canvasW, ay = pt.y * slot.canvasH;
                pt.x = (m[0] * ax + m[2] * ay + m[4]) / slot.canvasW;
                pt.y = (m[1] * ax + m[3] * ay + m[5]) / slot.canvasH;
            }
        }
        sampleCurveWithPress(anchors, rect, open, slot.canvasW, slot.canvasH,
                             1.f, 0.f, 0.f, false, st.shape, px, pxPg);
        if (px.empty()) continue;
        // (#3199) fur不做几何扰动: 动态重建边同静态缓存边保真几何, 主渲染
        // fill/strokePass像素域svgDisplacePass位移(几何域=像素域双重位移根因已除)。
        if (s_svgGeoDbg) geodbgStarCheck((int)k, t, px);   // (#3191取证)
        bool gradOn = st.gradFill && (st.gc1[3] > 0 || st.gc2[3] > 0);
        if (!open && gradOn) {
            polyEdges(px, edges);
            fillEdges.insert(fillEdges.end(), edges.begin(), edges.end());
        }
        float w = sst.size * tScale;   // 动画线宽×transform缩放
        // (#3191 v5根修) 曲线自身无描边(st.size=0且st.opacity=0, 提取侧#15276口径:
        // 无stroke形状size/opacity=0)则不生成带 — 旧仅判组级sst(默认size=20/op=1/
        // color=白)为眼瞳等纯fill曲线生成20px白带覆盖fill=眼睛白圈白方块根因
        // (静态构建1967同判定st.size>0.01&&st.opacity>0.01, 两口径已对齐)。
        if (w > 0.01f && sst.opacity > 0.01f && st.size > 0.01f && st.opacity > 0.01f) {
            svgStrokeBandEdges(px, !open, std::max(w, 0.f) * 0.5f,
                               std::clamp(st.cap, 0, 2), std::clamp(st.join, 0, 2),
                               st.miter >= 1.f ? st.miter : 4.f,
                               st.dashCount > 0 ? st.dash : nullptr,
                               st.dashCount > 8 ? 8 : st.dashCount, sst.dashOff,
                               bandEdges);
        }
    }
    bbox[0] = 1e30f; bbox[1] = 1e30f; bbox[2] = -1e30f; bbox[3] = -1e30f;
    auto acc = [&](const std::vector<float>& es) {
        for (size_t i = 0; i + 3 < es.size(); i += 4) {
            bbox[0] = std::min({bbox[0], es[i], es[i + 2]});
            bbox[1] = std::min({bbox[1], es[i + 1], es[i + 3]});
            bbox[2] = std::max({bbox[2], es[i], es[i + 2]});
            bbox[3] = std::max({bbox[3], es[i + 1], es[i + 3]});
        }
    };
    acc(fillEdges); acc(bandEdges);
    if (s_svgGeoDbg && g.curveBegin >= 90 && g.curveBegin <= 125) {   // (#3191 v5取证) 头部区域重建边专项(眼睛白圈定位)
        static std::chrono::steady_clock::time_point s_lastRb;
        if (std::chrono::steady_clock::now() - s_lastRb > std::chrono::seconds(2)) {
            s_lastRb = std::chrono::steady_clock::now();
            LOGD("[geodbg] 重建 组[%zu..%zu) fill边=%zu band边=%zu bbox=(%.1f,%.1f)-(%.1f,%.1f) "
                 "sstColor=(%u,%u,%u) sstSize=%.2f sstOp=%.2f t=%.3f\n",
                 g.curveBegin, g.curveEnd, fillEdges.size() / 4, bandEdges.size() / 4,
                 bbox[0], bbox[1], bbox[2], bbox[3],
                 sst.color[0], sst.color[1], sst.color[2], sst.size, sst.opacity, t);
        }
    }
    return true;
}
// 每帧GPU渲染: 仿射安全组走coverage(xform)+shade(uniform); 任一组非安全
// → 返回false(调用方整帧CPU兜底)
bool animVecRenderGpu(AnimVecSlot& slot, double t) {
    auto profT0 = std::chrono::steady_clock::now();
    gpuprof::mark("svga");   // (#3191) GPU分段起点(段=前段mark→此=帧内其余GPU)
    auto profSinceMs = [](std::chrono::steady_clock::time_point t0) {
        return std::chrono::duration<double, std::milli>(
                   std::chrono::steady_clock::now() - t0)
            .count();
    };
    auto* B = render::g_backend;
    render::TexHandle dstRT = (render::TexHandle)slot.tex;
    // (#3191) R32F覆盖RT→CS逐行精确光栅化(含fillRule resolve); 后端不支持
    // 回退RGBA8(旧PS逐像素路径), 两路输出同数学。
    render::TexHandle cov = ensureCoverageRTF(slot.W, slot.H);
    if (cov == render::INVALID_TEX) cov = ensureCoverageRT(slot.W, slot.H);
    if (cov == render::INVALID_TEX) return false;
    if (!B->beginPaintTarget(dstRT)) return false;
    B->clearCurrentTarget(0.f, 0.f, 0.f, 0.f);
    B->endPaintTarget();
    // (#3426) texB每帧清零(半透明组逐帧累积浓白根修)
    if (slot.domSplit > 0 && slot.texB) {
        if (!B->beginPaintTarget((render::TexHandle)slot.texB)) return false;
        B->clearCurrentTarget(0.f, 0.f, 0.f, 0.f);
        B->endPaintTarget();
    }
    // (#3181) geo重建缓冲复用(避免每帧每组malloc churn)
    std::vector<float> geoFill, geoBand;
    float geoBbox[4] = {0.f, 0.f, 0.f, 0.f};
    // (#3199) shadow组成员判定(组首样式携带 feDropShadow 参数; 同id连续组=区间)
    auto grpShadowOf = [](const AnimVecGroup& gg) {
        return gg.fillSt.shadowGroup > 0 ? gg.fillSt.shadowGroup : gg.strokeSt.shadowGroup;
    };
    // 边bake: edges(画布px)×仿射m→RT像素域追加(阴影cov单pass合并需同域)
    auto bakeEdges = [](const std::vector<float>& es, const float m[6],
                        std::vector<float>& out) {
        out.reserve(out.size() + es.size());
        for (size_t i = 0; i + 3 < es.size(); i += 4) {
            out.push_back(m[0] * es[i] + m[2] * es[i + 1] + m[4]);
            out.push_back(m[1] * es[i] + m[3] * es[i + 1] + m[5]);
            out.push_back(m[0] * es[i + 2] + m[2] * es[i + 3] + m[4]);
            out.push_back(m[1] * es[i + 2] + m[3] * es[i + 3] + m[5]);
        }
    };
    // (#3199) feDropShadow阴影层(GPU动画路径): 区间[a,b)组成员当帧edges合并
    // (动态组重建bake/静态组xform复合bake)→cov(flood并集=SourceAlpha近似)→
    // flood色×floodOp shade→blur(radius=2σ)→offset(dx,dy)合成dst — 先于成员
    // 正常渲染(阴影垫下, feMergeNode shadow under SourceGraphic语义)。
    auto renderShadowLayerGpu = [&](size_t a, size_t b) -> bool {
        // (#3204根修) shadow组级参数不再取区间首组fillSt — s2.svg shadow区间
        // 首shape=后轮外胎(fill="none" stroke-only)→fillSt=默认样式(shadowSigma
        // =0)→旧代码直接return true=整个松鼠+车阴影静默丢失(用户安装版实测无
        // 阴影根因; #3199自测走静态路径取曲线级样式故有阴影=假阳性)。组级参数
        // 区间一致 → 从区间内任一组取首个携带shadow参数的样式(fill或stroke)。
        const Layer::VectorStyle* s0p = nullptr;
        for (size_t gi = a; gi < b && !s0p; gi++) {
            const auto& g2 = slot.groups[gi];
            if (g2.fillSt.shadowSigma > 0.01f) s0p = &g2.fillSt;
            else if (g2.strokeSt.shadowSigma > 0.01f) s0p = &g2.strokeSt;
        }
        if (!s0p) return true;
        const Layer::VectorStyle& s0 = *s0p;
        std::vector<float> allE;
        for (size_t gi = a; gi < b; gi++) {
            const auto& g2 = slot.groups[gi];
            Layer::VectorStyle fst2 = g2.fillSt, sst2 = g2.strokeSt;
            svganim::Overrides ov2;
            animVecApplyStyle(g2.fillSt, g2.fillBase, g2.tracks, t, fst2, ov2);
            animVecApplyStyle(g2.strokeSt, g2.strokeBase, g2.tracks, t, sst2, ov2);
            svgGrpDispFade(slot, g2, ov2, fst2, sst2);   // (#3363) display:none 组透明化
            float m[6];
            bool dyn = g2.hasGeo || (g2.bandedDash && !g2.tracks.empty());
            if (dyn) {
                // 动态重建(geoFill/geoBand被主循环复用→帧局部拷贝);
                // 边已烘焙动画xform(画布px)→仅区域映射。
                // (#3204根修) rebuild返回false=无需重建(geo非活跃/dash带静态)
                // 而非失败 — 旧版误当失败整帧return false放弃GPU路径(每组
                // 触发→shadow组区间含任一geo组即整帧CPU兜底=性能雪崩源)。
                // false时改走静态边bake(与else分支同m, geo未活跃=静态边即真)。
                std::vector<float> fe2, be2;
                float bb2[4] = {0.f, 0.f, 0.f, 0.f};
                if (animVecRebuildDynEdges(slot, g2, t, ov2, sst2, fe2, be2, bb2)) {
                    m[0] = slot.ss; m[1] = 0; m[2] = 0; m[3] = slot.ss;
                    m[4] = -slot.ox * slot.ss; m[5] = -slot.oy * slot.ss;
                    bakeEdges(fe2, m, allE);
                    bakeEdges(be2, m, allE);
                    continue;
                }
            }
            {
                // 静态边(画布px)+动画仿射复合区域映射(同主循环mfull公式)
                if (ov2.xformSet) {
                    const float* xf = ov2.xform;
                    m[0] = xf[0] * slot.ss; m[1] = xf[1] * slot.ss;
                    m[2] = xf[2] * slot.ss; m[3] = xf[3] * slot.ss;
                    m[4] = xf[4] * slot.ss - slot.ox * slot.ss;
                    m[5] = xf[5] * slot.ss - slot.oy * slot.ss;
                } else {
                    m[0] = slot.ss; m[1] = 0; m[2] = 0; m[3] = slot.ss;
                    m[4] = -slot.ox * slot.ss; m[5] = -slot.oy * slot.ss;
                }
                bakeEdges(g2.fillEdges, m, allE);
                bakeEdges(g2.bandEdges, m, allE);
            }
        }
        if (allE.empty()) return true;
        float ex0 = 1e30f, ey0 = 1e30f, ex1 = -1e30f, ey1 = -1e30f;
        for (size_t i = 0; i + 3 < allE.size(); i += 4) {
            ex0 = std::min({ex0, allE[i], allE[i + 2]});
            ex1 = std::max({ex1, allE[i], allE[i + 2]});
            ey0 = std::min({ey0, allE[i + 1], allE[i + 3]});
            ey1 = std::max({ey1, allE[i + 1], allE[i + 3]});
        }
        if (ex1 < ex0 || ey1 < ey0) return true;
        int spad = std::max(2, (int)std::ceil(s0.shadowSigma * 2.f * slot.ss +
            std::max(std::abs(s0.shadowDx), std::abs(s0.shadowDy)) * slot.ss));
        int sbox[4] = { std::max(0, (int)std::floor(ex0) - spad),
                        std::max(0, (int)std::floor(ey0) - spad),
                        std::min(slot.W - 1, (int)std::ceil(ex1) + spad),
                        std::min(slot.H - 1, (int)std::ceil(ey1) + spad) };
        if (sbox[2] < sbox[0] || sbox[3] < sbox[1]) return true;
        render::TexHandle sRT = ensureGlowRT(slot.W, slot.H);
        render::TexHandle sTmp = ensureGlowTmpRT(slot.W, slot.H);
        // (#3204根修) cov=R32F CS路径(O(bbox行×边)) — 旧RGBA8 cov走PS逐像素
        // O(bbox像素×边数), shadow组bbox≈全图×数千边=每帧数ms级GPU爆炸源。
        render::TexHandle sCov = ensureCoverageRTF(slot.W, slot.H);
        if (sCov == render::INVALID_TEX) sCov = ensureCoverageRT(slot.W, slot.H);
        if (sRT == render::INVALID_TEX || sTmp == render::INVALID_TEX ||
            sCov == render::INVALID_TEX) return false;
        if (!B->beginPaintTarget(sRT)) return false;
        B->clearCurrentTarget(0.f, 0.f, 0.f, 0.f);
        B->endPaintTarget();
        if (!B->polygonCoveragePass(sCov, slot.W, slot.H, allE.data(),
                                    (int)(allE.size() / 4), sbox, 0)) return false;
        render::Backend::VectorShadeParams ssp = {};
        ssp.col0[0] = s0.shadowCol[0] / 255.f;
        ssp.col0[1] = s0.shadowCol[1] / 255.f;
        ssp.col0[2] = s0.shadowCol[2] / 255.f;
        ssp.col0[3] = 1.f;
        memcpy(ssp.col1, ssp.col0, sizeof ssp.col0);
        ssp.opacity = s0.shadowCol[3] / 255.f;   // flood-opacity
        B->vectorShadePass(sRT, sCov, slot.W, slot.H, ssp, sbox);
        float srad = s0.shadowSigma * 2.f * slot.ss;
        B->applyBlurPass(sRT, sTmp, slot.W, slot.H, srad, 0, sbox, true);   // (#3208) sRT=premul域
        B->applyBlurPass(sTmp, sRT, slot.W, slot.H, srad, 1, sbox, true);
        // (#3204) composite限域: 写域=sbox+(dx,dy)偏移 → scissor扩|dx|,|dy|
        // (src域外discard=dst原值直透, 扩域无害)
        int adx = std::abs((int)std::lround(s0.shadowDx * slot.ss));
        int ady = std::abs((int)std::lround(s0.shadowDy * slot.ss));
        int obbox[4] = { std::max(0, sbox[0] - adx), std::max(0, sbox[1] - ady),
                         std::min(slot.W - 1, sbox[2] + adx),
                         std::min(slot.H - 1, sbox[3] + ady) };
        B->compositeTexPass(dstRT, sRT, render::INVALID_TEX,
                            (int)std::lround(s0.shadowDx * slot.ss),
                            (int)std::lround(s0.shadowDy * slot.ss), 0xF, obbox, true);
        return true;
    };
        for (size_t grpIdx = 0; grpIdx < slot.groups.size(); grpIdx++) {
        const auto& g = slot.groups[grpIdx];
        auto& gm = slot.groups[grpIdx];   // (#3406) 可变引用: 组coverage缓存字段写入(g保持const防御)
        // (#3426) 分层路由: 曲线DOM序>=domSplit的组渲染到texB(主subject层), 否则tex
        if (slot.domSplit > 0 && slot.texB) {
            const int gDom = (int)((g.curveBegin < slot.curveDom.size())
                                  ? slot.curveDom[g.curveBegin] : g.curveBegin);
            dstRT = (gDom >= slot.domSplit) ? (render::TexHandle)slot.texB
                                            : (render::TexHandle)slot.tex;
        }
        // (#3199) shadow区间首组: 垫阴影层(成员正常渲染照旧)
        {
            int shG = grpShadowOf(g);
            if (shG > 0 && (grpIdx == 0 || grpShadowOf(slot.groups[grpIdx - 1]) != shG)) {
                size_t j2 = grpIdx + 1;
                while (j2 < slot.groups.size() && grpShadowOf(slot.groups[j2]) == shG) j2++;
                if (!renderShadowLayerGpu(grpIdx, j2)) return false;
            }
        }
        auto stT0 = std::chrono::steady_clock::now();
        Layer::VectorStyle fst = g.fillSt, sst = g.strokeSt;
        svganim::Overrides ovr;
        animVecApplyStyle(g.fillSt, g.fillBase, g.tracks, t, fst, ovr);
        animVecApplyStyle(g.strokeSt, g.strokeBase, g.tracks, t, sst, ovr);
        svgGrpDispFade(slot, g, ovr, fst, sst);   // (#3363) display:none 组透明化
        s_animVecProf.styleNs += profSinceMs(stT0) * 1e6;
        if (s_svgGeoDbg && s_animVecProf.frames % 120 == 0) {   // (#3191取证) 脚蹼xform域+阴影白圈样式dump
            const auto& a0 = g.curveBegin < slot.baseVd.anchors.size()
                                 ? slot.baseVd.anchors[g.curveBegin]
                                 : std::vector<Layer::CurvePt>{};
            LOGD("[geodbg] 组[%zu..%zu) n组边=%.0f p0=(%.2f,%.2f) xform=%s"
                 "(%.2f,%.2f,%.2f,%.2f,%.2f,%.2f) fill=(%u,%u,%u,%u)grad=%d"
                 "stops=%d mode=%d glow=%.1f | strokeW=%.2f op=%.2f dashN=%d\n",
                 g.curveBegin, g.curveEnd,
                 (double)(g.fillEdges.size() + g.bandEdges.size()) / 4.0,
                 a0.empty() ? 0.f : a0[0].x, a0.empty() ? 0.f : a0[0].y,
                 ovr.xformSet ? "SET" : "no",
                 ovr.xform[0], ovr.xform[1], ovr.xform[2],
                 ovr.xform[3], ovr.xform[4], ovr.xform[5],
                 fst.gc1[0], fst.gc1[1], fst.gc1[2], fst.gc1[3],
                 fst.gradFill ? 1 : 0, fst.nstops, fst.gradMode,
                 fst.glowSigma, sst.size, sst.opacity, sst.dashCount);
        }
        // (#3181) 边来源: 需动态重建组(geo轨活跃 或 dash带+几何动画)→每帧重建
        // (transform烘焙入锚点, 任意transform精确); 否则静态缓存边+仿射。
        bool useDyn = false;
        const std::vector<float>* fillE = &g.fillEdges;
        const std::vector<float>* bandE = &g.bandEdges;
        const float* bboxPtr = g.bbox;
        if (g.hasGeo || (g.bandedDash && !g.tracks.empty())) {
            auto rbT0 = std::chrono::steady_clock::now();
            useDyn = animVecRebuildDynEdges(slot, g, t, ovr, sst, geoFill, geoBand, geoBbox);
            s_animVecProf.rebuildNs += profSinceMs(rbT0) * 1e6;
            if (useDyn) { fillE = &geoFill; bandE = &geoBand; bboxPtr = geoBbox;
                          s_animVecProf.dynGroups++; }
        }
        s_animVecProf.groups++;
        // 仿射安全判定: 仅静态缓存边+仿射(transform未烘焙入锚点)时需要。
        // xform未设(纯值动画)=恒等✓; 刚体+均匀缩放(带几何变换与锚点仿射重生成带
        // 逐位等价); 带宽动画(dash/width)非恒等 → CPU兜底。动态重建已烘焙transform
        // (任意transform精确)→无需刚体限制。
        if (!useDyn) {
            if (ovr.xformSet) {
                const float* m = ovr.xform;
                float sx = std::sqrt(m[0] * m[0] + m[1] * m[1]);
                float sy = std::sqrt(m[2] * m[2] + m[3] * m[3]);
                float sm = std::max(sx, sy);
                bool rigid = std::fabs(sx - sy) < 0.02f * std::max(sm, 1e-6f) &&
                             std::fabs(m[0] * m[2] + m[1] * m[3]) < 0.02f * std::max(sm * sm, 1e-6f);
                if (!rigid) { if (s_svgGeoDbg) gpFailHit(0, g.curveBegin, t); return false; }
                if (g.hasStroke && (ovr.widthSet || g.bandedDash)) {
                    if (s_svgGeoDbg) gpFailHit(1, g.curveBegin, t);
                    return false;
                }
            } else if (g.hasStroke && ovr.widthSet) {
                if (s_svgGeoDbg) gpFailHit(2, g.curveBegin, t);
                return false;   // 带宽动画(非仿射): 边带几何变化 → CPU重物化
            }
        }
        // 复合仿射: 动态重建(transform已烘焙入锚点)→仅区域映射; 否则画布px→
        // (动画仿射)→×ss-origin×ss→RT px
        float a, b2, c, d, e, f;
        if (useDyn) {
            a = slot.ss; b2 = 0.f; c = 0.f; d = slot.ss;
            e = -slot.ox * slot.ss; f = -slot.oy * slot.ss;
        } else {
            a = ovr.xform[0] * slot.ss; b2 = ovr.xform[1] * slot.ss;
            c = ovr.xform[2] * slot.ss; d = ovr.xform[3] * slot.ss;
            e = ovr.xform[4] * slot.ss - slot.ox * slot.ss;
            f = ovr.xform[5] * slot.ss - slot.oy * slot.ss;
        }
        float mfull[6] = { a, b2, c, d, e, f };
        int bb[4];
        animVecBboxRT(bboxPtr, mfull, slot.W, slot.H, bb);
        if (bb[2] < bb[0] || bb[3] < bb[1]) continue;   // 完全移出RT
        bool doFill = useDyn ? !fillE->empty() : g.hasFill;
        bool doStroke = useDyn ? !bandE->empty() : g.hasStroke;
            // (#3406) 本组coverage源: 缓存资格组→组级R32F缓存RT, 否则共享cov RT。
            // covPass内赋值, fillPass/strokePass的shade读此句柄。
            render::TexHandle covSrc = cov;
            float covXf[4] = {0, 0, 0, 0};   // covSrc子域映射(共享cov=全域哨兵)
            auto setXf = [&](const int b[4]) {
                covXf[0] = (float)b[0]; covXf[1] = (float)b[1];
                covXf[2] = (float)(b[2] - b[0] + 1);
                covXf[3] = (float)(b[3] - b[1] + 1);
            };
            auto covPass = [&](const std::vector<float>& es, int fillRule,
                               render::TexHandle* cache, bool* cacheDone) -> bool {
            if (es.empty()) return true;
            covSrc = cov;
            covXf[0] = covXf[1] = covXf[2] = covXf[3] = 0;
            // (#3406) 输出恒定组coverage缓存: 首帧光栅化入组级R32F(done标记),
            // 后续帧跳过polygonCoveragePass(边上传+CS dispatch+GPU光栅化)直用
            // 缓存——coverage是纯边函数(组恒定), 缓存与逐帧重算逐位一致。
            // (#3406v2) bbox级: 缓存纹理=组bb域(RT像素)而非全槽RT — 4K全RT
            // 33MB/张 vs 组bbox均值~2MB(18倍省), 1GB预算可容纳全部静态组。
            // 域映射经VectorShadeParams.covXf传给shade(PS子域采样); 光栅化走
            // 局部坐标系(平移仿射+局部bbox)。预算超限/分配失败→回退共享cov原路径。
            if (cache) {
                if (!s_svgCovCache) cache = nullptr;   // (#3406) 运行时开关: 关=对照原路径
                else {
                if (*cacheDone && *cache != render::INVALID_TEX) {
                    covSrc = *cache;
                    setXf(gm.covBB);   // 命中: 恢复缓存域映射
                    return true;
                }
                if (*cache == render::INVALID_TEX) {
                    const int cw = bb[2] - bb[0] + 1, ch = bb[3] - bb[1] + 1;
                    if (cw > 0 && ch > 0 && s_covCacheBytes + (size_t)cw * (size_t)ch * 4 <=
                            kCovCacheBudget) {
                        *cache = B->createStagingTextureR32F(cw, ch);
                        if (*cache != render::INVALID_TEX) {
                            const size_t bytes = (size_t)cw * (size_t)ch * 4;
                            if (cache == &gm.covFill) gm.covFillBytes = bytes;
                            else gm.covStrokeBytes = bytes;
                            memcpy(gm.covBB, bb, sizeof gm.covBB);
                            s_covCacheBytes += bytes;
                        }
                    }
                }
                if (*cache != render::INVALID_TEX) {
                    covSrc = *cache;
                    setXf(gm.covBB);
                }
                else cache = nullptr;
                }
            }
            auto cvT0 = std::chrono::steady_clock::now();
            // (#3191) 清零语义并入polygonCoveragePass内部: R32F+CS路径自ClearUAV,
            // RGBA8+PS路径自begin+clear — 调用方不再前置beginPaintTarget(cov)
            // (旧前置对R32F无RTV bind必失败=整帧CPU兜底根因, 已由运行时
            // cov失败计数+渲染槽日志铁证)。
            // (#3406v2) 缓存目标=bbox局部域: 仿射平移-bb原点+局部bbox; 共享cov
            // =槽全RT原口径(逐位兼容)。
            bool ok;
            if (cache && covSrc == *cache) {
                const int cw = gm.covBB[2] - gm.covBB[0] + 1;
                const int ch = gm.covBB[3] - gm.covBB[1] + 1;
                int lbb[4] = {0, 0, cw - 1, ch - 1};
                float mCov[6] = { a, b2, c, d,
                                  e - (float)gm.covBB[0], f - (float)gm.covBB[1] };
                ok = B->polygonCoveragePass(covSrc, cw, ch, es.data(),
                                            (int)(es.size() / 4), lbb, fillRule, mCov);
            } else {
                ok = B->polygonCoveragePass(covSrc, slot.W, slot.H, es.data(),
                                            (int)(es.size() / 4), bb, fillRule, mfull);
            }
            if (!ok && s_svgGeoDbg) gpFailHit(3, g.curveBegin, t);   // (#3191诊断)
            if (cache && ok) *cacheDone = true;   // (#3406) 首帧成功→启用缓存
            s_animVecProf.covNs += profSinceMs(cvT0) * 1e6;
            s_animVecProf.covCalls++;
            long long nE = (long long)(es.size() / 4);
            s_animVecProf.covEdges += nE;
            s_animVecProf.covEdgeRowPairs += nE * (bb[3] - bb[1] + 1);
            s_animVecProf.bboxPx += (double)(bb[2] - bb[0] + 1) * (bb[3] - bb[1] + 1);
            gpuprof::mark("svgcov");   // (#3191) 段=前mark→此=clear+coverage GPU
            return ok;
        };
        render::Backend::VectorShadeParams sp = {}, sps = {};
        const float* endXf = ovr.xformSet ? ovr.xform : nullptr;
        animVecFillShade(fst, slot.canvasW, slot.canvasH, slot.ss, slot.ox,
                         slot.oy, endXf, sp);
        animVecStrokeShade(sst, slot.canvasW, slot.canvasH, slot.ss, slot.ox,
                           slot.oy, endXf, sps);
        auto shadeTimed = [&](render::TexHandle shadeDst, render::TexHandle covT,
                              const render::Backend::VectorShadeParams& pp) {
            auto shT0 = std::chrono::steady_clock::now();
            bool ok = B->vectorShadePass(shadeDst, covT, slot.W, slot.H, pp, bb);
            if (!ok && s_svgGeoDbg) gpFailHit(4, g.curveBegin, t);   // (#3191诊断)
            s_animVecProf.shadeNs += profSinceMs(shT0) * 1e6;
            s_animVecProf.shadeCalls++;
            gpuprof::mark("svgshd");   // (#3191) 段=前cov mark→此=shade GPU
            return ok;
        };
        // (#3199/#3204) fur像素域共用pass(feDisplacementMap精确语义): cov已含
        // 动画xform→shade到furRT0(保真位图)→噪声场位移重采样(furRT1)→over合成
        // dst(限域bb+amp余量)。噪声场钉在引用元素user space(SMIL transform改变
        // user space=噪声随组旋转/缩放,directive精确还原动画语义): 传动画仿射
        // 的逆(画布px域)→shader invA·(p/ss+origin)+t; 无动画=恒等(旧平移口径
        // 的超集, 逐位兼容)。返回false=shader未就绪→调用方直shade兜底一帧。
        auto furPixelPass = [&](const render::Backend::VectorShadeParams& pp,
                                float furScale, float furFreq, int furOct,
                                int furSeed, render::TexHandle* furCache,
                                bool* furDone) -> bool {
            render::TexHandle fur0 = ensureFurRT(0, slot.W, slot.H);
            float ampPx = furScale * slot.ss;
            int fpad = std::max(2, (int)std::ceil(ampPx) + 2);   // 位移扩散余量
            int fbbox[4] = { std::max(0, bb[0] - fpad), std::max(0, bb[1] - fpad),
                             std::min(slot.W - 1, bb[2] + fpad),
                             std::min(slot.H - 1, bb[3] + fpad) };
            if (fbbox[2] < fbbox[0] || fbbox[3] < fbbox[1]) return false;
            // (#3406) 静态fur链缓存: 无轨道组噪声场(静态种子)不随t变 → 链输出
            // 恒定。命中→仅重发链终点composite(同参同z序=输出逐位一致); 未命中→
            // 位移写目标改组级缓存RT, 首帧链成功后置done。预算超限/分配失败→
            // 回退共享furRT逐帧链(svg.covcache=0同走原路径供对照)。
            if (furCache && s_svgCovCache) {
                if (*furDone && *furCache != render::INVALID_TEX) {
                    B->compositeTexPass(dstRT, *furCache, render::INVALID_TEX,
                                        0, 0, 0xF, fbbox, true);
                    return true;
                }
                if (*furCache == render::INVALID_TEX &&
                    s_covCacheBytes + (size_t)slot.W * (size_t)slot.H * 4 <=
                        kCovCacheBudget) {
                    *furCache = B->createStagingTexture(slot.W, slot.H);
                    if (*furCache != render::INVALID_TEX) {
                        const size_t bytes = (size_t)slot.W * (size_t)slot.H * 4;
                        if (furCache == &gm.furFill) gm.furFillBytes = bytes;
                        else gm.furStrokeBytes = bytes;
                        s_covCacheBytes += bytes;
                    }
                }
            }
            render::TexHandle fur1 = (furCache && *furCache != render::INVALID_TEX)
                                         ? *furCache
                                         : ensureFurRT(1, slot.W, slot.H);
            if (fur0 == render::INVALID_TEX || fur1 == render::INVALID_TEX ||
                !B->beginPaintTarget(fur0))
                return false;
            B->clearCurrentTarget(0.f, 0.f, 0.f, 0.f);
            B->endPaintTarget();
            if (!shadeTimed(fur0, covSrc, pp)) return false;
            render::Backend::SvgDisplaceParams dp;
            dp.freqOverSs = furFreq / slot.ss;
            dp.amp = ampPx;
            dp.seed = (float)furSeed;
            dp.octaves = std::clamp(furOct, 1, 5);
            if (ovr.xformSet) {
                // 画布px域仿射逆: x'=a·x+c·y+e, y'=b·x+d·y+f
                const float* m = ovr.xform;
                float det = m[0] * m[3] - m[1] * m[2];
                if (std::fabs(det) < 1e-12f) return false;   // 奇异xform=退直shade
                float i0 = m[3] / det, i1 = -m[2] / det;
                float i2 = -m[1] / det, i3 = m[0] / det;
                float tx = (m[2] * m[5] - m[3] * m[4]) / det;
                float ty = (m[1] * m[4] - m[0] * m[5]) / det;
                dp.invA0 = i0; dp.invA1 = i1; dp.invA2 = i2; dp.invA3 = i3;
                // invBias = (A·origin + t)·freq  (origin=区域左上画布px)
                float f = furFreq;
                dp.invBiasX = (i0 * slot.ox + i1 * slot.oy + tx) * f;
                dp.invBiasY = (i2 * slot.ox + i3 * slot.oy + ty) * f;
            } else {
                // 恒等仿射=旧bias口径逐位(A=I → (origin+t)·freq=origin·freq)
                dp.noiseBiasX = dp.invBiasX = slot.ox * slot.ss * dp.freqOverSs;
                dp.noiseBiasY = dp.invBiasY = slot.oy * slot.ss * dp.freqOverSs;
            }
            if (!B->svgDisplacePass(fur0, fur1, slot.W, slot.H, dp, fbbox))
                return false;
            B->compositeTexPass(dstRT, fur1, render::INVALID_TEX, 0, 0, 0xF, fbbox, true);   // (#3208) fur1=premul域
            if (furCache && fur1 == *furCache) *furDone = true;   // (#3406) 首帧链成功→缓存生效
            return true;
        };
        auto fillPass = [&]() {
            if (!doFill) return true;
            if (!covPass(*fillE, g.fillRule, gm.covCacheOk ? &gm.covFill : nullptr,
                         gm.covCacheOk ? &gm.covFillDone : nullptr)) return false;
            memcpy(sp.covXf, covXf, sizeof sp.covXf);   // (#3406v2) 子域映射传shade
            // (#3192②裁决) 辉光组: fill入glowRT→separable blur(σ=glowSigma,
            // radius=2σ·ss同blur_ps σ=radius/2语义)→over合成dstRT — 仿静态路径
            // renderGlowCurve; 直接shade=实心圆盘硬边界根因。同静态路径辉光组
            // 不渲染stroke(文档序glow曲线仅glow fill)。
            if (fst.glowSigma > 0.01f) {
                render::TexHandle glowRT = ensureGlowRT(slot.W, slot.H);
                render::TexHandle gtmp = ensureGlowTmpRT(slot.W, slot.H);
                if (glowRT == render::INVALID_TEX || gtmp == render::INVALID_TEX)
                    return false;
                if (!B->beginPaintTarget(glowRT)) return false;
                B->clearCurrentTarget(0.f, 0.f, 0.f, 0.f);
                B->endPaintTarget();
                if (!shadeTimed(glowRT, covSrc, sp)) return false;   // (#3406) covSrc=缓存组用组级cov
                float radius = fst.glowSigma * 2.f * slot.ss;
                // (#3204) blur/composite限域bb+blur扩散(2σ) — 辉光带只在bbox周边
                int gpad = std::max(2, (int)std::ceil(fst.glowSigma * 2.f * slot.ss));
                int gbbox[4] = { std::max(0, bb[0] - gpad), std::max(0, bb[1] - gpad),
                                 std::min(slot.W - 1, bb[2] + gpad),
                                 std::min(slot.H - 1, bb[3] + gpad) };
                B->applyBlurPass(glowRT, gtmp, slot.W, slot.H, radius, 0, gbbox, true);   // (#3208) premul域
                B->applyBlurPass(gtmp, glowRT, slot.W, slot.H, radius, 1, gbbox, true);
                B->compositeTexPass(dstRT, glowRT, render::INVALID_TEX, 0, 0, 0xF, gbbox, true);   // 辉光halo(下)
                // (#3430) feMerge SourceGraphic顶层: 复施清晰源图形叠于辉光之上。
                // 旧仅合成blur版=月亮/太阳失硬边核心成模糊光团根因(feMerge=blur底+源顶)。
                if (!B->beginPaintTarget(gtmp)) return false;
                B->clearCurrentTarget(0.f, 0.f, 0.f, 0.f);
                B->endPaintTarget();
                if (!shadeTimed(gtmp, covSrc, sp)) return false;
                B->compositeTexPass(dstRT, gtmp, render::INVALID_TEX, 0, 0, 0xF, gbbox, true);   // 清晰核心(上)
                return true;
            }
            // (#3199/#3204) fur像素域(feDisplacementMap精确语义): 共用furPixelPass
            // (invXf噪声场随组旋转/缩放+bb限域, 详见其注释)。
            if (fst.furScale > 0.01f && fst.furFreq > 1e-4f) {
                // (#3358) 水面涟漪取证: baseFrequency 动画轨 → furFreq 随文档
                // 时间 t 变化(时变噪声生效证明; 静态轨=恒等于 base 不变)。
                if (s_svgGeoDbg && s_animVecProf.frames % 30 == 0)
                    LOGD("[furbf] t=%.3f furFreq=%.5f base=%.5f scale=%.2f oct=%d\n",
                         t, fst.furFreq, g.fillSt.furFreq, fst.furScale, fst.furOct);
                if (furPixelPass(sp, fst.furScale, fst.furFreq, fst.furOct, fst.furSeed,
                                 gm.covCacheOk ? &gm.furFill : nullptr,
                                 gm.covCacheOk ? &gm.furFillDone : nullptr))
                    return true;
                // shader未就绪→落到直shade(毛绒缺失一帧, 下一帧恢复)
            }
            return shadeTimed(dstRT, covSrc, sp);   // (#3406) covSrc=缓存组用组级cov
        };
        auto strokePass = [&]() {
            if (!doStroke) return true;
            if (!covPass(*bandE, 0, gm.covCacheOk ? &gm.covStroke : nullptr,
                         gm.covCacheOk ? &gm.covStrokeDone : nullptr)) return false;
            memcpy(sps.covXf, covXf, sizeof sps.covXf);   // (#3406v2) 子域映射传shade
            // (#3199/#3204) stroke带fur像素域(同fill, 样式取sst)
            if (sst.furScale > 0.01f && sst.furFreq > 1e-4f) {
                if (furPixelPass(sps, sst.furScale, sst.furFreq, sst.furOct, sst.furSeed,
                                 gm.covCacheOk ? &gm.furStroke : nullptr,
                                 gm.covCacheOk ? &gm.furStrokeDone : nullptr))
                    return true;
            }
            return shadeTimed(dstRT, covSrc, sps);   // (#3406) covSrc=缓存组用组级cov
        };
        if (fst.glowSigma > 0.01f) { if (!fillPass()) return false; }   // 辉光组仅fill
        else if (g.paintStrokeFirst) { if (!strokePass()) return false; if (!fillPass()) return false; }
        else                    { if (!fillPass()) return false; if (!strokePass()) return false; }
    }
    gpuprof::mark("svgend");   // (#3191) 段=末mark→此=组循环间隙+收尾
    s_animVecProf.totalNs += profSinceMs(profT0) * 1e6;
    s_animVecProf.frames++;
    if (s_svgProfLog) {
        auto nowT = std::chrono::steady_clock::now();
        if (nowT - s_animVecProf.lastLog >= std::chrono::seconds(2)) {
            double n = (double)s_animVecProf.frames;
            if (n > 0) {
                LOGD("[svgprof] 帧=%d 组=%.1f(动%.1f) cov=%.1f次/%.0f边/%.2fM边行/"
                     "%.2fMBbox | CPU ms/帧: 总%.3f 样式%.3f 重建%.3f "
                     "cov提交%.3f shade提交%.3f\n",
                     s_animVecProf.frames, (double)s_animVecProf.groups / n,
                     (double)s_animVecProf.dynGroups / n,
                     (double)s_animVecProf.covCalls / n,
                     (double)s_animVecProf.covEdges / n,
                     (double)s_animVecProf.covEdgeRowPairs / n / 1e6,
                     s_animVecProf.bboxPx / n / 1e6,
                     profMs(s_animVecProf.totalNs) / n,
                     profMs(s_animVecProf.styleNs) / n,
                     profMs(s_animVecProf.rebuildNs) / n,
                     profMs(s_animVecProf.covNs) / n,
                     profMs(s_animVecProf.shadeNs) / n);
            }
            s_animVecProf.reset();
            s_animVecProf.lastLog = nowT;
        }
    }
    return true;
}

// CPU兜底: 静态基数据快照→svgAnimApplyToVectorData(旧链同款物化)→
// renderVectorCurvesToRT(全语义: dab/挖孔/dash)→持久RT(零churn)
bool animVecRenderCpu(AnimVecSlot& slot, double t) {
    VectorCurveData scratch = slot.baseVd;   // 基数据拷贝(静态锚点/基础样式)
    svgAnimApplyToVectorData(slot.perCurve, slot.baseArr, t, scratch,
                             slot.canvasW, slot.canvasH,
                             slot.curveDom.empty() ? nullptr : &slot.curveDom);
    return renderVectorCurvesToRT(slot.canvasW, slot.canvasH, scratch, slot.tex,
                                  slot.ss, slot.ox, slot.oy, slot.W, slot.H);
}
}   // namespace

// 统一入口: 槽查找(LRU touch)/miss构建+持久RT; 每帧GPU物化(非安全整帧CPU
// 兜底); lastT守卫(暂停/静止t不变=直接返回零开销)。frameSig=key^hash(t)。
// (#3345风主#16268) 槽RT分辨率=region原样(无像素钳制): vectorDisplayRegion已按
// 视口有界(≤视口像素, 26M/16384护栏), 静态矢量链亦无钳制 — 旧#3204固定1.05M px
// 钳制在任何>1MP视口放大时降采样RT后quad拉伸=动画放大锯齿根因。每帧GPU成本由
// 边光栅化主导(#3204 CS路径+bbox scissor限域, svgcov 0.4-3ms), RT尺寸仅影响
// ClearUAV带宽(视口级≈MB/帧可忽略)。返回texture句柄。
// (#3426) 分层texB查询: 键=contentKey^regionMixKey(region)(与主槽同键), 返槽texB
uint32_t svgAnimVecTexBOf(uint64_t contentKey, const VectorDisplayRegion& region) {
    VectorDisplayRegion reg = region;
    uint64_t key = contentKey ^ regionMixKey(reg);
    if (key == 0) key = 1;
    for (auto& s : s_animVecSlots)
        if (s.key == key && s.domSplit > 0 && s.texB) return s.texB;
    return render::INVALID_TEX;
}

uint32_t svgAnimVectorDisplayFrame(uint64_t contentKey,
                                    const VectorCurveData& baseVd,
                                    const std::vector<std::vector<const svganim::Track*>>& perCurve,
                                    const std::vector<svganim::Base>& base,
                                    double t, int canvasW, int canvasH,
                                    const VectorDisplayRegion& region,
                                    uint64_t* frameSig,
                                    const std::vector<int>* curveDom,
                                     const std::list<svganim::Track>* jsLive,
                                     uint64_t jsGen,
                                     int domSplit) {
    auto* B = render::g_backend;
    if (!B || canvasW <= 0 || canvasH <= 0 || region.W <= 0 || region.H <= 0) return 0;
    if (baseVd.anchors.empty()) return 0;
    // (#3345) 无像素钳制: region已视口有界, RT=显示分辨率(与静态链同口径,
    // 任意放大清晰)。槽key含region键 → 分辨率随窗口稳定=槽零抖动。
    VectorDisplayRegion reg = region;
    uint64_t key = contentKey ^ regionMixKey(reg);
    if (key == 0) key = 1;
    AnimVecSlot* slot = nullptr;
    for (auto& s : s_animVecSlots)
        if (s.key == key) { s.use = ++s_animVecClock; slot = &s; break; }
    if (!slot) {
        // (#3363诊断) miss原因取证: key构成(内容键^区域键)+区域参数(定位每帧miss)
        LOGD("[svganim][dbg] 槽MISS key=%llX content=%llX regMix=%llX reg=(%.1f,%.1f)-(%.1f,%.1f) rs=%.3f W=%d H=%d 槽数=%zu\n",
             (unsigned long long)key, (unsigned long long)contentKey,
             (unsigned long long)(key ^ contentKey), reg.x0, reg.y0, reg.x1, reg.y1,
             reg.rasterScale, reg.W, reg.H, s_animVecSlots.size());
        // miss: 建槽(持久RT+静态几何), 成功光栅化首帧才登记(LRU淘汰超限)
        AnimVecSlot ns;
        ns.key = key;
        ns.canvasW = canvasW; ns.canvasH = canvasH;
        ns.ss = reg.rasterScale; ns.ox = reg.x0; ns.oy = reg.y0;
        ns.W = reg.W; ns.H = reg.H;
        ns.baseVd = baseVd;
        ns.perCurve = perCurve;
        // (#3363) JS活性轨道不入 ownedTracks 深拷贝(由 animVecSyncJsTracks 归
        // ownedSynth 活管; 双登记=transform 双重应用)。miss 重建时 live 表常非空
        // (槽被LRU淘汰而宿主缓存条目仍存续=合成轨已就绪)。
        if (jsLive && !jsLive->empty()) {
            std::unordered_set<const svganim::Track*> liveSet;
            for (const auto& lt : *jsLive) liveSet.insert(&lt);
            for (auto& pc : ns.perCurve)
                pc.erase(std::remove_if(pc.begin(), pc.end(),
                            [&liveSet](const svganim::Track* tr) {
                                return liveSet.count(tr) != 0;
                            }),
                         pc.end());
        }
        // 轨道深拷贝归槽所有 + perCurve重指(见AnimVecSlot.ownedTracks注释)
        {
            std::vector<const svganim::Track*> order;
            auto findOwned = [&order](const svganim::Track* tr) -> int {
                for (size_t i = 0; i < order.size(); i++)
                    if (order[i] == tr) return (int)i;
                return -1;
            };
            for (auto& pc : ns.perCurve)
                for (const svganim::Track* tr : pc) {
                    int ix = findOwned(tr);
                    if (ix < 0) { order.push_back(tr); ix = (int)order.size() - 1; }
                }
            ns.ownedTracks.reserve(order.size());
            for (const svganim::Track* tr : order) ns.ownedTracks.push_back(*tr);
            for (auto& pc : ns.perCurve)
                for (auto& tr : pc) tr = &ns.ownedTracks[(size_t)findOwned(tr)];
        }
        ns.baseArr = base;
        if (curveDom) ns.curveDom = *curveDom;   // (#3158) 曲线域映射(CPU物化 geo 用)
        render::TexHandle rt = B->createStagingTexture(reg.W, reg.H);
        if (rt == render::INVALID_TEX) return 0;
        ns.tex = (uint32_t)rt;
        // (#3426) 分层: domSplit>0建texB(主subject层RT, 与tex同域同分辨率)
        ns.domSplit = domSplit;
        if (domSplit > 0) {
            render::TexHandle rtB = B->createStagingTexture(reg.W, reg.H);
            if (rtB != render::INVALID_TEX) ns.texB = (uint32_t)rtB;
        }
        bool gpuOk = animVecBuildSlot(ns, baseVd, ns.perCurve, base);
        if (jsLive) animVecSyncJsTracks(ns, *jsLive, jsGen);   // (#3363) 首帧即带JS当前值
        if (gpuOk) gpuOk = animVecRenderGpu(ns, t);
        if (!gpuOk) animVecRenderCpu(ns, t);
        ns.lastT = t;
        ns.use = ++s_animVecClock;
        if (s_animVecSlots.size() >= kAnimVecSlotMax) {
            // (#3385) swap-and-pop淘汰: 不用erase(deque erase会迁移victim一侧
            // 元素, copy-assign换ownedTracks缓冲=指针失配)。move-assign对
            // vector<Track>是纯指针转移, 缓冲地址不变 → back槽指针表保持一致。
            size_t victim = 0;
            for (size_t i = 1; i < s_animVecSlots.size(); i++)
                if (s_animVecSlots[i].use < s_animVecSlots[victim].use) victim = i;
            auto& v = s_animVecSlots[victim];
            if (v.tex) B->destroyTexture((render::TexHandle)v.tex);
            animVecFreeGroupCov(v);   // (#3406) victim组coverage缓存同步销毁
            if (&v != &s_animVecSlots.back()) {
                AnimVecSlot dead = std::move(v);              // victim旧态暂存(pop后析构)
                v = std::move(s_animVecSlots.back());         // back槽整体转移(指针不变)
            }
            s_animVecSlots.pop_back();
        }
        s_animVecSlots.push_back(std::move(ns));
        slot = &s_animVecSlots.back();
        // (#3158) 渲染槽建立摘要(一次性, 诊断): GPU组/CPU兜底分流量
        // (打印于 push_back 之后 → 须读槽自身, ns 已被 move 搬空)
        {
            int nGeo = 0;
            for (const auto& tr : slot->ownedTracks) if (!tr.geoKeys.empty()) nGeo++;
            LOGD("[svganim] 渲染槽: 曲线=%zu 组=%zu 轨道=%zu 几何轨=%d→%s\n",
                     baseVd.anchors.size(), slot->groups.size(), slot->ownedTracks.size(),
                     nGeo, slot->groups.empty() ? "CPU兜底" : (nGeo > 0 ? "GPU(morphing)" : "GPU"));
            // (#3191 v5取证) 每曲线轨道归属 dump(轨道 targetCurves 错位定位):
            // 曲线i ← 轨道attr(targetCount,tg0..) — 眼瞳/beak/高光错配直接可见
            if (s_svgGeoDbg) {
                for (size_t i = 0; i < slot->perCurve.size(); i++) {
                    if (slot->perCurve[i].empty()) continue;
                    std::string as;
                    for (const auto* tr : slot->perCurve[i]) {
                        as += tr->attribute + "(";
                        if (!tr->targetCurves.empty()) {
                            as += std::to_string(tr->targetCurves.front());
                            if (tr->targetCurves.back() != tr->targetCurves.front())
                                as += "-" + std::to_string(tr->targetCurves.back());
                        } else as += "none";
                        as += ") ";
                    }
                    LOGD("[geodbg] 曲线%zu 轨道: %s\n", i, as.c_str());
                }
                // (#3191 v6取证) 轨道表 dump: 轨道attr/dur/target数/首目标(丢目标轨道定位)
                for (size_t ti = 0; ti < slot->ownedTracks.size(); ti++) {
                    const auto& tr = slot->ownedTracks[ti];
                    LOGD("[geodbg] 轨道#%zu %s dur=%.2fs keys=%zu tg=%zu%s%s\n",
                         ti, tr.attribute.c_str(), tr.dur, tr.keys.size(),
                         tr.targetCurves.size(),
                         tr.targetCurves.empty() ? "" : " 首=" + std::to_string(tr.targetCurves.front()),
                         tr.targetCurves.empty() ? " [空!丢目标]" : "");
                }
            }
        }
    } else {
        // (#3363) JS活性同步先于渲染: gen 变更或时间前进任一即重物化(时钟暂停
        // 期 JS 事件回调改值也能当帧上屏)
        bool synthChg = jsLive ? animVecSyncJsTracks(*slot, *jsLive, jsGen) : false;
        if (slot->lastT != t || synthChg) {
            // 命中且时间前进: 逐帧物化(GPU优先, 非安全整帧CPU兜底)
            bool gpuOk = !slot->groups.empty() && animVecRenderGpu(*slot, t);
            if (!gpuOk) animVecRenderCpu(*slot, t);
            slot->lastT = t;
        }
    }
    if (frameSig) {
        uint64_t h = key;
        float ft = (float)t;
        uint32_t bits; memcpy(&bits, &ft, 4);
        h ^= (uint64_t)bits * 1099511628211ull;
        *frameSig = h ? h : 1;
    }
    return slot->tex;
}

// (#3406) dyn槽RT弱引用同步: ve侧句柄在槽LRU淘汰(销毁RT)后会悬空,
// 渲染点非dirty帧逐帧查槽取当前句柄(淘汰→INVALID_TEX自然跳过上屏)。
uint32_t svgJsDynSlotTex(uint64_t dynKey) {
    if (!render::g_backend) return render::INVALID_TEX;
    for (auto& s : s_animVecSlots)
        if (s.key == dynKey) return s.tex;
    return render::INVALID_TEX;
}

// (#3406) JS动态层dyn槽: dynElems(每帧拼mini-SVG→nsvgParse→VectorCurveData,
// 与主矢量槽同模型)接入GPU矢量管线(animVecBuildSlot分组+cov CS光栅+shade PS)
// ——替代#3390遗留CPU nsvgRasterize(8.4ms/帧@1280x720, 4K全屏35%最大单项)。
// CPU只留JS attrs求值+拼装+parse(0.3ms)+anchors同源展平; 光栅化/着色全GPU。
// 槽进s_animVecSlots(复用LRU淘汰/组级cov缓存记账/vectorDisplayCacheReset)。
// structSig=几何域签名(不含styles): JS改渐变stop等纯样式帧→组零重建+cov缓存
// 命中, 仅样式通道(styles→组基样式)+shade重跑; 几何变化帧→freeCov+buildSlot
// 全量重建+cov重光栅(一帧)。GPU失败不掩盖(无CPU兜底, LOGW返回INVALID)。
uint32_t svgJsDynDisplayFrame(uint64_t dynKey, const VectorCurveData& vd,
                              uint64_t structSig, int canvasW, int canvasH,
                              const VectorDisplayRegion& region, double t) {
    if (!render::g_backend || vd.anchors.empty()) return render::INVALID_TEX;
    AnimVecSlot* hit = nullptr;
    for (auto& s : s_animVecSlots)
        if (s.key == dynKey) { s.use = ++s_animVecClock; hit = &s; break; }
    if (!hit) {
        // miss→建槽(淘汰swap-and-pop同主槽口径)
        if (s_animVecSlots.size() >= kAnimVecSlotMax) {
            size_t victim = 0;
            for (size_t i = 1; i < s_animVecSlots.size(); i++)
                if (s_animVecSlots[i].use < s_animVecSlots[victim].use) victim = i;
            auto& v = s_animVecSlots[victim];
            animVecFreeGroupCov(v);
            if (v.tex != render::INVALID_TEX)
                render::g_backend->destroyTexture(v.tex);
            if (&v != &s_animVecSlots.back())
                v = std::move(s_animVecSlots.back());   // back槽整体转移(指针稳定)
            s_animVecSlots.pop_back();
        }
        s_animVecSlots.push_back(AnimVecSlot{});
        AnimVecSlot& ns = s_animVecSlots.back();
        ns.key = dynKey;
        ns.canvasW = canvasW; ns.canvasH = canvasH;
        ns.ss = region.rasterScale; ns.ox = region.x0; ns.oy = region.y0;
        ns.W = region.W; ns.H = region.H;
        ns.dynStructSig = structSig;
        ns.tex = render::g_backend->createStagingTexture(region.W, region.H);
        if (ns.tex == render::INVALID_TEX) {
            s_animVecSlots.pop_back();
            return render::INVALID_TEX;
        }
        if (!animVecBuildSlot(ns, vd, {}, {})) {        // perCurve/base空=无轨道
            animVecFreeGroupCov(ns);
            render::g_backend->destroyTexture(ns.tex);
            s_animVecSlots.pop_back();
            LOGW("[svgjsdyn] dyn槽组构建失败(非SVG曲线?) key=%llx\n",
                 (unsigned long long)dynKey);
            return render::INVALID_TEX;
        }
        if (!animVecRenderGpu(ns, t)) {                 // 失败不掩盖(无CPU兜底)
            LOGW("[svgjsdyn] dyn槽GPU渲染失败 key=%llx\n", (unsigned long long)dynKey);
            return render::INVALID_TEX;
        }
        ns.lastT = t;
        return ns.tex;
    }
    // (#3426) 区域变更(缩放)→槽内全量重建(RT+cov新分辨率): 稳定槽键复用槽防LRU
    // churn(ve.jsDynTex句柄恒有效=缩放闪烁根因: regionMixKey入键→逐帧miss→槽
    // 淘汰→句柄悬空间歇不画)。区域不变才走签名/样式通道。
    const bool regionChanged = (hit->W != region.W || hit->H != region.H ||
                                hit->ss != region.rasterScale ||
                                hit->ox != region.x0 || hit->oy != region.y0);
    // 命中: 几何签名变→组重建(旧组cov释放); 不变→样式通道(组基样式每帧同步)
    if (regionChanged) {
        animVecFreeGroupCov(*hit);
        hit->groups.clear();
        if (hit->tex != render::INVALID_TEX)
            render::g_backend->destroyTexture(hit->tex);
        hit->ss = region.rasterScale; hit->ox = region.x0; hit->oy = region.y0;
        hit->W = region.W; hit->H = region.H;
        hit->tex = render::g_backend->createStagingTexture(region.W, region.H);
        if (hit->tex == render::INVALID_TEX) return render::INVALID_TEX;
        if (!animVecBuildSlot(*hit, vd, {}, {})) {
            LOGW("[svgjsdyn] dyn槽区域重建失败 key=%llx\n", (unsigned long long)dynKey);
            return render::INVALID_TEX;
        }
        hit->dynStructSig = structSig;
        for (auto& g : hit->groups) g.covCacheOk = false;
    } else if (hit->dynStructSig != structSig) {
        animVecFreeGroupCov(*hit);
        hit->groups.clear();
        if (!animVecBuildSlot(*hit, vd, {}, {})) {
            LOGW("[svgjsdyn] dyn槽组重建失败 key=%llx\n", (unsigned long long)dynKey);
            return render::INVALID_TEX;
        }
        hit->dynStructSig = structSig;
        // (#3406) 重建帧组covCacheOk=false: 持续动画组(签名每帧变,如雨滴)走
        // 共享cov RT路径 — 防每帧createStagingTextureR32F缓存分配风暴(实测4K
        // 全屏35次/帧分配→驱动同步等待~35ms, mesh段38ms瓶颈根因); 签名稳定
        // 帧(样式通道)组保留→covCacheOk=true仅首帧分配, 静态场景仍享缓存。
        for (auto& g : hit->groups) g.covCacheOk = false;
    } else {
        for (auto& g : hit->groups) {
            size_t ci = g.curveBegin;
            if (ci < vd.styles.size()) {
                g.fillSt = vd.styles[ci];
                g.strokeSt = vd.styles[ci];
                // 填充/描边通道开关=几何域(fillEdges/bandEdges非空); 可见性由
                // 样式alpha端控制(JS动画opacity→0=shade输出全透明, 无需关通道)
                g.hasFill = !g.fillEdges.empty();
                g.hasStroke = (vd.styles[ci].size > 0.01f &&
                               vd.styles[ci].opacity > 0.01f && !g.bandEdges.empty());
            }
        }
    }
    if (!animVecRenderGpu(*hit, t)) {
        LOGW("[svgjsdyn] dyn槽GPU渲染失败(命中) key=%llx\n", (unsigned long long)dynKey);
        return render::INVALID_TEX;
    }
    hit->lastT = t;
    return hit->tex;
}

// (#16257) 轨道表签名: 槽键须含轨道内容 — 编辑器变换修改/帧编辑→起播重新
// 装载(editorFrameAnimTracks实时差分)轨道值变而层内容签名不变 → 动画槽命中
// 旧RT+旧轨道快照(ownedTracks深拷贝)=播放旧数据。覆盖求值全部输入:
// attribute/时间参数/additive/keys(t/value/calcMode/spline)/targetCurves/
// geoKeys(维度+数据)/hostL·R/geoSubOf。轨道表小(条×keys), 每帧µs级。
static uint64_t svgTrackSetSignature(const std::vector<svganim::Track>& tracks) {
    uint64_t h = 1469598103934665603ull;
    for (const auto& tr : tracks) {
        h = hashBytes(h, tr.attribute.data(), tr.attribute.size());
        h = hashF(h, tr.dur);
        h = hashF(h, tr.begin);
        h = hashF(h, tr.end);
        h = hashBits(h, (uint32_t)tr.repeatCount);
        h = hashF(h, tr.repeatDur);
        h = hashBits(h, (uint32_t)tr.additive);
        h = hashBits(h, (uint32_t)((tr.freeze ? 1 : 0) | (tr.accumulate ? 2 : 0) |
                                   (tr.toAnim ? 4 : 0) | (tr.cssBackwards ? 8 : 0) |
                                   (tr.isCss ? 16 : 0) | (tr.isMotion ? 32 : 0)));
        h = hashBits(h, (uint32_t)tr.cssDir);
        h = hashBits(h, (uint32_t)tr.keys.size());
        for (const auto& k : tr.keys) {
            h = hashF(h, k.t);
            h = hashBytes(h, k.value.data(), k.value.size());
            h = hashBits(h, (uint32_t)k.calcMode);
            for (int q = 0; q < 4; q++) h = hashF(h, k.spline[q]);
        }
        h = hashBits(h, (uint32_t)tr.targetCurves.size());
        for (int c : tr.targetCurves) h = hashBits(h, (uint32_t)c);
        if (tr.hasDom)
            for (int q = 0; q < 6; q++) {
                h = hashF(h, tr.hostL[q]);
                h = hashF(h, tr.hostR[q]);
            }
        h = hashBits(h, (uint32_t)tr.geoKeys.size());
        for (const auto& fr : tr.geoKeys) {
            h = hashBits(h, (uint32_t)fr.size());
            for (const auto& sub : fr) {
                h = hashBits(h, (uint32_t)sub.size());
                if (!sub.empty())
                    h = hashBytes(h, sub.data(), sub.size() * sizeof(float));
            }
        }
        h = hashBits(h, (uint32_t)tr.geoSubOf.size());
        for (int c : tr.geoSubOf) h = hashBits(h, (uint32_t)c);
    }
    return h;
}

// (#3042 S3) 动画驱动的编辑显示RT: layerVectorData → vd序↔Layer曲线序映射
// (layerVectorData skip 无效曲线, targetCurves=Layer曲线序) → perCurve/base
// 构建(base op 系自 srcXml, 同源拆分对回溯同看图链) → (#3092)统一动画渲染器
// (持久RT+GPU物化, 看图/编辑完全共用) → Layer 弱引用。
// 轨道对本层无目标=数据不变=t不变=零开销。
uint32_t ensureSvgAnimVectorDisplay(Layer& l, int canvasW, int canvasH,
                                    const VectorDisplayRegion& region,
                                    const std::vector<svganim::Track>& tracks, double t,
                                    bool allowHand) {
    if (!l.isVectorLayer || canvasW <= 0 || canvasH <= 0 || tracks.empty()) return 0;
    // (#3345) 无像素钳制(与svgAnimVectorDisplayFrame同): region已视口有界,
    // RT=显示分辨率→任意放大清晰(与静态链同口径)。layer登记vectorDispTexW/H=region.W/H。
    VectorDisplayRegion reg = region;
    // 仅 SVG 来源层应用(旁路曲线带 srcXml): 手绘矢量层 targetCurves 索引
    // 误碰防护(文档级轨道索引只对 SVG 导入层有效) — 代理回普通显示链。
    // allowHand(#3063 F2)=播放装载态: 轨道表=编辑器合成的帧差异轨道按宿主
    // 层分表(宿主层可为手绘帧层), 调用方已保证 tracks 与宿主层绑定。
    if (!allowHand) {
        bool svgOrigin = false;
        for (const auto& st : l.curveStyles) if (st.svg) { svgOrigin = true; break; }
        if (!svgOrigin) return ensureLayerVectorDisplayTexture(l, canvasW, canvasH, region);
    }
    uint64_t lsig = layerVectorSignature(l);
    if (lsig == 0) return 0;
    // (#16257) 轨道表签名混入槽键: 起播装载轨道=ctx实时差分(编辑器变换修改/
    // 帧编辑→重装载新轨道值), 层内容签名不变 → 槽命中旧RT+旧轨道快照
    // (ownedTracks深拷贝)=播放旧数据(存盘退出编辑才失效的根因)。轨道内容变化
    // →键变→槽失效→当帧重建=立刻新数据。
    lsig ^= svgTrackSetSignature(tracks);
    if (lsig == 0) lsig = 1;
    VectorCurveData data;
    layerVectorData(l, data);
    std::vector<int> vdSrc;   // vd序 → Layer.curveAnchors 序(skip 同 layerVectorData)
    for (size_t ci = 0; ci < l.curveAnchors.size(); ci++) {
        bool open = (ci < l.curveOpen.size()) && (l.curveOpen[ci] != 0);
        if (l.curveAnchors[ci].size() < (open ? 2u : 3u)) continue;
        vdSrc.push_back((int)ci);
    }
    size_t n = data.styles.size();
    std::vector<std::vector<const svganim::Track*>> perCurve(n);
    std::vector<svganim::Base> base(n);
    for (size_t i = 0; i < n; i++) {
        int lc = (i < vdSrc.size()) ? vdSrc[i] : -1;
        if (lc < 0 || lc >= (int)l.curveStyles.size()) continue;
        for (const auto& tr : tracks)
            if (std::find(tr.targetCurves.begin(), tr.targetCurves.end(), lc)
                != tr.targetCurves.end())
                perCurve[i].push_back(&tr);
        // srcXml 原生 opacity 系基础值(同源拆分对: 回溯最近 svg 且非空 srcXml)
        std::string sx = l.curveStyles[lc].srcXml;
        if (sx.empty()) {
            for (int k = lc - 1; k >= 0; k--)
                if (l.curveStyles[k].svg && !l.curveStyles[k].srcXml.empty()) {
                    sx = l.curveStyles[k].srcXml; break;
                }
        }
        svganim::baseFromXml(sx, base[i]);
    }
    uint64_t fsig = 0;
    uint32_t tex = svgAnimVectorDisplayFrame(lsig, data, perCurve, base, t,
                                             canvasW, canvasH, reg, &fsig, &vdSrc);
    l.vectorDispTexHandle = tex;
    l.vectorDispTexW = tex ? reg.W : 0;
    l.vectorDispTexH = tex ? reg.H : 0;
    l.vectorDispSig = tex ? fsig : 0;
    return tex;
}

uint32_t ensureLayerVectorTexture(Layer& l, int canvasW, int canvasH) {
    auto* B = render::g_backend;
    if (!B || !l.isVectorLayer || canvasW <= 0 || canvasH <= 0) return 0;
    // (#2878) 笔迹进行中: 锚点未填(签名≠内容), 重渲=清空增量dab笔迹 →
    // 直通现有RT(合成/保存链消费增量内容; 收尾清标志后走正常幂等重渲)
    if (l.vectorStrokeLive) return l.vectorTexHandle;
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
