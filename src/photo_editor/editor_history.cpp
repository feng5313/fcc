// ============================================================================
// fcc Photo Editor — 统一 Undo/Redo History Implementation
// ============================================================================
#include "editor_history.h"
#include "../curve.h"

#include <algorithm>
#include <cstring>

namespace editor {

static std::unique_ptr<HistoryManager> g_history;
static bool g_justRestored = false; // undo/redo恢复后置true, 供UI层读取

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
        c.physics.active = cd.physActive;
        c.physics.massMult = cd.massMult;
        c.physics.damping = cd.damping;
        c.physics.stiffness = cd.stiffness;
        c.physics.springK = cd.springK;
        curves.push_back(std::move(c));
    }
}

void HistoryManager::pushSnapshot(const EditorContext& ctx) {
    if (m_currentIdx >= 0 && m_currentIdx < (int)m_snapshots.size()-1)
        m_snapshots.resize(m_currentIdx+1);
    Snapshot snap;
    snap.canvasW=ctx.canvasW; snap.canvasH=ctx.canvasH;
    snap.activeLayerIdx=ctx.activeLayerIdx;
    for (auto& layer : ctx.layers) {
        Snapshot::LayerSnap ls;
        ls.name=layer->name; ls.w=layer->w; ls.h=layer->h;
        ls.pixels=layer->pixels;
        ls.eraseMask=layer->eraseMask;
        ls.visible=layer->visible; ls.opacity=layer->opacity;
        ls.blendMode=layer->blendMode;
        ls.offsetX=layer->offsetX; ls.offsetY=layer->offsetY;
        ls.rotation=layer->rotation;
        ls.scaleX=layer->scaleX; ls.scaleY=layer->scaleY;
        ls.isMaskLayer=layer->isMaskLayer;
        ls.isCurveLayer=layer->isCurveLayer;
        ls.isTextMask=layer->isTextMask;
        ls.locked=layer->locked;
        for(const auto&curve:layer->curveAnchors){
            std::vector<CurveSnap::Anchor> anchors;
            for(const auto&a:curve)anchors.push_back({a.x,a.y});
            ls.curveAnchors.push_back(std::move(anchors));
        }
        ls.curveIsRect = layer->curveIsRect;
        ls.curveInverted = layer->curveInverted;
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

    m_snapshots.push_back(std::move(snap));
    m_currentIdx=(int)m_snapshots.size()-1;

    // 内存上限防护: 大图全分辨率编辑时快照很大(每快照=全部图层数字节),
    // 超过2GB从最旧开始弹出(保留至少2个快照: 当前+可undo的上一状态)
    constexpr size_t kMaxHistoryBytes = 2ull * 1024 * 1024 * 1024;
    size_t total = 0;
    for (auto& s : m_snapshots) total += s.memorySize();
    while (m_snapshots.size() > 2 && total > kMaxHistoryBytes) {
        size_t freed = m_snapshots.front().memorySize();
        m_snapshots.erase(m_snapshots.begin());
        m_currentIdx--;
        total -= freed;
    }
}

// 从快照恢复图层
static void restoreLayers(EditorContext& ctx, const Snapshot& snap) {
    ctx.canvasW=snap.canvasW; ctx.canvasH=snap.canvasH;
    ctx.activeLayerIdx=snap.activeLayerIdx;
    for (auto& l : ctx.layers) l->releaseTexture();
    ctx.layers.clear();
    for (auto& ls : snap.layers) {
        auto l=std::make_unique<Layer>(ls.name,ls.w,ls.h);
        l->pixels=ls.pixels; l->eraseMask=ls.eraseMask;
        l->visible=ls.visible; l->opacity=ls.opacity;
        l->blendMode=ls.blendMode;
        l->offsetX=ls.offsetX; l->offsetY=ls.offsetY;
        l->rotation=ls.rotation;
        l->scaleX=ls.scaleX; l->scaleY=ls.scaleY;
        l->isMaskLayer=ls.isMaskLayer;
        l->isCurveLayer=ls.isCurveLayer;
        l->isTextMask=ls.isTextMask;
        l->locked=ls.locked;
        for(const auto&curve:ls.curveAnchors){
            std::vector<Layer::CurvePt> anchors;
            for(const auto&a:curve)anchors.push_back({a.x,a.y});
            l->curveAnchors.push_back(std::move(anchors));
        }
        l->curveIsRect = ls.curveIsRect;
        l->curveInverted = ls.curveInverted;
        l->texDirty=true;
        if(l->hasEraseMask()) l->maskTexDirty=true;
        ctx.layers.push_back(std::move(l));
    }
    if (snap.hasSelection) {
        ctx.selection.w=snap.selW; ctx.selection.h=snap.selH;
        ctx.selection.mask=snap.selectionMask; ctx.selection.isEmpty=false;
    } else ctx.selection.clear();
    ctx.markDirty();
}

bool HistoryManager::undo(EditorContext& ctx) {
    if (!canUndo()) return false;
    m_currentIdx--;
    auto& snap = m_snapshots[m_currentIdx];
    restoreLayers(ctx, snap);
    if(snap.hasOverlayCurves) restoreCurves(snap.overlayCurves);
    g_justRestored = true;
    return true;
}

bool HistoryManager::redo(EditorContext& ctx) {
    if (!canRedo()) return false;
    m_currentIdx++;
    auto& snap = m_snapshots[m_currentIdx];
    restoreLayers(ctx, snap);
    if(snap.hasOverlayCurves) restoreCurves(snap.overlayCurves);
    g_justRestored = true;
    return true;
}

const CurveSnap* HistoryManager::currentCurveSnap() const {
    if(m_currentIdx<0||m_currentIdx>=(int)m_snapshots.size())return nullptr;
    return m_snapshots[m_currentIdx].hasOverlayCurves?&m_snapshots[m_currentIdx].overlayCurves:nullptr;
}

void pushHistorySnapshot() {
    if (!g_history) g_history = std::make_unique<HistoryManager>();
    g_history->pushSnapshot(editorCtx());
}
bool undoHistory() { return g_history && g_history->undo(editorCtx()); }
bool redoHistory() { return g_history && g_history->redo(editorCtx()); }
bool canUndo() { return g_history && g_history->canUndo(); }
bool canRedo() { return g_history && g_history->canRedo(); }
void clearHistory() { if(g_history) g_history->clear(); }
bool isHistoryJustRestored() { bool v=g_justRestored; g_justRestored=false; return v; }
void clearHistoryRestoredFlag() { g_justRestored=false; }

} // namespace editor
