 else if(type==15u || (type==7u && splash>=1.5)){
  // 水波: 雨落地相位与独立水波(type15)同 dens / 同 VFX — 形状禁止另改
  float va=uTypeVfx[15].x, vb=uTypeVfx[15].y, vc=uTypeVfx[15].z;
  float rad=length(p.xy);
  float te=max(lifeT,0.08);
  float imp=max(clamp(vImpactStr,0.0,2.0),0.8);
  float rainScale=1.0;
  float rainAmp=(type==7u)?clamp(uTypeVfx[7].z,0.0,1.5):1.0;
  float aAcc=0.0;
  float crest=0.0;
  int rings=2+(int)clamp(va*2.0,0.0,2.0);
  for(int k=0;k<3;k++){
   if(k>=rings)break;
   float ringR=(0.05+te*(0.58+0.32*vc+(float)k*0.13)*imp)*rainScale;
   float atten=exp(-(float)k*0.5)*exp(-te*0.4)*lifeGate;
   float softW=(1.85+1.25*vb)/max(rainScale,0.2);
   float dR=rad-ringR;
    float dRW=dR*softW, dRC=dR*(softW*2.8);   // #3113 pow(x,2)→x*x (dR可负, 消pow负底数NaN隐患)
    float w=exp(-dRW*dRW);
    float rippleN=0.5+0.5*perlin3D(float3(p.xy*3.2+(float)k*1.7, vSeed*0.01+te*1.8));
    w*=lerp(0.85, 1.1, rippleN);
    aAcc+=w*atten;
    // 脊线更尖: softW*2.8 → 高光带宽远小于水体环 (形状参数勿改, 只靠 STEPS/网格提分辨率)
    crest+=exp(-dRC*dRC)*atten*(0.7+0.3*rippleN);
  }
  float hollow=smoothstep(0.012*rainScale, (0.09+0.05*te)*rainScale, rad);
  float zSoft=exp(-abs(p.z)*4.5);
  float shape=aAcc*zSoft*hollow*2.4;
  shape*=volSoftBound(p)*volSoftEllipsoid(p,float3(0.9,0.9,1.55));
  float n=volFbm2(volNoiseP(float3(p.xy*2.0,p.z*1.6),vSeed,float3(0.0,0.0,0.0),tSlow*0.1));
  shape*=0.72+0.28*n;
  dens=shape*0.48*rainAmp;
  float aniso=pow(clamp(1.0-abs(p.z)*1.2,0.0,1.0), 3.5);
  // 仅暗体密度; 白高光只在最终折射 pass (crest 只影响吸收厚薄)
  emitCol=applyUserColor(float3(0.03,0.08,0.13)*(0.45+0.55*aniso));
  absorb=dens*(0.28+0.10*clamp(crest,0.0,1.0));
}