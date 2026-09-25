// ============================================================================
// [cs_physics·species/fire_smoke_cloud.glsl] 火焰(10)/云雾(11)/烟雾(12)体积物理: z域钳制/烟系升腾变体/扩散生长/平流蛇形/火焰喷口锚定
// 管线位置: main()体 | 源: 原cs_physics.glsl L6262-L6349 (#2037物种分离重构, 内容逐字搬迁)
// ============================================================================
    // === 火焰/蒸汽/烟雾: 轻膨胀 + 严禁冲向镜头 ===
    bool isVolWx = ((type>=7u && type<=12u) && type!=8u && type!=9u) || type==14u || type==15u;
    if(isVolWx){
        vel.z = clamp(vel.z, -22.0, 22.0);
        pos.z = clamp(pos.z, -80.0, 80.0);
    }
    if((type==10u || type==11u || type==12u) && life > 0.0 && initLife > 1e-4){
        float age = clamp(1.0 - life/initLife, 0.0, 1.0);
        float rise = max(vel.y, 0.0);
        if(type==12u){
            // === v58 升腾烟系物理: 3水蒸气/3热雾/4烟 ===
            // uTypeBuoyancy[3].x=「升腾速度」vfxC(0~10), .y=「扩散速度」vfxB(0~3) (CPU ensureUBO传入)
            float riseCtrl = clamp(uTypeBuoyancy[3].x, 0.0, 10.0);
            float growCtrl = clamp(uTypeBuoyancy[3].y, 0.0, 3.0);
            float svS = clamp(p.typeColor.y - float(uTexBase[12]), 0.0, 9.0); // 烟模型variant(#1873R3槽位查表, 旧硬编码122)
            // per-variant 基准升速(px/s): 水蒸气快升, 热雾缓涌, 烟居中
            float vBase = 62.0;
            if(svS < 0.5)       vBase = 88.0; // 沸腾水汽
            else if(svS < 1.5)  vBase = 62.0; // 温泉水汽
            else if(svS < 2.5)  vBase = 96.0; // 蒸汽熨斗
            else if(svS < 3.5)  vBase = 34.0; // 桑拿热雾
            else if(svS < 4.5)  vBase = 28.0; // 温泉热雾
            else if(svS < 5.5)  vBase = 24.0; // 火山酸雾
            else if(svS < 6.5)  vBase = 58.0; // 炊烟袅袅
            else if(svS < 7.5)  vBase = 42.0; // 浓密黑烟
            else if(svS < 8.5)  vBase = 66.0; // 香炉青烟
            else                vBase = 30.0; // 蜡烛余烟
            // 升腾滑条映射: 0→0×, 2.0(默认)→1×, 10→4.6× (幂曲线, 低段细腻)
            // riseMul = (x/2.0)^1.35, x=2→1.0, x=10→4.6
            float riseMul = pow(max(riseCtrl,0.0) / 2.0, 1.35);
            // 上升包络: 年轻直冲, 高空升速衰减(烟团摊开变慢)
            float vProf = mix(1.0, 0.45, smoothstep(0.35, 0.95, age));
            // 一阶惯性趋近目标升速 (时间常数≈0.8s, 拖动滑条平滑变速不跳变)
            vel.y += (vBase * riseMul * vProf - vel.y) * min(dt * 1.25, 1.0);
            vel.y = clamp(vel.y, 0.0, 400.0);
            // v60横向: 风场/微风/声浪/湍流正常作用(积分点已加速); 此处叠加零均值perlin蛇形
            // (真实烟柱S形升腾, 每帧随机方向不累积净漂移), 最终平流有界clamp→风可见但绝失控速飞移
            // #1686: 蛇形幅度随湍流滑条调制 (0→0.5×, 2→1.5×); 固定±85上限已删除
            // (积分点改动态advCap, 风力/微风/声浪全程可感); Y向风也参与平流。
            vel.x += perlin3D(vec3(seed*0.037, time*0.6, 7.7)) * 26.0 * (0.25 + 0.625*clamp(emWindTurb/2.0, 0.0, 1.0)) * dt;
            vel.z = 0.0;
            // 扩散生长 (#1683 二次有界化): 一阶趋近「发射基准尺寸×1.35」。
            // #1671曾用2.2×上限, 但VS端sizeMul=(2/0.58/ext)×(2/2.2)补偿后
            // 满龄quad达5504×5003px(6.7屏) → 10团垂直链重叠5-6层全屏raymarch
            // ×14步 → render耗时20s内2ms爬到76ms, fps崩到22; 1.6×仍有
            // 4580px宽quad(云雾同参数2003px), 稳态178fps但存在21ms尖峰段。
            // 实验对照: 同参数云雾(物理几乎不胀)全程稳定178fps render<2.5ms。
            // 1.35×使满龄quad≈2340px, 与云雾完全同构; 烟团摊开形态主要靠
            // 密度场noise/eRate动态表达, 物理尺寸生长只是辅助。
            float szBase = max(roll, 4.0); // roll槽=t12发射基准尺寸(irv=0→物理不漂移)
            float growRate = mix(0.05, 1.30, growCtrl / 3.0) * (0.45 + 0.55*age);
            float szTarget = szBase * 1.35;
            size = min(mix(size, szTarget, clamp(dt * growRate * 2.0, 0.0, 1.0)), szTarget);
            shapeParam = clamp(age + rise*0.001, 0.0, 1.5);
        } else {
            // 烟/雾尺寸膨胀交给 FS lifeGate/grow; 物理侧只轻微胀
            // #1675: 火焰粒子固定大小 — 禁物理膨胀 (旧0.35速率让无限寿命火焰
            // 持续生长到140上限); 火焰形态/生灭全部由FS内部表达
            float expandRate = (type==10u) ? 0.0 : 0.025; // 云雾几乎不胀, 形态靠噪声
            float sizeMax = (type==10u) ? 160.0 : 1000.0;
            size = (type==10u) ? size : min(size * (1.0 + dt * expandRate * (0.15 + 0.4*age)), sizeMax);
            if(type==11u){
                // v60横向: 风场/微风/声浪/湍流正常作用(积分点已加速); 叠加gentle零均值perlin微摆,
                // 平流有界clamp(慢云被风吹缓移可见, 但绝不会快速飞移)
                // #1686: 微摆幅度随湍流滑条调制 (0→0.5×, 2→1.5×); 固定±60上限已删除
                // (积分点改动态advCap); Y向扩界 — 上下风可平流(缓升保底0.6):
                // 旧clamp(0.8,6.0)把向下风分量吃死且向上也被压到6px/s。
                vel.x += perlin3D(vec3(seed*0.023 + 40.0, time*0.35, 3.3)) * 9.0 * (0.25 + 0.625*clamp(emWindTurb/2.0, 0.0, 1.0)) * dt;
                vel.z = 0.0;
                // Y向: 保留缓升语义(云雾默认缓升), 但允许风平流主导:
                // 上限扩至本类型advCap同级(下限0.6防倒灌下沉假象, 上限随风×30)
                float yCap = 1800.0 * (0.003 + 0.997 * cloudAdvDrive);
                vel.y = clamp(vel.y, 0.6, max(6.0, yCap));
            }
            shapeParam = clamp(age + rise*0.001, 0.0, 1.5);
        }
        if(type==10u){
            // #1675: 根部固定位置和方向 — 所有火焰变体速度硬归零
            // (喷口锚定: 喷枪/火舌/烛火/普通焰一律不移动;
            //  升腾/喷射形态全部由VS弯曲变形+FS内部动画表达)
            vel = vec3(0.0);
            vel.z = clamp(vel.z, -4.0, 4.0);
            roll = 0.0; pitch = 0.0; rollVel = 0.0;
            size = min(size, 140.0);
        }
        vel.z = clamp(vel.z, -20.0, 20.0);
    }

