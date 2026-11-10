#pragma once
// ============================================================================
// 统一鼠标位置采样与平滑模块
//
// 以水波 dx11_ripples 的「固定步长累加器 + 帧率无关指数平滑」为基准，统一
// 「鼠标位置读取 + 更新到 GPU」的频率，做到帧率无关、避免重复代码。
//
// 设计要点：
//   - 单一原始源：trackCursor(input_handler.cpp) 每渲染帧调用一次 GetCursorPos，
//     写入 g_viewer.lastMouseX/Y（屏幕坐标）。本模块不再各自 GetCursorPos。
//   - 唯一平滑：本模块在固定频率 g_config.mouseFps（默认90Hz）下推进平滑状态，
//     采用与水波一致的指数平滑(tau=0.018s)与跳变重置(>120px)。各 GPU 消费方
//     （水波/粒子/柔体交互坐标）统一读取 get()，不再各自平滑/各自读按钮。
//   - 帧率无关：固定步长累加器，平滑状态推进次数只取决于真实经过时间 × mouseFps，
//     与渲染帧率无关（与物理 physicsFps / 水波 kSimHz 同一范式）。因此消费方每渲染帧
//     读取 get()，但状态只在 mouseFps 节奏上变化 → 有效「更新到GPU」频率 = mouseFps。
//   - 可配置：mouseFps 在设置窗口可调（默认90Hz）。
// ============================================================================

namespace mousesample {

struct State {
    // 平滑后的屏幕坐标（像素，原点左上）— 单一真值，供各消费方转换到各自坐标系
    float smX = 0.f, smY = 0.f;
    // 最新原始屏幕坐标（未平滑）— 供需要即时响应的直接操作（如柔体拖拽）
    float rawX = 0.f, rawY = 0.f;
    // 左键按下且「作用于本程序图片域」：物理按下 && 光标处顶层窗口=本窗口
    // (壁纸模式豁免) && 光标不在 ImGui UI 面板/弹窗上。
    // #10885: 昆虫/鸟/鱼群 mouseAttract<0 驱散模式长按0.3s转吸引(夺食) —
    // 旧语义=全局物理按键, 用户在 UI 面板长按滑条/在其它程序按住左键拖拽
    // (光标恰在图片显示域内)都会误触发"莫名吸引"。
    bool leftDown = false;
    // 左键物理按下（全局异步查询原语义，与窗口/焦点无关）— 仅确需全局状态的
    // 调用方使用；图片域交互（粒子鼠标吸引/水波点击）一律读 leftDown。
    bool leftDownRaw = false;
    bool valid = false;      // 是否已有有效采样（首帧保护；false时消费方回退原始缓存值）
    int tick = 0;            // 每次固定步推进 +1（消费方可据此判断本帧状态是否变化）
};

/// 启动时调用一次（初始化累加器/时间戳）。
void init();

/// 每渲染帧调用一次（须在 processWin32Input/trackCursor 之后、各 GPU 消费方之前）。
/// @param curTime platformGetTime()/glfwGetTime()（秒）。内部按 mouseFps 固定步长推进平滑状态。
void update(double curTime);

/// 读取当前平滑状态（引用；主线程单线程访问，无需加锁）。
const State& get();

/// 输入层(trackCursor)每帧喂入光标命中域，供 update() 组合出图片域 leftDown：
///   @param topIsClient  光标处顶层窗口==本程序主窗口（壁纸模式恒 true）
///   @param overUiPanel  光标位于任意 ImGui 独立面板/弹窗矩形上
/// 默认(true,false)=宽松旧语义；未喂入前不收紧（防非输入路径回归）。
void setPointerDomain(bool topIsClient, bool overUiPanel);

/// #2663八轮 调试光标覆盖（debug-server sky域/自动化注入，任意线程安全）：
/// frames>0 期间以 (x,y)（屏幕坐标像素，同 GetCursorPos 域）作为原始光标源，
/// 配额耗尽后恢复真实光标 — 无头环境可验证真实鼠标消费链路（水波/粒子/云轨迹）。
void setDebugPosition(float x, float y, int frames);

/// 读取当前调试覆盖状态；返回是否仍处于覆盖期。
bool getDebugPosition(float& x, float& y, int& frames);

} // namespace mousesample
