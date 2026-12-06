// ============================================================================
// fbx_model.cpp — FBX 场景加载/转换/烘焙 + 运行期姿态评估
//
// 流程: ufbx_load_file(右手Y-up统一) → 节点表(mesh∪骨骼∪祖先, 拓扑序)
//   → 网格三角化(per-index SoA) + 蒙皮权重(≤4/顶点) + 材质/贴图(stb解码+mip)
//   → 动画烘焙(ufbx_evaluate_transform 逐节点 30fps local TRS, 长动画自动降帧率)
//   → 释放 ufbx_scene。运行期 evaluatePose/computeSkinMatrices/skinMesh 零 ufbx 依赖。
//
// 静态(无动画)场景: 顶点加载时直接烘焙到世界空间, 运行期蒙皮退化为 identity。
// ============================================================================
#include "crt_safe.h"
#include "fbx_model.h"

#include <cstdlib>

#include "log.h"
#include "fpk.h"
#include "stb_image.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <map>
#include <unordered_map>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include "ufbx.h"

namespace fbx {

static fbxm::Vec3 toV3(const ufbx_vec3& v) { return {(float)v.x, (float)v.y, (float)v.z}; }
static fbxm::Quat toQuat(const ufbx_quat& q) {
    return {(float)q.x, (float)q.y, (float)q.z, (float)q.w};
}
// ufbx_matrix: 4x3 仿射, 内存布局 = cols[4] 列主序 v[0..11]
//   v[0..2]=cols[0](X基) v[3..5]=cols[1] v[6..8]=cols[2] v[9..11]=cols[3](平移)
//   mXY 语义: X=列号, Y=行号（如 m10 = 第0列第1行）
// → fbxm::Mat4 列主序 4x4（末行 0,0,0,1）
static fbxm::Mat4 toMat4(const ufbx_matrix& m) {
    const double* v = &m.m00;
    fbxm::Mat4 r;
    r.m[0] = (float)v[0];
    r.m[1] = (float)v[1];
    r.m[2] = (float)v[2];
    r.m[3] = 0;
    r.m[4] = (float)v[3];
    r.m[5] = (float)v[4];
    r.m[6] = (float)v[5];
    r.m[7] = 0;
    r.m[8] = (float)v[6];
    r.m[9] = (float)v[7];
    r.m[10] = (float)v[8];
    r.m[11] = 0;
    r.m[12] = (float)v[9];
    r.m[13] = (float)v[10];
    r.m[14] = (float)v[11];
    r.m[15] = 1;
    return r;
}

// ----------------------------------------------------------------------------
// 贴图解码（内嵌 blob 或外部文件）+ mip 金字塔
// 导出为共享算子(fbx/gltf 加载器公用, 声明见 fbx_model.h)
// ----------------------------------------------------------------------------
bool decodeTexturePixels(const unsigned char* data, int len, FbxTexture& out) {
    int w = 0, h = 0, comp = 0;
    unsigned char* px = stbi_load_from_memory(data, len, &w, &h, &comp, 4);
    if (!px || w <= 0 || h <= 0) {
        stbi_image_free(px);
        return false;
    }
    if (w > 2048 || h > 2048) {  // 超大贴图 box 降采样到 ≤2048
        int nw = std::min(2048, w), nh = std::min(2048, h);
        std::vector<uint32_t> tmp((size_t)nw * nh);
        for (int y = 0; y < nh; ++y)
            for (int x = 0; x < nw; ++x) {
                int sx0 = (int)((int64_t)x * w / nw), sx1 = (int)((int64_t)(x + 1) * w / nw);
                int sy0 = (int)((int64_t)y * h / nh), sy1 = (int)((int64_t)(y + 1) * h / nh);
                if (sx1 <= sx0) sx1 = sx0 + 1;
                if (sy1 <= sy0) sy1 = sy0 + 1;
                int64_t r = 0, g = 0, b = 0, a = 0, n = 0;
                for (int sy = sy0; sy < sy1 && sy < h; ++sy)
                    for (int sx = sx0; sx < sx1 && sx < w; ++sx) {
                        const unsigned char* p = px + ((size_t)sy * w + sx) * 4;
                        r += p[0];
                        g += p[1];
                        b += p[2];
                        a += p[3];
                        ++n;
                    }
                tmp[(size_t)y * nw + x] = (uint32_t)(r / n) | ((uint32_t)(g / n) << 8) |
                                          ((uint32_t)(b / n) << 16) | ((uint32_t)(a / n) << 24);
            }
        out.w = nw;
        out.h = nh;
        out.rgba = std::move(tmp);
    } else {
        out.w = w;
        out.h = h;
        out.rgba.resize((size_t)w * h);
        std::memcpy(out.rgba.data(), px, (size_t)w * h * 4);
    }
    stbi_image_free(px);
    return true;
}

// UV 可达性背景填充 — 抠图素材皮肤区四周是各色 chroma 背景, mip 平均与
// 双线性采样会把背景色混进皮肤区边缘。按几何判定: 光栅化全部 mesh 的 UV
// 三角形 → 被引用像素=皮肤区, 未被引用像素=背景 → 用 4 向最近引用像素的
// 距离反比加权色填充。填充后 mip 链在引用区边界两侧颜色连续, 背景色不再混入。

void buildMips(FbxTexture& tex);  // 前向声明(下方共享定义, 见 fbx_model.h)

// alpha 语义复扫 — 共享算子(声明见 fbx_model.h), fbx/gltf 加载器公用。
// 忠实按贴图数据渲染: 解码自带 alpha 通道(PNG/TGA/32bpp BMP/DDS 等)决定
// 半透明。存在 alpha<250 像素=true → 光栅化半透明批次参与深度排序。
// 色度键适配(applyTextureKeys)产生新 alpha 后亦复扫。
// #2319: 同步统计真半透明占比 softAlphaRatio (0<a<250, 全透不计; 纯数据
// 事实, 判档阈值归消费者)。
void rescanAlphaSemantics(FbxTexture& tex) {
    tex.hasAlpha = false;
    tex.softAlphaRatio = 0.f;
    if (tex.rgba.empty()) return;
    const size_t n = (size_t)tex.w * (size_t)tex.h;
    size_t soft = 0;
    for (size_t i = 0; i < n; ++i) {
        const unsigned a = (tex.rgba[i] >> 24) & 0xFF;
        if (a < 250) {
            tex.hasAlpha = true;
            if (a > 0) ++soft;
        }
    }
    tex.softAlphaRatio = n ? (float)soft / (float)n : 0.f;
}

// ----------------------------------------------------------------------------
// 通用色度键素材适配 — 标准 chroma key 滤镜语义(同 ffmpeg
// chromakey): 像素与各 key 色的颜色距离(各分量最大差, 0..1)决定 alpha:
//   d >= tol            → alpha=255 (保留)
//   d <= tol-soft       → alpha=0 (全透)
//   中间线性衰减          (soft=0 硬边)
// 多 key 取最小不透明度(离任何 key 近即透)。无颜色卫哨/无内容启发式 —
// 素材语义(哪些颜色是幕)完全由调用方声明。
// 配套 dilate: 全透像素的 RGB 用邻域不透明色逐轮扩张改写(alpha 恒 0) —
// 游戏贴图标准工序(压缩前 dilate), 消除 mip/双线性把幕布垃圾色拉入边缘。
// ----------------------------------------------------------------------------
// ----------------------------------------------------------------------------
// 像素级通用算子(applyTextureKeys 的独立形态, 声明见 fbx_model.h)
// ----------------------------------------------------------------------------
void chromaKeyPixels(std::vector<uint32_t>& px, int w, int h, const FbxChromaKey* keys, int nkeys) {
    if (w <= 0 || h <= 0 || nkeys <= 0 || px.empty()) return;
    const int nk = std::min(8, nkeys);
    const size_t N = (size_t)w * (size_t)h;
    if (px.size() < N) return;
    uint32_t* px0 = px.data();
    for (size_t i = 0; i < N; ++i) {
        const uint32_t c = px0[i];
        const float r = (float)(c & 255) * (1.0f / 255.0f);
        const float g = (float)((c >> 8) & 255) * (1.0f / 255.0f);
        const float b = (float)((c >> 16) & 255) * (1.0f / 255.0f);
        float aMin = 1.0f;
        for (int k = 0; k < nk && aMin > 0.0f; ++k) {
            const FbxChromaKey& ck = keys[k];
            float d = std::max(std::fabs(r - ck.rgb[0]),
                               std::max(std::fabs(g - ck.rgb[1]), std::fabs(b - ck.rgb[2])));
            float soft = std::max(ck.soft, 1e-4f);
            float a;
            if (d >= ck.tol)
                a = 1.0f;
            else if (d <= ck.tol - soft)
                a = 0.0f;
            else
                a = (d - (ck.tol - soft)) / soft;
            if (a < aMin) aMin = a;
        }
        px0[i] = (c & 0x00FFFFFFu) | ((uint32_t)(aMin * 255.0f + 0.5f) << 24);
    }
}

void dilateTransparentPixels(std::vector<uint32_t>& px, int w, int h, int iters) {
    if (w <= 1 || h <= 1 || iters <= 0 || px.empty()) return;
    const size_t N = (size_t)w * (size_t)h;
    if (px.size() < N) return;
    uint32_t* px0 = px.data();
    std::vector<uint8_t> src(N, 0);  // 1=可作色源(原不透明)
    for (size_t i = 0; i < N; ++i)
        src[i] = ((px0[i] >> 24) & 0xFF) >= 250 ? 1 : 0;
    std::vector<size_t> pending;  // 本轮新填充索引(轮末并入 src; #3086: 原uint8_t在N>255时截断索引=dilate色源标记错位)
    std::vector<uint32_t> nxt(N);
    for (int it = 0; it < iters; ++it) {
        bool any = false;
        pending.clear();
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                size_t i = (size_t)y * w + x;
                if (src[i]) {
                    nxt[i] = px0[i];
                    continue;
                }
                uint32_t accR = 0, accG = 0, accB = 0, accW = 0;
                for (int dy = -1; dy <= 1; ++dy)
                    for (int dx = -1; dx <= 1; ++dx) {
                        if (!dx && !dy) continue;
                        int yy = y + dy, xx = x + dx;
                        if (yy < 0 || yy >= h || xx < 0 || xx >= w) continue;
                        size_t j = (size_t)yy * w + xx;
                        if (!src[j]) continue;
                        uint32_t cj = px0[j];
                        accR += cj & 0xFF;
                        accG += (cj >> 8) & 0xFF;
                        accB += (cj >> 16) & 0xFF;
                        accW++;
                    }
                if (accW) {
                    uint32_t r = (accR + accW / 2) / accW, g = (accG + accW / 2) / accW,
                             b = (accB + accW / 2) / accW;
                    nxt[i] = r | (g << 8) | (b << 16);  // alpha 保持 0
                    pending.push_back(i);
                    any = true;
                } else {
                    nxt[i] = px0[i];
                }
            }
        }
        std::memcpy(px0, nxt.data(), N * 4);
        for (size_t i : pending)
            src[i] = 1;  // 新填充像素下轮作为色源
        if (!any) break;
    }
}

bool applyTextureKeys(FbxSceneData& scene, const FbxTextureKeyParams& p) {
    if (!p.on || p.nkeys <= 0) return false;
    const int nk = std::min(8, p.nkeys);
    for (auto& tex : scene.textures) {
        const int W = tex.w, H = tex.h;
        if (W <= 1 || H <= 1 || tex.rgba.empty()) continue;
        tex.rgba.resize((size_t)W * (size_t)H);  // 截断旧 mip 链
        // 1) 色度键 + 2) dilate (通用算子复用, 语义与原内联实现一致)
        chromaKeyPixels(tex.rgba, W, H, p.keys, nk);
        dilateTransparentPixels(tex.rgba, W, H, (int)std::ceil(p.dilate));
        // 3) mip 重建 + alpha 语义复扫
        buildMips(tex);
        rescanAlphaSemantics(tex);
    }
    return true;
}

// mip 金字塔构建 — 共享算子(声明见 fbx_model.h)
// 二值覆盖类贴图(mip0存在alpha<250且真半透明占比<2% = alpha几乎只有0/255两档:
// 毛壳蒙版/植被卡/色度键抠图)alpha降采样用max — 覆盖率保持(植被/毛发标准
// 工序): mip texel只要覆盖区内有任一不透明源即不透明, 远近观感恒定,
// 消除均值滤波把透明缝隙平均成中间alpha的距离翻转(远看密实近看稀疏)。
// 渐变半透明贴图(鱼鳍/薄纱)保持mean(灰度语义忠实)。
void buildMips(FbxTexture& tex) {
    int w = tex.w, h = tex.h;
    // 先扫 mip0 判档: hasAlpha(存在<250) 且 soft(0<a<250)占比<2% → 二值覆盖类
    bool covMax = false;
    {
        const size_t n = (size_t)w * h;
        if (n && !tex.rgba.empty()) {
            size_t soft = 0, has = 0;
            const uint32_t* p = tex.rgba.data();
            for (size_t i = 0; i < n; ++i) {
                const unsigned a = (p[i] >> 24) & 0xFFu;
                if (a < 250) {
                    ++has;
                    if (a > 0) ++soft;
                }
            }
            covMax = (has > 0) && ((float)soft / (float)n < 0.02f);
        }
    }
    tex.mipOffsets.clear();
    tex.mipOffsets.push_back(0);
    size_t srcBase = 0;  // 源级基址 — rgba 是全链拼接存储!
    while (w > 1 || h > 1) {
        int nw = std::max(1, w / 2), nh = std::max(1, h / 2);
        size_t base = tex.rgba.size();
        tex.mipOffsets.push_back((int)base);
        tex.rgba.resize(base + (size_t)nw * nh);
        for (int y = 0; y < nh; ++y)
            for (int x = 0; x < nw; ++x) {
                int x0 = x * 2, y0 = y * 2;
                int x1 = std::min(x0 + 1, w - 1), y1 = std::min(y0 + 1, h - 1);
                // 必须从上一级的 srcBase 读: rgba 是全链拼接存储,
                // 裸读 rgba[y0*w+x0] 会把 mip0 左上角当上一级采样,
                // mip≥2 内容错位 → 渲染出现色块/横纹。
                const uint32_t* p00 = &tex.rgba[srcBase + (size_t)y0 * w + x0];
                const uint32_t* p01 = &tex.rgba[srcBase + (size_t)y0 * w + x1];
                const uint32_t* p10 = &tex.rgba[srcBase + (size_t)y1 * w + x0];
                const uint32_t* p11 = &tex.rgba[srcBase + (size_t)y1 * w + x1];
                auto ch = [](uint32_t c, int sh) { return (int)((c >> sh) & 0xFF); };
                int a00 = ch(*p00, 24), a01 = ch(*p01, 24), a10 = ch(*p10, 24), a11 = ch(*p11, 24);
                int64_t sa = a00 + a01 + a10 + a11;
                uint32_t r, g, b, a;
                if (covMax && sa > 0) {
                    // 覆盖保持: alpha=max, RGB=最高alpha texel的颜色(边缘不染
                    // 透明区背景色, 等价逐级dilate)
                    const uint32_t* ps[4] = {p00, p01, p10, p11};
                    const int as[4] = {a00, a01, a10, a11};
                    int bi = 0;
                    for (int k = 1; k < 4; ++k)
                        if (as[k] > as[bi]) bi = k;
                    r = (uint32_t)ch(*ps[bi], 0);
                    g = (uint32_t)ch(*ps[bi], 8);
                    b = (uint32_t)ch(*ps[bi], 16);
                    a = (uint32_t)as[bi];
                } else {
                    a = (uint32_t)(sa / 4);
                    if (sa > 0) {  // alpha 加权（半透明边缘不预乘发黑）
                        r = (uint32_t)((ch(*p00, 0) * a00 + ch(*p01, 0) * a01 + ch(*p10, 0) * a10 +
                                        ch(*p11, 0) * a11) /
                                       sa);
                        g = (uint32_t)((ch(*p00, 8) * a00 + ch(*p01, 8) * a01 + ch(*p10, 8) * a10 +
                                        ch(*p11, 8) * a11) /
                                       sa);
                        b = (uint32_t)((ch(*p00, 16) * a00 + ch(*p01, 16) * a01 + ch(*p10, 16) * a10 +
                                        ch(*p11, 16) * a11) /
                                       sa);
                    } else {
                        r = (uint32_t)((ch(*p00, 0) + ch(*p01, 0) + ch(*p10, 0) + ch(*p11, 0)) / 4);
                        g = (uint32_t)((ch(*p00, 8) + ch(*p01, 8) + ch(*p10, 8) + ch(*p11, 8)) / 4);
                        b = (uint32_t)((ch(*p00, 16) + ch(*p01, 16) + ch(*p10, 16) + ch(*p11, 16)) / 4);
                    }
                }
                tex.rgba[base + (size_t)y * nw + x] = r | (g << 8) | (b << 16) | (a << 24);
            }
        srcBase = base;  // 下一级源 = 本级
        w = nw;
        h = nh;
    }
    tex.mipCount = (int)tex.mipOffsets.size();
}

static bool loadTextureFromUfbx(const ufbx_texture* tex, const std::string& fbxDir, FbxTexture& out,
                                const std::vector<std::string>* texSearchDirs = nullptr) {
    if (!tex) return false;
    // 解码来源短文件名（路径末段, 兼容 / 和 \）
    auto shortName = [](const std::string& p) -> std::string {
        size_t s = p.find_last_of("/\\");
        return s == std::string::npos ? p : p.substr(s + 1);
    };
    if (tex->content.size > 0 && tex->content.data) {
        if (decodeTexturePixels((const unsigned char*)tex->content.data, (int)tex->content.size,
                                out)) {
            buildMips(out);
            out.name = shortName(
                std::string(tex->filename.data ? tex->filename.data : "", tex->filename.length));
            return true;
        }
    }
    auto tryFile = [&](const std::string& p) {
        if (p.empty()) return false;
        std::vector<unsigned char> bytes;
        FILE* f = nullptr;
        if (fopen_s(&f, p.c_str(), "rb") == 0 && f) {
            char buf[65536];
            size_t n;
            while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
                bytes.insert(bytes.end(), buf, buf + n);
            fclose(f);
        } else {
            std::vector<uint8_t> packed;
            if (!fpk::vfsRead(p, packed) || packed.empty()) return false;
            bytes.assign(packed.begin(), packed.end());
        }
        if (bytes.empty()) return false;
        if (!decodeTexturePixels(bytes.data(), (int)bytes.size(), out)) return false;
        buildMips(out);
        out.name = shortName(p);
        return true;
    };
    std::string fn(tex->filename.data ? tex->filename.data : "", tex->filename.length);
    std::string rel(tex->relative_filename.data ? tex->relative_filename.data : "",
                    tex->relative_filename.length);
    std::string abs(tex->absolute_filename.data ? tex->absolute_filename.data : "",
                    tex->absolute_filename.length);
    // 目录枚举按文件名主干匹配 — 贴图容器格式任意(bmp/png/tga/jpg/...),
    // fbx 内记录的扩展名不可靠; stem 相同即命中(枚举目录内全部文件,
    // 与实际存在的格式解耦)。
    auto stemOf = [](const std::string& p) -> std::string {
        size_t s = p.find_last_of("/\\");
        size_t d = p.find_last_of('.');
        if (d == std::string::npos || (s != std::string::npos && d < s)) return p;
        return p.substr((s == std::string::npos ? 0 : s + 1),
                        (d == std::string::npos ? p.size() : d) -
                            (s == std::string::npos ? 0 : s + 1));
    };
#ifdef _WIN32
    // 目录在磁盘不存在(res目录打包成res.fpk)时回退枚举fpk包内条目
    // — tryFile 自带 vfsRead, stem 匹配语义与磁盘分支一致; 磁盘目录存在但
    // 未命中同 stem 文件时同样补试包内(磁盘优先, 包为补充源)。
    auto tryStemInPack = [&](const std::string& dir,
                             const std::string& stem) -> bool {
        std::vector<fpk::DirEnt> ents;
        fpk::listDir(dir, ents);
        for (const auto& e : ents) {
            if (e.isDir) continue;
            const std::string& nm = e.name;
            size_t dot = nm.find_last_of('.');
            std::string stemN = dot != std::string::npos ? nm.substr(0, dot) : nm;
            if (stemN != stem) continue;
            if (tryFile(dir + "/" + nm)) return true;
        }
        return false;
    };
    auto tryStemInDir = [&](const std::string& dir, const std::string& stem) -> bool {
        if (dir.empty() || stem.empty()) return false;
        WIN32_FIND_DATAA fd;
        HANDLE h = FindFirstFileA((dir + "\\*").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) return tryStemInPack(dir, stem);
        bool hit = false;
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            const char* nm = fd.cFileName;
            const char* dot = std::strrchr(nm, '.');
            std::string stemN = dot ? std::string(nm, dot - nm) : std::string(nm);
            if (stemN != stem) continue;
            if (tryFile(dir + "/" + nm)) {
                hit = true;
                break;
            }
        } while (FindNextFileA(h, &fd));
        FindClose(h);
        return hit ? true : tryStemInPack(dir, stem);
    };
#else
    auto tryStemInDir = [&](const std::string&, const std::string&) { return false; };
#endif
    if (tryFile(fn)) return true;
    if (tryStemInDir(fbxDir, stemOf(fn))) return true;
    if (tryFile(fbxDir + "/" + rel)) return true;
    // 模型目录的兄弟目录(fbxDir/../) — 贴图常与模型目录平级
    // (标准布局: 模型 res/models/, 贴图 res/textures/)
    {
        std::string slash = fbxDir.find_last_of("/\\") == std::string::npos
                                ? std::string()
                                : fbxDir.substr(0, fbxDir.find_last_of("/\\"));
        if (tryFile(fbxDir + "/../" + rel)) return true;
        if (!slash.empty() && tryStemInDir(slash + "/textures", stemOf(rel))) return true;
    }
    if (tryFile(abs)) return true;
    // 额外搜索目录逐个尝试 (dir/filename 与 dir/rel尾段主干)
    if (texSearchDirs) {
        std::string relTail = shortName(rel);
        std::string relStem = stemOf(relTail);
        std::string fnStem = stemOf(fn);
        for (const auto& d : *texSearchDirs) {
            if (tryFile(d + "/" + fn)) return true;
            if (!relTail.empty() && tryFile(d + "/" + relTail)) return true;
            if (!fnStem.empty() && tryStemInDir(d, fnStem)) return true;
            if (!relStem.empty() && relStem != fnStem && tryStemInDir(d, relStem)) return true;
        }
    }
    fprintf(stderr, "[tex] LOAD-FAIL fn=%s rel=%s\n", fn.c_str(), rel.c_str());
    return false;
}

// ----------------------------------------------------------------------------
// 材质转换（PBR 优先, FBX Phong 回退）
// ----------------------------------------------------------------------------
static void convertMaterial(const ufbx_material* mat, FbxMaterial& out, int texIdx) {
    out.texture = texIdx;
    fbxm::Vec4 base{0.8f, 0.8f, 0.8f, 1.0f};
    float roughness = 0.75f, opacity = 1.0f;
    if (mat) {
        out.doubleSided = mat->features.double_sided.enabled;  // 双面材质→禁背面剔除
        if (mat->pbr.base_color.has_value) {
            const ufbx_vec4& c = mat->pbr.base_color.value_vec4;
            base = {(float)c.x, (float)c.y, (float)c.z, (float)c.w};
            if (base.w <= 0.001f) base.w = 1.0f;
        } else if (mat->fbx.diffuse_color.has_value) {
            const ufbx_vec3& c = mat->fbx.diffuse_color.value_vec3;
            float df = mat->fbx.diffuse_factor.has_value
                           ? fbxm::clampf((float)mat->fbx.diffuse_factor.value_real, 0.0f, 1.0f)
                           : 1.0f;
            base = {df * (float)c.x, df * (float)c.y, df * (float)c.z, 1.0f};
        }
        if (mat->pbr.roughness.has_value) {
            roughness = (float)mat->pbr.roughness.value_real;
        } else if (mat->fbx.specular_exponent.has_value) {
            float sh = (float)mat->fbx.specular_exponent.value_real;
            if (sh > 1.0f) roughness = std::max(0.05f, 1.0f - std::log10(sh) / 4.0f);
        }
        if (mat->pbr.opacity.has_value) {
            opacity = fbxm::clampf((float)mat->pbr.opacity.value_real, 0.0f, 1.0f);
        } else if (mat->fbx.transparency_factor.has_value) {
            float f = (float)mat->fbx.transparency_factor.value_real;
            // FBX 导出器 TransparencyFactor 约定分裂: 多数导出器写 1.0 表示
            // "完全不透明"(含义反转), 真实半透明材质写 0~1 中间值 →
            // factor>=0.999 视为不透明, 其余取 1-f。
            opacity = (f >= 0.999f) ? 1.0f : fbxm::clampf(1.0f - f, 0.0f, 1.0f);
        }
    }
    // 诊断开关: FCC_OPAQUE=1 → 强制全材质不透明
    static const int s_forceOpaque = [] {
        const char* e = fcc::envGet("FCC_OPAQUE");
        return e && e[0] == '1';
    }();
    if (s_forceOpaque) opacity = 1.0f;
    out.baseColor[0] = fbxm::clampf(base.x, 0.0f, 4.0f);
    out.baseColor[1] = fbxm::clampf(base.y, 0.0f, 4.0f);
    out.baseColor[2] = fbxm::clampf(base.z, 0.0f, 4.0f);
    out.baseColor[3] = fbxm::clampf(base.w * opacity, 0.0f, 1.0f);
    out.roughness = fbxm::clampf(roughness, 0.03f, 1.0f);
}

// ----------------------------------------------------------------------------
// 动画烘焙: 每剪辑逐帧逐节点评估 local TRS（ufbx_evaluate_transform）
// ----------------------------------------------------------------------------
static bool bakeAnimationsImpl(const ufbx_scene* scene, const std::vector<const ufbx_node*>& uNodes,
                               FbxSceneData& out, const std::atomic<bool>* abortFlag) {
    const size_t N = uNodes.size();
    if (N == 0) return true;
    for (size_t si = 0; si < scene->anim_stacks.count; ++si) {
        const ufbx_anim_stack* stack = scene->anim_stacks.data[si];
        const ufbx_anim* anim = stack->anim;
        if (!anim) continue;
        double dur = stack->time_end - stack->time_begin;
        if (dur < 1.0 / 240.0) continue;
        FbxAnimClip clip;
        if (stack->name.data) clip.name.assign(stack->name.data, stack->name.length);
        clip.duration = dur;
        clip.fps = 30.0f;
        if (dur * clip.fps + 1 > 8192.0)  // 帧数上限（内存保护, 长动画降帧率）
            clip.fps = std::max(2.0f, (float)(8191.0 / dur));
        clip.frameCount = (int)std::floor(dur * clip.fps) + 1;
        size_t total = (size_t)clip.frameCount * N;
        clip.tX.resize(total);
        clip.tY.resize(total);
        clip.tZ.resize(total);
        clip.qX.resize(total);
        clip.qY.resize(total);
        clip.qZ.resize(total);
        clip.qW.resize(total);
        clip.sX.resize(total);
        clip.sY.resize(total);
        clip.sZ.resize(total);
        for (int f = 0; f < clip.frameCount; ++f) {
            double t = stack->time_begin + (double)f / clip.fps;
            for (size_t n = 0; n < N; ++n) {
                ufbx_transform tr = ufbx_evaluate_transform(anim, uNodes[n], t);
                size_t o = (size_t)f * N + n;
                clip.tX[o] = (float)tr.translation.x;
                clip.tY[o] = (float)tr.translation.y;
                clip.tZ[o] = (float)tr.translation.z;
                clip.qX[o] = (float)tr.rotation.x;
                clip.qY[o] = (float)tr.rotation.y;
                clip.qZ[o] = (float)tr.rotation.z;
                clip.qW[o] = (float)tr.rotation.w;
                clip.sX[o] = (float)tr.scale.x;
                clip.sY[o] = (float)tr.scale.y;
                clip.sZ[o] = (float)tr.scale.z;
            }
            if ((f & 15) == 0 && abortFlag && abortFlag->load()) return false;
        }
        out.animations.push_back(std::move(clip));
    }
    return true;
}

// ----------------------------------------------------------------------------
// 加载主流程
// ----------------------------------------------------------------------------
bool loadFbxScene(const std::string& pathUtf8, FbxSceneData& out,
                  const std::atomic<bool>* abortFlag, const std::vector<std::string>* texSearchDirs,
                  int uvSet) {
    out = FbxSceneData{};
    out.sourcePath = pathUtf8;
    // glb/glTF → fastgltf 加载器(产出同结构, 下游管线零改动)
    if (isGltfPath(pathUtf8)) return loadGltfScene(pathUtf8, out, abortFlag, texSearchDirs, uvSet);
    std::string fbxDir = pathUtf8;
    {
        size_t slash = fbxDir.find_last_of("/\\");
        fbxDir = slash == std::string::npos ? "." : fbxDir.substr(0, slash);
    }

    // 内置默认贴图搜索目录 — fbx 内引用常是原作者工程路径, 实际贴图随程序
    // 分发: ① exe目录res\textures ② fbx目录textures ③ fbx父目录textures。
    // 覆盖"模型 res/models/ + 贴图 res/textures/"标准布局。
    // 调用方 texSearchDirs 显式目录优先于默认列表。
    std::vector<std::string> defaultTexDirs;
    {
        defaultTexDirs.push_back(fbxDir + "/textures");
        defaultTexDirs.push_back(fbxDir + "/../textures");
#ifdef _WIN32
        char exePath[MAX_PATH] = {0};
        if (GetModuleFileNameA(nullptr, exePath, MAX_PATH) > 0) {
            std::string ep(exePath);
            size_t s = ep.find_last_of("/\\");
            if (s != std::string::npos)
                defaultTexDirs.push_back(ep.substr(0, s + 1) + "res\\textures");
        }
#endif
    }
    std::vector<std::string> allTexDirs = defaultTexDirs;
    if (texSearchDirs)
        allTexDirs.insert(allTexDirs.end(), texSearchDirs->begin(), texSearchDirs->end());

    ufbx_load_opts opts = {};
    opts.generate_missing_normals = true;
    opts.clean_skin_weights = true;
    opts.ignore_missing_external_files = true;
    opts.normalize_normals = true;
    opts.target_axes = ufbx_axes_right_handed_y_up;  // 统一右手 Y-up（Max Z-up 自动换算）
    ufbx_error err;
    ufbx_scene* scene = ufbx_load_file(pathUtf8.c_str(), &opts, &err);
    if (!scene) {
        std::vector<uint8_t> packed;
        if (fpk::vfsRead(pathUtf8, packed) && !packed.empty()) {
            opts.filename.data = pathUtf8.c_str();
            opts.filename.length = pathUtf8.size();
            scene = ufbx_load_memory(packed.data(), packed.size(), &opts, &err);
        }
    }
    if (!scene) {
        char buf[256];
        ufbx_format_error(buf, sizeof(buf), &err);
        out.loadError = buf;
        return false;
    }

    // ---- 纹理表（场景级去重）----
    std::unordered_map<const ufbx_texture*, int> texMap;
    auto internTexture = [&](const ufbx_texture* t) -> int {
        if (!t) return -1;
        auto it = texMap.find(t);
        if (it != texMap.end()) return it->second;
        FbxTexture ft;
        if (!loadTextureFromUfbx(t, fbxDir, ft, &allTexDirs)) {
            texMap[t] = -1;
            return -1;
        }
        int idx = (int)out.textures.size();
        out.textures.push_back(std::move(ft));
        texMap[t] = idx;
        return idx;
    };

    // ---- 节点表: mesh 实例节点 ∪ skin 骨骼节点 ∪ 祖先链（拓扑序）----
    std::unordered_map<const ufbx_node*, int> nodeMap;
    std::vector<const ufbx_node*> uNodes;
    {
        std::vector<const ufbx_node*> want;
        auto addChain = [&](const ufbx_node* n) {
            while (n) {
                want.push_back(n);
                n = n->parent;
            }
        };
        for (size_t i = 0; i < scene->meshes.count; ++i) {
            const ufbx_mesh* m = scene->meshes.data[i];
            for (size_t k = 0; k < m->instances.count; ++k)
                addChain(m->instances.data[k]);
            for (size_t d = 0; d < m->skin_deformers.count; ++d) {
                const ufbx_skin_deformer* sd = m->skin_deformers.data[d];
                for (size_t c = 0; c < sd->clusters.count; ++c)
                    if (sd->clusters.data[c]->bone_node) addChain(sd->clusters.data[c]->bone_node);
            }
        }
        std::sort(want.begin(), want.end());
        want.erase(std::unique(want.begin(), want.end()), want.end());
        // 深度序 = 拓扑序（parent 恒在子前）
        std::vector<std::pair<int, const ufbx_node*>> depthSorted;
        for (const ufbx_node* n : want) {
            int depth = 0;
            for (const ufbx_node* p = n->parent; p; p = p->parent) {
                if (std::find(want.begin(), want.end(), p) == want.end()) break;
                ++depth;
            }
            depthSorted.emplace_back(depth, n);
        }
        std::stable_sort(depthSorted.begin(), depthSorted.end(),
                         [](auto& a, auto& b) { return a.first < b.first; });
        for (auto& kv : depthSorted) {
            const ufbx_node* n = kv.second;
            FbxNode fn;
            if (n->name.data) fn.name.assign(n->name.data, n->name.length);
            fn.bindPos = toV3(n->local_transform.translation);
            fn.bindRot = toQuat(n->local_transform.rotation);
            fn.bindScale = toV3(n->local_transform.scale);
            fn.bindNodeWorld = toMat4(n->node_to_world);
            nodeMap[n] = (int)out.nodes.size();
            uNodes.push_back(n);
            out.nodes.push_back(std::move(fn));
        }
        for (size_t i = 0; i < uNodes.size(); ++i) {
            const ufbx_node* p = uNodes[i]->parent;
            if (p) {
                auto it = nodeMap.find(p);
                out.nodes[i].parent = (it != nodeMap.end()) ? it->second : -1;
            }
        }
        // bone 标记 + geometryToBone；mesh 节点标记
        for (size_t mi = 0; mi < scene->meshes.count; ++mi) {
            const ufbx_mesh* m = scene->meshes.data[mi];
            for (size_t d = 0; d < m->skin_deformers.count; ++d) {
                const ufbx_skin_deformer* sd = m->skin_deformers.data[d];
                for (size_t c = 0; c < sd->clusters.count; ++c) {
                    const ufbx_skin_cluster* cl = sd->clusters.data[c];
                    if (!cl->bone_node) continue;
                    auto it = nodeMap.find(cl->bone_node);
                    if (it == nodeMap.end()) continue;
                    FbxNode& bn = out.nodes[it->second];
                    if (!bn.isBone) {
                        bn.isBone = true;
                        bn.geometryToBone = toMat4(cl->geometry_to_bone);
                    }
                }
            }
            for (size_t k = 0; k < m->instances.count; ++k) {
                auto it = nodeMap.find(m->instances.data[k]);
                if (it != nodeMap.end()) out.nodes[it->second].isMeshNode = true;
            }
        }
    }

    // ---- 网格转换 ----
    size_t totalTris = 0;
    fbxm::Bounds bounds;
    const bool hasAnyAnim = scene->anim_stacks.count > 0;
    // bind 蒙皮矩阵表（bindNodeWorld × geometryToBone）— 供蒙皮网格计算
    // bind 世界包围盒; 蒙皮网格顶点必须按蒙皮矩阵加权混合后求包围,
    // 不能直接用 mesh-local 顶点 × geometry_to_world（空间错误）。
    std::vector<fbxm::Mat4> bindVertXf;
    if (hasAnyAnim) {
        std::vector<fbxm::Mat4> bindWorlds(out.nodes.size());
        for (size_t ni = 0; ni < out.nodes.size(); ++ni)
            bindWorlds[ni] = out.nodes[ni].bindNodeWorld;
        computeSkinMatrices(out, bindWorlds, bindVertXf);
    }
    for (size_t mi = 0; mi < scene->meshes.count; ++mi) {
        const ufbx_mesh* m = scene->meshes.data[mi];
        if (m->instances.count == 0 || m->num_indices < 3) continue;
        const ufbx_node* mnode = m->instances.data[0];
        int nodeIdx = -1;
        {
            auto it = nodeMap.find(mnode);
            if (it == nodeMap.end()) continue;
            nodeIdx = it->second;
        }
        const fbxm::Mat4 xfToWorld = toMat4(mnode->geometry_to_world);  // bind: mesh local→world
        // 蒙皮权重（合并全部 deformer, per 逻辑顶点 top4 归一）
        const bool hasSkin = m->skin_deformers.count > 0;
        const bool needWeights = hasSkin && hasAnyAnim;
        std::vector<uint16_t> vwIdx;
        std::vector<float> vwW;
        if (needWeights) {
            vwIdx.assign(m->num_vertices * 4, 0);
            vwW.assign(m->num_vertices * 4, 0.0f);
            std::vector<std::pair<int, float>> acc;
            for (size_t d = 0; d < m->skin_deformers.count; ++d) {
                const ufbx_skin_deformer* sd = m->skin_deformers.data[d];
                size_t nv = std::min(sd->vertices.count, m->num_vertices);
                for (size_t vi = 0; vi < nv; ++vi) {
                    const ufbx_skin_vertex& sv = sd->vertices.data[vi];
                    if (!sv.num_weights) continue;
                    acc.clear();
                    for (size_t w = 0; w < sv.num_weights; ++w) {
                        uint32_t wi = (uint32_t)(sv.weight_begin + w);
                        if (wi >= sd->weights.count) break;
                        const ufbx_skin_weight& sw = sd->weights.data[wi];
                        if (sw.cluster_index >= sd->clusters.count) continue;
                        const ufbx_skin_cluster* cl = sd->clusters.data[sw.cluster_index];
                        if (!cl->bone_node) continue;
                        auto it = nodeMap.find(cl->bone_node);
                        if (it == nodeMap.end()) continue;
                        acc.emplace_back(it->second, (float)sw.weight);
                    }
                    if (acc.empty()) continue;
                    std::sort(acc.begin(), acc.end(),
                              [](auto& a, auto& b) { return a.second > b.second; });
                    int n = (int)std::min<size_t>(4, acc.size());
                    float sum = 0;
                    for (int k = 0; k < n; ++k)
                        sum += acc[k].second;
                    if (sum <= 1e-8f) continue;
                    for (int k = 0; k < n; ++k) {
                        vwIdx[(size_t)vi * 4 + k] = (uint16_t)acc[k].first;
                        vwW[(size_t)vi * 4 + k] = acc[k].second / sum;
                    }
                }
            }
        }
        // 材质槽（face_material 索引）→ 每槽一个 FbxMesh（惰性）
        int numSlots = (int)std::max(m->materials.count, mnode->materials.count);
        if (numSlots <= 0) numSlots = 1;
        std::vector<int> slotMeshIdx(numSlots, -1);
        // UV 集选择 — 通用能力(同 3DMax UV channel), 按调用方声明
        // 的索引选择(loadFbxScene 的 uvSet 参数; -1=默认第0套)。无任何内容启发式:
        // 素材哪套 UV 正确属于素材语义, 由 lua 脚本按素材声明。
        std::vector<const ufbx_vertex_vec2*> slotUv(numSlots, nullptr);
        auto chooseUvSet = [&](int slot) -> const ufbx_vertex_vec2* {
            if (slot < 0 || slot >= numSlots) slot = 0;
            if (slotUv[slot]) return slotUv[slot];
            const ufbx_vertex_vec2* def = &m->vertex_uv;
            if (m->uv_sets.count <= 1) return def;
            int want = uvSet;
            if (want >= 0 && want < (int)m->uv_sets.count && m->uv_sets.data[want].vertex_uv.exists)
                return &m->uv_sets.data[want].vertex_uv;
            return def;
        };
        auto ensureMesh = [&](int slot) -> int {
            if (slot < 0 || slot >= numSlots) slot = 0;
            int& idx = slotMeshIdx[slot];
            if (idx >= 0) return idx;
            FbxMesh fm;
            fm.node = nodeIdx;
            const ufbx_material* umat = nullptr;
            if (slot < (int)m->materials.count && m->materials.data[slot])
                umat = m->materials.data[slot];
            else if (slot < (int)mnode->materials.count && mnode->materials.data[slot])
                umat = mnode->materials.data[slot];
            const ufbx_texture* utex = nullptr;
            if (umat) {
                utex =
                    (umat->pbr.base_color.texture_enabled && umat->pbr.base_color.texture)
                        ? umat->pbr.base_color.texture
                    : (umat->fbx.diffuse_color.texture_enabled && umat->fbx.diffuse_color.texture)
                        ? umat->fbx.diffuse_color.texture
                        : nullptr;
            }
            FbxMaterial fmat;
            convertMaterial(umat, fmat, internTexture(utex));
            fm.material = (int)out.materials.size();
            // 运行期矩阵补全段 — 仅动画场景需要（静态场景顶点已烘焙世界
            // 空间, geometryToWorld 恒 identity 保证 skinMesh 不重复变换）
            if (hasAnyAnim) fm.geometryToWorld = xfToWorld;
            // 材质贴图 UV 变换（ufbx uv_to_texture, 官方 ufbx_transform_position
            // 展开 2x3 仿射 — 不依赖 ufbx_matrix 内存布局细节）
            if (utex && utex->has_uv_transform) {
                const ufbx_matrix& mt2 = utex->uv_to_texture;
                ufbx_vec3 o = ufbx_transform_position(&mt2, {0, 0, 0});
                ufbx_vec3 pu = ufbx_transform_position(&mt2, {1, 0, 0});
                ufbx_vec3 pv = ufbx_transform_position(&mt2, {0, 1, 0});
                fm.hasUvXf = true;
                fm.uvXf[0] = (float)(pu.x - o.x);
                fm.uvXf[1] = (float)(pv.x - o.x);
                fm.uvXf[2] = (float)o.x;
                fm.uvXf[3] = (float)(pu.y - o.y);
                fm.uvXf[4] = (float)(pv.y - o.y);
                fm.uvXf[5] = (float)o.y;
            }
            out.materials.push_back(std::move(fmat));
            idx = (int)out.meshes.size();
            out.meshes.push_back(std::move(fm));
            return idx;
        };
        // fan 三角化 + per-index 属性展开
        auto pushVertex = [&](FbxMesh& fm, uint32_t index, const ufbx_vertex_vec2* uvAttrib) {
            uint32_t vi = m->vertex_indices.data[index];
            fbxm::Vec3 p = toV3(m->vertices.data[vi]);
            fbxm::Vec3 n{0, 0, 1};
            if (m->vertex_normal.exists)
                n = toV3(m->vertex_normal.values.data[m->vertex_normal.indices.data[index]]);
            fbxm::Vec2 t{0, 0};
            if (uvAttrib && uvAttrib->exists) {
                const ufbx_vec2& uv = uvAttrib->values.data[uvAttrib->indices.data[index]];
                t = {(float)uv.x, (float)uv.y};
                if (fm.hasUvXf) {  // 材质贴图 UV 变换（FBX UV 空间 2x3 仿射）
                    const float* xf = fm.uvXf;
                    t = {xf[0] * t.x + xf[1] * t.y + xf[2], xf[3] * t.x + xf[4] * t.y + xf[5]};
                }
            }
            uint32_t col = 0xFFFFFFFF;
            if (m->vertex_color.exists) {
                const ufbx_vec4& c =
                    m->vertex_color.values.data[m->vertex_color.indices.data[index]];
                auto c8 = [](double x) {
                    return (uint32_t)fbxm::clampf((float)x * 255.0f + 0.5f, 0.0f, 255.0f);
                };
                col = c8(c.x) | (c8(c.y) << 8) | (c8(c.z) << 16) | (c8(c.w) << 24);
            }
            if (!hasAnyAnim) {  // 静态场景: 直接烘焙世界空间
                p = fbxm::mat4TransformPoint(xfToWorld, p);
                n = fbxm::normalize(fbxm::mat4TransformDir(xfToWorld, n));
            }
            fm.px.push_back(p.x);
            fm.py.push_back(p.y);
            fm.pz.push_back(p.z);
            fm.nx.push_back(n.x);
            fm.ny.push_back(n.y);
            fm.nz.push_back(n.z);
            fm.u.push_back(t.x);
            fm.v.push_back(t.y);
            fm.color.push_back(col);
            if (needWeights) {
                for (int k = 0; k < 4; ++k) {
                    fm.boneIdx.push_back(vwIdx.empty() ? 0 : vwIdx[(size_t)vi * 4 + k]);
                    fm.boneW.push_back(vwW.empty() ? 0.0f : vwW[(size_t)vi * 4 + k]);
                }
            }
        };
        // 前置扫描: 每个 slot 预建 mesh(材质/贴图就位) + 选定该 slot 的 UV set
        {
            std::vector<int> slotsUsed;
            auto slotOfFace = [&](size_t f) -> int {
                if (m->face_material.data && f < m->face_material.count) {
                    uint32_t fs = m->face_material.data[f];
                    return fs < (uint32_t)numSlots ? (int)fs : 0;
                }
                return 0;
            };
            for (size_t f = 0; f < m->faces.count; ++f) {
                if (m->faces.data[f].num_indices < 3) continue;
                int sl = slotOfFace(f);
                if (std::find(slotsUsed.begin(), slotsUsed.end(), sl) == slotsUsed.end())
                    slotsUsed.push_back(sl);
            }
            for (int sl : slotsUsed) {
                ensureMesh(sl);
                slotUv[sl < 0 || sl >= numSlots ? 0 : sl] = chooseUvSet(sl);
            }
        }
        for (size_t f = 0; f < m->faces.count; ++f) {
            const ufbx_face& face = m->faces.data[f];
            if (face.num_indices < 3) continue;
            int slot = 0;
            if (m->face_material.data && f < m->face_material.count) {
                uint32_t fs = m->face_material.data[f];
                slot = fs < (uint32_t)numSlots ? (int)fs : 0;
            }
            const ufbx_vertex_vec2* uvAttr = slotUv[slot < 0 || slot >= numSlots ? 0 : slot];
            for (size_t k = 2; k < face.num_indices; ++k) {
                uint32_t i0 = face.index_begin;
                uint32_t i1 = (uint32_t)(face.index_begin + k - 1);
                uint32_t i2 = (uint32_t)(face.index_begin + k);
                if (i0 >= m->num_indices || i1 >= m->num_indices || i2 >= m->num_indices) continue;
                FbxMesh& fm = out.meshes[ensureMesh(slot)];
                pushVertex(fm, i0, uvAttr);
                pushVertex(fm, i1, uvAttr);
                pushVertex(fm, i2, uvAttr);
                ++totalTris;
            }
        }
        // bind 世界包围（蒙皮网格必须用 bind 蒙皮矩阵加权混合;
        // 节点驱动/静态网格沿用 raw×geometry_to_world — 该空间对其正确）
        {
            fbxm::Bounds mb;
            if (needWeights && !bindVertXf.empty()) {
                // 真蒙皮: p_world(bind) = Σ_k w_k · (bindNodeWorld_k × geometryToBone_k) · v
                for (size_t vi = 0; vi < m->num_vertices; ++vi) {
                    fbxm::Vec3 p = toV3(m->vertices.data[vi]);
                    fbxm::Vec3 bp{0, 0, 0};
                    for (int k = 0; k < 4; ++k) {
                        float w = vwW.empty() ? 0.0f : vwW[(size_t)vi * 4 + k];
                        if (w <= 0.0f) continue;
                        uint16_t bi = vwIdx.empty() ? 0 : vwIdx[(size_t)vi * 4 + k];
                        if (bi >= bindVertXf.size()) continue;
                        bp += mat4TransformPoint(bindVertXf[bi], p) * w;
                    }
                    mb.add(bp);
                }
            } else {
                const bool skinnedLocal = hasSkin && m->skinned_position.exists;
                for (size_t vi = 0; vi < m->num_vertices; ++vi) {
                    fbxm::Vec3 p;
                    if (skinnedLocal) {
                        const ufbx_vec3& sp = m->skinned_position.values.data[vi];
                        p = fbxm::mat4TransformPoint(xfToWorld,
                                                     {(float)sp.x, (float)sp.y, (float)sp.z});
                    } else {
                        p = fbxm::mat4TransformPoint(xfToWorld, toV3(m->vertices.data[vi]));
                    }
                    mb.add(p);
                }
            }
            fbxm::Vec3 c = mb.valid() ? mb.center() : fbxm::Vec3{0, 0, 0};
            float r = mb.valid() ? mb.radius() : 1.0f;
            for (int idx : slotMeshIdx) {
                if (idx < 0) continue;
                FbxMesh& fm = out.meshes[idx];
                fm.skinned = needWeights || hasAnyAnim;  // 权重蒙皮 or 矩阵蒙皮
                fm.bindWorldCenter = c;
                fm.bindWorldRadius = r;
            }
            if (mb.valid()) {
                bounds.add(mb.mn);
                bounds.add(mb.mx);
            }
        }
    }

    // 通用语义 = 忠实按贴图数据渲染。解码自带 alpha 通道的
    // 贴图(PNG/TGA/32bpp等)在此扫描 hasAlpha → 半透明批次正确排序; 无 alpha
    // 贴图原样不透明。色度键等"无alpha但语义透明"素材的适配不在 load 默认
    // 路径 — 由 applyTextureKeys 按素材声明显式执行(lua/查看器)。
    for (auto& tex : out.textures)
        rescanAlphaSemantics(tex);

    out.totalTriangles = totalTris;
    if (out.meshes.empty()) {
        out.loadError = "FBX 内无可用网格";
        ufbx_free_scene(scene);
        return false;
    }
    out.boundsCenter = bounds.valid() ? bounds.center() : fbxm::Vec3{0, 0, 0};
    out.boundsRadius = std::max(0.001f, bounds.radius());
    if (bounds.valid()) {  // AABB 供播放器宽高双拟合取景
        out.boundsMin = bounds.mn;
        out.boundsMax = bounds.mx;
    }

    // ---- 动画烘焙（失败→静态降级; 用户中止→整体失败）----
    bool animOk = bakeAnimationsImpl(scene, uNodes, out, abortFlag);
    ufbx_free_scene(scene);
    if (!animOk) {
        out.animations.clear();
        if (abortFlag && abortFlag->load()) {
            out.loadError = "加载中止";
            return false;
        }
    }
    for (FbxMesh& fm : out.meshes) {
        fm.vertexCount = fm.px.size();
        out.totalVertices += fm.vertexCount;
        if (out.animations.empty()) fm.skinned = false;  // 无动画: 世界烘焙路径
    }
    return true;
}

// ----------------------------------------------------------------------------
// 运行期: 姿态评估（插值 + 层次组合）
// ----------------------------------------------------------------------------
void evaluatePose(const FbxSceneData& s, int clipIdx, double time,
                  std::vector<fbxm::Mat4>& worlds) {
    const size_t N = s.nodes.size();
    worlds.resize(N);
    const FbxAnimClip* clip = nullptr;
    if (clipIdx >= 0 && clipIdx < (int)s.animations.size()) clip = &s.animations[clipIdx];
    const size_t fc = clip ? (size_t)clip->frameCount : 0;
    const float fps = clip ? clip->fps : 30.0f;
    float ft = clip ? fbxm::clampf((float)(time * fps), 0.0f, (float)(fc > 0 ? fc - 1 : 0)) : 0.0f;
    int i0 = (int)ft;
    int i1 = std::min(i0 + 1, (int)(fc > 0 ? fc - 1 : 0));
    float a = fc > 1 ? ft - (float)i0 : 0.0f;
    for (size_t i = 0; i < N; ++i) {
        const FbxNode& n = s.nodes[i];
        fbxm::Vec3 t = n.bindPos, sc = n.bindScale;
        fbxm::Quat r = n.bindRot;
        if (clip && fc > 0) {
            size_t o0 = (size_t)i0 * N + i, o1 = (size_t)i1 * N + i;
            t = fbxm::lerp({clip->tX[o0], clip->tY[o0], clip->tZ[o0]},
                           {clip->tX[o1], clip->tY[o1], clip->tZ[o1]}, a);
            r = fbxm::slerp({clip->qX[o0], clip->qY[o0], clip->qZ[o0], clip->qW[o0]},
                            {clip->qX[o1], clip->qY[o1], clip->qZ[o1], clip->qW[o1]}, a);
            sc = fbxm::lerp({clip->sX[o0], clip->sY[o0], clip->sZ[o0]},
                            {clip->sX[o1], clip->sY[o1], clip->sZ[o1]}, a);
        }
        fbxm::Mat4 local = fbxm::mat4ComposeTRS(t, r, sc);
        worlds[i] = n.parent >= 0 ? fbxm::mat4Mul(worlds[n.parent], local) : local;
    }
}

void computeSkinMatrices(const FbxSceneData& s, const std::vector<fbxm::Mat4>& worlds,
                         std::vector<fbxm::Mat4>& outVertXf) {
    outVertXf.resize(s.nodes.size());
    for (size_t i = 0; i < s.nodes.size(); ++i) {
        const FbxNode& n = s.nodes[i];
        if (n.isBone)
            outVertXf[i] = fbxm::mat4Mul(worlds[i], n.geometryToBone);
        else if (n.isMeshNode)
            outVertXf[i] = fbxm::mat4Mul(worlds[i], fbxm::mat4Invert(n.bindNodeWorld));
        else
            outVertXf[i] = fbxm::mat4Identity();
    }
}

void skinMesh(const FbxMesh& m, const std::vector<fbxm::Mat4>& vertXf, std::vector<float>& outPx,
              std::vector<float>& outPy, std::vector<float>& outPz, std::vector<float>& outNx,
              std::vector<float>& outNy, std::vector<float>& outNz) {
    const size_t n = m.px.size();
    outPx.resize(n);
    outPy.resize(n);
    outPz.resize(n);
    outNx.resize(n);
    outNy.resize(n);
    outNz.resize(n);
    const bool weighted = m.skinned && !m.boneIdx.empty();
    if (weighted) {
        for (size_t i = 0; i < n; ++i) {
            const uint16_t* bi = &m.boneIdx[i * 4];
            const float* bw = &m.boneW[i * 4];
            float px = 0, py = 0, pz = 0, nx = 0, ny = 0, nz = 0;
            fbxm::Vec3 p{m.px[i], m.py[i], m.pz[i]};
            fbxm::Vec3 nv{m.nx[i], m.ny[i], m.nz[i]};
            for (int k = 0; k < 4; ++k) {
                if (bw[k] <= 0.0f) continue;
                const float* M = vertXf[bi[k]].m;
                float w = bw[k];
                px += w * (M[0] * p.x + M[4] * p.y + M[8] * p.z + M[12]);
                py += w * (M[1] * p.x + M[5] * p.y + M[9] * p.z + M[13]);
                pz += w * (M[2] * p.x + M[6] * p.y + M[10] * p.z + M[14]);
                nx += w * (M[0] * nv.x + M[4] * nv.y + M[8] * nv.z);
                ny += w * (M[1] * nv.x + M[5] * nv.y + M[9] * nv.z);
                nz += w * (M[2] * nv.x + M[6] * nv.y + M[10] * nv.z);
            }
            outPx[i] = px;
            outPy[i] = py;
            outPz[i] = pz;
            float len = std::sqrt(nx * nx + ny * ny + nz * nz);
            if (len > 1e-12f) {
                float inv = 1.0f / len;
                nx *= inv;
                ny *= inv;
                nz *= inv;
            }
            outNx[i] = nx;
            outNy[i] = ny;
            outNz[i] = nz;
        }
    } else {
        const fbxm::Mat4& base =
            (m.node >= 0 && m.node < (int)vertXf.size()) ? vertXf[m.node] : fbxm::mat4Identity();
        // 补全 geometry→node 段（节点驱动网格: world(t)×inv(bindNodeWorld)
        // 只到节点空间; ×geometryToWorld 才是完整 geometry→world(t);
        // 静态场景 geometryToWorld=identity）。
        const fbxm::Mat4 xf = fbxm::mat4Mul(base, m.geometryToWorld);
        const float* M = xf.m;
        for (size_t i = 0; i < n; ++i) {
            float x = m.px[i], y = m.py[i], z = m.pz[i];
            outPx[i] = M[0] * x + M[4] * y + M[8] * z + M[12];
            outPy[i] = M[1] * x + M[5] * y + M[9] * z + M[13];
            outPz[i] = M[2] * x + M[6] * y + M[10] * z + M[14];
            float nx0 = m.nx[i], ny0 = m.ny[i], nz0 = m.nz[i];
            float nx = M[0] * nx0 + M[4] * ny0 + M[8] * nz0;
            float ny = M[1] * nx0 + M[5] * ny0 + M[9] * nz0;
            float nz = M[2] * nx0 + M[6] * ny0 + M[10] * nz0;
            float len = std::sqrt(nx * nx + ny * ny + nz * nz);
            if (len > 1e-12f) {
                float inv = 1.0f / len;
                nx *= inv;
                ny *= inv;
                nz *= inv;
            }
            outNx[i] = nx;
            outNy[i] = ny;
            outNz[i] = nz;
        }
    }
}

}  // namespace fbx
