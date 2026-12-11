#pragma once
// ============================================================================
// particle_registry.h — 粒子动态变体注册表(主线程/任意线程安全)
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
#include <array>   // #2572R2: TypeMeta.pendingSlotDims
#include <atomic>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>  // nlohmann::json 是 using 别名(不可前向声明)

#include "particle_system.h"      // TypeParams/ParticleType/kMaxVariantsPerType
#include "particle_textures.h"    // TEX_SLOT_CAPACITY(槽段分配器) — 链式无环

namespace particles {

// 每变体 Shader 参数(与 GLSL variantParams SSBO 布局一致: 4×vec4)
//   shape: [mode, aspect, scale, bend]   — VS 外形(形状模式/纵横比/缩放/弯曲)
//   fallA: [flutterMul, tumbleMul, yawSpin, swayAmp]  — CS 翻滚/摆动
//   fallB: [swayHz, glide, dragMul, massMul]          — CS 滑翔/阻力/质量
//   user:  [lua 自由通道] — 语义完全由 lua 注入的 shader 代码定义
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
    // 推荐最大粒子数(变体切换时应用为粒数滑条值; -1=未声明) —
    // 多物种类型按物种设置合适粒数(如掠食鱼1-3/群游小鱼18), register_variant
    // {count=N} 提交; 随机模式的每变体硬上限由扩展注入shader实现(cs_variant_pick)
    int count = -1;
    // 变体尺寸默认值/滑条上限(-1=未声明) — register_variant
    // {size=D, sizeMax=M}; 变体切换应用默认值, 面板大小滑条按变体取上限
    // (巨鱼默认3上限30 / 小鱼上限100)
    float sizeDefault = -1.0f;
    float sizeMax = -1.0f;
};

// 动态类型默认参数快照(注册时从 defaultsFrom 克隆; UI/rpc 查询用)
struct TypeDefaults {
    TypeParams params;
    float mass = 1.0f;
    float vfx[6] = {0.7f, 0.6f, 0.5f, 0.6f, 0.0f, 0.0f};  // a..f
    // #2412 水中密度(g/cm³ 相对水; 0=禁用浮力): >0时该类型3D物体与海洋
    // 水面交互 — ρ<1上浮(木0.6)/=1悬浮/>1下沉(石2.7); 经 b1 uTypeDensity
    // 上传GPU, c2块体浮力块消费(register_type {density=0.6} 提交)
    float density = 0.0f;
    // #12296 渲染尺寸缩放(register_type {sizeScale=5} 提交): 动态mesh域
    // 出生/摆放pin的 posSize.w = 面板大小×sizeScale(器物=5: 面板默认10
    // ≈50px@1080, #2594轻飘物×5同族口径; 导入模型fitLength已含基准=1.0)。
    // 仅动态类型(id≥18)消费; 1.0=恒等零影响。
    float sizeScale = 1.0f;
};

// 面板参数声明 — 类型自描述参数滑条(通用API, 数据驱动UI)
// 任何 register_type/set_panel_params 注册的类型可声明专属参数控件;
// 面板按声明通用渲染(标签/绑定通道/范围/格式/提示), 核心零类型特判。
struct TypePanelParam {
    std::string param;   // 绑定通道: "vfxA".."vfxF"
    std::string label;   // 滑条显示名(i18n key)
    float minV = 0.0f, maxV = 1.0f;
    std::string fmt = "%.3f";
    std::string tip;     // 悬停提示(i18n key, 可空)
    // 声明默认值 — applyTypeDefaults应用为面板成员初值
    // (选类型/恢复默认时生效; NAN=未声明, 沿用defaultsFrom克隆值)
    float defV = std::numeric_limits<float>::quiet_NaN();
};

// 动态类型元信息 — register_type API 注册(数据驱动, 零硬编码)
struct TypeMeta {
    std::string name;          // 类型名(UI/i18n)
    int texBase = -1;          // 贴图槽段基址(分配器分配)
    int varCapacity = 0;       // 变体域容量(≤kMaxVariantsPerType)
    int behavior = -1;         // 行为域别名(内置类型id; uBehaviorAlias单源)
    int defaultsFrom = -1;     // 默认参数克隆源(内置类型id)
    TypeDefaults defaults;
    // 类别默认发射位置(register_type emit_mode; -1=未声明
    // →公共默认0) — applyTypeDefaults应用于动态类型(鱼缸=5全屏路由FS)
    int emitModeDefault = -1;
    // 类别默认最大粒子数(count; -1=未声明→面板公共默认
    // 100/rpcMakeEmitter 800) — applyTypeDefaults应用于粒数滑条初值,
    // rpcMakeEmitter应用于maxParticles(json显式maxParticles仍获胜)
    int countDefault = -1;
    // 类别默认光照角(light_roll/
    // light_pitch, 度0..360; -1=未声明→面板公共默认90/0) — applyTypeDefaults
    // 应用于光照滑条初值, rpcMakeEmitter应用于EmitterConfig
    float lightRollDefault = -1.0f;
    float lightPitchDefault = -1.0f;
    // 类别通用参数默认值
    // (register_type defaults={字段=值}, 任意子集) — applyTypeDefaults应用于
    // 面板滑条初值+恢复默认, rpcMakeEmitter应用于EmitterConfig(json显式
    // 字段仍获胜)。字段表见 applyDefDefault/applyDefDefaultCfg 两端同名映射。
    std::map<std::string, float> defDefaults;
    // 切出全屏(发射位置5→非5)时的参数声明表 — 字段名与emitters.update
    // 的EmitterConfig命名同源(lightDirStr/envAmbientCoef/sizeOverride/...);
    // 面板切换处理将声明值写入面板状态变量与重建后emitter。空表=未声明零变化。
    std::map<std::string, float> fsExitDefaults;
    // 切入全屏(发射位置非5→5)时的参数声明表 — 与fsExitDefaults完全
    // 对称(字段命名同源); 面板切换处理将声明值写入面板状态变量与重建后
    // emitter(后写获胜, 可覆盖光照置1默认)。空表=未声明零变化。
    std::map<std::string, float> fsEnterDefaults;
    std::vector<TypePanelParam> panel;  // 面板参数声明(可空=无专属滑条)
    // 注册者脚本路径(fcc.rpc 由 lua 宿主注入 _caller; 手动RPC注册为空) —
    // kill_types_by_src 按包目录前缀清场用(#2059: 扩展删除清粒子)
    std::string src;
    // mesh渲染深度模式(渲染线程消费): 0=默认(合并pass画家算法透明混合);
    // 1=不透明粒子(alpha≥0.5)走真深度通道(深度测试+写入, 粒子间像素级
    // 硬遮挡), 半透明粒子(alpha<0.5)仍走透明混合 — 同类型材质透明度
    // 自动分流, 零材质切换同步 (#2077: 排序键相等的静态布局粒子间
    // bitonic乱序遮挡错乱的通用修复, 先例=纸片Pass 1a01)
    int meshDepthMode = 0;
    // #2572R2: register_type时g_particleTextures未就绪(ParticleUI::init
    // 懒加载窗口)被暂存的tex_slot_dims声明 — [segOffset, w, h]逐槽;
    // replayPendingSlotDims()在纹理管理器就绪后重放并清空。
    std::vector<std::array<int, 3>> pendingSlotDims;
    // 隐藏标志(#2108): true=不出现在特效编辑面板类型按钮区(扩展内部
    // 使用的粒子类型, 如方块对抗的槽位/特效辅助类型); 类型本身完全
    // 功能可用(emit/持久化/按名复活/info rpc不受影响), 仅面板按钮过滤。
    // register_type {hidden=true} 提交。
    bool hidden = false;
    // 面板类型按钮插入锚(#2605): 内置类型id(如3=纸片) — 动态类型按钮
    // 不再恒追加在末尾, 而是插在该内置类型按钮之后(分类分组观感);
    // -1=未声明(追加在末尾, 原行为)。register_type {ui_after=3} 提交。
    int uiAfter = -1;
    // #2772 场景模型类型标记(model_to_particle设置): 该类型的3D模型渲染
    // 完全脱离mesh变体/图集粒子管线 — 资产在particle_scene_models
    // (gpu_scene查看器管线), 渲染走场景实例pass(vs/fs_scene_mesh)。
    bool sceneModel = false;
};

class ParticleRegistry {
public:
    static ParticleRegistry& instance();

    // ---- 动态类型注册(线程安全; 数据驱动) ----
    // name: 类型名(中文, i18n key)  behavior: 行为域别名(内置0-16, -1=自身语义)
    // variants: 变体域容量(1..kMaxVariantsPerType, 槽段自动分配)
    // defaultsFrom: 默认参数克隆源(内置类型id, -1=通用默认)
    // 返回 type id(≥ParticleType::Count); -1=失败(err 说明原因)
    int registerType(const std::string& name, int behavior, int variants,
                     int defaultsFrom, std::string& err);
    // 注销: 释放类型id+贴图槽段(变体元信息一并清除)
    bool unregisterType(int type);
    // 查询: 动态类型元信息快照(未注册返回空; 内置类型返回空) —
    // 返回shared_ptr<const TypeMeta>(元素不可变快照, 引用计数保活):
    // 调用方锁外读取零悬垂/零竞态(注销/COW写时复制后旧快照仍存活)
    std::shared_ptr<const TypeMeta> getTypeMeta(int type) const;
    // 按名字查动态类型id — sidecar槽位按名持久化/
    // 解析(selectedTypeName), 与会话注册序解耦; 未找到返回-1
    int typeByName(const std::string& name) const;
    // #2572R2: 动态类型注册原名(id→name, mesh库v4落盘name键用); 无=空串
    std::string typeName(int type) const;

    // #2572R2: 启动期持久分配器 — dyn_slots.txt v2(name键)恢复 name→槽段基址。
    // 必须最先加载(先于一切布局/atlas/mesh cache解析); 键=name(改名即数据迁移)。
    // 行格式 v2: <name> <base> <count> <w> <h> (name=注册原名UTF-8无空格;
    // base=持久分配槽段基址)。v1行格式(首列数字id键)=老数据拒收直删,
    // 本跑段集由注册事件链(declareDynSlotDims→savePersistedTxt)重建落盘。
    // 返回已恢复条目数。
    int loadPersisted();
    // 持久分配器查询: type name→槽段基址; 未恢复返回-1
    int persistedSlotBase(const std::string& name) const;
    // v2全量落盘(字母序规范化行序=确定性): 活跃段集 = 持久恢复段∪本会话动态段
    // (name可解析者; name→base单一事实源=name本身, base列仅为分配快照)。
    void savePersistedTxt();
    // 启动期布局查询: 已恢复持久段(name→{base,count,w,h}), initSlotDims应用
    struct PersistedSegView { int base; int count; int w; int h; };
    std::vector<PersistedSegView> persistedSegs() const;
    // 行为域别名(shader uBehaviorAlias 单源; 未注册=type 自身)
    int behaviorOf(int type) const;
    // 变体域结构上限(数据驱动) — 动态类型=TypeMeta.varCapacity;
    // 内置类型=16(变体0..15, 其中10..15经variantAtlasSlot映射动态域槽)。
    // rpc校验(emitter textureIndex/set_pixels/set_texture_fbx/slot_info/
    // set_mesh/set_mesh_fbx/select_variant)与mesh库构建统一查此表,
    // 零硬编码数量限制
    int variantCapacityOf(int type) const;
    // 全部动态类型id列表(UI 类型按钮/info rpc)
    std::vector<int> dynamicTypes() const;
    // #2572R2: mesh cache加载晚于插件registerType(懒加载时序: 插件注册
    // 13:47:32 vs ParticleUI::init→loadCache 13:47:33)时, pending动态条目
    // 错过注册取回点→永久滞留(fishtank "mesh library not ready"根因)。
    // mesh库init完成后调用: 对全部已注册types按键重放取回(命中重传GPU)。
    void replayPendingMeshes();
    // #2572R2: register_type早于ParticleUI::init(g_particleTextures未就绪)
    // 时tex_slot_dims声明被静默丢弃→法线槽dims永不落地(缩略图进程每跑一次
    // 就把落盘镜像打回无法线段)。纹理管理器就绪后调用: 暂存的逐槽dims
    // 重放declareDynSlotDims。
    void replayPendingSlotDims();
    // #2572R2: rpc层register_type收集的窗口期dims暂存(锁内写入TypeMeta)
    void storePendingSlotDims(int type, std::vector<std::array<int, 3>> dims);

    // 记录注册者脚本路径(register_type RPC 由 lua 宿主注入 _caller)
    void setTypeSrc(int type, const std::string& src);
    // 注册来源路径前缀匹配的类型列表(扩展包卸载按目录前缀清场)
    std::vector<int> typesBySrcPrefix(const std::string& prefix) const;

    // ---- 面板参数声明(通用API; register_type panel字段或
    // set_panel_params op 提交; 面板通用渲染, 未声明=空) ----
    void setPanelParams(int type, const std::vector<TypePanelParam>& pp);
    // 按值返回面板参数声明快照(锁内拷贝) — 旧引用返回锁外逃逸(#3311)
    std::vector<TypePanelParam> panelParamsOf(int type) const;

    // ---- 变体注册(线程安全) ----
    // slot<0 → 自动分配动态槽位(TEX_DYN_BASE..255); 返回实际槽位, -1=满/失败
    // translations: 可选 {lang: name} (ja_JP/fr_FR/de_DE/es_ES/en_US...)
    int defineVariant(int type, int slot, const std::string& id,
                      const std::string& cn, const std::string& en,
                      const std::map<std::string, std::string>& translations);

    // 名字查询(UI): type 的全部变体名(内置槽覆盖名优先, 动态槽位追加)
    // 返回变体总数; names[i] 为第 i 个变体(0基)的中文名(i18n key)
    int getVariantNames(int type, std::vector<std::string>& names) const;

    // 变体推荐最大粒子数(变体切换应用为粒数滑条; -1=未声明)
    int variantRecommendedCount(int type, int variantIdx) const;
    void setVariantRecommendedCount(int type, int variantIdx, int count);

    // 变体尺寸默认/滑条上限(变体切换应用默认; 面板大小
    // 滑条按变体取上限; -1=未声明)。register_variant {size=D, sizeMax=M}
    float variantSizeDefault(int type, int variantIdx) const;
    float variantSizeMax(int type, int variantIdx) const;
    void setVariantSizeRange(int type, int variantIdx,
                             float sizeDefault, float sizeMax);

    // 动态类型默认size覆盖 — 覆盖
    // defaultsFrom克隆的 TypeDefaults.params.sizeBase。三源同源一致:
    //   面板"大小"滑条初值(applyTypeDefaults paramSize_) +
    //   rpcMakeEmitter cfg.sizeOverride + 变体切换默认。
    // 仅动态类型有效(sizeBase>0 才接受); 返回false=类型不存在/非法值。
    bool setDefaultSizeBase(int type, float sizeBase);

    // 类别默认发射位置(applyTypeDefaults应用; 鱼缸=5全屏)
    bool setEmitModeDefault(int type, int emitMode);

    // 类别默认最大粒子数/光照角 — register_type count/
    // light_roll/light_pitch 提交; count<=0或角度域外拒绝(false)
    bool setCountDefault(int type, int count);
    bool setLightDefaults(int type, float rollDeg, float pitchDeg);
    // 类别通用参数默认值合并(register_type defaults={字段=值})
    bool setDefDefaults(int type, const std::map<std::string, float>& kv);
    // 切出全屏参数声明表合并(register_type fsExitDefaults={字段=值})
    bool setFsExitDefaults(int type, const std::map<std::string, float>& kv);
    // 切入全屏参数声明表合并(register_type fsEnterDefaults={字段=值})
    bool setFsEnterDefaults(int type, const std::map<std::string, float>& kv);
    // mesh渲染深度模式(仅动态类型; mode 0/1, 见TypeMeta::meshDepthMode) —
    // 变化时递增registry版本驱动shader uniform缓存(uTypeDepthMode)失效
    bool setMeshDepthMode(int type, int mode);
    // 类型mesh深度模式查询(内置/未注册=0)
    int meshDepthModeOf(int type) const;
    // #2412 水中密度(g/cm³相对水; 0=禁用) — register_type{density=}提交;
    // 变化时递增版本驱动 b1 uTypeDensity 缓存失效。域[0.05, 20]。
    bool setDensity(int type, float rho);
    // 密度查询(内置/未注册=0=禁用浮力)
    float densityOf(int type) const;
    // #12296 渲染尺寸缩放 — register_type{sizeScale=}提交(仅动态类型;
    // 域[0.05, 50]; 变化时递增版本驱动 TypeTables 缓存失效)
    bool setSizeScale(int type, float scale);
    // 尺寸缩放查询(内置/未注册=1.0恒等)
    float sizeScaleOf(int type) const;
    // 面板可见性(#2108): true=特效编辑面板不显示类型按钮(扩展内部类型);
    // 仅动态类型有效; 查询内置/未注册=false(可见)。功能零影响, 仅UI过滤。
    bool setTypeHidden(int type, bool hidden);
    bool isTypeHidden(int type) const;
    // 面板按钮插入锚(#2605): ui_after=内置类型id(-1=末尾追加);
    // 仅动态类型有效; 查询内置/未注册=-1
    bool setUIAfter(int type, int afterTypeId);
    int uiAfterOf(int type) const;
    // #2772 场景模型类型标记(model_to_particle设置/查询): 渲染pass按此
    // 分流到gpu_scene统一管线(详见TypeMeta::sceneModel)
    bool setSceneModel(int type, bool on);
    bool sceneModelOf(int type) const;


    // 参数存取
    bool getParams(int type, int variantIdx, VariantParams& out) const;
    void setParams(int type, int variantIdx, const VariantParams& p);
    // type 全部变体参数快照(GL 上传用, 主线程/owner线程; 容量=kMaxVariantsPerType)
    void snapshotParams(int type, VariantParams out[kMaxVariantsPerType]) const;

    // 内置纸片10变体默认参数(内置观感基准, 零回归)
    void initBuiltinPaperDefaults();

    bool hasCustomVariants(int type) const;

    // 变体域总数(供 cs_emit 随机发射域): max(内置默认数, 已注册变体数)
    // 内置: leaf=10, petal=12, rain=1, 其余有贴图域类型=10, 无域=1
    // 动态类型: = 已注册变体数(≥1; register_type 后未注册变体=0→emit无效域)
    int variantDomainCount(int type) const;

    // 注册表版本(注册/注销/变体定义时递增) — shader uniform缓存
    // (uTypeVariantCount等)按版本即时失效, 消除TTL滞后窗口(新注册类型
    // 的spawn被旧缓存0值静默拒生=批数据永久丢失)
    uint32_t version() const { return version_.load(std::memory_order_relaxed); }

private:
    ParticleRegistry() = default;
    mutable std::mutex mtx_;
    mutable std::atomic<uint32_t> version_{0};
    // [type][variantIdx] → 元信息; variantIdx = slot - typeTexBase(type)
    std::map<int, std::vector<VariantMeta>> variants_;
    std::map<int, std::vector<VariantParams>> params_;
    // 动态类型表(id ≥ ParticleType::Count) + 贴图槽段占用 —
    // 元素经shared_ptr持有(#3311锁逃逸修复): getTypeMeta返回的
    // shared_ptr<const TypeMeta>快照在注销/COW替换后仍保活; 全部字段
    // 写入走COW(锁内拷贝-改-替换), 禁止对已发布元素原地写
    std::map<int, std::shared_ptr<TypeMeta>> types_;
    bool slotUsed_[TEX_SLOT_CAPACITY] = {};  // 动态域[TEX_DYN_BASE, capacity)
    int firstFreeType_ = (int)ParticleType::Count;
    // #2572R2: 启动期持久分配器恢复态 — name→{段基址, count, w, h};
    // loadPersisted()填充(txt v2), registerType命中复用; 同名多段=多条目
    struct PersistedSeg { int base = -1; int count = 0; int w = 0; int h = 0; };
    std::multimap<std::string, PersistedSeg> persisted_;
    // 动态域连续空闲槽段分配(找不到返回-1)
    int allocSlotSegment(int count);
    void releaseSlotSegment(int base, int count);
    // #2572R2: 持久分配器命中查询(调用方持锁): name→段基址(容量匹配才采纳)
    int persistedBaseLocked(const std::string& name, int count);
    // #2572R2: 注册成功后按键取回pending mesh(mesh库name键条目); 命中重传GPU
    void tryApplyPendingMesh(const std::string& name, int type);
};

// 每类型贴图基址(variantIdx = texIdx - base; 无变体贴图域返回-1)
// 与 particle_textures.h TEX_* 常量严格一致 — VS/CS uTexBase[17] 单源
int particleTypeTexBase(int type);

// 纯色材质组(材质无贴图, 仅baseColorFactor)的合成键前缀 — model_list/m2p/导入
// 向导共用同一分组寻址(#2432): 键=<前缀><材质索引>, 反照率=1x1 baseColor槽
// (查看器fbx_player同源语义)。真实贴图名不会以此开头。
inline constexpr const char* kSolidKeyPrefix = "@mat:";

} // namespace particles

// rpc 域入口(定义在 particle_registry.cpp; 由 fcc_rpc.cpp 调用)
namespace fccrpc {
bool rpcParticle(const char* op, const nlohmann::json& args, nlohmann::json& out);
bool rpcFbx(const char* op, const nlohmann::json& args, nlohmann::json& out);
} // namespace fccrpc
