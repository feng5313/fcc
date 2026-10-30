
// #2514 解析波形合成 PS — 低特效细圈架构核心
// 数学根: 原9点stencil传播方案线性 → 去除干涉/衍射(取消耦合迭代)后,
// 每波独立解析波形 h_i(ρ,t), 多波重叠=Σ线性求和 (线性系统解=各波解之和,
// 单波效果与stencil输出标定一致)。高度场只在各波可见细圈像素上写值,
// 平地基底=执行帧开头批清一次 (光栅器只对环带几何内像素产生PS调用)。
// b0 = CBWaveBatch (分析版布局, cpp侧CBWaveBatch镜像); PS无输入纹理
// (纯解析+查表) — 与RTV写无读写冲突。曲线=解析近似(主链高斯脊+尾链
// 指数衰减, 参数由离线标定 fit6 固化, // CALIB: 标记处).
cbuffer CBWaveBatch : register(b0) {
    float resF;        // 高度场边长 (texel) — 半径/距离 texel 单位
    float waveCount;   // 活跃波数 (槽数组前N个有效)
    float pad0[2];
    struct Slot { float2 cuv; float rInTexel, rOutTexel;
                  float ageSec, sigmaTexel, strength, pad; } waves[64];
};
struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

// 链出生时刻采样 (归一化age分数: 主链=1.0最老/最早出生? 不—时间t_chain=
// 链出生距今年龄; 主链=波前=当前stencil波前位置, 尾链=更早出生的链)
// CALIB(fit6): NCHAIN/脊宽/衰减τ — 标定后固化
#define NCHAIN 4
static const float CHAIN_AGE[NCHAIN] = { 0.0, 1.0, 2.0, 3.0 };  // 链出生时刻(秒前)
static const float CHAIN_AMP [NCHAIN] = { 1.0, 0.28, 0.12, 0.06 };
static const float RIDGE_W   = 26.0;    // 主链脊高斯宽 (texel@res)

float main_chain_gauss(float rho, float rpeak, float w) {
    float d = (rho - rpeak) / w;
    return exp(-d * d);
}

float4 main(PS_IN i) : SV_Target {
    float res = resF;
    float h = 0.0;
    for (uint w = 0; w < (uint)waveCount && w < 64u; w++) {
        float2 c = waves[w].cuv;
        float rho = length((i.uv - c) * res);   // HF域圆=各向同性 (映射链已证)
        if (rho < waves[w].rInTexel || rho > waves[w].rOutTexel) continue;
        float age = waves[w].ageSec;
        float sig = waves[w].sigmaTexel;
        float str = waves[w].strength;
        // 链 k 出生时刻 t_k (秒前); 波前半径 = σ + 60·ws·(age - t_k) — ws由
        // rOut反推: rOut≈σ+60·ws·age+margin → ws=(rOut-margin-σ)/(60·age)
        float ws = (age > 0.05) ? (waves[w].rOutTexel - 6.0 - sig) / (60.0 * age) : 1.5;
        for (uint k = 0; k < NCHAIN; k++) {
            float tk = CHAIN_AGE[k];
            if (tk > age) break;               // 链尚未出生
            float rpeak = sig + 60.0 * ws * (age - tk);
            float amp = CHAIN_AMP[k] * exp(-tk / 2.5);   // CALIB(fit6): τ衰减
            h += str * amp * main_chain_gauss(rho, rpeak, RIDGE_W);
        }
    }
    return float4(h, 0.0, 0.0, 0.0);   // RG32F: r=高度 (解析合成), g不用
}
