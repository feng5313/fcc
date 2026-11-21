
// ============================================================================
// vs_ocean_grid.hlsl — 3D 海洋网格顶点位移 VS (#2180 风主钦定方案B)
//
// 参考 GodotOceanWaves water.gdshader vertex() 直译: UV=VERTEX.xz; 逐cascade
// displacement += texture(displacements, uv*scales.xy, i).xyz * scales.z;
// distance_factor=exp衰减(150m起); VERTEX += displacement — 全位移(xyz),
// 同 xz 同位移 → clipmap 环共享边界顶点焊接天然水密。
// 投影: fcc 虚拟相机角度模型 (skImageUVToRay 逆运算) → iuv → 屏幕 → NDC;
// w=1 → 插值对世界 xz/距离线性 (仿射语义, 位移幅度物理正确)。
// cbuffer = dx11_ocean.cpp CBOcean (r16/r17=级联 uvScale/dispScale/normScale)。
// ============================================================================
#include "hlsl/ocean/ocean_shared_vs.hlsl"

struct VS_IN {
    float3 pos : POSITION;    // 世界 xz 网格点 (y=0 静水面), CPU 生成焊接
};
struct VS_OUT {
    float4 pos : SV_POSITION;
    // noperspective 必须与 ps_ocean_grid PS_IN 一致 — w=1 仿射下两种模式数值
    // 等价, 但 VS/PS 签名插值模式不匹配 = D3D11 linkage 非法 → 驱动崩溃
    noperspective float2 iuv : TEXCOORD0;   // 图片UV (投影链终点, PS mask/折射用)
    noperspective float2 scrUV : TEXCOORD1; // 屏幕UV (scene/hist 采样用)
    noperspective float3 wp : TEXCOORD2;    // 位移后世界点 (t/rd 用)
    noperspective float2 xz0 : TEXCOORD3;   // #2201 未位移平面域坐标 (FFT
                                            // 法线/泡沫场采样 — 场定义在
                                            // Euler 平面网格上; 仿射插值精确
                                            // = 顶点 xz 线性, H=0 时与
                                            // wp.xz 恒等)
};

VS_OUT main(VS_IN i) {
    VS_OUT o;
    float2 xz = i.pos.xz;

    // ── 位移累加: y×dispScale, xz×horizGain (波高/陡度解耦)。
    // 几何只取 c0 (细节波由 PS 法线域承担); 采样按顶点所属环 cell
    // 低通 (mip LOD): λ<cell 的内容网格欠采样, 平移时表现为顶点级
    // 拍频抖动, 谱端已按 2×cell 截断 (风主实测 Low/Mid 抖/High 弱)。
    // r25.z = ring0 实际 cell (含画质倍率, CPU 每帧填充)。
    // #2218: grid 波水流平移已去除 (风主令) — 采样域固定静止, 水流平移
    // 仅由细节波/泡沫链 (PS flowOff=r23.zw) 承担。
    float dcC = length(xz - camXZ);                 // 相机足迹距离 (共用)
    float3 disp = 0.0;
    [unroll] for (int c = 0; c < 2; c++) {
        float4 sc = (c == 0) ? r16 : r17;
        if (sc.x == 0.0 && sc.y == 0.0) continue;   // 未初始化级联跳过
        float texel0 = 1.0 / (512.0 * max(sc.x, 1e-9));
        float boxM = max(abs(xz.x), abs(xz.y));       // 环为方形域 (half 100/400/1600)
        float ringF = lerp(1.0, 4.0, smoothstep(88.0, 112.0, boxM));
        ringF *= lerp(1.0, 4.0, smoothstep(352.0, 448.0, boxM));
        float cellM = max(r25.z, 0.05) * ringF;
        // 截止 λ≥2·cell (网格每波≥2顶点): mip texel=λ_Nyq/2=cell → lod=log2(cell/texel0)
        float lod = max(0.0, log2(cellM / texel0));
        float3 s = fftDispTex.SampleLevel(sampWLin,
            float3(xz * sc.xy, 0.0), lod).xyz;
        disp.y += s.y * sc.z;
        // #2807b: c1 细节级联位移消费 (短波几何尖峰); r25.y=horizGain[1]
        float hg = (c == 0) ? r25.x : r25.y;
        // #2807 位移方向根修 (风主实测"波峰圆波谷窄"实锤): fcc FFT 场
        // y=A·cos(kx-ωt), x_disp=+(kx/k)A·sin(kx-ωt) → 波峰两侧物质被拉离
        // = 峰圆谷窄 (反向 Gerstner)。正确尖峰 = 峰物质汇聚 → 取负:
        // x = x0 − Q·A·sin(kx0−ωt)。谱 D_x=-i(kx/k)h̃ 配 IFFT 正核 e^{+ikx}
        // 得 +sin, 故 VS 端取负号校正。
        disp.x -= s.x * hg;
        disp.z -= s.z * hg;
    }
    // ── #10150 岸坡物理: 距离场驱动 (CPU EDT 连续场, 根治多层硬边界) ──
    //   水深 d = max(shoreM,0)·slope; 浅水幅度 k = d/(d+d0), d0=H/1.56
    //   (Miche 0.78d=H/2 锚点); 坡面截断: 浪头 ≤ H−slope·D (岸沿高=波高,
    //   钦定 — 水不越过 mask 边界); 岸外 (shoreM<0) 幅度→0。
    {
        float2 iuvS = worldToImageUV(float3(xz.x, 0.0, xz.y));
        float shoreM = shoreDistTexVS.SampleLevel(sampMaskVS, saturate(iuvS), 0).r;
        float depth = max(shoreM, 0.0) * shoreSlope;          // 水深 m
        float cap = waveHeight - shoreSlope * max(shoreM, 0.0);
        // H=0 时 d0=0，与陆地侧顶点 (shoreM≤0 → depth=0) 组成 0/0=NaN →
        // 顶点全 NaN 被光栅器整三角形丢弃 = 岸带大块三角缺 (#10262)。
        // 下限 0.1mm: H→0 水域 k→1 / 陆地 k=0 全程连续, H>0 行为不变。
        float d0 = max(waveHeight / 1.56, 1e-4);               // 浅水幅度半衰锚点
        float k = depth / (depth + d0);                        // 连续 0→1 (防0/0 NaN)
        // 交互波涟漪不进几何: 环 σ≈0.65m 小于任何画质档 cell, 几何不可
        // 表示 (雨滴 64 点/帧随机注入 = 顶点噪声); 视觉由 PS 法线链承担。
        disp.y *= k;
        // 浪头 ≤ 岸坡线 (H − slope·D): 仅当坡线仍高于水面 (cap>0) 才约束。
        // 旧式 max(cap, 0) 在离岸 D > H/slope 处把 cap 归零 → min(disp.y, 0)
        // 把正半周全削平为 0 = 水面 "0 平台 + 孤立深谷" 陡峭尖刺 (#10434:
        // 河心实测 11m 宽 0 平台与半波谷交替, 周期=主波长 20m); 远水无岸坡
        // 约束, 边界不越界由 k→0 保证。
        if (cap > 0.0) disp.y = min(disp.y, cap);
        disp.xz *= k;                          // 水平位移同步衰减 (不穿墙)
    }
    float dc = length(xz - camXZ);                  // 相机足迹距离 (参考 CAMERA_POSITION_WORLD.xz)
    float df = min(exp(-(dc - 150.0) * 0.007), 1.0);   // 参考 vertex() 衰减式
    float3 P = float3(xz.x, 0.0, xz.y) + disp * df;

    // #10178 相机平面防御剔除: 身后顶点 (P.z<=0.5) tan(yaw≈±90°) 爆炸值,
    // 与前方顶点构成的三角形跨 NDC±∞ 被裁剪成横贯屏幕水平长线。
    // 索引侧已剔除身后 quad (buildMesh), 此处防御跨界残余/位移拉回的顶点。
    if (P.z < 0.5) {
        o.pos = float4(-4.0, -4.0, 0.5, 1.0);   // 屏外固定点 (iuv=2 亦出界)
        o.iuv = float2(2.0, 2.0);
        o.scrUV = float2(2.0, 2.0);
        o.wp = P;
        o.xz0 = xz;
        return o;
    }

    // ── #10178 GPU侧取证 (r21.y=ohPad[0]真保留位, env FCC_GRID_DEBUG):
    // ⚠️ 标志勿用 r22.w(=gridRadius 320) 或 r20.w(=morphPhase 云演化相位
    // 随时间>0.5) — 两者恒/频>0.5 会劫持正常渲染, 均已踩坑实锤。
    // mode1: 正交直出 VS 计算后顶点 (x→NDC.x, z→NDC.y), P.y 由 PS 上色 —
    //   网格结构/位移场成像 (已验证: 零错乱, |Δh|中位0.05m)。
    // mode2: 直出角度投影链终点 scrUV — 实锤角度线性模型压扁+身后顶点
    //   tan 爆炸 → tan 透视+身后剔除根修依据。
    if (r21.y > 1.5) {
        float2 su = imageUVToScreenUV(worldToImageUV(P));
        o.pos = float4(su.x * 2.0 - 1.0, 1.0 - su.y * 2.0, 0.3, 1.0);
        o.iuv = float2(0.5, 0.5);
        o.scrUV = su;
        o.wp = P;
        o.xz0 = xz;
        return o;
    }
    if (r21.y > 0.5) {
        o.pos = float4(P.x / 1600.0, P.z / 1600.0, 0.3, 1.0);
        o.iuv = float2(0.5, 0.5);
        o.scrUV = float2(0.5, 0.5);
        o.wp = P;
        o.xz0 = xz;
        return o;
    }

    // ── 投影链 (角度模型逆运算; camH=虚拟眼高) ──
    float2 iuv = worldToImageUV(P);
    o.iuv = iuv;
    o.scrUV = imageUVToScreenUV(iuv);
    o.wp = P;
    o.xz0 = xz;
    // iuv → 屏幕像素 → NDC (y 翻转: 图片V向下, D3D NDC y向上)
    float2 spPx = o.scrUV * screenSize;
    o.pos = float4(spPx.x / max(screenSize.x, 1.0) * 2.0 - 1.0,
                   1.0 - spPx.y / max(screenSize.y, 1.0) * 2.0,
                   0.0, 1.0);
    // 硬件深度: w=1 → z 插值对世界线性; z=sat(相机到顶点距离/1600) (#10150
    // 200m取景标定后网格半径 1600m — 与全屏 ray-plane t 钳一致) — D3D11 NDC
    // z∈[0,1], LESS = 近者胜
    float d3 = length(P - float3(0.0, camH, 0.0));
    o.pos.z = saturate(d3 / 1600.0);
    return o;
}
