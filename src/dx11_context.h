#pragma once
// ============================================================================
// fcc — DX11 渲染上下文：D3D11 设备 + 合成交换链 + DirectComposition
// 全 GPU 管线，零 CPU 回读，DWM 原生 Alpha 合成
// ============================================================================

#include <cstddef>
#include <cstdint>
#include <functional>   // (#2595) dx11RunCompileThread std::function
#include <string>
#include <vector>
#include <d3d11.h>
#include <dxgi1_3.h>
#include <dcomp.h>
#include <d3dcompiler.h>

// C++ 模式 COM 接口直接使用虚函数调用
#define SAFE_RELEASE(p) do { if ((p)) { (p)->Release(); (p) = nullptr; } } while(0)

// DX11 全局上下文
struct DX11Ctx {
    ID3D11Device*           device = nullptr;
    ID3D11DeviceContext*    context = nullptr;
    IDXGISwapChain1*        swapChain = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;
    IDXGIDevice*            dxgiDevice = nullptr;
    IDXGIFactory2*          dxgiFactory = nullptr;
    IDCompositionDevice*    dcompDevice = nullptr;
    IDCompositionTarget*    dcompTarget = nullptr;
    IDCompositionVisual*    dcompVisual = nullptr;
    int                     width = 0;
    int                     height = 0;
    // VM/Basic Render Driver(如Hyper-V视频)下 DComp 内容不上屏 →
    // 改用 CreateSwapChainForHwnd 不透明路径（DWM 重定向表面，兼容性最高）
    bool                    hwndSwapChain = false;
    // #9656: 离屏场景RT — 全部渲染写 sceneTex (rtv 即其视图),
    // dx11CompositeScene 时直拷(sceneTex→backbuffer)→Present (#2190: FXAA
    // 已移除); 每帧提交, Present 失败退避 (主循环率=真实呈现率)
    ID3D11Texture2D*        sceneTex = nullptr;
    ID3D11ShaderResourceView* sceneSrv = nullptr;
    // #9656三改: 真实呈现帧率 (0.5s窗口, dx11Present 维护) — 日志诊断用
    double                  presentedFps = 0.0;
    // #9656四改: 主循环渲染率 (0.5s窗口, dx11Present 维护) — 信息栏FPS数据源
    // (真实性能=渲染吞吐, 游戏口径; 呈现率受 DWM 合成约束, 无限制模式≠性能)
    double                  loopFps = 0.0;
    // 全屏粒子全穿透overlay窗口的合成交换链 (与主窗同一DComp设备)
    IDXGISwapChain1*        fsSwapChain = nullptr;
    ID3D11RenderTargetView* fsRtv = nullptr;
    IDCompositionTarget*    fsDcompTarget = nullptr;
    IDCompositionVisual*    fsDcompVisual = nullptr;
    // 实际承载设备的 DXGI 适配器名(UTF-8, dx11Init 填充; 诊断/跨卡判定用)
    char                    deviceAdapterName[128] = {};
    UINT                    deviceVendorId = 0;   // (#2354) DXGI_ADAPTER_DESC.VendorId (0x8086=Intel)
    // (#2564) HDR 输出模式: 交换链 R10G10B10A2 + DXGI G2084/P2020 色彩空间,
    // sceneTex 语义切线性光; false = 现 sRGB LDR 路径行为完全不变
    bool                    hdrOut = false;
};

extern DX11Ctx g_dx11;

/// 快速渲染模式（无GPU/VM软件渲染环境）。
/// 检测到 Basic Render Driver 时置 true：禁用阴影/布料/柔体/粒子，
/// 图片用 4 顶点 quad 直接渲染（512² 网格软光栅是最大瓶颈）。
/// 不写入 g_config（避免持久化污染用户设置），仅运行期生效。
extern bool g_fastRenderMode;

/// 检测 VM/软件渲染环境（Hyper-V视频/Basic Render Driver, ven=0x1414）。
/// 该环境下 DComp 内容不上屏，须降级 HWND 交换链兼容路径。
/// 结果进程内缓存；不依赖 D3D 设备，可在窗口创建前调用。
/// (#2220v3) 加固: 除适配器0关键词外, 全枚举确认进程内不存在任何真实
/// 第三方硬件适配器(枚举失败/仅微软软件适配器同样视为 VM) — 覆盖 VM
/// 显示子系统会话瞬态(适配器0枚举异常)导致的误放行。
bool dx11IsBasicRenderDriver();

/// (#2354 风主18:50令) Intel全线GPU判定(ven=0x8086, 含Xe/Arc) — 授权档
/// quad回退判据: xin UHD620实锤deform buffer数据错乱(ed84c68e7 renderBufferReady
/// 守卫挡不住Intel路径 — CS dispatch计数>0+容量覆盖全过, VS读到的顶点数据
/// 仍错乱, 图片裂2×2四块) + 512²mesh渲染40ms/帧=拖动延迟巨大。显示正确优先,
/// 与WARP同策(quad无deform绑定=永不撕裂+拖动流畅)。FCC_INTEL_MESH=1逃生门
/// (诊断/Arc用户opt-in强制mesh)。依赖设备创建后deviceVendorId, 创建前恒false。
bool dx11IsIntelGpu();

/// (2026-11-01 事务#2544) FCC_FORCE_QUAD=1 逃生门 — 仅未实证厂商(非N/I/A,
/// 即国产卡等)生效: 实机 deform buffer 数据错乱时强制 quad 路径(显示正确
/// 优先)。三大厂各自判定不受影响。设备创建前恒 false。
bool dx11ForceQuadRender();

/// (#2354/#11095) 纯软件适配器判定(WARP/BasicRenderDriver/进程内无任何真实
/// 硬件适配器) — 呈现分叉判据: true=快速路径保留 readback+UPLW(1.33.32级
/// 流畅基准, WARP=CPU光栅器回读无惩罚); false=真硬件机(iGPU门控命中)的
/// fastRenderMode 呈现走 swapchain Present 纯GPU零回读。正解粘滞缓存。
bool dx11IsWarpSoftwareAdapter();

/// (#2220v3) 枚举返回首个真实第三方硬件适配器(ven≠0x1414 微软/Hyper-V/
/// Basic Render 等软件适配器全部排除)。DXGI 工厂创建失败/枚举 0 适配器/
/// 全为微软软件适配器 → 返回 nullptr。返回的 IDXGIAdapter1* 引用归调用方
/// (用毕 Release)。安装器(noGpuNoDx11)与运行期(dx11IsBasicRenderDriver)
/// 同源判定, 两处永不漂移。
IDXGIAdapter1* dx11FindRealHardwareAdapter();

/// (#2283 C1) 进程内是否存在 NVIDIA 硬件适配器(ven=0x10DE)。SR 引擎(onnxruntime)
/// 默认锁 NVIDIA CUDA EP(配置 sr.gpu_device="RTX 2080 Ti"); 纯 Intel/AMD 机器无
/// CUDA → onnxruntime 回退 DML/Intel 驱动路径实测随机崩溃(Intel UHD620 igc64.dll
/// shader 编译器 0xC0000005)。启动据此判定: 无 NVIDIA → 调用方强制禁 SR, 不进该路径。
bool dx11HasNvidiaAdapter();

/// (#2345) 实际承载设备适配器的专用显存字节数(DXGI adapter desc, µs级, 进程内
/// 缓存)。供纹理缓存 VRAM 字节预算使用 — 出图/驱逐等主线程路径禁止改走 perf
/// 快照取此值(其实现场采样=PDH GPU Engine 计数器首开~350ms+全系统线程快照
/// ~270ms, epyc 实测铁证)。无设备/查询失败返回 0(=调用方不启用该预算)。
uint64_t dx11AdapterDedicatedVram();

/// (#2606#12285) UMA判定 — Intel核显(0x8086)或 dedicated≤1GB 共享内存设备
/// 返回 true: 纹理驻留系统内存, VRAM预算走启动空闲×2/3原则而非假dedicated。
/// 离散GPU返回 false → 用 dedicated×0.9 真实VRAM。µs级, 进程内缓存。
bool dx11AdapterIsUMA();

/// (#2354) 进程内是否存在 Intel 硬件适配器(ven=0x8086, DXGI 枚举设备无关,
/// 窗口创建前可用; 仿 dx11HasNvidiaAdapter 模式, 含混合GPU场景)。
bool dx11HasIntelAdapter();

/// (#2678风主令) 低性能硬件判定 — 无显卡(全软件适配器)或集显级GPU(Intel UHD
/// 及相近/更低核显: dedicated≤512MB且无NVIDIA独显)。消费点=呈现/性能语义:
/// UPLW→DComp 直呈切换(#2678 xin UHD620 实测 UPLW回读 pres 199~526ms)、
/// 缩放平滑禁用(#12736)、信息栏呛断(#2642)、视频硬件直通默认(#2665)。
/// 特效默认关闭门槛已由 dx11FxLowEndGpu() 承担(#2706=不超过 HD Graphics 520)。
/// DXGI全枚举, 窗口创建前可用, 结果进程内缓存。
bool dx11LowEndGpu();

/// (#2706风主令) 特效默认关闭门槛 — 不超过 Intel HD Graphics 520(Skylake GT2)的
/// 适配器(含无显卡)返回 true: 安装器默认落盘"特效=无"+硬件性能不足锁、自动档
/// 起步=无、fx 锁不自愈。高于此卡(UHD620+/Iris/Arc/独显/AMD 强 APU)不关特效。
/// 与 dx11LowEndGpu()(#2678"集显级"呈现性能判据: UPLW/DComp 切换·缩放平滑·
/// 信息栏呛断·视频硬件直通)语义分离 — 后者继续让 UHD620 级走 DComp(#2703 已
/// 根治该级呈现卡顿)。分档按 DXGI adapter Description 型号名(纯函数可核对),
/// 结果进程内缓存; 安装器落盘与运行期自动档起步均消费。
bool dx11FxLowEndGpu();

/// (#2706) 单适配器特效门槛判定(纯函数, 不枚举) — vendorId/名称/专用显存
/// → true=不超过 Intel HD Graphics 520(该适配器应默认关特效)。
bool dx11FxAdapterAtOrBelowHD520(unsigned long vendorId, const wchar_t* name,
                                 unsigned long long dedicated);

/// (#2706) 硬件适配器清单诊断(RPC app.gpu_tier 分档核对用): 全枚举并跳过微软
/// 软件适配器, 逐项附 atOrBelowHd520。µs级, 每次现取不缓存。
struct Dx11AdapterInfo {
    std::string nameUtf8;
    unsigned long vendorId = 0;
    unsigned long deviceId = 0;
    unsigned long long dedicated = 0;
    bool atOrBelowHd520 = false;
};
void dx11EnumerateHardwareAdapters(std::vector<Dx11AdapterInfo>& out);

/// (#2354风主20:40令插线; #2428/#11424风主令定案默认化) UPLW立即呈现路径判定 —
/// WARP恒走(readback+UPLW, 1.33.32流畅基准); Intel真GPU默认启用(无NVIDIA时):
/// iGPU共享内存readback近零成本 + UPLW无swapchain/DWM帧队列=拖动跟手
/// (win10 WARP 15fps拖动流畅实测, vs xin DComp多帧管线延迟即使高fps也滞后
/// 鼠标; 风主令: 禁DComp/present呈现队列, 只使用最新帧)。env FCC_INTEL_UPLW=0
/// 诊断逃生门回退DComp。Intel UPLW下特效保留(fastRenderMode不触发, 与WARP
/// 特效禁不同); FS全屏粒子DComp层此模式不可用(安全降级)。窗口创建前可用
/// (env+枚举判定, NVIDIA机直通零变化)。结果进程内缓存。
/// (#2678) 例外: dx11LowEndGpu() 低性能集显不走UPLW — 该级硬件回读上屏实测
/// pres=199~526ms/帧(fps 4~5)=交互卡死, DComp直呈 pres=0.26~0.66ms(fps 92~150)。
bool dx11UplwActive();

/// (#12736风主令) 缩放平滑动画许可 — 低性能硬件(dx11LowEndGpu)或实测帧率过低
/// (<30fps)时 false: 平滑靠逐帧 lerp 推进, 低帧率下收敛需 ~10 帧=数秒"到位"
/// 延迟, 必须一步到位(目标值直接落 scale/offset)。帧率读数用主循环呈现统计。
bool dx11ZoomSmoothAllowed();

/// (#2665) wid直通视频合成呈现路径 — mpv wid嵌入(视频由插件独立窗GPU呈现,
/// 不经宿主)时主窗停用UPLW(逐像素CPU回读上屏), 改走合成交换链+DirectComposition:
/// 场景在视频矩形处不画(alpha=0)→下层vid窗透出满帧视频, UI(面板/菜单/信息栏)
/// 由DWM直接合成其上; 主窗 SLWA(255)使整窗鼠标命中主窗→交互即时零消息丢失。
/// dx11Present 按 wid 状态翻转自动 enter/exit; 失败回退UPLW。
bool dx11WidCompositionActive();

/// (#2665) UPLW 呈现路径是否实际生效 — dx11UplwActive() 且未被 wid 合成路径
/// 接管。凡"像素走CPU回读"语义的消费点(composite/cursor/直渲判定/冻结/截图)
/// 必须用此判定, 裸 dx11UplwActive() 在 wid 合成期会误判为CPU像素流。
bool dx11UplwPresentActive();

/// (#2560) UPLW 冻结源有效 — s_uplwBuf 已含真实渲染含图帧(textureId!=0
/// 时回读成功)。先行图期间开始拖动(主链首帧回读前 isDragging 已置位)时
/// 缓冲为零初始化/无图空白, 不得作拖动冻结平移源(平移帧全透明 → ULW 覆盖
/// 先行图 = "拖住WARP图不松开DX图不显示"根因)。主循环 uplwDragFreeze 渲染
/// 门控联动: 源无效时拖动中不跳渲染, 保证首帧含图渲染+回读后再冻结。
bool dx11UplwFreezeSourceValid();

/// (#2642) UPLW 缩放冻结帧逐帧eval — 主循环渲染段之前调用, 一次性决定
/// 本帧是否走缩放冻结合成(dx11Present 消费同一结果 dx11UplwZoomFreezeFrame,
/// 渲染门与呈现两侧独立判定会错位=闪烁)。手势窗口 = zoomAnimating 期间 +
/// 结束后短窗(连续滚轮间隙不落回渲染帧=无交替沸腾); 期间信息栏一律关闭
/// (已显示的立即关, 再点亮由 dx11UplwBarChoked 呛断) — 冻结快照/合成帧
/// 因此无信息栏像素, 停顿/松手后恢复正常显示逻辑。
void dx11UplwZoomFreezeEval();
bool dx11UplwZoomFreezeFrame();

/// (#2642) 信息栏呛断 — viewer.showInfoBar 调用点: 低性能硬件(UPLW)缩放
/// 手势窗口或拖动期间一律不点亮信息栏。
bool dx11UplwBarChoked();

/// (#2642) UPLW 拖动冻结源就绪 — 屏幕当前内容==s_uplwBuf 且无信息栏像素
/// (干净帧)。未就绪时主循环不跳渲染、dx11Present 走回读路径, 一帧当前
/// 状态无栏渲染上屏后自动就绪(根除陈旧源冻结=拖动变小/擦带残缺)。
bool dx11UplwDragFreezeReady();

/// (#16858) 拖动平移帧门 — 主循环 gate 每帧设置, dx11Present pan 分支
/// 消费(同源判定, 防错位)。拖动中恒 true; WARP 周期补全帧置 false 一帧
/// → present 走回读路径上屏完整渲染帧, 移入屏幕的屏外区域补全。
void dx11UplwSetDragPanGate(bool v);

/// (#2560) UPLW 已真实上屏过含图帧(正常回读 doUplw 或冻结平移帧)。
/// warpboot 拆卸安全网: UPLW 机"视觉出图"打点必须等含图帧物理上屏
/// (先行图被真实覆盖), 而非仅 present 被调用 — 否则先行图资源被拆而
/// DX 帧从未上屏 = 图片消失。DComp 路径 present 即真实呈现, 不受此约束。
bool dx11UplwContentShown();

/// (#2678) UPLW 屏幕静态确认 — 连续≥3帧回读内容==已上屏内容(memcmp零漏检)
/// 且无欠屏、已上屏过含图帧。主循环静态场景签名门用它作二次确认: 签名未变
/// + 本判定为真 → 屏幕必然与最新渲染一致, 跳过渲染与全帧回读(Intel UPLW
/// 路径Map 4K实测~300ms/帧, 静止画面逐帧重跑=交互卡死丢消息真凶)。
bool dx11ScreenStatic();

/// (#2560) 本帧渲染内容有效性 — main_dx11 display-gate 渲染段每帧写入:
/// true=本帧含有效画面(图片渲染/hold铺底/隐藏模式透明清屏), false=未就绪
/// 透明帧(纹理已就绪但布料 mesh 未建且无 hold 帧)。false 帧 UPLW 禁止上屏
/// (覆盖先行图=WARP→DX切换闪烁)。textureId 只证明图已加载不证明本帧画了图。
void dx11UplwSetFrameContentValid(bool v);

/// (#3061风主令#15467) 曾上屏过有效画面(启动以来闩锁, 仅首次 true 置位) —
/// 窗口命中层消费: false=fcc 尚未真正显示 UI/图片, 输入穿透(不截断用户)。
bool dx11EverContentShown();

/// (#2545) DirectComposition 不可用判定（进程内粘滞缓存，窗口创建前可用）。
/// wine：dcomp.dll 为纯 stub（DCompositionCreateDevice* 恒 E_NOTIMPL，
/// wine-11 源码实证）→ 主呈现与 FS overlay 均不创建 DComp 对象/合成交换链。
/// 原生 Windows 恒 false（真实路径零变化）；env FCC_DCOMP_UNAVAILABLE=1
/// 诊断逃生门（Windows 上模拟 wine 降级路径做回归测试）。
bool dx11DCompUnavailable();

/// (#2354) 慢GPU迟滞锁存判定 — 全部自适应降档消费者(skyLo合成分率/march
/// 采样/各节流)统一使用。禁止裸比较 presentedFps∈(0.1,45): pFps
/// 跨阈值抖动时消费者每帧翻转 = 分辨率/帧率档反复跳变(分辨率低+疯狂闪烁,
/// epyc 4K 实测 skyDiag slow 翻转铁证)。规则: 启动宽限 12s(启动风暴 pFps
/// 瞬时 17 不误判); EMA(τ=2s)平滑; (#3074 风主令#15564: 150fps 达标线)
/// <95 持续 4s 锁存(90fps 级高特效场景覆盖渲染降分链; 原 30 只护 iGPU
/// 级); ≥140 持续 15s 且锁存满 60s 才解除(迟滞带 95↔140 防自激振荡);
/// 手动档位切换调 dx11SlowGpuAdaptReset() 重置重评估。主线程调用。
bool dx11SlowGpuAdapt();
void dx11SlowGpuAdaptReset();

/// (#3074) 严重慢档(EMA<30, iGPU 级): 动效级降档(粒子 30Hz)专用 — 95 级
/// 锁存只降渲染分辨率不动效(风主 #2354 否决"全部机器粒子动效减半")。
bool dx11SlowGpuAdaptSevere();

/// (#2281 C2) 弱 iGPU 建着色器对象错峰门。Intel Gen11(UHD620) 驱动内部编译器
/// (igc64.dll)对多线程近并发 Create*Shader 风暴随机 0xC0000005(同栈+0x7cdad0):
/// DXBC 磁盘缓存随安装旅行, 机器级驱动 JIT 缓存不旅行, 弱机首用即 JIT —
/// 启动 adopt+粒子 init/adopt+lua_pipeline 注入(gen2-6+forceInjectRebuild)
/// 并发建对象 → 驱动编译线程崩。包装 ID3D11Device: 仅 6 个建着色器对象方法
/// (Create[Vertex|Geometry|GeometryWithStream|Pixel|Compute]Shader 与
/// CreateInputLayout)过进程级门(串行 mutex + 自适应间隔: 上次创建耗时>10ms
/// =驱动 JIT 刚发生 → Sleep(min(上次耗时,80ms)) 再建, 供驱动内部线程排空;
/// 驱动缓存命中亚毫秒零间隔=稳态零开销), 其余方法全部原样转发。
/// 仅 !dx11HasNvidiaAdapter() 启用; NVIDIA 机器直通零变化(哲学同 #2217
/// dx11FlushParallelJit: 编译可并行, 驱动 JIT 必须串行错峰)。
/// 接管 raw 引用(包装器末次 Release 时释放)。仅 createDeviceLocked 调用。
ID3D11Device* dx11InstallPacedShaderGate(ID3D11Device* raw);

/// (#2281 C2) 错峰门诊断计数(线程安全): 过门建对象次数/累计错峰sleep毫秒/
/// 最近一次建对象耗时。debug-server 侧可暴露验证门在弱机真实生效。
void dx11ShaderCreateGateStats(int* gatedCreates, double* sleepMs,
                               double* lastCreateMs);

/// (#2281 leak-audit) D3D 资源创建累计计数(线程安全)。索引:
/// [0]buffer [1]tex1d [2]tex2d [3]tex3d [4]srv [5]uav [6]rtv [7]dsv
/// [8]query/predicate [9]state(blend/ds/rasterizer/sampler)
/// [10]shader(vs/ps/cs/hs/ds/gs) [11]inputLayout [12]classLinkage
/// 稳态(无切档/resize/热重载)下持续增长=存在每帧创建不释放的泄漏点
/// (弱 iGPU 上 D3D 对象=内核句柄+VA, 泄漏至 128TB VA 耗尽崩溃)。
void dx11DeviceCreateAudit(uint64_t out[13]);

/// (#2808) FCC_D3DTRACE 采样环形缓冲导出(仅非渲染线程调用; rpc线程IO):
/// 写文本到 path(格式: fcc.exe+0xRVA, 兼容 temp/parse_map.py 离线符号化)。
/// 返回写出条数, -1=文件打不开。采样本身在 dx11_context.cpp 内经
/// dx11TraceOn(env FCC_D3DTRACE=t/s) 门控, 渲染线程只抓RVA入环形
/// (零符号化/零IO — dbghelp死锁事故#13782教训)。
int dx11TraceDump(const wchar_t* path);

/// (#2220v3.1) 设备渲染探针: "设备能建"≠"渲染能完成"(VM 假适配器
/// CreateDevice S_OK 但 GPU 命令永不完成)。tiny RT Clear+staging 拷回+
/// Query 事件 3s 有界轮询+像素校验; 任一环超时/失败 → false(设备不可用)。
/// 资源创建失败时保守放行 true(不阻断真机)。安装器判定与 gen 暖机共用。
bool dx11ProbeDeviceRenderable(ID3D11Device* dev, ID3D11DeviceContext* ctx);

/// 用户是否在 Windows 图形设置(显示→显卡)为本 exe 显式指定了 GPU。
/// 注册表 HKCU\Software\Microsoft\DirectX\UserGpuPreferences：
///   "<exe路径>" = "SpecificAdapter=10DE&1E04&...;GpuPreference=1073741824;"
/// SpecificAdapter(指定特定卡,Win11新UI) 或 GpuPreference=1省电/2高性能(旧UI)
/// 为用户显式选择 — 该机制会把指定卡重排到 DXGI 枚举 index0 并成为
/// D3D11CreateDevice(nullptr) 的默认设备卡。结果进程内缓存。
bool dx11HasUserGpuPreference();

/// 当前 D3D11 设备所在适配器名（UTF-8；设备未建或取不到返回空串）
const char* dx11DeviceAdapterName();

/// 当前线程 GL 上下文的 GL_RENDERER 字符串（要求调用线程已 MakeCurrent；
/// 取不到返回 nullptr）。GL1.0 核心函数经 opengl32.dll 导出表解析。
const char* dx11CurrentGlRenderer();

/// 判定 GL 渲染器与 D3D 设备是否同一物理 GPU（GL_RENDERER 前缀匹配
/// DXGI 适配器名，如 "NVIDIA GeForce RTX 4090 D/PCIe/SSE2" vs
/// "NVIDIA GeForce RTX 4090 D"）。任一侧取不到时返回 true(不拦截)。
/// WGL_NV_DX_interop 要求两上下文同卡：跨卡时 wglDXOpenDeviceNV 可能
/// 成功但 Register/Lock 必失败(半失败态)，interop 探测前须用本函数拦截。
bool dx11GlSameAdapter(const char* glRenderer);

/// 渲染目标卡（pickDisplayAdapter+GPU preference 裁定结果）持有的
/// **真实活动显示器**桌面原点。GL 隐藏窗口创建在该坐标上时，窗口 DC
/// 绑定渲染卡 → GL 上下文与 D3D 设备同卡（interop 可用）。
/// 渲染卡无活动显示器（如双卡副卡空接）返回 false（调用方保持默认位置，
/// GL 落主显示器卡，interop 由调用方按 dx11GlSameAdapter 禁用）。
/// 注：图形设置的 GPU preference 会给指定卡注入 DXGI 虚拟输出，但 GDI
/// 层无对应活动显示器 — 本函数经 EnumDisplayDevices ACTIVE 校验排除之。
bool dx11RenderAdapterMonitorOrigin(LONG* x, LONG* y);

/// 初始化 D3D11 设备 + 合成交换链 + DirectComposition（透明窗口）
bool dx11Init(HWND hwnd, int w, int h);

/// 后台异步创建D3D11设备（不依赖窗口，可与窗口创建并行）
void dx11CreateDeviceAsync();

/// #2233五轮: main线程同步创建D3D11设备（启动最前置点专用）— 实测
/// main线程421~447ms vs 后台线程恒1400ms（线程身份根因，探针A/B铁证）。
/// 调用点须无窗口（无消息泵需求）；async已在跑时泵消息等待收敛。
/// (#2345) 后台线程实测已无惩罚(536ms≈529ms, 旧结论系旧驱动) — 默认
/// 走 Async, Sync 仅作 FCC_DEVCREATE_MODE=sync 诊断逃生门。
void dx11CreateDeviceSync();

/// 等待异步设备创建完成（内部已检查状态; 等待期间泵消息维持窗口响应）
void dx11WaitDevice();

/// #2343: 主设备创建是否进行中 — 无头路径(--gen-thumb)从未发起创建,
/// d3dCreateDone事件永不置位; 消费方据此跳过等待, 仅创建进行中才等。
bool dx11DeviceCreatePending();

/// #9640: 等D3D设备创建结束事件(成败均set; 粒子worker GL链调用, 保证
/// 进程内D3D先/GL后有序, 消除驱动内互踢)。超时照跑(如--gen-shader-cache无D3D)。
void dx11WaitD3dCreateDone(DWORD timeoutMs);

/// (#2345) 主D3D设备是否已就绪 — WARP首图先行据此判断NV设备状态
bool dx11DeviceCreated();

/// 窗口尺寸变化时重建交换链缓冲
void dx11Resize(int w, int h);

/// 设置DComp visual在窗口中的偏移位置(SwapChain≠窗口大小时定位)
void dx11SetVisualOffset(int x, int y);

/// 关闭释放所有资源
void dx11Shutdown();

/// 开始一帧：设置 RTV + viewport
void dx11BeginFrame();
/// (#3082) 开图期一次性重成本防同帧堆叠闸: 主循环每帧起点登记墙钟,
/// 子系统冷启动一次性工作 (PSO/驱动 JIT ~20-30ms、大上传) 查询本帧已耗时,
/// 超预算则顺延到下一帧 —— 风主硬指标"开图期任何帧 ≤50ms"结构性保障。
void dx11SetFrameWallStart(double t);
double dx11FrameElapsedMs();

/// (#3072②) 本帧是否走 #2316 直渲后备缓冲路径（dx11BeginFrame 更新，渲染线程内读）
bool dx11FrameDirectBackbuf();

/// 清屏（预乘 Alpha：颜色 * alpha）
void dx11Clear(float r, float g, float b, float a);

/// 合成一帧：sceneTex → 后备缓冲 (插件upscaler → 直拷)。
/// 直绘后备缓冲; WARP 模式绑回 sceneTex RTV。
/// (#2564) sceneTex=16F 跨格式禁 CopyResource → 统一出口 blit
/// (composite_exit_ps): LDR 恒等直出 / HDR ACES+P2020+PQ; HDR 时合成
/// ImGui 离屏 UI 层 (dx11UiFrameBegin 产出)。
void dx11CompositeScene();

/// (#2564) HDR 输出模式查询 (交换链 10bit PQ G2084/P2020)。
bool dx11HdrOut();

/// (#2564) ImGui 离屏 UI 帧开始: HDR 模式下绑定+清空 uiTex RTV 供
/// ImGui_ImplDX11_RenderDrawData 绘制 (LDR 返回 false=仍直绘后备缓冲)。
bool dx11UiFrameBegin();

/// (#2571) GPU 反色光标的落点 RT = present 真正上屏的目标:
/// 纯WARP-fast/UPLW→sceneTex(present 回读); HDR→uiTex(显示域, 反色 blend
/// 才有意义 — 调用点须在 dx11CompositeScene 之前, 出口 blit 随 UI 上屏);
/// directBB/正常合成→swapchain buffer0(composite 出口 blit 后直绘)。
/// 目标不可用(如 swapChain 缺失)返回 nullptr, 调用方跳过本帧。
ID3D11RenderTargetView* dx11CursorTargetRtv();

/// (#2564) staging Map 后 → BGRA8 字节换算 (格式感知: B8G8R8A8直拷 /
/// R16G16B16A16 half→255 / R10G10B10A2 PQ逆变换→sRGB)。debug_server
/// 快照族共用 (staging 须与 CopyResource 源同格式 — 按 src desc 建)。
bool dx11MapStagingToBgra(ID3D11Texture2D* staging,
                          D3D11_MAPPED_SUBRESOURCE& mapped,
                          uint8_t* buffer, int w, int h);

/// 呈现：Present (合成已在 dx11CompositeScene 完成; 无限制档按 EMA 间隔节流)
/// syncInterval: 0=不同步(立即), 1=等待一个垂直回扫(FLIP_DISCARD下真正VSync)
void dx11Present(int syncInterval = 0);

/// (#3363根修) 遮挡挂起自适应态: DWM 对被遮挡/最小化窗口跳过合成使
/// Present(sync=1) 挂死(<3fps 实锤)。挂起帧检测后本态维持 ~10s —
/// 主循环据此抬 30fps 节律地板(风主令: 动态画面 ≥30fps), 恢复可见自动退避
bool dx11PresentStalled();

/// 渲染门控: 垂直同步档=槽位探询(锁刷新率)/重载恒渲染; 自定义FPS上限档=
/// 恒渲染(节奏=主循环预睡); 无限制档=EMA间隔+退避(#2404)。contentChanged=
/// true=本帧有内容变化(交互/脏): 强制放行(最小间隔对齐FPS模式节奏),
/// 防 DWM 信号饿死互锁。
bool dx11RenderDue(bool contentChanged = false);

// (#2727) 距离下次渲染放行的剩余时间(秒; 0=已可放行) — 主循环非渲染迭代精确预睡依据,
// 替代旧版固定 1/900=1.1ms 空转睡(它把"渲染帧+空转帧"周期抬到2.7ms砍掉渲染率)
double dx11RenderDueRemainSec();

/// #2100 呈现暂停 (截图回读协调): paused=true 时呈现线程不再进入 Present —
/// 保证后备缓冲 Copy 不被 GPU 队列中等待 DWM 取帧的 flip 阻挡。
void dx11PresentSetPaused(bool paused);
/// 呈现线程空闲 (不在 Present 调用中且已暂停/无请求) — 回读前置条件
bool dx11PresentIdle();

/// 真实呈现帧率 (#9656三改: 只计 Present 成功帧, 0.5s 窗口 EMA)
double dx11GetPresentedFps();

/// 主循环渲染率 (#9656四改: 1s 窗口计数, 信息栏 FPS 数据源; #15140 计数点
/// 搬至主循环顶每迭代 — 含编辑器静止跳帧/看图休眠迭代, 口径=主循环吞吐)
double dx11GetLoopFps();

/// (#15140) 主循环迭代率统计喂入: 主循环顶每迭代调用(渲染帧与跳帧迭代都计),
/// 1s 窗口闭合写 loopFps + 100ms 采样入 fps 环形历史(#13767 语义保持)。
void dx11LoopIterationTick();

/// (#2354/#11089) 交互拖动/缩放/旋转标记 — 拖动开始: flip队列降深
/// SetMaximumFrameLatency(1) + 拖动首帧 Present 带 DXGI_PRESENT_RESTART
/// 清积压(仅 flip 合成链), 显示端立即吃当前帧(图片贴合光标无追赶);
/// 结束恢复 latencyCap()。UPLW 快速路径(纯VM)无队列, 内部忽略。
/// 主循环每帧喂 g_viewer.isDragging||zoomAnimating||rotAnimating。
void dx11SetInteractiveDrag(bool active);

/// (#2354) 快速路径回读弃帧累计(readbackFromStaging 栅栏超时计数) —
/// env dx11.readbackSkips 消费: 持续增长=GPU命令队列楔死(消息泵活着
/// 画面冻结的铁证)。截图回读同样计入(合法回读域的诊断)。
unsigned dx11GetReadbackSkips();

/// (#2316令3) 距最近一次帧计数的秒数 — >1s=渲染循环静止, 此时
/// presentedFps/loopFps 为残留值 (静止冻结 bug 的消费端判据)
double dx11GetLastFrameAge();

/// v39: 注册插件上采样/抗锯齿回调(#2100 DLSS插件) — Present 路径
/// sceneTex→backbuffer 优先于内置直拷; nullptr=注销回内置。渲染线程调用。
typedef bool (*FccUpscaleFn)(void* device, void* context,
                             void* srcTex, void* dstTex,
                             int sw, int sh, int dw, int dh, bool reset);
void dx11RegisterUpscaler(FccUpscaleFn fn);

/// 等待显示器垂直回扫（VSync，支持任意刷新率）
void dx11WaitForVBlank();

/// 当前输出刷新率(Hz, 整数)；失败返回 0
/// (供主循环 vsync 帧步进预睡估算帧周期; 结果缓存, 不每帧查询)
int dx11RefreshRateHz();

/// 回读像素（仅测试用：staging texture）
void dx11Readback(uint8_t* buffer, int w, int h);

/// (#2220) dx11Readback 新鲜度版 — 返回 true=本帧内容已拷入;
/// false=GPU栅栏超时/失败弃帧(buffer保留上次成功内容) — 快速路径据此
/// 置欠屏标志(见 dx11FastPresentOwed)。
bool dx11ReadbackFresh(uint8_t* buffer, int w, int h);

/// (#13708-2) 异步回读两阶段 (缩略图完全异步): 主线程 Begin=CopyResource
/// (µs级, 返回staging已AddRef); 主线程 TryFinish=非阻塞 Map(DO_NOT_WAIT):
/// GPU未完成返回false(下帧再试, 零等待), 完成则拷出+Release+true。
/// 调用方保证单飞(同一时间仅一个未完成作业)。
ID3D11Texture2D* dx11BeginReadbackAsync(int* outW, int* outH);
bool dx11TryFinishReadbackAsync(ID3D11Texture2D* stg, uint8_t* bgraOut,
                                int w, int h);

/// (#2354) 诊断: 最近一次回读 GetData 错误码(0=从未失败; 1=S_FALSE纯超时;
/// DX错误码=设备级异常) — env dx11.lastGetDataHr 消费
long dx11GetLastGetDataHr();

/// (#2354) 快速渲染模式终判 — 设备已建+配置已载后任意时刻可安全调用
/// (标志已置位或判据当下可算, 与dx11Init交换链分支同源)。kick门/粒子
/// init二次校验用 — 消除标志置位(设备创建早期/dx11Init)与消费方的时序竞态。
bool dx11FastRenderModeEffective();

/// (#2354) 诊断: 设备移除原因实时查询(0=无设备; S_OK=活;
/// 0x887A0005=DEVICE_REMOVED等) — env dx11.deviceRemovedReason 消费
unsigned dx11DeviceRemovedReasonLive();

/// (#2354) D3D11 debug层消息泵(--dx-debug 开启时有效; 主循环周期调用,
/// 内部0.5s限频) — 元凶API消息转发 dbgPrint
void dx11PumpDebugLayerLogs();

// ============================================================================
// (#2354/#2361) gpuDbg — GPU 段计时基建 (D3D11 timestamp query, 全异步非阻塞)
// 固定 8 槽 × ring4: 每帧首对 Begin/End 记 timestamp 对 (惰性开 DISJOINT
// 频率窗, 每帧一窗); 主循环每帧 gpuDbgPoll 收割最老 ring entry (GetData
// 非阻塞, S_FALSE=GPU未跑完下帧再试, 零阻塞零回读)。
// 一帧内同槽重复对忽略 (首对生效) — 槽语义=该段一帧总耗时, 多 pass 段
// 请在最外层包一对。无设备/CreateQuery失败 → 全 no-op (gpuDbgMs 恒 -1)。
// 仅主渲染线程调用 Begin/End (与被测段同线程); Poll 仅主循环。
// env 键 dx11.gpuMs.0~7 (ms, -1=无数据)。
// ============================================================================
#define GPU_DBG_SLOTS 14
#define GPU_DBG_RING  4

/// 槽表 (固定, env 键描述同源):
enum GpuDbgSlot {
    kGpuDbgParticleRender = 0,  // 粒子渲染 consume 段 (particle_*)
    kGpuDbgFxaa           = 1,  // FXAA pass
    kGpuDbgSbSolver       = 2,  // 柔体/布料 GPU 求解 (sbgpu::stepPhysics)
    kGpuDbgWaterSim       = 3,  // 水面波纹模拟 (particle_* 内)
    kGpuDbgSkyMicro       = 4,  // 天空合成 (光照 pass + ps_sky 微星 + 上采样)
    kGpuDbgAtmosComp      = 5,  // 海洋帧全段 (sim dispatch + render + 大气透视)
    kGpuDbgRplSim         = 6,  // (#2514) 水波2D模拟段 (drop flush + updateSim 子步循环)
    kGpuDbgRplRend        = 7,  // (#2514) 水波渲染段 (applyRender 扭曲 + captureDisp 缓存)
    // (#2727 帧率缓降诊断) 子段细分: sky_light/ps_sky 为 skcomp 内拆分,
    // hold/composite/imgui 为 part 段拆分
    kGpuDbgSkyLight       = 8,  // ps_light 场景光照 pass (图片bbox)
    kGpuDbgSkySky         = 9,  // ps_sky 天空合成 pass (含上采样)
    kGpuDbgHoldCap        = 10, // dx11HoldFrameCapture (hold 帧拷贝)
    kGpuDbgComposite      = 11, // dx11CompositeScene (sceneTex→后备缓冲)
    kGpuDbgImgui          = 12, // ImGui RenderDrawData
    kGpuDbgOcRend         = 13, // 海面渲染 pass (ocps 内拆分预留)
};

/// 注册槽用途名 (幂等; 首次打印一行日志 = 挂钩点活着自证)
void gpuDbgRegister(int slot, const char* name);

/// (#13767) 信息栏 FPS 历史拷贝: 时间序最旧→最新, 返回条数 (≤cap), 可选
/// 输出累计采样序号 (100ms/条, 4096 环形 ≈ 410s)
int dx11FpsHistCopy(float* out, int cap, uint64_t* seqOut = nullptr);

/// 段开始 — 在被测 GPU 命令段首调用 (主渲染线程)
void gpuDbgBegin(int slot);

/// 段结束 — 段尾调用; 与 Begin 之间入队的全部 GPU 命令计入耗时
void gpuDbgEnd(int slot);

/// 主循环每帧帧首调用: 关闭上一帧 DISJOINT 窗 + 收割最老已完成 entry
/// (非阻塞; 设备级错误/时钟跳变 entry 丢弃不死等)
void gpuDbgPoll();

/// 最近收割值 (ms; -1 = 无数据/基建禁用)
double gpuDbgMs(int slot);

/// RAII 段守卫 (早退/异常路径不漏 End)
#ifndef GPU_DBG_PPCAT
#define GPU_DBG_PPCAT(a, b) GPU_DBG_PPCAT2(a, b)
#define GPU_DBG_PPCAT2(a, b) a##b
#endif
struct GpuDbgScope {
    int slot;
    GpuDbgScope(int s) : slot(s) { gpuDbgBegin(slot); }
    ~GpuDbgScope() { gpuDbgEnd(slot); }
};
#define GPU_DBG_SCOPE(slot) \
    GpuDbgScope GPU_DBG_PPCAT(gpuDbgScope_, __LINE__)(slot)

/// (#2304) 录制"含UI"回读 — 读 UI 实际落在哪个 RT 就读哪个(实 GPU=后备缓冲,
/// WARP=sceneTex)。须在 ImGui RenderDrawData 之后、Present 之前调用;
/// w/h 须等于源纹理尺寸(=当前 FB 尺寸)。返回 true=本帧已拷入。
bool dx11ReadbackUI(uint8_t* buffer, int w, int h);

/// (#2220) 快速渲染路径(WARP/UPLW)"欠屏"标志 — 有已变化内容被限频跳过
/// 尚未真正上屏。主循环休眠判定必须包含它: 休眠则最终帧永不呈现=屏幕
/// 冻结在旧位图(右键菜单点击关闭后仍显示, 鼠标点到"幽灵菜单"上落到图片
/// 逻辑=鼠标事件混乱)。仅 fast 模式可能为 true。
bool dx11FastPresentOwed();

/// 序16: 注册本域唤醒源（欠屏禁止休眠）— 主循环进帧前调用一次。
void dx11RegisterWakeSources();

/// (#2663) 鼠标屏幕px → DX backbuffer px 统一换算: mousesample 平滑屏幕
/// 坐标 → ScreenToClient → DX 像素 → flipH 镜像(编辑器模式不镜像)。
/// 水波调用点(main_dx11)/云层轨迹交互(dx11_sky)共用同一实现, 防重复
/// 漂移 (#2663 风主令#12566: 鼠标轨迹获取复用已有代码)。
/// 返回 false = 尚无有效鼠标采样。
bool mouseScreenToDxPx(float& mx, float& my);

// 捕获当前离屏场景到staging buffer (不修改backbuffer, 不影响后续Present)
// 用于粒子碰撞: 在图片渲染后、粒子渲染前调用
void dx11CaptureBackground(uint8_t* buffer, int w, int h);

/// HLSL 着色器编译辅助（带磁盘缓存：exe旁 .cache\shader_cache）
bool dx11CompileShader(const char* src, const char* entry, const char* target,
                       ID3DBlob** outBlob);

/// 带编译flags版（#2164/#2171 粒子域编译flag裁定通道）:
///   flags=0 与 dx11CompileShader 完全同键（既有磁盘缓存命中保留）;
///   flags≠0 (如 D3DCOMPILE_SKIP_OPTIMIZATION=0x4) 混入缓存hash —
///   同源不同flag产出不同DXBC, 缓存互不串扰。
/// macros/nMacros (#2349): 编译期预定义宏(D3D_SHADER_MACRO), 参与缓存hash
///   （同源不同宏各自寻址）; 空指针/0 = 无宏（历史键不变）。
bool dx11CompileShaderEx(const char* src, const char* entry, const char* target,
                         UINT flags, ID3DBlob** outBlob,
                         const struct Dx11ShMacro* macros = nullptr,
                         size_t nMacros = 0);

/// (#2349) 编译期宏条目 — 自持有字符串(任务列表生命周期安全)
struct Dx11ShMacro {
    std::string name;
    std::string def;
};

/// 最近一次 dx11CompileShader 失败原因(线程安全; 成功清空) —
/// 热重载中心toast报告具体编译错误用。空串=无错/未编译。
const char* dx11LastShaderError();

/// (#2349) 并行编译任务条目 — 调用方串行收集源码快照(getSourceCopy 锁内
/// 拷贝)后, 由 dx11CompileShadersParallel 并行 D3DCompile。
struct Dx11ShTask {
    std::string src;
    const char* entry;
    const char* target;
    UINT flags = 0;
    std::vector<Dx11ShMacro> macros;   // (#2349) 可选编译期宏(cs_physics物种裁剪)
    /// (#2424) 编译身份标签(源文件相对路径或 embed:组/名 合成标签) —
    /// 并行 helper 每任务前设置线程标签, GENFILE 文件级上报用; 空=回落
    /// entry/target。std::string 自持 — 赋值侧 range-for 临时串/
    /// push_back 增长的 labelStore 均不可悬垂(#2424 R2 实证)。
    std::string label;
};

/// (#2349) 批量并行编译: 原子索引分发, 线程数=min(hardware_concurrency-1,8)
/// (含调用线程)。blobs 出参尺寸==tasks 尺寸: 成功项为 blob(所有权归调用方,
/// 用后 Release), 失败项 nullptr。返回是否全部成功(失败明细见
/// dx11LastShaderError + dbgPrint)。任意线程; 纯 D3DCompile 产 blob,
/// 零设备 Create* 调用(#2217/#2228铁律 — Create*归owner主线程adopt)。
bool dx11CompileShadersParallel(std::vector<Dx11ShTask>& tasks,
                                std::vector<ID3DBlob*>& blobs);

/// (#2424) 组预编译并行辅助 — 旧各 precompileShaders 组内串行循环改为:
/// 串行收集任务(label=源文件相对路径/embed标签)后本函数并行编译并释放
/// blob, 返回成功条数(与旧串行计数语义一致)。仅 D3DCompile+磁盘缓存,
/// 零设备调用 — gen/运行期预热同款铁律。
int dx11PrecompileTasksParallel(std::vector<Dx11ShTask>& tasks);

/// dx11CompileShader 进程累计统计(F#2173: 接替glShaderCache hit/miss/error
/// 计数, hotreload::status消费)。hits=磁盘缓存命中; misses=完整D3DCompile;
/// errors=失败(含源码缺失拦截)。
void dx11CompileStats(int* hits, int* misses, int* errors);

/// (#2661) optional 预编尝试失败的 err 回滚 — fullSet 增量条目(文件存在≠
/// 可编译入口, include库 X3501 等)失败不计"程序集真错误": gen 出口
/// errors>0 会误判 HLSL 真错误 → 安装中止(err=69 实测)。调用方在确认
/// 本次失败属"预编尝试"语义时回滚(计数≥0 钳制)。
void dx11CompileErrRetract();

/// 安装期 gen 暖机链(#2203): true = dx11CompileShaderEx 取到 blob(磁盘缓存命中
/// 或新编译)后按 target 前缀在设备上 Create{Vertex,Pixel,Compute}Shader+Release
/// — 驱动 DXBC→ISA JIT 在本进程收取(机器级驱动缓存落盘, 首跑零 JIT)。
/// 仅 gen 进程置位; 运行期恒 false = 行为零变化。需已有 device。
void dx11SetCompileWarmMode(bool on);

/// warm 模式统计: created=建过对象的条目数(=JIT 收取数), slow=单条>500ms,
/// ms=累计耗时。slowList()=慢条目明细(ASCII, 无条目返回空串)。
void dx11WarmStats(int* created, int* slow, double* ms);
const char* dx11WarmSlowList();

/// (#2219/#2424) gen 安装期编译通知钩子: dx11CompileShaderEx 每完成一条
/// (成功, 含磁盘缓存命中)调用 cb(total=进程累计完成条数, label=线程标签
/// (#2424, 空=回落 entry/target), entry/target=编译入口/目标, ms=本条耗时
/// (含磁盘装载+编译+落盘), hit=磁盘缓存命中)。仅 --gen-shader-cache 子进程
/// 注册(安装器轮询 GENPROG/GENFILE 行映射进度+记录耗时); 运行期恒
/// nullptr = 零行为变化。
void dx11SetCompileNotifyHook(void (*cb)(int totalCompiled,
                                         const char* label, const char* entry,
                                         const char* target, double ms,
                                         bool hit));
/// (#2424) 线程编译标签 — 直调 dx11CompileShader(Ex) 的批量编译方
/// (各 precompileShaders 组循环)在每条编译前设置当前源文件相对路径或
/// embed 合成标签, 钩子侧随 GENFILE 上报(安装 UI 显示正在处理的文件);
/// dx11CompileShadersParallel 自动按 task.label 设置。RAII 语义由调用方
/// 循环内逐条覆盖, 线程结束即失效。传 nullptr 清除。
void dx11SetCompileLabel(const char* label);

/// (#11678后续令) bg 并行编译 spawn 子线程入口自降优先级(BELOW_NORMAL) —
/// 满核 D3DCompile 争抢时防饿死交互主线程(弱机/VM 可感卡顿)。仅由批量
/// 编译 helper spawn 出的子线程调用(线程生命周期限本批任务, 无需恢复);
/// 参与编译的调用线程不调(其优先级语义归调用方, 可能是主线程)。
void dx11ApplyBgCompilePriority();

/// (#2595) 编译线程 spawn — 栈=8MB(对齐主线程/STACK:8388608; std::thread
/// 默认栈≈1MB, d3dcompiler 编 cs_phys_fish 深递归溢出=C00000FD 实测(gen
/// 预热池/热重载线程两崩案); §4.1 fish 仅主线程 bench 链通过)。仅 Windows。
/// fn/arg 走 _beginthreadex 约定: arg=堆分配 std::function<void()>*(trampoline
/// dx11CompileThunk 执行后 delete)。返回线程句柄(调用方 CloseHandle), NULL=失败。
HANDLE dx11SpawnCompileThread(unsigned (__stdcall *fn)(void*), void* arg);
/// trampoline(arg=std::function<void()>* 堆对象, 线程尾自释放) — 池内共用
unsigned __stdcall dx11CompileThunk(void* fnStdFunctionPtr);
/// detach 跑编译任务(=原 std::thread(fn).detach() 语义, 仅栈扩到8MB)
void dx11RunCompileThread(std::function<void()> fn);
/// (#2219) 当前编译进度累计值(dx11SetCompileNotifyHook 回调的 n 同源) —
/// gen 分支在编译段切换时读基线, 回调侧换算段内计数。
int dx11CompileProgressCount();

/// 安装期 gen 暖机链(#2203): 无窗口创建 D3D11 设备(与运行期同
/// pickDisplayAdapter 卡裁定), 仅 device+context, 无交换链/DComp。
/// 失败(无 GPU/驱动不可用)返回 false = 调用方跳暖机, 维持纯编译现状。
bool dx11GenCreateDevice();

/// 确保已加载 d3dcompiler（无需创建 D3D 设备即可预编译缓存）
bool dx11EnsureShaderCompiler();

/// #2228 主线程运行期禁同步编译闸 — 帧循环启动时调用(仅一次)。
/// 此后 dx11CompileShaderEx 检测到 主线程+缓存miss → 立即返回 false
/// (不等 ShBuild 锁不编译); 编译一律走后台 kick 路径, 主线程只做
/// 设备 Create(快/无锁)。启动期(帧循环未开)保持原同步行为。
void dx11MarkFrameLoopLive();

/// 设置缓存写入目录；nullptr/空串恢复默认（写入 exe旁 .cache\shader_cache）
void dx11SetShaderCacheWriteDir(const char* dir);

/// 返回 exe 旁默认 .cache\shader_cache 路径（用于安装时生成）
bool dx11GetBundledShaderCacheDir(char* out, size_t outSz);

/// (#11678) 磁盘缓存探测 — 与 dx11CompileShaderEx 严格同源键规则
/// (FNV-1a 源+entry+target+flags+宏) 只查不编不写(存在性检查)。
/// 供运行期"激活集过滤版 miss → 全量版命中"变体回退决策: 安装期 gen
/// 恒以空激活集预编全量版, 任意场景激活集的过滤版 miss 时回退全量版
/// → 安装后首跑/任意开图零现场编译(粒子域激活集变体组合不可枚举,
/// 全量版=任意过滤版的语义超集, 见 particle pickActiveVariant)。
/// 存在但损坏的条目: 真实编译出口装载时 hash 校验失败按 miss 重编,
/// 探测结果乐观无正确性风险。任意线程。
bool dx11ShaderCachePeek(const char* src, const char* entry, const char* target,
                         UINT flags, const struct Dx11ShMacro* macros = nullptr,
                         size_t nMacros = 0);

/// (#11678) gen 出口清单落盘 — 把本次进程全部落盘缓存条目文件名
/// ({hash}_{target}.bin, 每行一个) 原子写入 <显式写目录>\gen_keys.txt。
/// 安装器 GC 据此区分"旧版本陈旧键"(在上次清单且不在本次清单 → 可删)
/// 与"运行期编译的激活集变体键"(不在任何清单 → 永不误删; 旧版按 mtime
/// 整删会假杀, 重装后首跑又现场冷编译)。无显式写目录(非 gen)=no-op。
void dx11WriteCacheManifest();

/// #2235 gen 自校验 — 核对本次进程所有落盘过的缓存 .bin 仍存在。
/// 返回缺失数(0=完备)。gen 批处理出口调用: 缺失>0 = 中途被并发清目录/
/// 写失败(日志显示编完但文件缺失的半热缓存) → 不打终态行+退出码4,
/// 安装器/build.bat 据此增量重试(首跑不再冷编译全部扩展注入 shader)。
int dx11VerifyCacheFiles();

/// (#2260→#2349) 驱动 JIT 挂起收取 — warm 模式(gen 暖机进程)下编译产出的
/// blob 由 collectPendingJit 挂起登记(blob AddRef), gen 编译段结束后调用本
/// 函数**串行**收取(每条 Create*Shader+Release, #2217: 并发建对象曾实测 NV
/// 驱动机器级编译锁互踢卡死)。返回收取条数; 调用后清空挂起表; 非 warm
/// 模式为 no-op。
/// (#2349) ShBuild 目录锁协议已整体退役: D3DCompile 纯CPU并发安全
/// (d3dcompiler_47.dll 线程安全, #2260 gen 并行段长期实证) + 落盘=tmp线程/
/// 进程唯一化+MoveFileEx 原子替换(同hash=同内容, 后写者幂等) — 旧锁在运行期
/// 热重载多组并行时把一切编译强制串行化, 且等锁10s超时=失败→dirty保留→
/// 冷却重派→重试风暴(实测每15s一轮持续数小时), 危害远大于收益。
int dx11FlushParallelJit();

/// 上一帧保持：切换图/视频/布料 rebuild 时禁止透明漏桌面
/// 规则：从首图起任意时刻都必须有画面（无 hold 时用不透明黑底兜底）
bool dx11HoldFrameValid();
void dx11HoldFrameCapture(); // 从当前离屏RT抓取
void dx11HoldFrameBlit();    // 不透明铺满当前 RT
void dx11HoldFrameInvalidate();

/// hold pipeline 热重载 — 释放 hold VS/PS; #2228: 同时 kick 后台重建
/// (主线程不再 lazy 同步编译, 见下方 Dx11HoldBuild)
void dx11HoldPipelineReload();

// ============================================================================
// #2228 hold/flip 管线后台编译 — blob 模式(同 ocean #2180: bg 零设备调用,
// 设备 Create* 与主线程 Present 并发在 NVIDIA 驱动有崩溃路径);
// 主线程 ensure* 查询化: 有对象→继续, 无→kick 后台+本帧跳过该 blit。
// ============================================================================
struct Dx11HoldBuild {
    ID3DBlob* vsB = nullptr;    // hlsl/backend/hold_vs.hlsl
    ID3DBlob* psB = nullptr;    // hlsl/backend/hold_ps.hlsl
    ID3DBlob* flipB = nullptr;  // hlsl/backend/hold_vs_flip.hlsl
    ID3DBlob* exitB = nullptr;  // hlsl/backend/composite_exit_ps.hlsl (#2564 出口合成, 必需)
    void release();             // 释放全部 blob 并归零
};
bool dx11HoldTryBeginBgCompile();        // 组级原子闸(CAS)
void dx11HoldEndBgCompile();             // 主线程 adopt 后放闸
bool dx11HoldCompileBg(Dx11HoldBuild& b);  // 任意线程: 纯 D3DCompile 产 blob
void dx11HoldAdoptShaders(Dx11HoldBuild& b);  // 主线程: blob→设备对象+换装
void dx11HoldKickBgCompile();            // 首编/缺失后台派发(失败版本闸防重派)

/// 左右翻转 — 水平镜像翻转渲染完成的FB(而非图片本身)。
/// mirrorUC = 镜像轴归一化u(图像显示中心像素x / 窗口像素宽)。
/// 在图片+柔体渲染完成后、水波/摆动/粒子等后处理之前调用。
void dx11FlipFrameH(float mirrorUC);

// 资源热重载: render组拆分 — 后台编译(纯D3DCompile产blob, #2228起bg零
// 设备调用) + 主线程换装(blob→设备对象, 逐族原子替换, 与渲染线程无竞争)。
// (实现于 render_backend_dx11.cpp 的 namespace render 内, 与声明同域)
namespace render {
struct Dx11RenderShaderBuild {
    // ── 主管线 (image VS/PS + IL, 必成组: 失败整体保留旧) ──
    ID3DBlob* vsBlob = nullptr;   // adopt成功后所有权转移backend(mesh deform复用)
    ID3DBlob* psBlob = nullptr;   // adopt 建 PS 后释放
    // ── #2228 lazy 族 blobs (族内 blob 齐=该族换装; 缺=保留旧族;
    //    消除旧"adopt释放lazy族→主线程帧路径同步重编→撞ShBuild锁=卡死"链条) ──
    // overlay: 粒子/视频/插件纹理矩形合成(每帧, 无IL)
    ID3DBlob* ovVsB = nullptr;
    ID3DBlob* ovVsFlipB = nullptr;
    ID3DBlob* ovPsB = nullptr;
    // cursor: 照片编辑器反色光标
    ID3DBlob* curVsB = nullptr;
    ID3DBlob* curPsB = nullptr;
    // brush: 画笔
    ID3DBlob* brVsB = nullptr;
    ID3DBlob* brPsB = nullptr;
    // adjust/blur/resize: 调光调色/模糊/GPU重采样(#2531画布缩放)
    ID3DBlob* adjVsB = nullptr;
    ID3DBlob* adjPsB = nullptr;
    ID3DBlob* blurB = nullptr;
    ID3DBlob* resizeB = nullptr;
    // beauty: 美颜
    ID3DBlob* beSmoothB = nullptr;
    ID3DBlob* beAdjustB = nullptr;
    // warp: (#2735任务4) 线框像素变形(复用brush VS/IL)
    ID3DBlob* warpPsB = nullptr;
    ID3DBlob* premulPsB = nullptr;   // (#2735) 快照预乘化pass(复用brush VS/IL)
    void release();                      // 释放全部 blob 并归零(失败/放弃路径)
};
/// 任意线程: 纯 D3DCompile 产全族 blob (源码经 getSourceCopy 锁内拷贝);
/// 主管线失败返回 false; lazy 族失败仅缺该族 blob(adopt 保留旧族)。
bool dx11CompileRenderShadersBg(Dx11RenderShaderBuild& b);
/// 主线程: blob→设备对象+逐族原子换装(配套VB/IL/blend幂等补建); b 自清。
void dx11AdoptRenderShaders(Dx11RenderShaderBuild& b);
/// #2228 组级原子闸(防 watcher 连续派发重叠编译) + 首编/缺失后台派发。
bool dx11RenderTryBeginBgCompile();
void dx11RenderEndBgCompile();
void dx11KickRenderShadersBg();
}  // namespace render

// === 全屏粒子全穿透overlay (DComp合成交换链, GPU呈现零CPU拉伸) ===
// hwnd=全穿透overlay窗口(platform_win32创建); 幂等; 主窗尺寸变化由调用方
// 先调 dx11FsOverlayRelease()。失败返回false (调用方永久停用overlay)。
bool dx11FsOverlayEnsure(HWND hwnd, int w, int h);
/// 呈现一帧: 透明清屏+全屏draw纹理+Present(0) — 主线程consume调用
void dx11FsOverlayPresent(uint32_t texId, int w, int h);
/// 呈现一帧全透明并标记交换链为空(幂等早退) — 停用/
/// 隐藏overlay前调用。SW_HIDE不清除DComp visual的最后呈现帧, 重新
/// SW_SHOWNA时DWM会先合成旧帧(切换全屏时闪现旧粒子);
/// 隐藏前把交换链内容替换为全透明帧, 重显瞬间零残留(新Present到达前无旧画面)
void dx11FsOverlayClearPresent();
/// 释放overlay交换链/RTV/DComp target (窗口销毁/程序退出/主窗尺寸变化)
void dx11FsOverlayRelease();

