// ============================================================================
// fcc Photo Editor — 统一 Undo/Redo History Implementation
// ============================================================================
#include "editor_history.h"
#include "../curve.h"

#include <algorithm>
#include <cstring>

namespace editor {

static std::unique_ptr<HistoryManager> g_history;

// 从 OverlayState 提取曲线快照
static CurveSnap snapshotCurves() {
    CurveSnap snap;
    auto& curves = g_overlay.currentCurves();
    for (auto& c : curves) {
        std::vector<CurveSnap::Anchor> anchors;
        for (auto& a : c.anchors)
            anchors.push_back({a.x, a.y});
        snap.curves.push_back(std::move(anchors));
    }
    return snap;
}

// 将曲线快照恢复到 OverlayState
static void restoreCurves(const CurveSnap& snap) {
    auto& curves = g_overlay.currentCurves();
    curves.clear();
    for (auto& anchors : snap.curves) {
        BezierCurve c;
        for (auto& a : anchors)
            c.anchors.push_back({a.x, a.y});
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
        for(auto&a:layer->curveAnchors)ls.curveAnchors.push_back({a.x,a.y});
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
    enforceMemoryLimit();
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
        for(auto&a:ls.curveAnchors)l->curveAnchors.push_back({a.x,a.y});
        l->texDirty=true;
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
    return true;
}

bool HistoryManager::redo(EditorContext& ctx) {
    if (!canRedo()) return false;
    m_currentIdx++;
    auto& snap = m_snapshots[m_currentIdx];
    restoreLayers(ctx, snap);
    if(snap.hasOverlayCurves) restoreCurves(snap.overlayCurves);
    return true;
}

const CurveSnap* HistoryManager::currentCurveSnap() const {
    if(m_currentIdx<0||m_currentIdx>=(int)m_snapshots.size())return nullptr;
    return m_snapshots[m_currentIdx].hasOverlayCurves?&m_snapshots[m_currentIdx].overlayCurves:nullptr;
}

void HistoryManager::enforceMemoryLimit() {
    // 仅限制内存总量, 不限制快照数量
    size_t total=0; for (auto& s : m_snapshots) total+=s.memorySize();
    while (total > m_memoryLimit && m_snapshots.size() > 2 && m_currentIdx > 0) {
        total -= m_snapshots.front().memorySize();
        m_snapshots.erase(m_snapshots.begin());
        m_currentIdx--;
    }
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

} // namespace editor
