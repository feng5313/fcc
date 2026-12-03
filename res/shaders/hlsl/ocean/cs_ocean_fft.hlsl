
// ============================================================================
// cs_ocean_fft.hlsl — FFT 海洋波场 compute 管线 (#2100 GodotOceanWaves 移植)
//
// 一个文件 7 个 entry, 编译期以 PASS_* 宏选择 (dx11_ocean_fft.cpp 注入):
//   PASS_SPECTRUM   JONSWAP+TMA 谱 + Hasselmann 方向扩展 → h0(k) 目标谱
//   PASS_EVOLVE     当前谱指数趋近目标谱 (参数过渡平滑, 波面连续变形)
//   PASS_MODULATE   h(k,t)=h0·e^{-iωt}+conj(h0(-k))·e^{+iωt} + 4 谱打包
//                   (#2409: 时间因子取负=波峰沿+kv 传播=谱主向/水流方向;
//                   写入转置 gid.yx=输出图频率恒等映射 u↔世界x)
//   PASS_BUTTERFLY  Stockham 蝴蝶因子表 (初始化一次)
//   PASS_FFT        行 IFFT (groupshared ping-pong)
//   PASS_TRANSPOSE  32² tile 转置 (bank conflict free)
//   PASS_UNPACK     拆包 → 位移图(hx,hy,hz) + 法线图(梯度,Jxx,泡沫演化)
//   PASS_FOAM_INJECT #2990 浮体水线沫源高斯 splat 进 foamBuf (沫场注入)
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
    float4 m0;   // x=tile.x, y=tile.y, z=depth, w=time
    float4 m1;   // x=cascadeIndex, y=mapSize, z=0, w=0
};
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
#ifdef PASS_FOAM_INJECT
cbuffer CBI : register(b0) {
    float4 i0;   // x=注入数, y=cascadeIndex, z=0, w=0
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
    // #2409 行波方向根修: 时间因子取负。旧 e^{+iωt} 配 IFFT 正核 e^{+ikx}
    // → cos(kv·X+ωt) 波峰沿 -kv 传播 = 主波涌向与谱主向(#2293=水流方向
    // flowDir)相反; 取负后 cos(kv·X-ωt) 波峰沿 +kv = 谱主向 = 水流方向。
    float ph = sqrt(G_ACC * k * tanhSat(k * depth)) * time;
    float2 modE = expc(-ph);
    float2 h = cmul(h0.xy, modE) + cmul(h0.zw, conjc(modE));
    float2 hi = float2(-h.y, h.x);               // j·h
    // #2409 x/z 分量回正 (Tessendorf 标准, 与下方写入转置配套):
    // D_x=-i(kx/k)h̃ / D_z=-i(kz/k)h̃ / ∂h/∂x=+ikx·h̃ / ∂h/∂z=+ikz·h̃ /
    // J 项 ∂D_x/∂x=+(kx²/k)h̃ 等 — 旧 hx=+i·ky·h̃ 系 x/z 互换错位, 波峰
    // 水平堆积朝向/法线梯度方向/Jacobian 折叠位置全部错轴。
    float2 hx = -hi * ku.x;
    float2 hy = h;
    float2 hz = -hi * ku.y;
    float2 dhydx = hi * kv.x;
    float2 dhydz = hi * kv.y;
    float2 dhxdx = h * (kv.x * ku.x);
    float2 dhzdz = h * (kv.y * ku.y);
    float2 dhzdx = h * (kv.x * ku.y);
    // #2409 写入位置转置 (gidW=gid.yx): 本 FFT 管线 (行IFFT→转置→列IFFT
    // →UNPACK 行列直写 dispU[u][v]=f2[v][u]) 对写入位置 p 的谱分量输出图
    // 频率 = T·kv(p)。谱/色散/方向权重全部定义在 kv(gid) 域, 须使其落在
    // 输出图频率 kv(gid) (恒等: u↔世界x, v↔世界z, 与 VS/PS uv=xz·scale
    // 采样配套) → 写入位置 p = T·gid。Hermitian 对 (±gid 共轭) 经线性
    // 转置映射保持, 实场不破。
    fftBuf[FFTIDX(gid.y, gid.x, 0, 0, cascade, N).x] = float2(    hx.x -     hy.y,     hx.y +     hy.x);
    fftBuf[FFTIDX(gid.y, gid.x, 1, 0, cascade, N).x] = float2(    hz.x - dhydx.y,     hz.y + dhydx.x);
    fftBuf[FFTIDX(gid.y, gid.x, 2, 0, cascade, N).x] = float2(dhydz.x - dhxdx.y, dhydz.y + dhxdx.x);
    fftBuf[FFTIDX(gid.y, gid.x, 3, 0, cascade, N).x] = float2(dhzdz.x - dhzdx.y, dhzdz.y + dhzdx.x);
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
        // (#2804) z分量=波高hy: 原dhxdx全链零消费 — PS(fftWavesG/网格/surf)
        // 只读 xy梯度+w泡沫, 位移高度并装入z后海面PS单次采样即得
        // h+grad+foam (省每像素1次3D纹理采样×2级联); VS位移仍采dispU
        float hy = tile4[0][lid.y][lid.x].y * signShift;
        normU[id] = float4(grad, hy, foam);
    }
}

#elif defined(PASS_FOAM_INJECT)
// ============================================================================
// PASS_FOAM_INJECT — #2990 浮体水线沫源注入 foamBuf (沫场物质化)
//   事件经 CPU 变换到网格 uv 域 (与 ps_ocean 采样严格同源: 图片uv→ray→xz
//   −flowOff→·uvScale); 注入后与白帽源同场演化 (unpack: 衰减/增长/钳制),
//   沫属于水面 — 随场衰减原地散去, 不贴物体 (区别于逐帧几何叠加贴纸)。
//   injB: xy=网格uv(任意实数, 周期wrap), z=σ(uv域), w=强度; 每1线程1源,
//   2.5σ 邻域高斯 splat, 峰值=强度。多源同格非原子碰撞罕见, 丢失无害。
// ============================================================================
StructuredBuffer<float4> injB : register(t0);
RWStructuredBuffer<float> foamBuf : register(u0);

[numthreads(64, 1, 1)]
void main(uint3 gid : SV_DispatchThreadID) {
    if (gid.x >= (uint)i0.x) return;
    const uint N = (uint)MAP_SIZE;               // 编译期 = 当前 bank 分辨率
    const uint cascade = (uint)i0.y;
    float4 inj = injB[gid.x];
    float2 ctr = inj.xy * (float)N;              // uv→texel (可负/超界)
    float sigma = max(inj.z * (float)N, 0.75);   // σ texel (≥0.75 防退化)
    float str = inj.w;
    int cx = (int)floor(ctr.x), cy = (int)floor(ctr.y);
    int rad = (int)ceil(sigma * 2.5);
    for (int dy = -rad; dy <= rad; dy++) {
        for (int dx = -rad; dx <= rad; dx++) {
            float2 d = ctr - float2(cx + dx, cy + dy);
            float w = exp(-dot(d, d) / (2.0 * sigma * sigma));
            if (w < 0.005) continue;
            int wx = (cx + dx) % (int)N; if (wx < 0) wx += (int)N;
            int wy = (cy + dy) % (int)N; if (wy < 0) wy += (int)N;
            uint fidx = cascade * N * N + (uint)wy * N + (uint)wx;
            foamBuf[fidx] = clamp(foamBuf[fidx] + w * str, 0.0, 1.0);
        }
    }
}

#endif
