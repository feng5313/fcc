#pragma once
// ============================================================================
// engine/ui_context.h — 输入事件与帧绘制上下文(§3.2 最小签名集, 冻结评审项)
//
// InputEvent: onInput 最小载荷(键/鼠标/滚轮/文本四类, ImGui 事件源)。
// UiContext : onDraw 帧上下文(渲染域最小依赖; ImGuiIO 前置声明, 核心
//             不强依赖 imgui 头)。
// ============================================================================
#include <cstdint>

struct ImGuiIO;   // imgui.h 前置声明(结构体可前向)

namespace engine {

struct InputEvent {
    enum class Type { Key, Mouse, Wheel, Text } type = Type::Key;
    int key = 0, button = 0;
    float x = 0, y = 0;            // 位置(鼠标/滚轮: 逻辑坐标; 文本: 未用)
    float dx = 0, dy = 0;          // 增量(滚轮: 滚动量; 鼠标: 移动量; 键: 未用)
    uint32_t mods = 0;             // 修饰键位(ctrl/shift/alt, ImGui 口径)
    uint32_t ch = 0;               // Text: UTF-32 码点
    bool down = false;             // Key/Mouse: true=按下, false=释放
};

struct UiContext {
    ImGuiIO* io = nullptr;         // ImGuiIO(可空: 无 UI 上下文的域)
    float dt = 0;                  // 帧间隔秒
};

} // namespace engine
