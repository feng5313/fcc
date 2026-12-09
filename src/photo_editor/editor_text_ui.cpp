// ============================================================================
// editor_text_ui.cpp — (#2952 R4/#15106) 文本背景同步 + 烘焙谓词 UI 子系统
// (refine2 §3项6 editor.cpp 域拆分第一阶段: text 子域自 editor.cpp 纯搬运)
//
// 父事务#3168方案b: editor_text.cpp 是 fccedit 纯库(无编辑器依赖), 本子域重依赖
// g_ctx/PluginHost/viewer/stratum 内部函数, 并入会污染该 TU → 新建本文件承接
// (与 editor_ui 域文件先例一致), 既聚合 text 域又不破坏纯库。
// 公共符号声明在 editor.h, stratum 跨单元内部函数声明在 editor_internal.h。
// ============================================================================
#include "editor.h"
#include "editor_internal.h"   // stratum 跨单元内部函数(editorTextBakeApplied 调用)
#include "editor_ui.h"         // editorTextRebakeLayer
#include "../viewer.h"         // viewer 场景失效通知(needsUpdate)
#include "../plugins/plugin_host.h" // PluginHost::makeEditProjectForPath

#include <algorithm>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace editor {

// (#2952 R4 单一显示谓词状态机) 会话背景同步(见 editor.h 声明): wantRm=该页被
// 编辑提取项的顶层 TEXT objIndex(升序去重)。与已生效集不同 → 单飞发起
// "#bgrm<page>:<csv>" 请求替换背景(该页原文减去被编辑项); 收割成功才置生效集。
// want==applied → 零请求(画面=背景∪烘焙, 稳定); 同一 want 失败一次即停重试
// (防拖拽逐帧风暴), want 变化则清备忘重来。
void editorTextBgSync(int page, const std::vector<int>& wantRmIn) {
    auto& ctx = editorCtx();
    if (page < 0 || page >= ctx.pdfSourcePages) return;
    std::vector<int> want = wantRmIn;
    std::sort(want.begin(), want.end());
    want.erase(std::unique(want.begin(), want.end()), want.end());
    auto itApplied = ctx.pageBgRmApplied.find(page);
    const std::vector<int> applied =
        itApplied != ctx.pageBgRmApplied.end() ? itApplied->second : std::vector<int>();
    if (want == applied) return;                       // 已一致: 无需请求
    uint64_t sig = 14695986419422450485ULL;
    for (int v : want) { sig ^= (uint64_t)(unsigned)v; sig *= 1099511628211ULL; }
    if (ctx.pageBgRmFailedSig[page] == sig) return;    // 同集已失败: 等 want 变化
    if (ctx.pdfEditSource.empty() || ctx.canvasW <= 0 || ctx.canvasH <= 0) return;
    if (ctx.pageBgReqPage >= 0) return;                // 单飞被占: 下次 rebake 重试
    std::string csv;
    for (size_t i = 0; i < want.size(); i++) { if (i) csv += ","; csv += std::to_string(want[i]); }
    std::string req = ctx.pdfEditSource + "#bgrm" + std::to_string(page) + ":" + csv;
    ctx.pageBgReqPage = page;
    ctx.pageBgReqTextless = true;   // 去文字版: 收割须替换既有背景层
    ctx.pageBgReqRm = std::move(want);
    ctx.pageBgResult.clear();
    ctx.pageBgDone.store(false);
    ctx.pageBgThread = std::thread([req, page, &ctx]() {
        char* res = PluginHost::instance().makeEditProjectForPath(req.c_str());
        std::string out;
        if (res) { out = res; free(res); }
        ctx.pageBgResult = out;                 // 先写
        ctx.pageBgDone.store(true);             // 后置(收割方据此读)
    });
    ctx.pageBgFailed.erase(page);   // (#2952) 会话请求覆盖"无背景"失败备忘(页可恢复)
    dbgPrint("[editor] (#2952) 会话背景删除集请求: P%d rm=%s\n", page + 1, csv.c_str());
}

// (#15106) 该页背景残底删除集(=缓存的 want; 空集返回 nullptr): 文本烘焙据此把被
// 剥出背景的对象项全部自渲染。背景尚未收割也照此烘焙(层=权威, 不留文字空洞)。
const std::vector<int>* editorTextBgApplied(int page) {
    auto& ctx = editorCtx();
    auto it = ctx.pageBgResidual.find(page);
    return it != ctx.pageBgResidual.end() && !it->second.empty() ? &it->second : nullptr;
}

// (#15106 严格分层) 背景=残底: 删除集 = 载入基线 ∪ 该页现有图层携带的全部对象序
// (文本项 srcRuns.objIndex ∪ 对象层 pdfObjIdx), 与可见性/编辑态无关 — 已分层的
// 内容一律不在背景里, 由各自图层渲染(页面图层与文件内部该页分层数据一一对应)。
// 结果缓存 pageBgResidual 供文本烘焙共用; 已删除项仍留在基线中(背景不得带回原文)。
std::vector<int> editorPageBgWant(int page) {
    auto& ctx = editorCtx();
    std::set<int> s;
    auto itB = ctx.pageBgObjBaseline.find(page);
    if (itB != ctx.pageBgObjBaseline.end())
        for (int v : itB->second) if (v >= 0) s.insert(v);
    for (const auto& ly : ctx.layers) {
        if (!ly || ly->page != page || ly->pageBgStratum) continue;
        if (ly->isTextLayer) {
            for (const auto& it : ly->textItems)
                for (const auto& r : it.srcRuns)
                    if (r.objIndex >= 0) s.insert(r.objIndex);
        } else {
            for (int v : ly->pdfObjIdx) if (v >= 0) s.insert(v);
        }
    }
    std::vector<int> want(s.begin(), s.end());   // set 已升序去重
    ctx.pageBgResidual[page] = want;
    return want;
}

// (#2952 D3/R4) 页级重同步: 统一 want 源 → editorTextBgSync + 该页全部文本层
// rebake(烘焙集含 bgApplied 过渡谓词) + 场景失效。结构/可见性钩子入口
// (layer.set/remove/add/duplicate/merge/undo/redo/眼睛 toggle 后调受影响页)。
void editorPageBgResync(int page) {
    auto& ctx = editorCtx();
    if (page < 0 || page >= ctx.pdfSourcePages) return;
    editorTextBgSync(page, editorPageBgWant(page));
    for (const auto& ly : ctx.layers) {
        if (!ly || !ly->isTextLayer || ly->page != page) continue;
        if (ly->textItems.empty() && ly->pixels.empty()) continue;
        editorTextRebakeLayer(ly.get());
    }
    ctx.markDirty();
    ctx.compositeDirty = true;
    ctx.markSceneDirtyFull();
    g_viewer.needsUpdate = true;
}

// (#2952 D1 聚焦预取) 点击文本项聚焦 → 后台预渲染"该项被编辑后"的 #bgrm PNG
// 到插件缓存(结果丢弃; 插件缓存按 rm 签名命名幂等)。首个键击 editorTextBgSync
// 发起同集请求时命中缓存 → 收割即时, 瞬态双叠窗口≈0。
void editorTextBgPrefetch(int page, const std::vector<int>& addRm) {
    auto& ctx = editorCtx();
    if (page < 0 || page >= ctx.pdfSourcePages || ctx.pdfEditSource.empty()) return;
    // (#15106 严格分层) 背景恒为残底(删除集=全部已分层对象, 与编辑项无关), 该 PNG
    // 已由 pollPageBackground/editorTextBgSync 请求并缓存 → 无需按项预取。
    (void)addRm;
    return;
}

// (#15112修) 文本层逐层烘焙谓词(=bakeTextItems bgApplied 语义"须自渲染的对象"):
// stratum 像素**新鲜**(实际承载当前 keep 集)时 = 残底 − keep(未编辑项由分层
// 像素承载不烘焙防双叠); **不新鲜**(在途/已释放/失败/keep 已变) = 残底全集
// (全量自烘焙 — 内容恒可见, 不留文字空洞; stratum 收割后 rebake 回到分层
// 承载, 双叠窗口=0)。新建项(无 srcRuns) bakeTextItems 内部恒烘焙, 不受本集影响。
std::vector<int> editorTextBakeApplied(int page, Layer& l) {
    auto& ctx = editorCtx();
    auto itR = ctx.pageBgResidual.find(page);
    if (itR == ctx.pageBgResidual.end() || itR->second.empty()) return {};
    if (!layerStratumFresh(l)) {
        // (#2983-R7) 键入即烘焙之前先试子集容差挖洞: 否则本次烘焙看到"不新鲜"→
        // 全量自烘焙整层(未编辑项被宿主字体重排, 与 PDFium 有差)=风主#15187
        // "全文本图层闪烁+文字大小异常变化"的瞬态帧来源。挖洞成功后仅烘焙已编辑项。
        std::vector<int> keep0;
        layerStratumKeep(l, keep0);
        if (!stratumTrySubsetHole(l, ctx, stratumKeepSig(keep0)))   // (#2983-R13) 内容口径
            return itR->second;   // 真不可用(在途/失败/增集): 全量兜底
    }
    std::vector<int> keep;
    layerStratumKeep(l, keep);
    std::set<int> ks(keep.begin(), keep.end());
    std::vector<int> out;
    for (int v : itR->second)
        if (!ks.count(v)) out.push_back(v);
    return out;   // 已编辑/删除过渡项
}

} // namespace editor