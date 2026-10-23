// ============================================================================
// fs_insect.hlsl — 昆虫(type16)+飞鸟(type5) wing/body 着色分支
// 从 fs_particle_mesh.hlsl mainBody 拆出 (#10646 类型模块化)。
// 飞鸟(type5)完全复用凤蝶(isv==1)的 pixel shader (同一套贴图处理 +
// pbrShadeMesh + 发射器光照)。语义: 独立 if 块, 引用外层局部
// endFade/atmosW 等, 文本展开语义等价。
// ============================================================================
    // 昆虫: 翅膀采样贴图, 身体程序化着色
    // 飞鸟(type5)完全复用凤蝶(isv==1)的 pixel shader (同一套贴图处理 + pbrShadeMesh + 发射器光照)
    if(vType==16u || vType==5u){
     float utag = vUV.x;
     int isv = (vType==5u) ? 1 : clamp(vTexIdx - uTexBase(16), 0, 9);  // 槽位查表

     // === 光晕溢出pass: isv>=8 输出halo色 (放大mesh已在VS处理) ===
     if(uHaloPass == 1){
         if(isv >= 8 && utag < 2.25){
             float wingFu = frac(utag);
             // halo色: 跟随昆虫自定义色 (保持饱和度)
             float3 haloC = (length(vColor.rgb) > 0.01) ? vColor.rgb : float3(0.5, 0.3, 0.9);
             // 到mesh边缘的衰减: mesh放大1.4x, 新边缘在UV中心距离dc≈1.4处
             // 光晕从中心向四周柔和扩散到mesh外 (smoothstep上界必须≥放大倍数)
             float dc = length(float2(wingFu - 0.5, vUV.y - 0.5) * 2.0);
             // 宽衰减曲线: 中心亮, 向边缘平滑淡出到mesh外 (覆盖放大后整个范围)
             // 注: 反序edge0>edge1是GLSL/HLSL规范双双未定义行为(实测fxc按公式
             // 展开数学正确, 部分驱动恒0), 统一规范化为升序恒等式: 1-smoothstep(b,a,x)
             float haloF = exp(-dc * dc * 0.5) * (1.0 - smoothstep(0.05, 1.6, dc));
             // 时间呼吸
             haloF *= (0.75 + 0.25 * sin(uTime * 2.0 + vSeed * 0.3));
             // 光晕亮度受vGlow控制
             float gs = clamp(vGlow, 0.0, 1.5);
             float3 rgb = haloC * haloF * (0.55 + gs * 0.45);
             // alpha提高50%(保证光晕可见)
             float a = haloF * (0.25 + gs * 0.18) * 1.5;
             if(a < 0.005) discard;
             // (发光光晕不乘昼夜/天气光照 — 自发光体 #10077 风主裁决)
             // glow加色(SRC_ALPHA,ONE): 输出非预乘, SrcBlend自动乘a; alpha零回写
             fragSet(float4(rgb, a));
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
       float wingU = frac(utag);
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
            float frac = (float)k/9.0;
            float rootY = mid + (frac-0.5)*0.12;
            float tipY = 0.02 + frac*0.96;
            float bend = sin((float)k*1.7) * 0.05;
            float veinY = lerp(rootY, tipY, wingU) + bend*wingU;
            float d = abs(wingV - veinY);
            float thick = 0.008 * (1.0 - wingU*0.4);
            if(d < thick) vein = max(vein, 1.0 - d/thick);
       }
       // 横脉
       for(int k=0;k<4;k++){
            float crossX = 0.2 + (float)k*0.18;
            float dx = abs(wingU - crossX);
            if(dx < 0.006) vein = max(vein, (1.0 - dx/0.006)*0.5);
       }
       float a = shapeA * (0.35 + 0.10*wingU) * vColor.a * endFade * atmosW;
        float3 col = float3(0.80, 0.82, 0.75) * (1.0 - vein*0.5);
         col = pbrShadeMesh(col, float2(wingU, wingV), vSeed, 30.0, 1.0, 0.35, 0.0, 0.4);
         if(vAtlasColor == 0) col = lerp(col, vColor.rgb*0.8, 0.3);
         a *= (1.0 - vein*0.15);
         if(a < 0.005) discard;
         col *= uWeatherLight; // 甲虫膜翅×昼夜/天气光照 (#10077)
         fragSet(float4(col*a, a));
       return;
       }
         // === 翅膀贴图采样: 飞鸟走 TEX_FLY_BASE; 凤蝶等走内嵌PNG slot ===
         float wingFu = (vType==5u) ? clamp(utag * 0.5, 0.0, 0.999) : frac(utag);
         bool isHindWing = (utag >= 1.0);
         bool useEmbeddedLayout = (vType!=5u) && (isv==0 || isv==1 || isv==2 || isv==3 || isv==8);
         float2 wingUV = float2(wingFu, vUV.y);
         float4 tc = float4(1.0,1.0,1.0,1.0);
         int sampleTexIdx = vTexIdx;
         if(useEmbeddedLayout) {
             // 闪蝶(0)/炫彩蝶(8)共用粉蝶PNG; 前翅/后翅各一张原图
             int uvSv = (isv==0 || isv==8) ? 2 : isv;
             int wingSlot;
             if(uvSv==1) wingSlot = isHindWing ? 159 : 160;      // swallow hind/fore
             else if(uvSv==2) wingSlot = isHindWing ? 161 : 162; // pierid hind/fore
             else wingSlot = isHindWing ? 163 : 164;             // monarch hind/fore
             if(wingSlot>=0 && wingSlot<uAtlasCount){
                 float4 wa = uAtlasUVs[wingSlot];
                 if(wa.z > wa.x && wa.w > wa.y) sampleTexIdx = wingSlot;
             }
         }
         if(sampleTexIdx>=0 && sampleTexIdx<uAtlasCount){
          float4 aa = uAtlasUVs[sampleTexIdx];
          float2 auv = lerp(aa.xy, aa.zw, wingUV);
          // 分页atlas层=页号
          tc = uTextureAtlas.Sample(s0, float3(auv, (float)uAtlasPages[sampleTexIdx]));
         }
         // ====================================================================
         // 豆娘(isv==7): 翅膀与身体同色, 默认50%透明度, 支持自定义颜色+透明度
         // 需求: 豆娘翅膀应该和身体同色, 50%透明度
         // vAtlasColor==1(默认/随机模型): 用身体金属色, alpha=0.5
         // vAtlasColor==0(自定义颜色): 用vColor.rgb作翅膀色, alpha=vColor.a(用户控制)
         // ====================================================================
         float wingU = wingFu;
         float3 col;
         float a;
         float customTexLum = 1.0; // 自定义颜色模式: pbrShadeMesh后乘的纹理亮度
         if(isv == 7){
             float texLum = dot(tc.rgb, float3(0.299, 0.587, 0.114));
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
                 float frac = (float)k/11.0;
                 float rootY = wmid + (frac-0.5)*0.06;
                 float tipY = 0.02 + frac*0.96;
                 float veinY = lerp(rootY, tipY, wingFu);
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
         // ====================================================================
         // 闪蝶(isv==0): 蓝色金属结构色 + 强绿色各向异性
         // ====================================================================
         if(isv == 0 && vAtlasColor != 0){
             float lum = dot(tc.rgb, float3(0.299, 0.587, 0.114));
             float aniso = pow(abs(vUV.y - 0.5) * 2.0, 2.5);
             float centerHi = pow(1.0 - abs(vUV.y - 0.5) * 2.0, 1.5);
             float tipGlow = smoothstep(0.3, 0.9, wingU);
             // 默认模式: 蓝色金属结构色 + 绿色各向异性高光
             float3 morphoBase = float3(0.08, 0.32, 0.62) * (0.6 + lum * 0.8);
             float3 anisoColor = float3(0.10, 0.85, 0.45);
             morphoBase += anisoColor * aniso * 0.7;
             morphoBase += float3(0.05, 0.15, 0.35) * centerHi * 0.5;
             morphoBase += float3(0.02, 0.08, 0.15) * tipGlow * centerHi * 0.4;
             col = morphoBase;
         }
         // ====================================================================
         // 炫彩蝶(isv==8): 用户色基础 + 光晕溢出 (specialGlowHalo)
         // ====================================================================
         else if(isv == 8){
             // 炫彩蝶默认颜色(紫色C834F5)已在 mesh VS 中写入 vColor(vTexIdx==156 且 hue<0),
             // 此处 userCol 直接取 vColor, 后续 worley 眩光/光晕自动继承紫色
             // === 用户颜色: 精确提取色相/饱和度 (跟随自定义色, 不偏移) ===
             float3 userCol = vColor.rgb;
             float userMax = max(userCol.r, max(userCol.g, userCol.b));
             float userMin = min(userCol.r, min(userCol.g, userCol.b));
             float userH = 0.0;
             float userSat = 0.0;
             if(userMax - userMin > 0.001){
                 float d = userMax - userMin;
                 if(userMax == userCol.r) userH = glMod((userCol.g-userCol.b)/d, 6.0);
                 else if(userMax == userCol.g) userH = (userCol.b-userCol.r)/d + 2.0;
                 else userH = (userCol.r-userCol.g)/d + 4.0;
                 userH /= 6.0;
                 userSat = d / max(userMax, 0.001);
             }
             float span = abs(vUV.y - 0.5) * 2.0;

             // === worley基础色: 直接用userCol, 不做乘法压暗 ===
             col = userCol;

             // === 光晕在pbrShadeMesh之后统一处理 (见下方 specialGlowHalo) ===
         }
         // ====================================================================
         // 小精灵(isv==9): 柔光翅面 + 光晕发光溢出
         // ====================================================================
         else if(isv == 9){
             float3 texCol = tc.rgb;
             float lum = dot(texCol, float3(0.299, 0.587, 0.114));
             float texDetail = lum;
             float span9 = abs(vUV.y - 0.5) * 2.0;
             float glowStr9 = max(vGlow, 0.0);

             if(vAtlasColor != 0){
                 // 默认模式: 纹理直通 + 增强亮度
                 col = texCol;
                 col = lerp(float3(lum,lum,lum), col, 1.03);
                 col = (col - 0.5) * 1.02 + 0.5;
                 col = clamp(col, 0.0, 1.0);
                 float rootDark = smoothstep(0.0, 0.15, wingU);
                 col *= (0.75 + rootDark * 0.25);
                 float lit = lerp(0.95, 1.05, (1.0 - span9) * (0.5 + wingU * 0.5));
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
             float lum = dot(col, float3(0.299, 0.587, 0.114));
             col = lerp(float3(lum,lum,lum), col, 1.03);
             col = (col - 0.5) * 1.02 + 0.5;
             col = clamp(col, 0.0, 1.0);
             float rootDark = smoothstep(0.0, 0.15, wingU);
             col *= (0.75 + rootDark * 0.25);
             float lit = lerp(0.95, 1.05, (1.0 - abs(vUV.y - 0.5)) * (0.5 + wingU * 0.5));
             col *= lit;
             bool isTransparent = (isv==4 || isv==6 || isv==7);
             if(isTransparent){
                 float edgeFade = pow(abs(vUV.y - 0.5) * 2.0, 3.0);
                 col += float3(0.20, 0.25, 0.30) * edgeFade * 0.15;
             }
             if(isv == 5){ // 甲虫金属光泽
                 float metalGloss = pow(1.0 - abs(vUV.y - 0.5) * 2.0, 3.0);
                 col += float3(0.15, 0.20, 0.12) * metalGloss * 0.4;
             }
         } else {
             // 自定义颜色模式 — 每像素乘以纹理亮度
             // 先保存texLum, pbrShadeMesh后再乘(避免双重压暗)
             customTexLum = dot(tc.rgb, float3(0.299, 0.587, 0.114));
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
             float2 wingPos = float2(wingU, vUV.y) * 5.0;
             float2 wor1 = worley2D(wingPos + float2(uTime * 2.0, uTime * 1.2), 1.0);
             float2 wor2 = worley2D(wingPos * 1.6 + float2(-uTime * 1.5, uTime * 2.0) + 7.0, 1.0);
              float worFlow = pow(1.0 - smoothstep(0.0, 0.50, wor1.x), 1.5) * 0.6
                            + pow(1.0 - smoothstep(0.0, 0.50, wor2.x), 1.5) * 0.4;
             // mix: 眩光处向更亮的vColor混合, 非眩光处保持PBR着色结果
             float3 glowCol = vColor.rgb * 1.5;  // 眩光色: 基础色提亮50%
             col = lerp(col, glowCol, worFlow * 0.6);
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
             // 系数1.3 — g=0.2→1.26x起步可感知, g=1.5≈2.95x强发光
             // (乘法提亮保持色相)
             col *= (1.0 + vGlow * 1.3);
         }
         // === 炫彩蝶/小精灵光晕 (在shading之后) ===
         // 关键: 用乘法提亮保持色相, 绝不加法推向白色
         if(isv >= 8 && vGlow > 0.01){
             float gs = max(vGlow, 0.0);
             float spanAll = abs(vUV.y - 0.5) * 2.0;
             // 光晕色: 用户自定义颜色
             float3 haloC = (length(vColor.rgb) > 0.01) ? vColor.rgb : col;

             // 整体发光: 适度乘法提亮, 保持色相 (不推向白色/不偏青)
             col *= (1.0 + gs * 0.18);

             // 翅尖+外缘: 混合halo色 (mix保持饱和度, 不用加法)
             float eGlow = smoothstep(0.10, 1.0, wingU) * smoothstep(0.05, 1.0, spanAll);
             col = lerp(col, haloC * 1.4, eGlow * gs * 0.35);

             // 外缘描边: 混合halo色
             float rHalo = smoothstep(0.50, 1.0, spanAll) * smoothstep(0.05, 1.0, wingU);
             col = lerp(col, haloC * 1.5, rHalo * gs * 0.35);

             // 翅尖脉冲: 乘法调制
             float tip = smoothstep(0.4, 1.0, wingU) * (0.5 + 0.5 * sin(uTime * 3.0 + vSeed * 0.5));
             col *= (1.0 + tip * gs * 0.30);

             // 时间呼吸: 乘法脉动
             float pulse = 1.0 + 0.15 * sin(uTime * 2.0 + vSeed * 0.3);
             col *= pulse;

             // worley流光斑点: 非均匀发光 — GPU worley2D, 与主着色一致的动画速度
             // 仅炫彩蝶(isv==8): 小精灵(isv==9)已去除worley眩光
             if(isv == 8){
                 float2 cycW = worley2D(float2(wingU, vUV.y) * 5.0 + float2(uTime * 2.0, -uTime * 1.2), 1.0);
                  float cycGlow = 1.0 - smoothstep(0.02, 0.50, cycW.x);
                 col *= (0.85 + pow(cycGlow, 1.5) * gs * 0.50);
             }
         }
          if(vGlow > 0.01) col *= (0.85 + vBlink * 0.15);
          // isv>=8: 不做等比归一化 — worley眩光需要HDR值保留明暗差异
          // 归一化会把增亮的眩光斑点压回1.0, 抹掉明暗对比
          col = clamp(col, 0.0, 4.0);
          // 昼夜/天气光照 (#10077): 受光昆虫翅膀乘; 炫彩蝶/小精灵等发光体
          // 不乘 (风主: 自发光粒子亮度不随昼夜变暗)
          bool glowInsect = (isv >= 8) || (vGlow > 0.01);
          if(!glowInsect) col *= uWeatherLight;
          fragSet(float4(col*a, a));
         return;
      } else if(vType==5u){
       // 飞鸟非翅部件: 物种 albedo, 着色参数与凤蝶身体完全相同
       int bsv = clamp(vTexIdx - 52, 0, 9);
       float3 birdBody;
        if(bsv==0){ birdBody=float3(0.72,0.54,0.36); }
        else if(bsv==1){ birdBody=float3(0.32,0.38,0.55); }
        else if(bsv==2){ birdBody=float3(0.58,0.42,0.26); }
        else if(bsv==3){ birdBody=float3(0.80,0.80,0.78); }  // 雁: 浅灰白(照图)
        else if(bsv==4){ birdBody=float3(0.90,0.90,0.88); }
        else if(bsv==5){ birdBody=float3(0.55,0.54,0.58); }  // 鸽: 灰蓝(照图)
        else if(bsv==6){ birdBody=float3(0.74,0.56,0.38); }
        else if(bsv==7){ birdBody=float3(0.16,0.21,0.16); }  // 椋鸟: 暗绿黑金属(照图)
        else if(bsv==8){ birdBody=float3(0.90,0.91,0.93); }
        else { birdBody=float3(0.90,0.52,0.52); }            // 火烈鸟: 粉加深(照图)
       float bodyA = vColor.a * endFade * atmosW;
       if(bodyA < 0.005) discard;
       float3 col = birdBody;
       float2 shadeUV = float2(vUV.y, 0.5);
       if(utag < 3.0){
        float tu = clamp((utag - 2.05) / 0.9, 0.0, 1.0);
        float tv = vUV.y;
        if(bsv == 1){
            float notch = smoothstep(0.15, 0.75, tv) * (1.0 - smoothstep(0.0, 0.35, abs(tu - 0.5) * 2.0));
            if(notch > 0.45) discard;
            bodyA *= (1.0 - notch * 0.6);
        }
        float nTail = (bsv==2) ? 7.0 : (bsv==4) ? 6.0 : 5.0;
        float stripe = abs(frac(tu * nTail + 0.5) - 0.5) * 2.0;
        float shaft  = 1.0 - smoothstep(0.0, 0.22, stripe);
        float endDark = smoothstep(0.72, 1.0, tv);
        if(vAtlasColor != 0){
         col = lerp(col, col*1.25, shaft*0.5);
         col *= (0.90 + 0.10 * smoothstep(0.0, 0.15, tv));
           if(bsv==1) col = lerp(col, float3(0.10,0.10,0.16), endDark*0.9);
           else if(bsv==4) col = lerp(col, float3(0.84,0.84,0.85), endDark*0.45); // 白鹤尾白(照图)
           else if(bsv==3) col = float3(0.30,0.26,0.22);   // 雁: 深褐尾(照图)
           else if(bsv==7) col = float3(0.13,0.15,0.13);   // 椋鸟: 暗色尾(照图)
           else if(bsv==5) col = float3(0.42,0.42,0.46);          // 鸽: 深灰尾(照图)
           else col = lerp(col, col*0.45, endDark*0.7);
        } else {
         col = vColor.rgb * (0.5 + shaft*0.2);
         col *= (1.0 - endDark*0.35);
        }
        shadeUV = float2(tu, tv);
       } else if(utag < 4.0){
        if(vAtlasColor != 0){
          if(utag >= 3.89){
           // 脚(3.9): 白鹤黑脚(照图), 火烈鸟粉, 鸥黄褐, 其余暗灰
           if(bsv==4)      col = float3(0.16,0.15,0.14);
           else if(bsv==9) col = float3(0.90,0.58,0.58);
           else if(bsv==8) col = float3(0.58,0.48,0.38);
           else            col = float3(0.25,0.22,0.18);
          } else if(utag >= 3.75){
           // 喙: 白鹤浅褐/椋鸟夏喙鲜黄(照图)
           if(bsv==4)      col = float3(0.60,0.45,0.25);
           else if(bsv==9) col = float3(0.20,0.12,0.10);
           else if(bsv==8) col = float3(0.65,0.55,0.25);
           else if(bsv==2) col = float3(0.20,0.15,0.10);
           else if(bsv==7) col = float3(0.78,0.66,0.18);
           else            col = float3(0.25,0.18,0.10);
          } else if(utag >= 3.3){
           // 头: 白鹤头黑连黑颈, 额/眼周红斑(照图, v 0.40-0.54=喙侧前额)
           if(bsv==4){
            col = float3(0.13,0.12,0.12);
            float rp = smoothstep(0.38,0.44,vUV.y) * (1.0 - smoothstep(0.50,0.58,vUV.y));
            col = lerp(col, float3(0.82,0.28,0.14), rp);
           }
           else if(bsv==1) col = float3(0.10,0.10,0.16);
           else if(bsv==2) col = float3(0.44,0.38,0.30);
           else if(bsv==8) col = float3(0.88,0.89,0.90);
           } else {
           if(bsv==4){
            // #2336 黑覆盖-50%: 仅靠头半侧黑羽(真实丹顶鹤黑颈条带), 颈根侧还原白羽
            float nb = smoothstep(0.14, 0.21, vUV.y);
            col = lerp(float3(0.90,0.90,0.88), float3(0.15,0.15,0.16), nb);
           }
           else if(bsv==1) col = float3(0.12,0.12,0.18);
          else if(bsv==5){
           float irid = sin(vUV.y * 14.0 + vSeed * 6.28) * 0.5 + 0.5;
           col = lerp(float3(0.16,0.38,0.22), float3(0.38,0.16,0.38), irid);
          }
         }
        } else {
         col = vColor.rgb * 0.8;
         if(utag >= 3.75) col = vColor.rgb * 0.35;
        }
       } else {
        float bodyPos = clamp(vUV.y, 0.0, 1.0);
        shadeUV = float2(bodyPos, vUV.y);
        if(vAtlasColor != 0){
         float belly = smoothstep(0.30, 0.90, bodyPos);
         if(bsv==4||bsv==8)   col = lerp(col, float3(0.90,0.90,0.88), belly*0.5);
         else if(bsv==0||bsv==6) col = lerp(col, float3(0.72,0.60,0.45), belly*0.4);
          else if(bsv==3) col = lerp(col, float3(0.60,0.55,0.45), belly*0.4);
          else if(bsv==7) col = lerp(col, float3(0.32,0.36,0.31), belly*0.4); // 椋鸟: 灰绿腹(照图)
         else if(bsv==9)      col = lerp(col, float3(0.98,0.72,0.75), belly*0.5);
         float furN = uPerlinNormalTex.Sample(s0, float2(bodyPos*6.0 + vSeed*0.7, vSeed*0.3)).r;
         col *= (0.85 + furN*0.25);
        } else {
         col = vColor.rgb * 0.5;
        }
       }
        // 与凤蝶身体同一行 pbrShadeMesh 参数 (isv==1 蝴蝶身体)
        col = pbrShadeMesh(col, shadeUV, vSeed, 35.0, 0.8, 0.45, 0.0, 0.2);
        if(vAtlasColor == 0 && utag >= 4.0) col += vColor.rgb * vRim * 0.3;
        col *= uWeatherLight; // 鸟身×昼夜/天气光照 (#10077 出口统一)
        fragSet(float4(col*bodyA, bodyA));
       return;
      } else if(utag >= 5.0) {
       // === 身体: 程序化着色 (深色+体节+毛绒+头胸腹区分+高光) ===
        float bodyPos = clamp(utag - 5.0, 0.0, 1.0); // 0=头部, 0.5=胸部, 1=尾端
       float bodyA = vColor.a * endFade * atmosW;
       if(bodyA < 0.005) discard;
       float3 bodyCol;
       float bodyGirth = abs(vUV.y - 0.5) * 2.0;
       float bodyMid = 1.0 - bodyGirth;
       // 毛绒noise: 用预生成纹理替代2次perlin3D
       float2 furUV1 = float2(bodyPos * 4.0 + vSeed * 0.7, vUV.y * 4.0 + vSeed * 0.3);
       float2 furUV2 = float2(bodyPos * 6.0 + vSeed * 1.3, vUV.y * 6.0 + vSeed * 0.5);
       float furN1 = uPerlinNormalTex.Sample(s0, furUV1).r;
       float furN2 = uPerlinNormalTex.Sample(s0, furUV2).r;
       // 胸部高光带 (显示体积感)
       float thoraxHi = smoothstep(0.15, 0.35, bodyPos) * (1.0 - smoothstep(0.35, 0.55, bodyPos));
       if(vAtlasColor != 0){
        bool isBee=(isv==4),isBeetle=(isv==5),isDragon=(isv==6),isDamsel=(isv==7),isFantasy=(isv>=8);
        if(isBee){
         // 蜜蜂: 黄黑条纹 (增亮)
         if(bodyPos<0.12) bodyCol=float3(0.35,0.25,0.15);
         else if(bodyPos<0.38){
          bodyCol=float3(0.92,0.70,0.12);
          bodyCol = lerp(bodyCol, float3(1.0,0.85,0.25), furN1*0.4);
         } else {
          float stripe=frac(bodyPos*11.0);
          if(stripe>0.5) bodyCol=float3(0.92,0.68,0.10);
          else bodyCol=float3(0.15,0.10,0.05);
         }
        } else if(isBeetle){
         // 甲虫: 金属虹彩 (不用bodyMid避免棱面)
         float bh=155.0+bodyPos*45.0;
         bodyCol=fshsl(bh/360.0,0.55,0.50);
         bodyCol+=float3(0.15,0.20,0.10)*furN1;
         bodyCol*=0.75+furN2*0.20;
        } else if(isDragon||isDamsel){
         // 蜻蜓/豆娘: 金属色+条纹 (变深V=0.35)
         float segStripe=frac(bodyPos*16.0);
         float bh=isDragon?(155.0+bodyPos*40.0):(195.0+bodyPos*30.0);
         bodyCol=fshsl(bh/360.0,0.65,0.35);
         if(segStripe>0.7) bodyCol*=0.30;
         bodyCol*=0.80+furN1*0.15;
        } else if(isFantasy){
         // 炫彩蝶(isv8)紫色C834F5(hue≈286), 小精灵(isv9)黄色FFDF07(hue≈52)
         // 身体色相跟随各自翅膀初始颜色, 保持整体一致
         if(isv == 9){
          float hue=52.0+bodyPos*14.0+sin(uTime*3.0+vSeed*0.1)*6.0;
          bodyCol=fshsl(hue/360.0,0.85,0.50);
          bodyCol+=float3(0.20,0.16,0.02)*vGlow;
         } else {
          float hue=280.0+bodyPos*60.0+sin(uTime*3.0+vSeed*0.1)*20.0;
          bodyCol=fshsl(hue/360.0,0.60,0.55);
          bodyCol+=float3(0.15,0.10,0.20)*vGlow;
         }
            } else {
              // 蝴蝶身体: 深棕色 (更暗更细, 减少视觉干扰)
              bodyCol = float3(0.10, 0.07, 0.05);
              float seg = frac(bodyPos * 18.0);
              if(seg > 0.85) bodyCol = float3(0.13, 0.09, 0.06);
              float furMask = furN1*0.6 + furN2*0.4;
              bodyCol = lerp(bodyCol, float3(0.16, 0.12, 0.08), furMask*0.20);
            }
            // PBR per-pixel BRDF统一应用于所有贴图颜色物种
            bodyCol = pbrShadeMesh(bodyCol, float2(bodyPos, vUV.y), vSeed, 35.0, 0.8, 0.45, 0.0, 0.2);
            if(vGlow>0.01) bodyCol += float3(0.1,0.06,0.15) * vGlow * 1.5;
          } else {
           // 自定义颜色模式
           bodyCol = pbrShadeMesh(vColor.rgb * 0.5, float2(bodyPos, vUV.y), vSeed, 35.0, 0.8, 0.50, 0.0, 0.15);
           float seg=frac(bodyPos*14.0);
           if(seg>0.8) bodyCol*=0.65;
           bodyCol += vColor.rgb * vRim * 0.3;
           if(vGlow>0.01) bodyCol += vColor.rgb * vGlow * 0.5;
          }
          // 昼夜/天气光照 (#10077): 受光昆虫身体乘; 发光种类(炫彩蝶/小精灵)豁免
          if(!(isv >= 8 || vGlow > 0.01)) bodyCol *= uWeatherLight;
          fragSet(float4(bodyCol*bodyA,bodyA));
        return;
      } else if(utag >= 4.0) {
       // === 复眼: 光泽球体 (增亮+强高光) ===
       float bodyA = vColor.a * endFade * atmosW;
       if(bodyA < 0.005) discard;
       float3 eyeCol;
       if(vAtlasColor != 0) {
        // 眼睛固定为黑色, 保留微弱高光
        eyeCol = float3(0.02, 0.02, 0.02);
        float eyeHi = pow(vRim, 0.4);
        eyeCol += float3(0.15, 0.15, 0.15) * eyeHi;
        eyeCol *= (0.8 + vLight * 0.20);
        } else {
         eyeCol = vColor.rgb * (0.7 + vLight * 0.35);
        }
        if(vGlow > 0.01) eyeCol += vColor.rgb * vGlow * 0.3;
        // 昼夜/天气光照 (#10077): 受光昆虫复眼乘; 发光种类整颗豁免(风主裁决)
        if(!(isv >= 8 || vGlow > 0.01)) eyeCol *= uWeatherLight;
        fragSet(float4(eyeCol * bodyA, bodyA));
       return;
      } else if(utag >= 2.55) {
       // === 腿 (增亮+分节高光) ===
       float bodyA = vColor.a * endFade * atmosW;
       if(bodyA < 0.005) discard;
       float3 legCol;
       if(vAtlasColor != 0) {
        bool isBee=(isv==4),isBeetle=(isv==5),isDragon=(isv==6),isDamsel=(isv==7),isFantasy=(isv>=8);
        if(isBee) legCol = float3(0.22, 0.16, 0.08);
        else if(isBeetle) {
         float bh = 150.0 + vUV.y*45.0;
         legCol = fshsl(bh/360.0, 0.35, 0.35);
        } else if(isDragon||isDamsel) legCol = float3(0.15, 0.13, 0.10);
        else if(isv == 9) legCol = fshsl(52.0/360.0, 0.80, 0.42); // 小精灵: 黄色FFDF07(腿)
        else if(isFantasy) {
         float hue = 280.0 + sin(uTime*3.0)*20.0;
         legCol = fshsl(hue/360.0, 0.5, 0.45);
        } else legCol = float3(0.15, 0.12, 0.08);
        float seg = frac(vUV.y * 8.0);
        if(seg > 0.7) legCol *= 0.6;
         legCol *= (0.8 + vLight * 0.25);
         // Rim光: 腿轮廓可见
         legCol += float3(0.15, 0.12, 0.10) * vRim;
        } else {
         legCol = vColor.rgb * (0.5 + vLight * 0.5);
        }
        if(!(isv >= 8 || vGlow > 0.01)) legCol *= uWeatherLight; // 腿×昼夜/天气(#10077; 发光种类豁免)
        fragSet(float4(legCol * bodyA, bodyA));
       return;
      } else {
       // === 触角 (增亮+末端球杆) ===
       float bodyA = vColor.a * endFade * atmosW;
       if(bodyA < 0.005) discard;
       float3 antCol;
       if(vAtlasColor != 0) {
        bool isBee=(isv==4),isBeetle=(isv==5),isDragon=(isv==6),isDamsel=(isv==7),isFantasy=(isv>=8);
         if(isBee) antCol = float3(0.20, 0.15, 0.08);
         else if(isBeetle) antCol = float3(0.15, 0.12, 0.06);
         else if(isDragon||isDamsel) antCol = float3(0.10, 0.09, 0.07);
         else if(isv == 9) antCol = fshsl(52.0/360.0, 0.80, 0.42); // 小精灵: 黄色FFDF07(触角)
         else if(isFantasy) {
          float hue = 280.0 + sin(uTime*3.0)*20.0;
          antCol = fshsl(hue/360.0, 0.5, 0.45);
         } else antCol = float3(0.12, 0.10, 0.07);
        // 末端球杆 (凤蝶特征: 触角末端膨大)
        float antTip = smoothstep(0.6, 1.0, vUV.y);
        antCol = lerp(antCol, float3(0.30,0.22,0.16), antTip * 0.6);
         antCol *= (0.75 + vLight * 0.30);
         // Rim光
         antCol += float3(0.12, 0.10, 0.08) * vRim;
        } else {
         antCol = vColor.rgb * (0.5 + vLight * 0.5);
        }
        if(!(isv >= 8 || vGlow > 0.01)) antCol *= uWeatherLight; // 触角×昼夜/天气(#10077; 发光种类豁免)
         fragSet(float4(antCol * bodyA, bodyA));
        return;
       }
    }
