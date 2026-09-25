// ============================================================================
// [cs_physics·body/d1_postcollide.glsl] 轻粒子近地面减速带 + 背景像素边界碰撞(多尺度Sobel+自适应阈值)
// 管线位置: main()体 | 源: 原cs_physics.glsl L6853-L6929 (#2037物种分离重构, 内容逐字搬迁)
// ============================================================================
    // === 近地面减速带 (轻粒子柔和接近地面) ===
    if(isLight && type!=7u && pos.y < uGround.x + 40.0 && pos.y > uGround.x) {
        float proximity = 1.0 - (pos.y - uGround.x) / 40.0;
        vel *= mix(1.0, 0.3, proximity);
        pitchVel *= mix(1.0, 0.2, proximity);
    }

    // === 背景像素边界碰撞检测 (v5: 多尺度Sobel+自适应阈值, 参考OpenCV Canny) ===
    // 真实照片多噪点: 1像素Sobel梯度太低无法区分噪声和轮廓
    // v5改进: 1) 多步长采样(3/6/12px)检测不同尺度边缘  2) alpha>0.1才检测(忽略透明区)
    // 3) 自适应: 同时检测亮度梯度和alpha边界(物体轮廓有alpha变化)
    // 像素碰撞: 烟花(type=13)永远禁碰 (否则升空/爆星被弹回并毁掉轨迹)
    // per-type 独立开关: uTypePixelCollision[type/4][type%4] > 0.5
    int ti = int(min(type, 16u));
    float pixelCollisionEnabled = uTypePixelCollision[ti/4][ti%4];
    if(pixelCollisionEnabled > 0.5 && type!=13u) {
        vec2 screenUV = (pos.xy / vec2(uCollision.w, uCollision2.x)) + 0.5;
        screenUV.y = 1.0 - screenUV.y;
        if(screenUV.x>=0.02 && screenUV.x<=0.98 && screenUV.y>=0.02 && screenUV.y<=0.98) {
            vec2 texel = 1.0 / vec2(uCollision.w, uCollision2.x);
            // 多尺度Sobel: 3px, 6px, 12px 间距
            float maxGrad = 0.0;
            vec2 bestNormal = vec2(0.0, 1.0);
            for(int scale = 0; scale < 3; scale++) {
                float stepPx = float(scale * 3 + 3); // 3, 6, 12
                vec2 e = texel * stepPx;
                // alpha通道(物体轮廓): 优先检测alpha边界
                float aTL = texture(uCollisionTex, screenUV + vec2(-e.x,-e.y)).a;
                float aTR = texture(uCollisionTex, screenUV + vec2( e.x,-e.y)).a;
                float aBL = texture(uCollisionTex, screenUV + vec2(-e.x, e.y)).a;
                float aBR = texture(uCollisionTex, screenUV + vec2( e.x, e.y)).a;
                float aML = texture(uCollisionTex, screenUV + vec2(-e.x, 0.0)).a;
                float aMR = texture(uCollisionTex, screenUV + vec2( e.x, 0.0)).a;
                float aTC = texture(uCollisionTex, screenUV + vec2( 0.0,-e.y)).a;
                float aBC = texture(uCollisionTex, screenUV + vec2( 0.0, e.y)).a;
                float sXa = (aTR + 2.0*aMR + aBR) - (aTL + 2.0*aML + aBL);
                float sYa = (aBL + 2.0*aBC + aBR) - (aTL + 2.0*aTC + aTR);
                float gradA = sqrt(sXa*sXa + sYa*sYa);
                // 亮度Sobel
                float lTL = dot(texture(uCollisionTex, screenUV + vec2(-e.x,-e.y)).rgb, vec3(0.299,0.587,0.114));
                float lTR = dot(texture(uCollisionTex, screenUV + vec2( e.x,-e.y)).rgb, vec3(0.299,0.587,0.114));
                float lBL = dot(texture(uCollisionTex, screenUV + vec2(-e.x, e.y)).rgb, vec3(0.299,0.587,0.114));
                float lBR = dot(texture(uCollisionTex, screenUV + vec2( e.x, e.y)).rgb, vec3(0.299,0.587,0.114));
                float lML = dot(texture(uCollisionTex, screenUV + vec2(-e.x, 0.0)).rgb, vec3(0.299,0.587,0.114));
                float lMR = dot(texture(uCollisionTex, screenUV + vec2( e.x, 0.0)).rgb, vec3(0.299,0.587,0.114));
                float lTC = dot(texture(uCollisionTex, screenUV + vec2( 0.0,-e.y)).rgb, vec3(0.299,0.587,0.114));
                float lBC = dot(texture(uCollisionTex, screenUV + vec2( 0.0, e.y)).rgb, vec3(0.299,0.587,0.114));
                float sXl = (lTR + 2.0*lMR + lBR) - (lTL + 2.0*lML + lBL);
                float sYl = (lBL + 2.0*lBC + lBR) - (lTL + 2.0*lTC + lTR);
                float gradL = sqrt(sXl*sXl + sYl*sYl);
                // alpha梯度优先(物体轮廓), 亮度梯度辅助
                float grad = max(gradA * 2.0, gradL);
                if(grad > maxGrad) {
                    maxGrad = grad;
                    // 使用alpha或亮度的法线(哪个梯度大用哪个)
                    if(gradA > gradL)
                        bestNormal = vec2(-sYa, sXa) / max(sqrt(sXa*sXa+sYa*sYa), 0.001);
                    else
                        bestNormal = vec2(-sYl, sXl) / max(gradL, 0.001);
                }
            }
            if(maxGrad > uCollision.x) {
                float vdotn2d = dot(vel.xy, bestNormal);
                if(vdotn2d < 0.0) {
                    vel.xy -= (0.5 + uCollision.y * 0.5) * vdotn2d * bestNormal;
                    vec2 tangent2d = vel.xy - dot(vel.xy, bestNormal)*bestNormal;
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

