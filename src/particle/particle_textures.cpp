// ============================================================================
// particle_textures.cpp — 粒子系统纹理管理器实现
// ============================================================================
#include "particle_textures.h"
#include "particle_registry.h"   // #2572R2: 启动期持久分配器(dyn_slots v2 name键)
#include "noise_engine.h"
#include "insect_config.h"
#include "log.h"
#include "platform_time.h" // platformGetTime (worker计时)
#include "image_transform.h" // setSlotFromRGBA box-filter缩放
#include "cache_paths.h"

#include <cstdlib>
#include <string>
#include <iterator>   // #2654 make_move_iterator(预算前缀拾取)
#include <chrono>
#include <mutex>   // #2572R2(bug4): s_slotDimsMtx

#ifdef _WIN32
#include <windows.h>
#include "../self_installer.h"  // extWarmSchedule(atlas cache失效自愈预生成; #2758)
#endif

#include "../bg_priority.h"  // #2654 后台worker降优先级
#include "../media_gate.h"   // #2654 媒体前台期(视频/动图)上传让路判定

using ptex::clamp01;
using ptex::packRGBA;

#ifndef FCC_USE_DX11
// GL域: imgui loader符号(imgl3wProcs) + GLFW过程地址加载
#ifndef GLFW_INCLUDE_NONE
#define GLFW_INCLUDE_NONE
#endif
#include "imgui_impl_opengl3_loader.h"
#include <GLFW/glfw3.h>
#else
// DX域(F#2173): 纹理走D3D11(g_dx11设备), 无GL依赖
#include "../dx11_context.h"
#endif
#include <cmath>
#include <algorithm>
#include <cstdio>

namespace particles {

static std::string texCacheDirOf();

#ifndef FCC_USE_DX11
// 手动加载glGenerateMipmap
typedef void (*PFN_GENMIPMAP)(void);
static PFN_GENMIPMAP pglGenerateMipmap = nullptr;

static void ensureTex3D();  // (下方定义, 使用点前置声明)
static void ensureGenMipmap() {
    ensureTex3D();   // 顺带确保3D数组纹理符号已加载
    if (!pglGenerateMipmap)
        pglGenerateMipmap = (PFN_GENMIPMAP)glfwGetProcAddress("glGenerateMipmap");
    if (!pglGenerateMipmap)
        dbgPrint("[particle_textures] glGenerateMipmap not available!\n");
}

// 缺失的GL常量
#ifndef GL_RGBA8
#define GL_RGBA8 0x8058
#endif
#ifndef GL_LINEAR_MIPMAP_LINEAR
#define GL_LINEAR_MIPMAP_LINEAR 0x2703
#endif
// 分页atlas — 2D数组纹理(loader精简版未含, 手动定义/加载)
#ifndef GL_TEXTURE_2D_ARRAY
#define GL_TEXTURE_2D_ARRAY 0x8C1A
#endif
typedef void (*PFN_TEXIMAGE3D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLsizei,
                               GLint, GLenum, GLenum, const void*);
typedef void (*PFN_TEXSUBIMAGE3D)(GLenum, GLint, GLint, GLint, GLint,
                                  GLsizei, GLsizei, GLsizei, GLenum, GLenum,
                                  const void*);
static PFN_TEXIMAGE3D pglTexImage3D = nullptr;
static PFN_TEXSUBIMAGE3D pglTexSubImage3D = nullptr;
static void ensureTex3D() {
    if (!pglTexImage3D)
        pglTexImage3D = (PFN_TEXIMAGE3D)glfwGetProcAddress("glTexImage3D");
    if (!pglTexSubImage3D)
        pglTexSubImage3D = (PFN_TEXSUBIMAGE3D)glfwGetProcAddress("glTexSubImage3D");
    if (!pglTexImage3D || !pglTexSubImage3D)
        dbgPrint("[particle_textures] glTexImage3D/glTexSubImage3D not available!\n");
}
#else
// DX域(F#2173): atlas 2D_ARRAY/perlin的D3D实现 — 资源归本manager,
// SRV经atlasSrvDX()/perlinSrvDX()暴露, 由调用方挂粒子系统桥位
// (setAtlasSrvDX t32 / setPerlinNormalSrvDX t36, 与GL的
// getTextureHandle()/getPerlinNormalTex()门控语义对应)。
void ParticleTextureManager::releaseAtlasGPU_DX() {
    if (atlasSrvD_) { atlasSrvD_->Release(); atlasSrvD_ = nullptr; }
    if (atlasTexD_) { atlasTexD_->Release(); atlasTexD_ = nullptr; }
    atlasTexture_ = 0;   // 非0标志复位(mask纹理同款约定)
}

void ParticleTextureManager::ensureAtlasGPU_DX() {
    std::lock_guard<std::recursive_mutex> atlasLk(atlasMtx_);   // #2347
    if (atlasTexD_ || !layoutReady_) return;
    if (!g_dx11.device) return;
    const int pageW = atlas_.pages.empty() ? 0 : atlas_.pages[0].width;
    const int pageH = atlas_.pages.empty() ? 0 : atlas_.pages[0].height;
    const int pageN = atlas_.pageCount();
    if (pageW <= 0 || pageH <= 0 || pageN <= 0) return;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = (UINT)pageW;
    td.Height = (UINT)pageH;
    td.MipLevels = 1;   // 单层mip(GL版同构: glTexImage3D仅level0+MIN_FILTER
                        // =LINEAR无mip; 全mip链会被三线性采样器在粒子缩小
                        // 时取mip1+均色=方块/模糊/暗淡, #2159风主③⑧根因)
    td.ArraySize = (UINT)pageN;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    td.MiscFlags = 0;
    if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr, &atlasTexD_))) {
        atlasTexD_ = nullptr;
        return;
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC svd = {};
    svd.Format = td.Format;
    svd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
    svd.Texture2DArray.ArraySize = (UINT)pageN;
    svd.Texture2DArray.MipLevels = (UINT)-1;   // 全链
    if (FAILED(g_dx11.device->CreateShaderResourceView(atlasTexD_, &svd,
                                                       &atlasSrvD_))) {
        releaseAtlasGPU_DX();
        return;
    }
    atlasTexture_ = 1;   // 非0=已创建标志
    dbgPrint("[ptex] ensureAtlasGPU_DX: 2D_ARRAY %dx%d %d页 created (mips=auto)\n",
             pageW, pageH, pageN);
}

void ParticleTextureManager::ensurePerlinTexDX(int w, int h) {
    if (perlinTexD_ || w <= 0 || h <= 0 || !g_dx11.device) return;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = (UINT)w;
    td.Height = (UINT)h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr, &perlinTexD_))) {
        perlinTexD_ = nullptr;
        return;
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC svd = {};
    svd.Format = td.Format;
    svd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    svd.Texture2D.MipLevels = 1;
    if (FAILED(g_dx11.device->CreateShaderResourceView(perlinTexD_, &svd,
                                                       &perlinSrvD_))) {
        if (perlinSrvD_) { perlinSrvD_->Release(); perlinSrvD_ = nullptr; }
        perlinTexD_->Release();
        perlinTexD_ = nullptr;
        return;
    }
    perlinNormalTex_ = 1;   // 非0=已创建标志
}

void ParticleTextureManager::uploadPerlinDataDX(const uint8_t* rgba,
                                                int w, int h) {
    ensurePerlinTexDX(w, h);
    if (!perlinTexD_ || !g_dx11.context || !rgba) return;
    // GL版wrap=REPEAT(平铺噪声); DX采样器语义由消费shader侧s2(linear+wrap)承担
    g_dx11.context->UpdateSubresource(perlinTexD_, 0, nullptr, rgba, w * 4, 0);
}
#endif  // FCC_USE_DX11


ParticleTextureManager* g_particleTextures = nullptr;

// 真实植物名称表
const VariantName g_leafNames[10] = {
    {u8"柳叶","Willow"}, {u8"枫叶","Maple"},
    {u8"竹叶","Bamboo"}, {u8"梧桐叶","Sycamore"}, {u8"常春藤","Ivy"},
    {u8"银杏叶","Ginkgo"}, {u8"桑叶","Mulberry"}, {u8"樱桃叶","Cherry"},
    {u8"橡树叶","Oak"}, {u8"桦树叶","Birch"}
};
const VariantName g_petalNames[12] = {
    {u8"玫瑰","Rose"}, {u8"樱花","CherryBlossom"}, {u8"桃花","Peach"},
    {u8"玉兰花","Magnolia"}, {u8"茉莉花","Jasmine"}, {u8"彼岸花","SpiderLily"},
    {u8"菊花","Chrysanthemum"}, {u8"风信子","Hyacinth"}, {u8"月见草","EveningPrimrose"},
    {u8"茶花","Camellia"}, {u8"梅花","PlumBlossom"}, {u8"腊梅","Wintersweet"}
};
// 纸片10变体 (#2549 原lua/particle-papers.lua分类迁入C++; 六语言译名见 res/i18n/)
const VariantName g_paperNames[10] = {
    {u8"报纸","Newspaper"}, {u8"纸巾","Tissue"}, {u8"信纸","Letter Paper"},
    {u8"废纸片·揉皱","Crumpled Scrap"}, {u8"废纸片·撕裂","Torn Scrap"},
    {u8"废纸片·碎屑","Shredded Scrap"}, {u8"彩纸屑·红","Confetti Red"},
    {u8"彩纸屑·金","Confetti Gold"}, {u8"彩纸屑·蓝","Confetti Blue"},
    {u8"彩纸屑·彩虹","Confetti Rainbow"}
};
// 鱼群 — 5单鱼+5鱼群, 全程序化生成(头文件mesh+程序化皮肤),
// 缩放/拉长/加宽模型实现物种体型差异, 不依赖res/models的FBX素材
const VariantName g_fishNames[10] = {
    {u8"小鱼","SmallFish"}, {u8"大鱼","BigFish"}, {u8"红锦鲤","RedKoi"},
    {u8"金锦鲤","GoldKoi"}, {u8"鲑鱼","Salmon"}, {u8"小鱼群","SmallSchool"},
    {u8"大鱼群","BigSchool"}, {u8"锦鲤群","KoiSchool"}, {u8"鲑鱼群","SalmonSchool"},
    {u8"洄游群","Migration"}
};
// (#2641)云雾(11)并入烟雾(12) — 合并后烟雾10变体: sv0-4云组(旧云雾家族,
// 静态体积云团), sv5-9烟组(升腾烟系); g_cloudMistNames已删除
const VariantName g_smokeNames[10] = {
    // 云组: sv0白云(旧棉花白云)/sv1乌云(旧乌云01)/sv2蒸汽(旧水蒸气01,
    // #2905二轮风主令改名蒸气→蒸汽)/sv3雾气(旧雾气01)/sv4毒气(旧毒气01)
    {u8"白云","WhiteCloud"}, {u8"乌云","DarkCloud"},
    {u8"蒸汽","Steam"}, {u8"雾气","Mist"}, {u8"毒气","ToxicGas"},
    // 烟组: sv5热汽(旧沸腾水汽)/sv6酸雾(旧火山酸雾)/sv7炊烟(旧炊烟袅袅)/
    //       sv8黑烟(旧浓密黑烟)/sv9燃香(旧蜡烛余烟)
    {u8"热汽","HotVapor"}, {u8"酸雾","AcidFog"},
    {u8"炊烟","ChimneySmoke"}, {u8"黑烟","BlackSmoke"},
    {u8"燃香","Incense"}
};
// 雪雹: 雪flake×4 + 冰雹×2 + 陨石×4
const VariantName g_snowHailNames[10] = {
    {u8"粉雪","PowderSnow"}, {u8"棱雪","FacetSnow"}, {u8"霜花","FrostBloom"},
    {u8"幻晶雪","DreamCrystal"}, {u8"圆砾雹","RoundHail"}, {u8"辉光雹","GlowHail"},
    {u8"陨铁","MeteoricIron"}, {u8"熔岩核","MagmaCore"},
    {u8"暗星尘","DarkStardust"}, {u8"焰星","FlameStar"}
};
const VariantName g_lightningNames[10] = {
    {u8"云地直闪","CloudGround"}, {u8"分叉云地","ForkedCG"},
    {u8"云间横闪","CloudCloud"}, {u8"珠闪","Bead"},
    {u8"面闪","Sheet"}, {u8"紫电","Purple"},
    {u8"青电","Cyan"}, {u8"球闪","Ball"},
    {u8"多回击","MultiStroke"}, {u8"蛛网闪","Spider"}
};
const VariantName g_fireNames[10] = {
    {u8"篝火","Campfire"}, {u8"火炬","Torch"}, {u8"炉火","Furnace"},
    {u8"野火","Wildfire"}, {u8"烛火","Candle"}, {u8"喷枪火焰","Blowtorch"},
    {u8"白热核","WhiteHot"}, {u8"余烬","Embers"}, {u8"喷射火舌","Jet"}, {u8"地火丛","Ground"}
};
const VariantName g_fireworkNames[10] = {
    // seed: 0球 1半球闪 2盘旋 3彩闪 4满天星 5盘龙升天 6大椰树; 贴图同为十字星
    {u8"金球绽放","GoldSphere"},     // 0 seed0 斐波那契球
    {u8"闪烁半球","FlashHemi"},      // 1 seed1 半球+尺寸闪
    {u8"盘旋喷泉","SpiralFountain"}, // 2 seed2 盘旋下落
    {u8"彩闪绽放","ColorFlash"},     // 3 seed3 闪烁+彩 crackle
    {u8"大椰树","PalmTree"},         // 4 seed6 主体色普通拖尾+绿伞形开爆+零速橙crackle
    {u8"满天星","StarrySky"},        // 5 seed4 碎密全向小星
    {u8"橙盘旋","OrangeSpiral"},     // 6 seed2
    {u8"盘龙升天","DragonRise"},     // 7 seed5 螺旋升顶+跟随长尾迹(无升空/无开爆)
    {u8"蓝球绽放","BlueSphere"},     // 8 seed0
    {u8"黄闪半球","YellowHemi"}      // 9 seed1
};

// 蒲公英家族9变体 (#2432): 3蒲公英(全带种子)+3轻羽毛+3形状气球 — 真实名称
// #2434风主裁决: 前3个用原版形态名"半球/盘形/扇形", 不许乱起名
// #2439: 泡泡类别并入家族(第10项), 类别改名"轻飘物"
const VariantName g_dandelionNames[10] = {
    {u8"半球","DandelionHemi"},       // 0 半球绒球+柄+种子(原配置1)
    {u8"盘形","DandelionDisc"},       // 1 盘形稀疏+柄+种子(原配置2)
    {u8"扇形","DandelionFan"},        // 2 扇形+种子(原配置3)
    {u8"鹅绒羽","EiderDown"},         // 3 绒羽 — 白凤头鸭绒羽绒(最轻)
    {u8"小廓羽","ContourFeather"},    // 4 小羽毛 — 小型廓羽(羽片+基部绒)
    {u8"尖翎羽","PinionFeather"},     // 5 尖羽毛 — 翼尖飞羽(长尖轮廓)
    {u8"普通气球","RoundBalloon"},    // 6 乳胶泪滴气球(随机色)
    {u8"心形气球","HeartBalloon"},    // 7 心形充气气球(随机色)
    {u8"星形气球","StarBalloon"},     // 8 金色铝箔五角星气球
    {u8"肥皂泡","SoapBubble"}         // 9 薄膜虹彩皂泡(#2439泡泡类别并入)
};

const VariantName g_insectNames[10] = {
    {u8"闪蝶","Morpho"},        // 0 大闪蝶 — 金属蓝
    {u8"凤蝶","Swallowtail"},   // 1 凤蝶 — 黑底黄纹+尾突
    {u8"粉蝶","Cabbage"},       // 2 粉蝶 — 白/淡黄
    {u8"斑蝶","Monarch"},       // 3 斑蝶 — 橙底黑脉
    {u8"蜜蜂","Honeybee"},      // 4 蜜蜂 — 棕黄条纹
    {u8"甲虫","Beetle"},        // 5 甲虫 — 金属鞘翅
    {u8"蜻蜓","Dragonfly"},     // 6 蜻蜓 — 透明长翅
    {u8"豆娘","Damselfly"},     // 7 豆娘 — 细窄折叠翅
    {u8"炫彩蝶","GlowWing"},    // 8 虚幻: 炫彩发光蝶
    {u8"小精灵","Pixie"}        // 9 虚幻: 小精灵 + 发光粉末
};

const VariantName g_birdNames[10] = {
    // 飞鸟: 5单鸟+5鸟群
    {u8"麻雀","Sparrow"},      // 0 单鸟: 短圆翅波浪航线
    {u8"燕子","Swallow"},      // 1 单鸟: 镰刀翅俯冲急转
    {u8"老鹰","Eagle"},        // 2 单鸟: 宽指翅盘旋滑翔
    {u8"大雁","Goose"},        // 3 单鸟: 桨形翅直线巡航
    {u8"白鹤","Crane"},        // 4 单鸟: 长直翅优雅慢扑
    {u8"鸽群","DoveFlock"},    // 5 鸟群: 团状绕心盘旋
    {u8"雀群","SparrowFlock"}, // 6 鸟群: 密集同步波浪起伏
    {u8"椋鸟","Starling"},      // 7 鸟群: murmuration群飞鸟浪(#2327原雁阵)
    {u8"海鸥","Seagulls"},     // 8 鸟群: 沿岸往返滑翔
    {u8"火烈鸟","Flamingos"}   // 9 鸟群: 低空线阵缓飞
};

const VariantName g_sparkNames[10] = {
    // 流光(原火星)10种发光模型; case5=萤火虫(贴图+漂浮行为)
    {u8"光影","PointLight"},    // 0 光影(点光照亮/变暗像素; 原光点GlowDot, 淡黄)
    {u8"星芒","Star4"},        // 1 四角星形
    {u8"十字光","Cross"},      // 2 十字光芒
    {u8"螺旋屑","Spiral"},     // 3 螺旋碎屑
    {u8"六角星","HexStar"},    // 4 六角星
    {u8"萤火虫","Firefly"},    // 5 萤火虫(漂浮游走+慢闪, 默认橙黄)
    {u8"熔滴","MeltDrop"},     // 6 拉长熔滴
    {u8"电弧","Arc"},          // 7 蓝色锯齿电弧
    {u8"流星","Meteor"},       // 8 带尾迹流星
    {u8"彩虹","Rainbow"}       // 9 彩虹(独立fs_rainbow全屏拱形FS #2622; 选中默认圆心0.5,0.5+半径0.3; 光斑贴图作随机域衬景)
};


void getInsectClassicColor(int variantIndex, float& hue, float& sat, float& lit) {
    // 读取昆虫默认颜色
    auto& ic = particles::InsectConfigManager::instance().get(variantIndex);
    // color_enabled=false → hue=-1 哨兵 → GPU使用贴图原始色(vAtlasColor=1)
    // 凤蝶/粉蝶/斑蝶走内嵌PNG原图, 需要直通模式
    if (!ic.colorEnabled) {
        hue = -1.0f; sat = 1.0f; lit = 1.0f; return;
    }
    hue = ic.colorHue;
    sat = ic.colorSat;
    lit = ic.colorLit;
}

// 宽/长 — 对照真实花瓣: 玉兰窄卵≈0.42, 腊梅圆卵≈0.82, 彼岸花极窄等
static const float kPetalAspect[12] = {
    1.05f, // 0 玫瑰 — 宽扇近方
    0.78f, // 1 樱花 — 与桃花同形(倒卵)
    0.78f, // 2 桃花 — 倒卵
    0.42f, // 3 玉兰 — 窄卵形 (大瓣)
    0.88f, // 4 茉莉 — 近圆小瓣
    0.18f, // 5 彼岸花 — 细长
    0.22f, // 6 菊花 — 条瓣
    0.48f, // 7 风信子 — 略长卵
    0.68f, // 8 月见草 — 倒卵
    1.05f, // 9 茶花 — 与玫瑰同比例
    0.95f, // 10 梅花 — 略瘦心形
    0.82f  // 11 腊梅 — 圆卵形 (小瓣)
};
// 相对真实大小 (长度/展幅量级): 玉兰大、腊梅/茉莉小
static const float kPetalSizeScale[12] = {
    0.736f, // 玫瑰
    0.65f, // 樱花
    0.78f, // 桃花
    1.344f, // 玉兰 — 原2.10再缩小36%
    0.42f, // 茉莉 — 小
    1.55f, // 彼岸花
    0.95f, // 菊花
    0.52f, // 风信子
    0.85f, // 月见草
    0.736f, // 茶花 — 与玫瑰同大
    0.55f, // 梅花
    0.40f  // 腊梅 — 小
};

float getPetalAspect(int variantIndex) {
    if (variantIndex < 0 || variantIndex >= 12) return 0.75f;
    return kPetalAspect[variantIndex];
}
float getPetalSizeScale(int variantIndex) {
    if (variantIndex < 0 || variantIndex >= 12) return 1.0f;
    return kPetalSizeScale[variantIndex];
}

float getBirdSizeBase(int variantIndex) {
    // 风主#10618钦定: 老鹰6, 大雁/白鹤/海鸥/火烈鸟12; 未点名的种(雀/燕/鸽)保持原值
    // 椋鸟默认大小=5(风主#2327本轮钦定)
    static const float k[10] = {
        8.0f,  // 0 麻雀
        12.0f, // 1 燕子
        6.0f,  // 2 老鹰
        12.0f, // 3 大雁
        12.0f, // 4 白鹤
        12.0f, // 5 鸽子/鸽群
        8.0f,  // 6 雀群=麻雀
        5.0f,  // 7 椋鸟 (风主钦定默认)
        12.0f, // 8 海鸥
        12.0f  // 9 火烈鸟
    };
    if (variantIndex < 0 || variantIndex > 9) return 18.0f;
    return k[variantIndex];
}

int getBirdParticleCount(int variantIndex) {
    static const int k[10] = {
        12, // 0 麻雀
        10, // 1 燕子
        3,  // 2 老鹰
        5,  // 3 大雁
        3,  // 4 白鹤
        30, // 5 鸽群
        60, // 6 雀群
        300, // 7 椋鸟 (murmuration大群, 上限5000见particleCountCapOf)
        30, // 8 海鸥
        30  // 9 火烈鸟
    };
    if (variantIndex < 0 || variantIndex > 9) return 20;
    return k[variantIndex];
}

float getBirdFlapHz(int variantIndex) {
    static const float k[10] = {
        8.0f, // 0 麻雀
        5.0f, // 1 燕子
        1.0f, // 2 老鹰
        2.0f, // 3 大雁
        2.0f, // 4 白鹤
        6.0f, // 5 鸽群
        8.0f, // 6 雀群
        3.0f, // 7 椋鸟 (#2327/#10931: murmuration缓慢滑翔感, 默认3Hz参数可调)
        1.6f, // 8 海鸥
        3.0f  // 9 火烈鸟
    };
    if (variantIndex < 0 || variantIndex > 9) return 6.0f;
    return k[variantIndex];
}

float getBirdEmitRate(int variantIndex) {
    // 椋鸟(#2327): murmuration集结默认50/秒(300只6秒满群)
    if (variantIndex == 7) return 50.0f;
    // 单鸟保持类型默认 5; 鸟群(鸽群/雀群/海鸥/火烈鸟) 默认 20
    if (variantIndex >= 5 && variantIndex <= 9) return 20.0f;
    return 5.0f;
}

int getBirdEmitMode(int variantIndex) {
    // 风主#10618钦定: 老鹰=顶部(1); -1=走公共默认(全图0)
    if (variantIndex == 2) return 1;
    return -1;
}

// ============================================================================
// 鱼群 per-variant 默认参数 (v3物种表)
// 5单鱼(0-4)+5鱼群(5-9); 鱼群成员由cs_emit映射渲染物种, 数量按群规模
// ============================================================================
float getFishSizeBase(int variantIndex) {
    // 大小参数默认统一=10 — 物种现实体型差异不再走sizeBase
    // (旧8-34倍率仅4.25倍"大小差异微小"被骂), 改由VS按spScale现实体长比例表
    // (cs_physics/vs_particle_mesh同表) 在模型层放大缩小, size滑条只控基准大小
    (void)variantIndex;
    return 10.0f;
}

int getFishParticleCount(int variantIndex) {
    static const int k[10] = {
        10,  // 0 小鱼
        4,   // 1 大鱼
        6,   // 2 红锦鲤
        6,   // 3 金锦鲤
        5,   // 4 鲑鱼
        26,  // 5 小鱼群
        60,  // 6 大鱼群
        20,  // 7 锦鲤群
        18,  // 8 鲑鱼群
        40   // 9 洄游群
    };
    if (variantIndex < 0 || variantIndex > 9) return 12;
    return k[variantIndex];
}

float getFishSwimHz(int variantIndex) {
    // 尾摆频率基线: 小鱼灵巧快摆, 大鱼/锦鲤悠缓, 鲑鱼巡航有力
    static const float k[10] = {
        3.0f,  // 0 小鱼 灵巧快摆
        1.8f,  // 1 大鱼
        1.4f,  // 2 红锦鲤 悠缓
        1.4f,  // 3 金锦鲤 悠缓
        2.0f,  // 4 鲑鱼 巡航
        3.2f,  // 5 小鱼群
        2.2f,  // 6 大鱼群
        1.5f,  // 7 锦鲤群
        2.2f,  // 8 鲑鱼群
        2.0f   // 9 洄游群
    };
    if (variantIndex < 0 || variantIndex > 9) return 2.0f;
    return k[variantIndex];
}

float getFishMouseAttract(int variantIndex) {
    // 鱼群所有类别鼠标吸引默认=-0.3(轻排斥) — 统一值;
    // 变体切换/恢复默认时按本表覆盖(滑条仍可自由调-1..1)
    (void)variantIndex;
    return -0.30f;
}

float getFishEmitRate(int variantIndex) {
    // 单鱼低频自然出现; 鱼群高发射率快速成群; 洄游群单方向中等密度
    static const float k[10] = {
        6.0f, 3.0f, 4.0f, 4.0f, 5.0f,
        30.0f, 60.0f, 20.0f, 18.0f, 10.0f
    };
    if (variantIndex < 0 || variantIndex > 9) return 4.0f;
    return k[variantIndex];
}

static void fillPetalParams(int i, ptex::PetalParams& pp) {
    pp.width = 128; pp.height = 128;
    pp.seed = i + 1;
    pp.aspectRatio = getPetalAspect(i);
    // 经典默认色: 玫瑰红 / 樱花白粉 / 玉兰白 / 腊梅黄 …
    switch (i) {
    case 0: // 玫瑰 — 深红柔过渡 (整体加深30%, 无红边框)
        pp.shape=ptex::PETAL_POINTED; pp.hue1=355; pp.hue2=350; pp.saturation=0.78f; pp.lightness=0.36f; pp.curl=0.35f; break;
    case 1: // 樱花 — 中心=白与桃粉中间色, 边缘=桃花粉
        pp.shape=ptex::PETAL_OBOVATE; pp.hue1=348; pp.hue2=345; pp.saturation=0.45f; pp.lightness=0.84f; pp.curl=0.18f; break;
    case 2: // 桃花 — 桃红
        pp.shape=ptex::PETAL_OBOVATE; pp.hue1=348; pp.hue2=340; pp.saturation=0.58f; pp.lightness=0.74f; pp.curl=0.18f; break;
    case 3: // 玉兰 — 乳白/纯白
        pp.shape=ptex::PETAL_SPATULATE; pp.hue1=50; pp.hue2=45; pp.saturation=0.04f; pp.lightness=0.95f; pp.curl=0.18f; break;
    case 4: // 茉莉 — 纯白
        pp.shape=ptex::PETAL_ROUND; pp.hue1=55; pp.hue2=50; pp.saturation=0.03f; pp.lightness=0.96f; pp.curl=0.08f; break;
    case 5: // 彼岸花 — 鲜红
        pp.shape=ptex::PETAL_LANCEOLATE; pp.hue1=358; pp.hue2=2; pp.saturation=0.95f; pp.lightness=0.46f; pp.curl=0.55f; break;
    case 6: // 菊花 — 金黄
        pp.shape=ptex::PETAL_LANCEOLATE; pp.hue1=48; pp.hue2=42; pp.saturation=0.92f; pp.lightness=0.56f; pp.curl=0.25f; break;
    case 7: // 风信子 — 紫蓝
        pp.shape=ptex::PETAL_WAVY; pp.hue1=268; pp.hue2=255; pp.saturation=0.72f; pp.lightness=0.52f; pp.curl=0.40f; break;
    case 8: // 月见草 — 浅黄
        pp.shape=ptex::PETAL_OBOVATE; pp.hue1=52; pp.hue2=48; pp.saturation=0.78f; pp.lightness=0.74f; pp.curl=0.12f; break;
    case 9: // 茶花 — 中心粉、边缘白 (贴图内渐变; sat/lit作粒子色调基准)
        pp.shape=ptex::PETAL_OBOVATE; pp.hue1=345; pp.hue2=350; pp.saturation=0.62f; pp.lightness=0.72f; pp.curl=0.18f; break;
    case 10: // 梅花 — 梅粉 (独立瘦心形+浅V, 非樱花)
        pp.shape=ptex::PETAL_FRILLED; pp.hue1=342; pp.hue2=348; pp.saturation=0.42f; pp.lightness=0.78f; pp.curl=0.10f; break;
    case 11: // 腊梅 — 腊梅黄/蜜黄
        pp.shape=ptex::PETAL_OBOVATE; pp.hue1=46; pp.hue2=40; pp.saturation=0.88f; pp.lightness=0.58f; pp.curl=0.12f; break;
    default: break;
    }
}

// UI调色板: 切换花瓣变体时用的经典色 (hue, sat, lit)
void getPetalClassicColor(int variantIndex, float& hue, float& sat, float& lit) {
    // 与贴图经典色同系
    static const float cols[12][3] = {
        {355.f, 0.78f, 0.36f}, // 玫瑰红 (加深+柔边)
        {348.f, 0.45f, 0.84f}, // 樱花 中间粉
        {345.f, 0.58f, 0.74f}, // 桃红
        { 50.f, 0.04f, 0.95f}, // 玉兰白
        { 55.f, 0.03f, 0.96f}, // 茉莉白
        {358.f, 0.95f, 0.46f}, // 彼岸鲜红
        { 46.f, 0.92f, 0.56f}, // 菊金黄
        {265.f, 0.72f, 0.52f}, // 风信子紫
        { 50.f, 0.78f, 0.74f}, // 月见草浅黄
        {345.f, 0.62f, 0.72f}, // 茶花 中粉边白 (UI勿用过白, 否则乘色冲掉粉核)
        {345.f, 0.42f, 0.78f}, // 梅粉
        { 44.f, 0.88f, 0.58f}, // 腊梅黄
    };
    int i = (variantIndex < 0 || variantIndex >= 12) ? 0 : variantIndex;
    hue = cols[i][0]; sat = cols[i][1]; lit = cols[i][2];
}

void getSmokeClassicColor(int variantIndex, float& hue, float& sat, float& lit) {
    // (#2641)云雾并入烟雾 — 合并10变体经典色(取色器初值; 随机模型时GPU用固有色)
    // sv0-4云组(白云/乌云/蒸气/雾气/毒气) + sv5-9烟组(热汽/酸雾/炊烟/黑烟/燃香)
    switch (std::clamp(variantIndex, 0, 9)) {
    case 0: hue=210.f; sat=0.02f; lit=0.95f; break; // 白云 微蓝白(旧棉花白云)
    case 1: hue=220.f; sat=0.08f; lit=0.28f; break; // 乌云 暴雨灰
    case 2: hue=210.f; sat=0.02f; lit=0.95f; break; // 蒸汽 白云同色(#2905二轮: 旧洁白细汽太灰暗)
    case 3: hue=210.f; sat=0.02f; lit=0.95f; break; // 雾气 白云同色(#2905二轮: 旧晨雾太灰暗)
    case 4: hue=95.f;  sat=0.75f; lit=0.48f; break; // 毒气 黄绿
    case 5: hue=210.f; sat=0.04f; lit=0.96f; break; // 热汽 亮白(旧沸腾水汽)
    case 6: hue=75.f;  sat=0.28f; lit=0.62f; break; // 酸雾 黄绿(旧火山酸雾)
    case 7: hue=30.f;  sat=0.10f; lit=0.74f; break; // 炊烟 暖灰白
    case 8: hue=20.f;  sat=0.08f; lit=0.13f; break; // 黑烟 炭黑
    default:hue=220.f; sat=0.04f; lit=0.76f; break; // 燃香 冷灰白(旧蜡烛余烟)
    }
}

// 指定模型时取色器初值 — 与发射随机色表同源 (真实烟花化学色)
void getFireworkClassicColor(int variantIndex, float& hue, float& sat, float& lit) {
    // 饱和度拉满=S=1; L=0.5 色度最大 (非抬亮冲白)
    switch (std::clamp(variantIndex, 0, 9)) {
    case 0: hue=48.f;  sat=1.00f; lit=0.50f; break; // 金
    case 1: hue=8.f;   sat=1.00f; lit=0.50f; break; // 锶红
    case 2: hue=215.f; sat=1.00f; lit=0.50f; break; // 铜蓝
    case 3: hue=290.f; sat=1.00f; lit=0.50f; break; // 紫
    case 4: hue=128.f; sat=1.00f; lit=0.50f; break; // 大椰树 钡绿主体
    case 5: hue=55.f;  sat=1.00f; lit=0.50f; break; // 满天星 默认可自定义半黄 (另一半白在 crackle)
    case 6: hue=28.f;  sat=1.00f; lit=0.50f; break; // 橙
    case 7: hue=55.f;  sat=1.00f; lit=0.50f; break; // 盘龙升天 纯黄
    case 8: hue=222.f; sat=1.00f; lit=0.50f; break; // 天蓝
    default:hue=55.f;  sat=1.00f; lit=0.50f; break; // 钠黄
    }
}

void getParticleClassicColor(ParticleType type, float& hue, float& sat, float& lit) {
    // 经典默认色 — 水/雪/电为近中性白, 禁止错误的“冰蓝”默认
    switch (type) {
    case ParticleType::Dandelion: hue=48.f;  sat=0.22f; lit=0.92f; break; // 奶油白绒
    case ParticleType::Paper:     hue=42.f;  sat=0.12f; lit=0.88f; break; // 暖米纸色
    case ParticleType::Spark:     hue=18.f;  sat=0.95f; lit=0.62f; break; // 炽热橙红 (自定义色初值)
    case ParticleType::Bird:      hue=30.f;  sat=0.40f; lit=0.60f; break; // 暖棕羽色 (取色器初值; 随机模型用贴图色)
    case ParticleType::Fish:      hue=0.f;   sat=0.00f; lit=0.98f; break; // 鱼群: 中性白(鱼皮贴图自带配色)
    case ParticleType::Rain:      hue=0.f;   sat=0.04f; lit=0.88f; break; // 近无色水
    case ParticleType::SnowHail:      hue=0.f;   sat=0.03f; lit=0.93f; break; // 白冰
    case ParticleType::Lightning: hue=45.f;  sat=0.10f; lit=0.98f; break; // 暖白电弧 (非蓝)
    case ParticleType::Fire:      hue=22.f;  sat=0.95f; lit=0.55f; break; // 深橙焰
    case ParticleType::CloudMist:  // 已并入烟雾 — 与Smoke同色(入口归一化后不可达)
    case ParticleType::Smoke:     hue=25.f;  sat=0.08f; lit=0.22f; break; // 暖灰烟
    case ParticleType::Firework:  hue=8.f;   sat=1.00f; lit=0.50f; break; // 纯红 (S满 L峰)
    case ParticleType::Splash:    hue=195.f; sat=0.22f; lit=0.55f; break; // 玻璃青水体
    case ParticleType::Ripple:    hue=200.f; sat=0.20f; lit=0.52f; break; // 玻璃青水波
    case ParticleType::Leaf:      hue=90.f;  sat=0.70f; lit=0.45f; break;
    case ParticleType::Petal:     hue=340.f; sat=0.80f; lit=0.70f; break;
    default:                      hue=0.f;   sat=0.50f; lit=0.50f; break;
    }
}

bool ParticleTextureManager::init() {
    if (initialized_) return true;
    // 查询硬件上限(atlas尺寸只受硬件限制)
#ifdef FCC_USE_DX11
    // DX域: D3D11无GL_MAX_TEXTURE_SIZE运行期查询 — FL11_x纹理上限恒
    // ≥16384, maxTexDim_默认8192(成员初始化)恒安全, 无需调整
#else
    // (init在owner线程GL上下文内; 无上下文时保持8192兜底)
    {
        GLint md = 0;
        glGetIntegerv(GL_MAX_TEXTURE_SIZE, &md);
        if (md >= 256) maxTexDim_ = md;
    }
#endif
    // 只计算atlas布局 + 预分配GPU纹理, 不生成像素
    // 像素在ensureSlots()中按需生成, 或从cache加载
    // #2572R2: 先恢复启动期持久分配器(dyn_slots.txt v2 name键) — 布局须含
    // 持久段声明(cache可命中); v1(id键)老数据直清, 本跑布局回默认=现状冷启动等价。
    ParticleRegistry::instance().loadPersisted();
    computeLayout();

    // 优先加载预生成的atlas cache (避免运行时逐slot生成)
    // cache路径: exe目录/particle_atlas.cache
    // 增量重建 — atlas cache 自带 MAGIC+VERSION+尺寸+entry布局校验，
    // 版本/布局不匹配时 loadAtlasCache 直接返回 false 走按需重生成，
    // 不再需要构建模式强制删除旧文件（rm -rf .cache 全量重建已一并移除）。
    {
        std::string cacheDir = texCacheDirOf();
        if (!cacheDir.empty()) {
            std::string cachePath = cacheDir + "\\particle_atlas.cache";
            if (loadAtlasCache(cachePath.c_str())) {
                dbgPrint("[ptex] Atlas cache加载成功, 跳过运行时纹理生成\n");
            } else {
                dbgPrint("[ptex] 无Atlas cache (%s), 将按需生成\n", cachePath.c_str());
#ifdef _WIN32
                // (#2758) cache 缺失/布局不符(新装扩展声明了新动态槽段/版本
                // 升级清档) → 后台派生 gen 子进程重生成 atlas cache + 预编译
                // 全部 shader, 下一跑起扩展贴图零解码 — 覆盖无显式触发点的
                // 路径(手工拷入 extensions/ 等); 本跑仍按需生成不受影响
                selfinst::extWarmSchedule("atlas-cache-stale");
#endif
            }
        }
    }

    initialized_ = true;
    return layoutReady_;
}

// ============================================================================
// computeLayout — 只计算atlas布局, 不生成像素数据
// 所有贴图尺寸是固定常量, 不需要实际生成即可计算UV
// ============================================================================
static struct { int w, h; } s_slotDims[TEX_SLOT_CAPACITY];
// #2572R2(bug4): s_slotDims多线程访问 — rpc/lua线程(declareDynSlotDims写,
// getSlotDim读)与owner线程(initSlotDims全量重置/computeLayout/relayout读)
// 并发。无锁时落盘(savePersistedTxt经getSlotDim)读到memset半初始化槽
// (w=0跳过)→镜像碎片化→relayout恢复碎片→declare永changed死循环。
// 锁序(全单向): atlasMtx_→s / registry.mtx_→s / s单独; declare的落盘在
// s锁外(锁内只写dims), savePersistedTxt(registry锁)→getSlotDim(s锁)与
// registerType(registry锁)→declareDynSlotDims(s锁)同序无环。
static std::mutex s_slotDimsMtx;

static void initSlotDims() {
    // #2572R2(bug4): persistedSegs()拿registry锁 — 必须在s锁外取快照:
    // savePersistedTxt持registry锁经getSlotDim拿s锁, 锁内再取registry=ABBA死锁。
    std::vector<ParticleRegistry::PersistedSegView> persistedSnapshot =
        ParticleRegistry::instance().persistedSegs();
    std::lock_guard<std::mutex> dimsLk(s_slotDimsMtx);   // #2572R2(bug4)
    memset(s_slotDims, 0, sizeof(s_slotDims)); // 默认0x0(不放入atlas)
    // 树叶/花瓣: 128x128
    for (int i = 0; i < TEX_LEAF_COUNT; i++) s_slotDims[TEX_LEAF_BASE + i] = {128, 128};
    for (int i = 0; i < TEX_PETAL_COUNT; i++) s_slotDims[TEX_PETAL_BASE + i] = {128, 128};
    // 蒲公英家族: 128x128 (#2432 — 9变体, 槽31弃用)
    for (int i = 0; i < TEX_DAND_COUNT; i++) s_slotDims[TEX_DAND_BASE + i] = {128, 128};
    // 纸片: 128x128
    for (int i = 0; i < 10; i++) s_slotDims[TEX_PAPER_BASE + i] = {128, 128};
    // 流光: 10种发光模型 (萤火虫=case0球光点)
    for (int i = 0; i < 10; i++) s_slotDims[TEX_SPARK_BASE + i] = {128, 128};
    // 飞鸟翅膀: 10种 (atlas 单槽 ≤128)
    for (int i = 0; i < TEX_FLY_COUNT; i++) s_slotDims[TEX_FLY_BASE + i] = {128, 128};
    // 鱼群皮肤: 统一128x128 (与generateFishSkinVariant
    // 内部sz严格一致 — 异步路径memcpy直拷atlas无缩放保护)
    for (int i = 0; i < TEX_FISH_COUNT; i++) s_slotDims[TEX_FISH_BASE + i] = {128, 128};
    // 雨滴: 各只用1个纹理, 128x128
    s_slotDims[TEX_RAIN_BASE + 0] = {128, 128};
    // 雪雹: 10变体贴图槽位, 128x128 (雪flake/冰雹/陨石全覆盖)
    for (int i = 0; i < 10; i++) s_slotDims[TEX_SNOWHAIL_BASE + i] = {128, 128};
    // 闪电: 实时生成, 从atlas删除
    // for LIGHT: 0x0 → 从atlas移除
    // 火焰: 128x128 (所有纹理≤128)
    for (int i = 0; i < 10; i++) s_slotDims[TEX_FIRE_BASE + i] = {128, 128};
    // 蒸汽/烟雾: 体积特效, 从atlas删除
    // for STEAM: 0x0 → 从atlas移除
    // for SMOKE: 0x0 → 从atlas移除
    // 烟花: 64x64
    for (int i = 0; i < 10; i++) s_slotDims[TEX_FW_BASE + i] = {64, 64};
    // 炽热余烬(165): 128x128 (陨石拖尾/溅射专用; slot51白核太窄小quad内不可见)
    s_slotDims[TEX_EMBER] = {128, 128};
    // 鱼眼贴图槽位 (方平面片+alpha-test圆眼); 统一128x128
    // (与generateFishEye内部sz严格一致)
    s_slotDims[TEX_FISH_EYE] = {128, 128};
    // 泡泡薄膜 → (#2439)并入轻飘物家族v9(图集槽31); 独立槽167废弃
    // 静态效果: 128x128 (所有纹理≤128)
    s_slotDims[TEX_LASER] = {128, 128};
    s_slotDims[TEX_INK] = {128, 128};
    s_slotDims[TEX_WATER] = {128, 128};
    s_slotDims[TEX_FROST] = {128, 128};
    s_slotDims[TEX_CRACK] = {128, 128};
    // PERLIN: atlas 噪声槽 ≤128 (独立 perlinNormalTex 仍是 256, 不进 atlas)
    s_slotDims[TEX_PERLIN] = {128, 128};
    // 昆虫翅膀: 蝴蝶PNG进atlas (单边≤128, 超限按比例缩小); 程序化昆虫128x128
    bool anyWingPng = false;
    for (int k = 0; k < TEX_WING_PNG_COUNT; k++) {
        int ww = 0, hh = 0;
        if (ptex::getEmbeddedInsectWingSize(k, &ww, &hh) && ww > 0 && hh > 0) {
            anyWingPng = true;
            s_slotDims[TEX_WING_PNG_BASE + k] = {ww, hh};
        }
    }
    for (int i = 0; i < TEX_INSECT_COUNT; i++) {
        bool usesPng = (i == 0 || i == 1 || i == 2 || i == 3 || i == 8);
        if (usesPng && anyWingPng) continue; // shader从TEX_WING_PNG_BASE采样
        s_slotDims[TEX_INSECT_BASE + i] = {128, 128};
    }
    // Worley噪音纹理: 供炫彩蝶流光UV动画采样
    s_slotDims[TEX_WORLEY_FLOW] = {128, 128};
    // 动态变体槽位 — 预排 (Lua 注册新变体即用;
    // 布局init时定死 → atlas cache 版本号已同步 bump 防旧cache错位)
    for (int i = 0; i < TEX_SLOT_CAPACITY - TEX_DYN_BASE; i++)
        s_slotDims[TEX_DYN_BASE + i] = {128, 128};
    // 动态槽尺寸声明覆盖(槽尺寸禁硬编码) —
    // #2572R2: v2 name键持久化(.cache/dyn_slots.txt)经registry.loadPersisted()
    // 在computeLayout前恢复(启动期唯一持久分配器); 此处应用name→dims到对应槽段
    // (布局即含声明, 无需relayout, cache可命中)。v1(id键)老数据已直清。
    for (const auto& seg : persistedSnapshot) {   // #2572R2(bug4): s锁外快照
        if (seg.base < TEX_DYN_BASE || seg.base + seg.count > TEX_SLOT_CAPACITY)
            continue;
        for (int i = 0; i < seg.count; i++)
            s_slotDims[seg.base + i] = {seg.w, seg.h};
        dbgPrint("[ptex] dyn_slots v2: 持久段%dx%d@%d已应用(布局含声明)\n",
                 seg.w, seg.h, seg.base);
    }
}

// 布局表推送单点 — atlasUVData_/atlasPageData_是UV矩形唯一事实源,
// 双粒子系统(主+FS)各持副本, 布局重算后必须同步否则渲染采错槽。
// 仅在layoutReady_后调用(computeLayout末尾); 系统未初始化时安全跳过。
void ParticleTextureManager::pushAtlasTablesToSystems() {
    std::lock_guard<std::recursive_mutex> atlasLk(atlasMtx_);   // #2347
    if (!layoutReady_ || atlas_.entries.empty()) return;
    const int n = (int)atlas_.entries.size();
    const float* uvs = atlasUVData_.data();
    const int* pages = atlasPageData_.data();
    if (g_particleSystem) {
        g_particleSystem->setAtlasUVs(uvs, n);
        g_particleSystem->setAtlasPages(pages, n);
    }
    if (g_particleSystemFS) {
        g_particleSystemFS->setAtlasUVs(uvs, n);
        g_particleSystemFS->setAtlasPages(pages, n);
    }
}

void ParticleTextureManager::computeLayout() {
    std::lock_guard<std::recursive_mutex> atlasLk(atlasMtx_);   // #2347
    if (layoutReady_) return;
    initSlotDims();

    // 创建dummy textures (只有尺寸, 不分配像素数据) 来计算atlas布局
    // 全容量布局(内置+动态槽) — 动态槽预占位, 注册变体零重建
    ptex::Texture dummyTex[TEX_SLOT_CAPACITY];
    {
        std::lock_guard<std::mutex> dimsLk(s_slotDimsMtx);   // #2572R2(bug4)
        for (int i = 0; i < TEX_SLOT_CAPACITY; i++) {
            dummyTex[i].width = s_slotDims[i].w;
            dummyTex[i].height = s_slotDims[i].h;
            // data保持为空, TextureAtlas::build会跳过空数据的像素拷贝
        }
    }
    // maxDim=硬件限制, 超限内容自动溢出新页
    atlas_ = ptex::TextureAtlas::build(dummyTex, TEX_SLOT_CAPACITY, 2, maxTexDim_);

    // 构建UV数组 + 页号数组(sampler2DArray层号)
    atlasUVData_.resize(atlas_.entries.size() * 4);
    atlasPageData_.resize(atlas_.entries.size());
    for (size_t i = 0; i < atlas_.entries.size(); i++) {
        const auto& e = atlas_.entries[i];
        atlasUVData_[i*4+0] = e.u0;
        atlasUVData_[i*4+1] = e.v0;
        atlasUVData_[i*4+2] = e.u1;
        atlasUVData_[i*4+3] = e.v1;
        atlasPageData_[i] = e.page;
    }

    // 预分配GPU atlas纹理 — 本函数必须保持零GL调用(文档声称任意线程安全):
    // 非GL线程(lua/RPC)首调时无GL上下文, 若在此直接glGenTextures会得
    // atlasTexture_=0 且layoutReady_=true永不重建 → flushPendingUploads
    // 上传泵永久跳过(if(!atlasTexture_)return) + FS采样空纹理=鱼全黑。
    // GPU纹理改由 ensureAtlasGPU() 在GL owner线程懒创建(flushPendingUploads/
    // relayout入口)。
    const int pageW = atlas_.pages.empty() ? 0 : atlas_.pages[0].width;
    const int pageH = atlas_.pages.empty() ? 0 : atlas_.pages[0].height;
    const int pageN = atlas_.pageCount();
    if (pageW <= 0 || pageH <= 0 || pageN <= 0) return;

    layoutReady_ = true;
    dbgPrint("[ptex] computeLayout: atlas %dx%dx%d页(maxDim=%d), %d slots (pixels lazy)\n",
             pageW, pageH, pageN, maxTexDim_, (int)atlas_.entries.size());
    // UV/页号表重算后主动推送双粒子系统 —
    // 推送若只挂在set_pixels/set_texture_fbx/model_to_particle的"上传成功"路径,
    // 稳态上传幂等跳过后不再推送; FS系统(全屏鱼缸等)晚于上传收敛消费时
    // 会持有陈旧矩形表采错槽。布局表变更必经本函数, 此处单点兜底(主+FS同一份表)。
    pushAtlasTablesToSystems();
}

// GPU atlas纹理(2D_ARRAY)懒创建 — 仅owner线程调用
// (flushPendingUploads/relayout; 需GL上下文)。已存在=幂等零操作。
void ParticleTextureManager::ensureAtlasGPU() {
    std::lock_guard<std::recursive_mutex> atlasLk(atlasMtx_);   // #2347
    if (atlasTexture_) return;
    if (!layoutReady_) return;
    const int pageW = atlas_.pages.empty() ? 0 : atlas_.pages[0].width;
    const int pageH = atlas_.pages.empty() ? 0 : atlas_.pages[0].height;
    const int pageN = atlas_.pageCount();
    if (pageW <= 0 || pageH <= 0 || pageN <= 0) return;
#ifdef FCC_USE_DX11
    ensureAtlasGPU_DX();
#else
    ensureGenMipmap();
    glGenTextures(1, &atlasTexture_);
    glBindTexture(GL_TEXTURE_2D_ARRAY, atlasTexture_);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    // 分配纹理数组内存 (nullptr避免上传零数据到GPU)
    pglTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_RGBA8,
                 pageW, pageH, pageN, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glBindTexture(GL_TEXTURE_2D_ARRAY, 0);
    dbgPrint("[ptex] ensureAtlasGPU: 2D_ARRAY %dx%dx%d页 created (handle=%u)\n",
             pageW, pageH, pageN, atlasTexture_);
#endif
}

// ============================================================================
// generateSlotPixels — 生成单个slot的实际像素数据
// 从generateAll()提取, 按slot索引分发到对应的生成函数
// ============================================================================
void ParticleTextureManager::generateSlotPixels(int slot, ptex::Texture& out) {
    if (slot < 0 || slot >= TEX_COUNT) return;
    // 按时间随机化baseSeed, 使每次启动FCC时纹理细节不同
    // (#2595 harness: FCC_PARTICLE_SEED钉定 → f(种子,槽位)确定, 跨进程可比; 未设置零影响)
    uint32_t baseSeed = [slot] {
        long long pin = particleRngSeedPin();
        if (pin < 0) return 12345u + (uint32_t)(rand() % 100000);
        uint64_t x = (uint64_t)pin + (uint64_t)slot * 0x9E3779B97F4A7C15ull + 0x123456789ABCDEFull;
        x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
        x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
        return (uint32_t)((x ^ (x >> 31)) % 100000) + 12345u;
    }();

    // === 10种树叶 (0-9) ===
    if (slot >= TEX_LEAF_BASE && slot < TEX_LEAF_BASE + TEX_LEAF_COUNT) {
        ptex::LeafParams lp; lp.width=128; lp.height=128;
        int i = slot - TEX_LEAF_BASE;
        lp.seed=i+1; lp.aspectRatio=0.5f; lp.serration=0.1f; lp.veins=6;
        switch(i) {
        case 0: lp.hue=128;lp.saturation=0.72f;lp.lightness=0.36f;lp.shape=ptex::LEAF_OBLANCEOLATE;lp.aspectRatio=0.40f;lp.serration=0.0f;lp.veins=9; break; // #2594互换: 竹 — 翠绿
        case 1: lp.hue=8;lp.saturation=0.90f;lp.lightness=0.42f;lp.shape=ptex::LEAF_PALMATE;lp.aspectRatio=1.08f;lp.serration=0.90f;lp.veins=5; break;     // 枫 — 枫叶红
        case 2: lp.hue=98;lp.saturation=0.52f;lp.lightness=0.44f;lp.shape=ptex::LEAF_LANCEOLATE;lp.aspectRatio=0.35f;lp.serration=0.05f;lp.veins=5; break;   // #2594互换: 柳 — 嫩绿
        case 3: lp.hue=75;lp.saturation=0.55f;lp.lightness=0.40f;lp.shape=ptex::LEAF_SYCAMORE;lp.aspectRatio=1.05f;lp.serration=0.90f;lp.veins=5; break;   // 梧桐 — 黄绿
        case 4: lp.hue=115;lp.saturation=0.58f;lp.lightness=0.24f;lp.shape=ptex::LEAF_TRIFOILATE;lp.aspectRatio=1.28f;lp.serration=0.05f;lp.veins=5; break; // 常春藤 — 深绿
        case 5: lp.hue=48;lp.saturation=0.92f;lp.lightness=0.58f;lp.shape=ptex::LEAF_FAN;lp.aspectRatio=1.05f;lp.serration=0.08f;lp.veins=14;lp.veinContrast=0.04f; break; // 银杏 — 金黄
        case 6: lp.hue=108;lp.saturation=0.62f;lp.lightness=0.32f;lp.shape=ptex::LEAF_CORDATE;lp.aspectRatio=1.14f;lp.serration=0.55f;lp.veins=7;lp.veinContrast=0.18f; break; // 桑 — 墨绿
        case 7: lp.hue=102;lp.saturation=0.60f;lp.lightness=0.38f;lp.shape=ptex::LEAF_OVATE;lp.aspectRatio=0.59f;lp.serration=0.40f;lp.veins=8; break;  // 樱桃 — 鲜绿
        case 8: lp.hue=78;lp.saturation=0.50f;lp.lightness=0.34f;lp.shape=ptex::LEAF_OAK;lp.aspectRatio=0.55f;lp.serration=0.20f;lp.veins=8; break;     // 橡树 — 橄榄绿
        case 9: lp.hue=68;lp.saturation=0.52f;lp.lightness=0.46f;lp.shape=ptex::LEAF_ELLIPTIC;lp.aspectRatio=0.65f;lp.serration=0.2f;lp.veins=6; break;  // 桦 — 黄绿
        }
        out = ptex::generateLeaf(lp); return;
    }
    // === 12种花瓣 (10-21) ===
    if (slot >= TEX_PETAL_BASE && slot < TEX_PETAL_BASE + TEX_PETAL_COUNT) {
        ptex::PetalParams pp;
        fillPetalParams(slot - TEX_PETAL_BASE, pp);
        out = ptex::generatePetal(pp); return;
    }
    // 蒲公英: 128x128 (#2432 家族9变体分派, 见generateDandelionVariant)
    if (slot >= TEX_DAND_BASE && slot < TEX_DAND_BASE + TEX_DAND_COUNT) {
        out = ptex::generateDandelionVariant(slot - TEX_DAND_BASE, baseSeed);
        return;
    }
    if (slot == TEX_DAND_BASE + TEX_DAND_COUNT) { return; }  // 槽31弃用(0x0不入atlas)
    // === 10种纸片 (32-41) — #2549: 报纸/纸巾/信纸/废纸×3/彩纸屑×4
    // (原lua/particle-papers.lua程序化贴图C++移植, 确定性) ===
    if (slot >= TEX_PAPER_BASE && slot < TEX_PAPER_BASE + 10) {
        out = ptex::generatePaperVariant(slot - TEX_PAPER_BASE, baseSeed);
        return;
    }
    // === 流光: 只用1个纹理 ===
    if (slot >= TEX_SPARK_BASE && slot < TEX_SPARK_BASE + 10) {
        out = ptex::generateSparkVariant(slot - TEX_SPARK_BASE, baseSeed);
        return;
    }
    // === 炽热余烬165(陨石拖尾/落地爆炸溅射专用) ===
    if (slot == TEX_EMBER) { out = ptex::generateEmberTexture(baseSeed); return; }
    // === 飞鸟: 10种翅膀贴图 ===
    if (slot >= TEX_FLY_BASE && slot < TEX_FLY_BASE + TEX_FLY_COUNT) {
        out = ptex::generateBirdWingVariant(slot - TEX_FLY_BASE, baseSeed);
        return;
    }
    // === 鱼群皮肤: 10种鱼全程序化生成 ===
    // 5真实物种皮肤 + 5鱼群dup槽(兼容旧存档textureIndex 5-9, cs_emit映射渲染texIdx)
    if (slot >= TEX_FISH_BASE && slot < TEX_FISH_BASE + 10) {
        out = ptex::generateFishSkinVariant(slot - TEX_FISH_BASE, baseSeed);
        return;
    }
    // === 鱼眼贴图(方平面片+alpha-test圆眼) ===
    if (slot == TEX_FISH_EYE) { out = ptex::generateFishEye(baseSeed); return; }
    // === 泡泡薄膜 → (#2439)并入家族v9, 见generateDandelionVariant分派 ===
    // === 10种雨滴 (73-82) ===
    // === 雨滴: 只用1个纹理 ===
    if (slot == TEX_RAIN_BASE + 0) { out = ptex::generateRainVariant(0, baseSeed); return; }
    if (slot > TEX_RAIN_BASE && slot < TEX_RAIN_BASE + 10) { return; }
    // === 雪雹: 冰雹槽位10变体 (雪flake/冰雹/陨石) ===
    if (slot >= TEX_SNOWHAIL_BASE && slot < TEX_SNOWHAIL_BASE + 10) { out = ptex::generateSnowBoltVariant(slot-TEX_SNOWHAIL_BASE, baseSeed); return; }
    // 闪电: 实时生成, 不放入atlas
    if (slot >= TEX_LIGHT_BASE && slot < TEX_LIGHT_BASE + 10) { return; }
    // === 10种火焰 (103-112) ===
    if (slot >= TEX_FIRE_BASE && slot < TEX_FIRE_BASE + 10) {
        int i=slot-TEX_FIRE_BASE; ptex::FireParams fp; fp.width=128; fp.height=128; fp.seed=baseSeed+i*11; fp.intensity=0.85f+i*0.03f; fp.turbulenceScale=3.0f+i*0.3f;
        out = ptex::generateFire(fp); return;
    }
    // 云雾/烟雾: 体积特效, 不放入atlas
    if (slot >= TEX_CLOUDMIST_BASE && slot < TEX_CLOUDMIST_BASE + 10) { return; }
    if (slot >= TEX_SMOKE_BASE && slot < TEX_SMOKE_BASE + 10) { return; }
    // === 10种烟花 (133-142) ===
    if (slot >= TEX_FW_BASE && slot < TEX_FW_BASE + 10) { out = ptex::generateFireworkVariant(slot-TEX_FW_BASE, baseSeed); return; }
    // === 静态效果 (143-148) ===
    switch(slot) {
    case TEX_LASER: { ptex::LaserParams lp; lp.width=128; lp.height=128; out=ptex::generateLaser(lp); return; }
    case TEX_INK: { ptex::InkParams ip; ip.width=128; ip.height=128; out=ptex::generateInk(ip); return; }
    case TEX_WATER: { ptex::WaterParams wp; wp.width=128; wp.height=128; out=ptex::generateWater(wp); return; }
    case TEX_FROST: { ptex::FrostedGlassParams fp; fp.width=128; fp.height=128; out=ptex::generateFrostedGlass(fp); return; }
    case TEX_CRACK: { ptex::CrackParams cp; cp.width=128; cp.height=128; out=ptex::generateCrack(cp); return; }
    case TEX_PERLIN: out=ptex::generatePerlin(128,128,baseSeed,4.0f,5); return;
    }
    // === 10种昆虫 (148-157) + 6张蝴蝶PNG原图 (159-164) ===
    if (slot >= TEX_INSECT_BASE && slot < TEX_INSECT_BASE + TEX_INSECT_COUNT) {
        int vi = slot - TEX_INSECT_BASE;
        bool usesPng = (vi == 0 || vi == 1 || vi == 2 || vi == 3 || vi == 8);
        int ww = 0, hh = 0;
        if (usesPng && ptex::getEmbeddedInsectWingSize(0, &ww, &hh) && ww > 0) return;
        out = ptex::generateInsectVariant(vi, baseSeed); return;
    }
    if (slot >= TEX_WING_PNG_BASE && slot < TEX_WING_PNG_BASE + TEX_WING_PNG_COUNT) {
        out = ptex::loadEmbeddedInsectWing(slot - TEX_WING_PNG_BASE); return;
    }
    // === Worley流光噪音纹理 ===
    if (slot == TEX_WORLEY_FLOW) {
        out = ptex::generateWorleyFlow(128, 128); return;
    }
}

// ============================================================================
// uploadSlotToGPU — 将单个slot的像素上传到atlas纹理的对应位置
// ============================================================================
void ParticleTextureManager::uploadSlotToGPU(int slot, const ptex::Texture& tex) {
    std::lock_guard<std::recursive_mutex> atlasLk(atlasMtx_);   // #2347
    if (slot < 0 || slot >= (int)atlas_.entries.size()) return;
    const auto& e = atlas_.entries[slot];
    if (e.page < 0 || e.page >= atlas_.pageCount()) return;
    // 拷贝像素到atlas CPU缓冲
    for (int y = 0; y < tex.height; y++) {
        memcpy(atlas_.pages[e.page].pixel(e.x, e.y + y), tex.pixel(0, y), tex.width * 4);
    }
    // 上传到GPU (2D_ARRAY分层)
#ifdef FCC_USE_DX11
    // UpdateSubresource带Box=区域上传(GL TexSubImage3D同语义);
    // subresource = mip0 × arraySlice(页)
    if (!atlasTexD_ || !g_dx11.context) return;
    UINT mips = 0;   // MipLevels=0创建的纹理查实际链长
    D3D11_TEXTURE2D_DESC td = {};
    atlasTexD_->GetDesc(&td);
    mips = td.MipLevels;
    UINT sub = D3D11CalcSubresource(0, (UINT)e.page, mips);
    D3D11_BOX box;
    box.left = (UINT)e.x; box.top = (UINT)e.y; box.front = 0;
    box.right = (UINT)(e.x + tex.width);
    box.bottom = (UINT)(e.y + tex.height);
    box.back = 1;
    g_dx11.context->UpdateSubresource(atlasTexD_, sub, &box, tex.data.data(),
                                      tex.width * 4, 0);
#else
    glBindTexture(GL_TEXTURE_2D_ARRAY, atlasTexture_);
    pglTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, e.x, e.y, e.page,
                    tex.width, tex.height, 1,
                    GL_RGBA, GL_UNSIGNED_BYTE, tex.data.data());
    glBindTexture(GL_TEXTURE_2D_ARRAY, 0);
#endif
}

// ============================================================================
// 异步纹理生成 — 后台worker线程
// ============================================================================
void ParticleTextureManager::startWorker() {
    if (workerStarted_) return;
    shutdownFlag_ = false;
    workerThread_ = std::thread(&ParticleTextureManager::workerLoop, this);
    workerStarted_ = true;
    dbgPrint("[ptex] async worker thread started\n");
}

// 负数哨兵slot: perlin独立纹理复用worker队列 (防首次cache缺失卡主线程)
static constexpr int kSlotPerlinTex = -2;
// 前向声明 (定义在 Perlin cache 段)
static bool saveTextureCacheFile(const char* path, const ptex::Texture& tex);

void ParticleTextureManager::workerLoop() {
    setBgThreadPriority();  // #2654: 纹理CPU生成让路视频解码/渲染前台线程
    while (true) {
        int slot;
        {
            std::unique_lock<std::mutex> lk(asyncMutex_);
            asyncCV_.wait(lk, [this] { return shutdownFlag_ || !pendingSlots_.empty(); });
            if (shutdownFlag_ && pendingSlots_.empty()) return;
            if (pendingSlots_.empty()) continue;
            slot = pendingSlots_.front();
            pendingSlots_.pop();
        }
        if (slot == kSlotPerlinTex) {
            // 后台生成perlin CPU像素 (CPU-only, 线程安全), 并尝试写cache自愈
            double t0 = platformGetTime();
            ptex::Texture tex = ptex::generatePerlinNormalCPU();
            bool selfHeal = false;
            if (tex.valid()) {
                // 自愈: cache缺失才写盘 (与--gen-shader-cache产物同格式)
                std::string cacheDir = texCacheDirOf();
                if (!cacheDir.empty()) {
                        std::string p = cacheDir + "\\particle_perlin.cache";
                        DWORD attr = GetFileAttributesA(p.c_str());
                        if (attr == INVALID_FILE_ATTRIBUTES) {
                            selfHeal = saveTextureCacheFile(p.c_str(), tex);
                        }
                }
            }
            {
                std::lock_guard<std::mutex> lk(asyncMutex_);
                perlinPending_ = std::move(tex);
                perlinState_ = 2; // CPU就绪, 等主线程GL上传
                if (selfHeal) perlinSaved_ = true;
            }
            dbgPrint("[ptex] Perlin法线贴图后台生成完成 (%.0fms%s)\n",
                     (platformGetTime() - t0) * 1000.0,
                     selfHeal ? ", cache已自愈写盘" : "");
            continue;
        }
        // 后台线程执行CPU密集的纹理生成 (无GL调用, 线程安全)
        ptex::Texture tex;
        generateSlotPixels(slot, tex);
        {
            std::lock_guard<std::mutex> lk(asyncMutex_);
            completedTextures_.push_back({slot, std::move(tex)});
        }
    }
}

// ============================================================================
// ensureSlots — 异步: 将指定范围贴图加入后台生成队列, 不阻塞调用线程
// ============================================================================
void ParticleTextureManager::ensureSlots(int baseSlot, int count) {
    if (!layoutReady_) computeLayout();
    if (!workerStarted_) startWorker();
    int end = std::min(baseSlot + count, TEX_SLOT_CAPACITY);
    int enqueued = 0;
    {
        std::lock_guard<std::mutex> lk(asyncMutex_);
        for (int slot = std::max(0, baseSlot); slot < end; slot++) {
            // 动态域槽(≥TEX_DYN_BASE)内容的
            // 唯一来源=外部上传(set_pixels/set_texture_fbx)。程序化生成会与
            // 异步上传形成"后到者胜"覆盖竞争(register_type/emitters.add/
            // applyTypeDefaults都会调ensureSlots) — worker慢一拍会把lua刚传的
            // 鱼贴图覆盖成程序生成图。动态域跳过生成, 槽rect由computeLayout
            // 预排(上传前即有效)。
            if (slot >= TEX_DYN_BASE) continue;
            if (slotGenerated_[slot] || slotQueued_[slot]) continue;
            pendingSlots_.push(slot);
            slotQueued_[slot] = true;
            enqueued++;
        }
    }
    if (enqueued > 0) {
        asyncCV_.notify_one();
        dbgPrint("[ptex] ensureSlots(%d,%d): enqueued %d slots to async worker\n",
                 baseSlot, count, enqueued);
    }
}

// ============================================================================
// ensureSlotsSync — 同步生成(仅测试代码使用): 阻塞直到所有贴图生成+拷贝完成
// ============================================================================
void ParticleTextureManager::ensureSlotsSync(int baseSlot, int count) {
    std::lock_guard<std::recursive_mutex> atlasLk(atlasMtx_);   // #2347
    if (!layoutReady_) computeLayout();
    int end = std::min(baseSlot + count, TEX_SLOT_CAPACITY);
    for (int slot = std::max(0, baseSlot); slot < end; slot++) {
        if (!slotGenerated_[slot]) {
            ptex::Texture tex;
            generateSlotPixels(slot, tex);
            if (tex.valid() && slot < (int)atlas_.entries.size()) {
                const auto& e = atlas_.entries[slot];
                if (e.page >= 0 && e.page < atlas_.pageCount()) {
                    int copyW = std::min(tex.width, e.w);
                    int copyH = std::min(tex.height, e.h);
                    for (int y = 0; y < copyH; y++) {
                        memcpy(atlas_.pages[e.page].pixel(e.x, e.y + y),
                               tex.pixel(0, y), copyW * 4);
                    }
                }
            }
            slotGenerated_[slot] = true;
        }
        slotUploaded_[slot] = false;
        slotUploadRow_[slot] = 0;   // #2654 行带进度归零(新像素从头传)
        pendingUploadStart_ = std::min(pendingUploadStart_, slot);
        pendingUploadEnd_ = std::max(pendingUploadEnd_, slot + 1);
    }
}

// ============================================================================
// flushPendingUploads — 拾取worker完成的纹理 + 批量上传GPU (必须在GL上下文中调用)
// ============================================================================
void ParticleTextureManager::flushPendingUploads(int maxSlots, size_t maxBytes) {
    std::lock_guard<std::recursive_mutex> atlasLk(atlasMtx_);   // #2347
    // 媒体前台期(#2654): 视频/动图播放时粒子渲染已被门控暂停, 图集物化是纯
    // 后台准备 → relayout(582MB CPU页+GPU纹理重建)与perlin上传让路, 退出媒体
    // 后的帧再付账; relayoutPending_保持排队, 上传泵整体跳过。
    const bool media = mediaForegroundBusy();
    if (relayoutPending_) {
        if (media) return;
        relayout();
    }

    // 0. 拾取后台生成的perlin独立纹理并上传GPU (主线程GL上下文; 预算外延后)
    uploadPendingIndependents(maxBytes);

    // 1. 拾取worker线程完成的纹理, 拷贝到atlas CPU缓冲
    // #2269/#2654: maxBytes>0时按预算部分拾取 — 超预算的大槽(2048x2048=16MB)
    // 留在队列, 退出媒体后快传; 避免主线程单帧整槽memcpy抢前台CPU。
    size_t uploadUsed = 0;
    {
        std::vector<std::pair<int, ptex::Texture>> completed;
        {
            std::lock_guard<std::mutex> lk(asyncMutex_);
            if (!completedTextures_.empty()) {
                if (maxBytes == 0) {
                    completed.swap(completedTextures_);
                } else {
                    // 预算内拾取 + #2654按需门: 本帧没用到的槽(!slotNeeded)留在
                    // 队列, 用到时才拷CPU+传GPU。倒序erase保索引有效。
                    // #2766大槽死锁修复: 旧逻辑"超预算即break"对**单张超预算**
                    // 的needed槽(2048x2048=16MB>8MB)是死锁 — 首张就break, 贴图
                    // 永远进不了CPU页, 上传段行带流式永远轮不到(m2p大贴图=
                    // 粒子空贴图不显示根因)。推进保证: 本帧尚未拾取任何槽时
                    // 首张超预算槽强制拾取(交行带流式分帧推进), 已拾取过则停。
                    std::vector<size_t> take;
                    size_t bytes = 0;
                    for (size_t i = 0; i < completedTextures_.size(); i++) {
                        if (!slotNeeded(completedTextures_[i].first)) continue;
                        const size_t b = completedTextures_[i].second.data.size();
                        if (bytes + b > maxBytes && !take.empty())
                            break;   // 预算用尽=本帧停(下帧续)
                        bytes += b;
                        take.push_back(i);
                        if (bytes >= maxBytes) break;
                    }
                    completed.reserve(take.size());
                    for (size_t i : take) completed.push_back(std::move(completedTextures_[i]));
                    for (auto it = take.rbegin(); it != take.rend(); ++it)
                        completedTextures_.erase(completedTextures_.begin() + *it);
                }
            }
        }
        for (auto& [slot, tex] : completed) {
            if (tex.valid() && slot < (int)atlas_.entries.size()) {
                const auto& e = atlas_.entries[slot];
                if (e.page >= 0 && e.page < atlas_.pageCount()) {
                    for (int y = 0; y < tex.height; y++) {
                        memcpy(atlas_.pages[e.page].pixel(e.x, e.y + y),
                               tex.pixel(0, y), tex.width * 4);
                    }
                }
            }
            slotGenerated_[slot] = true;
            slotQueued_[slot] = false;
            if (!slotUploaded_[slot]) {
                slotUploadRow_[slot] = 0;   // 新像素从头传
                pendingUploadStart_ = std::min(pendingUploadStart_, slot);
                pendingUploadEnd_ = std::max(pendingUploadEnd_, slot + 1);
            }
        }
        if (!completed.empty())
            dbgPrint("[ptex] flushPendingUploads: picked up %d completed textures from worker\n",
                      (int)completed.size());
    }

    // 2. 上传待上传区域到GPU
    if (pendingUploadStart_ >= pendingUploadEnd_) return;
    // GPU纹理自愈懒创建 — computeLayout若曾在非GL线程首调, atlasTexture_
    // 会保持0且上传泵永久跳过(仅FS发射器场景鱼全黑); 此处恢复
    ensureAtlasGPU();
    if (!atlasTexture_) return;

#ifdef FCC_USE_DX11
    UINT mips = 1;
    if (atlasTexD_) {
        D3D11_TEXTURE2D_DESC td = {};
        atlasTexD_->GetDesc(&td);
        mips = td.MipLevels;
    }
    auto uploadBand = [&](int page, int x, int yTop, int w, int rows,
                          const uint8_t* px) {
        if (!atlasTexD_ || !g_dx11.context) return;
        UINT sub = D3D11CalcSubresource(0, (UINT)page, mips);
        D3D11_BOX box;
        box.left = (UINT)x; box.top = (UINT)yTop; box.front = 0;
        box.right = (UINT)(x + w); box.bottom = (UINT)(yTop + rows);
        box.back = 1;
        g_dx11.context->UpdateSubresource(atlasTexD_, sub, &box, px,
                                          (UINT)(w * 4), 0);
    };
#else
    glBindTexture(GL_TEXTURE_2D_ARRAY, atlasTexture_);
    auto uploadBand = [&](int page, int x, int yTop, int w, int rows,
                          const uint8_t* px) {
        pglTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, x, yTop, page, w, rows, 1,
                         GL_RGBA, GL_UNSIGNED_BYTE, px);
    };
#endif

    // #2269 maxSlots>0=每帧处理槽数上限; #2654 maxBytes>0=每帧上传字节预算,
    // 单槽按行带(row-band)流式跨帧推进 —— 旧实现把16MB大槽整槽一次性
    // UpdateSubresource(实测22-41ms尖峰+驱动串行等待→视频Present掉到23fps)。
    // 整槽完成才置slotUploaded_; 未完成槽保留进度(slotUploadRow_)下帧续传。
    std::vector<int> touched;
    int remainingMin = TEX_SLOT_CAPACITY, remainingMax = -1;
    int fullyUploaded = 0;
    for (int slot = pendingUploadStart_; slot < pendingUploadEnd_; slot++) {
        if (slotUploaded_[slot] || !slotGenerated_[slot]) continue;
        // #2654风主令·按需: 本帧粒子没采样的槽不上传(留pending范围, 用到时再传);
        // maxSlots=-1(legacy全量路径)不受门限。
        if (maxSlots != -1 && !slotNeeded(slot)) {
            remainingMin = std::min(remainingMin, slot);
            remainingMax = std::max(remainingMax, slot + 1);
            continue;
        }
        if (maxSlots > 0 && (int)touched.size() >= maxSlots) {
            remainingMin = std::min(remainingMin, slot);
            remainingMax = std::max(remainingMax, slot + 1);
            continue;
        }
        if (slot >= (int)atlas_.entries.size()) continue;   // 布局未就绪=无entry可传
        const auto& e = atlas_.entries[slot];
        if (e.page < 0 || e.page >= atlas_.pageCount()) continue;
        const ptex::Texture& pageTex = atlas_.pages[e.page];
        // 页内越界钳制(声明变化窗口期防御)
        const int minX = std::max(0, std::min(e.x, pageTex.width - 1));
        const int minY = std::max(0, std::min(e.y, pageTex.height - 1));
        const int maxX = std::min(e.x + e.w, pageTex.width);
        const int maxY = std::min(e.y + e.h, pageTex.height);
        const int regionW = maxX - minX, regionH = maxY - minY;
        if (regionW <= 0 || regionH <= 0) continue;
        const int row0 = std::max(0, std::min(slotUploadRow_[slot], regionH));
        const size_t rowBytes = (size_t)regionW * 4;
        int rows = regionH - row0;
        if (maxBytes > 0) {
            const size_t left = uploadUsed < maxBytes ? maxBytes - uploadUsed : 0;
            rows = (int)std::min<size_t>(regionH - row0, left / rowBytes);
            if (rows <= 0 && touched.empty()) rows = 1;   // 本帧首个槽: 至少一行=推进保证
            if (rows <= 0) {
                remainingMin = std::min(remainingMin, slot);
                remainingMax = std::max(remainingMax, slot + 1);
                continue;
            }
        }
        std::vector<uint8_t> band((size_t)rows * rowBytes);
        for (int y = 0; y < rows; y++) {
            memcpy(&band[(size_t)y * rowBytes], pageTex.pixel(minX, minY + row0 + y),
                   rowBytes);
        }
        uploadBand(e.page, minX, minY + row0, regionW, rows, band.data());
        uploadUsed += (size_t)rows * rowBytes;
        touched.push_back(slot);
        slotUploadRow_[slot] = row0 + rows;
        if (slotUploadRow_[slot] >= regionH) {
            slotUploaded_[slot] = true;
            slotUploadRow_[slot] = 0;
            slotRequested_[slot] = false;   // #2654 外部请求已兑现
            ++fullyUploaded;
            dbgPrint("[ptex] flushPendingUploads: slot %d, page %d region (%d,%d %dx%d)\n",
                     slot, e.page, minX, minY, regionW, regionH);
        } else {
            remainingMin = std::min(remainingMin, slot);
            remainingMax = std::max(remainingMax, slot + 1);
            dbgPrint("[ptex] flushPendingUploads: slot %d page %d 行带 %d/%d (%dx%d)\n",
                     slot, e.page, slotUploadRow_[slot], regionH, regionW, regionH);
        }
    }

#ifndef FCC_USE_DX11
    // 单层mip无mip链可生成(GL版同构: 有整槽上传才生成mip, #2159)
    if (fullyUploaded > 0 && pglGenerateMipmap) pglGenerateMipmap();
    glBindTexture(GL_TEXTURE_2D_ARRAY, 0);
#endif

    // #2269/#2654 分帧: 有剩余(含行带未完成槽) → 保留范围下帧继续; 全完成 → 复位。
    // (worker中途完成的新slot会extend范围, 与保留范围自然合流)
    if (remainingMax > remainingMin) {
        pendingUploadStart_ = remainingMin;
        pendingUploadEnd_ = remainingMax;
    } else {
        pendingUploadStart_ = TEX_SLOT_CAPACITY;
        pendingUploadEnd_ = 0;
    }
}

bool ParticleTextureManager::hasPendingAtlasUploads() {
    // #2766: completedTextures_队列里slotRequested槽(外部set_pixels/m2p提交
    // 未拾取的, 含超预算大槽)也算待上传 — 旧版只看pendingUpload区间, 队列
    // 积压被无视→启动收尾stage35提前"全量上传完成", 大贴图拾取被无限推迟。
    {
        std::lock_guard<std::mutex> lk(asyncMutex_);
        for (const auto& p : completedTextures_)
            if (slotRequested_[p.first]) return true;
    }
    if (pendingUploadStart_ >= pendingUploadEnd_) return false;
    // #2654按需门: 未用到的槽不算"待上传"(否则收尾stage35永远等不到排空)
    for (int slot = pendingUploadStart_; slot < pendingUploadEnd_; slot++)
        if (!slotUploaded_[slot] && slotGenerated_[slot] && slotNeeded(slot)) return true;
    return false;
}

void ParticleTextureManager::generateAll() {
    std::lock_guard<std::recursive_mutex> atlasLk(atlasMtx_);   // #2347
    // 生成所有148张贴图: 10叶+12瓣+10蒲公英+10纸+10流光+10萤火虫+10雪+10雨+10冰+10闪电+10火+10蒸+10烟+10烟花 + 6静态
    ptex::Texture textures[TEX_COUNT];
    uint32_t baseSeed = 12345;

    // === 10种树叶 (TEX_LEAF_BASE=0..9) — 经典默认色 ===
    { ptex::LeafParams lp; lp.width=128; lp.height=128;
      // 0: 柳叶 — #2594风主令: 与竹叶互换, 现为竹(倒披针形/羽状脉/翠绿)参数组
      lp.seed=3;lp.hue=128;lp.saturation=0.72f;lp.lightness=0.36f;lp.shape=ptex::LEAF_OBLANCEOLATE;lp.aspectRatio=0.40f;lp.serration=0.0f;lp.veins=9;textures[0]=ptex::generateLeaf(lp);
      // 1: 枫叶 — 枫叶红
      lp.seed=2;lp.hue=8;lp.saturation=0.90f;lp.lightness=0.42f;lp.shape=ptex::LEAF_PALMATE;lp.aspectRatio=1.08f;lp.serration=0.90f;lp.veins=5;textures[1]=ptex::generateLeaf(lp);
      // 2: 竹叶 — #2594风主令: 与柳叶互换, 现为柳(披针形/平行脉/嫩绿)参数组
      lp.seed=1;lp.hue=98;lp.saturation=0.52f;lp.lightness=0.44f;lp.shape=ptex::LEAF_LANCEOLATE;lp.aspectRatio=0.35f;lp.serration=0.05f;lp.veins=5;textures[2]=ptex::generateLeaf(lp);
      // 3: 梧桐叶 — 黄绿
      lp.seed=4;lp.hue=75;lp.saturation=0.55f;lp.lightness=0.40f;lp.shape=ptex::LEAF_SYCAMORE;lp.aspectRatio=1.05f;lp.serration=0.90f;lp.veins=5;textures[3]=ptex::generateLeaf(lp);
      // 4: 常春藤 — 深绿
      lp.seed=5;lp.hue=115;lp.saturation=0.58f;lp.lightness=0.24f;lp.shape=ptex::LEAF_TRIFOILATE;lp.aspectRatio=1.28f;lp.serration=0.05f;lp.veins=5;textures[4]=ptex::generateLeaf(lp);
      // 5: 银杏叶 — 金黄
      lp.seed=6;lp.hue=48;lp.saturation=0.92f;lp.lightness=0.58f;lp.shape=ptex::LEAF_FAN;lp.aspectRatio=1.05f;lp.serration=0.08f;lp.veins=14;lp.veinContrast=0.04f;textures[5]=ptex::generateLeaf(lp);
      // 6: 桑叶 — 墨绿
      lp.seed=7;lp.hue=108;lp.saturation=0.62f;lp.lightness=0.32f;lp.shape=ptex::LEAF_CORDATE;lp.aspectRatio=1.14f;lp.serration=0.55f;lp.veins=7;lp.veinContrast=0.18f;textures[6]=ptex::generateLeaf(lp);
      // 7: 樱桃叶 — 鲜绿
      lp.seed=8;lp.hue=102;lp.saturation=0.60f;lp.lightness=0.38f;lp.shape=ptex::LEAF_OVATE;lp.aspectRatio=0.59f;lp.serration=0.40f;lp.veins=8;textures[7]=ptex::generateLeaf(lp);
      // 8: 橡树叶 — 橄榄绿
      lp.seed=9;lp.hue=78;lp.saturation=0.50f;lp.lightness=0.34f;lp.shape=ptex::LEAF_OAK;lp.aspectRatio=0.55f;lp.serration=0.20f;lp.veins=8;textures[8]=ptex::generateLeaf(lp);
      // 9: 桦树叶 — 黄绿
      lp.seed=10;lp.hue=68;lp.saturation=0.52f;lp.lightness=0.46f;lp.shape=ptex::LEAF_ELLIPTIC;lp.aspectRatio=0.65f;lp.serration=0.2f;lp.veins=6;textures[9]=ptex::generateLeaf(lp);
    }
    // === 12种花瓣 (TEX_PETAL_BASE=10..21) — 真实轮廓/比例 + 经典色 ===
    for (int i = 0; i < TEX_PETAL_COUNT; i++) {
        ptex::PetalParams pp;
        fillPetalParams(i, pp);
        textures[TEX_PETAL_BASE + i] = ptex::generatePetal(pp);
    }
    dbgPrint("[ptex] generateAll: leaves+petals done\n"); fflush(stderr);
    dbgPrint("[ptex] generateAll: leaves+petals done\n"); fflush(stderr);
    // === 蒲公英家族9变体 (TEX_DAND_BASE=22..30, #2432分派) ===
    for(int i=0;i<TEX_DAND_COUNT;i++) textures[TEX_DAND_BASE+i]=ptex::generateDandelionVariant(i,baseSeed);
    dbgPrint("[ptex] generateAll: dandelion done\n"); fflush(stderr);
    // === 10种纸片 (TEX_PAPER_BASE=32..41) — #2549: 报纸/纸巾/信纸/废纸×3/
    // 彩纸屑×4(红/金/蓝/彩虹), 原lua/particle-papers.lua生成器C++移植 ===
    for (int i = 0; i < 10; i++)
        textures[TEX_PAPER_BASE + i] = ptex::generatePaperVariant(i, baseSeed);
    // === 流光: 只用1个纹理 ===
    for(int i=0;i<10;i++) textures[TEX_SPARK_BASE+i]=ptex::generateSparkVariant(i,baseSeed);
    dbgPrint("[ptex] generateAll: spark done\n"); fflush(stderr);
    // === 飞鸟: 10种翅膀贴图 ===
    for(int i=0;i<TEX_FLY_COUNT;i++) textures[TEX_FLY_BASE+i]=ptex::generateBirdWingVariant(i,baseSeed);
    dbgPrint("[ptex] generateAll: bird wings done\n"); fflush(stderr);
    // === 鱼群皮肤槽位: 全程序化生成 ===
    for(int i=0;i<10;i++) textures[TEX_FISH_BASE+i]=ptex::generateFishSkinVariant(i,baseSeed);
    dbgPrint("[ptex] generateAll: fish skin done\n"); fflush(stderr);
    // === 鱼眼贴图(方平面片+alpha-test圆眼) ===
    textures[TEX_FISH_EYE]=ptex::generateFishEye(baseSeed);
    dbgPrint("[ptex] generateAll: fish eye done\n"); fflush(stderr);
    // === 雨滴: 只用1个纹理 ===
    textures[TEX_RAIN_BASE]=ptex::generateRainVariant(0,baseSeed);
    dbgPrint("[ptex] generateAll: rain done\n"); fflush(stderr);
    // === 雪雹: 冰雹槽位10变体 ===
    for(int i=0;i<10;i++) textures[TEX_SNOWHAIL_BASE+i]=ptex::generateSnowBoltVariant(i,baseSeed);
    dbgPrint("[ptex] generateAll: snowbolt done\n"); fflush(stderr);
    // 闪电: 实时生成, 不进atlas (与 computeLayout 0x0 一致, 且单槽≤128)
    // === 10种火焰 (TEX_FIRE_BASE) ===
    for(int i=0;i<10;i++){ ptex::FireParams fp; fp.width=128; fp.height=128; fp.seed=baseSeed+i*11; fp.intensity=0.85f+i*0.03f; fp.turbulenceScale=3.0f+i*0.3f; textures[TEX_FIRE_BASE+i]=ptex::generateFire(fp); }
    // 云雾/烟雾(#2641合并): 体积特效, 不进atlas (与 computeLayout 0x0 一致)
    // 纯体积渲染(volCloudCore raymarch), 无2D贴图 — 旧 generateSmokeVariant 已删除
    // === 10种烟花 (TEX_FW_BASE) ===
    for(int i=0;i<10;i++) textures[TEX_FW_BASE+i]=ptex::generateFireworkVariant(i,baseSeed);
    // === 静态效果贴图 (142..147) — 128x128 ===
    { ptex::LaserParams lp; lp.width=128; lp.height=128; textures[TEX_LASER]=ptex::generateLaser(lp); }
    { ptex::InkParams ip; ip.width=128; ip.height=128; textures[TEX_INK]=ptex::generateInk(ip); }
    { ptex::WaterParams wp; wp.width=128; wp.height=128; textures[TEX_WATER]=ptex::generateWater(wp); }
    { ptex::FrostedGlassParams fp; fp.width=128; fp.height=128; textures[TEX_FROST]=ptex::generateFrostedGlass(fp); }
    { ptex::CrackParams cp; cp.width=128; cp.height=128; textures[TEX_CRACK]=ptex::generateCrack(cp); }
    textures[TEX_PERLIN]=ptex::generatePerlin(128,128,42,4.0f,5);
    // === 10种昆虫 (TEX_INSECT_BASE) + 6张蝴蝶PNG原图 ===
    for(int i=0;i<TEX_INSECT_COUNT;i++) {
        bool usesPng = (i == 0 || i == 1 || i == 2 || i == 3 || i == 8);
        int ww = 0, hh = 0;
        if (usesPng && ptex::getEmbeddedInsectWingSize(0, &ww, &hh) && ww > 0) continue;
        textures[TEX_INSECT_BASE+i]=ptex::generateInsectVariant(i,baseSeed);
    }
    for(int k=0;k<TEX_WING_PNG_COUNT;k++)
        textures[TEX_WING_PNG_BASE+k]=ptex::loadEmbeddedInsectWing(k);
    // === Worley流光噪音纹理 ===
    textures[TEX_WORLEY_FLOW]=ptex::generateWorleyFlow(128,128);
    dbgPrint("[ptex] generateAll: all textures generated, building atlas...\n"); fflush(stderr);

    // 构建2D图集
    atlas_ = ptex::TextureAtlas::build(textures, TEX_COUNT, 2, maxTexDim_);

    // 诊断
    for (int i = 0; i < TEX_COUNT && i < (int)atlas_.entries.size(); i++) {
        const auto& e = atlas_.entries[i];
        if (e.page < 0 || e.page >= atlas_.pageCount()) continue;
        const ptex::Texture& pg = atlas_.pages[e.page];
        int nonZero = 0, total = 0, maxA = 0;
        for (int y = 0; y < e.h && (e.y + y) < pg.height; y++) {
            for (int x = 0; x < e.w && (e.x + x) < pg.width; x++) {
                const uint8_t* px = pg.pixel(e.x + x, e.y + y);
                total++;
                if (px[3] > 0) { nonZero++; if (px[3] > maxA) maxA = px[3]; }
            }
        }
        if (maxA == 0 || (i >= 40 && i < 60) || (i >= 90 && i < 146))
            dbgPrint("[particle_tex] slot=%d atlas(%d,%d %dx%d) alphaNonZero=%d/%d maxA=%d\n",
                     i, e.x, e.y, e.w, e.h, nonZero, total, maxA);
    }

    // 构建紧凑UV数组 + 页号数组
    atlasUVData_.resize(atlas_.entries.size() * 4);
    atlasPageData_.resize(atlas_.entries.size());
    for (size_t i = 0; i < atlas_.entries.size(); i++) {
        const auto& e = atlas_.entries[i];
        atlasUVData_[i*4+0] = e.u0;
        atlasUVData_[i*4+1] = e.v0;
        atlasUVData_[i*4+2] = e.u1;
        atlasUVData_[i*4+3] = e.v1;
        atlasPageData_[i] = e.page;
    }
}

void ParticleTextureManager::uploadToGPU() {
    std::lock_guard<std::recursive_mutex> atlasLk(atlasMtx_);   // #2347
    // 2D_ARRAY全量上传(层=页)
    if (atlas_.pages.empty()) return;
    const int pageW = atlas_.pages[0].width;
    const int pageH = atlas_.pages[0].height;
    if (pageW <= 0 || pageH <= 0) return;
#ifdef FCC_USE_DX11
    // DX: 重建纹理(全mip链)后逐页整层UpdateSubresource+一次GenerateMips
    releaseAtlasGPU_DX();
    ensureAtlasGPU_DX();
    if (!atlasTexD_ || !g_dx11.context) return;
    UINT mips = 1;
    {
        D3D11_TEXTURE2D_DESC td = {};
        atlasTexD_->GetDesc(&td);
        mips = td.MipLevels;
    }
    for (size_t p = 0; p < atlas_.pages.size(); p++) {
        UINT sub = D3D11CalcSubresource(0, (UINT)p, mips);
        g_dx11.context->UpdateSubresource(
            atlasTexD_, sub, nullptr, atlas_.pages[p].data.data(),
            (UINT)pageW * 4, 0);
    }
    // 单层mip无mip链可生成(GL版无mip, #2159)
    // if (atlasSrvD_) g_dx11.context->GenerateMips(atlasSrvD_);
#else
    ensureGenMipmap();
    if (atlasTexture_) { glDeleteTextures(1, &atlasTexture_); atlasTexture_ = 0; }
    glGenTextures(1, &atlasTexture_);
    glBindTexture(GL_TEXTURE_2D_ARRAY, atlasTexture_);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    pglTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_RGBA8,
                 pageW, pageH, atlas_.pageCount(), 0,
                 GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    for (size_t p = 0; p < atlas_.pages.size(); p++)
        pglTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, 0, (int)p,
                        pageW, pageH, 1, GL_RGBA, GL_UNSIGNED_BYTE,
                        atlas_.pages[p].data.data());
    if (pglGenerateMipmap) pglGenerateMipmap();
    glBindTexture(GL_TEXTURE_2D_ARRAY, 0);
#endif
}

void ParticleTextureManager::shutdown() {
    // 先停止worker线程
    if (workerStarted_) {
        shutdownFlag_ = true;
        asyncCV_.notify_all();
        if (workerThread_.joinable()) workerThread_.join();
        workerStarted_ = false;
    }
#ifdef FCC_USE_DX11
    releaseAtlasGPU_DX();
    if (perlinSrvD_) { perlinSrvD_->Release(); perlinSrvD_ = nullptr; }
    if (perlinTexD_) { perlinTexD_->Release(); perlinTexD_ = nullptr; }
    perlinNormalTex_ = 0;
#else
    if (atlasTexture_) {
        glDeleteTextures(1, &atlasTexture_);
        atlasTexture_ = 0;
    }
#endif
    initialized_ = false;
}

const uint8_t* ParticleTextureManager::getSlotPixels(int slot, int& w, int& h, int& stride) const {
    std::lock_guard<std::recursive_mutex> atlasLk(atlasMtx_);   // #2347
    if (slot < 0 || slot >= (int)atlas_.entries.size()) return nullptr;
    const auto& e = atlas_.entries[slot];
    if (e.page < 0 || e.page >= atlas_.pageCount()) return nullptr;
    w = e.w; h = e.h;
    stride = atlas_.pages[e.page].width; // 所在页行宽, 用于跨行寻址
    return atlas_.pages[e.page].pixel(e.x, e.y);
}

// ============================================================================
// 动态变体支持 — 外部像素异步上传 + 状态查询
// ============================================================================
bool ParticleTextureManager::setSlotPixelsAsync(int slot, const uint8_t* rgba,
                                                int w, int h) {
    std::lock_guard<std::recursive_mutex> atlasLk(atlasMtx_);   // #2347
    if (!rgba || w <= 0 || h <= 0) return false;
    if (!layoutReady_) computeLayout();  // 无GL调用, 任意线程安全
    if (slot < 0 || slot >= TEX_SLOT_CAPACITY ||
        slot >= (int)atlas_.entries.size())
        return false;
    const auto& e = atlas_.entries[slot];
    if (w != e.w || h != e.h) {
        dbgPrint("[ptex] setSlotPixelsAsync: slot %d 尺寸不匹配 (给 %dx%d, "
                 "槽位 %dx%d)\n", slot, w, h, e.w, e.h);
        return false;
    }
    ptex::Texture tex;
    tex.width = w;
    tex.height = h;
    tex.data.assign(rgba, rgba + (size_t)w * h * 4);
    {
        std::lock_guard<std::mutex> lk(asyncMutex_);
        // #2654 同槽去重: 媒体期上传泵按预算让路时扩展会反复重提同一槽
        // (model_to_particle 重试链), 队列若累积重复大纹理=内存膨胀(36槽×16MB/轮);
        // 同槽同尺寸就地覆盖, 只保留最新一份。
        bool replaced = false;
        for (auto& p : completedTextures_) {
            if (p.first == slot && p.second.width == w && p.second.height == h) {
                p.second.data.assign(rgba, rgba + (size_t)w * h * 4);
                replaced = true;
                break;
            }
        }
        if (!replaced) completedTextures_.push_back({slot, std::move(tex)});
        slotQueued_[slot] = false;   // 后续ensureSlots可覆盖重生成
        slotGenerated_[slot] = false; // flush拾取时置回true
        // ★关键: 强制重传(cache加载路径该槽可能已标uploaded, 不清则新像素永不上传GPU)
        slotUploaded_[slot] = false;
        slotUploadRow_[slot] = 0;   // #2654 行带进度归零
        slotRequested_[slot] = true; // #2654按需门: 外部显式提交的槽=需要(上传后清)
    }
    return true;  // GL线程 flushPendingUploads 拾取上传
}

bool ParticleTextureManager::slotGenerated(int slot) const {
    return slot >= 0 && slot < TEX_SLOT_CAPACITY ? slotGenerated_[slot] : false;
}

// === 外部RGBA来源直传槽位 — 自动缩放至槽尺寸后走异步上传 ===
bool ParticleTextureManager::setSlotFromRGBA(int slot, const uint8_t* rgba,
                                             int w, int h) {
    if (!rgba || w <= 0 || h <= 0) return false;
    if (!layoutReady_) computeLayout();  // 无GL调用, 任意线程安全
    if (slot < 0 || slot >= TEX_SLOT_CAPACITY) return false;
    int sw = 0, sh = 0;
    getSlotDim(slot, sw, sh);
    if (sw <= 0 || sh <= 0) return false;
    if (w == sw && h == sh) return setSlotPixelsAsync(slot, rgba, w, h);
    // box-filter 缩放至槽尺寸 (缩小保真防摩尔纹/放大预乘alpha双线性)
    std::vector<uint8_t> resized = resizeRGBA(rgba, w, h, sw, sh);
    if (resized.empty()) return false;
    return setSlotPixelsAsync(slot, resized.data(), sw, sh);
}
bool ParticleTextureManager::slotUploaded(int slot) const {
    return slot >= 0 && slot < TEX_SLOT_CAPACITY ? slotUploaded_[slot] : false;
}

// 上传管线诊断快照 — rpc atlas_debug 消费(定位GPU上传断点)
ParticleTextureManager::AtlasDebugInfo
ParticleTextureManager::atlasDebugSnapshot() {
    std::lock_guard<std::recursive_mutex> atlasLk(atlasMtx_);   // #2347
    AtlasDebugInfo d;
    d.layoutReady = layoutReady_;
    d.relayoutPending = relayoutPending_;
    d.atlasTexture = atlasTexture_;
    d.pageW = atlas_.pages.empty() ? 0 : atlas_.pages[0].width;
    d.pageH = atlas_.pages.empty() ? 0 : atlas_.pages[0].height;
    d.pageN = atlas_.pageCount();
    d.pendingUploadStart = pendingUploadStart_;
    d.pendingUploadEnd = pendingUploadEnd_;
    {
        std::lock_guard<std::mutex> lk(asyncMutex_);
        d.completedQueued = (int)completedTextures_.size();
        d.workerPending = (int)pendingSlots_.size();
    }
    for (int i = 0; i < TEX_SLOT_CAPACITY; i++) {
        if (slotGenerated_[i]) d.genCount++;
        if (slotUploaded_[i]) d.uploadedCount++;
    }
    return d;
}
void ParticleTextureManager::getSlotDim(int slot, int& w, int& h) const {
    if (slot < 0 || slot >= TEX_SLOT_CAPACITY) { w = h = 0; return; }
    std::lock_guard<std::mutex> dimsLk(s_slotDimsMtx);   // #2572R2(bug4)
    w = s_slotDims[slot].w;
    h = s_slotDims[slot].h;
}

// ============================================================================
// 动态槽尺寸声明 + 布局重建(槽尺寸禁硬编码)
// ============================================================================
// #2572R2: name=稳定键 — 段基址由持久分配器(txt v2恢复)/会话注册表解析,
// segOffset=name属主段内槽偏移; 持久化移交registry(savePersistedTxt v2字母序)。
bool ParticleTextureManager::declareDynSlotDims(const std::string& name,
                                                int segOffset, int count,
                                                int w, int h) {
    if (name.empty() || w <= 0 || h <= 0 || count <= 0 || segOffset < 0)
        return false;
    // 段基址解析: 会话注册表优先(=v1调用点m->texBase语义, segOffset基准),
    // 未注册回退持久分配器(name→恢复段首条目)
    int base = -1;
    {
        int t = ParticleRegistry::instance().typeByName(name);
        if (t >= 0) {
            const TypeMeta* m = ParticleRegistry::instance().getTypeMeta(t);
            if (m) base = m->texBase;
        }
    }
    if (base < 0)
        base = ParticleRegistry::instance().persistedSlotBase(name);
    if (base < TEX_DYN_BASE || base + segOffset + count > TEX_SLOT_CAPACITY)
        return false;   // 内置段name不可解析→拒绝(=v1域守卫等价)
    base += segOffset;
    // #2572R2(bug6): g_particleTextures null时s_slotDims[base]越界 —
    // declareDynSlotDims仅经本单例成员路径调用(this非空); 防御性拒绝外部直调。
    if (!g_particleTextures) return false;
    bool changed = false;
    {
        std::lock_guard<std::mutex> dimsLk(s_slotDimsMtx);   // #2572R2(bug4)
        for (int i = 0; i < count; i++) {
            if (s_slotDims[base + i].w != w || s_slotDims[base + i].h != h) {
                s_slotDims[base + i] = {w, h};
                changed = true;
            }
        }
    }
    if (!changed) return true;
    // 持久化(v2全量重写=活跃段集, 字母序) — 下次启动loadPersisted恢复,
    // 布局直接含声明(cache命中, 无需运行时重建)。同name旧段替换。
    ParticleRegistry::instance().savePersistedTxt();
    if (layoutReady_) {
        // 布局已锁且尺寸变化 → 请求owner线程全量重建。
        // (rpc线程不得碰GL — computeLayout的glGen/Delete必须owner上下文;
        //  声明方set_texture_fbx按新尺寸直传会在窗口期"尺寸不匹配"失败,
        //  调用方(fish.lua on_update重试)下周期重建完成后自然成功)
        relayoutPending_ = true;
        dbgPrint("[ptex] declareDynSlotDims(%s,%d,%dx%d@%d): 布局重建已排队(owner)\n",
                 name.c_str(), count, w, h, base);
    }
    return true;
}

void ParticleTextureManager::flushRelayoutNow() {
    // 仅owner线程(GL/DX上下文) — 与flushPendingUploads开头同一路由;
    // 无排队幂等零操作, 有排队同步执行(声明方已在declareDynSlotDims
    // 落盘, initSlotDims重读一致)。skipTrial: 调用方(查看器注入)已知
    // 布局必变(新声明槽段), 试算TextureAtlas::build(~96ms)纯浪费;
    // 若实际无变化只是多一次幂等重建(ensureSlots再生自愈), 正确性不变。
    if (!relayoutPending_) return;
    relayout(true);
}

void ParticleTextureManager::relayout(bool skipTrial) {
    // ★仅owner线程调用(flushPendingUploads开头) — GPU重建路由
    std::lock_guard<std::recursive_mutex> atlasLk(atlasMtx_);   // #2347
    // 幂等守卫 —
    //   register_type同时声明段级(tex_slot_w/h)及逐槽(tex_slot_dims)尺寸时,
    //   段级声明先把6个256×512槽翻转成256×256、逐槽声明再翻转回来, 排队一次
    //   relayout; 此时最终s_slotDims与启动布局(dyn_slots.txt持久化)完全一致。
    //   若无条件wipe slotGenerated_/slotUploaded_ + computeLayout删GPU纹理/
    //   重建空CPU页, 会毁掉已上传的全部贴图(扩展36槽+内置程序槽), 而调用方
    //   (fish.lua)已收敛(resReady=true)不再补传。
    //   现试算新布局(纯CPU): 与当前entry逐一相同 → 仅清异步队列零破坏退出
    //   (GPU纹理/CPU像素页/生成上传标志全保留)。
    initSlotDims();   // 与computeLayout同源: 重读持久化声明(idempotent)
    if (!skipTrial) {
        ptex::Texture dummyTex[TEX_SLOT_CAPACITY];
        {
            std::lock_guard<std::mutex> dimsLk(s_slotDimsMtx);   // #2572R2(bug4)
            for (int i = 0; i < TEX_SLOT_CAPACITY; i++) {
                dummyTex[i].width = s_slotDims[i].w;
                dummyTex[i].height = s_slotDims[i].h;
            }
        }
        ptex::TextureAtlas trial = ptex::TextureAtlas::build(
            dummyTex, TEX_SLOT_CAPACITY, 2, maxTexDim_);
        bool same = (trial.pageCount() == atlas_.pageCount()) &&
                    (trial.entries.size() == atlas_.entries.size());
        if (same) {
            for (size_t i = 0; i < trial.entries.size(); i++) {
                const auto& a = trial.entries[i];
                const auto& b = atlas_.entries[i];
                if (a.x != b.x || a.y != b.y || a.w != b.w || a.h != b.h ||
                    a.page != b.page) { same = false; break; }
            }
        }
        if (same) {
            std::lock_guard<std::mutex> lk(asyncMutex_);
            std::lock_guard<std::mutex> dimsLk2(s_slotDimsMtx);   // #2572R2(bug4)
            // 布局无变化时队列纹理按当前s_slotDims过滤 —
            // 尺寸相符=合法(m2p已提交贴图, 清掉=无人重传, 只能等12s兜底恢复);
            // 仅中间态尺寸(声明翻转窗口期提交的压扁纹理)清掉,
            // 由调用方重试语义回填。
            completedTextures_.erase(
                std::remove_if(completedTextures_.begin(),
                               completedTextures_.end(),
                               [&](const std::pair<int, ptex::Texture>& p) {
                                   int slot = p.first;
                                   return slot < 0 ||
                                          slot >= TEX_SLOT_CAPACITY ||
                                          p.second.width !=
                                              s_slotDims[slot].w ||
                                          p.second.height !=
                                              s_slotDims[slot].h;
                               }),
                completedTextures_.end());
            std::queue<int> empty;
            std::swap(pendingSlots_, empty);
            memset(slotQueued_, 0, sizeof(slotQueued_));
            relayoutPending_ = false;
            dbgPrint("[ptex] relayout: 布局无变化, 零破坏跳过重建(保留已上传贴图)\n");
            return;
        }
    }
    {
        std::lock_guard<std::mutex> lk(asyncMutex_);
        completedTextures_.clear();          // 旧尺寸纹理全部失效
        std::queue<int> empty;
        std::swap(pendingSlots_, empty);
    }
    memset(slotQueued_, 0, sizeof(slotQueued_));
    memset(slotGenerated_, 0, sizeof(slotGenerated_));
    memset(slotUploaded_, 0, sizeof(slotUploaded_));
    memset(slotUploadRow_, 0, sizeof(slotUploadRow_));   // #2654 新布局从头传
    pendingUploadStart_ = TEX_SLOT_CAPACITY;
    pendingUploadEnd_ = 0;
    layoutReady_ = false;      // computeLayout重跑(initSlotDims读新声明→新布局)
    relayoutPending_ = false;
    // GPU纹理按旧尺寸创建过 → 显式废弃(新布局尺寸不同),
    // computeLayout后由ensureAtlasGPU按新尺寸重建(本函数在GL owner线程)
#ifdef FCC_USE_DX11
    releaseAtlasGPU_DX();
#else
    if (atlasTexture_) { glDeleteTextures(1, &atlasTexture_); atlasTexture_ = 0; }
#endif
    computeLayout();           // owner线程: 新布局(CPU) + ensureAtlasGPU新GPU纹理
    ensureAtlasGPU();
    // 真实重建后内置程序槽全裸 → 重排队再生(异步; 动态域跳过, 由外部上传
    // set_pixels/set_texture_fbx按既有重试语义回填)
    ensureSlots(0, TEX_DYN_BASE);
    // txt全量重写=仅本次活跃段 —
    // 追加式持久化会让废弃段(扩展注册数量变化后基址漂移的旧段)永远残留:
    // txt段集≠本次声明段集 → 下次启动布局必含垃圾占位段 → 声明必changed →
    // 每次启动必真实重建(167内置槽全量重生成=数秒卡顿+鱼延迟出生)。
    // 重写后: 扩展注册时序稳定的常规启动, 本次txt=本次声明 → changed=false
    // → 零排队零重建 → cache直接命中(启动快, 零卡顿)。段扩展增删时仍
    // 一次重建(不可避免, 布局真实变化)。
    // #2572R2: v2 name键落盘移交registry(段集=持久恢复∪本会话types_, 字母序)
    ParticleRegistry::instance().savePersistedTxt();
    dbgPrint("[ptex] relayout: atlas已按新槽尺寸声明重建\n");
}


// 程序化再生(测试用) — generateAll重建后2D_ARRAY全量重传
void ParticleTextureManager::regenerateSlot(int slot) {
    // 简化版: 重新生成并更新图集
    // 完整实现需要重新构建整个图集
    generateAll();
    uploadToGPU();
}

void ParticleTextureManager::regenerateLeaf(float hue) {
    // 可以在生成All时传入hue参数
    generateAll();
    uploadToGPU();
}

void ParticleTextureManager::regeneratePetal(float hue1, float hue2) {
    generateAll();
    uploadToGPU();
}

// 全局实例管理

// stb_image_write声明 (实现已在test_runner.cpp中)
#include "stb_image_write.h"
// stb_image声明 (用于cache加载)
#define STB_IMAGE_IMPLEMENTATION_ALREADY
#include "stb_image.h"

// ============================================================================
// Atlas纹理Cache — 预生成, 避免每次运行时逐slot生成
// 文件格式: [magic(4)] [version(4)] [atlasW(4)] [atlasH(4)] [entryCount(4)]
//           [entries: x,y,w,h per entry] [RGBA pixel data]
// ============================================================================

static const uint32_t CACHE_MAGIC = 0x46434154; // "FCAT"
// v83: 鱼眼移到共用mesh侧向凸点(u=0.099, vb=0.486) — 老cache眼画在背缝上
// v82: 分页atlas — 头加pageCount, entry加page字段;
//      动态槽尺寸声明化(dyn_slots.txt) — 老cache强制重建
static const uint32_t CACHE_VERSION = 109; // #2572R2: bump直清老数据(dyn_slots迁移name键v2, 布局确定性源变更); v108: #2549R2: 纸片LCG改double语义复现LuaJIT舍入(噪声表逐字节=原lua); v107: 纸片10变体贴图C++化(报纸/纸巾/信纸/废纸×3/彩纸屑×4, 原lua生成器移植); v106: #2510R8: prm={0.36,0.34,0.60,1.3}; v105=R6(风主令金羽片成片+深琥珀); v104: #2510R5; v103: #2510R1; v102: #2439R13: 毛距2.4px; v101: R11绒毛带梳状纹理; v100: R11; v99: R2去暗梢; v98: 羽毛纹理重制; v97: 流光(#2416); v96: 白鹤翅(#10558)

bool ParticleTextureManager::saveAtlasCache(const char* path) {
    std::lock_guard<std::recursive_mutex> atlasLk(atlasMtx_);   // #2347
    if (!layoutReady_) computeLayout();
    // 落盘前拾取异步上传队列到CPU镜像 —
    // set_texture_fbx的像素在completedTextures_瞬时停留, 不拾取则动态槽落盘黑。
    // (纯CPU拷贝无GL调用; rpc线程saveAtlasCache安全)
    {
        std::vector<std::pair<int, ptex::Texture>> completed;
        {
            std::lock_guard<std::mutex> lk(asyncMutex_);
            if (!completedTextures_.empty()) completed.swap(completedTextures_);
        }
        for (auto& [slot, tex] : completed) {
            if (tex.valid() && slot < (int)atlas_.entries.size()) {
                const auto& e = atlas_.entries[slot];
                if (e.page >= 0 && e.page < atlas_.pageCount()) {
                    int copyW = std::min(tex.width, e.w);
                    int copyH = std::min(tex.height, e.h);
                    for (int y = 0; y < copyH; y++)
                        memcpy(atlas_.pages[e.page].pixel(e.x, e.y + y),
                               tex.pixel(0, y), (size_t)copyW * 4);
                }
            }
            slotGenerated_[slot] = true;
            slotQueued_[slot] = false;
            slotUploaded_[slot] = false;   // 新像素待上传
            slotUploadRow_[slot] = 0;      // #2654 行带进度归零
        }
        if (!completed.empty())
            dbgPrint("[ptex] saveAtlasCache: 拾取 %d 个动态槽像素到CPU镜像\n",
                     (int)completed.size());
    }
    // 确保所有slot已生成
    ensureSlotsSync(0, TEX_COUNT);
    if (atlas_.pages.empty()) return false;

    FILE* fp = fopen(path, "wb");
    if (!fp) { dbgPrint("[ptex] saveAtlasCache: 无法创建 %s\n", path); return false; }

    fwrite(&CACHE_MAGIC, 4, 1, fp);
    fwrite(&CACHE_VERSION, 4, 1, fp);
    // v82分页头 — pageW/pageH/pageCount + entries(x,y,w,h,page)
    int w = atlas_.pages[0].width, h = atlas_.pages[0].height;
    int pageCount = atlas_.pageCount();
    fwrite(&w, 4, 1, fp);
    fwrite(&h, 4, 1, fp);
    fwrite(&pageCount, 4, 1, fp);
    int entryCount = (int)atlas_.entries.size();
    fwrite(&entryCount, 4, 1, fp);
    for (auto& e : atlas_.entries) {
        fwrite(&e.x, 4, 1, fp);
        fwrite(&e.y, 4, 1, fp);
        fwrite(&e.w, 4, 1, fp);
        fwrite(&e.h, 4, 1, fp);
        fwrite(&e.page, 4, 1, fp);
    }
    // RGBA像素数据(按页顺序拼接)
    size_t dataSize = (size_t)w * h * pageCount * 4;
    for (const auto& pg : atlas_.pages)
        fwrite(pg.data.data(), 1, (size_t)w * h * 4, fp);
    fclose(fp);
    dbgPrint("[ptex] Atlas cache已保存: %s (%dx%dx%d页, %d entries, %.1fMB)\n",
             path, w, h, pageCount, entryCount, dataSize / 1048576.0);
    return true;
}

bool ParticleTextureManager::loadAtlasCache(const char* path) {
    std::lock_guard<std::recursive_mutex> atlasLk(atlasMtx_);   // #2347
    // #2347: 全程持锁 — fread像素期间owner线程relayout/computeLayout整体
    // 替换atlas_会释放pages → fread写悬空 → C0000005(YmmLoop)。
    // fopen/fread瞬态失败重试(文件可能完好 —
    // Defender/搜索索引器对新写大文件(53MB)的句柄竞争可致短暂打不开);
    // 重试1次(100ms间隔), 仍失败才走按需重生成(降级语义)。
    FILE* fp = fopen(path, "rb");
    if (!fp) {
        Sleep(100);
        fp = fopen(path, "rb");
        if (!fp)
            dbgPrint("[ptex] atlas cache fopen失败 err=%lu (重试后)\n",
                     GetLastError());
    }
    if (!fp) return false;

    uint32_t magic = 0, version = 0;
    if (fread(&magic, 4, 1, fp) != 1 || magic != CACHE_MAGIC) { fclose(fp); return false; }
    if (fread(&version, 4, 1, fp) != 1 || version != CACHE_VERSION) {
        fclose(fp);
        // #2572R2: 老版本(≤108)数据直接清除, 不必兼容(重建=按需重生成)
        if (std::remove(path) == 0)
            dbgPrint("[ptex] Atlas cache老版本(v%u)已清除(R2直清): %s\n",
                     version, path);
        return false;
    }

    int w = 0, h = 0, pageCount = 0, entryCount = 0;
    if (fread(&w, 4, 1, fp) != 1 || fread(&h, 4, 1, fp) != 1 ||
        fread(&pageCount, 4, 1, fp) != 1 ||
        fread(&entryCount, 4, 1, fp) != 1) { fclose(fp); return false; }

    // 确保layout已计算(用于校验cache匹配)
    if (!layoutReady_) computeLayout();
    if (pageCount <= 0 || (pageCount != atlas_.pageCount()) ||
        w != atlas_.pages[0].width || h != atlas_.pages[0].height ||
        entryCount != (int)atlas_.entries.size()) {
        dbgPrint("[ptex] Atlas cache尺寸不匹配 (cache=%dx%dx%d页/%d, layout=%dx%dx%d页/%d), 跳过\n",
                 w, h, pageCount, entryCount,
                 atlas_.pages.empty() ? 0 : atlas_.pages[0].width,
                 atlas_.pages.empty() ? 0 : atlas_.pages[0].height,
                 atlas_.pageCount(), (int)atlas_.entries.size());
        fclose(fp);
        return false;
    }

    // 校验entry布局(含页号)
    for (int i = 0; i < entryCount; i++) {
        int ex, ey, ew, eh, epg;
        if (fread(&ex, 4, 1, fp) != 1 || fread(&ey, 4, 1, fp) != 1 ||
            fread(&ew, 4, 1, fp) != 1 || fread(&eh, 4, 1, fp) != 1 ||
            fread(&epg, 4, 1, fp) != 1) { fclose(fp); return false; }
        if (ex != atlas_.entries[i].x || ey != atlas_.entries[i].y ||
            ew != atlas_.entries[i].w || eh != atlas_.entries[i].h ||
            epg != atlas_.entries[i].page) {
            dbgPrint("[ptex] Atlas cache entry %d 布局不匹配, 跳过\n", i);
            fclose(fp);
            return false;
        }
    }

    // 读取像素数据(逐页) — 缓冲有效性防御(VA耗尽/分配失败时data()==null,
    // fread直写null=YmmLoop AV崩溃#2327实测): 无效即弃cache走按需重生成
    for (auto& pg : atlas_.pages) {
        const size_t need = (size_t)w * h * 4;
        if (!pg.data.data() || pg.data.size() < need) {
            dbgPrint("[ptex] atlas cache页缓冲无效(%zu/%zu), 弃用重生成\n",
                     pg.data.size(), need);
            fclose(fp);
            return false;
        }
        if (fread(pg.data.data(), 1, need, fp) != need) {
            fclose(fp);
            return false;
        }
    }
    fclose(fp);

    // 所有slot标记为已生成+待上传(下次flushPendingUploads会上传到GPU)
    // 含动态槽(cache像素全量落盘/回读, 动态槽未注册时为空白无害)
    for (int i = 0; i < TEX_SLOT_CAPACITY; i++) {
        slotGenerated_[i] = true;
        slotUploaded_[i] = false;
        slotUploadRow_[i] = 0;   // #2654 行带进度从头计
    }
    pendingUploadStart_ = 0;
    pendingUploadEnd_ = TEX_SLOT_CAPACITY;

    size_t dataSize = (size_t)w * h * pageCount * 4;
    dbgPrint("[ptex] Atlas cache已加载: %s (%dx%dx%d页, %.1fMB), 所有slot就绪\n",
             path, w, h, pageCount, dataSize / 1048576.0);
    return true;
}


// 全局接口: 保存/加载atlas cache
bool saveAtlasCache(const char* path) {
    if (!g_particleTextures) return false;
    return g_particleTextures->saveAtlasCache(path);
}

// 导出atlas大纹理PNG — CPU侧像素镜像直写(零GL依赖,
// worker线程可调)。验证各slot贴图内容(鱼皮肤是否正确落位)。
// 多页时导出 path / path去掉扩展名+_pN.png
bool ParticleTextureManager::exportAtlasPNG(const char* path) {
    std::lock_guard<std::recursive_mutex> atlasLk(atlasMtx_);   // #2347
    if (!layoutReady_) computeLayout();
    if (atlas_.pages.empty() || !atlas_.pages[0].valid()) {
        dbgPrint("[ptex] exportAtlasPNG: atlas未就绪\n");
        return false;
    }
    bool okAll = true;
    for (size_t p = 0; p < atlas_.pages.size(); p++) {
        const auto& pg = atlas_.pages[p];
        std::string out = path;
        if (p > 0) {
            std::string s(path);
            size_t dot = s.find_last_of('.');
            out = (dot == std::string::npos)
                      ? s + "_p" + std::to_string(p) + ".png"
                      : s.substr(0, dot) + "_p" + std::to_string(p) + ".png";
        }
        bool ok = stbi_write_png(out.c_str(), pg.width, pg.height, 4,
                                 pg.data.data(), pg.width * 4);
        dbgPrint("[ptex] exportAtlasPNG: %s (%dx%d) %s\n",
                 out.c_str(), pg.width, pg.height, ok ? "OK" : "FAIL");
        okAll = okAll && ok;
    }
    return okAll;
}

// ============================================================================
// 独立纹理Cache文件写入 — worker线程自愈写盘 (perlin)
// 文件格式: [magic(4)] [version(4)] [w(4)] [h(4)] [RGBA data]
// ============================================================================

// worker线程内写cache文件 (与savePerlinCache格式完全一致, magic=FCPL)。调用者保证tex尺寸正确。
static bool saveTextureCacheFile(const char* path, const ptex::Texture& tex) {
    if (!tex.valid()) return false;
    FILE* fp = fopen(path, "wb");
    if (!fp) return false;
    uint32_t magic = 0x4643504C /*"FCPL"*/;
    uint32_t version = 1, w = (uint32_t)tex.width, h = (uint32_t)tex.height;
    bool ok = fwrite(&magic, 4, 1, fp) == 1 && fwrite(&version, 4, 1, fp) == 1 &&
              fwrite(&w, 4, 1, fp) == 1 && fwrite(&h, 4, 1, fp) == 1 &&
              fwrite(tex.data.data(), 1, tex.data.size(), fp) == tex.data.size();
    fclose(fp);
    return ok;
}

// ============================================================================
// Perlin法线贴图Cache — 256x256 RGBA
// ============================================================================
static const uint32_t PERLIN_CACHE_MAGIC = 0x4643504C; // "FCPL"
static const uint32_t PERLIN_CACHE_VERSION = 1;

bool ParticleTextureManager::savePerlinCache(const char* path) {
    ensurePerlinNormalTex();
    // 重新生成CPU数据用于cache (与ensurePerlinNormalTex逻辑一致)
    const int W=256, H=256;
    ptex::Texture tex; tex.width=W; tex.height=H; tex.data.resize((size_t)W*H*4, 0);
    ptex::PerlinNoise2D perlin(42);
    std::vector<float> height(W*H);
    const float freq=8.0f;
    for(int y=0;y<H;y++) for(int x=0;x<W;x++)
        height[y*W+x] = ptex::fbm2D(perlin, (float)x/W*freq, (float)y/H*freq, 4);
    const float gradScale=(float)W/freq;
    for(int y=0;y<H;y++) for(int x=0;x<W;x++) {
        float h=height[y*W+x], hx=height[y*W+((x+1)%W)], hy=height[((y+1)%H)*W+x];
        float dhdx=(hx-h)*gradScale, dhdy=(hy-h)*gradScale;
        uint8_t* p=tex.pixel(x,y);
        p[0]=(uint8_t)(std::clamp(h*0.5f+0.5f,0.0f,1.0f)*255);
        p[1]=(uint8_t)(std::clamp(dhdx*0.25f+0.5f,0.0f,1.0f)*255);
        p[2]=(uint8_t)(std::clamp(dhdy*0.25f+0.5f,0.0f,1.0f)*255);
        p[3]=255;
    }
    FILE* fp=fopen(path,"wb");
    if(!fp){dbgPrint("[ptex] savePerlinCache: 无法创建 %s\n",path);return false;}
    fwrite(&PERLIN_CACHE_MAGIC,4,1,fp);
    fwrite(&PERLIN_CACHE_VERSION,4,1,fp);
    fwrite(&tex.width,4,1,fp);
    fwrite(&tex.height,4,1,fp);
    size_t dataSize=(size_t)W*H*4;
    fwrite(tex.data.data(),1,dataSize,fp);
    fclose(fp);
    dbgPrint("[ptex] Perlin cache已保存: %s (%dx%d)\n",path,W,H);
    return true;
}

bool ParticleTextureManager::loadPerlinCache(const char* path) {
    FILE* fp=fopen(path,"rb");
    if(!fp) return false;
    uint32_t magic=0,version=0,w=0,h=0;
    if(fread(&magic,4,1,fp)!=1||magic!=PERLIN_CACHE_MAGIC){fclose(fp);return false;}
    if(fread(&version,4,1,fp)!=1||version!=PERLIN_CACHE_VERSION){fclose(fp);return false;}
    if(fread(&w,4,1,fp)!=1||fread(&h,4,1,fp)!=1){fclose(fp);return false;}
    if(w!=256||h!=256){fclose(fp);return false;}
    size_t dataSize=(size_t)w*h*4;
    std::vector<uint8_t> data(dataSize);
    if(fread(data.data(),1,dataSize,fp)!=dataSize){fclose(fp);return false;}
    fclose(fp);
#ifdef FCC_USE_DX11
    uploadPerlinDataDX(data.data(), w, h);
#else
    glGenTextures(1,&perlinNormalTex_);
    glBindTexture(GL_TEXTURE_2D,perlinNormalTex_);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_S,GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_T,GL_REPEAT);
    glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA8,w,h,0,GL_RGBA,GL_UNSIGNED_BYTE,data.data());
    glBindTexture(GL_TEXTURE_2D,0);
#endif
    dbgPrint("[ptex] Perlin cache已加载: %s (%dx%d)\n",path,w,h);
    return true;
}

void ParticleTextureManager::generateAllTexCaches() {
    // 触发perlin生成 (GPU纹理, 仅perlin)
    ensurePerlinNormalTex();
}

// 全局: 保存所有纹理cache到指定目录
bool saveAllTextureCaches(const char* dir) {
    if (!g_particleTextures) return false;
    bool ok = true;
    std::string atlasPath = std::string(dir) + "\\particle_atlas.cache";
    std::string perlinPath = std::string(dir) + "\\particle_perlin.cache";
    ok &= g_particleTextures->saveAtlasCache(atlasPath.c_str());
    ok &= g_particleTextures->savePerlinCache(perlinPath.c_str());
    return ok;
}

void ParticleTextureManager::ensurePerlinNormalTex() {
    if (perlinNormalTex_) return;
    std::string cacheDir = texCacheDirOf();
    if (!cacheDir.empty()) {
            std::string cachePath = cacheDir + "\\particle_perlin.cache";
            if (loadPerlinCache(cachePath.c_str())) return;
    }
    // cache不存在, 实时生成 (同步路径: auto-test/CLI cache生成使用)
    ptex::Texture tex = ptex::generatePerlinNormalCPU();
    if (!tex.valid()) return;
#ifdef FCC_USE_DX11
    uploadPerlinDataDX(tex.data.data(), tex.width, tex.height);
#else
    glGenTextures(1, &perlinNormalTex_);
    glBindTexture(GL_TEXTURE_2D, perlinNormalTex_);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, tex.width, tex.height, 0, GL_RGBA, GL_UNSIGNED_BYTE, tex.data.data());
    glBindTexture(GL_TEXTURE_2D, 0);
#endif
    dbgPrint("[ptex] Perlin法线贴图已生成: %dx%d, tex=%u\n", tex.width, tex.height, perlinNormalTex_);
}

// ============================================================================
// Perlin独立纹理异步请求路径 — 防首次cache缺失时主线程卡~2s
// 状态机: 0未请求 → 1后台生成中 → 2 CPU数据就绪(待GL上传) → 3 GPU就绪
// ============================================================================
static std::string texCacheDirOf() {
    fccEnsureCacheDir();
    std::string d = fccCacheDir();
    for (char& c : d)
        if (c == '/') c = '\\';
    return d;
}

void ParticleTextureManager::requestPerlinNormalTexAsync() {
    if (perlinState_ == 3 || perlinNormalTex_) { perlinState_ = 3; return; }
    if (perlinState_ == 1 || perlinState_ == 2) return;
    std::string dir = texCacheDirOf();
    if (!dir.empty()) {
        CreateDirectoryA(dir.c_str(), nullptr);
        if (loadPerlinCache((dir + "\\particle_perlin.cache").c_str())) {
            perlinState_ = 3;
            return;
        }
    }
    if (!workerStarted_) startWorker();
    {
        std::lock_guard<std::mutex> lk(asyncMutex_);
        pendingSlots_.push(kSlotPerlinTex);
        perlinState_ = 1;
    }
    asyncCV_.notify_one();
    dbgPrint("[ptex] Perlin cache缺失 → 后台生成中 (不阻塞主线程)\n");
}

// flushPendingUploads 开头调用: 拾取状态2的perlin并GL上传 (主线程GL上下文, 仅perlin)
void ParticleTextureManager::uploadPendingIndependents(size_t maxBytes) {
    ptex::Texture ptexData; int pst = 0;   // 局部变量改名ptexData避免与namespace ptex混淆(原局部名ptex_)
    {
        std::lock_guard<std::mutex> lk(asyncMutex_);
        pst = perlinState_;
        if (pst == 2) {
            // #2654: 媒体前台期且本纹理超出本帧预算 → 状态保留(仍=2), 让路到
            // 非媒体帧再上传; 未超预算则照常拾取上传。
            if (maxBytes > 0 && perlinPending_.data.size() > maxBytes) return;
            ptexData = std::move(perlinPending_); perlinPending_ = ptex::Texture(); perlinState_ = 3;
        }
    }
    if (ptexData.valid() && !perlinNormalTex_) {
#ifdef FCC_USE_DX11
        uploadPerlinDataDX(ptexData.data.data(), ptexData.width, ptexData.height);
        dbgPrint("[ptex] Perlin法线贴图后台就绪并上传GPU: %dx%d (DX)\n",
                 ptexData.width, ptexData.height);
#else
        glGenTextures(1,&perlinNormalTex_);
        glBindTexture(GL_TEXTURE_2D,perlinNormalTex_);
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_S,GL_REPEAT);
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_T,GL_REPEAT);
        glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA8,ptexData.width,ptexData.height,0,GL_RGBA,GL_UNSIGNED_BYTE,ptexData.data.data());
        glBindTexture(GL_TEXTURE_2D,0);
        dbgPrint("[ptex] Perlin法线贴图后台就绪并上传GPU: %dx%d, tex=%u\n", ptexData.width, ptexData.height, perlinNormalTex_);
#endif
    }
}

void flushAtlasUploadsForFrame() {
    if (!g_particleTextures) return;
    // (#2654风主令) 按需: 视频/动图播放期粒子不渲染=图集上传毫无需求 → **整帧
    // 跳过**(零上传/零relayout), 前台帧时间与GPU带宽全归视频。实测旧实现每帧
    // 传大槽(16MB/格)=单帧22-41ms尖峰+Present节奏掉到23fps。
    // #2229 防死锁语义保住: 空队列死锁发生在非视频场景, 非视频期照旧每帧泵;
    // 离开视频后本泵恢复推进, 排队pending必然收敛。
    if (mediaForegroundBusy()) return;
    // 需求集=本帧活跃发射器真正采样的槽(主+FS双系统), 外加外部显式提交过像素的槽。
    std::vector<int> need;
    if (g_particleSystem) g_particleSystem->collectAtlasSlots(need);
    if (g_particleSystemFS) g_particleSystemFS->collectAtlasSlots(need);
    g_particleTextures->setSlotNeedMask(need);
    // 64槽/帧 + 8MB/帧字节预算 — 大槽(2048x2048=16MB)按行带跨帧流式, 既快速
    // 收敛(~480MB/s)又不让单帧上传吃掉前台帧时间(旧实现64槽无字节上限, 遇大槽
    // 单帧可传数百MB=画面冻结)。
    g_particleTextures->flushPendingUploads(64, 8u * 1024u * 1024u);
}

void ParticleTextureManager::setSlotNeedMask(const std::vector<int>& slots) {
    memset(slotNeedMask_, 0, sizeof(slotNeedMask_));
    for (int s : slots) {
        if (s >= 0 && s < TEX_SLOT_CAPACITY)
            slotNeedMask_[s / 64] |= 1ull << (s % 64);
    }
}

bool initParticleTextures() {
    if (g_particleTextures) return true;
    g_particleTextures = new ParticleTextureManager();
    if (!g_particleTextures->init()) {
        delete g_particleTextures;
        g_particleTextures = nullptr;
        return false;
    }
    return true;
}

void shutdownParticleTextures() {
    if (g_particleTextures) {
        g_particleTextures->shutdown();
        delete g_particleTextures;
        g_particleTextures = nullptr;
    }
}

} // namespace particles
