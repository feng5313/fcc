// ============================================================================
// [bb_fn_efield.hlsl] 流光·电场(sv7, #2919) — 空气电离放电辉光
// quad = 影响范围画布(半宽px=vBillRs); 粒子本体(超导体)默认不显示。
// 单电场(#14852): 电晕辉光球 + 「壳上慢漂移起点 ↔ 空气快游走终点」小幅跳动
//   电离亮线 — CS活动量(extra2.y)驱动, 放电与自动充电动态平衡时亮线永不消失;
// 正负电场(#14853): 贯通电弧对称线宽剖面(两端细中间粗, 无起终点区别),
//   只在负极粒子绘制避免双侧双线。
// 分形电弧核沿用原闪电渲染算法(中点位移+分支)。
// ============================================================================

#define FIELD_BOLT_DUR 0.22   // 电离活动量基准时长(s) — 与 physics/species/field.hlsl 同值
#define FIELD_ARC_DUR  0.30   // 贯通电弧时长(s) — 同上

float ltHashF(float n){
    // 大seed(rnd()*1e5)直入sin会因float32精度输出彼此相关 → 多条丝角度趋同
    // =平行直线(#14855); 先frac混叠去相关再sin哈希
    n = frac(n * 0.1031) * 913.0 + frac(n * 0.0071) * 37.0;
    return frac(sin(n * 0.0673) * 43758.5453);
}

// 分形电弧: a→b (UV域[-1,1]) 中点位移主干 + 分支
// thickMul=线宽倍率, disp0=抖动幅度(UV), branchProb=0~1
// sym>0.5=对称剖面(两端细中间粗); 否则先导剖面(起点粗, 单电场电晕丝)
float3 ltBoltFrac(float2 p, float2 a, float2 b, float thickMul, float disp0,
                  float branchProb, float seedN, float sym){
    const int N = 16;
    float2 pts[17];
    pts[0] = a; pts[N] = b;
    float disp = disp0;
    for(int level = 0; level < 4; level++){
        int step = N >> level;
        int halfStep = step >> 1;
        for(int i = 0; i < N; i += step){
            float2 s0 = pts[i], s1 = pts[i + step];
            float2 mid = 0.5 * (s0 + s1);
            float2 d = s1 - s0;
            float len = max(length(d), 1e-5);
            float2 nrm = float2(-d.y, d.x) / len;
            float hh = ltHashF(seedN + float(level) * 17.13 + float(i) * 3.71);
            pts[i + halfStep] = mid + nrm * ((hh - 0.5) * 2.0 * disp);
        }
        disp *= 0.5;
    }
    float dRaw = 1e5, dNorm = 1e5;
    for(int i = 0; i < N; i++){
        float frc = float(i) / float(N);
        float prof = (sym > 0.5) ? (0.42 + 0.58 * sin(frc * 3.14159265))
                                 : lerp(1.0, 0.55, pow(frc, 0.75));
        float thick = max(0.07 * thickMul * prof, 6.0 / max(vBillRs, 1.0));   // ≥6px防欠采样断点
        float d = sdSegment2(p, pts[i], pts[i + 1]);
        dRaw = min(dRaw, d);
        dNorm = smin2(dNorm, d / max(thick, 1e-4), 0.12);
    }
    // 分支: 最多3条 ×6段 (空气电离通道分叉)
    int nBranch = clamp((int)(branchProb * 4.0 + 0.5), 0, 3);
    const int BN = 6;
    for(int bb = 0; bb < 3; bb++){
        if(bb >= nBranch) break;
        float hb = ltHashF(seedN + 71.0 + float(bb) * 13.7);
        if(hb > branchProb) continue;
        int idx = clamp(2 + (int)(ltHashF(seedN + 5.0 + float(bb) * 9.1) * (N - 4)), 1, N - 1);
        float2 bStart = pts[idx];
        float2 tang = normalize(pts[min(idx + 1, N)] - pts[max(idx - 1, 0)] + float2(1e-4, 1e-4));
        float ang = (ltHashF(seedN + 21.0 + float(bb) * 7.3) - 0.5) * 1.55;
        float ca = cos(ang), sa = sin(ang);
        float2 bDir = float2(tang.x * ca - tang.y * sa, tang.x * sa + tang.y * ca);
        float trunkLen = length(b - a);
        float2 bEnd = bStart + bDir * trunkLen * (0.16 + 0.20 * ltHashF(seedN + 33.0 + float(bb)));
        float2 bp[7];
        bp[0] = bStart; bp[BN] = bEnd;
        float bdisp = disp0 * 0.35;
        for(int level = 0; level < 3; level++){
            int step = BN >> level;
            int halfStep = step >> 1;
            for(int i = 0; i < BN; i += step){
                float2 s0 = bp[i], s1 = bp[i + step];
                float2 mid = 0.5 * (s0 + s1);
                float2 d = s1 - s0;
                float len = max(length(d), 1e-5);
                float2 nrm = float2(-d.y, d.x) / len;
                float hh = ltHashF(seedN + 100.0 + float(bb) * 20.0 + float(level) * 8.0 + float(i));
                bp[i + halfStep] = mid + nrm * ((hh - 0.5) * 2.0 * bdisp);
            }
            bdisp *= 0.5;
        }
        for(int i = 0; i < BN; i++){
            float frcB = float(i) / float(BN);
            float profB = (sym > 0.5) ? (0.42 + 0.58 * sin(frcB * 3.14159265))
                                      : lerp(1.0, 0.22, pow(frcB, 0.65));
            float thick = max(0.030 * thickMul * 0.6 * profB, 2.4 / max(vBillRs, 1.0));
            float d = sdSegment2(p, bp[i], bp[i + 1]);
            dRaw = min(dRaw, d);
            dNorm = smin2(dNorm, d / max(thick, 1e-4), 0.10);
        }
    }
    // 热芯 = 5px 直径 (UV半宽 = 2.5/quad半宽px)
    float pxUV = 2.5 / max(vBillRs, 1.0);
    float hot = 1.0 - smoothstep(0.0, pxUV, dRaw);
    float core = exp(-dNorm * dNorm * 1.6) * 1.50;
    float glow = exp(-dNorm * 0.55) * 0.22;   // 外晕大幅降低, 防散布像素噪点
    return float3(hot, core, glow);
}

void renderFieldIonization(inout float3 rgb, inout float alpha){
    float h = clamp(uFieldHumidity, 0.0, 1.0);
    float S = vFieldA.w;
    float energy = clamp(vFieldA.x, 0.0, 1.0);
    float act = max(vFieldA.y, 0.0);                  // CS活动量(慢衰减+事件抬升)
    float seedN = vFieldA.z;
    // 过电压比 k=|S|/Eb(h): Eb=300万伏/米×(1-0.55h) — k>1 才可电离
    float Eb = 300.0 * (1.0 - 0.55 * h);
    float k = abs(S) / max(Eb, 1.0);
    float branchProb = clamp(0.25 + 0.45 * h + 0.15 * (k - 1.0), 0.0, 1.0);
    float brightK = clamp(uTypeVfx[4].w, 0.0, 1.0);   // 面板亮度(发光变体同源)
    float2 p = vUV * 2.0 - 1.0;                       // [-1,1], |p|=1 ≡ 影响范围画布边
    float r = length(p);

    float3 colCore = max(vColor.rgb, float3(0.35, 0.55, 1.0));
    float3 colGlow = (length(uLtGlow) > 0.01) ? uLtGlow : float3(0.42, 0.62, 1.0);

    float dens = 0.0;
    float3 acc = float3(0.0, 0.0, 0.0);

    float Rpx = max(vBillRs, 1.0);
    // 辉光球半径按"本域画布"(伙伴贯通展开前的半径)算成像素值 — 贯通电弧展开画布
    // 时球壳像素尺寸不跟着变大; 本体直径px×1.4与本域22%取大
    float rsBase = (vFieldC.w > 1.0) ? vFieldC.w : Rpx;
    float ballPx = clamp(max(vFieldB.x * 1.4, rsBase * 0.22), 8.0, rsBase * 0.62);
    float ballR = ballPx / Rpx;

    // 活动量 → 常态亮度 + 事件脉冲(单次电离抬升 act>BOLT_DUR)
    float steady = clamp(act / FIELD_BOLT_DUR, 0.0, 1.4);
    float pulse = clamp((act - FIELD_BOLT_DUR) / (FIELD_BOLT_DUR * 1.2), 0.0, 1.0);

    // ---- 1) 电离子球/静电球/电辉光球: 球壳辉光 + 内核(储能的可见化身) ----
    float ballVis = energy * (0.35 + 0.65 * steady);
    if(ballVis > 0.002){
        float rimW = max(5.0 / Rpx, 0.014);                        // 壳层宽≥5px防断续圆环
        float disc = smoothstep(ballR + rimW, ballR - ballR * 0.9, r);   // 球内填充(软边)
        float innerG = exp(-r * r / max(ballR * ballR, 1e-4) * 2.2);     // 内核辉光
        float dr = (r - ballR) / rimW;
        float rim = exp(-dr * dr);                                   // 壳层亮环(连续)
        float bb = (disc * 0.55 + innerG * 0.35 + rim * (0.75 + 0.4 * pulse)) * ballVis;
        dens += bb;
        acc += lerp(colGlow, colCore, 0.35) * bb * 1.8;
    }

    // ---- 2) 单电场电离亮线(#14852): 壳上慢漂移起点 ↔ 空气快游走终点 ----
    if(steady > 0.02 && energy > 0.0){
        float tq = floor(uTime * 9.0);              // ~9Hz 形态小幅跳变(非随机闪现)
        float reach = clamp((k - 1.0) / 2.0, 0.0, 1.0);   // 过电压越强通道越长
        for(int c = 0; c < 4; c++){
            float s = seedN + float(c) * 37.71;
            // 4条丝均匀分布球壳四周(±0.45rad随机偏移)+缓慢漂移 — 纯随机角度
            // 在哈希相关时会挤向同方向=平行直线(#14855)
            float a0 = float(c) * 1.5707963 + (ltHashF(s) - 0.5) * 0.9
                     + uTime * (0.14 + 0.12 * ltHashF(s + 5.0));
            float2 d0 = float2(cos(a0), sin(a0));           // 起点方位(缓慢漂移)
            float2 st = d0 * ballR;                          // 电场球壳上的起点
            float wt = uTime * (1.6 + 1.4 * ltHashF(s + 11.0)) + s * 1.3;
            float dang = 0.34 * sin(wt) + 0.16 * sin(wt * 2.7 + s * 0.5);
            float ca = cos(dang), sa = sin(dang);
            float2 dE = float2(d0.x * ca - d0.y * sa, d0.x * sa + d0.y * ca);
            float len = (0.34 + 0.30 * sin(wt * 0.8 + s) + 0.34 * reach
                         + 0.22 * pulse) * (1.0 - ballR);
            len = clamp(len, 0.05, 1.0 - ballR - 0.02);
            float2 en = st + dE * len;                       // 空气中的终点(快速游走)
            float jseed = s + ltHashF(tq * 1.37 + s * 0.11) * 63.0;
            // 抖动幅度与通道长度成比例 — 绝对UV幅度对短通道≈直线(#14855)
            float disp = len * (0.30 + 0.25 * h) * (1.0 + 0.6 * pulse);
            float3 hg = ltBoltFrac(p, st, en, 1.0 + 0.5 * h, disp,
                                   branchProb * 0.35, jseed, 0.0);
            float bri = (steady * (0.60 + 0.40 * energy) + pulse * 1.4) * 2.4;
            float d = hg.y * 1.35 + hg.z;
            d = max(d, hg.x * 1.85);
            d *= bri;
            dens += d;
            float3 bc = lerp(colGlow, colCore, clamp(hg.y / max(hg.y + hg.z, 1e-4), 0.0, 1.0));
            bc = lerp(bc, colCore * 1.25, hg.x * 0.65);
            acc += bc * d;
        }
    }

    // ---- 3) 正负电场贯通放电: 沿伙伴位移画对称电弧(损失全部能量, 更亮) ----
    // 只在负极(S<0)绘制 — 双侧同画会重叠成双线(#14853)
    float arcLife = vFieldB.z;
    if(arcLife > 0.0 && S < 0.0){
        float2 endp = vFieldC.yz / Rpx;             // 伙伴位移px → UV
        float len = length(endp);
        if(len > 0.02){
            float fade = clamp(arcLife / FIELD_ARC_DUR, 0.0, 1.0);
            // 20Hz 形态重随机 — 真实雷击回击的闪动脉动
            float aseed = seedN + len * 7.3 + ltHashF(floor(uTime * 20.0) + seedN) * 31.0;
            float3 hg = ltBoltFrac(p, float2(0.0, 0.0), endp, 1.4 + 0.6 * h,
                                   0.12 + 0.18 * h, min(1.0, branchProb + 0.3),
                                   aseed, 1.0);
            float d = hg.y * 1.7 + hg.z * 1.2;
            d = max(d, hg.x * 2.4);
            d *= fade * fade;
            float3 bc = lerp(colGlow, colCore * 1.15, clamp(hg.y / max(hg.y + hg.z, 1e-4), 0.0, 1.0));
            bc = lerp(bc, float3(1.0, 0.98, 0.92), hg.x * 0.7);
            dens += d;
            acc += bc * d * 2.6;
        }
    }

    if(dens < 0.010){ alpha = 0.0; rgb = float3(0.0, 0.0, 0.0); return; }
    // 出画布边缘柔化(影响域边界无硬切)
    float edge = 1.0 - smoothstep(0.92, 1.0, r);
    dens *= edge;
    acc *= edge;
    rgb = min(acc * (0.7 + 0.8 * brightK), float3(2.8, 2.8, 2.8));
    alpha = clamp(dens * (0.60 + 0.40 * brightK), 0.0, 1.0);
}
