#pragma once
// ============================================================================
// math_const.h — 数学常量单源 (refine4 P1-4)
//
// 全仓 PI/角度换算常量的唯一声明点: 值与 fbx_math.h (fbxm 域) 逐位一致。
// 精度注记: 历史散落字面量 3.14159265f 与本文件 float 常量截断值相同,
// 逐点替换为零数值差异(纯搬运); double 精度使用点直接用本文件常量
// (值 = 同字面量的 double 提升)。
// ============================================================================

namespace mathc {

constexpr float kPi     = 3.14159265358979f;
constexpr float kInvPi  = 1.0f / kPi;
constexpr float kTwoPi  = 6.28318530717958f;
constexpr float kHalfPi = 1.57079632679489f;
constexpr float kDeg2Rad = kPi / 180.0f;
constexpr float kRad2Deg = 180.0f / kPi;

inline float radians(float deg) { return deg * kDeg2Rad; }
inline float degrees(float rad) { return rad * kRad2Deg; }

} // namespace mathc

// 顶层别名: 供无命名空间语境的 TU (如 C 兼容头/全局作用域 .cpp) 直接以
// kPi 等短名引用; constexpr 内部链接, 多 TU/头重复定义无冲突。
using mathc::kPi;
using mathc::kInvPi;
using mathc::kTwoPi;
using mathc::kHalfPi;
using mathc::kDeg2Rad;
using mathc::kRad2Deg;