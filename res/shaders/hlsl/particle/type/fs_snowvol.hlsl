 else if(type==6u){
  // 雪花: 10种风格 + 特效三轴强驱动
  // va蓬松=臂粗/填充/不透明  vb闪光=亮斑/发光  vc翻滚=图案自旋+Z厚度
  float va=clamp(uTypeVfx[6].x,0.0,1.5);
  float vb=clamp(uTypeVfx[6].y,0.0,1.5);
  float vc=clamp(uTypeVfx[6].z,0.0,1.5);
  int sv=clamp(vTexIdx-62,0,9);
  float r=length(p.xy);
  float ang=atan2(p.y,p.x)+vSeed*0.01 + uTime*(0.15+2.8*vc);
  float a6=snowFold60(ang);
  float hr=snowHexR(ang);
  // 蓬松→更厚; 翻滚→侧视更可见
  float zK=lerp(14.0,4.5,clamp(va/1.5,0.0,1.0))*lerp(1.0,0.55,clamp(vc/1.5,0.0,1.0));
  float zFlat=exp(-abs(p.z)*zK);
  float armW=0.022+0.055*va; // 臂宽随蓬松明显变粗
  float d=0.0;
  float3 snowCol=float3(0.95,0.96,0.98);
  if(sv==0){
   d=snowDendriteArms(r,a6,armW);
   d=max(d,exp(-r*r*(4.0+3.0*va)));
   snowCol=float3(0.96,0.975,0.99);
  } else if(sv==1){
   // 扇形板: 实心板+内部分枝, 无外轮廓亮边
   float plate=pow(max(0.0,1.0-r/(0.78*hr)),0.5)*(0.50+0.35*va);
   d=max(plate*0.55, snowDendriteArms(r,a6,armW*0.7)*plate);
   d=max(d,exp(-r*r*6.0));
   snowCol=float3(0.95,0.97,1.0);
  } else if(sv==2){
   float2 q=p.xy*float2(2.2,0.95); float pr=length(q); float pang=atan2(q.y,q.x);
   float body=pow(max(0.0,1.0-pr/(0.70*snowHexR(pang))),0.65)*(0.7+0.3*va);
   d=max(body,snowSoft(snowFold60(pang)*pr,0.045+0.03*va)*body);
   snowCol=float3(0.94,0.96,0.99);
  } else if(sv==3){
   d=snowDendriteArms(r,a6,armW+0.02);
   float tip=snowSoft(a6*r,0.12)*clamp(1.0-abs(r-0.72)/0.10,0.0,1.0)*0.65;
   d=max(d,tip);
   snowCol=float3(0.97,0.98,1.0);
  } else if(sv==4){
   float aw=0.055+0.04*va;
   d=snowDendriteArms(r,a6,aw);
   d=d>0.22?clamp(d*1.35,0.0,1.0):d*0.4;
   snowCol=float3(1.0,1.0,1.0);
  } else if(sv==5){
   float fluff=pow(clamp(1.0-r/(0.42+0.22*va),0.0,1.0),1.15);
   float stub=pow(snowSoft(a6*r,0.12+0.08*va)*clamp(1.0-r/0.82,0.0,1.0),1.05);
   d=max(fluff,stub);
   snowCol=float3(0.98,0.99,1.0);
  } else if(sv==6){
   // 几何晶: 粗分枝星, 禁止描边六边形框
   d=snowDendriteArms(r,a6,0.040+0.025*va);
   d=d>0.20?clamp(d*1.30,0.0,1.0):d*0.35;
   snowCol=float3(1.0,1.0,1.0);
  } else if(sv==7){
   // 符文晶: 辉光分枝+芯, 无外框/符环
   d=snowDendriteArms(r,a6,armW);
   float glow=exp(-r*r*5.0)*(0.55+0.3*vb);
   d=max(d,max(clamp(1.0-r/0.14,0.0,1.0),glow));
   snowCol=lerp(float3(0.75,0.92,1.0),float3(0.55,0.95,1.0),clamp(glow+vb*0.3,0.0,1.0));
  } else if(sv==8){
   for(int i=0;i<6;i++){
    float a0=(float)i*1.0471976;
    float sa=ang-a0-r*2.6; sa=glMod(sa+3.14159265,6.2831853)-3.14159265;
    d=max(d,snowSoft(abs(sa)*r,armW+0.02)*clamp(1.0-r/0.88,0.0,1.0));
   }
   d=max(d,snowDendriteArms(r,snowFold60(ang+r*2.6),armW*0.55)*0.55);
   d=max(d,exp(-r*r*6.0));
   float hs=0.5+0.5*sin(ang*3.0+r*4.0);
   snowCol=lerp(float3(0.55,0.75,1.0),float3(0.85,0.55,1.0),hs);
  } else {
   for(int layer=0;layer<3;layer++){
    float pa=snowFold60(ang+(float)layer*0.15);
    d=max(d,snowDendriteArms(r,pa,0.040-(float)layer*0.008)*(1.0-(float)layer*0.12));
   }
   d=max(d,exp(-r*r*6.5));
   float hue=frac(ang/6.2831853+r*0.2+0.55);
   float3 prism=0.5+0.5*cos(6.2831853*(hue+float3(0.0,0.33,0.67)));
   snowCol=lerp(float3(0.95,0.97,1.0),prism,0.35+0.25*vb);
  }
  // 蓬松 → 整体密度/不透明; 闪光 → 亮斑
  float densMul=0.85+1.1*va;
  dens=d*zFlat*(1.0-smoothstep(0.55,0.92,r))*volSoftBound(p)*lifeGate*densMul;
  float n=volFbm2(volNoiseP(p*4.5,vSeed,float3(0.0,0.0,0.0),tSlow*(0.1+0.5*vc)));
  float spark=pow(max(n,0.0),lerp(8.0,3.5,clamp(vb/1.5,0.0,1.0)))*vb*(0.55+0.9*vb)*zFlat*volSoftBound(p);
  dens=clamp(dens+spark,0.0,1.8);
  emitCol=applyUserColor(snowCol)*(1.4+1.2*vb+0.35*va);
  absorb=dens*(0.22+0.18*va); // 更易积不透明
 }