#pragma once
// ============================================================================
// 闭合曲线并集 → R8 mask (图片 UV [0,1]²)
// mask语义原则(#10112 风主指示): 每槽mask忠实表达本槽线框几何, 跨槽遮挡
// 关系由渲染端shader动态判定, 不在mask层挖除。
// Slot::Ripple    — ObjectKind::Water (水面水波; 水面内前景物线框挖除,
//                   天空线框除外 — #10112 水面/海洋优先级高于天空, 重叠带
//                   遮挡由 ps_ocean 动态全遮盖)
// Slot::Ground    — ObjectKind::Ground (雨落地水花/水波落点)
// Slot::Sky       — ObjectKind::Sky (云雾仅在天空内显示; 纯净不跨槽挖除)
// Slot::Obstacle  — Cloth|Prop|Face|Ornament (无天空时: 天气效果避开障碍)
// Slot::Forest    — ObjectKind::Forest (树林风吹摆动)
// Slot::Grass     — ObjectKind::Grass (草地风吹摆动)
// ============================================================================

#include <cstdint>
#include <d3d11.h>

namespace fxcurvemask {

enum class Slot : int {
    Ripple = 0,
    Ground = 1,
    Sky = 2,
    Obstacle = 3,
    Forest = 4,
    Grass = 5,
    Count = 6
};

struct ImageMap {
    float centerX = 0, centerY = 0; // DX 像素
    float dispW = 1, dispH = 1;     // 显示宽高 (DX 像素)
    float cosR = 1, sinR = 0;       // rotation
    float useMask = 0;              // 0/1
    float _pad = 0;
};

/// enabled=false → 该槽停用. 默认 256: 柔边+线性采样足够, 避免首帧卡顿
/// (128+blur3 时柔边达 7/128≈5.5% 图片宽, 水波会溢出水面线框远超 AA 范围)
bool sync(Slot slot, bool enabled, int resolution = 256);
/// 若本帧重栅格化会很重则返回 true (用于分帧摊销)
bool wouldRasterize(Slot slot, bool enabled, int resolution = 256);

/// 启动期预烘焙当前图全部启用 mask. #2233 起高分辨率(≥512)重栅格化在
/// sync() 内自动走后台线程+主线程上传, 主循环首帧起自然预烤 — 本组接口
/// 无关键路径调用者, 保留供诊断/工具使用(256² 同步路径)。
void prebakeForCurrentImage(int resolution = 256);
/// 与 hybrid rebuild 等待重叠: 每次推进一个待烘焙槽, 返回是否还有剩余.
bool prebakeProgressOne(int resolution = 256);
void prebakeResetProgress();

bool active(Slot slot);
ID3D11ShaderResourceView* srv(Slot slot);

/// Ripple 槽有符号岸距离场 (R32F, LINEAR/CLAMP 采样):
/// 值=米 — 水内>0 (到最近岸像元的欧氏距离), 岸内<0。横向标定 UV 宽=200m。
/// 连续场 (#10150 岸坡物理): shader 直接采样, 无逐像素 raymarch 级距量化。
/// 未激活/未算时返回 nullptr (消费端回退深水语义)。
ID3D11ShaderResourceView* shoreDistSrv();
ImageMap currentImageMap(Slot slot);
bool containsUV(Slot slot, float u, float v);
bool containsScreenPixel(Slot slot, float screenX, float screenY);

/// 当前图片该槽曲线签名 (线条检测缓存失效判定; 无签名变化返回稳定值)
size_t currentCurveSig(Slot slot);

/// 该槽已栅格化 mask 是否已包含 curveSig 对应的曲线状态 —
///   编辑线框后 mask 每帧限1个heavy槽分帧栅格化, 存在数帧落后;
///   sway 识别必须等本槽栅格跟上再用 (否则旧mask识别却存新sig → 永不更新)
bool rasterUpToDate(Slot slot, size_t curveSig);

const uint8_t* cpuData(Slot slot);
int resolution(Slot slot);

// 获取mask的UV空间包围盒 (uMin, vMin, uMax, vMax)
// vMin=顶部, vMax=底部 — 与UV空间一致
// 返回false: mask未激活或全空
bool getBoundsUV(Slot slot, float& uMin, float& vMin, float& uMax, float& vMax);

// (#3123 D) mask **非零支持域** UV 包围盒 (阈值 >0, 含栅格 AA 柔边低值; getBoundsUV
//   阈值 >127 不含柔边 → 用作 scissor 基底会切到 blend>0 像素)。缓存命中 O(1);
//   未缓存时按 cpu 栅格扫描。返回false: mask未激活或全空。
// (#3123 D2) thr8>0: 按 8bit 阈值取**强支持域** (raw>thr8) — 模糊后值≤raw最大值,
//   故 blurred>bandLo 的像素必落在 raw>bandLo 域内; 配合 blur 半采样盒外扩即保守。
//   阈值变化时重扫一次 (缓存单阈值, edgeFade 稳态下命中)。
bool getSupportBoundsUV(Slot slot, float& uMin, float& vMin, float& uMax, float& vMax,
                        int thr8 = 0);

void shutdown();

} // namespace fxcurvemask

