// ============================================================================
// gltf_model.cpp — glb/glTF 场景加载/转换/动画烘焙
//
// fastgltf (3rd/fastgltf, v0.9.0) 解析 → fbx::FbxSceneData（与 ufbx 路径同构）
// → 下游（查看器/GPU渲染/缩略图/RPC/粒子mesh/model浏览）零改动复用。
//
// 语义对照（相对 FBX/ufbx 路径）:
// - 坐标: glTF 右手 Y-up 与管线约定一致（ufbx target_axes 同域）, 零换算。
// - UV: glTF 原点在图顶(v=0=上); 管线 v=0 在图底(gpuscene 纹理翻转上传)
//   → 存 v=1-v; KHR_texture_transform 仿射在翻转空间合成(uvXf)。
// - 蒙皮: joint.inverseBindMatrix = mesh空间→骨骼空间(=ufbx geometry_to_bone);
//   规范定义 bind 时 skinMatrix=Σw·(jointWorld·invBind)=I → skinned 网格顶点
//   已在"蒙皮世界空间", geometryToWorld=identity, 且 mesh 节点自身变换按规范忽略。
// - 动画: 通道采样(LINEAR/STEP/CUBICSPLINE) 烘焙 30fps local TRS（同 ufbx 路径）;
//   morph weights 通道跳过(FbxAnimClip 无权重目标, 与 FBX 路径同等能力)。
// - 贴图: 内嵌 bufferView / data-URI(Array) / 外部 URI 文件（相对 gltf 目录 +
//   texSearchDirs + 默认目录 + 同主干任意扩展名回退, 同 fbx 哲学）。
//
// 未编入 fastgltf(FCC_HAS_FASTGLTF 未定义)时: stub 返回失败, fbx 查看不受影响。
// ============================================================================
#include "fbx_model.h"

#include <atomic>
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <vector>

#include "log.h"
#include "fpk.h"
#include "stb_image.h"
#include "str_convert.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#ifdef FCC_HAS_FASTGLTF
// fastgltf 头必须在任何 namespace 之外包含（内部含 std 头文件）
#include <fastgltf/core.hpp>
#include <fastgltf/tools.hpp>
#endif

namespace fbx {

// ----------------------------------------------------------------------------
// 扩展名判定（供 loadFbxScene 分发）
// ----------------------------------------------------------------------------
bool isGltfPath(const std::string& pathUtf8) {
    size_t dot = pathUtf8.find_last_of('.');
    if (dot == std::string::npos) return false;
    std::string ext = pathUtf8.substr(dot);
    for (auto& c : ext)
        c = (char)tolower((unsigned char)c);
    return ext == ".glb" || ext == ".gltf";
}

#ifndef FCC_HAS_FASTGLTF

// ---- 降级 stub: 3rd/fastgltf 或 simdjson 缺失（build.bat 自动获取, 见 CMakeLists）----
bool loadGltfScene(const std::string&, FbxSceneData& out, const std::atomic<bool>*,
                   const std::vector<std::string>*, int) {
    out.loadError = "glb/glTF 支持未编译 (缺 3rd/fastgltf 或 deps/simdjson, "
                    "运行 build.bat 自动获取)";
    return false;
}

#else  // FCC_HAS_FASTGLTF

namespace {

namespace fg = fastgltf;
using fg::math::fvec2;
using fg::math::fvec3;
using fg::math::fvec4;

// ---- 基础换算 ----
fbxm::Vec3 toV3(const fvec3& v) { return {v.x(), v.y(), v.z()}; }
fbxm::Quat toQuat(const fg::math::fquat& q) {
    // fastgltf 分解可能未归一(精度) → 归一后入表
    return fbxm::quatNormalize({q.x(), q.y(), q.z(), q.w()});
}
// fastgltf::math::fmat4x4 列主序(_data[列][行]) 与 fbxm::Mat4(m[col*4+row])
// 线性布局一致 → 直接拷 16 float
fbxm::Mat4 toMat4(const fg::math::fmat4x4& m) {
    fbxm::Mat4 r;
    std::memcpy(r.m, m.data(), 16 * sizeof(float));
    return r;
}

// ---- bufferView 数据访问（buffer 字节 + view 偏移; GLB/外部buffer 已在内存）----
fg::span<const std::byte> bufferData(const fg::Asset& a, size_t bufferIdx) {
    if (bufferIdx >= a.buffers.size()) return {};
    return std::visit(
        fg::visitor{
            [](const fg::sources::Array& s) -> fg::span<const std::byte> {
                return fg::span<const std::byte>(s.bytes.data(), s.bytes.size_bytes());
            },
            [](const fg::sources::Vector& s) -> fg::span<const std::byte> {
                return fg::span<const std::byte>(s.bytes.data(), s.bytes.size());
            },
            [](const fg::sources::ByteView& s) -> fg::span<const std::byte> { return s.bytes; },
            [](const auto&) -> fg::span<const std::byte> { return {}; },
        },
        a.buffers[bufferIdx].data);
}
fg::span<const std::byte> viewData(const fg::Asset& a, const fg::BufferView& v) {
    auto base = bufferData(a, v.bufferIndex);
    if (v.byteOffset > base.size()) return {};
    return base.subspan(v.byteOffset, v.byteLength);
}

// ---- 外部贴图文件搜索（镜像 fbx_model.cpp 的 loadTextureFromUfbx 哲学:
// 原样相对路径 → 搜索目录(相对路径/短名/同主干任意扩展名)）----
bool tryLoadFileBytes(const std::string& p, std::vector<unsigned char>& bytes) {
    if (p.empty()) return false;
    FILE* f = nullptr;
    if (fopen_s(&f, p.c_str(), "rb") == 0 && f) {
        char buf[65536];
        size_t n;
        while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
            bytes.insert(bytes.end(), buf, buf + n);
        fclose(f);
        return !bytes.empty();
    }
    std::vector<uint8_t> packed;
    if (!fpk::vfsRead(p, packed) || packed.empty()) return false;
    bytes.insert(bytes.end(), packed.begin(), packed.end());
    return true;
}
#ifdef _WIN32
bool tryStemInDir(const std::string& dir, const std::string& stem,
                  std::vector<unsigned char>& bytes) {
    if (dir.empty() || stem.empty()) return false;
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA((dir + "\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool hit = false;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        const char* nm = fd.cFileName;
        const char* dot = std::strrchr(nm, '.');
        std::string stemN = dot ? std::string(nm, dot - nm) : std::string(nm);
        if (stemN != stem) continue;
        if (tryLoadFileBytes(dir + "/" + nm, bytes)) {
            hit = true;
            break;
        }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    return hit;
}
#else
bool tryStemInDir(const std::string&, const std::string&, std::vector<unsigned char>&) {
    return false;
}
#endif

std::string pathFilename(const std::string& p) {
    size_t s = p.find_last_of("/\\");
    return s == std::string::npos ? p : p.substr(s + 1);
}
std::string pathStem(const std::string& p) {
    std::string fn = pathFilename(p);
    size_t d = fn.find_last_of('.');
    return d == std::string::npos ? fn : fn.substr(0, d);
}

// ---- 加载上下文 ----
struct GltfCtx {
    const fg::Asset& asset;
    FbxSceneData& out;
    std::string dir;                              // gltf/glb 所在目录
    std::vector<std::string> texDirs;             // 全部贴图搜索目录（默认+调用方）
    std::unordered_map<size_t, int> imageTexIdx;  // asset.images 下标 → out.textures
};

// ---- 贴图解码（场景级去重; 内嵌 bufferView / data-URI(Array) / 外部 URI）----
int internTexture(GltfCtx& c, size_t imageIdx) {
    auto it = c.imageTexIdx.find(imageIdx);
    if (it != c.imageTexIdx.end()) return it->second;
    if (imageIdx >= c.asset.images.size()) return -1;
    const fg::Image& img = c.asset.images[imageIdx];

    std::vector<unsigned char> bytes;
    std::string texName;
    if (auto* bv = std::get_if<fg::sources::BufferView>(&img.data)) {
        auto v = viewData(c.asset, c.asset.bufferViews[bv->bufferViewIndex]);
        if (!v.empty())
            bytes.assign(reinterpret_cast<const unsigned char*>(v.data()),
                         reinterpret_cast<const unsigned char*>(v.data()) + v.size());
        texName =
            img.name.empty() ? ("image" + std::to_string(imageIdx)) : std::string(img.name.c_str());
    } else if (auto* arr = std::get_if<fg::sources::Array>(&img.data)) {
        // data-URI 内嵌字节（外部文件加载未启用时 sources::URI 不会变 Array）
        bytes.assign(reinterpret_cast<const unsigned char*>(arr->bytes.data()),
                     reinterpret_cast<const unsigned char*>(arr->bytes.data()) +
                         arr->bytes.size_bytes());
        texName =
            img.name.empty() ? ("image" + std::to_string(imageIdx)) : std::string(img.name.c_str());
    } else if (auto* uri = std::get_if<fg::sources::URI>(&img.data)) {
        // 外部文件: fastgltf::URI 已解码 percent; fspath() 含相对目录结构
        std::error_code ec;
        std::filesystem::path rel = uri->uri.fspath();
        if (ec || rel.empty()) {
            c.imageTexIdx[imageIdx] = -1;
            return -1;
        }
        std::string relStr = fcc::pathToUtf8(rel);
        std::string fname = pathFilename(relStr);
        std::string stem = pathStem(fname);
        auto tryHit = [&](const std::string& p) {
            return !p.empty() && tryLoadFileBytes(p, bytes);
        };
        bool ok = tryHit(c.dir + "/" + relStr);
        if (!ok && uri->fileByteOffset == 0) {
            // byteOffset!=0 的 URI 视为整文件带偏移读取（罕见, .gltf buffer 场景）—
            // 贴图场景直接跳过
            for (const auto& d : c.texDirs) {
                if (tryHit(d + "/" + relStr)) {
                    ok = true;
                    break;
                }
                if (!fname.empty() && tryHit(d + "/" + fname)) {
                    ok = true;
                    break;
                }
                if (!stem.empty() && tryStemInDir(d, stem, bytes)) {
                    ok = true;
                    break;
                }
            }
            if (!ok && !stem.empty()) ok = tryStemInDir(c.dir, stem, bytes);
        }
        if (!ok) {
            fprintf(stderr, "[tex] LOAD-FAIL uri=%s\n", relStr.c_str());
            c.imageTexIdx[imageIdx] = -1;
            return -1;
        }
        texName = fname.empty() ? stem : fname;
    } else {
        c.imageTexIdx[imageIdx] = -1;
        return -1;  // CustomBuffer/Fallback/未加载 — 不支持
    }

    FbxTexture ft;
    if (!bytes.empty() && decodeTexturePixels(bytes.data(), (int)bytes.size(), ft)) {
        buildMips(ft);
        ft.name = texName;
        int idx = (int)c.out.textures.size();
        c.out.textures.push_back(std::move(ft));
        c.imageTexIdx[imageIdx] = idx;
        return idx;
    }
    fprintf(stderr, "[tex] DECODE-FAIL name=%s (%zu bytes)\n", texName.c_str(), bytes.size());
    c.imageTexIdx[imageIdx] = -1;
    return -1;
}

// ---- 材质转换（PBR metallic-roughness 优先; KHR SpecularGlossiness 回退）----
void convertMaterial(const fg::Material& m, FbxMaterial& out, int texIdx) {
    out.texture = texIdx;
    out.doubleSided = m.doubleSided;         // 双面材质(薄面片如鱼鳍)→渲染禁背面剔除
    // alphaMode 作者意图 (glTF 2.0 §4.5.4): BLEND=真alpha混合(无cutoff),
    // MASK=声明cutoff硬切全不透明。未声明(fbx/旧glb)保持 softAlphaRatio 判档。
    if (m.alphaMode == fg::AlphaMode::Blend) out.alphaBlend = true;
    else if (m.alphaMode == fg::AlphaMode::Mask) {
        out.alphaMask = true;
        out.alphaMaskCutoff =
            fbxm::clampf(m.alphaCutoff > 0.0f ? m.alphaCutoff : 0.5f, 0.01f, 1.0f);
    }
    fvec4 base = m.pbrData.baseColorFactor;  // 默认 (1,1,1,1)
    float roughness = m.pbrData.roughnessFactor;
    if (m.specularGlossiness) {
        // 旧版扩展: diffuse/glossiness（启用扩展时 fastgltf 已填充）
        base = m.specularGlossiness->diffuseFactor;
        roughness = 1.0f - m.specularGlossiness->glossinessFactor;
    }
    if (m.unlit) roughness = 1.0f;  // 无光照材质 → 全粗糙（管线无 unlit 路径）
    if (base.w() <= 0.001f) base.w() = 1.0f;
    out.baseColor[0] = fbxm::clampf(base.x(), 0.0f, 4.0f);
    out.baseColor[1] = fbxm::clampf(base.y(), 0.0f, 4.0f);
    out.baseColor[2] = fbxm::clampf(base.z(), 0.0f, 4.0f);
    out.baseColor[3] = fbxm::clampf(base.w(), 0.0f, 1.0f);
    out.roughness = fbxm::clampf(roughness, 0.03f, 1.0f);
}

// KHR_texture_transform → 管线空间 2x3 仿射（v 已翻转域合成）。
// glTF: u' = a·u + b·v + c; v' = d·u + e·v + f, 其中
//   a=cos·su, b=sin·sv, d=-sin·su, e=cos·sv, (c,f)=offset
// 管线 v_p = 1 - v_g 代入:
//   u_p' = a·u_p - b·v_p + (b + c)
//   v_p' = -d·u_p + e·v_p + (1 - e - f)
bool composeUvXf(const fg::TextureTransform* t, float xf[6]) {
    if (!t) return false;
    const float co = std::cos((float)t->rotation), si = std::sin((float)t->rotation);
    const float su = (float)t->uvScale.x(), sv = (float)t->uvScale.y();
    const float ox = (float)t->uvOffset.x(), oy = (float)t->uvOffset.y();
    const float a = co * su, b = si * sv, d = -si * su, e = co * sv;
    xf[0] = a;
    xf[1] = -b;
    xf[2] = b + ox;
    xf[3] = -d;
    xf[4] = e;
    xf[5] = 1.0f - e - oy;
    return true;
}

// ---- 绕序自动治愈 ----
// 部分导出器（Sketchfab 等）产出"整体反向自洽"网格: 绕序 CW 外向 + 法线指内,
// 违反 glTF CCW=正面规范; 正确剔除背面后只见内壁(如 animated_low_poly_fish)。
// 以 mesh 空间 bbox 中心为外向参考, 面积加权统计几何法线(cross)与法线属性的
// 朝外占比, 明显反向时交换三角形绕序并按法线朝向决定是否取负。
enum class WindingFix { kNone, kSwapFlipNormal, kSwapKeepNormal };

static WindingFix probeMeshWindingFix(const fg::Asset& asset, const fg::Mesh& mesh) {
    struct Cand {
        const fg::Accessor* pos;
        const fg::Accessor* nrm;
        const fg::Accessor* idx;
    };
    std::vector<Cand> cands;
    size_t triTotal = 0;
    for (const fg::Primitive& prim : mesh.primitives) {
        if (prim.type != fg::PrimitiveType::Triangles) continue;
        if (prim.dracoCompression) continue;
        const fg::Accessor* pa = nullptr;
        const fg::Accessor* na = nullptr;
        for (const auto& attr : prim.attributes) {
            if (attr.accessorIndex >= asset.accessors.size()) continue;
            const fg::Accessor* acc = &asset.accessors[attr.accessorIndex];
            std::string_view an(attr.name.c_str(), attr.name.size());
            if (an == "POSITION") {
                if (acc->type == fg::AccessorType::Vec3) pa = acc;
            } else if (an == "NORMAL") {
                if (acc->type == fg::AccessorType::Vec3) na = acc;
            }
        }
        if (!pa || pa->count < 3) continue;
        const fg::Accessor* ia = nullptr;
        if (prim.indicesAccessor && *prim.indicesAccessor < asset.accessors.size()) {
            const fg::Accessor& cand = asset.accessors[*prim.indicesAccessor];
            if (cand.type == fg::AccessorType::Scalar &&
                (cand.componentType == fg::ComponentType::UnsignedByte ||
                 cand.componentType == fg::ComponentType::UnsignedShort ||
                 cand.componentType == fg::ComponentType::UnsignedInt))
                ia = &cand;
        }
        cands.push_back({pa, na, ia});
        triTotal += (ia ? ia->count : pa->count) / 3;
    }
    if (cands.empty() || triTotal < 16) return WindingFix::kNone;  // 样本太少不判定

    auto vert = [&asset](const fg::Accessor& acc, size_t i) {
        fvec3 v = fg::getAccessorElement<fvec3>(asset, acc, i);
        return fbxm::Vec3{v.x(), v.y(), v.z()};
    };
    auto idxAt = [&asset](const Cand& c, size_t k) -> size_t {
        if (c.idx) return (size_t)fg::getAccessorElement<std::uint32_t>(asset, *c.idx, k);
        return k < c.pos->count ? k : 0;
    };

    fbxm::Bounds mb;
    for (const Cand& c : cands)
        for (size_t i = 0; i < c.pos->count; ++i)
            mb.add(vert(*c.pos, i));
    if (!mb.valid()) return WindingFix::kNone;
    const fbxm::Vec3 ctr = mb.center();

    double wCrossOut = 0, wCrossTot = 0, wNrmOut = 0, wNrmTot = 0;
    for (const Cand& c : cands) {
        const size_t ic = c.idx ? c.idx->count : c.pos->count;
        for (size_t k = 0; k + 2 < ic; k += 3) {
            const size_t i0 = idxAt(c, k), i1 = idxAt(c, k + 1), i2 = idxAt(c, k + 2);
            if (i0 >= c.pos->count || i1 >= c.pos->count || i2 >= c.pos->count) continue;
            const fbxm::Vec3 p0 = vert(*c.pos, i0);
            const fbxm::Vec3 p1 = vert(*c.pos, i1);
            const fbxm::Vec3 p2 = vert(*c.pos, i2);
            const fbxm::Vec3 gv = fbxm::cross(p1 - p0, p2 - p0);  // glTF: CCW 正面法向
            const float gl = fbxm::length(gv);
            if (gl <= 1e-12f) continue;
            const fbxm::Vec3 outv = {(p0.x + p1.x + p2.x) / 3.f - ctr.x,
                                     (p0.y + p1.y + p2.y) / 3.f - ctr.y,
                                     (p0.z + p1.z + p2.z) / 3.f - ctr.z};
            const float ol = fbxm::length(outv);
            if (ol <= 1e-9f) continue;  // 中心处三角形朝向无意义
            wCrossTot += gl;
            if (fbxm::dot(gv, outv) > 0) wCrossOut += gl;
            if (c.nrm) {
                const fbxm::Vec3 nn = vert(*c.nrm, i0);
                const float nl = fbxm::length(nn);
                if (nl > 1e-9f) {
                    wNrmTot += gl;
                    if (fbxm::dot(nn, outv) > 0) wNrmOut += gl;
                }
            }
        }
    }
    if (wCrossTot <= 0) return WindingFix::kNone;
    const double crossRatio = wCrossOut / wCrossTot;
    if (crossRatio >= 0.35) return WindingFix::kNone;      // 正向/混合 → 不动
    if (wNrmTot <= 0) return WindingFix::kSwapFlipNormal;  // 无法线 → swap 后 flat 法线自动正确
    const double nrmRatio = wNrmOut / wNrmTot;
    if (nrmRatio < 0.35) return WindingFix::kSwapFlipNormal;  // 全反自洽(fish 型: 绕序+法线同反)
    if (nrmRatio > 0.65) return WindingFix::kSwapKeepNormal;  // 仅绕序反(法线已朝外)
    return WindingFix::kNone;                                 // 模糊 → 保守不动
}

// ---- 动画通道采样数据 ----
struct AnimChan {
    int node = -1;                      // 节点表下标
    int path = 0;                       // 0=t 1=r 2=s
    const fg::Accessor* in = nullptr;   // scalar float 时间
    const fg::Accessor* out = nullptr;  // vec3(t/s) | vec4(r)
    fg::AnimationInterpolation interp = fg::AnimationInterpolation::Linear;
};

double sampleTime(const fg::Asset& a, const fg::Accessor& acc, int idx) {
    return (double)fg::getAccessorElement<float>(a, acc, (size_t)idx);
}
fbxm::Vec3 sampleVec3(const fg::Asset& a, const fg::Accessor& acc, size_t idx) {
    fvec3 v = fg::getAccessorElement<fvec3>(a, acc, idx);
    return {v.x(), v.y(), v.z()};
}
fbxm::Quat sampleQuat(const fg::Asset& a, const fg::Accessor& acc, size_t idx) {
    fvec4 v = fg::getAccessorElement<fvec4>(a, acc, idx);
    return fbxm::quatNormalize({v.x(), v.y(), v.z(), v.w()});
}

// 单通道在 t 秒取值（写入引用的三元组; quat 走 slerp/hermite+归一）
void sampleChannel(const fg::Asset& a, const AnimChan& ch, double t, fbxm::Vec3& outT,
                   fbxm::Quat& outR, fbxm::Vec3& outS) {
    const size_t n = ch.in->count;
    if (n == 0) return;
    // 定位区间: i0 = 最后一个 time[i0] <= t（规范: 输入时间单调不减）
    size_t i0 = 0;
    while (i0 + 1 < n && sampleTime(a, *ch.in, (int)i0 + 1) <= t)
        ++i0;
    size_t i1 = i0 + 1 < n ? i0 + 1 : i0;
    if (i1 == i0) {  // 末关键帧之外（或单关键帧）→ 取该帧值
        if (ch.path == 1)
            outR = sampleQuat(a, *ch.out, i0);
        else if (ch.path == 0)
            outT = sampleVec3(a, *ch.out, i0);
        else
            outS = sampleVec3(a, *ch.out, i0);
        return;
    }
    double t0 = sampleTime(a, *ch.in, (int)i0);
    double t1 = sampleTime(a, *ch.in, (int)i1);
    double dur = t1 - t0;
    float u = dur > 1e-12 ? (float)((t - t0) / dur) : 0.0f;
    u = fbxm::clampf(u, 0.0f, 1.0f);  // t 在首帧之前 → u=0 取 v0

    if (ch.path == 1) {  // rotation: vec4
        fbxm::Quat q0 = sampleQuat(a, *ch.out, i0);
        fbxm::Quat q1 = sampleQuat(a, *ch.out, i1);
        if (ch.interp == fg::AnimationInterpolation::Step) {
            outR = q0;
            return;
        }
        if (ch.interp == fg::AnimationInterpolation::CubicSpline) {
            // Hermite on 4 components + 归一（输出布局 [in,v,out]×n）
            fbxm::Quat m0 = sampleQuat(a, *ch.out, i0 * 3 + 2);  // out-tangent k0
            fbxm::Quat m1 = sampleQuat(a, *ch.out, i1 * 3);      // in-tangent k1
            float d = (float)dur;
            auto h = [&](float p0, float m0c, float p1, float m1c) {
                float t2 = u * u, t3 = t2 * u;
                return (2 * t3 - 3 * t2 + 1) * p0 + (t3 - 2 * t2 + u) * d * m0c +
                       (-2 * t3 + 3 * t2) * p1 + (t3 - t2) * d * m1c;
            };
            fbxm::Quat q;
            q.x = h(q0.x, m0.x, q1.x, m1.x);
            q.y = h(q0.y, m0.y, q1.y, m1.y);
            q.z = h(q0.z, m0.z, q1.z, m1.z);
            q.w = h(q0.w, m0.w, q1.w, m1.w);
            outR = fbxm::quatNormalize(q);
            return;
        }
        outR = fbxm::slerp(q0, q1, u);
        return;
    }
    // translation / scale: vec3
    fbxm::Vec3 v0 = sampleVec3(a, *ch.out, i0);
    fbxm::Vec3 v1 = sampleVec3(a, *ch.out, i1);
    if (ch.interp == fg::AnimationInterpolation::Step) {
        if (ch.path == 0)
            outT = v0;
        else
            outS = v0;
        return;
    }
    if (ch.interp == fg::AnimationInterpolation::CubicSpline) {
        fbxm::Vec3 m0 = sampleVec3(a, *ch.out, i0 * 3 + 2);
        fbxm::Vec3 m1 = sampleVec3(a, *ch.out, i1 * 3);
        float d = (float)dur;
        auto h = [&](float p0, float m0c, float p1, float m1c) {
            float t2 = u * u, t3 = t2 * u;
            return (2 * t3 - 3 * t2 + 1) * p0 + (t3 - 2 * t2 + u) * d * m0c +
                   (-2 * t3 + 3 * t2) * p1 + (t3 - t2) * d * m1c;
        };
        fbxm::Vec3 v{h(v0.x, m0.x, v1.x, m1.x), h(v0.y, m0.y, v1.y, m1.y),
                     h(v0.z, m0.z, v1.z, m1.z)};
        if (ch.path == 0)
            outT = v;
        else
            outS = v;
        return;
    }
    if (ch.path == 0)
        outT = fbxm::lerp(v0, v1, u);
    else
        outS = fbxm::lerp(v0, v1, u);
}

}  // namespace

// ----------------------------------------------------------------------------
// 加载主流程
// ----------------------------------------------------------------------------
bool loadGltfScene(const std::string& pathUtf8, FbxSceneData& out,
                   const std::atomic<bool>* abortFlag,
                   const std::vector<std::string>* texSearchDirs, int uvSet) {
    out = FbxSceneData{};
    out.sourcePath = pathUtf8;
    std::string dir = pathUtf8;
    {
        size_t slash = dir.find_last_of("/\\");
        dir = slash == std::string::npos ? "." : dir.substr(0, slash);
    }

    // 默认贴图搜索目录（与 fbx 路径一致: 模型目录textures/父目录textures/exe res）
    std::vector<std::string> allTexDirs;
    allTexDirs.push_back(dir + "/textures");
    allTexDirs.push_back(dir + "/../textures");
#ifdef _WIN32
    {
        char exePath[MAX_PATH] = {0};
        if (GetModuleFileNameA(nullptr, exePath, MAX_PATH) > 0) {
            std::string ep(exePath);
            size_t s = ep.find_last_of("/\\");
            if (s != std::string::npos) allTexDirs.push_back(ep.substr(0, s + 1) + "res\\textures");
        }
    }
#endif
    if (texSearchDirs)
        allTexDirs.insert(allTexDirs.end(), texSearchDirs->begin(), texSearchDirs->end());

    // ---- 解析（fastgltf; 局部实例=多线程安全）----
    fg::Asset asset;
    try {
        fg::Parser parser(fg::Extensions::KHR_texture_transform |
                          fg::Extensions::KHR_mesh_quantization |
                          fg::Extensions::KHR_materials_pbrSpecularGlossiness);
        auto data = fg::GltfDataBuffer::FromPath(fcc::utf8ToPath(pathUtf8));
        if (auto e = data.error(); e != fg::Error::None) {
            std::vector<uint8_t> packed;
            if (!fpk::vfsRead(pathUtf8, packed) || packed.empty()) {
                out.loadError = std::string("glTF: 读取失败: ") + std::string(fg::getErrorName(e));
                return false;
            }
            data = fg::GltfDataBuffer::FromBytes(
                reinterpret_cast<const std::byte*>(packed.data()), packed.size());
            if (auto e2 = data.error(); e2 != fg::Error::None) {
                out.loadError = std::string("glTF: 读取失败: ") + std::string(fg::getErrorName(e2));
                return false;
            }
        }
        auto gltf = parser.loadGltf(
            data.get(), fcc::utf8ToPath(dir),
            fg::Options::LoadExternalBuffers | fg::Options::DecomposeNodeMatrices |
                fg::Options::GenerateMeshIndices | fg::Options::DontRequireValidAssetMember);
        if (auto e = gltf.error(); e != fg::Error::None) {
            out.loadError = std::string("glTF: 解析失败: ") + std::string(fg::getErrorName(e));
            return false;
        }
        asset = std::move(gltf.get());
    } catch (const std::exception& e) {
        out.loadError = std::string("glTF: 异常: ") + e.what();
        return false;
    } catch (...) {
        out.loadError = "glTF: 未知异常";
        return false;
    }

    GltfCtx ctx{asset, out, dir, std::move(allTexDirs), {}};

    const size_t NN = asset.nodes.size();
    if (NN == 0) {
        out.loadError = "glTF 内无节点";
        return false;
    }

    // ---- 父子关系 + 场景可达集 ----
    std::vector<int> parentOf(NN, -1);
    for (size_t i = 0; i < NN; ++i)
        for (size_t ci : asset.nodes[i].children)
            if (ci < NN) parentOf[ci] = (int)i;

    std::vector<char> reachable(NN, 0);
    {
        std::vector<size_t> roots;
        if (!asset.scenes.empty()) {
            size_t si = asset.defaultScene ? *asset.defaultScene : 0;
            if (si >= asset.scenes.size()) si = 0;
            roots.assign(asset.scenes[si].nodeIndices.begin(), asset.scenes[si].nodeIndices.end());
        }
        if (roots.empty())  // 无 scene 声明 → 全部根节点兜底
            for (size_t i = 0; i < NN; ++i)
                if (parentOf[i] < 0) roots.push_back(i);
        // BFS（children 深度优先亦可; 只求可达性）
        std::vector<size_t> stack(roots.begin(), roots.end());
        while (!stack.empty()) {
            size_t i = stack.back();
            stack.pop_back();
            if (i >= NN || reachable[i]) continue;
            reachable[i] = 1;
            for (size_t ci : asset.nodes[i].children)
                stack.push_back(ci);
        }
    }

    // ---- 节点表: 可达 mesh 节点 ∪ 其 skin joints ∪ 祖先链（拓扑序）----
    std::vector<char> want(NN, 0);
    auto addChain = [&](int i) {
        while (i >= 0 && !want[i]) {
            want[i] = 1;
            i = parentOf[i];
        }
    };
    for (size_t i = 0; i < NN; ++i) {
        if (!reachable[i] || !asset.nodes[i].meshIndex) continue;
        addChain((int)i);
        if (asset.nodes[i].skinIndex && *asset.nodes[i].skinIndex < asset.skins.size())
            for (size_t j : asset.skins[*asset.nodes[i].skinIndex].joints)
                if (j < NN) addChain((int)j);
    }
    std::vector<int> tableIdx(NN, -1);  // glTF 节点下标 → out.nodes 下标
    {
        std::vector<std::pair<int, int>> depthSorted;  // (深度, gltf下标)
        for (size_t i = 0; i < NN; ++i) {
            if (!want[i]) continue;
            int depth = 0;
            for (int p = parentOf[i]; p >= 0 && want[p]; p = parentOf[p])
                ++depth;
            depthSorted.emplace_back(depth, (int)i);
        }
        std::stable_sort(depthSorted.begin(), depthSorted.end());
        for (auto& kv : depthSorted) {
            const fg::Node& n = asset.nodes[(size_t)kv.second];
            FbxNode fn;
            if (!n.name.empty()) fn.name.assign(n.name.c_str());
            if (const auto* trs = std::get_if<fg::TRS>(&n.transform)) {
                fn.bindPos = toV3(trs->translation);
                fn.bindRot = toQuat(trs->rotation);
                fn.bindScale = toV3(trs->scale);
            } else if (const auto* mat = std::get_if<fg::math::fmat4x4>(&n.transform)) {
                // DecomposeNodeMatrices 下不应出现; 兜底自行分解
                fvec3 s, t;
                fg::math::fquat r;
                fg::math::decomposeTransformMatrix(*mat, s, r, t);
                fn.bindPos = toV3(t);
                fn.bindRot = toQuat(r);
                fn.bindScale = toV3(s);
            }
            fn.parent = parentOf[kv.second] >= 0 ? tableIdx[parentOf[kv.second]] : -1;
            fbxm::Mat4 local = fbxm::mat4ComposeTRS(fn.bindPos, fn.bindRot, fn.bindScale);
            fn.bindNodeWorld =
                fn.parent >= 0 ? fbxm::mat4Mul(out.nodes[(size_t)fn.parent].bindNodeWorld, local)
                               : local;
            tableIdx[kv.second] = (int)out.nodes.size();
            out.nodes.push_back(std::move(fn));
        }
    }
    // 骨骼标记 + geometryToBone（= inverseBindMatrix; 多skin首见为准）
    for (size_t i = 0; i < NN; ++i) {
        if (!reachable[i] || !asset.nodes[i].meshIndex) continue;
        if (!asset.nodes[i].skinIndex || !(*asset.nodes[i].skinIndex < asset.skins.size()))
            continue;
        const fg::Skin& sk = asset.skins[*asset.nodes[i].skinIndex];
        const fg::Accessor* ibm = nullptr;
        if (sk.inverseBindMatrices && *sk.inverseBindMatrices < asset.accessors.size())
            ibm = &asset.accessors[*sk.inverseBindMatrices];
        for (size_t k = 0; k < sk.joints.size(); ++k) {
            size_t j = sk.joints[k];
            if (j >= NN || tableIdx[j] < 0) continue;
            FbxNode& bn = out.nodes[(size_t)tableIdx[j]];
            if (!bn.isBone) {
                bn.isBone = true;
                if (ibm && k < ibm->count && ibm->type == fg::AccessorType::Mat4)
                    bn.geometryToBone =
                        toMat4(fg::getAccessorElement<fg::math::fmat4x4>(asset, *ibm, k));
                // else: 无 inverseBindMatrices → identity（规范允许）
            }
        }
    }

    const bool hasAnyAnim = !asset.animations.empty();

    // ---- 网格转换（每可达 mesh 节点 × primitive → 一个 FbxMesh）----
    size_t totalTris = 0;
    fbxm::Bounds bounds;
    std::vector<fbxm::Mat4> bindVertXf;  // 蒙皮网格 bind 包围用
    if (hasAnyAnim) {
        std::vector<fbxm::Mat4> bindWorlds(out.nodes.size());
        for (size_t ni = 0; ni < out.nodes.size(); ++ni)
            bindWorlds[ni] = out.nodes[ni].bindNodeWorld;
        computeSkinMatrices(out, bindWorlds, bindVertXf);
    }

    for (size_t i = 0; i < NN; ++i) {
        if (!reachable[i] || !asset.nodes[i].meshIndex) continue;
        const int ni = tableIdx[i];
        if (ni < 0) continue;
        if (!(*asset.nodes[i].meshIndex < asset.meshes.size())) continue;
        const fg::Mesh& mesh = asset.meshes[*asset.nodes[i].meshIndex];
        const fg::Skin* skin = nullptr;
        std::vector<int> jointMap;  // joint 序号 → 节点表下标
        if (asset.nodes[i].skinIndex && *asset.nodes[i].skinIndex < asset.skins.size()) {
            skin = &asset.skins[*asset.nodes[i].skinIndex];
            jointMap.resize(skin->joints.size(), -1);
            for (size_t k = 0; k < skin->joints.size(); ++k) {
                size_t j = skin->joints[k];
                jointMap[k] = j < NN ? tableIdx[j] : -1;
            }
        }
        // skinned 网格顶点已在蒙皮世界空间(bind skinMatrix=I) → geometryToWorld=identity;
        // 非蒙皮 = 实例节点 bind 世界矩阵（glTF 无独立 geometry 变换）
        const fbxm::Mat4 xfToWorld =
            skin ? fbxm::mat4Identity() : out.nodes[(size_t)ni].bindNodeWorld;
        const bool needWeights = skin != nullptr && hasAnyAnim;
        // 绕序自动治愈: 整体反向网格(fish 型)在展开时交换绕序+翻法线
        const WindingFix wFix = probeMeshWindingFix(asset, mesh);
        for (const fg::Primitive& prim : mesh.primitives) {
            if (prim.type != fg::PrimitiveType::Triangles) continue;  // 点/线/条带不支持
            if (prim.dracoCompression) continue;                      // draco 不支持
            const fg::Accessor* posAcc = nullptr;
            const fg::Accessor* nrmAcc = nullptr;
            const fg::Accessor* uvAcc = nullptr;
            const fg::Accessor* colAcc = nullptr;
            const fg::Accessor* jointsAcc = nullptr;
            const fg::Accessor* weightsAcc = nullptr;
            for (const auto& attr : prim.attributes) {
                if (attr.accessorIndex >= asset.accessors.size()) continue;
                const fg::Accessor* acc = &asset.accessors[attr.accessorIndex];
                // pmr::string 不能与字面量混合比较 → 一律 string_view
                std::string_view an(attr.name.c_str(), attr.name.size());
                if (an == "POSITION") {
                    if (acc->type == fg::AccessorType::Vec3) posAcc = acc;
                } else if (an == "NORMAL") {
                    if (acc->type == fg::AccessorType::Vec3) nrmAcc = acc;
                } else if (an == "COLOR_0") {
                    if (acc->type == fg::AccessorType::Vec3 || acc->type == fg::AccessorType::Vec4)
                        colAcc = acc;
                } else if (an == "JOINTS_0") {
                    if (acc->type == fg::AccessorType::Vec4) jointsAcc = acc;
                } else if (an == "WEIGHTS_0") {
                    if (acc->type == fg::AccessorType::Vec4) weightsAcc = acc;
                }
            }
            if (!posAcc || posAcc->count < 3) continue;
            // UV 集选择: material transform.texCoordIndex 覆盖 > uvSet 参数 > TEXCOORD_0
            int uvWant = uvSet >= 0 ? uvSet : 0;
            // （材质解析后覆写; 先占位）

            // 索引（GenerateMeshIndices 保证非索引 primitive 补齐; 兜底顺序索引）
            const size_t posCount = posAcc->count;
            const fg::Accessor* idxAcc = nullptr;
            if (prim.indicesAccessor && *prim.indicesAccessor < asset.accessors.size()) {
                const fg::Accessor& ia = asset.accessors[*prim.indicesAccessor];
                if (ia.type == fg::AccessorType::Scalar &&
                    (ia.componentType == fg::ComponentType::UnsignedByte ||
                     ia.componentType == fg::ComponentType::UnsignedShort ||
                     ia.componentType == fg::ComponentType::UnsignedInt))
                    idxAcc = &ia;
            }
            auto indexAt = [&](size_t k) -> size_t {
                if (idxAcc) return (size_t)fg::getAccessorElement<std::uint32_t>(asset, *idxAcc, k);
                return k < posCount ? k : 0;
            };
            size_t indexCount = idxAcc ? idxAcc->count : posCount;

            // ---- 材质/贴图（先于顶点, 决定 uvXf 与 uv 集）----
            int matIdx = -1;
            bool hasUvXf = false;
            float uvXf[6] = {1, 0, 0, 0, 1, 0};
            const fg::Material* glMat = nullptr;
            if (prim.materialIndex && *prim.materialIndex < asset.materials.size()) {
                glMat = &asset.materials[*prim.materialIndex];
                int texIdx = -1;
                if (glMat->pbrData.baseColorTexture) {
                    const fg::TextureInfo& ti = *glMat->pbrData.baseColorTexture;
                    if (ti.textureIndex < asset.textures.size()) {
                        const fg::Texture& tx = asset.textures[ti.textureIndex];
                        if (tx.imageIndex && *tx.imageIndex < asset.images.size())
                            texIdx = internTexture(ctx, *tx.imageIndex);
                    }
                    // KHR_texture_transform: uv 变换 + texCoord 集覆盖
                    if (ti.transform) {
                        hasUvXf = composeUvXf(ti.transform.get(), uvXf);
                        if (ti.transform->texCoordIndex) uvWant = (int)*ti.transform->texCoordIndex;
                    }
                }
                FbxMaterial fm;
                convertMaterial(*glMat, fm, texIdx);
                matIdx = (int)out.materials.size();
                out.materials.push_back(std::move(fm));
            } else {
                FbxMaterial fm;  // 缺省材质
                matIdx = (int)out.materials.size();
                out.materials.push_back(std::move(fm));
            }
            // UV 集属性按最终 uvWant 解析（pmr::string 与 std::string 不能直接比较 → view）
            auto attrIs = [](const fg::Attribute& a, std::string_view s) {
                return std::string_view(a.name.c_str(), a.name.size()) == s;
            };
            if (uvWant > 0) {
                std::string nm = "TEXCOORD_" + std::to_string(uvWant);
                for (const auto& attr : prim.attributes)
                    if (attrIs(attr, nm) && attr.accessorIndex < asset.accessors.size() &&
                        asset.accessors[attr.accessorIndex].type == fg::AccessorType::Vec2) {
                        uvAcc = &asset.accessors[attr.accessorIndex];
                        break;
                    }
            } else {
                for (const auto& attr : prim.attributes)
                    if (attrIs(attr, "TEXCOORD_0") && attr.accessorIndex < asset.accessors.size() &&
                        asset.accessors[attr.accessorIndex].type == fg::AccessorType::Vec2) {
                        uvAcc = &asset.accessors[attr.accessorIndex];
                        break;
                    }
            }

            // ---- 蒙皮权重（per 逻辑顶点 top4 归一; 引擎约定同 ufbx 路径）----
            std::vector<uint16_t> vwIdx;
            std::vector<float> vwW;
            if (needWeights && jointsAcc && weightsAcc && skin && jointsAcc->count >= posCount &&
                weightsAcc->count >= posCount) {
                vwIdx.assign(posCount * 4, 0);
                vwW.assign(posCount * 4, 0.0f);
                std::vector<std::pair<int, float>> acc4;
                for (size_t vi = 0; vi < posCount; ++vi) {
                    auto jv = fg::getAccessorElement<fg::math::u32vec4>(asset, *jointsAcc, vi);
                    auto wv = fg::getAccessorElement<fvec4>(asset, *weightsAcc, vi);
                    acc4.clear();
                    for (int k = 0; k < 4; ++k) {
                        uint32_t ji = jv[k];
                        float w = k == 0 ? wv.x() : k == 1 ? wv.y() : k == 2 ? wv.z() : wv.w();
                        if (ji >= jointMap.size() || jointMap[ji] < 0 || w <= 0.0f) continue;
                        acc4.emplace_back(jointMap[ji], w);
                    }
                    if (acc4.empty()) continue;
                    std::sort(acc4.begin(), acc4.end(),
                              [](auto& a, auto& b) { return a.second > b.second; });
                    int n = (int)std::min<size_t>(4, acc4.size());
                    float sum = 0;
                    for (int k = 0; k < n; ++k)
                        sum += acc4[k].second;
                    if (sum <= 1e-8f) continue;
                    for (int k = 0; k < n; ++k) {
                        vwIdx[(size_t)vi * 4 + k] = (uint16_t)acc4[k].first;
                        vwW[(size_t)vi * 4 + k] = acc4[k].second / sum;
                    }
                }
            }

            // ---- FbxMesh + 三角形流展开 ----
            FbxMesh fm;
            fm.node = ni;
            fm.material = matIdx;
            fm.hasUvXf = hasUvXf;
            std::memcpy(fm.uvXf, uvXf, sizeof(uvXf));
            if (hasAnyAnim) fm.geometryToWorld = xfToWorld;
            bool normalsMissing = nrmAcc == nullptr;

            for (size_t k = 0; k + 2 < indexCount; k += 3) {
                size_t i0 = indexAt(k), i1 = indexAt(k + 1), i2 = indexAt(k + 2);
                if (wFix != WindingFix::kNone) std::swap(i1, i2);  // 治愈: 反向网格交换绕序
                if (i0 >= posCount || i1 >= posCount || i2 >= posCount) continue;
                fbxm::Vec3 p[3];
                for (int q = 0; q < 3; ++q)
                    p[q] = toV3(fg::getAccessorElement<fvec3>(asset, *posAcc,
                                                              q == 0   ? i0
                                                              : q == 1 ? i1
                                                                       : i2));
                // 无法线 → 面法线兜底（flat 着色; 优于哑元默认值）
                fbxm::Vec3 fn3{0, 0, 1};
                if (normalsMissing) {
                    fbxm::Vec3 e1 = p[1] - p[0], e2 = p[2] - p[0];
                    float len = length(cross(e1, e2));
                    if (len > 1e-12f) fn3 = cross(e1, e2) * (1.0f / len);
                }
                size_t idxs[3] = {i0, i1, i2};
                for (int q = 0; q < 3; ++q) {
                    fbxm::Vec3 pos = p[q];
                    fbxm::Vec3 nrm{0, 0, 1};
                    if (!normalsMissing)
                        nrm = toV3(fg::getAccessorElement<fvec3>(asset, *nrmAcc, idxs[q]));
                    else
                        nrm = fn3;
                    if (wFix == WindingFix::kSwapFlipNormal) nrm = -nrm;  // 治愈: 翻转指内法线
                    fbxm::Vec2 t{0, 0};
                    if (uvAcc) {
                        fvec2 uv = fg::getAccessorElement<fvec2>(asset, *uvAcc, idxs[q]);
                        t = {uv.x(), 1.0f - uv.y()};  // glTF 原点图顶 → 管线 v=0 图底
                        if (hasUvXf) {
                            const float* xf = fm.uvXf;
                            t = {xf[0] * t.x + xf[1] * t.y + xf[2],
                                 xf[3] * t.x + xf[4] * t.y + xf[5]};
                        }
                    }
                    uint32_t col = 0xFFFFFFFF;
                    if (colAcc) {
                        if (colAcc->type == fg::AccessorType::Vec4) {
                            fvec4 c = fg::getAccessorElement<fvec4>(asset, *colAcc, idxs[q]);
                            auto c8 = [](float x) {
                                return (uint32_t)fbxm::clampf(x * 255.0f + 0.5f, 0.0f, 255.0f);
                            };
                            col = c8(c.x()) | (c8(c.y()) << 8) | (c8(c.z()) << 16) |
                                  (c8(c.w()) << 24);
                        } else {
                            fvec3 c = fg::getAccessorElement<fvec3>(asset, *colAcc, idxs[q]);
                            auto c8 = [](float x) {
                                return (uint32_t)fbxm::clampf(x * 255.0f + 0.5f, 0.0f, 255.0f);
                            };
                            col = c8(c.x()) | (c8(c.y()) << 8) | (c8(c.z()) << 16) | 0xFF000000u;
                        }
                    }
                    if (!hasAnyAnim) {  // 静态场景: 直接烘焙世界空间（skinned=identity）
                        pos = fbxm::mat4TransformPoint(xfToWorld, pos);
                        nrm = fbxm::normalize(fbxm::mat4TransformDir(xfToWorld, nrm));
                    }
                    fm.px.push_back(pos.x);
                    fm.py.push_back(pos.y);
                    fm.pz.push_back(pos.z);
                    fm.nx.push_back(nrm.x);
                    fm.ny.push_back(nrm.y);
                    fm.nz.push_back(nrm.z);
                    fm.u.push_back(t.x);
                    fm.v.push_back(t.y);
                    fm.color.push_back(col);
                    if (needWeights) {
                        for (int wk = 0; wk < 4; ++wk) {
                            fm.boneIdx.push_back(vwIdx.empty() ? 0 : vwIdx[idxs[q] * 4 + wk]);
                            fm.boneW.push_back(vwW.empty() ? 0.0f : vwW[idxs[q] * 4 + wk]);
                        }
                    }
                }
                ++totalTris;
            }
            if (fm.px.empty()) {  // 空网格（无效索引/退化）→ 回收材质槽也一并回退
                out.materials.resize((size_t)matIdx);
                continue;
            }

            // ---- bind 世界包围（蒙皮网格按 bind 蒙皮矩阵加权; 余者 ×xfToWorld）----
            {
                fbxm::Bounds mb;
                if (needWeights && !bindVertXf.empty()) {
                    for (size_t vi = 0; vi < posCount; ++vi) {
                        fbxm::Vec3 p = toV3(fg::getAccessorElement<fvec3>(asset, *posAcc, vi));
                        fbxm::Vec3 bp{0, 0, 0};
                        for (int k = 0; k < 4; ++k) {
                            float w = vwW.empty() ? 0.0f : vwW[vi * 4 + k];
                            if (w <= 0.0f) continue;
                            uint16_t bi = vwIdx.empty() ? 0 : vwIdx[vi * 4 + k];
                            if (bi >= bindVertXf.size()) continue;
                            bp += mat4TransformPoint(bindVertXf[bi], p) * w;
                        }
                        mb.add(bp);
                    }
                } else {
                    for (size_t vi = 0; vi < posCount; ++vi)
                        mb.add(mat4TransformPoint(
                            xfToWorld, toV3(fg::getAccessorElement<fvec3>(asset, *posAcc, vi))));
                }
                fbxm::Vec3 c = mb.valid() ? mb.center() : fbxm::Vec3{0, 0, 0};
                float r = mb.valid() ? mb.radius() : 1.0f;
                fm.skinned = needWeights || hasAnyAnim;
                fm.bindWorldCenter = c;
                fm.bindWorldRadius = r;
                if (mb.valid()) {
                    bounds.add(mb.mn);
                    bounds.add(mb.mx);
                }
            }
            fm.vertexCount = fm.px.size();
            out.totalVertices += fm.vertexCount;
            out.meshes.push_back(std::move(fm));
        }
        if (abortFlag && abortFlag->load()) {
            out.loadError = "加载中止";
            return false;
        }
    }

    for (auto& tex : out.textures)
        rescanAlphaSemantics(tex);

    out.totalTriangles = totalTris;
    if (out.meshes.empty()) {
        out.loadError = "glTF 内无可用网格";
        return false;
    }
    out.boundsCenter = bounds.valid() ? bounds.center() : fbxm::Vec3{0, 0, 0};
    out.boundsRadius = std::max(0.001f, bounds.radius());
    if (bounds.valid()) {
        out.boundsMin = bounds.mn;
        out.boundsMax = bounds.mx;
    }

    // ---- 动画烘焙（30fps local TRS; 与 ufbx 路径同构）----
    const size_t N = out.nodes.size();
    for (const fg::Animation& anim : asset.animations) {
        std::vector<AnimChan> chans;
        double dur = 0;
        for (const fg::AnimationChannel& ch : anim.channels) {
            if (!ch.nodeIndex || *ch.nodeIndex >= NN) continue;
            if (ch.path == fg::AnimationPath::Weights) continue;  // morph 不支持
            int ti = tableIdx[*ch.nodeIndex];
            if (ti < 0 || ch.samplerIndex >= anim.samplers.size()) continue;
            const fg::AnimationSampler& s = anim.samplers[ch.samplerIndex];
            if (s.inputAccessor >= asset.accessors.size() ||
                s.outputAccessor >= asset.accessors.size())
                continue;
            AnimChan ac;
            ac.node = ti;
            ac.path = ch.path == fg::AnimationPath::Translation ? 0
                      : ch.path == fg::AnimationPath::Rotation  ? 1
                                                                : 2;
            ac.in = &asset.accessors[s.inputAccessor];
            ac.out = &asset.accessors[s.outputAccessor];
            ac.interp = s.interpolation;
            if (ac.in->count == 0 || ac.out->count == 0) continue;
            // 输出类型校验: rotation=Vec4, 余=Vec3（CubicSpline 输出 = 3×输入亦满足倍数）
            fg::AccessorType wantT = ac.path == 1 ? fg::AccessorType::Vec4 : fg::AccessorType::Vec3;
            if (ac.out->type != wantT) continue;
            if (ac.in->type != fg::AccessorType::Scalar ||
                ac.in->componentType != fg::ComponentType::Float)
                continue;
            chans.push_back(ac);
            double last = sampleTime(asset, *ac.in, (int)(ac.in->count - 1));
            dur = std::max(dur, last);
        }
        if (chans.empty() || dur < 1.0 / 240.0) continue;
        FbxAnimClip clip;
        if (!anim.name.empty()) clip.name.assign(anim.name.c_str());
        clip.duration = dur;
        clip.fps = 30.0f;
        if (dur * clip.fps + 1 > 8192.0) clip.fps = std::max(2.0f, (float)(8191.0 / dur));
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
            double t = (double)f / clip.fps;
            for (size_t n = 0; n < N; ++n) {
                const FbxNode& bn = out.nodes[n];
                fbxm::Vec3 tv = bn.bindPos, sv = bn.bindScale;
                fbxm::Quat rv = bn.bindRot;
                for (const AnimChan& ch : chans)
                    if (ch.node == (int)n) sampleChannel(asset, ch, t, tv, rv, sv);
                size_t o = (size_t)f * N + n;
                clip.tX[o] = tv.x;
                clip.tY[o] = tv.y;
                clip.tZ[o] = tv.z;
                clip.qX[o] = rv.x;
                clip.qY[o] = rv.y;
                clip.qZ[o] = rv.z;
                clip.qW[o] = rv.w;
                clip.sX[o] = sv.x;
                clip.sY[o] = sv.y;
                clip.sZ[o] = sv.z;
            }
            if ((f & 15) == 0 && abortFlag && abortFlag->load()) {
                out.loadError = "加载中止";
                return false;
            }
        }
        out.animations.push_back(std::move(clip));
    }

    // 无动画: 世界烘焙路径（skinned 归 false, 顶点已烘焙; 同 ufbx 路径收尾）
    if (out.animations.empty())
        for (FbxMesh& fm : out.meshes)
            fm.skinned = false;

    return true;
}

}  // namespace fbx

#endif  // FCC_HAS_FASTGLTF
