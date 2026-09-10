// ============================================================================
// media_rpc.cpp — #1863 media/VR 调试 RPC 域 (fccRpcDispatch 分发域之一)
//
// 需求: debug-server 远程查询/驱动视频媒体与 VR 立体模式, 支撑自动化验证
// (e2e 无法人工点菜单; VR 模式切换/视角旋转需要程序化入口)。
//
// op 一览:
//   status       — 当前视频/VR状态快照 {source, stereo_mode, is_vr_video,
//                  frame_w/h(立体分离后), vr_yaw/pitch, is_video}
//   set_stereo   — {mode} 切换VR立体模式, 与右键菜单 setVrMode lambda 行为
//                  完全一致: overlay per-video 映射 + saveToJson 落盘 +
//                  media::setStereoMode(mpv vf 重排队)
//   set_vr_view  — {yaw?, pitch?} 写视角(度) — 模拟右键拖拽旋转效果
//                  (renderer 每帧 setVrViewParams 读 g_viewer.vrYaw/vrPitch)
//
// 线程: 任意线程入口 → fcc::mainThreadSync 主线程执行(与 overlay_rpc.cpp
// 同款模式; g_overlay/g_viewer 非线程安全, 卡顿超时报错不挂死HTTP连接)。
// ============================================================================
#include "fcc_rpc.h"
#include "curve.h"
#include "viewer.h"
#include "media_api.h"
#include "config.h"
#include "main_dispatch.h"

#include <nlohmann/json.hpp>
#include <cstring>

using nlohmann::json;
using fcc::mainThreadSync;

namespace fccrpc {

bool rpcMedia(const char* op, const json& args, json& out) {
    // ---- status: 当前视频/VR状态快照 ----
    if (!strcmp(op, "status")) {
        json j = mainThreadSync<json>(
            [] {
                json j;
                j["source"] = g_viewer.currentSource;
                j["is_video"] = g_viewer.isVideo;
                j["is_animated_gif"] = g_viewer.isAnimatedGif;
                // 持久化映射查询 key 与菜单一致: g_overlay.currentImage
                // (规范化正斜杠; g_viewer.currentSource 是原始反斜杠路径)
                const int mode =
                    g_overlay.vrStereoModeFor(g_overlay.currentImage);
                j["stereo_mode"] = mode;
                j["is_vr_video"] =
                    media::isVrVideo(mode, g_overlay.currentImage.c_str());
                auto* vf = plugins().videoFuncs();
                auto* vh = plugins().videoHandle();
                if (vf && vh && vf->frame_w && vf->frame_h) {
                    j["frame_w"] = vf->frame_w(vh);
                    j["frame_h"] = vf->frame_h(vh);
                }
                j["vr_yaw"] = g_viewer.vrYaw;
                j["vr_pitch"] = g_viewer.vrPitch;
                return j;
            },
            json());
        if (j.is_null()) { out["error"] = "status: main thread busy"; return true; }
        out = std::move(j);
        return true;
    }

    // ---- set_stereo: 切换 VR 立体模式(与菜单行为一致) ----
    if (!strcmp(op, "set_stereo")) {
        if (!args.contains("mode") || !args["mode"].is_number_integer()) {
            out["error"] = "set_stereo: missing int 'mode' (0-6)";
            return true;
        }
        int mode = args["mode"].get<int>();
        if (mode < 0 || mode > 6) {
            out["error"] = "set_stereo: mode must be in [0,6]";
            return true;
        }
        bool ok = mainThreadSync<bool>(
            [mode] {
                if (g_overlay.currentImage.empty()) return false;
                // 复刻 settings_ui.cpp setVrMode lambda 三步:
                g_overlay.setVrStereoModeFor(g_overlay.currentImage, mode);
                g_overlay.saveToJson(g_overlay.currentImage);  // 立即落盘
                media::setStereoMode(mode);                    // mpv vf 重排队
                return true;
            },
            false);
        if (!ok) { out["error"] = "set_stereo: no current image or main busy"; return true; }
        out["ok"] = true;
        out["stereo_mode"] = mode;
        return true;
    }

    // ---- set_vr_view: 写视角(度) ----
    if (!strcmp(op, "set_vr_view")) {
        float yaw = args.value("yaw", 0.0f);
        float pitch = args.value("pitch", 0.0f);
        bool hasYaw = args.contains("yaw"), hasPitch = args.contains("pitch");
        bool ok = mainThreadSync<bool>(
            [=, &out] {
                if (hasYaw) g_viewer.vrYaw = yaw;
                if (hasPitch) g_viewer.vrPitch = pitch;
                out["vr_yaw"] = g_viewer.vrYaw;
                out["vr_pitch"] = g_viewer.vrPitch;
                return true;
            },
            false);
        if (!ok) { out["error"] = "set_vr_view: main thread busy"; return true; }
        out["ok"] = true;
        return true;
    }

    // ---- set_fov: 调 VR 输出FOV(度) — 与菜单"VR/视野"一致(config持久化) ----
    if (!strcmp(op, "set_fov")) {
        if (!args.contains("fov") || !args["fov"].is_number()) {
            out["error"] = "set_fov: missing number 'fov' (60-150)";
            return true;
        }
        float fov = args["fov"].get<float>();
        if (fov < 60.0f || fov > 150.0f) {
            out["error"] = "set_fov: fov must be in [60,150]";
            return true;
        }
        bool ok = mainThreadSync<bool>(
            [fov] { g_config.vrFovDeg = fov; return true; }, false);
        if (!ok) { out["error"] = "set_fov: main thread busy"; return true; }
        out["ok"] = true;
        out["vr_fov_deg"] = fov;
        return true;
    }

    // ---- set_out_proj: 切输出投影 0=透视rectilinear 1=圆柱cylindrical ----
    if (!strcmp(op, "set_out_proj")) {
        if (!args.contains("proj") || !args["proj"].is_number_integer()) {
            out["error"] = "set_out_proj: missing int 'proj' (0/1)";
            return true;
        }
        int proj = args["proj"].get<int>();
        if (proj < 0 || proj > 1) {
            out["error"] = "set_out_proj: proj must be 0(rectilinear) or 1(cylindrical)";
            return true;
        }
        bool ok = mainThreadSync<bool>(
            [proj] { g_config.vrOutProj = proj; return true; }, false);
        if (!ok) { out["error"] = "set_out_proj: main thread busy"; return true; }
        out["ok"] = true;
        out["vr_out_proj"] = proj;
        return true;
    }

    out["error"] = std::string("media: unknown op '") + op + "'";
    return true;
}

} // namespace fccrpc
