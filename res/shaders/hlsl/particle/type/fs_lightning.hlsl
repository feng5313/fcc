 else if(type==9u){
  // ========== 闪电种类 — 3D 动态体积电弧 (禁止固定折线棍) ==========
  // 0云地直闪 1分叉云地 2云间横闪 3珠闪 4面闪
  // 5紫电 6青电 7球闪 8多回击 9蛛网闪
  int sv=clamp(vTexIdx-92, 0, 9);
  float lenCtrl=clamp(uTypeVfx[9].x,0.0,1.5);
  float jagCtrl=clamp(uTypeVfx[9].y,0.0,1.5);
  float forkCtrl=clamp(uTypeVfx[9].z,0.0,1.5);
  float seedN=frac(vSeed*0.013);
  float epoch=floor(uTime*(5.5+(float)sv*1.2)+seedN*17.0);
  float tAnim=uTime*(9.0+(float)sv*2.5)+seedN*40.0+lifeT*4.0;
  float lifePulse=smoothstep(0.0,0.015,vLifeRatio)*smoothstep(0.0,0.18,1.0-vLifeRatio*0.25);
  float flash=lerp(0.72,1.0,vBlink)*lifePulse;
  float jag=(0.12+0.58*jagCtrl)*lerp(0.75,1.35,(float)(sv%3)*0.45);
  float thick=(0.022+0.034*lenCtrl)*lerp(0.88,1.28,(float)((sv/3)%3)*0.4);
  if(sv==3) thick*=0.68;
  if(sv==4) thick*=1.85;
  if(sv==7) thick*=1.55;
  int forks=0;
  if(sv==1||sv==9) forks=2+(int)clamp(forkCtrl*3.0,0.0,4.0);
  else if(sv==0) forks=(int)clamp(forkCtrl*1.5,0.0,2.0);
  else if(sv==5||sv==6) forks=1+(int)clamp(forkCtrl*2.0,0.0,3.0);
  else if(sv==8) forks=3+(int)clamp(forkCtrl*2.0,0.0,3.0);
  float3 colCore=max(vColor.rgb, float3(0.05,0.05,0.05));
  float3 colGlow=(length(uLtGlow)>0.01)?uLtGlow:float3(0.55,0.78,1.0);
  if(sv==5){ colCore=lerp(colCore,float3(0.95,0.85,1.0),0.35); colGlow=lerp(colGlow,float3(0.72,0.40,1.0),0.5); }
  else if(sv==6){ colCore=lerp(colCore,float3(0.85,1.0,0.98),0.35); colGlow=lerp(colGlow,float3(0.25,0.95,0.85),0.5); }
  else if(sv==4){ colCore=lerp(colCore,float3(1.0,0.97,0.90),0.25); }
  else if(sv==7){ colCore=lerp(colCore,float3(1.0,0.95,0.75),0.25); }
  dens=0.0; emitCol=float3(0.0,0.0,0.0); absorb=0.0;
  float3 pAnim=lightningSampleWarp(p, tAnim, seedN, jag);
  if(sv==7){
   // 球闪: 漂移核心 + 旋转螺旋弧 (3D)
   float3 cCenter=float3(sin(tAnim*1.7)*0.10, cos(tAnim*2.1)*0.08, sin(tAnim*1.4)*0.09);
   float dBall=length(pAnim-cCenter)-0.20;
   float coreB=exp(-max(dBall,0.0)*max(dBall,0.0)/(thick*thick*1.1));
   float glowB=exp(-max(dBall+0.14,0.0)/(thick*3.8))*0.58;
   float arcCore=0.0;
   for(int k=0;k<5;k++){
    float ang=tAnim*3.8+(float)k*1.256+seedN*2.0;
    float rr=0.26+0.07*sin(tAnim*4.5+(float)k*1.9);
    float3 prev=cCenter+float3(cos(ang)*rr, -0.22, sin(ang)*rr);
    prev=lightningPtWarp(prev, 0.0, tAnim, seedN, jag*0.7, sv);
    for(int s=1;s<7;s++){
     float u=(float)s/6.0;
     float a2=ang+u*3.14159*1.35;
     float3 cur=cCenter+float3(cos(a2)*rr*(1.0-u*0.25), (u-0.5)*0.55, sin(a2)*rr*(1.0-u*0.25));
     cur=lightningPtWarp(cur, u, tAnim+(float)k*0.4, seedN, jag*0.65, sv);
     float seg=sdSegment(pAnim, prev, cur);
     float pulse=0.55+0.45*sin(tAnim*24.0-u*10.0+(float)k);
     arcCore=max(arcCore, exp(-seg*seg/(thick*thick*pulse*0.48)));
     prev=cur;
    }
   }
   dens=(coreB*1.9+glowB+arcCore*1.25)*lifeGate;
   emitCol=(applyUserColor(colCore)*(coreB*10.0+arcCore*6.0)+applyUserColor(colGlow)*glowB*2.4)*flash;
   absorb=dens*0.03;
  } else if(sv==4){
   // 面闪: 3D 湍流弧网 (非固定 Z 薄片)
   float coreS=0.0, glowS=0.0;
   for(int k=0;k<6;k++){
    float ph=tAnim*1.35+(float)k*1.05+seedN*3.0;
    float3 a=float3(sin(ph)*0.55, 0.35+0.38*sin(ph*0.65), cos(ph*0.85)*0.42);
    float3 b=float3(sin(ph+1.35)*0.72, -0.42+0.12*sin(ph*1.2), cos(ph*0.7+0.8)*0.55);
    a=lightningPtWarp(a, frac(ph*0.2), tAnim, seedN, jag*1.1, sv);
    b=lightningPtWarp(b, frac(ph*0.2+0.5), tAnim+0.6, seedN, jag*1.1, sv);
    float seg=sdSegment(pAnim, a, b);
    float pulse=0.50+0.50*sin(tAnim*19.0+(float)k*2.3);
    coreS=max(coreS, exp(-seg*seg/(thick*thick*pulse*0.62)));
    glowS=max(glowS, exp(-seg/(thick*4.5))*0.50);
   }
   float n=perlin3D(pAnim*3.2+float3(tAnim*0.4,seedN,0.0))*0.5+0.5;
   dens=(coreS*1.6+glowS*0.55)*(0.42+0.58*n)*lifeGate;
   emitCol=applyUserColor(lerp(colGlow,colCore,n))*dens*(5.5+2.0*lenCtrl)*flash;
   absorb=dens*0.02;
  } else {
   const int SEGS=12;
   float coreMax=0.0, glowMax=0.0;
   int strokeCount=(sv==8)?3:1;
   for(int stroke=0;stroke<3;stroke++){
    if(stroke>=strokeCount) break;
    float stOff=(float)stroke*0.41+seedN;
    float stAnim=tAnim+stOff*11.0;
    float stEpoch=epoch+(float)stroke*3.0;
    float stFlash=(sv==8)?smoothstep(0.0,0.12,frac(stAnim*0.65+stOff))*smoothstep(0.55,0.08,frac(stAnim*0.65+stOff)):1.0;
    float3 pts[13];
    if(sv==2){
     pts[0]=float3(-0.95, (seedN-0.5)*0.35, sin(stAnim*0.9)*0.12);
     pts[SEGS]=float3(0.95, (frac(seedN*3.1)-0.5)*0.35, sin(stAnim*1.1+1.0)*0.22);
    } else {
     pts[0]=float3(sin(stAnim*0.35)*0.06, 0.98, cos(stAnim*0.42)*0.05);
     pts[SEGS]=float3((frac(seedN*7.1+stEpoch*0.03)-0.5)*jag*0.38, -0.98, (frac(seedN*3.3+stEpoch*0.05)-0.5)*jag*0.28);
    }
    for(int i=1;i<SEGS;i++) pts[i]=lerp(pts[0],pts[SEGS],(float)i/(float)SEGS);
    for(int iter=0;iter<3;iter++){
     int step=SEGS>>iter; if(step<1)break;
     for(int i=step;i<SEGS;i+=step){
      float h=frac(sin((19.0+(float)i*23.1+seedN*110.0+stEpoch*2.9+(float)iter*9.0)*0.017)*43758.5);
      float h2=frac(sin((7.0+(float)i*41.0+seedN*50.0+stEpoch)*0.023)*24634.1);
      float amp=jag*(0.55/(float)(iter+1))*(0.25+0.75*(float)i/(float)SEGS);
      if(sv==2){ pts[i].y+=(h-0.5)*2.0*amp; pts[i].z+=(h2-0.5)*2.0*amp*0.75; }
      else { pts[i].x+=(h-0.5)*2.0*amp; pts[i].z+=(h2-0.5)*2.0*amp*0.65; }
     }
    }
    for(int i=0;i<=SEGS;i++){
     float along=(float)i/(float)SEGS;
     pts[i]=lightningPtWarp(pts[i], along, stAnim, seedN+stOff*0.17, jag, sv);
    }
    if(sv==3){
     // 珠闪: 光珠沿路径奔跑 (3D 球体, 非静态断线)
     float travel=frac(stAnim*0.38+seedN);
     for(int b=0;b<8;b++){
      if(b>=8) break;
      float bt=frac((float)b*0.125+travel);
      int bi=min((int)(bt*(float)SEGS), SEGS-1);
      float segT=frac(bt*(float)SEGS);
      float3 bp=lerp(pts[bi], pts[bi+1], segT);
      bp=lightningPtWarp(bp, bt, stAnim+(float)b*0.3, seedN, jag*0.85, sv);
      float bd=length(pAnim-bp);
      float pulse=0.65+0.35*sin(stAnim*28.0-(float)b*1.7);
      coreMax=max(coreMax, exp(-bd*bd/(thick*thick*0.42*pulse))*1.35);
      glowMax=max(glowMax, exp(-bd/(thick*3.5))*0.45);
     }
     for(int i=0;i<SEGS;i++){
      float along=((float)i+0.5)/(float)SEGS;
      float beadVis=smoothstep(0.28,0.72,0.5+0.5*sin(along*18.0-stAnim*6.0+seedN*8.0));
      float seg=sdSegment(pAnim, pts[i], pts[i+1]);
      float pulse=0.45+0.55*sin(stAnim*20.0-along*11.0);
      coreMax=max(coreMax, exp(-seg*seg/(thick*thick*pulse*0.55))*beadVis*0.35);
     }
    } else {
     for(int i=0;i<SEGS;i++){
      float along=((float)i+0.5)/(float)SEGS;
      float pulse=0.48+0.52*sin(stAnim*22.0-along*13.0+seedN*2.0);
      float seg=sdSegment(pAnim, pts[i], pts[i+1]);
      coreMax=max(coreMax, exp(-seg*seg/(thick*thick*pulse*0.52))*stFlash);
      glowMax=max(glowMax, exp(-seg/(thick*4.8))*0.52*stFlash);
     }
    }
    if(sv==8 && stroke==0){
     for(int k=0;k<3;k++){
      if(k>=strokeCount) break;
      float ox=((float)k-1.0)*(0.10+0.04*sin(stAnim*2.0+(float)k));
      for(int i=0;i<SEGS;i++){
       float3 a2=pts[i]+float3(ox, sin(stAnim*3.5+(float)i*0.4)*0.04, ox*0.45);
       float3 b2=pts[i+1]+float3(ox, sin(stAnim*3.5+(float)(i+1)*0.4)*0.04, ox*0.45);
       float seg=sdSegment(pAnim, a2, b2);
       float stF=smoothstep(0.0,0.15,frac(stAnim*0.55+(float)k*0.33));
       coreMax=max(coreMax, exp(-seg*seg/(thick*thick*0.58))*stF*0.85);
      }
     }
    }
    float dFork=1e5;
    for(int f=0;f<6;f++){
     if(f>=forks) break;
     float ff=(float)f;
     float h0=frac(sin((41.0+ff*17.0+seedN*70.0+stEpoch)*0.019)*23421.1);
     int bi=clamp(2+(int)(h0*(float)(SEGS-4)),1,SEGS-2);
     float3 fa=pts[bi];
     float side=sign(h0-0.5); if(abs(side)<0.1) side=1.0;
     int fjMax=(sv==9)?5:3;
     for(int j=0;j<5;j++){
      if(j>=fjMax) break;
      float fj=(float)(j+1);
      float hj=frac(sin((55.0+ff*13.0+fj*29.0+seedN*40.0+stEpoch)*0.021)*19283.7);
      float forkPulse=0.55+0.45*sin(stAnim*16.0+ff*2.5+fj*1.1);
      float3 fb;
      if(sv==9)
       fb=fa+float3(side*(0.16+0.38*forkCtrl*forkPulse)*(0.5+0.5*hj), -0.04-0.03*fj+sin(stAnim*5.0+fj)*0.03, (hj-0.5)*jag*0.75);
      else
       fb=fa+float3(side*(0.14+0.32*forkCtrl*forkPulse)*(0.55+0.45*hj), -0.10-0.08*fj, (hj-0.5)*jag*0.45);
      fb=lightningPtWarp(fb, (float)bi/(float)SEGS+fj*0.07, stAnim+ff, seedN, jag*0.9, sv);
      dFork=min(dFork, sdSegment(pAnim, fa, fb));
      fa=fb;
     }
    }
    if(dFork<1e4){
     glowMax=max(glowMax, exp(-dFork/(thick*4.2))*0.48*stFlash);
     coreMax=max(coreMax, exp(-dFork*dFork/(thick*thick*0.62))*0.75*stFlash);
    }
   }
   dens=(coreMax*1.75+glowMax*0.50)*lifeGate;
   emitCol=(applyUserColor(colCore)*coreMax*11.5 + applyUserColor(colGlow)*glowMax*2.5)*flash;
   absorb=dens*0.02;
  }
}