// ============================================================================
// fbx_rpc.cpp — #1815 fbx rpc域: Lua加载/控制FBX模型查看器 + 网格快照喂粒子
//
// 线程模型(★#1815崩溃根治后的正确契约):
//   - lua fcc.rpc 在 lua插件专属worker线程执行(lua_plugin.cpp g_workThread);
//   - viewer/ImageList/showImage/FbxPlayer/DX11立即上下文 仅主线程安全;
//   - 本域全部op经 fcc::mainThreadSync 路由到主线程(main_dispatch.h, 主循环
//     每帧顶部mainThreadPump)。此前误用粒子owner路由(setParticleOwnerRoute
//     →粒子GL专用worker线程≠主线程)执行showImage → DX11/g_viewer跨线程竞争
//     →堆损坏 → LuaJIT LJ_ERRERR未捕获 → 进程崩溃(已实测修复)。
//   - 粒子域(particle_registry.cpp)的owner路由保持不变 — 粒子GL操作本来就
//     属于粒子owner线程, 两套路由各归其位。
// ops:
//   load{path}            加入图片列表并显示(.fbx走showImage完整管线)
//   unload{}              卸载模型+清理anim-owned纹理
//   info{}                模型/动画/播放状态全量
//   pause{on} speed{v} loop{on} seek{t} anim{idx} orbit{dx,dy} auto_rotate{on}
//   mesh_snapshot{max_tris} → {verts:[8N]} (bind pose归一化[-0.5,0.5]域)
// ============================================================================
#define _CRT_SECURE_NO_WARNINGS
#include "particle_registry.h"     // rpcFbx声明

#include <nlohmann/json.hpp>
#include <cstring>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include "fbx_player.h"
#include "main_dispatch.h"
#include "viewer.h"
#include "image_ops.h"
#include "log.h"

namespace fs = std::filesystem;

namespace fccrpc {
using nlohmann::json;
using fcc::mainThreadSync;

bool rpcFbx(const char* op, const json& args, json& out) {
    FbxPlayer& fp = g_viewer.fbxPlayer;
    if (!strcmp(op, "load")) {
        std::string path = args.value("path", "");
        if (path.empty()) {
            out["error"] = "load: missing path";
            return true;
        }
        if (!fs::exists(fcc::utf8ToPath(path))) {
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
    out["error"] = std::string("fbx: unknown op '") + op + "'";
    return true;
}

} // namespace fccrpc
