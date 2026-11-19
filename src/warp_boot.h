#pragma once
// ============================================================================
// (#2345) WARP 首图先行呈现
// 真GPU(如NVIDIA)机上 D3D11CreateDevice 驱动 per-process 初始化恒 ~530ms
// (GPU锁等待0, flags/FL/adapter参数无关 — 驱动固有成本, #2233/#2345实测),
// 是0.5s出图目标的绝对瓶颈。本模块两阶段先行呈现:
//   1. prepareAsyncKick: 后台线程 解码首图→建WARP设备+合成交换链→CPU合成
//      (firstFit几何+预乘BGRA)→**随后才kick NV设备创建**(进程内并发D3D设备
//      创建实测互相阻塞~1s, 必须WARP先建好NV后发起 — 串行发起, 与主链并行)。
//   2. presentWithHwnd: 主线程窗口创建后调用 — DComp target+visual+Present+
//      Commit 上屏(用户~0.2s看到图)。
//   NV设备就绪后 dx11Init 复用本模块的 DComp 设备+target(visual内容原子
//   切换到NV交换链=无缝), 随后 teardown 拆卸WARP资源。
//
// 呈现几何与 viewer 首帧 firstFit(calcBaseSize) 一致: 原尺寸100%(可入屏)/
// 全屏适应 缩放居中, 矩形外全透明(alpha=0)。阴影/特效由NV接管帧补齐。
// ============================================================================
#include <windows.h>
#include <string>   // (#2785) PendingOp::action

namespace warpboot {

/// 阶段1(后台): 解码+WARP设备/交换链+CPU合成; 完成后内部kick NV设备创建
/// (dx11CreateDeviceAsync — WARP设备必须先建好, 见头注)。幂等(仅首次生效)。
/// gen离线模式/无路径/嵌入模式由调用方把关不调用。
/// (#2560) embedded=内嵌显示(无参启动出厂图), 几何按 g_config.embeddedDisplayWidth
/// 缩放 — 必须与主链 viewer.calcBaseSize(firstFit) 同源, 否则先行图与接管帧跳变.
void prepareAsyncKick(const char* imgPathUtf8, int fbW, int fbH,
                      int screenW, int screenH, bool embedded = false);

/// 阶段2(主线程, 窗口创建后): WARP首图上屏(DComp)。
/// 成功=true: 持有窗口DComp target供dx11Init接管。合成未就绪/失败=false。
bool presentWithHwnd(HWND hwnd);
// 阶段1是否已发起(prepareAsyncKick调用过) — 未发起时presentWithHwnd
// 直接false(无先行图可等), 供启动日志区分"未启动"与"解码挂起"。
bool started();

/// 是否持有(呈现中)先行状态 — dx11Init的DComp段优先接管。
bool holdsPresentation();

/// 移交 DComp 设备+target 所有权给 dx11Init(移出后本模块不再释放它们;
/// visual/交换链/WARP设备仍由本模块持有, teardown 释放)。
void handoffComposition(void** outDcompDevice, void** outDcompTarget);

/// (#2345无缝接管) NV首帧present完成后调用 — DComp root原子切换到NV
/// visual(同DWM合成周期, WARP图被同几何NV帧直接替换=零闪烁), 随后
/// teardown WARP资源。幂等; 非先行状态零开销。
void switchRootAndTeardown(void* nvVisual);

/// 拆卸先行呈现资源(visual先被dx11Init的SetRoot原子换下;
/// WARP交换链/设备随后释放)。幂等。
void teardown();

/// 先行首图是否成功呈现过(诊断/日志用)
bool everPresented();

/// (#2345) root是否已切换到NV visual — teardown必须等此为true后才可
/// 开始倒计时(否则WARP visual被释放而DComp root仍指向它=画面冻结)。
bool rootSwitched();

/// (#2345大图) 阶段1(大图解码~300ms+)晚于窗口创建时, 阶段2挂起 —
/// dx11WaitDevice泵每迭代调用本函数重试补上屏(否则大图WARP永不上屏)。
void pumpDelayedPresent();

/// (#2604) 先行图挂起中(presentWithHwnd未完成: 大图解码慢于NV设备创建,
/// dx11WaitDevice泵窗口已关闭, awaitPresent悬挂) — dx11Init等待判断用。
bool awaitPending();

/// (#2604) B路径修复: 有界等待先行图补屏(内部pumpDelayedPresent+泵消息,
/// 与原泵同线程=主线程调用)。将NV设备创建快于大图解码的竞争时序统一并入
/// presented=true→handoff(DComp)/直贴覆盖(UPLW)的无缝接管路径。
/// 返回true=presented; false=超时/解码失败/WM_QUIT(走无先行保底)。
/// 超时后WARP资源悬挂保留不teardown(解码线程可能仍写staging=UAF风险)。
bool waitForPresent(int timeoutMs);

// ============================================================================
// (#2345) WARP先行期轻量交互 — 呈现后到NV接管前(~1s, 设备创建窗口)用户
// 可拖动/滚轮缩放/旋转先行图(否则"形同卡死")。由 dx11WaitDevice 的消息泵驱动:
//   pumpMessage: 泵内旁听鼠标/键盘消息更新本模块几何状态(拖动偏移/缩放/旋转
//                累计)并标脏; 返回true=已消费(旋转组合键/滚轮), 泵不再dispatch
//                — 否则这些消息滞留队列, 主循环起来后键绑定/ImGui二次处理
//                (rotateBy90动画从0重转/滚轮双缩放)=接管后跳变。
//                拖动MOVE/UP照常dispatch: 注入后用户仍按住时ImGui无缝接力拖。
//   pumpFrame:   泵迭代尾, 几何脏则CPU重合成+Present先行图跟随移动/缩放/旋转。
// 拖动/缩放启动时窗口Rgn一次性放开为整屏(图不被旧Rgn裁剪; NV接管后主链
// updateWindowHitRegion恢复精确Rgn)。
//   consumeInteraction: 首帧渲染前把用户交互(offset/scale/rot)交出注入viewer
//                — 本帧渲染即含用户几何, 与屏幕WARP最终视觉一致零跳变。
// ============================================================================
bool pumpMessage(const MSG* msg);
void pumpFrame();
bool consumeInteraction(float* outOffX, float* outOffY, float* outScale,
                        float* outRotDeg);

/// (#2345) 注入完成后回填"期望几何"快照(注入后viewer的offset/scale/rot
/// 绝对值) — 供渲染前对齐拦截启动段对viewer几何的意外重置(如showImage
/// 幂等分支), 保证首帧MVP=用户交互最终视觉。
void setInteractionSnapshot(float offX, float offY, float scale, float rotDeg);

/// 对齐窗口是否开放(WARP资源存活期=呈现后到teardown, 接管后3帧) —
/// renderer图片MVP构造前每帧查询并对齐。
bool interactionAlignWindow();

/// 取期望几何快照(hasSnap=false时返回false, 无需对齐)
bool interactionSnapshot(float* outOffX, float* outOffY,
                         float* outScale, float* outRotDeg);

/// (#2345) WARP期键盘动作回调 — Esc退出/无修饰←→换图(pumpMessage消费
/// 后调用; main_dx11注册, 闭包经ctx访问viewer列表)。传nullptr清除。
void setKeyNavCallbacks(void (*onExit)(void*), void (*onNav)(void*, int dir),
                        void* ctx);

/// (#2345) WARP期内换图 — 后台解码新图→线程安全替换像素→几何重置
/// (firstFit新基准, 用户偏移/缩放/旋转清零, 对齐主路径换图语义)。
void switchImage(const char* pathUtf8);

// ============================================================================
// (#2785) WARP期延迟操作 — 右键菜单/Ctrl+E编辑等本阶段无法支持的功能。
// pumpMessage 内记录(右键单击/键位表未知动作), DX正式图接管点(main_dx11
// s_warpSwitchN==0 块, 含图NV帧已稳定前台)由主线程消费执行。
// 单槽覆盖语义: 期间多个延迟操作只保留最后一个(风主#13664)。
// ============================================================================
struct PendingOp {
    enum Kind { None, ContextMenu, Action } kind = None;
    float menuX = 0, menuY = 0;   // ContextMenu: 右键释放时客户区坐标(=屏幕坐标)
    std::string action;           // Action: 键位表action名(主路径同分发链执行)
};

/// 交出并清空延迟操作(单次; 无pending返回false)。仅主线程(泵/接管点同线程)。
bool consumePendingOp(PendingOp* out);

/// (#2785) WARP先行交互是否活跃 — presented且NV未接管(root未切/未拆卸)。
/// pumpMessage直通门与input_handler右键菜单抑制门卫共用: root已切NV后
/// DX正式图在前台, 一切输入走主路径(不再记录延迟操作)。
bool interactionActive();

}  // namespace warpboot
