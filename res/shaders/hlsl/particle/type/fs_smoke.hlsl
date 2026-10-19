   else if(type==12u){
    // === 升腾烟系(mesh体积): 参照云雾type11 volCloudCore ===
   // 唯一区别: scl改方形bbox(等轴); eRate由「升腾速度」vfxC(0~10)驱动上升平流
   // 3水蒸气(sv0-2) / 3热雾(sv3-5) / 4烟(sv6-9)
   int sv=clamp(vTexIdx-122, 0, 9);
   float sDens=clamp(uTypeVfx[12].x,0.0,1.5);
   float sSoft=clamp(uTypeVfx[12].y,0.0,1.5);
   // 升腾速度(vfxC 0~10)映射云雾eRate: 0=冻结, 2.0(默认)=缓升, 10=急涌
   float eCtrl=clamp(uTypeVfx[12].z,0.0,10.0);
   float eRate=(eCtrl<0.01)?0.0:(eCtrl*eCtrl*0.05);
   float densMul=1.0, absMul=0.55;
   float edgeW=1.0, wispy=0.45;
   int style=0;
   float3 scl=float3(1.0,1.0,1.0);       // 方形bbox: 等轴 (云雾是扁盒scl.y<1)
   float3 albedo=float3(1.0,1.0,1.0);
    bool brightCloud=true;
    if(sv==0){        // 沸腾水汽: 大团翻滚
     densMul=1.30; absMul=0.72; edgeW=0.95; wispy=0.60; style=5;
     scl=float3(1.10,1.10,1.10);
    } else if(sv==1){ // 温泉水汽: 柔和半透
     densMul=1.35; absMul=0.74; edgeW=1.05; wispy=0.55; style=5;
     scl=float3(1.06,1.06,1.06);
    } else if(sv==2){ // 蒸汽熨斗: 细束
     densMul=1.10; absMul=0.50; edgeW=1.0; wispy=0.60; style=5;
     scl=float3(0.72,0.72,0.72);
    } else if(sv==3){ // 桑拿热雾: 白浊浓密
     densMul=1.25; absMul=1.00; edgeW=0.95; wispy=0.60; style=5;
     scl=float3(1.05,1.05,1.05);
    } else if(sv==4){ // 温泉热雾: 宽展薄层
     densMul=1.25; absMul=1.00; edgeW=0.95; wispy=0.60; style=5;
     scl=float3(1.35,1.35,1.35);
    } else if(sv==5){ // 火山酸雾: 黄绿浓密
     densMul=1.40; absMul=0.75; brightCloud=false; albedo=float3(0.55,0.85,0.20);
     edgeW=1.10; wispy=0.40; style=5;
     scl=float3(1.05,1.05,1.05);
    } else if(sv==6){ // 炊烟袅袅: 细瘦暖灰
     densMul=1.20; absMul=0.50; edgeW=1.0; wispy=0.55; style=5;
     scl=float3(0.66,0.66,0.66); brightCloud=false; albedo=float3(0.75,0.73,0.70);
    } else if(sv==7){ // 浓密黑烟: 粗浓炭黑 (乌云style3同构: 高absorb显暗)
     densMul=1.40; absMul=1.10; brightCloud=false; albedo=float3(0.13,0.12,0.11);
     edgeW=1.10; wispy=0.30; style=5;
     scl=float3(1.10,1.10,1.10);
    } else if(sv==8){ // 香炉青烟: 细瘦青灰
     densMul=1.15; absMul=0.50; edgeW=1.0; wispy=0.55; style=5;
     scl=float3(0.60,0.60,0.60); brightCloud=false; albedo=float3(0.62,0.68,0.64);
    } else {          // 蜡烛余烟: 极细丝缕
     densMul=1.00; absMul=0.42; edgeW=1.0; wispy=0.60; style=5;
     scl=float3(0.44,0.44,0.44); brightCloud=false; albedo=float3(0.72,0.71,0.70);
    }
    float n=0.0;
     dens=volCloudCore(p, scl, densMul, sSoft, eRate, vSeed, edgeW, wispy, style, n)*lifeGate;
   dens=clamp(dens, 0.0, 1.35);
   if(brightCloud){
    emitCol=applyUserColor(float3(1.0,1.0,1.0));
   } else {
    emitCol=applyUserColor(albedo);
   }
   absorb=dens*absMul;

}