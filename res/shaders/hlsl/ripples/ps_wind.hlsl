
// ============================================================================
// ripples/ps_wind.hlsl — 风生微波斜率场烘焙 (#2419)
// 原 ps_render.hlsl windRippleOffset 每像素程序化 (~72 hash + 8 sin / 屏幕
// 像素, 每执行帧全屏) → 烘焙到 RG16F 纹理 (1024², 图片UV域), 渲染层 1-tap
// 采样。ALU 成本从 屏幕px×120Hz 降为 1024²×30Hz (1080p 降 ~8×, 4K ~30×);
// 低特效必然开风微波(低档活水注入), 烘焙化收益最大 → 档位得以把高度场
// res 下限抬回 512 而不再牺牲交互波质量。
// 数学与 ps_render 旧版逐行等价 (湍流调幅/域扭曲/双波列/鱼鳞纹全保留);
// 1024² 对最高波数 k1*4.7≈343 周期/UV (ampN≈0.45 鱼鳞起始) Nyquist 安全。
// CB 复用 ps_render.hlsl 的 CBRender 布局 (烘焙与渲染共用同一 s_cb 上传,
// windDir 起始于 offset 96 — 前 96B 字段名/类型必须与 ps_render 完全一致)。
// ============================================================================
cbuffer CB : register(b0) {
    float2 delta;
    float2 containerRatio;
    float perturbance;
    float useMask;
    float2 imageCenter;
    float2 imageDisp;
    float2 cosSin;
    float perspective;
    float aspect;
    float2 screenSize;
    // 光照参数
    float2 lightDir;    // 光源 2D 方向 (已归一化), 来自 roll/pitch
    float lightStr;     // 光照强度 0~2
    float ambientCoef;  // 环境光系数 0~2
    float ambientLum;   // 全图平均亮度 0~1
    float3 _lightPad;
    // 风生微波参数 (offset 96 — 与 ps_render.hlsl/CBRender 严格一致)
    float2 windDir;     // 合成风向单位向量 (图片UV空间, +v=下)
    float windAmp;      // 微波斜率幅值 (0=无风, ~0.06 满风)
    float turbAmp;      // 湍流调幅强度 0~2 (微波区域空间不均匀)
    float windPhase;    // 波相时间累积 (CPU 端帧率无关累积, 受阵风加速)
    float turbPhase;    // 湍流噪声时间 (噪声自身演化)
    float gustAmp;      // 阵风增强 0~1.5 (声浪→波浪移动加速+幅度增强)
    float edgeFade;     // 水面线框边缘融合 0~1
    float2 advUV;       // #10288 涟漪HF累计平流偏移 (offset 128)
};
struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

// value noise (hash lattice + smoothstep 插值) — 3 octave fbm 调幅用
float wHash(float2 p) {
    return frac(sin(dot(p, float2(127.1, 311.7))) * 43758.5453123);
}
float wNoise(float2 p) {
    float2 i = floor(p), f = frac(p);
    f = f * f * (3.0 - 2.0 * f);
    float a = wHash(i);
    float b = wHash(i + float2(1, 0));
    float c = wHash(i + float2(0, 1));
    float d = wHash(i + float2(1, 1));
    return lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
}
float wFbm(float2 p) {
    float v = 0.0, a = 0.5;
    for (int i = 0; i < 3; i++) {
        v += a * wNoise(p);
        p = p * 2.03 + float2(11.7, 27.3);
        a *= 0.5;
    }
    return v; // ~[0, 0.875], 均值~0.44
}

// 行波相位: 沿风向坐标×波数 - 时间项 (波数越低/速度越高 → 波峰推进越快)
float dPhase(float k, float2 dir, float2 uv, float t, float spd) {
    return dot(uv, dir) * k * 6.2831853 - t * spd;
}

// 风微波法线偏移 (图片UV空间) — 逐行等价 ps_render 旧版 windRippleOffset
float2 windRippleOffset(float2 iuv) {
    if (windAmp <= 1e-5) return float2(0, 0);
    // 风速→波长: amp 0→0.9 映射 波数 110→28 周期 (低风毛细波, 大风涌浪)
    float ampN = saturate(windAmp / 0.9);           // 归一化风力 0~1
    float k1 = lerp(110.0, 28.0, ampN);             // 主波长数 (1/k UV)
    float k2 = k1 * 2.2;                            // 细波层
    // 湍流调制: 低频 fbm 随风漂移+自身演化 → 波面强弱区域不均匀 (风浪的阵风带)
    float2 tUv = iuv * 2.6 + windDir * windPhase * 0.35;
    float turb = wFbm(tUv + float2(0, turbPhase * 0.18));
    float mod1 = 1.0 - turbAmp * 0.55 + turbAmp * 1.3 * turb; // 均值≈1, 湍流大→起伏大
    mod1 = max(mod1, 0.15);                                    // 不反相 (不出现逆风波)
    // 阵风 (声浪): 幅度增强 + 相位加速由 CPU 端 windPhase 步进加速实现 → 波浪移动更明显
    float amp = windAmp * mod1 * (1.0 + gustAmp * 0.5);
    float ph = windPhase;
    // 相速度随风速增大: 低风缓移, 大风急推 (涌浪感)
    float spd1 = lerp(2.0, 6.5, ampN);
    // domain warp: 相位场低频噪声扰动 → 波峰线弯曲 (~0.8 主波长:
    // 足够打破平直栅纹, 又保持行波推进方向感)
    float2 wq = iuv * 3.5;
    float2 warp = float2(wFbm(wq + float2(0.0, turbPhase * 0.11)),
                         wFbm(wq + float2(5.2, 1.7 + turbPhase * 0.13))) - 0.44;
    float2 wuv = iuv + warp * (0.8 / k1);
    // 双方向波列 (主向 + 偏转18°): 干涉使等相位线交叉弯曲 (海面真实风浪多向叠加)
    const float ca = 0.9515, sa = 0.3048; // cos/sin(17.5°)
    float2 dirB = float2(windDir.x * ca - windDir.y * sa,
                         windDir.x * sa + windDir.y * ca);
    float w1  = sin(dPhase(k1, windDir, wuv, ph, spd1));                       // 主波列
    float w1b = sin(dPhase(k1 * 1.15, dirB, wuv, ph, spd1 * 0.85) + 1.7);      // 偏转波列
    float w2  = sin(dPhase(k2, windDir, wuv, ph, spd1 * 1.6) + wNoise(iuv * 9.0) * 2.7); // 细波(相位抖动)
    // 鱼鳞纹: 高频交叉短峰波列 (±35°), 风力>3 (ampN>0.45) 逐渐显现,
    // 层层叠叠的细碎波鳞 — 大风海面短峰波(short-crested)特征
    float chop = saturate((ampN - 0.45) / 0.55);   // 0~1, 风3级起, 风满时1
    float w5 = 0.0;
    if (chop > 0.01) {
        const float c35 = 0.8192, s35 = 0.5736;    // cos/sin(35°)
        float2 dirC = float2(windDir.x * c35 - windDir.y * s35,
                             windDir.x * s35 + windDir.y * c35);   // +35°
        float2 dirD = float2(windDir.x * c35 + windDir.y * s35,
                             -windDir.x * s35 + windDir.y * c35);  // -35°
        float w3 = sin(dPhase(k1 * 3.6, dirC, wuv, ph, spd1 * 1.45) + 2.3
                       + wNoise(iuv * 13.0) * 1.9);
        float w4 = sin(dPhase(k1 * 4.7, dirD, wuv, ph, spd1 * 1.7) + 4.1
                       + wNoise(iuv * 17.0 + 7.7) * 1.9);
        w5 = (w3 + w4) * 0.5 * chop;               // 交叉波鳞 (相位抖动去规则纹)
    }
    float slope = (0.62 * w1 + 0.38 * w1b + 0.55 * w2 + 0.75 * w5) * 0.62 * amp;
    // 斜率方向 = 风向 (波面沿风向倾斜); 交叉扰动: 细微垂直分量增加自然感
    float2 cross = float2(-windDir.y, windDir.x) * (w2 + w5) * 0.15 * amp;
    return windDir * slope + cross;
}

// 烘焙输出: RG16F = 折射 offset 向量 (图片UV空间)。
// half 精度: offset |v|≤~1.7, 量化步 ~1e-3 → ×perturbance(0.03) 后位移误差
// ~3e-5 UV (<0.05px@1080p) — 视觉不可分辨。
float4 main(PS_IN i) : SV_Target {
    float2 off = (windAmp <= 1e-5) ? float2(0, 0) : windRippleOffset(i.uv);
    return float4(off, 0.0, 1.0);
}
