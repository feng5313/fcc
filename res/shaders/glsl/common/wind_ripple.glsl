// ============================================================================
// glsl/common/wind_ripple.glsl — 风生微波折射公共库 (#1797 shader去重)
// 同源: vs_particle_mesh(rippleHash/Noise/Fbm/DPhase + windRippleOffset)
//       / fs_particle_mesh(r14Hash/Noise/Fbm/Phase + r14WindRipple) 统一
// (数学等价性已逐字符验证; HLSL同源版 ripples/ps_render.hlsl 因语言不同未合并)。
// #1652/#1699R14: 与背景水波(dx11ripples)同源 — 风向/风力/湍流驱动的程序化波列。
// ============================================================================
float rippleHash(vec2 p){ return fract(sin(dot(p, vec2(127.1, 311.7))) * 43758.5453123); }
float rippleNoise(vec2 p){
    vec2 i = floor(p), f = fract(p);
    f = f * f * (3.0 - 2.0 * f);
    float a = rippleHash(i);
    float b = rippleHash(i + vec2(1, 0));
    float c = rippleHash(i + vec2(0, 1));
    float d = rippleHash(i + vec2(1, 1));
    return mix(mix(a, b, f.x), mix(c, d, f.x), f.y);
}
float rippleFbm(vec2 p){
    float v = 0.0, a = 0.5;
    for(int i = 0; i < 3; i++){ v += a * rippleNoise(p); p = p * 2.03 + vec2(11.7, 27.3); a *= 0.5; }
    return v;
}
float rippleDPhase(float k, vec2 dir, vec2 uv, float t, float spd){
    return dot(uv, dir) * k * 6.2831853 - t * spd;
}
// 风微波偏移统一版 (图片UV空间): 沿风向行波 2 octave + 湍流 fbm 调幅
// 返回 vec3(offset.xy, slope): offset与背景ps_render同量纲(图片UV斜率),
// 供折射采样位移; slope>0=波峰面(焦散亮带相位), 随windPhase推进扫过=波光流动。
//   w  = (dirX, dirY, amp)
//   tw = (turbAmp, windPhase, turbPhase, gustAmp)
// #7831: 波长/相速随风速增大 — 低风细密微波, 大风(20+)=巨浪(长波长+快推进)
// #7834: domain warp + 双方向波列 — 波峰线弯曲干涉, 消除正交风向的平直亮条纹
// #7836 鱼鳞纹: 大风短峰交叉波列 (风力>3逐渐显现)
vec3 windRippleVec(vec2 iuv, vec3 w /*dirX,dirY,amp*/, vec4 tw /*turbAmp,windPhase,turbPhase,gustAmp*/){
    if(w.z <= 1e-5) return vec3(0.0);
    vec2 windDir = w.xy;
    float turbAmp = tw.x, windPhase = tw.y, turbPhase = tw.z, gustAmp = tw.w;
    float ampN = clamp(w.z / 0.9, 0.0, 1.0);        // 归一化风力 0~1
    float k1 = mix(110.0, 28.0, ampN);              // 主波长数 (低风毛细波→大风涌浪)
    float k2 = k1 * 2.2;                            // 细波层
    // 湍流调制: 波面强弱区域不均匀 (风浪的阵风带)
    vec2 tUv = iuv * 2.6 + windDir * windPhase * 0.35;
    float turb = rippleFbm(tUv + vec2(0.0, turbPhase * 0.18));
    float mod1 = 1.0 - turbAmp * 0.55 + turbAmp * 1.3 * turb;
    mod1 = max(mod1, 0.15);
    float amp = w.z * mod1 * (1.0 + gustAmp * 0.5); // 阵风: 幅度增强
    float ph = windPhase;
    float spd1 = mix(2.0, 6.5, ampN);               // 相速度随风速增大
    // #7834 domain warp: 波峰线弯曲消除平直栅纹
    vec2 wq = iuv * 3.5;
    vec2 warp = vec2(rippleFbm(wq + vec2(0.0, turbPhase * 0.11)),
                     rippleFbm(wq + vec2(5.2, 1.7 + turbPhase * 0.13))) - 0.44;
    vec2 wuv = iuv + warp * (0.8 / k1);
    const float ca = 0.9515, sa = 0.3048;           // cos/sin(17.5°) 双方向波列干涉
    vec2 dirB = vec2(windDir.x * ca - windDir.y * sa,
                     windDir.x * sa + windDir.y * ca);
    float w1  = sin(rippleDPhase(k1, windDir, wuv, ph, spd1));
    float w1b = sin(rippleDPhase(k1 * 1.15, dirB, wuv, ph, spd1 * 0.85) + 1.7);
    float w2  = sin(rippleDPhase(k2, windDir, wuv, ph, spd1 * 1.6) + rippleNoise(iuv * 9.0) * 2.7);
    // #7836 鱼鳞纹: 大风短峰交叉波列 (风力>3逐渐显现)
    float chop = clamp((ampN - 0.45) / 0.55, 0.0, 1.0);
    float w5 = 0.0;
    if(chop > 0.01){
        const float c35 = 0.8192, s35 = 0.5736;     // ±35°
        vec2 dirC = vec2(windDir.x * c35 - windDir.y * s35,
                         windDir.x * s35 + windDir.y * c35);
        vec2 dirD = vec2(windDir.x * c35 + windDir.y * s35,
                         -windDir.x * s35 + windDir.y * c35);
        float w3 = sin(rippleDPhase(k1 * 3.6, dirC, wuv, ph, spd1 * 1.45) + 2.3
                       + rippleNoise(iuv * 13.0) * 1.9);
        float w4 = sin(rippleDPhase(k1 * 4.7, dirD, wuv, ph, spd1 * 1.7) + 4.1
                       + rippleNoise(iuv * 17.0 + 7.7) * 1.9);
        w5 = (w3 + w4) * 0.5 * chop;
    }
    float slope = (0.62 * w1 + 0.38 * w1b + 0.55 * w2 + 0.75 * w5) * 0.62 * amp;
    vec2 crossV = vec2(-windDir.y, windDir.x) * (w2 + w5) * 0.15 * amp;
    return vec3(windDir * slope + crossV, slope);
}
