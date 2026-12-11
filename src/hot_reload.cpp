// ============================================================================
// hot_reload.cpp — 资源热重载中心 实现
// ============================================================================
#include "hot_reload.h"

#include "hot_reload_error.h"     // reportError (报错独立窗口)
#include "i18n.h"                 // _() (报错标题i18n)
#include "config.h"               // g_config (本地扩展目录; #9320)
#include "shader_manager.h"
#include "viewer.h"               // g_viewer.showToast
#include "log.h"
#include "worker_pool.h"   // #3115 命名线程生命周期（非Windows后台任务分支）
#include "main_dispatch.h"        // fcc::mainThreadPost (主线程marshal)
#include "dx11_context.h"         // Dx11RenderShaderBuild / dx11HoldPipelineReload
                                      // dx11LastShaderError / dx11CompileStats
#include "dx11_sky.h"             // #10138 特效组后台编译/换装
#include "dx11_ocean.h"
#include "dx11_ocean_fft.h"
#include "dx11_ripples.h"
#include "dx11_sway.h"
#include "dx11_ornament.h"
#include "softbody_gpu.h"         // SbShaderBuild
#include "contour_fit_gpu.h"      // #2228 contour组后台编译/换装
#include "particle/particle_system.h"  // g_particleSystem(FS) / ReloadProgs
#include "particle/particle_ui.h"      // particleRunOnOwner / particleRouteActive
#include "plugins/plugin_host.h"  // plugins().luaExec
#include "watchdog.h"             // suspendAll(重载周期内看门狗放宽)
#include "fpk.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "platform_win32.h"   // #2228 g_fccExiting(退出排空: 锁等待早退)
#endif

namespace hotreload {
namespace fs = std::filesystem;

namespace {

double nowSec() {
    return std::chrono::duration<double>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// ---- 看门狗协作窗口(#10504) ----
// 周期起点悬置时长(冷缓存全族编译+跨实例ShBuild锁等待可超60s, 窗口内
// 看门狗只延迟不漏检)与周期全部完成后的收敛尾窗(换装落地后的首绑帧:
// 驱动对新shader的首次JIT实测可等待5~9s — 6份误报报告同签名)。
constexpr uint32_t kCycleWindowMs = 180000;
constexpr uint32_t kCycleTailMs = 20000;

// ---------------------------------------------------------------- 全局状态
std::atomic<bool> s_run{false};
std::thread s_watchThr;
int (*s_legacyFallback)() = nullptr;

#ifdef _WIN32
// ---- 后台编译job线程 (#2217/#2228铁律: **纯D3DCompile产blob, 零设备
// Create\*调用** — Create*Shader与主线程Present并发在NVIDIA驱动有崩溃
// 路径, 实锤nvwgf2umx驱动线程C0000005; particles/softbody组blob→Create*
// 统一经particleRunOnOwner/mainThreadPost回owner主线程adopt;
// F#2173: 借用ctx/wgl段整体移除, 保留job队列架构) ----
std::thread s_glThr;   // (#2595) Windows实际线程=s_glThrH(8MB栈, 见下方helper); 保留非Windows路径
HANDLE s_glThrH = nullptr;   // (#2595) d3dcompiler编fish深递归需8MB栈(std::thread默认1MB溢出C00000FD实测)
std::mutex s_glMtx;
std::condition_variable s_glCv;
std::deque<std::function<void()>> s_glJobs;
bool s_glStop = false;
// #2228 退出排空有界化: s_glBusy=GL线程正在执行job(s_glMtx保护);
// s_glIdleCv在job间空闲时通知 — shutdown有界等待(8s)超时则detach,
// 由 fccForceExitNow 的 TerminateProcess 硬杀兜底(旧版无条件join等
// 在飞重建跨实例锁等待可达分钟级 = 退出卡死感)。
bool s_glBusy = false;
std::condition_variable s_glIdleCv;

void glThreadLoop() {
    for (;;) {
        std::function<void()> j;
        {
            std::unique_lock<std::mutex> lk(s_glMtx);
            s_glBusy = false;
            s_glIdleCv.notify_all();   // 空闲通知(退出等待方)
            s_glCv.wait_for(lk, std::chrono::milliseconds(400),
                            [] { return s_glStop || !s_glJobs.empty(); });
            if (s_glStop) break;
            if (s_glJobs.empty()) continue;
            j = std::move(s_glJobs.front());
            s_glJobs.pop_front();
            s_glBusy = true;
        }
        j();
    }
}

void postGlJob(std::function<void()> f) {
    {
        std::lock_guard<std::mutex> lk(s_glMtx);
        s_glJobs.push_back(std::move(f));
    }
    s_glCv.notify_all();
}
#endif  // _WIN32

// ---------------------------------------------------------------- 周期完成跟踪
// 一个热重载周期 = pollEvents一次触发; 全部后台组完成 → toast。
// 任一组失败 → toast报首个具体错误(编译器infoLog/D3D错误文本, 截断
// 单行化)。
// 世代安全: 按seq独立跟踪各周期, 连续派发(冷却期间上轮组未完成)时
// 互不覆盖, 各周期完成即报。
struct CycleState {
    std::string label;
    int total = 0, done = 0, failN = 0;
    std::string firstErr;
    std::string fullErr;    // 全部失败组完整错误(多行, 报错窗口用)
    bool silent = false;   // 纯注入派发(files空=lua启动/守护重提交, 非
                           // 用户文件改动)成功不toast; 失败仍toast
    bool success = true;   // #2103: 周期成败(cycleDone 置位, i18n解耦文本前缀)
};
std::mutex s_cycMtx;
std::map<unsigned long long, CycleState> s_cycles;
unsigned long long s_cycleSeq = 0;
// 自上次失败以来已报过成功 — silent纯注入成功仅失败后首次报(修复闭环),
// 守护(fishtank 1.2s持续注入)不刷屏; 初始true=启动期注入成功不报。
// failed时重置。
bool s_successReported = true;

// ---- #2077 lua事件总线投递(shader_compiled/hot_reload) ----
// 经 plugins().luaExec 在 lua worker 线程同步 emit 到订阅者(自定义事件
// 与订阅同线程分发, 零序列化直发); 无订阅者时emit为空操作。
std::string jsonEsc(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if ((unsigned char)c < 0x20) {   // 控制字符\u化
                    char b[8];
                    snprintf(b, sizeof(b), "\\u%04x", c);
                    out += b;
                } else out += c;
        }
    }
    return out;
}

void emitLuaEvent(const char* event, const std::string& payloadJson) {
    std::string code = std::string("if fcc and fcc.events then fcc.events"
                                   ".emit('") + event + "', " + payloadJson +
                       ") end";
    plugins().luaExec(code.c_str());
}

// 最近完成周期快照(rpc hotreload.status数据源)
std::mutex s_lastMtx;
std::string s_lastLabel;
bool s_lastOk = false;
double s_lastDoneAt = 0.0;      // nowSec()时刻, 0=无

std::string firstLineClamped(std::string s, size_t maxLen) {
    // 取首行(编译器错误关键行)+截断; 去尾空白
    size_t nl = s.find('\n');
    if (nl != std::string::npos) s.resize(nl);
    if (s.size() > maxLen) s.resize(maxLen);
    while (!s.empty() && (s.back() == '\r' || s.back() == ' '))
        s.pop_back();
    return s;
}

unsigned long long cycleBegin(const std::string& label, int n, bool silent) {
    std::lock_guard<std::mutex> lk(s_cycMtx);
    unsigned long long seq = ++s_cycleSeq;
    CycleState& c = s_cycles[seq];
    c.label = label;
    c.total = n;
    c.silent = silent;
    if (s_cycles.size() > 8)   // 防御: 异常滞留的老周期不无限累积
        s_cycles.erase(s_cycles.begin());
    // 重载周期内 Shader 编译/主线程换装等长操作合法停顿 → 看门狗全局放宽
    // (周期全部完成时 cycleDone 以短尾窗收敛 — 完成计数已移至主线程换装
    // 落地之后, 见 dispatchFxGroup/dispatchParticles)
    watchdog::suspendAll(kCycleWindowMs);
    return seq;
}

// 组完成上报: ok=false时err=具体错误(编译infoLog等, 完整多行文本)
void cycleReport(unsigned long long seq, const char* group, bool ok,
                 const std::string& err) {
    std::lock_guard<std::mutex> lk(s_cycMtx);
    auto it = s_cycles.find(seq);
    if (it == s_cycles.end()) return;
    if (!ok) {
        if (it->second.failN == 0)
            it->second.firstErr =
                firstLineClamped(err.empty() ? "(无错误详情)" : err, 140);
        it->second.failN++;
        // 完整错误按组累积(组名标题行+完整文本, 报错窗口显示)
        if (it->second.fullErr.size() < 12288) {   // 防御上限
            if (!it->second.fullErr.empty()) it->second.fullErr += "\n";
            it->second.fullErr += std::string("── ") + group + " ──\n" +
                                  (err.empty() ? "(无错误详情)" : err);
        }
    }
}

// 周期完成收尾(done==total, s_cycMtx锁外调用): 事件+toast+报错窗口。
// #2228 从 cycleDone 抽出 — cycleAbandon 混批"全部其余组已完成"路径复用。
void cycleFinish(CycleState c) {
    std::string text, fullErr, label;
    double dur = 3.0;
    bool silent = c.silent, failed = false;
    label = c.label;
    if (c.failN > 0) {
        failed = true;
        fullErr = std::move(c.fullErr);
        char buf[512];
        snprintf(buf, sizeof(buf), _("重载失败(%d组, 保留旧): %s"), c.failN,
                 c.firstErr.c_str());
        text = buf;
        dur = 6.0;
    } else {
        char buf[512];
        snprintf(buf, sizeof(buf), _("已重载: %s"), c.label.c_str());
        text = buf;
    }
    // #2077: hot_reload事件(lua events.emit) + 状态快照(rpc status)。
    // 在silent早退**之前**: silent只免toast, 事件照发(扩展等待就绪信号)。
    {
        {
            std::lock_guard<std::mutex> lk(s_lastMtx);
            s_lastLabel = label;
            s_lastOk = !failed;
            s_lastDoneAt = nowSec();
        }
        char p[512];
        snprintf(p, sizeof(p), "{label=\"%s\", ok=%s, error=\"%s\"}",
                 jsonEsc(label).c_str(), failed ? "false" : "true",
                 jsonEsc(failed ? firstLineClamped(fullErr.empty() ? text
                                                                   : fullErr,
                                                   200)
                                : "")
                     .c_str());
        emitLuaEvent("hot_reload", p);
    }
    // 纯注入派发(lua启动登记/守护重提交)成功=非用户动作, 不打扰;
    // 失败=真实问题(bad注入编译错误), 照常toast报具体错误。
    // silent成功仍走成功报告判定(失败后首次成功=修复闭环, 下方)。
    if (silent && !failed && s_successReported) {
        LOGD("[hot-reload] toast(silent, 纯注入成功不弹): %s\n",
                 text.c_str());
        return;
    }
    // (#2893) toast 身份键: 重载失败/已重载类文本拼接动态内容(组数/首错/
    // label), 全文哈希致「不再提示」屏蔽失效 → 传稳定类别键按类屏蔽
    g_viewer.showToast(text, dur, failed ? kToastColReloadFail : kToastColReloadOk,
                       failed ? "重载失败" : "已重载");
    LOGD("[hot-reload] toast: %s\n", text.c_str());   // headless验证
    // 重载失败弹独立报错窗口(只读文本框贴图片左侧, 追加不覆盖,
    // 清除/关闭按钮), 显示完整错误文本(toast只有首行截断); 成功不弹。
    // 成功经 reportInfo 追加(仅窗口已打开时)。silent纯注入成功仅"失败后
    // 首次"报(用户清除/修好注入=修复闭环; 守护fishtank等1.2s持续注入
    // 成功不刷屏), 非silent(用户文件改动)每次报; 任何成功报告置位,
    // 失败重置。
    if (failed) {
        s_successReported = false;
        reportError(std::string(_("重载失败")) + ": " + label,
                    fullErr.empty() ? text : fullErr);
    } else {
        if (reportInfo(std::string(_("重载成功")) + ": " + label,
                       _("已恢复, 当前使用最新版本")))
            s_successReported = true;
        else if (!silent)
            s_successReported = true;   // 窗口未开丢弃也算已报(不回静默toast)
    }
}

void cycleDone(unsigned long long seq) {
    CycleState c;
    {
        std::lock_guard<std::mutex> lk(s_cycMtx);
        auto it = s_cycles.find(seq);
        if (it == s_cycles.end()) return;
        if (++it->second.done < it->second.total) return;
        c = std::move(it->second);
        s_cycles.erase(it);
        if (s_cycles.empty())   // 周期全部完成: 放宽窗口收敛为短尾窗
            watchdog::suspendAll(kCycleTailMs);   // (换装后首绑帧驱动JIT仍需覆盖)
    }
    cycleFinish(std::move(c));
}

void runBg(std::function<void()> f) {   // 稀疏事件(≥10s冷却), 短命线程可接受
#ifdef _WIN32
    dx11RunCompileThread(std::move(f));   // (#2595) 8MB栈(d3dcompiler fish深递归; 原std::thread默认1MB)
#else
    fcc::threads::spawn("hotreload/bg", std::move(f));   // #3115: 命名注册（非Windows fallback）
#endif
}

// toast标签清洗 — 生成lua单引号字符串语法安全(文件名含'/"/\时
// 会破坏重跑代码语法导致整个重载失败)
std::string sanitizeLabel(std::string s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c == '\'' || c == '"' || c == '\\') continue;
        if ((unsigned char)c < 0x20) continue;
        out += c;
    }
    return out;
}

// 周期静默放弃(未就绪/在飞跳过等非失败场景): 不发toast, dirty由调用方
// 语义保留, 冷却后下轮重试。
// #2228 混批(一个周期多组共享seq): 仅递减本组计数 — 其余组全完成时走
// cycleFinish照常收尾(旧实现整周期erase: particles在飞跳过会吞掉同批
// render/hold的成功/失败上报 = 用户改shader零反馈)。
// 单组周期(total==1)保持原静默丢弃语义。
void cycleAbandon(unsigned long long seq) {
    CycleState c;
    bool finish = false;
    {
        std::lock_guard<std::mutex> lk(s_cycMtx);
        auto it = s_cycles.find(seq);
        if (it == s_cycles.end()) return;
        if (it->second.total > 1) {
            if (--it->second.total <= it->second.done) {
                c = std::move(it->second);
                s_cycles.erase(it);
                if (s_cycles.empty()) watchdog::suspendAll(kCycleTailMs);
                finish = true;
            }   // 否则: 其余组未完成, 周期保留待其 cycleDone
        } else {
            s_cycles.erase(it);
            if (s_cycles.empty()) watchdog::suspendAll(kCycleTailMs);
        }
    }
    if (finish) cycleFinish(std::move(c));
}

// ---------------------------------------------------------------- particles组
// 派发合并 — 上轮派发的adopt/clearInjectDirty尚在owner队列时
// (启动期RPC风暴占用worker), injectDirty未清会按冷却节奏反复触发重复
// 全HIT重建; 在飞期间跳过本轮(dirty保留, 冷却后重试), owner落地即恢复。
std::atomic<bool> s_partInflight{false};

// base形态程序集补编 + last-good快照推进延迟到空闲窗口执行(不与换装
// 周期的注入版冷编背靠背, 避免两段驱动级大编译互踩卡死粒子模拟);
// base集只服务"下次启动秒显"(优化项, 非本轮换装所需) → 周期内只剩一次
// 必要编译。快照推进不变式: 只在 base 成功后推进(见 runBaseSnapshotJob
// 的 version 守护)。
constexpr double kBaseSnapIdleSec = 5.0;    // 最后一次换装完成→空闲阈值
// (#2233实测: 20s时用户开关图片的短会话(<20s)永不收敛, 每次启动都弹
//  "N个粒子shader已更新"toast — 降到5s: 换装(adopt)已落地, 与bg编译
//  互踩由s_partInflight守护, 5s空闲足够安全)
std::mutex s_baseMtx;
double s_baseSnapAt = 0.0;                  // 0=未arm; >0=可执行时刻

void armBaseSnapshot(double at) {
    std::lock_guard<std::mutex> lk(s_baseMtx);
    if (at > s_baseSnapAt || s_baseSnapAt <= 0.0) s_baseSnapAt = at;
}

// GL后台线程执行: base集补编 + 快照推进(带并发内容变化守护)
void runBaseSnapshotJob() {
    if (s_partInflight.load()) {
        // 换装周期到达: 不抢驱动编译(避免重回两段背靠背互踩); 重arm稍后
        // 重试 — 周期若为sig-skip(内容未变)不会自行arm, 不重arm则丢失收敛。
        armBaseSnapshot(nowSec() + 5.0);
        return;
    }
    unsigned v0 = shaderMgr::version();
    // (#2349) base补编同样并行(原串行19条+锁等待=空闲窗口大编译)
    // (#2517) WARP软件适配器例外: 虚机vCPU配额下8编译线程饱和抢占,
    // 主线程饿死17-24s(win10 VM watchdog实测) — 串行单线程(低优先级
    // 已由dx11ApplyBgCompilePriority), 23条×~200ms级≈5s后台慢编不卡UI。
    const bool warpSerial = dx11IsWarpSoftwareAdapter();
    if (particles::ParticleSystem::buildBaseProgramSet(false,
                                                       /*parallel=*/!warpSerial,
                                                       /*fullSet=*/true)) {
        if (shaderMgr::version() != v0) {
            // 编译期间有新派发(源码可能变了): 不推进快照防混合集, 稍后重试
            LOGD("[hot-reload] #2547 补编期间版本前进(源码/激活集变化), "
                     "稍后重试\n");
            armBaseSnapshot(nowSec() + 5.0);
            return;
        }
        // (#2547) 注入版全套键落盘 — 当前注入态(含扩展)程序集预编, 保证
        // 下次启动 injectedSetCacheHot 全命中 → 直达注入版零热重载。
        // arm即上次换装/init后≥5s空闲, 注入态已稳定; 缓存全HIT零成本。
        particles::ParticleSystem::precompileInjectedSet(false, !warpSerial,
                                                         /*fullSet=*/true);
        LOGI("[hot-reload] #2547 注入版程序集空闲补编完成(下次启动直达)\n");
        int snap = shaderMgr::snapshotLastGood();
        if (snap > 0)
            LOGI("[hot-reload] #1990 last-good快照已空闲收敛到最新源码(%d文件)\n",
                     snap);
    } else {
        LOGW("[hot-reload] #1990 base程序集构建失败, 快照保持旧版(下次周期重试)\n");
    }
}

// watcher线程(150ms)调用: 空闲窗口(无在飞换装+到期)派发base补编job
void maybeRunBaseSnapshot(double now) {
    {
        std::lock_guard<std::mutex> lk(s_baseMtx);
        if (s_baseSnapAt <= 0.0 || now < s_baseSnapAt) return;
    }
    if (s_partInflight.load()) return;   // 换装中: 不摘arm(完成时会顺延)
#ifdef _WIN32
    if (!particles::particleRouteActive())
        return;   // owner路由未就绪(主线程兜底模式): 不补编
#endif
    {
        std::lock_guard<std::mutex> lk(s_baseMtx);
        s_baseSnapAt = 0.0;
    }
    LOGI("[hot-reload] #1990 空闲窗口: 后台补编base程序集+推进last-good快照\n");
    postGlJob(runBaseSnapshotJob);
}

void dispatchParticles(unsigned long long seq) {
#ifdef _WIN32
    // 启动静默期 — worker part1(JIT哑帧)完成前跳过派发(bg共享ctx编译
    // 与JIT哑帧驱动级互踩)。collectLocked已消费文件dirty。
    // (#2547) 不再 markGroupDirty 重标: injectDirty持留(延迟消费语义)+
    // 冷却节奏重派 = 首帧迟迟未就绪(视频模式让路22s/慢init)时每~1.2s
    // dispatch+跳过无限循环刷日志(19:53会话实录60s+)。改为清 injectDirty
    // 终止循环 + 首帧就绪事件(setOwnerFirstFrameDone→markGroupDirty)一次性
    // 重派; 静默期消费的文件dirty由组重建的sig比对自愈(源码变→sig变→
    // 真重建, 内容未变→零成本skip, 不依赖dirty标志)。
    if (!particles::ownerFirstFrameDone()) {
        static double s_lastSkipLog = -10.0;
        if (nowSec() - s_lastSkipLog > 2.0) {
            LOGD("[hot-reload] particles组启动静默期, 跳过派发(首帧就绪后事件重派)\n");
            s_lastSkipLog = nowSec();
        }
        cycleAbandon(seq);
        shaderMgr::clearInjectDirtyAll();
        return;
    }
    bool idle = false;
    if (!s_partInflight.compare_exchange_strong(idle, true)) {
        LOGD("[hot-reload] particles组在飞, 跳过本轮派发(冷却后重试)\n");
        cycleAbandon(seq);
        // 同静默期 — 在飞期文件dirty已被collect消费, 重标防丢失
        shaderMgr::markGroupDirty("particles");
        return;
    }
    unsigned gen = shaderMgr::injectGen();
    if (particles::particleRouteActive()) {
        LOGD("[hot-reload] particles组后台编译开始 (via=hr-bg)\n");
        postGlJob([gen, seq] {
            particles::ParticleSystem* sysArr[2] = {particles::g_particleSystem,
                                                    particles::g_particleSystemFS};
            bool anyBuilt = false, anyFail = false, anyRealProg = false;
            std::string firstErr;   // 首个失败系统具体错误(粘性cache)
            for (particles::ParticleSystem* sys : sysArr) {
                if (!sys || !sys->isReady()) continue;
                auto n =
                    std::make_shared<particles::ParticleSystem::ReloadProgs>();
                anyBuilt = true;
                if (!sys->buildReloadProgs(*n)) {
                    // 编译失败: owner线程走adopt失败分支(保留旧+错误上报)
                    LOGW("[hot-reload] particles后台编译失败, 保留旧shader\n");
                    if (!anyFail) firstErr = dx11LastShaderError();
                    anyFail = true;
                    particles::particleRunOnOwner([sys] {
                        particles::ParticleSystem::ReloadProgs z;
                        sys->adoptReloadProgs(z);
                    });
                } else {
                    if (!n->items.empty())
                        anyRealProg = true;   // 真实编译(sig-skip全items空)
                    particles::particleRunOnOwner([sys, n] {
                        sys->adoptReloadProgs(*n);
                    });
                }
            }
            // 失败按**组**上报一次(主/FS两系统同源编译, 逐系统上报
            // 会把"1组"虚报成"2组")
            if (anyFail) cycleReport(seq, "particles", false, firstErr);
            // 全部构建成功且有真实编译(sig-skip的注入守护重派发不算)
            // → arm空闲base补编+快照推进(kBaseSnapIdleSec后, 见
            // maybeRunBaseSnapshot), 保证last-good快照收敛到最新源码
            // (否则每次启动先旧秒显再等后台换装)。失败不arm(下次周期重试)。
            if (anyBuilt && !anyFail && anyRealProg)
                armBaseSnapshot(nowSec() + kBaseSnapIdleSec);
            if (!anyBuilt)   // 两系统都未就绪: 静默放弃(dirty保留重试)
                cycleAbandon(seq);
            if (anyBuilt) {
                // injectDirty延迟清除: FIFO保证在两个adopt job之后;
                // 同时落地"在飞"标记(此后新派发不再被合并)。
                // #2077: 编译失败保留dirty(keepDirty=true) — watcher按
                // 冷却节奏自动重编直到成功(dedupe拦同内容重提交, dirty
                // 再被清=失败的注入本进程内永不重试, tetris平面方块悬案
                // 根因)。连续失败10次(语法错误等永久故障)停止重试防无限
                // 空转, 等待内容变化再触发。
                static unsigned s_failStreakGen = 0;
                static int s_failStreak = 0;
                bool keepDirty = false;
                if (anyFail) {
                    if (s_failStreakGen != gen) {
                        s_failStreakGen = gen;
                        s_failStreak = 0;
                    }
                    if (++s_failStreak < 10) {
                        keepDirty = true;
                    } else {
                        LOGW("[hot-reload] #2077 particles组重建连续"
                                 "失败%d次, 停止重试(等待注入内容变化)\n",
                                 s_failStreak);
                    }
                } else {
                    s_failStreak = 0;
                }
                particles::particleRunOnOwner([gen, keepDirty, seq] {
                    shaderMgr::clearInjectDirtyIfUnchanged(gen, keepDirty);
                    s_partInflight.store(false);
                    // FIFO 队列保证本 job 在两系统 adopt job 之后: 完成
                    // 计数随换装落地(防看门狗放宽窗口在换装前被撤而误报
                    // 卡死, #10504)
                    cycleDone(seq);
                });
            } else {
                s_partInflight.store(false);   // 未就绪: 释放标记, dirty保留重试
                // !anyBuilt 已由上方 cycleAbandon 收尾; 不再计数 — 旧代码
                // 此处还无条件 cycleDone, 混批周期会被 abandon(减total)+
                // done(加done)双计数提前收尾(其余组仍在飞即toast+撤看门狗窗口)
            }
        });
        return;
    }
#endif
    // legacy(diag)模式/worker路由未就绪: 主线程同步兜底
    // 未就绪早退(返回0)静默放弃 — 不发假"已重载"也不发失败toast
    // (非编译错误, 冷却后自动重试); dirty保留。
    fcc::mainThreadPost([seq] {
        bool ran = s_legacyFallback && s_legacyFallback() == 1;
        if (ran) cycleDone(seq);   // 完成计数(主线程执行后)
        else cycleAbandon(seq);
        s_partInflight.store(false);
    });
}

// ---------------------------------------------------------------- shader组分发
// #10138: 特效组(sky/ocean/oceanfft/ripples/sway/ornament)后台编译+主线程
// 换装 — 与 render/softbody 同模式。主线程帧路径 ensureShaders 已查询化
// (旧shader继续渲染=画面不冻结), 编译成败在本周期如实上报(成功toast/
// 失败toast+报错窗口)。组级原子闸在飞时放弃本轮(dirty重标, watcher冷却
// 后重派); end() 在主线程 adopt 之后放闸 → 连续周期不乱序。
template <typename Build>
void dispatchFxGroup(unsigned long long seq, const char* group,
                     bool (*tryBegin)(), bool (*compile)(Build&),
                     void (*adopt)(Build&), void (*end)()) {
    if (!tryBegin()) {
        LOGD("[hot-reload] %s组在飞, 跳过本轮派发(冷却后重试)\n", group);
        cycleAbandon(seq);
        shaderMgr::markGroupDirty(group);
        return;
    }
    runBg([seq, group, compile, adopt, end] {
        auto b = std::make_shared<Build>();
        bool ok = compile(*b);
        // (#2349) 锁忙重试分支已随 ShBuild 锁协议退役删除: 编译全程无锁,
        // 失败=真实编译错误, 如实上报(cycleReport)。
        cycleReport(seq, group, ok, ok ? "" : dx11LastShaderError());
        // 完成计数必须随主线程换装落地: cycleDone 会收敛看门狗放宽窗口,
        // 后台线程立即计数=换装尚未执行窗口即被撤 → 主线程 Create*/首绑
        // 驱动JIT 超5s被看门狗误报卡死弹系统窗(#10504)
        fcc::mainThreadPost([b, ok, adopt, end, seq] {
            if (ok) adopt(*b);
            else b->release();   // 失败产物自清(旧shader保留继续渲染)
            end();
            cycleDone(seq);
        });
    });
}

void dispatchGroups(const std::vector<std::string>& files,
                    const std::vector<std::string>& groups) {
    // toast标签: 单文件=文件名(相对路径); 多文件=N着色器(i18n); 纯注入=注入
    // 载体文件(#2103: "shader注入"要显示实际文件 — 取
    // glsl/particle/inject/<hook>.glsl)。描述词一律 i18n + 正面表述("着色器/
    // 扩展着色器"), 禁用 inject/注入 等贬义词(风主钦定)。
    std::string label;
    {
        std::vector<std::string> labelFiles = files;
        if (labelFiles.empty())
            labelFiles = shaderMgr::getInjectFiles();
        if (labelFiles.empty()) {
            label = _("扩展着色器");   // 无载体文件的纯注入派发兜底(正面 i18n)
        } else if (labelFiles.size() == 1) {
            label = sanitizeLabel(labelFiles[0]);   // 真实相对路径文件名
        } else {
            std::string names;
            for (size_t i = 0; i < labelFiles.size() && i < 3; i++) {
                if (i) names += ", ";
                size_t p = labelFiles[i].find_last_of('/');
                names += p == std::string::npos ? labelFiles[i]
                                                : labelFiles[i].substr(p + 1);
            }
            if (labelFiles.size() > 3) names += " ...";
            char buf[512];
            snprintf(buf, sizeof(buf), _("%d个着色器(%s)"),
                     (int)labelFiles.size(), sanitizeLabel(names).c_str());
            label = buf;
        }
    }
    // 计数需异步执行的组 (ripples/sway/ornament=ensureShaders每帧自动, 不计)
    // 派发时间戳(steady_clock) — 冷却(≥10s)与去抖验证的诊断锚点
    // files空=纯注入派发(lua启动登记/守护重提交), 非用户文件改动
    // → 成功不toast
    const bool injectOnly = files.empty();
    LOGD("[hot-reload] dispatch @%.1fs label=%s groups=%zu%s\n",
             nowSec(), label.c_str(), groups.size(),
             injectOnly ? " (inject-only)" : "");
    int n = 0;
    for (auto& g : groups) {
        if (g == "render" || g == "dx11-hold" || g == "softbody" ||
            g == "particles" || g == "sky" || g == "ocean" || g == "oceanfft" ||
            g == "ripples" || g == "sway" || g == "ornament" || g == "contour")
            n++;
    }
    unsigned long long seq = cycleBegin(label, n, injectOnly);
    if (n == 0) {   // 仅自动重建组: version已bump, 下帧ensureShaders生效
        // #2100(风主): 自动重建组(sky/ocean/clouds/ripples等)无异步收尾方,
        // 必须立即关闭周期 — 旧版直接 return 把周期遗留在 s_cycles →
        // status().inFlight 永远≥1 = "正在编译着色器"提示编译结束也不隐藏
        cycleAbandon(seq);
        if (!injectOnly) {
            char buf[512];
            snprintf(buf, sizeof(buf), _("已重载: %s"), label.c_str());
            // (#2893) label动态 → 稳定身份键
            g_viewer.showToast(buf, 3.0, kToastColReloadOk, "已重载");
            LOGI("[hot-reload] toast: 已重载: %s\n", label.c_str());
        }
        return;
    }
    for (auto& g : groups) {
        if (g == "render") {
            // #2228 统一走 dispatchFxGroup: 组级闸防连续派发重叠编译;
            // bg纯blob编译(全族), 主线程换装
            dispatchFxGroup<render::Dx11RenderShaderBuild>(
                seq, "render", render::dx11RenderTryBeginBgCompile,
                render::dx11CompileRenderShadersBg,
                render::dx11AdoptRenderShaders, render::dx11RenderEndBgCompile);
        } else if (g == "dx11-hold") {
            // #2228 旧路径只释放对象(主线程lazy重编=撞锁卡UI); 改后台
            // 编译blob+主线程换装(ensure*查询化, 同六特效组模式)
            dispatchFxGroup<Dx11HoldBuild>(
                seq, "dx11-hold", dx11HoldTryBeginBgCompile,
                dx11HoldCompileBg, dx11HoldAdoptShaders, dx11HoldEndBgCompile);
        } else if (g == "contour") {
            // #2228 contour组首次接入热重载(原先编辑无重建+假toast);
            // 未初始化时compile返回true空build=静默跳过
            dispatchFxGroup<contourGpu::ContourBuild>(
                seq, "contour", contourGpu::tryBeginBgCompile,
                contourGpu::compileShadersBg, contourGpu::adoptShaders,
                contourGpu::endBgCompile);
        } else if (g == "softbody") {
            runBg([seq] {
                auto b = std::make_shared<sbgpu::SbShaderBuild>();
                bool ok = sbgpu::compileShadersGPUBg(*b);
                cycleReport(seq, "softbody", ok, ok ? "" : dx11LastShaderError());
                // 完成计数随主线程换装落地(同 dispatchFxGroup, 防看门狗
                // 放宽窗口在换装前被撤而误报卡死, #10504)
                if (ok)
                    fcc::mainThreadPost([b, seq] {
                        sbgpu::adoptShadersGPU(*b);
                        cycleDone(seq);
                    });
                else
                    cycleDone(seq);   // 无换装: 失败已上报, 直接完成
            });
        } else if (g == "particles") {
            dispatchParticles(seq);
        } else if (g == "sky") {
            dispatchFxGroup(seq, "sky", dx11sky::tryBeginBgCompile,
                            dx11sky::compileShadersBg, dx11sky::adoptShaders,
                            dx11sky::endBgCompile);
        } else if (g == "ocean") {
            dispatchFxGroup(seq, "ocean", dx11ocean::tryBeginBgCompile,
                            dx11ocean::compileShadersBg, dx11ocean::adoptShaders,
                            dx11ocean::endBgCompile);
        } else if (g == "oceanfft") {
            dispatchFxGroup(seq, "oceanfft", dx11oceanfft::tryBeginBgCompile,
                            dx11oceanfft::compileShadersBg,
                            dx11oceanfft::adoptShaders,
                            dx11oceanfft::endBgCompile);
        } else if (g == "ripples") {
            dispatchFxGroup(seq, "ripples", dx11ripples::tryBeginBgCompile,
                            dx11ripples::compileShadersBg,
                            dx11ripples::adoptShaders,
                            dx11ripples::endBgCompile);
        } else if (g == "sway") {
            dispatchFxGroup(seq, "sway", dx11sway::tryBeginBgCompile,
                            dx11sway::compileShadersBg, dx11sway::adoptShaders,
                            dx11sway::endBgCompile);
        } else if (g == "ornament") {
            dispatchFxGroup(seq, "ornament", dx11orn::tryBeginBgCompile,
                            dx11orn::compileShadersBg, dx11orn::adoptShaders,
                            dx11orn::endBgCompile);
        }
    }
}

// ---------------------------------------------------------------- extensions监视
struct FileSig {
    uint64_t mtime = 0;
    int64_t size = -1;
    bool operator!=(const FileSig& o) const {
        return mtime != o.mtime || size != o.size;
    }
};
std::map<std::string, FileSig> s_extSnap;   // key=extensions下相对路径('/')
bool s_extInit = false;
std::set<std::string> s_extPend;            // 冷却/静默期累积的变化文件
double s_extQuietUntil = 0.0;
double s_extCooldownUntil = 0.0;

// localDirs监视(#2077修复①): 本地扩展目录(绝对路径)与extensions包同语义
// 热重载。写入=主/HTTP线程(setLocalExtensionDirs, publishLocalExtensionDirsEnv
// 单一漏斗), 读取=watcher线程 → 互斥。seen=已入快照目录集('/'分隔):
// 新目录只吸收不触发(启动装载/addLocalPkgDir已执行, 触发即双跑)。
std::mutex s_localDirsMx;
std::vector<std::string> s_localDirsUtf8;
std::set<std::string> s_localSeenDirs;

std::string exeDirUtf8() {
#ifdef _WIN32
    wchar_t buf[MAX_PATH];
    if (GetModuleFileNameW(nullptr, buf, MAX_PATH) > 0) {
        std::wstring ws(buf);
        size_t p = ws.find_last_of(L'\\');
        if (p != std::wstring::npos) {
            std::wstring dir = ws.substr(0, p);
            int len = WideCharToMultiByte(CP_UTF8, 0, dir.c_str(), -1,
                                          nullptr, 0, nullptr, nullptr);
            if (len > 0) {
                std::string out(len - 1, '\0');
                WideCharToMultiByte(CP_UTF8, 0, dir.c_str(), -1, out.data(),
                                    len, nullptr, nullptr);
                return out;
            }
        }
    }
#endif
    return ".";
}

// ---- 扩展包运行期装载/卸载(#9320 本地扩展 + #2059 市场删除) ----
// lua 字符串字面量最小转义(单引号串用)
static std::string luaEsc(const std::string& s) {
    std::string e;
    for (char c : s)
        e += (c == '"' || c == '\\') ? std::string("\\") + c
                                     : std::string(1, c);
    return e;
}

// 生成并投递"卸载扩展包"lua: callbacks_drop(按来源目录前缀清幽灵回调) +
// lua.extensions 摘除(设置扩展页"运行中"状态同步)。dirPrefixU8 = 注册时
// 脚本来源目录前缀(尾部含分隔符; loadfile source 去掉'@'后的形式)。
static void emitUnloadCode(const std::string& pkg,
                           const std::string& dirPrefixU8) {
    std::string code = "do ";
    code += "pcall(function() if fcc.callbacks_drop then ";
    code += "fcc.callbacks_drop([[" + dirPrefixU8 + "]]) end end) ";
    // 清该包 register_type 注册的粒子类型(双系统发射器/活粒子/注册态
    // → 面板类别一并消失, #2059 风主: 删除扩展要删粒子+更新面板)
    code += "pcall(function() fcc.rpc('particle','kill_types_by_src',";
    code += "{prefix=[[" + dirPrefixU8 + "]]}) end) ";
    code += "pcall(function() local cur=fcc.env_get and ";
    code += "fcc.env_get('lua.extensions') or {} ";
    code += "local out={} for _,x in ipairs(cur or {}) do if x~='" +
            luaEsc(pkg) + "' then out[#out+1]=x end end ";
    code += "fcc.env_set('lua.extensions',out) end) ";
    code += "end";
    plugins().luaExec(code.c_str());
    LOGD("[hot-reload] 扩展包卸载清场: %s (prefix=%s)\n", pkg.c_str(),
             dirPrefixU8.c_str());
}
// loadExtensionPackage/unloadExtensionPackage 公共实现见匿名命名空间之后
// (外部链接; 本 TU 内经由上述 emitUnloadCode 复用)。

// localDirs收集+diff(#2077修复①): 根级*.lua非递归(镜像loadExtensionPackage
// 装载语义), 键"@<目录>/<文件>"('/'分隔; '@'前缀与磁盘包相对路径键恒不
// 冲突)。diffMode=true时对比s_extSnap填pend(extScan路径); 新目录(fresh)
// 只吸收不触发 — 启动装载/addLocalPkgDir已执行脚本, 再触发=双跑。目录
// 暂缺(盘上消失)不进cur → 键消失走既有删除清场。diskPkgs=磁盘一级子目录
// 名集(同名磁盘包优先, 镜像启动装载hasLabel去重语义)。seen收缩=已注销目录。
static void collectLocalExtFiles(bool diffMode,
                                 const std::set<std::string>& diskPkgs,
                                 std::map<std::string, FileSig>& cur,
                                 bool& newChange) {
    std::vector<std::string> dirs;
    {
        std::lock_guard<std::mutex> lk(s_localDirsMx);
        dirs = s_localDirsUtf8;
    }
    std::set<std::string> used = diskPkgs;   // 磁盘包名已占
    std::set<std::string> live;              // 本轮在册目录(keyDir)
    std::error_code ec;
    for (auto& d : dirs) {
        // 组件重组折叠重复分隔符+消点(与addLocalPkgDir存储规范化同构,
        // 保证键/清场前缀与loadfile来源严格一致)
        fs::path p;
        for (auto& c : fs::u8path(d)) p /= c;
        p = p.lexically_normal();
        std::string base = p.filename().u8string();
        if (base.empty() || !used.insert(base).second) continue;
        std::string keyDir = p.u8string();
        std::replace(keyDir.begin(), keyDir.end(), '\\', '/');
        live.insert(keyDir);
        bool fresh = s_localSeenDirs.insert(keyDir).second;
        if (!fs::is_directory(p, ec)) continue;   // 暂缺: 旧键走删除清场
        for (fs::directory_iterator it(p, ec), end; it != end;
             it.increment(ec)) {
            if (ec) break;
            if (!it->is_regular_file(ec)) continue;
            if (it->path().extension() != ".lua") continue;
            std::string key =
                "@" + keyDir + "/" + it->path().filename().u8string();
            FileSig sig;
            auto lwt = fs::last_write_time(it->path(), ec);
            if (!ec)
                sig.mtime = (uint64_t)lwt.time_since_epoch().count();
            sig.size = (int64_t)it->file_size(ec);
            if (ec) sig.size = -1;
            cur[key] = sig;
            if (diffMode && s_extInit && !fresh) {
                auto pit = s_extSnap.find(key);
                if (pit == s_extSnap.end() || pit->second != sig) {
                    s_extPend.insert(key);
                    newChange = true;
                }
            }
        }
    }
    for (auto it = s_localSeenDirs.begin(); it != s_localSeenDirs.end();) {
        if (live.count(*it))
            ++it;
        else
            it = s_localSeenDirs.erase(it);
    }
}

// force=true 绕过静默窗/冷却立即触发(Ctrl+L 强制扫描)。
// 返回: 实际投递重跑的扩展包数。
int extScan(double now, bool force = false) {
    std::error_code ec;
    fs::path extDir = fs::path(exeDirUtf8()) / "extensions";
    std::map<std::string, FileSig> cur;
    bool newChange = false;   // 静默窗只在新增变化时顺延(否则窗口
                              // 永不expire, 扩展重跑永不触发)
    std::set<std::string> diskPkgs;   // 磁盘一级子目录名(localDirs同名去重)
    // (目录不存在时ec重载的迭代器即end — 无早退, localDirs仍要扫#2077①)
    for (fs::recursive_directory_iterator it(extDir, ec), end; it != end;
         it.increment(ec)) {
        if (ec) break;
        // 跳过VCS/工具内部目录 — 扩展包常为git仓库, .git/index被任何
        // git命令刷新mtime(连只读status都刷新stat缓存)=未改文件也会
        // 误触发重跑; .peng/.fcc_cache同理,
        // temp=扩展自留临时目录。点开头文件(.gitignore等)一并跳过。
        {
            std::string nm = it->path().filename().u8string();
            if (!nm.empty() && (nm[0] == '.' || nm == "temp")) {
                if (it->is_directory(ec)) it.disable_recursion_pending();
                continue;
            }
        }
        if (!it->is_regular_file(ec)) continue;
        std::string rel = it->path().lexically_relative(extDir).u8string();
        if (rel.empty()) continue;
        std::replace(rel.begin(), rel.end(), '\\', '/');
        // 跳过延迟删除占位包目录(*.deleted 改名兜底): 其文件不参与 diff
        // (重命名后的新键不进快照; 旧键消失→按删除清场, 启动期整目录清)
        {
            size_t sl = rel.find('/');
            if (sl != std::string::npos)   // 含'/'=包目录内文件(散文件非包)
                diskPkgs.insert(rel.substr(0, sl));
            std::string seg0 =
                sl == std::string::npos ? rel : rel.substr(0, sl);
            if (seg0.size() > 8 &&
                _stricmp(seg0.c_str() + seg0.size() - 8, ".deleted") == 0)
                continue;
        }
        FileSig sig;
        auto lwt = fs::last_write_time(it->path(), ec);
        if (!ec)
            sig.mtime = (uint64_t)lwt.time_since_epoch().count();
        sig.size = (int64_t)it->file_size(ec);
        if (ec) sig.size = -1;
        cur[rel] = sig;
        if (s_extInit) {
            auto pit = s_extSnap.find(rel);
            if (pit == s_extSnap.end() || pit->second != sig) {
                s_extPend.insert(rel);
                newChange = true;
            }
        }
    }
    // localDirs(#2077修复①): 收集+diff并入同一快照/pend池
    collectLocalExtFiles(true, diskPkgs, cur, newChange);
    if (!s_extInit) {
        s_extSnap = std::move(cur);
        s_extInit = true;
        LOGI("[hot-reload] extensions快照就绪 (%zu文件, 本地目录%zu)\n",
                 s_extSnap.size(), s_localSeenDirs.size());
        return 0;
    }
    // 增量快照同步: 变化/新增/删除的指纹立即并入(否则触发后pend虽清但
    // 快照仍旧 → 冷却期满重复检测重复触发=无限重跑循环; 删除也是变化)。
    // pend保留待消费变化集合, 触发时clear — 期间新变化并入同轮。
    for (auto it = s_extSnap.begin(); it != s_extSnap.end();) {
        auto cit = cur.find(it->first);
        if (cit == cur.end()) {
            s_extPend.insert(it->first);
            newChange = true;
            it = s_extSnap.erase(it);
        } else {
            it->second = cit->second;
            ++it;
        }
    }
    for (auto& kv : cur)
        if (!s_extSnap.count(kv.first)) s_extSnap[kv.first] = kv.second;
    if (newChange) s_extQuietUntil = now + 0.25;   // 静默窗0.25s(2s内完成链路)
    if (s_extPend.empty()) return 0;
    // 强制扫描绕过静默窗/冷却(用户显式动作, 无需防抖)
    if (!force && (now < s_extQuietUntil || now < s_extCooldownUntil))
        return 0;
    // ---- 触发: 按包(一级子目录)重跑lua ----
    // 键格式: 磁盘包="<pkg>/<...>"; localDirs="@<绝对目录>/<file>" →
    // 包分组取last'/'之前的"@目录"段(目录本体可含'/')
    int fired = 0;   // 实际投递重跑的包数(forceScanAll反馈用)
    std::set<std::string> pkgs;   // 有文件变化的包(有序; '@'前缀=localDirs)
    for (auto& rel : s_extPend) {
        bool isLocal = !rel.empty() && rel[0] == '@';
        size_t p = isLocal ? rel.find_last_of('/') : rel.find('/');
        pkgs.insert(p == std::string::npos ? rel : rel.substr(0, p));
    }
    std::string label;
    if (s_extPend.size() == 1) {
        std::string k = *s_extPend.begin();   // 单文件: "xx文件已重载"
        if (!k.empty() && k[0] == '@') {
            // localDirs键 → "包名/文件名"(toast可读, 不带绝对路径)
            size_t p = k.find_last_of('/');
            std::string base = p == std::string::npos
                                   ? ""
                                   : fs::u8path(k.substr(1, p - 1))
                                         .filename()
                                         .u8string();
            label = sanitizeLabel(
                base + (p == std::string::npos ? "" : "/" + k.substr(p + 1)));
        } else {
            label = sanitizeLabel(k);
        }
    } else {
        char lb[128];
        snprintf(lb, sizeof(lb), _("%d个扩展文件"), (int)s_extPend.size());
        label = lb;
    }
    for (auto& pkg : pkgs) {
        bool isLocal = !pkg.empty() && pkg[0] == '@';
        // 包目录: 磁盘包=extensions/<一级子目录>; localDirs=键去'@'(绝对路径)
        fs::path pkgDir =
            isLocal ? fs::u8path(pkg.substr(1)) : extDir / fs::u8path(pkg);
        std::string pkgName = isLocal ? pkgDir.filename().u8string() : pkg;
        if (!isLocal && pkg.find('.') != std::string::npos &&
            pkgs.size() == 1 && s_extPend.count(pkg)) {
            // 变化的是extensions下的散文件(非包目录): 无lua可跑, 跳过
            LOGD("[hot-reload] 非包文件变化跳过: %s\n", pkg.c_str());
            continue;
        }
        // 扩展开关(extension_enabled:<pkg>, 默认启用; 同启动装载语义):
        // 禁用包不重跑 — 原缺口: 编辑禁用包文件被热重载拉起违反开关意图
        {
            auto sw = g_config.extensionSwitches.find(pkgName);
            if (sw != g_config.extensionSwitches.end() && !sw->second) {
                LOGD("[hot-reload] 扩展已禁用跳过重跑: %s\n",
                         pkgName.c_str());
                continue;
            }
        }
        // 已注销的本地目录(remove_local/移除注册后键消失→pend): 盘上文件
        // 还在也不重跑 — 只清场, 否则"移除注册"反而触发重载把它拉起
        // (seen与键同源构造, 精确匹配; removeLocalPkgDir已即时卸载一次,
        // 此处幂等兜底摘除lua.extensions)
        if (isLocal && !s_localSeenDirs.count(pkg.substr(1))) {
            emitUnloadCode(pkgName, pkgDir.u8string() + "\\");
            fired++;
            LOGD("[hot-reload] 本地扩展目录已注销, 清场: %s\n",
                     pkgName.c_str());
            continue;
        }
        // 收集包内*.lua(按文件名排序=启动加载序)
        std::vector<std::string> scripts;
        for (fs::directory_iterator it(pkgDir, ec), end; it != end;
             it.increment(ec)) {
            if (ec) break;
            if (it->is_regular_file(ec) && it->path().extension() == ".lua")
                scripts.push_back(it->path().u8string());
        }
        if (scripts.empty()) {
            // 包目录已消失(被删除): 运行期清场 — 卸掉该包注册的回调
            // (幽灵 on_update 永续触发) + 从 lua.extensions 摘除(#2059)
            std::string pkgDirU8 = pkgDir.u8string() + "\\";
            emitUnloadCode(pkgName, pkgDirU8);
            fired++;
            continue;
        }
        std::sort(scripts.begin(), scripts.end());
        // 生成重跑代码: 逐个loadfile+pcall; 全部成功→完成时刻toast;
        // 任一失败→print错误(保留现场由用户修复, 下次变化再试)
        // 生成重跑代码: 单块平衡结构(luaExec的"return (function() <code>
        // end)()"包装要求函数体闭合, 否则Lua语法错误静默失败、错误只进
        // luaLog): bad>0→报错窗口+首错toast; 成功→reload_info toast(宿主
        // i18n拼label); fcc.rpc缺失(老host)静默跳过。
        // 感知增强: 脚本执行前采样注入代数g0(脚本内提交新注入会bump gen),
        // 尾部再采样g1比对 — 变化(shader需后台重编译~数十秒)时toast告知
        // 管线在跑; 注释级/纯lua级改动(gen不变)不提示零打扰。
        std::string code = "do local bad={}\n";
        // 包名并入 Env lua.extensions(设置扩展页"运行中"状态源): 运行期新装/
        // 变更的扩展包重跑即标记已加载 — 走 fcc.env_get/env_set 公共API面
        // (host v30+; 老宿主 fcc.env_get 为 nil → pcall 静默跳过)。
        {
            std::string esc;  // 目录名最小Lua转义(引号/反斜杠)
            for (char c : pkgName)
                esc += (c == '"' || c == '\\') ? std::string("\\") + c
                                               : std::string(1, c);
            code += "pcall(function() ";
            code += "local cur=fcc.env_get and fcc.env_get('lua.extensions') or {} ";
            code += "local hit=false ";
            code += "for _,n in ipairs(cur or {}) do if n=='" + esc +
                    "' then hit=true break end end ";
            code += "if not hit then cur[#cur+1]='" + esc + "' ";
            code += "fcc.env_set('lua.extensions',cur) end end) ";
        }
        code += "local gi0=fcc.rpc and fcc.rpc('shader','info') or {} ";
        code += "local g0=(gi0.injects and gi0.injects.gen) or -1 ";
        for (auto& p : scripts) {
            code += "do local f,e=loadfile([[" + p + "]]) ";
            code += "if f then local ok,err=pcall(f) if not ok then bad[#bad+1]=err end ";
            code += "else bad[#bad+1]=tostring(e) end end\n";
        }
        code += "if #bad>0 then ";
        code += "print('[hot-reload] 重载错误:\\n'..table.concat(bad,'\\n')) ";
        code += "if fcc.rpc then fcc.rpc('ui','reload_error',";
        code += "{label='" + label + "',text=table.concat(bad,'\\n'),";
        code += "toast=tostring(bad[1]):gsub('[\\r\\n]',' '):sub(1,100)}) end ";
        code += "else if fcc.rpc then fcc.rpc('ui','reload_info',";
        code += "{label='" + label + "',toast=true}) end ";
        code += "local gi1=fcc.rpc and fcc.rpc('shader','info') or {} ";
        code += "local g1=(gi1.injects and gi1.injects.gen) or -1 ";
        code += "if g1~=g0 and fcc.show_toast then ";
        // i18n: 宿主无 lua 侧翻译能力, 经 app.i18n RPC 取当前语言译文;
        // 正面表述"扩展着色器"(禁用 inject/注入 贬义, 风主钦定)。
        // t nil 兜底=fcc.rpc 缺失(老host)时退中文原文, 防 show_toast(nil) 报错。
        code += "local t=((fcc.rpc and fcc.rpc('app','i18n',{key='";
        code += "扩展着色器已变更, 后台重建中(完成自动生效)'}) or {}).text) or '";
        code += "扩展着色器已变更, 后台重建中(完成自动生效)' ";
        code += "fcc.show_toast(t, 5) end ";
        code += "end end";
        int64_t id = plugins().luaExec(code.c_str());
        fired++;
        LOGD("[hot-reload] 扩展重跑已投递 pkg=%s%s scripts=%zu task=%lld\n",
                 isLocal ? "(local) " : "", pkgName.c_str(), scripts.size(),
                 (long long)id);
    }
    s_extPend.clear();
    s_extCooldownUntil = now + 1.2;   // 冷却1.2s(2s检测链要求)
    return fired;
}

// ------------------------------------------------ lua/ 扫描(Ctrl+L)
// lua/ 内置脚本目录(启动时 loadAutoScripts 一次性加载, 常规监视不覆盖) —
// Ctrl+L 强制扫描对比快照, 变更/新增的 *.lua 逐个 loadfile+pcall 重跑
// (与 extensions 包重跑同模式, 失败进报错窗口)。
// 目录定位与 lua_plugin loadAutoScripts 一致: dev-tree 向上≤4级探测含
// explorer.lua 的 lua/ → <exe>/lua → 安装版自解包目录(主exe导出
// fccSelfInstLuaDir)。
std::map<std::string, FileSig> s_luaSnap;
bool s_luaInit = false;

static fs::path locateLuaDir() {
    fs::path exeDir = fs::path(exeDirUtf8());
    {
        fs::path dir = exeDir;
        for (int up = 0; up < 4; up++) {
            std::error_code ec;
            if (!dir.has_parent_path()) break;
            dir = dir.parent_path();
            if (dir.empty() || dir == dir.root_path()) break;
            fs::path cand = dir / "lua";
            if (fs::exists(cand, ec) && fs::is_directory(cand, ec) &&
                fs::exists(cand / "explorer.lua", ec))
                return cand;
        }
    }
    {
        std::error_code ec;
        fs::path d = exeDir / "lua";
        if (fs::exists(d, ec) && fs::is_directory(d, ec)) return d;
    }
#ifdef _WIN32
    typedef const char* (*FccSelfInstLuaDirFn)();
    auto fn = (FccSelfInstLuaDirFn)(void*)GetProcAddress(
        GetModuleHandleW(nullptr), "fccSelfInstLuaDir");
    if (fn) {
        const char* dir = fn();
        if (dir && *dir) {
            fs::path d = fs::u8path(dir);
            std::error_code ec;
            if (fs::exists(d, ec) && fs::is_directory(d, ec)) return d;
        }
    }
#endif
    return fs::path();
}

// 收集当前快照到cur; s_luaInit后对比s_luaSnap填changed(变更+新增)。
static void luaCollect(std::map<std::string, FileSig>& cur,
                       std::vector<std::string>& changed) {
    cur.clear();
    changed.clear();
    fs::path dir = locateLuaDir();
    std::error_code ec;
    if (dir.empty() || !fs::exists(dir, ec) || !fs::is_directory(dir, ec))
        return;
    for (fs::directory_iterator it(dir, ec), end; it != end; it.increment(ec)) {
        if (ec) break;
        if (!it->is_regular_file(ec)) continue;
        if (it->path().extension() != ".lua") continue;
        std::string name = it->path().filename().u8string();
        if (name.empty() || name[0] == '.') continue;   // .gitignore等跳过
        FileSig sig;
        auto lwt = fs::last_write_time(it->path(), ec);
        if (!ec) sig.mtime = (uint64_t)lwt.time_since_epoch().count();
        sig.size = (int64_t)it->file_size(ec);
        if (ec) sig.size = -1;
        cur[name] = sig;
        if (s_luaInit) {
            auto pit = s_luaSnap.find(name);
            if (pit == s_luaSnap.end() || pit->second != sig)
                changed.push_back(name);
        }
    }
}

// init时建快照(只读不触发)。
static void luaScanInit() {
    std::map<std::string, FileSig> cur;
    std::vector<std::string> changed;
    luaCollect(cur, changed);
    s_luaSnap = std::move(cur);
    s_luaInit = true;
    LOGI("[hot-reload] lua目录快照就绪 (%zu文件)\n", s_luaSnap.size());
}

// 强制扫描: 变更/新增脚本重跑(快照同步含删除)。返回true=有重跑投递。
static bool luaScanForce() {
    std::map<std::string, FileSig> cur;
    std::vector<std::string> changed;
    luaCollect(cur, changed);
    bool any = s_luaInit && !changed.empty();
    s_luaSnap = std::move(cur);   // 快照同步(删除文件移出, 下次不再报)
    if (!s_luaInit) { s_luaInit = true; return false; }
    if (!any) return false;
    std::sort(changed.begin(), changed.end());
    fs::path dir = locateLuaDir();
    if (dir.empty()) return false;
    // 重跑: 与 extScan 同模式 — loadfile+pcall逐个执行, bad收集→报错窗口
    // +失败toast; 成功toast按文件名label。
    std::string code = "do local bad={}\n";
    for (auto& name : changed) {
        std::string p = (dir / fs::u8path(name)).u8string();
        code += "do local f,e=loadfile([[" + p + "]]) ";
        code += "if f then local ok,err=pcall(f) if not ok then bad[#bad+1]=err end ";
        code += "else bad[#bad+1]=tostring(e) end end\n";
    }
    std::string label;
    if (changed.size() == 1) {
        label = sanitizeLabel(changed[0]);   // 单文件=文件名(数据不翻译)
    } else {
        char lb[128];
        snprintf(lb, sizeof(lb), _("lua %d个脚本"), (int)changed.size());
        label = lb;
    }
    // i18n: toast与窗口统一走宿主(fcc.rpc) — lua侧无翻译能力,
    // 宿主 _("重载失败"/"已重载") 拼label; 失败toast=首错单行化截断
    code += "if #bad>0 then print('[hot-reload] 重载错误:\\n'..table.concat(bad,'\\n')) ";
    code += "if fcc.rpc then fcc.rpc('ui','reload_error',";
    code += "{label='lua',text=table.concat(bad,'\\n'),";
    code += "toast=tostring(bad[1]):gsub('[\\r\\n]',' '):sub(1,100)}) end ";
    code += "else if fcc.rpc then fcc.rpc('ui','reload_info',";
    code += "{label='" + label + "',toast=true}) end end end";
    int64_t id = plugins().luaExec(code.c_str());
    LOGD("[hot-reload] lua强制重跑已投递 scripts=%zu task=%lld\n",
             changed.size(), (long long)id);
    return true;
}

// ------------------------------------------------ Ctrl+L 强制扫描
std::atomic<bool> s_forceReq{false};

// 扫描级快照 — 记录上次强制扫描时的盘态。
// 自动watcher(150ms)持续消费shader/extensions变更(detectLocked重读后
// entry的mtime已同步/pending已清), forceScanAll只看各域pending脏标志时
// 用户按下Ctrl+L几乎恒空=恒报"无变更"。快照独立于自动重载管道, diff出
// 变更/新增/删除驱动重载+汇总报告。lua域s_luaSnap本就快照式(仅Ctrl+L
// 推进)、fpk域scan(true)为世代对比, 均无需此处理。
struct TreeDiff {
    int changed = 0, added = 0, deleted = 0;
    std::vector<std::string> changedAndAdded;   // 驱动重载的文件(删除仅报告)
};
std::map<std::string, FileSig> s_scanShSnap;    // shader根目录树
bool s_scanShInit = false;
std::map<std::string, FileSig> s_scanExtSnap;   // extensions树
bool s_scanExtInit = false;
std::map<std::string, FileSig> s_scanLocalSnap; // localDirs根级(④b)
bool s_scanLocalInit = false;

// 递归扫描root真目录(不存在/VFS路径返回false), 更新snap为当前盘态;
// init后对比旧snap填diff。跳过规则与extScan一致(点开头/temp防.git等误报)。
static bool scanTree(const fs::path& root, bool& init,
                     std::map<std::string, FileSig>& snap, TreeDiff& d) {
    std::error_code ec;
    if (!fs::exists(root, ec) || !fs::is_directory(root, ec)) return false;
    std::map<std::string, FileSig> cur;
    for (fs::recursive_directory_iterator it(root, ec), end; it != end;
         it.increment(ec)) {
        if (ec) break;
        std::string nm = it->path().filename().u8string();
        if (!nm.empty() && (nm[0] == '.' || nm == "temp")) {
            if (it->is_directory(ec)) it.disable_recursion_pending();
            continue;
        }
        if (!it->is_regular_file(ec)) continue;
        std::string rel = it->path().lexically_relative(root).u8string();
        if (rel.empty()) continue;
        std::replace(rel.begin(), rel.end(), '\\', '/');
        FileSig sig;
        auto lwt = fs::last_write_time(it->path(), ec);
        if (!ec) sig.mtime = (uint64_t)lwt.time_since_epoch().count();
        sig.size = (int64_t)it->file_size(ec);
        if (ec) sig.size = -1;
        cur[rel] = sig;
        if (init) {
            auto pit = snap.find(rel);
            if (pit == snap.end()) {
                d.added++;
                d.changedAndAdded.push_back(rel);
            } else if (pit->second != sig) {
                d.changed++;
                d.changedAndAdded.push_back(rel);
            }
        }
    }
    if (init) {
        for (auto& kv : snap)
            if (!cur.count(kv.first)) d.deleted++;
    }
    snap = std::move(cur);
    init = true;
    return true;
}

// 基线初始化(hotreload::init时调用) — 首次Ctrl+L报告的是自启动
// 以来的变化而非把启动态当"变化"。
static void forceScanSnapInit() {
    TreeDiff d0;
    std::string shRoot = shaderMgr::rootDir();
    if (!shRoot.empty())
        scanTree(fs::u8path(shRoot), s_scanShInit, s_scanShSnap, d0);
    scanTree(fs::path(exeDirUtf8()) / "extensions", s_scanExtInit,
             s_scanExtSnap, d0);
}

// watcher线程: 拾取强制请求执行 — 三域(shader/lua/extensions)绕过常规
// 节流/静默窗/冷却立即检测变更+新增并派发热重载; 全域无变化toast确认
// (用户动作反馈闭环)。
static void onFpkMapChanged() {
    shaderMgr::loadInjectSnippets();
    std::vector<std::string> files, groups;
    if (shaderMgr::forcePoll(files, groups) == 1)
        dispatchGroups(files, groups);
    g_viewer.showToast(_("已重载: 资源包"), 3.0, kToastColReloadOk);
}

static void forceScanAll(double now) {
    LOGI("[hot-reload] 强制扫描开始 (Ctrl+L)\n");
    bool any = false;
    std::string report;   // 扫描级变更汇总(变更/新增/删除明细进dbgPrint)

    bool fpkCh = fpk::scan(true);
    (void)fpk::takeMapChanged();
    if (fpkCh) {
        onFpkMapChanged();   // 自带"已重载: 资源包"toast
        any = true;
    }
    // ① 注入snippet新文件(particle/inject/*.glsl)先重扫注册(幂等),
    //    让②把 injectDirty 收进 particles 组一起重建
    shaderMgr::loadInjectSnippets();
    // ② shader树扫描级diff — 独立快照对比, 变更/新增标脏驱动重载
    //    (含自动watcher已消费的变更=幂等重派, 与失败残留重试; 删除仅报告)
    {
        TreeDiff d;
        std::string shRoot = shaderMgr::rootDir();
        if (!shRoot.empty() &&
            scanTree(fs::u8path(shRoot), s_scanShInit, s_scanShSnap, d) &&
            (d.changed || d.added || d.deleted)) {
            any = true;
            {
                char rb[128];
                snprintf(rb, sizeof(rb), _("%s %d变更 %d新增 %d删除; "),
                         _("着色器"), d.changed, d.added, d.deleted);
                report += rb;
            }
            for (auto& f : d.changedAndAdded)
                LOGD("[hot-reload] Ctrl+L shader变更/新增: %s\n",
                         f.c_str());
            shaderMgr::markPathsDirty(d.changedAndAdded);
        }
    }
    // ③ shader文件: 绕过静默窗/冷却立即检测派发(含②标脏+自动遗留)。
    // inject-only派发(files空=lua守护注入pending, 非盘上变化)不置any —
    // 否则无变化时被吞掉"无变更"toast
    {
        std::vector<std::string> files, groups;
        if (shaderMgr::forcePoll(files, groups) == 1) {
            dispatchGroups(files, groups);
            if (!files.empty()) any = true;
        }
    }
    // ④ extensions树扫描级diff — 变化文件并入s_extPend, 由⑤统一
    //    重跑(与自动遗留合并一次触发, 不双跑)
    {
        TreeDiff d;
        if (scanTree(fs::path(exeDirUtf8()) / "extensions", s_scanExtInit,
                     s_scanExtSnap, d) &&
            (d.changed || d.added || d.deleted)) {
            any = true;
            {
                char rb[128];
                snprintf(rb, sizeof(rb), _("%s %d变更 %d新增 %d删除; "), _("扩展"),
                         d.changed, d.added, d.deleted);
                report += rb;
            }
            for (auto& f : d.changedAndAdded) {
                LOGD("[hot-reload] Ctrl+L 扩展变更/新增: %s\n", f.c_str());
                s_extPend.insert(f);
            }
        }
    }
    // ④b localDirs根级*.lua diff(#2077修复①) — 独立快照(自动watcher持续
    // 同步s_extSnap, Ctrl+L需自有基线才报得出数字); 变化并入s_extPend由⑤
    // 统一重跑, 删除仅报告(清场走extScan删除检测)。diskPkgs同名去重收集。
    {
        std::set<std::string> diskPkgs;
        for (auto& kv : s_scanExtSnap) {
            size_t p = kv.first.find('/');
            diskPkgs.insert(p == std::string::npos ? kv.first
                                                   : kv.first.substr(0, p));
        }
        std::map<std::string, FileSig> cur;
        bool nc = false;
        collectLocalExtFiles(false, diskPkgs, cur, nc);
        if (s_scanLocalInit) {
            int ch = 0, ad = 0, de = 0;
            std::vector<std::string> changed;
            for (auto& kv : cur) {
                auto pit = s_scanLocalSnap.find(kv.first);
                if (pit == s_scanLocalSnap.end()) {
                    ad++;
                    changed.push_back(kv.first);
                } else if (pit->second != kv.second) {
                    ch++;
                    changed.push_back(kv.first);
                }
            }
            for (auto& kv : s_scanLocalSnap)
                if (!cur.count(kv.first)) de++;
            if (ch || ad || de) {
                any = true;
                char rb[128];
                snprintf(rb, sizeof(rb), _("%s %d变更 %d新增 %d删除; "),
                         _("本地扩展"), ch, ad, de);
                report += rb;
                for (auto& f : changed) {
                    LOGD("[hot-reload] Ctrl+L 本地扩展变更/新增: %s\n",
                             f.c_str());
                    s_extPend.insert(f);
                }
            }
        }
        s_scanLocalSnap = std::move(cur);
        s_scanLocalInit = true;
    }
    // ⑤ extensions: 绕过静默窗/冷却立即扫描触发重跑(含④注入的变化集)
    if (extScan(now, true) > 0) any = true;
    // ⑥ lua/ 内置脚本: 快照对比重跑(本就是扫描级语义)
    if (luaScanForce()) any = true;

    if (!any) {
        g_viewer.showToast(_("强制扫描: 无变更"), 2.5);
        LOGD("[hot-reload] 强制扫描: 无变更\n");
    } else if (!report.empty()) {
        // 尾部"; "清理; 重载各域自带"已重载/失败"toast, 此处只报扫描事实
        size_t end = report.size();
        while (end > 0 && (report[end - 1] == ' ' || report[end - 1] == ';'))
            end--;
        report.resize(end);
        char t[768];
        snprintf(t, sizeof(t), _("强制扫描: %s"), report.c_str());
        // (#2893) report动态(变更域列表) → 稳定身份键
        g_viewer.showToast(t, 4.0, kToastColDefault, "强制扫描");
        LOGD("[hot-reload] toast: %s\n", t);
    }
}

// ---------------------------------------------------------------- fs watcher
// (refine3 项18d) ReadDirectoryChangesW 事件驱动: watchLoop 旧 150ms 心跳
// 全树轮询(pollEvents/extScan 每轮全树 stat, 常驻 1~3% CPU) → 目录变化事件
// 立即唤醒扫描轮, 静止期兜底 2s 低频轮询(监听全失败如网络盘自动降回
// 150ms 旧节奏保可用)。事件通知不解析文件名 — 当轮由各域 diff 快照自筛。
// 监听: exeDir 全树(覆盖安装布局 extensions/res/shaders/lua) + luaDir +
// shader root(开发布局在 exeDir 之上) + localDirs 根级; fpk extraDirs 不
// 监听(fpk::scan 本有 2s 节奏兜底)。
#ifdef _WIN32
struct FsWatch {
    HANDLE hDir = nullptr;
    OVERLAPPED ov = {};          // hEvent=manual-reset, 完成时 signal
    std::vector<uint8_t> buf;    // 通知缓冲(异步期间须存活)
    bool subtree = true;
    bool pending = false;        // 有在飞异步读
    std::string path;            // 诊断
};
std::vector<FsWatch> s_fsWatch;
HANDLE s_fsWakeEvt = nullptr;   // requestForceScan 立即唤醒(auto-reset)
HANDLE s_fsStopEvt = nullptr;   // shutdown 唤醒(manual-reset, 免等兜底窗)
std::atomic<uint64_t> s_fsLocalGen{0};
uint64_t s_fsSeenLocalGen = 0;
double s_fsLastRebuild = 0.0;

static bool fsWatchArm(FsWatch& w) {
    if (!w.hDir) return false;
    ResetEvent(w.ov.hEvent);
    w.buf.assign(64 * 1024, 0);
    const DWORD filter = FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_FILE_NAME
                       | FILE_NOTIFY_CHANGE_DIR_NAME | FILE_NOTIFY_CHANGE_SIZE
                       | FILE_NOTIFY_CHANGE_CREATION;
    BOOL r = ReadDirectoryChangesW(w.hDir, w.buf.data(), (DWORD)w.buf.size(),
                                   w.subtree ? TRUE : FALSE, filter, nullptr,
                                   &w.ov, nullptr);
    w.pending = (r != FALSE);
    return w.pending;
}

static void fsWatchCloseAll() {
    // 严谨关闭序列: CancelIoEx 取消在飞 IO → 等完成(内核完成路径会写
    // w.buf 与 OVERLAPPED, 必须等其落地) → 再关句柄 → vector 释放 buffer。
    // 直接 CloseHandle+释放 buffer 存在内核写已释放内存的竞态窗口。
    for (auto& w : s_fsWatch) {
        if (!w.hDir) continue;
        CancelIoEx(w.hDir, nullptr);
        if (w.pending && w.ov.hEvent)
            WaitForSingleObject(w.ov.hEvent, 500);
        CloseHandle(w.hDir);
        w.hDir = nullptr;
    }
    for (auto& w : s_fsWatch)
        if (w.ov.hEvent) { CloseHandle(w.ov.hEvent); w.ov.hEvent = nullptr; }
    s_fsWatch.clear();
}

// 消费完成通知(重投递; 内容不解析 — 当轮全扫描由各域 diff 自筛)
static void fsWatchConsume(int i) {
    FsWatch& w = s_fsWatch[i];
    if (!w.pending) return;
    DWORD got = 0;
    if (GetOverlappedResult(w.hDir, &w.ov, &got, FALSE) && got > 0) {
        dbgPrint("[hot-reload] fs事件: %s (%lu字节)\n", w.path.c_str(), got);
    }
    fsWatchArm(w);
}

static bool isDescendantOrSame(const fs::path& child, const fs::path& ancestor) {
    auto c = child.lexically_normal().wstring();
    auto a = ancestor.lexically_normal().wstring();
    for (auto& ch : c) ch = (wchar_t)towlower(ch);
    for (auto& ch : a) ch = (wchar_t)towlower(ch);
    if (a.empty() || c.empty()) return false;
    if (a.back() != L'\\' && a.back() != L'/') a += L'\\';
    return c.rfind(a, 0) == 0;
}

static void fsWatchRebuild() {
    fsWatchCloseAll();
    std::vector<std::pair<fs::path, bool>> dirs;   // (目录, subtree)
    fs::path exeDir(exeDirUtf8());
    if (!exeDir.empty() && exeDir != ".")
        dirs.emplace_back(exeDir, true);
    fs::path luaDir = locateLuaDir();
    if (!luaDir.empty() && !isDescendantOrSame(luaDir, exeDir))
        dirs.emplace_back(luaDir, false);   // luaCollect 根级收集
    std::string shRoot = shaderMgr::rootDir();
    if (!shRoot.empty() && shRoot != "res/shaders") {
        fs::path p(fs::u8path(shRoot));
        if (p.is_relative()) {
            // 相对形式按 exeDir/cwd 双候选解析(存在者)
            std::error_code ec;
            fs::path cand = exeDir / p;
            if (fs::exists(cand, ec)) p = cand;
            else p = fs::absolute(p, ec);
        }
        if (!isDescendantOrSame(p, exeDir))
            dirs.emplace_back(p, true);
    }
    {
        std::lock_guard<std::mutex> lk(s_localDirsMx);
        for (auto& d : s_localDirsUtf8) {
            fs::path p(fs::u8path(d));
            if (!isDescendantOrSame(p, exeDir))
                dirs.emplace_back(p, false);   // collectLocalExtFiles 根级
        }
    }
    // WaitForMultipleObjects 上限: watch数+2(wake/stop) ≤ 64
    if (dirs.size() > MAXIMUM_WAIT_OBJECTS - 2)
        dirs.resize(MAXIMUM_WAIT_OBJECTS - 2);
    // 一次性预留: 后续 emplace_back 不 realloc, 保证元素(含 OVERLAPPED)
    // 地址在容器生命周期内稳定
    s_fsWatch.reserve(dirs.size());
    for (auto& [p, sub] : dirs) {
        // ⚠ OVERLAPPED 地址在 IO 完成前必须稳定: 先 reserve+emplace 到
        // vector(元素地址固定), 对 vector 元素 arm — 严禁对局部变量 arm 后
        // 再 move 进容器(内核记录的 OVERLAPPED* 会指向已析构栈帧,
        // IO 完成时内核写死栈=堆/栈损坏, 概率性崩溃)。
        s_fsWatch.emplace_back();
        FsWatch& w = s_fsWatch.back();
        w.path = p.u8string();
        w.subtree = sub;
        w.hDir = CreateFileW(p.c_str(), FILE_LIST_DIRECTORY,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             nullptr, OPEN_EXISTING,
                             FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED,
                             nullptr);
        if (w.hDir == INVALID_HANDLE_VALUE) {   // 目录不存在/不可开: 不入表(防 null 句柄进等待集)
            s_fsWatch.pop_back();
            continue;
        }
        w.ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!w.ov.hEvent) {
            CloseHandle(w.hDir);
            w.hDir = nullptr;
            s_fsWatch.pop_back();
            continue;
        }
        fsWatchArm(w);   // arm失败: 留表(event有效不signal, 5s空表重试由rebuild节流兜底)
    }
    LOGD("[hot-reload] fs watcher: %zu 目录(exeDir=%s lua=%s shader=%s)\n",
         s_fsWatch.size(), exeDir.u8string().c_str(),
         luaDir.empty() ? "-" : luaDir.u8string().c_str(), shRoot.c_str());
}
#endif  // _WIN32

// ---------------------------------------------------------------- watcher
void watchLoop() {
    double lastFpk = 0;
    while (s_run.load()) {
#ifdef _WIN32
        // (项18d) localDirs 变更代 → 重建监听; 空监听(目录暂缺/不支持)
        // 低频重试(5s); 事件等待=变化立即唤醒, 静止兜底 2s, 失败降 150ms
        {
            const uint64_t g = s_fsLocalGen.load();
            const double now = nowSec();
            if (g != s_fsSeenLocalGen ||
                (s_fsWatch.empty() && now - s_fsLastRebuild > 5.0)) {
                s_fsSeenLocalGen = g;
                s_fsLastRebuild = now;
                fsWatchRebuild();
            }
        }
        HANDLE evts[MAXIMUM_WAIT_OBJECTS];
        DWORD n = 0;
        for (auto& w : s_fsWatch) evts[n++] = w.ov.hEvent;
        evts[n++] = s_fsWakeEvt;
        evts[n++] = s_fsStopEvt;
        const DWORD waitMs = s_fsWatch.empty() ? 150 : 2000;
        DWORD wr = WaitForMultipleObjects(n, evts, FALSE, waitMs);
        if (wr == WAIT_FAILED) { Sleep(waitMs); }   // 等待异常→定时轮询退化
        if (!s_run.load()) break;
        if (wr >= WAIT_OBJECT_0 && (DWORD)(wr - WAIT_OBJECT_0) < (DWORD)s_fsWatch.size()) {
            fsWatchConsume((int)(wr - WAIT_OBJECT_0));   // 消费+重投递, 立即扫描
        }
        // (超时/force唤醒 → 兜底轮询; stop 事件由上方 s_run 检查退出)
#else
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        if (!s_run.load()) break;
#endif
        double now = nowSec();
        // Ctrl+L 强制扫描请求优先(绕过各域节流/静默窗/冷却)
        if (s_forceReq.exchange(false)) {
            forceScanAll(now);
            continue;
        }
        if (now - lastFpk > 2.0) {
            lastFpk = now;
            fpk::scan(false);
        }
        if (fpk::takeMapChanged()) onFpkMapChanged();
        std::vector<std::string> files, groups;
        // (#2613) 注入静止判据: lua worker 正忙(扩展包/脚本批量执行中,
        // set_inject 还会来)或有未派发注入活动且距最近注入 <3s(blockai
        // 等非 lua 通道的逐 hook RPC 注入序列间隔秒级, 合并为一次终态重建
        // — 中间态源编译必失败(AI 注入体互相依赖)徒耗数十秒 CPU) → 本轮
        // 不调 pollEvents(不消费, 静默窗自动顺延), 150ms 后重查; 静止时以
        // 稳定注入集收组重建 — 防半注册中间态源进入编译管线(内容寻址键
        // 漂移=首跑现场冷编译大核根因)。60s 兜底强制放行防饿死派发。
        static double s_injectDeferSince = 0.0;
        bool luaBusyNow = plugins().luaBusy() != 0;
        bool deferInject =
            shaderMgr::hasPendingInjectActivity() &&
            (luaBusyNow || shaderMgr::injectQuietForMs() < 3000.0);
        if (deferInject) {
            if (s_injectDeferSince <= 0.0) s_injectDeferSince = now;
            deferInject = (now - s_injectDeferSince) < 60.0;
        }
        if (!deferInject) {
            s_injectDeferSince = 0.0;
            if (shaderMgr::pollEvents(files, groups) == 1)
                dispatchGroups(files, groups);
        }
        extScan(now);
        maybeRunBaseSnapshot(now);   // 空闲窗口补编base集+推进LKG快照
    }
#ifdef _WIN32
    fsWatchCloseAll();
    if (s_fsWakeEvt) { CloseHandle(s_fsWakeEvt); s_fsWakeEvt = nullptr; }
    if (s_fsStopEvt) { CloseHandle(s_fsStopEvt); s_fsStopEvt = nullptr; }
#endif
}

// (#2595) 编译job线程生命周期helper — Windows用8MB栈spawn(d3dcompiler编
// cs_phys_fish深递归, std::thread默认1MB溢出C00000FD实测; 见dx11_context.h)
static unsigned __stdcall glThreadThunk(void*) { glThreadLoop(); return 0; }
static bool sGlThrJoinable() { return s_glThrH != nullptr; }
static void sGlThrJoin() { WaitForSingleObject(s_glThrH, INFINITE); CloseHandle(s_glThrH); s_glThrH = nullptr; }
static void sGlThrDetach() { CloseHandle(s_glThrH); s_glThrH = nullptr; }   // 原detach语义(进程退出兜底)
}  // namespace

// ---------------------------------------------------------------- public
void init() {
    if (s_run.exchange(true)) return;   // 幂等
    luaScanInit();   // lua/ 快照就绪(Ctrl+L 对比基准)
    forceScanSnapInit();   // shader/extensions 扫描级快照基线
#ifdef _WIN32
    // (项18d) 事件句柄先于 watcher 线程创建: requestForceScan/shutdown
    // 可能在线程起来前到达
    if (!s_fsWakeEvt) s_fsWakeEvt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!s_fsStopEvt) s_fsStopEvt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
#endif
    s_watchThr = std::thread(watchLoop);
#ifdef _WIN32
    {
        std::lock_guard<std::mutex> lk(s_glMtx);
        s_glStop = false;
    }
    s_glThrH = dx11SpawnCompileThread(&glThreadThunk, nullptr);   // (#2595) 8MB栈(见namespace helper)
#endif
    LOGI("[hot-reload] 资源热重载中心已启动 (watcher+后台编译线程)\n");
}

void shutdown() {
    if (!s_run.exchange(false)) return;
#ifdef _WIN32
    // (项18d) 唤醒等待中的 watcher(免等 2s 兜底窗), join 后 watchLoop 自清理
    if (s_fsStopEvt) SetEvent(s_fsStopEvt);
#endif
    if (s_watchThr.joinable()) s_watchThr.join();
#ifdef _WIN32
    // #2228 退出排空有界化: 旧版无条件 join(GL线程) — 在飞particles重建
    // (跨实例ShBuild锁等待10s×N+重编译)可达分钟级 = 退出卡死感(实测59s)。
    // 三层: ①g_fccExiting令目录锁等待立即放弃 ②s_glStop令排队job跳过
    // ③有界等待8s, 超时detach(fccForceExitNow随后的TerminateProcess硬杀
    // 兜底, 无静态析构terminate风险)。
    g_fccExiting.store(true);
    {
        std::lock_guard<std::mutex> lk(s_glMtx);
        s_glStop = true;
    }
    s_glCv.notify_all();
    if (sGlThrJoinable()) {   // (#2595) handle化(8MB编译线程)
        bool idle;
        {
            std::unique_lock<std::mutex> lk(s_glMtx);
            idle = s_glIdleCv.wait_for(lk, std::chrono::seconds(8),
                                       [] { return !s_glBusy; });
        }
        if (idle) {
            sGlThrJoin();
        } else {
            LOGW("[hot-reload] 退出: 后台编译job 8s未完成, detach由"
                     "进程退出终止(不阻塞退出)\n");
            sGlThrDetach();
        }
    }
#endif
    LOGI("[hot-reload] 资源热重载中心已停止\n");
}

void setParticlesLegacyFallback(int (*fn)()) { s_legacyFallback = fn; }

void requestForceScan() {
    s_forceReq.store(true);   // Ctrl+L
#ifdef _WIN32
    // (项18d) 立即唤醒 watcher(免等兜底窗; auto-reset 单次唤醒)
    if (s_fsWakeEvt) SetEvent(s_fsWakeEvt);
#endif
}

void armBasePrecompile() {
    armBaseSnapshot(nowSec() + kBaseSnapIdleSec);   // 幂等: 时刻取更早者
}

void setLocalExtensionDirs(const std::vector<std::string>& dirsUtf8) {
    std::lock_guard<std::mutex> lk(s_localDirsMx);
    s_localDirsUtf8 = dirsUtf8;
    s_fsLocalGen.fetch_add(1);   // (项18d) watcher 下轮重建监听目录
}

// ---- 运行状态快照(#2077) ----
Status status() {
    Status st;
    st.watcherLive = s_run.load();
    st.glThreadLive = sGlThrJoinable();   // (#2595) 8MB编译线程handle化
    {
        std::lock_guard<std::mutex> lk(s_cycMtx);
        st.inFlight = (int)s_cycles.size();
        // #2103: 在飞周期标签(文件相对路径) — 编译着色器提示含文件名。
        // 多周期合并去重(分号分隔); 单周期直接取原标签。空label(纯注入
        // 派发)不并入, 避免提示出现无意义空段。
        if (!s_cycles.empty()) {
            std::set<std::string> uniq;
            for (auto& kv : s_cycles)
                if (!kv.second.label.empty()) uniq.insert(kv.second.label);
            std::string merged;
            for (auto& l : uniq) {
                if (!merged.empty()) merged += "; ";
                merged += l;
            }
            st.inFlightLabel = merged;
        }
    }
    {
        std::lock_guard<std::mutex> lk(s_lastMtx);
        st.lastLabel = s_lastLabel;
        st.lastOk = s_lastOk;
        st.lastDoneAt = s_lastDoneAt;
    }
    // DX域统计源=dx11CompileShader(FNV-1a磁盘缓存): hits=缓存命中,
    // misses=完整D3DCompile, errors=失败(F#2173接替glShaderCache计数)
    dx11CompileStats(&st.shaderHits, &st.shaderMisses, &st.shaderErrors);
    if (const char* e = dx11LastShaderError())
        if (*e) st.lastShaderError = e;
    return st;
}

// ---- 扩展包运行期装载/卸载(公共; #9320 本地扩展 + #2059 市场删除) ----
// 实现复用匿名命名空间内的 emitUnloadCode。
void loadExtensionPackage(const std::string& pkgUtf8,
                          const std::string& dirUtf8) {
    fs::path d = fs::u8path(dirUtf8);
    std::error_code ec;
    if (!fs::is_directory(d, ec)) return;
    std::vector<std::string> scripts;
    for (fs::directory_iterator it(d, ec), end; it != end; it.increment(ec)) {
        if (ec) break;
        if (it->is_regular_file(ec) && it->path().extension() == ".lua")
            scripts.push_back(it->path().u8string());
    }
    if (scripts.empty()) return;
    std::sort(scripts.begin(), scripts.end());
    std::string code = "do local bad={}\n";
    // 包名并入 lua.extensions(与启动扫描发布同键)
    code += "pcall(function() local cur=fcc.env_get and ";
    code += "fcc.env_get('lua.extensions') or {} ";
    code += "local hit=false for _,n in ipairs(cur or {}) do if n=='" +
            luaEsc(pkgUtf8) + "' then hit=true break end end ";
    code += "if not hit then cur[#cur+1]='" + luaEsc(pkgUtf8) +
            "' fcc.env_set('lua.extensions',cur) end end) ";
    for (auto& p : scripts) {
        code += "do local f,e=loadfile([[" + p + "]]) ";
        code += "if f then local ok,err=pcall(f) if not ok then bad[#bad+1]=err end ";
        code += "else bad[#bad+1]=tostring(e) end end\n";
    }
    code += "if #bad>0 then ";
    code += "print('[hot-reload] 加载扩展错误:\\n'..table.concat(bad,'\\n')) ";
    code += "if fcc.rpc then fcc.rpc('ui','reload_error',";
    code += "{text=table.concat(bad,'\\n'),";
    code += "toast=tostring(bad[1]):gsub('[\\r\\n]',' '):sub(1,100)}) end ";
    code += "else if fcc.show_toast then ";
    // i18n: 后缀"已加载"经 app.i18n RPC 取译文, 前缀包名是数据不翻译。
    code += "local s=((fcc.rpc and fcc.rpc('app','i18n',{key='已加载'}) or {}).text) or '已加载' ";
    code += "fcc.show_toast('" + luaEsc(pkgUtf8) + " '..s, 3) end end end";
    plugins().luaExec(code.c_str());
    LOGI("[hot-reload] 扩展包运行期装载: %s (%zu 脚本)\n", pkgUtf8.c_str(),
             scripts.size());
}

void unloadExtensionPackage(const std::string& pkgUtf8,
                            const std::string& dirPrefixUtf8) {
    emitUnloadCode(pkgUtf8, dirPrefixUtf8);
}

void loadLuaScript(const std::string& pkgUtf8, const std::string& pathUtf8) {
    std::error_code ec;
    if (!fs::exists(fs::u8path(pathUtf8), ec)) return;
    std::string code = "do local bad={}\n";
    // 包名并入 lua.extensions(与启动装载发布同键)
    code += "pcall(function() local cur=fcc.env_get and ";
    code += "fcc.env_get('lua.extensions') or {} ";
    code += "local hit=false for _,n in ipairs(cur or {}) do if n=='" +
            luaEsc(pkgUtf8) + "' then hit=true break end end ";
    code += "if not hit then cur[#cur+1]='" + luaEsc(pkgUtf8) +
            "' fcc.env_set('lua.extensions',cur) end end) ";
    code += "do local f,e=loadfile([[" + pathUtf8 + "]]) ";
    code += "if f then local ok,err=pcall(f) if not ok then bad[#bad+1]=err end ";
    code += "else bad[#bad+1]=tostring(e) end end\n";
    code += "if #bad>0 then ";
    code += "print('[hot-reload] 装载脚本错误:\\n'..table.concat(bad,'\\n')) ";
    code += "if fcc.rpc then fcc.rpc('ui','reload_error',";
    code += "{text=table.concat(bad,'\\n'),";
    code += "toast=tostring(bad[1]):gsub('[\\r\\n]',' '):sub(1,100)}) end ";
    code += "end end";
    plugins().luaExec(code.c_str());
    LOGI("[hot-reload] 内置脚本装载: %s (%s)\n", pkgUtf8.c_str(),
             pathUtf8.c_str());
}

}  // namespace hotreload
