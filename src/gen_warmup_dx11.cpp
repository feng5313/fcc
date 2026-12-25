// ============================================================================
// fcc — 安装期全量暖机链(#2203) — 声明见 gen_warmup.h; 调用方 main_dx11.cpp
// (--gen-shader-cache / --gen-gl-shader-cache: 安装器 /S、build.bat prewarm、
// 开发树 fcc_runtime_cache stamp gen)。旧 GL 链 fccGenGLParticleCache(F#2173
// 移除)的 DX 域等价物 — 结构对齐(装载→设备→编译→粒子域→泵→落盘→快照),
// 驱动缓存层换成 dx11CompileShaderEx 暖机钩子(建对象即驱动 DXBC→ISA JIT)。
// gen 期诊断走 cliPrint(ASCII: MSBuild 管道代码页不可控), dbgPrint 仅 --debug。
// ============================================================================
#include "gen_warmup.h"


#include "dx11_context.h"
#include "shader_manager.h"
#include "adaptive_quality.h"  // (#2532) WARP 泵前强制低档粒子池(aq::setMode)
#include "cache_paths.h"
#include "config.h"
#include "image_save.h"        // cliPrint
#include "log.h"               // dbgPrint
#include "platform_time.h"     // platformGetTime
#include "platform_win32.h"    // FccDirMutexGuard — cache落盘同目录实例互斥(#2217)
#include "settings_ui.h"       // settingsInit
#include "plugins/plugin_host.h"

#include "particle/particle_ui.h"
#include "particle/particle_system.h"
#include "particle/particle_textures.h"
#include "particle/particle_mesh.h"
#include "particle/particle_registry.h"
#include "particle/particle_collision.h"   // shutdownCollisionSystem(容错关闭路径)

#include <windows.h>
#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace genwarm {
namespace {

// owner 路由 job 队列 — lua worker 线程的粒子 rpc(rpcOnOwnerSync/set_mesh)
// 投递至此, 由本线程各泵消费(本线程 = owner, 直调零路由)。
std::mutex g_jobMtx;
std::vector<std::function<void()>> g_jobs;
bool g_deviceReady = false;   // setup 已建设备并打开暖机钩子
// (#2586) owner job 活动计数 — 收敛/settle 泵静默判据用: 扩展脚本的两阶段
// 注入(如鱼扩展 dims 兜底版 → m2p 后真实 AABB 版)靠 watchdog 周期性 RPC
// 重试推进(model_to_particle/槽收敛/set_pixels 每轮经 job 队列), 期间
// luaBusy 间隙=0、injectGen 不动, 旧 1s 静默窗口在重试 sleep 期提前退出
// → 第二版注入从未在 gen 预编(实测 injectGen=2, 首跑现场冷编+GPU JIT
// 卡死 21s)。job 计数随每轮重试 bump, watchdog 停(数据就绪)后静止 →
// 泵等到扩展数据真正收敛 + 注入代数静止才退出。
std::atomic<uint64_t> g_jobActivity{0};

// (#2349) gen 泵期组重建挂起 — 注入版 cs_physics 冷编同步阻塞泵循环
// (实测全展开 107s/裁剪后数十秒), 且注入代数演进期(papers/fish/block-ai
// 分批提交)每次重建都按当时注入态重编同一大 shader(base+injected+泵期
// rebuild 共 3 次)。泵期只记账不编译; settle 后注入收敛, 统一重建一次
// (最终注入态: 编译+JIT+落盘), 由 normal-slot/settle 泵的 pollHotReload
// 触发记账, particleChain 末尾消费。
bool g_rebuildSuspend = false;
bool g_rebuildPending = false;
// (#3928) 泵期注入态按代预编的上次代数(~0u=首拍强制)
unsigned g_pumpLastGen = ~0u;

// (#2235) 心跳线程 — 每 30s 向 stdout 打一行 GENHEARTBEAT。安装器对 gen
// 子进程有"日志停滞即楔死"保险丝(超时终止), 但单条大 shader 的合法慢编译
// (600KB 级粒子 cs 冷编数十秒, 高负载机器更久)期间本就没有任何 GENPROG
// 输出 → 曾被误杀成"半热缓存"(粒子段38条只编到15), 安装器静默放行 →
// 首跑全量冷编译粒子+扩展注入 shader。心跳保证进程存活期间日志持续增长,
// 保险丝只对真楔死(整进程冻结)生效; 安装器总超时仍是最终兜底。行内不含
// "GENPROG" 前缀, 安装器进度解析按行首扫描自然跳过。
std::atomic<bool> g_hbStop{false};
std::thread g_hbThread;

static void heartbeatStart() {
    if (g_hbThread.joinable()) return;
    g_hbStop.store(false);
    g_hbThread = std::thread([] {
        for (int beat = 1;; ++beat) {
            for (int s = 0; s < 300; ++s) {   // 30s = 300×100ms(可中断粒度)
                if (g_hbStop.load(std::memory_order_relaxed)) return;
                Sleep(100);
            }
            cliPrint("GENHEARTBEAT %ds\n", beat * 30);
        }
    });
}

static void heartbeatStop() {
    if (!g_hbThread.joinable()) return;
    g_hbStop.store(true);
    g_hbThread.join();
}

void drainJobs() {
    std::vector<std::function<void()>> take;
    {
        std::lock_guard<std::mutex> lk(g_jobMtx);
        take.swap(g_jobs);
    }
    for (auto& j : take) j();
}

double msSince(double t0) { return (platformGetTime() - t0) * 1000.0; }

// 泵单拍: 排水 + lua on_update + 组重建(注入版编译在本线程同步执行, 冷编译
// 数十秒阻塞本循环 = 正确, 编完继续收敛判定) + CPU 像素镜像冲刷上传。
// frameDrive: 周期帧驱动(懒加载程序用最终注入态构建)。
void pumpTick(double updT, bool frameDrive) {
    drainJobs();
    plugins().update(updT);
    shaderMgr::pollHotReload();
    if (particles::g_particleTextures)
        particles::g_particleTextures->flushPendingUploads();
    if (frameDrive && particles::g_particleSystem) {
        particles::g_particleSystem->update(1.0f / 60.0f);
        particles::g_particleSystem->render(0);   // DX域图集SRV经setAtlasSrvDX桥接
    }
}

bool anyLuaParticleData() {
    auto& reg = particles::ParticleRegistry::instance();
    for (int t = 0; t < particles::kMaxParticleTypes; t++)
        if (reg.hasCustomVariants(t)) return true;
    return false;
}

}  // namespace

// (#2219) gen 进度上报 — cliPrint 每条 fflush, 安装器轮询实时可读。
// (#2494) 输出行互斥: 与 main_dx11 genCompileNotify 的 GENFILE 行共用
// printMx — 并行编译线程与泵线程并发 cliPrint 会撕裂行(安装器 timing
// 解析到 "GENPROG 0.0150 setGENFILE..." 一类残缺, stage 数据污染)。
std::mutex& printMx() {
    static std::mutex mx;
    return mx;
}
void genProgress(double frac, const char* stage, int n, int m) {
    static double s_maxFrac = -1.0;
    if (frac < 0.0) frac = 0.0;
    if (frac > 1.0) frac = 1.0;
    if (frac <= s_maxFrac) return;   // 单调不回退(回退值/重复终点丢弃)
    s_maxFrac = frac;
    std::lock_guard<std::mutex> lk(printMx());
    if (n >= 0 && m > 0)
        cliPrint("GENPROG %.4f %s %d %d\n", frac, stage ? stage : "", n, m);
    else
        cliPrint("GENPROG %.4f %s\n", frac, stage ? stage : "");
}

int setup(int argc, char** argv) {
    double t0 = platformGetTime();
    heartbeatStart();   // (#2235) 全程心跳: 长编译期喂养安装器停滞保险丝
    // (#3393) gen预编模式标志: lua扩展(fish等)懒加载门读 FCC_GEN_MODE —
    // gen期全量登记保安装版"数据已就位, 任意场景秒开"; 运行期未使用场景
    // 不烧启动帧率。进程env随进程退出消亡, 运行期进程不受影响。
    SetEnvironmentVariableA("FCC_GEN_MODE", "1");
    genProgress(0.005, "setup_config");   // (#2219) 安装器 UI 进度

    // (#2220) 配置只读 — gen 在内存中禁用 mpv 插件(见下方 setup_plugins),
    // 退出路径 fccGracefulExitNow → settingsFlushPending 会把该内存态全量
    // 落盘, 毒化用户 fcc.json (实测全新安装 mpv_enabled:false 被持久化,
    // 装机后视频/音乐不可用)。置只读后 settingsInit 的版本落章同样不落盘
    // (gen 无需持久化任何配置)。
    settingsSetReadOnly(true);

    // 用户配置: gen 早于 main 的 settingsInit — fcc.json 的扩展开关
    // (extension_enabled:*)与本地扩展目录(localDirs)不生效则禁用包白编、
    // 本地注入漏编(首跑冷编译); 装载集必须与运行期一致。
    std::string cfgDir = fccExeDir();
    if (!cfgDir.empty()) {
        for (char& c : cfgDir)
            if (c == '/') c = '\\';
        settingsInit(cfgDir);
        cliPrint("Settings applied (extension switches + localDirs)\n");
    }

    // shader 源中心(外部化, fpk 已在 main 早期 init) + lua 注入 snippet 兜底
    // 预应用(通用机制; #2549 papers三段注入已原生内联宿主shader, 顶层
    // inject目录为空 → 通常0条; 插件缺席环境仍预热注入版)
    genProgress(0.010, "setup_shaders");
    shaderMgr::init();
    int nInj = shaderMgr::loadInjectSnippets();
    cliPrint(nInj > 0 ? "Inject snippets pre-applied: %d\n"
                      : "Inject snippets: none found\n",
             nInj);

    // owner 路由 = job 队列(本线程 = owner: 直调零路由, worker rpc 投递至此)
    particles::setParticleOwnerRoute([](std::function<void()> j) {
        std::lock_guard<std::mutex> lk(g_jobMtx);
        g_jobs.push_back(std::move(j));
        g_jobActivity.fetch_add(1, std::memory_order_relaxed);   // #2586
    });
    particles::enterParticleOwnerThread();
    // 首帧就绪门(rpcOnOwnerSync 快失败判据, 运行期=worker part1 完成点) —
    // gen 有泵, 置位后 lua worker 的同步 rpc 才会真正入队被消费
    particles::setOwnerFirstFrameDone();

    // 插件(lua): auto-scripts 在扫描线程同步执行(set_inject/set_pixels 先于首编译)
    g_config.mpvPluginEnabled = false;   // gen 无需视频后端(免 libmpv 开销)
    plugins().setCommandLine(argc, argv);
    plugins().load(false);
    {
        int wMs = 0;
        int lastProgMs = -1;
        while (!plugins().pluginsScanned() && wMs < 30000) {
            Sleep(10);
            wMs += 10;
            drainJobs();
            // (#2219) 插件扫描等待按已耗时/上限爬升(每 ~1s 一行)
            if (wMs - lastProgMs >= 1000) {
                lastProgMs = wMs;
                genProgress(0.015 + 0.035 * (double)wMs / 30000.0,
                            "setup_plugins");
            }
        }
        genProgress(0.050, "setup_plugins");
        cliPrint(plugins().pluginsScanned()
                     ? "Plugins loaded (lua auto-scripts ran)\n"
                     : "WARNING: plugin scan timeout, lua data may be missing\n");
    }

    // 无窗口设备 — 驱动 DXBC→ISA JIT 落点(与运行期同卡裁定)。
    // (#2532) WARP 不再整体跳过: 暖机泵是 lua 注入 bake 变体唯一的安装期
    // 预编阶段 (注入模板运行期由 registry 物种表 bake 出独立键, 纯编译段
    // 无法预复现) — 跳过 = WARP 机器安装后首跑分钟级冷编卡顿+水波迟出
    // (风主 #11854)。WARP 上 Basic Render Driver 走 HARDWARE 类型设备创建
    // (与运行期同路径, 失败兜底显式 WARP 重试), 仍失败才容错 return 2。
    genProgress(0.055, "setup_device");
    if (!dx11GenCreateDevice()) {
        cliPrint("Warmup chain SKIPPED: D3D device creation failed (compile-only)\n");
        return 2;
    }
    g_deviceReady = true;
    if (dx11IsBasicRenderDriver()) {
        // WARP 泵前强制低档粒子池: 全量 104 万池在软件光栅上 = GPU 分配/
        // 更新风暴 → 设备内部 OOM/DEVICE_REMOVED 楔死 (#2354 win10 铁证);
        // 低档 26 万池(≈32MB,#2553)安全。档位只影响池容量/配额, 不影响编译键集
        // (bake 变体照常全编), 配置只读(settingsSetReadOnly)不落盘。
        aq::setMode((int)aq::Mode::Low);
        cliPrint("WARP warmup: fx profile forced Low (particle pool 262144)\n");
    }
    dx11SetCompileWarmMode(true);   // 编译出口建对象 = 驱动 JIT 收取
    cliPrint("Warmup device ready (%.0f ms) - compile-time driver JIT enabled\n",
             msSince(t0));
    return 0;
}

int particleChain() {
    if (!g_deviceReady) {
        // (#2532) 设备创建失败(罕见: 楔死/假适配器探针失败)容错路径 — WARP
        // 已不再跳过暖机(setup), 走到这里=真无可用设备; 注入版预编必须补跑
        // — precompileInjectedSet 是纯 D3DCompile+磁盘缓存落盘
        // (无 D3D 设备需求, 见 particle_system.h 声明), 此处直接 return
        // 会使磁盘 snippet 的注入版程序集从未预编 → 安装后首跑
        // 拼接新键全 miss 冷编译(风主 20:27 报 cs_paper_aero/
        // fs_paper_color/vs_type_deform, #2549已原生内联; 机制保留供
        // 顶层静态snippet)。lua auto-scripts 已在 setup 阶段
        // plugins().load 提交(先于设备检查), 磁盘 snippet 亦经 setup 的
        // loadInjectSnippets 预应用 — 此时编译键与运行期注入提交同内容
        // 幂等(buildReloadProgs 同键), 首跑全 HIT。收敛泵的 lua 晚来注入
        // 演进(fish 子目录等运行期自定义注入)本就按需现编(~百ms级), 不受影响。
        double t0 = platformGetTime();
        genProgress(0.53, "pump_init_no_gpu");
        cliPrint("No-device path: precompiling injected set (pure compile, no device)\n");
        particles::ParticleSystem::precompileInjectedSet(false, true,
                                                         /*fullSet=*/true);
        cliPrint("No-GPU injected set done (%.0f ms)\n", msSince(t0));
        return 2;   // 无设备: JIT/暖机链跳过(容错现状)
    }
    double t0 = platformGetTime();
    genProgress(0.53, "pump_init");   // (#2219) init 含驱动 JIT, 可达数十秒

    // base-first: 抑制注入期 init 编基础版(=运行期 worker 启动路径实际使用的
    // 程序集, gen 暖它保证任意冷缓存机器秒级出粒子); init 在设备上建 GPU
    // 对象 = 驱动 JIT 在此自然发生。
    shaderMgr::setInjectSuppressed(true);
    if (!particles::initParticleUI(1280, 720) || !particles::g_particleSystem) {
        cliPrint("Warmup WARNING: particle system init failed (runtime compiles on demand)\n");
        return 2;
    }
    double tInit = msSince(t0);

    // 懒加载程序集: gen 场景无对应发射器, render() 内懒加载不触发 → 显式构建
    genProgress(0.57, "pump_lazy");
    particles::g_particleSystem->setScreenSize(1280, 720);
    for (int f = 0; f < 4; f++) {
        particles::g_particleSystem->update(1.0f / 60.0f);
        particles::g_particleSystem->render(0);
    }
    particles::g_particleSystem->ensureRainShader();
    particles::g_particleSystem->ensureRenderProgram();
    particles::g_particleSystem->ensureRainbowProgram();   // #2622独立彩虹FS(VS共用rain)
    particles::g_particleSystem->ensureRippleSim();
    double tFrame = msSince(t0);

    // 注册 particles 组重建回调(main 流程的注册点在 gen 早退之后; 不注册则
    // 解除抑制后 pollHotReload 恒空转 = 注入版安装期从未编译 = 首跑冷编译) —
    // gen 线程 = owner, 回调直跑两系统 reloadPrograms(内容寻址, sig-skip 幂等)
    // (#2349→#3928) 泵期组重建 — 注入代数演进期(扩展分批提交)每个代数态
    // 都是运行期首启真实会经过的注入态(fish batch end→block-ai 几何就绪
    // 后才提交, 两态间隔数秒, 各自触发 inject-only 派发编译)。旧版泵期
    // 只记账(g_rebuildSuspend)不编译 → 这些中间态键从不进安装缓存 →
    // 安装版首启现场冷编粒子组全部大 shader(实测 13 键 MISS, 单条 2.6~9.1s)。
    // 现按代增量预编: 纯 D3DCompile+磁盘落盘(precompileInjectedSet, 内容
    // 寻址 — 与上一代相同的条目秒级 HIT, 仅注入体变化的文件真编), 零
    // 设备 Create*(驱动 JIT/adopt 仍由 settle 后最终重建统一收取, 泵循环
    // 不被 GPU 对象创建阻塞)。
    // 初值 ~0u: 首拍强制预编注册时的当前注入态(setup 期 batch 已提交的
    // 扩展注入, 如 fish-pack1 — 它是运行期首启 #2547 判定时刻的注入态)。
    g_pumpLastGen = ~0u;
    shaderMgr::registerGroup(
        "particles",
        [](void*) {
            unsigned gen0 = shaderMgr::injectGen();
            if (g_rebuildSuspend) {
                // 泵期(注入演进中): 按代增量预编 — 纯 D3DCompile+磁盘落盘
                // (precompileInjectedSet 内容寻址, 与上一代相同的条目秒级
                // HIT, 仅注入体变化的文件真编), 零设备 Create*(驱动 JIT/
                // adopt 由 settle 后最终重建统一收取, 泵循环不被 GPU 对象
                // 创建阻塞)。
                if (gen0 != g_pumpLastGen) {
                    g_pumpLastGen = gen0;
                    genProgress(0.585, "pump_inject");   // <pump_normal 0.78, 单调安全
                    cliPrint("Pump inject state gen=%u: precompiling (incremental)\n",
                             gen0);
                    // fullSet=true: 泵期懒登记不含 mesh 渲染族(#2661: 暖机帧
                    // 驱动触发不到宿主对懒加载), 而它们正是首启 MISS 大头。
                    particles::ParticleSystem::precompileInjectedSet(false, true,
                                                                      /*fullSet=*/true);
                    int nPend = dx11FlushParallelJit();
                    if (nPend > 0)
                        cliPrint("Pump inject gen=%u: driver JIT flushed %d entries\n",
                                 gen0, nPend);
                    shaderMgr::clearInjectDirtyIfUnchanged(gen0);
                    return;
                }
                if (!g_rebuildPending)   // 只在首拍记账(其后dirty保留致
                    cliPrint("Rebuild suspended until settle (inject evolving)\n");
                g_rebuildPending = true;
                return;
            }
            // settle 后(挂起解除): 终态重建 — 编译+adopt+JIT(运行期暖机语义)
            if (particles::g_particleSystem)
                particles::g_particleSystem->reloadPrograms();
            if (particles::g_particleSystemFS)
                particles::g_particleSystemFS->reloadPrograms();
            shaderMgr::clearInjectDirtyIfUnchanged(gen0);
        },
        nullptr);
    // 注入版补编译 — 解除抑制 + 标 injectDirty, 下面收敛泵的 pollHotReload
    // 收组重建注入版(运行期热重载同款内容寻址键)
    // (#2349) 重建挂起: 泵期只记账(防注入演进期多次同步冷编), settle 后
    // 统一重建最终注入态
    shaderMgr::setInjectSuppressed(false);
    shaderMgr::forceInjectRebuild();
    g_rebuildSuspend = true;

    // 静默收敛泵(≤200s): 收敛条件 = lua 启动脚本完成(fcc_lua_boot_done) +
    // worker 空闲(fcc_lua_busy) + 注入代数稳定 1s(#2260: 3s→1s, 代数前进/
    // busy/在飞任一活动都会重置静默计时, 窗口只兜尾段判定; 晚来注入由
    // settle泵兜底) — 覆盖全部扩展(含安装目录
    // 既有包)晚来的 set_inject。
    // (#2235-R2) 扩展激活期 shader 预编译广播: 激活型扩展(如 block-ai)的
    // 类型注册+注入只在用户交互(菜单/--run)时提交 → gen 从未覆盖 → 安装后
    // 首次激活现场冷编粒子组注入版(用户报告#10501复发)。boot 完成后向 lua
    // 事件总线发射 'shader_precompile'(仅 gen 发射, 运行期无人发=订阅静默):
    // 扩展自愿在 handler 里做激活前的 shader 准备(注册类型/纹理/提交注入,
    // 不启动游戏逻辑)。发射后交由本收敛泵善后 — handler 在 worker 执行(其
    // owner 同步 RPC 由泵 pumpTick 服务), 提交的注入 bump injectGen → 泵等
    // 静默 → pollHotReload 收组重建 = 运行期激活同款内容寻址键进安装缓存。
    // 不在发射点同步等结果: gen 线程若停泵等待会与 handler 的 owner 同步
    // RPC 互等死锁, 结果在泵循环内异步收。
    double tConv0 = platformGetTime();
    double tQuiet = tConv0;
    unsigned lastGen = shaderMgr::injectGen();
    uint64_t lastJobAct = g_jobActivity.load(std::memory_order_relaxed);   // #2586
    bool bootLogged = false, dataLogged = anyLuaParticleData();
    bool precompileSent = false, precompileLogged = false;
    int64_t precompileEv = 0;
    const double tBoot0 = tConv0;
    genProgress(0.58, "pump_converge");   // (#2219) 最长段: 按已耗时/上限爬升
    for (int iP = 0; iP < 8000; iP++) {
        double updT = (double)iP * 0.05;
        if (updT > 295.0) updT = 295.0;   // 法线槽泵从 300 起, t 域须单调前进
        pumpTick(updT, (iP % 20) == 19);
        bool bootDone = plugins().luaBootDone();
        if (bootDone && !bootLogged) {
            bootLogged = true;
            cliPrint("Lua boot scripts done in %.0f ms (all extension injects submitted)\n",
                     msSince(tBoot0));
        }
        if (bootDone && !precompileSent) {
            // boot 完成瞬间发射一次(早于订阅注册=事件丢失; 晚发射=多等一轮)
            precompileSent = true;
            precompileEv = plugins().luaExec(
                "if fcc.events and fcc.events.emit then "
                "fcc.events.emit('shader_precompile') return 'ok' end "
                "return 'skip'");
            tQuiet = platformGetTime();
            if (precompileEv <= 0)
                cliPrint("NOTE: shader_precompile dispatch failed (lua busy)\n");
        }
        if (precompileSent && !precompileLogged && precompileEv > 0) {
            char rb[80];
            int64_t rid = plugins().luaPoll(rb, sizeof(rb));
            if (rid == precompileEv) {
                precompileLogged = true;
                cliPrint("Extension precompile event handled: %s\n", rb);
            } else if (rid > 0) {
                tQuiet = platformGetTime();   // 其他在飞lua任务: 不算静默
            }
        }
        if (!dataLogged && anyLuaParticleData()) {
            dataLogged = true;
            cliPrint("Lua particle data registered (atlas/mesh caches cover lua data)\n");
        }
        // (#2219) 收敛时长不可预知 → 按已耗时/200s上限爬升(每 ~1s 一行)
        if ((iP % 40) == 39)
            genProgress(0.58 + 0.20 * msSince(tConv0) / 200000.0,
                        "pump_converge");
        unsigned genNow = shaderMgr::injectGen();
        uint64_t jobNow = g_jobActivity.load(std::memory_order_relaxed);
        if (genNow != lastGen || jobNow != lastJobAct) {
            // #2586: job 活动=扩展 watchdog 在推进(m2p/槽收敛/set_pixels 重试),
            // 静默窗重置 — 两阶段注入的第二版提交前泵不退出
            lastGen = genNow;
            lastJobAct = jobNow;
            tQuiet = platformGetTime();
        } else if (plugins().luaBusy() > 0 || !bootDone) {
            tQuiet = platformGetTime();
        }
        // (#2549) 原papers.lua像素源已C++化(atlas cache由ensureSlotsSync原生
        // 覆盖), 不再有boot完成后仍异步补注册的内置脚本 — 移除60s额外等待;
        // 剩余lua数据源(扩展)在boot扫描期同步注册, 已由busy/bootDone覆盖。
        // (#2586) 静默阈值 1s→5s: 扩展 watchdog 的 m2p 重试在"基础设施
        // 未就绪"期走 fail-fast 路径(worker 线程直接返回 error, 不投 owner
        // job) → job 计数盲区; 首个 m2p 成功(实测装载后 ~2.5s)起成功路径
        // 经 rpcOnOwnerSync 投 job → 计数接管静默判定。5s 覆盖盲区窗口。
        if (msSince(tQuiet) >= 5000.0) break;   // #2260/#2586
        Sleep(25);                              // 在飞任一活动都重置tQuiet,
    }                                           // 窗口只兜"最后动作后无新增";
                                                // 晚来注入由settle泵30s兜底)
    double tConv = msSince(tConv0);
    cliPrint("Convergence pump done in %.0f ms (injectGen=%u)\n", tConv, lastGen);

    // 法线槽泵: lua 侧 buildNormalSlot 按 on_update 的 t 节流逐个计算 + 异步
    // 上传; 模拟 t 前进(0.25s/步 ×120 = 30s 模拟域)覆盖全部槽, 落盘在其后
    // = 法线槽数据一并入 cache(否则安装后每进程重算 Sobel + 上传)。
    double tSlot0 = platformGetTime();
    genProgress(0.78, "pump_normal");   // (#2219) 固定 120 步 → 精确完成度
    for (int iN = 0; iN < 120; iN++) {
        pumpTick(300.0 + (double)iN * 0.25, (iN % 10) == 9);
        Sleep(25);
        if ((iN % 12) == 11)
            genProgress(0.78 + 0.04 * (double)(iN + 1) / 120.0, "pump_normal",
                        iN + 1, 120);
    }
    double tSlot = msSince(tSlot0);
    cliPrint("Normal-slot pump done (%.0f ms)\n", tSlot);

    // 终局收敛: 上段泵期间晚来的注入收尾编译 — 泵到注入代数 + lua 队列双静默
    // (1s, #2260)或 30s 上限, 保证落盘前的程序集 = 最终注入态。
    double tSettle0 = platformGetTime();
    unsigned lastGen2 = shaderMgr::injectGen();
    uint64_t lastJobAct2 = g_jobActivity.load(std::memory_order_relaxed);  // #2586
    double tSetQuiet = tSettle0;
    genProgress(0.82, "pump_settle");
    for (int iS = 0; iS < 1200; iS++) {
        pumpTick(400.0 + (double)iS * 0.05, false);
        // (#2219) 按 已耗时/30s上限 爬升(每 ~1s 一行)
        if ((iS % 40) == 39)
            genProgress(0.82 + 0.03 * msSince(tSettle0) / 30000.0, "pump_settle");
        unsigned g2 = shaderMgr::injectGen();
        uint64_t job2 = g_jobActivity.load(std::memory_order_relaxed);
        if (g2 != lastGen2 || job2 != lastJobAct2 ||
            plugins().luaBusy() > 0) {
            lastGen2 = g2;
            lastJobAct2 = job2;
            tSetQuiet = platformGetTime();
        }
        if (msSince(tSetQuiet) >= 1000.0) break;   // #2260: 2s→1s 同收敛泵
        Sleep(25);
    }
    double tSettle = msSince(tSettle0);

    // (#2349) 泵收敛后统一重建最终注入态 — 泵期挂起积攒的重建在此一次性
    // 执行: 最终注入版编译(大 shader 冷编数十秒, 心跳线程保活)+adopt换装
    // (驱动JIT)+磁盘缓存落盘。GENPROG 阶段行按已耗时爬升, 编译计数钩子
    // 已注销(main 段末), 此处阶段进度即可视反馈。
    double tInj0 = platformGetTime();
    g_rebuildSuspend = false;
    if (g_rebuildPending) {
        g_rebuildPending = false;
        genProgress(0.855, "inject_compile");   // >settle上限0.85, <save_cache 0.86
        unsigned gen0 = shaderMgr::injectGen();
        if (particles::g_particleSystem)
            particles::g_particleSystem->reloadPrograms();
        if (particles::g_particleSystemFS)
            particles::g_particleSystemFS->reloadPrograms();
        shaderMgr::clearInjectDirtyIfUnchanged(gen0);
        int nPend = dx11FlushParallelJit();   // 编译出口挂起的驱动JIT收取
        if (nPend > 0)
            cliPrint("Final inject rebuild: driver JIT flushed %d entries\n",
                     nPend);
        cliPrint("Inject rebuild (final state) done in %.0f ms\n",
                 msSince(tInj0));
    }

    // (#11678) 注入版全量变体兜底 — 收敛泵的 lua 脚本可能放置物种(暖机
    // 场景发射器) → 上方最终重建按暖机激活集过滤编译注入版; 运行期开图
    // 场景的激活集与之不同 = 过滤版新键必 miss。运行期"全量版缓存回退"
    // (pickActiveVariant)要求注入版全量键(gen 空激活集语义)必须在缓存 —
    // 这是"安装后首跑任意场景零现场编译"的最后一环。清激活集显式预编:
    // 无暖机物种时全部 HIT 零成本; 有物种时补编全量版大 shader(冷编
    // 数十秒~百秒, 心跳线程保活安装器保险丝), GENFILE 行驱动安装 UI
    // 文件级显示。此后仅剩落盘/快照(无编译), 无需恢复激活集。
    {
        double tFu0 = platformGetTime();
        genProgress(0.856, "inject_full");   // <save_cache 0.86, 单调安全
        bool hadActive = !shaderMgr::activeTypeFilesEmpty();
        if (hadActive) shaderMgr::setActiveTypeFiles({});
        bool okInj = particles::ParticleSystem::precompileInjectedSet(false, true,
                                                                      /*fullSet=*/true);
        int nPendFu = dx11FlushParallelJit();   // 新编条目驱动 JIT 收取
        cliPrint("Inject FULL-variant precompile %s (%.0f ms, jit=%d)%s\n",
                 okInj ? "ok" : "FAILED", msSince(tFu0), nPendFu,
                 hadActive ? " [active set was non-empty -> variant gap closed]"
                           : "");
    }

    // (#2586) dispatch 级驱动 JIT 预热 — Create+Release(warm 链)只收 Create
    // 级 JIT; NV 驱动 deferred compile 在**首次真实 dispatch**才完成剩余
    // DXBC→ISA/PSO 编译(新装 fcc 冷场景实测: 注入版 adopt 后 GPU 队列堵死
    // Present 21041ms = 前台冻结几十秒, r2 仅验过 DXCache 已热的场景未暴露)。
    // 上面程序集已全部 adopt, spawn 代表类型粒子跑数帧真实 update+render:
    // emit/physics/compact/sort/各渲染路径全套 dispatch + draw → dispatch 级
    // JIT 落机器级驱动缓存(下次同键 Create 后 dispatch 直接命中)。然后清场。
    // 类型覆盖: Leaf=通用 billboard, Bird=mesh 路径(csMeshSort/vs_type_deform
    // 注入族), Fish=内置鱼群(鱼 CS/VS 注入路径), Rain=全屏雨帘; 均为内置资源
    // (initParticleTextures 已备 atlas/mesh), 与运行期真实场景同程序同键。
    {
        double tWu0 = platformGetTime();
        genProgress(0.858, "jit_dispatch");   // <save_cache 0.86, 单调安全
        // 程序集重建为全量版(inject_full 已清激活集; reloadPrograms 同步编译
        // 全 HIT + adopt) — 下方 spawn 的 dispatch JIT 预热落在全量版对象上,
        // 与运行期"过滤版 miss → 全量版回退"(pickActiveVariant)的实际使用
        // 程序同键, 任意场景首跑 dispatch 直接命中驱动缓存。
        if (particles::g_particleSystem)
            particles::g_particleSystem->reloadPrograms();
        if (particles::g_particleSystemFS)
            particles::g_particleSystemFS->reloadPrograms();
        int warmIds[11] = {-1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1};
        int nWarm = 0;
        // (#2597拆分§3.1) +Spark/SnowHail/Fire/Firework: 发射7单元分组dispatch,
        // 每单元需真实dispatch一次落驱动JIT缓存(旧单shader全类型同键时代
        // 4类型即覆盖; 7单元下gen/bird/fish由{0,5,6,7}覆盖, 补4/8/10/13四域)
        // (#2597 B2) +Insect/Smoke/Paper: mesh渲染12宿主后鸟5/鱼6/雪8已覆盖,
        // 补虫16/烟12/纸3三域(专批draw驱动JIT预热; paper无mesh形变亦走
        // 专批真深度pass)
        const int warmTypes[11] = {0, 5, 6, 7, 4, 8, 10, 13, 16, 12, 3};   // Leaf/Bird/Fish/Rain/Spark/SnowHail/Fire/Firework/Insect/Smoke/Paper
        for (int t : warmTypes) {
            particles::EmitterConfig cfg;
            cfg.type = t;
            cfg.emitRate = 400.0f;
            cfg.maxParticles = 64;
            cfg.sizeX = cfg.sizeY = cfg.sizeZ = 60.0f;
            warmIds[nWarm++] = particles::g_particleSystem->addEmitter(cfg);
        }
        for (int fW = 0; fW < 12; fW++) {
            particles::g_particleSystem->update(1.0f / 60.0f);
            particles::g_particleSystem->render(0);
            // t 域 500 起(settle 泵上限 460 之后, 保持法线槽 t 单调前进)
            pumpTick(500.0 + (double)fW * 0.05, false);   // 排水(扩展对spawn的反应)
        }
        for (int i = 0; i < nWarm; i++)
            if (warmIds[i] >= 0)
                particles::g_particleSystem->removeEmitter(warmIds[i]);
        particles::g_particleSystem->killAllParticles();
        if (g_dx11.context) g_dx11.context->Flush();   // GPU 工作入队(驱动缓存收取)
        cliPrint("Dispatch-JIT warmup done (%.0f ms)\n", msSince(tWu0));
    }

    // (#3504) 动态类型(扩展)FS发射器暖机 — 扩展鱼缸由场景sidecar/面板开缸,
    // gen期缸关(FS系统无发射器)→动态类型程序集/懒编译/dispatch级JIT从未触发
    // (实测: 安装后首开鱼图冷编16个新键卡死)。jit_dispatch只暖主系统内置类型;
    // 扩展动态类型(如鱼缸type18/behavior=6)注册在FS系统(emitPositionMode=5同路由)。
    // 此处为全部注册动态类型派生FS发射器+reloadPrograms+真实渲染帧→懒编译+dispatch
    // JIT全部落安装缓存, 安装后首开任意场景直接命中。
    {
        double tDw0 = platformGetTime();
        genProgress(0.8582, "dyn_warm");   // >jit_dispatch 0.858, <group_sweep 0.8585
        std::vector<int> dynIds;
        if (particles::g_particleSystemFS) {
            for (int t : particles::ParticleRegistry::instance().dynamicTypes()) {
                particles::EmitterConfig cfg;
                cfg.type = t;
                cfg.emitRate = 400.0f;
                cfg.maxParticles = 64;
                cfg.sizeX = cfg.sizeY = cfg.sizeZ = 60.0f;
                cfg.emitPositionMode = 5;   // FS全屏发射盒(与运行期鱼缸emitters.add同路由)
                int id = particles::g_particleSystemFS->addEmitter(cfg);
                if (id >= 0) dynIds.push_back(id);
            }
        }
        if (!dynIds.empty()) {
            // 程序集重建(含动态类型变体) — 同步编译+adopt
            if (particles::g_particleSystemFS)
                particles::g_particleSystemFS->reloadPrograms();
            if (particles::g_particleSystem)
                particles::g_particleSystem->reloadPrograms();
            // 真实渲染帧: 懒编译+dispatch级驱动JIT(t域续jit_dispatch 500+之后)
            for (int fD = 0; fD < 10; fD++) {
                if (particles::g_particleSystemFS) {
                    particles::g_particleSystemFS->update(1.0f / 60.0f);
                    particles::g_particleSystemFS->render(0);
                }
                pumpTick(540.0 + (double)fD * 0.05, false);   // 排水(扩展对spawn的反应)
            }
            int nJit = dx11FlushParallelJit();
            for (int id : dynIds)
                particles::g_particleSystemFS->removeEmitter(id);
            particles::g_particleSystemFS->killAllParticles();
            if (g_dx11.context) g_dx11.context->Flush();
            cliPrint("Dynamic-type warmup done (%d emitters, %.0f ms, jit=%d)\n",
                     (int)dynIds.size(), msSince(tDw0), nJit);
        } else {
            cliPrint("Dynamic-type warmup: no dynamic types\n");
        }
    }

    // (#2613) 全集兜底预编译 — jit_dispatch 的真实 spawn 已触发全部懒登记
    // (groupSourcePaths=组文件全集), 扩展注入也已终态提交。此处以终态把
    // 粒子域 base+injected 两版全集落盘(已编条目内容寻址秒级 HIT, 仅补
    // 增量); 枚举=collectPrecEnum 组扫描全自动(与运行期 buildReloadProgs
    // 同构) — 静态清单退役后这是"运行期任何懒登记子集的键 ⊆ 安装缓存"
    // 的结构性保证, 新增 shader 文件自动纳入, 杜绝首跑现场冷编译。
    {
        double tSwp0 = platformGetTime();
        genProgress(0.8585, "group_sweep");   // >jit_dispatch 0.858, <save_cache 0.86
        bool okB = particles::ParticleSystem::buildBaseProgramSet(false, true,
                                                                  /*fullSet=*/true);
        int nPendB = dx11FlushParallelJit();
        bool okI = particles::ParticleSystem::precompileInjectedSet(false, true,
                                                                    /*fullSet=*/true);
        int nPendI = dx11FlushParallelJit();
        cliPrint("Group sweep precompile (full auto): base=%s injected=%s "
                 "(%.0f ms, jit=%d+%d)\n",
                 okB ? "ok" : "FAIL", okI ? "ok" : "FAIL", msSince(tSwp0),
                 nPendB, nPendI);
    }

    // 落盘全部 cache(此时 atlas/mesh 已含 lua 登记数据) — 路径 = 运行期 init
    // 读取路径(.cache/), 首跑零生成。
    // (#2217) 同目录实例互斥: atlas/perlin/mesh 是MB级大文件, 与另一实例
    // (安装器prewarm/手动gen/运行实例)交叉写同一cache文件必坏; 等锁泵消息
    // 有界10s, 超时降级跳过落盘(本次gen产物留内存, 首跑重新生成, 慢不坏)。
    std::string cacheDir = fccCacheDir();
    fccEnsureCacheDir();
    genProgress(0.86, "save_cache");   // (#2219) atlas/perlin/mesh MB级落盘
    if (!cacheDir.empty()) {
        FccDirMutexGuard cacheWriteLock("ShBuild", 10000);
        for (char& c : cacheDir)
            if (c == '/') c = '\\';
        if (cacheWriteLock.h) {
            if (particles::g_particleTextures) {
                if (particles::saveAtlasCache((cacheDir + "\\particle_atlas.cache").c_str()))
                    cliPrint("Atlas cache saved -> %s\\particle_atlas.cache\n", cacheDir.c_str());
                if (particles::g_particleTextures->savePerlinCache(
                        (cacheDir + "\\particle_perlin.cache").c_str()))
                    cliPrint("Perlin cache saved -> %s\\particle_perlin.cache\n", cacheDir.c_str());
            }
            if (particles::saveParticleMeshCache((cacheDir + "\\particle_mesh.cache").c_str()))
                cliPrint("Mesh cache saved -> %s\\particle_mesh.cache\n", cacheDir.c_str());
        } else {
            cliPrint("WARN: cache write skipped — dir lock busy (another instance?)\n");
        }
    }

    // LKG 快照推进: 真源(含注入展开)写入 last-good — 首跑服役快照 = gen 编译用
    // 的同一份源(hash 一致 + disengage 零 dirty, 消除首跑"旧快照热显→后台冷编"
    // 路径)。仅全程无错时推进(编译失败保留旧好快照); >0 = 有差异被写入。
    int hits = 0, misses = 0, errors = 0;
    dx11CompileStats(&hits, &misses, &errors);
    if (errors == 0) {
        genProgress(0.95, "snapshot");   // (#2219) LKG 快照推进
        int nSnap = shaderMgr::snapshotLastGood();
        if (nSnap > 0)
            cliPrint("Last-good snapshot advanced: %d file(s)\n", nSnap);
    }

    int wCreated = 0, wSlow = 0;
    double wMs = 0.0;
    dx11WarmStats(&wCreated, &wSlow, &wMs);
    cliPrint("Warmup summary: init %.0f ms, frames %.0f ms, converge %.0f ms, "
             "normal-slot %.0f ms, settle %.0f ms, total %.0f ms\n",
             tInit, tFrame - tInit, tConv, tSlot, tSettle, msSince(t0));
    cliPrint("Driver JIT: entries=%d slow=%d total=%.0f ms (compile hits=%d miss=%d err=%d)\n",
             wCreated, wSlow, wMs, hits, misses, errors);
    const char* slow = dx11WarmSlowList();
    if (slow && slow[0])
        cliPrint("%s", slow);
    // (#2235) 终态 done 行不在本函数打印 — main 出口经 dx11VerifyCacheFiles
    // 自校验(防"日志完成但文件缺失"半热缓存)后才打印, 安装器据此判定完备。
    return errors > 0 ? 3 : 0;
}

void finish() {
    heartbeatStop();   // (#2235) 心跳线程先收(其后不再有任何输出)

    // 卸载插件(停 lua worker 线程) — 之后子系统关闭期无在途 rpc
    plugins().unload();

    if (particles::g_particleUI) {
        particles::g_particleUI->shutdown();   // meshes→collision→system→textures
        delete particles::g_particleUI;
        particles::g_particleUI = nullptr;
    } else {
        // init 失败容错路径: 已建起来的子系统单独关闭(各自判空幂等)
        particles::shutdownParticleMeshes();
        particles::shutdownCollisionSystem();
        particles::shutdownParticleSystem();
        particles::shutdownParticleTextures();
    }

    // 设备释放(仅本链创建的 device/context) — GPU 对象全部归还后再交还驱动,
    // 调用方随后 fccGracefulExitNow(ExitProcess → detach 期驱动缓存落盘)。
    dx11SetCompileWarmMode(false);
    if (g_deviceReady) {
        if (g_dx11.context) g_dx11.context->Flush();
        SAFE_RELEASE(g_dx11.context);
        SAFE_RELEASE(g_dx11.device);
        g_deviceReady = false;
    }
}

}  // namespace genwarm

