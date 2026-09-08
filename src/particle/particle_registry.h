#pragma once
// ============================================================================
// particle_registry.h — #1815 粒子动态变体注册表(主线程/任意线程安全)
//
// 职责:
//   1. 变体元信息(名字 cn/en + id)注册: 内置槽位覆盖(如纸片10槽) +
//      动态新增槽位(TEX_DYN_BASE..255);
//   2. i18n 翻译注册(6语言, I18n::setTranslation — UI 立即可见);
//   3. 每变体 Shader 参数(shape[4] 外形 / fallA[4]+fallB[4] 飘落物理),
//      落盘到 ParticleSystem variantParams 表(GL线程上传);
//   4. 粒子系统未就绪时的 pending 队列(脚本早于 GL 初始化执行 →
//      就绪后 flush);
//   5. rpcParticle 域实现(particle.register_variant / set_pixels /
//      set_params / set_mesh / emitters / info / ensure_slots ...)。
//
// 线程模型:
//   - 注册/参数写入: mutex 保护(任意线程);
//   - GL 应用(flush/上传): 仅粒子 owner 线程(main_dx11 pwPostJob 路由)。
// ============================================================================
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>  // nlohmann::json 是 using 别名(不可前向声明)

namespace particles {

// 每变体 Shader 参数(与 GLSL variantParams SSBO 布局一致: 4×vec4)
//   shape: [mode, aspect, scale, bend]   — VS 外形(形状模式/纵横比/缩放/弯曲)
//   fallA: [flutterMul, tumbleMul, yawSpin, swayAmp]  — CS 翻滚/摆动
//   fallB: [swayHz, glide, dragMul, massMul]          — CS 滑翔/阻力/质量
//   user:  [#1822 lua 自由通道] — 语义完全由 lua 注入的 shader 代码定义
//          (如报纸折角驱动/姿态锁定系数); 本体 VS/CS 内置逻辑零消费,
//          lua 低频 set_params 更新 → SSBO → GPU 每帧读取
struct VariantParams {
    float shape[4] = {0, 1, 1, 0};
    float fallA[4] = {1, 1, 0, 0};
    float fallB[4] = {0, 0, 1, 1};
    float user[4] = {0, 0, 0, 0};
    bool  custom = false;  // lua/外部设置过(区别于内置默认)
};

struct VariantMeta {
    int slot = -1;             // atlas 槽位
    int type = -1;             // ParticleType
    std::string id;            // 唯一 id(lua 脚本用)
    std::string cn, en;        // 名字(i18n key = cn, en 为英文翻译)
    VariantParams params;
};

class ParticleRegistry {
public:
    static ParticleRegistry& instance();

    // ---- 变体注册(线程安全) ----
    // slot<0 → 自动分配动态槽位(TEX_DYN_BASE..255); 返回实际槽位, -1=满/失败
    // translations: 可选 {lang: name} (ja_JP/fr_FR/de_DE/es_ES/en_US...)
    int defineVariant(int type, int slot, const std::string& id,
                      const std::string& cn, const std::string& en,
                      const std::map<std::string, std::string>& translations);

    // 名字查询(UI): type 的全部变体名(内置槽覆盖名优先, 动态槽位追加)
    // 返回变体总数; names[i] 为第 i 个变体(0基)的中文名(i18n key)
    int getVariantNames(int type, std::vector<std::string>& names) const;

    // 参数存取
    bool getParams(int type, int variantIdx, VariantParams& out) const;
    void setParams(int type, int variantIdx, const VariantParams& p);
    // type 全部变体参数快照(GL 上传用, 主线程/owner线程)
    void snapshotParams(int type, VariantParams out[16]) const;

    // 内置纸片10变体默认参数(=旧硬编码观感, 零回归基准)
    void initBuiltinPaperDefaults();

    bool hasCustomVariants(int type) const;

    // 变体域总数(供 cs_emit 随机发射域): max(内置默认数, 已注册变体数)
    // 内置: leaf=10, petal=12, rain=1, 其余有贴图域类型=10, 无域=1
    int variantDomainCount(int type) const;

private:
    ParticleRegistry() = default;
    mutable std::mutex mtx_;
    // [type][variantIdx] → 元信息; variantIdx = slot - typeTexBase(type)
    std::map<int, std::vector<VariantMeta>> variants_;
    std::map<int, std::vector<VariantParams>> params_;
};

// 每类型贴图基址(variantIdx = texIdx - base; 无变体贴图域返回-1)
// 与 particle_textures.h TEX_* 常量严格一致 — VS/CS uTexBase[17] 单源
int particleTypeTexBase(int type);

} // namespace particles

// rpc 域入口(定义在 particle_registry.cpp; 由 fcc_rpc.cpp 调用)
namespace fccrpc {
bool rpcParticle(const char* op, const nlohmann::json& args, nlohmann::json& out);
bool rpcFbx(const char* op, const nlohmann::json& args, nlohmann::json& out);
} // namespace fccrpc
