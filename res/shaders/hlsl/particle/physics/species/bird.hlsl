// ============================================================================
// [cs_physics·species/bird.hlsl] 飞鸟(type5)真3D飞行: 物种特征矩阵/前向航路点/鸟群锚点+编队槽位/领飞轮换/Reynolds转向/扇翅滑翔/3D航向EMA/Banking
// (DX11译自 glsl/particle/physics/species/bird.glsl)
// 管线位置: main()体
// ============================================================================
    // === 飞鸟真3D飞行物理 — 前向航路点走廊 + 3D航向 + 物种特征矩阵 ===
    // ①3D程序鸟在3D空间飞(真纵深/俯仰/透视近大远小);
    //   ②不原地转向(前向扇区航路点=目标恒在航向前方, 永不到点悬停换向;
    //     全域随机目标+seek近距衰减会到点减速原地打转);
    //   ③各鸟种/鸟群独特飞行特征(速度/转向率/航段周期/高度带/纵深/扇翅/轨迹全维分化)。
    // 3D航向架构(与鱼/昆虫一致):
    //   yaw=atan2(-vx,-vz)+VS侧pitch=atan2(vy,|vxz|) → 头≡3D速度方向(构造性无倒飞);
    //   视角滑条camPitch自然旋转mesh(俯视看背/平视侧影/仰视看腹), 与鱼/昆虫统一。
    // CRITICAL: 二次积分与昆虫块相同 — 飞行力差分(flightAccel)二次积分。
    if(type==5u){
        float3 basicAccelB = accel;
        int bsv = clamp(int(shapeParam + 0.5), 0, 9); // 鸟种 0..9
        float flapPhaseB = frac(seed * 0.013) * 6.2832;
        float activityB = 0.5 + seedC * 1.0;
        int emitModeB = 0;
        float crossDirXB = 1.0;
        {
            int emIdM = int(p.extra.y);
            if(emIdM >= 0 && emIdM < uEmitterWindCount){
                emitModeB = int(emitters[emIdM].extraParams.x + 0.5);
                float dx = emitters[emIdM].dirCone.x;
                if(abs(dx) > 0.01) crossDirXB = sign(dx);
            }
        }

        // 尺度基准(风主#10592钦定): **图片宽度=300米** → m2pxB=内容域宽px/300
        // =世界px每米; 物种maxSpd=现实m/s, 气动/米尺度项×m2pxB — 图片放大/
        // 缩小视觉自然一致(旧×pxS致小图全体飞慢)。纯渲染幅度项保留pxS。
        float pxS = max(screenScale, 0.05);
        float m2pxB = (uImgContent.z > 1.0) ? uImgContent.z / 300.0 : 1024.0 / 300.0;

        // === 物种飞行特征参数 (全维分化) ===
        // maxSpd=现实巡航速度m/s(物种生物学实测, ×图片宽px/300米换算=风主#10592
        // 钦定基准, 图片放大/缩小视觉角速度自然一致) | seekF: 转向刚度
        // flapLift: 扇翅升力 | glide: 滑翔占比 | turnMax: 航路点扇区半角(rad)
        // legPer: 航段周期(s) | altB: 高度带(-1低~+1高) | zUse: 纵深(0~1) | bankG: 倾斜增益
        float maxSpdB, seekFB, flapLiftB, glideB, flockB;
        float turnMaxB, legPerB, altB, zUseB, bankGB;
        if(bsv==0){            // 麻雀: 灌丛短飞(burst快), 频繁小转向, 高频扇翅
            maxSpdB=10.0+activityB*3.0; seekFB=420.0; flapLiftB=60.0; glideB=0.05; flockB=0.0;
            turnMaxB=0.75; legPerB=1.8+frac(seed*0.371)*1.2; altB=0.0;  zUseB=0.32; bankGB=1.0;
        } else if(bsv==1){     // 燕子: 高速俯冲急转zigzag, 大纵深穿越
            maxSpdB=16.0+activityB*4.0; seekFB=800.0; flapLiftB=45.0; glideB=0.30; flockB=0.0;
            turnMaxB=1.35; legPerB=0.9+frac(seed*0.371)*1.1; altB=0.15; zUseB=0.55; bankGB=1.3;
        } else if(bsv==2){     // 老鹰: 大盘旋热气流滑翔(#10592强化: 长滑翔+顺气流悬浮)
            maxSpdB=14.0+activityB*3.0; seekFB=180.0; flapLiftB=30.0; glideB=0.85; flockB=0.0;
            turnMaxB=0.50; legPerB=9.0+frac(seed*0.371)*7.0;  altB=0.65; zUseB=0.40; bankGB=0.8;
        } else if(bsv==3){     // 大雁: 迁徙高速直线巡航(54-72km/h), 极少转向, 稳定节律
            maxSpdB=20.0+activityB*4.0; seekFB=350.0; flapLiftB=50.0; glideB=0.15; flockB=0.0;
            turnMaxB=0.35; legPerB=12.0+frac(seed*0.371)*8.0; altB=0.55; zUseB=0.18; bankGB=0.7;
        } else if(bsv==4){     // 白鹤: 优雅大弧线, 中高空长途快速
            maxSpdB=16.0+activityB*3.0; seekFB=260.0; flapLiftB=55.0; glideB=0.35; flockB=1.0;
            turnMaxB=0.60; legPerB=6.0+frac(seed*0.371)*4.0;  altB=0.35; zUseB=0.30; bankGB=0.9;
        } else if(bsv==5){     // 鸽群: 领飞梯队+快速大回路巡飞(赛鸽60-100km/h)
            maxSpdB=20.0+activityB*4.0; seekFB=500.0; flapLiftB=50.0; glideB=0.15; flockB=1.0;
            turnMaxB=1.0; legPerB=4.0; altB=0.0; zUseB=0.55; bankGB=1.2;
        } else if(bsv==6){     // 雀群: 领飞梯队+密集波浪行进
            maxSpdB=11.0+activityB*3.0; seekFB=450.0; flapLiftB=60.0; glideB=0.05; flockB=1.0;
            turnMaxB=1.1; legPerB=3.0; altB=0.0; zUseB=0.45; bankGB=1.2;
        } else if(bsv==7){     // 椋鸟: murmuration群飞鸟浪 — 整体直线巡航, 抵达画面
            // 边界才换向(见锚点段); 恒群(无落群孤鸟), 急转倾斜明显(bankG1.25)=鸟浪视觉
            maxSpdB=13.0+activityB*3.0; seekFB=650.0; flapLiftB=55.0; glideB=0.02; flockB=1.0;
            turnMaxB=0.50; legPerB=4.0; altB=0.10; zUseB=0.35; bankGB=1.25;
        } else if(bsv==8){     // 海鸥: 沿岸往返滑翔+悬停(40-50km/h)
            maxSpdB=13.0+activityB*3.0; seekFB=300.0; flapLiftB=40.0; glideB=0.55; flockB=1.0;
            turnMaxB=0.8; legPerB=5.0; altB=0.2; zUseB=0.60; bankGB=1.0;
        } else {               // 火烈鸟: 长途疾飞(生物学~90km/h)+低空线阵
            maxSpdB=24.0+activityB*5.0; seekFB=240.0; flapLiftB=58.0; glideB=0.20; flockB=1.0;
            turnMaxB=0.5; legPerB=7.0; altB=-0.6; zUseB=0.20; bankGB=0.8;
        }

        // 飞行速度倍率 vfxF: per-emitter (emitParams.w), 无归属回退 uTypeBuoyancy[4].w
        // (CPU端: typeBuoyancy[19]=昆虫vfxF回退槽 — 鸟与昆虫共用该回退值, 首个emitter优先)
        float flyMulB = 1.0;
        {
            int emIdFb = int(p.extra.y);
            float vfxFb = uTypeBuoyancy[4].w; // CPU回退槽 (typeBuoyancy[19])
            if(emIdFb >= 0 && emIdFb < uEmitterWindCount){
                vfxFb = emitters[emIdFb].emitParams.w;
            }
            flyMulB = clamp(vfxFb, 0.0, 3.0);
        }
        // 面板飞行速度=1 为原生(物种m/s×图片px每米, 风主钦定300米基准)
        // ×2=风主#10618钦定全体鸟飞行速度加倍(m2pxB基准下原生观感偏慢)
        maxSpdB *= flyMulB * m2pxB * 3.0;
        flapLiftB *= m2pxB;   // 气动升力同基准
        // 转向增益(物种机动性): seekF表×0.005 → 鹰0.9宽慢转/燕4.0急 darting
        // (速率参数不随flyMul/pxS缩放 — 慢动作时转向仍敏捷才是鸟)
        float alignKB = seekFB * 0.005;

        // === 目标生成 ===
        float3 boundsCenterB = (uBoundsMin.xyz + uBoundsMax.xyz) * 0.5;
        float3 boundsExtentB = (uBoundsMax.xyz - uBoundsMin.xyz) * 0.4;
        // z纵深全额 — 真纵深飞行产生透视近大远小+姿态纵深变化,
        // 深度排序已有mesh pass保障
        // 顶部/底部: 飞行范围=发射盒 (图片上/下 1/3)
        if(emitModeB==1 || emitModeB==2){
            int emIdB = int(p.extra.y);
            if(emIdB >= 0 && emIdB < uEmitterWindCount){
                boundsCenterB = emitters[emIdB].posShape.xyz;
                boundsExtentB = emitters[emIdB].sizeDir.xyz * 0.5;
            }
        }
        // 固定位置+半径 — 飞行活动范围=位置圆盘
        // 半径==0 → 活动范围=全图 (不覆盖目标域, 目标=uBounds)
        if(emitModeB==4){
            int emIdB = int(p.extra.y);
            if(emIdB >= 0 && emIdB < uEmitterWindCount){
                float3 esz = emitters[emIdB].sizeDir.xyz * 0.5;
                if(max(esz.x, max(esz.y, esz.z)) > 0.5){
                    boundsCenterB = emitters[emIdB].posShape.xyz;
                    // 半径>0: 最小活动半径防目标退化成单点原地打转
                    boundsExtentB = float3(max(esz.x, 60.0*pxS),
                                           max(esz.y, 60.0*pxS),
                                           max(esz.z, 60.0*pxS));
                }
            }
        }
        float3 targetB;
        float3 flockAnchor = float3(0.0, 0.0, 0.0);
        float3 anchorVelB = float3(0.0, 0.0, 0.0);   // 锚速(群分支赋值) — seek块移动编队控制用
        bool isFlock = (flockB > 0.5);
        // === 横穿种(#10592): 大雁3/白鹤4/火烈鸟9 全图模式默认川流横穿 ===
        // (椋鸟7不横穿#2327 — murmuration整群域内盘旋涌动, 换向不频繁)
        // 方向一致(每鸟终身固定=出生批hash, extra.z承载), 出图销毁(d2前进出口),
        // 反向图外缘随机重生(cs_emit批方向翻转) → 往返川流不息; 用户显式
        // mode1/2/3/4时尊重用户设置不启用(mode3本身即横穿)。
        bool isCrossB = (bsv==3 || bsv==4 || bsv==9) && emitModeB==0;
        if(isCrossB){
            // extra.w=出生批hash方向(±1; 0=非横穿兜底+1) — extra.z有配额语义禁用
            crossDirXB = (p.extra.w < 0.0) ? -1.0 : 1.0;
            if(bsv != 4) isFlock = true;   // 雁/火烈鸟=链式队形; 白鹤solo恒向
        }
        // === 海鸥群飞习性门槛(#10592): <20不群飞, <60半数不参与, ≥60仅1/3不参与 ===
        // emitterAlive=本发射器活鸟数(死亡归还/出生累加, 实时); 个体hash参与
        // 阈值+数量平滑带(15-25/55-65跨界渐变, 避免数量抖动时个体乒乓进出);
        // 不参与者走单鸟航路点=沿岸单独滑翔(真实海鸥松散群聚习性)。
        if(bsv==8 && isFlock){
            int emIdG8 = int(p.extra.y);
            int nG8 = 0;
            if(emIdG8 >= 0 && emIdG8 < 64)
                nG8 = int(counters[0].emitterAlive[emIdG8]);
            float joinP8 = smoothstep(15.0, 25.0, float(nG8)) * 0.5
                         + smoothstep(55.0, 65.0, float(nG8)) * (1.0 / 6.0);
            float rollG8 = frac(sin(seed * 0.7193) * 43758.5453);
            if(rollG8 > joinP8) isFlock = false;
        }
        // 群参数在flock分支外 (mode3横穿编队块在分支之后, 需复用)
        int memberN = 0;
        float spacing = 8.0 * m2pxB;   // 编队间距≈8m(300米基准)
        float flockSeed = 0.0;
        bool chase7 = false;   // 椋鸟7掉队标志(群分支槽位段赋值) — seek块限幅用

        if(!isFlock){
            // === 单鸟: 前向航路点走廊 (避免原地转向) ===
            // 目标恒在当前航向±turnMax扇区前方 → 永不到点悬停/原地掉头;
            // 航段周期到达即换新目标, 路径=平滑曲弧 (鱼同思路, 鸟屏幕XY主导)
            if(bsv==2){
                // 老鹰: 3D热气流大螺旋(#10592强化: 大盘旋半径0.55~0.80×域, 慢角速度,
                // 中心漂移域扩) — 热气流窗持久爬升(顺上升气流悬浮)/滑翔窗缓沉
                // (真3D: 螺旋半径含z分量+中心z慢漂 → 纵深穿越的盘旋)
                float eOrb = time*(0.11+frac(seed*0.061)*0.05)
                           * ((frac(seed*0.77)>0.5)?1.0:-1.0) + seed*0.13;
                float therm = 0.5+0.5*sin(time*0.11+seed*0.6);
                float3 ecc = boundsCenterB + float3(sin(time*0.035+seed)*boundsExtentB.x*0.45,
                                                    boundsExtentB.y*altB*0.8,
                                                    sin(time*0.021+seed*0.7)*boundsExtentB.z*0.50);
                float rE = boundsExtentB.x*(0.55+0.25*frac(seed*0.313));
                targetB = ecc + float3(cos(eOrb)*rE, 0.0, sin(eOrb)*rE*0.85);
                targetB.y += lerp(-boundsExtentB.y*0.18, boundsExtentB.y*0.68, therm);
                targetB = clamp(targetB, boundsCenterB - boundsExtentB*0.92,
                                           boundsCenterB + boundsExtentB*0.92);
            } else {
                // 雀/燕/雁/鹤: 经典航路点分解 — 水平航向扇区转向 + 高度带爬升角限幅引导 +
                // 深度带回归 (保留扇区+slopeMax限幅:
                // ①转向y分量0.5权重(翼型爬升弱于鱼)融入垂直通道,
                // 与带引导相加后统一slopeMax限幅=完整xy转向且防陡峭耦合;
                // ②z用域内带目标+行程限幅=持续纵深穿越)
                float slopeMaxB = (bsv==1) ? 0.80 : (bsv==0) ? 0.45
                               : (bsv==3) ? 0.22 : (bsv==2) ? 0.28 : 0.32; // 物种爬升极限
                float2 vXYB = vel.xy;
                float hLenB = length(vXYB);
                float2 hDirB = (hLenB > 6.0*m2pxB) ? vXYB / hLenB
                            : normalize(float2(cos(seed*3.1), sin(seed*2.3)*0.4) + float2(1e-4, 1e-4));
                float cycB = floor(time / legPerB + seed*0.01);
                float t1 = frac(sin(cycB * 12.9898 + seed * 78.233) * 43758.5453);
                float t2 = frac(sin(cycB * 93.989 + seed * 15.781) * 16384.0);
                float t3 = frac(sin(cycB * 45.123 + seed * 31.717) * 8192.0);
                float aT = (t1 - 0.5) * 2.0 * turnMaxB;
                float cT = cos(aT), sT = sin(aT);
                float2 hRotB = float2(hDirB.x*cT - hDirB.y*sT, hDirB.x*sT + hDirB.y*cT);
                float legLenB = (0.30 + 0.45*t3) * min(boundsExtentB.x*1.6, boundsExtentB.y*2.2);
                // 高度带: 物种偏好高度+航段散布 (垂直运动走带通道+转向通道, 统一限幅)
                float yAltB = boundsCenterB.y + altB*boundsExtentB.y*0.8
                            + (t3 - 0.5)*boundsExtentB.y*0.55;
                // 海鸥亲水(#10595): 单鸥目标高度压向水域上沿上方窄带(带内航段散布)
                if(bsv==8 && uWaterMaskActive > 0.5 && uFishPerspSpan.y > uFishPerspSpan.x){
                    float wTopY8s = lerp(boundsCenterB.y + boundsExtentB.y,
                                         boundsCenterB.y - boundsExtentB.y,
                                         uFishPerspSpan.x);
                    yAltB = wTopY8s + boundsExtentB.y * 0.16 * t3;
                }
                float dyNeedB = yAltB - pos.y;
                float dyLegB = clamp(dyNeedB, -slopeMaxB*legLenB, slopeMaxB*legLenB);
                // 转向y分量0.5权重+带引导 → 统一slopeMax爬升限幅
                float dyTotB = clamp(hRotB.y*legLenB*0.5 + dyLegB,
                                     -slopeMaxB*legLenB, slopeMaxB*legLenB);
                // 深度带目标(域内回归=持续纵深穿越)
                float zAltB = boundsCenterB.z + (t2 - 0.5) * 1.6 * boundsExtentB.z;
                float dzMaxB = max(90.0*pxS, zUseB*legLenB);
                float dzLegB = clamp(zAltB - pos.z, -dzMaxB, dzMaxB);
                targetB = pos + float3(hRotB.x*legLenB, dyTotB, dzLegB);
                // 钳回活动域 (走廊+钳制=近边自然柔和转弯, 不撞墙急折)
                targetB = clamp(targetB, boundsCenterB - boundsExtentB*0.92,
                                           boundsCenterB + boundsExtentB*0.92);
            }
            // 物种轨迹节律修饰: 高度带上的节律波动 (爬升角限幅自动约束其速度)
            if(bsv==0){
                // 麻雀: 弹跳式短波
                targetB.y += sin(time*2.0 + seed*0.3) * boundsExtentB.y * 0.03;
            } else if(bsv==1){
                // 燕子: 俯冲-拉起大摆
                targetB.y += sin(time*0.7 + seed*0.5) * boundsExtentB.y * 0.25;
            } else if(bsv==4){
                // 白鹤: 优雅慢弧
                targetB.y += sin(time*0.35 + seed*0.4) * boundsExtentB.y * 0.11;
            }
        } else {
            // === 鸟群: 行进式锚点 + 锚速解析导数 + 编队槽位 ===
            // 群体必须"整体快速飞行不原地停留" — 锚点恒运动(大幅行进
            // Lissajous), 成员速度匹配锚速(移动编队控制, 见seek块)
            int emIdG = int(p.extra.y);
            // 椋鸟(#10933): 不论几个椋鸟发射器都合成一个群 — flockSeed恒0
            // (全局锚点/全局头鸟轮值), 其他鸟种仍按发射器分群
            flockSeed = (bsv==7) ? 0.0 : float(emIdG >= 0 ? emIdG : 0);
            // 椋鸟(#2327): 鸟浪群半径 — 密度×4基准21m(#10931, 原42m);
            // 涌现半径调节目标与重生扫描共用; 体积∝数量(300只基准), 支持至5000只
            float rmM7 = 0.0;
            if(bsv==7){
                float nA7 = 300.0;
                if(emIdG >= 0 && emIdG < 64)
                    nA7 = max(float(counters[0].emitterAlive[emIdG]), 8.0);
                rmM7 = 21.0 * m2pxB * (0.55 + 0.45 * pow(nA7 / 300.0, 1.0 / 3.0));
                if(emitModeB == 4)
                    rmM7 = min(rmM7, 0.7 * max(boundsExtentB.x, boundsExtentB.y));
            }
            float gT = time * 0.045 + flockSeed * 0.37;
            float3 anchor;
            float3 anchorVel = float3(0.0, 0.0, 0.0);   // 锚速(解析导数) — 成员速度匹配的流动主体
            if(bsv==8){
                // 海鸥: 沿岸往返 — X往复(峰值~1.1×巡航) + 纵深大弧穿越 (3D斜切画面)
                // 亲水(#10595): 水面mask激活时锚点y压向水域上沿上方空中带(0~0.2×域高
                // 带内起伏) — 海鸥贴水面飞行习性; 无水图保持原全域起伏。
                float bA = gT * 6.2832;
                float anchY8 = sin(bA * 2.3 + flockSeed) * boundsExtentB.y * 0.12;
                float anchYv8 = cos(bA * 2.3 + flockSeed) * boundsExtentB.y * 0.12
                              * (2.3 * 6.2832 * 0.045);
                if(uWaterMaskActive > 0.5 && uFishPerspSpan.y > uFishPerspSpan.x){
                    // 水域v域顶沿的世界y(图片v: 0顶→1底; 世界y向上=反向)
                    float wTopY8 = lerp(boundsCenterB.y + boundsExtentB.y,
                                        boundsCenterB.y - boundsExtentB.y,
                                        uFishPerspSpan.x);
                    float band8 = boundsExtentB.y * 0.20;
                    anchY8 = wTopY8 + band8 * (0.5 + 0.5 * sin(bA * 2.3 + flockSeed));
                    anchYv8 = cos(bA * 2.3 + flockSeed) * band8 * 0.5
                            * (2.3 * 6.2832 * 0.045);
                }
                anchor = boundsCenterB + float3(sin(bA) * 0.9 * boundsExtentB.x * 0.50,
                                                anchY8,
                                                sin(gT * 3.7 + flockSeed) * boundsExtentB.z * 0.80);
                anchorVel = float3(cos(bA) * 0.9 * boundsExtentB.x * 0.50 * (6.2832 * 0.045),
                                   anchYv8,
                                   cos(gT * 3.7 + flockSeed) * boundsExtentB.z * 0.80 * (3.7 * 0.045));
            } else if(bsv==9){
                // 火烈鸟: 低空线阵 — 低空缓慢横移, 纵深浅摆
                anchor = boundsCenterB + float3(sin(gT * 6.2832) * boundsExtentB.x * 0.35,
                                                -boundsExtentB.y * 0.55,
                                                sin(gT * 3.1 + flockSeed) * boundsExtentB.z * 0.30);
                anchorVel = float3(cos(gT * 6.2832) * boundsExtentB.x * 0.35 * (6.2832 * 0.045),
                                   0.0,
                                   cos(gT * 3.1 + flockSeed) * boundsExtentB.z * 0.30 * (3.1 * 0.045));
            } else if(bsv==5){
                // 鸽群: 快速大回路巡飞 — 主椭圆xz恒速行进(椭圆
                // |v|无零点、方向连续旋转永不折返; Lissajous极值速度过零
                // +180°折返会让成员小半径急转) + 慢调制y/z(路径不重复)
                // 标定: |v|∈[0.6,1.35]×巡航 均值0.9×, 转弯率≈wP(0.19-0.23rad/s)
                float wP = 0.29 + frac(flockSeed * 0.11) * 0.05;
                float thP = time * wP + flockSeed * 1.7;
                // ω与Rx配比: 锚峰值≈cap1.12×巡航;
                // z半轴必须绑Ez — 绑Ex时宽屏Ex≫Ez会让锚z最大≫oob线
                // → 整群周期性z越界即杀
                float RxP = boundsExtentB.x * 0.62;
                float RzP = boundsExtentB.z * 0.66;
                anchor = boundsCenterB + float3(cos(thP) * RxP,
                                                sin(time * wP * 0.5 + flockSeed * 1.3) * boundsExtentB.y * 0.30,
                                                sin(thP) * RzP)
                        + float3(0.0, 0.0, sin(time * wP * 0.37 + flockSeed * 3.7) * boundsExtentB.z * 0.12);
                anchorVel = float3(-sin(thP) * RxP * wP,
                                   cos(time * wP * 0.5 + flockSeed * 1.3) * boundsExtentB.y * 0.30 * (wP * 0.5),
                                   cos(thP) * RzP * wP
                                   + cos(time * wP * 0.37 + flockSeed * 3.7) * boundsExtentB.z * 0.12 * (wP * 0.37));
            } else if(bsv==6){
                // 雀群: 密集体波浪行进 — 主椭圆xz恒速行进(同鸽群, 幅度略小) +
                // 慢调制 + 同步波浪(慢化1.3rad/s)
                // 标定: |v|∈[0.56,1.42]×巡航 常态≈1.0×巡航全速行进
                float wS = 0.40 + frac(flockSeed * 0.13) * 0.06;
                float thS = time * wS + flockSeed;
                // ω与Rx配比使锚峰值≈cap; z半轴绑Ez
                float RxS = boundsExtentB.x * 0.52;
                float RzS = boundsExtentB.z * 0.62;
                anchor = boundsCenterB + float3(cos(thS) * RxS,
                                                sin(time * wS * 0.5 + flockSeed * 2.0) * boundsExtentB.y * 0.28,
                                                sin(thS) * RzS)
                        + float3(0.0, 0.0, sin(time * wS * 0.4 + flockSeed * 4.1) * boundsExtentB.z * 0.12);
                anchorVel = float3(-sin(thS) * RxS * wS,
                                   cos(time * wS * 0.5 + flockSeed * 2.0) * boundsExtentB.y * 0.28 * (wS * 0.5),
                                   cos(thS) * RzS * wS
                                   + cos(time * wS * 0.4 + flockSeed * 4.1) * boundsExtentB.z * 0.12 * (wS * 0.4));
            } else if(bsv==7){
                // 椋鸟(#2327v9): 头鸟航线 — 主航道=画面平面(xy)三角波billiard
                // (每轴速率恒定, 触画面边界瞬时反射=允许一半出图#10928, 换向
                // 不频繁), 段状态机叠加: 62%直线巡航/18%大盘旋(整圈闭合R≈半屏)/
                // 20%上下波浪(双周期正弦窗) — 风主钦定头鸟不能只单纯左右直飞。
                // 航线纯解析无状态, 全群共享同一条航线(v7相位锁不破坏);
                // 速度=±1.5s中心差分(触壁折点平滑成~3s急转轮#10928)。
                float hhX7 = frac(sin(flockSeed * 0.113 + 1.7) * 43758.5453);
                float hhY7 = frac(sin(flockSeed * 0.271 + 3.1) * 26211.31);
                float hhP7 = frac(sin(flockSeed * 0.331 + 7.9) * 9271.33);
                float sgX7 = (hhX7 < 0.5) ? -1.0 : 1.0;
                float2 dM7 = normalize(float2(sgX7 * (0.88 + 0.12 * hhX7),
                                              (hhY7 - 0.5) * 0.30));
                // 锚点速度/换向面必须群共享(v7根因修复): 逐鸟activityB/逐
                // emitterAlive会让300只鸟锚点相位渐行漂移=鸟群散带!
                // 群共享飞行速度倍率(v8): uTypeBuoyancy[19]=首个鸟emitter的
                // vfxF(C++回退槽) — 面板飞行速度滑条×3时群速同步×3(#10931:
                // 旧版锚速不随滑条=群速不变个体蚊群化); 共享值=全群同相位。
                float flyMul7 = uTypeBuoyancy[4].w;
                flyMul7 = (flyMul7 > 0.05) ? clamp(flyMul7, 0.0, 3.0) : 1.0;
                float cru7 = 13.0 * m2pxB * 3.0 * flyMul7;
                float spdM7 = cru7 * 0.65;   // 群巡游速=鸽子同速~130px/s(#10931v8)
                // 换向面=画面矩形(v9修正): uBounds物理域≫画面(v5"上缘裁切"即
                // 群心飞出画面顶边的证据!) — 航线必须按画面半宽高(uImgContent)
                // 定界, 扣群半径1.3×裕量=群心永远留在画面内(边缘鸟探出=允许
                // 一半出图#10928); 触画面边即整体反射飞向另一边(不滞留)。
                float rmBase7 = 21.0 * m2pxB;
                float2 imgH7 = (uImgContent.z > 1.0) ? float2(uImgContent.z, uImgContent.w) * 0.5
                                                     : float2(768.0, 416.0);
                float2 limM7 = max(imgH7 - rmBase7 * 1.3, float2(40.0, 40.0));
                float2 ratM7 = spdM7 * dM7 / (4.0 * max(limM7, float2(1.0, 1.0)));
                float2 phsM7 = float2(hhP7, frac(hhP7 + 0.31));
                float wz7 = 0.043 + hhY7 * 0.02;               // 纵深漂移角频率
                float segPer7 = 22.0;                          // 航线段长(s)
                float R97 = min(limM7.x, limM7.y) * 0.85;      // 大盘旋半径≈半屏直径的一半
                float3 routeP7[3];
                [loop] for (int q7 = 0; q7 < 3; q7++){
                    float tt7 = (q7 == 0) ? time : ((q7 == 1) ? time + 1.5 : time - 1.5);
                    // 主航道三角波(tri(u)=1-4|frac(u+0.25)-0.5|, 斜率±4)
                    float2 triQ7 = 1.0 - 4.0 * abs(frac(ratM7 * tt7 + phsM7 + 0.25) - 0.5);
                    // #10931: 群位置偏好=3D远处(+z)+高处(画面上半部: y带在lim内偏上)
                    float3 pQ7 = float3(boundsCenterB.x + limM7.x * triQ7.x,
                                        boundsCenterB.y + limM7.y * (0.55 + 0.20 * triQ7.y),
                                        boundsCenterB.z + boundsExtentB.z * (0.42 + 0.40 * sin(tt7 * wz7 + hhP7 * 6.2832)));
                    // 段状态机: hash<0.62直线/0.62-0.80大盘旋/>=0.80上下波浪
                    float segQ7 = floor(tt7 / segPer7);
                    float phSQ7 = frac(sin(segQ7 * 0.3713 + 5.3) * 43758.5453);
                    if (phSQ7 >= 0.62){
                        float segTQ7 = (tt7 - segQ7 * segPer7) / segPer7;
                        // smoothstep包络C1连续, 偏移项首尾归零=衔接主航道
                        float wSQ7 = smoothstep(0.06, 0.26, segTQ7)
                                   * (1.0 - smoothstep(0.74, 0.94, segTQ7));
                        float th0Q7 = frac(sin(segQ7 * 2.517 + 8.9) * 26211.31) * 6.2832;
                        if (phSQ7 < 0.80){
                            // 大盘旋: 整圈闭合 O'(u)=R*(cos(2πu+θ0)-cosθ0, sin(2πu+θ0)-sinθ0)
                            float2 orbQ7 = R97 * (float2(cos(6.2832 * segTQ7 + th0Q7),
                                                         sin(6.2832 * segTQ7 + th0Q7))
                                                - float2(cos(th0Q7), sin(th0Q7)));
                            pQ7.xy += wSQ7 * orbQ7;
                        } else {
                            // 上下波浪: 双周期正弦窗(sin4πu·sinπu)首尾归零, 幅度画面高1/4内
                            pQ7.y += wSQ7 * limM7.y * 0.28 * sin(6.2832 * 2.0 * segTQ7)
                                                 * sin(3.1416 * segTQ7);
                        }
                    }
                    // 群心安全域钳制(画面内扣群半径裕量)=整群永不全部出画
                    pQ7.xy = clamp(pQ7.xy, boundsCenterB.xy - limM7, boundsCenterB.xy + limM7);
                    routeP7[q7] = pQ7;
                }
                anchor = routeP7[0];
                anchorVel = (routeP7[1] - routeP7[2]) / 3.0;   // ±1.5s中心差分锚速
            }
            flockAnchor = anchor;
            anchorVelB = anchorVel;    // 传出锚速: 成员速度匹配=整体随群飞行(不停留)

            // 编队槽位: 雀/鸽群=领飞梯队; 椋鸟=鸟浪球; 海鸥/火烈鸟有序阵型
            // slotIdx: 粒子seed派生的稳定成员编号 (0..~31)
            float memberF = frac(sin(seed * 0.7193) * 43758.5453);
            memberN = int(memberF * 31.0);
            float rowF = floor(memberN / 7.0 + 0.5);        // 每排7只
            float colF = glslMod(float(memberN), 7.0) - 3.0;    // -3..+3
            float sideS = (colF >= 0.0) ? 1.0 : -1.0;       // 左右翼
            float colA = abs(colF);                          // 距中轴
            // 阵型基础间距 (px, 随体型; 椋鸟鸟浪球用RM独立计算)
            spacing = ((bsv==9) ? 11.0 : 8.0) * m2pxB;

            // === 领飞粒子(寿终轮换) + 成员分离力 ===
            // 领飞者: 时间片轮换(任期鸽15s/雀12s, 步进7与32互素遍历全员;
            // 任期到=老领飞退位居后=寿终轮换; 用户有限寿命下领飞者寿终时
            // 扫描捕获不到→跟随者自动以锚点为领航直到下任接替=自然顺位)。
            // 领飞者目标=锚点全速领航; 跟随者槽位=领飞者实际位置后方梯队。
            int leaderId = -1;
            float3 leaderPosB = anchor;
            bool leaderAliveB = false;
            // 椋鸟7掉队孤鸟: 槽位段赋值chase7(槽距>1.8RM=脱离群体→seek块×3巡航直追)
            if(bsv==5 || bsv==6){
                // (mode3不扫描 — 恒速刚体架构无前沿/领队依赖)
                // 椋鸟7不扫描(#10931风主钦定): 鱼式涌现邻域链易成线状, 椋鸟走
                // 解析鸟浪球槽位(成团+形态拍频变化), O(1)/鸟无扫描=高性能
                float leaderTerm = (bsv==5) ? 15.0 : 12.0;
                leaderId = int(glslMod(floor(time / leaderTerm) * 3.0 + floor(flockSeed), 32.0));
                // 领飞者捕获+分离力 (boids邻域扫描; 捕获前移到槽位前,
                // break须已捕获领飞者; q.angVel.y=seed→memberN同款哈希)
                float3 sepB = float3(0.0, 0.0, 0.0);
                int nBd = 0;
                int spanBd = int(uFrameParams.y);
                if(spanBd > 4096) spanBd = 4096;
                float sepRadB = max(size * 3.0, 8.0 * m2pxB);
                [loop] for(int k = 0; k < spanBd; k++){
                    if(k == int(idx)) continue;
                    Particle q = particles[k];
                    if(q.velLife.w <= 0.0) continue;
                    if(uint(q.typeColor.x) != 5u) continue;
                    if(abs(q.typeColor.y - p.typeColor.y) > 0.5) continue;  // 同种bsv
                    if(abs(q.extra.y - p.extra.y) > 0.5) continue;          // 同发射器
                    if(!leaderAliveB){
                        int qMemN = int(frac(sin(q.angVel.y * 0.7193) * 43758.5453) * 31.0);
                        if(qMemN == leaderId){
                            leaderPosB = q.posSize.xyz;
                            leaderAliveB = true;
                        }
                    }
                    float3 dq = q.posSize.xyz - pos;
                    float d2 = dot(dq, dq);
                    if(d2 < sepRadB*sepRadB && d2 > 1e-3){
                        float d = sqrt(d2);
                        sepB -= dq * ((1.0 - d/sepRadB) / max(d, 0.5));
                        nBd++;
                    }
                    if(nBd > 23 && leaderAliveB) break;
                }
                accel += sepB * 300.0;
            }

            // 航向由seek力自然对齐 (锚点运动方向数值微分已废弃)
            // 编队偏移 (世界系近似: 以锚点航向≈X为主, 简化为水平排布+深度)
            if(bsv==7){
                // 椋鸟(#2327v5): 解析鸟浪球槽位(风主#10931钦定弃用鱼式涌现邻域链
                // — 链式跟随易成线状, 对椋鸟不合适) — hash连续球壳分布(群边界清晰,
                // 支持任意群规模至5000) + 前区壳加密(4.7%成员置于行进向fw≥0.44前
                // 壳=前缘密度+20%轮廓锋面) + 三半轴双频拍频强调制(周期24-88s,
                // 压扁/拉长交替=整体清晰形不断自动随机变化, 破圆柱) + 方位2/3阶
                // 瓣波(轮廓起皱非圆) + 沿航向相干行波(鸟浪涌动)。密度×4: RM基准
                // 21m(rmM7)。掉队孤鸟: 槽距>1.8RM → ×3巡航直追槽位(#10931)。
                float RM = rmM7;
                // 局部系: fwd=锚速向(群前缘), sd=水平侧, up=垂直
                float3 fwdA7 = anchorVel / max(length(anchorVel), 1e-3);
                float3 sdA7 = normalize(cross(float3(0.0, 1.0, 0.0), fwdA7) + float3(1e-4, 0.0, 0.0));
                float3 upA7 = cross(fwdA7, sdA7);
                // 成员hash槽位(seed派生稳定; 连续域=天然支持5000+无槽位耗尽)
                float h1 = frac(sin(seed * 0.1913) * 43758.5453);
                float h2 = frac(sin(seed * 0.3117) * 43758.5453);
                float h3 = frac(sin(seed * 0.2711) * 43758.5453);
                float h4 = frac(sin(seed * 0.4141) * 43758.5453);
                float h5 = frac(sin(seed * 0.5387) * 43758.5453);
                float3 dir7;
                if(h4 < 0.047){
                    // 前区壳成员: fw∈[0.44,1.0]边缘环带(前壳加密=+20%锋面轮廓)
                    float fw7 = 0.44 + 0.56 * h1;
                    float rr7 = sqrt(max(0.0, 1.0 - fw7 * fw7));
                    float aa7 = h5 * 6.2832;
                    dir7 = float3(cos(aa7) * rr7, sin(aa7) * rr7 * 0.85, fw7);
                } else {
                    // 全群成员: 单位球hash均匀; fwd分量微后偏0.06平衡前壳增密重心
                    float ct7 = 1.0 - 2.0 * h1;
                    float st7 = sqrt(max(0.0, 1.0 - ct7 * ct7));
                    dir7 = float3(st7 * cos(h2 * 6.2832), ct7, st7 * sin(h2 * 6.2832));
                    dir7.z -= 0.06;
                }
                // 径向壳层(r=h^0.3偏外): 外缘密度高=群边界清晰(壳内疏边缘实)
                float3 u7 = normalize(dir7 + float3(1e-5, 0.0, 0.0));
                // 方位低阶瓣波(2/3阶缓慢异相旋转): 轮廓起皱非圆=整体形随机变化
                float az7 = atan2(u7.x, u7.z);
                float lob7 = 0.20 * sin(az7 * 2.0 + time * 0.089 + flockSeed * 1.1)
                           + 0.12 * sin(az7 * 3.0 - time * 0.057 + flockSeed * 2.9);
                float r7 = pow(h3, 0.30) * max(1.0 + lob7, 0.35);
                // 沿航向相干行波: 前部先涌起向后传播=murmuration涌动(全体一致行动)
                r7 *= max(1.0 + 0.13 * cos(u7.z * 2.4 - time * 0.55 + flockSeed * 3.0), 0.3);
                // 整体形(v8): 三半轴异相呼吸(周期8-40s, 幅度±40-45%) — 秒级
                // 可见压扁/拉长交替(鸟浪瞬变形态#10931; 旧0.047-0.127rad/s太慢
                // =30秒内看不出变化="永远球状")
                float pA7 = flockSeed * 1.31 + 0.7;
                float pB7 = flockSeed * 2.17 + 2.3;
                float pC7 = flockSeed * 3.11 + 4.9;
                float aS7 = 1.00 + 0.42 * sin(time * 0.31 + pA7) + 0.20 * sin(time * 0.17 + pB7);
                float aU7 = 0.82 + 0.36 * sin(time * 0.24 + pC7) + 0.16 * sin(time * 0.13 + pA7);
                float aF7 = 1.05 + 0.44 * sin(time * 0.27 + pB7) + 0.20 * sin(time * 0.16 + pC7);
                float3 s7 = float3(u7.x * aS7, u7.y * aU7, u7.z * aF7) * r7;
                // 世界系槽位
                float3 slot7 = sdA7 * s7.x + upA7 * s7.y + fwdA7 * s7.z;
                targetB = anchor + slot7 * RM;
                // 群体相干起伏(沿航向慢波) + 微弱个体漂移(有机感, 幅度小不成蚊群)
                targetB.y += sin(time * 0.55 - u7.z * 2.0 + flockSeed * 3.0) * 7.0 * m2pxB;
                float mAng7 = time * (0.10 + h5 * 0.08) + h4 * 6.2832;
                targetB.xz += float2(cos(mAng7), sin(mAng7)) * 5.0 * m2pxB;
                // 掉队孤鸟(#10931): 距自己槽位>1.8RM=脱离群体(重生鸟/被甩出者)
                chase7 = (length(targetB - pos) > RM * 1.8);
                // 真头鸟(风主钦定#2327v7): 固定rank窗≈1.5只头鸟 — 单独决策飞行,
                // 目标=锚点(群心)前方2RM=群前极点, 独立于成员槽位晶格; 目标钳制
                // 在画面域内(图域半宽=ext×1.25, ×0.97裕量)=头鸟绝不出图/出屏;
                // 头鸟死后rank窗内下只自然接任。成员槽位锚定共享锚点=整体跟着
                // 头鸟(锚点)在图片左右来回飞(#10931)。
                float nA7h = 300.0;
                {
                    int emIdH7 = int(p.extra.y);
                    if(emIdH7 >= 0 && emIdH7 < 64)
                        nA7h = max(float(counters[0].emitterAlive[emIdH7]), 8.0);
                }
                float hR7 = frac(sin(seed * 0.911) * 43758.5453);
                bool isHead7 = (hR7 < 1.5 / nA7h);
                if(isHead7){
                    // 头鸟骑在前缘(1.1RM≤前壳包络) — 引领大群但不脱离
                    // (#10931v8: 旧2RM+群心滞后=头鸟远远冲在大群前方成小团)
                    float3 headT7 = anchor + fwdA7 * (RM * 1.1);
                    headT7 = clamp(headT7,
                                   boundsCenterB - boundsExtentB * 1.2125,
                                   boundsCenterB + boundsExtentB * 1.2125);
                    targetB = headT7;
                    chase7 = false;   // 头鸟永不按掉队处理
                }
            } else if(bsv==9){
                // 火烈鸟: 低空线阵 (横排紧密)
                targetB = anchor + float3(colF * spacing, 0.0, rowF * spacing * 0.6);
                targetB.y += sin(time * 1.1 + memberN * 0.9) * 4.0;
            } else if(bsv==8){
                // 海鸥: 松散弧形带
                targetB = anchor + float3(colF * spacing * 1.3, sin(colA) * 10.0,
                                          rowF * spacing * 0.8);
                // 海鸥悬停: 偶发定点悬停 (槽位静止+上下浮)
                bool hoverSlot = (memberN == 0);
                if(hoverSlot) targetB.y += sin(time * 2.2) * 18.0;
            } else {
                // 雀/鸽群: 领飞梯队 — 领飞者锚点领航, 跟随者沿行进方向
                // 逐级后退(sqrt压缩)+横向/纵向hash散布 (避免"乱作一团像蚊群")
                float3 vDirL = anchorVel / max(length(anchorVel), 1e-3);
                float3 sideL = normalize(float3(-vDirL.z, 0.0, vDirL.x) + float3(1e-5, 0.0, 0.0));
                bool isLeaderB = (memberN == leaderId);
                if(isLeaderB){
                    targetB = anchor;
                    targetB.y += sin(time * 1.1 + memberF * 6.0) * 8.0;   // 头鸟节律起伏
                } else {
                    float rankF = float((memberN - leaderId + 32) % 32);
                    float latH = frac(sin(seed * 0.1913) * 43758.5453);
                    float widH = frac(sin(seed * 0.3117) * 43758.5453);
                    float upH  = frac(sin(seed * 0.2711) * 43758.5453);
                    float backD = spacing * (1.0 + sqrt(rankF) * 1.3);
                    float latD  = (latH - 0.5) * 2.0 * spacing * (1.2 + widH * 1.8);
                    float upD   = (upH - 0.5) * 2.0 * spacing * 1.1;
                    // 参照=领飞者实际位置75%+锚点25%(锚点连续→轮换过渡柔, 领飞者仍实领)
                    float3 leadRef = lerp(leaderPosB, anchor, 0.25);
                    targetB = leadRef - vDirL * backD + sideL * latD + float3(0.0, upD, 0.0);
                }
                // 雀群特有: 密集同步波浪起伏 (1.3rad/s 波浪行进特征)
                if(bsv==6) targetB.y += sin(time * 1.3 + flockSeed * 3.0) * 22.0;
                // 鸽群特有: 成员各自慢漂旋 (8-13px/s 慢漂有机感)
                if(bsv==5){
                    float mAng = time * (0.35 + memberF * 0.25) + memberF * 6.2832;
                    targetB.xz += float2(cos(mAng), sin(mAng)) * 22.0;
                }
            }
        }

        // === 水平近边回拉 (与鱼同构) ===
        // 边缘带(>0.70域)内目标xy向域心回拉0.35×ext(k²平滑) — 走廊自然弧线折返,
        // 防止小域"目标钳到边缘=直奔墙硬钳反弹"的左右来回; mode3恒向豁免(下块覆盖)
        // 椋鸟7豁免(#2327): 槽位合法延伸到画面边界(换向面已扣群半径), 回拉会把
        // 鸟浪前缘提前拽向域心=没到边界就转向+前缘被压扁。
        if(emitModeB != 3 && bsv != 7){
            float2 relXYB = targetB.xy - boundsCenterB.xy;
            float2 eXYB = max(float2(boundsExtentB.x, boundsExtentB.y), float2(1e-3, 1e-3));
            float2 pullB = clamp((abs(relXYB) - 0.70*eXYB) / (0.30*eXYB), float2(0.0, 0.0), float2(1.0, 1.0));
            targetB.xy -= sign(relXYB) * pullB * pullB * 0.35 * eXYB;
        }

        // === 逆风侧链式跟随人字阵 — 前方最近粒子 ===
        // 每鸟扫描"前方最近的同群鸟"(x·dir最小正距离)并跟随其后方槽位:
        // 链式排布自然收敛成两翼人字(memberN定左右翼/层级); 队首(无前方者)
        // 恒速领航; 前方者出图→自动接上更前一只=无缝轮换。一字/人字变形
        // 仅收放z侧向(x槽位恒定=零速度影响)。出生/销毁都在图片外部。
        // 横穿种(#10592): isCrossB同走本块(方向=extra.z, 批间相向各成链
        // —ahead3按各自方向过滤, 交会不误接)。
        if(emitModeB==3 || isCrossB){
            if(isFlock){
                float wobY3 = sin(time * 0.9 + seed * 6.2832) * 8.0 * pxS;   // 个体起伏
                float3 nearPosB = float3(0.0, 0.0, 0.0);
                float nearD3 = 1e9;
                bool hasNearB = false;
                {
                    int span3 = int(uFrameParams.y);
                    if(span3 > 4096) span3 = 4096;
                    [loop] for(int k = 0; k < span3; k++){
                        if(k == int(idx)) continue;
                        Particle q = particles[k];
                        if(q.velLife.w <= 0.0) continue;
                        if(uint(q.typeColor.x) != 5u) continue;
                        if(abs(q.typeColor.y - p.typeColor.y) > 0.5) continue;  // 同种
                        if(abs(q.extra.y - p.extra.y) > 0.5) continue;          // 同发射器
                        float ahead3 = (q.posSize.x - pos.x) * crossDirXB;
                        if(ahead3 > 1.0 && ahead3 < nearD3){      // 严格在前方且最近
                            nearD3 = ahead3;
                            nearPosB = q.posSize.xyz;
                            hasNearB = true;
                        }
                    }
                }
                // 槽位: 前方最近者后方backD + z侧向latD (左右翼=memberN符号)
                float colF3 = glslMod(float(memberN), 7.0) - 3.0;
                float colA3 = abs(colF3);
                float side3 = (colF3 >= 0.0) ? 1.0 : -1.0;
                float sp3 = spacing * 1.1;
                float backD3 = sp3 * (0.7 + colA3 * 0.32);       // 翼外逐级后退(两形同x)
                // 一字/人字morphing: 仅z侧向收放(6~20s周期, 段末25%平滑过渡)
                float formPer = 6.0 + frac(flockSeed * 0.617) * 14.0;
                float phM = frac(time / formPer + flockSeed);
                float segM = floor(time / formPer + flockSeed);
                bool lineNowM = frac(sin(segM * 91.7) * 43758.5453) < 0.5;
                bool lineNxtM = frac(sin((segM + 1.0) * 91.7) * 43758.5453) < 0.5;
                float morphM = smoothstep(0.75, 1.0, phM);
                float toLine = (lineNowM == lineNxtM) ? (lineNxtM ? 1.0 : 0.0)
                             : lerp(lineNowM ? 1.0 : 0.0, lineNxtM ? 1.0 : 0.0, morphM);
                float latV3 = side3 * colA3 * sp3 * 0.85;        // 人字: 两翼展开
                float latL3 = side3 * colA3 * sp3 * 0.12;        // 一字: 近乎同列
                float latD3 = lerp(latV3, latL3, toLine);
                float upD3 = sin(time * 0.7 + float(memberN) * 1.7) * 5.0 * pxS;
                if(hasNearB){
                    // 跟随者: 槽位在前方最近者后方 (温和追赶, k=0.35)
                    targetB = nearPosB - float3(crossDirXB * backD3, 0.0, 0.0)
                            + float3(0.0, upD3, latD3);
                    anchorVelB = float3(crossDirXB, 0.0, 0.0) * maxSpdB;
                } else {
                    // 队首: 恒速领航 + 群级慢漂(z向, 全群同相=领航节奏)
                    float wobZ3 = sin(time * 0.13 + flockSeed * 2.1) * 12.0 * pxS;
                    float3 dirW3 = normalize(float3(crossDirXB * 3000.0, wobY3, wobZ3));
                    if(isCrossB){
                        // 横穿种大盘旋(#10592): y大幅慢摆(方向分量±0.15≈±8.5°,
                        // 波长~45s) → 大S弧线盘旋横穿(半程y漂移≈图高1/4)
                        float swayY3 = sin(time * (0.13 + frac(flockSeed * 0.37) * 0.05)
                                           + flockSeed * 2.3) * 450.0;
                        // 大盘旋(风主#10592强化): 水平面航向慢摆±18°级(1000/3000)
                        // =迁徙大S弧线盘旋; 旧z摆≈7px只有莫名小转弯
                        float swayZ3 = sin(time * (0.10 + frac(flockSeed * 0.29) * 0.04)
                                           + flockSeed * 1.7) * 1000.0;
                        dirW3 = normalize(float3(crossDirXB * 3000.0, swayY3, swayZ3));
                    }
                    anchorVelB = dirW3 * maxSpdB;
                    targetB = pos + dirW3 * 400.0;
                }
            } else {
                // 单鸟: 恒速直线横穿 (arrive-seek远目标→恒速巡航)
                if(isCrossB){
                    // 白鹤大盘旋横穿: 大幅慢摆弧线(优雅慢弧物种特征强化)
                    float swayS5 = sin(time * (0.11 + frac(seed * 0.31) * 0.06)
                                       + seed * 6.2832) * 450.0;
                    float swayZ5 = sin(time * 0.11 + seed * 3.1) * 1000.0;   // 大盘旋航向摆
                    targetB = pos + normalize(float3(crossDirXB * 3000.0, swayS5, swayZ5)) * 400.0;
                } else {
                    targetB = pos + float3(crossDirXB * 3000.0, 0.0, 0.0);
                }
            }
        }



        // === Seek → Reynolds速度匹配转向 (转向率有界=平滑弧线, 避免急翻) ===
        // (位置seek大力会在速度饱和下产生瞬时甩头 — Reynolds转向行为学标准形:
        // 期望速度=巡航×目标方向(近目标35%减速), 比例控制器kAlign收敛 →
        // 转向率≈alignKB(0.9~4.0 rad/s物种分化), 速度方向恒连续可微。)
        float3 toTargetB = targetB - pos;
        float distB = length(toTargetB);
        float3 velDesB = vel;              // 统一期望速度(默认=维持当前=零seek力)
        if(distB > 1.0 && maxSpdB > 1.0){
            if(isFlock){
                // 群: 移动编队控制 — 期望速度=锚速+槽位恢复项。
                // 成员速度匹配锚点=随群整体飞行, 无arrive减速→永不停留原地;
                // 恢复项把脱槽成员拉回槽位; 限幅×巡航(短暂超速追槽, 稳态≈锚速;
                // 椭圆锚速标定: 鸽|v|∈[0.6,1.35]×巡航均值0.9×, 雀[0.56,1.42]×均值1.0×)。
                // 椋鸟(#2327): 恢复2.6/s+限幅1.35×=强边界(无落群孤鸟, 群缘清晰;
                // 增益略升=群体一致咬合相干槽位, 抑制追槽抖动=去"蚊群"感)。
                // mode3: 链式跟随温和追赶 — velDes=锚速+槽位恢复×0.35
                // (追赶温和±, 稳态误差→0即恒速; cap/末级1.12×吸收瞬态)。
                bool m3FlockB = (emitModeB==3 || isCrossB);
                float slotKB = (bsv==7) ? 2.6 : 1.6;
                velDesB = m3FlockB ? anchorVelB + toTargetB * 0.35
                          : anchorVelB + toTargetB * slotKB;
                if(m3FlockB){
                    // 横穿航向分量下限0.9×巡航 — 链式追赶的超前减速被钳住
                    // (全程无明显减速; 落后加速不受限, z/y自由)
                    float vx3 = crossDirXB * velDesB.x;
                    if(vx3 < maxSpdB * 0.9) velDesB.x = crossDirXB * maxSpdB * 0.9;
                }
                // 椋鸟掉队追槽限幅1.8×(#10931v8: 旧3×的过冲让鸟冲出群前方
                // =小团出大群; 1.8×兼顾回收速度与贴群); 常规编队1.35×
                float capB = maxSpdB * ((bsv==7) ? (chase7 ? 1.8 : 1.35) : 1.12);
                float vdLenB = length(velDesB);
                if(vdLenB > capB) velDesB *= capB / vdLenB;
            } else {
                // 单鸟: arrive-seek (近目标35%减速盘旋)
                float3 seekDirB = toTargetB / distB;
                float arriveB = smoothstep(0.0, 47.0 * m2pxB, distB);
                velDesB = seekDirB * maxSpdB * (0.35 + 0.65 * arriveB);
            }
        }
        // === 鼠标交互转向强化(对齐鱼steer语义, b3鼠标块产出) ===
        // fishSteerW>0(鼠标激活): 期望速度混合背离/环绕向(mixCap 0.88=行为
        // 目标偏转不整体接管, 残留12%编队/航点导向), 刚度×(1+6w)=敏捷响应;
        // 期望速度1.5×巡航+速度上限放宽(见maxSpdEffB) — 惊逃/环飞快于巡航,
        // 原上限钳制把鼠标力中和="驱离环飞反应迟钝"根源。
        if(fishSteerW > 0.001){
            float3 steerDirB = normalize(float3(fishSteerDir2.x, fishSteerDir2.y,
                                                fishSteerDirZ)
                                         + float3(1e-5, 0.0, 0.0));
            float3 velDesM = lerp(velDesB, steerDirB * maxSpdB * 1.5,
                                  fishSteerW * 0.88);
            accel += (velDesM - vel) * alignKB * (1.0 + 6.0 * fishSteerW);
        } else {
            accel += (velDesB - vel) * alignKB;
        }

        // === 扇翅升力 + 滑翔 ===
        // 扇翅节律: 每鸟相位独立; 滑翔窗(能量保存式): 周期性停扑
        float flapFreqB = (bsv==0||bsv==6) ? 8.0 : (bsv==1) ? 5.0 : (bsv==2) ? 1.0
                       : (bsv==3) ? 2.0 : (bsv==4) ? 2.0 : (bsv==5) ? 6.0
                       : (bsv==7) ? 3.0 : (bsv==8) ? 1.6 : 3.0;   // 椋鸟3Hz(#10931钦定)
        // 锁定变体: 用面板 vfxA (含 0=滑翔). 随机: 用上表, 不被类型默认6盖掉.
        {
            int emIdW = int(p.extra.y);
            if(emIdW >= 0 && emIdW < uEmitterWindCount){
                if(emitters[emIdW].extraParams.z > 0.5){
                    // 尊重面板扇翅频率参数(v8: 椋鸟默认3Hz由C++ getBirdFlapHz
                    // 参数默认值提供, shader不再写死; 0=滑翔自然尊重)
                    flapFreqB = emitters[emIdW].velParams.w;
                }
            }
        }
        float beatCycle = time * flapFreqB * 0.5 + flapPhaseB;
        // 滑翔窗: 每鸟独立节律 (glideB越大滑翔占比越大)
        float glideWin = step(frac(beatCycle * 0.23 + seed * 0.17), glideB);
        // 扇翅升力: 下扇正升力; 滑翔期=0 (靠seek维持高度)
        float flapLiftNow = (1.0 - glideWin) * max(0.0, sin(beatCycle * 3.14159)) * flapLiftB;
        accel.y += flapLiftNow;
        // 滑翔期微下沉+前倾加速 (真实滑翔能量交换)
        if(glideWin > 0.5){
            accel.y -= 10.0 * m2pxB;
            accel += velDir * 7.0 * m2pxB;
        }

        // === 有机微扰 (20%噪声, 自然感) ===
        float tFB = time * (0.5 + seedA * 0.5);
        float3 npB = float3(seed * 0.073, seed * 0.131, seed * 0.271);
        float wanderXB = fbm3(npB + float3(tFB * 0.15, 0.0, 0.0)) - 0.5;
        float wanderYB = fbm3(npB + float3(0.0, tFB * 0.15, 0.0)) - 0.5;
        float wanderZB = fbm3(npB + float3(0.0, 0.0, tFB * 0.15)) - 0.5;
        accel += float3(wanderXB * (emitModeB==3 ? 0.15 : 1.0), wanderYB * 0.6, wanderZB * 0.8) * 10.0 * activityB * m2pxB;

        // 物种机动修饰:
        if(bsv==1 && emitModeB!=3){
            // 燕子: 中频急转zigzag (俯冲标志)
            float zzT = time * (5.0 + seedB * 3.0);
            accel.xy += float2(sin(zzT + seed * 10.0), cos(zzT * 1.4 + seed * 5.0)) * 28.0 * activityB * flyMulB * m2pxB;
        } else if(bsv==0){
            // 麻雀: 高频小幅波浪 (弹跳式; vy幅≈11px/s=0.16×巡航, 不压水平速度)
            float hb = time * (8.0 + seedB * 4.0);
            accel.y += sin(hb + seed * 7.0) * 28.0 * activityB * m2pxB;
        }

        // === 飞行力二次积分 (与昆虫同构) ===
        float3 flightAccelB = accel - basicAccelB;
        vel += flightAccelB * dt;
        pos += flightAccelB * dt * dt * 0.5;

        // 速度上限 (散开冲量临时×2) + 巡航速度下限 (活鸟不停滞)
        {
            float scatterBoostB = clamp(uMouse.w * 2.0, 0.0, 1.0);
            // 鼠标转向期上限放宽至1.6×(惊逃/环飞快于巡航 — 斥力被巡航
            // 上限钳制中和=驱离"反应迟钝"根源; 与steer强化块配套)
            float steerBoostB = clamp(fishSteerW * 1.2, 0.0, 0.6);
            // mode3群末级钳1.12× — 链式追赶余量(温和, 稳态恒速)
            float maxSpdEffB = maxSpdB * (((isFlock && emitModeB==3) ? 1.12 : 1.0)
                                           + scatterBoostB + steerBoostB);
            float spd3B = length(vel);
            if(spd3B > maxSpdEffB){ vel *= maxSpdEffB / spd3B; }
            // 巡航下限: 群成员0.55(移动编队下槽位跟踪不减速停悬);
            // maxSpdB=0(vfxF=0特写)时下限同为0 → 与上限钳0不冲突
            // 椋鸟7例外(#2327): 巡游锚速0.32×<通用下限0.55×, 若下限仍0.55×则
            // 个体持续超锚速前冲-回拉振荡(=蚊群感) → 下限降到0.22×(仅防停滞)
            float vminB = maxSpdB * (isFlock ? ((bsv==7) ? 0.22 : 0.55) : 0.45);
            if(maxSpdB > 1.0 && spd3B < vminB && spd3B > 0.01) vel *= vminB / spd3B;
        }

        // 顶部/底部: 钳在图片上/下 1/3 矩形内 (碰边折返, 不出带)
        if(emitModeB==1 || emitModeB==2){
            float yLo = boundsCenterB.y - boundsExtentB.y;
            float yHi = boundsCenterB.y + boundsExtentB.y;
            float xLo = boundsCenterB.x - boundsExtentB.x;
            float xHi = boundsCenterB.x + boundsExtentB.x;
            if(pos.y < yLo){ pos.y = yLo; vel.y = abs(vel.y); }
            if(pos.y > yHi){ pos.y = yHi; vel.y = -abs(vel.y); }
            if(pos.x < xLo){ pos.x = xLo; vel.x = abs(vel.x); }
            if(pos.x > xHi){ pos.x = xHi; vel.x = -abs(vel.x); }
        }
        // 固定位置+半径 — 钳在位置圆盘内 (碰边折返; 半径=0时最小圈兜底)
        if(emitModeB==4){
            float yLo = boundsCenterB.y - boundsExtentB.y;
            float yHi = boundsCenterB.y + boundsExtentB.y;
            float xLo = boundsCenterB.x - boundsExtentB.x;
            float xHi = boundsCenterB.x + boundsExtentB.x;
            if(pos.y < yLo){ pos.y = yLo; vel.y = abs(vel.y); }
            if(pos.y > yHi){ pos.y = yHi; vel.y = -abs(vel.y); }
            if(pos.x < xLo){ pos.x = xLo; vel.x = abs(vel.x); }
            if(pos.x > xHi){ pos.x = xHi; vel.x = -abs(vel.x); }
        }
        // 逆风侧: 锁定期望前进方向, 最低前飞速度, 禁止掉头
        if(emitModeB==3){
            float minFwd = max(maxSpdB * 0.35, 6.0 * m2pxB);
            vel.x = crossDirXB * max(abs(vel.x), minFwd);
        }

        // === 3D航向状态机 — yaw=atan2(-vx,-vz) (鱼/昆虫同构, 无倒飞+无死锁) ===
        // 语义: 头≡3D速度的水平方向; VS侧pitch=atan2(vy,|vxz|)补垂直 → 头≡3D速度。
        // ⚠分量EMA直接当朝向有对顶角死锁 — 本块=分量EMA仅作
        //   平滑中间量, 权威朝向yawVel用角度最短弧dB直接平滑, 对顶角天然收敛。
        // ⚠大角差(>45°)立即贴合(头必须跟速度), 小角差快速平滑。
        // 门限随巡航速度缩放(鱼同款): 慢鸟(火烈鸟55px/s)巡游时trust不全冻结。
        {
            float spdHB = length(vel.xz);
            float thrLoB = min(12.0 * m2pxB, maxSpdB * 0.55);
            float thrHiB = max(min(22.0 * m2pxB, maxSpdB * 1.15), thrLoB + 2.5 * m2pxB);
            float trustB = smoothstep(thrLoB, thrHiB, spdHB);
            float yawCurB = yawVel;
            float emaCB = pitchVel, emaSB = rollVel;
            yawCurB = glslMod(yawCurB + 3.14159265, 6.2831853) - 3.14159265;
            if(trustB > 0.001){
                float yawRawB = atan2(-vel.x, -vel.z);
                // EMA权重×trust² (近门限水平速度的yawRaw噪声翻转
                // 会把分量EMA平均塌缩到对顶方向 — trust²强抑制临界区更新)
                float kB = (1.0 - exp(-dt / 0.13)) * trustB * trustB;
                emaCB += (cos(yawRawB) - emaCB) * kB;
                emaSB += (sin(yawRawB) - emaSB) * kB;
                float yawTgtB = atan2(emaSB, emaCB);
                float dB = yawTgtB - yawCurB;
                dB = glslMod(dB + 3.14159265, 6.2831853) - 3.14159265;
                float kA = (abs(dB) > 0.7853) ? 1.0 : min(1.0, 26.0 * dt);
                yawCurB += dB * kA * trustB;
                yawCurB = glslMod(yawCurB + 3.14159265, 6.2831853) - 3.14159265;
                float nL = max(length(float2(emaCB, emaSB)), 1e-4);
                emaCB /= nL; emaSB /= nL;
            }
            yawVel = yawCurB;
            pitchVel = emaCB;   // angVel.x: yaw方向EMA cos (VS fallback)
            rollVel  = emaSB;   // rotation.w: yaw方向EMA sin (VS fallback)
        }

        // === 俯仰EMA状态机 — pitch=atan(vy,|vxz|)与yaw同构获得时间常数 ===
        // VS原直取瞬时atan2(vy,|vxz|)=俯仰跳变源(鱼同构坑已证"pitchEMA直写
        // atan=俯仰跳变源"): 边界反弹vy瞬时翻转/8Hz扇翅升力/航路点航段切换/
        // 群分离力阶跃/滑翔窗切换 全部1:1瞬时映射俯仰 — 短距离内头快速
        // 上下甩动, 违反飞行惯性。EMA后: 高频vy噪声(τ≈0.33s低通)滤除=不点头,
        // 行为级俯冲/拉起渐变跟随=自然抬头低头(与鱼的τ0.4s同构)。
        // 不对称快充: 大角差(>0.12rad, 垂直机动启停)τ≈0.10s机动瞬态不滞后。
        // 低速信任门(水平速, 与yaw状态机thrLo/thrHi同源): 悬停/低速期俯仰
        // 目标锁零(头保持水平, 如海鸥悬停槽), 巡航满信任。
        // 状态槽: base+26(extra2.z)编码=pitchEMA-4.0∈[-5.05,-2.95]恒<0;
        // 出生清零(cs_emit)+域外守卫→EMA初值0(平飞, 与出生pitch=0衔接)。
        // 槽位安全: extra2.x/.y/.w=鱼专用, extra3.x=昆虫星尘/Lua, extra2.z
        // 全库无消费者(Lua fx通道z分量无库内读取方) — 鸟独占。
        {
            float spdHPB = length(vel.xz);
            float thrLoPB = min(12.0 * m2pxB, maxSpdB * 0.55);
            float thrHiPB = max(min(22.0 * m2pxB, maxSpdB * 1.15), thrLoPB + 2.5 * m2pxB);
            float pitTrustB = smoothstep(thrLoPB, thrHiPB, spdHPB);
            float rawPB = p.extra2.z;
            float pitchPrevB = (rawPB > -5.05 && rawPB < -2.95) ? rawPB + 4.0 : 0.0;
            float pitchTgtB = atan2(vel.y, max(spdHPB, 1.0)) * pitTrustB;
            float kPitB = (abs(pitchTgtB - pitchPrevB) > 0.12) ? 10.0 : 3.0;
            pitchPrevB += (pitchTgtB - pitchPrevB) * min(1.0, dt * kPitB);
            pitchPrevB = clamp(pitchPrevB, -1.05, 1.05);
            // 软死区(0.57°~2.3°)灭EMA后残余微抖(平飞俯仰归零)
            pitchPrevB *= smoothstep(0.01, 0.04, abs(pitchPrevB));
            p.extra2.z = pitchPrevB - 4.0;
        }

        // === Banking roll: 转弯倾斜 (屏幕XY转向面; 物种增益bankG) ===
        {
            float bankF = 0.0;
            float spdXY = length(vel.xy);
            if(spdXY > 1.5 * m2pxB && distB > 3.0 * m2pxB){
                float2 vDirB = vel.xy / spdXY;
                float2 tDirB = toTargetB.xy / max(distB, 1.0);
                float crossB = vDirB.x * tDirB.y - vDirB.y * tDirB.x;
                float trustB2 = smoothstep(7.5 * m2pxB, 16.0 * m2pxB, spdXY);
                bankF = clamp(crossB * 2.0, -0.45, 0.45) * bankGB * trustB2;
            }
            roll = clamp(bankF, -0.6, 0.6);
        }
        pitch = 0.0; // heading pitch由VS从vel计算
    }