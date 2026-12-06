// ============================================================================
// model_ibl.cpp — 模型IBL环境立方图: CPU烘焙 (#2566)
//
// sky_common.hlsl skSkyRadiance 同源CPU翻译 → 128²×6面 RGBA16F mip0 →
// CPU box 2×2 下采样 mip1..7 → CreateTexture2D 全mip初始数据一次成型。
// (GPU bake在本项目两设备均不可靠: GenerateMips不生成mip链、全屏
//  SV_VertexID draw遇残留状态被驱动静默丢弃、同纹理SRV+RTV写hazard —
//  CPU路径零运行期GPU bake、确定性、脏才bake <1ms; dx11_sky #2100同构)
//
// FCC_MODEL_IBL/_STR/_SHADOW/_STR/_SUN_WEATHER 环境开关(settings())。
// 消费方: pbr_core.hlsl t45 uEnvRad (粗端mip=辐照度, 按roughness选mip)。
// ============================================================================
#include "crt_safe.h"
#include "model_ibl.h"

#include "dx11_context.h"
#include "log.h"

#include <cmath>
#include <cstring>
#include <cstdlib>
#include <vector>

namespace modelibl {

namespace {

constexpr float kDegPerRad = 57.2957795f;

// 脏更新重烘焙限频间隔ms (#2570): autoCycle昼夜/拖时间滑条时太阳逐帧
// 移动触发脏判定, 限频防逐帧重烘焙; 环境光本身缓变, 500ms无视觉差异
constexpr unsigned long long kMinBakeIntervalMs = 500;

inline float clamp01(float x) { return x < 0.0f ? 0.0f : (x > 1.0f ? 1.0f : x); }
inline float clamp11(float x) {
    return x < -1.0f ? -1.0f : (x > 1.0f ? 1.0f : x);
}
inline float sstep(float a, float b, float x) {
    float t = clamp01((x - a) / (b - a));
    return t * t * (3.0f - 2.0f * t);
}
inline float lerp1(float a, float b, float t) { return a + (b - a) * t; }

// ---- float → IEEE half (round-to-truncate; 环境光精度足够) ----
unsigned short f2h(float f) {
    unsigned x;
    memcpy(&x, &f, 4);
    unsigned sign = (x >> 16) & 0x8000u;
    int e = int((x >> 23) & 0xFFu) - 127 + 15;
    unsigned man = x & 0x7FFFFFu;
    if (e <= 0) return (unsigned short)sign;                 // 下溢→0
    if (e >= 31) return (unsigned short)(sign | 0x7C00u);    // 上溢→inf
    return (unsigned short)(sign | ((unsigned)e << 10) | (man >> 13));
}

struct Vec3 {
    float x, y, z;
};
inline Vec3 v3(float x, float y, float z) { return {x, y, z}; }
inline Vec3 add(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline Vec3 sub(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline Vec3 mul(Vec3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
inline float dot3(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline float len(Vec3 a) { return sqrtf(dot3(a, a)); }
inline Vec3 norm(Vec3 a) {
    float l = len(a);
    return l > 1e-8f ? mul(a, 1.0f / l) : v3(0, 0, 0);
}
inline Vec3 lerp3(Vec3 a, Vec3 b, float t) {
    return {lerp1(a.x, b.x, t), lerp1(a.y, b.y, t), lerp1(a.z, b.z, t)};
}

inline Vec3 mulv(Vec3 a, Vec3 b) { return {a.x * b.x, a.y * b.y, a.z * b.z}; }
inline Vec3 expv(Vec3 a) { return {expf(a.x), expf(a.y), expf(a.z)}; }

// ---- sky_common.hlsl skAirMass 同源 (Kasten-Young) ----
float skyAirMass(float cosZenith) {
    float zDeg = acosf(clamp11(cosZenith)) * kDegPerRad;
    float denom = cosZenith + 0.50572f * powf(fmaxf(96.07995f - zDeg, 1.5f),
                                              -1.6364f);
    return 1.0f / fmaxf(denom, 0.02f);
}

// ---- sky_common.hlsl 大气常量 同源 (#2675/#12657 能量守恒单散射) ----
constexpr Vec3 kTauRayleigh = {0.034f, 0.104f, 0.222f};   // 瑞利光学厚度/气团 λ⁻⁴
constexpr float kTauAerosolK = 0.030f;                    // 浑浊度→气溶胶OD 幂律系数
constexpr float kTauAerosolPow = 1.3f;                    // 2≈洁净0.07/6≈霾0.49/10≈浓浊1.2
constexpr float kOmegaMin = 0.45f;                        // 单次散射反照率下限 (脏霾吸光压暗)
constexpr float kOmegaMax = 0.75f;                        // 上限 (浊雾端略升=灰白雾幕感)
constexpr Vec3 kRayleighTint = {0.041f, 0.163f, 1.0f};    // 分子散射天光色度
constexpr Vec3 kAerosolTint = {1.0f, 0.98f, 0.94f};       // 气溶胶雾霭色度
constexpr float kRayleighGain = 0.877f;
constexpr float kAerosolGain = 0.30f;
constexpr float kAerosolMulti = 2.5f;                     // 多散射填充上限 (有界)
constexpr float kPathCap = 6.5f;
constexpr float kSkyGain = 0.60f;

inline float tauAerosol(float turbidity) {
    return kTauAerosolK * powf(fmaxf(turbidity, 0.0f), kTauAerosolPow);
}
inline Vec3 tauVec(float tm, float dist) {
    return v3(-(kTauRayleigh.x + tm) * dist, -(kTauRayleigh.y + tm) * dist,
              -(kTauRayleigh.z + tm) * dist);
}

// ---- sky_common.hlsl skSunTransmit 同源 ----
Vec3 skySunTransmit(float sunDirY, float turbidity) {
    float tm = tauAerosol(turbidity);
    Vec3 trans = expv(tauVec(tm, skyAirMass(sunDirY)));
    float duskAmt = 1.0f - sstep(0.06f, 0.50f, sunDirY);
    float lum = dot3(trans, v3(0.299f, 0.587f, 0.114f));
    float boost = 1.0f + 0.7f * duskAmt;
    trans.x = fmaxf(lum + (trans.x - lum) * boost, 0.0f);
    trans.y = fmaxf(lum + (trans.y - lum) * boost, 0.0f);
    trans.z = fmaxf(lum + (trans.z - lum) * boost, 0.0f);
    return mul(trans, sstep(-0.12f, 0.02f, sunDirY));   // 太阳落下→归零
}

// ---- sky_common.hlsl skSkyRadiance 同源 ----
Vec3 skyRadiance(Vec3 rd, Vec3 sunDir, float turbidity, float moonI,
                 Vec3 moonCol) {
    float up = rd.y;
    float sunElev = sunDir.y;
    float dayF = sstep(-0.10f, 0.14f, sunElev);
    float duskF = expf(-fabsf(sunElev) * 5.5f);
    float twiF = sstep(-0.28f, -0.02f, sunElev) * (1.0f - dayF);
    float cosSun = dot3(rd, sunDir);
    float tm = tauAerosol(turbidity);
    float beta = (kTauRayleigh.x + kTauRayleigh.y + kTauRayleigh.z) / 3.0f + tm;
    float omega = lerp1(kOmegaMin, kOmegaMax, clamp01(turbidity / 10.0f));

    // 白天单散射场 (#12657 能量守恒): 总消光入射 + 饱和列深积分 + 同约定米氏相位
    float mv = fminf(skyAirMass(up), kPathCap);
    float amS = skyAirMass(fmaxf(sunElev, 0.02f));
    Vec3 inc = expv(tauVec(tm, amS));                       // 直射光束 (总消光)
    Vec3 midR = expv(tauVec(tm, (amS + mv) * 0.5f));        // 散射点→眼 (总消光)
    float colM = (1.0f - expf(-beta * mv)) / fmaxf(beta, 1e-4f);  // 列深积分(饱和)
    float phaseR = 0.75f * (1.0f + cosSun * cosSun);
    float gM = 0.76f;
    float phaseM = (1.0f - gM * gM)
                 / (4.0f * powf(fmaxf(1.0f + gM * gM - 2.0f * gM * cosSun,
                                      1e-3f), 1.5f));
    float fill = 1.0f + kAerosolMulti * (1.0f - expf(-beta * mv));
    float sigM = omega * tm;                                // 散射系数 (吸收1-ω)
    // #12672 多散射各向同性化: τM>0.12 雾幕完全各向同性 (不绑定太阳方位)
    float isoT = clamp01(tm / 0.12f);
    float phaseV = lerp1(phaseM, 1.0f, isoT);
    Vec3 field = add(mul(mulv(mulv(kRayleighTint, inc), midR),
                         kRayleighGain * mv * phaseR),
                     mul(mulv(kAerosolTint, inc),
                         kAerosolGain * sigM * colM * phaseV * fill));

    Vec3 zenNight = v3(0.0022f, 0.0045f, 0.011f);
    Vec3 horNight = v3(0.010f, 0.017f, 0.036f);
    Vec3 zenDusk = v3(0.10f, 0.10f, 0.26f);
    Vec3 horDusk = v3(1.00f, 0.32f, 0.07f);
    float gd = expf(-fmaxf(up, 0.0f) * 4.5f);
    Vec3 col = lerp3(lerp3(horNight, zenNight, clamp01(up * 3.0f)), field, dayF);
    col = lerp3(col, lerp3(zenDusk, horDusk, gd), duskF * 0.85f);
    col = lerp3(col, add(mul(col, 0.55f), v3(0.10f, 0.07f, 0.12f)), twiF * 0.5f);

    float ang = acosf(clamp11(cosSun));
    float mieAmt = lerp1(0.25f, 1.0f, duskF) *
                   lerp1(1.0f, 1.25f, clamp01(turbidity / 10.0f));
    Vec3 sunTint = skySunTransmit(sunElev, turbidity);
    float sunDisk = powf(clamp01(cosSun), 5120.0f) * 1.6f;
    float glow = expf(-ang * 60.0f) * 0.10f +
                 1.0f / (0.02f + ang * 55.0f) * 0.0006f;
    col = add(col, mul(sunTint, (sunDisk + glow) * mieAmt * dayF *
                                (0.35f + 0.65f * gd)));

    col = add(col, mul(moonCol, moonI * powf(clamp01(cosSun * 0.5f + 0.5f),
                                             5.0f) * 0.06f * (1.0f - dayF)));

    float below = sstep(0.0f, -0.18f, up);
    if (below > 0.0f) {
        float mvH = fminf(skyAirMass(0.02f), kPathCap);
        Vec3 hR = expv(tauVec(tm, (amS + mvH) * 0.5f));
        float colH = (1.0f - expf(-beta * mvH)) / fmaxf(beta, 1e-4f);
        float fillH = 1.0f + kAerosolMulti * (1.0f - expf(-beta * mvH));
        Vec3 horF = add(mul(mulv(mulv(kRayleighTint, inc), hR),
                            kRayleighGain * mvH * phaseR),
                        mul(mulv(kAerosolTint, inc),
                            kAerosolGain * sigM * colH * phaseV * fillH));
        col = lerp3(col, mul(horF, lerp1(0.65f, 0.30f, clamp01(tm / 0.5f))),
                    below * 0.85f);
    }
    return mul(col, kSkyGain);
}

// D3D cubemap面基向量 (与GPU版 kBasis 同表)
const float kBasis[6][9] = {
    {1, 0, 0, 0, 0, -1, 1, 0, 0},     // +X
    {-1, 0, 0, 0, 0, -1, -1, 0, 0},   // -X
    {1, 0, 0, 0, 0, 1, 0, 1, 0},      // +Y
    {1, 0, 0, 0, 0, -1, 0, -1, 0},    // -Y
    {1, 0, 0, 0, 1, 0, 0, 0, 1},      // +Z
    {-1, 0, 0, 0, 1, 0, 0, 0, -1},    // -Z
};

// CPU烘焙全mip: 返回 [face*mips+mip] 的 half 像素数据
std::vector<std::vector<unsigned short>> bakeAllMips(Vec3 sunDir, float turb,
                                                     Vec3 moonCol, float moonI) {
    constexpr int S = 128;
    constexpr int M = 8;
    // mip0: 逐像素方向采天空 (与GPU PSMain同方向公式)
    std::vector<float> rad((size_t)S * S * 6 * 4);
    for (int f = 0; f < 6; ++f) {
        Vec3 R = v3(kBasis[f][0], kBasis[f][1], kBasis[f][2]);
        Vec3 U = v3(kBasis[f][3], kBasis[f][4], kBasis[f][5]);
        Vec3 F = v3(kBasis[f][6], kBasis[f][7], kBasis[f][8]);
        for (int y = 0; y < S; ++y) {
            float v = (y + 0.5f) / (float)S;
            for (int x = 0; x < S; ++x) {
                float u = (x + 0.5f) / (float)S;
                Vec3 dir = norm(add(F, add(mul(R, u * 2.0f - 1.0f),
                                           mul(U, 1.0f - v * 2.0f))));
                Vec3 r = skyRadiance(dir, sunDir, turb, moonI, moonCol);
                size_t o = ((size_t)(f * S + y) * S + x) * 4;
                rad[o + 0] = fmaxf(r.x, 0.0f) * kRadScale;
                rad[o + 1] = fmaxf(r.y, 0.0f) * kRadScale;
                rad[o + 2] = fmaxf(r.z, 0.0f) * kRadScale;
                rad[o + 3] = 1.0f;
            }
        }
    }
    // box 2×2 下采样 mip1..7
    std::vector<float> chain[M];
    chain[0] = std::move(rad);
    for (int m = 1; m < M; ++m) {
        int ps = S >> (m - 1);
        int cs = S >> m;
        chain[m].assign((size_t)cs * cs * 6 * 4, 0.0f);
        const float* prev = chain[m - 1].data();
        float* cur = chain[m].data();
        for (int f = 0; f < 6; ++f) {
            size_t fo = (size_t)f * ps * ps * 4;
            size_t foC = (size_t)f * cs * cs * 4;
            for (int y = 0; y < cs; ++y) {
                for (int x = 0; x < cs; ++x) {
                    for (int c = 0; c < 4; ++c) {
                        float s = prev[fo + ((size_t)(2 * y) * ps + 2 * x) * 4 + c] +
                                  prev[fo + ((size_t)(2 * y) * ps + 2 * x + 1) * 4 + c] +
                                  prev[fo + ((size_t)(2 * y + 1) * ps + 2 * x) * 4 + c] +
                                  prev[fo + ((size_t)(2 * y + 1) * ps + 2 * x + 1) * 4 + c];
                        cur[foC + ((size_t)y * cs + x) * 4 + c] = s * 0.25f;
                    }
                }
            }
        }
    }
    // half编码 + subresource打包 [f*M+m]
    std::vector<std::vector<unsigned short>> out((size_t)6 * M);
    for (int f = 0; f < 6; ++f) {
        for (int m = 0; m < M; ++m) {
            int cs = S >> m;
            auto& sub = out[(size_t)f * M + m];
            sub.resize((size_t)cs * cs * 4);
            for (int y = 0; y < cs; ++y)
                for (int x = 0; x < cs; ++x)
                    for (int c = 0; c < 4; ++c)
                        sub[((size_t)y * cs + x) * 4 + c] =
                            f2h(chain[m][((size_t)(f * cs + y) * cs + x) * 4 + c]);
        }
    }
    return out;
}
} // namespace (helper: 天空公式/CPU烘焙)

// ---- Settings / 全局开关 (FCC_MODEL_* OS环境变量, 进程一次读取) ----
namespace {
int envInt(const char* k, int d) {
    const char* v = fcc::envGet(k);
    return v ? atoi(v) : d;
}
float envFloat(const char* k, float d) {
    const char* v = fcc::envGet(k);
    return v ? (float)atof(v) : d;
}
} // namespace

Settings& settings() {
    static Settings s;
    static bool once = [] {
        s.iblEnabled.store(envInt("FCC_MODEL_IBL", 1));
        s.iblStrength.store(envFloat("FCC_MODEL_IBL_STR", 1.0f));
        s.shadowEnabled.store(envInt("FCC_MODEL_SHADOW", 0));
        s.shadowStrength.store(envFloat("FCC_MODEL_SHADOW_STR", 0.75f));
        s.sunFromWeather.store(envInt("FCC_MODEL_SUN_WEATHER", 0));
        return true;
    }();
    (void)once;
    return s;
}

Env& main() {
    static Env e;
    return e;
}

// ---- Env ----
void Env::destroy() {
    if (srv_) { srv_->Release(); srv_ = nullptr; }
    if (tex_) { tex_->Release(); tex_ = nullptr; }
    bakedOnce_ = false;
    dev_ = nullptr;
}

bool Env::maybeBake(ID3D11Device* dev, ID3D11DeviceContext* /*ctx*/,
                    const float* sunDir, float turbidity,
                    const float* moonCol, float moonI, long long frameId) {
    if (!dev) return false;
    bool dirty = !bakedOnce_ ||
                 dot3(v3(lastSun_[0], lastSun_[1], lastSun_[2]),
                      v3(sunDir[0], sunDir[1], sunDir[2])) < 0.99995f ||
                 fabsf(lastTurb_ - turbidity) > 0.02f ||
                 fabsf(lastMoonI_ - moonI) > 0.01f;
    if (!dirty && srv_) return true;
    if (frameId == lastBakeFrame_ && srv_) return true;

    // #2570 重烘焙节流: 脏但窗口未到→沿用旧cubemap返回true, 下帧仍脏,
    // 窗口到期以最新参数烘焙→最终一致; 失败重试同样受节流防日志风暴;
    // 首次(未尝试过)立即烘焙。lastBakeMs_在尝试前记录(含失败)。
    unsigned long long nowMs = GetTickCount64();
    if (lastBakeMs_ != 0 && nowMs - lastBakeMs_ < kMinBakeIntervalMs)
        return srv_ != nullptr;
    lastBakeMs_ = nowMs;

    Vec3 sun = v3(sunDir[0], sunDir[1], sunDir[2]);
    Vec3 moon = v3(moonCol[0], moonCol[1], moonCol[2]);
    auto mips = bakeAllMips(sun, turbidity, moon, moonI);

    // 全mip初始数据一次成型 (6×8 subresource)
    D3D11_TEXTURE2D_DESC td{};
    td.Width = kSize;
    td.Height = kSize;
    td.MipLevels = kMips;
    td.ArraySize = 6;
    td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    td.MiscFlags = D3D11_RESOURCE_MISC_TEXTURECUBE;

    D3D11_SUBRESOURCE_DATA init[6 * kMips];
    for (int f = 0; f < 6; ++f) {
        for (int m = 0; m < kMips; ++m) {
            int cs = kSize >> m;
            auto& d = init[f * kMips + m];
            d.pSysMem = mips[(size_t)f * kMips + m].data();
            d.SysMemPitch = (UINT)(cs * 8);
            d.SysMemSlicePitch = 0;
        }
    }

    destroy();
    dev_ = dev;
    if (FAILED(dev->CreateTexture2D(&td, init, &tex_)) || !tex_) {
        dbgPrint("[model_ibl] CPU烘焙纹理创建失败\n");
        destroy();
        return false;
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = td.Format;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBE;
    sd.TextureCube.MostDetailedMip = 0;
    sd.TextureCube.MipLevels = kMips;
    if (FAILED(dev->CreateShaderResourceView(tex_, &sd, &srv_)) || !srv_) {
        dbgPrint("[model_ibl] CPU烘焙SRV创建失败\n");
        destroy();
        return false;
    }

    memcpy(lastSun_, sunDir, sizeof(lastSun_));
    lastTurb_ = turbidity;
    memcpy(lastMoonCol_, moonCol, sizeof(lastMoonCol_));
    lastMoonI_ = moonI;
    lastBakeFrame_ = frameId;
    bakedOnce_ = true;
    return true;
}

} // namespace modelibl
