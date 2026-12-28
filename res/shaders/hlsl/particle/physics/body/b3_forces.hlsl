// ============================================================================
// [cs_physics·body/b3_forces.hlsl] 通用力: 重力/per-emitter风场/多尺度湍流/鼠标交互(昆虫直推+鱼fishSteer*转向语义+屏面视补偿)
// (DX11译自 glsl/particle/physics/body/b3_forces.glsl)
// 管线位置: main()体
// ============================================================================
    // ================================================================
    // 力计算
    // ================================================================
    float3 accel = float3(0.0, 0.0, 0.0);

    // --- 屏幕尺度补偿: 4K屏幕上同样的绝对像素加速度视觉效果小7倍 ---
    // 所有力按1080p基准归一化, 让物理效果在不同分辨率下视觉一致
    float screenScale = max(uWorldScreen.x, uWorldScreen.y) / 1080.0;

    // --- 1. 重力 (统一980 px/s², 负质量自动反向=浮力上升) ---
    accel.y -= gravity;
    // buoyancy已废弃 — 统一用负质量实现上升

    // --- 2. 风场(3D Perlin) ---
    // 外部注入风场: 粒子 extra.y = 发射器索引 → emitters[em].windEnv
    // windEnv.xy=外部系统注入风(天气云风/RPC; 普通粒子恒0 — 粒子面板风已废除,
    // 普通粒子受风走下方微风/声浪通道), z=全局湍流(微风面板参数);
    // 无归属(emId越界)时回退 uWindBase (CPU恒0: 无归属=无风, w=全局湍流)
    float3 emWindBase = uWindBase.xyz;
    float emWindTurb = uWindBase.w;
    {
        int emId = int(p.extra.y);
        if(emId >= 0 && emId < uEmitterWindCount){
            float4 wenv = emitters[emId].windEnv;
            emWindBase = float3(wenv.x, wenv.y, 0.0);
            emWindTurb = wenv.z;
        }
    }
    float3 wp = pos*uWindParams.x + float3(0.0, time*uWindParams.y, 0.0) + noiseOffset*0.1;
    float3 wn = float3(perlin3D(wp), perlin3D(wp+float3(100.0,100.0,100.0)), perlin3D(wp+float3(200.0,200.0,200.0)));
    // 云雾/烟雾面板风响应倍率 (烟组变体×5, 云组(旧云雾)×2 — #2641合并
    // 按粒子variant分流: texIdx<127=云组;
    // 基础倍率太微弱, 风力滑条视觉可见)。只放大面板风+湍流项,
    // 微风/声浪按各自系数缩放不放大。
    float svSmoke = (type==11u||type==12u) ? clamp(p.typeColor.y - float(uTexBaseAt(12)), 0.0, 9.0) : 0.0;
    bool smokeCloudGrp = (type==11u) || (type==12u && svSmoke < 4.5);
    float cloudWindMul = (type==11u||type==12u) ? (smokeCloudGrp ? 2.0 : 5.0) : 1.0;
    // 水面只接受实际风源；发射器的向上分量对应水面远方(-Z)。
    bool floatingSheet = type <= 3u && p.extra2.x > 0.5 && uOceanAlignA.x > 0.5;
    bool floatingHull = type == 18u && p.extra3.w > 0.5 && uOceanAlignA.x > 0.5
                     && uTypeDensityAt(min(uint(p.typeColor.x), 63u)) > 0.0;
    if(floatingSheet || floatingHull) emWindBase = float3(emWindBase.x, 0.0, -emWindBase.y);
    float turbWind = (floatingSheet || floatingHull) ? 0.0 : emWindTurb;
    float3 windForce = (emWindBase*100.0*cloudWindMul + wn*turbWind*50.0*cloudWindMul*turbFactor) * windFactor;
    // 微风/声浪风力: per-type系数(uTypeWindScale)控制各emitter的响应倍率
    // 所有粒子类型都受微风/声浪影响 (系数为0时自然不受力)
    // #2902风主令: 微风/声浪力×windFactor — 风感度0=完全不受风, 1.0=当前
    // 效果(旧版不乘=恒×1), 0~2线性倍率, 默认1.0
    // 注意2: 外部风力(微风/声浪)不乘massInv, 用与风力值匹配的固定系数;
    //        质量0的昆虫(massInv=5)不能被放大, 质量5的落叶(massInv=0.2)也不能被缩小
    // extWindN 提升作用域 — t11/t12 动态平流上限需要归一化外部风力
    //   (breezeScale/airwaveScale 默认 20000/15000 ≈ 满档, /80000与/30000归一到0~1)
    // 云雾/烟雾 平流 per-emitter drive —
    //   drive = max(|本emitter面板风|×windFactor/12, 归一化外部风(本emitter系数))
    //   (per-type uTypeWindScale取首个emitter值, 多类型共存时互相覆盖;
    //   粒子面板无全局参数!)
    //   windEnv.z 槽复用: CPU uploadEmitterData 已把 windTurbulence 存 z;
    //   云雾/烟雾的 drive 由本处用 emWindBase/emWindTurb/windFactor + 本emitter
    //   的微风/声浪系数(emitters[emId].normalWind.zw)直接计算, 不依赖全局表。
    float extWindN = 0.0;
    float cloudAdvDrive = 0.0; // t11/t12 本粒子所属emitter的平流drive
    {
        // 微风/声浪系数 per-emitter【全类型】 —
        // 粒子面板的独立环境参数必须全部生效, 禁止per-type聚合表
        // (uTypeWindScale同类多emitter后写覆盖 → 调一个全变)
        float breezeScale = 0.0;
        float airwaveScale = 0.0;
        int emIdBs = int(p.extra.y);
        if(emIdBs >= 0 && emIdBs < uEmitterWindCount){
            breezeScale = emitters[emIdBs].normalWind.z;
            airwaveScale = emitters[emIdBs].normalWind.w;
        } else {
            // 无归属(越界)回退 per-type 表
            uint pairIdx = (type % 2u) * 2u;
            breezeScale = uTypeWindScale[type/2u][pairIdx];
            airwaveScale = uTypeWindScale[type/2u][pairIdx + 1u];
        }
        // 火焰(type10)禁微风/声浪平移力 — 火焰粒子位置不受外部风改变,
        // 微风/声浪与面板风统一在 VS 顶点剪切(uEnvWindExt)共同决定火焰倾斜形态
        // 流星(sv8)同禁 — 平流层陨石不受微风/声浪, 弹道直线
        // 鱼群(t6)同禁 — 水下鱼不受微风/声浪(系数默认也应为0,
        // 此处类型级硬禁=用户误调大系数也不破坏水下物理)
        // #3521: 动态鱼缸鱼(behavior alias→6)同禁 — 原硬禁只覆盖内置t6, 鱼缸
        // 扩展被迫用 airwaveScale=0 抵御风力, 连带把声浪行为响应(节律/驱散)
        // 一起关死=全屏霓虹脂鲤毫无声浪响应根因
        uint tyW6 = min(type, 63u);
        bool aliasFishW = (uBehaviorAliasAt(tyW6) == 6u) && (uBehaviorAliasAt(tyW6) != tyW6);
        if(type != 10u && type != 6u && !aliasFishW && !sparkPin4 && !(type==4u && svSp4==8u)){
            // #2902风主令: 微风/声浪力统一×windFactor — 风感度全通道线性生效
            // (0=不受风, 1=基准效果=旧版观感, 2=加倍); 微风/声浪系数是per-emitter
            // 环境响应倍率, windFactor是粒子自身受风灵敏度, 两级独立控制
            // #3485 域修正: 微风/声浪=世界水平风(x=右, z=画面深处=远), 粒子z轴反平行
            // (大=近) — z分量取负转入粒子域(与c2水流flowVZ同构); x/y同向直传(y恒0)
            windForce += float3(uBreezeWind.x, uBreezeWind.y, -uBreezeWind.z) * breezeScale * 100.0 * windFactor;
            // 飞鸟(5)/昆虫(16)不吃连续声浪风力 — 声浪响应统一走行为通道
            // (节律事件转向/重低音驱散), 直推风力会与行为层对抗
            if(type != 5u && type != 16u)
                windForce += float3(uAirwaveWind.x, uAirwaveWind.y, -uAirwaveWind.z) * airwaveScale * 100.0 * windFactor;
        }
        // 归一化外部风强度(0~1): 供 t11/t12 平流上限动态扩展
        float bN = clamp(breezeScale / 80000.0, 0.0, 1.0);
        float aN = clamp(airwaveScale / 30000.0, 0.0, 1.0);
        extWindN = max(extWindN, bN * clamp(length(uBreezeWind.xyz) * 10.0, 0.0, 1.0));
        extWindN = max(extWindN, aN * clamp(length(uAirwaveWind.xyz) * 2.5, 0.0, 1.0));
        if(type==11u || type==12u){
            // (#12796)烟雾drive线性化: 旧extWindN=breezeScale/80000(烟雾默认
            // 系数1000→0.0125≈0)+|风|×10在0.1N即饱和=任何非零风同速漂移
            // (滑条全程无效感); 改全幅线性归一(微风0-6/声浪0-10)×windFactor
            // =风感度+滑条双参数全程单调可控
            float bMag = min(length(uBreezeWind.xyz) / 6.0, 1.0);
            float aMag = min(length(uAirwaveWind.xyz) / 10.0, 1.0);
            cloudAdvDrive = clamp(length(emWindBase) * windFactor / 12.0, 0.0, 1.0);
            cloudAdvDrive = max(cloudAdvDrive, max(bMag, aMag) * windFactor);
        }
    }
    accel += windForce;

    // --- 3. 多尺度湍流飘移 (v4: 大幅增强, 加入阵风和多层频率) ---
    // 三层频率叠加:
    //   低频: 阵风事件(2-5s周期), 改变整体飘移方向 → 大幅S形轨迹
    //   中频: 可见飘动(0.5-1s周期), 产生曲线飘落路径
    //   高频: 细微抖动(0.1-0.2s周期), 翅膀般颤动
    // 湍流强度 per-emitter — #2475: 去0.2下限, 用户湍流0=漂移真归零
    // (默认0.2=config.h windTurbulence同源, 默认观感不变; 轻飘物/落叶
    //  此前被下限强制残留 980×1.2×0.3×0.2×massInv 乱晃)
    float turbUI = emWindTurb;

    // 低频: 阵风方向变化 (每粒子不同相位)
    float3 gustDir = float3(
        perlin3D(float3(seed*0.1, time*0.3, 0.0) + noiseOffset*0.01),
        perlin3D(float3(seed*0.1, time*0.3, 50.0) + noiseOffset*0.01) * 0.2,
        perlin3D(float3(seed*0.1, time*0.3, 100.0) + noiseOffset*0.01) * 0.5
    );

    // 中频: 可见飘移
    float3 dp = pos*0.015 + noiseOffset + float3(time*2.5, -time*1.5, time*1.2);
    float3 driftForce = float3(
        fbm3o3(dp),
        fbm3o3(dp + float3(17.3, 0.0, 0.0)),
        fbm3o3(dp + float3(0.0, 0.0, 43.7)) * 0.4
    );

    // 高频: 细微颤动 (仅轻粒子)
    float3 dp2 = pos*0.05 + noiseOffset*2.0 + float3(time*12.0, -time*8.0, time*6.0);
    float3 jitter = float3(
        perlin3D(dp2),
        perlin3D(dp2 + float3(5.0, 0.0, 0.0)),
        perlin3D(dp2 + float3(0.0, 0.0, 13.0))
    );

    // 合并三层: 低频0.6 + 中频1.0 + 高频0.3
    float3 totalDrift = gustDir * 0.6 + driftForce + jitter * 0.3;

    // 飘移强度: 对轻粒子大幅增强(下落速度的80-150%), 屏幕尺度补偿
    // #2475: 去0.3下限 — turbFactor=0的类型(火焰/闪电/鱼b2硬清)漂移真归零;
    // 类型默认系数(轻飘物3.0/落叶1.5)均>0.3, 默认观感不变
    float driftMag = abs(gravity) * 1.2 * turbFactor * turbUI * massInv * screenScale;
    if(abs(gravity) < 1.0) driftMag = 150.0 * turbFactor * turbUI * massInv * screenScale;
    // flake湍流飘移与质量解耦 — 锚定坠速(飘移加速度≈坠速度级):
    // 通用公式(gravity×1.2×turb×massInv)在mass0.1下≈1300px/s²(经massInv封顶1.0),
    // 相对坠速56px/s仍偏大; 雪花摆飘加速度≈坠速×1.2×湍流 = 温和摇摆不夺下落
    // #2720: fallTargetPx已含世界尺度k(图片渲染高/1000)→漂移自动跟随坠速,
    // 不再×screenScale(双重缩放); #10251绝对通道(天气真实坠速)同为本屏px/s
    if(type==8u && hvPhys <= 3u)
        driftMag = fallTargetPx * 0.6 * turbUI;  // 锚回坠速112基准(@1000px图)
    // 流星(sv8): 弹道直线 — 湍流漂移几乎归零 (仅余1%微扰保持火花活感)
    if(type==4u && svSp4==8u) driftMag *= 0.01;
    // 萤火虫与落叶同套 2D 飘移 (压 Y); 仅略抬 Z 分量做前后景深, 禁止另写 wander/dart
    totalDrift.y *= 0.2;
    // 飞鸟(type5)改走目标驱动飞行(下方专用块), 此处禁用飘移Z增强
    // (type5的统一飘移在飞行块内被抵消: 见飞行块 basicAccel 差分)
    // 昆虫(#10887原地旋转/抖动根因): 通用漂移三层噪声(中频0.4Hz+高频jitter~2Hz)
    // 在悬停期(期望速度0, hover阻尼7/s)无压制 — 稳态漂移26~128px/s(turbUI 0.2~1,
    // 4K屏再×screenScale)穿越yaw状态机trust门限(50/90) → 朝向持续追踪游走=
    // 原地旋转/抖动。活物自飞(同b4阻力豁免哲学): 仅保留低频阵风层×0.18
    // (慢变环境感, 湍流1.0时稳态≤23px/s安全带), 中高频全砍 — 飞舞有机感由
    // 昆虫块内专属低频wander(3-8s周期, 幅度悬停衰减)全权提供。
    if(type==16u) totalDrift = gustDir * 0.18;
    // 流光萤火虫(sv5) — vfxA=2.0飘移倍率 + Z×1.35 (游走+前后景深)
    if(type==4u && svSp4==5u){ totalDrift *= 2.0; totalDrift.z *= 1.35; }
    if(!floatingSheet && !floatingHull) accel += totalDrift * driftMag;

    // --- 3.5 昆虫/飞鸟鼠标交互力 ---
    // attract参数: 正=吸引绕飞, 负=驱散; 绝对值0~1对应影响半径=图片宽度×|attract|/2
    // 负值驱散距离过大 — 驱散影响半径×0.33 (吸引不变)
    // 昆虫/飞鸟是活体自行飞行, 鼠标交互力与质量无关
    // uMouse.z =「归一化激活度」(符号=当前操作极性, 幅度=动态调制: cooldown/长按渐变);
    //        实际attract = 激活度 × 本发射器|vfxC| → 多昆虫发射器各自强度, 不互串。
    //        无归属(emId越界)粒子回退全局语义(uMouse.z原值)。
    // 飞鸟与鱼群同享鼠标交互 (vfxC语义与昆虫一致)
    // 鱼群鼠标交互=转向语义状态 — 鼠标块写入, 鱼块(L1640+)消费:
    // 斥力直推vel在俯视/斜俯视下推的是vel.y(屏幕纵向≈世界Y), 而
    // yaw=atan(-vx,-vz)对vel.y不敏感 → 头不动身体横滑=倒退; 且15000px/s²
    // 一帧Δv=240px/s≫巡航40。故记录期望行进向由鱼块旋转行进向(转向语义)。
    // 驱离/吸引统一转向链 — steerW>0即偏转;
    // steerOrbit=吸引轨道模式(转向更柔和, 鱼块取低转速);
    // orbitSign由emitter派生=整群同向绕行。
    float2 fishSteerDir2 = float2(0.0, 0.0);
    // 期望行进向的世界z分量(纵深通道) — (fishSteerDir2,
    // fishSteerDirZ)=单位3D方向; 俯视锚Δ=0时恒0=旧2D零回归
    float fishSteerDirZ = 0.0;
    float fishSteerW = 0.0;
    // 视补偿后的鼠标S系坐标(鼠标块写入; 群锚点导向/鱼块消费;
    // 默认Δ=0时=uMouse.xy恒等)
    float2 fishMouseCpS = uMouse.xy;
    // 鱼光标【视线】补偿角 Δ=camEffAng(检测端写入;
    // 默认1/0=Δ0俯视锚恒等) — 光标是过屏幕点的视线非S系点:
    //   垂距=|(mx−px, my−viewY)|, viewY=[Rx(Δ)pos].y=鱼视投影y;
    //   屏向(u1,u2)→世界方向=(u1, u2·ce, −u2·se) (Rx(−Δ)逆映射)
    float fishViewCe = 1.0;
    float fishViewSe = 0.0;
    // fishSteerOrbit编码 — [0,1]=驱离/穿掠敏捷段转身权重(0=纯直线
    // 冲刺, 1=吸引回转绕弧); +2.0偏移=吸引语义(消费端解码orb=w-2·attr, 省
    // 独立flag寄存器 — 全kernel寄存器压力敏感: 附加局部数组曾致鸟/雹2×回归)
    float fishSteerOrbit = 0.0;
    // 群锚点鼠标导向用发射器级attract(门控后,
    // 全体成员同值=编队一致; 无状态纯函数, 行为目标级无速度/位置硬改)
    float fishMouseAttract = 0.0;
    // 鼠标交互=统一2D管道 — 世界系水面xy(内置鱼群原路径),
    // 全鱼(含动态鱼缸aliasP, 行为域已重映射type6)同路径; 光标域=pos.xy同系。
    // ⚠禁局部数组(寄存器压力, 鸟/雹曾2×回归), 仅标量+vec2
    float fishO3 = 0.0;                // 游离距离=3~8身长(hash, 影响半径扩容)
    if(type==16u || type==5u || type==6u){
        // === 真3D鼠标视补偿 ===
        // 视角θ下光标是视线不是S系点(世界随Rx(Δ)刚体旋转, Δ=θ−锚角:
        // 全鱼锚90°(世界系水面xy+z水深)/鸟·昆虫锚0°) — 光标按本粒子当前视深
        // zV=[Rx(Δ)·pos].z 反变换回S系: 家族A(鸟/昆虫/动态非鱼)聚拢到光标的
        // 【屏幕】位置(默认Δ=0恒等=原行为); 鱼走type==6u分支(光标与pos.xy同系,
        // 零视补偿)。
        float2 mousePos = uMouse.xy;
        {
            int emIdVc = int(p.extra.y);
            if(emIdVc >= 0 && emIdVc < uEmitterWindCount){
                float tVc = clamp(emitters[emIdVc].viewParams.x, 0.0, 1.0);
                bool wfVc = emitters[emIdVc].viewParams.y > 0.5;
                bool swVc = emitters[emIdVc].viewParams.w > 0.5;
                if(wfVc && abs(tVc - 0.5) < 0.001) tVc = 0.0;  // 水面鱼未动滑条=俯视(同VS)
                if(swVc) tVc = 0.5;                            // 特写展台=平视(同VS)
                float angVc = (tVc < 0.5) ? lerp(1.5708, 0.0, tVc*2.0)
                                          : lerp(0.0, -1.5708, (tVc-0.5)*2.0);
                // 鱼类(行为域6, 含动态鱼缸)锚恒90°=
                // 世界系水面xy+z水深(与内置鱼群同系) — dVc仅剩鸟/昆虫等
                // 家族A的鼠标视补偿用(鱼走type==6u原2D路径)。
                float anchorVc = (type==6u && !swVc) ? 1.5708 : 0.0;
                float dVc = angVc - anchorVc;
                if(type == 6u){
                    // 鱼=环绕相机(world随Rx(Δ)投影, Δ=dVc=
                    // camEffAng, tVc修正链与VS同源) — 光标必须是视线非S系点。
                    // (零补偿把屏点当水面xy点: 侧视(Δ=−90°)下屏纵=世界z
                    // 而检测比pos.y(纵深轴)=域错位=交互近乎失效。)
                    fishViewCe = cos(dVc);
                    fishViewSe = sin(dVc);
                    // 鱼: 光标与pos.xy同系(世界系水面xy), 游动不读视角。
                    // (mask/显示域判定仍用屏点uMouse.xy; 垂距补偿在toMouse处)
                    mousePos = uMouse.xy;
                } else if(abs(dVc) > 1e-5){
                    float cdVc = cos(dVc), sdVc = sin(dVc);
                    float zVv = pos.y*sdVc + pos.z*cdVc;    // 本粒子视深=[Rx(Δ)pos].z
                    mousePos = float2(uMouse.x, uMouse.y*cdVc + zVv*sdVc);
                }
            }
        }
        fishMouseCpS = mousePos;   // 补偿值供群锚点导向/鱼块消费
        float attract = uMouse.z;       // 归一化激活度 -1~1 (CPU端已除以|面板vfxC|)
        // 水面线框内的鱼群 — 鼠标吸引/驱散/点击散开
        // 忽略水面范围外的鼠标事件 (鼠标不在水内→整个交互块跳过):
        // 1) 线框mask激活 → waterMaskAt采样鼠标点 (与出生/活动限制同源判定;
        //    注意uWaterMaskActive<0.5时waterMaskAt恒返1.0, 故必须显式分支)
        // 2) mask未激活但CPU判定水面鱼(GL水波sim激活→图片显示矩形=水面,
        //    emitterWaterFish fallback同语义) → uBounds显示矩形判定
        // 非水面鱼(viewParams.y≤0.5)/无归属粒子不受任何影响
        bool waterMouseIgnore = false;
        {
            int emIdAt = int(p.extra.y);
            if(emIdAt >= 0 && emIdAt < uEmitterWindCount){
                // 流光没有昆虫的吸引强度滑杆，使用全局交互方向。
                bool firefly = type == 16u && emitters[emIdAt].typeParams.x == 4.0;
                attract *= firefly ? 0.68 : abs(emitters[emIdAt].velParams.z);
                // 发射位置为固定位置且半径>0 — 鼠标吸引/驱散/
                // 点击散开忽略发射半径范围外的鼠标事件 (飞鸟/昆虫/鱼群统一;
                // 半径==0点发射器无鼠标域限制, 交互全图生效)
                int emModeAt = int((firefly ? emitters[emIdAt].emitShift.w : emitters[emIdAt].extraParams.x) + 0.5);
                // 发射位置为全图(0)/顶部(1)/底部(2)/全屏(5)时, 鼠标交互
                // 不限制在水面mask内 — 仅mode3(逆风侧)/mode4(固定位置)保留
                // mask限制; #2225: 全屏(5)鱼不受mask范围约束(整屏可交互)
                if(emitters[emIdAt].viewParams.y > 0.5 && emModeAt != 0 && emModeAt != 1 && emModeAt != 2 && emModeAt != 5){
                    float mIn = (uWaterMaskActive > 0.5)
                        ? waterMaskAt(mousePos)
                        : ((mousePos.x > uBoundsMin.x && mousePos.x < uBoundsMax.x &&
                            mousePos.y > uBoundsMin.y && mousePos.y < uBoundsMax.y) ? 1.0 : 0.0);
                    if(mIn < 0.5) waterMouseIgnore = true;
                }
                if(emModeAt == 4){
                    // R17: 鱼原生坐标(与其他类型一致) — posShape.xy/sizeDir.xy即屏幕域
                    // 盘检查语义对鱼合理, 维持 — mode4鱼活动域
                    // 被域钳块(目标回返diskWp·0.98)恒钳盘内=鱼永不离开圆盘, 盘外鼠标
                    // 无鱼可交互; 检查按emitter mode判定(类型无关, 动态鱼类自动同权),
                    // 放开反致盘外鼠标把贴盘边缘鱼持续拽向盘边堆积。
                    float radAt = max(abs(emitters[emIdAt].sizeDir.x),
                                      abs(emitters[emIdAt].sizeDir.y));
                    if(radAt > 0.5 && distance(mousePos, emitters[emIdAt].posShape.xy) > radAt)
                        waterMouseIgnore = true;
                }
            }
        }
        if(!waterMouseIgnore){
        // 发射器级attract(全体成员同值) — 群锚点鼠标导向消费;
        // 仅type6鱼块读取(鸟/昆虫不消费, 赋值无害)
        fishMouseAttract = attract;
        float scatter = uMouse.w;       // 瞬时散开冲量 (全局, 点击散开对所有昆虫生效)
        // R17: 鱼原生屏幕坐标 pos.xy — accel积分式物理下鼠标力直接生效
        // 检测域=世界系水面xy(mousePos与pos.xy同系), 全鱼统一
        // 鱼=光标视线垂距(屏域) — viewY=[Rx(Δ)pos].y为鱼
        // 视投影y, 垂距=|(mx−px, my−viewY)|=屏上点到光标屏距(正交相机下
        // =点到视线垂距精确值); Δ=0(俯视锚)时viewY≡pos.y恒等旧2D零回归。
        float2 toMouse = mousePos - pos.xy;
        if(type == 6u)
            toMouse.y = uMouse.y - (pos.y*fishViewCe - pos.z*fishViewSe);
        float dist = length(toMouse);
        // 影响半径: |attract| × 图片宽度/2
        // attract<0驱散时半径×0.165 (驱散距离过大, 吸引分支不变);
        // 飞鸟(type5)驱散半径×0.33 (风主#2253: 加倍 — 鸟全速飞行活体,
        // 0.165≈148px半径远小于鸟机动域, 驱离"效果不明显"根源之一);
        // 昆虫(type16)同构活体(#10887): 同×0.33 — 全速飞行+悬停物种
        // 机动域大, 0.165圈(默认attract0.3时≈40px)小于昆虫活动域=迟钝根源之一;
        // 滑条|attract|→0时半径→0(公式天然满足)。
        // ×uMouseRadiusScale.x — FS全屏粒子世界=窗口(常远
        // 小于用户放大图片的AABB), 半径体感太小 → FS设2.0(主系统1.0不变)。
        float imgW = uBoundsMax.x - uBoundsMin.x;
        float influenceR = abs(attract) * imgW * 0.5
                         * ((attract < 0.0) ? ((type == 5u || type == 16u) ? 0.33 : 0.165) : 1.0)
                         * uMouseRadiusScale.x;
        // 鱼驱离半径(#2040): |attract|线性映射1~20生物格(格=网格xy最大轴)
        if(type == 6u && attract < 0.0){
            float gszR6 = max(bioGridStep().x, bioGridStep().y);
            influenceR = lerp(gszR6, 20.0 * gszR6,
                             clamp(abs(attract), 0.0, 1.0));
        }

        // 鱼吸引=四阶段航点状态机(见attractWpCell)
        // — 本块仅产出**激活信号**(fishSteerW=falloff / fishSteerOrbit>1.5
        // 吸引标记 / fishO3游离距离供状态机航点步长), 旧穿掠-回转连续场的
        // 目标偏转消费已废除(航向相对方向正反馈=原地自旋根源)。
        // 影响半径容纳完整夺食活动域(1.9×O3+60)。⚠禁局部数组(动态索引→
        // 编译器提升出分支=全类型粒子局部内存代价, 鸟/雹实测2×帧率回归):
        // 物种身长比例用三元链内联(与鱼块spSF表同值)。
        float fishOrbSide71 = 0.0;    // 回转侧向系数(-1~+1连续, 侧偏/前导δ共用)
        float fishOrbMag71 = 1.309;   // 回转侧偏幅度rad(45°~90°每循环hash)
        float fishLead71 = 0.0;       // 前导侧偏角δ(rad): 穿掠线方向随机漂移
        if(type == 6u && attract > 0.0){
            int fsvM = clamp(int(shapeParam + 0.5), 0, 9);
            float spScL = (fsvM == 0 || fsvM == 5) ? 1.00
                         : (fsvM == 1 || fsvM == 6) ? 3.00
                         : (fsvM == 4 || fsvM == 8 || fsvM == 9) ? 4.00 : 5.00;
            // 每循环hash: floor(time·0.16+seed)为循环号, 末15%淡入下一循环
            // (无状态纯函数; 鱼类航段hash同法)
            float tcI = time * 0.16 + seed * 7.13;
            float cycI = floor(tcI);
            float fI = smoothstep(0.85, 1.0, frac(tcI));
            float h1a = frac(sin(cycI * 12.9898 + seed * 78.233) * 43758.5453);
            float h1b = frac(sin((cycI + 1.0) * 12.9898 + seed * 78.233) * 43758.5453);
            float h2a = frac(sin(cycI * 93.989 + seed * 15.781) * 16384.0);
            float h2b = frac(sin((cycI + 1.0) * 93.989 + seed * 15.781) * 16384.0);
            float h3a = frac(sin(cycI * 45.123 + seed * 31.717) * 8192.0);
            float h3b = frac(sin((cycI + 1.0) * 45.123 + seed * 31.717) * 8192.0);
            float rOL = lerp(h1a, h1b, fI);
            float rOS = lerp(h2a, h2b, fI);
            float rOM = lerp(h3a, h3b, fI);
            float bodyL71 = size * spScL * 1.75 * max(screenScale, 0.05);
            float imgW71 = uBoundsMax.x - uBoundsMin.x;
            // 游离距离=3~6身长(O3=3+3·rOL,
            // hash per-fish per循环) — 30pxS纯数值下限(防零距离)。
            fishO3 = clamp((3.0 + 3.0 * rOL) * bodyL71,
                           30.0 * max(screenScale, 0.05),
                           imgW71 * 0.34);
            fishOrbSide71 = rOS * 2.0 - 1.0;            // 连续侧向(无符号阶跃)
            fishOrbMag71 = lerp(0.785, 1.571, rOM);      // 回转侧偏45°~90°
            fishLead71 = fishOrbSide71 * (0.5 + 0.6 * rOM);  // 前导δ=±28~63°
            influenceR = max(influenceR, 1.9 * fishO3 + 60.0);
        }

        // (兴趣门/饱食衰减已废除 — 纯穿掠-回转场;
        //  夺食3D状态机已随鱼缸双轨删除, 全鱼统一2D穿掠-回转管道)

        if(dist > 1.0 && abs(attract) > 0.001 && dist < influenceR){
            float2 dir = toMouse / dist;  // 指向鼠标的单位向量
            // falloff: 线性衰减(中心=1, 边缘=0), 不平方避免过度衰减
            float falloff = 1.0 - dist / influenceR;

            if(attract > 0.0){
                if(type == 6u){
                    // 鱼吸引=穿掠-回转
                    // 循环(目标恒指鼠标会近距arrive减速+全群同点聚团)。
                    // 无状态镜像前导目标场: toT = (鼠标-pos) + 航向ĥ×O3 —
                    //   接近段: toT≈过鼠标随机3~8身长的前方点 → 快速穿掠
                    //     (转身权重→0, 速度×1.3巡航=穿掠速度);
                    //   越过O3点: toT连续过零翻转到身后 → 慢速回转
                    //     (转身权重→1: 速度×0.5巡航+方向±75°随机侧偏
                    //     =每鱼随机左右绕1/4圈弧转身);
                    //   回转对准后再次快速穿回鼠标, 如此循环(连续场无翻转点
                    //   无状态机; 前导点冻结于冲刺方向=越过点前不折返)。
                    // 航向源h2=头朝向(yawVel持久EMA状态): 高速时头≡速度方向,
                    // 低速时冻结稳定(垂直游动/悬停时速度投影低信噪比不可用;
                    // 用速度投影做航向源会被高刚度seek正反馈放大成原地自旋)。
                    // h2=(-sin,cos)=速度单位向量(yaw=atan2(-vx,vy)恒等
                    // 映射) — 任意来向的鱼 alignH 都能对准穿掠方向。
                    // 全鱼统一2D穿掠-回转(世界系水面xy, 内置鱼群原路径)
                    // 航向屏面化 — 全3D heading(yaw=世界xy + pitch=
                    // extra2.w=z俯仰)经Rx(−Δ)投影到屏面, 与检测垂距同域;
                    // Δ=0时cos(p)因子归一化后恒等(-sin,cos)。
                    // 俯仰源=CS pitchEMA状态机槽(typeColor.z编码, 守卫
                    // 同VS端); 滞后一帧无害
                    float rawH18 = p.typeColor.z;
                    float pw18 = (rawH18 > -6.0 && rawH18 < -2.6)
                               ? clamp(rawH18 + 4.0, -1.55, 1.55) : 0.0;
                    float2 h2P18 = float2(-sin(yawVel) * cos(pw18),
                                          cos(yawVel) * cos(pw18) * fishViewCe
                                          - sin(pw18) * fishViewSe);
                    float h2L18 = length(h2P18);
                    float2 h2 = (h2L18 > 1e-3) ? h2P18 / h2L18
                             : float2(-sin(yawVel), cos(yawVel));
                    // 掠过点=鼠标+前导跟随(ĥ旋转hash侧偏角δ)·O3 —
                    // 目标恒在航向侧前方(冲刺为主体), δ每循环hash(±28~63°)
                    // 使穿掠线方向随机漂移。
                    float hAng71 = atan2(h2.y, h2.x);
                    float phi71 = hAng71 + fishLead71;
                    float2 toT = toMouse + float2(cos(phi71), sin(phi71)) * fishO3;
                    float tL = length(toT);
                    if(tL > 2.0){
                        float2 dT = toT / tL;
                        float alignH = dot(h2, dT);
                        // 对齐门限(-0.15,0.35): 对准即冲刺(orbA→0), 背离即
                        // 回转(orbA→1) — 转身段最短, 快速穿梭为主体
                        float orbA = 1.0 - smoothstep(-0.15, 0.35, alignH);
                        // 回转绕行方向偏置(×转身权重orbA): 鱼沿hash选定侧划弧
                        // 转身; 对准后权重衰减偏置归零=直线冲刺穿回。
                        // 侧向/幅度每循环hash(连续侧向×45°~90°随机幅度)。
                        float biasT = fishOrbSide71 * orbA * fishOrbMag71;
                        float caT = cos(biasT), saT = sin(biasT);
                        // dT=屏面穿掠向 → 世界3D=(u1, u2·ce, −u2·se);
                        // Δ=0时Z≡0且xy恒等直赋
                        float2 dR18 = float2(caT * dT.x - saT * dT.y,
                                             saT * dT.x + caT * dT.y);
                        fishSteerDir2 = float2(dR18.x, dR18.y * fishViewCe);
                        fishSteerDirZ = -dR18.y * fishViewSe;
                        fishSteerW = falloff;
                        fishSteerOrbit = orbA + 2.0;   // +2=吸引语义编码
                    } else {
                        // 恰在回转翻转点(瞬间): 保持航向直行冲出翻转
                        fishSteerDir2 = float2(h2.x, h2.y * fishViewCe);
                        fishSteerDirZ = -h2.y * fishViewSe;
                        fishSteerW = falloff;
                        fishSteerOrbit = 2.5;
                    }
                } else if(type == 5u){
                    // === 鸟吸引环飞: 行为学转向语义(对齐鱼steer) ===
                    // 期望行进向=切向主导+径向修正(远则靠内近则退外=稳定环绕
                    // 轨道), 由鸟块seek混合承载 — 纯直推大力会被鸟巡航速度
                    // 上限钳制中和+seek回拉拔河 = "环飞不明显反应迟钝"根源;
                    // 直推保留30%小份额快速建立环绕初速。
                    float orbitR5 = lerp(influenceR * 0.4, influenceR * 0.08, attract);
                    float orbitSign5 = (frac(seed * 0.137) > 0.5) ? 1.0 : -1.0;
                    float2 tangent5 = float2(-dir.y, dir.x) * orbitSign5;
                    float radialErr5 = clamp((dist - orbitR5) / max(orbitR5, 1.0),
                                             -1.0, 1.0);
                    float2 sd5 = tangent5 + dir * radialErr5 * 0.8;
                    float sdL5 = max(length(sd5), 1e-4);
                    fishSteerDir2 = sd5 / sdL5;
                    fishSteerDirZ = 0.0;          // 鸟3D自主, 环飞不吃纵深
                    fishSteerW = falloff;
                    fishSteerOrbit = 2.0;         // +2=吸引(环绕)语义
                    float radialF5 = sign(dist - orbitR5)
                                   * min(abs(dist - orbitR5), 200.0)
                                   * 50.0 * attract * falloff;
                    float tangentF5 = attract * 8000.0 * falloff * orbitSign5;
                    accel.xy += dir * radialF5 * 0.3
                              + tangent5 * tangentF5 * 0.3;
                } else if(type == 16u){
                    // === 昆虫吸引环绕 (#10887参照鸟架构): 行为学转向语义 ===
                    // 期望行进向=切向主导+径向修正(远靠内近退外=稳定环绕轨道),
                    // 由昆虫块steer混合承载; 直推降30%份额(快速建立环绕初速) —
                    // 满额直推会被巡航上限钳制中和+arrive对齐回拉拔河=反应迟钝。
                    // 轨道半径下限50px(实测E2E): attract满时lerp→16px小圈配巡航
                    // 速度角速度>20rad/s跟踪滞后甩出, 下限保环绕稳定驻留。
                    float orbitR16 = max(lerp(influenceR * 0.4, influenceR * 0.08, attract),
                                         50.0 * max(screenScale, 0.3));
                    float orbitSign16 = (frac(seed * 0.137) > 0.5) ? 1.0 : -1.0;
                    float2 tangent16 = float2(-dir.y, dir.x) * orbitSign16;
                    float radialErr16 = clamp((dist - orbitR16) / max(orbitR16, 1.0), -1.0, 1.0);
                    float2 sd16 = tangent16 + dir * radialErr16 * 0.8;
                    float sdL16 = max(length(sd16), 1e-4);
                    fishSteerDir2 = sd16 / sdL16;
                    fishSteerW = falloff;
                    fishSteerOrbit = 2.0 + min(abs(attract), 1.0);  // 吸引域编码+强度遥测(昆虫块解码)
                    accel.xy += dir * sign(dist - orbitR16)
                              * min(abs(dist - orbitR16), 200.0) * 50.0 * attract * falloff * 0.3
                              + tangent16 * (attract * 8000.0 * falloff * orbitSign16) * 0.3;
                    accel.z += sin(time * 2.0 + seed * 0.1) * attract * 300.0 * falloff * 0.3;
                } else {

                // === 吸引(正值): 绕鼠标附近飞行, 不聚点 (昆虫保持直推) ===
                float orbitR = lerp(influenceR * 0.4, influenceR * 0.08, attract);
                float radialError = dist - orbitR;
                float radialForce = sign(radialError) * min(abs(radialError), 200.0) * 50.0 * attract * falloff;
                float2 tangent = float2(-dir.y, dir.x);
                float orbitSign = (frac(seed * 0.137) > 0.5) ? 1.0 : -1.0;
                float tangentForce = attract * 8000.0 * falloff * orbitSign;
                accel.xy += dir * radialForce + tangent * tangentForce;
                accel.z += sin(time * 2.0 + seed * 0.1) * attract * 300.0 * falloff;
                }
            } else {
                // === 驱散(负值): 远离鼠标 ===
                if(type == 6u){
                    // 鱼驱散(不分群/单鱼):
                    // 鱼=期望行进向背离鼠标(与吸引同构反向), 由鱼块目标偏转
                    // (mixCap 0.88)+期望速度×(1+1.2w)+刚度×(1+9w)承载 —
                    // 行为目标级: 无斥力直推/无速度硬改/无群单之分;
                    // 群的整体让位由锚点鼠标导向块承载(见锚点计算处)。
                    // 全鱼统一2D背离(世界系水面xy)。
                    // dir=屏面背离向 → 世界3D=(u1, u2·ce, −u2·se);
                    // Δ=0时恒等-dir。
                    fishSteerDir2 = float2(-dir.x, -dir.y * fishViewCe);
                    fishSteerDirZ = dir.y * fishViewSe;
                    // C-start全或无激活: 圈65%内w满档1, 圈缘连续归零
                    fishSteerW = smoothstep(0.05, 0.35, falloff);
                    fishSteerOrbit = 0.0;
                } else if(type == 5u){
                    // === 鸟驱散: 行为学转向语义(对齐鱼) ===
                    // 期望行进向=背离鼠标(带爬升分量=真鸟惊飞上扬), 由鸟块
                    // seek混合承载(期望速度1.5×+刚度×7+上限1.6×放宽);
                    // 直推斥力降为25%小份额(快速起逃, 主导权交行为转向 —
                    // 满额直推被巡航上限钳制中和=驱离"反应迟钝"根源)。
                    fishSteerDir2 = -dir;
                    fishSteerDirZ = 0.0;
                    fishSteerW = smoothstep(0.02, 0.18, falloff);   // 宽门: 圈82%内满档(0.30门时70%)
                    fishSteerOrbit = 0.0;
                    accel.xy += dir * (attract * 15000.0 * falloff) * 0.25;
                } else if(type == 16u){
                    // === 昆虫驱散 (#10887参照鸟): 背离向steer主导 + 直推25% ===
                    // 满额直推被巡航上限钳制中和=反应迟钝根源; steer主导权交
                    // 昆虫块行为混合(满舵+刚度增强+上限放宽)。宽门=圈82%内满档。
                    fishSteerDir2 = -dir;
                    fishSteerW = smoothstep(0.02, 0.18, falloff);
                    fishSteerOrbit = 0.0;
                    accel.xy += dir * (attract * 15000.0 * falloff) * 0.25;
                } else {
                    float repelForce = attract * 15000.0 * falloff;
                    accel.xy += dir * repelForce;
                }
            }
        }

        // === 散开冲量 (鼠标点击) ===
        // 点击驱散速度加倍 — 力度×2 (12000→24000, 6000→12000)
        if(scatter > 0.01){
            // toMouse=世界系水面xy检测(全鱼统一)
            float2 toM = toMouse;
            float dist2 = dist;
            float falloff2 = (dist2 > 1.0) ? 1.0 / (1.0 + dist2 * dist2 * 0.000002) : 1.0;
            float2 dir2 = (dist2 > 1.0) ? toM / dist2 : float2(cos(seed*6.28), sin(seed*6.28));
            if(type == 6u){
                // 点击在图片范围外→不触发逃离事件(#9303): uMouse/世界
                // 坐标在活动域矩形(uBounds≈图片幅面)外=非图片内点击,
                // 鱼不响应(图外UI点击/窗口边缘误触不算刺激)。
                bool mInImg6 = (uMouse.x >= uBoundsMin.x
                                && uMouse.x <= uBoundsMax.x
                                && uMouse.y >= uBoundsMin.y
                                && uMouse.y <= uBoundsMax.y);
                if(mInImg6){
                // 点击散开同转语义 — 记录各自背离方向(群体径向
                // 炸开), 由鱼块旋转行进向。
                // 禁冲量直推(硬改速度+冲出水面mask);
                // 炸群爆发由行为强化承载(fishSteerW=0.9·falloff2 → 期望速度
                // ×1.7+转向刚度×1.9, 见maxSpdF行为强化块)。
                // dir2=屏面径向 → 世界3D=(u1, u2·ce, −u2·se), Δ=0恒等
                fishSteerDir2 = float2(-dir2.x, -dir2.y * fishViewCe);
                fishSteerDirZ = dir2.y * fishViewSe;
                // 点击驱离半径=20生物格(#2040): 圈内线性衰减, 圈外零
                float gszCk6 = max(bioGridStep().x, bioGridStep().y);
                float Rck6 = 20.0 * gszCk6;
                float falloff2F = (dist2 > 1.0 && dist2 < Rck6)
                                ? clamp(1.0 - dist2 / Rck6, 0.0, 1.0) : 0.0;
                // 点击散开同款C-start全或无激活
                float impS6 = smoothstep(0.10, 0.45, 0.9 * falloff2F);
                fishSteerW = max(fishSteerW, impS6);
                fishSteerOrbit = 0.0;
                // 点击逃离不写extra2.x(时间窗概念已废弃, #9303指示):
                // 逃离语义由事件航点区段编码承载(extra3.x<-262144.5,
                // f2各决策点写入) — 信号消失后航点粘滞, 到达才恢复
                // 夺食/锚点拉拽(自然回游)。威胁逃离10s冷却(f4写
                // extra2.x)保持不变。
                }
            } else if(type == 16u){
                // 昆虫点击炸开(#10887参照鱼/鸟语义): 径向背离steer群体炸开,
                // 直推降30%保留爆发初速 — steer主导由昆虫块行为混合承载。
                fishSteerDir2 = -dir2;
                fishSteerW = max(fishSteerW, smoothstep(0.10, 0.45, 0.9 * falloff2));
                fishSteerOrbit = 0.0;
                accel.xy -= dir2 * scatter * 24000.0 * falloff2 * 0.3;
                float zScatter16 = frac(seed * 0.731) * 2.0 - 1.0;
                accel.z += zScatter16 * scatter * 12000.0 * falloff2 * 0.3;
            } else {
                accel.xy -= dir2 * scatter * 24000.0 * falloff2;
                float zScatter = frac(seed * 0.731) * 2.0 - 1.0;
                accel.z += zScatter * scatter * 12000.0 * falloff2;
            }
        }
        } // end if(!waterMouseIgnore) — 水面鱼忽略水面外鼠标
    }
