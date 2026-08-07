#pragma once
// ============================================================================
// fcc Photo Editor — Undo/Redo History Manager
// 
// 命令模式快照：每次操作前保存当前状态（所有图层的像素+属性）
// 支持内存限制下的自动裁剪
// ============================================================================

#include "editor_core.h"
#include <vector>
#include <string>

namespace editor {

// 快照：保存某一时刻所有图层的状态
struct Snapshot {
    struct LayerSnapshot {
        std::string name;
        int w = 0, h = 0;
        std::vector<uint8_t> pixels;
        bool visible = true;
        float opacity = 1.0f;
        int blendMode = 0;
        float offsetX = 0, offsetY = 0;
    };
    
    std::vector<LayerSnapshot> layers;
    int activeLayerIdx = 0;
    int canvasW = 0, canvasH = 0;
    
    // 选区状态
    bool hasSelection = false;
    std::vector<uint8_t> selectionMask;
    int selW = 0, selH = 0;
    
    // 占用内存估算
    size_t memorySize() const {
        size_t total = sizeof(*this);
        for (auto& l : layers) total += l.pixels.size();
        total += selectionMask.size();
        return total;
    }
};

class HistoryManager {
public:
    HistoryManager() = default;
    
    void clear() {
        m_snapshots.clear();
        m_currentIdx = -1;
    }
    
    // 保存当前状态快照
    void pushSnapshot(const EditorContext& ctx);
    
    // 撤销：恢复到前一个快照
    bool undo(EditorContext& ctx);
    
    // 重做：恢复到后一个快照
    bool redo(EditorContext& ctx);
    
    bool canUndo() const { return m_currentIdx > 0; }
    bool canRedo() const { return m_currentIdx >= 0 && m_currentIdx < (int)m_snapshots.size() - 1; }
    
    int snapshotCount() const { return (int)m_snapshots.size(); }
    int currentIdx() const { return m_currentIdx; }
    
    // 内存限制（字节），超出时裁剪最旧的快照
    void setMemoryLimit(size_t bytes) { m_memoryLimit = bytes; }
    
private:
    std::vector<Snapshot> m_snapshots;
    int m_currentIdx = -1;
    size_t m_memoryLimit = 256 * 1024 * 1024; // 256MB 默认上限
    
    void enforceMemoryLimit();
    Snapshot captureSnapshot(const EditorContext& ctx);
    void restoreSnapshot(const Snapshot& snap, EditorContext& ctx);
};

// 全局接口（在 editor_core.cpp 中实现）
void pushHistorySnapshot();
bool undoHistory();
bool redoHistory();
bool canUndo();
bool canRedo();

} // namespace editor
