// ============================================================================
// 统一鼠标位置采样与平滑模块实现
//
// 以水波 dx11_ripples 的「固定步长累加器 + 帧率无关指数平滑」为基准。
// 鼠标更新频率 = g_config.mouseFps（默认90Hz，设置窗口可配置），与物理帧率
// g_config.physicsFps 完全无关（两者是独立旋钮，即便默认同为90Hz也不耦合）。
// ============================================================================
#include "mouse_sampler.h"

#include "config.h"  // g_config.mouseFps
#include "viewer.h"  // g_viewer.lastMouseX/Y（trackCursor 每渲染帧写入的单一原始源）

#include <atomic>
#include <cmath>
#ifdef _WIN32
#include <windows.h>  // GetAsyncKeyState / VK_LBUTTON（统一按钮读取）
#endif

namespace mousesample {

namespace {

State g_state;
double g_lastTime = 0.0;  // 上次 update 时间戳（秒）；<=0 表示尚未初始化
double g_accum = 0.0;     // 固定步长累加器（秒）
// 光标命中域（trackCursor 每帧喂入；默认宽松=旧全局语义，防非输入路径回归）
bool g_topIsClient = true;
bool g_overUiPanel = false;

// #2663八轮 调试光标覆盖（debug-server sky域 / 自动化注入）：frames>0 期间以
// (x,y)（屏幕坐标像素）代替真实光标源，耗尽后恢复真实光标 —— 与粒子
// particleSetMouseDebug 同范式，让无头环境能验证真实鼠标消费链路。
std::atomic<float> g_dbgX{0.0f};
std::atomic<float> g_dbgY{0.0f};
std::atomic<int> g_dbgFrames{0};

// 平滑时间常数（秒）：与水波 dx11_ripples.cpp frame() 的 tau=0.018f 一致（以水波为基准）
constexpr float kSmoothTau = 0.018f;
// 跳变重置阈值（屏幕像素）：与水波 frame() 的 jump>120px 一致（光标跨屏/窗口移动防拖影）
constexpr float kJumpResetPx = 120.0f;
// 单帧最大固定步数：防止卡顿后一次性追太多步（与水波 kMaxSteps / 物理自适应上限同范式）
constexpr int kMaxSteps = 4;
// 鼠标更新频率合法范围（与设置窗口滑条一致）；越界时钳制，防异常值导致 dtStep 过小/过大
constexpr int kMinFps = 30;
constexpr int kMaxFps = 240;

/// 当前生效的鼠标更新频率（钳制到合法范围；与物理帧率无关）
int effectiveFps() {
    int f = g_config.mouseFps;
    if (f < kMinFps) f = kMinFps;
    if (f > kMaxFps) f = kMaxFps;
    return f;
}

/// 推进一个固定步：读取最新原始位置 → 跳变重置或指数平滑 → 更新状态。
/// @param dtStep 固定步长（秒）= 1/mouseFps。因 dtStep 固定，平滑系数 a 恒定，
///        总平滑量只取决于真实经过时间与 tau → 帧率无关。
void stepOnce(float dtStep) {
    // 单一原始源：trackCursor 本帧已写入 g_viewer.lastMouseX/Y（屏幕坐标像素）；
    // #2663八轮调试覆盖激活时以注入坐标为原始源（每步消耗 1 帧配额）
    int dbg = g_dbgFrames.load();
    float rawX, rawY;
    if (dbg > 0) {
        rawX = g_dbgX.load();
        rawY = g_dbgY.load();
        g_dbgFrames.store(dbg - 1);
    } else {
        rawX = (float)g_viewer.lastMouseX;
        rawY = (float)g_viewer.lastMouseY;
    }
    g_state.rawX = rawX;
    g_state.rawY = rawY;

    if (!g_state.valid) {
        // 首帧保护：直接对齐原始位置，避免从(0,0)平滑过来产生长拖影
        g_state.smX = rawX;
        g_state.smY = rawY;
        g_state.valid = true;
    } else {
        const double jump = std::hypot((double)(rawX - g_state.smX), (double)(rawY - g_state.smY));
        if (jump > kJumpResetPx) {
            // 光标瞬移（跨显示器/窗口移动/切换）：直接对齐，避免长距离拖影（同水波）
            g_state.smX = rawX;
            g_state.smY = rawY;
        } else {
            // 帧率无关指数平滑：a=1-exp(-dt/tau)，钳制[0.12,0.85]（与水波一致）
            float a = 1.0f - std::exp(-dtStep / kSmoothTau);
            if (a < 0.12f) a = 0.12f;
            if (a > 0.85f) a = 0.85f;
            g_state.smX += (rawX - g_state.smX) * a;
            g_state.smY += (rawY - g_state.smY) * a;
        }
    }
    g_state.tick++;
}

} // namespace

void init() {
    g_lastTime = 0.0;
    g_accum = 0.0;
}

void update(double curTime) {
    // 统一按钮状态读取（替代水波/粒子各自 GetAsyncKeyState(VK_LBUTTON)）
#ifdef _WIN32
    g_state.leftDownRaw = ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0);
    // 图片域语义(#10885): 物理按下 && 光标处顶层=本窗口 && 非UI面板hover —
    // 排除「UI面板上长按滑条」「其它程序按住左键(光标在本窗口图片显示域)」
    // 误触发驱散模式长按转吸引(夺食)。壁纸模式 trackCursor 喂 topIsClient=true
    // = 桌面即画布的壁纸互动特性保持全局响应。
    g_state.leftDown = g_state.leftDownRaw && g_topIsClient && !g_overUiPanel;
#else
    g_state.leftDownRaw = false; // 非Windows平台无异步按键查询；消费方按需回退自身读取
    g_state.leftDown = false;
#endif

    const int fps = effectiveFps();   // ← 只用 mouseFps，与 physicsFps 无关
    const double dtStep = 1.0 / (double)fps;

    if (g_lastTime <= 0.0) {
        // 首帧：初始化时间戳并立即推进一步，保证 valid=true、状态可用（消费方不读到零值）
        g_lastTime = curTime;
        stepOnce((float)dtStep);
        return;
    }

    double dt = curTime - g_lastTime;
    g_lastTime = curTime;
    if (dt < 0.0) dt = 0.0;      // 时钟回拨保护（同水波/物理）
    if (dt > 0.25) dt = 0.25;    // 卡顿钳制：单次最多推进0.25s，防一次性追太多步

    g_accum += dt;               // 累加真实经过时间 → 推进次数只取决于真实时间×fps，与渲染帧率无关
    int steps = 0;
    while (g_accum >= dtStep && steps < kMaxSteps) {
        stepOnce((float)dtStep); // dtStep固定 → 每步平滑系数恒定 → 帧率无关指数平滑
        g_accum -= dtStep;
        steps++;
    }
    if (steps >= kMaxSteps) g_accum = 0.0; // 追不上则丢弃积压，防「帧慢→积压→更慢」死亡螺旋（同物理）
}

const State& get() { return g_state; }

void setPointerDomain(bool topIsClient, bool overUiPanel) {
    g_topIsClient = topIsClient;
    g_overUiPanel = overUiPanel;
}

// #2663八轮 调试光标覆盖 API（任意线程安全；frames<=0 立即恢复真实光标）
void setDebugPosition(float x, float y, int frames) {
    g_dbgX.store(x);
    g_dbgY.store(y);
    g_dbgFrames.store(frames > 0 ? frames : 0);
}

bool getDebugPosition(float& x, float& y, int& frames) {
    x = g_dbgX.load();
    y = g_dbgY.load();
    frames = g_dbgFrames.load();
    return frames > 0;
}

} // namespace mousesample
