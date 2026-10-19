// ============================================================================
// fs_snow.hlsl — 雪雹实体 mesh 着色分支 (type8)
// 从 fs_particle_mesh.hlsl mainBody 拆出 (#10646 类型模块化)。
// 语义: 独立 if 块, 未命中类型由编译器消除; 展开位置在 mainBody
// 昆虫/鱼分支之后, 引用外层局部 uv (mesh 原始 UV, atlas 重映射用)。
// ============================================================================
   // 雪雹实体 mesh: 雪flake×4 / 冰雹×2 / 陨石×4 (各变体贴图槽位82+hv)
   if(vType==8u){
    int hv=clamp(vTexIdx-82,0,9);
    int boltSlot=82+hv;
   if(boltSlot>=0&&boltSlot<uAtlasCount){
    float4 ba=uAtlasUVs[boltSlot];
     float2 uvi=clamp(vUV,(hv<=3)?0.0015:0.04,(hv<=3)?0.9985:0.96); // flake贴图满幅采样(六芒星臂贴边)
    uv=lerp(ba.xy,ba.zw,uvi);
   }
    float boltPg = (boltSlot>=0 && boltSlot<uAtlasCount) ? (float)uAtlasPages[boltSlot] : 0.0;
   float4 tc=uTextureAtlas.Sample(s0, float3(uv, boltPg));
   float clarity=clamp(uTypeVfx[8].x,0.0,1.5);
   float facet=clamp(uTypeVfx[8].y,0.0,1.5);
   float irreg=clamp(uTypeVfx[8].z,0.0,1.5);
   float emitGain=clamp(uTypeVfx[8].w,0.0,1.5);   // vfxD自发光强度(面板四级滑条)
   // flake/陨石分支的vfxA/B消费系数 (相对默认1.15/1.10归一, 默认=1.0保持R3观感)
   float flakeA_adj=clamp(uTypeVfx[8].x/1.15,0.55,1.35);
   float flakeF_adj=clamp(uTypeVfx[8].y/1.10,0.0,1.8);
   float metR_adj=clamp(uTypeVfx[8].x/1.15,0.5,1.5);
   float metF_adj=clamp(uTypeVfx[8].y/1.10,0.0,1.8);
   float NdV=clamp(vRim,0.0,1.0);
   float NdL=clamp(vLight,0.0,1.0);
   float3 col;
   float a;
     if(hv<=3){
      // === 雪flake billboard: 六芒星贴图直采 (alpha=形状, RGB=冰晶) ===
      // 贴图slots82-85程序化六芒星(透明底), VS quad四角UV[0,1]²直采; 恒面向相机
      // 增益≤0.85保留facet层次(增益>1会把贴图六分区/棱线明暗全截断255,
      // 枝晶内部=实心白块); 枝缘AA带冰棱透光; 镜面弱化
       float lit=lerp(0.55, 0.92, NdL);
       col=tc.rgb*(0.50+0.34*lit);
       float edgeGlow = smoothstep(0.18, 0.68, tc.a) * (1.0 - smoothstep(0.68, 0.96, tc.a));
        col += float3(0.78,0.89,1.0)*edgeGlow*0.38*flakeF_adj;       // 枝缘冰棱透光(冷蓝)
        col += float3(0.93,0.97,1.0)*pow(NdL,12.0)*0.14*flakeF_adj;  // 柔镜面(旧pow18×0.28过锐)
       col *= uWeatherLight; // 雪flake受光基底×昼夜/天气光照 (#10077;
                             // hv3/hv0-2呼吸辉光=自发光豁免 — 风主裁决)
       // 幻晶雪(hv3): 紫青呼吸自发光 (贴图RGB已带极光渐变, 此处增强脉动; vfxD自发光)
       if(hv==3){
        float pulse=0.72+0.28*sin(uTime*2.6+vSeed*6.2832);
        col+=tc.rgb*float3(1.05,0.72,1.30)*pulse*1.42*emitGain;
       }
        // hv0-2(粉雪/棱雪/霜花)自发光 —
        // 贴图本色呼吸辉光(系数低于hv3彩光, 防
        // 默认emitGain=0.6时过曝; 0=熄灭→1.5=强辉光全程可感知)
       if(hv<3){
        float pulse=0.72+0.28*sin(uTime*2.6+vSeed*6.2832);
        col+=tc.rgb*(0.55+0.45*pulse)*emitGain*0.55;
       }
      a=clamp(tc.a*vColor.a*endFade*atmosW,0.0,1.0);
      a=min(a*1.04+0.02,1.0);                            // 冰晶存在感微增
      a=clamp(a*flakeA_adj,0.0,1.0);                     // vfxA=冰晶透感(alpha调制)
     } else if(hv<=5){
     // === 冰雹家族(hv4/5): 冰晶透感+菲涅尔高光 (原版冰模型) ===
     float aniso=pow(1.0-NdV, lerp(1.8, 0.45, clarity/1.5));
     float trans=lerp(0.15, 0.72, clarity/1.5)*aniso;
     float spec=pow(NdL, lerp(6.0, 64.0, facet/1.5))*(0.20+1.4*facet);
     float faceBand=abs(dot(normalize(vLocalPos+1e-4), float3(0.577,0.577,0.577)));
     float facetBand=pow(faceBand, lerp(0.8, 6.0, facet/1.5));
     float crack=pow(1.0-faceBand, lerp(1.2, 4.0, irreg/1.5))*irreg*0.40;
     float3 iceBody=float3(0.72,0.84,0.95);
     if(hv==5) iceBody=lerp(float3(0.80,0.76,0.98), tc.rgb, 0.5); // 辉光雹: 紫冰
     else      iceBody=lerp(iceBody, tc.rgb, 0.35);
    float lit=lerp(0.35, 0.95, NdL);
    col=iceBody*(lit*0.55+0.25+0.35*facetBand);
    col+=iceBody*trans*1.1;
     col+=float3(0.92,0.97,1.0)*spec;
     col=lerp(col, col*float3(0.70,0.78,0.92), crack);
     col*=uWeatherLight; // 冰雹受光基底×昼夜/天气光照 (#10077;
                         // hv4/5呼吸辉光=自发光豁免 — 风主裁决)
     // 辉光雹(hv5): 内芯呼吸辉光 (自发光玄幻语义; hv3已移flake billboard分支; vfxD自发光)
     if(hv==5){
      float pulse=0.72+0.28*sin(uTime*2.6+vSeed*6.2832);
      float3 fant=float3(0.72,0.48,0.96);
      float inner=pow(1.0-NdV,1.4)*0.55+pow(faceBand,3.0)*0.30;
      col+=fant*inner*pulse*(0.85+0.5*vGlow)*1.42*emitGain;
     }
     // hv4(圆砾雹)内芯辉光 —
     // 冰蓝本色呼吸内芯, 系数与hv5同档(冰感冷光, 非玄幻紫)
     if(hv==4){
      float pulse=0.72+0.28*sin(uTime*2.6+vSeed*6.2832);
      float inner4=pow(1.0-NdV,1.4)*0.55+pow(faceBand,3.0)*0.30;
      col+=float3(0.80,0.90,1.0)*inner4*pulse*emitGain*0.9;
     }
     a=clamp(vColor.a*endFade*(0.78+0.18*(1.0-trans*0.5))*atmosW,0.0,1.0);
   } else {
    // === 陨石家族(hv6-9): 岩壳贴图自发光 + 灼热边缘辉光 ===
    // vfxA=岩壳亮度对比 / vfxB=灼热rim强度 / vfxD=ember自发光脉动
    // 岩壳提亮到可见暗红棕
    // (黑底上只剩少数饱和亮点的问题); 自发光语义: 基底+0.38含微弱内部辉光;
    // ember阈降吸入更多裂纹纹理, rim1.8加宽灼热边
    float litM=lerp(0.34, 0.95, NdL) * metR_adj;
      // 4陨石观感分化: 独立基底色调×暗度
      //   hv6陨铁=铁灰+橙灼热边 / hv7熔岩核=暗黑壳+橙红裂纹 / hv8暗星尘=小青暗+微青光 / hv9焰星=黄焰
     float3 baseMul = float3(1.0,1.0,1.0); float baseDark = 1.0;
     if(hv==6){ baseMul=float3(0.80,0.78,0.80); baseDark=0.92; }
     else if(hv==7){ baseMul=float3(0.58,0.42,0.36); baseDark=0.60; }
     else if(hv==8){ baseMul=float3(0.60,0.64,0.72); baseDark=0.48; }
     else if(hv==9){ baseMul=float3(1.00,0.88,0.60); baseDark=1.00; }
     col=tc.rgb*baseMul*(litM*1.05+0.38*baseDark);
    // 激波迎风白炽 (物理正确: 火流星本体=光源, 迎速度方向被等离子激波
    // 加热至白炽 — 翻滚时白炽区随法线流动=真实烧蚀呼吸感; 静止/慢速无激波)
    {
     float2 vv2=vVel.xy; float spdS=length(vv2);
     if(spdS>40.0){
      float windDot=max(0.0, dot(normalize(vNormalVS.xy+float2(1e-4,1e-4)), vv2/spdS));
      float heatK=clamp(spdS/400.0, 0.0, 1.0);
      float shock=pow(windDot, 2.2)*heatK;
        float shockMul = (hv==8) ? 0.9 : 1.5;              // hv8暗星尘白炽减半防白球化
       col+=float3(1.00,0.90,0.66)*shock*shockMul;           // 迎风白炽核
      col+=float3(1.00,0.55,0.18)*pow(windDot,1.1)*heatK*0.8; // 橙焰过渡带
     }
    }
    // 熔流沟壑自发光脉动: 高亮贴图像素=熔流纹权重
    float lum=dot(tc.rgb,float3(0.299,0.587,0.114));
    float ember=smoothstep(0.20, 0.62, lum);
     float pulse=0.70+0.30*sin(uTime*3.4+vSeed*6.2832+(float)hv);
     float emberMul = (hv==8) ? 0.55 : (hv==7) ? 1.25 : 1.0; // hv8微光/hv7裂纹光强调
     float3 emberC = (hv==7) ? float3(1.30,0.55,0.18) : float3(1.0,1.0,1.0); // hv7裂纹=橙红熔流
     col+=tc.rgb*emberC*ember*pulse*1.45*emitGain*emberMul;
     // 边缘灼热rim (进入大气层燃烧感)
     float rimE=pow(1.0-NdV,1.8);
     float3 rimC=(hv==8)?float3(0.30,0.62,0.95):(hv==7)?float3(1.00,0.42,0.12):(hv==9)?float3(0.98,0.74,0.28):float3(0.98,0.44,0.14);
     float rimMul = (hv==8) ? 0.55 : 1.0;                    // hv8暗星尘rim收敛
     col+=rimC*rimE*(0.60+0.80*ember)*pulse*metF_adj*rimMul;
    col*= (0.9+0.5*vGlow);
     a=clamp(vColor.a*endFade*(0.90+0.08*ember)*atmosW,0.0,1.0);
     col=clamp(col, 0.0, 1.65);   // 保留过驱动HDR亮点但限制爆白(激波白炽1.6)
     // (陨石=灼热发光体, 不乘昼夜/天气光照 — #10077 风主: 自发光不随昼夜变暗)
    }
   if(a<0.005)discard;
   fragSet(float4(col*a,a));
   return;
  }
