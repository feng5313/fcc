#pragma once
// ============================================================================
// particle_textures.h — 粒子系统纹理管理器
//
// 14种粒子类型 × 10变体 = 140种程序化贴图
// 每种变体具有完全不同的形态、颜色、大小
// ============================================================================
#include "procedural_textures.h"
#include "particle_system.h"
#include <cstdint>
#include <vector>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <queue>

namespace particles {

// === 纹理槽位布局 ===
// 树叶: 10种真实植物
// 花瓣: 12种真实花卉
// 其余类型: 各10种变体
// 静态效果: 6种

// 树叶变体 (0-9): 10种
static constexpr int TEX_LEAF_BASE   = 0;
static constexpr int TEX_LEAF_COUNT  = 10;
// 花瓣变体 (10-21): 12种
static constexpr int TEX_PETAL_BASE  = 10;
static constexpr int TEX_PETAL_COUNT = 12;
// 蒲公英家族变体 (22-31): 10种 (#2432 — 3蒲公英+3羽毛+3气球 + #2439肥皂泡)
// 22-24: 蒲公英=原generateDandelionVariant延用, 取原配置1(半球)/2(盘形)/3(扇形), 全带种子
// 25-27: 轻羽毛笔刷截面纹理; 28-30: 气球灰度高光(FS按hue上色); 31: 肥皂泡薄膜(#2439)
static constexpr int TEX_DAND_BASE   = 22;
static constexpr int TEX_DAND_COUNT  = 10;
// 纸片变体 (32-41): 10种
static constexpr int TEX_PAPER_BASE  = 32;
// 流光变体 (42-51): 10种
static constexpr int TEX_SPARK_BASE  = 42;
// 飞鸟翅膀变体 (52-61): 10种
// 0雀 1燕 2鹰 3雁 4鹤 5鸽群 6雀群 7雁群 8海鸥 9火烈鸟
static constexpr int TEX_FLY_BASE    = 52;
static constexpr int TEX_FLY_COUNT   = 10;
// 鱼群皮肤变体 (62-71): 5真实物种皮肤 + 5鱼群dup槽(generateFishSkinVariant)
static constexpr int TEX_FISH_BASE   = 62;
static constexpr int TEX_FISH_COUNT  = 10;
// 雨滴变体 (72-81): 10种
static constexpr int TEX_RAIN_BASE   = 72;
// 雪雹变体 (82-91): 雪flake/冰雹/陨石家族10变体
static constexpr int TEX_SNOWHAIL_BASE = 82;
// 旧闪电变体 (92-101): (#2919)独立类别删除(电离发光并入流光·电场sv7) —
// 槽段保留仅作旧档变体号迁移源标识, 运行时不再分配
static constexpr int TEX_LIGHT_BASE  = 92;
// 火焰变体 (102-111): 10种
static constexpr int TEX_FIRE_BASE   = 102;
// 云雾变体 (112-121): (#2641)云雾已并入烟雾(TEX_SMOKE_BASE) — 槽段保留仅作
// 旧档变体号迁移源标识, 运行时不再使用(体积特效无贴图, 11类型入口已归一化12)
static constexpr int TEX_CLOUDMIST_BASE = 112;
// 烟雾变体 (122-131): 10种 — sv0-4云组(白云/乌云/蒸气/雾气/毒气)+sv5-9烟组
// (热汽/酸雾/炊烟/黑烟/燃香), 云组变体texIdx∈[122,126]
static constexpr int TEX_SMOKE_BASE  = 122;
// 烟花变体 (132-141): 10种
static constexpr int TEX_FW_BASE     = 132;

// 静态效果贴图 (142+)
static constexpr int TEX_LASER   = 142;
static constexpr int TEX_INK     = 143;
static constexpr int TEX_WATER   = 144;
static constexpr int TEX_FROST   = 145;
static constexpr int TEX_CRACK   = 146;
static constexpr int TEX_PERLIN  = 147;

// 昆虫变体 (148-157): 10种
static constexpr int TEX_INSECT_BASE = 148;
static constexpr int TEX_INSECT_COUNT = 10;
// 0=闪蝶 1=凤蝶 2=粉蝶 3=斑蝶 4=蜜蜂 5=甲虫 6=蜻蜓 7=豆娘 8=炫彩发光蝶 9=小精灵

// Worley噪音纹理 (用于炫彩蝶流光UV动画)
static constexpr int TEX_WORLEY_FLOW = 158;
// 6张内嵌蝴蝶PNG原图, 由atlas打包 (不预拼mega-texture)
// 0 swallow_hind 1 swallow_fore 2 pierid_hind 3 pierid_fore 4 monarch_hind 5 monarch_fore
static constexpr int TEX_WING_PNG_BASE = 159;
static constexpr int TEX_WING_PNG_COUNT = 6;

// 炽热余烬 (165): 陨石拖尾/落地爆炸溅射专用 — 白热实心亮核+橙红主环+暗红边
// (slot51光斑白核σ0.045在≤10px quad内仅≈1px, 中环α0.28-0.53 additive后R<140不可见;
//  诊断: alive4=20-81颗spawn正常但orange仅1/47; slot51被小精灵isv9复用不可改)
static constexpr int TEX_EMBER = 165;
// 鱼眼贴图 (166): 方平面片+alpha-test圆形眼睛(琥珀虹膜+黑瞳+高光)
static constexpr int TEX_FISH_EYE = 166;

// 泡泡薄膜 (#2432): 微瑕疵/皂液浓度基础纹理(虹彩主色FS程序化, 纹理做alpha/厚度微扰)
static constexpr int TEX_BUBBLE = 167;

static constexpr int TEX_COUNT   = 168;

// ============================================================================
// 动态变体槽位 — 把固定槽数扩成可动态添加的容量
// 容量512(动态域167-511, 槽段分配器按需分配; 零硬编码槽位/数量)
// ============================================================================
static constexpr int TEX_SLOT_CAPACITY = 512;
static constexpr int TEX_DYN_BASE      = TEX_COUNT;   // 167

// 内置类型atlas槽域的内置变体数 — 花瓣12(槽10-21含梅花10/腊梅11),
// 其余有域类型10。variant<内置数=类型专属内置槽(如梅花20/腊梅21);
// 越过内置数=Lua动态变体位, 落共享动态域(锚定variant-10)。
static inline int builtinAtlasVariants(int base) {
    if (base == TEX_PETAL_BASE) return TEX_PETAL_COUNT;
    if (base == TEX_DAND_BASE) return TEX_DAND_COUNT;   // #2432蒲公英家族9变体
    return 10;
}
// 变体号→atlas槽映射 — 变体<内置数=类型域base+v(专属槽: 花瓣12,
// 其余10), 变体≥内置数=动态域TEX_DYN_BASE+v-10(128x128预排槽)。
// 动态变体位不能落在类型域base+v(其他类型内置槽): 如type6鱼base=62
// →72=雨滴槽TEX_RAIN_BASE, 73-81未定义0x0; register_variant
// 分配的动态变体位没有可用的atlas槽, set_pixels必然size mismatch;
// 故动态变体位统一映射到TEX_DYN_BASE动态域(专属槽, 零冲突)。
// 动态域类型(base≥TEX_DYN_BASE, 如registry register_type
// 分配的连续槽段)的槽=base+variant — 类型槽段完全由分配器数据驱动,
// 零硬编码。消费方: set_pixels/slot_info/uploadEmitterData/cs_emit/
// VS own-domain fvidx。
// 旁路采样槽(常驻需求) — 着色器按 isv/CS 写入的 typeColor.y 直接采样这些固定槽,
// 不经过发射器变体槽(collectAtlasSlots 只能推导变体槽)。按需上传门若把它们当
// "本帧没用到"永久跳过 → GPU atlas 恒零 → 蝴蝶翅膀 alpha=0 discard(不可见)、
// 余烬同理。槽量小(9×128²≈0.6MB), 常驻上传代价可忽略。
// 域=[TEX_WORLEY_FLOW(158), TEX_FISH_EYE(166)] = worley流光 + 6张蝴蝶翅膀PNG +
// 余烬 + 鱼眼。167(泡泡薄膜, #2439已并入轻飘物v9槽31)已废弃并被动态类型注册段
// 占用(base=167), 不属常驻域。
static inline bool isPinnedAuxSlot(int slot) {
    if (slot >= TEX_WORLEY_FLOW && slot <= TEX_FISH_EYE) return true;
    // 鱼皮肤10变体[62,72)常驻: 随机模式(uTypeVariantCount=1)粒子恒tex=62与
    // 锁变体需求槽(67)时序错位 — 早期随机出生的永生鱼(life≈∞不刷新)采样
    // 空槽→alpha=0全discard→r.jpg鱼群不显示根因(#3074实测)。10×128²≈0.64MB。
    if (slot >= TEX_FISH_BASE && slot < TEX_FISH_BASE + 10) return true;
    return false;
}

static inline int variantAtlasSlot(int base, int variant) {
    if (base >= TEX_DYN_BASE) return base + variant;
    if (variant < builtinAtlasVariants(base)) return base + variant;
    return TEX_DYN_BASE + (variant - 10);
}

// 真实植物名称表 (用于UI显示和测试)
struct VariantName { const char* cn; const char* en; };
extern const VariantName g_leafNames[10];
extern const VariantName g_petalNames[12];
extern const VariantName g_paperNames[10];  // 纸片10变体 (#2549)
extern const VariantName g_fishNames[10];  // 鱼群变体名
// (#2641)云雾并入烟雾: 合并后烟雾10变体(sv0-4云组白云/乌云/蒸气/雾气/毒气,
// sv5-9烟组热汽/酸雾/炊烟/黑烟/燃香) — g_cloudMistNames已删除
extern const VariantName g_smokeNames[10];
extern const VariantName g_snowHailNames[10];
// (#2919)闪电独立类别删除: g_lightningNames已删除(电离发光并入流光·电场sv7)
extern const VariantName g_fireNames[10];
extern const VariantName g_fireworkNames[10];
extern const VariantName g_insectNames[10];
extern const VariantName g_birdNames[10];
extern const VariantName g_sparkNames[10];
// 轻飘物家族10变体 (#2432): 3蒲公英(全带种子)+3轻羽毛+3形状气球 + (#2439)肥皂泡
extern const VariantName g_dandelionNames[10];

// 花瓣变体: 宽/长比 + 相对真实大小倍率 (基准≈茉莉)
float getPetalAspect(int variantIndex);   // 0..11
float getPetalSizeScale(int variantIndex); // 0..11, 乘以 TypeParams.sizeBase
float getBirdSizeBase(int variantIndex);   // 0..9, 飞鸟变体默认大小(像素)
int getBirdParticleCount(int variantIndex); // 0..9, 飞鸟变体默认最大粒子数
float getBirdFlapHz(int variantIndex);      // 0..9, 飞鸟变体默认扇翅频率(Hz)
float getBirdEmitRate(int variantIndex);    // 0..9, 飞鸟变体默认发射率(/秒); 鸟群=20
int getBirdEmitMode(int variantIndex);      // 0..9, 飞鸟变体默认发射位置; -1=公共默认(全图)
// 鱼群 per-variant 默认参数
float getFishSizeBase(int variantIndex);   // 0..9, 鱼变体默认大小(像素)
int getFishParticleCount(int variantIndex); // 0..9, 鱼变体默认最大粒子数
float getFishSwimHz(int variantIndex);      // 0..9, 鱼变体默认尾摆频率(Hz)
float getFishMouseAttract(int variantIndex); // 0..9, 鱼变体默认鼠标吸引(全类别统一-0.3)
float getFishEmitRate(int variantIndex);    // 0..9, 鱼变体默认发射率(/秒); 类型级默认16见applyTypeDefaults
void getPetalClassicColor(int variantIndex, float& hue, float& sat, float& lit);
void getSmokeClassicColor(int variantIndex, float& hue, float& sat, float& lit);  // (#2641)云雾并入后烟雾10变体色
void getFireworkClassicColor(int variantIndex, float& hue, float& sat, float& lit);
void getInsectClassicColor(int variantIndex, float& hue, float& sat, float& lit);
// 非树叶/花瓣: 各粒子类型经典默认色 (树叶/花瓣请用各自路径)
void getParticleClassicColor(ParticleType type, float& hue, float& sat, float& lit);

class ParticleTextureManager {
public:
    bool init();
    void shutdown();

    void regenerateSlot(int slot);
    void regenerateLeaf(float hue);
    void regeneratePetal(float hue1, float hue2);

    // 按需生成(异步): 将指定范围贴图加入后台生成队列, 不阻塞调用线程
    void ensureSlots(int baseSlot, int count);
    // 同步生成(仅测试代码使用): 阻塞直到所有贴图生成完成
    void ensureSlotsSync(int baseSlot, int count);
    // 处理待上传的贴图 (必须在GL上下文中调用): 拾取worker完成的纹理 + 上传GPU
    // #2269 maxSlots>0=分帧限量; #2654 maxBytes>0=本帧字节预算(大槽按行带流式
    // 上传, 未完成槽保留进度下帧续传), 0=不限。
    // #2654风主令·按需: maxSlots!=-1 的常规泵只上传**本帧真正被粒子采样的槽**
    // (setSlotNeedMask + 外部set_pixels显式请求), 未用到的槽留在pending不传;
    // maxSlots=-1(legacy全量, 安装warmup用)不受需求门限制。
    void flushPendingUploads(int maxSlots = -1, size_t maxBytes = 0);
    bool hasPendingAtlasUploads();       // #2269 分帧上传是否仍有剩余
                                         // (#2766 非const: 内锁asyncMutex_查队列)

    // 按需上传门 — 每帧由活跃发射器槽集重建(主线程, 廉价位图)
    void setSlotNeedMask(const std::vector<int>& slots);

    uint32_t getTextureHandle() const { return atlasTexture_; }
    // Perlin法线贴图纹理 (256x256, RGB=height/dhdx/dhdy)
    uint32_t getPerlinNormalTex() const { return perlinNormalTex_; }
    // F#2173 DX桥: atlas/perlin的D3D SRV(经setAtlasSrvDX/setPerlinNormalSrvDX
    // 挂到粒子系统t32/t36)。未创建返回nullptr。
    ID3D11ShaderResourceView* atlasSrvDX() const { return atlasSrvD_; }
    ID3D11ShaderResourceView* perlinSrvDX() const { return perlinSrvD_; }
    void ensurePerlinNormalTex();
    void requestPerlinNormalTexAsync();
    const float* getAtlasUVs() const { return atlasUVData_.data(); }
    // 槽→图集页号表(与getAtlasUVs同索引; sampler2DArray层号)
    const int* getAtlasPages() const { return atlasPageData_.data(); }
    // #2347: 无锁读atlas_在relayout替换窗口=悬空 → 走atlasMtx_
    int getAtlasCount() const {
        std::lock_guard<std::recursive_mutex> lk(atlasMtx_);
        return (int)atlas_.entries.size();
    }
    int getAtlasPageCount() const {
        std::lock_guard<std::recursive_mutex> lk(atlasMtx_);
        return atlas_.pageCount();
    }

    // === 动态域槽尺寸声明(槽尺寸禁硬编码) ===
    // register_type(tex_slot_w/h)数据驱动: 声明[name属主槽段起 segOffset 起
    // count 个槽]尺寸。#2572R2: name=稳定键(持久化dyn_slots.txt v2按name键控);
    // 段基址由registry持久分配器/会话注册表解析(内置段无name→拒绝=v1域守卫等价)。
    // 布局前=直接生效; 布局后变化=relayout全量重建。v1(id键)老数据启动期直清,
    // 本跑由声明链重建落盘(字母序规范化)。
    // 返回: true=生效(含relayout) false=参数越界/段不可解析
    bool declareDynSlotDims(const std::string& name, int segOffset, int count,
                            int w, int h);
    // relayout是否排队中(register_type/set_texture_fbx 重试判定用)
    bool isRelayoutPending() const { return relayoutPending_; }
    // owner线程立即执行排队的relayout(无排队=幂等零操作)。供注入路径同帧
    // 落定布局 — 启动收尾stage泵的帧不走flushPendingUploads, 跨帧等flush
    // 实测拖~300ms(布局就绪前的重活全部后移一帧以上)。
    void flushRelayoutNow();

    // === 纹理Cache系统 (预生成, 避免每次运行时生成) ===
    // Atlas纹理cache
    bool saveAtlasCache(const char* path);
    bool loadAtlasCache(const char* path);
    // 导出atlas大纹理为PNG — 贴图内容验证(CPU侧像素镜像直写)
    bool exportAtlasPNG(const char* path);
    // Perlin法线贴图cache (256x256 RGBA)
    bool savePerlinCache(const char* path);
    bool loadPerlinCache(const char* path);
    // 生成所有cache(包括perlin), 供 --gen-shader-cache 调用
    void generateAllTexCaches();

    // 测试接口: 读取atlas中指定slot的像素数据(RGBA)
    // w/h=slot尺寸, stride=atlas行宽(用于像素寻址: px[(y*stride+x)*4])
    // 返回null表示slot无效
    const uint8_t* getSlotPixels(int slot, int& w, int& h, int& stride) const;

    // === 动态变体支持 ===
    // 外部(Lua)自定义像素直接入异步上传队列(线程安全; 像素拷贝后返回)
    // w/h 必须与槽位布局一致(动态槽=128x128); GL线程 flushPendingUploads 上传
    bool setSlotPixelsAsync(int slot, const uint8_t* rgba, int w, int h);
    // slot 状态查询(rpc/info 用)
    bool slotGenerated(int slot) const;
    bool slotUploaded(int slot) const;
    void getSlotDim(int slot, int& w, int& h) const;

    // 上传管线诊断快照(rpc atlas_debug 用)
    struct AtlasDebugInfo {
        bool layoutReady = false;
        bool relayoutPending = false;
        uint32_t atlasTexture = 0;      // 0=GPU纹理不存在(上传泵跳过)
        int pageW = 0, pageH = 0, pageN = 0;
        int pendingUploadStart = -1, pendingUploadEnd = -1;
        int completedQueued = 0;        // completedTextures_ 积压数
        int workerPending = 0;          // worker待生成队列
        int genCount = 0, uploadedCount = 0;  // 全容量统计
    };
    AtlasDebugInfo atlasDebugSnapshot();

    // === 外部来源贴图直传槽位 — atlas原生支持任意RGBA来源 ===
    // fbx贴图/文件/网络等外部RGBA进入atlas的统一入口: 自动 box-filter 缩放
    // (image_transform resizeRGBA, 预乘alpha加权缩小)至槽位尺寸后走
    // setSlotPixelsAsync 异步上传。尺寸已一致时零拷贝缩放直通。
    // 返回false=槽无效/管理器未就绪/缩放失败。
    bool setSlotFromRGBA(int slot, const uint8_t* rgba, int w, int h);

private:
    ptex::TextureAtlas atlas_;          // 分页图集(pages[]统一尺寸)
    // #2347 atlas_全量互斥 — 粒子init线程(main_dx11.cpp异步init的std::thread)
    // loadAtlasCache fread期间, owner线程flushPendingUploads→relayout→
    // computeLayout整体替换atlas_(旧pages释放) → fread写悬空pg → C0000005。
    // 所有访问atlas_(entries/pages)的函数全程持锁; 锁序不变量:
    // atlasMtx_外层→asyncMutex_内层, 禁止反向嵌套。
    mutable std::recursive_mutex atlasMtx_;
    std::vector<float> atlasUVData_;
    std::vector<int> atlasPageData_;    // 槽→页号(与atlasUVData_同索引)
    uint32_t atlasTexture_ = 0;         // GL_TEXTURE_2D_ARRAY单纹理(层=页)
                                        // DX域: 非0=已创建标志(mask纹理同款约定)
    // GPU atlas纹理懒创建 — 仅GL owner线程(flushPendingUploads/
    // relayout); computeLayout保持零GL调用(任意线程安全语义)
    void ensureAtlasGPU();
    uint32_t perlinNormalTex_ = 0; // Perlin法线贴图纹理 (256x256); DX域=非0标志
    // F#2173 DX域资源: atlas=Texture2DArray(层=页, MIP全链+GenerateMips,
    // 与GL版glGenerateMipmap视觉同构); perlin=Texture2D。SRV挂粒子系统桥位。
    ID3D11Texture2D* atlasTexD_ = nullptr;
    ID3D11ShaderResourceView* atlasSrvD_ = nullptr;
    ID3D11Texture2D* perlinTexD_ = nullptr;
    ID3D11ShaderResourceView* perlinSrvD_ = nullptr;
    void releaseAtlasGPU_DX();
    void ensureAtlasGPU_DX();          // DEFAULT堆2D_ARRAY+SRV(MISC_GENERATE_MIPS)
    void ensurePerlinTexDX(int w, int h);  // 懒建2D+SRV
    void uploadPerlinDataDX(const uint8_t* rgba, int w, int h);
    int maxTexDim_ = 8192;              // 硬件GL_MAX_TEXTURE_SIZE(init查询)
    bool relayoutPending_ = false;      // 声明变化→owner线程relayout排队
    bool initialized_ = false;
    bool layoutReady_ = false;       // atlas布局是否已计算
    // 数组容量 167内置+89动态 = TEX_SLOT_CAPACITY(256)
    bool slotGenerated_[TEX_SLOT_CAPACITY] = {}; // 每个slot是否已生成像素(已拷贝到atlas CPU缓冲)
    bool slotUploaded_[TEX_SLOT_CAPACITY] = {};  // 每个slot是否已上传GPU
    // #2654 行带流式上传进度: 已上传到槽内第几行(相对槽region顶部); 槽重新
    // 排队/relayout时清零。整槽完成才置 slotUploaded_。
    int slotUploadRow_[TEX_SLOT_CAPACITY] = {};
    // #2654风主令·按需上传门: 本帧粒子采样槽集(位图) + 外部显式请求槽
    // (set_pixels/setSlotFromRGBA 提交过像素的槽, 上传前保持请求态)。
    uint64_t slotNeedMask_[TEX_SLOT_CAPACITY / 64] = {};
    bool slotRequested_[TEX_SLOT_CAPACITY] = {};
    bool slotNeeded(int slot) const {
        if (slot < 0 || slot >= TEX_SLOT_CAPACITY) return false;
        if (slotRequested_[slot]) return true;
        if (isPinnedAuxSlot(slot)) return true;   // 旁路采样槽常驻(蝴蝶翅膀PNG等)
        return (slotNeedMask_[slot / 64] >> (slot % 64)) & 1ull;
    }
    int pendingUploadStart_ = TEX_SLOT_CAPACITY; // 待上传范围起始
    int pendingUploadEnd_ = 0;           // 待上传范围结束

    // === 异步纹理生成 (后台worker线程) ===
    std::thread workerThread_;
    std::mutex asyncMutex_;
    std::condition_variable asyncCV_;
    std::queue<int> pendingSlots_;       // 等待生成的slot队列
    bool slotQueued_[TEX_SLOT_CAPACITY] = {};    // 标记slot已入队(防止重复入队)
    std::vector<std::pair<int, ptex::Texture>> completedTextures_; // worker完成的纹理
    std::atomic<bool> shutdownFlag_{false};
    bool workerStarted_ = false;

    // === Perlin 独立纹理异步生成 (防首次cache缺失卡主线程) ===
    // 状态: 0=未请求 1=后台生成中 2=CPU数据就绪(待GL上传) 3=已就绪(GPU)
    int perlinState_ = 0;
    ptex::Texture perlinPending_;   // worker产出的CPU像素 (等主线程GL上传)
    bool perlinSaved_ = false;      // 本次会话是否已把perlin cache写盘(自愈)

    void startWorker();
    void workerLoop();
    void uploadPendingIndependents(size_t maxBytes = 0); // 主线程GL上下文拾取/上传perlin(#2654预算内才传)

    void computeLayout();            // 只计算atlas布局(UV/页号), 不生成像素
    // 布局UV/页号表推送主+FS粒子系统(computeLayout末尾单点调用;
    // 防上传幂等跳过后FS系统持有陈旧表导致全屏鱼缸采错槽)
    void pushAtlasTablesToSystems();
    void relayout(bool skipTrial = false);   // 布局重开(声明变化; CPU侧标志清零, GPU纹理待owner删)
    void generateSlotPixels(int slot, ptex::Texture& out); // 生成单个slot的像素
    void uploadSlotToGPU(int slot, const ptex::Texture& tex); // 上传单个slot到GPU atlas
    void generateAll();              // 生成全部(仅测试用)
    void uploadToGPU();              // 上传全部
};

extern ParticleTextureManager* g_particleTextures;

// 每帧图集上传泵统一入口 (#2654): 媒体前台期按小预算流式推进(不抢主线程帧
// 时间/驱动带宽)，非媒体期64槽快传。管理器未就绪=零操作。
void flushAtlasUploadsForFrame();

bool initParticleTextures();
void shutdownParticleTextures();
bool saveAtlasCache(const char* path);
// 生成所有纹理cache (atlas+perlin), 供 --gen-shader-cache 调用
bool saveAllTextureCaches(const char* dir);

} // namespace particles