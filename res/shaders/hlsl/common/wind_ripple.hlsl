// ============================================================================
// hlsl/common/wind_ripple.hlsl — 风生微波折射公共库 (DX11译自 glsl/common/wind_ripple.glsl)
// 同源: vs_particle_mesh(rippleHash/Noise/Fbm/DPhase + windRippleOffset)
//       / fs_particle_mesh(r14Hash/Noise/Fbm/Phase + r14WindRipple) 统一
// (数学等价性已逐字符验证; HLSL同源版 ripples/ps_render.hlsl 因语言不同未合并)。
// 与背景水波(dx11ripples)同源 — 风向/风力/湍流驱动的程序化波列。
// ============================================================================
float rippleHash(float2 p){ return frac(sin(dot(p, float2(127.1, 311.7))) * 43758.5453123); }
float rippleNoise(float2 p){
    float2 i = floor(p), f = frac(p);
    f = f * f * (3.0 - 2.0 * f);
    float a = rippleHash(i);
    float b = rippleHash(i + float2(1, 0));
    float c = rippleHash(i + float2(0, 1));
    float d = rippleHash(i + float2(1, 1));
    return lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);
}
float rippleFbm(float2 p){
    float v = 0.0, a = 0.5;
    for(int i = 0; i < 3; i++){ v += a * rippleNoise(p); p = p * 2.03 + float2(11.7, 27.3); a *= 0.5; }
    return v;
}
float rippleDPhase(float k, float2 dir, float2 uv, float t, float spd){
    return dot(uv, dir) * k * 6.2831853 - t * spd;
}
float2 rippleRot2(float2 d, float c, float s){ return float2(d.x*c-d.y*s, d.x*s+d.y*c); }
// 单波列: 斑块断续包络 × sin(相位+抖动); pk 复用为相位抖动 (省一次噪声)
float rippleLayer(float k, float2 dir, float2 wuv, float t, float spd, float a, float pfq, float seed, float jitK){
    if(a <= 0.01) return 0.0;
    float pk = smoothstep(0.38, 0.82, rippleNoise(wuv*pfq + float2(seed, t*0.13)));
    return a * (0.45 + 0.52*pk) * sin(rippleDPhase(k, dir, wuv, t, spd) + pk*jitK);
}
// 风微波偏移统一版 (图片UV空间): 短峰波列合成 — #3129 与 ripples/ps_wind.hlsl 同源
// (旧版单一方向平面波列 = 均匀平行直条纹 + 微风波纹过细, 风主令 #15859)
//   · 局部风向缓转场(±~34°) → 波峰线走向随位置变化, 条纹不再平行
//   · 斑块断续包络 → 波峰线短碎不贯穿; 波长加宽 k1 52→20 (旧 110→28)
//   · hash/sin 成本与旧版持平 (2 fbm + 6 noise + 4 sin) — 逐像素消费者敏感
// #15876风主令: 波幅=w.z(恒定风线性), tw.x=turbAmp=随机扰动比例(间歇风线性) —
//   偏转角/弯曲/相位抖动随 turbK 增强, 幅度不受间歇风影响
// 返回 float3(offset.xy, slope): offset与背景ps_render同量纲(图片UV斜率),
// 供折射采样位移; slope>0=波峰面(焦散亮带相位), 随windPhase推进扫过=波光流动。
//   w  = (dirX, dirY, amp)
//   tw = (turbAmp, windPhase, turbPhase, gustAmp)
float3 windRippleVec(float2 iuv, float3 w /*dirX,dirY,amp*/, float4 tw /*turbAmp,windPhase,turbPhase,gustAmp*/){
    if(w.z <= 1e-5) return float3(0.0, 0.0, 0.0);
    float2 windDir = w.xy;
    float turbAmp = tw.x, windPhase = tw.y, turbPhase = tw.z, gustAmp = tw.w;
    float ampN = clamp(w.z / 0.9, 0.0, 1.0);        // 归一化风力 0~1
    float k1 = lerp(52.0, 20.0, ampN);              // 主波长数 (低风轻波→大风涌浪)
    float turbK = clamp(turbAmp, 0.0, 1.0);         // 随机扰动比例 0~1 (turbAmp 0~2)
    // 局部风向缓转: 等相位线走向随位置变化 (消除平行条纹根因; 随扰动加宽)
    float ang = (rippleFbm(iuv * 1.7 + float2(3.1, turbPhase * 0.08)) - 0.44) * (1.25 + 0.9 * turbK);
    float2 baseDir = rippleRot2(windDir, cos(ang), sin(ang));
    // 湍流调制: 波面强弱区域不均匀 (风浪的阵风带)
    float2 tUv = iuv * 2.6 + windDir * windPhase * 0.35;
    float turb = rippleFbm(tUv + float2(0.0, turbPhase * 0.18));
    float mod1 = max(1.0 - turbAmp * 0.55 + turbAmp * 1.3 * turb, 0.15);
    float amp = w.z * mod1 * (1.0 + gustAmp * 0.5); // 阵风: 幅度增强
    float spd1 = lerp(2.0, 6.5, ampN);              // 相速度随风速增大
    // domain warp: 波峰线弯曲 (基础~1.2 主波长, 随扰动加宽)
    float2 wq = iuv * 2.6;
    float2 warp = float2(rippleNoise(wq + float2(0.0, turbPhase * 0.11)),
                         rippleNoise(wq + float2(5.2, 1.7 + turbPhase * 0.13))) - 0.44;
    float2 wuv = iuv + warp * ((1.2 + 0.8 * turbK) / k1);
    // 鱼鳞纹: 高频短峰波列 (风力>3逐渐显现)
    float chop = clamp((ampN - 0.40) / 0.60, 0.0, 1.0);
    float jitK = 1.6 + 1.6 * turbK;                 // 相位抖动随扰动比例增强
    // #15876: 鱼鳞列加入时归一总波幅 → rms位移严格∝w.z(恒定风线性)
    const float base2 = 0.88 * 0.88 + 0.60 * 0.60 + 0.66 * 0.66;
    float chopA = 0.95 * chop;
    float norm = sqrt(base2 / (base2 + chopA * chopA));
    // 四波列: 方向围绕局部风向散布 (0°/+24°/-28°/+48°), 各自斑块包络+相位抖动
    float tot = (rippleLayer(k1 * 1.0, baseDir, wuv, windPhase, spd1 * 1.0, 0.88, 3.8, 0.0, jitK)
              + rippleLayer(k1 * 1.35, rippleRot2(baseDir, 0.912, 0.417), wuv, windPhase, spd1 * 0.8, 0.60, 4.36, 2.94, jitK)
              + rippleLayer(k1 * 2.6, rippleRot2(baseDir, 0.882, -0.470), wuv, windPhase, spd1 * 1.5, 0.66, 6.36, -3.43, jitK)
              + rippleLayer(k1 * 4.2, rippleRot2(baseDir, 0.673, 0.740), wuv, windPhase, spd1 * 1.8, chopA, 8.92, 5.88, jitK)) * norm;
    float slope = tot * 0.62 * amp;
    float crossV = tot * 0.18 * amp;                // 垂直风向分量: 增加自然感
    return float3(windDir * slope + float2(-windDir.y, windDir.x) * crossV, slope);
}
