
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
    float hdrOut;       // #2564: 1=主RT线性光 (高光加法感知匹配系数)
    float2 _pad2;       // 对齐补齐 (原 _lightPad 槽, 布局不变)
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
Texture2D windTex : register(t3);   // #2419 风微波烘焙 RG16F (图片UV域 1:1)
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
// 风生微波 (#2419): 原本每像素程序化 (~72 hash + 8 sin, 全屏 ALU 大头) →
// 迁移至 ps_wind.hlsl 烘焙 RG16F 纹理 (1024², 30Hz 重烘, 图片UV域 1:1),
// 本 pass 仅 1-tap 采样 — 视觉逐行等价 (湍流/域扭曲/双波列/鱼鳞纹全保留)。
// ============================================================================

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
        // #2988: mask 是二值实心多边形 (CPU 栅格化无模糊), mip 融合带会把水波
        // 画到岸线外 = "水波超出水面mask范围"; 用 mip0 硬覆盖 (双线性自带
        // 1-texel AA) 封顶 → 融合带只向内, mask 外恒等输出。
        m = min(m, maskTex.SampleLevel(sampMask, iuv, 0.0).r);
        if (m <= 0.0) return plain;
    }

    float p = saturate(perspective);
    float asp = max(aspect, 1e-4);
    float tNear = iuv.y, rowHalf = 0.5, dHyDsy = 1.0, xMap = 1.0;
    float2 hf = imageToHf(iuv, p, asp, tNear, rowHalf, dHyDsy, xMap);

    // #2518: 2D 路径停用 #10288/#2209 域平流 — HF 内容(交互波)非周期, 环面回卷
    // (frac) 在缝合线处高度场内容不连续 → 竖直折射"分割线"(随 advUV 缓移,
    // 与档位无关; 风主 2026-10-30 报告)。HF 域平流只对周期内容(ocean FFT 域)
    // 无缝; 2D 交互波改为不随水流漂移(波自身传播/衰减不受影响)。advUV 字段
    // 保留于 CB (布局不动, 注入端补偿仍自洽: advUV 恒为消费值)。
    float2 ripplesCoord = hf;
    float2 dUx = float2(delta.x * xMap, 0);
    float2 dUy = float2(0, delta.y * max(dHyDsy, 1e-4));
    float height = ripplesTex.Sample(samp, ripplesCoord).r;
    float heightX = ripplesTex.Sample(samp, ripplesCoord + dUx).r;
    float heightY = ripplesTex.Sample(samp, ripplesCoord + dUy).r;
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
    // #2419: 程序化(72hash/px)已烘焙化 — 1-tap 采样 RG16F (windAmp=0 时
    // CPU 端已归零, uniform 分支直接跳过采样)
    float2 windOff = (windAmp > 1e-5) ? windTex.Sample(samp, iuv).xy
                                      : float2(0.0, 0.0);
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
    // #2514 风主令: 2D水波高光亮度上限减半 (低中高全档, 此PS共用)
    specular *= 0.5 * lightStr * ambientFactor;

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

    float4 warped;
    if (hdrOut > 0.5) {
        // (#2564) HDR: 主RT线性光 — 高光加法感知匹配: 旧加法 s=specular·a
        // 发生在显示域(disp+s); 线性域等价 = lin + 2.2·s·lin^(1.2/2.2)
        // (lin=disp^2.2 → (disp+s)^2.2 ≈ lin + 2.2·disp^1.2·s, 一阶泰勒;
        //  disp^1.2 = lin^(1.2/2.2))
        float3 specAdd = specular * bg.a * 2.2
                       * pow(max(bg.rgb, float3(1e-5, 1e-5, 1e-5)), 1.2/2.2);
        warped = float4(bg.rgb + specAdd, bg.a);
    } else {
        warped = float4(bg.rgb + specular * bg.a, bg.a);
    }
    return lerp(plain, warped, m);
}
