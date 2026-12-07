 if(type==7u && splash<0.5){
  // 雨丝: 速度对齐的极细软胶囊 (非冰柱面片)
  float va=uTypeVfx[7].x;
  float spd=max(length(vVel.xy),40.0);
  // 软胶囊要有 ≥3px 屏宽, 同时保持细长感 (非冰柱)
  float thin=38.0+22.0*va+clamp(spd*0.05,0.0,22.0);
  float r=length(p.xz);
  float body=exp(-r*r*thin);
   float along=(1.0-smoothstep(0.3,1.1,abs(p.y)));
   float tipB=abs(abs(p.y)-0.7)*2.8;   // #3113 pow(x,2)→x*x
   float tip=exp(-r*r*(thin*1.6))*exp(-tipB*tipB);
  dens=(body*along*1.6+tip*0.9)*lifeGate;
  dens*=0.88+0.12*volFbm2(volNoiseP(p*float3(7.0,1.6,7.0),vSeed,adv,tSlow*0.25));
  emitCol=applyUserColor(float3(0.85,0.88,0.93))*3.0;
  absorb=dens*0.18;
}