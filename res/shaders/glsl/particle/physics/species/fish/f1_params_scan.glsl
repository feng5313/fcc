// ============================================================================
// [cs_physics·species/fish/f1_params_scan.glsl] 鱼群(type6)①: 物种表/逃离恐慌/游速透视衰减/交互强化/目标域/水域mask判定/生物网格邻域扫描/捕食状态机/速度四档 — 含cs_fish_params注入标记行(位置不可动)
// 管线位置: main()体 | 源: 原cs_physics.glsl L2368-L3030 (#2037物种分离重构, 内容逐字搬迁)
// ============================================================================

    // === #1768 鱼群真3D游动物理 — 参照飞鸟(#1749)完全重写 (风主#8324) ===
    // #1993(统一世界系, 全鱼): 水面=xy(俯视锚90°面), z=水深(负=远/深, 透视
    // 近大远小)。水平巡游=xy(航向±turnMax扇区), 上下浮潜=z(物种垂直带altF),
    // 深浅穿越=z(zUseF); 视角只属相机, 游动/出生/行为零视角代码。
    // 架构(飞鸟同构):
    //   单鱼: 前向航路点走廊(水平航向±turnMax扇区转向 + 垂直带爬升角限幅引导 +
    //         深度限幅偏移) → Reynolds arrive-seek速度匹配转向(velDes-vel)×alignK
    //   群:   恒速行进锚点(椭圆|v|无零点无折返, ω自适应=锚速峰值0.55×巡航≤成员
    //         cap1.12×永不掉队) + 锚速解析导数 + 编队槽位 + 分离力 → Reynolds移动
    //         编队控制: velDes=锚速+槽位恢复×1.6 (成员速度匹配锚速=整体随群行进)
    //   与飞鸟差异(唯一, 需求#8324): 发射位置=固定位置(mode4)且发射点在水面mask
    //   内 → 出生(cs_emit圆盘rejection)与活动范围(目标/锚点黄金收缩+软推回水)
    //   全程控制在水面mask内。
    // 鱼mesh渲染接口(VS消费, 飞鸟无此): extra.w=swimPhase尾摆相位累加器,
    //   rotation.y=beatE尾摆能量(速比^0.75×转弯响应) — VS摆幅/行波包络。
    if(type==6u){
        // 逃离大鱼后10秒内不被鼠标吸引拉回(#2033风主#9267: 30→10s; 威胁在场
        // 的实时优先级门在扫描后L2882 — 本门覆盖扫描前速度强化等早期消费者)
        if(p.extra2.x > time && p.extra2.x < time + 60.0
           && fishSteerOrbit > 1.5)
            fishSteerW = 0.0;
        vec3 basicAccelF = accel;
        // 块首位置已含本帧 pos+=vel*dt. 满格退回再减 velStep*dt, 槽位留在游动前的格子.
        vec3 posBegF = pos;
        // #1915 生物网格: 块级共享状态(扫描块产出, 统一力块/迁移块消费)
        float bioMyLen = 1.0;                           // 本鱼有效体长px(扫描块按物种表+pxS细化)
        uint  bioSpecies = 0u;                          // speciesQ: 内置fsv / 动态256+variant
        vec3  bioSepF = vec3(0.0);                      // 分离力累积(全鱼含跨发射器跨物种)
        int   bioNSame = 0;                             // 同种邻居数(头鱼选举连任门)
        float bioThreatD = 1e9;                         // 最近捕食者距离
        vec3  bioThreatDir = vec3(0.0);                 // 指向捕食者单位向量
        float bioThreatLen = 0.0;                       // 捕食者体长px
        float bioEatD = 0.0;                            // 被捕食判定距离(体长×系数)
        float bioPreyD = 1e9;                           // 最近猎物距离
        vec3  bioPreyDir = vec3(0.0);                   // 指向猎物单位向量
        float bioPreyFarD = 1e9;                        // #1929R3: hunt远场锁定猎物距离
        vec3  bioPreyFarDir = vec3(0.0);                // #1929R3: hunt追击方向
        float bioPreyFarSpd = 0.0;                      // #1929R3: 远场猎物速度模(追击期望速度挂钩)
        bool  bioThreatHunt = false;                    // #1929R3: 最近威胁info位15=捕食中
        float bioThreatChase = 0.0;                     // #1929R3: 威胁速度朝向自己程度[-1,1]
        float condT = p.typeColor.w;                    // #1929R3: 捕食状态机计时槽
                                                          // (0=未计 | >0=正前锥猎物连续
                                                          // 起点time | <0=hunt触发时刻-|v|)
        bool  bioInGrid = false;                        // 本鱼在网格域内(出域=自由态)
        uint  myCellBg = 0u;
        bool  schoolJoin = false;                       // 已入群
        bool  schoolAmHead = false;                     // 本帧自己是头鱼
        bool  schoolToHead = false;                     // 未入群, 目标=头鱼
        int   disbandSlot = -1;                         // #9275: 头鱼槽号块级镜像(迁移块受阻解散CAS消费; -1=无效)
        uint  disbandCurH = 0u;                         // #9275: 头鱼槽值块级镜像
        vec3  schoolHeadPos = vec3(0.0);
        vec3  schoolHeadVel = vec3(0.0);
        bool  schoolHaveHead = false;
        vec3  schoolHeadWp = vec3(0.0);                 // #9277: 头鱼航点世界坐标(落群/追赶目标源; 0=无效)
        int fsv = clamp(int(shapeParam + 0.5), 0, 9); // 鱼种 0..9
        // #1873R3 动态类型: own-domain变体号(0..255)与内置fsv物种表语义无关 —
        // 统一fsv=9 与VS端(动态槽段→clamp(texIdx-62,0,9)=9)及前轮type6动态槽
        // 实测观感完全一致: spScF2==SPSCALE[10]渲染体长(#9092前=2.40)/slopeMax0.50/
        // 纺锤群形; 物种差异由@LUA_INJECT:cs_fish_params注入(tankBeh表按
        // shapeParam原始变体号索引)+cs_fish_behavior角色行为承担。
        if(aliasP) fsv = 9;
        float activityF = 0.5 + seedC * 1.0;
        int emitModeF = 0;
        float crossDirXF = 1.0;
        {
            int emIdM = int(p.extra.y);
            if(emIdM >= 0 && emIdM < uEmitterWindCount){
                emitModeF = int(emitters[emIdM].extraParams.x + 0.5);
                float dxM = emitters[emIdM].dirCone.x;
                if(abs(dxM) > 0.01) crossDirXF = sign(dxM);
            }
        }
        // #1800(风主#8413-1): 洄游群(fsv9)默认行为≡逆风侧(mode3) — 有效模式
        // 单点统一: 下游鱼块全部消费fishModeF(出生域/恒向穿越/wrap/消亡拦截/
        // 恒速钳/软推豁免/位置钳豁免/oob), 不再散布||fsv==9补丁(旧补丁漏掉
        // mode4圆钳/消亡力拦截等=行为parity缺口)。唯一差异=行进方向源:
        // mode3=dirCone.xy(逆水波风向), fsv9=windEnv.xy(自身面板风向, 顺风)
        // #1873 鱼缸: fsv9洄游判定用原始shapeParam(变体0-15) — 旧fsv钳9会把
        // 动态变体10-15误判成洄游群(恒向+编队雁阵); 内置表索引仍用钳9的fsv
        // #1873R3: 动态类型own-domain v9=真实物种槽豁免洄游模式
        int fishModeF = (int(shapeParam + 0.5) == 9 && !aliasP) ? 3 : emitModeF;

        // 游动不读视角, 也不按锚角拆轴. 俯视 Z=水深, 侧视 Y=水深, 只在水面 mask、鼠标射线和渲染旋转里用视角.

        // === 鱼种游动特征参数 (飞鸟十参数制同构) ===
        // maxSpd/seekF: 巡航速度/转向刚度 | turnMax: 航路点扇区半角(rad)
        // legPer: 航段周期(s) | altF: 垂直活动带(-1低~+1高) | zUse: 纵深穿越幅度
        // bankG: 转弯倾斜增益 | flock: 0=单鱼 1=群
        float maxSpdF, seekFF, turnMaxF, legPerF, altF, zUseF, bankGF, flockF;
        // #1873R11: 鱼缸Lua注入hook扩展参数通道(fish.lua CS_PARAMS_BODY写入)
        //   fishCruiseF=物种巡航速度(1080域): 摆频摆幅vCr基准/ram ventilation
        //   判据/交互速度地板共用 — 内置鱼群10类的巡航=vCr表本就同源零变化;
        //   fishHzF=物种尾摆频率: 内置fsv表只覆盖内置10类(鱼缸alias后恒fsv9
        //   →恒2.0Hz), 36物种anim.swimHz(1.2~4.6Hz,与体长负相关)经此直达
        //   CS相位累加器(与VS effHzV/FS sk1.x同源, 旧=频率域三端脱钩)。
        //   0=未设置 → 内置鱼群全走原逻辑零回归。
        //   fishIdleK=#1873R18 idle状态导出(0=游动/1=悬停): cs_fish_params
        //   注入体计算, cs_fish_behavior注入体frzY冻结yaw消费(注入体作用域
        //   隔离, 必须经此main级声明传递); 内置鱼恒0。
        float fishCruiseF = 0.0, fishHzF = 0.0, fishIdleK = 0.0;
        // #1929(槽位化空间管理): fishBioLenF=精确渲染全长px(cs_fish_params注入
        // 按VS同源链计算: 2.271×sizeK×cm×scaleOf×个体方差×szLive/10×pxS —
        // 旧近似size×spScale×1.75对动态鱼低估~3倍, 槽位/分离/体型判定全失准)。
        // 0=未设置 → 内置鱼群走旧近似链零回归。
        // #2011: fishFlockF群游权重通道废除 — 动态flock种直接flockF=1走
        // isSchool默认群游(头鱼领航+槽位), boids邻域力消费块已删。
        float fishBioLenF = 0.0;
        // 逃离系数: 内置鱼按fsv给默认, 鱼缸注入按物种表覆盖.
        // fishEscStyle: 1疾游 2减速回游 3急转. fishLen1080>0走体长爆发公式.
        float fishEscK = 1.8, fishEscStyle = 2.0, fishEscT = 2.2;
        float fishLen1080 = 0.0, fishSzRatio = 1.0, fishCruiseRaw = 0.0;
        // #1768R2: legPer缩短~35%(航段频更新=y/z带目标常换, 参照鸟短航段)+
        //          zUse↑(深度穿越幅度增大)
        // #1784(风主)重构物种表: 5单鱼(小鱼/大鱼/红金锦鲤/鲑鱼)+5鱼群
        // (小鱼群/大鱼群/锦鲤群/鲑鱼群/洄游群 — 洄游群flock0走mode3恒向行为)
        if(fsv==0){            // 小鱼: 快而碎, 频繁小转向
            maxSpdF=90.0+activityF*25.0; seekFF=450.0; turnMaxF=0.55; legPerF=2.2+fract(seed*0.371)*1.4; altF=0.0;  zUseF=0.55; bankGF=1.0; flockF=0.0;
        } else if(fsv==1){     // 大鱼: 稳重巡航, 大回环慢转
            maxSpdF=60.0+activityF*18.0; seekFF=380.0; turnMaxF=0.42; legPerF=4.0+fract(seed*0.371)*4.0;  altF=0.0;  zUseF=0.50; bankGF=1.0; flockF=0.0;
        } else if(fsv==2 || fsv==3){ // 红锦鲤/金锦鲤: 悠缓漫游, 偶发上浮
            // #2019(风主#9150): 锦鲤游速加倍 38+10a→76+20a (vfxF游速倍率默认1不动)
            maxSpdF=76.0+activityF*20.0; seekFF=300.0; turnMaxF=0.40; legPerF=5.0+fract(seed*0.371)*4.0;  altF=-0.2; zUseF=0.45; bankGF=0.9; flockF=0.0;
        } else if(fsv==4){     // 鲑鱼: 巡航+周期冲刺
            maxSpdF=70.0+activityF*20.0; seekFF=420.0; turnMaxF=0.50; legPerF=3.0+fract(seed*0.371)*2.5;  altF=0.0;  zUseF=0.50; bankGF=1.0; flockF=0.0;
        } else if(fsv==5){     // 小鱼群: 密集饵球急转
            // #1869(风主): 小鱼速度×0.66 — 旧120+30act过于夸张(全场最快最躁)
            maxSpdF=(120.0+activityF*30.0)*0.66; seekFF=550.0; turnMaxF=0.70; legPerF=2.0+fract(seed*0.371)*1.5; altF=0.0;  zUseF=0.50; bankGF=1.2; flockF=1.0;
        } else if(fsv==6){     // 大鱼群: 松散纺锤洄游
            maxSpdF=95.0+activityF*20.0; seekFF=450.0; turnMaxF=0.60; legPerF=2.5+fract(seed*0.371)*1.5; altF=0.0;  zUseF=0.45; bankGF=1.1; flockF=1.0;
        } else if(fsv==7){     // 锦鲤群: 缓游聚团, 悠然巡游
            // #2019(风主#9150): 锦鲤游速加倍 45+12a→90+24a
            maxSpdF=90.0+activityF*24.0; seekFF=320.0; turnMaxF=0.40; legPerF=4.5+fract(seed*0.371)*3.0; altF=-0.1; zUseF=0.45; bankGF=0.9; flockF=1.0;
        } else if(fsv==8){     // 鲑鱼群: 纺锤编队巡航冲刺
            maxSpdF=88.0+activityF*22.0; seekFF=430.0; turnMaxF=0.55; legPerF=2.8+fract(seed*0.371)*2.0; altF=0.0;  zUseF=0.50; bankGF=1.1; flockF=1.0;
        } else {               // 9洄游群: 鲑鱼洄游 — 单向恒向(方向=粒子风向, mode3行为强制)
            maxSpdF=75.0+activityF*20.0; seekFF=420.0; turnMaxF=0.50; legPerF=3.0+fract(seed*0.371)*2.5; altF=0.0;  zUseF=0.50; bankGF=1.0; flockF=0.0;
        }
        if(fsv == 0 || fsv == 5){ fishEscStyle = 3.0; fishEscK = 2.2; fishEscT = 1.4; }
        else if(fsv == 4 || fsv == 8){ fishEscStyle = 1.0; fishEscK = 2.0; fishEscT = 2.6; }
        else if(fsv == 2 || fsv == 3 || fsv == 7){ fishEscK = 1.5; fishEscT = 2.8; }
        fishCruiseRaw = maxSpdF;
        // 鱼缸注入可写. 游动不读这两个量.
        float camPitchAngF = 0.0;
        float viewCosF = 1.0;
        // #1873 鱼缸: Lua注入钩子 — 物种表覆盖入口(fvidx 10-15动态变体的
        // 行为参数重定义: maxSpdF/seekFF/turnMaxF/legPerF/altF/zUseF/bankGF/flockF
        // 均可直接重新赋值; fishModeF=fsv9洄游映射亦在此后可改)。
        // 作用域: 上述8参数 + fsv/emitModeF/fishModeF/activityF/pxS + emitters SSBO。
        // @LUA_INJECT:cs_fish_params

        // 鱼群/鱼缸共用: 胆怯、逃离余波、急转、吸引游离、大鱼驱离抬速.
        // 鱼缸注入只写 fishEsc*/fishLen1080/fishCruiseRaw, 算法在这里.
        {
            float cruiseRef = (fishCruiseF > 1.0) ? fishCruiseF : maxSpdF;
            bool repelS = (fishSteerW > 0.001 && fishSteerOrbit < 1.5);
            float flockS = flockF;   // #2011: fishFlockF通道废除, 群游种flockF=1
            // 驱离转向刚度保持引擎原值(×(1+9w)). 胆怯只进惊慌和冲刺, 不把转弯磨慢.
            float fearS = 1.0;
            if(repelS){
                fearS = clamp(1.35 - cruiseRef / 120.0, 0.30, 1.15)
                      * ((flockS > 0.05) ? 1.12 : 1.0)
                      * (1.0 + fishIdleK * 0.45)
                      * (0.70 + 0.60 * fract(seed * 0.371));
            }
            float indS = 0.85 + 0.35 * fract(sin(seed * 91.17) * 43758.55);
            float panicS = clamp(p.extra2.y, 0.0, 1.0);
            float decS = dt / max(fishEscT * (0.8 + 0.4 * indS), 0.5);
            if(!repelS) decS *= 2.5;
            panicS = max(panicS - decS, 0.0);
            if(repelS) panicS = max(panicS, min(fishSteerW * clamp(fearS, 0.55, 1.25), 0.98));
            p.extra2.y = panicS;
            fishIdleK *= 1.0 - smoothstep(0.03, 0.25, panicS);
            if(repelS || panicS > 0.001){
                if(fishLen1080 > 1.0){
                    float baseE = maxSpdF;
                    float cycE = floor(time / max(legPerF, 0.1));
                    float epE = 0.90 + 0.30
                        * fract(sin(cycE * 53.77 + seed * 91.73) * 43758.55);
                    float vmaxE = cruiseRef * fishEscK * 2.0 * indS * epE * fishSzRatio;
                    vmaxE = min(vmaxE, 6.0 * fishLen1080);
                    vmaxE = max(vmaxE, baseE);
                    float rampE = smoothstep(0.05, 0.75, fishSteerW);
                    float postE = (fishEscStyle < 1.5) ? panicS
                                : (fishEscStyle < 2.5) ? panicS * panicS * sqrt(panicS)
                                                       : panicS * sqrt(panicS);
                    float vE = baseE + (vmaxE - baseE) * max(rampE, postE);
                    float flyE = uTypeBuoyancy[4].w;
                    int emE = int(p.extra.y);
                    if(emE >= 0 && emE < uEmitterWindCount)
                        flyE = emitters[emE].emitParams.w;
                    flyE = clamp(flyE, 0.0, 3.0);
                    vE /= max(flyE * (repelS ? (1.0 + 1.2 * fishSteerW) : 1.0), 0.05);
                    maxSpdF = max(maxSpdF, vE);
                    if(repelS) fishCruiseF = 1.0;
                } else {
                    maxSpdF *= mix(1.0, 1.0 + 0.5 * fishEscK, panicS);
                }
                if(fishEscStyle > 2.5 && panicS > 0.02 && fishSteerW < 0.3){
                    float zE = smoothstep(0.05, 0.45, panicS);
                    legPerF *= mix(1.0, 0.32, zE);
                    turnMaxF = min(turnMaxF * mix(1.0, 1.9, zE), 1.25);
                }
            }
            float r8tS = p.extra3.w;
            if(r8tS > 0.0 && time - r8tS < 0.5){
                float kR8S = 1.8 - 0.8 * clamp((time - r8tS) / 0.5, 0.0, 1.0);
                float baseCS = (fishCruiseF > 1.0) ? fishCruiseF : cruiseRef;
                maxSpdF = max(maxSpdF, kR8S * baseCS);
            }
            // (#1993: R14游离状态机随鱼缸双轨删除 — 哨兵fishMouseW3恒false,
            //  全鱼交互统一2D穿掠-回转路径, fishO3由检测端hash块供给)
            if(aliasP)
                p.extra2.z = max(maxSpdF, 1.0);
        }

        // 游速倍率 vfxF: per-emitter (emitParams.w), 无归属回退 uTypeBuoyancy[4].w
        float flyMulF = 1.0;
        {
            int emIdFf = int(p.extra.y);
            float vfxFf = uTypeBuoyancy[4].w;
            if(emIdFf >= 0 && emIdFf < uEmitterWindCount)
                vfxFf = emitters[emIdFf].emitParams.w;
            flyMulF = clamp(vfxFf, 0.0, 3.0);
        }
        // Reynolds转向增益 (飞鸟同款: seekF×0.005, 速率参数不随flyMul/pxS缩放 —
        // 慢动作时转向仍敏捷才是活鱼)
        // #1778R6: 废R5驱离期alignKF×8 — 高刚度把成员瞬间拽向velDes(锚点+
        // 槽位), 与转向偏转打架=驱离期全群挤向锚点一小团根因; 转向全部由
        // 目标/cruiseDir偏转承担(偏转已含在velDes里, 常规刚度自然跟随)。
        // ★#2029(风主#9236): 0.005→0.010 转弯刚度×2(耗时减半) — 常规巡游
        // 转向ω≈alignKF(rad/s)是瓶颈(低于ω物理上限), 内置10种+鱼缸注入
        // (seekFF=b0.y)全鱼同源生效; 交互期×(1+9w)同基放大, kGuard 0.85
        // 守卫保发散安全。
        float alignKF = seekFF * 0.010;
        // 巡航按图片/FBO尺度 (1080 为 1): ImageArea缩小时不相对图面游太快
        float pxS = max(screenScale, 0.05);
        maxSpdF *= flyMulF * pxS;

        // #1784R6(风主): 水波透视游速衰减(上慢下快) — 图片底部正常速度,
        // 图片顶部×(1-T)线性过渡(T=水波slot「透视效果」vfxE, 鱼无独立透视滑条
        // 复用水波)。maxSpdF是全部速度统一源(mode3锚速/前速/seek/钳制/
        // vminF(L2475从maxSpdF派生)全消费它) → 一处乘全链生效。
        // #2007(风主#9113③承接): 全mode通用化 — 删mode3/4门, 全图(0)/顶部(1)/
        // 底部(2)/逆风侧(3)/固定位置(4)/全屏(5)一律同式同门; 语义只适用水面mask
        // 情况(uFishPerspT>0需水波激活, 域=mask矩形优先), 延用#1784R6鱼群已实现
        // 机制零新逻辑, 与VS渲染透视(#1805 fishWaterF单一门 sizeMul上小下大)
        // 观感同向协调。
        // #1786(风主#8390"鱼群鼠标交互失效, 参照飞鸟修复"): 鼠标交互激活期
        // (fishSteerW>0)豁免T衰减 — maxSpdF同时是转向seek的动力源(velDes=
        // seekDir×maxSpdF, 差值控制加速度∝它), 鱼群默认位置图上部(t01≈0.8)
        // ×T后速度仅剩44%~20% → 鼠标驱散/吸引的转向动力同步衰减=几乎无响应
        // 观感; 飞鸟交互力直推accel独立于巡航速度恒生效。交互期恢复全速,
        // 驶出影响域(fishSteerW归零)自然回落透视减速 — 透视观感与交互灵敏兼得。
        if(fishSteerW <= 0.001){
            if(uFishPerspT > 0.001){
                // 域=活动区y范围: mask激活用mask矩形(hw>0.5双保险防默认值0.5误判),
                // 否则emitter盒(posShape.y±sizeDir.y*0.5), 越界兜底全速
                float vTop, vBot;
                if(uWaterMaskActive > 0.5 && uFishMaskRect.z > 0.5){
                    vTop = uFishMaskRect.y + uFishMaskRect.w;   // 鱼域y上(L155)
                    vBot = uFishMaskRect.y - uFishMaskRect.w;
                } else {
                    int emIdPt = int(p.extra.y);
                    if(emIdPt >= 0 && emIdPt < uEmitterWindCount){
                        vTop = emitters[emIdPt].posShape.y + emitters[emIdPt].sizeDir.y*0.5;
                        vBot = emitters[emIdPt].posShape.y - emitters[emIdPt].sizeDir.y*0.5;
                    } else { vTop = 1.0; vBot = 0.0; }
                }
                float t01 = clamp((pos.y - vBot) / max(vTop - vBot, 1.0), 0.0, 1.0);
                // #1805(风主#8422"毫无透视效果"): 参考域改水域纵向范围 — t01
                // (图底0/图顶1)按水域v区间[uFishPerspSpan.y=水底v, .x=水顶v]
                // 重映射为水域内满量程(水顶=1最慢/水底=0全速); 全图水域
                // [0,1]≡旧图片高度语义零变化; 与VS上小下大同一参考域。
                float sT01 = clamp((t01 - (1.0 - uFishPerspSpan.y))
                                 / max(uFishPerspSpan.y - uFishPerspSpan.x,
                                       0.001), 0.0, 1.0);
                maxSpdF *= 1.0 - uFishPerspT * sT01;
            }
        }
        // #9161: 交互强化(下方L2473块×2.2)前的巡航基准 — turnSeekF信任门
        // 消费(交互期速度比被强化稀释=激励磨平); 含flyMul/pxS/透视衰减,
        // 非交互期≡maxSpdF零变化。
        float cruiseBaseF = max(maxSpdF, 1.0);

        // #1786R2b(风主#8390"参照飞鸟, 效果要明显" + "行为驱动, 禁硬推"):
        // 鼠标交互**行为强化** — 期望速度+转向刚度随交互激活度(fishSteerW
        // =falloff 0~1)提升: ①maxSpdF是期望速度/锚速/vmin/上限统一源(seek
        // 平滑趋近=行为目标级, 非速度硬改; 逃逸/绕行最高×1.8巡航=受惊加速
        // 观感立竿见影); ②alignKF转向刚度+100%=快速摆尾掉头(R2直推实测
        // 出水面mask+离心甩散+R3倒退同源, 全废; 行为驱动目标方向经下方
        // 黄金收缩恒在水内=驱散永不推出水面)。驶出影响域steerW归零, 期望
        // 速度/刚度自然回落(行为参数, 非渐涨源)。
        // #1790R4(风主#8396/#8400/#8403): ①驱离/点击散开"100ms内完成摆尾转向
        // 和加速" — 纯行为驱动(seek力): 刚度×(1+9·w)(τ≈36~67ms)+速度: 驱离
        // ×(1+1.2w)≈×2.2巡航(≈飞鸟驱离量级); 吸引穿掠×(1+0.4w)=×1.4巡航
        // (抢食冲刺)。②吸引回转段(orb=1): 速度×0.80+刚度×2.5 = 抢食C-start
        // 爆发急转(0.3~0.5s完成掉头, 快速大幅度摆尾由尾摆链turnNavF→beatE
        // 承载)。③mode3/fsv9洄游恒速豁免速度调制(恒速钳瞬时归一=段切换
        // 一帧急刹)。④dt守卫: 显式欧拉K·dt≤0.85(warmup dt=1/8发散防护)。
        if(fishSteerW > 0.001){
            bool atrF = fishSteerOrbit > 1.5;                  // 吸引语义
            // #2033: 吸引"回转段"=航点状态机③绕行相(extra3.y>2.5) — 旧orbA
            // 连续场转身权重已随目标偏转废除
            float orbF = atrF ? ((p.extra3.y > 2.5) ? 1.0 : 0.0)
                              : fishSteerOrbit;
            if(fishModeF == 3) orbF = 0.0;             // 洄游恒速豁免
            // #1873R9d(风主钦定终版): ①**驱散绝不降速** — 纯加速×(1+1.2w),
            // orbF(转身权重)零参与(旧版喂进0.80端点=驱散反降速, "接近降速
            // →落噪声带→俯仰抖"元凶), 满刚度(1+9w)果断转身逃离;
            // ②**吸引穿掠×(1+0.4w)加速, 回转段×0.80绕行减速保留**(回转=
            // 鱼自身绕行行为, 减速是绕行物理合理性)。
            maxSpdF *= atrF ? mix(1.0 + 0.4 * fishSteerW, 0.80, orbF)
                            : (1.0 + 1.2 * fishSteerW);
            // #1873R11(风主"慢速鱼鼠标交互时也要加速"): 交互速度地板 —
            // 乘法强化对慢鱼(神仙34px/s)只到48px/s仍然慢; 慢速鱼是"不爱
            // 快游"不是"不会快游": 交互期期望速度下限=max(巡航×2.6,
            // 110px/s@1080) — 神仙交互冲至88~110(惊觉逃窜/抢食冲刺量级),
            // 快鱼(蓝枪150×2.2=330)远高于地板不受影响。吸引回转段(orbF
            // ≥0.5绕行展示)豁免 — 绕行求偶本就慢速优雅。fishCruiseF未
            // 设置(内置鱼群)=纯乘法零变化。
            if(fishCruiseF > 1.0 && (!atrF || orbF < 0.5)){
                float spdFloorF = fishCruiseF * flyMulF * pxS;
                maxSpdF = max(maxSpdF, max(spdFloorF * 2.6, 110.0 * pxS));
            }
            // 刚度: 驱散满刚度(1+9w)果断转身逃离(orbF零参与); 吸引回转段
            // #8854R12b(风主#8857 R12复测"无改善+范围变大"): 5.0→3.0 —
            // 高刚度对摆动目标过冲震荡(方向场已重构连续, 3.0果断不过冲)。
            if(atrF) alignKF *= 1.0 + mix(9.0 * fishSteerW, 3.0, orbF);
            else     alignKF *= 1.0 + 9.0 * fishSteerW;
            float kGuard = alignKF * dt;
            if(kGuard > 0.85) alignKF = 0.85 / max(dt, 1e-4);
        }

        // === 特写静态 (auto-test特写API专用, 生产恒0) ===
        // w∈(0.5,1.5]=单鱼静态锁定(速度冻结+头朝屏幕右侧影); w>1.5=群showcase
        // (锚点冻结域心, 编队槽位围绕展示 — 成员可见不堆叠)
        bool fishStatic = false;
        bool schoolShow = false;
        {
            float cvwF = 0.0;
            int emIdCs = int(p.extra.y);
            if(emIdCs >= 0 && emIdCs < uEmitterWindCount)
                cvwF = emitters[emIdCs].viewParams.w;
            fishStatic = (cvwF > 0.5) && (cvwF <= 1.5);
            schoolShow = (cvwF > 1.5);
        }

        // === 目标域 (飞鸟同构) ===
        // #1993(统一世界系): 域=世界系水域盒(x/y=水面, z=水深带), 不按视角/
        // 类型改轴 — z层分布由wpZhabit习性带承载(原#1873鱼缸z域轴向扩展
        // 随双轨删除)。
        vec3 boundsCnF = (uBoundsMin.xyz + uBoundsMax.xyz) * 0.5;
        vec3 boundsExtF = (uBoundsMax.xyz - uBoundsMin.xyz) * 0.4;
        // 顶部/底部: 游动范围=发射盒
        if(fishModeF==1 || fishModeF==2){
            int emIdB = int(p.extra.y);
            if(emIdB >= 0 && emIdB < uEmitterWindCount){
                boundsCnF = emitters[emIdB].posShape.xyz;
                boundsExtF = emitters[emIdB].sizeDir.xyz * 0.5;
            }
        }
        // 固定位置+半径 — 游动活动范围=位置圆盘 (半径==0 → 全图域)
        // #1768R2: z=独立深度带 max(esz.z, 220px) — xy域=水面活动区(小圆盘),
        // z=水下纵深(鱼自由上下游深, 近大远小穿越; 旧60px下限=深度变化不可见)
        // #1778R5(风主#8346-3): 活动域=位置(x,y)+半径的**圆** — sizeX/Y语义
        // 统一为半径(与UI圈/cs_emit出生盘一致, 原各自×0.5=半半径错位);
        // xy取内接方0.7071×r(目标生成恒在圆内, 位置圆钳用全径r见域钳块);
        // r==0(esz全0) → 不覆盖bounds=全局域(出生点(x,y)单点, 活动范围全图)
        if(fishModeF==4){
            int emIdB = int(p.extra.y);
            if(emIdB >= 0 && emIdB < uEmitterWindCount){
                vec3 esz = emitters[emIdB].sizeDir.xyz;
                if(max(esz.x, max(esz.y, esz.z * 2.0)) > 0.5){
                    boundsCnF = emitters[emIdB].posShape.xyz;
                    boundsExtF = vec3(max(esz.x, 60.0*pxS) * 0.7071,
                                      max(esz.y, 60.0*pxS) * 0.7071,
                                      max(esz.z * 0.5, 220.0*pxS));
                }
            }
        }

        // === #1768 水面mask限定 (与飞鸟唯一差异, 需求#8324) ===
        // 发射位置=固定位置(mode4)/逆风侧(mode3) 且 发射点在水面mask内 →
        // 活动范围控制在水内: 目标/群锚点黄金收缩(下方) + 位置软推+法向反弹
        // 兜底; 出生rejection在cs_emit。#1776(#8343): mode3逆风穿越水面时
        // 同样钳制 — 目标落在岸上即黄金收缩回水内=沿水道穿越
        // #1778(风主#8346需求3): 底部(mode2)也须限制在水内; mode3发射器
        // posShape在图外(水面mask=0) → 旧"发射点在水内"判定对mode3恒false
        // =#1776写入形同虚设! 改为行进路径多点采样(图中心/半程/全程)任一在水内
        bool inWaterF = false;
        {
            int emIdWm = int(p.extra.y);
            if(uWaterMaskActive > 0.5 && emIdWm >= 0 && emIdWm < uEmitterWindCount){
                if(fishModeF == 4 || fishModeF == 0 || fishModeF == 1 ||
                   fishModeF == 2 || fishModeF == 5){
                    // #1955(风主"水面mask对鱼群出生/活动范围限制失效"): 全盒域类
                    // 发射器(0全图/1顶/2底/4固定圆盘/5全屏FS)mask激活即水域约束
                    // (inWaterF=true) — 出生端已保证水内出生(盒/盘内rejection+
                    // 全败不出生), 存量鱼必为水内鱼。点采样(旧mode4中心+0.7半径
                    // 5点/mode0/1无探针)无法覆盖任意发射域∩水几何 — w.jpg实测:
                    // 窄水带(水洼21px高/河48px宽)与圆盘交叠恰好避开5采样点→
                    // inWaterF=false→软推/锚点水内化/目标钳制全部旁路=96%鱼水外
                    // 自由游。语义统一"mask存在=约束"(风主#8413-4语义升级);
                    // mode3保留行进线9点探针(横穿语义)。mode5(全屏FS)由
                    // #1955"出生点必须先检测mask"并入(FS侧mask同步后同链生效)。
                    inWaterF = true;
                } else if(fishModeF == 3){
                    // 逆风侧/洄游群: 沿行进向穿水面矩形中心线的9点采样 —
                    // #1778R7(风主#8358"风170°穿mask/出生mask外"根治): 旧3点
                    // (图中心/0.55/1.0×半对角)采样域=uCollision(RT 1024)半对角
                    // 且点稀疏 → 斜风/陡岸线图(水面线在中下)三点全落岸/图外
                    // → inWaterF恒false=整个水域机制(转向/钳制/软推/重生)失效!
                    // 新: 矩形中心±行进向×矩形半对角, 9点均匀, 任一水内即启用。
                    // #1784: fsv9洄游群行进向=粒子风向windEnv(顺风), mode3=逆风dirCone
                    // #1800: fsv9方向链与恒向块同源(windEnv→dirCone=CPU自身风向
                    // 单位), 风力=0时不再水平兜底探错方向(探测/行进脱节)
                    vec2 dwC2 = emitters[emIdWm].dirCone.xy;
                    if(fsv == 9
                       && dot(emitters[emIdWm].windEnv.xy,
                              emitters[emIdWm].windEnv.xy) > 0.01)
                        dwC2 = emitters[emIdWm].windEnv.xy;
                    if(dot(dwC2, dwC2) > 0.01) dwC2 = normalize(dwC2);
                    else dwC2 = vec2(crossDirXF, 0.0);
                    // #1778R19: 矩形鱼域坐标单源(uFishMaskRect) — 旧世界域
                    // center换算在缩放/图心偏移下错位(九点探针采错域=水域
                    // 机制整体失效=游出mask的连带根因之一)
                    vec2 rc3 = uFishMaskRect.xy;
                    float rd3 = length(uFishMaskRect.zw);
                    for(int kS3 = 0; kS3 < 9; kS3++){
                        float tS3 = (float(kS3) / 8.0 * 2.0 - 1.0) * rd3;
                        if(waterMaskAt(rc3 + dwC2 * tS3) > 0.5){
                            inWaterF = true;
                            break;
                        }
                    }
                }
            }
        }

        // === 目标生成 ===
        vec3 targetF;
        vec3 anchorF = vec3(0.0);
        vec3 anchorVelF = vec3(0.0);   // 群锚速(解析导数) — 移动编队控制用
        // #1778R16(风主"出生和活动范围远小于mask范围"根治): 逆风侧=模拟洄游
        // — 撤销编队: 旧群锚+槽位把全种群捆成±3×spacing(~百px)小团, 槽位seek
        // 把任意出生位置的鱼秒拖进编队=出生/活动范围观感塌缩 vs mask全水域。
        // 洄游语义=分布式种群: 每鱼独立恒向巡游(mode3单鱼target=pos+cruise
        // ×10000), 出生全水域均匀采样(cs_emit R12b), 种群沿各自洄游线铺满
        // 水面mask, 触岸切向滑行(R15)。
        // #1784: fsv9洄游群恒走单鱼分布式洄游(fishModeF=3经flock0+恒向块双保证)
        // — 群锚+槽位会把种群捆成小团, 与洄游"铺满水域各自洄游线"语义冲突
        bool isSchool = (flockF > 0.5) && !(fishModeF == 3 && !schoolShow);
        int memberN = 0;
        float memberFF = 0.0;
        float spacing = 26.0 * pxS;
        float flockSeed = float(int(p.extra.y) >= 0 ? int(p.extra.y) : 0);

        // === #1915 生物网格邻域扫描 — 空间管理系统的行为力数据源 ===
        // 单次遍历格子邻域(轴向范围按查询半径自适应: 小鱼3³格/大鱼最多9³格内
        // clamp到4), 同时收集: ①分离力(跨发射器跨物种=防重叠, 替换旧O(N²)扫描)
        // ②同种邻居计数(头鱼选举) ③槽位悬殊判定的捕食者/最近猎物(追逐/躲避)。
        // 网格槽位由迁移块(块尾)增量维护; 死槽(id指向死粒子)按velLife.w跳过。
        // #1929: 体型互判体长连续比(≥uBioGrid.z倍, #2033风主钦定2.0) — bioShapeOf(lenPx)
        // 派生理论槽位, 与len连续比值语义等价但与占用格数解耦(量化稳定)。
        int bioMySlots = 1;                              // #1929: 自身理论总槽位
        int bioThreatSlots = 0;                          // #1929: 最近捕食者槽位
        if(uBioGrid.x > 0.5){
            float spScBg = (fsv == 0 || fsv == 5) ? 1.00
                          : (fsv == 1 || fsv == 6) ? 3.00
                          : (fsv == 4 || fsv == 8 || fsv == 9) ? 4.00 : 5.00;
            bioMyLen = (fishBioLenF > 0.0) ? fishBioLenF
                     : max(size * spScBg * 1.75 * pxS, 1.0);
            bioMySlots = bioTotalOf(bioMyLen);
            bioSpecies = aliasP ? (256u + uint(clamp(shapeParam, 0.0, 255.0)))
                                : uint(fsv);
            bioInGrid = bioCellOf(pos, myCellBg);
            if(bioInGrid){
                vec3 cellSzBg = max((uBioGridMax - uBioGridMin) / 64.0, vec3(1e-4));
                // #1929R3: 本鱼体轴朝向(与迁移块fwdBg同源: heading-first头≡运动方向,
                // 低速fallback +x) — prey前锥判定基准
                vec3 fwdMeBg = (length(vel) > 1.0) ? normalize(vel) : vec3(1.0, 0.0, 0.0);
                float sepRMax = max(bioMyLen * 0.875, 12.0 * pxS);  // 与旧sep同尺度
                float perR = max(2.2 * bioMyLen, sepRMax);          // 捕食感知半径(体长比例)
                // #1929: 威胁感知半径独立放大 — 精确len链后小鱼bioMyLen≈0.5格,
                // 旧2.2×len感知过窄(x向≤2格), 槽位悬殊大鱼常在邻域外=小鱼
                // 逃离失效实测根因(背离率44%≈随机/速度零分化)。侧线预警语义:
                // ≥3×身长且≥90pxS下限。
                // #1991: 240pxS→90pxS — 生态不变式"猎物警觉半径<捕食者突击圈"
                // (trigR=max(2格,2.2×len), 大鱼len52.5: 115px): 否则小鱼永远先
                // 于进锥散开=大鱼前锥真空→hunt"连续1s"永不满足→捕食行为灭绝。
                // 跨尺度: 90pxS<115✓ / 4K 180pxS<231✓。
                float threatR = max(3.0 * bioMyLen, 90.0 * pxS);
                float rQ = max(sepRMax, max(perR, threatR));
                // #1991: nAx上限按轴分离 — 旧三轴同钳1..5在z轴格子薄时
                // (域厚/64实测23.75px) z向覆盖仅±5格=±118px<threat感知半径
                // (90~180pxS): 两群z分离后大鱼在感知圈内却在格子遍历盲区
                // =跨种互判数据饥饿(三症状直接根因)。z放宽到17(±404px),
                // xy保持5。
                ivec3 nAx = clamp(ivec3(vec3(rQ) / cellSzBg) + ivec3(1),
                                  ivec3(1), ivec3(5, 5, 17));
                ivec3 ccBg = ivec3(int(myCellBg & 63u),
                                   int((myCellBg >> 6u) & 63u),
                                   int((myCellBg >> 12u) & 63u));
                for(int dz = -nAx.z; dz <= nAx.z; dz++)
                for(int dy = -nAx.y; dy <= nAx.y; dy++)
                for(int dx = -nAx.x; dx <= nAx.x; dx++){
                    ivec3 ncBg = ccBg + ivec3(dx, dy, dz);
                    if(any(lessThan(ncBg, ivec3(0))) || any(greaterThanEqual(ncBg, ivec3(BIO_DIM))))
                        continue;
                    uint nciBg = uint(ncBg.x) + 64u * (uint(ncBg.y) + 64u * uint(ncBg.z));
                    uvec4 nidsBg = bioCells[nciBg].ids;
                    uvec4 ninfBg = bioCells[nciBg].info;
                    for(int sBg = 0; sBg < 4; sBg++){
                        uint idBg = nidsBg[sBg];
                        if(idBg == 0u || idBg == idx + 1u) continue;
                        Particle qBg = particles[idBg - 1u];
                        if(qBg.velLife.w <= 0.0) continue;
                        float nLenBg = bioInfoLen(ninfBg[sBg]);
                        if(nLenBg < 1.0) nLenBg = max(qBg.posSize.w * 1.75 * pxS, 1.0); // info缺失兜底
                        vec3 dqBg = qBg.posSize.xyz - pos;
                        float dBg = length(dqBg);
                        // ① 分离: 半径=平均体长×0.875 (同尺寸≈旧sepRad; 跨物种按体长比例)
                        // #1991(风主#9103): 全3D各向同性 — 生物网格交互完全由
                        // 网格数据驱动, 与视角无关, 禁止z分量特判。
                        float sepRBg = (bioMyLen + nLenBg) * 0.4375;
                        if(dBg < sepRBg && dBg > 1e-3){
                            bioSepF -= dqBg * ((1.0 - dBg / sepRBg) / max(dBg, 0.5));
                        }
                        // ② 同种邻居计数(头鱼选举连任门; #2011 boids凝聚/对齐
                        // 力已废 — 群游统一走isSchool默认路径)
                        // #1991: 距离门perR保留 — nAx.z扩到17后远z层同种会被计入
                        if(bioInfoSpecies(ninfBg[sBg]) == bioSpecies && dBg < perR){
                            bioNSame++;
                        }
                        // ③ 捕食者/猎物: #1929 槽位悬殊互判(邻居总槽位≥z倍自身
                        //    =捕食者威胁; 反向=合法猎物)
                        //    #1929R3主动捕食: threat记录邻居hunt位+追向程度
                        //    (eat三重判定数据源); prey收集改正前锥语义 —
                        //    计时触发=正前方近距(dot>0.55, 半径=max(2格,
                        //    自身体长) — 纯2格对大鱼(<嘴长)永不触发=永不hunt
                        //    实测根因), hunt期远场锁定=同锥5×自身体长
                        //    #1991: 互判改回连续体长比 — 槽位量化(len/格对角线
                        //    取整)在"鱼体≪格子"尺度(实测pxS=1: 小鱼17.5/大鱼
                        //    52.5px, 格对角线≈39px)把3×物种体长比压成1:1槽位
                        //    =悬殊门(≥1.5×)永不通过, 跨种三行为全灭; 且取整
                        //    阈值沿格对角线漂移(L≥54边缘鱼偶发翻转=prey不定
                        //    时触发)。bio_grid.glsl注释明言槽位比"与len连续比值
                        //    语义等价" — 量化只为阈值附近稳定, 3×物种比远离阈值,
                        //    连续比值恢复语义且任意尺度正确。
                        if(uBioGrid.y > 0.5
                           && bioInfoSpecies(ninfBg[sBg]) != bioSpecies){
                            int nTotBg = bioTotalOf(nLenBg);
                            if(nLenBg >= uBioGrid.z * bioMyLen){
                                if(dBg < bioThreatD){
                                    vec3 dirToMeBg = dqBg / max(dBg, 1e-3);
                                    bioThreatD = dBg;
                                    bioThreatDir = dirToMeBg;
                                    bioThreatLen = nLenBg;
                                    bioThreatSlots = nTotBg;
                                    bioEatD = nLenBg * uBioGrid.w;
                                    // 邻居info零成本读取: 大鱼是否hunt中 +
                                    // 其速度朝向自己的程度(<0=背离/横穿=非追击)
                                    bioThreatHunt = bioInfoHunt(ninfBg[sBg]);
                                    vec3 qVelBg = qBg.velLife.xyz;
                                    bioThreatChase = (length(qVelBg) > 1e-3)
                                                   ? dot(normalize(qVelBg), -dirToMeBg)
                                                   : 0.0;
                                }
                            } else if(bioMyLen >= uBioGrid.z * nLenBg){
                                vec3 dirToBg = dqBg / max(dBg, 1e-3);
                                float coneBg = dot(dirToBg, fwdMeBg);
                                // 近场触发半径: max(2格, 2.2×自身体长) — 小鱼≈2格贴
                                // 脸语义; 大鱼视觉捕食视野~2倍体长。#1991实测:
                                // 旧max(2格,1×len)锥内小鱼密度恒0(小鱼高速机动
                                // 极少驻留)→preyVis恒false→hunt永不触发→eaten
                                // 恒0; 1.8×len(94px@pxS1)实测遭遇窗口计时恒断在
                                // 0.88s<1s钦定阈值(锥占用间隙), 2.2×len(115px)
                                // 延长有效遭遇段>1s可桥接, 且恒>threatR(90px)
                                // 保住"警觉<突击圈"生态不变式。
                                float trigRBg = max(2.0 * bioCellDiag(), 2.2 * bioMyLen);
                                // 近场: 正前方锥(dot>0.55≈±57°) → 触发计时可见
                                if(coneBg > 0.55 && dBg < trigRBg && dBg < bioPreyD){
                                    bioPreyD = dBg;
                                    bioPreyDir = dirToBg;
                                }
                                // 远场: hunt期锁定同锥5×体长(追击目标视野保持)
                                if(coneBg > 0.55 && dBg < 5.0 * bioMyLen
                                   && dBg < bioPreyFarD){
                                    bioPreyFarD = dBg;
                                    bioPreyFarDir = dirToBg;
                                    bioPreyFarSpd = length(qBg.velLife.xyz);
                                }
                            }
                        }
                    }
                }
            }
            // #1929: 威胁激活→压制航路点seek(惊逃最高优先级) — 旧seek力与
            // 逃离力方向相反=「逃-回」循环, 小鱼净位移≈0被大鱼持续逼近
            // (15s轨迹实测距离增大22条vs减小21条=零净逃离)。
            if(bioThreatD < 1e8) seekFF *= 0.25;
        }

        // === #1929R3 捕食状态机 (风主14:13钦定语义) ===
        // "连续1秒正前方2个格子有猎物时, 计算一次5%概率触发, 无论是否触发,
        //  计时清零！(中断也清零)" — hunt期改远场锁定(5×体长前锥)保持追击,
        //  超时3s未捕获回计时态重新累计。
        // condT: 0=未计时(出生哨兵/被吃重生) | >0=前锥猎物连续起点time |
        //        <0=hunt触发时刻(-|condT|); uBioGrid.y=0时preyVis恒false→
        //        condT=time无害旁路(零回归)。
        {
            bool huntBg = condT < 0.0;
            bool preyVis = huntBg ? (bioPreyFarD < 1e8) : (bioPreyD < 1e8);
            if(preyVis){
                if(condT == 0.0){
                    condT = time;                       // 首次看到猎物: 开始计时
                } else if(huntBg){
                    // #1991(风主#9102钦定): 超时3s未捕获回计时态 — 捕食不落
                    // 地(小鱼逃离/大鱼驱离即设计闭环)是原始机制, 超时仅控制
                    // 单次追击时长, 严禁为"吃到"放宽。
                    if(time + condT > 3.0) condT = time; // hunt超时3s→重置回计时态
                } else if(time - condT >= 1.0){
                    // 连续满1秒: 掷一次骰(seed+time混合 — 纯seed骰子是常数,
                    // 每鱼要么恒触发要么永不触发, 违背"每次判定5%"独立语义)
                    float hH = fract(sin(seed * 173.7 + time * 91.7) * 43758.5453);
                    condT = (hH < 0.05) ? -time : time;  // 5%触发hunt; 未触发计时清零
                }
                // else: 继续累计(condT保持)
            } else {
                condT = time;                           // 中断清零(终止hunt, 重新累计)
            }
        }

        // 速度四档, 基准=当前群游速度(0.30×maxSpd). 每鱼±30%固定.
        float wobSp = mix(0.70, 1.30, fract(sin(seed * 78.233) * 43758.5453));
        float baseNow = maxSpdF * 0.30;
        float tierSp = 3.0;
        if(isSchool){
            // 群游鱼不进idle. 只有逃离升档.
            if(bioThreatD < 1e8) tierSp = 6.0;
        } else if(fishIdleK > 0.75) tierSp = 0.0;
        else if(bioThreatD < 1e8) tierSp = 6.0;
        else if(fishIdleK > 0.20) tierSp = 1.5;
        float paceSp = baseNow * tierSp * wobSp;
        // 群游速度=巡游档. 下限=它的30%, 任何情况不许再低.
        // ★#9279(风主钦定"头鱼速度固定在群游速度, 不得更快"): 群速统一
        // 去 wobSp 个体差 — 旧含 per-fish ±30% 使头鱼(或快成员)持续比
        // 群均值快=领跑越甩越远; 全群(头鱼/成员/落群判定/模带匹配)同
        // 速基准, wobSp 个体差只留给非群游场景(单鱼/事件期行为力)。
        float schoolPace = baseNow * 3.0;
        // ★#9280(风主): 入群即更新速度 — isSchool巡游档(tierSp=3.0)期望
        // 速度paceSp(seek velDes/模钳上限消费)也统一到schoolPace; 威胁
        // 6.0档保留(逃命加速)。
        if(isSchool && tierSp < 5.0)
            paceSp = schoolPace;
        float schoolFloor = schoolPace * 0.30;
        float diskWp = 0.0;
        if(fishModeF == 4){
            int emWp = int(p.extra.y);
            if(emWp >= 0 && emWp < uEmitterWindCount)
                diskWp = max(emitters[emWp].sizeDir.x, emitters[emWp].sizeDir.y);
        }
