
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

float4 main(PS_IN i) : SV_Target {
    float4 plain = sceneTex.Sample(samp, i.uv);
    float2 iuv = pixelToImageUV(i.pos.xy);
    if (any(iuv < 0.0) || any(iuv > 1.0)) return plain;

    float m = 1.0;
    if (useMask > 0.5) {
        m = maskTex.Sample(sampMask, iuv).r;
        if (m < 0.25) return plain;
    }

    float p = saturate(perspective);
    float asp = max(aspect, 1e-4);
    float tNear = iuv.y, rowHalf = 0.5, dHyDsy = 1.0, xMap = 1.0;
    float2 hf = imageToHf(iuv, p, asp, tNear, rowHalf, dHyDsy, xMap);

    float2 ripplesCoord = saturate(hf);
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
    // 高光: 受光照方向/强度/环境光系数/全图亮度综合影响
    // 基准标定: lightStr=1, ambientCoef=1, ambientLum=0.5 → specScale=1.0 (当前效果)
    // 光照方向: 使用 lightDir (来自 roll/pitch), offset 是水面法线偏移
    float specDot = max(0.0, dot(offset, lightDir));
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
        m2 = maskTex.Sample(sampMask, iuv2).r;
        sampleOk = m2 >= 0.25;
    }
    if (sampleOk)
        bg = sceneTex.Sample(samp, saturate(imageUVToScreenUV(iuv2)));

    float4 warped = float4(bg.rgb + specular * bg.a, bg.a);
    return lerp(plain, warped, m);
}
