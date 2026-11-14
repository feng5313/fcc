// ============================================================================
// cs_smoke_merge.hlsl — #2669 烟雾3D体积云 S2: 网格场演化(增量合并+平流+扩散+τ+交互)
//
// 每体素一线程: 场 = 旧场平流采样(风/升腾)·扩散·τ衰减 + S1增量×kIn稳态注入
// + 交互画笔stamp(正=驱散吹洞/负=生成增强, 云交互#2663同款语义)。
// 输出写Texture3D UAV(ping-pong), fs_smoke_march消费SRV。
// 稳态: 注入=kIn×增量/(1-衰減)≈驻留稳态密度 — 粒子驻留浓度恒定,
// 粒子离开τ衰减消散(τ语义同天空轨迹云)。
// (#2669实测) 旧场/增量全走UAV链: render阶段CS读SRV异常(PS读同SRV有值/
// CS读0, t49/t0均复现) — S1 u0写acc→S2 u0读acc/u2读旧场/u1写新场,
// 同context顺序dispatch的UAV读写全局内存一致(标准compute管线模式,
// 无需屏障); SRV采样改手动三线性(UAV无采样器)。
// ============================================================================
RWStructuredBuffer<uint4> smokeAcc : register(u0);   // S1增量L0全分辨率(定点)
RWStructuredBuffer<uint4> smokeAccLo : register(u3); // 十期L1半分辨率增量(大核splat; UAV读)
RWTexture3D<float4> srcT : register(u2);             // 旧场(当前ping; UAV读)
SamplerState sampF : register(s0);                 // linear+clamp(3D; 未用保留)

RWTexture3D<float4> dstT : register(u1);           // 新场(pong)

cbuffer SmokeCloudCB : register(b1) {
    float4 uGrid;    // xyz=体素数, w=unused
    float4 uDomain;  // xyz=域半尺寸px, w=dt
    float4 uInject;  // x=kIn注入系数, y=发射器数, z=vfxA密度, w=vfxB扩散
    float4 uEvolve;  // x=风Xpx/s, y=风Ypx/s, z=升腾px/s, w=交互画笔
    float4 uMouse;   // xy=未用(morph速度march端消费), z=本帧轨迹stamp数, w=动画钟s
    float4 uSun;     // xyz=太阳方向, w=强度
    float4 uSunCol;  // rgb=太阳色, w=dayF
    float4 uAmb;     // rgb=环境光, w=闪电
    float4 uMarch;   // x=噪声就绪, y=march步数, z=云组szHi(vfxD), w=volRT高
    float4 splats[32];    // #2669④轨迹stamp: xyz=球心世界px, w=半径px
    float4 uStampAmp[8];  // 32 stamp幅(4/float4; 正生成/负驱散; ∝划过间距)
    float4 uStampCol;     // rgb=生成色(当前变体自定义/经典色), w=未用
};

// 手动三线性采样(等价SampleLevel linear+clamp; UAV无采样器) — 显式8角。
// (#2669根修) 旧bz/by循环版c被by=1迭代覆盖(ca/cb同取i1.y行→返回src[y+1]),
// y方向恒偏置+1体素=F_new(v)=F_old(v+1)→场内容每帧向v−(世界底)搬运堆积v0。
float4 sampleSrc(float3 uvw) {
    float3 g = saturate(uvw) * uGrid.xyz - 0.5;
    int3 N = int3(uGrid.xyz);
    int3 i0 = clamp(int3(floor(g)), int3(0, 0, 0), N - 1);
    int3 i1 = min(i0 + 1, N - 1);
    float3 f = saturate(g - float3(i0));
    float4 a = lerp(srcT[int3(i0.x, i0.y, i0.z)], srcT[int3(i1.x, i0.y, i0.z)], f.x);
    float4 b = lerp(srcT[int3(i0.x, i1.y, i0.z)], srcT[int3(i1.x, i1.y, i0.z)], f.x);
    float4 c = lerp(srcT[int3(i0.x, i0.y, i1.z)], srcT[int3(i1.x, i0.y, i1.z)], f.x);
    float4 d = lerp(srcT[int3(i0.x, i1.y, i1.z)], srcT[int3(i1.x, i1.y, i1.z)], f.x);
    return lerp(lerp(a, b, f.y), lerp(c, d, f.y), f.z);
}

[numthreads(4, 4, 4)]
void CSMain(uint3 DTid : SV_DispatchThreadID) {
    float3 gridN = uGrid.xyz;
    if (any(DTid >= uint3(gridN))) return;
    float dt = max(uDomain.w, 0.001);
    float3 vox = (uDomain.xyz * 2.0) / gridN;   // 体素尺寸px
    float3 uvw = (float3(DTid) + 0.5) / gridN;
    // ── 平流回退采样(风+升腾) ── 半拉格朗日: v系=splat系(v=1=世界顶),
    // 世界+Y流动=内容向v+推进 → F_new(v)=F_old(v−flow·dt/域高) → uvwB=uvw−Δ
    // sv3雾气贴地: 竖向平流置零(风+升腾) — 薄雾带沿水面漂移不被上掀
    // (globalWindY>0×30s≈爬升180px=悬浮云堤根因)
    // sv5热汽: 横向风平流×0.25(柱内聚——全景风切把升柱撕成贴水散斑根因;
    // 粒子侧仍受风=柱体缓倾)
    float windK5 = (uMouse.y == 5.0) ? 0.08 : 1.0;
    float3 flow = float3(uEvolve.x * windK5,
                         (uMouse.y == 3.0) ? 0.0 : uEvolve.y + uEvolve.z, 0.0) * dt;
    float3 uvwB = uvw - flow / (uDomain.xyz * 2.0);
    float4 s0 = sampleSrc(uvwB);
    // ── 扩散: 6邻域低通(3D; 帧率无关k) ──
    float3 texel = 1.0 / gridN;
    float4 nb =
        sampleSrc(uvwB + float3(texel.x, 0, 0)) +
        sampleSrc(uvwB - float3(texel.x, 0, 0)) +
        sampleSrc(uvwB + float3(0, texel.y, 0)) +
        sampleSrc(uvwB - float3(0, texel.y, 0)) +
        sampleSrc(uvwB + float3(0, 0, texel.z)) +
        sampleSrc(uvwB - float3(0, 0, texel.z));
    float4 sm = (s0 * 2.0 + nb / 3.0) / 4.0;
    float dk = 1.0 - exp(-dt * 4.0);
    // 扩散分档(uMouse.y=变体索引): 云组(sv<5)0.10平滑场(#12623③暗部噪点
    // 根因=0.04几乎不扩散, 20px体素量化在低密度门限区=块状噪点; 形态学
    // 职责已在march端噪声链, 场=纯平滑coverage); 烟组0.16柱形沿运动方向糊
    float smoothK = (uMouse.y < 4.5) ? 0.10 : 0.16;
    float4 v = lerp(s0, sm, saturate(dk * smoothK));
    // ── τ衰减(残迹消散; rgb/a同因子=albedo守恒) ──
    // (#12902八⑥)τ 1.8→6.0s: 旧1.8s=交互烟带消散/驱散空洞恢复过快(滑条
    // 划完2s就没了), 改与粒子生长节奏(life 7-11s)同量级=带驻留可见;
    // 粒子烟=持续splat稳态不受影响, 仅残迹尾变长(烟迹自然残留)
    v *= exp(-dt / 6.0);
    // ── S1增量合并(kIn稳态注入) ──
    // sv3雾气增益0.5: 静态粒子每帧沉积→稳态v_ss=inc×kIn×gain×τ/dt,
    // gain=8时中心饱和1.35平顶(白色扁圆盘pancake根因); 0.5→v_ss≈0.18-0.85
    // 保留高斯剖面=柔软雾丘密度起伏
    uint idx = (DTid.z * uint(gridN.y) + DTid.y) * uint(gridN.x) + DTid.x;
    uint4 accU = smokeAcc[idx];
    float4 inc = float4(accU.x, accU.y, accU.z, accU.w) * (1.0 / 65535.0);
    // (#12902十①)L1半分辨率增量三线性上采样合并: 大核splat在低网格逐
    // 体素写入(无跳采=无点阵, 棋盘纹样根治), 低体素值=核值(非×8补偿),
    // 上采样插值直接恢复全场覆盖 — 与sampleSrc同式手动8角(UAV无采样器)
    {
        float3 NLf = ceil(gridN * 0.5);
        float3 p = (float3(DTid) + 0.5) * (NLf / gridN) - 0.5;
        int3 NL = int3(NLf);
        int3 i0 = clamp(int3(floor(p)), int3(0, 0, 0), NL - 1);
        int3 i1 = min(i0 + 1, NL - 1);
        float3 f = saturate(p - float3(i0));
        uint4 a = smokeAccLo[(uint(i0.z) * uint(NL.y) + uint(i0.y)) * uint(NL.x) + uint(i0.x)];
        uint4 b = smokeAccLo[(uint(i1.z) * uint(NL.y) + uint(i0.y)) * uint(NL.x) + uint(i0.x)];
        uint4 c = smokeAccLo[(uint(i0.z) * uint(NL.y) + uint(i1.y)) * uint(NL.x) + uint(i0.x)];
        uint4 d = smokeAccLo[(uint(i1.z) * uint(NL.y) + uint(i1.y)) * uint(NL.x) + uint(i0.x)];
        uint4 e = smokeAccLo[(uint(i0.z) * uint(NL.y) + uint(i0.y)) * uint(NL.x) + uint(i1.x)];
        uint4 g2 = smokeAccLo[(uint(i1.z) * uint(NL.y) + uint(i0.y)) * uint(NL.x) + uint(i1.x)];
        uint4 h = smokeAccLo[(uint(i0.z) * uint(NL.y) + uint(i1.y)) * uint(NL.x) + uint(i1.x)];
        uint4 i2 = smokeAccLo[(uint(i1.z) * uint(NL.y) + uint(i1.y)) * uint(NL.x) + uint(i1.x)];
        float4 fa = float4(a.x, a.y, a.z, a.w), fb = float4(b.x, b.y, b.z, b.w);
        float4 fc = float4(c.x, c.y, c.z, c.w), fd = float4(d.x, d.y, d.z, d.w);
        float4 fe = float4(e.x, e.y, e.z, e.w), fg = float4(g2.x, g2.y, g2.z, g2.w);
        float4 fh = float4(h.x, h.y, h.z, h.w), fi = float4(i2.x, i2.y, i2.z, i2.w);
        // (#12902十④)轴错位根修(#2697竖条纹): 十期首版把f.x配到z轴角对
        // (fa↔fb差z)、f.z配到x轴平面(x0↔x1) — f.x↔f.z互换, march沿z步进
        // 采样时x向插值权重错乱=x方向周期伪影(竖条纹, 生长薄场最显眼,
        // 十期/十③"毫无改善"根因)。正确: x对=a↔e/c↔h/b↔g2/d↔i2配f.x,
        // y对配f.y, z对(z0↔z1平面)配f.z
        float4 l0 = lerp(fa, fe, f.x);   // z0,y0行
        float4 l1 = lerp(fc, fh, f.x);   // z0,y1行
        float4 l2 = lerp(fb, fg, f.x);   // z1,y0行
        float4 l3 = lerp(fd, fi, f.x);   // z1,y1行
        inc += lerp(lerp(l0, l1, f.y), lerp(l2, l3, f.y), f.z)
             * (1.0 / 65535.0);
    }
    // 注入增益分档(#12791透明通道线性响应; #12902八⑥τ 1.8→6.0s稳态∝τ
    // 膨胀×3.33 → 全档÷3守恒观感): 静态云组sv0/sv1=0.8/sv3雾0.3/
    // sv4毒气+sv6酸雾0.5/sv5热汽1.2/sv7-9动态柱2.6
    float svGain = (uMouse.y == 3.0) ? 0.30
                 : (uMouse.y == 4.0 || uMouse.y == 6.0) ? 0.50
                 : (uMouse.y == 5.0) ? 1.20
                 : (uMouse.y <= 1) ? 0.80 : 2.60;
    v += inc * uInject.x * svGain;
    // ── 轨迹 stamps(#2669④3D球棍状: stamp=球心xyz+半径, 沿轨迹球并集=棍
    //    状体; 旧2D柱(z全高)=片状烟根因。平台核0.8r恒幅+外0.2r羽化=并集
    //    连续无串珠(#2663云交互同核); 正=生成加性新烟(uStampCol变体色),
    //    负=驱散永久乘削减写回; 幅∝划过间距=速度/帧率无关) ──
    float nSt = uMouse.z;
    if (nSt > 0.0) {
        float3 wv = (uvw - 0.5) * (uDomain.xyz * 2.0);   // 体素世界xyz(px)
        [loop] for (int m = 0; m < 32; m++) {
            if ((float)m >= nSt) break;
            float4 s = splats[m];                        // xyz=球心, w=半径
            float amp = uStampAmp[m >> 2][m & 3];
            if (s.w <= 0.0 || amp == 0.0) continue;
            float d = length(wv - s.xyz) / s.w;          // 3D各向同性球距
            if (d >= 1.0) continue;
            float f = (d < 0.8) ? 1.0 : smoothstep(1.0, 0.8, d);
            if (amp > 0.0)
                v += float4(uStampCol.rgb * f * amp, f * amp);    // 生成(变体色)
            else
                v *= max(1.0 - f * (-amp), 0.0);                  // 驱散永久削
        }
    }
    if (v.w < 0.002) v = float4(0, 0, 0, 0);   // 残尾清零(收敛确定)
    dstT[DTid] = v;
}
