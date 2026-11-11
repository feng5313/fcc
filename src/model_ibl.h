// ============================================================================
// model_ibl.h — 模型IBL环境立方图 (#2566)
//
// CPU烘焙模式: sky_common.hlsl skSkyRadiance 同源CPU翻译 → 128²×6面
// RGBA16F + CPU box 2×2 mip链 → CreateTexture2D 全mip初始数据一次成型。
// 选型依据: GPU bake在本项目两设备(主/worker)上均不可靠 — GenerateMips
// 不生成mip链、全屏SV_VertexID draw遇残留状态被驱动静默丢弃、同纹理
// SRV读+RTV写hazard — CPU路径零运行期GPU bake、确定性、脏才bake <1ms,
// 与 dx11_sky #2100 CPU烘焙同构。消费方 pbr_core.hlsl (t45 uEnvRad)。
#pragma once
#include <atomic>
#include <cstddef>

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11ShaderResourceView;
struct ID3D11Texture2D;

namespace modelibl {

// 运行期全局开关 (FCC_MODEL_IBL/_STR/_SHADOW/_STR/_SUN_WEATHER 环境变量,
// 默认: IBL开/强度1/阴影关/阴影强度0.75/太阳用天气方向关)
struct Settings {
    std::atomic<int> iblEnabled{1};
    std::atomic<float> iblStrength{1.0f};
    std::atomic<int> shadowEnabled{0};
    std::atomic<float> shadowStrength{0.75f};
    std::atomic<int> sunFromWeather{0};
};

constexpr int kSize = 128;     // 每面边长
constexpr int kMips = 8;       // 128..1 全链
constexpr float kRadScale = 1.60f;   // IBL亮度补偿: 旧1.30标在旧膨胀辐射上, 换物理
                                     // 单散射辐射后按半球实测亮度比≈1.6同源补偿

// 每设备一份 (主设备=main()单例; worker设备调用方自持)
class Env {
public:
    // 脏才重烘 (太阳方向/浑浊度/月光变化); 数据由CPU生成后一次性
    // CreateTexture2D(全mip初始数据) — ctx参数保留以兼容调用方, 内部不使用。
    bool maybeBake(ID3D11Device* dev, ID3D11DeviceContext* ctx,
                   const float* sunDir, float turbidity,
                   const float* moonCol, float moonI, long long frameId);
    ID3D11ShaderResourceView* srv() const { return srv_; }

private:
    void destroy();
    ID3D11Device* dev_ = nullptr;
    ID3D11Texture2D* tex_ = nullptr;
    ID3D11ShaderResourceView* srv_ = nullptr;
    // 烘焙基线 (脏检测)
    float lastSun_[3] = {0.0f, 0.0f, 0.0f};
    float lastTurb_ = -1.0f;
    float lastMoonCol_[3] = {0.0f, 0.0f, 0.0f};
    float lastMoonI_ = -1.0f;
    bool bakedOnce_ = false;
    long long lastBakeFrame_ = -1;
    // 上次烘焙尝试的墙钟ms (0=未尝试); 脏更新限频节流 #2570
    unsigned long long lastBakeMs_ = 0;
};

Settings& settings();   // FCC_MODEL_* 环境变量初始化(进程一次)
Env& main();            // 主设备单例

} // namespace modelibl
