// ============================================================================
// dx11_sway.cpp — #1694 树林/草地 随风摆动 v8 (DX11 纯GPU后处理)
//
// v8: 单株实体分割+树种/草种分类(#8053) — 种子泛洪(本槽竖条纹+绿优势局部
// 极小补种) → 亮度-绿度相似度区域生长 → 逐行宽度表 → 冠/干分界crownV +
// 类型判别(松/柳/阔叶/灌木, 长叶/短叶/芦苇/苜蓿) → A/B双StructuredBuffer
// GPU按类型参数弹簧摆动(干稳冠摇, 根部固定, 双实体权重插值=边界柔拉伸).
// 大范围波浪只调制实体摆角(包络), 不直接位移像素. 风源=微风/声浪(#1652).
//
// 坐标约定 (与 dx11_ripples 同一空间): mask = 图片 UV [0,1]²
// ============================================================================
#ifdef FCC_USE_DX11

#include "dx11_sway.h"
#include "dx11_context.h"
#include "adaptive_quality.h"   // #7817 特效级别=无 → 摆动全禁
#include "fx_curve_mask.h"
#include "curve.h"              // hasWindSwayCurves, g_overlay
#include "texture_cache.h"      // g_pixelCache (识别读图像像素)
#include "viewer.h"
#include "config.h"             // v6: windFrequency/windForceMax 图片独立参数(#8034)
#include "sway_recog_gpu.h"     // v10: GPU Compute Shader 识别 (本文件仅消费)
#include "log.h"
#include "platform_time.h"
#include "shader_manager.h"     // #1632: shader 外部化+热重载
#include "clipper2/clipper.h"   // #1694: 密林冠轮廓成片化 (Clipper2 union)

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>
#include <d3dcompiler.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

extern ViewerState g_viewer;

namespace dx11sway {
namespace {

// 图片显示矩形 (DX 像素) — 与 fxcurvemask / ripples 同一公式
struct ImageXform {
    float cx = 0, cy = 0, dw = 1, dh = 1, cosR = 1, sinR = 0;
    bool ok = false;
};

ImageXform makeImageXform() {
    ImageXform m;
    if (!g_viewer.dimsLoaded || g_viewer.baseW < 1.0f || g_viewer.baseH < 1.0f)
        return m;
    float sx = (float)g_dx11.width /
               (float)(g_viewer.screenW > 0 ? g_viewer.screenW : 1);
    float sy = (float)g_dx11.height /
               (float)(g_viewer.screenH > 0 ? g_viewer.screenH : 1);
    m.cx = (g_viewer.screenW * 0.5f + g_viewer.offsetX) * sx;
    m.cy = (g_viewer.screenH * 0.5f + g_viewer.offsetY) * sy;
    m.dw = (std::max)(1.0f, g_viewer.baseW * g_viewer.scale * sx);
    m.dh = (std::max)(1.0f, g_viewer.baseH * g_viewer.scale * sy);
    float rad = g_viewer.rotation * 3.14159265f / 180.0f;
    m.cosR = cosf(rad);
    m.sinR = sinf(rad);
    m.ok = true;
    return m;
}

// #1632: shader 外部化 — 源码见 res/shaders/sway/ps_sway.hlsl
static const char* kPSSway() { return shaderMgr::getSource("sway/ps_sway.hlsl", "sway"); }

// cbuffer 布局 — 必须与 ps_sway.hlsl 严格一致 (8×float4 = 128 字节)
struct CBSway {
    float r0[4];   // xy=imageCenter, zw=imageDisp
    float r1[4];   // xy=cosSin, z=useMask, w=time
    float r2[4];   // xy=screenSize, zw=windDir
    float r3[4];   // x=windAmp, y=turbAmp, z=gustAmp, w=实体数
    float r4[4];   // xy=forestBoundsMin, zw=forestBoundsMax
    float r5[4];   // xy=grassBoundsMin, zw=grassBoundsMax
    float r6[4];   // x=forestBend, y=grassBend, z=stemThresh, w=线条数
    float r7[4];   // x=waveLen(1/UV), y=waveSpd, zw=保留
};
static_assert(sizeof(CBSway) == 128, "CBSway must be 128 bytes for DX11 cbuffer");

// ============================================================================
// v10 识别 = 纯 GPU Compute Shader (sway_recog_gpu / cs_recog_a|b.hlsl)
//   CPU 完全退出识别算法 — 本文件只消费结果 (实体表/线条/高度场)
//   物理数据: 树干1曲线+树冠封闭1曲线+垂柳枝条带宽+草叶带宽 (#8086)
// ============================================================================
// 线条: x=中心u, yRoot=根v, yTop=顶v, halfW=半宽u (符号编码槽位 >0=forest)
using SwayLine = swayrecog::SwayLine;

// 高度场: 全mask每列 根→顶归一 (根0→顶1), 256×256 RG8 (R=forest G=grass)
// — v3: 整片 mask 都参与 h²杠杆摆动, 不再只有线条附近窄带
constexpr int kHeightRes = 256;
struct HeightField {
    std::vector<uint8_t> data;    // 256*256*2
    bool valid = false;
};
HeightField s_height;

// 线条识别状态 (识别触发条件: 图片/mask签名变化)
struct LineDetectState {
    std::vector<SwayLine> lines;      // 识别出的线条
    std::vector<swayrecog::Curve> curves;  // 物理数据曲线 (叠加显示 #1694)
    std::string image;                // 识别时的图片
    size_t forestSig = 0;             // mask签名
    size_t grassSig = 0;
    int imgW = 0, imgH = 0;           // 参与识别的像素尺寸
    bool valid = false;
    int64_t lastMs = 0;
};
LineDetectState s_detect;

// 高度场生成: 每 mask 列扫描 cpuData → 覆盖范围 [vLo(顶), vHi(根)],
// h=(vHi-v)/span 归一写入 RG8 (线性空间, 采样时 255→1). 列间±2平滑.
static void buildHeightField() {
    s_height.data.assign((size_t)kHeightRes * kHeightRes * 2, 0);
    for (auto slot : { fxcurvemask::Slot::Forest, fxcurvemask::Slot::Grass }) {
        const uint8_t* maskCpu = fxcurvemask::cpuData(slot);
        int mres = fxcurvemask::resolution(slot);
        if (!maskCpu || mres < 8) continue;
        int ch = (slot == fxcurvemask::Slot::Forest) ? 0 : 1;
        for (int x = 0; x < kHeightRes; x++) {
            // 列 mask 覆盖 v 范围
            float vLo = 1e9f, vHi = -1e9f;
            for (int y = 0; y < mres; y++) {
                if (maskCpu[(size_t)y * mres + (x * mres) / kHeightRes] >= 128) {
                    float v = (y + 0.5f) / (float)mres;
                    if (v < vLo) vLo = v;
                    if (v > vHi) vHi = v;
                }
            }
            if (vHi <= vLo) continue;
            float span = (vHi - vLo);
            for (int y = 0; y < kHeightRes; y++) {
                float v = (y + 0.5f) / (float)kHeightRes;
                float h = (vHi - v) / span;         // 根0 → 顶1
                if (h < 0) h = 0;
                if (h > 1) h = 1;
                // 列向轻平滑: 相邻2列平均防茎边缘锯齿 → 在写入时与邻列叠加
                size_t idx = ((size_t)y * kHeightRes + x) * 2 + ch;
                s_height.data[idx] = (uint8_t)(h * 255.0f + 0.5f);
            }
        }
    }
    // 列间横向平滑 (半径1, 单次盒滤波 — 保根顶结构, 去单列尖刺)
    std::vector<uint8_t> tmp = s_height.data;
    for (int y = 0; y < kHeightRes; y++)
        for (int x = 0; x < kHeightRes; x++)
            for (int ch = 0; ch < 2; ch++) {
                int s = 0, n = 0;
                for (int dx = -1; dx <= 1; dx++) {
                    int xx = x + dx;
                    if (xx < 0 || xx >= kHeightRes) continue;
                    s += tmp[((size_t)y * kHeightRes + xx) * 2 + ch];
                    n++;
                }
                s_height.data[((size_t)y * kHeightRes + x) * 2 + ch] =
                    (uint8_t)(s / n);
            }
    s_height.valid = true;
    // 诊断: 非零高度占比+均值 (空场=h全0 → GPU位移全零无效果)
    size_t nzF = 0, nzG = 0;
    float sumF = 0.0f, sumG = 0.0f;
    for (size_t i = 0; i < (size_t)kHeightRes * kHeightRes; i++) {
        float f = s_height.data[i * 2] / 255.0f;
        float g = s_height.data[i * 2 + 1] / 255.0f;
        if (f > 0.02f) { nzF++; sumF += f; }
        if (g > 0.02f) { nzG++; sumG += g; }
    }
    size_t total = (size_t)kHeightRes * kHeightRes;
    dbgPrint("[摆动#1694] 高度场: forest %.1f%% (均值%.2f) grass %.1f%% (均值%.2f)\n",
             100.0 * nzF / total, nzF ? sumF / nzF : 0.0f,
             100.0 * nzG / total, nzG ? sumG / nzG : 0.0f);
}
// 线条数上限 (StructuredBuffer 固定容量; 超出按显著性截断)
constexpr int kMaxLines = 512;

// ============================================================================
// v8 植株实体: 【图像内容单株分割 + 树种/草种分类 + 干/冠两级物理】
//   #8036 风主: 树草不绝对垂直, 识别树干/树冠边界形成物理数据
//   #8053 风主: 分树种(松/柳/阔叶/灌木)和草种(长叶/短叶/芦苇/苜蓿)分别识别
//
// 流程 (全部基于原图像素+mask, 无固定网格):
//   1) 种子 = 本槽竖条纹检测位置 + 残区绿优势局部极小补种
//   2) 亮度-颜色空间区域生长 (相似度泛洪) → 单株团块
//   3) 二遍扫描 lab → 每实体逐行[minX,maxX]宽度表:
//        crownV = 自底向上首个宽度≥45%峰宽行的v (冠/干分界):
//          松树冠落地→crownV≈root; 芦苇细茎→crownV远高于root(长茎段)
//   4) classifyPlant 按形态特征分型 (#8053):
//      树: 松树(暗色均匀针叶) 柳树(亮黄绿) 阔叶(大冠纹理杂) 灌木(低矮贴地)
//      草: 芦苇(高瘦茎明显) 苜蓿(致密圆团) 短叶草(贴地薄层) 长叶草(其余)
// 输出: 单株实体+类型 → GPU按类型查物理参数表摆动 (干部稳/冠部摇)
// ============================================================================
// ============================================================================
// v10 植株实体 = swayrecog::Entity (GPU CS 分型: 松/柳/阔叶/灌木 +
//   长叶/短叶/芦苇/苜蓿; 树干/树冠/柳枝/草叶物理数据曲线见 sway_recog_gpu)
// ============================================================================
using SwayEntity = swayrecog::Entity;
std::vector<SwayEntity> s_entities;
constexpr int kMaxEntities = 2048;   // 1024/槽 ×2 (#1694 一棵一棵: 种子粒度
                                     //   提升后实体上限同步扩容)

void runLineDetection() {
    double t0 = platformGetTime();
    // 不预清旧数据: 识别失败(显存压力/设备忙)时保留旧曲线 → 叠加显示不闪烁
    // (成功后整体替换). s_entities 由上传函数整体替换.
    s_entities.clear();

    // 像素缓存: 当前图 RGBA (可能与解码线程并发 → 加锁拷贝引用)
    // 注意: g_pixelCache 键 = 反斜杠原始路径; g_overlay.currentImage = 正斜杠
    // 规范化路径 → 两种都查
    std::shared_ptr<std::vector<uint8_t>> pxCopy;
    int pw = 0, ph = 0;
    {
        std::lock_guard<std::mutex> lk(g_pixelMutex);
        auto it = g_pixelCache.find(g_overlay.currentImage);
        if (it == g_pixelCache.end()) {
            std::string bs = g_overlay.currentImage;
            for (auto& c : bs)
                if (c == '/') c = '\\';
            it = g_pixelCache.find(bs);
        }
        if (it != g_pixelCache.end() && it->second.pixels &&
            !it->second.pixels->empty()) {
            pxCopy = it->second.pixels;   // shared_ptr 引用计数保护
            pw = it->second.w;
            ph = it->second.h;
        }
    }
    if (!pxCopy || pw < 8 || ph < 8) return;  // 像素未就绪: 保持invalid, 下帧重试

    const bool forestOn = fxcurvemask::active(fxcurvemask::Slot::Forest);
    const bool grassOn = fxcurvemask::active(fxcurvemask::Slot::Grass);

    // ── v10: 纯 GPU Compute Shader 识别 (sway_recog_gpu) ──
    //  输出: 实体表 + ps_sway线条 + 物理数据曲线 (树干/树冠封闭/柳枝/草叶)
    swayrecog::Result res;
    if (!swayrecog::recognize(
            g_dx11.device, g_dx11.context, pxCopy->data(), pw, ph,
            forestOn ? fxcurvemask::cpuData(fxcurvemask::Slot::Forest) : nullptr,
            grassOn ? fxcurvemask::cpuData(fxcurvemask::Slot::Grass) : nullptr,
            fxcurvemask::resolution(fxcurvemask::Slot::Forest), res)) {
        dbgPrint("[摆动#1694] GPU识别失败 (保持旧数据)\n");
        return;
    }
    s_detect.lines = std::move(res.lines);
    s_entities = std::move(res.entities);

    buildHeightField();   // 全mask高度场 (根0→顶1) — h²杠杆用 (CPU小场, 非识别)

    // 截断到容量 (按长度优先: 长茎/树干更有视觉意义)
    if ((int)s_detect.lines.size() > kMaxLines) {
        std::sort(s_detect.lines.begin(), s_detect.lines.end(),
                  [](const SwayLine& a, const SwayLine& b) {
                      return (a.yRoot - a.yTop) > (b.yRoot - b.yTop);
                  });
        s_detect.lines.resize(kMaxLines);
    }

    s_detect.image = g_overlay.currentImage;
    s_detect.forestSig = fxcurvemask::currentCurveSig(fxcurvemask::Slot::Forest);
    s_detect.grassSig = fxcurvemask::currentCurveSig(fxcurvemask::Slot::Grass);
    s_detect.imgW = pw;
    s_detect.imgH = ph;
    s_detect.valid = true;
    s_detect.lastMs = (int64_t)((platformGetTime() - t0) * 1000.0);
    dbgPrint("[摆动#1694] v10 GPU识别: 线条=%d 实体=%d 曲线=%d %dx%d %lldms\n",
             (int)s_detect.lines.size(), (int)s_entities.size(),
             (int)res.curves.size(), pw, ph, (long long)s_detect.lastMs);

    // ── #1694 密林冠轮廓成片化: Voronoi 切块的相邻树冠 union 成自然片状 ──
    //   (分割块间等距直线边界=菱形拼贴感; 质心距<0.07 的相邻冠合并)
    {
        namespace cl = Clipper2Lib;
        constexpr int64_t kS = 1 << 20;
        std::vector<const swayrecog::Curve*> crowns;
        std::vector<ImVec2> cents;
        for (const auto& C : res.curves)
            if (C.kind == swayrecog::CK_Crown && C.isForest && C.u.size() >= 3) {
                ImVec2 c(0, 0);
                for (size_t k = 0; k < C.u.size(); k++) {
                    c.x += C.u[k];
                    c.y += C.v[k];
                }
                c.x /= (float)C.u.size();
                c.y /= (float)C.u.size();
                crowns.push_back(&C);
                cents.push_back(c);
            }
        std::vector<int> group(crowns.size(), -1);
        int nGroup = 0;
        for (size_t i = 0; i < crowns.size(); i++) {
            if (group[i] >= 0) continue;
            group[i] = nGroup;
            for (size_t j = i + 1; j < crowns.size(); j++) {
                if (group[j] >= 0) continue;
                float dx = cents[i].x - cents[j].x;
                float dy = cents[i].y - cents[j].y;
                if (dx * dx + dy * dy < 0.07f * 0.07f) group[j] = nGroup;
            }
            nGroup++;
        }
        if (nGroup > 0 && nGroup < (int)crowns.size()) {
            std::vector<swayrecog::Curve> merged;
            for (int g = 0; g < nGroup; g++) {
                cl::PathsD paths;
                for (size_t i = 0; i < crowns.size(); i++) {
                    if (group[i] != g) continue;
                    const auto& C = *crowns[i];
                    cl::PathD p;
                    for (size_t k = 0; k < C.u.size(); k++)
                        p.push_back(cl::PointD(C.u[k], C.v[k]));
                    paths.push_back(p);
                }
                cl::PathsD u = cl::Union(paths, cl::FillRule::NonZero);
                for (const auto& p : u) {
                    if (p.size() < 8) continue;
                    cl::PathD simp = cl::SimplifyPath(p, 0.005);
                    // 面积/形态过滤: 细长条(岩壁假冠)与微粒剔除
                    double area = std::fabs(cl::Area(simp));
                    if (area < 0.0004) continue;
                    swayrecog::Curve C;
                    C.kind = swayrecog::CK_Crown;
                    C.species = crowns[0]->species;
                    C.isForest = true;
                    C.closed = true;
                    for (const auto& pt : simp) {
                        C.u.push_back((float)pt.x);
                        C.v.push_back((float)pt.y);
                        C.halfW.push_back(0.0f);
                    }
                    // Chaikin x2: union 方齿边界 → 圆滑树冠片
                    for (int it = 0; it < 2; it++) {
                        size_t nn = C.u.size();
                        if (nn < 3 || nn > 400) break;
                        std::vector<float> ou, ov;
                        ou.swap(C.u);
                        ov.swap(C.v);
                        C.u.reserve(nn * 2);
                        C.v.reserve(nn * 2);
                        C.halfW.reserve(nn * 2);
                        for (size_t q = 0; q < nn; q++) {
                            size_t r = (q + 1) % nn;
                            float ax = ou[q], ay = ov[q];
                            float bx = ou[r], by = ov[r];
                            C.u.push_back(ax * 0.75f + bx * 0.25f);
                            C.v.push_back(ay * 0.75f + by * 0.25f);
                            C.u.push_back(ax * 0.25f + bx * 0.75f);
                            C.v.push_back(ay * 0.25f + by * 0.75f);
                        }
                    }
                    C.halfW.assign(C.u.size(), 0.0f);
                    merged.push_back(std::move(C));
                }
            }
            // 替换: 非crown曲线保留 + merged
            std::vector<swayrecog::Curve> out2;
            for (auto& C : res.curves)
                if (!(C.kind == swayrecog::CK_Crown && C.isForest))
                    out2.push_back(std::move(C));
            for (auto& C : merged) out2.push_back(std::move(C));
            res.curves = std::move(out2);
        }
    }

    // #8044/#8086: 物理数据 (实体+曲线+校验指标) 导出 json 供人工检查
    {
        swayrecog::exportJson(res, g_overlay.currentImage.c_str(),
                              "temp\\sway_entities.json");
        dbgPrint("[摆动#1694] 物理数据已导出 sway_entities.json (%d实体 %d曲线, "
                 "校验fail=%d)\n",
                 (int)res.entities.size(), (int)res.curves.size(),
                 res.validationFails);
    }
    // FCC_DUMP_FB=1: 叠加图导出 temp/fb.png (多模态审计用; stbi按内容写png)
    {
        char fb[8] = {};
        if (GetEnvironmentVariableA("FCC_DUMP_FB", fb, sizeof(fb)) && fb[0] == '1')
            swayrecog::exportOverlay(res, pxCopy->data(), pw, ph,
                                     "temp\\fb.png");
    }
    // 物理数据曲线留存在检测状态 → 线框层叠加显示 (风主指示)
    s_detect.curves = std::move(res.curves);
}


// ============================================================================
// DX11 资源
// ============================================================================
ID3D11VertexShader* s_vs = nullptr;      // 复用 ripples vs_top_left
ID3D11PixelShader* s_psSway = nullptr;
ID3D11Buffer* s_cb = nullptr;
ID3D11Buffer* s_lineBuf = nullptr;       // StructuredBuffer<float4> 线条表
ID3D11ShaderResourceView* s_lineSRV = nullptr;
int s_lineCapacity = 0;
ID3D11Buffer* s_unitBuf = nullptr;       // StructuredBuffer<float4> 实体A表(v6)
ID3D11ShaderResourceView* s_unitSRV = nullptr;
ID3D11Buffer* s_anchorBuf = nullptr;     // StructuredBuffer<float4> 实体B表(v6: 根锚x/顶/面积)
ID3D11ShaderResourceView* s_anchorSRV = nullptr;
// v9.1: 粗网格空间索引 — shader归属循环只遍历所在格实体(O(5~15)), 与实体总数解耦
constexpr int kGridRes = 64;
ID3D11Texture2D* s_entGridTex = nullptr;            // R32G32_UINT (offset,count)
ID3D11ShaderResourceView* s_entGridSRV = nullptr;
ID3D11Buffer* s_entIdxBuf = nullptr;                // StructuredBuffer<uint> CSR索引
ID3D11ShaderResourceView* s_entIdxSRV = nullptr;
int s_entIdxCapacity = 0;
ID3D11SamplerState* s_samp = nullptr;
ID3D11SamplerState* s_sampMask = nullptr;
ID3D11RasterizerState* s_rs = nullptr;
ID3D11DepthStencilState* s_dss = nullptr;      // ← v3编辑误删, 恢复
ID3D11BlendState* s_bsOpaque = nullptr;        // ← v3编辑误删, 恢复

bool s_inited = false;                         // ← v3编辑误删, 恢复
int s_shaderGen = -1;   // #1632: 绑定 shaderMgr::version() 热重载代数

ID3D11Texture2D* s_sceneTex = nullptr;
ID3D11ShaderResourceView* s_sceneSrv = nullptr;
int s_sceneW = 0, s_sceneH = 0;

// v3: 高度场纹理 (R=forest G=grass, 根0→顶1)
ID3D11Texture2D* s_heightTex = nullptr;
ID3D11ShaderResourceView* s_heightSrv = nullptr;
bool s_heightUploaded = false;

// 相位时间 (帧率无关积分; 阵风时加速)
double s_lastTime = 0.0;
float s_phase = 0.0f;

// 风力幅值平滑 (风起渐显/风停淡出)
float s_ampSmooth = 0.0f;
float s_gustSmooth = 0.0f;
// 风向平滑 (角度最短差一阶低通, #7842 同款)
float s_dirX = 1.0f, s_dirY = 0.0f;
bool s_dirInit = false;
// 本pass CPU侧耗时 (探针诊断)
float s_swayMs = 0.0f;

bool compilePS(const char* src, ID3D11PixelShader** out) {
    ID3DBlob* blob = nullptr;
    if (!dx11CompileShader(src, "main", "ps_5_0", &blob) || !blob) return false;
    HRESULT hr = g_dx11.device->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, out);
    blob->Release();
    return SUCCEEDED(hr) && *out;
}

void releaseShaders() {
    SAFE_RELEASE(s_psSway);
    SAFE_RELEASE(s_vs);
    SAFE_RELEASE(s_cb);
    SAFE_RELEASE(s_sampMask);
    SAFE_RELEASE(s_samp);
    SAFE_RELEASE(s_rs);
    SAFE_RELEASE(s_dss);
    SAFE_RELEASE(s_bsOpaque);
    s_inited = false;
}

bool ensureShaders() {
    if (s_vs && s_psSway && s_shaderGen == (int)shaderMgr::version())
        return true;
    releaseShaders();
    s_shaderGen = (int)shaderMgr::version();

    const char* vsSrc = shaderMgr::getSource("ripples/vs_top_left.hlsl", "ripples");
    if (!vsSrc) return false;
    ID3DBlob* vsBlob = nullptr;
    if (!dx11CompileShader(vsSrc, "main", "vs_5_0", &vsBlob) || !vsBlob) return false;
    g_dx11.device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &s_vs);
    vsBlob->Release();
    if (!s_vs) return false;
    if (!compilePS(kPSSway(), &s_psSway)) return false;

    D3D11_BUFFER_DESC cbd = {};
    cbd.ByteWidth = 128; // CBSway
    cbd.Usage = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(g_dx11.device->CreateBuffer(&cbd, nullptr, &s_cb))) return false;

    // 线条 StructuredBuffer (容量固定 kMaxLines; 只在实际有线条时重建内容)
    if (!s_lineBuf) {
        D3D11_BUFFER_DESC bd = {};
        bd.ByteWidth = kMaxLines * 16;
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
        bd.StructureByteStride = 16;
        if (FAILED(g_dx11.device->CreateBuffer(&bd, nullptr, &s_lineBuf))) return false;
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
        sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        sd.Buffer.NumElements = kMaxLines;
        if (FAILED(g_dx11.device->CreateShaderResourceView(s_lineBuf, &sd, &s_lineSRV)))
            return false;
        s_lineCapacity = kMaxLines;
    }

    // v6: 植株实体 StructuredBuffer (A/B双表)
    if (!s_unitBuf) {
        D3D11_BUFFER_DESC ubd = {};
        ubd.ByteWidth = kMaxEntities * 16;
        ubd.Usage = D3D11_USAGE_DEFAULT;
        ubd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        ubd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
        ubd.StructureByteStride = 16;
        if (FAILED(g_dx11.device->CreateBuffer(&ubd, nullptr, &s_unitBuf))) return false;
        D3D11_SHADER_RESOURCE_VIEW_DESC usd = {};
        usd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        usd.Buffer.NumElements = kMaxEntities;
        if (FAILED(g_dx11.device->CreateShaderResourceView(s_unitBuf, &usd, &s_unitSRV)))
            return false;
        if (FAILED(g_dx11.device->CreateBuffer(&ubd, nullptr, &s_anchorBuf))) return false;
        if (FAILED(g_dx11.device->CreateShaderResourceView(s_anchorBuf, &usd, &s_anchorSRV)))
            return false;
    }

    // v9.1: 粗网格索引纹理 64×64 R32G32_UINT (offset,count → CSR)
    if (!s_entGridTex) {
        D3D11_TEXTURE2D_DESC gd = {};
        gd.Width = kGridRes;
        gd.Height = kGridRes;
        gd.MipLevels = 1;
        gd.ArraySize = 1;
        gd.Format = DXGI_FORMAT_R32G32_UINT;
        gd.SampleDesc.Count = 1;
        gd.Usage = D3D11_USAGE_DEFAULT;
        gd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(g_dx11.device->CreateTexture2D(&gd, nullptr, &s_entGridTex)))
            return false;
        D3D11_SHADER_RESOURCE_VIEW_DESC gsd = {};
        gsd.Format = DXGI_FORMAT_R32G32_UINT;
        gsd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        gsd.Texture2D.MipLevels = 1;
        if (FAILED(g_dx11.device->CreateShaderResourceView(s_entGridTex, &gsd,
                                                           &s_entGridSRV))) {
            SAFE_RELEASE(s_entGridTex);
            return false;
        }
    }

    D3D11_SAMPLER_DESC sd = {};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    g_dx11.device->CreateSamplerState(&sd, &s_samp);

    D3D11_SAMPLER_DESC sdMask = {};
    sdMask.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sdMask.AddressU = sdMask.AddressV = sdMask.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    g_dx11.device->CreateSamplerState(&sdMask, &s_sampMask);

    D3D11_RASTERIZER_DESC rd = {};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    g_dx11.device->CreateRasterizerState(&rd, &s_rs);

    D3D11_DEPTH_STENCIL_DESC dd = {};
    dd.DepthEnable = FALSE;
    g_dx11.device->CreateDepthStencilState(&dd, &s_dss);

    D3D11_BLEND_DESC bd = {};
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    g_dx11.device->CreateBlendState(&bd, &s_bsOpaque);

    s_inited = true;
    return true;
}

// 线条数据变化 → 上传 StructuredBuffer
void uploadLines() {
    if (!s_lineBuf || !s_detect.valid) return;
    // 填充到容量 (不足补0)
    static std::vector<float> pad;
    pad.assign((size_t)kMaxLines * 4, 0.0f);
    int n = (int)s_detect.lines.size();
    if (n > kMaxLines) n = kMaxLines;
    for (int i = 0; i < n; i++) {
        const auto& L = s_detect.lines[i];
        pad[i * 4 + 0] = L.x;
        pad[i * 4 + 1] = L.yRoot;
        pad[i * 4 + 2] = L.yTop;
        // halfW 符号编码槽位 (#8036): >0=forest, <0=grass (GPU abs 解码)
        pad[i * 4 + 3] = L.isForest ? L.halfW : -L.halfW;
    }
    g_dx11.context->UpdateSubresource(s_lineBuf, 0, nullptr, pad.data(), 0, 0);
}

// v6: 实体表 → GPU 双StructuredBuffer (entityA/entityB)
void uploadUnits() {
    if (!s_unitBuf || !s_anchorBuf || !s_detect.valid) return;
    static std::vector<float> upad, apad;
    upad.assign((size_t)kMaxEntities * 4, 0.0f);
    apad.assign((size_t)kMaxEntities * 4, 0.0f);
    int n = (int)s_entities.size();
    if (n > kMaxEntities) n = kMaxEntities;
    for (int i = 0; i < n; i++) {
        const auto& E = s_entities[i];
        upad[i * 4 + 0] = E.cx;        // A: 质心x
        upad[i * 4 + 1] = E.rootY;     //    根v
        upad[i * 4 + 2] = E.radius;    //    水平半宽UV (锥底半宽)
        upad[i * 4 + 3] = E.vTop;      //    冠顶v (v9 锥形域/锥形梯度)
        apad[i * 4 + 0] = E.trunkX;    // B: 干轴x (锥轴/干柱中轴, 摆动支点)
        apad[i * 4 + 1] = E.crownV;    //    冠底界v (干/冠分界)
        apad[i * 4 + 2] = std::min(E.areaF / 4000.0f, 1.0f); // 面积归一(惯性权重)
        // w = 16*槽位 + 类型 (#8053/#8057 GPU同槽过滤+类型物理查表)
        apad[i * 4 + 3] = (E.isForest ? 16.0f : 0.0f) + (float)E.type;
    }
    g_dx11.context->UpdateSubresource(s_unitBuf, 0, nullptr, upad.data(), 0, 0);
    g_dx11.context->UpdateSubresource(s_anchorBuf, 0, nullptr, apad.data(), 0, 0);

    // ── v9.1 粗网格空间索引: AABB光栅化→64×64 CSR (offset,count+索引表) ──
    //   归属判定 dd<9 覆盖域: |dx|<3×(1.4r)=4.2r, 纵向根/顶外扩0.08 → AABB裕度
    if (!s_entGridTex || !s_entGridSRV) return;
    constexpr int kG = kGridRes;
    static std::vector<uint32_t> goff, gidx;
    static std::vector<int> boxX0, boxX1, boxY0, boxY1;
    goff.assign((size_t)kG * kG + 1, 0);
    boxX0.clear(); boxX1.clear(); boxY0.clear(); boxY1.clear();
    for (int i = 0; i < n; i++) {
        const auto& E = s_entities[i];
        float hw = E.radius * 4.5f + 0.01f;
        int x0 = (int)((E.cx - hw) * kG), x1 = (int)((E.cx + hw) * kG);
        int y0 = (int)((E.vTop - 0.08f) * kG), y1 = (int)((E.rootY + 0.08f) * kG);
        x0 = (std::max)(0, (std::min)(kG - 1, x0));
        x1 = (std::max)(0, (std::min)(kG - 1, x1));
        y0 = (std::max)(0, (std::min)(kG - 1, y0));
        y1 = (std::max)(0, (std::min)(kG - 1, y1));
        boxX0.push_back(x0); boxX1.push_back(x1);
        boxY0.push_back(y0); boxY1.push_back(y1);
        for (int gy = y0; gy <= y1; gy++)
            for (int gx = x0; gx <= x1; gx++)
                goff[(size_t)gy * kG + gx + 1]++;
    }
    for (size_t c = 1; c < goff.size(); c++) goff[c] += goff[c - 1];
    gidx.assign(goff.back(), 0);
    {
        static std::vector<uint32_t> cur;
        cur.assign(goff.begin(), goff.end() - 1);
        for (int i = 0; i < n; i++)
            for (int gy = boxY0[i]; gy <= boxY1[i]; gy++)
                for (int gx = boxX0[i]; gx <= boxX1[i]; gx++)
                    gidx[cur[(size_t)gy * kG + gx]++] = (uint32_t)i;
    }
    {
        std::vector<uint32_t> gdata((size_t)kG * kG * 2, 0);
        for (int c = 0; c < kG * kG; c++) {
            gdata[(size_t)c * 2 + 0] = goff[c];
            gdata[(size_t)c * 2 + 1] = goff[c + 1] - goff[c];
        }
        g_dx11.context->UpdateSubresource(s_entGridTex, 0, nullptr, gdata.data(),
                                          kG * 8, 0);
    }
    if ((int)gidx.size() > s_entIdxCapacity) {
        SAFE_RELEASE(s_entIdxSRV);
        SAFE_RELEASE(s_entIdxBuf);
        s_entIdxCapacity = (int)gidx.size() + 256;
        D3D11_BUFFER_DESC ibd = {};
        ibd.ByteWidth = s_entIdxCapacity * 4;
        ibd.Usage = D3D11_USAGE_DEFAULT;
        ibd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        ibd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
        ibd.StructureByteStride = 4;
        if (FAILED(g_dx11.device->CreateBuffer(&ibd, nullptr, &s_entIdxBuf))) {
            s_entIdxCapacity = 0;
            return;
        }
        D3D11_SHADER_RESOURCE_VIEW_DESC isd = {};
        isd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        isd.Buffer.NumElements = s_entIdxCapacity;
        if (FAILED(g_dx11.device->CreateShaderResourceView(s_entIdxBuf, &isd,
                                                           &s_entIdxSRV))) {
            SAFE_RELEASE(s_entIdxBuf);
            s_entIdxCapacity = 0;
            return;
        }
    }
    if (!gidx.empty() && s_entIdxBuf) {
        // 只上传实际有效元素 (box 限制) — UpdateSubresource 无 box 时按整个
        // buffer 大小读 pData, capacity>size 时 CPU 越界读 + 垃圾入 GPU 尾部
        D3D11_BOX ibox = { 0, 0, 0, (UINT)gidx.size() * 4, 1, 1 };
        g_dx11.context->UpdateSubresource(s_entIdxBuf, 0, &ibox, gidx.data(),
                                          0, 0);
    }
}

// v3: 高度场 → 纹理 (R=forest G=grass)
void uploadHeightField() {
    if (!s_height.valid) return;
    if (!s_heightTex) {
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = kHeightRes;
        td.Height = kHeightRes;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr, &s_heightTex)))
            return;
        g_dx11.device->CreateShaderResourceView(s_heightTex, nullptr, &s_heightSrv);
        if (!s_heightSrv) {
            SAFE_RELEASE(s_heightTex);
            return;
        }
    }
    g_dx11.context->UpdateSubresource(s_heightTex, 0, nullptr,
                                      s_height.data.data(), kHeightRes * 2, 0);
    s_heightUploaded = true;
}

void destroyScene() {
    SAFE_RELEASE(s_sceneSrv);
    SAFE_RELEASE(s_sceneTex);
    s_sceneW = s_sceneH = 0;
}

bool ensureScene(int w, int h) {
    if (s_sceneTex && s_sceneW == w && s_sceneH == h) return true;
    destroyScene();
    s_sceneW = w;
    s_sceneH = h;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = (UINT)w;
    td.Height = (UINT)h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr, &s_sceneTex))) return false;
    g_dx11.device->CreateShaderResourceView(s_sceneTex, nullptr, &s_sceneSrv);
    return s_sceneSrv != nullptr;
}

bool captureScene() {
    int w = g_dx11.width, h = g_dx11.height;
    if (w < 1 || h < 1) return false;
    if (!ensureScene(w, h)) return false;

    ID3D11RenderTargetView* nullRtv = nullptr;
    g_dx11.context->OMSetRenderTargets(1, &nullRtv, nullptr);

    if (g_dx11.msaaTex) {
        if (g_dx11.msaaCount > 1)
            g_dx11.context->ResolveSubresource(s_sceneTex, 0, g_dx11.msaaTex, 0, DXGI_FORMAT_B8G8R8A8_UNORM);
        else
            g_dx11.context->CopyResource(s_sceneTex, g_dx11.msaaTex);
    } else {
        ID3D11Texture2D* backBuf = nullptr;
        g_dx11.swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&backBuf);
        if (!backBuf) return false;
        g_dx11.context->CopyResource(s_sceneTex, backBuf);
        backBuf->Release();
    }
    return true;
}

int precompileShadersImpl() {
    struct Item { const char* src; const char* target; };
    const Item items[] = {
        {shaderMgr::getSource("ripples/vs_top_left.hlsl", "ripples"), "vs_5_0"},
        {kPSSway(), "ps_5_0"},
    };
    int ok = 0;
    for (const auto& it : items) {
        ID3DBlob* blob = nullptr;
        if (it.src && dx11CompileShader(it.src, "main", it.target, &blob) && blob) {
            ++ok;
            blob->Release();
        }
    }
    ok += swayrecog::precompileShaders();   // v10: CS 识别管线 21 入口预热
    return ok;
}

} // namespace

int precompileShaders() {
    return precompileShadersImpl();
}

// ============================================================================
// #1694 物理数据叠加显示 (风主: 显示线框时同时显示识别出的物理数据)
//   树冠=深绿封闭阶梯轮廓 / 树干=橙色带宽曲线 / 柳枝=亮黄绿 / 草叶=浅绿
//   配色与 exportOverlay 一致; 曲线UV → 线框同款屏幕变换(中心/缩放/旋转)
// ============================================================================
void drawPhysicsCurvesOverlay(ImDrawList* dl, float centerX, float centerY,
                              float dispW, float dispH, float rotationDeg) {
    if (!dl || !s_detect.valid || s_detect.curves.empty()) return;
    const float rad = rotationDeg * 3.14159265f / 180.0f;
    const float rc = cosf(rad), rs = sinf(rad);
    auto toScreen = [&](float u, float v) {
        float lx = (u - 0.5f) * dispW, ly = (v - 0.5f) * dispH;
        return ImVec2(centerX + rc * lx - rs * ly, centerY + rs * lx + rc * ly);
    };
    const float lw = (std::max)(1.5f, dispW / 1600.0f);
    // 顶点预算: ImGui 单 DrawCmd 65535 顶点, 越界触发命令分裂→图元丢失
    //   (闪烁根因 #1706 已证). 曲线抽稀+总量限流.
    //   r14 (#1694): "每片草都有数据"后曲线达 2646 条 (273 干+273 冠
    //   +2092 叶) — 旧 96 条限流使 UI 下草叶一条不显示; 限流扩至全量,
    //   顶点预算 32000 (单 cmd 上限 65535 内)
    constexpr int kMaxCurvesDraw = 4096;
    constexpr int kMaxPtsPerCurve = 96;
    constexpr int kVertexBudget = 32000;
    int vertexUsed = 0;
    static std::vector<ImVec2> s_pts, s_a, s_b;   // 复用缓冲 (单渲染线程)
    int drawn = 0;
    for (const auto& C : s_detect.curves) {
        if (drawn >= kMaxCurvesDraw || vertexUsed >= kVertexBudget) break;
        const size_t nRaw = C.u.size();
        if (nRaw < 2) continue;
        // 步长抽稀: 每曲线 ≤ kMaxPtsPerCurve 点
        int step = (int)((nRaw + kMaxPtsPerCurve - 1) / kMaxPtsPerCurve);
        s_pts.clear();
        for (size_t k = 0; k < nRaw; k += step)
            s_pts.push_back(toScreen(C.u[k], C.v[k]));
        if (s_pts.size() < 2) continue;
        ImU32 col;
        float clw = lw;
        // 风主验收色标 (#1694): 树干/草叶/草茎=纯黄, 树冠闭合=纯绿
        //   r14: 叶曲线 2092 条 — alpha 降低+线宽减半, 底图草形透出
        switch (C.kind) {
        case swayrecog::CK_Crown:
            col = IM_COL32(0, 255, 0, 220); break;           // 纯绿 树冠
        case swayrecog::CK_Trunk:
            col = IM_COL32(255, 255, 0, 230); break;         // 纯黄 树干
        case swayrecog::CK_WillowBranch:
            col = IM_COL32(255, 255, 0, 210); break;         // 纯黄(弃用)
        default:
            col = IM_COL32(255, 255, 0, 110);          // 纯黄 草叶/茎
            clw = lw * 0.6f;
            break;
        }
        dl->AddPolyline(s_pts.data(), (int)s_pts.size(), col,
                        C.closed ? ImDrawFlags_Closed : 0, clw);
        vertexUsed += (int)s_pts.size() * 2;
        drawn++;
        // 带宽度曲线: 半宽>0 时画两条法向偏移轮廓 (细线, 表现带宽物理)
        if (!C.closed && C.halfW[nRaw / 2] > 0.0005f &&
            vertexUsed < kVertexBudget) {
            s_a.clear();
            s_b.clear();
            for (size_t k = 0; k < s_pts.size(); k++) {
                size_t k0 = k ? k - 1 : 0;
                size_t k1 = k + 1 < s_pts.size() ? k + 1 : s_pts.size() - 1;
                size_t j0 = k0 * step, j1 = k1 * step;
                if (j1 >= nRaw) j1 = nRaw - 1;
                float tx = C.u[j1] - C.u[j0], ty = C.v[j1] - C.v[j0];
                float tl = sqrtf(tx * tx + ty * ty);
                if (tl < 1e-6f) continue;
                float hw = C.halfW[j0];
                float ox = -ty / tl * hw * dispW, oy = tx / tl * hw * dispH;
                const ImVec2& p = s_pts[k];
                s_a.push_back(ImVec2(p.x + rc * ox - rs * oy,
                                     p.y + rs * ox + rc * oy));
                s_b.push_back(ImVec2(p.x - rc * ox + rs * oy,
                                     p.y - rs * ox - rc * oy));
            }
            ImU32 colDim = (col & 0x00FFFFFFu) | 0x90000000u;
            if (s_a.size() >= 2) {
                dl->AddPolyline(s_a.data(), (int)s_a.size(), colDim, 0,
                                lw * 0.6f);
                vertexUsed += (int)s_a.size() * 2;
            }
            if (s_b.size() >= 2 && vertexUsed < kVertexBudget) {
                dl->AddPolyline(s_b.data(), (int)s_b.size(), colDim, 0,
                                lw * 0.6f);
                vertexUsed += (int)s_b.size() * 2;
            }
        }
    }
}

bool shouldRun() {
    // #7822: 特效级别=无 — 摆动全禁
    if (aq::effectsDisabled()) return false;
    if (!g_dx11.device) return false;
    return hasWindSwayCurves();
}

void frame(const Params& p) {
    if (!g_dx11.device || !g_dx11.context || !g_dx11.swapChain) return;
    if (!ensureShaders()) return;

    ImageXform xf = makeImageXform();
    if (!xf.ok) return;

    const bool forestOn = fxcurvemask::active(fxcurvemask::Slot::Forest);
    const bool grassOn = fxcurvemask::active(fxcurvemask::Slot::Grass);
    if (!forestOn && !grassOn) return;

    // ── 线条检测: mask签名/图片变化时重算 (一次性, 非每帧) ──
    {
        const std::string& img = g_overlay.currentImage;
        size_t fs = fxcurvemask::currentCurveSig(fxcurvemask::Slot::Forest);
        size_t gs = fxcurvemask::currentCurveSig(fxcurvemask::Slot::Grass);
        if (!s_detect.valid || s_detect.image != img ||
            s_detect.forestSig != fs || s_detect.grassSig != gs) {
            runLineDetection();
            if (s_detect.valid) {
                uploadLines();
                uploadUnits();         // v4
                uploadHeightField();
            }
        }
        if (s_detect.valid && !s_heightUploaded)
            uploadHeightField();       // 设备重建后重传
    }

    // ── 时间/相位/幅值/方向平滑 (帧率无关) ──
    double now = platformGetTime();
    if (s_lastTime <= 0.0) s_lastTime = now;
    float dt = (float)(now - s_lastTime);
    s_lastTime = now;
    if (dt < 0.0f) dt = 0.0f;
    if (dt > 0.25f) dt = 0.25f;
    s_phase += dt * (1.0f + s_gustSmooth * 1.5f);

    float tau = (p.windAmp > s_ampSmooth) ? 0.25f : 0.6f;   // 快起慢收 (#7843)
    float alpha = 1.0f - expf(-dt / tau);
    s_ampSmooth += (p.windAmp - s_ampSmooth) * alpha;
    float gTau = (p.gustAmp > s_gustSmooth) ? 0.12f : 0.4f;
    float gAlpha = 1.0f - expf(-dt / gTau);
    s_gustSmooth += (p.gustAmp - s_gustSmooth) * gAlpha;

    // 风向最短差一阶低通 (#7842: τ=0.45s)
    {
        float ix = p.windDirX, iy = p.windDirY;
        float il = sqrtf(ix * ix + iy * iy);
        if (il > 1e-6f) {
            ix /= il; iy /= il;
            if (!s_dirInit) {
                s_dirX = ix; s_dirY = iy;
                s_dirInit = true;
            } else {
                float cosA = s_dirX * ix + s_dirY * iy;
                float crossZ = s_dirX * iy - s_dirY * ix;
                float ang = atan2f(crossZ, cosA);
                float dAlpha = 1.0f - expf(-dt / 0.45f);
                float rot = ang * dAlpha;
                float c = cosf(rot), s = sinf(rot);
                float nx = s_dirX * c - s_dirY * s;
                float ny = s_dirX * s + s_dirY * c;
                float nl = sqrtf(nx * nx + ny * ny);
                if (nl > 1e-6f) { s_dirX = nx / nl; s_dirY = ny / nl; }
            }
        }
    }

    if (!captureScene()) return;

    // ── 填充 cbuffer (8×float4 行布局, 与 ps_sway.hlsl 一致) ──
    CBSway cb = {};
    cb.r0[0] = xf.cx;
    cb.r0[1] = xf.cy;
    cb.r0[2] = xf.dw;
    cb.r0[3] = xf.dh;
    cb.r1[0] = xf.cosR;
    cb.r1[1] = xf.sinR;
    cb.r1[2] = 1.0f;                      // useMask
    cb.r1[3] = s_phase;                   // time
    cb.r2[0] = (float)g_dx11.width;
    cb.r2[1] = (float)g_dx11.height;
    cb.r2[2] = s_dirX;
    cb.r2[3] = s_dirY;
    float ampSafe = s_ampSmooth;
    if (ampSafe < 1e-4f) ampSafe = 0.0f;  // 无风保护: shader 早退
    cb.r3[0] = ampSafe;                   // windAmp
    cb.r3[1] = p.windTurb;                // turbAmp
    cb.r3[2] = s_gustSmooth;              // gustAmp
    cb.r3[3] = (float)((int)s_entities.size());      // v6: 实体数
    // 弯曲位移幅值 (UV): 满风时顶部最大位移
    // 树1.8%(4K≈70px) 草2.8%(4K≈110px); h²杠杆根部自动归零
    cb.r6[0] = p.forestBend * ampSafe;
    cb.r6[1] = p.grassBend * ampSafe;
    cb.r6[2] = 0.006f;                    // stemThresh: 茎附近判定余量(UV)
    cb.r6[3] = (float)((int)s_detect.lines.size());  // lineCount
    cb.r7[0] = 0.18f;                     // waveLen: 大范围波浪波长(UV)
    // v6: 基频来自 微风图片独立参数 windFrequency (#8034/#8027 风力关联)
    cb.r7[1] = (std::max)(g_config.windFrequency, 0.3f);

    // mask包围盒
    float uMin = 0, vMin = 0, uMax = 1, vMax = 1;
    if (forestOn && fxcurvemask::getBoundsUV(fxcurvemask::Slot::Forest, uMin, vMin, uMax, vMax)) {
        cb.r4[0] = uMin; cb.r4[1] = vMin;
        cb.r4[2] = uMax; cb.r4[3] = vMax;
    } else {
        cb.r4[0] = 0; cb.r4[1] = 0;
        cb.r4[2] = 1; cb.r4[3] = 1;
    }
    if (grassOn && fxcurvemask::getBoundsUV(fxcurvemask::Slot::Grass, uMin, vMin, uMax, vMax)) {
        cb.r5[0] = uMin; cb.r5[1] = vMin;
        cb.r5[2] = uMax; cb.r5[3] = vMax;
    } else {
        cb.r5[0] = 0; cb.r5[1] = 0;
        cb.r5[2] = 1; cb.r5[3] = 1;
    }

    // #1694 诊断探针(--debug, #1669节流模式; swayMs=上一帧本pass CPU耗时)
    {
        static double s_lastProbe = -1.0;
        double nowT = platformGetTime();
        if (nowT - s_lastProbe >= 1.0) {
            s_lastProbe = nowT;
            dbgPrint("[摆动#1694] entities=%d lines=%d forest=%d grass=%d amp=%.3f "
                     "dir=(%.2f,%.2f) fBend=%.4f gBend=%.4f gust=%.2f ph=%.1f "
                     "swayMs=%.2f\n",
                     (int)s_entities.size(), (int)s_detect.lines.size(),
                     (int)forestOn, (int)grassOn,
                     cb.r3[0], cb.r2[2], cb.r2[3],
                     cb.r6[0], cb.r6[1], cb.r3[2], cb.r1[3], s_swayMs);
        }
    }
    double swayT0 = platformGetTime();

    // ── 绘制: 全屏quad, 不透明替换写回 ──
    ID3D11RenderTargetView* rtv = g_dx11.msaaRtv ? g_dx11.msaaRtv : g_dx11.rtv;
    {
        D3D11_VIEWPORT vp = {};
        vp.Width = (float)g_dx11.width;
        vp.Height = (float)g_dx11.height;
        vp.MaxDepth = 1.0f;
        g_dx11.context->RSSetViewports(1, &vp);
        g_dx11.context->OMSetRenderTargets(1, &rtv, nullptr);
        g_dx11.context->OMSetBlendState(s_bsOpaque, nullptr, 0xffffffff);
        g_dx11.context->OMSetDepthStencilState(s_dss, 0);
        g_dx11.context->RSSetState(s_rs);
        g_dx11.context->IASetInputLayout(nullptr);
        g_dx11.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        g_dx11.context->VSSetShader(s_vs, nullptr, 0);
        g_dx11.context->PSSetShader(s_psSway, nullptr, 0);
        ID3D11SamplerState* samps[2] = { s_samp, s_sampMask ? s_sampMask : s_samp };
        g_dx11.context->PSSetSamplers(0, 2, samps);

        D3D11_MAPPED_SUBRESOURCE mapped;
        if (SUCCEEDED(g_dx11.context->Map(s_cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            memcpy(mapped.pData, &cb, sizeof(cb));
            g_dx11.context->Unmap(s_cb, 0);
        }
        g_dx11.context->PSSetConstantBuffers(0, 1, &s_cb);

        ID3D11ShaderResourceView* srvs[9] = {
            s_sceneSrv,
            forestOn ? fxcurvemask::srv(fxcurvemask::Slot::Forest) : nullptr,
            grassOn ? fxcurvemask::srv(fxcurvemask::Slot::Grass) : nullptr,
            s_unitSRV,          // t3 实体A表 (v6)
            s_lineSRV,          // t4 线条表
            s_heightSrv,        // t5 高度场
            s_anchorSRV,        // t6 实体B表 (v6)
            s_entGridSRV,       // t7 粗网格(offset,count) (v9.1)
            s_entIdxSRV,        // t8 CSR实体索引 (v9.1)
        };
        g_dx11.context->PSSetShaderResources(0, 9, srvs);
        g_dx11.context->Draw(4, 0);

        ID3D11ShaderResourceView* nullSrv[9] = {};
        g_dx11.context->PSSetShaderResources(0, 9, nullSrv);
    }
    s_swayMs = (float)((platformGetTime() - swayT0) * 1000.0);

    // 恢复渲染目标状态
    g_dx11.context->OMSetRenderTargets(1, &rtv, nullptr);
    D3D11_VIEWPORT vp = {};
    vp.Width = (float)g_dx11.width;
    vp.Height = (float)g_dx11.height;
    vp.MaxDepth = 1.0f;
    g_dx11.context->RSSetViewports(1, &vp);
}

void shutdown() {
    releaseShaders();
    destroyScene();
    SAFE_RELEASE(s_lineSRV);
    SAFE_RELEASE(s_lineBuf);
    SAFE_RELEASE(s_unitSRV);
    SAFE_RELEASE(s_unitBuf);
    SAFE_RELEASE(s_anchorSRV);
    SAFE_RELEASE(s_anchorBuf);
    SAFE_RELEASE(s_entGridSRV);
    SAFE_RELEASE(s_entGridTex);
    SAFE_RELEASE(s_entIdxSRV);
    SAFE_RELEASE(s_entIdxBuf);
    s_entIdxCapacity = 0;
    SAFE_RELEASE(s_heightSrv);
    SAFE_RELEASE(s_heightTex);
    s_heightUploaded = false;
    s_height = HeightField{};
    s_entities.clear();
    s_entities.shrink_to_fit();
    s_lineCapacity = 0;
    s_shaderGen = -1;
    s_lastTime = 0.0;
    s_phase = 0.0f;
    s_ampSmooth = 0.0f;
    s_gustSmooth = 0.0f;
    s_dirX = 1.0f;
    s_dirY = 0.0f;
    s_dirInit = false;
    s_detect = LineDetectState{};
    swayrecog::shutdown();   // v10: GPU 识别资源释放
}

} // namespace dx11sway

#endif
