// ============================================================================
// particle_registry.cpp — #1815 粒子动态变体注册表实现
//
// 第一部分: 元信息注册 + i18n + 参数存储 + rpcParticle(info/register_variant/
//           set_params/info 查询);
// 第二部分扩展: 像素上传/变体mesh/发射器操作(见下方 rpc 分发表 — GPU 应用经
//           main_dx11 的 owner 线程路由)。
// ============================================================================
#define _CRT_SECURE_NO_WARNINGS
#include "particle_registry.h"

#include <nlohmann/json.hpp>
#include <cstring>
#include "i18n.h"
#include "log.h"

namespace particles {

// 每类型贴图基址(variantIdx = slot - texBase)
// 与 particle_textures.h TEX_* 常量严格一致(纸片=32, 昆虫=148, ...)
static int typeTexBase(int type) {
    switch (type) {
        case 0: return 0;    // Leaf   TEX_LEAF_BASE
        case 1: return 10;   // Petal  TEX_PETAL_BASE
        case 2: return 22;   // Dandelion TEX_DAND_BASE
        case 3: return 32;   // Paper  TEX_PAPER_BASE
        case 4: return 42;   // Spark  TEX_SPARK_BASE
        case 5: return 52;   // Bird   TEX_FLY_BASE
        case 6: return 62;   // Snow(鱼群) TEX_SNOW_BASE
        case 7: return 72;   // Rain   TEX_RAIN_BASE
        case 8: return 82;   // Hail   TEX_HAIL_BASE
        case 9: return 92;   // Lightning TEX_LIGHT_BASE
        case 10: return 102; // Fire   TEX_FIRE_BASE
        case 11: return 112; // Steam  TEX_STEAM_BASE
        case 12: return 122; // Smoke  TEX_SMOKE_BASE
        case 13: return 132; // Firework TEX_FW_BASE
        case 16: return 148; // Insect TEX_INSECT_BASE
        default: return -1;  // 无变体贴图域(Ripple 等)
    }
}

int ParticleRegistry::defineVariant(
    int type, int slot, const std::string& id, const std::string& cn,
    const std::string& en,
    const std::map<std::string, std::string>& translations) {
    int base = typeTexBase(type);
    if (base < 0 || cn.empty()) return -1;
    std::lock_guard<std::mutex> lk(mtx_);
    auto& list = variants_[type];
    auto& plist = params_[type];
    if (list.empty()) {
        list.resize(16);   // 每类型变体容量 16(内置10 + 动态6)
        plist.resize(16);
    }
    // slot<0 → 分配动态槽位: 优先 type 内第 10..15 变体位(对应 atlas 动态槽)
    if (slot < 0) {
        for (int v = 10; v < 16; v++) {
            if (list[v].slot < 0) { slot = base + v; break; }
        }
        if (slot < 0) return -1;  // 该类型动态位已满
    }
    int vIdx = slot - base;
    if (vIdx < 0 || vIdx >= 16) return -1;
    list[vIdx].slot = slot;
    list[vIdx].type = type;
    list[vIdx].id = id;
    list[vIdx].cn = cn;
    list[vIdx].en = en.empty() ? cn : en;
    // i18n 注册: key=cn(中文即缺省), en_US→en, 其余语言来自 translations
    try {
        auto& i18n = I18n::instance();
        i18n.setTranslation("zh_CN", cn, cn);
        i18n.setTranslation("en_US", cn, list[vIdx].en);
        for (const auto& [lang, name] : translations)
            i18n.setTranslation(lang, cn, name);
    } catch (...) {
    }
    return slot;
}

int ParticleRegistry::getVariantNames(int type,
                                      std::vector<std::string>& names) const {
    names.clear();
    std::lock_guard<std::mutex> lk(mtx_);
    auto it = variants_.find(type);
    if (it == variants_.end()) return 0;
    int count = 0;
    for (int v = 0; v < (int)it->second.size(); v++) {
        const auto& m = it->second[v];
        if (m.slot >= 0) {
            names.push_back(m.cn);
            count = v + 1;
        }
    }
    return count;
}

bool ParticleRegistry::getParams(int type, int variantIdx,
                                 VariantParams& out) const {
    std::lock_guard<std::mutex> lk(mtx_);
    auto it = params_.find(type);
    if (it == params_.end() || variantIdx < 0 ||
        variantIdx >= (int)it->second.size())
        return false;
    out = it->second[variantIdx];
    return true;
}

void ParticleRegistry::setParams(int type, int variantIdx,
                                 const VariantParams& p) {
    std::lock_guard<std::mutex> lk(mtx_);
    auto& plist = params_[type];
    if (plist.empty()) plist.resize(16);
    if (variantIdx < 0 || variantIdx >= 16) return;
    plist[variantIdx] = p;
    plist[variantIdx].custom = true;
}

void ParticleRegistry::snapshotParams(int type, VariantParams out[16]) const {
    std::lock_guard<std::mutex> lk(mtx_);
    auto it = params_.find(type);
    if (it == params_.end()) {
        for (int i = 0; i < 16; i++)
            out[i] = VariantParams{};  // 全默认(=旧行为)
        return;
    }
    for (int i = 0; i < 16 && i < (int)it->second.size(); i++)
        out[i] = it->second[i];
}

bool ParticleRegistry::hasCustomVariants(int type) const {
    std::lock_guard<std::mutex> lk(mtx_);
    auto it = variants_.find(type);
    if (it == variants_.end()) return false;
    for (const auto& m : it->second)
        if (m.slot >= 0) return true;
    return false;
}

// 内置纸片10变体默认参数 = 旧硬编码观感(vs_particle_mesh pmode/paspect/pscale
// + cs_physics 纸片块常量), custom=false(语义: 未被脚本改过)
void ParticleRegistry::initBuiltinPaperDefaults() {
    std::lock_guard<std::mutex> lk(mtx_);
    auto& plist = params_[3];
    plist.resize(16);
    // vs_particle_mesh.glsl 旧表: pmode/ paspect/ pscale
    static const int   kMode[10]    = {0, 0, 1, 1, 2, 0, 3, 2, 1, 3};
    static const float kAspect[10]  = {1.4f, 0.7f, 1.0f, 0.5f, 1.2f,
                                       0.9f, 0.3f, 1.5f, 0.6f, 0.25f};
    static const float kScale[10]   = {1.0f, 0.85f, 0.95f, 0.7f, 1.1f,
                                       0.8f, 0.35f, 1.0f, 0.55f, 0.25f};
    for (int v = 0; v < 10; v++) {
        plist[v].shape[0] = (float)kMode[v];
        plist[v].shape[1] = kAspect[v];
        plist[v].shape[2] = kScale[v];
        plist[v].shape[3] = 0.0f;   // bend 缺省(VS 通用弯沿用原公式)
        // 飘落: 全 1.0 基准(cs_physics 纸片块原常量)
        plist[v].fallA[0] = 1.0f;   // flutterMul
        plist[v].fallA[1] = 1.0f;   // tumbleMul
        plist[v].fallA[2] = 0.0f;   // yawSpin 追加
        plist[v].fallA[3] = 0.0f;   // swayAmp 追加
        plist[v].fallB[0] = 0.0f;   // swayHz
        plist[v].fallB[1] = 0.0f;   // glide
        plist[v].fallB[2] = 1.0f;   // dragMul
        plist[v].fallB[3] = 1.0f;   // massMul
        plist[v].custom = false;
    }
}

ParticleRegistry& ParticleRegistry::instance() {
    static ParticleRegistry s_reg;
    static bool s_paperDefaults = [] {
        s_reg.initBuiltinPaperDefaults();
        return true;
    }();
    (void)s_paperDefaults;
    return s_reg;
}

} // namespace particles

// ============================================================================
// rpc 域: particle — 第一部分实现注册/查询; 第二部分扩展 GPU 应用类操作
// ============================================================================
namespace fccrpc {
using nlohmann::json;

bool rpcParticle(const char* op, const json& args, json& out) {
    auto& reg = particles::ParticleRegistry::instance();
    if (!strcmp(op, "info")) {
        json types = json::array();
        for (int t = 0; t <= 16; t++) {
            std::vector<std::string> names;
            int n = reg.getVariantNames(t, names);
            if (n <= 0) continue;
            json entry;
            entry["type"] = t;
            json arr = json::array();
            for (int i = 0; i < n; i++) arr.push_back(names[i]);
            entry["variants"] = std::move(arr);
            types.push_back(std::move(entry));
        }
        out["types"] = std::move(types);
        return true;
    }
    if (!strcmp(op, "register_variant")) {
        // args: {type, slot?(缺=动态分配), id, cn, en, translations?{lang:name}}
        if (!args.contains("type") || !args.contains("cn")) {
            out["error"] = "register_variant: missing type/cn";
            return true;
        }
        int type = args["type"].get<int>();
        int slot = args.value("slot", -1);
        std::string id = args.value("id", "");
        std::string cn = args["cn"].get<std::string>();
        std::string en = args.value("en", "");
        std::map<std::string, std::string> tr;
        if (args.contains("translations") && args["translations"].is_object()) {
            for (auto it = args["translations"].begin();
                 it != args["translations"].end(); ++it)
                tr[it.key()] = it.value().get<std::string>();
        }
        int got = reg.defineVariant(type, slot, id, cn, en, tr);
        if (got < 0) {
            out["error"] = "register_variant: type has no variant domain or "
                           "dynamic slots full";
            return true;
        }
        out["slot"] = got;
        return true;
    }
    if (!strcmp(op, "set_params")) {
        // args: {type, variant, shape?[4], fallA?[4], fallB?[4]}
        if (!args.contains("type") || !args.contains("variant")) {
            out["error"] = "set_params: missing type/variant";
            return true;
        }
        int type = args["type"].get<int>();
        int variant = args["variant"].get<int>();
        particles::VariantParams p;
        if (!reg.getParams(type, variant, p)) {
            out["error"] = "set_params: invalid type/variant";
            return true;
        }
        auto readVec = [&](const char* key, float dst[4]) {
            if (!args.contains(key) || !args[key].is_array()) return;
            const auto& a = args[key];
            for (int i = 0; i < 4 && i < (int)a.size(); i++)
                dst[i] = a[i].get<float>();
        };
        readVec("shape", p.shape);
        readVec("fallA", p.fallA);
        readVec("fallB", p.fallB);
        reg.setParams(type, variant, p);
        out["ok"] = true;
        return true;
    }
    if (!strcmp(op, "get_params")) {
        int type = args.value("type", -1);
        int variant = args.value("variant", -1);
        particles::VariantParams p;
        if (!reg.getParams(type, variant, p)) {
            out["error"] = "get_params: invalid type/variant";
            return true;
        }
        json shape = json::array(), fa = json::array(), fb = json::array();
        for (int i = 0; i < 4; i++) {
            shape.push_back(p.shape[i]);
            fa.push_back(p.fallA[i]);
            fb.push_back(p.fallB[i]);
        }
        out["shape"] = std::move(shape);
        out["fallA"] = std::move(fa);
        out["fallB"] = std::move(fb);
        out["custom"] = p.custom;
        return true;
    }
    out["error"] = std::string("particle: unknown op '") + op + "'";
    return true;
}

// 第一部分存根 — 第二部分(fbx_rpc.cpp)完整实现将替换链接符号
bool rpcFbx(const char* op, const json& args, json& out) {
    (void)args;
    out["error"] = std::string("fbx: not yet implemented (op='") + op + "')";
    return true;
}

} // namespace fccrpc
