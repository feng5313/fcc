// ============================================================================
// fcc Photo Editor — Undo/Redo History Implementation
// ============================================================================
#include "editor_history.h"

#include <algorithm>
#include <cstring>

namespace editor {

static std::unique_ptr<HistoryManager> g_history;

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
        ls.visible=layer->visible; ls.opacity=layer->opacity;
        ls.blendMode=layer->blendMode;
        ls.offsetX=layer->offsetX; ls.offsetY=layer->offsetY;
        ls.rotation=layer->rotation;
        ls.scaleX=layer->scaleX; ls.scaleY=layer->scaleY;
        snap.layers.push_back(std::move(ls));
    }
    snap.hasSelection=ctx.selection.hasSelection();
    if (snap.hasSelection) {
        snap.selW=ctx.selection.w; snap.selH=ctx.selection.h;
        snap.selectionMask=ctx.selection.mask;
    }
    m_snapshots.push_back(std::move(snap));
    m_currentIdx=(int)m_snapshots.size()-1;
    enforceMemoryLimit();
}

bool HistoryManager::undo(EditorContext& ctx) {
    if (!canUndo()) return false;
    m_currentIdx--;
    auto& snap = m_snapshots[m_currentIdx];
    ctx.canvasW=snap.canvasW; ctx.canvasH=snap.canvasH;
    ctx.activeLayerIdx=snap.activeLayerIdx;
    for (auto& l : ctx.layers) l->releaseTexture();
    ctx.layers.clear();
    for (auto& ls : snap.layers) {
        auto l=std::make_unique<Layer>(ls.name,ls.w,ls.h);
        l->pixels=ls.pixels; l->visible=ls.visible;
        l->opacity=ls.opacity; l->blendMode=ls.blendMode;
        l->offsetX=ls.offsetX; l->offsetY=ls.offsetY;
        l->rotation=ls.rotation;
        l->scaleX=ls.scaleX; l->scaleY=ls.scaleY;
        l->texDirty=true;
        ctx.layers.push_back(std::move(l));
    }
    if (snap.hasSelection) {
        ctx.selection.w=snap.selW; ctx.selection.h=snap.selH;
        ctx.selection.mask=snap.selectionMask; ctx.selection.isEmpty=false;
    } else ctx.selection.clear();
    ctx.markDirty();
    return true;
}

bool HistoryManager::redo(EditorContext& ctx) {
    if (!canRedo()) return false;
    m_currentIdx++;
    auto& snap = m_snapshots[m_currentIdx];
    ctx.canvasW=snap.canvasW; ctx.canvasH=snap.canvasH;
    ctx.activeLayerIdx=snap.activeLayerIdx;
    for (auto& l : ctx.layers) l->releaseTexture();
    ctx.layers.clear();
    for (auto& ls : snap.layers) {
        auto l=std::make_unique<Layer>(ls.name,ls.w,ls.h);
        l->pixels=ls.pixels; l->visible=ls.visible;
        l->opacity=ls.opacity; l->blendMode=ls.blendMode;
        l->offsetX=ls.offsetX; l->offsetY=ls.offsetY;
        l->rotation=ls.rotation;
        l->scaleX=ls.scaleX; l->scaleY=ls.scaleY;
        l->texDirty=true;
        ctx.layers.push_back(std::move(l));
    }
    if (snap.hasSelection) {
        ctx.selection.w=snap.selW; ctx.selection.h=snap.selH;
        ctx.selection.mask=snap.selectionMask; ctx.selection.isEmpty=false;
    } else ctx.selection.clear();
    ctx.markDirty();
    return true;
}

void HistoryManager::enforceMemoryLimit() {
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

} // namespace editor
