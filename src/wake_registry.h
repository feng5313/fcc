#pragma once
// 唤醒源注册表 — 主循环休眠门的唯一判定入口（refine1 §5-2/序16）。
// 各子系统注册「必须醒着」谓词，聚合短路判定；类别位掩码在进主循环前审计
// （漏项=结构性风险，历史上 Ctrl+E 无响应 #2678 / 缩略图不刷新 #13683 即漏项）。
// debug-server /wake 枚举全部源与实时判据，供回归核对。
#include <vector>
#ifdef _WIN32
#include <windows.h>
#endif

namespace wake {

// 判定消费者（位掩码）：同一源可服务多个门。
enum Consumer : unsigned {
    kSleepGate = 1u << 0,      // 看图静态休眠门（mainImpl 主 gate）
    kEdIdleGate = 1u << 1,     // 编辑器静止跳帧门
    kContentChanged = 1u << 2, // frameContentChanged（渲染放行）
    kAll = 0x7u
};

// 唤醒类别：kRequiredMask = 主循环必备类别全集，启动审计比对。
enum Category : unsigned {
    kCatViewerDirty = 1u << 0,   // needsUpdate 脏标志
    kCatGesture = 1u << 1,       // 缩放/旋转/拖动手势
    kCatOverlay = 1u << 2,       // 曲线 overlay 交互/hover
    kCatSoftbody = 1u << 3,      // 可见曲线/布料活动
    kCatSway = 1u << 4,          // 树林草地/挂饰摆动动画
    kCatRefresh = 1u << 5,       // 信息栏/toast/hover 提示显示期
    kCatPendingLoad = 1u << 6,   // 切图在飞（pendingImagePath）
    kCatEditorEnter = 1u << 7,   // 待进入编辑器（#2678）
    kCatMedia = 1u << 8,         // 视频/GIF/音乐播放
    kCatFbx = 1u << 9,           // FBX 动画播放
    kCatUI = 1u << 10,           // 面板/弹窗/插件绘制回调活动
    kCatWidComp = 1u << 11,      // wid 合成期（到期醒帧刷进度）
    kCatSlideshow = 1u << 12,    // 幻灯片定时切图
    kCatPresentDebt = 1u << 13,  // 欠屏（限频跳过未上屏，#2220）
    kCatNavigate = 1u << 14,     // 延迟导航请求（plugin 线程投递）
    kCatShot = 1u << 15,         // 截图请求
    kCatThumb = 1u << 16,        // 缩略图采集防抖期（#13683）
    kCatDebugCapture = 1u << 17, // debug-server 采集请求
    kCatImguiInput = 1u << 18,   // ImGui 输入事件待消费
    kRequiredMask = (1u << 19) - 1
};

// 主循环每迭代一次性算好的判据快照；谓词只读字段，不重复计算。
struct FrameCtx {
    double now = 0.0;                // platformGetTime()
    bool sceneSigStatic = false;     // 静态场景签名成立（UPLW/WID 路径）
    bool widCompositionActive = false;
    bool widCompDue = false;         // 合成期进度刷新未到期（curTime < dueT）
    bool needsUpdate = false;
    bool animating = false;          // zoomAnimating||rotAnimating||isDragging
    bool editorGesture = false;      // 编辑器画布交互/光标跟随
    bool overlayActive = false;
    bool hasVisibleCurves = false;
    bool softBodyActive = false;
    bool swayAnimating = false;
    bool needsRefresh = false;       // 信息栏/toast/hover 显示期（未过签名门）
    bool pendingLoad = false;
    bool videoPlaying = false;       // isVideo||isAnimatedGif||isMusic
    bool fbxPlaying = false;
    bool uiActive = false;           // 面板/弹窗/编辑器/粒子UI/插件回调
    bool imguiInputPending = false;
};

using Pred = bool (*)(const FrameCtx&);

struct Source {
    const char* name;     // 诊断名（/wake 列表）
    unsigned category;    // Category 位
    unsigned consumers;   // Consumer 位掩码
    Pred pred;
    long long hits = 0;   // 判定「须醒」累计（诊断）
};

// 注册（各子系统 init 期调用；重复类别允许——同一类别可有多个具体源）。
void add(const char* name, unsigned category, unsigned consumers, Pred pred);

// 聚合判定：任一命中即须醒；短路求值并记录命中源名。
bool anyWake(const FrameCtx& ctx, unsigned consumerMask, const char** reason = nullptr);

unsigned registeredCategories();
const std::vector<Source>& sources();
void resetHits();

// 诊断快照：主循环每迭代写入判据；HTTP 线程读取并逐源求值（良性竞态）。
void setLastCtx(const FrameCtx& ctx);
const FrameCtx& lastCtx();

#ifdef _WIN32
// 跨线程即时唤醒：状态翻转方 notify()；等待方（主循环休眠门/有界等待）即醒。
HANDLE event();               // auto-reset，惰性创建
void notify();
bool waitMs(unsigned ms);     // true=事件被置位（唤醒），false=超时
void idleSleepUs(int us);     // 高精度定时器 + 唤醒事件双等待（有界，绝不 INFINITE）
#endif
}
