// ============================================================================
// [cs_physics·body/d1_postcollide.hlsl] 轻粒子近地面减速带 + 背景像素边界碰撞(多尺度Sobel+自适应阈值)
// (DX11译自 glsl/particle/physics/body/d1_postcollide.glsl)
// 管线位置: main()体
// ============================================================================
    // === 近地面减速带 (轻粒子柔和接近地面) ===
    // 鱼群(6)排除 — #2580冲数据铁证: 本块pitchVel×0.2衰减是b12(cos槽)
    // 唯一可达污染者(track13实测96.6%样本被冲,cos模长塌缩0.0467),
    // 且通用近地减速违反行为驱动(鱼域由f3水力/航点决策全权管理)
    if(isLight && type!=7u && type!=6u && pos.y < uGround.x + 40.0 && pos.y > uGround.x) {
        float proximity = 1.0 - (pos.y - uGround.x) / 40.0;
        vel *= lerp(1.0, 0.3, proximity);
        pitchVel *= lerp(1.0, 0.2, proximity);
    }

    // === 背景像素边界碰撞检测 (v5: 多尺度Sobel+自适应阈值, 参考OpenCV Canny) ===
    // 真实照片多噪点: 1像素Sobel梯度太低无法区分噪声和轮廓
    // v5改进: 1) 多步长采样(3/6/12px)检测不同尺度边缘  2) alpha>0.1才检测(忽略透明区)
    // 3) 自适应: 同时检测亮度梯度和alpha边界(物体轮廓有alpha变化)
    // 像素碰撞: 烟花(type=13)永远禁碰 (否则升空/爆星被弹回并毁掉轨迹)
    // per-type 独立开关: uTypePixelCollision[type/4][type%4] > 0.5
    // #2857: 旧min(type,16)把动态类型(≥17, 器物/导入模型等)全钳进type16(昆虫)
    // 槽 — CPU按实际em.type写64扁平槽, 读取错位=动态类型勾选框永远无效。
    // 数组容量=kMaxParticleTypes(64), 直读type(钳63防越界)
    int ti = int(min(type, 63u));
    float pixelCollisionEnabled = uTypePixelCollision[ti/4][ti%4];
    // 光影(sv0)固定位置钉住(#11605): 碰撞会推pos/vel — 位置冻结粒子不参与
    if(pixelCollisionEnabled > 0.5 && type!=13u && !sparkPin4) {
        float2 screenUV = (pos.xy / float2(uCollision.w, uCollision2.x)) + 0.5;
        screenUV.y = 1.0 - screenUV.y;
        if(screenUV.x>=0.02 && screenUV.x<=0.98 && screenUV.y>=0.02 && screenUV.y<=0.98) {
            float2 texel = 1.0 / float2(uCollision.w, uCollision2.x);
            // 多尺度Sobel: 3px, 6px, 12px 间距
            float maxGrad = 0.0;
            float2 bestNormal = float2(0.0, 1.0);
            [loop] for(int scale = 0; scale < 3; scale++) {
                float stepPx = float(scale * 3 + 3); // 3, 6, 12
                float2 e = texel * stepPx;
                // alpha通道(物体轮廓): 优先检测alpha边界
                // GL: texture() → SampleLevel(s0=linear+clamp, LOD0) — CS无隐式导数,
                // GLSL texture()在CS中本就取基级LOD0, 语义精确等价(规范§4)
                float aTL = uCollisionTex.SampleLevel(s0, screenUV + float2(-e.x,-e.y), 0.0).a;
                float aTR = uCollisionTex.SampleLevel(s0, screenUV + float2( e.x,-e.y), 0.0).a;
                float aBL = uCollisionTex.SampleLevel(s0, screenUV + float2(-e.x, e.y), 0.0).a;
                float aBR = uCollisionTex.SampleLevel(s0, screenUV + float2( e.x, e.y), 0.0).a;
                float aML = uCollisionTex.SampleLevel(s0, screenUV + float2(-e.x, 0.0), 0.0).a;
                float aMR = uCollisionTex.SampleLevel(s0, screenUV + float2( e.x, 0.0), 0.0).a;
                float aTC = uCollisionTex.SampleLevel(s0, screenUV + float2( 0.0,-e.y), 0.0).a;
                float aBC = uCollisionTex.SampleLevel(s0, screenUV + float2( 0.0, e.y), 0.0).a;
                float sXa = (aTR + 2.0*aMR + aBR) - (aTL + 2.0*aML + aBL);
                float sYa = (aBL + 2.0*aBC + aBR) - (aTL + 2.0*aTC + aTR);
                float gradA = sqrt(sXa*sXa + sYa*sYa);
                // 亮度Sobel
                float lTL = dot(uCollisionTex.SampleLevel(s0, screenUV + float2(-e.x,-e.y), 0.0).rgb, float3(0.299,0.587,0.114));
                float lTR = dot(uCollisionTex.SampleLevel(s0, screenUV + float2( e.x,-e.y), 0.0).rgb, float3(0.299,0.587,0.114));
                float lBL = dot(uCollisionTex.SampleLevel(s0, screenUV + float2(-e.x, e.y), 0.0).rgb, float3(0.299,0.587,0.114));
                float lBR = dot(uCollisionTex.SampleLevel(s0, screenUV + float2( e.x, e.y), 0.0).rgb, float3(0.299,0.587,0.114));
                float lML = dot(uCollisionTex.SampleLevel(s0, screenUV + float2(-e.x, 0.0), 0.0).rgb, float3(0.299,0.587,0.114));
                float lMR = dot(uCollisionTex.SampleLevel(s0, screenUV + float2( e.x, 0.0), 0.0).rgb, float3(0.299,0.587,0.114));
                float lTC = dot(uCollisionTex.SampleLevel(s0, screenUV + float2( 0.0,-e.y), 0.0).rgb, float3(0.299,0.587,0.114));
                float lBC = dot(uCollisionTex.SampleLevel(s0, screenUV + float2( 0.0, e.y), 0.0).rgb, float3(0.299,0.587,0.114));
                float sXl = (lTR + 2.0*lMR + lBR) - (lTL + 2.0*lML + lBL);
                float sYl = (lBL + 2.0*lBC + lBR) - (lTL + 2.0*lTC + lTR);
                float gradL = sqrt(sXl*sXl + sYl*sYl);
                // alpha梯度优先(物体轮廓), 亮度梯度辅助
                float grad = max(gradA * 2.0, gradL);
                if(grad > maxGrad) {
                    maxGrad = grad;
                    // 使用alpha或亮度的法线(哪个梯度大用哪个)
                    // #2857: 外法线=障碍物表面朝粒子来向 — 纹理空间Sobel(sXa,sYa)
                    // 指向α/亮度增大方向=障碍物内部(纹理y=top-down直传与世界y反向
                    // 翻转) → 外法线=(-sXa, +sYa)。旧公式(-sYa, sXa)是梯度旋转90°
                    // 切线: 横条边缘法线落x向(纯下落粒子v·n≈0不反弹=不阻挡),
                    // 竖条边缘法线落y向(下落粒子被持续上推=沿条爬升诡异)
                    if(gradA > gradL)
                        bestNormal = float2(-sXa, sYa) / max(sqrt(sXa*sXa+sYa*sYa), 0.001);
                    else
                        bestNormal = float2(-sXl, sYl) / max(gradL, 0.001);
                }
            }
            if(maxGrad > uCollision.x) {
                float vdotn2d = dot(vel.xy, bestNormal);
                if(vdotn2d < 0.0) {
                    vel.xy -= (0.5 + uCollision.y * 0.5) * vdotn2d * bestNormal;
                    float2 tangent2d = vel.xy - dot(vel.xy, bestNormal)*bestNormal;
                    vel.xy -= tangent2d * (1.0-uCollision.z) * 0.5;
                    // 体积粒子禁止被碰撞大力推入镜头
                    if(isVolWx) vel.z += abs(vdotn2d) * 0.02;
                    else vel.z += abs(vdotn2d) * 0.15;
                    vel.z = clamp(vel.z, isVolWx ? -22.0 : -150.0, isVolWx ? 22.0 : 150.0);
                }
                pos.xy += bestNormal * 1.5;
            }
        }
    }
