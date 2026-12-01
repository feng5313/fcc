// ============================================================================
// fcc Photo Editor — 统一 Undo/Redo History
// 合并图片编辑(图层)和线框编辑(曲线)的历史
// 每次 push 同时快照图层+曲线, undo/redo 同时恢复两者
//
// 增量快照设计(笔划级脏矩形):
//  - Layer::changeRect 标记自上次push以来的变化区域(所有写入点负责mark)
//  - pushSnapshot: 同层(histId对齐)+有变化 → 只存补丁区域(新值)
//      补丁基准: prevIdx=-1(新层,空基准) 或 上一快照同位置层
//  - undo/redo: restoreLayers 对补丁层递归物化(基准+replay链, 深度≤kMaxChain)
//  - 无变化层: 与基准共享数据块(零拷贝); 全零层: null表示
// ============================================================================
#pragma once
#include "editor.h"
#include <vector>
#include <string>
#include <memory>

namespace editor {

// 曲线快照 (序列化锚点+物体属性, 不依赖OverlayState内部结构)
struct CurveSnap {
    struct Anchor { float x, y; };
    struct CurveData {
        std::vector<Anchor> anchors;
        int objectKind = 0; // ObjectKind 枚举值
        bool isRect = false; // 矩形线框标志
        bool inverted = false; // 反相线框标志
        bool open = false;     // (#2820/#13997) 非闭合曲线(Alt画线)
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
        // 图层稳定身份(跨快照对齐; 0=未跟踪, 视为不可对齐)
        uint32_t histId = 0;
        // 数据表示:
        //  fullValid=true  → 全量锚: pixels/eraseMask为整层数据(null=全零)
        //  fullValid=false → 补丁: px0..py1区域数据 + prevIdx基准
        //      prevIdx=-1: 空基准(新层首推, 基准视为全零)
        //      prevIdx>=0: 基准=m_snapshots[prevIdx].layers[layerIdx]
        //      物化(undo/redo) = 基准物化 + 补丁replay
        std::shared_ptr<const std::vector<uint8_t>> pixels;    // 全量RGBA 或 补丁RGBA(紧凑行)
        std::shared_ptr<const std::vector<uint8_t>> eraseMask; // 全量mask 或 补丁mask(紧凑行)
        bool fullValid = true;
        int prevIdx = -1, layerIdx = -1;
        int px0=0,py0=0,px1=0,py1=0; // 补丁区域(含端点, 层坐标)
        bool pixelPatch=false;  // pixels字段为补丁
        bool maskPatch=false;   // eraseMask字段为补丁
        int chainDepth = 0;     // 补丁链深度(基准链长度, ≤kMaxChain)
        bool visible=true; float opacity=1.f; int blendMode=0;
        float offsetX=0,offsetY=0;
        float rotation=0;
        float scaleX=1.f,scaleY=1.f;
        bool isMaskLayer=false;
        bool isCurveLayer=false;
        bool isTextMask=false;
        bool locked=false; // 锁定状态(随图层持久化, 原图不再默认锁定)
        bool isImported=false; // 导入文件图层("合并图层"豁免, 结构原样保留)
        int page=-1;           // (#2944/#14960) 页面归宿(undo/redo保留, 与名称前缀一致)
        bool isTextLayer=false;                        // (#2947) 文本层身份(undo/redo保留)
        std::vector<fccedit::TextItem> textItems;      // (#2947) 可编辑项(undo/redo保留; pixels=烘焙缓存)
        EditorAdjustData adjust; // 每图层调色参数 (需求#2734-6, undo/redo保留)
        // 动画帧属性+帧级元数据(undo/redo保留)
        bool isAnimationFrame=false;
        float frameDelay=0.f;
        int frameInterp=0;
        std::vector<fcp::FcpMetadataItem> frameMetadata;
        // curve图层锚点: 每个子vector = 一条独立曲线
        std::vector<std::vector<CurveSnap::Anchor>> curveAnchors;
        // 每条曲线是否为矩形线框(与curveAnchors一一对应)
        std::vector<bool> curveIsRect;
        // 每条曲线是否为反相线框(与curveAnchors一一对应)
        std::vector<bool> curveInverted;
        // (#2820/#13997) 矢量图模式: 每曲线样式/非闭合标记/矢量标记 (与curveAnchors一一对应)
        std::vector<Layer::VectorStyle> curveStyles;
        std::vector<char> curveOpen;
        bool isVectorLayer = false;

    };
    std::vector<LayerSnap> layers;
    int activeLayerIdx=0, canvasW=0, canvasH=0;
    // 选中图层身份(undo/redo后按histId重映射恢复多选, 防索引错位残留)
    std::vector<uint32_t> selectedHistIds;
    bool hasSelection=false;
    std::vector<uint8_t> selectionMask; int selW=0, selH=0;
    // 曲线快照 (overlay曲线, 非curve图层)
    CurveSnap overlayCurves;
    bool hasOverlayCurves=false;

    // 内存估算: 共享数据块只在唯一持有时计入(近似实际占用)
    size_t memorySize() const {
        size_t t=sizeof(*this);
        for(auto&l:layers){
            if(l.pixels&&l.pixels.use_count()==1) t+=l.pixels->size();
            if(l.eraseMask&&l.eraseMask.use_count()==1) t+=l.eraseMask->size();
        }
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
    // 测试/调试接口
    size_t snapshotCount() const { return m_snapshots.size(); }
    size_t snapshotMemoryAt(int i) const { return m_snapshots[i].memorySize(); }
    // 获取当前快照中的曲线 (供UI层恢复overlay曲线)
    const CurveSnap* currentCurveSnap() const;
    // 物化层全量数据(补丁→基准+replay)。mask=false→RGBA, true→单字节mask
    // 返回nullptr=全零层。无缓存(undo/redo低频, 物化开销可控)
    std::shared_ptr<const std::vector<uint8_t>>
    materialize(int snapIdx, int layerIdx, bool mask) const;
private:
    void restoreLayers(EditorContext& ctx, int snapIdx);
    std::vector<Snapshot> m_snapshots;
    int m_currentIdx = -1;
};

void pushHistorySnapshot();
// (#2678) 无冲刷核心版: 异步笔画回读完成路径专用(公共版=先flush再core;
// flush内部再调公共版会无限递归)
void pushHistorySnapshotCore();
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
