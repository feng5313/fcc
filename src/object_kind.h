#pragma once
// ============================================================================
// object_kind.h — 全局物体属性枚举
//
// 线框「局部物体属性」、以及后续其它模块共用同一套代码。
// JSON / 持久化存 int 值；默认 = Cloth（布料）。
// ============================================================================

#include "imgui.h"

// 全局物体属性代码
enum class ObjectKind : int {
  Ground = 0,   // 地面 — 有此属性的线框并集 → 地面 mask (雨落地水花/水波); 否则按原算法
  Water = 1,    // 水面 — 有此属性的线框并集 → 水波 mask; 前景物线框内容从水面
                //        mask 挖除(天空线框除外 #10112: 天空是水面远景, 与水面
                //        线框重叠带的遮挡由 ps_ocean shader 动态判定水面全遮盖);
                //        否则水波全图
  Sky = 2,      // 天空 — 有则云雾仅在天空 mask 内; 无则布料等生成障碍 mask
                //        (mask 纯净不跨槽挖除, 与水面的遮挡关系渲染端判定)
  Prop = 3,     // 静物 — 无天空时参与障碍 mask
  Cloth = 4,    // 布料（默认）— 无天空时参与障碍 mask
  Ornament = 5, // 挂饰 — 无天空时参与障碍 mask
  Face = 6,     // 人脸 — 无天空时参与障碍 mask
  Forest = 7,   // 树林 — 深绿线框; 并集 → 摇摆 mask (纯GPU风吹摆动)
  Grass = 8,    // 草地 — 浅绿线框; 并集 → 摇摆 mask (纯GPU风吹摆动)
  Count = 9
};

inline constexpr ObjectKind kDefaultObjectKind = ObjectKind::Cloth;

/// i18n key（唯一，避免与其它「布料」词条冲突）
inline const char* objectKindKey(ObjectKind k) {
  switch (k) {
  case ObjectKind::Ground:   return "物体属性-地面";
  case ObjectKind::Water:    return "物体属性-水面";
  case ObjectKind::Sky:      return "物体属性-天空";
  case ObjectKind::Prop:     return "物体属性-静物";
  case ObjectKind::Cloth:    return "物体属性-布料";
  case ObjectKind::Ornament: return "物体属性-挂饰";
  case ObjectKind::Face:     return "物体属性-人脸";
  case ObjectKind::Forest:   return "物体属性-树林";
  case ObjectKind::Grass:    return "物体属性-草地";
  default:                  return "物体属性-布料";
  }
}

/// 线框叠加层颜色（语义匹配属性含义）
inline ImU32 objectKindColor(ObjectKind k, int alpha = 255) {
  switch (k) {
  case ObjectKind::Ground:   return IM_COL32(141, 110,  99, alpha); // 棕褐 — 土地
  case ObjectKind::Water:    return IM_COL32(  0, 150, 136, alpha); // 蓝绿(teal) — 水面
  case ObjectKind::Sky:      return IM_COL32(126,  87, 194, alpha); // 蓝紫 — 天空
  case ObjectKind::Prop:     return IM_COL32(158, 158, 158, alpha); // 灰 — 静物
  case ObjectKind::Cloth:    return IM_COL32( 33, 150, 243, alpha); // 蓝 — 布料
  case ObjectKind::Ornament: return IM_COL32(255, 167,  38, alpha); // 金橙 — 挂饰
  case ObjectKind::Face:     return IM_COL32(255, 138, 101, alpha); // 肤色 — 人脸
  case ObjectKind::Forest:   return IM_COL32( 27,  94,  32, alpha); // 深绿 — 树林
  case ObjectKind::Grass:    return IM_COL32(139, 195,  74, alpha); // 浅绿 — 草地
  default:                  return objectKindColor(kDefaultObjectKind, alpha);
  }
}

inline bool objectKindValid(int k) {
  return k >= 0 && k < (int)ObjectKind::Count;
}

// #2272 语义轮廓匹配支持的物体属性 → 语义类别值(即ObjectKind);
// 其他属性返回0 = 魔术棒容差模式(不做语义打分)。
// 支持: 水面/天空/人脸/树林/草地 (纯GPU逐像素类别打分, cs_semantic.hlsl)
inline int objectKindSemanticClass(ObjectKind k) {
  switch (k) {
  case ObjectKind::Water:
  case ObjectKind::Sky:
  case ObjectKind::Face:
  case ObjectKind::Forest:
  case ObjectKind::Grass:
    return (int)k;
  default:
    return 0;
  }
}

inline ObjectKind objectKindFromInt(int k) {
  return objectKindValid(k) ? (ObjectKind)k : kDefaultObjectKind;
}
