// ============================================================================
// [cs_physics·body/b4_aero_integrate.glsl] 朝向阻力/翻滚升力/纸片摆动/统一积分(vel+=accel)/雪flake摆飘/陨石拖尾+双层辉光/视图缩放与发射器平移跟随
// 管线位置: main()体 | 源: 原cs_physics.glsl L1452-L1736 (#2037物种分离重构, 内容逐字搬迁)
// ============================================================================
    // --- 4. 朝向相关阻力 (v3核心改进!) ---
    // 对扁平粒子: pitch≈0(平展) → 迎风面积最大 → 高阻力 → 慢速下落
    //             pitch≈π/2(竖立) → 迎风面积最小 → 低阻力 → 快速下落
    // 这个振荡产生落叶特有的"快-慢-快-慢"间歇性下落模式
    // #1699R3c: 雪flake加入扁平气动 (翻滚姿态→间歇飘落, 雪花摇曳核心)
    bool flakeFlat = (type==8u && hvPhys <= 3u && aspectOrFlat > 0.1);
    float dragK;
    if(isFlat || flakeFlat) {
        float projArea = abs(cos(pitch)); // 投影面积: 1=平展, 0=竖立
        // drag倍率: 平展=1.0, 竖立=0.12 → 终端速度比≈3:1
        float dragMulF = mix(1.0, 0.12, 1.0 - projArea*projArea);
        dragK = drag * dragMulF;
        // #1815: 纸片per-variant阻力倍率(纸巾高阻缓降/报纸低阻直坠)
        if(type==3u) dragK *= max(paperFB.z, 0.05);
    } else {
        dragK = drag;
    }
    // 冰雹/雨: 速度滑条 = 终端下落速度 (v_t=sqrt(g/dragK))
    if((type==7u || boltMeshFamP) && fallTargetPx > 1.0){
        float gAbs = max(abs(gravity), 1.0);
        dragK = gAbs / max(fallTargetPx * fallTargetPx, 100.0);
        // 压横向飘移, 冰雹要砸下来不是飘 (#1699R6f: 0.25→0.60 — 风感度保底0.30后
        // 有效0.18, 面板风横向力可感但仍显著弱于flake, 保留"冰雹直落"物理层次)
        if(type==8u){ windFactor *= 0.60; }
    }
    // v46: 昆虫/飞鸟/鱼群 靠自身动力移动, 不受空气阻力影响(活物)
    if(type!=16u && type!=5u && type!=6u)
        accel -= velDir * dragK * speed * speed;

    // #7926: 火星电弧(sv7) — 高频颤抖 (电弧沿路径抖动)
    if(type==4u && svSp4==7u){
        float jagT = time * 34.0 + seed * 0.71;
        accel.xy += vec2(perlin3D(vec3(seed*0.31, jagT, 3.7)),
                         perlin3D(vec3(seed*0.17, jagT*1.13, 9.1))) * 900.0;
    }

    // --- 5. 翻滚升力 (v4: 大幅增强!) ---
    // 翻转的叶片产生侧向气动力 → 滑翔/蛇形轨迹效果
    if((isFlat || flakeFlat) && speed > 5.0) {
        float liftC = sin(pitch) * cos(pitch) * 2.0; // [-1,1], 45°时最大
        vec2 perp = vec2(-velDir.y, velDir.x);
        // 升力系数从0.15提高到0.5, 轻粒子升力更显著
        float liftMag = speed * abs(liftC) * massInv * 0.5 * screenScale;
        liftMag *= (0.5 + min(abs(pitchVel) * 0.1, 1.0));
        accel.x += perp.x * liftMag * sign(liftC);
        accel.y += perp.y * liftMag * sign(liftC);
    }

    // #1815: 纸片附加横向摆动(swayAmp px/s², swayHz Hz, 相位per-particle)
    // — 报纸大幅左右摇曳/彩纸屑高频微颤; swayAmp=0完全不加(零回归)
    if(type==3u && paperFA.w > 0.5){
        vec2 swayDir2 = vec2(-velDir.y, velDir.x);
        float swPh3 = time * max(paperFB.x, 0.05) * 6.2831853 + seed * 6.2831853;
        accel.xy += swayDir2 * sin(swPh3) * paperFA.w * screenScale;
    }

    // === 积分 ===
    // 烟花走 fireworks-master 物理 (下方专用块), 跳过统一积分
    if(type!=13u){
        vel += accel*dt;
        // v60: 云雾(11)/烟雾(12)风场/湍流/微风/声浪全部正常作用(统一积分);
        //      失控漂移的根治在下方type块: vel.x有界clamp(平流封顶), 而非禁风力。
        // #1686: 平流封顶改为「风驱动动态上限」— 旧固定±90下, 风加速度极大
        // (风力×100×windFactor), 任何非零风1秒内把vel.x推满固定上限 →
        // 风力1~30/风感度0.1~1视觉全同速(饱和), 用户感知"参数无效"。
        // #1686b: 拉满×30(用户指示满速至少×100观感: 基准60/85→1800/2550px/s≈
        // 2屏/s, 拉满狂飙仍受上限保护不失控); drive改为per-emitter(cloudAdvDrive)。
        if(type==11u || type==12u){
            float advBase = (type==11u) ? 1800.0 : 2550.0;
            float advCap = advBase * (0.03 + 0.97 * cloudAdvDrive);
            vel.x = clamp(vel.x, -advCap, advCap);
        }
        // 冰雹/雨: 强力对齐到目标下落速度 (滑条即时可见, 非只改初速)
        // #1699 雪雹家族: hv6-9陨石=1.75×更迅疾且保留斜向弹道(不压横向);
        // #1699R3c 雪flake(hv0-3)不走对齐 — 飘落专属块(下方)负责摇摆+慢速终端
        if((type==7u || boltMeshFamP) && fallTargetPx > 1.0 && !boltStatic){
            float vyT = -fallTargetPx;   // #1699R9: 去per-particle随机域(风主"一个速度")
            if(type==8u){
                // #1699R7 姿态/坠感分化: 收敛速率分级 — 陨铁/焰星硬弹道(快收敛),
                // 熔岩核沉缓(中), 星尘飘(慢approach=轻盈悬浮感)
                float apR = (hvPhys==6u) ? 3.0 : (hvPhys==7u) ? 2.0
                          : (hvPhys==8u) ? 1.1 : 3.4;
                vel.y = mix(vel.y, -fallTargetPx*1.75, clamp(apR*dt, 0.0, 1.0));
            } else {
                vel.y = mix(vel.y, vyT, clamp(6.0*dt, 0.0, 1.0));
                vel.xz *= max(0.0, 1.0 - 2.5*dt);
            }
        }
        // 速度上限(防止异常)
        float maxSpeed = 2000.0;
        if(dot(vel,vel) > maxSpeed*maxSpeed) vel = normalize(vel)*maxSpeed;
        // #1699R3c 雪flake(hv0-3) 飘落专属: 慢终端+正弦横摆 (治"像石头砸落")
        // 雪速=面板速度滑条×0.035(fallTargetPx已乘, 默认56px/s飘逸);
        // 摆动频率1.1~1.9Hz按seed独立; 横摆幅度∝雪速(慢雪小摆/急雪大摆),
        // 叠加微升沉(空气中涡脱落语义)。
        // #1699R3d(环境参数生效): 摆动目标并入风力稳态漂移速度 —
        // 一阶环节(3.5/s)下加速度a的稳态速度=a/3.5, 面板风力/风向/湍流/
        // 微风/声浪全部经windForce以"顺风漂移+摆动叠加"生效, 不再被
        // 每帧趋近抹掉(旧版拖风力滑条雪完全无反应)。
        if(type==8u && hvPhys <= 3u && fallTargetPx > 1.0){
            float swF = 1.1 + fract(seed*0.041)*0.8;               // 摆频 1.1~1.9Hz
            // #1699R6g2(风主: 湍流晃动过于夸张): 面板湍流放大摆幅系数 1.5→0.6 —
            // 默认湍流1.0→摆幅×1.6(温和摇摆), 湍流5→×4(风暴乱舞); 滑条全范围可用
            // #1699R9b(风主: 固有摆动也要乘湍流系数!): 湍流0→摆幅0纯直落,
            // 湍流1→0.6×基础, 湍流5→3×基础(风暴乱舞); 摆幅锚回R6h的224基准
            // #1699R9c(风主调校: 湍流1→1.8x; 湍流2在3.6x仍嫌弱x3≈10.8 → 幂曲线
            // 1.8×turb^2.5 两点同时满足: 1→1.8x / 2→10.2x / 0→0纯直落, min20防失控)
            float swT = min(1.8 * pow(max(emWindTurb, 0.0), 2.5), 20.0);
            float swA = fallTargetPx * 0.5 * (0.85 + fract(seed*0.017)*0.7) * swT;
            float swPh = seed*6.2831853;
            float swX = sin(time*swF + swPh) * swA;
            float swZ = sin(time*swF*0.71 + swPh*1.3) * swA * 0.35;
            // #1699R6h(风主#8139): 坠速×4+质量关联 — 终端坠速=sqrt(g×m/drag)×14.4:
            //   mass0.1→450px/s; drag=0.03/m随质量反比→重=阻力小=快, 物理自洽
            // #1699R9(风主: 初速=终端坠速一个速度!): termV单源化=-fallTargetPx
            //   (=speedBase×0.28×vfxEFall, 与cs_emit初速同表同值) — 出生即匀速,
            //   质量滑条不再关联坠速(改管风感/摆动惯量), 速度滑条全权管坠速
            float termV = -fallTargetPx;
            float driftX = windForce.x / 1.5;                      // 风漂稳态速度
            float driftZ = windForce.z / 1.5;
            vel.x += (swX + driftX - vel.x) * min(3.5*dt, 1.0);    // 一阶趋近摆动+风漂目标
            vel.z += (swZ + driftZ - vel.z) * min(3.5*dt, 1.0);
            vel.y += (termV - vel.y) * min(1.6*dt, 1.0);           // 柔性终端速度
        }
        posPreSwim = pos;
        velStep = vel;
        pos += vel*dt;

        // #1699R7(风主#8039: 4种陨石拖尾/发光必须完全不同): per-variant 拖尾风格 —
        //   6陨铁=稀疏迸溅金属火花(40Hz 大角度散射 短命白黄)
        //   7熔岩核=熔岩滴(55Hz 大滴慢速下坠弧 长命橙红)
        //   8幽蓝星尘=连续细光带(110Hz 极小散布贴弹道 幽蓝)
        //   9金焰焰星=长彗尾(70Hz 大粒子长寿命+热浮力上飘 金色)
        if(type==8u){
            uint hvT = uint(clamp(p.typeColor.y - 82.0, 0.0, 9.0));
            if(hvT >= 6u){
                float spdT = length(vel);
                // #1699R5c: 门限回世界单位 — vs_particle L112渲染端统一×screenScale,
                // spawn端任何size/速度再乘screenScale都是双重缩放(FBO512下quad缩水47%)
                // #1699R8: 静态展台放行 (vel=0仍生成绕体迸溅火花, hugK→0贴体)
                if(spdT > 60.0 || boltStatic){
                    float trailHz, lifeLo, lifeHi, szLo, szHi, spSpread, backK, velK, dHue, alT;
                    float upDrift = 0.0;
                    if(hvT==6u){        // 陨铁: 稀疏迸溅火花
                        trailHz=40.0; lifeLo=0.25; lifeHi=0.45; szLo=12.0; szHi=26.0;
                        spSpread=95.0; backK=0.35; velK=0.10; dHue=48.0; alT=0.95;
                    } else if(hvT==7u){ // 熔岩核: 熔岩滴下坠弧
                        trailHz=55.0; lifeLo=0.70; lifeHi=1.30; szLo=22.0; szHi=42.0;
                        spSpread=45.0; backK=0.55; velK=0.50; dHue=22.0; alT=0.90;
                    } else if(hvT==8u){ // 星尘: 连续细光带
                        trailHz=110.0; lifeLo=0.35; lifeHi=0.60; szLo=14.0; szHi=24.0;
                        spSpread=10.0; backK=0.90; velK=0.30; dHue=205.0; alT=0.85;
                    } else {            // 焰星: 长彗尾+热浮力
                        trailHz=70.0; lifeLo=0.55; lifeHi=0.85; szLo=30.0; szHi=56.0;
                        spSpread=26.0; backK=0.55; velK=0.30; dHue=45.0; alT=0.90;
                        upDrift=140.0;
                    }
                    float hueT = p.typeColor.z;
                    float dHueT = (hueT < 0.0) ? dHue : hueT;   // 随机哨兵→变体主题色
                    float phT = fract(time * trailHz + float(idx) * 0.61803);
                    if(phT < trailHz * dt){
                        uint ciT;
                        if(fwAllocChild(ciT)){
                            float tickT = floor(time * trailHz);
                            float rT  = fract(sin((float(idx) + tickT) * 91.173) * 43758.5453);
                            float rT2 = fract(sin((float(idx) + tickT) * 29.771) * 123.456);
                            // 按tick回溯主体弹道精确布点 (ageT连续递增→位置连续铺满弹道)
                            float ageT = max(time - tickT / trailHz, 0.0);
                            vec3 backT = -vel / max(spdT, 1.0);
                            // #1699R8(vision: 特写"光球与岩体分离"残骸拼图真因):
                            // 固定后移backT*size*(0.45~0.70)在弹道速(500-900px/s)下读作
                            // "火焰拖尾"正确, 特写微漂(51-102px/s)下=脱离岩体90-140px的
                            // 独立火球。按速度自适应: 弹道速→1(拖尾全展开), 微漂→0(贴体)。
                            // 弹道拖尾长度仍由 -vel*ageT*backK 项承担(∝速度), 不受损
                            float hugK = smoothstep(60.0, 300.0, spdT);
                            vec3 trailPos = pos - vel * ageT * backK
                                          + backT * size * (0.45 + rT2 * 0.25) * hugK;
                            float lifeT = lifeLo + rT * (lifeHi - lifeLo);
                            Particle mt;
                            // size禁乘screenScale — vs渲染端统一乘一次(双重缩放详见R5c)
                            mt.posSize = vec4(trailPos, szLo + rT2 * (szHi - szLo));
                            // 散布: 星尘≈零散布(细光带) / 陨铁大角度迸溅
                            mt.velLife = vec4(vel * velK + vec3((rT - 0.5) * spSpread,
                                              (rT2 - 0.3) * spSpread * 0.7 + upDrift, 0.0), lifeT);
                            mt.rotation = vec4(0.0, 0.0, lifeT, rT * 1.2);
                            mt.angVel = vec4(0.0);
                            mt.typeColor = vec4(4.0, 165.0, floor(clamp(dHueT, 0.0, 360.0)) + 0.96, alT);
                            mt.extra = vec4(0.9, 0.0, 0.0, 0.0);        // extra.z=0 不占配额
                            mt.extra2 = vec4(0.0); mt.extra3 = vec4(0.0); // #1940新槽清零
                            particles[ciT] = mt;
                        }
                    }
                }
                // === 火焰包裹层: ember常驻本体位置, additive叠出辉光火球 ===
                // #1699R7 发光模型分化: 6薄橙光(45Hz×0.9-1.05, α0.25) /
                // 7强橙脉动(80Hz×1.10-1.45, α0.55) / 8幽蓝冷光(60Hz×1.15-1.35, α0.45) /
                // 9过曝金白(100Hz×1.20-1.50, α0.70) — 四种辉光频率/尺寸/亮度全不同
                // #1699R7v4: 寿命0.12-0.2s — 单颗特写下滞后≈86px/s×0.15≈13px贴体,
                // alive≈Hz×life重叠成稳定光环 (0.04s寿命=alive 2-3颗闪烁)
                float wrapHz = (hvT==6u) ? 45.0 : (hvT==7u) ? 80.0 : (hvT==8u) ? 60.0 : 100.0;
                float phW = fract(time * wrapHz + float(idx) * 0.311);
                if(phW < wrapHz * dt){
                    uint ciW;
                    if(fwAllocChild(ciW)){
                        Particle mw;
                        float rW = fract(sin((float(idx) + floor(time * wrapHz)) * 53.77) * 269.5);
                        float spdW = max(length(vel), 1.0);
                        vec3 backW = -vel / spdW;
                        float hueW = p.typeColor.z;
                        float dHueW = (hueW < 0.0) ? ((hvT==6u) ? 48.0 : (hvT==7u) ? 22.0
                                                     : (hvT==8u) ? 205.0 : 45.0) : hueW;
                        float wrapMul, wrapAl, wrapVelK, wrapLife;
                        if(hvT==6u){      wrapMul=0.95+rW*0.10; wrapAl=0.25; wrapVelK=0.92; wrapLife=0.10+rW*0.06; }
                        else if(hvT==7u){ wrapMul=1.10+rW*0.35; wrapAl=0.55; wrapVelK=0.90; wrapLife=0.12+rW*0.06; }
                        else if(hvT==8u){ wrapMul=1.15+rW*0.20; wrapAl=0.45; wrapVelK=0.94; wrapLife=0.10+rW*0.05; }
                        else {            wrapMul=1.20+rW*0.30; wrapAl=0.70; wrapVelK=0.92; wrapLife=0.14+rW*0.06; }
                        mw.posSize = vec4(pos + backW * size * 0.10, size * wrapMul);
                        mw.velLife = vec4(vel * wrapVelK, wrapLife);
                        mw.rotation = vec4(0.0);
                        mw.angVel = vec4(0.0);
                        mw.typeColor = vec4(4.0, 165.0, floor(clamp(dHueW, 0.0, 360.0)) + 0.96, wrapAl);
                        mw.extra = vec4(0.9, 0.0, 0.0, 0.0);
                        mw.extra2 = vec4(0.0); mw.extra3 = vec4(0.0); // #1940新槽清零
                        particles[ciW] = mw;
                    }
                }
                // === 外层大光晕 (#1699R7 双层包裹) — 大尺寸低α主题色光雾,
                // 与本体mesh融合成完整"燃烧团", 消除"石头+分离光球"的割裂感 ===
                {
                    float outerHz = 40.0;
                    float phO = fract(time * outerHz + float(idx) * 0.707);
                    if(phO < outerHz * dt){
                        uint ciO;
                        if(fwAllocChild(ciO)){
                            Particle mo;
                            float rO = fract(sin((float(idx) + floor(time * outerHz)) * 77.71) * 391.7);
                            float spdO = max(length(vel), 1.0);
                            vec3 backO = -vel / spdO;
                            float hueO = p.typeColor.z;
                            float dHueO = (hueO < 0.0) ? ((hvT==6u) ? 30.0 : (hvT==7u) ? 22.0
                                                         : (hvT==8u) ? 205.0 : 45.0) : hueO;
                            float oMul = (hvT==6u) ? 1.45+rO*0.35 : (hvT==7u) ? 1.70+rO*0.45
                                       : (hvT==8u) ? 1.55+rO*0.40 : 1.80+rO*0.50;
                            float oAl  = (hvT==6u) ? 0.16 : (hvT==7u) ? 0.30
                                       : (hvT==8u) ? 0.22 : 0.32;
                            mo.posSize = vec4(pos + backO * size * 0.16, size * oMul);
                            mo.velLife = vec4(vel * 0.90, 0.10 + rO * 0.06);
                            mo.rotation = vec4(0.0); mo.angVel = vec4(0.0);
                            mo.typeColor = vec4(4.0, 165.0, floor(clamp(dHueO, 0.0, 360.0)) + 0.96, oAl);
                            mo.extra = vec4(0.9, 0.0, 0.0, 0.0);
                            mo.extra2 = vec4(0.0); mo.extra3 = vec4(0.0); // #1940新槽清零
                            particles[ciO] = mo;
                        }
                    }
                }
            }
        }
    }

    // 视图跟随: 平移 + 绕图片中心缩放 (缩放漏跟会导致水花/水波相对画面偏移)
    float viewScale = uWindParams.w;
    if(abs(viewScale - 1.0) > 1e-4){
        vec2 pivot = vec2(uBoundsMin.w, uBoundsMax.w);
        pos.xy = pivot + (pos.xy - pivot) * viewScale;
        // 飞鸟速度跟图片缩放: 只缩位置不缩速度 → 缩得越小飞得越快
        if(type==5u) vel.xy *= viewScale;
        // 贴地水体尺寸随图片等比, 避免位置对齐后外观脱节
        if(type==14u || type==15u || (type==7u && p.extra.w > 0.5))
            size = clamp(size * viewScale, 2.0, 400.0);
    }
    // #7949 发射器一次性平移增量 (十字星拖动/位置滑条变化):
    // 归属本emitter的已有粒子整体平移跟随 — 而非只在新位置重新发射。
    // CPU端上传后立即清零, 每帧仅变化帧有非零值 (与图片拖动的viewDelta同帧不冲突)
    {
        int emIdSh = int(p.extra.y);
        if(emIdSh >= 0 && emIdSh < uEmitterWindCount){
            vec2 sh = emitters[emIdSh].emitShift.xy;
            if(abs(sh.x) > 1e-6 || abs(sh.y) > 1e-6){
                pos.x += sh.x;
                pos.y += sh.y;
            }
        }
    }
    pos.xy += uFrameParams.zw;

