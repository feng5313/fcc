#pragma once
// ============================================================================
// object_kind.h — 全局物体属性枚举
//
// 线框「局部物体属性」、以及后续其它模块共用同一套代码。
// JSON / 持久化存 int 值；默认 = Cloth（布料）。
// ============================================================================

// 全局物体属性代码
enum class ObjectKind : int {
  Ground = 0,   // 地面
  Water = 1,    // 水面 — 有此属性的线框并集 → 水波 mask; 否则水波全图
  Sky = 2,      // 天空
  Prop = 3,     // 静物
  Cloth = 4,    // 布料（默认）
  Ornament = 5, // 挂饰
  Face = 6,     // 人脸
  Count = 7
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
  default:                  return "物体属性-布料";
  }
}

inline bool objectKindValid(int k) {
  return k >= 0 && k < (int)ObjectKind::Count;
}

inline ObjectKind objectKindFromInt(int k) {
  return objectKindValid(k) ? (ObjectKind)k : kDefaultObjectKind;
}
