// main_dx11.cpp / main_startup.cpp 内部共享符号 — #3114 巨型函数拆分(纯搬运)
// 仅限这两个 TU 之间使用; 对外符号仍走各自模块头。
// 铁律: 新代码禁止往 >500 行的函数尾部追加(拆分收敛, 见 docs/refine1.md §6)。
#pragma once
#include <cstdint>
#include <string>

// ---- mainImpl 启动段产出(原 main_dx11.cpp 内局部变量, 拆分后经此结构传回) ----
struct MainStartupState {
    std::string pathArg;      // 首参路径(--lua/--run 等消费; 主循环 pre 段用)
    int exitSec = 0;          // --exit-sec N(主循环自动退出)
    bool openParticle = false;  // 启动参数要求开粒子面板
    double tStart = 0;        // 启动计时锚点(mainImpl 起点秒)
    double tPluginStart = 0;  // 插件段起点(启动分项打印)
    bool inputIsMusic = false;  // 首参是音乐文件(常驻/滚轮模式分支)
};

// 启动段主体(原 mainImpl 1889..3620: AppX剥离/自校验/D3D早期创建/WARP先行/
// 崩溃捕获/参数解析/安装预热/单实例/debug-server/目录扫描/图像列表)。
// 无 early-return 路径(恒定返回), 返回后 mainImpl 继续"屏幕尺寸"段。
void mainImplStartup(int argc, char** argv, MainStartupState& st);

// ---- 原 main_dx11.cpp 文件级 static, 拆分后两 TU 共享(extern 化) ----
// 保存原始命令行(截图模式等子模块经 getAppArgs 查询)
extern int s_appArgc;
extern char** s_appArgv;
// --lua 参数状态(mainImplStartup 预扫赋值; fccLuaPumpTick/Drain 消费)
extern std::string s_luaCode;
extern bool s_luaIsFile;
extern int64_t s_luaTaskId;
extern bool s_luaDone;
extern double s_luaFirstTry;
// --run <name> 参数状态(fccRunPumpTick 消费)
extern std::string s_runName;
extern int64_t s_runTaskId;
extern bool s_runDone;
extern double s_runFirstTry;
extern double s_runLastTry;
// 媒体先行预热 gate(startup 装置; 主循环早 kick 消费)
extern void* g_bootWarmupGate;  // HANDLE(避免拖 windows.h)
extern bool g_bootWarmupAllow;
// WARP 先行图判定(startup kick + 主循环 WARP/DX 交班消费)
bool isWarpStaticImagePath(const char* utf8Path);
// --lua 结果打印(main_dx11.cpp 定义; main_startup.cpp fccLuaPumpDrainOnExit 亦调用)
void fccLuaPrintResult(const std::string& result);
// 启动计时基准(main_dx11.cpp 定义, startup 段置位; dx11_context/dx11_sky 等各自 extern)
extern double g_fccBootT0;
// 0字节图片文件 → 进编辑模式挂起状态(main_dx11.cpp 定义, 图像列表段写入)
extern bool g_pendingEnterEditor;
extern std::string g_pendingEditorPath;
// 主循环帧号(main_dx11.cpp 定义/每帧++; frame_diag 段只读)
extern int g_frameNo;

// ---- #3114 主循环段拆分(main_frame_input.cpp / main_frame_diag.cpp) ----
// Win32 消息泵+输入核心(原 mainImpl 3500..3584): t* 阶段计时引用传出;
// curTimeOut 透传段内 curTime(pre 段/渲染链消费)
void frameInputStep(double& tPump, double& tHit, double& tInput, double& tCursor,
                    double& curTimeOut);
// (#16858) 鼠标交互帧标记(main_frame_input.cpp 实现): WARP 软渲染帧率低
// 时 hover/点击帧冻结重渲染段, composite+UI 照常刷新(点击反馈不被慢帧拖死)。
bool inputFrameSawMouse();    // 本帧消息泵是否见到鼠标消息
// 帧时序诊断(原 mainImpl 7683..7850): t* 只读传值; s_prevFrameTotal 引用传出
// (doRender 主链自适应物理步数消费)
void frameDiagStep(double frameStart, double tUI, double tHit, double tVideo, double tPlugin,
                   double tPhysics, double tMesh, double tPart, double t3D, double tPresent,
                   double tPump, double tInput, double tCursor, double tPre, double tPending,
                   double tNav, double tDxBegin, double tImGui, double& s_prevFrameTotal);

// ---- #3313 refine3项19第6弹: mainImpl 主循环域拆分(main_frame_*.cpp, 纯搬运) ----
// 当前渲染阶段标记(原 mainImpl 函数级 thread_local, 拆分后跨TU共享; SEH/catch读)
extern thread_local std::string g_curStageStr;
// 主线程看门狗槽(main_dx11.cpp 定义; 帧头 beat 消费)
extern int s_wdMainSlot;
// 卡顿诊断线程快照(main_dx11.cpp 定义; 帧头卡顿诊断段消费)
void dumpStallThreadSnapshot(double dtMs, bool force);
// 粒子域函数(原 mainImpl 内 lambda, C1 提升为 main_dx11.cpp 文件级; 跨TU共享)
void kickParticleInitAsync(bool openPanel, bool wantWater, int fbW, int fbH);
void pumpParticleAsync();
// --lua/--run pump(原 main_dx11.cpp 文件级 static, 拆分后 extern 化)
void fccLuaPumpTick(double curTime);
void fccRunPumpTick(double curTime);
// 主循环帧头(原 mainImpl 3433..3546, main_frame_pre.cpp): 返回true=--exit-sec
// 到期应退出主循环(原break); frameStart/dbgSkip/t* 引用传出(后续段消费)
bool frameLoopHeadStep(int exitSec, bool& running, double& frameStart, unsigned& dbgSkip,
                       double& tPump, double& tHit, double& tInput, double& tCursor,
                       double& tPre, double& tPending, double& tNav, double& tDxBegin,
                       double& tPlugin, double& tPhysics, double& t3D, double& tPresent,
                       double& tVideo, double& tUI, double& tMesh, double& tPart,
                       double& tImGui);
// pre 段(原 mainImpl 3553..3666): 目录排序/粒子泵/视频补装/MPV关联/插件格式
void framePreStep(int fbW, int fbH, const std::string& pathArg, double& tPre);
// plugin 段(原 mainImpl 3668..3715): 插件update/lua pump/声浪声场
void framePluginUpdateStep(double curTime, double& tPlugin);
// 媒体pending段(原 3469..3698, main_frame_media.cpp): 挂起图像/渐进上传/GIF/WebP
void frameMediaPendingStep(double curTime, double& tPending);
// 动画tick段(原 3700..3978): GIF/SVG/WebP/Cursor/FCP/WebM 动画帧更新
void frameAnimTickStep(double curTime);
// FBX查看器段(原 3980..4092): FBX pending/查看器/编辑器动画/字体/busy
void frameFbxViewerStep(int fbW, int fbH, double curTime);
// ImGui输入事件待消费标志(main_dx11.cpp WndProc写; main_frame_ui.cpp 读清)
extern bool s_imguiInputPending;
// UI交互/休眠门段(原 3478..3685, main_frame_ui.cpp): 返回true=跳帧(原continue);
// frameContentChanged/dirtyWasSet/sceneSigStatic 引用传出(渲染门消费)
bool frameUiSleepGateStep(double curTime, bool& frameContentChanged, bool& dirtyWasSet,
                          bool& sceneSigStatic, double& s_widCompNextDueT);
// 导航动作段(原 3687..3757): 延迟删除/改名/退出/壁纸/导航
void frameNavActionStep(double curTime, double& tNav);
// ImGui建帧段(原 3759..3793): renderFrame/updateViewerFrameLogic 分叉
void frameImGuiBuildStep(double curTime, double& tUI);
// 布料物理段(原 3800..3875): 原goto早退=函数return; physicsFixedDt/tPhysics引用传出
void framePhysicsStep(double curTime, unsigned dbgSkip, double& physicsFixedDt,
                      double s_prevFrameTotal, double& tPhysics);
