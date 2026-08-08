#pragma once
// ============================================================================
// fcc Photo Editor — Core State Machine & Editor Context
// 
// 编辑器状态机：管理进入/退出编辑模式、当前工具、当前图层、历史记录
// 编辑器在 fcc 的 DX11 窗口内作为一个独立模式运行
// ============================================================================

#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include <functional>
#include <atomic>

// 前向声明
namespace render { class Backend; }

namespace editor {

// ============================================================================
// 工具类型
// ============================================================================
enum class Tool {
    None = 0,
    Brush,        // 画笔
    Eraser,       // 橡皮擦
    Fill,         // 油漆桶填充
    Gradient,     // 渐变填充
    Text,         // 文字
    Eyedropper,   // 取色器
    SelectRect,   // 矩形选择
    SelectLasso,  // 套索选择
    SelectMagic,  // 魔术棒选择
    SelectEllipse,// 椭圆选择
    Move,         // 移动（图层/选区内容）
    Hand,         // 平移画布
    Zoom,         // 缩放画布
};

inline constexpr int kToolCount = (int)Tool::Zoom + 1;

// ============================================================================
// 编辑器运行模式（键鼠 / 触摸屏）
// ============================================================================
enum class InputMode {
    MouseTouch,   // 键鼠模式
    Touch,        // 触摸屏模式（手机/平板）
};

// ============================================================================
// 前向声明
// ============================================================================
struct Layer;
struct EditorContext;

// 选区蒙版：描述一个2D选择区域
struct Selection {
    int w = 0, h = 0;
    // 灰度蒙版：0=完全未选中, 255=完全选中, 中间值=羽化过渡
    // 尺寸与画布一致
    std::vector<uint8_t> mask;
    bool isEmpty = true;
    
    void reset(int canvasW, int canvasH);
    void clear();
    void selectAll(int canvasW, int canvasH);
    bool hasSelection() const { return !isEmpty; }
    // 获取某像素的选择强度 (0..1)
    float strengthAt(int x, int y) const;
};

// ============================================================================
// 图层：RGBA像素缓冲 + GPU纹理 + 合成属性
// ============================================================================
struct Layer {
    std::string name;
    int w = 0, h = 0;
    // CPU端像素缓冲 (RGBA, 预乘alpha)
    std::vector<uint8_t> pixels;
    // GPU纹理句柄 (render::TexHandle)
    uint32_t texHandle = 0;
    bool texDirty = true;      // 像素已修改，需要重新上传到GPU
    bool visible = true;
    float opacity = 1.0f;      // 0..1
    int blendMode = 0;         // 0=Normal, 1=Multiply, 2=Screen, 3=Overlay, ...
    float offsetX = 0, offsetY = 0; // 图层偏移（像素，相对画布原点）
    
    Layer() = default;
    Layer(const std::string& n, int width, int height);
    ~Layer();
    
    // 创建/重建像素缓冲（清零透明）
    void resize(int width, int height);
    // 从RGBA数据加载
    void loadFromRGBA(const uint8_t* rgba, int width, int height);
    // 获取像素指针（行起始）
    uint8_t* rowPtr(int y);
    const uint8_t* rowPtr(int y) const;
    // 上传到GPU（如果dirty）
    void uploadTexture();
    // 释放GPU纹理
    void releaseTexture();
    // 深拷贝
    std::unique_ptr<Layer> clone() const;
};

// ============================================================================
// 混合模式枚举
// ============================================================================
enum BlendMode {
    BlendNormal = 0,
    BlendMultiply,
    BlendScreen,
    BlendOverlay,
    BlendDarken,
    BlendLighten,
    BlendColorDodge,
    BlendColorBurn,
    BlendSoftLight,
    BlendHardLight,
    BlendDifference,
    BlendExclusion,
    BlendHue,
    BlendSaturation,
    BlendColor,
    BlendLuminosity,
    BlendCount
};

// 合成：把所有可见图层合成到一个RGBA缓冲
void compositeLayers(const std::vector<std::unique_ptr<Layer>>& layers,
                     int canvasW, int canvasH,
                     uint8_t* outRGBA);

// ============================================================================
// 编辑器上下文 — 全局唯一实例
// ============================================================================
struct EditorContext {
    // 运行状态
    bool active = false;           // 编辑器是否激活
    
    // 画布
    int canvasW = 0;               // 画布宽度（像素）
    int canvasH = 0;               // 画布高度（像素）
    
    // 图层
    std::vector<std::unique_ptr<Layer>> layers;
    int activeLayerIdx = 0;         // 当前编辑的图层索引
    
    // 视图变换（编辑器画布视图，与 fcc viewer 独立）
    float viewScale = 1.0f;         // 缩放
    float viewOffsetX = 0;          // 偏移
    float viewOffsetY = 0;
    float viewRotation = 0;         // 旋转角度
    
    // 当前工具
    Tool currentTool = Tool::Brush;
    
    // 输入模式
    InputMode inputMode = InputMode::MouseTouch;
    
    // 选区
    Selection selection;
    
    // 画笔参数
    struct BrushParams {
        float size = 20.0f;         // 直径（像素）
        float hardness = 0.8f;      // 硬度 0..1
        float opacity = 1.0f;       // 不透明度 0..1
        float flow = 1.0f;          // 流量 0..1
        float spacing = 0.25f;      // 间距（相对直径）
        uint8_t color[4] = {0, 0, 0, 255}; // RGBA
        bool smooth = true;         // 平滑笔触
    } brush;
    
    // 渐变参数
    struct GradientParams {
        uint8_t color1[4] = {255, 255, 255, 255};
        uint8_t color2[4] = {0, 0, 0, 255};
        int type = 0;  // 0=Linear, 1=Radial, 2=Angle
    } gradient;
    
    // 文字参数
    struct TextParams {
        std::string text;
        float fontSize = 32.0f;
        std::string fontName;
        uint8_t color[4] = {0, 0, 0, 255};
        bool bold = false;
        bool italic = false;
    } textParams;
    
    // 填充参数
    struct FillParams {
        float tolerance = 32.0f;    // 颜色容差 0..255
        bool contiguous = true;     // 连续填充
    } fillParams;
    
    // 魔术棒参数
    struct MagicWandParams {
        float tolerance = 32.0f;
        bool contiguous = true;
        float feather = 0.0f;       // 羽化半径（像素）
    } magicWand;
    
    // 羽化参数
    float selectionFeather = 0.0f;  // 选区羽化半径
    
    // 原始图片源路径
    std::string sourceImagePath;
    
    // 自动备份
    std::string backupDir;
    double lastBackupTime = 0;
    bool backupDirty = false;
    
    // 合成纹理脏标志（仅在图层变化时重新合成，不是每帧）
    bool compositeDirty = true;
    
    // 延迟加载路径（enterEditor设置，ensureEditorInitialized消费）
    std::string pendingImagePath;
    
    // ====== 方法 ======
    
    Layer* activeLayer();
    Layer* backgroundLayer();  // 底层（原始图片）
    
    // 添加图层
    Layer* addLayer(const std::string& name, int w = 0, int h = 0);
    Layer* addLayerFromRGBA(const std::string& name, const uint8_t* rgba, int w, int h);
    // 删除图层
    void deleteLayer(int idx);
    // 复制图层
    Layer* duplicateLayer(int idx);
    // 合并可见图层到新图层
    void mergeVisible();
    // 向下合并
    void mergeDown(int idx);
    // 移动图层顺序
    void moveLayer(int fromIdx, int toIdx);
    
    // 获取合成后的预览纹理（仅在需要时重新合成）
    uint32_t getCompositeTexture();
    
    // 标记合成纹理需要更新
    void markCompositeDirty() { compositeDirty = true; }
    
    // 标记需要重新渲染
    void markDirty();
    
    // 屏幕坐标 ↔ 画布坐标 转换
    // screenX/screenY: ImGui屏幕坐标
    // 返回: canvasX/canvasY 像素坐标（可能超出画布范围）
    void screenToCanvas(float screenX, float screenY, float& canvasX, float& canvasY) const;
    void canvasToScreen(float canvasX, float canvasY, float& screenX, float& screenY) const;
    
    // 获取画布在屏幕上的显示区域
    void getCanvasScreenRect(float& x, float& y, float& w, float& h) const;
    
    // 屏幕尺寸（由外部设置）
    float screenW_val() const;
    float screenH_val() const;
    
    // 初始化画布
    void initCanvas(int w, int h);
    
    // 从RGBA数据创建初始画布
    void loadFromRGBA(const uint8_t* rgba, int w, int h, const std::string& sourcePath);
};

// 全局编辑器实例
EditorContext& editorCtx();

// ============================================================================
// 编辑器生命周期
// ============================================================================

/// 进入编辑模式（从图片浏览器右键菜单调用）
/// sourcePath: 原始图片路径，用于加载初始图像
/// 立即设置active=true，实际解码在updateEditor中延迟完成
bool enterEditor(const std::string& sourcePath);

/// 延迟初始化完成检查（在updateEditor中调用）
bool ensureEditorInitialized();

/// 退出编辑模式，返回图片浏览器
void exitEditor();

/// 编辑器是否激活
bool isEditorActive();

/// 每帧调用：更新编辑器逻辑 + 渲染UI
void updateEditor();

/// 检查编辑器是否消费输入（激活时应阻止 fcc 的正常输入处理）
bool editorConsumesInput();

/// 编辑器UI渲染（在ImGui帧内调用）
void renderEditorUI();

/// 保存编辑结果（覆盖原图或另存）
bool editorSave(bool saveAs = false);

/// 取消编辑，丢弃更改
void editorCancel();

} // namespace editor
