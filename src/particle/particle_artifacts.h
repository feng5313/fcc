// ============================================================================
// particle_artifacts.h — 器物粒子类型 (#2605, 纸片后方新类型)
//
// 程序化3D器物 × 10变体(真实名称/真实比例/真实材质密度):
//   啤酒瓶/易拉罐/瓷花瓶/瓦罐 — 木箱/宝箱 — 油桶/橡木桶 — 足球/网球
//
// 注册链(与导入向导C++直调同管线): register_type(behavior=18静态mesh域,
// density门控, ui_after=纸片按钮插入锚) + register_variant×10(真实名称,
// per-variant尺寸/粒数默认) + set_params(per-variant真实密度 → varParams
// user.x, c2块体浮力按变体覆盖) + generateArtifactMesh×10(commitFbxVariants
// 变体表提交) + generateArtifactTexture×10(setSlotFromRGBA动态槽直传)。
// 面板密度滑条(vfxA"密度(g/cm³)")活接当前变体(随机模式=全部变体)。
// ============================================================================
#pragma once

namespace particles {

// 启动注册重试环 — renderUI每帧调用(幂等; 就绪前静默重试)。
// (#2654) 注册+资产生成在后台worker线程(BELOW_NORMAL)执行, tick只负责
// 拉起与回收; 主线程不再承担程序化网格/纹理生成(曾实测单帧469ms冻结)。
void artifactFrameTick();

// 关停收worker线程(ParticleUI::shutdown首步, 先于mesh/texture/registry拆除)
void artifactShutdownJoin();

// type是否器物类型(未注册=false)
bool isArtifactType(int type);

// 碎片类型id(-1=未注册) — 参数变更清场连带kill(防孤儿碎片持配额阻塞重发)
int artifactShardTypeId();

// 变体当前密度(variantIdx0=面板texIdx-1; -1=随机模式→返回变体均值)
float artifactVariantDensity(int type, int variantIdx0);

// 密度滑条活接: variantIdx0>=0写该变体varParams user.x; -1=全部变体
// (经set_params rpc: registry权威源+GPU副本脏上传)
void artifactApplyDensity(int type, int variantIdx0, float rho);

// 变体各向异性材质默认(风主#12286: 玻璃/拉丝金属/瓷器釉面/金漆带aniso)
// — variantIdx0<0=随机模式(关); 返回{on, r,g,b, strength}
struct ArtifactAniso {
    bool on;
    float r, g, b, strength;
};
ArtifactAniso artifactAnisoDefault(int variantIdx0);

}  // namespace particles
