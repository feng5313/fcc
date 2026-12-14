#pragma once
// box-filter 区域平均降采样公共实现 (#3307 refine3 项12)
// double 映射 + long long 累加（极端缩小防溢出）；原 5 处各自实现语义一致。
// 优化：sx0/sx1 映射表预计算一次（消除每输出像素 2 次除法）+ 倒数乘法（消除
// 每像素 3 次除法）；输出行并行（各行独立、dst 写不重叠、src 只读）。
#include <cstdint>
#include <thread>
#include <vector>
#include <algorithm>

namespace boxfilter {

namespace detail {
// [y0,y1) 输出行区域平均。sx0/sx1 为预计算表（长度 dw，只读共享）。
inline void scaleRows(const uint8_t* src, int sw, int sh, uint8_t* dst, int dw,
                      const int* sx0Tab, const int* sx1Tab, int dh, int y0, int y1) {
    const double scaleY = (double)dh / sh;
    for (int dy = y0; dy < y1; dy++) {
        int sy0 = (int)(dy / scaleY);
        int sy1 = (int)((dy + 1) / scaleY);
        if (sy1 > sh) sy1 = sh;
        if (sy0 >= sh) sy0 = sh - 1;
        uint8_t* dstRow = dst + (size_t)dy * dw * 4;
        for (int dx = 0; dx < dw; dx++) {
            const int sx0 = sx0Tab[dx], sx1 = sx1Tab[dx];
            long long r = 0, g = 0, b = 0, a = 0, cnt = 0;
            for (int sy = sy0; sy < sy1; sy++) {
                const uint8_t* row = src + (size_t)sy * sw * 4;
                for (int sx = sx0; sx < sx1; sx++) {
                    const uint8_t* p = row + (size_t)sx * 4;
                    r += p[0]; g += p[1]; b += p[2]; a += p[3]; cnt++;
                }
            }
            if (!cnt) cnt = 1;
            const double inv = 1.0 / (double)cnt;
            dstRow[dx * 4 + 0] = (uint8_t)(r * inv);
            dstRow[dx * 4 + 1] = (uint8_t)(g * inv);
            dstRow[dx * 4 + 2] = (uint8_t)(b * inv);
            dstRow[dx * 4 + 3] = (uint8_t)(a * inv);
        }
    }
}
} // namespace detail

inline void scale(const uint8_t* src, int sw, int sh, uint8_t* dst, int dw, int dh) {
    const double scaleX = (double)dw / sw;
    // sx 映射表预计算一次（所有并行带共享，只读）
    std::vector<int> sx0(dw), sx1(dw);
    for (int dx = 0; dx < dw; dx++) {
        int a = (int)(dx / scaleX);
        int b = (int)((dx + 1) / scaleX);
        if (b > sw) b = sw;
        if (a >= sw) a = sw - 1;
        sx0[dx] = a; sx1[dx] = b;
    }

    unsigned hw = std::thread::hardware_concurrency();
    if (hw < 2) hw = 1;
    if (hw > 8) hw = 8;
    // 小图：线程创建开销不划算，单线程
    if (hw < 2 || (size_t)dw * dh < 4096) {
        detail::scaleRows(src, sw, sh, dst, dw, sx0.data(), sx1.data(), dh, 0, dh);
        return;
    }
    const int bands = (int)hw;
    const int per = (dh + bands - 1) / bands;
    std::vector<std::thread> ts;
    ts.reserve(bands);
    for (int b = 0; b < bands; b++) {
        const int y0 = b * per;
        const int y1 = std::min(dh, y0 + per);
        if (y0 >= y1) break;
        ts.emplace_back(detail::scaleRows, src, sw, sh, dst, dw,
                        sx0.data(), sx1.data(), dh, y0, y1);
    }
    for (auto& t : ts) t.join();
}

} // namespace boxfilter