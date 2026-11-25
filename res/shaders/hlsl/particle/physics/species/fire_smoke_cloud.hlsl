// ============================================================================
// [cs_physics·species/fire_smoke_cloud.hlsl] 火焰(10)/云雾(11)/烟雾(12)体积物理: z域钳制/烟系升腾变体/扩散生长/平流蛇形/火焰喷口锚定
// (DX11译自 glsl/particle/physics/species/fire_smoke_cloud.glsl)
// 管线位置: main()体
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
        // (#2641)云雾并入烟雾 — 烟雾变体(sv0-4云组=旧云雾静态云团/
        // sv5-9烟组=升腾烟系)按粒子variant分流物理
        float svS = (type==12u) ? clamp(p.typeColor.y - float(uTexBaseAt(12)), 0.0, 9.0) : 0.0;
        // (#2669) sv2蒸气=白色竖团下起冒语义: 走升腾烟系物理(云组静态粒子
        // 堆积源点+50px场平流拖尾=雪人双泡根因); 其余sv0/1/3/4云组保持悬浮
        bool smokeGrp = (type==12u && (svS >= 4.5 || svS == 2.0));
        // #2857: 质量语义(参考轻飘物#2475: 正坠/负升/0漂) — 用户显式设置
        // 质量(≠0, 面板质量滑条→uTypeMass override)时升腾/云组速度修饰让位
        // 标准重力链(pre单元b2/b3按质量驱动vel.y), 否则一阶趋近升速每帧覆写
        // = 质量重力被吞(风主令#14317)。baseMass重算= b2同源查表(uTypeMass
        // 已含面板override产物; 体积类型(10/11/12)无变体质量分化, tIdx直取)
        float baseMassFSC = uTypeMass[min(type, 16u) / 4u][min(type, 16u) % 4u];
        const bool massSetFSC = (abs(baseMassFSC) > 0.01);
        if(smokeGrp){
            // === 升腾烟系物理(升腾变体: sv2蒸气/热汽/酸雾/炊烟/黑烟/燃香) ===
            // 蒸汽车组(sv2蒸气/sv5热汽): 恒速+禁生长(sv2 R74定稿例外推广;
            // sv5沿用旧减速→顶部堆积爆白幽灵头+size生长放大, 同根因)
            bool steamSv = (svS < 2.5 || (svS > 4.5 && svS < 5.5));
            if(!massSetFSC){
            // (#12902②)扩散速度/升腾速度参数已删(统一密度/覆盖率/变化速度):
            // 升腾=固定1.0×(原vfxC默认2.0→pow(2/2,1.35)=1.0同值), per-variant
            // vBase差异化(88/24/58/42/30px/s); 扩散生长=固定0.9档
            // (原vfxB默认0.9→lerp(0.05,1.30,0.3)=0.43同值)
            // per-variant 基准升速(px/s): 热汽快升, 酸雾缓涌, 烟居中 (#2641新序)
            float vBase = 58.0;
            if(svS < 2.5)       vBase = 42.0; // 蒸气(#2669: 水面稳定冒汽42px/s,
                                              // ×8s=336px连续柱+顶fade渐散)
            else if(svS < 5.5)  vBase = 88.0; // 热汽(旧沸腾水汽)
            else if(svS < 6.5)  vBase = 24.0; // 酸雾(旧火山酸雾)
            else if(svS < 7.5)  vBase = 58.0; // 炊烟
            else if(svS < 8.5)  vBase = 42.0; // 黑烟(旧浓密黑烟)
            else                vBase = 30.0; // 燃香(旧蜡烛余烟)
            // (#12902②)固定升速1.0×(原滑条默认2.0语义等价值)
            float riseMul = 1.0;
            // 上升包络: 年轻直冲, 高空升速衰减(烟团摊开变慢)
            // sv2/sv5蒸气恒速: 减速→粒子高空堆积密度倒置(顶亮底淡=真实蒸气
            // 反相根因; 蒸气柱密度应源区最高顶部消散)
            float vProf = steamSv ? 1.0 : lerp(1.0, 0.45, smoothstep(0.35, 0.95, age));
            // 一阶惯性趋近目标升速 (时间常数≈0.8s, 拖动滑条平滑变速不跳变)
            vel.y += (vBase * riseMul * vProf - vel.y) * min(dt * 1.25, 1.0);
            vel.y = clamp(vel.y, 0.0, 400.0);
            // v60横向: 风场/微风/声浪/湍流正常作用(积分点已加速); 此处叠加零均值perlin蛇形
            // (真实烟柱S形升腾, 每帧随机方向不累积净漂移), 最终平流有界clamp→风可见但绝失控速飞移
            // 蛇形幅度随湍流滑条调制 (0→0.5×, 2→1.5×)
            // (积分点改动态advCap, 风力/微风/声浪全程可感); Y向风也参与平流。
            // (#12902七⑤)炊烟sv7/燃香sv9蛇形×0.3: 细线变体源点锚定
            // (旧26px/s横向摆动=根部晃动离源=「固定位置随机位置」观感根因)
            float swayK = (svS > 6.5 && svS < 8.5) ? 0.3 : 1.0;
            vel.x += perlin3D(float3(seed*0.037, time*0.6, 7.7)) * 26.0 * swayK
                   * (0.25 + 0.625*clamp(emWindTurb/2.0, 0.0, 1.0)) * dt;
            // sv2蒸气锥形外扩(卷吸): 恒定横向加速度2.2px/s²→8s≈70px展宽,
            // 粒子随龄分离=顶部展宽+体素密度随高度自然衰减(真实羽流剖面;
            // 等宽竖柱+均匀密度=站立幽灵像根因); 左右对半按seed分流
            if(svS < 2.5) vel.x += ((seed > 0.5) ? 1.0 : -1.0) * 2.2 * dt;
            // sv5热汽横向阻尼: 场风漂移过猛(-44px/s柱斜躺近水平=水面涂片
            // 根因); 每帧×0.7衰减累积侧向速度(含风漂)→柱近垂直缓倾
            if(svS > 4.5 && svS < 5.5) vel.x *= 0.7;
            } // !massSetFSC: 质量≠0时跳过升腾/蛇形速度修饰(重力链主导)
            vel.z = 0.0;
            // 扩散生长(二次有界): 一阶趋近「发射基准尺寸×1.35」。
            // (2.2×上限会使满龄quad达5504×5003px(6.7屏), 10团垂直链重叠
            // 全屏raymarch×14步 → render耗时20s内2ms爬到76ms, fps崩到22;
            // 1.6×仍有4580px宽quad存在尖峰段。云雾同参数物理几乎不胀全程稳定;
            // 1.35×使满龄quad≈2340px, 与云雾完全同构; 烟团摊开形态主要靠
            // 密度场noise/eRate动态表达, 物理尺寸生长只是辅助。)
            float szBase = max(roll, 4.0); // roll槽=t12发射基准尺寸(irv=0→物理不漂移)
            // (#12902②)扩散生长固定0.9档(原vfxB默认0.9语义等价值)
            float growRate = lerp(0.05, 1.30, 0.9 / 3.0) * (0.45 + 0.55*age);
            // sv2/sv5蒸气不胀: splat核幅度恒定非质量守恒, size↑=注入质量↑
            // →顶部亮宽(与vProf同根因); 蒸气柱宽由粒子半径定恒定
            float szTarget = steamSv ? szBase : szBase * 1.35;
            size = min(lerp(size, szTarget, clamp(dt * growRate * 2.0, 0.0, 1.0)), szTarget);
            shapeParam = clamp(age + rise*0.001, 0.0, 1.5);
        } else {
            // 烟/雾尺寸膨胀交给 FS lifeGate/grow; 物理侧只轻微胀
            // 火焰粒子固定大小 — 禁物理膨胀 (膨胀会让无限寿命火焰
            // 持续生长到140上限); 火焰形态/生灭全部由FS内部表达
            float expandRate = (type==10u) ? 0.0 : 0.025; // 云雾几乎不胀, 形态靠噪声
            float sizeMax = (type==10u) ? 160.0 : 1000.0;
            size = (type==10u) ? size : min(size * (1.0 + dt * expandRate * (0.15 + 0.4*age)), sizeMax);
            if(type==11u || (type==12u && svS < 4.5)){
                // 云组变体(旧云雾: 白云/乌云/蒸气/雾气/毒气):
                // #2857: 质量≠0(用户显式重力语义)时跳过微摆+缓升钳制(重力链主导)
                if(!massSetFSC){
                // v60横向: 风场/微风/声浪/湍流正常作用(积分点已加速); 叠加gentle零均值perlin微摆,
                // 平流有界clamp(慢云被风吹缓移可见, 但绝不会快速飞移)
                // 微摆幅度随湍流滑条调制 (0→0.5×, 2→1.5×)
                // (积分点改动态advCap); Y向扩界 — 上下风可平流(缓升保底0.6):
                // 旧clamp(0.8,6.0)把向下风分量吃死且向上也被压到6px/s。
                vel.x += perlin3D(float3(seed*0.023 + 40.0, time*0.35, 3.3)) * 9.0 * (0.25 + 0.625*clamp(emWindTurb/2.0, 0.0, 1.0)) * dt;
                vel.z = 0.0;
                // Y向: 保留缓升语义(云雾默认缓升), 但允许风平流主导:
                // 上限扩至本类型advCap同级(下限0.6防倒灌下沉假象, 上限随风×30)
                // 旧clamp(0.8,6.0)把向下风分量吃死且向上也被压到6px/s。
                // (#2669 R93试sv4粒子缓沉-9px/s→沉入水面碰撞层被c2清除
                //  alive 44→3崩溃; 下沉语义改由场平流kRiseK[4]=-0.8承担)
                float yCap = 1800.0 * (0.003 + 0.997 * cloudAdvDrive);
                vel.y = clamp(vel.y, 0.6, max(6.0, yCap));
                } // !massSetFSC
            }
            shapeParam = clamp(age + rise*0.001, 0.0, 1.5);
        }
        if(type==10u){
            // 根部固定位置和方向 — 所有火焰变体速度硬归零
            // (喷口锚定: 喷枪/火舌/烛火/普通焰一律不移动;
            //  升腾/喷射形态全部由VS弯曲变形+FS内部动画表达)
            vel = float3(0.0, 0.0, 0.0);
            vel.z = clamp(vel.z, -4.0, 4.0);
            roll = 0.0; pitch = 0.0; rollVel = 0.0;
            size = min(size, 140.0);
        }
        vel.z = clamp(vel.z, -20.0, 20.0);
    }
