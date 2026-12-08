
// ============================================================================
// ripples/ps_wind.hlsl — 风生微波斜率场烘焙 (#2419)
// 原 ps_render.hlsl windRippleOffset 每像素程序化 (~72 hash + 8 sin / 屏幕
// 像素, 每执行帧全屏) → 烘焙到 RG16F 纹理 (1024², 图片UV域), 渲染层 1-tap
// 采样。ALU 成本从 屏幕px×120Hz 降为 1024²×30Hz (1080p 降 ~8×, 4K ~30×);
// 低特效必然开风微波(低档活水注入), 烘焙化收益最大 → 档位得以把高度场
// res 下限抬回 512 而不再牺牲交互波质量。
// #3129 形态重写 (#15859 风主令: 波纹太细/太规律/均匀平行垂直条纹):
// 局部风向缓转场 + 斑块断续包络 + 波长加宽; 湍流调幅/域扭曲/鱼鳞纹语义保留。
// 1024² 对最高波数 k1*4.2=218 周期/UV Nyquist 安全 (旧版 k1*4.7≈343)。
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

float2 rot2(float2 d, float c, float s) { return float2(d.x * c - d.y * s, d.x * s + d.y * c); }

// 单波列: 斑块断续包络 × sin(相位+抖动); pk 同时作相位抖动 (省一次噪声采样)
// pfq=斑块场频率, seed=该列的噪声相位种子 (各列斑块互不重合), jitK=抖动幅度
float waveLayer(float k, float2 dir, float2 wuv, float t, float spd,
                float a, float pfq, float seed, float jitK) {
    if (a <= 0.01) return 0.0;
    float pk = smoothstep(0.38, 0.82, wNoise(wuv * pfq + float2(seed, t * 0.13)));
    return a * (0.45 + 0.52 * pk) * sin(dPhase(k, dir, wuv, t, spd) + pk * jitK);
}

// 风微波法线偏移 (图片UV空间) — #3129 短峰波列合成 (旧版单一方向平面波列
// = 均匀平行直条纹 + 微风波长过细, 风主令 #15859)
//   · 局部风向缓转场: 等相位线走向随位置变化 (±~34°) → 条纹不再平行
//   · 斑块断续包络 (patch): 每列只在部分区域出现 → 波峰线短碎、不贯穿全图
//   · 波长加宽: k1 52→20 (旧 110→28); 细波改由多方向散布列承担
//   · hash/sin 成本与旧版持平 (2 fbm + 6 noise + 4 sin)
// #15876风主令: 波幅=windAmp(恒定风线性), turbAmp=随机扰动比例(间歇风线性) —
//   偏转角/弯曲/相位抖动随 turbK 增强, 幅度不受间歇风影响
float2 windRippleOffset(float2 iuv) {
    if (windAmp <= 1e-5) return float2(0, 0);
    float ampN = saturate(windAmp / 0.9);           // 归一化风力 0~1
    float k1 = lerp(52.0, 20.0, ampN);              // 主波长数 (低风轻波→大风涌浪)
    float turbK = saturate(turbAmp);                // 随机扰动比例 0~1 (turbAmp 0~2)
    // 局部风向: 低频噪声缓转 ±~34° (+扰动比例再至±~58°) = 消除平行条纹根因
    float ang = (wFbm(iuv * 1.7 + float2(3.1, turbPhase * 0.08)) - 0.44) * (1.25 + 0.9 * turbK);
    float2 baseDir = rot2(windDir, cos(ang), sin(ang));
    // 湍流调制: 低频 fbm 随风漂移+自身演化 → 波面强弱区域不均匀 (风浪的阵风带)
    float2 tUv = iuv * 2.6 + windDir * windPhase * 0.35;
    float turb = wFbm(tUv + float2(0, turbPhase * 0.18));
    float mod1 = max(1.0 - turbAmp * 0.55 + turbAmp * 1.3 * turb, 0.15); // 不反相
    // 阵风 (声浪): 幅度增强 + 相位加速由 CPU 端 windPhase 步进加速实现
    float amp = windAmp * mod1 * (1.0 + gustAmp * 0.5);
    float spd1 = lerp(2.0, 6.5, ampN);              // 相速度随风速增大 (涌浪感)
    // domain warp: 相位场低频噪声扰动 → 波峰线弯曲 (基础~1.2 主波长, 随扰动加宽)
    float2 wq = iuv * 2.6;
    float2 warp = float2(wNoise(wq + float2(0.0, turbPhase * 0.11)),
                         wNoise(wq + float2(5.2, 1.7 + turbPhase * 0.13))) - 0.44;
    float2 wuv = iuv + warp * ((1.2 + 0.8 * turbK) / k1);
    // 鱼鳞纹: 高频短峰波列, 风力>3 (ampN>0.40) 逐渐显现 (大风短峰波特征)
    float chop = saturate((ampN - 0.40) / 0.60);
    float jitK = 1.6 + 1.6 * turbK;                 // 相位抖动随扰动比例增强
    // #15876: 鱼鳞列加入时归一总波幅 → rms位移严格∝windAmp(恒定风线性),
    //   大风只是增加方向层次而非整体扭曲程度
    const float base2 = 0.88 * 0.88 + 0.60 * 0.60 + 0.66 * 0.66;
    float chopA = 0.95 * chop;
    float norm = sqrt(base2 / (base2 + chopA * chopA));
    // 四波列: 方向围绕局部风向散布 (0°/+24°/-28°/+48°), 各自斑块包络+相位抖动
    float tot = (waveLayer(k1 * 1.0, baseDir, wuv, windPhase, spd1 * 1.0,
                           0.88, 3.8, 0.0, jitK)
              + waveLayer(k1 * 1.35, rot2(baseDir, 0.912, 0.417), wuv, windPhase,
                          spd1 * 0.8, 0.60, 4.36, 2.94, jitK)
              + waveLayer(k1 * 2.6, rot2(baseDir, 0.882, -0.470), wuv, windPhase,
                          spd1 * 1.5, 0.66, 6.36, -3.43, jitK)
              + waveLayer(k1 * 4.2, rot2(baseDir, 0.673, 0.740), wuv, windPhase,
                          spd1 * 1.8, chopA, 8.92, 5.88, jitK)) * norm;
    float slope = tot * 0.62 * amp;
    // 斜率方向 = 风向 (波面沿风向倾斜); 垂直分量增加自然感
    float cross = tot * 0.18 * amp;
    return windDir * slope + float2(-windDir.y, windDir.x) * cross;
}

// 烘焙输出: RG16F = 折射 offset 向量 (图片UV空间)。
// half 精度: offset |v|≤~1.7, 量化步 ~1e-3 → ×perturbance(0.03) 后位移误差
// ~3e-5 UV (<0.05px@1080p) — 视觉不可分辨。
float4 main(PS_IN i) : SV_Target {
    float2 off = (windAmp <= 1e-5) ? float2(0, 0) : windRippleOffset(i.uv);
    return float4(off, 0.0, 1.0);
}
