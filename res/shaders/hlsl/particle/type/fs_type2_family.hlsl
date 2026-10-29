  // === 气球碎片 (#2491风主#11648/#11654/14:57: 原气球材质快速飞溅小面片) ===
  // v3皱缩面片mesh(texIdx35, b2b_pop直生) — 颜色与气球本体FS分支严格同源:
  // vAtlasColor=0(自定义色气球, VS hsl2rgb链)→vColor; =1(默认色气球)→vSeed派生hsv
  // (b2b_pop子粒子typeColor.z直传母气球hue编码, VS染色链自动分域, 全碎片同色=母气球seed)
  if(vType==3u && vTexIdx==35){
    float3 Ns = normalize(vNormalVS);
    if(!gl_FrontFacing) Ns = -Ns;                   // 双面碎片
    float3 Ls = fsLightDir();
    float ndls = max(dot(Ns,Ls),0.0);
    float specs = pow(max(dot(Ns,normalize(Ls+float3(0,0,1))),0.0), 24.0) * 0.5;
    // 气球本体贴图(碎片mesh UV经atlas重映射后采纸片域slot3=皱缩纹理明暗)
    float2 uvS = vUV;
    { float4 aaS=uAtlasUVs[vTexIdx]; uvS=lerp(aaS.xy,aaS.zw,uvS); }
    float4 tcS=uTextureAtlas.Sample(s0, float3(uvS, (float)uAtlasPages[vTexIdx]));
    float3 baseS;
    if(vAtlasColor==0){
        // 自定义色气球本体同公式: 贴图色×vColor(保留高光/暗部灰阶)
        baseS = tcS.rgb * vColor.rgb;
    } else {
        // 默认色气球本体同公式: hsv2rgb(frac(vSeed*0.618+0.13),0.70,0.90)×明暗
        float hpS = frac(vSeed*0.61803399 + 0.13);
        baseS = hsv2rgb(float3(hpS, 0.70, 0.90)) * (0.55 + 0.45*tcS.r);
    }
    float3 colS = baseS*(0.38+0.62*ndls)*uWeatherLight
                + float3(1.0,0.98,0.95)*specs;
    float aS = max(vColor.a, 0.85) * endFade * atmosW;
    if(uPaperDepthPass==1 && aS<0.5) discard;
    fragSet(float4(colS*aS, aS));
    return;
  }

  // === 轻羽毛家族 (#2439): v3-5 绒羽/小羽/尖翎羽 — mesh几何主导+贴图主色双面柔光 ===
  // UV语义(mesh配套): u=沿羽枝(0附着浓密→1梢部流苏), v=羽毛高度(0根绒区→1梢)
  if(vType==2u && vTexIdx>=25 && vTexIdx<=27){
    float2 uvF = vUV;
    { float4 aaF=uAtlasUVs[vTexIdx]; uvF=lerp(aaF.xy,aaF.zw,uvF); }
    float4 tcF=uTextureAtlas.Sample(s0, float3(uvF, (float)uAtlasPages[vTexIdx]));
    // 基色: 贴图主导(绒羽暖白/小羽近白/尖翎金棕渐变); 默认随机hue仅轻染15%
    // (#2439R3: R2的50%随机hue染把羽片染成杂色, 纹理渐变结构被冲掉)
    float3 baseF = tcF.rgb;
    if(vAtlasColor==0) baseF = lerp(baseF, baseF*vColor.rgb*1.55, 0.15);
    // 双面柔光: 羽枝条带法线随杯形弧度自然倾斜 → 真实明暗渐变; 羽枝间半透叠加
    float3 Nf = normalize(vNormalVS);
    if(!gl_FrontFacing) Nf = -Nf;
    float3 Lf = fsLightDir();
    float ndlF = max(dot(Nf,Lf),0.0);
    float rimF = pow(1.0-max(dot(Nf,float3(0,0,1)),0.0),2.0);
    // R13(#2439风主参考图): 绒行(v<0.30=绒羽全行/根绒毛带)亮白如鹅绒
    // (真实绒毛各向散射无强方向阴影); 羽片行保持0.46(22:00原样)
    float litBase = (vUV.y < 0.30) ? 0.88f : 0.46f;
    float litSpan = (vUV.y < 0.30) ? 0.12f : 0.54f;
    float3 colF = baseF*(litBase+litSpan*ndlF+0.12*rimF)*uWeatherLight;  // 羽片行=22:00值
    float aF = tcF.a * vColor.a * endFade * atmosW;
    if(uPaperDepthPass==1 && aF<0.5) discard;
    fragSet(float4(colF*aF, aF));
    return;
  }

  // === 气球家族 (#2432): v6-8 普通/心形/星形 — 乳胶/铝箔材质 + 随机hue自定义色 ===
  if(vType==2u && vTexIdx>=28 && vTexIdx<=30){   // 气球v6-8(泡泡v9=槽31归fs_type17_bubble)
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
