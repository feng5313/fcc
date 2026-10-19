void renderFire(inout float3 rgb, inout float alpha){
    float2 q = vUV * 2.0 - 1.0;
    if(vFlipScale<0.0) q.x = -q.x;
    int sv = clamp(vTexIdx - uTexBase(10), 0, 9);  // 槽位查表
    float vfxA = clamp(uTypeVfx[10].x, 0.0, 1.5);
    float fA = clamp(vfxA / 0.9, 0.0, 1.67);          // 1=默认(0.9)
    // 强度→火体存在度: 0=几乎无火(残余0.10), 0.3=约六成, 默认=满
    float stren = 0.10 + 0.90 * pow(smoothstep(0.0, 0.3, vfxA), 1.6);
    float fInt = 0.65 + 0.90 * vfxA;
    float fTurb = 0.45 + 1.20 * uTypeVfx[10].y;
    // 热度滑块全区间有效 — fHeat映射到温度因子区间
    // (0.40~1.00 全程未饱和, 相加式在默认0.75即饱和使上半程滑块无效)
    float fHeat = 0.40 + 0.60 * uTypeVfx[10].z;   // 0.40~1.00 全程未饱和
    // sv8主体形态噪声略压 (平直射流); 湍流滑条仍全幅驱动尖端摆动/闪烁
    float fTurbBody = (sv==8) ? fTurb * 0.70 : fTurb;
    float tAnim = uTime * (1.6 + 0.9*fTurb) + vSeed * 0.01;
    float fat=1.0, tip=0.12, lean=0.0, lobes=1.0, baseW=1.0;
    if(sv==0){ fat=1.55; tip=0.18; baseW=1.35; }
    else if(sv==1){ fat=0.42; tip=0.06; lean=0.08; }
    else if(sv==2){ fat=0.95; tip=0.14; baseW=1.1; }
    else if(sv==3){ fat=1.85; tip=0.22; lobes=2.2; }
    else if(sv==4){ fat=0.78; tip=0.16; baseW=1.30; }   // 烛火: 圆润泪滴(带焰层厚度)
    else if(sv==5){ fat=0.95; tip=0.18; baseW=1.25; }   // 喷枪: 锥形(带焰层厚度)
    else if(sv==6){ fat=0.70; tip=0.10; }
    else if(sv==7){ fat=1.40; tip=0.35; baseW=1.5; }
    else if(sv==8){ fat=0.45; tip=0.05; baseW=1.05; lean=0.02; } // 喷射火舌: 细长平直
    else { fat=2.10; tip=0.28; baseW=1.8; lobes=2.5; }
    // sv4烛火: 摆动再压; sv5/8 主体稳 — 尖端风力/风力湍流全在 VS
    float swayMul = (sv==4) ? 0.12 : (sv==5 || sv==8) ? 0.22 : 1.0;
    float tFlick = uTime * (0.5 + 0.8 * fTurb) + vSeed * 0.01;

    // 种差微倾 (非环境风); 环境风已由 VS 平行四边形承担
    q.x += lean * q.y;
    float yRoot = clamp((q.y + 1.0) * 0.5, 0.0, 1.0);
    float nW = perlin3D(float3(q.x*2.2, q.y*1.4 - tFlick, vSeed*0.01));
    float nW2 = perlin3D(float3(q.x*3.1+4.0, q.y*2.0 - tFlick*1.3, vSeed*0.02));
    // sv4禁横向扰动(撕双尖); sv5/8 仅尖端横向湍流 — 主体不歪、湍流滑条明显
    float fadeT = clamp(vLifeRatio / 0.25, 0.0, 1.0);
    bool candleFire = (sv==4);
    bool narrowFire = (sv==4 || sv==5); // 实心密度/禁圆UV裁切
    float swayFade = (candleFire && fadeT < 1.0) ? fadeT : 1.0;
    if(sv==5 || sv==8){
        // 尖端风偏/风力湍流全在VS; FS禁用火焰湍流冒充风力湍流乱摆
        q.y += nW2 * 0.015 * fTurb * swayMul; // 仅纵向微颤(火焰自身形态), 禁横向
    } else if(!candleFire){
        q.x += nW * (0.10 + 0.12*fTurbBody) * (0.4+0.6*yRoot) * swayMul * swayFade;
        q.y += nW2 * 0.04 * fTurbBody * swayMul * swayFade;
    } else {
        q.y += nW2 * 0.02 * fTurb * swayMul * swayFade; // 烛火仅纵向微颤
    }

    // vFire底部无圆形边界: 底宽封顶0.96(禁超UV外缘→圆形裁切线), 底部向内收窄,
    // 裂瓣全高作用抵消平底感; 篝火/野火/余烬/地火丛(0/3/7/9)裂瓣加强+种差微倾
    float botTaper = lerp(0.78, 1.0, smoothstep(-1.0, -0.35, q.y)); // 底部内收22%
    // 强度低→火体整体收窄 (仅剩豆大残焰)
    botTaper *= lerp(0.25, 1.0, clamp(stren*1.25, 0.0, 1.0));
    float yN = clamp((q.y + 1.0) * 0.5, 0.0, 1.0);
    float halfW = min(lerp(0.55 * fat * baseW, tip, pow(yN, 0.62)), 0.96) * botTaper;
    float lobesF = lobes;
    if(sv==0) lobesF = 2.6;       // 篝火
    else if(sv==3) lobesF = 3.2;  // 野火
    else if(sv==7) lobesF = 2.4;  // 余烬
    else if(sv==9) lobesF = 3.4;  // 地火丛
    if(lobesF > 1.1){
        float lobe = 0.55 + 0.45*sin(q.x * (3.0+lobesF) + vSeed*0.1 + tFlick*0.7);
        halfW *= lerp(0.68, 1.22, lobe); // 裂瓣挖深: 底部不再是连续圆弧
    }
    // 喷枪(sv5)/喷射火舌(sv8): 均匀锥形轮廓 (半宽沿高度近线性收窄)
    if(sv==5)  halfW = lerp(0.75, 0.16, pow(yN, 0.85)) * botTaper;
    if(sv==8)  halfW = lerp(0.42, 0.06, pow(yN, 0.80)) * botTaper;
    float xd = abs(q.x) / max(halfW, 1e-3);
    // sv4边缘软化 — 截止带1.30 (窄焰体禁硬截止, 噪声扰动下硬缘=撕缺口)
    float bodyCut = (sv==4) ? 1.30 : 1.05;
    float body = 1.0 - smoothstep(0.55, bodyCut, xd);
    body *= smoothstep(-1.05, -0.55, q.y);
    body *= (1.0 - smoothstep(0.08 + tip*0.75, 1.02, q.y));
    // 烛火(sv4): 底部即全宽 (烛芯上直接起焰, 无下方渐宽)
    if(sv==4) body *= smoothstep(-1.15, -0.80, q.y);

    float n = fbm3Rot(float3(q.x*(2.4/max(fat,0.2)), q.y*1.8 - tFlick*(1.8+0.6*fTurb), vSeed*0.03))*0.5+0.5;
    float n2 = perlin3D(float3(q.x*3.5, q.y*2.5 - tFlick*2.2, 9.0))*0.5+0.5;
    float gas;
    if(narrowFire){
        // 完全实心 — 密度镂空致双尖/分裂 (纹理改在颜色阶段做)
        gas = 1.0;
    } else {
        gas = lerp(0.08, 1.15, pow(smoothstep(0.20, 0.72, n), 1.25)) * lerp(0.50, 1.15, n2);
        if(sv==7) gas *= lerp(0.15, 1.0, smoothstep(0.35, 0.80, n2));
        if(sv==8) gas = lerp(0.35, 1.2, smoothstep(0.25, 0.65, n));
    }
    float dens = body * gas;
    // 火焰强度→密度乘子 (0=几乎无火)
    dens *= stren;
    // UV 圆角淡出 — sv4/sv5禁圆形裁切 (尖端窄时圆mask先切两侧→双尖)
    // 轮廓已由 body+tip 收口; 底部圆裁切由 botTaper/body 承担
    if(!narrowFire){
        float2 uvEdge = vUV * 2.0 - 1.0;
        float uvEdgeY = (uvEdge.y < 0.0) ? uvEdge.y * 0.55 : uvEdge.y * 0.92;
        dens *= 1.0 - smoothstep(0.92, 1.0, length(float2(uvEdge.x, uvEdgeY)));
    }
    // 寿命后 1/4 淡出
    if(narrowFire){
        // 仅尖端→根部收缩 — 禁 fadeT 全幅透明化(镂空放大=左右分裂)
        dens *= 1.0 - smoothstep(fadeT, fadeT + 0.08, yN);
        dens *= lerp(0.35, 1.0, fadeT); // 整体渐暗但保持连通
    } else {
        dens *= fadeT;
    }
    dens = max(dens, 0.0);

    // === 焰层分离 — 内焰最亮 / 外焰较暗 / 焰心暗核 (根部, 仅颜色+温度) ===
    // 暗核限根部水滴域; 禁偏移亮环/禁dens凹坑/禁圆形UV → 不可劈裂
    float outerMix = clamp((xd - 0.55) / 0.45, 0.0, 1.0);
    float coreMix = 0.0;
    if(narrowFire){
        float coreAy = clamp(1.0 - yN / 0.28, 0.0, 1.0);
        float coreRx = 0.42 * sqrt(max(coreAy, 1e-4));
        coreMix = 1.0 - smoothstep(coreRx * 0.55, coreRx, xd);
        coreMix *= step(1e-4, coreAy);
        coreMix *= smoothstep(0.10, 0.35, vLifeRatio) * fadeT;
    }
    float tempShift = 0.0;
    if(narrowFire){
        // 仅根部暗核(coreMix²)+外缘降温 — 禁innerWarm(xd=0冷谷=尖端双尖)
        tempShift = -0.32 * coreMix * coreMix - 0.18 * outerMix;
        dens *= lerp(1.0, 0.78, outerMix);
        dens *= lerp(1.0, 0.85, clamp((xd - 0.90) / 0.10, 0.0, 1.0));
    }

    float axis = exp(-(xd*xd)*1.8);
    float temp = clamp((0.10+dens*0.85)*(0.50+0.55*(-q.y+0.1)+0.30*axis)*fHeat, 0.0, 0.92);
    if(sv==4){
        // 烛火温度场: 峰值在中下芯部 (q.y≈-0.15); 无轴心加温项(轴心升温会抵消焰心暗核)
        temp = clamp((0.12+dens*0.88)*(0.42+0.75*(1.0-abs(q.y+0.15)))*fHeat, 0.0, 0.92);
    }
    temp = clamp(temp + tempShift, 0.0, 0.95);
    float3 bb = blackbodyApprox(temp);
    if(sv==4){
        // 烛火: 内焰最亮(亮黄) / 外焰较暗(橙) / 焰心最暗(暗红芯)
        // 高温色增黄饱和 — 烛焰黄 (1.0,0.78,0.24)
        bb = lerp(lerp(float3(0.55,0.14,0.01), float3(1.0,0.72,0.22), temp),
                 float3(1.0,0.78,0.24), smoothstep(0.40, 0.85, temp));
        // 焰心暗核 (淡出时coreMix已×fadeT²早收敛)
        bb = lerp(bb, float3(0.85,0.45,0.10), coreMix * 0.58);
        // 外焰压暗 (较内焰暗)
        bb = lerp(bb, bb * 0.62, outerMix * 0.75);
    }
    else if(sv==5){
        // 喷枪火焰: 内焰最亮(亮蓝) / 外焰较暗(中蓝) / 焰心最暗(深蓝暗核)
        // 高温色增蓝饱和 — 射流亮蓝 (0.42,0.68,1.0)
        bb = lerp(lerp(float3(0.04,0.12,0.70), float3(0.22,0.52,1.0), temp),
                 float3(0.42,0.68,1.0), smoothstep(0.45, 0.90, temp));
        // 焰心暗核 (淡出时coreMix已×fadeT²早收敛)
        bb = lerp(bb, float3(0.16,0.34,0.78), coreMix * 0.58);
        // 外焰压暗 (较内焰暗)
        bb = lerp(bb, bb * 0.62, outerMix * 0.75);
    }
    else if(sv==6) bb=lerp(float3(0.9,0.35,0.05), float3(1.0,0.97,0.88), temp);
    else if(sv==7) bb=lerp(float3(0.45,0.10,0.02), float3(1.0,0.40,0.06), temp);

    float3 col = bb * (1.10 + 0.90*fInt);
    // sv4/sv5 禁 col 硬clamp — 焰层渐变由bb温度场表达, clamp会压平成实心单色
    if(sv==8) col = min(col, float3(1.10, 0.68, 0.22)); // 喷射火舌: 更高色温上限
    else if(sv==4) col *= 0.80 * lerp(0.94, 1.0, n * 0.20); // 纹理只改色, 不动密度
    else if(sv==5) col *= 0.50 * lerp(0.96, 1.0, n2 * 0.15);
    else col = min(col, float3(1.05, 0.72, 0.28) * (0.85+0.35*fInt));
    if(vAtlasColor==0) col = applyUserColor(col);
    rgb = col;
    // 强度0: alpha也随stren压低 → 几乎无火
    alpha = clamp(dens * 1.25 * vColor.a, 0.0, 0.99);
}