  // === 气球家族 (#2432): v6-8 普通/心形/星形 — 乳胶/铝箔材质 + 随机hue自定义色 ===
  if(vType==2u && vTexIdx>=28){
    float2 uvB = vUV;
    { float4 aaB=uAtlasUVs[vTexIdx]; uvB=lerp(aaB.xy,aaB.zw,uvB); }
    float4 tcB=uTextureAtlas.Sample(s0, float3(uvB, (float)uAtlasPages[vTexIdx]));
    // 基色: mesh VS语义 vAtlasColor: 0=自定义色(hue>=0, vColor=HSL用户色),
    //         1=默认贴图模式(vColor=meshClassicRGB)
    float3 baseB;
    if(vAtlasColor==0){
        baseB = tcB.rgb * vColor.rgb;   // 自定义色染气球(保留高光/暗部灰阶)
    } else {
        float hpB = frac(vSeed*0.61803399 + 0.13);
        float3 hsvB = float3(hpB, 0.70, 0.90);
        baseB = hsv2rgb(hsvB) * (0.55 + 0.45*tcB.r);
    }
    // 星形=金色铝箔mylar(参考图金质感; 未自定义色时固定金)
    if(vTexIdx==30 && vAtlasColor!=0) baseB = float3(1.00,0.78,0.34)*(0.45+0.55*tcB.r);
    float metal = (vTexIdx==30)?1.0:0.0;
    float3 Nb = normalize(vNormalVS);
    if(!gl_FrontFacing) Nb = -Nb;                 // 双面橡胶
    float3 Vb = float3(0,0,1);
    float3 Lb = fsLightDir();
    float ndl = max(dot(Nb,Lb),0.0);
    float3 Hb = normalize(Lb+Vb);
    float glossB = (metal>0.5)?60.0:24.0;
    float specB  = pow(max(dot(Nb,Hb),0.0), glossB) * ((metal>0.5)?1.2:0.5);
    float fresB  = pow(1.0-max(dot(Nb,Vb),0.0), 3.0);
    float3 colB = baseB*(0.38+0.62*ndl)*uWeatherLight
                + float3(1.0,0.98,0.95)*specB*(0.6+0.4*metal)
                + baseB*fresB*0.55;
    float aB = vColor.a * endFade * atmosW;       // 乳胶不透明纹理alpha=1
    if(uPaperDepthPass==1 && aB<0.5) discard;     // 深度pass同规则(alpha<0.5不写)
    fragSet(float4(colB*aB, aB));
    return;
  }
