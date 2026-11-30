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

#define FIELD_BOLT_DUR_MIN 0.5    // (#14936风主令)单电场单次放电持续下限(s)
#define FIELD_BOLT_DUR_MAX 8.0    // — 上限(s); 逐事件随机(旧固定0.22s"持续时间太短")
#define FIELD_PULSE_DUR 0.35      // 活动量冲击基准时长(s) — 与 physics/species/field.hlsl 同值
#define FIELD_ARC_DUR  0.20       // 贯通电弧时长(s) — 与 physics/species/field.hlsl 同值(#14902暂定0.2s)
#define FIELD_MORPH_R1 8.5        // (#14966+风主"曲线变化速度x10")电离线弯曲演化速率1(rad/s)
#define FIELD_MORPH_R2 13.5       // — 速率2(两频叠加=不规则柔摆, 非整条同步摆动)
#define FIELD_BEND_AMP 1.0        // (#14979风主令)"波幅再x2"(旧0.5太平坦) — 横向偏移幅度系数
#define FIELD_BEND_WL  1.32       // — "波长x0.66"(旧2.0): 沿程空间频率变密(微抖/蜿蜒/演化波)
#define FIELD_WALK_D   0.35       // — (#14979参考图闪电1/2)折角间距≈通道长2~3% ⇒ 游走**去相关**
                                  //   (旧0.93相关长度≈58%通道长=几条大弧, 读作"太平坦")
#define FIELD_WALK_S   0.5        // — 游走步长幅度: 逐步横向增量≈1.4%通道长(参考图局部摆幅中位1.3%)
#define FIELD_TRUNK_N  32         // — (#14979)贯通弧主径段数(=3%通道长/段, 配参考图折角间距);
                                  //   分支密度相应下调保每像素成本

float ltHashF(float n){
    // 大seed(rnd()*1e5)直入sin会因float32精度输出彼此相关 → 多条丝角度趋同
    // =平行直线(#14855); 先frac混叠去相关再sin哈希
    n = frac(n * 0.1031) * 913.0 + frac(n * 0.0071) * 37.0;
    return frac(sin(n * 0.0673) * 43758.5453);
}

// 蜿蜒路径(整条正弦弓形=「弯曲过于刻意」已删): 不规则随机游走(步长小, 前向
// 衰减0.80 → 游走有惯性不碎) + 极小高频微抖 + 少数丝一处折角(kink)模拟真实
// 放电方向突变; 总横向偏移约±5%通道长度。a→b, pts[0..N]。
// (#14966风主令)tm=演化时钟(s): 静态哈希路径读作"静态曲线" → 叠加两频沿程正弦
// 演化项(空间频率/相位/幅值按线自身种子固定, 时间相位低速推进), 整条线连续柔摆;
// 端点仍锚定电极, 分支挂在主径pts[]上随之同步弯折。
void ltPathF(float2 a, float2 b, float disp, float seedN, float tm, int N, inout float2 pts[33]){
    float2 dv = b - a;
    float ln = max(length(dv), 1e-5);
    float2 dir = dv / ln;
    float2 pr = float2(-dir.y, dir.x);
    disp *= FIELD_BEND_AMP;   // (#14979)幅度×2基(游走/微抖/蜿蜒/折角/演化同基)
    float ph = ltHashF(seedN + 3.3) * 6.2831853;
    // 低频大尺度蜿蜒(随机幅值+随机周期): (#14979参考图)主通道包络来回摆动达通道长
    // ±8~16%, 旧系数0.18~0.48只给±2~4% ⇒ "太平坦"
    float swA = disp * (0.45 + 0.55 * ltHashF(seedN + 61.0));
    float swP = (1.7 + 2.6 * ltHashF(seedN + 79.0)) / FIELD_BEND_WL;   // (#14979)波长×0.66
    float kOn = ltHashF(seedN + 9.3) * float(N) / max(float(N), 1);   // 折角起点t
    // 折角: 真实闪电以连续急转为主(#14979参考图>20°方向突变每100px达15~50个),
    // 概率/幅值较#14861回升
    float kAmp = (ltHashF(seedN + 13.1) < 0.40 ? disp * 0.40 : 0.0)
               * (ltHashF(seedN + 23.7) < 0.5 ? -1.0 : 1.0);
    // (#14966)演化项: 幅值按disp的0.12~0.30随机(#14979幅度基下≈2~3%通道长, 仍在
    // #14948自交环路区之外); 两频正弦叠加使每条线连续柔摆
    float mAmp = disp * (0.12 + 0.18 * ltHashF(seedN + 503.0));
    float mPh1 = ltHashF(seedN + 411.0) * 6.2831853;
    float mPh2 = ltHashF(seedN + 433.0) * 6.2831853;
    float mSp1 = (1.0 + 2.0 * ltHashF(seedN + 457.0)) / FIELD_BEND_WL;   // (#14967)波长x2
    float mSp2 = (2.0 + 4.0 * ltHashF(seedN + 479.0)) / FIELD_BEND_WL;   // —
    float acc = 0.0;
    for(int i = 0; i <= N; i++){
        float t = float(i) / max(float(N), 1);
        acc = acc * FIELD_WALK_D + (ltHashF(seedN + float(i) * 7.13) - 0.5) * disp * FIELD_WALK_S;
        float micro = sin(ph + t * 11.0 / FIELD_BEND_WL + tm * FIELD_MORPH_R1 * 0.6) * disp * 0.055;
        float swoop = swA * sin(ph * 1.7 + t * swP + tm * FIELD_MORPH_R2 * 0.4);
        float morph = mAmp * (sin(mPh1 + t * mSp1 * 6.2831853 + tm * FIELD_MORPH_R1) * 0.75
                              + sin(mPh2 + t * mSp2 * 6.2831853 + tm * FIELD_MORPH_R2) * 0.45);
        pts[i] = a + dv * t + pr * (acc + micro + swoop + morph + kAmp * saturate(t - kOn));
    }
    pts[0] = a; pts[N] = b;   // 端点锚定(起点在电极面/终点或伙伴电极)
}

// 折线发光覆盖累积: sdSegmentTaper归一化距离(d=1 ≡ 线宽边缘) → (hot, core, glow)
// ra/rb=起/止端半宽(UV); sym>0.5=对称剖面; fadeTip=沿程亮度衰减(特斯拉根亮端淡);
// knots=沿程亮度结(参考图闪电2: 亮段与暗段交替, 同一形态基线内稳定)
// (#14979风主令"两端直角方头→圆头")① 对称剖面带**端部收尖包络** env=0.16+0.84sin(fπ):
//   旧0.55+0.45sin(fπ)端部仍达满宽55%(9~16px粗 stump 直冲电极) → 读作方头; 参考图通道两端
//   收尖成1~2px针状。② dN 并入端点**圆形SDF**(半径=该端实际半宽) → 端帽严格半球,
//   sdSegmentTaper的h截断只保证胶囊端, 但多段并集在端点附近被smin2抹平会再显棱角。
float3 ltLineGlow(float2 p, float2 pts[33], int N, float ra, float rb, float sym,
                  float fadeTip, float seedN){
    float dN = 1e5;
    float covW = 0.0;
    float envE = (sym > 0.5) ? 0.16 : 1.0;      // 端部宽度系数(贯通弧两端收尖成针)
    for(int i = 0; i < N; i++){
        float f = float(i) / float(N);
        float w = lerp(ra, rb, f) * ((sym > 0.5) ? (envE + (1.0 - envE) * sin(f * 3.14159265)) : 1.0);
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
    // 端点圆帽并入(半径=端部实际半宽): 保证半球形端头, 无平截棱角(#14979)
    float c0 = max(ra * envE, 1e-4);
    float cN = max(rb * envE, 1e-4);
    float dc0 = length(p - pts[0]) / c0;
    float dcN = length(p - pts[N]) / cN;
    dN = min(dN, min(dc0, dcN));
    float knA = 0.76 + 0.24 * ltHashF(seedN);
    float knB = 0.76 + 0.24 * ltHashF(seedN + float(N) * 2.71);
    covW = max(covW, knA * exp(-dc0 * dc0 * 1.5) + 0.42 * exp(-dc0 * dc0 * 2.4));
    covW = max(covW, fadeTip * (knB * exp(-dcN * dcN * 1.5) + 0.42 * exp(-dcN * dcN * 2.4)));
    // (#14979风主令"无辉光")双尺度晕: 旧单尺度 exp(-d*0.85)*0.20 在半宽外迅速归零;
    // 参考图通道有可见宽晕(核心外3~6倍半宽) → 近晕+远晕叠加
    return float3(exp(-dN * dN * 12.0),
                  exp(-dN * dN * 1.8) * covW,
                  (exp(-dN * dN * 0.5) * 0.42 + exp(-dN * 0.30) * 0.22) * covW);
}

// 电离丝束(#14861特斯拉喷流): 主干段数由调用方给(#14979: 贯通弧=FIELD_TRUNK_N 32段配参考图
// 折角间距≈3%通道长, 单电场丝仍24段) + 靠根扇形分支(8段, ≤maxBranch) + 子分支一级(6段);
// rootA=根部电晕累积(球壳起点成簇处最亮), flareA=末端微弱余辉。
void ltBundle(float2 p, float2 a, float2 b, float disp, float thickUV, float seedN,
              float sym, float fadeTip, float branchAmt, float branchLenF, int maxBranch,
              float flareUv, float tm, int trunkN, inout float hotA, inout float coreA,
              inout float glowA, inout float flareA, inout float rootA){
    int N = clamp(trunkN, 8, 32);   // pts[33] 上限
    float2 pts[33];
    ltPathF(a, b, disp, seedN, tm, N, pts);
    float3 hg = ltLineGlow(p, pts, N, thickUV, thickUV * 0.38, sym, fadeTip, seedN);
    hotA += hg.x; coreA += hg.y; glowA += hg.z;
    float2 dvR = p - a;                                   // 根部电晕(喷流起点)
    rootA += exp(-dot(dvR, dvR) / max(flareUv * flareUv * 1.7, 1e-6));
    float2 dvT = p - pts[N];                              // 空气中末端余辉(淡)
    flareA += exp(-dot(dvT, dvT) / max(flareUv * flareUv, 1e-6)) * 0.4;

    // (#14948风主令)分支数逐事件随机2~maxBranch(旧=branchAmt*5固定条数, 贯通侧还被
    // 闪烁频率门控成0 ⇒ "没有分支"); 弱场按branchAmt比例收缩
    int nb = clamp((int)(branchAmt * (2.0 + 8.0 * ltHashF(seedN + 311.0)) + 0.5), 0, maxBranch);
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
        ltPathF(bs, bs + bd * blen, disp * 0.45, seedN + 100.0 + float(bi) * 17.3, tm, 8, bp);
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
            ltPathF(s2, s2 + d2 * blen * 0.55, disp * 0.34, seedN + 200.0 + float(bi) * 13.1, tm, 6, sp);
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

    float steady = clamp(act / FIELD_PULSE_DUR, 0.0, 3.5);       // 新act模型不再顶到1.2(#14875)
    float pulse = clamp((act - FIELD_PULSE_DUR) / (FIELD_PULSE_DUR * 1.4), 0.0, 1.0);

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
        // (#14904)本体=「用户色×透明度」与背景lerp的球体: 预乘贡献=覆盖×着色×透明度,
        // 着色上限1(球缘limb提亮)。旧式(cov*0.42+limb*0.55)*aBody*1.5只给0.63×色而
        // 遮罩恒=aBody ⇒ 遮掉的背景多于补上的色 → 亮背景上偏黑且高alpha反而更暗。
        accB += bodyC * clamp(cov * (0.92 + limb * 1.10), 0.0, 1.0) * aBody;
    }

    // ---- 2) 电极核辉光(储能化身: 小而亮的粉白核, 无环带) ----
    // (#14904风主令)核辉光属**粒子本体**, 必须同样受「自定义颜色」透明度控制:
    // 旧不受aBody门控 → 透明度=0时中心仍有一坨亮球 = "透明通道完全无法控制透明度"。
    float cr = max(ballR * 0.50, 1e-4);                   // 电极核小而亮(#14879实测核团过大抢掉丝束)
    float eg = exp(-r * r / (cr * cr)) * energy * aBody;
    float egain = min(steady, 1.6);                       // 核辉光封顶: 与数十条丝根部叠加不再糊成死白团
    densG += eg * egain;
    accG += lerp(tipC, coreC, 0.40) * eg * egain * (0.6 + 0.4 * pulse) * 0.9;

    // ---- 3) 单电场电离丝束: 事件序列驱动(#14899一次闪烁=一条线, #14936持续0.5~8s随机) ----
    // λ = 闪烁频率×过电压门控×能量可得; 事件m的时刻 T_m=(m+hash(m))/λ, 各自存活
    // D_m∈[0.5,8]s → 同屏丝数≈λ×E[D]; 起点在电极球壳上缓慢漂移(#14901),
    // 终点在空气中较快游走(#14852)。贯通期(arcLife>0)电晕全灭: 只保留双方连线
    // 连续电离(#14904)。
    float arcLife = vFieldB.z;
    // (#14904风主令)异性贯通放电期间**抑制单电场电离线**(单击放电), 只保留双方
    // 连线连续电离; 天气闪电因此靠贯通通道(#14853两端等亮+加粗提亮)可见。
    float coronaScale = (arcLife > 0.0) ? 0.0 : 1.0;
    float reach = clamp((k - 1.0) / 2.0, 0.0, 1.0);              // 过电压越强通道越长
    float tipMax = clamp(0.46 + 0.42 * reach, ballR + 0.18, 0.86);
    float pGate = clamp((k - 1.0) * 2.0, 0.0, 1.0);   // #14904: k>1接近满速, 与CS侧同式
                                                       // (旧(k-1)/(k+1)使实际频率仅参数1/3)
    float blinkHz = max(vFieldC.x, 0.0);                         // VS实时传emitters[].velParams.w
    float lam = blinkHz * pGate * clamp(energy * 3.0, 0.0, 1.0); // 能量枯竭→不再新闪
    if(lam > 0.02 && arcLife <= 0.0 && r < tipMax + 0.22){
        float mHi = floor(uTime * lam);
        // (#14936风主令)单次放电持续 D_m = 0.5~8s 逐事件随机(旧固定0.22s"持续时间太短");
        // 存活窗按最长时长回溯 → 同屏并存丝数≈λ×E[D](默认λ=2 ≈8条), 放电与充能平衡时
        // 电离亮线永不消失(#14852)。索引窗截到12条(λ很大时最老的长命线被裁, 密度归一
        // 使观感一致, 保FS每像素成本界)。
        float mLo = floor((uTime - FIELD_BOLT_DUR_MAX) * lam);
        float bAmt = clamp(0.66 + 0.24 * h + 0.12 * (k - 1.0), 0.0, 1.0);
        float flareUv = 6.5 / Rpx;
        // 并存丝数按实际并发(λ×E[D]=4.25λ)归一亮度: 高λ时亮度不再线性堆叠而饱和,
        // 归一只按并发数(不按λ)→ blink↑ 观感单调升不平滑下降(#14936实测λ=12被过dim误导)
        float conc = min(lam * 4.25, 16.0);
        float densNorm = 1.0 / (1.0 + 0.25 * conc);
        for(int mi = 0; mi < 16; mi++){
            float m = mHi - float(mi);
            if(m < mLo) break;                                   // 只剩存活窗内的事件
            float s = seedN + m * 137.31;
            float Dm = FIELD_BOLT_DUR_MIN + (FIELD_BOLT_DUR_MAX - FIELD_BOLT_DUR_MIN) * ltHashF(s + 63.7);
            float Tm = (m + ltHashF(s + 79.7)) / lam;            // 该次闪烁时刻(泊松化)
            float age = uTime - Tm;
            if(age < 0.0 || age > Dm) continue;
            float vis = 1.0 - age / Dm;                          // 自身时长内缓慢余晖衰减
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
                     bAmt, 0.34, mb, flareUv, uTime, 24, hotA, coreA, glowA, flareA, rootA);
            // 一条线一次闪烁: 亮度=余晖衰减 + CS事件刚发生的冲击(pulse), 贯通期降半
            float bri = (0.55 + 0.85 * vis + pulse * 0.45) * fbri * coronaScale * densNorm;
            float cov = clamp(coreA * 0.9 + glowA * 1.1 + hotA * 1.2, 0.0, 1.8);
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


    // ---- 4) 正负电场贯通放电(#14853/#14861/#14956/#14948): 异性放电最大强度形态加强版 ----
    //     = **1条主线 + 随机2~10分支**的树状通道(细核: 屏幕全宽≈7-12px); 只在负极(S<0)
    //     绘制防双侧双线; 一次放电显示0.2s后随粒子销毁, 无回击。
    //     (#14948风主令)①旧主链28-44px + 端部13px核 ⇒ "太粗/起点更粗" → 细化收紧;
    //     ②旧形态每30Hz重播种 ⇒ 0.2s内换形读作"快速交替闪现几条不同的线" → 改按**放电
    //     事件**播种一次(arc起点量化), 全程形态恒定; ③分支不再受闪烁频率门控。
    if(arcLife > 0.0 && S < 0.0){
        // 画布p空间↔屏幕: 屏幕偏移 = p*(Rpx/2)(quad角点qo=±0.5, p=vUV*2-1) ⇒ 伙伴位移
        // 必须 ×2 换算到p空间, 否则贯通线只画出真实间距的一半(#14956实测症状"太短")。
        float2 endp = 2.0 * vFieldC.yz / Rpx;              // 伙伴位移px → UV
        float len = length(endp);
        if(len > 0.02 && r < len + 0.30){
            float fade = clamp(arcLife / FIELD_ARC_DUR, 0.0, 1.0);
            float fadeS = sqrt(fade);                     // 全0.2s保持电离态(缓衰减)
            // 事件级恒定种子: (uTime - arcAge)=本次放电起点时刻, 量化成事件键 ⇒ 同一
            // 次放电内分支布局/蜿蜒完全不变(旧floor(uTime*30)每33ms换一套形态)
            float evK = floor((uTime - (FIELD_ARC_DUR - arcLife)) * 4.0 + 0.5);
            float aseed = seedN + len * 7.3 + ltHashF(evK + seedN) * 31.0;
            float2 tang = endp / max(len, 1e-4);
            float2 perp = float2(-tang.y, tang.x);
            // (#14948风主令)闪烁频率=0(天气闪电) ⇒ **单一主线**且按最大强度形态加强版
            // (bAmt≈1 ⇒ 分支数随机2~10); 有闪频的面板电场对仍按双方强度和定主线数
            // (#14904: ≥8000才3条, 弱场=1条)
            float sumS = abs(S) + abs(vFieldC.w);
            float sf = saturate(sumS / 8000.0);
            float pairMode = step(0.05, blinkHz);
            int ns = (pairMode > 0.5) ? clamp(1 + (int)(2.0 * sf + 0.5), 1, 3) : 1;
            int maxBr = (ns == 1) ? 7 : 4;               // 分支树密度(主径32段后成本与旧24段10支相当)
            float bAmt = (pairMode > 0.5) ? clamp(0.35 + 0.65 * sf, 0.0, 1.0)
                                          : clamp(0.75 + 0.25 * h, 0.0, 1.0);
            float flareUv = max(5.0 / Rpx, 1e-4);         // 端部核收紧(旧13/7 → "起点更粗"+气泡)
            for(int j = 0; j < 3; j++){
                if(j >= ns) break;
                float js = aseed + float(j) * 23.71;
                float off = (float(j) - float(ns - 1) * 0.5) * len * 0.030;
                // 两端收敛: 中段横向张开, 端部并拢到电极
                float2 aa = tang * ballR * 0.6 + perp * off * 0.35;
                float2 bb2 = endp - tang * len * 0.05 - perp * off * 0.35;
                float hotA = 0.0, coreA = 0.0, glowA = 0.0, flareA = 0.0, rootA = 0.0;
                // (#14948实测标定)旧 disp=14-32%通道长 ⇒ 主径自交成多边形环路(线框感);
                // 真实云地闪横向摆幅≈5~12%长 → 细密锯齿不回头。线宽按截图量测定标:
                // p空间值≡屏幕全宽px, 旧28-44"太粗", 7-12仅≈3px亮核(线框), 取9-16px
                // (#14966)贯通弧寿命仅0.2s(#14902) ⇒ 演化时钟再推进1.6×, 使该窗口内
                // 相位程≈2.7/4.3rad(通道全程可见蜿蜒流动); 单电场丝用基准速率
                ltBundle(p, aa, bb2, len * (0.05 + 0.07 * h), max(9.0, 16.0 * ltHashF(js)) / Rpx,
                         js, 1.0, 1.0, bAmt, 0.40, maxBr, flareUv, uTime * 1.6, FIELD_TRUNK_N,
                         hotA, coreA, glowA, flareA, rootA);
                float bri = fadeS * (1.00 + 0.45 * ltHashF(js + 7.0));
                // 辉光加权抬高(旧glow*0.6 ⇒ 只见1-3px亮线"线框", 无电离光晕; #14979抬到3.0)
                float cov = clamp(coreA * 0.9 + glowA * 3.0 + hotA * 1.4, 0.0, 3.2);
                densG += cov * fadeS;
                float3 fc = lerp(glowC, coreC, clamp(coreA / max(coreA + glowA, 1e-4), 0.0, 1.0));
                fc = lerp(fc, hotW, hotA * 0.85);
                accG += fc * cov * bri * 3.2;             // 提亮(须一眼可见, 与光晕协同)
                // 两端电极辉光对称(#14853: 无起终点区别 → 本端电晕与对端余辉同权重合并)
                float ecov = clamp(rootA * 0.8 + flareA * 1.2, 0.0, 1.4) * fadeS;
                densG += ecov * 0.4;
                accG += lerp(tipC, float3(1.0, 1.0, 1.0), 0.5) * ecov * bri * 1.5;
            }
        }
    }

    // 混合语义(#14904根因): sv7只在 billboard Pass 2b 绘制 = blend(SRC_ALPHA,ONE),
    // RGB与A同式累加; 粒子RT(unorm8)再以(ONE,INV_SRC_ALPHA)预乘over合成到场景 ⇒
    //   场景 = bg×(1-Σalpha) + Σ(rgb×alpha)
    // 所以 alpha 是"遮掉多少背景", rgb×alpha 是"补上多少光"。旧把 densG/densB 覆盖度
    // 计入 alpha(shapeG*briGain+shapeB*aBody) → 遮光多于补光, 亮背景上球体与辉光都
    // 偏黑且透明度越低越黑(实测 alpha0.1 球内均亮188 vs 球外420)。现令
    // alpha = 各通道最大实际贡献(最小必要遮罩), rgb = 贡献/alpha ⇒ rgb≤1不饱和,
    // 背景只被"光本身"替换: 弱场=几乎纯加亮, 强场=饱和白。
    float edge = 1.0 - smoothstep(0.975, 1.0, r);   // 仅画布最外缘羽化(#14861: 无圆形包围壳)
    float3 add = (accG * briGain + accB) * edge;             // 期望加色贡献(亮度只作用电离)
    float3 addS = add / (1.0 + max(add - 1.0, 0.0) * 0.55); // 软饱和保色相(#14861)
    // 遮罩两级: 电离发光=最小必要遮罩(=其自身亮度, 纯加亮不多遮);
    // 本体球=**标准alpha混合**(覆盖×透明度) ⇒ α=1完全替换背景为球色, α=0完全透出背景。
    float covIon = clamp(max(addS.r, max(addS.g, addS.b)), 0.0, 1.0);
    float covBody = clamp(densB, 0.0, 1.0) * aBody;
    float cov = clamp(max(covIon, covBody), 0.0, 1.0) * edge;
    if(cov < 0.012){ alpha = 0.0; rgb = float3(0.0, 0.0, 0.0); return; }
    rgb = addS / max(cov, 1e-4);   // cov≥各通道 ⇒ rgb≤1(unorm RT不被饱和截断)
    alpha = cov;
}
