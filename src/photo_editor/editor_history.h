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
        // (#3052) 继承目标histId(undo/redo保留); 快照对=派生态不持久化,
        // 恢复后保持0=下次sync重新初始化不拷贝(数据已在层里)
        uint32_t inheritId = 0;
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
        float fccOffX=0,fccOffY=0;   // (#3046) offset偏移(undo/redo保留)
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
        // (#3067 F5 SMIL参数集) 样条keySplines/循环/叠加随层快照
        float frameSpline[4]={0.f,0.f,1.f,1.f};
        int frameRepeat=-1;
        int frameAdditive=0;
        int frame=-1;         // (#2974) 帧归属(undo/redo保留, 帧组身份)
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
        // (#2951/#2952 同源架构) 瞬态基线字段随快照恢复: undo/redo 重建 Layer 若
        // 丢失 → PDF 对象层跳过失效(重影回退)、pageBgStratum 丢失(惰性背景断裂)。
        // (#2952) textFullBake 已删除: 文本会话谓词=EditorContext::pageBgRmApplied
        // (按页删除集, 不属图层态, 由 rebake 对账自愈)。
        bool pdfImage=false;
        bool pdfImgEdited=false;
        double pdfImgBaseOffX=0, pdfImgBaseOffY=0;
        double pdfImgBaseScaleX=1, pdfImgBaseScaleY=1;
        double pdfImgBaseRot=0;
        bool pdfObjLayer=false;
        uint64_t pdfCurveBaseSig=0;
        std::vector<int> pdfObjIdx;   // (#2952 D3/R4) 对象层锚点(恢复后 resync 依赖)
        std::string pdfObjSegs;       // (#2968) 合并curve层段表(快照恢复不丢→保存可透传)
        bool pageBgStratum=false;
        // (#2955) 惰性像素源(工程ZIP条目名, 瞬态): pixels 空+lazySrc 非空=数据未
        // 载入; undo/redo 恢复保持惰性态(物化全零不落 pixels, 保存走透传)。
        std::string lazySrc;

    };
    std::vector<LayerSnap> layers;
    int activeLayerIdx=0, canvasW=0, canvasH=0;
    uint64_t seq=0;   // (#2952 R8) 全局操作序列号(与文本步比较决定 undo/redo 时序)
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

// (#2952 R8) 文本增量操作步(禁止像素快照): 目标项 + 前后全量项态(文字+参数+框
// 几何), 含结构步(新建项/删除项/新建文本层)。层按 histId 定位(索引随栈序漂移)。
struct TextOpRec {
    uint32_t layerHistId = 0;
    int item = -1;
    bool isNew = false;      // 新建项(undo=删该项)
    bool isDelete = false;   // 删除项(undo=按 newState 恢复到原位)
    bool newLayer = false;   // 新建文本层+首项(undo=删层)
    std::string layerName;   // newLayer: 层名
    int layerPage = -1;      // newLayer: 页归宿
    fccedit::TextItem oldState, newState;
    uint64_t seq = 0;        // 全局序列号(与图层快照同步)
};

class HistoryManager {
public:
    void pushSnapshot(const EditorContext& ctx);
    // (#2952 R8) 文本步入栈: 同项连续编辑并入当前步(coalesce, 一次编辑=一次 undo);
    // 新步截断两栈的 redo 尾部(与快照 push 同语义)
    void pushTextOp(const TextOpRec& op);
    // (#2952 R7) 撤销刚入栈的"新建项"步(Esc 删除未修改新文本 = 历史不留痕)
    bool popTextOp(uint32_t layerHistId, int item);
    bool undo(EditorContext& ctx);
    bool redo(EditorContext& ctx);
    // (#2952 R8) 可回退/可重做 = 文本栈或快照栈任一有可用步
    bool canUndo() const { return m_textIdx >= 0 || m_currentIdx > 0; }
    bool canRedo() const { return (m_textIdx + 1 < (int)m_textOps.size()) ||
                                   (m_currentIdx >= 0 && m_currentIdx < (int)m_snapshots.size() - 1); }
    void clear() { m_snapshots.clear(); m_currentIdx = -1; m_textOps.clear(); m_textIdx = -1; m_baseOff = 0; }
    // 测试/调试接口
    size_t snapshotCount() const { return m_snapshots.size(); }
    size_t snapshotMemoryAt(int i) const { return m_snapshots[i].memorySize(); }
    // (#3322) 历史总字节(预算口径, 共享块只计唯一持有方)
    size_t historyBytes() const;
    // (#2952 R8) 文本栈观测(验收断言: 文字编辑不入像素快照)
    size_t textOpCount() const { return m_textOps.size(); }
    int textAppliedIdx() const { return m_textIdx; }
    // 获取当前快照中的曲线 (供UI层恢复overlay曲线)
    const CurveSnap* currentCurveSnap() const;
    // 物化层全量数据(补丁→基准+replay)。mask=false→RGBA, true→单字节mask
    // 返回nullptr=全零层。无缓存(undo/redo低频, 物化开销可控)
    std::shared_ptr<const std::vector<uint8_t>>
    materialize(int snapIdx, int layerIdx, bool mask) const;
private:
    void restoreLayers(EditorContext& ctx, int snapIdx);
    // (#3322 refine3项21b) 预算逐出: 丢最旧快照; 引用它的补丁层先物化为
    // 全量锚(共享块)保全 — undo 深度从最旧侧收缩, 新步不受影响
    void evictOldest();
    std::vector<Snapshot> m_snapshots;
    int m_currentIdx = -1;
    // (#3322) 被逐出快照数(绝对快照号 = 向量下标 + m_baseOff; 补丁链 prevIdx
    // 存绝对号, 逐出后无需全栈改写)
    int m_baseOff = 0;

    // (#2952 R8) 文本增量操作栈: {item, oldText/newText, oldParams/newParams}
    // (+新建/删除项、新建文本层的结构步)。与图层快照共用全局序列号 m_seq,
    // undo/redo 取序列号更大的步 = 严格时间序; 文字编辑不再拍全层像素。
    std::vector<TextOpRec> m_textOps;
    int m_textIdx = -1;             // 已应用的最后文本步(-1=无)
    uint64_t m_seq = 0;             // 全局操作序列号(快照与文本步同步递增)
};

void pushHistorySnapshot();
// (#2952 R8) 文本增量历史步入栈(文字+参数, 禁止像素快照)
void pushTextHistory(const TextOpRec& op);
// (#2952 R7) 弹出刚入栈的"新建项"步(Esc 删除未修改新文本 = 历史不留痕)
bool popTextHistory(uint32_t layerHistId, int item);
// (#2952 R8) 文本步数(验收断言/诊断)
size_t textHistoryCount();
int textHistoryAppliedIdx();   // 已应用的最后文本步(-1=无)
size_t historySnapshotCount(); // (#2952 R8 验收) 像素快照数(文字编辑不得增加)
size_t historyMemoryBytes();   // (#3322) undo 历史总字节(预算口径, 诊断/验收)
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
