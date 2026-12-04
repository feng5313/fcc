#pragma once
// ============================================================================
// input_core.h — 统一事件系统 / 输入模块 (#3049 风主令#15399序2)
//
// 对标现代游戏输入栈(Win RawInput + Unreal/Unity InputSystem 范式):
//   设备层    — 鼠标/键盘/手写笔/触摸/精密触摸板/手柄/传感器统一设备模型,
//               热插拔注册, 能力描述(压感/倾斜/多点)。
//   原子事件层 — Win32消息(WM_*/WM_POINTER/WM_INPUT)归一化为 Event 流,
//               按下/抬起带精确时刻与坐标(消息驱动; 旧逐帧电平轮询在同帧内
//               DOWN+UP或低帧率休眠期会丢边沿 → "点击无反应"类bug根因)。
//   手势层    — 原子事件派生语义事件: 点击/双击/长按(开始·保持·结束)/
//               拖动(开始·更新·结束)/滚轮上下/水平; 键盘:按下/抬起/敲击
//               (按下+抬起且无重复)/键双击/键长按; 触摸与笔带压感位置更新。
//               点击与拖动互斥: 位移超过阈值即转拖动, 抬起不再算点击。
//   查询层    — 鼠标键/键盘键电平与边沿、光标位置、笔/触点位置与压感、
//               设备在线状态; 一帧内一致快照。
//   注入层    — inject()/RPC `input` 域: 测试与插件程序化喂事件, 走完全相同
//               的状态机与分发链(自动化验收不再依赖物理键鼠)。
//
// 帧模型: frameBegin(now) = 消息边沿→手势判定→订阅回调→查询可用;
//         frameEnd() 清边沿并滚动双击/长按时序。
// ============================================================================
#ifdef _WIN32

#include <windows.h>

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace inputcore {

// ---- 设备模型 -------------------------------------------------------------
enum class Device : uint8_t {
  Mouse = 0, Keyboard, Pen, Touch, Touchpad, Gamepad, Sensor, Virtual, Count
};

// ---- 事件类型 -------------------------------------------------------------
enum class EvType : uint8_t {
  // 指针原子
  PointerMove = 0, PointerDown, PointerUp, WheelV, WheelH,
  // 指针语义手势
  Click, DoubleClick, LongPressBegin, LongPressHold, LongPressEnd,
  DragBegin, DragUpdate, DragEnd,
  // 键盘原子
  KeyDown, KeyUp, CharIn,
  // 键盘语义
  Tap, KeyDoubleClick, KeyHoldBegin, KeyHoldHold, KeyHoldEnd,
  // 拓扑/焦点
  DeviceAdded, DeviceRemoved, FocusGained, FocusLost,
  TypeCount
};

const char *evTypeName(EvType t);
const char *deviceName(Device d);

// ---- 事件载荷 -------------------------------------------------------------
struct Event {
  EvType type = EvType::PointerMove;
  Device device = Device::Mouse;
  int code = 0;              // VK码(鼠标键用 VK_LBUTTON/VK_RBUTTON/...)
  float x = 0.f, y = 0.f;    // 客户区像素(指针类)
  float dx = 0.f, dy = 0.f;  // 相对上次位置的位移
  float delta = 0.f;         // 滚轮步数(上正下负; WheelH右正左负)
  float pressure = 1.f;      // 压感0..1(鼠标/键盘恒1)
  float tiltX = 0.f, tiltY = 0.f, distance = 0.f;  // 笔倾斜/悬停距离
  uint32_t pointerId = 0;    // 触点/笔ID(鼠标恒0)
  uint32_t mods = 0;         // BIND_MOD_* 兼容位(见keybind_system.h)
  double time = 0.0;         // platformGetTime(秒)
};

// ---- 拖动状态 -------------------------------------------------------------
struct DragInfo {
  bool down = false;      // 该键按住且已进入拖动
  bool began = false;     // 本帧进入拖动(位移刚超过阈值)
  bool updated = false;   // 本帧拖动位移推进
  bool ended = false;     // 本帧拖动结束(抬起)
  float downX = 0.f, downY = 0.f;
  float totalDx = 0.f, totalDy = 0.f;  // 相对按下点累计位移
  float lastDx = 0.f, lastDy = 0.f;    // 本帧增量
};

// ---- 触点/笔状态 ----------------------------------------------------------
struct PointerInfo {
  bool active = false;
  Device device = Device::Touch;
  uint32_t id = 0;
  float x = 0.f, y = 0.f;
  float pressure = 0.f;      // 0=悬停/未接触
  float tiltX = 0.f, tiltY = 0.f, distance = 0.f;
  double time = 0.0;
};

// ---- 初始化/帧驱动 --------------------------------------------------------
void init();                       // 启动时一次(注册env/rpc域、设备枚举)
void frameBegin(double now);       // 每帧最先(消息泵后, trackCursor前)
void frameEnd();                   // 每帧末尾: 清边沿/滚动时序
void pollCursor(double now);       // 统一光标采样点(trackCursor/mousesample调)

// ---- Win32消息入口(WndProc, 先于ImGui后端handler) ------------------------
// 返回true=该消息已被核心消费(不再转ImGui/DefWindowProc)。
bool onWinMessage(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);
void onRawMouseWheel(float stepsV, float stepsH, double now);  // WM_INPUT滚轮
void onFocusChanged(bool focused);

// ---- 手写笔/触摸原生上报(pointer_input手势状态机调用) --------------------
void reportPointer(Device dev, bool down, uint32_t id, float x, float y,
                   float pressure, float tiltX, float tiltY, float distance,
                   double now);

// ---- 程序化注入(测试/插件/RPC; 与真实输入同一状态机) ---------------------
void inject(const Event &ev);
bool injectionOnly();              // true=本帧按键全来自注入(物理电平校正跳过)

// ---- 查询: 鼠标键 ---------------------------------------------------------
bool mouseDown(int vk);            // 电平(按住中)
bool mousePressed(int vk);         // 本帧按下边沿
bool mouseReleased(int vk);        // 本帧抬起边沿
bool mouseClicked(int vk);         // 本帧纯点击(按下→无位移→抬起)
bool mouseDoubleClicked(int vk);   // 本帧双击(系统双击时限内两次点击)
bool longPressActive(int vk);      // 该键长按判定中(按住且未位移, 超时长)
bool longPressBegan(int vk);       // 本帧长按开始边沿
bool longPressEnded(int vk);       // 本帧长按结束(抬起时仍处于长按)
DragInfo drag(int vk);             // 该键拖动状态(累计/增量位移)
int buttonIndex(int vk);           // VK→鼠标键索引(0左/1右/2中/3侧1/4侧2), -1=非鼠标键

// ---- 查询: 键盘 -----------------------------------------------------------
bool keyDown(int vk);              // 电平
bool keyPressed(int vk);           // 本帧按下边沿(OS自动重复不算)
bool keyReleased(int vk);          // 本帧抬起边沿
bool keyTapped(int vk);            // 本帧敲击(按下→无重复→抬起)
bool keyDoubleTapped(int vk);      // 本帧键双击(两次敲击在双击时限内)
bool keyHoldActive(int vk);        // 键长按判定中
bool keyHoldBegan(int vk);         // 本帧长按开始
float holdSeconds(int vk);         // 该键已按住秒数(0=未按)

// ---- 查询: 修饰键(单一真值; 与keybind BIND_MOD_*同源) --------------------
uint32_t mods();                     // BIND_MOD_CTRL/SHIFT/ALT 组合

// ---- 查询: 指针/滚轮 ------------------------------------------------------
float cursorX();
float cursorY();
void cursor(POINT *out);           // 统一真值(供现用 POINT 的代码)
bool cursorValid();                // 核心光标已采样过(false=尚未有真值)
bool cursorMoved();                // 本帧光标有位移
float wheelV();                    // 本帧垂直滚轮步数(上正下负, 0=无)
float wheelH();                    // 本帧水平滚轮步数
bool hasWheel();                   // 本帧有滚轮事件

// ---- 查询: 笔/触摸 --------------------------------------------------------
bool penInContact();
bool penInRange();
float penPressure();               // 平滑压感0..1(非笔恒1.0)
bool penInverted();                // 笔倒置(橡皮端)且接触
int activePointerCount();
PointerInfo pointer(uint32_t id);
std::vector<PointerInfo> pointers();

// ---- 查询: 设备 -----------------------------------------------------------
bool devicePresent(Device d);
std::string deviceSummary();       // 诊断串 "mouse,kbd,pen,touch(2pt)"

// ---- 预留: 未知输入设备(手柄/传感器)接入接口 ------------------------------
// provider每帧产出事件(可空); 注册后核心在frameBegin统一拉取并分发。
// 后续 XInput/Xbox手柄、Windows Sensor API、IMU 只需实现本接口。
using AuxProvider = std::function<void(double now, std::vector<Event> &out)>;
void registerAuxProvider(Device d, const std::string &name, AuxProvider fn);

// ---- 订阅(每帧分发) -------------------------------------------------------
// cb在frameBegin内按事件时序调用; 返回true=已消费(后续订阅者仍收到, 仅标记)。
using Subscriber = std::function<bool(const Event &)>;
void subscribe(const char *name, Subscriber cb);   // name=诊断/去重用
void unsubscribe(const char *name);

// ---- 调试环形缓冲(最近N条事件; RPC input.events) --------------------------
std::vector<Event> recentEvents(size_t max = 64);

// ---- 内部原子事件写入(input_win32.cpp / pointer_input / warpboot 用) -----
namespace internal {
void noteMouseButton(int vk, bool down, float x, float y, double now, bool injected,
                     Device dev = Device::Mouse);
void noteKeyPress(int vk, bool down, bool repeat, double now, bool injected);
void notePointerMove(float x, float y, double now, bool fromInject = false);
void noteWheel(float v, float h, double now);
void notePointerSlot(Device dev, uint32_t id, bool active, float x, float y,
                     float pressure, float tiltX, float tiltY, float distance, double now);
void notePenFlags(bool contact, bool inRange, bool inverted, float pressure, double now);
void noteFocus(bool focused, double now);
void dispatchEvent(const Event &ev);  // 接线层派发原生事件(触摸/笔/自定义设备)
bool isButtonInjected(int vk);        // 该键当前电平来自程序化注入(对账须跳过)
void clearKeyLevels();                // 失焦清理残留按键电平(WM_KEYUP可能永不到达)
void syncKeyboardLevels(double now);  // 获焦同步系统键盘电平(不造边沿, 修跨窗按住残留)
}  // namespace internal

// pointer_input 合成鼠标输入的 dwExtraInfo 标记: 核心据此跳过合成消息(手势
// 真值来自 reportPointer), ImGui 仍正常收到合成消息。
extern const ULONG_PTR kPtrSynthExtraInfo;

// 电平对账(每帧调用, trackCursor之前): 消息丢失兜底 — 物理已松开而核心仍
// 记按下时补发抬起沿(捕获丢失/焦点抢占/系统弹窗), 防拖拽永不结束。
void reconcileMouseLevels(double now);

}  // namespace inputcore

#endif  // _WIN32
