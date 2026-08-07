// ============================================================================
// fcc Photo Editor — Undo/Redo History Manager Implementation
// ============================================================================
#include "editor_history.h"
#include "editor_core.h"

#include <algorithm>
#include <cstring>

namespace editor {

void HistoryManager::pushSnapshot(const EditorContext& ctx) {
    // 如果当前不在末尾（执行过undo），截断后续快照
    if (m_currentIdx >= 0 && m_currentIdx < (int)m_snapshots.size() - 1) {
        m_snapshots.resize(m_currentIdx + 1);
    }
    
    m_snapshots.push_back(captureSnapshot(ctx));
    m_currentIdx = (int)m_snapshots.size() - 1;
    
    enforceMemoryLimit();
}

bool HistoryManager::undo(EditorContext& ctx) {
    if (!canUndo()) return false;
    m_currentIdx--;
    restoreSnapshot(m_snapshots[m_currentIdx], ctx);
    return true;
}

bool HistoryManager::redo(EditorContext& ctx) {
    if (!canRedo()) return false;
    m_currentIdx++;
    restoreSnapshot(m_snapshots[m_currentIdx], ctx);
    return true;
}

Snapshot HistoryManager::captureSnapshot(const EditorContext& ctx) {
    Snapshot snap;
    snap.canvasW = ctx.canvasW;
    snap.canvasH = ctx.canvasH;
    snap.activeLayerIdx = ctx.activeLayerIdx;
    
    for (auto& layer : ctx.layers) {
        Snapshot::LayerSnapshot ls;
        ls.name = layer->name;
        ls.w = layer->w;
        ls.h = layer->h;
        ls.pixels = layer->pixels; // 深拷贝
        ls.visible = layer->visible;
        ls.opacity = layer->opacity;
        ls.blendMode = layer->blendMode;
        ls.offsetX = layer->offsetX;
        ls.offsetY = layer->offsetY;
        snap.layers.push_back(std::move(ls));
    }
    
    // 保存选区
    snap.hasSelection = ctx.selection.hasSelection();
    if (snap.hasSelection) {
        snap.selW = ctx.selection.w;
        snap.selH = ctx.selection.h;
        snap.selectionMask = ctx.selection.mask;
    }
    
    return snap;
}

void HistoryManager::restoreSnapshot(const Snapshot& snap, EditorContext& ctx) {
    ctx.canvasW = snap.canvasW;
    ctx.canvasH = snap.canvasH;
    ctx.activeLayerIdx = snap.activeLayerIdx;
    
    // 释放旧图层纹理
    for (auto& layer : ctx.layers) {
        layer->releaseTexture();
    }
    ctx.layers.clear();
    
    // 恢复图层
    for (auto& ls : snap.layers) {
        auto layer = std::make_unique<Layer>(ls.name, ls.w, ls.h);
        layer->pixels = ls.pixels;
        layer->visible = ls.visible;
        layer->opacity = ls.opacity;
        layer->blendMode = ls.blendMode;
        layer->offsetX = ls.offsetX;
        layer->offsetY = ls.offsetY;
        layer->texDirty = true;
        ctx.layers.push_back(std::move(layer));
    }
    
    // 恢复选区
    if (snap.hasSelection) {
        ctx.selection.w = snap.selW;
        ctx.selection.h = snap.selH;
        ctx.selection.mask = snap.selectionMask;
        ctx.selection.isEmpty = false;
    } else {
        ctx.selection.clear();
    }
    
    ctx.markDirty();
}

void HistoryManager::enforceMemoryLimit() {
    size_t totalMem = 0;
    for (auto& s : m_snapshots)
        totalMem += s.memorySize();
    
    // 裁剪最旧的快照（保留至少2个）
    while (totalMem > m_memoryLimit && m_snapshots.size() > 2 && m_currentIdx > 0) {
        totalMem -= m_snapshots.front().memorySize();
        m_snapshots.erase(m_snapshots.begin());
        m_currentIdx--;
    }
}

} // namespace editor
