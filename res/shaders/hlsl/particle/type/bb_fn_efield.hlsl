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
#define FIELD_ARC_DUR  0.30   // 贯通电弧时长(s) — 同上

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
    float kAmp = (ltHashF(seedN + 13.1) < 0.40 ? disp * 0.55 : 0.0)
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
        covW = max(covW, lerp(1.0, fadeTip, f) * kn * exp(-d * d * 1.5));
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
        float bt = thickUV * 0.55;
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
    float brightK = clamp(uTypeVfx[4].w, 0.0, 1.0);      // 面板亮度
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
    float3 glowC = (length(uLtGlow) > 0.01) ? clamp(uLtGlow, float3(0.0, 0.0, 0.0), float3(1.0, 1.0, 1.0))
                                            : PAL_GLOW;
    glowC = max(glowC * 0.85, PAL_GLOW * 0.55);          // 自定义色可偏但保紫罗兰底
    float3 coreC = clamp(glowC + float3(0.44, 0.38, 0.36), float3(0.0, 0.0, 0.0), PAL_CORE);

    float dens = 0.0;                                    // 覆盖度(形状遮罩)
    float3 acc = float3(0.0, 0.0, 0.0);                 // Σ颜色×强度×覆盖

    // ---- 1) 粒子本体(#14862): 全透明玻璃球, 环状结构已删 ----
    //     透明度=自定义颜色alpha(0=完全不可见), 「大小」=球半径px
    float bodyPx = max(vFieldB.x, 2.0);
    float ballR = clamp(bodyPx / Rpx, 0.015, 0.92);
    float aBody = clamp(vColor.a, 0.0, 1.0);
    if(aBody > 0.004){
        float t = r / max(ballR, 1e-4);
        float cov = 1.0 - smoothstep(0.5, 1.02, t);              // 球体覆盖
        float le = (t - 0.80) / 0.26;                            // pow(负底数)在HLSL可为NaN → 自乘
        float limb = exp(-le * le) * 0.35;                       // 球缘微亮(玻璃感, 非亮环)
        dens += cov;
        acc += ucl * (cov * 0.42 + limb * 0.55) * aBody * 1.5;
    }

    // ---- 2) 电极核辉光(储能化身: 小而亮的粉白核, 无环带) ----
    float cr = max(ballR * 0.50, 1e-4);                   // 电极核小而亮(#14879实测核团过大抢掉丝束)
    float eg = exp(-r * r / (cr * cr)) * energy;
    float egain = min(steady, 1.6);                       // 核辉光封顶: 与数十条丝根部叠加不再糊成死白团
    dens += eg * egain;
    acc += lerp(PAL_TIP, coreC, 0.40) * eg * egain * (0.6 + 0.4 * pulse) * 0.9;

    // ---- 3) 单电场电离丝束(#14852特斯拉喷流/#14861细丝级联) ----
    //     贯通放电期间(arcLife>0)电晕收敛为对端辉光但不全灭: 真实雷击通道两端
    //     仍有电极辉光, 全灭会让天气闪电几乎看不见(#14822实测 bump10 gt80=0)
    float arcLife = vFieldB.z;
    float coronaScale = (arcLife > 0.0) ? 0.5 : 1.0;
    float reach = clamp((k - 1.0) / 2.0, 0.0, 1.0);              // 过电压越强通道越长
    // 最大可达半径远小于画布边(≤0.86): 逐丝长度随机且互不相同 → 丝端散布在
    // 空气中而不是聚在同一半径环上(#14875实测「隐形外侧球壳」根因=旧tl被
    // clamp到0.97, 全部顶端贴画布边成球壳)
    float tipMax = clamp(0.46 + 0.42 * reach, ballR + 0.18, 0.86);
    if(steady > 0.02 && energy > 0.0 && r < tipMax + 0.22){
        int nf = clamp((int)(7200.0 / Rpx), 14, 30);             // 丝条数(真实喷流是稀疏长丝, 不是海胆状密刺)
        float tq = floor(uTime * 9.0);                           // ~9Hz形态小幅跳动
        float bAmt = clamp(0.72 + 0.22 * h + 0.14 * (k - 1.0), 0.0, 1.0);
        float flareUv = 6.5 / Rpx;
        for(int c = 0; c < 44; c++){
            if(c >= nf) break;
            float s = seedN + float(c) * 37.71;
            // 活动量决定点亮条数(能量积累→丝增多, 放电后→消退); smoothstep边缘
            // 防阈上/阈下硬切换造成整球忽明忽暗(act是泊松锯齿#14861实测)。
            // steady=act/BOLT_DUR≈0.7×事件率λ(τ=2s), 0.85系数使 blink/强度在
            // 全区间不饱和(#14875: blink/chargeT差异被旧clamp顶平)
            float visF = clamp(steady * 0.85, 0.0, 1.0);
            float lit = smoothstep(visF, visF - 0.42, ltHashF(s + 9.1));
            if(lit <= 0.01) continue;
            // 起点方位: 均匀分布+随机偏移+缓慢漂移(防哈希相关成平行线#14855)
            float a0 = float(c) / float(nf) * 6.2831853
                     + (ltHashF(s) - 0.5) * 0.42
                     + uTime * (0.09 + 0.11 * ltHashF(s + 5.0));
            float2 d0 = float2(cos(a0), sin(a0));
            float2 st = d0 * ballR * 1.12;                       // 电极球面上的起点
            // 终点: 空气中较快游走(方位+长度双调制)
            float wt = uTime * (1.4 + 1.8 * ltHashF(s + 11.0)) + s * 1.3;
            float dang = 0.45 * sin(wt) + 0.22 * sin(wt * 2.3 + s * 0.7);
            float ca = cos(dang), sa = sin(dang);
            float2 dE = float2(d0.x * ca - d0.y * sa, d0.x * sa + d0.y * ca);
            // 逐丝长度双重随机(pow偏短 → 多数短、少数长)+微时间调制: 尖端长短
            // 参差不齐(#14875), 上限tipMax远小于画布边 → 不会贴边成球壳
             float tl = min(ballR + 0.12 + (tipMax - ballR - 0.12) * pow(ltHashF(s + 17.0), 1.15)
                              * (0.55 + 0.95 * ltHashF(s + 41.0))
                              * (0.94 + 0.12 * sin(wt * 0.55 + s)), tipMax);
             float2 en = dE * tl;                                 // 空气中的终点
             float jseed = s + ltHashF(tq * 1.37 + s * 0.11) * 63.0;
             float disp = tl * (0.11 + 0.10 * h) * (1.0 + 0.30 * pulse);   // 蛇形≈11~21%通道长(真实放电横向摆幅)
             float fbri = 0.40 + 0.60 * ltHashF(s + 3.0);                  // 逐丝随机亮度(防全饱和白)
             int mb = (ltHashF(s + 55.0) < 0.34) ? 4 : 0;        // 部分主丝带级联分叉,多数无叉细丝
             // 线宽下限抬高(#14879实测: RT显示缩放0.84下 ~2px丝被量化成虚线段)
             float thick = (mb > 0 ? max(4.6, 6.0 * fbri) : max(3.6, 4.8 * fbri)) / Rpx;
             float hotA = 0.0, coreA = 0.0, glowA = 0.0, flareA = 0.0, rootA = 0.0;
             ltBundle(p, st, en, disp, thick, jseed, 0.0, 0.42,
                      bAmt, 0.34, mb, flareUv, hotA, coreA, glowA, flareA, rootA);
            // 亮度: 低活动量时既少丝又暗(#14875实测旧底座0.55让 chg40 与 chg10 聚合
            // 亮度几乎相同) — 底座降到0.30, steady增益抬到1.25, 并降acc倍率2.4→1.9
            // 保持中等过电压(S=500/blink=3)观感与已认可版本一致
            float bri = (0.30 + 1.25 * clamp(steady, 0.0, 1.6) + pulse * 0.7) * fbri
                      * clamp(0.6 + 0.4 * energy, 0.0, 1.0) * coronaScale;
            float cov = clamp(coreA * 0.9 + glowA * 0.5 + hotA * 1.2, 0.0, 1.5) * lit;
            dens += cov;
            float3 fc = lerp(glowC, coreC, clamp(coreA / max(coreA + glowA, 1e-4), 0.0, 1.0));
            fc = lerp(fc, float3(1.0, 0.97, 0.95), hotA * 0.6);
            acc += fc * cov * bri * 1.9;
            // 根部电晕(特斯拉喷流起点在电极球壳上成簇 → 最亮处): 按条数归一,
            // 数十条在同一处叠加不再撑出一个20px死白盘(#14861实测)
            float rcov = clamp(rootA, 0.0, 1.2) * lit * (6.0 / max(float(nf), 1.0));
            dens += rcov * 0.5;
            acc += lerp(PAL_TIP, coreC, 0.3) * rcov * bri * 0.6;
            // 空气中终点微弱余辉(#14852: 无外层球壳, 丝端不聚成亮圈)
            float tcov = clamp(flareA, 0.0, 1.6) * lit;
            dens += tcov * 0.4;
            acc += lerp(glowC, PAL_TIP, 0.35) * tcov * bri * 1.0;
        }
    }

    // ---- 4) 正负电场贯通放电(#14853/#14861): 特斯拉式丛状细丝束 ----
    //     对称剖面(两端等宽等亮, 无起终点区别); 只在负极(S<0)绘制防双侧双线
    if(arcLife > 0.0 && S < 0.0){
        float2 endp = vFieldC.yz / Rpx;              // 伙伴位移px → UV
        float len = length(endp);
        if(len > 0.02 && r < len + 0.30){
            float fade = clamp(arcLife / FIELD_ARC_DUR, 0.0, 1.0);
            float aseed = seedN + len * 7.3 + ltHashF(floor(uTime * 20.0) + seedN) * 31.0;
            float2 tang = endp / max(len, 1e-4);
            float2 perp = float2(-tang.y, tang.x);
            float bAmt = clamp(0.78 + 0.22 * h, 0.0, 1.0);
            // 贯通条数收敛到少数长丝(#14855/#14857: 多条近直丝横排=平行直线/平行虚线)
            int ns = clamp((int)(1600.0 / Rpx), 3, 6);
            float flareUv = max(6.5 / Rpx, 1e-4);
            for(int j = 0; j < 6; j++){
                if(j >= ns) break;
                float js = aseed + float(j) * 23.71;
                float off = (float(j) - float(ns - 1) * 0.5) * len * 0.022;
                // 两端收敛(丛状喷流): 中段横向张开, 端部并拢
                float2 aa = tang * ballR * 0.6 + perp * off * 0.35;
                float2 bb2 = endp - tang * len * 0.05 - perp * off * 0.35;
                float hotA = 0.0, coreA = 0.0, glowA = 0.0, flareA = 0.0, rootA = 0.0;
                ltBundle(p, aa, bb2, len * (0.16 + 0.20 * h), max(5.0, 7.4 * ltHashF(js)) / Rpx,
                         js, 1.0, 1.0, bAmt, 0.36, 6, flareUv, hotA, coreA, glowA, flareA, rootA);
                // 回击亮度线性衰减(#14822实测旧 fade²+能量归零 使贯通弧几乎看不见)
                float bri = fade * (0.75 + 0.50 * ltHashF(js + 7.0));
                float cov = clamp(coreA * 0.9 + glowA * 0.6 + hotA * 1.4, 0.0, 1.8);
                dens += cov * fade;
                float3 fc = lerp(glowC, coreC, clamp(coreA / max(coreA + glowA, 1e-4), 0.0, 1.0));
                fc = lerp(fc, float3(1.0, 0.98, 0.94), hotA * 0.75);
                acc += fc * cov * bri * 2.8;
                // 两端电极辉光对称(#14853: 无起终点区别 → 本端电晕与对端余辉同权重合并)
                float ecov = clamp(rootA + flareA * 2.4, 0.0, 1.8) * fade;
                dens += ecov * 0.55;
                acc += lerp(PAL_TIP, float3(1.0, 1.0, 1.0), 0.4) * ecov * bri * 2.2;
            }
        }
    }

    if(dens < 0.012){ alpha = 0.0; rgb = float3(0.0, 0.0, 0.0); return; }
    float edge = 1.0 - smoothstep(0.975, 1.0, r);   // 仅画布最外缘羽化(#14861: 无圆形包围壳)
    dens *= edge;
    acc *= edge;
    // 加色混合(SRC_ALPHA,ONE): out=rgb×alpha → alpha作形状遮罩, rgb带全部强度
    // 软饱和(#14861: min()硬钳把高亮区整体clip成纯白团) — 超过1的部分压缩, 保留紫/粉色相
    float3 toned = acc * (0.75 + 0.8 * brightK);
    rgb = toned / (1.0 + max(toned - 1.0, 0.0) * 0.55);
    alpha = clamp(dens * 2.5, 0.0, 1.0);
}
