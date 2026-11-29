// ============================================================================
// particle_artifacts.cpp — 器物粒子类型注册与资产装载 (#2605)
// 注册链见 particle_artifacts.h 头注。失败判定契约与导入直调一致:
// rpcParticle错误只写error字段(成功不写ok); owner路由未就绪=可重试。
// ============================================================================
#include "particle_artifacts.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>  // SetThreadPriority(后台worker降优先级)
#endif

#include "../log.h"
#include "particle_mesh.h"
#include "particle_registry.h"
#include "particle_textures.h"
#include "particle_ui.h"   // particleRunOnOwner(owner路由)

namespace particles {
namespace {

constexpr const char *kTypeName = "\u5668\u7269";   // "器物" UTF-8
constexpr float kTypeDensity = 0.5f;   // 类型级密度(门控+面板默认; 风主
                                       // #12349: 默认0.5=漂浮水面, 变体
                                       // user.x同值, 滑条可调>1下沉)
constexpr float kDefSize = 10.0f;      // 随机模式默认大小(变体切换按声明覆盖; 风主令统一10)
constexpr const char *kDensityTip =
    "\u6c34\u4e2d\u5bc6\u5ea6(\u6d6e\u529b\u4ea4\u4e92): <1\u4e0a\u6d6e "
    "=1\u60ac\u6d6e >1\u4e0b\u6c89; \u62d6\u52a8\u5373\u65f6\u751f\u6548";

// 10变体声明表: 名称(en + 4语言) / 尺寸默认·上限 / 推荐粒数
// 尺寸按真实物体相对比例(网球6.7cm ↔ 油桶88cm ≈ 1:13);
// 大件4变体(木箱/宝箱/油桶/橡木桶)默认5.0(风主#14814), 其余10.0
// sizeMax统一100.0(风主#12349: 滑条范围0~100, pSliderFloat箭头微调
// 步进=(max-min)*0.001=0.1); 密度默认统一0.5(风主#12290/#12349)
// 随机模式尺寸单源(风主#12506令: 完全去除随机大小, 固定用变体默认大小;
// #12548令: 发射不随机改变大小 — 原#12506大型器物×0.66系数一并去除):
// size=变体默认大小(→ set_params shape.x, cs_emit随机分支直读×sizeScale);
// 锁定变体/摆放钉定走面板精确值不受影响
struct ArtDef {
    const char *cn, *en, *ja, *fr, *de, *es;
    float density;    // 默认水中密度(g/cm³): 0.5=漂浮(风主令), 滑条可调
    float size, sizeMax;
    int count;
};
const ArtDef kArts[10] = {
    {"\u5564\u9152\u74f6", "Beer Bottle", "\u30d3\u30fc\u30eb\u74f6",
     "Bouteille de bi\u00e8re", "Bierflasche", "Botella de cerveza",
       0.50f, 10.0f, 100.0f, 12},     // 啤酒瓶
    {"\u6613\u62c9\u7f50", "Beverage Can", "\u7f36\u98f2\u6599",
     "Canette", "Getr\u00e4nkedose", "Lata de bebida",
       0.50f, 10.0f, 100.0f, 16},     // 易拉罐
    {"\u74f7\u82b1\u74f6", "Porcelain Vase", "\u78c1\u5668\u306e\u82b1\u74f6",
     "Vase en porcelaine", "Porzellanvase", "Jarr\u00f3n de porcelana",
       0.50f, 10.0f, 100.0f, 8},     // 瓷花瓶
    {"\u74e6\u7f50", "Clay Pot", "\u7d20\u713c\u304d\u306e\u58fa",
     "Pot en terre cuite", "Tonkrug", "Vasija de barro",
       0.50f, 10.0f, 100.0f, 8},     // 瓦罐
    {"\u6728\u7bb1", "Wooden Crate", "\u6728\u7bb1",
     "Caisse en bois", "Holzkiste", "Caja de madera",
       0.20f, 5.0f, 100.0f, 6},     // 木箱(风主#12355: 0.2高浮; #14814大小默认5)
    {"\u5b9d\u7bb1", "Treasure Chest", "\u5b9d\u7bb1",
     "Coffre au tr\u00e9sor", "Schatzkiste", "Cofre del tesoro",
       0.50f, 5.0f, 100.0f, 6},    // 宝箱(#14814: 大小默认5)
    {"\u6cb9\u6876", "Oil Drum", "\u30bf\u30f3\u30af\u307e\u305f\u306f\u6cb9\u7f36",
     "Baril de p\u00e9trole", "\u00d6lfass", "Barril de petr\u00f3leo",
       0.05f, 5.0f, 100.0f, 5},    // 油桶(风主#12355: 0.05高浮; #14814大小默认5)
    {"\u6a61\u6728\u6876", "Oak Barrel", "\u30aa\u30fc\u30af\u6a3d",
     "Tonneau en ch\u00eane", "Eichenfass", "Barrica de roble",
       0.20f, 5.0f, 100.0f, 5},    // 橡木桶(风主#12355: 0.2高浮; #14814大小默认5)
    {"\u8db3\u7403", "Soccer Ball", "\u30b5\u30c3\u30ab\u30fc\u30dc\u30fc\u30eb",
     "Ballon de football", "Fu\u00dfball", "Bal\u00f3n de f\u00fatbol",
       0.05f, 10.0f, 100.0f, 10},    // 足球(风主#12355: 0.05高浮)
    {"\u7f51\u7403", "Tennis Ball", "\u30c6\u30cb\u30b9\u30dc\u30fc\u30eb",
     "Balle de tennis", "Tennisball", "Pelota de tenis",
       0.05f, 10.0f, 100.0f, 20},     // 网球(风主#12355: 0.05高浮)
};

// 碎片材质映射(器物变体→碎片变体): 0木 1金属 2玻璃 3瓷 4陶 5球皮
// 啤酒瓶→玻璃 易拉罐→金属 瓷花瓶→瓷 瓦罐→陶 木箱→木 宝箱→木
// 油桶→金属 橡木桶→木 足球→球皮 网球→球皮
const int kShardMat[10] = {2, 1, 3, 4, 0, 0, 1, 0, 5, 5};

// #12359 真实尺寸比例(风主令: 模型比例符合现实尺寸; 默认大小小件10/大件5(#14814)):
// 各器物真实高度/直径(米), 锚=啤酒瓶0.24m(1.0) → size=10时各器物像素
// 尺寸正比真实物体。发射时cs_emit按变体user.w乘算(碎片继承母体size
// 自动同比例; 物理半径/浮沉过渡带/水波半径全链同步)。
const float kArtRealH[10] = {   // 真实高度m
    0.24f, 0.115f, 0.30f, 0.25f, 0.50f,
    0.42f, 0.88f, 0.86f, 0.22f, 0.067f};
const float kRealScale[10] = {  // 锚=啤酒瓶
    1.00f, 0.479f, 1.25f, 1.042f, 2.083f,
    1.75f, 3.667f, 3.583f, 0.917f, 0.279f};

// 碎片变体声明: 真实材质密度(木/球皮浮, 金属/玻璃/瓷/陶沉)
struct ShardDef {
    const char *cn, *en, *ja, *fr, *de, *es;
    float density;
};
const ShardDef kShards[6] = {
    {"\u6728\u788e\u7247", "Wood Shard",
     "\u6728\u306e\u7834\u7247", "\u00c9clat de bois", "Holzsplitter",
     "Fragmento de madera", 0.20f},   // 木箱/宝箱/橡木桶碎片(风主#12355: 0.2)
    {"\u91d1\u5c5e\u788e\u7247", "Metal Shard",
     "\u91d1\u5c5e\u7247", "\u00c9clat de m\u00e9tal", "Metallsplitter",
     "Fragmento de metal", 2.70f},
    {"\u73bb\u7483\u788e\u7247", "Glass Shard",
     "\u30ac\u30e9\u30b9\u7247", "\u00c9clat de verre", "Glas Splitter",
     "Fragmento de vidrio", 2.50f},
    {"\u74f7\u788e\u7247", "Porcelain Shard",
     "\u78c1\u5668\u7247", "\u00c9clat de porcelaine", "Porzellansplitter",
     "Fragmento de porcelana", 2.40f},
    {"\u9676\u788e\u7247", "Pottery Shard",
     "\u9676\u5668\u7244", "\u00c9clat de terre cuite", "Tonscherbe",
     "Fragmento de cer\u00e1mica", 1.90f},
    {"\u7403\u76ae\u788e\u7247", "Ball Skin Shard",
     "\u30dc\u30fc\u30eb\u306e\u76ae", "\u00c9clat de ballon", "Ballfragment",
     "Fragmento de pelota", 0.30f},
};

// 器物varParams user.y碎裂哨兵基数: 100+碎片类型id(100..163安全区,
// lua user自由通道常规物理值<64零冲突; c2碎裂门控判[100,164))
constexpr float kShardSentinelBase = 100.0f;

std::mutex s_mtx;
int s_type = -1;      // 器物注册成功id(-1=未注册)
int s_shardType = -1; // 碎片类型id(-1=未注册)
int s_normalType = -1;// #2662 器物法线贴图隐藏类型id(-1=未注册/降级); 仅worker线程读写
int s_phase = 0;      // 0=待注册 1=类型+变体已注册(待资产) 2=完成
int s_skip = 0;       // 重试帧间隔

// (#2654) 资产链后台worker: 注册+资产生成全是CPU重活(程序化网格生成/切割×10、
// 纹理生成×10、setSlotFromRGBA×70、morph差值×4、set_params RPC×130)——曾在
// 主线程同步执行, Z6c场景init期实测单帧469ms冻结(presFps=12)。移入后台线程
// (BELOW_NORMAL, 低于渲染/解码): rpcParticle并发安全、setSlotFromRGBA线程安全
// (动态槽直传)、GPU提交经particleRunOnOwner owner路由回主线程。视频播放期的
// 卡顿尖峰实测归属=主线程物化付账(ptex图集大槽上传+mesh库VB/morph重建), 由
// media_gate.h闸口让路/按字节预算流式消化, 本worker只产CPU数据。
std::atomic<bool> s_bgRunning{false};
std::thread s_bgWorker;

// ---- 阶段1a: 器物register_type + register_variant×10 + set_params×10 ----
// user.x=密度(0.5默认) user.y=100+碎片类型id(碎裂哨兵) user.z=材质碎片变体
// (#2662死亡螺旋教训: 法线类型注册不在本链 — 注册链任何失败会阻塞整个
// 器物资产链导致器物全灭, 法线注册已挪到runAssets开头且失败仅降级)
bool runRegistration(int &typeOut, int &shardOut, std::string &err) {
    nlohmann::json out;
    nlohmann::json rt = {
        {"name", kTypeName},
        {"name_en", "Artifacts"},
        {"behavior", 18},              // 静态mesh域(通用3D模型渲染)
        {"variants", 10},
        {"defaultsFrom", -1},
        {"tex_slot_w", 256}, {"tex_slot_h", 256},
        {"density", kTypeDensity},     // 门控: c2/b2浮力块+VS水下折射
        {"size", kDefSize},
        {"sizeScale", 5.0f},           // #12296 归一化: 面板10≈50px@1080
                                       // (#2594轻飘物×5同族口径; 导入模型1.0)
        {"hidden", false},
        {"ui_after", 3},               // 面板按钮插在纸片(枚举3)之后
        {"panel", nlohmann::json::array({nlohmann::json{
             {"param", "vfxA"},
             {"label", "\u5bc6\u5ea6(g/cm\u00b3)"},
             {"min", 0.05}, {"max", 20.0},
             {"fmt", "%.2f g/cm\u00b3"}, {"default", kTypeDensity},
             {"tip", kDensityTip}},
             nlohmann::json{
             {"param", "vfxB"},
             {"label", "\u7834\u635f"},
             {"min", 0.0}, {"max", 1.0},
             {"fmt", "%.2f"}, {"default", 0.0},
             {"tip",
              "\u7834\u635f\u7a0b\u5ea6: 0=\u5b8c\u597d; \u589e\u5927\u51fa"
              "\u73b0\u88c2\u7eb9/\u5265\u843d/\u7834\u53e3, \u5b9e\u65f6"
              "\u751f\u6548"}}})},
         {"defaults", nlohmann::json{{"life", 10.0f},   // #12506 风主令: 随机模式寿命10秒
                                     {"emitRate", 5.0f}, // #12506 风主令: 发射率默认5/秒
                                     {"speed", 0.0f},   // 纯重力下落
                                    // #12364 质量10(风主令): 实体器物刚体
                                    // 质量(重物快落少受风); 碎片经emId归属
                                    // 继承同质量
                                    {"mass", 10.0f},
                                     // #2902风主令: 风感度统一0~2线性默认
                                     // 1.0(覆盖旧#12363的0.05; wf=1=当前
                                     // 观感, 器物刚体受风小可自行调低);
                                     // 键映射面板paramWindFactor_+emitter
                                     // override双链
                                     {"windFactorOverride", 1.0f},
                                    // #12365 微风/声浪系数默认1000(风主令):
                                    // 面板breezeScale_/airwaveScale_+emitter
                                    // 双链(滑条0~80000/0~30000域内); 碎片
                                    // behavior域聚合(ti=behaviorOf)同槽继承
                                    {"breezeScale", 1000.0f},
                                    {"airwaveScale", 1000.0f},
                                     // 材质默认(风主#12286): 法线贴图开(纹理
                                     // 细节丰富, PBR分支), 各向异性类型级关
                                     // (随机模式混变体; 指定变体经面板
                                     // applyAnisoDefaults按变体开启)
                                     // #2662风主#12541: 结构化法线贴图重做,
                                     // 默认强度0.3→0.55(凹凸感可见)
                                     {"normalMapEnabled", 1},
                                     {"normalStrength", 0.55f},
                                     {"anisoStrength", 0.0f}}},
        {"count", 30},    // #12506 风主令: 随机模式最大粒子数默认30(画面密度上限)
                          // — #12366旧800是配额余量(rate×寿命30远超24致"发射率
                          // 与实际对不上"); 现rate5×life10=50在途, 30即显式密度钳
        {"light_roll", 90}, {"light_pitch", 15},
        {"emit_mode", 1},              // 顶部下落(落水浮沉观感完整)
        {"_caller", "builtin:artifacts"}};
    fccrpc::rpcParticle("register_type", rt, out);
    if (out.contains("error")) {
        err = out.value("error", std::string());
        return false;
    }
    int ty = out.value("type", -1);
    if (ty < 0) { err = "register_type: no type id"; return false; }

    // 真深度pass(#2605风主: 法线/深度观感根治, 参照#2600气球修复): 器物=
    // 不透明封闭实体(alpha=1), set_mesh_depth_mode=1 → Pass1a00c LEQUAL硬
    // 遮挡 — 透明合并pass无深度测试时同mesh背面片元后画覆盖正面(观感=法线
    // 反转/碎片感)。碎片类型不设(开放薄壳/半透, 与蒲公英/羽毛同语义)。
    out = nlohmann::json::object();
    fccrpc::rpcParticle("set_mesh_depth_mode",
                        {{"type", ty}, {"mode", 1}, {"_caller", "builtin:artifacts"}},
                        out);
    if (out.contains("error")) {
        err = "set_mesh_depth_mode: " + out.value("error", std::string());
        return false;
    }

    for (int i = 0; i < 10; i++) {
        const ArtDef &d = kArts[i];
        nlohmann::json rv = {
            {"type", ty},
            {"id", std::string("artifact_") + std::to_string(i + 1)},
            {"cn", d.cn}, {"en", d.en},
            // #12366: 变体count=默认maxParticles — 同类型级800(旧6~20
            // 变体配额把发射率钳死; 数量仍可面板/发射率自由调节)
            {"count", 800},
            {"size", d.size}, {"sizeMax", d.sizeMax},
            {"translations", nlohmann::json{
                {"ja_JP", d.ja}, {"fr_FR", d.fr},
                {"de_DE", d.de}, {"es_ES", d.es}}}};
        out = nlohmann::json::object();
        fccrpc::rpcParticle("register_variant", rv, out);
        if (out.contains("error")) {
            err = out.value("error", std::string());
            return false;
        }
    }

    // ---- B. 碎片类型(内部hidden): 碎裂spawn的目标类型(#12304: 每碎片=
    // 母体器物mesh自动切割的独立piece) — 60变体=10器物×6piece,
    // texIdx=fragBase+artVar*6+piece; 密度=器物材质(kShardMat映射) ----
    nlohmann::json rtSh = {
        {"name", "\u5668\u7269\u788e\u7247"},   // "器物碎片"
        {"name_en", "Artifact Shards"},
        {"behavior", 18},              // 同mesh域(浮沉/落地/光照全链复用)
        {"variants", 60},
        {"defaultsFrom", -1},
        {"tex_slot_w", 256}, {"tex_slot_h", 256},
        {"density", 0.5f},             // 门控: 启用块体浮力(变体user.x真实值)
        {"size", 10.0f},
        {"hidden", true},              // 内部类型: 无面板按钮(#2108语义)
        {"defaults", nlohmann::json{{"life", 10.0f},
                                    {"speed", 0.0f},
                                    {"mass", 10.0f},   // #12364 质量10(风主令)
                                    {"normalMapEnabled", 1},
                                    {"normalStrength", 0.55f}}},
        {"light_roll", 90}, {"light_pitch", 15},
        {"_caller", "builtin:artifact_shards"}};
    fccrpc::rpcParticle("register_type", rtSh, out);
    if (out.contains("error")) {
        err = out["error"];
        return false;
    }
    int tySh = out.value("type", -1);
    if (tySh < 0) { err = "shard register_type: no type id"; return false; }

    for (int v60 = 0; v60 < 60; v60++) {
        const int artV = v60 / 6;              // 器物变体0..9
        const int pieceN = v60 % 6;            // piece 0..5
        const ShardDef &sd = kShards[kShardMat[artV]];
        // 名称: "瓷碎片·花瓶2"(内部类型, 面板hidden不显示)
        nlohmann::json rv = {
            {"type", tySh},
            {"id", std::string("shard_") + std::to_string(v60 + 1)},
            {"cn", std::string(sd.cn) + "\u00b7"
                 + kArts[artV].cn + std::to_string(pieceN + 1)},
            {"en", std::string(sd.en) + " "
                 + kArts[artV].en + " #" + std::to_string(pieceN + 1)},
            {"count", 6},
            {"size", 10.0f}, {"sizeMax", 60.0f},
            {"translations", nlohmann::json{
                {"ja_JP", sd.ja}, {"fr_FR", sd.fr},
                {"de_DE", sd.de}, {"es_ES", sd.es}}}};
        out = nlohmann::json::object();
        fccrpc::rpcParticle("register_variant", rv, out);
        if (out.contains("error")) {
            err = out["error"];
            return false;
        }
        // 碎片材质真实密度(per-器物材质): 木0.45/球皮0.30浮,
        // 金属2.7/玻璃2.5/瓷2.4/陶1.9沉
        nlohmann::json sp = {
            {"type", tySh}, {"variant", v60},
            {"user", nlohmann::json::array(
                {sd.density, 0.0f, 0.0f, 0.0f})}};
        out = nlohmann::json::object();
        fccrpc::rpcParticle("set_params", sp, out);
        if (out.contains("error")) {
            err = out["error"];
            return false;
        }
    }

    // ---- C. 器物per-variant user回填: 密度+碎裂哨兵(user.y=100+碎片类型
    // id, c2门控[100,164))+材质碎片变体(user.z)+真实比例(user.w=kRealScale
    // #12366: mesh顶点已烘焙该比例, user.w仅供VS破损块piece位移∝比例,
    // 发射/钉定链不再乘算) ----
    // shape.x=变体默认大小(#12506/#12548风主令: 随机模式完全去除大小随机,
    // 固定用变体默认大小 — cs_emit随机分支直读shape.x×sizeScale写posSize.w,
    // 不乘任何系数); shape.z恒1.0(旧#12506系数0.66已废除, 字段保留占位)
    for (int i = 0; i < 10; i++) {
        nlohmann::json sp = {
            {"type", ty}, {"variant", i},
            {"shape", nlohmann::json::array(
                {kArts[i].size, 1.0f, 1.0f, 0.0f})},
            {"user", nlohmann::json::array(
                {kArts[i].density,
                 kShardSentinelBase + (float)tySh,
                 (float)kShardMat[i], kRealScale[i]})}};
        out = nlohmann::json::object();
        fccrpc::rpcParticle("set_params", sp, out);
        if (out.contains("error")) {
            err = out.value("error", std::string());
            return false;
        }
    }
    // FS第二系统变体参数副本 — 其initVariantParamsFromRegistry快照早于本
    // 注册(shape全1=系数丢失), 注册完成后显式补推(与setMorphData双系统同口径)
    particleRunOnOwner([ty, tySh]() {
        for (int i = 0; i < 10; i++) {
            float shape[4] = {kArts[i].size, 1.0f, 1.0f, 0.0f};
            float user[4] = {kArts[i].density,
                             kShardSentinelBase + (float)tySh,
                             (float)kShardMat[i], kRealScale[i]};
            if (g_particleSystem)
                g_particleSystem->setVariantParams(
                    ty, i, shape, nullptr, nullptr, user);
            if (g_particleSystemFS)
                g_particleSystemFS->setVariantParams(
                    ty, i, shape, nullptr, nullptr, user);
        }
    });
    typeOut = ty;
    shardOut = tySh;
    return true;
}

// ---- #2662: 器物法线贴图隐藏类型注册(10槽=atlas专用结构化法线图; 不发射
// 粒子, 仅提供槽段; albedo槽→法线槽链接表由runAssets尾部回填)。
// 死亡螺旋教训(#12546): 法线注册曾放runRegistration, 一次失败即阻塞整个
// 器物资产链→器物全灭 — 本函数任何失败仅dbgPrint降级(s_normalType保持-1,
// FS回退perlin路径), 器物本体照常生成显示; register_type同名幂等+
// defineVariant同id幂等, runAssets重试时重复注册安全复用原槽 ----
static int registerNormalType(std::string &err) {
    nlohmann::json out;
    nlohmann::json rtN = {
        {"name", "\u5668\u7269\u6cd5\u7ebf"},   // "器物法线"
        {"name_en", "Artifact Normals"},
        {"behavior", 18},
        {"variants", 10},
        {"defaultsFrom", -1},
        {"tex_slot_w", 256}, {"tex_slot_h", 256},
        {"density", 0.5f},
        {"size", 10.0f},
        {"sizeScale", 5.0f},
        {"hidden", true},
        {"defaults", nlohmann::json{{"life", 10.0f},
                                    {"speed", 0.0f}}},
        {"count", 1},
        {"_caller", "builtin:artifact_normals"}};
    fccrpc::rpcParticle("register_type", rtN, out);
    if (out.contains("error")) {
        err = out["error"];
        return -1;
    }
    int tyN = out.value("type", -1);
    if (tyN < 0) {
        err = "no type id";
        return -1;
    }
    for (int i = 0; i < 10; i++) {
        nlohmann::json rvN = {
            {"type", tyN},
            {"id", std::string("artifact_normal_") + std::to_string(i + 1)},
            {"cn", kArts[i].cn}, {"en", kArts[i].en}};
        out = nlohmann::json::object();
        fccrpc::rpcParticle("register_variant", rvN, out);
        if (out.contains("error")) {
            err = out["error"];
            return -1;
        }
    }
    return tyN;
}

// ---- 阶段2: mesh变体表提交(owner) + 纹理直传(器物+碎片) ----
// #12304: 器物mesh=切割器whole流(piece编码, VS位移/缺片解码);
// 碎片mesh=60变体(10器物×6piece, 含断面cap+质心化)
bool runAssets(int type, int shardType, std::string &err) {
    // 法线类型注册(降级语义, 见registerNormalType注释)
    if (s_normalType < 0) {
        std::string nerr;
        int tyN = registerNormalType(nerr);
        if (tyN >= 0) {
            s_normalType = tyN;   // 仅worker线程读写(见s_normalType声明)
            dbgPrint("[artifacts] normals type=%d registered\n", tyN);
        } else {
            dbgPrint("[artifacts] normal register degrade: %s\n",
                     nerr.c_str());
        }
    }
    std::vector<FbxMeshVarResult> artBuilds, shardBuilds;
    // #12349 碎片质心偏移(whole物体坐标系): c2碎裂spawn对齐消费(user.yzw)
    std::vector<std::array<float, 4>> shardUser;
    shardUser.reserve(60);
    // 单次split: whole变体构建+6碎片变体+质心采集(kind0..9; 球类8/9/
    // 变瘪类1/6不切割 → pieces全空=退化三角形+99哨兵)
    for (int kind = 0; kind < 10; kind++) {
        ParticleMesh m = generateArtifactMesh(kind);
        if (!m.valid()) {
            err = "generateArtifactMesh empty";
            return false;
        }
        ParticleMesh whole;
        ParticleMesh pieces[6];
        float cents[6][3];
        splitArtifactMesh(m, kind, whole, pieces, cents);
        FbxMeshVarResult b;
        b.variant = kind;
        b.uvRaw = true;
        b.verts.reserve(whole.indices.size());
        for (uint32_t idx : whole.indices)
            b.verts.push_back(whole.vertices[idx]);
        artBuilds.push_back(std::move(b));
        const ShardDef &sd = kShards[kShardMat[kind]];
        for (int p = 0; p < 6; p++) {
            FbxMeshVarResult sb;
            sb.variant = kind * 6 + p;
            sb.uvRaw = true;
            if (pieces[p].valid()) {
                sb.verts.reserve(pieces[p].indices.size());
                for (uint32_t idx : pieces[p].indices)
                    sb.verts.push_back(pieces[p].vertices[idx]);
                shardUser.push_back({sd.density, cents[p][0],
                                     cents[p][1], cents[p][2]});
            } else {
                // 空piece: 单退化三角形(VS零面积, c2 spawn侧按哨兵跳过)
                // + 质心(99,99,99)哨兵(∉[100,164)碎裂哨兵域零递归)
                MeshVertex v0{0.0f, 0.0f, 0.0f, 0.5f, 0.5f, 0, 1, 0};
                sb.verts.push_back(v0);
                sb.verts.push_back(v0);
                sb.verts.push_back(v0);
                shardUser.push_back({sd.density, 99.0f, 99.0f, 99.0f});
            }
            shardBuilds.push_back(std::move(sb));
        }
    }
    // owner路由(GL操作): commitFbxVariants内部setMeshData双系统重传
    // (#2654) 媒体前台期延后到空闲帧 — 库写入+VB重建不抢视频帧
    particleRunOnOwnerWhenIdle([type, shardType, artBuilds, shardBuilds]() {
        if (!commitFbxVariants(type, artBuilds))
            dbgPrint("[artifacts] commitFbxVariants type=%d FAIL\n", type);
        if (shardType >= 0 && !commitFbxVariants(shardType, shardBuilds))
            dbgPrint("[artifacts] commitFbxVariants shards=%d FAIL\n",
                     shardType);
    });
    // #12349 碎片变体user回填: {材质密度, 质心偏移xyz}(覆盖注册期0值;
    // c2碎裂spawn经varParams user.yzw取偏移对齐拼合, user.y>50=空片跳过)
    for (int v60 = 0; v60 < 60 && shardType >= 0; v60++) {
        nlohmann::json sp = {
            {"type", shardType}, {"variant", v60},
            {"user", shardUser[(size_t)v60]}};
        nlohmann::json out = nlohmann::json::object();
        fccrpc::rpcParticle("set_params", sp, out);
        if (out.contains("error")) {
            err = out["error"];
            return false;
        }
    }
    // morph注册(#12304风主): 易拉罐(1)踩瘪/油桶(6)压瘪/足球(8)/网球(9)
    // 泄气 — 通用morph模块(vs_morph t20/t21)按vfxB权重GPU混合;
    // target顺序=位图变体升序(1,6,8,9); wMin=800(vfxB>0.8起变瘪)
    {
        const uint32_t morphMask = (1u << 1) | (1u << 6)
                                 | (1u << 8) | (1u << 9);
        std::vector<std::vector<float>> mds;
        for (int k : {1, 6, 8, 9})
            mds.push_back(deflateArtifactDelta(k));
        bool morphOk = !mds.empty();
        for (auto& s : mds)
            if (s.empty()) morphOk = false;
        if (morphOk) {
            particleRunOnOwnerWhenIdle([type, morphMask, mds]() {   // #2654 媒体期延后
                if (g_particleSystem)
                    g_particleSystem->setMorphData(type, morphMask, 800, mds);
                if (g_particleSystemFS)
                    g_particleSystemFS->setMorphData(type, morphMask, 800,
                                                     mds);
            });
        } else {
            dbgPrint("[artifacts] morph deltas empty\n");
        }
    }
    // 纹理: 动态槽直传(setSlotFromRGBA线程安全; 动态域槽无程序化覆盖竞争)
    if (!g_particleTextures) {
        err = "textures not ready";
        return false;
    }
    const TypeMeta *tmt = ParticleRegistry::instance().getTypeMeta(type);
    const TypeMeta *tmtSh =
        ParticleRegistry::instance().getTypeMeta(shardType);
    if (!tmt || tmt->texBase < 0 || !tmtSh || tmtSh->texBase < 0) {
        err = "texBase missing";
        return false;
    }
    // 器物纹理10槽(碎片cap断面v≈0.995取最后2行暗色=断面色)
    std::vector<ptex::Texture> artTex(10);
    for (int i = 0; i < 10; i++) {
        artTex[i] = ptex::generateArtifactTexture(i, 2605 + (uint32_t)i);
        if (!artTex[i].valid()) {
            err = "artifact texture empty";
            return false;
        }
        // 断面暗色行(最后2行): 碎片cap UV v=0.995采样
        for (int y = artTex[i].height - 2; y < artTex[i].height; y++) {
            for (int x = 0; x < artTex[i].width; x++) {
                uint8_t *px = artTex[i].data.data()
                            + ((size_t)y * artTex[i].width + x) * 4;
                int r = px[0], g = px[1], b = px[2];
                r = (r * 3) / 8 + 8; g = (g * 3) / 8 + 8; b = (b * 3) / 8 + 10;
                px[0] = (uint8_t)r; px[1] = (uint8_t)g; px[2] = (uint8_t)b;
            }
        }
        int slot = tmt->texBase + i;
        if (!g_particleTextures->setSlotFromRGBA(
                slot, artTex[i].data.data(), artTex[i].width,
                artTex[i].height)) {
            err = "setSlotFromRGBA slot " + std::to_string(slot) + " failed";
            return false;
        }
    }
    // 碎片纹理60槽 = 母体器物纹理复用(碎片表面延续器物花纹, 断面行同上)
    for (int v60 = 0; v60 < 60; v60++) {
        const ptex::Texture &tex = artTex[v60 / 6];
        int slot = tmtSh->texBase + v60;
        if (!g_particleTextures->setSlotFromRGBA(
                slot, tex.data.data(), tex.width, tex.height)) {
            err = "setSlotFromRGBA shard " + std::to_string(slot)
                  + " failed";
            return false;
        }
    }
    // ---- #2662: 器物专用结构化法线贴图(风主#12541) — 高度场与albedo同
    // 布局(同seed), 上传atlas 10槽 + albedo槽→法线槽链接表(主/FS双系统,
    // FS uSlotNormal按vTexIdx查表采同uv布局法线 → 板缝/箍/标签真凹凸)。
    // 任何失败仅dbgPrint降级(链接表保持-1=FS回退perlin路径), 绝不阻塞
    // 器物资产链(死亡螺旋教训, 见registerNormalType注释) ----
    if (s_normalType >= 0) {
        const TypeMeta *tmN =
            ParticleRegistry::instance().getTypeMeta(s_normalType);
        bool nOk = tmN && tmN->texBase >= 0;
        if (!nOk)
            dbgPrint("[artifacts] normal degrade: texBase missing\n");
        for (int i = 0; nOk && i < 10; i++) {
            ptex::Texture nt = ptex::generateArtifactNormal(i, 2605u + (uint32_t)i);
            int nSlot = tmN->texBase + i;
            if (!nt.valid() || !g_particleTextures->setSlotFromRGBA(
                    nSlot, nt.data.data(), nt.width, nt.height)) {
                dbgPrint("[artifacts] normal degrade: slot %d failed\n",
                         nSlot);
                nOk = false;
            }
        }
        if (nOk && !g_particleSystem && !g_particleSystemFS) {
            // init顺序保证(textures→system→meshes)此处system必就绪, 兜底降级
            dbgPrint("[artifacts] normal degrade: systems not ready\n");
            nOk = false;
        }
        if (nOk) {
            // 链接表: 器物10槽+碎片60槽 → 母体法线槽(碎片UV继承母体布局
            // 对齐); 槽号=registry持久分配器身份(dyn_slots稳定, relayout
            // 只改页/UV不改槽号) — 直接用tmN/tmt/tmtSh当前值即可
            int tbArt = tmt->texBase, tbSh = tmtSh->texBase,
                tbN = tmN->texBase;
            for (int i = 0; i < 10; i++) {
                int nSlot = tbN + i;
                if (g_particleSystem)
                    g_particleSystem->setSlotNormalLink(tbArt + i, nSlot);
                if (g_particleSystemFS)
                    g_particleSystemFS->setSlotNormalLink(tbArt + i, nSlot);
                for (int p = 0; p < 6; p++) {
                    if (g_particleSystem)
                        g_particleSystem->setSlotNormalLink(
                            tbSh + i * 6 + p, nSlot);
                    if (g_particleSystemFS)
                        g_particleSystemFS->setSlotNormalLink(
                            tbSh + i * 6 + p, nSlot);
                }
            }
        }
    }
    return true;
}

}  // namespace

// (#2654) 后台worker主体: 顺序跑 phase0(注册) → phase1(资产)。CPU重活全部
// 离主线程; 失败按旧语义留给tick重试(每16帧重新拉起worker)。owner未就绪等
// 可重试错误直接结束本轮, 不占线程空转。
static void artifactBgWorkerMain() {
#ifdef _WIN32
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif
    std::string err;
    int phase = -1, type = -1, shardType = -1;
    {
        std::lock_guard<std::mutex> lk(s_mtx);
        phase = s_phase;
        type = s_type;
        shardType = s_shardType;
    }
    if (phase == 0) {
        int ty = -1, tySh = -1;
        if (!runRegistration(ty, tySh, err)) {
            dbgPrint("[artifacts] register retry: %s\n", err.c_str());
            return;
        }
        type = ty;
        shardType = tySh;
        {
            std::lock_guard<std::mutex> lk(s_mtx);
            s_type = ty;
            s_shardType = tySh;
            s_phase = 1;
        }
        dbgPrint("[artifacts] type=%d + shards=%d registered\n", ty, tySh);
        phase = 1;
    }
    if (phase == 1) {
        if (!runAssets(type, shardType, err)) {
            dbgPrint("[artifacts] assets retry: %s\n", err.c_str());
            return;
        }
        {
            std::lock_guard<std::mutex> lk(s_mtx);
            s_phase = 2;
        }
        dbgPrint("[artifacts] assets ready (16 meshes+16 textures)\n");
    }
}

void artifactFrameTick() {
    // 回收已结束的worker(标志清零=主体已完成, join仅收线程尾声, µs级)
    if (!s_bgRunning.load(std::memory_order_acquire) && s_bgWorker.joinable())
        s_bgWorker.join();
    {
        std::lock_guard<std::mutex> lk(s_mtx);
        if (s_phase >= 2) return;
        if (!g_particleTextures || !g_particleMeshes || !particleRouteActive())
            return;
        if (++s_skip < 16) return;
        s_skip = 0;
    }
    // 已有worker在跑(失败重试等下轮tick) — exchange保证单实例
    if (s_bgRunning.exchange(true, std::memory_order_acq_rel)) return;
    s_bgWorker = std::thread([] {
        artifactBgWorkerMain();
        s_bgRunning.store(false, std::memory_order_release);
    });
}

// (#2654) 关停收线程(ParticleUI::shutdown首步, 先于mesh/texture/registry拆除)
void artifactShutdownJoin() {
    if (s_bgWorker.joinable()) s_bgWorker.join();
    s_bgRunning.store(false, std::memory_order_release);
}

bool isArtifactType(int type) {
    return type >= 0 && type == s_type;
}

// 碎片类型id(-1=未注册) — 面板参数变更清场时连带kill碎片(#12349:
// 碎片持配额, 孤儿碎片不清理会阻塞母体重发)
int artifactShardTypeId() {
    return s_shardType;
}

float artifactVariantDensity(int type, int variantIdx0) {
    if (!isArtifactType(type)) return kTypeDensity;
    auto &reg = ParticleRegistry::instance();
    if (variantIdx0 < 0) {
        // 随机模式: 变体均值
        float sum = 0.0f;
        int n = 0;
        for (int i = 0; i < 10; i++) {
            VariantParams p;
            if (reg.getParams(type, i, p)) { sum += p.user[0]; n++; }
        }
        return n > 0 ? sum / n : kTypeDensity;
    }
    VariantParams p;
    if (!reg.getParams(type, variantIdx0, p)) return kTypeDensity;
    return p.user[0];
}

void artifactApplyDensity(int type, int variantIdx0, float rho) {
    if (!isArtifactType(type)) return;
    rho = std::clamp(rho, 0.05f, 20.0f);
    auto &reg = ParticleRegistry::instance();
    // 保留user.y(碎裂哨兵)/user.z(材质碎片变体) — 只覆盖密度通道
    auto user4 = [&](int vi, float v) -> nlohmann::json {
        VariantParams p;
        float y = kShardSentinelBase + (float)s_shardType;
        float z = (vi >= 0 && vi < 10) ? (float)kShardMat[vi] : 0.0f;
        if (reg.getParams(type, vi, p)) {
            y = p.user[1];
            z = p.user[2];
        }
        return nlohmann::json::array({v, y, z, 0.0f});
    };
    nlohmann::json out;
    if (variantIdx0 < 0) {
        for (int i = 0; i < 10; i++) {
            nlohmann::json sp = {
                {"type", type}, {"variant", i},
                {"user", user4(i, rho)}};
            fccrpc::rpcParticle("set_params", sp, out);
        }
    } else {
        nlohmann::json sp = {
            {"type", type}, {"variant", variantIdx0},
            {"user", user4(variantIdx0, rho)}};
        fccrpc::rpcParticle("set_params", sp, out);
    }
}

// 变体各向异性材质默认(风主#12286) — 玻璃/拉丝金属/瓷釉/金漆高光各异色
// 变体序: 0啤酒瓶 1易拉罐 2瓷花瓶 3瓦罐 4木箱 5宝箱 6油桶 7橡木桶 8足球 9网球
ArtifactAniso artifactAnisoDefault(int variantIdx0) {
    switch (variantIdx0) {
    case 0:  // 啤酒瓶: 棕玻璃冷调高光
        return {true, 0.72f, 0.85f, 1.00f, 0.50f};
    case 1:  // 易拉罐: 拉丝铝锐利金属光
        return {true, 0.85f, 0.90f, 1.00f, 0.55f};
    case 2:  // 瓷花瓶: 釉面柔和玉光
        return {true, 0.80f, 0.88f, 1.00f, 0.45f};
    case 5:  // 宝箱: 金漆锁件暖调光
        return {true, 1.00f, 0.88f, 0.62f, 0.50f};
    default: // 陶木皮革哑光材质: 关
        return {false, 0.529f, 0.808f, 0.922f, 0.40f};
    }
}

}  // namespace particles
