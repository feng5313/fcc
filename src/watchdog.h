#pragma once
// ============================================================================
// watchdog.h — 线程心跳/卡死看门狗 (#9707/#9710/#9711)
//
// 零性能损失设计 (#9710):
//   * beat(): relaxed 原子 store(x86 = 普通 mov, 无 lock 前缀) +
//     GetTickCount64(用户态 KUSER_SHARED_DATA 读, 无 syscall) — 每帧一次
//     可忽略(纳秒级)。热路径无堆分配无锁(静态预分配槽位数组)。
//   * 看门狗线程: 250ms Sleep 轮询, BELOW_NORMAL 优先级 — 空闲零 CPU。
//   * 卡死现场搜集(栈采样/符号化/落盘/弹窗)仅异常路径执行。
//
// 超时纪律 (#9711: 所有心跳线程超时 ≤500ms, 否则设计不合理):
//   * 短循环线程(mpv渲染/预读worker): 注册 500ms, 循环顶 beat。
//     已知的长单操作(rc_create 最长60s/预读整文件装载/GPU升降级)用
//     setTimeout() 临时抬高预算并事后复原 — 预算外即视为卡死。
//   * 主线程 = 帧循环: 单帧可合法超过 500ms(重渲染/驱动抖动),
//     阈值 kMainThreadTimeoutMs(5s), 连续无心跳才算 UI 真死。
//   * 事件驱动/IO 等待线程(llm/debug-server/net/hotreload): 本质是"等待"
//     而非循环卡死, 不适用心跳(#9707 原意归"超时机制", 各自已有内部超时)。
//
// 报告 (#9711: 复用崩溃报告管线):
//   * 卡死报告 = 崩溃报告兼容文本(exc_code=e00d0001 + "N: mod+rva" 栈行)
//     → 写 crash 目录 + pending.flag → crashrep 启动加载/符号化(MAP 人类
//     易读 callstack)/提交 GitHub 流程全复用; 活着时左下角提示点击 →
//     crashrep::openStallReport() 重载并开窗。
//   * 3 轮 RIP 采样(600ms 间隔)分类: RIP 相同=阻塞(锁/IO), 热点帧重复=
//     死循环(找根调用), RIP 游走=慢而非卡(仅日志, 不打扰用户)。
//   * 主线程卡死 → 看门狗弹系统窗(强制退出/重启重开当前文件/继续等待);
//     二次确认(#10504): 首报只记日志不落盘, 停顿持续~10s+才落盘+弹窗
//     (GPU驱动对新shader首次JIT等待实测5~9s, 单次超5s阈值=瞬态)。
//   * 后台线程卡死 + 主线程存活 → 事件标志 → 主循环左下角提示 →
//     点击打开崩溃报告窗(含提交 GitHub)。
// ============================================================================
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <string>

namespace watchdog {

inline constexpr int kMaxThreads = 40;
// #9711 默认超时: 心跳线程一律 500ms(长操作用 setTimeout 临时抬高预算)
inline constexpr uint32_t kDefaultTimeoutMs = 500;
// 主线程(帧循环)超时阈值: 单帧可合法超过 500ms
inline constexpr uint32_t kMainThreadTimeoutMs = 5000;

struct BeatSlot {
    std::atomic<uint64_t> lastBeat{0};       // 最近心跳 tick ms
    std::atomic<uint64_t> bornMs{0};         // 注册时刻(排除启动慢误报)
    std::atomic<uint64_t> silenceUntil{0};   // 报告静默截止 tick ms; 静默期
                                             // 内不重复触发, 不受心跳影响
    std::atomic<uint64_t> budgetUntil{0};    // 长操作预算截止 tick ms(同步
                                             // 解码/编码等不可分片单操作)
    std::atomic<uint32_t> tid{0};            // 线程 id(栈采样用)
    const char* name = "";                   // 线程名(静态串)
    const char* entry = "";                  // 入口函数名(静态串)
    std::atomic<uint32_t> timeoutA{0};       // 超时阈值 ms(0=不判超时仅记录)
    std::atomic<int> reported{0};            // 0=正常 1=已报(冷却中) 2=已退出
};

extern BeatSlot g_slots[kMaxThreads];
extern std::atomic<int> g_slotCount;

/// 注册(线程启动时一次; 返回槽句柄, 满/未就绪返回 -1, beat(-1) 安全)。
/// name/entry 必须是静态串(进程存活期有效)。
int registerThread(const char* name, const char* entry, uint32_t timeoutMs);

/// 心跳 — relaxed 原子 store, x86 普通 mov, 零成本。
inline void beat(int idx) {
    if ((unsigned)idx >= (unsigned)kMaxThreads) return;
    g_slots[idx].lastBeat.store(GetTickCount64(), std::memory_order_relaxed);
}

/// 线程退出时停检本槽(reported=2 看门狗跳过) — 防已死线程的槽
/// 在超时后误报"卡死"(渲染线程 stopRenderThread join 后即此场景)。
inline void markDead(int idx) {
    if ((unsigned)idx >= (unsigned)kMaxThreads) return;
    g_slots[idx].reported.store(2, std::memory_order_release);
}

/// 临时调整槽超时预算(已知长操作窗口: rc_create/预读装载/GPU升降级)。
/// 事后复原 500ms。线程安全(原子)。
inline void setTimeout(int idx, uint32_t ms) {
    if ((unsigned)idx >= (unsigned)kMaxThreads) return;
    g_slots[idx].timeoutA.store(ms ? ms : kDefaultTimeoutMs,
                                std::memory_order_relaxed);
}

/// 全局检测暂停窗口(热重载/Shader编译等已知全局长操作期间, 主线程换装/
/// 渲染线程等锁都属合法停顿): 到期自动恢复, 卡死线程在窗口后仍会被检出
/// (仅延迟不漏检)。ms=0 提前结束窗口。线程安全。
void suspendAll(uint32_t ms);

/// 调用线程的一次性长操作预算窗口(同步解码/编码等库层不可分片的单操作):
/// 本线程注册过心跳才生效(否则 no-op), 到期自动恢复。线程安全。
void selfBudget(uint32_t ms);

/// 启动/停止看门狗线程(main 初始化后 / 退出前; 幂等)。
void start();
void stop();

/// main_dx11 集成钩子:
void setMainThreadSlot(int idx);              // 主线程槽句柄(判主线程生死)
void setCurrentFileHook(const char* (*hook)());          // 当前显示/播放文件(重启重开用)
void setRestartHook(void (*restart)(const char* file));  // 重启重开实现
void setForceExitHook(void (*exitFn)());                 // 强制退出(主线程死时用)
void setPopupAvoidRectHook(bool (*hook)(RECT& outScreen));  // 弹窗避让矩形
                                                        // (图片内容屏幕矩形;
                                                        //  false=无避让)
/// 冻结主线程卡死检测(退出路径调用 — fccPreExitHook 排空/落盘可慢, 不误报)。
void suspendMainThreadCheck();

/// 退出守卫 (#3335): 退出请求一经发出, "退出"必须兑现 — 主线程卡死(驱动
/// 内核等待/解码/锁)或退出清理某步骤挂死时, WM_CLOSE/shouldExit 永不被消费,
/// 进程僵死到被外部杀或看门狗弹窗(~11s)+人工点强退。守卫把该路径收敛为
/// 有界超时: arm 在退出请求入口/退出函数开头武装(budget=兜底预算); 退出清
/// 理的每个慢步骤(录制收尾/fcp落盘/joinAll)前 extend 续期(步骤合法耗时);
/// 超预算=真挂死 → 看门狗 TerminateProcess(exitCode)。与
/// suspendMainThreadCheck 独立: 退出期主线程检测静默(防误报), 守卫恒生效。
void armExitGuard(int exitCode, uint32_t budgetMs);
/// 慢清理步骤前续期(仅已武装时生效; 未武装 no-op)。
void extendExitGuard(uint32_t budgetMs);
/// 解除守卫(正常退出测试/取消退出场景用; 常规退出无需 — 进程终止即解除)。
void disarmExitGuard();

/// 主线程模态系统对话框进入/退出(与 ModalDialogGuard 配对; 亦可手动调用)。
/// IFileSaveDialog/GetOpenFileNameW/SHBrowseForFolder 等模态对话框在主线程
/// 跑自己的消息泵, 帧循环暂停 → 心跳停 → 误报"卡死"。enter 安装线程定时器
/// (null-HWND, DispatchMessage 分发回调)代打主槽心跳: 对话框泵消息=活着
/// (用户慢慢选路径不误报); 模态循环真死锁(不泵消息)心跳照停 → 仍能检出。
/// 非主线程调用 no-op(模态不阻塞主线程帧循环)。嵌套安全(深度计数)。
void modalDialogEnter();
void modalDialogExit();

/// 主线程模态系统对话框守卫(RAII) — 构造=enter, 析构=exit。
class ModalDialogGuard {
public:
    ModalDialogGuard() { modalDialogEnter(); }
    ~ModalDialogGuard() { modalDialogExit(); }
    ModalDialogGuard(const ModalDialogGuard&) = delete;
    ModalDialogGuard& operator=(const ModalDialogGuard&) = delete;
};

/// 主线程是否活着(最近心跳在超时内)。
bool mainThreadAlive();

/// 消费"后台线程卡死"事件(读后清标志)。主循环 UI 轮询用。
bool consumeStallEvent();

/// 拿走卡死提示短句("线程名 卡死 N.Ns"; 无则空)。与 consumeStallEvent 配对:
/// 报告全文不经过 UI — 落盘走崩溃报告管线, 开窗时由 crashrep 加载符号化。
std::string consumeStallHint();

/// 立即查询当前所有卡死槽摘要(诊断用; 不清标志)。
std::string stallSummary();

/// 左下角卡死提示 badge 当前是否占用该角落 — 同位徽标(busy/关于)让位判定。
bool stallBadgeVisible();

/// 测试模式: FCC_WATCHDOG_TEST=1 时看门狗对自身注入一次假卡死事件
/// (验证检测→落盘(pending.flag)→提示→开窗全链路, 45s 冷却)。
bool testMode();

}  // namespace watchdog
