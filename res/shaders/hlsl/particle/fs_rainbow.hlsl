// fs_rainbow — 独立全屏彩虹FS (#2622 断开彩虹↔全屏雨关联, 彩虹独立成粒)
// VS=vs_fullscreen_rain大三角(与雨共用源, 无cb); b1=RainbowParams
// 几何域=显示参考域(归一化): RT→显示为X/Y独立仿射(RT 256x64块量化, kx≠ky时
// RT域正圆→显示椭圆弧) → 弧的圆心/半径以归一化参数在此FS内换算到显示像素域
// 计算, 与UI十字参考圆(emitIconScreenPosRad, er×max(显示W,H))像素级对齐。
// 纹理: uAtmosMask=t34(天空/障碍遮蔽, 与雨同语义: 彩虹受大气遮蔽约束)
cbuffer RainbowParams : register(b1)
{
    float2 uScreenSize;    // r0.xy // RT物理像素
    float2 uDispSize;      // r0.zw // 显示参考域尺寸px(=lightScale×RT; 几何基准)
    int uAtmosMode;        // r1.x  // 0=关 1=天空 2=障碍
    int uMaskUvLocal;      // r1.y  // 1=FBO即图片矩形(frag直接映射图片UV)
    float2 _pad0;          // r1.zw
    float2 uAtmosCenter;   // r2.xy // RT像素(y上)
    float2 uAtmosDisp;     // r2.zw
    float2 uAtmosCosSin;   // r3.xy
    float2 _pad1;          // r3.zw
    int uRainbowCount;     // r4.x  // 弧条数(≤4, 0=关)
    float3 _pad2;          // r4.yzw
    float4 uRainbowArc[4]; // r5..r8 // 每弧: x,y=圆心归一化显示域(x左0右1, y上0下1), z=半径比例(×max(uDispSize)), w=弧长占整圆0-1
    float4 uRainbowAlpha4; // r9     // 每弧峰值不透明度
    float4 uRainbowTheta4; // r10    // 每弧中心方位角rad(π/2=正上)
}
// 等价 C++ struct (particle_dx11_bindings.h 收录):
// struct alignas(16) RainbowParams {
//     float screenSize[2]; float dispSize[2];  // r0
//     int atmosMode; int maskUvLocal; float pad0[2];   // r1
//     float atmosCenter[2]; float atmosDisp[2];        // r2
//     float atmosCosSin[2]; float pad1[2];             // r3
//     int rainbowCount; float pad2[3];                 // r4
//     float rainbowArc[4][4];                          // r5..r8
//     float rainbowAlpha[4];                           // r9
//     float rainbowTheta[4];                           // r10
// };
Texture2D uAtmosMask : register(t34);
SamplerState s0 : register(s0); // linear + clamp

// gl_FragCoord(y上GL等价) → 图片/遮蔽域UV (与雨FS fragToImageUv同语义)
float2 fragToImageUv(float2 fc){
  if(uMaskUvLocal != 0){
    return float2(fc.x / max(uScreenSize.x, 1.0),
                  1.0 - fc.y / max(uScreenSize.y, 1.0));
  }
  float sx = fc.x;
  float sy = uScreenSize.y - fc.y;
  float dx = sx - uAtmosCenter.x, dy = sy - uAtmosCenter.y;
  float lx = uAtmosCosSin.x * dx + uAtmosCosSin.y * dy;
  float ly = -uAtmosCosSin.y * dx + uAtmosCosSin.x * dy;
  return float2(lx / max(uAtmosDisp.x, 1.0) + 0.5, ly / max(uAtmosDisp.y, 1.0) + 0.5);
}

float atmosObstacleWeight(float2 fc){
  if(uAtmosMode != 2) return 1.0;
  float2 iu = fragToImageUv(fc);
  if(iu.x < 0.0 || iu.x > 1.0 || iu.y < 0.0 || iu.y > 1.0) return 1.0;
  return 1.0 - uAtmosMask.Sample(s0, clamp(iu, 0.0, 1.0)).r;
}

// === 彩虹光谱色 — t: 0=红(外缘) → 1=紫(内缘), 7色分段平滑 ===
float3 rainbowSpectrum(float t){
  float x = clamp(t, 0.0, 1.0) * 6.0;
  float i = floor(x);
  float f = x - i;
  f = f * f * (3.0 - 2.0 * f);
  float3 c0, c1;
  if      (i < 0.5){ c0 = float3(1.00, 0.12, 0.05); c1 = float3(1.00, 0.45, 0.00); }
  else if (i < 1.5){ c0 = float3(1.00, 0.45, 0.00); c1 = float3(1.00, 0.88, 0.05); }
  else if (i < 2.5){ c0 = float3(1.00, 0.88, 0.05); c1 = float3(0.15, 0.80, 0.15); }
  else if (i < 3.5){ c0 = float3(0.15, 0.80, 0.15); c1 = float3(0.10, 0.55, 0.95); }
  else if (i < 4.5){ c0 = float3(0.10, 0.55, 0.95); c1 = float3(0.35, 0.20, 0.80); }
  else             { c0 = float3(0.35, 0.20, 0.80); c1 = float3(0.65, 0.15, 0.90); }
  return lerp(c0, c1, f);
}

// 彩虹合成 — 几何在显示参考像素域(各向同性正圆, 与UI十字参考圆对齐)
// 拱顶居上(自然虹), 弧长=span×整圆, 带宽≈12%半径, 端部/边缘柔化
// 返回预乘色rgb(已乘alpha) + a; 多弧叠加钳制防过曝
// dispPx: 当前像素显示域坐标(x右, y上, 原点左上)
float4 rainbowComposite(float2 dispPx){
  float3 premul = float3(0.0, 0.0, 0.0);
  float aAcc = 0.0;
  float maxDisp = max(uDispSize.x, uDispSize.y);
  for(int i = 0; i < 4; i++){
    if(i >= uRainbowCount) break;
    float4 arc = uRainbowArc[i];
    float R = arc.z * maxDisp;
    if(R < 1.0) continue;             // 半径0=点 → 无弧
    float span = clamp(arc.w, 0.0, 1.0);
    if(span <= 0.0005) continue;      // 0%=关
    float2 ctr = float2(arc.x * uDispSize.x, arc.y * uDispSize.y);
    float2 d = dispPx - ctr;
    float dist = length(d);
    float band = max(R * 0.12, 2.0);
    float nd = (dist - R) / band + 0.5; // 0=内缘 1=外缘
    if(nd <= -0.02 || nd >= 1.02) continue;
    // 角度: 显示域y上 → +y为上; ang=π/2(正上)为默认拱心
    float ang = atan2(d.y, d.x);
    float halfAng = span * 3.14159265; // 半弧角 = 占比×整圆/2 (half是保留字!)
    // 弧中心方位由视角参数给出(uRainbowTheta); 环绕角差wrap到[-π,π]
    float adiff = ang - uRainbowTheta4[i];
    float ad = abs(atan2(sin(adiff), cos(adiff)));
    float aAng = (span >= 0.999) ? 1.0
               : 1.0 - smoothstep(halfAng * 0.10, halfAng, ad); // 端部90%渐隐
    if(aAng <= 0.002) continue;
    float aBand = smoothstep(0.0, 0.16, nd) * smoothstep(1.0, 0.84, nd);
    float alpha = uRainbowAlpha4[i] * aBand * aAng;
    if(alpha <= 0.002) continue;
    float3 col = rainbowSpectrum(1.0 - nd) * 1.10; // 外缘红; 轻提亮保可见
    premul += col * alpha;
    aAcc += alpha;
  }
  float aOut = clamp(aAcc, 0.0, 1.0);
  premul = min(premul, float3(aOut, aOut, aOut));   // 预乘≤α, 防叠加过曝
  return float4(premul, aOut);
}

void PSMain(float4 fragCoord : SV_Position, out float4 fragColor : SV_Target0)
{
    // GL gl_FragCoord.y=底起 vs DX SV_Position.y=顶起 — 翻转成GL等价(y上)
    float2 frag = float2(fragCoord.x, uScreenSize.y - fragCoord.y);
    float atmosW = atmosObstacleWeight(frag);
    if(atmosW < 0.002) discard;
    // RT像素→显示域px: RT域归一化=显示域归一化(仿射保比例) ×显示尺寸
    float2 dispPx = float2(frag.x / max(uScreenSize.x, 1.0) * uDispSize.x,
                           frag.y / max(uScreenSize.y, 1.0) * uDispSize.y);
    float4 rbow = (uRainbowCount > 0) ? rainbowComposite(dispPx) : float4(0,0,0,0);
    rbow *= atmosW;   // 与天气效果同步受大气遮蔽mask约束
    float a = clamp(rbow.a, 0.0, 1.0);
    if(a < 0.01) discard;
    fragColor = float4(rbow.rgb, a);
}
