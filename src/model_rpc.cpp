// ============================================================================
// model_rpc.cpp — 模型浏览/渲染 rpc域 (插件/lua/debug-server API)
//
// 需求: ①加载fbx ②列举fbx模型/动画 ③获取单个模型(含材质贴图)
// ④获取单个动画(含对应模型) ⑤指定视角/光照渲染单个模型(fbx+粒子系统模型)。
//
// 返回形态:
//   - 插件/lua(进程内): 大数据返回**指针** — JSON整型地址, LuaJIT
//     ffi.cast("float*", ptr)/ffi.cast("uint8_t*", ptr) 直读零拷贝;
//   - debug-server(HTTP): JSON(out:"b64"时base64/png_b64)或
//     GET|POST /model_render png图片(直出image/png字节)。
//
// 线程模型:
//   - 本域全部op在调用线程直跑(lua worker / HTTP连接线程);
//   - fbx场景解析: 调用线程(ufbx ~1s, 不碰viewer/主线程), 场景缓存只读共享
//     (fbx_scene_cache.h — 与fbx域mesh_groups共用单一缓存);
//   - 渲染: gpuscene专用GL线程(servicePostWait同步mode0, 统一GPU渲染架构);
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
#include "crt_safe.h"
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
#include <set>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "vendored_stb_write.h"   // PNG编码(贴图导出/render png输出)

#include "fbx_math.h"
#include "fbx_model.h"
#include "fbx_scene_cache.h"     // 场景缓存共享(与fbx域mesh_groups同源)
#include "fbx_player.h"          // renderFbxSceneOffline (fbx渲染核心)
#include "gpu_scene/gpu_scene.h" // 统一GPU渲染架构
#include "particle/particle_mesh.h"
#include "particle/particle_textures.h"
#include "particle/particle_registry.h"   // particleTypeTexBase
#include "particle/particle_ui.h"         // owner线程路由
#include "particle/particle_system.h"     // FS粒子系统/EmitterConfig (#2434)
#include "shader_manager.h"               // activeTypeFiles* (#2482 类型模块激活集)
#include "debug_server.h"                 // debugServerFsFrameSnapshot (#2434)
#include "log.h"
#include <thread>
#include <chrono>

namespace fccrpc {

// 供 debug_server.cpp /model_render HTTP端点共用(声明见下)
bool modelRenderRgba(const nlohmann::json& args, std::vector<uint8_t>& outRgba,
                     int& outW, int& outH, bool& outAlpha, std::string& err);
bool modelEncodePng(const uint8_t* rgbaPremul, int w, int h, bool withAlpha,
                    std::vector<uint8_t>& out);

namespace {
using nlohmann::json;

// ============================================================================
// 宽容JSON参数取值 (网络API的参数解析必须永不抛异常)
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

// ---- 指针缓冲registry: id → bytes (LRU cap) ----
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
    // #2566: 模型IBL+方向光阴影 (默认=ibl开/shadow关; 关闭=旧观感零回归)
    p.iblOn = geti("ibl", p.iblOn);
    p.iblStrength = getf("ibl_strength", p.iblStrength);
    p.shadowOn = geti("shadow", p.shadowOn);
    p.shadowStrength = getf("shadow_strength", p.shadowStrength);
    p.sunFromWeather = geti("sun_from_weather", p.sunFromWeather);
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
// 粒子模型获取(owner线程路由) — mesh变体子流 + atlas槽像素(原样直传)
// ============================================================================
// 返回的verts8: 变体展开顶点子流(8f/顶点, UV=fbx原始值原样保留)。
// 槽像素行序原样直传 — gpuscene BuildTexture上传时垂直翻转(v=1=buffer row0)
// 产生正确采样语义 row=(1-frac(v))×H, 与fbx查看器逐像素一致(raster2实证)。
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

    // 展开索引流(与setMeshData上传展开完全同构; type内全局uint32索引)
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
    // 禁止 variant%10 取模(变体≥10会取错项, 模型体型与GPU渲染不一致)。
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

    // slot像素(未生成→同步生成; CPU镜像拷贝, 行序原样)
    // 顶点UV=fbx原始值唯一事实源(uvRaw, 无任何解码改写)。
    // 采样公式 row=(1-frac(v))×H — gpuscene BuildTexture上传时单次垂直
    // 翻转(GL t=0=图底)即产生该语义; 此处槽像素必须原样直传(不翻转,
    // 二次翻转抵消=noflip=鳍采蓝幕)。FS注入链(atlas槽row0=图顶直传)
    // 用同一公式 1-fract(v)。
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
            for (int r = 0; r < h; ++r)
                memcpy(&buf[(size_t)r * w * 4],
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
// 粒子模型渲染 — FS真实粒子管线单粒子渲染 (#2434 渲染方式修复)
//
// 旧实现(gpuscene PBR独立管线)不执行粒子系统真实VS/CS/FS着色器 —
// vs_particle_mesh变体变形/fs_type2_family材质/fs_type17_bubble薄膜虹彩/
// 纹理页采样/风力VS变形全不生效 → 渲染与游戏内完全不符(实测: 羽毛全黑/
// 气球灰白/泡泡脏球)。
// 新实现: 通过FS全屏粒子系统(独立世界, 与主系统同一套真实渲染管线)真实
// 发射单粒子 → 渲染worker产出FS帧 → seqlock快照回读 → alpha包围盒自动
// 取景 → 盒采样缩放到请求尺寸(透明底)。
// sizeMul(可选, 默认1): 粒子大小倍率 — 细节观察可放大(形状不变),
// 默认1=真实游戏内尺寸(大小验证必须用1)。
// ============================================================================
static bool renderParticleModel(const json& args, int outW, int outH,
                                uint32_t clearColor,
                                const gpuscene::OrbitCamera& cam, bool camAuto,
                                const gpuscene::PbrParams& pbr,
                                std::vector<uint32_t>& outPixels,
                                gpuscene::OrbitCamera& camUsed,
                                std::string& err) {
    (void)clearColor; (void)cam; (void)camAuto; (void)pbr; (void)camUsed;
    outPixels.clear();
    int type = (int)jInt(args, "type", -1);
    int variant = (int)jInt(args, "variant", 0);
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
    float sizeMul = (float)jDbl(args, "sizeMul", 1.0);
    if (!(sizeMul > 0.0f) || sizeMul > 20.0f) sizeMul = 1.0f;
    // 查看视角(0=俯视 … 0.5=平视 … 1=仰视, 同面板视角滑条语义; per-emitter
    // 参数, VS/排序CS按粒子归属读取)。NaN=未指定→克隆实际场景emitter值
    double viewAngleReq = jDbl(args, "viewAngle",
                               jDbl(args, "view_angle", std::nan("")));
    if (!std::isnan(viewAngleReq)) {
        if (viewAngleReq < 0.0) viewAngleReq = 0.0;
        if (viewAngleReq > 1.0) viewAngleReq = 1.0;
    }
    // 出生稳态等待秒 — 出生缩放/alpha渐入=smoothstep(0,0.66s)
    // (vs/fs_particle_mesh birthScale/birthFade), billboard 0.3s; 等过渐入段
    // 才是实际场景稳态观感(旧值0.3s截在渐入中段=半大半透明)
    double settleSec = jDbl(args, "settle", 0.9);
    if (!(settleSec >= 0.0)) settleSec = 0.9;
    if (settleSec > 5.0) settleSec = 5.0;
    // 姿态(#2482): pose=display 展示模式(标准展示姿态: 翅膀平展/头正对
    // 相机, 项目通用展示机制uInsectDisplayMode, 昆虫物种全生效) —
    // 缺省fly=实际飞行姿态(翅膀扇动, 相位随快照时刻)
    const bool wantDisplay = jStr(args, "pose", "") == "display";

    // ---- ① owner线程: FS系统就绪 + 状态隔离校验 ----
    int chk = onOwnerSync<int>([&]() -> int {
        if (!particles::g_particleSystemFS &&
            !particles::initParticleSystemFS())
            return -1;
        auto* fs = particles::g_particleSystemFS;
        if (!fs || !fs->isReady()) return -1;
        // 状态隔离: 外部活跃发射器会抢发射/污染取景 → 拒绝; 存量粒子(场景资产,
        // 如水波sim)靠②a基线差分排除
        if (fs->hasActiveEmitters())
            return -2;
        return 0;
    }, -1);
    if (chk == -1) { err = "render: FS particle system not ready"; return false; }
    if (chk == -2) {
        err = "render: FS particle system busy (active emitters) — "
              "clear FS emitters first";
        return false;
    }

    // ---- ②0 owner线程: 主系统渲染状态同步到FS实例(完全一致观感) ----
    // FS是独立ParticleSystem实例: viewAngle(面板视角)/envAmbient(图片平均色
    // 环境光)/weatherLight(#10077昼夜天气, #2367 FS恒等)从不流入FS → 单粒子
    // 渲染缺这些=与实际场景观感不同。发射前同步(基线快照前: 存量粒子两帧
    // 同状态渲染, alpha差分正确), 渲染帧快照后恢复FS原值(#2367语义不破坏:
    // FS正常场景粒子不受场景光照影响)。
    float fsSavedVA = 0.5f, fsSavedAR = 0.15f, fsSavedAG = 0.15f,
          fsSavedAB = 0.15f, fsSavedWR = 1.0f, fsSavedWG = 1.0f,
          fsSavedWB = 1.0f;
    bool fsSavedDisplay = false;
    onOwnerSync<int>([&]() -> int {
        auto* fs = particles::g_particleSystemFS;
        auto* main = particles::g_particleSystem;
        if (!fs) return 0;
        fsSavedVA = fs->getViewAngle();
        fsSavedAR = fs->envAmbientR(); fsSavedAG = fs->envAmbientG();
        fsSavedAB = fs->envAmbientB();
        fsSavedWR = fs->weatherLightR(); fsSavedWG = fs->weatherLightG();
        fsSavedWB = fs->weatherLightB();
        fsSavedDisplay = fs->getInsectDisplayMode();
        if (main) {
            fs->setViewAngle(main->getViewAngle());
            fs->setEnvAmbient(main->envAmbientR(), main->envAmbientG(),
                              main->envAmbientB());
            fs->setWeatherLight(main->weatherLightR(), main->weatherLightG(),
                                main->weatherLightB());
        }
        fs->setInsectDisplayMode(wantDisplay);   // #2482 pose=display展示姿态
        return 0;
    }, 0);
    auto restoreFsState = [&]() {
        onOwnerSync<int>([&]() -> int {
            auto* fs = particles::g_particleSystemFS;
            if (!fs) return 0;
            fs->setViewAngle(fsSavedVA);
            fs->setEnvAmbient(fsSavedAR, fsSavedAG, fsSavedAB);
            fs->setWeatherLight(fsSavedWR, fsSavedWG, fsSavedWB);
            fs->setInsectDisplayMode(fsSavedDisplay);
            return 0;
        }, 0);
    };

    // ---- ②a 加发射器前基线快照(场景已有粒子进基线, 差分只留我的粒子) ----
    // #2482: FS在此路径下恒无场景emitter(①已拒绝活跃FS发射器) — 存量粒子
    // 只能是历史API调用的残留(蝴蝶星尘等飞行拖尾粒子, 类型≠主type,
    // killTypeParticles杀不掉→残留累积撑大差分bbox→主粒子被缩成小点)。
    // 全量清场(≤2s等待)比type过滤干净且安全。
    {
        onOwnerSync<int>([&]() -> int {
            if (auto* fs = particles::g_particleSystemFS)
                fs->killAllParticles();
            return 0;
        }, 0);
        for (int i = 0; i < 100; ++i) {
            int alive = onOwnerSync<int>([&]() -> int {
                auto* fs = particles::g_particleSystemFS;
                return (fs && fs->isReady()) ? fs->getStats().activeParticles : 0;
            }, 1);
            if (alive <= 0) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }
    std::vector<uint8_t> base;
    int bw = 0, bh = 0;
    bool hasBase = debugServerFsFrameSnapshot(base, bw, bh, 0, 0, 0, 0);

    // ---- ②b owner线程: 纹理槽位预生成 + 单粒子发射器 ----
    int emId = onOwnerSync<int>([&]() -> int {
        auto* fs = particles::g_particleSystemFS;
        if (!fs || !fs->isReady()) return -1;
        // 纹理槽位预生成(与emitters.add同链; owner线程内同步)
        int base = particles::particleTypeTexBase(type);
        if (base >= 0 && particles::g_particleTextures)
            particles::g_particleTextures->ensureSlots(
                base, particles::ParticleRegistry::instance()
                          .variantDomainCount(type));
        // 单粒子固定点发射器: 世界原点(画面中心), 锁定变体。
        // #2482 完全一致: 参数基底克隆实际场景现役同type发射器(用户面板
        // 配置的vfx/光照方向/各向异性/法线/视角/颜色/glow/风感度/寿命/速度
        // 等 — 上传后写入per-type表=实际场景渲染参数); 主系统优先(用户场景
        // 主体)其次FS系统; 无场景发射器→EmitterConfig权威默认。
        particles::EmitterConfig cfg;
        {
            auto tryPick = [&](const particles::ParticleSystem* sys) -> bool {
                if (!sys) return false;
                for (const auto& em : sys->getEmitters())
                    if (em.type == type) { cfg = em; return true; }
                return false;
            };
            if (!tryPick(particles::g_particleSystem))
                tryPick(particles::g_particleSystemFS);
        }
        cfg.type = type;
        // #2439R2修复: EmitterConfig.textureIndex语义=相对变体索引0-15(锁定),
        // uploadEmitterData内换算绝对槽=tp.textureIndex+此值(#2432遗留bug: 传
        // 绝对槽25被再加22=47流光槽→fvidx钳9=泡泡mesh+FS泡泡分支=单模型渲染
        // 恒肥皂泡的根因; 与rpc emitters.add "textureIndex"字段同语义)
        cfg.textureIndex = variant;
        cfg.emitPositionMode = 4;              // 固定位置(画面中心)
        cfg.posX = 0; cfg.posY = 0; cfg.posZ = 0;
        cfg.sizeX = 0; cfg.sizeY = 0; cfg.sizeZ = 0;
        cfg.emitRate = 30.0f;
        cfg.maxParticles = 1;
        cfg.shiftX = 0.0f; cfg.shiftY = 0.0f;  // 克隆残留的一次性平移须清零
        cfg.emitAccumulator = 0.0f;
        cfg.closeupStatic = 0.0f;              // 生产语义(auto-test特写展台恒0)
        cfg.stardustEnabled = false;  // 星尘=飞行拖尾特效, 单粒子渲染不需要
                                      // (散落星尘会撑大差分bbox→主粒子缩水)
        particles::TypeParams tp = particles::getDefaultParams(
            (particles::ParticleType)type);
        // 尺寸基底=场景emitter覆盖值(负=类型默认) × sizeMul
        cfg.sizeOverride =
            (cfg.sizeOverride > 0.0f ? cfg.sizeOverride : tp.sizeBase) *
            sizeMul;
        if (cfg.lifeOverride < 0.0f) cfg.lifeOverride = tp.lifeBase;
        if (cfg.speedOverride < 0.0f) cfg.speedOverride = tp.speedBase;
        if (!std::isnan(viewAngleReq)) cfg.viewAngle = (float)viewAngleReq;
        return fs->addEmitter(cfg);
    }, -1);
    if (emId < 0) { err = "render: FS addEmitter failed"; return false; }

    // ---- ②c 目标type模块激活集保障(#2482 白模/隐形根因) ----
    // 渲染/CS程序按"当前emitter激活集"编译裁剪(type/模块#include不展开,
    // #10646编译量优化): 场景外类型(如导出场景没有的鸟/蝴蝶)的材质形变
    // 模块被裁 → FS材质走默认路径=纯白白模 / VS分支缺失=粒子隐形。
    // API emitter已入FS系统 → 并集推导自动含目标type模块; 与当前全局
    // 激活集比对, 有缺则双系统后台重编(编译期旧程序服役不冻结, 主循环
    // ensureAdoptReloadProgs每帧分帧Create换装), 等编译完成后继续。
    if (!shaderMgr::activeTypeFilesEmpty()) {
        bool needReload = false;
        {
            auto* fs = particles::g_particleSystemFS;
            auto act = fs ? fs->activeTypeFilesForEmitters()
                          : particles::ActiveTypeSet{};
            if (act.forceAll) {
                needReload = true;   // 动态类型(behavior未知)需全展开
            } else {
                for (const auto& f : act.files)
                    if (!shaderMgr::activeTypeFilesContains(f.c_str())) {
                        needReload = true;
                        break;
                    }
            }
        }
        if (needReload) {
            int submitted = 0;
            for (int attempt = 0; attempt < 3 && !submitted; ++attempt) {
                submitted = onOwnerSync<int>([&]() -> int {
                    particles::ActiveTypeSet act;
                    if (particles::g_particleSystem)
                        act.merge(particles::g_particleSystem
                                      ->activeTypeFilesForEmitters());
                    if (particles::g_particleSystemFS)
                        act.merge(particles::g_particleSystemFS
                                      ->activeTypeFilesForEmitters());
                    shaderMgr::setActiveTypeFiles(
                        act.forceAll ? std::set<std::string>{} : act.files);
                    bool ok = true;
                    if (particles::g_particleSystem)
                        ok = particles::g_particleSystem
                                 ->reloadProgramsAsync() &&
                             ok;
                    if (particles::g_particleSystemFS)
                        ok = particles::g_particleSystemFS
                                 ->reloadProgramsAsync() &&
                             ok;
                    return ok ? 1 : 0;
                }, 0);
                if (!submitted)
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            // 等后台编译完成(≤12s; 巨型mesh程序冷编译数秒, 磁盘缓存命中≈0)
            for (int i = 0; i < 600; ++i) {
                bool busy = onOwnerSync<bool>([]() -> bool {
                    auto* fs = particles::g_particleSystemFS;
                    auto* main = particles::g_particleSystem;
                    return (fs && fs->reloadBusy()) ||
                           (main && main->reloadBusy());
                }, false);
                if (!busy) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            // 主循环分帧adopt余量(每帧3个Create×~22程序≈7帧) + 首帧新程序渲染
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            // 重编耗时(冷编译数秒)期间先出生的粒子已飞远/处瞬态 — kill清场
            // 让emitter按rate重发新粒子(born循环重新等), 截图取稳态新粒子
            onOwnerSync<int>([&]() -> int {
                if (auto* fs = particles::g_particleSystemFS)
                    fs->killTypeParticles(type);
                return 0;
            }, 0);
            for (int i = 0; i < 100; ++i) {
                int alive = onOwnerSync<int>([&]() -> int {
                    auto* fs = particles::g_particleSystemFS;
                    return (fs && fs->isReady())
                               ? fs->getStats().activeParticles
                               : 0;
                }, 1);
                if (alive <= 0) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
        }
    }

    auto cleanup = [&]() {
        // #2434修复: 必须kill先于remove — FS kill队列由CS kernel逐帧消费,
        // 先removeEmitter会让FS kernel停摆 → kill请求滞留队列 → 残留粒子
        // 阻塞后续所有渲染(busy)
        onOwnerSync<int>([&]() -> int {
            auto* fs = particles::g_particleSystemFS;
            if (fs) fs->killTypeParticles(type);
            return 0;
        }, 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(1000));  // kill+死亡写回完整跑完(kernel运行期)再remove
        onOwnerSync<int>([&]() -> int {
            auto* fs = particles::g_particleSystemFS;
            if (fs) fs->removeEmitter(emId);
            return 0;
        }, 0);
        restoreFsState();   // #2482: 恢复FS系统级渲染状态(#2367语义不破坏)
    };

    // ---- ③ 捕获循环(#2482: 保证源分辨率 — API意义=每次都清晰显示粒子) ----
    // 源粒子RT像素不足输出需求时 → emitter放大重渲染再捕获一次(mesh缩放
    // 形状不变, 最多一次; 基线差分队列仍有效 — 基线=无粒子态)。
    const int minCapPx = std::max(96, std::min(outW, outH) * 60 / 100);
    int cx0 = 0, cy0 = 0, cw = 1, ch = 1;
    std::vector<uint8_t> rgba;
    int fw = 0, fh = 0;
    for (int attempt = 0;; ++attempt) {
        // 等出生(≤2s)
        bool born = false;
        for (int i = 0; i < 100; ++i) {
            if (particles::g_particleSystemFS &&
                particles::g_particleSystemFS->getStats().activeParticles > 0) {
                born = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        if (!born) {
            cleanup();
            err = "render: particle did not spawn within 2s";
            return false;
        }
        // 等出生渐入完成(birthScale/birthFade=0.66s, billboard 0.3s)+物理
        // 小步进 → 实际场景稳态观感(旧0.3s截在渐入中段)
        std::this_thread::sleep_for(
            std::chrono::milliseconds((int)(settleSec * 1000.0)));
        // FS帧快照回读(seqlock桥; 置want→渲染worker下帧staging回读)
        // 姿态完全由调用方参数控制(settle=快照时刻→扇翅相位; viewAngle=俯仰),
        // API不猜测"最佳姿态"(投影面积峰值之类=对用户意图的硬编码)。
        if (!debugServerFsFrameSnapshot(rgba, fw, fh, 0, 0, 0, 0)) {
            cleanup();
            err = "render: FS frame snapshot unavailable";
            return false;
        }
        // alpha包围盒自动取景 — 有基线时按alpha正差分(排除场景资产存量粒子)
        int minx = fw, miny = fh, maxx = -1, maxy = -1;
        bool diffMode = hasBase && bw == fw && bh == fh;
        for (int y = 0; y < fh; ++y) {
            const uint8_t* row = rgba.data() + (size_t)y * fw * 4;
            const uint8_t* brow =
                diffMode ? base.data() + (size_t)y * fw * 4 : nullptr;
            for (int x = 0; x < fw; ++x) {
                int a = row[x * 4 + 3];
                if (diffMode) a -= brow[x * 4 + 3];
                if (a > 8) {
                    if (x < minx) minx = x;
                    if (x > maxx) maxx = x;
                    if (y < miny) miny = y;
                    if (y > maxy) maxy = y;
                }
            }
        }
        if (maxx < minx) {
            cleanup();
            err = "render: particle rendered empty (alpha bbox empty)";
            return false;
        }
        // 源分辨率不足→emitter放大(k倍, mesh缩放形状不变), 清场重发再捕获
        int srcMin = std::min(maxx - minx + 1, maxy - miny + 1);
        if (attempt == 0 && srcMin < minCapPx) {
            double k =
                std::min(20.0, (double)minCapPx / (double)std::max(4, srcMin));
            if (k > 1.2) {
                onOwnerSync<int>([&]() -> int {
                    auto* fs = particles::g_particleSystemFS;
                    if (fs) {
                        auto& em = fs->getEmitter(emId);
                        em.sizeOverride = (float)(em.sizeOverride * k);
                    }
                    return 0;
                }, 0);
                onOwnerSync<int>([&]() -> int {   // 清场, emitter重发新粒子
                    auto* fs = particles::g_particleSystemFS;
                    if (fs) fs->killTypeParticles(type);
                    return 0;
                }, 0);
                for (int i = 0; i < 100; ++i) {
                    int alive = onOwnerSync<int>([&]() -> int {
                        auto* fs = particles::g_particleSystemFS;
                        return (fs && fs->isReady())
                                   ? fs->getStats().activeParticles
                                   : -1;
                    }, 1);
                    if (alive <= 0) break;
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                }
                continue;   // 重新捕获(等放大后的新粒子出生/settle/快照)
            }
        }
        int padX = std::max((maxx - minx) * 12 / 100, 6);
        int padY = std::max((maxy - miny) * 12 / 100, 6);
        cx0 = std::max(0, minx - padX);
        cy0 = std::max(0, miny - padY);
        int cx1 = std::min(fw - 1, maxx + padX), cy1 = std::min(fh - 1, maxy + padY);
        cw = cx1 - cx0 + 1;
        ch = cy1 - cy0 + 1;
        break;
    }

    // ---- ⑤ 清理(发射器+本type粒子+FS状态恢复; 捕获完成后) ----
    cleanup();

    // ---- ⑦ 高质量重采样到 outW×outH (透明底, 保持宽高比居中) ----
    // #2482: 旧实现放大段=最近邻(z5蝴蝶放大输出糊)。统一区域滤波:
    // 输出像素覆盖源≥1px → 整数网格平均(box, 与原实现同构); <1px(放大) →
    // 4角点双线性插值。源分辨率充足: 粒子在4K FS RT上约150px+。
    // zoom独立控制占幅: 1.0=fit, <1留白, >1放大居中裁剪。
    float zoom = (float)jDbl(args, "zoom", 1.0);
    if (!(zoom > 0.05f)) zoom = 1.0f;
    if (zoom > 8.0f) zoom = 8.0f;
    float scale =
        std::min((float)outW / (float)cw, (float)outH / (float)ch) * zoom;
    int dw = std::max(1, (int)((float)cw * scale + 0.5f));
    int dh = std::max(1, (int)((float)ch * scale + 0.5f));
    int offX = (outW - dw) / 2, offY = (outH - dh) / 2;
    // zoom>1时dw/dh超出画幅 → 目标行/列域裁到画幅内(防负索引越界写)
    int dy0 = std::max(0, -offY), dy1 = std::min(dh, outH - offY);
    int dx0 = std::max(0, -offX), dx1 = std::min(dw, outW - offX);
    auto srcPx = [&](int x, int y) -> const uint8_t* {
        return rgba.data() + ((size_t)y * fw + x) * 4;
    };
    auto packRGBA = [](unsigned r, unsigned g, unsigned b, unsigned a) {
        return (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)b << 16) |
               ((uint32_t)a << 24);
    };
    // 双线性(输入=源索引空间坐标; 像素i覆盖[i,i+1))
    auto sampleBilinear = [&](float fx, float fy) -> uint32_t {
        if (fx < 0.0f) fx = 0.0f;
        if (fy < 0.0f) fy = 0.0f;
        int ix = (int)fx, iy = (int)fy;
        if (ix > fw - 1) ix = fw - 1;
        if (iy > fh - 1) iy = fh - 1;
        int ix1 = ix + 1 < fw ? ix + 1 : ix;
        int iy1 = iy + 1 < fh ? iy + 1 : iy;
        float tx = fx - (float)(int)fx, ty = fy - (float)(int)fy;
        double wr = 0, wg = 0, wb = 0, wa = 0;
        const struct { int x, y; float w; } taps[4] = {
            { ix, iy, (1.0f - tx) * (1.0f - ty) }, { ix1, iy, tx * (1.0f - ty) },
            { ix, iy1, (1.0f - tx) * ty },         { ix1, iy1, tx * ty }};
        for (const auto& t : taps) {
            const uint8_t* p = srcPx(t.x, t.y);
            wr += p[0] * t.w; wg += p[1] * t.w;
            wb += p[2] * t.w; wa += p[3] * t.w;
        }
        return packRGBA((unsigned)(wr + 0.5), (unsigned)(wg + 0.5),
                        (unsigned)(wb + 0.5), (unsigned)(wa + 0.5));
    };
    outPixels.assign((size_t)outW * outH, 0);
    for (int dy = dy0; dy < dy1; ++dy) {
        float v0 = (float)dy / scale, v1 = (float)(dy + 1) / scale;
        for (int dx = dx0; dx < dx1; ++dx) {
            float u0 = (float)dx / scale, u1 = (float)(dx + 1) / scale;
            uint32_t val;
            if (u1 - u0 >= 1.0f && v1 - v0 >= 1.0f) {
                // 缩小/等比: 整数网格平均(区域滤波, box)
                int sx0 = cx0 + (int)u0, sx1 = cx0 + (int)(u1 + 0.999f);
                int sy0 = cy0 + (int)v0, sy1 = cy0 + (int)(v1 + 0.999f);
                if (sx1 <= sx0) sx1 = sx0 + 1;
                if (sy1 <= sy0) sy1 = sy0 + 1;
                if (sx1 > fw) sx1 = fw;
                if (sy1 > fh) sy1 = fh;
                unsigned r = 0, g = 0, b = 0, a = 0, n = 0;
                for (int sy = sy0; sy < sy1; ++sy)
                    for (int sx = sx0; sx < sx1; ++sx) {
                        const uint8_t* p = srcPx(sx, sy);
                        r += p[0]; g += p[1]; b += p[2]; a += p[3];
                        ++n;
                    }
                val = n ? packRGBA(r / n, g / n, b / n, a / n) : 0u;
            } else {
                // 放大: 双线性(采样点=输出像素中心 → 索引空间-0.5)
                val = sampleBilinear(cx0 + (u0 + u1) * 0.5f - 0.5f,
                                     cy0 + (v0 + v1) * 0.5f - 0.5f);
            }
            outPixels[(size_t)(offY + dy) * outW + offX + dx] = val;
        }
    }
    return true;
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
        // tex_dirs: 数组[多目录] 或 单目录字符串(GET query形态)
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
    // particle=FS真实管线渲染, 固定透明底(薄膜粒子如泡泡大面积半透明,
    // 黑底RGB24会丢alpha看不清; 透明PNG忠实表达粒子合成观感)
    outAlpha = (src == "particle") ? true : ((clear >> 24) & 0xFF) != 255;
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
        // tex_dirs: 数组[多目录] 或 单目录字符串(GET query形态)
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
            FILE* f = fcc::fileOpen(file.c_str(), "wb");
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
