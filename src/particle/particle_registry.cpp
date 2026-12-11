// ============================================================================
// particle_registry.cpp — 粒子动态变体注册表实现
//
// 第一部分: 元信息注册 + i18n + 参数存储 + rpcParticle(info/register_variant/
//           set_params/get_params 查询);
// 第二部分扩展: 像素上传(set_pixels)/变体mesh(set_mesh)/发射器操作
//           (emitters.add/remove/list)/槽位管理(ensure_slots/slot_info)/
//           kill_type — GPU 应用经 particleRunOnOwner 路由 owner 线程。
// ============================================================================
#define _CRT_SECURE_NO_WARNINGS
#include "crt_safe.h"
#include "particle_registry.h"

#include <nlohmann/json.hpp>
#include <algorithm>  // set_mouse_debug clamp/max
#include <array>    // rpcXgl: SSBO描述
#include <atomic>    // 变体补复活去抖原子标志
#include <chrono>    // 去抖时间戳
#include <cstring>
#include <cmath>   // 风场默认合成 sinf/cosf
#include <cstdio>
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>   // #15669 dump_fish: GetTempPathA

#include <future>
#include <map>
#include <set>
#include <thread>   // varRevive去抖legacy分片sleep
#include <vector>
#include "i18n.h"
#include "log.h"
#include "cache_paths.h"     // #2572R2: fccCacheDir — dyn_slots.txt v2持久分配器
#include "particle_textures.h"
#include "particle_mesh.h"
#include "m2p_cache.h"      // #3068: 鱼域m2p磁盘缓存(mesh/贴图指纹+读写)
#include "skin_gpu.h"             // publishGpuSkin(蒙皮导入)
#include "particle_scene_models.h"  // #2772: m2p统一管线资产(gpu_scene)
#include "particle_system.h"
#include "particle_ui.h"       // particleRunOnOwner (#1778-R6 owner线程路由)
#include "insect_config.h"     // #1880(风主#8681): 昆虫RPC默认发光=ic.glow
#include "../fbx_model.h"        // chromaKeyPixels/dilateTransparentPixels
#include "../fbx_scene_cache.h"  // set_texture_fbx/set_mesh_fbx 场景缓存
#include "../curve.h"            // register_type按名复活 — 全局
                                 // g_overlay/g_imgPartMtx限定名引用(按名槽位id
                                 // 校正+当前媒体restoreFromPersisted重建发射器)
#include "../viewer.h"           // g_viewer.requestParticleInit — 纯RPC场景kick
#include "../hot_reload.h"       // #2077修复②: status().inFlight — info.busy防自愈风暴
#include "../main_dispatch.h"    // #15669 dump_fish: fcc::mainThreadSync
#include "../dx11_context.h"     // #15669 dump_fish: g_dx11 (D3D11 context)
#include <d3d11.h>               // #15669 dump_fish: ID3D11Texture2D staging 回读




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
        case 6: return 62;   // Fish(鱼群) TEX_FISH_BASE
        case 7: return 72;   // Rain   TEX_RAIN_BASE
        case 8: return 82;   // SnowHail TEX_SNOWHAIL_BASE
        // 9(Lightning)槽已退役(#2919): 独立类别删除, 变体贴图域不再分配 → 走default -1
        case 10: return 102; // Fire   TEX_FIRE_BASE
        case 11: return 112; // CloudMist TEX_CLOUDMIST_BASE
        case 12: return 122; // Smoke  TEX_SMOKE_BASE
        case 13: return 132; // Firework TEX_FW_BASE
        case 16: return 148; // Insect TEX_INSECT_BASE
        case 17: return 167; // Bubble 泡泡薄膜 TEX_BUBBLE (#2432)
        default: return -1;  // 无变体贴图域(Ripple 等; 动态注册类型查types_表, 见下)
    }
}

// 公共版本(particle_system / main 等外部消费; uTexBase uniform 单源)
// 动态类型(≥Count)查 registry 槽段(数据驱动); 内置走 switch
int particleTypeTexBase(int type) {
    if (type >= (int)ParticleType::Count) {
        auto m = ParticleRegistry::instance().getTypeMeta(type);
        return m ? m->texBase : -1;
    }
    return typeTexBase(type);
}

// ============================================================================
// 动态类型注册(数据驱动, 零硬编码 — 风主#8699/#8700)
// ============================================================================
// #3311(refine3项9): 旧版返回容器元素裸指针, 调用方锁外继续使用=并发
// 注销(map erase)/COW替换时悬垂。现返回shared_ptr<const TypeMeta>快照,
// 元素对象经引用计数保活, 锁外读取零悬垂零竞态。
std::shared_ptr<const TypeMeta> ParticleRegistry::getTypeMeta(int type) const {
    std::lock_guard<std::mutex> lk(mtx_);
    auto it = types_.find(type);
    return it == types_.end() ? nullptr : it->second;
}

// #1873R8(风主#8774): 名字→动态类型id — 槽位持久化按名解析(注册序无关)
int ParticleRegistry::typeByName(const std::string& name) const {
    if (name.empty()) return -1;
    std::lock_guard<std::mutex> lk(mtx_);
    for (const auto& [t, m] : types_)
        if (m->name == name) return t;
    return -1;
}

// #2572R2: id→注册原名(mesh库v4动态段落盘name键) — 仅动态类型; 无=空串
std::string ParticleRegistry::typeName(int type) const {
    std::lock_guard<std::mutex> lk(mtx_);
    auto it = types_.find(type);
    return it == types_.end() ? std::string() : it->second->name;
}

int ParticleRegistry::behaviorOf(int type) const {
    std::lock_guard<std::mutex> lk(mtx_);
    auto it = types_.find(type);
    return (it == types_.end()) ? type : it->second->behavior;
}

int ParticleRegistry::variantCapacityOf(int type) const {
    std::lock_guard<std::mutex> lk(mtx_);
    auto it = types_.find(type);
    return (it != types_.end()) ? it->second->varCapacity : 16;
}

std::vector<int> ParticleRegistry::dynamicTypes() const {
    std::lock_guard<std::mutex> lk(mtx_);
    std::vector<int> out;
    out.reserve(types_.size());
    for (const auto& [t, m] : types_) out.push_back(t);
    return out;
}

// #3311: COW写时复制 — 已发布元素不可原地写(shared_ptr快照读侧无锁)
void ParticleRegistry::setTypeSrc(int type, const std::string& src) {
    std::lock_guard<std::mutex> lk(mtx_);
    auto it = types_.find(type);
    if (it == types_.end()) return;
    auto nm = std::make_shared<TypeMeta>(*it->second);
    nm->src = src;
    it->second = std::move(nm);
}

std::vector<int> ParticleRegistry::typesBySrcPrefix(
    const std::string& prefix) const {
    std::vector<int> out;
    if (prefix.empty()) return out;
    std::lock_guard<std::mutex> lk(mtx_);
    for (const auto& [t, m] : types_)
        if (!m->src.empty() &&
            _strnicmp(m->src.c_str(), prefix.c_str(), prefix.size()) == 0)
            out.push_back(t);
    return out;
}

// 面板参数声明 — 类型自描述参数滑条(通用API, 数据驱动UI)
// #3311: COW写时复制 — 快照读侧无锁, 禁原地写(旧版锁内vector赋值与
// panelParamsOf旧引用返回构成跨线程读写竞态)
void ParticleRegistry::setPanelParams(int type,
                                      const std::vector<TypePanelParam>& pp) {
    std::lock_guard<std::mutex> lk(mtx_);
    auto it = types_.find(type);
    if (it == types_.end()) return;
    auto nm = std::make_shared<TypeMeta>(*it->second);
    nm->panel = pp;
    it->second = std::move(nm);
}

// #3311: 按值返回快照(锁内拷贝) — 调用方持有自持数据, 锁外读取零竞态
std::vector<TypePanelParam> ParticleRegistry::panelParamsOf(int type) const {
    std::lock_guard<std::mutex> lk(mtx_);
    auto it = types_.find(type);
    return it == types_.end() ? std::vector<TypePanelParam>()
                              : it->second->panel;
}

int ParticleRegistry::allocSlotSegment(int count) {
    // 调用方持锁。动态域[TEX_DYN_BASE, TEX_SLOT_CAPACITY)内找连续空闲段
    if (count <= 0) return -1;
    for (int base = TEX_DYN_BASE; base + count <= TEX_SLOT_CAPACITY; base++) {
        bool ok = true;
        for (int i = 0; i < count; i++)
            if (slotUsed_[base + i]) { base += i; ok = false; break; }
        if (!ok) continue;
        for (int i = 0; i < count; i++) slotUsed_[base + i] = true;
        return base;
    }
    return -1;
}

// #2572R2: 持久分配器命中(调用方持锁): name→段首base。同名多行=同type内多个
// dims分组(savePersistedTxt逐dim组落行, 字母序分组连续); 注册容量=行count合计
// 匹配才采纳(容量变化=回退动态分配, 声明链重写自愈)。
int ParticleRegistry::persistedBaseLocked(const std::string& name, int count) {
    auto range = persisted_.equal_range(name);
    if (range.first == range.second) return -1;
    int total = 0, best = TEX_SLOT_CAPACITY;
    for (auto it = range.first; it != range.second; ++it) {
        total += it->second.count;
        if (it->second.base < best) best = it->second.base;
    }
    if (total != count) return -1;
    return best;
}

void ParticleRegistry::releaseSlotSegment(int base, int count) {
    if (base < TEX_DYN_BASE || base + count > TEX_SLOT_CAPACITY) return;
    for (int i = 0; i < count; i++) slotUsed_[base + i] = false;
}

int ParticleRegistry::registerType(const std::string& name, int behavior,
                                   int variants, int defaultsFrom,
                                   std::string& err) {
    if (name.empty()) { err = "name empty"; return -1; }
    // behavior=Count=静态mesh域: 通用mesh管线渲染, 无内置家族
    // 形变/无视角旋转(pos锚定屏幕), 自注册3D模型用。
    if (behavior < -1 || behavior > (int)ParticleType::Count) {
        err = "behavior must be builtin type id [0," +
              std::to_string((int)ParticleType::Count) + "] (" +
              std::to_string((int)ParticleType::Count) + "=static mesh)";
        return -1;
    }
    if (variants < 1 || variants > kMaxVariantsPerType) {
        err = "variants out of range [1," + std::to_string(kMaxVariantsPerType) + ")";
        return -1;
    }
    if (defaultsFrom < -1 || defaultsFrom >= (int)ParticleType::Count) {
        err = "defaultsFrom must be builtin type id";
        return -1;
    }
    // 默认参数快照(锁外计算, getDefaultParams/Mass/Vfx 为纯函数)
    TypeDefaults def;
    if (defaultsFrom >= 0) {
        ParticleType src = (ParticleType)defaultsFrom;
        def.params = getDefaultParams(src);
        def.mass = getDefaultMass(src);
        getDefaultVfx(src, def.vfx[0], def.vfx[1], def.vfx[2]);
        def.vfx[3] = getDefaultVfxD(src);
        def.vfx[4] = getDefaultVfxE(src);
        def.vfx[5] = getDefaultVfxF(src);
    }
    std::lock_guard<std::mutex> lk(mtx_);
    // 同名单单例(幂等注册): 同名类型已注册 → 复用既有type id与槽段。
    // 重复register(扩展失败重试/热重载)重新分配texBase会导致base漂移,
    // 已出生粒子texIdx(旧base)/纹理上传槽位/注入区间三者错位(实测
    // 240→239 = 材质脱靶+倾角失效根因)。同variants=完全复用(texBase/
    // 变体表/已上传pixels原样保留, 仅显式传入的behavior/defaults刷新);
    // 容量不同=沿用id释放旧段重分配(纹理需重传, 粒子应重启会话)。
    for (auto& [et, em] : types_) {
        if (em->name != name) continue;
        if (em->varCapacity == variants) {
            // #3311: COW写时复制刷新(behavior/defaults) — 快照读侧无锁
            if ((behavior >= 0 && behavior != em->behavior) ||
                defaultsFrom >= 0) {
                auto nm = std::make_shared<TypeMeta>(*em);
                if (behavior >= 0 && behavior != nm->behavior) {
                    nm->behavior = behavior;
                    version_.fetch_add(1, std::memory_order_relaxed);
                }
                if (defaultsFrom >= 0) {
                    nm->defaults = def;
                    nm->defaults.params.textureIndex = nm->texBase;
                }
                em = std::move(nm);
            }
            tryApplyPendingMesh(name, et);   // #2572R2 按键取回cache条目
            return et;
        }
        releaseSlotSegment(em->texBase, em->varCapacity);
        int nb = persistedBaseLocked(name, variants);   // #2572R2 持久分配器优先
        if (nb < 0) nb = allocSlotSegment(variants);
        else for (int i = 0; i < variants; i++) slotUsed_[nb + i] = true;
        if (nb < 0) {
            err = "atlas dynamic slot segment exhausted (re-register)";
            return -1;
        }
        auto nm = std::make_shared<TypeMeta>(*em);
        nm->texBase = nb;
        nm->varCapacity = variants;
        nm->defaults = def;
        nm->defaults.params.textureIndex = nb;
        em = std::move(nm);
        variants_[et].assign(variants, VariantMeta{});
        params_[et].assign(variants, VariantParams{});
        version_.fetch_add(1, std::memory_order_relaxed);
        tryApplyPendingMesh(name, et);   // #2572R2 按键取回cache条目
        return et;
    }
    // 分配类型id: ≥ParticleType::Count 的最小空闲
    int type = (int)ParticleType::Count;
    for (auto it = types_.begin(); it != types_.end() && it->first == type;
         ++it, ++type) {
        if (type >= kMaxParticleTypes - 1) { err = "type capacity full (" + std::to_string(kMaxParticleTypes) + ")"; return -1; }
    }
    if (type >= kMaxParticleTypes) { err = "type capacity full"; return -1; }
    int base = persistedBaseLocked(name, variants);   // #2572R2 持久分配器优先
    if (base < 0) base = allocSlotSegment(variants);
    else for (int i = 0; i < variants; i++) slotUsed_[base + i] = true;
    if (base < 0) { err = "atlas dynamic slot segment exhausted"; return -1; }
    TypeMeta m;   // 本地构建后以shared_ptr发布(#3311: 发布后不可原地写)
    m.name = name;
    m.texBase = base;
    m.varCapacity = variants;
    m.behavior = (behavior < 0) ? type : behavior;
    m.defaultsFrom = defaultsFrom;
    m.defaults = def;
    version_.fetch_add(1, std::memory_order_relaxed);   // uniform缓存失效
    // 贴图基址指向自己的槽段(克隆源的base是内置槽, 直接沿用会采错贴图)
    m.defaults.params.textureIndex = base;
    types_.emplace(type, std::make_shared<TypeMeta>(std::move(m)));
    variants_[type].assign(variants, VariantMeta{});
    params_[type].assign(variants, VariantParams{});
    try {
        auto& i18n = I18n::instance();
        i18n.setTranslation("zh_CN", name, name);
        i18n.setTranslation("en_US", name, name);
    } catch (const std::exception& e) {
        LOGW("[粒子] registerType i18n注册异常(%s): %s\n", name.c_str(), e.what());
    } catch (...) {
        LOGW("[粒子] registerType i18n注册未知异常(%s)\n", name.c_str());
    }
    tryApplyPendingMesh(name, type);   // #2572R2 按键取回cache条目
    return type;
}

// #2572R2: 注册成功 → mesh cache动态条目按name键取回(启动期loadCache存的
// pending); 命中后重传双系统mesh SSBO(owner路由, 与set_mesh同源模式)。
void ParticleRegistry::tryApplyPendingMesh(const std::string& name, int type) {
    if (!g_particleMeshes) return;
    if (!g_particleMeshes->applyPendingMesh(name, type)) return;
    requestMeshLibraryUpload();   // #2654: 媒体前台期排队, 否则owner重传主+FS双系统
}

void ParticleRegistry::replayPendingMeshes() {
    // 持锁遍历(tryApplyPendingMesh设计为锁内调用, 无内部锁);
    // 命中即applyPendingMesh取数+owner路由重传(路由未激活时当前线程直跑)。
    std::lock_guard<std::mutex> lk(mtx_);
    for (auto& [t, m] : types_)
        tryApplyPendingMesh(m->name, t);
}

// #2572R2: 纹理管理器就绪后重放窗口期暂存的tex_slot_dims —
// 锁内收集(name, dims), 锁外declare(declareDynSlotDims内部拿
// typeByName瞬时锁, 与mtx_不可重入)。
void ParticleRegistry::replayPendingSlotDims() {
    if (!particles::g_particleTextures) return;
    std::vector<std::pair<std::string, std::vector<std::array<int, 3>>>> todo;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        for (auto& [t, m] : types_) {
            if (m->pendingSlotDims.empty()) continue;
            todo.emplace_back(m->name, m->pendingSlotDims);
            // #3311: COW清空(快照读侧无锁, 禁原地写)
            auto nm = std::make_shared<TypeMeta>(*m);
            nm->pendingSlotDims.clear();
            m = std::move(nm);
        }
    }
    int declared = 0;
    for (auto& [nm, dims] : todo)
        for (auto& [seg, w, h] : dims)
            if (particles::g_particleTextures->declareDynSlotDims(nm, seg, 1, w, h))
                declared++;
    if (declared > 0)
        dbgPrint("[registry] 窗口期dims重放: %d 槽(纹理管理器就绪后)\n", declared);
}

void ParticleRegistry::storePendingSlotDims(
    int type, std::vector<std::array<int, 3>> dims) {
    std::lock_guard<std::mutex> lk(mtx_);
    auto it = types_.find(type);
    if (it == types_.end()) return;
    auto nm = std::make_shared<TypeMeta>(*it->second);   // #3311: COW
    nm->pendingSlotDims = std::move(dims);
    it->second = std::move(nm);
}

// ============================================================================
// #2572R2: 启动期持久分配器 — dyn_slots.txt v2 (name键)
// ============================================================================
// v1(老格式, 行首列=数字id键)数据直接清除(删除文件, 不必兼容) — 本跑段集由
// 注册事件链(declareDynSlotDims→savePersistedTxt)重建落盘。
// v2行格式: <name> <base> <count> <w> <h> (name=注册原名UTF-8无空格;
// base=持久分配的槽段基址=加载直恢复; count/w/h>0)。
// 落盘端(savePersistedTxt)按name字母序规范化行序 → 加载行序=name序=确定性,
// 跨会话稳定(改名数据跟随=R2核心)。
int ParticleRegistry::loadPersisted() {
    std::lock_guard<std::mutex> lk(mtx_);
    persisted_.clear();
    std::string dir = fccCacheDir();
    if (dir.empty()) return 0;
    std::string p = dir + "/dyn_slots.txt";
    FILE* fp = fcc::fileOpen(p.c_str(), "r");
    if (!fp) return 0;
    bool legacy = false;
    char line[256];
    while (fgets(line, sizeof(line), fp)) {
        if (line[0] == '#' || line[0] == '\n' || line[0] == '\r') continue;
        char nm[160] = {0};
        int b = 0, c = 0, w = 0, h = 0;
        // v1(id键)判定=首token**全串**纯数字 — 仅查首字符会把数字开头name
        // ("3D模型查看器")的v2行整档误判v1直清(dims基线全丢根因);
        // 真v1行(首列纯数字id)无论列数一律命中。
        if (sscanf_s(line, "%159s", nm, (unsigned)sizeof(nm)) != 1) continue;
        if (nm[0] && strspn(nm, "0123456789") == strlen(nm)) {
            legacy = true; break;
        }
        // #2572R2: %*s不计数 — 4个%d赋值=返回4 (曾误写!=5致v2行全部跳过)
        if (sscanf_s(line, "%*s %d %d %d %d", &b, &c, &w, &h) != 4) continue;
        if (b < TEX_DYN_BASE || c <= 0 || b + c > TEX_SLOT_CAPACITY ||
            w <= 0 || h <= 0)
            continue;
        PersistedSeg s;
        s.base = b; s.count = c; s.w = w; s.h = h;
        persisted_.emplace(nm, s);   // multimap — 同名多段=多条目
        // 预占持久段 — 运行期动态分配跳过持久槽段(防撞段); registerType命中复用
        for (int i = 0; i < c && b + i < TEX_SLOT_CAPACITY; i++)
            slotUsed_[b + i] = true;
    }
    fclose(fp);
    if (legacy) {
        // R2: 老数据(id键)直接清除, 不必兼容
        if (std::remove(p.c_str()) == 0)
            dbgPrint("[registry] dyn_slots.txt v1(id键)已清除(R2直清)\n");
        return 0;
    }
    if (!persisted_.empty())
        dbgPrint("[registry] dyn_slots.txt v2: %zu 持久段已恢复(name键)\n",
                 persisted_.size());
    return (int)persisted_.size();
}

int ParticleRegistry::persistedSlotBase(const std::string& name) const {
    std::lock_guard<std::mutex> lk(mtx_);
    auto it = persisted_.find(name);
    return it == persisted_.end() ? -1 : it->second.base;
}

std::vector<ParticleRegistry::PersistedSegView>
ParticleRegistry::persistedSegs() const {
    std::lock_guard<std::mutex> lk(mtx_);
    std::vector<PersistedSegView> out;
    for (auto& [nm, s] : persisted_)
        out.push_back({ s.base, s.count, s.w, s.h });
    return out;
}

// v2全量重写 — 段集 = 持久恢复段 ∪ 本会话动态段(types_); 每段须有name归属
// (types_/persisted_), 无归属(纯预排槽)不落盘 — 布局回编译期默认值。
// 行按name字节序排序(确定性规范化, R2)；同name多段按槽序保留。
void ParticleRegistry::savePersistedTxt() {
    std::lock_guard<std::mutex> lk(mtx_);
    std::string dir = fccCacheDir();
    if (dir.empty()) return;
    std::string p = dir + "/dyn_slots.txt";
    // #2638根修: 本会话已注册动态类型的恢复组=历史残留(重新分配后本会话
    // 段为权威) → 剔除, 同名仅保留会话段; 未注册name保留恢复组(待复活)。
    // 旧版恢复组∪本会话段全量落盘 → 同名多组sum≠容量 → persistedBaseLocked
    // 永远拒绝 → 每次注册都重新分配+txt增长(实测32→34→46段) → 动态域耗尽
    // → registerType exhausted → 查看器每帧无限重试="卡死"。
    std::set<std::string> sessionNames;
    if (g_particleTextures) {
        for (auto& [tid, m] : types_)
            if (m->texBase >= TEX_DYN_BASE && m->varCapacity > 0)
                sessionNames.insert(m->name);
    }
    // slot→属主name (persisted恢复段打底, 本会话types_覆盖=最新声明)
    std::vector<std::string> owner(TEX_SLOT_CAPACITY);   // 空=无归属
    for (auto& [nm, s] : persisted_) {
        if (sessionNames.count(nm)) continue;
        for (int k = 0; k < s.count && s.base + k < TEX_SLOT_CAPACITY; k++)
            owner[s.base + k] = nm;
    }
    if (g_particleTextures) {
        for (auto& [tid, m] : types_) {
            if (m->texBase < TEX_DYN_BASE || m->varCapacity <= 0) continue;
            for (int k = 0; k < m->varCapacity && m->texBase + k < TEX_SLOT_CAPACITY; k++)
                owner[m->texBase + k] = m->name;
        }
    }
    struct Row { std::string name; int base, count, w, h; };
    std::vector<Row> rows;
    int i = TEX_DYN_BASE;
    while (i < TEX_SLOT_CAPACITY) {
        if (owner[i].empty()) { i++; continue; }
        int w = 0, h = 0;
        if (g_particleTextures) g_particleTextures->getSlotDim(i, w, h);
        if (w <= 0 || h <= 0) { i++; continue; }
        int j = i + 1;
        while (j < TEX_SLOT_CAPACITY && owner[j] == owner[i]) {
            int w2 = 0, h2 = 0;
            g_particleTextures->getSlotDim(j, w2, h2);
            if (w2 != w || h2 != h) break;
            j++;
        }
        rows.push_back({owner[i], i, j - i, w, h});
        i = j;
    }
    std::stable_sort(rows.begin(), rows.end(),
                     [](const Row& a, const Row& b) { return a.name < b.name; });
    FILE* fw = fcc::fileOpen(p.c_str(), "w");
    if (!fw) return;
    fprintf(fw, "# dyn slot dims v2 (name base count w h)\n");
    for (auto& r : rows)
        fprintf(fw, "%s %d %d %d %d\n", r.name.c_str(), r.base, r.count, r.w, r.h);
    fclose(fw);
    // #2572R2: persisted_重放为落盘行集镜像 — 运行期declare的段即时回流
    // 内存持久表(relayout→initSlotDims的恢复源)。否则initSlotDims洗回启动
    // 快照→declare永changed→fishtank watchdog每轮36 items全量落盘+relayout
    // 试算=IO风暴+渲染线程饿死(Not Responding根因)。
    persisted_.clear();
    for (auto& r : rows)
        persisted_.emplace(r.name, PersistedSeg{r.base, r.count, r.w, r.h});
    dbgPrint("[registry] dyn_slots.txt v2已重写: %zu 段(字母序)\n", rows.size());
}

bool ParticleRegistry::unregisterType(int type) {
    bool wasScene = false;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        auto it = types_.find(type);
        if (it == types_.end()) return false;
        wasScene = it->second->sceneModel;   // #2772: GPU资产释放须owner线程
        releaseSlotSegment(it->second->texBase, it->second->varCapacity);
        // #3311: erase仅摘除map节点 — 外发shared_ptr<const TypeMeta>快照
        // 经引用计数保活, 锁外读侧零悬垂
        types_.erase(type);
        variants_.erase(type);
        params_.erase(type);
        version_.fetch_add(1, std::memory_order_relaxed);   // uniform缓存失效
    }
    // #2772: 场景模型GPU资产(SceneGpu主设备)释放回owner线程(锁外;
    // 类型已注销, sceneModelClear按type幂等)
    if (wasScene)
        particleRunOnOwnerWhenIdle([type] { sceneModelClear(type); });
    return true;
}

int ParticleRegistry::defineVariant(
    int type, int slot, const std::string& id, const std::string& cn,
    const std::string& en,
    const std::map<std::string, std::string>& translations) {
    if (cn.empty()) return -1;
    std::lock_guard<std::mutex> lk(mtx_);
    // 动态类型(≥Count) — 槽段/容量来自 registerType 注册的 TypeMeta
    // (持锁内直接查 types_, 禁走会加锁的公共查询=递归死锁)
    bool isDyn = (type >= (int)ParticleType::Count);
    int base;
    int varCap;
    if (isDyn) {
        auto it = types_.find(type);
        if (it == types_.end()) return -1;
        base = it->second->texBase;
        varCap = it->second->varCapacity;
    } else {
        base = typeTexBase(type);
        varCap = 16;
    }
    if (base < 0) return -1;
    auto& list = variants_[type];
    auto& plist = params_[type];
    if (list.empty()) {
        list.resize(varCap);
        plist.resize(varCap);
    }
    // 幂等重注册(#2662死亡螺旋根治): 同type同id(空id退cn匹配)已定义 →
    // 复用原槽返回。注册链中途失败重试时, 顺序分配会因"变体域全满"返回
    // -1 → 链永远失败 → 资产永不上传(器物全灭实测: 法线段注册失败后每帧
    // 重试, 器物本体第一个register_variant即域满死锁) — 幂等复用让重试
    // 安全推进到真正的失败点。
    for (int v = 0; v < varCap && v < (int)list.size(); v++) {
        if (list[v].slot < 0) continue;
        if (!id.empty() ? (list[v].id == id) : (list[v].cn == cn))
            return list[v].slot;
    }
    if (slot < 0) {
        if (isDyn) {
            // 动态类型: 槽段内顺序分配(首个空位) — 完全数据驱动
            for (int v = 0; v < varCap; v++) {
                if (list[v].slot < 0) { slot = base + v; break; }
            }
            if (slot < 0) return -1;  // 变体域已满
        } else {
            // 内置类型: 动态变体位从内置变体数开始 — 花瓣12(10/11=梅花/
            // 腊梅内置位, 占用会在UI覆盖内置名+锁死内置贴图), 其余10。
            // 位号语义与variantAtlasSlot/builtinAtlasVariants单源。
            int firstDyn = builtinAtlasVariants(base);
            for (int v = firstDyn; v < 16; v++) {
                if (list[v].slot < 0) { slot = base + v; break; }
            }
            if (slot < 0) return -1;  // 该类型动态位已满
        }
    }
    int vIdx = slot - base;
    if (vIdx < 0 || vIdx >= varCap) return -1;
    // atlas 实际槽位(动态域映射) + 动态域占用标记(槽段互斥单源)
    int atlasSlot = variantAtlasSlot(base, vIdx);
    if (atlasSlot >= TEX_DYN_BASE && atlasSlot < TEX_SLOT_CAPACITY)
        slotUsed_[atlasSlot] = true;
    list[vIdx].slot = slot;
    list[vIdx].type = type;
    list[vIdx].id = id;
    list[vIdx].cn = cn;
    list[vIdx].en = en.empty() ? cn : en;
    version_.fetch_add(1, std::memory_order_relaxed);   // uniform缓存失效
    // i18n 注册: key=cn(中文即缺省), en_US→en, 其余语言来自 translations
    try {
        auto& i18n = I18n::instance();
        i18n.setTranslation("zh_CN", cn, cn);
        i18n.setTranslation("en_US", cn, list[vIdx].en);
        for (const auto& [lang, name] : translations)
            i18n.setTranslation(lang, cn, name);
    } catch (const std::exception& e) {
        LOGW("[粒子] registerVariant i18n注册异常(%s): %s\n", cn.c_str(), e.what());
    } catch (...) {
        LOGW("[粒子] registerVariant i18n注册未知异常(%s)\n", cn.c_str());
    }
    return slot;
}

int ParticleRegistry::getVariantNames(int type,
                                      std::vector<std::string>& names) const {
    // 非压缩语义 — names[variantIdx] 与变体位严格对齐:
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

// #1873(风主#8766): 变体推荐最大粒子数 — 变体切换时应用为粒数滑条值
int ParticleRegistry::variantRecommendedCount(int type, int variantIdx) const {
    std::lock_guard<std::mutex> lk(mtx_);
    auto it = variants_.find(type);
    if (it == variants_.end() || variantIdx < 0 ||
        variantIdx >= (int)it->second.size())
        return -1;
    return it->second[variantIdx].count;
}

void ParticleRegistry::setVariantRecommendedCount(int type, int variantIdx,
                                                  int count) {
    std::lock_guard<std::mutex> lk(mtx_);
    auto it = variants_.find(type);
    if (it == variants_.end() || variantIdx < 0 ||
        variantIdx >= (int)it->second.size())
        return;
    it->second[variantIdx].count = count;
}

// #1873(#8767"大小参数调节无效"): 动态类型默认size覆盖 — 三源同源一致
// (面板滑条初值/rpcMakeEmitter/变体切换; 覆盖defaultsFrom克隆的sizeBase)
bool ParticleRegistry::setDefaultSizeBase(int type, float sizeBase) {
    std::lock_guard<std::mutex> lk(mtx_);
    auto it = types_.find(type);
    if (it == types_.end() || sizeBase <= 0.0f)
        return false;
    auto nm = std::make_shared<TypeMeta>(*it->second);   // #3311: COW
    nm->defaults.params.sizeBase = sizeBase;
    it->second = std::move(nm);
    return true;
}

// #1873(风主13:52): 变体尺寸默认/滑条上限 — register_variant {size,sizeMax}
float ParticleRegistry::variantSizeDefault(int type, int variantIdx) const {
    std::lock_guard<std::mutex> lk(mtx_);
    auto it = variants_.find(type);
    if (it == variants_.end() || variantIdx < 0 ||
        variantIdx >= (int)it->second.size())
        return -1.0f;
    return it->second[variantIdx].sizeDefault;
}

float ParticleRegistry::variantSizeMax(int type, int variantIdx) const {
    std::lock_guard<std::mutex> lk(mtx_);
    auto it = variants_.find(type);
    if (it == variants_.end() || variantIdx < 0 ||
        variantIdx >= (int)it->second.size())
        return -1.0f;
    return it->second[variantIdx].sizeMax;
}

void ParticleRegistry::setVariantSizeRange(int type, int variantIdx,
                                           float sizeDefault, float sizeMax) {
    std::lock_guard<std::mutex> lk(mtx_);
    auto it = variants_.find(type);
    if (it == variants_.end() || variantIdx < 0 ||
        variantIdx >= (int)it->second.size())
        return;
    if (sizeDefault >= 0.0f) it->second[variantIdx].sizeDefault = sizeDefault;
    if (sizeMax > 0.0f)      it->second[variantIdx].sizeMax = sizeMax;
}

// #1873(风主14:16): 类别默认发射位置(动态类型; applyTypeDefaults应用)
bool ParticleRegistry::setEmitModeDefault(int type, int emitMode) {
    std::lock_guard<std::mutex> lk(mtx_);
    auto it = types_.find(type);
    if (it == types_.end() || emitMode < 0 || emitMode > 5)
        return false;
    auto nm = std::make_shared<TypeMeta>(*it->second);   // #3311: COW
    nm->emitModeDefault = emitMode;
    it->second = std::move(nm);
    return true;
}

// 类别默认最大粒子数(粒数滑条初值/rpcMakeEmitter同源)
bool ParticleRegistry::setCountDefault(int type, int count) {
    std::lock_guard<std::mutex> lk(mtx_);
    auto it = types_.find(type);
    if (it == types_.end() || count < 1 || count > 100000)
        return false;
    auto nm = std::make_shared<TypeMeta>(*it->second);   // #3311: COW
    nm->countDefault = count;
    it->second = std::move(nm);
    return true;
}

// 类别默认光照角(度; 面板光照滑条初值/EmitterConfig同源)
bool ParticleRegistry::setLightDefaults(int type, float rollDeg, float pitchDeg) {
    std::lock_guard<std::mutex> lk(mtx_);
    auto it = types_.find(type);
    if (it == types_.end() || rollDeg < 0.0f || rollDeg > 360.0f ||
        pitchDeg < 0.0f || pitchDeg > 360.0f)
        return false;
    auto nm = std::make_shared<TypeMeta>(*it->second);   // #3311: COW
    nm->lightRollDefault = rollDeg;
    nm->lightPitchDefault = pitchDeg;
    it->second = std::move(nm);
    return true;
}

// #8865(风主"所有参数默认值都应可API修改"): 类别通用参数默认值合并 —
// register_type defaults={字段=值}(任意子集); 同名后写获胜
bool ParticleRegistry::setDefDefaults(
    int type, const std::map<std::string, float>& kv) {
    std::lock_guard<std::mutex> lk(mtx_);
    auto it = types_.find(type);
    if (it == types_.end()) return false;
    auto nm = std::make_shared<TypeMeta>(*it->second);   // #3311: COW
    for (const auto& e : kv) nm->defDefaults[e.first] = e.second;
    it->second = std::move(nm);
    return true;
}

// 切出全屏(发射位置5→非5)参数声明表合并 — register_type
// fsExitDefaults={字段=值}(任意子集); 同名后写获胜; 空表=未声明
bool ParticleRegistry::setFsExitDefaults(
    int type, const std::map<std::string, float>& kv) {
    std::lock_guard<std::mutex> lk(mtx_);
    auto it = types_.find(type);
    if (it == types_.end()) return false;
    auto nm = std::make_shared<TypeMeta>(*it->second);   // #3311: COW
    nm->fsExitDefaults = kv;
    it->second = std::move(nm);
    return true;
}

// 切入全屏(发射位置非5→5)参数声明表合并 — register_type
// fsEnterDefaults={字段=值}(任意子集); 与setFsExitDefaults完全对称。
bool ParticleRegistry::setFsEnterDefaults(
    int type, const std::map<std::string, float>& kv) {
    std::lock_guard<std::mutex> lk(mtx_);
    auto it = types_.find(type);
    if (it == types_.end()) return false;
    auto nm = std::make_shared<TypeMeta>(*it->second);   // #3311: COW
    nm->fsEnterDefaults = kv;
    it->second = std::move(nm);
    return true;
}
// mesh渲染深度模式(#2077: 排序键相等的静态布局粒子间bitonic乱序遮挡
// 错乱的通用修复 — 不透明粒子走真深度通道硬遮挡, 半透明仍透明混合)
bool ParticleRegistry::setMeshDepthMode(int type, int mode) {
    std::lock_guard<std::mutex> lk(mtx_);
    auto it = types_.find(type);
    if (it == types_.end()) return false;
    if (it->second->meshDepthMode == mode) return true;
    auto nm = std::make_shared<TypeMeta>(*it->second);   // #3311: COW
    nm->meshDepthMode = mode;
    it->second = std::move(nm);
    version_.fetch_add(1, std::memory_order_relaxed);
    return true;
}

int ParticleRegistry::meshDepthModeOf(int type) const {
    std::lock_guard<std::mutex> lk(mtx_);
    auto it = types_.find(type);
    return it == types_.end() ? 0 : it->second->meshDepthMode;
}

// #2412 水中密度(g/cm³相对水; 0=禁用浮力) — 3D物体与海洋水面交互
bool ParticleRegistry::setDensity(int type, float rho) {
    if (rho != 0.0f && (rho < 0.05f || rho > 20.0f)) return false;
    std::lock_guard<std::mutex> lk(mtx_);
    auto it = types_.find(type);
    if (it == types_.end()) return false;
    if (it->second->defaults.density == rho) return true;
    auto nm = std::make_shared<TypeMeta>(*it->second);   // #3311: COW
    nm->defaults.density = rho;
    it->second = std::move(nm);
    version_.fetch_add(1, std::memory_order_relaxed);
    return true;
}

float ParticleRegistry::densityOf(int type) const {
    std::lock_guard<std::mutex> lk(mtx_);
    auto it = types_.find(type);
    return it == types_.end() ? 0.0f : it->second->defaults.density;
}

// #12296 渲染尺寸缩放(动态mesh域出生/摆放pin posSize.w乘数)
bool ParticleRegistry::setSizeScale(int type, float scale) {
    if (scale < 0.05f || scale > 50.0f) return false;
    std::lock_guard<std::mutex> lk(mtx_);
    auto it = types_.find(type);
    if (it == types_.end()) return false;
    if (it->second->defaults.sizeScale == scale) return true;
    auto nm = std::make_shared<TypeMeta>(*it->second);   // #3311: COW
    nm->defaults.sizeScale = scale;
    it->second = std::move(nm);
    version_.fetch_add(1, std::memory_order_relaxed);
    return true;
}

float ParticleRegistry::sizeScaleOf(int type) const {
    std::lock_guard<std::mutex> lk(mtx_);
    auto it = types_.find(type);
    return it == types_.end() ? 1.0f : it->second->defaults.sizeScale;
}

// 面板可见性(#2108): 扩展内部类型不出现在特效编辑面板按钮区
bool ParticleRegistry::setTypeHidden(int type, bool hidden) {
    std::lock_guard<std::mutex> lk(mtx_);
    auto it = types_.find(type);
    if (it == types_.end()) return false;
    auto nm = std::make_shared<TypeMeta>(*it->second);   // #3311: COW
    nm->hidden = hidden;
    it->second = std::move(nm);
    return true;
}

bool ParticleRegistry::isTypeHidden(int type) const {
    std::lock_guard<std::mutex> lk(mtx_);
    auto it = types_.find(type);
    return it == types_.end() ? false : it->second->hidden;
}

// 面板按钮插入锚(#2605): 动态类型按钮插到指定内置类型按钮之后
bool ParticleRegistry::setUIAfter(int type, int afterTypeId) {
    if (afterTypeId < -1 || afterTypeId >= (int)ParticleType::Count)
        return false;
    std::lock_guard<std::mutex> lk(mtx_);
    auto it = types_.find(type);
    if (it == types_.end()) return false;
    auto nm = std::make_shared<TypeMeta>(*it->second);   // #3311: COW
    nm->uiAfter = afterTypeId;
    it->second = std::move(nm);
    return true;
}

int ParticleRegistry::uiAfterOf(int type) const {
    std::lock_guard<std::mutex> lk(mtx_);
    auto it = types_.find(type);
    return it == types_.end() ? -1 : it->second->uiAfter;
}

// #2772 场景模型类型标记(model_to_particle设置; 渲染pass分流gpu_scene管线)
bool ParticleRegistry::setSceneModel(int type, bool on) {
    std::lock_guard<std::mutex> lk(mtx_);
    auto it = types_.find(type);
    if (it == types_.end()) return false;
    auto nm = std::make_shared<TypeMeta>(*it->second);   // #3311: COW
    nm->sceneModel = on;
    it->second = std::move(nm);
    return true;
}

bool ParticleRegistry::sceneModelOf(int type) const {
    std::lock_guard<std::mutex> lk(mtx_);
    auto it = types_.find(type);
    return it == types_.end() ? false : it->second->sceneModel;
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
    int cap = (int)plist.size();
    if (variantIdx < 0 || variantIdx >= cap) return;
    plist[variantIdx] = p;
    plist[variantIdx].custom = true;
}

void ParticleRegistry::snapshotParams(int type, VariantParams out[kMaxVariantsPerType]) const {
    std::lock_guard<std::mutex> lk(mtx_);
    auto it = params_.find(type);
    if (it == params_.end()) {
        for (int i = 0; i < kMaxVariantsPerType; i++)
            out[i] = VariantParams{};  // 全默认(=旧行为)
        return;
    }
    for (int i = 0; i < kMaxVariantsPerType; i++)
        out[i] = (i < (int)it->second.size()) ? it->second[i] : VariantParams{};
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
// 动态类型 = 注册变体数(register_type 容量内实际注册项)
int ParticleRegistry::variantDomainCount(int type) const {
    int builtin = 1;
    switch (type) {
        case 0: builtin = 10; break;  // Leaf
        case 1: builtin = 12; break;  // Petal
        case 2: builtin = 10; break;  // 轻飘物家族10变体 (#2432+#2439肥皂泡v9); type17独立类别已删除
        case 7: builtin = 1;  break;  // Rain
        default:
            builtin = (particleTypeTexBase(type) >= 0) ? 10 : 1;
            break;
    }
    std::vector<std::string> names;
    int n = getVariantNames(type, names);
    if (type >= (int)ParticleType::Count) return n > 0 ? n : 0;  // 动态: 实注册数
    return n > builtin ? n : builtin;
}

// 内置纸片10变体默认参数 — #2549: 原 lua/particle-papers.lua set_params 表迁入
// (custom=false=未被脚本改过; initVariantParamsFromRegistry 自动上传GPU SSBO)
// shape={mode,aspect,scale,bend} — mode: 0矩形 1三角切角 2撕裂边 3揉皱屑
//   4不规则多边形 5真三角形; fallA={flutterMul,tumbleMul,yawSpin,swayAmp};
// fallB={swayHz,glide,dragMul,massMul} — 废纸片×3+彩纸屑×4 出生每片大小
// 随机(cs_emit 0.55~1.5×), 7种形状两两各异
void ParticleRegistry::initBuiltinPaperDefaults() {
    std::lock_guard<std::mutex> lk(mtx_);
    auto& plist = params_[3];
    plist.resize(16);
    //            mode aspect scale bend | flutter tumble yawSpin swayAmp | swayHz glide dragMul massMul
    static const float kV0[]  = {0, 1.3f,  1.55f, 0.001f,  0.50f, 0.0f,  0.0f,  380,   0.32f, 0.30f, 1.15f, 1.65f}; // 报纸: 大张宽幅水平飘降(#2551 tumble=0不旋转, 气动V折保留)
    static const float kV1[]  = {0, 1.0f,  1.15f, 0.5f,    0.9f,  0.3f,  0.2f,  600,   0.8f,  0.0f,  2.2f,  0.6f }; // 纸巾: 轻软大弯缓降
    static const float kV2[]  = {0, 0.78f, 1.0f,  0.12f,   0.9f,  0.6f,  0.2f,  600,   0.8f,  0.0f,  1.1f,  0.6f }; // 信纸: 竖长平滑
    static const float kV3[]  = {3, 0.85f, 0.80f, 0.28f,   1.2f,  2.2f,  0.1f,  200,   0.6f,  0.0f,  1.1f,  0.9f }; // 揉皱: 快速翻滚
    static const float kV4[]  = {4, 0.90f, 0.70f, 0.12f,   1.0f,  2.0f,  0.8f,  260,   0.9f,  0.0f,  1.05f, 0.8f }; // 撕裂: 硬边多角碎片
    static const float kV5[]  = {2, 0.20f, 0.55f, 0.08f,   1.8f,  1.2f,  0.15f, 320,   1.4f,  0.0f,  1.5f,  0.5f }; // 碎屑: 毛边细长条乱舞
    static const float kV6[]  = {5, 1.00f, 0.50f, 0.0f,    1.0f,  0.9f,  1.5f,  240,   1.0f,  0.0f,  1.0f,  0.7f }; // 彩红: 三角自旋飘落
    static const float kV7[]  = {0, 1.00f, 0.50f, 0.0f,    1.1f,  1.0f,  2.2f,  280,   1.3f,  0.0f,  1.0f,  0.7f }; // 彩金: 方形快自旋闪光
    static const float kV8[]  = {0, 1.50f, 0.50f, 0.04f,   0.9f,  0.6f,  0.2f,  600,   0.8f,  0.0f,  1.1f,  0.6f }; // 彩蓝: 横长矩形大幅摆动
    static const float kV9[]  = {1, 1.00f, 0.55f, 0.15f,   1.5f,  1.1f,  1.2f,  420,   1.0f,  0.5f,  1.0f,  0.65f}; // 彩虹: 切角五边滑翔
    static const float* kTable[10] = {kV0, kV1, kV2, kV3, kV4, kV5, kV6, kV7, kV8, kV9};
    for (int v = 0; v < 10; v++) {
        const float* t = kTable[v];
        for (int i = 0; i < 4; i++) {
            plist[v].shape[i] = t[i];
            plist[v].fallA[i] = t[4 + i];
            plist[v].fallB[i] = t[8 + i];
        }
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

// ---- #2012变体补复活(帧驱动终版, 完整演进注释见fccrpc区queueVariantReviveRestore) ----
// 去抖deadline原子量(文件级单一源: fccrpc的register_variant每次推后=
// 批量注册合并; particles的varRevivePollStep帧循环检查点到期消费)。
static std::atomic<int64_t> s_varReviveDeadlineMs{0};

namespace particles {
// owner帧循环每帧调用(main_dx11 worker帧循环) — 帧驱动检查点:
// deadline到期(安静300ms)执行一次restore并清标志; 未到期/无任务零开销。
void varRevivePollStep() {
    int64_t dl = s_varReviveDeadlineMs.load(std::memory_order_acquire);
    if (dl <= 0) return;
    int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count();
    if (now < dl) return;
    s_varReviveDeadlineMs.store(0, std::memory_order_release);
    if (g_particleUI)
        g_particleUI->restoreFromPersisted();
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
using particles::ownerFirstFrameDone;     // 首帧就绪(快失败判据)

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

// ---- #1873: base64 编码(dump_particles 二进制float流JSON安全返回) ----
static std::string b64Encode(const uint8_t* data, size_t len) {
    static const char* tbl =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((len + 2) / 3 * 4);
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = (uint32_t)data[i] << 16;
        if (i + 1 < len) v |= (uint32_t)data[i + 1] << 8;
        if (i + 2 < len) v |= (uint32_t)data[i + 2];
        out += tbl[(v >> 18) & 63];
        out += tbl[(v >> 12) & 63];
        out += (i + 1 < len) ? tbl[(v >> 6) & 63] : '=';
        out += (i + 2 < len) ? tbl[v & 63] : '=';
    }
    return out;
}

// ---- #1815: rpc线程同步执行owner线程任务(emitter增删需拿id/读列表) ----
// owner直跑(路由未激活/已在owner线程)零开销; 否则HTTP线程阻塞等owner消费
// (主循环每帧消费job队列, 等待≈≤1帧; fcc.rpc禁止在owner线程阻塞调用自身)
// #1873(风主"build.bat卡死在Ensure .cache"): 有界等待 — owner消费端停止
// (gen-shader-cache泵退出/宿主关闭)时生产者(lua worker/HTTP线程)不得永久
// 楔死在fut.get()。10s超时返回failVal(promise经shared_ptr保活, 迟到job
// set_value安全); 主循环正常消费下完成在ms级, 超时仅出现在异常路径。
template <typename T>
static T rpcOnOwnerSync(std::function<T()> f, T failVal) {
    if (onParticleOwnerThread() || !particleRouteActive())
        return f();
    // #8884(风主"1秒出鱼"): worker part1(JIT哑帧)完成前不泵job队列 — 旧版
    // 在此阻塞等10s超时(实测papers/fish启动探针各撞1次=GL就绪12s黑洞的
    // 组成部分; 测试脚本高频轮询info甚至饿死lua worker=0鱼)。快失败返回
    // 缺省值, 调用方(papers/fish均有重试)按既有节奏重试。
    if (!ownerFirstFrameDone()) {
        static std::atomic<int> s_skipLogged{0};
        if (s_skipLogged.fetch_add(1) < 3)
            dbgPrint("[particle] rpcOnOwnerSync: owner首帧未就绪, 快失败重试\n");
        return failVal;
    }
    auto pr = std::make_shared<std::promise<T>>();
    auto fut = pr->get_future();
    // #1929修复: f必须**值捕获** — 旧[&f]引用捕获在10s超时返回后, HTTP线程
    // 栈上的调用方lambda销毁 → owner线程迟到执行job=悬垂std::function调用
    // =UAF崩溃(实测粒子刷新线程c0000005, fish_dump大回读放大超时概率)。
    // (注: f内部对调用方栈变量的引用捕获仍由各调用点自行保证安全 — 见
    //  fish_dump的rows走shared_ptr)
    particleRunOnOwner([pr, f] { pr->set_value(f()); });
    // #2077: lua worker发起的RPC用短超时(250ms) — 10s阻塞会把lua worker
    // 整个冻结(tick/key/on_render全停, 实测tetris: 游戏冻结+HUD消失+棋盘
    // 缺行一体故障); owner忙(全粒子组shader编译0.3~7s)时每tick重试=每10s
    // 阻塞。快失败+lua侧重试自然限流; HTTP线程保持10s(交互级)。
    const bool luaCaller = particles::rpcCallerIsLuaWorker();
    const auto waitMs = luaCaller ? std::chrono::milliseconds(250)
                                  : std::chrono::seconds(10);
    if (fut.wait_for(waitMs) == std::future_status::ready)
        return fut.get();
    dbgPrint("[particle] rpcOnOwnerSync timeout(%s) - owner not pumping, "
             "returning fail val\n",
             luaCaller ? "250ms/lua-worker" : "10s");
    return failVal;
}
static void rpcOnOwnerAsync(std::function<void()> f) {
    particleRunOnOwner(std::move(f));
}

// ---- #2012(风主#9127): 变体注册补复活 — 模型自选数据生效链 ----
// 时序缺陷: register_type"注册即复活"发生在变体注册之前(扩展脚本惯例
// 先register_type再逐个register_variant) → 复活时variantDomainCount=0,
// createCustomEmitter自选分支total=0落回随机单emitter, 且此后无任何重建
// 触发 → 自选持久化数据"在场不生效"(用户观察=自选没保存)。修复:
// register_variant使变体域就绪后, 若当前媒体存在本类型的自选激活槽
// (paramTexIdx==0且variantCountN>0), 尾随去抖300ms(扩展批量注册N变体
// 只合并重建一次)后restoreFromPersisted按自选数据重建多emitter结构
// (与register_type即复活同机制, 同图同参数重发)。
// 实现演进(三版教训, 终版=帧驱动):
//   v1重投自身回job队列: 队列无延时设施, 入队即执行=无间隔忙循环
//     (实测4001次重投毫秒级冲满);
//   v2 owner线程sleep分片: job内sleep阻塞worker — part1前置排水被卡
//     300ms+restore过早(init链中段, 发射器建了又被淹)=emitters=0回归;
//   v3(终版) deadline登记+owner帧循环每帧调varRevivePollStep检查点
//     (main_dx11 worker帧循环): 零sleep零阻塞零忙循环, 注册线程只写
//     atomic deadline(批量注册自然合并=去抖), 到期帧由帧循环执行restore。
// (deadline变量与检查点函数定义在本文件前部文件级/particles块)

static void queueVariantReviveRestore() {
    if (!particles::particleRouteActive()) {
        // legacy(诊断env)模式无worker帧循环检查点 — 直接投递(rpc路由
        // 未激活=lua线程直跑): 无去抖, 批量注册期重复执行(restore幂等),
        // 诊断模式时序简单优先
        rpcOnOwnerAsync([] {
            if (particles::g_particleUI)
                particles::g_particleUI->restoreFromPersisted();
        });
        return;
    }
    s_varReviveDeadlineMs.store(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count()
        + 300);
    // 到期检查由owner帧循环的varRevivePollStep()承载
}


// ---- #8865(风主"所有参数默认值都应可API修改"): 类别通用默认值 → EmitterConfig
// 字段名与面板端 ParticleUI::applyDefDefault 同名映射; 未知字段忽略。
// (rpcMakeEmitter: 硬编码默认之后/json覆盖之前调用)
// #1970R2(风主20:35"单一权威字段映射表"): 收敛进ParticleUI::declFieldTable
// (蛇形键=表内alias, 与fsExit/fsEnter defaults同表单一映射源); 无
// EmitterConfig映射的字段(mouse_attract/bounce/wind_direction等面板专属)
// 由写入器返回false静默忽略(原语义)。
static void applyDefDefaultCfg(particles::EmitterConfig& c,
                               const std::string& k, float v) {
    particles::ParticleUI::writeDeclFieldToEmitter(c, k, v);
}

// ---- #1815: rpc构造EmitterConfig(类型物理/特效默认 + json字段覆盖) ----
static particles::EmitterConfig rpcMakeEmitter(const json& args) {
    using namespace particles;
    int type = args.value("type", 0);
    EmitterConfig cfg;
    // 动态注册类型(registry id≥Count)合法 — 上限kMaxParticleTypes
    cfg.type = (type >= 0 && type < kMaxParticleTypes) ? type
                                                       : (int)ParticleType::Leaf;
    // (#2641)云雾(11)已并入烟雾(12) — RPC旧类型归一化(变体号在下方
    // textureIndex读取后再重映射)
    const bool wasCloudMist = (cfg.type == (int)ParticleType::CloudMist);
    if (wasCloudMist) cfg.type = (int)ParticleType::Smoke;
    // (#2919)旧闪电(9)独立类别删除 → RPC入口归一化 流光·电场(sv7);
    // 变体号在下方textureIndex读取后强制=7, 特效参数按电场默认重置(json显式获胜)
    const bool wasLightning = (cfg.type == (int)ParticleType::Lightning);
    if (wasLightning) cfg.type = (int)ParticleType::Spark;
    // (#2919)显式声明 sv7(电场)变体的 RPC 同样走电场默认 — 与旧闪电归一化
    // 同口径(type=4+textureIndex=7 是面板/天气/扩展的标准写法, 缺默认会让
    // vfxA闪烁=0/vfxD亮度=0 → 电离活动量恒0=辉光球不显示)
    const bool fieldReqJson =
        args.contains("textureIndex") && args["textureIndex"].is_number() &&
        args["textureIndex"].get<int>() == kSparkFieldVariant;
    const bool isFieldEmitter =
        wasLightning || (cfg.type == (int)ParticleType::Spark && fieldReqJson);
    TypeParams tp = getDefaultParams((ParticleType)cfg.type);
    getDefaultVfx((ParticleType)cfg.type, cfg.vfxA, cfg.vfxB, cfg.vfxC);
    cfg.vfxD = getDefaultVfxD((ParticleType)cfg.type);
    cfg.vfxE = getDefaultVfxE((ParticleType)cfg.type);
    cfg.vfxF = getDefaultVfxF((ParticleType)cfg.type);
    // (#2919)电场默认在下方"类型通用默认"块之后应用(见Smoke块后), 否则被
    // getDefaultMass/sizeBase/lifeBase/speedBase/max/emitRate 全部冲掉
    // 动态类型默认参数=registry注册快照(defaultsFrom克隆)
    if (cfg.type >= (int)ParticleType::Count) {
        auto m = ParticleRegistry::instance().getTypeMeta(cfg.type);
        if (m) {
            tp = m->defaults.params;
            cfg.vfxA = m->defaults.vfx[0]; cfg.vfxB = m->defaults.vfx[1];
            cfg.vfxC = m->defaults.vfx[2]; cfg.vfxD = m->defaults.vfx[3];
            cfg.vfxE = m->defaults.vfx[4]; cfg.vfxF = m->defaults.vfx[5];
            // 类别声明默认光照角(与面板applyTypeDefaults
            // 同源; json显式lightDirRoll/Pitch在下方rdF覆盖获胜)
            if (m->lightRollDefault >= 0.0f)
                cfg.lightDirRoll = m->lightRollDefault;
            if (m->lightPitchDefault >= 0.0f)
                cfg.lightDirPitch = m->lightPitchDefault;
        }
    }
    // 视角默认 — 鱼行为域0.2偏俯视(动态类型经behaviorOf解析, 内置鱼群同享;
    // 风主#9371: 与面板创建/恢复默认三源同值, 扩展emitters.add零视角声明时
    // 继承鱼群域默认) — json显式viewAngle(下方rdF)与register_type defaults
    // 声明的view_angle(下方defDefaults)均后置覆盖获胜
    cfg.viewAngle = getDefaultViewAngle(
        (ParticleType)(cfg.type >= (int)ParticleType::Count
                            ? ParticleRegistry::instance().behaviorOf(cfg.type)
                            : cfg.type));
    // #1880(风主#8681): 昆虫锁定变体时发光默认=ic.glow(虚幻种类1.0/其他0) —
    // VS已改vfxB绝对控制(0=熄灭, 无isv>=8回退), RPC路径需与面板
    // (applyTypeDefaults: vfxB_=ic.glow)同源给默认, 否则炫彩蝶/小精灵RPC添加不发光
    if (cfg.type == (int)ParticleType::Insect && cfg.textureIndex >= 0)
        cfg.vfxB = InsectConfigManager::instance().get(cfg.textureIndex).glow;
    cfg.breezeScale = getDefaultBreeze((ParticleType)cfg.type);
    cfg.airwaveScale = getDefaultAirwave((ParticleType)cfg.type);
    cfg.pixelCollision = getDefaultPixelCollision((ParticleType)cfg.type);
    cfg.massOverride = getDefaultMass((ParticleType)cfg.type);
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
    // #2905风主令: 烟雾默认=最大粒子数10/发射率3 (与面板applyTypeDefaults
    // 同源; json显式字段在下方覆盖获胜)
    if (cfg.type == (int)ParticleType::Smoke) {
        cfg.emitRate = 3.0f;
        cfg.maxParticles = 10;
    }
    // (#2919)电场(sv7)专属默认 — 旧闪电归一化与显式 textureIndex=7 同口径: 必须在
    // 上面类型通用默认(mass/sizeBase/lifeBase/speedBase/max/emitRate)之后应用,
    // 否则被流光默认冲掉; json显式字段在下方rdF覆盖获胜。语义: 强度500万伏/米/
    // 充能10s/平均电离3Hz/质量0(同轻飘物浮态)/本体12px不显示/全图发射(风主新令,
    // 旧固定位置)/常驻寿命
    if (isFieldEmitter) {
        cfg.vfxA = kFieldBlinkDefaultHz;
        cfg.vfxB = kFieldDefaultStrengthKV;
        cfg.vfxC = kFieldDefaultChargeSec;
        cfg.vfxD = 0.9f;
        cfg.vfxE = 0.0f;
        cfg.colorAlpha = kFieldBodyAlpha;   // (#14862)本体全透明球(自定义色透明度才显示)
        cfg.glowR = kFieldGlowR; cfg.glowG = kFieldGlowG; cfg.glowB = kFieldGlowB;  // (#14861)紫罗兰基调
        cfg.massOverride = 0.0f;
        cfg.sizeOverride = kFieldBodySizePx;
        cfg.speedOverride = 2.0f;
        cfg.lifeOverride = 12.0f;   // (#14899风主令)默认寿命12s(旧30)
        cfg.fieldRangePx = 0.0f;    // (#14903)默认影响范围0=按电场强度自动计算
        cfg.emitPositionMode = 0;   // 全图(风主新令, 旧固定位置)—电极散布整幅图
        // 出生域沿用上方通用全图盒(Box 900×560×60); 面板槽位每帧由
        // applyEmitterPose case0刷成图片实域(sw*0.8/sh*0.8), 半径槽不参与散布
        cfg.emitRate = 2.0f;
        cfg.maxParticles = 12;  // 非固定位置默认12(风主新令, 多电极跨图异性放电);
                                // 固定位置=1见particle_ui.fieldCountDefaultForMode
    }
    // #8865(风主"所有参数默认值都应可API修改"): 类别通用默认值(register_type
    // defaults={字段=值}) — 硬编码默认之后/json覆盖之前应用(json显式字段获胜)
    if (cfg.type >= (int)ParticleType::Count) {
        auto m = ParticleRegistry::instance().getTypeMeta(cfg.type);
        if (m) {
            for (const auto& kv : m->defDefaults)
                applyDefDefaultCfg(cfg, kv.first, kv.second);
            // 风场默认(#8865): 粒子面板风已废除 — 声明默认风转为外部注入风
            // (extWind, 与天气云风同通道; RPC/扩展自建发射器程序化设风),
            // 方向°+强度→风向量(rad=dir·π/180, ext=(sin,cos)·强度; 0°=↑顺时针);
            // 单键给出时另一键取默认(方向300°/强度0)。
            // turbulence声明键已失效(湍流统一全局, 微风面板)。
            auto itD = m->defDefaults.find("wind_direction");
            auto itS = m->defDefaults.find("wind_strength");
            if (itD != m->defDefaults.end() || itS != m->defDefaults.end()) {
                float dir = itD != m->defDefaults.end() ? itD->second : 300.0f;
                float str = itS != m->defDefaults.end() ? itS->second : 0.0f;
                float rad = dir * 3.14159265f / 180.0f;
                cfg.extWindX = sinf(rad) * str;
                cfg.extWindY = cosf(rad) * str;
            }
        }
    }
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
    // 类别默认最大粒子数 — 必须在硬编码默认800(L618)与
    // json覆盖之后应用(此前放TypeMeta块被L618冲掉=实测max恒800);
    // json显式maxParticles仍获胜
    if (cfg.type >= (int)ParticleType::Count && !args.contains("maxParticles")) {
        auto m = ParticleRegistry::instance().getTypeMeta(cfg.type);
        if (m && m->countDefault > 0)
            cfg.maxParticles = m->countDefault;
    }
    rdF("dirX", cfg.dirX); rdF("dirY", cfg.dirY); rdF("dirZ", cfg.dirZ);
    rdF("coneAngle", cfg.coneAngle);
    rdI("textureIndex", cfg.textureIndex);   // 相对变体索引0-15(锁定); -1=随机
                                               // (uploadEmitterData: 绝对槽=tp.textureIndex+此值)
    // #1822(风主#8503调试加固): 越界textureIndex曾致绝对槽=32+39=71(越入type6
    // 花瓣贴图域)+fvidx=clamp(71-32,0,15)=15未注册变体(内置默认参数) → 银白
    // 卷曲大片+注入(38-41条件)全失效且kill后30/s重发难排查。防御: 超域钳0,
    // 保留-1随机语义 — 调试API必须稳健, 拒绝制造悬案
    // 上限=registry变体域容量(数据驱动; 动态类型register_type容量,
    // 内置16) — 动态类型36+变体不再被旧15钳成随机(风主#8699/#8700禁数量限制)
    {
        int capTex = ParticleRegistry::instance().variantCapacityOf(cfg.type);
        if (cfg.textureIndex >= capTex || cfg.textureIndex < -1)
            cfg.textureIndex = -1;
    }
    // (#2641)云雾(11)→烟雾(12)变体重映射(0-based; -1随机保持) — 旧云雾
    // sv{水蒸气/毒气/白云/乌云/雾气}→新烟雾sv{蒸气4/毒气/白云0/乌云1/雾气3}
    if (wasCloudMist && cfg.textureIndex >= 0)
        cfg.textureIndex = legacyCloudMistSvToSmoke(cfg.textureIndex);
    // (#2919)旧闪电10变体统一归一化为电场单一变体(sv7); 电场影响半径json可设
    // (fieldRangePx px, 0=按强度自动; applyEmitterPose面板路径单源写入)
    if (wasLightning) cfg.textureIndex = kSparkFieldVariant;
    rdF("fieldRangePx", cfg.fieldRangePx);
    rdF("gravityOverride", cfg.gravityOverride);
    rdF("windFactorOverride", cfg.windFactorOverride);
    rdF("sizeOverride", cfg.sizeOverride);
    rdF("sizeVariance", cfg.sizeVariance);   // #8704: 同类体型方差(负=类型默认)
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
    // #2857: 像素碰撞per-emitter json覆盖(与breeze/airwave同族; 缺省保持
    // 类型默认) — 接受bool/数值(参照normalMapEnabled双分支)
    {
        auto itP = args.find("pixelCollision");
        if (itP != args.end() && (itP->is_boolean() || itP->is_number()))
            cfg.pixelCollision = itP->is_boolean()
                ? itP->get<bool>() : (itP->get<double>() > 0.5);
    }
    rdF("viewAngle", cfg.viewAngle);
    rdF("lightDirStr", cfg.lightDirStr); // #1846c: 调试注入光照强度(彩虹清晰度系数验证)
    // #1873会话21(#8774"光照默认90/90"): 光照角json字段此前无读取通道(静默
    // 丢弃=API缺口) — 补齐(度0..360; 与面板光照滑条/emitters.update同语义)
    rdF("lightDirRoll", cfg.lightDirRoll);
    rdF("lightDirPitch", cfg.lightDirPitch);
    rdF("envAmbientCoef", cfg.envAmbientCoef); // per-emitter 环境光系数(0~2, 默认1; 光照完备性)
    rdI("emitPositionMode", cfg.emitPositionMode);
    // #8774v3(#1873 API缺口补齐): 各向异性/法线贴图per-emitter字段 — 旧版
    // rpcMakeEmitter无此通道, lua扩展发射器(鱼缸36发射器)anisoParams恒0=
    // "各向异性完全看不出"根因之一(applyAnisoDefaults只服务面板路径)。
    // anisoStrength=0关(与EmitterConfig语义同源); normalMapEnabled缺省保持
    // 结构默认。emitters.update同款字段见L2109区。
    rdF("anisoR", cfg.anisoR);
    rdF("anisoG", cfg.anisoG);
    rdF("anisoB", cfg.anisoB);
    rdF("anisoStrength", cfg.anisoStrength);
    {
        auto itN = args.find("normalMapEnabled");
        if (itN != args.end() && itN->is_boolean())
            cfg.normalMapEnabled = itN->get<bool>();
        else if (itN != args.end() && itN->is_number())
            cfg.normalMapEnabled = itN->get<double>() > 0.5;
    }
    rdF("normalStrength", cfg.normalStrength);
    return cfg;
}


// atlas槽rect变更后推送atlasUVs+页号到主+FS系统(set_pixels/set_texture_fbx
// 共用) — 旧态: atlasUVs_仅在init时快照一次, 后续槽rect变更对渲染不可见。
static void pushAtlasUVsToSystems() {
    using particles::g_particleSystem;
    using particles::g_particleSystemFS;
    using particles::g_particleTextures;
    if (g_particleSystem) {
        g_particleSystem->setAtlasUVs(g_particleTextures->getAtlasUVs(),
                                      g_particleTextures->getAtlasCount());
        // #1873(风主#8718): 页号(2D_ARRAY层)同步
        g_particleSystem->setAtlasPages(g_particleTextures->getAtlasPages(),
                                        g_particleTextures->getAtlasCount());
    }
    if (g_particleSystemFS) {
        g_particleSystemFS->setAtlasUVs(g_particleTextures->getAtlasUVs(),
                                        g_particleTextures->getAtlasCount());
        g_particleSystemFS->setAtlasPages(g_particleTextures->getAtlasPages(),
                                          g_particleTextures->getAtlasCount());
    }
}

// #1939: 场景贴图按名解析 — 精确名优先; miss时同主干(去扩展名)唯一命中
// 回退。与#1873目录搜索同哲学("贴图不要依赖指定的扩展名"): fbx/m2p缓存内
// 记录的扩展名只是历史值, 素材换容器格式(png→jpg)后主干一致即视为同一贴图;
// 主干多命中=歧义仍按未找到处理(不猜)。
static const fbx::FbxTexture* resolveSceneTexture(
        const fbx::FbxSceneData& scene, const std::string& name) {
    for (const auto& t : scene.textures)
        if (t.name == name) return &t;
    size_t dot = name.find_last_of('.');
    std::string stem = (dot == std::string::npos) ? name : name.substr(0, dot);
    if (stem.empty()) return nullptr;
    const fbx::FbxTexture* hit = nullptr;
    int n = 0;
    for (const auto& t : scene.textures) {
        size_t d = t.name.find_last_of('.');
        std::string ts = (d == std::string::npos) ? t.name : t.name.substr(0, d);
        if (ts == stem) {
            hit = &t;
            if (++n > 1) return nullptr;
        }
    }
    return n == 1 ? hit : nullptr;
}

    // 纯RPC/扩展场景(裸图无粒子配置+面板未开)粒子系统未初始化 —
    // 自动kick异步初始化(主循环下一帧消费requestParticleInit;
    // worker模式数秒就绪)。各op按原逻辑报"not ready", 调用方
    // (lua扩展/HTTP客户端)按错误稍后重试, 就绪后成功 — 与面板
    // 打开才初始化的懒加载语义兼容, RPC路径自愈。
    // === #1873R3: 动态类型注册(数据驱动 — 风主#8699/#8700) ===
    // register_type { name, behavior=-1, variants=N, defaultsFrom=-1,
    //                 tex_slot_w=0, tex_slot_h=0, panel=[{param,label,min,max,fmt,tip}] }
    //   → { type, base, variants }(type id/贴图槽段基址动态分配)
    // #1873(风主#8718"槽尺寸禁硬编码"): tex_slot_w/h>0 = 声明本类型槽位贴图
    //   尺寸(如扩展256×256=FBX原生分辨率零缩放); 0=默认128×128。
    //   声明经declareDynSlotDims: 布局前直接生效/布局后owner全量重建;
    //   持久化dyn_slots.txt → 下次启动布局即含声明。
    // #1873(风主#8696"通用API"): panel数组 = 面板参数声明(自描述滑条:
    //   param绑定vfxA..F通道/label标签/min/max范围/fmt格式/tip提示),
    //   参数面板按声明通用渲染 — 核心零类型特判。
static bool rpcParticle_register_type(const char* op, const json& args, json& out) {
    using namespace particles;
    auto& reg = ParticleRegistry::instance();
        std::string name = args.value("name", "");
        std::string nameEn = args.value("name_en", "");
        int behavior = args.value("behavior", -1);
        int variants = args.value("variants", 16);
        int defaultsFrom = args.value("defaultsFrom", -1);
        int texSlotW = args.value("tex_slot_w", 0);
        int texSlotH = args.value("tex_slot_h", 0);
        std::string err;
        int type = reg.registerType(name, behavior, variants, defaultsFrom, err);
        if (type < 0) { out["ok"] = false; out["error"] = err; return true; }
        // 注册者脚本路径(lua 宿主注入 _caller) — 扩展卸载按包前缀清场
        reg.setTypeSrc(type, args.value("_caller", ""));
        // 英文名i18n(name_en缺省=同name) — 面板类别名按UI语言显示
        if (!name.empty()) {
            try {
                auto& i18n = I18n::instance();
                i18n.setTranslation("zh_CN", name, name);
                i18n.setTranslation("en_US", name,
                                    nameEn.empty() ? name : nameEn);
            } catch (const std::exception& e) {
                LOGW("[粒子] rpc registerType i18n注册异常(%s): %s\n",
                     name.c_str(), e.what());
            } catch (...) {
                LOGW("[粒子] rpc registerType i18n注册未知异常(%s)\n", name.c_str());
            }
        }
        // #2108: 可选 hidden=true — 扩展内部类型不出现在特效编辑面板
        // 类型按钮区(如方块对抗的槽位/特效辅助类型); 类型本身完全功能
        // 可用(emit/持久化/按名复活/info rpc不受影响), 仅面板按钮过滤。
        if (args.value("hidden", false)) {
            if (reg.setTypeHidden(type, true))
                out["hidden"] = true;
        }
        // #2605: 可选 ui_after — 面板类型按钮插入锚(内置类型id);
        // 动态类型按钮插到该内置类型按钮之后(默认-1=末尾追加)
        if (args.contains("ui_after") && args["ui_after"].is_number()) {
            int ua = args["ui_after"].get<int>();
            if (reg.setUIAfter(type, ua))
                out["ui_after"] = ua;
        }
        auto m = reg.getTypeMeta(type);   // register_type 结果回显(快照)
        out["ok"] = true;
        out["type"] = type;
        out["base"] = m ? m->texBase : -1;
        out["variants"] = m ? m->varCapacity : variants;
        out["behavior"] = m ? m->behavior : behavior;
        // panel: 面板参数声明(在类型元信息上, 任何时刻可提交)
        if (args.contains("panel") && args["panel"].is_array()) {
            std::vector<TypePanelParam> pp;
            for (const auto& p : args["panel"]) {
                TypePanelParam d;
                d.param = p.value("param", "");
                d.label = p.value("label", "");
                d.minV = p.value("min", 0.0f);
                d.maxV = p.value("max", 1.0f);
                d.fmt = p.value("fmt", std::string("%.3f"));
                d.tip = p.value("tip", "");
                // #1873(风主#8766): 声明默认值 — applyTypeDefaults应用为
                // 面板成员初值(选类型/恢复默认; 缺省NAN=沿用defaultsFrom克隆)
                if (p.contains("default") && p["default"].is_number())
                    d.defV = std::clamp(p["default"].get<float>(),
                                        d.minV, d.maxV);
                if (d.param.size() < 4 || d.param.compare(0, 3, "vfx") != 0 ||
                    d.param[3] < 'A' || d.param[3] > 'F' || d.label.empty())
                    continue;  // 非法声明项忽略(param="vfxA"4字符)
                pp.push_back(std::move(d));
            }
            reg.setPanelParams(type, pp);
            out["panel"] = (int)pp.size();
        }
        // #1873(#8767): 可选 size — 动态类型默认sizeBase覆盖(defaultsFrom
        // 克隆值之上的显式声明; 面板"大小"滑条初值/rpcMakeEmitter同源一致)
        if (args.contains("size") && args["size"].is_number()) {
            float szBase = args["size"].get<float>();
            out["size"] = reg.setDefaultSizeBase(type, szBase);
        }
        // #2412: 可选 density — 水中密度(g/cm³相对水, 0=禁用): 声明后该类型
        // 3D物体与海洋水面真实浮力交互(ρ<1上浮/=1悬浮/>1下沉, 水中阻力+随流)
        if (args.contains("density") && args["density"].is_number()) {
            float rho = args["density"].get<float>();
            if (reg.setDensity(type, rho))
                out["density"] = rho;
            else
                out["density_error"] = "domain [0.05,20] or 0";
        }
        // #12296: 可选 sizeScale — 渲染尺寸缩放(动态mesh域出生/摆放pin
        // posSize.w乘数; 器物=5: 面板默认10≈50px@1080, #2594轻飘物×5同族口径)
        if (args.contains("sizeScale") && args["sizeScale"].is_number()) {
            float sc = args["sizeScale"].get<float>();
            if (reg.setSizeScale(type, sc))
                out["sizeScale"] = sc;
            else
                out["sizeScale_error"] = "domain [0.05,50]";
        }
        // #1873(风主14:16): 可选 emit_mode — 类别默认发射位置(鱼缸=5全屏;
        // applyTypeDefaults应用于动态类型, 0~5与面板发射位置滑条同语义)
        if (args.contains("emit_mode") && args["emit_mode"].is_number()) {
            int em = args["emit_mode"].get<int>();
            if (em >= 0 && em <= 5) {
                reg.setEmitModeDefault(type, em);
                out["emit_mode"] = em;
            }
        }
        // 可选 count/light_roll/light_pitch — 类别默认
        // 最大粒子数与光照角(面板滑条初值/rpcMakeEmitter/恢复默认三源同源;
        // 鱼缸: 随机模式60条 + 光照90/90)
        if (args.contains("count") && args["count"].is_number()) {
            int cnt = args["count"].get<int>();
            if (reg.setCountDefault(type, cnt))
                out["count"] = cnt;
        }
        if (args.contains("light_roll") && args["light_roll"].is_number() &&
            args.contains("light_pitch") && args["light_pitch"].is_number()) {
            float lr = args["light_roll"].get<float>();
            float lp = args["light_pitch"].get<float>();
            if (reg.setLightDefaults(type, lr, lp)) {
                out["light_roll"] = lr;
                out["light_pitch"] = lp;
            }
        }
        // #8865(风主"所有参数默认值都应可API修改"): defaults={字段=值} —
        // 类别通用参数默认值(任意子集; 面板滑条初值/恢复默认/rpcMakeEmitter
        // 新建发射器三源同源; 字段表=applyDefDefault/applyDefDefaultCfg映射;
        // 例外: mouse_attract仅面板侧(Environment注入), wind_direction/
        // wind_strength/turbulence在rpcMakeEmitter内cross-key合成风向量)
        if (args.contains("defaults") && args["defaults"].is_object()) {
            std::map<std::string, float> kv;
            for (auto dIt = args["defaults"].begin();
                 dIt != args["defaults"].end(); ++dIt) {
                if (dIt.value().is_number())
                    kv[dIt.key()] = dIt.value().get<float>();
            }
            if (!kv.empty() && reg.setDefDefaults(type, kv))
                out["defaults"] = args["defaults"];
        }
        // fsExitDefaults={字段=值} — 切出全屏(发射位置5→非5)时的
        // 参数声明表(字段名与emitters.update的EmitterConfig命名同源)。
        // 空表/缺省=未声明。
        if (args.contains("fsExitDefaults") &&
            args["fsExitDefaults"].is_object()) {
            std::map<std::string, float> kv;
            for (auto dIt = args["fsExitDefaults"].begin();
                 dIt != args["fsExitDefaults"].end(); ++dIt) {
                if (dIt.value().is_number())
                    kv[dIt.key()] = dIt.value().get<float>();
            }
            if (reg.setFsExitDefaults(type, kv)) {
                out["fsExitDefaults"] = args["fsExitDefaults"];
                out["fsExitDefaultsCount"] = (int)kv.size();
            }
        }
        // fsEnterDefaults={字段=值} — 切入全屏(发射位置非5→5)时的
        // 参数声明表(与fsExitDefaults#1964完全对称)。空表/缺省=未声明。
        if (args.contains("fsEnterDefaults") &&
            args["fsEnterDefaults"].is_object()) {
            std::map<std::string, float> kv;
            for (auto dIt = args["fsEnterDefaults"].begin();
                 dIt != args["fsEnterDefaults"].end(); ++dIt) {
                if (dIt.value().is_number())
                    kv[dIt.key()] = dIt.value().get<float>();
            }
            if (reg.setFsEnterDefaults(type, kv)) {
                out["fsEnterDefaults"] = args["fsEnterDefaults"];
                out["fsEnterDefaultsCount"] = (int)kv.size();
            }
        }
        // 槽尺寸声明(先于ensureSlots — 布局消费前生效)
        // ★#8884(1秒出鱼): 段级整段声明+逐槽声明互踩=中间态翻转(整段先把
        // 非均匀槽[256x512素材]翻成默认256x256, 逐槽再翻回) → 两次changed
        // 排队relayout → A帧relayout虽"布局无变化"但窗口期排队+防御开销。
        // 改: 有tex_slot_dims逐槽表时, 段级默认只声明**表未覆盖的槽**(逐槽
        // 最终值原子落地, 稳态启动零changed零排队)。
        bool hasSlotDims = args.contains("tex_slot_dims") &&
                           args["tex_slot_dims"].is_array();
        // #2572R2: g_particleTextures未就绪(register_type早于ParticleUI::init
        // 懒加载)时dims声明不丢弃 — 暂存TypeMeta.pendingSlotDims,
        // replayPendingSlotDims()在纹理管理器就绪后重放(否则法线槽dims
        // 永不落地, 缩略图进程每跑一次就把落盘镜像打回无法线段)。
        bool texturesReady = g_particleTextures != nullptr;
        if (m && hasSlotDims) {
            // 逐槽收集(段级默认w/h+逐槽表合成: 表覆盖槽用表值, 未覆盖用段默认)
            const auto& dimsA = args["tex_slot_dims"];
            int nA = std::min<int>((int)dimsA.size(), m->varCapacity);
            std::vector<std::array<int, 3>> pd;
            pd.reserve(m->varCapacity);
            for (int i = 0; i < m->varCapacity; i++) {
                int dw = texSlotW, dh = texSlotH;   // 缺省=段级默认
                if (i < nA) {
                    const auto& d = dimsA[i];
                    if (d.is_array() && d.size() >= 2 &&
                        d[0].get<int>() > 0 && d[1].get<int>() > 0) {
                        dw = d[0].get<int>();
                        dh = d[1].get<int>();
                    }
                }
                if (dw > 0 && dh > 0)
                    pd.push_back({i, dw, dh});
            }
            reg.storePendingSlotDims(type, std::move(pd));
        }
        if (m && g_particleTextures && texSlotW > 0 && texSlotH > 0) {
            bool dec = true;
            if (hasSlotDims) {
                const auto& dimsA = args["tex_slot_dims"];
                int nA = std::min<int>((int)dimsA.size(), m->varCapacity);
                for (int i = 0; i < m->varCapacity; i++) {
                    bool covered = false;
                    if (i < nA) {
                        const auto& d = dimsA[i];
                        if (d.is_array() && d.size() >= 2 &&
                            d[0].get<int>() > 0 && d[1].get<int>() > 0)
                            covered = true;
                    }
                    if (!covered)
                        dec = g_particleTextures->declareDynSlotDims(
                                  name, i, 1, texSlotW, texSlotH)
                              && dec;
                }
            } else {
                dec = g_particleTextures->declareDynSlotDims(
                    name, 0, m->varCapacity, texSlotW, texSlotH);
            }
            out["tex_slot"] = dec ? json{{"w", texSlotW}, {"h", texSlotH}}
                                  : json{"error", "declare failed (range)"};
        }
        // #1873(风主#8703/#8717): 逐槽尺寸声明 — 非均匀素材(如鱼部件图集
        // 256×512)按槽真实尺寸登记, 布局一次成型零relayout零压扁;
        // 缺省槽仍用tex_slot_w/h。tex_slot_dims=[[w,h]×variant] 下标=变体号。
        // (declareDynSlotDims持锁写s_slotDims+持久化dyn_slots.txt, 行序
        //  晚于统一段声明行 → initSlotDims顺序应用时逐槽行获胜 ✓)
        if (m && texturesReady && args.contains("tex_slot_dims") &&
            args["tex_slot_dims"].is_array()) {
            const auto& dims = args["tex_slot_dims"];
            int n = std::min<int>((int)dims.size(), m->varCapacity);
            int declared = 0;
            for (int i = 0; i < n; i++) {
                const auto& d = dims[i];
                if (!d.is_array() || d.size() < 2) continue;
                int dw = d[0].get<int>(), dh = d[1].get<int>();
                if (dw <= 0 || dh <= 0) continue;
                if (g_particleTextures->declareDynSlotDims(name, i, 1, dw, dh))
                    declared++;
            }
            out["tex_slot_dims"] = declared;
        }
        // 动态域槽尺寸预排(ensureSlots 同源) — 注册即可生成, 无需额外调用
        if (m && g_particleTextures)
            g_particleTextures->ensureSlots(m->texBase, m->varCapacity);
        // === #1873(会话21): 按名槽位注册即复活 ===
        // 冷启动时序: sidecar解析(主线程, 极早)早于扩展lua注册(粒子就绪后)
        // → 按名槽位在parse端无从解析(R8)。配合curve.cpp parse保留active,
        // 此处注册成功后按名扫描全量imageParticles: 悬空id按名校正;
        // 当前媒体存在未解析槽(注册前getTypeMeta为空) → restoreFromPersisted
        // 重建发射器(通用机制, 任何扩展的按名槽位; 已解析槽零扰动不重建)。
        {
            // (curve.h已在全局命名空间声明 g_overlay/g_imgPartMtx — 限定名
            //  直接引用; 块作用域extern重声明在MSVC下被折叠进fccrpc命名空间
            //  =LNK2019 fccrpc::g_overlay根因, 删除)
            // v2修正: 旧版"unresolved=getTypeMeta(现id)"在register_type执行
            // 时本类型刚注册完=恒false → 永不重建(实测冷启动0鱼)。改判据=
            // 当前媒体存在**本类型按名数据槽**(数据在场即激活,#10227) —
            // 冷启动sidecar解析早于
            // 扩展注册, 之前面板重建(createCustomEmitter守卫)跳过该槽 →
            // 注册即补全量restoreFromPersisted(killAll+按槽重发, 同图同参数
            // 无感); 非当前媒体只做id按名归一不触发。
            bool needRestore = false;
            if (!name.empty()) {             // 空名禁扫描(防空名槽位误归一)
                std::lock_guard<std::recursive_mutex> lk(::g_imgPartMtx);
                for (auto& kv : ::g_overlay.imageParticles) {
                    for (auto& ps : kv.second) {
                        if (ps.selectedTypeName != name) continue;
                        if (ps.selectedType < (int)ParticleType::Count) continue;
                        ps.selectedType = type;      // id按名归一(悬空/旧id校正)
                        if (kv.first == ::g_overlay.currentImage)
                            needRestore = true;   // 数据在场即激活(#10227)
                    }
                }
            }
            if (needRestore)
                rpcOnOwnerAsync([] {
                    if (g_particleUI) g_particleUI->restoreFromPersisted();
                });
        }
        return true;
}

static bool rpcParticle_unregister_type(const char* op, const json& args, json& out) {
    using namespace particles;
    auto& reg = ParticleRegistry::instance();
        int type = args.value("type", -1);
        bool ok = reg.unregisterType(type);
        out["ok"] = ok;
        if (!ok) out["error"] = "type not registered";
        return true;
}

    // === #2059: kill_types_by_src — 按注册来源前缀清场(扩展卸载链调用) ===
    // args: {prefix} — 清该包 register_type 注册的全部类型:
    // 双系统发射器+活粒子(含永生粒子)+注册态(槽段/变体域/面板类别)。
    // 返回 {killed:[type...]}。
static bool rpcParticle_kill_types_by_src(const char* op, const json& args, json& out) {
    using namespace particles;
    auto& reg = ParticleRegistry::instance();
        std::string prefix = args.value("prefix", "");
        if (prefix.empty()) {
            out["error"] = "kill_types_by_src: prefix required";
            return true;
        }
        std::vector<int> types = reg.typesBySrcPrefix(prefix);
        json killed = json::array();
        for (int t : types) {
            rpcOnOwnerAsync([t] {
                auto clearSys = [t](ParticleSystem* sys) {
                    if (!sys) return;
                    auto ems = sys->getEmitters();
                    for (size_t i = 0; i < ems.size(); i++)
                        if (ems[i].type == t) sys->removeEmitter((int)i);
                    sys->killTypeParticles(t);  // 永生粒子(鱼缸类)一并清
                };
                clearSys(g_particleSystem);
                clearSys(g_particleSystemFS);
            });
            reg.unregisterType(t);
            killed.push_back(t);
        }
        out["ok"] = true;
        out["killed"] = std::move(killed);
        return true;
}

    // === #1873(#1929槽位尺寸错位自愈): declare_slot_dims — 已注册类型的
    // 逐槽尺寸重声明(通用API) ===
    // args: { type, dims=[[w,h]×variant] } — 与register_type的tex_slot_dims
    // 同构; declareDynSlotDims幂等(尺寸变化自动排队relayout)。供扩展在
    // 缓存重建/解析缺项自愈后修正槽声明, 无需unregister重注册(会清变体域)。
static bool rpcParticle_declare_slot_dims(const char* op, const json& args, json& out) {
    using namespace particles;
    auto& reg = ParticleRegistry::instance();
        int type = args.value("type", -1);
        auto m = reg.getTypeMeta(type);   // 快照(锁外使用零悬垂)
        if (!m) {
            out["ok"] = false;
            out["error"] = "declare_slot_dims: type not registered";
            return true;
        }
        if (!g_particleTextures || !args.contains("dims") ||
            !args["dims"].is_array()) {
            out["ok"] = false;
            out["error"] = "declare_slot_dims: dims array required";
            return true;
        }
        const auto& dims = args["dims"];
        int n = std::min<int>((int)dims.size(), m->varCapacity);
        int declared = 0;
        for (int i = 0; i < n; i++) {
            const auto& d = dims[i];
            if (!d.is_array() || d.size() < 2) continue;
            int dw = d[0].get<int>(), dh = d[1].get<int>();
            if (dw <= 0 || dh <= 0) continue;
            if (g_particleTextures->declareDynSlotDims(m->name, i, 1, dw, dh))
                declared++;
        }
        out["ok"] = true;
        out["declared"] = declared;
        return true;
}

    // === #1873: set_panel_params — 更新已注册类型的面板参数声明(通用API) ===
    // args: { type, panel=[{param,label,min,max,fmt,tip}] }
    //   与 register_type panel 字段同构; 单独提交便于扩展分步注册。
static bool rpcParticle_set_panel_params(const char* op, const json& args, json& out) {
    using namespace particles;
    auto& reg = ParticleRegistry::instance();
        int type = args.value("type", -1);
        if (!args.contains("panel") || !args["panel"].is_array()) {
            out["ok"] = false;
            out["error"] = "panel array required";
            return true;
        }
        std::vector<TypePanelParam> pp;
        for (const auto& p : args["panel"]) {
            TypePanelParam d;
            d.param = p.value("param", "");
            d.label = p.value("label", "");
            d.minV = p.value("min", 0.0f);
            d.maxV = p.value("max", 1.0f);
            d.fmt = p.value("fmt", std::string("%.3f"));
            d.tip = p.value("tip", "");
            // #1873(风主#8766): 声明默认值(同register_type panel字段)
            if (p.contains("default") && p["default"].is_number())
                d.defV = std::clamp(p["default"].get<float>(),
                                    d.minV, d.maxV);
            if (d.param.size() < 4 || d.param.compare(0, 3, "vfx") != 0 ||
                d.param[3] < 'A' || d.param[3] > 'F' || d.label.empty())
                continue;  // 非法声明项忽略(param="vfxA"4字符)
            pp.push_back(std::move(d));
        }
        reg.setPanelParams(type, pp);
        out["ok"] = true;
        out["panel"] = (int)pp.size();
        return true;
}

static bool rpcParticle_info(const char* op, const json& args, json& out) {
    using namespace particles;
    auto& reg = ParticleRegistry::instance();
        json types = json::array();
        // 含动态注册类型(17) — 遍历全部枚举类型
        // #8700(风主"粒子类别全部动态"): 动态注册类型(registry.register_type)
        // 并入枚举 — 旧循环 t<Count 漏列动态类型(17+) → info查询永远看不到
        for (int t = 0; t < (int)ParticleType::Count; t++) {
            std::vector<std::string> names;
            int n = reg.getVariantNames(t, names);
            if (n <= 0 && particleTypeTexBase(t) < 0) continue;
            json entry;
            entry["type"] = t;
            json arr = json::array();
            int domain = reg.variantDomainCount(t);
            int tbase = particleTypeTexBase(t);
            for (int i = 0; i < domain; i++) {
                json v;
                std::string nm = (i < n) ? names[i] : "";
                if (nm.empty()) {
                    v["cn"] = nullptr;
                } else {
                    v["cn"] = nm;
                }
                // 变体10-15=动态域槽(variantAtlasSlot) — 顺带修
                // type6 v10-15 旧显示错槽(base+10..15 与其他类型内置槽冲突)
                int slot = variantAtlasSlot(tbase, i);
                v["slot"] = slot;
                // #1873(风主13:52): 变体尺寸默认/滑条上限(诊断/验收用)
                float vSzDef = reg.variantSizeDefault(t, i);
                float vSzMax = reg.variantSizeMax(t, i);
                if (vSzDef >= 0.0f) v["size"] = vSzDef;
                if (vSzMax > 0.0f)  v["sizeMax"] = vSzMax;
                if (g_particleTextures) {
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
        // 动态注册类型(id≥Count) — registry元信息驱动, 零硬编码
        for (int t : reg.dynamicTypes()) {
            auto m = reg.getTypeMeta(t);   // 快照(锁外使用零悬垂)
            if (!m) continue;
            json entry;
            entry["type"] = t;
            entry["name"] = m->name;
            entry["behavior"] = m->behavior;
            if (m->hidden) entry["hidden"] = true;  // #2108 内部类型(面板不可见)
            std::vector<std::string> names;
            int n = reg.getVariantNames(t, names);
            json arr = json::array();
            for (int i = 0; i < m->varCapacity; i++) {
                json v;
                std::string nm = (i < n) ? names[i] : "";
                // ★#1873修复(strlen(NULL)崩溃): 三目 `nm.empty() ? nullptr : nm` 的
                // 共同类型=std::string(nullptr→const char*→string隐式链), 编译器生成
                // `std::string(nullptr)` → 内联strlen(NULL)→C0000005。动态类型变体
                // 未注册时(nm空)100%复现(如鱼缸register_type后变体延迟注册窗口)。
                // 实证: VEH崩溃文件每条=ExceptionAddress fcc.exe+0x596641(strlen
                // 内部), 调用链rva 0x3BDD3D=rpcParticle动态循环本行。与静态循环
                // (L941 if/else版, 前人已修同款)对齐。
                if (nm.empty()) {
                    v["cn"] = nullptr;
                } else {
                    v["cn"] = nm;
                }
                int slot = variantAtlasSlot(m->texBase, i);   // own-domain: base+i
                v["slot"] = slot;
                // #1873(风主13:52): 变体尺寸默认/滑条上限(诊断/验收用)
                float vSzDef = reg.variantSizeDefault(t, i);
                float vSzMax = reg.variantSizeMax(t, i);
                if (vSzDef >= 0.0f) v["size"] = vSzDef;
                if (vSzMax > 0.0f)  v["sizeMax"] = vSzMax;
                if (g_particleTextures) {
                    int w = 0, h = 0;
                    g_particleTextures->getSlotDim(slot, w, h);
                    v["w"] = w; v["h"] = h;
                    v["generated"] = g_particleTextures->slotGenerated(slot);
                    v["uploaded"] = g_particleTextures->slotUploaded(slot);
                }
                arr.push_back(std::move(v));
            }
            entry["variants"] = std::move(arr);
            types.push_back(std::move(entry));
        }
        out["types"] = std::move(types);
        // 发射器列表 + 全局统计(emitters_ 非线程安全 → owner线程同步读)
        if (g_particleSystem) {
            ParticleSystem* fsSys = g_particleSystemFS;   // FS 全屏发射器并入枚举
            json ems = rpcOnOwnerSync<json>([fsSys] {
                json arr = json::array();
                auto dump = [&](ParticleSystem* sys, bool bias) {
                    if (!sys) return;
                    for (int i = 0; i < sys->getEmitterCount(); i++) {
                        const EmitterConfig& e = sys->getEmitter(i);
                        if (e.type < 0) continue;
                        json j;
                        j["id"] = bias ? (i | 0x40000000) : i;
                        j["type"] = (int)e.type;
                        j["rate"] = e.emitRate;
                        j["max"] = e.maxParticles;
                        j["tex"] = e.textureIndex;
                        j["fs"] = bias;
                        // 扩展自愈读取字段(游速倍率/视角/重力/尺寸覆盖)
                        j["vfxF"] = e.vfxF;
                        j["vfxB"] = e.vfxB;   // #8729: 摆尾幅度(自愈旧档倍率迁移)
                        j["vfxC"] = e.vfxC;   // #8729: 鼠标交互强度(自愈旧默认正吸引)
                        j["viewAngle"] = e.viewAngle;
                        j["gravityOverride"] = e.gravityOverride;
                        j["sizeOverride"] = e.sizeOverride;
                        j["sizeVariance"] = e.sizeVariance; // #8769: info缺此字段→watchdog判"缺失"误补全量发射器=update风暴
                        j["envAmbientCoef"] = e.envAmbientCoef; // #8729: 环境光(自愈旧档暗值)
                        // #2857: 像素碰撞读回 — info缺输出=勾选框/存档链路验证盲区
                        j["pixelCollision"] = e.pixelCollision;
                        // 光照三参数读回 — fsExitDefaults声明值验证
                        // (emitters.update已支持同名写入, info缺输出=验证盲区)
                        j["lightDirStr"] = e.lightDirStr;
                        j["lightDirRoll"] = e.lightDirRoll;
                        j["lightDirPitch"] = e.lightDirPitch;
                        // 几何/模式字段 — watchdog自愈僵尸发射器(sidecar
                        // 遗留 mode5/size全0=中心点发射堆)需读出才能检测;
                        // emitters.update已支持同名字段写入, 闭环。
                        j["mode"] = e.emitPositionMode;
                        j["dirX"] = e.dirX;
                        j["posY"] = e.posY;
                        j["sizeX"] = e.sizeX;
                        j["sizeY"] = e.sizeY;
                        j["sizeZ"] = e.sizeZ;
                        // #8775: aniso/法线字段读回 — emitters.update已支持同名
                        // 写入, info缺输出=默认值验证盲区(读不回0.5)
                        j["anisoR"] = e.anisoR;
                        j["anisoG"] = e.anisoG;
                        j["anisoB"] = e.anisoB;
                        j["anisoStrength"] = e.anisoStrength;
                        j["normalMapEnabled"] = e.normalMapEnabled;
                        j["normalStrength"] = e.normalStrength;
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
            // #2077修复②: 热重载管线在飞(全粒子组后台编译中) — ok在编译期
            // 保持旧值=陈旧; 自愈逻辑须busy时顺延复查, 仅!busy且false才重试
            // (防长编译期重提交→重编译排队的自愈风暴)
            out["shader_reload_busy"] = hotreload::status().inFlight > 0;
            // #1822: 编译失败原因(驱动infoLog, 空串=无错) — 排障不再盲猜
            out["shader_reload_error"] = g_particleSystem->lastReloadError();
            // FXAA后处理开关状态(3D渲染抗锯齿, 默认开)
            out["fxaa"] = g_particleSystem->fxaaEnabled();
        }
        out["ready"] = g_particleSystem != nullptr;
        return true;
}

    // FXAA开关(3D渲染抗锯齿) — lua: fcc.rpc('particle','fxaa',{enabled=1})
    // debug-server: POST /rpc/particle/fxaa {"enabled":0}; enabled缺省=查询
static bool rpcParticle_fxaa(const char* op, const json& args, json& out) {
    using namespace particles;
        if (!g_particleSystem) {
            out["error"] = "fxaa: system not ready";
            return true;
        }
        if (args.contains("enabled")) {
            bool en = args.value("enabled", 1) != 0;
            g_particleSystem->setFxaaEnabled(en);
            if (g_particleSystemFS)
                g_particleSystemFS->setFxaaEnabled(en);
        }
        out["ok"] = true;
        out["enabled"] = g_particleSystem->fxaaEnabled();
        return true;
}

    // #12635-2 烟雾交互画笔强度 — lua: fcc.rpc('particle','set_smoke_brush',{k=0.5})
    // debug-server: POST /rpc/particle/set_smoke_brush {"k":-0.5}; k缺省=查询
    // (云交互#2663同款: 正=生成轨迹烟带~负=驱散吹洞; 渲染期属性不落盘)
static bool rpcParticle_set_smoke_brush(const char* op, const json& args, json& out) {
    using namespace particles;
        if (!g_particleSystem) {
            out["error"] = "set_smoke_brush: system not ready";
            return true;
        }
        if (args.contains("k")) {
            float k = std::clamp(args.value("k", 0.10f), -1.0f, 1.0f);
            g_particleSystem->setSmokeBrushK(k);
            if (g_particleSystemFS)
                g_particleSystemFS->setSmokeBrushK(k);
        }
        out["ok"] = true;
        out["k"] = g_particleSystem->smokeBrushK();
        return true;
}

static bool rpcParticle_register_variant(const char* op, const json& args, json& out) {
    using namespace particles;
    auto& reg = ParticleRegistry::instance();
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
        // #1873(风主#8766): 推荐最大粒子数 — 变体切换时应用为粒数滑条值
        // (按物种合适粒数: 掠食鱼1-3/群游小鱼18等; 随机模式硬上限由扩展
        //  注入cs_variant_pick实现)
        int cnt = args.value("count", -1);
        if (cnt > 0)
            reg.setVariantRecommendedCount(type, got - particleTypeTexBase(type),
                                           cnt);
        // #1873(风主13:52): 变体尺寸默认/大小滑条上限 — 巨鱼默认3上限30,
        // 小鱼上限100; 变体切换应用默认, 面板滑条按变体取上限
        float szDef = args.value("size", -1.0f);
        float szMax = args.value("sizeMax", -1.0f);
        if (szDef >= 0.0f || szMax > 0.0f)
            reg.setVariantSizeRange(type, got - particleTypeTexBase(type),
                                    szDef, szMax);
        // #2012(风主#9127): 自选槽位补复活 — 当前媒体存在本类型自选激活槽
        // (随机模式+variantCountN>0)时, 变体域就绪后去抖重建(register_type
        // 即复活早于变体注册, 自选多emitter结构曾在域=0时退化为随机单)。
        {
            std::lock_guard<std::recursive_mutex> lk(::g_imgPartMtx);
            const auto& cur = ::g_overlay.currentImage;
            if (!cur.empty()) {
                auto it = ::g_overlay.imageParticles.find(cur);
                if (it != ::g_overlay.imageParticles.end())
                    for (const auto& ps : it->second)
                        if (ps.selectedType == type &&
                            ps.paramTexIdx == 0 && ps.variantCountN > 0) {
                            queueVariantReviveRestore();
                            break;
                        }
            }
        }
        out["slot"] = got;
        out["count"] = cnt;
        return true;
}

static bool rpcParticle_set_params(const char* op, const json& args, json& out) {
    using namespace particles;
    auto& reg = ParticleRegistry::instance();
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
        // 参数写registry(权威源)后立即推GPU副本(线程安全; GL线程脏上传)
        if (g_particleSystem)
            g_particleSystem->setVariantParams(type, variant,
                                               p.shape, p.fallA, p.fallB, p.user);
        out["ok"] = true;
        return true;
}

static bool rpcParticle_get_params(const char* op, const json& args, json& out) {
    using namespace particles;
    auto& reg = ParticleRegistry::instance();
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
static bool rpcParticle_export_atlas(const char* op, const json& args, json& out) {
    using namespace particles;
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
static bool rpcParticle_set_pixels(const char* op, const json& args, json& out) {
    using namespace particles;
    auto& reg = ParticleRegistry::instance();
        // args: {type, variant, w, h, pixels_b64} — w/h必须与槽位布局一致
        // (动态槽=128x128; 内置槽查slot_info; 尺寸不符拒绝)
        int type = args.value("type", -1);
        int variant = args.value("variant", -1);
        int base = particleTypeTexBase(type);
        // 上限=registry变体域容量(数据驱动 — 动态类型36+变体)
        if (base < 0 || variant < 0 ||
            variant >= reg.variantCapacityOf(type)) {
            out["error"] = "set_pixels: invalid type/variant";
            return true;
        }
        if (!g_particleTextures) {
            out["error"] = "set_pixels: texture manager not ready";
            return true;
        }
        // 同set_mesh — GL上传必须owner路由激活(防rpc线程裸跑SEH)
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
        // 槽位真值回传: variantAtlasSlot(base,variant)=渲染寻址(uTexBase系)
        // 与register_variant返回值可能错位, 调用方以此校准注入区间
        out["slot"] = slot;
        out["base"] = base;
        if (!ok) out["error"] = "set_pixels: setSlotPixelsAsync failed";
        // set_pixels可能首登记槽rect(动态槽/新槽) — 推送atlasUVs到
        // 主+FS系统。旧态: atlasUVs_仅在init时setAtlasUVs一次快照, 后续
        // set_pixels的rect变更对渲染不可见 → FS侧faK=旧rect采样错区域
        // (多鱼同图案/白块, slot_info gen/up=true仍绿灯的"半同步"悬案根因)。
        if (ok) pushAtlasUVsToSystems();
        return true;
}

    // === #1873(风主): fbx 贴图直传槽位 — lua 零像素折腾的一步式通用API ===
    // args: {type, variant, path, texture=名 | mesh=idx,
    //        keys?: [{rgb:[r,g,b 0..1], tol, soft}] (<=8, 标准chroma key),
    //        dilate?: float 透明区边缘扩张轮数}
    // 流程: 场景缓存取 FbxTexture(mip0) → 按声明 chroma key → dilate →
    //       resizeRGBA(box-filter 缩至槽尺寸) → setSlotPixelsAsync 异步上传
    //       → setAtlasUVs 推送主+FS(同 set_pixels 语义)。
    // 素材幕色语义完全由调用方声明; 不声明 key 时忠实直传(通用默认)。
static bool rpcParticle_set_texture_fbx(const char* op, const json& args, json& out) {
    using namespace particles;
    auto& reg = ParticleRegistry::instance();
        int type = args.value("type", -1);
        int variant = args.value("variant", -1);
        int base = particleTypeTexBase(type);
        // 上限=registry变体域容量(数据驱动 — 动态类型36+变体)
        if (base < 0 || variant < 0 ||
            variant >= reg.variantCapacityOf(type)) {
            out["error"] = "set_texture_fbx: invalid type/variant";
            return true;
        }
        if (!g_particleTextures) {
            out["error"] = "set_texture_fbx: texture manager not ready";
            return true;
        }
        // 同 set_pixels/set_mesh — GL 上传必须 owner 路由激活
        if (!particles::particleRouteActive()) {
            out["error"] = "set_texture_fbx: owner route not active yet (retry)";
            return true;
        }
        std::string path = args.value("path", "");
        auto scene = fccrpc::fbxSceneCacheGet(path);
        if (!scene) {
            out["error"] =
                "set_texture_fbx: no cached scene (fbx.mesh_groups first)";
            return true;
        }
        // 定位贴图: 按名 或 按部件材质(按名=主干回退解析, #1939容器格式无关)
        const fbx::FbxTexture* tex = nullptr;
        if (args.contains("texture") && args["texture"].is_string()) {
            std::string want = args["texture"].get<std::string>();
            tex = resolveSceneTexture(*scene, want);
            if (!tex) {
                out["error"] = "set_texture_fbx: texture not found: " + want;
                return true;
            }
        } else if (args.contains("mesh")) {
            int mi = args["mesh"].get<int>();
            if (mi < 0 || mi >= (int)scene->meshes.size()) {
                out["error"] = "set_texture_fbx: bad mesh idx";
                return true;
            }
            const auto& m = scene->meshes[mi];
            int ti = (m.material >= 0 &&
                      m.material < (int)scene->materials.size())
                         ? scene->materials[m.material].texture : -1;
            if (ti < 0 || ti >= (int)scene->textures.size()) {
                out["error"] = "set_texture_fbx: mesh has no texture";
                return true;
            }
            tex = &scene->textures[ti];
        } else {
            out["error"] = "set_texture_fbx: need texture=name or mesh=idx";
            return true;
        }
        if (tex->w <= 0 || tex->h <= 0 || tex->rgba.empty()) {
            out["error"] = "set_texture_fbx: empty texture";
            return true;
        }
        // mip0 副本(不动场景缓存; tex.rgba 含全 mip 连续存储)
        std::vector<uint32_t> px(tex->rgba.begin(),
                                 tex->rgba.begin() +
                                     (size_t)tex->w * (size_t)tex->h);
        // chroma key (素材幕色语义): 仅按调用方**显式声明**的 keys 执行 —
        // 标准 chroma key 滤镜语义。通用默认=忠实贴图直传(与 fbx 查看器一致,
        // 不透明 mesh 渲染无需键控; 无任何内容启发式自动推导)。
        {
            fbx::FbxChromaKey keys[8];
            int nk = 0;
            if (args.contains("keys") && args["keys"].is_array()) {
                for (const auto& k : args["keys"]) {
                    if (nk >= 8) break;
                    if (!k.contains("rgb") || !k["rgb"].is_array() ||
                        k["rgb"].size() < 3) continue;
                    for (int c = 0; c < 3; ++c)
                        keys[nk].rgb[c] = k["rgb"][c].get<float>();
                    keys[nk].tol = k.value("tol", 0.22f);
                    keys[nk].soft = k.value("soft", 0.10f);
                    ++nk;
                }
            }
            if (nk > 0)
                fbx::chromaKeyPixels(px, tex->w, tex->h, keys, nk);
            out["keysUsed"] = nk;
        }
        // 透明区边缘扩张(仅显式keys产生alpha后有效果; 缺省2px无键控时零操作)
        {
            float d = args.value("dilate", 2.0f);
            if (d > 0.5f)
                fbx::dilateTransparentPixels(px, tex->w, tex->h,
                                             (int)std::ceil(d));
        }
        // 槽直传(原生分辨率零缩放, 见下方#8719守卫)
        int slot = variantAtlasSlot(base, variant);
        // #1873(风主#8719"fbx贴图合并atlas禁止改变分辨率"): 槽尺寸≠素材原生
        // 尺寸=自动按素材尺寸重声明该槽(动态域), 保证合并零缩放。
        //   布局未构建(启动早期/#8703登记序) → 声明即生效, 直传零relayout;
        //   布局已构建 → 排队relayout, 本次直传不再进行, 调用方重试自然成功。
        // (内置类型固定程序槽段不在此列 — declareDynSlotDims域守卫拒绝)
        {
            int sw = 0, sh = 0;
            g_particleTextures->getSlotDim(slot, sw, sh);
            if (sw > 0 && sh > 0 && (tex->w != sw || tex->h != sh)) {
                // #2572R2: name键声明(动态类型; 内置段name不可解析=域守卫拒绝等价)
                g_particleTextures->declareDynSlotDims(reg.typeName(type),
                                                       variant, 1, tex->w, tex->h);
                if (g_particleTextures->isRelayoutPending()) {
                    out["ok"] = false;
                    out["error"] =
                        "set_texture_fbx: slot dims redeclared (native "
                        "resolution), retry after atlas relayout";
                    out["relayout"] = true;
                    out["slot"] = slot;
                    out["srcW"] = tex->w;
                    out["srcH"] = tex->h;
                    return true;
                }
            }
        }
        // 槽直传(零变换) — setSlotFromRGBA 原样写入, 槽 row0=素材图像
        // 顶部行(stb解码行序)。顶点UV=fbx原始值(如v∈[1,1.5] tile域)唯一事实
        // 源, FS注入端按 row=(1-fract(v))×槽H 采样 = 与 fbx 查看器
        // (GL翻转上传+REPEAT wrap → row=(1-frac(v))×H) 逐像素同一行序。
        bool ok = g_particleTextures->setSlotFromRGBA(
            slot, (const uint8_t*)px.data(), tex->w, tex->h);
        out["ok"] = ok;
        out["slot"] = slot;
        out["srcW"] = tex->w;
        out["srcH"] = tex->h;
        if (!ok) out["error"] = "set_texture_fbx: setSlotFromRGBA failed";
        if (ok) pushAtlasUVsToSystems();
        return true;
}

static bool rpcParticle_slot_info(const char* op, const json& args, json& out) {
    using namespace particles;
    auto& reg = ParticleRegistry::instance();
        int type = args.value("type", -1);
        int variant = args.value("variant", 0);
        int base = particleTypeTexBase(type);
        // 上限=registry变体域容量(数据驱动)
        if (base < 0 || variant < 0 ||
            variant >= reg.variantCapacityOf(type)) {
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

    // #1873R8: atlas上传管线诊断 — 定位GPU上传断点(atlasTexture是否为0/
    // 队列积压/relayout循环)。诊断专用op, 零副作用。
static bool rpcParticle_atlas_debug(const char* op, const json& args, json& out) {
    using namespace particles;
        if (!g_particleTextures) {
            out["error"] = "atlas_debug: no textures";
            return true;
        }
        auto d = g_particleTextures->atlasDebugSnapshot();
        out["layoutReady"] = d.layoutReady;
        out["relayoutPending"] = d.relayoutPending;
        out["atlasTexture"] = d.atlasTexture;
        out["pageW"] = d.pageW;
        out["pageH"] = d.pageH;
        out["pageN"] = d.pageN;
        out["pendingUploadStart"] = d.pendingUploadStart;
        out["pendingUploadEnd"] = d.pendingUploadEnd;
        out["completedQueued"] = d.completedQueued;
        out["workerPending"] = d.workerPending;
        out["genCount"] = d.genCount;
        out["uploadedCount"] = d.uploadedCount;
        out["ok"] = true;
        return true;
}

    // (#2517诊断) slot_px — 读槽CPU侧权威像素(atlas页缓冲), 前8像素RGBA
    // 十六进制快照。定位"槽内容黑"断点: CPU黑=入队数据/构造端, CPU正常
    // 屏黑=GPU上传链(UpdateSubresource/WARP)。
static bool rpcParticle_slot_px(const char* op, const json& args, json& out) {
    using namespace particles;
        if (!g_particleTextures) {
            out["error"] = "slot_px: no textures";
            return true;
        }
        int slot = args.value("slot", -1);
        int w = 0, h = 0, stride = 0;
        const uint8_t* p =
            g_particleTextures->getSlotPixels(slot, w, h, stride);
        if (!p) { out["error"] = "slot_px: no pixels"; return true; }
        char hex[9 * 8 + 1] = {};
        int n = std::min(8, w * h);
        for (int i = 0; i < n; i++) {
            snprintf(hex + i * 9, 10, "%02X%02X%02X%02X,",
                     p[(size_t)i * 4], p[(size_t)i * 4 + 1],
                     p[(size_t)i * 4 + 2], p[(size_t)i * 4 + 3]);
        }
        out["slot"] = slot;
        out["w"] = w;
        out["h"] = h;
        out["px"] = hex;
        out["ok"] = true;
        return true;
}

    // === #1815: 程序化模型 — Lua提交整type的每变体mesh(verts+indices) ===
static bool rpcParticle_set_mesh(const char* op, const json& args, json& out) {
    using namespace particles;
    auto& reg = ParticleRegistry::instance();
        // args: {type, variants: [{verts:[x,y,z,u,v,nx,ny,nz ×N], indices:[i0,i1,i2...]}, ...≤16]}
        int type = args.value("type", -1);
        if (type < 0 || type >= kMaxParticleTypes) {
            out["error"] = "set_mesh: invalid type";
            return true;
        }
        if (!g_particleMeshes || !g_particleSystem) {
            out["error"] = "set_mesh: mesh library not ready";
            return true;
        }
        // owner路由未激活时rpcOnOwnerAsync会直跑在rpc线程 — setMeshData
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
        // 上限=registry变体域容量(数据驱动; 内置16/动态register_type容量)
        if ((int)vars.size() > reg.variantCapacityOf(type)) {
            out["error"] = "set_mesh: too many variants (type capacity " +
                           std::to_string(reg.variantCapacityOf(type)) + ")";
            return true;
        }
        // 预解析+校验(rpc线程; 避免owner线程抛异常)
        struct MeshIn { std::vector<MeshVertex> verts;
                        std::vector<uint32_t> idx; };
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
                    m.idx.push_back((uint32_t)iv);
                }
            } else {
                // 无索引: 顶点直通
                m.idx.resize(nv);
                for (int i = 0; i < nv; i++) m.idx[i] = (uint32_t)i;
            }
            if (m.idx.empty() || m.idx.size() % 3 != 0) {
                out["error"] = "set_mesh: indices must be triangles";
                return true;
            }
            parsed.push_back(std::move(m));
        }
        // 写库 + 路由owner线程全量重传(mesh库与GL均owner管理)
        // (#2654) 媒体前台期延后: 顶点展开是主线程CPU重活, 空闲帧再付账
        particleRunOnOwnerWhenIdle([type, parsed = std::move(parsed)] {
            // 动态注册类型可超出内置mesh容量 → 扩容
            ParticleMesh* dst = g_particleMeshes->ensureMesh(type);
            if (!dst) {   // 静默失败=悬案 — 明确落日志
                dbgPrint("[pmesh] set_mesh type=%d FAIL: type out of mesh capacity\n",
                         type);
                return;
            }
            dst->vertices.clear();
            dst->indices.clear();
            dst->variantOffsets.clear();
            dst->skinIdx.clear();
            dst->skinW.clear();
            int vbase = 0;   // 顶点基: 变体局部索引→type内全局顶点索引
            int ibase = 0;   // 展开索引流基: variantOffsets单位(与内置mesh/渲染表同构)
            for (const auto& m : parsed) {
                dst->variantOffsets.push_back(ibase);
                // type内全局索引(setMeshData按 vertices[全局idx] 展开;
                // 局部索引会令变体v1+全部读到v0顶点=渲染碎片根因;
                // #2077修复: 索引基须按顶点数累加, 原误用idx数→变体1+
                // 索引越界=材质切换后整层消失根因)
                for (uint32_t i : m.idx) dst->indices.push_back((uint32_t)(vbase + i));
                for (const auto& mv : m.verts) dst->vertices.push_back(mv);
                ibase += (int)m.idx.size();
                vbase += (int)m.verts.size();
            }
            dst->variantOffsets.push_back(ibase);   // 末项=总展开数
            dst->textureIndex = particleTypeTexBase(type);
            if (logDebugEnabled()) {   // #2077诊断: set_mesh变体截断追踪
                std::string os;
                for (int vo : dst->variantOffsets)
                    os += std::to_string(vo) + ",";
                dbgPrint("[pmesh] commit type=%d vars=%d idx=%d verts=%d offs=%s\n",
                         type, (int)parsed.size(), (int)dst->indices.size(),
                         (int)dst->vertices.size(), os.c_str());
            }
            // mode5发射器路由全屏粒子第二系统(g_particleSystemFS),
            // 其mesh SSBO在init时拷贝内置数据 — set_mesh必须同步重传主+FS,
            // 否则FS系统的鱼读旧mesh+错配nv=渲染碎片。
            // (#2654) requestMeshLibraryUpload: 媒体前台期排队让路, 否则owner立即重传。
            requestMeshLibraryUpload();
            publishGpuSkin(type, nullptr, nullptr, false);
        });
        out["ok"] = true;
        out["variants"] = (int)parsed.size();
        return true;
}

    // === #2077: set_mesh_depth_mode — 类型级mesh渲染深度模式(通用API) ===
    // mode=0: 默认(合并pass画家算法透明混合); mode=1: 不透明粒子(alpha≥0.5)
    // 走真深度通道(深度测试+写入, 粒子间像素级硬遮挡), 半透明粒子(alpha<0.5)
    // 仍走透明混合 — 同类型材质透明度自动分流, 材质切换零同步。
    // 适用: 静态布局粒子排序键相等时bitonic乱序遮挡错乱(先例纸片t3)。
static bool rpcParticle_set_mesh_depth_mode(const char* op, const json& args, json& out) {
    using namespace particles;
    auto& reg = ParticleRegistry::instance();
        int type = args.value("type", -1);
        int mode = args.value("mode", 0);
        if (type < 0 || type >= kMaxParticleTypes) {
            out["error"] = "set_mesh_depth_mode: invalid type";
            return true;
        }
        if (mode < 0 || mode > 1) {
            out["error"] = "set_mesh_depth_mode: mode must be 0 or 1";
            return true;
        }
        if (!reg.setMeshDepthMode(type, mode)) {
            out["error"] = "set_mesh_depth_mode: dynamic type not registered";
            return true;
        }
        out["ok"] = true;
        out["type"] = type;
        out["mode"] = mode;
        return true;
}

    // === #1873(风主#8759): fbx.model_to_particle — 单/多模型直通粒子系统 ===
    // "列举fbx内的所有模型,获取单个模型,必须可以直接用于粒子系统模型;
    //  贴图应该由接口自动处理" — 按 fbx.model_list 的 model 序号直通:
    //   mesh: 各模型的全部部件按变体号一次 build+commit(原生体型, 无morph
    //         补偿; uvRaw恒true=fbx原始UV唯一事实源)
    //   贴图: 显式keys幕色 + dilate + 直传各变体 atlas 槽(原生分辨率)
    // 参数(单模型形态):
    //   {path, model=序号|texture=贴图名, type, variant,
    //    fitLength=0.432, yawQuarters=0, anim=true, max_tris=0}
    // 批量形态(items数组 — 一次mesh commit, 免逐变体SSBO重传):
    //   {path, type, items=[{model=,variant=}...], 其余同上}
    // tex_dirs(可选): 贴图外部搜索目录(与fbx.mesh_groups同参) — miss路径
    //   自动解析scene时使用, 且其内同名贴图文件身份入缓存指纹。
    // === #8774(风主): 引擎侧磁盘缓存(动态槽17-63持久化) ===
    // 逐模型指纹 = fbx文件身份+模型定位+全部构建参数 → 命中跳过scene解析+
    // buildFbxVariants(缓存条目含动画阈值/部件分段, 响应重建零损失);
    // 逐贴图指纹 = fbx身份+贴图名+tex_dirs文件身份+keys/dilate → 命中免解析
    // 直传处理管线。全命中时本op零fbx解析(启动提速~2s)。fsScale非空(逐变体
    // morph)禁用缓存。贴图幂等: 同指纹同槽已上传即跳过(等价旧lua侧slot_info门)。
static bool rpcParticle_model_to_particle(const char* op, const json& args, json& out) {
    using namespace particles;
    auto& reg = ParticleRegistry::instance();
        std::string path = args.value("path", "");
        int type = args.value("type", -1);
        if (type < 0 || type >= kMaxParticleTypes) {
            out["error"] = "model_to_particle: invalid type";
            return true;
        }
        if (!g_particleMeshes || !g_particleSystem) {
            out["error"] = "model_to_particle: mesh library not ready";
            return true;
        }
        if (!g_particleTextures) {
            out["error"] = "model_to_particle: texture manager not ready";
            return true;
        }
        // owner路由未激活时commitFbxVariants的GL调用离开owner上下文=SEH
        // (set_mesh同源防御), lua侧0.6s重试自愈
        if (!particles::particleRouteActive()) {
            out["error"] = "model_to_particle: owner route not active yet (retry)";
            return true;
        }
        std::vector<std::string> texDirs;
        if (args.contains("tex_dirs") && args["tex_dirs"].is_array())
            for (const auto& d : args["tex_dirs"])
                if (d.is_string()) texDirs.push_back(d.get<std::string>());

        // #3068: 鱼族管线分流 — behaviorOf(type)==6(鱼渲染pass守卫,
        // register_type{behavior=6}动态鱼类型)走mesh变体+atlas槽管线。
        // 鱼族渲染pass(vs_fish_a/b/c+fs_fish)与@LUA_INJECT注入体系
        // (fs_fish_skin/vs_type_deform/cs_*)消费meshInfo[ti]变体域+
        // atlas fvidx槽域采样, 出生门就绪信号=slot_info uploaded;
        // scene实例pass(vs/fs_scene_mesh无注入宿主)不承载该体系 —
        // #2772把m2p统一改走SceneGpu原生链后atlas槽永不上传(#2654
        // 按需门无人请求)→鱼族扩展出生门死锁(变体域永0→面板按钮永远
        // "安装中"不可用, 安装版实测)。鱼域恢复#2772前的mesh+atlas路径
        // (导入向导beh18等其余行为域维持scene统一管线)。
        if (reg.behaviorOf(type) == (int)ParticleType::Fish) {
            // merge(多模型合并单变体)仅导入向导(beh18)使用 — 鱼域拒绝
            if (args.value("merge", false)) {
                out["error"] =
                    "model_to_particle: merge unsupported for fish domain";
                return true;
            }
            // 1) 解析items(单模型形态归一为1项)
            struct FItem { int model; int variant; };
            std::vector<FItem> items;
            if (args.contains("items") && args["items"].is_array()) {
                for (const auto& it : args["items"])
                    items.push_back({it.value("model", -1),
                                     it.value("variant", 0)});
            } else {
                items.push_back({args.value("model", -1),
                                 args.value("variant", 0)});
            }
            if (items.empty()) {
                out["error"] = "model_to_particle: no items";
                return true;
            }
            if ((int)items.size() > reg.variantCapacityOf(type)) {
                out["error"] = "model_to_particle: too many items (capacity " +
                               std::to_string(reg.variantCapacityOf(type)) +
                               ")";
                return true;
            }
            // 2) 构建参数(字段与set_mesh_fbx同源; m2p钦定覆写: uvRaw恒true/
            //    uvTile忽略/fitLength默认0.432/anim默认true)
            FbxMeshBuildParams bp;
            bp.yawQuarters = args.value("yawQuarters", 0);
            bp.fitLength = args.contains("fitLength")
                               ? args["fitLength"].get<float>() : 0.432f;
            bp.uvBodyU = args.value("uvBodyU", 0.0f);
            bp.uvWrap = args.value("uvWrap", false);
            bp.uvRaw = true;
            bp.flipY = args.value("flipY", false);
            bp.maxTris = args.value("max_tris", 0);
            bp.wantAnim =
                args.contains("anim") ? args["anim"].get<bool>() : true;
            bp.skeletal = args.value("skeletal", false);
            FbxSkinBuild skin;
            if (args.contains("fsScale") && args["fsScale"].is_array()) {
                for (const auto& fs : args["fsScale"]) {
                    if (!fs.is_array() || fs.size() < 3) continue;
                    bp.fsScale.push_back({fs[0].get<float>(),
                                          fs[1].get<float>(),
                                          fs[2].get<float>()});
                }
            }
            // 3) 贴图处理参数(与set_texture_fbx同源): keys/dilate+规范签名
            fbx::FbxChromaKey keys[8];
            int nk = 0;
            if (args.contains("keys") && args["keys"].is_array()) {
                for (const auto& k : args["keys"]) {
                    if (nk >= 8) break;
                    if (!k.contains("rgb") || !k["rgb"].is_array() ||
                        k["rgb"].size() < 3)
                        continue;
                    for (int c = 0; c < 3; ++c)
                        keys[nk].rgb[c] = k["rgb"][c].get<float>();
                    keys[nk].tol = k.value("tol", 0.22f);
                    keys[nk].soft = k.value("soft", 0.10f);
                    ++nk;
                }
            }
            std::string keysSig;
            for (int i = 0; i < nk; ++i) {
                char kb[128];
                snprintf(kb, sizeof kb, "k%.4f,%.4f,%.4f,%.4f,%.4f;",
                         keys[i].rgb[0], keys[i].rgb[1], keys[i].rgb[2],
                         keys[i].tol, keys[i].soft);
                keysSig += kb;
            }
            float dilate = args.value("dilate", 2.0f);
            // #1939: tex_dirs贴图清单digest — mesh缓存条目bake解析贴图名,
            // 贴图改名/换格式(png→jpg)时指纹随之变化正确失效
            const uint64_t texDirDigest = m2pTexDirsDigest(texDirs);
            // 4) 磁盘缓存指纹(fbx文件身份; fsScale非空=逐变体morph, 禁用)
            uint64_t fSize = 0;
            int64_t fMtime = 0;
            bool cacheOn = bp.fsScale.empty() && !bp.skeletal &&
                           m2pFileIdentity(path, fSize, fMtime);
            int base = particleTypeTexBase(type);
            // 5) 逐模型mesh缓存探测(同参模型共享一次读盘; 条目=单模型单变体)
            struct Served {
                int variant = 0;
                int model = -1;
                int matIdx = -1;   // >=0 = 无贴图材质组(纯色, 贴图步骤生成1x1)
                std::string texOverride;
                std::string texName;
                bool meshHit = false;
                FbxMeshVarResult res;
            };
            std::vector<Served> served(items.size());
            struct MeshCacheEntry {
                bool loaded = false, hit = false;
                std::string texName;
                std::vector<FbxMeshVarResult> vars;
            };
            std::map<std::string, MeshCacheEntry> meshCache;
            for (size_t i = 0; i < served.size(); ++i) {
                Served& s = served[i];
                const FItem& it = items[i];
                s.variant = it.variant;
                s.model = it.model;
                s.texOverride = args.value("texture", "");
                if (s.variant < 0 ||
                    s.variant >= reg.variantCapacityOf(type)) {
                    out["error"] = "model_to_particle: variant out of range";
                    return true;
                }
                if (!cacheOn) continue;
                std::string fp = m2pMeshFp(path, fSize, fMtime,
                                           s.model, s.texOverride, bp, -1,
                                           false, texDirDigest);
                MeshCacheEntry& e = meshCache[fp];
                if (!e.loaded) {
                    e.loaded = true;
                    e.hit = m2pLoadMesh(fp, e.vars, e.texName);
                }
                if (e.hit && !e.vars.empty()) {
                    s.meshHit = true;
                    s.res = e.vars.front();
                    s.res.variant = s.variant;
                    s.texName =
                        s.texOverride.empty() ? e.texName : s.texOverride;
                }
            }
            // 6) scene按需加载(全命中零解析; miss=mesh缓存未命中)
            std::shared_ptr<fbx::FbxSceneData> scene;
            auto ensureScene = [&]() -> bool {
                if (scene) return true;
                scene = fccrpc::fbxSceneCacheGet(path);
                if (!scene) {
                    std::string err;
                    scene = fccrpc::fbxSceneCacheLoad(
                        path, err, texDirs.empty() ? nullptr : &texDirs);
                    if (!scene) {
                        out["error"] =
                            "model_to_particle: " +
                            (err.empty() ? "scene load failed" : err);
                        return false;
                    }
                }
                return true;
            };
            for (const auto& s : served)
                if (!s.meshHit) {
                    if (!ensureScene()) return true;
                    break;
                }
            // 7) miss项: groups解析texName + buildFbxVariants + 写mesh缓存
            struct Grp { std::string key; int meshIdx; int matIdx; };
            std::vector<Grp> groups;
            bool groupsBuilt = false;
            auto collectGroups = [&]() -> const std::vector<Grp>& {
                if (groupsBuilt) return groups;
                groupsBuilt = true;
                if (!ensureScene()) return groups;
                // 模型枚举: 按材质贴图名分组(与fbx.model_list同构) —
                // 贴图组在前(序号语义向后兼容, 鱼群lua的model序号不变);
                // 无贴图材质(纯baseColorFactor纯色)按材质聚合追加在后
                // (合成键kSolidKeyPrefix)
                for (size_t mi = 0; mi < scene->meshes.size(); ++mi) {
                    const auto& m = scene->meshes[mi];
                    if (m.material < 0 ||
                        m.material >= (int)scene->materials.size())
                        continue;
                    int ti = scene->materials[m.material].texture;
                    if (ti < 0 || ti >= (int)scene->textures.size() ||
                        scene->textures[ti].name.empty())
                        continue;
                    const std::string& tn = scene->textures[ti].name;
                    if (groups.empty() || groups.back().key != tn)
                        groups.push_back({tn, (int)mi, -2});
                }
                std::map<int, size_t> solidMap;
                for (size_t mi = 0; mi < scene->meshes.size(); ++mi) {
                    const auto& m = scene->meshes[mi];
                    if (m.material < 0 ||
                        m.material >= (int)scene->materials.size())
                        continue;
                    int ti = scene->materials[m.material].texture;
                    if (ti >= 0 && ti < (int)scene->textures.size() &&
                        !scene->textures[ti].name.empty())
                        continue;
                    if (m.vertexCount < 3) continue;
                    if (solidMap.count(m.material)) continue;
                    char kb[32];
                    snprintf(kb, sizeof kb, "%s%d", kSolidKeyPrefix,
                             m.material);
                    groups.push_back({kb, (int)mi, m.material});
                    solidMap.emplace(m.material, groups.size() - 1);
                }
                return groups;
            };
            if (scene) {
                std::vector<FbxMeshVarSpec> specs;
                std::vector<size_t> specItem;
                collectGroups();
                for (size_t i = 0; i < served.size(); ++i) {
                    Served& s = served[i];
                    if (s.meshHit) continue;
                    if (s.texOverride.empty()) {
                        if (s.model < 0 || s.model >= (int)groups.size()) {
                            out["error"] =
                                "model_to_particle: bad model idx " +
                                std::to_string(s.model) + " (0.." +
                                std::to_string((int)groups.size() - 1) + ")";
                            return true;
                        }
                        s.texName = groups[s.model].key;
                        s.matIdx = groups[s.model].matIdx;  // -2=贴图组; >=0纯色
                    } else {
                        s.texName = s.texOverride;
                    }
                    FbxMeshVarSpec sp;
                    sp.variant = s.variant;
                    sp.meshIdx = -1;
                    sp.texture = (s.matIdx >= 0) ? "" : s.texName;
                    sp.matIdx = s.matIdx;  // >=0按材质聚合; kAnyMat按贴图名
                    specs.push_back(std::move(sp));
                    specItem.push_back(i);
                }
                if (!specs.empty()) {
                    std::vector<FbxMeshVarResult> builds;
                    if (!buildFbxVariants(*scene, bp, specs, builds,
                                          bp.skeletal ? &skin : nullptr)) {
                        out["error"] =
                            "model_to_particle: mesh build failed (bad "
                            "variant/parts/size)";
                        return true;
                    }
                    for (size_t k = 0;
                         k < builds.size() && k < specItem.size(); ++k) {
                        Served& s = served[specItem[k]];
                        s.res = builds[k];
                        s.res.variant = s.variant;
                        s.meshHit = true;
                        if (cacheOn) {
                            std::vector<FbxMeshVarResult> one{s.res};
                            m2pSaveMesh(
                                m2pMeshFp(path, fSize, fMtime,
                                          s.texOverride.empty() ? s.model
                                                                : -1,
                                          s.texOverride, bp, -1, false,
                                          texDirDigest),
                                one, s.texName);
                        }
                    }
                }
            }
            // 8) 贴图: 缓存/scene取原始mip0 → keys/dilate处理 → 统一上传
            //    (与set_texture_fbx逐像素同源; 已传同指纹同槽=幂等跳过)
            std::map<std::string, M2pTexData> texCacheByName;
            static std::set<std::string> s_m2pUploaded;  // 进程级: fp|slot已传
            json texOuts = json::array();
            bool texOk = true;
            bool relayoutPending = false;
            // #1939: 每项硬错误首例(顶层error) — 只进textures[]数组时顶层
            // error为空, 扩展侧判'wait'无限重试(陈旧缓存鱼不显示的死等
            // 现象); relayout挂起不算硬错误(合法等待路径)。
            std::string hardErr;
            for (size_t i = 0; i < served.size(); ++i) {
                Served& s = served[i];
                // 缓存命中项未经groups解析 → 从合成键还原纯色材质索引
                if (s.matIdx < 0) {
                    const std::string pre(kSolidKeyPrefix);
                    if (s.texName.size() > pre.size() &&
                        s.texName.compare(0, pre.size(), pre) == 0)
                        s.matIdx = atoi(s.texName.c_str() + pre.size());
                }
                json o3 = json::object();
                o3["variant"] = s.variant;
                if (s.texName.empty()) {
                    o3["error"] = "model_to_particle: texture unresolved";
                    if (hardErr.empty())
                        hardErr = "model_to_particle: texture unresolved";
                    texOk = false;
                    texOuts.push_back(std::move(o3));
                    continue;
                }
                auto it = texCacheByName.find(s.texName);
                if (it == texCacheByName.end()) {
                    M2pTexData td;
                    bool hit = false;
                    if (cacheOn)
                        hit = m2pLoadTex(
                            m2pTexFp(path, fSize, fMtime, s.texName, texDirs,
                                     keysSig, dilate),
                            td);
                    if (!hit) {
                        if (!ensureScene()) return true;
                        const fbx::FbxMaterial* fm =
                            (s.matIdx >= 0 &&
                             s.matIdx < (int)scene->materials.size())
                                ? &scene->materials[s.matIdx]
                                : nullptr;
                        if (fm) {
                            // 纯色材质组 → 1x1 baseColor(fbx_player同源量化)
                            auto q8 = [](float v) {
                                float c = v < 0.f ? 0.f : (v > 1.f ? 1.f : v);
                                return (uint32_t)(c * 255.f + 0.5f);
                            };
                            td.name = s.texName;
                            td.w = td.h = 1;
                            td.rgba.push_back(
                                q8(fm->baseColor[0]) |
                                (q8(fm->baseColor[1]) << 8) |
                                (q8(fm->baseColor[2]) << 16) |
                                (q8(fm->baseColor[3]) << 24));
                        } else {
                            // 主干回退解析(#1939): m2p缓存bake的贴图名扩展
                            // 名可能与现目录实际文件不同(png→jpg改名),
                            // 主干一致即同一贴图
                            const fbx::FbxTexture* tex =
                                resolveSceneTexture(*scene, s.texName);
                            if (!tex || tex->w <= 0 || tex->h <= 0 ||
                                tex->rgba.empty()) {
                                o3["error"] =
                                    "model_to_particle: texture not found: " +
                                    s.texName;
                                if (hardErr.empty())
                                    hardErr =
                                        "model_to_particle: texture not "
                                        "found: " +
                                        s.texName;
                                texOk = false;
                                texCacheByName[s.texName] = M2pTexData{};
                                texOuts.push_back(std::move(o3));
                                continue;
                            }
                            td.name = tex->name;
                            td.w = tex->w;
                            td.h = tex->h;
                            td.rgba.assign(tex->rgba.begin(),
                                           tex->rgba.begin() +
                                               (size_t)tex->w *
                                                   (size_t)tex->h);
                        }
                        if (cacheOn)
                            m2pSaveTex(
                                m2pTexFp(path, fSize, fMtime, s.texName,
                                         texDirs, keysSig, dilate),
                                td);
                    }
                    it = texCacheByName.emplace(s.texName, std::move(td))
                             .first;
                }
                const M2pTexData& td = it->second;
                int slot = variantAtlasSlot(base, s.variant);
                std::string texFp = m2pTexFp(path, fSize, fMtime, s.texName,
                                             texDirs, keysSig, dilate);
                std::string upKey = texFp + "|" + std::to_string(slot);
                if (td.w <= 0 || td.rgba.empty()) {
                    o3["error"] = "model_to_particle: empty texture: " +
                                  s.texName;
                    if (hardErr.empty())
                        hardErr =
                            "model_to_particle: empty texture: " + s.texName;
                    texOk = false;
                } else if (s_m2pUploaded.count(upKey) &&
                           g_particleTextures->slotUploaded(slot)) {
                    // 幂等跳过 = 双条件: 本进程已传该指纹 且 槽当前确实已
                    // 上传 — 仅前者会被atlas relayout清uploaded后永久跳过
                    // (实测死锁: skipped=true而uploaded=false, 重试永不重传)
                    o3["ok"] = true;
                    o3["skipped"] = true;
                } else {
                    // 槽尺寸重声明(#8719素材原生分辨率, set_texture_fbx同源)
                    int sw = 0, sh = 0;
                    g_particleTextures->getSlotDim(slot, sw, sh);
                    if (sw > 0 && sh > 0 && (td.w != sw || td.h != sh)) {
                        // #2572R2: name键声明(动态类型) — segOffset=段内变体号
                        g_particleTextures->declareDynSlotDims(
                            reg.typeName(type), s.variant, 1, td.w, td.h);
                        if (g_particleTextures->isRelayoutPending()) {
                            relayoutPending = true;
                            o3["ok"] = false;
                            o3["relayout"] = true;
                            o3["srcW"] = td.w;
                            o3["srcH"] = td.h;
                            texOk = false;
                            texOuts.push_back(std::move(o3));
                            continue;
                        }
                    }
                    // 处理: keys(显式声明才执行)+dilate(仅keys产生alpha后有效)
                    std::vector<uint32_t> px = td.rgba;
                    if (nk > 0)
                        fbx::chromaKeyPixels(px, td.w, td.h, keys, nk);
                    if (dilate > 0.5f)
                        fbx::dilateTransparentPixels(
                            px, td.w, td.h, (int)std::ceil(dilate));
                    bool ok = g_particleTextures->setSlotFromRGBA(
                        slot, (const uint8_t*)px.data(), td.w, td.h);
                    o3["ok"] = ok;
                    o3["slot"] = slot;
                    o3["srcW"] = td.w;
                    o3["srcH"] = td.h;
                    if (!ok) {
                        o3["error"] =
                            "model_to_particle: setSlotFromRGBA failed";
                        if (hardErr.empty())
                            hardErr =
                                "model_to_particle: setSlotFromRGBA failed";
                        texOk = false;
                    } else {
                        s_m2pUploaded.insert(upKey);
                        pushAtlasUVsToSystems();
                    }
                }
                texOuts.push_back(std::move(o3));
            }
            // 9) mesh提交(owner路由: 写库+重传主/FS系统) — 与set_mesh_fbx
            //    路径同构(贴图relayout挂起时mesh仍已提交, lua补传贴图即收敛)
            {
                std::vector<FbxMeshVarResult> results;
                results.reserve(served.size());
                for (auto& s : served) results.push_back(s.res);
                // (#2654) 媒体前台期延后: 库写入(顶点拷贝)+骨骼GPU上传是重活
                particleRunOnOwnerWhenIdle([type, results, skin] {
                    commitFbxVariants(type, results);
                    if (skin.valid)
                        publishGpuSkin(type, &skin.asset, skin.root, true);
                    else
                        publishGpuSkin(type, nullptr, nullptr, false);
                });
            }
            out["mesh"] = {{"ok", true}};
            json vj = json::array();
            for (const auto& s : served) {
                json e;
                e["variant"] = s.res.variant;
                e["nverts"] = s.res.verts.size();
                e["uvRaw"] = s.res.uvRaw;
                if (bp.wantAnim)
                    e["anim"] = {{"tailZ", s.res.tailZ},
                                 {"pectZ0", s.res.pectZ0},
                                 {"pectZ1", s.res.pectZ1},
                                 {"pectX", s.res.pectX},
                                 {"bodyHalfW", s.res.bodyHalfW}};
                json pj = json::array();
                for (const auto& ps : s.res.parts)
                    pj.push_back({{"name", ps.name},
                                  {"start", ps.start},
                                  {"count", ps.count},
                                  {"bb", {ps.bmin[0], ps.bmin[1], ps.bmin[2],
                                          ps.bmax[0], ps.bmax[1], ps.bmax[2]}},
                                  {"uv", {ps.uvmin[0], ps.uvmin[1],
                                          ps.uvmax[0], ps.uvmax[1]}}});
                e["parts"] = std::move(pj);
                vj.push_back(std::move(e));
            }
            out["mesh"]["variants"] = std::move(vj);
            out["textures"] = std::move(texOuts);
            if (relayoutPending) out["relayout"] = true;
            {
                int mh = 0, tm = 0;
                for (const auto& s : served)
                    if (s.meshHit) ++mh;
                for (const auto& t : texCacheByName)
                    if (!t.second.rgba.empty()) ++tm;
                out["cache"] = {{"enabled", cacheOn},
                                {"meshServed", mh},
                                {"texLoaded", tm}};
            }
            if (!hardErr.empty()) out["error"] = hardErr;  // #1939硬错误顶层化
            out["ok"] = texOk;
            return true;
        }

        // 1) 解析items(单模型形态归一为1项)
        // A4(#2859): tex=模型组键(贴图名/@solidN) — 序号漂移(分组算法/
        // FBX内容变化)时的稳定回退; meshesOfGroup按key扫全部mesh, 键匹配
        // 与索引语义等价, 故 tex 命中优先、序号兜底、旧档(无tex)纯序号。
        struct Item { int model; int variant; std::string tex; };
        std::vector<Item> items;
        if (args.contains("items") && args["items"].is_array()) {
            for (const auto& it : args["items"])
                items.push_back({it.value("model", -1),
                                 it.value("variant", 0),
                                 it.value("tex", "")});
        } else {
            items.push_back({args.value("model", -1),
                             args.value("variant", 0),
                             args.value("tex", "")});
        }
        if (items.empty()) {
            out["error"] = "model_to_particle: no items";
            return true;
        }
        // #2766: merge=true时items=多模型清单(聚合为单变体单mesh), 容量
        // 守卫按变体数(=1)而非items数 — 按items数判会拒绝一切多模型合并
        // 导入(此前register_variant链先失败, 此守卫从未被触发=潜伏缺陷)。
        // skeletal=true(merge被禁用)时下方逐served变体域守卫仍兜底。
        const bool wantMerge = args.value("merge", false);
        if (!wantMerge &&
            (int)items.size() > reg.variantCapacityOf(type)) {
            out["error"] = "model_to_particle: too many items (capacity " +
                           std::to_string(reg.variantCapacityOf(type)) + ")";
            return true;
        }

        // 2) 构建参数(字段与set_mesh_fbx同源; m2p钦定覆写: uvRaw恒true/
        //    uvTile忽略/fitLength默认0.432/anim默认true — 旧args2转发语义)
        FbxMeshBuildParams bp;
        bp.yawQuarters = args.value("yawQuarters", 0);
        bp.fitLength = args.contains("fitLength")
                           ? args["fitLength"].get<float>() : 0.432f;
        bp.uvBodyU = args.value("uvBodyU", 0.0f);
        bp.uvWrap = args.value("uvWrap", false);
        bp.uvRaw = true;
        bp.flipY = args.value("flipY", false);
        bp.maxTris = args.value("max_tris", 0);
        bp.wantAnim = args.contains("anim") ? args["anim"].get<bool>() : true;
        bp.skeletal = args.value("skeletal", false);
        if (args.contains("fsScale") && args["fsScale"].is_array()) {
            for (const auto& fs : args["fsScale"]) {
                if (!fs.is_array() || fs.size() < 3) continue;
                bp.fsScale.push_back({fs[0].get<float>(),
                                      fs[1].get<float>(),
                                      fs[2].get<float>()});
            }
        }

        // #2432(风主令): 合并导入 — items多模型聚合为单变体
        // (skeletal禁用=骨骼矩阵跨骨架无法合并, 向导UI已联动禁动画)。
        const bool merge = args.value("merge", false) && items.size() > 1 &&
                           !bp.skeletal;

        // 4) #2772 统一管线: scene全量 → SceneGpu资产(gpu_scene查看器渲染
        //    管线数据同构: 原生顶点流+材质表+贴图mip链)。完全脱离mesh变体
        //    SSBO/atlas槽/m2p磁盘缓存链(scene由fbxSceneCache按path复用=
        //    同path重复导入零解析)。skeletal资产+根矩阵与旧buildFbxVariants
        //    同源(buildGpuSkinAsset+skinRootFromBounds)。
        std::shared_ptr<fbx::FbxSceneData> scene;
        auto ensureScene = [&]() -> bool {
            if (scene) return true;
            scene = fccrpc::fbxSceneCacheGet(path);
            if (!scene) {
                std::string err;
                scene = fccrpc::fbxSceneCacheLoad(
                    path, err, texDirs.empty() ? nullptr : &texDirs);
                if (!scene) {
                    out["error"] = "model_to_particle: " +
                                   (err.empty() ? "scene load failed" : err);
                    return false;
                }
            }
            return true;
        };
        if (!ensureScene()) return true;

        // 5) 变体mesh清单: 组键(贴图名/纯色材质)聚合各mesh — 与查看器
        //    fbx.model_list同构语义(每模型=一材质组; 组内全部mesh并集)
        struct Grp { std::string key; int matIdx; };
        auto collectGroupsScene = [&]() -> std::vector<Grp> {
            std::vector<Grp> g;
            for (size_t mi = 0; mi < scene->meshes.size(); ++mi) {
                const auto& m = scene->meshes[mi];
                if (m.material < 0 ||
                    m.material >= (int)scene->materials.size()) continue;
                int ti = scene->materials[m.material].texture;
                if (ti < 0 || ti >= (int)scene->textures.size() ||
                    scene->textures[ti].name.empty()) continue;
                const std::string& tn = scene->textures[ti].name;
                if (g.empty() || g.back().key != tn) g.push_back({tn, -2});
            }
            std::map<int, size_t> solidMap;
            for (size_t mi = 0; mi < scene->meshes.size(); ++mi) {
                const auto& m = scene->meshes[mi];
                if (m.material < 0 ||
                    m.material >= (int)scene->materials.size()) continue;
                int ti = scene->materials[m.material].texture;
                if (ti >= 0 && ti < (int)scene->textures.size() &&
                    !scene->textures[ti].name.empty()) continue;
                if (m.vertexCount < 3) continue;
                if (solidMap.count(m.material)) continue;
                char kb[32];
                snprintf(kb, sizeof kb, "%s%d", kSolidKeyPrefix, m.material);
                g.push_back({kb, m.material});
                solidMap.emplace(m.material, g.size() - 1);
            }
            return g;
        };
        auto meshesOfGroup = [&](const Grp& g, std::vector<int>& outM) {
            for (size_t mi = 0; mi < scene->meshes.size(); ++mi) {
                const auto& m = scene->meshes[mi];
                if ((int)m.vertexCount < 3) continue;
                if (m.material < 0 ||
                    m.material >= (int)scene->materials.size()) continue;
                if (g.matIdx >= 0) {   // 纯色材质组
                    if (m.material == g.matIdx) outM.push_back((int)mi);
                } else {               // 贴图组(材质贴图名匹配)
                    int ti = scene->materials[m.material].texture;
                    if (ti >= 0 && ti < (int)scene->textures.size() &&
                        scene->textures[ti].name == g.key)
                        outM.push_back((int)mi);
                }
            }
        };
        // 普通模式: 变体号=items声明(每model一变体); merge: 单变体并集
        int nVar = 0;
        for (const auto& it : items)
            nVar = std::max(nVar, it.variant + 1);
        if (merge) nVar = 1;
        std::vector<std::vector<int>> variantMeshes((size_t)std::max(nVar, 1));
        {
            const std::vector<Grp> grps = collectGroupsScene();
            // A4(#2859): tex键优先(命中=与索引同语义但抗漂移), 序号兜底
            auto appendGroup = [&](const Item& it) {
                int gi = -1;
                if (!it.tex.empty()) {
                    for (size_t k = 0; k < grps.size(); ++k)
                        if (grps[k].key == it.tex) { gi = (int)k; break; }
                }
                if (gi < 0 && it.model >= 0 && it.model < (int)grps.size())
                    gi = it.model;   // 旧档(无tex)或键失配: 序号兜底
                if (gi < 0) return;
                const int v = merge ? 0 : it.variant;   // merge: 防御钳制单变体
                meshesOfGroup(grps[(size_t)gi], variantMeshes[(size_t)v]);
            };
            for (const auto& it : items) appendGroup(it);
        }
        bool anyMesh = false;
        for (const auto& vm : variantMeshes)
            if (!vm.empty()) { anyMesh = true; break; }
        if (!anyMesh) {
            out["error"] = "model_to_particle: no meshes (bad model idx?)";
            return true;
        }

        // 6) skeletal资产(蒙皮): 与旧buildFbxVariants同源构建
        FbxSkinBuild skin;
        if (bp.skeletal) {
            if (!buildGpuSkinAsset(*scene, skin.asset)) {
                out["error"] = "model_to_particle: skin build failed";
                return true;
            }
            float bxn = scene->boundsMin.x, byn = scene->boundsMin.y,
                  bzn = scene->boundsMin.z;
            float bxx = scene->boundsMax.x, byx = scene->boundsMax.y,
                  bzx = scene->boundsMax.z;
            bool bok = (bxx > bxn + 1e-5f) || (byx > byn + 1e-5f) ||
                       (bzx > bzn + 1e-5f);
            float span = bok ? std::max(bxx - bxn, 1e-6f) : 1.f;
            float sc = bp.fitLength > 0 ? bp.fitLength / span : 1.f;
            skinRootFromBounds(bok ? 0.5f * (bxn + bxx) : 0.f,
                               bok ? 0.5f * (byn + byx) : 0.f,
                               bok ? 0.5f * (bzn + bzx) : 0.f, sc,
                               bp.yawQuarters, bp.flipY, skin.root);
            skin.valid = true;
        }

        // 7) 统一管线资产构建(纯CPU; RPC线程) + owner提交(GL/GPU操作)
        auto data = sceneModelBuildData(*scene, variantMeshes, bp.fitLength,
                                        bp.skeletal, bp.yawQuarters, false);
        if (!data) {
            out["error"] = "model_to_particle: scene model build failed";
            return true;
        }
        particleRunOnOwnerWhenIdle([type, data, skin] {
            if (sceneModelCommit(type, data))
                ParticleRegistry::instance().setSceneModel(type, true);
            if (skin.valid)
                publishGpuSkin(type, &skin.asset, skin.root, true);
            else
                publishGpuSkin(type, nullptr, nullptr, false);
        });
        out["mesh"] = {{"ok", true}, {"pipeline", "scene"}};
        json vj = json::array();
        for (size_t vi = 0; vi < variantMeshes.size(); ++vi)
            vj.push_back({{"variant", (int)vi},
                          {"meshes", (int)variantMeshes[vi].size()}});
        out["mesh"]["variants"] = std::move(vj);
        out["textures"] = json::array();   // 统一管线: 贴图入SceneGpu原生链
        out["ok"] = true;
        return true;
}

    // === #1873(风主): fbx 几何直写 mesh 库 — 薄封装(json↔库层API) ===
    // 几何归一化/UV编码/部件聚合全部在 ParticleMeshLibrary 层
    // (buildFbxVariants/commitFbxVariants, particle_mesh.h), 此处仅参数转换。
static bool rpcParticle_set_mesh_fbx(const char* op, const json& args, json& out) {
    using namespace particles;
    auto& reg = ParticleRegistry::instance();
        int type = args.value("type", -1);
        if (type < 0 || type >= kMaxParticleTypes) {
            out["error"] = "set_mesh_fbx: invalid type";
            return true;
        }
        if (!g_particleMeshes || !g_particleSystem) {
            out["error"] = "set_mesh_fbx: mesh library not ready";
            return true;
        }
        if (!particles::particleRouteActive()) {
            out["error"] = "set_mesh_fbx: owner route not active yet (retry)";
            return true;
        }
        std::string path = args.value("path", "");
        auto scene = fccrpc::fbxSceneCacheGet(path);
        if (!scene) {
            out["error"] =
                "set_mesh_fbx: no cached scene (fbx.mesh_groups first)";
            return true;
        }
        FbxMeshBuildParams bp;
        bp.yawQuarters = args.value("yawQuarters", 0);
        bp.fitLength = args.value("fitLength", 0.0f);
        bp.uvBodyU = args.value("uvBodyU", 0.0f);
        bp.uvWrap = args.value("uvWrap", false);
        // 显式uvTile声明(#8752): 瓦片域UV按声明瓦片尺寸[瓦片w,h]px解码
        // fract(uv×tile/tex) — "v=0=图顶"瓦片约定素材(内置鱼群皮肤图)用。
        // 缺省{0,0}=off。uvRaw=true时全部忽略(UV原样)。
        if (args.contains("uvTile") && args["uvTile"].is_array() &&
            args["uvTile"].size() >= 2 && args["uvTile"][0].is_number() &&
            args["uvTile"][1].is_number()) {
            bp.uvTile[0] = args["uvTile"][0].get<float>();
            bp.uvTile[1] = args["uvTile"][1].get<float>();
        }
        // uvRaw=UV完全原样(fbx原始tile域值如v∈[1,1.5]) — 内置粒子类型的UV是
        // "分区编码"(tag=floor(u)), fbx素材UV语义无关。uvRaw=true时本体不做
        // 任何UV改写, 渲染端按上传语义适配(gpuscene链/FS注入钩子)。
        bp.uvRaw = args.value("uvRaw", false);
        // #1873(#8767): flipY背腹翻转 — 来源几何背部与引擎+Y约定相反时声明
        // (翻转后camPitch俯仰视图/顶光受光语义正确化)
        bp.flipY = args.value("flipY", false);
        bp.maxTris = args.value("max_tris", 0);
        bp.wantAnim = args.value("anim", false);
        bp.skeletal = args.value("skeletal", false);
        FbxSkinBuild skin;
        // 每fsv体型morph预补偿表 [[x,y,z]×10] (可选; VS端mpos*=fs3还原)
        if (args.contains("fsScale") && args["fsScale"].is_array()) {
            for (const auto& fs : args["fsScale"]) {
                if (!fs.is_array() || fs.size() < 3) continue;
                bp.fsScale.push_back({fs[0].get<float>(),
                                      fs[1].get<float>(),
                                      fs[2].get<float>()});
            }
        }
        if (!args.contains("variants") || !args["variants"].is_array() ||
            args["variants"].empty() ||
            (int)args["variants"].size() > reg.variantCapacityOf(type)) {
            out["error"] = "set_mesh_fbx: variants must be 1.." +
                           std::to_string(reg.variantCapacityOf(type)) +
                           " array";
            return true;
        }
        std::vector<FbxMeshVarSpec> specs;
        for (const auto& v : args["variants"]) {
            FbxMeshVarSpec s;
            s.variant = v.value("variant", -1);
            s.placeholder = v.value("placeholder", false);
            s.meshIdx = v.value("mesh", -1);
            if (v.contains("texture") && v["texture"].is_string())
                s.texture = v["texture"].get<std::string>();
            specs.push_back(std::move(s));
        }
        std::vector<FbxMeshVarResult> builds;
        if (!buildFbxVariants(*scene, bp, specs, builds,
                              bp.skeletal ? &skin : nullptr)) {
            out["error"] =
                "set_mesh_fbx: build failed (bad variant/parts/size)";
            return true;
        }
        // owner线程: 写库 + 重传主+FS系统(builds值拷贝进lambda)
        // (#2654) 媒体前台期延后到空闲帧付账
        particleRunOnOwnerWhenIdle([type, builds, skin] {
            commitFbxVariants(type, builds);
            if (skin.valid)
                publishGpuSkin(type, &skin.asset, skin.root, true);
            else
                publishGpuSkin(type, nullptr, nullptr, false);
        });
        out["ok"] = true;
        json vj = json::array();
        for (const auto& b : builds) {
            json e;
            e["variant"] = b.variant;
            e["nverts"] = b.verts.size();
            e["uvRaw"] = b.uvRaw;
            if (bp.wantAnim)
                e["anim"] = {{"tailZ", b.tailZ}, {"pectZ0", b.pectZ0},
                             {"pectZ1", b.pectZ1}, {"pectX", b.pectX},
                             {"bodyHalfW", b.bodyHalfW}};
            // 部件分段(名+归一化域bounds+最终UV矩形) — lua按几何/
            // UV定位鳍/尾/眼动画域(注入GLSL按部件自绘形变用)
            json pj = json::array();
            for (const auto& ps : b.parts) {
                pj.push_back({{"name", ps.name}, {"start", ps.start},
                              {"count", ps.count},
                              {"bb", {ps.bmin[0], ps.bmin[1], ps.bmin[2],
                                      ps.bmax[0], ps.bmax[1], ps.bmax[2]}},
                              {"uv", {ps.uvmin[0], ps.uvmin[1],
                                      ps.uvmax[0], ps.uvmax[1]}}});
            }
            e["parts"] = std::move(pj);
            vj.push_back(std::move(e));
        }
        out["variants"] = std::move(vj);
        return true;
}

    // === #1873: restore_mesh — 恢复指定type的内置程序mesh(撤销set_mesh) ===
    // 关闭扩展时还原内置粒子特效观感; 贴图恢复走 ensure_slots(重新程序生成)。
static bool rpcParticle_restore_mesh(const char* op, const json& args, json& out) {
    using namespace particles;
        int type = args.value("type", -1);
        if (type < 0 || type >= kMaxParticleTypes) {
            out["error"] = "restore_mesh: invalid type";
            return true;
        }
        if (!g_particleMeshes || !g_particleSystem) {
            out["error"] = "restore_mesh: mesh library not ready";
            return true;
        }
        if (!particles::particleRouteActive()) {
            out["error"] = "restore_mesh: owner route not active yet (retry)";
            return true;
        }
        particleRunOnOwnerWhenIdle([type] {   // #2654 媒体前台期延后
            if (!g_particleMeshes->restoreBuiltin(type)) return;
            requestMeshLibraryUpload();   // #2654: 主+FS双系统重传(媒体期排队让路)
            publishGpuSkin(type, nullptr, nullptr, false);
        });
        out["ok"] = true;
        out["type"] = type;
        return true;
}

    // === #1873: 世界域查询 — lua生态位布局动态适配(全屏FS系统世界=窗口物理域) ===
static bool rpcParticle_world_info(const char* op, const json& args, json& out) {
    using namespace particles;
        auto dumpSys = [](ParticleSystem* ps) -> nlohmann::json {
            nlohmann::json j;
            if (!ps) { j = nullptr; return j; }
            int rw, rh, ww, wh;
            ps->getScreenSize(rw, rh);
            ps->getWorldScreenSize(ww, wh);
            j["rtW"] = rw; j["rtH"] = rh;
            j["worldW"] = ww; j["worldH"] = wh;
            // 渲染size基准(vs_particle_mesh: screenScale=RT_H/1080)
            j["sizeBase"] = 1080;
            // 图片内容矩形(居中世界系min.xy+size.zw) — 钉住粒子锚点
            // 定位基准(b1p/spawn同源); zw<=1=无效(无图/非图片scope)。
            // lua扩展几何(棋盘等)与此同源 → 缩放零重建锚点自动跟随。
            const float* icr = ps->imgContentRect();
            j["imgRect"] = {icr[0], icr[1], icr[2], icr[3]};
            return j;
        };
        out["ok"] = true;
        out["main"] = dumpSys(g_particleSystem);
        out["fs"] = dumpSys(g_particleSystemFS);
        return true;
}

    // === #2100 生物网格/水域几何快照 — 3D坐标对齐数据分析(不看图) ===
    // 数值导出: bioGrid域(uBioGridMin/Max同源)+维度+格步, 水面mask矩形
    // (uFishMaskRect同源)+激活态, 与fish_dump联用做分布覆盖分析。
static bool rpcParticle_bio_info(const char* op, const json& args, json& out) {
    using namespace particles;
        ParticleSystem* ps = g_particleSystem;
        if (!ps) { out["error"] = "no particle system"; return true; }
        out["ok"] = true;
        float mn[3], mx[3], dim[3];
        ps->getBioDomain(mn, mx, dim);
        out["bioMin"] = {mn[0], mn[1], mn[2]};
        out["bioMax"] = {mx[0], mx[1], mx[2]};
        out["bioDim"] = {dim[0], dim[1], dim[2]};
        out["cellStep"] = {(mx[0] - mn[0]) / std::max(dim[0], 1.0f),
                           (mx[1] - mn[1]) / std::max(dim[1], 1.0f),
                           (mx[2] - mn[2]) / std::max(dim[2], 1.0f)};
        out["maskActive"] = ps->waterMaskActive();
        float rcx, rcy, rhw, rhh;
        ps->computeFishMaskRect(rcx, rcy, rhw, rhh);
        out["fishMaskRect"] = {rcx, rcy, rhw, rhh};  // (cx,cy,hw,hh) 鱼域y上
        float mcx, mcy, mdw, mdh, mcos, msin;
        int mres;
        ps->waterMaskGeometry(mcx, mcy, mdw, mdh, mcos, msin, mres);
        out["maskCenter"] = {mcx, mcy};    // 屏幕px y下(桌面系)
        out["maskDisp"] = {mdw, mdh};
        out["maskRot"] = {mcos, msin};
        out["maskRes"] = mres;
        return true;
}

    // === #15669 鱼层诊断: 回读水下 MRT 层 (fishSrv) 像素统计 ===
    // HTTP: /rpc/particle/dump_fish — 鱼画没画/alpha 分布/bbox 一次取证。
    // GPU 回读走主线程 (D3D11 immediate context 非线程安全)。
static bool rpcParticle_dump_fish(const char* op, const json& args, json& out) {
    using namespace particles;
        ParticleSystem* sys = g_particleSystem;
        if (!sys || !g_dx11.device || !g_dx11.context) {
            out["error"] = "particle system not ready"; return true;
        }
        ID3D11ShaderResourceView* mainSrv = nullptr;
        ID3D11ShaderResourceView* fishSrv = nullptr;
        int rw = 0, rh = 0;
        if (!sys->queryRenderTargetDX(&mainSrv, &fishSrv, &rw, &rh)) {
            out["error"] = "queryRenderTargetDX failed"; return true;
        }
        out["rt"] = {rw, rh};
        out["fishSrv"] = fishSrv != nullptr;
        out["mainSrv"] = mainSrv != nullptr;
        // #15669: 分流判定参数 (A.x=enable; beh6鱼恒水下 → A.x=0 时鱼进main层)
        {
            std::vector<float> oa;
            sys->getOceanAlignDump(oa);
            out["oceanAlignA"] = {oa[0], oa[1], oa[2], oa[3]};
            std::vector<int> md;
            sys->getMeshDiagDump(md);
            out["meshCount6"] = md[0];      // 鱼mesh实例数
            out["meshVarMaxV6"] = md[1];    // 鱼每变体最大顶点数 (0=均匀模式)
            out["drawFishPad"] = md[2];     // 鱼pass实例数
            out["lastFishAlive"] = md[3];
            out["meshTotalVerts"] = md[4];
        }
        if (!fishSrv) return true;
        // staging 回读 (RGBA8, 与 RT 同格式假设; Map 失败报错)
        struct Stat { int nA = 0, nA18 = 0; double sr = 0, sg = 0, sb = 0;
                      int x0 = 1 << 30, x1 = -1, y0 = 1 << 30, y1 = -1;
                      int nMainA = 0, nMainA18 = 0;
                      int mx0 = 1 << 30, mx1 = -1, my0 = 1 << 30, my1 = -1; };
        ID3D11ShaderResourceView* dumpSrvs[2] = {fishSrv, mainSrv};
        Stat st = fcc::mainThreadSync<Stat>([dumpSrvs, rw, rh] {
            Stat s;
            ID3D11Texture2D* stg = nullptr;
            D3D11_TEXTURE2D_DESC d = {};
            d.Width = (UINT)rw; d.Height = (UINT)rh;
            d.MipLevels = 1; d.ArraySize = 1;
            d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            d.SampleDesc.Count = 1;
            d.Usage = D3D11_USAGE_STAGING;
            d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            if (FAILED(g_dx11.device->CreateTexture2D(&d, nullptr, &stg)))
                return s;
            for (int layer = 0; layer < 2; layer++) {
                ID3D11Resource* res = nullptr;
                dumpSrvs[layer]->GetResource(&res);
                if (!res) continue;
                g_dx11.context->CopyResource(stg, res);
                res->Release();
                D3D11_MAPPED_SUBRESOURCE m = {};
                if (FAILED(g_dx11.context->Map(stg, 0, D3D11_MAP_READ, 0, &m)))
                    continue;
                for (int y = 0; y < rh; y++) {
                    const uint8_t* row =
                        (const uint8_t*)m.pData + (size_t)y * m.RowPitch;
                    for (int x = 0; x < rw; x++) {
                        const uint8_t* p = row + (size_t)x * 4;
                        if (layer == 1) {   // main 层
                            if (p[3] > 0) {
                                s.nMainA++;
                                if (x < s.mx0) s.mx0 = x;
                                if (x > s.mx1) s.mx1 = x;
                                if (y < s.my0) s.my0 = y;
                                if (y > s.my1) s.my1 = y;
                            }
                            if (p[3] >= 46) s.nMainA18++;
                            continue;
                        }
                        if (p[3] > 0) {
                            s.nA++;
                            s.sr += p[0]; s.sg += p[1]; s.sb += p[2];
                            if (x < s.x0) s.x0 = x;
                            if (x > s.x1) s.x1 = x;
                            if (y < s.y0) s.y0 = y;
                            if (y > s.y1) s.y1 = y;
                            if (p[3] >= 46) s.nA18++;   // pa门(0.18)通过数
                        }
                    }
                }
                g_dx11.context->Unmap(stg, 0);
            }
            stg->Release();
            return s;
        }, Stat{});
        out["alphaNonZero"] = st.nA;
        out["alphaGe18"] = st.nA18;
        out["mainAlphaNonZero"] = st.nMainA;
        out["mainAlphaGe18"] = st.nMainA18;
        if (st.nMainA > 0)
            out["mainBBox"] = {st.mx0, st.my0, st.mx1, st.my1};
        // #15669 save=1: 写 main 层 BMP (temp\fcc_main_rt.bmp) — 鸟/蝶/鱼像素直看
        if (args.value("save", 0) != 0) {
            // ⚠值捕获+返回值 (mainThreadSync超时后任务可能主线程稍后执行,
            // 引用捕获 out 会悬空 — 同 rpcOverlay add 注释)
            std::string bmpPath = fcc::mainThreadSync<std::string>(
                [mainSrv, rw, rh]() -> std::string {
                if (!mainSrv) return std::string();
                ID3D11Texture2D* stg = nullptr;
                D3D11_TEXTURE2D_DESC d = {};
                d.Width = (UINT)rw; d.Height = (UINT)rh;
                d.MipLevels = 1; d.ArraySize = 1;
                d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                d.SampleDesc.Count = 1;
                d.Usage = D3D11_USAGE_STAGING;
                d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                if (FAILED(g_dx11.device->CreateTexture2D(&d, nullptr, &stg)))
                    return std::string();
                ID3D11Resource* res = nullptr;
                mainSrv->GetResource(&res);
                if (!res) { stg->Release(); return std::string(); }
                g_dx11.context->CopyResource(stg, res);
                res->Release();
                D3D11_MAPPED_SUBRESOURCE m = {};
                if (FAILED(g_dx11.context->Map(stg, 0, D3D11_MAP_READ, 0, &m))) {
                    stg->Release();
                    return std::string();
                }
                char tmp[MAX_PATH] = {};
                DWORD n = GetTempPathA(sizeof(tmp), tmp);
                if (n == 0 || n >= sizeof(tmp)) { g_dx11.context->Unmap(stg, 0); stg->Release(); return std::string(); }
                char path[MAX_PATH] = {};
                snprintf(path, sizeof(path), "%sfcc_main_rt.bmp", tmp);
                std::string result;
                FILE* f = fcc::fileOpen(path, "wb");
                if (f) {
                    const uint32_t rowBytes = (uint32_t)rw * 4;
                    const uint32_t dataSize = rowBytes * (uint32_t)rh;
                    uint8_t hdr[54] = {0};
                    hdr[0] = 'B'; hdr[1] = 'M';
                    uint32_t fsz = 54 + dataSize;
                    memcpy(&hdr[2], &fsz, 4);
                    uint32_t off = 54;
                    memcpy(&hdr[10], &off, 4);
                    uint32_t bi = 40;
                    memcpy(&hdr[14], &bi, 4);
                    int32_t wI = rw, hI = rh;
                    memcpy(&hdr[18], &wI, 4);
                    memcpy(&hdr[22], &hI, 4);
                    uint16_t planes = 1, bits = 32;
                    memcpy(&hdr[26], &planes, 2);
                    memcpy(&hdr[28], &bits, 2);
                    memcpy(&hdr[34], &dataSize, 4);
                    fwrite(hdr, 1, 54, f);
                    for (int y = rh - 1; y >= 0; y--) {   // BMP 底行在前
                        const uint8_t* row =
                            (const uint8_t*)m.pData + (size_t)y * m.RowPitch;
                        for (int x = 0; x < rw; x++) {    // RGBA→BGRA
                            const uint8_t* p = row + (size_t)x * 4;
                            uint8_t bgra[4] = {p[2], p[1], p[0], p[3]};
                            fwrite(bgra, 1, 4, f);
                        }
                    }
                    fclose(f);
                    result = path;
                }
                g_dx11.context->Unmap(stg, 0);
                stg->Release();
                return result;
            }, std::string());
            if (!bmpPath.empty()) out["bmpPath"] = bmpPath;
        }
        if (st.nA > 0) {
            out["meanRGB"] = {st.sr / st.nA, st.sg / st.nA, st.sb / st.nA};
            out["bbox"] = {st.x0, st.y0, st.x1, st.y1};
        }
        return true;
}

    // === #1873: FS系统发射器清单+状态 — debug-server"列举全屏粒子"API ===
    // HTTP: /rpc/particle/fs_list 或 /rpc/fs/list; lua: fcc.rpc('particle','fs_list')
    // owner线程同步读(FS发射器数组非线程安全)。
static bool rpcParticle_fs_list(const char* op, const json& args, json& out) {
    using namespace particles;
        ParticleSystem* fsSys = g_particleSystemFS;
        json ems = rpcOnOwnerSync<json>([fsSys] {
            json arr = json::array();
            if (!fsSys) return arr;
            for (int i = 0; i < fsSys->getEmitterCount(); i++) {
                const EmitterConfig& e = fsSys->getEmitter(i);
                if (e.type < 0) continue;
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
static bool rpcParticle_mesh_info(const char* op, const json& args, json& out) {
    using namespace particles;
        int type = args.value("type", -1);
        if (type < 0 || type >= kMaxParticleTypes) {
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
        // GPU回读诊断: 本type首顶点2×vec4(全零=SSBO越界/上传失败;
        // owner线程GL上下文内执行)
        if (g_particleSystem) {
            int vo[18]; float s8[8];
            bool got = rpcOnOwnerSync<bool>([&]() -> bool {
                g_particleSystem->debugMeshReadback(type, vo, s8);
                return true;
            }, false);
            if (got) {
                out["gpu_varoff0"] = vo[0];
                nlohmann::json sa = nlohmann::json::array();
                for (int i = 0; i < 8; i++) sa.push_back(s8[i]);
                out["gpu_sample8"] = sa;
            }
        }
        return true;
}

    // === #1873: mesh库变体顶点流导出(离线核验几何/归一化/部件摆位) ===
    // args: {type, variant, path} — 与 setMeshData 同构展开索引后写出二进制:
    //   int32 count, int32 variant, int32 mvidx, int32 nvar, 之后 count×8 float。
    // 只读诊断(op 不改变任何状态); 走 owner 同步路由避免与 commit 并发撕裂。
static bool rpcParticle_dump_mesh(const char* op, const json& args, json& out) {
    using namespace particles;
        int type = args.value("type", -1);
        int variant = args.value("variant", 0);
        std::string path = args.value("path", "temp/mesh_dump.bin");
        if (type < 0 || type >= kMaxParticleTypes || !g_particleMeshes) {
            out["error"] = "dump_mesh: invalid type / mesh library not ready";
            return true;
        }
        int count = 0, mvidx = -1, nvar = 0;
        std::vector<float> v;
        bool ok = rpcOnOwnerSync<bool>([&]() -> bool {
            const ParticleMesh& pm = g_particleMeshes->getMesh(type);
            if (!pm.valid()) return false;
            std::vector<const MeshVertex*> flat;   // 展开流(与setMeshData同构)
            flat.reserve(pm.indices.size());
            if (!pm.indices.empty()) {
                for (uint32_t idx : pm.indices)
                    if (idx < pm.vertices.size()) flat.push_back(&pm.vertices[idx]);
            } else {
                for (const auto& mv : pm.vertices) flat.push_back(&mv);
            }
            size_t v0 = 0, v1 = flat.size();
            if (pm.variantOffsets.size() >= 2) {
                nvar = (int)pm.variantOffsets.size() - 1;
                mvidx = variant < nvar ? variant : nvar - 1;
                if (mvidx < 0) mvidx = 0;
                v0 = (size_t)pm.variantOffsets[mvidx];
                v1 = (size_t)pm.variantOffsets[mvidx + 1];
            }
            if (v1 > flat.size() || v1 <= v0) {
                if (logDebugEnabled()) {   // #2077诊断: 失败时落偏移表真相
                    std::string os;
                    for (size_t k = 0; k < pm.variantOffsets.size(); ++k)
                        os += std::to_string(pm.variantOffsets[k]) + ",";
                    dbgPrint("[pmesh] dump_mesh t=%d v=%d FAIL v0=%zu v1=%zu "
                             "flat=%zu nvo=%zu offs=%s "
                             "LIVEverts=%d LIVEidx=%d libN=%d\n",
                             type, variant, v0, v1, flat.size(),
                             pm.variantOffsets.size(), os.c_str(),
                             (int)pm.vertices.size(), (int)pm.indices.size(),
                             g_particleMeshes->getMeshCount());
                }
                return false;
            }
            count = (int)(v1 - v0);
            v.resize((size_t)count * 8);
            for (size_t i = v0; i < v1; ++i) {
                const MeshVertex& mv = *flat[i];
                float* d = &v[(i - v0) * 8];
                d[0] = mv.x; d[1] = mv.y; d[2] = mv.z;
                d[3] = mv.u; d[4] = mv.v;
                d[5] = mv.nx; d[6] = mv.ny; d[7] = mv.nz;
            }
            return true;
        }, false);
        if (!ok) {
            out["error"] = "dump_mesh: variant out of range / empty mesh";
            return true;
        }
        FILE* fp = fcc::fileOpen(path.c_str(), "wb");
        if (!fp) {
            out["error"] = "dump_mesh: cannot open " + path;
            return true;
        }
        int hdr[4] = {count, variant, mvidx, nvar};
        fwrite(hdr, sizeof(int), 4, fp);
        if (count > 0) fwrite(v.data(), sizeof(float), (size_t)count * 8, fp);
        fclose(fp);
        out["ok"] = true;
        out["count"] = count;
        out["mvidx"] = mvidx;
        out["nvar"] = nvar;
        out["path"] = path;
        return true;
}

    // === #1873: 活粒子SSBO诊断dump(通用API) — dumpFishDiagnostics暴露:
    //   每活粒子32f(#1940扩容: 24f→32f, [0..23]语义不变+尾部extra2/extra3
    //   自定义状态槽)(posSize/velLife/rotation/angVel/typeColor/extra/extra2/extra3)×≤600
    //   + env/uniform块 + 雪emitter块。b64返回(main+FS两系统), 离线分析
    //   朝向/速度/尺寸/贴图槽链路。只读诊断。
static bool rpcParticle_dump_particles(const char* op, const json& args, json& out) {
    using namespace particles;
        // args: {type?=过滤类型(-1=全部), max?=返回上限(1..20000, 缺省600)}
        // → b64槽位流(每粒子32f) + nfish(返回数) + nTotal(过滤后活粒子总数,
        // 不受max截断 — 大池测量无假象)
        int dType = args.value("type", -1);
        int dMax = args.value("max", 600);
        auto dumpSys = [&](ParticleSystem* ps, nlohmann::json& j) -> bool {
            if (!ps) { j = nullptr; return false; }
            std::vector<float> ds;
            int nCap = 0, nAll = 0;
            bool ok = rpcOnOwnerSync<bool>([&]() -> bool {
                nCap = ps->dumpFishDiagnostics(ds, dType, dMax, &nAll);
                return true;
            }, false);
            if (!ok) { j = nullptr; return false; }
            j["nfish"] = nCap;
            j["nTotal"] = nAll;
            j["stride"] = kParticleSlotFloats;   // #1940: 24→32 (每粒子float数, 与GPU槽布局同步)
            j["b64"] = b64Encode((const uint8_t*)ds.data(),
                                 ds.size() * sizeof(float));
            return true;
        };
        out["ok"] = true;
        dumpSys(g_particleSystem, out["main"]);
        dumpSys(g_particleSystemFS, out["fs"]);
        return true;
}


    // === #2595 Phase3 金标准harness: 确定性回放快照(main系统) ===
    // args: {epoch:N(在该执行帧末全池回读), path_out:"...", reset:true(先归零回放原点)}
    // 用法: 场景就绪+环境输入固定 → kill_all清历史粒子 → 本op(重置原点+预约)
    //       → 等文件落盘; 两路径各跑一遍逐字节diff(§9.2金标准)。
    // 前置env: FCC_PARTICLE_SEED(钉CPU随机源)+FCC_PARTICLE_DT(钉帧dt)
static bool rpcParticle_sim_snapshot(const char* op, const json& args, json& out) {
    using namespace particles;
        if (!g_particleSystem) {
            out["ok"] = false;
            out["error"] = "sim_snapshot: system not ready";
            return true;
        }
        long long epoch = args.value("epoch", (long long)0);
        std::string po = args.value("path_out", std::string());
        bool resetNow = args.value("reset", true);
        if (po.empty()) {
            out["ok"] = false;
            out["error"] = "sim_snapshot: path_out required";
            return true;
        }
        ParticleSystem* ps = g_particleSystem;
        out["ok"] = rpcOnOwnerSync<bool>(
            [&]() -> bool {
                if (resetNow) ps->resetSimEpoch();
                return ps->scheduleSimSnapshot(epoch, po);
            },
            false);
        out["epoch"] = epoch;
        out["path"] = po;
        return true;
}


    // === #8860 粒子轨迹记录器(通用调试API) — owner线程update尾部分隔采样
    //   SSBO, 帧流[tSec, n, n×20f](pos/vel/yaw/pitch/roll/size/life/seed/
    //   variant/type/slot/…)。track_start{interval,maxSec,type,maxFrames} /
    //   track_stop / track_status / track_export{path_out?}→b64。
    //   main+FS双系统同模式; lua: fcc.rpc('particle','track_start',{...})。
static bool rpcParticle_track_start_track_stop_track_status_track_export(const char* op, const json& args, json& out) {
    using namespace particles;
        float iv = args.value("interval", 0.1f);
        float mxs = args.value("maxSec", 60.0f);
        int tf = args.value("type", -1);
        int mf = args.value("maxFrames", 600);
        auto doSys = [&](ParticleSystem* ps, nlohmann::json& j) {
            if (!ps) { j = nullptr; return; }
            bool ok = rpcOnOwnerSync<bool>([&]() -> bool {
                if (!strcmp(op, "track_start")) return ps->trackStart(iv, mxs, tf, mf);
                if (!strcmp(op, "track_stop")) return ps->trackStop();
                int fr = 0; float el = 0; bool act = false;
                if (!strcmp(op, "track_status")) {
                    ps->trackStatus(fr, el, act);
                    j["frames"] = fr; j["elapsed"] = el; j["active"] = act;
                    return true;
                }
                std::vector<float> data;
                ps->trackExport(data, fr);
                j["frames"] = fr; j["stride"] = 25;
                // #8860 JSON直出(默认): 帧数组[{t,n,parts:[{x,y,z,vx,vy,vz,yaw,
                // beatE,roll,size,life,seed,variant,type,slot,yawEMAcos,shape,
                // yawEMAsin,initLife,hueCode,alignDeg,spd3,yawEMAdeg,pitchEMA,
                // renderAlignDeg}]}] — renderAlignDeg=真实渲染朝向
                // (Ry(yaw)Rx(pitchEMA)(-Z))与速度的3D夹角(°)
                nlohmann::json frames = nlohmann::json::array();
                size_t off = 0;
                while (off + 2 <= data.size()) {
                    float ts = data[off];
                    int n = (int)data[off + 1];
                    off += 2;
                    nlohmann::json frj = nlohmann::json::array();
                    for (int k = 0; k < n && off + 25 <= data.size(); k++) {
                        frj.push_back(nlohmann::json{
                            {"x", data[off]}, {"y", data[off + 1]},
                            {"z", data[off + 2]}, {"vx", data[off + 3]},
                            {"vy", data[off + 4]}, {"vz", data[off + 5]},
                            {"yaw", data[off + 6]}, {"beatE", data[off + 7]},
                            {"roll", data[off + 8]}, {"size", data[off + 9]},
                            {"life", data[off + 10]}, {"seed", data[off + 11]},
                            {"variant", data[off + 12]}, {"type", data[off + 13]},
                            {"slot", data[off + 14]}, {"yawEMAcos", data[off + 15]},
                            {"shape", data[off + 16]}, {"yawEMAsin", data[off + 17]},
                            {"initLife", data[off + 18]}, {"hueCode", data[off + 19]},
                            {"alignDeg", data[off + 20]}, {"spd3", data[off + 21]},
                            {"yawEMAdeg", data[off + 22]}, {"pitchEMA", data[off + 23]},
                            {"renderAlignDeg", data[off + 24]}});
                        off += 25;
                    }
                    frames.push_back({{"t", ts}, {"n", n}, {"parts", frj}});
                }
                j["frames_json"] = frames;
                return true;
            }, false);
            j["ok"] = ok;
        };
        out["ok"] = true;
        doSys(g_particleSystem, out["main"]);
        doSys(g_particleSystemFS, out["fs"]);
        // path_out=写JSON文本文件(完整main+fs帧数据结构)
        std::string po = args.value("path_out", std::string());
        if (!po.empty()) {
            std::string txt = out.dump();
            FILE* fp = fcc::fileOpen(po.c_str(), "wb");
            if (fp) {
                fwrite(txt.data(), 1, txt.size(), fp);
                fclose(fp);
            } else out["write_error"] = po;
            out["path"] = po;
            out["bytes"] = txt.size();
        }
        return true;
}


    // === #1915+#8832 生物网格统计 — 空间管理系统运行指标(main+FS双系统):
    //   gridless=占位失败数(满格新生儿, 持续高位=出生域过挤)
    //   blocked=满格移动拒绝数(滑行/回退, 高位=种群密度饱和=硬约束在工作)
    //   eaten=被捕食消亡数(生态循环速率)  — CPU帧首清零, 值=最近一帧
    //   slots=当前帧最大单鱼占用格数(#8832大鱼体轴分段占用指标, 小鱼=1)
static bool rpcParticle_bio_stats(const char* op, const json& args, json& out) {
    using namespace particles;
        auto bioSys = [](ParticleSystem* ps, nlohmann::json& j) -> bool {
            if (!ps) { j = nullptr; return false; }
            uint32_t st[4] = {0, 0, 0, 0};
            bool ok = rpcOnOwnerSync<bool>([&]() -> bool {
                ps->readBioStats(st);
                return true;
            }, false);
            if (!ok) { j = nullptr; return false; }
            j["gridless"] = st[0];
            j["blocked"] = st[1];
            j["eaten"] = st[2];
            j["slots"] = st[3];
            return true;
        };
        out["ok"] = true;
        bioSys(g_particleSystem, out["main"]);
        bioSys(g_particleSystemFS, out["fs"]);
        return true;
}


    // === #1929 行为域6粒子状态dump — 邻近感知/逃离/群游行为诊断:
    //   args: {fs?=false, max?=512} → fish=[{type,tex,x,y,z,vx,vy,vz,size}]
    //   过滤behaviorOf(type)==6(内置鱼群+动态鱼缸), main/FS按fs参数选择。
static bool rpcParticle_fish_dump(const char* op, const json& args, json& out) {
    using namespace particles;
        bool useFs = args.value("fs", false);
        int maxN = args.value("max", 512);
        if (maxN < 1 || maxN > 4096) maxN = 512;
        ParticleSystem* ps = useFs ? g_particleSystemFS : g_particleSystem;
        if (!ps) { out["error"] = "no particle system"; return true; }
        // #1929: rows走shared_ptr值捕获 — 10s超时路径下HTTP线程栈变量不得被
        // 迟到的owner job引用(悬垂=UAF); maxScan限制回读窗口(活鱼池前段,
        // 128MB全池回读既慢又放大rpcOnOwnerSync超时概率)
        auto rowsPtr = std::make_shared<std::vector<ParticleSystem::FishDumpRow>>();
        bool ok = rpcOnOwnerSync<bool>([ps, maxN, rowsPtr]() -> bool {
            ps->readFishDump(*rowsPtr, maxN, 8192);
            return true;
        }, false);
        if (!ok) { out["error"] = "owner sync fail"; return true; }
        json jf = json::array();
        for (const auto& r : *rowsPtr) {
            json j = json::object();
            j["type"] = r.type;
            j["tex"] = r.tex;
            j["x"] = r.x; j["y"] = r.y; j["z"] = r.z;
            j["vx"] = r.vx; j["vy"] = r.vy; j["vz"] = r.vz;
            j["size"] = r.sz;
            j["idx"] = r.idx;         // 槽位号
            j["life"] = r.life;       // 寿命
            j["extra3x"] = r.extra3x; // 航点(负)/年龄槽
            j["extra3y"] = r.extra3y; // #2212 航段节律(4=idle/5=慢游)
            j["extra2w"] = r.extra2w; // #2212 航点持有到期time(负)
            jf.push_back(std::move(j));
        }
        out["ok"] = true;
        out["n"] = rowsPtr->size();
        out["fish"] = std::move(jf);
        out["stride"] = kParticleSlotFloats; // #1940: GPU槽32f/粒子(8*vec4=128B; 消费方可探测扩容布局)
        return true;
}


static bool rpcParticle_ensure_slots(const char* op, const json& args, json& out) {
    using namespace particles;
    auto& reg = ParticleRegistry::instance();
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

static bool rpcParticle_kill_type(const char* op, const json& args, json& out) {
    using namespace particles;
        int type = args.value("type", -1);
        if (type < 0 || type >= kMaxParticleTypes || !g_particleSystem) {
            out["error"] = "kill_type: invalid type";
            return true;
        }
        // 双系统一并清 (FS 扩展发射器的永生粒子同样需要清场)
        rpcOnOwnerAsync([type] {
            g_particleSystem->killTypeParticles(type);
            if (g_particleSystemFS) g_particleSystemFS->killTypeParticles(type);
        });
        out["ok"] = true;
        return true;
}

    // === Lua精确批出生 — staging→cs_lua_spawn(owner update消费) ===
    // items=扁平float数组, 每项20f: {x,y,z,size, vx,vy,vz,life,
    //   type,variant,emitter,tag, pin,hue,light,0, fx1,fx2,fx3,fx4}
    // type需已register_type(shader端uTypeVariantCount门控拒生);
    // system: "main"缺省 / "fs"。返回queued(负数=溢出丢弃数)。
static bool rpcParticle_spawn_batch(const char* op, const json& args, json& out) {
    using namespace particles;
    auto& reg = ParticleRegistry::instance();
        ParticleSystem* ps = g_particleSystem;
        if (args.value("system", "main") == "fs") ps = g_particleSystemFS;
        if (!ps) { out["error"] = "spawn_batch: system not ready"; return true; }
        if (!args.contains("items") || !args["items"].is_array()) {
            out["error"] = "spawn_batch: items array required";
            return true;
        }
        const auto& items = args["items"];
        std::vector<float> flat;
        flat.reserve(items.size());
        for (const auto& v : items) {
            if (v.is_number())
                flat.push_back((float)v.get<double>());
        }
        if (flat.empty() || flat.size() % 20 != 0) {
            out["error"] = "spawn_batch: items must be flat array of 20f/item";
            return true;
        }
        // 前置校验: 条目type须已注册(variantDomainCount>0) — 否则shader端
        // uTypeVariantCount门控会静默拒生(条目已消费=调用方数据不可重发感知)
        {
            std::set<int> badTypes;
            for (size_t i = 0; i + 19 < flat.size(); i += 20) {
                int ty = (int)flat[i + 8];
                if (ty < 0 || ty >= kMaxParticleTypes
                    || reg.variantDomainCount(ty) <= 0)
                    badTypes.insert(ty);
            }
            if (!badTypes.empty()) {
                std::string lst;
                for (int t : badTypes)
                    lst += (lst.empty() ? "" : ",") + std::to_string(t);
                out["error"] = "spawn_batch: type not registered [" + lst
                               + "] (register_type first)";
                return true;
            }
        }
        int queued = ps->setLuaSpawnBatch(flat);
        out["ok"] = true;
        out["queued"] = queued;
        return true;
}

    // === Lua快照批 — 渲染层数据纯函数化(3D层=board数组直接驱动) ===
    // {items(≤2048项×20f同spawn_batch), clear_types:[int...], system}
    // 语义: clear_types的staging旧项/kill队列旧项剔除+kill重发取消,
    // 批前插staging(优先消费); Pass0b消费时先cs_lua_clear逐type清场
    // (死态+orphan→同帧physics统一回收)再出生 = 同帧原子"清+写"。
    // 渲染层每tick提交整板快照, 零影子状态零残留零闪烁。
static bool rpcParticle_snapshot_batch(const char* op, const json& args, json& out) {
    using namespace particles;
        ParticleSystem* ps = g_particleSystem;
        if (args.value("system", "main") == "fs") ps = g_particleSystemFS;
        if (!ps) { out["error"] = "snapshot_batch: system not ready"; return true; }
        if (!args.contains("items") || !args["items"].is_array()) {
            out["error"] = "snapshot_batch: items array required";
            return true;
        }
        const auto& items = args["items"];
        std::vector<float> flat;
        flat.reserve(items.size());
        for (const auto& v : items) {
            if (v.is_number())
                flat.push_back((float)v.get<double>());
        }
        if (flat.empty() || flat.size() % 20 != 0) {
            out["error"] = "snapshot_batch: items must be flat array of 20f/item";
            return true;
        }
        std::vector<int> clearTypes;
        if (args.contains("clear_types") && args["clear_types"].is_array()) {
            for (const auto& v : args["clear_types"]) {
                if (v.is_number()) {
                    int ty = v.get<int>();
                    if (ty >= 0 && ty < kMaxParticleTypes)
                        clearTypes.push_back(ty);
                }
            }
        }
        if (clearTypes.empty()) {
            out["error"] = "snapshot_batch: clear_types required";
            return true;
        }
        int queued = ps->snapshotBatch(flat, clearTypes);
        out["ok"] = queued > 0;
        out["queued"] = queued;
        return true;
}

    // === 标签击杀 — uLuaKillTag脉冲(type匹配+tag位掩码) ===
    // {type, tag, mask(缺省0xFFFFFFFF), exclude_gen(缺省-1=无),
    //  spawn_seq(出生批水位, 缺省0), system} — 钉住(b1p)/普通(c2)双路径;
    // 每帧最多消费8条+重发; queued=排队条数(0=队列满丢弃, 调用方感知)。
    // exclude_gen∈[0,15]: 命中块tag的gen位==该代则跳过 — 换血杀旧代
    // 不误杀紧随出生的新代(kill重发帧同理)。
    // spawn_seq>已消费出生批数时引擎暂缓消费(新块先出生1帧, kill下帧
    // 杀旧=新旧同帧重叠, 消除换血空窗闪烁; 0=无依赖)。
static bool rpcParticle_kill_tagged(const char* op, const json& args, json& out) {
    using namespace particles;
        ParticleSystem* ps = g_particleSystem;
        if (args.value("system", "main") == "fs") ps = g_particleSystemFS;
        if (!ps) { out["error"] = "kill_tagged: system not ready"; return true; }
        int type = args.value("type", -1);
        if (type < 0 || type >= kMaxParticleTypes) {
            out["error"] = "kill_tagged: invalid type";
            return true;
        }
        uint32_t tag = (uint32_t)args.value<uint64_t>("tag", 0u);
        uint32_t mask = (uint32_t)args.value<uint64_t>("mask", 0xFFFFFFFFull);
        int exGen = args.value("exclude_gen", -1);
        float spawnSeq = args.value("spawn_seq", 0.0f);
        int queued = ps->killTagged(type, tag, mask, exGen, spawnSeq);
        out["ok"] = queued > 0;
        out["queued"] = queued;
        return true;
}

    // === 标签批量变换 — uLuaMove脉冲(命中同kill_tagged) ===
    // {type, tag, mask(缺省0xFFFFFFFF), dx, dy, scale(缺省1),
    //  px, py(缩放pivot, 缺省0), size_scale(缺省1),
    //  spawn_seq(出生批水位, 缺省0), system}
    // 应用: pos.xy=pivot+(pos.xy-pivot)*scale+delta; size*=sizeScale。
    // spawn_seq>已消费出生批数时引擎暂缓消费(封死move先于出生竞态)。
static bool rpcParticle_move_tagged(const char* op, const json& args, json& out) {
    using namespace particles;
        ParticleSystem* ps = g_particleSystem;
        if (args.value("system", "main") == "fs") ps = g_particleSystemFS;
        if (!ps) { out["error"] = "move_tagged: system not ready"; return true; }
        int type = args.value("type", -1);
        if (type < 0 || type >= kMaxParticleTypes) {
            out["error"] = "move_tagged: invalid type";
            return true;
        }
        uint32_t tag = (uint32_t)args.value<uint64_t>("tag", 0u);
        uint32_t mask = (uint32_t)args.value<uint64_t>("mask", 0xFFFFFFFFull);
        float dx = args.value("dx", 0.0f);
        float dy = args.value("dy", 0.0f);
        float scale = args.value("scale", 1.0f);
        float px = args.value("px", 0.0f);
        float py = args.value("py", 0.0f);
        float sizeScale = args.value("size_scale", 1.0f);
        float spawnSeq = args.value("spawn_seq", 0.0f);
        int queued = ps->moveTagged(type, tag, mask, dx, dy, scale,
                                    px, py, sizeScale, spawnSeq);
        out["ok"] = queued > 0;
        out["queued"] = queued;
        return true;
}

    // === 活粒子属性批更新 — set_state(长寿粒子零respawn数据驱动重绘) ===
    // {items: [type,tag,0,0,variant,hue,light,pin,alpha,0,0,0]×N (12f/条,
    //  N≤2048), system} 条目=match vec4+attrs vec4+attrs2 vec4;
    // 命中=(typeColor.x==type && uint(extra3.x)==tag) → 原地窄写;
    // variant/hue/light/pin/alpha各字段-1=不改; pin: 0非钉/1,2钉住(10,11)/
    // 3休眠(12); alpha写extra.x=渲染vColor.a。每帧消费一批; 队列上限16批
    // (溢出整批丢弃, 返回queued=0感知)。
static bool rpcParticle_set_state(const char* op, const json& args, json& out) {
    using namespace particles;
        ParticleSystem* ps = g_particleSystem;
        if (args.value("system", "main") == "fs") ps = g_particleSystemFS;
        if (!ps) { out["error"] = "set_state: system not ready"; return true; }
        if (!args.contains("items") || !args["items"].is_array()) {
            out["error"] = "set_state: items array required";
            return true;
        }
        std::vector<float> flat;
        flat.reserve(args["items"].size());
        for (const auto& v : args["items"]) {
            if (v.is_number()) flat.push_back((float)v.get<double>());
        }
        if (flat.empty() || flat.size() % 12 != 0) {
            out["error"] = "set_state: items must be flat array of 12f/item";
            return true;
        }
        int queued = ps->setStateBatch(flat);
        out["ok"] = queued > 0;
        out["queued"] = queued;
        return true;
}

    // === 生物网格信息 — Lua空间映射数据源(鱼群生物网格尺寸/格距) ===
    // owner同步读(emiters_非线程安全); main+fs双系统一并返回
static bool rpcParticle_bio_grid_info(const char* op, const json& args, json& out) {
    using namespace particles;
        auto dumpBio = [](ParticleSystem* ps) -> nlohmann::json {
            nlohmann::json j;
            if (!ps) { j = nullptr; return j; }
            return rpcOnOwnerSync<nlohmann::json>([ps] {
                ParticleSystem::BioGridInfo b = ps->getBioGridInfo();
                nlohmann::json r;
                r["enabled"] = b.enabled;
                r["dim"] = {b.dim[0], b.dim[1], b.dim[2]};
                r["min"] = {b.min[0], b.min[1], b.min[2]};
                r["max"] = {b.max[0], b.max[1], b.max[2]};
                r["cell"] = {b.cell[0], b.cell[1], b.cell[2]};
                r["cellDiag"] = b.cellDiag;
                return r;
            }, nlohmann::json());
        };
        out["ok"] = true;
        out["main"] = dumpBio(g_particleSystem);
        out["fs"] = dumpBio(g_particleSystemFS);
        return true;
}

static bool rpcParticle_kill_all(const char* op, const json& args, json& out) {
    using namespace particles;
        // #1837: 清发射器+已出生粒子一并清除 (clear只删发射器, 已出生粒子
        // 按寿命继续存在 — 永生粒子会永远滞留画面)
        if (!g_particleSystem) {
            out["error"] = "kill_all: system not ready";
            return true;
        }
        rpcOnOwnerAsync([] {
            g_particleSystem->killAllParticles();
            // FS系统粒子一并清除 — 全屏slot粒子在独立FS池, 漏清时永生
            // 类型(萤火虫9999s等)在FS层永不消亡(#10108全屏残留)
            if (g_particleSystemFS)
                g_particleSystemFS->killAllParticles();
        });
        out["ok"] = true;
        return true;
}

static bool rpcParticle_select_type(const char* op, const json& args, json& out) {
    using namespace particles;
        // #1815(#8437面板联动验收): 面板程序化切类型 — 与点击类型按钮完全
        // 同路径(applyTypeDefaults内部自动路由owner线程: ensureSlots+全量默认)
        int type = args.value("type", -1);
        if (type < 0 || type >= kMaxParticleTypes) {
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

static bool rpcParticle_select_variant(const char* op, const json& args, json& out) {
    using namespace particles;
    auto& reg = ParticleRegistry::instance();
        // #1815(#8437): 面板程序化选变体(模型分类滑条) — {type, variant0基}
        // owner线程: 全量重置到type默认 + paramTexIdx_=variant+1 + 重建发射器
        int type = args.value("type", -1);
        int variant = args.value("variant", 0);
        if (type < 0 || type >= kMaxParticleTypes || variant < 0 ||
            variant >= reg.variantCapacityOf(type)) {   // 数据驱动上限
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

static bool rpcParticle_variant_pick(const char* op, const json& args, json& out) {
    using namespace particles;
        // (#3071 F8) 程序化打开"模型自选"窗口(测试入口) — 与"自选"按钮同一
        // 状态语义(请求标志renderVariantPicker帧首消费), 需面板打开且当前
        // 类型分类域>1变体, 否则静默忽略(renderVariantPicker同判防御)。
        if (!g_particleUI) {
            out["error"] = "variant_pick: particle UI not ready";
            return true;
        }
        g_particleUI->requestOpenVariantPick();
        out["ok"] = true;
        out["panelOpen"] = g_particleUI->isUIVisible();
        out["note"] = "applied on next panel frame (requires panel open + type with >1 variants)";
        return true;
}

    // === #1815: 发射器管理(Lua远程添加/删除/查询粒子发射器) ===
    // === #1873: FS 双系统路由 — 与 particle_ui.cpp 的
    // kFsIdBase 高位标记约定一致: emitPositionMode==5 或 args.system=="fs"
    // → 发射器加入 g_particleSystemFS(全屏独立世界), 返回 id 带高位偏移;
    // remove/kill_type/info 按同一约定解析路由。FS 未就绪回退主系统。
static bool rpcParticle_emitters_add(const char* op, const json& args, json& out) {
    using namespace particles;
    auto& reg = ParticleRegistry::instance();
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
        // === #1873: 鼠标吸引/驱离强度 (通用API) ===
        // 背景: env.attractStrength/mouseAttractBase 每帧取自 ParticleUI 的
        // mouseAttract_(面板滑条vfxC_的影子), 而本RPC直连 ParticleSystem::addEmitter
        // 不经过面板 → 脚本创建的发射器鼠标交互恒为面板残留值(默认-0.2轻排斥) =
        // "鼠标交互无效/只能驱离不能吸引"根因。此处按声明写入(缺省不动=零回归)。
        // 多发射器共享同一 uMouse.z 全局通道: 同批脚本应声明同一极性强度
        // (扩展=整体一套交互极性), 需要 per-emitter 差异化时由注入代码按
        // extra.y(发射器索引)自行取 emitters[] 的 velParams.z 做幅度缩放。
        if (args.contains("mouseAttract") && g_particleUI) {
            float ma = args["mouseAttract"].get<float>();
            if (ma < -1.0f) ma = -1.0f;
            if (ma > 1.0f) ma = 1.0f;
            g_particleUI->setMouseAttract(ma);
            out["mouseAttract"] = ma;
        }
        return true;
}

    // === #1873: 鼠标吸引/驱离强度独立设置 (通用API) ===
    // 与 emitters.add 的 mouseAttract 同源语义, 但独立成 op — 供脚本在
    // 发射器已存在时调整交互极性(如菜单切换"吸引/驱离"模式), 或发射器由
    // 面板创建时补齐交互强度。value: 正=吸引(左键点击=惊散), 负=驱离。
    // 说明: uMouse.z 是全局通道(所有发射器共享极性), 幅度由各发射器
    // |vfxC| 缩放 → 本 op 只设极性/基准强度, 不动 per-emitter 幅度。
static bool rpcParticle_set_mouse_attract(const char* op, const json& args, json& out) {
    using namespace particles;
        if (!g_particleUI) {
            out["error"] = "set_mouse_attract: particle UI not ready";
            return true;
        }
        float v = args.value("value", 0.0f);
        if (v < -1.0f) v = -1.0f;
        if (v > 1.0f) v = 1.0f;
        g_particleUI->setMouseAttract(v);
        out["ok"] = true;
        out["value"] = v;
        out["mode"] = (v > 0.0f) ? "attract" : (v < 0.0f ? "repel" : "off");
        return true;
}

    // === #1964: uMouse鼠标状态调试覆盖 (通用API, E2E自动化) ===
    // set_mouse_debug {x, y, attract, scatter, frames}: frames>0期间粒子物理
    // uMouse四分量取覆盖值。x/y=粒子世界坐标(原点=画面中心, Y向上; FS域=
    // 窗口×RT比例, 参world_info); attract=归一化激活度(-1~1, CS端×各emitter
    // |vfxC|); scatter=径向散开冲量; frames=持续update次数(主/FS双系统各1),
    // 耗尽恢复真实鼠标。owner线程路由(emitters.update同款)。
static bool rpcParticle_set_mouse_debug(const char* op, const json& args, json& out) {
    using namespace particles;
        float x = args.value("x", 0.0f);
        float y = args.value("y", 0.0f);
        float attract = std::clamp(args.value("attract", 0.0f), -1.0f, 1.0f);
        float scatter = std::max(args.value("scatter", 0.0f), 0.0f);
        int frames = args.value("frames", 0);
        if (frames < 0) frames = 0;
        bool ok = rpcOnOwnerSync<bool>(
            [x, y, attract, scatter, frames] {
                particleSetMouseDebug(x, y, attract, scatter, frames);
                return true;
            }, false);
        if (!ok) { out["error"] = "set_mouse_debug: owner sync fail"; return true; }
        out["ok"] = true;
        out["x"] = x;
        out["y"] = y;
        out["attract"] = attract;
        out["scatter"] = scatter;
        out["frames"] = frames;
        out["note"] = "frames consumed per particle update (main+FS each 1)";
        return true;
}

static bool rpcParticle_get_mouse_debug(const char* op, const json& args, json& out) {
    using namespace particles;
        MouseDebugOverride md = rpcOnOwnerSync<MouseDebugOverride>(
            [] { return particleGetMouseDebug(); },
            MouseDebugOverride{});
        out["ok"] = true;
        out["x"] = md.x;
        out["y"] = md.y;
        out["attract"] = md.attract;
        out["scatter"] = md.scatter;
        out["frames"] = md.frames;
        out["active"] = md.frames > 0;
        return true;
}

    // (#2361五轮) 鼠标交互链实时诊断 — mousesample统一源/scope矩形/面板吸引滑条
static bool rpcParticle_get_mouse_diag(const char* op, const json& args, json& out) {
    using namespace particles;
        if (!g_particleUI) { out["error"] = "no particle UI"; return true; }
        // mousesample主线程单线程访问 — rpcOnOwnerSync路由(与set_mouse_debug同款)
        std::string diag = rpcOnOwnerSync<std::string>(
            [] { return g_particleUI->mouseDiagJson(); }, std::string("{}"));
        nlohmann::json d = nlohmann::json::parse(diag, nullptr, false);
        if (d.is_discarded()) out["error"] = "diag parse fail";
        else out["diag"] = d;
        return true;
}

    // === #2503: 鼠标扫掠轨迹可视化对比(风主令#11682/#11698) ===
    // sweep_debug {on:0/1, cpu:0/1, gpu:0/1}: CPU/GPU轨迹分层独立开关
    // (on=两者同置, 缺省字段不动)。等价Lua: fcc.env_set("particle.
    // sweepDebug.cpu"/".gpu", true/false)。默认不显示。
static bool rpcParticle_sweep_debug(const char* op, const json& args, json& out) {
    using namespace particles;
        bool cpu = g_sweepDebugCpu.load(std::memory_order_relaxed);
        bool gpu = g_sweepDebugGpu.load(std::memory_order_relaxed);
        if (args.contains("on")) {
            bool on = args.value("on", 0) != 0;
            cpu = on; gpu = on;
        }
        if (args.contains("cpu")) cpu = args.value("cpu", 0) != 0;
        if (args.contains("gpu")) gpu = args.value("gpu", 0) != 0;
        g_sweepDebugCpu.store(cpu, std::memory_order_relaxed);
        g_sweepDebugGpu.store(gpu, std::memory_order_relaxed);
        out["ok"] = true;
        out["cpu"] = cpu ? 1 : 0;
        out["gpu"] = gpu ? 1 : 0;
        out["env"] = {"particle.sweepDebug.cpu", "particle.sweepDebug.gpu"};
        out["legend"] = "cpu: cyan=cursor truth, green=CPU ring(uMouseTrail), "
                        "red=raw dot, yellow=smoothed | gpu: magenta=old y*ca "
                        "trail, white=rendered pos(persp), orange=old ortho domain";
        return true;
}

    // === #1964: 发射位置程序化切换 (通用API, E2E自动化) ===
    // set_emit_mode {mode 0~5}: 面板「发射位置」滑条的程序化等价 — 面板帧
    // 应用后走与用户拖滑条完全相同的切换处理链。需粒子面板打开(关闭时挂起
    // 待开)。
static bool rpcParticle_set_emit_mode(const char* op, const json& args, json& out) {
    using namespace particles;
        if (!g_particleUI) {
            out["error"] = "set_emit_mode: particle UI not ready";
            return true;
        }
        int mode = args.value("mode", -1);
        if (mode < 0 || mode > 5) {
            out["error"] = "set_emit_mode: mode must be 0..5";
            return true;
        }
        g_particleUI->requestEmitMode(mode);
        out["ok"] = true;
        out["mode"] = mode;
        out["panelOpen"] = g_particleUI->isUIVisible();
        out["note"] = "applied on next panel frame (requires panel open)";
        return true;
}

static bool rpcParticle_emitters_remove(const char* op, const json& args, json& out) {
    using namespace particles;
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
            // #1873修复(#8729): 与面板slot删除(particle_ui L1892)同语义 —
            // 移除发射器时其存量粒子一并定向清除。鱼/鸟等 lifeOverride=30
            // (cs_emit=1e5≈27.7h)的永生粒子若只停发射不清场, 会积压成
            // 幽灵群(实测: 移除扩展发射器后95条永生粒子滞留)。
            sys->killEmitterParticles({raw});
        });
        out["ok"] = true;
        return true;
}

    // === #1873: emitters.update — 已存在发射器的部分字段修补(通用API) ===
    // args: {id, ...字段} — id语义同emitters.remove(0x40000000位=FS系统)。
    // 只修补出现的字段(缺省不动), 供扩展对场景sidecar遗留配置做定向自愈
    // (如 vfxF=0冻结鱼 / gravity>0沉底 / viewAngle俯视), 不必拆除重建发射器。
static bool rpcParticle_emitters_update(const char* op, const json& args, json& out) {
    using namespace particles;
        int id = args.value("id", -1);
        bool toFs = (id & 0x40000000) != 0;
        ParticleSystem* sys = toFs ? g_particleSystemFS : g_particleSystem;
        if (!sys || id < 0) {
            out["error"] = "emitters.update: invalid id";
            return true;
        }
        int raw = toFs ? (id & ~0x40000000) : id;
        int patched = rpcOnOwnerSync<int>([sys, raw, &args] {
            if (raw < 0 || raw >= sys->getEmitterCount()) return -1;
            EmitterConfig& e = sys->getEmitter(raw);
            int n = 0;
            auto rdF = [&](const char* k, float& v) {
                if (args.contains(k)) { v = args[k].get<float>(); ++n; }
            };
            auto rdI = [&](const char* k, int& v) {
                if (args.contains(k)) { v = args[k].get<int>(); ++n; }
            };
            rdF("emitRate", e.emitRate);
            rdI("maxParticles", e.maxParticles);
            rdI("textureIndex", e.textureIndex);
            rdF("posX", e.posX); rdF("posY", e.posY); rdF("posZ", e.posZ);
            rdF("sizeX", e.sizeX); rdF("sizeY", e.sizeY); rdF("sizeZ", e.sizeZ);
            rdF("sizeOverride", e.sizeOverride);
            rdF("sizeVariance", e.sizeVariance);
            // #12295 摆放姿态(弧度; 十字标记右键旋转同通道) — 冻结pin块每帧同步
            rdF("placeYaw", e.placeYaw);
            rdF("placePitch", e.placePitch);
            rdF("gravityOverride", e.gravityOverride);
            rdF("speedOverride", e.speedOverride);
            rdF("lifeOverride", e.lifeOverride);
            rdF("viewAngle", e.viewAngle);
            rdF("vfxA", e.vfxA); rdF("vfxB", e.vfxB); rdF("vfxC", e.vfxC);
            rdF("vfxD", e.vfxD); rdF("vfxE", e.vfxE); rdF("vfxF", e.vfxF);
            rdF("envAmbientCoef", e.envAmbientCoef);
            rdF("lightDirStr", e.lightDirStr);
            // 发射朝向/发射模式 — watchdog自愈僵尸发射器(sidecar遗留
            // mode5点发射)需改mode3盒发射+方向场; 之前缺字段致patch空转。
            rdI("emitPositionMode", e.emitPositionMode);
            rdF("dirX", e.dirX); rdF("dirY", e.dirY); rdF("dirZ", e.dirZ);
            // 外部注入风直通道(#8865"所有参数可API修改"精神; 面板slot组
            // 发射器不再持有用户风参数, 本字段服务RPC/扩展自建/天气等外部
            // 系统——emitters.add无extWindX/Y json键, 建后update补风)
            rdF("extWindX", e.extWindX); rdF("extWindY", e.extWindY);
            // #8774v38b(风主"自定义颜色原生支持"): 自定义颜色字段通道补齐 —
            // emitters.add已有colorHue(L663)而update缺失=脚本/扩展无法对
            // 已存在发射器实时改色相(拖滑条之外的API缺口)。语义与add/面板
            // 同源: colorHue<0=贴图本色; >=0=自定义色相(度), 配sat/lightness。
            rdF("colorHue", e.colorHue);
            rdF("colorSaturation", e.colorSaturation);
            rdF("colorLightness", e.colorLightness);
            rdF("colorAlpha", e.colorAlpha);
            // #1931: aniso/法线字段通道补齐 — info L1142注释声称"update已支持
            // 同名写入"但rdF列表实际缺失=读回闭环断裂(信息层声明与写入层实现
            // 不一致=API接口错误; #8775原意即闭环)。与emitters.add同语义:
            // normalMapEnabled接受bool/数值(参照L766-770 add的双分支)。
            rdF("anisoR", e.anisoR);
            rdF("anisoG", e.anisoG);
            rdF("anisoB", e.anisoB);
            rdF("anisoStrength", e.anisoStrength);
            if (args.contains("normalMapEnabled")) {
                const auto& vNM = args["normalMapEnabled"];
                e.normalMapEnabled = vNM.is_boolean()
                    ? vNM.get<bool>() : (vNM.get<double>() > 0.5);
                ++n;
            }
            rdF("normalStrength", e.normalStrength);
            return n;
        }, -1);
        if (patched < 0) {
            out["error"] = "emitters.update: emitter index out of range";
            return true;
        }
        out["ok"] = true;
        out["patched"] = patched;
        return true;
}

static bool rpcParticle_emitters_clear(const char* op, const json& args, json& out) {
    using namespace particles;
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
            // 主系统clear同步清面板slot组记录 — 否则
            // syncAllEmitterTransforms每帧按slot组+面板默认参数重建发射器,
            // lua RPC管理的发射器体系被面板默认鱼顶替(发射器管理状态复位语义)
            if (g_particleUI) g_particleUI->clearPanelSlotGroups();
        });
        out["ok"] = true;
        return true;
}

bool rpcParticle(const char* op, const json& args, json& out) {
// #3114 数据驱动分发表(替代 strcmp 链; 分支体纯搬运为上方 handler)
    using namespace particles;
    if (!g_particleSystem)
        g_viewer.requestParticleInit = true;
    struct RpcOpHandler { const char* name; bool (*fn)(const char*, const json&, json&); };
    static const RpcOpHandler kOps[] = {
        {"register_type", rpcParticle_register_type},
        {"unregister_type", rpcParticle_unregister_type},
        {"kill_types_by_src", rpcParticle_kill_types_by_src},
        {"declare_slot_dims", rpcParticle_declare_slot_dims},
        {"set_panel_params", rpcParticle_set_panel_params},
        {"info", rpcParticle_info},
        {"fxaa", rpcParticle_fxaa},
        {"set_smoke_brush", rpcParticle_set_smoke_brush},
        {"register_variant", rpcParticle_register_variant},
        {"set_params", rpcParticle_set_params},
        {"get_params", rpcParticle_get_params},
        {"export_atlas", rpcParticle_export_atlas},
        {"set_pixels", rpcParticle_set_pixels},
        {"set_texture_fbx", rpcParticle_set_texture_fbx},
        {"slot_info", rpcParticle_slot_info},
        {"atlas_debug", rpcParticle_atlas_debug},
        {"slot_px", rpcParticle_slot_px},
        {"set_mesh", rpcParticle_set_mesh},
        {"set_mesh_depth_mode", rpcParticle_set_mesh_depth_mode},
        {"model_to_particle", rpcParticle_model_to_particle},
        {"set_mesh_fbx", rpcParticle_set_mesh_fbx},
        {"restore_mesh", rpcParticle_restore_mesh},
        {"world_info", rpcParticle_world_info},
        {"bio_info", rpcParticle_bio_info},
        {"dump_fish", rpcParticle_dump_fish},
        {"fs_list", rpcParticle_fs_list},
        {"mesh_info", rpcParticle_mesh_info},
        {"dump_mesh", rpcParticle_dump_mesh},
        {"dump_particles", rpcParticle_dump_particles},
        {"sim_snapshot", rpcParticle_sim_snapshot},
        {"track_start", rpcParticle_track_start_track_stop_track_status_track_export},
        {"track_stop", rpcParticle_track_start_track_stop_track_status_track_export},
        {"track_status", rpcParticle_track_start_track_stop_track_status_track_export},
        {"track_export", rpcParticle_track_start_track_stop_track_status_track_export},
        {"bio_stats", rpcParticle_bio_stats},
        {"fish_dump", rpcParticle_fish_dump},
        {"ensure_slots", rpcParticle_ensure_slots},
        {"kill_type", rpcParticle_kill_type},
        {"spawn_batch", rpcParticle_spawn_batch},
        {"snapshot_batch", rpcParticle_snapshot_batch},
        {"kill_tagged", rpcParticle_kill_tagged},
        {"move_tagged", rpcParticle_move_tagged},
        {"set_state", rpcParticle_set_state},
        {"bio_grid_info", rpcParticle_bio_grid_info},
        {"kill_all", rpcParticle_kill_all},
        {"select_type", rpcParticle_select_type},
        {"select_variant", rpcParticle_select_variant},
        {"variant_pick", rpcParticle_variant_pick},
        {"emitters.add", rpcParticle_emitters_add},
        {"set_mouse_attract", rpcParticle_set_mouse_attract},
        {"set_mouse_debug", rpcParticle_set_mouse_debug},
        {"get_mouse_debug", rpcParticle_get_mouse_debug},
        {"get_mouse_diag", rpcParticle_get_mouse_diag},
        {"sweep_debug", rpcParticle_sweep_debug},
        {"set_emit_mode", rpcParticle_set_emit_mode},
        {"emitters.remove", rpcParticle_emitters_remove},
        {"emitters.update", rpcParticle_emitters_update},
        {"emitters.clear", rpcParticle_emitters_clear},
    };
    for (const auto& h : kOps)
        if (!strcmp(op, h.name)) return h.fn(op, args, out);
    out["error"] = std::string("particle: unknown op '") + op + "'";
    return true;
}

// ============================================================================
// rpc 域: xgl — Lua自注册渲染/计算管线 (particles::LuaPipelineSet)
//   pipeline_register {name, vs, fs?, cs?, buffers=[{itemSize,capacity}≤4]}
//     vs+fs→render末实例化绘制; cs→update末dispatch; buffers→SSBO binding20..23
//   buffer_upload {name, idx, data=[floats] | data_b64=base64(float32 LE)}
//     异步队列(同name+idx覆盖合并, owner帧首消费) — 逐帧上传不阻塞调用方
//   uniforms {name, kv={key: float | [f,f,f,f]}}  — owner路由(热数据)
//   pipeline_remove {name} / pipelines(诊断: 名单+条目数+最近上传错误)
// GL编译/SSBO/uniform全部owner线程(rpcOnOwnerSync); 挂接主粒子系统。
// ============================================================================
bool rpcXgl(const char* op, const json& args, json& out) {
    using particles::g_particleSystem;
    using particles::ParticleSystem;
    if (!strcmp(op, "pipeline_register")) {
        if (!g_particleSystem) {
            out["error"] = "xgl: particle system not ready";
            return true;
        }
        std::string name = args.value("name", "");
        if (name.empty()) {
            out["error"] = "pipeline_register: name required";
            return true;
        }
        std::string vs = args.value("vs", "");
        std::string fs = args.value("fs", "");
        std::string cs = args.value("cs", "");
        std::vector<std::array<int, 2>> bufs;
        if (args.contains("buffers")) {
            const auto& bs = args["buffers"];
            if (!bs.is_array()) {
                out["error"] = "pipeline_register: buffers must be array";
                return true;
            }
            for (const auto& b : bs) {
                if (b.is_array() && b.size() == 2 && b[0].is_number() &&
                    b[1].is_number()) {
                    bufs.push_back({b[0].get<int>(), b[1].get<int>()});
                } else if (b.is_object()) {
                    bufs.push_back({b.value("itemSize", 0),
                                    b.value("capacity", 0)});
                } else {
                    out["error"] = "pipeline_register: buffer item must be "
                                   "[itemSize,capacity] or {itemSize,capacity}";
                    return true;
                }
            }
        }
        ParticleSystem* ps = g_particleSystem;
        // 网格模式: vertex_count>0 → SSBO[1]=顶点缓冲(网格实例化渲染)
        int meshVerts = args.value("vertex_count", 0);
        std::string err = rpcOnOwnerSync<std::string>(
            [ps, name, vs, fs, cs, bufs, meshVerts]() -> std::string {
                std::string e;
                ps->luaPipelines().registerPipeline(name, vs, fs, cs, bufs, e,
                                                    meshVerts);
                return e;
            }, std::string("owner not pumping (timeout/fast-fail), retry"));
        if (!err.empty()) { out["error"] = err; return true; }
        out["ok"] = true;
        out["name"] = name;
        return true;
    }
    if (!strcmp(op, "buffer_upload")) {
        if (!g_particleSystem) {
            out["error"] = "xgl: particle system not ready";
            return true;
        }
        std::string name = args.value("name", "");
        int idx = args.value("idx", 0);
        std::vector<float> data;
        if (args.contains("data_b64") && args["data_b64"].is_string()) {
            // base64(float32小端流) — 大批量实例数据快速路径
            std::vector<uint8_t> raw;
            if (!b64Decode(args["data_b64"].get<std::string>(), raw) ||
                raw.size() % 4 != 0) {
                out["error"] = "buffer_upload: bad data_b64";
                return true;
            }
            data.resize(raw.size() / 4);
            memcpy(data.data(), raw.data(), raw.size());
        } else if (args.contains("data") && args["data"].is_array()) {
            const auto& a = args["data"];
            data.reserve(a.size());
            for (const auto& v : a)
                if (v.is_number()) data.push_back((float)v.get<double>());
        } else {
            out["error"] = "buffer_upload: data array or data_b64 required";
            return true;
        }
        // 异步队列: 覆盖合并+owner帧首消费(不阻塞, 逐帧安全)
        bool queued = g_particleSystem->luaPipelines().queueUpload(
            name, idx, std::move(data));
        out["ok"] = queued;
        if (!queued) out["error"] = "buffer_upload: queue full, dropped";
        return true;
    }
    if (!strcmp(op, "buffer_count")) {
        // CS产出型管线条目数声明(无CPU上传路径时count唯一来源);
        // 同名重注册替换后count清零, 亦需重新声明
        if (!g_particleSystem) {
            out["error"] = "xgl: particle system not ready";
            return true;
        }
        std::string name = args.value("name", "");
        int idx = args.value("idx", 0);
        int n = args.value("count", -1);
        if (n < 0) { out["error"] = "buffer_count: count required"; return true; }
        ParticleSystem* ps = g_particleSystem;
        rpcOnOwnerAsync([ps, name, idx, n] {
            ps->luaPipelines().setBufferCount(name, idx, n);
        });
        out["ok"] = true;
        return true;
    }
    if (!strcmp(op, "uniforms")) {
        if (!g_particleSystem) {
            out["error"] = "xgl: particle system not ready";
            return true;
        }
        std::string name = args.value("name", "");
        if (!args.contains("kv") || !args["kv"].is_object()) {
            out["error"] = "uniforms: kv object required";
            return true;
        }
        std::map<std::string, std::array<float, 4>> kv;
        std::map<std::string, int> isVec;
        for (auto it = args["kv"].begin(); it != args["kv"].end(); ++it) {
            const auto& v = it.value();
            if (v.is_array()) {
                std::array<float, 4> a4 = {0, 0, 0, 0};
                for (size_t k = 0; k < v.size() && k < 4; k++)
                    if (v[k].is_number()) a4[k] = (float)v[k].get<double>();
                kv[it.key()] = a4;
                isVec[it.key()] = 1;
            } else if (v.is_number()) {
                kv[it.key()] = {(float)v.get<double>(), 0, 0, 0};
                isVec[it.key()] = 0;
            }
        }
        if (kv.empty()) { out["error"] = "uniforms: no numeric entries"; return true; }
        ParticleSystem* ps = g_particleSystem;
        // owner路由: uVal/uIsVec被渲染线程读取, 严禁跨线程直写
        rpcOnOwnerAsync([ps, name, kv, isVec] {
            std::string e;
            ps->luaPipelines().setUniforms(name, kv, isVec, e);
        });
        out["ok"] = true;
        return true;
    }
    if (!strcmp(op, "pipeline_remove")) {
        if (!g_particleSystem) {
            out["error"] = "xgl: particle system not ready";
            return true;
        }
        std::string name = args.value("name", "");
        ParticleSystem* ps = g_particleSystem;
        bool ok = rpcOnOwnerSync<bool>(
            [ps, name] { return ps->luaPipelines().removePipeline(name); },
            false);
        out["ok"] = ok;
        if (!ok) out["error"] = "pipeline_remove: not found: " + name;
        return true;
    }
    if (!strcmp(op, "pipelines")) {
        if (!g_particleSystem) {
            out["error"] = "xgl: particle system not ready";
            return true;
        }
        ParticleSystem* ps = g_particleSystem;
        json list = rpcOnOwnerSync<json>([ps]() -> json {
            json arr = json::array();
            for (const auto& n : ps->luaPipelines().names()) arr.push_back(n);
            return arr;
        }, json());
        out["ok"] = true;
        out["pipelines"] = list;
        out["last_upload_error"] = ps->luaPipelines().lastUploadError();
        // GPU时钟(uTime域) — Lua侧tick时钟(steady_clock纪元)与本域不同源,
        // 经此值一次性校准δ后实例t0换算到uTime域
        out["gpu_time"] = ps->luaPipelines().lastGpuTime();
        return true;
    }
    out["error"] = std::string("xgl: unknown op '") + op + "'";
    return true;
}

// rpcFbx 完整实现已迁移至 src/fbx_rpc.cpp (#1815 2.7)

} // namespace fccrpc
