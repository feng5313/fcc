  // === 肥皂泡 (#2439并入轻飘物家族v9): 真实肥皂泡 — 薄膜干涉虹彩+菲涅尔+双高光+风力变形(VS) ===
  if(vType==2u && vTexIdx>=31){
    float2 uvP = vUV;
    { float4 aaP=uAtlasUVs[vTexIdx]; uvP=lerp(aaP.xy,aaP.zw,uvP); }
    float4 tcP=uTextureAtlas.Sample(s0, float3(uvP, (float)uAtlasPages[vTexIdx]));
    // 薄膜厚度场: 纹理A(皂液浓度) + 重力排液梯度(上薄下厚,真实皂膜) + 缓慢流动
    float drainP = 0.50 + 0.50*uvP.y;                     // 重力排液: 底厚顶薄
    float flowP = fbm3(float3(uvP*2.2 + float2(uTime*0.008, uTime*0.012), uTime*0.045))*0.5+0.5;
    float thickP = clamp((tcP.a*0.45 + flowP*0.18) * drainP + 0.03, 0.0, 0.85);
    float3 NbP = normalize(vNormalVS);
    bool backP = !gl_FrontFacing;
    if(backP) NbP = -NbP;
    float3 VbP = float3(0,0,1);
    float ndvP = clamp(dot(NbP,VbP), 0.0, 1.0);
    // 薄膜干涉: 光程=2·n·t·cosθ内 (n≈1.33); 低干涉级→宽平滑色带(真实观感)
    float nIn = 1.33;
    float sinI2 = (1.0/1.33)*(1.0/1.33)*(1.0-ndvP*ndvP);   // Snell: sin²θ_in
    float cosI = sqrt(max(0.0, 1.0-sinI2));
    float opdB = 2.0*nIn*thickP*cosI;
    float hueP = frac(opdB*1.9 + frac(vSeed*0.618)*0.9 + uTime*0.02);
    float iriStr = clamp(uTypeVfx[2].x, 0.0, 1.5);       // vfxA 虹彩强度(家族面板)
    float fresP = 0.02 + 0.98*pow(1.0-ndvP, 4.0);        // 菲涅尔(皂膜F0≈0.02)
    // 虹彩按厚度加权(薄处近无色) + 粉彩低饱和(真实皂膜: 柔和色晕非霓虹)
    float iriW = smoothstep(0.10, 0.65, thickP);
    float satP = clamp(0.26 + 0.30*fresP + 0.20*(1.0-ndvP)*iriW, 0.0, 0.62);
    float3 iriP = hsv2rgb(float3(hueP, satP, 0.60+0.22*iriW)) * (0.15+0.85*iriW);
    float3 LbP = fsLightDir();
    float3 HpP = normalize(LbP+VbP);
    float specP = pow(max(dot(NbP,HpP),0.0), 140.0)*2.2        // 主光源锐利反射斑
                + pow(max(dot(NbP,HpP),0.0), 26.0)*0.4;        // 宽窗反射柔斑
    float reflP = pow(max(dot(reflect(-LbP,NbP),VbP),0.0), 70.0)*0.6;  // 环境反射
    // 基色: 透过泡内背景(暗色调+微蓝染色) + 虹彩叠加(菲涅尔增强边缘)
    float3 baseP = float3(0.52,0.68,0.92)*0.10*(0.35+0.65*ndvP);
    float3 colP = baseP*uWeatherLight
                + iriP*(0.18+0.82*fresP)*uWeatherLight*lerp(0.3,1.0,clamp(iriStr,0,1))
                + float3(1.0,1.0,1.0)*(specP+reflP)
                + iriP*fresP*0.40
                + float3(0.9,0.95,1.0)*pow(1.0-ndvP,8.0)*0.45; // 亮边(边缘折射增亮)
    // alpha: 薄膜透明度面板vfxB(透=中心近透明/边缘反射) + 厚度微调
    // #2481风主令×2: 不透明度两连减半(0.05/0.42/0.10→0.0125/0.105/0.025)
    float transP = clamp(uTypeVfx[2].y, 0.0, 1.0);             // vfxB 透明度(家族面板默认0.70)
    float alphaP = (0.0125 + 0.105*fresP + 0.025*thickP*transP) * vColor.a;
    alphaP *= endFade * atmosW;
    if(alphaP<0.006) discard;
    fragSet(float4(colP*alphaP, alphaP));
    return;
  }
