#pragma once
// ============================================================================
// dx11_sky.h — 动态天空/体积云 DX11 后处理 pass
//
// 在 image+softbody 画完后、水波之前执行:
//   pass A (低分辨率): 体积云 raymarch → cloudRT (RGBA16F: L + alpha)
//   pass B (全分辨率): 大气/日月/星空/云合成 → 天空线框 mask 内替换写回 RT
// 与海洋/水波共享天气状态 (weather::params/state)。
// ============================================================================

#include <d3dcommon.h>  // ID3DBlob (SDK 里是 ID3D10Blob 的 typedef, 不可前向声明)
#include <string>       // #2762 skyAstroHitTest

struct ID3D11VertexShader;
struct ID3D11PixelShader;
struct ID3D11ShaderResourceView;
struct ID3D11SamplerState;   // #2669 noise3DSampler返回(前向声明, 与上同式)

namespace dx11sky {

// #2663 轨迹交互场 (海洋云影同步消费; null=未就绪)
ID3D11ShaderResourceView* cloudTrailSrv();
// #2663 轨迹交互对云 march 生效标志 (含关闭后排空窗)
float cloudTrailOn();
float cloudTrailRodDev();   // #2851 族别竖向发育量 (与 shader skTrailDev 同式;
                            // 海洋云影 CB r21.w 诊断同步)
// #2730 取证: 场RT/shader就绪态与激活标志分离 (sky RPC cloud_trail_info 消费)
float cloudTrailRtOk();
float cloudTrailPsOk();
// #2663 3D轨迹注入 (任意线程安全): 世界空间轨迹点写入云轨迹场 — 与鼠标
// 轨迹同一原理, 供 3D 粒子 (如飞行器) 飞过云层生成喷气航迹云带 /
// 驱散条带空洞 (#12551; #12559: 泛 3D 轨迹支持, 非鸟类专属)。
//   radiusM = 种子线半径 (米; 细线 ~60m≈1.5texel@2048²场) **且** =带半径目标 —
//     场波前输运在成形窗(1s)内连续推进到该半径, 出窗停止扩散 (#2663十二轮);
//   strength = 带符号沉积量 (正=云带生成 / 负=空洞驱散; "喷涂 per 距离"尺度 ≈
//     |目标幅|·间距/(2·radiusM), 参照 dx11_sky.cpp 鼠标路径) — 场端按滑条|v|
//     钳幅 (滑条激活时; 驱散侧全额饱和=完全穿透), 滑条关仅3D注入时上限=1。
//   每帧调用; 场内经风平流/波前输运/双τ衰减/湍流消散统一演化; ring 16 满丢弃。
void trailSplatInject(float wx, float wz, float radiusM, float strength);

// ── #2730 E2E 笔迹注入 (debug-server sky RPC; 不动真实键鼠) ──
// cloudTrailPathPoint: 图片 UV 笔迹点覆盖 frames 帧 (脚本化划动, 同消费链);
// cloudTrailMouseOverride: DX backbuffer px 覆盖鼠标采样 frames 帧;
// cloudTrailStampCount: 上一帧实际沉积 stamp 数 (验收取证)。frames<=0 = 取消。
void cloudTrailPathPoint(float imgU, float imgV, int frames);
void cloudTrailMouseOverride(float dxPx, float dyPx, int frames);
int cloudTrailStampCount();
// #2765 场回读统计 json (诊断; 主线程): k/带面积/R幅/生成年龄 — 消散行为取证
std::string cloudTrailFieldStats();

// #2669 烟雾3D体积云: 云噪声3D资产共享桥接 ──
// 128³ Perlin-Worley + mip链(lazy后台烘焙; 未就绪=null → march端均匀降级)
ID3D11ShaderResourceView* noise3DSrvLazy();
ID3D11SamplerState* noise3DSampler();   // linear+wrap 3D采样器(烘焙就绪恒有)

// ── #2762 天体交互 (帧快照命中测试; 鼠标=DX backbuffer px) ──
// 悬停太阳/月亮盘命中 (滚轮缩放盘径消费): 0=无 1=太阳 2=月亮;
// diskPxOut=命中天体当前盘半径屏幕 px
int skyBodyHitTest(float mx, float my, float* diskPxOut);
// #2793 悬停命名亮星/行星命中 (即时 hover 信息消费): true + textOut=本地化
// "星名 · 星座" (i18n 标准接口, 未支持语言回退英文);
// conOut=命中星座 idx+1 (1..88; 行星/无=0) — 星等加倍+连线联动。
// 激活半径 = max(3px, 渲染光晕半径); 仅实际渲染亮度>20% 时命中。
bool skyAstroHitTest(float mx, float my, std::string& textOut, int* conOut = nullptr);
// #2793 悬停状态注入 (input_handler 每帧; conIdx1=0 无/1..88 星座idx+1;
// mx,my=鼠标屏幕px — overlay 文本锚点)
void setAstroHover(int conIdx1, const char* text, float mx, float my);
// #2793 悬停星座连线+信息标签 (ImGui 前景层; renderer 渲染段每帧调用)
void drawAstroOverlay();
// #2793 全星座显示模式 (Alt+C 切换/键鼠可绑; env weather.constellationShowAll):
// 所有星座连线+名称标签+行星名+星座星σ×2 (GPU hoverCon=999)
void setConstellShowAll(bool on);
bool getConstellShowAll();

// #2663六轮 云轨迹交互显示 (#12567×3): ImGui 前景层画消费侧种子线轨迹
// (青线2s渐隐+白点) 与最新stamp半径 (黄圈, 云带应从黄圈处平滑渐宽),
// 与生成的云带同源同屏验证。每帧前景绘制点调用; env weather.cloudTrailDebug。
void drawTrailDebugOverlay();

// ---- 资源热重载: 后台编译 + 主线程换装 (#10138 主线程帧路径永不做
// D3DCompile; 编译/报错期间旧 shader 继续渲染 = 画面与UI不卡) ----
// (#2349) blob 模式(同 ocean #2180): bg 纯 D3DCompile 产 blob, 零设备
// Create* 调用(#2217/#2228铁律 — 旧 bg Create* 与主线程 Present 并发
// 在 NVIDIA 驱动有崩溃路径); Create* 归主线程 adoptShaders。
struct ShaderBuild {
    ID3DBlob* vs = nullptr;
    ID3DBlob* psClouds = nullptr;
    ID3DBlob* psSky = nullptr;
    ID3DBlob* psLight = nullptr;  // (#2341) 全屏场景光照PS(ps_light.hlsl,
                                   // 可选: 失败保留旧, frame判空跳过=昼间语义)
    ID3DBlob* psMean = nullptr;   // #2228 场景均值PS(内联源,可选:
                                   // 失败保留旧, computeSceneMean跳过)
    ID3DBlob* psMeanAvg = nullptr;  // (#2316) 16×16→1×1均值GPU归约PS
                                     // (ps_mean_avg.hlsl, 可选: 失败回退CB默认)
    ID3DBlob* psSkyUp = nullptr;  // (#2316令1方案①) 低RT合成上采样
                                   // blit PS(内联源,可选: 失败中低档
                                   // 全分辨率路径不回归)
    ID3DBlob* psTrail = nullptr;  // #2663 云轨迹场更新PS(文件源,可选:
                                       // 失败保留旧, 交互停用)
    // (#3959) 每帧常量 texel 前移 VS: ps_sky 的 cloudLightTex×4 /
    // ps_light 的 cloudTex/cloudPrevTex 遮挡×2+2 — PS 每像素重复采样改
    // VS 每顶点(全屏 quad 4 顶点)一次, noperspective 插值=原常量, 逐位等价。
    // 可选族: 编译失败留空 → 对应 PS 走原每像素采样路径(零回归)。
    ID3DBlob* vsSkyLit = nullptr;
    ID3DBlob* vsLightLit = nullptr;
    // (#3959) 同源 LIT_VS 宏变体 PS (读 VS 插值, 零常量采样); 与上方 VS 配对
    ID3DBlob* psSkyLit = nullptr;
    ID3DBlob* psLightLit = nullptr;
    void release();
};
/// 任意线程: 收集全族源码快照后**并行编译**产 blob(#2349; 源码经
/// getSourceCopy 锁内拷贝); 主三件套(vs/ps_clouds/ps_sky)失败返回 false。
bool compileShadersBg(ShaderBuild& b);
/// 主线程: 换装 (blob→Create*Shader+全成功才替换+建 CB/sampler;
/// 失败/不完整自清保留旧)。
void adoptShaders(ShaderBuild& b);
/// 后台编译原子闸。
bool tryBeginBgCompile();
void endBgCompile();
/// 首编后台派发 (无可用 shader 时; triedGen 失败闸防每帧重派)。
void kickBgCompile();

/// 仅预编译 HLSL → 磁盘 shader cache (无需 D3D 设备)。返回成功数 (3)。
int precompileShaders();

/// 首帧 Present 前预热 (shader/RT 预建, 避免出图后卡顿)
void warmUpForFirstFrame();

/// (#3088) 云噪声烘焙后台派发 (CAS 幂等闸; CPU段设备无关, 上传重投等设备)。
void kickBakeNoise();
/// (#3088) 天空早期资产派发: 烘焙 + shader 首编, 不碰设备 → 可在 DX11
/// 初始化之前的窗口段调用, 与 WARP 先行图/解码并行 (天空就绪提前 ~1.5s)。
void kickEarlyAssets();

/// 当前帧是否应跑: 天气开 + 天空mask激活 + 特效未禁用
bool shouldRun();

// 云穹顶显示快照，5 个 float4 与流星 PS 一致。
struct MeteorSky {
    float horizon, fov, aspect, blend;
    float windX, windZ, mid, gate;
    float age, prevAge, base, clip;
    float prevX, prevZ, active, reserved;
    float bounds[4];
};
MeteorSky meteorSky();
void bindMeteorClouds(bool bind);

/// 每帧渲染 (主循环在 mask sync 后、水波前调用)
void frame();

/// 演化相位 (CPU积分, 秒级; 供 ps_ocean 云影同步 #2100)
float morphPhase();
// (#2865) 云影同源参数包: show 纹理实际烘焙所用的冻结云形参数/演化相位/时基 +
// 平流标度单一常量。海洋云影 (dx11_ocean) 必须与天空可见云同一参数域与同一标度
// (旧 ocean 直读实时滑条且风速 ×10 = 影子与云漂速差 16 倍、拖滑条时影子先变)。
struct CloudShowParams {
    float altitude, thickness, coverage, density, detailAmp, evolve;
    float morph;      // show 冻结演化相位 (#2908: 3D噪声 z 轴时间坐标)
    float morphEff;   // (#2908) prev/show 冻结相位按 crossfade 揭示进度插值 —
                      // 云影消费 (与天空云同节奏连续推进, 见 cloudShowParams)
    double t;         // show 冻结时基 (st.timeSec)
    float advectK;    // 云介质平流标度 (与 sky march / 场平流同值)
};
CloudShowParams cloudShowParams();
// (#2865) 云 dome/trail 状态诊断 (sky RPC cloud_diag, 只读): 验收取证用 —
// 合成门控/裁剪开关/裁剪盒/场域/块位图/live脏标记/crossfade 分母等。
// (#3139) 坐标链取证扩展: advection 回查连续性数值分析用 — 域时刻/烘焙域
// 风/回查风/轮换时刻/blend 进度, 采样序列后可验证「云显示位置 = 域坐标 +
// wind·now」逐帧连续性 (轮换帧回查偏移跳变量 = 回退量直接读出)。
struct CloudDiag {
    float cloudOn, clipOn;
    float box[4];                    // trailBox (x>z=禁用)
    float aabbMin[2], aabbMax[2];    // 场 AABB (含平移后的剔除域另计)
    int domeBlock;                   // 周期块进度 0..64
    int blocksThisFrame;             // 本帧 march 块总数 (周期 + show 即时)
    int dirtyPop, donePop;           // 命中块位图 / (#2873) show live 光照待刷块数
    bool showEmpty, prevEmpty, liveDirty, domeFull, domeReady;
    float ageShow, agePrev;
    double cycleDur, blendDur;       // 周期实测 / (#2908) 揭示时长=周期 (块进度驱动)
    float trailEnergy;
    // (#3139) 坐标链 (风偏移单位 = ·kCloudAdvectK, 与回查 CB 同口径)
    double timeSec;                  // 动画钟 now
    double showT, prevT, swapT;      // show/prev 域冻结时刻 / 最近轮换时刻
    float blend;                     // crossfade 进度 0..1 (合成端消费值)
    float showWind[2], prevWind[2];  // show/prev 烘焙域风·k (=各自回查风)
    float realWind[2];               // 实时风·k (风滑条当前值)
    float showAltMid;                // cloudAltM (回查板中基准, m)
    float sunDirD[3];                // (#3139十轮b) 光影层探针: 太阳方向 (云影回查方向)
    // (#3139) 预算/节奏仪表化: 判定块率塌缩与 gate 行为的数据口径
    float blkCalMs;                  // 自标定块价 (ms, 0=未标定)
    int marchBudget;                 // 本帧折算块预算
    int blocksPerFrame;              // 本帧计划周期块数
    float cycTgt;                    // 名义周期目标 (s)
    int swapBlock;                   // 最近轮换时的 s_domeBlock (应=64)
    int gateHold;                    // 最近轮换被 blend gate 扣住的帧数
    // (#3139) 拉伸/回退数值检测: 平板几何视在角速度 ω(θ)=|wind|·sin²θ/altBase
    // (deg/s, θ=5/15/30/45/60/85°) — 跨仰角差动剪切=拉斜的直接量化；锚点误差
    // = (age+captureT)−timeSec (代数相消应≈0, 非0=回退跳变源)；dzEst=周期形态差
    float omega[6];
    float shearRatio;                // ω(85°)/ω(5°) 剪切比
    double anchorErrShow, anchorErrPrev;
    float evolve, dzEst;             // 演化速率 / 本周期 Δz 估计
};
CloudDiag cloudDiag();
// (#3139九轮b 风主令#15918) 云层渲染坐标探针: staging 读回 dome show 探针
// 域 + CPU 复刻 ps_sky 决策链 (cduv/采样内容, #3193 锚=常量中面) — 返回
// JSON 字符串 (RPC cloud_probe 消费; 渲染坐标序列分析, 禁像素差分)。
const char* cloudProbeJson();

void shutdown();

} // namespace dx11sky

