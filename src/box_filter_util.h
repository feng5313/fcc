#pragma once
// box-filter 区域平均降采样公共实现 (#3307 refine3 项12)
// double 映射 + long long 累加（极端缩小防溢出）；原 5 处各自实现语义一致。
#include <cstdint>

namespace boxfilter {

inline void scale(const uint8_t* src, int sw, int sh,
                  uint8_t* dst, int dw, int dh) {
    double scaleX = (double)dw / sw;
    double scaleY = (double)dh / sh;
    for (int dy = 0; dy < dh; dy++) {
        int sy0 = (int)(dy / scaleY);
        int sy1 = (int)((dy + 1) / scaleY);
        if (sy1 > sh) sy1 = sh;
        if (sy0 >= sh) sy0 = sh - 1;
        for (int dx = 0; dx < dw; dx++) {
            int sx0 = (int)(dx / scaleX);
            int sx1 = (int)((dx + 1) / scaleX);
            if (sx1 > sw) sx1 = sw;
            if (sx0 >= sw) sx0 = sw - 1;
            long long r = 0, g = 0, b = 0, a = 0, cnt = 0;
            for (int sy = sy0; sy < sy1; sy++) {
                const uint8_t* row = src + (size_t)sy * sw * 4;
                for (int sx = sx0; sx < sx1; sx++) {
                    const uint8_t* p = row + (size_t)sx * 4;
                    r += p[0]; g += p[1]; b += p[2]; a += p[3]; cnt++;
                }
            }
            if (!cnt) cnt = 1;
            uint8_t* q = dst + ((size_t)dy * dw + dx) * 4;
            q[0] = (uint8_t)(r / cnt);
            q[1] = (uint8_t)(g / cnt);
            q[2] = (uint8_t)(b / cnt);
            q[3] = (uint8_t)(a / cnt);
        }
    }
}

} // namespace boxfilter