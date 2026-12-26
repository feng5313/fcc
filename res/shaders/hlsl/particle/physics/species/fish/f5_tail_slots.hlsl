// 位移约束与转向一起提交，然后更新尾摆和身体弯曲。
        bool blockedF = false;
        if(wmOn6 && !schoolShow && !fishStatic && fishModeF != 3){
            float2 fromScrF = fishScrXY(swimOriginF, fishViewCe, fishViewSe);
            float2 toScrF = fishScrXY(pos, fishViewCe, fishViewSe);
            // 岸线拦截只拒绝越界步，不把速度旋成与头向不一致的切向。
            if(waterAt3Scr(toScrF) < 0.5 && waterAt3Scr(fromScrF) >= 0.5
               && !(flowOnF && length(flowPx3) > maxSpdF)){
                pos = swimOriginF;
                blockedF = true;
            }
        }
        // === 生物网格槽位维护 — 槽位化占用 + 移动约束 + 增量迁移 ===
        // 粒子移动不得进入槽位已满的立方格; 移动后把自身id+关键信息
        // (体型/种类=info槽)从旧格子槽位迁移到新格子槽位。
        // 每鱼最多2格(头尾两点pos±fwd×0.30len, 同格去重), 每格占
        // nSlot槽(1~4, 按实际渲染全长bioShapeOf映射 — total=round(len/格对角线)
        // 钳1..8, ≤1为1格1槽否则2格×ceil(total/2)); 体长用fishBioLenF精确渲染
        // 全长(动态类型注入), 大鱼多槽表达体积=同格余量骤减形成空间威慑。
        // 协议: ①格集不变=无操作 ②跨格=claimSet全或无(每格占满nSlot槽, 保留
        // 重叠旧格己方槽)成功后释放不再覆盖的旧格槽。③空槽不足时缩步重试，
        // 全败则同时退回位置和朝向。④整体出域=释放全部槽位转
        // 自由态; 单点出域=该点不占格。
        // 首帧占位失败(出生堆积)的新生儿=gridless(计数bioGridless): 出生拒绝
        // (cs_emit覆盖格空槽不足重投)+分离力疏散后自动补位。
        if(uBioGrid.x > 0.5 && !fishStatic && !blockedF){
            uint pidBg = idx + 1u;
            // 精确渲染全长优先(动态类型注入通道); 内置鱼回退扫描块的
            // 近似链(spScale×1.75)
            float lenBg = (fishBioLenF > 0.0) ? fishBioLenF : bioMyLen;
            uint packBg = bioPackInfo(lenBg, bioSpecies, condT < 0.0, schoolJoin);
            int nSlotBg, nCellT;
            bioShapeOf(lenBg, nCellT, nSlotBg);
            // 体轴朝向: heading-first后头≡运动方向; 低速保持朝向
            float3 fwdBg = (length(vel) > 1.0) ? normalize(vel) : float3(-rollVel, pitchVel, 0.0);
            uint cellsBg[BIO_SEGS] = {0u,0u,0u,0u,0u,0u,0u,0u};
            int  nBg = 0;
            if(!bioCoverCells(pos, fwdBg, lenBg, cellsBg, nBg)){
                // 整体出域: 释放全部槽位 (域外自由态: 回域后重新占位)
                bioReleaseOwner(pidBg, idx);
            } else {
                // 读旧owner格集(撕裂自愈: 与ids不一致的槽在release时CAS no-op)
                uint oldBg[BIO_SEGS] = {0u,0u,0u,0u,0u,0u,0u,0u};
                int  nOldBg = 0;
                [loop] for(int k = 0; k < BIO_SEGS; k++){
                    uint ow = bioOwnerAt(idx, k);
                    if(ow != 0u && nOldBg < BIO_SEGS){
                        // 同格多槽去重(旧表逐槽记录, 格集比对只需格号)
                        uint cO = (ow - 1u) >> 2;
                        bool dupO = false;
                        [loop] for(int q = 0; q < nOldBg; q++)
                            if(oldBg[q] == cO){ dupO = true; break; }
                        if(!dupO) oldBg[nOldBg++] = cO;
                    }
                }
                // 格集diff(双向)+槽数匹配(大小滑条实时变化→nSlot动态,
                // 格集不变但槽数≠期望也需迁移): 新集中有旧集没有的格(需claim)
                // 或 旧集中有新集没有的格(收缩需释放多余槽 — 漏掉会槽位泄漏)
                // → 需迁移
                int wantBg = nSlotBg * nBg;
                int haveBg = 0;
                [loop] for(int k = 0; k < BIO_SEGS; k++)
                    if(bioOwnerAt(idx, k) != 0u) haveBg++;
                bool needMig = (nOldBg == 0) || (haveBg != wantBg);
                [loop] for(int i = 0; i < nBg && !needMig; i++){
                    bool inOld = false;
                    [loop] for(int k = 0; k < nOldBg; k++)
                        if(oldBg[k] == cellsBg[i]){ inOld = true; break; }
                    if(!inOld) needMig = true;
                }
                [loop] for(int k = 0; k < nOldBg && !needMig; k++){
                    bool inNew = false;
                    [loop] for(int i = 0; i < nBg; i++)
                        if(cellsBg[i] == oldBg[k]){ inNew = true; break; }
                    if(!inNew) needMig = true;
                }
                if(!needMig){
                    // 格集与槽数均不变: 槽位与info不动 (体长/物种静态)
                } else {
                    uint ownBg[BIO_SEGS] = {0u,0u,0u,0u,0u,0u,0u,0u};
                    int  nOwnBg = 0;
                    if(bioClaimSet(cellsBg, nBg, nSlotBg, pidBg, packBg, ownBg, nOwnBg)){
                        // 迁移成功: 释放旧owner中所有不在own集的槽(弃格槽+同格
                        // 多余槽), 写新owner表
                        [loop] for(int k = 0; k < BIO_SEGS; k++){
                            uint ow = bioOwnerAt(idx, k);
                            if(ow == 0u) continue;
                            bool keep = false;
                            [loop] for(int i = 0; i < nOwnBg; i++)
                                if(ownBg[i] == ow){ keep = true; break; }
                            if(!keep) bioRelease((ow - 1u) >> 2, int((ow - 1u) & 3u), pidBg);
                        }
                        [loop] for(int i = 0; i < nOwnBg; i++)
                            bioOwnerSet(idx, i, ownBg[i]);
                        [loop] for(int i = nOwnBg; i < BIO_SEGS; i++)
                            bioOwnerSet(idx, i, 0u);
                        InterlockedMax(counters[0].bioSlotsPeak, uint(nSlotBg * nBg));
                    } else if(nOldBg == 0){
                        // gridless占位失败: 新生儿/回域鱼(满格堆积, 出生重投+疏散自愈)
                        InterlockedAdd(counters[0].bioGridless, 1u);
                    } else {
                        // 这一帧的游动已经加进 pos. 进不去新格就退回游动前, 槽位仍在那里.
                        float3 posSafeF = swimOriginF;
                        bool slidBg = false;
                        [loop] for(int axBg = 0; axBg < 3 && !slidBg; axBg++){
                            // 转角随行程等比缩短，用候选体轴重新检查头尾占格。
                            float fractionBg = exp2(-float(axBg + 1));
                            float stepBg = yawStepF * fractionBg;
                            float yawBg = yawStartF + stepBg;
                            float2 dirBg = float2(-sin(yawBg), cos(yawBg));
                            float3 velBg = float3(dirBg * length(vel.xy), vel.z) * fractionBg;
                            float3 candBg = lerp(posSafeF, pos, fractionBg)
                                          + (velBg - vel * fractionBg) * dt;
                            if(wmOn6 && !schoolShow && fishModeF != 3
                               && waterAt3P(candBg, fishViewCe, fishViewSe) < 0.5
                               && waterAt3P(posSafeF, fishViewCe, fishViewSe) >= 0.5)
                                continue;
                            float3 fwdTry = length(velBg) > 1.0 ? normalize(velBg) : float3(dirBg, 0.0);
                            uint cTry[BIO_SEGS] = {0u,0u,0u,0u,0u,0u,0u,0u};
                            int  nTry = 0;
                            if(bioCoverCells(candBg, fwdTry, lenBg, cTry, nTry)){
                                uint ownTry[BIO_SEGS] = {0u,0u,0u,0u,0u,0u,0u,0u};
                                int  nOwnTry = 0;
                                if(bioClaimSet(cTry, nTry, nSlotBg, pidBg, packBg,
                                               ownTry, nOwnTry)){
                                    [loop] for(int k = 0; k < BIO_SEGS; k++){
                                        uint ow = bioOwnerAt(idx, k);
                                        if(ow == 0u) continue;
                                        bool keep = false;
                                        [loop] for(int i = 0; i < nOwnTry; i++)
                                            if(ownTry[i] == ow){ keep = true; break; }
                                        if(!keep) bioRelease((ow - 1u) >> 2, int((ow - 1u) & 3u), pidBg);
                                    }
                                    [loop] for(int i = 0; i < nOwnTry; i++)
                                        bioOwnerSet(idx, i, ownTry[i]);
                                    [loop] for(int i = nOwnTry; i < BIO_SEGS; i++)
                                        bioOwnerSet(idx, i, 0u);
                                    pos = candBg;
                                    vel = velBg;
                                    yawLeftF += yawStepF - stepBg;
                                    yawStepF = stepBg;
                                    yawVel = yawBg;
                                    if(abs(yawVel) > 3.14159265) yawVel -= sign(yawVel) * 6.2831853;
                                    rollVel = -dirBg.x;
                                    pitchVel = dirBg.y;
                                    slidBg = true;
                                    InterlockedMax(counters[0].bioSlotsPeak, uint(nSlotBg * nTry));
                                }
                            }
                        }
                        if(!slidBg
                           // #2210 水流豁免: 顶不住的冲走鱼(被生态循环
                           // 接管)不回退 — 满格回退使鱼冻结在下游网格域边
                           // =永远出不了图(销毁循环断裂)+推进/回退帧级循环
                           // 抖动; 穿过满格直至出域(bioCoverCells失败释放
                           // 槽位), 平流推出图由自杀块销毁+源头补发。
                           && !(flowOnF && length(flowPx3) > maxSpdF)){
                            pos = posSafeF;
                            // 头鱼完全受阻，解散后各自游动，3 秒后允许重组。
                            if(schoolAmHead && disbandSlot >= 0){
                                InterlockedMax(counters[0].schoolDisband, uint(time + 3.0));
                                uint casIgnBg;   // GL: atomicCompSwap(schoolHeads[disbandSlot], disbandCurH, 0u)
                                InterlockedCompareExchange(counters[0].schoolHeads[disbandSlot], disbandCurH, 0u, casIgnBg);
                                schoolAmHead = false;
                                schoolJoin = false;
                            }
                            blockedF = true;
                        }
                    }
                }
            }
            // 统一info刷新 — hunt位(bit15)是动态状态(状态机每帧可
            // 翻转), 格集不变/迁移成功/滑行/回退时info都可能陈旧(claim只写
            // 新占槽)。遍历owner表对己方每槽直接重写(单写者=槽主, 无CAS需求;
            // 出域释放后owner已空=无操作)。
            [loop] for(int k = 0; k < BIO_SEGS; k++){
                uint owF = bioOwnerAt(idx, k);
                if(owF == 0u) continue;
                bioCellSetInfo((owF - 1u) >> 2, int((owF - 1u) & 3u), packBg);
            }
        }
        // 状态机计时槽写回(bio网格
        // 关闭时preyVis恒false→condT=time自回idle态, 亦需写回保持一致)
        p.typeColor.w = condT;
        if(blockedF){
            yawLeftF += yawStepF;
            yawVel = yawStartF;
            pitchVel = cos(yawVel);
            rollVel = sin(yawVel);
            yawStepF = 0.0;
            vel = float3(0.0, 0.0, 0.0);
        }
        // 用最终提交的三维位移扫过已保存的精确航点。到点即结束航段，下一步推进前重选。
        if(storeTurnF && !blockedF && -p.extra2.w > time && !(restOn6 && legState6 <= 4.5)
           && p.extra3.x < -1.5){
            int cellHitF = int(-p.extra3.x - 1.0) % 262144;
            float3 wpHitF = wpExact(cellHitF, p.extra.x);
            float3 stepF = pos - swimOriginF;
            float uF = saturate(dot(wpHitF - swimOriginF, stepF) / max(dot(stepF, stepF), 1e-8));
            if(distance(swimOriginF + stepF * uF, wpHitF) <= reachF){
                p.extra2.w = 0.0;
                yawLeftF = 0.0;
            }
        }
        p.extra3.z = storeTurnF ? yawLeftF : 0.0;
        float turnNavF = saturate(abs(yawLeftF + yawStepF) / 0.8);
        float turnSeekF = smoothstep(1.25, 2.2, abs(yawLeftF + yawStepF));
        // === 尾摆渲染接口 (鱼mesh消费, 飞鸟无此): swimPhase相位 + beatE能量 ===
        // 相位频率×速度比kinC(慢游慢摆/冲刺快摆); beatE=kinC×(1+转弯响应) —
        // VS摆幅包络: 静止近收鳍, 巡航全幅, 急转/冲刺大幅摆尾
        {
            // 物种表: 小鱼3.0/大鱼1.8/锦鲤1.4/鲑鱼2.0/群5-9对应成员
            float swimHzF = (fsv==0) ? 3.0 : (fsv==1) ? 1.8
                          : (fsv==2||fsv==3) ? 1.4 : (fsv==4) ? 2.0
                          : (fsv==5) ? 3.2 : (fsv==6) ? 2.2 : (fsv==7) ? 1.5
                          : (fsv==8) ? 2.2 : 2.0;
            {
                int emIdPh = int(p.extra.y);
                if(emIdPh >= 0 && emIdPh < uEmitterWindCount)
                    if(emitters[emIdPh].extraParams.z > 0.5)
                        swimHzF = emitters[emIdPh].velParams.w;   // vfxA尾摆频率override
            }
            // 鱼缸物种尾摆频率(hook通道) — 与VS effHzV/FS sk1.x同源
            if(fishHzF > 0.01) swimHzF = fishHzF;
            // 速度度量用length(vel)而非length(vel.xz) — 尾摆频率∝全速度
            // (生物正确): 平视垂直行进/俯视纵深行进全速计入, 摆尾恒正常
            // (xz分量度量在纯垂直/纵深行进时几乎不摆尾)。
            float spdHsF = length(vel);
            // 物种巡航速度: 与maxSpd基线同源 {90,60,76,76,70,79,95,110,88,75}
            float vCrF = (fsv==0)?90.0:(fsv==1)?60.0:(fsv==2)?76.0:(fsv==3)?76.0:(fsv==4)?70.0
                       :(fsv==5)?79.0:(fsv==6)?95.0:(fsv==7)?110.0:(fsv==8)?88.0:75.0;
            // 鱼缸鱼vCr=注入巡航速度 — 巡航基准=自身巡航速度 → 巡航kinC≈1
            // (物种标定sway满幅+标定频率), 冲刺增强/悬停减弱语义保序
            // (恒定基准会使摆动节律与自身游速脱钩)。
            if(fishCruiseF > 1.0) vCrF = fishCruiseF;
            float kinCF = clamp(pow(clamp(spdHsF / max(vCrF * pxS, 1.0), 0.12, 2.0), 0.75), 0.12, 1.65);
            float turnExecF = saturate(abs(yawStepF) / max(dt, 1e-4) / 1.5);
            float turnBstF = max(turnSeekF, turnNavF * 0.6) * turnExecF;
            if(fleeAll6) turnBstF = max(turnBstF, turnExecF);
            // #2210 急流顶水激励: 顶流鱼(vel与flow对向)摆尾强度挂水流
            // 对抗 — 真实鱼急流顶流=burst持续全力摆尾(频率可达巡航3×,
            // 幅度满档), 而kinC只反映|vel|(钳maxSpd后≈1.1档悠闲观感)=
            // 摆尾跟不上水流速度。oppos=速度对水流的方向余弦(纯方向,
            // 与速度模无关 — 满速顶流=1); effort=flow/maxSpd(>1钳1=
            // 顶不住满档)。频率专线flowBst×3.0(持续全力>机动瞬时1.6×,
            // 锦鲤1.4Hz→4.2Hz), 幅度走turnBst管线(beatE+1.1×满档)。
            // 顺流游鱼oppos≈0零加成, 静水flowOnF=false零影响。
            float flowBstF = 0.0;
            if(flowOnF){
                float flowSpdF5 = length(flowPx3);
                float opposF5 = clamp(-dot(vel, flowPx3)
                                      / max(length(vel) * flowSpdF5, 1.0),
                                      0.0, 1.0);
                float effortF5 = clamp(flowSpdF5 / max(maxSpdF, 1.0), 0.0, 1.0);
                flowBstF = opposF5 * effortF5;
                turnBstF = max(turnBstF, flowBstF);
            }
            // 总频率钳6Hz(60fps下每帧<36°相位步进, 小鱼4.6Hz物种×2.0机动
            // 加成=9.2Hz闪烁; 钳后全物种视觉连续)
            // 机动频率加成1.6 — 真实鱼急转频增≤1.6×(2.0×与速度脱钩过强)。
            float hzEffF = min(max(max(kinCF, turnBstF * 1.6), flowBstF * 3.0),
                               6.0 / max(swimHzF, 0.5));
            // 回绕周期2π×21 — #2585: VS胸/腹鳍相位倍率25/21(非整数)在2π
            // 回绕点跳变2π×4/21(68.6°)=每尾摆周期一次鳍跳变(idle慢摆最显眼)。
            // 21=倍率分母: 回绕跳变=鳍相位2π×25整数倍=全程连续; 体波倍率1
            // 天然兼容。新增鳍相位倍率的分母必须整除21(或同步改本周期)。
            p.extra.w = glslMod(p.extra.w + 6.2831853 * swimHzF * hzEffF
                            * lerp(0.85, 1.15, frac(seed*0.031)) * dt,
                            6.2831853 * 21.0);
            if(fishStatic){
                pitch = 0.30;   // 特写悬停轻摆
            } else {
                // turnEffF=turnBstF(需求∪执行率) — 不含瞬时
                // turnRF(|yawStep|/dt)项: yaw EMA目标噪声尖峰会直接进
                // beatTgt=单帧甩尾爆发; 执行率已承载ω语义且经需求项门控。
                float turnEffF = turnBstF;
                // beatE自EMA低通 —
                // 瞬时值直接写槽会让kinCF速度噪声直接进包络(VS envT/foldT),
                // 低速带(噪声/速度比大)整鱼摆幅帧间忽大忽小=摆动跳变观感。
                // beatE是肌肉能量=慢变量, τ≈0.45s
                // 指数趋近: 噪声滤除+C-start转身0.4s内63%发力渐强(自然)
                // +转身结束渐止。rotation.y槽自读自写(pitch初值=本帧旧值)。
                // EMA不对称 — 上升τ≈0.055s(dt×18):
                // 真实C-start stage1仅20~60ms全身发力; 下降τ≈0.45s渐止保持。
                // 上升率按机动需求turnBstF插值(2.2→18.0) — 巡航速度噪声带
                // (kinC呼吸)走慢EMA τ=0.45s, 仅真实机动(turnSeekF>0)才
                // 爆发快充, 速度噪声永不透传。
                // 快道18.0=转弯速度×2(0.1s级掉头)配套:
                // 急转全程满能量大幅摆尾; 慢道2.2/噪声防御语义不变。
                float beatTgtF = clamp(kinCF + 1.1 * turnEffF, 0.0, 1.9);
                float kBeatF = (beatTgtF > pitch)
                             ? min(1.0, dt * lerp(2.2, 18.0, turnBstF))
                             : min(1.0, dt * 2.2);
                pitch = pitch + (beatTgtF - pitch) * kBeatF;
            }
            // 深度速度已由推进控制器平滑，渲染直接使用同帧俯仰。
            bool hueHoldB = (p.typeColor.z >= 0.0 && p.typeColor.z < 361.0);
            if(p.typeColor.z < -0.5 || (aliasP && !hueHoldB)){
                float pitchF = atan2(vel.z, max(length(vel.xy), 1e-4));
                p.typeColor.z = clamp(pitchF, -1.30, 1.30) - 4.0;
            }
        }
        // @LUA_INJECT:cs_fish_behavior

        // 转向结束时曲率包络精确归零。自然游动的体波由 swimPhase 独立驱动。
        float speedB = length(vel.xy);
        float omegaB = yawStepF / max(dt, 1e-4);
        float curvatureB = -omegaB * bioMyLen / max(speedB, 1.0);
        float bendB = clamp(curvatureB, -0.95, 0.95) * smoothstep(0.05, 0.25, abs(omegaB));
        float envelopeB = smoothstep(0.0, fleeAll6 ? 0.75 : 0.45, abs(yawLeftF));
        float tauB = fleeAll6 ? 0.06 : clamp(0.18 * bioMyLen / max(speedB, 1.0), 0.09, 0.25);
        roll = lerp(roll, bendB, 1.0 - exp(-dt / tauB));
        roll = clamp(roll, -0.95 * envelopeB, 0.95 * envelopeB);
        if(yawStepF == 0.0 || roll * bendB <= 0.0) roll = 0.0;
    }
