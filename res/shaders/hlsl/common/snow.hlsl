// ============================================================================
// hlsl/common/snow.hlsl — 雪晶程序化SDF公共库 (DX11译自 glsl/common/snow.glsl)
// 同源: fs_particle / fs_particle_mesh 两处完整重复统一 (逐字符一致已验证)。
// 修改本文件将同时影响雪花quad渲染与雪雹mesh渲染, 变更需走视觉回归验收!
// ============================================================================
// GLSL mod为floor语义(HLSL fmod是截断语义, 负数结果不同) — 按规范 a-b*floor(a/b)
float snowMod(float a, float b){ return a - b * floor(a / b); }
float snowFold60(float ang){
 float a=snowMod(ang,6.2831853); if(a<0.0)a+=6.2831853;
 a=snowMod(a,1.0471976);
 if(a>0.5235988)a=1.0471976-a;
 return a;
}
float snowHexR(float ang){
 float a=snowFold60(ang);
 return 0.8660254/max(0.2,cos(a));
}
float snowSoft(float d, float hw){ return clamp(1.0-d/max(0.001,hw),0.0,1.0); }
// 线段软距离 — 多重分支用
float snowSeg(float2 p, float2 a, float2 b, float hw){
 float2 pa=p-a, ba=b-a;
 float h=clamp(dot(pa,ba)/max(dot(ba,ba),1e-6),0.0,1.0);
 return snowSoft(length(pa-ba*h), hw);
}
// 六臂多重分枝 (L1侧枝+L2细叉+末端开叉) — fold60对称域内只需画一侧
float snowDendriteArms(float r, float a6, float armW){
 float ax=r*cos(a6), ay=r*sin(a6);
 float2 p=float2(ax,ay);
 float d=snowSoft(ay,armW)*clamp(1.0-ax/0.90,0.0,1.0)*smoothstep(0.0,0.04,ax);
 // L1: 沿主臂多站 ±60° 侧枝 (fold后画+侧即可)
 for(int k=0;k<5;k++){
  float along=0.16+float(k)*0.13;
  float sLen=0.11+float(k)*0.012;
  float hw1=armW*(0.72-float(k)*0.04);
  float2 o=float2(along,0.0);
  float2 tip=o+float2(0.50,0.866)*sLen;
  d=max(d, snowSeg(p,o,tip,hw1));
  // L2: 侧枝中段再分小叉
  float2 mid=lerp(o,tip,0.55);
  float s2=sLen*0.42;
  d=max(d, snowSeg(p, mid, mid+float2(0.87,0.50)*s2, hw1*0.65));
  d=max(d, snowSeg(p, mid, mid+float2(0.00,1.00)*s2*0.85, hw1*0.55));
 }
 // 末端开叉
 float2 tip0=float2(0.78,0.0);
 d=max(d, snowSeg(p, tip0, tip0+float2(0.45,0.78)*0.14, armW*0.55));
 d=max(d, clamp(1.0-r/0.10,0.0,1.0)); // 实心芯, 禁止圆环框
 return d;
}
