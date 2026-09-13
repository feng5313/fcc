// ============================================================================
// model_rpc.cpp — #1877(风主) 模型浏览/渲染 rpc域 (插件/lua/debug-server API)
//
// 需求(消息#8676): ①加载fbx ②列举fbx模型/动画 ③获取单个模型(含材质贴图)
// ④获取单个动画(含对应模型) ⑤指定视角/光照渲染单个模型(fbx+粒子系统模型)。
//
// 返回形态(风主钦定):
//   - 插件/lua(进程内): 大数据返回**指针** — JSON整型地址, LuaJIT
//     ffi.cast("float*", ptr)/ffi.cast("uint8_t*", ptr) 直读零拷贝;
//   - debug-server(HTTP): JSON(out:"b64"时base64/png_b64)或
//     GET|POST /model_render png图片(直出image/png字节)。
//
// 线程模型(#1815契约):
//   - 本域全部op在调用线程直跑(lua worker / HTTP连接线程);
//   - fbx场景解析: 调用线程(ufbx ~1s, 不碰viewer/主线程), 场景缓存只读共享
//     (fbx_scene_cache.h — 与fbx域mesh_groups共用单一缓存);
//   - 渲染: gpuscene专用GL线程(servicePostWait同步mode0, #1876统一架构);
//   - 粒子mesh/贴图读取: 粒子owner线程路由同步拷贝(防set_mesh/set_pixels
//     并发写竞争 — 同particle域rpcOnOwnerSync模式)。
//
// ops:
//   fbx_load{path[,tex_dirs]}         加载+缓存+全量清单(幂等, 未命中~1s)
//   fbx_list{path}                    清单(未缓存自动加载, 同上)
//   fbx_model{path,mesh[,max_tris][,verts][,out]}
//                                     单模型+材质+贴图+世界空间顶点流(8f/顶点)
//   fbx_anim{path,anim[,stride][,out]}
//                                     单动画+受影响模型+关键帧流(10f/节点/帧)
//   render{src:"fbx"|"particle",...}  渲染单模型 → FB指针/png_b64/PNG文件
//   buf_release{id}                   释放指针缓冲registry
//   fbx_release{path}                 释放场景缓存(同fbx.mesh_release)
// ============================================================================
#define _CRT_SECURE_NO_WARNINGS
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdint>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "stb_image_write.h"   // #1877: PNG编码(贴图导出/render png输出)

#include "fbx_math.h"
#include "fbx_model.h"
#include "fbx_scene_cache.h"     // 场景缓存共享(与fbx域mesh_groups同源)
#include "fbx_player.h"          // renderFbxSceneOffline (#1877 fbx渲染核心)
#include "gpu_scene/gpu_scene.h" // #1876 统一GPU渲染架构
#include "particle/particle_mesh.h"
#include "particle/particle_textures.h"
#include "particle/particle_registry.h"   // particleTypeTexBase
#include "particle/particle_ui.h"         // owner线程路由
#include "log.h"

namespace fccrpc {

// 供 debug_server.cpp /model_render HTTP端点共用(声明见下)
bool modelRenderRgba(const nlohmann::json& args, std::vector<uint8_t>& outRgba,
                     int& outW, int& outH, bool& outAlpha, std::string& err);
bool modelEncodePng(const uint8_t* rgbaPremul, int w, int h, bool withAlpha,
                    std::vector<uint8_t>& out);

namespace {
using nlohmann::json;

// ============================================================================
// 宽容JSON参数取值 (#1877修复: 崩溃根因根治)
// nlohmann 3.12.0 value<T>/get<T> 跨类型直接抛 type_error 302 (如字符串→int,
// number→bool, number→string), 而插件/lua/HTTP客户端传参形态不可控
// (lua数字可能编码成字符串"256", bool可能传1等)。网络API的参数解析必须
// 永不抛异常: 数字/布尔/全数字字符串互转, 其他类型/缺键返回默认值。
// ============================================================================
static bool jNumericStr(const std::string& s, double& out) {
    if (s.empty()) return false;
    char* endp = nullptr;
    double d = strtod(s.c_str(), &endp);
    if (!endp || endp != s.c_str() + s.size()) return false;
    out = d;
    return true;
}
// 元素版(直接作用于json值)
static double jDblE(const json& v, double def) {
    if (v.is_number()) return v.get<double>();
    if (v.is_boolean()) return v.get<bool>() ? 1.0 : 0.0;
    if (v.is_string()) {
        double d;
        if (jNumericStr(v.get<std::string>(), d)) return d;
    }
    return def;
}
static int64_t jIntE(const json& v, int64_t def) {
    if (v.is_number_integer()) return v.get<int64_t>();
    if (v.is_number_unsigned()) return (int64_t)v.get<uint64_t>();
    if (v.is_number_float())
        return (int64_t)llround(v.get<double>());
    if (v.is_boolean()) return v.get<bool>() ? 1 : 0;
    if (v.is_string()) {
        const std::string& s = v.get_ref<const std::string&>();
        if (!s.empty() && s.find_first_not_of("0123456789+-") ==
                              std::string::npos) {
            char* endp = nullptr;
            long long ll = strtoll(s.c_str(), &endp, 10);
            if (endp && endp == s.c_str() + s.size()) return (int64_t)ll;
        }
        double d;
        if (jNumericStr(s, d)) return (int64_t)llround(d);
    }
    return def;
}
static uint64_t jU64E(const json& v, uint64_t def) {
    if (v.is_number_unsigned()) return v.get<uint64_t>();
    if (v.is_number_integer()) {
        int64_t i = v.get<int64_t>();
        return i > 0 ? (uint64_t)i : 0;
    }
    if (v.is_number_float()) {
        double d = v.get<double>();
        return d > 0 ? (uint64_t)llround(d) : 0;
    }
    if (v.is_boolean()) return v.get<bool>() ? 1 : 0;
    if (v.is_string()) {
        double d;
        if (jNumericStr(v.get<std::string>(), d))
            return d > 0 ? (uint64_t)llround(d) : 0;
    }
    return def;
}
static bool jBoolE(const json& v, bool def) {
    if (v.is_boolean()) return v.get<bool>();
    if (v.is_number()) return v.get<double>() != 0.0;
    if (v.is_string()) {
        const std::string& s = v.get_ref<const std::string&>();
        if (s == "1" || s == "true" || s == "yes" || s == "on") return true;
        if (s == "0" || s == "false" || s == "no" || s == "off") return false;
        double d;
        if (jNumericStr(s, d)) return d != 0.0;
    }
    return def;
}
static std::string jStrE(const json& v, const char* def) {
    if (v.is_string()) return v.get<std::string>();
    return def ? std::string(def) : std::string();
}
// 键版(缺键/非对象→默认)
static double jDbl(const json& a, const char* k, double def) {
    if (!a.is_object()) return def;
    auto it = a.find(k);
    return it == a.end() ? def : jDblE(*it, def);
}
static int64_t jInt(const json& a, const char* k, int64_t def) {
    if (!a.is_object()) return def;
    auto it = a.find(k);
    return it == a.end() ? def : jIntE(*it, def);
}
static uint64_t jU64(const json& a, const char* k, uint64_t def) {
    if (!a.is_object()) return def;
    auto it = a.find(k);
    return it == a.end() ? def : jU64E(*it, def);
}
static bool jBool(const json& a, const char* k, bool def) {
    if (!a.is_object()) return def;
    auto it = a.find(k);
    return it == a.end() ? def : jBoolE(*it, def);
}
static std::string jStr(const json& a, const char* k, const char* def) {
    if (!a.is_object()) return def ? std::string(def) : std::string();
    auto it = a.find(k);
    return it == a.end() ? std::string(def ? def : "") : jStrE(*it, def);
}

// ============================================================================
// 小工具: base64 / PNG编码 / 指针缓冲registry
// ============================================================================
const char* kB64T =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static std::string b64Encode(const uint8_t* p, size_t n) {
    std::string b64;
    b64.reserve((n + 2) / 3 * 4);
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)p[i] << 16;
        if (i + 1 < n) v |= (uint32_t)p[i + 1] << 8;
        if (i + 2 < n) v |= p[i + 2];
        b64 += kB64T[(v >> 18) & 63];
        b64 += kB64T[(v >> 12) & 63];
        b64 += (i + 1 < n) ? kB64T[(v >> 6) & 63] : '=';
        b64 += (i + 2 < n) ? kB64T[v & 63] : '=';
    }
    return b64;
}

// ---- #1877 指针缓冲registry: id → bytes (LRU cap) ----
// 插件/lua指针直读期间缓冲保持存活; 显式 buf_release{id} 释放, 或LRU淘汰
// (保留最近 kBufMax 个)。贴图RGBA不进registry — 零拷贝直指场景缓存内
// FbxTexture.rgba(生命周期=场景缓存, fbx_release/重新load后失效, 响应内
// "lifetime":"scene_cache" 标注)。
constexpr size_t kBufMax = 8;
std::mutex g_bufMtx;
struct BufEntry { std::shared_ptr<std::vector<uint8_t>> data; uint64_t stamp; };
std::map<uint64_t, BufEntry> g_bufs;
uint64_t g_bufClock = 0, g_bufSeq = 0;

static uint64_t bufStore(std::vector<uint8_t>&& v) {
    std::lock_guard<std::mutex> lk(g_bufMtx);
    while (g_bufs.size() >= kBufMax) {          // LRU淘汰最旧
        uint64_t oldest = 0;
        uint64_t best = UINT64_MAX;
        for (auto& [id, e] : g_bufs)
            if (e.stamp < best) { best = e.stamp; oldest = id; }
        g_bufs.erase(oldest);
    }
    uint64_t id = ++g_bufSeq;
    g_bufs[id] = {std::make_shared<std::vector<uint8_t>>(std::move(v)),
                  ++g_bufClock};
    return id;
}
static std::shared_ptr<std::vector<uint8_t>> bufGet(uint64_t id) {
    std::lock_guard<std::mutex> lk(g_bufMtx);
    auto it = g_bufs.find(id);
    if (it == g_bufs.end()) return nullptr;
    it->second.stamp = ++g_bufClock;            // touch
    return it->second.data;
}
static bool bufRelease(uint64_t id) {
    std::lock_guard<std::mutex> lk(g_bufMtx);
    return g_bufs.erase(id) > 0;
}

// float流 → registry字节缓冲(一次拷贝)
static uint64_t bufStoreFloats(const std::vector<float>& f) {
    std::vector<uint8_t> b(f.size() * sizeof(float));
    if (!f.empty()) memcpy(b.data(), f.data(), b.size());
    return bufStore(std::move(b));
}

// JSON指针描述(地址=进程内堆地址, <2^48 double精确; LuaJIT ffi.cast直读)
static json ptrJson(const void* p, size_t bytes, uint64_t id,
                    const char* fmt) {
    json j;
    j["ptr"] = (uint64_t)(uintptr_t)p;
    j["size"] = bytes;
    j["id"] = id;
    j["fmt"] = fmt;
    return j;
}

// ============================================================================
// 参数解析: 相机 / PBR光照 (字段名与fbx域cam/pbr op一致)
// ============================================================================
// 数值序列: [a,b,c]数组(元素允许数字/数字字符串) / "a,b,c"字符串(GET query
// 形态: query→JSON只转纯数字, 含逗号值成string) → 最多n个float; 返回解析个数
static int jVecE(const json& v, float* out, int n) {
    if (v.is_array()) {
        int c = 0;
        for (; c < n && c < (int)v.size(); ++c)
            out[c] = (float)jDblE(v[c], 0.0);
        return c;
    }
    if (v.is_string()) {
        int c = 0;
        const char* p = v.get_ref<const std::string&>().c_str();
        char* endp = nullptr;
        for (; c < n && *p; ++c) {
            double d = strtod(p, &endp);
            if (endp == p) break;
            out[c] = (float)d;
            p = (*endp == ',') ? endp + 1 : endp;
        }
        return c;
    }
    return 0;
}

// {yaw?,pitch?,dist?,target?[3],fov?(度)} — dist<=0或缺省=自动取景;
// yaw/pitch弧度(默认0.7/0.32 与查看器缩略图同参)
static void parseCam(const json& a, gpuscene::OrbitCamera& cam,
                     bool& autoDist) {
    auto num = [&](const char* k) -> bool {
        return a.contains(k) && a[k].is_number();
    };
    if (num("yaw")) cam.yaw = (float)a["yaw"].get<double>();
    if (num("pitch")) cam.pitch = (float)a["pitch"].get<double>();
    autoDist = !num("dist") || a["dist"].get<double>() <= 0;
    if (!autoDist) cam.dist = (float)a["dist"].get<double>();
    if (num("fov")) cam.fovY = fbxm::radians((float)a["fov"].get<double>());
    if (a.contains("target")) {
        float t[3] = {cam.target[0], cam.target[1], cam.target[2]};
        if (jVecE(a["target"], t, 3) == 3) {
            cam.target[0] = t[0];
            cam.target[1] = t[1];
            cam.target[2] = t[2];
        }
    }
}

// 光照/PBR — 字段名与 fbx.pbr op 完全一致(增量覆盖, 未传保持默认)
static void parsePbr(const json& a, gpuscene::PbrParams& p) {
    auto getf = [&](const char* k, float cur) {
        return a.contains(k) && a[k].is_number() ? (float)a[k].get<double>()
                                                 : cur;
    };
    auto geti = [&](const char* k, int cur) {
        return a.contains(k) && a[k].is_number() ? a[k].get<int>() : cur;
    };
    auto getv3 = [&](const char* k, float cur[3]) {
        float v[3] = {cur[0], cur[1], cur[2]};
        if (jVecE(a.contains(k) ? a[k] : json(), v, 3) == 3) {
            cur[0] = v[0];
            cur[1] = v[1];
            cur[2] = v[2];
        }
    };
    // 光源: {light:[roll,pitch]}/"roll,pitch"(GET形态) 快捷 或
    // light_roll/light_pitch(度)
    {
        float lp[2] = {p.lightRoll, p.lightPitch};
        if (a.contains("light") && jVecE(a["light"], lp, 2) == 2) {
            p.lightRoll = lp[0];
            p.lightPitch = lp[1];
        }
    }
    p.lightRoll = getf("light_roll", p.lightRoll);
    p.lightPitch = getf("light_pitch", p.lightPitch);
    p.lightStr = getf("light_str", p.lightStr);
    getv3("env_ambient", p.envAmbient);
    p.envAmbientCoef = getf("env_ambient_coef", p.envAmbientCoef);
    getv3("aniso_color", p.anisoColor);
    p.anisoStrength = getf("aniso_strength", p.anisoStrength);
    p.useNormalMap = geti("normal_map", p.useNormalMap);
    p.normalStrength = getf("normal_strength", p.normalStrength);
    p.normalFreq = getf("normal_freq", p.normalFreq);
    p.rippleOn = geti("ripple", p.rippleOn);
    p.rippleAmp = getf("ripple_amp", p.rippleAmp);
    p.rippleScale = getf("ripple_scale", p.rippleScale);
    p.metallic = getf("metallic", p.metallic);
    p.specScale = getf("spec_scale", p.specScale);
    p.alphaCutoff = getf("alpha_cutoff", p.alphaCutoff);
    p.uvWrapU = geti("uv_wrap_u", p.uvWrapU);   // 0=REPEAT(band UV fract语义)
    p.uvWrapV = geti("uv_wrap_v", p.uvWrapV);
}

static uint32_t parseClear(const json& a) {
    if (a.contains("clear_argb") && a["clear_argb"].is_number())
        return (uint32_t)a["clear_argb"].get<double>();
    if (a.contains("clear")) {
        const json& c = a["clear"];
        // [r,g,b(,a)] 数组 / "r,g,b(,a)" 字符串(GET query形态) / 数字=argb
        if (c.is_array() && c.size() >= 3 && c[0].is_number()) {
            uint8_t r = (uint8_t)jIntE(c[0], 0);
            uint8_t g = (uint8_t)jIntE(c[1], 0);
            uint8_t b = (uint8_t)jIntE(c[2], 0);
            uint8_t al = c.size() >= 4 ? (uint8_t)jIntE(c[3], 255) : 255;
            return ((uint32_t)al << 24) | ((uint32_t)r << 16) |
                   ((uint32_t)g << 8) | b;
        }
        if (c.is_string()) {
            int v[4] = {0, 0, 0, 255};
            int n = 0;
            const char* p = c.get_ref<const std::string&>().c_str();
            char* endp = nullptr;
            for (; n < 4 && *p; ++n) {
                long l = strtol(p, &endp, 10);
                if (endp == p) break;
                v[n] = (int)l;
                p = (*endp == ',') ? endp + 1 : endp;
            }
            if (n >= 3)
                return ((uint32_t)v[3] << 24) | ((uint32_t)v[0] << 16) |
                       ((uint32_t)v[1] << 8) | (uint32_t)v[2];
        }
        if (c.is_number())
            return (uint32_t)c.get<double>();
    }
    return 0xFF000000u;   // 默认黑底不透明
}

// ============================================================================
// 场景清单 (fbx_load / fbx_list 共用)
// ============================================================================
static json sceneListing(const fbx::FbxSceneData& s, bool cached) {
    json out;
    out["ok"] = true;
    out["cached"] = cached;
    {
        json st;
        int bones = 0;
        for (const auto& n : s.nodes) bones += n.isBone ? 1 : 0;
        st["meshes"] = (int)s.meshes.size();
        st["nodes"] = (int)s.nodes.size();
        st["bones"] = bones;
        st["materials"] = (int)s.materials.size();
        st["textures"] = (int)s.textures.size();
        st["anims"] = (int)s.animations.size();
        st["tris"] = (uint64_t)s.totalTriangles;
        st["verts"] = (uint64_t)s.totalVertices;
        out["stats"] = std::move(st);
    }
    json meshes = json::array();
    for (size_t i = 0; i < s.meshes.size(); ++i) {
        const auto& m = s.meshes[i];
        float bxn = 1e30f, byn = 1e30f, bzn = 1e30f;
        float bxx = -1e30f, byx = -1e30f, bzx = -1e30f;
        float uMin = 0, uMax = 0, vMin = 0, vMax = 0;
        if (!m.px.empty()) {
            for (size_t vi = 0; vi + 2 < m.px.size(); vi += 3) {
                fbxm::Vec3 p = fbxm::mat4TransformPoint(
                    m.geometryToWorld, {m.px[vi], m.py[vi], m.pz[vi]});
                bxn = std::min(bxn, p.x); bxx = std::max(bxx, p.x);
                byn = std::min(byn, p.y); byx = std::max(byx, p.y);
                bzn = std::min(bzn, p.z); bzx = std::max(bzx, p.z);
            }
        }
        if (!m.u.empty()) {
            uMin = uMax = m.u[0];
            for (float x : m.u) { uMin = std::min(uMin, x); uMax = std::max(uMax, x); }
        }
        if (!m.v.empty()) {
            vMin = vMax = m.v[0];
            for (float x : m.v) { vMin = std::min(vMin, x); vMax = std::max(vMax, x); }
        }
        json g;
        g["idx"] = (int)i;
        g["name"] = (m.node >= 0 && m.node < (int)s.nodes.size())
                        ? s.nodes[m.node].name : std::string();
        g["node"] = m.node;
        g["material"] = m.material;
        g["skinned"] = m.skinned;
        g["weighted"] = m.skinned && !m.boneIdx.empty();
        g["nverts"] = (uint64_t)m.vertexCount;
        g["tris"] = (uint64_t)(m.vertexCount / 3);
        g["bounds"] = {bxn, byn, bzn, bxx, byx, bzx};
        g["u"] = {uMin, uMax};
        g["v"] = {vMin, vMax};
        meshes.push_back(std::move(g));
    }
    out["meshes"] = std::move(meshes);
    json anims = json::array();
    for (size_t i = 0; i < s.animations.size(); ++i) {
        const auto& c = s.animations[i];
        anims.push_back({{"idx", (int)i},
                         {"name", c.name},
                         {"duration", c.duration},
                         {"fps", c.fps},
                         {"frames", c.frameCount}});
    }
    out["anims"] = std::move(anims);
    json mats = json::array();
    for (size_t i = 0; i < s.materials.size(); ++i) {
        const auto& mt = s.materials[i];
        mats.push_back({{"idx", (int)i},
                        {"base_color", {mt.baseColor[0], mt.baseColor[1],
                                        mt.baseColor[2], mt.baseColor[3]}},
                        {"roughness", mt.roughness},
                        {"texture", mt.texture}});
    }
    out["materials"] = std::move(mats);
    json texs = json::array();
    for (size_t i = 0; i < s.textures.size(); ++i) {
        const auto& t = s.textures[i];
        texs.push_back({{"idx", (int)i}, {"name", t.name},
                        {"w", t.w}, {"h", t.h}, {"has_alpha", t.hasAlpha}});
    }
    out["textures"] = std::move(texs);
    return out;
}

// ============================================================================
// 动画分析: 动画节点检测(任意帧local TRS≠bind) + 受影响mesh
// ============================================================================
struct AnimInfo {
    std::vector<int> animatedNodes;   // 节点表索引(升序)
};

static void analyzeAnim(const fbx::FbxSceneData& s, int animIdx,
                        AnimInfo& info) {
    info.animatedNodes.clear();
    const fbx::FbxAnimClip& c = s.animations[animIdx];
    const int N = (int)s.nodes.size();
    const int F = c.frameCount;
    const float eps = 1e-4f;
    for (int n = 0; n < N; ++n) {
        const auto& node = s.nodes[n];
        bool animated = false;
        for (int f = 0; f < F && !animated; ++f) {
            size_t k = (size_t)f * N + n;
            if (std::fabs(c.tX[k] - node.bindPos.x) > eps ||
                std::fabs(c.tY[k] - node.bindPos.y) > eps ||
                std::fabs(c.tZ[k] - node.bindPos.z) > eps ||
                std::fabs(c.sX[k] - node.bindScale.x) > eps ||
                std::fabs(c.sY[k] - node.bindScale.y) > eps ||
                std::fabs(c.sZ[k] - node.bindScale.z) > eps) {
                animated = true;
                break;
            }
            // 四元数双覆盖: q与-q同旋转, 两态都判非动画才算静止
            float dx = std::fabs(c.qX[k] - node.bindRot.x);
            float dy = std::fabs(c.qY[k] - node.bindRot.y);
            float dz = std::fabs(c.qZ[k] - node.bindRot.z);
            float dw = std::fabs(c.qW[k] - node.bindRot.w);
            float dmax = std::max(std::max(dx, dy), std::max(dz, dw));
            if (dmax > eps && dmax < 2.0f - eps) animated = true;
        }
        if (animated) info.animatedNodes.push_back(n);
    }
}

// mesh是否受动画影响: 真蒙皮=任一骨骼animated; 否则=mesh.node或祖先animated
static bool meshAffected(const fbx::FbxSceneData& s, const fbx::FbxMesh& m,
                         const std::vector<char>& animated) {
    if (m.skinned && !m.boneIdx.empty()) {
        for (uint16_t b : m.boneIdx)
            if (b < animated.size() && animated[b]) return true;
        return false;
    }
    for (int n = m.node; n >= 0; n = s.nodes[n].parent)
        if (animated[n]) return true;
    return false;
}

// ============================================================================
// 粒子模型获取(owner线程路由) — mesh变体子流 + atlas槽像素(垂直翻转)
// ============================================================================
// 返回的verts8: 变体展开顶点子流(8f/顶点, UV band原样保留 — gpuscene
// REPEAT wrap下fract(u)采样与粒子VS语义一致)。
// 垂直翻转原因: 粒子atlas上传不翻转(GL t=0=CPU row0=图像顶) 而gpuscene
// BuildTexture上传翻转(v=1=buffer row0) → 翻转槽像素后两条链采样语义一致。
struct ParticleModelOut {
    std::vector<float> verts8;
    std::map<int, std::vector<uint8_t>> slotTex;  // slot → 已翻转rgba
    std::map<int, std::pair<int, int>> slotDim;   // slot → (w,h)
    int mvidx = 0;                                // 实际mesh变体号(钳位后)
};

// 鱼(type6)物种静态体型morph — 与vs_particle_mesh kFishScale同表
static const float kFishScale[10][3] = {
    {1.00f, 1.00f, 0.72f}, {1.05f, 1.00f, 1.65f}, {1.45f, 1.15f, 1.42f},
    {1.45f, 1.15f, 1.42f}, {0.92f, 1.05f, 1.85f}, {1.00f, 1.00f, 0.72f},
    {1.05f, 1.00f, 1.65f}, {1.45f, 1.15f, 1.42f}, {0.92f, 1.05f, 1.85f},
    {0.92f, 1.05f, 1.85f}};

template <typename T>
static T onOwnerSync(std::function<T()> f, T failVal) {
    if (particles::onParticleOwnerThread() || !particles::particleRouteActive())
        return f();
    std::promise<T> pr;
    auto fut = pr.get_future();
    particles::particleRunOnOwner([&pr, &f] { pr.set_value(f()); });
    return fut.get();
}

// owner线程job体: 拷贝mesh变体子流 + 指定slot集合像素
static bool acquireParticleOnOwner(int type, int variant,
                                   const std::vector<int>& slots,
                                   ParticleModelOut& out) {
    if (!particles::g_particleMeshes) return false;
    const particles::ParticleMesh& pm = particles::g_particleMeshes->getMesh(type);
    if (!pm.valid()) return false;

    // 展开索引流(与setMeshData上传展开完全同构; #1873: type内全局uint32索引)
    std::vector<const particles::MeshVertex*> flat;
    flat.reserve(pm.indices.size());
    if (!pm.indices.empty()) {
        for (uint32_t idx : pm.indices)
            if (idx < pm.vertices.size()) flat.push_back(&pm.vertices[idx]);
    } else {
        for (const auto& v : pm.vertices) flat.push_back(&v);
    }
    if (flat.empty() || (flat.size() % 3) != 0) return false;

    // 变体子流范围(表模式: variantOffsets; 无表: 全流)
    size_t v0 = 0, v1 = flat.size();
    if (pm.variantOffsets.size() >= 2) {
        int nVar = (int)pm.variantOffsets.size() - 1;
        int mv = variant < nVar ? variant : nVar - 1;   // VS mvidx钳位语义
        if (mv < 0) mv = 0;
        v0 = (size_t)pm.variantOffsets[mv];
        v1 = (size_t)pm.variantOffsets[mv + 1];
        out.mvidx = mv;
    }
    if (v1 <= v0 || v1 > flat.size()) return false;

    // 鱼(type6)物种morph索引 — 必须与 vs_particle_mesh.glsl 的 fsv 语义一致:
    // VS: fsv = clamp(渲染texIdx - 62, 0, 9) → 动态变体10-15(texIdx167-172) 恒9。
    // 旧 variant%10 对变体≥10取错项(模型体型与GPU渲染不一致 — 验证链失真根因)。
    int fsv = 0;
    if (type == 6) {
        int base = particles::particleTypeTexBase(6);
        int slot = particles::variantAtlasSlot(base, variant);
        fsv = slot - base;
        if (fsv < 0) fsv = 0;
        if (fsv > 9) fsv = 9;
    }
    const float* fs = (type == 6) ? kFishScale[fsv] : nullptr;
    out.verts8.clear();
    out.verts8.reserve((v1 - v0) * 8);
    for (size_t i = v0; i < v1; ++i) {
        const auto& v = *flat[i];
        float x = v.x, y = v.y, z = v.z;
        float nx = v.nx, ny = v.ny, nz = v.nz;
        if (fs) {   // 鱼物种morph: 位置缩放+法线逆缩放归一
            x *= fs[0]; y *= fs[1]; z *= fs[2];
            nx /= fs[0]; ny /= fs[1]; nz /= fs[2];
            float l = std::sqrt(nx * nx + ny * ny + nz * nz);
            if (l > 1e-9f) { nx /= l; ny /= l; nz /= l; }
        }
        out.verts8.insert(out.verts8.end(), {x, y, z, v.u, v.v, nx, ny, nz});
    }

    // slot像素(未生成→同步生成; CPU镜像拷贝+垂直翻转)
    // #1873: 顶点UV在set_mesh_fbx已按uvTile解码(v'∈[0,1], 图像行=v'×H);
    // atlas槽=素材原始行序直传(row0=图顶)。此处翻转后交gpuscene, 与其
    // BuildTexture上传翻转相互抵消 → 光栅采样v'=buf行直映射=图像行,
    // 与粒子GPU链(FS直接采样atlas槽)逐行一致。勿删此翻转(单翻转=上下瓦
    // 片互换=身体采鳍, #8766实证)。
    if (particles::g_particleTextures) {
        for (int slot : slots) {
            if (slot < 0 || slot >= particles::TEX_SLOT_CAPACITY) continue;
            if (!particles::g_particleTextures->slotGenerated(slot))
                particles::g_particleTextures->ensureSlotsSync(slot, 1);
            int w = 0, h = 0, stride = 0;
            const uint8_t* px =
                particles::g_particleTextures->getSlotPixels(slot, w, h, stride);
            if (!px || w <= 0 || h <= 0) continue;
            std::vector<uint8_t> buf((size_t)w * h * 4);
            for (int r = 0; r < h; ++r)   // 垂直翻转: 输出row0=源末行
                memcpy(&buf[(size_t)(h - 1 - r) * w * 4],
                       px + (size_t)r * stride * 4, (size_t)w * 4);
            out.slotTex[slot] = std::move(buf);
            out.slotDim[slot] = {w, h};
        }
    }
    return !out.verts8.empty();
}

// 粒子模型band→贴图slot映射(与fs_particle_mesh采样语义对齐):
//   默认: 全部band → variantAtlasSlot(base, variant)
//   昆虫(16) isv∈{1,2,3}: 前翅band0→160/162/164 后翅band1→159/161/163
//                          (内嵌PNG槽), 身体band≥2无贴图(FS程序化)
//   鸟(5): 翅band[0,2)→base+variant且u'=u*0.5(VS wingFu=utag*0.5);
//          尾/头/身band≥2无贴图(FS程序化)
// 返回false=该band无贴图(白色材质)。uOut=重映射后的u。
static bool bandSlot(int type, int variant, int band, float u, float& uOut,
                     int& slotOut) {
    uOut = u;
    if (type == 16 && (variant == 1 || variant == 2 || variant == 3)) {
        static const int kHind[3] = {159, 161, 163};
        static const int kFore[3] = {160, 162, 164};
        if (band == 0) { slotOut = kFore[variant - 1]; return true; }
        if (band == 1) { slotOut = kHind[variant - 1]; return true; }
        return false;   // 身体程序化
    }
    if (type == 5) {
        if (band < 2) {   // 翅(内+外段共贴[0,1)域)
            uOut = u * 0.5f;
            slotOut = particles::particleTypeTexBase(5) + variant;
            return true;
        }
        return false;     // 尾/头/身程序化
    }
    int base = particles::particleTypeTexBase(type);
    if (base < 0) return false;
    slotOut = particles::variantAtlasSlot(base, variant);
    return true;
}

// ============================================================================
// 粒子模型渲染(desc装配+绘制) — 与fbx同一gpuscene管线
// ============================================================================
static bool renderParticleModel(const json& args, int outW, int outH,
                                uint32_t clearColor,
                                const gpuscene::OrbitCamera& cam, bool camAuto,
                                const gpuscene::PbrParams& pbr,
                                std::vector<uint32_t>& outPixels,
                                gpuscene::OrbitCamera& camUsed,
                                std::string& err) {
    outPixels.clear();
    int type = (int)jInt(args, "type", -1);
    int variant = (int)jInt(args, "variant", 0);
    // #8700: 上限数据驱动 — 动态注册类型(register_type, id≥Count)合法,
    // 变体域=registry容量(内置16/动态register_type容量)
    if (type < 0 || type >= particles::kMaxParticleTypes) {
        err = "render: invalid particle type (0..kMaxParticleTypes-1)";
        return false;
    }
    int varCap = particles::ParticleRegistry::instance().variantCapacityOf(type);
    if (variant < 0 || variant >= varCap) {
        err = "render: invalid variant (0.." + std::to_string(varCap - 1) + ")";
        return false;
    }
    if (!particles::particleRouteActive()) {
        err = "render: particle owner route not active yet (retry)";
        return false;
    }
    // 需要的slot集合(按band枚举可能值)
    std::vector<int> slots;
    {
        for (int band = 0; band < 4; ++band) {
            float uo; int slot;
            if (bandSlot(type, variant, band, (float)band + 0.5f, uo, slot))
                slots.push_back(slot);
        }
    }
    ParticleModelOut pm;
    bool got = onOwnerSync<bool>(
        [&] { return acquireParticleOnOwner(type, variant, slots, pm); }, false);
    if (!got) {
        err = "render: particle mesh not available (type has no mesh / not ready)";
        return false;
    }
    if (!gpuscene::ensureService()) {
        err = "render: GPU scene service unavailable";
        return false;
    }

    // band分组顶点(不同band→不同材质/贴图; 三角形不跨band — 生成器保证)
    struct BandRec {
        std::vector<float> verts;
        int slot = -3;          // -3=未定 -2=已定待填 -1=无贴图 >=0=slot
    };
    std::map<int, BandRec> bands;   // band → rec
    float bxn = 1e30f, byn = 1e30f, bzn = 1e30f;
    float bxx = -1e30f, byx = -1e30f, bzx = -1e30f;
    const size_t nT = pm.verts8.size() / 8 / 3;
    for (size_t t = 0; t < nT; ++t) {
        const float* tri = &pm.verts8[t * 24];
        int band = (int)std::floor(tri[3]);          // 首顶点u的band
        if (band < 0) band = 0;
        BandRec& rec = bands[band];
        for (int k = 0; k < 3; ++k) {
            const float* v = tri + k * 8;
            float uo = v[3];
            int slot = -1;
            bool has = bandSlot(type, variant, band, v[3], uo, slot);
            if (!has) slot = -1;
            if (rec.slot == -3) rec.slot = slot;      // 本band首顶点定slot
            else if (rec.slot != slot) rec.slot = -2; // 混杂(理论不发生)→白
            rec.verts.insert(rec.verts.end(),
                             {v[0], v[1], v[2], uo, v[4], v[5], v[6], v[7]});
            bxn = std::min(bxn, v[0]); bxx = std::max(bxx, v[0]);
            byn = std::min(byn, v[1]); byx = std::max(byx, v[1]);
            bzn = std::min(bzn, v[2]); bzx = std::max(bzx, v[2]);
        }
    }

    if (bands.empty()) {
        err = "render: empty particle mesh";
        return false;
    }

    // BuildDesc装配
    gpuscene::BuildDesc desc;
    std::vector<float> allVerts;
    std::vector<gpuscene::BuildTexture> texs;
    std::map<int, int> slotToTexIdx;                  // slot → 纹理表索引
    for (auto& [band, rec] : bands) {
        if (rec.slot >= 0 && pm.slotTex.count(rec.slot)) {
            if (!slotToTexIdx.count(rec.slot)) {
                auto& dim = pm.slotDim[rec.slot];
                gpuscene::BuildTexture bt;
                bt.w = dim.first;
                bt.h = dim.second;
                bt.rgba = reinterpret_cast<const uint32_t*>(
                    pm.slotTex[rec.slot].data());
                bt.mipOffsets = nullptr;
                bt.mipCount = 1;
                slotToTexIdx[rec.slot] = (int)texs.size();
                texs.push_back(bt);
            }
        } else {
            rec.slot = -1;   // 像素不可用→白色
        }
    }
    struct SubRec { size_t off, cnt; int tex; fbxm::Vec3 c; bool trans; };
    std::vector<SubRec> opaque, transparent;
    size_t off = 0;
    for (auto& [band, rec] : bands) {
        // 透明判定: 贴图含alpha<250像素扫描(与fbx buildGpuDesc tex->hasAlpha
        // 同判据); 无贴图=不透明
        bool trans = false;
        if (rec.slot >= 0 && pm.slotTex.count(rec.slot)) {
            auto& buf = pm.slotTex[rec.slot];
            for (size_t i = 3; i < buf.size(); i += 4)
                if (buf[i] < 250) { trans = true; break; }
        }
        double cx = 0, cy = 0, cz = 0;
        for (size_t i = 0; i < rec.verts.size() / 8; ++i) {
            cx += rec.verts[i * 8]; cy += rec.verts[i * 8 + 1];
            cz += rec.verts[i * 8 + 2];
        }
        size_t nv = rec.verts.size() / 8;
        SubRec sr{off, nv,
                  rec.slot >= 0 ? slotToTexIdx[rec.slot] : -1,
                  nv ? fbxm::Vec3{(float)(cx / nv), (float)(cy / nv),
                                 (float)(cz / nv)}
                     : fbxm::Vec3{},
                  trans};
        (trans ? transparent : opaque).push_back(sr);
        allVerts.insert(allVerts.end(), rec.verts.begin(), rec.verts.end());
        off += nv;
    }
    desc.verts8 = allVerts.data();
    desc.vertexCount = (int)(allVerts.size() / 8);
    desc.skin8 = nullptr;      // 全部slot0权重(1,0,0,0)=identity蒙皮
    // 材质表: 每个不同texIdx一个白色材质
    std::vector<gpuscene::BuildMaterial> mats;
    auto matFor = [&](int tex) -> int {
        for (size_t i = 0; i < mats.size(); ++i)
            if (mats[i].texture == tex) return (int)i;
        gpuscene::BuildMaterial bm;
        bm.baseColor[0] = bm.baseColor[1] = bm.baseColor[2] = 1.0f;
        bm.baseColor[3] = 1.0f;
        bm.roughness = 0.75f;
        bm.texture = tex;
        mats.push_back(bm);
        return (int)mats.size() - 1;
    };
    desc.opaqueCount = (int)opaque.size();
    for (bool transPass : {false, true}) {
        for (const auto& sr : transPass ? transparent : opaque) {
            gpuscene::BuildSubMesh b;
            b.vertexOffset = (int)sr.off;
            b.vertexCount = (int)sr.cnt;
            b.material = matFor(sr.tex);
            b.centroid[0] = sr.c.x; b.centroid[1] = sr.c.y;
            b.centroid[2] = sr.c.z;
            b.transparent = sr.trans;
            desc.submeshes.push_back(b);
        }
    }
    desc.materials = mats;
    desc.textures = texs;
    // 包围(几何AABB)
    fbxm::Vec3 c{0.5f * (bxn + bxx), 0.5f * (byn + byx), 0.5f * (bzn + bzx)};
    float rad = 0.5f * std::sqrt((bxx - bxn) * (bxx - bxn) +
                                 (byx - byn) * (byx - byn) +
                                 (bzx - bzn) * (bzx - bzn));
    desc.boundsCenter[0] = c.x; desc.boundsCenter[1] = c.y;
    desc.boundsCenter[2] = c.z;
    desc.boundsRadius = std::max(rad, 0.01f);

    // 相机(自动取景: 宽高双拟合+1.18余量, 与查看器同参)
    camUsed = cam;
    if (camAuto) {
        camUsed.target[0] = c.x; camUsed.target[1] = c.y;
        camUsed.target[2] = c.z;
        const float halfH = 0.5f * std::max(byx - byn, 0.02f);
        const float halfW = 0.5f * std::max(std::max(bxx - bxn, bzx - bzn), 0.02f);
        const float aspect = (float)outW / (float)outH;
        const float tanY = std::tan(camUsed.fovY * 0.5f);
        const float tanX = tanY * aspect;
        camUsed.dist = std::max(halfH / tanY, halfW / tanX) * 1.18f;
    }

    // 绘制(GL线程; SceneGpu建/毁均在GL线程内)
    outPixels.assign((size_t)outW * outH, 0);
    float identity[16];
    fbxm::Mat4 I = fbxm::mat4Identity();
    memcpy(identity, I.m, sizeof(identity));
    auto gpu = std::make_unique<gpuscene::SceneGpu>();
    gpuscene::RenderStats st;
    bool ok = gpuscene::servicePostWait([&]() {
        if (!gpu->build(desc)) { gpu->destroy(); return; }
        gpu->drawFrame(identity, 1, camUsed, pbr, clearColor, outW, outH,
                       outPixels.data(), 0, &st);
        gpu->destroy();
    }, 15000);
    if (!ok) err = "render: GPU draw failed/timeout";
    return ok;
}

} // anonymous namespace

// ============================================================================
// 公开核心: /model_render HTTP端点共用 (渲染 → RGBA + PNG编码)
// ============================================================================
bool modelRenderRgba(const nlohmann::json& args, std::vector<uint8_t>& outRgba,
                     int& outW, int& outH, bool& outAlpha, std::string& err) {
    outRgba.clear();
    outW = outH = 0;
    outAlpha = false;
    std::string src = jStr(args, "src", "");
    if (src.empty()) src = jStr(args, "source", "");
    int w = (int)jInt(args, "w", 512);
    int h = (int)jInt(args, "h", 512);
    if (w < 8) w = 8;
    if (h < 8) h = 8;
    if (w > 2048) w = 2048;
    if (h > 2048) h = 2048;
    uint32_t clear = parseClear(args);
    gpuscene::OrbitCamera cam;
    bool camAuto = true;
    parseCam(args, cam, camAuto);
    gpuscene::PbrParams pbr;
    parsePbr(args, pbr);

    std::vector<uint32_t> px;
    gpuscene::OrbitCamera camUsed;
    bool ok = false;
    if (src == "particle") {
        ok = renderParticleModel(args, w, h, clear, cam, camAuto, pbr, px,
                                 camUsed, err);
    } else {
        if (src.empty()) src = "fbx";
        if (src != "fbx") {
            err = "render: unknown src '" + src + "' (fbx|particle)";
            return false;
        }
        std::string path = jStr(args, "path", "");
        std::vector<std::string> texDirs;
        // tex_dirs: 数组[多目录] 或 单目录字符串(GET query形态, #1877)
        if (args.contains("tex_dirs") && args["tex_dirs"].is_array()) {
            for (const auto& d : args["tex_dirs"])
                if (d.is_string()) texDirs.push_back(d.get<std::string>());
        } else {
            std::string td = jStr(args, "tex_dirs", "");
            if (!td.empty()) texDirs.push_back(td);
        }
        auto scene = fbxSceneCacheLoad(path, err,
                                       texDirs.empty() ? nullptr : &texDirs);
        if (!scene) {
            err = "render: " + err;
            return false;
        }
        int mesh = (int)jInt(args, "mesh", -1);
        int anim = (int)jInt(args, "anim", -1);
        double t = jDbl(args, "t", 0.0);
        ok = renderFbxSceneOffline(*scene, mesh, anim, t, cam, camAuto, pbr,
                                   clear, w, h, px, &camUsed);
        if (!ok) err = "render: GPU draw failed/timeout (or empty scene)";
    }
    if (!ok) return false;

    outW = w;
    outH = h;
    outAlpha = ((clear >> 24) & 0xFF) != 255;
    outRgba.resize(px.size() * 4);
    if (!px.empty()) memcpy(outRgba.data(), px.data(), outRgba.size());
    return true;
}

// PNG编码: 预乘RGBA → withAlpha? 4通道PNG(非预乘化) : RGB24(丢弃alpha)
bool modelEncodePng(const uint8_t* rgbaPremul, int w, int h, bool withAlpha,
                    std::vector<uint8_t>& out) {
    out.clear();
    auto cb = [](void* ctx, void* data, int size) {
        auto* v = static_cast<std::vector<uint8_t>*>(ctx);
        const uint8_t* p = static_cast<const uint8_t*>(data);
        v->insert(v->end(), p, p + size);
    };
    if (withAlpha) {
        std::vector<uint8_t> straight((size_t)w * h * 4);
        for (size_t i = 0, n = (size_t)w * h; i < n; ++i) {
            uint8_t a = rgbaPremul[i * 4 + 3];
            straight[i * 4 + 3] = a;
            if (a == 0) {
                straight[i * 4] = straight[i * 4 + 1] = straight[i * 4 + 2] = 0;
            } else if (a == 255) {
                straight[i * 4] = rgbaPremul[i * 4];
                straight[i * 4 + 1] = rgbaPremul[i * 4 + 1];
                straight[i * 4 + 2] = rgbaPremul[i * 4 + 2];
            } else {   // 非预乘: rgb/a
                straight[i * 4] =
                    (uint8_t)std::min(255, rgbaPremul[i * 4] * 255 / a);
                straight[i * 4 + 1] =
                    (uint8_t)std::min(255, rgbaPremul[i * 4 + 1] * 255 / a);
                straight[i * 4 + 2] =
                    (uint8_t)std::min(255, rgbaPremul[i * 4 + 2] * 255 / a);
            }
        }
        if (!stbi_write_png_to_func(cb, &out, w, h, 4, straight.data(), w * 4))
            return false;
    } else {
        std::vector<uint8_t> rgb((size_t)w * h * 3);
        for (size_t i = 0, n = (size_t)w * h; i < n; ++i) {
            rgb[i * 3] = rgbaPremul[i * 4];
            rgb[i * 3 + 1] = rgbaPremul[i * 4 + 1];
            rgb[i * 3 + 2] = rgbaPremul[i * 4 + 2];
        }
        if (!stbi_write_png_to_func(cb, &out, w, h, 3, rgb.data(), w * 3))
            return false;
    }
    return !out.empty();
}

// ============================================================================
// rpc 域分发: model
// ============================================================================
bool rpcModel(const char* op, const nlohmann::json& args, nlohmann::json& out) {
    // ---- ①加载fbx / ②清单 ----
    if (!strcmp(op, "fbx_load") || !strcmp(op, "fbx_list")) {
        std::string path = jStr(args, "path", "");
        if (path.empty()) {
            out["error"] = std::string(op) + ": missing path";
            return true;
        }
        std::vector<std::string> texDirs;
        // tex_dirs: 数组[多目录] 或 单目录字符串(GET query形态, #1877)
        if (args.contains("tex_dirs") && args["tex_dirs"].is_array()) {
            for (const auto& d : args["tex_dirs"])
                if (d.is_string()) texDirs.push_back(d.get<std::string>());
        } else {
            std::string td = jStr(args, "tex_dirs", "");
            if (!td.empty()) texDirs.push_back(td);
        }
        bool cached = fbxSceneCacheGet(path) != nullptr;
        std::string err;
        auto scene = fbxSceneCacheLoad(path, err,
                                       texDirs.empty() ? nullptr : &texDirs);
        if (!scene) {
            out["error"] = std::string(op) + ": " + err;
            return true;
        }
        out = sceneListing(*scene, cached);
        out["path"] = path;
        return true;
    }
    // ---- ③单模型(含材质贴图) ----
    if (!strcmp(op, "fbx_model")) {
        std::string path = jStr(args, "path", "");
        int mesh = (int)jInt(args, "mesh", -1);
        int maxTris = (int)jInt(args, "max_tris", 0);
        bool wantVerts = jBool(args, "verts", true);
        bool asB64 = jStr(args, "out", "ptr") == std::string("b64");
        auto scene = fbxSceneCacheGet(path);
        if (!scene) {
            out["error"] = "fbx_model: no cached scene (fbx_load first)";
            return true;
        }
        if (mesh < 0 || mesh >= (int)scene->meshes.size()) {
            out["error"] = "fbx_model: bad mesh idx";
            return true;
        }
        const auto& m = scene->meshes[mesh];
        out["ok"] = true;
        out["mesh"] = mesh;
        out["name"] = (m.node >= 0 && m.node < (int)scene->nodes.size())
                          ? scene->nodes[m.node].name : std::string();
        out["node"] = m.node;
        out["nverts"] = (uint64_t)m.vertexCount;
        out["tris"] = (uint64_t)(m.vertexCount / 3);
        out["skinned"] = m.skinned;
        bool weighted = m.skinned && !m.boneIdx.empty();
        out["weighted"] = weighted;
        if (weighted) {   // 用骨集合(去重升序)
            std::vector<int> bones;
            for (uint16_t b : m.boneIdx) {
                if (std::find(bones.begin(), bones.end(), (int)b) == bones.end())
                    bones.push_back(b);
            }
            std::sort(bones.begin(), bones.end());
            json arr = json::array();
            for (int b : bones)
                arr.push_back({{"node", b},
                               {"name", b < (int)scene->nodes.size()
                                             ? scene->nodes[b].name
                                             : std::string()}});
            out["bones"] = std::move(arr);
        }
        // 世界AABB
        {
            float bxn = 1e30f, byn = 1e30f, bzn = 1e30f;
            float bxx = -1e30f, byx = -1e30f, bzx = -1e30f;
            for (size_t vi = 0; vi + 2 < m.px.size(); vi += 3) {
                fbxm::Vec3 p = fbxm::mat4TransformPoint(
                    m.geometryToWorld, {m.px[vi], m.py[vi], m.pz[vi]});
                bxn = std::min(bxn, p.x); bxx = std::max(bxx, p.x);
                byn = std::min(byn, p.y); byx = std::max(byx, p.y);
                bzn = std::min(bzn, p.z); bzx = std::max(bzx, p.z);
            }
            out["bounds"] = {bxn, byn, bzn, bxx, byx, bzx};
        }
        // 材质+贴图
        if (m.material >= 0 && m.material < (int)scene->materials.size()) {
            const auto& mt = scene->materials[m.material];
            json mj;
            mj["idx"] = m.material;
            mj["base_color"] = {mt.baseColor[0], mt.baseColor[1],
                                mt.baseColor[2], mt.baseColor[3]};
            mj["roughness"] = mt.roughness;
            if (mt.texture >= 0 && mt.texture < (int)scene->textures.size()) {
                const auto& tx = scene->textures[mt.texture];
                mj["texture"] = {{"idx", mt.texture}, {"name", tx.name},
                                 {"w", tx.w}, {"h", tx.h},
                                 {"has_alpha", tx.hasAlpha}};
                if (asB64) {
                    // RGBA(mip0) → PNG b64 (FbxTexture为直通alpha)
                    std::vector<uint8_t> png;
                    if (modelEncodePng((const uint8_t*)tx.rgba.data(), tx.w,
                                       tx.h, tx.hasAlpha, png))
                        out["texture_png_b64"] = b64Encode(png.data(), png.size());
                    else
                        out["texture_png_b64"] = nullptr;
                } else {
                    // 零拷贝: 直指场景缓存内mip0(顶行在前, 直通alpha)
                    // ⚠ 生命周期=场景缓存(fbx_release/重新load后失效)
                    json tj;
                    tj["ptr"] = (uint64_t)(uintptr_t)tx.rgba.data();
                    tj["size"] = (uint64_t)tx.rgba.size() * 4;
                    tj["w"] = tx.w;
                    tj["h"] = tx.h;
                    tj["fmt"] = "rgba8";
                    tj["lifetime"] = "scene_cache";
                    out["texture_data"] = std::move(tj);
                }
            } else {
                mj["texture"] = nullptr;
            }
            out["material"] = std::move(mj);
        }
        // 顶点流(世界空间bind pose, 8f/顶点 xyz,uv,normal)
        if (wantVerts) {
            size_t nTris = m.vertexCount / 3;
            size_t stride = 1;
            if (maxTris > 0 && nTris > (size_t)maxTris)
                stride = (nTris + maxTris - 1) / maxTris;
            std::vector<float> v8;
            v8.reserve((nTris / stride + 1) * 3 * 8);
            for (size_t t = 0; t < nTris; ++t) {
                if (stride > 1 && (t % stride) != 0) continue;
                for (int k = 0; k < 3; ++k) {
                    size_t i = t * 3 + k;
                    fbxm::Vec3 p = fbxm::mat4TransformPoint(
                        m.geometryToWorld, {m.px[i], m.py[i], m.pz[i]});
                    v8.push_back(p.x);
                    v8.push_back(p.y);
                    v8.push_back(p.z);
                    v8.push_back(m.u.empty() ? 0.f : m.u[i]);
                    v8.push_back(m.v.empty() ? 0.f : m.v[i]);
                    v8.push_back(m.nx.empty() ? 0.f : m.nx[i]);
                    v8.push_back(m.ny.empty() ? 0.f : m.ny[i]);
                    v8.push_back(m.nz.empty() ? 1.f : m.nz[i]);
                }
            }
            out["nverts_out"] = (uint64_t)(v8.size() / 8);
            if (asB64) {
                out["verts_b64"] = b64Encode(
                    (const uint8_t*)v8.data(), v8.size() * sizeof(float));
                out["verts_fmt"] = "f32x8";
            } else {
                uint64_t id = bufStoreFloats(v8);
                auto buf = bufGet(id);
                out["verts"] = ptrJson(buf->data(), buf->size(), id, "f32x8");
                out["verts"]["nverts"] = (uint64_t)(v8.size() / 8);
            }
        }
        return true;
    }
    // ---- ④单动画(含对应模型) ----
    if (!strcmp(op, "fbx_anim")) {
        std::string path = jStr(args, "path", "");
        int anim = (int)jInt(args, "anim", -1);
        int stride = (int)jInt(args, "stride", 1);
        bool asB64 = jStr(args, "out", "ptr") == std::string("b64");
        if (stride < 1) stride = 1;
        auto scene = fbxSceneCacheGet(path);
        if (!scene) {
            out["error"] = "fbx_anim: no cached scene (fbx_load first)";
            return true;
        }
        if (anim < 0 || anim >= (int)scene->animations.size()) {
            out["error"] = "fbx_anim: bad anim idx";
            return true;
        }
        const auto& c = scene->animations[anim];
        const int N = (int)scene->nodes.size();
        const int F = c.frameCount;
        AnimInfo info;
        analyzeAnim(*scene, anim, info);
        std::vector<char> animated(N, 0);
        for (int n : info.animatedNodes) animated[n] = 1;

        out["ok"] = true;
        out["anim"] = anim;
        out["name"] = c.name;
        out["duration"] = c.duration;
        out["fps"] = c.fps;
        out["frames"] = F;
        // 动画节点(bind pose一并给出供参考)
        {
            json arr = json::array();
            for (int n : info.animatedNodes) {
                const auto& nd = scene->nodes[n];
                arr.push_back({{"node", n},
                               {"name", nd.name},
                               {"parent", nd.parent},
                               {"bind_t", {nd.bindPos.x, nd.bindPos.y, nd.bindPos.z}},
                               {"bind_q", {nd.bindRot.x, nd.bindRot.y,
                                           nd.bindRot.z, nd.bindRot.w}},
                               {"bind_s", {nd.bindScale.x, nd.bindScale.y,
                                           nd.bindScale.z}}});
            }
            out["animated_nodes"] = std::move(arr);
        }
        // 受影响模型
        {
            json arr = json::array();
            for (size_t i = 0; i < scene->meshes.size(); ++i) {
                const auto& m = scene->meshes[i];
                if (!meshAffected(*scene, m, animated)) continue;
                arr.push_back({{"idx", (int)i},
                               {"name", (m.node >= 0 &&
                                         m.node < (int)scene->nodes.size())
                                            ? scene->nodes[m.node].name
                                            : std::string()},
                               {"why", (m.skinned && !m.boneIdx.empty())
                                           ? "skinned"
                                           : "node"}});
            }
            out["meshes"] = std::move(arr);
        }
        // 关键帧流: 每采样帧×每动画节点 10f (txyz qxqyqzqw sxyz)
        {
            std::vector<int> frames;
            for (int f = 0; f < F; f += stride) frames.push_back(f);
            if (!frames.empty() && frames.back() != F - 1)
                frames.push_back(F - 1);            // 末帧必含
            const size_t A = info.animatedNodes.size();
            std::vector<float> keys;
            keys.reserve(frames.size() * A * 10);
            for (int f : frames) {
                for (int n : info.animatedNodes) {
                    size_t k = (size_t)f * N + n;
                    const float rec[10] = {c.tX[k], c.tY[k], c.tZ[k],
                                           c.qX[k], c.qY[k], c.qZ[k], c.qW[k],
                                           c.sX[k], c.sY[k], c.sZ[k]};
                    keys.insert(keys.end(), rec, rec + 10);
                }
            }
            json kj;
            kj["frames"] = (int)frames.size();
            kj["nodes"] = (int)A;
            kj["stride"] = stride;
            kj["frame_t"] = json::array();
            for (int f : frames)
                kj["frame_t"].push_back(f / std::max(c.fps, 1.0f));
            kj["floats"] = (uint64_t)keys.size();
            if (asB64) {
                kj["fmt"] = "f32x10";
                out["keys_b64"] = b64Encode((const uint8_t*)keys.data(),
                                            keys.size() * sizeof(float));
                out["keys"] = std::move(kj);
            } else {
                uint64_t id = bufStoreFloats(keys);
                auto buf = bufGet(id);
                kj["ptr"] = (uint64_t)(uintptr_t)buf->data();
                kj["size"] = buf->size();
                kj["id"] = id;
                kj["fmt"] = "f32x10";
                out["keys"] = std::move(kj);
            }
        }
        return true;
    }
    // ---- ⑤渲染单模型(fbx | particle) ----
    if (!strcmp(op, "render")) {
        std::string fmt = jStr(args, "fmt", "");        // ""|rgba|png
        std::string file = jStr(args, "path_out", "");
        if (file.empty()) file = jStr(args, "file", "");
        bool asB64 = jStr(args, "out", "") == std::string("b64") ||
                     fmt == "png" || fmt == "png_b64";
        std::vector<uint8_t> rgba;
        int w = 0, h = 0;
        bool hasAlpha = false;
        std::string err;
        if (!modelRenderRgba(args, rgba, w, h, hasAlpha, err)) {
            out["error"] = err;
            return true;
        }
        out["ok"] = true;
        out["w"] = w;
        out["h"] = h;
        out["src"] = jStr(args, "src", jStr(args, "source", "fbx").c_str());
        if (!file.empty()) {   // 写PNG文件
            std::vector<uint8_t> png;
            if (!modelEncodePng(rgba.data(), w, h, hasAlpha, png)) {
                out["error"] = "render: png encode failed";
                return true;
            }
            FILE* f = fopen(file.c_str(), "wb");
            if (!f) {
                out["error"] = "render: cannot open file: " + file;
                return true;
            }
            fwrite(png.data(), 1, png.size(), f);
            fclose(f);
            out["path"] = file;
        }
        if (asB64) {
            std::vector<uint8_t> png;
            if (!modelEncodePng(rgba.data(), w, h, hasAlpha, png)) {
                out["error"] = "render: png encode failed";
                return true;
            }
            out["png_b64"] = b64Encode(png.data(), png.size());
        } else if (file.empty()) {
            // 插件/lua: FB指针(RGBA8预乘alpha, 顶行在前; LuaJIT ffi直读)
            uint64_t id = bufStore(std::move(rgba));
            auto buf = bufGet(id);
            json fj;
            fj["ptr"] = (uint64_t)(uintptr_t)buf->data();
            fj["size"] = buf->size();
            fj["w"] = w;
            fj["h"] = h;
            fj["id"] = id;
            fj["fmt"] = "rgba8_premul";
            out["fb"] = std::move(fj);
        }
        return true;
    }
    // ---- 指针缓冲释放 ----
    if (!strcmp(op, "buf_release")) {
        uint64_t id = jU64(args, "id", (uint64_t)0);
        out["ok"] = bufRelease(id);
        return true;
    }
    // ---- 场景缓存释放(同fbx.mesh_release) ----
    if (!strcmp(op, "fbx_release")) {
        std::string path = jStr(args, "path", "");
        out["ok"] = fbxSceneCacheErase(path);
        return true;
    }
    out["error"] = std::string("model: unknown op '") + op + "'";
    return true;
}

} // namespace fccrpc
