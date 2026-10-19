 else if(type==10u){
  // ========== 火焰 — 软体积气柱 (禁止角向十字瓣 / 盒面片感) ==========
  // 0篝火 1火炬 2炉火 3野火 4蓝焰 5绿磷 6白热 7余烬 8喷射 9地火丛
  int sv=clamp(vTexIdx-102, 0, 9);
  float fInt=0.55+0.95*uTypeVfx[10].x;
  float fTurb=0.65+1.55*uTypeVfx[10].y;
  float fHeat=0.50+0.80*uTypeVfx[10].z;
  float rise=clamp(max(vVel.y,0.0)/100.0,0.0,1.4);
  float tAnim=uTime*(1.25+0.85*fTurb)+vSeed*0.01;
  float fat=1.0, tall=1.0, coreK=4.5, warp=0.10, tipSoft=0.0, baseSoft=0.0, hollow=0.0, sparse=0.0;
  if(sv==0){ fat=1.55; tall=0.78; coreK=3.2; warp=0.12; }              // 篝火
  else if(sv==1){ fat=0.48; tall=1.70; coreK=11.0; warp=0.05; tipSoft=0.1; } // 火炬
  else if(sv==2){ fat=1.05; tall=0.92; coreK=6.5; warp=0.07; hollow=0.22; tipSoft=0.2; } // 炉火
  else if(sv==3){ fat=1.90; tall=1.10; coreK=2.2; warp=0.18; }              // 野火
  else if(sv==4){ fat=0.72; tall=1.30; coreK=7.5; warp=0.08; }              // 蓝焰
  else if(sv==5){ fat=0.95; tall=1.00; coreK=4.0; warp=0.14; sparse=0.28; } // 绿磷
  else if(sv==6){ fat=0.78; tall=1.10; coreK=7.0; warp=0.05; hollow=0.30; } // 白热
  else if(sv==7){ fat=1.40; tall=0.58; coreK=2.8; warp=0.16; sparse=0.48; baseSoft=0.12; } // 余烬
  else if(sv==8){ fat=0.36; tall=1.95; coreK=18.0; warp=0.03; }             // 喷射
  else { fat=2.15; tall=0.50; coreK=1.9; warp=0.14; tipSoft=0.30; }         // 地火
  warp *= (0.55+0.70*fTurb/2.2);
  float3 pF=p;
  // 上升平流扭曲 — 连续噪声, 禁止 sin(n*ang) 十字瓣
  float3 wp=pF*float3(1.8/fat, 1.2/tall, 1.8/fat)+float3(0.0,-tAnim*0.70,0.0);
  pF.x += (perlin3D(wp+float3(0,3,0))-0.0)*warp*1.1;
  pF.z += (perlin3D(wp+float3(5,0,2))-0.0)*warp*1.1;
  pF.y += (perlin3D(wp+float3(1,7,3))-0.0)*warp*0.35;
  float yN=clamp((pF.y+1.0)*0.5, 0.0, 1.0);
  float rXZ=length(pF.xz);
  // 半径随高度收束的软椭圆柱
  float rad = lerp(0.55*fat, 0.12*fat, pow(yN, 0.75));
  float core = exp(-(rXZ*rXZ)/(max(rad*rad,1e-4)*2.2/max(coreK*0.25,0.5)));
  float body = smoothstep(rad*1.55, rad*0.35, rXZ);
  float env = lerp(body, core, 0.55);
  env *= smoothstep(-0.98+baseSoft, -0.20, pF.y);
  env *= smoothstep(1.08-tipSoft, 0.12+tipSoft*0.4, pF.y);
  // 盒边强衰减 — 消灭立方体面片剪影
  float boxSoft = volSoftBound(p);
  env *= pow(clamp(boxSoft,0.0,1.0), 1.35);
  float3 np=volNoiseP(pF*float3(2.2,1.5,2.2)+float3(0.0,-tAnim*0.55,0.0), vSeed, adv*0.7, 0.0);
  float n=volFbm2(np);
  float n2=perlin3D(np*2.1)*0.5+0.5;
  // 气态明暗: 下限保留连通, 禁止挖成碎十字
  float billow=lerp(0.40, 1.20, pow(smoothstep(0.10,0.75,n), 1.05))*lerp(0.75,1.15,n2);
  if(sparse>0.01) billow*=lerp(1.0-sparse*0.7, 1.0, smoothstep(sparse*0.4, sparse+0.2, n2));
  dens=env*billow*lifeGate;
  dens=clamp(dens*(0.90+0.40*fInt),0.0,1.65);
  dens*=(1.0-hollow*smoothstep(0.08,0.38,length(pF*float3(1.15,0.65,1.15))));
  float temp=clamp((0.20+dens*0.70)*(0.72+0.38*(-pF.y+0.15)+0.18*rise+0.22*core)*fHeat,0.0,0.93);
  float3 bb=fireBody(temp);
  if(sv==4) bb=lerp(float3(0.05,0.18,0.85),float3(0.55,0.85,1.0),temp);
  else if(sv==5) bb=lerp(float3(0.04,0.30,0.06),float3(0.40,0.95,0.30),temp);
  else if(sv==6) bb=lerp(float3(0.9,0.35,0.05),float3(1.0,0.98,0.90),temp);
  else if(sv==7) bb=lerp(float3(0.55,0.12,0.02),float3(1.0,0.45,0.08),temp);
  emitCol=applyUserColor(bb)*(1.6+1.2*fInt);
  absorb=dens*0.12; // 低吸收 → 半透气团, 非实心砖/面片
}