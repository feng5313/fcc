    else if(type==12u){
     // === 烟雾(云雾已并入, #2641): mesh体积 volCloudCore ===
     // sv0-4云组(白云/乌云/蒸气/雾气/毒气)=旧云雾style0-4静态云团(扁盒噪声);
     // sv5-9烟组(热汽/酸雾/炊烟/黑烟/燃香)=style5升腾烟系(方形bbox等轴, eRate上升平流)
    int sv=clamp(vTexIdx-122, 0, 9);
    bool cloudGrp=(sv<5);
    float sDens=clamp(uTypeVfx[12].x,0.0,1.5);
    float sSoft=clamp(uTypeVfx[12].y,0.0,1.5);
    // vfxC: 云组=「变化」0~1.5(eRate=eCtrl²×1.50缓滚);
    //       烟组=「升腾速度」0~10(0=冻结, 2.0默认=缓升, 10=急涌)
    float eCtrl=clamp(uTypeVfx[12].z, 0.0, cloudGrp?1.5:10.0);
    float eRate=(eCtrl<0.01)?0.0:(eCtrl*eCtrl*(cloudGrp?1.50:0.05));
    float densMul=1.0, absMul=0.55;
    float edgeW=1.0, wispy=0.45;
    int style=cloudGrp?1:5;
    float3 scl=float3(1.0,1.0,1.0);   // 云组扁盒/烟组方形bbox由变体给出
    float3 albedo=float3(1.0,1.0,1.0);
    bool brightCloud=true;
    if(sv==0){ // 白云(旧棉花白云) — 凝实/锐边/立体光照 (style4 专用)
     // densMul 跟随 sSoft(体积滑条): vfxB=0→几乎无云, vfxB=默认(0.85)→正常, vfxB=1.5→浓密
     // 幂曲线 pow(volK,0.4): 低值区快速衰减, 默认值附近保持高密度
     float volK=clamp(sSoft/1.5, 0.0, 1.0);
     densMul=lerp(0.02, 1.40, pow(volK, 0.4));
     absMul=1.05; scl=float3(0.98,1.10,0.98);
     edgeW=0.80; wispy=0.30; style=4;
    } else if(sv==1){ // 乌云(旧乌云01) — 扁平厚重, 水平铺展
     densMul=1.40; absMul=1.10; brightCloud=false; albedo=float3(0.28,0.30,0.34);
     edgeW=1.25; wispy=0.30; style=1; scl=float3(1.35,0.72,1.35);
    } else if(sv==2){ // 蒸气(旧水蒸气01) — 可见但弱于白云, 细丝
     densMul=1.30; absMul=0.72; scl=float3(1.12,0.98,1.12);
     edgeW=0.95; wispy=0.60; style=0;
    } else if(sv==3){ // 雾气(旧雾气01) — 薄于蒸气, 弱于白云
     densMul=1.15; absMul=0.52; scl=float3(1.00,1.12,1.00);
     edgeW=1.15; wispy=0.40; style=2;
    } else if(sv==4){ // 毒气(旧毒气01) — 黄绿
     densMul=1.40; absMul=0.75; brightCloud=false; albedo=float3(0.55,0.85,0.20);
     edgeW=1.10; wispy=0.40; style=3; scl=float3(1.05,1.00,1.05);
    } else if(sv==5){ // 热汽(旧沸腾水汽): 大团翻滚
     densMul=1.30; absMul=0.72; edgeW=0.95; wispy=0.60;
     scl=float3(1.10,1.10,1.10);
    } else if(sv==6){ // 酸雾(旧火山酸雾): 黄绿浓密
     densMul=1.40; absMul=0.75; brightCloud=false; albedo=float3(0.55,0.85,0.20);
     edgeW=1.10; wispy=0.40; scl=float3(1.05,1.05,1.05);
    } else if(sv==7){ // 炊烟(旧炊烟袅袅): 细瘦暖灰
     densMul=1.20; absMul=0.50; edgeW=1.0; wispy=0.55;
     scl=float3(0.66,0.66,0.66); brightCloud=false; albedo=float3(0.75,0.73,0.70);
    } else if(sv==8){ // 黑烟(旧浓密黑烟): 粗浓炭黑 (高absorb显暗)
     densMul=1.40; absMul=1.10; brightCloud=false; albedo=float3(0.13,0.12,0.11);
     edgeW=1.10; wispy=0.30; scl=float3(1.10,1.10,1.10);
    } else {          // 燃香(旧蜡烛余烟): 极细丝缕
     densMul=1.00; absMul=0.42; edgeW=1.0; wispy=0.60;
     scl=float3(0.44,0.44,0.44); brightCloud=false; albedo=float3(0.72,0.71,0.70);
    }
    float n=0.0;
     // sDens(密度滑条)只影响透明度(absorb), 不碰 densAmt → 禁止滑条改变云团大小
     // densAmt 用固定值, 保证云絮形状/体积不变; sDens 只调 absorb = 更浓/更淡
     dens=volCloudCore(p, scl, densMul, sSoft, eRate, vSeed, edgeW, wispy, style, n)*lifeGate;
    dens=clamp(dens, 0.0, 1.35);
    // 亮云固有色恒定 — 絮状只改 dens/alpha, 禁止边缘把 emit 压黑
     if(brightCloud){
      if(sv==0){
       // 白云(棉花): raymarch emitCol 用纯白固有色
       // 自定义颜色(vColor.rgb)已在后处理中作为光照色使用, 这里不重复应用
       emitCol=float3(1.0,1.0,1.0);
      } else {
       emitCol=applyUserColor(float3(1.0,1.0,1.0));
      }
     }
     else emitCol=applyUserColor(albedo);
     // sDens(密度滑条)只影响最终alpha透明度, 不碰 absorb/raymarch深度
     // absorb固定 → 云团形状/大小完全不变; sDens只控制整体稀薄/浓密
     absorb=dens*absMul;
 }
