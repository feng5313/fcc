// ============================================================================
// input_core.cpp — 统一输入模块: 状态/手势状态机/查询/订阅/env桥 (#3049)
//
// 线程模型: 与主循环同线程(消息泵+渲染); env/rpc注入经 mainThreadPost 路由。
// 帧时序: 消息泵(WndProc→noteButton/noteKey/wheel) → frameBegin(手势判定+
// 分发) → 各消费方查询 → frameEnd(清边沿)。
// ============================================================================
#include "input_core.h"

#include <algorithm>
#include <cstring>
#include <map>

#include "config.h"          // dragThreshold / rmbHoldDuration / longPressMaxDuration
#include "env.h"             // input.* 只读/注入键
#include "keybind_system.h"  // BIND_MOD_*
#include "log.h"
#include "main_dispatch.h"   // inject 从HTTP线程路由主线程
#include "platform_time.h"   // platformGetTime(heldMs快照)

namespace inputcore {

namespace {

constexpr size_t kNumMouseBtn = 5;
const int kBtnVk[kNumMouseBtn] = {VK_LBUTTON, VK_RBUTTON, VK_MBUTTON,
                                  VK_XBUTTON1, VK_XBUTTON2};
constexpr int kMaxPointers = 16;
constexpr size_t kRingCap = 128;

// 单击判定时限(秒): 按下→抬起不超过此值才算点击(与旧菜单 pressDur<0.3 同语义),
// RPC input.config 可改(自动化测试用)。双击时限=系统 GetDoubleClickTime。
double g_clickWindowSec = 0.3;
double g_keyHoldSec = 0.5;  // 键盘长按判定时限(秒)

struct BtnState {
  int vk = 0;
  Device dev = Device::Mouse;  // 当前手势归属设备(触摸/笔合成消息由tag判定)
  bool down = false;
  bool injected = false;      // 当前电平来自注入(非物理)
  double downT = 0, upT = 0;
  float downX = 0, downY = 0;
  float x = 0, y = 0;         // 按住期间最后位置
  float lastX = 0, lastY = 0; // 上一帧位置(算增量)
  float maxDist = 0;          // 相对按下点最大位移
  bool longFired = false;
  bool inDrag = false;
  double lastClickT = -1e9;   // 双击时序
  int clickSeq = 0;
  // 待处理边沿(消息层置位, frameBegin转入帧边沿后清零)
  bool pendDown = false, pendUp = false;
  // 本帧边沿(整帧查询有效, 下次frameBegin才清)
  bool fDown = false, fUp = false;
  // 本帧语义结果(供查询)
  bool click = false, dblClick = false, lpBegan = false, lpEnded = false,
       lpActive = false, dragBegan = false, dragUpdated = false, dragEnded = false;
  float totalDx = 0, totalDy = 0, lastDx = 0, lastDy = 0;
};

struct KeyState {
  bool down = false;
  bool injected = false;
  double downT = 0, upT = 0;
  bool sawRepeat = false;
  bool holdFired = false;
  double lastTapT = -1e9;
  bool pendDown = false, pendUp = false;
  bool fDown = false, fUp = false;
  bool tap = false, dblTap = false, holdBegan = false, holdActive = false,
       holdEnded = false;
};

BtnState g_btn[kNumMouseBtn];
KeyState g_key[256];

// 指针(笔/触摸)状态
struct PtrSlot {
  PointerInfo info;
  bool used = false;
};
PtrSlot g_ptr[kMaxPointers];
int g_ptrCount = 0;
bool g_penContact = false, g_penInRange = false, g_penInverted = false;
float g_penPressureSmooth = 1.f;
double g_penLastT = 0;

// 光标(屏幕像素, 与GetCursorPos同系)
float g_curX = 0, g_curY = 0;
float g_curLastX = 0, g_curLastY = 0;
bool g_curValid = false, g_curMoved = false, g_pendCurMoved = false;
double g_cursorT = 0;

float g_wheelV = 0, g_wheelH = 0;      // 本帧累计(整帧查询有效)
float g_pendWheelV = 0, g_pendWheelH = 0;  // 消息层待转入
bool g_hasWheel = false;
uint64_t g_frameNo = 0;                // frameBegin计数(验收: 判定帧是否推进)

bool g_focus = true;
bool g_injectionOnly = false;
bool g_devPresent[static_cast<size_t>(Device::Count)] = {false};

struct SubRec {
  const char *name = "";
  Subscriber cb;
};
std::vector<SubRec> g_subs;

struct AuxEntry {
  Device dev;
  std::string name;
  AuxProvider fn;
};
std::vector<AuxEntry> g_aux;

std::vector<Event> g_ring;  // 最近事件环形(追加序, 尾部最新)

uint32_t currentMods() { return mods(); }  // 单一真值(消息态∪异步电平并集)

int btnIndex(int vk) {
  for (size_t i = 0; i < kNumMouseBtn; i++)
    if (kBtnVk[i] == vk) return static_cast<int>(i);
  return -1;
}

double dblInterval() { return GetDoubleClickTime() * 0.001; }

void pushRing(const Event &ev) {
  g_ring.push_back(ev);
  if (g_ring.size() > kRingCap) g_ring.erase(g_ring.begin(), g_ring.end() - kRingCap);
}

// 分发: 环形缓冲 + 订阅回调(按注册序)
void dispatch(const Event &ev) {
  Event e = ev;
  // 语义手势事件(点击/拖动/长按)未显式带设备: 按该键当前归属设备补全
  // (触摸/压感笔经 pointer_input 合成鼠标消息 → tag判定为 Touch/Pen)。
  if (e.device == Device::Mouse && e.code >= VK_LBUTTON && e.code <= VK_XBUTTON2) {
    int i = btnIndex(e.code);
    if (i >= 0 && g_btn[i].dev != Device::Mouse) e.device = g_btn[i].dev;
  }
  pushRing(e);
  for (auto &s : g_subs) {
    if (!s.cb) continue;
    s.cb(e);
  }
}

float distFrom(const BtnState &b, float x, float y) {
  return std::sqrt((x - b.downX) * (x - b.downX) + (y - b.downY) * (y - b.downY));
}

// ---- env 桥 ---------------------------------------------------------------
void registerEnv() {
  auto &env = Env::instance();
  env.registerBool("input.lmbDown", [] { return g_btn[0].down; }, nullptr, "鼠标左键电平");
  env.registerBool("input.rmbDown", [] { return g_btn[1].down; }, nullptr, "鼠标右键电平");
  env.registerBool("input.mmbDown", [] { return g_btn[2].down; }, nullptr, "鼠标中键电平");
  env.registerFloat("input.cursorX", [] { return (double)g_curX; }, nullptr, "光标屏幕X(统一真值)");
  env.registerFloat("input.cursorY", [] { return (double)g_curY; }, nullptr, "光标屏幕Y(统一真值)");
  env.registerFloat("input.pressure", [] { return (double)g_penPressureSmooth; }, nullptr,
                    "手写笔平滑压感0..1(非笔=1)");
  env.registerInt("input.pointerCount", [] { return g_ptrCount; }, nullptr, "活动触点/笔数");
  env.registerInt("input.frames", [] { return (long long)g_frameNo; }, nullptr,
                  "frameBegin已推进帧数(0=手势帧未运行)");
  env.registerString("input.devices", [] { return deviceSummary(); }, nullptr, "在线输入设备摘要");
  env.registerField("input.state", "json", true, [](Env::JsonRef &out) {
    out = Env::JsonRef::object();
    auto &btns = out["buttons"] = Env::JsonRef::object();
    for (size_t i = 0; i < kNumMouseBtn; i++) {
      const BtnState &b = g_btn[i];
      btns[std::to_string(b.vk)] = Env::JsonRef::object(
          {{std::string("down"), b.down}, {"heldMs", b.down ? (platformGetTime() - b.downT) * 1000.0 : 0.0},
           {"movedPx", b.maxDist}, {"drag", b.inDrag}, {"longPress", b.lpActive},
           {"click", b.click}, {"dblClick", b.dblClick}});
    }
    out["cursor"] = Env::JsonRef::array({(double)g_curX, (double)g_curY});
    out["wheel"] = Env::JsonRef::array({(double)g_wheelV, (double)g_wheelH});
    out["focus"] = g_focus;
    out["pen"] = Env::JsonRef::object({{"contact", g_penContact}, {"range", g_penInRange},
                                       {"inverted", g_penInverted},
                                       {"pressure", g_penPressureSmooth}});
    auto &pts = out["pointers"] = Env::JsonRef::array();
    for (auto &p : g_ptr)
      if (p.used && p.info.active)
        pts.push_back(Env::JsonRef::object({{"id", p.info.id}, {"dev", deviceName(p.info.device)},
                                            {"x", p.info.x}, {"y", p.info.y},
                                            {"pressure", p.info.pressure}}));
    out["devices"] = deviceSummary();
    return true;
  }, nullptr, "输入模块全状态快照(按钮电平/边沿/手势/光标/滚轮/笔压/触点)");
  env.registerField("input.events", "json", true, [](Env::JsonRef &out) {
    out = Env::JsonRef::array();
    size_t n = g_ring.size() < 64 ? g_ring.size() : 64;
    for (size_t i = g_ring.size() - n; i < g_ring.size(); i++) {
      const Event &e = g_ring[i];
      out.push_back(Env::JsonRef::object({{"type", evTypeName(e.type)},
                                          {"dev", deviceName(e.device)}, {"code", e.code},
                                          {"x", e.x}, {"y", e.y}, {"delta", e.delta},
                                          {"pressure", e.pressure}, {"id", e.pointerId}}));
    }
    return true;
  }, nullptr, "最近输入事件流(尾部最新, 最多32条; 验收/诊断用)");
  env.registerField("input.inject", "json", false, [](Env::JsonRef &out) { out = nullptr; return true; },
                    [](const Env::JsonRef &v) {
                      Event ev;
                      std::string t = v.value("type", std::string("pointer_move"));
                      if (t == "pointer_move") ev.type = EvType::PointerMove;
                      else if (t == "down") ev.type = EvType::PointerDown;
                      else if (t == "up") ev.type = EvType::PointerUp;
                      else if (t == "wheel") ev.type = EvType::WheelV;
                      else if (t == "wheelh") ev.type = EvType::WheelH;
                      else if (t == "key_down") ev.type = EvType::KeyDown;
                      else if (t == "key_up") ev.type = EvType::KeyUp;
                      else { LOGW("[input] inject未知类型: %s\n", t.c_str()); return false; }
                      ev.code = v.value("code", VK_LBUTTON);
                      ev.x = v.value("x", 0.0f);
                      ev.y = v.value("y", 0.0f);
                      ev.delta = v.value("delta", 0.0f);
                      ev.pressure = v.value("pressure", 1.0f);
                      ev.pointerId = v.value("id", 0u);
                      std::string dev = v.value("dev", std::string("mouse"));
                      ev.device = dev == "pen" ? Device::Pen : dev == "touch" ? Device::Touch
                                : dev == "key" ? Device::Keyboard : Device::Mouse;
                      fcc::mainThreadPost([ev] { inject(ev); });
                      return true;
                    },
                    "写入=注入事件 {type:down|up|pointer_move|wheel|key_down|key_up, code, x, y, delta, pressure, dev}");
  // 写入即清空事件环形缓冲 — 验收脚本按子用例分段断言(避免跨用例残留误判)
  env.registerField("input.clearEvents", "json", false,
                    [](Env::JsonRef &out) { out = nullptr; return true; },
                    [](const Env::JsonRef &) { g_ring.clear(); return true; },
                    "写入=清空最近事件缓冲(验收分段用)");
  env.registerField("input.config", "json", false, [](Env::JsonRef &out) {
    out = Env::JsonRef::object({{"clickWindowSec", g_clickWindowSec},
                                {"keyHoldSec", g_keyHoldSec},
                                {"dragThresholdPx", g_config.dragThreshold},
                                {"rmbHoldSec", g_config.rmbHoldDuration},
                                {"longPressMaxSec", g_config.longPressMaxDuration},
                                {"dblClickMs", GetDoubleClickTime()}});
    return true;
  }, [](const Env::JsonRef &v) {
    if (v.contains("clickWindowSec")) g_clickWindowSec = v["clickWindowSec"].get<double>();
    if (v.contains("keyHoldSec")) g_keyHoldSec = v["keyHoldSec"].get<double>();
    return true;
  }, "输入判定参数(读/写): 单击时限/键长按时限; 拖动与长按阈值取config同源");
}

}  // namespace

// ---- 名称映射 -------------------------------------------------------------
const char *evTypeName(EvType t) {
  switch (t) {
    case EvType::PointerMove: return "pointer_move";
    case EvType::PointerDown: return "down";
    case EvType::PointerUp: return "up";
    case EvType::WheelV: return "wheel";
    case EvType::WheelH: return "wheel_h";
    case EvType::Click: return "click";
    case EvType::DoubleClick: return "dblclick";
    case EvType::LongPressBegin: return "longpress_begin";
    case EvType::LongPressHold: return "longpress_hold";
    case EvType::LongPressEnd: return "longpress_end";
    case EvType::DragBegin: return "drag_begin";
    case EvType::DragUpdate: return "drag_update";
    case EvType::DragEnd: return "drag_end";
    case EvType::KeyDown: return "key_down";
    case EvType::KeyUp: return "key_up";
    case EvType::CharIn: return "char";
    case EvType::Tap: return "tap";
    case EvType::KeyDoubleClick: return "key_dbltap";
    case EvType::KeyHoldBegin: return "key_hold_begin";
    case EvType::KeyHoldHold: return "key_hold";
    case EvType::KeyHoldEnd: return "key_hold_end";
    case EvType::DeviceAdded: return "device_added";
    case EvType::DeviceRemoved: return "device_removed";
    case EvType::FocusGained: return "focus_gained";
    case EvType::FocusLost: return "focus_lost";
    default: return "unknown";
  }
}

const char *deviceName(Device d) {
  switch (d) {
    case Device::Mouse: return "mouse";
    case Device::Keyboard: return "keyboard";
    case Device::Pen: return "pen";
    case Device::Touch: return "touch";
    case Device::Touchpad: return "touchpad";
    case Device::Gamepad: return "gamepad";
    case Device::Sensor: return "sensor";
    case Device::Virtual: return "virtual";
    default: return "unknown";
  }
}

// ---- 内部原子事件入口(input_win32.cpp / inject 调用) ---------------------
namespace internal {

void noteMouseButton(int vk, bool down, float x, float y, double now, bool injected,
                     Device dev) {
  int idx = btnIndex(vk);
  if (idx < 0) return;
  BtnState &b = g_btn[idx];
  b.dev = dev;
  if (down == b.down) {  // 重复电平消息(注入/校正补发): 只更新位置
    b.x = x; b.y = y;
    if (b.down) b.maxDist = std::max(b.maxDist, distFrom(b, x, y));
    return;
  }
  b.down = down;
  b.injected = injected;
  b.pendDown = down;
  b.pendUp = !down;
  if (down) {
    b.downT = now; b.upT = 0;
    b.downX = x; b.downY = y;
    b.x = x; b.y = y; b.lastX = x; b.lastY = y;
    b.maxDist = 0; b.longFired = false; b.inDrag = false;
    g_devPresent[static_cast<size_t>(dev)] = true;
  } else {
    b.upT = now;
  }
  Event ev;
  ev.type = down ? EvType::PointerDown : EvType::PointerUp;
  ev.device = injected ? Device::Virtual : Device::Mouse;
  ev.code = vk; ev.x = x; ev.y = y; ev.time = now; ev.mods = currentMods();
  dispatch(ev);
}

void noteKeyPress(int vk, bool down, bool repeat, double now, bool injected) {
  vk &= 0xFF;
  KeyState &k = g_key[vk];
  if (down) {
    g_devPresent[static_cast<size_t>(Device::Keyboard)] = true;
    if (!k.down) {
      k.down = true; k.downT = now; k.sawRepeat = repeat; k.holdFired = false;
      k.pendDown = true; k.injected = injected;
      Event ev; ev.type = EvType::KeyDown; ev.device = Device::Keyboard;
      ev.code = vk; ev.time = now; ev.mods = currentMods();
      dispatch(ev);
    } else if (repeat) {
      k.sawRepeat = true;
    }
  } else {
    if (k.down) {
      k.down = false; k.upT = now; k.pendUp = true;
      Event ev; ev.type = EvType::KeyUp; ev.device = Device::Keyboard;
      ev.code = vk; ev.time = now; ev.mods = currentMods();
      dispatch(ev);
    }
  }
  // 左右修饰键折叠到通用VK(keybind/修饰判定只用 VK_CONTROL/SHIFT/MENU):
  // 任一变体按下=通用按下; 全部变体松开=通用抬起。
  int gen = 0, other1 = 0, other2 = 0;
  if (vk == VK_LCONTROL || vk == VK_RCONTROL || vk == VK_CONTROL) {
    gen = VK_CONTROL; other1 = VK_LCONTROL; other2 = VK_RCONTROL;
  } else if (vk == VK_LSHIFT || vk == VK_RSHIFT || vk == VK_SHIFT) {
    gen = VK_SHIFT; other1 = VK_LSHIFT; other2 = VK_RSHIFT;
  } else if (vk == VK_LMENU || vk == VK_RMENU || vk == VK_MENU) {
    gen = VK_MENU; other1 = VK_LMENU; other2 = VK_RMENU;
  } else {
    return;
  }
  KeyState &g = g_key[gen];
  bool anyVariant = g_key[other1].down || g_key[other2].down || g_key[gen].down;
  if (anyVariant && !g.down) {
    g.down = true; g.downT = k.downT; g.holdFired = false; g.pendDown = true;
  } else if (!anyVariant && g.down) {
    g.down = false; g.upT = now; g.holdFired = false; g.pendUp = true;
  }
}

void notePointerMove(float x, float y, double now, bool fromInject) {
  g_curLastX = g_curX; g_curLastY = g_curY;
  g_curX = x; g_curY = y; g_curValid = true; g_cursorT = now;
  g_pendCurMoved = (x != g_curLastX || y != g_curLastY);
  for (size_t i = 0; i < kNumMouseBtn; i++) {
    BtnState &b = g_btn[i];
    if (!b.down) continue;
    // 位移来源必须与按压来源一致: 物理光标不得挪动注入按压(反之亦然),
    // 否则RPC注入的点击会被真实光标距离误判成拖动。
    if (b.injected != fromInject) continue;
    b.lastDx = x - b.x; b.lastDy = y - b.y;
    b.x = x; b.y = y;
    b.maxDist = std::max(b.maxDist, distFrom(b, x, y));
  }
  if (!g_pendCurMoved && g_frameNo > 0) return;  // 静止帧不发pointer_move(防事件流淹没)
  Event ev; ev.type = EvType::PointerMove; ev.device = Device::Mouse;
  ev.x = x; ev.y = y; ev.dx = g_curX - g_curLastX; ev.dy = g_curY - g_curLastY;
  ev.time = now;
  dispatch(ev);
}

void noteWheel(float v, float h, double now) {
  g_pendWheelV += v; g_pendWheelH += h;
  Event ev;
  ev.type = (std::abs(v) >= std::abs(h)) ? EvType::WheelV : EvType::WheelH;
  ev.device = Device::Mouse; ev.delta = (ev.type == EvType::WheelV) ? v : h;
  ev.x = g_curX; ev.y = g_curY; ev.time = now; ev.mods = currentMods();
  dispatch(ev);
}

void notePointerSlot(Device dev, uint32_t id, bool active, float x, float y, float pressure,
                     float tiltX, float tiltY, float distance, double now) {
  size_t slot = id % kMaxPointers;
  PtrSlot &p = g_ptr[slot];
  if (!p.used) { p.used = true; p.info.id = id; }
  if (p.info.id != id) {  // 槽位复用: 旧触点视为结束
    g_ptrCount = std::max(0, g_ptrCount - 1);
    p.info.id = id;
  }
  p.info.device = dev;
  p.info.active = active;
  p.info.x = x; p.info.y = y; p.info.pressure = pressure;
  p.info.tiltX = tiltX; p.info.tiltY = tiltY; p.info.distance = distance;
  p.info.time = now;
  g_devPresent[static_cast<size_t>(dev)] = true;
}

void notePenFlags(bool contact, bool inRange, bool inverted, float pressure, double now) {
  g_penContact = contact; g_penInRange = inRange; g_penInverted = inverted;
  g_penLastT = now;
  // 指数平滑(与统一采样器同范式): tau≈30ms, 跳变直接跟随
  float target = contact ? std::clamp(pressure, 0.f, 1.f) : 1.f;
  if (std::abs(target - g_penPressureSmooth) > 0.5f) g_penPressureSmooth = target;
  else g_penPressureSmooth += (target - g_penPressureSmooth) * 0.35f;
}

void noteFocus(bool focused, double now) {
  if (g_focus == focused) return;
  g_focus = focused;
  Event ev; ev.type = focused ? EvType::FocusGained : EvType::FocusLost;
  ev.device = Device::Keyboard; ev.time = now;
  dispatch(ev);
}

void dispatchEvent(const Event &ev) { dispatch(ev); }

bool isButtonInjected(int vk) {
  int i = btnIndex(vk);
  return i >= 0 && g_btn[i].injected;
}

void clearKeyLevels() {
  // 失焦: 全部键电平归零(WM_KEYUP 在失焦/IME转译下可能永不到达, 残留会卡住
  // keybind 分发与按住时长统计)
  for (int vk = 0; vk < 256; vk++) {
    KeyState &k = g_key[vk];
    if (!k.down) continue;
    k.down = false; k.holdFired = false; k.sawRepeat = false; k.pendUp = true;
  }
}

void syncKeyboardLevels(double now) {
  // 获焦: 用系统键盘状态校正电平, 不造边沿(别的窗口按住的键不该在本窗口
  // 产生按下事件; 本窗口随后的真实 WM_KEYDOWN 照常造边沿)。修"跨窗按住→
  // 失焦清零→获焦后 WM_KEYUP 到达时按下点缺失/残留卡键"。
  BYTE st[256];
  if (!GetKeyboardState(st)) return;
  for (int vk = 0; vk < 256; vk++) {
    bool down = (st[vk] & 0x80) != 0;
    KeyState &k = g_key[vk];
    if (down && !k.down) {
      k.down = true; k.downT = now; k.sawRepeat = false; k.holdFired = false;
    } else if (!down && k.down) {
      k.down = false; k.upT = now; k.holdFired = false;
    }
    k.injected = false;  // 物理真值覆盖注入残留
  }
  // 通用修饰键按变体重算(GetKeyboardState 对 VK_SHIFT/CONTROL/MENU 只给切换态,
  // 不可靠 — 折叠规则与 noteKeyPress 同源)
  auto fold = [&](int gen, int lft, int rgt) {
    KeyState &g = g_key[gen];
    bool any = g_key[lft].down || g_key[rgt].down || g.down;
    if (any && !g.down) { g.down = true; g.downT = now; g.holdFired = false; }
    else if (!any && g.down) { g.down = false; g.upT = now; g.holdFired = false; }
  };
  fold(VK_CONTROL, VK_LCONTROL, VK_RCONTROL);
  fold(VK_SHIFT, VK_LSHIFT, VK_RSHIFT);
  fold(VK_MENU, VK_LMENU, VK_RMENU);
}

}  // namespace internal

// ---- 帧驱动 ---------------------------------------------------------------
void frameBegin(double now) {
  g_frameNo++;
  g_injectionOnly = false;
  // 待处理(消息层) → 本帧快照: 边沿/滚轮/位移在本帧内保持一致, 直到下次
  // frameBegin 才滚动(渲染帧内的各消费方读到同一快照)。
  for (size_t i = 0; i < kNumMouseBtn; i++) {
    BtnState &b = g_btn[i];
    b.fDown = b.pendDown; b.pendDown = false;
    b.fUp = b.pendUp; b.pendUp = false;
  }
  for (int vk = 0; vk < 256; vk++) {
    KeyState &k = g_key[vk];
    k.fDown = k.pendDown; k.pendDown = false;
    k.fUp = k.pendUp; k.pendUp = false;
  }
  g_wheelV = g_pendWheelV; g_wheelH = g_pendWheelH;
  g_pendWheelV = 0; g_pendWheelH = 0;
  g_hasWheel = (g_wheelV != 0.f || g_wheelH != 0.f);
  g_curMoved = g_pendCurMoved; g_pendCurMoved = false;

  // 手柄/传感器等预留设备拉取(注册过才有事件)
  for (auto &a : g_aux) {
    std::vector<Event> out;
    a.fn(now, out);
    for (const Event &ev : out) {
      Event e = ev;
      if (e.time <= 0) e.time = now;
      if (e.device == Device::Mouse && !g_devPresent[static_cast<size_t>(Device::Mouse)])
        e.device = a.dev;
      dispatch(e);
    }
  }

  // 鼠标键手势状态机(用消息记录的精确时刻/位移, 与帧率无关)
  const float thr = g_config.dragThreshold;
  for (size_t i = 0; i < kNumMouseBtn; i++) {
    BtnState &b = g_btn[i];
    b.click = b.dblClick = b.lpBegan = b.lpEnded = b.lpActive = false;
    b.dragBegan = b.dragUpdated = b.dragEnded = false;
    b.totalDx = 0; b.totalDy = 0;

    // 手势事件统一带归属设备(触摸/笔合成消息按 tag 归因)与修饰键(keybind 匹配用)
    if (!b.down && b.fUp) {
      double hold = b.upT - b.downT;
      bool moved = b.maxDist > thr;
      if (b.longFired) {
        b.lpEnded = true;
        Event ev; ev.type = EvType::LongPressEnd; ev.device = b.dev; ev.code = b.vk;
        ev.x = b.x; ev.y = b.y; ev.time = b.upT; ev.mods = currentMods(); dispatch(ev);
      } else if (!moved && hold <= g_clickWindowSec) {
        b.click = true;
        Event ev; ev.type = EvType::Click; ev.device = b.dev; ev.code = b.vk;
        ev.x = b.x; ev.y = b.y;
        ev.time = b.upT; ev.mods = currentMods(); dispatch(ev);
        if (b.upT - b.lastClickT <= dblInterval()) {
          b.clickSeq++;
          b.dblClick = true;
          Event d2; d2.type = EvType::DoubleClick; d2.device = b.dev; d2.code = b.vk;
          d2.x = b.x; d2.y = b.y; d2.time = b.upT; d2.mods = currentMods(); dispatch(d2);
        } else {
          b.clickSeq = 1;
        }
        b.lastClickT = b.upT;
      } else if (moved && b.inDrag) {
        b.dragEnded = true;
        b.totalDx = b.x - b.downX; b.totalDy = b.y - b.downY;
        Event ev; ev.type = EvType::DragEnd; ev.device = b.dev; ev.code = b.vk;
        ev.x = b.x; ev.y = b.y;
        ev.dx = b.totalDx; ev.dy = b.totalDy; ev.time = b.upT; ev.mods = currentMods();
        dispatch(ev);
      }
      b.longFired = false; b.inDrag = false;
    } else if (b.down) {
      double hold = now - b.downT;
      bool moved = b.maxDist > thr;
      if (moved) {
        if (!b.inDrag) {
          b.inDrag = true; b.dragBegan = true;
          b.totalDx = b.x - b.downX; b.totalDy = b.y - b.downY;
          Event ev; ev.type = EvType::DragBegin; ev.device = b.dev; ev.code = b.vk;
          ev.x = b.downX;
          ev.y = b.downY; ev.dx = b.totalDx; ev.dy = b.totalDy; ev.time = now;
          ev.mods = currentMods(); dispatch(ev);
        } else if (b.lastDx != 0.f || b.lastDy != 0.f) {
          b.dragUpdated = true;
          b.totalDx = b.x - b.downX; b.totalDy = b.y - b.downY;
          Event ev; ev.type = EvType::DragUpdate; ev.device = b.dev; ev.code = b.vk;
          ev.x = b.x; ev.y = b.y;
          ev.dx = b.lastDx; ev.dy = b.lastDy; ev.time = now; ev.mods = currentMods();
          dispatch(ev);
        }
      } else {
        // 未位移: 长按判定(时长取config: 右键用rmbHoldDuration, 其余同值域)
        double holdDur = g_config.rmbHoldDuration;
        if (hold >= holdDur && hold <= g_config.longPressMaxDuration) {
          b.lpActive = true;
          if (!b.longFired) {
            b.longFired = true; b.lpBegan = true;
            Event ev; ev.type = EvType::LongPressBegin; ev.device = b.dev; ev.code = b.vk;
            ev.x = b.downX; ev.y = b.downY; ev.time = now; ev.mods = currentMods();
            dispatch(ev);
          } else {
            Event ev; ev.type = EvType::LongPressHold; ev.device = b.dev; ev.code = b.vk;
            ev.x = b.x; ev.y = b.y; ev.time = now; ev.mods = currentMods(); dispatch(ev);
          }
        } else if (hold > g_config.longPressMaxDuration && b.longFired) {
          b.longFired = false; b.lpEnded = true;
          Event ev; ev.type = EvType::LongPressEnd; ev.code = b.vk; ev.x = b.x;
          ev.y = b.y; ev.time = now; dispatch(ev);
        }
      }
    }
    b.lastDx = 0; b.lastDy = 0;
  }

  // 键盘手势状态机
  for (int vk = 0; vk < 256; vk++) {
    KeyState &k = g_key[vk];
    k.tap = k.dblTap = k.holdBegan = k.holdActive = k.holdEnded = false;
    if (!k.down && k.fUp) {
      double hold = k.upT - k.downT;
      if (k.holdFired) {
        k.holdEnded = true;
        Event ev; ev.type = EvType::KeyHoldEnd; ev.code = vk; ev.time = k.upT;
        ev.mods = currentMods(); dispatch(ev);
      } else if (!k.sawRepeat && hold <= g_clickWindowSec) {
        k.tap = true;
        Event ev; ev.type = EvType::Tap; ev.code = vk; ev.time = k.upT;
        ev.mods = currentMods(); dispatch(ev);
        if (k.upT - k.lastTapT <= dblInterval()) {
          k.dblTap = true;
          Event d2; d2.type = EvType::KeyDoubleClick; d2.code = vk; d2.time = k.upT;
          d2.mods = currentMods(); dispatch(d2);
        }
        k.lastTapT = k.upT;
      }
      k.holdFired = false; k.sawRepeat = false;
    } else if (k.down) {
      double hold = now - k.downT;
      if (hold >= g_keyHoldSec) {
        k.holdActive = true;
        if (!k.holdFired) {
          k.holdFired = true; k.holdBegan = true;
          Event ev; ev.type = EvType::KeyHoldBegin; ev.code = vk; ev.time = now;
          dispatch(ev);
        } else {
          Event ev; ev.type = EvType::KeyHoldHold; ev.code = vk; ev.time = now;
          dispatch(ev);
        }
      }
    }
  }

  // 触点存活检查: pointer_input帧末清理后 active=false 已上报; 无上报的槽
  // 超时(>0.5s)视为消失(防漏 UP)
  for (auto &p : g_ptr) {
    if (p.used && p.info.active && now - p.info.time > 0.5) {
      p.info.active = false;
      p.info.pressure = 0;
      Event ev; ev.type = EvType::PointerUp; ev.device = p.info.device;
      ev.pointerId = p.info.id; ev.x = p.info.x; ev.y = p.info.y; ev.time = now;
      dispatch(ev);
    }
  }
  g_ptrCount = 0;
  for (auto &p : g_ptr)
    if (p.used && p.info.active) g_ptrCount++;

  // 注入标记: 本帧按下沿若全来自注入 → 上层跳过物理电平校正
  bool anyDownEdge = false, allInj = true;
  for (size_t i = 0; i < kNumMouseBtn; i++) {
    if (g_btn[i].fDown) { anyDownEdge = true; if (!g_btn[i].injected) allInj = false; }
  }
  g_injectionOnly = anyDownEdge && allInj;
}

void frameEnd() {
  // 边沿/滚轮/位移在下次 frameBegin 才滚动(本帧内查询恒一致); frameEnd保留
  // 为生命周期钩子(将来用于按住时长统计/无头模式收尾)。
}

// ---- 查询 -----------------------------------------------------------------
bool mouseDown(int vk) { int i = btnIndex(vk); return i >= 0 && g_btn[i].down; }
int buttonIndex(int vk) { return btnIndex(vk); }
bool mousePressed(int vk) { int i = btnIndex(vk); return i >= 0 && g_btn[i].fDown; }
bool mouseReleased(int vk) { int i = btnIndex(vk); return i >= 0 && g_btn[i].fUp; }
bool mouseClicked(int vk) { int i = btnIndex(vk); return i >= 0 && g_btn[i].click; }
bool mouseDoubleClicked(int vk) { int i = btnIndex(vk); return i >= 0 && g_btn[i].dblClick; }
bool longPressActive(int vk) { int i = btnIndex(vk); return i >= 0 && g_btn[i].lpActive; }
bool longPressBegan(int vk) { int i = btnIndex(vk); return i >= 0 && g_btn[i].lpBegan; }
bool longPressEnded(int vk) { int i = btnIndex(vk); return i >= 0 && g_btn[i].lpEnded; }

DragInfo drag(int vk) {
  DragInfo d;
  int i = btnIndex(vk);
  if (i < 0) return d;
  const BtnState &b = g_btn[i];
  d.down = b.down && b.inDrag;
  d.began = b.dragBegan; d.updated = b.dragUpdated; d.ended = b.dragEnded;
  d.downX = b.downX; d.downY = b.downY;
  d.totalDx = (b.dragEnded || b.dragUpdated || b.dragBegan) ? b.totalDx : (b.x - b.downX);
  d.totalDy = (b.dragEnded || b.dragUpdated || b.dragBegan) ? b.totalDy : (b.y - b.downY);
  d.lastDx = b.lastDx; d.lastDy = b.lastDy;
  return d;
}

bool keyDown(int vk) { return g_key[vk & 0xFF].down; }
bool keyPressed(int vk) { return g_key[vk & 0xFF].fDown; }
bool keyReleased(int vk) { return g_key[vk & 0xFF].fUp; }
bool keyTapped(int vk) { return g_key[vk & 0xFF].tap; }
bool keyDoubleTapped(int vk) { return g_key[vk & 0xFF].dblTap; }
bool keyHoldActive(int vk) { return g_key[vk & 0xFF].holdActive; }
bool keyHoldBegan(int vk) { return g_key[vk & 0xFF].holdBegan; }
float holdSeconds(int vk) {
  const KeyState &k = g_key[vk & 0xFF];
  return k.down ? (float)(platformGetTime() - k.downT) : 0.f;
}

float cursorX() { return g_curX; }
float cursorY() { return g_curY; }
void cursor(POINT *out) { if (out) { out->x = (LONG)g_curX; out->y = (LONG)g_curY; } }
bool cursorValid() { return g_curValid; }
bool cursorMoved() { return g_curMoved; }
float wheelV() { return g_wheelV; }
float wheelH() { return g_wheelH; }
bool hasWheel() { return g_hasWheel; }

bool penInContact() { return g_penContact; }
bool penInRange() { return g_penInRange; }
float penPressure() { return g_penPressureSmooth; }
bool penInverted() { return g_penInverted; }
int activePointerCount() { return g_ptrCount; }

PointerInfo pointer(uint32_t id) {
  PtrSlot &p = g_ptr[id % kMaxPointers];
  if (p.used && p.info.id == id) return p.info;
  PointerInfo empty;
  empty.id = id;
  return empty;
}

std::vector<PointerInfo> pointers() {
  std::vector<PointerInfo> v;
  for (auto &p : g_ptr)
    if (p.used && p.info.active) v.push_back(p.info);
  return v;
}

uint32_t mods() {
  // 消息态与异步电平取并集: WM_KEYUP在失焦/TSF(VK_PROCESSKEY)转译下可能缺失,
  // 并集保证修饰键不会卡在假按下态或漏掉真实按住(与旧 getCurrentMods 语义一致)。
  auto held = [](int vk) {
    return g_key[vk].down || (GetAsyncKeyState(vk) & 0x8000) != 0;
  };
  uint32_t m = 0;
  if (held(VK_CONTROL)) m |= BIND_MOD_CTRL;
  if (held(VK_SHIFT)) m |= BIND_MOD_SHIFT;
  if (held(VK_MENU)) m |= BIND_MOD_ALT;
  return m;
}

bool devicePresent(Device d) {
  return static_cast<size_t>(d) < static_cast<size_t>(Device::Count) &&
         g_devPresent[static_cast<size_t>(d)];
}

std::string deviceSummary() {
  std::string s;
  for (size_t i = 0; i < static_cast<size_t>(Device::Count); i++) {
    if (!g_devPresent[i]) continue;
    if (!s.empty()) s += ",";
    s += deviceName(static_cast<Device>(i));
  }
  if (g_ptrCount > 0) s += "(" + std::to_string(g_ptrCount) + "pt)";
  if (g_penInRange) s += "(pen p=" + std::to_string(g_penPressureSmooth).substr(0, 4) + ")";
  return s.empty() ? "none" : s;
}

// ---- 预留设备/订阅/注入 ---------------------------------------------------
void registerAuxProvider(Device d, const std::string &name, AuxProvider fn) {
  g_aux.push_back({d, name, std::move(fn)});
  g_devPresent[static_cast<size_t>(d)] = true;
  Event ev; ev.type = EvType::DeviceAdded; ev.device = d;
  ev.time = platformGetTime();
  LOGI("[input] 注册辅助设备: %s (%s)\n", name.c_str(), deviceName(d));
  dispatch(ev);
}

void subscribe(const char *name, Subscriber cb) {
  for (auto &s : g_subs)
    if (s.name && name && std::strcmp(s.name, name) == 0) { s.cb = std::move(cb); return; }
  g_subs.push_back({name, std::move(cb)});
}

void unsubscribe(const char *name) {
  g_subs.erase(std::remove_if(g_subs.begin(), g_subs.end(),
                              [name](const SubRec &s) {
                                return s.name && name && std::strcmp(s.name, name) == 0;
                              }),
               g_subs.end());
}

void inject(const Event &ev) {
  Event e = ev;
  double now = e.time > 0 ? e.time : platformGetTime();
  e.time = now;
  switch (e.type) {
    case EvType::PointerDown: internal::noteMouseButton(e.code, true, e.x, e.y, now, true, e.device); break;
    case EvType::PointerUp: internal::noteMouseButton(e.code, false, e.x, e.y, now, true, e.device); break;
    case EvType::PointerMove: internal::notePointerMove(e.x, e.y, now, true); break;
    case EvType::WheelV: internal::noteWheel(e.delta, 0, now); break;
    case EvType::WheelH: internal::noteWheel(0, e.delta, now); break;
    case EvType::KeyDown: internal::noteKeyPress(e.code, true, false, now, true); break;
    case EvType::KeyUp: internal::noteKeyPress(e.code, false, false, now, true); break;
    default: dispatch(e); break;
  }
}

bool injectionOnly() { return g_injectionOnly; }

std::vector<Event> recentEvents(size_t max) {
  size_t n = g_ring.size() < max ? g_ring.size() : max;
  return std::vector<Event>(g_ring.end() - n, g_ring.end());
}

void pollCursor(double now) {
  POINT p;
  GetCursorPos(&p);
  internal::notePointerMove((float)p.x, (float)p.y, now);
}

// ---- 生命周期 -------------------------------------------------------------
void init() {
  for (size_t i = 0; i < kNumMouseBtn; i++) g_btn[i].vk = kBtnVk[i];  // 事件code=VK码
  registerEnv();
  // Win32桌面环境启动即认定鼠标+键盘在线; 其余设备按首个事件出现标记
  g_devPresent[static_cast<size_t>(Device::Mouse)] = true;
  g_devPresent[static_cast<size_t>(Device::Keyboard)] = true;
  LOGI("[input] 统一事件系统就绪(input_core): 鼠标+键盘, 手势判定 "
       "click=%.2fs drag=%.0fpx hold=%.2fs max=%.2fs dbl=%ums\n",
       g_clickWindowSec, g_config.dragThreshold, g_config.rmbHoldDuration,
       g_config.longPressMaxDuration, GetDoubleClickTime());
}

}  // namespace inputcore

