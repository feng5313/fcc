#pragma once
// ============================================================================
// engine/ui_node.h — UI 域节点基类与基础控件 (refine-plan §3.2 L4 / P1)
//
// 模式(§2.2①): 声明树(retained) + ImGui 渲染(immediate) 混合 —
//   树结构/属性/事件 retained; 每帧 drawTree 深度优先遍历调 onDraw 内
//   ImGui 绘制。控件内部状态由 ImGui 保持, Node 层只持声明与数据绑定。
//
// 约定:
//   - UI 面板树挂 "/world/ui" 子树; 主循环渲染段经 engine::uiDrawAll 遍历;
//   - label = i18n key, 渲染时自动 _(key) 翻译(六语言零改动);
//   - labelId() = "label###<id>"(§6 ImGui ID 稳定性规范: name+id 后缀);
//   - 值控件本地 value 属性 + "changed" 信号(P2 再接目标属性路径绑定);
//   - UiWindow 吸附走 psnap::Ctx(既有资产 #2603, snap() 暴露)。
//
// 线程: 仅主线程(ImGui 帧内)。
// ============================================================================
#include <string>
#include <vector>

#include "imgui.h"

#include "node.h"
#include "panel_snap.h"   // UiWindow 吸附(psnap::Ctx 既有资产 #2603)

namespace engine {

// i18n 入口(实现侧由 ui_node.cpp 绑定到 _(); 单测可替换) —— 见 ui_node.cpp
using I18nFn = const char* (*)(const char* key);
void uiSetI18n(I18nFn fn);
const char* uiTr(const char* key);

class UiNode : public Node {
public:
    const char* className() const override { return "UiNode"; }
    UiNode* asUiNode() override { return this; }

    // ---- 布局属性(rect: x/y/w/h; visible/enabled) ----
    float x() const { return x_; }
    float y() const { return y_; }
    // label: i18n key
    std::string label;

    // 稳定 ImGui ID: "label###<objId>"(同 label 多实例不撞 ID)
    std::string labelId() const;

    // 子树深度优先绘制(父容器上下文内调用; UiWindow 的 Begin/End 由自身负责)
    void drawTree(UiContext& ctx);

protected:
    UiNode();
    float x_ = 0, y_ = 0, w_ = 0, h_ = 0;
    bool selfVisible_ = true;
    bool enabled_ = true;
};

// ---- UiWindow: 浮动窗口容器(psnap 吸附) ----
class UiWindow : public UiNode {
public:
    const char* className() const override { return "UiWindow"; }
    UiWindow();

    // open=false 时发 "closed" 信号(外部可订阅); visible 属性仍控制绘制
    bool open() const { return open_; }
    psnap::Ctx& snap() { return snap_; }

    void onDraw(UiContext& ctx) override;

protected:
    bool open_ = true;
    int winFlags_ = 0;              // ImGuiWindowFlags
    psnap::Ctx snap_;
    psnap::OpenCfg snapCfg_;
    bool snapEnabled_ = true;       // 关闭=自由窗口
    std::string title_;             // 空=label
    std::string snapKeyBuf_;        // psnap persistKey 稳定存储(勿用临时串:
                                    //   frame() 会把 cfg.name 存入 s.persistKey
                                    //   跨帧使用, 栈指针=UAF)
};

// ---- UiLabel: 文本 ----
class UiLabel : public UiNode {
public:
    const char* className() const override { return "UiLabel"; }
    UiLabel();
    void onDraw(UiContext& ctx) override;
    std::string text;               // 支持多行
};

// ---- UiButton: 按钮(clicked 信号) ----
class UiButton : public UiNode {
public:
    const char* className() const override { return "UiButton"; }
    UiButton();
    void onDraw(UiContext& ctx) override;
};

// ---- UiCheckbox ----
class UiCheckbox : public UiNode {
public:
    const char* className() const override { return "UiCheckbox"; }
    UiCheckbox();
    void onDraw(UiContext& ctx) override;
    // 指针绑定: 外部变量直连(零开销, 读写不经拷贝); bind 后 value 属性
    // 的 get/set 同步转发 — P2 EmitterNode 属性化同机制
    void bindBool(bool* p) { pBool_ = p; }
    bool value = false;
private:
    bool* pBool_ = nullptr;
};

// ---- UiSlider: float/int 滑条 ----
class UiSlider : public UiNode {
public:
    const char* className() const override { return "UiSlider"; }
    UiSlider();
    void onDraw(UiContext& ctx) override;
    void bindFloat(float* p) { pFloat_ = p; }
    void bindInt(int* p) { pInt_ = p; }       // int 滑条(步进语义由 step 控制)
    float value = 0;
    float minV = 0, maxV = 1;
    int step = 0;                             // >0 且 bindInt: 整数步进格式
    std::string format = "%.3f";
private:
    float* pFloat_ = nullptr;
    int* pInt_ = nullptr;
};

// ---- UiCombo: 下拉(items 空白分隔 或 itemsVec; index 属性) ----
class UiCombo : public UiNode {
public:
    const char* className() const override { return "UiCombo"; }
    UiCombo();
    void onDraw(UiContext& ctx) override;
    std::vector<std::string> items;     // 每项为 i18n key
    int index = 0;
    void bindInt(int* p) { pInt_ = p; } // 选中索引外部绑定
private:
    int* pInt_ = nullptr;
};

// ---- UiColorEdit: 颜色编辑(RGBA) ----
class UiColorEdit : public UiNode {
public:
    const char* className() const override { return "UiColorEdit"; }
    UiColorEdit();
    void onDraw(UiContext& ctx) override;
    float color[4] = {1, 1, 1, 1};
};

// ---- UiCollapsing: 折叠区容器 ----
class UiCollapsing : public UiNode {
public:
    const char* className() const override { return "UiCollapsing"; }
    UiCollapsing();
    void onDraw(UiContext& ctx) override;
    bool defaultOpen_ = true;
};

// ---- UiCustomWidget: 自绘交互元素基类(十字星图标等, P2 落地具体实现) ----
class UiCustomWidget : public UiNode {
public:
    const char* className() const override { return "UiCustomWidget"; }
    // onDraw 重写即得任意自绘(watchdog badge 型); 派生类经 ClassDB 注册
};

// 引擎内建 UI 类注册(registerBuiltins 之外的第二批, ui_node.cpp 提供)
void registerUiBuiltins();

} // namespace engine
