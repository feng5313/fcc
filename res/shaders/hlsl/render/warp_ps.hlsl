// (#2735任务4) 线框编辑纯GPU像素变形: MLS相似逆映射重采样 + 多边形SDF羽化蒙版
// 单quad覆盖全图层RT, ps内: 图层本地→画布→蒙版裁贴强度→逆映射→采样快照→premult
// over合成。RT=图层纹理, t0=会话起始GPU快照(已premulTexture预乘化: 预乘域
// bilinear颜色纯净, 半透明边缘AA只衰减alpha不混入透明邻域颜色)。
// 底(基线@p)与面(变形源@s)均采样自同一快照 → 每帧整帧重算零累积。
// cbuffer前7个float4与BrushCB布局对齐(复用brush_vs.hlsl做NDC变换, VS只读wpDim.zw)。
cbuffer WarpCB : register(b0) {
    float4 wpMeta;     // anchorCount, useSim, feather, polyCount
    float4 wpPad0;
    float4 wpDim;      // texW, texH, invTexW, invTexH
    float4 wpPad1;
    float4 wpPad2;
    float4 wpPad3;
    float4 wpPad4;
    float4 wpSim;      // cSx, cSy, cDx, cDy (相似变换中心)
    float4 wpSim2;     // k, cosA, sinA, pad
    float4 wpL2Ca;     // local→canvas 行0: a00, a01, tx, 0
    float4 wpL2Cb;     // local→canvas 行1: a10, a11, ty, 0
    float4 wpC2La;     // canvas→local 行0: b00, b01, tx, 0
    float4 wpC2Lb;     // canvas→local 行1: b10, b11, ty, 0
    float4 wpPolyOld[64]; // 旧线框多边形采样点(画布像素, 闭合)
    float4 wpPolyNew[64]; // 新线框多边形采样点(画布像素, 闭合)
    float4 wpAD[64];   // 新锚点(画布像素) — MLS的P
    float4 wpAS[64];   // 旧锚点(画布像素) — MLS的Q
};
Texture2D warpTex : register(t0);
SamplerState warpSamp : register(s0);
struct PS_IN { float4 pos : SV_POSITION; float2 corner : TEXCOORD0; float dabSeed : TEXCOORD1; };

// 多边形有符号距离(IQ法): p=画布像素, 闭合多边形wpPoly[0..count)
float polySDF(float4 poly[64], float2 p, int count) {
    float d = 1e9;
    bool inside = false;
    int j = count - 1;
    [loop] for (int i = 0; i < count; i++) {
        float2 a = poly[i].xy, b = poly[j].xy;
        float2 ab = b - a, ap = p - a;
        float t = saturate(dot(ap, ab) / max(dot(ab, ab), 1e-6));
        d = min(d, length(p - (a + t * ab)));
        if ((a.y > p.y) != (b.y > p.y)) {
            float xi = a.x + (p.y - a.y) / (b.y - a.y) * (b.x - a.x);
            if (p.x < xi) inside = !inside;
        }
        j = i;
    }
    return inside ? -d : d;
}

// 蒙版强度: 内1外0, 边界±feather/2带内过渡(对齐CPU featherSelection高斯sigma=f/2)
float polyStrength(float4 poly[64], float2 p, int count, float feather) {
    return saturate(0.5 - polySDF(poly, p, count) / max(feather, 0.5));
}

// MLS相似变形逆映射: q(新空间画布像素)→源画布像素 (与warpMlsSim语义一致: P=新D, Q=旧S)
float2 warpInv(float2 q) {
    if (wpMeta.y > 0.5) { // 相似快路径
        float2 d = q - wpSim.zw;
        float ir = 1.0 / wpSim2.x;
        return wpSim.xy + ir * float2(wpSim2.y * d.x + wpSim2.z * d.y,
                                     -wpSim2.z * d.x + wpSim2.y * d.y);
    }
    int n = (int)wpMeta.x;
    float W = 0, mux = 0, muy = 0, mqx = 0, mqy = 0;
    [loop] for (int i = 0; i < n; i++) {
        float2 dv = q - wpAD[i].xy;
        float w = 1.0 / (dot(dv, dv) + 0.25);
        W += w;
        mux += w * wpAD[i].x; muy += w * wpAD[i].y;
        mqx += w * wpAS[i].x; mqy += w * wpAS[i].y;
    }
    if (W < 1e-12) return q;
    float iW = 1.0 / W;
    mux *= iW; muy *= iW; mqx *= iW; mqy *= iW;
    float nr = 0, ni = 0, den = 0;
    [loop] for (int i = 0; i < n; i++) {
        float2 dv = q - wpAD[i].xy;
        float w = 1.0 / (dot(dv, dv) + 0.25);
        float2 pv = wpAD[i].xy - float2(mux, muy);
        float2 qv = wpAS[i].xy - float2(mqx, mqy);
        nr += w * (qv.x * pv.x + qv.y * pv.y);
        ni += w * (qv.y * pv.x - qv.x * pv.y);
        den += w * dot(pv, pv);
    }
    if (den < 1e-9) return q;
    float kr = nr / den, ki = ni / den;
    float2 v = q - float2(mux, muy);
    return float2(mqx + kr * v.x - ki * v.y, mqy + ki * v.x + kr * v.y);
}

float4 main(PS_IN i) : SV_Target {
    float2 pLocal = i.pos.xy;
    float2 invT = float2(wpDim.z, wpDim.w);
    float2 pCanvas = float2(dot(wpL2Ca.xy, pLocal) + wpL2Ca.z,
                            dot(wpL2Cb.xy, pLocal) + wpL2Cb.z);
    int pc = (int)wpMeta.w;
    float feather = wpMeta.z;
    float aCut = polyStrength(wpPolyOld, pCanvas, pc, feather);
    float aPlace = polyStrength(wpPolyNew, pCanvas, pc, feather);
    if (aCut <= 0.001 && aPlace <= 0.001) discard;
    // 基线采样: 目标p与源s均取自会话起始快照 — 每帧从快照整帧重算,
    // 拖动路径上不残留任何前帧结果(累积=漩涡残留的根因)
    float2 sCanvas = warpInv(pCanvas);
    float2 sL = float2(dot(wpC2La.xy, sCanvas) + wpC2La.z,
                       dot(wpC2Lb.xy, sCanvas) + wpC2Lb.z);
    float4 snapP = warpTex.SampleLevel(warpSamp, pLocal * invT, 0);   // 基线@p
    float4 srcP  = warpTex.SampleLevel(warpSamp, sL * invT, 0);       // 变形源@s
    // 源采样出界=全透明(CLAMP会复制边缘像素成拖尾)
    if (sL.x < 0 || sL.y < 0 || sL.x > wpDim.x || sL.y > wpDim.y)
        srcP = float4(0, 0, 0, 0);
    // premul over(全预乘域): 底=快照@p被aCut裁(空洞全透明), 面=快照@s经
    // 逆映射重采样后aPlace放置; AA/羽化只衰减alpha, 颜色纯净
    float4 top = srcP * aPlace;
    float4 base = snapP * (1.0 - aCut);
    float outA = top.a + base.a * (1.0 - top.a);
    if (outA < 0.004) return float4(0, 0, 0, 0);
    float3 outP = top.rgb + base.rgb * (1.0 - top.a);
    return float4(outP / outA, outA);   // 图层纹理约定: 直乘存储
}
