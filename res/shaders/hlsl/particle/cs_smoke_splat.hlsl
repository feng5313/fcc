// ============================================================================
// cs_smoke_splat.hlsl — #2669 烟雾3D体积云 S1: 粒子→3D密度网格注入(CS原子累加)
//
// 结合BioGrid结构(cs_physics鱼群空间网格同款GPU原子累加模式): 粒子把自己
// 的3D影响范围(各向异性椭球高斯)写入世界均匀3D网格 — 单粒子=影响范围+
// 渲染属性代理; 合并范围=网格密度场, 由cs_smoke_merge演化/fs_smoke_march
// 统一体积渲染。
// 定点累加: StructuredBuffer<uint4> (rgb=色×k, a=密度k; ×65535定点),
// merge端÷65535还原 — float纹理无法原子加, uint是D3D11原子唯一通路
// (bioGrid同款)。S1每帧增量, 不做稳态(S2端kIn稳态合并)。
// ============================================================================
#ifndef PARTICLE_COMMON_INCLUDED
struct Pool128 { float4 f[8]; };
#endif
StructuredBuffer<Pool128> particleData : register(t0);   // 粒子池(128B/槽)
struct EmitterGpuSplat {
    float4 posShape, sizeDir, velParams, typeParams, lifeParams,
           emitParams, extraParams, dirCone, windEnv, lightParams,
           anisoParams, normalWind, emitShift, viewParams;
};
StructuredBuffer<EmitterGpuSplat> emitters : register(t3);  // stride224
StructuredBuffer<uint> typeIdx : register(t6);              // smoke域3(哨兵0xffffffff)

RWStructuredBuffer<uint4> smokeAcc : register(u0);    // 本帧增量L0全分辨率(定点; CPU帧首清零)
RWStructuredBuffer<uint4> smokeAccLo : register(u1);  // 十期L1半分辨率增量(大核splat; 同帧清零)

cbuffer SmokeCloudCB : register(b1) {
    float4 uGrid;    // xyz=体素数(nx,ny,nz), w=unused
    float4 uDomain;  // xyz=域半尺寸(wx,wy,wz)px, w=dt
    float4 uInject;  // x=kIn注入系数, y=发射器数, z=vfxA密度滑条, w=vfxB扩散滑条
    float4 uEvolve;  // x=风Xpx/s, y=风Ypx/s, z=升腾px/s, w=烟雾交互画笔
    float4 uMouse;   // x=morph相位速度(云组), y=未用, z=stamp数, w=动画钟s
    float4 uSun;     // xyz=太阳方向(Y上), w=太阳强度
    float4 uSunCol;  // rgb=太阳色, w=dayF
    float4 uAmb;     // rgb=环境光色, w=闪电加成
    float4 uMarch;   // x=噪声就绪, y=march步数, z=云组szHi(vfxD), w=volRT高
};

// RAW槽布局float访问(vs_particle_mesh pdF同式)
float pdF(int i) { return particleData.Load(i >> 5).f[(i >> 2) & 7][i & 3]; }

// HSL→RGB(vs_particle_mesh hsl2rgb同源)
float3 splatHsl(float h, float l, float s) {
    float3 rgb = saturate(abs(fmod(h * 6.0 + float3(0.0, 4.0, 2.0), 6.0) - 3.0) - 1.0);
    float3 c = l + s * min(l, 1.0 - l);
    return lerp(c - s * min(l, 1.0 - l), c, rgb);
}

// per-variant 3D形态语义表: x=半径基数(×size×persp), y=水平, z=竖直, w=深度
// 名称语义: 白云团/乌云大扁/蒸气竖团/雾气薄层/毒气团/热汽升柱/酸雾团/
// 炊烟细柱/黑烟紧实团/燃香细线
// (#12623⑨)大部分球形(1/1/1): 形态学职责在march端雕刻, splat=纯影响
// 范围球; 柱状语义变体(sv2蒸气/sv7炊烟/sv9燃香)保留竖向拉长
static const float4 kSv3[10] = {
    float4(0.34, 1.00, 1.00, 1.00),   // sv0 白云(球形)
    float4(0.42, 1.00, 1.00, 1.00),   // sv1 乌云(球形; 扁平形态由march链管)
    float4(0.20, 0.80, 1.55, 0.65),   // sv2 蒸气(窄竖柱)
    float4(0.30, 1.00, 1.00, 1.00),   // sv3 雾气(球形; 贴地薄层由posY+形态链管)
    float4(0.34, 1.00, 1.00, 1.00),   // sv4 毒气(球形)
    float4(0.30, 1.00, 1.00, 1.00),   // sv5 热汽(球形; 升柱由升腾物理管)
    float4(0.34, 1.00, 1.00, 1.00),   // sv6 酸雾(球形)
    float4(0.20, 0.55, 2.30, 0.45),   // sv7 炊烟(细柱)
    float4(0.36, 1.00, 1.00, 1.00),   // sv8 黑烟(球形)
    float4(0.30, 0.45, 2.60, 0.35)    // sv9 燃香(细线; x 0.13→0.30: 旧核
                                       // ≈3px<体素20px=稀释殆尽不显示根因)
};

[numthreads(64, 1, 1)]
void CSMain(uint3 DTid : SV_DispatchThreadID) {
    uint inst = DTid.x;
    if (inst >= (uint)uGrid.w) return;   // w暂存实例数上限(=padded)
    int pi = (int)typeIdx.Load(inst);
    if (pi == int(0xFFFFFFFFu)) return;  // 哨兵
    int base = pi * 32;
    float life = pdF(base + 7);
    if (life <= 0.0) return;
    float3 pos = float3(pdF(base + 0), pdF(base + 1), pdF(base + 2));
    float size = pdF(base + 3);
    float initLife = pdF(base + 10);
    float texIdx = pdF(base + 17);
    float hue = pdF(base + 18), lit = pdF(base + 19), alpha = pdF(base + 20);
    int emId = (int)pdF(base + 21);
    int emN = (int)uInject.y;
    float lStr = 1.0;
    if (emId >= 0 && emId < emN) {   // hue/lit/alpha/lStr实时读emitter表
        hue = emitters[emId].typeParams.z;
        if (hue >= 0.0) lit = emitters[emId].typeParams.w;
        alpha = emitters[emId].sizeDir.w;
        lStr = clamp(emitters[emId].lightParams.z, 0.0, 1.0);
    }
    int sv = clamp((int)texIdx - 122, 0, 9);
    const bool cloudGrp = (sv < 5);
    // (#12902①根修)云组size重映射已删: uMarch.z=vfxD(0~1.5归一化域)覆盖
    // 粒子px域size(260)→lerp(0.24,0.8)亚像素崩塌=云组完全不显示根因。
    // size=发射端锚定(cs_emit_post: 云烟统一lerp(D*0.3,D,rnd))+CS物理生长,
    // S1/VS/物理三端同源, 不再重算覆盖。
    // 寿命淡入淡出(前25%/后25%); sv2/sv5蒸气出生快淡入0.10(25%×8s=2s×
    // 42px/s=84px源区过淡=柱基与水面脱节根因; 快淡入锚定源头)
    float lifeR = (initLife > 0.5 && initLife < 9e4) ? clamp(life / initLife, 0.0, 1.0) : 1.0;
    float fadeInK = (sv == 2 || sv == 5) ? 0.10 : 0.25;
    float lifeFade = clamp((1.0 - lifeR) / 0.25, 0.0, 1.0) * clamp(lifeR / fadeInK, 0.0, 1.0);
    // 变体色(vs_particle_mesh后处理同源)
    float3 col;
    if (hue < 0.0) {
        if (sv == 1)            col = float3(0.28, 0.30, 0.34);
        else if (sv == 3)       col = float3(0.66, 0.73, 0.84);  // 雾: 强冷蓝灰
                            // artist tint(暮光暖×浅灰=奶油色根因; 冷albedo
                            // ×暖光≈中性灰蓝=雾自然融入暮色)
        else if (sv == 4 || sv == 6) col = float3(0.45, 0.55, 0.22);  // 毒/酸:
                                    // 浑浊橄榄绿(旧0.55,0.85,0.20荧光艳绿=
                                    // 卡通贴纸根因; 毒气应阴险浑浊)
        else if (sv == 5)       col = float3(0.80, 0.84, 0.90);  // sv5热汽:
                                    // 冷调白(纯白×暮暖光=奶油斑根因, sv3同解)
        else if (sv == 7)       col = float3(0.75, 0.73, 0.70);
        else if (sv == 8)       col = float3(0.13, 0.12, 0.11);
        else if (sv == 9)       col = float3(0.72, 0.71, 0.70);
        else                    col = float3(1.0, 1.0, 1.0);
    } else {
        float sat = cloudGrp ? 0.04 : 0.08;
        float satOv = frac(hue);
        hue = floor(hue);
        if (satOv > 0.001) sat = satOv;
        float litUse = (sat > 0.041) ? min(lit, 0.78) : lit;
        col = splatHsl(fmod(hue, 360.0) / 360.0, litUse, sat) * (1.0 + litUse * 0.35);
        col = max(col, float3(0.02, 0.02, 0.02));
    }
    col *= lerp(0.35, 1.0, lStr);
    // 密度贡献(vs_smoke densMul表同源); (#12797)vfxB不再缩放splat半径/幅度
    // — 粒子=纯影响范围(尺寸滑条管); 覆盖率语义在march端coverage门
    static const float kDensMul[10] = {
        1.40, 1.40, 0.30, 0.30, 0.45,   // sv0-4云组(sv2蒸气/sv3雾0.30轻透;
                                        // sv4毒气0.45浑浊半透, 旧1.40实心)
        0.45, 0.45, 1.20, 1.40, 1.20 }; // sv5热汽0.45克制/sv6酸雾0.45同毒气
    float densMul = kDensMul[sv];
    float contrib = densMul * clamp(alpha, 0.0, 1.0) * lifeFade;
    if (contrib <= 0.0) return;
    // 3D椭球半径(px): kSv3表基数×各向异性×size×persp; ×1.14=旧vfxB默认
    // 0.95(volK=0.63)半径缩放补偿(语义迁移后观感守恒)
    float sizeCap = cloudGrp ? 2500.0 : 1600.0;
    float screenScale = 1.0;   // CS无uScrRes; size已含屏幕尺度
    float persp = 1.0 / (1.0 + max(pos.z, -200.0) * 0.0005);
    float bs = clamp(size, 0.0, sizeCap) * screenScale * persp;
    float4 sv3 = kSv3[sv];
    float3 rad = bs * sv3.x * 1.14 * float3(sv3.y, sv3.z, sv3.w);
    // (#12623⑤)白云低空=云海层: hN0.16全效→0.42归零(与march端seaK同带):
    // 低空粒子核水平铺展×1.85+竖直压扁×0.40=密度沉积贴地海面; 底部发射
    // →出生段沉积云海+持续升腾补新=翻涌更新, 高处恢复球形不扰顶部发射
    if (sv == 0) {
        float hN0 = (pos.y + uDomain.y) / (uDomain.y * 2.0);
        float lowK = 1.0 - smoothstep(0.16, 0.42, hN0);
        rad.x *= 1.0 + lowK * 0.85;
        rad.z *= 1.0 + lowK * 0.85;
        rad.y *= 1.0 - lowK * 0.60;
    }
    rad = clamp(rad, 2.0, 2048.0);
    // 世界→体素
    float3 halfDom = uDomain.xyz;
    float3 gridN = uGrid.xyz;
    float3 vox = (halfDom * 2.0) / gridN;          // 体素尺寸px
    // (#12902十②)核最小轴≥1.65体素(防御性加固, 九期③1.1的数学失效):
    // radV=1.1时高斯核邻体素d=0.91→g=exp(-2.89)×0.17=0.0094<0.02早退被
    // 丢弃→核只写中心单体素→粒子位置量化到体素网格=规则点阵(小粒子
    // 棋盘元)。1.65: 邻体素g=0.175/面角g=0.020+阈值降至0.008→19体素
    // 写入→merge三线性=软斑。细线变体(燃香炊烟蒸气)等比放大守恒形态比,
    // 轮廓由march端侵蚀雕刻
    float minAx = min(rad.x, min(rad.y, rad.z));
    if (minAx < vox.x * 1.65) rad *= (vox.x * 1.65) / max(minAx, 1e-3);
    float3 g0 = (pos + halfDom) / (halfDom * 2.0); // 归一[0,1]
    float3 radV = rad / vox;                        // 半径体素数
    // 高斯核遍历累加(定点×65535; k>0.02才原子加省带宽)
    // 椭球归一坐标 q=(voxPos-g0*gridN)/radV, 核=exp(-3.5|q|²)(1-|q|²)宽缓坡;
    // 纯平滑coverage场 — 花椰菜形态学职责在march端smokeShape(PW细胞链),
    // 低分辨率场内噪声侵蚀=形态缺失根因(已移除)
    // (#12902十①)多分辨率splat根修(棋盘纹样彻底根治): 八期⑤stride跳采+
    // ×stride³体积补偿(000e4bc0)与九期①改阈值(50fc5aa8)都是数学死路 —
    // 单分辨率网格上跳过的体素无值=稀疏点阵, 能量守恒但空间δ化, merge
    // 扩散(0.10档)平滑不了stride×vox间距 → march三线性渲染出规则圆点阵
    // =棋盘狗屎纹样。风主场景实测(t_11-23-30.png): 域外扩后vox.x=10px,
    // 白云低空核radV.x≈18.6/雾气600px radV.x≈20.5→九期stride=clamp(
    // ceil((radV-4)/4),1,3)=3跳采→3×10px=30px点距=实测29px周期完美吻合;
    // 云海薄核radV.y≈2被y向跳采=层间空洞。
    // 正解=大核写L1半分辨率增量网格: 核=纯平滑高斯无任何细节, 半分辨率
    // 采样零损失; 低网格内**逐体素**写入(无跳采)+merge端三线性上
    // 采样=平滑场。成本÷8+写入预算cap(十③12000低体素/粒子, ×90≈108万
    // 原子加/帧封顶)=性能与size解耦保持(风主令恒定预算)。
    // 分级: 胖核(rMax>6且rMin>1.8)→L1; 细核/薄核(燃香炊烟蒸气柱/云海薄
    // 饼)全采本就便宜(体积∝rMax²·rMin)且保真→L0。sv3平台核在两分支同式
    // (0.72r恒幅平台+外缘渐隐, 盘间谷深gate全灭根因#2663同构)
#define SPLAT_BOX(acc, GN, RV) {                                          \
    float3 gc = g0 * (GN);                                                \
    int3 lo = max(int3(floor(g0 * (GN) - (RV))), int3(0, 0, 0));          \
    int3 hi = min(int3(ceil(g0 * (GN) + (RV))), int3(GN) - 1);            \
    [loop] for (int z = lo.z; z <= hi.z; z++) {                           \
        [loop] for (int y = lo.y; y <= hi.y; y++) {                       \
            [loop] for (int x = lo.x; x <= hi.x; x++) {                   \
                float3 q = (float3(x, y, z) + 0.5 - gc) / max(RV, 1e-3);  \
                float d2 = dot(q, q);                                     \
                if (d2 >= 1.0) continue;                                  \
                float g = (sv == 3)                                       \
                    ? ((d2 < 0.5184) ? 0.85 * (1.0 - d2 * 0.15)           \
                     : lerp(0.79, 0.0, saturate((d2 - 0.5184) / 0.4816))) \
                    : exp(-d2 * 3.5) * (1.0 - d2);                        \
                if (g < 0.008) continue;  /* 十②: 0.02→0.008 小核壳层写入(1.65体素核面角g=0.020) */ \
                float k = contrib * g;   /* 无gainV补偿=无点阵(上采样即恢复全场覆盖) */ \
                uint idx = (uint(z) * uint((GN).y) + uint(y)) * uint((GN).x) + uint(x); \
                /* 定点累加(uint4构造须4参: 标量可广播, 向量不可单参传入) */ \
                float3 colF = saturate(col) * k * 65535.0 + 0.5;          \
                uint4 addv = uint4(uint3(colF), uint(k * 65535.0 + 0.5)); \
                InterlockedAdd(acc[idx].x, addv.x);                       \
                InterlockedAdd(acc[idx].y, addv.y);                       \
                InterlockedAdd(acc[idx].z, addv.z);                       \
                InterlockedAdd(acc[idx].w, addv.w);                       \
            }                                                             \
        }                                                                 \
    }                                                                     \
}
    float rMaxV = max(radV.x, max(radV.y, radV.z));
    float rMinV = min(radV.x, min(radV.y, radV.z));
    if (rMaxV > 6.0 && rMinV > 1.8) {
        // L1半分辨率: gridLo=ceil(gridN/2)(cpp同式建buffer)
        // (#12902十③cap改写入预算, #2697竖条纹根修): 旧固定半径cap12在
        // 深度轴超细体素下误伤 — vox.z=域深160px/nz48=3.33px仅vox.x的1/3,
        // 核radV.z天然巨大(雾气600px→57.7)→max轴等比cap把x/y也压4.8倍
        // (核768px→160px)→90粒子团散布=串珠块状+竖条纹(风主t_13-33-28
        // 实锤)。改按写入量预算: vol=(4/3)π·ax·ay·az×0.52(椭球占比),
        // 超12000低体素才等比缩(≈24³球/粒子, ×90≈108万原子加/帧封顶);
        // 雾气600px vol≈917/白云260 vol≈415均不触发=核物理尺寸保真
        float3 gridLo = ceil(uGrid.xyz * 0.5);
        float3 radVLo = radV * 0.5;
        float volLo = 4.18879 * radVLo.x * radVLo.y * radVLo.z * 0.52;
        if (volLo > 12000.0) radVLo *= pow(12000.0 / volLo, 1.0 / 3.0);
        SPLAT_BOX(smokeAccLo, gridLo, radVLo)
    } else {
        SPLAT_BOX(smokeAcc, gridN, radV)
    }
}
