#pragma once
// ============================================================================
// wind_state.h — 风状态机公共骨架 (refine3 项11)
//
// sway/ornament/ripples 三域同构风状态机合一: 相位积分(阵风加速) +
// 微风幅值/阵风一阶低通(快起慢收) + 风向最短差旋转低通(保模长=1)。
// τ 参数化: 各域配置差异经 Params 保留, 不抹平 (sway dt 钳 0.06 保弹簧
// 稳定; ornament 风向追随更快 0.45; ripples 全默认)。
// ============================================================================
#include <cmath>

namespace windstate {

// 平滑时间常数 (秒)。默认 = ornament/ripples 域值; sway/ornament 按域覆盖差异项。
struct Params {
    float dtMax = 0.25f;      // dt 钳制上限 (帧率无关积分的失稳防护)
    float phaseGust = 1.5f;   // 相位阵风加速系数: phase += dt*(1+gust*phaseGust)
    float ampTauRise = 0.25f; // 微风幅值快起 τ (风起渐显)
    float ampTauFall = 0.6f;  // 微风幅值慢收 τ (风停淡出)
    float gustTauRise = 0.12f;// 阵风快起 τ
    float gustTauFall = 0.4f; // 阵风慢收 τ
    float dirTau = 2.0f;      // 风向旋转低通 τ
};

struct State {
    double lastTime = 0.0;   // 上帧时刻 (0 = 未初始化, 首帧直取 now)
    float phase = 0.0f;      // 相位/波相累积 (帧率无关)
    float ampSmooth = 0.0f;  // 微风幅值一阶低通
    float gustSmooth = 0.0f; // 阵风强度一阶低通
    float dirX = 1.0f;       // 平滑后风向 (单位向量)
    float dirY = 0.0f;
    bool dirInit = false;    // 首帧直接采用输入方向
};

// 单步推进 (每域 frame() 每帧一次)。返回钳制后的 dt (域内后续消费,
// 如 sway 草频率档位低通/弹簧积分)。now 取单调时钟, dt<0 视作 0。
inline float step(State& s, const Params& pm, double now, float windAmp,
                  float gustAmp, float windDirX, float windDirY) {
    if (s.lastTime <= 0.0) s.lastTime = now;
    float dt = (float)(now - s.lastTime);
    s.lastTime = now;
    if (dt < 0.0f) dt = 0.0f;
    if (dt > pm.dtMax) dt = pm.dtMax;
    s.phase += dt * (1.0f + s.gustSmooth * pm.phaseGust);
    float tau = (windAmp > s.ampSmooth) ? pm.ampTauRise : pm.ampTauFall;
    float alpha = 1.0f - expf(-dt / tau);
    s.ampSmooth += (windAmp - s.ampSmooth) * alpha;
    float gTau = (gustAmp > s.gustSmooth) ? pm.gustTauRise : pm.gustTauFall;
    float gAlpha = 1.0f - expf(-dt / gTau);
    s.gustSmooth += (gustAmp - s.gustSmooth) * gAlpha;
    // 风向最短差一阶低通: 单位矢量旋转插值, 模长恒 1 不归零;
    // 无风输入(|dir|≈0)时保持上次方向待风起
    float ix = windDirX, iy = windDirY;
    float il = sqrtf(ix * ix + iy * iy);
    if (il > 1e-6f) {
        ix /= il;
        iy /= il;
        if (!s.dirInit) {
            s.dirX = ix;
            s.dirY = iy;
            s.dirInit = true;
        } else {
            float cosA = s.dirX * ix + s.dirY * iy;
            float crossZ = s.dirX * iy - s.dirY * ix;
            float ang = atan2f(crossZ, cosA);
            float dAlpha = 1.0f - expf(-dt / pm.dirTau);
            float rot = ang * dAlpha;
            float c = cosf(rot), sn = sinf(rot);
            float nx = s.dirX * c - s.dirY * sn;
            float ny = s.dirX * sn + s.dirY * c;
            float nl = sqrtf(nx * nx + ny * ny);
            if (nl > 1e-6f) {
                s.dirX = nx / nl;
                s.dirY = ny / nl;
            }
        }
    }
    return dt;
}

inline void reset(State& s) {
    s.lastTime = 0.0;
    s.phase = 0.0f;
    s.ampSmooth = 0.0f;
    s.gustSmooth = 0.0f;
    s.dirX = 1.0f;
    s.dirY = 0.0f;
    s.dirInit = false;
}

} // namespace windstate
