// ============================================================================
// particle_import.h — 特效编辑面板"导入"向导 (#2432需求2, 风主#11494+09:38令)
//
// 从外部 fbx/glb/gltf 导入3D模型 → 新粒子类型加入**预设列表**(新预设按钮),
// 不占粒子类型按钮区(hidden=true); 材质/密度/寿命/lua脚本等参数归特效编辑
// 面板调节(预设携带默认值)。向导只管导入: 文件/模型多选/骨骼动画(无|默认)。
//   ① openImportFileDialog(): 文件选择(异步线程) → 场景解析(worker,
//     含 animations 动画clip清单采集 — 骨骼动画选择器数据源)
//   ② drawImportWizard(): 向导弹窗(预设名/模型多选/动画combo) + 每帧驱动
//     importTick(密度防抖热重载 + 注册就绪后创建预设)
//   ③ 确认后生成 lua/particle-import-<名>.lua 注册脚本并即时装载 —
//     register_type(hidden=true; panel声明密度滑条vfxA活接; density/size/
//     life默认值) + register_variant×N + model_to_particle(多items;
//     fitLength=0.432鱼群内嵌统一基准自动缩放; max_tris=0全量; skeletal
//     按选择→publishGpuSkin autoPlay默认clip) + 行为脚本区 →
//     注册就绪后按名解析type id → g_particleUI->addCustomPreset + settingsSave
//   面板密度滑条改动 → importDensityChanged(): registry setDensity即时生效
//     (物理版本驱动缓存刷新) + 回写脚本CFG density行, 防抖1.2s热重载持久化。
// ============================================================================
#pragma once

#include <string>

namespace particles {

// 拉起文件选择对话框并进入导入向导(异步, 非阻塞; 重复调用安全)
void openImportFileDialog();

// 导入向导弹窗渲染 — 特效编辑面板每帧调用(无活动导入时零开销)
void drawImportWizard();

// 导入体系每帧tick — 启动重放直调导入(particle-imports.json) + 预设按钮
// 派生 + 密度防抖持久化。renderUI早退前调用(面板关闭时启动重放也必须跑)。
void importFrameTick();

// 面板密度滑条改动活接 (#2432需求2): 即时 ParticleRegistry::setDensity +
// 按约定路径 lua/particle-import-<sanitizeIdent(typeName)>.lua 回写CFG行,
// 防抖热重载持久化。由 particle_ui regPanel 渲染循环在滑条变化时调用。
void importDensityChanged(const std::string &typeName, float density);

// 删除导入记录 (#2477): 预设按钮删除时联动卸载 — 按ident抹除
// particle-imports.json条目并落盘, 否则启动重放importFrameTick每次运行
// 都会重新派生预设按钮(用户删除后又"自动多出一个")。无匹配=空操作。
void importRemoveRecord(const std::string &ident);

// 密度滑条label标记约定 (单一数据源: 生成脚本panel声明 + particle_ui活接):
// register_type panel声明 label=此串 → 该滑条改动时particle_ui回调密度活接。
inline bool isImportDensityLabel(const std::string &label) {
    return label == "\u5bc6\u5ea6(g/cm\u00b3)";  // "密度(g/cm³)" UTF-8
}

}  // namespace particles
