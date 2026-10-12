// ============================================================================
// vs_type_deform.hlsl — @LUA_INJECT:vs_type_deform 注入体片段 (HLSL)
// 本文件非独立编译单元: 由 extensions/ 下lua读取+bake占位符后, 经
// shader.set_inject(hook=vs_type_deform) 整行替换宿主
// res/shaders/hlsl/particle/vs_particle_mesh.hlsl 中的标记行
// `// @LUA_INJECT:vs_type_deform` 注入 (对应GLSL版 inject/vs_type_deform.glsl)。
// 作用域(宿主main局部): type(uint)/fvidx(int)/mpos,mnor,mnorTrue(float3)/
// seed,seedN/pitch,roll/size/pVel/splashW/particleData(t0)/base/emitters(t3)/
// uEmitterWindCount/uTime/vLifeRatio/initLife。
// 语法验证: temp/hlslC_inj_vs_deform.hlsl harness (fxc vs_5_0 0错误)。
// ============================================================================
// === #1822 lua注入: 报纸(fvidx==0) 气动V形折叠 — 纯GPU每帧, lua零每帧 ===
// 折角=uTime多频呼吸(泊松感)+per-particle相位差+发射器面板风增强
// (风主#8496禁止每帧lua: 状态机全部移入本GLSL, lua仅启动时提交一次)
if(type==3u && fvidx==0){
    float phN = frac(seed * 0.013) * 6.2832;
    // 阵风脉冲化(#8499风现实): 尖峰=快速折起, 谷底=完全展开驻留。
    // ★v13占比修复(风主#8505"全是折叠态毫无随机性"): v9/v10的pow6/5/6+
    //   门槛smoothstep(0.15,0.62)+基线0.18 → sin正半周50%时间foldAng>25°
    //   = 空中纸多数时间半折。v13: pow8/6/7压窄峰(sin>0.87才峰)+门槛抬高
    //   (0.35,0.80)+基线0.12 → 可感知折叠(>29°)占比~19%/频, 三频并集~30%
    //   — 空中2/3展开1/3折叠; 频率个体系数+相位差 → 谁在折完全随机
    // v12个体节奏: 频率×(0.78+0.5*rndF) 每片折-展周期各异(CS同款同步)
    float rndF = frac(sin(seed * 0.0617) * 43758.5453);
    float fqN = 0.78 + 0.50 * rndF;
    float p1N = pow(max(0.0, sin(uTime * 0.45 * fqN + phN)), 8.0);
    float p2N = pow(max(0.0, sin(uTime * 0.23 * fqN + phN * 2.1)), 6.0) * 0.85;
    float p3N = pow(max(0.0, sin(uTime * 0.71 * fqN + phN * 3.3)), 7.0) * 0.7;
    float pulseN = max(p1N, max(p2N, p3N));
    // 发射器面板风增强(VS直读emitters SSBO): 大风→折态驻留加深
    float wStrN = 0.0;
    // 宿主t0=Pool128结构化SRV(stride128) → 池读取一律pdF访问器
    int emIdN = (int)pdF(base + 21);
    if(emIdN >= 0 && emIdN < uEmitterWindCount)
        wStrN = clamp(length(emitters[emIdN].windEnv.xy) / 14.0, 0.0, 1.0);
    // ★v10解锁展开(风主#8501"只会折叠不会展开"根因): 旧driveN含动压加法项
    //   (+0.45*|pVel|/700) = 折态→快坠→动压恒≥0.3 → drive永不回落 → 永不展开
    //   的正反馈锁死! v10: driveN=pulse+基线+面板风(风驱动折起, 无坠速锁死);
    //   动压改乘法深度调制: 坠越快折痕越深(气动→折叠), 但pulse谷底foldAng≈0
    //   强制完全展开(重力项锁不死展开) — 真双向: 风折/坠深/风停展开
    float dynN = clamp(length(pVel) / 700.0, 0.0, 1.0);
    // v13: 基线0.18→0.12(谷底更彻底展开); 面板风0.5→0.55(风=折叠主因)
    float driveN = clamp(pulseN + 0.12 + 0.55 * wStrN, 0.0, 1.0);
    // v13门槛(0.15,0.62)→(0.35,0.80): 只有真脉冲峰才折(起折0.25s仍凌厉),
    // 峰平台drive>0.8=全折角; 深折1.62→1.50rad(86°, 细条不至于过分)
    float foldAng = min(lerp(0.05, 1.50, smoothstep(0.35, 0.80, driveN))
                  * (0.90 + 0.20 * seedN)
                  * (0.80 + 0.45 * dynN), 1.75);
    if(foldAng > 0.002){
        // ★v9对折几何修复(风主#8492"重叠报纸不是V形折叠"根因):
        // 旧公式右翼z+=mx*fs/左翼z-=-mx*fs → 两翼一前一后=S形扭麻花,
        // 且与法线旋转(下sgn逻辑=右翼Ry(+φ)左翼Ry(-φ)=∧形对折)不一致!
        // 真对折=两翼绕竖直折痕相向合拢 → 位置z同向(两翼同侧向后窝,
        // ∧形折痕朝相机突出), 与法线旋转严格一致, 折痕光影几何统一;
        // x投影收窄+翼z深度=真3D折叠任意视角可辨
        float fsN = sin(foldAng), fcN = cos(foldAng);
        float mx = mpos.x;
        mpos.x = mx * fcN;
        mpos.z -= abs(mx) * fsN;
        float sgn = (mx >= 0.0) ? 1.0 : -1.0;
        mnor = normalize(float3(mnor.x * fcN + sgn * mnor.z * fsN,
                                mnor.y,
                                mnor.z * fcN - sgn * mnor.x * fsN));
        mnorTrue = normalize(float3(mnorTrue.x * fcN + sgn * mnorTrue.z * fsN,
                                    mnorTrue.y,
                                    mnorTrue.z * fcN - sgn * mnorTrue.x * fsN));
    }
    // v9: 删除旧 mnor.z+0.3 伪倾斜覆盖 — type3基础块(L495, 全变体)已有同款,
    // 此处重复叠加会压缩两翼法线差 → 折痕明暗对比减弱(#8498时代遗产);
    // 不锁姿态: 对折形变叠加自然翻滚, per-particle相位差群体永不整齐划一
}
// === #1822 lua注入: type3纸片 出生/消失淡入淡出0.6s(风主#8503) ===
// 同type16昆虫birthScale/deathScale语义(vs_particle_mesh L1505-1516):
// mesh整体均匀缩放(mpos×k ≡ size×k, mesh粒子worldPos=pos+rp*size) —
// 出生0.6s从0.3倍平滑长到全尺寸, 消亡最后0.6s缩回0.3倍, 告别瞬发闪现。
// 全type3变体生效(报纸/纸巾/信纸/废纸×3/彩屑×4); vLifeRatio/initLife
// 均在本钩子前声明(vs_particle_mesh L288/L148), 均匀缩放不改法线。
// ★必须if(type==3u)包裹: 注入点在main顶层(L911), 裸语句会波及全部粒子类型
if(type==3u){
    float ageSecF = (1.0 - vLifeRatio) * initLife;
    float remainSecF = vLifeRatio * initLife;
    float birthSF = smoothstep(0.0, 0.60, ageSecF);
    float deathSF = smoothstep(0.0, 0.60, remainSecF);
    mpos *= lerp(0.3, 1.0, birthSF * deathSF);
}
