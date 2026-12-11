#pragma once
// 投影公共 util (#3307 refine3 项12)
#include <cmath>
#include <algorithm>

namespace proj {

// 垂直FOV → 水平FOV（宽高比下限 1e-4）
inline float fovFromVFov(float fovV, float asp) {
    return 2.0f * atanf(tanf(fovV * 0.5f) * (std::max)(asp, 1e-4f));
}

} // namespace proj