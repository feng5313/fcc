// ============================================================================
// [cs_physics·species/fish/f3_water_forces.hlsl] 鱼群(type6)③: 生物网格统一行为力(分离/捕食/躲避/重生)/图边软域/目标水域钳制链/mode3洄游水域约束状态机/连线校验与切向绕岸
// (DX11译自 glsl/particle/physics/species/fish/f3_water_forces.glsl)
// 管线位置: main()体
// ============================================================================
        // === 生物网格统一行为力 (分离/追逐捕食/躲避) ===
        // 消费上方扫描块收集的邻域数据; 全部走accel(行为驱动, 无位置/速度硬改)
        // + maxSpdF期望速度调制。位置硬约束(满格不得
        // 进入)由块尾迁移块承载 — 此处是软性行为层。
        // 鱼不使用分离力 — 防重叠由生物网格槽位硬约束(claim满格不得进入)
        // 承载, 软性互斥力与航点行为打架(方向稀释/角落堆积源)。
        if(uBioGrid.x > 0.5 && !fishStatic){
            // ② 捕食/躲避 (槽位悬殊互判≥uBioGrid.z倍; 特写展台豁免保构图)
            if(uBioGrid.y > 0.5 && !schoolShow){
                if(bioThreatD < 1e8){
                    // 躲避: 背离捕食者 — 近距(≤4×其体长)全额惊逃力+期望速度冲刺;
                    // 小型鱼自动避让大型鱼加速逃离, 体型相近的普通竞争仅基础强度。
                    float urgBg = clamp(1.0 - bioThreatD / max(4.0 * bioThreatLen, 1.0),
                                        0.0, 1.0);
                    // panic按体长比(与F11互判门同源) — 体长比跨尺度连续(3×物种=0.75)
                    float panicBg = clamp((bioThreatLen / max(bioMyLen, 1.0) - uBioGrid.z)
                                          * 0.5, 0.0, 2.0);
                    // urg门控(恒力在感知圈内持续推离=逃逸不衰减) — 远距衰减零力,
                    // 逃离=近距脉冲+距离拉开自然停。方向=网格视线方向全3D
                    // (交互与视角无关, 禁止z分量特判)。
                    accel -= bioThreatDir * (260.0 * urgBg + 780.0 * urgBg * urgBg)
                           * (1.0 + 0.6 * panicBg);
                    maxSpdF *= 1.0 + 0.35 * urgBg;
                    // eat三重主动确认(加速游向目标且追上才算, 被动碰上不算) —
                    // 距离达标 && 威胁hunt中(info位15) && 威胁速度朝向自己
                    // (>0.55=正冲我来, 横穿/背离不吃)。被动重叠=分离力推开,
                    // 生态数量恒定不受影响。
                    if(bioThreatD < bioEatD && life > 0.5
                       && bioThreatHunt && bioThreatChase > 0.55){
                        // 捕食≠死亡 — 受创逃离重生(换个地方重生): 以捕食者为心
                        // 2.5~4×其体长的3D球面随机点(64³网格充分空间)。水域mask
                        // 场景从当前水内位置向目标收缩保水内; 网格域clamp防出域。
                        // 位置移动/方向变化完全由航点决策承载: 重生点写入航点槽
                        // (extra3.x), 逃离转向朝重生点, 冲刺由威胁逃离力
                        // (上方urg门控+panic)+seek行为强化驱动, 块尾迁移块随
                        // 游动自动完成旧格释放/新格claim; life>0.5计数门保留。
                        InterlockedAdd(counters[0].bioEaten, 1u);
                        condT = 0.0;                     // 重生重置状态机(重新计时)
                        float3 thrPos = pos + bioThreatDir * bioThreatD;
                        float aR = frac(sin(seed * 91.7) * 43758.5453) * 6.2831853;
                        float czR = frac(sin(seed * 17.31) * 24634.63) * 2.0 - 1.0;
                        float srR = sqrt(max(1.0 - czR * czR, 0.0));
                        float3 dirR = float3(cos(aR) * srR, sin(aR) * srR, czR); // 均匀球面
                        float distR = bioThreatLen * (2.5 + frac(seed * 7.77) * 1.5);
                        float3 tgt = thrPos + dirR * distR;
                        if(wmOn6){
                            // 收缩到水内: 从当前位置(水内)向tgt按0.55^k收敛(≤6次)
                            [loop] for(int k = 0; k < 6
                                && waterAt3P(tgt, fishViewCe, fishViewSe) < 0.5; k++)
                                tgt = pos + (tgt - pos) * 0.55;
                        }
                        tgt = clamp(tgt, uBioGridMin + bioMyLen, uBioGridMax - bioMyLen);
                        // 重生点→航点格(1..dim-2避rim); 航点重写后本帧seek立即朝
                        // 重生点, 下帧到达判定/重抽接管
                        float3 relR = (tgt - uBioGridMin) * bioDim()
                                  / max(uBioGridMax - uBioGridMin, float3(1e-4, 1e-4, 1e-4));
                        int3 cR = clamp(int3(floor(relR)), int3(1, 1, 1),
                                         int3(bioDim()) - int3(2, 2, 2));
                        p.extra3.x = -(float(bioCellIndex(cR)) + 1.0);
                         // #10478/#10488 重生意图点=连续点tgt(格内xyz
                         // 偏移编码, 本帧seek即朝精确重生点)
                         {
                             float3 gszR = bioGridStep();
                             p.extra.x = wpEncOff((tgt - bioCellCenter(int(bioCellIndex(cR))))
                                                  / gszR);
                         }
                        p.extra3.y = 0.0;   // #2212 重生=脱离休游节律(全新航段)
                    }
                } else if(condT < 0.0 && bioPreyFarD < 1e8){
                    // hunt追击: 状态机5%触发后(condT<0)朝远场锁定猎物
                    // 加速冲刺 — 主动捕食语义(游向+追上才算吃, 由小鱼侧三重
                    // 判定闭环); 全员可见即追,
                    // 触发门槛由状态机1s+5%承担。
                    // 期望速度挂钩猎物: max(自身×1.25, 猎物×1.15) — 慢速大鱼
                    // 追快鱼(鲨鱼vs小鱼群)也能压过猎物速度, "追上"物理可行。
                    float urgHBg = clamp(1.0 - bioPreyFarD / max(5.0 * bioMyLen, 1.0),
                                         0.0, 1.0);
                    accel += bioPreyFarDir * (260.0 + 480.0 * urgHBg);
                    maxSpdF = max(maxSpdF * 1.25, bioPreyFarSpd * 1.15);
                }
            }
        }

        // === 图边软域+图外自愈 ===
        // 图外是"零梯度零推力零销毁"三不管区: 密集分离力净外推+mode0/2锚点
        // 域大半在图外(收缩失败锚点滞留岸区) → 鱼群永久滞留图外+贴图边堆积。
        // 软域方案(不瞬杀不硬钳): mask激活的非mode3鱼, 图内
        // 近边带(≤90px)按穿入深度渐强的内向行为力(accel, 过下方游动力二次
        // 积分→heading-first自然转向, 直接改vel会被航向状态机重定向吞掉);
        // 图外向图心回拉+一阶速度阻尼(力语义, 鱼减速折返)。图边穿越自由度
        // 保留(推力温和, 洄游mode3恒向豁免/特写展台豁免)。锚点侧配套: 域心
        // 收缩全败→8向径向探测回水(上方锚点块)。
        // 门控=wmOn6(场景级mask有效且非全屏mode5, #2225) — mode2发射盒
        // 整体图外时出生fallback进水域但inWaterF=false, 按inWaterF门控
        // 会漏掉这批鱼(无约束游出)。
        if(wmOn6 && fishModeF != 3 && !schoolShow){
            float2 rHE2;
            // 图边带=屏幕域(视投影位置判定)
            float2 scrE2 = fishScrXY(pos, fishViewCe, fishViewSe);
            float2 lE2 = maskLocal19(scrE2, rHE2);
            float dxE = rHE2.x - abs(lE2.x);   // 距图边带符号(图外<0)
            float dyE = rHE2.y - abs(lE2.y);
            if(dxE < 90.0 || dyE < 90.0){
                // 图边mask感知(#2079): 贴边最近点(与waterAt3同源clamp
                // 语义)mask≥0.5=水面延续到图边(河面延伸出图) → 放行
                // 不推; 穿出图边由oob/outWF21回水接管, 图外阻尼同门。
                float2 lcE3 = clamp(lE2, -rHE2, rHE2);
                float2 scrEdgeE = float2(
                    uFishMaskRect.x + uWaterMaskCosSin.x * lcE3.x
                                     - uWaterMaskCosSin.y * lcE3.y,
                    uFishMaskRect.y - uWaterMaskCosSin.y * lcE3.x
                                     - uWaterMaskCosSin.x * lcE3.y);
                if(waterAt3Scr(scrEdgeE) < 0.5){
                    float wxE = clamp((90.0 - dxE) / 90.0, 0.0, 1.0);
                    float wyE = clamp((90.0 - dyE) / 90.0, 0.0, 1.0);
                    // 内法向(mask局部旋转系): 朝图心=-(sign(lx),sign(ly));
                    // 逆旋转回鱼域系(maskLocal19逆变换同waterAt3):
                    // d=(c*lx−s*ly, s*lx+c·ly), pos.y增=−Δdy
                    float2 nLocE = float2(-sign(lE2.x) * wxE, -sign(lE2.y) * wyE);
                    float2 nAccE = float2(
                        uWaterMaskCosSin.x * nLocE.x - uWaterMaskCosSin.y * nLocE.y,
                        -(uWaterMaskCosSin.y * nLocE.x + uWaterMaskCosSin.x * nLocE.y));
                    // 图外推力随出界深度渐强(每200px+100%, 上限×3) — 恒力时深
                    // 出界平衡点停在图边外(分离力挤出vs回拉均势); 深度渐强把
                    // 平衡点压回带内。
                    float depE = max(-dxE, -dyE);
                    float overE = 1.0 + clamp(depE / 200.0, 0.0, 2.0);
                    accel.xy += nAccE * 300.0 * overE;
                    if(dxE < 0.0 || dyE < 0.0){
                        // 图外滞留: 水平速度一阶阻尼(力语义0.8/s) — 止漂+折返
                        accel.xy -= vel.xy * 0.8;
                    }
                }
            }
        }

        // === 单鱼目标水域收缩 ===
        // mode0/1/2单鱼目标域=发射盒/世界域 — 盒整体在图外/岸上时目标恒在
        // 水外, seek持续拉鱼出图且盖过图边软域回拉。目标落在岸/图外
        // (waterAt3<0.5)时从鱼位置向目标方向黄金收缩到水内(鱼→目标路径
        // 首个水点=自然巡游目标; 起点鱼在水内保证收敛, 用域心起点会因域心
        // 深陆全败); 全败保持原目标(无水场景零改动)。群成员目标=锚点+槽位
        // (锚点已有岸界让行+域心收缩+8向回水, 不走本块防双收缩打架)。
        // 判定/收缩在屏幕域(视投影); 场点/收缩点逆映射回平面(保持z)。
        if(fishModeF != 3 && !schoolShow && !isSchool && wmOn6){
            float2 scrT3 = fishScrXY(targetF, fishViewCe, fishViewSe);
            float2 scrP3 = fishScrXY(pos, fishViewCe, fishViewSe);
            if(waterAt3Scr(scrT3) < 0.5){
                float2 toTE3 = scrT3 - scrP3;
                if(dot(toTE3, toTE3) > 1.0){
                    [loop] for(int kTE3 = 0; kTE3 < 8; kTE3++){
                        float tTE3 = pow(0.75, float(kTE3 + 1));
                        float2 pTE3 = scrP3 + toTE3 * tTE3;
                        if(waterAt3Scr(pTE3) >= 0.5){
                            targetF.xy = float2(pTE3.x,
                                                fishPlaneY(pTE3.y, targetF.z,
                                                           fishViewCe, fishViewSe));
                            break;
                        }
                    }
                }
                // 收缩全败(pos已水外/路径全岸)→最近深水点场兜底 —
                // 保持岸上目标会让单鱼seek岸上点滞留水外
                float2 scrT3b = fishScrXY(targetF, fishViewCe, fishViewSe);
                if(waterAt3Scr(scrT3b) < 0.5 && waterFieldOk()){
                    float2 fldE3 = waterFieldAt(scrP3, true);
                    targetF.xy = float2(fldE3.x,
                                        fishPlaneY(fldE3.y, targetF.z,
                                                   fishViewCe, fishViewSe));
                }
            }
        }

        // === 单鱼目标=水域3D (水平转向xy + z水深带引导) ===
        // 世界系: 水面=xy, z=水深(负=远/深, 透视近大远小); 水平巡游=xy
        // (物种航向扇区), 浮潜/深浅穿越=z(altF带/zUseF); 视角只属相机
        // (VS端mesh=世界heading+view刚体旋转), 游动不读视角。
        // 群成员的z由锚点双频游走+槽位散布承载; mode3恒向块在下方重建
        // targetF(pos+cruiseDir×10000)不受影响; 平视(viewCosF=1)恒等。

        // === 鼠标交互转向(非mode3) — 检测到驱离=行为切换为逃离 ===
        // 逃离不是原目标偏转(留原向分量会与seek力对撞减速/卡住/原地横跳),
        // 而是目标整体改写为背离鼠标的远点(鱼的全部寻的力都指向逃离方向),
        // 配合vmin保持(下方)与速度强化×(1+1.2w)=果断加速逃离; 域钳兜底
        // 保留(逃离点clamp域内, 防指域外被边界拦截振荡)。
        // 群游鱼(isSchool)跳过目标改写 — 群逃离时全员游向头鱼的远航点
        // (evtDurW=2倍影响半径外, 同一点=方向一致不对冲不拥堵; 各自改写
        // 背离点=目标分裂=圈边对冲卡住)。
        // attOn期isSchool鱼走单鱼路径(夺食航点)不经本改写。
        // 逃离目标仅剩出格鱼兜底(!bioInGrid无航点机器) — 格内鱼目标=
        // 存储事件航点(f2一次决策+粘滞到达); 旧逐帧fleeGoalShape目标在
        // 墙角±45°候选精确平手(实测两出口均109px)时argmax逐帧翻转=
        // 帧率级目标交替抖动根源, v3已废除(铁律#9305: 目标=航点决策)。
        if(fishSteerW > 0.001 && fishSteerOrbit < 1.5 && fishModeF != 3
           && !schoolShow && !isSchool && !bioInGrid
           && p.extra3.x >= -1.5){   // 有存储航点的出格鱼由f2驱动(格内点带回)
            targetF = fleeGoalShape(pos,
                                    fleeDirStable(float3(fishSteerDir2, fishSteerDirZ), vel),
                                    max(600.0 * pxS, 400.0),
                                    boundsCnF, boundsExtF,
                                    fishViewCe, fishViewSe, wmOn6);
        }

        // === mode3 逆风侧: 恒向穿越(逆着水波风向穿过水面mask) —
        // dirCone.xy=CPU写入的逆风2D单位向量,
        // 目标/群锚速/出屏wrap全沿此方向。
        // fsv9洄游群强制本块行为 — 鲑鱼洄游单向游动。
        // 入口条件统一fishModeF(=fsv9||mode3单点); 方向源
        // 见下方: fsv9=windEnv.xy(自身面板风向, 顺风!), mode3=dirCone.xy(逆水波
        // 风向); wind小回退dirCone.xy再回退(1,0)。
        // 行进向2D按视角拆分世界Y/Z — 俯视展示下世界Y运动无法被鱼头表达
        // (头屏幕指向=(−cosp·sinyaw,cosp·cosyaw)),
        // 纯vy行进=头保持水平而身体垂直滑=侧身平移。cruiseDir3=屏幕纵向
        // V=dirW3.y 分解为 vy=V·viewCos(平视全额, 保底0.35V维持屏幕移动可见)
        // + vz=−V·sinθ(俯视转纵深: yaw→π头朝屏幕纵向, 头≡移动方向)。
        // 平视(viewCos=1,sinθ=0)退化为纯2D行为。
        if(fishModeF == 3 && !schoolShow){
            float2 dirW3 = float2(crossDirXF, 0.0);
            {
                int emIdW3 = int(p.extra.y);
                if(emIdW3 >= 0 && emIdW3 < uEmitterWindCount){
                    float2 dwW9 = (fsv==9) ? emitters[emIdW3].windEnv.xy   // 顺风=粒子风向
                              : emitters[emIdW3].dirCone.xy;              // 逆风侧=逆风向
                    if(dot(dwW9, dwW9) > 0.01){
                        dirW3 = normalize(dwW9);
                    } else if(fsv==9){
                        // 洄游群风向缺失(本slot风力=0→windEnv.xy=(0,0))回退:
                        // dirCone=CPU写入的自身风向单位向量(任意模式恒
                        // 同语义); 再缺失保持初值crossDirXF(水平)
                        float2 dc9 = emitters[emIdW3].dirCone.xy;
                        if(dot(dc9, dc9) > 0.01) dirW3 = normalize(dc9);
                    }
                    // 非fsv9且dirCone缺失: 保持初值crossDirXF(水平)
                }
            }
            float2 dCruise = dirW3;
            if(abs(dCruise.y) > 0.01)
                dCruise.y = sign(dCruise.y) * max(abs(dCruise.y), 0.70 * abs(dirW3.y));
            float3 cruiseDir3F = normalize(float3(dCruise, 0.0));
            // 鼠标交互转向 — cruiseDir朝期望行进向偏转
            // (驱离=背离鼠标快速摆尾掉头);
            // 下游targetF/锚速/min前速/wrap全部消费转后的行进向 → 头≡移动
            // 方向恒成立, 驶出影响域后steerW归零自然回正(逆风穿越语义保持)。
            // ①消亡鱼(life≤0.66)不转向(阻挡消散中cruiseDir仍在转=头部逆转
            // 观感) ②驱离转向率2.5rad/s基值(过高=自旋级疯狂回头抖动;
            // 2.5rad/s=143°/s仍是敏捷掉头)。
            // 吸引不弯折洄游恒向 — 连续场方向为航向相对(自旋反馈风险), 且
            // 洄游mission语义不为夺食停留; 仅驱离(逃命)保留弯折。
            if(fishSteerW > 0.001 && fishSteerOrbit < 1.5 && life > 0.66){
                // flee含世界z纵深分量((fishSteerDir2,Z)=单位3D行进向;
                // Δ=0俯视锚时Z≡0退化为纯2D)
                float3 flee3 = float3(fishSteerDir2, fishSteerDirZ);
                float flL = length(flee3);
                if(flL > 1e-4){
                    flee3 /= flL;
                    float dA = acos(clamp(dot(cruiseDir3F, flee3), -1.0, 1.0));
                    if(dA > 1e-4){
                        float rateA = 2.5 + 2.5 * fishSteerW;   // 仅驱离
                        float tA = min(1.0, rateA * fishSteerW * dt / dA);
                        float3 mixedD = lerp(cruiseDir3F, flee3, tA);
                        float mL = length(mixedD);
                        if(mL > 1e-4) cruiseDir3F = mixedD / mL;
                    }
                }
            }
            // 编队侧向=同一正交变换T(v)=(v.x, v.y·cosθ, −v.y·sinθ)作用perp2,
            // T保内积 → perp3⊥cruiseDir3 (编队长轴恒垂直行进向)
            // ===== 统一水域约束状态机(三态决策) =====
            //   自由: 离岸≥0.5鱼长 → cruiseDir=逆风向直行(恒速洄游)
            //   滑行: ∥风向岸且离岸<0.5鱼长 → 切向主导+离岸分量∝贴岸度
            //         (自然转弯带摆尾, 渲染全身恒在水内=半鱼长安全域)
            //   阻挡: ⊥风向触碰岸(waterAt3<0.5) → vel=0+life=0.66变小变
            //         透明消散(无反弹无掉头无瞬移; 消亡鱼积分拦截见下游)
            // 图边14px带=水面延续放行(waterAt3), 整体出图销毁(oob块)。
            // 不做wrap位置传送(瞬移观感)/轴向修正/多层离岸补丁。
            // GL: float[10](...) → HLSL初始化列表
            float spScaleP3[10] = {1.00,3.00,5.00,5.00,4.00,
                                   1.00,3.00,5.00,4.00,4.00};
            float fishLenPx3 = size * spScaleP3[fsv] * 1.75 * pxS;
            if(inWaterF && life > 0.66){
                // mask梯度真法向 — 4轴探针的离岸向是轴加权合成, 斜岸上
                // ±30~45°误差(轴向量化)
                // →切向歪=蹭岸横移+⊥误判消散+回头摆动; 近⊥岸切向投影退化
                // (0.014,0)→normalize→(1,0)纯水平=底部横着游。中心+±x±y
                // 5采样mask梯度 g=∇waterAt3 → n=g/|g| =任意岸角真法向
                // (连续无轴偏); 岸距=沿−n 1D射线0.125鱼长×4步(≤4采样)。
                // g≈0(开阔水域全1/深陆全0)→自由/深岸。
                float dMin4 = 2.0;
                float2 dAway4 = float2(0.0, 0.0);
                // 判定/梯度=屏幕域(视投影); 法向经方向逆映射转平面单位向量
                // (下游dot/切向/推力全平面系零改动)
                float2 scrP4 = fishScrXY(pos, fishViewCe, fishViewSe);
                float mC4 = waterAt3Scr(scrP4);
                bool touched4 = (mC4 < 0.5);
                // wT4=触岸推力权重(mask<0.5渐强); gW20=岸法向可信度软门
                float wT4 = smoothstep(0.50, 0.32, mC4);
                float gW20 = 0.0;
                {
                    float dS20 = 0.30 * max(fishLenPx3, 8.0);
                    float2 g20 = float2(
                        waterAt3Scr(scrP4 + float2( dS20, 0.0))
                      - waterAt3Scr(scrP4 + float2(-dS20, 0.0)),
                        waterAt3Scr(scrP4 + float2(0.0,  dS20))
                      - waterAt3Scr(scrP4 + float2(0.0, -dS20)));
                    float gL20 = length(g20);
                    if(gL20 > 0.02){
                        gW20 = smoothstep(0.02, 0.10, gL20);
                        float2 dS4n = g20 / gL20;   // 屏幕离岸向(真法向)
                        float2 dPl4 = float2(dS4n.x, dS4n.y * fishViewCe);
                        float dPlL4 = length(dPl4);
                        dAway4 = (dPlL4 > 1e-4) ? dPl4 / dPlL4 : dS4n;
                        [loop] for(int kD4 = 0; kD4 <= 4; kD4++){
                            if(waterAt3Scr(scrP4 - dS4n
                                        * (fishLenPx3 * 0.125 * float(kD4))) < 0.5){
                                dMin4 = 0.125 * float(kD4);
                                break;
                            }
                        }
                    }
                    // g≈0且touched=深陆(全岸)→dAway4零=深岸消散分支
                }
                if(touched4){
                    // === 触碰岸消散判定 ===
                    // ⊥判据=岸法向vs洄游向(语义"垂直于风向的边界"),
                    // |dot|>0.98(±11.5°, 仅近水平岸); dAway4零=4向全陆深岸。
                    // 倾斜/∥岸触碰不在此消散, 落下方统一沿岸修正滑行。
                    if(dAway4.x != 0.0 || dAway4.y != 0.0){
                        float incW3 = dot(dirW3, dAway4);
                        if(incW3 < -0.98){
                            vel *= 0.0;
                            life = min(life, 0.66);
                        }
                    } else {
                        vel *= 0.0;
                        life = min(life, 0.30);
                    }
                }
                // === 统一沿岸修正(触碰+安全域同式, 连续无状态翻转) ===
                // 触碰/安全域两式分离会在触碰边界跳变(0.45↔0): 触碰帧推
                // 离岸→下帧未触碰→cruiseDir每帧自dirW3重建回正上行→又触岸
                // 循环="光滑斜边爬楼梯样抖游"。
                // 单一连续式 — 沿岸向=洄游沿岸切向(归一, 恒与洄游同向:
                // dot(tanW,dirW3)=1−dot²≥0 绝不掉头) + 离岸偏置hug随探得岸距
                // 连续衰减(触岸0.45 → 半鱼长0), 方向场连续无翻转=光滑沿岸滑行;
                // 岸尽处dAway4消失, cruiseDir下帧自dirW3重建=自动归航。
                if(dMin4 < 0.5 && (dAway4.x != 0.0 || dAway4.y != 0.0)
                   && life > 0.66){
                    float incW3 = dot(dirW3, dAway4);
                    // 近⊥岸(|inc|>0.98)安全域不切向化 — 切向
                    // 投影|tanW|=√(1−inc²)→0, normalize放大噪声=纯水平巡游
                    // (底部横着游)。保持洄游向直行, 触碰即由上方⊥消散
                    // 接管 — 与"近水平岸消散"语义闭环。
                    // 斜岸(≤0.98)切向化+hug: hug离岸偏置可反转上游性(dV4·
                    // dirW3=upK+hug·inc, inc→−1时0.45|inc|>upK=掉头下游)。
                    // 钳hug≤(upK−0.20)/(−inc)
                    // 保dot≥0.20(≈11.5°, 与⊥守卫边界连续: inc=−0.98时
                    // upK=0.199→hug=0, 平滑过渡); 斜岸滑行向≈真实岸
                    // 切向(不被hug压平成横移), 贴岸靠vn3动量清除+微hug。
                    if(abs(incW3) <= 0.98){
                        float hugW = clamp(1.0 - dMin4 * 2.0, 0.0, 1.0) * 0.45;
                        if(incW3 < -0.001){
                            float upK20 = sqrt(max(1.0 - incW3 * incW3, 0.0));
                            hugW = min(hugW, max(0.0, (upK20 - 0.20) / (-incW3)));
                        }
                        float2 tanW15 = dirW3 - dAway4 * incW3;
                        if(dot(tanW15, tanW15) > 0.04){
                            float2 dV4 = normalize(normalize(tanW15)
                                                 + dAway4 * hugW);
                            // 沿岸切向化按法向可信度软门渐入
                            cruiseDir3F = normalize(lerp(cruiseDir3F,
                                                         float3(dV4, 0.0), gW20));
                            // 触岸离岸力: 恒推+向岸动量阻尼, 按wT4连续加权
                            float vn3 = dot(vel.xy, dAway4);
                            if(vn3 < 0.0 && wT4 > 0.001){
                                accel.xy += dAway4 * (1400.0 + (-vn3) * 6.0)
                                          * pxS * wT4;
                            }
                        }
                    }
                }
                // else: 自由 — cruiseDir=逆风向直行(已构建, 不干预)
                // 消亡鱼(life≤0.66): 本块零干预, 下游积分拦截冻结(R8x)
            }
            float3 perpDir3F = float3(-dirW3.y, dirW3.x, 0.0);
            // 半对角用世界尺寸(uCollision=RT尺度会让wrap在屏内触发=闪现)
            float halfDiag3 = length(uWorldScreen) * 0.5
                             + 120.0 * pxS;
            if(isSchool){
                // 群: 目标=前方无穷远+编队侧向槽位散布 (行进向编队形态)
                float latOff3 = (memberFF - 0.5) * 2.0 * spacing * 3.0;
                targetF = pos + cruiseDir3F * 10000.0 + perpDir3F * latOff3;
                anchorVelF = cruiseDir3F * maxSpdF;
            } else {
                // 单鱼: 恒向穿越目标=行进向∞远 (3D cruise已按视角正确承载
                // 纵向, y钳会与行进向打架)
                targetF = pos + cruiseDir3F * 10000.0;
            }
            // 最低前游速度: 前向投影不足→沿行进向比例加速度(经转弯限幅平滑)
            {
                // 消亡鱼豁免(速度由消散状态机独占)
                float minFwdF = max(maxSpdF * 0.35, 20.0 * pxS);
                if(life > 0.66){
                    float fwdProjF = dot(vel, cruiseDir3F);
                    if(fwdProjF < minFwdF){
                        float pushF = min((minFwdF - fwdProjF) * 3.0,
                                          maxSpdF * 4.0);
                        accel += cruiseDir3F * pushF;
                    }
                }
            }
            // 不做wrap位置传送(岸上跳入水点/全域随机再入/上游回传=瞬移
            // 观感源, 且传送结果覆盖岸线控制); 生命周期由状态机(触碰⊥
            // 阻挡消散/∥滑行)+图边放行+整体出图销毁(oob块)统一接管。
            // 图内孤立微水洼(双向miss)场景由状态机触碰分支消散兜底。
            if(!inWaterF){
                // 无水域限定: 对角wrap持续流 —
                // 沿行进向出屏(对角半长)后回卷到上游屏外40px, 穿图连续无瞬移
                // (z同回卷 — 俯视时行进含纵深分量, 只卷xy会让z单调漂出透视带)
                float projW3 = dot(pos, cruiseDir3F);
                if(projW3 > halfDiag3) {
                    pos -= cruiseDir3F * (halfDiag3 * 2.0 + 40.0*pxS);
                    // wrap回卷纵深轴钳域带 — 行进向含纵深分量时回卷把该轴
                    // 也平移(侧视y=纵深, 累积漂移出域后透视viewZ=max(·,8%cd)
                    // 钳位=persp放大=巨鱼斜穿屏); 回卷后纵深轴拉回域带内
                    // (自愈存量漂移鱼)。
                    pos.y = clamp(pos.y, boundsCnF.y - boundsExtF.y * 0.9,
                                          boundsCnF.y + boundsExtF.y * 0.9);
                }
            }
            // 图边生命周期=放行穿出→整鱼出图oob销毁(判框=center/disp旋转
            // 公式+per-变体rF6几何精确), 淡出观感由death块deathScale/Alpha
            // 统一承载; 不做图边缓冲带淡出(大鱼渲染半长rF6>缓冲带时先触发=
            // 鱼尾仍在图上就淡出消失=非整鱼离图, 且矩形不旋转rot≠0时错位)。
            // z钳: 深度带±max(|sz.z|,176), 反弹语义见下方。
            {
                // z钳反弹语义 — 只钳pos不清vel.z会让vz持续积分反复越带,
                // 每帧xy折叠=隐形持续加速+一帧瞬移+全群持续冲出图外。与
                // mode1/2/4 z钳同构反弹: pos钳带+
                // vel.z反弹衰减(∓|vz|×0.5), 纵深动量自然转回屏幕平面
                // (速度守恒由反弹物理承载, 非位置折叠)。
                int emIdZ3 = int(p.extra.y);
                float rzZ3 = 176.0;
                if(emIdZ3 >= 0 && emIdZ3 < uEmitterWindCount)
                    rzZ3 = max(abs(emitters[emIdZ3].sizeDir.z), 176.0);
                if(pos.z > rzZ3){
                    pos.z = rzZ3;
                    vel.z = -abs(vel.z) * 0.5;
                } else if(pos.z < -rzZ3){
                    pos.z = -rzZ3;
                    vel.z = abs(vel.z) * 0.5;
                }
            }
        }
