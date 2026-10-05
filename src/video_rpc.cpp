// ============================================================================
// video_rpc.cpp — 视频播放控制 RPC 域 (fccRpcDispatch "video")
//
// 需求(#9647 API支持所有UI操作): 视频控制面板/键盘同路径的远程驱动 —
// seek/暂停/音量/速度/循环/单帧步进 + 全量状态快照(自动化验证用)。
//
// op 一览:
//   info          — 快照 {source,is_video,has_video,has_audio,ready,paused,
//                  position,duration,speed,volume,loop,eof,frame_w,frame_h
//                  (源分辨率),render_w,render_h(SW实际渲染分辨率 — 降尺度
//                  诊断#9708: < frame_w/h = SW渲染器降尺度中; 0=gpu路径/无),
//                  gpu_path,est_fps,tracks[]}
//   seek          — {seconds} 绝对跳转(异步kick, 与面板同路径含#9708评估重置)
//   seek_relative — {delta} 相对跳转
//   pause / resume / toggle_pause / set_paused {paused}
//   set_volume    — {volume 0-100} (同步 g_viewer.videoVolume 同UI路径)
//   set_speed     — {speed 0.1-10}
//   set_loop      — {loop}
//   frame_step    — {forward=true} 单帧步进(先暂停)
//   position / duration — 轻量查询
//
// 线程: media_rpc.cpp 同款 mainThreadSync 主线程执行(函数表非线程安全;
// 超时报错不挂死HTTP连接)。seek/set_speed 等均为异步原子 kick, 主线程
// 微秒级完成, 无阻塞风险。
// ============================================================================
#include "fcc_rpc.h"
#include "viewer.h"
#include "media_api.h"
#include "main_dispatch.h"

#include <nlohmann/json.hpp>
#include <cstring>

using nlohmann::json;
using fcc::mainThreadSync;

namespace fccrpc {

bool rpcVideo(const char* op, const json& args, json& out) {
    // 无插件时统一报错(所有op都依赖函数表)
    auto requireVideo = [&out]() -> bool {
        if (!media::available()) {
            out["error"] = "video plugin not available";
            return false;
        }
        return true;
    };

    // ---- info: 全量状态快照(主线程一次收集) ----
    if (!strcmp(op, "info")) {
        if (!requireVideo()) return true;
        json j = mainThreadSync<json>(
            [] {
                json j;
                j["source"] = g_viewer.currentSource;
                j["is_video"] = g_viewer.isVideo;
                j["has_video"] = media::hasVideo();
                j["has_audio"] = media::hasAudio();
                j["ready"] = media::isReady();
                j["paused"] = media::isPaused();
                j["position"] = media::position();
                j["duration"] = media::duration();
                j["speed"] = media::speed();
                j["volume"] = media::volume();
                j["loop"] = media::loop();
                j["eof"] = media::eofReached();
                j["frame_w"] = media::frameW();
                j["frame_h"] = media::frameH();
                j["gpu_path"] = media::gpuPathActive();
                j["est_fps"] = media::estimatedFps();
                // SW实际渲染分辨率(copy_latest_sw空缓冲探测, 零拷贝):
                // render < frame = SW渲染器降尺度(#9708诊断); 0 = gpu路径/暂无
                int rw = 0, rh = 0;
                auto* mpv = plugins().mpv();
                auto* vh = plugins().videoHandle();
                if (mpv && vh && mpv->copy_latest_sw)
                    mpv->copy_latest_sw((VideoPluginHandle*)vh, nullptr, &rw, &rh);
                j["render_w"] = rw;
                j["render_h"] = rh;
                json tr = json::array();
                for (const auto& t : media::getTracks())
                    tr.push_back({{"type", t.type},
                                  {"id", t.id},
                                  {"title", t.title},
                                  {"lang", t.lang},
                                  {"selected", t.selected}});
                j["tracks"] = std::move(tr);
                return j;
            },
            json());
        if (j.is_null()) { out["error"] = "info: main thread busy"; return true; }
        out = std::move(j);
        return true;
    }

    // ---- seek: 绝对跳转(秒) ----
    if (!strcmp(op, "seek")) {
        if (!requireVideo()) return true;
        if (!args.contains("seconds") || !args["seconds"].is_number()) {
            out["error"] = "seek: missing number 'seconds'";
            return true;
        }
        double sec = args["seconds"].get<double>();
        bool ok = mainThreadSync<bool>([sec] { media::seek(sec); return true; },
                                       false);
        if (!ok) { out["error"] = "seek: main thread busy"; return true; }
        out["ok"] = true;
        return true;
    }

    // ---- seek_relative: 相对跳转(±秒) ----
    if (!strcmp(op, "seek_relative")) {
        if (!requireVideo()) return true;
        if (!args.contains("delta") || !args["delta"].is_number()) {
            out["error"] = "seek_relative: missing number 'delta'";
            return true;
        }
        double d = args["delta"].get<double>();
        bool ok = mainThreadSync<bool>([d] { media::seekRelative(d); return true; },
                                       false);
        if (!ok) { out["error"] = "seek_relative: main thread busy"; return true; }
        out["ok"] = true;
        return true;
    }

    // ---- 暂停族 ----
    if (!strcmp(op, "pause") || !strcmp(op, "resume") ||
        !strcmp(op, "toggle_pause")) {
        if (!requireVideo()) return true;
        const char* kind = op;
        bool ok = mainThreadSync<bool>(
            [kind] {
                if (!strcmp(kind, "pause")) media::setPaused(true);
                else if (!strcmp(kind, "resume")) media::setPaused(false);
                else media::togglePause();
                return true;
            },
            false);
        if (!ok) { out["error"] = std::string(op) + ": main thread busy"; return true; }
        out["ok"] = true;
        out["paused"] = media::isPaused();
        return true;
    }
    if (!strcmp(op, "set_paused")) {
        if (!requireVideo()) return true;
        if (!args.contains("paused") || !args["paused"].is_boolean()) {
            out["error"] = "set_paused: missing bool 'paused'";
            return true;
        }
        bool p = args["paused"].get<bool>();
        bool ok = mainThreadSync<bool>([p] { media::setPaused(p); return true; },
                                       false);
        if (!ok) { out["error"] = "set_paused: main thread busy"; return true; }
        out["ok"] = true;
        out["paused"] = p;
        return true;
    }

    // ---- set_volume: 0-100 (同UI路径: g_viewer.videoVolume + media) ----
    if (!strcmp(op, "set_volume")) {
        if (!requireVideo()) return true;
        if (!args.contains("volume") || !args["volume"].is_number_integer()) {
            out["error"] = "set_volume: missing int 'volume' (0-100)";
            return true;
        }
        int vol = args["volume"].get<int>();
        if (vol < 0 || vol > 100) {
            out["error"] = "set_volume: volume must be in [0,100]";
            return true;
        }
        bool ok = mainThreadSync<bool>(
            [vol] {
                g_viewer.videoVolume = vol;
                media::setVolume(vol);
                return true;
            },
            false);
        if (!ok) { out["error"] = "set_volume: main thread busy"; return true; }
        out["ok"] = true;
        out["volume"] = vol;
        return true;
    }

    // ---- set_speed: 0.1-10 ----
    if (!strcmp(op, "set_speed")) {
        if (!requireVideo()) return true;
        if (!args.contains("speed") || !args["speed"].is_number()) {
            out["error"] = "set_speed: missing number 'speed' (0.1-10)";
            return true;
        }
        double spd = args["speed"].get<double>();
        if (spd < 0.1 || spd > 10.0) {
            out["error"] = "set_speed: speed must be in [0.1,10]";
            return true;
        }
        bool ok = mainThreadSync<bool>([spd] { media::setSpeed(spd); return true; },
                                       false);
        if (!ok) { out["error"] = "set_speed: main thread busy"; return true; }
        out["ok"] = true;
        out["speed"] = spd;
        return true;
    }

    // ---- set_loop ----
    if (!strcmp(op, "set_loop")) {
        if (!requireVideo()) return true;
        if (!args.contains("loop") || !args["loop"].is_boolean()) {
            out["error"] = "set_loop: missing bool 'loop'";
            return true;
        }
        bool lp = args["loop"].get<bool>();
        bool ok = mainThreadSync<bool>([lp] { media::setLoop(lp); return true; },
                                       false);
        if (!ok) { out["error"] = "set_loop: main thread busy"; return true; }
        out["ok"] = true;
        out["loop"] = lp;
        return true;
    }

    // ---- frame_step: 单帧步进(先暂停; forward缺省true) ----
    if (!strcmp(op, "frame_step")) {
        if (!requireVideo()) return true;
        bool fwd = args.value("forward", true);
        bool ok = mainThreadSync<bool>([fwd] { media::frameStep(fwd); return true; },
                                       false);
        if (!ok) { out["error"] = "frame_step: main thread busy"; return true; }
        out["ok"] = true;
        return true;
    }

    // ---- 轻量查询 ----
    if (!strcmp(op, "position") || !strcmp(op, "duration")) {
        if (!requireVideo()) return true;
        bool isPos = op[0] == 'p';
        double v = mainThreadSync<double>(
            [isPos] { return isPos ? media::position() : media::duration(); },
            -1.0);
        if (v < 0) { out["error"] = std::string(op) + ": main thread busy"; return true; }
        out[op] = v;
        return true;
    }

    out["error"] = std::string("video: unknown op '") + op + "'";
    return true;
}

} // namespace fccrpc
