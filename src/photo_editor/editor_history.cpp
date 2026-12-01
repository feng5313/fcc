// ============================================================================
// fcc Photo Editor — 统一 Undo/Redo History Implementation
// 增量快照: 笔划级脏矩形补丁(只记录实际变化区域) + histId稳定层身份对齐
//  - 同层(histId+尺寸一致)且标记了changeRect → 存区域补丁(prevIdx=基准)
//  - 新层首推 → 空基准补丁(prevIdx=-1), 只存实际内容区域(稀疏)
//  - 基准本身可能是补丁 → undo/redo时递归物化(链深阈值kMaxChain中断)
// ============================================================================
#include "editor_history.h"
#include "../curve.h"

#include <algorithm>
#include <cstring>

namespace editor {

static std::unique_ptr<HistoryManager> g_history;
static bool g_justRestored = false; // undo/redo恢复后置true, 供UI层读取

// 补丁链最大深度: 超过后该层存全量锚(中断链条)。
// 迭代物化下链深只影响undo的replay次数(每层=区域memcpy),
// 32层×典型笔迹160KB≈5MB拷贝≈2ms无感; 换取全量锚间隔从9笔→33笔
static const int kMaxChain = 32;

// 从 OverlayState 提取曲线快照(含物体属性)
static CurveSnap snapshotCurves() {
    CurveSnap snap;
    auto& curves = g_overlay.currentCurves();
    for (auto& c : curves) {
        CurveSnap::CurveData cd;
        for (auto& a : c.anchors)
            cd.anchors.push_back({a.x, a.y});
        cd.objectKind = (int)c.objectKind;
        cd.isRect = c.isRect;
        cd.inverted = c.inverted;
        cd.open = c.open;   // (#2820) 非闭合曲线标志随快照
        cd.physActive = c.physics.active;
        cd.massMult = c.physics.massMult;
        cd.damping = c.physics.damping;
        cd.stiffness = c.physics.stiffness;
        cd.springK = c.physics.springK;
        snap.curves.push_back(std::move(cd));
    }
    return snap;
}

// 将曲线快照恢复到 OverlayState(含物体属性)
static void restoreCurves(const CurveSnap& snap) {
    auto& curves = g_overlay.currentCurves();
    curves.clear();
    for (auto& cd : snap.curves) {
        BezierCurve c;
        for (auto& a : cd.anchors)
            c.anchors.push_back({a.x, a.y});
        c.objectKind = (ObjectKind)cd.objectKind;
        c.isRect = cd.isRect;
        c.inverted = cd.inverted;
        c.open = cd.open;   // (#2820) 非闭合曲线标志恢复
        c.physics.active = cd.physActive;
        c.physics.massMult = cd.massMult;
        c.physics.damping = cd.damping;
        c.physics.stiffness = cd.stiffness;
        c.physics.springK = cd.springK;
        curves.push_back(std::move(c));
    }
}

// 继承基准层的完整数据表示: 全量锚→共享shared_ptr; 补丁→继承补丁链字段
// (无变化层零拷贝零内存, 与基准表示完全一致)
static void inheritBase(Snapshot::LayerSnap& ls, const Snapshot::LayerSnap& base) {
    ls.pixels = base.pixels;
    ls.eraseMask = base.eraseMask;
    if (!base.fullValid) {
        ls.fullValid = false;
        ls.prevIdx = base.prevIdx;
        ls.layerIdx = base.layerIdx;
        ls.px0=base.px0; ls.py0=base.py0; ls.px1=base.px1; ls.py1=base.py1;
        ls.pixelPatch=base.pixelPatch;
        ls.maskPatch=base.maskPatch;
        ls.chainDepth=base.chainDepth;
    }
}

void HistoryManager::pushSnapshot(const EditorContext& ctx) {
    if (m_currentIdx >= 0 && m_currentIdx < (int)m_snapshots.size()-1)
        m_snapshots.resize(m_currentIdx+1);
    // 上一快照(补丁基准): resize在先, 截断redo尾部后 m_currentIdx 即当前态
    const Snapshot* prev = (m_currentIdx >= 0 && m_currentIdx < (int)m_snapshots.size())
                               ? &m_snapshots[m_currentIdx] : nullptr;
    size_t nPrev = prev ? prev->layers.size() : 0;

    Snapshot snap;
    snap.canvasW=ctx.canvasW; snap.canvasH=ctx.canvasH;
    snap.activeLayerIdx=ctx.activeLayerIdx;
    size_t nLayers = ctx.layers.size();
    // 多选状态按图层身份快照(restoreLayers按histId重映射恢复)
    for (int i : ctx.getSelectedIndices())
        if (i >= 0 && i < (int)nLayers && ctx.layers[i]->histId)
            snap.selectedHistIds.push_back(ctx.layers[i]->histId);
    for (size_t i = 0; i < nLayers; i++) {
        const Layer* layer = ctx.layers[i].get();
        Snapshot::LayerSnap ls;
        ls.name=layer->name; ls.w=layer->w; ls.h=layer->h;
        ls.histId = layer->histId;
        ls.fullValid = true; // 默认全量锚, 下方补丁判定可能改写

        // 基准层: 同位置+同histId+同尺寸(名字改变不影响对齐)
        const Snapshot::LayerSnap* pls = (i < nPrev) ? &prev->layers[i] : nullptr;
        bool sameLayer = pls && pls->histId != 0 && pls->histId == layer->histId &&
                         pls->w == layer->w && pls->h == layer->h;

        // 补丁区域(层坐标系, clamp后)
        int x0=std::max(0,layer->changeMinX), y0=std::max(0,layer->changeMinY);
        int x1=std::min(layer->w-1,layer->changeMaxX), y1=std::min(layer->h-1,layer->changeMaxY);
        bool hasChange = layer->changeRectValid && x0<=x1 && y0<=y1;

        // 补丁可行性: 有变化区域 且 链深未超限(同层) — 新层链深从1起
        int baseDepth = sameLayer ? pls->chainDepth : 0;
        bool patchOk = hasChange && baseDepth < kMaxChain;

        if (patchOk) {
            // ── 补丁路径: prevIdx=-1(空基准=新层) 或 m_currentIdx(同层基准) ──
            int rw = x1-x0+1, rh = y1-y0+1;
            // (#2750) 蒙版层=完整RGBA像素: 像素补丁同普通层; 仅线框层跳过pixels
            bool isMaskType = layer->isCurveLayer;
            // 像素补丁: mask/curve层pixels恒为零, 跳过(物化时为全零)
            if (!isMaskType && layer->pixels.size()==(size_t)layer->w*layer->h*4) {
                std::vector<uint8_t> patch((size_t)rw*rh*4);
                for (int y=0;y<rh;y++)
                    memcpy(patch.data()+(size_t)y*rw*4,
                           layer->pixels.data()+((size_t)(y0+y)*layer->w+x0)*4,
                           (size_t)rw*4);
                ls.pixels = std::make_shared<const std::vector<uint8_t>>(std::move(patch));
                ls.pixelPatch = true;
            }
            // mask补丁(层有mask时)
            // (#14072-4) 矢量图层不记录mask: 内容=锚点+样式(快照已含),
            // eraseMask可由锚点重建(undo恢复后s_curveMaskDirty重算)
            if (!layer->isVectorLayer && !layer->eraseMask.empty() &&
                layer->eraseMask.size()==(size_t)layer->w*layer->h) {
                std::vector<uint8_t> mp((size_t)rw*rh);
                for (int y=0;y<rh;y++)
                    memcpy(mp.data()+(size_t)y*rw,
                           layer->eraseMask.data()+(size_t)(y0+y)*layer->w+x0,
                           (size_t)rw);
                ls.eraseMask = std::make_shared<const std::vector<uint8_t>>(std::move(mp));
                ls.maskPatch = true;
            }
            // 无任何有效补丁内容(如mask型层无mask变化) → 按无变化处理
            if (ls.pixelPatch || ls.maskPatch) {
                ls.fullValid = false;
                ls.prevIdx = sameLayer ? m_currentIdx : -1;
                ls.layerIdx = (int)i;
                ls.px0=x0; ls.py0=y0; ls.px1=x1; ls.py1=y1;
                ls.chainDepth = baseDepth + 1;
            } else if (sameLayer) {
                inheritBase(ls, *pls); // 无实际变化: 继承基准表示
            } // else: 新层无内容 → 保持全量锚(null=全零)
        } else if (sameLayer && !layer->changeRectValid) {
            // ── 同层无变化: 继承基准表示(全量锚→共享; 补丁→继承链, 零拷贝) ──
            inheritBase(ls, *pls);
        } else {
            // ── 全量锚: 首次快照/结构变化/链深超限/有变化但基准尺寸不符 ──
            // 稀疏优化: 全零数据用null表示(restore/物化时以0填充)
            // (#2750) 蒙版层pixels有意义; 仅线框层pixels恒为全零 → null
            bool isMaskType = layer->isCurveLayer;
            if (!isMaskType) {
                bool any=false;
                for(size_t k=3;k<layer->pixels.size();k+=4){
                    if(layer->pixels[k]>0){any=true;break;}
                }
                if (any)
                    ls.pixels = std::make_shared<const std::vector<uint8_t>>(layer->pixels);
            }
            // (#14072-4) 矢量图层不记录mask(锚点+样式即全部内容, 见补丁路径注)
            if (!layer->isVectorLayer && !layer->eraseMask.empty()) {
                bool anyMask=false;
                for(size_t k=0;k<layer->eraseMask.size();k++){
                    if(layer->eraseMask[k]>0){anyMask=true;break;}
                }
                if (anyMask)
                    ls.eraseMask = std::make_shared<const std::vector<uint8_t>>(layer->eraseMask);
            }
        }
        ls.visible=layer->visible; ls.opacity=layer->opacity;
        ls.blendMode=layer->blendMode;
        ls.offsetX=layer->offsetX; ls.offsetY=layer->offsetY;
        ls.rotation=layer->rotation;
        ls.scaleX=layer->scaleX; ls.scaleY=layer->scaleY;
        ls.isMaskLayer=layer->isMaskLayer;
        ls.isCurveLayer=layer->isCurveLayer;
        ls.isTextMask=layer->isTextMask;
        ls.locked=layer->locked;
        ls.isImported=layer->isImported;
        ls.page=layer->page;   // (#2944/#14960) 页面归宿随层快照
        ls.isTextLayer=layer->isTextLayer;   // (#2947) 文本层身份+可编辑项随层快照
        ls.textItems=layer->textItems;
        ls.adjust=layer->adjust;   // 调色参数随层快照 (需求#2734-6)
        // 动画帧属性+帧级元数据
        ls.isAnimationFrame=layer->isAnimationFrame;
        ls.frameDelay=layer->frameDelay;
        ls.frameInterp=layer->frameInterp;
        ls.frameMetadata=layer->frameMetadata;
        for(const auto&curve:layer->curveAnchors){
            std::vector<CurveSnap::Anchor> anchors;
            for(const auto&a:curve)anchors.push_back({a.x,a.y});
            ls.curveAnchors.push_back(std::move(anchors));
        }
        ls.curveIsRect = layer->curveIsRect;
        ls.curveInverted = layer->curveInverted;
        ls.isVectorLayer = layer->isVectorLayer;   // (#2820) 矢量图模式随快照
        ls.curveStyles = layer->curveStyles;
        ls.curveOpen = layer->curveOpen;
        snap.layers.push_back(std::move(ls));
    }
    snap.hasSelection=ctx.selection.hasSelection();
    if (snap.hasSelection) {
        snap.selW=ctx.selection.w; snap.selH=ctx.selection.h;
        snap.selectionMask=ctx.selection.mask;
    }
    // 曲线快照
    snap.overlayCurves=snapshotCurves();
    snap.hasOverlayCurves=true;

    // push完成: 消费掉所有层的changeRect(为下一笔准备)
    // 注意ctx是const引用 → 用const_cast重置(Layer自身状态, 非Ctx数据)
    for (auto& l : ctx.layers)
        const_cast<Layer*>(l.get())->resetChangeRect();

    m_snapshots.push_back(std::move(snap));
    m_currentIdx=(int)m_snapshots.size()-1;
}

// 物化层全量数据: fullValid直接返回; 补丁→沿链迭代到锚+顺序replay
// mask=false→RGBA像素; true→单字节mask。返回nullptr=全零层
std::shared_ptr<const std::vector<uint8_t>>
HistoryManager::materialize(int snapIdx, int layerIdx, bool mask) const {
    if (snapIdx < 0 || snapIdx >= (int)m_snapshots.size()) return nullptr;
    // 沿链收集补丁(直到全量锚/空基准), 后进先出replay
    // 链深≤kMaxChain(32), 栈上小数组即可
    const Snapshot::LayerSnap* chain[kMaxChain+2];
    int n = 0;
    int si = snapIdx, li = layerIdx;
    while (true) {
        const auto& ls = m_snapshots[si].layers[li];
        if (ls.fullValid) break; // 全量锚: 链头
        chain[n++] = &ls;
        if (ls.prevIdx < 0) break; // 空基准(新层首推): 基准=全零
        si = ls.prevIdx; li = ls.layerIdx;
    }
    const auto& head = m_snapshots[si].layers[li];
    size_t fullSz = mask ? (size_t)head.w*head.h : (size_t)head.w*head.h*4;
    std::vector<uint8_t> full;
    // 锚数据(全量锚才可能有; 空基准/全零锚=null)
    const auto* anchor = mask ? head.eraseMask.get() : head.pixels.get();
    if (anchor && anchor->size() == fullSz)
        full = *anchor;
    else
        full.assign(fullSz, 0);
    // 顺序replay: 链尾(最早)→链头(最新)
    for (int k = n-1; k >= 0; k--) {
        const auto& ls = *chain[k];
        const auto& patch = mask ? ls.eraseMask : ls.pixels;
        if (!patch || patch->empty()) continue;
        int rw = ls.px1-ls.px0+1, rh = ls.py1-ls.py0+1;
        size_t bpp = mask ? 1 : 4;
        if (patch->size() != (size_t)rw*rh*bpp) continue; // 异常数据跳过
        for (int y=0;y<rh;y++)
            memcpy(full.data()+((size_t)(ls.py0+y)*ls.w+ls.px0)*bpp,
                   patch->data()+(size_t)y*rw*bpp, (size_t)rw*bpp);
    }
    return std::make_shared<const std::vector<uint8_t>>(std::move(full));
}

// 从快照恢复图层(undo/redo): 补丁层递归物化为全量
void HistoryManager::restoreLayers(EditorContext& ctx, int snapIdx) {
    const Snapshot& snap = m_snapshots[snapIdx];
    ctx.canvasW=snap.canvasW; ctx.canvasH=snap.canvasH;
    ctx.activeLayerIdx=snap.activeLayerIdx;
    for (auto& l : ctx.layers) l->releaseTexture();
    ctx.layers.clear();
    for (size_t i = 0; i < snap.layers.size(); i++) {
        const auto& ls = snap.layers[i];
        auto l = std::make_unique<Layer>(ls.name, ls.w, ls.h);
        // 物化全量(补丁链递归replay; null=全零)
        auto px = materialize(snapIdx, (int)i, false);
        if (px && px->size() == l->pixels.size())
            l->pixels = *px;
        auto mk = materialize(snapIdx, (int)i, true);
        if (mk && !mk->empty())
            l->eraseMask = *mk;
        l->visible=ls.visible; l->opacity=ls.opacity;
        l->blendMode=ls.blendMode;
        l->offsetX=ls.offsetX; l->offsetY=ls.offsetY;
        l->rotation=ls.rotation;
        l->scaleX=ls.scaleX; l->scaleY=ls.scaleY;
        l->isMaskLayer=ls.isMaskLayer;
        l->isCurveLayer=ls.isCurveLayer;
        l->isTextMask=ls.isTextMask;
        l->locked=ls.locked;
        l->isImported=ls.isImported;
        l->page=ls.page;   // (#2944/#14960) 页面归宿随层恢复
        l->isTextLayer=ls.isTextLayer;   // (#2947) 文本层身份+可编辑项恢复(pixels 已含烘焙缓存)
        l->textItems=ls.textItems;
        l->adjust=ls.adjust;   // 调色参数恢复 (需求#2734-6)
        // 动画帧属性+帧级元数据
        l->isAnimationFrame=ls.isAnimationFrame;
        l->frameDelay=ls.frameDelay;
        l->frameInterp=ls.frameInterp;
        l->frameMetadata=ls.frameMetadata;
        l->histId = ls.histId ? ls.histId : allocLayerHistId(); // 继承身份
        l->resetChangeRect(); // 恢复后的层: 相对该快照无未记录变化
        for(const auto&curve:ls.curveAnchors){
            std::vector<Layer::CurvePt> anchors;
            for(const auto&a:curve)anchors.push_back({a.x,a.y});
            l->curveAnchors.push_back(std::move(anchors));
        }
        l->curveIsRect = ls.curveIsRect;
        l->curveInverted = ls.curveInverted;
        l->isVectorLayer = ls.isVectorLayer;   // (#2820) 矢量图模式恢复
        l->curveStyles = ls.curveStyles;
        l->curveOpen = ls.curveOpen;
        l->texDirty=true;
        // (#2750) 蒙版层pixels恢复走texDirty; eraseMask纹理仅线框层使用
        if(l->isCurveLayer && l->hasEraseMask()) l->maskTexDirty=true;
        ctx.layers.push_back(std::move(l));
    }
    // 多选状态按histId重映射恢复(结构变化后索引不可信, 身份对齐)
    ctx.multiSelectIndices.clear();
    for (uint32_t hid : snap.selectedHistIds) {
        if (!hid) continue;
        for (size_t i = 0; i < ctx.layers.size(); i++) {
            if (ctx.layers[i]->histId == hid) {
                ctx.multiSelectIndices.insert((int)i);
                break;
            }
        }
    }
    if (snap.hasSelection) {
        ctx.selection.w=snap.selW; ctx.selection.h=snap.selH;
        ctx.selection.mask=snap.selectionMask; ctx.selection.isEmpty=false;
        ++ctx.selection.version;
    } else ctx.selection.clear();
    ctx.markDirty();
}

bool HistoryManager::undo(EditorContext& ctx) {
    if (!canUndo()) return false;
    m_currentIdx--;
    restoreLayers(ctx, m_currentIdx);
    auto& snap = m_snapshots[m_currentIdx];
    if(snap.hasOverlayCurves) restoreCurves(snap.overlayCurves);
    g_justRestored = true;
    return true;
}

bool HistoryManager::redo(EditorContext& ctx) {
    if (!canRedo()) return false;
    m_currentIdx++;
    restoreLayers(ctx, m_currentIdx);
    auto& snap = m_snapshots[m_currentIdx];
    if(snap.hasOverlayCurves) restoreCurves(snap.overlayCurves);
    g_justRestored = true;
    return true;
}

const CurveSnap* HistoryManager::currentCurveSnap() const {
    if(m_currentIdx<0||m_currentIdx>=(int)m_snapshots.size())return nullptr;
    return m_snapshots[m_currentIdx].hasOverlayCurves?&m_snapshots[m_currentIdx].overlayCurves:nullptr;
}

// (#2678) 无冲刷版核心: 异步回读完成路径调用(flush内部再调flush会无限递归)
void pushHistorySnapshotCore() {
    if (!g_history) g_history = std::make_unique<HistoryManager>();
    g_history->pushSnapshot(editorCtx());
}
void pushHistorySnapshot() {
    // (#2678) undo快照拷贝layer->pixels — 在飞笔画异步回读必须先落地
    // (modal语义: 快照时序正确性优先, 阻塞≤1次GPU拷贝时长; 队列FIFO顺序保持)
    editorFlushPendingStrokeReadbacks();
    // (#2849) 曲线蒙版GPU光栅化的eraseMask/选区CPU副本在飞回读同样先落地
    // (快照含eraseMask补丁+selectionMask, 陈旧副本会经undo恢复错误几何)
    editorFlushCurveMaskReadbacks();
    // (#2745) 快照前自愈选中态: 陈旧多选索引会把**错误图层**的histId写进快照,
    // undo/redo按histId恢复后即为"残留选中"(前轮复现根因之一)
    editorCtx().sanitizeSelection();
    pushHistorySnapshotCore();
}
bool undoHistory() {
    editorFlushPendingStrokeReadbacks();   // 恢复前像素/顺序必须就绪
    editorFlushCurveMaskReadbacks();       // (#2849) 曲线蒙版副本同样落地(层即将换代)
    return g_history && g_history->undo(editorCtx());
}
bool redoHistory() {
    editorFlushPendingStrokeReadbacks();
    editorFlushCurveMaskReadbacks();       // (#2849)
    return g_history && g_history->redo(editorCtx());
}
bool canUndo() { return g_history && g_history->canUndo(); }
bool canRedo() { return g_history && g_history->canRedo(); }
void clearHistory() { if(g_history) g_history->clear(); }
bool isHistoryJustRestored() { bool v=g_justRestored; g_justRestored=false; return v; }
void clearHistoryRestoredFlag() { g_justRestored=false; }

} // namespace editor
