// ============================================================================
// [bb_fn_efield.hlsl] 流光·电场(sv7, #2919) — 空气电离放电(#14861 90%真实度)
// quad = 影响范围画布(半宽px=vBillRs); 粒子本体=全透明球状结构(#14862:
// 「自定义颜色」透明度>0才显示, 无环带), 「大小」=球半径px。
// 形态基线(参考图: 特斯拉线圈/等离子辉光球/蜿蜒闪电):
//   · 电极核: 小而亮的粉白辉光(储能的可见化身);
//   · 单电场(#14852更新=特斯拉线圈放电): 电极球壳上缓慢漂移起点 ↔ 空气
//     快游走终点之间的细丝束 — 根部粗亮向外渐细渐淡, 靠根扇形级联分叉,
//     高频细锯齿叠加低频蜿蜒(无外层球壳, 丝端随机散布在空气中);
//     CS活动量决定点亮条数与亮度, 指数衰减使放电与充能平衡时亮线永不消失;
//   · 正负贯通(#14853): 对称剖面细丝束(两端等宽等亮无起终点区别),
//     只在负极粒子绘制避免双侧双线。
// 亮度模型: alpha=覆盖度形状遮罩, rgb=Σ颜色×强度×覆盖 → 加色合成下线性可控
// (旧版rgb与alpha同乘亮度=平方律→一团死白饱和#14861)。
// ============================================================================

#define FIELD_BOLT_DUR 0.22   // 电离活动量基准时长(s) — 与 physics/species/field.hlsl 同值
#define FIELD_ARC_DUR  0.20   // 贯通电弧时长(s) — 与 physics/species/field.hlsl 同值(#14902暂定0.2s)

float ltHashF(float n){
    // 大seed(rnd()*1e5)直入sin会因float32精度输出彼此相关 → 多条丝角度趋同
    // =平行直线(#14855); 先frac混叠去相关再sin哈希
    n = frac(n * 0.1031) * 913.0 + frac(n * 0.0071) * 37.0;
    return frac(sin(n * 0.0673) * 43758.5453);
}

// 蜿蜒路径(整条正弦弓形=「弯曲过于刻意」已删): 不规则随机游走(步长小, 前向
// 衰减0.80 → 游走有惯性不碎) + 极小高频微抖 + 少数丝一处折角(kink)模拟真实
// 放电方向突变; 总横向偏移约±5%通道长度。a→b, pts[0..N]。
void ltPathF(float2 a, float2 b, float disp, float seedN, int N, inout float2 pts[33]){
    float2 dv = b - a;
    float ln = max(length(dv), 1e-5);
    float2 dir = dv / ln;
    float2 pr = float2(-dir.y, dir.x);
    float ph = ltHashF(seedN + 3.3) * 6.2831853;
    // 低频大尺度蜿蜒(随机幅值+随机周期): 真实放电丝先左右摆再回正; 与随机游走
    // 叠加后不再是整条正弦弓形(#14855实测「近直丝成平行直线」根因=旧路径只有
    // ±0.35disp的微抖, disp又只取5%通道长)
    float swA = disp * (0.18 + 0.30 * ltHashF(seedN + 61.0));
    float swP = 1.7 + 2.6 * ltHashF(seedN + 79.0);
    float kOn = ltHashF(seedN + 9.3) * float(N) / max(float(N), 1);   // 折角起点t
    // 折角: 真实闪电以连续抖动为主, 少数一处方向突变; 旧概率0.40+幅值0.55disp
    // → 大量90°方波转角(#14861实测"线框感"), 现降到0.26/0.33
    float kAmp = (ltHashF(seedN + 13.1) < 0.26 ? disp * 0.33 : 0.0)
               * (ltHashF(seedN + 23.7) < 0.5 ? -1.0 : 1.0);
    float acc = 0.0;
    for(int i = 0; i <= N; i++){
        float t = float(i) / max(float(N), 1);
        acc = acc * 0.86 + (ltHashF(seedN + float(i) * 7.13) - 0.5) * disp * 0.52;
        float micro = sin(ph + t * 11.0) * disp * 0.055;
        float swoop = swA * sin(ph * 1.7 + t * swP);
        pts[i] = a + dv * t + pr * (acc + micro + swoop + kAmp * saturate(t - kOn));
    }
    pts[0] = a; pts[N] = b;   // 端点锚定(起点在电极面/终点或伙伴电极)
}

// 折线发光覆盖累积: sdSegmentTaper归一化距离(d=1 ≡ 线宽边缘) → (hot, core, glow)
// ra/rb=起/止端半宽(UV); sym>0.5=对称剖面; fadeTip=沿程亮度衰减(特斯拉根亮端淡);
// knots=沿程亮度结(参考图闪电2: 亮段与暗段交替, 同一形态基线内稳定)
float3 ltLineGlow(float2 p, float2 pts[33], int N, float ra, float rb, float sym,
                  float fadeTip, float seedN){
    float dN = 1e5;
    float covW = 0.0;
    for(int i = 0; i < N; i++){
        float f = float(i) / float(N);
        float w = lerp(ra, rb, f) * ((sym > 0.5) ? (0.55 + 0.45 * sin(f * 3.14159265)) : 1.0);
        float d = sdSegmentTaper(p, pts[i], pts[i + 1], w, w);
        dN = smin2(dN, d, 0.28);
        float kh = ltHashF(seedN + float(i) * 2.71);
        float kh2 = ltHashF(seedN + float(i + 1) * 2.71);
        // 亮度结沿程平滑插值: 逐段突变在细丝上读作「一串离散亮点」(#14857)
        float kn = 0.76 + 0.24 * lerp(kh, kh2, f);
        // 沿程亮度结 × 剖面 + **连续覆盖下限**: 旧只有kn调制 → 细丝在低kn段被AA/量化
        // 断成一串离散亮点连成虚线(#14857风主实测), 下限项不随kn摆动保丝体连续
        covW = max(covW, lerp(1.0, fadeTip, f) * (kn * exp(-d * d * 1.5)
                                             + 0.42 * exp(-d * d * 2.4)));
    }
    return float3(exp(-dN * dN * 12.0),          // 热芯(线内实心 ≥2px 抗FXAA抹)
                  exp(-dN * dN * 1.8) * covW,    // 丝体(剖面×亮度结)
                  exp(-dN * 0.85) * 0.20 * covW); // 柔和晕(低权重防灰雾)
}

// 电离丝束(#14861特斯拉喷流): 主干24段 + 靠根扇形分支(8段, ≤maxBranch)
// + 子分支一级(6段); rootA=根部电晕累积(球壳起点成簇处最亮), flareA=末端微弱余辉。
void ltBundle(float2 p, float2 a, float2 b, float disp, float thickUV, float seedN,
              float sym, float fadeTip, float branchAmt, float branchLenF, int maxBranch,
              float flareUv, inout float hotA, inout float coreA, inout float glowA,
              inout float flareA, inout float rootA){
    const int N = 24;
    float2 pts[33];
    ltPathF(a, b, disp, seedN, N, pts);
    float3 hg = ltLineGlow(p, pts, N, thickUV, thickUV * 0.38, sym, fadeTip, seedN);
    hotA += hg.x; coreA += hg.y; glowA += hg.z;
    float2 dvR = p - a;                                   // 根部电晕(喷流起点)
    rootA += exp(-dot(dvR, dvR) / max(flareUv * flareUv * 1.7, 1e-6));
    float2 dvT = p - pts[N];                              // 空气中末端余辉(淡)
    flareA += exp(-dot(dvT, dvT) / max(flareUv * flareUv, 1e-6)) * 0.4;

    int nb = clamp((int)(branchAmt * 5.0 + 0.5), 0, maxBranch);
    float frB = flareUv * 0.7;
    for(int bi = 0; bi < maxBranch; bi++){
        if(bi >= nb) break;
        if(ltHashF(seedN + 71.0 + float(bi) * 13.7) > branchAmt) continue;
        // 分支位置向根部偏置(pow正底数安全) → 丛状喷流而非沿程均匀撒开
        float hp = ltHashF(seedN + 5.0 + float(bi) * 9.1);
        int idx = clamp(2 + (int)(hp * hp * (N - 5)), 2, N - 2);
        float2 bs = pts[idx];
        float2 tang = normalize(pts[min(idx + 1, N)] - pts[max(idx - 1, 0)] + float2(1e-4, 1e-4));
        // 扇形张开: 左右两侧 ±(0.5~1.45)rad(喷流向外散开)
        float hs2 = ltHashF(seedN + 21.0 + float(bi) * 7.3);
        float ang = (hs2 < 0.5 ? -1.0 : 1.0) * (0.50 + 0.95 * frac(hs2 * 7.31));
        float ca = cos(ang), sa = sin(ang);
        float2 bd = float2(tang.x * ca - tang.y * sa, tang.x * sa + tang.y * ca);
        float tl = length(b - a);
        float blen = tl * branchLenF * (0.55 + 0.85 * ltHashF(seedN + 33.0 + float(bi)));
        float2 bp[33];
        ltPathF(bs, bs + bd * blen, disp * 0.45, seedN + 100.0 + float(bi) * 17.3, 8, bp);
        float bt = thickUV * 0.72;   // 分支加粗(旧0.55: 细分支被AA断成虚点#14857/#14861)
        float3 hb = ltLineGlow(p, bp, 8, bt, bt * 0.25, sym, fadeTip * 0.6, seedN + 130.0 + float(bi) * 3.1);
        hotA += hb.x * 0.8; coreA += hb.y * 0.75; glowA += hb.z * 0.6;
        float2 dvB = p - bp[8];
        flareA += exp(-dot(dvB, dvB) / max(frB * frB, 1e-6)) * 0.28;
        float2 dvBR = p - bs;                             // 分支根部并入电晕
        rootA += exp(-dot(dvBR, dvBR) / max(frB * frB * 1.4, 1e-6)) * 0.45;

        // 子分支一级(级联分叉 — 真实闪电树状结构)
        if(ltHashF(seedN + 140.0 + float(bi) * 29.1) < branchAmt * 0.75){
            int jdx = clamp(1 + (int)(ltHashF(seedN + 160.0 + float(bi) * 11.9) * 6), 1, 7);
            float2 s2 = bp[jdx];
            float2 tg2 = normalize(bp[min(jdx + 1, 8)] - bp[max(jdx - 1, 0)] + float2(1e-4, 1e-4));
            float hs3 = ltHashF(seedN + 180.0 + float(bi) * 5.7);
            float a2 = (hs3 < 0.5 ? -1.0 : 1.0) * (0.45 + 0.95 * frac(hs3 * 5.17));
            float c2 = cos(a2), s2v = sin(a2);
            float2 d2 = float2(tg2.x * c2 - tg2.y * s2v, tg2.x * s2v + tg2.y * c2);
            float2 sp[33];
            ltPathF(s2, s2 + d2 * blen * 0.55, disp * 0.34, seedN + 200.0 + float(bi) * 13.1, 6, sp);
            float3 hs = ltLineGlow(p, sp, 6, bt * 0.6, bt * 0.18, sym, fadeTip * 0.4, seedN + 230.0 + float(bi) * 7.7);
            hotA += hs.x * 0.5; coreA += hs.y * 0.45; glowA += hs.z * 0.38;
        }
    }
}

void renderFieldIonization(inout float3 rgb, inout float alpha){
    float h = clamp(uFieldHumidity, 0.0, 1.0);
    h = (h > 0.0 && h <= 1.0) ? h : 0.0;                 // NaN防护(clamp(NaN)=NaN会毒化全链)
    float S = vFieldA.w;
    float energy = clamp(vFieldA.x, 0.0, 1.0);
    float act = max(vFieldA.y, 0.0);                     // CS活动量(指数衰减+事件抬升)
    float seedN = vFieldA.z;
    // 过电压比 k=|S|/Eb(h): Eb=300万伏/米×(1-0.55h) — k>1 才可电离
    float Eb = 300.0 * (1.0 - 0.55 * h);
    float k = abs(S) / max(Eb, 1.0);
    // 面板「亮度」=emitter vfxD(-1..1, VS实时传; 旧读uTypeVfx[4].w是类型级值→滑条毫无
    // 效果#14899)。系数只作用于**电离发光的alpha**(见末尾): 加色混合out=rgb×alpha ⇒
    // 与滑条严格线性。旧乘在rgb末端(或各段rgb)时亮芯clip+软饱和把差异压平,
    // 实测vfxD 0~0.95局部均亮几乎不变 → 现改alpha承载。
    float brightK = clamp(vFieldB.y, -1.0, 1.0);
    float briGain = clamp(0.5 + 0.5 * brightK, 0.0, 1.0);   // -1全黑 / 0半亮 / +1全亮
    float2 p = vUV * 2.0 - 1.0;                          // [-1,1], |p|=1 ≡ 画布边
    float r = length(p);
    float Rpx = max(vBillRs, 1.0);

    float steady = clamp(act / FIELD_BOLT_DUR, 0.0, 3.5);       // 新act模型不再顶到1.2(#14875)
    float pulse = clamp((act - FIELD_BOLT_DUR) / (FIELD_BOLT_DUR * 1.4), 0.0, 1.0);

    // ---- 调色(#14861参考图基调: 紫罗兰丝体+粉白电极核+玫红端部) ----
    float3 PAL_CORE = float3(0.88, 0.84, 1.00);
    float3 PAL_GLOW = float3(0.46, 0.28, 1.00);
    float3 PAL_TIP  = float3(1.00, 0.45, 0.95);
    float3 ucl = clamp(vColor.rgb, float3(0.0, 0.0, 0.0), float3(1.0, 1.0, 1.0));
    // (#14899风主令)自定义颜色: RGB同时决定电离发光与本体球颜色, 透明度只作用本体。
    // customOn=vAtlasColor==0(VS hue>=0 才写用户色; hue<0随机模型写经典色+贴图色标记,
    // 那时橙红classic色绝不能当成用户色染电离发光——旧按饱和度启发式判定的根因)。
    float customOn = (vAtlasColor == 0) ? 1.0 : 0.0;
    float3 ltg = clamp(uLtGlow, float3(0.0, 0.0, 0.0), float3(1.0, 1.0, 1.0));
    float3 glowC = (customOn > 0.5) ? ucl               // 自定义色→电离发光=用户色
                 : ((length(ltg) > 0.01) ? ltg : PAL_GLOW);  // 否则发光颜色槽→紫罗兰基调
    float3 coreC = clamp(glowC + float3(0.44, 0.38, 0.36), float3(0.0, 0.0, 0.0), PAL_CORE);
    float3 bodyC = (customOn > 0.5) ? ucl : PAL_GLOW;   // 本体球同色(无自定义色时=基调紫)
    // 热芯混白: 自定义色时向**用户色调的白**混(保留色相, #14899"RGB要关联电离发光";
    // 旧混纯暖白 → 亮像素几乎全白, 实测均色被冲淡)
    float3 hotW = (customOn > 0.5) ? lerp(float3(1.0, 0.97, 0.95), glowC, 0.45)
                                   : float3(1.0, 0.97, 0.95);
    // 端部/电极色: 无自定义色=玫红基调(#14861参考图), 有则跟随用户色相
    float3 tipC = (customOn > 0.5) ? lerp(glowC, hotW, 0.35) : PAL_TIP;

    float densB = 0.0;                                   // 本体球覆盖度(不受亮度滑条影响)
    float densG = 0.0;                                   // 电离发光覆盖度(×亮度系数)
    float3 accB = float3(0.0, 0.0, 0.0);                // 本体球颜色累积
    float3 accG = float3(0.0, 0.0, 0.0);                // 电离发光颜色累积

    // ---- 1) 粒子本体(#14862/#14901): 全透明玻璃球, 环状结构已删 ----
    //     「大小」=本体球**直径**px — 与其他sprite同域(VS quad角点rot∈[-0.5,0.5],
    //     屏幕半宽=rs/2 ⇒ size≡billboard全宽); UV半径 ballR=size/Rpx → 屏幕半径=size/2。
    //     旧 smoothstep(0.5,1.02) 从半半径就衰减 → 目视直径只有 size 的一半不到
    //     (#14899实测"大小毫无效果"); 现实心到0.92再羽化, 实测半径=24/64/112→12/32/56 ✅
    //     透明度=自定义颜色alpha(0=完全不可见)
    float bodyPx = max(vFieldB.x, 2.0);
    float ballR = clamp(bodyPx / Rpx, 0.015, 0.92);
    float aBody = clamp(vColor.a, 0.0, 1.0);
    if(aBody > 0.004){
        float t = r / max(ballR, 1e-4);
        float cov = 1.0 - smoothstep(0.92, 1.06, t);             // 实心球体覆盖(边缘=球壳)
        float le = (t - 0.95) / 0.11;                            // pow(负底数)在HLSL可为NaN → 自乘
        float limb = exp(-le * le) * 0.35;                       // 球缘微亮(玻璃感, 非亮环)
        densB += cov;
        accB += bodyC * (cov * 0.42 + limb * 0.55) * aBody * 1.5;
    }

    // ---- 2) 电极核辉光(储能化身: 小而亮的粉白核, 无环带) ----
    float cr = max(ballR * 0.50, 1e-4);                   // 电极核小而亮(#14879实测核团过大抢掉丝束)
    float eg = exp(-r * r / (cr * cr)) * energy;
    float egain = min(steady, 1.6);                       // 核辉光封顶: 与数十条丝根部叠加不再糊成死白团
    densG += eg * egain;
    accG += lerp(tipC, coreC, 0.40) * eg * egain * (0.6 + 0.4 * pulse) * 0.9;

    // ---- 3) 单电场电离丝束: 事件序列驱动(#14899风主令: 一次闪烁=一条线) ----
    // λ = 闪烁频率×过电压门控×能量可得; 事件m的时刻 T_m=(m+hash(m))/λ, 存活
    // FIELD_BOLT_DUR → 同屏线条数≈λ×BOLT_DUR(旧模型按活动量点亮14~30条整束,
    // 线过多且「闪烁频率」不改变条数)。起点在电极球壳上缓慢漂移(#14901),
    // 终点在空气中较快游走(#14852)。贯通期(arcLife>0)电晕降半但不全灭: 真实雷击
    // 通道两端仍有电极辉光, 全灭会让天气闪电几乎看不见(#14822)。
    float arcLife = vFieldB.z;
    // (#14904风主令)异性贯通放电期间**抑制单电场电离线**(单击放电), 只保留双方
    // 连线连续电离; 天气闪电因此靠贯通通道(#14853两端等亮+加粗提亮)可见。
    float coronaScale = (arcLife > 0.0) ? 0.0 : 1.0;
    float reach = clamp((k - 1.0) / 2.0, 0.0, 1.0);              // 过电压越强通道越长
    float tipMax = clamp(0.46 + 0.42 * reach, ballR + 0.18, 0.86);
    float pGate = clamp((k - 1.0) / (k + 1.0), 0.0, 1.0);
    float blinkHz = max(vFieldC.x, 0.0);                         // VS实时传emitters[].velParams.w
    float lam = blinkHz * pGate * clamp(energy * 3.0, 0.0, 1.0); // 能量枯竭→不再新闪
    if(lam > 0.02 && arcLife <= 0.0 && r < tipMax + 0.22){
        float mHi = floor(uTime * lam);
        float mLo = floor((uTime - FIELD_BOLT_DUR) * lam);
        float bAmt = clamp(0.66 + 0.24 * h + 0.12 * (k - 1.0), 0.0, 1.0);
        float flareUv = 6.5 / Rpx;
        for(int mi = 0; mi < 6; mi++){
            float m = mHi - float(mi);
            if(m < mLo) break;                                   // 只剩存活窗内的事件
            float s = seedN + m * 137.31;
            float Tm = (m + ltHashF(s + 79.7)) / lam;            // 该次闪烁时刻(泊松化)
            float age = uTime - Tm;
            if(age < 0.0 || age > FIELD_BOLT_DUR) continue;
            float vis = 1.0 - age / FIELD_BOLT_DUR;              // 余晖衰减
            // 起点方位: 球壳上, 缓慢漂移(防哈希相关成平行线#14855)
            float a0 = ltHashF(s + 9.1) * 6.2831853
                     + uTime * (0.12 + 0.10 * ltHashF(s + 5.0));
            float2 d0 = float2(cos(a0), sin(a0));
            float2 st = d0 * ballR;                              // 恰在电极球壳上(#14901)
            // 终点: 空气中较快游走(方位+长度双调制)
            float wt = uTime * (1.6 + 2.2 * ltHashF(s + 11.0)) + s * 1.3;
            float dang = 0.55 * sin(wt) + 0.24 * sin(wt * 2.3 + s * 0.7);
            float ca = cos(dang), sa = sin(dang);
            float2 dE = float2(d0.x * ca - d0.y * sa, d0.x * sa + d0.y * ca);
            // 逐次长度双重随机(pow偏短→多数短、少数长)+微时间调制: 尖端长短参差,
            // 上限tipMax远小于画布边 → 不贴边成球壳(#14875)
            float tl = min(ballR + 0.12 + (tipMax - ballR - 0.12) * pow(ltHashF(s + 17.0), 1.15)
                             * (0.55 + 0.95 * ltHashF(s + 41.0))
                             * (0.92 + 0.14 * sin(wt * 0.55 + s)), tipMax);
            float2 en = dE * tl;                                 // 空气中的终点
            float disp = tl * (0.11 + 0.10 * h) * (1.0 + 0.30 * pulse);   // 蛇形≈11~21%通道长
            float fbri = 0.55 + 0.45 * ltHashF(s + 3.0);
            int mb = (ltHashF(s + 55.0) < 0.42) ? 4 : 0;         // 部分丝级联分叉
            // 线宽下限抬高(#14879实测: RT显示缩放0.84下 ~2px丝被量化成虚线段)
            float thick = (mb > 0 ? max(5.2, 6.8 * fbri) : max(4.2, 5.4 * fbri)) / Rpx;
            float hotA = 0.0, coreA = 0.0, glowA = 0.0, flareA = 0.0, rootA = 0.0;
            ltBundle(p, st, en, disp, thick, s + ltHashF(Tm * 3.1 + s) * 57.0, 0.0, 0.42,
                     bAmt, 0.34, mb, flareUv, hotA, coreA, glowA, flareA, rootA);
            // 一条线一次闪烁: 亮度=余晖衰减 + CS事件刚发生的冲击(pulse), 贯通期降半
            float bri = (0.55 + 0.85 * vis + pulse * 0.45) * fbri * coronaScale;
            float cov = clamp(coreA * 0.9 + glowA * 0.5 + hotA * 1.2, 0.0, 1.5);
            densG += cov;
            float3 fc = lerp(glowC, coreC, clamp(coreA / max(coreA + glowA, 1e-4), 0.0, 1.0));
            fc = lerp(fc, hotW, hotA * 0.6);
            accG += fc * cov * bri * 2.2;
            // 根部电晕(喷流起点在球壳处最亮)与末端微弱余辉(#14852无外层球壳)
            float rcov = clamp(rootA, 0.0, 1.2) * vis;
            densG += rcov * 0.5;
            accG += lerp(tipC, coreC, 0.3) * rcov * bri * 0.7;
            float tcov = clamp(flareA, 0.0, 1.6) * vis;
            densG += tcov * 0.4;
            accG += lerp(glowC, tipC, 0.35) * tcov * bri * 1.0;
        }
    }


    // ---- 4) 正负电场贯通放电(#14853/#14861): 特斯拉式丛状细丝束 ----
    //     对称剖面(两端等宽等亮, 无起终点区别); 只在负极(S<0)绘制防双侧双线
    if(arcLife > 0.0 && S < 0.0){
        float2 endp = vFieldC.yz / Rpx;              // 伙伴位移px → UV
        float len = length(endp);
        if(len > 0.02 && r < len + 0.30){
            float fade = clamp(arcLife / FIELD_ARC_DUR, 0.0, 1.0);
            // (#14904风主令)双方连线**连续电离**: 通道形态每帧高频重随机(30Hz)+亮度
            // 用 fade^0.5 缓衰减(全0.2s保持电离态), 而不是单次闪光后立刻熄灭
            float fadeS = sqrt(fade);
            float aseed = seedN + len * 7.3 + ltHashF(floor(uTime * 30.0) + seedN) * 31.0;
            float2 tang = endp / max(len, 1e-4);
            float2 perp = float2(-tang.y, tang.x);
            float bAmt = clamp(0.78 + 0.22 * h, 0.0, 1.0);
            // 贯通条数收敛到少数长丝(#14855/#14857: 多条近直丝横排=平行直线/平行虚线)
            int ns = clamp((int)(2600.0 / Rpx), 4, 8);
            float flareUv = max(6.5 / Rpx, 1e-4);
            for(int j = 0; j < 8; j++){
                if(j >= ns) break;
                float js = aseed + float(j) * 23.71;
                float off = (float(j) - float(ns - 1) * 0.5) * len * 0.022;
                // 两端收敛(丛状喷流): 中段横向张开, 端部并拢
                float2 aa = tang * ballR * 0.6 + perp * off * 0.35;
                float2 bb2 = endp - tang * len * 0.05 - perp * off * 0.35;
                float hotA = 0.0, coreA = 0.0, glowA = 0.0, flareA = 0.0, rootA = 0.0;
                ltBundle(p, aa, bb2, len * (0.16 + 0.20 * h), max(5.0, 7.4 * ltHashF(js)) / Rpx,
                         js, 1.0, 1.0, bAmt, 0.36, 6, flareUv, hotA, coreA, glowA, flareA, rootA);
                // 回击亮度缓衰减(#14822实测旧 fade²+能量归零 使贯通弧几乎看不见)
                float bri = fadeS * (0.75 + 0.50 * ltHashF(js + 7.0));
                float cov = clamp(coreA * 0.9 + glowA * 0.6 + hotA * 1.4, 0.0, 1.8);
                densG += cov * fadeS;
                float3 fc = lerp(glowC, coreC, clamp(coreA / max(coreA + glowA, 1e-4), 0.0, 1.0));
                fc = lerp(fc, hotW, hotA * 0.75);
                accG += fc * cov * bri * 2.8;
                // 两端电极辉光对称(#14853: 无起终点区别 → 本端电晕与对端余辉同权重合并)
                float ecov = clamp(rootA + flareA * 2.4, 0.0, 1.8) * fadeS;
                densG += ecov * 0.55;
                accG += lerp(tipC, float3(1.0, 1.0, 1.0), 0.4) * ecov * bri * 2.2;
            }
        }
    }

    // 加色混合(SRC_ALPHA,ONE): out=rgb×alpha。形状遮罩分组:
    //   电离发光 alpha=shapeG×briGain(亮度滑条线性承载#14899), 本体球 alpha=shapeB×自定义透明度
    // v6实测教训: 亮度乘rgb时亮芯acc≫1被软饱和+RT钳到1 → 滑条无差异; 乘在**未饱和的
    // shapeG**上才线性可见(shapeG=clamp(densG*2.5) 与 briGain 同乘, 只有 gain=1 才顶满)
    float shapeG = clamp(densG * 2.5, 0.0, 1.0);
    float shapeB = clamp(densB * 2.5, 0.0, 1.0);
    float amask = min(shapeG * briGain + shapeB, 1.0);
    if(amask < 0.012){ alpha = 0.0; rgb = float3(0.0, 0.0, 0.0); return; }
    float edge = 1.0 - smoothstep(0.975, 1.0, r);   // 仅画布最外缘羽化(#14861: 无圆形包围壳)
    amask *= edge;
    // rgb带色相与形态: 软饱和(#14861 min()硬钳成纯白团)压缩超1部分保色相, 再钳≤1
    // ⇒ out=rgb×alpha 全程不越1, 亮度滑条对核心与边缘同样线性可见(1.0最亮/0半亮/-1全黑)
    float3 toned = (accG + accB) * edge;
    rgb = min(toned / (1.0 + max(toned - 1.0, 0.0) * 0.55), 1.0);
    alpha = amask;
}
