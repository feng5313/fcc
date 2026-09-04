// ============================================================================
// fish_fbx.cpp — 鱼群粒子真实FBX模型转换 (#1776)
// 详见 fish_fbx.h 头注释。
//
// 转换管线(每fsv):
//  1. fbx::loadFbxScene 加载 res/models/fish_fsv{v}_*.fbx (内嵌64×64调色板同载)
//  2. bind世界空间顶点(node.bindNodeWorld × local)
//  3. 朝向: HEAD骨世界z > TAIL骨世界z(素材头=+Z) → 绕Y转180°(x,z→-x,-z 保持右手)
//  4. 站点 t=(zHead - z)/(zHead - zTail) ∈[0,1]; 128桶 median(y)=中轴spineY,
//     median(r)=体半径Rbody(t)  (r=截面径向距中轴距离)
//  5. 尾鳍: t>tTailRoot(首个TAIL骨站点) ∧ [鱼类 r>1.18×Rbody(tRoot) / 鳐 |x|细]
//     → u=v=chord c (根0→梢1); 其余=身体 u=4+t, v=acos(dy/r)/π 截面角(0背→1腹)
//  6. 归一化: 全长(bboxZ)=fullLenF[fsv](与VS sizeMul表严格一致), y居中
//  7. 环绕序: 面几何法线·顶点法线<0 → 换向 (FS软件背面剔除依赖一致绕序)
//  8. 皮肤烘焙: 体表非鳍三角 → (t, v×0.85) 256² 光栅化2×2超采样, 调色板UV最近邻
//     采样; 空洞膨胀填充
// ============================================================================
#include "fish_fbx.h"

#include "fbx_model.h"
#include "log.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace fishfbx {

using namespace fbx;
using namespace fbxm;
using particles::ParticleMesh;
using particles::MeshVertex;

// ---------------------------------------------------------------------------
// 常量: fsv视觉全长表 (必须与 vs_particle_mesh.glsl sizeMul 的 fullLenF 一致 —
// VS sizeMul=spScale×1.75/fullLenF, mesh全长归一化到fullLenF才能保持风主钦定的
// 现实体长层级 #1699R7)
// ---------------------------------------------------------------------------
static const float kFullLen[10] = {0.490f,0.759f,1.088f,1.200f,1.130f,0.787f,1.166f,0.432f,0.511f,0.660f};

static const char* kSpeciesFiles[10] = {
    "fish_fsv0_threestripedamsel.fbx",   // 0白条: 银身三条纹雀鲷(小型群游)
    "fish_fsv1_wheelersshrimpgoby.fbx",  // 1锦鲤: 白+橙红头纹虾虎(白底红斑最相近)
    "fish_fsv2_skipjacktuna.fbx",        // 2鲑:   纺锤形鲣鱼(青背银腹同鲑)
    "fish_fsv3_greatwhiteshark.fbx",     // 3鲨:   大白鲨直配
    "fish_fsv4_mantaray.fbx",            // 4鳐:   蝠鲼直配
    "fish_fsv5_hectordolphin.fbx",       // 5海豚: 赫克托海豚直配
    "fish_fsv6_rightwhaledolphin.fbx",   // 6鲸:   无背鳍露脊海豚(鲸形替代)
    "fish_fsv7_goldneonpygmygoby.fbx",   // 7小鱼群: 金霓虹矮虾虎(最小)
    "fish_fsv8_greenchromis.fbx",        // 8大鱼群: 青魔(经典群游鱼)
    "fish_fsv9_tucuxidolphin.fbx",       // 9海豚群: 土库海豚(与fsv5同科异种)
};

int speciesCount() { return 10; }
const char* speciesFile(int fsv) { return (fsv >= 0 && fsv < 10) ? kSpeciesFiles[fsv] : ""; }

// ---------------------------------------------------------------------------
// 模块状态
// ---------------------------------------------------------------------------
struct FishEntry {
    bool ok = false;
    ParticleMesh mesh;
    ptex::Texture skin;
    float rootZ = 0.0f;      // 尾摆枢轴z(转换后mesh单位)
    float wingDen = 0.25f;   // 翼增益分母(fsv4)
};
struct FishFbxState {
    bool tried = false;
    bool anyOk = false;
    std::string baseDir;     // exe目录
    FishEntry e[10];
};
static FishFbxState g;

bool loaded() { return g.tried; }
bool hasMesh(int fsv) { return fsv >= 0 && fsv < 10 && g.e[fsv].ok; }
bool hasSkin(int fsv) { return fsv >= 0 && fsv < 10 && g.e[fsv].ok && g.e[fsv].skin.valid(); }
const ParticleMesh& getMesh(int fsv) { return g.e[fsv].mesh; }
const ptex::Texture& getSkin(int fsv) { return g.e[fsv].skin; }
float tailRootZ(int fsv) { return (fsv >= 0 && fsv < 10) ? g.e[fsv].rootZ : 0.0f; }
float wingGainDen(int fsv) { return (fsv >= 0 && fsv < 10) ? g.e[fsv].wingDen : 0.25f; }

// ---------------------------------------------------------------------------
// cache (exe/.cache/fish_fbx_v1.cache) — 避免每次启动解析FBX+烘焙
// ---------------------------------------------------------------------------
static const uint32_t kCacheMagic = 0x46434646; // "FCFF"
static const uint32_t kCacheVersion = 3;        // 转换算法/素材变更时bump
                                                // (v2: 鳐鞭尾并body; v3: 解剖坐标烘焙+
                                                //  细节岛跳过+rootZ叶尖枢轴修复)

static std::string cachePath() { return g.baseDir + "\\.cache\\fish_fbx_v1.cache"; }

static bool saveCache() {
    FILE* fp = fopen(cachePath().c_str(), "wb");
    if (!fp) return false;
    fwrite(&kCacheMagic, 4, 1, fp);
    fwrite(&kCacheVersion, 4, 1, fp);
    for (int v = 0; v < 10; v++) {
        const FishEntry& e = g.e[v];
        fwrite(&e.ok, 1, 1, fp);
        uint8_t pad = 0; fwrite(&pad, 1, 3, fp);
        int vc = (int)e.mesh.vertices.size();
        int ic = (int)e.mesh.indices.size();
        fwrite(&vc, 4, 1, fp);
        fwrite(&ic, 4, 1, fp);
        fwrite(&e.rootZ, 4, 1, fp);
        fwrite(&e.wingDen, 4, 1, fp);
        if (vc > 0) fwrite(e.mesh.vertices.data(), sizeof(MeshVertex), (size_t)vc, fp);
        if (ic > 0) fwrite(e.mesh.indices.data(), sizeof(uint16_t), (size_t)ic, fp);
        int sw = e.skin.width, sh = e.skin.height;
        fwrite(&sw, 4, 1, fp);
        fwrite(&sh, 4, 1, fp);
        if (sw > 0 && sh > 0) fwrite(e.skin.data.data(), 4, (size_t)(sw * sh), fp);
    }
    fclose(fp);
    return true;
}

static bool loadCache() {
    FILE* fp = fopen(cachePath().c_str(), "rb");
    if (!fp) return false;
    uint32_t magic = 0, version = 0;
    if (fread(&magic, 4, 1, fp) != 1 || magic != kCacheMagic ||
        fread(&version, 4, 1, fp) != 1 || version != kCacheVersion) { fclose(fp); return false; }
    for (int v = 0; v < 10; v++) {
        FishEntry& e = g.e[v];
        uint8_t ok = 0; char pad[3];
        if (fread(&ok, 1, 1, fp) != 1 || fread(pad, 1, 3, fp) != 3) { fclose(fp); return false; }
        int vc = 0, ic = 0;
        if (fread(&vc, 4, 1, fp) != 1 || fread(&ic, 4, 1, fp) != 1 ||
            fread(&e.rootZ, 4, 1, fp) != 1 || fread(&e.wingDen, 4, 1, fp) != 1) { fclose(fp); return false; }
        if (vc < 0 || vc > 200000 || ic < 0 || ic > 400000) { fclose(fp); return false; }
        e.ok = ok != 0;
        if (vc > 0) {
            e.mesh.vertices.resize((size_t)vc);
            if (fread(e.mesh.vertices.data(), sizeof(MeshVertex), (size_t)vc, fp) != (size_t)vc) { fclose(fp); return false; }
        }
        if (ic > 0) {
            e.mesh.indices.resize((size_t)ic);
            if (fread(e.mesh.indices.data(), sizeof(uint16_t), (size_t)ic, fp) != (size_t)ic) { fclose(fp); return false; }
        }
        int sw = 0, sh = 0;
        if (fread(&sw, 4, 1, fp) != 1 || fread(&sh, 4, 1, fp) != 1) { fclose(fp); return false; }
        if (sw == 256 && sh == 256) {
            e.skin.width = sw; e.skin.height = sh; e.skin.channels = 4;
            e.skin.data.resize((size_t)(sw * sh * 4));
            if (fread(e.skin.data.data(), 4, (size_t)(sw * sh), fp) != (size_t)(sw * sh)) { fclose(fp); return false; }
        }
    }
    fclose(fp);
    g.anyOk = false;
    for (int v = 0; v < 10; v++) if (g.e[v].ok) g.anyOk = true;
    dbgPrint("[fishfbx] cache加载: %s\n", cachePath().c_str());
    return true;
}

// ---------------------------------------------------------------------------
// 转换辅助
// ---------------------------------------------------------------------------
struct ConvVert {
    float x, y, z;       // 转换后mesh空间
    float u, v;          // 标签UV (u=4+t身体 / u=c尾鳍, v=截面角或chord)
    float nx, ny, nz;
    float pu, pv;        // 素材调色板UV (烘焙用, 不进ParticleMesh)
    bool tail;           // 尾鳍标签
    bool finSkip;        // 体表鳍(烘焙跳过, 继承体色)
    float t;             // 解剖站(0头→1尾尖, 未clamp)
    float va;            // 截面角0背→1腹 (所有顶点统一算, 混合三角烘焙用 #1776修复)
};

// 皮肤烘焙尺寸 (atlas槽62-71=256×256)
static const int kSkinSize = 256;

// 最近邻调色板采样 (64×64; fbx_render约定 fy=(1-v)*mh — FBX UV v向上)
static void paletteSample(const FbxTexture& pal, float u, float vv, uint8_t out[4]) {
    int ix = (int)(u * (float)pal.w);
    int iy = (int)((1.0f - vv) * (float)pal.h);
    ix = ix < 0 ? 0 : (ix >= pal.w ? pal.w - 1 : ix);
    iy = iy < 0 ? 0 : (iy >= pal.h ? pal.h - 1 : iy);
    uint32_t c = pal.rgba[(size_t)iy * pal.w + ix];
    out[0] = (uint8_t)(c & 255);
    out[1] = (uint8_t)((c >> 8) & 255);
    out[2] = (uint8_t)((c >> 16) & 255);
    out[3] = 255;
}

// 单个fsv转换
static bool convertOne(int fsv, const std::string& path, FishEntry& out) {
    FbxSceneData s;
    if (!loadFbxScene(path, s, nullptr)) {
        dbgPrint("[fishfbx] fsv%d %s 加载失败: %s\n", fsv, path.c_str(), s.loadError.c_str());
        return false;
    }
    if (s.meshes.empty()) { dbgPrint("[fishfbx] fsv%d 无mesh\n", fsv); return false; }

    // ── 1. bind世界顶点聚合(这些素材都是单mesh, 通用处理多mesh) ──
    struct RawVert { float x,y,z,nx,ny,nz,u,v; };
    std::vector<RawVert> raws;
    raws.reserve(s.meshes[0].vertexCount);
    for (const auto& m : s.meshes) {
        Mat4 nw = (m.node >= 0 && m.node < (int)s.nodes.size())
                ? s.nodes[m.node].bindNodeWorld : mat4Identity();
        for (size_t k = 0; k < m.vertexCount; k++) {
            Vec3 p = mat4TransformPoint(nw, v3(m.px[k], m.py[k], m.pz[k]));
            Vec3 n = mat4TransformDir(nw, v3(m.nx[k], m.ny[k], m.nz[k]));
            float nl = std::sqrt(n.x*n.x + n.y*n.y + n.z*n.z);
            if (nl > 1e-8f) { n.x/=nl; n.y/=nl; n.z/=nl; }
            raws.push_back({p.x, p.y, p.z, n.x, n.y, n.z, m.u[k], m.v[k]});
        }
    }
    if (raws.empty()) return false;

    // ── 2. 朝向判定: HEAD骨 vs TAIL骨 世界z ──
    // (实测素材头=+Z尾=-Z → flip绕Y转180°后头=-z端; 翻转后统一: 头=z0(min), 尾=z1(max))
    float headZ = 0, tailZ = 0;
    bool haveHead = false, haveTail = false;
    float firstTailZ = 0;
    for (size_t i = 0; i < s.nodes.size(); i++) {
        const FbxNode& n = s.nodes[i];
        if (!n.isBone) continue;
        Vec3 wp = mat4TransformPoint(n.bindNodeWorld, n.bindPos);
        if (n.name == "HEAD") { headZ = wp.z; haveHead = true; }
        if (n.name == "TAIL") { tailZ = wp.z; haveTail = true; firstTailZ = wp.z; }
    }
    bool flip = haveHead && haveTail && (headZ > tailZ);   // 素材头=+Z → 翻转
    if (flip) {
        for (auto& r : raws) {
            r.x = -r.x; r.z = -r.z;
            r.nx = -r.nx; r.nz = -r.nz;
        }
        headZ = -headZ; tailZ = -tailZ; firstTailZ = -firstTailZ;
    }

    // ── 3. bbox(翻转后: z0=头端, z1=尾端) ──
    float x0=1e9f,x1=-1e9f,y0=1e9f,y1=-1e9f,z0=1e9f,z1=-1e9f;
    for (const auto& r : raws) {
        x0 = std::min(x0,r.x); x1 = std::max(x1,r.x);
        y0 = std::min(y0,r.y); y1 = std::max(y1,r.y);
        z0 = std::min(z0,r.z); z1 = std::max(z1,r.z);
    }
    const float spanZ = z1 - z0;
    if (spanZ < 1e-6f) return false;
    if (haveHead && haveTail && headZ > tailZ) {
        // 无法靠骨骼定向(矛盾) — 保持当前朝向(兜底)
        dbgPrint("[fishfbx] fsv%d 警告: 骨骼定向矛盾, 保持当前朝向\n", fsv);
    }

    // ── 4. 站点t + 站点桶median(中轴y / 体半径r) ──
    // t = (z - z0)/spanZ: 0=头端 → 1=尾端 (与VS行波 tAlong 头0尾1约定一致)
    const int kNB = 128;
    std::vector<float> midY(kNB, 0.0f);
    std::vector<float> medR(kNB, 0.0f);
    {
        std::vector<std::vector<float>> ys(kNB), rs(kNB);
        for (const auto& r : raws) {
            float t = (r.z - z0) / spanZ;
            int b = (int)(t * kNB); b = b<0?0:(b>=kNB?kNB-1:b);
            ys[b].push_back(r.y);
        }
        for (int b = 0; b < kNB; b++) {
            if (ys[b].empty()) { midY[b] = (b>0?midY[b-1]:(y0+y1)*0.5f); continue; }
            std::vector<float>& v = ys[b];
            std::nth_element(v.begin(), v.begin()+v.size()/2, v.end());
            midY[b] = v[v.size()/2];
        }
        for (const auto& r : raws) {
            float t = (r.z - z0) / spanZ;
            int b = (int)(t * kNB); b = b<0?0:(b>=kNB?kNB-1:b);
            float dy = r.y - midY[b];
            rs[b].push_back(std::sqrt(r.x*r.x + dy*dy));
        }
        for (int b = 0; b < kNB; b++) {
            if (rs[b].empty() || rs[b].size() < 3) { medR[b] = b>0?medR[b-1]:0.0f; continue; }
            std::vector<float>& v = rs[b];
            std::nth_element(v.begin(), v.begin()+v.size()/2, v.end());
            medR[b] = v[v.size()/2];
        }
    }
    auto bucketR = [&](float t) {
        int b = (int)(t * kNB); b = b<0?0:(b>=kNB?kNB-1:b);
        return medR[b];
    };
    auto bucketY = [&](float t) {
        int b = (int)(t * kNB); b = b<0?0:(b>=kNB?kNB-1:b);
        return midY[b];
    };

    // ── 5. tTailRoot: 首个TAIL骨站点 ──
    float tTailRoot = 0.90f;
    if (haveTail) tTailRoot = (firstTailZ - z0) / spanZ;
    tTailRoot = tTailRoot < 0.55f ? 0.55f : (tTailRoot > 0.95f ? 0.95f : tTailRoot);
    float rRoot = bucketR(tTailRoot);
    rRoot = std::max(rRoot, 1e-4f);

    // ── 6. 逐顶点分类+UV标签(翻转后世界系) ──
    std::vector<ConvVert> cv(raws.size());
    const bool isRay = (fsv == 4);
    int nTail = 0;
    float rTailMax = 0.0f;
    std::vector<std::pair<float,float>> tailRZ;   // (radial, z) 尾鳍顶点 — 鳍根枢轴用
    for (size_t i = 0; i < raws.size(); i++) {
        const RawVert& r = raws[i];
        ConvVert& c = cv[i];
        float t = (r.z - z0) / spanZ;
        float dy = r.y - bucketY(t);
        float rr = std::sqrt(r.x*r.x + dy*dy);
        c.t = t;
        c.pu = r.u; c.pv = r.v;
        c.nx = r.nx; c.ny = r.ny; c.nz = r.nz;
        c.x = r.x; c.y = r.y; c.z = r.z;
        // 截面角(所有顶点统一计算 — 混合tail/body三角的解剖坐标烘焙用)
        if (rr < 1e-6f) c.va = 0.5f;
        else {
            float dyn = dy / rr;
            c.va = std::acos(dyn < -1.0f ? -1.0f : (dyn > 1.0f ? 1.0f : dyn)) / 3.14159265f;
        }
        bool tail = false;
        if (t > tTailRoot) {
            if (isRay) tail = false;   // #1776: 鳐鞭尾并入body(随行波摆动自然, 避免
                                       // tail-wag×wing-flap复合形变撕裂; 素材鞭=细管
                                       // 无独立拍打需求, 首版从简)
            else       tail = (rr > rRoot * 1.18f);
        }
        c.tail = tail;
        if (tail) {
            nTail++;
            rTailMax = std::max(rTailMax, rr);
            tailRZ.push_back({rr, r.z});
        }
        // 体表鳍(烘焙跳过): 非尾鳍但径向明显超体半径 → 背/胸/腹鳍面
        c.finSkip = !tail && !isRay && (rr > bucketR(std::min(t, 0.999f)) * 1.30f);
        // UV标签
        if (tail) {
            float chord;
            if (isRay) chord = (t - tTailRoot) / std::max(1e-3f, (1.0f - tTailRoot));
            else       chord = (rr - rRoot) / std::max(1e-3f, (rTailMax - rRoot));
            chord = chord < 0.03f ? 0.03f : (chord > 0.985f ? 0.985f : chord);
            c.u = chord; c.v = chord;
        } else {
            float tB = t < 0.002f ? 0.002f : (t > 0.998f ? 0.998f : t);
            c.u = 4.0f + tB;
            c.v = c.va;
        }
    }
    // 尾鳍chord第二次遍历(rTailMax首遍后才能归一)
    if (nTail > 0) {
        for (auto& c : cv) {
            if (!c.tail) continue;
            float dy = c.y - bucketY(c.t);
            float rr = std::sqrt(c.x*c.x + dy*dy);
            float chord;
            if (isRay) chord = (c.t - tTailRoot) / std::max(1e-3f, (1.0f - tTailRoot));
            else       chord = (rr - rRoot) / std::max(1e-3f, (rTailMax - rRoot));
            chord = chord < 0.03f ? 0.03f : (chord > 0.985f ? 0.985f : chord);
            c.u = chord; c.v = chord;
        }
    }

    // ── 7. 归一化: 全长=fullLenF[fsv], y居中, z居中 ──
    const float scale = kFullLen[fsv] / spanZ;
    const float yMid = (y0 + y1) * 0.5f;
    const float zMid = (z0 + z1) * 0.5f;
    for (auto& c : cv) {
        c.x = (c.x - 0.0f) * scale;          // x已对称居中
        c.y = (c.y - yMid) * scale;
        c.z = (c.z - zMid) * scale;
    }
    // 尾摆枢轴z: 尾鳍根部 = 尾顶点中径向最大50%(两叶叶尖)里 z 最小15%平均
    // (#1776修复: 旧"径向最小15%"取到鞭尖/月牙尾中央凹点=枢轴偏到尾尖
    //  fsv6实测0.99站点; 叶尖根部=尾鳍作刚体摆动的真实枢轴)。回退: tTailRoot站点
    float zRootWorld;
    if (isRay || tailRZ.empty()) {
        zRootWorld = z0 + tTailRoot * spanZ;
    } else {
        std::sort(tailRZ.begin(), tailRZ.end(),
                  [](const std::pair<float,float>& a, const std::pair<float,float>& b){ return a.first < b.first; });
        size_t kHalf = std::max((size_t)1, tailRZ.size() / 2);   // 径向最大50%(叶尖侧)
        std::vector<std::pair<float,float>> tips(tailRZ.end() - kHalf, tailRZ.end());
        std::sort(tips.begin(), tips.end(),
                  [](const std::pair<float,float>& a, const std::pair<float,float>& b){ return a.second < b.second; });
        size_t kDec = std::max((size_t)1, (size_t)(tips.size() * 0.15f));
        float zSum = 0;
        for (size_t k = 0; k < kDec; k++) zSum += tips[k].second;
        zRootWorld = zSum / (float)kDec;
    }
    float zRoot = (zRootWorld - zMid) * scale;

    // ── 8. 组装ParticleMesh(三角形流, 环绕序修正) ──
    ParticleMesh& m = out.mesh;
    m.vertices.clear();
    m.indices.clear();
    m.variantOffsets.clear();
    m.textureIndex = 0;
    m.vertices.resize(raws.size());
    for (size_t i = 0; i < raws.size(); i++) {
        const ConvVert& c = cv[i];
        MeshVertex& mv = m.vertices[i];
        mv.x = c.x; mv.y = c.y; mv.z = c.z;
        mv.u = c.u; mv.v = c.v;
        float nl = std::sqrt(c.nx*c.nx + c.ny*c.ny + c.nz*c.nz);
        if (nl > 1e-8f) { mv.nx = c.nx/nl; mv.ny = c.ny/nl; mv.nz = c.nz/nl; }
        else { mv.nx = 0; mv.ny = 0; mv.nz = 1; }
    }
    size_t triCount = raws.size() / 3;
    m.indices.resize(raws.size());
    for (size_t i = 0; i < m.indices.size(); i++) m.indices[i] = (uint16_t)i;
    int nFixed = 0;
    for (size_t f = 0; f < triCount; f++) {
        uint16_t ia = m.indices[f*3+0], ib = m.indices[f*3+1], ic2 = m.indices[f*3+2];
        const MeshVertex& A = m.vertices[ia];
        const MeshVertex& B = m.vertices[ib];
        const MeshVertex& C = m.vertices[ic2];
        float e1x=B.x-A.x, e1y=B.y-A.y, e1z=B.z-A.z;
        float e2x=C.x-A.x, e2y=C.y-A.y, e2z=C.z-A.z;
        float gnx=e1y*e2z-e1z*e2y, gny=e1z*e2x-e1x*e2z, gnz=e1x*e2y-e1y*e2x;
        float vn = gnx*A.nx + gny*A.ny + gnz*A.nz;
        if (vn < 0.0f) {   // 环绕序与法线不一致 → 换向
            m.indices[f*3+1] = ic2; m.indices[f*3+2] = ib;
            nFixed++;
        }
    }
    dbgPrint("[fishfbx] fsv%d tris=%zu flip=%d tailVerts=%d windingFixed=%d tRoot=%.3f rootZ=%+.4f\n",
             fsv, triCount, (int)flip, nTail, nFixed, tTailRoot, zRoot);
    // ── 诊断(#1776验证): bbox + 俯视ASCII投影(x-z平面, 头左尾右) ──
    {
        float bx0=1e9f,bx1=-1e9f,by0=1e9f,by1=-1e9f,bz0=1e9f,bz1=-1e9f;
        for (const auto& c : cv) {
            bx0=std::min(bx0,c.x); bx1=std::max(bx1,c.x);
            by0=std::min(by0,c.y); by1=std::max(by1,c.y);
            bz0=std::min(bz0,c.z); bz1=std::max(bz1,c.z);
        }
        dbgPrint("[fishfbx] fsv%d bbox x[%.3f,%.3f] y[%.3f,%.3f] z[%.3f,%.3f] 翼展=%.3f 体高=%.3f\n",
                 fsv, bx0,bx1,by0,by1,bz0,bz1, bx1-bx0, by1-by0);
        // t桶分类计数(16桶): 定位未烘焙区间根因
        {
            int cntBody[16] = {0}, cntTail[16] = {0}, cntFin[16] = {0};
            for (const auto& c : cv) {
                int b = (int)(c.t * 15.999f); b = b<0?0:(b>15?15:b);
                if (c.tail) cntTail[b]++;
                else if (c.finSkip) cntFin[b]++;
                else cntBody[b]++;
            }
            char row2[256]; int rn = 0;
            for (int b = 0; b < 16; b++)
                rn += snprintf(row2+rn, sizeof(row2)-rn, "[%d:%d/%d/%d]",
                               b, cntBody[b], cntFin[b], cntTail[b]);
            dbgPrint("[fishfbx] fsv%d t桶分类(body/fin/tail): %s\n", fsv, row2);
        }
    }

    // ── 9. 皮肤烘焙: 体表三角→FS身体带映射坐标, 调色板取色 ──
    if (s.textures.empty() || s.textures[0].rgba.empty()) {
        dbgPrint("[fishfbx] fsv%d 无内嵌调色板, 皮肤留空(回退程序化)\n", fsv);
        return true;   // mesh可用, 皮肤回退
    }
    const FbxTexture& pal = s.textures[0];
    ptex::Texture& tex = out.skin;
    tex.width = kSkinSize; tex.height = kSkinSize; tex.channels = 4;
    tex.data.assign((size_t)(kSkinSize * kSkinSize * 4), 0);
    std::vector<uint8_t> painted((size_t)(kSkinSize * kSkinSize), 0);
    // FS身体带映射: 身体 uvi=(t, vAngle×0.85) (fs_particle_mesh vType==6 isBodyU分支)
    // ── 主色统计(#1776修复: 嘴/眼/鳃细节岛色块错位烘焙=头/身错色斑根因) ──
    // 素材调色板=多彩块共享板, 细节部件(嘴线橙/眼黑/鳃裂)映射专属色块; 这些
    // 三角的解剖位置在身体带内, 烘焙把细节色涂进身体带=错位色斑。体表色直方
    // 图top3主色(如鲸背黑/腹白/鳍灰), 三角三顶点全不匹配任一主色→细节岛→
    // 跳过烘焙(FS继承体色, 低模渲染尺寸下比错位花斑干净)
    uint8_t mainCols[3][4] = {};
    {
        const int kQ = 16;                                   // 4bit/通道量化 4096桶
        std::vector<int> hist((size_t)kQ * kQ * kQ, 0);
        for (size_t f = 0; f < triCount; f++) {
            const ConvVert* tv[3] = { &cv[f*3+0], &cv[f*3+1], &cv[f*3+2] };
            for (int k = 0; k < 3; k++) {
                if (tv[k]->tail) continue;
                uint8_t col[4];
                paletteSample(pal, tv[k]->pu, tv[k]->pv, col);
                hist[((col[0]>>4)*kQ + (col[1]>>4))*kQ + (col[2]>>4)]++;
            }
        }
        for (int m = 0; m < 3; m++) {
            int best = -1; int bestC = 0;
            for (size_t h = 0; h < hist.size(); h++) {
                if (hist[h] > bestC) { bestC = hist[h]; best = (int)h; }
            }
            if (best < 0 || bestC == 0) break;
            mainCols[m][0] = (uint8_t)(((best / (kQ*kQ)) << 4) + 8);
            mainCols[m][1] = (uint8_t)((((best / kQ) % kQ) << 4) + 8);
            mainCols[m][2] = (uint8_t)(((best % kQ) << 4) + 8);
            mainCols[m][3] = 1;
            // 清空该桶4bit邻域(防top2/3取到同色近邻)
            int r0 = best / (kQ*kQ), g0 = (best / kQ) % kQ, b0 = best % kQ;
            for (int dr = -1; dr <= 1; dr++) for (int dg = -1; dg <= 1; dg++) for (int db = -1; db <= 1; db++) {
                int r = r0+dr, gg = g0+dg, b = b0+db;
                if (r<0||r>=kQ||gg<0||gg>=kQ||b<0||b>=kQ) continue;
                hist[((r*kQ)+gg)*kQ+b] = 0;
            }
        }
        dbgPrint("[fishfbx] fsv%d 主色: (%d,%d,%d)(%d,%d,%d)(%d,%d,%d)\n", fsv,
                 mainCols[0][0], mainCols[0][1], mainCols[0][2],
                 mainCols[1][0], mainCols[1][1], mainCols[1][2],
                 mainCols[2][0], mainCols[2][1], mainCols[2][2]);
    }
    auto colDist2 = [](const uint8_t a[4], const uint8_t b[4]) {
        float dx = (float)a[0]-b[0], dy2 = (float)a[1]-b[1], dz = (float)a[2]-b[2];
        return dx*dx + dy2*dy2 + dz*dz;
    };
    auto isBodyColor = [&](const uint8_t col[4]) {
        for (int m = 0; m < 3; m++) {
            if (!mainCols[m][3]) break;                        // 未填充的主色槽跳过
            if (colDist2(col, mainCols[m]) < 0.30f * 0.30f * 255.0f * 255.0f) return true;
        }
        return false;
    };
    for (size_t f = 0; f < triCount; f++) {
        const ConvVert& A = cv[f*3+0];
        const ConvVert& B = cv[f*3+1];
        const ConvVert& C = cv[f*3+2];
        if (A.tail && B.tail && C.tail) continue;          // 全尾鳍三角不烘焙(继承体色)
        if (A.finSkip && B.finSkip && C.finSkip) continue; // 全鳍三角不烘焙
        // 细节岛判定: 三顶点采样色全非体色 → 嘴/眼/鳃细节, 不烘焙(继承体色)
        {
            uint8_t ca[4], cb2[4], cc3[4];
            paletteSample(pal, A.pu, A.pv, ca);
            paletteSample(pal, B.pu, B.pv, cb2);
            paletteSample(pal, C.pu, C.pv, cc3);
            if (!isBodyColor(ca) && !isBodyColor(cb2) && !isBodyColor(cc3)) continue;
        }
        // 体表三角: 2×2超采样光栅化 (UV空间)
        // 解剖坐标映射(#1776修复): 统一用(c.t, va×0.85) — 旧(c.u-4, c.v×0.85)对
        // 混合tail三角的尾顶点产生mu<0坐标→光栅化区域偏移+三角被跳→t>0.6体表银灰空洞
        auto mapUV = [](const ConvVert& c, float& mu, float& mv) {
            mu = c.t < 0.002f ? 0.002f : (c.t > 0.998f ? 0.998f : c.t);  // 站点0-1
            mv = c.va * 0.85f;        // 背0→腹0.85
        };
        float au, av, bu, bv, cu2, cv2;
        mapUV(A, au, av); mapUV(B, bu, bv); mapUV(C, cu2, cv2);
        float mu0 = std::min(au, std::min(bu, cu2)) * kSkinSize - 1.5f;
        float mu1 = std::max(au, std::max(bu, cu2)) * kSkinSize + 1.5f;
        float mv0 = std::min(av, std::min(bv, cv2)) * kSkinSize - 1.5f;
        float mv1 = std::max(av, std::max(bv, cv2)) * kSkinSize + 1.5f;
        int ix0 = (int)std::floor(mu0), ix1 = (int)std::ceil(mu1);
        int iy0 = (int)std::floor(mv0), iy1 = (int)std::ceil(mv1);
        ix0 = ix0<0?0:ix0; iy0 = iy0<0?0:iy0;
        ix1 = ix1>=kSkinSize?kSkinSize-1:ix1; iy1 = iy1>=kSkinSize?kSkinSize-1:iy1;
        if (ix1 < ix0 || iy1 < iy0) continue;
        float d = (bu-au)*(cv2-av) - (bv-av)*(cu2-au);
        if (std::fabs(d) < 1e-12f) continue;
        for (int py = iy0; py <= iy1; py++) {
            for (int px = ix0; px <= ix1; px++) {
                for (int sy = 0; sy < 2; sy++) {
                    for (int sx = 0; sx < 2; sx++) {
                        float fx = ((float)px + 0.25f + 0.5f*sx) / (float)kSkinSize;
                        float fy = ((float)py + 0.25f + 0.5f*sy) / (float)kSkinSize;
                        float w0 = ((bu-fx)*(cv2-fy) - (bv-fy)*(cu2-fx)) / d;
                        float w1 = ((cu2-fx)*(av-fy) - (cv2-fy)*(au-fx)) / d;
                        float w2 = 1.0f - w0 - w1;
                        if (w0 < -0.001f || w1 < -0.001f || w2 < -0.001f) continue;
                        // 重心坐标插值调色板UV(取最大权重顶点最近邻, 避免跨色块混色)
                        // #1776修复: 混合三角中尾/鳍顶点的岛色不参与采样 — 大白鲨
                        // 白尾鳍下叶/白鳍缘岛色经混合三角涂进尾柄/背带=亮白竖块根因;
                        // 尾/鳍顶点仅提供解剖位置, 颜色一律取body顶点(继承体表色)
                        int wMaxK = (w0 >= w1 && w0 >= w2) ? 0 : (w1 >= w2 ? 1 : 2);
                        if (cv[f*3+wMaxK].tail || cv[f*3+wMaxK].finSkip) {
                            // 最大权重者是尾/鳍顶点 → 退而取权重次大的body顶点
                            float wB = (wMaxK == 0) ? -1.0f : w0;
                            float wB1 = (wMaxK == 1) ? -1.0f : w1;
                            float wB2 = (wMaxK == 2) ? -1.0f : w2;
                            int wAlt = (wB >= wB1 && wB >= wB2) ? 0 : (wB1 >= wB2 ? 1 : 2);
                            if (cv[f*3+wAlt].tail || cv[f*3+wAlt].finSkip) wAlt = wMaxK; // 全尾鳍兜底
                            wMaxK = wAlt;
                        }
                        float pu, pv;
                        if (wMaxK == 0)      { pu = A.pu; pv = A.pv; }
                        else if (wMaxK == 1) { pu = B.pu; pv = B.pv; }
                        else                 { pu = C.pu; pv = C.pv; }
                        uint8_t col[4];
                        paletteSample(pal, pu, pv, col);
                        uint8_t* p8 = &tex.data[((size_t)py * kSkinSize + px) * 4];
                        p8[0] = col[0]; p8[1] = col[1]; p8[2] = col[2];
                        p8[3] = 255;
                        painted[(size_t)py * kSkinSize + px] = 1;
                    }
                }
            }
        }
    }
    // 列内竖向填充(#1776修复: 低模细尾柄截面顶点稀疏va∈{0,0.5,1}几条线,
    // (t,vA)映射下三角退化成水平细条, 条间va空隙>膨胀16迭代射程→银灰孤岛
    // =渲染白色碎斑根因)。同t列内上下最近painted线性插值=同截面va渐变, 语义自然
    for (int px = 0; px < kSkinSize; px++) {
        int py = 0;
        while (py < kSkinSize) {
            if (painted[(size_t)py * kSkinSize + px]) { py++; continue; }
            int p0 = py;
            while (py < kSkinSize && !painted[(size_t)py * kSkinSize + px]) py++;
            if (py >= kSkinSize) break;                        // 尾部无下界, 膨胀兜底
            int p1 = py;
            if (p0 == 0) continue;                             // 顶部无上界, 膨胀兜底
            const uint8_t* q0 = &tex.data[((size_t)(p0 - 1) * kSkinSize + px) * 4];
            const uint8_t* q1 = &tex.data[((size_t)p1 * kSkinSize + px) * 4];
            for (int q = p0; q < p1; q++) {
                float w = (float)(q - p0 + 1) / (float)(p1 - p0 + 1);
                uint8_t* p8 = &tex.data[((size_t)q * kSkinSize + px) * 4];
                p8[0]=(uint8_t)(q0[0]+(q1[0]-q0[0])*w);
                p8[1]=(uint8_t)(q0[1]+(q1[1]-q0[1])*w);
                p8[2]=(uint8_t)(q0[2]+(q1[2]-q0[2])*w);
                p8[3]=255;
                painted[(size_t)q * kSkinSize + px] = 1;
            }
        }
    }
    // 空洞膨胀填充(未painted像素取4邻painted均值, 迭代至满)
    for (int iter = 0; iter < 16; iter++) {
        int nFilled = 0;
        std::vector<uint8_t> newPaint = painted;
        for (int py = 0; py < kSkinSize; py++) {
            for (int px = 0; px < kSkinSize; px++) {
                size_t idx = (size_t)py * kSkinSize + px;
                if (painted[idx]) continue;
                int sum[3] = {0,0,0}, cnt = 0;
                const int nb[4][2] = {{1,0},{-1,0},{0,1},{0,-1}};
                for (int k = 0; k < 4; k++) {
                    int nx2 = px + nb[k][0], ny2 = py + nb[k][1];
                    if (nx2 < 0 || nx2 >= kSkinSize || ny2 < 0 || ny2 >= kSkinSize) continue;
                    size_t nidx = (size_t)ny2 * kSkinSize + nx2;
                    if (!painted[nidx]) continue;
                    const uint8_t* p8 = &tex.data[nidx * 4];
                    sum[0]+=p8[0]; sum[1]+=p8[1]; sum[2]+=p8[2]; cnt++;
                }
                if (cnt > 0) {
                    uint8_t* p8 = &tex.data[idx * 4];
                    p8[0]=(uint8_t)(sum[0]/cnt); p8[1]=(uint8_t)(sum[1]/cnt);
                    p8[2]=(uint8_t)(sum[2]/cnt); p8[3]=255;
                    newPaint[idx] = 1;
                    nFilled++;
                }
            }
        }
        painted.swap(newPaint);
        if (nFilled == 0) break;
    }
    // 残余未painted(孤岛)填中性银灰
    for (size_t idx = 0; idx < painted.size(); idx++) {
        if (painted[idx]) continue;
        uint8_t* p8 = &tex.data[idx * 4];
        p8[0]=150; p8[1]=160; p8[2]=170; p8[3]=255;
    }
    dbgPrint("[fishfbx] fsv%d 皮肤烘焙完成 %dx%d (调色板%dx%d)\n", fsv, kSkinSize, kSkinSize, pal.w, pal.h);
    {   // 烘焙覆盖率诊断(银灰孤岛=采样到未烘焙区的量化指标)
        int nPainted = 0;
        for (size_t idx = 0; idx < painted.size(); idx++) if (painted[idx]) nPainted++;
        dbgPrint("[fishfbx] fsv%d 烘焙覆盖率=%.1f%% (painted=%d/65536)\n",
                 fsv, 100.0 * nPainted / painted.size(), nPainted);
    }

    out.ok = true;
    out.rootZ = zRoot;
    out.wingDen = 0.25f;
    if (isRay) {
        float xmax = 0;
        for (const auto& c : cv) xmax = std::max(xmax, std::fabs(c.x));
        out.wingDen = std::max(xmax * 0.75f, 0.05f);   // 翼尖增益≈1.33
    }
    return true;
}

// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// 素材路径解析 (与shaderMgr同级搜索: <exe>\res → <exe>\..\..\res → cwd\res)
// ---------------------------------------------------------------------------
static std::string resolveResDir() {
    char exePath[MAX_PATH] = {0};
    if (GetModuleFileNameA(nullptr, exePath, MAX_PATH) > 0) {
        char* slash = strrchr(exePath, '\\');
        if (slash) *slash = '\0';
        std::string p1 = std::string(exePath) + "\\res\\models";
        if (GetFileAttributesA(p1.c_str()) != INVALID_FILE_ATTRIBUTES) return std::string(exePath) + "\\res";
        std::string up = std::string(exePath) + "\\..\\..";
        char full[MAX_PATH] = {0};
        if (GetFullPathNameA(up.c_str(), MAX_PATH, full, nullptr)) {
            std::string p2 = std::string(full) + "\\res\\models";
            if (GetFileAttributesA(p2.c_str()) != INVALID_FILE_ATTRIBUTES) return std::string(full) + "\\res";
        }
    }
    return "res";   // cwd相对兜底
}

bool ensureLoaded(const char* exeDirUtf8) {
    if (g.tried) return g.anyOk;
    g.tried = true;
    g.baseDir = exeDirUtf8 ? exeDirUtf8 : ".";
    // 素材目录: exeDir/res 不存在时回退开发树根 (build\Release直接运行/构建后处理场景)
    std::string resDir = resolveResDir();   // 绝对路径 或 cwd相对"res"
    if (resDir != "res") {
        char full[MAX_PATH] = {0};
        if (GetFullPathNameA((resDir + "\\..").c_str(), MAX_PATH, full, nullptr))
            g.baseDir = full;               // res父目录 = baseDir(含res/与.cache/)
    }
    if (loadCache()) return g.anyOk;
    for (int v = 0; v < 10; v++) {
        std::string path = g.baseDir + "\\res\\models\\" + kSpeciesFiles[v];
        convertOne(v, path, g.e[v]);
    }
    g.anyOk = false;
    for (int v = 0; v < 10; v++) if (g.e[v].ok) g.anyOk = true;
    if (g.anyOk) saveCache();
    return g.anyOk;
}

void shutdown() {
    g = FishFbxState{};
}

} // namespace fishfbx
