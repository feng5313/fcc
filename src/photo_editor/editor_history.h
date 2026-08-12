// ============================================================================
// fcc Photo Editor — 统一 Undo/Redo History
// 合并图片编辑(图层)和线框编辑(曲线)的历史
// 每次 push 同时快照图层+曲线, undo/redo 同时恢复两者
// ============================================================================
#pragma once
#include "editor.h"
#include <vector>
#include <string>

namespace editor {

// 曲线快照 (序列化锚点+物体属性, 不依赖OverlayState内部结构)
struct CurveSnap {
    struct Anchor { float x, y; };
    struct CurveData {
        std::vector<Anchor> anchors;
        int objectKind = 0; // ObjectKind 枚举值
        bool isRect = false; // 矩形线框标志
        bool inverted = false; // 反相线框标志
        // CurvePhysicsParams
        bool physActive = false;
        float massMult = 1.0f;
        float damping = 160.0f;
        float stiffness = 0.66f;
        float springK = 16.0f;
    };
    std::vector<CurveData> curves; // 每条曲线的完整数据
};

struct Snapshot {
    struct LayerSnap {
        std::string name; int w=0,h=0;
        std::vector<uint8_t> pixels;
        std::vector<uint8_t> eraseMask;
        bool visible=true; float opacity=1.f; int blendMode=0;
        float offsetX=0,offsetY=0;
        float rotation=0;
        float scaleX=1.f,scaleY=1.f;
        bool isMaskLayer=false;
        bool isCurveLayer=false;
        bool isTextMask=false;
        bool locked=false; // 锁定状态(原图默认锁定, 解锁后视为普通图层)
        // curve图层锚点: 每个子vector = 一条独立曲线
        std::vector<std::vector<CurveSnap::Anchor>> curveAnchors;
        // 每条曲线是否为矩形线框(与curveAnchors一一对应)
        std::vector<bool> curveIsRect;
        // 每条曲线是否为反相线框(与curveAnchors一一对应)
        std::vector<bool> curveInverted;
    };
    std::vector<LayerSnap> layers;
    int activeLayerIdx=0, canvasW=0, canvasH=0;
    bool hasSelection=false;
    std::vector<uint8_t> selectionMask; int selW=0, selH=0;
    // 曲线快照 (overlay曲线, 非curve图层)
    CurveSnap overlayCurves;
    bool hasOverlayCurves=false;

    size_t memorySize() const {
        size_t t=sizeof(*this);
        for(auto&l:layers){t+=l.pixels.size(); t+=l.eraseMask.size();}
        t+=selectionMask.size();
        return t;
    }
};

class HistoryManager {
public:
    void pushSnapshot(const EditorContext& ctx);
    bool undo(EditorContext& ctx);
    bool redo(EditorContext& ctx);
    bool canUndo() const { return m_currentIdx > 0; }
    bool canRedo() const { return m_currentIdx >= 0 && m_currentIdx < (int)m_snapshots.size()-1; }
    void clear() { m_snapshots.clear(); m_currentIdx=-1; }
    // 获取当前快照中的曲线 (供UI层恢复overlay曲线)
    const CurveSnap* currentCurveSnap() const;
private:
    std::vector<Snapshot> m_snapshots;
    int m_currentIdx = -1;
};

void pushHistorySnapshot();
bool undoHistory();
bool redoHistory();
bool canUndo();
bool canRedo();
void clearHistory();

// undo/redo恢复后的保护标志: 恢复后设置, UI层读取后清除
// 用于跳过一帧的curve-layer sync, 防止undo后的曲线数量变化被误判为用户新增/删除曲线
bool isHistoryJustRestored();
void clearHistoryRestoredFlag();

} // namespace editor
