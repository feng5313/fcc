// ============================================================================
// [cs_physics·species/fish/f1_params_scan.hlsl] 鱼群(type6)①: 物种表/逃离恐慌/游速透视衰减/交互强化/目标域/水域mask判定/生物网格邻域扫描/捕食状态机/速度四档 — 含cs_fish_params注入标记行(位置不可动)
// (DX11译自 glsl/particle/physics/species/fish/f1_params_scan.glsl)
// 管线位置: main()体
// ============================================================================

    // === 鱼群真3D游动物理 (飞鸟同架构) ===
    // 统一世界系(全鱼): 水面=xy(俯视锚90°面), z=水深(负=远/深, 透视
    // 近大远小)。水平巡游=xy(航向±turnMax扇区), 上下浮潜=z(物种垂直带altF),
    // 深浅穿越=z(zUseF); 视角只属相机, 游动/出生/行为零视角代码。
    // 架构(飞鸟同构):
    //   单鱼: 前向航路点走廊(水平航向±turnMax扇区转向 + 垂直带爬升角限幅引导 +
    //         深度限幅偏移) → Reynolds arrive-seek速度匹配转向(velDes-vel)×alignK
    //   群:   恒速行进锚点(椭圆|v|无零点无折返, ω自适应=锚速峰值0.55×巡航≤成员
    //         cap1.12×永不掉队) + 锚速解析导数 + 编队槽位 + 分离力 → Reynolds移动
    //         编队控制: velDes=锚速+槽位恢复×1.6 (成员速度匹配锚速=整体随群行进)
    //   与飞鸟差异(唯一): 发射位置=固定位置(mode4)且发射点在水面mask
    //   内 → 出生(cs_emit圆盘rejection)与活动范围(目标/锚点黄金收缩+软推回水)
    //   全程控制在水面mask内。
    // 鱼mesh渲染接口(VS消费, 飞鸟无此): extra.w=swimPhase尾摆相位累加器,
    //   rotation.y=beatE尾摆能量(速比^0.75×转弯响应) — VS摆幅/行波包络。
    if(type==6u){
        // 逃离期不夺食(逃离优先级最高, 用户#9303指示): 威胁冷却10s
        // (extra2.x, f4写)+事件航点持有(extra3.x事件区段=点击/驱离
        // 逃离航段未游完) — 航点到达后本门放行=自然回游。威胁在场的
        // 实时优先级门在扫描后(f2块首) — 本门覆盖扫描前速度强化等
        // 早期消费者
        if(fishSteerOrbit > 1.5
           && ((p.extra2.x > time && p.extra2.x < time + 60.0)
               || p.extra3.x < -262144.5))
            fishSteerW = 0.0;
        float3 basicAccelF = accel;
        // 块首位置已含本帧 pos+=vel*dt. 满格退回再减 velStep*dt, 槽位留在游动前的格子.
        float3 posBegF = pos;
        // 生物网格: 块级共享状态(扫描块产出, 统一力块/迁移块消费)
        float bioMyLen = 1.0;                           // 本鱼有效体长px(扫描块按物种表+pxS细化)
        uint  bioSpecies = 0u;                          // speciesQ: 内置fsv / 动态256+variant
        float3  bioSepF = float3(0.0, 0.0, 0.0);        // (已废弃: 鱼不用分离力, 防重叠=网格槽位硬约束)
        int   bioNSame = 0;                             // 同种邻居数(头鱼选举连任门)
        float bioThreatD = 1e9;                         // 最近捕食者距离
        float3  bioThreatDir = float3(0.0, 0.0, 0.0);   // 指向捕食者单位向量
        float bioThreatLen = 0.0;                       // 捕食者体长px
        float bioEatD = 0.0;                            // 被捕食判定距离(体长×系数)
        float bioPreyD = 1e9;                           // 最近猎物距离
        float3  bioPreyDir = float3(0.0, 0.0, 0.0);     // 指向猎物单位向量
        float bioPreyFarD = 1e9;                        // hunt远场锁定猎物距离
        float3  bioPreyFarDir = float3(0.0, 0.0, 0.0);  // hunt追击方向
        float bioPreyFarSpd = 0.0;                      // 远场猎物速度模(追击期望速度挂钩)
        bool  bioThreatHunt = false;                    // 最近威胁info位15=捕食中
        float bioThreatChase = 0.0;                     // 威胁速度朝向自己程度[-1,1]
        float condT = p.typeColor.w;                    // 捕食状态机计时槽
                                                          // (0=未计 | >0=正前锥猎物连续
                                                          // 起点time | <0=hunt触发时刻-|v|)
        bool  bioInGrid = false;                        // 本鱼在网格域内(出域=自由态)
        uint  myCellBg = 0u;
        bool  schoolJoin = false;                       // 已入群
        bool  schoolAmHead = false;                     // 本帧自己是头鱼
        bool  schoolToHead = false;                     // 未入群, 目标=头鱼
        int   disbandSlot = -1;                         // 头鱼槽号块级镜像(迁移块受阻解散CAS消费; -1=无效)
        uint  disbandCurH = 0u;                         // 头鱼槽值块级镜像
        float3  schoolHeadPos = float3(0.0, 0.0, 0.0);
        float3  schoolHeadVel = float3(0.0, 0.0, 0.0);
        bool  schoolHaveHead = false;
        bool  schoolHeadRest = false;   // #2212 头鱼航段=idle/慢游(休游期解散检测豁免)
        float3  schoolHeadWp = float3(0.0, 0.0, 0.0);   // 头鱼航点世界坐标(落群/追赶目标源; 0=无效)
        int fsv = clamp(int(shapeParam + 0.5), 0, 9); // 鱼种 0..9
        // 动态类型: own-domain变体号(0..255)与内置fsv物种表语义无关 —
        // 统一fsv=9 与VS端(动态槽段→clamp(texIdx-62,0,9)=9)及type6动态槽
        // 观感一致: spScF2==SPSCALE[10]渲染体长2.40/slopeMax0.50/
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
        // 洄游群(fsv9)默认行为≡逆风侧(mode3) — 有效模式
        // 单点统一: 下游鱼块全部消费fishModeF(出生域/恒向穿越/wrap/消亡拦截/
        // 恒速钳/软推豁免/位置钳豁免/oob), 不散布||fsv==9条件(漏掉
        // mode4圆钳/消亡力拦截等=行为parity缺口)。唯一差异=行进方向源:
        // mode3=dirCone.xy(逆水波风向), fsv9=windEnv.xy(自身面板风向, 顺风)
        // 鱼缸: fsv9洄游判定用原始shapeParam(变体0-15) — fsv钳9会把
        // 动态变体10-15误判成洄游群(恒向+编队雁阵); 内置表索引仍用钳9的fsv
        // 动态类型own-domain v9=真实物种槽豁免洄游模式
        int fishModeF = (int(shapeParam + 0.5) == 9 && !aliasP) ? 3 : emitModeF;

        // 游动不读视角, 也不按锚角拆轴. 俯视 Z=水深, 侧视 Y=水深, 只在水面 mask、鼠标射线和渲染旋转里用视角.

        // 水面mask判定域=屏幕: 渲染Rx(camEffAng)旋转鱼位置(vs L349) →
        // 判定用b3块视投影角fishViewCe/fishViewSe(修正链同源)把平面pos
        // 转屏幕px(fishScrXY); 直采平面pos.xy在Δ≠0时z泄漏屏幕y=视觉
        // 出框判定仍水内。Δ=0(俯视锚/特写)恒等。


        // === 鱼种游动特征参数 (飞鸟十参数制同构) ===
        // maxSpd/seekF: 巡航速度/转向刚度 | turnMax: 航路点扇区半角(rad)
        // legPer: 航段周期(s) | altF: 垂直活动带(-1低~+1高) | zUse: 纵深穿越幅度
        // bankG: 转弯倾斜增益 | flock: 0=单鱼 1=群
        float maxSpdF, seekFF, turnMaxF, legPerF, altF, zUseF, bankGF, flockF;
        // 鱼缸Lua注入hook扩展参数通道(fish.lua CS_PARAMS_BODY写入)
        //   fishCruiseF=物种巡航速度(1080域): 摆频摆幅vCr基准/ram ventilation
        //   判据/交互速度地板共用 — 内置鱼群10类的巡航=vCr表本就同源零变化;
        //   fishHzF=物种尾摆频率: 内置fsv表只覆盖内置10类(鱼缸alias后恒fsv9
        //   →恒2.0Hz), 36物种anim.swimHz(1.2~4.6Hz,与体长负相关)经此直达
        //   CS相位累加器(与VS effHzV/FS sk1.x同源)。
        //   0=未设置 → 内置鱼群全走原逻辑。
        //   fishIdleK=idle状态导出(0=游动/1=悬停): cs_fish_params
        //   注入体计算, cs_fish_behavior注入体frzY冻结yaw消费(注入体作用域
        //   隔离, 必须经此main级声明传递); 内置鱼恒0。
        float fishCruiseF = 0.0, fishHzF = 0.0, fishIdleK = 0.0;
        // fishNoRestF=恒游禁休游(1=禁idle+慢游, 0=默认): cs_fish_params注入体
        // 按物种表noIdle写(#2226金枪/枪鱼/鲣等ram恒速呼吸种) — restGate6速度
        // 判据(≤115px/s)按内置鱼域标定, 扩展域cm标定+观感减半后ram种cruise
        // (黄鳍108/蓝旗85/蓝枪56px/s)全落线内被误休游, 经此标志直通拒绝。
        float fishNoRestF = 0.0;
        // fishBioLenF=精确渲染全长px(cs_fish_params注入
        // 按VS同源链计算: 2.271×sizeK×cm×scaleOf×个体方差×szLive/10×pxS —
        // 近似size×spScale×1.75对动态鱼低估~3倍, 槽位/分离/体型判定会失准)。
        // 0=未设置 → 内置鱼群走近似链。
        // fishFlockF群游权重通道不使用 — 动态flock种直接flockF=1走
        // isSchool默认群游(头鱼领航+槽位)。
        float fishBioLenF = 0.0;
        // 逃离系数: 内置鱼按fsv给默认, 鱼缸注入按物种表覆盖.
        // fishEscStyle: 1疾游 2减速回游 3急转. fishLen1080>0走体长爆发公式.
        float fishEscK = 1.8, fishEscStyle = 2.0, fishEscT = 2.2;
        float fishLen1080 = 0.0, fishSzRatio = 1.0, fishCruiseRaw = 0.0;
        // legPer短(航段频更新=y/z带目标常换, 参照鸟短航段)+
        //          zUse↑(深度穿越幅度增大)
        // 物种表: 5单鱼(小鱼/大鱼/红金锦鲤/鲑鱼)+5鱼群
        // (小鱼群/大鱼群/锦鲤群/鲑鱼群/洄游群 — 洄游群flock0走mode3恒向行为)
        if(fsv==0){            // 小鱼: 快而碎, 频繁小转向
            maxSpdF=90.0+activityF*25.0; seekFF=450.0; turnMaxF=0.55; legPerF=2.2+frac(seed*0.371)*1.4; altF=0.0;  zUseF=0.55; bankGF=1.0; flockF=0.0;
        } else if(fsv==1){     // 大鱼: 稳重巡航, 大回环慢转
            maxSpdF=60.0+activityF*18.0; seekFF=380.0; turnMaxF=0.42; legPerF=4.0+frac(seed*0.371)*4.0;  altF=0.0;  zUseF=0.50; bankGF=1.0; flockF=0.0;
        } else if(fsv==2 || fsv==3){ // 红锦鲤/金锦鲤: 悠缓漫游, 偶发上浮
            // 锦鲤游速加倍 76+20a (vfxF游速倍率默认1不动)
            maxSpdF=76.0+activityF*20.0; seekFF=300.0; turnMaxF=0.40; legPerF=5.0+frac(seed*0.371)*4.0;  altF=-0.2; zUseF=0.45; bankGF=0.9; flockF=0.0;
        } else if(fsv==4){     // 鲑鱼: 巡航+周期冲刺
            maxSpdF=70.0+activityF*20.0; seekFF=420.0; turnMaxF=0.50; legPerF=3.0+frac(seed*0.371)*2.5;  altF=0.0;  zUseF=0.50; bankGF=1.0; flockF=0.0;
        } else if(fsv==5){     // 小鱼群: 密集饵球急转
            // 小鱼速度×0.66 (120+30act过于夸张=全场最快最躁)
            maxSpdF=(120.0+activityF*30.0)*0.66; seekFF=550.0; turnMaxF=0.70; legPerF=2.0+frac(seed*0.371)*1.5; altF=0.0;  zUseF=0.50; bankGF=1.2; flockF=1.0;
        } else if(fsv==6){     // 大鱼群: 松散纺锤洄游
            maxSpdF=95.0+activityF*20.0; seekFF=450.0; turnMaxF=0.60; legPerF=2.5+frac(seed*0.371)*1.5; altF=0.0;  zUseF=0.45; bankGF=1.1; flockF=1.0;
        } else if(fsv==7){     // 锦鲤群: 缓游聚团, 悠然巡游
            // 锦鲤游速加倍 90+24a
            maxSpdF=90.0+activityF*24.0; seekFF=320.0; turnMaxF=0.40; legPerF=4.5+frac(seed*0.371)*3.0; altF=-0.1; zUseF=0.45; bankGF=0.9; flockF=1.0;
        } else if(fsv==8){     // 鲑鱼群: 纺锤编队巡航冲刺
            maxSpdF=88.0+activityF*22.0; seekFF=430.0; turnMaxF=0.55; legPerF=2.8+frac(seed*0.371)*2.0; altF=0.0;  zUseF=0.50; bankGF=1.1; flockF=1.0;
        } else {               // 9洄游群: 鲑鱼洄游 — 单向恒向(方向=粒子风向, mode3行为强制)
            maxSpdF=75.0+activityF*20.0; seekFF=420.0; turnMaxF=0.50; legPerF=3.0+frac(seed*0.371)*2.5; altF=0.0;  zUseF=0.50; bankGF=1.0; flockF=0.0;
        }
        if(fsv == 0 || fsv == 5){ fishEscStyle = 3.0; fishEscK = 2.2; fishEscT = 1.4; }
        else if(fsv == 4 || fsv == 8){ fishEscStyle = 1.0; fishEscK = 2.0; fishEscT = 2.6; }
        else if(fsv == 2 || fsv == 3 || fsv == 7){ fishEscK = 1.5; fishEscT = 2.8; }
        fishCruiseRaw = maxSpdF;
        // 鱼缸注入可写. 游动不读这两个量.
        float camPitchAngF = 0.0;
        float viewCosF = 1.0;
        // 鱼缸: Lua注入钩子 — 物种表覆盖入口(fvidx 10-15动态变体的
        // 行为参数重定义: maxSpdF/seekFF/turnMaxF/legPerF/altF/zUseF/bankGF/flockF
        // 均可直接重新赋值; fishModeF=fsv9洄游映射亦在此后可改)。
        // 作用域: 上述8参数 + fsv/emitModeF/fishModeF/activityF/pxS + emitters UAV
        //   + fishCruiseF/fishHzF/fishNoRestF(#2226恒游禁休游)。
        // @LUA_INJECT:cs_fish_params

        // === #2225 水面mask范围约束有效性(鱼域统一门) ===
        // 全屏(5)鱼(FS系统, 含全屏鱼缸)不受水面mask范围约束 — 出生/航点/
        // 目标/锚点/回水/自杀/z带/单向阀/图边软域全部放开, 活动域由收紧
        // 生物网格(±0.56屏)+通用bounds(窗口±15%)承载; 渲染效果(折射/透视)
        // 与游速透视衰减(mask矩形参考域)不受本门影响仍按mask走。
        // f2~f5的mask消费统一读wmOn6; f0航点库函数按参数wmOn传递。
        bool wmOn6 = (uWaterMaskActive > 0.5) && (fishModeF != 5);

        // 鱼群/鱼缸共用: 胆怯、逃离余波、急转、吸引游离、大鱼驱离抬速.
        // 鱼缸注入只写 fishEsc*/fishLen1080/fishCruiseRaw, 算法在这里.
        {
            float cruiseRef = (fishCruiseF > 1.0) ? fishCruiseF : maxSpdF;
            bool repelS = (fishSteerW > 0.001 && fishSteerOrbit < 1.5);
            float flockS = flockF;   // 群游种flockF=1
            // 驱离转向刚度保持引擎原值(×(1+9w)). 胆怯只进惊慌和冲刺, 不把转弯磨慢.
            float fearS = 1.0;
            if(repelS){
                fearS = clamp(1.35 - cruiseRef / 120.0, 0.30, 1.15)
                      * ((flockS > 0.05) ? 1.12 : 1.0)
                      * (1.0 + fishIdleK * 0.45)
                      * (0.70 + 0.60 * frac(seed * 0.371));
            }
            float indS = 0.85 + 0.35 * frac(sin(seed * 91.17) * 43758.55);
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
                        * frac(sin(cycE * 53.77 + seed * 91.73) * 43758.55);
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
                    maxSpdF *= lerp(1.0, 1.0 + 0.5 * fishEscK, panicS);
                }
                if(fishEscStyle > 2.5 && panicS > 0.02 && fishSteerW < 0.3){
                    float zE = smoothstep(0.05, 0.45, panicS);
                    legPerF *= lerp(1.0, 0.32, zE);
                    turnMaxF = min(turnMaxF * lerp(1.0, 1.9, zE), 1.25);
                }
            }
            float r8tS = p.extra3.w;
            if(r8tS > 0.0 && time - r8tS < 0.5){
                float kR8S = 1.8 - 0.8 * clamp((time - r8tS) / 0.5, 0.0, 1.0);
                float baseCS = (fishCruiseF > 1.0) ? fishCruiseF : cruiseRef;
                maxSpdF = max(maxSpdF, kR8S * baseCS);
            }
            // (游离状态机已随鱼缸双轨删除 — 哨兵fishMouseW3恒false,
            //  全鱼交互统一2D穿掠-回转路径, fishO3由检测端hash块供给)
            if(aliasP)
                p.extra2.z = max(maxSpdF, 1.0);
        }

        // 游速倍率 vfxF: per-emitter (emitParams.w), 无归属回退 uTypeBuoyancy[4].w
        float flyMulF = 1.0;
        {
            int emIdFf = int(p.extra.y);
            float vfxFf = uTypeBuoyancy[4].w;
            if(emIdFf >= 0 && emIdFf < (int)uEmitterWindCount)
                vfxFf = emitters[emIdFf].emitParams.w;
            flyMulF = clamp(vfxFf, 0.0, 3.0);
        }
        // Reynolds转向增益 (飞鸟同款: seekF×0.005, 速率参数不随flyMul/pxS缩放 —
        // 慢动作时转向仍敏捷才是活鱼)
        // 驱离期不用高刚度alignKF — 高刚度把成员瞬间拽向velDes(锚点+
        // 槽位), 与转向偏转打架=驱离期全群挤向锚点一小团; 转向全部由
        // 目标/cruiseDir偏转承担(偏转已含在velDes里, 常规刚度自然跟随)。
        // 0.010 转弯刚度(×2于飞鸟基准) — 常规巡游
        // 转向ω≈alignKF(rad/s)是瓶颈(低于ω物理上限), 内置10种+鱼缸注入
        // (seekFF=b0.y)全鱼同源生效; 交互期×(1+9w)同基放大, kGuard 0.85
        // 守卫保发散安全。
        float alignKF = seekFF * 0.010;
        // 巡航按RT(FBO)尺度 (1080 为 1): ImageArea缩小时不相对图面游太快
        // (uCollision.w/uCollision2.x=RT宽高; screenScale=窗口基准, 4K窗口下主系统会放大数倍)
        float pxS = max(max(uCollision.w, uCollision2.x) / 1080.0, 0.05);
        maxSpdF *= flyMulF * pxS;

        // === #2210 水流: 世界3D恒定向量(海洋系流向/流速 uOceanAlignD双模式
        // #2209: xy=流向单位(海洋x,z), z=流速m/s, w=1激活) → 鱼系水面平面
        // (x, y=海洋z: 鱼y正=图顶/远处, 见L284透视t01同源), z垂直零分量。
        // 消费: f4悬停阻尼/总速钳/平流 — vel=相对水速度(≤maxSpd),
        // 绝对速度=vel+flow(平流pos+=flow)。pxPerM=uWorldScreen.x/200
        // (世界屏宽200m取景, 涟漪advUV同源)。mode4固定圆盘/aliasP鱼缸
        // =静水豁免; fishStatic(f4块级else豁免)/schoolShow(f4消费点)豁免。
        float3 flowPx3 = float3(0.0, 0.0, 0.0);
        bool flowOnF = (uOceanAlignA.x > 0.5 && uOceanAlignD.w > 0.5
                        && uOceanAlignD.z > 0.001 && fishModeF != 4
                        && !aliasP);
        if(flowOnF){
            float pxPerMFlow = uWorldScreen.x / 200.0;
            flowPx3 = float3(uOceanAlignD.x, uOceanAlignD.y, 0.0)
                    * (uOceanAlignD.z * pxPerMFlow);
        }

        // 水波透视游速衰减(上慢下快) — 图片底部正常速度,
        // 图片顶部×(1-T)线性过渡(T=水波slot「透视效果」vfxE, 鱼无独立透视滑条
        // 复用水波)。maxSpdF是全部速度统一源(mode3锚速/前速/seek/钳制/
        // vminF(L2475从maxSpdF派生)全消费它) → 一处乘全链生效。
        // 全mode通用 — 全图(0)/顶部(1)/
        // 底部(2)/逆风侧(3)/固定位置(4)/全屏(5)一律同式同门; 语义只适用水面mask
        // 情况(uFishPerspT>0需水波激活, 域=mask矩形优先), 与VS渲染透视
        // (fishWaterF单一门 sizeMul上小下大)观感同向协调。
        // 鼠标交互激活期
        // (fishSteerW>0)豁免T衰减 — maxSpdF同时是转向seek的动力源(velDes=
        // seekDir×maxSpdF, 差值控制加速度∝它), 鱼群默认位置图上部(t01≈0.8)
        // ×T后速度仅剩44%~20% → 鼠标驱散/吸引的转向动力同步衰减=几乎无响应
        // 观感; 飞鸟交互力直推accel独立于巡航速度恒生效。交互期恢复全速,
        // 驶出影响域(fishSteerW归零)自然回落透视减速 — 透视观感与交互灵敏兼得。
        // #2210 水流豁免: 水域顶×0.2的maxSpd<水流速=顶流失能, 鱼被平流
        // 推到岸线, 回水/自杀判定与平流帧级对抗=疯狂抖动(z向水流实测)。
        if(fishSteerW <= 0.001 && !flowOnF){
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
                // 参考域=水域纵向范围 — t01
                // (图底0/图顶1)按水域v区间[uFishPerspSpan.y=水底v, .x=水顶v]
                // 重映射为水域内满量程(水顶=1最慢/水底=0全速); 全图水域
                // [0,1]≡图片高度语义; 与VS上小下大同一参考域。
                float sT01 = clamp((t01 - (1.0 - uFishPerspSpan.y))
                                 / max(uFishPerspSpan.y - uFishPerspSpan.x,
                                       0.001), 0.0, 1.0);
                maxSpdF *= 1.0 - uFishPerspT * sT01;
            }
        }
        // 交互强化(下方L2473块×2.2)前的巡航基准 — turnSeekF信任门
        // 消费(交互期速度比被强化稀释=激励磨平); 含flyMul/pxS/透视衰减,
        // 非交互期≡maxSpdF。
        float cruiseBaseF = max(maxSpdF, 1.0);

        // 鼠标交互**行为强化** — 期望速度+转向刚度随交互激活度(fishSteerW
        // =falloff 0~1)提升: ①maxSpdF是期望速度/锚速/vmin/上限统一源(seek
        // 平滑趋近=行为目标级, 非速度硬改; 逃逸/绕行最高×1.8巡航=受惊加速
        // 观感立竿见影); ②alignKF转向刚度+100%=快速摆尾掉头(速度/冲量
        // 直推会出水面mask+离心甩散, 全废; 行为驱动目标方向经下方
        // 黄金收缩恒在水内=驱散永不推出水面)。驶出影响域steerW归零, 期望
        // 速度/刚度自然回落(行为参数, 非渐涨源)。
        // ①驱离/点击散开"100ms内完成摆尾转向
        // 和加速" — 纯行为驱动(seek力): 刚度×(1+9·w)(τ≈36~67ms)+速度: 驱离
        // ×(1+1.2w)≈×2.2巡航(≈飞鸟驱离量级); 吸引穿掠×(1+0.4w)=×1.4巡航
        // (抢食冲刺)。②吸引回转段(orb=1): 速度×0.80+刚度×2.5 = 抢食C-start
        // 爆发急转(0.3~0.5s完成掉头, 快速大幅度摆尾由尾摆链turnNavF→beatE
        // 承载)。③mode3/fsv9洄游恒速豁免速度调制(恒速钳瞬时归一=段切换
        // 一帧急刹)。④dt守卫: 显式欧拉K·dt≤0.85(warmup dt=1/8发散防护)。
        if(fishSteerW > 0.001){
            bool atrF = fishSteerOrbit > 1.5;                  // 吸引语义
            // 吸引"回转段"=航点状态机③绕行相(extra3.y>2.5) —
            // 连续场转身权重不使用(目标偏转制)
            float orbF = atrF ? ((p.extra3.y > 2.5) ? 1.0 : 0.0)
                              : fishSteerOrbit;
            if(fishModeF == 3) orbF = 0.0;             // 洄游恒速豁免
            // ①**驱散绝不降速** — 纯加速×(1+1.2w),
            // orbF(转身权重)零参与(喂进减速端点=驱散反降速+俯仰抖),
            // 满刚度(1+9w)果断转身逃离;
            // ②**吸引穿掠×(1+0.4w)加速, 回转段×0.80绕行减速保留**(回转=
            // 鱼自身绕行行为, 减速是绕行物理合理性)。
            maxSpdF *= atrF ? lerp(1.0 + 0.4 * fishSteerW, 0.80, orbF)
                            : (1.0 + 1.2 * fishSteerW);
            // 驱离/点击期望速度下限=巡航×2(逃离极速)
            if(!atrF) maxSpdF = max(maxSpdF, cruiseBaseF * 2.0);
            // 交互速度地板 —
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
            // 3.0 — 高刚度对摆动目标过冲震荡(3.0果断不过冲)。
            if(atrF) alignKF *= 1.0 + lerp(9.0 * fishSteerW, 3.0, orbF);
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
        // 域=世界系水域盒(x/y=水面, z=水深带), 不按视角/
        // 类型改轴 — 深度分布由出生带承载, 巡航3D航点保持深度层。
        float3 boundsCnF = (uBoundsMin.xyz + uBoundsMax.xyz) * 0.5;
        float3 boundsExtF = (uBoundsMax.xyz - uBoundsMin.xyz) * 0.4;
        // 顶部/底部: 游动范围=发射盒
        if(fishModeF==1 || fishModeF==2){
            int emIdB = int(p.extra.y);
            if(emIdB >= 0 && emIdB < uEmitterWindCount){
                boundsCnF = emitters[emIdB].posShape.xyz;
                boundsExtF = emitters[emIdB].sizeDir.xyz * 0.5;
            }
        }
        // 固定位置+半径 — 游动活动范围=位置圆盘 (半径==0 → 全图域)
        // z=独立深度带 max(esz.z, 220px) — xy域=水面活动区(小圆盘),
        // z=水下纵深(鱼自由上下游深, 近大远小穿越)
        // 活动域=位置(x,y)+半径的**圆** — sizeX/Y语义
        // 统一为半径(与UI圈/cs_emit出生盘一致);
        // xy取内接方0.7071×r(目标生成恒在圆内, 位置圆钳用全径r见域钳块);
        // r==0(esz全0) → 不覆盖bounds=全局域(出生点(x,y)单点, 活动范围全图)
        if(fishModeF==4){
            int emIdB = int(p.extra.y);
            if(emIdB >= 0 && emIdB < uEmitterWindCount){
                float3 esz = emitters[emIdB].sizeDir.xyz;
                if(max(esz.x, max(esz.y, esz.z * 2.0)) > 0.5){
                    boundsCnF = emitters[emIdB].posShape.xyz;
                    boundsExtF = float3(max(esz.x, 60.0*pxS) * 0.7071,
                                        max(esz.y, 60.0*pxS) * 0.7071,
                                        max(esz.z * 0.5, 220.0*pxS));
                }
            }
        }
        // 全图(0)/全屏(5) — #2073: 目标域改从收紧后的生物网格域(uBioGrid,
        // CPU已按RT×1.12放大persp补偿)派生, 与出生钳制/网格划分同源。
        // 系数0.49(其余模式0.4): 巡航带=0.98×0.49×1.12W≈±0.538W常态越
        // 过图片边缘(风主"不够"复检加大 — 出界常态化而非仅过冲瞬态):
        // z近端鱼投影出界33px+鱼身≈半条常态可见, z中位出界18px,
        // z远端0.503W恰好贴边=深度梯度(近处探头/远处贴岸)。
        // 洄游(fishModeF==3)/动态鱼缸(aliasP, 域=tank盒自持)不适用。
        if((fishModeF==0 || fishModeF==5) && !aliasP){
            boundsCnF = (uBioGridMin + uBioGridMax) * 0.5;
            boundsExtF = (uBioGridMax - uBioGridMin) * 0.49;
        }

        // === 水面mask限定 (与飞鸟唯一差异) ===
        // 发射位置=固定位置(mode4)/逆风侧(mode3) 且 发射点在水面mask内 →
        // 活动范围控制在水内: 目标/群锚点黄金收缩(下方) + 位置软推+法向反弹
        // 兜底; 出生rejection在cs_emit。mode3逆风穿越水面时
        // 同样钳制 — 目标落在岸上即黄金收缩回水内=沿水道穿越
        // 底部(mode2)也限制在水内; mode3发射器
        // posShape在图外(水面mask=0) → "发射点在水内"判定对mode3恒false,
        // 须用行进路径多点采样(图中心/半程/全程)任一在水内
        bool inWaterF = false;
        {
            int emIdWm = int(p.extra.y);
            if(uWaterMaskActive > 0.5 && emIdWm >= 0 && emIdWm < uEmitterWindCount){
                if(fishModeF == 4 || fishModeF == 0 || fishModeF == 1 ||
                   fishModeF == 2){
                    // 全盒域类
                    // 发射器(0全图/1顶/2底/4固定圆盘)mask激活即水域约束
                    // (inWaterF=true) — 出生端已保证水内出生(盒/盘内rejection+
                    // 全败不出生), 存量鱼必为水内鱼。(点采样无法覆盖任意发射域
                    // ∩水几何 — 窄水带与圆盘交叠可能避开采样点→软推/锚点水内化/
                    // 目标钳制全部旁路=鱼水外自由游。)
                    // 语义统一"mask存在=约束";
                    // mode3保留行进线9点探针(横穿语义)。
                    // #2225: mode5(全屏FS)移出本链 — 全屏鱼不受mask范围约束
                    // (整屏自由游动, wmOn6=false旁路全部mask消费)。
                    inWaterF = true;
                } else if(fishModeF == 3){
                    // 逆风侧/洄游群: 沿行进向穿水面矩形中心线的9点采样 —
                    // (稀疏三点采样在斜风/陡岸线图会全落岸/图外
                    // → inWaterF恒false=整个水域机制(转向/钳制/软推/重生)失效;
                    // 矩形中心±行进向×矩形半对角, 9点均匀, 任一水内即启用。)
                    // fsv9洄游群行进向=粒子风向windEnv(顺风), mode3=逆风dirCone
                    // fsv9方向链与恒向块同源(windEnv→dirCone=CPU自身风向
                    // 单位), 风力=0时不水平兜底探错方向(探测/行进一致)
                    float2 dwC2 = emitters[emIdWm].dirCone.xy;
                    if(fsv == 9
                       && dot(emitters[emIdWm].windEnv.xy,
                              emitters[emIdWm].windEnv.xy) > 0.01)
                        dwC2 = emitters[emIdWm].windEnv.xy;
                    if(dot(dwC2, dwC2) > 0.01) dwC2 = normalize(dwC2);
                    else dwC2 = float2(crossDirXF, 0.0);
                    // 矩形鱼域坐标单源(uFishMaskRect) — (世界域
                    // center换算在缩放/图心偏移下会错位=九点探针采错域)
                    // 探针=平面行进线(z=0)视投影屏幕px(fishScrXY)
                    float2 rc3 = uFishMaskRect.xy;
                    float rd3 = length(uFishMaskRect.zw);
                    [loop] for(int kS3 = 0; kS3 < 9; kS3++){
                        float tS3 = (float(kS3) / 8.0 * 2.0 - 1.0) * rd3;
                        if(waterMaskAt(fishScrXY(
                               float3(rc3 + dwC2 * tS3, 0.0),
                               fishViewCe, fishViewSe)) > 0.5){
                            inWaterF = true;
                            break;
                        }
                    }
                }
            }
        }

        // === 目标生成 ===
        float3 targetF;
        float3 anchorF = float3(0.0, 0.0, 0.0);
        float3 anchorVelF = float3(0.0, 0.0, 0.0);   // 群锚速(解析导数) — 移动编队控制用
        // 逆风侧=模拟洄游
        // — 不编队: 群锚+槽位会把全种群捆成±3×spacing(~百px)小团, 槽位seek
        // 把任意出生位置的鱼秒拖进编队=出生/活动范围观感塌缩 vs mask全水域。
        // 洄游语义=分布式种群: 每鱼独立恒向巡游(mode3单鱼target=pos+cruise
        // ×10000), 出生全水域均匀采样(cs_emit), 种群沿各自洄游线铺满
        // 水面mask, 触岸切向滑行。
        // fsv9洄游群恒走单鱼分布式洄游(fishModeF=3经flock0+恒向块双保证)
        // — 群锚+槽位会把种群捆成小团, 与洄游"铺满水域各自洄游线"语义冲突
        bool isSchool = (flockF > 0.5) && !(fishModeF == 3 && !schoolShow);
        int memberN = 0;
        float memberFF = 0.0;
        float spacing = 26.0 * pxS;
        float flockSeed = float(int(p.extra.y) >= 0 ? int(p.extra.y) : 0);

        // === 生物网格邻域扫描 — 空间管理系统的行为力数据源 ===
        // 单次遍历格子邻域(轴向范围按查询半径自适应: 小鱼3³格/大鱼最多9³格内
        // clamp到4), 同时收集: ①分离力(跨发射器跨物种=防重叠, 替换O(N²)扫描)
        // ②同种邻居计数(头鱼选举) ③槽位悬殊判定的捕食者/最近猎物(追逐/躲避)。
        // 网格槽位由迁移块(块尾)增量维护; 死槽(id指向死粒子)按velLife.w跳过。
        // 体型互判体长连续比(≥uBioGrid.z倍, 默认2.0) — bioShapeOf(lenPx)
        // 派生理论槽位, 与len连续比值语义等价但与占用格数解耦(量化稳定)。
        int bioMySlots = 1;                              // 自身理论总槽位
        int bioThreatSlots = 0;                          // 最近捕食者槽位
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
                float3 cellSzBg = max((uBioGridMax - uBioGridMin) / 64.0, float3(1e-4, 1e-4, 1e-4));
                // 本鱼体轴朝向(与迁移块fwdBg同源: heading-first头≡运动方向,
                // 低速fallback +x) — prey前锥判定基准
                float3 fwdMeBg = (length(vel) > 1.0) ? normalize(vel) : float3(1.0, 0.0, 0.0);
                float sepRMax = max(bioMyLen * 0.875, 12.0 * pxS);  // 与旧sep同尺度
                float perR = max(2.2 * bioMyLen, sepRMax);          // 捕食感知半径(体长比例)
                // 威胁感知半径独立放大 — 精确len链后小鱼bioMyLen≈0.5格,
                // 仅2.2×len感知过窄(x向≤2格), 槽位悬殊大鱼常在邻域外=小鱼
                // 逃离失效(背离率≈随机/速度零分化)。侧线预警语义:
                // ≥3×身长且≥90pxS下限(生态不变式"猎物警觉半径<捕食者突击圈"
                // trigR=max(2格,2.2×len), 大鱼len52.5: 115px; 否则小鱼永远先
                // 于进锥散开=大鱼前锥真空→hunt"连续1s"永不满足→捕食行为灭绝。
                // 跨尺度: 90pxS<115✓ / 4K 180pxS<231✓)。
                float threatR = max(3.0 * bioMyLen, 90.0 * pxS);
                float rQ = max(sepRMax, max(perR, threatR));
                // nAx上限按轴分离 — 三轴同钳1..5在z轴格子薄时
                // (域厚/64典型23.75px) z向覆盖仅±5格=±118px<threat感知半径
                // (90~180pxS): 两群z分离后大鱼在感知圈内却在格子遍历盲区
                // =跨种互判数据饥饿。z放宽到17(±404px),
                // xy保持5。
                int3 nAx = clamp(int3(float3(rQ, rQ, rQ) / cellSzBg) + int3(1, 1, 1),
                                  int3(1, 1, 1), int3(5, 5, 17));
                int3 ccBg = bioCellXYZ(myCellBg);
#ifndef BIO_SCAN_OFF   // (#3124诊断) 定义该宏=跳过邻域扫描三重循环(仅归因变体)
                    [loop] for(int dz = -nAx.z; dz <= nAx.z; dz++)
                [loop] for(int dy = -nAx.y; dy <= nAx.y; dy++)
                [loop] for(int dx = -nAx.x; dx <= nAx.x; dx++){
                    int3 ncBg = ccBg + int3(dx, dy, dz);
                    if(any(ncBg < int3(0, 0, 0)) || any(ncBg >= int3(bioDim())))
                        continue;
                    uint nciBg = bioCellIndex(ncBg);
                    uint4 nidsBg = bioCellIds(nciBg);
                    // (#3124) 逐位等价访存削减: 四槽全空(id全0)时本格对扫描
                    // 无任何贡献(id!=0才读particles/info消费点均在id!=0分支),
                    // 直接continue跳过 bioCellInfo 4次读 — 稀疏网格(106粒子/
                    // 26万格)绝大多数格空, 省一半访存; 语义与旧代码完全一致。
                    if(nidsBg.x == 0u && nidsBg.y == 0u &&
                       nidsBg.z == 0u && nidsBg.w == 0u) continue;
                    uint4 ninfBg = bioCellInfo(nciBg);
                    [loop] for(int sBg = 0; sBg < 4; sBg++){
                        uint idBg = nidsBg[sBg];
                        if(idBg == 0u || idBg == idx + 1u) continue;
                        Particle qBg = particles[idBg - 1u];
                        if(qBg.velLife.w <= 0.0) continue;
                        float nLenBg = bioInfoLen(ninfBg[sBg]);
                        if(nLenBg < 1.0) nLenBg = max(qBg.posSize.w * 1.75 * pxS, 1.0); // info缺失兜底
                        float3 dqBg = qBg.posSize.xyz - pos;
                        float dBg = length(dqBg);
                        // ② 同种邻居计数(头鱼选举连任门; boids凝聚/对齐
                        // 力不使用 — 群游统一走isSchool默认路径)
                        // 距离门perR保留 — nAx.z扩到17后远z层同种会被计入
                        if(bioInfoSpecies(ninfBg[sBg]) == bioSpecies && dBg < perR){
                            bioNSame++;
                        }
                        // ③ 捕食者/猎物: 槽位悬殊互判(邻居总槽位≥z倍自身
                        //    =捕食者威胁; 反向=合法猎物)
                        //    主动捕食: threat记录邻居hunt位+追向程度
                        //    (eat三重判定数据源); prey收集改正前锥语义 —
                        //    计时触发=正前方近距(dot>0.55, 半径=max(2格,
                        //    自身体长) — 纯2格对大鱼(<嘴长)永不触发=永不hunt),
                        //    hunt期远场锁定=同锥5×自身体长
                        //    互判用连续体长比 — 槽位量化(len/格对角线
                        //    取整)在"鱼体≪格子"尺度(小鱼17.5/大鱼
                        //    52.5px, 格对角线≈39px)会把3×物种体长比压成1:1
                        //    槽位=悬殊门(≥1.5×)永不通过, 跨种三行为全灭; 且
                        //    取整阈值沿格对角线漂移(L≥54边缘鱼偶发翻转=prey
                        //    不定时触发)。bio_grid槽位比与len连续比值
                        //    语义等价 — 量化只为阈值附近稳定, 3×物种比远离阈值,
                        //    连续比值恢复语义且任意尺度正确。
                        if(uBioGrid.y > 0.5
                           && bioInfoSpecies(ninfBg[sBg]) != bioSpecies){
                            int nTotBg = bioTotalOf(nLenBg);
                            if(nLenBg >= uBioGrid.z * bioMyLen){
                                if(dBg < bioThreatD){
                                    float3 dirToMeBg = dqBg / max(dBg, 1e-3);
                                    bioThreatD = dBg;
                                    bioThreatDir = dirToMeBg;
                                    bioThreatLen = nLenBg;
                                    bioThreatSlots = nTotBg;
                                    bioEatD = nLenBg * uBioGrid.w;
                                    // 邻居info零成本读取: 大鱼是否hunt中 +
                                    // 其速度朝向自己的程度(<0=背离/横穿=非追击)
                                    bioThreatHunt = bioInfoHunt(ninfBg[sBg]);
                                    float3 qVelBg = qBg.velLife.xyz;
                                    bioThreatChase = (length(qVelBg) > 1e-3)
                                                   ? dot(normalize(qVelBg), -dirToMeBg)
                                                   : 0.0;
                                }
                            } else if(bioMyLen >= uBioGrid.z * nLenBg){
                                float3 dirToBg = dqBg / max(dBg, 1e-3);
                                float coneBg = dot(dirToBg, fwdMeBg);
                                // 近场触发半径: max(2格, 2.2×自身体长) — 小鱼≈2格贴
                                // 脸语义; 大鱼视觉捕食视野~2倍体长。
                                // (1×len锥内小鱼密度恒0→hunt永不触发;
                                // 1.8×len遭遇窗口计时恒断在0.88s<1s阈值,
                                // 2.2×len(115px)延长有效遭遇段>1s可桥接,
                                // 且恒>threatR(90px)保住"警觉<突击圈"生态不变式。)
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
#endif   // (#3124诊断) BIO_SCAN_OFF 邻域扫描块结束
            }
            // 威胁激活→压制航路点seek(惊逃最高优先级) — seek力与
            // 逃离力方向相反=「逃-回」循环, 小鱼净位移≈0被大鱼持续逼近
            // (15s轨迹距离增大与减小条数相当=零净逃离)。
            if(bioThreatD < 1e8) seekFF *= 0.25;
        }

        // === 捕食状态机 ===
        // "连续1秒正前方2个格子有猎物时, 计算一次5%概率触发, 无论是否触发,
        //  计时清零！(中断也清零)" — hunt期改远场锁定(5×体长前锥)保持追击,
        //  超时3s未捕获回计时态重新累计。
        // condT: 0=未计时(出生哨兵/被吃重生) | >0=前锥猎物连续起点time |
        //        <0=hunt触发时刻(-|condT|); uBioGrid.y=0时preyVis恒false→
        //        condT=time无害旁路。
        {
            bool huntBg = condT < 0.0;
            bool preyVis = huntBg ? (bioPreyFarD < 1e8) : (bioPreyD < 1e8);
            if(preyVis){
                if(condT == 0.0){
                    condT = time;                       // 首次看到猎物: 开始计时
                } else if(huntBg){
                    // 超时3s未捕获回计时态 — 捕食不落
                    // 地(小鱼逃离/大鱼驱离即设计闭环)是原始机制, 超时仅控制
                    // 单次追击时长, 不为"吃到"放宽。
                    if(time + condT > 3.0) condT = time; // hunt超时3s→重置回计时态
                } else if(time - condT >= 1.0){
                    // 连续满1秒: 掷一次骰(seed+time混合 — 纯seed骰子是常数,
                    // 每鱼要么恒触发要么永不触发, 违背"每次判定5%"独立语义)
                    float hH = frac(sin(seed * 173.7 + time * 91.7) * 43758.5453);
                    condT = (hH < 0.05) ? -time : time;  // 5%触发hunt; 未触发计时清零
                }
                // else: 继续累计(condT保持)
            } else {
                condT = time;                           // 中断清零(终止hunt, 重新累计)
            }
        }

        // 速度四档, 基准=当前群游速度(0.30×maxSpd). 每鱼±30%固定.
        float wobSp = lerp(0.70, 1.30, frac(sin(seed * 78.233) * 43758.5453));
        float baseNow = maxSpdF * 0.30;
        // === #2212 航段级idle/慢游状态消费 ===
        // extra3.y=4(idle)/5(慢游)由航点决策掷骰写入(f2), 持续整个航段
        // (0/1/2/3=夺食相位, 10~12=lua pin, 域不冲突)。生效门逐帧评估,
        // 条件失活即回巡游=自愈:
        //   非快速鱼(ram ventilation巡航≤115px/s@1080, 与f4巡游下限
        //   同判据: 蓝枪150/黄鳍135/蓝旗140/鲣128/银鲨122等恒速呼吸鱼
        //   慢下来会死, 不休游) + 静水(水流<0.5m/s) + 无事件(交互/威胁/
        //   事件航点粘滞/捕食hunt) + 非洄游mode3/展台/特写。
        // 概率(掷骰在f2决策点): 非群游30%idle+30%慢游, 群游10%idle+30%慢游
        // (群游=头鱼决策成员拷贝=整群同节律)。
        float legState6 = -1.0;
        {
            float stL6 = p.extra3.y;
            if(stL6 > 3.5 && stL6 < 5.5) legState6 = stL6;
        }
        // #3543 声浪节律活跃期(5s内有节律事件)且本发射器声浪系数非0: 禁休游
        // (idle+慢游)=restGate6关门(全部决策点掷骰失效), 存量idle腿作废
        // (f2决策点 idleInv, 同#2225); 5s无节律事件门自动恢复
        bool soundLive6 = soundRestBlock(int(p.extra.y), type);
        // #3543 活跃期巡游速度下限: 速度/体长 ≥ RatioSL = 大鱼群默认巡游比值
        // 0.9×115/(10×3.00×1.75) ≈ 1.97 体长/s(maxSpdF 95+20a 均值115,
        // sizeBase 10, spScBg 3.0); 速度与体长同取 RT 基准(含 pxS)
        const float kRatioSL = 1.9714;
        // 体长取速度同域(RT基准): 内置 bioMyLen 已含 pxS; 扩展鱼 fishBioLenF 为
        // 窗口基准(len1080F×screenScale, 4K窗口放大数倍) 需 ×pxS/screenScale 换算
        float lenRt6 = bioMyLen;
        if(fishBioLenF > 0.0){
            float winS = max(uWorldScreen.x, uWorldScreen.y) / 1080.0;
            lenRt6 = fishBioLenF * pxS / max(winS, 1e-3);
        }
        float soundFloor6 = soundLive6 ? kRatioSL * lenRt6 : 0.0;
        bool restGate6 = (fishCruiseF <= 115.0)
                      && (fishNoRestF < 0.5)
                      && !soundLive6
                      && (!flowOnF || uOceanAlignD.z < 0.5)
                      && fishSteerW <= 0.001 && bioThreatD >= 1e8
                      && condT >= 0.0 && p.extra3.x >= -262144.5
                      && fishModeF != 3 && !schoolShow && !fishStatic;
        // #2225 游动速度参数(flyMulF=滑条"游动速度"0~3, 1=原速)≥1的鱼
        // 不得进入idle模式 — 仅拦idle(4)不拦慢游(5), idle骰值并入慢游分支;
        // 存量idle腿当帧失效(restOn6清零+f2决策点作废强制重掷)。
        bool noIdle6 = (flyMulF >= 1.0);
        bool restOn6 = restGate6 && (legState6 > 3.5)
                    && !(noIdle6 && legState6 < 4.5);
        if(restOn6){
            fishIdleK = (legState6 < 4.5) ? 1.0 : max(fishIdleK, 0.5);
        }
        // #2225 航点arrive进场制动系数(1=不制动) — f4 seek块按目标距离
        // 赋值(慢游腿持有期内近距/成员收敛点), f5模带匹配豁免消费;
        // 声明于type6块级(f4的else块内声明f5不可见)。
        float arrBrake6 = 1.0;
        float arrMem6 = 1.0;
        float tierSp = 3.0;
        if(isSchool){
            // 群游鱼不进idle(物种固有). 只有逃离升档; #2212整群节律档
            // (头鱼idle/慢游决策, 成员拷贝状态)例外。
            if(bioThreatD < 1e8) tierSp = 6.0;
            else if(restOn6 && legState6 < 4.5) tierSp = 0.0;
            else if(restOn6) tierSp = 1.5;
        } else if(restOn6 && legState6 < 4.5) tierSp = 0.0;
        // #12176/#12181 腿态优先: idle腿=悬停/4.5慢游腿=慢游档恒速
        // (单鱼分支旧版无腿态区分, 高idleK悬停型鱼种(锦鲤等)的4.5慢游
        // 腿被"fishIdleK>0.75→tierSp=0"钉死=决策要慢游但速度档悬停
        // =慢游永不起速+低速出口锁=鱼群渐进卡死88%根因)
        else if(restOn6) tierSp = 1.5;
        else if(fishIdleK > 0.75) tierSp = 0.0;
        else if(bioThreatD < 1e8) tierSp = 6.0;
        else if(fishIdleK > 0.20) tierSp = 1.5;
        float paceSp = baseNow * tierSp * wobSp;
        // 群游速度=巡游档. 下限=它的30%, 任何情况不许再低.
        // 群速统一去 wobSp 个体差 — 含 per-fish ±30% 会使头鱼(或快成员)
        // 持续比群均值快=领跑越甩越远; 全群(头鱼/成员/落群判定/模带匹配)
        // 同速基准, wobSp 个体差只留给非群游场景(单鱼/事件期行为力)。
        float schoolPace = baseNow * 3.0;
        // 入群即更新速度 — isSchool巡游档(tierSp=3.0)期望
        // 速度paceSp(seek velDes/模钳上限消费)也统一到schoolPace; 威胁
        // 6.0档保留(逃命加速)。
        if(isSchool && tierSp < 5.0){
            paceSp = schoolPace;
            // #2212 群整群节律档: idle=悬停(0速)/慢游=半速 — 头鱼与成员
            // 同档(成员状态拷贝自头鱼), 落群/模锁/追赶力按paceSp门豁免。
            if(restOn6)
                paceSp = (legState6 < 4.5) ? 0.0 : schoolPace * 0.5;
        }
        if(soundLive6) paceSp = max(paceSp, soundFloor6);
        float schoolFloor = max(schoolPace * 0.30, soundFloor6 * 0.30);
        // 统一逃离执行态(#9337): 活信号(驱离/点击/威胁)或事件航点粘滞
        // 航段(extra3.x<-262144.5) — 下游速度钳/模锁/航点时长统一消费
        bool escRun6 = (fishSteerW > 0.001 && fishSteerOrbit < 1.5)
                       || bioThreatD < 1e8 || p.extra3.x < -262144.5;
        // 统一逃离速度(#9336): ≥2×巡航(cruiseBaseF=强化前), 粘滞航段
        // 同样保持(航点按此速放置, 巡航速走完=慢蹭)
        float escSpdF = max(maxSpdF, max(paceSp, cruiseBaseF * 2.0));
        float diskWp = 0.0;
        if(fishModeF == 4){
            int emWp = int(p.extra.y);
            if(emWp >= 0 && emWp < uEmitterWindCount)
                diskWp = max(emitters[emWp].sizeDir.x, emitters[emWp].sizeDir.y);
        }
