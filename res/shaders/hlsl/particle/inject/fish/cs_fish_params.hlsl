// ============================================================================
// cs_fish_params.hlsl — @LUA_INJECT:cs_fish_params 注入体片段 (HLSL)
// 本文件非独立编译单元: 由 extensions/fish/fish.lua 读取本文件 + bake
// 占位符后经 shader.set_inject(hook=cs_fish_params, id=fish) 整行替换
// 宿主 res/shaders/hlsl/particle/cs_physics.hlsl (physics/species/fish/
// f1_params_scan.hlsl 展开) 中的标记行 `// @LUA_INJECT:cs_fish_params`
// (对应GLSL版 inject/fish/cs_fish_params.glsl)。
// 作用域(宿主main局部): aliasP(bool)/shapeParam/size/seed/p(Particle)/
// emitters(t3)/uEmitterWindCount/activityF/screenScale + 8输出参数
// maxSpdF/seekFF/turnMaxF/legPerF/altF/zUseF/bankGF/flockF + fishCruiseF/
// fishHzF/fishNoRestF/fishCruiseRaw/fishEscK/fishEscStyle/fishEscT/fishLen1080/
// fishSzRatio/fishBioLenF + lua前导数组 tankBeh/tankEsc/SCALE_P/LEN_CM/BLPS_P/
// NOREST_P。
// 占位符: __NVM1__=变体数-1 — fish.lua bake() 替换。
// 语法验证: temp/hlslC_inj_fish_cs.hlsl harness (fxc cs_5_0 0错误)。
// ============================================================================
// === #1822 lua注入: 鱼缸 cs_fish_params — 按own-domain变体号覆盖物种8参数
// — CS每帧GPU执行 ===
// (#2020 模板外置: 源出 extensions/fish/fish.lua CS_PARAMS_BODY, fish.lua
//  读取本文件 + bake 占位符后经 shader.set_inject(hook=cs_fish_params,
//  id=fish) 提交)
// 守卫: aliasP(动态行为域,cs_physics L312定义) — 内置type6鱼群shapeParam
//   0..9与own-domain变体号数值域重叠, 无守卫时8参数/fishCruiseF/fishHzF/
//   idle全被tankBeh误覆盖(内置鱼群行为污染); 守卫后内置鱼走fsv表零影响。
// 作用域: maxSpdF/seekFF/turnMaxF/legPerF/altF/zUseF/bankGF/flockF + shapeParam
// 占位符: __NVM1__=变体数-1 — fish.lua bake() 替换
if(aliasP){
    int spP = clamp((int)(shapeParam + 0.5), 0, __NVM1__);
    // ★v40: 物理域size修正(模型缩放比例同步) — 大小参数默认20使粒子size槽
    // 从旧档(10/5/3/1.5)变20, cs_physics生物格体长/编队间距/转弯半径等一切
    // size×2.4×1.75消费虚高2~13倍; 本注入点在扫描块前, size×=scaleOf把
    // size折算回旧档语义(=参数×scaleOf, 20×0.5=10≡旧常规档)。cs_fish_behavior
    // 注入尾部size/=scale还原(防main积分块写回posSize.w逐帧累乘)。
    size *= SCALE_P[spP];
    float4 b0 = tankBeh[spP*3+0];
    float4 b1 = tankBeh[spP*3+1];
    // #1873R11: 扩展参数通道 — 巡航基准(vCr/ram判据/交互地板) + 物种
    // 尾摆频率(CS相位累加器, 与VS/FS同源)
    // ★R21(#9021风主"每条鱼速度要和自身实际渲染大小成正比"): 巡航基准 = BL/s
    //   ×本鱼**实际渲染全长** — 与 VS 尺寸链逐项同源(LEN_CM×个体方差×用户
    //   大小滑条clamp(szLive/10)), 单位=1080域px/s(本注入点后引擎L2210统一
    //   ×flyMul×pxS, 与旧链同口径)。物种个性由 BLPS_P 表(BL/s)承载:
    //   旧表用绝对px/s与体长脱钩(表内BL/s离散15倍) ⇒ 同一份代码在小鱼身上
    //   表现为"莫名加速飞快"、在大鱼身上表现为"呆滞", 且改大小参数只改渲染
    //   尺寸不改速度 ⇒ 相对观感(身长/秒)随尺寸漂移。改基准后尺寸/分辨率/
    //   个体方差变化时速度按同一因子跟随, 相对观感恒定。
    //   (个体方差与 fishBioLenF 同式单一源, 见下方赋值)
    float len1080F;
    {
        float szLiveL = size / SCALE_P[spP];    // 还原发射器sizeOverride基准
        int emIdL = (int)p.extra.y;
        if(emIdL >= 0 && emIdL < uEmitterWindCount)
            szLiveL = emitters[emIdL].lifeParams.z;
        float seedNL = frac(sin(seed * 0.013) * 43758.5453);
        len1080F = LEN_CM[spP]
                 * (0.86 + 0.28 * frac(seedNL * 7.31))
                 * clamp(szLiveL / 10.0, 0.0, 15.0);
    }
    float cruiseSzF = BLPS_P[spP] * len1080F;   // 尺寸归一巡航(1080域px/s)
    fishCruiseF = cruiseSzF;
    fishHzF = tankBeh[spP*3+2].x;
    maxSpdF = cruiseSzF + activityF * cruiseSzF * 0.22;
    seekFF  = b0.y;
    turnMaxF = b0.z;
    legPerF = b0.w + frac(seed*0.371) * b0.w * 0.5;
    altF    = b1.x;   // 物种垂直习性带: 负=下层/正=上层(出生z带偏置)
    zUseF   = b1.y;
    bankGF  = b1.z;
    // ★#2011(风主): flock种直接透传物种表开关(b1.w=tankBeh row1.w)→flockF=1
    // — 走引擎鱼群默认群游(isSchool: 头鱼领航+成员跟随+编队槽位+恒速编队,
    // 出生z带按altF/zUseF习性偏置); 旧#8774五改+#1929的boids
    // 路径(fishFlockF邻域力)已废除, 群游形态与内置鱼群完全同源.
    flockF  = (b1.w > 0.5) ? 1.0 : 0.0;
    // #2226(风主): noIdle恒游种(金枪/枪鱼/鲣等ram恒速呼吸鱼, 物种表NOREST_P)
    // 禁休游 — 引擎restGate6速度判据(≤115px/s)按内置鱼域标定, 扩展域cm标定
    // +观感减半后ram种cruise(黄鳍108/蓝旗85/蓝枪56px/s)全落线内被误休游,
    // 经fishNoRestF直通拒绝(idle+慢游都不进)。
    fishNoRestF = NOREST_P[spP];
    // 胆怯/逃离/急转/吸引游离在鱼群 cs_physics. 这里只写物种系数.
    fishCruiseRaw = cruiseSzF;
    fishEscK = tankEsc[spP].x;
    fishEscStyle = tankEsc[spP].y;
    fishEscT = tankEsc[spP].z;
    fishLen1080 = len1080F;
    fishSzRatio = size / max(20.0 * SCALE_P[spP], 1e-3);
    float pxSP = max(screenScale, 0.05);
    // ★#1929: 精确渲染全长(与VS ⓪b同源链) — cs_physics生物网格/槽位映射/
    // 体型悬殊判定/分离半径的统一体长。旧近似(size×spScale×1.75)对动态鱼
    // 低估~3倍(粒子size=用户倍率20, 非渲染尺寸)。链: 可见全长=
    // 2.271(SIZE_DENOM)×LEN_CM[物种](=sizeK×cm×scaleOf烘焙)×个体方差(与VS
    // fract(seedN×7.31)同式, seedN=fract(sin(seed×0.013)×43758.5453))×
    // clamp(szLive/10)(用户实时滑条, 与VS读emitters.lifeParams.z同源)×pxS。
    {
        fishBioLenF = len1080F * pxSP;
    }
}
