
// ============================================================================
// cs_ocean_fft.hlsl — FFT 海洋波场 compute 管线 (#2100 GodotOceanWaves 移植)
//
// 一个文件 7 个 entry, 编译期以 PASS_* 宏选择 (dx11_ocean_fft.cpp 注入):
//   PASS_SPECTRUM   JONSWAP+TMA 谱 + Hasselmann 方向扩展 → h0(k) 目标谱
//   PASS_EVOLVE     当前谱指数趋近目标谱 (参数过渡平滑, 波面连续变形)
//   PASS_MODULATE   h(k,t)=h0·e^{iωt}+conj(h0(-k))·e^{-iωt} + 4 谱打包
//   PASS_BUTTERFLY  Stockham 蝴蝶因子表 (初始化一次)
//   PASS_FFT        行 IFFT (groupshared ping-pong)
//   PASS_TRANSPOSE  32² tile 转置 (bank conflict free)
//   PASS_UNPACK     拆包 → 位移图(hx,hy,hz) + 法线图(梯度,Jxx,泡沫演化)
//
// 来源: github.com/2Retr0/GodotOceanWaves (GLSL→HLSL cs_5_0)
//   谱: Jerry Tessendorf "Simulating Ocean Water"
//   方向谱: Christopher J. Horvath "Empirical Directional Wave Spectra"
//   FFT: Stockham http://wwwa.pikara.ne.jp/okojisan/otfft-en/stockham3.html
//   D3D11 约束: RGBA16F 无法 typed-UAV-load → 泡沫状态存
//   RWStructuredBuffer<float>, unpack 写入法线图 .w 供渲染端采样
// ============================================================================

#ifdef PASS_SPECTRUM
// ── cbuffer 布局 (b0, 与 dx11_ocean_fft.cpp CBC fft 一致) ──
cbuffer CB : register(b0) {
    float4 c0;   // xy=seed(int2), zw=tile.xy
    float4 c1;   // x=alpha, y=peakFreq(ωp), z=windSpeed, w=angle(rad)
    float4 c2;   // x=depth, y=swell, z=detail, w=spread
    float4 c3;   // x=cascadeIndex, y=mapSize, z=0, w=0
};
#endif
#ifdef PASS_MODULATE
cbuffer CBM : register(b0) {
    float4 m0;   // x=tile.x, y=tile.y, z=depth, w=time(波钟, ×waveSpeed)
    float4 m1;   // x=cascadeIndex, y=mapSize, zw=水流m/s世界xz (#2218)
    float4 m2;   // x=本帧dt秒 (#2218 多普勒相位累加增量用)
};
// #2218 per-k 水流多普勒相位累加器 (u1, 索引 cascade·N²+y·N+x):
// dφ=k·u·dt 每帧累加 (拖流速滑条只影响未来增量 = 无历史跳变;
// flow×t 乘法在拖动时整场瞬跳); wrap [0,2π) 保持 float 精度。
// 单线程读-改-写自己 texel = 无竞争 (CS [] 下标读写合法)。
RWStructuredBuffer<float> phaseRW : register(u1);
#endif
#ifdef PASS_BUTTERFLY
cbuffer CBB : register(b0) {
    float4 b0_;  // x=mapSize
};
#endif
#ifdef PASS_FFT
cbuffer CBF : register(b0) {
    float4 f0;   // x=cascadeIndex, y=mapSize
};
#endif
#ifdef PASS_TRANSPOSE
cbuffer CBT : register(b0) {
    float4 t0_;  // x=cascadeIndex, y=mapSize
};
#endif
#ifdef PASS_UNPACK
cbuffer CBU : register(b0) {
    float4 u0;   // x=cascadeIndex, y=mapSize, z=whitecap, w=0
    float4 u1;   // x=foamGrowRate, y=foamDecayRate
};
#endif

#define SK_PI 3.14159265358979
#define G_ACC 9.81

// ── 复数运算 ──
float2 cmul(float2 a, float2 b) {
    return float2(a.x * b.x - a.y * b.y, a.x * b.y + a.y * b.x);
}
float2 conjc(float2 x) { return float2(x.x, -x.y); }
float2 expc(float x) { return float2(cos(x), sin(x)); }
// 饱和 tanh: fxc 的 tanh 编译为 e^x 公式, x>88.7 时 e^x 溢出 float32→inf,
// inf/inf=NaN (FFT 全链 92% NaN 根因)。tanh(9)=0.99999997, clamp 误差<1e-8。
float tanhSat(float x) { return tanh(clamp(x, -9.0, 9.0)); }

#if defined(PASS_SPECTRUM)
// ============================================================================
// PASS_SPECTRUM — h0(k) 谱生成 (参数变化时重算)
// ============================================================================
RWTexture2DArray<float4> specU : register(u0);

float2 hashU2(uint2 x) {
    uint h32 = x.y + 374761393u + x.x * 3266489917u;
    h32 = 2246822519u * (h32 ^ (h32 >> 15));
    h32 = 3266489917u * (h32 ^ (h32 >> 13));
    uint n = h32 ^ (h32 >> 16);
    uint2 rz = uint2(n, n * 48271u);
    return float2((rz >> 1) & 0x7FFFFFFFu) / 2147483647.0;
}
// Box-Muller 均匀→正态 (下界保护防 log(0)=inf)
float2 gaussian(float2 x) {
    float r = sqrt(-2.0 * log(max(x.x, 1e-9)));
    float th = 2.0 * SK_PI * x.y;
    return float2(r * cos(th), r * sin(th));
}
// 色散关系 + 对 k 导数 (w_norm 用)
float2 dispersionPair(float k) {
    float a = k * c2.x;               // depth
    float b = tanhSat(a);
    float w = sqrt(G_ACC * k * b);
    float dw = 0.5 * G_ACC * (b + a * (1.0 - b * b)) / max(w, 1e-6);
    return float2(w, dw);
}
// Longuet-Higgins 归一化近似
float lhNorm(float s) {
    float a = sqrt(s);
    return (s < 0.4)
        ? (0.5 / SK_PI) + s * (0.220636 + s * (-0.109 + s * 0.090))
        : rsqrt(SK_PI) * (a * 0.5 + (1.0 / a) * 0.0625);
}
float longuetHiggins(float s, float theta) {
    return lhNorm(s) * pow(abs(cos(theta * 0.5)), 2.0 * s);
}
// Hasselmann 方向扩展 (s=整形参数, 涌浪加成 s_xi)
float hasselmannSpread(float w, float wp, float windSpeed, float theta) {
    float p = w / wp;
    float s = (w <= wp)
        ? 6.97 * pow(abs(p) + 1e-6, 4.06)
        : 9.77 * pow(abs(p) + 1e-6,
                     -2.33 - 1.45 * (windSpeed * wp / G_ACC - 1.17));
    float sXi = 16.0 * tanhSat(wp / max(w, 1e-6)) * c2.y * c2.y;   // swell
    return longuetHiggins(max(s + sXi, 0.0), theta - c1.w);      // angle
}
// JONSWAP × Kitaigorodskii 深度衰减 (TMA)
float tmaSpectrum(float w, float wp, float alpha) {
    const float beta = 1.25;
    const float gamma = 3.3;
    float sig = (w <= wp) ? 0.07 : 0.09;
    float r = exp(-(w - wp) * (w - wp) / (2.0 * sig * sig * wp * wp));
    float jonswap = (alpha * G_ACC * G_ACC) / pow(max(w, 1e-4), 5)
                  * exp(-beta * pow(wp / max(w, 1e-4), 4)) * pow(gamma, r);
    float wh = min(w * sqrt(c2.x / G_ACC), 2.0);
    float kita = (wh <= 1.0) ? 0.5 * wh * wh : 1.0 - 0.5 * (2.0 - wh) * (2.0 - wh);
    return jonswap * kita;
}
float2 getSpectrumAmp(int2 id, int2 dims, float kCut) {
    float2 dk = 2.0 * SK_PI / c0.zw;             // tile.xy
    float2 kv = (float2(id) - dims * 0.5) * dk;
    float k = length(kv) + 1e-6;
    float theta = atan2(kv.x, kv.y);
    float2 disp = dispersionPair(k);
    float w = disp.x;
    float wNorm = disp.y / k * dk.x * dk.y;
    float s = tmaSpectrum(w, c1.y, c1.x);        // ωp, α
    // #10150 风主令: 级联0 低通 (kCut=2π/2m) — 短于 2m 的细节带全归
    // 级联1 (tile=tile0×0.28 恒比例, #2215); 级联1 kCut=0 → lp=1。
    // 旧 detail 衰减项 exp(-(1-d)²k²) 已删: d=0/2 对称相等=两头失效。
    float lp = 1.0;
    if (kCut > 0.0) { float kr = k / kCut; lp = exp(-kr * kr * kr * kr); }
    float d = lerp(0.5 / SK_PI,
                    hasselmannSpread(w, c1.y, c1.z, theta),
                    1.0 - c2.w)                   // spread
             * lp;
    return gaussian(hashU2((id + (int2)c0.xy))) * sqrt(max(2.0 * s * d * wNorm, 0.0));
}
[numthreads(16, 16, 1)]
void main(uint3 gid : SV_DispatchThreadID) {
    int2 dims = int2((int)c3.y, (int)c3.y);
    if (gid.x >= (uint)dims.x || gid.y >= (uint)dims.y) return;
    // 级联0: 2m 波长低通截止; 级联1: 无低通 (细节带本体)
    float kCut = (c3.x < 0.5) ? (2.0 * SK_PI / 2.0) : 0.0;
    int2 id0 = int2(gid.xy);
    int2 id1 = (dims - id0) % dims;              // mod(-id, N)
    int3 coord = int3(gid.xy, (int)c3.x);
    specU[coord] = float4(getSpectrumAmp(id0, dims, kCut),
                          conjc(getSpectrumAmp(id1, dims, kCut)));
}

#elif defined(PASS_EVOLVE)
// ============================================================================
// PASS_EVOLVE — 当前谱指数趋近目标谱 (参数过渡平滑)
//   dispatch (N/16)²×1: 单 cascade 层 (cb 传 layer); 收敛率编译期常量。
//   seed 固定 → 新旧谱 h0(k) 相位结构相同, lerp 复振幅 = 幅度线性插值,
//   波面连续变形零跳变; h0(-k) 共轭对称对 lerp 线性保持。
// ============================================================================
#ifndef MAP_SIZE
#define MAP_SIZE 256
#endif
cbuffer CBE : register(b0) {
    float4 e0_;  // x=cascadeIndex (演化层)
};
Texture2DArray<float4> specCur : register(t0);
Texture2DArray<float4> specTgt : register(t1);
RWTexture2DArray<float4> specOut : register(u0);
[numthreads(16, 16, 1)]
void main(uint3 gid : SV_DispatchThreadID) {
    if (gid.x >= MAP_SIZE || gid.y >= MAP_SIZE) return;
    int layer = (int)e0_.x;
    int4 rc = int4(int2(gid.xy), layer, 0);
    specOut[int3(gid.xy, layer)] =
        lerp(specCur.Load(rc), specTgt.Load(rc), 0.25);
}

#elif defined(PASS_BUTTERFLY)
// ============================================================================
// PASS_BUTTERFLY — Stockham 蝴蝶因子表 (一次)
// ============================================================================
RWStructuredBuffer<float4> butterfly : register(u0);
[numthreads(64, 1, 1)]
void main(uint3 gid : SV_DispatchThreadID) {
    uint N = (uint)b0_.x;
    uint col = gid.x;                            // 0..N/2-1
    uint stage = gid.y;                          // 0..log2(N)-1
    uint stride = 1u << stage, mid = N >> (stage + 1);
    uint i = col >> stage, j = col % stride;
    float2 tw = expc(SK_PI / float(stride) * float(j));
    uint r0 = stride * (i + 0) + j, r1 = stride * (i + mid) + j;
    uint w0 = stride * (2u * i + 0u) + j, w1 = stride * (2u * i + 1u) + j;
    float2 ri = float2(asfloat(r0), asfloat(r1));
    butterfly[stage * N + w0] = float4(ri, tw);
    butterfly[stage * N + w1] = float4(ri, -tw);
}

#elif defined(PASS_MODULATE)
// ============================================================================
// PASS_MODULATE — 时间调制 + 4 谱实数对打包 → fftBuffer 前半
// ============================================================================
Texture2DArray<float4> specT : register(t0);
RWStructuredBuffer<float2> fftBuf : register(u0);

float dispersionW(float k) {
    return sqrt(G_ACC * k * tanhSat(k * m0.z));     // depth
}
// fftBuffer 索引: [cascade·N²·8 + half·N²·4 + layer·N² + y·N + x]
// (NUM_SPECTRA=4, 两个 ping-pong half)
uint2 FFTIDX(uint x, uint y, uint layer, uint half, uint cascade, uint N) {
    uint base = cascade * N * N * 8 + half * N * N * 4 + layer * N * N;
    return uint2(base + y * N + x, 0);
}
[numthreads(16, 16, 1)]
void main(uint3 gid : SV_DispatchThreadID) {
    uint N = (uint)m1.y;
    if (gid.x >= N || gid.y >= N) return;
    uint cascade = (uint)m1.x;
    float2 tile = m0.xy;
    float depth = m0.z;
    float time = m0.w;
    float2 kv = (float2(gid.xy) - N * 0.5) * (2.0 * SK_PI / tile);
    float k = length(kv) + 1e-6;
    float2 ku = kv / k;
    // texel fetch (等价 imageLoad): R32G32B32A32 不可过滤格式;
    // HLSL Texture2DArray.Load 必须 int4=(x,y,slice,mip), int3 不编译!
    float4 h0 = specT.Load(int4(int2(gid.xy), (int)cascade, 0));
    // #2218 水流多普勒根治: 水体输运入 per-k 相位 — 采样域平移 x-u·t 对
    // 每平面波等价相位 (ω − k·u)·t (cos(k(x-ut)+ωt)=cos(kx+(ω-ku)t),
    // k·u 项按 shader 原 e^{+iωt} 约定取负)。渲染链 (VS位移/PS法线/
    // 泡沫/SSR) 采样域因此静止 = 消灭平移链与管线的帧间错拍
    // (浪尖果冻抖动根因, 风主实测 flow>0 才抖)。dφ=k·u·dt 每帧累加
    // (flow=0 时增量=0 不影响相位; waveSpeed=0 时水仍输运波=物理)。
    uint pidx = cascade * N * N + gid.y * N + gid.x;
    float dphi = dot(kv, m1.zw) * m2.x;
    float phAcc = phaseRW[pidx] + dphi;
    // 未初始化显存垃圾 (NaN/inf/巨值) 首帧复位到正常累加轨道 (foamBuf 同源问题)
    if (!(phAcc > -1e6f && phAcc < 1e6f)) phAcc = dphi;
    phAcc = phAcc - floor(phAcc * 0.15915494f) * 6.2831855e0f;   // wrap [0,2π)
    phaseRW[pidx] = phAcc;
    float ph = sqrt(G_ACC * k * tanhSat(k * depth)) * time - phAcc;
    float2 modE = expc(ph);
    float2 h = cmul(h0.xy, modE) + cmul(h0.zw, conjc(modE));
    float2 hi = float2(-h.y, h.x);               // j·h
    float2 hx = hi * ku.y;
    float2 hy = h;
    float2 hz = hi * ku.x;
    float2 dhydx = hi * kv.y;
    float2 dhydz = hi * kv.x;
    float2 dhxdx = -h * (kv.y * ku.y);
    float2 dhzdz = -h * (kv.x * ku.x);
    float2 dhzdx = -h * (kv.y * ku.x);
    fftBuf[FFTIDX(gid.x, gid.y, 0, 0, cascade, N).x] = float2(    hx.x -     hy.y,     hx.y +     hy.x);
    fftBuf[FFTIDX(gid.x, gid.y, 1, 0, cascade, N).x] = float2(    hz.x - dhydx.y,     hz.y + dhydx.x);
    fftBuf[FFTIDX(gid.x, gid.y, 2, 0, cascade, N).x] = float2(dhydz.x - dhxdx.y, dhydz.y + dhxdx.x);
    fftBuf[FFTIDX(gid.x, gid.y, 3, 0, cascade, N).x] = float2(dhzdz.x - dhzdx.y, dhzdz.y + dhzdx.x);
}

#elif defined(PASS_FFT)
// ============================================================================
// PASS_FFT — 行/列 Stockham IFFT (groupshared ping-pong)
//   dispatch(1, N, 4): x=列(线程), y=行, z=谱 0..3
//   groupshared 2·MAP_SIZE (编译期 MAP_SIZE=numthreads.x)
// ============================================================================
#ifndef MAP_SIZE
#define MAP_SIZE 256
#endif
StructuredBuffer<float4> butterflyT : register(t0);
RWStructuredBuffer<float2> fftBuf : register(u0);

groupshared float2 rowShared[2 * MAP_SIZE];

[numthreads(MAP_SIZE, 1, 1)]
void main(uint3 gid : SV_DispatchThreadID) {
    // gid.x < MAP_SIZE 恒成立 (dispatch(1,N,4)·numthreads=MAP_SIZE) — 不做
    // 早退守卫: barrier 前的可变控制流 X4026 非法 (编译器无法证明不变)
    uint cascade = (uint)f0.x;
    uint col = gid.x, row = gid.y, spec = gid.z;
    const uint numStages = (uint)firstbithigh((uint)MAP_SIZE);   // log2
    const uint NN = (uint)MAP_SIZE * (uint)MAP_SIZE;
    uint base = cascade * NN * 8u;
    rowShared[col] = fftBuf[base + 0 + spec * NN + row * (uint)MAP_SIZE + col];
    for (uint stage = 0u; stage < numStages; ++stage) {
        GroupMemoryBarrierWithGroupSync();
        uint rIdx = stage & 1;                    // ping-pong 读半
        uint wIdx = 1u - rIdx;                    // 写半
        float4 bf = butterflyT[stage * (uint)MAP_SIZE + col];
        uint r0 = asuint(bf.x), r1 = asuint(bf.y);
        float2 tw = bf.zw;
        float2 upper = rowShared[rIdx * (uint)MAP_SIZE + r0];
        float2 lower = rowShared[rIdx * (uint)MAP_SIZE + r1];
        rowShared[wIdx * (uint)MAP_SIZE + col] = upper + cmul(lower, tw);
    }
    GroupMemoryBarrierWithGroupSync();
    fftBuf[base + NN * 4u + spec * NN + row * (uint)MAP_SIZE + col] =      // half 1 out
        rowShared[(numStages & 1) * (uint)MAP_SIZE + col];
}

#elif defined(PASS_TRANSPOSE)
// ============================================================================
// PASS_TRANSPOSE — 32² tile 转置 half1 → half0
// ============================================================================
RWStructuredBuffer<float2> fftBuf : register(u0);
groupshared float2 tileS[32][32 + 1];
[numthreads(32, 32, 1)]
void main(uint3 gid : SV_DispatchThreadID) {
    uint cascade = (uint)t0_.x;
    uint spec = gid.z;
    const uint N = (uint)MAP_SIZE;                // 编译期 (gid<N 恒成立)
    uint base = cascade * N * N * 8u;
    uint2 lid = uint2(gid.x & 31u, gid.y & 31u);
    tileS[lid.y][lid.x] = fftBuf[base + N * N * 4u + spec * N * N + gid.y * N + gid.x];
    GroupMemoryBarrierWithGroupSync();
    uint2 blk = gid.xy >> 5;
    uint2 outId = blk.yx * 32u + lid.xy;
    fftBuf[base + 0 + spec * N * N + outId.y * N + outId.x] = tileS[lid.x][lid.y];
}

#elif defined(PASS_UNPACK)
// ============================================================================
// PASS_UNPACK — 拆包 → 位移图 + 法线图 + 泡沫演化 (half 1 读)
//   numthreads(16,16,2): z=0 写位移图, z=1 写法线图+泡沫
// ============================================================================
RWStructuredBuffer<float2> fftBuf : register(u0);
RWTexture2DArray<float4> dispU : register(u1);
RWTexture2DArray<float4> normU : register(u2);
RWStructuredBuffer<float> foamBuf : register(u3);

groupshared float2 tile4[4][16][16];

[numthreads(16, 16, 2)]
void main(uint3 gid : SV_DispatchThreadID) {
    uint cascade = (uint)u0.x;
    const uint N = (uint)MAP_SIZE;                // 编译期 (gid<N 恒成立)
    uint3 lid = uint3(gid.x & 15u, gid.y & 15u, gid.z);
    int3 id = int3(gid.xy, (int)cascade);
    // ifftshift: ×(-1)^(x+y)
    float signShift = ((gid.x ^ gid.y) & 1u) ? -1.0 : 1.0;
    uint base = cascade * N * N * 8u + N * N * 4u;       // half 1
    tile4[lid.z * 2 + 0][lid.y][lid.x] = fftBuf[base + (lid.z * 2 + 0) * N * N + gid.y * N + gid.x];
    tile4[lid.z * 2 + 1][lid.y][lid.x] = fftBuf[base + (lid.z * 2 + 1) * N * N + gid.y * N + gid.x];
    GroupMemoryBarrierWithGroupSync();
    if (lid.z == 0) {
        float hx = tile4[0][lid.y][lid.x].x;
        float hy = tile4[0][lid.y][lid.x].y;
        float hz = tile4[1][lid.y][lid.x].x;
        dispU[id] = float4(hx, hy, hz, 0) * signShift;
    } else {
        float dhydx = tile4[1][lid.y][lid.x].y * signShift;
        float dhydz = tile4[2][lid.y][lid.x].x * signShift;
        float dhxdx = tile4[2][lid.y][lid.x].y * signShift;
        float dhzdz = tile4[3][lid.y][lid.x].x * signShift;
        float dhzdx = tile4[3][lid.y][lid.x].y * signShift;
        float jac = (1.0 + dhxdx) * (1.0 + dhzdz) - dhzdx * dhzdx;
        float foamFactor = -min(0.0, jac - u0.z);      // whitecap 门槛
        uint fidx = cascade * N * N + gid.y * N + gid.x;
        float foam = foamBuf[fidx];
        foam *= exp(-max(u1.y, 0.0));                  // 衰减
        foam += foamFactor * max(u1.x, 0.0);           // 增长
        foam = clamp(foam, 0.0, 1.0);
        foamBuf[fidx] = foam;
        float2 grad = float2(dhydx, dhydz) / (1.0 + abs(float2(dhxdx, dhzdz)));
        normU[id] = float4(grad, dhxdx, foam);
    }
}

#endif
