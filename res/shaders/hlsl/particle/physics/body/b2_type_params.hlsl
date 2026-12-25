// ============================================================================
// [cs_physics·body/b2_type_params.hlsl] 类型物理参数加载(alias重映射/重力/风感/质量/阻力/纸片变体/雪雹家族坠速) — 含报纸折态气动块(#2549原生内联)
// (DX11译自 glsl/particle/physics/body/b2_type_params.glsl)
// 管线位置: main()体
// ============================================================================

    float dt=uFrameParams.x;
    float time=uWindParams.z;
    uint type=uint(p.typeColor.x);
    // 动态类型: 行为域重映射(查表) — 动态注册类型(register_type
    // behavior=X)的全部 type==Xu 物理分支(巡游/鼠标吸引/主鱼块/群游/oob回收)
    // 自动生效; 洄游shapeParam==9与群游邻居过滤见 aliasP 旁路。
    // uTypePhysics/UBO压缩表按重映射后行为域索引(≤16, 零扩容)与CPU端
    // per-type数组写槽对齐(uploadEmitterData tiEff=registry behavior查表)。
    const bool aliasP = (uBehaviorAliasAt(min(type, 63u)) != type);
    if (aliasP) type = uBehaviorAliasAt(min(type, 63u));
    float seed=p.angVel.y;
    float shapeParam=p.angVel.z;
    float3 pos=p.posSize.xyz; float3 vel=p.velLife.xyz;
    float3 posPreSwim = pos;
    float3 velStep = vel;
    float life=p.velLife.w, initLife=p.rotation.z, size=p.posSize.w;
    float roll=p.rotation.x, pitch=p.rotation.y;
    float rollVel=p.rotation.w, pitchVel=p.angVel.x, yawVel=p.angVel.w;

    // 独立水花/水波: 贴在发射高度, 禁止每帧钉死到 groundY(否则永远沉底全屏闪)
    if(type==14u || type==15u){
        vel.y = 0.0;
        pitchVel = 0.0; rollVel = 0.0;
    }

    // === 类型物理参数 ===
    float4 tp = uTypePhysics[min(type, 16u)];
    float gravity = tp.x;       // CPU端已×世界尺度k (#2720: 980×k px/s², 图片渲染高=100m)
    // #2720 世界尺度: k=图片渲染高/1000(旧980px/s²=图片高1000px标定)。
    // 重力×k + 二次阻力÷k → 终端坠速∝k(轨迹形状相似) — 下落穿越图片的时间
    // 与渲染尺寸无关。k经uWorldScale直传(CPU实时imgRect单源, 不受RT量化滞回
    // 影响; ≤0=未推→uImgContent/屏幕回退)。滑条坠速(fallTargetPx)同×k;
    // 天气绝对通道(fallAbs, CPU已按图片高换算px/s)不缩放。
    float worldK = (uWorldScale.x > 0.0) ? uWorldScale.x
                  : (uImgContent.w > 1.0) ? (uImgContent.w / 1000.0)
                  : (max(uCollision.w, uCollision2.x) / 1000.0);
    float typeBounce = tp.y;    // 类型反弹系数 (冰雹等); 烟花复用=曳尾密度
    float windFactor = tp.z;
    // 风感度 per-emitter — uTypePhysics.z是per-type表(同type多slot时
    // overrideWind后写覆盖先写→风感度互串)。有归属时读emitters[emId].extraParams.y
    // (CPU uploadEmitterData已写入该emitter override后的tp.windFactor)。
    // 粒子面板没有全局参数, 所有粒子只使用自己的发射器参数
    {
        int emIdWf = int(p.extra.y);
        if(emIdWf >= 0 && emIdWf < uEmitterWindCount){
            windFactor = emitters[emIdWf].extraParams.y;
        }
    }
    float turbFactor = tp.w;
    // #2439 轻飘物家族v9肥皂泡 — 压缩表封顶16=昆虫槽(gravity0/风0.35/湍2.0),
    // 须显式覆写: 标准重力980(面板质量uTypeMass[2]=默认0.03极轻缓降, 用户可调
    // 负升/正降); 高风感/湍流随风飘摆。有emitter归属时面板override(上方块)优先
    // (#2503: 精确域texIdx∈[30.5,31.5)=v9 — v10(texIdx32)破裂碎片不走泡泡物理)
    if(type==2u && p.typeColor.y >= 30.5 && p.typeColor.y < 31.5){
        gravity = 980.0 * worldK;
        int emIdV9 = int(p.extra.y);
        if(emIdV9 < 0 || emIdV9 >= uEmitterWindCount) windFactor = 1.0;
        turbFactor = 2.5;
    }
    // 烟花: UI「大小」→爆星寿命系数 (turb 槽复用); 禁用统一物理
    float fwStarLifeScale = 1.0;
    if(type==13u){
        fwStarLifeScale = clamp(tp.w, 0.0, 3.0);
        gravity = 0.0; windFactor = 0.0; turbFactor = 0.0;
    }
    // 闪电段/领袖: 无重力, 纯 CS 路径延伸
    if(type==9u){
        gravity = 0.0;
        windFactor = 0.0;
        turbFactor = 0.0;
    }
    // 火焰: 禁风场平移 (歪斜=VS×风感度; 分离=发射域)
    // 根部固定位置和方向 — 火焰是"喷口锚定的连续焰体", 任何风力/湍流/
    // 声浪/微风都不得移动火焰粒子; 视觉歪斜全部由VS顶点变形承担
    if(type==10u){
        windFactor = 0.0;
        turbFactor = 0.0;   // 湍流漂移力归零(残余会导致缓慢漂移)
    }
    // 昆虫: 漂浮飞行 (mass=0 → 无重力, 自由飞舞)
    if(type==16u){
        gravity = 0.0;
    }
    // 飞鸟: 漂浮飞行 (mass=0 → 无重力; 目标驱动+鸟群编队在下方专用块)
    if(type==5u){
        gravity = 0.0;
    }
    // 鱼群: 水中巡游 — 无重力(漂浮), 风感度/湍流一并清零(水下鱼不受
    // 风场/微风/声浪, 面板风也不推动鱼漂移; 火焰t10同款处理), 专用游动块(飞鸟同构)接管运动
    if(type==6u){
        gravity = 0.0;
        windFactor = 0.0;
        turbFactor = 0.0;
    }
    // drag 从 mass 推导

    // === 每粒子随机参数 ===
    float seedA = frac(sin(seed * 0.013) * 43758.5453);
    float seedB = frac(sin(seed * 0.0291) * 16384.0 + 0.5);
    float seedC = frac(sin(seed * 0.0737) * 8192.0 + 0.3);
    float3 noiseOffset = float3(seedA*500.0, seedB*500.0, seedC*500.0);

    // === 统一物理模型: gravity=9.8×100×k(图片渲染高=100m), mass决定一切 ===
    // mass > 0 → 下落 (重物)
    // mass < 0 → 上升浮力 (火焰/蒸汽/烟雾)
    // mass ≈ 0 → 漂浮 (蒲公英/萤火虫)
    // 空气阻力 drag = AIR_CONST / max(|mass|, 0.3) / k → 轻=阻力大(慢), 重=阻力小(快)
    // 终端速度 v_t = k × sqrt(980 × max(|mass|,0.3) / 0.06) ∝ 图片渲染高(#2720)
    uint tIdx = min(type, 16u);
    if(type==17u) tIdx = 17u;   // #2434 泡泡: uTypeMass扁平[20]槽17合法(CPU default mass -0.25可读)
    float baseMass = uTypeMass[tIdx/4u][tIdx%4u];
    // #2432 导入模型域(18): 标准重力+per-emitter质量(面板"质量"滑条 —
    // CPU uploadEmitterData windEnv.w=massOverride; >0下落 <0上升 0漂浮,
    // 与内置类型质量语义完全一致; 无归属回退默认1.0)
    if(type==18u){
        gravity = 980.0 * worldK;
        turbFactor = 1.0;
        int emId18 = int(p.extra.y);
        if(emId18 >= 0 && emId18 < uEmitterWindCount)
            baseMass = emitters[emId18].windEnv.w;
        else
            baseMass = 1.0;
    }
    // 流光(type4)变体分化 — 质量/重力/阻力 per-variant:
    //   v5萤火虫: mass0漂浮; v6熔滴/v8流星: 正重力下坠; 其余: 流光默认浮力上升
    // 流星(sv8)质量3.0 — 致密陨石必须正质量下坠, 绝不允许负质量上升!
    uint svSp4 = (type==4u) ? uint(clamp(p.typeColor.y - 42.0, 0.0, 9.0)) : 0u;
    if(type==4u){
        if(svSp4 == 5u)       baseMass = 0.0;   // 萤火虫: 漂浮
        else if(svSp4 == 6u)  baseMass = 2.0;   // 熔滴: 重质下坠
        else if(svSp4 == 8u)  baseMass = 3.0;   // 流星: 致密陨石 正质量下坠
    }
    // 光影(sv0)/彩虹(sv9)+发射位置=固定位置 → 钉住的点光/彩虹衬景粒
    // (#11605风主令/#12378风主令): 效果是光照/背景FS弧, 固定位置时必须
    // 固定不动 — 重力/微风/声浪/湍流/像素碰撞一律不得移动它,
    // 只保留视图缩放平移与发射器位移(b4尾部)。判据: 属主发射器确为流光
    // (typeParams.x=CPU写的emitter类型)且模式=固定位置(CPU对Spark把
    // emitPositionMode转发到emitShift.w, VS同源); 排除昆虫星尘(借slot42但归属他发射器)
    bool sparkPin4 = false;
    if(type==4u && (svSp4 == 0u || svSp4 == 9u)){
        int emIdP4 = int(p.extra.y);
        if(emIdP4 >= 0 && emIdP4 < uEmitterWindCount
           && abs(emitters[emIdP4].typeParams.x - 4.0) < 0.5
           && abs(emitters[emIdP4].emitShift.w - 4.0) < 0.5)
            sparkPin4 = true;
    }
    // #2475 蒲公英家族(type2)不按变体强制质量分化 — 完全信任CPU uTypeMass
    // (与t8雪雹同模式; 面板质量滑条per-slot传递, 全家族统一默认0.03极轻缓降
    //  (#2475风主令, getDefaultMass单一来源; 变体不再分化质量), 用户可调:
    //  负质量上升/正质量下落/0漂浮 + 空气阻力drag=0.03/max(|mass|,0.3))
    // 真实流星(sv8): 弹道物理 —
    //  - 重力×0.16: 高速划落时重力弯曲可忽略, 轨迹近似直线 (真实流星以
    //    11~72km/s进入大气层, 视觉上是一条直线火线而非抛物线)
    //  - 风感度0: 平流层流星不受任何风场/湍流影响
    if(type==4u && svSp4==8u){
        gravity *= 0.16;
        windFactor = 0.0;
    }
    // 流光速度系数 vfxF(面板0~5, 默认1, <0.1=静止) — per-emitter
    // (emitParams.w; 与昆虫/鸟/鱼同槽), 无归属(越界)回退原生1.0。
    // b4积分/C1旋转按此缩放: 0=完全静止(位置+姿态冻结, 视图跟随/平移不受影响)
    float sparkSpdMul = 1.0;
    if(type==4u){
        int emIdS4 = int(p.extra.y);
        float fS4 = 1.0;
        if(emIdS4 >= 0 && emIdS4 < uEmitterWindCount)
            fS4 = emitters[emIdS4].emitParams.w;
        fS4 = clamp(fS4, 0.0, 5.0);
        sparkSpdMul = (fS4 < 0.1) ? 0.0 : fS4;
    }
    // t8不按hv强制质量分化 — 完全信任CPU uTypeMass
    // (面板质量滑条per-slot传递: flake默认0.1/变体切换冰雹3/陨石10, 用户可调;
    //  "下落速度和质量相关"→用户改质量滑条→坠速即时变, GPU不再覆盖用户值)
    float absMass = abs(baseMass);
    float massInv;
    if (absMass < 0.01) {
        // 质量为0: 无重力, 高风感度, 自由漂浮
        massInv = 5.0;
        gravity = 0.0;
    } else {
        massInv = (1.0 / absMass) * (0.7 + seedB * 0.6);
        // 负质量 = 浮力上升 (重力反向)
        if (baseMass < 0.0) gravity = -gravity;
    }
    // #2426 (#11422): 速度系数0(#2416点光默认静止)只应表达"无漂移初速"
    // — 质量力(负质量浮力上升/正质量下坠)恒生效, 否则负质量点光被
    // b4积分×0永久钉死出生点 = "负质量上升失效"; 静止漂浮观感由质量0
    // (gravity=0)表达。有质量的"静止"点光=受重力/浮力的光点。
    if (type==4u && sparkSpdMul < 0.05f && absMass >= 0.01) sparkSpdMul = 1.0;
    // === #2412 3D浮力物体(register_type{density})真实刚体物理 ===
    // 静态mesh域(id≥17)参数表clamp到16=昆虫(零重力/massInv5/极低阻力)
    // = 钉住展台语义; 声明密度的物体是待落水刚体 — 恢复标准重力与
    // 标准惯性(质量语义由密度×体积承载), 水中行为由c2块体浮力块接管。
    if(type >= 17u && uTypeDensityAt(min(uint(p.typeColor.x), 63u)) > 0.0){
        // #2432风主令: 导入域(18)空中重力按用户质量滑条(域18块已设baseMass,
        // 负质量已在上方反向; 强制980会吃掉"负质量上升") — 仅标准化惯性/湍流
        if(type != 18u) gravity = 980.0 * worldK;
        massInv = 1.0;
        turbFactor = 0.5;
    }
    // mass=0.1→massInv≈10会把
    // 通用气动公式(湍流飘移driftMag/升力liftMag/翻滚扭矩)全部×10放大 —
    // driftMag≈gravity×1.2×turb×10≈13000px/s² > 重力13倍 → 雪花被湍流抛着走落不下来。
    // 雪花"轻"已由坠速块(termV)+drag(0.1)+风力直加(不经massInv)表达; 气动响应
    // 封顶=落叶级(massInv≈1.0), 冰雹3/陨石10的massInv 0.33/0.1不受影响
    if(type==8u && massInv > 1.0) massInv = 1.0;
    // #2475风主令: 轻飘物(type2)气动响应封顶=落叶级(同t8先例) —
    // 质量0.03原生massInv≈33, b4翻滚升力/b3漂移全×33放大55倍于落叶
    // (mass1.6→massInv≈0.6): 湍流0微风0声浪关仍疯狂抖动闪烁。
    // 封顶后气动层次=落叶; 轻感由低终端速度(drag大)+高漂移系数
    // (turbFactor3.0)+风感(windFactor1.0)表达, 升降仍由质量符号管
    if(type==2u && massInv > 1.0) massInv = 1.0;

    // (#2919)电场(流光sv7): 环境风力**不经massInv**直加(见下注释), 实测天气云风36
    // 把电场粒子以≈-380px/s吹离固定发射点→越界回收→粒子反复重生(电离效果整体
    // 飞出画面, 且异性对/同号对永远够不到彼此)。电场运动只由静电力
    // (physics/species/field.hlsl post域)驱动: 风感度/湍流归零, 重力仍按质量表达
    // (质量0本已重力0), 气动响应封顶1。
    if(type==4u && svSp4 == 7u){
        windFactor = 0.0;
        turbFactor = 0.0;
        if(massInv > 1.0) massInv = 1.0;
        // 速度系数=0会让b4完全冻结积分(b4: vel+=a*dt*sparkSpdMul, pos+=v*dt*sparkSpdMul)
        // → 静电力漂移失效(实测双电场相距540px纹丝不动)。电场至少按1积分, >1放大电动运动。
        if(sparkSpdMul < 1.0) sparkSpdMul = 1.0;
    }
    // === 纸片per-variant飘落参数(读一次, 质量/阻力/滑翔/摆动/扭矩块共用) ===
    // 默认 fallA=(1,1,0,0) fallB=(0,0,1,1) = 硬编码观感
    float4 paperFA = float4(1.0, 1.0, 0.0, 0.0);   // flutterMul, tumbleMul, yawSpin, swayAmp
    float4 paperFB = float4(0.0, 0.0, 1.0, 1.0);   // swayHz, glide, dragMul, massMul
    float4 paperUser = float4(0.0, 0.0, 0.0, 0.0); // user通道(lua注入代码消费)
    if(type==3u){
        uint pv3 = uint(clamp(p.typeColor.y - float(uTexBaseAt(3)), 0.0, 15.0));
        // #2483 破裂橡胶碎片(extra3.x=3, b2b_pop直生不经cs_emit): 纸发射器
        // 可能不存在 → varParams槽未初始化(全0会致massInv/0.05=×20乱舞),
        // 跳过SSBO读用硬编码默认气动(pv3保持声明=注入标记作用域契约)
        if(abs(p.extra3.x - 3.0) < 0.25){
            massInv /= max(paperFB.w, 0.05);
        } else {
            paperFA   = varParams[3*1024 + pv3*4 + 1];
            paperFB   = varParams[3*1024 + pv3*4 + 2];
            paperUser = varParams[3*1024 + pv3*4 + 3];
            if(pv3==8u){
                // 长带的分布质量和气动阻尼削弱高速端翻，阵风仍可带动翻滚。
                paperFA.y *= lerp(1.55, 2.35, seedC);
                paperFA.w *= lerp(0.50, 0.78, seedB);
                paperFB.x *= lerp(0.95, 1.55, seedA);
            }
            // massMul: 质量感知缩放 — 轻(小)纸片高气动响应/乱舞, 重(大)报纸沉稳
            massInv /= max(paperFB.w, 0.05);
        }
        // ===== #1822→#2549 原生内联: 报纸(pv3==0) 折态气动+姿态收敛 — CS每帧GPU执行 =====
        // (原papers.lua注入代码迁入; 作用域: pv3/paperFA,paperFB/windFactor/turbFactor/
        //  massInv/gravity/dt/time/seed/pos/pitch,roll,pitchVel,yawVel/seedA,seedB,seedC/
        //  p/emitters/uEmitterWindCount + perlin3D(common/noise.hlsl))
        // ★v10双向闭环(风主#8501气动↔折叠):
        //   ①气动→折叠(VS): 阵风脉冲+面板风→折起; 动压乘法加深折痕(不锁死展开)
        //   ②折叠→气动(CS): foldC直接缩放 — 折态: 翻滚停/低阻疾坠/滑翔关;
        //     展开: 气动全量恢复乱舞缓降。foldC=与VS同源重算(同pow8/6/7同smoothstep)
        // ★折态姿态收敛(#8501): foldC驱动翻滚扭矩/角速度强衰减+pitch朝个体对齐角
        //   收敛+roll回正 = 折叠前后姿态剧变(挺括定向滑落), 展开恢复自然乱舞;
        //   目标角带seed偏移±0.28rad → 挺括但不整齐划一(非#8498全锁)。
        //   写回链: 钩子改pitch/roll/pitchVel局部量→L3366积分块→L4390写
        //   p.rotation/p.angVel
        if(pv3==0u){
            // ── foldC: 与VS折叠驱动v12完全同源(pulse三频max+基线+面板风; 无坠速项;
            //    rndF频率个体系数与VS同公式同seed → 折叠与姿态收敛严格同步) ──
            float phC = frac(seed * 0.013) * 6.2832;
            float fqC = 0.78 + 0.50 * frac(sin(seed * 0.0617) * 43758.5453);
            // v13同步VS: pow8/6/7窄峰+门槛(0.35,0.80)+基线0.12+风0.55 — foldC只在
            // 真脉冲峰激活(占比~30%), 姿态收敛/气动切换与折叠严格同相
            float q1C = pow(max(0.0, sin(time * 0.45 * fqC + phC)), 8.0);
            float q2C = pow(max(0.0, sin(time * 0.23 * fqC + phC * 2.1)), 6.0) * 0.85;
            float q3C = pow(max(0.0, sin(time * 0.71 * fqC + phC * 3.3)), 7.0) * 0.7;
            // 风强度归一(粒子面板风废除 → 全局风等效向量; 与VS同源)
            float wStrC = clamp(length(uGlobalWind.xy) / 14.0, 0.0, 1.0);
            float driveC = clamp(max(q1C, max(q2C, q3C)) + 0.12 + 0.55 * wStrC, 0.0, 1.0);
            float foldC = smoothstep(0.35, 0.80, driveC);
            // ── v12个体随机化(风主#8502): 每片永续的翻滚/自旋/阻力个体系数
            // (seed派生, 与折态无关) — 群体翻滚幅度/快慢/沉浮节奏各异
            float rndT = frac(sin(seed * 0.0521) * 43758.5453);
            float rndD = frac(sin(seed * 0.0291) * 16384.0 + 0.5);
            paperFA.y *= 0.55 + 1.00 * rndT;        // 翻滚扭矩个体0.55~1.55
            paperFA.z *= 0.50 + 1.20 * rndD;        // yaw自旋个体0.50~1.70
            paperFB.z *= 0.85 + 0.30 * rndT;        // 阻力个体0.85~1.15(沉浮快慢差异)
            // ── ②折叠→气动: foldC直接驱动(折态果→气动变, 展开即恢复;
            //    v12折态保留翻滚余量) ──
            paperFA.y *= lerp(1.0, 0.35, foldC);     // 折态→翻滚骤减但保留35%(半折纸风中仍晃翻)
            paperFA.x *= lerp(1.0, 0.55, foldC);     // flutterMul: 折态→颤振减弱
            paperFB.z *= lerp(1.0, 0.50, foldC);     // dragMul: 折态→阻力降→疾坠
            paperFB.y *= lerp(1.0, 0.0, foldC);      // glide: 折态滑翔关闭(纯落体), 展开缓降
            // ── v12湍流响应(风主#8502): 湍流感×1.8 + 补齐湍流翻滚扭矩
            //    (perlin噪声×turbFactor, 个体系数0.4~1.6×seed;
            //    折态×(1-0.7foldC)气动稳)。风感×2.2已删(#2902风主令:
            //    风感度统一线性0~2, wf=1=基准观感, 变体特化破坏线性) ──
            turbFactor *= 1.8;
            // #2475: 纸片翻滚接入用户全局湍流 — turbUI/0.2默认基准归一(默认观感
            // 不变, 0=真零翻滚, 滑条0~2线性×0~10); 与b3同源: per-emitter
            // windEnv.z, 无归属回退uWindBase.w
            float paperTurbUI = uWindBase.w;
            {
                int emIdPt = int(p.extra.y);
                if(emIdPt >= 0 && emIdPt < uEmitterWindCount)
                    paperTurbUI = emitters[emIdPt].windEnv.z;
            }
            float turbPk = turbFactor * clamp(paperTurbUI / 0.2, 0.0, 10.0) * 20.0;
            float turbGate = 1.0 - 0.7 * foldC;
            // #2551 报纸物理现实: 湍流翻滚/自旋乱舞随 tumbleMul 归零同步
            // 停止(报纸默认tumble=0 → 空中不旋转); 浮态(已落水)豁免 —
            // 水面姿态由c2展平块全权管理
            float turbTumbleK = min(1.0, paperFA.y * 2.0);
            if(p.extra2.x < 0.5 && turbTumbleK > 0.001){
                pitchVel += perlin3D(float3(seed * 0.1, time * 0.8, pos.y * 0.008))
                          * turbPk * (0.4 + 1.2 * rndT) * dt * turbGate * turbTumbleK;
                yawVel   += perlin3D(float3(seed * 0.05, time * 0.5, seed * 0.3))
                          * turbPk * 0.45 * dt * turbGate * turbTumbleK;
            }
            // ── 折态姿态收敛(v12调柔保留翻滚余量): 目标角=对齐角+大范围个体偏移
            // (pitch±46°/roll±26°)+折痕气动钟摆微摆 — 折叠前后姿态剧变且折态彼此
            // 不同, 收敛率放慢(pitch 1.2/roll 1.6)留自然残摆
            // #2551 报纸物理现实: 展开态(foldC≈0)收敛到"水平飘降"姿态 — 平贴角
            // 与c2浮态展平flatA同式(π/2-|视角角|, 视角一致的水平=俯视全幅/
            // 平视侧影), 带个体偏移±0.25+微摆; 大张报纸水平摇摆缓降不旋转。
            // 浮态豁免(落水后c2展平全权接管, 双收敛目标拉锯=水面抖动)
            if(p.extra2.x < 0.5){
                paperFA.z *= lerp(1.0, 0.45, foldC);   // yawSpin: 折态自旋减半保留
                pitchVel *= lerp(1.0, 0.88, foldC);
                // per-emitter视角角(与c2海洋块/vs同源链): mesh家族俯视π/2~仰视-π/2
                float tVw = uViewAngle;
                int emIdVw = int(p.extra.y);
                if(emIdVw >= 0 && emIdVw < uEmitterWindCount)
                    tVw = emitters[emIdVw].viewParams.x;
                tVw = clamp(tVw, 0.0, 1.0);
                float angVw = (tVw < 0.5) ? lerp(1.5708, 0.0, tVw * 2.0)
                                           : lerp(0.0, -1.5708, (tVw - 0.5) * 2.0);
                float flatW = 1.5707963 - abs(angVw);
                float tpFlat = ((pitch >= 0.0) ? flatW : -flatW)
                             + (seedA - 0.5) * 0.5
                             + sin(time * 1.3 + seedC * 6.2832) * 0.10;
                float tpC = floor(pitch / 3.14159 + 0.5) * 3.14159
                          + (seedA - 0.5) * 1.6
                          + sin(time * 1.3 + seedC * 6.2832) * 0.10;
                tpC = lerp(tpFlat, tpC, foldC);
                pitch += (tpC - pitch) * min(0.5, lerp(0.9, 1.2, foldC) * dt);
                float trC = (seedB - 0.5) * 0.9
                          + sin(time * 1.1 + seedA * 6.2832) * 0.08;
                roll += (trC - roll) * min(0.5, 1.6 * foldC * dt);   // roll仅折态收敛
            }
        }
    }
    // 空气阻力系数: 从质量推导
    // 质量为0的粒子(萤火虫/蒲公英): 极低阻力, 保持灵动飞舞
    float drag;
    if (absMass < 0.01) {
        drag = 0.005;  // 萤火虫/蒲公英: 极低阻力→高速漂移→灵动飞舞
    } else {
        drag = (0.03 / max(absMass, 0.3)) / worldK; // #2720: ÷k → 终端坠速∝k(与重力×k配对)
        // 熔滴(6) — 液滴致密, 略高阻力防秒速坠落
        // 流星(8) — 陨石烧蚀减速极缓 (0.0004: 1200px/s时减速≈576px/s²,
        //        约半个重力加速度 → 全程高速划落, 末期由烧蚀块接管)
        if(type==4u && svSp4==6u)      drag = 0.015 / worldK;
        else if(type==4u && svSp4==8u) drag = 0.0004 / worldK;
    }
    // #12355 静态mesh域(17泡泡/18器物/导入模型/碎片): 刚体弹道坠落 —
    // 质量推导drag(0.03/mass→终端≈180px/s)是叶片观感, 对实体器物=飘落
    // 违背重力物理(风主实测"质量>0下落速度太慢")。×0.05 → 终端≈800px/s
    // (mass=1), 高质量更快; 2000px/s全局上限兜底。
    if(type == 17u || type == 18u) drag *= 0.05;
    // 冰雹/雨: turb 槽位已被 CPU 写成目标下落速度(px/s), 先取出再随机化真实湍流
    // 雪flake(hv0-3)不走冰雹fallTarget强对齐(强力对齐+压横向漂移
    // 会让雪花像石头直线砸落)。
    // flake走专属飘落: 雪速=滑条×0.035+正弦摇摆+翻滚气动
    //   (默认滑条1600→56px/s, 落入真实雪25~60px/s飘逸区间;
    //    288px/s仍是"急雪砸落", 56px/s才是轻雪飘舞)
    // vfxE坠速倍率(emitShift.w, CPU恒1.0)对flake/hv4-9全家族生效。
    float fallTargetPx = 0.0;
    uint hvPhys = (type==8u) ? uint(clamp(p.typeColor.y - 82.0, 0.0, 9.0)) : 0u;
    bool boltMeshFamP = (type==8u && hvPhys >= 4u);   // 冰雹(hv4/5)+陨石(hv6-9)保留坠落物理
    // #2491 破裂飞溅子粒子(b2b_pop直生, extra3.y=1.1): 免宿主家族物理 —
    // 水滴(现type4星尘小点): 免流光sv0浮力(负质量上升), 强制标准重力弹道;
    // 旧type8水滴曾免雪雹家族坠速强对齐(≈2660px/s 0.3s钉出画面=看不见)
    bool popDropP = ((type==8u || type==4u) && abs(p.extra3.y - 1.1) < 0.25);
    // 特写静态展台 — viewParams.w=closeupStatic(特写API专用, 生产恒0):
    // 坠落对齐/重力全关, 岩体原地展示形态+双层辉光融合本体,
    // 流光拖尾以零速门放行(火花迸溅绕体)
    int emIdSt = int(p.extra.y);
    bool boltStatic = (type==8u && hvPhys>=4u && emIdSt>=0 && emIdSt<uEmitterWindCount
                       && emitters[emIdSt].viewParams.w > 0.5);
    // #10251: 天气雪雹真实坠速 — CPU按"图片高=近场10米"把m/s换算成本屏px/s,
    // 经emitShift.w直传(b2/cs_emit单源双读, 出生=终端); <0.5=未设→滑条famK路径
    float fallAbs = 0.0;
    if(type==7u || (type==8u && hvPhys <= 5u)){
        int emIdEf = int(p.extra.y);
        if(emIdEf >= 0 && emIdEf < uEmitterWindCount)
            fallAbs = emitters[emIdEf].emitShift.w;
        if(fallAbs < 0.5) fallAbs = 0.0;
    }
    if(type==7u || type==8u){
        // famK家族
        // 坠速表(与cs_emit初速严格同表同值, 单源双写): flake0.07(112@1600)/冰雹1.2
        // /陨铁1.75/熔岩1.30/星尘0.95/焰星2.05/雨1.0。
        // 出生vel=终端坠速恒速落地, approach仅回弹风扰(起点=终点, 分级approach=坠感保留)
        float famK = (type==7u) ? 1.0
                   : (hvPhys<=3u) ? 0.07 : (hvPhys<=5u) ? 1.2
                   : (hvPhys==6u) ? 1.75 : (hvPhys==7u) ? 1.30 : (hvPhys==8u) ? 0.95 : 2.05;
        // 滑条/特写API速度=0 → 悬停(fallTargetPx=0, 下行重力清零配合);
        // 绝对通道(天气真实坠速px/s)优先, 滑条域clamp(80,3000)后×k(#2720世界尺度)
        fallTargetPx = (fallAbs > 0.5) ? fallAbs
                     : (turbFactor > 0.5)
                     ? clamp(turbFactor, 80.0, 3000.0) * famK * worldK : 0.0;
        // 湍流响应(陨石0.60/冰雹0.45/雨0.06) + flake 1.1轻灵摇摆
        turbFactor = (type==8u) ? ((hvPhys>=6u) ? 0.60 : (hvPhys<=3u) ? 1.1 : 0.45) : 0.06;
    }
    // #2491 破裂飞溅豁免: fallTargetPx=0 → b4坠速强对齐/b3坠速漂移/dragK覆写
    // 全部跳过(均门控fallTargetPx>0.5); 水滴(type4)免流光负质量浮力=重力恒+980
    if(popDropP){ fallTargetPx = 0.0; gravity = 980.0 * worldK; }
    // glide(纸片滑翔): 重力按滑翔系数衰减 — 信纸大面滑翔缓降,
    // 报纸/纸屑 glide=0 观感不变; drag/massMul独立控制终端速度层次
    if(type==3u && paperFB.y > 0.001)
        gravity *= clamp(1.0 - 0.85 * paperFB.y, 0.15, 1.0);
    gravity *= (0.8 + seedA * 0.4);
    if(boltStatic) gravity = 0.0;   // 特写静态展台: 零重力 (mesh陨石原地展示)
    // flake(hv0-3)垂直运动由坠速块全权接管: 重力/阻力清零
    // (通用重力+二次阻力会与坠速approach对抗, 把坠速钉死在sqrt(g/dragK)地板),
    // flake垂直速度=termV精确可达(默认mass0.1≈450px/s; 质量滑条单调加速)。
    // drag必须=0(非小值!): 二次阻力dragK×v²在450px/s下显著上向减速;
    // flake的vel.xz由摆动块一阶趋近全权接管。
    // 匀速语义下重力/阻力必须清零(初速=终端坠速, 重力在则恒速段被加速破坏);
    // 风扰由approach回弹。fallTargetPx=0(特写/滑条0)=悬停也清零
    // (否则自由落体破坏悬停)。#2491破裂水滴(popDropP)除外 — 保留980重力+
    // 默认阻力=喷溅后自然坠落弧线(终端≈sqrt(980/0.1)≈100px/s缓降)
    if(type==8u && !popDropP && (hvPhys<=3u || fallTargetPx < 0.5)){
        gravity = 0.0;
        drag = 0.0;
    }
    // 风感度=用户全权线性控制(0~2, #2902风主令: 0=完全不受风) —
    // GPU不保底压制滑条低段(旧hv6-9保底0.45/hv4-5保底0.30会令wf=0仍受风, 已删)
    if(type!=7u && type!=8u && type!=9u)
        turbFactor *= (0.6 + seedC * 0.8);

    // ===== Lua 注入钩子 — 静态mesh域(behavior=17)物理扩展入口 =====
    // 本体只放标记行: shader.set_inject("cs_mesh_physics", code) 注册的
    // HLSL(Lua运行时提交)整行替换此标记 → 重编译 → CS每帧GPU执行。
    // 作用域可见: type(重映射后, 17=mesh域)/gravity/windFactor/turbFactor/
    // baseMass/drag/vel/pos/p(粒子struct)/life/initLife/size/dt —
    // 修改后由b3/b4消费(重力/风/阻力/速度直改)。钉住粒子不经b2(注入不生效)。
    // @LUA_INJECT:cs_mesh_physics


    // 光影(sv0)固定位置=钉住的点光源(#11605): 重力/风感度/湍流/速度系数(时间
    // 尺度)全归零 — b3力项与b4积分随之冻结, c1旋转按sparkSpdMul=0冻结;
    // 视图缩放平移+发射器位移(b4尾部)不受影响 → 光心钉死在图片固定位置
    if(sparkPin4){ gravity = 0.0; windFactor = 0.0; turbFactor = 0.0; sparkSpdMul = 0.0; }
    float speed=length(vel);
    float3 velDir=speed>0.01?vel/speed:float3(0.0,-1.0,0.0);

    // === 形状分类 ===
    float aspectOrFlat = shapeParam;
    bool isFlat = type==3u || (type<=2u && aspectOrFlat > 0.1); // 细纸带仍按薄片计算气动
    bool isLight = (type<=2u || type==6u || type==7u); // Leaf/Petal/Dandelion/鱼群(漂浮无落地)/Rain: no bounce on ground
    float aspect = shapeParam; // leaf=aspect ratio
