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

RWStructuredBuffer<uint4> smokeAcc : register(u0);   // 本帧增量(定点; CPU帧首清零)

cbuffer SmokeCloudCB : register(b1) {
    float4 uGrid;    // xyz=体素数(nx,ny,nz), w=unused
    float4 uDomain;  // xyz=域半尺寸(wx,wy,wz)px, w=dt
    float4 uInject;  // x=kIn注入系数, y=发射器数, z=vfxA密度滑条, w=vfxB扩散滑条
    float4 uEvolve;  // x=风Xpx/s, y=风Ypx/s, z=升腾px/s, w=烟雾交互画笔
    float4 uMouse;   // xy=鼠标世界px, z=交互半径px, w=动画钟s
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
static const float4 kSv3[10] = {
    float4(0.36, 1.70, 0.55, 0.90),   // sv0 白云
    float4(0.42, 2.10, 0.50, 0.90),   // sv1 乌云
    float4(0.26, 0.90, 1.40, 0.75),   // sv2 蒸气
    float4(0.34, 1.60, 0.45, 1.60),   // sv3 雾气(宽薄层)
    float4(0.34, 1.30, 0.85, 1.00),   // sv4 毒气
    float4(0.30, 0.95, 1.55, 0.70),   // sv5 热汽
    float4(0.36, 1.45, 0.70, 1.00),   // sv6 酸雾
    float4(0.20, 0.55, 2.30, 0.45),   // sv7 炊烟(细柱)
    float4(0.36, 1.25, 0.95, 1.00),   // sv8 黑烟
    float4(0.13, 0.45, 2.60, 0.35)    // sv9 燃香(细线)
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
    bool cloudGrp = (sv < 5);
    // 云组size重映射(vs_particle_mesh 643-655同源: uTypeVfx[12].w×seed
    // [30%,100%]; uMarch.z=vfxD) — S1与VS半径语义一致, vfxD滑条即时生效
    if (cloudGrp) {
        float seed = pdF(base + 13);
        float szHi = max(uMarch.z, 0.0);
        float tSz = frac(seed * 0.01713 + seed * 0.00137);
        size = clamp(lerp(szHi * 0.30, szHi, tSz), 0.0, 1000.0);
    }
    // 寿命淡入淡出(前25%/后25%)
    float lifeR = (initLife > 0.5 && initLife < 9e4) ? clamp(life / initLife, 0.0, 1.0) : 1.0;
    float lifeFade = clamp((1.0 - lifeR) / 0.25, 0.0, 1.0) * clamp(lifeR / 0.25, 0.0, 1.0);
    // 变体色(vs_particle_mesh后处理同源)
    float3 col;
    if (hue < 0.0) {
        if (sv == 1)            col = float3(0.28, 0.30, 0.34);
        else if (sv == 4 || sv == 6) col = float3(0.55, 0.85, 0.20);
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
    // 密度贡献(vs_smoke densMul表同源)
    float densMul;
    if (sv == 0) {
        float volK = clamp(uInject.w / 1.5, 0.0, 1.0);
        densMul = lerp(0.02, 1.40, pow(volK, 0.4));
    }
    else if (sv == 1 || sv == 4 || sv == 6 || sv == 8) densMul = 1.40;
    else if (sv == 2 || sv == 5) densMul = 1.30;
    else if (sv == 3) densMul = 1.15;
    else densMul = 1.20;
    float contrib = densMul * clamp(alpha, 0.0, 1.0) * lifeFade;
    if (contrib <= 0.0) return;
    // 3D椭球半径(px): kSv3表基数×各向异性×size×persp
    float sizeCap = cloudGrp ? 2500.0 : 1600.0;
    float screenScale = 1.0;   // CS无uScrRes; size已含屏幕尺度
    float persp = 1.0 / (1.0 + max(pos.z, -200.0) * 0.0005);
    float bs = clamp(size, 0.0, sizeCap) * screenScale * persp;
    float4 sv3 = kSv3[sv];
    float3 rad = bs * sv3.x * float3(sv3.y, sv3.z, sv3.w);
    rad = clamp(rad, 2.0, 2048.0);
    // 世界→体素
    float3 halfDom = uDomain.xyz;
    float3 gridN = uGrid.xyz;
    float3 vox = (halfDom * 2.0) / gridN;          // 体素尺寸px
    float3 g0 = (pos + halfDom) / (halfDom * 2.0); // 归一[0,1]
    float3 radV = rad / vox;                        // 半径体素数
    int3 lo = max(int3(floor(g0 * gridN - radV)), int3(0, 0, 0));
    int3 hi = min(int3(ceil(g0 * gridN + radV)), int3(gridN) - 1);
    // 高斯核遍历累加(定点×65535; k>0.02才原子加省带宽)
    // 椭球归一坐标 q=(voxPos-g0*gridN)/radV, 核=exp(-6|q|²)(1-|q|²)
    float3 gc = g0 * gridN;
    [loop] for (int z = lo.z; z <= hi.z; z++) {
        [loop] for (int y = lo.y; y <= hi.y; y++) {
            [loop] for (int x = lo.x; x <= hi.x; x++) {
                float3 q = (float3(x, y, z) + 0.5 - gc) / max(radV, 1e-3);
                float d2 = dot(q, q);
                if (d2 >= 1.0) continue;
                float g = exp(-d2 * 6.0) * (1.0 - d2);
                if (g < 0.02) continue;
                float k = contrib * g;
                uint idx = (uint(z) * uint(gridN.y) + uint(y)) * uint(gridN.x) + uint(x);
                // 定点累加(uint4构造须4参: 标量可广播, 向量不可单参传入)
                float3 colF = saturate(col) * k * 65535.0 + 0.5;
                uint4 addv = uint4(uint3(colF), uint(k * 65535.0 + 0.5));
                InterlockedAdd(smokeAcc[idx].x, addv.x);
                InterlockedAdd(smokeAcc[idx].y, addv.y);
                InterlockedAdd(smokeAcc[idx].z, addv.z);
                InterlockedAdd(smokeAcc[idx].w, uint(k * 65535.0 + 0.5));
            }
        }
    }
}
