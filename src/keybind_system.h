// ============================================================================
// fcc Key/Mouse Binding System
// 参考 Blender 的按键自定义系统：
// - 每个操作(Action)可以有多个按键/鼠标绑定
// - 操作说明足够详细，起到帮助作用
// - 持久化到 fcc.json
// - F1固定绑定设置界面，不可修改
// ============================================================================
#pragma once
#include <string>
#include <vector>
#include <functional>
#include <unordered_map>

// Input types (#3049 序3: 扩展为通用输入方式 — 原有 Keyboard/Mouse/Wheel 数值
// 不变, 已持久化的 fcc.json 绑定零迁移)
enum class BindInputType {
    Keyboard,  // 键盘按键
    Mouse,     // 鼠标按键(按下语义)
    Wheel,     // 滚轮
    Gesture,   // 鼠标手势: 点击/双击/长按/拖动(input_core 状态机判定)
    Pen,       // 手写笔手势(带压感设备, 同手势码)
    Touch,     // 触摸手势(多点触控, 同手势码)
    Gamepad,   // 手柄按键(预留: key=按钮索引)
};

// 手势码 — BindInputType::Gesture/Pen/Touch 的 key 高3位; 与 input_core
// EvType{Click,DoubleClick,LongPressBegin,DragBegin} 语义一一对应。
#define FCC_GESTURE_CLICK       1   // 按下→无位移→抬起(短按)
#define FCC_GESTURE_DOUBLECLICK 2   // 系统双击时限内两次点击
#define FCC_GESTURE_LONGPRESS   3   // 按住不动超时(不位移, 与拖动互斥)
#define FCC_GESTURE_DRAG        4   // 按下→位移超过阈值

// key = (手势码 << 3) | 鼠标键索引(0左/1右/2中; 笔与触摸恒0)
#define FCC_GESTURE_KEY(g, btn) (((g) << 3) | ((btn) & 7))
#define FCC_GESTURE_OF(code)    ((code) >> 3)
#define FCC_GESTURE_BTN(code)   ((code) & 7)

// Modifier flags
enum BindModifier : int {
    BIND_MOD_NONE  = 0,
    BIND_MOD_CTRL  = 1 << 0,
    BIND_MOD_SHIFT = 1 << 1,
    BIND_MOD_ALT   = 1 << 2,
};

// Extended key codes for media keys (beyond GLFW range)
// These use VK codes directly with 0x1000 offset to avoid collision
#define FCC_KEY_MEDIA_PLAY_PAUSE  0x1100  // VK_MEDIA_PLAY_PAUSE
#define FCC_KEY_MEDIA_PREV_TRACK  0x1101  // VK_MEDIA_PREV_TRACK
#define FCC_KEY_MEDIA_NEXT_TRACK  0x1102  // VK_MEDIA_NEXT_TRACK
#define FCC_KEY_VOLUME_UP         0x1103  // VK_VOLUME_UP
#define FCC_KEY_VOLUME_DOWN       0x1104  // VK_VOLUME_DOWN
#define FCC_KEY_VOLUME_MUTE       0x1105  // VK_VOLUME_MUTE

// Wheel direction codes (used as 'key' value with BindInputType::Wheel)
#define FCC_WHEEL_UP    1    // 滚轮向上滚动
#define FCC_WHEEL_DOWN  -1   // 滚轮向下滚动

// A single binding: input type + key/button + modifiers
struct KeyBinding {
    BindInputType inputType;
    int key;          // GLFW key code or mouse button
    int modifiers;    // BindModifier flags
    std::string action;   // action name this binding triggers
    std::string description;  // human-readable description
};

// Action definition
struct ActionDef {
    std::string name;        // unique action name (English key)
    std::string description; // detailed description for help
    std::string category;    // for grouping in UI
    bool fixedBinding;       // true = cannot rebind (e.g. F1)
    bool hidden = false;     // true = 键鼠设置UI不显示(仍注册: 已有绑定
                             // /isKnownUIAction/debug-server自动化可用)
};

class KeyBindSystem {
public:
    static KeyBindSystem& instance();

    // Initialize with default bindings
    void init();

    // Load/save from fcc.json (the "keybindings" section)
    void loadFromJson(const std::string& jsonPath);
    void saveToJson(const std::string& jsonPath);

    // Get all actions
    const std::vector<ActionDef>& actions() const { return m_actions; }

    // Get all bindings
    const std::vector<KeyBinding>& bindings() const { return m_bindings; }

    // Find all actions matching a key press (one key can trigger multiple actions)
    // Returns vector of action names (may be empty)
    std::vector<std::string> findActions(BindInputType type, int key, int modifiers) const;

    // Convenience: find first action (for backward compat / single-action cases)
    std::string findAction(BindInputType type, int key, int modifiers) const;

    // Find the first shortcut string for an action name (e.g., "toggle_settings" → "F10")
    // Returns "" if no binding found
    std::string shortcutForAction(const std::string& action) const;

    // Find shortcut by action description/label (e.g., "切换预览条" → "Enter")
    // Useful for plugin menu items where label is known but action_id is not
    // Returns "" if no matching action or binding found
    std::string shortcutForLabel(const std::string& label) const;

    // Check how many actions share this binding combination
    int countActionsForKey(BindInputType type, int key, int modifiers) const;

    // Add/remove binding for an action
    void addBinding(const KeyBinding& b);
    void removeBinding(int index);
    void clearBindingsForAction(const std::string& action);

    // (#3399) 恢复某类别默认绑定(键鼠UI每类别「恢复默认」按钮)
    void restoreCategoryDefaults(const std::string& category);

    // Check if a binding is fixed (cannot be removed)
    bool isFixedBinding(const std::string& action) const;

    // Check if a binding combination conflicts with another action
    // Returns the action name that conflicts, or empty string if no conflict
    std::string checkConflict(BindInputType type, int key, int modifiers, const std::string& excludeAction) const;

    // Format binding as human-readable string
    static std::string formatBinding(const KeyBinding& b);

    // Parse key name to GLFW code and vice versa
    static const char* keyName(int glfwKey);
    static int parseKey(const std::string& name);

    // Mouse button names
    static const char* mouseButtonName(int button);
    static int parseMouseButton(const std::string& name);

    // 通用输入方式名称(#3049: 手势/设备标签, UI显示与i18n)
    static const char* gestureName(int gestureCode);   // Click/DoubleClick/... → 显示名
    static const char* inputTypeName(BindInputType t); // Keyboard/Pen/... → 显示名

    // Modifier helpers
    static std::string modifierString(int mods);
    static int parseModifiers(const std::string& s);

    // Render the key binding settings tab (ImGui)
    void renderTab();

    // Capture mode: when true, next key/mouse press becomes a new binding
    bool isCapturing() const { return m_capturing; }
    void startCapture(const std::string& action);
    void cancelCapture();
    // Called when a key/mouse is pressed during capture
    void onCaptureInput(BindInputType type, int key, int modifiers);

    // ---- Plugin action support ----
    // Register a plugin-defined keybind action with a callback
    void registerPluginAction(const std::string& actionId,
                              const std::string& label,
                              const std::string& category,
                              void (*callback)(const char*, void*),
                              void* userdata);
    // Register a default binding for a plugin action
    void registerPluginBinding(const std::string& actionId,
                               BindInputType inputType, int key,
                               int modifiers, const std::string& display);
    // Execute a plugin action callback if registered. Returns true if action was handled.
    bool executePluginAction(const std::string& actionId);
    // Check if an action is a plugin-registered action
    bool isPluginAction(const std::string& actionId) const;

private:
    KeyBindSystem();
    void initDefaults();

    std::vector<ActionDef> m_actions;
    std::vector<KeyBinding> m_bindings;

    bool m_capturing = false;
    std::string m_capturingAction;

    // Plugin action callbacks
    struct PluginActionCallback {
        void (*callback)(const char*, void*) = nullptr;
        void* userdata = nullptr;
    };
    std::unordered_map<std::string, PluginActionCallback> m_pluginCallbacks;
};

// Global accessor
inline KeyBindSystem& keybinds() { return KeyBindSystem::instance(); }
