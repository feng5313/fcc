// ============================================================================
// cs_paper_aero.hlsl — @LUA_INJECT:cs_paper_aero 注入体片段 (HLSL)
// 本文件非独立编译单元: 由lua读取+bake后整行替换宿主
// res/shaders/hlsl/particle/cs_physics.hlsl (physics/body/b2_type_params.hlsl
// 展开) 中的标记行 `// @LUA_INJECT:cs_paper_aero`
// (对应GLSL版 inject/cs_paper_aero.glsl)。
// 作用域(宿主main局部, b2_type_params注入点): pv3(uint)/paperFA,paperFB
// (float4)/windFactor/turbFactor/massInv/gravity/dt/time/seed/pos(float3)/
// pitch/roll/pitchVel/yawVel/seedA,seedB,seedC/p(Particle)/emitters(t3)/
// uEmitterWindCount + perlin3D(common/noise.hlsl)。
// 语法验证: temp/hlslC_inj_paper_aero.hlsl harness (fxc cs_5_0 0错误)。
// ============================================================================
// === #1822 lua注入: 报纸(pv3==0) 折态气动+姿态收敛 — CS每帧GPU执行 ===
// ★v10双向闭环(风主#8501气动↔折叠):
//   ①气动→折叠(VS): 阵风脉冲+面板风→折起; 动压乘法加深折痕(不锁死展开)
//   ②折叠→气动(CS): foldC直接缩放 — 折态: 翻滚停/低阻疾坠/滑翔关;
//     展开: 气动全量恢复乱舞缓降。foldC=与VS同源重算(同pow6/5/6同smoothstep)
// ★折态姿态收敛(#8501"折叠后下落姿态毫无变化"): foldC驱动翻滚扭矩/角速度
//   强衰减+pitch朝个体对齐角收敛+roll回正 = 折叠前后姿态剧变(挺括定向
//   滑落), 展开恢复自然乱舞; 目标角带seed偏移±0.28rad → 挺括但不整齐
//   划一(非#8498全锁)。写回链: 钩子改pitch/roll/pitchVel局部量→L3366
//   积分块→L4390写p.rotation/p.angVel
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
    // 风强度归一(粒子面板风废除 → 全局风等效向量; 与VS vs_type_deform同源)
    float wStrC = clamp(length(uGlobalWind.xy) / 14.0, 0.0, 1.0);
    float driveC = clamp(max(q1C, max(q2C, q3C)) + 0.12 + 0.55 * wStrC, 0.0, 1.0);
    float foldC = smoothstep(0.35, 0.80, driveC);
    // ── v12个体随机化(风主#8502"下落行为太统一缺少翻滚随机性"):
    // 每片永续的翻滚/自旋/阻力个体系数(seed派生, 与折态无关) —
    // 群体翻滚幅度/快慢/沉浮节奏各异, 同变体也无两只相同
    float rndT = frac(sin(seed * 0.0521) * 43758.5453);
    float rndD = frac(sin(seed * 0.0291) * 16384.0 + 0.5);
    paperFA.y *= 0.55 + 1.00 * rndT;        // 翻滚扭矩个体0.55~1.55
    paperFA.z *= 0.50 + 1.20 * rndD;        // yaw自旋个体0.50~1.70
    paperFB.z *= 0.85 + 0.30 * rndT;        // 阻力个体0.85~1.15(沉浮快慢差异)
    // ── ②折叠→气动: foldC直接驱动(折态果→气动变, 展开即恢复; v12折态保留翻滚余量) ──
    paperFA.y *= lerp(1.0, 0.35, foldC);     // 折态→翻滚骤减但保留35%(半折纸风中仍晃翻)
    paperFA.x *= lerp(1.0, 0.55, foldC);     // flutterMul: 折态→颤振减弱
    paperFB.z *= lerp(1.0, 0.50, foldC);     // dragMul: 折态→阻力降→疾坠
    paperFB.y *= lerp(1.0, 0.0, foldC);      // glide: 折态滑翔关闭(纯落体), 展开缓降
    // ── v12风力/湍流响应修复(风主#8502"湍流参数毫无效果"):
    // 根因①: cs_physics L3316纸片扭矩块无turbFactor项 → 湍流滑条对纸片
    //   翻滚零接入(叶子L3294/L3312有pitchNoise*turbFactor, 纸片分支漏配);
    // 根因②: windFactor=0.32落叶级 → 面板风力推纸片弱。
    // 注入修复: 风感×2.2(0.32→0.70大而轻纸片, 滑条仍线性) + 湍流感×1.8
    //   (drift漂移L656同步) + 补齐湍流翻滚扭矩(perlin噪声×turbFactor,
    //   个体系数0.4~1.6×seed→群体翻滚各不相同; 折态×(1-0.7foldC)气动稳)
    windFactor *= 2.2;
    turbFactor *= 1.8;
    // #2475: 纸片翻滚接入用户全局湍流 — 此前turbPk只乘type系数, 用户湍流
    // 设0仍恒定翻滚乱晃。turbUI/0.2默认基准归一(默认观感不变, 0=真零翻滚,
    // 滑条0~2线性×0~10); 与b3同源: per-emitter windEnv.z, 无归属回退uWindBase.w
    float paperTurbUI = uWindBase.w;
    {
        int emIdPt = int(p.extra.y);
        if(emIdPt >= 0 && emIdPt < uEmitterWindCount)
            paperTurbUI = emitters[emIdPt].windEnv.z;
    }
    float turbPk = turbFactor * clamp(paperTurbUI / 0.2, 0.0, 10.0) * 20.0;
    float turbGate = 1.0 - 0.7 * foldC;
    pitchVel += perlin3D(float3(seed * 0.1, time * 0.8, pos.y * 0.008))
              * turbPk * (0.4 + 1.2 * rndT) * dt * turbGate;
    yawVel   += perlin3D(float3(seed * 0.05, time * 0.5, seed * 0.3))
              * turbPk * 0.45 * dt * turbGate;
    // ── 折态姿态收敛(v12调柔保留翻滚余量): 目标角=对齐角+大范围个体偏移
    // (pitch±46°/roll±26°)+折痕气动钟摆微摆 — 折叠前后姿态剧变且折态彼此
    // 不同, 收敛率放慢(pitch 1.2/roll 1.6)留自然残摆
    if(foldC > 0.003){
        paperFA.z *= lerp(1.0, 0.45, foldC);   // yawSpin: 折态自旋减半保留
        pitchVel *= lerp(1.0, 0.88, foldC);
        float tpC = floor(pitch / 3.14159 + 0.5) * 3.14159
                  + (seedA - 0.5) * 1.6
                  + sin(time * 1.3 + seedC * 6.2832) * 0.10;
        pitch += (tpC - pitch) * min(0.5, 1.2 * foldC * dt);
        float trC = (seedB - 0.5) * 0.9
                  + sin(time * 1.1 + seedA * 6.2832) * 0.08;
        roll += (trC - roll) * min(0.5, 1.6 * foldC * dt);
    }
}
