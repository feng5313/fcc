#pragma once
// RGB↔HSL 公共 util (#3307 refine3 项12; h/s/l ∈ [0,1])
#include <cmath>
#include <algorithm>

namespace colorutil {

inline float rgb2hslH(float r, float g, float b, float* sOut, float* lOut) {
    float maxc = std::max(r, std::max(g, b));
    float minc = std::min(r, std::min(g, b));
    float l = (maxc + minc) * 0.5f;
    float d = maxc - minc;
    float h = 0.f, s = 0.f;
    if (d > 1e-6f) {
        if (maxc == r) h = std::fmod((g - b) / d, 6.0f);
        else if (maxc == g) h = (b - r) / d + 2.0f;
        else h = (r - g) / d + 4.0f;
        h /= 6.0f;
        s = (l < 0.5f) ? d / (maxc + minc) : d / (2.0f - maxc - minc);
    }
    *sOut = s; *lOut = l;
    return h;
}

inline float hue2rgb(float p, float q, float t) {
    if (t < 0.f) t += 1.f;
    if (t > 1.f) t -= 1.f;
    if (t < 1.f / 6.f) return p + (q - p) * 6.f * t;
    if (t < 1.f / 2.f) return q;
    if (t < 2.f / 3.f) return p + (q - p) * (2.f / 3.f - t) * 6.f;
    return p;
}

inline void hsl2rgb(float h, float s, float l, float rgb[3]) {
    if (s < 1e-6f) { rgb[0] = rgb[1] = rgb[2] = l; return; }
    float q = (l < 0.5f) ? l * (1.f + s) : l + s - l * s;
    float p = 2.f * l - q;
    rgb[0] = hue2rgb(p, q, h + 1.f / 3.f);
    rgb[1] = hue2rgb(p, q, h);
    rgb[2] = hue2rgb(p, q, h - 1.f / 3.f);
}

} // namespace colorutil