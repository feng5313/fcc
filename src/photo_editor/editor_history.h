// ============================================================================
// fcc Photo Editor — Undo/Redo History
// editor_history.h / editor_history.cpp
// ============================================================================
#pragma once
#include "editor.h"
#include <vector>
#include <string>

namespace editor {

struct Snapshot {
    struct LayerSnap {
        std::string name; int w=0,h=0;
        std::vector<uint8_t> pixels;
        bool visible=true; float opacity=1.f; int blendMode=0;
        float offsetX=0,offsetY=0;
        float rotation=0;
        float scaleX=1.f,scaleY=1.f;
    };
    std::vector<LayerSnap> layers;
    int activeLayerIdx=0, canvasW=0, canvasH=0;
    bool hasSelection=false;
    std::vector<uint8_t> selectionMask; int selW=0, selH=0;
    size_t memorySize() const { size_t t=sizeof(*this); for(auto&l:layers)t+=l.pixels.size(); t+=selectionMask.size(); return t; }
};

class HistoryManager {
public:
    void pushSnapshot(const EditorContext& ctx);
    bool undo(EditorContext& ctx);
    bool redo(EditorContext& ctx);
    bool canUndo() const { return m_currentIdx > 0; }
    bool canRedo() const { return m_currentIdx >= 0 && m_currentIdx < (int)m_snapshots.size()-1; }
    void clear() { m_snapshots.clear(); m_currentIdx=-1; }
    void setMemoryLimit(size_t b) { m_memoryLimit = b; }
private:
    std::vector<Snapshot> m_snapshots;
    int m_currentIdx = -1;
    size_t m_memoryLimit = 256*1024*1024;
    void enforceMemoryLimit();
};

void pushHistorySnapshot();
bool undoHistory();
bool redoHistory();
bool canUndo();
bool canRedo();

} // namespace editor
