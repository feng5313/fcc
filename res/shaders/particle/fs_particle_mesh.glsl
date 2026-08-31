#version 430 core
in vec2 vUV; in vec4 vColor; flat in int vTexIdx;
in float vLifeRatio; in float vGlow; in float vLight; in float vRim;
in float vBlink;
in float vNearFade;   // v51: 接近镜头淡出因子
flat in uint vType;
flat in int vAtlasColor;
in vec3 vLocalPos;
in vec3 vNormalVS;     // v50: 顶点法线(视图空间)
in vec3 vNormalTrueVS; // #R9n45: 真实几何法线(盘面钳制前快照) — 软件背面剔除用
in vec3 vTangentVS;    // 切线(视图空间)
in vec3 vBitangentVS;  // 副切线(视图空间)
in float vSplash;
in vec3 vVel;
in float vSeed;
in float vAge;
in float vInitLife;
in vec2 vImpact;
in float vImpactStr;
// #1667 昆虫per-emitter光照/各向异性/法线参数 (来自VS, 按粒子发射器索引)
flat in vec4 vEmLight;
flat in vec4 vEmAniso;
flat in float vCamPitch;   // #1699R9e: 视角俯仰角(弧度) — fsLightDir光源世界固定用
flat in vec4 vEmNormal;
// #1686b: 云雾/烟雾 per-emitter 风致平流 (来自VS, 按粒子发射器索引)
flat in float vWindDrv;   // 本粒子emitter的drive(0~1)
flat in vec2  vWindDir;   // 合成风向单位向量(X右 Y上)
// (v41: vNormal已移除, 各向异性用屏幕空间面法线)
uniform sampler2D uTextureAtlas;
uniform vec4 uAtlasUVs[256]; uniform int uAtlasCount;
uniform float uTime;
uniform vec4 uTypeVfx[17]; // 含type16昆虫
// per-type 光照/各向异性/法线/风力参数 (替代全局uniform, 实现per-emitter独立性)
uniform vec4 uTypeLight[17];      // [lightDirRoll, lightDirPitch, lightDirStr, envAmbientCoef]
uniform vec4 uTypeAniso[17];    // [anisoR, anisoG, anisoB, anisoStrength]
uniform vec4 uTypeNormalWind[17]; // [normalMapEnabled(0/1), normalStrength, breezeScale, airwaveScale]
uniform vec2 uScreenSize;
uniform vec4 uAniso; // v37: 各向异性 (xyz=颜色, w=强度, 0=关)
uniform int uUseNormalMap = 1; // 法线贴图开关: 1=开(默认), 0=关
uniform float uNormalStrength = 0.3; // 法线贴图强度: 0~1, 默认0.3
uniform int uDebugMode = 0; // 0=正常, 1=只输出diffuse, 2=只输出specular, 3=只输出normal_rgb, 4=只输出aniso
uniform int uTestFlags = 0; // auto-test调试标志: bit1=关闭身体(仅翅膀)
uniform int uHaloPass = 0; // 1=光晕溢出pass(放大mesh输出halo色), 0=正常翅膀
// 全局方向光照: x=roll角(0-360), y=pitch角(0-360), z=强度(0=无, 1=默认, 2=强)
uniform vec3 uLightDir = vec3(0.0, 0.0, 1.0);
uniform vec3 uEnvAmbient = vec3(0.15, 0.15, 0.15); // 全局环境光颜色(图片平均色)
uniform float uEnvAmbientCoef = 1.0; // 环境光系数(0~2, 用户控制)
uniform vec3 uLtGlow;
uniform sampler2D uSceneTex;
uniform int uHasScene; // 1=可采样背景做真折射
uniform int uSceneUVMode; // 0=全屏UV, 1=图片UV(uImgRect)
uniform vec4 uImgRect; // FBO 像素: left, bottom, width, height (gl_FragCoord 空间)
uniform sampler2D uAtmosMask;
uniform int uAtmosMode;
uniform int uMaskUvLocal;
uniform vec2 uAtmosCenter;
uniform vec2 uAtmosDisp;
uniform vec2 uAtmosCosSin;
uniform sampler2D uPerlinNormalTex; // 预生成Perlin法线贴图 (256x256, RGBA: R=height, G=dhdx, B=dhdy)
// #1686b: 云雾/烟雾密度场风致平流 — per-emitter (VS计算经varying传入)
// vWindDrv: 本粒子emitter的drive(0~1) = max(|面板风|×风感度/12, 归一化外部风)
// vWindDir: 合成风向单位向量(面板风+微风+声浪, 世界X右Y上)
// (旧版全局uniform uEnvWindMesh/uCloudWindDrv 取首个emitter → 类型间互串, 已删除)
out vec4 fragColor;
vec3 fshsl(float h,float l,float s){
 float C=(1.0-abs(2.0*l-1.0))*s,X=C*(1.0-abs(mod(h*6.0,2.0)-1.0)),M=l-C*0.5;
 vec3 rgb;
 if(h<1.0/6.0)rgb=vec3(C,X,0);else if(h<2.0/6.0)rgb=vec3(X,C,0);
 else if(h<3.0/6.0)rgb=vec3(0,C,X);else if(h<4.0/6.0)rgb=vec3(0,X,C);
 else if(h<5.0/6.0)rgb=vec3(X,0,C);else rgb=vec3(C,0,X);
 return rgb+M;
}

// === Worley 2D noise (GPU程序化纹理: 鳞片/斑点/细胞结构) ===
// 返回 vec2(F1, F2): F1=最近特征点距离, F2=第二近
vec3 worleyPermute(vec3 x){ return mod((34.0*x+1.0)*x, 289.0); }
vec2 worley2D(vec2 P, float jitter){
  float K=0.142857142857, Ko=0.428571428571;
  vec2 Pi=mod(floor(P),289.0);
  vec2 Pf=fract(P);
  vec3 oi=vec3(-1.0,0.0,1.0);
  vec3 of=vec3(-0.5,0.5,1.5);
  vec3 px=worleyPermute(Pi.x+oi);
  vec3 p=worleyPermute(px.x+Pi.y+oi);
  vec3 ox=fract(p*K)-Ko; vec3 oy=mod(floor(p*K),7.0)*K-Ko;
  vec3 dx=Pf.x+0.5+jitter*ox; vec3 dy=Pf.y-of+jitter*oy;
  vec3 d1=dx*dx+dy*dy;
  p=worleyPermute(px.y+Pi.y+oi);
  ox=fract(p*K)-Ko; oy=mod(floor(p*K),7.0)*K-Ko;
  dx=Pf.x-0.5+jitter*ox; dy=Pf.y-of+jitter*oy;
  vec3 d2=dx*dx+dy*dy;
  p=worleyPermute(px.z+Pi.y+oi);
  ox=fract(p*K)-Ko; oy=mod(floor(p*K),7.0)*K-Ko;
  dx=Pf.x-1.5+jitter*ox; dy=Pf.y-of+jitter*oy;
  vec3 d3=dx*dx+dy*dy;
  vec3 d1a=min(d1,d2); d2=max(d1,d2);
  d2=min(d2,d3); d1=min(d1a,d2); d2=max(d1a,d2);
  d1.xy=(d1.x<d1.y)?d1.xy:d1.yx;
  d1.xz=(d1.x<d1.z)?d1.xz:d1.zx;
  d1.yz=min(d1.yz,d2.yz); d1.y=min(d1.y,d1.z); d1.y=min(d1.y,d2.x);
  return sqrt(d1.xy);
}

// === Worley 3D noise (体积噪声: 烟雾/云层扰动) ===
vec2 worley3D(vec3 P, float jitter){
  float K=0.142857142857, Ko=0.428571428571;
  float K2=0.020408163265306, Kz=0.166666666667, Kzo=0.416666666667;
  vec3 Pi=mod(floor(P),289.0);
  vec3 Pf=fract(P)-0.5;
  vec3 Pfx=Pf.x+vec3(1.0,0.0,-1.0);
  vec3 Pfy=Pf.y+vec3(1.0,0.0,-1.0);
  vec3 Pfz=Pf.z+vec3(1.0,0.0,-1.0);
  vec3 p=worleyPermute(Pi.x+vec3(-1.0,0.0,1.0));
  vec3 p1=worleyPermute(p+Pi.y-1.0); vec3 p2=worleyPermute(p+Pi.y);
  vec3 p3=worleyPermute(p+Pi.y+1.0);
  vec3 p11=worleyPermute(p1+Pi.z-1.0); vec3 p12=worleyPermute(p1+Pi.z);
  vec3 p13=worleyPermute(p1+Pi.z+1.0);
  vec3 p21=worleyPermute(p2+Pi.z-1.0); vec3 p22=worleyPermute(p2+Pi.z);
  vec3 p23=worleyPermute(p2+Pi.z+1.0);
  vec3 p31=worleyPermute(p3+Pi.z-1.0); vec3 p32=worleyPermute(p3+Pi.z);
  vec3 p33=worleyPermute(p3+Pi.z+1.0);
  vec3 ox11=fract(p11*K)-Ko; vec3 oy11=mod(floor(p11*K),7.0)*K-Ko; vec3 oz11=floor(p11*K2)*Kz-Kzo;
  vec3 ox12=fract(p12*K)-Ko; vec3 oy12=mod(floor(p12*K),7.0)*K-Ko; vec3 oz12=floor(p12*K2)*Kz-Kzo;
  vec3 ox13=fract(p13*K)-Ko; vec3 oy13=mod(floor(p13*K),7.0)*K-Ko; vec3 oz13=floor(p13*K2)*Kz-Kzo;
  vec3 ox21=fract(p21*K)-Ko; vec3 oy21=mod(floor(p21*K),7.0)*K-Ko; vec3 oz21=floor(p21*K2)*Kz-Kzo;
  vec3 ox22=fract(p22*K)-Ko; vec3 oy22=mod(floor(p22*K),7.0)*K-Ko; vec3 oz22=floor(p22*K2)*Kz-Kzo;
  vec3 ox23=fract(p23*K)-Ko; vec3 oy23=mod(floor(p23*K),7.0)*K-Ko; vec3 oz23=floor(p23*K2)*Kz-Kzo;
  vec3 ox31=fract(p31*K)-Ko; vec3 oy31=mod(floor(p31*K),7.0)*K-Ko; vec3 oz31=floor(p31*K2)*Kz-Kzo;
  vec3 ox32=fract(p32*K)-Ko; vec3 oy32=mod(floor(p32*K),7.0)*K-Ko; vec3 oz32=floor(p32*K2)*Kz-Kzo;
  vec3 ox33=fract(p33*K)-Ko; vec3 oy33=mod(floor(p33*K),7.0)*K-Ko; vec3 oz33=floor(p33*K2)*Kz-Kzo;
  #define WDIST(a,b,c) (a*a+b*b+c*c)
  vec3 d11=vec3(WDIST(Pfx+jitter*ox11,Pfy.x+jitter*oy11,Pfz.x+jitter*oz11));
  vec3 d12=vec3(WDIST(Pfx+jitter*ox12,Pfy.x+jitter*oy12,Pfz.y+jitter*oz12));
  vec3 d13=vec3(WDIST(Pfx+jitter*ox13,Pfy.x+jitter*oy13,Pfz.z+jitter*oz13));
  vec3 d21=vec3(WDIST(Pfx+jitter*ox21,Pfy.y+jitter*oy21,Pfz.x+jitter*oz21));
  vec3 d22=vec3(WDIST(Pfx+jitter*ox22,Pfy.y+jitter*oy22,Pfz.y+jitter*oz22));
  vec3 d23=vec3(WDIST(Pfx+jitter*ox23,Pfy.y+jitter*oy23,Pfz.z+jitter*oz23));
  vec3 d31=vec3(WDIST(Pfx+jitter*ox31,Pfy.z+jitter*oy31,Pfz.x+jitter*oz31));
  vec3 d32=vec3(WDIST(Pfx+jitter*ox32,Pfy.y+jitter*oy32,Pfz.y+jitter*oz32));
  vec3 d33=vec3(WDIST(Pfx+jitter*ox33,Pfy.z+jitter*oy33,Pfz.z+jitter*oz33));
  #undef WDIST
  vec3 d1a=min(d11,d12); d12=max(d11,d12);
  d11=min(d1a,d13); d13=max(d1a,d13); d12=min(d12,d13);
  vec3 d2a=min(d21,d22); d22=max(d21,d22);
  d21=min(d2a,d23); d23=max(d2a,d23); d22=min(d22,d23);
  vec3 d3a=min(d31,d32); d32=max(d31,d32);
  d31=min(d3a,d33); d33=max(d3a,d33); d32=min(d32,d33);
  vec3 da=min(d11,d21); d21=max(d11,d21);
  d11=min(da,d31); d31=max(da,d31);
  d11.xy=(d11.x<d11.y)?d11.xy:d11.yx;
  d11.xz=(d11.x<d11.z)?d11.xz:d11.zx;
  d12=min(d12,d21); d12=min(d12,d22); d12=min(d12,d31); d12=min(d12,d32);
  d11.yz=min(d11.yz,d12.xy); d11.y=min(d11.y,d12.z); d11.y=min(d11.y,d11.z);
  return sqrt(d11.xy);
}

// === 参数化循环Worley: 用于炫彩发光蝶等动态效果 ===
// density: 细胞密度(越大越密)
// time: 时间(秒)
// period: 循环周期(秒), 0=不循环
// speed: 变化速度倍率
// 返回 vec2(F1, F2)
// 无缝循环实现: 4相位偏移+双线性混合 (cross-fade) —
//   在周期内取4个等距相位点的worley值, 按循环位置加权混合,
//   保证 t=0 与 t=period 结果完全一致 (无缝循环)
vec2 worleyAnim2D(vec2 uv, float density, float time, float period){
  float jit = 1.0;
  if(period > 0.01){
    float phase = fract(time / period);  // 0~1 循环位置
    // 4个相位点的偏移 (等距分布在周期内)
    float off[4] = float[4](0.0, 0.25, 0.5, 0.75);
    // 每个相位点的UV偏移: 沿圆形轨迹 (连续变化)
    vec2 offs[4];
    for(int i=0;i<4;i++){
      float a = off[i] * 6.2831853;
      offs[i] = vec2(cos(a), sin(a)) * 0.35 + vec2(off[i], off[i]*0.5) * 0.25;
    }
    // 计算4个相位点的worley值
    vec2 w0 = worley2D((uv + offs[0]) * density, jit);
    vec2 w1 = worley2D((uv + offs[1]) * density, jit);
    vec2 w2 = worley2D((uv + offs[2]) * density, jit);
    vec2 w3 = worley2D((uv + offs[3]) * density, jit);
    // 双线性混合: 相邻两个相位点按距离加权
    float fp = phase * 4.0;  // 0~4
    int i0 = int(floor(fp)) % 4;
    int i1 = (i0 + 1) % 4;
    float t = fract(fp);
    vec2 wi0 = (i0==0?w0:(i0==1?w1:(i0==2?w2:w3)));
    vec2 wi1 = (i1==0?w0:(i1==1?w1:(i1==2?w2:w3)));
    // 平滑插值: 用smoothstep避免线性拐点
    float st = t * t * (3.0 - 2.0 * t);
    return mix(wi0, wi1, st);
  }
  // 非循环: 线性偏移
  vec2 offset = vec2(time*0.1, time*0.08);
  return worley2D((uv + offset) * density, jit);
}

// === FBM Worley: 多频段叠加, 产生更丰富纹理 ===
// 返回FBM叠加后的F1值 (范围近似[0,1.5])
float worleyFBM(vec2 uv, float density, int octaves){
  float sum = 0.0;
  float amp = 1.0, freq = 1.0, norm = 0.0;
  float jit = 1.0;
  for(int i=0;i<octaves;i++){
    vec2 w = worley2D(uv * freq * density, jit);
    sum += amp * w.x;
    norm += amp;
    amp *= 0.5;
    freq *= 2.0;
  }
  return sum / norm;
}


// === 参数化连续Worley: jitter可控, 连续变化 ===
// density: 细胞密度, jitter: 特征点抖动(0=规则网格, 1=完全随机)
// returns vec2(F1, F2)
vec2 worleyParam(vec2 uv, float density, float jitter){
  return worley2D(uv * density, clamp(jitter, 0.0, 1.0));
}

vec2 fragToImageUv(){
  if(uMaskUvLocal != 0){
    return vec2(gl_FragCoord.x / max(uScreenSize.x, 1.0),
                1.0 - gl_FragCoord.y / max(uScreenSize.y, 1.0));
  }
  float sx = gl_FragCoord.x;
  float sy = uScreenSize.y - gl_FragCoord.y;
  float dx = sx - uAtmosCenter.x, dy = sy - uAtmosCenter.y;
  float lx = uAtmosCosSin.x * dx + uAtmosCosSin.y * dy;
  float ly = -uAtmosCosSin.y * dx + uAtmosCosSin.x * dy;
  return vec2(lx / max(uAtmosDisp.x, 1.0) + 0.5, ly / max(uAtmosDisp.y, 1.0) + 0.5);
}

float atmosCoverage(uint pType){
  if(uAtmosMode == 0) return 1.0;  vec2 iu = fragToImageUv();
  bool inImg = iu.x >= 0.0 && iu.x <= 1.0 && iu.y >= 0.0 && iu.y <= 1.0;
  float m = inImg ? texture(uAtmosMask, clamp(iu, 0.0, 1.0)).r : 0.0;
  if(uAtmosMode == 1){
    if(pType != 11u) return 1.0;
    return m;
  }
  // #1699R6h9c(风主#8153"鱼群被柔体mask挡住"): obstacle裁切列表移除6u —
  // type6原是Snow天气槽(柔体裁切语义), R6已换鱼群: 鱼的活动域只由水面线框
  // mask(cs_emit/cs_physics uWaterMask)限制, 禁止柔体/障碍mask裁切鱼!
  // 保留: 7叶/8雪雹陨/9蒲公英/11云雾/13烟花 = 天气型避开柔体
  if(pType!=7u && pType!=8u && pType!=9u && pType!=11u && pType!=13u) return 1.0;
  return 1.0 - m;
}

// ============================================================================
// hash33: 3D哈希函数 — 将整数坐标映射到 [-1,1]³ 的伪随机梯度向量
// ============================================================================
// 需求来源: Perlin噪声(1985, Ken Perlin)的核心组件 — 每个整数网格角点需要一个
//           确定性的伪随机梯度方向, 用于后续的梯度投影插值
// 数据来源: 输入p=整数坐标(floor后的网格角点位置), 来自perlin3D的调用链
//           (perlin3D ← pbrShadeMesh的法线贴图height field梯度计算)
// 原理: 3组不同质数(127.1,311.7,74.7 / 269.5,183.3,246.1 / 113.5,271.9,124.6)
//        做点积将3D坐标投影到3个独立轴, sin+fract×大质数构造均匀分布的伪随机值
//        输出[-1,1]³方向向量, 作为该网格点的梯度方向
// 意图: 为Perlin噪声提供确定性随机梯度 — 同一坐标永远返回同一梯度(可复现)
// 合理性: 这是最经典的GPU Perlin噪声哈希方案, 性能好(无分支)且分布均匀
//         质数选择经过Perlin本人验证, 避免了周期性伪影
// ============================================================================
vec3 hash33(vec3 p){
    // 3组质数点积: 将(x,y,z)混合到3个独立标量 — 不同质数确保3个分量统计独立
    p=vec3(dot(p,vec3(127.1,311.7,74.7)),    // X: 第一组质数 → p.x的哈希分量
           dot(p,vec3(269.5,183.3,246.1)),   // Y: 第二组质数 → p.y的哈希分量(与X独立)
           dot(p,vec3(113.5,271.9,124.6)));  // Z: 第三组质数 → p.z的哈希分量(与X,Y独立)
    // sin×43758.5453123: 经典伪随机映射常量; fract取小数部分→[0,1]; ×2-1→[-1,1]
    return -1.0+2.0*fract(sin(p)*43758.5453123); // 输出: [-1,1]³ 范围的伪随机梯度向量
}
// ============================================================================
// perlin3D: 3D Perlin梯度噪声 — C1连续的平滑伪随机函数
// ============================================================================
// 需求来源: 法线贴图(pbrShadeMesh)需要程序化生成连续的高度场(翅脉/鳞片纹理)
//           要求C1连续(导数连续)→法线扰动无跳变; 不能用dFdx(GPU硬件微分,
//           在三角形边界产生离散跳变→棋盘格纹路!)
// 数据来源: 输入p=3D噪声坐标, 由pbrShadeMesh构建: vec3(uv×freq, seed)
//           uv来自翅膀/身体mesh顶点的纹理坐标, seed来自每粒子的随机种子
// 原理: Perlin噪声(Improved Noise, 2002版)三步走:
//   1. 量化: i=floor(p)定位到8个整数网格角点, f=fract(p)是小数偏移[0,1)
//   2. 梯度投影: 每个角点用hash33获得伪随机梯度, dot(梯度, f-角点)得到该角点对当前点的贡献
//   3. 平滑插值: u=f²×(3-2f)是三次Hermite曲线, 保证在角点处导数=0(C1连续)
//      先沿X插值4条棱→再沿Y插值2个面→最后沿Z插值1个体
// 意图: 为法线贴图提供空间连续的随机高度值 — 相邻像素采样连续过渡, 无网格纹
// 合理性: Perlin噪声是图形学标准方案(Oscar技术成就奖), C1连续性保证法线导数连续
// ============================================================================
float perlin3D(vec3 p){
    vec3 i=floor(p),f=fract(p);
    vec3 u=f*f*(3.0-2.0*f);
    // 三轴嵌套mix: 8角点梯度投影, 先X→Y→Z逐层插值. dot(hash33(角点),f-角点)=梯度投影
    return mix(
        mix(mix(dot(hash33(i),f),                   dot(hash33(i+vec3(1,0,0)),f-vec3(1,0,0)),u.x),
            mix(dot(hash33(i+vec3(0,1,0)),f-vec3(0,1,0)), dot(hash33(i+vec3(1,1,0)),f-vec3(1,1,0)),u.x),u.y),
        mix(mix(dot(hash33(i+vec3(0,0,1)),f-vec3(0,0,1)), dot(hash33(i+vec3(1,0,1)),f-vec3(1,0,1)),u.x),
            mix(dot(hash33(i+vec3(0,1,1)),f-vec3(0,1,1)), dot(hash33(i+vec3(1,1,1)),f-vec3(1,1,1)),u.x),u.y),
        u.z);
}
// ============================================================================
// fsLightDir: 从UI参数(roll°,pitch°,强度)重建归一化光源方向L
// ============================================================================
// 需求来源: 用户通过UI"光照方向"滑条实时调整光照角度, 验证normal map高光和各向异性效果
// 数据来源: uLightDir(vec3 uniform): x=roll°, y=pitch°, z=强度(0~2). CPU从lightDirRoll_/Pitch_/Str_传入
// 原理: L0=(0.3,0.4,0.8)默认光 → 绕Z旋转(roll)改水平方位 → 绕X旋转(pitch)改俯仰 → 归一化
// 合理性: 双轴旋转覆盖完整球面方向; 与VS中vLight的光照计算保持一致
// ============================================================================
vec3 fsLightDir(){
    // #1699R6 per-emitter 光照(全类型): VS按粒子归属emitter填充vEmLight —
    // 风主#8039: 调一个粒子的光照角度/强度, 其它粒子不得变 (旧per-type聚合表已废)
    vec4 lightParams = vEmLight;
    float rr=radians(lightParams.x);            // roll角度→弧度
    float pr=radians(lightParams.y);            // pitch角度→弧度
    vec3 L0=vec3(0.3,0.4,0.8);                // 默认光向: 右上前方(朝相机略偏)
    float cr=cos(rr),sr=sin(rr);
    vec3 Lr=vec3(cr*L0.x-sr*L0.y,             // 绕Z旋转: X'=X cos - Y sin
                 sr*L0.x+cr*L0.y,             // Y'=X sin + Y cos
                 L0.z);
    float cp=cos(pr),sp=sin(pr);
    vec3 L = normalize(vec3(Lr.x,
                          Lr.y*cp-Lr.z*sp,     // 绕X旋转: Y'=Y cos - Z sin
                          Lr.y*sp+Lr.z*cp));   // Z'=Y sin + Z cos
    // #1699R9e(DEBUG28实锤): 俯视(camPitch)把法线RotX转向视图下方, 而L固定
    // 视图空间朝上 → 鱼背NdotL≈0整体背光全黑(俯视海豚黑棍根因)。修: L随
    // vCamPitch同变换(光源世界固定, 太阳不随相机转) → 俯仰视角光照物理一致
    float ca2=cos(vCamPitch), sa2=sin(vCamPitch);
    return normalize(vec3(L.x, L.y*ca2 - L.z*sa2, L.y*sa2 + L.z*ca2));
}

// ============================================================================
// GGX法线分布函数 D(NdotH, α) — Trowbridge-Reitz分布
// ============================================================================
// 需求来源: PBR微表面BRDF(Cook-Torrance 1981)的核心组件 — 计算镜面高光
//           的强度分布. 法线贴图扰动N后, 只有N接近H的像素D值大→产生可见高光斑
// 数据来源: NdotH由pbrShadeMesh计算: dot(N, normalize(L+V)), N是扰动后的法线;
//           a由pbrShadeMesh传入: roughness²(GGX标准参数化, 每物种不同)
// 原理: 微表面理论假设表面由无数微小镜面组成, D描述法线指向H方向的微面密度
//        公式: D = a²/π / (NdotH²×(a²-1)+1)², 省略π(由Vis中的0.5系数补偿)
//        当NdotH=1(法线正对H): D=a²(高光峰); NdotH→0(偏离): D→a²(无高光)
// 意图: 法线贴图使N在像素间变化→D在像素间变化→高光只出现在N≈H的像素→可见高光斑!
// 合理性: GGX是当前最先进的NDF(比Blinn-Phong更真实的拖尾高光), 业界主流PBR管线标准
// ============================================================================
float ggxNDF(float NdotH, float a){
    float a2=a*a;                            // a²=roughness⁴: GGX的alpha平方参数
    // 核心分母项: NdotH²×(a²-1)+1 的化简展开
    //   原始: NdotH²×a² - NdotH² + 1 = (NdotH×a2 - NdotH)×NdotH + 1
    float f=(NdotH*a2-NdotH)*NdotH+1.0;      // 分母核心: NdotH越大(法线越对准H)→f越大→D越小(高光集中在峰值)
    return a2/max(f*f, 1e-8);                // D=a²/f²; max(,1e-8)防爆零(当NdotH=0,a=0时)
}

// ============================================================================
// Smith联合遮蔽-阴影函数 Vis(NdotV, NdotL, a²) — height-correlated版本(Karis 2013)
// ============================================================================
// 需求来源: PBR BRDF的几何项 — 模拟微表面之间的相互遮挡(掠射角时微面互相挡住)
//           没有此项, 法线贴图在掠射角处会产生过亮的虚假高光环
// 数据来源: NdotV/NdotL由pbrShadeMesh计算: dot(N,V)/dot(N,L)
//           a2=roughness⁴ 由pbrShadeMesh传入(注意是a²即roughness⁴, 非roughness²)
// 原理: Smith G函数分别计算光源视角(阴影)和相机视角(遮蔽)的遮挡,
//        业界标准优化: 将G/(4×NdotV×NdotL)合并为0.5/(gv+gl), 省去两次除法
// 意图: 保证高光在掠射角(NdotV或NdotL→0)时自然衰减, 符合物理
// 合理性: height-correlated Smith是业界主流引擎使用的精确版本(Karis 2013), 比分离的Smith更真实
// ============================================================================
float smithVis(float NdotV, float NdotL, float a2){
    float gv=NdotL*sqrt(NdotV*NdotV*(1.0-a2)+a2);  // 光源侧遮蔽: NdotL×sqrt(NdotV²×(1-a²)+a²)
    float gl=NdotV*sqrt(NdotL*NdotL*(1.0-a2)+a2);  // 相机侧遮蔽: NdotV×sqrt(NdotL²×(1-a²)+a²)
    return 0.5/max(gv+gl, 1e-8);                     // 业界标准合并优化: 含1/(4×NdotV×NdotL)系数; max防爆零
}

// ============================================================================
// Schlick各向异性近似 F(V·H, F0) — 用于specular高光的反射率角度依赖
// ============================================================================
// 需求来源: PBR BRDF的各向异性项 — 所有材质在掠射角时反射率趋近100%(像镜子)
//           使高光在掠射角处自然增强, 正面保持低反射率
// 数据来源: VH=dot(V,H)由pbrShadeMesh计算: 视线与半程向量的夹角余弦
//           F0由pbrShadeMesh计算: mix(vec3(0.04), baseColor, metallic)
// 原理: Schlick(1994)近似公式 F=F0+(1-F0)(1-VH)^5, 5次幂近似真实各向异性曲线
//        VH=1(正面): F=F0(反射率最低); VH→0(掠射): F→1(全反射)
// 意图: 此F用于specular高光( Cook-Torrance的一部分); 注意与各向异性anisoGlow不同
// 合理性: Schlick近似是图形学最广泛使用的各向异性近似, 误差<1%, 业界主流PBR管线标准
// ============================================================================
vec3 schlickF(float VH, vec3 F0){
    return F0+(1.0-F0)*pow(1.0-VH, 5.0);    // F0: 正面反射率; (1-F0)×(1-VH)^5: 掠射角增量
}

// ============================================================================
// ============================================================================
// pbrShadeMesh: 完整的逐像素物理正确PBR着色 (Normal Map + GGX Specular + Aniso)
// ============================================================================
// 需求来源:
//   - 风主要求: normal map必须有可见的高光效果; 各向异性必须有各向异性;
//     光照参数改变必须对效果有影响; normal map绝不能污染纹理颜色
//   - 参考标准: Cook-Torrance PBR BRDF(Karis 2013 SIGGRAPH课程的公开方案)
//
// 数据来源(所有输入):
//   baseColor    — 调用方从纹理采样/程序化着色获得的原始颜色(FS 5478行等)
//   uv           — 翅膀UV(wingUV=vec2(fract(utag), vUV.y))或身体UV(vec2(bodyPos,vUV.y))
//   seed         — 粒子随机种子(particleData[base+13]), 使每只昆虫鳞片纹理不同
//   normalFreq   — 每物种翅脉密度: 蝶类35-40, 蜻蜓55, 蜜蜂50 (调用方5470行设置)
//   normalStrength— 法线扰动幅度: 调用方传入0.8-1.0
//   roughness    — PBR粗糙度: Morpho 0.30(光滑虹彩), Bee 0.50(粗糙), 调用方按物种设置
//   metallic     — 金属度: Morpho/Beetle 0.5(半金属虹彩), 其他 0.0
//   specScale    — 高光强度: 蝶类0.3-0.5, 自定义色0.15
//   vNormalVS/vTangentVS/vBitangentVS — VS输出的视图空间法线/切线/副切线(含flap+camPitch)
//   vRim — VS输出的掠射角因子(含flap+roll/pitch+camPitch旋转)
//   uAniso — CPU传入的各向异性颜色(xyz)+强度(w), 来自UI面板
//   uLightDir — CPU传入的光照方向(roll°/pitch°/强度), 来自UI面板
//   uUseNormalMap — CPU传入的法线贴图开关, 来自UI面板复选框
//
// 输出: 最终颜色 = 漫反射(diffuse) + 镜面反射(specular) + 各向异性(aniso)
//
// 核心原则(不可违反!):
//   1. 法线贴图(normal map)只影响光照计算(N→NdotL/NdotV/NdotH/Aniso)
//      绝不直接修改baseColor! baseColor是纹理/程序化着色的结果, 法线贴图只做光照修饰!
//   2. 法线扰动用Perlin噪声(C1连续)而非dFdx(离散跳变)→ 消除棋盘格纹路
//   3. 各向异性 = 掠射角效应 + 各向异性方向调制 → 模拟鳞片角度依赖散射
// ============================================================================
// rgb2hsv / hsv2rgb — 色相空间转换
// 需求来源: 各向异性需要色相偏移, 必须在HSV空间操作
// 原理: 标准RGB→HSV转换(6段线性模型), HSV→RGB逆变换
// 正确性: 经典算法, 已验证对天蓝(0.529,0.808,0.922)→H≈0.547(197°)✓
vec3 rgb2hsv(vec3 c){
    float cmax = max(c.r, max(c.g, c.b));
    float cmin = min(c.r, min(c.g, c.b));
    float delta = cmax - cmin;
    // 黑色保护: 无色相
    if(cmax < 1e-6) return vec3(0.0, 0.0, 0.0);
    float h = 0.0;
    if(delta > 1e-6){
        if(cmax == c.r){
            h = 60.0 * mod((c.g - c.b) / delta, 6.0);
        } else if(cmax == c.g){
            h = 60.0 * ((c.b - c.r) / delta + 2.0);
        } else {
            h = 60.0 * ((c.r - c.g) / delta + 4.0);
        }
        h = h / 360.0;  // 归一化到[0,1]
    }
    float s = (cmax > 1e-6) ? delta / cmax : 0.0;
    return vec3(h, s, cmax);
}
vec3 hsv2rgb(vec3 hsv){
    float h = hsv.x * 360.0;
    float s = hsv.y, v = hsv.z;
    float c = v * s;
    float x = c * (1.0 - abs(mod(h / 60.0, 2.0) - 1.0));
    float m = v - c;
    vec3 rgb;
    if(h < 60.0)       rgb = vec3(c, x, 0.0);
    else if(h < 120.0) rgb = vec3(x, c, 0.0);
    else if(h < 180.0) rgb = vec3(0.0, c, x);
    else if(h < 240.0) rgb = vec3(0.0, x, c);
    else if(h < 300.0) rgb = vec3(x, 0.0, c);
    else               rgb = vec3(c, 0.0, x);
    return rgb + m;
}
// ============================================================================
vec3 pbrShadeMesh(vec3 baseColor, vec2 uv, float seed,
                  float normalFreq, float normalStrength,
                  float roughness, float metallic, float specScale){

    // === 开关: UI关闭法线贴图时, 强制normalStrength=0 ===
    // per-type: 从uTypeNormalWind[vType]读取; 昆虫(type16)用per-emitter值 (#1667 多发射器不再互串)
    vec4 normalWind = vEmNormal;
    float useNormalMap = normalWind.x;   // 0 or 1
    float normalStrengthUI = normalWind.y;
    if(useNormalMap < 0.5) normalStrength = 0.0;
    else normalStrength = normalStrengthUI;  // 用UI滑块的值覆盖调用方传入的值

    // === 光照参数 ===
    // #1699R6: 全类型per-emitter(vEmLight由VS按粒子归属emitter填充) — 调一个粒子光照不再影响其它
    vec4 lightParams = vEmLight;
    vec3 L = fsLightDir();                             // 归一化光源方向(视图空间), 由fsLightDir()从per-emitter角度重建
    float lStr = clamp(lightParams.z, 0.0, 2.0);        // per-type 光照强度
    // === 全局环境光: 图片平均色 ===
    // 需求来源(消息#5536): 把全图整体平均颜色作为全局环境光
    // 数据来源: uEnvAmbient(vec3 uniform), CPU端在上传背景纹理时计算图片平均RGB
    // 原理: 环境光不再是无色灰色, 而是带有图片主色调的有色环境光
    //       昆虫颜色=baseColor×(环境光色 + 方向光照), 环境光色影响阴影区域的色调
    float ambientStrength = mix(0.08, 0.30, clamp(lStr, 0.0, 1.0)); // 环境光强度: lStr=0→8%, lStr≥1→30%
    // 环境光强度: uEnvAmbient(0~1) × ambientStrength(0.08~0.30) × uEnvAmbientCoef(用户控制)
    // 系数>1部分无视全图亮度(纯白基底): coef=2+全黑图 → 环境光整体≥1
    float ambCoef = max(lightParams.w, 0.0);
    // #1699R9e: uEnvAmbient黑图兜底0.30 — 纯黑/无图时背光面被压成死黑
    // (俯视鱼腹面全黑实测); 0.30保底=夜间室内暗环境光的物理量级
    vec3 envA = max(uEnvAmbient, vec3(0.30, 0.31, 0.33));
    vec3 ambientColor = envA * (ambientStrength + min(ambCoef, 1.0))
                      + vec3(max(ambCoef - 1.0, 0.0));

    // === 视线方向 V ===
    // 需求来源: BRDF计算需要视线方向 — 用于NdotV(掠射角), NdotH(高光), VdotH(各向异性)
    // 数据来源: 视图空间约定 — 相机在原点看-Z, mesh面向相机 → V恒为(0,0,1)
    // 合理性: 因为mesh顶点已经在VS中经过camPitch旋转投影到视图空间, FS中V=(0,0,1)正确
    vec3 V = vec3(0.0, 0.0, 1.0);

    // ========================================================================
    // ========================================================================
    // === 法线: 直接使用mesh顶点的几何法线 ===
    // ========================================================================
    // 需求来源: 风主要求 — 法线贴图有自己的法线! 3D旋转位移都是平滑的!
    //   新坐标系: 翅膀面片法线=(0,1,0)(背部朝天), 经flap(绕Z轴)/roll(绕Z轴)/camPitch(绕X轴)旋转
    //   得到vNormalVS — 这就是几何法线, 平滑无噪声!
    //
    // 数据来源: vNormalVS(VS输出的视图空间法线, 已含flap+roll/pitch+camPitch旋转)
    //           vTangentVS(=mesh X轴=翅长方向, 经旋转)
    //           vBitangentVS(=mesh Y轴=翅法线方向, 经旋转)
    // ========================================================================
    vec3 N = normalize(vNormalVS);          // 几何法线: mesh法线(0,1,0)经旋转, 平滑
    // #1699R9e(最终判定): 旧fdN=cross(dFdx(vLocalPos),dFdy)对行波位移敏感 —
    // 位移改变局部位置梯度→fdN噪声→ffK逐像素跳变=背脊明暗阶梯锯齿(实测
    // sway衰减40%仍存在)。改视线判定: N.z<0=几何背面(法线插值平滑零噪声),
    // 整体朝内mesh与侧立鳍板双面同样正确翻转
    {
        if (N.z < 0.0) N = -N;
    }
    vec3 geoN = N;                           // 几何法线(用于各向异性, 完全平滑无噪声)
    vec3 T = normalize(vTangentVS);          // 切线T: 翅长方向(mesh X轴经旋转)
    vec3 B = normalize(vBitangentVS);        // 副切线B: 翅法线方向(mesh Y轴经旋转)

    // === 程序化法线贴图: Perlin噪声生成微观凹凸细节(只用于高光!) ===
    // 需求来源: 风主要求 — 程序化法线贴图当然要根据噪声生成凹凸细节感!
    //   但这只是凹凸细节, 各向异性不用法线贴图(避免棋盘纹)!
    // 原理: 用Perlin噪声height field梯度扰动法线 → 微观凹凸 → 影响specular高光分布
    // 关键: 扰动后的N_spec只用于specular GGX计算; 各向异性用geoN(平滑)
    vec3 N_spec = N;  // 默认=几何法线
    if(useNormalMap != 0 && normalStrength > 0.001){
        // 预生成Perlin法线贴图查找: 替代3次perlin3D调用
        // 纹理256x256, 在UV空间tiling(normalFreq个周期/UV单位, 纹理每轴8个周期)
        // seed偏移在V方向(REPEAT wrap), 每个粒子seed不同→不同凹凸模式
        float tileScale = normalFreq / 8.0;
        vec2 perlinUV = uv * tileScale + vec2(seed * 0.7, seed * 0.3);
        vec3 normalSample = texture(uPerlinNormalTex, perlinUV).rgb;
        float dhdx = normalSample.g * 4.0 - 2.0;  // 解码梯度dx (CPU端/4编码)
        float dhdy = normalSample.b * 4.0 - 2.0;  // 解码梯度dy
        N_spec = normalize(geoN + (T * dhdx + B * dhdy) * normalStrength * 0.8);
    }
    // ========================================================================
    // === BRDF向量计算 ===
    // ========================================================================
    // 高光用N_spec(法线贴图扰动后的法线, 有微观凹凸细节)
    // 漫反射和各向异性用N(几何法线, 平滑无噪声 → 无棋盘纹)
    vec3 H = normalize(L + V);              // 半程向量: L和V的角平分线

    // 有符号NdotV: 判断当前看到正面(背部)还是反面(腹部)
    // dot(N,V)>0=正面, <0=反面
    float facingDot = dot(N, V);
    float facingMul = facingDot >= 0.0 ? 1.0 : 0.35;  // 正面全亮, 反面35%暗

    // 漫反射: wrap-around双面光照, 正反面亮度不同
    float NdotL = max(abs(dot(N, L)) * 0.5 + 0.5 * max(dot(N, L), 0.0), 0.0);

    // 高光NdotV: 双面可见
    float NdotV = max(abs(dot(N, V)), 0.001);

    // 高光: 用N_spec(法线贴图扰动后的法线, 有凹凸细节 → 高光斑随细节分布)
    float NdotH = max(dot(N_spec, H), 0.0);

    float VdotH = max(dot(V, H), 0.001);

    // ========================================================================
    // === GGX镜面高光 Specular — 用N_spec(法线贴图扰动后的法线) ===
    // ========================================================================
    // 需求来源: 风主要求法线贴图产生凹凸细节感 — Perlin噪声扰动法线→微观凹凸→高光分布随细节变化
    //           高光产生效果的光照角度范围太窄, 至少50%角度内应有效果, 弱-强-弱线性过渡
    // 数据来源: NdotH(用N_spec计算, 有凹凸细节), N_spec(法线贴图扰动后)
    //           roughness/metallic/specScale(调用方按物种传入)
    //
    // 双叶高光(Dual-lobe)方案 — 业界标准(主流引擎高品质角色着色常用):
    //   1. 窄叶(Narrow lobe): 用原始roughness的GGX, 提供锐利高光峰(细节感)
    //   2. 宽叶(Wide lobe): 用高roughness(0.75)的GGX, 提供宽角度柔和高光(可见性范围)
    //   两者都用N_spec计算 → 法线贴图凹凸细节在宽角度范围内都可见
    //   宽叶确保光源旋转50%+角度时法线贴图高光效果持续可见, 弱-强-弱过渡
    vec3 F0 = mix(vec3(0.04), baseColor, metallic);

    // --- 窄叶: 原始roughness GGX (锐利细节) ---
    float a = roughness * roughness;
    float a2 = a * a;

    float specNdotL = max(abs(dot(N_spec, L)) * 0.5 + 0.5 * max(dot(N_spec, L), 0.0), 0.0);
    float specNdotV = max(abs(dot(N_spec, V)), 0.001);

    float D = ggxNDF(NdotH, a);
    float Vis = smithVis(specNdotV, specNdotL, a2);
    vec3 F = schlickF(VdotH, F0);

    vec3 specular = D * Vis * F * specNdotL * specScale * 3.0;

    // --- 宽叶: 高roughness GGX (宽角度柔和高光, 拓宽可见角度范围至50%+) ---
    // roughness=0.75 → GGX分布在NdotH=0.5处仍有峰值的~23%, 确保光源旋转时
    // 法线贴图凹凸产生的高光在宽范围内持续可见
    float roughWide = 0.75;
    float aWide = roughWide * roughWide;
    float a2Wide = aWide * aWide;
    float D_wide = ggxNDF(NdotH, aWide);
    float Vis_wide = smithVis(specNdotV, specNdotL, a2Wide);
    // 宽叶强度: 约为窄叶的1/3, 不喧宾夺主但确保持续可见
    specular += D_wide * Vis_wide * F * specNdotL * specScale * 1.0;

    // ========================================================================
    // === 漫反射 Diffuse (能量守恒 Lambertian) ===
    // ========================================================================
    // 需求来源: PBR要求能量守恒 — 反射(specular)和漫反射(diffuse)的能量之和不超过入射光
    //           kd=(1-F)(1-metallic): 反射带走的能量不再用于漫反射
    // 数据来源: F(上方Schlick计算)/metallic(调用方传入)/baseColor(纹理颜色, 不受法线贴图影响!)
    //           ambient(光照强度推导)/NdotL(法线贴图扰动的法线)/lStr(用户光照强度)
    // 原理: Lambert漫反射 × 能量守恒修正
    //   - (1-F): 各向异性反射带走的光能量(高反射角→少漫反射)
    //   - (1-metallic): 金属没有漫反射(所有光要么反射要么吸收)
    // 意图: baseColor×光照 = 受normal map影响的漫反射(通过NdotL), 但baseColor本身不被修改!
    // 合理性: 业界主流PBR Default Lit式diffuse项标准实现
    vec3 kd = (1.0 - F) * (1.0 - metallic);
    // 漫反射: 有色环境光 + 方向光照
    // 关键1: 环境光(ambientColor)是弥散光, 不受kd(微表面能量守恒)影响!
    // 关键2: 环境光是无方向漫反射, 对正反面有同样影响 → 不受facingMul影响!
    //        只有方向光照(NdotL*lStr)受facingMul影响(正反面接收的方向光不同)
    vec3 diffuse = baseColor * (ambientColor + facingMul * kd * NdotL * lStr * 0.70);
    // ========================================================================
    // === 各向异性 Aniso Scattering — 与方向光照关联 ===
    // ========================================================================
    // 需求来源: 风主要求各向异性必须根据方向光照计算! 变色范围收窄!
    //
    // 原理: 蝴蝶翅膀鳞片的structural color(结构色)是光学散射现象:
    //   - 光线以掠射角入射半透明薄膜时产生干涉散射
    //   - 散射强度同时取决于: 光源角度(NdotL)和观察角度(NdotV)
    //   - 只在掠射角(光源和视线都接近与表面平行)时才显著
    //
    // 数据来源:
    //   geoN — 几何法线(平滑), L — 方向光照(来自uLightDir), V — 视线(0,0,1)
    //   uAniso — CPU传入的用户颜色(xyz)+强度(w)
    //   T/B — 切线/副切线, 用于各向异性方向调制
    // ========================================================================

    // ========================================================================
    // === 各向异性 Aniso Scattering — 掠射角色相偏移 ===
    // ========================================================================
    // 需求来源: 风主要求 —
    //   各向异性应该只改变色相! 不是叠加颜色!
    //   各向异性完全平坦看不出法线贴图影响(用平滑geoN, 不用N_spec)
    //
    // 原理: 蝴蝶翅膀鳞片的结构色(structural color)是光学干涉散射:
    //   不同角度入射/反射的光路径长度不同 → 干涉颜色随角度变化(色相偏移)
    //   这不是"在原色上加一层颜色", 而是"原色在掠射角时色相发生偏移"!
    //
    // 数据来源:
    //   geoN — 几何法线(平滑), L — 方向光照(来自uLightDir), V — 视线(0,0,1)
    //   uAniso — CPU传入的用户颜色(xyz: 色相偏移目标色)+强度(w)
    //   baseColor — 纹理/程序化的原始颜色
    // ========================================================================

    // === 各向异性色相偏移 ===
    // 需求来源: 风主要求 — 各向异性只改变色相, 且改变的色相必须与设置的颜色(uAniso.xyz)关联
    //
    // 根因修复: 之前用rgb2hsv(diffuse)提取色相, 但diffuse=baseColor*kd*(ambient+NdotL*lStr)*facingMul,
    //   在掠射角处kd→0(各向异性反射带走能量)→diffuse→黑色→rgb2hsv(黑色)返回H=0(红色)!
    //   这导致掠射角处色相瞬间变为红色, 与设置颜色毫无关联!
    // 修复: 用baseColor(原始纹理颜色, 未受光照修正)提取HSV色相, 绝不用diffuse!
    //
    // 原理: 蝴蝶翅膀鳞片的结构色(structural color)是光学干涉散射:
    //   不同角度入射/反射的光路径长度不同 → 干涉颜色随角度变化(色相偏移)
    //   这不是"在原色上叠加颜色", 而是"原色在掠射角时色相发生偏移"!

    // 掠射角因子: geoN(平滑几何法线)与V(视线)的夹角
    // 需求: 光照旋转时, 至少50%角度内应有效果, 按照 弱-强-弱 线性过渡
    // 
    // 核心分析:
    //   各向异性效果取决于两个角度的配合:
    //   1. 视线角 (geoN·V): 观察者与表面的夹角
    //   2. 光源角 (geoN·L): 光源与表面的夹角 — 用户旋转UI光照角度时此值变化
    //
    //   旧代码 anisoFactor=pow(1-|signedNdotV|,2) 完全不依赖L → 旋转光照角度时各向异性不变!
    //   旧代码 lightMod=1-|geoNdotL|*0.3 范围仅[0.7,1.0] → 几乎看不出光照角度影响
    //
    // 新方案: 以 geoNdotL (光源-法线夹角) 为主驱动变量做 弱-强-弱 窗
    //   geoNdotL=1 (光正对表面)→弱, geoNdotL=0 (光从侧面来)→强, geoNdotL=-1 (背光)→弱
    //   抛物线: 1-geoNdotL² → 在 geoNdotL=0 时=1(最强), 在 ±1 时=0(最弱)
    //   这覆盖了从光源正对到背光的完整180°范围的50%+ (geoNdotL∈[-0.7,0.7]区间因子>0.5)
    float signedNdotV = dot(geoN, V);
    float geoNdotL = dot(geoN, L);
    // 主因子: 光源角度的弱-强-弱窗 (以侧光最强)
    float anisoFactor = 1.0 - geoNdotL * geoNdotL;
    // 观察角度调制: 掠射角观察时散射增强 (但不为0时也有效果, 用线性而非平方)
    float viewMod = 0.4 + 0.6 * (1.0 - abs(signedNdotV));  // 正对=0.4, 掠射=1.0
    anisoFactor *= viewMod;

    // 色相偏移: 只在anisoStrength>0时生效
    // 关键: 用baseColor(原始颜色)提取HSV, 不用diffuse(光照后颜色)!
    // #1699R6: 全类型per-emitter各向异性(vEmAniso由VS按归属emitter填充)
    vec4 anisoParam = vEmAniso;
    vec3 finalDiffuse = diffuse;
    if(anisoParam.w > 0.001 && anisoFactor > 0.001){
        // 基于baseColor提取色相 — baseColor不受光照/能量守恒影响, HSV稳定
        vec3 baseHSV = rgb2hsv(baseColor);
        vec3 anisoHSV = rgb2hsv(anisoParam.xyz);
        // 色相环形最短路径插值: 找到baseColor色相→anisoParam色相的最短旋转方向
        float hueDiff = anisoHSV.x - baseHSV.x;
        if(hueDiff > 0.5) hueDiff -= 1.0;
        if(hueDiff < -0.5) hueDiff += 1.0;
        // blend: 0(正面)→1(掠射角), 平滑过渡
        float blend = anisoFactor * clamp(anisoParam.w, 0.0, 1.0);
        // 偏移后的色相: 从baseColor色相→anisoParam色相
        float shiftedHue = fract(baseHSV.x + hueDiff * blend + 1.0);
        // 用baseColor的S和V(原始饱和度和明度)重建偏移后的颜色
        // — baseColor未受光照影响, S和V稳定, 不会像diffuse那样在掠射角变黑
        vec3 shiftedColor = hsv2rgb(vec3(shiftedHue, baseHSV.y, baseHSV.z));
        // 各向异性结构色是掠射角散射的"额外光":
        //   正面(blend=0): 用原diffuse
        //   掠射角(blend=1): 用shiftedColor(色相偏移后的原始色)
        //   混合方式: linear interpolation — 掠射角处diffuse已经很暗(kd→0),
        //             shiftedColor接管显示, 模拟结构色在掠射角发光!
        finalDiffuse = mix(diffuse, shiftedColor, blend);
    }
    // debug modes
    if(uDebugMode == 1) return diffuse;
    if(uDebugMode == 2) return clamp(specular, 0.0, 1.0);
    if(uDebugMode == 3) return N_spec * 0.5 + 0.5;
    if(uDebugMode == 4) return finalDiffuse;

    return finalDiffuse + specular;
}
vec3 blackbodyApprox(float t){
 t=clamp(t,0.0,1.0);
 vec3 c=mix(vec3(0.05,0.0,0.0),vec3(0.85,0.08,0.0),smoothstep(0.0,0.28,t));
 c=mix(c,vec3(1.0,0.35,0.02),smoothstep(0.18,0.48,t));
 c=mix(c,vec3(1.0,0.82,0.25),smoothstep(0.40,0.72,t));
 return mix(c,vec3(1.0,0.97,0.88),smoothstep(0.65,1.0,t));
}
float sdSegment(vec3 p, vec3 a, vec3 b){
 vec3 pa=p-a, ba=b-a;
 float h=clamp(dot(pa,ba)/max(dot(ba,ba),1e-6),0.0,1.0);
 return length(pa-ba*h);
}
// 3D 动态闪电 — 控制点连续扰动 (禁止固定折线棍)
vec3 lightningPtWarp(vec3 pt, float along, float tAnim, float seedN, float jag, int sv){
 float crawl=sin(tAnim*18.0-along*12.0+seedN*6.283);
 float crawl2=cos(tAnim*22.0+along*9.0-seedN*4.0);
 float wx=perlin3D(vec3(along*5.0,tAnim*1.05,seedN*4.0))*2.0-1.0;
 float wy=perlin3D(vec3(along*4.0+1.3,tAnim*1.25,seedN*2.0))*2.0-1.0;
 float wz=perlin3D(vec3(along*6.0+2.7,tAnim*1.45,seedN*3.0))*2.0-1.0;
 float amp=jag*(0.40+0.60*along);
 vec3 off=vec3(wx*amp+crawl*jag*0.14, wy*amp*0.40+crawl2*jag*0.08, wz*amp*0.90+crawl*jag*0.22);
 if(sv==2) off=vec3(off.x*1.35, off.y*0.55, off.z*1.05);
 else if(sv==9) off=vec3(off.x*0.95, off.y*0.65, off.z*1.25);
 else if(sv==4) off=vec3(off.x*1.1, off.y*1.2, off.z*1.4);
 return pt+off;
}
vec3 lightningSampleWarp(vec3 p, float tAnim, float seedN, float jag){
 return p+vec3(
  perlin3D(p*vec3(2.6,3.1,2.4)+vec3(tAnim*0.55,seedN,0.0)),
  perlin3D(p*vec3(2.3,2.7,3.2)+vec3(0.0,tAnim*0.65,seedN)),
  perlin3D(p*vec3(3.1,2.2,2.6)+vec3(seedN,tAnim*0.45,0.0))
 )*jag*0.048-jag*0.024;
}

// 盒壁软衰减 — 密度必须在包围盒边缘归零, 消灭面片剪影
// 云雾生消: 寿命比例前25%淡入、后25%淡出 (线性; 禁止二次Hermite把有效过渡压成一瞬)
// age=已过寿命比例(0→1), lifeR=剩余寿命比例(1→0)
float volCloudLifeFade(float age, float lifeR){
 float tin=clamp(age/0.25, 0.0, 1.0);
 float tout=clamp(lifeR/0.25, 0.0, 1.0);
 return tin*tout;
}
float volSoftBound(vec3 p){
 float b=max(abs(p.x),max(abs(p.y),abs(p.z)));
 return smoothstep(0.92, 0.28, b);
}
// 云雾: 盒只防 raymarch 漏边; 外形严禁吃盒 (否则方块洋葱)
// 注意: 必须 edge0<edge1; 降序 smoothstep 在部分驱动上恒为0 → 整团消失
float volSoftBoundCloud(vec3 p){
 float b=max(abs(p.x),max(abs(p.y),abs(p.z)));
 return 1.0 - smoothstep(0.96, 1.05, b);
}
float volSoftEllipsoid(vec3 p, vec3 scale){
 float r=length(p*scale);
 return 1.0 - smoothstep(0.12, 0.82, r);
}
// 球形包络: fallK 越大越收成小团、边越硬
// v58b: volCloudCore内已改用warped r直接计算exp(-r²fallK), 此函数无调用者, 保留注释存档
// float volSoftEllipsoidCloud(vec3 p, vec3 scale, float fallK){
//  float r2=dot(p*scale, p*scale);
//  return exp(-r2*fallK);
// }
float volFbm3(vec3 p){
 float n=perlin3D(p)*0.5+0.5;
 n=0.50*n + 0.28*(perlin3D(p*2.07+3.1)*0.5+0.5)
         + 0.14*(perlin3D(p*4.2+7.7)*0.5+0.5)
         + 0.08*(perlin3D(p*8.1+13.0)*0.5+0.5);
 return n;
}
vec3 volNoiseP(vec3 p, float seed, vec3 adv, float tSlow){
 float s=fract(seed*0.00137);
 return p*1.4 + vec3(s*17.1, s*31.7, s*9.3) + adv + vec3(0.0, tSlow, 0.0);
}
float volFbm2(vec3 p){
 float n=perlin3D(p)*0.5+0.5;
 return 0.55*n + 0.30*(perlin3D(p*2.03+3.1)*0.5+0.5) + 0.15*(perlin3D(p*4.1+7.7)*0.5+0.5);
}
// 云雾核心: 球形收光必须在 |p|<~0.75 内结束 — 禁止吃到单位盒竖直面
// rKill 只用升序 smoothstep; 盒衰减只防漏边不参与外形
float volCloudCore(vec3 p, vec3 scl, float densAmt, float soft, float eRate, float seed,
                   float edgeWiden, float wispy, int style, out float nOut){
 // 性能 early-out: raymarch 进入盒面时 boxR≈1.0, 前几步 dens 必然为 0
 // boxKill 在 boxR>0.88 时 = 0; rKill 在 r>rHi 时 = 0
 // 这些区域跳过全部 perlin3D (6次/fragment×无效步数), 只做 1 次距离判断
 float boxR0=length(p);
 if(boxR0 > 0.88){ nOut=0.0; return 0.0; }
 float softN=clamp(soft/1.5, 0.0, 1.0);
 float softEff=clamp(softN+(edgeWiden-1.0)*0.08, 0.0, 1.0);
 // 用近球形度量, 避免 scl 把某一轴拉到盒壁
 float r=length(p*scl);
 // v58b洋葱纹根治: style5烟雾scl等轴 → r纯径向 → raymarch定步长采样陡峭径向
 // exp(-r²fallK)时产生同心环带混叠(=洋葱层次感); 云雾靠扁scl各向异性+更低fallK掩盖
 // 修法: 位置低频perlin扰动半径 r'=r*(1+0.38*wn(p)) — 沿任何射线wn都在变化,
 // r'非单调 → 径向环带彻底破碎; wn频率≈整粒尺度(凹坑不是麻点), seed隔离粒子
 // (方向基warp不可用: 过中心射线dir恒定→中心区仍纯径向)
   if(style==5){
    // v59洋葱纹根治: 中频warp破碎径向环带 (原理见git历史)。
    // #1683性能: 删除高频wn2采样(每次volCloudCore调用省1次perlin3D;
    // raymarch 10步×10团重叠时显著), 等效破碎力并入主warp幅度
    // (0.24+0.14合并为0.34, 频率3.2单一八度, 视觉验证无洋葱纹回归)。
    float wn  = perlin3D(p*scl*3.2 + vec3(seed*0.013, seed*0.007, seed*0.017));
    r *= 1.0 + wn*0.34;
    if(r > 0.84){ nOut=0.0; return 0.0; }
   } else if(r > 0.78){ nOut=0.0; return 0.0; }  // rKill 二级 early-out (非style5路径不变)
  // 最软也要 fallK≥3.2 / rHi≤0.78, 否则填满盒子 → 左右竖切边
  float fallK=mix(9.0, 3.4, softEff);
  if(style==1) fallK=mix(8.2, 3.8, softEff);
  if(style==0) fallK=mix(8.5, 3.6, softEff);
   if(style==4) fallK=mix(10.5, 6.0, softEff);   // 棉花白云: 适度 fallK → 边缘清晰但体积充实
   if(style==5) fallK=mix(9.5, 5.5, softEff);   // v58b烟雾: 降fallK壳层更厚更柔, 配合warp压制残余环带
  float rLo=mix(0.26, 0.42, softEff);
  float rHi=mix(0.58, 0.76, softEff);
  if(style==1){ rLo=mix(0.22, 0.38, softEff); rHi=mix(0.52, 0.72, softEff); }
   if(style==4){ rLo=mix(0.30, 0.38, softEff); rHi=mix(0.60, 0.74, softEff); } // 棉花: 宽体积+锐过渡(比style1略窄)
    if(style==5){ rLo=mix(0.26, 0.36, softEff); rHi=mix(0.58, 0.74, softEff); } // v59: 高频warp把边缘样本外推→放宽rHi补偿, 保持覆盖稳定不引入稀疏闪烁
  float rKill=1.0-smoothstep(rLo, rHi, r);
  rKill=pow(rKill, (style==4)?1.15:1.0);  // 棉花: 轻微锐化外缘
 // 额外保险: 靠近盒壁强制灭 dens
 float boxKill=1.0-smoothstep(0.72, 0.88, boxR0);
 // v58b: 直接用(warped)r计算 — 与volSoftEllipsoidCloud(p,scl,fallK)=exp(-r²fallK)数学等价
 // style5的r已含噪声warp → env等值面非球面, 同心壳破碎
 float env=exp(-r*r*fallK)*rKill*boxKill;
 float t=(eRate<=1e-5)?0.0:(uTime*eRate);
 // #1686b: 风致平流(per-emitter) — 密度场噪声坐标沿风向滚动。
 // vWindDrv/vWindDir 由VS按粒子归属emitter计算(风力×风感度/12 与外部风取大),
 // 多发射器(云雾+烟雾共存)各自独立, 修改任一参数不再互串。
 // 速度 = drive×2.0单位/s (满风drive=1 → 2单位/s×盒半宽~500px = 1000px/s
 // ≈ 与物理平流×30同量级; 参考"变化"eRate默认0.24→0.096单位/s, 满风为其~20倍)。
 vec3 advOff = vec3(vWindDir.x, vWindDir.y, 0.0) * (vWindDrv * 2.0) * uTime;
 float freq=(style==0)?2.00:((style==1)?1.50:((style==2)?1.55:((style==4)?1.25:1.35)));
 vec3 q=p*scl*freq + vec3(seed*0.011, seed*0.006, seed*0.015) + advOff;
 vec3 q2=p*scl*(freq*2.10) + vec3(seed*0.019, 0.0, seed*0.010) + advOff*1.4;
 vec3 q3=p*scl*(freq*3.40) + vec3(seed*0.027, seed*0.013, 0.0) + advOff*1.9;
  if(t>0.0){
   float rise=(style==0)?1.20:((style==1)?0.50:0.85);
   float tScale=(style==4)?1.6:1.0;  // 棉花白云: 更大时间偏移系数
   q+=vec3(t*0.40*tScale, -t*rise*tScale, t*0.30*tScale);
   q2+=vec3(-t*0.28*tScale, -t*rise*0.65*tScale, t*0.50*tScale);
   q3+=vec3(t*0.20*tScale, -t*rise*0.40*tScale, -t*0.28*tScale);
   // #1683性能: 涡流warp从3次perlin(3轴独立)降为2次 — z轴复用x轴噪声
   // (wx*0.35正交摆动), 视觉等效(翻滚随机性保留), 每步省1次perlin3D。
   float tw=t*((style==0)?0.50:0.26);
   if(style==4) tw=t*0.55;  // 棉花: 增强空间域调制
   float wx=perlin3D(q*0.40+vec3(tw,0.0,0.0));
   vec3 w=vec3(wx, perlin3D(q*0.40+vec3(wx*0.5, tw+19.0, 0.0)), wx*0.35);
   w.y += 0.35*wx;
   float wAmp=(style==4)?0.90:0.55;  // 棉花: 更大涡流偏移幅度
   q+=w*(0.20+wAmp*clamp(eRate,0.0,1.5));
  }
 float n=perlin3D(q)*0.5+0.5;
 float n2=perlin3D(q2)*0.5+0.5;
 float n3=perlin3D(q3)*0.5+0.5;
 nOut=clamp(n*0.50+n2*0.35+n3*0.15, 0.0, 1.0);
 // 絮状镂空 — 谷底接近 0, 禁止填成实心椭圆
 float body=mix(0.02, 1.20, n)*mix(0.05, 1.0, n2)*mix(0.30, 1.0, n3);
 if(style==0){
  // 水蒸气: 细丝可见 (勿动 style1 白云)
  float strand=smoothstep(0.22, 0.68, n)*smoothstep(0.20, 0.64, n2);
  body=mix(body*0.22, body, strand);
  body*=mix(0.70, 1.0, 1.0-wispy*0.35);
 } else if(style==1){
  // 水汽云: 柔和半透明水汽感 (低对比 fluff, 边缘柔, 与棉花白云 style4 形成对比)
  float fluff=n*0.45+n2*0.38+n3*0.17;
  body=mix(0.02, 1.20, smoothstep(0.30, 0.70, fluff))*mix(0.30, 1.0, n2);
  } else if(style==4){
   // 棉花白云: 大团块聚合 — 用大尺度perlin做"雕刻"而非"镂空"
   // 关键: body大部分区域保持可见, 但在perlin低值区域显著压暗→创造密度谷
   vec3 cp1 = q*0.40 + vec3(0.0);
   vec3 cp2 = q*0.50 + vec3(5.1, -3.3, 1.4);
   // 大尺度perlin: 决定哪里有团块(高值)哪里有谷(低值)
   float g1 = perlin3D(cp1)*0.5+0.5;
   float g2 = perlin3D(cp2)*0.5+0.5;
   // carving: 低值区压暗但不归零 → 保持可见但有密度变化
   float carve1 = smoothstep(0.15, 0.65, g1);  // g1<0.15→carve=0(暗谷), g1>0.65→carve=1
   float carve2 = smoothstep(0.20, 0.70, g2);
   // OR逻辑: 只要一个perlin高就保留 → 保持大面积可见
   float cloudCarve = max(carve1, carve2*0.8);
   // 额外乘法: 两层都中等时加亮 (创造峰)
   float lumpBoost = carve1 * carve2;
   // 基础fluff
   float fluff = n*0.35 + n2*0.35 + n3*0.30;
   float baseFluff = mix(0.15, 0.90, smoothstep(0.25, 0.75, fluff));
   body = baseFluff * cloudCarve + lumpBoost * 0.30;
   body = clamp(body, 0.0, 1.35);
   } else if(style==2){
    // 雾气: 薄纱仍可见
    body=mix(0.14, 1.00, n)*mix(0.28, 1.0, n2)*mix(0.50, 1.0, n3);
    } else if(style==5){
     // v58烟雾: 大尺度噪声雕块(参照棉花白云style4) — 团块聚合无洋葱壳
     // 与style4区别: 无lumpBoost尖峰, 雕谷更深(smoothstep 0.12起), 保持烟的连续丝缕
     // #1683性能: g2第二雕块采样删除 — carve的max(carve1, carve2*0.85)与
     // 单雕块+更深谷阈值视觉等效(团块聚合形态由g1主导), 每步省1次perlin3D。
     vec3 cp1 = q*0.45 + vec3(0.0);
     float g1 = perlin3D(cp1)*0.5+0.5;
     float carve1 = smoothstep(0.10, 0.62, g1);
     float cloudCarve = carve1;
     float fluff = n*0.40 + n2*0.35 + n3*0.25;
     float baseFluff = mix(0.20, 1.00, smoothstep(0.22, 0.72, fluff));
     body = baseFluff * cloudCarve;
     body = clamp(body, 0.0, 1.30);
    } else {
   // 毒气等
   float carve=smoothstep(0.20, 0.68, n2);
   body=mix(0.16, 1.20, n)*mix(0.30, 1.0, carve)*mix(0.50, 1.0, n3);
  }
  body*=mix(1.0, mix(0.45, 1.0, n2), clamp(wispy,0.0,1.0)*0.55);
  body=clamp(body, 0.0, 1.30);
  // 移除 max(densAmt, 0.25) 下限 — 否则体积参数(densMul)无法将密度降到0
  // 其他style的densMul均>1.0, 移除下限不影响它们
  return env*body*densAmt;
 }
// 雪花SDF辅助 (10种风格共用)
float snowFold60(float ang){
 float a=mod(ang,6.2831853); if(a<0.0)a+=6.2831853;
 a=mod(a,1.0471976);
 if(a>0.5235988)a=1.0471976-a;
 return a;
}
float snowHexR(float ang){
 float a=snowFold60(ang);
 return 0.8660254/max(0.2,cos(a));
}
float snowSoft(float d, float hw){ return clamp(1.0-d/max(0.001,hw),0.0,1.0); }
// 线段软距离 — 多重分支用
float snowSeg(vec2 p, vec2 a, vec2 b, float hw){
 vec2 pa=p-a, ba=b-a;
 float h=clamp(dot(pa,ba)/max(dot(ba,ba),1e-6),0.0,1.0);
 return snowSoft(length(pa-ba*h), hw);
}
// 六臂多重分枝 (L1侧枝+L2细叉+末端开叉) — fold60对称域内只需画一侧
float snowDendriteArms(float r, float a6, float armW){
 float ax=r*cos(a6), ay=r*sin(a6);
 vec2 p=vec2(ax,ay);
 float d=snowSoft(ay,armW)*clamp(1.0-ax/0.90,0.0,1.0)*smoothstep(0.0,0.04,ax);
 // L1: 沿主臂多站 ±60° 侧枝 (fold后画+侧即可)
 for(int k=0;k<5;k++){
  float along=0.16+float(k)*0.13;
  float sLen=0.11+float(k)*0.012;
  float hw1=armW*(0.72-float(k)*0.04);
  vec2 o=vec2(along,0.0);
  vec2 tip=o+vec2(0.50,0.866)*sLen;
  d=max(d, snowSeg(p,o,tip,hw1));
  // L2: 侧枝中段再分小叉
  vec2 mid=mix(o,tip,0.55);
  float s2=sLen*0.42;
  d=max(d, snowSeg(p, mid, mid+vec2(0.87,0.50)*s2, hw1*0.65));
  d=max(d, snowSeg(p, mid, mid+vec2(0.00,1.00)*s2*0.85, hw1*0.55));
 }
 // 末端开叉
 vec2 tip0=vec2(0.78,0.0);
 d=max(d, snowSeg(p, tip0, tip0+vec2(0.45,0.78)*0.14, armW*0.55));
 d=max(d, clamp(1.0-r/0.10,0.0,1.0)); // 实心芯, 禁止圆环框
 return d;
}
// 火焰黑体: 深红→橙→黄, 严禁冲白
vec3 fireBody(float t){
 t=clamp(t,0.0,1.0);
 vec3 c=mix(vec3(0.12,0.01,0.0), vec3(0.95,0.18,0.02), smoothstep(0.0,0.35,t));
 c=mix(c, vec3(1.0,0.45,0.04), smoothstep(0.28,0.62,t));
 return mix(c, vec3(1.0,0.78,0.18), smoothstep(0.55,0.92,t));
}
// 非随机模型: 自定义色主导 (参考树叶); 随机模型保留程序化色
vec3 applyUserColor(vec3 baseCol){
 if(vAtlasColor != 0) return baseCol;
 if(vType==11u || vType==12u) return max(vColor.rgb, vec3(0.02));
 if(vType==10u){
  vec3 t=max(vColor.rgb, vec3(0.02));
  float tm=max(max(t.r,t.g),t.b);
  return mix(baseCol, baseCol*(0.55+0.45*t/max(tm,1e-3)), 0.22);
 }
 float lum = max(dot(baseCol, vec3(0.299, 0.587, 0.114)), 0.12);
 return mix(baseCol, max(vColor.rgb, vec3(0.0)) * (0.40 + 0.90 * lum), 0.90);
}

// 体积密度 — 纯程序化, 无贴图; 外观完全由物理状态 + 柏林噪声驱动
float volDensity(vec3 p, uint type, float splash, out vec3 emitCol, out float absorb){
 emitCol=vec3(0.0); absorb=1.0;
 float dens=0.0;
 float age=clamp(vAge,0.0,1.0);
 float lifeT=clamp(1.0-vLifeRatio,0.0,1.0);
 // 寿命生消: 新生即可见(≥0.4), 中段满开, 临终淡出 — 禁止 lifeT=0 整团灭灯
 // 寿命门: 末端消隐; 烟/火用 age 做 FS 生消 (出生即可见)
 float death=smoothstep(0.0,0.22,vLifeRatio);
 float lifeGate=death;
 if(type==11u||type==12u){
  // 生消改乘最终 alpha (见 volumetricRaymarchAll); dens 不乘, 避免 raymarch 早饱和只剩~1s观感
  lifeGate=1.0;
 } else if(type==10u){
  // 火焰 billboard 主路径自管 25%/25%; mesh 备用也用同规则
  float tin=clamp(age/0.25,0.0,1.0);
  float tout=clamp(vLifeRatio/0.25,0.0,1.0);
  lifeGate=tin*tout;
 }
 vec3 adv=-vVel*(0.0015+0.001*age);
 float tSlow=uTime*0.15;

 if(type==7u && splash<0.5){
  // 雨丝: 速度对齐的极细软胶囊 (非冰柱面片)
  float va=uTypeVfx[7].x;
  float spd=max(length(vVel.xy),40.0);
  // 软胶囊要有 ≥3px 屏宽, 同时保持细长感 (非冰柱)
  float thin=38.0+22.0*va+clamp(spd*0.05,0.0,22.0);
  float r=length(p.xz);
  float body=exp(-r*r*thin);
  float along=smoothstep(1.1,0.3,abs(p.y));
  float tip=exp(-r*r*(thin*1.6))*exp(-pow(abs(abs(p.y)-0.7)*2.8,2.0));
  dens=(body*along*1.6+tip*0.9)*lifeGate;
  dens*=0.88+0.12*volFbm2(volNoiseP(p*vec3(7.0,1.6,7.0),vSeed,adv,tSlow*0.25));
  emitCol=applyUserColor(vec3(0.85,0.88,0.93))*3.0;
  absorb=dens*0.18;
 } else if((type==7u && splash<1.5) || type==14u){
  // 水花: 皇冠溅射 — 雨落地用雨 VFX; 独立水花用 type14
  float va=(type==7u)?clamp(uTypeVfx[7].z,0.0,1.5):uTypeVfx[14].x;
  float vb=(type==7u)?mix(0.65,1.1,clamp(uTypeVfx[7].y,0.0,1.5)/1.5):uTypeVfx[14].y;
  float vc=(type==7u)?0.55:uTypeVfx[14].z;
  float t=max(lifeT,0.05);
  float imp=max(clamp(vImpactStr,0.0,2.0), 0.95);
  float scale=1.0;
  float rainAmp=(type==7u)?clamp(0.55+0.7*uTypeVfx[7].z,0.0,1.6):1.0;
  vec2 bias=vImpact*(0.10+0.14*imp)*scale;
  vec2 pq=vec2(p.x, p.z)-bias*t;
  float rad=length(pq);
  float h=p.y;
  float ang=atan(pq.y, pq.x);
  // 贴地薄垫 (撞击坑)
  float pad=exp(-rad*rad*(5.5/max(scale,0.2)))*exp(-abs(h)*14.0)*0.55*(1.0-t*0.7);
  // 升起的冠环 (Milk crown)
  float crownR=(0.10+t*(0.38+0.28*vc)*imp)*scale;
  float crownH=(0.08+(0.42+0.28*va)*imp*(1.0-t*0.85))*scale;
  float crown=exp(-pow((rad-crownR)*(16.0+10.0*vb)/max(scale,0.2), 2.0));
  crown*=exp(-pow((h-crownH)*7.5, 2.0));
  crown*=smoothstep(-0.05, 0.04, h);
  // 径向溅射柱 (spokes)
  float spokes=0.0;
  int nSp=12;
  for(int s=0;s<12;s++){
   if(s>=nSp)break;
   float a0=float(s)*6.2831853/float(nSp)+vSeed*0.013;
   float dAng=abs(atan(sin(ang-a0), cos(ang-a0)));
   float spokeR=(0.12+t*(0.55+0.25*vb)*imp)*scale*(0.75+0.25*fract(float(s)*0.17+vSeed*0.001));
   float spokeH=(0.10+0.55*imp*(1.0-t)*fract(float(s)*0.29+0.11))*scale;
   float wall=exp(-dAng*dAng*(70.0+40.0*vb))*exp(-pow((rad-spokeR)*9.0,2.0));
   wall*=exp(-pow((h-spokeH)*5.5,2.0))*smoothstep(-0.02,0.06,h);
   spokes+=wall;
  }
  // 尖端飞沫珠
  float beads=0.0;
  int nBead=14;
  for(int s=0;s<14;s++){
   if(s>=nBead)break;
   float a0=float(s)*0.4488+vSeed*0.019;
   vec2 dir=normalize(vec2(cos(a0),sin(a0))+bias*0.35);
   float dropR=(0.18+t*(0.62+0.28*vb)*imp)*scale*(0.55+0.45*fract(float(s)*0.23+vSeed*0.001));
   float hz=(0.12+0.55*imp*(1.0-t)*fract(float(s)*0.31+0.07))*scale;
   float beadR=0.045*scale*(0.7+0.5*fract(float(s)*0.41));
   float bd=exp(-length(vec3(pq-dir*dropR, h-hz))/max(beadR,0.02));
   beads+=pow(bd, 1.6);
  }
  float shape=(pad*0.9 + crown*(1.6+0.8*va) + spokes*(1.3+1.1*vb) + beads*(1.1+0.9*vb))*lifeGate;
  // 仅轻软边, 禁止大椭圆抹成水滴团
  shape*=mix(0.55, 1.0, volSoftBound(p));
  dens=clamp(shape, 0.0, 4.0)*0.42*rainAmp;
  float ndv=clamp(1.0-abs(p.z)*1.05,0.0,1.0);
  float aniso=pow(ndv, 4.0);
  emitCol=applyUserColor(vec3(0.03,0.08,0.14)*(0.45+0.55*aniso));
  absorb=dens*0.36;
 } else if(type==15u || (type==7u && splash>=1.5)){
  // 水波: 雨落地相位与独立水波(type15)同 dens / 同 VFX — 形状禁止另改
  float va=uTypeVfx[15].x, vb=uTypeVfx[15].y, vc=uTypeVfx[15].z;
  float rad=length(p.xy);
  float te=max(lifeT,0.08);
  float imp=max(clamp(vImpactStr,0.0,2.0),0.8);
  float rainScale=1.0;
  float rainAmp=(type==7u)?clamp(uTypeVfx[7].z,0.0,1.5):1.0;
  float aAcc=0.0;
  float crest=0.0;
  int rings=2+int(clamp(va*2.0,0.0,2.0));
  for(int k=0;k<3;k++){
   if(k>=rings)break;
   float ringR=(0.05+te*(0.58+0.32*vc+float(k)*0.13)*imp)*rainScale;
   float atten=exp(-float(k)*0.5)*exp(-te*0.4)*lifeGate;
   float softW=(1.85+1.25*vb)/max(rainScale,0.2);
   float dR=rad-ringR;
   float w=exp(-pow(dR*softW, 2.0));
   float rippleN=0.5+0.5*perlin3D(vec3(p.xy*3.2+float(k)*1.7, vSeed*0.01+te*1.8));
   w*=mix(0.85, 1.1, rippleN);
   aAcc+=w*atten;
   // 脊线更尖: softW*2.8 → 高光带宽远小于水体环 (形状参数勿改, 只靠 STEPS/网格提分辨率)
   crest+=exp(-pow(dR*(softW*2.8), 2.0))*atten*(0.7+0.3*rippleN);
  }
  float hollow=smoothstep(0.012*rainScale, (0.09+0.05*te)*rainScale, rad);
  float zSoft=exp(-abs(p.z)*4.5);
  float shape=aAcc*zSoft*hollow*2.4;
  shape*=volSoftBound(p)*volSoftEllipsoid(p,vec3(0.9,0.9,1.55));
  float n=volFbm2(volNoiseP(vec3(p.xy*2.0,p.z*1.6),vSeed,vec3(0.0),tSlow*0.1));
  shape*=0.72+0.28*n;
  dens=shape*0.48*rainAmp;
  float aniso=pow(clamp(1.0-abs(p.z)*1.2,0.0,1.0), 3.5);
  // 仅暗体密度; 白高光只在最终折射 pass (crest 只影响吸收厚薄)
  emitCol=applyUserColor(vec3(0.03,0.08,0.13)*(0.45+0.55*aniso));
  absorb=dens*(0.28+0.10*clamp(crest,0.0,1.0));
 } else if(type==9u){
  // ========== 闪电种类 — 3D 动态体积电弧 (禁止固定折线棍) ==========
  // 0云地直闪 1分叉云地 2云间横闪 3珠闪 4面闪
  // 5紫电 6青电 7球闪 8多回击 9蛛网闪
  int sv=clamp(vTexIdx-92, 0, 9);
  float lenCtrl=clamp(uTypeVfx[9].x,0.0,1.5);
  float jagCtrl=clamp(uTypeVfx[9].y,0.0,1.5);
  float forkCtrl=clamp(uTypeVfx[9].z,0.0,1.5);
  float seedN=fract(vSeed*0.013);
  float epoch=floor(uTime*(5.5+float(sv)*1.2)+seedN*17.0);
  float tAnim=uTime*(9.0+float(sv)*2.5)+seedN*40.0+lifeT*4.0;
  float lifePulse=smoothstep(0.0,0.015,vLifeRatio)*smoothstep(0.0,0.18,1.0-vLifeRatio*0.25);
  float flash=mix(0.72,1.0,vBlink)*lifePulse;
  float jag=(0.12+0.58*jagCtrl)*mix(0.75,1.35,float(sv%3)*0.45);
  float thick=(0.022+0.034*lenCtrl)*mix(0.88,1.28,float((sv/3)%3)*0.4);
  if(sv==3) thick*=0.68;
  if(sv==4) thick*=1.85;
  if(sv==7) thick*=1.55;
  int forks=0;
  if(sv==1||sv==9) forks=2+int(clamp(forkCtrl*3.0,0.0,4.0));
  else if(sv==0) forks=int(clamp(forkCtrl*1.5,0.0,2.0));
  else if(sv==5||sv==6) forks=1+int(clamp(forkCtrl*2.0,0.0,3.0));
  else if(sv==8) forks=3+int(clamp(forkCtrl*2.0,0.0,3.0));
  vec3 colCore=max(vColor.rgb, vec3(0.05));
  vec3 colGlow=(length(uLtGlow)>0.01)?uLtGlow:vec3(0.55,0.78,1.0);
  if(sv==5){ colCore=mix(colCore,vec3(0.95,0.85,1.0),0.35); colGlow=mix(colGlow,vec3(0.72,0.40,1.0),0.5); }
  else if(sv==6){ colCore=mix(colCore,vec3(0.85,1.0,0.98),0.35); colGlow=mix(colGlow,vec3(0.25,0.95,0.85),0.5); }
  else if(sv==4){ colCore=mix(colCore,vec3(1.0,0.97,0.90),0.25); }
  else if(sv==7){ colCore=mix(colCore,vec3(1.0,0.95,0.75),0.25); }
  dens=0.0; emitCol=vec3(0.0); absorb=0.0;
  vec3 pAnim=lightningSampleWarp(p, tAnim, seedN, jag);
  if(sv==7){
   // 球闪: 漂移核心 + 旋转螺旋弧 (3D)
   vec3 cCenter=vec3(sin(tAnim*1.7)*0.10, cos(tAnim*2.1)*0.08, sin(tAnim*1.4)*0.09);
   float dBall=length(pAnim-cCenter)-0.20;
   float coreB=exp(-max(dBall,0.0)*max(dBall,0.0)/(thick*thick*1.1));
   float glowB=exp(-max(dBall+0.14,0.0)/(thick*3.8))*0.58;
   float arcCore=0.0;
   for(int k=0;k<5;k++){
    float ang=tAnim*3.8+float(k)*1.256+seedN*2.0;
    float rr=0.26+0.07*sin(tAnim*4.5+float(k)*1.9);
    vec3 prev=cCenter+vec3(cos(ang)*rr, -0.22, sin(ang)*rr);
    prev=lightningPtWarp(prev, 0.0, tAnim, seedN, jag*0.7, sv);
    for(int s=1;s<7;s++){
     float u=float(s)/6.0;
     float a2=ang+u*3.14159*1.35;
     vec3 cur=cCenter+vec3(cos(a2)*rr*(1.0-u*0.25), (u-0.5)*0.55, sin(a2)*rr*(1.0-u*0.25));
     cur=lightningPtWarp(cur, u, tAnim+float(k)*0.4, seedN, jag*0.65, sv);
     float seg=sdSegment(pAnim, prev, cur);
     float pulse=0.55+0.45*sin(tAnim*24.0-u*10.0+float(k));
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
    float ph=tAnim*1.35+float(k)*1.05+seedN*3.0;
    vec3 a=vec3(sin(ph)*0.55, 0.35+0.38*sin(ph*0.65), cos(ph*0.85)*0.42);
    vec3 b=vec3(sin(ph+1.35)*0.72, -0.42+0.12*sin(ph*1.2), cos(ph*0.7+0.8)*0.55);
    a=lightningPtWarp(a, fract(ph*0.2), tAnim, seedN, jag*1.1, sv);
    b=lightningPtWarp(b, fract(ph*0.2+0.5), tAnim+0.6, seedN, jag*1.1, sv);
    float seg=sdSegment(pAnim, a, b);
    float pulse=0.50+0.50*sin(tAnim*19.0+float(k)*2.3);
    coreS=max(coreS, exp(-seg*seg/(thick*thick*pulse*0.62)));
    glowS=max(glowS, exp(-seg/(thick*4.5))*0.50);
   }
   float n=perlin3D(pAnim*3.2+vec3(tAnim*0.4,seedN,0.0))*0.5+0.5;
   dens=(coreS*1.6+glowS*0.55)*(0.42+0.58*n)*lifeGate;
   emitCol=applyUserColor(mix(colGlow,colCore,n))*dens*(5.5+2.0*lenCtrl)*flash;
   absorb=dens*0.02;
  } else {
   const int SEGS=12;
   float coreMax=0.0, glowMax=0.0;
   int strokeCount=(sv==8)?3:1;
   for(int stroke=0;stroke<3;stroke++){
    if(stroke>=strokeCount) break;
    float stOff=float(stroke)*0.41+seedN;
    float stAnim=tAnim+stOff*11.0;
    float stEpoch=epoch+float(stroke)*3.0;
    float stFlash=(sv==8)?smoothstep(0.0,0.12,fract(stAnim*0.65+stOff))*smoothstep(0.55,0.08,fract(stAnim*0.65+stOff)):1.0;
    vec3 pts[13];
    if(sv==2){
     pts[0]=vec3(-0.95, (seedN-0.5)*0.35, sin(stAnim*0.9)*0.12);
     pts[SEGS]=vec3(0.95, (fract(seedN*3.1)-0.5)*0.35, sin(stAnim*1.1+1.0)*0.22);
    } else {
     pts[0]=vec3(sin(stAnim*0.35)*0.06, 0.98, cos(stAnim*0.42)*0.05);
     pts[SEGS]=vec3((fract(seedN*7.1+stEpoch*0.03)-0.5)*jag*0.38, -0.98, (fract(seedN*3.3+stEpoch*0.05)-0.5)*jag*0.28);
    }
    for(int i=1;i<SEGS;i++) pts[i]=mix(pts[0],pts[SEGS],float(i)/float(SEGS));
    for(int iter=0;iter<3;iter++){
     int step=SEGS>>iter; if(step<1)break;
     for(int i=step;i<SEGS;i+=step){
      float h=fract(sin((19.0+float(i)*23.1+seedN*110.0+stEpoch*2.9+float(iter)*9.0)*0.017)*43758.5);
      float h2=fract(sin((7.0+float(i)*41.0+seedN*50.0+stEpoch)*0.023)*24634.1);
      float amp=jag*(0.55/float(iter+1))*(0.25+0.75*float(i)/float(SEGS));
      if(sv==2){ pts[i].y+=(h-0.5)*2.0*amp; pts[i].z+=(h2-0.5)*2.0*amp*0.75; }
      else { pts[i].x+=(h-0.5)*2.0*amp; pts[i].z+=(h2-0.5)*2.0*amp*0.65; }
     }
    }
    for(int i=0;i<=SEGS;i++){
     float along=float(i)/float(SEGS);
     pts[i]=lightningPtWarp(pts[i], along, stAnim, seedN+stOff*0.17, jag, sv);
    }
    if(sv==3){
     // 珠闪: 光珠沿路径奔跑 (3D 球体, 非静态断线)
     float travel=fract(stAnim*0.38+seedN);
     for(int b=0;b<8;b++){
      if(b>=8) break;
      float bt=fract(float(b)*0.125+travel);
      int bi=min(int(bt*float(SEGS)), SEGS-1);
      float segT=fract(bt*float(SEGS));
      vec3 bp=mix(pts[bi], pts[bi+1], segT);
      bp=lightningPtWarp(bp, bt, stAnim+float(b)*0.3, seedN, jag*0.85, sv);
      float bd=length(pAnim-bp);
      float pulse=0.65+0.35*sin(stAnim*28.0-float(b)*1.7);
      coreMax=max(coreMax, exp(-bd*bd/(thick*thick*0.42*pulse))*1.35);
      glowMax=max(glowMax, exp(-bd/(thick*3.5))*0.45);
     }
     for(int i=0;i<SEGS;i++){
      float along=(float(i)+0.5)/float(SEGS);
      float beadVis=smoothstep(0.28,0.72,0.5+0.5*sin(along*18.0-stAnim*6.0+seedN*8.0));
      float seg=sdSegment(pAnim, pts[i], pts[i+1]);
      float pulse=0.45+0.55*sin(stAnim*20.0-along*11.0);
      coreMax=max(coreMax, exp(-seg*seg/(thick*thick*pulse*0.55))*beadVis*0.35);
     }
    } else {
     for(int i=0;i<SEGS;i++){
      float along=(float(i)+0.5)/float(SEGS);
      float pulse=0.48+0.52*sin(stAnim*22.0-along*13.0+seedN*2.0);
      float seg=sdSegment(pAnim, pts[i], pts[i+1]);
      coreMax=max(coreMax, exp(-seg*seg/(thick*thick*pulse*0.52))*stFlash);
      glowMax=max(glowMax, exp(-seg/(thick*4.8))*0.52*stFlash);
     }
    }
    if(sv==8 && stroke==0){
     for(int k=0;k<3;k++){
      if(k>=strokeCount) break;
      float ox=(float(k)-1.0)*(0.10+0.04*sin(stAnim*2.0+float(k)));
      for(int i=0;i<SEGS;i++){
       vec3 a2=pts[i]+vec3(ox, sin(stAnim*3.5+float(i)*0.4)*0.04, ox*0.45);
       vec3 b2=pts[i+1]+vec3(ox, sin(stAnim*3.5+float(i+1)*0.4)*0.04, ox*0.45);
       float seg=sdSegment(pAnim, a2, b2);
       float stF=smoothstep(0.0,0.15,fract(stAnim*0.55+float(k)*0.33));
       coreMax=max(coreMax, exp(-seg*seg/(thick*thick*0.58))*stF*0.85);
      }
     }
    }
    float dFork=1e5;
    for(int f=0;f<6;f++){
     if(f>=forks) break;
     float ff=float(f);
     float h0=fract(sin((41.0+ff*17.0+seedN*70.0+stEpoch)*0.019)*23421.1);
     int bi=clamp(2+int(h0*float(SEGS-4)),1,SEGS-2);
     vec3 fa=pts[bi];
     float side=sign(h0-0.5); if(abs(side)<0.1) side=1.0;
     int fjMax=(sv==9)?5:3;
     for(int j=0;j<5;j++){
      if(j>=fjMax) break;
      float fj=float(j+1);
      float hj=fract(sin((55.0+ff*13.0+fj*29.0+seedN*40.0+stEpoch)*0.021)*19283.7);
      float forkPulse=0.55+0.45*sin(stAnim*16.0+ff*2.5+fj*1.1);
      vec3 fb;
      if(sv==9)
       fb=fa+vec3(side*(0.16+0.38*forkCtrl*forkPulse)*(0.5+0.5*hj), -0.04-0.03*fj+sin(stAnim*5.0+fj)*0.03, (hj-0.5)*jag*0.75);
      else
       fb=fa+vec3(side*(0.14+0.32*forkCtrl*forkPulse)*(0.55+0.45*hj), -0.10-0.08*fj, (hj-0.5)*jag*0.45);
      fb=lightningPtWarp(fb, float(bi)/float(SEGS)+fj*0.07, stAnim+ff, seedN, jag*0.9, sv);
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
 } else if(type==10u){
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
  else if(sv==2){ fat=1.05; tall=0.92; coreK=6.5; warp=0.07; hollow=0.22; tipSoft=0.2; } // 炉
  else if(sv==3){ fat=1.90; tall=1.10; coreK=2.2; warp=0.18; }              // 野火
  else if(sv==4){ fat=0.72; tall=1.30; coreK=7.5; warp=0.08; }              // 蓝
  else if(sv==5){ fat=0.95; tall=1.00; coreK=4.0; warp=0.14; sparse=0.28; } // 绿磷
  else if(sv==6){ fat=0.78; tall=1.10; coreK=7.0; warp=0.05; hollow=0.30; } // 白热
  else if(sv==7){ fat=1.40; tall=0.58; coreK=2.8; warp=0.16; sparse=0.48; baseSoft=0.12; } // 余烬
  else if(sv==8){ fat=0.36; tall=1.95; coreK=18.0; warp=0.03; }             // 喷射
  else { fat=2.15; tall=0.50; coreK=1.9; warp=0.14; tipSoft=0.30; }         // 地火
  warp *= (0.55+0.70*fTurb/2.2);
  vec3 pF=p;
  // 上升平流扭曲 — 连续噪声, 禁止 sin(n*ang) 十字瓣
  vec3 wp=pF*vec3(1.8/fat, 1.2/tall, 1.8/fat)+vec3(0.0,-tAnim*0.70,0.0);
  pF.x += (perlin3D(wp+vec3(0,3,0))-0.0)*warp*1.1;
  pF.z += (perlin3D(wp+vec3(5,0,2))-0.0)*warp*1.1;
  pF.y += (perlin3D(wp+vec3(1,7,3))-0.0)*warp*0.35;
  float yN=clamp((pF.y+1.0)*0.5, 0.0, 1.0);
  float rXZ=length(pF.xz);
  // 半径随高度收束的软椭圆柱
  float rad = mix(0.55*fat, 0.12*fat, pow(yN, 0.75));
  float core = exp(-(rXZ*rXZ)/(max(rad*rad,1e-4)*2.2/max(coreK*0.25,0.5)));
  float body = smoothstep(rad*1.55, rad*0.35, rXZ);
  float env = mix(body, core, 0.55);
  env *= smoothstep(-0.98+baseSoft, -0.20, pF.y);
  env *= smoothstep(1.08-tipSoft, 0.12+tipSoft*0.4, pF.y);
  // 盒边强衰减 — 消灭立方体面片剪影
  float boxSoft = volSoftBound(p);
  env *= pow(clamp(boxSoft,0.0,1.0), 1.35);
  vec3 np=volNoiseP(pF*vec3(2.2,1.5,2.2)+vec3(0.0,-tAnim*0.55,0.0), vSeed, adv*0.7, 0.0);
  float n=volFbm2(np);
  float n2=perlin3D(np*2.1)*0.5+0.5;
  // 气态明暗: 下限保留连通, 禁止挖成碎十字
  float billow=mix(0.40, 1.20, pow(smoothstep(0.10,0.75,n), 1.05))*mix(0.75,1.15,n2);
  if(sparse>0.01) billow*=mix(1.0-sparse*0.7, 1.0, smoothstep(sparse*0.4, sparse+0.2, n2));
  dens=env*billow*lifeGate;
  dens=clamp(dens*(0.90+0.40*fInt),0.0,1.65);
  dens*=(1.0-hollow*smoothstep(0.08,0.38,length(pF*vec3(1.15,0.65,1.15))));
  float temp=clamp((0.20+dens*0.70)*(0.72+0.38*(-pF.y+0.15)+0.18*rise+0.22*core)*fHeat,0.0,0.93);
  vec3 bb=fireBody(temp);
  if(sv==4) bb=mix(vec3(0.05,0.18,0.85),vec3(0.55,0.85,1.0),temp);
  else if(sv==5) bb=mix(vec3(0.04,0.30,0.06),vec3(0.40,0.95,0.30),temp);
  else if(sv==6) bb=mix(vec3(0.9,0.35,0.05),vec3(1.0,0.98,0.90),temp);
  else if(sv==7) bb=mix(vec3(0.55,0.12,0.02),vec3(1.0,0.45,0.08),temp);
  emitCol=applyUserColor(bb)*(1.6+1.2*fInt);
  absorb=dens*0.12; // 低吸收 → 半透气团, 非实心砖/面片
 } else if(type==11u){
  // 蒸汽/云雾: 各模型形态必须可辨 — 蒸汽细丝 ≠ 白云积云 ≠ 雾气薄纱
  int sv=clamp(vTexIdx-112, 0, 9);
  float sDens=clamp(uTypeVfx[11].x,0.0,1.5);
  float sSoft=clamp(uTypeVfx[11].y,0.0,1.5);
  float eCtrl=clamp(uTypeVfx[11].z,0.0,1.5);
  float eRate=(eCtrl<0.01)?0.0:(eCtrl*eCtrl*1.50);
  float densMul=1.0, absMul=0.55;
  float edgeW=1.0, wispy=0.45;
  int style=3;
  vec3 scl=vec3(1.0);
  vec3 albedo=vec3(1.0);
  bool brightCloud=true;
  // 水汽白云(sv4)/棉花白云(sv5)
  if(sv==0){ // 水蒸气01 — 可见但弱于白云
   densMul=1.30; absMul=0.72; scl=vec3(1.12,0.98,1.12);
   edgeW=0.95; wispy=0.60; style=0;
  } else if(sv==1){ // 水蒸气02
   densMul=1.35; absMul=0.74; scl=vec3(1.06,1.00,1.06);
   edgeW=1.05; wispy=0.55; style=0;
  } else if(sv==2){ // 毒气01
   densMul=1.40; absMul=0.75; brightCloud=false; albedo=vec3(0.55,0.85,0.20);
   edgeW=1.10; wispy=0.40; style=3; scl=vec3(1.05,1.00,1.05);
  } else if(sv==3){ // 毒气02
   densMul=1.35; absMul=0.75; brightCloud=false; albedo=vec3(0.55,0.30,0.75);
   edgeW=1.15; wispy=0.35; style=3; scl=vec3(1.02,1.02,1.02);
   } else if(sv==4){ // 水汽白云 — 饱满圆润棉絮
    densMul=1.25; absMul=1.00; scl=vec3(1.05,1.05,1.05);
    edgeW=0.95; wispy=0.60; style=1;
    } else if(sv==5){ // 棉花白云 — 凝实/锐边/立体光照 (style4 专用)
     // densMul 跟随 sSoft(体积滑条): vfxB=0→几乎无云, vfxB=默认(0.85)→正常, vfxB=1.5→浓密
     // 幂曲线 pow(volK,0.4): 低值区快速衰减, 默认值附近保持高密度
     float volK = clamp(sSoft/1.5, 0.0, 1.0);
     densMul = mix(0.02, 1.40, pow(volK, 0.4));
     absMul=1.05; scl=vec3(0.98,1.10,0.98);
     edgeW=0.80; wispy=0.30; style=4;
  } else if(sv==6){ // 乌云01 — 扁平厚重, 水平铺展 (与白云形态对比)
   densMul=1.40; absMul=1.10; brightCloud=false; albedo=vec3(0.28,0.30,0.34);
   edgeW=1.25; wispy=0.30; style=1; scl=vec3(1.35,0.72,1.35);
  } else if(sv==7){ // 乌云02 — 更扁更厚, 垂落感
   densMul=1.45; absMul=1.15; brightCloud=false; albedo=vec3(0.18,0.20,0.24);
   edgeW=1.30; wispy=0.25; style=1; scl=vec3(1.40,0.65,1.40);
  } else if(sv==8){ // 雾气01 — 薄于蒸汽, 弱于白云
   densMul=1.15; absMul=0.52; scl=vec3(1.00,1.12,1.00);
   edgeW=1.15; wispy=0.40; style=2;
  } else { // 雾气02
   densMul=1.10; absMul=0.48; scl=vec3(0.98,1.15,0.98);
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
        emitCol=vec3(1.0);
       } else {
         emitCol=applyUserColor(vec3(1.0));
       }
   }
  else emitCol=applyUserColor(albedo);
   // sDens(密度滑条)只影响最终alpha透明度, 不碰 absorb/raymarch深度
   // absorb固定 → 云团形状/大小完全不变; sDens只控制整体稀薄/浓密
   absorb=dens*absMul;
   } else if(type==12u){
   // === v58 升腾烟系(mesh体积): 完全参照云雾type11 volCloudCore ===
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
   vec3 scl=vec3(1.0);       // 方形bbox: 等轴 (云雾是扁盒scl.y<1)
   vec3 albedo=vec3(1.0);
    bool brightCloud=true;
    if(sv==0){        // 沸腾水汽: 大团翻滚
     densMul=1.30; absMul=0.72; edgeW=0.95; wispy=0.60; style=5;
     scl=vec3(1.10,1.10,1.10);
    } else if(sv==1){ // 温泉水汽: 柔和半透
     densMul=1.35; absMul=0.74; edgeW=1.05; wispy=0.55; style=5;
     scl=vec3(1.06,1.06,1.06);
    } else if(sv==2){ // 蒸汽熨斗: 细束
     densMul=1.10; absMul=0.50; edgeW=1.0; wispy=0.60; style=5;
     scl=vec3(0.72,0.72,0.72);
    } else if(sv==3){ // 桑拿热雾: 白浊浓密
     densMul=1.25; absMul=1.00; edgeW=0.95; wispy=0.60; style=5;
     scl=vec3(1.05,1.05,1.05);
    } else if(sv==4){ // 温泉热雾: 宽展薄层
     densMul=1.25; absMul=1.00; edgeW=0.95; wispy=0.60; style=5;
     scl=vec3(1.35,1.35,1.35);
    } else if(sv==5){ // 火山酸雾: 黄绿浓密
     densMul=1.40; absMul=0.75; brightCloud=false; albedo=vec3(0.55,0.85,0.20);
     edgeW=1.10; wispy=0.40; style=5;
     scl=vec3(1.05,1.05,1.05);
    } else if(sv==6){ // 炊烟袅袅: 细瘦暖灰
     densMul=1.20; absMul=0.50; edgeW=1.0; wispy=0.55; style=5;
     scl=vec3(0.66,0.66,0.66); brightCloud=false; albedo=vec3(0.75,0.73,0.70);
    } else if(sv==7){ // 浓密黑烟: 粗浓炭黑 (乌云style3同构: 高absorb显暗)
     densMul=1.40; absMul=1.10; brightCloud=false; albedo=vec3(0.13,0.12,0.11);
     edgeW=1.10; wispy=0.30; style=5;
     scl=vec3(1.10,1.10,1.10);
    } else if(sv==8){ // 香炉青烟: 细瘦青灰
     densMul=1.15; absMul=0.50; edgeW=1.0; wispy=0.55; style=5;
     scl=vec3(0.60,0.60,0.60); brightCloud=false; albedo=vec3(0.62,0.68,0.64);
    } else {          // 蜡烛余烟: 极细丝缕
     densMul=1.00; absMul=0.42; edgeW=1.0; wispy=0.60; style=5;
     scl=vec3(0.44,0.44,0.44); brightCloud=false; albedo=vec3(0.72,0.71,0.70);
    }
    float n=0.0;
     dens=volCloudCore(p, scl, densMul, sSoft, eRate, vSeed, edgeW, wispy, style, n)*lifeGate;
   dens=clamp(dens, 0.0, 1.35);
   if(brightCloud){
    emitCol=applyUserColor(vec3(1.0));
   } else {
    emitCol=applyUserColor(albedo);
   }
   absorb=dens*absMul;

 } else if(type==6u){
  // 雪花: 10种风格 + 特效三轴强驱动
  // va蓬松=臂粗/填充/不透明  vb闪光=亮斑/发光  vc翻滚=图案自旋+Z厚度
  float va=clamp(uTypeVfx[6].x,0.0,1.5);
  float vb=clamp(uTypeVfx[6].y,0.0,1.5);
  float vc=clamp(uTypeVfx[6].z,0.0,1.5);
  int sv=clamp(vTexIdx-62,0,9);
  float r=length(p.xy);
  float ang=atan(p.y,p.x)+vSeed*0.01 + uTime*(0.15+2.8*vc);
  float a6=snowFold60(ang);
  float hr=snowHexR(ang);
  // 蓬松→更厚; 翻滚→侧视更可见
  float zK=mix(14.0,4.5,clamp(va/1.5,0.0,1.0))*mix(1.0,0.55,clamp(vc/1.5,0.0,1.0));
  float zFlat=exp(-abs(p.z)*zK);
  float armW=0.022+0.055*va; // 臂宽随蓬松明显变粗
  float d=0.0;
  vec3 snowCol=vec3(0.95,0.96,0.98);
  if(sv==0){
   d=snowDendriteArms(r,a6,armW);
   d=max(d,exp(-r*r*(4.0+3.0*va)));
   snowCol=vec3(0.96,0.975,0.99);
  } else if(sv==1){
   // 扇形板: 实心板+内部分枝, 无外轮廓亮边
   float plate=pow(max(0.0,1.0-r/(0.78*hr)),0.5)*(0.50+0.35*va);
   d=max(plate*0.55, snowDendriteArms(r,a6,armW*0.7)*plate);
   d=max(d,exp(-r*r*6.0));
   snowCol=vec3(0.95,0.97,1.0);
  } else if(sv==2){
   vec2 q=p.xy*vec2(2.2,0.95); float pr=length(q); float pang=atan(q.y,q.x);
   float body=pow(max(0.0,1.0-pr/(0.70*snowHexR(pang))),0.65)*(0.7+0.3*va);
   d=max(body,snowSoft(snowFold60(pang)*pr,0.045+0.03*va)*body);
   snowCol=vec3(0.94,0.96,0.99);
  } else if(sv==3){
   d=snowDendriteArms(r,a6,armW+0.02);
   float tip=snowSoft(a6*r,0.12)*clamp(1.0-abs(r-0.72)/0.10,0.0,1.0)*0.65;
   d=max(d,tip);
   snowCol=vec3(0.97,0.98,1.0);
  } else if(sv==4){
   float aw=0.055+0.04*va;
   d=snowDendriteArms(r,a6,aw);
   d=d>0.22?clamp(d*1.35,0.0,1.0):d*0.4;
   snowCol=vec3(1.0);
  } else if(sv==5){
   float fluff=pow(clamp(1.0-r/(0.42+0.22*va),0.0,1.0),1.15);
   float stub=pow(snowSoft(a6*r,0.12+0.08*va)*clamp(1.0-r/0.82,0.0,1.0),1.05);
   d=max(fluff,stub);
   snowCol=vec3(0.98,0.99,1.0);
  } else if(sv==6){
   // 几何晶: 粗分枝星, 禁止描边六边形框
   d=snowDendriteArms(r,a6,0.040+0.025*va);
   d=d>0.20?clamp(d*1.30,0.0,1.0):d*0.35;
   snowCol=vec3(1.0);
  } else if(sv==7){
   // 符文晶: 辉光分枝+芯, 无外框/符环
   d=snowDendriteArms(r,a6,armW);
   float glow=exp(-r*r*5.0)*(0.55+0.3*vb);
   d=max(d,max(clamp(1.0-r/0.14,0.0,1.0),glow));
   snowCol=mix(vec3(0.75,0.92,1.0),vec3(0.55,0.95,1.0),clamp(glow+vb*0.3,0.0,1.0));
  } else if(sv==8){
   for(int i=0;i<6;i++){
    float a0=float(i)*1.0471976;
    float sa=ang-a0-r*2.6; sa=mod(sa+3.14159265,6.2831853)-3.14159265;
    d=max(d,snowSoft(abs(sa)*r,armW+0.02)*clamp(1.0-r/0.88,0.0,1.0));
   }
   d=max(d,snowDendriteArms(r,snowFold60(ang+r*2.6),armW*0.55)*0.55);
   d=max(d,exp(-r*r*6.0));
   float hs=0.5+0.5*sin(ang*3.0+r*4.0);
   snowCol=mix(vec3(0.55,0.75,1.0),vec3(0.85,0.55,1.0),hs);
  } else {
   for(int layer=0;layer<3;layer++){
    float pa=snowFold60(ang+float(layer)*0.15);
    d=max(d,snowDendriteArms(r,pa,0.040-float(layer)*0.008)*(1.0-float(layer)*0.12));
   }
   d=max(d,exp(-r*r*6.5));
   float hue=fract(ang/6.2831853+r*0.2+0.55);
   vec3 prism=0.5+0.5*cos(6.2831853*(hue+vec3(0.0,0.33,0.67)));
   snowCol=mix(vec3(0.95,0.97,1.0),prism,0.35+0.25*vb);
  }
  // 蓬松 → 整体密度/不透明; 闪光 → 亮斑
  float densMul=0.85+1.1*va;
  dens=d*zFlat*(1.0-smoothstep(0.55,0.92,r))*volSoftBound(p)*lifeGate*densMul;
  float n=volFbm2(volNoiseP(p*4.5,vSeed,vec3(0.0),tSlow*(0.1+0.5*vc)));
  float spark=pow(max(n,0.0),mix(8.0,3.5,clamp(vb/1.5,0.0,1.0)))*vb*(0.55+0.9*vb)*zFlat*volSoftBound(p);
  dens=clamp(dens+spark,0.0,1.8);
  emitCol=applyUserColor(snowCol)*(1.4+1.2*vb+0.35*va);
  absorb=dens*(0.22+0.18*va); // 更易积不透明
 } else {
  float softE=volSoftEllipsoid(p,vec3(1.2))*volSoftBound(p);
  float n=volFbm2(volNoiseP(p*3.0,vSeed,vec3(0.0),0.0));
  dens=softE*(0.5+0.5*n)*lifeGate;
  emitCol=applyUserColor(vec3(0.9,0.92,0.95))*1.5;
  absorb=dens*0.45;
 }
 return dens;
}

// 仅取密度 (供法线有限差分)
float densOnly(vec3 p, uint type, float splash){
 vec3 e; float a;
 return volDensity(p, type, splash, e, a);
}

// 密度等值面法线 — 正确折射法线, 禁止用位置向量冒充
vec3 densNormal(vec3 p, uint type, float splash){
 float e=0.035;
 float gx=densOnly(p+vec3(e,0,0),type,splash)-densOnly(p-vec3(e,0,0),type,splash);
 float gy=densOnly(p+vec3(0,e,0),type,splash)-densOnly(p-vec3(0,e,0),type,splash);
 float gz=densOnly(p+vec3(0,0,e),type,splash)-densOnly(p-vec3(0,0,e),type,splash);
 vec3 g=vec3(gx,gy,gz);
 float gl=length(g);
 if(gl<1e-6) return vec3(0.0,0.0,1.0);
 return g/gl;
}

bool rayBox(vec3 ro, vec3 rd, out float t0, out float t1){
 vec3 ird=1.0/rd;
 vec3 t0s=(-1.1-ro)*ird; vec3 t1s=(1.1-ro)*ird;
 vec3 tminv=min(t0s,t1s); vec3 tmaxv=max(t0s,t1s);
 t0=max(max(tminv.x,tminv.y),tminv.z);
 t1=min(min(tmaxv.x,tmaxv.y),tmaxv.z);
 return t1>max(t0,0.0);
}

void volumetricRaymarchAll(inout vec3 rgb, inout float alpha){
 vec3 lp=vLocalPos;
 float maxC=max(abs(lp.x),max(abs(lp.y),abs(lp.z)));
 if(maxC<1e-4){alpha=0.0;return;}
 vec3 pn=lp/(maxC+1e-4);
 // 从当前盒面射入内部 — 禁止写死 rd.z=-1 (翻到背面会射穿盒子导致消失)
 // 配合 main 里 FrontFacing 只画近侧壳体 → 双面可见且非双层叠绘
 vec3 faceN;
 if(abs(pn.x)>=abs(pn.y) && abs(pn.x)>=abs(pn.z)) faceN=vec3(sign(pn.x),0.0,0.0);
 else if(abs(pn.y)>=abs(pn.z)) faceN=vec3(0.0,sign(pn.y),0.0);
 else faceN=vec3(0.0,0.0,sign(pn.z));
 if(dot(faceN,faceN)<1e-6) faceN=vec3(0.0,0.0,1.0);
 vec3 rd=normalize(-faceN + vec3(pn.xy*0.05, 0.0));
 vec3 ro=pn - rd*2.2;
 float tEnter,tExit;
 if(!rayBox(ro, rd, tEnter, tExit)){alpha=0.0;return;}
 tEnter=max(tEnter,0.0);
 float path=max(tExit-tEnter,0.04);
 // 性能 early-out (云雾 type 11/12): 射线与有效云絮球(半径0.92)是否相交
 // 有效云絮在 boxR<0.88 内 (boxKill); 半径0.92保守包含全部有效区
 // 若射线最近点到原点距离>0.92, 整条射线 dens 必为0 → 跳过全部 STEPS×perlin3D
 if(vType==11u||vType==12u){
  // 射线点 p(t)=ro+rd*t; |p|^2 最小处 t*=-dot(ro,rd) (rd 单位向量)
  float tStar=-dot(ro,rd);
  float dMin=1e9;
  if(tStar<=tEnter) dMin=length(ro+rd*tEnter);
  else if(tStar>=tExit) dMin=length(ro+rd*tExit);
  else dMin=length(ro+rd*tStar);
  if(dMin>0.92){alpha=0.0;return;}
 }
 int STEPS=9;
 if(vType==7u && vSplash<0.5) STEPS=7;
 else if(vType==9u) STEPS=20; // 电弧防断线
 else if(vType==10u) STEPS=16;
  else if(vType==11u) STEPS=12;
   else if(vType==12u) STEPS=10; // #1683: 等轴盒+0.92球early-out后14步冗余(实验6步视觉OK, 取10保守); 固定位置10团垂直链完全重叠是成本主源
 else if(vType==15u || (vType==7u && vSplash>=1.5)) STEPS=18;
 else if(vType==14u || (vType==7u && vSplash>=0.5 && vSplash<1.5)) STEPS=14;
 float stepLen=path/float(STEPS);
 vec3 accum=vec3(0.0); float transm=1.0;
 float peakDens=0.0; float softAccum=0.0;
 vec3 Ldir=normalize(vec3(0.3,0.85,0.35));
 float emitGain=2.4;
 if(vType==11u){
  int svG=clamp(vTexIdx-112, 0, 9);
  // 白云再×1.5; 蒸汽×3; 雾气×2
  if(svG==5) emitGain=2.475*1.8;        // 棉花白云: 更亮更凝实
  else if(svG==4) emitGain=2.475*1.2;   // 水汽白云: 柔和
  else if(svG==2||svG==3) emitGain=2.20;
  else if(svG>=8) emitGain=1.35*2.0; // 雾气
  else emitGain=1.45*3.0; // 水蒸气
 }
   if(vType==12u){
    int svG=clamp(vTexIdx-122, 0, 9);
    if(svG<=2) emitGain=2.9;              // 水蒸气(0-2): 明亮通透
    else if(svG<=4) emitGain=2.5;         // 热雾(3-4): 柔白明亮
    else if(svG==5) emitGain=2.0;         // 火山酸雾: 浓重偏暗
    else if(svG==7) emitGain=2.0;         // 浓密黑烟: 低albedo靠高absorb显暗
    else emitGain=1.9;                    // 炊烟/青烟/蜡烛: 中等通透
   }
 if(vType==9u) emitGain=3.2;
 if(vType==10u) emitGain=2.2;
 if(vType==6u) emitGain=3.6+1.4*clamp(uTypeVfx[6].y,0.0,1.5); // 闪光→更亮
 if(vType==7u && vSplash<0.5) emitGain=3.4;
 if(vType==14u || (vType==7u && vSplash>=0.5 && vSplash<1.5)) emitGain=2.1;
 if(vType==15u || (vType==7u && vSplash>=1.5)) emitGain=1.45;
 for(int i=0;i<24;i++){
  if(i>=STEPS)break;
  if(transm<0.02)break;
  // 云雾禁像素抖动 (那就是砂粒噪点); 其它类型保留抗环抖动
  float j=(vType==11u||vType==12u)?0.5
   :fract(sin(dot(gl_FragCoord.xy,vec2(12.9898,78.233))+float(i)*47.13+vSeed*0.017)*43758.5453);
  float t=tEnter+(float(i)+j)*stepLen;
  vec3 pos=ro+rd*t;
  if(max(abs(pos.x),max(abs(pos.y),abs(pos.z)))>1.1) continue;
  float sb=(vType==11u||vType==12u)?volSoftBoundCloud(pos):volSoftBound(pos);
  bool slim=(vType==7u&&vSplash<0.5)||vType==9u||vType==6u;
  if(!slim && sb<0.001) continue;
  vec3 emitCol; float absorb;
  float dens=volDensity(pos, vType, vSplash, emitCol, absorb);
  if(dens<0.0006) continue;
  peakDens=max(peakDens, dens);
  softAccum=max(softAccum, slim?1.0:sb);
  float shadow=1.0;
  if(vType==10u){
   shadow=mix(0.50,1.0,clamp(0.35+pos.y*0.55,0.0,1.0));
  }
  float edgeW=slim?1.0:((vType==11u||vType==12u)?1.0:smoothstep(0.0,0.5,sb));
  float eg=emitGain;
  if(vType==9u) eg=3.4;
  if(vType==10u) eg=2.6;
  accum+=transm*emitCol*dens*stepLen*eg*shadow*edgeW;
  float absMul=(vType==11u||vType==12u)?1.0:1.7;
  transm*=exp(-absorb*stepLen*absMul*edgeW);
 }
 float lifeFade=smoothstep(0.0,0.05,vLifeRatio)*smoothstep(0.0,0.12,1.0-vLifeRatio*0.04);
 // 云雾/烟雾: dens 不乘寿命门; 在最终 alpha 上按寿命 25%/25% 线性淡入淡出
 if(vType==11u||vType==12u) lifeFade=volCloudLifeFade(clamp(vAge,0.0,1.0), clamp(vLifeRatio,0.0,1.0));
 float d0=(vType==7u&&vSplash<0.5)?0.0008:((vType==11u||vType==12u)?0.0010:0.0025);
 float d1=(vType==7u&&vSplash<0.5)?0.018:((vType==11u||vType==12u)?0.018:0.03);
 // 云雾 bodyFade 只看 dens (透明度), 不用盒 softAccum (那会造暗边/方边)
 float bodyFade=(vType==11u||vType==12u||vType==10u||vType==9u)
  ? smoothstep(d0,d1,peakDens)
  : smoothstep(d0,d1,peakDens)*smoothstep(0.01,0.25,softAccum);
 float rgbCap=(vType==11u)?1.65:1.8;
 rgb=min(accum*lifeFade, vec3(rgbCap));
 // 火焰额外色帽: 禁止通道顶到白
 if(vType==10u){
  // 保留黑体色阶, 只防冲白; 禁止强行压成统一橙
  float mx=max(rgb.r,max(rgb.g,rgb.b));
  if(mx>1.35) rgb*=1.35/mx;
  rgb=min(rgb, vec3(1.25,1.05,0.75));
 }
  alpha=clamp((1.0-transm)*vColor.a*lifeFade*bodyFade,0.0,1.0);
 // 水花/水波: 屏幕折射 — 适度像素位移 (过大则光影来源错乱)
 bool isWater=(vType==14u||vType==15u||(vType==7u&&vSplash>=0.5));
 if(isWater){
  float cover=clamp(max(alpha, peakDens*8.0), 0.0, 1.0);
  vec2 lp=vLocalPos.xy;
  float rad=length(lp);
  vec2 dir=rad>1e-4 ? lp/rad : vec2(1.0, 0.0);
  // 高度场跟形状走: 水花用冠环/飞沫, 水波用环脊 (勿用水滴穹顶)
  float h=cover*(1.0-clamp(rad*rad,0.0,1.0));
  if(vType==14u || (vType==7u && vSplash>=0.5 && vSplash<1.5)){
   float crownR=0.18+0.35*vAge;
   h=cover*(exp(-pow((rad-crownR)*10.0,2.0))*0.85 + exp(-rad*rad*3.0)*0.25);
  } else if(vType==15u || (vType==7u && vSplash>=1.5))
   h=cover*(0.5+0.5*sin(rad*12.0 - vAge*5.0))*smoothstep(0.02,0.15,rad);
  vec2 dh=vec2(dFdx(h), dFdy(h));
  float gLen=length(dh);
  // 法线: N=normalize(-∇h, 1); 位移只取 XY, 强度克制
  vec3 N=normalize(vec3(-dh*uScreenSize*0.35, 1.0));
  float pxBend=mix(3.5, 10.0, clamp(cover,0.0,1.0)); // 原 28–64 过大
  vec2 offsetPx=N.xy*pxBend;
  // 极弱形状辅助, 禁止 lp*大常数把远处像素扯过来
  offsetPx+=lp*pxBend*0.12;
  if(vType==15u || (vType==7u && vSplash>=1.5))
   offsetPx+=dir*(pxBend*0.25*sin(rad*12.0 - vAge*5.0))*cover;
  // 场景采样: ImageArea 用图片 UV (原图已在 GPU/像素缓存), 禁止依赖全屏回读
  vec2 baseUV, sampleUV;
  if(uSceneUVMode==1){
   vec2 local=vec2(gl_FragCoord.x-uImgRect.x, gl_FragCoord.y-uImgRect.y);
   vec2 imgSz=max(uImgRect.zw, vec2(1.0));
   baseUV=vec2(local.x/imgSz.x, 1.0-local.y/imgSz.y);
   vec2 dlt=offsetPx/imgSz; dlt.y=-dlt.y;
   sampleUV=clamp(baseUV+dlt, 0.0, 1.0);
   baseUV=clamp(baseUV, 0.0, 1.0);
  } else {
   baseUV=vec2(gl_FragCoord.x/max(uScreenSize.x,1.0), 1.0-gl_FragCoord.y/max(uScreenSize.y,1.0));
   sampleUV=clamp(baseUV+offsetPx/max(uScreenSize,vec2(1.0)), 0.0, 1.0);
  }
  vec3 c0=vec3(0.0), c1=vec3(0.0);
  if(uHasScene!=0){
   c0=texture(uSceneTex, baseUV).rgb;
   c1=texture(uSceneTex, sampleUV).rgb;
  }
  float sceneLum=dot(c1,vec3(0.299,0.587,0.114));
  if(uHasScene==0 || sceneLum<0.02){
   vec2 q=sampleUV*3.0;
   float w=0.5+0.5*sin(q.x*72.0+q.y*10.0)*sin(q.y*56.0);
   c1=vec3(0.22,0.28,0.32)*(0.55+0.90*w);
   c0=vec3(0.18,0.20,0.22);
  }
  // 轻量明暗差, 勿把位移亮度差放大成假光源
  float delta=clamp(abs(dot(c1-c0,vec3(0.299,0.587,0.114)))*1.2, 0.0, 1.0);
  vec3 refr=mix(c1, c1*(0.92+0.12*delta), 0.65);
  refr*=exp(-0.08*cover);
  float aniso=pow(clamp(1.0-abs(N.z),0.0,1.0), 2.4);
  float crest=pow(smoothstep(0.02, 0.12, gLen), 6.0)*aniso;
  if(vType==15u || (vType==7u && vSplash>=1.5))
   crest=max(crest, pow(abs(sin(rad*12.0 - vAge*5.0)), 10.0)*0.35*cover);
  float bodyA=clamp(cover*0.85, 0.0, 0.88);
  float crestA=clamp(crest*0.40, 0.0, 0.32);
  // 水花缩小后 dFdx 爆炸 → 白脊盖死折射; 只压 crest, 不改 dens/尺寸
  if(vType==14u || (vType==7u && vSplash>=0.5 && vSplash<1.5)){
   float pixSpan=max(fwidth(rad), 1e-5);
   float sizeSafe=clamp(0.025/pixSpan, 0.0, 1.0);
   crest*=sizeSafe;
   crestA=clamp(crest*0.22, 0.0, 0.10);
   crestA=min(crestA, bodyA*0.18);
   bodyA=clamp(cover*0.72, 0.0, 0.78);
  }
  // 水波缩小后 dFdx 爆炸 → 白脊盖死折射; 只压 crest, dens 形状不动
  if(vType==15u || (vType==7u && vSplash>=1.5)){
   float pixSpan=max(fwidth(rad), 1e-5);
   float sizeSafe=clamp(0.025/pixSpan, 0.0, 1.0); // 屏上越大越接近1
   crest*=sizeSafe;
   // 梯度仍可能爆: 钳制 N 用的 gLen 已发生, 再硬帽 crestA
   crestA=clamp(crest*0.22, 0.0, 0.10);
   crestA=min(crestA, bodyA*0.18); // 白高光不得超过折射体
   bodyA=clamp(cover*0.72, 0.0, 0.78); // 略透, 显折射
  }
  vec3 premul=refr*bodyA + vec3(0.95,0.97,1.0)*crestA;
  float outA=clamp(bodyA+crestA, 0.0, 0.92);
  rgb=premul/max(outA,1e-4);
  alpha=outA;
 }
 if(vType==11u||vType==12u){
  if(vType==11u){
   int sv=clamp(vTexIdx-112, 0, 9);
       if(sv==5){
         // 棉花白云: 屏幕空间方向光照 + 团块alpha调制
         // 自定义颜色 = 光照颜色: vColor.rgb 作为光色tint
         vec3 lightColor = max(vColor.rgb, vec3(0.15));
         float cloudCover=clamp(alpha, 0.0, 1.0);
           alpha=smoothstep(0.06, 0.50, cloudCover);
          // ── 团块亮度调制: perlin在屏幕空间创造角度方向亮度差异 ──
          // 角度方差高的云被分类为"正常棉花白云", 而非椭球
          vec2 sp = vLocalPos.xy * 3.0;
          float lumpN1 = perlin3D(vec3(sp, vSeed*0.01))*0.5+0.5;
          float lumpN2 = perlin3D(vec3(sp*1.7+3.0, vSeed*0.01+7.0))*0.5+0.5;
          float lumpField = lumpN1*0.60 + lumpN2*0.40;
          // carving: 低perlin区域压暗RGB → 角度方向有明暗变化(团块感)
          float lumpCarve = smoothstep(0.20, 0.65, lumpField);
          float lumpMul = mix(0.30, 1.0, lumpCarve);
          // ── 方向光照 (屏幕空间, roll/pitch完全解耦) ──
          // uLightDir.xy = (roll, pitch) 度数
          //
          // === roll (水平角度): 光源绕图片旋转, 控制亮面方位 ===
          //   0°=左亮, 90°=上亮, 180°=右亮, 270°=下亮, 360°线性过渡
          //   光照方向向量: roll=0°→(-1,0), 90°→(0,1), 180°→(1,0), 270°→(0,-1)
          //
          // === pitch (仰角度): 光照模式, 4个关键角度间线性过渡 ===
          //   0°=正面光: 全亮(均匀照亮, 无方向差异)
          //   90°=侧光: roll控制方向(上方/侧面/下方等)
          //   180°=逆光: 边缘亮(各向异性, 中心暗)
          //   270°=无光: 全暗
          //   原理: 用cos/sin正交分解为4个权重
          //     A=cos(pitch): 正→前亮, 负→逆光
          //     B=sin(pitch): 正→方向光, 负→全暗
           // #1699R6: per-emitter 光照(vEmLight) — 云雾/烟雾同样按归属emitter, 禁per-type聚合
           vec4 cloudLightParams = vEmLight;
           float rollRad = cloudLightParams.x * 0.0174533;
           float pitchRad = cloudLightParams.y * 0.0174533;
           float lStr = clamp(cloudLightParams.z, 0.0, 2.0);
           // vLocalPos: 云粒子在单位盒[-2,2]内的屏幕空间坐标 (X右Y上)
           // lp2: Y方向适当拉伸使光照效果更明显
           vec2 lp2 = vec2(vLocalPos.x, vLocalPos.y * 2.0);
           // ── roll: 2D方向光照向量 ──
           // roll=0°: lightVec=(-1,0)→光源在左→左亮
           // roll=90°: lightVec=(0,1)→光源在上→上亮
           // roll=180°: lightVec=(1,0)→光源在右→右亮
           // roll=270°: lightVec=(0,-1)→光源在下→下亮
           vec2 lightVec = vec2(-cos(rollRad), sin(rollRad));
           // 方向亮度: 朝光源的像素亮, 背光源的像素暗
           float dirNdl = clamp(dot(lp2, lightVec) * 0.5 + 0.5, 0.0, 1.0);
           // ── pitch: 4状态权重 (cos/sin正交分解) ──
           float pA = cos(pitchRad);
           float pB = sin(pitchRad);
           float frontW = max(0.0, pA);   // 正面光强度: 0°=1(全亮)
           float dirW   = max(0.0, pB);   // 方向光强度: 90°=1(roll控制)
           float rimW   = max(0.0, -pA);  // 逆光边缘强度: 180°=1(边缘亮)
           float darkW  = max(0.0, -pB);  // 全暗强度: 270°=1(全暗)
           // ── 边缘亮度: 离中心越远越亮 (各向异性效应) ──
           float rimFactor = clamp(length(lp2) / 2.8, 0.0, 1.0);
           // ── 综合亮度 [0,1] ──
           // frontW: 全亮 → brightness贡献1.0
           // dirW: 方向光 → brightness贡献dirNdl (0~1, roll控制)
           // rimW: 逆光 → brightness贡献rimFactor (中心暗边缘亮)
           // darkW: 全暗 → 贡献0
           float brightness = frontW * 1.0
                            + dirW * dirNdl
                            + rimW * rimFactor;
           // darkW降低整体亮度: 270°时darkW=1→brightness归零
           brightness *= (1.0 - darkW);
           brightness = clamp(brightness, 0.0, 1.0);
           // ── 亮度→颜色映射 (方向光照) ──
           vec3 shadowCol = lightColor * vec3(0.50, 0.52, 0.58);
           vec3 hiCol = min(lightColor * vec3(1.25, 1.20, 1.12), vec3(1.35));
           float litW = smoothstep(0.10, 0.75, brightness);
           float hiW = pow(smoothstep(0.55, 1.0, brightness), 1.5);
           vec3 dirLit = mix(shadowCol, lightColor, litW);
           dirLit = mix(dirLit, hiCol, hiW * 0.50);
            // ── 环境光: 全图亮度×环境光系数 ──
            // per-type 环境光系数: 从cloudLightParams.w读取 (= uTypeLight[vType].w)
            // 系数>1部分无视全图亮度(纯白基底): coef=2+全黑图 → 环境光整体≥1
            float ambCoefC = max(cloudLightParams.w, 0.0);
            vec3 ambientLit = lightColor * (0.45 + uEnvAmbient * 1.5 * min(ambCoefC, 1.0)
                                            + max(ambCoefC - 1.0, 0.0));
           // ── 最终颜色: 方向光照 × lStr + 环境光 × (1-lStr) ──
           // lStr=0: 纯环境光(均匀照亮, 无方向差异)
           // lStr=1: 方向光照+50%环境光(立体感+底色)
           // lStr=2: 强方向光照(浓烈明暗对比)
           float lMix = clamp(lStr * 0.5, 0.0, 1.0); // lStr 0→0, 1→0.5, 2→1.0
           rgb = mix(ambientLit, dirLit, lMix);
           rgb *= mix(0.65, 1.0, lumpMul); // lumpMul: 团块亮度调制
       } else if(sv==4){
     vec3 albedo=applyUserColor(vec3(1.0));
     float cover=clamp(alpha, 0.0, 1.0);
     alpha=smoothstep(0.10, 0.55, cover);
     rgb=albedo;
   } else if(sv==0 || sv==1 || sv>=8){
    // 水蒸气/雾气: 可见但比白云淡 (alpha/亮度双压)
    vec3 albedo=applyUserColor(vec3(1.0));
    float energy=clamp(dot(accum, vec3(0.333))*lifeFade, 0.0, 2.0);
    float cover=clamp(max(alpha*1.05, energy*0.45), 0.0, 1.0);
    float aGate=(sv>=8)?0.12:0.08;
    alpha=smoothstep(aGate, 0.42, cover)*((sv>=8)?0.55:0.68);
    rgb=albedo;
     } else {
      // 毒气/乌云: 参照白云消除洋葱颜色层次 — rgb 取固有色, alpha 随密度
      // v58修复: 随机模型用 per-variant 色 (乌云深灰/毒气色), 不再强制白色
      vec3 albedo;
      if(vAtlasColor!=0){
       if(sv==2)      albedo=vec3(0.55,0.85,0.20); // 毒气01
       else if(sv==3) albedo=vec3(0.55,0.30,0.75); // 毒气02
       else if(sv==6) albedo=vec3(0.28,0.30,0.34); // 乌云01
       else if(sv==7) albedo=vec3(0.18,0.20,0.24); // 乌云02
       else           albedo=vec3(1.0);
      } else {
       albedo=applyUserColor(vec3(1.0));
      }
      float cover=clamp(alpha, 0.0, 1.0);
      float aBoost=(sv==2||sv==3)?1.45:1.25;
      alpha=clamp(smoothstep(0.08, 0.52, cover)*aBoost, 0.0, 0.92);
      rgb=albedo;
     }
   } else {
    // === v58 烟雾后处理: 完全照抄云雾水蒸气(sv0/1)路径 ===
    // rgb=固有色(亮), alpha=smoothstep(密度门) — 无0.52压暗/cap黑帽
    // 固有色: 随机模型(vAtlasColor)用 per-variant 色(黑烟炭黑/酸雾黄绿),
    //         自定义色走 applyUserColor → vColor (与 volDensity 的 emitCol 同源)
    int sv=clamp(vTexIdx-122, 0, 9);
    vec3 albedo;
    if(vAtlasColor!=0){
     // 随机模型: per-variant 固有色表 (与 volDensity emitCol 同值)
     if(sv==5)       albedo=vec3(0.55,0.85,0.20); // 火山酸雾
     else if(sv==6)  albedo=vec3(0.75,0.73,0.70); // 炊烟袅袅
     else if(sv==7)  albedo=vec3(0.13,0.12,0.11); // 浓密黑烟
     else if(sv==8)  albedo=vec3(0.62,0.68,0.64); // 香炉青烟
     else if(sv==9)  albedo=vec3(0.72,0.71,0.70); // 蜡烛余烟
     else            albedo=vec3(1.0);            // 水蒸气/热雾: 白
    } else {
     albedo=applyUserColor(vec3(1.0));
    }
    if(sv<=2){
     // 水蒸气(sv0-2): 云雾水蒸气同款 — energy+cover双门
     float energy=clamp(dot(accum, vec3(0.333))*lifeFade, 0.0, 2.0);
     float cover=clamp(max(alpha*1.05, energy*0.45), 0.0, 1.0);
     alpha=smoothstep(0.08, 0.42, cover)*0.68;
    } else {
     // 热雾(sv3-5)/烟(sv6-9): 云雾乌云/毒气同款 — 陡门消洋葱纹
     float cover=clamp(alpha, 0.0, 1.0);
     alpha=clamp(smoothstep(0.08, 0.52, cover)*1.25, 0.0, 0.92);
    }
    rgb=albedo;
   }
  }
 // 云雾/烟雾: 密度滑条统一影响alpha透明度(低=稀薄, 高=浓密), 不碰rgb亮度
 // 放在所有变体后处理之后, 确保不被覆盖
 if(vType==11u||vType==12u){
  float sDensFinal=clamp((vType==11u?uTypeVfx[11].x:uTypeVfx[12].x),0.0,1.5);
  alpha*=mix(0.30, 1.0, sDensFinal/1.5);
 }
 if(vType==9u){
  alpha=clamp(max(alpha, length(accum)*0.55*vColor.a*lifeFade*bodyFade),0.0,1.4);
  rgb*=mix(0.55,1.0,clamp(alpha*1.2,0.0,1.0));
 }
 if(vType==10u)
  alpha=clamp(max(alpha, dot(accum,vec3(0.4,0.35,0.1))*0.45*vColor.a*lifeFade*bodyFade),0.0,1.2);
}

 void main(){
  if(vLifeRatio<=0.0)discard;
 float atmosW = atmosCoverage(vType);
 if(atmosW < 0.002) discard;
    // v53: 固定0.66秒淡入/淡出 — 风主要求
    // 淡入: 从透明+小→正常, 持续0.66秒
    // 淡出: 从正常→透明+小, 持续0.66秒
    // 数据来源: vLifeRatio(1=出生→0=死亡), vInitLife(秒), ageT=1-vLifeRatio
    // 原理: ageSec = ageT * initLife, 用0.66秒做smoothstep
    float ageT31 = 1.0 - vLifeRatio;
    float ageSec = ageT31 * max(vInitLife, 0.001);
    float remainSec = vLifeRatio * max(vInitLife, 0.001);
    float birthFade = smoothstep(0.0, 0.66, ageSec);       // 0.66秒淡入
    float deathFade = smoothstep(0.0, 0.66, remainSec);     // 最后0.66秒淡出
    float endFade = birthFade * deathFade * vNearFade;
    // #1699R3c alpha谜团插桩: debug15=atmosW / 16=endFade / 17=vNearFade / 18=vColor.a
    // (灰度直出, auto-test渲flake特写定位压alpha环节)
    if(uDebugMode==15){ fragColor=vec4(vec3(atmosW),1.0); return; }
    if(uDebugMode==16){ fragColor=vec4(vec3(endFade),1.0); return; }
    if(uDebugMode==17){ fragColor=vec4(vec3(vNearFade),1.0); return; }
    if(uDebugMode==18){ fragColor=vec4(vec3(vColor.a),1.0); return; }
    if(uDebugMode==19){ fragColor=vec4(vec3(ageSec*0.5),1.0); return; }
    if(uDebugMode==20){ fragColor=vec4(vec3(vLifeRatio),1.0); return; }
    if(uDebugMode==21){ fragColor=vec4(vec3(deathFade),1.0); return; }
    if(uDebugMode==22){ fragColor=vec4(vec3(birthFade),1.0); return; }
 // 体积: 靠 dens 软边界消盒轮廓
 // 雪/雹/雾烟火: 只画朝向相机的壳体(防双层), 射线已从该面射入 → 翻面仍可见
  if(vType==7u||vType==9u||vType==10u||vType==11u||vType==12u||vType==14u||vType==15u){
   // #1699: vType==6已改实体鱼群mesh, 从体积raymarch列表移除(否则鱼被雾化劫持→暗灰像素)
   if((vType==11u||vType==12u||vType==10u) && !gl_FrontFacing) discard;
  // fix: volBox side faces (+-X/+-Y) project as thin strips under flat ext due to perspFactor
  // gl_FrontFacing=true for these tris so they bypass discard above -> band artifacts
  // Only allow raymarch on +-Z faces where |vLocalPos.z| is dominant component
  if(vType==11u||vType==12u){
   float ax=abs(vLocalPos.x), ay=abs(vLocalPos.y), az=abs(vLocalPos.z);
   if(az < 0.99 || ax >= az || ay >= az) discard;
  }
  vec3 rgb; float a;
  volumetricRaymarchAll(rgb,a);
  if(vType==14u||(vType==7u&&vSplash>=0.5&&vSplash<1.5)){
   a*=0.85;
   if(!gl_FrontFacing) a*=0.5;
  } else if(vType==15u || (vType==7u && vSplash>=1.5)){
   a *= gl_FrontFacing ? 0.78 : 0.35;
  }
  a *= atmosW;
  // 云雾/烟雾: 预乘 over — 亮云 rgb 已是固有色, *a 得白软边 (禁止边缘灰 rgb 造成黑圈)
  if(vType==11u||vType==12u){
   vec3 col=clamp(rgb, 0.0, 1.0);
   float aOut=clamp(a, 0.0, 1.0);
   if(aOut<0.002)discard;
   fragColor=vec4(col*aOut, aOut);
  } else {
   if(a<0.004)discard;
   // 闪电: 非预乘, 配合 SRC_ALPHA,ONE 只乘一次 a
   if(vType==9u) fragColor=vec4(rgb * atmosW, clamp(a,0.0,1.0));
   else fragColor=vec4(rgb*a, a);
  }
  return;
 }

   // 昆虫: 翅膀采样贴图, 身体程序化着色
   // 飞鸟(type5)完全复用凤蝶(isv==1)的 pixel shader (同一套贴图处理 + pbrShadeMesh + 发射器光照)
   if(vType==16u || vType==5u){
    float utag = vUV.x;
    int isv = (vType==5u) ? 1 : clamp(vTexIdx - 148, 0, 9);

    // === 光晕溢出pass: isv>=8 输出halo色 (放大mesh已在VS处理) ===
    if(uHaloPass == 1){
        if(isv >= 8 && utag < 2.25){
            float wingFu = fract(utag);
            // halo色: 跟随昆虫自定义色 (保持饱和度)
            vec3 haloC = (length(vColor.rgb) > 0.01) ? vColor.rgb : vec3(0.5, 0.3, 0.9);
            // 到mesh边缘的衰减: mesh放大1.4x, 新边缘在UV中心距离dc≈1.4处
            // 光晕从中心向四周柔和扩散到mesh外 (smoothstep上界必须≥放大倍数)
            float dc = length(vec2(wingFu - 0.5, vUV.y - 0.5) * 2.0);
            // 宽衰减曲线: 中心亮, 向边缘平滑淡出到mesh外 (覆盖放大后整个范围)
            float haloF = exp(-dc * dc * 0.5) * smoothstep(1.6, 0.05, dc);
            // 时间呼吸
            haloF *= (0.75 + 0.25 * sin(uTime * 2.0 + vSeed * 0.3));
            // 光晕亮度受vGlow控制
            float gs = clamp(vGlow, 0.0, 1.5);
            vec3 rgb = haloC * haloF * (0.55 + gs * 0.45);
            // v3: alpha提高50% (风主: 透明度太低需提升)
            float a = haloF * (0.25 + gs * 0.18) * 1.5;
            if(a < 0.005) discard;
            fragColor = vec4(rgb * a, a); // premultiplied over blend
            return;
        }
        // 非发光昆虫或身体部分: halo pass跳过
        discard;
        return;
    }

     if(utag < (vType==5u ? 2.0 : 2.25)){
      // 甲虫后翅: 透明膜翅, 不采样鞘翅贴图
      bool isBeetleHind = (isv == 5 && utag >= 1.0);
      if(isBeetleHind){
       // 程序化膜翅: 透明+翅脉+翅膀轮廓
       float wingU = fract(utag);
       float wingV = vUV.y;
       // 翅膀轮廓: 椭圆形收窄(翅根窄→中段宽→翅尖窄), 雕刻掉矩形边角
       float peakUx = 0.25;
       float halfWidth;
       if(wingU <= peakUx){
            float t = wingU / peakUx;
            float omt = 1.0 - t;
            halfWidth = sqrt(max(0.0, 1.0 - omt*omt));
       } else {
            float t = (wingU - peakUx) / (1.0 - peakUx);
            halfWidth = sqrt(max(0.0, 1.0 - t*t));
       }
       halfWidth *= 0.40; // 甲虫膜翅较窄
       float mid = 0.5;
        float upperEdge = mid + halfWidth * 0.30;  // 上缘(朝头): 平直
        float lowerEdge = mid - halfWidth * 0.70;  // 下缘(朝尾): 凸出
       float shapeA = 1.0;
       if(wingV > upperEdge || wingV < lowerEdge) shapeA = 0.0;
       else {
            float dEdge = min(wingV - lowerEdge, upperEdge - wingV);
            shapeA = smoothstep(0.0, 0.04, dEdge);
       }
       // 翅脉: 从翅根放射状
       float vein = 0.0;
       for(int k=0;k<10;k++){
            float frac = float(k)/9.0;
            float rootY = mid + (frac-0.5)*0.12;
            float tipY = 0.02 + frac*0.96;
            float bend = sin(float(k)*1.7) * 0.05;
            float veinY = mix(rootY, tipY, wingU) + bend*wingU;
            float d = abs(wingV - veinY);
            float thick = 0.008 * (1.0 - wingU*0.4);
            if(d < thick) vein = max(vein, 1.0 - d/thick);
       }
       // 横脉
       for(int k=0;k<4;k++){
            float crossX = 0.2 + float(k)*0.18;
            float dx = abs(wingU - crossX);
            if(dx < 0.006) vein = max(vein, (1.0 - dx/0.006)*0.5);
       }
       float a = shapeA * (0.35 + 0.10*wingU) * vColor.a * endFade * atmosW;
       vec3 col = vec3(0.80, 0.82, 0.75) * (1.0 - vein*0.5);
        col = pbrShadeMesh(col, vec2(wingU, wingV), vSeed, 30.0, 1.0, 0.35, 0.0, 0.4);
        if(vAtlasColor == 0) col = mix(col, vColor.rgb*0.8, 0.3);
        a *= (1.0 - vein*0.15);
        if(a < 0.005) discard;
        fragColor = vec4(col*a, a);
       return;
       }
        // === 翅膀贴图采样: 飞鸟走 TEX_FLY_BASE; 凤蝶等走内嵌PNG slot ===
        float wingFu = (vType==5u) ? clamp(utag * 0.5, 0.0, 0.999) : fract(utag);
        bool isHindWing = (utag >= 1.0);
        bool useEmbeddedLayout = (vType!=5u) && (isv==0 || isv==1 || isv==2 || isv==3 || isv==8);
        vec2 wingUV = vec2(wingFu, vUV.y);
        vec4 tc = vec4(1.0);
        int sampleTexIdx = vTexIdx;
        if(useEmbeddedLayout) {
            // 闪蝶(0)/炫彩蝶(8)共用粉蝶PNG; 前翅/后翅各一张原图
            int uvSv = (isv==0 || isv==8) ? 2 : isv;
            int wingSlot;
            if(uvSv==1) wingSlot = isHindWing ? 159 : 160;      // swallow hind/fore
            else if(uvSv==2) wingSlot = isHindWing ? 161 : 162; // pierid hind/fore
            else wingSlot = isHindWing ? 163 : 164;             // monarch hind/fore
            if(wingSlot>=0 && wingSlot<uAtlasCount){
                vec4 wa = uAtlasUVs[wingSlot];
                if(wa.z > wa.x && wa.w > wa.y) sampleTexIdx = wingSlot;
            }
        }
        if(sampleTexIdx>=0 && sampleTexIdx<uAtlasCount){
         vec4 aa = uAtlasUVs[sampleTexIdx];
         vec2 auv = mix(aa.xy, aa.zw, wingUV);
         tc = texture(uTextureAtlas, auv);
        }
        // ====================================================================
        // 豆娘(isv==7): 翅膀与身体同色, 默认50%透明度, 支持自定义颜色+透明度
        // 需求来源(消息#5723): 豆娘翅膀应该和身体同色, 50%透明度
        // vAtlasColor==1(默认/随机模型): 用身体金属色, alpha=0.5
        // vAtlasColor==0(自定义颜色): 用vColor.rgb作翅膀色, alpha=vColor.a(用户控制)
        // ====================================================================
        float wingU = wingFu;
        vec3 col;
        float a;
        float customTexLum = 1.0; // 自定义颜色模式: pbrShadeMesh后乘的纹理亮度
        if(isv == 7){
            float texLum = dot(tc.rgb, vec3(0.299, 0.587, 0.114));
            // 翅膀形状: 程序化椭圆形轮廓(与甲虫膜翅类似), 避免依赖低alpha贴图
            // 椭圆形: 翅根窄→0.25处最宽→翅尖收窄
            float peakUx = 0.25;
            float hw;
            if(wingFu <= peakUx){
                float t = wingFu / peakUx;
                float omt = 1.0 - t;
                hw = sqrt(max(0.0, 1.0 - omt*omt));
            } else {
                float t = (wingFu - peakUx) / (1.0 - peakUx);
                hw = sqrt(max(0.0, 1.0 - t*t));
            }
            hw *= 0.20; // 豆娘: 极窄长翅
            float wmid = 0.5;
            float wUpper = wmid + hw * 0.50;
            float wLower = wmid - hw * 0.50;
            float shapeA = 1.0;
            if(vUV.y > wUpper || vUV.y < wLower) { discard; }
            else {
                float dEdge = min(vUV.y - wLower, wUpper - vUV.y);
                shapeA = smoothstep(0.0, 0.05, dEdge);
            }
            // 翅脉: 从翅根放射状 (与甲虫类似但更密集)
            float vein = 0.0;
            for(int k=0;k<12;k++){
                float frac = float(k)/11.0;
                float rootY = wmid + (frac-0.5)*0.06;
                float tipY = 0.02 + frac*0.96;
                float veinY = mix(rootY, tipY, wingFu);
                float d = abs(vUV.y - veinY);
                float thick = 0.006 * (1.0 - wingFu*0.3);
                if(d < thick) vein = max(vein, 1.0 - d/thick);
            }
            if(vAtlasColor != 0){
                // 默认模式: 身体色 (与body FS一致 bh=195°+bodyPos*30°)
                float bodyHue = (195.0 + wingFu * 30.0) / 360.0;
                col = fshsl(bodyHue, 0.65, 0.30 + texLum * 0.25);
                col *= (0.75 + texLum * 0.45);
                col *= (1.0 - vein*0.4);
                // 默认50%透明度 × 翅膀形状
                a = 0.50 * shapeA * endFade * atmosW;
            } else {
                // 自定义颜色模式: 与其他昆虫一致 — vColor.rgb经过pbrShadeMesh后乘纹理亮度×2
                customTexLum = texLum;
                col = vColor.rgb;
                col *= (1.0 - vein*0.4);
                a = vColor.a * shapeA * endFade * atmosW;
            }
            if(a < 0.005) discard;
        } else {
        a = tc.a * vColor.a * endFade * atmosW;
        if(a < 0.005) discard;
        // DEBUG: uDebugMode==14 输出贴图alpha灰度 (验证翅膀形状是否来自贴图)
        if(uDebugMode == 14){ fragColor = vec4(vec3(tc.a), tc.a); return; }
        // ====================================================================
        // 闪蝶(isv==0): 蓝色金属结构色 + 强绿色各向异性
        // ====================================================================
        if(isv == 0 && vAtlasColor != 0){
            float lum = dot(tc.rgb, vec3(0.299, 0.587, 0.114));
            float aniso = pow(abs(vUV.y - 0.5) * 2.0, 2.5);
            float centerHi = pow(1.0 - abs(vUV.y - 0.5) * 2.0, 1.5);
            float tipGlow = smoothstep(0.3, 0.9, wingU);
            // 默认模式: 蓝色金属结构色 + 绿色各向异性高光
            vec3 morphoBase = vec3(0.08, 0.32, 0.62) * (0.6 + lum * 0.8);
            vec3 anisoColor = vec3(0.10, 0.85, 0.45);
            morphoBase += anisoColor * aniso * 0.7;
            morphoBase += vec3(0.05, 0.15, 0.35) * centerHi * 0.5;
            morphoBase += vec3(0.02, 0.08, 0.15) * tipGlow * centerHi * 0.4;
            col = morphoBase;
        }
        // ====================================================================
        // 炫彩蝶(isv==8): 用户色基础 + 光晕溢出 (specialGlowHalo)
        // #7658: 原"2D worley流光+时间循环动画"从未实现(worleyCycleSample零调用), 已删除死代码
        // ====================================================================
        else if(isv == 8){
            // 炫彩蝶默认颜色(紫色C834F5)已在 mesh VS 中写入 vColor(vTexIdx==156 且 hue<0),
            // 此处 userCol 直接取 vColor, 后续 worley 眩光/光晕自动继承紫色
            // === 用户颜色: 精确提取色相/饱和度 (跟随自定义色, 不偏移) ===
            vec3 userCol = vColor.rgb;
            float userMax = max(userCol.r, max(userCol.g, userCol.b));
            float userMin = min(userCol.r, min(userCol.g, userCol.b));
            float userH = 0.0;
            float userSat = 0.0;
            if(userMax - userMin > 0.001){
                float d = userMax - userMin;
                if(userMax == userCol.r) userH = mod((userCol.g-userCol.b)/d, 6.0);
                else if(userMax == userCol.g) userH = (userCol.b-userCol.r)/d + 2.0;
                else userH = (userCol.r-userCol.g)/d + 4.0;
                userH /= 6.0;
                userSat = d / max(userMax, 0.001);
            }
            float span = abs(vUV.y - 0.5) * 2.0;

            // === worley基础色: 直接用userCol, 不做乘法压暗 ===
            col = userCol;

            // DEBUG: uDebugMode==10 直接输出PBR前颜色
            if(uDebugMode == 10){ fragColor = vec4(col*a, a); return; }

            // === 光晕在pbrShadeMesh之后统一处理 (见下方 specialGlowHalo) ===
        }
        // ====================================================================
        // 小精灵(isv==9): 柔光翅面 + 光晕发光溢出
        // ====================================================================
        else if(isv == 9){
            vec3 texCol = tc.rgb;
            float lum = dot(texCol, vec3(0.299, 0.587, 0.114));
            float texDetail = lum;
            float span9 = abs(vUV.y - 0.5) * 2.0;
            float glowStr9 = max(vGlow, 0.0);

            if(vAtlasColor != 0){
                // 默认模式: 纹理直通 + 增强亮度
                col = texCol;
                col = mix(vec3(lum), col, 1.03);
                col = (col - 0.5) * 1.02 + 0.5;
                col = clamp(col, 0.0, 1.0);
                float rootDark = smoothstep(0.0, 0.15, wingU);
                col *= (0.75 + rootDark * 0.25);
                float lit = mix(0.95, 1.05, (1.0 - span9) * (0.5 + wingU * 0.5));
                col *= lit;
            } else {
                customTexLum = lum;
                col = vColor.rgb;
            }

            // 纹理细节叠加
            col *= (0.82 + texDetail * 0.36);

            // === 光晕在pbrShadeMesh之后统一处理 (见下方 specialGlowHalo) ===
        }
        // ====================================================================
        // 其他昆虫: 原有逻辑 (贴图直通 或 自定义颜色)
        // ====================================================================
        else if(vAtlasColor != 0){
            col = tc.rgb;
            float lum = dot(col, vec3(0.299, 0.587, 0.114));
            col = mix(vec3(lum), col, 1.03);
            col = (col - 0.5) * 1.02 + 0.5;
            col = clamp(col, 0.0, 1.0);
            float rootDark = smoothstep(0.0, 0.15, wingU);
            col *= (0.75 + rootDark * 0.25);
            float lit = mix(0.95, 1.05, (1.0 - abs(vUV.y - 0.5)) * (0.5 + wingU * 0.5));
            col *= lit;
            bool isTransparent = (isv==4 || isv==6 || isv==7);
            if(isTransparent){
                float edgeFade = pow(abs(vUV.y - 0.5) * 2.0, 3.0);
                col += vec3(0.20, 0.25, 0.30) * edgeFade * 0.15;
            }
            if(isv == 5){ // 甲虫金属光泽
                float metalGloss = pow(1.0 - abs(vUV.y - 0.5) * 2.0, 3.0);
                col += vec3(0.15, 0.20, 0.12) * metalGloss * 0.4;
            }
        } else {
            // 自定义颜色模式 — 每像素乘以纹理亮度
            // 先保存texLum, pbrShadeMesh后再乘(避免双重压暗)
            customTexLum = dot(tc.rgb, vec3(0.299, 0.587, 0.114));
            col = vColor.rgb;
        }
        } // end else (非豆娘)
        // === Per-pixel normal map params ===
        float nFreq=120.0, nStr=1.0, rough=0.45, metal=0.0, spec=0.3;
        if(isv==0){ rough=0.20; metal=0.7; spec=0.7; nFreq=160.0; }
        else if(isv==5){ rough=0.22; metal=0.6; spec=0.6; nFreq=100.0; }
        else if(isv==6||isv==7){ rough=0.30; spec=0.5; nFreq=140.0; }
        else if(isv==4){ rough=0.45; spec=0.25; nFreq=110.0; }
        else if(isv==8){ rough=0.15; metal=0.3; spec=0.8; nFreq=150.0; }
        else if(isv==9){ rough=0.35; nFreq=150.0; }
        else if(vAtlasColor != 0) { nFreq=140.0; }
        else { spec=0.15; rough=0.55; nFreq=120.0; }
        // 自定义颜色模式: 翅膀用与身体一致的pbrShadeMesh参数, 避免亮度过低
        // 炫彩蝶/小精灵(isv>=8)例外: 已各自设置了正确的材质参数
        if(vAtlasColor == 0 && isv < 8){ nFreq=35.0; nStr=0.8; rough=0.50; metal=0.0; spec=0.15; }
        // isv>=8: 回到pbrShadeMesh (完整法线贴图+各向异性+PBR)
        // worley眩光在shading之后用mix叠加
        col = pbrShadeMesh(col, wingUV, vSeed, nFreq, nStr, rough, metal, spec);

        // worley眩光流动: mix叠加在PBR着色之后
        if(isv == 8){
            vec2 wingPos = vec2(wingU, vUV.y) * 5.0;
            vec2 wor1 = worley2D(wingPos + vec2(uTime * 2.0, uTime * 1.2), 1.0);
            vec2 wor2 = worley2D(wingPos * 1.6 + vec2(-uTime * 1.5, uTime * 2.0) + 7.0, 1.0);
            float worFlow = pow(smoothstep(0.50, 0.0, wor1.x), 1.5) * 0.6
                          + pow(smoothstep(0.50, 0.0, wor2.x), 1.5) * 0.4;
            // mix: 眩光处向更亮的vColor混合, 非眩光处保持PBR着色结果
            vec3 glowCol = vColor.rgb * 1.5;  // 眩光色: 基础色提亮50%
            col = mix(col, glowCol, worFlow * 0.6);
            // 全局呼吸
            col *= (0.95 + 0.05 * sin(uTime * 3.0));
        }
        // 自定义颜色模式: pbrShadeMesh后再乘纹理亮度(翅脉/鳞片图案), ×2提亮
        // 炫彩蝶/小精灵(isv>=8)例外: 颜色由worley流光计算, 不能被customTexLum覆盖
        if(vAtlasColor == 0 && isv < 8) col *= customTexLum * 2.0;
        // 发光: 只对非闪蝶(默认)/非炫彩蝶/非小精灵在此统一处理 (它们已各自处理发光)
        // 自定义颜色模式的闪蝶(isv==0, vAtlasColor==0)走通用路径, 允许发光
        bool isSpecialGlow = (isv==8) || (isv==9) || (isv==0 && vAtlasColor != 0);
        if(vGlow > 0.01 && !isSpecialGlow){
            col *= (1.0 + vGlow * 0.5); // 乘法提亮, 保持色相
        }
        // === 炫彩蝶/小精灵光晕 (在shading之后) ===
        // 关键: 用乘法提亮保持色相, 绝不加法推向白色
        if(isv >= 8 && vGlow > 0.01){
            float gs = max(vGlow, 0.0);
            float spanAll = abs(vUV.y - 0.5) * 2.0;
            // 光晕色: 用户自定义颜色
            vec3 haloC = (length(vColor.rgb) > 0.01) ? vColor.rgb : col;

            // 整体发光: 适度乘法提亮, 保持色相 (不推向白色/不偏青)
            col *= (1.0 + gs * 0.18);

            // 翅尖+外缘: 混合halo色 (mix保持饱和度, 不用加法)
            float eGlow = smoothstep(0.10, 1.0, wingU) * smoothstep(0.05, 1.0, spanAll);
            col = mix(col, haloC * 1.4, eGlow * gs * 0.35);

            // 外缘描边: 混合halo色
            float rHalo = smoothstep(0.50, 1.0, spanAll) * smoothstep(0.05, 1.0, wingU);
            col = mix(col, haloC * 1.5, rHalo * gs * 0.35);

            // 翅尖脉冲: 乘法调制
            float tip = smoothstep(0.4, 1.0, wingU) * (0.5 + 0.5 * sin(uTime * 3.0 + vSeed * 0.5));
            col *= (1.0 + tip * gs * 0.30);

            // 时间呼吸: 乘法脉动
            float pulse = 1.0 + 0.15 * sin(uTime * 2.0 + vSeed * 0.3);
            col *= pulse;

            // worley流光斑点: 非均匀发光 — GPU worley2D, 与主着色一致的动画速度
            // 仅炫彩蝶(isv==8): 小精灵(isv==9)已去除worley眩光
            if(isv == 8){
                vec2 cycW = worley2D(vec2(wingU, vUV.y) * 5.0 + vec2(uTime * 2.0, -uTime * 1.2), 1.0);
                float cycGlow = smoothstep(0.50, 0.02, cycW.x);
                col *= (0.85 + pow(cycGlow, 1.5) * gs * 0.50);
            }
        }
        if(vGlow > 0.01) col *= (0.85 + vBlink * 0.15);
        // isv>=8: 不做等比归一化 — worley眩光需要HDR值保留明暗差异
        // 归一化会把增亮的眩光斑点压回1.0, 抹掉明暗对比
        col = clamp(col, 0.0, 4.0);
        // DEBUG: uDebugMode==13 直接输出col(不乘alpha)看真实颜色
        if(uDebugMode == 13){ fragColor = vec4(col, 1.0); return; }
        // DEBUG: uDebugMode==12 输出PBR+光晕后颜色(光晕前)
        if(uDebugMode == 12 && isv == 8){ fragColor = vec4(col*a, a); return; }
        fragColor = vec4(col*a, a);
        return;
      } else if(vType==5u){
       // 飞鸟非翅部件: 物种 albedo, 着色参数与凤蝶身体完全相同
       int bsv = clamp(vTexIdx - 52, 0, 9);
       vec3 birdBody;
       if(bsv==0){ birdBody=vec3(0.72,0.54,0.36); }
       else if(bsv==1){ birdBody=vec3(0.32,0.38,0.55); }
       else if(bsv==2){ birdBody=vec3(0.58,0.42,0.26); }
       else if(bsv==3){ birdBody=vec3(0.64,0.56,0.44); }
       else if(bsv==4){ birdBody=vec3(0.90,0.90,0.88); }
       else if(bsv==5){ birdBody=vec3(0.62,0.64,0.70); }
       else if(bsv==6){ birdBody=vec3(0.74,0.56,0.38); }
       else if(bsv==7){ birdBody=vec3(0.64,0.56,0.44); }
       else if(bsv==8){ birdBody=vec3(0.90,0.91,0.93); }
       else { birdBody=vec3(0.95,0.62,0.66); }
       float bodyA = vColor.a * endFade * atmosW;
       if(bodyA < 0.005) discard;
       vec3 col = birdBody;
       vec2 shadeUV = vec2(vUV.y, 0.5);
       if(utag < 3.0){
        float tu = clamp((utag - 2.05) / 0.9, 0.0, 1.0);
        float tv = vUV.y;
        if(bsv == 1){
            float notch = smoothstep(0.15, 0.75, tv) * (1.0 - smoothstep(0.0, 0.35, abs(tu - 0.5) * 2.0));
            if(notch > 0.45) discard;
            bodyA *= (1.0 - notch * 0.6);
        }
        float nTail = (bsv==2) ? 7.0 : (bsv==4) ? 6.0 : 5.0;
        float stripe = abs(fract(tu * nTail + 0.5) - 0.5) * 2.0;
        float shaft  = 1.0 - smoothstep(0.0, 0.22, stripe);
        float endDark = smoothstep(0.72, 1.0, tv);
        if(vAtlasColor != 0){
         col = mix(col, col*1.25, shaft*0.5);
         col *= (0.90 + 0.10 * smoothstep(0.0, 0.15, tv));
         if(bsv==1) col = mix(col, vec3(0.10,0.10,0.16), endDark*0.9);
         else if(bsv==4) col = mix(col, vec3(0.20,0.20,0.22), endDark*0.8);
         else col = mix(col, col*0.45, endDark*0.7);
        } else {
         col = vColor.rgb * (0.5 + shaft*0.2);
         col *= (1.0 - endDark*0.35);
        }
        shadeUV = vec2(tu, tv);
       } else if(utag < 4.0){
        if(vAtlasColor != 0){
         if(utag >= 3.75){
          if(bsv==4)      col = vec3(0.55,0.32,0.15);
          else if(bsv==9) col = vec3(0.20,0.12,0.10);
          else if(bsv==8) col = vec3(0.65,0.55,0.25);
          else if(bsv==2) col = vec3(0.20,0.15,0.10);
          else            col = vec3(0.25,0.18,0.10);
         } else if(utag >= 3.3){
          if(bsv==1)      col = vec3(0.10,0.10,0.16);
          else if(bsv==2) col = vec3(0.44,0.38,0.30);
          else if(bsv==4) col = vec3(0.90,0.90,0.88);
          else if(bsv==8) col = vec3(0.88,0.89,0.90);
          if(bsv==4 && vUV.y > 0.55 && vUV.y < 0.78) col = vec3(0.75,0.15,0.10);
         } else {
          if(bsv==4) col = vec3(0.15,0.15,0.16);
          else if(bsv==1) col = vec3(0.12,0.12,0.18);
          else if(bsv==5){
           float irid = sin(vUV.y * 14.0 + vSeed * 6.28) * 0.5 + 0.5;
           col = mix(vec3(0.16,0.38,0.22), vec3(0.38,0.16,0.38), irid);
          }
         }
        } else {
         col = vColor.rgb * 0.8;
         if(utag >= 3.75) col = vColor.rgb * 0.35;
        }
       } else {
        float bodyPos = clamp(vUV.y, 0.0, 1.0);
        shadeUV = vec2(bodyPos, vUV.y);
        if(vAtlasColor != 0){
         float belly = smoothstep(0.30, 0.90, bodyPos);
         if(bsv==4||bsv==8)   col = mix(col, vec3(0.90,0.90,0.88), belly*0.5);
         else if(bsv==0||bsv==6) col = mix(col, vec3(0.72,0.60,0.45), belly*0.4);
         else if(bsv==3||bsv==7) col = mix(col, vec3(0.60,0.55,0.45), belly*0.4);
         else if(bsv==9)      col = mix(col, vec3(0.98,0.72,0.75), belly*0.5);
         float furN = texture(uPerlinNormalTex, vec2(bodyPos*6.0 + vSeed*0.7, vSeed*0.3)).r;
         col *= (0.85 + furN*0.25);
        } else {
         col = vColor.rgb * 0.5;
        }
       }
       // 与凤蝶身体同一行 pbrShadeMesh 参数 (isv==1 蝴蝶身体)
       col = pbrShadeMesh(col, shadeUV, vSeed, 35.0, 0.8, 0.45, 0.0, 0.2);
       if(vAtlasColor == 0 && utag >= 4.0) col += vColor.rgb * vRim * 0.3;
       fragColor = vec4(col*bodyA, bodyA);
       return;
      } else if(utag >= 5.0) {
       // === 身体: 程序化着色 (深色+体节+毛绒+头胸腹区分+高光) ===
       // auto-test: uTestFlags bit1=关闭身体, 只渲染翅膀便于调试
       if((uTestFlags & 2) != 0){ discard; return; }
       float bodyPos = clamp(utag - 5.0, 0.0, 1.0); // 0=头部, 0.5=胸部, 1=尾端
       float bodyA = vColor.a * endFade * atmosW;
       if(bodyA < 0.005) discard;
       vec3 bodyCol;
       float bodyGirth = abs(vUV.y - 0.5) * 2.0;
       float bodyMid = 1.0 - bodyGirth;
       // 毛绒noise: 用预生成纹理替代2次perlin3D
       vec2 furUV1 = vec2(bodyPos * 4.0 + vSeed * 0.7, vUV.y * 4.0 + vSeed * 0.3);
       vec2 furUV2 = vec2(bodyPos * 6.0 + vSeed * 1.3, vUV.y * 6.0 + vSeed * 0.5);
       float furN1 = texture(uPerlinNormalTex, furUV1).r;
       float furN2 = texture(uPerlinNormalTex, furUV2).r;
       // 胸部高光带 (显示体积感)
       float thoraxHi = smoothstep(0.15, 0.35, bodyPos) * (1.0 - smoothstep(0.35, 0.55, bodyPos));
       if(vAtlasColor != 0){
        bool isBee=(isv==4),isBeetle=(isv==5),isDragon=(isv==6),isDamsel=(isv==7),isFantasy=(isv>=8);
        if(isBee){
         // 蜜蜂: 黄黑条纹 (增亮)
         if(bodyPos<0.12) bodyCol=vec3(0.35,0.25,0.15);
         else if(bodyPos<0.38){
          bodyCol=vec3(0.92,0.70,0.12);
          bodyCol = mix(bodyCol, vec3(1.0,0.85,0.25), furN1*0.4);
         } else {
          float stripe=fract(bodyPos*11.0);
          if(stripe>0.5) bodyCol=vec3(0.92,0.68,0.10);
          else bodyCol=vec3(0.15,0.10,0.05);
         }
         } else if(isBeetle){
          // 甲虫: 金属虹彩 (v14: 不用bodyMid避免棱面)
          float bh=155.0+bodyPos*45.0;
          bodyCol=fshsl(bh/360.0,0.55,0.50);
          bodyCol+=vec3(0.15,0.20,0.10)*furN1;
          bodyCol*=0.75+furN2*0.20;
         } else if(isDragon||isDamsel){
          // 蜻蜓/豆娘: 金属色+条纹 (v16: 变深V=0.35)
          float segStripe=fract(bodyPos*16.0);
          float bh=isDragon?(155.0+bodyPos*40.0):(195.0+bodyPos*30.0);
          bodyCol=fshsl(bh/360.0,0.65,0.35);
          if(segStripe>0.7) bodyCol*=0.30;
          bodyCol*=0.80+furN1*0.15;
         } else if(isFantasy){
          // 风主钦定: 炫彩蝶(isv8)紫色C834F5(hue≈286), 小精灵(isv9)黄色FFDF07(hue≈52)
          // 身体色相跟随各自翅膀初始颜色, 保持整体一致
          if(isv == 9){
           float hue=52.0+bodyPos*14.0+sin(uTime*3.0+vSeed*0.1)*6.0;
           bodyCol=fshsl(hue/360.0,0.85,0.50);
           bodyCol+=vec3(0.20,0.16,0.02)*vGlow;
          } else {
           float hue=280.0+bodyPos*60.0+sin(uTime*3.0+vSeed*0.1)*20.0;
           bodyCol=fshsl(hue/360.0,0.60,0.55);
           bodyCol+=vec3(0.15,0.10,0.20)*vGlow;
          }
           } else {
              // 蝴蝶身体: 深棕色 (v21: 更暗更细, 减少视觉干扰)
              bodyCol = vec3(0.10, 0.07, 0.05);
              float seg = fract(bodyPos * 18.0);
              if(seg > 0.85) bodyCol = vec3(0.13, 0.09, 0.06);
              float furMask = furN1*0.6 + furN2*0.4;
              bodyCol = mix(bodyCol, vec3(0.16, 0.12, 0.08), furMask*0.20);
            }
            // PBR per-pixel BRDF统一应用于所有贴图颜色物种
            bodyCol = pbrShadeMesh(bodyCol, vec2(bodyPos, vUV.y), vSeed, 35.0, 0.8, 0.45, 0.0, 0.2);
            if(vGlow>0.01) bodyCol += vec3(0.1,0.06,0.15) * vGlow * 1.5;
          } else {
          // 自定义颜色模式
          bodyCol = pbrShadeMesh(vColor.rgb * 0.5, vec2(bodyPos, vUV.y), vSeed, 35.0, 0.8, 0.50, 0.0, 0.15);
          float seg=fract(bodyPos*14.0);
          if(seg>0.8) bodyCol*=0.65;
          bodyCol += vColor.rgb * vRim * 0.3;
          if(vGlow>0.01) bodyCol += vColor.rgb * vGlow * 0.5;
         }
        fragColor=vec4(bodyCol*bodyA,bodyA);
        return;
      } else if(utag >= 4.0) {
       // === 复眼: 光泽球体 (增亮+强高光) ===
       float bodyA = vColor.a * endFade * atmosW;
       if(bodyA < 0.005) discard;
       vec3 eyeCol;
       if(vAtlasColor != 0) {
        // 眼睛固定为黑色, 保留微弱高光
        eyeCol = vec3(0.02, 0.02, 0.02);
        float eyeHi = pow(vRim, 0.4);
        eyeCol += vec3(0.15, 0.15, 0.15) * eyeHi;
        eyeCol *= (0.8 + vLight * 0.20);
       } else {
        eyeCol = vColor.rgb * (0.7 + vLight * 0.35);
       }
       if(vGlow > 0.01) eyeCol += vColor.rgb * vGlow * 0.3;
       fragColor = vec4(eyeCol * bodyA, bodyA);
       return;
      } else if(utag >= 2.55) {
       // === 腿 (增亮+分节高光) ===
       float bodyA = vColor.a * endFade * atmosW;
       if(bodyA < 0.005) discard;
       vec3 legCol;
       if(vAtlasColor != 0) {
        bool isBee=(isv==4),isBeetle=(isv==5),isDragon=(isv==6),isDamsel=(isv==7),isFantasy=(isv>=8);
        if(isBee) legCol = vec3(0.22, 0.16, 0.08);
        else if(isBeetle) {
         float bh = 150.0 + vUV.y*45.0;
         legCol = fshsl(bh/360.0, 0.35, 0.35);
         } else if(isDragon||isDamsel) legCol = vec3(0.15, 0.13, 0.10);
         else if(isv == 9) legCol = fshsl(52.0/360.0, 0.80, 0.42); // 小精灵: 黄色FFDF07(腿)
         else if(isFantasy) {
          float hue = 280.0 + sin(uTime*3.0)*20.0;
          legCol = fshsl(hue/360.0, 0.5, 0.45);
         } else legCol = vec3(0.15, 0.12, 0.08);
        float seg = fract(vUV.y * 8.0);
        if(seg > 0.7) legCol *= 0.6;
        legCol *= (0.8 + vLight * 0.25);
        // Rim光: 腿轮廓可见
        legCol += vec3(0.15, 0.12, 0.10) * vRim;
       } else {
        legCol = vColor.rgb * (0.5 + vLight * 0.5);
       }
       fragColor = vec4(legCol * bodyA, bodyA);
       return;
      } else {
       // === 触角 (增亮+末端球杆) ===
       float bodyA = vColor.a * endFade * atmosW;
       if(bodyA < 0.005) discard;
       vec3 antCol;
       if(vAtlasColor != 0) {
        bool isBee=(isv==4),isBeetle=(isv==5),isDragon=(isv==6),isDamsel=(isv==7),isFantasy=(isv>=8);
         if(isBee) antCol = vec3(0.20, 0.15, 0.08);
         else if(isBeetle) antCol = vec3(0.15, 0.12, 0.06);
         else if(isDragon||isDamsel) antCol = vec3(0.10, 0.09, 0.07);
         else if(isv == 9) antCol = fshsl(52.0/360.0, 0.80, 0.42); // 小精灵: 黄色FFDF07(触角)
         else if(isFantasy) {
          float hue = 280.0 + sin(uTime*3.0)*20.0;
          antCol = fshsl(hue/360.0, 0.5, 0.45);
         } else antCol = vec3(0.12, 0.10, 0.07);
        // 末端球杆 (凤蝶特征: 触角末端膨大)
        float antTip = smoothstep(0.6, 1.0, vUV.y);
        antCol = mix(antCol, vec3(0.30,0.22,0.16), antTip * 0.6);
        antCol *= (0.75 + vLight * 0.30);
        // Rim光
        antCol += vec3(0.12, 0.10, 0.08) * vRim;
       } else {
        antCol = vColor.rgb * (0.5 + vLight * 0.5);
       }
        fragColor = vec4(antCol * bodyA, bodyA);
        return;
       }
   }

 vec2 uv = vUV;  // 初始化为 mesh 原始 UV, 有 atlas 时重映射
 // #1699 鱼群实体 mesh (雪花槽位改造): 皮肤贴图+体形光影
  if(vType==6u){
    int fsv=clamp(vTexIdx-62,0,9);
    // #R9n45: 软件背面剔除 — 鱼mesh双面渲染无粒子内depth test, 俯视时背/腹面片
    // 投影重叠区被绘制顺序撕裂(像素PCA实锤: 正俯视G=10314/R=8639背腹各半, 上绿
    // 下红)。真实遮挡语义: 法线背离视线的表面被朝相机的表面遮挡 → discard。
    // ⚠判定必须用vNormalTrueVS(盘面钳制前快照): vNormalVS被VS"盘面法线恒定+Y"
    // 钳制成统一值(dbg30纯蓝实锤), 腹片伪装背片=剔除失效。
    // 薄鳍/鞭尾板法线垂直视线(dot≈0)不受影响; 0.02阈值抗行波法线抖动
    // #R9n59: 鳍片双面豁免 — 鲨鱼俯视远侧胸鳍/鲸胸鳍远片被背面剔除discard后只剩
    // 边缘线=白色细刺(渲染图实锤); 鳍片(u<3.5: 0尾/1背/2胸/3腹)是单层薄板无
    // 背腹两面重叠, 不存在剔除要治的撕裂问题 → 双面渲染, 颜色由双面法线
    // faceforward(VS已有)+NdotL自然处理
    // #R9n66o(#8234碎片根治): 软件背面剔除删除 — 鱼pass已有硬件z-test+写深度
    // (#8202: glClear+LEQUAL+depthMask TRUE, particle_system_opengl.cpp L3016-3028),
    // 像素级遮挡由硬件深度保证; 软件剔除dot(N,z)<-0.02判据实锤误杀尾叶下反面片
    // (俯视62°时叶带后缘法线偏下被discard=尾叶碎裂残片)。双面薄鳍(utag<3.5)继续
    // 双面渲染, faceforward光照自然处理正反面。
    // float utCull = floor(vUV.x + 1e-3);
    // bool finDblSide = (utCull < 3.5) || (utCull > 5.5 && utCull < 6.5);
    // if(!finDblSide && dot(normalize(vNormalTrueVS), vec3(0.0,0.0,1.0)) < -0.02) discard;
    // #1699R6 DEBUG25: 链路验证纯品红 (21撞全局块deathFade→白伪影, 改25)
    if(uDebugMode==25){ fragColor=vec4(1.0,0.0,1.0,1.0); return; }
    // #1699R9e DEBUG28: NdotL光照灰度 (隔离法线/光照 vs 贴图/spec的板片锯齿)
    if(uDebugMode==28){
        vec3 N28=normalize(vNormalVS);
        float d28=clamp(dot(N28, fsLightDir()),0.0,1.0);
        fragColor=vec4(vec3(d28),1.0); return;
    }
    // #1699R9e DEBUG30: 法线可视化 (N×0.5+0.5 RGB直接输出 — 看法线单元化)
    if(uDebugMode==30){
        vec3 N30=normalize(vNormalVS)*0.5+0.5;
        fragColor=vec4(N30,1.0); return;
    }
    // #R9n45 DEBUG32: 背面剔除dot值可视化 (dot(N,视线)灰度: 白=朝相机保留/黑=背离discard)
    if(uDebugMode==32){
        float d32=dot(normalize(vNormalVS), vec3(0.0,0.0,1.0));
        fragColor=vec4(vec3(clamp(d32*0.5+0.5,0.0,1.0)),1.0); return;
    }
    int fishSlot=62+fsv;
    float ufrac=fract(vUV.x);
    float utag=floor(vUV.x+1e-3);       // UV分区: 0尾鳍 1背鳍 2胸鳍 3腹/二背/臀 4身体
    // #1699R6 DEBUG26: 分区色码 — 尾黄/背红/胸绿/腹蓝/身白/二背臀灰/眼黑
    // 叠加视图系法线y符号: 法线朝上=全亮, 朝下=暗 → 定位上下翻转发生在哪一层
    if(uDebugMode==26 || uDebugMode==27){
      // #R9n62: 眼单独品红(原黑与背景混同无法定位) — 品红=眼quad已光栅化
      vec3 dc = (utag<0.5)?vec3(1.0,1.0,0.0):
                (utag<1.5)?vec3(1.0,0.0,0.0):
                (utag<2.5)?vec3(0.0,1.0,0.0):
                (utag<3.5)?vec3(0.0,0.0,1.0):
                (utag<4.5)?vec3(1.0,1.0,1.0):
                (utag>5.5&&utag<6.5)?vec3(1.0,0.0,1.0):
                (utag<5.5)?vec3(0.5,0.5,0.5):vec3(0.0,0.0,0.0);
      float nyS = (vLocalPos.y > 0.0) ? 1.0 : 0.35; // 世界系y符号: 上=亮 下=暗
      fragColor=vec4(dc*nyS,1.0); return;
    }
    if(fishSlot>=0&&fishSlot<uAtlasCount){
     vec4 fa=uAtlasUVs[fishSlot];
     // #1699R9f4: 背鳍/胸鳍(utag1/2)贴图v压缩到背色区 — 真鲨/海豚鳍背面=深灰
     // 旧全v采样把白色腹区带进鳍面=刺眼白鳍/白刺; 腹鳍/臀鳍(3.x)保持腹白缘
     float vSamp = clamp(vUV.y,0.02,0.98);
     if(utag>0.5&&utag<3.0) vSamp = 0.02 + vSamp*0.30;   // #R9f5 0.45→0.30 深背色主导
     // #1699R9h3: 尾鳍贴图v压缩 — 竖尾鲨可见区(根部被尾柄挡,可见=中后段)
     // 采样中后段偏白=白塑料尾; #R9h6 0.55→0.40 更深背色
     // #R9n61ab: 鲸豚尾utag0 0.40→0.75大幅放宽+灰化加强(渲染实锤尾镰深蓝扎眼,
     // 贴图深背蓝主导; 真海豚尾叶=体侧同灰)
     // #R9n66z(#8234尾白线根治): 鲸豚尾叶vSamp取背色带0.02-0.35 — 旧0.55-0.90
     // 采样腹部白色带=侧视尾叶白色细线(dbg31贴图直出实锤); 真海豚尾叶背面=体背灰
     if(utag<0.5) vSamp = ((fsv==5||fsv==6||fsv==9)?0.02f:0.40f) + vSamp*0.33f;
     vec2 uvi=vec2(ufrac, vSamp);
     // #1699R9e(DEBUG29贴图直出实锤): atlas槽位边界黑色分隔texel被采样 —
     // 背脊(v=0)黑虚线+头部(u=0)竖黑槽 → 槽位UV内缩5%避开边界暗带
     vec2 faSz = fa.zw - fa.xy;
     uv = mix(fa.xy + faSz*0.05, fa.zw - faSz*0.05, uvi);
    }
    vec4 tc=texture(uTextureAtlas,uv);
    if(uDebugMode==20){ fragColor=vec4(vec3(tc.a),1.0); return; } // 身体: 灰度=贴图alpha
    // #1699R9h7: DEBUG31 真·贴图直出 (旧dbg29无FS分支=假直出; 31=tc采样后立即输出)
    if(uDebugMode==31){ fragColor=vec4(tc.rgb,1.0); return; }
    float NdL=clamp(vLight,0.0,1.0);
    // === countershading 背深腹白 (#1699R5 vision: 侧影只见截面腰色→鲨/豚"通体灰白",
    //     贴图v背腹渐变在侧视投影下不可见) — 法线y直接驱动分色, 任何视角保证真实结构 ===
    // #1699R6: ny双面校正 — mesh软法线绕序朝内会把背腹对调(vision: 鲸白背深腹)
    // #1699R9e(鲨背脊黑齿排实锤): fdNf=dFdx(vLocalPos)对行波位移敏感→ny逐像素
    // 交替翻转=backF/bellyF交替=背脊黑色齿排。与pbr分支同修: N.z<0视线判定
    // #1699R9f(鲨/豚通体灰白根治): 身体区改贴图截面角vUV.y驱动(0背缝→1腹缝)!
    // 旧视图系ny在侧视腰面≈0→backF/bellyF双双失效=全屏腰色灰白(白塑料感根因);
    // vUV.y是mesh圆柱截面角, 几何稳定不受视图旋转/行波噪声影响。鳍区vUV.y=弦向
    // 保持ny驱动(鳍贴图v∈[0,1]已天然含背腹渐变=鲨尾上深下浅)
    float ny=vNormalVS.y;               // 渲染系Y=背(上)
    {
        if (normalize(vNormalVS).z < 0.0) ny = -ny;
    }
    bool isBodyU = (utag>3.5&&utag<4.5);
    float vvB = clamp(vUV.y, 0.0, 1.0);
    // #1699R9h: 背腹范围强化 — backF 0.45→0.55(背色占过半), bellyF 收0.70-0.97
    float backF  = isBodyU ? (1.0-smoothstep(0.02,0.55,vvB)) : smoothstep(0.05,0.60,ny);
    float bellyF = isBodyU ? smoothstep(0.70,0.97,vvB)       : smoothstep(-0.05,-0.60,ny);
    // #1699R9h(白鳍根因): 鳍区禁用belly提亮! — 下垂鳍法线朝下→ny<0→belly提亮
    // 1.42×=胸/尾鳍洗成白塑料刺(鲨/海豚/鲸全物种实测)
    if(!isBodyU) bellyF = 0.0;
    // #R9n46d: 蓝鲸腹白提亮压制 — bellyF 1.42×在三段色白区形成发光带(渲染图实锤)
    if(fsv==6) bellyF *= 0.35;
    // #R9n50: 大白鲨腹白压制0.6 — 腹部大片亮白发光(渲染图实锤)
    if(fsv==3) bellyF *= 0.6;
    // #R9n51: 海豚腹白压制0.5 — 腹白发光带(渲染图实锤)
    if(fsv==5||fsv==9) bellyF *= 0.62; // #R9n61f: 0.5→0.62 — 渲染实锤体腹均匀深灰无渐变, 真宽吻海豚腹白带(dolphin.jpg)清晰
    vec3 body=tc.rgb;
    // #1699R9e(#8170风主): 自定义颜色模式(vAtlasColor==0) — vColor.rgb为基底色,
    // 复用昆虫pixel shader语义(自定义色走同一PBR管线, 贴图皮肤只保留默认模式)
    if(vAtlasColor == 0) body = vColor.rgb * 0.85;
    // #1699R9f: 自定义色无贴图背腹渐变 → 身体区叠加ny法线分色保证结构
    if(vAtlasColor == 0 && isBodyU){
        backF  = max(backF,  1.0-smoothstep(0.05,0.55,ny));
        bellyF = max(bellyF, smoothstep(-0.05,-0.55,ny));
    }
    // #R9n60y: 锦鲤红斑压暗豁免 — countershading把朱红压成暗棕"煮熟虾"(渲染实锤:
    // R0.98×0.50×0.85=0.42暗红), 贴图色域检测R-G>0.25的红斑像素豁免压暗
    // #R9n61d: R门控0.10-0.30→0.40-0.60 — 旧门控把贴图深柿色缘(R0.42)也锁成
    // 亮朱红=绯盘描边丢失; 新门控只锁亮红核(R>0.6), 深缘保留贴图原色
    float isRedPatch = smoothstep(0.15, 0.35, tc.r - tc.g) * smoothstep(0.40, 0.60, tc.r);
    // #R9n61u: 白底锦鲤背灰带根治 — backF压暗把白底压成灰蓝带(渲染实锤断层灰带,
    // 真Kohaku白底纯白无背腹压暗), 锦鲤backF×0.22弱化(红斑自身已豁免)
    // #R9n63: 0.22→0.10 — 渲染实锤0.22残留蓝灰背带仍明显, 真Kohaku侧视背线纯白
    float koiBackF = backF * ((fsv==1) ? 0.10f : 1.0f) * (1.0-isRedPatch*0.88);
    body=mix(body, body*vec3(0.50,0.58,0.72), koiBackF*0.85);
    // #R9n60y: 红斑直接锁定鲜艳朱红(豁免后剩余压暗源upDot/pbr/waterTint叠加
    // 仍致暗棕, 锁色=Kohaku绯盘恒定鲜艳)
    // #R9n61n: 锦鲤绯盘锁色强化0.92→0.97+R0.82深朱红(渲染实锤斑色鲑粉橙, 真Kohaku深绯红)
    body = mix(body, vec3(0.82,0.10,0.07), isRedPatch*0.97);
    body=mix(body, min(body*1.42+0.16,vec3(1.0)), bellyF*0.78);
    // #R9n65(#8233): 纹理暗斑恢复 — 贴图眼画进皮肤贴图后, 上方fsv三段色
    // mix(0.85-0.90)把眼点洗掉(渲染实锤眼不可见); 检测近黑低饱和纹理像素
    // (眼/鲑斑点)反向恢复, 眼点×1.4加深保证可见
    if(isBodyU){
        float lumT = min(tc.r, min(tc.g, tc.b));
        float satT = max(max(tc.r,tc.g),tc.b) - lumT;
        float eyeM = (1.0f - smoothstep(0.06, 0.20, lumT)) * (1.0f - smoothstep(0.02, 0.12, satT));
        body = mix(body, tc.rgb * 1.6f, eyeM);
    }
    // #1699R9k6: 鳐(fsv4)盘体蓝紫主导 — 薄盘俯视时腹面片(indices后画)覆盖
    // 背面=看到腹白(无粒子内depth test); 蓝紫主导符合鳐背花纹且视角无关
    if(fsv==4) body=mix(body, tc.rgb*vec3(0.55,0.52,0.95), 0.55);
    // #1699R9g: 贴图细节保真 — countershading调色后按tc亮度保留纹理对比
    // (真海豚皮肤色斑/鲸斑驳纹理被大面积调色平均化=塑料感主因之一)
    float texDetail = dot(tc.rgb, vec3(0.333)) - 0.5;
    body *= 1.0 + texDetail * 0.35;
    float upDot=clamp(ny*0.5+0.5,0.0,1.0);
    if(isBodyU) upDot=clamp(1.0-vvB,0.0,1.0);   // 身体区俯仰明暗与截面角同源
    body*=mix(1.06,0.86,pow(upDot,0.8));
    // #R9n61q: 红斑高光豁免 — 渲染实锤绯盘粉红(锁色深朱+高光加白0.25=粉红 washed);
    // 真Kohaku绯盘哑光深绯, 高光×(1-isRedPatch*0.85)
    // #R9n65c: 回滚鲸豚哑光0.10实验 — 恢复R9n62全局0.26(0.10实验棱线反暴露)
    float specK = (fsv==3) ? 0.16f : 0.26f;
    body+=vec3(0.95)*pow(NdL,mix(18.0,34.0,upDot))*specK*(0.5+0.5*vRim)*(1.0-isRedPatch*0.85);
    // 水下环境泛蓝 (R5: 0.22→0.15 减弱, 保持贴图真实色)
    vec3 waterTint=vec3(0.62,0.74,0.86);
    body=mix(body,body*waterTint*1.35,0.15);
    // === #1699R9e(#8175真实度): 海豚(fsv5/9)特征沙漏侧纹 — 体侧中段深色披肩
    // (真宽吻海豚标志纹路)。#1699R9e修正: 判定用贴图vUV.y(截面角, mesh系稳定)
    // — 旧用视图系ny, 俯视旋转后背侧ny≈-0.88导致披肩失效
    // #1699R9f: capeY门控0.52-0.28→0.80-0.34 — 旧侧视腰区(v≈0.3-0.7)披肩≈0不可见
    // (真宽吻海豚披肩从背脊下包到体侧中线以下)
    if(fsv==5||fsv==9){
        float capeT = smoothstep(0.12,0.35,ufrac)*(1.0-smoothstep(0.55,0.82,ufrac));
        // #1699R9g: 披肩重构 — 真宽吻海豚: 背侧深灰披肩沿体侧以波浪线下行到
        // 体侧中部, 分界线隐约可见(旧单纯色块被背暗区吞没)
        float capeLine = 0.40 + 0.07*sin(ufrac*9.0+1.0);              // 波浪分界线
        // #R9n58m: 严格评测70% — ①披肩色深炭化(0.42浅蓝→0.16炭灰, 标准图背=深
        // 炭灰) ②分界带收紧(渲染分界模糊直线)
        float capeDeep = smoothstep(capeLine+0.07, capeLine-0.02, vUV.y);
        float capeEdge = 1.0 - smoothstep(0.0, 0.045, abs(vUV.y - capeLine));
        float cape = capeT * smoothstep(0.85,0.55,vUV.y);
        body = mix(body, body*vec3(0.16,0.19,0.24), capeDeep*0.85);
        body += vec3(0.08,0.10,0.13)*capeEdge*cape;                   // 分界微亮
    }
    // 尾鳍提亮 (utag0贴图偏暗, 与体侧协调)
    if(utag<0.5) body*=1.15;
    // #R9n58: 鲨(fsv3)尾鳍整体背灰化(合并旧R9n43根白块压暗) — 渲染图实锤尾叶浅蓝白
    // (utag0提亮1.15×腹侧贴图色), 真大白鲨尾叶背面=深灰与体背一致; 根区finRoot保留
    if(utag<0.5 && fsv==3){
     // #R9n61u: 深灰褐实心化(0.42,0.48,0.56)×0.85→(0.36,0.40,0.44)×0.95 — 渲染实锤
     // 尾鳍薄透纸片感(浅色+半透), 真大白鲨尾鳍背面厚实深灰
     body = mix(body, body*vec3(0.36,0.40,0.44), smoothstep(0.20,0.70,vUV.y)*0.95);
     float finRoot = 1.0 - smoothstep(0.10, 0.35, vUV.y);
     body *= mix(1.0, 0.45, finRoot);
    }
    // #1699R9k3: 鲸豚(fsv5/6/9)尾鳍深灰化 — 侧视尾叶白杆感, 0.52→0.38 深灰叶
    // #1699R9n11: 0.38→0.52 — v80渲染图实锤尾叶"黑色下弯钩"(与体色反差过大=断裂感)
    // #1699R9n14: 0.52→0.62 — v83仍黑(叶尖下反背光面), 0.62接近体侧灰
    // #R9n58: 鲸豚(fsv5/6/9)尾叶0.62→0.52再深灰 — 尾端小片浅蓝仍扎眼
    // #R9n58: 鲸豚(fsv5/6/9)尾叶0.62→0.52再深灰 — 尾端小片浅蓝仍扎眼
    // #R9n60l: 尾鳍根部提亮融合 — 几何上叶根(±0.035len)完全包住尾柄(halfH0.015)
    // 但叶根与尾柄夹角区背光=暗带(渲染实锤"断缝"实为暗带非几何缝), 根部提亮
    // 到体侧灰融合
    // #R9n64: 尾叶=体侧同灰(dolphin.jpg/whale2.jpg实锤: 尾叶颜色与体色一致,
    // 旧中性灰0.78+提亮1.18渲染成淡蓝扎眼薄刃=脱节观感); 分物种给体色同款灰
    // #R9n65: 提亮合群 — 体侧亮灰下尾叶0.44仍是暗块; 0.60/0.42=中间调合群
    // #R9n66d: 尾叶色与三段色同源 — 旧叶色(0.50,0.49,0.47)/(0.34,0.40,0.47)与体色
    // 断层(俯视实锤叶带浅蓝灰vs体深灰=脱节观感); 新叶主体=cSide同款+根部=cBack同款渐融
    // #R9n66e: rootFuse改用ufrac(叶展向f, 尾鳍u∈[0,1)全占) — 旧vUV.y是弦向cK
    // (LE=0.05恒rootFuse≈1)实锤=叶前缘全深色带+叶身浅色=横贯断层带
    if(utag<0.5 && (fsv==5||fsv==9)){
        body=mix(body, vec3(0.36,0.37,0.38), 0.75);   // 宽吻海豚体侧灰(#R9n66x: 0.48→0.36调暗 — 侧视薄边白线观感, 真海豚尾叶薄边=体侧灰偏暗)
        float rootFuse = 1.0-smoothstep(0.05,0.45,ufrac);
        body = mix(body, vec3(0.18,0.20,0.22), rootFuse*0.65); // 叶根融背色深灰
    }
    if(utag<0.5 && fsv==6){
        body=mix(body, vec3(0.33,0.38,0.43), 0.65);   // 蓝鲸体侧深灰蓝同款(#R9n66e贴体色)
        float rootFuse = 1.0-smoothstep(0.05,0.45,ufrac);
        body = mix(body, vec3(0.16,0.19,0.23), rootFuse*0.65);
    }
    // #R9n63: 鲑(fsv2)尾鳍深化 — 渲染实锤叉尾洗白半透明(真鲑尾暗橄榄灰, salmon.jpg),
    // 尾vSamp取深背色区(0.30起)+中性灰化0.72
    if(utag<0.5 && fsv==2){
        body=mix(body, body*vec3(0.80,0.84,0.82), 0.72);
    }
    // #R9n46: 鲸(fsv6)尾叶提亮0.75 — 0.62共享分支在海豚合适但鲸尾叶过暗(渲染图实锤左端黑块)
    if(utag<0.5 && fsv==6) body*=0.75;
    // #R9n47/#R9n58b: 锦鲤尾鳍白底红根 — 旧全粉红(渲染图实锤), 真Kohaku尾=白底为主
    // 或红白斑; 0.65→0.82白底占比(渲染图实锤均匀粉红=红白混浊) + 红根0.55→0.45
    if(utag<0.5 && fsv==1){
     body = mix(body, vec3(0.95,0.94,0.91), 0.82);
     float rroot = 1.0-smoothstep(0.0,0.22,vUV.y);
     body = mix(body, vec3(0.82,0.14,0.10), rroot*0.45);
    }
    // #R9n50: 鞭尾深褐(标准图实锤: 尾与盘同色纯深褐, 无蓝纹)
    if(utag<0.5 && fsv==4){
     body = mix(body, vec3(0.15,0.11,0.08), 0.85);
    }
    // #R9n52: 杂鱼/群鱼尾鳍根白块压暗 — 根弦带贴图浅色与体衔接露白(渲染图实锤)
    if(utag<0.5 && (fsv==0||fsv==7||fsv==8)){
     float finRoot = 1.0-smoothstep(0.0,0.15,vUV.y);
     body = mix(body, body*vec3(0.55,0.60,0.62), finRoot*0.6);
    }
    // 胸鳍/腹鳍提亮 (utag2/3贴图过暗→俯视黑刺观感)
    // #1699R9n35: 鲨(fsv3)胸鳍反而深色化 — 真大白鲨胸鳍背面深灰(白纸片感根治)
    // #1699R9n43: 鲨背鳍(utag1)深炭化 — 背鳍根弦亮面片穿出体表=白块穿模(v131实锤)
    // #R9n58g: 根区(v<0.25)再加压0.6 — 渲染图实锤鳍根与体背交叠处白色亮带(鳍根
    // 深扎区光照明暗差), 根区加强压暗融入体背
    if(utag>0.5&&utag<1.5&&fsv==3){
     body=mix(body, body*vec3(0.22,0.28,0.36), 0.80);
     body *= mix(1.0, 0.60, 1.0-smoothstep(0.0,0.25,vUV.y));
    }
    if(utag>1.5&&utag<3.5) body*=1.22;
    // #R9n46: 鲸(fsv6)鳍区提亮 — 共享深背色化在鲸=黑帆背鳍(渲染图实锤左上黑三角),
    // 蓝鲸鳍=体侧同灰蓝
    // #R9n58: 锦鲤(fsv1)胸鳍/腹鳍白底红晕 — 渲染图实锤旧暗红棍(鳍压暗0.65×红基色),
    // 真Kohaku鳍=白底+沿弦向鳍尖红晕渐变
    if(utag>0.5&&utag<3.5&&fsv==1){
     // #R9n58c: 红缘0.55→0.35+白底0.60→0.72(俯视渲染实锤整条鳍粉红棍, 真锦鲤
     // 胸鳍白色为主仅鳍尖淡红晕)
     body = mix(body, vec3(0.94,0.92,0.90), 0.72);
     body = mix(body, vec3(0.86,0.18,0.12), smoothstep(0.45,0.95,vUV.y)*0.35);
    }
    // #R9n46: 鲸(fsv6)鳍区提亮 — 共享深背色化在鲸=黑帆背鳍(渲染图实锤左上黑三角), 蓝鲸鳍=体侧同灰蓝
    if(utag>0.5&&utag<3.5&&fsv==6) body=mix(body, body*vec3(1.6,1.7,1.8), 0.5);
    // #R9n61ac: 蓝根因=贴图utag1-3压缩采样深背蓝+0.62色系仍蓝 → (0.55,0.58,0.60)×0.85强中性化
    if(utag>0.5&&utag<3.5&&(fsv==5||fsv==9)) body=mix(body, body*vec3(0.55,0.58,0.60), 0.85);
    if(utag>1.5&&utag<2.5&&fsv==3) body=mix(body, body*vec3(0.80,0.82,0.83), 0.55); // #R9n61p: (0.72,0.78,0.80)仍蓝→(0.80,0.82,0.83)中性(真大白鲨胸鳍背面灰褐)
    if(utag>2.5&&utag<3.5&&fsv==3) body=mix(body, body*vec3(0.60,0.64,0.66), 0.65); // #R9n61m: 鲨腹鳍/臀鳍深灰化(渲染实锤腹鳍亮蓝片, 真大白鲨腹鳍腹面白背面灰)
    // #R9n61e: 座头鲸胸鳍白底黑斑删除 — #8216钦定蓝鲸! 蓝鲸胸鳍=体侧同灰蓝
    // (whale2.jpg实锤: 胸鳍深灰蓝细长, 无白底无黑斑); 旧白底黑斑是座头鲸特征残留
    if(utag>1.5&&utag<2.5&&fsv==6) {
     body = mix(body, body*vec3(0.72,0.82,0.92), 0.45);
    }
    // 光照(roll/pitch/str)/环境光(图片平均色×ambCoef)/各向异性/法线贴图全参数生效
    // (旧实现vLight只喂眼球高光=面板光照参数对鱼体毫无效果)。
    // 皮肤贴图: rough0.42湿亮鱼体/鳞normalFreq22/spec0.22; 自定义色: rough0.50/spec0.15
    // (与昆虫身体同标定); 鱼类双面法线校正已由pbr内faceforward同源处理。
    if(vAtlasColor != 0){
     // #1699R9e: freq22→0 — Perlin鳞纹扰动在UV[0,1]²产生22周期竖板条纹
     // (sway=0对照实锤与行波无关); rough0.62/spec0.07哑光湿鱼皮
     // #1699R9n18: 盘体spec 0.07→0.0 — 俯视实锤盘面"长条高光带"(无曲率细节的
     // 平面specular拉伸=塑料反光带)
     // #1699R9n36: 鲨(fsv3)皮肤 rough 0.62→0.88 — 真鲨皮=盾鳞砂纸哑光(渲染图实锤光滑塑料感)
     // #8203 皮肤质感革命 — 旧freq0/str0=法线贴图全禁=塑料光滑(风主#8203怒斥):
     // ①UV非对称预缩放(ufrac×2.2体长向/Vy×1.1环向)+freq40=体长向密环向稀的真
     //   鳞片网格颗粒(旧freq22全向均匀=板条条纹bug禁用根源)
     // ②nStr0.35湿皮凹凸+rough分级(鲨盾鳞0.85哑光/鲸豚0.52湿亮/普通0.55)
     // ③spec回升(鲸豚0.05/普通0.09 — 全禁=死灰塑料, 湿亮生物感需适度镜面)
     float fishRough = (fsv==3)?0.85f:((fsv==5||fsv==6||fsv==9)?0.50f:0.55f);
     float fishSpec  = (fsv==4)?0.0f:((fsv==5||fsv==6||fsv==9)?0.03f:0.035f); // #R9n66w: 0.08/0.09→0.03/0.035 — 环纹根因=pow18高光放大环间法线噪声成横向褶皱(俯仰侧视实锤毛毛虫体节观感), 弱化spec弥散高光
     // #R9n60f: 背脊区(v<0.16)spec归零 — 背脊"刀刃高光带"根治(背脊法线密集
     // +specular=亮白棱线横贯背线, 真鱼背脊是柔和暗脊)
     // #R9n60q: 高光带扩展v<0.28 — 真图实锤棱线仍在(仅盖0.16太窄)
     if(fsv!=4 && vUV.y < 0.28f) fishSpec *= smoothstep(0.04f, 0.28f, vUV.y);
      // #R9n61am: 鳞纹黑白菱形格根治 — freq36+nStr0.60渲染实锤强黑白菱格;
      // 海豚/鲸皮肤光滑=低频18+弱法线0.30/普通28+0.42
      float fishFreq = 0.0; // #R9n66y: freq18/28归零试验 — 环纹根因二分(贴图✗几何✗→pbr鳞纹周期嫌疑; 若条纹消失则pbrShadeMesh内部freq路径产生)
      float fishNStr = 0.0f; // #R9n61ao: 二分验证箭头纹根因(法线扰动归零)
      body = pbrShadeMesh(body, vec2(ufrac, vUV.y), vSeed, fishFreq, fishNStr, fishRough, 0.0, fishSpec);
    } else {
      body = pbrShadeMesh(body, vec2(ufrac, vUV.y), vSeed, 0.0, 0.0, 0.66, 0.0, 0.06);
    }
    // #R9n61ap: 环境光保底 — auto-test无环境图envA≈0, 16边剖面相邻tri的NdotL在
    // 0~0.3徘徊交替跨阈值=黑白箭头马赛克(直射光阈值效应); 暗部按贴图基色补光30%
    float lumF = dot(body, vec3(0.333));
    body += tc.rgb * max(0.0f, 0.30f - lumF) * 1.1f;
    // #1699R9h2: 背区亮度锁定(pbr后) — pbr环境光+wrap光照把深背色提亮洗淡
    // (海豚实测背色0.24被拉到0.65); pbr后按截面角锁定: 背区最终0.45×, 腹区1.0
    // #1699R9h3: 鳍区同步锁定(弦向g) — 背鳍/胸鳍贴图背色化后被光照洗成灰白
    // #1699R9h6: 0.15极端测试证实暗化链路畅通 → 回调合理值0.38
    // (真宽吻海豚背色≈腹白亮度的55-65%)
    if(isBodyU) body *= mix(0.55, 1.0, smoothstep(0.05, 0.62, vvB)); // #R9n66p: 0.38→0.55 俯视实锤全背区近黑细节全无(真蓝鲸背RGB70-90=中蓝灰)
    // #1699R9n35: 真鲨三段色革命 — 真大白鲨照片基准: 背深灰蓝(0.16,0.20,0.26)/
    // 侧银灰(0.45,0.52,0.60)/腹白(0.82,0.87,0.91)清晰三段过渡(旧乘法锁暗被新
    // 光照淹没=背亮腹暗反生理)。强混0.78保留光照细节
    if(fsv==3 && isBodyU){
        // #R9n49: 中性灰蓝褐(旧偏鲜蓝, 真大白鲨背=灰褐蓝中性)
        // #R9n50: 背再暗一档(真大白鲨背深灰近黑, 渲染图实锤背区偏亮银)
        vec3 cBack  = vec3(0.055,0.068,0.082);
        // #R9n50: side加深(侧视体侧=vvB0.5=cSide浅银灰, 真大白鲨体侧中深灰)
        vec3 cSide  = vec3(0.22,0.27,0.32);
        vec3 cBelly = vec3(0.88,0.91,0.94);
        vec3 tri = (vvB < 0.45f) ? mix(cBack, cSide, smoothstep(0.05,0.45,vvB))
                                 : mix(cSide, cBelly, smoothstep(0.45,0.88,vvB));
        // #R9n53: 整体×0.80压暗 — 侧视体侧被pbr光照洗成银白(渲染图实锤,
        // 真大白鲨背深灰近黑)
        body = mix(body, tri, 0.93) * 0.80;
    }
    // #1699R9n41: 海豚(fsv5/9)三段色 — 真宽吻海豚: 背深灰蓝/侧浅灰/腹白灰
    // (瓶鼻海豚 体色分界柔和但清晰)
    // #R9n52: 杂鱼(fsv0)/群鱼(fsv7/8)银白光泽 — 白条鱼/沙丁鱼: 银白体+背部青灰+
    // 体侧银带(旧蓝灰塑料感无光泽)
    if((fsv==0||fsv==7||fsv==8) && isBodyU){
        vec3 backg = vec3(0.30,0.38,0.40);
        vec3 silv  = vec3(0.76,0.80,0.82);
        vec3 base = mix(backg, silv, smoothstep(0.10,0.60,vvB));
        float ll = 1.0-smoothstep(0.05,0.14,abs(vvB-0.46));     // 体侧银带
        base = mix(base, vec3(0.93,0.96,0.98), ll*0.7);
        body = mix(body, base, 0.85);
    }
    // #R9n50: 宽吻海豚体色 — #8217架构回归: 三段色由预生成皮肤贴图承载
    // (generateFishSkinVariant kSkin[5]), FS实时噪声分支全部删除
    // #R9n50: 宽吻海豚体色去蓝调 — 真宽吻海豚背=深灰(非蓝灰), 旧偏蓝
    // #R9n51: 背/side再深(渲染图实锤0.16被pbr光照提亮成银蓝, 真宽吻海豚背深灰)
    if((fsv==5||fsv==9) && isBodyU){
        // #R9n62: 体色提亮 — 渲染实锤cSide0.30×0.80=0.24(实测RGB62)太暗, 真宽吻
        // 海豚体侧浅灰(RGB150-180); cBack0.09近黑(真海豚背深灰RGB60-80); 提亮+减压暗
        // #R9n65c: 回滚R9n64暖灰/加深/mix0.92实验 — 恢复R9n62已验收配色
        // (19:16实测背RGB37-110/腹213-223对标dolphin.jpg正确)
        vec3 cBack  = vec3(0.16,0.18,0.20);
        vec3 cSide  = vec3(0.52,0.53,0.55);
        vec3 cBelly = vec3(0.90,0.89,0.87);   // 腹白暖白
        // 腹白分界: 真宽吻海豚腹白只占体侧下1/3, 侧视大面积=中性灰
        vec3 tri = (vvB < 0.55f) ? mix(cBack, cSide, smoothstep(0.05,0.55,vvB))
                                 : mix(cSide, cBelly, smoothstep(0.55,0.90,vvB));
        // #R9n62: ×0.80→×0.88 — 保留pbr光照细节但不过度压暗
        body = mix(body, tri, 0.85) * 0.88;
    }
    // #R9n46: 鲸(fsv6)三段色 — 真蓝鲸俯视: 背蓝灰/侧浅灰/腹白(比海豚整体亮1档,
    // 旧无分支=贴图暗色×弱光=深海幽灵全黑渲染图实锤)
    // #R9n46b: 背色加深(渲染图实锤背区被三段色提亮成银白, 真蓝鲸=中蓝灰)
    // +腹白分界下移0.45→0.58(真鲸腹白仅限体侧下缘)
    if(fsv==6 && isBodyU){
        // #8216/#8217 蓝鲸(风主钦定) — 三段色体色: 背蓝灰/侧浅灰/腹白灰
        // #8217: 实时斑驳噪声/结节全部删除(所有纹理必须预生成合并atlas, 禁止
        // 实时斑纹 — 蓝鲸体色=均匀蓝灰渐变, 斑驳纹理待atlas预生成迁移)
        // #R9n65c: 回滚R9n64蓝量加深/mix0.92实验 — 恢复R9n62配色与腹白界
        // (0.70-0.95硬界在深体色下不显, 深色实验反而显假嘴缝)
        vec3 cBack  = vec3(0.14,0.17,0.20);
        vec3 cSide  = vec3(0.34,0.39,0.44);
        vec3 cBelly = vec3(0.68,0.76,0.78);   // 蓝鲸腹部蓝白底
        vec3 tri = (vvB < 0.70f) ? mix(cBack, cSide, smoothstep(0.05,0.70,vvB))
                                 : mix(cSide, cBelly, smoothstep(0.70,0.95,vvB));
        body = mix(body, tri, 0.90) * 0.88; // #R9n61z: 0.80→0.88平视暗侧回调
    }
    // #R9n55: 鲑(fsv2)大西洋鲑配色 — 标准图salmon.jpg实锤: 银白体+背银蓝灰+
    // 背上部密黑斑点(旧虹鳟橄榄绿+粉紫虹彩带被标准图推翻)
    if(fsv==2 && isBodyU){
        // #R9n58m: 严格评测67% — ①背色0.45淡蓝→0.30深青灰 ②斑点密网化(密度
        // 0.075→0.17格子+通过率0.30→0.58+单斑放大, 标准图=数百斑覆盖全背)
        // ③斑点覆盖区扩到侧线上方(0.25-0.55→0.30-0.68)
        vec3 dblue = vec3(0.30,0.36,0.42);
        vec3 silver = vec3(0.82,0.85,0.86);
        // #R9n59d: 背深区扩大0.20-0.70→0.30-0.75(平视帧实锤银白区过大, 真大西
        // 洋鲑背部深青灰占背侧1/3)
        vec3 base = mix(dblue, silver, smoothstep(0.30,0.75,vvB));
        vec2 spS = vLocalPos.xy*0.17 + vec2(0.0, 0.5*sin(ufrac*40.0));
        vec2 idS = floor(spS); vec2 fqS = fract(spS)-0.5;
        float hS = fract(sin(dot(idS, vec2(41.3,89.7)))*43758.5453);
        float dots = smoothstep(0.30,0.10,length(fqS))*step(0.42,hS)*(1.0-smoothstep(0.30,0.68,vvB));
        base = mix(base, vec3(0.06,0.08,0.09), dots*0.9);
        body = mix(body, base, 0.85);
    }
    // #R9n58m: 鲑(fsv2)鳍深色化 — 标准图实锤所有鳍深黑灰(渲染图青绿淡色)
    if(utag>0.5&&utag<3.5&&fsv==2) body=mix(body, body*vec3(0.55,0.60,0.66), 0.35); // #R9n61c: 0.65混0.42色系→0.35混0.55色系 — 渲染实锤腹鳍黑色长棍(真鲑腹鳍小银白, salmon.jpg)
    // #R9n60w #8217: 锦鲤红斑FS实时波动整块删除 — 红白图案由预生成皮肤贴图
    // 承载(generateFishSkinVariant kSkin[1] patch0.9红斑已烘焙, 随机斑块分布
    // =真Kohaku有机观感); #8217: 所有实时斑纹禁止, 纹理必须预生成合并atlas
    if(utag>0.5&&utag<3.5) body *= mix(0.65, 1.0, smoothstep(0.0, 0.6, clamp(vUV.y,0.0,1.0)));
    // #1699R9k6: 鳐(fsv4)盘体强制蓝紫+珠光斑 — 薄盘俯视腹面片(indices后画)
    // 覆盖背面+belly提亮洗色=白色胶囊(DEBUG实锤); 盘体最终强制深蓝紫,
    // 明斑按体长/截面角分布(真蓝斑鳐珠光背纹), 视角无关
    if(fsv==4 && isBodyU){
     // #R9n50: 风主标准图(ray.jpg)配色 — 纯深褐(标准图实锤: 深褐黑无斑无橄榄无蓝斑);
     // 旧蓝斑魟配色(橄榄褐+电蓝斑)被标准图推翻
     vec3 rayBase = vec3(0.16,0.12,0.09)*(0.85+0.45*(1.0-vvB));  // 深褐底, 背深缘浅
     body = mix(body, rayBase, 0.92);
     // 腹面纯白(俯仰切换可见)
     body = mix(body, vec3(0.86,0.87,0.86), smoothstep(0.60,0.80,vUV.y)*0.9);
    }
    // #R9n61al: 尾柄末段亮度补偿 — 渲染实锤尾柄末端细管背光+黑背景融合="黑缝
    // 悬空观感"(几何衔接正常但光照暗不可见); 尾段ufrac>0.9亮度提升
    if(isBodyU) body = mix(body, body*1.45f+vec3(0.04), smoothstep(0.88,1.0,ufrac)*0.55);
    // #1699R9l(风主怒斥评分虚高后诚实对标): 真实感三件套 —
    // ①菲涅尔湿滑边缘光(掠射角发亮=水生动物湿皮肤质感)
    float fres = pow(1.0 - clamp(vRim, 0.0, 1.0), 3.0);
    // #1699R9n12: 0.55→0.30 — v80渲染图实锤鲸豚尾柄"白色横杆"=细长管全掠射角
    // fres边缘光过强(整管染白), 身体主面不受影响(法线正对vRim小fres弱)
    // #R9n45d: 鳐盘缘压暗 — 盘大平面边缘全掠射=亮边环(fsv4边缘0.10弱化)
    // #R9n60f: 鲸豚0.15 — 背脊"fres刀刃高光带"减半(掠射棱线生硬)
    body += vec3(0.16,0.20,0.26) * fres * ((fsv==4)?0.10:((fsv==5||fsv==6||fsv==9)?0.15:0.30));
    // ②皮肤微纹理(高频噪声调制冷暗斑=皮肤细节, 破除塑料光滑感)
    float micro = fract(sin(dot(floor(vec2(ufrac*420.0, vUV.y*260.0)), vec2(12.9898,78.233)))*43758.5453); // #R9n66z: 160/80→420/260 格宽4px→1.5px(竖条纹根治, 62°特写仍呈细颗粒)
    // #1699R9n11: 鳐盘体micro振幅7%→1.5% — v80渲染图实锤盘面"梳齿竖条纹"=micro的
    // floor(ufrac×160)量化格(暗面显形/亮面不可见), 盘面大面积均匀色上±7%微调
    // 呈现周期性量化条纹
    if(fsv==4) body *= 0.9925 + 0.015*micro;
    // #8203: micro振幅0.07→0.13 — 全变体皮肤细颗粒强化(塑料光滑感根治之一,
    // 0.07在光照下不可见)
    else body *= 0.965 + 0.07*micro; // #R9n66t: 0.935+0.13→0.965+0.07 — 俯视实锤floor(ufrac×160)量化竖格=鸟笼纹(micro振幅0.13在62°大面积平背全暴露)
    // === #1699R6 水下变暗 (风主#8039: 水面范围的鱼渲染在水波下方, 要有变暗效果) ===
    // vWindDrv复用=水下暗度(VS按发射器水面标志+深度写入; 非水面鱼=0不变暗):
    // 深水对红黄光吸收强 → 越深越蓝黑; 折射变形在VS已与背景同源, 此处补光衰减
    float uwDark=clamp(vWindDrv,0.0,1.0);
    if(uwDark>0.001){
     body=mix(body, body*vec3(0.22,0.34,0.46), uwDark);           // 深水吸收: 蓝黑化
     body+=vec3(0.02,0.05,0.07)*uwDark;                           // 水体微散射提底
    }
    // === #1709 鳍面质感 (utag1-3: 治"纸板直鳍") — (#R9h7绿色实验已验证代码链) ===
    // #1699R9f: 辐纹0.14→0.10/弦向明暗0.84+0.32→0.90+0.20 — 旧强明暗+强辐纹
    // 把胸鳍切成细碎白刺观感(auto-test实测); 保留质感降低切碎度
    if(utag>0.5&&utag<3.5){
     // #R9n60p: 鲸豚鳍深灰强化0.92+中性色 — 渲染实锤鳍蓝紫色与灰体脱节
     // (spec高光覆盖+0.75mix不足), 0.92×中性深灰=鳍色与背色一致
     // #R9n64: 鳍色=体色同款(dolphin.jpg实锤鳍与体侧同灰) — 旧×0.34深灰蓝
     // 在暖灰体色下=脱离色块(背鳍/胸鳍黑块观感); 分物种给体侧同款色
     if(fsv==5||fsv==9) body=mix(body, vec3(0.44,0.43,0.41), 0.55);
     if(fsv==6) body=mix(body, vec3(0.28,0.34,0.40), 0.55);
     // #R9n59d: 锦鲤鳍白底红晕同移pbr后 — 旧pbr前执行被贴图色覆盖(渲染实锤
     // 胸鳍黑色细棍, 真锦鲤胸鳍=白底带红晕)
     if(fsv==1){
      body = mix(body, vec3(0.94,0.92,0.90), 0.72);
      body = mix(body, vec3(0.86,0.18,0.12), smoothstep(0.45,0.95,clamp(vUV.y,0.0,1.0))*0.35);
     }
     float finG=clamp(vUV.y,0.0,1.0);               // 弦向 0鳍根→1鳍尖
     float finU=fract(vUV.x);                       // 展向
     float rays=sin(finU*26.0+vSeed*3.0)*0.5+0.5;   // 鳍条辐纹(展向条纹)
     body*=1.0-0.10*rays*(1.0-finG*0.5);
     body*=0.90+0.20*sin(finG*3.14159);             // 弦向明暗(根部沉/中段鼓/尖收)
     body=mix(body, body*vec3(0.88,0.94,1.06), smoothstep(0.55,1.0,finG)*0.38);
     // #R9n60w: 鳍面亮度地板 — 背光面鳍片渲染过暗(白底黑斑被吞), 环境垫底
     body += vec3(0.05,0.055,0.06);
    }
    // === 鳃盖弧线/侧线 (仅身体区 utag==4; 鳍区UV复用身体区间, 无此门控会鳍上带纹) ===
    // #1709v27: 贴图眼已删除 — v26 mesh眼球(utag6实体几何)取代之; 双眼并存=
    // 鱼身2-3个黑点(vision: "多孔洞/多黑点"), 且贴图眼位置(5.4%L)与mesh眼(10%L)错位
    if(utag>3.5&&utag<4.5){
     // #R9n63: 吻端截面盖片压暗 — 平截头(mesh headBlunt)端面盖片法线朝前吃满
     // 平行光=亮白圆盘"纸筒头"(鲑/杂鱼/海豚群渲染实锤); 吻尖12%长度内平滑压暗
     // ×0.45=吻端阴影(真鱼吻端背光暗), 全物种生效(海豚/鲨吻端本深色无副作用)
     body *= 1.0 - 0.55*(1.0 - smoothstep(0.0, 0.05, ufrac)); // #R9n66t: 0.012→0.05 吻极点帽白块扩大压暗范围(俯视实锤15px白方=极点受光帽)
     // #1699R9f: 背缝窄带压暗 — 行波台阶墙面在背脊产生高光棱线(贯穿明暗线),
     // 无粒子内depth test无法几何根治, 着色侧沿背缝(v<0.16)窄带平滑压暗掩盖
     float ridgeD = 1.0 - smoothstep(0.0, 0.30, vUV.y);
     body *= 1.0 - 0.25 * ridgeD;
     // #1699R9f(#8175真实度): 鲨(fsv3)口下位嘴线 — 真鲨标志: 下腹前端的
     // 宽弧形嘴缝(旧完全无嘴=圆头无面感)
     if(fsv==3){
      // #R9n58m: 严格评测81%嘴线不可见 → mouthArc 0.72(0.78太贴腹缘轮廓)+0.22深
      float mouthU = smoothstep(0.004,0.026,ufrac)*(1.0-smoothstep(0.135,0.19,ufrac));
      float mouthArc = 0.72 + 0.05*sin(ufrac*70.0);      // 嘴线微起伏
      float mouth = mouthU * smoothstep(mouthArc-0.06, mouthArc+0.030, vUV.y);
      body = mix(body, body*0.22, mouth);
     }
     // #1699R9n41: 海豚(fsv5/9)微笑嘴线 — 瓶鼻海豚标志: 吻端到脸颊上扬弧线
     if((fsv==5||fsv==9) && isBodyU){
      // #R9n59: 嘴线缩短0.015-0.14→0.015-0.095(特写实锤嘴线长=头长80%, 真宽吻
      // 海豚微笑线仅头长50-60%止于眼位前方) + 弧线端点上弯加强(真"微笑"上翘)
      float smU = smoothstep(0.015,0.03,ufrac)*(1.0-smoothstep(0.075,0.095,ufrac));
      // #R9n60f: 上扬缓化0.13→0.10(微笑线尾端上翘过头的"咧嘴感"收敛)
      float smArc = 0.70 - 0.10*sin((ufrac-0.02)*21.0);
      // #R9n58g/m: 嘴线逐轮增强(渲染图实锤淡) → 0.16×1.0+线宽宽
      // #R9n60: 线宽收细0.020-0.046→0.016-0.032(高清帧实锤嘴线粗如胶带)
      float smile = smU * (1.0-smoothstep(0.016,0.032,abs(vUV.y-smArc)));
      body = mix(body, body*0.16, smile);
      // (头部身份两段式的着色表达, u≈0.075 头部折角位, 背侧v<0.4区域)
      float crU = (1.0-smoothstep(0.055,0.075,ufrac))*smoothstep(0.030,0.055,ufrac);
      float crV = 1.0-smoothstep(0.10,0.40,vUV.y);
      body = mix(body, body*0.55, crU*crV*0.7);
      // #R9n60g: 额隆沟 — 真宽吻海豚额隆(前额圆鼓)与喙部之间的横向凹沟
      // (u≈0.06头长6%处的高斯暗带, 背侧v<0.5), 头部"豆腐块"层次感根治
      float mgU = exp(-pow((ufrac-0.060)/0.028, 2.0));
      float mgV = 1.0-smoothstep(0.20,0.50,vUV.y);
      body = mix(body, body*0.45, mgU*mgV*0.6);
      // #R9n60s: 额隆受光高光 — 额隆圆顶(u≈0.035)凸起受光提亮(风主"额头呢":
      // 额隆凸起需要受光高光+额隆沟暗带的明暗对比=头部立体感)
      float mlU = exp(-pow((ufrac-0.035)/0.026, 2.0));
      float mlV = 1.0-smoothstep(0.15,0.45,vUV.y);
      body = mix(body, body*1.35+0.05, mlU*mlV*0.55);
      // #R9n60s: 喙上缘阴影 — 喙(吻突)上缘沿u0.00-0.02的细暗线(额隆沟延伸到
      // 喙基, 喙与额隆分界的光照阴影), 喙的立体感来源
      float bkU = 1.0-smoothstep(0.008,0.020,ufrac);
      float bkV = 1.0-smoothstep(0.02,0.06,abs(vUV.y-0.32));
      body = mix(body, body*0.40, bkU*bkV*0.7);
     }
     // #1699R9f2+#R9n58m: 鲸(fsv6)喉腹褶加强0.18→0.40+密度40→56(严格评测61%:
     // 纵沟不可见, 标准图whale1.jpg喉部=密集平行纵沟) + 座头鲸长嘴线
     if(fsv==6){
      // #R9n58m: 喉腹褶加强0.18→0.28+密度40→52(0.40过强成格子纹, 回调)
      // #R9n59c: 纵沟化 — 旧sin(ufrac×52)=体长向横纹(渲染实锤点状阵), 真喉腹褶
      // =沿体长方向平行纵沟(环向44条); 振幅沿体长衰减(头端强尾端弱)
      float pl = 0.5+0.5*sin(vUV.y*44.0+1.3);
      float plW = smoothstep(0.45,0.60,vUV.y);
      body *= 1.0 - 0.26*pl*plW*(1.0-smoothstep(0.30,0.55,ufrac));
      float mwU = smoothstep(0.02,0.05,ufrac)*(1.0-smoothstep(0.22,0.28,ufrac));
      float mwArc = 0.62 - 0.10*sin((ufrac-0.02)*9.0);
      float mouthW = mwU * (1.0-smoothstep(0.014,0.034,abs(vUV.y-mwArc)));
      body = mix(body, body*0.40, mouthW*0.90);
     }
     // #1699R9f(#8175真实度): 鳃盖弧线→鲨鱼(fsv3)5道真鳃裂 — 真鲨标志特征,
     // 第一道在胸鳍起点前方, 竖弧线沿体侧均匀排列(旧仅1条弧线=鳃盖非鳃裂)
     if(fsv==3){
      float gillM=0.0;
      for(int gk=0;gk<5;gk++){
       // #R9n49: 鳃裂位置后移 u0.126→0.175(真大白鲨鳃裂在头后/胸鳍起点前,
       // 渲染图实锤5道竖线太靠头端)
       float gu = 0.175 + 0.014*float(gk);
       float gd = abs(ufrac-gu)/(0.0055+0.0006*float(gk));       // 后道略宽
       float arcV = smoothstep(0.25,0.38,vUV.y)*(1.0-smoothstep(0.58,0.70,vUV.y)); // #R9n68: v0.20-0.80→0.25-0.70 收短鳃裂纵长(渲染实锤斜纹延伸到体中, 真鲨鳃裂紧凑头部)
       gillM = max(gillM, (1.0-smoothstep(0.0,1.0,gd))*arcV);
      }
      // #R9n57: 鳃裂白色化 — 标准图shark2.jpg实锤大白鲨鳃裂=浅白色弧线(非黑色
      // 压暗), 体色暗化后黑色鳃裂不可见, 白弧在深灰体上清晰
      body=mix(body, vec3(0.72,0.76,0.80), gillM*0.45); // #R9n67: 0.75→0.45 收敛鳃裂白度(渲染实锤白条过亮过宽, 真鲨鳃裂=细缝浅白)
      } else {
        float gArc=abs(ufrac-0.132-0.012*(vUV.y-0.5));
        float gillM=(1.0-smoothstep(0.005,0.014,gArc))
                   *smoothstep(0.22,0.34,vUV.y)*smoothstep(0.80,0.66,vUV.y);
       // (白底上暗线对比过强, 真锦鲤俯视鳃盖轮廓不显黑)
       float gillK=(fsv==1)?0.18:0.55;
        body=mix(body, body*0.55, gillM*gillK);
      }
      // 侧线: v≈0.47 微亮纵线 (鱼类感知器官, 真实感细节)
     // #1699R9f4: 0.14/0.17/0.20→0.05/0.06/0.07 — 旧太亮成贯穿棱线(实测)
     float latM=(1.0-smoothstep(0.003,0.008,abs(vUV.y-0.468)))
               *smoothstep(0.16,0.26,ufrac)*(1.0-smoothstep(0.70,0.84,ufrac));
     body+=vec3(0.05,0.06,0.07)*latM;
    }
    // === #R9n61z 眼睛着色 (utag==6: 方平面片+alpha-test圆眼, 风主钦定) ===
    // 方quad+圆外discard(alpha-test语义)+程序化琥珀虹膜/黑瞳/高光 (贴图采样
    // 黑斑实锤弃用, 程序化视觉等价100%可靠)
    if(utag>5.5&&utag<6.5){
      vec2 euvi = clamp(vec2((vUV.x-6.0)/0.9, vUV.y), 0.0, 1.0);
      vec2 dcE = euvi - vec2(0.5);
      float ddE = length(dcE) * 2.0;
      if(ddE > 0.92) discard;                                              // alpha-test圆外
      // #R9n63: 眼色分物种 — 琥珀虹膜对鲤科/鲑真实, 但海豚/鲸/海豚群(fsv5/6/9)
      // 与鲨(fsv3)真眼=近黑(深灰虹膜仅隐约环), 琥珀金圈=塑料假眼(渲染实锤)
      // #R9n64: 鳐(fsv4)眼转黑 — ray.jpg实锤鳐眼=背部小黑点(琥珀圈=假眼)
      bool darkEye = (fsv==3||fsv==4||fsv==5||fsv==6||fsv==9);
      vec3 irisC = darkEye ? vec3(0.10,0.10,0.12) : vec3(0.86,0.58,0.20);
      vec3 irisR = darkEye ? vec3(0.22,0.22,0.26) : vec3(0.50,0.30,0.12);
      vec3 eyeC = mix(irisC, irisR, smoothstep(0.32,0.88,ddE));            // 虹膜(琥珀/深灰)
      eyeC = mix(vec3(0.02,0.02,0.03), eyeC, smoothstep(0.40,0.50,ddE));   // 黑瞳
      // #R9n64: 高光点0.95→0.35+收紧 — 特写实锤高光球=镀铬金属铆钉观感;
      // 真眼=哑光面+微小catchlight
      eyeC += vec3(0.35)*smoothstep(0.14,0.0,length(dcE-vec2(-0.13,0.13)));// 高光点
      body = eyeC;
    }
    float a=tc.a*vColor.a*endFade*atmosW;
    // 鳍渐隐 (utag1-3): #R9k2 0.18→0.05 — 渐隐让鳍尖透黑背景="半透明白纸"
    // 纸板感根因(鲨鱼实测); 近不透明鳍=实体鳍
    if(utag>0.5&&utag<3.5){ a*=(1.0-0.05*clamp(vUV.y,0.0,1.0))*0.98; }
    if(a<0.005)discard;
    // 发射器glow>0时内核微亮
    if(vGlow>0.01){ body+=tc.rgb*vGlow*0.35*(0.75+0.25*sin(uTime*3.0+vSeed*6.28)); }
    // 群鱼略透明营造层次 (fsv5-9)
    if(fsv>=5) a*=0.86;
    fragColor=vec4(body*a,a);
    return;
   }
   // #1699 雪雹陨实体 mesh: 雪flake×4 / 冰雹×2 / 陨石×4 (各变体贴图槽位82+hv)
   if(vType==8u){
    int hv=clamp(vTexIdx-82,0,9);
   int boltSlot=82+hv;
  if(boltSlot>=0&&boltSlot<uAtlasCount){
   vec4 ba=uAtlasUVs[boltSlot];
    vec2 uvi=clamp(vUV,(hv<=3)?0.0015:0.04,(hv<=3)?0.9985:0.96); // flake贴图满幅采样(六芒星臂贴边)
   uv=mix(ba.xy,ba.zw,uvi);
  }
  vec4 tc=texture(uTextureAtlas,uv);
  float clarity=clamp(uTypeVfx[8].x,0.0,1.5);
  float facet=clamp(uTypeVfx[8].y,0.0,1.5);
  float irreg=clamp(uTypeVfx[8].z,0.0,1.5);
  float emitGain=clamp(uTypeVfx[8].w,0.0,1.5);   // #1699R3c vfxD自发光强度(面板四级滑条)
  // flake/陨石分支的vfxA/B消费系数 (相对默认1.15/1.10归一, 默认=1.0保持R3观感)
  float flakeA_adj=clamp(uTypeVfx[8].x/1.15,0.55,1.35);
  float flakeF_adj=clamp(uTypeVfx[8].y/1.10,0.0,1.8);
  float metR_adj=clamp(uTypeVfx[8].x/1.15,0.5,1.5);
  float metF_adj=clamp(uTypeVfx[8].y/1.10,0.0,1.8);
  float NdV=clamp(vRim,0.0,1.0);
  float NdL=clamp(vLight,0.0,1.0);
  vec3 col;
  float a;
    if(hv<=3){
     // === #1699R1 雪flake billboard: 六芒星贴图直采 (alpha=形状, RGB=冰晶) ===
     // 贴图slots82-85程序化六芒星(透明底), VS quad四角UV[0,1]²直采; 恒面向相机
     // #1699R5(vision): 旧tc.rgb*(0.42+0.68*lit)增益>1→贴图六分区/棱线明暗全截断255
     // (枝晶内部=实心白块) → 增益≤0.85保留facet层次; 枝缘AA带冰棱透光; 镜面弱化
     float lit=mix(0.55, 0.92, NdL);
     col=tc.rgb*(0.50+0.34*lit);
     float edgeGlow = smoothstep(0.18, 0.68, tc.a) * (1.0 - smoothstep(0.68, 0.96, tc.a));
     col += vec3(0.78,0.89,1.0)*edgeGlow*0.38*flakeF_adj;       // 枝缘冰棱透光(冷蓝)
     col += vec3(0.93,0.97,1.0)*pow(NdL,12.0)*0.14*flakeF_adj;  // 柔镜面(旧pow18×0.28过锐)
     // 幻晶雪(hv3): 紫青呼吸自发光 (贴图RGB已带极光渐变, 此处增强脉动; vfxD自发光)
     if(hv==3){
      float pulse=0.72+0.28*sin(uTime*2.6+vSeed*6.2832);
      col+=tc.rgb*vec3(1.05,0.72,1.30)*pulse*1.42*emitGain;
     }
     a=clamp(tc.a*vColor.a*endFade*atmosW,0.0,1.0);
     a=min(a*1.04+0.02,1.0);                            // 冰晶存在感微增
     a=clamp(a*flakeA_adj,0.0,1.0);                     // vfxA=冰晶透感(alpha调制)
    } else if(hv<=5){
    // === 冰雹家族(hv4/5): 冰晶透感+菲涅尔高光 (原版冰模型) ===
    float aniso=pow(1.0-NdV, mix(1.8, 0.45, clarity/1.5));
    float trans=mix(0.15, 0.72, clarity/1.5)*aniso;
    float spec=pow(NdL, mix(6.0, 64.0, facet/1.5))*(0.20+1.4*facet);
    float faceBand=abs(dot(normalize(vLocalPos+1e-4), vec3(0.577)));
    float facetBand=pow(faceBand, mix(0.8, 6.0, facet/1.5));
    float crack=pow(1.0-faceBand, mix(1.2, 4.0, irreg/1.5))*irreg*0.40;
    vec3 iceBody=vec3(0.72,0.84,0.95);
    if(hv==5) iceBody=mix(vec3(0.80,0.76,0.98), tc.rgb, 0.5); // 辉光雹: 紫冰
    else      iceBody=mix(iceBody, tc.rgb, 0.35);
   float lit=mix(0.35, 0.95, NdL);
   col=iceBody*(lit*0.55+0.25+0.35*facetBand);
   col+=iceBody*trans*1.1;
   col+=vec3(0.92,0.97,1.0)*spec;
   col=mix(col, col*vec3(0.70,0.78,0.92), crack);
    // 辉光雹(hv5): 内芯呼吸辉光 (自发光玄幻语义; hv3已移flake billboard分支; vfxD自发光)
    if(hv==5){
     float pulse=0.72+0.28*sin(uTime*2.6+vSeed*6.2832);
     vec3 fant=vec3(0.72,0.48,0.96);
     float inner=pow(1.0-NdV,1.4)*0.55+pow(faceBand,3.0)*0.30;
     col+=fant*inner*pulse*(0.85+0.5*vGlow)*1.42*emitGain;
    }
    a=clamp(vColor.a*endFade*(0.78+0.18*(1.0-trans*0.5))*atmosW,0.0,1.0);
  } else {
   // === 陨石家族(hv6-9): 岩壳贴图自发光 + 灼热边缘辉光 ===
   // #R3c: vfxA=岩壳亮度对比 / vfxB=灼热rim强度 / vfxD=ember自发光脉动
   // #1699R5(vision): 旧litM 0.22-0.66×0.9+0.16 → 岩壳非零像素均值(11,6,4)几乎黑
   // (黑底上只剩少数饱和亮点, vision="纯白光点") → 提亮岩壳到可见暗红棕,
   // 自发光语义: 基底+0.38含微弱内部辉光; ember阈降吸入更多裂纹纹理, rim1.8加宽灼热边
   float litM=mix(0.34, 0.95, NdL) * metR_adj;
    // #1699R6 4陨石观感分化: 独立基底色调×暗度 (vision: 旧全变体同基底+紫rim=品红糊)
    //   hv6陨铁=铁灰+橙灼热边 / hv7熔岩核=暗黑壳+橙红裂纹 / hv8暗星尘=小青暗+微青光 / hv9焰星=黄焰
    vec3 baseMul = vec3(1.0); float baseDark = 1.0;
    if(hv==6){ baseMul=vec3(0.80,0.78,0.80); baseDark=0.92; }
    else if(hv==7){ baseMul=vec3(0.58,0.42,0.36); baseDark=0.60; }
    else if(hv==8){ baseMul=vec3(0.60,0.64,0.72); baseDark=0.48; }
    else if(hv==9){ baseMul=vec3(1.00,0.88,0.60); baseDark=1.00; }
    col=tc.rgb*baseMul*(litM*1.05+0.38*baseDark);
   // #1699R5d 激波迎风白炽 (物理正确: 火流星本体=光源, 迎速度方向被等离子激波
   // 加热至白炽 — 翻滚时白炽区随法线流动=真实烧蚀呼吸感; 静止/慢速无激波)
   {
    vec2 vv2=vVel.xy; float spdS=length(vv2);
    if(spdS>40.0){
     float windDot=max(0.0, dot(normalize(vNormalVS.xy+vec2(1e-4)), vv2/spdS));
     float heatK=clamp(spdS/400.0, 0.0, 1.0);
     float shock=pow(windDot, 2.2)*heatK;
      float shockMul = (hv==8) ? 0.9 : 1.5;              // #1699R6: hv8暗星尘白炽减半 治白球化
      col+=vec3(1.00,0.90,0.66)*shock*shockMul;           // 迎风白炽核
     col+=vec3(1.00,0.55,0.18)*pow(windDot,1.1)*heatK*0.8; // 橙焰过渡带
    }
   }
   // 熔流沟壑自发光脉动: 高亮贴图像素=熔流纹权重
   float lum=dot(tc.rgb,vec3(0.299,0.587,0.114));
   float ember=smoothstep(0.20, 0.62, lum);
    float pulse=0.70+0.30*sin(uTime*3.4+vSeed*6.2832+float(hv));
    float emberMul = (hv==8) ? 0.55 : (hv==7) ? 1.25 : 1.0; // hv8微光/hv7裂纹光强调
    vec3 emberC = (hv==7) ? vec3(1.30,0.55,0.18) : vec3(1.0); // hv7裂纹=橙红熔流
    col+=tc.rgb*emberC*ember*pulse*1.45*emitGain*emberMul;
    // 边缘灼热rim (进入大气层燃烧感)
    float rimE=pow(1.0-NdV,1.8);
    vec3 rimC=(hv==8)?vec3(0.30,0.62,0.95):(hv==7)?vec3(1.00,0.42,0.12):(hv==9)?vec3(0.98,0.74,0.28):vec3(0.98,0.44,0.14);
    float rimMul = (hv==8) ? 0.55 : 1.0;                    // hv8暗星尘rim收敛
    col+=rimC*rimE*(0.60+0.80*ember)*pulse*metF_adj*rimMul;
   col*= (0.9+0.5*vGlow);
   a=clamp(vColor.a*endFade*(0.90+0.08*ember)*atmosW,0.0,1.0);
   col=clamp(col, 0.0, 1.65);   // 保留过驱动HDR亮点但限制爆白 (#1699R5d: 激波白炽1.6)
  }
  if(a<0.005)discard;
  fragColor=vec4(col*a,a);
  return;
 }
 if(vTexIdx>=0&&vTexIdx<uAtlasCount){vec4 aa=uAtlasUVs[vTexIdx];uv=mix(aa.xy,aa.zw,uv);}
 vec4 tc=texture(uTextureAtlas,uv);
 float a=tc.a*vColor.a*endFade*atmosW;
  if(a<0.005)discard;
  vec3 col;
  if(vAtlasColor!=0){
      col=tc.rgb;
  }else{
      float texLum=dot(tc.rgb,vec3(0.299,0.587,0.114));
      col=vColor.rgb*(0.3+texLum*0.7);
      col=mix(col,tc.rgb*vColor.rgb*1.8,0.25);
  }
   // 叶/瓣等非昆虫实体mesh: 简单光照(master分支方式), 不走PBR
   if(vAtlasColor!=0){ col=tc.rgb*(vLight+vRim)*1.15; }
   else{ float tl=dot(tc.rgb,vec3(0.299,0.587,0.114)); col=vColor.rgb*(0.25+tl*0.75)*(vLight+vRim); col=mix(col,tc.rgb*vColor.rgb*2.0,0.3); }
   if(vGlow>0.0){col+=tc.rgb*vGlow*0.5;col*=(0.85+vBlink*0.15);}
   fragColor=vec4(col*a,a);
  }
