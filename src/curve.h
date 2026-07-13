#pragma once

#include "imgui.h"
#include <string>
#include <vector>
#include <unordered_map>
#include <cmath>

// ============================================================================
// curve.h — 曲线框标注 + 果冻柔体物理
//
// 包含：
//   1. BezierCurve / OverlayState — 闭合贝塞尔曲线框，交互状态，JSON持久化
//   2. SoftBody / SoftBodySim — 阻尼弹簧质点，拖动图片时产生果冻变形
//   3. 坐标转换 — 归一化图像坐标 ↔ 屏幕坐标
//   4. 曲线拟合/生成 — 手绘路径等弧长重采样、圆形检测、Catmull-Rom采样
//   5. 渲染 — ImGui DrawList 绘制曲线框和控制点
// ============================================================================

// ============================================================================
// 曲线框数据结构
// ============================================================================

struct BezierCurve {
    // 锚点：归一化图像坐标 [0,1]²
    std::vector<ImVec2> anchors;

    bool empty() const { return anchors.empty(); }
    size_t size() const { return anchors.size(); }
};

// ============================================================================
// OverlayState: 曲线框管理器 + 交互状态 + JSON持久化
// ============================================================================

struct OverlayState {
    // 按图片绝对路径索引的曲线集
    std::unordered_map<std::string, std::vector<BezierCurve>> imageCurves;

    // 按图片绝对路径索引的旋转角度（由 ViewerState 拥有，此处仅持有指针）
    std::unordered_map<std::string, int>* rotations = nullptr;

    // 当前图片路径
    std::string currentImage;

    // 可见性
    bool visible = false;

    // 绘制状态（右键拖拽手绘）
    bool isDrawing = false;
    std::vector<ImVec2> drawPoints;  // 拖拽期间的屏幕坐标

    // 控制点拖拽状态（左键拖拽锚点）
    bool isDraggingPoint = false;
    int dragCurveIdx = -1;
    int dragAnchorIdx = -1;

    // Alt+拖拽：移动整条曲线
    bool isDraggingCurve = false;
    ImVec2 dragCurveLastNorm;  // 上一次归一化鼠标位置，用于增量计算

    // 悬停的控制点（视觉反馈）
    int hoverCurveIdx = -1;
    int hoverAnchorIdx = -1;

    // --- Undo/Redo (Memento 模式) ---
    // 记录当前图片的曲线快照历史，切换图片时清空
    std::vector<std::vector<BezierCurve>> undoStack;
    std::vector<std::vector<BezierCurve>> redoStack;
    static const size_t MAX_UNDO = 50;

    // --- 剪贴板 (跨图片复制/粘贴) ---
    std::vector<BezierCurve> clipboard;

    // --- API ---

    std::vector<BezierCurve>& currentCurves() { return imageCurves[currentImage]; }
    const std::vector<BezierCurve>& currentCurves() const {
        static const std::vector<BezierCurve> empty;
        auto it = imageCurves.find(currentImage);
        return it != imageCurves.end() ? it->second : empty;
    }

    void setCurrentImage(const std::string& path);
    bool addCurveFromFreehand(const std::vector<ImVec2>& normalizedPoints, int numAnchors);
    void deleteCurrentCurves();
    void deleteCurve(int curveIdx);
    void toggleVisible() { visible = !visible; }

    // Undo/Redo
    void pushUndo();  // 修改前快照当前曲线状态
    bool undo();
    bool redo();
    void clearUndoRedo() { undoStack.clear(); redoStack.clear(); }

    // 复制/粘贴/剪切
    void copyCurves();   // 复制悬停曲线（无悬停则复制全部）到剪贴板
    bool pasteCurves(const ImVec2& mouseNorm);  // 粘贴剪贴板曲线，中心偏移到鼠标位置
    void cutCurves();    // 剪切悬停曲线（无悬停则剪切全部）
    void load(const std::string& imagePath);
    void save(const std::string& imagePath) const;
    // 内部方法: .icc.json 持久化
    void saveToJson(const std::string& imagePath) const;
    void loadFromJson(const std::string& imagePath);

    void resetInteraction() {
        isDrawing = false;
        drawPoints.clear();
        isDraggingPoint = false;
        isDraggingCurve = false;
        dragCurveIdx = -1;
        dragAnchorIdx = -1;
        hoverCurveIdx = -1;
        hoverAnchorIdx = -1;
    }
};

extern OverlayState g_overlay;

// ============================================================================
// 坐标转换
// ============================================================================

ImVec2 normalizedToScreen(const ImVec2& npos, float centerX, float centerY,
                          float dispW, float dispH, float rotationDeg);

ImVec2 screenToNormalized(const ImVec2& spos, float centerX, float centerY,
                          float dispW, float dispH, float rotationDeg);

// ============================================================================
// 曲线拟合/生成
// ============================================================================

std::vector<ImVec2> fitAnchors(const std::vector<ImVec2>& path, int numAnchors);

std::vector<ImVec2> circleAnchors(const ImVec2& p0, const ImVec2& p1, int numAnchors,
                                   float dispW, float dispH);

bool isApproximatelyLinear(const std::vector<ImVec2>& path, float aspectThreshold,
                           ImVec2& outStart, ImVec2& outEnd);

// ============================================================================
// Catmull-Rom 样条
// ============================================================================

ImVec2 catmullRom(const ImVec2& p0, const ImVec2& p1, const ImVec2& p2, const ImVec2& p3, float t);

std::vector<ImVec2> sampleClosedCurve(const std::vector<ImVec2>& anchors, int segmentsPerArc);

// ============================================================================
// 渲染
// ============================================================================

void drawOverlay(ImDrawList* dl, float centerX, float centerY,
                 float dispW, float dispH, float rotationDeg,
                 float mouseX, float mouseY, float grabRadius);

bool findNearestAnchor(float mouseX, float mouseY, float centerX, float centerY,
                       float dispW, float dispH, float rotationDeg, float grabRadius,
                       int& outCurveIdx, int& outAnchorIdx);
