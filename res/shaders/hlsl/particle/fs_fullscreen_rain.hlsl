// fs_fullscreen_rain.glsl → HLSL (DX11 移植, 规范 docs/dx11-glsl2hlsl-spec.md)
// fs_fullscreen_rain — 全屏雨FS (预乘alpha输出; VS=vs_fullscreen_rain大三角)
// 纹理(规范2A): uSceneTex=t33(unit1), uAtmosMask=t34(unit2), uGroundMask=t35(unit3),
//               uWaterMask=t39(unit7); 采样器 s0=linear+clamp(全部mask/场景GL侧均LINEAR+CLAMP)
cbuffer FullscreenRainParams : register(b1)
{
    float2 uScreenSize;    // r0.xy
    float uTime;           // r0.z
    float uIntensity;      // r0.w
    float2 uWind;          // r1.xy
    float uWindFactor;     // r1.z
    float uFallSpeed;      // r1.w
    float uOpacity;        // r2.x
    float uDensity;        // r2.y
    float uStreak;         // r2.z
    float uSplash;         // r2.w // 水花强度 vfxC
    int uTestMode;         // r3.x
    int uHasScene;         // r3.y
    int uUseGroundMask;    // r3.z // 1=落点仅在地面 mask 内
    int uUseWaterMask;     // r3.w // 1=假水花避开水面 (DX 真水波区域)
    float2 uImgCenter;     // r4.xy // DX 像素
    float2 uImgDisp;       // r4.zw
    float2 uImgCosSin;     // r5.xy // cos, sin
    float2 uWaterCenter;   // r5.zw
    float2 uWaterDisp;     // r6.xy
    float2 uWaterCosSin;   // r6.zw
    int uAtmosMode;        // r7.x
    int uMaskUvLocal;      // r7.y
    int uUseCustomColor;   // r7.z // 1=非随机模型用自定义色
    int uRainbowCount;     // r7.w // 彩虹弧条数(=mode4雨emitter数, 0=关)
    float2 uAtmosCenter;   // r8.xy
    float2 uAtmosDisp;     // r8.zw
    float2 uAtmosCosSin;   // r9.xy
    float2 _pad0;          // r9.zw
    float3 uRainColor;     // r10.xyz
    float _pad1;           // r10.w
    // 昼夜/天气光照色 (#10077): 存在天空线框时 weather 派生, 雨/水花受光出口
    // 相乘 (夜里雨暗带夜蓝色调); 彩虹为用户显式特效不乘。
    // GLSL默认值 vec3(1.0) — cbuffer无默认, CPU侧必须上传(1,1,1)兜底
    float3 uWeatherLight;  // r11.xyz
    float _pad2;           // r11.w
    float4 uRainbowArc[4]; // r12..r15 // 每弧: x,y=圆心DX像素(y向下), z=半径px, w=弧长占整圆比例0-1
    float4 uRainbowAlpha4; // r16 // GLSL float uRainbowAlpha[4] → float4打包; 每弧峰值不透明度 = 0.5*(1-不透明度参数) (0最清晰, 1不可见, 线性)
    float4 uRainbowTheta4; // r17 // GLSL float uRainbowTheta[4](默认π/2) → float4打包; 每弧中心方位角(rad, 默认π/2=正上; 由视角参数映射: 0.5=顶, 0/1=底, 0~0.5经左, 0.5~1经右); CPU侧默认值1.5707963×4
}
// 等价 C++ struct (particle_dx11_bindings.h 收录):
// struct alignas(16) FullscreenRainParams {
//     float screenSize[2]; float time; float intensity;          // r0
//     float wind[2]; float windFactor; float fallSpeed;          // r1
//     float opacity; float density; float streak; float splash;  // r2
//     int testMode; int hasScene; int useGroundMask; int useWaterMask; // r3
//     float imgCenter[2]; float imgDisp[2];                      // r4
//     float imgCosSin[2]; float waterCenter[2];                  // r5
//     float waterDisp[2]; float waterCosSin[2];                  // r6
//     int atmosMode; int maskUvLocal; int useCustomColor; int rainbowCount; // r7
//     float atmosCenter[2]; float atmosDisp[2];                  // r8
//     float atmosCosSin[2]; float pad0[2];                       // r9
//     float rainColor[3]; float pad1;                            // r10
//     float weatherLight[3]; float pad2;                         // r11
//     float rainbowArc[4][4];                                    // r12..r15
//     float rainbowAlpha[4];                                     // r16
//     float rainbowTheta[4];                                     // r17
// };
Texture2D uSceneTex : register(t33);
Texture2D uGroundMask : register(t35);
Texture2D uWaterMask : register(t39);
Texture2D uAtmosMask : register(t34);
SamplerState s0 : register(s0); // linear + clamp

float hash21(float2 p){
  return frac(sin(dot(p, float2(127.1, 311.7))) * 43758.5453123);
}

// gl_FragCoord → 参数fc (SV_Position像素中心, 两侧同语义)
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

// 图片 UV → GL 屏幕 UV (y=0 底)
float2 imageUvToScreenUv(float2 iu){
  if(uMaskUvLocal != 0)
    return float2(iu.x, 1.0 - iu.y);
  float lx = (iu.x - 0.5) * uImgDisp.x;
  float ly = (iu.y - 0.5) * uImgDisp.y;
  float dx = uImgCosSin.x * lx - uImgCosSin.y * ly;
  float dy = uImgCosSin.y * lx + uImgCosSin.x * ly;
  float sx = uImgCenter.x + dx;
  float sy = uImgCenter.y + dy;
  return float2(sx / max(uScreenSize.x, 1.0), 1.0 - sy / max(uScreenSize.y, 1.0));
}

float groundMaskCoverage(float2 imageUv){
  if(uUseGroundMask == 0) return 1.0;
  return uGroundMask.Sample(s0, clamp(imageUv, 0.0, 1.0)).r;
}

float waterMaskCoverage(float2 imageUv){
  if(uUseWaterMask == 0) return 0.0;
  if(imageUv.x < 0.0 || imageUv.x > 1.0 || imageUv.y < 0.0 || imageUv.y > 1.0) return 0.0;
  return uWaterMask.Sample(s0, clamp(imageUv, 0.0, 1.0)).r;
}

// GL 屏幕 UV (y=0 底) → 图片 UV; 优先水面变换 (避让用水面 map)
float2 screenGlUvToImageUv(float2 suv){
  if(uMaskUvLocal != 0)
    return float2(suv.x, 1.0 - suv.y);
  float2 ctr = (uUseWaterMask != 0) ? uWaterCenter : uImgCenter;
  float2 disp = (uUseWaterMask != 0) ? uWaterDisp : uImgDisp;
  float2 cs = (uUseWaterMask != 0) ? uWaterCosSin : uImgCosSin;
  float sx = suv.x * uScreenSize.x;
  float sy = (1.0 - suv.y) * uScreenSize.y;
  float dx = sx - ctr.x, dy = sy - ctr.y;
  float lx = cs.x * dx + cs.y * dy;
  float ly = -cs.y * dx + cs.x * dy;
  return float2(lx / max(disp.x, 1.0) + 0.5, ly / max(disp.y, 1.0) + 0.5);
}

// 无网格雨帘: 3x3 邻域软采样 + 大抖动中心, 禁止一格一丝瓷砖感
// 每滴重新随机 — 用滴序号n混入各hash, 同格连续滴的位置/粗细/长度/亮度
// 全部不同, 消除"同格同丝循环播放"观感(仅相位随时间=周期重复)
float rainLayer(float2 uv, float densX, float densY, float speed, float lean, float thick, float thresh, float seed){
  if(thick < 1e-4 || thresh <= 0.0) return 0.0;
  float2 u = uv;
  u.x += u.y * lean;
  float2 g = u * float2(densX, densY);
  float acc = 0.0;
  for(int j=-1;j<=1;j++){
    for(int i=-1;i<=1;i++){
      float2 gid = floor(g) + float2(float(i), float(j));
      float2 f = g - gid;
      float ph = hash21(gid + 11.0 + seed);
      float spCell = speed * (0.75 + 0.5 * hash21(gid + seed)); // 格级基准速率
      float t = u.y * (0.35 + 0.9 * densY * 0.02) + uTime * spCell + ph * 4.7;
      float n = floor(t);          // 滴序号: 每滴一组全新随机数
      float fall = frac(t);       // 滴内进度 0→1
      // 每滴独立存在性: 雨滴节奏不规则 (非格子固定出丝, 空间模式不永久静止)
      float rnd = hash21(gid + n * 11.53 + 31.0 + seed);
      if(rnd > thresh) continue;
      // 每滴随机: n×互质系数避免与格坐标相关
      float rA = hash21(gid + n * 7.31 + 1.7 + seed);
      float rB = hash21(gid + n * 5.17 + 4.3 + seed);
      float rC = hash21(gid + n * 3.79 + 8.1 + seed);
      float rD = hash21(gid + n * 9.13 + 15.0 + seed);
      float rE = hash21(gid + n * 2.41 + 19.0 + seed);
      // 每滴独立x位置(大幅抖动) + 每滴独立粗细
      float2 ctr = float2(0.5, 0.5) + (float2(rA, rB) - 0.5) * 1.15;
      float tw = thick * (0.55 + 0.7 * rC);
      float x = (f.x - ctr.x) / max(tw, 1e-4);
      // 每滴独立长度 + 滴内微速变(头快尾慢的自然感)
      float len = 0.18 + 0.55 * rD;
      fall = pow(fall, 1.0 + 0.35 * rE);
      float along = smoothstep(0.0, 0.05, fall) * smoothstep(len, len * 0.55, fall);
      float cellFade = exp(-0.35 * float(i*i + j*j));
      float body = exp(-x * x * 8.5) * along * cellFade;
      float tip = exp(-x * x * 16.0) * exp(-pow((fall - len * 0.85) * 10.0, 2.0)) * cellFade;
      acc += (body * 0.9 + tip * 0.45) * (0.45 + 0.55 * hash21(gid + n * 6.47 + 23.0 + seed));
    }
  }
  return acc;
}

// 返回: x=暗玻璃水体(含水花), y=脊线高光
// 无地面 mask: 底部10%暗部假水花; 有地面 mask: 仅地面内
// 水面 mask 内永不落假水花 (留给 DX 真水波, 可与非水面假水花同屏共存)
// 「水花大小」控空间尺寸: 0=关, 默认0.65≈标准可见, 1.5=最大; 「雨丝粗细」±25%
float2 groundImpacts(float2 uv, float lean, float inten, float splashStr, float streak){
  if(splashStr < 0.001) return float2(0.0, 0.0);
  float splashN = clamp(splashStr / 1.5, 0.0, 1.0);
  float streakN = clamp(streak / 1.5, 0.0, 1.0);
  // 默认 splash=0.65 → sizeMul≈1.0 (可见基准); 可调到约 0.3~1.7
  float sizeMul = lerp(0.30, 1.70, splashN) * lerp(0.75, 1.25, streakN);
  float sm = sizeMul * 0.95;    // 水波环
  float smSpl = sizeMul * 0.28; // 水花冠
  float body = 0.0;
  float crestAcc = 0.0;
  float rate = lerp(2.2, 7.0, clamp(inten * 0.65, 0.0, 1.0)) * 2.0 / 3.0;
  float str = clamp(splashStr, 0.0, 1.5);
  bool useGnd = (uUseGroundMask != 0);
  for(int k=0;k<16;k++){
    float fk = float(k);
    float phase = uTime * rate * (0.38 + 0.07 * fk) + fk * 0.37;
    float id = floor(phase);
    float age = frac(phase);
    float envelope = smoothstep(0.0, 0.06, age) * smoothstep(1.0, 0.40, age);
    float rnd = hash21(float2(id, fk * 3.7));
    if(rnd > lerp(0.55, 0.22, clamp(inten * 0.5, 0.0, 1.0))) continue;
    float px = 0.0;
    float gY = 0.0;
    bool okPos = false;
    if(useGnd){
      // 地面 mask 内采样, 且避开水面
      for(int attempt=0; attempt<12; attempt++){
        float au = frac(hash21(float2(id + 2.1 + float(attempt)*1.7, fk)));
        float av = frac(hash21(float2(id + 5.3 + float(attempt)*2.3, fk + 1.9)));
        if(groundMaskCoverage(float2(au, av)) < 0.15) continue;
        if(waterMaskCoverage(float2(au, av)) > 0.5) continue;
        float2 suv = imageUvToScreenUv(float2(au, av));
        px = suv.x;
        gY = suv.y;
        okPos = true;
        break;
      }
      if(!okPos) continue;
    } else {
      px = frac(hash21(float2(id + 2.1, fk)) + lean * 0.08);
      gY = hash21(float2(id + 5.3, fk + 1.9)) * 0.10;
      // 水面区域内不画假水花
      if(waterMaskCoverage(screenGlUvToImageUv(float2(px, gY))) > 0.5) continue;
      // 暗部: 落点亮度<50% (与折射同一 top-down UV)
      if(uHasScene != 0){
        float2 sUV = clamp(float2(px, 1.0 - gY), 0.0, 1.0);
        float lum = dot(uSceneTex.Sample(s0, sUV).rgb, float3(0.299, 0.587, 0.114));
        if(lum >= 0.5) continue;
      }
      okPos = true;
    }
    float2 p = (uv - float2(px, gY)) * float2(1.0, uScreenSize.y / max(uScreenSize.x, 1.0));
    float rad = length(float2(p.x * 0.5, p.y)); // 横椭圆 2:1
    // ---- 水花: 大小×0.3 ----
    float splFade = 1.0 - smoothstep(0.10, 0.38, age);
    float crownR = (0.004 + age * 0.018 * str) * smSpl;
    float crown = exp(-pow((rad - crownR) * (220.0 / max(smSpl, 0.05)), 2.0));
    float up = max(0.0, p.y);
    float lift = exp(-pow((up - crownR * 0.55) * (140.0 / max(smSpl, 0.05)), 2.0));
    float ang = atan2(p.y, p.x * 2.0);
    float tips = 0.0;
    for(int s=0;s<5;s++){
      float sa = float(s) * 1.2566371 + rnd * 6.2831853;
      float dA = abs(atan2(sin(ang - sa), cos(ang - sa)));
      float beadR = crownR * (1.02 + 0.08 * frac(rnd * 17.0 + float(s) * 0.13));
      tips += exp(-dA * dA * 70.0) * exp(-pow((rad - beadR) * (180.0 / max(smSpl, 0.05)), 2.0));
    }
    float splash = (crown * (0.50 + 0.50 * lift) + tips * 0.70) * splFade * exp(-age * 2.2);
    // ---- 水波: 扩散速度×0.3; 生命周期随 rate÷3 ----
    float ripFade = smoothstep(0.08, 0.22, age);
    float ripR = (0.004 + age * 0.020 * 0.3 * str) * sm;
    float rip = exp(-pow((rad - ripR) * (200.0 / max(sm, 0.15)), 2.0)) * exp(-age * 1.9) * 0.75;
    rip *= smoothstep(0.0008, 0.005, rad) * ripFade;
    float crest = exp(-pow((rad - ripR) * (420.0 / max(sm, 0.15)), 2.0)) * exp(-age * 2.1) * ripFade;
    float tip = pow(clamp(tips * splFade, 0.0, 1.0), 2.4);
    body += (splash * 0.45 + rip * 0.38) * envelope * str;
    crestAcc += (crest * 0.80 + tip * 0.70 + crown * splFade * 0.25) * envelope * str;
  }
  float gate = useGnd ? 1.0 : (1.0 - smoothstep(0.0, 0.14, uv.y)); // 有地面 mask 时不限底部带
  return float2(body * gate, crestAcc * gate);
}

// === 彩虹光谱色 — t: 0=红(外缘) → 1=紫(内缘), 7色分段平滑 ===
float3 rainbowSpectrum(float t){
  float x = clamp(t, 0.0, 1.0) * 6.0;
  float i = floor(x);
  float f = x - i;
  f = f * f * (3.0 - 2.0 * f); // stop间smoothstep
  float3 c0, c1;
  if      (i < 0.5){ c0 = float3(1.00, 0.12, 0.05); c1 = float3(1.00, 0.45, 0.00); } // 红→橙
  else if (i < 1.5){ c0 = float3(1.00, 0.45, 0.00); c1 = float3(1.00, 0.88, 0.05); } // 橙→黄
  else if (i < 2.5){ c0 = float3(1.00, 0.88, 0.05); c1 = float3(0.15, 0.80, 0.15); } // 黄→绿
  else if (i < 3.5){ c0 = float3(0.15, 0.80, 0.15); c1 = float3(0.10, 0.55, 0.95); } // 绿→蓝
  else if (i < 4.5){ c0 = float3(0.10, 0.55, 0.95); c1 = float3(0.35, 0.20, 0.80); } // 蓝→靛
  else             { c0 = float3(0.35, 0.20, 0.80); c1 = float3(0.65, 0.15, 0.90); } // 靛→紫
  return lerp(c0, c1, f);
}

// 彩虹合成 — 拱顶居上(自然虹), 弧长=span×整圆, 带宽≈12%半径, 端部/边缘柔化
// 返回预乘色rgb(已乘alpha) + a; 多弧叠加钳制防过曝
float4 rainbowComposite(float2 fragDx){
  float3 premul = float3(0.0, 0.0, 0.0);
  float aAcc = 0.0;
  for(int i = 0; i < 4; i++){
    if(i >= uRainbowCount) break;
    float4 arc = uRainbowArc[i];
    float R = arc.z;
    if(R < 1.0) continue;             // 半径0=点 → 无弧
    float span = clamp(arc.w, 0.0, 1.0);
    if(span <= 0.0005) continue;      // 0%=关
    float2 d = fragDx - arc.xy;
    float dist = length(d);
    float band = max(R * 0.12, 2.0);
    float nd = (dist - R) / band + 0.5; // 0=内缘 1=外缘
    if(nd <= -0.02 || nd >= 1.02) continue;
    // 角度: 屏幕y向下 → -y为上; ang=π/2(正上)为默认拱心
    float ang = atan2(-d.y, d.x);
    float halfAng = span * 3.14159265; // 半弧角 = 占比×整圆/2 (half是GLSL保留字!)
    // 弧中心方位由视角参数给出(uRainbowTheta); 环绕角差wrap到[-π,π]
    float adiff = ang - uRainbowTheta4[i];
    float ad = abs(atan2(sin(adiff), cos(adiff)));
    float aAng = (span >= 0.999) ? 1.0
               : 1.0 - smoothstep(halfAng * 0.10, halfAng, ad); // 端部90%渐隐(过渡区x5防突兀)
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
    // GL gl_FragCoord.y=底起 vs DX SV_Position.y=顶起 — 翻转一次成GL等价,
    // 全下游公式(atmos/水花落点gY/雨层uv/彩虹)与GL逐位一致(#10108水花在顶根因)
    float2 frag = float2(fragCoord.x, uScreenSize.y - fragCoord.y);
  float atmosW = atmosObstacleWeight(frag);
  if(atmosW < 0.002) discard;
  float2 uv = frag / max(uScreenSize, float2(1.0, 1.0));
  float H = max(uScreenSize.y, 1.0);
  float fallPx = max(uFallSpeed, 40.0);
  float wF = max(uWindFactor, 0.0);
  float vWindX = uWind.x * 100.0 * wF;
  float lean = clamp(vWindX / fallPx, -0.55, 0.55);
  float fallBoost = 1.0 + clamp((-uWind.y) * wF * 0.015, -0.25, 0.45);
  float inten = clamp(uIntensity, 0.0, 2.5);
  float densMul = clamp(uDensity, 0.0, 1.5);
  float streak01 = clamp(uStreak / 1.5, 0.0, 1.0);
  // 密度×2 (滑条值按标准公式放大后参与 dens01 / splashStr)
  float dens01 = clamp(densMul * 2.0 / 1.5, 0.0, 1.0);
  // 粗细=0 → 无线宽; 密度=0 → 不出丝 (禁止下限钳制)
  float thick = 0.088 * streak01;
  float thresh = dens01 * 0.92;

  float a = 0.0;
  if(uTestMode != 0){
    float2 c = (frag - 0.5 * uScreenSize) / H;
    float sx = c.x + c.y * lean * 0.35;
    float core = exp(-pow(sx * 48.0, 2.0));
    float along = smoothstep(-0.48, -0.32, c.y) * smoothstep(0.48, 0.32, c.y);
    float micro = 0.82 + 0.18 * sin(c.y * 70.0 + uTime * 12.0);
    float edgeSoft = lerp(0.35, 1.0, core);
    a = core * along * micro * edgeSoft * 1.25;
  } else {
    float sBase = fallPx * fallBoost / H;
    // 密度/粗细任一为 0: 雨丝层全关 (水花仍可由 uSplash 控制)
    if(dens01 > 0.001 && streak01 > 0.001){
      float dScale = lerp(0.55, 1.4, dens01);
      a += rainLayer(uv,            52.0*dScale, 14.0, sBase*14.0*1.05, lean,       thick,       thresh, 0.0) * 0.65;
      a += rainLayer(uv*1.31+3.7,   78.0*dScale, 18.0, sBase*18.0*1.15, lean*1.1,   thick*0.72, max(thresh-0.08, 0.0), 17.0) * 0.42;
      a += rainLayer(uv*0.68-1.9,   34.0*dScale, 10.0, sBase*10.0*0.92, lean*0.85,  thick*1.2,  min(thresh+0.06, 0.95), 41.0) * 0.38;
      a += rainLayer(uv*2.05+9.2,  110.0*dScale, 22.0, sBase*22.0*1.22, lean*1.18,  thick*0.5,  max(thresh-0.12, 0.0), 73.0) * 0.26;
      a *= lerp(0.5, 1.3, clamp(inten * 0.5, 0.0, 1.0));
    }
    // === 假水花: 非水面; 水面由 DX 真水波负责 ===
    // uSplash=0 → 关; 否则尺寸跟「水花大小」, 密度略抬强度不抬尺寸
    float splashN = clamp(uSplash / 1.5, 0.0, 1.0);
    float splashStr = (uSplash < 0.001) ? 0.0
      : clamp(uSplash * 0.90 + densMul * 0.20, 0.0, 1.5);
    float intenEff = clamp(inten * lerp(1.0, 2.0, clamp(densMul/1.5, 0.0, 1.0)), 0.0, 2.5);
    float2 gi = groundImpacts(uv, lean, intenEff, splashStr, uStreak);
    if(uUseWaterMask != 0){
      float2 fuv = (uMaskUvLocal != 0)
        ? float2(uv.x, 1.0 - uv.y)
        : screenGlUvToImageUv(uv);
      gi *= (1.0 - waterMaskCoverage(fuv)); // 柔边淡出, 非硬切
    }
    float rainA = a;
    // 对比度: 默认约×2.4; 随水花大小可调
    float contrast = lerp(1.6, 3.6, splashN);
    float bodyW = clamp(gi.x * 0.85 * contrast, 0.0, 0.90);
    float crestW = clamp(gi.y * 0.90 * contrast, 0.0, 0.98);
    float3 waterRgb = float3(0.0, 0.0, 0.0);
    float waterA = 0.0;
    if(bodyW + crestW > 0.01){
      float cover = clamp(bodyW + crestW * 0.20, 0.0, 1.0);
      float2 gN = float2(ddx(bodyW), ddy(bodyW));
      float gLen = length(gN);
      float2 n2 = gLen > 1e-6 ? gN / gLen : float2(0.0, 1.0);
      float pxBend = lerp(4.0, 11.0, cover);
      float2 offset = n2 * pxBend / max(uScreenSize, float2(1.0, 1.0));
      float2 baseUV = float2(uv.x, 1.0 - uv.y);
      float3 sc;
      if(uHasScene != 0){
        sc = uSceneTex.Sample(s0, clamp(baseUV + offset, 0.0, 1.0)).rgb;
      } else {
        sc = float3(0.0, 0.0, 0.0);
      }
      float sceneLum = dot(sc, float3(0.299,0.587,0.114));
      if(uHasScene == 0 || sceneLum < 0.02){
        float2 q = baseUV + offset * 3.0;
        float w = 0.5 + 0.5 * sin(q.x * 72.0) * sin(q.y * 56.0);
        sc = float3(0.22, 0.28, 0.32) * (0.55 + 0.90 * w);
      }
      // 片元暗部门控: 当前像素场景亮度≥50% 一律不画水花/水波 (解决椭圆扩进亮部)
      // 有地面 mask 时落点已由 mask 约束, 不再按亮度裁切
      float baseLum = dot(uSceneTex.Sample(s0, clamp(baseUV, 0.0, 1.0)).rgb, float3(0.299,0.587,0.114));
      bool pixelDark = (uUseGroundMask != 0) || (uHasScene == 0) || (baseLum < 0.5);
      if(pixelDark){
        float3 refr = sc * exp(-0.08 * cover);
        float crest = pow(smoothstep(0.04, 0.16, gLen), 7.0) + pow(crestW, 6.0) * 0.30;
        float bodyA = clamp(cover * 0.70, 0.0, 0.75);
        float crestA = clamp(crest * 0.50, 0.0, 0.38);
        waterA = clamp(bodyA + crestA, 0.0, 0.85);
        waterRgb = (refr * bodyA + float3(0.95, 0.97, 1.0) * crestA) / max(waterA, 1e-4);
      }
    }
    a = rainA + waterA;
    a *= clamp(uOpacity, 0.0, 1.0) * atmosW;
    // === 彩虹(发射位置=固定位置) — 自带清晰度映射, 不乘uOpacity ===
    float4 rbow = float4(0.0, 0.0, 0.0, 0.0);
    if(uRainbowCount > 0){
      float2 fragDx = float2(frag.x, uScreenSize.y - frag.y); // GL(y上)→DX(y下)
      rbow = rainbowComposite(fragDx);
      rbow *= atmosW; // 与雨同步受大气遮蔽mask约束
    }
    a = clamp(a + rbow.a, 0.0, 1.0);
    if(a < 0.01) discard;
    float3 rainCol = (uUseCustomColor != 0) ? uRainColor : float3(0.72, 0.80, 0.90);
    rainCol *= uWeatherLight;   // 雨丝受昼夜/天气光照 (#10077)
    waterRgb *= uWeatherLight;  // 水花受昼夜/天气光照 (#10077)
    float op = max(uOpacity, 0.001) * atmosW;
    float3 premul = rainCol * (rainA * op) + waterRgb * (waterA * op) + rbow.rgb;
    fragColor = float4(premul, a);
    return;
  }
  a *= clamp(uOpacity, 0.0, 1.0) * atmosW;
  a = clamp(a, 0.0, 1.0);
  if(a < 0.01) discard;
  float3 col = (uUseCustomColor != 0) ? uRainColor : float3(0.78, 0.84, 0.92);
  col *= uWeatherLight;   // 雨丝受昼夜/天气光照 (#10077)
  fragColor = float4(col * a, a);
}
