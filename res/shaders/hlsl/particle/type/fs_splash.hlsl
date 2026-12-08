 else if((type==7u && splash<1.5) || type==14u){
  // 水花: 皇冠溅射 — 雨落地用雨 VFX; 独立水花用 type14
  float va=(type==7u)?clamp(uTypeVfx[7].z,0.0,1.5):uTypeVfx[14].x;
  float vb=(type==7u)?lerp(0.65,1.1,clamp(uTypeVfx[7].y,0.0,1.5)/1.5):uTypeVfx[14].y;
  float vc=(type==7u)?0.55:uTypeVfx[14].z;
  float t=max(lifeT,0.05);
  float imp=max(clamp(vImpactStr,0.0,2.0), 0.95);
  float scale=1.0;
  float rainAmp=(type==7u)?clamp(0.55+0.7*uTypeVfx[7].z,0.0,1.6):1.0;
  float2 bias=vImpact*(0.10+0.14*imp)*scale;
  float2 pq=float2(p.x, p.z)-bias*t;
  float rad=length(pq);
  float h=p.y;
  float ang=atan2(pq.y, pq.x);
  // 贴地薄垫 (撞击坑)
  float pad=exp(-rad*rad*(5.5/max(scale,0.2)))*exp(-abs(h)*14.0)*0.55*(1.0-t*0.7);
  // 升起的冠环 (Milk crown)
  float crownR=(0.10+t*(0.38+0.28*vc)*imp)*scale;
  float crownH=(0.08+(0.42+0.28*va)*imp*(1.0-t*0.85))*scale;
   float dCr=(rad-crownR)*(16.0+10.0*vb)/max(scale,0.2);   // #3113 pow(x,2)→x*x
   float dCh=(h-crownH)*7.5;
   float crown=exp(-dCr*dCr);
   crown*=exp(-dCh*dCh);
  crown*=smoothstep(-0.05, 0.04, h);
  // 径向溅射柱 (spokes)
  float spokes=0.0;
  int nSp=12;
  for(int s=0;s<12;s++){
   if(s>=nSp)break;
   float a0=(float)s*6.2831853/(float)nSp+vSeed*0.013;
   float dAng=abs(atan2(sin(ang-a0), cos(ang-a0)));
   float spokeR=(0.12+t*(0.55+0.25*vb)*imp)*scale*(0.75+0.25*frac((float)s*0.17+vSeed*0.001));
   float spokeH=(0.10+0.55*imp*(1.0-t)*frac((float)s*0.29+0.11))*scale;
    float dSp=(rad-spokeR)*9.0, dSh=(h-spokeH)*5.5;   // #3113 pow(x,2)→x*x
    float wall=exp(-dAng*dAng*(70.0+40.0*vb))*exp(-dSp*dSp);
    wall*=exp(-dSh*dSh)*smoothstep(-0.02,0.06,h);
   spokes+=wall;
  }
  // 尖端飞沫珠
  float beads=0.0;
  int nBead=14;
  for(int s=0;s<14;s++){
   if(s>=nBead)break;
   float a0=(float)s*0.4488+vSeed*0.019;
   float2 dir=normalize(float2(cos(a0),sin(a0))+bias*0.35);
   float dropR=(0.18+t*(0.62+0.28*vb)*imp)*scale*(0.55+0.45*frac((float)s*0.23+vSeed*0.001));
   float hz=(0.12+0.55*imp*(1.0-t)*frac((float)s*0.31+0.07))*scale;
   float beadR=0.045*scale*(0.7+0.5*frac((float)s*0.41));
   float bd=exp(-length(float3(pq-dir*dropR, h-hz))/max(beadR,0.02));
   beads+=pow(bd, 1.6);
  }
  float shape=(pad*0.9 + crown*(1.6+0.8*va) + spokes*(1.3+1.1*vb) + beads*(1.1+0.9*vb))*lifeGate;
  // 仅轻软边, 禁止大椭圆抹成水滴团
  shape*=lerp(0.55, 1.0, volSoftBound(p));
  dens=clamp(shape, 0.0, 4.0)*0.42*rainAmp;
  float ndv=clamp(1.0-abs(p.z)*1.05,0.0,1.0);
  float aniso=pow(ndv, 4.0);
  emitCol=applyUserColor(float3(0.03,0.08,0.14)*(0.45+0.55*aniso));
  absorb=dens*0.36;
}