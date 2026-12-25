#pragma once
// ============================================================================
// DX11 图片区域水波 — jquery.ripples 后处理 (MIT 算法)
// https://github.com/sirxemic/jquery.ripples
//
// 在 image+softbody 画完后、粒子 overlay 之前:
//   resolve RT → 扭曲替换写回 RTV (不透明替换, 不是 alpha blend 盖层)
// ============================================================================

#include "fx_curve_mask.h"

struct ID3D11VertexShader;
struct ID3D11PixelShader;
#include <d3dcommon.h>  // ID3DBlob (SDK 里是 ID3D10Blob 的 typedef, 不可前向声明)

namespace dx11ripples {

// ---- 资源热重载: 后台编译 + 主线程换装 (#10138 主线程帧路径永不做
// D3DCompile; 编译/报错期间旧 shader 继续渲染 = 画面与UI不卡) ----
// (#2349) blob 模式(同 ocean #2180): bg 纯 D3DCompile 产 blob, 零设备
// Create* 调用(#2217/#2228铁律); Create* 归主线程 adoptShaders。
struct ShaderBuild {
    ID3DBlob* vs = nullptr;
    ID3DBlob* psDrop = nullptr;
    ID3DBlob* psUpdate = nullptr;
    ID3DBlob* psRender = nullptr;
    ID3DBlob* psCopy = nullptr;
    ID3DBlob* psWind = nullptr;   // #2419 风微波烘焙 pass
    // #2514 低特效专用 blob: ①ps_drop_batch 批注入合并 (单quad+32槽SDF判定,
    // 与逐drop路径字节等效; 雨场景3落点/帧→1 pass) ②vs_ring 环形波带 VS
    // (SV_VertexID 程序化 48段环带strip+退化桥, PS 复用 ps_update — 光栅器
    // 只对每波环带内像素产生 PS = "环形=像素更新范围本身"的光栅级实现)
    ID3DBlob* psDropBatch = nullptr;
    ID3DBlob* vsRing = nullptr;
    ID3DBlob* psRingAnalytic = nullptr;  // #2514 解析波形合成PS(细圈架构, 可选加速)
    // #3016 粒子触水事件 GPU 展开 CS (免 GPU→CPU 回读链; 缺失=事件不注入)
    ID3DBlob* csDropEvents = nullptr;
    ID3DBlob* psShift = nullptr;     // 世界盒平流 rebase 平移
    void release();
};
/// 任意线程: 收集源码快照后**并行编译**产 blob(#2349; 源码经 getSourceCopy
/// 锁内拷贝); 失败返回 false。
bool compileShadersBg(ShaderBuild& b);
/// 主线程: 换装 (blob→Create*Shader, 全成功才替换+建 CB/sampler;
/// 失败/不完整自清保留旧)。
void adoptShaders(ShaderBuild& b);
/// 后台编译原子闸。
bool tryBeginBgCompile();
void endBgCompile();
/// 首编后台派发 (无可用 shader 时; triedGen 失败闸防每帧重派)。
void kickBgCompile();

struct Params {
    // jquery.ripples: 高度场=图片 UV; drop/render 同一图片空间
    // moveStrength=0.01, clickStrength=0.14, dropRadius=20, perturbance=0.03 @ 60Hz
    // damp=0.995 (速度衰减)
    float dropRadiusPx = 20.0f;
    float perturbance = 0.03f;
    float strengthScale = 1.0f;
    float damp = 0.995f;
    // 0=俯视圆波; 1=全图透视: 波纹压扁为宽8×高1 (不限制区域/高度; 落点随高度减小)
    float perspective = 1.0f;
    float waveSpeed = 1.0f;
    int resolution = 256;
    // 光照参数 (影响高光亮度): 从 ParticleUI/ParticleSystem 传入
    float lightRoll = 80.0f;       // 光源水平方位角 (度)
    float lightPitch = 80.0f;      // 光源俯仰角 (度)
    float lightStr = 1.0f;         // 光照强度: 0=无高光, 1=默认, 2=强
    float ambientCoef = 1.0f;      // 环境光系数: 0~2
    float ambientLum = 0.5f;       // 全图平均亮度 (envAmbient RGB 的灰度值): 0~1
    // 风生微波 (渲染层): 环境 风力/风向/湍流 + 微风/声浪 叠加 → 定向毛细波
    float windDirX = 0.0f;         // 合成风向单位向量 X (图片UV空间: +u=右)
    float windDirY = 0.0f;         // 合成风向单位向量 Y (图片UV空间: +v=下)
    float windAmp = 0.0f;          // 微波斜率幅值 0~0.07 (0=无风无微波)
    float windTurb = 0.0f;         // 湍流调幅 0~2 (微波区域空间不均匀)
    float gustAmp = 0.0f;          // 阵风增强 0~1.5 (声浪→波幅增强+相位加速)
    // #10112: 水面线框边缘融合 0~1 (调用方从 weather.edgeFadeWater 同步;
    // 水波模式边缘AA/融合与海洋pass同语义, 见 ps_render.hlsl)
    float edgeFade = 1.0f;
};

/// 仅预编译水波 HLSL → 磁盘 shader cache（无需 D3D 设备）。返回成功数。
int precompileShaders();

/// 首帧 Present 前预热: 确保 shader/高度场已创建, 避免出图后首帧编译/建纹理卡顿
void warmUpForFirstFrame();

/// 当前帧是否应跑水波高度场 (「水波」或雨丝/冰雹冲击)
bool shouldRun();

/// 每帧: 鼠标窗口像素(原点左上) + 是否在客户区/按下
void frame(float mouseX, float mouseY, bool inside, bool buttonDown, const Params& p);

/// 排队随机落点 (下一帧 frame() 写入高度场)
/// maskSlot: 采样/过滤用的曲线 mask; 默认水面
/// avoidObstacle: 无天空时避开障碍 mask (布料/静物/人脸/挂饰)
void injectRandomDrops(int count, float radiusPx, float strength,
                       fxcurvemask::Slot maskSlot = fxcurvemask::Slot::Ripple,
                       bool avoidObstacle = false);

/// 同上, 但把实际入队的落点UV写回 (供水花冠粒子与波纹同位生成;
/// 海洋模式40%跳稀后只返回真实落点)。outU/outV可空, outCap=数组容量。
int injectRandomDropsUV(int count, float radiusPx, float strength,
                        fxcurvemask::Slot maskSlot, bool avoidObstacle,
                        float* outU, float* outV, int outCap);

/// 在指定 UV 坐标注入一个精确落点 (声场模式用)
/// u,v: 图片UV坐标 (0~1)
/// radiusPx: 落点半径(像素), strength: 落点强度
/// skipPerspFade=false 启用透视衰减 / sound=false 走环境波("bass")准入 —
/// #2530: 粒子触水轻物事件用(雨滴同级), 声场默认 true/true
void injectDropAt(float u, float v, float radiusPx, float strength,
                  bool skipPerspFade = true, bool sound = true);

// ── #3016 器物/3D模型浮力 → 水面交互波 纯GPU注入 ─────────────────────────
// 旧链: cs_physics 写 waterEvents(1296B) → staging Copy+Query+Map 回读 →
// CPU 队列/mutex → main drain(kind策略/半径换算) → injectDropAt 逐落点全幅
// pass(海洋档每落点一次 RG32F 全屏 draw)。新链: 本模块直接绑粒子 waterEvents
// SRV, frame() 内 cs_drop_events(64线程)展开成批落点槽 + CPU 落点合并进
// ps_drop_batch 单次全幅 draw — CPU 零回读、逐事件零工作、注入 pass 数恒定1。
struct WaterEvtPolicy {
    float dropRadiusPx = 8.0f;   // rp.dropRadiusPx (叶族/器物兜底半径)
    float strengthScale = 1.0f;  // rp.strengthScale (水面线框 vfxC 涟漪强度)
    float perspective = 1.0f;    // rp.perspective (hCoef 高度衰减)
    bool oceanOn = false;        // weather.oceanEnabled (地平线以上拒绝)
    bool oceanWorld = false;     // 海洋3D真渲染消费 (世界半径换算+×3+adv补偿)
    float fovV = 0.0f;           // 海洋相机俯仰 FOV rad
    float horizonV = 0.0f;       // 海洋几何地平线 (图片v, 与渲染同源)
    float camH = 10.0f;          // 相机离水面高 m
};
/// 每帧在 frame() 之前调用; eventsSrv=粒子 waterEvents SRV (nullptr=无事件)。
void setParticleWaterEvents(void* eventsSrv, const WaterEvtPolicy& policy);

/// 带风向延迟的排队落点: 从风入口到风出口依次触发 (最多 maxDelaySec)
/// windDirU/windDirV: 风向在UV空间的单位向量 (右=+u, 下=+v)
void injectDelayedDrops(int count, float radiusPx, float strength,
                        float windDirU, float windDirV, float maxDelaySec,
                        fxcurvemask::Slot maskSlot = fxcurvemask::Slot::Ripple);

/// 软重置: 临时强制 damp 衰减以快速消散高度场（用于切歌等场景）
/// \param durationSec  持续时间（秒），超时后自动恢复
/// \param decayVfxD  衰减速度（vfxD 空间: 0=不衰减, 0.6=标准0.995, 1.5=最大0.92）
void requestSoftReset(float durationSec, float decayVfxD);

/// 立即清除水波高度场与待处理落点(用于进入图片编辑模式等场景):
/// 清零双高度场 RTV + 清空 pendingDrops + 取消进行中的软重置,
/// 使退出编辑模式时不残留波纹。需在 DX context 可用时调用(渲染循环内)。
void clearHeightField();

/// 高度场 SRV (海洋 pass 交互波采样用; 未建返回 nullptr)
ID3D11ShaderResourceView* heightFieldSrv();
/// 高度场分辨率 (未建返回 0)
int heightFieldRes();

/// #10288 涟漪HF累计平流偏移 (HF UV, [0,1)): 内容不动, 消费端 -offset 采样,
/// 注入端 +offset 回写 = 零扩散刚体平移 (ocean CB r24.zw / ps_render advUV)
void getAdvUV(float out[2]);

/// 海洋3D: 高度场是否为世界 XZ 盒 (HPWater 流体盒)
bool worldSpaceActive();
/// 触水批到达或仍在传播，节能档也需刷新水面。
bool particleWavesActive();
/// 世界盒中心 xz / 边长 m (非世界模式 size=0)
void getWorldBox(float centerXZ[2], float sizeXZ[2]);
/// 世界盒平流累计偏移 m (消费端 xz-adv 采样)
void getWorldAdv(float out[2]);

/// 渲染抑制 (海洋水体模式): true=仅保留仿真(落点/传播), 扭曲渲染由
/// dx11ocean 接管水面; 跳帧缓存/场景捕获一并停用 (无渲染无需)。
void setRenderSuppressed(bool suppressed);

/// #2527 注入链路统计 (永久诊断: 实际触发的水波数量)
struct RippleStats {
    // 累计计数 (进程生命周期)
    long tryTotal;      // dropSegAtImageUV 进入总数
    long passTotal;     // 通过门控 (含海洋分支换算)
    long envFullTotal;  // 低档环境池48满拒
    long poolFullTotal; // 低档总池60满拒
    long oceanRejTotal; // 海洋分支地平线带拒
    long injQTotal;     // injectRandomDrops 入队
    long maskDropTotal; // 消费段mask复核丢弃
    // 自上次调用以来的窗口计数+速率 (两次调用差分=实时速率)
    double windowSec;
    float tryPerSec, passPerSec, injQPerSec;
    // 当前池状态 (低特效门控)
    int poolN, envN, interactN, pendN;
    int lowMode;        // s_lowMode
    int res;            // HF分辨率
    int renderSuppressed; // 2D渲染抑制 (海洋接管)
};
RippleStats getRippleStats();
bool renderSuppressed();

/// (#2532) 非交互波(环境+声场)池占用 — VM环境波直供并发门;
/// 与 getRippleStats().pool.envN 同源但不复位窗口计数(可每帧调用)
int envPoolCount();

void shutdown();

} // namespace dx11ripples

// ============================================================================
// GL 鱼群折射桥 — 鱼群折射直采 GL 自有水波模拟器 (零CPU高度场回读,
// 无 D3D高度场→CPU→GL 上传链路, 避免水波+鱼群共存时帧率下降)。
// 本模块仅转发: (1) 落点事件流 (dropSegAtImageUV 钩子 → GL队列)
//              (2) 风生微波参数 (frame() 参数缓存, main_dx11 每帧拉取传GL)
// ============================================================================
namespace dx11ripples {

/// GL折射落点转发回调 (iu/iv: 图片UV, v=0顶; 线段端点; radiusPx/strength: 透视衰减后值)
using GlDropForwardFn = void (*)(float iu0, float iv0, float iu1, float iv1,
                                 float radiusPx, float strength);

/// 注册 GL 落点转发钩子 (main_dx11 初始化时调用一次; fn=nullptr 关闭)
void setGlDropForward(GlDropForwardFn fn);

/// 最近一帧的风生微波/折射参数 (main_dx11 粒子帧拉取 → setRippleWindParams)
struct WindParamsGL {
    float perspective = 1.0f;
    float perturbance = 0.03f;
    float windDirX = 0, windDirY = 0, windAmp = 0;
    float turbAmp = 0, windPhase = 0, turbPhase = 0, gustAmp = 0;
};
WindParamsGL getWindParams();

} // namespace dx11ripples

