
// ============================================================================
// ps_cloud_weather.hlsl — 云天气图烘焙 (#2865 Phase1b父令①)
//
// 输出 = 512² RGBA16F **周期瓦片** (域 = kWeatherDomainM ≈16.7km — 与消费端
// cfWeatherFetch 的 uv 标度同一常量, 参考 weather_scale=0.00006):
//   R = 云型场 / B = 覆盖场 (**原始 pfbm 场**, 不做分布塑形)
//   ⇒ 分布/团块尺度对齐由 CPU 侧 dx11_sky.cpp::wxQuantileRemap 一次完成 (秩→参考CDF)。
// 内容**与滑条无关** ⇒ 每进程只烘一次; 覆盖率走消费端乘性 wc = cfCov·wb。
// 风平流与演化平移不进纹理, 由消费端在采样 uv 上做 (frac wrap) ⇒ 零重烘、当帧实时。
//
// 噪声必须**周期无缝平铺**: 值噪声格点频率取整数并按瓦片周期取模 ⇒ u=0/1 同值。
// 形态口径 (#2865 Phase4②③, 按参考三图实测统计标定):
//   morphA(域扭曲) → wdq → cloudType (全域 cumulus, mean .75 σ≈.05) ; wb 独立 fbm
//   (baseFreq 4 ⇒ 团块 ≈4.2km, σ≈0.17 — 父令07:27②: 6 时 >0.7 row-run 中位数 59
//    vs 参考 weather.bmp 86, ×1.5 = 频率倒数比 ⇒ 4 对齐)。dev/stratus 分支已随实测数据作废。
// ============================================================================
#include "hlsl/common/sky_common.hlsl"
#include "hlsl/common/cloud_field.inc.hlsl"

cbuffer CB : register(b0) {
    float4 r0;   // x=coverage, y=cloudThickness(m), z=cloudBaseAltitude(m), w=保留
    float4 r1;   // (#2865父令09:41 P4) x=ctN baseFreq, y=wbRaw baseFreq, z=ctN 高频
                 // 倍频程权重 (0..1), w=保留 — **运行期档** (RPC wx_rebake) ⇒ 免重编二分 runmed
};
#define bakeCov   r0.x
#define bakeThick r0.y
#define bakeBase  r0.z
#define bakeCtFreq  r1.x
#define bakeWbFreq  r1.y
#define bakeCtDetW  r1.z

// 周期值噪声: u∈[0,1) 瓦片空间, freq=整数格点频率 ⇒ 无缝平铺
static float pnoise(float2 u, int freq, float seed) {
    float w = (float)freq;
    float2 q = u * w;
    float2 i = floor(q);
    float2 f = q - i;
    float2 i0 = fmod(i + seed, w);
    float a = skHash12(i0);
    float b = skHash12(fmod(i0 + float2(1.0, 0.0), w));
    float c = skHash12(fmod(i0 + float2(0.0, 1.0), w));
    float d = skHash12(fmod(i0 + float2(1.0, 1.0), w));
    float2 s = f * f * (3.0 - 2.0 * f);
    return lerp(lerp(a, b, s.x), lerp(c, d, s.x), s.y);
}
// 周期 fbm (频率每次 ×2 ⇒ 全程整数 ⇒ 周期性保持; gain/lac 语义同 skFbm2)
static float pfbm(float2 u, int baseFreq, int octaves, float gain, float seed) {
    float sum = 0.0, amp = 1.0, tot = 0.0, fr = (float)baseFreq;
    [loop] for (int o = 0; o < octaves; o++) {
        sum += amp * pnoise(u, (int)fr, seed + 17.0 * (float)o);
        tot += amp; amp *= gain; fr *= 2.0;
    }
    return sum / tot;
}

struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

float4 main(PS_IN i) : SV_Target {
    float2 wdq = i.uv;
    // 域扭曲 (原式 morphA×0.8, 频率取整 1/2)
    float2 morphA = float2(pfbm(wdq, 1, 2, 0.55, 5.2),
                           pfbm(wdq, 1, 2, 0.55, 9.7)) - 0.44;
    wdq = wdq + morphA * 0.8;
    // (#2865 Phase4③/父令05:44) **只烘原始场** — R=云型场 / B=覆盖场, 分布与团块
    // 尺度由 CPU 侧 wxQuantileRemap 按**参考 weather.bmp 实测分位表**做秩→CDF 映射
    // (单调, 保结构; μ/σ/七分位/frac>0.85/>0.7 row-run 一次对齐)。旧 `wb=lerp(wb,1,cov²)`
    // 滑条抬升作废: 覆盖率只走参考乘性语义 wc = cfCov·wb (cloud_field.inc L163),
    // cov→1 不再把整场推向均匀满覆盖 (= 风主"高覆盖率形态混乱"根因)。
    // (#2865父令09:41 P4) 频率走 CB 档 (RPC wx_rebake 免重编二分): ctN = 低频 fbm 混入
    // 高频倍频程 (权重 bakeCtDetW) ⇒ 制造 dips, 把 row-run>0.7 中位数压到参考 89±30%。
    float ctBase = pfbm(wdq, (int)(bakeCtFreq + 0.5f), 2, 0.55, 3.3);
    float ctFine = pfbm(wdq, (int)(bakeCtFreq * 4.0f + 0.5f), 2, 0.55, 17.7);
    float ctN = ctBase + bakeCtDetW * (ctFine - ctBase);   // 云型场 (秩映射 → 参考 R)
    float wbRaw = pfbm(wdq, (int)(bakeWbFreq + 0.5f), 2, 0.55, 77.7);  // 覆盖场 (→ 参考 B)
    // (#2865 Phase2-GT④) 通道与参考 weather_noise 对齐: **R=云型 / B=覆盖**
    // (消费端 cfWeatherFetch 读 v.r/v.b — 烘焙 RT 必须是 RGBA16F)。
    return float4(ctN, 0.0, wbRaw, 1.0);
}
