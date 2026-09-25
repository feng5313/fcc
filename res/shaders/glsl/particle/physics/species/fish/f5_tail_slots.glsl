// ============================================================================
// [cs_physics·species/fish/f5_tail_slots.glsl] 鱼群(type6)⑤: 尾摆相位/beatE能量EMA/pitchEMA/转弯弯曲/生物网格槽位claim-then-release迁移/水域单向阀 — 含cs_fish_behavior注入标记行(位置不可动)
// 管线位置: main()体 | 源: 原cs_physics.glsl L5225-L5717 (#2037物种分离重构, 内容逐字搬迁)
// ============================================================================
        // === 尾摆渲染接口 (鱼mesh消费, 飞鸟无此): swimPhase相位 + beatE能量 ===
        // 相位频率×速度比kinC(慢游慢摆/冲刺快摆); beatE=kinC×(1+转弯响应) —
        // VS摆幅包络: 静止近收鳍, 巡航全幅, 急转/冲刺大幅摆尾
        {
            // #1784物种表: 小鱼3.0/大鱼1.8/锦鲤1.4/鲑鱼2.0/群5-9对应成员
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
            // #1873R11: 鱼缸物种尾摆频率(hook通道) — 与VS effHzV/FS sk1.x
            // 同源(旧CS恒fsv9表2.0Hz, 三端脱钩: 金龙标定1.6/蓝枪2.6/柠檬鲨
            // 1.3全被2.0覆盖)
            if(fishHzF > 0.01) swimHzF = fishHzF;
            // #1778R6(风主#8346-1"鱼不摆尾"根治): 速度度量length(vel.xz)→
            // length(vel) — 平视(viewCos=1)下mode3逆353°风行进几乎全在vel.y
            // (xz≈0.13×spd), kinC=pow(0.12,0.75)≈0.2 → beatE≈0.2 → 摆幅包络
            // ≈0.08=肉眼不摆尾。尾摆频率∝全速度(生物正确), 改全速度量:
            // 平视垂直行进/俯视纵深行进全速计入, 摆尾恒正常。
            float spdHsF = length(vel);
            // #1784物种巡航速度: 与maxSpd基线同源 {90,60,76,76,70,79,95,110,88,75}
            // #1869(风主): fsv5小鱼速度×0.66 → vCr同步缩放, kinC速度比/摆频
            // 节律不变(摆幅衰减另由VS端sway承担, 频率保持灵动)
            // #2019(风主#9150): 锦鲤(fsv2/3/7)游速加倍 → vCr同步×2(38→76, 55→110)
            float vCrF = (fsv==0)?90.0:(fsv==1)?60.0:(fsv==2)?76.0:(fsv==3)?76.0:(fsv==4)?70.0
                       : (fsv==5)?79.0:(fsv==6)?95.0:(fsv==7)?110.0:(fsv==8)?88.0:75.0;
            // #1873R11(风主"大型鱼摆尾幅度、频率和游动速度完全不匹配"):
            // 鱼缸鱼vCr=注入巡航速度 — 恒75基准使神仙(26~34)kinC≈0.5摆幅
            // 频率双欠压、蓝枪(150)kinC顶格1.65包络饱和, 摆动节律与自身
            // 游速完全脱钩; 巡航基准=自身巡航速度 → 巡航kinC≈1(物种标定
            // sway满幅+标定频率), 冲刺增强/悬停减弱语义保序。
            if(fishCruiseF > 1.0) vCrF = fishCruiseF;
            float kinCF = clamp(pow(clamp(spdHsF / max(vCrF * pxS, 1.0), 0.12, 2.0), 0.75), 0.12, 1.65);
            // #1869(风主"转身必须伴随大幅度摆尾")R3: 摆尾频率/幅度与限幅后
            // 角速度解耦 — ①频率: 巡航kinC(慢游慢摆)∪机动满频1.05(掉头减速
            // kinC↓但机动加成拉起=真实鱼机动转身尾鳍全力拍水, 频率不随前进
            // 速度跌落; 静止/直线巡游turnNav=0零影响); ②幅度: beatE=
            // kinC+1.1×max(限幅后turnRF/2.2, 机动需求) — 转身全程(即使ω被
            // 物理上限钳慢)满档1.3×增强段大幅摆尾(0.8=满幅, >1=增强)。
            // #1873R10: 掉头激励合成turnBstF(残差turnNavF∪行为级turnSeekF)
            // — 真实C-start: 转身0.3~0.5s全程满档; 频率加成→满档×2.0×物种
            // 频率(swimPhase为连续累加器, 频率突增不产生相位跳变)。
            // #1873R13/R14: 甩尾激励=行为需求(turnNavF∪turnSeekF)×**转向
            // 执行率**(实际角速度/1.5+0.25启动保底) — 甩尾与转向互为因果,
            // seek慢/目标远时头慢转→激励低=空摆消失; 交互逃离/急转(ω满档)
            // →激励满=真甩尾保持。
            // #1873R17(#8774七改"莫名快速摆尾却不改向"): 执行率保底0.25→
            // 0.05 — ω=0(无转向)时激励=max(nav,seek)×0.25≈0.25×EMA残差
            // 噪声=直游/静止无端快摆根因; 5%保底仅维持极慢seek缓转的可见
            // 微摆。需求∪改加权: seek(行为级掉头)直通, nav(EMA目标残差,
            // 含航向微调噪声)×0.6降权 — 真实掉头seek满档主导不受影响。
            float turnExecF = clamp(abs(yawStepF) / max(dt, 1e-4) / 1.5
                                    + 0.05, 0.0, 1.0);
            float turnBstF = max(turnSeekF, turnNavF * 0.6) * turnExecF;
            // 总频率钳6Hz(60fps下每帧<36°相位步进, 小鱼4.6Hz物种×2.0机动
            // 加成=9.2Hz闪烁; 钳后全物种视觉连续)
            // #1873R17(#8774七改"摆尾频率与游动速度必须匹配"): 机动频率
            // 加成2.0→1.6 — 真实鱼急转频增≤1.6×, 旧2.0×与速度脱钩过强。
            float hzEffF = min(max(kinCF, turnBstF * 1.6),
                               6.0 / max(swimHzF, 0.5));
            p.extra.w = mod(p.extra.w + 6.2831853 * swimHzF * hzEffF
                            * mix(0.85, 1.15, fract(seed*0.031)) * dt, 6.2831853);
            if(fishStatic){
                pitch = 0.30;   // 特写悬停轻摆
            } else {
                // #1873R15: turnEffF=turnBstF(需求∪执行率) — 删除瞬时
                // turnRF(|yawStep|/dt)项: yaw EMA目标噪声尖峰直接进beatTgt=
                // 单帧甩尾爆发(空摆残留根因); 执行率(clamp(ω/1.5+0.25))已
                // 承载ω语义且经需求项门控, 噪声不再直通。
                float turnEffF = turnBstF;
                // #1873R7(#8774复检"背鳍/尾鳍摆动跳变"根治): beatE自EMA低通 —
                // 旧版瞬时值直接写槽: kinCF=速度噪声直接进包络(VS envT/foldT),
                // 低速带(噪声/速度比大)beatET呼吸→整鱼摆幅帧间忽大忽小=摆动
                // 跳变观感。beatE是肌肉能量=慢变量(生物 semantics), τ≈0.45s
                // 指数趋近: 噪声滤除+C-start转身0.4s内63%发力渐强(自然)
                // +转身结束渐止。rotation.y槽自读自写(pitch初值=本帧旧值)。
                // #1873R10(风主#8808"掉头必须大幅摆尾"): EMA改**不对称** —
                // 上升τ≈0.055s(dt×18): 真实C-start stage1仅20~60ms全身发力,
                // 旧对称τ=0.45s把0.3~0.5s掉头全程的能量爬坡磨成弱摆(甩尾
                // 疲软根因#2); 下降τ≈0.45s渐止保持(R7防跳变语义不变)。
                // R10b(#8774二改"周期性突兀跳变"防御): 上升率按机动需求
                // turnBstF插值(2.2→18.0) — 巡航速度噪声带(kinC呼吸)走慢EMA
                // τ=0.45s(R7语义完整保留), 仅真实机动(turnSeekF>0)才爆发
                // 快充, 速度噪声永不透传=跳变零回归。
                // ★#2029(风主#9236): 9.0→18.0 — 转弯速度×2(180°掉头0.2s→
                // 0.1s)配套: 摆尾能量爬坡τ0.11→0.055s同步减半, 急转全程
                // 满能量大幅摆尾; 慢道2.2/噪声防御语义不变。
                float beatTgtF = clamp(kinCF + 1.1 * turnEffF, 0.0, 1.9);
                float kBeatF = (beatTgtF > pitch)
                             ? min(1.0, dt * mix(2.2, 18.0, turnBstF))
                             : min(1.0, dt * 2.2);
                pitch = pitch + (beatTgtF - pitch) * kBeatF;
            }
            // #1873R8(#8806"疯狂点头"+#8807"身体水平不俯仰"双解): **pitch EMA
            // 状态机**——俯仰与yaw同构获得时间常数(风主"yaw有2s冷却pitch为何
            // 没有"架构质问的正解): 目标=平滑速度的垂直分量(头≡游向, 行为
            // 驱动), τ≈0.4s惯性(高频vy噪声±30px/s滤除=点头灭; 行为级上浮
            // 下潜0.4s渐变跟随=自然抬头/低头)。
            // 状态槽: base+18(typeColor.z)编码=pitchEMA-4.0 ∈[-5.05,-2.95]
            // 恒<0 → VS L1806 hue<0本色守卫不受扰(鱼缸colorHue=-1本色语义
            // 保留); 该槽出生后CS不再写(hue是出生快照), v5起hue消费走
            // vColor链(VS/FS均不读本槽调制颜色) — 鱼域确认空闲。
            // 守卫: 仅本色/已编码(<-0.5)的鱼启用(用户自定义色hue≥0的鱼
            // 不碰槽=色相语义保留, 代价=该类鱼俯仰恒水平)。
            // R12(风主"贴图又乱了"): 鱼缸动态鱼(aliasP)**恒编码** — 发射器
            // paramHue=0.0(sidecar实测)使出生typeColor.z=0, 旧守卫<-0.5
            // 永拒编码+VS误入hue≥0染色分支=整鱼错色灾难; aliasP域hue槽
            // 已被R8正式征用(VS端配套恒本色守卫), 首帧编码后自愈。
            // ★#8774v38b(风主"鱼群继承昆虫, 应该原生支持自定义颜色"): R12
            // 无条件恒编码把**合法用户色相**([0,360))也覆盖 → 昆虫同源自定义
            // 色(z=hue+sat)1帧后失效(VS端[167,203)硬排除band-aid同步废除)。
            // 根治: hueHoldB=槽值为合法用户色相域 → 让位(色相语义保留, R8
            // 原注释已认可俯仰恒水平代价); 其余值(本色-1/已编码<-0.5/R12防御
            // 域)恒编码自愈 — 域判定取代无条件侵占, 零槽冲突。
            // ★#8774v39: 上界<360→<361 — 编码值floor(hue)+sat(≤0.99)在hue=
            // 360端点(RPC emitters.add可传360≡0红)时=360.xx, 旧上界误判出域
            // →pitchEMA覆盖=自定义色失效; pitchEMA编码域[-5.05,-2.95]与[0,361)
            // 无交集, 放宽零冲突。
            bool hueHoldB = (p.typeColor.z >= 0.0 && p.typeColor.z < 361.0);
            if(p.typeColor.z < -0.5 || (aliasP && !hueHoldB)){
                float upE = vel.z;
                float plE = length(vel.xy);
                float pitchPrevE = p.typeColor.z + 4.0;   // 解码(首帧-4+4=0)
                float pitchTgtE = atan(upE, max(plE, 1.0));
                // 低速信任门(总速): 悬停期俯仰目标锁零; 机动(总速高)满信任。
                // 门限锚当前期望速度maxSpdF(此处已含pxS/idle缩放/activityF/
                // 交互地板, 与L3677 banking trust同构)而非裸巡航 — idle缓游
                // (25%巡航)的垂直机动同样满信任, 真悬停(v→0)仍锁零。
                // ★#9163: 信任门全鱼生效 — 旧(fishCruiseF>1.0)?:1.0使内置鱼
                // 门恒旁路, 低速vz残值直进俯仰(w.jpg底部带实测82次/12s俯仰
                // 跳变, spd=1.7px/s鱼dp=0.6rad); max(maxSpdF,1)防vfxF=0特写
                // 平滑带退化。交互期maxSpdF抬高门限=鱼速高无感, idle锁零。
                pitchTgtE *= smoothstep(0.12 * max(maxSpdF, 1.0),
                                        0.35 * max(maxSpdF, 1.0), length(vel));
                // 俯仰EMA不对称: 大变化(垂直机动启停)快充τ≈0.15s, 小变化
                // (悬停噪声)慢充τ≈0.4s — 机动瞬态不滞后, 噪声照滤。
                float kPitE2 = (abs(pitchTgtE - pitchPrevE) > 0.15) ? 6.7 : 2.5;
                if(fishSteerW > 0.001 && fishSteerOrbit < 1.5)
                    kPitE2 = max(kPitE2, 16.0);
                pitchPrevE += (pitchTgtE - pitchPrevE) * min(1.0, dt * kPitE2);
                pitchPrevE = clamp(pitchPrevE, -1.30, 1.30);
                // R8c: 软死区校准(风主"只会完全水平活动"纠正) — R8b死区(3.4°~
                // 10.3°)过宽把行为级俯仰也灭了。EMA后残余噪声(±30px/s高频
                // 经τ0.4s低通)≈0.9° → 死区(1.1°,4.6°)只灭噪声级残余;
                // vy=30px/s真实垂直机动pitch=8.5°满幅表达(身体跟随俯仰)。
                pitchPrevE *= smoothstep(0.02, 0.08, abs(pitchPrevE));
                p.typeColor.z = pitchPrevE - 4.0;          // 编码回槽
            }
        }
        // #1873 鱼缸: Lua注入钩子 — 行为扩展入口(打斗/追逐/躲避/觅食等
        // 群间与个体级行为力)。位置=内置seek/banking/尾摆接口全部完成后、
        // type==6块收尾前: accel可追加行为力, roll/pitch(beatE)/yawVel可覆盖,
        // pos/vel只读(积分在下写回块)。作用域: 全部鱼块局部(maxSpdF/targetF/
        // anchorF/boundsCnF/boundsExtF/fsv/fvidx CS侧=shapeParam/flockSeed/
        // fishSteerW/fishMouseAttract/pxS/time/dt/seed/emitters SSBO/pos/vel/
        // accel/roll/pitch/yawVel/yawStepF)。
        // @LUA_INJECT:cs_fish_behavior

        // === 转弯弯曲: 体轴弧角=κ×体长(κ=角速度/游速), EMA时间常数∝体长
        // 通过时间(与游速匹配); turnPhase角度门+软死区滤慢速方向噪声 ===
        {
            float dtB = max(dt, 1e-3);
            float vB = length(vel);
            float swimB = smoothstep(0.15, 0.35, vB / max(maxSpdF, 1.0));
            float ageB = p.extra3.x;
            if(ageB >= 0.0){
                ageB = min(ageB + dtB, 3.0);
                p.extra3.x = ageB;
            } else {
                ageB = 1.0;
            }
            float ageK = smoothstep(0.25, 0.70, ageB);
            float lenB = (fishBioLenF > 1.0) ? fishBioLenF : bioMyLen;
            float bendTgtB = 0.0;
            if(turnPhase >= 0.0 && abs(turnOmegaF) > 1e-3 && vB > 1.0){
                // 体轴弧角=κ×体长(带符号), 尾滞后方向由连续κ符号承载
                float bendEqB = turnOmegaF * lenB / vB;
                float ampB = clamp(-bendEqB, -0.95, 0.95);
                float deadB = smoothstep(0.05, 0.18, abs(ampB));   // 软死区滤残噪
                bendTgtB = ampB * deadB * swimB * ageK;
                // 掉头后半程大幅摆尾激励(beatE地板)
                if(turnPhase >= 0.5)
                    pitch = max(pitch, 1.25 + 0.4 * min(abs(bendEqB), 1.5));
            }
            // 建立时间τ=0.35×体长通过时间; 回正略快(肌肉回弹)。下限0.18s:
            // #9106"到达最大弯曲弧度时间太短"— 慢速小鱼τ不劣化到帧级
            float tauB = clamp(0.35 * lenB / max(vB, 1.0), 0.18, 0.55);
            if(abs(bendTgtB) < abs(roll)) tauB *= 0.8;
            roll = roll + (bendTgtB - roll) * (1.0 - exp(-dtB / tauB));
        }
        // 方向修正已移积分前; 此处为槽位维护与模带匹配

        // === #1915+#8832+#1929 生物网格槽位维护 — 槽位化占用 + 移动约束 + 增量迁移 ===
        // 需求#8831: 粒子移动不得进入槽位已满的立方格; 移动后把自身id+关键信息
        // (体型/种类=info槽)从旧格子槽位迁移到新格子槽位。
        // 需求#1929: 每鱼最多2格(头尾两点pos±fwd×0.30len, 同格去重), 每格占
        // nSlot槽(1~4, 按实际渲染全长bioShapeOf映射 — total=round(len/格对角线)
        // 钳1..8, ≤1为1格1槽否则2格×ceil(total/2)); 体长用fishBioLenF精确渲染
        // 全长(动态类型注入), 大鱼多槽表达体积=同格余量骤减形成空间威慑。
        // 协议: ①格集不变=无操作 ②跨格=claimSet全或无(每格占满nSlot槽, 保留
        // 重叠旧格己方槽)成功后释放不再覆盖的旧格槽。③空槽不足=不得进入(滑行
        // /回退, 速度保留, 分离力疏散后下帧自解)。④整体出域=释放全部槽位转
        // 自由态; 单点出域=该点不占格。
        // 首帧占位失败(出生堆积)的新生儿=gridless(计数bioGridless): 出生拒绝
        // (cs_emit覆盖格空槽不足重投)+分离力疏散后自动补位。
        if(uBioGrid.x > 0.5 && !fishStatic){
            uint pidBg = idx + 1u;
            // #1929: 精确渲染全长优先(动态类型注入通道); 内置鱼回退扫描块的
            // 近似链(spScale×1.75)
            float lenBg = (fishBioLenF > 0.0) ? fishBioLenF : bioMyLen;
            // #1929R3: info带hunt位(bit15) — scan端邻居零成本读取"大鱼是否
            // 捕食中"(小鱼eat三重判定数据源); condT<0=hunt触发态
            if(isSchool && life > 0.7 && schoolPace > 1.0){
                // #9201+#9215(风主重申禁硬改位置/方向): 逃离期头鱼**模锁豁免**
                // (不硬压回巡航速; 逃离加速唯一承载=行为力: E1驱离velDes全额
                // +seek刚度, 低帧率下alignKF×dt守卫钳0.85仍一步85%达标) —
                // 成员仅保留落群判定豁免与既有模带匹配(方向保留, #9167审查
                // 留用机制), 不扩大硬改作用域
                // #9270(风主): 夺食(attOn)同豁免 — 吸引全过程脱离群游,
                // 速度节奏由夺食arrive-seek唯一承载(③绕行慢速不被模带
                // 拉回schoolPace, 落群标记不误触发)
                bool fleeOn = (fishSteerW > 0.001 && fishSteerOrbit < 1.5)
                              || bioThreatD < 1e8 || attOn;
                if(schoolAmHead){
                    schoolJoin = true;
                    if(!fleeOn){
                        float sHd2 = length(vel);
                        if(sHd2 > 1.0)
                            vel *= schoolPace / sHd2;   // 模锁(方向保留; #9279已统一)
                    }
                } else {
                    float sNow = length(vel);
                    float fleeSp = (bioThreatD < 1e8) ? max(paceSp, schoolPace) : schoolPace;
                    if(sNow < schoolFloor && !fleeOn){
                        // 落群标记(追赶力在积分前); 逃离期不落群防误标记
                        schoolJoin = false;
                    } else if(sNow > 0.5 && sNow < fleeSp){
                        vel *= fleeSp / sNow;       // 模带匹配(方向保留)
                    } else if(sNow > fleeSp * 1.05 && !fleeOn){
                        // #9280(风主): 过快余速压回群速(事件冲刺残留
                        // 2.2×maxSpdF在回归群游后立即归位; 5%死带防抖)
                        vel *= fleeSp / sNow;
                    }
                }
            }
            // ★#9163/#9167: 旧"cruiseLock钉头+yawEMA无门直写+pitchEMA直写+
            // xz平面bank覆盖"块整体删除 — 四处直写绕过heading-first状态机
            // (trust门6~20pxS低速冻结)与pitchEMA状态机(τEMA+信任门):
            // ①cruiseLock直写yawVel=cruiseYaw: 换航点(3~6s窗口, 实测跳变
            //   与窗口精确吻合)朝向瞬跳100~176°, 朝向硬改违反#9167行为驱动;
            // ②else支vel.xy>1.0pxS即直写: 低速噪声方向进EMA(lat槽污染);
            // ③pitchEMA直写atan(vz): 绕过τ0.4s EMA=俯仰跳变源;
            // ④atan(-vx,-vz)是平视时代(xz水平面)残留, 世界系水平面=xy。
            // 删除后heading-first(L4878块)唯一权威: yawVel/lat槽EMA=xy平面
            // 速度方向, 低速冻结保持; 渲染头≡vel(VS直取)随ω钳平滑转向,
            // 换点=行为目标变化→seek+ω(含C-start爆发)自然急转, 零瞬跳。
            uint packBg = bioPackInfo(lenBg, bioSpecies, condT < 0.0, schoolJoin);
            int nSlotBg, nCellT;
            bioShapeOf(lenBg, nCellT, nSlotBg);
            // 体轴朝向: heading-first后头≡运动方向; 低速fallback +x
            vec3 fwdBg = (length(vel) > 1.0) ? normalize(vel) : vec3(1.0, 0.0, 0.0);
            uint cellsBg[BIO_SEGS];
            int  nBg = 0;
            if(!bioCoverCells(pos, fwdBg, lenBg, cellsBg, nBg)){
                // 整体出域: 释放全部槽位 (域外自由态: 回域后重新占位)
                bioReleaseOwner(pidBg, idx);
            } else {
                // 读旧owner格集(撕裂自愈: 与ids不一致的槽在release时CAS no-op)
                uint oldBg[BIO_SEGS];
                int  nOldBg = 0;
                for(int k = 0; k < BIO_SEGS; k++){
                    uint ow = bioOwnerN[idx * uint(BIO_SEGS) + uint(k)];
                    if(ow != 0u && nOldBg < BIO_SEGS){
                        // 同格多槽去重(旧表逐槽记录, 格集比对只需格号)
                        uint cO = (ow - 1u) >> 2;
                        bool dupO = false;
                        for(int q = 0; q < nOldBg; q++)
                            if(oldBg[q] == cO){ dupO = true; break; }
                        if(!dupO) oldBg[nOldBg++] = cO;
                    }
                }
                // 格集diff(双向)+槽数匹配(#1929: 大小滑条实时变化→nSlot动态,
                // 格集不变但槽数≠期望也需迁移): 新集中有旧集没有的格(需claim)
                // 或 旧集中有新集没有的格(收缩需释放多余槽 — 漏掉会槽位泄漏)
                // → 需迁移
                int wantBg = nSlotBg * nBg;
                int haveBg = 0;
                for(int k = 0; k < BIO_SEGS; k++)
                    if(bioOwnerN[idx * uint(BIO_SEGS) + uint(k)] != 0u) haveBg++;
                bool needMig = (nOldBg == 0) || (haveBg != wantBg);
                for(int i = 0; i < nBg && !needMig; i++){
                    bool inOld = false;
                    for(int k = 0; k < nOldBg; k++)
                        if(oldBg[k] == cellsBg[i]){ inOld = true; break; }
                    if(!inOld) needMig = true;
                }
                for(int k = 0; k < nOldBg && !needMig; k++){
                    bool inNew = false;
                    for(int i = 0; i < nBg; i++)
                        if(cellsBg[i] == oldBg[k]){ inNew = true; break; }
                    if(!inNew) needMig = true;
                }
                if(!needMig){
                    // 格集与槽数均不变: 槽位与info不动 (体长/物种静态)
                } else {
                    uint ownBg[BIO_SEGS];
                    int  nOwnBg = 0;
                    if(bioClaimSet(cellsBg, nBg, nSlotBg, pidBg, packBg, ownBg, nOwnBg)){
                        // 迁移成功: 释放旧owner中所有不在own集的槽(弃格槽+同格
                        // 多余槽), 写新owner表
                        for(int k = 0; k < BIO_SEGS; k++){
                            uint ow = bioOwnerN[idx * uint(BIO_SEGS) + uint(k)];
                            if(ow == 0u) continue;
                            bool keep = false;
                            for(int i = 0; i < nOwnBg; i++)
                                if(ownBg[i] == ow){ keep = true; break; }
                            if(!keep) bioRelease((ow - 1u) >> 2, int((ow - 1u) & 3u), pidBg);
                        }
                        for(int i = 0; i < nOwnBg; i++)
                            bioOwnerN[idx * uint(BIO_SEGS) + uint(i)] = ownBg[i];
                        for(int i = nOwnBg; i < BIO_SEGS; i++)
                            bioOwnerN[idx * uint(BIO_SEGS) + uint(i)] = 0u;
                        atomicMax(bioSlotsPeak, uint(nSlotBg * nBg));
                    } else if(nOldBg == 0){
                        // gridless占位失败: 新生儿/回域鱼(满格堆积, 出生重投+疏散自愈)
                        atomicAdd(bioGridless, 1u);
                    } else {
                        // 这一帧的游动已经加进 pos. 进不去新格就退回游动前, 槽位仍在那里.
                        vec3 posSafeF = posBegF - velStep * dt;
                        bool slidBg = false;
                        for(int axBg = 0; axBg < 3 && !slidBg; axBg++){
                            vec3 candBg = pos;
                            if(axBg == 0)      candBg.x = posSafeF.x;
                            else if(axBg == 1) candBg.y = posSafeF.y;
                            else               candBg.z = posSafeF.z;
                            uint cTry[BIO_SEGS];
                            int  nTry;
                            if(bioCoverCells(candBg, fwdBg, lenBg, cTry, nTry)){
                                uint ownTry[BIO_SEGS];
                                int  nOwnTry = 0;
                                if(bioClaimSet(cTry, nTry, nSlotBg, pidBg, packBg,
                                               ownTry, nOwnTry)){
                                    for(int k = 0; k < BIO_SEGS; k++){
                                        uint ow = bioOwnerN[idx * uint(BIO_SEGS) + uint(k)];
                                        if(ow == 0u) continue;
                                        bool keep = false;
                                        for(int i = 0; i < nOwnTry; i++)
                                            if(ownTry[i] == ow){ keep = true; break; }
                                        if(!keep) bioRelease((ow - 1u) >> 2, int((ow - 1u) & 3u), pidBg);
                                    }
                                    for(int i = 0; i < nOwnTry; i++)
                                        bioOwnerN[idx * uint(BIO_SEGS) + uint(i)] = ownTry[i];
                                    for(int i = nOwnTry; i < BIO_SEGS; i++)
                                        bioOwnerN[idx * uint(BIO_SEGS) + uint(i)] = 0u;
                                    pos = candBg;
                                    slidBg = true;
                                    atomicMax(bioSlotsPeak, uint(nSlotBg * nTry));
                                }
                            }
                        }
                        if(!slidBg){
                            pos = posSafeF;
                            // ★#9275(风主): 头鱼位移完全被拒(三轴滑行全败
                            // =满格死锁; 此时速度向量仍被模锁/模带匹配拉高,
                            // 速度模长解散检测恒失效=圈边对冲方格堆积
                            // "卡住且不解散"根因) → 当场解散鱼群:
                            // 清头鱼槽+3秒组群冷却, 各自巡游疏散后重组。
                            if(schoolAmHead && disbandSlot >= 0){
                                atomicMax(schoolDisband, uint(time + 3.0));
                                atomicCompSwap(schoolHeads[disbandSlot], disbandCurH, 0u);
                                schoolAmHead = false;
                                schoolJoin = false;
                            }
                            // ★#9275b: 满格死锁自救 — 全回退=三轴滑行全败,
                            // 沿原方向继续撞墙无意义(解散后自巡游也一样撞)。
                            // 6轴向邻格扫描取空槽最多的方向, 航点改到该向
                            // 3格处(行为驱动: 只改航点不硬改速度/方向),
                            // 下帧朝空旷向迁移成功=逐步疏散; 全堵死(6邻全
                            // 满)时不动, 等外围腾格后本门自解。
                            if(bioInGrid){
                                ivec3 ccB9 = ivec3(int(myCellBg & 63u),
                                                   int((myCellBg >> 6u) & 63u),
                                                   int((myCellBg >> 12u) & 63u));
                                int bestFree9 = 0;
                                ivec3 bestDir9 = ivec3(0);
                                for(int a9 = 0; a9 < 6; a9++){
                                    ivec3 n9 = ccB9 + ((a9 == 0) ? ivec3( 1, 0, 0)
                                                     : (a9 == 1) ? ivec3(-1, 0, 0)
                                                     : (a9 == 2) ? ivec3( 0, 1, 0)
                                                     : (a9 == 3) ? ivec3( 0,-1, 0)
                                                     : (a9 == 4) ? ivec3( 0, 0, 1)
                                                                 : ivec3( 0, 0,-1));
                                    if(any(lessThan(n9, ivec3(0)))
                                       || any(greaterThanEqual(n9, ivec3(BIO_DIM))))
                                        continue;
                                    uint ci9 = uint(n9.x) + 64u * (uint(n9.y) + 64u * uint(n9.z));
                                    uvec4 ids9 = bioCells[ci9].ids;
                                    int free9 = 0;
                                    for(int s9 = 0; s9 < 4; s9++)
                                        if(ids9[s9] == 0u) free9++;
                                    if(free9 > bestFree9){
                                        bestFree9 = free9;
                                        bestDir9 = n9 - ccB9;
                                    }
                                }
                                if(bestDir9 != ivec3(0)){
                                    ivec3 wp9 = clamp(ccB9 + bestDir9 * 3,
                                                      ivec3(1), ivec3(62));
                                    p.extra3.x = -(float(wp9.x + 64 * (wp9.y + 64 * wp9.z)) + 1.0);
                                }
                            }
                        }
                    }
                }
            }
            // #1929R3: 统一info刷新 — hunt位(bit15)是动态状态(状态机每帧可
            // 翻转), 格集不变/迁移成功/滑行/回退时info都可能陈旧(claim只写
            // 新占槽)。遍历owner表对己方每槽直接重写(单写者=槽主, 无CAS需求;
            // 出域释放后owner已空=无操作)。
            for(int k = 0; k < BIO_SEGS; k++){
                uint owF = bioOwnerN[idx * uint(BIO_SEGS) + uint(k)];
                if(owF == 0u) continue;
                bioCells[(owF - 1u) >> 2].info[int((owF - 1u) & 3u)] = packBg;
            }
        }
        // #1929R3: 状态机计时槽写回(typeColor.w经L5654整结构落盘; bio网格
        // 关闭时preyVis恒false→condT=time自回idle态, 亦需写回保持一致)
        p.typeColor.w = condT;
        // #1955 v19d/f(风主#8983 100%水内): 水域单向阀 — ①水内鱼: 清除accel与
        // vel的**离水分量**(mask梯度反方向; 分离力/噪声把边界鱼推越岸线=出水
        // 主因; 速度级清除使水边界可入难出); ②水外鱼: 清除accel的**离水远去
        // 分量**(场最近深水点反方向; 出水鱼不再被分离力拖离, seek/软推必胜)。
        // 深水鱼梯度≈0不约束; 切向/向水全保留=沿岸滑行自然。
        if(uWaterMaskActive > 0.5 && !schoolShow && fishModeF != 3){
            if(waterAt3(pos.xy) >= 0.5){
                // v19j: 双尺度梯度 — 尖滩宽软边平台(0.5~0.8宽30px+)6px梯度≈0
                // =剪裁失效分离力照推(实测北岸滞留); 28px大尺度跨平台检出趋势
                vec2 eSD = vec2(6.0, 0.0);
                vec2 gInD = vec2(waterAt3(pos.xy + eSD) - waterAt3(pos.xy - eSD),
                                 waterAt3(pos.xy + eSD.yx) - waterAt3(pos.xy - eSD.yx));
                if(dot(gInD, gInD) <= 1e-6){
                    vec2 eS2 = vec2(28.0, 0.0);
                    gInD = vec2(waterAt3(pos.xy + eS2) - waterAt3(pos.xy - eS2),
                                waterAt3(pos.xy + eS2.yx) - waterAt3(pos.xy - eS2.yx));
                }
                if(dot(gInD, gInD) > 1e-6){
                    vec2 nOutD = -normalize(gInD);   // 指向岸(离水向)
                    float vOutD = dot(accel.xy, nOutD);
                    if(vOutD > 0.0) accel.xy -= nOutD * vOutD;
                    float vVoD = dot(vel.xy, nOutD);
                    if(vVoD > 0.0) vel.xy -= nOutD * vVoD;
                }
                // #1955 v21a(风主#8983/#8989 100%水内): 预测式越界拦截 — 下一帧
                // 预测位移(vel+accel·dt)·dt将出水时, 当帧剪除vel与accel的离水
                // 分量(**速度/加速度级=行为驱动**, 越界发生前拦截; 保留切向分量
                // =沿岸平滑滑行, 零位置回退零抖动)。上方梯度阀门在软边带平滑
                // 有效, 本拦截覆盖其梯度平带(6px/28px双尺度全0)漏剪与离散采样
                // gap — 逐帧检测, 数学上出水不可能(实测R1反弹5.8%根除)。
                if(waterFieldOk()){
                    vec2 dN21 = (vel.xy + accel.xy * dt) * dt;
                    if(dot(dN21, dN21) > 1e-6 && waterAt3(pos.xy + dN21) < 0.5){
                        vec2 pX21 = pos.xy + dN21;
                        vec2 wU21 = waterFieldAt(pX21, false) - pX21;
                        float wL21 = length(wU21);
                        if(wL21 > 1e-3){
                            wU21 /= wL21;    // 越界点→场最近水点(向水向)
                            float vX21 = dot(vel.xy, wU21);
                            if(vX21 < 0.0) vel.xy -= wU21 * vX21;
                            float aX21 = dot(accel.xy, wU21);
                            if(aX21 < 0.0) accel.xy -= wU21 * aX21;
                        }
                    }
                }
            } else if(waterFieldOk()){
                vec2 toWD = waterFieldAt(pos.xy, true) - pos.xy;
                float twD = length(toWD);
                if(twD > 1.0){
                    vec2 dirWD = toWD / twD;         // 向水(场最近深水点方向)
                    // v21a: 速度级"不再远离" — 清除vel离水远去分量, 出水鱼距水
                    // 单调不增(vel修改经存储落盘生效; accel回驱已由积分前
                    // v22b力级全替换承载 — 此处不再动accel, 避免覆盖v22b存力)。
                    float vVwD = dot(vel.xy, dirWD);
                    if(vVwD < 0.0) vel.xy -= dirWD * vVwD;
                }
            }
        }
    }

