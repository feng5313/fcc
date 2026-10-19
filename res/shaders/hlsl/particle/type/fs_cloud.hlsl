 else if(type==11u){
  // 蒸汽/云雾: 各模型形态必须可辨 — 蒸汽细丝 ≠ 白云积云 ≠ 雾气薄纱
  int sv=clamp(vTexIdx-112, 0, 9);
  float sDens=clamp(uTypeVfx[11].x,0.0,1.5);
  float sSoft=clamp(uTypeVfx[11].y,0.0,1.5);
  float eCtrl=clamp(uTypeVfx[11].z,0.0,1.5);
  float eRate=(eCtrl<0.01)?0.0:(eCtrl*eCtrl*1.50);
  float densMul=1.0, absMul=0.55;
  float edgeW=1.0, wispy=0.45;
  int style=3;
  float3 scl=float3(1.0,1.0,1.0);
  float3 albedo=float3(1.0,1.0,1.0);
  bool brightCloud=true;
  // 水汽白云(sv4)/棉花白云(sv5)
  if(sv==0){ // 水蒸气01 — 可见但弱于白云
   densMul=1.30; absMul=0.72; scl=float3(1.12,0.98,1.12);
   edgeW=0.95; wispy=0.60; style=0;
  } else if(sv==1){ // 水蒸气02
   densMul=1.35; absMul=0.74; scl=float3(1.06,1.00,1.06);
   edgeW=1.05; wispy=0.55; style=0;
  } else if(sv==2){ // 毒气01
   densMul=1.40; absMul=0.75; brightCloud=false; albedo=float3(0.55,0.85,0.20);
   edgeW=1.10; wispy=0.40; style=3; scl=float3(1.05,1.00,1.05);
  } else if(sv==3){ // 毒气02
   densMul=1.35; absMul=0.75; brightCloud=false; albedo=float3(0.55,0.30,0.75);
   edgeW=1.15; wispy=0.35; style=3; scl=float3(1.02,1.02,1.02);
   } else if(sv==4){ // 水汽白云 — 饱满圆润棉絮
    densMul=1.25; absMul=1.00; scl=float3(1.05,1.05,1.05);
    edgeW=0.95; wispy=0.60; style=1;
    } else if(sv==5){ // 棉花白云 — 凝实/锐边/立体光照 (style4 专用)
     // densMul 跟随 sSoft(体积滑条): vfxB=0→几乎无云, vfxB=默认(0.85)→正常, vfxB=1.5→浓密
     // 幂曲线 pow(volK,0.4): 低值区快速衰减, 默认值附近保持高密度
     float volK = clamp(sSoft/1.5, 0.0, 1.0);
     densMul = lerp(0.02, 1.40, pow(volK, 0.4));
     absMul=1.05; scl=float3(0.98,1.10,0.98);
     edgeW=0.80; wispy=0.30; style=4;
  } else if(sv==6){ // 乌云01 — 扁平厚重, 水平铺展 (与白云形态对比)
   densMul=1.40; absMul=1.10; brightCloud=false; albedo=float3(0.28,0.30,0.34);
   edgeW=1.25; wispy=0.30; style=1; scl=float3(1.35,0.72,1.35);
  } else if(sv==7){ // 乌云02 — 更扁更厚, 垂落感
   densMul=1.45; absMul=1.15; brightCloud=false; albedo=float3(0.18,0.20,0.24);
   edgeW=1.30; wispy=0.25; style=1; scl=float3(1.40,0.65,1.40);
  } else if(sv==8){ // 雾气01 — 薄于蒸汽, 弱于白云
   densMul=1.15; absMul=0.52; scl=float3(1.00,1.12,1.00);
   edgeW=1.15; wispy=0.40; style=2;
  } else { // 雾气02
   densMul=1.10; absMul=0.48; scl=float3(0.98,1.15,0.98);
   edgeW=1.20; wispy=0.35; style=2;
  }
  float n=0.0;
  // sDens(密度滑条)只影响透明度(absorb), 不碰 densAmt → 禁止滑条改变云团大小
  // densAmt 用固定值, 保证云絮形状/体积不变; sDens 只调 absorb = 更浓/更淡
   dens=volCloudCore(p, scl, densMul, sSoft, eRate, vSeed, edgeW, wispy, style, n)*lifeGate;
  dens=clamp(dens, 0.0, 1.35);
  // 亮云固有色恒定 — 絮状只改 dens/alpha, 禁止边缘把 emit 压黑
   if(brightCloud){
       if(sv==5){
        // 棉花白云: raymarch emitCol 用纯白固有色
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