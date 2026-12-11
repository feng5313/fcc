// ============================================================================
// editor_svganim.cpp — (#3042/#3054/#3055/#3063/#3085) SVG SMIL/CSS 动画帧物化
// 与轨道合成子域 (refine2 §3项6 editor.cpp 域拆分第一阶段: svgAnim 子域纯搬运)
//
// 父事务#3168方案b同构决策: svg_anim.cpp 是纯 std 库(无编辑器/渲染依赖)且为
// #3158 热区, 本子域重依赖 g_ctx/Layer/render/编辑器上下文, 并入会污染该 TU
// 并制造合并冲突面 → 新建本文件承接(与 editor_text_ui.cpp 先例一致), svg_anim.cpp
// 保持不动。公共符号声明在 editor.h, 跨单元内部函数声明在 editor_internal.h。
// ============================================================================
#include "editor.h"
#include "editor_internal.h"   // svgStackSignature/svgNum/svgHex/svgPathBody 等跨单元声明
#include "editor_ui.h"         // notifyLayersChanged
#include "../svg_anim.h"       // svganim::Track/Base/Key/baseFromXml/synthSmilElement/tracksSignature
#include "../viewer.h"         // viewer 场景失效通知(needsUpdate)

#include <algorithm>
#include <cmath>
#include <cstdio>              // snprintf(svgFrameDiffTracks 渐变端点串)
#include <cstdlib>             // atof/atoi(svgAnimToFrameLayers fcc-fr/fcc-interp 解析)
#include <cstring>             // memcpy(svgMkFrameTrack keySplines)
#include <map>
#include <set>
#include <string>
#include <vector>

namespace editor {

namespace {
// (#3158项5) 播放用原始SMIL轨道副本+激活标志: 帧化转换时保存(物化后svgAnims
// 清空, legacy求值分支失效)。播放装载优先用本表连续求值 — 与看图模式共用
// ensureSvgAnimVectorDisplay 同一渲染代码, 精确还原动画数据语义(帧物化丢连续
// 语义: from→to首尾同角度→2帧同位置→永动不了; 稀疏keyTimes丢插值)。守卫签名
// =转换后未编辑基线栈签名, 防跨文档误用; 编辑后签名变→回退帧差异轨道。
std::vector<svganim::Track> s_playOrigTracks;
uint64_t s_playOrigSig = 0;
bool s_playOrigActive = false;   // 播放装载=原始轨道表(tick不按帧总时长模回, SMIL自轮询)
}   // namespace

// ============================================================================
// (#3054 S3) SVG SMIL/CSS 动画轨道 → 帧图层转换(导入时一次性物化) —
// "编辑SVG时, 自动创建帧图层, 子图层包含SVG所有矢量图和文本图层。一个帧图层
// 对应一个关键帧"(#3051 第3步):
//   a. 采样时刻 = 各有效轨道 keyTimes→绝对秒(begin+t*dur 单周期)并集+0, 去重;
//      ≥2 时刻才转换, 否则保持 legacy 轨道模式(动态求值显示)。
//   b. 逐时刻物化: svgAnimApplyToVectorData(编辑/看图唯一实现, 样式覆盖经
//      applyOverridesToStyle alpha 链除权乘算 + transform 锚点画布px域仿射 +
//      边线宽随缩放) — 求值输入 perCurve/base 与 ensureSvgAnimVectorDisplay
//      逐行同口径(含 srcXml 同源拆分对回溯), 每帧从原始基态求值(不叠加)。
//   c. 帧组: 帧0=原矢量层(就地物化 t_0, 层身份保持); 帧k≥1=深拷贝+新histId+
//      inheritId=帧k-1层histId(S1 继承链: 改继承子图层→未修改层跟随=关键帧联动
//      自动变化); frameDelay=时刻差(末帧=1/animFps 缺省)。文本/image/裁剪蒙版层
//      保持公共层(frame=-1)不动。
//   d~f. animMode 接管+帧0独显; svgAnims 清空(legacy 求值分支失效, S2 帧模式
//      时钟接管播放); svgSourceSig 按转换后新栈重算(未编辑基线: 保存 SVG 仍走
//      svgSourceRaw 字节级直出旁路, 未编辑往返原文自带 SMIL→重载再转换)。
// 失败(无矢量层/无有效时刻/无轨道命中曲线)→保留 legacy 轨道模式不转换。
// ============================================================================
bool svgAnimToFrameLayers(EditorContext& ctx) {
    if (ctx.svgSourceRaw.empty() || ctx.svgAnims.empty()) return false;
    // SVG 来源矢量曲线层(导入=单一矢量层; 保守取首个 svg 旁路层)
    int vIdx = -1;
    for (int i = 0; i < (int)ctx.layers.size() && vIdx < 0; i++) {
        Layer* l = ctx.layers[i].get();
        if (!l || !l->isCurveLayer || !l->isVectorLayer || l->frame >= 0) continue;
        for (const auto& st : l->curveStyles)
            if (st.svg) { vIdx = i; break; }
    }
    if (vIdx < 0) return false;
    Layer* base = ctx.layers[vIdx].get();

    // a. 采样时刻: 有效轨道 keys.keyTimes → 绝对秒, 并集排序去重(近重合合并,
    // 防零时长帧)+并入 0。
    // (#3063 F2b) 帧轨道(#3055 S4 合成)末键=纯 hold(t≈1, 值=前键值; linear
    // keyTimes 须首 0 末 1 的末段保持约束), 不代表新帧→排除该采样时刻;
    // 真 SMIL 末键值变化仍采样。trackSpan=贡献时刻轨道的 begin+dur 最大值
    // (F2c 末帧时长=总时长−末采样时刻)。
    std::vector<double> times{0.0};
    double trackSpan = 0.0;
    // (#3085 F11-问题2修法D) 帧边界优先读导出标记 fcc-fr(=paced 预折算**前**的
    // 原始帧时刻串)。折算后 keyTimes=[0,1,1] 的并集推断只剩两端 → 中间帧边界
    // 丢失(帧时长 0/dur)=等速往返丢帧; 标记缺失(旧文件/外部 SVG)走原 keyTimes
    // 并集推断。标记值=轨道归一化时刻(×dur+begin 绝对秒)。
    {
        std::vector<double> frTimes;
        for (const auto& tr : ctx.svgAnims) {
            if (tr.keys.empty() || tr.dur <= 0.f) continue;
            trackSpan = std::max(trackSpan, (double)tr.begin + (double)tr.dur);
            const std::string* srcs[2] = {&tr.rawXml, &tr.hostElem};
            for (const std::string* src : srcs) {
                if (src->empty()) continue;
                size_t p = src->find("fcc-fr=\"");
                if (p == std::string::npos) continue;
                size_t e2 = src->find('"', p + 8);
                if (e2 == std::string::npos) break;
                const std::string fr = src->substr(p + 8, e2 - (p + 8));
                size_t q = 0;
                while (q <= fr.size()) {
                    size_t sc = fr.find(';', q);
                    std::string tok = (sc == std::string::npos) ? fr.substr(q)
                                                                : fr.substr(q, sc - q);
                    if (!tok.empty())
                        frTimes.push_back((double)tr.begin +
                                          std::atof(tok.c_str()) * (double)tr.dur);
                    if (sc == std::string::npos) break;
                    q = sc + 1;
                }
                break;
            }
        }
        if (!frTimes.empty()) {
            times = std::move(frTimes);
            times.push_back(0.0);   // 帧序列恒含 t=0(下方排序去重合并)
        } else {
    for (const auto& tr : ctx.svgAnims) {
        if (tr.keys.empty() || tr.dur <= 0.f) continue;
        const double span = (double)tr.begin + (double)tr.dur;
        for (size_t ki = 0; ki < tr.keys.size(); ++ki) {
            const auto& k = tr.keys[ki];
            if (ki > 0 && ki + 1 == tr.keys.size() &&
                std::abs((double)k.t - 1.0) < 1e-6 &&
                k.value == tr.keys[ki - 1].value)
                continue;   // 纯 hold 尾键=末帧值保持, 非 distinct 帧
            times.push_back((double)tr.begin + (double)k.t * (double)tr.dur);
            trackSpan = std::max(trackSpan, span);
        }
    }
        }
    }
    std::sort(times.begin(), times.end());
    {
        std::vector<double> uni;
        for (double t : times) {
            if (!uni.empty() && t - uni.back() < 1e-4) continue;
            uni.push_back(t);
        }
        times = std::move(uni);
    }
    if (times.size() < 2) return false;   // 单一时刻无可分帧 → legacy 轨道模式

    // b. 求值结构(与 ensureSvgAnimVectorDisplay 同口径): vd序↔Layer曲线序映射
    // (layerVectorData skip 口径) + perCurve(targetCurves 命中; 未命中轨道不参与
    // 物化) + base op 系(srcXml 回溯最近 svg 且非空)
    std::vector<int> vdSrc;
    for (size_t ci = 0; ci < base->curveAnchors.size(); ci++) {
        bool open = (ci < base->curveOpen.size()) && (base->curveOpen[ci] != 0);
        if (base->curveAnchors[ci].size() < (open ? 2u : 3u)) continue;
        vdSrc.push_back((int)ci);
    }
    const size_t n = vdSrc.size();
    std::vector<std::vector<const svganim::Track*>> perCurve(n);
    std::vector<svganim::Base> baseArr(n);
    bool anyHit = false;
    for (size_t i = 0; i < n; i++) {
        const int lc = vdSrc[i];
        if (lc < 0 || lc >= (int)base->curveStyles.size()) continue;
        for (const auto& tr : ctx.svgAnims)
            if (std::find(tr.targetCurves.begin(), tr.targetCurves.end(), lc)
                != tr.targetCurves.end())
                perCurve[i].push_back(&tr);
        if (!perCurve[i].empty()) anyHit = true;
        std::string sx = base->curveStyles[lc].srcXml;
        if (sx.empty()) {
            for (int k = lc - 1; k >= 0; k--)
                if (base->curveStyles[k].svg && !base->curveStyles[k].srcXml.empty()) {
                    sx = base->curveStyles[k].srcXml; break;
                }
        }
        svganim::baseFromXml(sx, baseArr[i]);
    }
    if (!anyHit) return false;   // 无轨道命中本层曲线(无可物化值) → legacy

    // c. 帧组: 帧0=原矢量层; 帧k≥1 先从原始基态克隆(逐帧求值输入恒为原始态,
    // 与 legacy 显示链从当前层状态求值在导入时点同源)
    const int nF = (int)times.size();
    const float defDur = 1.f / (ctx.animFps > 0 ? (float)ctx.animFps : 12.f);
    // (#3063 F2c) 末帧时长: 采纳时刻轨道总时长−末采样时刻(S4 帧轨道
    // begin=0/dur=帧总时长 D → 精确还原末帧 frameDelay); 差值过小或无
    // 依据→1/animFps 缺省(legacy 语义)
    float lastDur = defDur;
    if (trackSpan - times[nF - 1] > 0.01) lastDur = (float)(trackSpan - times[nF - 1]);
    std::vector<Layer*> frameLayer(nF, nullptr);
    frameLayer[0] = base;
    base->frame = 0;
    base->isAnimationFrame = true;
    base->frameDelay = (float)(times[1] - times[0]);
    int pos = vIdx + 1;   // 帧1..n-1 顺序插在帧0上方(帧段连续, clip/文本层上移)
    for (int k = 1; k < nF; k++) {
        auto nl = base->clone();                        // 深拷贝+新histId(clone内置)
        nl->pixels.clear();
        nl->pixels.shrink_to_fit();                     // 矢量层无像素语义(与导入同口径)
        nl->frame = k;
        nl->isAnimationFrame = true;
        nl->frameDelay = (k + 1 < nF) ? (float)(times[k + 1] - times[k]) : lastDur;
        nl->name = ctx.ensureUniqueName(base->name + " F" + std::to_string(k), -1);
        ctx.layers.insert(ctx.layers.begin() + pos, std::move(nl));
        frameLayer[k] = ctx.layers[pos].get();
        pos++;
    }
    for (int k = 1; k < nF; k++)   // 继承链: 帧←k-1帧(快照对0=首sync初始化不拷贝)
        frameLayer[k]->inheritId = frameLayer[k - 1]->histId;

    // (#3085 F11-问题2) 帧级插值还原: 导入的 SVG 帧轨道此前不设置 frameInterp
    // (恒 0=离散 → "等速插值变成离散")。口径: 轨道原文 fcc-interp 标记优先(我们
    // 导出 paced 预折算 linear 后的等速标记), 缺失按 calcMode 推断(paced=3→4等速,
    // spline→3样条, discrete→0, linear→1), 取命中本层曲线轨道的最大档。
    {
        auto calcToInterp = [](int cm) {
            if (cm == 3) return 4;   // paced(内部求值等速)→等速
            if (cm == 2) return 3;   // spline→样条
            if (cm == 1) return 0;   // discrete→离散
            return 1;                // linear→线性
        };
        int interpMax = 0;
        for (const auto& tr : ctx.svgAnims) {
            if (tr.keys.empty()) continue;
            bool hit = false;
            for (size_t i = 0; i < n && !hit; i++)
                if (std::find(tr.targetCurves.begin(), tr.targetCurves.end(), vdSrc[i])
                    != tr.targetCurves.end()) hit = true;
            if (!hit) continue;
            int iv = -1;
            {
                const std::string* srcs[2] = {&tr.rawXml, &tr.hostElem};
                for (const std::string* src : srcs) {
                    if (!src->empty()) {
                        size_t p = src->find("fcc-interp=\"");
                        if (p != std::string::npos) {
                            size_t e2 = src->find('"', p + 12);
                            if (e2 != std::string::npos)
                                iv = std::atoi(src->substr(p + 12, e2 - (p + 12)).c_str());
                            break;
                        }
                    }
                }
            }
            if (iv < 0 || iv > 4) iv = calcToInterp(tr.keys[0].calcMode);
            interpMax = std::max(interpMax, iv);
        }
        for (int k = 0; k < nF; k++) frameLayer[k]->frameInterp = interpMax;
    }

    // b'. 逐时刻物化(每帧从自身原始基态求值 → 锚点/样式写回; 代码级断言:
    // 回读帧数据签名==求值签名, 写回映射零偏差)
    // (#3085 F11-问题2修法C) 帧物化=**路标值语义**: 求值强制 discrete(键值=帧值)。
    // 按轨道自身 calcMode 求值会在帧边界求出混合值(风主 t2.svg paced 轨在
    // t=0.1s 处=16.7% 混色≈原色 → "改色丢失"实测根因)。播放插值语义由
    // frameInterp 承担(求值器), 帧内存储值只取路标。副本轨道表(键 calcMode=1)。
    std::vector<svganim::Track> discTracks;
    {
        size_t need = 0;
        for (const auto& pc : perCurve) need += pc.size();
        discTracks.reserve(need);
    }
    std::vector<std::vector<const svganim::Track*>> perCurveD(n);
    for (size_t i = 0; i < n; i++) {
        for (const svganim::Track* tr : perCurve[i]) {
            discTracks.push_back(*tr);
            svganim::Track& dt = discTracks.back();
            for (auto& kk : dt.keys) kk.calcMode = 1;   // discrete=帧路标
            // (#3051 处理轮8) 新导出把等速折算成 linear+等价keyTimes(如[0,1,1]),
            // 帧边界(0.1667)落在段内 → 离散求值取到 keys[0](帧0值) = 帧k≥1 路
            // 标物化丢值(风主#15482 02:07: t2.svg新导出导入改色再丢)。物化副本
            // 按轨道自带 fcc-fr 帧边界标记(=折算前 keyTimes)还原键时刻: times[]
            // 与此同源解析(同 fr 值×dur), 离散求值精确命中帧路标键; 标记外的
            // 尾键(纯hold)恒 t=1 保 keyTimes 末值合法。
            {
                const std::string* srcs[2] = {&tr->rawXml, &tr->hostElem};
                for (const std::string* s : srcs) {
                    if (s->empty()) continue;
                    size_t p = s->find("fcc-fr=\"");
                    if (p == std::string::npos) continue;
                    size_t e = s->find('"', p + 8);
                    if (e == std::string::npos) continue;
                    const std::string v = s->substr(p + 8, e - (p + 8));
                    std::vector<float> fr;
                    size_t st = 0;
                    while (st <= v.size()) {
                        size_t sc = v.find(';', st);
                        std::string tk = v.substr(
                            st, (sc == std::string::npos ? v.size() : sc) - st);
                        if (!tk.empty()) fr.push_back((float)atof(tk.c_str()));
                        if (sc == std::string::npos) break;
                        st = sc + 1;
                    }
                    for (size_t ki = 0; ki < fr.size() && ki < dt.keys.size(); ki++)
                        if (fr[ki] >= 0.f && fr[ki] <= 1.f) dt.keys[ki].t = fr[ki];
                    if (!dt.keys.empty()) dt.keys.back().t = 1.f;
                    break;
                }
            }
            perCurveD[i].push_back(&dt);
        }
    }
    int verifyFail = 0;
    for (int k = 0; k < nF; k++) {
        Layer* l = frameLayer[k];
        VectorCurveData data;
        layerVectorData(*l, data);                      // 此刻各帧层=原始基态克隆
        svgAnimApplyToVectorData(perCurveD, baseArr, times[k], data,
                                 ctx.canvasW, ctx.canvasH, &vdSrc);
        const uint64_t want = vectorCurveDataSignature(data);
        for (size_t i = 0; i < data.anchors.size() && i < vdSrc.size(); i++)
            l->curveAnchors[vdSrc[i]] = data.anchors[i];
        for (size_t i = 0; i < data.styles.size() && i < vdSrc.size(); i++)
            l->curveStyles[vdSrc[i]] = data.styles[i];
        l->vectorSig = 0; l->vectorDispSig = 0; l->maskVecSig = 0;   // RT/mask 缓存失效
        l->markFullChange();
        VectorCurveData rd;                             // 回读断言(帧k画面==SMIL t_k)
        layerVectorData(*l, rd);
        if (rd.anchors.size() != data.anchors.size() ||
            vectorCurveDataSignature(rd) != want)
            verifyFail++;
    }

    // d. 动画模式接管: 帧段连续化(幂等)+帧0独显+当前帧0+选帧0组顶
    ctx.animMode = true;
    ctx.svgAnimFrames = true;
    ctx.renumberFrames();
    ctx.animFrameCur = 0;
    ctx.setDisplayFrameExclusive(0);
    ctx.activeLayerIdx = vIdx;                          // 帧0组顶(单层组=原矢量层)
    ctx.multiSelectIndices.clear();
    ctx.sanitizeSelection();
    // e. 轨道已物化: 清空轨道表(渲染链 11472 legacy 分支自然失效; SVG动画面板隐藏)。
    // (#3158项5) 保存原始轨道副本供播放连续求值(守卫签名=转换后基线, 见s_playOrigTracks)
    s_playOrigTracks = ctx.svgAnims;
    ctx.svgAnims.clear();
    ctx.svgAnimsSig = svganim::tracksSignature(ctx.svgAnims);
    ctx.svgAnimTime = 0;
    ctx.svgAnimPlaying = false;
    ctx.svgAnimSel = -1;
    // f. 转换后新栈 = 未编辑基线(svgSourceRaw 字节级直出旁路保持)
    ctx.svgSourceSig = svgStackSignature(ctx);
    s_playOrigSig = ctx.svgSourceSig;
    ctx.compositeDirty = true;
    ctx.markSceneDirtyFull();
    notifyLayersChanged();
    g_viewer.needsUpdate = true;
    dbgPrint("[editor] (#3054 S3) SVG动画→帧图层: 层\"%s\" 帧数=%d 时刻数=%zu "
             "帧时长=%.3fs~%.3fs %s\n",
             base->name.c_str(), nF, times.size(),
             (float)(times[1] - times[0]), frameLayer[nF - 1]->frameDelay,
             verifyFail ? "物化校验FAIL(回读签名≠求值签名)" : "物化校验PASS");
    return true;
}
// ============================================================================
// (#3042 S3) 动画编辑导出(曲线未编辑=栈签名一致, 轨道被编辑) — svgSourceRaw
// 原位重生成: 编辑轨道 ①有目标曲线(srcXml⊂源文)→删旧原文+注入目标元素子级
// (嵌入形式; href 缺省=父元素, 多目标组动画=</svg>前 href 引用一次) ②无目标
// 但 rawXml 命中→原位替换(保文档位置) ③兜底→</svg>前注入 ④CSS 轨道→尽力
// 从 <style> 剥离原 @keyframes 块(花括号配平; 剥离后元素 animation 属性引用
// 不存在的名字=惰性无害)+SMIL 注入同①③。未编辑轨道零触碰(原文保真)。
// ============================================================================
std::string svgAnimRegenInSource(const EditorContext& ctx) {
    std::string src = ctx.svgSourceRaw;
    if (src.empty()) return src;
    const Layer* vl = nullptr;   // 轨道曲线宿主(SVG来源矢量层)
    for (auto& lay : ctx.layers) {
        if (!lay || !lay->isVectorLayer || lay->curveStyles.empty()) continue;
        bool anySvg = false;
        for (auto& st : lay->curveStyles) if (st.svg) { anySvg = true; break; }
        if (anySvg) { vl = lay.get(); break; }
    }
    // 合成串去 href(嵌入子级形式: 目标=父元素, href 反而重定向)
    auto synthNoHref = [](const svganim::Track& tr) {
        std::string s = svganim::synthSmilElement(tr);
        if (!tr.targetId.empty()) {
            std::string h = " href=\"#" + tr.targetId + "\"";
            size_t p = s.find(h);
            if (p != std::string::npos) s.erase(p, h.size());
        }
        return s;
    };
    // ④ 剥离 <style> 的 @keyframes <name> {…}(花括号配平, 容忍未命中)
    auto stripKeyframes = [&src](const std::string& name) {
        if (name.empty()) return;
        size_t pos = 0;
        while ((pos = src.find("@keyframes", pos)) != std::string::npos) {
            size_t q = pos + 10;
            while (q < src.size() && (src[q] == ' ' || src[q] == '\t' || src[q] == '\n' || src[q] == '\r')) q++;
            if (src.compare(q, name.size(), name) != 0) { pos = q; continue; }
            size_t br = src.find('{', q);
            if (br == std::string::npos) return;
            int depth = 0;
            size_t e = br;
            for (; e < src.size(); e++) {
                if (src[e] == '{') depth++;
                else if (src[e] == '}') { depth--; if (!depth) break; }
            }
            if (e >= src.size()) return;
            src.erase(pos, e - pos + 1);   // 剥离后元素 animation 引用惰性化
        }
    };
    std::vector<std::string> tail;   // ③兜底/组动画 href 引用(</svg>前)
    for (const auto& tr : ctx.svgAnims) {
        if (!tr.edited || tr.keys.empty()) continue;   // 未编辑=原文保真
        std::string synth = svganim::synthSmilElement(tr);
        if (synth.empty()) continue;
        if (tr.isCss) stripKeyframes(tr.cssName);      // ④ CSS: 剥 @keyframes
        // ① 目标曲线(新目标): 删旧原文 + 嵌入注入
        if (vl && !tr.targetCurves.empty()) {
            int ci = tr.targetCurves[0];
            if (ci >= 0 && ci < (int)vl->curveStyles.size() &&
                !vl->curveStyles[ci].srcXml.empty()) {
                if (!tr.rawXml.empty() && !tr.isCss) {   // 旧原文删除(位置已失效)
                    size_t old = src.find(tr.rawXml);
                    if (old != std::string::npos) src.erase(old, tr.rawXml.size());
                }
                const std::string& sx = vl->curveStyles[ci].srcXml;
                size_t p = src.find(sx);
                if (p != std::string::npos) {
                    size_t gt = src.find('>', p);
                    if (gt != std::string::npos) {
                        std::string el = (tr.targetCurves.size() > 1)
                                             ? synth : synthNoHref(tr);   // 组动画保href
                        if (gt > 0 && src[gt - 1] == '/') {   // 自闭合 → 展开容器
                            size_t t0 = p + 1, te = t0;
                            while (te < src.size() && src[te] != ' ' && src[te] != '\t' &&
                                   src[te] != '\r' && src[te] != '\n' && src[te] != '/')
                                te++;
                            std::string tag = src.substr(t0, te - t0);
                            src.replace(gt - 1, 2, ">\n    " + el + "\n  </" + tag + ">");
                        } else {                             // 已是容器 → 头插
                            src.insert(gt + 1, "\n    " + el);
                        }
                        continue;   // 已放置
                    }
                }
            }
        }
        // ② 无目标但原文命中 → 原位替换(文档位置保真, href 自带重定向)
        if (!tr.rawXml.empty() && !tr.isCss) {
            size_t p = src.find(tr.rawXml);
            if (p != std::string::npos) {
                src.replace(p, tr.rawXml.size(), synth);
                continue;
            }
        }
        // ③ 兜底: </svg> 前(href 引用; 无 href=惰性轨道, 数据保真待重选目标)
        tail.push_back(synth);
    }
    if (!tail.empty()) {
        size_t e = src.rfind("</svg>");
        if (e == std::string::npos) {   // 无标准闭合: 追加在文末
            for (auto& s : tail) src += "\n" + s;
        } else {
            std::string ins;
            for (auto& s : tail) ins += "  " + s + "\n";
            src.insert(e, ins);
        }
    }
    return src;
}

// ════════════════════ S4 (#3055): 帧差异 → SMIL 合成 ════════════════════
// 帧图层动画保存 SVG: 逐素材(继承链追踪)对比各帧物化数据, 帧间差异合成
// SMIL 轨道注入宿主帧层(首个可见帧)元素子级; 非宿主帧层不重复发射 body
// (几何/样式只进轨道 values)。文本/图像层只做 opacity/translate 轨道,
// 其余属性差异只取宿主帧值(兼容口径)。

namespace {
// 素材键: 沿继承链(inheritId)上行, 上游失联(被删)返回该 inheritId, 链头
// 返回其 histId; 同键=跨帧同一逻辑素材(编辑/删层后仍可追踪)。
// (#3085 F11 统一链) ctx 参数化: 编辑真实上下文与看图轻量构造上下文共用。
static uint32_t svgMaterialKeyOf(Layer* l, EditorContext& ctx) {
    Layer* cur = l;
    for (int guard = 0; cur && guard < 4096; ++guard) {   // 环保护
        if (cur->inheritId == 0) return cur->histId;
        Layer* p = ctx.findLayerByHistId(cur->inheritId);
        if (!p) return cur->inheritId;
        cur = p;
    }
    return cur ? cur->histId : 0;
}

// d 串命令字母序列(几何轨道同构判定: 段数/命令须逐帧一致)
static std::string svgFrameCmdSeq(const std::string& d) {
    std::string s;
    for (char c : d)
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) s += c;
    return s;
}

// 帧 k 锚点相对宿主帧锚点的 2x3 仿射最小二乘(像素域): pk ≈ M·p0,
// x' = m0·x + m1·y + m2, y' = m3·x + m4·y + m5。返回均方根残差(px),
// 点数<3 或法方程退化返回极大值(仿射不成立)。
static double svgSolveAffine(const std::vector<Layer::CurvePt>& a0,
                              const std::vector<Layer::CurvePt>& ak,
                              float cw, float ch, float m[6]) {
    m[0] = 1.f; m[1] = 0.f; m[2] = 0.f;
    m[3] = 0.f; m[4] = 1.f; m[5] = 0.f;
    size_t n = std::min(a0.size(), ak.size());
    if (n < 3) return 1e30;
    double S[6] = { 0, 0, 0, 0, 0, 0 };               // xx xy yy x y n
    double bx[3] = { 0, 0, 0 }, by[3] = { 0, 0, 0 };  // 两右端(x'/y')
    for (size_t i = 0; i < n; ++i) {
        double x = (double)a0[i].x * cw, y = (double)a0[i].y * ch;
        double xk = (double)ak[i].x * cw, yk = (double)ak[i].y * ch;
        S[0] += x * x; S[1] += x * y; S[2] += y * y; S[3] += x; S[4] += y;
        bx[0] += x * xk; bx[1] += y * xk; bx[2] += xk;
        by[0] += x * yk; by[1] += y * yk; by[2] += yk;
    }
    double A[3][5] = {   // 增广矩阵(x'/y' 右端并列, 高斯消元一次解两组)
        { S[0], S[1], S[3], bx[0], by[0] },
        { S[1], S[2], S[4], bx[1], by[1] },
        { S[3], S[4], (double)n, bx[2], by[2] },
    };
    for (int col = 0; col < 3; ++col) {
        int piv = col;
        for (int r = col + 1; r < 3; ++r)
            if (std::abs(A[r][col]) > std::abs(A[piv][col])) piv = r;
        if (std::abs(A[piv][col]) < 1e-12) return 1e30;   // 共线/退化
        if (piv != col) for (int c = 0; c < 5; ++c) std::swap(A[piv][c], A[col][c]);
        for (int r = 0; r < 3; ++r) {
            if (r == col) continue;
            double f = A[r][col] / A[col][col];
            for (int c = col; c < 5; ++c) A[r][c] -= f * A[col][c];
        }
    }
    double a = A[0][3] / A[0][0], b = A[1][3] / A[1][1], c = A[2][3] / A[2][2];
    double d = A[0][4] / A[0][0], e = A[1][4] / A[1][1], f = A[2][4] / A[2][2];
    m[0] = (float)a; m[1] = (float)b; m[2] = (float)c;
    m[3] = (float)d; m[4] = (float)e; m[5] = (float)f;
    double r2 = 0;
    for (size_t i = 0; i < n; ++i) {
        double x = (double)a0[i].x * cw, y = (double)a0[i].y * ch;
        double dx = a * x + b * y + c - (double)ak[i].x * cw;
        double dy = d * x + e * y + f - (double)ak[i].y * ch;
        r2 += dx * dx + dy * dy;
    }
    return std::sqrt(r2 / (double)n);
}

// (#3318) 帧差分锚点域变换: p'=XfHost⁻¹(XfK(p)), Xf=绕层中心C的 R·S
// (与buildCanvasLayerShowMVP整层口径同数学: 先S后R)。帧k最终显示=
// quad(宿主层变换)∘物化锚点(宿主帧原锚点×轨道) → 差分锚点须落宿主显示域
// =素材k变换×宿主变换逆(期望显示ak×Xf_k的逆推)。素材/宿主任一恒等时对应
// 环节跳过; 全恒等返回原引用(零拷贝)。
static const std::vector<Layer::CurvePt>& svgFrameDiffXfAnchors(
    const Layer& kl, const Layer& host, const std::vector<Layer::CurvePt>& a,
    float cw, float ch, std::vector<Layer::CurvePt>& scratch) {
    const auto hasXf = [](const Layer& l) {
        return std::abs(l.rotation) > 1e-4f ||
               std::abs(l.scaleX - 1.f) > 1e-4f ||
               std::abs(l.scaleY - 1.f) > 1e-4f;
    };
    const bool kXf = hasXf(kl), hXf = hasXf(host);
    if (!kXf && !hXf) return a;
    const float krad = (float)(kl.rotation * 3.14159265358979323846 / 180.0);
    const float krc = std::cos(krad), krs = std::sin(krad);
    const float ksx = std::max(kl.scaleX, 1e-3f), ksy = std::max(kl.scaleY, 1e-3f);
    const float kcx = kl.effOffX() + kl.w * 0.5f;
    const float kcy = kl.effOffY() + kl.h * 0.5f;
    const float hrad = (float)(host.rotation * 3.14159265358979323846 / 180.0);
    const float hrc = std::cos(hrad), hrs = std::sin(hrad);
    const float hsxInv = 1.f / std::max(host.scaleX, 1e-3f);
    const float hsyInv = 1.f / std::max(host.scaleY, 1e-3f);
    const float hcx = host.effOffX() + host.w * 0.5f;
    const float hcy = host.effOffY() + host.h * 0.5f;
    scratch.clear();
    scratch.reserve(a.size());
    for (const auto& p : a) {
        float px = p.x * cw, py = p.y * ch;
        if (kXf) {   // Xf_k: C_k+R_k·S_k·(p-C_k)
            const float dx = (px - kcx) * ksx, dy = (py - kcy) * ksy;
            px = krc * dx - krs * dy + kcx;
            py = krs * dx + krc * dy + kcy;
        }
        if (hXf) {   // Xf_host⁻¹: C_h+S⁻¹·R⁻¹·(q-C_h)
            const float dx = px - hcx, dy = py - hcy;
            const float rx = hrc * dx + hrs * dy;
            const float ry = -hrs * dx + hrc * dy;
            px = rx * hsxInv + hcx;
            py = ry * hsyInv + hcy;
        }
        scratch.push_back({px / cw, py / ch, p.pressure});
    }
    return scratch;
}

// (#3067 F5) 帧级插值(Layer.frameInterp枚举)→SMIL calcMode(svganim::Key):
// 0=离散→discrete(1) 1=线性→linear(0) 2=淡入→linear(0)(fcc扩展, 导出口径=
// 线性) 3=样条→spline(2, 带每段keySplines) 4=等速→paced(3)
static int frameInterpToCalcMode(int interp) {
    switch (interp) {
        case 0: return 1;
        case 3: return 2;
        case 4: return 3;
        default: return 0;
    }
}

// (#3067 F5) 帧轨道样式(素材级): 帧级插值/样条/循环/叠加聚合 — 插值取组内
// 帧层最大, 其余取首帧层(帧组同步值, 不一致取首帧层口径)
struct FrameTrackStyle {
    int calcMode = 0;            // SMIL calcMode(0线性 1离散 2样条 3等速)
    std::vector<float> spl;      // keySplines flat 4N(仅calcMode==2; 段k=帧k→k+1,
                                 // 缺帧段值恒等=任意缓动同值)
    int repeat = -1;             // repeatCount(-1=indefinite, 帧组首帧层)
    bool addValue = false;       // 帧级叠加(SMIL additive=sum, 仅值轨)
};

// 帧差异轨道构造: 逐帧 Key(t=T_k/D, value=v_k)+hold 末值(t=1; linear 轨道
// keyTimes 须首 0 末 1, 末段=末帧值保持)。离散属性(display)calcMode=discrete。
// (#3067 F5) st=素材帧轨道样式(calcMode/每段keySplines/循环次数/帧级叠加);
// additive=几何叠加语义(animateTransform 相对基变换, 与帧级叠加OR合成);
// targetCurves=曲线轨道的宿主层曲线序(空=非曲线轨道)。display/d/渐变虚轨
// (fill-g*)不受帧级叠加影响(显隐/路径/无Base基值无求和语义)。
static void svgMkFrameTrack(std::vector<svganim::Track>& out, const char* attr,
                            double D, const std::vector<double>& Tk,
                            std::vector<std::string> vals, const FrameTrackStyle& st,
                            bool additive, std::vector<int> targetCurves) {
    if (D < 1e-6 || vals.empty()) return;
    svganim::Track tr;
    tr.attribute = attr;
    tr.dur = (float)D;
    tr.repeatCount = st.repeat;            // (#3067 F5) 帧组循环(默认-1=现状无限)
    tr.edited = true;
    // 帧级叠加仅作用于可求和值轨(Base有基值, 求值器/浏览器SMIL同口径)
    bool sumOk = attr == std::string("fill") || attr == std::string("stroke") ||
                 attr == std::string("fill-opacity") || attr == std::string("stroke-opacity") ||
                 attr == std::string("opacity") || attr == std::string("stroke-width");
    tr.additive = (additive || (st.addValue && sumOk)) ? 1 : 0;
    tr.targetCurves = std::move(targetCurves);
    const size_t nseg = st.spl.size() / 4;   // 样条段表(段k=帧k→k+1)
    for (size_t k = 0; k < vals.size(); ++k) {
        svganim::Key ky;
        ky.t = (float)(Tk[k] / D);
        ky.value = std::move(vals[k]);
        ky.calcMode = st.calcMode;
        if (st.calcMode == 2 && k < nseg)
            memcpy(ky.spline, &st.spl[k * 4], sizeof ky.spline);
        tr.keys.push_back(ky);
    }
    svganim::Key hold;
    hold.t = 1.f;
    hold.value = tr.keys.back().value;
    hold.calcMode = st.calcMode;
    tr.keys.push_back(hold);
    out.push_back(std::move(tr));
}
}  // namespace

// 帧差异 SMIL 合成主入口: 素材分组(继承链 materialKey)→逐素材逐属性轨道。
// frameHosts=各素材宿主层(首个可见帧层, 唯一 body 发射者); hostAnimChild=
// 文本/图像素材宿主层的轨道子级串(注入其 <g>/<image>); 返回曲线素材轨道
// (含 targetCurves, 由 animChildrenFor 嵌入宿主层 <path> 子级)。
// perHostTracks(#3063 F2 可选)=曲线素材轨道按宿主层分表副本(播放装载态
// 按宿主层求值, 避免跨宿主 targetCurves 序号误碰); nullptr=仅导出用。
std::vector<svganim::Track> svgFrameDiffTracks(
    EditorContext& ctx,
    std::set<Layer*>& frameHosts, std::map<Layer*, std::string>& hostAnimChild,
    std::map<Layer*, std::vector<svganim::Track>>* perHostTracks) {
    std::vector<svganim::Track> tracks;
    int N = (int)ctx.animFrameCount();
    if (N < 2) return tracks;                        // 单帧/无帧组=无动画
    const float cw = (float)ctx.canvasW, ch = (float)ctx.canvasH;
    auto durations = ctx.animFrameDurations();       // 各帧时长(秒)
    std::vector<double> Tk(N + 1, 0.0);              // 帧时刻=前 k 帧累计
    for (int k = 0; k < N; ++k)
        Tk[k + 1] = Tk[k] + (k < (int)durations.size() ? (double)durations[k]
                                                       : 1.0 / ctx.animFps);
    const double D = Tk[N];                          // 总时长
    if (D < 1e-6) return tracks;

    // 素材帧序列: materialKey 分组, 帧号→层(栈序首见)
    struct FrameMat {
        std::vector<Layer*> frames;                  // [k]=帧 k 层(空=缺失)
        int host = -1;                               // 宿主=首个可见帧
        int interp = 0;                              // (#3065 F4) 组内帧层插值(取最大,
                                                   // 装载判定同口径); 0=none→轨道 discrete
        int rep = -1;                                // (#3067 F5) 循环次数(帧组同步值,
                                                   // 不一致取首帧层)
        int addv = 0;                                // (#3067 F5) 叠加(同首帧层口径)
        std::vector<float> spl;                      // (#3067 F5) 每帧层keySplines flat 4N
    };
    std::map<uint32_t, FrameMat> mats;
    for (auto& l : ctx.layers) {
        if (!l || l->frame < 0) continue;
        int fk = std::min(l->frame, N - 1);
        uint32_t key = svgMaterialKeyOf(l.get(), ctx);
        if (!key) continue;
        auto& m = mats[key];
        if (m.frames.empty()) {
            m.frames.assign(N, nullptr);
            // (#3067 F5) 循环/叠加: 首帧层(素材首遇层)口径; 段表默认线性{0,0,1,1}
            m.rep = l->frameRepeat < 0 ? -1 : l->frameRepeat;
            m.addv = l->frameAdditive ? 1 : 0;
            m.spl.assign(4 * N, 0.f);
            for (int i = 2; i < 4 * N; i += 4) { m.spl[i] = 1.f; m.spl[i + 1] = 1.f; }
        }
        if (!m.frames[fk]) {
            m.frames[fk] = l.get();
            // (#3067 F5) 段k=帧k层keySplines(控制帧k→k+1缓动; 缺帧段值恒等
            // →任意缓动同值, 保持默认线性即可)
            memcpy(&m.spl[4 * fk], l->frameSpline, 4 * sizeof(float));
        }
        m.interp = std::max(m.interp, l->frameInterp);
    }
    auto layerVisible = [](Layer* l) { return l && l->visible && l->opacity > 0.f; };

    for (auto& kv : mats) {
        auto& m = kv.second;
        for (int k = 0; k < N; ++k)
            if (layerVisible(m.frames[k])) { m.host = k; break; }
        if (m.host < 0) continue;                    // 全帧隐藏=不导出
        Layer* hb = m.frames[m.host];                // 宿主层(基准帧状态)
        frameHosts.insert(hb);

        // 素材显隐: 帧 k 缺失/隐藏→none(有缺失才生成 display 轨道)
        std::vector<std::string> dv(N, "inline");
        bool anyHidden = false;
        for (int k = 0; k < N; ++k)
            if (!layerVisible(m.frames[k])) { dv[k] = "none"; anyHidden = true; }
        const size_t trBase = tracks.size();   // 素材轨道起点(F2a 恒值兜底用)
        // (#3067 F5) 素材帧轨道样式: 帧级插值(取最大)→calcMode(+样条段曲线),
        // 循环/叠加=帧组首帧层; display轨道恒离散且不受帧级叠加(显隐无求和语义)
        FrameTrackStyle st;
        st.calcMode = frameInterpToCalcMode(m.interp);
        if (st.calcMode == 2) st.spl = m.spl;
        st.repeat = m.rep;
        st.addValue = (m.addv != 0);
        FrameTrackStyle dst = st;
        dst.calcMode = 1;
        dst.addValue = false;

        if (hb->isCurveLayer && !hb->curveAnchors.empty()) {
            // ── 曲线素材: 逐曲线(宿主层曲线序为轴)属性+几何轨道 ──
            const int nc = (int)hb->curveAnchors.size();
            for (int ci = 0; ci < nc; ++ci) {
                if (hb->curveAnchors[ci].size() < 2) continue;
                // (#3318) 挖孔曲线撤销帧差异跳过: 反相挖孔(独立erase曲线)需
                // geo/transform轨道跟随帧动画+层变换(风主#16251"反相挖洞矢量图
                // 线框没有跟随主体变换")。渲染链物化锚点→erase用锚点=精确跟随;
                // 导出侧挖孔并入父path(evenodd), 挖孔独立轨道悬空不发射(9277
                // animChildrenFor按父ci注入), 父d轨不含挖孔子路径=导出口径不变。
                const auto& st0 = hb->curveStyles[ci];
                const bool open0 = ci < (int)hb->curveOpen.size() && hb->curveOpen[ci];
                auto frameLayer = [&](int k) -> Layer* {
                    Layer* lk = m.frames[k];
                    return (lk && lk->isCurveLayer && ci < (int)lk->curveStyles.size()
                            && ci < (int)lk->curveAnchors.size()) ? lk : nullptr;
                };
                // 纯色填充口径(与静态发射一致): gradFill 且 gc1==gc2
                auto solidFillOf = [](const Layer::VectorStyle& st) {
                    return st.gradFill && st.gc1[0] == st.gc2[0] && st.gc1[1] == st.gc2[1]
                        && st.gc1[2] == st.gc2[2];
                };
                // 逐帧属性值序列(缺失/无效帧沿用最近有效值, 基准=宿主帧)
                auto collectVals = [&](auto&& valOf, const std::string& hostVal) {
                    std::vector<std::string> vals(N);
                    std::string prev = hostVal;
                    for (int k = 0; k < N; ++k) {
                        if (k == m.host) { vals[k] = hostVal; prev = hostVal; continue; }
                        vals[k] = prev;
                        Layer* lk = frameLayer(k);
                        if (!lk) continue;
                        std::string v = valOf(*lk);
                        if (!v.empty()) { vals[k] = v; prev = v; }
                    }
                    return vals;
                };
                auto anyDiff = [&](const std::vector<std::string>& vals, int host) {
                    for (int k = 0; k < (int)vals.size(); ++k)
                        if (k != host && vals[k] != vals[host]) return true;
                    return false;
                };

                // (#3065 F4) 填充轨道: 纯色素材(组内全帧 gc1==gc2)=fill 单值轨(现状);
                // 渐变素材(组内任一帧 gc1≠gc2)=fill-g1/fill-g2 双轨+fill-gpos 端点轨
                // ——逐端插值=装载渐变(与看图帧插值对齐)+导出 stop 轨道; 混合帧
                // (纯↔渐)统一双轨(纯色帧=双端同值退化)。
                if (!open0 && st0.gradFill) {
                    bool anyGrad = !solidFillOf(st0);   // 组内渐变判定(宿主或任一帧)
                    for (int k = 0; k < N && !anyGrad; ++k) {
                        Layer* lk = frameLayer(k);
                        if (lk && !solidFillOf(lk->curveStyles[ci])) anyGrad = true;
                    }
                    if (anyGrad) {
                        auto vg1 = collectVals([&](Layer& lk) -> std::string {
                            const auto& st = lk.curveStyles[ci];
                            return st.gradFill ? svgHex(st.gc1) : std::string();
                        }, svgHex(st0.gc1));
                        auto vg2 = collectVals([&](Layer& lk) -> std::string {
                            const auto& st = lk.curveStyles[ci];
                            return st.gradFill ? svgHex(st.gc2) : std::string();
                        }, svgHex(st0.gc2));
                        if (anyDiff(vg1, m.host) || anyDiff(vg2, m.host)) {
                            svgMkFrameTrack(tracks, "fill-g1", D, Tk, std::move(vg1),
                                            st, false, { ci });
                            svgMkFrameTrack(tracks, "fill-g2", D, Tk, std::move(vg2),
                                            st, false, { ci });
                        }
                        const std::string hfo = svgNum(st0.gc1[3] / 255.f);
                        auto vfo = collectVals([&](Layer& lk) -> std::string {
                            const auto& st = lk.curveStyles[ci];
                            return st.gradFill ? svgNum(st.gc1[3] / 255.f) : std::string();
                        }, hfo);
                        if (anyDiff(vfo, m.host))
                            svgMkFrameTrack(tracks, "fill-opacity", D, Tk, std::move(vfo),
                                            st, false, { ci });
                        // 渐变端点(帧间 gpos 差; 纯色帧沿用最近有效值, 渲染无 gpos 语义)
                        auto gposOf = [](const Layer::VectorStyle& st) -> std::string {
                            char b[64];
                            snprintf(b, sizeof b, "%.4g,%.4g,%.4g,%.4g",
                                     st.gx1, st.gy1, st.gx2, st.gy2);
                            return b;
                        };
                        auto vgp = collectVals([&](Layer& lk) -> std::string {
                            const auto& st = lk.curveStyles[ci];
                            return st.gradFill ? gposOf(st) : std::string();
                        }, gposOf(st0));
                        if (anyDiff(vgp, m.host))
                            svgMkFrameTrack(tracks, "fill-gpos", D, Tk, std::move(vgp),
                                            st, false, { ci });
                    } else {
                        const std::string hf = svgHex(st0.gc1);
                        auto vf = collectVals([&](Layer& lk) -> std::string {
                            const auto& st = lk.curveStyles[ci];
                            return solidFillOf(st) ? svgHex(st.gc1) : std::string();
                        }, hf);
                        if (anyDiff(vf, m.host))
                            svgMkFrameTrack(tracks, "fill", D, Tk, std::move(vf),
                                            st, false, { ci });
                        const std::string hfo = svgNum(st0.gc1[3] / 255.f);
                        auto vfo = collectVals([&](Layer& lk) -> std::string {
                            const auto& st = lk.curveStyles[ci];
                            return solidFillOf(st) ? svgNum(st.gc1[3] / 255.f) : std::string();
                        }, hfo);
                        if (anyDiff(vfo, m.host))
                            svgMkFrameTrack(tracks, "fill-opacity", D, Tk, std::move(vfo),
                                            st, false, { ci });
                    }
                }
                // stroke 纯色(渐变描边素材=兼容口径只取宿主帧)
                if (st0.snstops <= 0) {
                    const std::string hs = svgHex(st0.color);
                    auto vst = collectVals([&](Layer& lk) -> std::string {
                        const auto& st = lk.curveStyles[ci];
                        return st.snstops > 0 ? std::string() : svgHex(st.color);
                    }, hs);
                    if (anyDiff(vst, m.host))
                        svgMkFrameTrack(tracks, "stroke", D, Tk, std::move(vst), st, false, { ci });
                }
                // stroke-opacity / stroke-width(与描边渐变兼容)
                {
                    const std::string ho = svgNum(st0.opacity);
                    auto vo = collectVals([&](Layer& lk) -> std::string {
                        return svgNum(lk.curveStyles[ci].opacity);
                    }, ho);
                    if (anyDiff(vo, m.host))
                        svgMkFrameTrack(tracks, "stroke-opacity", D, Tk, std::move(vo), st, false, { ci });
                    const std::string hw = svgNum(st0.size);
                    auto vw = collectVals([&](Layer& lk) -> std::string {
                        return svgNum(lk.curveStyles[ci].size);
                    }, hw);
                    if (anyDiff(vw, m.host))
                        svgMkFrameTrack(tracks, "stroke-width", D, Tk, std::move(vw), st, false, { ci });
                }

                // 锚点几何: 优先仿射(残差<0.5px)→animateTransform(纯平移/缩放/
                // 旋转单轨道优先, 复合=translate→rotate→scale 三条 additive);
                // 仿射不成立且各帧 d 串命令同构→animate d 轨道; 再失败跳过。
                const auto& a0 = hb->curveAnchors[ci];
                const bool rect0 = ci < (int)hb->curveIsRect.size() && hb->curveIsRect[ci];
                std::string dHost;
                svgPathBody(dHost, a0, cw, ch, !open0, rect0);
                const std::string seq0 = svgFrameCmdSeq(dHost);
                std::vector<float> aff(6 * N, 0.f);
                std::vector<std::string> dvals(N);
                // (#16257) d轨geoKeys源: 每帧锚点flat表(画布px域, 单子路径) —
                // 直接物化免d串往返解析; key序与dvals/keys严格对齐(host/缺失/
                // 正常帧三路全push, lerp点数帧间不一致时evalTrackGeo安全取段首)
                std::vector<std::vector<std::vector<float>>> geoFrames;
                bool affOk = true, dOk = true;
                {
                    float cur[6] = { 1.f, 0.f, 0.f, 0.f, 1.f, 0.f };
                    std::string dprev = dHost;
                    auto pushGeo = [&](const std::vector<Layer::CurvePt>& pts) {
                        std::vector<float> flat;
                        flat.reserve(pts.size() * 2);
                        for (const auto& p : pts) {
                            flat.push_back(p.x * cw);
                            flat.push_back(p.y * ch);
                        }
                        geoFrames.push_back({std::move(flat)});
                    };
                    for (int k = 0; k < N; ++k) {
                        if (k == m.host) {
                            dvals[k] = dHost;
                            pushGeo(a0);
                            continue;
                        }
                        Layer* lk = frameLayer(k);
                        if (!lk) {   // 缺失帧: 沿用最近几何(display=none 遮蔽)
                            for (int i = 0; i < 6; ++i) aff[k * 6 + i] = cur[i];
                            dvals[k] = dprev;
                            geoFrames.push_back(geoFrames.empty()
                                ? std::vector<std::vector<float>>{}
                                : geoFrames.back());
                            continue;
                        }
                        // (#3318) 帧k差分锚点=素材k变换×宿主变换逆(宿主显示域,
                        // 期望显示ak×Xf_k由quad(宿主Xf)∘物化锚点还原) — 素材帧
                        // 层变换进入帧差异轨道(旧版差分源=原始锚点=素材层变换
                        // 丢失根因, 挖孔/正相同口径统一跟随)
                        std::vector<Layer::CurvePt> akXfBuf;
                        const std::vector<Layer::CurvePt>& ak =
                            svgFrameDiffXfAnchors(*lk, *hb, lk->curveAnchors[ci],
                                                  cw, ch, akXfBuf);
                        if (affOk) {
                            float mk[6];
                            if (svgSolveAffine(a0, ak, cw, ch, mk) < 0.5) {
                                for (int i = 0; i < 6; ++i) { aff[k * 6 + i] = mk[i]; cur[i] = mk[i]; }
                            } else affOk = false;
                        }
                        if (dOk) {
                            const bool rectk = ci < (int)lk->curveIsRect.size() && lk->curveIsRect[ci];
                            const bool openk = ci < (int)lk->curveOpen.size() && lk->curveOpen[ci];
                            if (rectk == rect0 && openk == open0) {
                                std::string d;
                                svgPathBody(d, ak, cw, ch, !openk, rectk);
                                if (svgFrameCmdSeq(d) == seq0) {
                                    dvals[k] = d; dprev = d;
                                    pushGeo(ak);   // (#16257) dOk成功帧锚点表入geoFrames
                                }
                                else dOk = false;
                            } else dOk = false;
                        }
                        if (!affOk && !dOk) break;
                    }
                    for (int i = 0; i < 6; ++i) aff[m.host * 6 + i] = (i == 0 || i == 4) ? 1.f : 0.f;
                }
                auto nearEq = [](float v, float r) { return std::abs(v - r) < 1e-3f; };
                if (affOk) {
                    bool anyXform = false;
                    for (int k = 0; k < N && !anyXform; ++k) {
                        const float* mk = &aff[k * 6];
                        anyXform = !(nearEq(mk[0], 1.f) && nearEq(mk[1], 0.f) && nearEq(mk[2], 0.f)
                                     && nearEq(mk[3], 0.f) && nearEq(mk[4], 1.f) && nearEq(mk[5], 0.f));
                    }
                    if (anyXform) {
                        bool allTrans = true, allRot = true, allUni = true;
                        for (int k = 0; k < N; ++k) {
                            const float* mk = &aff[k * 6];
                            allTrans &= nearEq(mk[0], 1.f) && nearEq(mk[1], 0.f) && nearEq(mk[3], 0.f)
                                        && nearEq(mk[4], 1.f);
                            allRot &= nearEq(mk[1], -mk[3]) && nearEq(mk[0], mk[4])
                                      && nearEq(mk[0] * mk[0] + mk[3] * mk[3], 1.f)
                                      && nearEq(mk[2], 0.f) && nearEq(mk[5], 0.f);
                            allUni &= nearEq(mk[1], 0.f) && nearEq(mk[3], 0.f) && nearEq(mk[0], mk[4])
                                      && nearEq(mk[2], 0.f) && nearEq(mk[5], 0.f);
                        }
                        std::vector<std::string> vals(N);
                            if (allTrans) {
                                for (int k = 0; k < N; ++k)
                                    vals[k] = svgNum(aff[k * 6 + 2]) + "," + svgNum(aff[k * 6 + 5]);
                                svgMkFrameTrack(tracks, "translate", D, Tk, std::move(vals), st, false, { ci });
                            } else if (allRot) {
                                for (int k = 0; k < N; ++k)
                                    vals[k] = svgNum(std::atan2(aff[k * 6 + 3], aff[k * 6 + 0])
                                                     * (float)(180.0 / 3.14159265358979323846));
                                svgMkFrameTrack(tracks, "rotate", D, Tk, std::move(vals), st, false, { ci });
                            } else if (allUni) {
                                for (int k = 0; k < N; ++k) vals[k] = svgNum(aff[k * 6 + 0]);
                                svgMkFrameTrack(tracks, "scale", D, Tk, std::move(vals), st, false, { ci });
                            } else {
                                // 复合: M=T(tx,ty)·R(θ)·S(sx,sy), 三条 additive(sum)
                                // 轨道(SMIL 文档序 post-multiplied: base×T×R×S)
                                std::vector<std::string> vt(N), vr(N), vs(N);
                                for (int k = 0; k < N; ++k) {
                                    const float* mk = &aff[k * 6];
                                    float theta = std::atan2(mk[3], mk[0]);
                                    float sx = std::hypot(mk[0], mk[3]);
                                    float sy = mk[4] * std::cos(theta) - mk[1] * std::sin(theta);
                                    vt[k] = svgNum(mk[2]) + "," + svgNum(mk[5]);
                                    vr[k] = svgNum(theta * (float)(180.0 / 3.14159265358979323846));
                                    vs[k] = svgNum(sx) + "," + svgNum(sy);
                                }
                                svgMkFrameTrack(tracks, "translate", D, Tk, std::move(vt), st, true, { ci });
                                svgMkFrameTrack(tracks, "rotate", D, Tk, std::move(vr), st, true, { ci });
                                svgMkFrameTrack(tracks, "scale", D, Tk, std::move(vs), st, true, { ci });
                            }
                        }
                } else if (dOk && anyDiff(dvals, m.host)) {
                    svgMkFrameTrack(tracks, "d", D, Tk, std::move(dvals), st, false, { ci });
                    // (#16257) d轨geoKeys直接填充(锚点表, 免d串往返解析):
                    // 渲染链evalTrackGeo要求geoKeys非空(帧差异轨道旧版恒空=
                    // d轨几何动画永不物化根因, 编辑器改变换/帧编辑后播放"旧数据"
                    // 体感的几何半边)。单曲线轨道=单子路径; geoSubOf按目标序全标0。
                    // hold末key(svgMkFrameTrack追加t=1末帧值)对齐补一帧(末段物化)。
                    // d串value保留(导出SMIL animate d)。
                    if (!tracks.empty() && tracks.back().attribute == "d") {
                        svganim::Track& ntr = tracks.back();
                        ntr.geoKeys = std::move(geoFrames);
                        if (!ntr.geoKeys.empty()) {
                            ntr.geoKeys.push_back(ntr.geoKeys.back());
                            ntr.geoSubOf.assign(ntr.targetCurves.size(), 0);
                        }
                    }
                }
            // (#3085 F11-问题3, F10口径) 显隐轨道合并: 层级(独显/删除/缺失→none)
            // OR 素材级(该帧曲线填充与描边均不可见) → none。此前只按层级判定,
            // 素材显隐(alpha=0 物化帧)捕捉不到 → 静态发射素材恒可见 → 重载后
            // 光栅化/底图全部帧素材叠加残留重叠(风主#15482)。发射形态=SMIL 标准:
            // 静态 display="none"(emitPath) + animate display 恢复显示。
            {
                std::vector<std::string> cdv = dv;
                auto fillVisible = [](const Layer::VectorStyle& s) {
                    for (int q = 0; q < s.nstops && q < 16; q++)
                        if (s.stopCol[q * 4 + 3] > 0) return true;
                    return s.gc1[3] > 0 || s.gc2[3] > 0;
                };
                auto strokeVisible = [](const Layer::VectorStyle& s) {
                    return s.size > 0.f && s.opacity > 0.f;
                };
                for (int k = 0; k < N; ++k) {
                    if (cdv[k] == "none") continue;
                    Layer* lk = frameLayer(k);
                    const Layer::VectorStyle& sk = lk ? lk->curveStyles[ci] : st0;
                    if (!lk || (!fillVisible(sk) && !strokeVisible(sk))) cdv[k] = "none";
                }
                bool anyShow = false;
                for (int k = 0; k < N; ++k)
                    if (cdv[k] != "none") { anyShow = true; break; }
                if (anyShow)
                    svgMkFrameTrack(tracks, "display", D, Tk, std::move(cdv), dst, false, { ci });
            }
            }
            // (#3063 F2a) 无差异素材兜底: 全帧同值素材(含单帧素材组)无任何
            // 轨道→重载侧采样时刻并集缺帧时刻/无命中→帧结构丢失。选宿主层
            // 首条有效曲线的主属性生成恒值轨道(values 全同, keyTimes=帧时刻
            // 全覆盖; 求值=宿主帧原值零视觉变化)。
            if (tracks.size() == trBase) {
                for (int ci = 0; ci < nc && tracks.size() == trBase; ++ci) {
                    if (hb->curveAnchors[ci].size() < 2) continue;
                    // (#3318) 挖孔兜底轨同步撤销跳过(与主循环同口径, 挖孔曲线
                    // 参与帧差异)
                    const auto& st0 = hb->curveStyles[ci];
                    const bool open0 = ci < (int)hb->curveOpen.size() && hb->curveOpen[ci];
                    if (st0.gradFill && st0.gc1[0] == st0.gc2[0] && st0.gc1[1] == st0.gc2[1]
                        && st0.gc1[2] == st0.gc2[2] && !open0) {
                        std::vector<std::string> vf(N, svgHex(st0.gc1));
                        svgMkFrameTrack(tracks, "fill", D, Tk, std::move(vf),
                                        st, false, { ci });
                    } else {
                        std::vector<std::string> vo(N, svgNum(st0.opacity));
                        svgMkFrameTrack(tracks, "stroke-opacity", D, Tk, std::move(vo),
                                        st, false, { ci });
                    }
                }
            }
        } else if (hb->isTextLayer || !hb->pixels.empty()) {
            // ── 文本/图像素材: opacity/translate 轨道(其余属性差异=兼容口径
            // 只取宿主帧值); opacity=replace 绝对值, translate=additive 相对
            // 宿主帧位移(基变换链含 rotate/scale 时 post-multiplied 保序)。
            std::vector<svganim::Track> own;
            {
                std::vector<std::string> vo(N);
                std::string prev = svgNum(hb->opacity);
                for (int k = 0; k < N; ++k) {
                    Layer* lk = m.frames[k];
                    vo[k] = (lk && layerVisible(lk)) ? svgNum(lk->opacity) : prev;
                    prev = vo[k];
                }
                for (int k = 0; k < (int)vo.size(); ++k)
                    if (k != m.host && vo[k] != vo[m.host]) {
                        svgMkFrameTrack(own, "opacity", D, Tk, std::move(vo), st, false, {});
                        break;
                    }
            }
            {
                std::vector<std::string> vt(N);
                float pdx = 0.f, pdy = 0.f;
                bool chTr = false;
                for (int k = 0; k < N; ++k) {
                    Layer* lk = m.frames[k];
                    if (lk && k != m.host) {
                        float dx = lk->effOffX() - hb->effOffX();
                        float dy = lk->effOffY() - hb->effOffY();
                        if (std::abs(dx) > 0.01f || std::abs(dy) > 0.01f) chTr = true;
                        if (layerVisible(lk)) { pdx = dx; pdy = dy; }
                    }
                    vt[k] = svgNum(pdx) + "," + svgNum(pdy);
                }
                if (chTr)
                    svgMkFrameTrack(own, "translate", D, Tk, std::move(vt), st, true, {});
            }
            if (anyHidden)
                svgMkFrameTrack(own, "display", D, Tk, dv, dst, false, {});
            std::string animCh;
            for (const auto& tr : own) animCh += "    " + svganim::synthSmilElement(tr) + "\n";
            if (!animCh.empty()) hostAnimChild[hb] = std::move(animCh);
        }
        // (#3063 F2) per-host 分表: 本素材循环内新增的曲线轨道(文本/图像走
        // own 不入 tracks)=该素材宿主层专属轨道副本(播放装载按宿主层求值)
        if (perHostTracks && tracks.size() > trBase)
            (*perHostTracks)[hb].assign(tracks.begin() + (long)trBase, tracks.end());
    }
    return tracks;
}

// (#3063 F2问题3) 卸载装载态: 清轨道表+按当前时间恢复帧组独显(帧层数据=
// 权威, 求值链只改显示未改层数据); svgAnimTime 保留(恢复播放续时/seek)。
void editorSvgAnimUnloadPlayTracks() {
    auto& ctx = editorCtx();
    s_playOrigActive = false;   // (#3158项5) 卸载=恢复帧组显示口径
    if (ctx.svgAnimPlayTracks.empty()) return;
    ctx.svgAnimPlayTracks.clear();
    if (ctx.animMode && ctx.animFrameCount() > 0) {
        std::vector<float> dur = ctx.animFrameDurations();
        double total = 0;
        for (float v : dur) total += v;
        if (total > 0 && ctx.svgAnimTime >= total)
            ctx.svgAnimTime = std::fmod(ctx.svgAnimTime, total);
        int fr = (int)dur.size() - 1;   // 兜底=尾帧(浮点容差)
        double acc = 0;
        for (int k = 0; k < (int)dur.size(); k++) {
            acc += dur[k];
            if (ctx.svgAnimTime < acc) { fr = k; break; }
        }
        ctx.setDisplayFrameExclusive(fr);
    }
    ctx.compositeDirty = true;
    ctx.markSceneDirtyFull();
}

void editorSvgAnimLoadPlayTracks() {
    auto& ctx = editorCtx();
    editorSvgAnimUnloadPlayTracks();          // 清旧装载(幂等)
    // (#3158项5) 原始SMIL轨道连续求值优先: 与看图模式共用同一渲染代码(branch2
    // ensureSvgAnimVectorDisplay allowHand), 精确还原动画数据语义(from→to连续
    // 旋转/spline插值/begin错峰)。守卫签名一致=本文档未编辑基线; 编辑后签名变→
    // 回退帧差异轨道(原行为)。
    if (!s_playOrigTracks.empty() && s_playOrigSig == ctx.svgSourceSig) {
        // 宿主层=帧0 SVG矢量层(转换后身份保持); targetCurves=编辑曲线序(同域)
        Layer* host = nullptr;
        for (auto& lay : ctx.layers) {
            Layer* p = lay.get();
            if (!p || p->frame != 0 || !p->isCurveLayer || !p->isVectorLayer) continue;
            bool svgOrigin = false;
            for (const auto& st : p->curveStyles) if (st.svg) { svgOrigin = true; break; }
            if (svgOrigin) { host = p; break; }
        }
        if (host) {
            std::map<Layer*, std::vector<svganim::Track>> orig;
            for (const auto& tr : s_playOrigTracks) {
                if (tr.keys.empty() || tr.targetCurves.empty()) continue;
                bool any = false;
                for (int ci : tr.targetCurves)
                    if (ci >= 0 && ci < (int)host->curveAnchors.size()) { any = true; break; }
                if (any) orig[host].push_back(tr);
            }
            if (!orig.empty()) {
                ctx.svgAnimPlayTracks = std::move(orig);
                s_playOrigActive = true;
            }
        }
    }
    if (ctx.svgAnimPlayTracks.empty())
        ctx.svgAnimPlayTracks = editorFrameAnimTracks(ctx);   // 回退=帧差异轨道(原行为)
    if (ctx.svgAnimPlayTracks.empty()) return;   // 无矢量宿主(纯像素帧)=帧组轮转
    ctx.setDisplayFrameExclusive(0);          // 显示=帧0组(宿主层大多在帧0组)
    ctx.compositeDirty = true;
    ctx.markSceneDirtyFull();
}

// (#3042 S3) SVG SMIL/CSS 动画播放时钟(编辑器独立时钟): playing 且轨道表
// 非空 → ctx.svgAnimTime 前进返回 true(调用方置 needsUpdate → renderEditorLayers
// 的 ensureSvgAnimVectorDisplay 按新时间求值, 动画值变=sig变=RT逐帧重建)。
// 时间单调递增(求值侧按 begin/dur/repeat/end/freeze 语义自然截停)。
// (#3053 S2) 帧模式分支优先: animMode 且有帧组时 svgAnimTime 按各帧时长
// 累计映射当前帧号(帧k区间[T_k,T_k+1)), 帧号变化→setDisplayFrameExclusive
// (组级独显切帧=编辑画布播放); 超总时长模回=循环播放。暂停态面板 seek 改
// 时间同样映射(帧号变化触发一次重绘)。svgAnims 非空(legacy轨道模式)仍走
// 下方轨道求值分支。
// (#3067 F5) 有限循环(frameRepeat>0): 播满n轮→停播+回基态帧0(SMIL fill=remove
// 口径); 装载态累计钟直喂求值器(轮次由trackTiming repeatCount计)。
bool editorSvgAnimTick(double dt) {
    auto& ctx = editorCtx();
    if (ctx.animMode && ctx.animFrameCount() > 0) {
        if (ctx.svgAnimPlaying && dt > 0) ctx.svgAnimTime += dt;
        // (#3067 F5) 文档级有限循环: 首帧层frameRepeat口径(与导出repeatCount/
        // FcpAnimPlayer一致); 播满n轮→停止播放并回基态(帧0=SMIL fill=remove
        // 语义: 播完动画效果移除回底层值, 浏览器/编辑装载链/像素播放三链一致)
        int docRepeat = -1;
        for (auto& l : ctx.layers)
            if (l && l->frame >= 0) { docRepeat = l->frameRepeat; break; }
        std::vector<float> dur = ctx.animFrameDurations();
        double total = 0;
        for (float v : dur) total += v;
        if (docRepeat > 0 && total > 0 && ctx.svgAnimPlaying &&
            ctx.svgAnimTime >= total * docRepeat) {
            // 播完: 时间归零(=基态帧0)+停播; 装载态卸载(轨道inactive=回宿主
            // 基值, 与unloadRestore口径一致); 帧轮转态恢复帧0显示
            ctx.svgAnimTime = 0;
            ctx.svgAnimPlaying = false;
            if (!ctx.svgAnimPlayTracks.empty()) editorSvgAnimUnloadPlayTracks();
            else ctx.setDisplayFrameExclusive(0);
            ctx.compositeDirty = true;
            ctx.markSceneDirtyFull();
            return false;
        }
        // (#3063 F2) 播放装载态: 轨道求值链驱动画面(渲染链 svgAnimPlayTracks
        // 分支连续插值), 只推进时间, 不改显示组(帧0组独显保持);
        // 暂停态装载表已被卸载清空→走下方帧号映射(帧组独显恢复)
        if (ctx.svgAnimPlaying && !ctx.svgAnimPlayTracks.empty()) {
            // (#3067 F5) 有限循环: 累计钟直喂求值器(trackTiming按repeatCount计轮次,
            // activeDur=dur×n, 播满轨道inactive=回基值; 上方停播兜底);
            // 无限=单轮模回(现状)
            // (#3158项5) 原始轨道表装载: 不按帧总时长模回 — SMIL repeatCount按各轨
            // 自身dur自轮询, 帧总时长非各轨dur整数倍→模回致相位跳变(车轮等每轮卡顿)
            if (!s_playOrigActive && total > 0 && docRepeat <= 0 && ctx.svgAnimTime >= total)
                ctx.svgAnimTime = std::fmod(ctx.svgAnimTime, total);
            return true;   // 连续渲染=时钟真实速率(同轨道分支口径)
        }
        if (total <= 0) return false;
        // 帧轮转分支: 无限=模回(现状); 有限=累计钟不回绕(轮次由上方停播判定),
        // 帧号映射取循环内时间(fmod)
        if (docRepeat <= 0 && ctx.svgAnimTime >= total)
            ctx.svgAnimTime = std::fmod(ctx.svgAnimTime, total);
        const double tm = (docRepeat > 0)
                              ? std::fmod(std::max(0.0, ctx.svgAnimTime), total)
                              : ctx.svgAnimTime;
        int fr = (int)dur.size() - 1;   // 兜底=尾帧(浮点容差)
        double acc = 0;
        for (int k = 0; k < (int)dur.size(); k++) {
            acc += dur[k];
            if (tm < acc) { fr = k; break; }
        }
        const bool frChanged = (fr != ctx.animFrameCur);
        if (frChanged) ctx.setDisplayFrameExclusive(fr);
        // 播放中恒true: needsUpdate 恒真→不进编辑空转跳帧(连续渲染=时钟真实
        // 速率, 同SVG轨道分支口径); 暂停态仅帧号变化(含seek)才重绘
        return ctx.svgAnimPlaying || frChanged;
    }
    if (!ctx.svgAnimPlaying || ctx.svgAnims.empty() || dt <= 0) return false;
    ctx.svgAnimTime += dt;
    return true;
}

} // namespace editor