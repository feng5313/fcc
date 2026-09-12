// ============================================================================
// particle_registry.cpp — #1815 粒子动态变体注册表实现
//
// 第一部分: 元信息注册 + i18n + 参数存储 + rpcParticle(info/register_variant/
//           set_params/get_params 查询);
// 第二部分扩展: 像素上传(set_pixels)/变体mesh(set_mesh)/发射器操作
//           (emitters.add/remove/list)/槽位管理(ensure_slots/slot_info)/
//           kill_type — GPU 应用经 particleRunOnOwner 路由 owner 线程。
// ============================================================================
#define _CRT_SECURE_NO_WARNINGS
#include "particle_registry.h"

#include <nlohmann/json.hpp>
#include <cstring>
#include <cstdio>
#include <future>
#include <vector>
#include "i18n.h"
#include "log.h"
#include "particle_textures.h"
#include "particle_mesh.h"
#include "particle_system.h"
#include "particle_ui.h"       // particleRunOnOwner (#1778-R6 owner线程路由)
#include "insect_config.h"     // #1880(风主#8681): 昆虫RPC默认发光=ic.glow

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

// 公共版本(particle_system / main 等外部消费; uTexBase uniform 单源)
int particleTypeTexBase(int type) { return typeTexBase(type); }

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
    // #1815: 非压缩语义 — names[variantIdx] 与变体位严格对齐:
    //   names[v]=""(空串)=该变体未注册(UI回退内置名表); 返回值=最高注册位+1
    // (旧压缩数组把注册项前移, 消费方按下标对位时错位 → 面板/rpc变体名乱序根因)
    names.clear();
    std::lock_guard<std::mutex> lk(mtx_);
    auto it = variants_.find(type);
    if (it == variants_.end()) return 0;
    names.assign(it->second.size(), "");
    int count = 0;
    for (int v = 0; v < (int)it->second.size(); v++) {
        const auto& m = it->second[v];
        if (m.slot >= 0) {
            names[v] = m.cn;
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

// 变体域总数: 内置默认数 vs 注册变体数取大(cs_emit numVariants 扩域用)
int ParticleRegistry::variantDomainCount(int type) const {
    int builtin = 1;
    switch (type) {
        case 0: builtin = 10; break;  // Leaf
        case 1: builtin = 12; break;  // Petal
        case 7: builtin = 1;  break;  // Rain
        default:
            builtin = (typeTexBase(type) >= 0) ? 10 : 1;
            break;
    }
    std::vector<std::string> names;
    int n = getVariantNames(type, names);
    return n > builtin ? n : builtin;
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
// rpc 域: particle — 元信息注册/查询 + GPU 应用类操作(set_pixels/set_mesh/
// emitters/ensure_slots/kill_type)
// ============================================================================
namespace fccrpc {
using nlohmann::json;
using particles::particleRunOnOwner;      // #1778-R6 owner线程路由
using particles::onParticleOwnerThread;
using particles::particleRouteActive;

// ---- #1815: base64 解码(set_pixels 像素传输; JSON 路径对二进制不安全) ----
static bool b64Decode(const std::string& in, std::vector<uint8_t>& out) {
    static int8_t rev[256];
    static bool init = false;
    if (!init) {
        memset(rev, -1, sizeof(rev));
        const char* tbl = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        for (int i = 0; i < 64; i++) rev[(uint8_t)tbl[i]] = (int8_t)i;
        init = true;
    }
    out.clear();
    out.reserve(in.size() / 4 * 3 + 3);
    int val = 0, bits = 0;
    for (char c : in) {
        if (c == '=' || c == '\n' || c == '\r' || c == ' ') continue;
        int8_t d = rev[(uint8_t)c];
        if (d < 0) return false;
        val = (val << 6) | d;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back((uint8_t)(val >> bits));
        }
    }
    return true;
}

// ---- #1815: rpc线程同步执行owner线程任务(emitter增删需拿id/读列表) ----
// owner直跑(路由未激活/已在owner线程)零开销; 否则HTTP线程阻塞等owner消费
// (主循环每帧消费job队列, 等待≈≤1帧; fcc.rpc禁止在owner线程阻塞调用自身)
template <typename T>
static T rpcOnOwnerSync(std::function<T()> f, T failVal) {
    if (onParticleOwnerThread() || !particleRouteActive())
        return f();
    std::promise<T> pr;
    auto fut = pr.get_future();
    particleRunOnOwner([&pr, &f] { pr.set_value(f()); });
    return fut.get();
}
static void rpcOnOwnerAsync(std::function<void()> f) {
    particleRunOnOwner(std::move(f));
}

// ---- #1815: rpc构造EmitterConfig(类型物理/特效默认 + json字段覆盖) ----
static particles::EmitterConfig rpcMakeEmitter(const json& args) {
    using namespace particles;
    int type = args.value("type", 0);
    EmitterConfig cfg;
    cfg.type = (type >= 0 && type < (int)ParticleType::Count)
                   ? (ParticleType)type : ParticleType::Leaf;
    TypeParams tp = getDefaultParams(cfg.type);
    getDefaultVfx(cfg.type, cfg.vfxA, cfg.vfxB, cfg.vfxC);
    cfg.vfxD = getDefaultVfxD(cfg.type);
    cfg.vfxE = getDefaultVfxE(cfg.type);
    cfg.vfxF = getDefaultVfxF(cfg.type);
    // #1880(风主#8681): 昆虫锁定变体时发光默认=ic.glow(虚幻种类1.0/其他0) —
    // VS已改vfxB绝对控制(0=熄灭, 无isv>=8回退), RPC路径需与面板
    // (applyTypeDefaults: vfxB_=ic.glow)同源给默认, 否则炫彩蝶/小精灵RPC添加不发光
    if (cfg.type == ParticleType::Insect && cfg.textureIndex >= 0)
        cfg.vfxB = InsectConfigManager::instance().get(cfg.textureIndex).glow;
    cfg.breezeScale = getDefaultBreeze(cfg.type);
    cfg.airwaveScale = getDefaultAirwave(cfg.type);
    cfg.pixelCollision = getDefaultPixelCollision(cfg.type);
    cfg.massOverride = getDefaultMass(cfg.type);
    cfg.sizeOverride = tp.sizeBase;
    cfg.lifeOverride = tp.lifeBase;
    cfg.speedOverride = tp.speedBase;
    cfg.gravityOverride = tp.gravity;
    cfg.windFactorOverride = tp.windFactor;
    cfg.textureIndex = -1;          // 默认随机变体(cs_emit 域=variantDomainCount)
    // 默认发射区: 全图(Box, 世界坐标原点=屏幕中心)
    cfg.shape = EmitterShape::Box;
    cfg.posX = 0; cfg.posY = 0; cfg.posZ = 0;
    cfg.sizeX = 900; cfg.sizeY = 560; cfg.sizeZ = 60;
    cfg.dirY = -1;
    cfg.emitRate = 30.0f;
    cfg.maxParticles = 800;
    // json 覆盖(常见字段; 未提供保持默认)
    auto rdF = [&](const char* k, float& v) {
        if (args.contains(k)) v = args[k].get<float>();
    };
    auto rdI = [&](const char* k, int& v) {
        if (args.contains(k)) v = args[k].get<int>();
    };
    int shapeTmp = -1;
    rdI("shape_i", shapeTmp);
    if (shapeTmp >= 0 && shapeTmp <= 6) cfg.shape = (EmitterShape)shapeTmp;
    rdF("posX", cfg.posX); rdF("posY", cfg.posY); rdF("posZ", cfg.posZ);
    rdF("sizeX", cfg.sizeX); rdF("sizeY", cfg.sizeY); rdF("sizeZ", cfg.sizeZ);
    rdF("emitRate", cfg.emitRate);
    rdI("maxParticles", cfg.maxParticles);
    rdF("dirX", cfg.dirX); rdF("dirY", cfg.dirY); rdF("dirZ", cfg.dirZ);
    rdF("coneAngle", cfg.coneAngle);
    rdI("textureIndex", cfg.textureIndex);   // 相对变体索引0-15(锁定); -1=随机
                                               // (uploadEmitterData: 绝对槽=tp.textureIndex+此值)
    // #1822(风主#8503调试加固): 越界textureIndex曾致绝对槽=32+39=71(越入type6
    // 花瓣贴图域)+fvidx=clamp(71-32,0,15)=15未注册变体(内置默认参数) → 银白
    // 卷曲大片+注入(38-41条件)全失效且kill后30/s重发难排查。防御: 超0-15钳0,
    // 保留-1随机语义 — 调试API必须稳健, 拒绝制造悬案
    if (cfg.textureIndex > 15 || cfg.textureIndex < -1) cfg.textureIndex = -1;
    rdF("gravityOverride", cfg.gravityOverride);
    rdF("windFactorOverride", cfg.windFactorOverride);
    rdF("sizeOverride", cfg.sizeOverride);
    rdF("lifeOverride", cfg.lifeOverride);
    rdF("speedOverride", cfg.speedOverride);
    rdF("massOverride", cfg.massOverride);
    rdF("colorHue", cfg.colorHue);
    rdF("colorSaturation", cfg.colorSaturation);
    rdF("colorLightness", cfg.colorLightness);
    rdF("colorAlpha", cfg.colorAlpha);
    rdF("vfxA", cfg.vfxA); rdF("vfxB", cfg.vfxB); rdF("vfxC", cfg.vfxC);
    rdF("vfxD", cfg.vfxD); rdF("vfxE", cfg.vfxE); rdF("vfxF", cfg.vfxF);
    rdF("breezeScale", cfg.breezeScale);
    rdF("airwaveScale", cfg.airwaveScale);
    rdF("viewAngle", cfg.viewAngle);
    rdF("lightDirStr", cfg.lightDirStr); // #1846c: 调试注入光照强度(彩虹清晰度系数验证)
    rdI("emitPositionMode", cfg.emitPositionMode);
    return cfg;
}

bool rpcParticle(const char* op, const json& args, json& out) {
    using namespace particles;
    auto& reg = ParticleRegistry::instance();
    if (!strcmp(op, "info")) {
        json types = json::array();
        for (int t = 0; t <= 16; t++) {
            std::vector<std::string> names;
            int n = reg.getVariantNames(t, names);
            if (n <= 0 && particleTypeTexBase(t) < 0) continue;
            json entry;
            entry["type"] = t;
            json arr = json::array();
            int domain = reg.variantDomainCount(t);
            for (int i = 0; i < domain; i++) {
                json v;
                std::string nm = (i < n) ? names[i] : "";
                if (nm.empty()) {
                    v["cn"] = nullptr;
                } else {
                    v["cn"] = nm;
                }
                v["slot"] = particleTypeTexBase(t) + i;
                if (g_particleTextures) {
                    int slot = particleTypeTexBase(t) + i;
                    if (slot >= 0) {
                        int w = 0, h = 0;
                        g_particleTextures->getSlotDim(slot, w, h);
                        v["w"] = w; v["h"] = h;
                        v["generated"] = g_particleTextures->slotGenerated(slot);
                        v["uploaded"] = g_particleTextures->slotUploaded(slot);
                    }
                }
                arr.push_back(std::move(v));
            }
            entry["variants"] = std::move(arr);
            types.push_back(std::move(entry));
        }
        out["types"] = std::move(types);
        // 发射器列表 + 全局统计(emitters_ 非线程安全 → owner线程同步读)
        if (g_particleSystem) {
            ParticleSystem* fsSys = g_particleSystemFS;   // #1873: FS 全屏发射器并入枚举
            json ems = rpcOnOwnerSync<json>([fsSys] {
                json arr = json::array();
                auto dump = [&](ParticleSystem* sys, bool bias) {
                    if (!sys) return;
                    for (int i = 0; i < sys->getEmitterCount(); i++) {
                        const EmitterConfig& e = sys->getEmitter(i);
                        if (e.type == ParticleType::Count) continue;
                        json j;
                        j["id"] = bias ? (i | 0x40000000) : i;
                        j["type"] = (int)e.type;
                        j["rate"] = e.emitRate;
                        j["max"] = e.maxParticles;
                        j["tex"] = e.textureIndex;
                        j["fs"] = bias;
                        arr.push_back(std::move(j));
                    }
                };
                dump(g_particleSystem, false);
                dump(fsSys, true);
                return arr;
            }, json::array());
            out["emitters"] = std::move(ems);
            out["active_particles"] = g_particleSystem->getStats().activeParticles;
            // FS系统活跃粒子 — info诊断补齐(与emitters并入FS同例; 路由FS的
            // 发射器粒子在FS系统, 只看active_particles恒0误导)
            out["active_particles_fs"] = g_particleSystemFS
                                             ? g_particleSystemFS->getStats().activeParticles
                                             : 0;
            // #1822: 最近一次shader热重载(含Lua注入)编译成败 — 注入验证
            out["shader_reload_ok"] = g_particleSystem->lastShaderReloadOk();
            // #1822: 编译失败原因(驱动infoLog, 空串=无错) — 排障不再盲猜
            out["shader_reload_error"] = g_particleSystem->lastReloadError();
        }
        out["ready"] = g_particleSystem != nullptr;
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
        readVec("user", p.user);   // #1822: lua 自由通道(注入shader代码消费)
        reg.setParams(type, variant, p);
        // #1815: 参数写registry(权威源)后立即推GPU副本(线程安全; GL线程脏上传)
        if (g_particleSystem)
            g_particleSystem->setVariantParams(type, variant,
                                               p.shape, p.fallA, p.fallB, p.user);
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
        json shape = json::array(), fa = json::array(), fb = json::array(),
             fu = json::array();
        for (int i = 0; i < 4; i++) {
            shape.push_back(p.shape[i]);
            fa.push_back(p.fallA[i]);
            fb.push_back(p.fallB[i]);
            fu.push_back(p.user[i]);
        }
        out["shape"] = std::move(shape);
        out["fallA"] = std::move(fa);
        out["fallB"] = std::move(fb);
        out["user"] = std::move(fu);
        out["custom"] = p.custom;
        return true;
    }
    // #1873(风主): 导出atlas大纹理PNG — 贴图内容验证(path缺省temp/atlas.png)
    if (!strcmp(op, "export_atlas")) {
        if (!g_particleTextures) {
            out["error"] = "export_atlas: no textures";
            return true;
        }
        std::string path = args.value("path", "temp/atlas.png");
        out["ok"] = g_particleTextures->exportAtlasPNG(path.c_str());
        out["path"] = path;
        return true;
    }
    // === #1815: 程序化贴图 — Lua生成RGBA像素直接写入atlas槽位(异步上传GPU) ===
    if (!strcmp(op, "set_pixels")) {
        // args: {type, variant, w, h, pixels_b64} — w/h必须与槽位布局一致
        // (动态槽=128x128; 内置槽查slot_info; 尺寸不符拒绝)
        int type = args.value("type", -1);
        int variant = args.value("variant", -1);
        int base = particleTypeTexBase(type);
        if (base < 0 || variant < 0 || variant >= 16) {
            out["error"] = "set_pixels: invalid type/variant";
            return true;
        }
        if (!g_particleTextures) {
            out["error"] = "set_pixels: texture manager not ready";
            return true;
        }
        // #1873: 同set_mesh — GL上传必须owner路由激活(防rpc线程裸跑SEH)
        if (!particles::particleRouteActive()) {
            out["error"] = "set_pixels: owner route not active yet (retry)";
            return true;
        }
        int w = args.value("w", 0), h = args.value("h", 0);
        std::string b64 = args.value("pixels_b64", "");
        std::vector<uint8_t> px;
        if (w <= 0 || h <= 0 || b64.empty() || !b64Decode(b64, px) ||
            (int)px.size() < w * h * 4) {
            out["error"] = "set_pixels: invalid pixels_b64/w/h";
            return true;
        }
        int slot = variantAtlasSlot(base, variant);
        int sw = 0, sh = 0;
        g_particleTextures->getSlotDim(slot, sw, sh);
        if (w != sw || h != sh) {
            out["error"] = "set_pixels: size mismatch (slot is " +
                           std::to_string(sw) + "x" + std::to_string(sh) +
                           ", given " + std::to_string(w) + "x" +
                           std::to_string(h) + ")";
            return true;
        }
        bool ok = g_particleTextures->setSlotPixelsAsync(slot, px.data(), w, h);
        out["ok"] = ok;
        if (!ok) out["error"] = "set_pixels: setSlotPixelsAsync failed";
        // #1873 鱼缸: set_pixels可能首登记槽rect(动态槽/新槽) — 推送atlasUVs到
        // 主+FS系统。旧态: atlasUVs_仅在init时setAtlasUVs一次快照, 后续
        // set_pixels的rect变更对渲染不可见 → FS侧faK=旧rect采样错区域
        // (多鱼同图案/白块, slot_info gen/up=true仍绿灯的"半同步"悬案根因)。
        if (ok) {
            if (g_particleSystem)
                g_particleSystem->setAtlasUVs(g_particleTextures->getAtlasUVs(),
                                              g_particleTextures->getAtlasCount());
            if (g_particleSystemFS)
                g_particleSystemFS->setAtlasUVs(
                    g_particleTextures->getAtlasUVs(),
                    g_particleTextures->getAtlasCount());
        }
        return true;
    }
    if (!strcmp(op, "slot_info")) {
        int type = args.value("type", -1);
        int variant = args.value("variant", 0);
        int base = particleTypeTexBase(type);
        if (base < 0 || variant < 0 || variant >= 16) {
            out["error"] = "slot_info: invalid type/variant";
            return true;
        }
        int slot = variantAtlasSlot(base, variant);   // #1873 动态槽映射
        out["slot"] = slot;
        if (g_particleTextures) {
            int w = 0, h = 0;
            g_particleTextures->getSlotDim(slot, w, h);
            out["w"] = w; out["h"] = h;
            out["generated"] = g_particleTextures->slotGenerated(slot);
            out["uploaded"] = g_particleTextures->slotUploaded(slot);
        }
        return true;
    }
    // === #1815: 程序化模型 — Lua提交整type的每变体mesh(verts+indices) ===
    if (!strcmp(op, "set_mesh")) {
        // args: {type, variants: [{verts:[x,y,z,u,v,nx,ny,nz ×N], indices:[i0,i1,i2...]}, ...≤16]}
        int type = args.value("type", -1);
        if (type < 0 || type >= (int)ParticleType::Count) {
            out["error"] = "set_mesh: invalid type";
            return true;
        }
        if (!g_particleMeshes || !g_particleSystem) {
            out["error"] = "set_mesh: mesh library not ready";
            return true;
        }
        // #1873: owner路由未激活时rpcOnOwnerAsync会直跑在rpc线程 — setMeshData
        // 的GL调用离开owner上下文=SEH"unknown exception"(启动时序race, 07:57实测
        // 同二进制时好时坏)。路由未就绪报错, lua侧0.6s重试自愈。
        if (!particles::particleRouteActive()) {
            out["error"] = "set_mesh: owner route not active yet (retry)";
            return true;
        }
        if (!args.contains("variants") || !args["variants"].is_array() ||
            args["variants"].empty()) {
            out["error"] = "set_mesh: missing variants array";
            return true;
        }
        const auto& vars = args["variants"];
        if ((int)vars.size() > 16) {
            out["error"] = "set_mesh: too many variants (max 16)";
            return true;
        }
        // 预解析+校验(rpc线程; 避免owner线程抛异常)
        struct MeshIn { std::vector<MeshVertex> verts;
                        std::vector<uint16_t> idx; };
        std::vector<MeshIn> parsed;
        for (const auto& v : vars) {
            MeshIn m;
            if (!v.contains("verts") || !v["verts"].is_array() ||
                v["verts"].size() % 8 != 0) {
                out["error"] = "set_mesh: verts must be flat array of 8 floats/vertex";
                return true;
            }
            const auto& va = v["verts"];
            int nv = (int)va.size() / 8;
            m.verts.resize(nv);
            for (int i = 0; i < nv; i++) {
                MeshVertex& mv = m.verts[i];
                mv.x = va[i*8+0].get<float>();
                mv.y = va[i*8+1].get<float>();
                mv.z = va[i*8+2].get<float>();
                mv.u = va[i*8+3].get<float>();
                mv.v = va[i*8+4].get<float>();
                mv.nx = va[i*8+5].get<float>();
                mv.ny = va[i*8+6].get<float>();
                mv.nz = va[i*8+7].get<float>();
            }
            if (v.contains("indices") && v["indices"].is_array()) {
                m.idx.reserve(v["indices"].size());
                for (const auto& ii : v["indices"]) {
                    int iv = ii.get<int>();
                    if (iv < 0 || iv >= nv) {
                        out["error"] = "set_mesh: index out of range";
                        return true;
                    }
                    m.idx.push_back((uint16_t)iv);
                }
            } else {
                // 无索引: 顶点直通
                m.idx.resize(nv);
                for (int i = 0; i < nv; i++) m.idx[i] = (uint16_t)i;
            }
            if (m.idx.empty() || m.idx.size() % 3 != 0) {
                out["error"] = "set_mesh: indices must be triangles";
                return true;
            }
            parsed.push_back(std::move(m));
        }
        // 写库 + 路由owner线程全量重传(mesh库与GL均owner管理)
        rpcOnOwnerAsync([type, parsed = std::move(parsed)] {
            ParticleMesh* dst = g_particleMeshes->mutableMesh(type);
            if (!dst) return;
            dst->vertices.clear();
            dst->indices.clear();
            dst->variantOffsets.clear();
            int off = 0;
            for (const auto& m : parsed) {
                dst->variantOffsets.push_back(off);
                for (uint16_t i : m.idx) dst->indices.push_back(i);
                for (const auto& mv : m.verts) dst->vertices.push_back(mv);
                off += (int)m.idx.size();
            }
            dst->variantOffsets.push_back(off);   // 末项=总展开数
            dst->textureIndex = particleTypeTexBase(type);
            g_particleSystem->setMeshData(g_particleMeshes->getAllMeshes(),
                                          g_particleMeshes->getMeshCount());
            // #1873 鱼缸: mode5发射器路由全屏粒子第二系统(g_particleSystemFS),
            // 其mesh SSBO在init时拷贝内置数据(L281 particle_ui.cpp) —
            // set_mesh必须同步重传, 否则FS系统的鱼读旧mesh+错配nv=渲染碎片
            if (g_particleSystemFS)
                g_particleSystemFS->setMeshData(g_particleMeshes->getAllMeshes(),
                                                g_particleMeshes->getMeshCount());
        });
        out["ok"] = true;
        out["variants"] = (int)parsed.size();
        return true;
    }
    // === #1873: 世界域查询 — lua生态位布局动态适配(全屏FS系统世界=窗口物理域) ===
    if (!strcmp(op, "world_info")) {
        auto dumpSys = [](ParticleSystem* ps) -> nlohmann::json {
            nlohmann::json j;
            if (!ps) { j = nullptr; return j; }
            int rw, rh, ww, wh;
            ps->getScreenSize(rw, rh);
            ps->getWorldScreenSize(ww, wh);
            j["rtW"] = rw; j["rtH"] = rh;
            j["worldW"] = ww; j["worldH"] = wh;
            return j;
        };
        out["ok"] = true;
        out["main"] = dumpSys(g_particleSystem);
        out["fs"] = dumpSys(g_particleSystemFS);
        return true;
    }
    // === #1873: FS系统发射器清单+状态 — debug-server"列举全屏粒子"API ===
    // HTTP: /rpc/particle/fs_list 或 /rpc/fs/list; lua: fcc.rpc('particle','fs_list')
    // owner线程同步读(FS发射器数组非线程安全)。
    if (!strcmp(op, "fs_list")) {
        ParticleSystem* fsSys = g_particleSystemFS;
        json ems = rpcOnOwnerSync<json>([fsSys] {
            json arr = json::array();
            if (!fsSys) return arr;
            for (int i = 0; i < fsSys->getEmitterCount(); i++) {
                const EmitterConfig& e = fsSys->getEmitter(i);
                if (e.type == ParticleType::Count) continue;
                json j;
                j["id"] = i | 0x40000000;
                j["type"] = (int)e.type;
                j["rate"] = e.emitRate;
                j["max"] = e.maxParticles;
                j["tex"] = e.textureIndex;
                j["mode"] = e.emitPositionMode;
                j["viewAngle"] = e.viewAngle;
                j["pos"] = {e.posX, e.posY, e.posZ};
                j["size"] = {e.sizeX, e.sizeY, e.sizeZ};
                j["vfx"] = {e.vfxA, e.vfxB, e.vfxC, e.vfxD, e.vfxE, e.vfxF};
                arr.push_back(std::move(j));
            }
            return arr;
        }, json::array());
        out["ok"] = true;
        out["count"] = ems.size();
        out["emitters"] = std::move(ems);
        out["active"] = fsSys ? fsSys->getStats().activeParticles : 0;
        if (fsSys) {
            int rw, rh, ww, wh;
            fsSys->getScreenSize(rw, rh);
            fsSys->getWorldScreenSize(ww, wh);
            out["rt"] = {rw, rh};
            out["world"] = {ww, wh};
        }
        return true;
    }
    // === #1873: mesh数据链诊断 — 主/FS两系统的type元数据快照 ===
    if (!strcmp(op, "mesh_info")) {
        int type = args.value("type", -1);
        if (type < 0 || type >= (int)ParticleType::Count) {
            out["error"] = "mesh_info: invalid type";
            return true;
        }
        auto dumpSys = [type](ParticleSystem* ps) -> nlohmann::json {
            nlohmann::json j;
            if (!ps) { j = nullptr; return j; }
            int off, cnt, varMax;
            ps->debugMeshMeta(type, off, cnt, varMax);
            j["offset"] = off; j["count"] = cnt; j["varMax"] = varMax;
            return j;
        };
        out["ok"] = true;
        out["main"] = dumpSys(g_particleSystem);
        out["fs"] = dumpSys(g_particleSystemFS);
        return true;
    }
    if (!strcmp(op, "ensure_slots")) {
        // args: {type, count?} — 内置槽程序化异步生成; 动态槽由set_pixels提供
        int type = args.value("type", -1);
        int base = particleTypeTexBase(type);
        if (base < 0) {
            out["error"] = "ensure_slots: type has no texture domain";
            return true;
        }
        if (!g_particleTextures) {
            out["error"] = "ensure_slots: texture manager not ready";
            return true;
        }
        int count = args.value("count", reg.variantDomainCount(type));
        if (count < 1) count = 1;
        if (base + count > TEX_SLOT_CAPACITY) count = TEX_SLOT_CAPACITY - base;
        g_particleTextures->ensureSlots(base, count);
        out["ok"] = true;
        out["base"] = base;
        out["count"] = count;
        return true;
    }
    if (!strcmp(op, "kill_type")) {
        int type = args.value("type", -1);
        if (type < 0 || type >= (int)ParticleType::Count || !g_particleSystem) {
            out["error"] = "kill_type: invalid type";
            return true;
        }
        // #1873: 双系统一并清 (FS 全屏鱼缸的永生粒子同样需要清场)
        rpcOnOwnerAsync([type] {
            g_particleSystem->killTypeParticles(type);
            if (g_particleSystemFS) g_particleSystemFS->killTypeParticles(type);
        });
        out["ok"] = true;
        return true;
    }
    if (!strcmp(op, "kill_all")) {
        // #1837: 清发射器+已出生粒子一并清除 (clear只删发射器, 已出生粒子
        // 按寿命继续存在 — 永生粒子会永远滞留画面)
        if (!g_particleSystem) {
            out["error"] = "kill_all: system not ready";
            return true;
        }
        rpcOnOwnerAsync([] {
            g_particleSystem->killAllParticles();
        });
        out["ok"] = true;
        return true;
    }
    if (!strcmp(op, "select_type")) {
        // #1815(#8437面板联动验收): 面板程序化切类型 — 与点击类型按钮完全
        // 同路径(applyTypeDefaults内部自动路由owner线程: ensureSlots+全量默认)
        int type = args.value("type", -1);
        if (type < 0 || type >= (int)ParticleType::Count) {
            out["error"] = "select_type: invalid type";
            return true;
        }
        if (!g_particleUI) {
            out["error"] = "select_type: particle UI not ready";
            return true;
        }
        g_particleUI->applyTypeDefaults(type);
        out["ok"] = true;
        out["type"] = type;
        return true;
    }
    if (!strcmp(op, "select_variant")) {
        // #1815(#8437): 面板程序化选变体(模型分类滑条) — {type, variant0基}
        // owner线程: 全量重置到type默认 + paramTexIdx_=variant+1 + 重建发射器
        int type = args.value("type", -1);
        int variant = args.value("variant", 0);
        if (type < 0 || type >= (int)ParticleType::Count || variant < 0 ||
            variant >= 16) {
            out["error"] = "select_variant: invalid type/variant";
            return true;
        }
        if (!g_particleUI) {
            out["error"] = "select_variant: particle UI not ready";
            return true;
        }
        // 两步串行owner线程执行: applyTypeDefaults(self-route直跑)+
        // setPanelVariant(paramTexIdx_写+rebuildCurrentSlotEmitter需GL)
        rpcOnOwnerAsync([type, variant] {
            g_particleUI->applyTypeDefaults(type);
            g_particleUI->setPanelVariant(variant + 1);
        });
        out["ok"] = true;
        out["type"] = type;
        out["variant"] = variant;
        return true;
    }
    // === #1815: 发射器管理(Lua远程添加/删除/查询粒子发射器) ===
    // === #1873(风主"鱼缸全屏"): FS 双系统路由 — 与 particle_ui.cpp 的
    // kFsIdBase 高位标记约定一致: emitPositionMode==5 或 args.system=="fs"
    // → 发射器加入 g_particleSystemFS(全屏独立世界), 返回 id 带高位偏移;
    // remove/kill_type/info 按同一约定解析路由。FS 未就绪回退主系统。
    if (!strcmp(op, "emitters.add")) {
        if (!g_particleSystem) {
            out["error"] = "emitters.add: particle system not ready";
            return true;
        }
        EmitterConfig cfg = rpcMakeEmitter(args);
        bool toFs = cfg.emitPositionMode == 5 || args.value("system", "") == "fs";
        if (toFs && !g_particleSystemFS) toFs = false;   // FS 未就绪回退主系统
        // 贴图槽位预生成(异步; 随机变体域=variantDomainCount)
        if (g_particleTextures) {
            int base = particleTypeTexBase((int)cfg.type);
            if (base >= 0)
                g_particleTextures->ensureSlots(base,
                    reg.variantDomainCount((int)cfg.type));
        }
        int id = rpcOnOwnerSync<int>([cfg, toFs] {
            if (toFs) return g_particleSystemFS->addEmitter(cfg) | 0x40000000;
            return g_particleSystem->addEmitter(cfg);
        }, -1);
        out["id"] = id;
        out["fs"] = toFs;
        if (id < 0) out["error"] = "emitters.add failed";
        return true;
    }
    if (!strcmp(op, "emitters.remove")) {
        int id = args.value("id", -1);
        bool toFs = (id & 0x40000000) != 0;
        ParticleSystem* sys = toFs ? g_particleSystemFS : g_particleSystem;
        if (!sys || id < 0) {
            out["error"] = "emitters.remove: invalid id";
            return true;
        }
        int raw = toFs ? (id & ~0x40000000) : id;
        rpcOnOwnerAsync([sys, raw] {
            sys->removeEmitter(raw);
        });
        out["ok"] = true;
        return true;
    }
    if (!strcmp(op, "emitters.clear")) {
        if (!g_particleSystem) {
            out["error"] = "emitters.clear: particle system not ready";
            return true;
        }
        bool fs = args.value("system", "") == "fs";
        if (fs && !g_particleSystemFS) {
            out["error"] = "emitters.clear: fs system not ready";
            return true;
        }
        rpcOnOwnerAsync([fs] {
            if (fs) { g_particleSystemFS->clearEmitters(); return; }
            g_particleSystem->clearEmitters();
            // #1873 鱼缸: 主系统clear同步清面板slot组记录 — 否则
            // syncAllEmitterTransforms每帧按slot组+面板默认参数重建发射器,
            // lua RPC管理的发射器体系被面板默认鱼顶替(发射器管理状态复位语义)
            if (g_particleUI) g_particleUI->clearPanelSlotGroups();
        });
        out["ok"] = true;
        return true;
    }
    out["error"] = std::string("particle: unknown op '") + op + "'";
    return true;
}

// rpcFbx 完整实现已迁移至 src/fbx_rpc.cpp (#1815 2.7)

} // namespace fccrpc
