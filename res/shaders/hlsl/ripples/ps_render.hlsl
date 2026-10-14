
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
    // 风生微波参数: 环境 风力/风向/湍流 + 微风/声浪 叠加 → 定向毛细波
    float2 windDir;     // 合成风向单位向量 (图片UV空间, +v=下)
    float windAmp;      // 微波斜率幅值 (0=无风, ~0.06 满风)
    float turbAmp;      // 湍流调幅强度 0~2 (微波区域空间不均匀)
    float windPhase;    // 波相时间累积 (CPU 端帧率无关累积, 受阵风加速)
    float turbPhase;    // 湍流噪声时间 (噪声自身演化)
    float gustAmp;      // 阵风增强 0~1.5 (声浪→波浪移动加速+幅度增强)
    float edgeFade;     // 水面线框边缘融合 0~1 (#10112: 与海洋/天空同语义)
    float2 advUV;       // #10288 涟漪HF累计平流偏移 (offset 128, 与CBRender一致)
};
Texture2D sceneTex : register(t0);
Texture2D ripplesTex : register(t1);
Texture2D maskTex : register(t2);
SamplerState samp : register(s0);
SamplerState sampMask : register(s1);
struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
static const float PI = 3.141592653589793;

// 图片UV → 高度场UV: 各向异性映射, HF圆形传播→屏幕圆形
// asp<1(竖图): hu=u*asp, hv=v; asp>1(横图): hu=u, hv=v/asp
// dHyDsy = 1/stretch: 透视Y方向法线采样步长
float2 imageToHf(float2 s, float p, float asp,
                 out float tNear, out float rowHalf, out float dHyDsy, out float xMap) {
    float stretch = lerp(1.0, 8.0, p);
    tNear = s.y; rowHalf = 0.5; dHyDsy = 1.0 / stretch;
    if (asp < 1.0) { xMap = asp; return float2(s.x * asp, s.y); }
    else           { xMap = 1.0; dHyDsy /= asp; return float2(s.x, s.y / asp); }
}

float2 pixelToImageUV(float2 px) {
    float2 d = px - imageCenter;
    float lx = cosSin.x * d.x + cosSin.y * d.y;
    float ly = -cosSin.y * d.x + cosSin.x * d.y;
    return float2(lx / max(imageDisp.x, 1e-3) + 0.5,
                  ly / max(imageDisp.y, 1e-3) + 0.5);
}

float2 imageUVToScreenUV(float2 iuv) {
    float2 local = (iuv - 0.5) * imageDisp;
    float2 sp = imageCenter + float2(
        cosSin.x * local.x - cosSin.y * local.y,
        cosSin.y * local.x + cosSin.x * local.y);
    return sp / max(screenSize, float2(1, 1));
}

// ============================================================================
// 风生微波 (wind-induced capillary waves)
// 环境参数 风力/风向/湍流 + 微风/声浪 叠加 → 水面定向毛细波 (渲染层叠加).
// 高度场(交互/雨滴/声场冲击)保持不变; 微波因波长远小于高度场分辨率(256~1024
// texel vs 波长 ~1/80 UV), 在渲染像素级直接合成 — 与 PS4 生成的毛细波方案一致.
// ============================================================================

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

// 风微波法线偏移 (图片UV空间): 沿风向行波 2 octave + 湍流 fbm 调幅
// 返回值直接叠加到折射 offset (幅值 ~windAmp, 含湍流空间不均匀)
// 波长/相速随风速增大 — 低风细密微波, 大风(20+)=巨浪(长波长+快推进)
// domain warp + 双方向波列 — 波峰线弯曲干涉, 消除正交风向的平直亮条纹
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

float4 main(PS_IN i) : SV_Target {
    float4 plain = sceneTex.Sample(samp, i.uv);
    float2 iuv = pixelToImageUV(i.pos.xy);
    if (any(iuv < 0.0) || any(iuv > 1.0)) return plain;

    float m = 1.0;
    if (useMask > 0.5) {
        // #10112八轮: mip 链模糊 (与 ps_sky/ps_ocean 同语义) — mask 纹理带
        // 全 mip 链, 半径按实际分辨率换算 mip 级, SampleLevel 三线性 = 连续
        // box 滤波。ef=0: 1.5texel AA 基底 + band(0.30,0.70) 用满覆盖坡
        // (不露底图不锯齿); ef=1: 0.08 宽融合带下界 0 起渐入。
        // (旧 3-tap 横向窄模糊是 #10112 之前 CPU 覆盖度AA时代的遗留)
        float ef = saturate(edgeFade);
        float blurR = lerp(1.5 / 1024.0, 0.08, ef);
        uint mw, mh, mlv;
        maskTex.GetDimensions(0, mw, mh, mlv);
        float mip = log2(max(blurR * (float)mw, 1.0));
        m = maskTex.SampleLevel(sampMask, iuv, mip).r;
        m = smoothstep(lerp(0.30, 0.0, ef), lerp(0.70, 0.88, ef), m);
        if (m <= 0.0) return plain;
    }

    float p = saturate(perspective);
    float asp = max(aspect, 1e-4);
    float tNear = iuv.y, rowHalf = 0.5, dHyDsy = 1.0, xMap = 1.0;
    float2 hf = imageToHf(iuv, p, asp, tNear, rowHalf, dHyDsy, xMap);

    // #10288 平流=采样域偏移: HF 内容不动, 采样 -advUV (与 ps_ocean/vs_ocean_grid/
    // 注入端同源); samp 是 CLAMP → frac 手动回卷替代 saturate 钉边 (环流出界回卷),
    // 梯度 tap 同样回卷 (跨缝法线不断裂, 与 ocean 端 WRAP 采样语义一致)
    float2 ripplesCoord = hf - advUV;
    ripplesCoord -= floor(ripplesCoord);
    float2 dUx = float2(delta.x * xMap, 0);
    float2 dUy = float2(0, delta.y * max(dHyDsy, 1e-4));
    float height = ripplesTex.Sample(samp, ripplesCoord).r;
    float2 cX = ripplesCoord + dUx;  cX -= floor(cX);
    float2 cY = ripplesCoord + dUy;  cY -= floor(cY);
    float heightX = ripplesTex.Sample(samp, cX).r;
    float heightY = ripplesTex.Sample(samp, cY).r;
    float3 dxv = float3(delta.x * xMap, heightX - height, 0);
    float3 dyv = float3(0, heightY - height, delta.y * max(dHyDsy, 1e-4));
    float3 nrm = cross(dyv, dxv);
    float nlen = length(nrm);
    float2 offset = (nlen > 1e-8) ? (-nrm.xz / nlen) : float2(0, 0);
    // offset 在高度场空间, 转回图片UV空间
    if (asp < 1.0) offset.x /= max(asp, 1e-4);   // 竖图: hu=u*asp → du=dhu/asp
    else           offset.y *= asp;                // 横图: hv=v/asp → dv=dhv*asp
    offset *= lerp(1.0, lerp(0.30, 1.25, tNear), p);
    // 高度衰减: 触发点越高(顶部 iuv.y→1) 折射位移越弱
    // 系数 = 1 - (透视 * 高度), 高度 = 1 - iuv.y ∈ [0,1]
    // 必须在渲染着色器中衰减: dropAtImageUV 衰减 strength 无效(法线归一化抹掉强度差异)
    {
        float ht = 1.0 - iuv.y;  // 图片空间高度: 0=底部, 1=顶部
        float hCoef = 1.0 - p * ht;
        hCoef = max(hCoef, 0.1);  // 不完全归零
        offset *= hCoef;
    }
    // 风生微波: 叠加环境风(风力/风向/湍流)+微风/声浪的定向毛细波
    // 折射用全额 offset; 高光只取打折的微波分量 (全额会在波峰带
    // 形成大面积同向斜率 → 过亮条纹; 折射柔和扭曲是主要视觉, 高光宜克制)
    float2 windOff = windRippleOffset(iuv);
    offset += windOff;
    // 高光: 受光照方向/强度/环境光系数/全图亮度综合影响
    // 基准标定: lightStr=1, ambientCoef=1, ambientLum=0.5 → specScale=1.0 (当前效果)
    // 光照方向: 使用 lightDir (来自 roll/pitch), offset 是水面法线偏移
    // 高光法线 = 交互波全额 + 微波×0.5 (风浪高光=交互波的一半)
    float2 specNrm = offset - windOff * 0.5;
    float specDot = max(0.0, dot(specNrm, lightDir));
    float specular = pow(specDot, 4.0) * lerp(1.0, 0.40, p);
    // 高光强度 = 光照强度 × 环境抑制系数
    // 环境越亮(ambientCoef高、全图亮度高)→高光对比度低→高光减弱
    // 基准: lightStr=1, ambientCoef=1, ambientLum=0.5 → scale=1.0
    // ambientFactor = 1 / (1 + ambientCoef*ambientLum): 基准时=1/(1+0.5)=0.667
    // 补偿: ×1.5 使基准=1.0; ambientCoef=0或ambientLum=0时→1.5(增强); 两者都高时→减弱
    float ambientFactor = 1.5f / (1.0f + ambientCoef * ambientLum);
    specular *= lightStr * ambientFactor;

    float2 iuv2 = iuv + offset * perturbance;
    float4 bg = plain;
    bool sampleOk = all(iuv2 >= 0.0) && all(iuv2 <= 1.0);
    float m2 = 1.0;
    if (sampleOk && useMask > 0.5) {
        // 折射采样点门控: 单tap即可 (仅剔除mask外越界, AA由m完成)
        m2 = maskTex.Sample(sampMask, iuv2).r;
        sampleOk = m2 >= 0.5;
    }
    if (sampleOk)
        bg = sceneTex.Sample(samp, saturate(imageUVToScreenUV(iuv2)));

    float4 warped = float4(bg.rgb + specular * bg.a, bg.a);
    return lerp(plain, warped, m);
}
