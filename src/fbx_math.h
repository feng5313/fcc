#pragma once
// ============================================================================
// fbx_math.h — FBX 模块轻量数学库（列主序 4x4, GLSL 约定）
//
// 仅服务 src/fbx_model / fbx_render / fbx_player。
// 列主序：m[col*4+row]，与 render_backend.h Mat4 / GLSL 一致。
// 标量实现（MSVC /O2 自动向量化），蒙皮/光栅化热点在渲染器内自行展开。
// ============================================================================
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace fbxm {

// refine4 P1-4: 全仓 PI 常量单源 = src/math_const.h (mathc 域); 本处值与
// 之逐位一致, 保持独立(fbxm 语义域自足, 不引跨域头依赖)。
constexpr float kPi = 3.14159265358979f;
constexpr float kInvPi = 1.0f / kPi;
inline float radians(float deg) { return deg * (kPi / 180.0f); }
inline float degrees(float rad) { return rad * (180.0f / kPi); }

// ---------------------------------------------------------------- Vec2/3/4
struct Vec2 { float x = 0, y = 0; };
struct Vec3 { float x = 0, y = 0, z = 0; };
struct Vec4 { float x = 0, y = 0, z = 0, w = 0; };
struct Quat { float x = 0, y = 0, z = 0, w = 1; };

inline Vec2 v2(float x, float y) { return {x, y}; }
inline Vec3 v3(float x, float y, float z) { return {x, y, z}; }
inline Vec4 v4(float x, float y, float z, float w) { return {x, y, z, w}; }

inline Vec3 operator+(const Vec3& a, const Vec3& b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline Vec3 operator-(const Vec3& a, const Vec3& b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline Vec3 operator*(const Vec3& a, float s) { return {a.x * s, a.y * s, a.z * s}; }
inline Vec3 operator*(float s, const Vec3& a) { return a * s; }
inline Vec3& operator+=(Vec3& a, const Vec3& b) { a.x += b.x; a.y += b.y; a.z += b.z; return a; }
inline Vec3 operator-(const Vec3& a) { return {-a.x, -a.y, -a.z}; }

inline float dot(const Vec3& a, const Vec3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline Vec3 cross(const Vec3& a, const Vec3& b) {
  return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}
inline float length(const Vec3& a) { return std::sqrt(dot(a, a)); }
inline Vec3 normalize(const Vec3& a) {
  float len = length(a);
  return len > 1e-12f ? a * (1.0f / len) : Vec3{0, 0, 1};
}
inline Vec3 lerp(const Vec3& a, const Vec3& b, float t) {
  return {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t};
}
inline float clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

// ---------------------------------------------------------------- Quat
inline Quat operator*(const Quat& a, const Quat& b) {
  // (a.w*b.xyz + b.w*a.xyz + a.xyz × b.xyz, a.w*b.w - a·b)
  return {
    a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
    a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
    a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
    a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z,
  };
}
inline Quat quatNormalize(const Quat& q) {
  float n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
  if (n < 1e-12f) return {0, 0, 0, 1};
  float inv = 1.0f / n;
  return {q.x * inv, q.y * inv, q.z * inv, q.w * inv};
}
// 最短弧球面插值（相邻帧骨骼动画）
inline Quat slerp(const Quat& a, const Quat& b, float t) {
  float cosom = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
  float bx = b.x, by = b.y, bz = b.z, bw = b.w;
  if (cosom < 0.0f) { // 取反走最短弧
    bx = -bx; by = -by; bz = -bz; bw = -bw; cosom = -cosom;
  }
  float k0, k1;
  if (cosom > 0.9995f) { // 接近共线→线性插值+归一化
    k0 = 1.0f - t; k1 = t;
  } else {
    float sinom = std::sqrt(1.0f - cosom * cosom);
    float omega = std::atan2(sinom, cosom);
    float inv = 1.0f / sinom;
    k0 = std::sin((1.0f - t) * omega) * inv;
    k1 = std::sin(t * omega) * inv;
  }
  return quatNormalize({a.x * k0 + bx * k1, a.y * k0 + by * k1,
                        a.z * k0 + bz * k1, a.w * k0 + bw * k1});
}
inline Quat quatFromAxisAngle(const Vec3& axis, float rad) {
  float h = 0.5f * rad, s = std::sin(h);
  Vec3 a = normalize(axis);
  return {a.x * s, a.y * s, a.z * s, std::cos(h)};
}

// ---------------------------------------------------------------- Mat4 列主序
struct Mat4 { float m[16]; }; // m[col*4+row]

inline Mat4 mat4Identity() {
  Mat4 r{};
  r.m[0] = r.m[5] = r.m[10] = r.m[15] = 1.0f;
  return r;
}
inline Mat4 mat4Mul(const Mat4& a, const Mat4& b) {
  Mat4 r{};
  const float* A = a.m; const float* B = b.m; float* R = r.m;
  for (int i = 0; i < 4; ++i)        // row
    for (int j = 0; j < 4; ++j)      // col
      R[i + j * 4] = A[i] * B[j * 4] + A[i + 4] * B[1 + j * 4] +
                     A[i + 8] * B[2 + j * 4] + A[i + 12] * B[3 + j * 4];
  return r;
}
inline Vec4 mat4MulVec4(const Mat4& a, const Vec4& v) {
  const float* M = a.m;
  return {
    M[0] * v.x + M[4] * v.y + M[8] * v.z + M[12] * v.w,
    M[1] * v.x + M[5] * v.y + M[9] * v.z + M[13] * v.w,
    M[2] * v.x + M[6] * v.y + M[10] * v.z + M[14] * v.w,
    M[3] * v.x + M[7] * v.y + M[11] * v.z + M[15] * v.w,
  };
}
// 3x3 仿射部分作用（w=1）
inline Vec3 mat4TransformPoint(const Mat4& a, const Vec3& p) {
  Vec4 r = mat4MulVec4(a, {p.x, p.y, p.z, 1.0f});
  return {r.x, r.y, r.z};
}
// 3x3 作用（w=0, 法线/方向）
inline Vec3 mat4TransformDir(const Mat4& a, const Vec3& d) {
  Vec4 r = mat4MulVec4(a, {d.x, d.y, d.z, 0.0f});
  return {r.x, r.y, r.z};
}

// 平移/缩放/旋转构造
inline Mat4 mat4Translate(float tx, float ty, float tz) {
  Mat4 r = mat4Identity();
  r.m[12] = tx; r.m[13] = ty; r.m[14] = tz;
  return r;
}
inline Mat4 mat4Scale(float sx, float sy, float sz) {
  Mat4 r{};
  r.m[0] = sx; r.m[5] = sy; r.m[10] = sz; r.m[15] = 1.0f;
  return r;
}
inline Mat4 quatToMat4(const Quat& q) {
  Mat4 r = mat4Identity();
  float x = q.x, y = q.y, z = q.z, w = q.w;
  float x2 = x + x, y2 = y + y, z2 = z + z;
  float xx = x * x2, xy = x * y2, xz = x * z2;
  float yy = y * y2, yz = y * z2, zz = z * z2;
  float wx = w * x2, wy = w * y2, wz = w * z2;
  r.m[0] = 1.0f - (yy + zz); r.m[1] = xy + wz;          r.m[2] = xz - wy;
  r.m[4] = xy - wz;          r.m[5] = 1.0f - (xx + zz); r.m[6] = yz + wx;
  r.m[8] = xz + wy;          r.m[9] = yz - wx;          r.m[10] = 1.0f - (xx + yy);
  return r;
}
// TRS 组合: T * R * S（FBX 节点语义）
inline Mat4 mat4ComposeTRS(const Vec3& t, const Quat& r, const Vec3& s) {
  Mat4 R = quatToMat4(r);
  Mat4 m = mat4Identity();
  m.m[0] = R.m[0] * s.x; m.m[1] = R.m[1] * s.x; m.m[2] = R.m[2] * s.x;
  m.m[4] = R.m[4] * s.y; m.m[5] = R.m[5] * s.y; m.m[6] = R.m[6] * s.y;
  m.m[8] = R.m[8] * s.z; m.m[9] = R.m[9] * s.z; m.m[10] = R.m[10] * s.z;
  m.m[12] = t.x; m.m[13] = t.y; m.m[14] = t.z;
  return m;
}

// 通用 4x4 逆（Laplace 展开, 加权选择主行; 烘焙/相机低频路径足够）
inline Mat4 mat4Invert(const Mat4& a) {
  const float* m = a.m;
  float inv[16];
  inv[0] =  m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] +
            m[9] * m[7] * m[14] + m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
  inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] -
            m[8] * m[7] * m[14] - m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
  inv[8] =  m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] +
            m[8] * m[7] * m[13] + m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
  inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] -
             m[8] * m[6] * m[13] - m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
  inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] -
            m[9] * m[3] * m[14] - m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
  inv[5] =  m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] +
            m[8] * m[3] * m[14] + m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
  inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] -
            m[8] * m[3] * m[13] - m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
  inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] +
            m[8] * m[2] * m[13] + m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
  inv[2] =  m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] +
            m[5] * m[3] * m[14] + m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
  inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] -
            m[4] * m[3] * m[14] - m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
  inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] +
            m[4] * m[3] * m[13] + m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
  inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] -
             m[4] * m[2] * m[13] - m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
  inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] -
            m[5] * m[3] * m[10] - m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
  inv[7] =  m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] +
            m[4] * m[3] * m[10] + m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
  inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] -
             m[4] * m[3] * m[9] - m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
  inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] +
            m[4] * m[2] * m[9] + m[8] * m[1] * m[6] - m[8] * m[2] * m[5];
  float det = m[0] * inv[0] + m[4] * inv[1] + m[8] * inv[2] + m[12] * inv[3];
  Mat4 r = mat4Identity();
  if (std::abs(det) < 1e-20f) return r; // 奇异→单位阵兜底
  float invDet = 1.0f / det;
  for (int i = 0; i < 16; ++i) r.m[i] = inv[i] * invDet;
  return r;
}

// ---------------------------------------------------------------- 相机
// 右手 lookAt（视线 -Z, OpenGL 风格）: eye→target, up 近似 +Y
inline Mat4 mat4LookAt(const Vec3& eye, const Vec3& target, const Vec3& up) {
  Vec3 f = normalize(target - eye);   // forward
  Vec3 s = normalize(cross(f, up));   // right
  Vec3 u = cross(s, f);               // 真实 up
  Mat4 r = mat4Identity();
  r.m[0] = s.x;  r.m[4] = s.y;  r.m[8] = s.z;
  r.m[1] = u.x;  r.m[5] = u.y;  r.m[9] = u.z;
  r.m[2] = -f.x; r.m[6] = -f.y; r.m[10] = -f.z;
  r.m[12] = -dot(s, eye);
  r.m[13] = -dot(u, eye);
  r.m[14] = dot(f, eye);
  return r;
}
// 右手透视（fovY 弧度, OpenGL NDC z∈[-1,1]）
inline Mat4 mat4Perspective(float fovY, float aspect, float zNear, float zFar) {
  float tanHalf = std::tan(fovY * 0.5f);
  Mat4 r{};
  r.m[0] = 1.0f / (aspect * tanHalf);
  r.m[5] = 1.0f / tanHalf;
  r.m[10] = -(zFar + zNear) / (zFar - zNear);
  r.m[11] = -1.0f;
  r.m[14] = -(2.0f * zFar * zNear) / (zFar - zNear);
  return r;
}

// ---------------------------------------------------------------- 包围
struct Bounds {
  Vec3 mn{1e30f, 1e30f, 1e30f}, mx{-1e30f, -1e30f, -1e30f};
  bool valid() const { return mn.x <= mx.x; }
  void add(const Vec3& p) {
    if (p.x < mn.x) mn.x = p.x; if (p.y < mn.y) mn.y = p.y; if (p.z < mn.z) mn.z = p.z;
    if (p.x > mx.x) mx.x = p.x; if (p.y > mx.y) mx.y = p.y; if (p.z > mx.z) mx.z = p.z;
  }
  Vec3 center() const { return {0.5f * (mn.x + mx.x), 0.5f * (mn.y + mx.y), 0.5f * (mn.z + mx.z)}; }
  Vec3 size() const { return {mx.x - mn.x, mx.y - mn.y, mx.z - mn.z}; }
  float radius() const {
    if (!valid()) return 1.0f;
    Vec3 s = size();
    return 0.5f * std::sqrt(s.x * s.x + s.y * s.y + s.z * s.z) + 1e-6f;
  }
};

} // namespace fbxm
