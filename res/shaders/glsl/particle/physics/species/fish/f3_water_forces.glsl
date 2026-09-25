// ============================================================================
// [cs_physics·species/fish/f3_water_forces.glsl] 鱼群(type6)③: 生物网格统一行为力(分离/捕食/躲避/重生)/图边软域/目标水域钳制链/mode3洄游水域约束状态机/连线校验与切向绕岸
// 管线位置: main()体 | 源: 原cs_physics.glsl L3802-L4552 (#2037物种分离重构, 内容逐字搬迁)
// ============================================================================
        // === #1915 生物网格统一行为力 (分离/追逐捕食/躲避) ===
        // 消费上方扫描块收集的邻域数据; 全部走accel(行为驱动, 无位置/速度硬改)
        // + maxSpdF期望速度调制(同鼠标交互块L2069先例)。位置硬约束(满格不得
        // 进入)由块尾迁移块承载 — 此处是软性行为层。
        // #2011: ②同种boids凝聚/对齐力废除 — 动态flock种与内置鱼群统一走
        // isSchool默认群游(头鱼领航+成员跟随+编队槽位), 此处仅保留分离。
        if(uBioGrid.x > 0.5 && !fishStatic){
            // ① 分离(防重叠): 全鱼生效 — 旧版仅编队群有分离; 跨发射器/跨物种
            //    (鱼群vs鱼缸混养互不穿透), 半径=平均体长×0.875, 增益340同旧标定。
            accel += bioSepF * 340.0;
            // ② 捕食/躲避 (槽位悬殊互判≥uBioGrid.z倍; 特写展台豁免保构图)
            if(uBioGrid.y > 0.5 && !schoolShow){
                if(bioThreatD < 1e8){
                    // 躲避: 背离捕食者 — 近距(≤4×其体长)全额惊逃力+期望速度冲刺;
                    // #8832/#1929: 小型鱼自动避让大型鱼加速逃离 — 恐慌系数按
                    // 槽位悬殊度加权(威胁槽位/自身槽位比越大=天敌越庞大, 逃逸力
                    // 与冲刺越强, 体型相近的普通竞争仅基础强度)。
                    float urgBg = clamp(1.0 - bioThreatD / max(4.0 * bioThreatLen, 1.0),
                                        0.0, 1.0);
                    // #1991: panic从槽位比改体长比(与F11互判门同源) — 全鱼1槽
                    // 尺度下槽位比恒1=panic恒0; 体长比跨尺度连续(3×物种=0.75)
                    float panicBg = clamp((bioThreatLen / max(bioMyLen, 1.0) - uBioGrid.z)
                                          * 0.5, 0.0, 2.0);
                    // #1991: 恒力420→urg门控 — 恒力在感知圈内(≈480px)持续推离
                    // =逃逸不衰减; urg门控后远距衰减零力, 逃离=近距脉冲+距离
                    // 拉开自然停。方向=网格视线方向全3D(风主#9103: 交互与视角
                    // 无关, 禁止z分量特判)。
                    accel -= bioThreatDir * (260.0 * urgBg + 780.0 * urgBg * urgBg)
                           * (1.0 + 0.6 * panicBg);
                    maxSpdF *= 1.0 + 0.35 * urgBg;
                    // #1929R3(风主"捕食必须主动: 加速游向目标且追上才算,
                    // 被动碰上不算"): eat三重主动确认 — 距离达标 && 威胁hunt中
                    // (info位15) && 威胁速度朝向自己(>0.55=正冲我来, 横穿/背离
                    // 不吃)。被动重叠=分离力推开, 生态数量恒定不受影响。
                    if(bioThreatD < bioEatD && life > 0.5
                       && bioThreatHunt && bioThreatChase > 0.55){
                        // #8875(风主"就算是被捕食消失, 也应该换个地方重生"):
                        // 捕食≠死亡 — 受创逃离重生: 以捕食者为心2.5~4×其体长的
                        // 3D球面随机点(64³网格充分空间)。水域mask场景从当前水内
                        // 位置向目标收缩保水内; 网格域clamp防出域。
                        // #2032(风主钦定): 位置移动/方向变化完全由航点决策承载
                        // — 旧pos=tgt瞬移+vel直写冲刺废除; 重生点写入航点槽
                        // (extra3.x), 逃离转向朝重生点, 冲刺由威胁逃离力
                        // (上方urg门控+panic)+seek行为强化驱动, 块尾迁移块随
                        // 游动自动完成旧格释放/新格claim; life>0.5计数门保留。
                        atomicAdd(bioEaten, 1u);
                        condT = 0.0;                     // 重生重置状态机(重新计时)
                        vec3 thrPos = pos + bioThreatDir * bioThreatD;
                        float aR = fract(sin(seed * 91.7) * 43758.5453) * 6.2831853;
                        float czR = fract(sin(seed * 17.31) * 24634.63) * 2.0 - 1.0;
                        float srR = sqrt(max(1.0 - czR * czR, 0.0));
                        vec3 dirR = vec3(cos(aR) * srR, sin(aR) * srR, czR); // 均匀球面
                        float distR = bioThreatLen * (2.5 + fract(seed * 7.77) * 1.5);
                        vec3 tgt = thrPos + dirR * distR;
                        if(uWaterMaskActive > 0.5){
                            // 收缩到水内: 从当前位置(水内)向tgt按0.55^k收敛(≤6次)
                            for(int k = 0; k < 6 && waterAt3(tgt.xy) < 0.5; k++)
                                tgt = pos + (tgt - pos) * 0.55;
                        }
                        tgt = clamp(tgt, uBioGridMin + bioMyLen, uBioGridMax - bioMyLen);
                        // 重生点→航点格(1..62避rim); 航点重写后本帧seek立即朝
                        // 重生点, 下帧到达判定/重抽接管
                        vec3 relR = (tgt - uBioGridMin) * float(BIO_DIM)
                                  / max(uBioGridMax - uBioGridMin, vec3(1e-4));
                        ivec3 cR = clamp(ivec3(floor(relR)), ivec3(1), ivec3(62));
                        int cellR = cR.x + 64 * (cR.y + 64 * cR.z);
                        p.extra3.x = -(float(cellR) + 1.0);
                    }
                } else if(condT < 0.0 && bioPreyFarD < 1e8){
                    // #1929R3 hunt追击: 状态机5%触发后(condT<0)朝远场锁定猎物
                    // 加速冲刺 — 主动捕食语义(游向+追上才算吃, 由小鱼侧三重
                    // 判定闭环); 旧"猎性个体35%"常驻判定删除(全员可见即追,
                    // 触发门槛由状态机1s+5%承担)。
                    // 期望速度挂钩猎物: max(自身×1.25, 猎物×1.15) — 慢速大鱼
                    // 追快鱼(鲨鱼vs小鱼群)也能压过猎物速度, "追上"物理可行。
                    float urgHBg = clamp(1.0 - bioPreyFarD / max(5.0 * bioMyLen, 1.0),
                                         0.0, 1.0);
                    accel += bioPreyFarDir * (260.0 + 480.0 * urgHBg);
                    maxSpdF = max(maxSpdF * 1.25, bioPreyFarSpd * 1.15);
                }
            }
        }

        // === #1915-R2(风主"鱼群角落/边缘聚集"根治): 图边软域+图外自愈 ===
        // 背景: #8413-5图边放行(waterAt3贴边求值=水面延续, 零梯度)+#8413-7
        // 废除全模式出图销毁(防洄游外群流血失员) → 图外成为"零梯度零推力
        // 零销毁"三不管区: ①密集分离力净外推(窄水带80鱼实测48-55%漂出图,
        // x=-1020→-4842持续左漂) ②mode0/2锚点域大半在图外(收缩失败锚点滞留
        // 岸区) → 鱼群永久滞留图外+贴图边堆积(x=±532精确钳位带)。
        // 方案(软域, 不瞬杀不硬钳=零流血零回归): mask激活的非mode3鱼, 图内
        // 近边带(≤90px)按穿入深度渐强的内向行为力(accel, 过下方游动力二次
        // 积分→heading-first自然转向, 直接改vel会被航向状态机重定向吞掉);
        // 图外向图心回拉+一阶速度阻尼(力语义, 鱼减速折返)。图边穿越自由度
        // 保留(推力温和, 洄游mode3恒向豁免/特写展台豁免)。锚点侧配套: 域心
        // 收缩全败→8向径向探测回水(上方锚点块)。
        // 门控=uWaterMaskActive(场景级, 非inWaterF发射盒关联) — mode2发射盒
        // 整体图外时出生fallback进水域(#1915-R2), 但inWaterF=false → 旧门控
        // 漏掉这批鱼(实测30/30全部y出界无约束)。
        if(uWaterMaskActive > 0.5 && fishModeF != 3 && !schoolShow){
            vec2 rHE2;
            vec2 lE2 = maskLocal19(pos.xy, rHE2);
            float dxE = rHE2.x - abs(lE2.x);   // 距图边带符号(图外<0)
            float dyE = rHE2.y - abs(lE2.y);
            if(dxE < 90.0 || dyE < 90.0){
                float wxE = clamp((90.0 - dxE) / 90.0, 0.0, 1.0);
                float wyE = clamp((90.0 - dyE) / 90.0, 0.0, 1.0);
                // 内法向(mask局部旋转系): 朝图心=-(sign(lx),sign(ly));
                // 逆旋转回鱼域系(maskLocal19逆变换同waterAt3):
                // d=(c*lx−s*ly, s*lx+c*ly), pos.y增=−Δdy
                vec2 nLocE = vec2(-sign(lE2.x) * wxE, -sign(lE2.y) * wyE);
                vec2 nAccE = vec2(
                    uWaterMaskCosSin.x * nLocE.x - uWaterMaskCosSin.y * nLocE.y,
                    -(uWaterMaskCosSin.y * nLocE.x + uWaterMaskCosSin.x * nLocE.y));
                // #1915-R3b: 图外推力随出界深度渐强(每200px+100%, 上限×3) —
                // 恒300时深出界平衡点停在图边外170px(分离力挤出vs回拉均势,
                // 实测左缘-670集群15条); 深度渐强把平衡点压回带内。
                float depE = max(-dxE, -dyE);
                float overE = 1.0 + clamp(depE / 200.0, 0.0, 2.0);
                accel.xy += nAccE * 300.0 * overE;
                if(dxE < 0.0 || dyE < 0.0){
                    // 图外滞留: 水平速度一阶阻尼(力语义0.8/s) — 止漂+折返
                    accel.xy -= vel.xy * 0.8;
                }
            }
        }

        // === #1915-R3: 单鱼目标水域收缩 ===
        // mode0/1/2单鱼目标域=发射盒/世界域 — 盒整体在图外/岸上时目标恒在
        // 水外(mode2发射盒@(0,-800)图外实测: seek持续拉鱼出图底, 30/30全部
        // y出界, 图边软域300回拉被seek盖过)。修: 目标落在岸/图外(waterAt3<
        // 0.5)时从**鱼位置**向目标方向黄金收缩到水内(鱼→目标路径首个水点=
        // 自然巡游目标; 起点鱼在水内保证收敛, 域心版会因域心深陆全败);
        // 全败保持原目标(无水场景零回归)。群成员目标=锚点+槽位(锚点已有
        // 岸界让行+域心收缩+8向回水, 不走本块防双收缩打架)。
        if(fishModeF != 3 && !schoolShow && !isSchool && uWaterMaskActive > 0.5){
            if(waterAt3(targetF.xy) < 0.5){
                vec2 toTE3 = targetF.xy - pos.xy;
                if(dot(toTE3, toTE3) > 1.0){
                    for(int kTE3 = 0; kTE3 < 8; kTE3++){
                        float tTE3 = pow(0.75, float(kTE3 + 1));
                        vec2 pTE3 = pos.xy + toTE3 * tTE3;
                        if(waterAt3(pTE3) >= 0.5){ targetF.xy = pTE3; break; }
                    }
                }
                // #1955 v17: 收缩全败(pos已水外/路径全岸)→最近深水点场兜底 —
                // 旧版保持岸上目标=单鱼seek岸上点滞留水外(w.jpg单鱼模式漏网)
                if(waterAt3(targetF.xy) < 0.5 && waterFieldOk())
                    targetF.xy = waterFieldAt(pos.xy, true);
            }
        }

        // === 单鱼目标=水域3D (水平转向xy + z水深带引导, #1993统一) ===
        // 世界系: 水面=xy, z=水深(负=远/深, 透视近大远小); 水平巡游=xy
        // (物种航向扇区), 浮潜/深浅穿越=z(altF带/zUseF); 视角只属相机
        // (VS端mesh=世界heading+view刚体旋转, #1993), 游动不读视角。
        // 群成员的z由锚点双频游走+槽位散布承载; mode3恒向块在下方重建
        // targetF(pos+cruiseDir×10000)不受影响; 平视(viewCosF=1)恒等。

        // === #1778R3/R6(风主): 鼠标交互转向(非mode3) — 目标方向朝期望行进向
        // 偏转(吸引=穿掠/回转目标方向), seek把鱼体拉转向=头≡vel;
        // 驶出影响域steerW归零回原目标。
        // #1790R3: 吸引混身上限随转身权重插值 — 敏捷段0.88直线冲刺;
        // 回转段0.70=保留30%原向分量=弧线急转不甩头。
        // #1873R9f(#8807风主钦定行为状态机): **检测到驱离=行为切换为逃离**
        // — 逃离不是"原目标偏转88%"(旧mixCap=0.88留12%原向分量: seek仍
        // 拉向鼠标=力对撞减速/卡住/原地横跳), 而是**目标整体改写为背离
        // 鼠标的远点**(行为状态替换: 鱼的全部寻的力都指向逃离方向),
        // 配合vmin保持(下方)与速度强化×(1+1.2w)=果断加速逃离; 域钳兜底
        // 保留(逃离点clamp域内, 防指域外被边界拦截振荡)。
        // #9276(风主钦定): 群游鱼(isSchool)跳过目标改写 — 群逃离时全员
        // 游向**头鱼的远航点**(evtDurW=2倍影响半径外, 同一点=方向一致
        // 不对冲不拥堵); 旧版各自改写背离点=目标分裂=圈边对冲卡住根源。
        // attOn期isSchool鱼走单鱼路径(夺食航点)不经本改写。
        if(fishSteerW > 0.001 && fishModeF != 3 && !schoolShow && !isSchool){
            // #1993: 鼠标转向全鱼统一(世界系水面xy, 内置鱼群原路径) —
            // fishSteerDir2=检测端同系2D期望行进向
            if(fishSteerOrbit < 1.5){
                // — 驱离: 逃离行为状态(目标=背离鼠标600px远点, 整体改写) —
                if(fishSteerW > 0.001){
                    targetF.xy = pos.xy + fishSteerDir2 * max(600.0 * pxS, 400.0);
                    targetF.xy = clamp(targetF.xy,
                                       boundsCnF.xy - boundsExtF.xy * 0.92,
                                       boundsCnF.xy + boundsExtF.xy * 0.92);
                    // #2018(风主#9142): 纵深逃离通道 — 世界z目标=同向背离远点
                    // (fishSteerDir2/Z=单位3D行进向, 侧视下鼠标上方鱼向屏内/下
                    // 方鱼向屏外正确逃离); Δ=0(俯视锚)时Z≡0不触z目标零回归。
                    // #2032: z域钳=生物网格全域(深水/浅水端可达, 旧boundsExtF
                    // ×0.92=中部±0.368全深=鼠标在水面/水底时鱼到不了根源)。
                    if(abs(fishSteerDirZ) > 1e-4)
                        targetF.z = clamp(pos.z + fishSteerDirZ * max(600.0 * pxS, 400.0),
                                          uBioGridMin.z, uBioGridMax.z);
                }
            } else {
                // #2033(风主#9267钦定"方向变化必须完全由航点决策决定"): 吸引
                // 连续场目标偏转**废除** — 旧mix把目标方向每帧朝fishSteerDir2
                // (航向相对场方向)弯折0.70~0.88权重, 转向→航向旋转→场方向
                // 跟随旋转=正反馈闭环(原地自旋根源)。吸引期目标=航点状态机
                // 航点(冲鼠标/前方/侧方切向, 世界锚定), 不经本块。
            }

        }

        // === mode3 逆风侧: 恒向穿越 (#1776风主#8343改向: 逆着水波风向穿过
        // 水面mask, 旧: 水平横穿图片) — dirCone.xy=CPU写入的逆风2D单位向量,
        // 目标/群锚速/出屏wrap全沿此方向。
        // #1784(风主#8384): fsv9洄游群强制本块行为 — 鲑鱼洄游单向游动。
        // #1800(风主#8413-1): 入口条件统一fishModeF(=fsv9||mode3单点); 方向源
        // 见下方: fsv9=windEnv.xy(自身面板风向, 顺风!), mode3=dirCone.xy(逆水波
        // 风向); wind小回退dirCone.xy再回退(1,0)。
        // #1778(风主#8346"鱼横着向下平移"根治): 行进向2D按视角拆分世界Y/Z —
        // 俯视展示下世界Y运动无法被鱼头表达(头屏幕指向=(−cosp·sinyaw,cosp·cosyaw))
        // → 纯vy行进=头保持水平而身体垂直滑=侧身平移。cruiseDir3=屏幕纵向
        // V=dirW3.y 分解为 vy=V·viewCos(平视全额, 保底0.35V维持屏幕移动可见)
        // + vz=−V·sinθ(俯视转纵深: yaw→π头朝屏幕纵向, 头≡移动方向)。
        // 平视(viewCos=1,sinθ=0)退化为旧纯2D行为, 零变化。
        if(fishModeF == 3 && !schoolShow){
            vec2 dirW3 = vec2(crossDirXF, 0.0);
            {
                int emIdW3 = int(p.extra.y);
                if(emIdW3 >= 0 && emIdW3 < uEmitterWindCount){
                    vec2 dwW9 = (fsv==9) ? emitters[emIdW3].windEnv.xy   // 顺风=粒子风向
                              : emitters[emIdW3].dirCone.xy;              // 逆风侧=逆风向
                    if(dot(dwW9, dwW9) > 0.01){
                        dirW3 = normalize(dwW9);
                    } else if(fsv==9){
                        // 洄游群风向缺失(本slot风力=0→windEnv.xy=(0,0))回退:
                        // dirCone=CPU写入的自身风向单位向量(#1800, 任意模式恒
                        // 同语义); 再缺失保持初值crossDirXF(水平)
                        vec2 dc9 = emitters[emIdW3].dirCone.xy;
                        if(dot(dc9, dc9) > 0.01) dirW3 = normalize(dc9);
                    }
                    // 非fsv9且dirCone缺失: 保持初值crossDirXF(旧语义)
                }
            }
            vec2 dCruise = dirW3;
            if(abs(dCruise.y) > 0.01)
                dCruise.y = sign(dCruise.y) * max(abs(dCruise.y), 0.70 * abs(dirW3.y));
            vec3 cruiseDir3F = normalize(vec3(dCruise, 0.0));
            // #1778R3/R6(风主): 鼠标交互转向 — cruiseDir朝期望行进向偏转
            // (驱离=背离鼠标快速摆尾掉头);
            // 下游targetF/锚速/min前速/wrap全部消费转后的行进向 → 头≡移动
            // 方向恒成立, 驶出影响域后steerW归零自然回正(逆风穿越语义保持)。
            // #1778R9a(风主#8366"垂直阻挡头部逆转疯狂抖动"): ①消亡鱼
            // (life≤0.66)不转向(阻挡消散中cruiseDir仍在转=头部逆转观感)
            // ②驱离转向率8→2.5rad/s(8×steerW0.9=7.2rad/s≈412°/s=自旋级
            // 疯狂回头抖动; 2.5rad/s=143°/s仍是敏捷掉头)
            // #2033(风主#9267钦定"方向变化必须完全由航点决策决定"): 吸引
            // 不再弯折洄游恒向 — 连续场方向为航向相对(自旋反馈风险), 且
            // 洄游mission语义不为夺食停留; 仅驱离(逃命)保留弯折。
            if(fishSteerW > 0.001 && fishSteerOrbit < 1.5 && life > 0.66){
                // #2018(风主#9142): flee含世界z纵深分量((fishSteerDir2,Z)=
                // 单位3D行进向; Δ=0俯视锚时Z≡0恒等旧vec3(dir2,0)零回归)
                vec3 flee3 = vec3(fishSteerDir2, fishSteerDirZ);
                float flL = length(flee3);
                if(flL > 1e-4){
                    flee3 /= flL;
                    float dA = acos(clamp(dot(cruiseDir3F, flee3), -1.0, 1.0));
                    if(dA > 1e-4){
                        float rateA = 2.5 + 2.5 * fishSteerW;   // #2033: 仅驱离
                        float tA = min(1.0, rateA * fishSteerW * dt / dA);
                        vec3 mixedD = mix(cruiseDir3F, flee3, tA);
                        float mL = length(mixedD);
                        if(mL > 1e-4) cruiseDir3F = mixedD / mL;
                    }
                }
            }
            // 编队侧向=同一正交变换T(v)=(v.x, v.y·cosθ, −v.y·sinθ)作用perp2,
            // T保内积 → perp3⊥cruiseDir3 (编队长轴恒垂直行进向)
            // ===== #1778R9 统一水域约束状态机(整体重构, 替代R7-R8补丁群) =====
            // 风主#8374"完整搞清楚架构再整体修改": 三态决策替代多层补丁 —
            //   自由: 离岸≥0.5鱼长 → cruiseDir=逆风向直行(恒速洄游)
            //   滑行: ∥风向岸且离岸<0.5鱼长 → 切向主导+离岸分量∝贴岸度
            //         (自然转弯带摆尾, 渲染全身恒在水内=半鱼长安全域)
            //   阻挡: ⊥风向触碰岸(waterAt3<0.5) → vel=0+life=0.66变小变
            //         透明消散(无反弹无掉头无瞬移; 消亡鱼积分拦截见下游)
            // 图边14px带=水面延续放行(waterAt3), 整体出图销毁(oob块)。
            // 删除: wrap位置传送(瞬移源, 见下)/R8v轴向修正/多层离岸补丁。
            float spScaleP3[10] = float[10](1.00,3.00,5.00,5.00,4.00,
                                            1.00,3.00,5.00,4.00,4.00);
            float fishLenPx3 = size * spScaleP3[fsv] * 1.75 * pxS;
            if(inWaterF && life > 0.66){
                // #1778R20(风主#8383"底部横着游/斜边体垂直平移/回头向下游"
                // 根治, 架构级替换R12c 4轴×4步探针): **mask梯度真法向** —
                // 4轴探针的离岸向是轴加权合成, 斜岸上±30~45°误差(轴向量化)
                // →切向歪=蹭岸横移+⊥误判消散+回头摆动; 近⊥岸切向投影退化
                // (0.014,0)→normalize→(1,0)纯水平=底部横着游。改: 中心+±x±y
                // 5采样mask梯度 g=∇waterAt3 → n=g/|g| = **任意岸角真法向**
                // (连续无轴偏); 岸距=沿−n 1D射线0.125鱼长×4步(≤4采样)。
                // g≈0(开阔水域全1/深陆全0)→自由/深岸, 与旧语义一致。
                float dMin4 = 2.0;
                vec2 dAway4 = vec2(0.0);
                float mC4 = waterAt3(pos.xy);
                bool touched4 = (mC4 < 0.5);
                // wT4=触岸推力权重(mask<0.5渐强); gW20=岸法向可信度软门
                float wT4 = smoothstep(0.50, 0.32, mC4);
                float gW20 = 0.0;
                {
                    float dS20 = 0.30 * max(fishLenPx3, 8.0);
                    vec2 g20 = vec2(
                        waterAt3(pos.xy + vec2( dS20, 0.0))
                      - waterAt3(pos.xy + vec2(-dS20, 0.0)),
                        waterAt3(pos.xy + vec2(0.0,  dS20))
                      - waterAt3(pos.xy + vec2(0.0, -dS20)));
                    float gL20 = length(g20);
                    if(gL20 > 0.02){
                        gW20 = smoothstep(0.02, 0.10, gL20);
                        dAway4 = g20 / gL20;    // 指向水深增大=离岸向(真法向)
                        for(int kD4 = 0; kD4 <= 4; kD4++){
                            if(waterAt3(pos.xy - dAway4
                                        * (fishLenPx3 * 0.125 * float(kD4))) < 0.5){
                                dMin4 = 0.125 * float(kD4);
                                break;
                            }
                        }
                    }
                    // g≈0且touched=深陆(全岸)→dAway4零=深岸消散分支(旧语义)
                }
                if(touched4){
                    // === 触碰岸消散判定 (#1778R15/R17) ===
                    // ⊥判据=岸法向vs洄游向(R15: 风主语义"垂直于风向的边界"),
                    // |dot|>0.98(±11.5°, 仅近水平岸); dAway4零=4向全陆深岸。
                    // 倾斜/∥岸触碰不在此消散, 落下方R17统一沿岸修正滑行。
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
                // === #1778R17 统一沿岸修正(触碰+安全域同式, 连续无状态翻转) ===
                // R15的"触碰=切向+0.45离岸 / 安全域=纯切向插值"两式在触碰边界
                // 跳变(0.45↔0): 触碰帧推离岸→下帧未触碰→cruiseDir每帧自dirW3
                // 重建回正上行→又触岸→... =风主"光滑斜边爬楼梯样抖游"根因。
                // 新: 单一连续式 — 沿岸向=洄游沿岸切向(归一, 恒与洄游同向:
                // dot(tanW,dirW3)=1−dot²≥0 绝不掉头) + 离岸偏置hug随探得岸距
                // 连续衰减(触岸0.45 → 半鱼长0), 方向场连续无翻转=光滑沿岸滑行;
                // 岸尽处dAway4消失, cruiseDir下帧自dirW3重建=自动归航。
                if(dMin4 < 0.5 && (dAway4.x != 0.0 || dAway4.y != 0.0)
                   && life > 0.66){
                    float incW3 = dot(dirW3, dAway4);
                    // #1778R20: 近⊥岸(|inc|>0.98)安全域**不切向化** — 切向
                    // 投影|tanW|=√(1−inc²)→0, normalize放大噪声=纯水平巡游
                    // (底部横着游根因)。保持洄游向直行, 触碰即由上方⊥消散
                    // 接管 — 与R15"近水平岸消散"语义闭环。
                    // 斜岸(≤0.98)切向化+hug: hug离岸偏置可反转上游性(dV4·
                    // dirW3=upK+hug·inc, inc→−1时0.45|inc|>upK=掉头下游,
                    // R19实测w.jpg斜岸dot≈−0.13<0)。钳hug≤(upK−0.20)/(−inc)
                    // 保dot≥0.20(≈11.5°, 与⊥守卫边界连续: inc=−0.98时
                    // upK=0.199→hug=0, 平滑过渡); 好处: 斜岸滑行向≈真实岸
                    // 切向(不再被hug压平成横移), 贴岸靠vn3动量清除+微hug。
                    if(abs(incW3) <= 0.98){
                        float hugW = clamp(1.0 - dMin4 * 2.0, 0.0, 1.0) * 0.45;
                        if(incW3 < -0.001){
                            float upK20 = sqrt(max(1.0 - incW3 * incW3, 0.0));
                            hugW = min(hugW, max(0.0, (upK20 - 0.20) / (-incW3)));
                        }
                        vec2 tanW15 = dirW3 - dAway4 * incW3;
                        if(dot(tanW15, tanW15) > 0.04){
                            vec2 dV4 = normalize(normalize(tanW15)
                                                 + dAway4 * hugW);
                            // 沿岸切向化按法向可信度软门渐入
                            cruiseDir3F = normalize(mix(cruiseDir3F,
                                                        vec3(dV4, 0.0), gW20));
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
            // === #1778R8h→R8t: 4向扫描已前置(shoreAhead3块前), 旧块删除 ===
            vec3 perpDir3F = vec3(-dirW3.y, dirW3.x, 0.0);
            // #1778R7: 半对角用世界尺寸(uCollision=RT尺度会让wrap在屏内触发=闪现)
            float halfDiag3 = length(uWorldScreen) * 0.5
                             + 120.0 * pxS;
            if(isSchool){
                // 群: 目标=前方无穷远+编队侧向槽位散布 (行进向编队形态)
                float latOff3 = (memberFF - 0.5) * 2.0 * spacing * 3.0;
                targetF = pos + cruiseDir3F * 10000.0 + perpDir3F * latOff3;
                anchorVelF = cruiseDir3F * maxSpdF;
            } else {
                // 单鱼: 恒向穿越目标=行进向∞远 (#1778: 旧y钳发射盒+|dy|>0.3分支
                // 废除 — 3D cruise已按视角正确承载纵向, y钳会与行进向打架)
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
            // #1778R9: wrap传送块整体删除 — 岸上跳入水点(L2328)/全域随机
            // 再入(L2355)/上游回传(L2370)三处位置传送=瞬移观感源, 且传送
            // 结果覆盖岸线控制(架构层冲突); 生命周期改由R9状态机(触碰⊥
            // 阻挡消散/∥滑行)+图边放行+整体出图销毁(oob块)统一接管。
            // 图内孤立微水洼(双向miss)场景由状态机触碰分支消散兜底。
            if(!inWaterF){
                // 无水域限定: 对角wrap持续流 —
                // 沿行进向出屏(对角半长)后回卷到上游屏外40px, 穿图连续无瞬移
                // (z同回卷 — 俯视时行进含纵深分量, 只卷xy会让z单调漂出透视带)
                float projW3 = dot(pos, cruiseDir3F);
                if(projW3 > halfDiag3) {
                    pos -= cruiseDir3F * (halfDiag3 * 2.0 + 40.0*pxS);
                    // ★#1984(风主#9090"巨大鱼斜45°穿屏"根因b): wrap回卷纵深轴
                    // 钳域带 — 行进向含纵深分量时回卷把该轴也平移(实测侧视
                    // 洄游每次wrap y单侧-1200px, 6次累计y=-7218域外远征 →
                    // 侧视y=纵深, vs透视viewZ=max(·,8%cd)钳位=persp放大12.5×
                    // =巨鱼斜穿屏); 回卷后纵深轴拉回域带内(自愈存量漂移鱼)。
                    pos.y = clamp(pos.y, boundsCnF.y - boundsExtF.y * 0.9,
                                          boundsCnF.y + boundsExtF.y * 0.9);
                }
            }
            // #1778R14e: R7c 80px缓冲带淡出**整块删除** — 与R13 oob"整鱼
            // 出图销毁"(#8366钦定)冲突: 大鱼渲染半长rF6>80px时R7c先触发=
            // 鱼尾仍在图上就淡出消失(非整鱼离图); 且R7c矩形不旋转(rot≠0
            // 时错位), R13判框=center/disp旋转公式+per-变体rF6几何精确,
            // 全场景覆盖R7c。图边生命周期=放行穿出→整鱼出图oob销毁, 单一
            // 语义单点实现(R13 oob块), 淡出观感由death块deathScale/Alpha
            // 统一承载。
            // z钳(#1778问题2) → #1778R7重做: 深度带±max(|sz.z|,176) + 触边
            // 位置重定向 — 超出深度带的位移折算到屏幕平面**当前行进向**(
            // cruiseDir3F.xy含岸线转向后的方向; 速率守恒); vel.z完整保留
            // (供yaw朝向)。旧版按sign(dirW3.y)固定推=岸线转向后仍沿原风向
            // 推=把横向游的鱼以86px/s顶穿上岸(风170°实测) — 已废。
            {
                // #1778R12(风主#8374"整体修改禁补丁"): z钳反弹语义重构 —
                // 旧"超带位移折算xy(速率守恒重定向)"只钳pos不清vel.z →
                // vz持续积分反复越带, 每帧xy折叠=隐形持续加速(cen实测
                // 150px/s>巡速2.6倍)+T1d一帧瞬移226px+全群持续冲出图外
                // 的统一根因。改为与mode1/2/4 z钳同构反弹: pos钳带+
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

        // === #1768 巡游目标水域钳制 — 黄金收缩 (与飞鸟唯一差异) ===
        // 出生rejection(cs_emit)保证出生在水内; 游出界根因=目标可落在岸上;
        // 沿→当前位置方向黄金收缩(0.6^k×8步)
        // #1778R14f: 谓词统一waterAt3(R14f钳制版) — 图外目标/锚点按"贴边
        // 最近点"求值: 水贴边处=水(放行穿出, 鱼不被拽停✓旧mode3图外豁免
        // 语义保留且精确化); 贴陆处=陆(收缩拉回=图外贴陆目标不再是逃逸
        // 漏洞, 与触碰/探针单一语义源)。mode3图外豁免条件删除(被精确
        // 谓词取代); 收缩试探点同谓词。
        // #1802: 旧"锚点黄金收缩"块(anchorF=pos+toA×0.6^k)删除 — #1800重构
        // 后它在编队槽位targetF=anchorF+slot计算**之后**改anchorF, 后续
        // seek消费targetF/anchorVelF, anchorF再无读取=死代码(逐鱼参考pos
        // 收缩还使成员锚点各不相同=编队内聚力来源混乱)。锚点水域感知已由
        // 上方岸界让行块+域心黄金收缩(参考域心, 全员一致)接管。
        // #1955 v9/v12/v13(风主钦定架构): 位置变化=行为/目标驱动, **目标点必须水内**
        // — 每个targetF消费前做水面mask检测(waterAt3一次采样), 不在水内则钳制。
        // 四级链: ①pos→target黄金收缩(路径首个水点) ②全败→pos→锚点收缩(锚点
        // 已由v11域心水内化保证水内, 路径末段=锚点周围必水内=**窄水带必成**)
        // ③仍败(锚点异常水外)→pos 8向420px+径向步进8×52px密集找水点(窄水带
        // 单点采样会跳过水域, 步进覆盖) ④全无水=流浪者→软推块v7消散兜底。
        // **绝不用几何中心类保底** — 图心/域心可能在岸上, 出水鱼seek岸上点=
        // 永远在水外游动(w.jpg窄水带实测88%水外根因)。
        // v19(风主#8985"每帧都检测, 出水立刻切目标回水"): 门控从inWaterF升级
        // **场景级**(mask激活+非展台即约束) — inWaterF=false的鱼(emitter关联
        // 异常/首帧等)旧门控全链旁路=水外游荡漏网; 每帧对**所有鱼**的targetF
        // 做水面检测, 不在水内立即切换为水内目标。
        // v19i: 目标侧水内判定收紧到**深水0.85**(位置侧仍0.5) — 基础航路点落
        // 在软边带(0.5~0.85)是合法目标但鱼贴岸磨蹭徘徊(实测北岸尖滩9%滞留);
        // 目标恒深水河心, 位置自然随行入深。
        // #1955(风主17:09"水面外部附近"稳态根治): 0.85→0.95 — probe17实测
        // y上限-85=椭圆上缘外19px软边带(0.85~0.95)稳态滞留; 目标收紧到
        // 0.95+与位置侧outWF21 0.95/出生实心0.99三级对齐(软边不留鱼)。
        // #1967 R23(风主实测三症状统一根因: 钳制收缩目标×arrive减速结构性
        // 冲突): ①鼠标驱离移到鱼前方卡住 ②金枪(noIdle恒游种)减速到不动
        // ③边缘仍卡 — 引擎钳制链把指岸远目标收缩成80~300px近妥协点
        // (minDstF=80pxS太小), 而seek块arrive减速带arrRF=0.35·O3+40pxS(金枪
        // 90~108px体长→O3=270~864→arrRF=135~342pxS)恰罩住妥协点; arrive语义
        // 是"接近目的地减速盘旋"但妥协点不是目的地(到达后走廊换新目标又
        // 指岸又收缩→循环)。修: 钳制前记录原始目标距+R22块尾目标延伸(保
        // 巡航推力)+seek块arrive豁免(见下方R23延伸块与arriveF行)。
        float tgtDist0F = length(targetF.xy - pos.xy);   // 钳制前原始目标距
        bool nearTgtF = false;    // 钳制后目标仍贴身(<240pxS)=妥协点, arrive豁免
        if(uWaterMaskActive > 0.5 && !schoolShow && waterAt3(targetF.xy) < 0.95){
            // v19h(风主#8985"出水立刻切目标回水"): **鱼已出水**→直接切目标=
            // 最近深水场点+80pxS延伸(跳过收缩链 — pos→岸上目标的路径收缩只会
            // 给出岸线贴边点0.89=磨蹭徘徊); 深水场点在河心=一次到位。
            if(waterAt3(pos.xy) < 0.5){
                if(waterFieldOk()){
                    vec2 dwP = waterFieldAt(pos.xy, true);
                    float ddP = length(dwP - pos.xy);
                    if(ddP < 80.0 * pxS && ddP > 1e-3){
                        vec2 uP = (dwP - pos.xy) / ddP;
                        vec2 lastP = dwP;
                        for(int kP = 1; kP <= 4; kP++){
                            vec2 qP = pos.xy + uP * (20.0 * pxS * float(kP));
                            if(waterAt3(qP) >= 0.85) lastP = qP;
                        }
                        dwP = lastP;
                    }
                    targetF.xy = dwP;
                }
                // 场不可用: 保持targetF, 软推块消散兜底
            } else {
            vec3 toTgtW = targetF - pos;
            bool clampedF = false;
            // #1955 v15: 目标钳制点须距pos≥80pxS — 收缩点贴pos时arrive减速
            // 盘旋=鱼在边界带低速徘徊不进水(实测19条spd<40滞留); 最小距离
            // 保住巡航推力, 鱼保持游速穿越边界入水。
            float minDstF = 80.0 * pxS;
            // v19c: 深水优先 — 取路径上(距pos>minDst)水值**最大**点。旧"首个≥0.5点"
            // =岸线贴边目标(tgt≈0.89软边带), seek到岸缘又被行为力拉扯=岸边徘徊;
            // v8锚点同lesson(最大值点=路径最深处, 为槽位/游走留余量)。
            float bestWF = -1.0;
            vec3 bestTF = targetF;
            for(int kC = 0; kC < 8; kC++){
                float tShF = pow(0.6, float(kC + 1));
                vec3 tTryF = pos + toTgtW * tShF;
                float wTF = waterAt3(tTryF.xy);
                if(wTF >= 0.85 && length(tTryF.xy - pos.xy) > minDstF
                   && wTF > bestWF){
                    bestWF = wTF;
                    bestTF = tTryF;
                }
            }
            if(bestWF >= 0.85){
                targetF = bestTF; clampedF = true;
            }
            // ② 向锚点(v11保证水内)收缩 — 窄水带(线框宽<采样间距)时
            // pos→target连线可能无水, 但pos→锚点路径末段必在水内
            if(!clampedF){
                vec3 toAnc9 = anchorF - pos;
                for(int kA9 = 0; kA9 < 8; kA9++){
                    float tA9 = pow(0.75, float(kA9 + 1));
                    vec3 pA9 = pos + toAnc9 * tA9;
                    if(waterAt3(pA9.xy) >= 0.5){ targetF = pA9; clampedF = true; break; }
                }
            }
            if(!clampedF && waterFieldOk()){
                // ③ 目标=最近水点场深水点(#1955 v17 场查询替代8向径向步进;
                // 深水点离岸有余量=无v15的arrive贴边徘徊问题; 场静态无逐帧
                // 跳变)。绝不用"方向×距离"外推点(未检测, 窄水带外推即穿出)。
                // v18: 深水点距pos<80pxS时沿(pos→深水点)向延伸到80pxS —
                // 取延伸线上**最后水内采样点**(20pxS×4步, 采样点必检waterAt3)
                // — 深水点贴岸时arrive减速盘旋=岸边低速徘徊根因; 延伸穿过窄
                // 水带时截取最后水内点=目标恒水内且保巡航推力。
                vec2 dwP = waterFieldAt(pos.xy, true);
                float ddP = length(dwP - pos.xy);
                if(ddP < 80.0 * pxS && ddP > 1e-3){
                    vec2 uP = (dwP - pos.xy) / ddP;
                    vec2 lastP = dwP;
                    for(int kP = 1; kP <= 4; kP++){
                        vec2 qP = pos.xy + uP * (20.0 * pxS * float(kP));
                        if(waterAt3(qP) >= 0.85) lastP = qP;
                    }
                    dwP = lastP;
                }
                targetF.xy = dwP;
            }
            // 场不可用(mask整域无水): 保持targetF, 软推块v7消散回收(原④语义)
            }   // v19h 水内鱼收缩链else闭合
        }

        // === #1967(风主#8961准则): 目标连线水内校验+切向绕岸/贴边滑行 ===
        // 准则(风主质询): 目标须在水面mask内且**pos→target连线全程水内**;
        // 贴边鱼目标恒为**沿岸切向远点(arrive减速带外)**→seek∥岸线与软推
        // 不冲突→沿岸巡航不停驻。
        // 病理两段(8620实例60鱼实测): 【段1 连线穿岸】河湾场景target水内但
        // pos→target连线中途穿岸 — 上方钳制链①~④只保证**目标点**水内(≥0.85/
        // 0.95), ②/③场点可落在连线穿岸侧。【段2 贴边停驻(主病理, R22引擎
        // 实测)】贴边鱼速度4~17px/s且xy力≈0(非高速振荡)=目标链收缩退化
        // (钳制①收缩点贴身/深水候选全败)→seek≈0停驻(8620实测贴边带22/60条,
        // 多条4~17px/s) — seek(朝岸/零)与软推(L3851+离岸法向)力平衡/目标失效。
        // 本块(独立于钳制块; 门含targetF水内 — target落岸已由上方钳制块处理):
        // 分支A(穿岸, 优先): 10步mix扫描连线记录最后深水点lastDeep(≥0.85,
        // 无则pos), 中途水值<0.5→在lastDeep取mask梯度n(中心差分, 指水内)+
        // 岸线切向t(⊥n, 与连线方向夹角小侧), target=lastDeep+normalize(t+
        // n·0.35)·extD(切向主导绕岸+法向回水分量防再贴岸, extD=clamp(连线
        // 长,80pxS,240pxS)), 候选须深水≥0.85否则试反侧(-t+n·0.35)。两侧全败/
        // 梯度退化退lastDeep(至少连线水内), 但lastDeep距pos<40pxS(贴身目标=
        // seek≈0停驻)时改用分支B'同款切向目标(120pxS档, 同样水内校验+反侧
        // 回退)防停驻。
        // 分支B'(贴边滑行, 连线水内): pos水值<0.88(软边带)+无鼠标交互
        // (fishSteerW≤0.001 — 交互目标600pxS不可偏折=治鼠标迟钝)+目标非明确
        // 离岸(dot(dir,n)<0.25)或目标贴身(len<240pxS)才偏折(明确离岸的合法
        // 巡游不碰)→n=pos梯度, t=⊥n取与当前水平航向同侧(低速fallback=目标
        // 方向, 与航向连续零掉头), extD=max(len,240pxS)(arrive带外防呆滞),
        // 候选=pos+normalize(t·0.92+n·0.40)·extD, ≥0.85则改写; 失败同方向
        // ×0.6距离重试(窄河适配); 再失败试反侧(-t·0.92+n·0.40)·extD; 全败
        // 保持原target。无违反零改动。每鱼≤10+4+4次waterAt3采样, 与锚点
        // 让行块/钳制链同量级。
        float wPosL67 = waterAt3(pos.xy);
        if(uWaterMaskActive > 0.5 && !schoolShow && waterFieldOk()
           && wPosL67 >= 0.5 && waterAt3(targetF.xy) >= 0.5){
            vec2 dL67 = targetF.xy - pos.xy;
            float lenL67 = length(dL67);
            float eL67 = max(20.0 * pxS, 24.0);
            vec2 lastDL67 = pos.xy;
            bool crossL67 = false;
            for(int kL67 = 1; kL67 <= 10; kL67++){
                vec2 pL67 = mix(pos.xy, targetF.xy, float(kL67) * 0.1);
                float wL67 = waterAt3(pL67);
                if(wL67 < 0.5){ crossL67 = true; break; }
                if(wL67 >= 0.85) lastDL67 = pL67;
            }
            if(crossL67){
                // 分支A: 穿岸绕岸重定向
                vec2 gL67 = vec2(
                    waterAt3(lastDL67 + vec2(eL67, 0.0))
                        - waterAt3(lastDL67 - vec2(eL67, 0.0)),
                    waterAt3(lastDL67 + vec2(0.0, eL67))
                        - waterAt3(lastDL67 - vec2(0.0, eL67)));
                float gl67 = dot(gL67, gL67);
                bool okAL67 = false;
                if(gl67 > 1e-10){
                    vec2 nL67 = gL67 / sqrt(gl67);       // 梯度=指向水内法向
                    vec2 tL67 = vec2(-nL67.y, nL67.x);   // 岸线切向(⊥n)
                    if(dot(tL67, dL67) < 0.0) tL67 = -tL67;  // 与连线夹角小侧
                    float extL67 = clamp(lenL67, 80.0 * pxS, 240.0 * pxS);
                    vec2 c1L67 = lastDL67 + normalize(tL67 + nL67 * 0.35) * extL67;
                    if(waterAt3(c1L67) >= 0.85){
                        targetF.xy = c1L67; okAL67 = true;
                    } else {
                        vec2 c2L67 = lastDL67 + normalize(-tL67 + nL67 * 0.35) * extL67;
                        if(waterAt3(c2L67) >= 0.85){ targetF.xy = c2L67; okAL67 = true; }
                    }
                }
                if(!okAL67){
                    // 全败/梯度退化兜底: lastDeep距pos<40pxS(贴身=seek≈0
                    // 停驻)→B'同款航向同侧切向目标(120pxS档+反侧); 否则保
                    // lastDeep(至少连线水内)
                    if(length(lastDL67 - pos.xy) < 40.0 * pxS){
                        vec2 gPL67 = vec2(
                            waterAt3(pos.xy + vec2(eL67, 0.0))
                                - waterAt3(pos.xy - vec2(eL67, 0.0)),
                            waterAt3(pos.xy + vec2(0.0, eL67))
                                - waterAt3(pos.xy - vec2(0.0, eL67)));
                        float gpl67 = dot(gPL67, gPL67);
                        if(gpl67 > 1e-10){
                            vec2 nPL67 = gPL67 / sqrt(gpl67);
                            vec2 hdL67 = (length(vel.xy) > 1.0)
                                       ? normalize(vel.xy)
                                       : dL67 / max(lenL67, 1e-3);
                            vec2 tPL67 = vec2(-nPL67.y, nPL67.x);
                            if(dot(tPL67, hdL67) < 0.0) tPL67 = -tPL67;
                            vec2 cTL67 = pos.xy
                                       + normalize(tPL67 * 0.92 + nPL67 * 0.40)
                                         * 120.0 * pxS;
                            if(waterAt3(cTL67) < 0.85){
                                cTL67 = pos.xy
                                      + normalize(-tPL67 * 0.92 + nPL67 * 0.40)
                                        * 120.0 * pxS;
                            }
                            if(waterAt3(cTL67) >= 0.85) targetF.xy = cTL67;
                            else targetF.xy = lastDL67;
                        } else {
                            targetF.xy = lastDL67;
                        }
                    } else {
                        targetF.xy = lastDL67;
                    }
                }
            } else if(lenL67 > 1e-3 && wPosL67 < 0.88
                      && fishSteerW <= 0.001){
                // 分支B': 贴边滑行(连线水内但目标链退化=主病理)
                vec2 gPL67 = vec2(
                    waterAt3(pos.xy + vec2(eL67, 0.0))
                        - waterAt3(pos.xy - vec2(eL67, 0.0)),
                    waterAt3(pos.xy + vec2(0.0, eL67))
                        - waterAt3(pos.xy - vec2(0.0, eL67)));
                float gpl67 = dot(gPL67, gPL67);
                if(gpl67 > 1e-10){
                    vec2 nPL67 = gPL67 / sqrt(gpl67);    // pos处指向水内法向
                    vec2 dirL67 = dL67 / lenL67;
                    // 目标非明确离岸(dot<0.25)或目标贴身(<240pxS)才偏折
                    if(dot(dirL67, nPL67) < 0.25 || lenL67 < 240.0 * pxS){
                        vec2 hdL67 = (length(vel.xy) > 1.0)
                                   ? normalize(vel.xy)
                                   : dirL67;
                        vec2 tPL67 = vec2(-nPL67.y, nPL67.x);
                        if(dot(tPL67, hdL67) < 0.0) tPL67 = -tPL67;  // 航向同侧
                        float extL67 = max(lenL67, 240.0 * pxS);   // arrive带外
                        vec2 uTL67 = normalize(tPL67 * 0.92 + nPL67 * 0.40);
                        vec2 c1L67 = pos.xy + uTL67 * extL67;
                        if(waterAt3(c1L67) >= 0.85){
                            targetF.xy = c1L67;
                        } else {
                            vec2 c1rL67 = pos.xy + uTL67 * (extL67 * 0.6);  // 窄河
                            if(waterAt3(c1rL67) >= 0.85){
                                targetF.xy = c1rL67;
                            } else {
                                vec2 c2L67 = pos.xy
                                           + normalize(-tPL67 * 0.92 + nPL67 * 0.40)
                                             * extL67;
                                if(waterAt3(c2L67) >= 0.85) targetF.xy = c2L67;
                                // 全败: 保持原targetF
                            }
                        }
                    }
                }
            }
            // 无穿岸且贴边条件不满足: targetF零改动
            // ── R23 目标延伸(钳制收缩×arrive减速冲突根治, 顺序: 钳制链→
            // R22连线校验(分支A/B')→本延伸→seek) ──
            // 妥协点距离显著缩水(<原始距0.6且<400pxS)→沿目标方向步进延伸
            // (40pxS×10步至400pxS), 记录最后waterAt3≥0.75点(阈值介于水内0.5
            // 与深水0.85之间: 浅水河全域0.5~0.85可用, 又不过度贴岸); 延伸点
            // 距>当前距1.3×才替换(保巡航推力, 到达后走廊自然换新目标, 鱼恒速
            // 巡游/逃离); 延伸后仍<240pxS→nearTgtF=true(seek块arrive豁免)。
            // 对驱离目标(600pxS被钳收缩后)同样生效=无条件快速逃离(风主
            // 钦定), 快速摆尾由turnSeekF(cosSeekF)自动跟随新目标方向。
            {
                float curE23 = length(targetF.xy - pos.xy);
                if(curE23 > 1e-3
                   && curE23 < min(tgtDist0F * 0.6, 400.0 * pxS)){
                    vec2 uE23 = (targetF.xy - pos.xy) / curE23;
                    vec2 extP23 = targetF.xy;
                    float extD23 = curE23;
                    for(int kE23 = 1; kE23 <= 10; kE23++){
                        vec2 qE23 = pos.xy + uE23 * (40.0 * pxS * float(kE23));
                        if(waterAt3(qE23) >= 0.75){
                            extP23 = qE23;
                            extD23 = 40.0 * pxS * float(kE23);
                        }
                    }
                    if(extD23 > curE23 * 1.3) targetF.xy = extP23;
                    if(length(targetF.xy - pos.xy) < 240.0 * pxS) nearTgtF = true;
                }
            }
        }

