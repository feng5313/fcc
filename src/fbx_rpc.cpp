// ============================================================================
// fbx_rpc.cpp — fbx rpc域: Lua加载/控制FBX模型查看器 + 网格快照喂粒子
//
// 线程模型:
//   - lua fcc.rpc 在 lua插件专属worker线程执行(lua_plugin.cpp g_workThread);
//   - viewer/ImageList/showImage/FbxPlayer/DX11立即上下文 仅主线程安全;
//   - 本域全部op经 fcc::mainThreadSync 路由到主线程(main_dispatch.h, 主循环
//     每帧顶部mainThreadPump)。
//   - 粒子域(particle_registry.cpp)的owner路由保持不变 — 粒子GL操作本来就
//     属于粒子owner线程, 两套路由各归其位。
// ops:
//   load{path}            加入图片列表并显示(.fbx走showImage完整管线)
//   unload{}              卸载模型+清理anim-owned纹理
//   info{}                模型/动画/播放状态全量
//   pause{on} speed{v} loop{on} seek{t} anim{idx} orbit{dx,dy} auto_rotate{on}
//   render_view{path_out,w?,h?,path?} 当前视角离屏重渲PNG(#2636 设为封面, worker线程)
//   mesh_snapshot{max_tris} → {verts:[8N]} (bind pose归一化[-0.5,0.5]域)
//   mesh_groups{path}     独立场景分组网格清单(worker线程, 不碰viewer)
//   mesh_verts{path,idx,max_tris} 单成员b64顶点流(8float/顶点)
//   mesh_release{path}    释放独立场景缓存
// ============================================================================
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#include "crt_safe.h"
#include "particle_registry.h"     // rpcFbx声明

#include <nlohmann/json.hpp>
#include <cstring>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "fbx_player.h"
#include "fbx_model.h"             // loadFbxScene独立解析(mesh_groups域)
#include "fbx_scene_cache.h"       // 场景缓存共享(model域共用)
#include "fpk.h"                   // vfsExists 磁盘优先+fpk包回退(res.fpk)
#include "main_dispatch.h"
#include "viewer.h"
#include "image_ops.h"
#include "log.h"

namespace fs = std::filesystem;

namespace fccrpc {
using nlohmann::json;
using fcc::mainThreadSync;

// ---- 分组网格快照 — 独立场景解析(不碰FbxPlayer/viewer/主线程) ----
// mesh_groups{path}          解析+缓存(worker线程直跑, ufbx解析~1s) → 成员清单
// mesh_verts{path, idx, max_tris}  单成员b64顶点流(geometryToWorld后原始坐标)
// mesh_release{path}         释放缓存
// 供脚本侧把 fbx 模型喂进粒子 mesh 变体(set_mesh), 与 fbx 查看器完全解耦。
// 缓存本体抽出为共享接口(fbx_scene_cache.h) — model域(模型浏览/渲染
// API)与 fbx 域共用同一份缓存实例。
static std::mutex g_fbxSceneCacheMtx;
static std::map<std::string, std::shared_ptr<fbx::FbxSceneData>> g_fbxSceneCache;

// 缓存键归一 — 相对路径按进程cwd展开成绝对路径并lexical规范
// (weakly_canonical); 否则 "fish.fbx" 与 "D:/x/fish.fbx" 各存一份/查不到缓存。
static std::string fbxCacheKey(const std::string& path) {
    try {
        std::error_code ec;
        fs::path canon = fs::weakly_canonical(fcc::utf8ToPath(path), ec);
        if (!ec && !canon.empty()) return fcc::pathToUtf8(canon);
    } catch (const std::exception& e) {
        LOGW("[fbx_rpc] fbxCacheKey 路径归一失败(%s), 回退原路径: %s\n",
             path.c_str(), e.what());
    } catch (...) {
        LOGW("[fbx_rpc] fbxCacheKey 路径归一未知异常(%s), 回退原路径\n",
             path.c_str());
    }
    return path;
}

std::shared_ptr<fbx::FbxSceneData> fbxSceneCacheGet(const std::string& path) {
    std::lock_guard<std::mutex> lk(g_fbxSceneCacheMtx);
    auto it = g_fbxSceneCache.find(fbxCacheKey(path));
    return it == g_fbxSceneCache.end() ? nullptr : it->second;
}

void fbxSceneCachePut(const std::string& path,
                      std::shared_ptr<fbx::FbxSceneData> scene) {
    std::lock_guard<std::mutex> lk(g_fbxSceneCacheMtx);
    g_fbxSceneCache[fbxCacheKey(path)] = std::move(scene);
}

bool fbxSceneCacheErase(const std::string& path) {
    std::lock_guard<std::mutex> lk(g_fbxSceneCacheMtx);
    return g_fbxSceneCache.erase(fbxCacheKey(path)) > 0;
}

std::shared_ptr<fbx::FbxSceneData> fbxSceneCacheLoad(
    const std::string& path, std::string& err,
    const std::vector<std::string>* texSearchDirs) {
    // 存在性预检走 vfs(磁盘优先+fpk包回退) — loadFbxScene 自带
    // vfsRead 回退, 纯磁盘预检会把包内 fbx 挡成 "file not found"。
    if (path.empty() || !fpk::vfsExists(path)) {
        err = "file not found: " + path;
        return nullptr;
    }
    if (auto hit = fbxSceneCacheGet(path)) return hit;
    auto scene = std::make_shared<fbx::FbxSceneData>();
    if (!fbx::loadFbxScene(path, *scene, nullptr, texSearchDirs)) {
        err = scene->loadError.empty() ? "loadFbxScene failed" : scene->loadError;
        return nullptr;
    }
    fbxSceneCachePut(path, scene);
    return scene;
}

// model域 PNG编码(model_rpc.cpp 定义; fbx.render_view 出图共用)
bool modelEncodePng(const uint8_t* rgbaPremul, int w, int h, bool withAlpha,
                    std::vector<uint8_t>& out);

bool rpcFbx(const char* op, const json& args, json& out) {
    FbxPlayer& fp = g_viewer.fbxPlayer;
    // ---- fbx接口直通粒子系统 — model_to_particle 转发 ----
    // fbx域提供统一入口(单模型→粒子变体+贴图自动处理), 实现在particle域。
    if (!strcmp(op, "model_to_particle")) {
        return fccrpc::rpcParticle(op, args, out);
    }
    // ---- 列举fbx内的所有模型(材质贴图分组) ----
    // 返回 models:[{model,tex,w,h,nparts,nverts,tris,name,bounds}] —
    // model 序号即 fbx.model_to_particle 的 model 参数。
    if (!strcmp(op, "model_list")) {
        std::string path = args.value("path", "");
        if (path.empty() || !fpk::vfsExists(path)) {  // 磁盘+fpk包
            out["error"] = "model_list: bad path: " + path;
            return true;
        }
        std::vector<std::string> texDirs;
        if (args.contains("tex_dirs") && args["tex_dirs"].is_array())
            for (const auto& d : args["tex_dirs"])
                if (d.is_string()) texDirs.push_back(d.get<std::string>());
        auto scene = std::make_shared<fbx::FbxSceneData>();
        if (!fbx::loadFbxScene(path, *scene, nullptr,
                               texDirs.empty() ? nullptr : &texDirs)) {
            out["error"] = "model_list: " + scene->loadError;
            return true;
        }
        fbxSceneCachePut(path, scene);
        json models = json::array();
        int mi = -1;
        auto addBounds = [](json& g, const fbx::FbxMesh& m) {
            if (!m.px.empty()) {
                auto& b = g["bounds"];
                for (size_t vi = 0; vi + 2 < m.px.size(); vi += 3) {
                    fbxm::Vec3 p = fbxm::mat4TransformPoint(
                        m.geometryToWorld, {m.px[vi], m.py[vi], m.pz[vi]});
                    b[0] = std::min(b[0].get<float>(), p.x);
                    b[1] = std::min(b[1].get<float>(), p.y);
                    b[2] = std::min(b[2].get<float>(), p.z);
                    b[3] = std::max(b[3].get<float>(), p.x);
                    b[4] = std::max(b[4].get<float>(), p.y);
                    b[5] = std::max(b[5].get<float>(), p.z);
                }
            }
        };
        auto newGroup = [&](const std::string& tn, int matIdx,
                            const fbx::FbxMesh& m) -> json& {
            json g;
            g["model"] = ++mi;
            g["tex"] = tn;
            g["mat"] = matIdx;                        // 材质索引(纯色组寻址)
            g["solid"] = (matIdx >= 0 && tn.empty()); // 纯色材质组(无贴图)
            if (matIdx >= 0 && tn.empty()) {
                const auto& mt = scene->materials[matIdx];
                g["base_color"] = {mt.baseColor[0], mt.baseColor[1],
                                   mt.baseColor[2], mt.baseColor[3]};
            }
            for (const auto& t : scene->textures)
                if (!tn.empty() && t.name == tn) { g["w"] = t.w; g["h"] = t.h; break; }
            if (!g.contains("w")) { g["w"] = 0; g["h"] = 0; }
            g["name"] = (m.node >= 0 && m.node < (int)scene->nodes.size())
                            ? scene->nodes[m.node].name
                            : std::string();
            g["nparts"] = 0;
            g["nverts"] = 0;
            g["tris"] = 0;
            g["bounds"] = {1e30f, 1e30f, 1e30f, -1e30f, -1e30f, -1e30f};
            models.push_back(std::move(g));
            return models.back();
        };
        // 1) 贴图组(mesh序, 连续同名聚合 — 序号语义向后兼容)
        for (size_t i = 0; i < scene->meshes.size(); ++i) {
            const auto& m = scene->meshes[i];
            std::string tn;
            if (m.material >= 0 &&
                m.material < (int)scene->materials.size()) {
                int ti = scene->materials[m.material].texture;
                if (ti >= 0 && ti < (int)scene->textures.size())
                    tn = scene->textures[ti].name;
            }
            if (tn.empty()) continue;
            if (models.empty() || models.back()["tex"] != tn)
                newGroup(tn, m.material, m);
            json& g = models.back();
            g["nparts"] = g["nparts"].get<int>() + 1;
            g["nverts"] = g["nverts"].get<int>() + (int)m.vertexCount;
            g["tris"] = g["tris"].get<int>() + (int)(m.vertexCount / 3);
            addBounds(g, m);
        }
        // 2) 纯色材质组(材质无贴图, 仅baseColorFactor)追加在后(#2432风主#11500);
        //    与m2p groups同口径, model序号一致。无材质mesh不入组。
        {
            std::map<int, size_t> solidIdx;   // 材质索引 → models下标
            for (size_t i = 0; i < scene->meshes.size(); ++i) {
                const auto& m = scene->meshes[i];
                if (m.material < 0 ||
                    m.material >= (int)scene->materials.size()) continue;
                int ti = scene->materials[m.material].texture;
                if (ti >= 0 && ti < (int)scene->textures.size() &&
                    !scene->textures[ti].name.empty()) continue;  // 已入贴图组
                if (m.vertexCount < 3) continue;
                auto si = solidIdx.find(m.material);
                if (si == solidIdx.end()) {
                    json& g = newGroup(std::string(), m.material, m);
                    si = solidIdx.emplace(m.material, models.size() - 1).first;
                }
                json& g = models[si->second];
                g["nparts"] = g["nparts"].get<int>() + 1;
                g["nverts"] = g["nverts"].get<int>() + (int)m.vertexCount;
                g["tris"] = g["tris"].get<int>() + (int)(m.vertexCount / 3);
                addBounds(g, m);
            }
        }
        out["ok"] = true;
        out["models"] = std::move(models);
        return true;
    }
    // ---- 列举fbx内的所有动画 ----
    if (!strcmp(op, "anim_list")) {
        std::string path = args.value("path", "");
        auto scene = fbxSceneCacheGet(path);
        if (!scene) {
            out["error"] = "anim_list: no cached scene (fbx.mesh_groups first)";
            return true;
        }
        json an = json::array();
        for (size_t i = 0; i < scene->animations.size(); ++i) {
            const auto& c = scene->animations[i];
            an.push_back({{"idx", (int)i},
                          {"name", c.name},
                          {"frames", c.frameCount},
                          {"fps", c.fps},
                          {"duration", c.duration}});
        }
        out["ok"] = true;
        out["anims"] = std::move(an);
        return true;
    }
    if (!strcmp(op, "load")) {
        std::string path = args.value("path", "");
        if (path.empty()) {
            out["error"] = "load: missing path";
            return true;
        }
        if (!fpk::vfsExists(path)) {  // 磁盘+fpk包(存在性语义统一)
            out["error"] = "load: file not found: " + path;
            return true;
        }
        // 主线程: addFile+归一化定位(indexOfPath, 正/反斜杠均可)+showImage
        // (.fbx→pendingFbxLoad+loadAsync完整管线)。超时5s(主循环卡顿时报错
        // 而非挂死HTTP连接)。
        int idx = mainThreadSync<int>(
            [&path] {
                int i = g_viewer.images.indexOfPath(fcc::utf8ToPath(path));
                if (i < 0) {
                    if (!g_viewer.images.addFile(fcc::utf8ToPath(path)))
                        return -1;
                    i = g_viewer.images.indexOfPath(fcc::utf8ToPath(path));
                }
                if (i >= 0) showImage(i);   // .fbx → pendingFbxLoad+loadAsync
                return i;
            },
            -2);
        out["idx"] = idx;
        if (idx == -2)
            out["error"] = "load: main thread busy (timeout)";
        else if (idx < 0)
            out["error"] = "load: addFile/showImage failed";
        return true;
    }
    if (!strcmp(op, "unload")) {
        int r = mainThreadSync<int>(
            [] {
                g_viewer.fbxPlayer.unload();
                g_viewer.pendingFbxLoad = false;
                g_viewer.pendingFbxPath.clear();
                return 0;
            },
            -1);
        if (r < 0) {
            out["error"] = "unload: main thread busy (timeout)";
        } else {
            out["ok"] = true;
        }
        return true;
    }
    if (!strcmp(op, "info")) {
        // 全量状态在主线程一次性采样(与update()/主循环消费串行化)
        json j = mainThreadSync<json>(
            [&fp] {
                json j;
                j["loaded"] = fp.isLoaded();
                j["loading"] = fp.isLoading();
                if (fp.isLoaded()) {
                    j["w"] = fp.getWidth();
                    j["h"] = fp.getHeight();
                    j["animated"] = fp.isAnimated();
                    j["meshes"] = fp.meshCount();
                    j["bones"] = fp.boneCount();
                    j["triangles"] = fp.triangleCount();
                    j["vertices"] = fp.vertexCount();
                    json anims = json::array();
                    for (int i = 0; i < fp.animCount(); i++)
                        anims.push_back(fp.animName(i) ? fp.animName(i) : "");
                    j["anims"] = std::move(anims);
                    j["current_anim"] = fp.currentAnim();
                    j["duration"] = fp.duration();
                    j["position"] = fp.position();
                    j["frame"] = fp.currentFrame();
                    j["total_frames"] = fp.totalFrames();
                    j["paused"] = fp.isPaused();
                    j["speed"] = fp.getSpeed();
                    j["loop"] = fp.isLooped();
                    j["auto_rotate"] = fp.isAutoRotate();
                }
                return j;
            },
            json());   // 超时→空json(调用方按loaded=nil处理)
        if (j.is_null()) j["error"] = "info: main thread busy (timeout)";
        out = std::move(j);
        return true;
    }
    if (!strcmp(op, "pause")) {
        bool on = args.value("on", true);
        int r = mainThreadSync<int>([&fp, on] { fp.setPaused(on); return 0; }, -1);
        if (r < 0) out["error"] = "pause: main thread busy (timeout)";
        else out["ok"] = true;
        return true;
    }
    if (!strcmp(op, "speed")) {
        double v = args.value("v", 1.0);
        double r = mainThreadSync<double>([&fp, v] { fp.setSpeed(v); return fp.getSpeed(); }, -1.0);
        if (r < 0) out["error"] = "speed: main thread busy (timeout)";
        else out["speed"] = r;
        return true;
    }
    if (!strcmp(op, "loop")) {
        bool on = args.value("on", true);
        int r = mainThreadSync<int>([&fp, on] { fp.setLoop(on); return 0; }, -1);
        if (r < 0) out["error"] = "loop: main thread busy (timeout)";
        else out["ok"] = true;
        return true;
    }
    if (!strcmp(op, "seek")) {
        double t = args.value("t", 0.0);
        double r = mainThreadSync<double>([&fp, t] { fp.seek(t); return fp.position(); }, -1.0);
        if (r < 0) out["error"] = "seek: main thread busy (timeout)";
        else out["position"] = r;
        return true;
    }
    if (!strcmp(op, "anim")) {
        int idx = args.value("idx", 0);
        int r = mainThreadSync<int>([&fp, idx] { fp.selectAnim(idx); return fp.currentAnim(); }, -999);
        if (r == -999) out["error"] = "anim: main thread busy (timeout)";
        else out["current_anim"] = r;
        return true;
    }
    if (!strcmp(op, "orbit")) {
        double dx = args.value("dx", 0.0), dy = args.value("dy", 0.0);
        int r = mainThreadSync<int>(
            [&fp, dx, dy] { fp.orbitDrag((float)dx, (float)dy); return 0; }, -1);
        if (r < 0) out["error"] = "orbit: main thread busy (timeout)";
        else out["ok"] = true;
        return true;
    }
    if (!strcmp(op, "auto_rotate")) {
        bool on = args.value("on", true);
        int r = mainThreadSync<int>([&fp, on] { fp.setAutoRotate(on); return fp.isAutoRotate() ? 1 : 0; }, -1);
        if (r < 0) out["error"] = "auto_rotate: main thread busy (timeout)";
        else out["auto_rotate"] = (r == 1);
        return true;
    }
    // ---- pbr 域 op — fbx 渲染 PS 与粒子系统鱼群/昆虫一致化参数
    // 支持自定义颜色/各向异性/法向贴图/光照和环境光/水下波纹开关 (覆盖式设置)
    if (!strcmp(op, "pbr")) {
        int r = mainThreadSync<int>([&fp, &args] {
            fbxr::RenderPbrParams p = fp.pbrParams();  // 增量覆盖(未传字段保持现值)
            auto getf = [&](const char* k, float cur) {
                return args.contains(k) && args[k].is_number()
                    ? (float)args[k].get<double>() : cur;
            };
            auto geti = [&](const char* k, int cur) {
                return args.contains(k) && args[k].is_number()
                    ? args[k].get<int>() : cur;
            };
            p.lightRoll = getf("light_roll", p.lightRoll);
            p.lightPitch = getf("light_pitch", p.lightPitch);
            p.lightStr = getf("light_str", p.lightStr);
            p.envAmbientCoef = getf("env_ambient_coef", p.envAmbientCoef);
            if (args.contains("env_ambient") && args["env_ambient"].is_array()
                && args["env_ambient"].size() >= 3) {
                p.envAmbient[0] = (float)args["env_ambient"][0].get<double>();
                p.envAmbient[1] = (float)args["env_ambient"][1].get<double>();
                p.envAmbient[2] = (float)args["env_ambient"][2].get<double>();
            }
            p.anisoStrength = getf("aniso_strength", p.anisoStrength);
            if (args.contains("aniso_color") && args["aniso_color"].is_array()
                && args["aniso_color"].size() >= 3) {
                p.anisoColor[0] = (float)args["aniso_color"][0].get<double>();
                p.anisoColor[1] = (float)args["aniso_color"][1].get<double>();
                p.anisoColor[2] = (float)args["aniso_color"][2].get<double>();
            }
            p.useNormalMap = geti("normal_map", p.useNormalMap);
            p.normalStrength = getf("normal_strength", p.normalStrength);
            p.normalFreq = getf("normal_freq", p.normalFreq);
            p.rippleOn = geti("ripple", p.rippleOn);
            p.rippleAmp = getf("ripple_amp", p.rippleAmp);
            p.rippleScale = getf("ripple_scale", p.rippleScale);
            p.metallic = getf("metallic", p.metallic);
            p.specScale = getf("spec_scale", p.specScale);
            p.alphaCutoff = getf("alpha_cutoff", p.alphaCutoff);
            // UV 寻址模式 (0=REPEAT 1=MIRROR, 对齐 GPU 寻址/3DMax Tiling)
            p.uvWrapU = geti("uv_wrap_u", p.uvWrapU);
            p.uvWrapV = geti("uv_wrap_v", p.uvWrapV);
            fp.setPbrParams(p);
            // 通用色度键素材适配 — key 色列表按素材声明(通用默认
            // off=忠实贴图数据)。args:
            //   chroma: 0/1                 — 开关
            //   chroma_dilate: float        — 透明区边缘扩张像素数(默认2)
            //   chroma_key: [[r,g,b,tol,soft],...] — key 色列表(0..1 域)
            //   uv_set: int                 — 多 UV 集素材的集索引(-1=默认)
            // on 且已加载 → 立即重处理; 变更 load 前设置 → load 线程应用。
            fbx::FbxTextureKeyParams tk = fp.textureKeyParams();
            tk.on = geti("chroma", tk.on ? 1 : 0) != 0;
            tk.dilate = getf("chroma_dilate", tk.dilate);
            if (args.contains("chroma_key") && args["chroma_key"].is_array()) {
              int nk = 0;
              for (const auto& e : args["chroma_key"]) {
                if (!e.is_array() || e.size() < 4 || nk >= 8) continue;
                fbx::FbxChromaKey ck;
                ck.rgb[0] = (float)e[0].get<double>();
                ck.rgb[1] = (float)e[1].get<double>();
                ck.rgb[2] = (float)e[2].get<double>();
                ck.tol = (float)e[3].get<double>();
                ck.soft = e.size() >= 5 ? (float)e[4].get<double>() : 0.0f;
                tk.keys[nk++] = ck;
              }
              tk.nkeys = nk;
            }
            int uvSet = args.contains("uv_set") && args["uv_set"].is_number()
                            ? args["uv_set"].get<int>() : fp.uvSet();
            fp.texKeysSet(tk, uvSet);
            return 0;
        }, -1);
        if (r < 0) out["error"] = "pbr: main thread busy (timeout)";
        else out["ok"] = true;
        return true;
    }
    // ---- cam — 相机绝对定位/查询。
    // {dist?,yaw?,pitch?,fovY?,target?[x,y,z]} 弧度制(yaw/pitch);
    // 无参数 = 查询当前状态 {dist,yaw,pitch,fovY,target}。
    if (!strcmp(op, "cam")) {
        int r = mainThreadSync<int>([&fp, &args, &out] {
            float cur[4];
            fp.getCam(cur);
            float dist = args.contains("dist") && args["dist"].is_number()
                ? (float)args["dist"].get<double>() : 0.0f;   // <=0 保持
            float yaw = cur[1];
            float pitch = cur[2];
            if (args.contains("yaw") && args["yaw"].is_number())
                yaw = (float)args["yaw"].get<double>();
            if (args.contains("pitch") && args["pitch"].is_number())
                pitch = (float)args["pitch"].get<double>();
            float fovY = args.contains("fovY") && args["fovY"].is_number()
                ? (float)args["fovY"].get<double>() : 0.0f;   // <=0 保持
            fp.setCam(dist, yaw, pitch, fovY);
            if (args.contains("target") && args["target"].is_array()
                && args["target"].size() >= 3
                && args["target"][0].is_number()) {
                fp.setCamTarget((float)args["target"][0].get<double>(),
                                (float)args["target"][1].get<double>(),
                                (float)args["target"][2].get<double>());
            }
            float tgt[3];
            fp.getCamTarget(tgt);
            fp.getCam(cur);
            out["dist"] = cur[0];
            out["yaw"] = cur[1];
            out["pitch"] = cur[2];
            out["fovY"] = cur[3];
            out["target"] = {tgt[0], tgt[1], tgt[2]};
            return 0;
        }, -1);
        if (r < 0) out["error"] = "cam: main thread busy (timeout)";
        return true;
    }
    // ---- render_view (#2636) — 查看器当前视角离屏重渲 → PNG ----
    // 3D模型「设为封面」用(与视频模式截当前帧同义, explorer.lua 消费):
    // 快照查看器相机/动画时刻/PBR/清屏色 → 两遍离屏渲染复现用户当前视图:
    //   ① camAuto 小图(同纵横比)实算 fit 基座 — 姿态包围体随动画时刻变化,
    //      bind bounds 无法精确预演, 渲一遍小图拿 camOut 最可靠
    //   ② fit基座+查看器增量(映射同 WARP 查看器 warpSubmit): yaw/pitch 直取,
    //      dist = fitDist×查看器dist, target += 查看器target×(dist×0.5)
    // args: {path_out, w?, h?, path?} — 出图缺省 455×256(16:9, 与 fbx 缩略图
    // 同款几何: 高=maxDim, 宽=高×16/9); 结果写 PNG 文件({ok,w,h,path})。
    // path=可选路径一致性校验(≠查看器当前源=已切走 → 拒绝, 防封面张冠李戴)
    if (!strcmp(op, "render_view")) {
        const std::string wantPath = args.value("path", "");
        struct Snap {
            bool loaded = false;
            float cam[4] = {1, 0.7f, 0.32f, 40};   // dist,yaw,pitch,fovY(度)
            float tgt[3] = {0, 0, 0};
            int anim = -1;
            double t = 0;
            uint32_t clear = 0xFF000000u;
            gpuscene::PbrParams pbr;
            std::string path;
        } s;
        int got = mainThreadSync<int>([&fp, &s]() -> int {
            if (!fp.isLoaded()) return 0;
            s.loaded = true;
            fp.getCam(s.cam);
            // #2797根修: 取归一化域平移增量原值 — getCamTarget返回的是换算后
            // 世界坐标(含normCenter), 按下方增量映射会双重偏移(实测pigeon相机
            // 瞄到x=24 → 封面纯黑); warpSubmit消费的是cam.target归一化增量
            fp.getCamTargetDelta(s.tgt);
            s.anim = fp.currentAnim();
            s.t = fp.position();
            s.clear = fp.getClearColor();
            s.pbr = fp.pbrParams();
            s.path = g_viewer.currentSource;
            return 1;
        }, -1);
        if (got <= 0 || !s.loaded) {
            out["error"] = "render_view: main thread busy / no loaded model";
            return true;
        }
        if (!wantPath.empty() && wantPath != s.path) {
            out["error"] = "render_view: viewer moved on (src mismatch)";
            return true;
        }
        std::string file = args.value("path_out", "");
        if (file.empty()) {
            out["error"] = "render_view: missing path_out";
            return true;
        }
        int h = args.value("h", 256);
        int w = args.value("w", h * 16 / 9);
        if (h < 64) h = 64;
        if (h > 1024) h = 1024;
        if (w < 64) w = 64;
        if (w > 1820) w = 1820;
        std::string err;
        auto scene = fbxSceneCacheLoad(s.path, err, nullptr);
        if (!scene) {
            out["error"] = "render_view: " + err;
            return true;
        }
        // ① 小图 camAuto 实算 fit 基座(1/16 尺寸, 纵横比一致)
        std::vector<uint32_t> px;
        gpuscene::OrbitCamera fit;
        const int pw = std::max(8, w / 16), ph = std::max(8, h / 16);
        if (!renderFbxSceneOffline(*scene, -1, s.anim, s.t, gpuscene::OrbitCamera{},
                                   true, s.pbr, s.clear, pw, ph, px, &fit)) {
            out["error"] = "render_view: fit pass failed (no GPU / WARP?)";
            return true;
        }
        // ② fit基座 + 查看器增量 (映射与 warpSubmit 逐项同构: dist倍率→k=dist×0.5
        // →归一化增量平移; 角度直取 — #2638起全平台查看器走gpu_scene直渲,
        // getCam/getCamTargetDelta语义与该管线一致, 1:1复现用户当前视图)
        gpuscene::OrbitCamera cam = fit;
        cam.yaw = s.cam[1];
        cam.pitch = s.cam[2];
        cam.dist = fit.dist * std::max(s.cam[0], 0.02f);
        const float kOff = cam.dist * 0.5f;
        cam.target[0] = fit.target[0] + s.tgt[0] * kOff;
        cam.target[1] = fit.target[1] + s.tgt[1] * kOff;
        cam.target[2] = fit.target[2] + s.tgt[2] * kOff;
        if (!renderFbxSceneOffline(*scene, -1, s.anim, s.t, cam, false, s.pbr,
                                   s.clear, w, h, px, nullptr)) {
            out["error"] = "render_view: render pass failed";
            return true;
        }
        // RGBA8(预乘) → PNG(黑底不透明, 丢alpha)
        std::vector<uint8_t> rgba(px.size() * 4);
        if (!px.empty()) memcpy(rgba.data(), px.data(), rgba.size());
        std::vector<uint8_t> png;
        if (!modelEncodePng(rgba.data(), w, h, false, png)) {
            out["error"] = "render_view: png encode failed";
            return true;
        }
        FILE* f = fcc::fileOpen(file.c_str(), "wb");
        if (!f) {
            out["error"] = "render_view: cannot open file: " + file;
            return true;
        }
        fwrite(png.data(), 1, png.size(), f);
        fclose(f);
        out["ok"] = true;
        out["w"] = w;
        out["h"] = h;
        out["path"] = file;
        return true;
    }
    if (!strcmp(op, "clear_color")) {
      // 清屏色 — {color:[r,g,b]} 或 {argb:0xAARRGGBB}; 无参=查询
      int r = mainThreadSync<int>([&fp, &args, &out] {
        uint32_t cur = fp.getClearColor();
        if (args.contains("color") && args["color"].is_array() &&
            args["color"].size() >= 3) {
          uint8_t r8 = (uint8_t)args["color"][0].get<int>();
          uint8_t g8 = (uint8_t)args["color"][1].get<int>();
          uint8_t b8 = (uint8_t)args["color"][2].get<int>();
          fp.setClearColor(0xFF000000u | ((uint32_t)r8 << 16) |
                           ((uint32_t)g8 << 8) | b8);
        } else if (args.contains("argb") && args["argb"].is_number()) {
          fp.setClearColor((uint32_t)args["argb"].get<double>());
        } else if (!args.contains("color") && !args.contains("argb")) {
          out["r"] = (int)((cur >> 16) & 0xFF);
          out["g"] = (int)((cur >> 8) & 0xFF);
          out["b"] = (int)(cur & 0xFF);
          return -2;   // 查询模式标记(非错误)
        }
        return 0;
      }, -1);
      if (r < 0 && r != -2) out["error"] = "clear_color: main thread busy";
      else if (r == 0) out["ok"] = true;
      return true;
    }
    // ---- view (#2055) — 查看器渲染调节: {bg?,light?,aa?}; 无参=查询
    //   bg   背景亮度 0..1 (灰度清屏色)
    //   light 光照强度 0..2 (pbr.lightStr)
    //   aa   AA超采样 1=关 2/4=SSAA (#9297: 4x档)
    if (!strcmp(op, "view")) {
      int r = mainThreadSync<int>([&fp, &args, &out] {
        if (args.contains("bg") && args["bg"].is_number())
          fp.setBgBrightness((float)args["bg"].get<double>());
        if (args.contains("light") && args["light"].is_number())
          fp.setLightIntensity((float)args["light"].get<double>());
        if (args.contains("aa") && args["aa"].is_number())
          fp.setAaScale(args["aa"].get<int>());
        out["bg"] = fp.getBgBrightness();
        out["light"] = fp.getLightIntensity();
        out["aa"] = fp.getAaScale();
        return 0;
      }, -1);
      if (r < 0) out["error"] = "view: main thread busy (timeout)";
      return true;
    }
    if (!strcmp(op, "mesh_snapshot")) {
        int maxTris = args.value("max_tris", 0);
        // 顶点流在主线程生成并打包成json返回(与update/渲染串行化)
        json j = mainThreadSync<json>(
            [&fp, maxTris] {
                std::vector<float> verts;
                if (!fp.meshSnapshot(verts, maxTris)) return json();
                json r;
                json va = json::array();
                va.get_ref<json::array_t&>().reserve(verts.size());
                for (float v : verts) va.push_back(v);
                r["verts"] = std::move(va);
                r["nverts"] = (int)verts.size() / 8;
                return r;
            },
            json());
        if (j.is_null())
            out["error"] = "mesh_snapshot: no loaded scene (or main busy)";
        else
            out = std::move(j);
        return true;
    }
    // ---- 分组网格快照 — 独立场景, worker线程直跑(ufbx解析~1s不碰渲染) ----
    if (!strcmp(op, "mesh_groups")) {
        std::string path = args.value("path", "");
        // 存在性预检走 vfs — 扩展 res 目录打包成 res.fpk 后,
        // 纯磁盘 fs::exists 会把包内 fbx 挡成 "bad path"。
        if (path.empty() || !fpk::vfsExists(path)) {
            out["error"] = "mesh_groups: bad path: " + path;
            return true;
        }
        // 额外贴图搜索目录 (args.tex_dirs: ["res/textures", ...])
        std::vector<std::string> texDirs;
        if (args.contains("tex_dirs") && args["tex_dirs"].is_array()) {
            for (const auto& d : args["tex_dirs"])
                if (d.is_string()) texDirs.push_back(d.get<std::string>());
        }
        auto scene = std::make_shared<fbx::FbxSceneData>();
        if (!fbx::loadFbxScene(path, *scene, nullptr,
                               texDirs.empty() ? nullptr : &texDirs)) {
            out["error"] = "mesh_groups: " + scene->loadError;
            return true;
        }
        json arr = json::array();
        for (size_t i = 0; i < scene->meshes.size(); ++i) {
            const auto& m = scene->meshes[i];
            // 世界空间 AABB — 供脚本做 3D↔2D 相机
            // 解算(PnP)精确对齐参考图视角。与 mesh_snapshot 同语义: 顶点再乘
            // geometryToWorld(静态场景多为 identity)。
            float bxn = 1e30f, byn = 1e30f, bzn = 1e30f;
            float bxx = -1e30f, byx = -1e30f, bzx = -1e30f;
            if (!m.px.empty()) {
                for (size_t vi = 0; vi + 2 < m.px.size(); vi += 3) {
                    fbxm::Vec3 p = fbxm::mat4TransformPoint(
                        m.geometryToWorld, {m.px[vi], m.py[vi], m.pz[vi]});
                    bxn = std::min(bxn, p.x); bxx = std::max(bxx, p.x);
                    byn = std::min(byn, p.y); byx = std::max(byx, p.y);
                    bzn = std::min(bzn, p.z); bzx = std::max(bzx, p.z);
                }
            }
            // UV 域统计 (诊断 tile 域/uvXf 解码问题)
            float uMin = 0, uMax = 0, vMin = 0, vMax = 0;
            if (!m.u.empty()) {
                uMin = uMax = m.u[0];
                for (float x : m.u) { if (x < uMin) uMin = x; if (x > uMax) uMax = x; }
            }
            if (!m.v.empty()) {
                vMin = vMax = m.v[0];
                for (float x : m.v) { if (x < vMin) vMin = x; if (x > vMax) vMax = x; }
            }
            json g;
            g["idx"] = (int)i;
            g["name"] = (m.node >= 0 && m.node < (int)scene->nodes.size())
                            ? scene->nodes[m.node].name
                            : std::string();
            g["node"] = m.node;   // 实例节点(多材质槽拆分成员共享, 供脚本聚合)
            g["nverts"] = (int)m.vertexCount;
            g["tris"] = (int)(m.vertexCount / 3);
            g["tex"] = (m.material >= 0 && m.material < (int)scene->materials.size())
                           ? scene->materials[m.material].texture
                           : -1;
            g["u"] = {uMin, uMax};
            g["v"] = {vMin, vMax};
            g["uvXf"] = m.hasUvXf;
            // 世界空间 AABB [xmin,ymin,zmin,xmax,ymax,zmax]
            g["bounds"] = {bxn, byn, bzn, bxx, byx, bzx};
            arr.push_back(std::move(g));
        }
        json tx = json::array();
        for (const auto& t : scene->textures)
            tx.push_back({{"name", t.name}, {"w", t.w}, {"h", t.h}});
        fbxSceneCachePut(path, std::move(scene));   // 共享缓存
        out["ok"] = true;
        out["groups"] = std::move(arr);
        out["textures"] = std::move(tx);
        return true;
    }
    if (!strcmp(op, "mesh_verts")) {
        std::string path = args.value("path", "");
        int idx = args.value("idx", -1);
        int maxTris = args.value("max_tris", 0);
        auto scene = fbxSceneCacheGet(path);
        if (!scene || idx < 0 || idx >= (int)scene->meshes.size()) {
            out["error"] = "mesh_verts: no cached scene (mesh_groups first) or bad idx";
            return true;
        }
        const auto& m = scene->meshes[idx];
        size_t nTris = m.vertexCount / 3;
        size_t stride = 1;   // max_tris=0 全量; >0 均匀抽样
        if (maxTris > 0 && nTris > (size_t)maxTris)
            stride = (nTris + maxTris - 1) / maxTris;
        std::vector<float> v8;
        v8.reserve((nTris / stride + 1) * 3 * 8);
        for (size_t t = 0; t < nTris; ++t) {
            if (stride > 1 && (t % stride) != 0) continue;
            for (int k = 0; k < 3; ++k) {
                size_t i = t * 3 + k;
                fbxm::Vec3 p = fbxm::mat4TransformPoint(m.geometryToWorld,
                                                        {m.px[i], m.py[i], m.pz[i]});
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
        // float流 → base64 (二进制通道; json浮点数组体积/解析开销均爆炸)
        static const char* B64T =
            "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        const unsigned char* by = reinterpret_cast<const unsigned char*>(v8.data());
        size_t nb = v8.size() * 4;
        std::string b64;
        b64.reserve((nb + 2) / 3 * 4);
        for (size_t i = 0; i < nb; i += 3) {
            uint32_t v = (uint32_t)by[i] << 16;
            if (i + 1 < nb) v |= (uint32_t)by[i + 1] << 8;
            if (i + 2 < nb) v |= (uint32_t)by[i + 2];
            b64 += B64T[(v >> 18) & 63];
            b64 += B64T[(v >> 12) & 63];
            b64 += (i + 1 < nb) ? B64T[(v >> 6) & 63] : '=';
            b64 += (i + 2 < nb) ? B64T[v & 63] : '=';
        }
        out["ok"] = true;
        out["nverts"] = (int)v8.size() / 8;
        out["b64"] = std::move(b64);
        return true;
    }
    if (!strcmp(op, "mesh_release")) {
        std::string path = args.value("path", "");
        fbxSceneCacheErase(path);
        out["ok"] = true;
        return true;
    }
    out["error"] = std::string("fbx: unknown op '") + op + "'";
    return true;
}

} // namespace fccrpc
